# Cluster Raft Design

## Overview

Cluster Raft is an alternative cluster bus protocol for Valkey that uses
Raft consensus for all cluster metadata changes. It replaces the gossip
protocol's eventually-consistent model with strong consistency.

Enabled via `cluster-protocol raft` (mutually exclusive with gossip).

## Wire Format

Binary header (16 bytes): `"RAFT" + uint32 BE totlen + uint64 BE cluster ID`.
The cluster ID is a random non-zero value that the sender's cluster got
when it was created. See [Cluster ID](#cluster-id).
Payload: space-separated text. First token is the message type.
Multi-line messages use `\n` to separate the header line from entry lines.

Messages:

```
HELLO <node-id> <address>
    First message on every outbound link. Identifies the sender.

HI <node-id> <address>
    Immediate reply to HELLO, sent on the same inbound link.
    Identifies the sender and completes the identification handshake.

MEET singleton|cluster
    Sent after HELLO on CLUSTER MEET-initiated connections. Declares
    the sender's cluster status: "singleton" means it's alone and
    "cluster" means that it's in a cluster with other nodes. The
    receiver decides based on its own status (see Cluster Formation
    below).

ADD_ME
    Reply to MEET: "I stepped down to joiner, please add me to your
    cluster." Sent by a singleton that received MEET.

WELCOME
    Reply to MEET: "I'm in a cluster and will add you." Sent by a
    cluster member that received MEET from a singleton. The receiver
    steps down to joiner on receiving WELCOME.

MEET_REJECTED
    Reply to MEET: both sides are already in a non-singleton cluster.
    Merging clusters is not supported. The CLUSTER MEET client
    receives an error.

AE <leader-id> <term> <prev-log-idx> <prev-log-term> <commit> <round> <count>
    AppendEntries. Carries log entries from leader to followers.
    Followed by <count> entry lines: <term> <type> <data>.
    With zero entries, serves as a heartbeat. <round> counts the leader's
    AE broadcasts, for ReadIndex (see UNCHANGED).

AE_ACK <term> <success> <verified-log-index> <round> <repl-offset>
    Response to AE. Reports whether entries were accepted, the
    follower's last verified log index for matchIndex tracking, the last
    AE round it got from this leader, and the node's replication offset.

INSTALL_SNAPSHOT <leader-id> <term> <last-index> <last-term>
    Sent by the leader instead of AE to a follower that needs entries
    the leader has trimmed. Followed by the node lines of the leader's
    state. See InstallSnapshot below.

VOTE_REQ <candidate-id> <term> <last-log-index> <last-log-term>
    RequestVote. Sent by candidates during elections.

VOTE <term> <granted>
    Response to VOTE_REQ. Indicates whether the vote was granted.
    Always sent, even on deny, so the candidate can learn higher terms.

PRE_VOTE_REQ <candidate-id> <term> <last-log-index> <last-log-term>
    Request for speculative election. Sent by pre-candidates before
    incrementing currentTerm. The term is currentTerm+1.

PRE_VOTE <term> <granted>
    Response to PRE_VOTE_REQ. Indicates whether the node would grant
    a real vote in that term.

PROPOSE <entry>
    Forwards a proposal from a follower to the leader. The entry
    uses the same format as log entries (type followed by data). The
    proposer completes the proposal when it applies an identical entry
    that isn't older than the proposal: one after everything committed
    or reported as unchanged when the proposal was made (on the leader,
    after its whole log). One such entry completes every identical
    proposal. A follower can still match an older identical entry that
    was committed before the proposal, if it hadn't learned that yet.

REJECT <reason> <entry>
    Reply to PROPOSE when the leader's pre-validation fails. <reason> is
    "conflict" (stale shard epoch; the proposer retries with fresh
    epochs), "transfer" (the leader is handing off leadership; the
    proposer retries with the new leader) or "rejected" (the client gets
    an error). The entry is included so the proposer can match it.

UNCHANGED <index> <entry>
    Reply to PROPOSE for an entry that wouldn't change anything, as found
    by the leader's pre-validation: a SLOT_CHANGE for the current owner,
    a SET_REPLICA_OF that is already in effect, or a NODE_FORGET of an
    unknown node. If the leader has applied its whole log, it doesn't
    append the entry. It sends UNCHANGED once a quorum has acked an AE
    round sent after the proposal arrived, which shows that it was still
    the leader, so that its state was the latest committed one
    (ReadIndex, Raft thesis 6.4). If its state has changed by then, or it
    hadn't applied its whole log, it appends the entry, which also
    succeeds when applied. The proposer replies OK to its client once it
    has applied up to <index>, the leader's last applied index.

FAILOVER_PREPARE
    Sent by a replica to its primary to request a coordinated failover.
    The primary pauses writes and replies with FAILOVER_PAUSED. Not a
    raft log entry — just a direct message over the cluster link.

FAILOVER_PAUSED <offset>
    Reply to FAILOVER_PREPARE. Carries the primary's replication offset
    after pausing writes. The replica proposes FAILOVER only after its
    own replication offset reaches this offset.

REPL_OFFSETS <node-id> <offset> [<node-id> <offset> ...]
    Sent by the leader to propagate replication offsets. Broadcast
    periodically (every 10s) and immediately when a replica's offset
    transitions from 0 to non-zero. Also sent before NODE_FAIL to
    provide replicas with sibling offsets for failover ranking.
    Recipients update node->repl_offset for CLUSTER SLOTS/SHARDS
    health reporting.

TIMEOUT_NOW <term>
    Sent by the leader to a follower to trigger immediate election
    (leader transfer). The recipient starts an election without
    waiting for the election timeout. Used during graceful shutdown.

PUBLISH <sharded> <chan_len> <msg_len>
    Propagates a Pub/Sub message to all cluster nodes. The channel
    and message data follow the header fields. <sharded> is 1 for
    shard channel messages, 0 for global.

MODULE <module_id> <type> <len>
    Propagates a module-to-module cluster message. The payload
    (binary, <len> bytes) follows on the next line. Delivered to
    module cluster message receivers.
```

The address string uses the nodes.conf format:
`ip:port@cport[,hostname][,aux=val]*`

## Roles

A new node starts up as leader of its own singleton cluster, meaning a
cluster with only one member. Singleton means that it's alone.

- **Joiner**: A singleton that stepped down to join another cluster.
  Cannot vote, propose, or form a cluster. Waits for AE from the
  leader to receive its NODE_JOIN entry. Reverts to singleton leader
  after 4× cluster-node-timeout if no AE arrives.
- **Learner**: A non-voting member that receives and applies the Raft
  log but is not counted for elections or commit quorum. Learners can
  own slots and act as data primaries or replicas.
- **Follower**: Participates in elections and counts for quorum.
  Promoted from learner by ADD_VOTER after catching up with the log.
- **Pre-candidate**: Runs a pre-vote round without incrementing term.
  Reverts to follower if no quorum is reached within one election timeout
  (see [Election timeout](#election-timeout)).
- **Candidate**: Runs a formal election by sending VOTE_REQ after
  winning a pre-vote round.
- **Leader**: Accepts proposals, replicates log, sends heartbeats.

The Raft leader is independent of the data primary/replica role. Any
node can be the Raft leader.

## Typed Log Entries

Each log entry has a type and a text data field. The entry types and
their data formats:

```
NODE_JOIN <node-id> <address> <learner|voter>
    Add a node to the cluster. Applied when a new node is discovered
    via MEET. New peers join as learners, so this entry does not change
    quorum. The local singleton self-join uses voter mode.

ADD_VOTER <node-id>
    Promote a learner to a voting follower after it has caught up with
    the leader's log. This increments the voting cluster size.

DEL_VOTER <node-id>
    Demote a voting follower to learner. The node stays in the cluster
    and continues receiving AE, but no longer counts for quorum.

NODE_FORGET <node-id> <shard-epoch>
    Remove a node from the cluster (CLUSTER FORGET). The epoch refers to
    leaving node's shard and guards against removing a node whose
    role changed (e.g., promoted to primary via a concurrent FAILOVER).

SLOT_CHANGE <source-node-id-or-dash> <source-epoch> <target-node-id-or-dash> <target-epoch> <range> [<range> ...]
    Assign or remove slot ownership. A dash means "no owner" (delete
    slots). Ranges use the nodes.conf format: "0-5460" or "5461".
    Carries two epochs (source and target shard). Shard epoch is not
    bumped because SLOT_CHANGE only moves slots, it doesn't change shard
    membership or leadership. Two slot migrations touching the same
    shard are safe to apply concurrently as they affect different slots.
    Bumping would serialize them unnecessarily. But validating is still
    needed to catch the case where a slot migration races against a
    failover that invalidated the shard's topology.

SET_REPLICA_OF <replica-id> <source-shard> <source-epoch> <primary-id-or-dash> <target-shard> <target-epoch>
    Set a node as replica of a primary (CLUSTER REPLICATE). A dash as
    primary means promote to primary. It carries two epochs because it
    involves two shards (source and target) and bumps the epoch of both
    shards on apply. A primary that becomes a replica takes its replicas
    along. If the target has become a replica, its primary is used
    instead, if it's still in the target shard.

FAILOVER <replica-id> <primary-id> <shard-id> <shard-epoch>
    The replica takes over the primary's slots and becomes primary.
    The old primary becomes a replica of the new primary. This bumps the
    shard epoch on apply.

NODE_INFO <node-id> <address-string> <flags>
    Update node address and self-set flags. The address-string uses
    the nodes.conf format but excludes shard-id, which is not a
    property of the node but of the shard and is managed by NODE_JOIN
    and SET_REPLICA_OF. Flags is "nofailover" or "noflags". No shard epoch required here
    as it does not create any mutations.

NODE_FAIL <node-id>
    Mark a node as failed. Proposed by the leader when a peer exceeds
    the node timeout without responding to heartbeats. No shard epoch here as it does not change cluster membership or leadership.

NODE_RECOVER <node-id>
    Clear the FAIL flag. Proposed by the leader when it receives
    AE_ACK from a previously failed node.
```

Ranges in SLOT_CHANGE use the same format as nodes.conf: `0-5460` or
`5461`. A dash as source/target-id means "no owner" (delete slots) or "no
primary" (promote to primary).

### Why typed entries instead of a key-value store?

An alternative design uses a generic key-value metadata store where
each log entry is a key-value mutation with Compare-And-Swap (CAS)
conflict detection.

We use typed entries instead because each entry type has domain-specific
apply logic that understands the semantics of the change. This
eliminates the need for CAS because the apply function acts as the
gatekeeper for conflicts.

Consider two replicas proposing failover for the same shard:

With CAS (key-value model):
- Both proposals say "set shard primary, assuming current primary is X."
- The leader must reject the second proposal at proposal time using CAS.
- Without CAS, both get committed and both get applied, resulting in
  two primaries.

With typed entries:
- Both FAILOVER entries get committed in order.
- Apply FAILOVER for replica A: shard has no primary → A becomes primary.
- Apply FAILOVER for replica B: shard already has primary A → no-op.
- The apply logic has domain knowledge to detect the conflict.

This is simpler and more flexible:
- No per-key index/term tracking needed.
- Conflict resolution is in one place (the apply function).
- Apply functions are naturally idempotent.
- New entry types can define their own conflict rules.

The trade-off is that conflicting entries still consume log space even
when their effect is a no-op. This is acceptable because metadata
changes are infrequent.

## PROPOSE and Leader Validation

Followers forward proposals to the leader using the PROPOSE message,
sent on the outbound link to the leader. The leader accepts
proposals with best effort pre-validations — it appends them to the log and
replicates them. Authoritative validation happens at apply time, where the apply
function can detect conflicts and treat them as no-ops.

This design simplifies the leader: it doesn't need to understand the
semantics of each entry type. The leader is a pure log replication
engine. The apply function on each node independently resolves
conflicts using the same deterministic logic, ensuring all nodes
converge to the same state.

### Proposal retry on leader change

A pending proposal stays in the follower's list until the matching
entry is committed and applied. Sending PROPOSE does not remove it.
If the leader dies or a new leader is elected, the proposal is
retried automatically:

- If the follower becomes the new leader, it appends the pending
  proposals to its own log.
- If another node becomes leader, the follower forwards the pending
  proposals to the new leader.

This makes proposals resilient to leader changes. Even if a PROPOSE
was successfully sent but the leader died before committing, the
proposal is retried. Duplicate proposals are harmless because all
entry types are idempotent at apply time.

Pending proposals expire after 3× cluster-node-timeout. This covers
election detection (1–2× node-timeout), the election itself (~1×),
plus margin. If a proposal expires, the client receives a timeout
error.

## Link Identification (HELLO/HI)

HELLO is sent on every new outbound connection. HI is the reply on
the same link. This exchange identifies both sides and occurs on
every connection: initial joins, reconnections, and new links to
nodes learned via AE.

After HI completes, the leader sends AE to bring the peer up to
date. A follower retries any deferred proposals to the leader.

## Cluster Formation (MEET/ADD_ME/WELCOME)

CLUSTER MEET is synchronous from the client's perspective: the command
blocks until the target node has stepped down (can't form a competing
cluster) or until the node is committed in the raft log.

MEET is sent immediately after HELLO on CLUSTER MEET-initiated
connections. The reply is either ADD_ME or WELCOME:

- **MEET → ADD_ME**: The receiver is a singleton leader. It steps
  down to joiner and replies ADD_ME. The sender invites it.
- **MEET → WELCOME**: The receiver is in a cluster (size > 1). It
  replies WELCOME immediately and invites the sender. The sender
  steps down to joiner on receiving WELCOME.

### Unblock conditions for CLUSTER MEET

The client is unblocked when any of these occur:
- **ADD_ME received**: The peer stepped down to joiner — it can't
  form a competing cluster. Safe to proceed with the next MEET.
- **WELCOME received**: We stepped down to joiner — we'll be added
  by the peer's cluster.
- **NODE_JOIN applied** (fallback): When the target node's NODE_JOIN
  entry is applied locally (e.g., for deferred meets forwarded via
  a follower).

All clients that MEET the same address are unblocked together.

### Accepting ADD_ME and WELCOME

ADD_ME and WELCOME answer a MEET, so they are only accepted from a node
with a pending CLUSTER MEET, found by its address, or by its name once the
handshake is done, since the node may announce another address
(`cluster-announce-ip`). Others are ignored, so
a node can't make a singleton step down or invite it to its cluster
without being MEET. A pending MEET stays after its client disconnects, but
not after a restart or CLUSTER RESET.

A pending MEET that is never answered doesn't expire. If its address is
used by another node much later, that node can still make the singleton
step down.

### Why early unblock is safe

The blocking requirement prevents disjoint non-singleton clusters
from forming during chained MEET commands (A→B, B→C, C→D). Early
unblock (on ADD_ME/WELCOME) is safe because once a node steps down
to joiner, it cannot:
- Win an election (no voters know it)
- Commit entries (not a leader)
- Form a cluster independently

The worst case on crash is liveness failure (orphaned joiners), not
safety violation (disjoint clusters). Joiners revert to singleton
leader after 4× cluster-node-timeout — intentionally longer than
the proposal expiry (3× cluster-node-timeout) to avoid a race: if
a re-proposed NODE_JOIN commits and AE is sent to the joiner, the
joiner must still be waiting. If it reverts first, it bumps its
term and rejects AE, potentially disrupting the cluster's leader.

### Deferred MEET

When a joiner receives MEET (e.g., in reverse star formation where
multiple nodes MEET the same target), the MEET is deferred until the
joiner promotes to follower (applies its own NODE_JOIN). At that
point, the node has size > 1 and processes deferred meets by sending
WELCOME and inviting the sender.

### Nodes that MEET each other

Two singletons can MEET each other at the same time, so that each steps
down for the other's MEET and answers it with ADD_ME. Neither is a leader
then, and their own MEETs are no longer pending. A joiner that gets ADD_ME
from the node it stepped down for knows this happened. The one with the
lower node name leads again, as after a joiner timeout but with the cluster
ID it has, sends WELCOME to the other one, and invites it. The other one
ignores the ADD_ME and takes the cluster ID of the WELCOME.

The MEETs can also cross after one side has answered: a singleton leader
gets ADD_ME and invites the node, then reads its MEET in the same event
loop iteration. It is still a singleton, since the NODE_JOIN commits only
in beforeSleep. If it stepped down, the other node, already a joiner,
would get ADD_ME after its own ADD_ME was consumed, and neither would lead
again. So a singleton leader with an uncommitted NODE_JOIN for the sender
answers its MEET with WELCOME instead.

### Cluster ID

Every cluster has a random 64-bit cluster ID, sent in the header of every
message. It tells a node which cluster a message comes from: terms can't,
since each cluster counts its own, and node IDs can't, since a node that was
reset has forgotten all nodes.

- A node creates a new cluster ID when it starts as a new singleton, on
  CLUSTER RESET (soft or hard), and when it gives up joining another cluster
  (joiner timeout). A node that restarts while joining starts as a new
  singleton too, since nodes that are still joining (JOINING) aren't saved in
  nodes.conf, so it also gets a new cluster ID.
- A node takes the cluster ID of the cluster it joins when it steps down to
  joiner: from the MEET it received, or from the WELCOME that answered its
  MEET. The node that keeps leading keeps its cluster ID.
- A singleton can take another cluster ID after nodes stepped down to join
  it with its old one, for example when MEETs run in parallel along a chain.
  It keeps the nodes that answered its MEET with ADD_ME, with the cluster ID
  they took, while it is a singleton. Once it is a leader or a member, it
  sends WELCOME to those with another cluster ID than its own, and a joiner
  takes the cluster ID of a WELCOME from the node it stepped down for. A
  joiner never sends WELCOME, so cluster IDs only come from a cluster, and
  nodes that MEET each other can't pass them back and forth. If the
  singleton gives up joining (joiner timeout), it forgets these nodes: its
  NODE_JOIN proposals for them have expired, and they time out first.
- The cluster ID is saved as `clusterId` in the vars line, and is shown as
  `cluster_raft_cluster_id` in CLUSTER INFO.

A message with another cluster ID is dropped, except for the join handshake
(HELLO, HI, MEET, ADD_ME, WELCOME, MEET_REJECTED), which is how nodes of
different clusters meet. This keeps a node that left a cluster with CLUSTER
RESET from following the old leader, which may still send it AE, votes and
proposals until it forgets the node: before the node MEETs anyone, while its
MEET is unanswered, and after it has stepped down to join another cluster.

A joiner that times out or restarts has a new cluster ID, so it also ignores
the cluster it tried to join. If that cluster commits its NODE_JOIN anyway, it
keeps a member that doesn't respond until it is forgotten, or until it MEETs
the node again, which gives the node that cluster's ID.

A node removed from its cluster with NODE_FORGET is a learner without peers,
and still has that cluster's ID and log. It can't join a cluster until
CLUSTER RESET, also the one it was removed from: CLUSTER MEET fails, and a
MEET from another node is answered with `MEET_REJECTED forgotten`, which
makes that node's CLUSTER MEET fail with a hint to use CLUSTER RESET.
A CLUSTER MEET still pending when the node is removed fails the same way.

### Two singletons meeting

```
  Admin                   Node A               Node B
  client               singleton leader     singleton leader
    |                       |                     |
    |--- CLUSTER MEET B --->|                     |
    |                       |--- HELLO ---------->|
    |                       |<------- HI ---------|
    |                       |--- MEET singleton ->|
    |                       |                     |  Step down to joiner
    |                       |<------ ADD_ME ------|
    |<------- OK -----------|                     |
    |                       |                     |
    |             Propose NODE_JOIN(A) + NODE_JOIN(B)
    |             Commit (quorum=1)               |
    |             Apply: size=2                   |
    |                       |                     |
    |                       |--- AE ------------->|  Apply: promote
    |                       |<-- AE_ACK ----------|  to follower
```

### Singleton joining an existing cluster

```
  Admin                   Node A               Node B
  client               singleton leader       in cluster
    |                       |                     |
    |--- CLUSTER MEET B --->|                     |
    |                       |--- HELLO ---------->|
    |                       |<------- HI ---------|
    |                       |--- MEET singleton ->|
    |                       |                     |  size > 1
    |                       |<----- WELCOME ------|  Invites A
    |                       |                     |
    |              Step down to joiner            |
    |<------- OK -----------|                     |
    |                       |                     |  Leader commits
    |                       |                     |  NODE_JOIN(A)
    |                       |<---- AE ------------|
    |                       |                     |
    |              Apply NODE_JOIN(A)             |
    |              promotes A to follower         |

```

### AE suppression during joining

AE and VOTE_REQ are not sent to nodes that aren't in the raft log
yet. This prevents a race where AE
arrives before MEET on the same link, causing the receiver to step
down prematurely and defer the MEET.

### Membership changes

Membership and voting rights are separate. `NODE_JOIN` adds a node to
the replicated topology as a learner; `ADD_VOTER` and `DEL_VOTER`
change the voting set. `NODE_FORGET` removes either a learner or a
voter. When the removed node is a voter, the voting size is decremented
on apply.

`server.cluster->size` is the number of voters only. Learners remain in
`server.cluster->nodes` so they can receive AE, apply topology entries,
own slots, and act as data primaries or replicas, but they are ignored
for elections, commit quorum, and leader freshness checks.

New peers join as learners, following Ongaro §4.2.1 and the etcd
learner design: the leader replicates log entries to the new node
without increasing the majority required to commit. Once the learner has
caught up to the leader's log, the leader can append `ADD_VOTER` to
promote it to a voting follower.

Not every membership entry is a configuration change. Only entries that
touch `server.cluster->size` are:

| Entry                                | Changes quorum |
|--------------------------------------|----------------|
| `NODE_JOIN ... learner`              | no             |
| `NODE_FORGET` of a learner           | no             |
| `NODE_JOIN ... voter` (self-join)    | yes (size++)   |
| `ADD_VOTER`                          | yes (size++)   |
| `DEL_VOTER`                          | yes (size--)   |
| `NODE_FORGET` of a voter             | yes (size--)   |

Adding or removing a learner does not affect quorum, so the safety
discussion below only applies to the quorum-changing entries.

**Config takes effect on apply, not on append.** Quorum is computed
from `server.cluster->size`, which is updated when NODE_JOIN is
applied (after commit). This differs from Ongaro's single-server
approach (§4.1) where the new configuration takes effect when the
entry is appended to the log.

**Implications of config-on-apply:**

1. Multiple NODE_JOINs can be in flight simultaneously. The leader
   does not need to wait for one to commit before proposing the next.
   This enables fast cluster formation (all nodes invited in one
   batch).

2. NODE_JOIN is committed using the **old** quorum (the cluster size
   before the new node is added). For example, adding D to {A,B,C}
   requires 2 ACKs (majority of 3), not 3 ACKs (majority of 4).

3. If a leader election truncates uncommitted NODE_JOINs, no
   configuration rollback is needed — the config never took effect.
   Affected nodes time out as joiners and revert to singleton leaders.

4. Joint consensus is not needed. The quorum transitions atomically
   at apply time in a single step.

**Comparison to config-on-append (Ongaro §4.1):**

With config-on-append, the new quorum is used to commit the
membership entry itself. This guarantees the new node has the entry
before it takes effect, eliminating any window of reduced redundancy.
However, it adds complexity:

- Only one membership change can be in flight at a time (the leader
  must wait for commit before proposing the next change).
- If the entry is truncated after append but before commit, nodes
  must roll back to the previous configuration.
- The new node must be caught up before the entry is proposed
  (otherwise it can't ACK in time, stalling the commit).

**Safety of committing with old quorum — known limitation:**

After committing NODE_JOIN(F) to {A,B,C,D,E} with old quorum
(3 ACKs), the nodes that have the entry operate at size=6
(quorum=4), while nodes that don't have it still believe size=5
(quorum=3). This split in quorum views can violate safety:

Example (size 5→6): 3 nodes have the entry (size=6 view). The
other 3 nodes don't have it (size=5 view, quorum=3). If 2 of the
3 nodes with the entry crash, the 3 nodes without it can elect a
leader among themselves (they have quorum=3 under their view). That
leader overwrites the entry via log truncation. The committed
NODE_JOIN is lost.

For size 3→4: 2 nodes have the entry (size=4 view). The other 2
don't (size=3 view, quorum=2). If 1 node with the entry crashes,
the 2 without can elect a leader (quorum=2 under their view).

The root cause: nodes disagree on cluster size, leading to two
different quorum calculations coexisting. This is exactly what
Ongaro's config-on-append prevents — by making all nodes adopt the
new config immediately on append, they all agree on quorum.

In practice, this requires crashes within the brief window between
commit and AE delivery. The leader sends AE immediately after
commit, so the window is one network round-trip. Once AE is
delivered, all nodes agree on the new size and the split disappears.

**Worst case if this occurs:** The new node is orphaned — it stepped
down to joiner but its NODE_JOIN was lost. It reverts to singleton
leader after timeout. The CLUSTER MEET client already returned OK,
so the admin believes the node joined. No data loss or split brain
occurs (the node never had slots). The admin can detect the issue
via CLUSTER NODES and retry CLUSTER MEET.

**Accepted tradeoff:** We accept this limitation because:
- The window is extremely brief (one AE round-trip after commit).
- It enables fast cluster formation (multiple NODE_JOINs in flight,
  no need to catch up the new node before committing).
- It avoids the complexity of config-on-append or joint consensus.
- Kafka's KRaft uses the same approach.

**Future fix:** To eliminate this window entirely, use either
config-on-append (Ongaro §4.1, where the new configuration takes
effect on append and its quorum is used for commit) or joint
consensus (§4.3). Both require the new node to receive AE as a
non-voting member before its NODE_JOIN is committed, adding
complexity to the leader's replication logic.

## Failure Detection

The leader tracks `last_ack_time` per peer, updated on every AE_ACK
received. In the leader's cron, if a peer hasn't responded within
`cluster-node-timeout`, the leader proposes a NODE_FAIL entry.

On apply, the FAIL flag is set on the node and slot coverage is
rechecked, transitioning `cluster_state` to `fail` if a node with
slots is down.

When a failed node comes back and sends AE_ACK, the leader proposes
a NODE_RECOVER entry to clear the FAIL flag on all nodes.

### Election timeout

The election timeout is based on `cluster-node-timeout`:
`[T, 2T)` where T = max(cluster-node-timeout, 1000ms). The heartbeat
interval is `election_timeout / 10`, minimum 100ms.

#### Pre-vote and term inflation

Ongaro's dissertation (§9.6) introduces pre-vote to reduce disruption
when a partitioned node rejoins, but it does not spell out the full
election-timeout state machine that production implementations need.
In classic Raft, every election timeout on a follower increments
`currentTerm` and sends RequestVote. A node isolated from the quorum
will therefore bump its term on every timeout even though it can never
win — when it rejoins, its higher term forces the real leader to step
down.

Pre-vote breaks this cycle by separating *connectivity probing* from
*term commitment*. A pre-vote round sends `PRE_VOTE_REQ` with a
*speculative* term of `currentTerm + 1` but does **not** change local
`currentTerm`, `votedFor`, or the on-disk vars line. Only after a
majority grants `PRE_VOTE` does the node call `StartElection()`, which
increments `currentTerm`, votes for itself, and persists the new term
before broadcasting `VOTE_REQ`.

Nodes deny `PRE_VOTE` and `VOTE_REQ` when they still consider the
current leader alive: `last_heartbeat` is younger than one election
timeout. The same log-up-to-date check applies to both message types.

#### Timeout state machine

```
                +----------+
                | FOLLOWER |
                +----------+
                   |    ^
  election timeout |    | pre-vote timeout
                   v    |
              +---------------+
              | PRE_CANDIDATE |
              +---------------+
                   |    ^
   quorum PRE_VOTE |    | election timeout
                   v    |
               +-----------+
               | CANDIDATE |
               +-----------+
                   |
       quorum VOTE |
                   v
               +--------+
               | LEADER |
               +--------+
```

The non-obvious transition is `CANDIDATE -> PRE_CANDIDATE`. After a
split vote, the node has already bumped `currentTerm`; immediately
starting another election would bump it again even if the node cannot
reach a majority. Re-entering pre-vote first confirms that a quorum is
reachable before committing to another term increment.

Pre-vote is an in-memory probe. It uses the speculative term
`currentTerm + 1`, but it does not update or persist `currentTerm` or
`votedFor`. Only `StartElection()` persists a new term and self-vote,
and only after a majority has granted pre-vote.

The leader lease check is shared by pre-vote and real vote requests:
nodes that have heard from the leader within one election timeout deny
both. This keeps a reachable leader stable while still allowing a node
whose pre-vote timed out to fall back to follower and retry later
without inflating its term.

### Backdating on leader election

When a node wins an election, it backdates the old leader's
`last_ack_time` to the time of the last heartbeat received. This
allows the new leader to detect the old leader as failed almost
immediately, without waiting an additional `node_timeout`.

### Multiple simultaneous failures

When the raft leader and another primary fail simultaneously, the
failure detection timelines differ between gossip and raft:

```
Gossip protocol — parallel failure detection:

  Time 0     Leader (L) and Primary (P) both fail
             |
  T          All nodes mark L and P as PFAIL independently
             |
  T+few sec  Gossip propagates PFAIL → FAIL for both L and P
             Replicas of L and P start failover in parallel
             |
  ~T+3s      Both failovers complete

  Total: ~node_timeout + gossip propagation
```

```
Raft protocol — sequential through new leader:

  Time 0     Leader (L) and Primary (P) both fail
             |
  T..2T      Election timeout fires on fastest follower
             New leader (N) elected
             |
  ~T         N backdates L's last_ack_time → proposes NODE_FAIL(L)
             immediately. Replica of L starts failover.
             |
  ~2T        N's last_ack_time for P was set to election time.
             After node_timeout from election, N detects P as failed.
             Proposes NODE_FAIL(P). Replica of P starts failover.

  Total: ~2 * node_timeout for the second failure
```

The gossip protocol detects all failures in parallel after one
`node_timeout`. Raft detects the old leader quickly (backdating) but
other failures take an additional `node_timeout` from the election,
because the new leader has no prior heartbeat history for those nodes.

Note: in gossip, only one failover election can be in progress at a
time (per epoch). When multiple primaries fail simultaneously, their
replicas are staggered using a "failed primary rank" to avoid
collisions. This adds small delays but is still much faster than
raft's sequential detection, since the ranking delays are on the
order of seconds rather than a full `node_timeout`.

### Potential future improvements to simultaneous failure detection

* Heartbeat timestamps in VOTE: To close this gap, voters could include their
  last known `last_ack_time` for each peer in the VOTE response. The new leader
  would use the oldest `last_ack_time` across all voters for each peer, giving
  it a head start on failure detection for all unresponsive nodes — not just the
  old leader. However, this will bloat the heartbeat messages.

* Defer primary failure detection to each shard, using the replication protocol.
  Primaries send PING commands over the replication stream as heartbeats to the
  replicas. If a replica hasn't received one for enough time, it can propose its
  primary as failing to the raft leader.

## Blocking Async Commands

Commands that modify cluster metadata (MEET, ADDSLOTS, REPLICATE,
FORGET, FAILOVER) block the client using `blockClientAsync` before
calling the vtable callback. The callback receives an opaque handle
that wraps the client ID.

When the operation completes (synchronously on the leader for
single-node clusters, or asynchronously after raft commit), the
completion callback looks up the client by ID, sends the reply, and
calls `unblockClientAsync`.

The actual unblock is deferred to `blockedBeforeSleep` (not done
inline from timer or read handlers), matching the pattern used by
modules, WAIT, and all other blocking types. This ensures
`processUnblockedClients` runs in the same event loop iteration.

Key implementation details:
- `call()` leaves `executing_command=1` when a client blocks, so the
  sync/async distinction uses `server.current_client == c` instead.
- `c->duration` is not cleared when blocking (stats are deferred), so
  `updateStatsOnUnblock()` is called before `unblockClient()`.
- `BLOCKED_ASYNC` is allowed for replicated clients (the sync path
  completes immediately inside `call()`).

## Compatibility with CLUSTER SLOTS and CLUSTER SHARDS

`CLUSTER SLOTS` and `CLUSTER SHARDS` report node health and
replication offsets. In gossip, each node's replication offset is
piggybacked on ping/pong messages and stored in `node->repl_offset`.
This is not persisted in nodes.conf — it's purely ephemeral.

The leader learns each follower's replication offset from AE_ACK
messages and updates `node->repl_offset` locally. To propagate
offsets to other nodes, the leader sends REPL_OFFSETS messages. This
is currently done before NODE_FAIL (for failover ranking) and is
planned for when a replica finishes initial sync (offset transitions
from 0 to non-zero).

On the leader, CLUSTER SLOTS and CLUSTER SHARDS show accurate offsets
and health. On followers, remote replicas start with `repl_offset = 0`
(hidden from CLUSTER SLOTS) until the leader broadcasts their real
offset via REPL_OFFSETS. The broadcast is triggered immediately when
a node's offset transitions from 0 to non-zero, and periodically
every 10 seconds.

## Persistence

Raft state is persisted in `nodes.conf`. The file has three sections:

1. **Node lines** — the cluster state snapshot (nodes, slots, replication
   topology) as of `lastApplied`.
2. **Vars line** — `currentTerm`, `lastApplied`, `snapshotTerm`,
   `votedFor`, `raftLeader`.
3. **Log lines** — entries with index > `lastApplied` appended at the end.

Only `currentTerm`, `votedFor`, and the log require persistence for
safety; `commitIndex` is rediscovered from the leader after restart
(Raft paper §5.2, Figure 2).

Log line format:

    log <index> <term> <type> <data>

### Full rewrite

A full rewrite (atomic write to temp file + rename + fsync) is triggered
when:

- `currentTerm` changes (step-down on higher term).
- `votedFor` changes (granting a vote or starting an election).
- An applied entry affects `myself` (SLOT_CHANGE, SET_REPLICA_OF,
  FAILOVER, NODE_JOIN promotion from learner).

A full rewrite updates the snapshot (node lines reflect the current
applied state), updates `lastApplied` in vars, and writes only
unapplied log entries in the tail.

### Append-only

When new log entries arrive (from AE or local proposals), they are
appended to the end of the file with a single batched write + fsync
(deferred to `beforeSleep`). No full rewrite is needed.

**Safety invariant:** The fsync must complete before the AE_ACK reaches
the leader. This is enforced by deferring the success AE_ACK: the AE
handler sets `todo_send_ae_ack` instead of sending immediately, and
`beforeSleep` sends the ACK only after persistence completes. If fsync
is ever moved to a background thread, the ACK must be deferred until
the background fsync completes.

### Startup

On load:

1. Node lines are parsed → cluster state restored (snapshot).
2. Vars line is parsed → `currentTerm`, `votedFor`, `lastApplied` restored.
   `commit_index` is set to `lastApplied`.
3. Log lines are parsed → entries added to the in-memory log.
4. If the node is a replica, replication is started.

The leader will send AE after reconnection, updating `commit_index`.
Entries between `lastApplied + 1` and the new `commit_index` are then
applied.

### Integrity checks

Each log line includes a CRC64 checksum as its first field:

    log <crc64hex> <index> <term> <type> <data...>

The CRC covers the payload (everything after the checksum field). On
load, each line is validated:

- **CRC matches** → accept the entry (regardless of trailing `\n`)
- **Invalid + no trailing `\n`** → discard (last line, short write from
  crash during append; safe because AE_ACK is sent only after fsync)
- **Invalid + trailing `\n`** → fatal (complete line is corrupted)
- **Index gap between valid entries** → fatal (missing entry)

The snapshot section (node lines + vars) is protected by a separate
`crc` line written between vars and log lines.

After loading, a full rewrite is always scheduled to produce a clean
file (removes any incomplete trailing line).

### File format

The node lines share the same format as the gossip protocol (code
reuse), but the vars and log lines are raft-specific. The file is not
compatible between protocols — switching from gossip to raft (or vice
versa) requires removing nodes.conf.

## Log compaction and snapshots

### Conceptual model

The `nodes.conf` file IS the snapshot. The node lines represent the
fully applied cluster state at `lastApplied`. Entries at or before
`lastApplied` are not stored — only their cumulative effect (the cluster
state) is retained. Entries after `lastApplied` are stored as log lines.

This corresponds to the Raft paper's snapshot mechanism (§7), where:

- **`lastApplied`** = `lastIncludedIndex` (last entry in the snapshot)
- **`snapshotTerm`** = `lastIncludedTerm` (term of that entry)

`snapshotTerm` is needed because the entry at `lastApplied` is no longer
in the log. When the leader sends AE whose previous entry is the one at
`lastApplied`, the follower verifies its term against `snapshotTerm`.

Note: the standard Raft paper persists the full log (or log from the
snapshot point). We don't — we only persist entries after `lastApplied`.
This is why `snapshotTerm` must be explicitly stored in the vars line,
whereas in a textbook implementation it could be read from the log.

Terms start at 1, so a term of 0 always means an unknown entry. A node
refuses to start if `nodes.conf` contains a log entry with term 0, has
`lastApplied` without `snapshotTerm`, or has a `currentTerm` lower than
`snapshotTerm`.

### In-memory log trimming

Each node trims applied entries from its in-memory log to bound memory
usage. It keeps the 64 most recent applied entries, so that slow
followers can catch up through normal AE, and trims in batches when
there are more than 128. The term of the last trimmed entry is
remembered, so a follower can still be checked against the entry just
before the first one in memory.

A follower rejects an AE whose previous entry it doesn't know, and only
appends entries that directly follow its last log entry, so its log
never has gaps. On rejection, the leader steps back, and once it needs
an entry it has trimmed, it sends a snapshot instead.

### InstallSnapshot

When a follower needs entries that the leader has trimmed, the leader
sends `INSTALL_SNAPSHOT` instead of AE. The message contains:

    INSTALL_SNAPSHOT <leader-id> <term> <last-index> <last-term>
    <node line 1>
    <node line 2>
    ...

The follower processes the snapshot by:

1. Checking all node lines before changing anything. If a line is
   invalid, for example because it has an unknown flag, or the sender
   isn't included, the snapshot is rejected with a failed AE_ACK and the
   follower keeps its state.
2. Replacing its cluster state with the node lines: nodes are created or
   updated, and nodes not present in the snapshot are removed.
3. Updating local state for slots whose owner changed, as when applying
   a slot change: completed importing and migrating markers are cleared,
   and keys in slots it no longer owns are deleted.
4. Promoting from joiner to follower if its own NODE_JOIN is included.
5. Setting `lastApplied` and `snapshotTerm` to the snapshot's values,
   clearing the in-memory log (all entries are superseded), and
   recomputing the number of voters (quorum).
6. Scheduling an automatic failover if it is a replica and its primary
   is failed in the snapshot.

Slot migration markers (`[slot->…]` and `[slot-<-…]`) aren't part of the
snapshot, since they are local to a shard and propagated through
replication.

The leader keeps resending the snapshot until the follower acknowledges
that it has installed it, at most every half node timeout. A lost
snapshot is therefore resent, but a slow follower doesn't get one on
every heartbeat.

### No-op entry on election

When a new leader is elected, it appends a no-op entry in its own term.
This serves two purposes (Raft paper §5.4.2, §8):

1. **Commit previous-term entries**: A leader cannot commit entries from
   prior terms by replica counting alone. The no-op in the current term
   carries older entries to commitment.
2. **Establish the new term in the log**: After the no-op is committed,
   `snapshotTerm` equals `currentTerm` in steady state, simplifying
   reasoning about the compaction boundary.

## Shard Epoch

Raft ensures entries are applied in a total order, but ordering alone
is not sufficient to prevent stale mutations from corrupting cluster
state. When concurrent operations target the same shard (e.g., a slot
migration racing with a failover), a committed entry may carry
assumptions about shard topology that are no longer true by the time
it is applied. Without additional application-level state to fence
against these stale updates, the apply logic can produce
inconsistencies — such as moving a slot to a node that no longer owns
the corresponding keys.

A shard-epoch is a per-shard monotonically increasing counter stored
in the raft protocol state. It is bumped each time membership or
leadership of the shard changes. Such entries include the shard's
current epoch at proposal time. Epoch is validated at prepare time
and at apply time. If the epoch has advanced past the value in the entry,
the entry is stale and is ignored.

### Example: slot migration racing with failover

```
1. Slot migration starts: keys transferred from shard A to shard B.
2. Primary of shard A fails. FAILOVER entry is proposed.
3. Migration is rolled back (keys stay on shard A's new primary).
4. SLOT_CHANGE entry (assigning slot to shard B) was proposed before
   the failover and appears after FAILOVER in the log.
5. Without shard-epoch: SLOT_CHANGE applies, slot moves to shard B,
   but keys are on shard A. Data and ownership are out of sync.
6. With shard-epoch: FAILOVER bumped shard A's epoch. SLOT_CHANGE
   carries the old epoch, so it's a no-op. Slot stays on shard A.
```

### Validation

Epoch validation happens at two points:

1. **Pre-validation on the leader** — before appending to the log.
   This is a best-effort optimization that rejects obviously stale
   proposals early, saving log space and replication bandwidth. It
   performs a read-only check without bumping the epoch.

2. **Apply-time validation** — the authoritative check. Each apply
   function validates the entry's epoch against the current shard
   epoch. On match (or epoch 0 for a new shard), the epoch is bumped
   and the entry is applied. On mismatch, the entry is a no-op and
   the error is propagated to the caller's callback.

### Retry on stale epoch

Proposals rejected due to a stale shard epoch are automatically retried
with a fresh epoch (up to 5 attempts):

- **SET_REPLICA_OF / NODE_FORGET / FAILOVER (force) / SLOT_CHANGE** —
  the proposal is rebuilt with current epoch(s) and re-submitted.

- **Automatic failover** — if the FAILOVER proposal is rejected, the
  failover is re-scheduled (via `todo_schedule_failover`) as long as
  the primary is still failed. The next attempt uses the current epoch.
  For automatic failover, no cap on retry attempt to avoid leaderless shard.

Only `STALE_SHARD_EPOCH_REJECTION_MSG` triggers retry. Other errors
(format errors, invalid state) are forwarded to the client immediately.

When the leader rejects a forwarded proposal at pre-validation, it sends
a `REJECT <reason> <type> <data...>` message back. The reason is a token:
`conflict` (stale epoch, retryable), `transfer` (retried with the new
leader) or `rejected` (permanent error).

### Entries that don't carry an epoch

- NODE_FAIL / NODE_RECOVER 
- NODE_INFO, NODE_JOIN

## Leader Transfer

On graceful shutdown, the leader sends a `TIMEOUT_NOW` message to the
follower with the highest `match_index`. The message is flushed
synchronously to the socket before shutdown proceeds. The target
immediately starts a real election (skipping pre-vote) without waiting
for the election timeout.
(See Ongaro dissertation §3.10.)

When `CLUSTER FORGET` targets the leader, the `NODE_FORGET` proposal is
forwarded to the leader like any other. The leader validates it, starts
a leadership transfer instead of appending it, and replies `REJECT` with
the reason `transfer`. Since the target skips pre-vote, the leader only
sends `TIMEOUT_NOW` once the target's `match_index` has reached the
leader's last log index. If that doesn't happen within the node timeout,
the transfer is abandoned and the leader stays leader. After sending
`TIMEOUT_NOW`, the leader doesn't append new entries until it steps down
or the transfer times out, so the target's log stays complete for the
election. The proposing node keeps the proposal pending. It is resent to
the new leader after the leader change, or to the same leader on
reconnect, which starts a new transfer. Otherwise it times out.

Nodes in handshake, learners and nodes not yet in the raft log are
excluded as transfer targets.

## Future Work

- Automatic learner promotion (promote the first 5 or 7 nodes to voters).
- Chained learner replication.
- Balancing voters over availability zones: the leader can use the
  per-node availability-zone info to add/remove voters so that voters
  are spread across at least 3 zones, letting the cluster survive a
  single zone outage.
- Safety regarding membership changes (use new quorum).
- Cluster merging via MEET: when two independently configured clusters
  are joined via CLUSTER MEET, the clusters should merge, either
  atomically or not.
