# Cluster Raft Design

## Overview

Cluster Raft is an alternative cluster bus protocol for Valkey that uses
Raft consensus for all cluster metadata changes. It replaces the gossip
protocol's eventually-consistent model with strong consistency.

Enabled via `cluster-protocol raft` (mutually exclusive with gossip).

## Wire Format

Binary header (8 bytes): `"RAFT" + uint32 BE totlen`.
Payload: space-separated text. First token is the message type.
Multi-line messages use `\n` to separate the header line from entry lines.

Messages:

```
HELLO <node-id> <address> <cluster-id>
    First message on every outbound link. Identifies the sender, and
    the cluster it's in (see Cluster ID).

HI <node-id> <address> <cluster-id>
    Immediate reply to HELLO, sent on the same inbound link.
    Identifies the sender and completes the identification handshake.

MEET fresh|cluster
    Sent after HELLO on CLUSTER MEET-initiated connections. Declares
    the sender's cluster status: "fresh" means it's in a fresh
    cluster, the one it created, which no other node has been in, and
    "cluster" means that it's in a cluster with other nodes (or was, if
    the others have been removed). The receiver decides based on its own
    status (see Cluster Formation below).

ADD_ME
    Reply to MEET: "I stepped down to joiner, please add me to your
    cluster." Typically sent by a new node that received MEET.

WELCOME
    Reply to MEET: "I'll add you to my cluster." The receiver, typically
    a new node, steps down to joiner and waits for the leader to add it.

MEET_REJECTED [forgotten]
    Reply to MEET: "We're both in a cluster, and I can't merge them."
    With "forgotten": "I was removed from my cluster, reset me first."
    The CLUSTER MEET client receives an error.

JOINED <cluster-id>
    Sent on all links by a node that joins another cluster and takes
    its cluster ID, since its peers got its old one in HELLO or HI
    (see Cluster ID).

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
    after its whole log unless it reuses an in-flight quorum change).
    One such entry completes every eligible identical proposal. A follower
    can still match an older identical entry that was committed before the
    proposal, if it hadn't learned that yet.

REJECT <reason> <index> <entry>
    Reply to PROPOSE when the leader's pre-validation fails. <reason> is
    "transfer" (leader transfer in progress; retry with the new leader),
    "rejected" (return an error), "retry-after" (resend the same proposal once
    <index> is applied) or "conflict" (once <index> is applied, re-evaluate the
    proposal against the current state before proposing again).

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
    changes between 0 and non-zero. Also sent to a node when it starts
    replicating the leader's log. This message and the periodic one
    leave out the nodes that haven't acked an AE since the leader was
    elected. Also sent before NODE_FAIL to provide replicas with
    sibling offsets for failover ranking.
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
  after 6T if it has not been added, where
  T = max(`cluster-node-timeout`, 1000ms).
- **Learner**: A non-voting member that receives and applies the Raft
  log but is not counted for elections or commit quorum. Learners can
  own slots and act as data primaries or replicas.
- **Follower**: Participates in elections and counts for quorum.
  Promoted from learner by ADD_VOTER after catching up with the log.
- **Pre-candidate**: Runs a pre-vote round without incrementing term.
  Reverts to follower if no quorum is reached within one election timeout
  (see [Timeout state machine](#timeout-state-machine)).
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
sent on the outbound link to the leader. The leader pre-validates each
proposal before appending it to the log. On a shard epoch conflict, the
leader rejects the proposal and tells the proposer which log index to
apply before retrying.

Apply-time validation remains authoritative. Each node resolves conflicts
using the same deterministic logic, ensuring all nodes converge to the
same state.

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

Pending proposals expire 2T after the last send to allow time for a
leader election and commit. Resending restarts this timeout, up to a
total of 5T from proposal creation. If a proposal expires, the client
receives a timeout error.

The `NODE_JOIN` of an invited node is kept until the cap. No client waits
for it and the node doesn't ask again, so it's kept as long as the node
waits to join.

## Link Identification (HELLO/HI)

HELLO is sent on every new outbound connection. HI is the reply on
the same link. This exchange identifies both sides and occurs on
every connection: initial joins, reconnections, and new links to
nodes learned via AE. HELLO is the first message on the link, since
the receiver drops other messages until it knows the sender (see
Cluster ID).

A member's address comes from the Raft log. Its HELLO is only a hint for
where to connect, which the leader needs to reach a node that has moved:
committing the new address can require an ACK from that node. For a node
that isn't a member yet, NODE_JOIN has the address from its HELLO or HI.

The leader waits for HI before sending AE or INSTALL_SNAPSHOT on a new
outbound link. A follower retries any deferred proposals when it receives
HI from the leader.

A HI with another node ID than the node the link is to comes from another
node at its address, e.g. a node that was reset. The link is dropped, and
the leader fails the node, unless it has another address to try.

## Cluster Formation (MEET/ADD_ME/WELCOME)

CLUSTER MEET is synchronous from the client's perspective: the command
blocks until the target node has stepped down (can't form a competing
cluster), until the node is committed in the raft log, or until the
target node is dropped without an answer.

MEET is sent immediately after HELLO on CLUSTER MEET-initiated
connections. The reply is ADD_ME, WELCOME or MEET_REJECTED:

- **MEET → ADD_ME**: The receiver is the singleton leader of a fresh
  cluster (see Cluster ID). It steps down to joiner and replies ADD_ME.
  The sender invites it.
- **MEET → WELCOME**: The receiver is in a cluster, or was in one with
  other nodes. It replies WELCOME immediately and invites the sender.
  The sender steps down to joiner on receiving WELCOME. If the sender is
  already in the same cluster, WELCOME only unblocks the client.
- **MEET → MEET_REJECTED**: The two nodes can't form a cluster right now.

### Unblock conditions for CLUSTER MEET

The client is unblocked when any of these occur:
- **ADD_ME received**: The peer stepped down to joiner — it can't
  form a competing cluster. Safe to proceed with the next MEET.
- **WELCOME received**: We stepped down to joiner — we'll be added
  by the peer's cluster — or we're already in it.
- **NODE_JOIN applied** (fallback): When the target node's NODE_JOIN
  entry is applied locally (e.g., for deferred meets forwarded via
  a follower).
- **Joined through a snapshot**: When a joiner installs a snapshot
  that has the target node (e.g., when the WELCOME was lost). Not for
  a node that isn't in the snapshot, which hasn't answered.
- **MEET_REJECTED received**: The client gets an error.
- **Target node dropped**: Nobody is left to answer, e.g. when the
  handshake timed out. The client gets an error.

Several clients can wait for the same node, and all are unblocked.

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
leader after 6T. This gives a retried NODE_JOIN up to its 5T proposal
cap and leaves time for the joiner to receive the committed entry.
If it reverts first, it still joins: it's still in a fresh cluster,
so it steps down and takes the cluster's ID and term from the AE
instead of rejecting it for its higher term (see Cluster ID).

### Repeated MEET

If the link drops before a MEET is answered, the sender reconnects and
sends it again, since the answer may have been lost.

A joiner remembers the node it stepped down for and that node's cluster
ID. If its ADD_ME was lost, or the NODE_JOIN proposed for it expired, it
replies ADD_ME again to a MEET from that node, or from another node in the
same cluster. So the admin can also repeat CLUSTER MEET without waiting for
the joiner to revert to singleton leader. This doesn't extend its 6T: two
nodes that MEET each other at the same time both become joiners, and have to
revert before another MEET can join them. Once the joiner has taken a cluster
ID, it defers these MEETs too.

### Deferred MEET

When a joiner receives any other MEET (e.g., in reverse star formation where
multiple nodes MEET the same target), the MEET is deferred until the
joiner promotes to follower (applies its own NODE_JOIN). At that
point, the node is in a cluster and answers deferred meets like any
MEET: a sender in a fresh cluster gets WELCOME and is invited, and a
sender in another cluster gets MEET_REJECTED. A sender that is already
in the cluster the node joined gets WELCOME.

### Cluster ID

Every cluster has a random 64-bit cluster ID. It tells a node which cluster
a message comes from: terms can't, since each cluster counts its own, and
node IDs can't, since a reset node has forgotten all nodes. A new node
creates one for the singleton cluster it starts as, and CLUSTER RESET
creates a new one. Otherwise it's kept, also across restarts, until the
node joins another cluster.

Nodes send their cluster ID in HELLO and HI, and keep their peers' IDs.
Messages from a peer in another cluster are dropped, except for the join
handshake. So a node that left a cluster doesn't follow its old cluster.

CLUSTER RESET, soft or hard, also gives the node a new node ID, so the old
cluster can't mistake it for its old member, like a new member in etcd or
a new directory ID in KRaft. The node leaves its cluster first, see
[Leaving with CLUSTER RESET](#leaving-with-cluster-reset). If it resets
without leaving, the old member fails like any node that is gone.

#### Joining another cluster

A fresh cluster is the singleton cluster a node created, which no other
node has been in. Only a node in a fresh cluster joins another cluster: it
takes the cluster ID and term of the first leader that sends it AE or
INSTALL_SNAPSHOT. That's safe because a leader only sends them to nodes in
its log, after HI has confirmed the node ID, and a node only gets into the
log through a MEET handshake with it. So no join state needs to be kept.
The node tells its peers its new ID with JOINED.

A node that isn't in a fresh cluster may still be in another cluster's log,
e.g. after MEETing two clusters, so it needs CLUSTER RESET before it can
join another cluster, as in etcd and KRaft. A node removed with NODE_FORGET
is in that state: it rejects MEET until CLUSTER RESET.

### Two singletons meeting

```
  Admin                   Node A               Node B
  client               singleton leader     singleton leader
    |                       |                     |
    |--- CLUSTER MEET B --->|                     |
    |                       |--- HELLO ---------->|
    |                       |<------- HI ---------|
    |                       |--- MEET fresh ----->|
    |                       |                     |  Step down to joiner
    |                       |<------ ADD_ME ------|
    |<------- OK -----------|                     |
    |                       |                     |
    |             Propose NODE_JOIN(A) + NODE_JOIN(B)
    |             Commit (quorum=1)               |
    |             Apply: size=2                   |
    |                       |                     |
    |                       |--- AE ------------->|  Take A's cluster ID
    |                       |<-- JOINED ----------|
    |                       |<-- AE_ACK ----------|  Apply: promote
    |                       |                     |  to follower
