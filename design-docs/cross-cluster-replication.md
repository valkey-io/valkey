# Cross-Cluster Replication

## Table of contents

- [Overview](#overview)
  - [CCR requirements and guarantees](#ccr-requirements-and-guarantees)
  - [Definitions](#definitions)
- [Control plane responsibilities](#control-plane-responsibilities)
- [Valkey responsibilities](#valkey-responsibilities)
  - [1. Compare shard layouts with `CLUSTER SHARDCOMPARE`](#1-compare-shard-layouts-with-cluster-shardcompare)
    - [Command behavior](#command-behavior)
      - [Timeouts and remote errors](#timeouts-and-remote-errors)
      - [Authentication](#authentication)
    - [Comparison results](#comparison-results)
      - [Match](#match)
      - [Shard count mismatch](#shard-count-mismatch)
      - [Slot mismatch](#slot-mismatch)
      - [Zero-slot shards](#zero-slot-shards)
  - [2. Configure node roles with `cluster-ccr-role`](#2-configure-node-roles-with-cluster-ccr-role)
    - [Downstream behavior](#downstream-behavior)
      - [Client commands](#client-commands)
      - [Cluster commands](#cluster-commands)
    - [Role transitions](#role-transitions)
      - [Upstream to downstream](#upstream-to-downstream)
      - [Downstream to upstream](#downstream-to-upstream)
  - [3. Discover shard members with `CLUSTER MYSHARD`](#3-discover-shard-members-with-cluster-myshard)
  - [4. Attach shard pairs with `CLUSTER SHARDREPLICATE`](#4-attach-shard-pairs-with-cluster-shardreplicate)
    - [Command behavior](#command-behavior-1)
      - [Idempotency](#idempotency)
      - [Validation before attach](#validation-before-attach)
        - [Downstream validation](#downstream-validation)
        - [Upstream validation](#upstream-validation)
      - [Attach flow](#attach-flow)
        - [Timeouts and remote errors](#timeouts-and-remote-errors-1)
        - [Authentication](#authentication-1)
      - [Typical detach flow](#typical-detach-flow)
    - [Replication](#replication)
      - [Resuming the replication stream](#resuming-the-replication-stream)
    - [Connection management](#connection-management)
      - [Periodic refresh of upstream shard topology](#periodic-refresh-of-upstream-shard-topology)
      - [Temporary disconnect](#temporary-disconnect)
      - [Prolonged disconnect](#prolonged-disconnect)
      - [Upstream failover](#upstream-failover)
      - [Downstream failover](#downstream-failover)
  - [5. Verify replication with `CLUSTER INFO CCR`](#5-verify-replication-with-cluster-info-ccr)
    - [Command and reply format](#command-and-reply-format)
      - [Fields shared with INFO REPLICATION](#fields-shared-with-info-replication)
      - [Fields common to upstream and downstream views](#fields-common-to-upstream-and-downstream-views)
    - [Fields in the upstream view](#fields-in-the-upstream-view)
      - [Upstream with no connected downstreams](#upstream-with-no-connected-downstreams)
    - [Fields in the downstream view](#fields-in-the-downstream-view)
      - [Downstream after detach](#downstream-after-detach)
    - [Temporary disconnect and reconnect](#temporary-disconnect-and-reconnect)
      - [While the link is down](#while-the-link-is-down)
      - [After streaming resumes](#after-streaming-resumes)
  - [6. CCR topology gossip](#6-ccr-topology-gossip)
    - [Cluster bus gossip and extensions](#cluster-bus-gossip-and-extensions)
    - [Proposed CCR shard peers extension](#proposed-ccr-shard-peers-extension)
    - [What a shard advertises](#what-a-shard-advertises)
    - [CCR extension payload](#ccr-extension-payload)
      - [Binary layout](#binary-layout)
      - [Upstream example](#upstream-example)
      - [Downstream example](#downstream-example)
    - [How nodes converge](#how-nodes-converge)
  - [7. CCR persistence in `nodes.conf`](#7-ccr-persistence-in-nodesconf)
    - [How the server handles the `ccr` field](#how-the-server-handles-the-ccr-field)
    - [Upstream view](#upstream-view)
      - [UPSTREAM A PRIMARY NODE](#upstream-a-primary-node)
      - [UPSTREAM A REPLICA NODE](#upstream-a-replica-node)
    - [Downstream view](#downstream-view)
      - [DOWNSTREAM A PRIMARY NODE](#downstream-a-primary-node)
      - [DOWNSTREAM A REPLICA NODE](#downstream-a-replica-node)
  - [8. Atomic slot migration during upstream resharding](#8-atomic-slot-migration-during-upstream-resharding)
    - [CCR with ASM](#ccr-with-asm)
    - [Rollback during ASM](#rollback-during-asm)
- [Implementation and testing](#implementation-and-testing)
  - [Unit tests](#unit-tests)
  - [Integration tests](#integration-tests)
- [Future improvements](#future-improvements)
- [References](#references)

## Overview

Cross-cluster replication (CCR) copies data in one direction between two independent Valkey clusters.
An upstream shard can replicate to multiple downstream shards, one per downstream cluster, while each downstream shard can follow only one upstream shard at a time.
Applications write to the upstream cluster and can read from the downstream cluster.
For disaster recovery, an operator can keep a copy of the data in a second region.
For global caching, applications can read from a nearby downstream cluster to reduce latency.
Replication is asynchronous, so downstream reads may lag behind upstream writes.

To set up CCR in Valkey, an operator pairs shards that own the same hash slots in each cluster.
Each downstream primary follows its paired upstream primary using Valkey’s existing replication protocol.
It applies incoming updates, serves reads, and forwards the updates to its local replicas.
In-cluster and cross-cluster replication each support IPv4 or IPv6, and the control plane can configure the addresses advertised to clients with `CONFIG SET cluster-announce-client-ipv4 <address>` or `CONFIG SET cluster-announce-client-ipv6 <address>`.
The two clusters manage their membership and failover independently.
Valkey does not automatically promote a downstream cluster when the upstream becomes unavailable.
CCR failover requires explicit action by an operator or control plane.

### CCR requirements and guarantees

Matching letters identify paired shards, and the arrows show the direction of replication.

```text
Upstream cluster                              Downstream cluster
Upstream shard A (slots 0–8191)      ──────→  Downstream shard A (slots 0–8191)
Upstream shard B (slots 8192–16383)  ──────→  Downstream shard B (slots 8192–16383)
```

- At attachment, both clusters must have the same shard count and matching hash slot ranges on paired shards.
- Local replica counts may differ.
- Each shard keeps its own ID, and both clusters record the paired shard IDs.
- Each shard pair has its own CCR stream for the lifetime of the attachment.
- Reconnects, local failovers, and slot migrations preserve the pairing.
- Switching to a different upstream shard requires a fresh attachment and a full sync.
- Each upstream primary sends the same ordered replication history to its local replicas and to each paired downstream primary over separate connections.
- Each downstream primary feeds its own local replicas.
- The control plane pairs shards with no slots one-to-one.
- Valkey rejects an attachment if another shard in the same downstream cluster already follows the selected upstream shard ID.
- Shards attach independently, so one upstream shard can be paired while another remains unpaired.
- Cluster bus traffic stays within each cluster and never crosses between clusters.

### Definitions

| Term | Definition |
|---|---|
| Upstream | The cluster that accepts client writes and sends updates from Upstream A and Upstream B to their paired shards. |
| Downstream | The cluster that applies those updates on Downstream A and Downstream B and serves client reads. |
| Shard pair | An upstream shard and the downstream shard that follows it share a letter in the diagram but retain distinct shard IDs. |
| Primary | The node that sends updates to its shard’s local replicas, even when it follows an upstream primary. |
| Replica | A node that follows the primary of its own shard within the same cluster. |
| CCR role | The node-local `cluster-ccr-role` setting is independent of whether the node is a primary or a replica. |
| `upstream` role | The default role allows normal local behavior, including client writes on primaries, without implying an active CCR connection. |
| `downstream` role | This role rejects client writes and operator-initiated slot moves while allowing replication updates. |
| CCR attachment | The configured relationship between paired shards persists even when their replication connection breaks. |
| CCR detach | Explicitly removing the attachment stops retries and preserves local data and the read-only `downstream` role. |
| CCR reconnect | After a disconnect, the downstream automatically reconnects using the retained attachment, verifies the paired shard’s current primary, and tries a partial sync before falling back to a full sync. |
| Local failover | A replica takes over as primary within its shard without changing the direction of CCR. |
| CCR failover | If the upstream is unavailable, operators promote the downstream cluster, risking the loss of recent writes. |
| CCR switchover | In a planned transfer, operators fence upstream writes, wait for all shard pairs to catch up, detach them, then enable downstream writes. |
| Source shard | The original slot owner in a migration within one cluster (Upstream A when slot 1 moves to Upstream B). |
| Target shard | The shard that takes ownership of the slot in the same cluster (Upstream B for slot 1). |

## Control plane responsibilities

The control plane coordinates CCR across shard pairs, while Valkey handles automatic reconnects and local failover.

- **Align shards.** Run [`CLUSTER SHARDCOMPARE`](#1-compare-shard-layouts-with-cluster-shardcompare) from the downstream against the upstream.
  Align shard counts and slot ownership, then repeat until `MATCH` identifies every pair, including shards with no slots.
- **Attach each pair.** Configure [replication credentials](#authentication-1), then set and verify [`cluster-ccr-role`](#2-configure-node-roles-with-cluster-ccr-role) as `downstream` on every downstream primary and replica.
  Run [`CLUSTER SHARDREPLICATE`](#4-attach-shard-pairs-with-cluster-shardreplicate) on each downstream primary using the IP and port from its pair’s `remote_primary_endpoint`.
- **Monitor replication.** An initial `OK` confirms only that the connection attempt started.
  Query [`CLUSTER INFO CCR`](#5-verify-replication-with-cluster-info-ccr) on both primaries of each pair to verify the attachment and compare applied and upstream offsets on compatible replication histories.
- **Reshard upstream.** Start each [slot migration](#ccr-with-asm) only on the upstream source primary.
  Valkey coordinates the downstream handoff.
- **Recover downstream shards.** Provide tooling to identify affected shards and check slot ownership and replication progress.
  If automatic recovery fails, coordinate a full synchronization from the affected shards’ upstream primaries as needed.
  Verify slot ownership and synchronization after recovery.
- **Coordinate role changes.** Explicitly [detach](#typical-detach-flow) each affected shard before enabling downstream writes.
  For a planned switchover, fence upstream writes and wait for every pair to catch up before detaching.
  Emergency CCR failover requires explicit promotion and can lose recent writes.

## Valkey responsibilities

### 1. Compare shard layouts with `CLUSTER SHARDCOMPARE`

#### Command behavior

`CLUSTER SHARDCOMPARE` is a read-only command that compares shard counts and slot assignments across two Valkey clusters.
The number of nodes per shard does not affect the comparison.

```text
CLUSTER SHARDCOMPARE <remote-host> <remote-port> [AUTH <remote-user> <remote-password>] [TIMEOUT <milliseconds>]
```

The **local cluster** (downstream) receives the command and is where any recommended slot migrations would take place.
The **remote cluster** (upstream) supplies the reference slot layout through the node at `<remote-host>` and `<remote-port>`.

For cross-cluster replication (CCR), operators typically run the command on the downstream cluster and use the upstream cluster as the reference.
The command can run on either cluster regardless of its replication role.

```mermaid
sequenceDiagram
    participant CP as Control plane
    participant D as Downstream node
    participant U as Upstream node

    CP->>D: CLUSTER SHARDCOMPARE with remote address
    Note over D,U: One deadline. Report timeouts by step.
    D->>U: Connect
    Note over CP,D: If connection fails, return connection error
    D->>U: Authenticate
    Note over CP,D: If rejected, return authentication error
    D->>U: CLUSTER SHARDS
    Note over CP,D: If the command fails, return CLUSTER SHARDS error
    U-->>D: Shard topology and slot ranges
    D->>D: Diff upstream slot ranges against local shard topology
    D-->>CP: Return comparison result
```

##### Timeouts and remote errors

- The local node makes one attempt per `CLUSTER SHARDCOMPARE` request.
  The command uses default timeout of 5,000 milliseconds (5 seconds).
  The control plane can override this default for one request with `TIMEOUT <milliseconds>`.

- A single timeout covers connection setup, optional authentication, and receipt of the complete `CLUSTER SHARDS` reply.
  The local node uses nonblocking I/O so it can execute other clients' commands while the control plane waits.

- If the connection fails or the timeout expires, the local node discards any partial reply and returns an error identifying the failed step.
  Control plane can retry the comparison with the same endpoint or another one.

- Both the local and remote maps must cover all 16,384 slots, even when individual shards own zero slots.
  If validation fails, `CLUSTER SHARDCOMPARE` returns a RESP error identifying the affected cluster and the reason.

##### Authentication

The optional `AUTH` arguments supply credentials for the remote cluster.

- Control plane authenticates to the local node as `<local-user>` with `<local-password>`.
  The local user needs permission to run `CLUSTER SHARDCOMPARE`.
  Control plane supplies `<remote-user>` and `<remote-password>` as arguments to `CLUSTER SHARDCOMPARE`.

  ```text
  AUTH <local-user> <local-password>
  CLUSTER SHARDCOMPARE <remote-host> 6379 [AUTH <remote-user> <remote-password>]
  ```

- The local node connects to remote node and authenticates with the remote credentials.
  The remote user needs permission to run `CLUSTER SHARDS`.

  ```text
  AUTH <remote-user> <remote-password>
  CLUSTER SHARDS
  ```

- If the control plane omits `AUTH`, the local node sends `CLUSTER SHARDS` using `<primaryuser>` and `<primaryauth>` that will be used for replication.
If those credentials are not configured it falls back to `default` user.

- If the remote node rejects authentication or `CLUSTER SHARDS`, the local node reports the error to the control plane.

#### Comparison results

| Status | When to return it |
| --- | --- |
| `MATCH` | The shard counts and the assignment of slots to shards match. |
| `SHARD_COUNT_MISMATCH` | The two clusters have different numbers of shards. |
| `SLOT_MISMATCH` | The shard counts match, but the assignment of slots to shards differs. |

Each pair includes a `remote_primary_endpoint` map, even for zero-slot shards.

In the `MATCH` and `SLOT_MISMATCH` examples, the local cluster is downstream and the remote cluster is upstream.
Local A pairs with Remote A, and Local B pairs with Remote B.

##### Match

Return the shard counts, the matched shard pairs, and an empty migration list.
The control plane can confirm the match across multiple upstream nodes before enabling CCR.

```text
1# "status" => "MATCH"
2# "shard_counts" =>
   1# "local" => (integer) 2
   2# "remote" => (integer) 2
3# "shard_pairs" =>
   1) 1# "local_shard_id" => "local-A000000000000000000000000000000000"
      2# "remote_shard_id" => "remote-A00000000000000000000000000000000"
      3# "remote_primary_endpoint" =>
         1# "ip" => "<remote-A-primary-ip>"
         2# "port" => (integer) 6379
   2) 1# "local_shard_id" => "local-B000000000000000000000000000000000"
      2# "remote_shard_id" => "remote-B00000000000000000000000000000000"
      3# "remote_primary_endpoint" =>
         1# "ip" => "<remote-B-primary-ip>"
         2# "port" => (integer) 6379
4# "mismatched_slot_count" => (integer) 0
5# "recommended_slot_migrations" => (empty array)
```

##### Shard count mismatch

Return both shard counts and skip shard pairing.
Control plane will need to update either upstream or downstream cluster to have the same number of shards.  

```text
1# "status" => "SHARD_COUNT_MISMATCH"
2# "shard_counts" =>
   1# "local" => (integer) 2
   2# "remote" => (integer) 3
```

##### Slot mismatch

Return the shard counts, the shard pairs, and the slot ranges that would migrate within the local cluster to match the remote layout.
The reply can recommend multiple noncontiguous ranges between the same two shards.
Each shard appears in exactly one pair.

- Sort `shard_pairs` lexicographically by `local_shard_id`.
- Sort `recommended_slot_migrations` by source shard ID, then target shard ID, then numeric start slot.
- Running this command multiple times against different local and remote nodes will produce the same output.  

```text
1# "status" => "SLOT_MISMATCH"
2# "shard_counts" =>
   1# "local" => (integer) 2
   2# "remote" => (integer) 2
3# "shard_pairs" =>
   1) 1# "local_shard_id" => "local-A000000000000000000000000000000000"
      2# "remote_shard_id" => "remote-A00000000000000000000000000000000"
      3# "remote_primary_endpoint" =>
         1# "ip" => "<remote-A-primary-ip>"
         2# "port" => (integer) 6379
   2) 1# "local_shard_id" => "local-B000000000000000000000000000000000"
      2# "remote_shard_id" => "remote-B00000000000000000000000000000000"
      3# "remote_primary_endpoint" =>
         1# "ip" => "<remote-B-primary-ip>"
         2# "port" => (integer) 6379
4# "mismatched_slot_count" => (integer) 12
5# "recommended_slot_migrations" =>
   1) 1# "start_slot" => (integer) 8192
      2# "end_slot" => (integer) 8199
      3# "source_local_shard_id" => "local-A000000000000000000000000000000000"
      4# "target_local_shard_id" => "local-B000000000000000000000000000000000"
   2) 1# "start_slot" => (integer) 9000
      2# "end_slot" => (integer) 9003
      3# "source_local_shard_id" => "local-A000000000000000000000000000000000"
      4# "target_local_shard_id" => "local-B000000000000000000000000000000000"
```

##### Zero-slot shards

- During cluster scale-out, the control plane can add new shards in both upstream and downstream clusters before migrating any slots.
  The control plane establishes replication for the new shards while they still own zero slots.
- `CLUSTER SHARDCOMPARE` counts zero-slot shards and suggests one-to-one pairs when the total shard counts match.
  `CLUSTER SHARDREPLICATE` enforces one-to-one pairing at attachment time.
- When control plane starts migrating slots to new shards in the upstream cluster data is replicated downstream.

### 2. Configure node roles with `cluster-ccr-role`

- `cluster-ccr-role` is a new node-local `MODIFIABLE_CONFIG`.
  On cluster-enabled nodes, the control plane can change it at runtime without restarting Valkey.
- `CONFIG SET cluster-ccr-role` is idempotent.
- When cluster mode is disabled, the setting has no effect on standalone behavior.
- Before running `CLUSTER SHARDREPLICATE` to attach shards, the control plane must run `CONFIG SET cluster-ccr-role downstream` and verify the role with `CONFIG GET cluster-ccr-role` on every downstream primary and replica.
- Nodes do not propagate the role through gossip.
- During controlled switchover this setting is used to fence writes.  

| Value | Behavior |
|---|---|
| `upstream` (default) | Preserves normal client writes on primaries and slot management without implying active CCR. |
| `downstream` | Rejects client writes and operator-initiated slot changes while allowing replication updates. |

#### Downstream behavior

##### Client commands

- Downstream nodes allow client reads such as `GET` and admin commands such as `INFO`.
- They reject client writes such as `SET` or `DEL`.  
- Nodes will not return expired keys to clients but wait for replication message to delete the key.   
- They continue to apply writes received through upstream or in-cluster replication.

##### Cluster commands

**Allowed**

- `CLUSTER MEET`
- `CLUSTER REPLICATE`
- `CLUSTER FAILOVER`
- `CLUSTER FORGET` (for replica removal)
- `CLUSTER GETSLOTMIGRATIONS`
- `CLUSTER INFO` and other read-only diagnostics

**Restricted**

- `CLUSTER ADDSLOTS` and `CLUSTER ADDSLOTSRANGE`
- `CLUSTER DELSLOTS` and `CLUSTER DELSLOTSRANGE`
- `CLUSTER FLUSHSLOTS`
- `CLUSTER SETSLOT` (including `STABLE`)
- `CLUSTER MIGRATESLOTS`
- `CLUSTER CANCELSLOTMIGRATIONS`
- `CLUSTER RESET` (`SOFT` and `HARD`)
- `CLUSTER SYNCSLOTS ESTABLISH` (only when starting a live slot migration)

#### Role transitions

##### Upstream to downstream

- Allow the change even if the node has CCR attachments to downstream shards.
  This supports switchover to fence upstream nodes to stop writes.

- During a slot migration, `CONFIG SET cluster-ccr-role downstream` returns an error identifying the active slot migration.
  The node remains `upstream`.
  
- This also applies if any slot is in the legacy `IMPORTING` or `MIGRATING` state.
  The control plane must finish or cancel the migration before retrying.

- Let executing client writes finish before the change takes effect.
  Once the change succeeds, reject client writes that have not started executing, including queued or blocked writes.

##### Downstream to upstream

- Reject the change while the node has a configured CCR upstream shard.

- The control plane must explicitly break CCR relationship with `CLUSTER SHARDREPLICATE NO ONE` for the shard before setting `cluster-ccr-role upstream`.
  That will be done as part of promoting downstream cluster during disaster recovery scenarios.

### 3. Discover shard members with `CLUSTER MYSHARD`

`CLUSTER MYSHARD` returns the queried node’s shard ID, slot ranges, and member nodes in the same format as a single entry in `CLUSTER SHARDS`.
The downstream primary uses it to refresh its view of the paired upstream shard and find the new primary after a failover.

### 4. Attach shard pairs with `CLUSTER SHARDREPLICATE`

#### Command behavior

`CLUSTER SHARDREPLICATE` starts cross-cluster replication for one shard.
The control plane sends the command to the downstream shard primary using `remote_primary_endpoint` from `CLUSTER SHARDCOMPARE`.

```text
CLUSTER SHARDREPLICATE <upstream-ip> <upstream-port>
CLUSTER SHARDREPLICATE NO ONE
```

For a new attachment, `CLUSTER SHARDREPLICATE` [validates both shards](#validation-before-attach) before changing the replication configuration.
Once validation succeeds, the downstream primary configures the attachment, starts the first connection attempt, and returns `OK` to the control plane.
The command does not wait for the replication handshake or synchronization to complete.
During normal upstream or downstream failover, Valkey resumes replication using the existing attachment without running `CLUSTER SHARDREPLICATE` again.
Within a downstream cluster, only one downstream shard can attach to a given upstream shard.
This rule also applies to concurrent requests and shards that own zero slots.

##### Idempotency

Both forms of `CLUSTER SHARDREPLICATE` are idempotent, so the control plane can retry after a lost reply.

- If the **configured endpoint** is still the verified primary of the same upstream shard, the downstream primary returns `OK` without restarting synchronization or resetting the upstream replication data.
- If the **endpoint is unreachable**, the downstream primary returns a retryable error and preserves the existing attachment and upstream replication data.
- Repeating `CLUSTER SHARDREPLICATE NO ONE` on an **already detached shard** returns `OK` and preserves the data stored locally.

##### Validation before attach

`CLUSTER SHARDREPLICATE` performs its own checks in the following order.

###### Downstream validation

1. The receiving node verifies locally that it is a shard primary with `cluster-ccr-role downstream`.
2. It runs `CLUSTER INFO CCR` on every replica in its shard and requires each to report `role:downstream`.

###### Upstream validation

The control plane supplies only the IP address and port for the matching upstream shard primary node.
As part of executing `CLUSTER SHARDREPLICATE` the downstream primary connects to that address and runs the following checks:

1. It runs `CLUSTER INFO CCR` on the supplied endpoint and requires `role:upstream` and corresponding `local_shard_id`.
2. It runs `ROLE` on the same connection and requires it to be `master`, confirming that the connected node is a primary.
3. It runs `CLUSTER SHARDCOMPARE` again because slot ownership may have changed since the control plane's comparison.
   `CLUSTER SHARDCOMPARE` sends `CLUSTER SHARDS` once over the same upstream connection to fetch the current shard IDs and slot ranges.
   It compares that map with the downstream topology and returns a status and, when shard counts match, `shard_pairs`.
4. `CLUSTER SHARDREPLICATE` requires `MATCH` and looks up the receiving shard in `shard_pairs`.
   The paired `remote_shard_id` must equal the endpoint's `local_shard_id` from `CLUSTER INFO CCR`, even when both shards own zero slots.

##### Attach flow

In this example, `valkey-cli` connects to the downstream shard primary at `192.0.2.10:6379` and passes `[2001:db8::20]:6379` as the upstream endpoint.

```sh
valkey-cli -h 192.0.2.10 -p 6379 CLUSTER SHARDREPLICATE 2001:db8::20 6379
```

At the first failed check, the downstream primary returns the error to the control plane and skips all remaining steps.

```mermaid
---
config:
  theme: base
  themeVariables:
    actorBkg: "#ECECFF"
    actorBorder: "#9370DB"
    actorTextColor: "#000000"
    actorLineColor: "#9370DB"
    noteBkgColor: "#FFF2A8"
    noteBorderColor: "#B58B00"
    noteTextColor: "#332600"
  sequence:
    mirrorActors: false
---
sequenceDiagram
    participant CP as Control plane
    participant D as Downstream primary
    participant R as Downstream replicas
    participant U as Upstream primary

    CP->>D: CLUSTER SHARDREPLICATE
    D->>D: Check local primary status and CCR role
    Note over CP,D: Return error unless this is a downstream primary
    D->>R: CLUSTER INFO CCR on each replica
    R-->>D: role:downstream
    Note over CP,D: Return error if any replica's role is wrong or unknown

    D->>U: Connect and AUTH if configured
    Note over CP,D: Return error on connection or authentication failure
    D->>U: CLUSTER INFO CCR
    U-->>D: role:upstream and local_shard_id
    Note over CP,D: Return error on invalid CCR role or shard ID
    D->>U: ROLE on the same connection
    U-->>D: master
    Note over CP,D: Return error unless ROLE confirms a primary

    D->>D: Start CLUSTER SHARDCOMPARE
    D->>U: CLUSTER SHARDS as part of the comparison
    U-->>D: Shards, nodes and slot ranges
    Note over CP,D: Return error if the shard map is unavailable or invalid
    D->>D: Compare shard counts and slot assignments
    Note over CP,D: Return error unless the result is MATCH
    D->>D: Match local_shard_id to the paired upstream shard and check uniqueness
    Note over CP,D: Return error on wrong shard or conflicting attachment

    D->>D: Configure the upstream attachment
    D->>U: Start the first replication connection attempt
    D-->>CP: OK
    D->>U: Replication handshake (asynchronous)
    U-->>D: Accept full sync
    U->>D: Transfer snapshot, then stream updates
```

###### Timeouts and remote errors

Validation uses non-blocking I/O, so only the control plane's connection waits for remote replies while Valkey continues serving other clients.
The downstream primary has `repl-timeout` seconds (60 by default) from receipt of the command to complete validation and initiate the replication connection.
If validation fails or the deadline expires, the command reports the failed step and preserves the existing replication configuration.

The connection attempt starts a fresh `repl-timeout` timer for connection setup and the handshake.
During initial sync and streaming, `repl-timeout` limits how long the link can go without progress.

###### Authentication

`CLUSTER SHARDREPLICATE` uses the downstream primary's configured `primaryuser` and `primaryauth` to authenticate to the upstream primary for pre-attach validation.
The downstream primary uses the same account for the replication handshake, and the established replication connection uses that account to stream updates.
Provision the same dedicated `primaryuser` user with the same ACL on every node in the upstream and downstream clusters as they may switch roles during disaster recovery.
The `CLUSTER` subcommands in this ACL are read-only and do not grant permission to change cluster.

```text
# valkey.conf
primaryuser ccr-repl-user
primaryauth secret-password
aclfile users.acl

#users.acl
user ccr-repl-user on >secret-password nocommands resetkeys resetchannels +ping +replconf +psync +sync +role +cluster|shards +cluster|info +cluster|myshard +cluster|shardcompare
```

| Account and usage | Required command permissions |
| --- | --- |
| Upstream endpoint, role and shard checks | `CLUSTER INFO CCR` to read the CCR role and shard ID, and `ROLE` to confirm the connected node is a primary. |
| Upstream primary, as part of `SHARDCOMPARE` check | `CLUSTER SHARDS` to fetch the topology for the local comparison and shard pairing. |
| Upstream primary, shard discovery | `CLUSTER MYSHARD` new command to fetch the topology of the upstream primary's shard once that command is available. |
| Upstream primary, during replication | `PING`, `REPLCONF`, `SYNC` and `PSYNC` for the handshake, replication stream and reconnecting. |
| Other members of the receiving downstream shard | `CLUSTER INFO CCR` to verify each member's node-local CCR role using the configured credentials. |
| Downstream cluster, standalone topology comparison | `CLUSTER SHARDCOMPARE` new command to let the same account invoke a standalone comparison. |
| Control plane’s account on the downstream cluster | `CLUSTER SHARDREPLICATE` to attach or detach a shard, and `CLUSTER SHARDCOMPARE` to run a standalone comparison. |

##### Typical detach flow

The control plane sends `CLUSTER SHARDREPLICATE NO ONE` to the primary of each downstream shard it wants to detach.
The primary stops cross-cluster replication, topology refresh, and reconnect attempts, clears the attachment, and returns `OK` without contacting or authenticating to the upstream.
The shard retains its dataset, last valid upstream replication data, and read-only role.
Local replication continues.

#### Replication

- Cross-cluster replication reuses Valkey's existing replication handshake, snapshot transfer, and command stream.
  The downstream node remains the **read-only primary** of its shard and acts as a replica on the upstream connection.

- Once the command starts the first connection attempt, Valkey's replication state machine handles connection setup, the handshake, and retries.
  If the connection or handshake fails after `OK`, the attachment remains configured and `replicationCron` retries the connection.

- When the connection opens, the downstream primary begins the standard replication handshake.
  It sends `PING`, authenticates if configured, and exchanges replication settings and capabilities using `REPLCONF`.
  It then sends `PSYNC` to request full or partial synchronization.

- On the first attachment to an upstream shard, the downstream primary always requests a full synchronization with `PSYNC ? -1`.
  The upstream primary replies with `+FULLRESYNC <replid> <offset>` and sends the snapshot.

- **Installing the snapshot replaces the entire downstream shard dataset**, removing any keys that exist only downstream.
  After the downstream primary installs the snapshot, its local replicas must resynchronize with it.
  The command returns `OK` when the first connection attempt starts, before the snapshot is installed.

- The downstream primary receives the snapshot and subsequent updates over a single connection.
  After installing the snapshot, it sets its local replication offset to the upstream snapshot offset.
  Cross-cluster replication honors the downstream primary's `repl-diskless-load` setting.

**Replication IDs and offsets.**

- The upstream and downstream shards maintain separate local replication IDs so either shard can promote a local replica independently.
  The upstream primary shares its standard replication history with local replicas and downstream primaries without creating a separate history per link.

On the upstream primary, `CLUSTER INFO CCR` reports these fields.

| Field | Valkey internal field | Meaning |
| --- | --- | --- |
| `upstream_replid` | `server.replid` | ID of the current replication history. |
| `upstream_replid2` | `server.replid2` | Previous replication ID retained on promotion, if available. |
| `upstream_repl_offset` | `server.primary_repl_offset` | Current byte offset, which advances as the upstream primary emits replication data. |
| `upstream_second_repl_offset` | `server.second_replid_offset` | Fixed maximum `PSYNC` request offset for the previous ID, one byte beyond the last shared offset, subject to backlog availability. |

- Each downstream node saves the paired upstream shard ID and upstream replication ID alongside its dataset and uses its own last applied byte offset.

- If partial synchronization changes the upstream ID, the downstream primary disconnects its local replicas before forwarding new bytes.
  Valkey already uses this disconnect-and-reconnect pattern in chained replication, and the proposed CCR handshake adds separate metadata.
  When local replicas reconnect, the downstream primary tells them the new upstream replication ID and the offset where it takes effect.

- On promotion, the replica changes its local replication ID but retains its upstream replication data.
  If that data is valid, the promoted replica requests [partial synchronization](#resuming-the-replication-stream).

- The upstream primary checks the replication ID against its current and previous IDs and also checks that its backlog covers the gap.
  An incompatible history or a gap beyond the backlog requires a full synchronization.

##### Resuming the replication stream

- After a reconnect, promotion, or restart, the downstream primary verifies the upstream primary for its active attachment.
  It uses its saved [upstream replication data](#replication) only if it matches the paired shard and the local dataset.

- **Partial synchronization.** With valid data, the downstream primary sends `PSYNC` with the saved upstream replication ID and the last applied upstream offset plus one.
  On `+CONTINUE <replid>`, it adopts the returned ID, which may have changed after failover, and keeps its last applied offset because the reply contains none.
  The upstream primary replays missing updates and resumes live streaming.

- **Full synchronization.** Without valid replication data, the downstream primary sends `PSYNC ? -1`.
  For this request or when partial synchronization is unavailable, the upstream primary replies with `+FULLRESYNC <replid> <offset>` and sends a snapshot.
  Only after successfully replacing its dataset with the snapshot does the downstream primary save the returned ID and offset and resume streaming to its replicas.
  If loading fails, it retries full synchronization.

#### Connection management

##### Periodic refresh of upstream shard topology

- At attach time, the downstream primary caches the paired upstream shard's members from the `CLUSTER SHARDS` reply used by `CLUSTER SHARDCOMPARE`.
  It keeps the authenticated validation connection open as a control connection, separate from the replication stream.
  Only the downstream primary periodically sends `CLUSTER MYSHARD` to the upstream primary over this connection.

- The downstream primary uses the existing `replicationCron` to schedule one asynchronous refresh per second.
  Non-blocking event handlers manage connection setup, authentication, and the request and reply.

- If the control connection times out, the downstream primary keeps the last verified topology and continues replicating data.
  It relies on the next refresh scheduled by `replicationCron` to reestablish the control connection.

- The downstream primary accepts a refresh only if it describes the paired upstream shard and identifies exactly one primary.
  It stores the versioned CCR peer list in `ccr_peers`, with one record per upstream shard member.
  Each record contains the shard ID, node ID, role, IP address, and port.

- When the topology changes, the downstream primary increments the peer list version and shares the updated list with its local replicas through the [CCR shard peers extension](#6-ccr-topology-gossip).
  Each downstream shard member saves the updated topology in [`nodes.conf`](#7-ccr-persistence-in-nodesconf) for recovery after restart.

- [`CLUSTER INFO CCR`](#5-verify-replication-with-cluster-info-ccr) reports the locally cached `upstream_shard_id`, `upstream_node_count`, and `upstream_nodeN` entries.
  Only the downstream primary reports `upstream_topology_age_seconds`, the number of whole seconds since it last verified the upstream topology.
  It reports `-1` until its first successful verification after attachment, restart, or promotion.
  Downstream replicas report their cached topology but omit `upstream_topology_age_seconds` because they do not query the upstream shard directly.

##### Temporary disconnect

Cross-cluster replication reuses Valkey's existing disconnect and reconnect code.
When the replication link drops, the downstream primary preserves its dataset, attachment, and upstream replication data.
Its local replicas stay connected.
A brief network interruption can drop the link, so the downstream primary immediately tries to reconnect to the same upstream primary without waiting for the next `replicationCron` tick.

Before requesting `PSYNC`, the downstream primary verifies that the endpoint is still the primary of the paired upstream shard and has the upstream CCR role.
If verification succeeds, it requests [partial synchronization](#resuming-the-replication-stream) from the first byte after the last applied upstream offset.
If the former primary is now a replica, the downstream primary starts [upstream failover discovery](#upstream-failover).

##### Prolonged disconnect

If the immediate reconnect fails, the upstream primary may have crashed or the upstream shard may have failed over.
The downstream primary looks for the paired shard's current primary while `replicationCron` keeps retrying the original primary.
The downstream primary initially sends `CLUSTER MYSHARD` to one cached upstream replica per second, rotating through all cached replicas of the paired shard.
After each full pass without verifying a primary, it increases the interval between probes by one second, up to a maximum of five seconds.
The upstream cluster handles [replica promotion](#upstream-failover).

Until it can verify a primary, the downstream primary preserves its dataset and upstream replication data, remains read-only, and keeps retrying.
Once it verifies that the original or a newly promoted node is the paired shard's primary, it connects to that node and attempts [partial resynchronization](#resuming-the-replication-stream) using its saved upstream replication data.

```mermaid
---
config:
  theme: base
  themeVariables:
    actorBkg: "#ECECFF"
    actorBorder: "#9370DB"
    actorTextColor: "#000000"
    actorLineColor: "#9370DB"
    noteBkgColor: "#FFF2A8"
    noteBorderColor: "#B58B00"
    noteTextColor: "#332600"
  sequence:
    mirrorActors: false
---
sequenceDiagram
    participant D as Downstream primary
    participant U as Original upstream primary
    participant R as Upstream replicas

    D->>U: Immediate reconnect
    Note over D,U: Reconnect failed

    par Retry original primary
        D->>U: Retry connection via replicationCron
    and Discover the paired shard's current primary
        D->>R: Send CLUSTER MYSHARD to the next cached replica
        Note over D,R: Start at 1 second between probes<br/>Add 1 second per full pass without a verified primary, up to 5 seconds
        R-->>D: Primary candidate for the paired shard, if known
    end

    alt Downstream verifies the original primary for the paired shard
        D->>U: PSYNC with saved ID and next offset
    else Upstream cluster promotes a replica and downstream verifies it as the paired shard's primary
        D->>R: PSYNC to the promoted primary with saved ID and next offset
    else No primary verified
        Note over D,U: Stay read-only, retain dataset and upstream replication data, and retry
    end
```

##### Upstream failover

The upstream cluster elects and promotes one of its replicas.
As part of Valkey's standard promotion process, the new upstream primary generates a new replication ID and retains the previous ID as its secondary ID, with a fixed `PSYNC` cutoff one byte beyond the last shared offset.
The downstream primary never promotes an upstream node and remains read-only throughout failover.

If the former primary is unreachable or has become a replica, the downstream primary follows the [discovery procedure](#prolonged-disconnect).
After verifying the candidate, the downstream primary switches to the new upstream endpoint and refreshes its cached topology.
It sends `PSYNC` with the saved upstream replication ID and the next byte offset to attempt [partial synchronization](#resuming-the-replication-stream).
The control plane does not need to reissue `CLUSTER SHARDREPLICATE` for an upstream failover.

##### Downstream failover

During normal Valkey Cluster failover, a downstream replica becomes the shard's read-only primary.
The shard keeps its ID and CCR pairing.
On demotion, the former primary stops all upstream activity and follows the new downstream primary through ordinary local replication once it can reconnect.

For an active attachment, the new primary takes over upstream replication using the paired shard's topology learned through CCR gossip within the downstream shard.
The promoted node uses its in-memory topology cache, restored from `nodes.conf` if it restarted.
It contacts the cached upstream primary directly and verifies the paired shard ID, upstream CCR role, and primary status.
If the cached endpoint is unreachable or stale, the new downstream primary follows the [discovery procedure](#prolonged-disconnect).
It resumes periodic topology refresh without requiring the control plane to reissue `CLUSTER SHARDREPLICATE`.

### 5. Verify replication with `CLUSTER INFO CCR`

`CLUSTER INFO CCR` is the monitoring and troubleshooting command for cross-cluster replication (CCR).
It is similar to how `INFO REPLICATION` is used for regular primary-replica replication.
It shows the queried node's view of its local shard.
The command reads local state and makes no remote requests or changes replication state.

Because shards attach independently, query both primaries of each intended pair with `CLUSTER INFO CCR`.

- **Verify the pair.** Check the CCR roles and match the downstream’s `upstream_shard_id` to the upstream’s `local_shard_id`.
  While connected, the upstream should list the downstream’s `local_shard_id` in a `downstreamN` entry.
- **Check progress.** During full sync, check snapshot transfer progress.
  During streaming, compare `downstream_applied_repl_offset` with `upstream_repl_offset` on compatible replication histories.
  `lag` measures seconds since the last acknowledgment.
- **Check local replicas.** Use `INFO REPLICATION` on the downstream primary to see whether its replicas are keeping up.

#### Command and reply format

- `CLUSTER INFO CCR` returns the `# CCR` section from any cluster-enabled node.
- Bare `CLUSTER INFO` always appends that section after the existing cluster fields, including when the queried shard has no CCR attachments.
- The reply follows the INFO text format with CRLF-delimited `key:value` lines and numbered entries with comma-delimited attributes.
- Check both `CLUSTER INFO CCR` and `INFO REPLICATION` when diagnosing lag or connection failures.

- `INFO REPLICATION` reports only replication links within the local cluster.
  A local replica can lag even when its primary is caught up with the upstream shard.
- `CLUSTER INFO CCR` reports only cross-cluster replication links.
  Local replicas can be caught up with their primary even when the CCR link is down.

##### Fields shared with INFO REPLICATION

These fields use the same names and meanings as `INFO REPLICATION`, applied to the CCR stream:

- Upstream backlog: `repl_backlog_active`, `repl_backlog_size`, `repl_backlog_first_byte_offset`, and `repl_backlog_histlen`.
- Downstream full sync: `last_successful_sync_duration_ms`.
- Numbered downstream entries: `ip`, `port`, `state`, `offset`, and `lag`.

##### Fields common to upstream and downstream views

| Field | Meaning |
| --- | --- |
| `role` | The queried node's configured `cluster-ccr-role`, either `upstream` (default) or `downstream`. |
| `local_shard_id` | The local shard identity, which stays stable through a local primary election. |
| `connected_downstreams` | Number of downstream shards with a live CCR receiver connection to the queried node. |

A local replica or a downstream primary with only an incoming stream reports zero.
The configured `role` does not tell you whether a shard is attached or connected.
During switchover, a node can report `role:downstream` while still serving existing downstream connections.

#### Fields in the upstream view

- `connected_downstreams` includes connections still performing a full sync.
  Check `state` to see whether streaming has started.
- Match entries across replies by `shard_id`.
  The entry number can change after a reconnect, and the primary’s `node_id` can change after failover.

```text
# CCR
role:upstream
local_shard_id:upstream-shard-A000000000000000000000000
upstream_replid:repl-id-10000000000000000000000000000000
upstream_replid2:repl-id-20000000000000000000000000000000
upstream_repl_offset:9200
upstream_second_repl_offset:8801
repl_backlog_active:1
repl_backlog_size:1048576
repl_backlog_first_byte_offset:8001
repl_backlog_histlen:1200
connected_downstreams:2
downstream0:shard_id=downstream-0-shard-A000000000000000000000,node_id=downstream-0-primary00000000000000000000,ip=<downstream-0-primary-ip>,port=6379,state=online,offset=9100,lag=1
downstream1:shard_id=downstream-1-shard-A000000000000000000000,node_id=downstream-1-primary00000000000000000000,ip=<downstream-1-primary-ip>,port=6379,state=online,offset=8750,lag=2
```

| Fields | Meaning and availability |
| --- | --- |
| `upstream_replid` | Replication ID of the upstream source's current history. |
| `upstream_replid2` | Replication ID of the previous history, used to check whether a downstream can resume after failover. |
| `upstream_repl_offset` | Current byte offset of the upstream source stream. |
| `upstream_second_repl_offset` | Highest offset a partial resynchronization request can use with the previous replication ID. |
| `repl_backlog_active`, `repl_backlog_size`, `repl_backlog_first_byte_offset`, `repl_backlog_histlen` | [Shared replication fields](#fields-shared-with-info-replication) reported once for the upstream source stream. |
| `downstreamN` | One entry per live outgoing CCR connection, with the downstream shard ID and its connected primary's node ID alongside the [shared replication fields](#fields-shared-with-info-replication). |

The upstream view also includes the [common fields](#fields-common-to-upstream-and-downstream-views).

##### Upstream with no connected downstreams

`connected_downstreams:0` means no downstream is currently connected, even if an attachment still exists.
If the backlog is inactive, `repl_backlog_size` still shows its configured capacity.

```text
# CCR
role:upstream
local_shard_id:upstream-shard-A000000000000000000000000
upstream_replid:repl-id-10000000000000000000000000000000
upstream_replid2:0000000000000000000000000000000000000000
upstream_repl_offset:0
upstream_second_repl_offset:-1
repl_backlog_active:0
repl_backlog_size:1048576
repl_backlog_first_byte_offset:0
repl_backlog_histlen:0
connected_downstreams:0
```

#### Fields in the downstream view

- **Topology.** Every member of an attached downstream shard reports the upstream shard ID and cached nodes, even when the link is down.
  Match nodes across replies by ID, since entry numbers can change.
- **Primary only.** The downstream primary also reports the live link status, streaming source, topology age, read offset, and transfer progress.
  Topology age starts at `-1` after attachment, restart, or promotion and resets to zero only on successful refreshes.
- **Offsets.** The primary reports current read and applied offsets, then cached offsets if available, otherwise `1` for both.
  It includes `upstream_replid` only when it matches the reported offsets.
- **Synchronization.** Full sync uses the `INFO REPLICATION` transfer fields with `upstream_sync_` in place of `master_sync_`.
  During streaming, compare the applied and upstream offsets only when their replication histories are compatible.

```text
# CCR
role:downstream
local_shard_id:downstream-0-shard-A000000000000000000000
upstream_shard_id:upstream-shard-A000000000000000000000000
upstream_link_status:up
upstream_source_node_id:node-A0000000000000000000000000000000000
upstream_replid:repl-id-10000000000000000000000000000000
downstream_read_repl_offset:9180
downstream_applied_repl_offset:9100
last_successful_sync_duration_ms:1240
upstream_sync_in_progress:0
upstream_topology_age_seconds:0
upstream_node_count:2
upstream_node0:node_id=node-A0000000000000000000000000000000000,role=primary,ip=<upstream-primary-ip>,port=6379
upstream_node1:node_id=node-B0000000000000000000000000000000000,role=replica,ip=<upstream-replica-ip>,port=6379
connected_downstreams:0
```

| Fields | Meaning and availability |
| --- | --- |
| `upstream_shard_id` | The one configured upstream shard, visible while attached even if the stream is down. |
| `upstream_node_count` | Number of known upstream members, including zero when the cache is empty. |
| `upstream_nodeN` | Cached member's node ID, last known role, address and port. |
| `upstream_topology_age_seconds` | Whole seconds since the downstream primary last verified the upstream topology, or `-1` if it has not yet verified it. |
| `upstream_link_status` | `up` when the CCR receiver is connected and streaming, or `down` otherwise. |
| `upstream_source_node_id` | ID of the connected upstream source while the link is up. |
| `upstream_link_down_since_seconds` | Seconds since the link went down, or `-1` if unknown. |
| `upstream_replid` | Upstream replication history associated with the reported offsets, when available. |
| `downstream_read_repl_offset` | Position through which the receiver has read bytes from the upstream stream. |
| `downstream_applied_repl_offset` | Position through which upstream operations have been applied to the dataset. |
| `upstream_sync_in_progress` | `1` during full-sync transfer, or `0` otherwise. |

##### Downstream after detach

After [detach](#typical-detach-flow), `CLUSTER INFO CCR` reports only the [common fields](#fields-common-to-upstream-and-downstream-views), with `role:downstream` and no upstream attachment or link fields.

| Field | Example value |
| --- | --- |
| `role` | `downstream` |
| `local_shard_id` | `downstream-0-shard-A000000000000000000000` |
| `connected_downstreams` | `0` |

#### Temporary disconnect and reconnect

A temporary disconnect preserves the downstream's attachment to the same upstream shard.
Each primary reports its own local view, so their replies can briefly differ while they detect the disconnect or reconnect.

##### While the link is down

| Queried primary | What the reply shows |
| --- | --- |
| Upstream | Removes the numbered row for the disconnected shard and reduces `connected_downstreams`. |
| Downstream | Keeps the saved `upstream_shard_id` and cached members, reports `upstream_link_status:down`, and omits the live source node ID. |

The upstream reply lists live connections only.
The control plane can compare those rows with its intended downstream shard pairs to identify missing connections.

The downstream reports how long the link has been down and uses its cached stream offsets when available.
In this example the link has been down for three seconds and the last successful topology refresh was twelve seconds ago.

```text
# CCR
role:downstream
local_shard_id:downstream-0-shard-A000000000000000000000
upstream_shard_id:upstream-shard-A000000000000000000000000
upstream_link_status:down
upstream_link_down_since_seconds:3
upstream_replid:repl-id-10000000000000000000000000000000
downstream_read_repl_offset:9180
downstream_applied_repl_offset:9100
last_successful_sync_duration_ms:1240
upstream_sync_in_progress:0
upstream_topology_age_seconds:12
upstream_node_count:2
upstream_node0:node_id=node-A0000000000000000000000000000000000,role=primary,ip=<upstream-primary-ip>,port=6379
upstream_node1:node_id=node-B0000000000000000000000000000000000,role=replica,ip=<upstream-replica-ip>,port=6379
connected_downstreams:0
```

##### After streaming resumes

| Queried primary | What the reply shows |
| --- | --- |
| Upstream | Counts the connected downstream shard again and restores its numbered row with the connected downstream primary, connection state, and acknowledgment metrics. |
| Downstream | Reports `upstream_link_status:up`, the connected source node ID, and the current read and applied offsets. |

The upstream shard ID stays the same across the reconnect.
The source node ID can change if the upstream shard elected a new primary.
The upstream can assign the receiver a different numbered position, so match the row by shard ID.
The downstream drops `upstream_link_down_since_seconds` when streaming resumes.
Reconnecting the stream alone does not reset `upstream_topology_age_seconds`.

If the downstream needs a full sync after reconnecting, it reports sync progress during snapshot transfer.
The resumed streaming view appears once the stream is active.

The same downstream after a partial resynchronization, with selected fields shown:

```text
upstream_shard_id:upstream-shard-A000000000000000000000000
upstream_link_status:up
upstream_source_node_id:node-A0000000000000000000000000000000000
upstream_replid:repl-id-10000000000000000000000000000000
downstream_read_repl_offset:9300
downstream_applied_repl_offset:9280
upstream_sync_in_progress:0
```

### 6. CCR topology gossip

#### Cluster bus gossip and extensions

Valkey nodes exchange PING and PONG messages over the cluster bus to check whether peers are reachable and share what they know about other nodes.
Each message has a fixed header that describes the sender, followed by a sample of gossip entries with other nodes' addresses and status.

A sender can append optional extensions after the gossip entries when the receiver supports them.
Each extension has a type, a length, and a payload.
See the extension type definitions in `src/cluster_legacy.h`.

When a peer learns a change to a saved field such as availability zone or replica priority, it updates the sender's node record and schedules a save of its own `nodes.conf`.
The config writer appends applicable auxiliary fields as comma-separated `key=value` pairs after the hostname position in that node's address field.
For example, the address field can contain `2001:db8:2::3:6379@16379,cache-b.example,replica-priority=20,availability-zone=zone-1`.
On startup, Valkey parses the fields back into its node records using the auxiliary field registry in `src/cluster_legacy.c`.

PING and PONG use the same binary layout.
The destination is determined by the connection.
See the `clusterMsg` struct in `src/cluster_legacy.h` for the full header.
Valkey can also send a PONG without a preceding PING to advertise a change promptly.

#### Proposed CCR shard peers extension

Cross-cluster replication (CCR) relationships are established at the shard level.
A CCR peer list is versioned metadata containing the shard’s advertised CCR role and one record per known remote peer.
It contains no keys or values.
The advertised role describes the shard’s pairing state and can be `detached` without changing any node’s configured `cluster-ccr-role`.
Cluster bus gossip lets the primary and replicas of each shard converge on the same peer list.

Add a `CLUSTERMSG_EXT_TYPE_CCR_SHARD_PEERS` ping extension alongside extensions such as `CLUSTERMSG_EXT_TYPE_REPLICA_PRIORITY`.
Like replica priority, it advertises metadata that the sender holds.
The receiver uses the existing shard ID extension in the same message to identify the shard that owns the peer list.

**CCR gossip stays inside the owning shard.**
The upstream cluster and each downstream cluster run independent cluster buses.
A peer list can describe peers in another cluster.
Its recipients are members of the advertising node's shard on its local cluster bus.

The upstream list lets the shard locate the primary of each downstream shard.
The downstream list lets the shard locate its upstream even when the upstream primary changes.

#### What a shard advertises

| Local shard role | Peer information |
| --- | --- |
| Upstream | One entry per downstream shard, containing the shard ID and its last known primary's node ID and client endpoint. An upstream shard can serve multiple downstream shards. |
| Downstream | The ID of its one upstream shard and a list of that shard's primary and every known replica. Each entry includes the node ID, client endpoint, and role (`primary` or `replica`). |

#### CCR extension payload

##### Binary layout

The extension uses the usual cluster bus type and length header.
Its payload starts with a fixed-size payload header followed by a variable-length array of fixed-size peer records.
The existing shard ID extension identifies the local shard that owns the peer list.
Each peer record identifies a remote shard and node.
A detach advertises a higher version with role `detached` and zero peers.

The sender encodes `port`, `version`, and `peer_count` in network byte order and zero-fills the padding.
Before reading any records, the receiver verifies that the payload length matches `peer_count`.

```c
/* Cluster bus extensions require a length that is a multiple of 8 bytes.
 * The padding brings the header and each peer record to a multiple of 8 bytes,
 * so the extension stays aligned for any peer count. */
typedef struct {
    char shard_id[40];         /* 40 bytes. */
    char node_id[40];          /* 40 bytes. */
    char ip[46];               /* 46 bytes. NUL-terminated IPv4 or IPv6 literal. */
    uint16_t port;             /* 2 bytes. */
    uint8_t role;              /* 1 byte. 0 = replica, 1 = primary. */
    uint8_t unused[7];         /* 7 bytes of padding. */
} clusterMsgCcrPeer;           /* 136 bytes. */

typedef struct {
    uint64_t version;          /* 8 bytes. */
    uint16_t peer_count;       /* 2 bytes. */
    uint8_t role;              /* 1 byte. 0 = detached, 1 = upstream, 2 = downstream. */
    uint8_t unused[5];         /* 5 bytes of padding. */
    clusterMsgCcrPeer peers[]; /* 136 bytes per peer. */
} clusterMsgPingExtCcrShardPeers; /* 16 bytes plus peer records. */
```

##### Upstream example

The upstream primary serves two downstream shards in separate clusters.
Its PING to its local replica includes a single CCR block advertising the `upstream` role and listing each downstream shard’s last known primary.
After adopting version 4, the replica includes the same block in PONGs to members of its shard.

```json
{
  "type": "CLUSTERMSG_EXT_TYPE_CCR_SHARD_PEERS",
  "length": 296,
  "version": 4,
  "role": "upstream",
  "peer_count": 2,
  "peers": [
    {
      "shard_id": "downstream-0-shard-A00000000000000000000",
      "node_id": "downstream-0-primary00000000000000000000",
      "ip": "<downstream-0-primary-ip>",
      "port": 6379,
      "role": "primary"
    },
    {
      "shard_id": "downstream-1-shard-A00000000000000000000",
      "node_id": "downstream-1-primary00000000000000000000",
      "ip": "<downstream-1-primary-ip>",
      "port": 6379,
      "role": "primary"
    }
  ]
}
```

##### Downstream example

The primary of Downstream Shard 0 sends its replica a PING with three extensions for availability zone, shard ID, and CCR shard peers.
The CCR block advertises the local shard’s `downstream` role and lists the primary and all known replicas of its paired upstream shard.
After adopting version 7, the replica replies with a PONG containing the same CCR block and shard ID but its own availability zone.

```json
{
  "extension_blocks": [
    {"type": "CLUSTERMSG_EXT_TYPE_AVAILABILITY_ZONE", "length": 16, "availability_zone": "zone-1"},
    {"type": "CLUSTERMSG_EXT_TYPE_SHARDID", "length": 48, "shard_id": "downstream-0-shard-A00000000000000000000"},
    {
      "type": "CLUSTERMSG_EXT_TYPE_CCR_SHARD_PEERS",
      "length": 296,
      "version": 7,
      "role": "downstream",
      "peer_count": 2,
      "peers": [
        {
          "shard_id": "upstream-shard-A000000000000000000000000",
          "node_id": "node-A0000000000000000000000000000000000",
          "ip": "<upstream-primary-ip>",
          "port": 6379,
          "role": "primary"
        },
        {
          "shard_id": "upstream-shard-A000000000000000000000000",
          "node_id": "node-B0000000000000000000000000000000000",
          "ip": "<upstream-replica-ip>",
          "port": 6379,
          "role": "replica"
        }
      ]
    }
  ]
}
```

#### How nodes converge

- Only a shard’s primary can originate pairing changes, incrementing its shard’s peer list version for each change.
  `CLUSTER SHARDREPLICATE` runs on the downstream primary.
- Both sender and receiver check that they belong to the same shard.
  Replicas can relay peer lists within that shard.
  The receiver validates each peer list before adoption.
  A downstream peer list must identify one upstream shard with exactly one primary.
  An upstream peer list may identify at most one primary per downstream shard.
- The highest version within a shard wins, even if the current primary holds an older peer list.
  If equal versions conflict, replicas follow their current primary.
- A promoted replica keeps the last peer list it learned and increments its version for its next pairing change.
  It may have missed updates in flight during failover.

For example, a replica at version 7 is promoted before receiving version 9 from the old primary.
The new primary publishes a pairing change as version 8.
If the old primary rejoins as a replica and advertises version 9, the new primary adopts version 9.
Its next local pairing change uses version 10.

### 7. CCR persistence in `nodes.conf`

**Compatibility.** This format is for future Valkey versions that include CCR.
It is not backward compatible: Valkey versions without CCR treat the unknown `ccr` field as a corrupt `nodes.conf` and refuse to start.
Downgrading a node whose `nodes.conf` contains `ccr` fields is not supported.
Only rows for the local shard include `ccr`.
The examples use `ccr=<encoded JSON>` on each applicable node line and show the decoded JSON separately.

#### How the server handles the `ccr` field

**Encoding.** Valkey stores `ccr` as percent-encoded compact JSON and rejects `%00` or encoded values larger than 64 KiB.

**Structure.** Each `ccr` value contains exactly one of the following fields.

- `upstream` holds one shard with exactly one primary and zero or more replicas.
- `downstreams` holds an array of zero or more shards, each listing only its last known primary.

**Validation.** Each shard requires exactly `shard-id` and `nodes`, and each node requires exactly `node-id`, `role` (`primary` or `replica`), `ip`, and `port`.
Keys may appear in any order, but duplicate keys, JSON whitespace, and string escapes are invalid.
Shard and node IDs must each be unique within the row and contain exactly 40 lowercase letters or digits.
Addresses must be IPv4 or IPv6 literals and ports must be in the range 1–65535.
If a row contains a malformed or duplicate `ccr` field, Valkey logs a configuration corruption error and refuses to start.

Removing a peer deletes its `ccr` value.
Both `CLUSTER RESET SOFT` and `CLUSTER RESET HARD` clear the local `ccr` value and remove all peer rows.

#### Upstream view

This is the view from upstream shard A's primary.
Only shard A's primary and replica include `ccr` data about their downstream primaries.
The planned CCR gossip is shard-local, so shard B rows show only normal cluster metadata.

```text
upstream-shard-A-primary0000000000000000 <upstream-shard-A-primary-ip>:6379@16379,up-a-primary.example,shard-id=upstream-shard-A000000000000000000000000,ccr=<encoded JSON> myself,master - 0 0 1 connected 0-8191
upstream-shard-A-replica0000000000000000 <upstream-shard-A-replica-ip>:6379@16379,up-a-replica.example,shard-id=upstream-shard-A000000000000000000000000,ccr=<encoded JSON> slave upstream-shard-A-primary0000000000000000 0 0 1 connected
upstream-shard-B-primary0000000000000000 <upstream-shard-B-primary-ip>:6379@16379,up-b-primary.example,shard-id=upstream-shard-B000000000000000000000000 master - 0 0 2 connected 8192-16383
upstream-shard-B-replica0000000000000000 <upstream-shard-B-replica-ip>:6379@16379,up-b-replica.example,shard-id=upstream-shard-B000000000000000000000000 slave upstream-shard-B-primary0000000000000000 0 0 2 connected
vars currentEpoch 2 lastVoteEpoch 0
```

##### UPSTREAM A PRIMARY NODE

```text
upstream-shard-A-primary0000000000000000 <upstream-shard-A-primary-ip>:6379@16379,up-a-primary.example,shard-id=upstream-shard-A000000000000000000000000,ccr=<encoded JSON> myself,master - 0 0 1 connected 0-8191
```

```json
{
  "downstreams": [
    {
      "shard-id": "downstream-shard-A0000000000000000000000",
      "nodes": [
        {
          "node-id": "downstream-shard-A-primary00000000000000",
          "role": "primary",
          "ip": "<downstream-shard-A-primary-ip>",
          "port": 6379
        }
      ]
    }
  ]
}
```

##### UPSTREAM A REPLICA NODE

```text
upstream-shard-A-replica0000000000000000 <upstream-shard-A-replica-ip>:6379@16379,up-a-replica.example,shard-id=upstream-shard-A000000000000000000000000,ccr=<encoded JSON> slave upstream-shard-A-primary0000000000000000 0 0 1 connected
```

```json
{
  "downstreams": [
    {
      "shard-id": "downstream-shard-A0000000000000000000000",
      "nodes": [
        {
          "node-id": "downstream-shard-A-primary00000000000000",
          "role": "primary",
          "ip": "<downstream-shard-A-primary-ip>",
          "port": 6379
        }
      ]
    }
  ]
}
```

#### Downstream view

This is the view from downstream shard A's primary.
Only shard A's primary and replica include `ccr` data about their upstream shard.
The planned CCR gossip is shard-local, so shard B rows show only normal cluster metadata.

```text
downstream-shard-A-primary00000000000000 <downstream-shard-A-primary-ip>:6379@16379,down-a-primary.example,shard-id=downstream-shard-A0000000000000000000000,ccr=<encoded JSON> myself,master - 0 0 1 connected 0-8191
downstream-shard-A-replica00000000000000 <downstream-shard-A-replica-ip>:6379@16379,down-a-replica.example,shard-id=downstream-shard-A0000000000000000000000,ccr=<encoded JSON> slave downstream-shard-A-primary00000000000000 0 0 1 connected
downstream-shard-B-primary00000000000000 <downstream-shard-B-primary-ip>:6379@16379,down-b-primary.example,shard-id=downstream-shard-B0000000000000000000000 master - 0 0 2 connected 8192-16383
downstream-shard-B-replica00000000000000 <downstream-shard-B-replica-ip>:6379@16379,down-b-replica.example,shard-id=downstream-shard-B0000000000000000000000 slave downstream-shard-B-primary00000000000000 0 0 2 connected
vars currentEpoch 2 lastVoteEpoch 0
```

##### DOWNSTREAM A PRIMARY NODE

```text
downstream-shard-A-primary00000000000000 <downstream-shard-A-primary-ip>:6379@16379,down-a-primary.example,shard-id=downstream-shard-A0000000000000000000000,ccr=<encoded JSON> myself,master - 0 0 1 connected 0-8191
```

```json
{
  "upstream": {
    "shard-id": "upstream-shard-A000000000000000000000000",
    "nodes": [
      {
        "node-id": "upstream-shard-A-primary0000000000000000",
        "role": "primary",
        "ip": "<upstream-shard-A-primary-ip>",
        "port": 6379
      },
      {
        "node-id": "upstream-shard-A-replica0000000000000000",
        "role": "replica",
        "ip": "<upstream-shard-A-replica-ip>",
        "port": 6379
      }
    ]
  }
}
```

##### DOWNSTREAM A REPLICA NODE

```text
downstream-shard-A-replica00000000000000 <downstream-shard-A-replica-ip>:6379@16379,down-a-replica.example,shard-id=downstream-shard-A0000000000000000000000,ccr=<encoded JSON> slave downstream-shard-A-primary00000000000000 0 0 1 connected
```

```json
{
  "upstream": {
    "shard-id": "upstream-shard-A000000000000000000000000",
    "nodes": [
      {
        "node-id": "upstream-shard-A-primary0000000000000000",
        "role": "primary",
        "ip": "<upstream-shard-A-primary-ip>",
        "port": 6379
      },
      {
        "node-id": "upstream-shard-A-replica0000000000000000",
        "role": "replica",
        "ip": "<upstream-shard-A-replica-ip>",
        "port": 6379
      }
    ]
  }
}
```

### 8. Atomic slot migration during upstream resharding

[Atomic Slot Migration (ASM)](atomic-slot-migration.md) transfers ownership of a whole hash slot between shards in one step.
The source primary serves the slot while the target builds a hidden copy.
The source then pauses writes so the target can apply the final updates and take ownership.
The source sends a snapshot of the slot and subsequent updates to the target over a dedicated migration connection.
Both primaries continue replicating to their own replicas.
The target’s replicas learn about ownership through the cluster bus and expose the imported keys when they apply `CLUSTER SYNCSLOTS FINISH` on the replication stream.

#### CCR with ASM

- The control plane runs `CLUSTER MIGRATESLOTS` once, on upstream Source A.
  Each downstream cluster receives the data over its existing CCR streams.
- **Downstream Target B initiates the local handoff** when it applies the successful import result from upstream Target B.
  Downstream Source A still owns slot 1 at that point.
- Downstream Source A never migrates keys to B.
  Downstream Source A deletes keys when it receives replication from upstream but doesn’t change ownership.
- Upstream source does not send equivalent of CLUSTER SYNCSLOTS FINISH STATE SUCCESS on its replication stream.
  FINISH is emitted by the target upon completing import.
- When downstream B requests the slot, A stops serving it and grants the handoff, then B claims ownership.
  Then downstream B gossips within downstream cluster that it now owns the slot.

The diagram follows one move of slot 1.
Each participant is a primary.
Source cleanup (deleting keys) and the downstream handoff can finish in either order.
During the shaded interval, downstream Source A has stopped serving slot 1 and downstream Target B is taking ownership.

```mermaid
sequenceDiagram
    box rgb(235, 243, 252) Upstream cluster
        participant UA as Source A
        participant UB as Target B
    end
    box rgb(232, 247, 240) Downstream cluster
        participant DA as Source A
        participant DB as Target B
    end
    Note over DA,DB: A serves slot 1
    UA->>UB: CLUSTER SYNCSLOTS ESTABLISH<br/>SOURCE A NAME <MIG_ID><br/>SLOTSRANGE 1 1
    UB->>DB: CCR B · Forward<br/> CLUSTER SYNCSLOTS ESTABLISH<br/> SOURCE A NAME <MIG_ID> SLOTSRANGE 1 1
    Note over DB: Track slot 1 by <MIG_ID><br/>B and its replicas<br/>hide incoming keys
    UA->>UB: Slot 1 snapshot and changes
    UA->>DA: CCR A · Writes to slot 1
    UB->>DB: CCR B · Imported keys and changes
    Note over UA,UB: Target B claims slot 1 upstream
    par Source cleanup
        UB-->>UA: Upstream cluster bus PONG
        UA->>DA: CCR A · DEL or UNLINK
        Note over DA: Delete keys only<br/>Ownership is unchanged
    and Target handoff
        UB->>DB: CCR B:<br/> CLUSTER SYNCSLOTS FINISH STATE SUCCESS NAME <MIG_ID>
        DB->>DA: Request slot 1 for MIG_ID
        rect rgb(255, 244, 215)
        Note over DA: A's primary stops<br/>serving slot 1
        Note over DA: Delete remaining keys
        DA-->>DB: Grant slot 1 for <MIG_ID>
        Note over DB: B claims slot 1<br/>and serves reads
        end
        DB-->>DA: Downstream cluster bus PONG
    end
```

**What each CCR stream carries**

- **CCR stream A.** Upstream Source A continues replicating writes to downstream Source A.
  Clients can still read slot 1 from downstream shard A.
- **CCR stream B.** Upstream Target B forwards `CLUSTER SYNCSLOTS ESTABLISH`, followed by the snapshot data and subsequent changes.
  Downstream Target B records the migration ID and slot ranges and forwards the import to local replicas.
  **Target B and its replicas keep the imported keys hidden from readers until the downstream handoff completes.**

**How downstream Target B takes ownership**

1. **Receive the upstream result.** After claiming slot 1, upstream Target B [sends `CLUSTER SYNCSLOTS FINISH STATE SUCCESS NAME <MIG_ID>`](../src/cluster_migrateslots.c#L1204) to local replicas and downstream.
   Downstream Target B matches the ID to the import it has applied.
   It continues applying later writes to the hidden copy while it waits for the grant.
   Passing this success record straight through to its replicas would expose the keys too early, so it delays their local `FINISH` until it claims the slot.
2. **Request the slot.** Downstream Target B looks up the current owner of slot 1 in its own cluster map and sends downstream Source A direct request with the migration ID, slot range and intended new owner.
   The keys have already traveled over CCR stream B.
   The downstream source and target primaries exchange only the request and grant for this handoff.
3. **Grant the slot.** Downstream Source A verifies it still owns the range.
   The primary stops serving reads for that range, removes any remaining keys and replicates the cleanup.
   It records the grant and replies to Target B **without waiting for replica acknowledgments**.
   The grant can proceed even if the slot is empty or cleanup commands have yet to arrive on CCR stream A.
4. **Claim and announce.** After receiving the matching grant, downstream Target B claims slot 1 with a new local configuration epoch.
   It makes the imported keys visible, sends the successful `FINISH` to its replicas and broadcasts a `PONG` on the downstream cluster bus.
   Other downstream nodes update their slot maps.
   Source A redirects clients with stale maps to Target B using `MOVED`.

**What clients see when the streams lag**

**Stale replica reads can occur with or without CCR.**
As in [single-cluster ASM](#8-atomic-slot-migration-during-upstream-resharding), a client may read `11` from Target B and then read `10` from a lagging replica of Source A.
This design accepts that temporary inconsistency.

**CCR adds a separate timing issue.**
Downstream Source A can receive cleanup commands on stream A before downstream Target B receives `FINISH` on stream B.

Upstream Source A [deletes its old keys](../src/cluster_legacy.c#L3676) after learning of the upstream takeover.
Downstream Source A applies the resulting [`DEL` or `UNLINK` commands](../src/db.c#L2131) as they arrive.
These commands carry no migration ID.
Only the local handoff changes which node serves slot 1.

| Which arrives first on downstream Source A? | Effect on a read of the counter |
| --- | --- |
| The replicated deletion | Source A still owns slot 1 but can return a missing key. After the handoff, Target B returns correct data. |
| The handoff request | Source A removes its remaining copy before granting the slot. Deleting an already absent key on A has no effect. Target B's copy is unaffected. |

This design accepts **temporary false misses** while the streams catch up.
The window can last as long as stream B is delayed.
Between Source A stopping reads and Target B claiming the slot, clients may need to retry.

If stream A is still replaying earlier writes when the grant arrives, those writes must stay invisible on downstream Source A.
Target B already received their effects through the import.

**Interrupted handoff.** If downstream Target B receives `CLUSTER SYNCSLOTS FINISH STATE FAILED NAME <MIG_ID>`, it discards the matching hidden import.
Downstream Source A keeps ownership.
If a grant reply is lost, Target B retries the same request.
Source A repeats its recorded grant without reopening reads or deleting keys again.
A delayed request from an earlier migration must never remove keys from a later move.

#### Rollback during ASM

Source A keeps its keys while Target B builds the hidden copy.
If the move fails or is canceled before Source A grants takeover, Valkey [cleans up the import automatically](atomic-slot-migration.md#33-automatic-rollback).
The control plane has no keys to move back.

| When the move stops | What happens | What the control plane does |
| --- | --- | --- |
| Before the grant | Source A keeps slot 1 and releases any write pause for this move. Target B discards the incomplete copy. | Check `CLUSTER GETSLOTMIGRATIONS` on both primaries. Retry after cleanup if needed. |
| The connection drops after the grant | Target B may already own slot 1. Source A [waits for the ownership update or the pause timeout](../src/cluster_migrateslots.c#L2597). | Check both jobs and wait for `CLUSTER SHARDS` on both sides to agree on the owner before retrying. |
| Target B has claimed slot 1 | Target B serves the slot and may have accepted new writes. Cancellation cannot undo the transfer. | To move slot 1 back, start a new `CLUSTER MIGRATESLOTS` on Target B with Source A as the destination. |

If Target B fails over during cleanup, its promoted replica removes the unowned keys and sends `CLUSTER SYNCSLOTS FINISH` to its replicas.

## Implementation and testing

Implement all CCR business logic in `src/cluster_cross_repl.c` and declare its public interfaces in `src/cluster_cross_repl.h`.

### Unit tests

Use GoogleTest in `src/unit/test_cluster_cross_repl.cpp` to test the CCR business logic directly.
Verify deterministic shard pairing, including zero-slot shards, and confirm that rejected role or attachment changes leave the existing state intact.

### Integration tests

Use Tcl in `tests/unit/cluster/cluster-cross-repl.tcl` to test CCR across two Valkey clusters.
Verify that downstream shards remain read-only and catch up after reconnects and local failovers.
After migration or rollback, verify that paired shards agree on slot ownership and that reads return the expected data.

## Future improvements

The following ideas are candidates for future versions of CCR.

- **Same-cluster detection.** An operator could accidentally point `CLUSTER SHARDCOMPARE` at another node in the local cluster and get a misleading match.
  Valkey could request the target’s node ID with `CLUSTER MYID` and reject the comparison if that ID belongs to the local cluster.
- **Dual-channel full synchronization.** In v1, the initial snapshot and subsequent updates travel over one connection.
  A second connection could receive and buffer new writes while the snapshot is still in transit.
  The downstream primary would apply those writes in order after loading the snapshot.
- **Replication from upstream replicas.** In v1, each downstream primary receives updates directly from the upstream primary.
  A downstream primary could instead follow a replica in the same upstream shard.
  This could reduce load on the upstream primary, at the cost of an extra replication hop and potentially more lag.
- **Automatic comparison retries.** In v1, `CLUSTER SHARDCOMPARE` makes one connection attempt per request.
  If a transient network failure interrupts that attempt, the caller must retry the command.
  Valkey could retry the connection within the same request.
- **CCR role propagation.** In v1, operators set `cluster-ccr-role` on each node, while gossip shares shard pairing information.
  Gossip could also distribute the role so operators could configure multiple nodes together.
  An open question is whether the setting should propagate within a shard or across the entire cluster.
- **Chained CCR.** In v1, cross-cluster replication spans a single hop.
  In a chain such as A → B → C, cluster B would receive updates from A and forward them to C.
  This could help when C can reach B but has no direct connection to A.

## References

For more technical detail, see the eight implementation PRs below.
For background, see the original design PR listed last.
If a linked PR conflicts with this document, this document takes precedence.

1. [CLUSTER SHARDCOMPARE](https://github.com/dmitrypol/valkey/pull/19)
2. [cluster-ccr-role](https://github.com/dmitrypol/valkey/pull/15)
3. [CLUSTER MYSHARD](https://github.com/valkey-io/valkey/pull/4835)
4. [CLUSTER SHARDREPLICATE](https://github.com/dmitrypol/valkey/pull/20)
5. [Cluster info ccr](https://github.com/dmitrypol/valkey/pull/18)
6. [CCR topology gossip](https://github.com/dmitrypol/valkey/pull/14)
7. [CCR nodes.conf persistence](https://github.com/dmitrypol/valkey/pull/13)
8. [Cross Cluster Replication and Atomic Slot Migration](https://github.com/dmitrypol/valkey/pull/16)
9. [Original Cross-Cluster Replication design PR](https://github.com/valkey-io/valkey/pull/5975/changes)
