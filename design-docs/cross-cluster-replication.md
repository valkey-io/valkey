# Valkey Cross Cluster Replication design

## Status and open questions

This design is a work in progress. V1 streams from the current upstream shard primary.
The feature request and the follow-up proposal for replica sources are tracked separately. [CCR tracking issue](https://github.com/valkey-io/valkey/issues/3066) · [Replica sources](https://github.com/valkey-io/valkey/issues/6002)

- What durable evidence can a newly promoted shard use to reestablish its write fence or a pending slot grant?
- How should a full sync reconstruct an interrupted slot handoff when a migration marker is outside the backlog?
- What wire format should carry the migration markers and downstream handoff messages?

# Table of contents

- [Status and open questions](#status-and-open-questions)
- [Introduction](#introduction)
  - [CCR rules](#ccr-rules)
  - [Definitions](#definitions)
- [Valkey commands](#valkey-commands)
  - [`CLUSTER SLOTDIFF`](#cluster-slotdiff)
    - [Slots and shards match](#slots-and-shards-match)
    - [Shard number mismatch](#shard-number-mismatch)
    - [Shards match but slots mismatch](#shards-match-but-slots-mismatch)
    - [Align slot ownership before enabling CCR](#align-slot-ownership-before-enabling-ccr)
  - [`CLUSTER SHARDWRITEMODE`](#cluster-shardwritemode)
  - [`CLUSTER SHARDREPLICATE`](#cluster-shardreplicate)
    - [Detaching and changing the upstream](#detaching-and-changing-the-upstream)
  - [`CLUSTER MYSHARD`](#cluster-myshard)
    - [Discovering the upstream shard over IPv4 or IPv6](#discovering-the-upstream-shard-over-ipv4-or-ipv6)
  - [`CLUSTER CCRINFO`](#cluster-ccrinfo)
    - [Upstream view of multiple downstream shards](#upstream-view-of-multiple-downstream-shards)
    - [Downstream view of its upstream shard](#downstream-view-of-its-upstream-shard)
- [Shard configuration persistence](#shard-configuration-persistence)
- [Version compatibility](#version-compatibility)
- [CCR authentication](#ccr-authentication)
- [Connection management](#connection-management)
  - [Transient disconnect](#transient-disconnect)
  - [Sustained disconnect](#sustained-disconnect)
  - [Resuming the stream](#resuming-the-stream)
- [Failover](#failover)
  - [Intra-cluster failover](#intra-cluster-failover)
  - [Cross-cluster failover and emergency detach](#cross-cluster-failover-and-emergency-detach)
  - [Coordinated switchover](#coordinated-switchover)
- [Slot migration during CCR](#slot-migration-during-ccr)
  - [When downstream B may serve the slot](#when-downstream-b-may-serve-the-slot)
  - [Example messages for one slot move](#example-messages-for-one-slot-move)

# Introduction

This proposal describes how two independent Valkey clusters can replicate data from one cluster to the other, similar to [cross-cluster replication in OpenSearch](https://docs.opensearch.org/latest/tuning-your-cluster/replication-plugin/index/).
Replication is enabled one shard at a time and is one direction only (Active - Passive) using Valkey existing async replication mechanism.
A common disaster recovery use case is keeping a copy of a Valkey cluster’s data in a second geographic region.
Applications can read from the downstream cluster locally, and operators can switch writes to it during planned maintenance or disaster recovery.
This design adds commands for pairing and inspection, and a protocol for moving a slot migration info over replication between clusters while the two replication streams can lag independently.

## CCR rules

- At attachment, both clusters must have the same shard count and matching slot ranges on paired shards.
- Local replica counts may differ.
- Each shard keeps its native ID and both upstream and downstream record paired shard IDs.
- Each upstream shard can pair with one shard in several downstream clusters, and the control plane coordinates attachment and verifies that every intended shard pair is attached.
- Each upstream primary feeds its local replicas using ordinary in-cluster replication and separately sends the same ordered replication history over a separate connection to its paired downstream primary.
- Each downstream primary feeds its own local replicas.
- Matching slot check within a cluster prevents pairing two shards in the same downstream cluster to one upstream shard.
- Because shards attach independently, one upstream shard can be paired with its intended downstream shard while another is still unpaired or paired with a shard in a different downstream cluster.
- Before declaring setup complete, the control plane must verify that every participating upstream shard is paired with its intended counterpart in the intended downstream cluster.
- Valkey enforces shard write mode, validates peer shards, reconnects streams and owns each local slot map.
- The operator or control plane provisions the clusters, prepares their slot layouts, authorizes attachment and chooses when to reverse CCR.
- Cluster-bus traffic stays within each cluster.


## Definitions

| Term | Definition |
|---|---|
| Cross-cluster replication (CCR) | Asynchronous replication between independent Valkey clusters (upstream and downstream), using a separate stream for each paired upstream and downstream shard. |
| Upstream shard | The shard whose primary supplies a CCR stream. It can supply a separate stream to a paired shard in each downstream cluster. |
| Downstream shard | The shard whose primary follows one upstream shard, applies its CCR stream, and replicates the resulting data to its local replicas. |
| Shard pair | An upstream shard and its corresponding shard in one downstream cluster. Their slot ranges must align before attachment. Each retains its own shard ID. |
| Cluster gossip | Used to share cluster state over local cluster bus. CCR leaves this behavior unchanged. Gossip stays within each cluster and never crosses the upstream–downstream boundary. |
| Primary | The node that replicates data to its local replicas within shard. A downstream primary retains this role while applying an upstream stream.  It cannot accept local writes or manage slots. |
| Replica | A node that follows the primary of its own shard and can be promoted to primary during an intra-cluster failover. |
| Write mode | READONLY vs READWRITE.  The shard specific setting that controls whether the primary accepts client writes. A read-only downstream primary continues receiving updates from upstream |
| Shard ID | The identifier for a shard. It stays the same when a different node becomes the shard’s primary. |
| Node ID | The identifier for an individual node. It stays with the node when its role changes between primary and replica. |
| Slot range | Sequence of hash slots identified by its first and last slot, both inclusive. |
| Source shard | In a slot migration, the shard that gives up ownership of a slot range. |
| Target shard | In a slot migration, the shard in the same cluster that takes ownership of the range from the source shard. |
| CCR stream | The flow of replication data from an upstream shard primary to its paired downstream shard primary. |
| CCR attachment | Relationship that identifies which upstream shard a downstream shard follows. It persists across temporary disconnects. |
| CCR attach | Establishing an attachment after validating the shard pair and starting synchronization. An initial full synchronization replaces the downstream shard’s existing data. |
| CCR reconnect | Restoring the stream under an existing attachment after a disconnect or node failover. The downstream attempts to resume from its last applied replication offset. |
| CCR detach | Ending an attachment and stopping reconnect attempts while preserving the downstream shard’s applied data and write mode. Might happen while the upstream is unreachable. |
| CCR reattach | Creating a fresh attachment after an explicit detach. The downstream shard can follow its previous upstream shard or a different one. |
| Local failover | A local replica becomes primary for its shard within the same cluster, existing functionality. |
| CCR failover | A disaster recovery process where the downstream cluster is promoted by operator or control plane to no longer accept CCR stream and enable local writes.  Usually happens when upstream cluster becomes unavailable.  Due to async replication there may be small data loss. |
| CCR switchover | A planned switch between clusters. The control plane fences upstream writes, waits for every downstream shard to catch up, detaches the downstream shards, and enables writes there. It then establishes CCR in the reverse direction. |

```mermaid
block-beta
    columns 7
    U["Upstream cluster"]:3 space D["Downstream cluster"]:3
    URA["Replica A"] space UPA["Primary A<br/>Slots 0–5460"] space DPA["Primary A<br/>Slots 0–5460"] space DRA["Replica A"]
    URB["Replica B"] space UPB["Primary B<br/>Slots 5461–10922"] space DPB["Primary B<br/>Slots 5461–10922"] space DRB["Replica B"]
    URC["Replica C"] space UPC["Primary C<br/>Slots 10923–16383"] space DPC["Primary C<br/>Slots 10923–16383"] space DRC["Replica C"]
    UPA --> URA
    UPA -- "CCR" --> DPA
    DPA --> DRA
    UPB --> URB
    UPB -- "CCR" --> DPB
    DPB --> DRB
    UPC --> URC
    UPC -- "CCR" --> DPC
    DPC --> DRC
    classDef up fill:#eaf2f6,stroke:#94b2c1,color:#173247,rx:6,ry:6
    class U,UPA,UPB,UPC up
    classDef down fill:#e5f3ef,stroke:#8abdb2,color:#173247,rx:6,ry:6
    class D,DPA,DPB,DPC down
    classDef neutral fill:#f8fafb,stroke:#bfccd2,color:#173247,rx:6,ry:6
    class URA,URB,URC,DRA,DRB,DRC neutral
```

# Valkey commands

## `CLUSTER SLOTDIFF`

**Compares slot to shard maps for all shards in upstream and downstream clusters.**
Run `CLUSTER SLOTDIFF` on any downstream node and supply the address of any reachable upstream node.
The upstream node supplies its view cluster slot mapping.
Downstream node will then make requests to several additional upstream nodes it discovered from the first request to check the slot mapping.
The reply reports shard counts and groups mismatched ranges by downstream shard.
If their views disagree, wait for convergence and retry the comparison.
Attachment rechecks alignment because ownership can change after this read-only preflight.
When slots to shard mappings do not match, `CLUSTER SLOTDIFF` pairs upstream and downstream shards one-to-one to minimize the total number of slots that must move, then reports each slot range to move and its source and destination downstream shard IDs.

```mermaid
---
config:
  theme: base
  themeVariables:
    actorBkg: "#eaf2f6"
    actorBorder: "#94b2c1"
    actorTextColor: "#173247"
    signalColor: "#395666"
    signalTextColor: "#173247"
    noteBkgColor: "#e5f3ef"
    noteTextColor: "#173247"
    noteBorderColor: "#8abdb2"
  sequence:
    mirrorActors: false
---
sequenceDiagram
    participant C as Control plane
    participant D as Downstream node
    participant S as Upstream seed
    participant N as Other upstream nodes
    C->>D: SLOTDIFF
    D->>S: Authenticate and run SHARDS
    S-->>D: Slot ranges and members
    D->>N: Authenticate and run SHARDS
    N-->>D: Independent slot maps
    Note over D: If views disagree, retry after convergence.
    D-->>C: Comparison with the downstream slot map
```

| Status | When to return it |
|---|---|
| `SHARD_COUNT_MISMATCH` | The counts differ. Report both counts and skip pairing. |
| `SLOT_MISMATCH` | The counts match, but even the best pairing requires at least one downstream slot to move. Return the move plan. |
| `MATCH` | The counts match and a one-to-one pairing requires zero slot moves. |

**Example with three shards per cluster.**
The control plane runs one command on a downstream node.

```text
# executed on the downstream node
CLUSTER SLOTDIFF 2001:db8::10 6379

# executed by the downstream node on the upstream node
AUTH ccr-repl-user <ccr-repl-password>
CLUSTER SHARDS

# once downstream discovers more upstream nodes it will run CLUSTER SHARDS on several upstream nodes
```

### Slots and shards match

```
1# "status" => "MATCH"
2# "shard_counts" =>
   1# "upstream" => (integer) 3
   2# "downstream" => (integer) 3
3# "shard_pairs" =>
   1) 1# "upstream_shard_id" => "d654..."
      2# "downstream_shard_id" => "977f..."
   2) 1# "upstream_shard_id" => "4f82..."
      2# "downstream_shard_id" => "18fa..."
   3) 1# "upstream_shard_id" => "3b94..."
      2# "downstream_shard_id" => "b81d..."
4# "mismatched_slot_count" => (integer) 0
5# "slot_migrations" => (empty array)
```

### Shard number mismatch

```
1# "status" => "SHARD_COUNT_MISMATCH"
2# "shard_counts" =>
   1# "upstream" => (integer) 3
   2# "downstream" => (integer) 2
```

### Shards match but slots mismatch

This will give the minimum number of slot ranges migrations that need to happen to align shards and slots.

```
1# "status" => "SLOT_MISMATCH"
2# "shard_counts" =>
   1# "upstream" => (integer) 3
   2# "downstream" => (integer) 3
3# "shard_pairs" =>
   1) 1# "upstream_shard_id" => "d654..."
      2# "downstream_shard_id" => "977f..."
   2) 1# "upstream_shard_id" => "4f82..."
      2# "downstream_shard_id" => "18fa..."
   3) 1# "upstream_shard_id" => "3b94..."
      2# "downstream_shard_id" => "b81d..."
4# "mismatched_slot_count" => (integer) 5
5# "slot_migrations" =>
   1) 1# "start_slot" => (integer) 5461
      2# "end_slot" => (integer) 5463
      3# "source_downstream_shard_id" => "977f..."
      4# "target_downstream_shard_id" => "18fa..."
      5# "upstream_shard_id" => "4f82..."
   2) 1# "start_slot" => (integer) 6000
      2# "end_slot" => (integer) 6001
      3# "source_downstream_shard_id" => "b81d..."
      4# "target_downstream_shard_id" => "18fa..."
      5# "upstream_shard_id" => "4f82..."
```

### Align slot ownership before enabling CCR

Downstream A owns 539 slots that belong on downstream B to match upstream B.
Shard C already matches.
The control plane migrates the affected range entirely within the downstream cluster.

```mermaid
block-beta
    columns 4
    H["Shard"] U["Upstream"] B["Downstream before"] A["Downstream after"]
    SA["A"] UA["0–5460"] BA["0–5999"] AA["0–5460"]
    SB["B"] UB["5461–10922"] BB["6000–10922"] AB["5461–10922"]
    SC["C"] UC["10923–16383"] BC["10923–16383"] AC["10923–16383"]
    M["Move 539 slots: 5461–5999 from downstream A to downstream B"]:4
    classDef upstream fill:#eaf2f6,stroke:#7996a6,color:#142b3b
    classDef downstream fill:#e6f4f0,stroke:#699e91,color:#143b32
    classDef neutral fill:#f6f8f9,stroke:#a9bac1,color:#263e49
    class U,UA,UB,UC upstream
    class A,AA,AB,AC downstream
    class H,SA,SB,SC,M neutral
    classDef before fill:#f1edfa,stroke:#b4a4c9,color:#173247
    class B,BA,BB,BC before
```

1. Connect to the returned source primary, downstream A at `[2001:db8:1::10]:6379`.
   Verify that its node ID and the target’s primary role still match the plan.
   If either primary or the slot map has changed, refresh the diff.
2. On downstream A, run the following command with the inclusive range and **downstream B’s primary node ID**:

   ```text
   CLUSTER MIGRATESLOTS SLOTSRANGE 5461 5999 NODE bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb
   ```

3. Control Plane will poll `CLUSTER GETSLOTMIGRATIONS` on downstream cluster until the migrations complete.
   After the new ownership propagates, rerun `CLUSTER SLOTDIFF` and check that clusters now match.
   If there are any diffs repeat the migrations process.

The control plane can now set each downstream shard to read-only and attach all three shard pairs.
See [Atomic slot migration](https://valkey.io/topics/atomic-slot-migration/) for details.

## `CLUSTER SHARDWRITEMODE`

```text
CLUSTER SHARDWRITEMODE READONLY
CLUSTER SHARDWRITEMODE READWRITE
```

Run either form on the shard’s current primary.
Command is idempotent so it can be repeated on the same shard if needed.   
`READONLY` rejects client writes to that shard primary while replication continues.
`READWRITE` returns an error while an incoming attachment exists, including while its stream is disconnected.
Detach the shard before enabling client writes.

While shard is in READONLY mode it  must never delete keys because its TTL elapsed locally or evict a key to satisfy its own memory policy.
This rule also applies while the CCR stream is disconnected.
The upstream determines when keys expire or are evicted, and the downstream applies the resulting deletions in replication order.

The shard primary replicates the write mode and its version to its local replicas through the shard’s replication stream.
This propagation stays within the shard and uses no cluster gossip.
The paired shard in the other cluster manages its own write mode.
Operators check the local shard’s applied mode and version through `CLUSTER SHARDS` which will expose a new field `shard_write_mode`.
This is used during CCR attachment and during coordinated switchover to fence writes.

Both write modes follow the shard-local acknowledgment and recovery rules in [Shard configuration persistence](#shard-configuration-persistence).
Client writes stay fenced while a mode change is pending.

```mermaid
block-beta
    columns 5
    A["Shard A"]:5
    CA["Control plane<br/>Set READONLY"] space PA["Primary A<br/>Apply mode and version"] space RA["Local replicas<br/>Apply mode and version"]
    B["Shard B"]:5
    CB["Control plane<br/>Set READONLY"] space PB["Primary B<br/>Apply mode and version"] space RB["Local replicas<br/>Apply mode and version"]
    P["Each primary and replica persists its applied mode and version in nodes.conf."]:5
    CA --> PA
    PA --> RA
    CB --> PB
    PB --> RB
    classDef neutral fill:#f8fafb,stroke:#bfccd2,color:#173247,rx:6,ry:6
    class A,B,CA,CB,P neutral
    classDef down fill:#e5f3ef,stroke:#8abdb2,color:#173247,rx:6,ry:6
    class PA,PB,RA,RB down
```

## `CLUSTER SHARDREPLICATE`

```text
CLUSTER SHARDREPLICATE 2001:db8::10 6379
CLUSTER SHARDREPLICATE NO ONE
```

- For a new or changed endpoint, the downstream shard primary checks that its own write mode is `READONLY`.
- If the mode is `READWRITE`, it rejects the request before starting replication or replacing data.
- A new or changed attachment rechecks slot ownership against the upstream partner, even after a successful `CLUSTER SLOTDIFF` preflight.
- A mismatch fails the attachment before data transfer and the control plane will need to align the slots to shards.
- On a match, the downstream primary records an attachment to the verified upstream shard.

`CLUSTER SHARDREPLICATE <ip> <port>` requests attachment to the specified upstream.
`CLUSTER SHARDREPLICATE NO ONE` requests detachment from the configured upstream.
Both forms are idempotent. If the requested attachment configuration is already durably saved, the primary returns `OK` with the same attachment version.
For a change, the primary saves the new configuration and version in its local `nodes.conf`, returns `OK`, and propagates the change asynchronously to its local replicas.
Before proceeding, the control plane checks the persisted attachment version and configuration on every node in the shard.
It polls replicas that are offline or behind and can safely repeat the command on the current primary if the desired configuration still needs to be applied.
See [Shard configuration persistence](#shard-configuration-persistence) for recovery after a primary change.

```mermaid
---
config:
  theme: base
  themeVariables:
    actorBkg: "#eaf2f6"
    actorBorder: "#94b2c1"
    actorTextColor: "#173247"
    signalColor: "#395666"
    signalTextColor: "#173247"
    noteBkgColor: "#e5f3ef"
    noteTextColor: "#173247"
    noteBorderColor: "#8abdb2"
  sequence:
    mirrorActors: false
---
sequenceDiagram
    participant C as Control plane
    participant D as Downstream primary
    participant U as Upstream primary
    C->>D: SHARDREPLICATE
    Note over D: Require READONLY before attaching.
    D->>U: Authenticate and query slot ownership
    U-->>D: Shard ID and slot ranges
    Note over D: Reject a mismatch before data transfer.
    D->>U: Start replication handshake
    U-->>D: Initial snapshot, then updates
```

**A fresh attachment replaces the downstream shard’s entire dataset.**
When the initial full sync installs the upstream snapshot, all downstream keys are removed and upstream keys are written.
The shard remains a primary in its local cluster and feeds the resulting data to its local replicas.
An attachment acknowledgment confirms that the downstream primary saved the attachment locally. 
Control plane will check replication progress separately before declaring the initial sync complete.

### Detaching and changing the upstream

- **Same endpoint.** Repeating the configured seed IP and port returns `OK`, even when the stream is disconnected. The retry preserves sync progress and does not start another full sync.
- **Different endpoint.** Specify the new seed IP and port directly on the downstream primary. It validates the new endpoint before switching. If validation fails, the existing attachment remains in place. A successful switch to a different upstream shard creates a fresh attachment and starts an initial full sync.
- **Detach.** `NO ONE` stops the incoming stream and reconnect attempts, clears the upstream identity and addresses, and preserves the current data and write mode. It can complete while the upstream is unreachable. Repeating it on an already detached shard returns `OK` with the same version.

For example, to switch from the configured seed `2001:db8::10` to `2001:db8::20`, run this command on the downstream primary:

```text
CLUSTER SHARDREPLICATE 2001:db8::20 6379
```

## `CLUSTER MYSHARD`

Query any reachable member of the paired upstream shard.
The proposed reply includes that shard’s ID, slot ranges and members, with each node’s role, endpoint, IP and service port.
The downstream needs one reachable address to start and can cache the returned members for rediscovery.
[MYSHARD proposal](https://github.com/valkey-io/valkey/pull/4835)

The following shows shard A’s slot range in this example (0–5460), its primary and local replica, and the shard ID returned at the end.

```text
127.0.0.1:30001> cluster myshard
1# "slots" =>
   1) (integer) 0
   2) (integer) 5460
2# "nodes" =>
   1) 1# "id" => "c65db6b2bc891c0672bc4fb26755958b0196731c"
      2# "port" => (integer) 30001
      3# "ip" => "127.0.0.1"
      4# "endpoint" => "127.0.0.1"
      5# "role" => "master"
      6# "replication-offset" => (integer) 69496
      7# "health" => "online"
   2) 1# "id" => "a9676836a2bd0c2ff720a31030bb11d97be7c79c"
      2# "port" => (integer) 30004
      3# "ip" => "127.0.0.1"
      4# "endpoint" => "127.0.0.1"
      5# "role" => "replica"
      6# "replication-offset" => (integer) 69496
      7# "health" => "online"
3# "id" => "784682ca3a25f2d0068755f3f41a982cbe316226"
4# "shard_write_mode" => "readwrite"
```

### Discovering the upstream shard over IPv4 or IPv6

Cross-cluster replication supports IPv4-only, IPv6-only, and dual-stack deployments.
When clusters are in different networks, the control plane supplies an upstream address and service port that the downstream can reach.
For example, an installation can use IPv4 within each region and IPv6 between regions, or use IPv4 throughout.

The downstream connects over that address, authenticates, and issues `CLUSTER MYSHARD` to discover the other members of its paired upstream shard.

During provisioning, configure **each node in each cluster** to advertise its own address.
For example, these settings describe a single dual-stack node:

```text
CONFIG SET cluster-announce-client-ipv4 192.0.2.10
CONFIG SET cluster-announce-client-ipv6 2001:db8::10
```

With those settings, the connection carrying the topology query determines which numeric address appears in that node’s `ip` field.
The `endpoint` field follows the configured endpoint preference:

| Connection to upstream | `ip` in the reply | `endpoint` when IP is preferred | `endpoint` when hostname is preferred |
| --- | --- | --- | --- |
| IPv4 | `192.0.2.10` | `192.0.2.10` | `a1.upstream.example` |
| IPv6 | `2001:db8::10` | `2001:db8::10` | `a1.upstream.example` |

The hostname example assumes `cluster-announce-hostname a1.upstream.example` and `cluster-preferred-endpoint-type hostname`.
A caller using the hostname needs DNS to resolve it to a reachable address in the chosen network.
If a member has no announcement for the connection’s network (IPv4 or IPv6), its `ip` field falls back to its ordinary cluster IP.
[Topology reply fields](https://valkey.io/commands/cluster-shards/)

For membership refresh and reconnect behavior, see [Connection management](#connection-management).

## `CLUSTER CCRINFO`

```text
CLUSTER CCRINFO
```

The proposed reply is a **cluster-wide view assembled from local shards**.
Each local shard primary reports its own attachments and observations.
IDs are abbreviated.

### Upstream view of multiple downstream shards

For each downstream attachment, upstream shard A records the paired downstream shard ID and the **one downstream node receiving its stream**.
That node is the downstream shard primary, which feeds its own local replicas.
The upstream can report the receiver’s node ID, endpoint, link state and last acknowledged offset without discovering the downstream shard’s other members.

```
1# "shards" =>
   1) 1# "local_shard_id" => "ab70…"
      2# "slots" =>
         1) 1) (integer) 0
            2) (integer) 8191
      3# "downstream" =>
         1) 1# "shard_id" => "d41a…"
            2# "node_id" => "d101…"
            3# "ip" => "2001:db8:1::10"
            4# "port" => (integer) 6379
            5# "state" => "online"
            6# "offset" => (integer) 9100
         2) 1# "shard_id" => "e72c…"
            2# "node_id" => "e201…"
            3# "ip" => "2001:db8:2::10"
            4# "port" => (integer) 6379
            5# "state" => "disconnected"
            6# "offset" => (integer) 8750
   2) 1# "local_shard_id" => "bc81…"
      2# "slots" =>
         1) 1) (integer) 8192
            2) (integer) 16383
      3# "downstream" =>
         1) 1# "shard_id" => "d52b…"
            2# "node_id" => "d102…"
            3# "ip" => "2001:db8:1::20"
            4# "port" => (integer) 6379
            5# "state" => "online"
            6# "offset" => (integer) 12400
         2) 1# "shard_id" => "e83d…"
            2# "node_id" => "e202…"
            3# "ip" => "2001:db8:2::20"
            4# "port" => (integer) 6379
            5# "state" => "online"
            6# "offset" => (integer) 12350
```

Each attachment has its own progress.
For the disconnected link, the downstream identity, endpoint and offset are the last observed values.
After a downstream election, the new primary opens an authenticated connection to the upstream.
The upstream updates the attachment’s `node_id` and endpoint from that handshake.
Its paired downstream `shard_id` stays the same.
The upstream ages out disconnected entries from its local view. A later authenticated connection recreates the entry for that downstream shard.
Detaching one downstream shard leaves the other attachments intact.

### Downstream view of its upstream shard

The downstream view reports the last known upstream membership in `known_hosts`.
It was discovered via `CLUSTER MYSHARD` command by connecting to one node in that shard.

```
1# "shards" =>
   1) 1# "local_shard_id" => "d41a…"
      2# "slots" =>
         1) 1) (integer) 0
            2) (integer) 8191
      3# "upstream" =>
         1# "shard_id" => "ab70…"
         2# "state" => "online"
         3# "replicating_from_node_id" => "a010…"
         4# "replid" => "6f03…"
         5# "applied_offset" => (integer) 9100
         6# "observed_source_offset" => (integer) 9200
         7# "known_hosts" =>
            1) 1# "node_id" => "a010…"
               2# "role" => "primary"
               3# "ip" => "2001:db8::10"
               4# "port" => (integer) 6379
            2) 1# "node_id" => "a011…"
               2# "role" => "replica"
               3# "ip" => "2001:db8::11"
               4# "port" => (integer) 6379
   2) 1# "local_shard_id" => "d52b…"
      2# "slots" =>
         1) 1) (integer) 8192
            2) (integer) 16383
      3# "upstream" =>
         1# "shard_id" => "bc81…"
         2# "state" => "online"
         3# "replicating_from_node_id" => "b020…"
         4# "replid" => "8a14…"
         5# "applied_offset" => (integer) 12400
         6# "observed_source_offset" => (integer) 12450
         7# "known_hosts" =>
            1) 1# "node_id" => "b020…"
               2# "role" => "primary"
               3# "ip" => "2001:db8::20"
               4# "port" => (integer) 6379
            2) 1# "node_id" => "b021…"
               2# "role" => "replica"
               3# "ip" => "2001:db8::21"
               4# "port" => (integer) 6379
```

# Shard configuration persistence

Each shard member saves its own configuration in its local `cluster-config-file` (normally `nodes.conf`).
The local node entry identifies the shard.
Each `vars` line groups related key/value pairs: cluster epochs, shard write mode, CCR attachment state, or upstream discovery addresses.
The presence of an upstream shard ID identifies an active attachment.
Write mode and attachment state have independent versions.

| Command | What each local node saves |
| --- | --- |
| `CLUSTER SHARDWRITEMODE READONLY\|READWRITE` | The write mode and its version. |
| `CLUSTER SHARDREPLICATE <ip> <port>` | The attachment version, the verified upstream shard ID, the configured seed IP and port, and known upstream member endpoints for primary discovery. |
| `CLUSTER SHARDREPLICATE NO ONE` | Advance the attachment version and clear the upstream shard ID, seed endpoint and known hosts. Retain only the version for this setting. |

**Primary acknowledgment.** For a write-mode change, attach, or detach, the shard primary applies the change and returns `OK` once it has durably saved the new version and value locally.
It propagates the change to its local replicas over the ordinary asynchronous replication stream.
Each replica applies the change and saves it in its own `nodes.conf`.

**Control plane verification.** Before proceeding with a step that depends on the change, the control plane checks the version and value durably saved by the current primary and every local replica eligible for promotion.
Each node must report its own persisted configuration so the control plane can verify the write mode or attachment, including the absence of an upstream after detach.
If a required replica is offline or behind, the control plane waits and polls again.
If shard membership or the primary changes during verification, the control plane repeats the check against the current membership.
A new or returning replica must synchronize the current configuration and data before it becomes eligible for promotion.

**If the primary fails before verification completes.** A promoted replica may have missed a write fence or a detach.
Its local file alone cannot establish that its version is current.
On restart or promotion, a CCR-managed shard keeps client writes fenced and its upstream stream closed until the current configuration can be verified.
If the latest change cannot be established, the operator must fence the former primary and explicitly re-establish the intended configuration on the surviving shard before enabling writes or reconnecting.
For example, if a detachment was pending, retry the detachment before enabling writes.

**Example downstream primary’s `nodes.conf` (excerpt).** This shard is read-only at mode version 17 and attached at attachment version 4.
Each replica saves the same CCR fields in its own file, where `myself` identifies that replica.

```text
aaaabbbbccccddddeeeeffff0000111122223333 10.0.0.10:6379@16379,,shard-id=3ab47c10d8259e61177bf63c908de45a52f01bce myself,master - 0 0 8 connected 0-5460
bbbbccccddddeeeeffff00001111222233334444 10.0.0.11:6379@16379,,shard-id=3ab47c10d8259e61177bf63c908de45a52f01bce slave aaaabbbbccccddddeeeeffff0000111122223333 0 0 8 connected
vars currentEpoch 12 lastVoteEpoch 8
vars shardWriteMode readonly shardWriteModeVersion 17
vars ccrVersion 4 ccrUpstreamShard ab70000000000000000000000000000000000001 ccrSeedIP 2001:db8::10 ccrSeedPort 6379
vars ccrKnownHosts [2001:db8::10]:6379,[2001:db8::11]:6379
```

After detach, attachment version 5 supersedes version 4. The absence of an upstream shard ID tells the node to keep the stream closed.
Detach preserves write-mode version 17.

```text
vars currentEpoch 12 lastVoteEpoch 8
vars shardWriteMode readonly shardWriteModeVersion 17
vars ccrVersion 5
```

# Version compatibility

Before enabling CCR or changing shard write mode, verify that all participating primaries, their replicas and eligible failover nodes support the CCR stream records.
Negotiate support during the replication handshake and reject an incompatible replica joining an enabled shard before sending a snapshot or backlog.
During a rolling upgrade, continue using the legacy stream until the entire replication group can process the new records.
Apply the same gate before starting a migration that requires CCR markers.

The upstream uses its ordinary replication history for CCR.
Its local replicas and AOF replay must recognize CCR markers and preserve the migration progress needed after promotion or restart.
Only the receiving downstream attachment performs the cross-cluster handoff.
When consuming the upstream stream, the downstream applies key updates, interprets import boundaries as staging events, and advances past upstream-local write modes and ownership decisions without installing them as downstream policy.
RDB snapshots and AOF rewrites must preserve the corresponding applied state.
Before downgrading, fence client writes externally, detach CCR, finish pending migrations, and produce persistence files readable by the older binary before starting it. An older binary cannot replay new command records.

# CCR authentication

For replication within a cluster, a Valkey replica authenticates to its local primary with the ACL username in `primaryuser` and the password in `primaryauth`.
For CCR there will be separate credentials `ccruser` and `ccrauth`.
The examples use a dedicated ACL account named `ccr-repl-user`.
Grant this account the permissions required for the replication stream, plus `CLUSTER SHARDS` for the slot-to-shard check and `CLUSTER MYSHARD` for shard discovery.
Provision the account on every node that may be contacted for discovery or become an upstream primary, including in both clusters if they can switch roles.
Operators can use same credentials for in-cluster and cross-cluster replication or use separate credentials so each cluster can rotate its local replication credentials independently.

If an upstream node rejects authentication during a requested CCR operation, the downstream node fails that operation and returns an authentication error to the client or control plane that issued the request.
For a shard-specific operation, the error identifies the affected downstream shard.

| Operation | Who connects and which commands run |
| --- | --- |
| Compare clusters | Control plane invokes `CLUSTER SLOTDIFF` on the downstream shard primary. The downstream opens a separate connection to the upstream, authenticates as `ccr-repl-user`, runs `CLUSTER SHARDS`, compares the returned shard count and slot-to-shard map with its local view, and returns any differences.
| Discover the upstream | The downstream authenticates as `ccr-repl-user` on a reachable upstream member and runs the `CLUSTER MYSHARD`.
| Start or resume the stream | The downstream authenticates to the upstream shard primary as `ccr-repl-user`, then uses the replication handshake, including `REPLCONF` and `PSYNC`.  On reconnect it verifies the peer shard ID before resuming from a saved replication history and offset. |

A separate user with different ACL (usually an admin level account) can be used to execute commands such as `CLUSTER SHARDWRITEMODE` and `CLUSTER SHARDREPLICATE` on the downstream cluster.
To execute commands on the upstream nodes downstream node **explicitly supplies** the `ccr-repl-user` credentials via its `AUTH` option.

# Connection management

Each downstream shard primary manages its own replication connection.
As in regular Valkey replication, it retains its replication history and applied offset across a disconnect so it can request the missing updates when it reconnects.
A connection loss preserves the CCR attachment and the shard’s write mode.

At attach time and periodically while attached, the downstream authenticates with the configured CCR credentials and runs `CLUSTER MYSHARD` on a reachable upstream shard member.
It refreshes the cached node IDs, endpoints, and roles only when the returned shard ID matches its configured upstream shard.
If a refresh fails, it retains the last known membership and marks that view stale in `CLUSTER CCRINFO`.

```mermaid
block-beta
    columns 5
    R["<b>Retry the previous upstream</b><br/>Authenticate and check shard ID.<br/>A role change triggers discovery."]:2 space D["<b>Discover the current primary</b><br/>Ask cached members with MYSHARD.<br/>Retry until a primary is verified."]:2
    space:5
    V["<b>Verified primary in the paired upstream shard</b><br/>Request PSYNC with the saved upstream replication ID and applied offset."]:5
    space:5
    P["<b>Partial sync</b><br/>Apply missing updates,<br/>then continue streaming."]:2 space F["<b>Full sync</b><br/>Load a fresh shard snapshot,<br/>then continue streaming."]:2
    R -- "Retry fails" --> D
    R --> V
    D --> V
    V -- "History available" --> P
    V -- "History unavailable" --> F
    classDef up fill:#eaf2f6,stroke:#94b2c1,color:#173247,rx:6,ry:6
    class R,D up
    classDef down fill:#e5f3ef,stroke:#8abdb2,color:#173247,rx:6,ry:6
    class V,P down
    classDef full fill:#f1edfa,stroke:#b4a4c9,color:#173247,rx:6,ry:6
    class F full
```

## Transient disconnect

In V1, the downstream follows the current primary of the paired upstream shard.
It first retries the upstream node that supplied the stream.
It authenticates and verifies that the node is still the primary of the configured upstream shard before resuming replication.
If the node now reports a different role, the downstream proceeds directly to primary discovery.

## Sustained disconnect

If retries to the previous primary keep failing, the downstream queries other cached members with `CLUSTER MYSHARD`.
An upstream replica can answer discovery requests even though only the primary supplies the CCR stream.
The downstream uses the returned primary endpoint, authenticates, and verifies its shard ID and role before requesting synchronization.
If no member is reachable or no primary can be verified, the shard stays disconnected and continues retrying while the attachment is configured.
This works over IPv4 or IPv6 without cross-cluster gossip.

## Resuming the stream

Each downstream shard tracks its upstream replication ID and last applied upstream byte offset separately from its local replication history.
The downstream primary propagates each complete upstream operation (or transaction) and its upstream checkpoint as one atomic apply unit on its local stream.
Even a filtered upstream-local operation advances the checkpoint. Downstream-only operations advance only the local offset.
Local replicas and persistence replay install the checkpoint together with the effects it describes. A full-sync snapshot includes the corresponding checkpoint and attachment identity.
After reconnect or promotion, use that upstream checkpoint for `PSYNC` only when it belongs to the paired attachment and matches the installed data. If it is missing or inconsistent, request a full sync.
If the upstream can supply the missing history, it sends the outstanding updates and continues streaming.
Otherwise, the affected shard performs a full sync.
Other shard pairs recover independently.

# Failover

## Intra-cluster failover

When a local replica becomes primary, the shard keeps its ID, slots, write mode, and CCR pairing.
The upstream cluster continues to supply the stream, and the downstream cluster continues to apply it.

- **Upstream election.** The downstream primary queries a known upstream shard member with `CLUSTER MYSHARD`, verifies the paired shard ID, and reconnects to the newly elected upstream primary.
- **Downstream election.** The promoted node restores its attachment record from `nodes.conf` and keeps the stream closed if no upstream shard ID is configured or the attachment version cannot be verified as current.
  With a verified active attachment, it uses the saved endpoints to discover the current primary of the recorded upstream shard, verifies the shard ID and primary role, and reconnects using its own node ID and the same downstream shard ID.
  The upstream updates the existing attachment to identify the new downstream primary.

After either election, the downstream follows [Resuming the stream](#resuming-the-stream) using its recorded upstream checkpoint.

```mermaid
block-beta
    columns 2
    U["<b>Upstream election</b>"] D["<b>Downstream election</b>"]
    U1["An upstream replica becomes primary.<br/>The downstream keeps its shard pairing."] D1["A downstream replica becomes primary.<br/>It restores its shard’s attachment."]
    U2["Downstream queries a known shard member<br/>with CLUSTER MYSHARD."] D2["The new downstream primary authenticates<br/>with its own node ID and the same shard ID."]
    U3["Downstream verifies the paired shard ID<br/>and reconnects to the elected primary."] D3["Upstream updates the attachment.<br/>The new downstream primary receives the stream."]
    P["Both paths resume from the downstream shard’s applied upstream checkpoint."]:2
    classDef up fill:#eaf2f6,stroke:#94b2c1,color:#173247,rx:6,ry:6
    class U up
    classDef down fill:#e5f3ef,stroke:#8abdb2,color:#173247,rx:6,ry:6
    class D,P down
    classDef neutral fill:#f8fafb,stroke:#bfccd2,color:#173247,rx:6,ry:6
    class U1,U2,U3,D1,D2,D3 neutral
```

## Cross-cluster failover and emergency detach

When the upstream is unreachable, it may be necessary to promote the downstream using the data each shard has already applied.
These actions are performed by human operator or control plane, Valkey does not initiate this process.
A write operation acknowledged upstream may be missing downstream.
For a whole-cluster promotion, run the following steps across all shard pairs.

1. **Detach while read-only.**
   Run `CLUSTER SHARDREPLICATE NO ONE` on each downstream shard primary.
   This stops the incoming stream and reconnect attempts, preserves the local data, and leaves the shard read-only.
   This can complete locally during the upstream connection loss.
2. **Verify before enabling writes.**
   Fence all former upstream writers externally or confirm they cannot serve clients, including after restart. A WAN outage alone cannot establish that fence. Keep the downstream read-only until it is confirmed.
   Confirm in `CLUSTER CCRINFO` that every intended shard is detached.
   If a slot handoff was in progress, resolve local ownership before opening the affected slots to writes.
3. **Enable client writes.**
   Run `CLUSTER SHARDWRITEMODE READWRITE` on each promoted shard primary.
   Verify the applied mode with `CLUSTER SHARDS` on each current primary, then direct client traffic to the promoted cluster.

## Coordinated switchover

These actions are performed by human operator or control plane, Valkey does not initiate this process.
First make the **upstream read-only while replication keeps running**.
This gives the downstream time to apply the final accepted writes.
During the transition, both clusters can be read-only.

| Step | Operator action | Condition before continuing |
| --- | --- | --- |
| 1. Fence the upstream | Run `CLUSTER SHARDWRITEMODE READONLY` on every current upstream shard primary. Leave every shard attached. | Confirm the requested mode and version with `CLUSTER SHARDS` on every upstream primary. The fence must cover in-flight writes and any node that can become a writer during the operation. |
| 2. Wait for each shard | After fencing, record each upstream shard’s replication ID and offset. Wait for the paired downstream to apply through that position on compatible history. | Every pair must reach its own checkpoint and finish any pending slot handoff. If a primary changes or a shard becomes unreachable, revalidate its fence and checkpoint before proceeding. |
| 3. Detach the downstream | Issue `CLUSTER SHARDREPLICATE NO ONE` on every downstream shard primary. | Confirm every incoming attachment has stopped. Both clusters still reject client writes. |
| 4. Enable the new writer | Issue `CLUSTER SHARDWRITEMODE READWRITE` on every former downstream shard primary. | Confirm the mode on its shard primaries before directing client writes there. Keep the former upstream read-only. |
| 5. Reverse replication | On each former upstream shard primary, issue `CLUSTER SHARDREPLICATE <new-upstream-ip> <port>` for its partner. | Verify that every reversed link is healthy and caught up before declaring cross-cluster protection restored. |

If a planned switchover stops after only some shards detach, keep both clusters read-only and resume from the last confirmed step.
A WAN disconnect alone never promotes a cluster.

# Slot migration during CCR

**There is no cross-cluster gossip.**
Each cluster announces slot ownership on its own cluster bus, so the two slot maps may temporarily show different owners while replication catches up.

- To move slot 1, run `CLUSTER MIGRATESLOTS SLOTSRANGE 1 1 NODE <upstream-B-node-id>` on upstream Shard A primary.
- Shard A uses atomic slot migration to send Shard B a snapshot and an ordered stream of concurrent changes, then briefly pauses writes so B can catch up and claim the slot.
- Shard B primary also replicates imported keys to its local replicas and to downstream Shard B.
- Downstream Shard B primary stages the data and replicates to its replica nodes while downstream Shard A continues serving reads until the local handoff.

This requires only one atomic slot migration, initiated upstream.
[Valkey atomic slot migration](https://valkey.io/topics/atomic-slot-migration/)

```mermaid
block-beta
    columns 5
    U["Upstream streams"]:2 space D["Downstream shards"]:2
    UA["Upstream A<br/>Final slot write"]:2 space DA["Downstream A<br/>Keeps serving the slot"]:2
    UB["Upstream B<br/>Import and ownership commit"]:2 space DB["Downstream B<br/>Keeps the staged copy hidden"]:2
    H["Local handoff for the same migration"]:5
    Ready["B signals readiness"] space Grant["A fences reads<br/>and grants the slot"] space Claim["B claims the slot<br/>and announces ownership"]
    UA -- "SOURCE-END" --> DA
    UB -- "TARGET-COMMIT" --> DB
    Ready --> Grant
    Grant --> Claim
    classDef up fill:#eaf2f6,stroke:#94b2c1,color:#173247,rx:6,ry:6
    class U,UA,UB up
    classDef down fill:#e5f3ef,stroke:#8abdb2,color:#173247,rx:6,ry:6
    class D,DA,DB,Ready,Grant,Claim down
    classDef neutral fill:#f8fafb,stroke:#bfccd2,color:#173247,rx:6,ry:6
    class H neutral
```

**Existing in-cluster behavior.** During atomic slot migration, the importing primary sends two internal control commands on the same replication stream as the imported keys and updates:

- `CLUSTER SYNCSLOTS ESTABLISH SOURCE <source-node-id> NAME <migration-name> SLOTSRANGE 1 1` starts tracking the import of slot 1 on the local replicas so they can hide the incoming keys from reads.
- `CLUSTER SYNCSLOTS FINISH STATE <SUCCESS|FAILED> NAME <migration-name> [MESSAGE <message>]` tells the replicas how that import ended.

The proposed `CCR-MARK` command carries one of the three events below.
Each marker names the same atomic migration, upstream source and target shard IDs, and slot range.
Processing a marker proves progress on that shard’s stream only.

| Proposed marker | Who sends it | What it tells the downstream |
| --- | --- | --- |
| `IMPORT-BEGIN` | Upstream B → downstream B | Begin staging the imported keys and subsequent updates for this slot range. Keep the staged copy hidden from reads. |
| `SOURCE-END` | Upstream A → downstream A | “That was my final write to this slot range before the move.” By the time downstream A processes this marker, it has applied that write. Cleanup follows the marker. |
| `TARGET-COMMIT` | Upstream B → downstream B | “I have imported this slot range and claimed it upstream.” By the time downstream B processes this marker, its staged copy is ready. It still needs the grant from downstream A before it can serve the range. |

## When downstream B may serve the slot

After B applies `TARGET-COMMIT`, downstream B reports readiness to downstream A.
After A also applies `SOURCE-END`, downstream A records the grant and fences old-owner reads.
B records the claim, exposes the staged data and announces ownership locally.
A releases its old copy after observing B’s claim.
A delayed cleanup from upstream must preserve A’s serving copy until that handoff.

The stream markers and the downstream grant are proposed protocol additions.
Persist progress by attachment and migration ID so a retry can repeat a grant or claim safely.
If a full sync skips a marker, reconcile ownership and staged data before serving the slot or permitting promotion.

## Example messages for one slot move

The following is a decoded command trace for slot 1 moving from upstream A to upstream B.
`CCR-MARK` and the downstream handoff messages are **proposed internal protocol additions**.
The names and argument layout are open for review.
`m`, `a` and `b` below stand for the same full identifiers on both streams:

| Alias | Field | Example value |
| --- | --- | --- |
| `m` | Existing atomic slot migration name | `7d37a1c6362e8a7b7e0f0ff9bc749a01835b34bd` |
| `a` | Upstream source shard ID | `3648ae52984c67cebdf151e43f268eeba29f8cc2` |
| `b` | Upstream target shard ID | `d169aed6e3974c9a50379c4cb12139a4a4396c24` |

**Upstream A → downstream A.**
The serving copy of `{22179}:counter` starts at 10.
Downstream A applies the last increment, then records that upstream A has finished writing this range.
It retains its serving copy until the local handoff.

```text
INCR {22179}:counter
CCR-MARK SOURCE-END m FROM-SHARD a TO-SHARD b SLOTSRANGE 1 1
```

**Upstream B → downstream B.**
The imported snapshot contains 10.
Downstream B stages the snapshot and the subsequent increment in stream order.
When it applies `TARGET-COMMIT`, its staged copy contains 11 and upstream B has claimed the slot.

```text
CCR-MARK IMPORT-BEGIN m FROM-SHARD a TO-SHARD b SLOTSRANGE 1 1
SET {22179}:counter 10
INCR {22179}:counter
CCR-MARK TARGET-COMMIT m FROM-SHARD a TO-SHARD b SLOTSRANGE 1 1
```

**Inside the downstream cluster.**
B tells A it has applied `TARGET-COMMIT(m)`.
Once A has also applied `SOURCE-END(m)`, A records the grant, fences its old serving copy and grants the range to B.
B records its claim, serves the staged value **11**, and announces ownership on its local cluster bus.
Each copy applied the increment once.
A can clean up after B’s claim is confirmed.

The streams can arrive in either order.
If B’s link stalls after `IMPORT-BEGIN`, A can receive `SOURCE-END` and still serve the old range.
B’s import stays hidden until both sides can complete the local handoff.
Across regions, the marker rides on the same ordered replication stream as the data it describes.
