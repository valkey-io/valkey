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
  * **`yes`:** Enables a crash-safe **2PC handover** persisted to each primary's AOF (and propagated to the replication stream without blocking on replicas) using explicit **`PREPARE` → `COMMIT` → `FINISH`** records and synchronous `appendfsync always` barriers.

### Non-Goals (Deferred to Follow-Up Increments)

* **Synchronous replica durability & `READONLY` replica stale-read blocking:** State transitions are propagated to the replication stream (`PROPAGATE_REPL | PROPAGATE_AOF`), but primaries do **not** wait for replicas to apply or fsync them. Replica-level durability will build on Valkey's broader OSS synchronous durability effort.
* **`appendfsync everysec` / `no-appendfsync-on-rewrite yes` (`#5402` async fsync waits):** Phase 1 requires `appendfsync always` and `no-appendfsync-on-rewrite no`, eliminating async fsync polling states and changes to `src/aof.c` / `src/bio.c`. Async `everysec` support can be layered in a follow-up PR.
* **Software-only same-shard gossip fencing / `claim_epoch` consensus:** Primary-only AOF durability protects primary crash/restart (and shared-storage failovers with external/storage fencing), not local-disk primary VM loss with stale-AOF split-brain.
* **Cluster v2 or PacificA:** Targets legacy cluster gossip (`src/cluster_legacy.c`), while keeping AOF/RDB records compatible with future replication-layer durability.

## 2. Handover Protocol

Durable handover persists three explicit AOF state transitions across **S** and **T** using synchronous `flushAppendOnlyFile(1)` barriers (guaranteed to `fsync` under `appendfsync always` and `no-appendfsync-on-rewrite no`):

* **`Target PREPARE` (on T):** Persisted after `PAUSED` from **S** (once all snapshot and incremental tail keys are already on disk under `appendfsync always`) and before `REQUEST-FAILOVER`. **T** keeps imported keys hidden and never deletes them unless **S** confirms it did not prepare.
* **`Source PREPARE` (on S — Point of No Return):** Persisted after `REQUEST-FAILOVER` and before `FAILOVER-GRANTED`. From this point on, **S** fences reads and writes on the moving slots, hides them from `myslots`, **never cancels**, and retries finalization until **T** commits.
* **`Target COMMIT` (on T):** Persisted upon receiving `FAILOVER-GRANTED` (or `RESOLVE PREPARED`) **before** updating `nodes.conf` or serving. Once `Target COMMIT` is on disk, **T** (or a promoted successor replaying the shared AOF) unconditionally owns the slots, syncs `nodes.conf`, persists `FINISH success`, unhides keys, serves, and broadcasts `PONG`.
* **`Source FINISH success` (on S):** Persisted once **S** observes **T**'s shard owns the moving slots (`nodes.conf` saved first, `FINISH success` fsynced second, old keys deleted last).

![End-to-end primary-only durable handover protocol](images/durable-handover-protocol.jpg)

*Figure 1: End-to-end primary-only durable handover (`PREPARE` → `COMMIT` → `FINISH`).*

### Shard State Machines

```mermaid
flowchart TD
    START(("Start")) --> STREAM["STREAMING<br/>Copy snapshot + live updates"]
    STREAM -- "REQUEST-PAUSE" --> PAUSED["FAILOVER_PAUSED<br/>Pause client writes, send PAUSED"]
    PAUSED -- "Precond fail / timeout" --> FAIL["FAILED<br/>S unpauses and keeps slots"]
    PAUSED -- "REQUEST-FAILOVER" --> PREP["PREPARED (Point of No Return)<br/>1. Fence moving slots & lift node pause<br/>2. Fsync Source PREPARE<br/>3. Omit from myslots, send FAILOVER-GRANTED"]

    BOOT_P(("Restart<br/>Source PREPARE open, slots owned")) --> PREP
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

    PREP -- "FAILOVER-GRANTED" --> COMMIT["COMMITTING (TAKEOVER)<br/>1. Fsync Target COMMIT<br/>2. Claim slots & sync nodes.conf<br/>3. Fsync FINISH success<br/>4. Unhide keys, serve, broadcast PONG"]
    PREP -- "Crash / socket closed" --> REC["RECOVERING_PREPARED<br/>Keep hidden keys safe,<br/>poll S via RESOLVE"]

    BOOT_P(("Restart<br/>Target PREPARE open")) --> REC
    BOOT_C(("Restart<br/>Target COMMIT open")) --> COMMIT

    REC -- "RESOLVE: PREPARED<br/>or same-shard COMMITTED" --> COMMIT
    REC -- "RESOLVE: UNKNOWN<br/>or ABORTED" --> ABORT["ABORT<br/>1. Fsync FINISH failed<br/>2. Delete hidden keys"]
    COMMIT --> DONE["SUCCESS<br/>T owns and serves slots<br/>(PREPARE/COMMIT closed)"]
    ABORT --> FAIL["FAILED<br/>S keeps slots"]
```