```

### Singleton joining an existing cluster

```
  Admin                   Node A               Node B
  client               singleton leader       in cluster
    |                       |                     |
    |--- CLUSTER MEET B --->|                     |
    |                       |--- HELLO ---------->|
    |                       |<------- HI ---------|
    |                       |--- MEET fresh ----->|
    |                       |                     |  Not a fresh cluster
    |                       |<----- WELCOME ------|  Invites A
    |                       |                     |
    |              Step down to joiner            |
    |<------- OK -----------|                     |
    |                       |                     |  Leader commits
    |                       |                     |  NODE_JOIN(A)
    |                       |<---- AE ------------|
    |              Take the cluster's ID          |
    |                       |---- JOINED -------->|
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

| Entry                             | Effect on voting set |
|-----------------------------------|----------------------|
| `NODE_JOIN ... learner`           | Unchanged            |
| `NODE_FORGET` of a learner        | Unchanged            |
| `NODE_JOIN ... voter` (self-join) | Adds one voter       |
| `ADD_VOTER`                       | Adds one voter       |
| `DEL_VOTER`                       | Removes one voter    |
| `NODE_FORGET` of a voter          | Removes one voter    |

The leader allows **at most one unapplied change to the voting set at a time**.
A retry with the same entry type and payload reuses the existing entry.
A different voter change waits until the leader applies the first one.
Multiple learner joins can be in flight together, including while a voter
change is pending, because they leave the voting set unchanged.

