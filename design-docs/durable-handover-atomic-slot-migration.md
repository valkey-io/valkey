# Design Document: Durable Handover for Atomic Slot Migration

> **Status: Work in Progress.** Pending implementation and review.
>
> **Open Questions:**
> * **Gossip + Raft vs. Raft-only (Cluster v2):** Supporting durable handover on gossip adds AOF `PREPARE`/`FINISH` records, RDB v82 opcodes, pure-RESP rewrite support, replica capability checks, downgrade steps, slot hiding in gossip, and `RESOLVE` messages. Alternatively, gossip could stay best-effort while durable handover ships only on Cluster v2 (Raft), keeping only slot fencing and key-durability-before-claim in the common layer. The trade-off is supporting today's gossip and shared-storage deployments before Cluster v2 is GA vs. long-term complexity in the gossip layer.
> * **Recording `owned-slots` in Phase 1:** Phase 1 can record a primary's owned slots in its AOF base RDB (`owned-slots` AUX field) as a foundation for shared-storage failovers and future Raft/AOF recovery, while keeping `nodes.conf` authoritative in standard OSS. Should this land in Phase 1 or wait for a follow-up PR?
> * **Recovering a stuck `Source PREPARE`:** Keep manual AOF editing (Section 4) or add a break-glass admin command for permanent target shard loss?

## 1. Overview and Motivation

Atomic Slot Migration (`CLUSTER MIGRATESLOTS`, see [atomic-slot-migration.md](atomic-slot-migration.md)) moves hash slots from a source primary (**S**) to a target primary (**T**).

Today, the final ownership cutover is not crash-safe:

* **S can forget the handoff.** Because **S** writes nothing to disk when granting takeover, a crash or timeout can make **S** serve slots that **T** already owns (split-brain and lost writes).
* **T has no durable cutover state.** If **T** crashes during cutover, neither shard has durable state to safely finish or abort without risking data loss or double ownership.
* **Stale reads on S.** **S** pauses writes during cutover, but still serves stale reads on moving slots while **T** takes over.

### Proposed Solution (Phase 1: Primary-Only, `appendfsync always`)