*Figure 3: Target (**T**) state machine.*

## 3. Core Safety Rules and Crash Recovery

1. **Forward-only after `Source PREPARE` (Point of No Return).** Once **S** fsyncs `Source PREPARE`, **S** never cancels the migration. It fences reads, writes, active expiry, and eviction on only the moving slots (postponing client commands briefly so healthy cutover wakes them with `-MOVED`, then returning `-TRYAGAIN`), omits the moving slots from `myslots`, and indefinitely retries finalization via `RESOLVE` until **T** commits.
2. **Explicit `Target COMMIT` before serving.** **T** fsyncs `Target COMMIT` before claiming slots in `nodes.conf` or unhiding keys, then syncs `nodes.conf`, fsyncs `FINISH success`, unhides keys, serves, and broadcasts `PONG`. If **T** crashes after `Target COMMIT` and before `FINISH success` (or before `nodes.conf` is persisted), recovery sees the open `Target COMMIT` and unconditionally finishes claiming slots and closing with `FINISH success`—even if **S** is unreachable. Once `FINISH success` is persisted, the job is closed so a later migration (`T → U`) followed by restart will never reclaim moved-away slots.
3. **Strict cleanup and abort persistence ordering.**
   * **Source cleanup:** Save `nodes.conf` first, fsync `FINISH success` second, delete old keys last.
   * **Target abort:** Fsync `FINISH failed` **before** deleting hidden keys, so a crash mid-abort can never leave **T** able to claim a partially deleted slot.
4. **External write/replica pauses.** If an external `PAUSE_ACTION_REPLICA` pause (`CLIENT PAUSE WRITE`, `MFSTART`, `SHUTDOWN`) is active when **T** or **S** needs to propagate `PREPARE`, `COMMIT`, or `FINISH`, the transition defers and retries once the pause lifts.

### Crash Recovery Summary

| Failure scenario | What happens next | Outcome |
| :--- | :--- | :--- |
| **Crash before `Target PREPARE` fsync** | **S** has no receipt and resumes; **T** aborts unclosed `ESTABLISH` and deletes hidden keys. | **S** keeps slots. |
| **S crashes before `Source PREPARE`** (after **T** wrote `Target PREPARE`) | **T** enters `RECOVERING_PREPARED`, sends `RESOLVE` to **S**; **S** owns slots with no `Source PREPARE` and replies `UNKNOWN`; **T** fsyncs `FINISH failed` and deletes hidden keys. | **S** keeps slots. |
| **Crash after `Source PREPARE`, before `Target COMMIT`** | **S** reloads `Source PREPARE` → `PREPARED` (fences slots, replies `PREPARED` to `RESOLVE`). **T** reloads `Target PREPARE` → `RECOVERING_PREPARED` → probes **S**, gets `PREPARED`, executes `Target COMMIT` → `nodes.conf` → `FINISH success` → `PONG`. | **T** owns slots (no re-copy). |
| **T crashes after `Target COMMIT`, before `nodes.conf` / `FINISH success`** | **T** reloads open `Target COMMIT` (no `FINISH`) → unconditionally claims slots in `nodes.conf` (if not already owned), fsyncs `FINISH success`, unhides keys, serves, broadcasts `PONG`. | **T** owns slots (zero data loss). |
| **T crashes after `FINISH success`, before `PONG` leaves** | **T** restarts owning the slots in `nodes.conf` with job closed; broadcasts `PONG` and replies `COMMITTED` to **S**'s `RESOLVE`. | **T** owns slots; **S** cleans up. |
| **S crashes during cleanup** (after `nodes.conf`, before `FINISH success`) | **S** reloads open `Source PREPARE` with slots no longer owned → fsyncs `FINISH success` and deletes leftover keys. | **T** owns slots. |

### Startup AOF / RDB Reconciliation

Handover records replay passively during AOF/RDB load (even if the config was later set to `no`) and reconcile against `nodes.conf` once loading finishes:

* **Open `Source PREPARE`:** If **S** still owns any moving slot, enter `SLOT_EXPORT_PREPARED` (fencing & hiding moving slots and polling **T** via `RESOLVE`); if slots already moved, finish cleanup (`FINISH success` + delete old keys).
* **Open `Target COMMIT` (no `FINISH`):** Unconditionally complete takeover—claim slots in `nodes.conf` if not already owned, fsync `FINISH success`, unhide keys, and broadcast `PONG`.
* **Open `Target PREPARE` (no `COMMIT`, no `FINISH`):** If **T** already owns all moving slots, unhide keys and fsync `FINISH success`; otherwise keep keys hidden and enter `SLOT_IMPORT_RECOVERING_PREPARED` to probe **S** via `RESOLVE`.
* **Closed receipts (`FINISH success` / `FINISH failed`, or `ESTABLISH` only):** Mark closed and purge any leftover keys in unowned moving slots.