The leader commits a voter change with a majority of the **old** voting
set. Each node starts using the new set when it applies the committed
entry. For example, the leader can commit the promotion of a fourth
voter once two of the three existing voters have the entry. After the
leader applies it, the quorum for new entries is three of four.

Ongaro describes switching configurations when the entry is appended.
Valkey follows etcd's approach for single-voter changes. Switching on
apply is safe here because adding or removing one voter guarantees that
every majority of the old set intersects every majority of the new set.
See [Ongaro's dissertation, §4.1](https://github.com/ongardie/dissertation/blob/master/online.pdf)
and the [etcd Raft implementation notes](https://github.com/etcd-io/raft#implementation-notes).

`CLUSTER FORGET` can shrink the voting set to a single voter. In a
two-voter cluster, both voters must participate to commit the removal.
If one is down, the remaining voter cannot commit its removal or any
other new entry.

#### Leaving with CLUSTER RESET

A member that is reset leaves its cluster first. It proposes `NODE_FORGET`
for itself and resets when the entry is applied. Otherwise the leader
keeps sending it the log, which adds it back with its old role.

A primary can't be forgotten while it has slots or replicas, so it hands
them over first, with writes paused. With replicas, it waits up to the
manual failover timeout for a replica that has acked all its writes, and
proposes `FAILOVER` to it. Without replicas, it proposes a `SLOT_CHANGE`
that unassigns its slots. A reset primary ends up without slots and
replicas with the gossip bus too.

A leader commits its own removal and then steps down (Ongaro §4.2.2). It
sends the commit to all nodes before it leaves, and they elect a new
leader after an election timeout. With exactly two voters, the other
voter can't win an election before it knows that the removal is
committed, so the leader hands over leadership first, as for
`CLUSTER FORGET`. If the other voter hands leadership over while the node
itself is leaving, the other voter is leaving too. The node then keeps
the leadership and waits for the other voter's removal. The only voter of
a cluster with other members can't be reset.

If the cluster doesn't answer in time, a soft reset fails and the node
stays a member: a timeout doesn't tell that the quorum is lost for good,
and without this voter the cluster may never get a quorum again. A hard
reset goes on without leaving. It is the way out of a cluster that has
lost its quorum.

#### Voter management

The leader manages the voting set automatically, one `ADD_VOTER` or
`DEL_VOTER` at a time. Each node has a policy controlled with a config
directive `cluster-voter auto|yes|no` (default `auto`) which declares the
node's wish and reaches the leader through the Raft log.

The leader aims for an odd number of voters, at most five. An odd voting
set tolerates as many failures as the next larger even set, and a commit
needs fewer acknowledgements. Members with policy `auto` or `yes` are
eligible, including failed ones, so a failure never lowers the target:

| Eligible members | Target voters |
|------------------|---------------|
| 1–2              | 1             |
| 3–4              | 3             |
| 5 or more        | 5             |

The leader promotes learners and demotes surplus `auto` voters to reach
the target. A failed voter keeps its vote until a learner can replace it.

With `yes`, a member becomes a voter even above the target. With `no`,
it stays a learner, and a leader with `no` hands over leadership to
another voter first.

With 3 to 64 known availability zones among healthy, willing members,
the leader prefers to promote `auto` learners from zones with fewer voters.
If one zone holds a majority, the leader can adjust the voting set even after
reaching the target.
For example, balancing stops at 2/2/1 because losing any one zone leaves at
least three of the five voters. With more than 64 zones, the leader skips
zone balancing and follows the usual voter policy.

## Leader Election

If the Raft leader is also a primary and fails, its replicas need a
new leader to commit NODE_FAIL before they can start failover. Raft
starts the election early so it can finish by the time the
[node failure timeout](#node-failure-detection) expires at
T = max(`cluster-node-timeout`, 1000ms).

A follower starts a pre-vote after a randomized election timeout in
`[T/2, 3T/4)`. The leader sends heartbeats every T/8, rounded down to
whole cluster cron ticks (minimum one tick, 100ms). This leaves room
for four heartbeats before the earliest election timeout. Both
intervals follow changes to `cluster-node-timeout` on the next tick.

While a voter recognizes a leader, it rejects pre-vote and vote
requests for T/2 after the last AE or snapshot from that leader.
This lease matches the minimum election timeout so voters that lost
contact at the same time can grant the first pre-vote.

The leader steps down after T/2 minus one heartbeat interval without
acknowledgments from a quorum. The heartbeat interval allows for ACK
latency before the earliest election timeout.

### Pre-vote and term inflation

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

For both `PRE_VOTE_REQ` and `VOTE_REQ`, the candidate's log must be
at least as up to date as the voter's.

### Timeout state machine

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

If the pre-vote times out, the node returns to follower and waits
for another randomized election timeout before retrying, without
incrementing its term.

## Node Failure Detection

The Raft leader tracks `last_ack_time` for each primary and replica,
updating it on each AE_ACK. After T/2 without a response, the leader
drops stale outbound links to allow time to reconnect. After T
without a response, it proposes NODE_FAIL for that node.

Applying NODE_FAIL sets the node's FAIL flag and triggers a slot
coverage check. If the failed node owns slots and the cluster requires
full coverage, `cluster_state` changes to `fail`. A failed primary that
owns slots also rejects writes locally when full coverage is disabled.
Replicas of a failed primary can schedule automatic failover once they
apply NODE_FAIL.

When a failed node comes back and sends AE_ACK, the leader proposes
a NODE_RECOVER entry to clear the FAIL flag on all nodes. If that node
becomes leader first, it appends its own recovery entry. Its replicas
defer automatic failover while it is leader, giving recovery time to commit.

### Writes in a minority partition

An isolated primary may never receive its own NODE_FAIL entry.
It rejects writes 3T/4 after its last AE or snapshot. A former
leader counts from its last quorum ACK.

This ensures the primary stops accepting writes before a replica
takes over, assuming bounded clock drift and no process stalls.

On rejoin, the node keeps writes blocked until it has caught up with
the committed Raft log, including any failover that occurred while it was isolated.

### Backdating on leader election

The new leader backdates the old leader's `last_ack_time` using its
last contact, including any vote replies. It limits the backdate to
T/2 because the old leader may have stayed in touch with a quorum.

### Multiple simultaneous failures

The timelines below assume the Raft leader and another primary fail
just after a heartbeat and `cluster-node-timeout` is at least 1000ms.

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

  Time 0      Leader (L) and Primary (P) both fail
              |
  T/2..3T/4   Fastest follower starts pre-vote.
              New leader (N) elected a few round trips later.
              |
  T..5T/4     N proposes NODE_FAIL(L), T/2 after the election.
              Replica of L starts failover after commit.
              |
  3T/2..7T/4  N proposes NODE_FAIL(P), T after the election, since P's
              timer started then. Replica of P starts failover after commit.

  A split vote delays the election and both NODE_FAIL proposals by up to
  3T/4 per round.
```

The gossip protocol detects all failures in parallel after one
`node_timeout`. Raft can backdate the old leader's last contact but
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
FORGET, FAILOVER, RESET) block the client using `blockClientAsync` before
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
offsets to other nodes, the leader sends REPL_OFFSETS messages, as
described below. Before NODE_FAIL, it also sends them to the replicas
of the failing primary for failover ranking.

On the leader, CLUSTER SLOTS and CLUSTER SHARDS show accurate offsets
and health. On followers, remote replicas start with `repl_offset = 0`
(hidden from CLUSTER SLOTS) until the leader broadcasts their real
offset via REPL_OFFSETS. The broadcast is triggered immediately when
a node's offset changes between 0 and non-zero, and periodically
every 10 seconds. A node that starts replicating the leader's log,
such as after a restart or when it joins, is sent the offsets the
leader knows right away, so it doesn't wait for the periodic
broadcast. The leader knows the offset of a node once it has acked
an AE since the leader was elected.

## Persistence

Raft state is persisted in `nodes.conf`. The file has three sections:

1. **Node lines** — the cluster state snapshot (nodes, slots, replication
   topology) as of `lastApplied`.
2. **Vars line** — `currentTerm`, `lastApplied`, `snapshotTerm`,
   `votedFor`, `raftLeader`, `clusterId`, `freshCluster`.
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

The leader retries an unacknowledged snapshot at most once per half node
timeout on the same link. After reconnecting, it can resend the snapshot
as soon as it receives HI.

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
   A read-only check without bumping the applied epoch. The leader also
   considers unapplied entries that would advance the shard epoch
   (`FAILOVER`, `SET_REPLICA_OF`, `NODE_FORGET`), so it can reject a
   proposal that would have applied if such an entry is later skipped.
   The rejection tells the proposer which index to apply before it
   retries (see Retry on stale epoch).
   `SLOT_CHANGE` only checks the epoch, so concurrent slot moves still pass.

2. **Apply-time validation** — the authoritative check. Each apply
   function validates the entry's epoch against the applied shard
   epoch. On a match (or epoch 0 for a new shard), the entry takes
   effect. On a mismatch, the entry is skipped and the proposer can retry.

### Retry on stale epoch

After applying the conflicting index, the proposer rechecks the original
request against its current state. For example, `ADDSLOTS 42` and
`SETSLOT 42 NODE <myself>` can produce the same entry. If we now own slot
42, the former reports a busy slot and the latter can succeed without
a change, since the slot is already ours.

If the checks pass, the proposer rebuilds the entry using the current
source owner and shard epochs. A skipped or overwritten entry can leave
the epoch unchanged. The pending request keeps its original timeout and
budget of ten conflict retries. A `retry-after` wait for a membership
change resends the same entry without spending that budget.

A stale atomic slot import fails because its handoff may no longer be
valid. Automatic failover returns to the scheduler, which can try again
if the primary is still failed. A manual failover requires the original
primary and shard, and a coordinated failover must still be within its
pause window at the agreed replication offset.

### Entries that don't carry an epoch

- NODE_FAIL / NODE_RECOVER 
- NODE_INFO, NODE_JOIN

## Leader Transfer

For shutdown, `CLUSTER FORGET`, `CLUSTER RESET`, and voter reconciliation,
the leader selects the voter with the highest `match_index` among peers with a
connected link and a voter policy of `yes` or `auto`. It skips failed
nodes and nodes in handshake.

On graceful shutdown, the leader sends `TIMEOUT_NOW` to the selected
voter if one is available. The message is flushed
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

## Future Work

- Chained learner replication.
- Cluster merging via MEET: when two independently configured clusters
  are joined via CLUSTER MEET, the clusters should merge, either
  atomically or not.