This design focuses on a **primary-only** durable handover under `appendfsync always` — enough for same-node restart safety in standard OSS, and full failover safety in **shared-storage deployments** (where each shard's primary writes its AOF to synchronously replicated shared storage and a promoted replica cold-restarts onto that storage).

Add a runtime boolean config **`cluster-slot-migration-durable-handover`** (`no | yes`, default **`no`**):

* **`no` (default):** Existing ASM behavior with zero extra AOF records or behavior changes.
* **`yes`:** Enables a crash-safe two-phase handover persisted to each primary's AOF (and streamed to replicas without blocking on replica ACKs) using `PREPARE` and `FINISH` records fsynced under `appendfsync always`.

### What Phase 1 Does Not Guarantee

Because Phase 1 primaries do not wait for replica ACKs before proceeding, crash-safety holds for restarting the same primary (and for shared-storage cold-restart failovers), not for every separate-disk async failover:

* **T fails over to a replica without `Target PREPARE`:** The promoted replica aborts the import; **S** never cancels, so the moving slots stay fenced until manual repair (no data is lost).
* **S fails over to a replica without `Source PREPARE`:** That replica keeps serving writes on the moving slots, which **T**'s claim later discards if **T**'s claim did not reach the replica before promotion.
* **Takeover epoch:** **T** still takes its takeover `configEpoch` without consensus, the same as existing ASM.

To stay compatible with Cluster v2 (Raft), the design splits into two layers:

* **Shared across cluster protocols (gossip and Raft):** Fencing reads, writes, expiry, and eviction on moving slots on **S** while lifting the node-wide write pause; and ensuring imported keys are fsynced on **T** (and survive restart/promotion while hidden) before **T** claims ownership.
* **Gossip-specific:** Never cancelling after `Source PREPARE` (needed because gossip has no ordered log to serialize a cancel against a takeover; Raft's log orders them, so post-grant cancel is safe there), AOF/RDB `PREPARE`/`FINISH` records, hiding moving slots in gossip messages, checking shard-primary status before recovery, and resolving crash outcomes with `RESOLVE` messages.

### Compatibility with Cluster v2 (Raft)

Because AOF and RDB files are shared across cluster protocols, the new records describe **local shard disk state**, not gossip rules:

* `PREPARE` marks an in-progress handover whose keys are durable on disk and must not be dropped before cluster state is checked.
* `Source FINISH success` and `Target FINISH failed` are written only *after* the active cluster protocol (gossip or Raft) has finalized the outcome.
* Decisions that depend on cluster state—claiming slots, committing vs. aborting open handovers, and cleaning up unresolved jobs—wait until cluster state is loaded and run through the cluster-protocol layer. If Cluster v2 wants AOF load to be completely non-destructive until the Raft log is applied, stale-key cleanup on `FINISH` can move into that same post-load hook without changing the file format.
* `Target FINISH success` precedes the slot claim **only under gossip**; under Raft, the committed Raft log entry is the commit point.

## 2. Handover Protocol

Each step below flushes and fsyncs to the AOF (`appendfsync always`, `no-appendfsync-on-rewrite no`):

1. **`Target PREPARE` (on T):** After **S** pauses writes, all copied keys are already on disk on **T**. **T** fsyncs `Target PREPARE` before asking **S** to grant takeover, keeping imported keys hidden.
2. **`Source PREPARE` (on S — Point of No Return in gossip):** **S** fences the moving slots, lifts the node-wide write pause, fsyncs `Source PREPARE`, hides the moving slots from gossip, and replies `FAILOVER-GRANTED`.
3. **`Target FINISH` → Claim & `nodes.conf` (on T):** **T** fsyncs `FINISH success` to the AOF **first**, then claims the slots (taking a new `configEpoch` unless it already holds the strictly highest one and is not behind `currentEpoch`), saves `nodes.conf`, unhides keys, serves traffic, and broadcasts `PONG`.
4. **`Source FINISH` (on S):** Once **S** learns **T**'s shard owns the slots, **S** saves `nodes.conf` first, fsyncs `FINISH success` second, and deletes old keys last.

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
    Note over T: 1. Fsync Target PREPARE<br/>(AOF + repl stream, no replica wait)

    T->>S: REQUEST-FAILOVER
    Note over S: 2. Fence moving slots, lift node pause,<br/>fsync Source PREPARE (Point of No Return),<br/>hide moving slots from gossip
    S->>T: FAILOVER-GRANTED

    Note over T: 3. Fsync FINISH success (AOF first)<br/>4. Take new configEpoch (if needed), claim slots, save nodes.conf<br/>5. Unhide keys & serve
    T-->>S: PONG (gossip confirms T owns slots)

    Note over S: 6. Save nodes.conf<br/>7. Fsync FINISH success<br/>8. Delete old keys, wake waiting clients (-MOVED)
```

*Figure 1: End-to-end durable handover (on **T**: `PREPARE` → `FINISH` → `nodes.conf`; on **S**: `PREPARE` → `nodes.conf` → `FINISH`).*

### State Machines

```mermaid
flowchart TD
    START(("Start")) --> STREAM["STREAMING<br/>Copy snapshot + live updates"]
    STREAM -- "REQUEST-PAUSE" --> PAUSED["FAILOVER_PAUSED<br/>Pause writes, send PAUSED"]
    PAUSED -- "Precond fail / timeout" --> FAIL["FAILED<br/>S unpauses and keeps slots"]
    PAUSED -- "REQUEST-FAILOVER" --> PREP["PREPARED (Point of No Return)<br/>1. Fence moving slots & lift pause<br/>2. Fsync Source PREPARE<br/>3. Hide slots, send FAILOVER-GRANTED"]

    BOOT_P(("Restart<br/>Source PREPARE open, slots owned")) --> PREP
    PREP -- "Every 1 s while open:<br/>ask T's shard via RESOLVE" --> PREP
    PREP -- "PONG or RESOLVE COMMITTED<br/>(from T's shard or 3rd shard)" --> COMM["Source Cleanup<br/>1. Save nodes.conf<br/>2. Fsync FINISH success<br/>3. Delete old keys, wake clients (-MOVED)"]
    BOOT_C(("Restart<br/>Source PREPARE open, slots gone")) --> COMM
    COMM --> DONE["SUCCESS"]
```

*Figure 2: Source (**S**) state machine.*

```mermaid
flowchart TD
    START(("Start")) --> SNAP["RECEIVING_SNAPSHOT<br/>Hide importing keys"]
    SNAP -- "SNAPSHOT-EOF" --> WAIT_P["WAITING_FOR_PAUSED<br/>Send REQUEST-PAUSE,<br/>wait for PAUSED"]
    WAIT_P -- "PAUSED" --> PREP["PREPARED<br/>1. Fsync Target PREPARE<br/>2. Send REQUEST-FAILOVER<br/>3. Wait for FAILOVER-GRANTED"]

    PREP -- "FAILOVER-GRANTED" --> COMMIT["TAKEOVER<br/>1. Fsync FINISH success (if not in AOF)<br/>2. Claim slots & save nodes.conf (if not owned)<br/>3. Unhide keys, serve, broadcast PONG"]
    PREP -- "Crash / socket closed" --> REC["RECOVERING<br/>Confirm still shard primary,<br/>ask S via RESOLVE"]

    BOOT_P(("Restart<br/>Target PREPARE open,<br/>slots not owned")) --> REC
    BOOT_F(("Restart / Promotion<br/>FINISH success applied,<br/>slots still on S in nodes.conf")) --> REC
    BOOT_C(("Promotion / Restart<br/>Target PREPARE open,<br/>slots already owned in nodes.conf")) --> COMMIT

    REC -- "RESOLVE: PREPARED<br/>or same-shard COMMITTED" --> COMMIT
    REC -- "RESOLVE: UNKNOWN,<br/>ABORTED, or 3rd-shard COMMITTED" --> ABORT["ABORT<br/>1. Fsync FINISH failed<br/>2. Delete imported keys"]
    COMMIT --> DONE["SUCCESS"]
    ABORT --> FAIL["FAILED"]
```

*Figure 3: Target (**T**) state machine.*

## 3. Safety Rules and Crash Recovery

1. **Forward-only after `Source PREPARE` (gossip).** Once **S** fsyncs `Source PREPARE`, **S** never cancels. It blocks reads, writes, expiry, and eviction on moving slots (briefly postponing client commands so normal cutover replies `-MOVED`, then returning `-TRYAGAIN`), hides those slots in gossip, and retries `RESOLVE` until **T**'s shard owns them.
2. **Target writes `FINISH success` before `nodes.conf`.** Writing `FINISH success` first guarantees `nodes.conf` never claims slots ahead of the AOF. In standard OSS, syncing `nodes.conf` first let **T** recover without **S**; the reason for flipping the order is **shared-storage deployments**, where a promoted replica mounts the shard's shared AOF paired with its own local (older) `nodes.conf`—if `nodes.conf` ran ahead of the AOF, a crash before `FINISH` would leave the shared AOF without the commit.
   * **Crash between `FINISH success` and `nodes.conf`:** **T**'s local disk alone cannot prove **T** was not replaced in its shard or that **S** did not lose `Source PREPARE` (e.g., an unfenced source failover) or undergo manual repair. Therefore **T** re-enters recovery (skipping a duplicate `FINISH`), confirms it is still its shard's primary, and asks **S** via `RESOLVE`. *(Trade-off: compared to syncing `nodes.conf` first, a crash in this narrow window requires **S**'s shard to be reachable so **T** can finish claiming.)*
   * **`FINISH failed` after `FINISH success`:** Normally **S** answers `PREPARED` and **T** finishes claiming. If **S** instead answers `ABORTED`, `UNKNOWN`, or `COMMITTED` for a third shard, **T** writes a follow-up `FINISH failed` after its earlier `FINISH success` and deletes the imported keys. On replay, that pair leaves the slots with **S** and deletes the keys.
   * **No reclaim after later moves (`T → U`):** A `FINISH success` import only re-enters recovery if **both** (a) it is the **last AOF record** touching those slots **and** (b) `nodes.conf` gives **none** of those slots to **T** and **all** of them to **S**'s shard. Once **T** claims or later moves the slots to **U**, the job stays closed.
3. **Confirming shard-primary status before target recovery.** Before sending or acting on `RESOLVE`, every recovering import (whether restarted before or after `FINISH success`) waits until:
   * **T** has heard from a **majority of slot-owning primaries** (no timeout), **and**
   * No known primary in **T**'s shard has a **strictly higher** `configEpoch` (no timeout; equal epochs are left to normal collision handling), **and**
   * **T** has heard from every known peer in its own shard, **or** `1 × cluster-node-timeout` has elapsed since the first cluster cron (the timeout applies *only* to waiting on an unresponsive peer in **T**'s own shard).
   * A replica promoted in memory has already been running cluster cron and passes immediately once it has heard from its peers (or is past the timeout).
4. **Cleanup, abort, and pause ordering.** **S** saves `nodes.conf` → fsyncs `FINISH success` → deletes old keys. On abort, **T** fsyncs `FINISH failed` **before** deleting imported keys so a mid-abort crash can never claim partially deleted slots. External write pauses (`CLIENT PAUSE WRITE`, manual failover pause, `SHUTDOWN`) defer `PREPARE`/`FINISH` until the pause ends.

### Crash Recovery Summary

| Failure scenario | What happens next | Outcome |
| :--- | :--- | :--- |
| **Crash before `Target PREPARE`** | **S** has no receipt and resumes; **T** aborts and deletes hidden keys. | **S** keeps slots. |
| **S crashes before `Source PREPARE`** (after `Target PREPARE`) | **T** confirms shard-primary status and sends `RESOLVE`; **S** replies `UNKNOWN`; **T** fsyncs `FINISH failed` and deletes hidden keys. | **S** keeps slots. |
| **Crash after `Source PREPARE`, before `FINISH success` on T** | **S** fences slots and replies `PREPARED`. **T** confirms not replaced → `RESOLVE` (`PREPARED`) → fsyncs `FINISH success` → claims slots & saves `nodes.conf` → unhides & broadcasts `PONG`. | **T** owns slots (no re-copy). |
| **T crashes after `FINISH success`, before `nodes.conf` sync** (or before `PONG` reaches a replica that applied `FINISH success`) | On restart of **T** (or in-memory promotion of a replica that kept the import open after `FINISH success`), keys are visible but not served while slots remain on **S** in `nodes.conf`; the primary confirms it is not replaced and asks **S** via `RESOLVE`. On `PREPARED` / same-shard `COMMITTED`: takes a new `configEpoch` (if needed), claims slots, saves `nodes.conf`, broadcasts `PONG`. On `ABORTED` / `UNKNOWN` / 3rd-shard `COMMITTED`: fsyncs `FINISH failed` and **deletes the imported keys**. | **T** (or promoted replica) owns slots with all keys intact; aborts cleanly if **S** rejects. |
| **T crashes after `nodes.conf` sync, before `PONG` leaves** | **T** restarts owning the slots in `nodes.conf` with job closed; broadcasts `PONG` and replies `COMMITTED` to **S**. | **T** owns slots; **S** cleans up. |
| **S crashes during cleanup** (after `nodes.conf`, before `FINISH success`) | **S** reloads open `Source PREPARE` with slots no longer owned → fsyncs `FINISH success` and deletes leftover keys. | **T** owns slots. |

### Startup and Promotion Reconciliation

AOF/RDB handover records replay passively on load (even if the config was later turned off) and reconcile against `nodes.conf` once loading finishes:

* **Open `Source PREPARE`:** Run source cleanup **only** if another shard already owns all moving slots. Otherwise claim any moving slot that is unassigned or owned by **S**'s shard, fence & hide the slots, and poll **T** via `RESOLVE`.
* **Open `Target PREPARE` (no `FINISH`):** If **T** already owns all moving slots in `nodes.conf` (for example, a replica promoted after missing `Target FINISH` but learning ownership from gossip/election), fsync `FINISH success`, unhide keys, and broadcast `PONG`. Otherwise keep keys hidden and enter recovery (`RESOLVE`).
* **Closed receipts, replica tracking, and stale keys:** A replica that receives or reloads `FINISH success` while its shard does not yet own the moving slots keeps the import open until gossip reflects the claim (or a later overlapping `PREPARE` arrives), so an in-memory promotion enters recovery (`RESOLVE`) instead of deleting the imported keys. Closed jobs are skipped **except** an unclaimed `FINISH success` import meeting the Rule 2 condition above. Unclosed pre-`PREPARE` `ESTABLISH` jobs are aborted. Replaying export `FINISH success` or import `FINISH failed` deletes that job's stale keys (skipping any slot owned by a later open import), and startup unowned-slot cleanup likewise preserves slots belonging to open imports.
* **`owned-slots` in the AOF base RDB (Open Question 2):** Written only when `cluster-slot-migration-durable-handover yes` (when `no`, the AOF is unchanged), strictly on primaries and only in the AOF RDB preamble (never on replication streams, backups, or replicas), formatted as comma-separated slot ranges like `0-5460,6000-6099` (or empty string `""` for no slots). On load, `FINISH` deltas update this slot set only on top of a base file that carries `owned-slots` (import `FINISH success` adds; export `FINISH success` and a follow-up import `FINISH failed` remove). In standard OSS, `nodes.conf` stays authoritative; differences are logged, and a background `BGREWRITEAOF` to stamp `owned-slots` is scheduled only if `aof-use-rdb-preamble` is `yes` at startup.

## 4. Configuration and Operational Rules

* **Config:** `cluster-slot-migration-durable-handover` (`no | yes`, default **`no`**), runtime-mutable. Each migration captures its setting at `ESTABLISH`.
* **Preconditions** (checked on both **S** and **T** at start and right before `Target PREPARE` / `Source PREPARE`; not checked post-`PREPARE` so recovery always finishes even during temporary `cluster_state:fail`):
  * `cluster-slot-migration-durable-handover yes` on both shards, and peer advertises durable-handover support
  * `appendonly yes`, **`appendfsync always`**, **`no-appendfsync-on-rewrite no`**
  * `cluster_state:ok`
  * All attached replicas advertise durable-handover capability (so they understand replicated `PREPARE`/`FINISH`; primaries do not wait for replica ACKs). Replicas without this capability are refused while a handover is open, and receive a full sync while the replication backlog still holds handover records.
  * Right before `Source PREPARE`, **S** also re-checks that it still owns all moving slots and that **T** is still the unique healthy highest-epoch primary of **T**'s shard.
* **Blocked while a handover is open on a primary:** `FLUSHALL`/`FLUSHDB`, `MIGRATE`, `CLUSTER FLUSHSLOTS`, `CLUSTER RESET SOFT`, `CLUSTER BUMPEPOCH` (returns `STILL`), automatic `configEpoch` collision handling, overlapping `CLUSTER SETSLOT`/`DELSLOTS`, and disabling `appendonly`, `appendfsync always`, or `no-appendfsync-on-rewrite no`. `CLUSTER CANCELSLOTMIGRATIONS` skips open durable handovers; `CLUSTER RESET HARD` clears them with a warning.
* **Manual failover and shard drain:** Allowed while **S** or **T** is stably `PREPARED`; blocked during transitional states. On replica promotion, open durable imports are preserved rather than failed and enter recovery (or finish `FINISH success` if the promoted primary already owns the slots). Full-shard drain finishes source cleanup before stepping down to a replica.
* **Manual repair (permanent target shard loss in gossip):** After confirming **T**'s shard is gone and does not own the slots, stop **S**, append `CLUSTER SYNCSLOTS FINISH STATE failed NAME <job>` to **S**'s active incremental AOF, and restart **S**.

## 5. `RESOLVE` Protocol and Observability

When a primary restarts or loses its migration TCP socket with an open `PREPARE` (or unclaimed `Target FINISH success`), it polls the highest-epoch primary of the peer shard every 1 s with `SLOT_MIGRATION_RESOLVE (12)` and handles `SLOT_MIGRATION_RESOLVE_REPLY (13)` (both gated by the peer's durable-handover capability flag):

| `RESOLVE` Reply | When sent | Caller action |
| :--- | :--- | :--- |
| **`PENDING`** | Responder is loading, mid-transition, or not primary. | Retry every 1 s. |
| **`PREPARED`** | Sent by **S** while in `PREPARED`, only to the unique healthy highest-epoch primary of **T**'s shard. Acts as the takeover grant. | **T** fsyncs `FINISH success` (if not in AOF) → claims slots & saves `nodes.conf` → unhides & broadcasts `PONG`. |
| **`COMMITTED (owner, epoch)`** | Another shard already owns the moving slots. | **S** runs source cleanup if `owner` is in **T**'s shard. **T** ignores the reply if `owner` is another primary of **T**'s shard with a strictly higher `configEpoch` (waits to step down); otherwise finishes takeover if `owner` is in **T**'s shard, or aborts (fsyncs `FINISH failed` and deletes imported keys) if a 3rd shard owns them. |
| **`ABORTED`** | Job is explicitly `FAILED`. | **T** fsyncs `FINISH failed` and deletes imported keys. (**S** ignores after `Source PREPARE`.) |
| **`UNKNOWN`** | Job unknown on **S** and slots have not moved. | **T** (once socket is closed) fsyncs `FINISH failed` and deletes imported keys. (**S** stays `PREPARED`.) |

### Observability

* `CLUSTER GETSLOTMIGRATIONS`: adds `prepared`, `recovering-prepared`, `committing`, `durable_handover`, `prepared_since`, and `resolve_attempts`.
* `INFO cluster`: adds `cluster_slot_migrations_source_prepared`, `cluster_slot_migrations_target_prepared`, and (if enabled) `cluster_aof_owned_slots_recorded`.

## 6. Compatibility and Format Changes

* **Rolling upgrade:** Upgrade all nodes with `cluster-slot-migration-durable-handover no` (upgraded nodes already advertise the cluster-bus and replica capability flags), then enable it at runtime without reconnecting replicas.
* **Downgrade (RDB `81 → 82`):** Set the config to `no` everywhere and let open handovers finish. Then downgrade via older replicas (which automatically receive RDB 81), or run `BGREWRITEAOF`/`BGSAVE` to strip handover opcodes and boot the older binary once with `rdb-version-check relaxed`.

### Protocol Additions

* **Migration & AOF / replication commands (`CLUSTER SYNCSLOTS`):**
  * `ESTABLISH ... [DURABLE-HANDOVER SOURCESHARD <shard-id>]`
  * `PREPARE ROLE <TARGET|SOURCE> NAME <job> SOURCE <S-id> SOURCESHARD <S-shard-id> TARGET <T-id> TARGETSHARD <T-shard-id> SLOTSRANGE <s1 e1 ...>`
  * `FAILOVER-REJECTED` (migration socket control message sent by **S** when a pre-`Source PREPARE` check fails)
  * `FINISH STATE <success|failed> NAME <job> [MESSAGE <msg>]`
* **RDB v82 & pure-RESP AOF rewrites:** Adds RDB opcodes `240` (import `PREPARE`) and `241` (export `PREPARE`), validated by `valkey-check-rdb` and negotiated automatically for replicas advertising durable-handover support. When enabled, primaries also write `owned-slots` (`0-5460,6000-6099`, or `""` for no slots) in the AOF RDB preamble only. Pure-RESP AOF rewrites (`aof-use-rdb-preamble no`) emit `CLUSTER SYNCSLOTS PREPARE` alongside `ESTABLISH`.
* **Cluster bus:** Adds the durable-handover capability flag on **bit 15** (the last free bit of the 16-bit node flags field) plus `SLOT_MIGRATION_RESOLVE (12)` and `SLOT_MIGRATION_RESOLVE_REPLY (13)`.