## 4. Configuration and Operational Rules

* **Config:** `cluster-slot-migration-durable-handover` (`no | yes`, default **`no`**), mutable at runtime with `CONFIG SET`. Each migration captures its shard's setting at start (`ESTABLISH`).
* **Preconditions (checked on both S and T):**
  * `cluster-slot-migration-durable-handover yes` on both shards
  * Peer advertises `CLUSTER_NODE_DURABLE_HANDOVER_SUPPORTED`
  * `appendonly yes` (`AOF_ON`), **`appendfsync always`**, **`no-appendfsync-on-rewrite no`**, `aof-use-rdb-preamble yes`
  * `cluster_state:ok`
  * Any attached replica advertises `REPLICA_CAPA_DURABLE_HANDOVER` (so replicated `PREPARE`/`COMMIT`/`FINISH` commands are recognized; primary does not wait on replicas)
* **Blocked commands while a durable handover is open on a primary:** `FLUSHALL`/`FLUSHDB`, `MIGRATE`, `CLUSTER FLUSHSLOTS`, `CLUSTER RESET SOFT`, `CLUSTER BUMPEPOCH` (returns `STILL`), overlapping `CLUSTER SETSLOT`/`DELSLOTS`, and changing `appendonly no`, `appendfsync != always`, `no-appendfsync-on-rewrite yes`, or `aof-use-rdb-preamble no`. `CLUSTER CANCELSLOTMIGRATIONS` skips open durable handovers; `CLUSTER RESET HARD` clears them with a warning.
* **Manual failover & full-shard drain:** Graceful manual `CLUSTER FAILOVER` is allowed on stably `PREPARED` **S** and **T** and refused during transitional states. Full-shard drain (`cluster-allow-replica-migration yes`) completes source cleanup before stepping down to a replica.
* **Manual repair (permanent target loss):** Because **S** never cancels after `Source PREPARE`, permanent loss of **T**'s shard leaves moving slots returning `-TRYAGAIN`. After confirming **T**'s shard no longer exists or owns the slots, an operator stops **S**, appends `CLUSTER SYNCSLOTS FINISH STATE failed NAME <job>` (RESP) to **S**'s active incremental AOF, and restarts **S**.

## 5. Cluster-Bus Recovery and Observability

When a primary restarts or loses its `SYNCSLOTS` TCP connection with an open `PREPARE`, it queries the highest-epoch primary of its peer shard via `CLUSTERMSG_TYPE_SLOT_MIGRATION_RESOLVE (12)` (retrying every 1 s) and handles `CLUSTERMSG_TYPE_SLOT_MIGRATION_RESOLVE_REPLY (13)` (both gated by `CLUSTER_NODE_DURABLE_HANDOVER_SUPPORTED`):

| `RESOLVE` Reply | When sent | Caller action |
| :--- | :--- | :--- |
| **`PENDING`** | Responder is loading, in a transitional state, or not primary. | Retry every 1 s. |
| **`PREPARED`** | Sent by **S** in `SLOT_EXPORT_PREPARED`. Acts directly as the failover grant. | **T** executes `Target COMMIT` → `nodes.conf` → `FINISH success` → unhide & broadcast `PONG`. |
| **`COMMITTED (owner, epoch)`** | Sent from `slots[]` when another shard already owns the moving slots (or by **T** with open `Target COMMIT`). | **S** accepts from `target_shard_id` and runs source cleanup. **T** completes takeover if `owner` is its shard, or aborts if a 3rd shard owns them. |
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
  * `COMMIT NAME <job>` (AOF / replication only; marks durable `Target COMMIT`)
  * `FINISH STATE <success|failed> NAME <job> [MESSAGE <msg>]` (existing command)
* **RDB v82:** Bumps `RDB_VERSION` `81 → 82` and adds opcodes `RDB_OPCODE_SLOT_IMPORT_PREPARE (240)` and `RDB_OPCODE_SLOT_EXPORT_PREPARE (241)` so `BGREWRITEAOF` and full sync preserve open `PREPARE` state (`Target COMMIT → nodes.conf → FINISH success` runs synchronously without returning to the event loop, so `COMMIT` never needs a separate RDB opcode); `valkey-check-rdb` validates both.
* **Cluster bus (`src/cluster_legacy.h`):** Adds capability flag `CLUSTER_NODE_DURABLE_HANDOVER_SUPPORTED` and message types `SLOT_MIGRATION_RESOLVE (12)` and `SLOT_MIGRATION_RESOLVE_REPLY (13)`.
