# Design Document: Durable Handover for Atomic Slot Migration

> **Status: Work in Progress.** This design document is pending implementation and review.
>
> **Open Questions:**
> * Whether manual recovery of a stuck `Source PREPARE` (e.g., after permanent target shard loss) should remain an AOF-edit procedure (Section 4) or also expose an explicit break-glass admin subcommand.

## 1. Overview and Motivation

Atomic Slot Migration (`CLUSTER MIGRATESLOTS`, see [atomic-slot-migration.md](atomic-slot-migration.md)) moves hash slots from a source primary (**S**) to a target primary (**T**).

Today, the final ownership handover is not crash-safe:

* **S can forget it handed off the slots.** **S** persists nothing when granting failover. If **S** crashes and restarts (or times out), it can resume serving slots that **T** already owns, causing split-brain and lost writes.
* **T has no durable handover state.** If **T** crashes after receiving `PAUSED` or `FAILOVER-GRANTED`—or between committing ownership and updating `nodes.conf`—neither shard has a durable record to finish or cleanly abort the handover without risking data loss or double ownership.
* **Stale reads on S during handover.** **S** pauses writes during cutover, but can still serve stale reads on moving slots while **T** takes over.

### Proposed Solution (Phase 1: Primary-Only, `appendfsync always`)

