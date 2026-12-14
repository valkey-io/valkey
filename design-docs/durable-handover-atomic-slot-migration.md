# Design Document: Durable Handover for Atomic Slot Migration

> **Status: Work in Progress.** This design document is pending implementation and review.
>
> **Open Questions:**
> * Whether manual recovery of a stuck `Source PREPARE` (e.g., after permanent target disk loss or target failover in `primary` mode) should remain an AOF-edit procedure (Section 4) or also expose an explicit break-glass admin subcommand that appends `FINISH failed` and bumps `configEpoch` above `claim_epoch`.
> * Whether `CLUSTERMSG_EXT_TYPE_HIDDEN_SLOTS` should always carry the optional `claim_epoch` floor for third-party claim filtering.

## 1. Overview and Motivation

Atomic Slot Migration (`CLUSTER MIGRATESLOTS`, see [atomic-slot-migration.md](atomic-slot-migration.md)) moves hash slots from a source primary (**S**) to a target primary (**T**). Their replicas (or promoted replicas) are written **S'** and **T'**.

Today, the final ownership handover is not crash-safe for three reasons:

* **S can forget it handed off the slots.** **S** persists nothing when granting failover. If **S** restarts or times out, it can resume serving slots that **T** already owns, causing split-brain and lost writes.
* **T can claim slots before keys reach disk (Issue `#5402`).** Under `appendfsync everysec` (or `no-appendfsync-on-rewrite yes`), **T** can claim ownership while copied keys are still unfsynced. If **S** deletes its copy and **T** loses power, **T** reboots owning empty slots.
* **Stale reads during handover.** **S** pauses writes during cutover, but **S** and its `READONLY` replicas can still serve stale reads after **T** accepts newer writes.

### Proposed Solution

A single runtime config, **`cluster-slot-migration-durable-handover`** (`no | primary | replica-applied | replica-fsynced`, default **`no`**), controls durable handover:

1. **Default (`no`) — pure legacy ASM:** Keeps the existing atomic slot migration flow unchanged (no extra AOF `fsync` waits or handover receipts).
2. **Opt-in durable handover (`primary | replica-applied | replica-fsynced`):** Fixes `#5402` by waiting for **T**'s local AOF `fsync` to cover all copied bulk and tail keys before handover, and writes durable `PREPARE` receipts to the AOF on both shards before ownership moves. Once **S** persists `Source PREPARE` with a reserved `claim_epoch` and discloses `FAILOVER-GRANTED`, the handover is **forward-only**: neither shard forgets the handover across crashes, restarts, or failovers, and a crashed **T** finishes without re-copying data.

### Non-Goals

* **Arbitrary network partitions and global `configEpoch` consensus:** Valkey Cluster uses asynchronous gossip without consensus; minority partitions are mitigated via `CLUSTER_OK` checks and pre-disclosure cancel (Section 3, Rule 5). Similarly, `claim_epoch` is reserved by raising **S**'s `currentEpoch` without a cluster-wide vote: it avoids a direct **T** vs. **T'** epoch tie, but does not prevent an unrelated third primary from concurrently taking the same epoch number and triggering upstream `configEpoch` collision resolution if a returning **T** hears that primary before **T'**.
* **Quorum-level stale-replica prevention:** In `replica-applied` and `replica-fsynced`, **S** waits for all known promotable replicas to persist `Source PREPARE` before granting, covering automatic failovers. This does not cover `primary` mode, `CLUSTER FAILOVER FORCE`/`TAKEOVER`, or un-synced newly joined replicas.
* **Client-write durability under `appendfsync no`:** Rejected on primaries in durable mode, and on replicas in `replica-fsynced`.
* **Cluster v2 or PacificA:** Targets legacy cluster gossip (`src/cluster_legacy.c`), while keeping AOF/RDB records compatible with future replication-layer durability.

## 2. Handover Protocol

Durable handover uses two AOF receipts between **S** and **T**:

* **`Target PREPARE` (on T):** Records that all copied keys are durably on disk. **T** keeps them hidden and never deletes them unless **S** confirms the handover did not prepare.
* **`Source PREPARE` (on S):** Records that **S** is handing the slots to **T** at a reserved `claim_epoch` while blocking reads and writes on them. Once **S** persists `Source PREPARE` and **discloses** `FAILOVER-GRANTED` to **T** (Step 9, the **Point of No Return**), the handover is **forward-only**.

![End-to-end durable handover protocol](images/durable-handover-protocol.jpg)

*Figure 1: End-to-end durable handover. Replica waits use `REPLCONF GETACK *` in `replica-applied`, `REPLCONF GETACK FSYNC` in `replica-fsynced`, and are skipped in `primary`.*

### Protocol Phases

1. **Bulk copy & durability flush (Steps 1–3):** Both shards validate preconditions and capture their local mode. After `SNAPSHOT-EOF`, **T** flushes the bulk snapshot to disk (and awaited replicas per mode) *before* pausing **S**, so large migrations do not risk timing out **S**'s write pause.
2. **Pause S & persist `Target PREPARE` (Steps 4–6):** **S** pauses client writes while keeping replication flowing, then sends `PAUSED`. **T** acquires its handover lock, writes `Target PREPARE`, and waits for one flush covering both tail keys and `Target PREPARE`. Once durable and `CLUSTER_OK`, **T** sends `REQUEST-FAILOVER`.
3. **Reserve `claim_epoch`, persist `Source PREPARE` & disclose (Steps 7–9):** **S** re-validates preconditions, lifts its node-wide pause, and postpones reads/writes on only the moving slots (waking healthy clients with `-MOVED`, or returning `-TRYAGAIN` once the postpone window expires or on `READONLY` replicas **S'**). **S** reserves `claim_epoch` above all known epochs, raises its own `currentEpoch` to match (propagating it via `PONG` and `Source PREPARE`), writes `Source PREPARE`, and waits for disk and awaited replicas. Once durable, **S** hides the moving slots from `myslots`, advertises them via `HIDDEN_SLOTS`, and discloses `FAILOVER-GRANTED` (carrying `claim_epoch`). Answering `RESOLVE` with `PREPARED` is also disclosure.
4. **Target claim & source cleanup (Steps 10–12):** Because **T** already synced all keys and `Target PREPARE`, **T / T'** claims immediately with no extra blocking AOF `fsync`. The exact receipt-named **T** adopts `claim_epoch` on every path (including restart), while a promoted **T'** (having learned `claim_epoch` from cluster gossip) claims strictly above `claim_epoch`, avoiding a direct **T / T'** epoch tie (see Non-Goals for unrelated third-party epoch collisions). **T / T'** syncs `nodes.conf`, unhides the keys, writes `FINISH success`, unlocks, and broadcasts `PONG`. Once **S / S'** observes a valid claim (`epoch >= claim_epoch` from **T**'s shard, or a 3rd-shard takeover via gossip), **S** runs Step 12 in order: save `nodes.conf`, fsync `FINISH success`, delete old keys, redirect clients (`-MOVED`), and unlock.

### Shard State Machines

