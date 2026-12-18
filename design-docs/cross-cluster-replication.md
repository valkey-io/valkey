# Valkey Cross Cluster Replication design

# Table of contents

- [Introduction](#introduction)
  - [CCR rules](#ccr-rules)
  - [Control plane and operator responsibilities](#control-plane-and-operator-responsibilities)
  - [Definitions](#definitions)
- [Valkey commands](#valkey-commands)
  - [`CLUSTER SLOTDIFF`](#cluster-slotdiff)
    - [Slots and shards match](#slots-and-shards-match)
    - [Shard number mismatch](#shard-number-mismatch)
    - [Shards match but slots mismatch](#shards-match-but-slots-mismatch)
    - [Align slot ownership before enabling CCR](#align-slot-ownership-before-enabling-ccr)
  - [`CLUSTER SHARDMODE`](#cluster-shardmode)
  - [`CLUSTER SHARDREPLICATE`](#cluster-shardreplicate)
    - [Detaching and changing the upstream](#detaching-and-changing-the-upstream)
  - [`CLUSTER MYSHARD`](#cluster-myshard)
    - [Discovering the upstream shard over IPv4 or IPv6](#discovering-the-upstream-shard-over-ipv4-or-ipv6)
  - [`CLUSTER INFO [CCR]`](#cluster-info-ccr)
    - [Upstream view of multiple downstream shards](#upstream-view-of-multiple-downstream-shards)
    - [Downstream view of its upstream shard](#downstream-view-of-its-upstream-shard)
- [Shard configuration persistence](#shard-configuration-persistence)
  - [Control plane verification](#control-plane-verification)
  - [AOF recovery](#aof-recovery)
- [Valkey version compatibility](#valkey-version-compatibility)
- [CCR authentication](#ccr-authentication)
- [Connection management](#connection-management)
  - [Transient disconnect](#transient-disconnect)
  - [Sustained disconnect](#sustained-disconnect)
  - [Resuming the stream](#resuming-the-stream)
- [Failover](#failover)
  - [Intra-cluster failover](#intra-cluster-failover)
  - [Cross-cluster failover and emergency detach](#cross-cluster-failover-and-emergency-detach)
  - [Coordinated switchover](#coordinated-switchover)
- [Shard management during CCR](#shard-management-during-ccr)
- [Slot migration during CCR](#slot-migration-during-ccr)
  - [When downstream B may serve the slot](#when-downstream-b-may-serve-the-slot)
  - [Example messages for one slot move](#example-messages-for-one-slot-move)
  - [CCR link loss during slot migration](#ccr-link-loss-during-slot-migration)

# Introduction

This proposal describes how two independent Valkey clusters can replicate data from one cluster to the other, similar to [cross-cluster replication in OpenSearch](https://docs.opensearch.org/latest/tuning-your-cluster/replication-plugin/index/).
CCR uses Valkey’s ordinary asynchronous primary-replica replication, one shard pair at a time.
The downstream shard primary follows the upstream shard primary, applies its updates, and replicates them to its own local replicas.
A common disaster recovery use case is keeping a copy of a Valkey cluster’s data in a second geographic region.
Applications can read from the downstream cluster locally, and operators can switch writes to it during planned maintenance or disaster recovery.
This design adds commands for pairing and inspection, and a protocol for moving a slot migration info over replication between clusters while the two replication streams can lag independently.

## CCR rules

- At attachment, both clusters must have the same shard count and matching slot ranges on paired shards.
- Local replica counts may differ.
- Each shard keeps its native ID and both upstream and downstream record paired shard IDs.
- Each CCR stream stays within its configured shard pair for the lifetime of the attachment. Reconnects, failovers and slot migrations preserve the pairing. Switching to a different upstream shard requires a fresh attachment and a full sync.
- Each upstream shard can pair with one shard in each of several downstream clusters.
- Each upstream primary sends the same ordered replication history to its local replicas and to each paired downstream primary over separate connections.
- Each downstream primary feeds its own local replicas.
- The control plane pairs slotless shards one-to-one. [`CLUSTER SHARDREPLICATE`](#cluster-shardreplicate) rejects an attachment if another shard in the same downstream cluster already follows the selected upstream shard ID.
- Because shards attach independently, one upstream shard can be paired with its intended downstream shard while another is still unpaired or paired with a shard in a different downstream cluster.
- Cluster-bus traffic stays within each cluster.

## Control plane and operator responsibilities

The control plane or an operator provisions the clusters, prepares their slot layouts, authorizes attachments and decides when to reverse replication.
Valkey enforces `SHARDMODE`, validates peer shards, reconnects replication streams and maintains each cluster’s slot map.

`CLUSTER SHARDMODE` and `CLUSTER SHARDREPLICATE` affect only the addressed shard.
For a cluster-wide operation, the control plane or operator coordinates each step across all participating shards.

1. Use `CLUSTER SHARDS` to identify the current primary of each participating shard.
2. Send the appropriate command to each primary. For example, attaching a three-shard downstream cluster requires a separate `CLUSTER SHARDREPLICATE` command on each of its three primaries.
3. [Verify the result on every participating shard](#control-plane-verification) before proceeding. If a primary changes, rediscover the shard’s members and repeat verification on the new primary and eligible replicas.

Before declaring setup complete, confirm that every upstream shard is attached to its intended counterpart in each participating downstream cluster.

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

1. Run `CLUSTER SHARDS` on the downstream cluster to map the source and target shard IDs from `CLUSTER SLOTDIFF` to each current primary’s node ID and endpoint.
   Connect to the source primary, downstream A at `[2001:db8:1::10]:6379`.
   Verify that its node ID and the target’s primary role still match the plan.
   If either primary or the slot map has changed, rerun `CLUSTER SLOTDIFF` and repeat the lookup.
2. On downstream A, run the following command with the inclusive range and **downstream B’s primary node ID**:

   ```text
   CLUSTER MIGRATESLOTS SLOTSRANGE 5461 5999 NODE bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb
   ```

3. Control Plane will poll `CLUSTER GETSLOTMIGRATIONS` on downstream cluster until the migrations complete.
   After the new ownership propagates, rerun `CLUSTER SLOTDIFF` and check that clusters now match.
   If there are any diffs repeat the migrations process.

The control plane can now set each downstream shard to read-only and attach all three shard pairs.
See [Atomic slot migration](https://valkey.io/topics/atomic-slot-migration/) for details.

## `CLUSTER SHARDMODE`

```text
CLUSTER SHARDMODE READONLY
CLUSTER SHARDMODE READWRITE
```

Run either form on the shard’s current primary.
Command is idempotent so it can be repeated on the same shard if needed.   
`READONLY` rejects client writes and [slot management commands](#slot-migration-during-ccr) on the shard while replication continues.
The restriction follows the shard’s write mode, regardless of its CCR role or attachment status.
Operators can still add nodes with `CLUSTER MEET` and configure local replicas with `CLUSTER REPLICATE` subject to the usual command checks.
`READWRITE` returns an error while an incoming attachment exists, including while its stream is disconnected.
Detach the shard before enabling client writes.

While shard is in READONLY mode it must never delete keys with DEL command, because its TTL elapsed locally or evict a key to satisfy its own memory policy.
This follows the behavior of regular replica nodes and also applies while the CCR stream is disconnected.
Once a key’s TTL expires, client reads treat the key as missing, but the downstream retains it until it applies the deletion from the upstream.
The upstream determines when keys expire or are evicted, and the downstream applies the resulting deletions in replication order.

The shard primary increments `shard_mode_version` by one each time the mode changes.
Repeating the current mode leaves the version unchanged.
The primary sends the mode and version to its local replicas through the shard’s replication stream.
This propagation stays within the shard and uses no cluster gossip.
The paired shard in the other cluster manages its own write mode.

For example, a primary changes from `READONLY` at version 17 to `READWRITE` at version 18 and back to `READONLY` at version 19.
A replica still at version 17 reports the expected mode but has yet to apply the intervening `READWRITE` command.
The control plane waits for that replica to persist `READONLY` at version 19 before treating it as fenced.

Before attaching a shard or switching writers, the control plane [verifies the persisted write mode and version](#control-plane-verification) on the primary and every replica eligible for promotion.
Both write modes follow the shard-local acknowledgment and recovery rules in [Shard configuration persistence](#shard-configuration-persistence).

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

The supplied IP and port are a seed for discovery only. The downstream identifies the attachment by the verified upstream shard ID and saves the shard’s full membership. It does not store or report the seed separately.

- For an attachment request, the downstream shard primary checks that its own write mode is `READONLY`.
- If the mode is `READWRITE`, it rejects the request before starting replication or replacing data.
- The downstream primary reruns `CLUSTER SLOTDIFF`. A cluster-wide `MATCH` is necessary but does not validate the supplied endpoint.
- It runs `CLUSTER MYSHARD` on that endpoint. The returned slot ranges must match the addressed downstream shard’s ranges exactly. For shards with slots, the returned shard ID must match the upstream ID paired with that downstream shard in `shard_pairs`.
- If both shards have no slots, the control plane selects the pair by running `CLUSTER SHARDREPLICATE` on the intended downstream primary with the chosen upstream shard’s endpoint. Subsequent attachment checks use the saved upstream shard ID even if `SLOTDIFF` suggests a different pairing.
- For a slotless pair, `CLUSTER SHARDREPLICATE` checks for duplicate attachments as described below.
- If any check fails, the primary rejects the request and leaves the existing attachment and data unchanged. It saves the attachment and starts synchronization only after all checks pass.

**Duplicate check for slotless pairs.** The downstream primary performs this check during `CLUSTER SHARDREPLICATE`, before saving the attachment or starting synchronization.

1. Mark the upstream shard ID returned by `CLUSTER MYSHARD` as pending locally. Make it visible to other primaries before querying them.
2. Ask every other primary in the same downstream cluster whether the ID is in use. A promoted primary replies `UNKNOWN` until it [verifies its current configuration](#control-plane-verification). Once verified, it reports `IN_USE` for a saved or pending attachment to that ID, even if the link is down, and `UNUSED` otherwise.
3. Proceed only if every other primary replies `UNUSED` and the set of primaries is unchanged. Save the attachment before clearing the pending ID. On any other reply, timeout or primary change, reject the request and clear only this request’s pending ID.

If two downstream primaries try to attach to the same upstream shard concurrently, both requests may fail. The control plane can then retry them one at a time.

`CLUSTER SHARDREPLICATE <ip> <port>` requests attachment to the specified upstream.
`CLUSTER SHARDREPLICATE NO ONE` requests detachment from the configured upstream.
Both forms are idempotent. A verified retry for the same upstream shard preserves the existing attachment and checkpoint.
For a change, the primary saves the new attachment configuration in its local `nodes.conf`, returns `OK`, and propagates the change asynchronously to its local replicas.
Control plane checks that every node in the shard has saved the intended upstream shard ID after attach or cleared it after detach.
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
    participant P as Other downstream primaries
    C->>D: SHARDREPLICATE for a fresh attachment
    Note over D: Require READONLY before attaching.
    Note over D: Require a cluster-wide SLOTDIFF match.
    D->>U: Authenticate and run CLUSTER MYSHARD
    U-->>D: Shard ID, slot ranges and all shard members
    opt Both shards have no slots
        D->>D: Mark upstream shard ID as pending
        D->>P: Is this ID saved or pending?
        P-->>D: UNUSED, IN_USE or UNKNOWN from each primary
    end
    alt All attachment checks pass
        D->>D: Save shard ID and membership, then clear any pending ID
        D->>U: Start replication handshake
        U-->>D: Initial snapshot, then updates
    else An attachment check fails
        D->>D: Clear any pending ID for this request
        D-->>C: Reject request and preserve existing attachment and data
    end
```

**A fresh attachment replaces the downstream shard’s entire dataset.**
When the initial full sync installs the upstream snapshot, all downstream keys are removed and upstream keys are written.
The shard remains a primary in its local cluster and feeds the resulting data to its local replicas.
An attachment acknowledgment confirms that the downstream primary saved the attachment locally. 
Control plane will check replication progress separately before declaring the initial sync complete.

### Detaching and changing the upstream

- **Same upstream shard.** If the supplied endpoint is verified as a member of the attached shard, the downstream refreshes the saved membership and returns `OK` without resetting the checkpoint or starting another full sync.
- **Unreachable endpoint.** If the downstream cannot reach the supplied endpoint to verify the shard ID, it returns a retryable error and keeps the existing attachment and cached membership.
- **Different upstream shard.** The downstream repeats the cluster-wide and shard-pair checks before switching. A successful switch creates a fresh attachment and starts an initial full sync.
- **Detach.** `NO ONE` stops the incoming stream and reconnect attempts, clears the configured upstream identity and addresses, and preserves the current dataset and write mode. It can complete while the upstream is unreachable. Repeating it on an already detached shard returns `OK`.
  Each node retains the last valid checkpoint for that attachment with the data it applied, including across restart and promotion. Repeating `NO ONE` preserves this checkpoint. A fresh attachment or dataset replacement invalidates it.

If all cached addresses are stale, the control plane can supply a reachable member of the same upstream shard to refresh the topology:

```text
CLUSTER SHARDREPLICATE 2001:db8::20 6379
```

## `CLUSTER MYSHARD`

For upstream discovery, query any reachable member of the paired upstream shard.
The proposed reply includes that shard’s ID, slot ranges and members, with each node’s role, endpoint, IP and service port.
The downstream needs one reachable address to start. It saves all verified members for rediscovery.
[MYSHARD proposal](https://github.com/valkey-io/valkey/pull/4835)

The top-level fields `shard_mode` and `shard_mode_version` report the values the responding node last saved to its own `nodes.conf`.
In this example, shard A’s primary on port 30001 has saved `readwrite` at version 16.
Query the replica on port 30004 directly to check its saved values.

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
4# "shard_mode" => "readwrite"
5# "shard_mode_version" => (integer) 16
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

## `CLUSTER INFO [CCR]`

Use `CLUSTER INFO CCR` to check the health of cross-cluster replication for the queried node’s shard.
It shows which shards are paired, whether their links are up, how far replication has progressed and whether a full sync is underway.
The proposed `# CCR` section also appears in the full `CLUSTER INFO` reply.

**Check the two replication paths independently.**
`INFO REPLICATION` on primary will show node's view of its replicas for in-cluster replication.  
`CLUSTER INFO CCR` on upstream will show view of downstream shards for CCR.    
`INFO REPLICATION` on replica will show node's view of primary for in-cluster replication.    
`CLUSTER INFO CCR` on downstream will show node's view of upstream shard for CCR.
A downstream primary can keep up with its upstream while a local replica falls behind.
Conversely, all local replicas can be caught up while the cross-cluster link is down and the entire downstream shard is serving stale data.

Run either form on any shard member. Local replicas report their saved attachment and cached topology.
Only the primary reports the live CCR connections it manages.
The `role` field in `# CCR` describes the shard’s part in cross-cluster replication.
A downstream primary reports `role:downstream` here and `role:master` in `INFO REPLICATION`.
For a cluster-wide view, the control plane uses `CLUSTER SHARDS` to get the slot ranges and current primaries, queries those primaries in parallel, and combines the replies by `local_shard_id`.
The examples abbreviate IDs and show the same shard pair from both ends.

### Upstream view of multiple downstream shards

In a three-shard upstream cluster, shard A’s primary reports only its own connections, one to each of two downstream clusters.
The ordinary cluster fields are abbreviated.

```text
> CLUSTER INFO
cluster_state:ok
...

# CCR
role:upstream
local_shard_id:ab70…
shard_mode:readwrite
shard_mode_version:16
replid:6f03…
replid2:4ac1…
repl_offset:9200
second_repl_offset:8801
repl_backlog_active:1
repl_backlog_size:1048576
repl_backlog_first_byte_offset:8001
repl_backlog_histlen:1200
connected_downstreams:2
downstream0:shard_id=d41a…,node_id=d101…,ip=2001:db8:1::10,port=6379,state=online,offset=9100,lag=1
downstream1:shard_id=e72c…,node_id=e201…,ip=2001:db8:2::10,port=6379,state=online,offset=8750,lag=2
```

The upstream reports the current and previous replication IDs, their offsets and the available backlog once for the source stream.
In this example the backlog holds bytes 8001 through 9200. 
A partial sync requires both a compatible replication history and the requested bytes in the backlog.
`connected_downstreams` counts the connected downstream primaries, with one numbered entry per connection.
As in a primary’s `INFO REPLICATION` reply, `offset` is the last byte offset the receiver acknowledged and `lag` is the number of seconds since its last acknowledgment while online.
When the upstream detects a disconnect, it removes the entry and decrements `connected_downstreams`.
The control plane compares the reported shard IDs with the expected shard pairs to identify missing connections.
After a downstream election, the new primary authenticates with the same downstream shard ID.
The upstream primary updates the saved node ID, IP address and port for that shard and propagates the change to its local replicas.

### Downstream view of its upstream shard

On the primary of downstream shard `d41a…`, the `# CCR` section of `CLUSTER INFO` shows the incoming stream and the last known upstream membership.

```text
> CLUSTER INFO
cluster_state:ok
...

# CCR
role:downstream
local_shard_id:d41a…
shard_mode:readonly
shard_mode_version:17
upstream_shard_id:ab70…
upstream_source_node_id:a010…
last_successful_sync_duration_ms:1240
upstream_sync_in_progress:0
upstream_replid:6f03…
read_offset:9180
applied_offset:9100
upstream_topology_stale:0
upstream_node_count:2
upstream_node0:node_id=a010…,role=primary,ip=2001:db8::10,port=6379
upstream_node1:node_id=a011…,role=replica,ip=2001:db8::11,port=6379
connected_downstreams:0
```

The downstream has read through byte 9180 of `upstream_replid` and applied through byte 9100, leaving 80 bytes to apply.
To measure how far the downstream trails the source, compare `applied_offset` with the upstream primary’s `repl_offset` after verifying that both refer to the same replication history.
During a full sync, the reply includes `upstream_sync_in_progress:1`, `upstream_sync_read_bytes` and `upstream_sync_last_io_seconds_ago`.
When the transfer size is known, it also includes `upstream_sync_total_bytes`, `upstream_sync_left_bytes` and `upstream_sync_perc`.
The numbered upstream nodes are the last known members discovered with `CLUSTER MYSHARD`.
Match `upstream_source_node_id` to a member’s `node_id` to find the source’s IP address and port.
Each attached node reports its saved `upstream_shard_id` and last known upstream membership even when the link is down.
While the link is down, the primary reports `upstream_link_down_since_seconds` and omits `upstream_source_node_id`.
The downstream retains its last valid checkpoint and cached topology.
After detach, the node omits `upstream_shard_id`, topology and stream fields. If it has a valid checkpoint for the detached dataset, it reports that checkpoint separately, for example:

```text
detached_checkpoint:upstream_shard_id=ab70…,replid=6f03…,applied_offset=9100
```

During switchover, the control plane tracks the overall operation. Each shard reports its own write mode, version, attachment and replication progress.
For a promotion decision, query the current primary directly and verify that `local_shard_id` matches the intended shard.
If the primary changes, repeat the query on its successor.

# Shard configuration persistence

Each shard member saves its own configuration in its local `cluster-config-file` (normally `nodes.conf`).
The local node entry identifies the shard.
Each `vars` line groups related settings for cluster epochs, SHARDMODE or CCR.
For each paired downstream shard, the upstream saves the shard ID and the last known primary’s node ID, IP address and port.
On a downstream shard, the local node entry and the configured upstream shard ID identify the active pair.

| Command | What each local node saves |
| --- | --- |
| `CLUSTER SHARDMODE READONLY\|READWRITE` | The write mode and its version. |
| `CLUSTER SHARDREPLICATE <ip> <port>` | The verified upstream shard ID and every upstream shard member’s node ID, role, IP address and port. The downstream primary propagates topology changes to its local replicas. |
| `CLUSTER SHARDREPLICATE NO ONE` | Remove all upstream configuration and cached topology from `nodes.conf`. |

**Primary acknowledgment.** For a write-mode change, attach, or detach, the shard primary applies the change and returns `OK` once it has durably saved the requested configuration locally.
It propagates the change to its local replicas over the ordinary asynchronous replication stream.
Each replica applies the change and saves it in its own `nodes.conf`.

## Control plane verification

Before proceeding with a step that depends on a configuration change, the control plane uses `CLUSTER SHARDS` to identify the shard’s current primary and local replicas.
It checks the primary and every local replica eligible for promotion.

- **Write mode.** Send [`CLUSTER MYSHARD`](#cluster-myshard) directly to each of these nodes. Proceed only when every node reports the requested `shard_mode` and its `shard_mode_version` matches the current primary’s persisted version.
- **Replication.** Run [`CLUSTER INFO CCR`](#cluster-info-ccr) directly on each required node and verify that `local_shard_id` identifies the expected local shard. After attach, verify that `upstream_shard_id` matches the intended upstream shard. After detach, verify that the reply omits `upstream_shard_id`.

If a required node is unreachable or behind, the control plane waits and polls again.
If shard membership or the primary changes during verification, the control plane reruns `CLUSTER SHARDS` and repeats the checks against the current membership.
A new or returning replica must synchronize the current configuration and data before it becomes eligible for promotion.

**If the primary fails before verification completes.** A promoted replica may have missed a write fence or a detach.
Its local file alone cannot establish that its saved configuration is current.
On restart or promotion, a CCR-managed shard keeps client writes fenced and its upstream stream closed until the current configuration can be verified.
For example, if a detachment was pending, retry the detachment before enabling writes.
Before serving reads for a slot, a restarted or promoted downstream primary must also [verify that it still owns the slot](#when-downstream-b-may-serve-the-slot). Verifying the attachment alone is insufficient.

**Example upstream `nodes.conf` (excerpt).** Shard `ab70…` is writable at mode version 16 and is paired with shards `d41a…` and `e72c…` in two downstream clusters.
Once caught up, each replica in this upstream shard saves the same shard mode, mode version and downstream entries as the primary. Each node marks its own entry as `myself`.
If `e72c…` disconnects, [`CLUSTER INFO CCR`](#upstream-view-of-multiple-downstream-shards) reports one connected downstream. Both entries remain in `nodes.conf`, identified by shard ID regardless of connection order.

```text
a010000000000000000000000000000000000001 2001:db8::10:6379@16379,,shard-id=ab70000000000000000000000000000000000001 myself,master - 0 0 8 connected 0-5460
a011000000000000000000000000000000000002 2001:db8::11:6379@16379,,shard-id=ab70000000000000000000000000000000000001 slave a010000000000000000000000000000000000001 0 0 8 connected
vars currentEpoch 12 lastVoteEpoch 8
vars shardMode readwrite shardModeVersion 16
vars downstream0 shardId=d41a000000000000000000000000000000000001,nodeId=d101000000000000000000000000000000000001,ip=2001:db8:1::10,port=6379
vars downstream1 shardId=e72c000000000000000000000000000000000002,nodeId=e201000000000000000000000000000000000002,ip=2001:db8:2::10,port=6379
```

**Example downstream `nodes.conf` (excerpt).** This shard is read-only at mode version 17 and follows upstream shard `ab70…`.
Each replica saves the same CCR fields in its own file, where `myself` identifies that replica.
The same CCR settings use camel case in `nodes.conf` and snake case in [`CLUSTER INFO CCR`](#downstream-view-of-its-upstream-shard). Only the command reports live connection details.

```text
d101000000000000000000000000000000000001 2001:db8:1::10:6379@16379,,shard-id=d41a000000000000000000000000000000000001 myself,master - 0 0 8 connected 0-5460
d102000000000000000000000000000000000002 2001:db8:1::11:6379@16379,,shard-id=d41a000000000000000000000000000000000001 slave d101000000000000000000000000000000000001 0 0 8 connected
vars currentEpoch 12 lastVoteEpoch 8
vars shardMode readonly shardModeVersion 17
vars upstreamShardId ab70000000000000000000000000000000000001
vars upstreamNodeCount 2
vars upstreamNode0 nodeId=a010000000000000000000000000000000000001,role=primary,ip=2001:db8::10,port=6379
vars upstreamNode1 nodeId=a011000000000000000000000000000000000002,role=replica,ip=2001:db8::11,port=6379
```

After detach, the upstream shard ID and cached upstream nodes are gone. The absence of an upstream shard ID tells the node to keep the stream closed.
Detach preserves write-mode version 17.

```text
vars currentEpoch 12 lastVoteEpoch 8
vars shardMode readonly shardModeVersion 17
```

## AOF recovery

When AOF is enabled, replay must restore each upstream operation or transaction and its checkpoint together.
An AOF rewrite must preserve the attachment identity and the [upstream checkpoint](#resuming-the-stream) corresponding to the rewritten data.
While attached, the downstream requests a full sync if the checkpoint is missing or does not match the recovered data and attachment.
After detach, rewrite and replay preserve the detached checkpoint with its data without reopening the stream.

For each [unfinished slot handoff](#when-downstream-b-may-serve-the-slot), preserve the migration ID, slot range, staged keys and local grant or claim state across rewrite and replay.
Restore the slot’s importing state before loading its staged keys so they remain hidden until the target records its claim.
Once the source grants the slot, its old copy must stay fenced across restarts. If ownership cannot be verified, block reads for that slot.

# Valkey version compatibility

Before enabling CCR or changing SHARDMODE, verify that all participating primaries, their replicas and eligible failover nodes support the CCR.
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

**Transport.** This design requires `tls-replication yes` on the downstream for every outgoing CCR connection, including `SLOTDIFF` preflight, discovery, topology refresh, synchronization and reconnects.
Use the upstream node’s `tls-port` and reject the connection if TLS is unavailable. Never fall back to plaintext. `tls-cluster` controls the cluster bus and cannot by itself secure CCR connections.
Before sending `AUTH`, the downstream validates the peer certificate chain and checks that the authenticated identity is authorized by the operator for the intended upstream cluster. A discovery reply alone cannot authorize a peer.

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

A separate user with different ACL (usually an admin level account) can be used to execute commands such as `CLUSTER SHARDMODE` and `CLUSTER SHARDREPLICATE` on the downstream cluster.
To execute commands on the upstream nodes downstream node **explicitly supplies** the `ccr-repl-user` credentials via its `AUTH` option.

# Connection management

Each downstream shard primary manages its own replication connection.
As in regular Valkey replication, it retains its replication history and applied offset across a disconnect so it can request the missing updates when it reconnects.
A connection loss preserves the CCR attachment and the shard’s write mode.

While attached, the downstream primary periodically authenticates to a reachable member from its saved topology and runs `CLUSTER MYSHARD`.
If the returned shard ID matches the saved ID, the primary saves the complete updated membership and propagates changes to its local replicas.
If a refresh fails, it retains the last known membership and reports `upstream_topology_stale:1` in `CLUSTER INFO CCR` until the next successful refresh.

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
Before sending `AUTH` with the `ccr-repl-user` credentials to the returned primary endpoint, the downstream [authorizes the TLS peer](#ccr-authentication).
If authorization fails, it closes the connection without sending credentials and retries discovery through other trusted members.
After authentication, it verifies that the endpoint reports the paired shard ID and the primary role before requesting synchronization.
If no member is reachable or no primary can be verified, the shard stays disconnected and continues retrying while the attachment is configured.
This works over IPv4 or IPv6 without cross-cluster gossip.

## Resuming the stream

Each downstream shard tracks its upstream replication ID and last applied upstream byte offset separately from its local replication history.
The downstream primary propagates each complete upstream operation (or transaction) and its upstream checkpoint as one atomic apply unit on its local stream.
Even a filtered upstream-local operation advances the checkpoint. Downstream-only operations advance only the local offset.
Local replicas and persistence replay install the checkpoint together with the effects it describes. A full-sync snapshot includes the corresponding checkpoint and attachment identity.
A fresh attachment or replacement full sync invalidates the old applied checkpoint before replacing data.
Install the new checkpoint with the complete snapshot so an interrupted transfer cannot leave a valid checkpoint for a partially replaced dataset.
After reconnect or promotion, use that upstream checkpoint for `PSYNC` only when it belongs to the paired attachment and matches the installed data. If it is missing or inconsistent, request a full sync.
If the upstream can supply the missing history, it sends the outstanding updates and continues streaming.
Otherwise, the affected shard performs a full sync.
Other shard pairs recover independently.

**Replacement full sync during a [slot handoff](#when-downstream-b-may-serve-the-slot).** Upstream A’s snapshot may omit slots it has already transferred to upstream B.
Downstream A retains its serving copy of each affected slot separately from the replacement snapshot until it observes that downstream B has recorded its claim for the same migration.
Installing the snapshot does not lift a read fence. Once A grants the slot to B, A must keep its old copy hidden.

# Failover

## Intra-cluster failover

When a local replica becomes primary, the shard keeps its ID, slots, write mode, and CCR pairing.
The upstream cluster continues to supply the stream, and the downstream cluster continues to apply it.

- **Upstream election.** The downstream primary queries a known upstream shard member with `CLUSTER MYSHARD`, verifies the paired shard ID, and reconnects to the newly elected upstream primary.
- **Downstream election.** The promoted node restores its attachment record from `nodes.conf` and keeps the stream closed if no upstream shard ID is configured or it cannot verify that its configured upstream shard ID matches the intended pairing.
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

When the upstream region is unreachable, an operator can explicitly authorize the control plane to restore writes using the data available on the downstream.
By choosing emergency promotion, the operator accepts that acknowledged upstream writes may be missing and that an interrupted full sync may leave an incomplete dataset.
The amount of data lost can exceed the writes in flight when the connection failed.
The control plane can proceed without an upstream acknowledgment, a final replication offset, or proof that a full sync completed.
For a whole-cluster promotion, run the following steps across all shard pairs.

1. **Detach while read-only.**
   Run `CLUSTER SHARDREPLICATE NO ONE` on each downstream shard primary.
   This stops the incoming stream and reconnect attempts, preserves the local data, and leaves the shard read-only.
   Detach can complete immediately on the downstream even if the upstream is unreachable or the initial snapshot is still being installed.
2. **Fence the former writers and confirm detachment.**
   Fence all former upstream writers externally or confirm they cannot serve clients, including after restart. A WAN outage alone cannot establish that fence. Keep the downstream read-only until it is confirmed.
   Run `CLUSTER INFO CCR` on each current downstream primary. Confirm that the reply identifies the expected local shard and omits `upstream_shard_id`. A disconnected link alone does not confirm detachment.
   If the primary changes, confirm detachment on its successor before enabling writes.
   If a slot handoff was in progress, resolve local ownership before opening the affected slots to writes.
3. **Enable client writes.**
   Run `CLUSTER SHARDMODE READWRITE` on each promoted shard primary.
   [Verify `READWRITE` and its version](#control-plane-verification) on each promoted shard before directing client traffic to the promoted cluster.

## Coordinated switchover

Use coordinated switchover for a planned transfer while both clusters are reachable.
The operator or control plane fences upstream writes, leaves replication running, and waits for every downstream shard to apply its upstream partner’s final writes before detaching.
During the transition, both clusters can be read-only.

| Step | Operator action | Condition before continuing |
| --- | --- | --- |
| 1. Fence the upstream | Run `CLUSTER SHARDMODE READONLY` on every current upstream shard primary. Leave every shard attached. | [Verify `READONLY` and its version](#control-plane-verification) on each upstream shard. The fence must cover in-flight writes and any node that can become a writer during the operation. |
| 2. Wait for each shard | After fencing, record each upstream shard’s replication ID and offset. Wait for the paired downstream to apply through that position on compatible history. | Every pair must reach its own checkpoint and finish any pending slot handoff. If a primary changes or a shard becomes unreachable, revalidate its fence and checkpoint before proceeding. |
| 3. Detach the downstream | Issue `CLUSTER SHARDREPLICATE NO ONE` on every downstream shard primary. | [Verify detachment](#control-plane-verification) and check each primary’s `detached_checkpoint` against step 2. Both clusters still reject client writes. |
| 4. Enable the new writer | Issue `CLUSTER SHARDMODE READWRITE` on every former downstream shard primary. | [Verify `READWRITE` and its version](#control-plane-verification) on each former downstream shard before directing client writes there. Keep the former upstream read-only. |
| 5. Reverse replication | On each former upstream shard primary, issue `CLUSTER SHARDREPLICATE <new-upstream-ip> <port>` for its partner. | Verify that every reversed link is healthy and caught up before declaring cross-cluster protection restored. |

Before enabling writes, the control plane queries `CLUSTER INFO CCR` on each current downstream primary. If a replica takes over after detach, the successor must validate its own checkpoint against its installed data and the control plane must repeat the checks on that successor.
Keep the shard read-only unless the checkpoint identifies the intended former upstream shard and reaches the offset recorded in step 2 on compatible replication history.
If a planned switchover stops after only some shards detach, keep both clusters read-only and resume from the last confirmed step.
A WAN disconnect alone never promotes a cluster.

# Shard management during CCR

The control plane adds, replaces and removes nodes in each cluster and coordinates changes to the number of shards.
It prepares new shards before moving slots to them and migrates slots from retiring shards before removing them.

**Replace a failed node.** When a primary or replica fails, the control plane provisions a replacement server in the affected cluster.
If the primary failed, the control plane waits for [local failover](#intra-cluster-failover) and identifies the promoted primary with `CLUSTER SHARDS`.
In either case, the replacement joins the existing shard as a replica. The shard keeps its ID, slots and CCR pairing.

1. Run `CLUSTER MEET <replacement-ip> <port>` on an existing member of the same cluster. Wait until the replacement sees the shard’s current primary in its local cluster topology.
2. Run `CLUSTER REPLICATE <primary-node-id>` on the replacement. Cluster gossip supplies the local topology. The primary’s replication stream supplies the data, shard mode and version, and any CCR attachment and checkpoint.
3. Wait for synchronization and [verify the replacement’s configuration](#control-plane-verification) before it becomes eligible for promotion. Remove the retired node’s ID from cluster membership with `CLUSTER FORGET` on the remaining nodes.

**Add a shard.** The control plane introduces a new primary without slots in the upstream cluster and a matching primary in each downstream cluster.
It adds local replicas to each new shard using the same membership and replication commands.
The control plane sets each new downstream shard to `READONLY`, attaches it to the intended upstream shard with `CLUSTER SHARDREPLICATE`, and checks the paired shard IDs with `CLUSTER INFO CCR`.
Empty slot ranges alone cannot distinguish multiple new shards.
Once every pair is verified and connected, the control plane starts [slot migration](#slot-migration-during-ccr) on the upstream source shards.

**Remove a shard.** The control plane first migrates all slots off the retiring upstream shard and waits for the corresponding handoffs in every downstream shard.
It verifies that all retiring shards have zero slots and no pending handoffs, then detaches each retiring downstream shard with `CLUSTER SHARDREPLICATE NO ONE`.
After verifying detachment, the control plane issues `CLUSTER FORGET <node-id>` for each retiring node on a remaining member of the same cluster.
Cluster gossip propagates the removal. Before decommissioning the servers, the control plane verifies that no remaining member lists the retired node IDs.

# Slot migration during CCR

**CCR supports only atomic slot migration.**
The control plane starts every slot move with `CLUSTER MIGRATESLOTS` on the writable upstream source primary. It can also cancel the move there while the shard is writable.
Legacy migrations bypass the markers that tell downstream shards when to transfer ownership.

Valkey enforces this rule even when an operator connects directly to a writable upstream shard.
While the shard has a downstream attachment, Valkey rejects client-issued `CLUSTER SETSLOT`, `MIGRATE` and the direct ownership changes listed below, even if the CCR link is down.
It returns an error before changing slot state or transferring keys and directs the caller to use `CLUSTER MIGRATESLOTS`.

Every shard in `READONLY` mode enforces two restrictions on client commands.

- **Key writes.** Valkey classifies `MIGRATE` as a write command, so the shard’s `READONLY` mode rejects it before it transfers any keys. This also applies to `MIGRATE ... COPY`. The same write check rejects incoming `RESTORE` and `RESTORE-ASKING` commands.
- **Slot management.** The shard explicitly rejects `CLUSTER MIGRATESLOTS`, `CLUSTER CANCELSLOTMIGRATIONS`, and all forms of `CLUSTER SETSLOT`. It also rejects direct ownership changes through `CLUSTER ADDSLOTS`, `CLUSTER ADDSLOTSRANGE`, `CLUSTER DELSLOTS`, `CLUSTER DELSLOTSRANGE`, and `CLUSTER FLUSHSLOTS`. These administrative commands do not carry the `WRITE` flag.

These restrictions apply to an upstream shard fenced for switchover and to a downstream shard that remains read-only after a disconnect or detach.
Operators can still inspect migrations with `CLUSTER GETSLOTMIGRATIONS`, and the downstream shard can complete the internal CCR handoff described below.
The control plane can [align slot ownership on the downstream cluster](#align-slot-ownership-before-enabling-ccr) before setting the shards to `READONLY` and attaching them.

**Verify both ends before moving slots.**
Before starting `CLUSTER MIGRATESLOTS`, the upstream source primary checks with the target primary that both shards have a pair in each downstream cluster served by either shard.
This check includes disconnected attachments. The list of live connections alone is insufficient.
If any pair is missing or cannot be verified, the source rejects the move before transferring any keys. The control plane can [complete the pairing](#shard-management-during-ccr) and retry.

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

The proposed `CCR-MARK` command carries one of the four events below.
Each marker names the same atomic migration, upstream source and target shard IDs, and slot range.
Processing a marker proves progress on that shard’s stream only.

| Proposed marker | Who sends it | What it tells the downstream |
| --- | --- | --- |
| `IMPORT-BEGIN` | Upstream B → downstream B | Begin staging the imported keys and subsequent updates for this slot range. Keep the staged copy hidden from reads. |
| `SOURCE-END` | Upstream A → downstream A | Upstream A emits this marker only after it observes that B owns the range. By the time downstream A processes the marker, it has applied A’s final write to the range. Cleanup follows the marker. |
| `TARGET-COMMIT` | Upstream B → downstream B | “I have imported this slot range and claimed it upstream.” By the time downstream B processes this marker, its staged copy is ready. It still needs the grant from downstream A before it can serve the range. |
| `IMPORT-ABORT` | Upstream B → downstream B | The import failed or was canceled before B claimed the range. Discard the staged copy and clear the pending import only for the matching attachment and migration ID. The abort does not change which shard serves the range. |

**Failed or canceled import.** After cleaning up a failed import, upstream B emits `IMPORT-ABORT` when it propagates `CLUSTER SYNCSLOTS FINISH STATE FAILED` to its local replicas.
If upstream A paused writes, it resumes them without emitting `SOURCE-END`.
Downstream B ignores a duplicate abort or one for an earlier migration, so a retry with a new migration ID can safely stage the same range.

## When downstream B may serve the slot

**Complete handoffs in order for each slot.** Only the current downstream owner can grant the slot, and at most one shard may serve it at a time.
After downstream B applies `TARGET-COMMIT`, it reports readiness to downstream A.
Once A owns the slot, has applied `SOURCE-END` and has received B’s readiness for the same migration, A records the grant and stops serving the slot before sending the grant to B.
Only after receiving that grant does B record its claim, expose the staged data and announce ownership locally.
A releases its old copy after observing B’s claim.
A delayed cleanup from upstream must preserve A’s serving copy until that handoff.

**Recovering a handoff after failover.** Before A records a grant, A and every replica eligible for promotion must durably record the read fence, attachment, migration ID, range and target B. B likewise persists its claim and the corresponding data on all eligible members before serving the range or acknowledging the claim.
A new replica must catch up on these records before becoming eligible. A replacement snapshot must preserve these local records.

After promotion, the current downstream primaries exchange their durable records for the same attachment, migration ID and range. A’s successor blocks reads until it verifies ownership. A missing local grant never proves ownership.
If A has the fence but no confirmed claim, A keeps the range fenced and reissues the grant to the recorded target once it verifies `SOURCE-END` and B’s readiness. B repeats its readiness message until it receives the grant, then returns its recorded claim on every retry.
If B has already claimed the range, A accepts the matching claim and releases its old copy without reopening it.
If the records disagree or cannot be verified, keep reads and promotion blocked for that range while replication continues.

For example, if a slot moves A → B → C, B may receive `SOURCE-END` for the move to C while it is still waiting for A’s grant.
While B’s import is hidden, B serves no reads for that slot and cannot grant it to C, even if C is ready.
B must first record its claim from A. Once B grants the slot to C, replaying the earlier grant or claim cannot make B serve it again.

**Recovering skipped markers.** Each upstream shard retains its ordered migration markers and their stream positions until every affected downstream confirms the handoff or abort. A full sync includes these records through the snapshot checkpoint and any staged data needed to complete the import.
Each downstream restores the matching marker state with the snapshot. If A’s snapshot omits the slot, A keeps its [retained copy](#resuming-the-stream) fenced. B reports readiness only after restoring the complete target data through `TARGET-COMMIT`.
The downstream primaries then retry the same handoff. Only B’s verified claim allows B to serve the range.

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

## CCR link loss during slot migration

Either cross-cluster stream can disconnect during the move from A to B.
A CCR disconnect alone does not abort the migration. Downstream B keeps the staged copy hidden until it receives `IMPORT-ABORT` or completes the handoff.
The downstream shards use the progress they have recorded for the same attachment and migration ID to decide who may serve the range.
The table assumes A owns the slot when the handoff begins. Later handoffs of that slot wait for B to record its claim.

| Progress when the link drops | Downstream behavior |
| --- | --- |
| A has not applied `SOURCE-END`. | A keeps serving its copy, which may be stale. B keeps its staged copy hidden even if it has applied `TARGET-COMMIT`. |
| A has applied `SOURCE-END`, but B has not applied `TARGET-COMMIT`. | A retains its serving copy and waits for B to report readiness. B keeps the import hidden until the handoff completes. |
| Both markers are applied, but A has not recorded the grant. | B reports readiness and the shards can complete the local handoff without waiting for either cross-cluster stream to reconnect. |
| A has recorded the grant, but B has not recorded its claim. | A stays fenced. Retry the grant and claim with the same migration ID. The range is unavailable until B records its claim. |
| B has recorded its claim. | B remains the serving owner. A stays fenced and releases its old copy once it observes B’s claim. |

On reconnect, [resume each interrupted stream](#resuming-the-stream) from its last applied checkpoint.
If a full sync skips a required marker or the replacement snapshot leaves ownership uncertain, block reads and promotion for the affected range and [recover the handoff](#when-downstream-b-may-serve-the-slot). Whether A can safely resume reads earlier remains an [open question](#status-and-open-questions).