This design focuses on the minimal, self-contained **primary-only** durable handover core under `appendfsync always`, enabling incremental delivery in OSS while matching shared-storage durable deployments (where each shard's primary persists to synchronously replicated storage):

* A single runtime boolean config, **`cluster-slot-migration-durable-handover`** (`no | yes`, default **`no`**):
  * **`no` (default):** Pure legacy ASM with zero extra AOF records or behavior changes.
  * **`yes`:** Enables a crash-safe **2PC handover** persisted to each primary's AOF (and propagated to the replication stream without blocking on replicas) using explicit **`PREPARE` → `FINISH`** records and synchronous `appendfsync always` barriers.

The design keeps two layers conceptually separate so the core handover guarantees remain reusable by alternative cluster buses:

* **Bus-agnostic handover guarantees:** ensuring imported keys are `fsync`ed on **T** before claiming ownership, fencing reads/writes/expiry/eviction on moving slots on **S** while lifting the node-wide write pause, and never cancelling after granting failover.
* **Gossip-specific commit & recovery mechanism:** persisting `PREPARE` / `FINISH` receipts in AOF/RDB v82, omitting moving slots from `myslots` in `PONG`/`UPDATE`, and resolving post-crash outcomes via `SLOT_MIGRATION_RESOLVE` cluster-bus RPCs.

## 2. Handover Protocol

Durable handover persists explicit `PREPARE` and `FINISH` records across **S** and **T** using synchronous `flushAppendOnlyFile(1)` barriers (guaranteed to `fsync` under `appendfsync always` and `no-appendfsync-on-rewrite no`):

* **`Target PREPARE` (on T):** Persisted after `PAUSED` from **S** (once all snapshot and incremental tail keys are already on disk under `appendfsync always`) and before `REQUEST-FAILOVER`. **T** keeps imported keys hidden and never deletes them unless **S** confirms it did not prepare.
* **`Source PREPARE` (on S — Point of No Return):** Persisted after `REQUEST-FAILOVER` and before `FAILOVER-GRANTED`. From this point on, **S** fences reads and writes on the moving slots, hides them from `myslots`, **never cancels**, and retries finalization via `RESOLVE` until **T** owns the slots.
* **`Target Takeover & FINISH success` (on T):** Upon receiving `FAILOVER-GRANTED` (or `RESOLVE PREPARED`), **T** bumps its `configEpoch`, claims the moving slots, atomically syncs `nodes.conf`, fsyncs `FINISH success`, unhides keys, serves, and broadcasts `PONG`.
* **`Source FINISH success` (on S):** Persisted once **S** observes **T**'s shard owns the moving slots (`nodes.conf` saved first, `FINISH success` fsynced second, old keys deleted last).

```mermaid
sequenceDiagram
    autonumber
    participant S as Source Primary (S)
    participant T as Target Primary (T)

    S->>T: ESTABLISH (DURABLE-HANDOVER, SOURCESHARD)
    T-->>S: +OK (preconditions verified)
    S->>T: Snapshot + live updates + SNAPSHOT-EOF
    Note over T: Keys fsynced as they arrive (appendfsync always)

    T->>S: REQUEST-PAUSE
    Note over S: Pause client writes
    S->>T: PAUSED
    Note over T: 1. Write & fsync Target PREPARE<br/>(AOF + repl stream, no replica wait)

    T->>S: REQUEST-FAILOVER
    Note over S: 2. Fence moving slots, lift node pause,<br/>write & fsync Source PREPARE (Point of No Return),<br/>omit moving slots from myslots
    S->>T: FAILOVER-GRANTED

    Note over T: 3. Bump configEpoch, claim slots, sync nodes.conf<br/>4. Write & fsync FINISH success<br/>5. Unhide keys & serve
    T-->>S: PONG (cluster gossip confirms T owns slots)

    Note over S: 6. Sync nodes.conf<br/>7. Write & fsync FINISH success<br/>8. Delete old keys, wake waiting clients (-MOVED)
```

*Figure 1: End-to-end primary-only durable handover (`PREPARE` → `nodes.conf` → `FINISH`).*

### Shard State Machines

```mermaid
flowchart TD
    START(("Start")) --> STREAM["STREAMING<br/>Copy snapshot + live updates"]
    STREAM -- "REQUEST-PAUSE" --> PAUSED["FAILOVER_PAUSED<br/>Pause client writes, send PAUSED"]
    PAUSED -- "Precond fail / timeout" --> FAIL["FAILED<br/>S unpauses and keeps slots"]
    PAUSED -- "REQUEST-FAILOVER" --> PREP["PREPARED (Point of No Return)<br/>1. Fence moving slots & lift node pause<br/>2. Fsync Source PREPARE<br/>3. Omit from myslots, send FAILOVER-GRANTED"]

    BOOT_P(("Restart<br/>Source PREPARE open, slots owned")) --> PREP
    PREP -- "Every 1 s while open<br/>(or after restart):<br/>poll T's shard via RESOLVE" --> PREP
    PREP -- "PONG or RESOLVE COMMITTED<br/>from T's shard (or 3rd-shard gossip)" --> COMM["Source Cleanup<br/>1. Sync nodes.conf<br/>2. Fsync FINISH success<br/>3. Delete old keys, wake clients (-MOVED)"]
    BOOT_C(("Restart<br/>Source PREPARE open, slots gone")) --> COMM
    COMM --> DONE["SUCCESS<br/>Handover complete"]
```

*Figure 2: Source (**S**) state machine.*

```mermaid
flowchart TD
    START(("Start")) --> SNAP["RECEIVING_SNAPSHOT<br/>Hide importing keys"]
    SNAP -- "SNAPSHOT-EOF" --> WAIT_P["WAITING_FOR_PAUSED<br/>Send REQUEST-PAUSE,<br/>wait for PAUSED from S"]
    WAIT_P -- "PAUSED" --> PREP["PREPARED<br/>1. Fsync Target PREPARE<br/>2. Send REQUEST-FAILOVER<br/>3. Wait for FAILOVER-GRANTED"]

    PREP -- "FAILOVER-GRANTED" --> COMMIT["TAKEOVER (COMMITTING)<br/>1. Claim slots & sync nodes.conf<br/>2. Fsync FINISH success<br/>3. Unhide keys, serve, broadcast PONG"]
    PREP -- "Crash / socket closed" --> REC["RECOVERING_PREPARED<br/>Keep hidden keys safe,<br/>poll S via RESOLVE"]

    BOOT_P(("Restart<br/>Target PREPARE open,<br/>slots not owned")) --> REC
    BOOT_C(("Restart<br/>Target PREPARE open,<br/>slots owned in nodes.conf")) --> COMMIT

    REC -- "RESOLVE: PREPARED<br/>or same-shard COMMITTED" --> COMMIT
    REC -- "RESOLVE: UNKNOWN<br/>or ABORTED" --> ABORT["ABORT<br/>1. Fsync FINISH failed<br/>2. Delete hidden keys"]
    COMMIT --> DONE["SUCCESS<br/>T owns and serves slots<br/>(PREPARE closed)"]
    ABORT --> FAIL["FAILED<br/>S keeps slots"]
```

*Figure 3: Target (**T**) state machine.*

## 3. Core Safety Rules and Crash Recovery

1. **Forward-only after `Source PREPARE` (Point of No Return).** Once **S** fsyncs `Source PREPARE`, **S** never cancels the migration. It fences reads, writes, active expiry, and eviction on only the moving slots (postponing client commands briefly so healthy cutover wakes them with `-MOVED`, then returning `-TRYAGAIN`), omits the moving slots from `myslots`, and indefinitely retries finalization via `RESOLVE` until **T** owns the slots.
2. **Atomic `nodes.conf` sync before `FINISH success` and serving.** Upon receiving `FAILOVER-GRANTED` (or `RESOLVE PREPARED`), **T** claims the moving slots and atomically syncs `nodes.conf` before fsyncing `FINISH success`, unhiding keys, serving, and broadcasting `PONG`. If **T** crashes *before* `nodes.conf` is synced, recovery sees open `Target PREPARE` (slots unowned) and resolves against forward-only **S** (`RESOLVE PREPARED`) to finish takeover. If **T** crashes *after* `nodes.conf` is synced and before `FINISH success`, recovery sees open `Target PREPARE` with all moving slots already owned in `nodes.conf` and finishes `FINISH success` + unhide without needing **S**. Once `FINISH success` is persisted, the job is closed so a later migration (`T → U`) followed by restart will never reclaim moved-away slots.
3. **Strict cleanup and abort persistence ordering.**
   * **Source cleanup:** Save `nodes.conf` first, fsync `FINISH success` second, delete old keys last.
   * **Target abort:** Fsync `FINISH failed` **before** deleting hidden keys, so a crash mid-abort can never leave **T** able to claim a partially deleted slot.
4. **External write/replica pauses.** If an external `PAUSE_ACTION_REPLICA` pause (`CLIENT PAUSE WRITE`, `MFSTART`, `SHUTDOWN`) is active when **T** or **S** needs to propagate `PREPARE` or `FINISH`, the transition defers and retries once the pause lifts.

### Crash Recovery Summary

| Failure scenario | What happens next | Outcome |
| :--- | :--- | :--- |
| **Crash before `Target PREPARE` fsync** | **S** has no receipt and resumes; **T** aborts unclosed `ESTABLISH` and deletes hidden keys. | **S** keeps slots. |
| **S crashes before `Source PREPARE`** (after **T** wrote `Target PREPARE`) | **T** enters `RECOVERING_PREPARED`, sends `RESOLVE` to **S**; **S** owns slots with no `Source PREPARE` and replies `UNKNOWN`; **T** fsyncs `FINISH failed` and deletes hidden keys. | **S** keeps slots. |
| **Crash after `Source PREPARE`, before `nodes.conf` sync on T** | **S** reloads `Source PREPARE` → `PREPARED` (fences slots, replies `PREPARED` to `RESOLVE`). **T** reloads `Target PREPARE` → `RECOVERING_PREPARED` → probes **S**, gets `PREPARED`, syncs `nodes.conf` → `FINISH success` → `PONG`. | **T** owns slots (no re-copy). |
| **T crashes after `nodes.conf` sync, before `FINISH success`** | **T** reloads open `Target PREPARE` (no `FINISH`) with all moving slots already owned in `nodes.conf` → immediately fsyncs `FINISH success`, unhides keys, serves, broadcasts `PONG` (no `RESOLVE` needed). | **T** owns slots (zero data loss). |
| **T crashes after `FINISH success`, before `PONG` leaves** | **T** restarts owning the slots in `nodes.conf` with job closed; broadcasts `PONG` and replies `COMMITTED` to **S**'s `RESOLVE`. | **T** owns slots; **S** cleans up. |
| **S crashes during cleanup** (after `nodes.conf`, before `FINISH success`) | **S** reloads open `Source PREPARE` with slots no longer owned → fsyncs `FINISH success` and deletes leftover keys. | **T** owns slots. |

### Startup AOF / RDB Reconciliation

Handover records replay passively during AOF/RDB load (even if the config was later set to `no`) and reconcile against `nodes.conf` once loading finishes:

* **Open `Source PREPARE`:** Finish cleanup (`FINISH success` + delete old keys) **only** when another shard already owns all moving slots in the node's view (the same check used on the live path). Otherwise claim any moving slot that is unassigned or bound to a node in **S**'s shard (e.g., when a replica joined after **S** stopped announcing moving slots) and enter `SLOT_EXPORT_PREPARED` (fencing & hiding moving slots and polling **T** via `RESOLVE`).
* **Open `Target PREPARE` (no `FINISH`):** If **T** already owns all moving slots in `nodes.conf`, fsync `FINISH success`, unhide keys, and broadcast `PONG`; otherwise keep keys hidden and enter `SLOT_IMPORT_RECOVERING_PREPARED` to probe **S** via `RESOLVE`.
* **Closed receipts (`FINISH success` / `FINISH failed`) and unclosed `ESTABLISH`:** Closed jobs are skipped during startup reconciliation; unclosed pre-`PREPARE` `ESTABLISH` jobs are failed and cleaned up. Replaying `FINISH success` for a durable export or `FINISH failed` for a durable import from the AOF immediately deletes that job's stale keys (excluding slots covered by a later open import), keeping the AOF self-consistent even if the primary crashed after fsyncing `FINISH` and before flushing key deletions or if `nodes.conf` lacks an owner for the slot. Unowned-slot key purging in `verifyClusterConfigWithData()` (and per-job cleanup) likewise excludes any slot covered by a later open import (`clusterIsSlotImporting()` / `clusterIsSlotPreservedByMigration()`), so an earlier failed job's receipt in the same AOF can never delete or unhide keys belonging to a later prepared import.

## 4. Configuration and Operational Rules

* **Config:** `cluster-slot-migration-durable-handover` (`no | yes`, default **`no`**), mutable at runtime with `CONFIG SET`. Each migration captures its shard's setting at start (`ESTABLISH`).
* **Preconditions (checked on both S and T at start—`CLUSTER MIGRATESLOTS` / `ESTABLISH`—and re-checked right before `Target PREPARE` and `Source PREPARE`; intentionally not checked post-`PREPARE` so recovery always progresses forward even during transient `cluster_state:fail`):**
  * `cluster-slot-migration-durable-handover yes` on both shards
  * Peer advertises `CLUSTER_NODE_DURABLE_HANDOVER_SUPPORTED` (primarily gates sending binary cluster-bus `RESOLVE` / `RESOLVE_REPLY` packets—including to newly promoted peer-shard primaries during recovery—and serves as a fail-fast mixed-version check at start once peer gossip has been received)
  * `appendonly yes` (`AOF_ON`), **`appendfsync always`**, **`no-appendfsync-on-rewrite no`**
  * `cluster_state:ok`
  * Any attached replica advertises `REPLICA_CAPA_DURABLE_HANDOVER` (so replicated `PREPARE`/`FINISH` commands are recognized; primary does not wait on replicas)
* **Blocked commands while a durable handover is open on a primary:** `FLUSHALL`/`FLUSHDB`, `MIGRATE`, `CLUSTER FLUSHSLOTS`, `CLUSTER RESET SOFT`, `CLUSTER BUMPEPOCH` (returns `STILL`), overlapping `CLUSTER SETSLOT`/`DELSLOTS`, and changing `appendonly no`, `appendfsync != always`, or `no-appendfsync-on-rewrite yes`. `CLUSTER CANCELSLOTMIGRATIONS` skips open durable handovers; `CLUSTER RESET HARD` clears them with a warning.
* **Manual failover & full-shard drain:** Graceful manual `CLUSTER FAILOVER` is allowed on stably `PREPARED` **S** and **T** and refused during transitional states. On promotion (`clusterFailoverReplaceYourPrimary()` → `clusterSetNodeAsPrimary()` → `replicationUnsetPrimary()`), `clusterCleanSlotImportsOnPromotion()` explicitly exempts open durable handover states (including `SLOT_IMPORT_PREPARED_ON_PRIMARY`) instead of failing them, and `verifyClusterConfigWithData()` → `clusterCleanSlotImportsAfterLoad()` restores them into active recovery (`SLOT_IMPORT_RECOVERING_PREPARED` to resolve with **S**, or `SLOT_IMPORT_COMMITTING` if the promoted primary already owns the slots) while keeping imported keys hidden. Full-shard drain (`cluster-allow-replica-migration yes`) completes source cleanup before stepping down to a replica.
* **Manual repair (permanent target loss):** Because **S** never cancels after `Source PREPARE`, permanent loss of **T**'s shard leaves moving slots returning `-TRYAGAIN`. After confirming **T**'s shard no longer exists or owns the slots, an operator stops **S**, appends `CLUSTER SYNCSLOTS FINISH STATE failed NAME <job>` (RESP) to **S**'s active incremental AOF, and restarts **S**.

## 5. Cluster-Bus Recovery and Observability

When a primary restarts or loses its `SYNCSLOTS` TCP connection with an open `PREPARE`, it queries the highest-epoch primary of its peer shard via `CLUSTERMSG_TYPE_SLOT_MIGRATION_RESOLVE (12)` (retrying every 1 s) and handles `CLUSTERMSG_TYPE_SLOT_MIGRATION_RESOLVE_REPLY (13)` (both gated by `CLUSTER_NODE_DURABLE_HANDOVER_SUPPORTED`):

| `RESOLVE` Reply | When sent | Caller action |
| :--- | :--- | :--- |
| **`PENDING`** | Responder is loading, in a transitional state, or not primary. | Retry every 1 s. |
| **`PREPARED`** | Sent by **S** in `SLOT_EXPORT_PREPARED`. Acts directly as the failover grant. | **T** claims slots & syncs `nodes.conf` → fsyncs `FINISH success` → unhides & broadcasts `PONG`. |
| **`COMMITTED (owner, epoch)`** | Sent from `slots[]` when another shard already owns the moving slots. | **S** accepts from `target_shard_id` and runs source cleanup. **T** completes takeover if `owner` is its shard, or aborts if a 3rd shard owns them. |
| **`ABORTED`** | Sent when the job is explicitly `FAILED`. | **T** fsyncs `FINISH failed` and deletes hidden keys. (**S** ignores after `Source PREPARE`—forward-only.) |
| **`UNKNOWN`** | Job unknown on **S** and slots have not moved. | **T** (once socket is closed) fsyncs `FINISH failed` and deletes hidden keys. (**S** stays `PREPARED`.) |

### Observability

* `CLUSTER GETSLOTMIGRATIONS` adds handover state (`prepared`, `recovering-prepared`, `committing`), `durable_handover`, `prepared_since`, and `resolve_attempts`.
* `INFO cluster` adds `cluster_slot_migrations_source_prepared` and `cluster_slot_migrations_target_prepared`.

## 6. Compatibility and Protocol Summary

* **Rolling upgrade:** Keep `cluster-slot-migration-durable-handover no` (pure legacy ASM) while upgrading all nodes; upgraded nodes passively advertise `CLUSTER_NODE_DURABLE_HANDOVER_SUPPORTED` and `REPLCONF capa durable-handover` so durable handover can be enabled at runtime without reconnecting replicas.
* **Downgrade (RDB `81 → 82`):** Set `cluster-slot-migration-durable-handover no` everywhere and drain open durable handovers. Then either downgrade via previous-version replicas (`RDB_VERSION_MAP` automatically streams `VALKEY081` with `rdb-version-check strict`), or run `BGREWRITEAOF`/`BGSAVE` to strip handover opcodes and boot the older binary once with `rdb-version-check relaxed`.

### Protocol Additions

* **Commands (`CLUSTER SYNCSLOTS`):**
  * `ESTABLISH ... [DURABLE-HANDOVER SOURCESHARD <shard-id>]`
  * `PREPARE ROLE <TARGET|SOURCE> NAME <job> SOURCE <S-id> SOURCESHARD <S-shard-id> TARGET <T-id> TARGETSHARD <T-shard-id> SLOTSRANGE <s1 e1 ...>` (AOF / replication only)
  * `FINISH STATE <success|failed> NAME <job> [MESSAGE <msg>]` (existing command)
* **RDB v82 & pure-RESP AOF rewrites:** Bumps `RDB_VERSION` `81 → 82` and adds opcodes `RDB_OPCODE_SLOT_IMPORT_PREPARE (240)` and `RDB_OPCODE_SLOT_EXPORT_PREPARE (241)` so RDB-preamble `BGREWRITEAOF` and full sync preserve open `PREPARE` state (`valkey-check-rdb` validates both). `replicaRdbVersion()` negotiates RDB 82 whenever a replica advertises `REPLICA_CAPA_DURABLE_HANDOVER` (even on backported earlier release versions, while replicas without the capability stay on `RDB_VERSION_MAP`). For pure-RESP AOF rewrites (`aof-use-rdb-preamble no`), `clusterAOFSaveSlotImports()` emits `CLUSTER SYNCSLOTS PREPARE ROLE <TARGET|SOURCE> ...` alongside `ESTABLISH` so open `PREPARE` state is preserved without restricting `aof-use-rdb-preamble`.
* **Cluster bus (`src/cluster_legacy.h`):** Adds capability flag `CLUSTER_NODE_DURABLE_HANDOVER_SUPPORTED` and message types `SLOT_MIGRATION_RESOLVE (12)` and `SLOT_MIGRATION_RESOLVE_REPLY (13)`.