```mermaid
flowchart TD
    START(("Start")) --> STREAM["STREAMING<br/>Copy snapshot + live updates"]
    STREAM -- "REQUEST-PAUSE" --> PAUSED["FAILOVER_PAUSED<br/>Pause client writes only<br/>(replication stays open)"]
    PAUSED -- "Precond fail / timeout" --> FAIL["FAILED<br/>Flush FAILOVER-REJECTED,<br/>S unpauses and keeps slots"]
    PAUSED -- "REQUEST-FAILOVER" --> WAIT_P["WAIT_PREPARE_DURABLE<br/>Reserve claim_epoch, write PREPARE,<br/>lift node pause, block moving slots"]

    WAIT_P -- "Replica S' lost / timeout<br/>(Rule 5: mark PREPARE failed)" --> ABORT_PRE["ABORTING_PRE_DISCLOSURE<br/>Fsync FINISH failed first,<br/>then flush FAILOVER-REJECTED"]
    ABORT_PRE -- "Replica or T ACK" --> FAIL

    WAIT_P -- "S disk + all awaited S' ACK<br/>(Point of No Return)" --> PREP["PREPARED<br/>Hide slots + advertise HIDDEN_SLOTS +<br/>send FAILOVER-GRANTED (claim_epoch)"]
    BOOT_P(("Restart / S' failover<br/>PREPARE open, slots owned")) --> PREP

    PREP -- "Target claim >= claim_epoch<br/>or 3rd-shard gossip" --> COMM["COMMITTING<br/>1. Sync nodes.conf<br/>2. Fsync FINISH success<br/>3. Delete old keys"]
    BOOT_C(("Restart<br/>PREPARE open, slots gone")) --> COMM

    COMM -- "Wake clients (-MOVED)" --> DONE["SUCCESS<br/>Handover complete"]
```

*Figure 2: Source shard (**S / S'**) state machine.*

```mermaid
flowchart TD
    START(("Start")) --> SNAP["RECEIVING_SNAPSHOT<br/>Hide importing keys"]
    SNAP -- "SNAPSHOT-EOF" --> BULK["WAIT_BULK_DURABLE<br/>Flush snapshot (#5402 fix)<br/>S is NOT paused yet"]
    BULK -- "REQUEST-PAUSE" --> WAIT_P["WAITING_FOR_PAUSED<br/>Wait for PAUSED from S"]
    WAIT_P -- "PAUSED" --> WAIT_PREP["WAIT_PREPARE_DURABLE<br/>Write + fsync PREPARE<br/>(+ awaited T' per mode)"]

    WAIT_PREP -- "Error / disconnect" --> ABORT["IMPORT_ABORTING<br/>1. Fsync FINISH failed<br/>2. Delete hidden keys"]
    WAIT_PREP -- "REQUEST-FAILOVER" --> PREP["PREPARED<br/>Keys + PREPARE on disk"]

    PREP -- "FAILOVER-GRANTED<br/>(claim_epoch)" --> TAKE["FAILOVER_GRANTED (TAKEOVER)<br/>T adopts claim_epoch / T' > claim_epoch,<br/>sync nodes.conf, unhide, write FINISH success,<br/>broadcast PONG"]
    PREP -- "FAILOVER-REJECTED" --> ABORT
    PREP -- "Crash / T' failover" --> REC["RECOVERING_PREPARED<br/>Keep hidden keys safe,<br/>advertise HIDDEN_SLOTS, send RESOLVE"]

    TAKE -- "Normal finish" --> DONE["SUCCESS<br/>T owns and serves slots<br/>(PREPARE closed)"]
    TAKE -- "Crash before PONG<br/>(Rule 2 on T')" --> REC

    BOOT_P(("Restart / T' failover<br/>PREPARE open, slots on S")) --> REC
    REC -- "RESOLVE: PREPARED (claim_epoch)<br/>or same-shard COMMITTED" --> TAKE
    REC -- "RESOLVE: ABORTED<br/>or UNKNOWN" --> ABORT
    ABORT --> FAIL["FAILED<br/>S keeps slots"]
```

*Figure 3: Target shard (**T / T'**) state machine.*

## 3. Core Safety Rules and Crash Recovery

Valkey persists keys and `PREPARE` receipts in the **AOF**, and slot ownership in **`nodes.conf`**. Five rules keep them consistent across crashes, restarts, and failovers:

1. **Strict commit and abort persistence ordering.**
   On source cleanup (`COMMITTING`), save `nodes.conf` first, fsync `FINISH success` second, and delete old keys last so a crash never leaves unowned slots open or owned slots empty. On target abort (`IMPORT_ABORTING`), fsync `FINISH failed` *before* deleting hidden keys so a crash mid-abort can never leave **T / T'** able to claim a partially deleted slot.
2. **Replicas gate `FINISH success` closure on topology + `nodes.conf` save.**
   Replication can deliver `FINISH success` before the cluster-bus `PONG` arrives or `nodes.conf` finishes saving. A replica closes an open `PREPARE` on `FINISH success` only after its local slot map confirms ownership moved *and* `nodes.conf` is saved—so if **T** crashes before `PONG` leaves, promoted **T'** keeps `Target PREPARE` open, preserves the keys, and completes the claim via `RESOLVE`.
3. **One active handover per node.**
   A node holds at most one handover lock across export and import. Concurrent `X ↔ Y` swaps break symmetry by letting the smaller `source_node_id` proceed first.
4. **Fresh-`PONG` boot guard and `HIDDEN_SLOTS`-scoped same-shard demotion.**
   * **Fresh-`PONG` guard:** On boot, a node with no record of a job replies `PENDING` (never `UNKNOWN`) to `RESOLVE` until it receives direct `PONG`s from a majority of voting primaries (~100 ms); a restarting **T** likewise waits before probing **S**.
   * **Scoped demotion via `HIDDEN_SLOTS`:** While a primary holds an open handover whose slots it is not claiming in `myslots` (**S / S'** in `PREPARED`, or promoted **T'** before takeover), it advertises those slots in a bounded `PING`/`PONG` `HIDDEN_SLOTS` extension (with `claim_epoch` on the source). Same-shard demotion transfers only those advertised hidden slots (including via same-shard relayed `UPDATE` across a one-sided partition) so a returning lower-epoch old primary demotes cleanly even without AOF. Primaries advertising no `HIDDEN_SLOTS` (including mode `no` and `primary`-mode **T'** without a receipt) preserve upstream behavior with zero extra `UPDATE` traffic.
   * **Demotion state preservation:** A demoted primary keeps an open `PREPARE` as replica-side tracking across partial resync—unless `FINISH` was already written before demotion, in which case the job closes immediately.
5. **Never skip an awaited replica; cancel cleanly before disclosure.**
   In `replica-applied` / `replica-fsynced`, if an awaited replica drops, `CLUSTER_OK` is lost, or timeout expires before disclosure, **S** enters `ABORTING_PRE_DISCLOSURE`: it fsyncs `FINISH failed` first, only then flushes `FAILOVER-REJECTED`, replies `ABORTED` to `RESOLVE`, and unblocks once local `FINISH failed` is durable and either awaited replicas or **T** acknowledge cleanup. (This unblock wait does not survive a restart of **S**; a restarted **S** with `PREPARE + FINISH failed` serves immediately.)

### Crash Recovery Summary

| Failure scenario | What happens next | Outcome |
| :--- | :--- | :--- |
| **Crash before `REQUEST-FAILOVER`**, or **S rejects pre-`PREPARE`** | **S** flushes `FAILOVER-REJECTED` and unpauses; **T** fsyncs `FINISH failed`, deletes hidden keys, unlocks. | **S** keeps slots. |
| **S crashes before `Source PREPARE`** (after **T** wrote `Target PREPARE`) | Restarted **S** waits for majority fresh `PONG`s, sees slots owned with no `Source PREPARE`, replies `UNKNOWN`; **T** aborts and deletes hidden keys. | **S** keeps slots. |
| **Awaited replica lost in `WAIT_PREPARE_DURABLE`** (before disclosure) | **S** runs pre-disclosure cancel (Rule 5): fsyncs `FINISH failed`, flushes `FAILOVER-REJECTED`, replies `ABORTED`. | **S** keeps slots. |
| **T crashes after `Target PREPARE`** while **S** is `Source PREPARED` | **T** (at `claim_epoch`) or promoted **T'** (`> claim_epoch`) preserves hidden keys, probes **S** via `RESOLVE`, receives `PREPARED`, claims slots, broadcasts `PONG`. | **T / T'** owns slots (no re-copy). |
| **T crashes after `FINISH success`, before `PONG` reaches T'** | **T'** holds `Target PREPARE` open (Rule 2), preserves keys, advertises `HIDDEN_SLOTS` (demoting any returning old **T**), resolves `PREPARED`, and claims at `> claim_epoch`. | **T'** owns slots (migrated keys preserved; no **T / T'** epoch tie). |
| **S dies after `Source PREPARE` (`S'` promotes), then old S restarts** | **S'** promotes (`> claim_epoch`), hides moving slots, advertises `HIDDEN_SLOTS`. Old **S** replies `PENDING` until majority fresh `PONG`s, then demotes to a replica of **S'**. | Single primary **S'**; **T** finishes cleanly. |
| **S crashes during cleanup** (after `nodes.conf`, before `FINISH`) | Restarted **S** enters `COMMITTING`, fsyncs `FINISH success`, deletes old keys. | **T** owns slots. |

### Startup AOF / RDB Reconciliation

Handover records replay passively during load (even if durable handover was later set to `no`), raising `currentEpoch` to at least `claim_epoch` on `Source PREPARE`, and reconcile against `nodes.conf`:

* **Open `Source PREPARE`:** If **S** still owns the slots, re-enter `PREPARED` (hiding/blocking slots and answering `RESOLVE`); if slots already moved, enter `COMMITTING` to finish cleanup.
* **Open `Target PREPARE`:** If **T** already owns all moving slots, unhide keys immediately and emit `FINISH success` if missing; otherwise preserve hidden keys and enter `RECOVERING_PREPARED` to probe **S** via `RESOLVE`.
* **Closed receipts (`FINISH success` / `FINISH failed`, or `ESTABLISH` only):** Mark closed and purge any leftover keys in unowned moving slots (if `Source PREPARE + FINISH success` still owns slots in `nodes.conf`, hold `PREPARED` until gossip catches up).

## 4. Configuration and Operational Rules

One runtime-mutable config—**`cluster-slot-migration-durable-handover`** (default **`no`**)—controls durability; each migration captures its shard's local mode at start.

| Mode | Primary disk wait | Awaited replica wait | Replica AOF required | Stale `READONLY` reads on S' | Replica `appendonly no` | Typical deployment |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **`no`** *(default)* | No | No | No | Allowed (legacy) | Allowed | Pure legacy ASM (unchanged) |
| **`primary`** | Yes (`#5402` + `PREPARE`) | No | No | Normal async lag | **Allowed** | Shared replicated storage or primary-only AOF |
| **`replica-applied`** | Yes (`#5402` + `PREPARE`) | RAM applied (`GETACK *`) | No | **Blocked (`-TRYAGAIN`)** | **Allowed** | Shared storage needing no stale replica reads |
| **`replica-fsynced`** | Yes (`#5402` + `PREPARE`) | Disk fsynced (`GETACK FSYNC`) | **Yes** (`appendfsync != no`) | **Blocked (`-TRYAGAIN`)** | **Refused** while open | Local-disk clusters (full failover safety) |

> **Note:** On local disks without shared storage, use **`replica-fsynced`** for mid-handover failover safety; `primary` and `replica-applied` protect primary restarts only.

### Guardrails and Manual Repair

* **Preconditions:** Durable handover enabled on both shards, target advertises durable-handover bus support, `AOF_ON`, `appendfsync != no`, `aof-use-rdb-preamble yes`, and `CLUSTER_OK`. In `replica-applied` / `replica-fsynced`, every promotable cluster replica (`!NOFAILOVER`) and attached replica must be `ONLINE` and advertise the required durability capabilities (plus active AOF fsync in `replica-fsynced`).
* **Blocked commands while `PREPARE` is open:** `FLUSHALL`/`FLUSHDB`, `MIGRATE`, `CLUSTER FLUSHSLOTS`, `CLUSTER RESET SOFT`, `CLUSTER BUMPEPOCH` (no-op `STILL`), overlapping `CLUSTER SETSLOT`/`DELSLOTS`, and disabling AOF/`fsync`/RDB-preamble (always on primaries; on replicas in `replica-fsynced`). `CLUSTER CANCELSLOTMIGRATIONS` skips open prepared jobs; `CLUSTER RESET HARD` clears them with a warning.
* **Manual failover & external pauses:** Graceful/shutdown manual `CLUSTER FAILOVER` is refused during transitional states and allowed on stably `PREPARED` **S/S'** and **T/T'** (`FORCE` promotes directly on the replica). Durable handover defers `PREPARE`/`FINISH` propagation while an external write/replica pause (`CLIENT PAUSE WRITE`, `MFSTART`, `SHUTDOWN`) is active, and full-shard drain completes Step 12 before stepping down to a replica.
* **Consistency-first trade-off & manual repair:** After disclosure, if the target shard disappears, moving slots return `-TRYAGAIN` until the target recovers—unless the exact receipt-named **T** is still the unique healthy primary of `target_shard_id` and explicitly replies `ABORTED`, in which case **S** aborts and resumes serving. In `primary` mode (if **T'** promoted without `Target PREPARE`) or permanent target disk loss, an operator confirms **T**'s shard does not hold the slots and recovers **S** by: (1) preventing source failover while **S** is stopped, (2) appending `CLUSTER SYNCSLOTS FINISH STATE failed NAME <job>` to **S**'s active incremental AOF, and (3) restarting **S** and running `CLUSTER BUMPEPOCH` so **S** sits strictly above `claim_epoch`.

## 5. Cluster-Bus Recovery and Observability

Because Valkey Cluster has no central coordinator, a node that restarts, fails over, or loses the `SYNCSLOTS` TCP socket with an open `PREPARE` queries the highest-epoch primary of its peer shard over the cluster bus (`SLOT_MIGRATION_RESOLVE`, retrying every 1 s). Bus types `12` and `13` are gated by a cluster node capability flag so older nodes never receive unsupported packets.

| `RESOLVE` Reply | When sent | Caller action |
| :--- | :--- | :--- |
| **`PENDING`** | Responder is loading, booting without majority fresh `PONG`s, in a transitional state, or demoted to a replica. | Keep retrying every 1 s. |
| **`PREPARED (claim_epoch)`** | Sent by **S / S'** in `PREPARED`. Acts directly as the failover grant. | Exact receipt **T** adopts `claim_epoch`; successor **T'** ensures `configEpoch > claim_epoch`, claims slots, unhides keys, writes `FINISH success`, broadcasts `PONG`. |
| **`COMMITTED (owner, epoch)`** | Sent from `slots[]` when another shard already owns the moving slots. | **S / S'** accepts from `target_shard_id` with `epoch >= claim_epoch` and runs Step 12. **T / T'** claims (`> epoch`) if `owner` is its shard, or aborts if a 3rd shard owns them. |
| **`ABORTED`** | Sent when `job` failed or **S** is in `ABORTING_PRE_DISCLOSURE` after local `FINISH failed` fsync. | **S → T**: **T / T'** fsyncs `FINISH failed` and deletes hidden keys. Exact receipt **T → S** (unique healthy target primary): **S** fsyncs `FINISH failed`, unhides slots, resumes serving. |
| **`UNKNOWN`** | Job unknown and slots not moved (only after majority fresh `PONG`s). | **S → T** (socket closed): **T / T'** aborts and deletes hidden keys. **T → S**: **S** stays `PREPARED`. |

### Observability

* `CLUSTER GETSLOTMIGRATIONS` adds handover state, active `durable_handover` mode, `waiting_on_replicas`, `prepared_since`, and `resolve_attempts`.
* `INFO cluster` adds `cluster_slot_migrations_source_prepared` and `cluster_slot_migrations_target_prepared`.

## 6. Compatibility, Upgrade, and Protocol Summary

* **Rolling upgrade:** Upgrade all nodes with `cluster-slot-migration-durable-handover no` (pure legacy ASM), verify AOF settings, then enable the desired mode cluster-wide. Upgraded nodes passively advertise replication/cluster-bus capability flags in mode `no` (never emitting `HIDDEN_SLOTS` while mode is `no`), allowing runtime toggling without reconnecting replicas. Replicas lacking durable-handover support fail preconditions, are rejected while a handover is open, and fall back to full sync if their partial-resync offset precedes any durable handover record still in the backlog.
* **Downgrade (RDB `81 → 82`):** Upgraded nodes write `VALKEY082` headers (AOF base, `dump.rdb`, `DUMP`). First set `cluster-slot-migration-durable-handover no` everywhere and wait for zero open jobs, then either:
  1. **Replica-based rolling downgrade (stays `rdb-version-check strict`):** Attach previous-version replicas (which automatically receive `VALKEY081` over diskless sync via `RDB_VERSION_MAP`), fail over to them, and retire newer nodes.
  2. **In-place downgrade (`rdb-version-check relaxed`):** Run `BGREWRITEAOF` / `BGSAVE` to strip `PREPARE` records and opcodes `240`/`241`, boot the older binary once with `rdb-version-check relaxed`, rewrite base/RDB files as `VALKEY081`, then restore `strict`.

### Protocol Additions

* **Commands (`CLUSTER SYNCSLOTS`):**
  * `ESTABLISH ... [DURABLE-HANDOVER SOURCESHARD <shard-id>]`
  * `PREPARE ROLE <TARGET|SOURCE> NAME <job> SOURCE <S-id> SOURCESHARD <S-shard-id> TARGET <T-id> TARGETSHARD <T-shard-id> [CLAIMEPOCH <epoch>] SLOTSRANGE <s1 e1 ...>` (AOF/replication only; `CLAIMEPOCH` on `ROLE SOURCE`)
  * `FAILOVER-GRANTED [CLAIMEPOCH <epoch>]` (`CLAIMEPOCH` in durable mode; plain form preserved in mode `no`)
  * `FINISH STATE <success|failed> NAME <job> [MESSAGE <msg>]`
* **RDB v82:** Bumps `RDB_VERSION` `81 → 82` and adds mandatory opcodes `RDB_OPCODE_SLOT_IMPORT_PREPARE (240)` and `RDB_OPCODE_SLOT_EXPORT_PREPARE (241)` (including `claim_epoch`) so `BGREWRITEAOF` and replica full sync preserve open `PREPARE` state; `valkey-check-rdb` validates both.
* **Cluster bus (`src/cluster_legacy.h`):** Adds capability flag `CLUSTER_NODE_DURABLE_HANDOVER_SUPPORTED`, message types `SLOT_MIGRATION_RESOLVE (12)` and `SLOT_MIGRATION_RESOLVE_REPLY (13)`, and bounded `PING`/`PONG` TLV extension `CLUSTERMSG_EXT_TYPE_HIDDEN_SLOTS` (range list or 2 KB bitmap, plus `claim_epoch`). See `src/cluster_legacy.h` and `src/cluster_migrateslots.c` for wire layouts and state-machine details.

## 7. References

* **Base ASM Design:** [atomic-slot-migration.md](atomic-slot-migration.md)
* **Issue:** [Issue #5402](https://github.com/valkey-io/valkey/issues/5402)
* **Implementation & Tests:** `src/cluster_migrateslots.c`, `src/cluster_legacy.c`, `src/replication.c`, `src/rdb.c`, and `tests/unit/cluster/cluster-migrateslots-durable.tcl` (covering mode `no`, `#5402` fsync/power-loss, `claim_epoch` separation, `HIDDEN_SLOTS`-scoped Rule 4, Rule 5 cancel ordering, crash/failover recovery, RDB v82, and operational guardrails).
