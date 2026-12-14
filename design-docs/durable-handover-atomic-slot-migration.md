# Design Document: Durable Handover for Atomic Slot Migration

> **Status: Work in Progress.** This design document is pending implementation and review.
>
> **Open Questions:**
> * Whether manual recovery of a stuck `Source PREPARE` (e.g., after permanent target disk loss or target failover in `primary` mode) should remain an AOF-edit procedure (Section 4) or also expose an explicit break-glass admin subcommand that appends `FINISH failed` and bumps `configEpoch` above `claim_epoch`.
> * Whether `CLUSTERMSG_EXT_TYPE_HIDDEN_SLOTS` should always carry the optional `claim_epoch` floor for third-party claim filtering.

## 1. Overview and Motivation

Atomic Slot Migration (`CLUSTER MIGRATESLOTS`, see `design-docs/atomic-slot-migration.md`) moves hash slots from a source primary (**S**) to a target primary (**T**). Their replicas (or promoted replicas) are written **S'** and **T'**.

Today, the final ownership handover is not crash-safe for three reasons:

* **S can forget it handed off the slots.** S persists nothing when granting failover. If S restarts or times out, it can resume serving slots that **T** already owns, causing split-brain and lost writes.
* **T can claim slots before keys reach disk (Issue `#5402`).** Under `appendfsync everysec`, **T** can claim ownership while copied keys are still unfsynced. Under `appendfsync always`, `nodes.conf` still saves before `SYNCSLOTS FINISH` flushes, and `no-appendfsync-on-rewrite yes` can defer fsyncs during an AOF rewrite. If **S** deletes its copy and **T** loses power, **T** reboots owning empty slots.
* **Stale reads during handover.** S pauses writes during cutover, but S and its `READONLY` replicas continue serving stale reads after **T** has accepted newer writes.

### Proposed Solution

A single runtime config, **`cluster-slot-migration-durable-handover`** (`no | primary | replica-applied | replica-fsynced`, default **`no`**), controls durable handover:

1. **Default (`no`) — pure legacy ASM:** Keeps the existing atomic slot migration flow unchanged (no extra AOF `fsync` waits, no handover AOF receipts, and no behavior change on either shard).
2. **Opt-in durable handover (`primary | replica-applied | replica-fsynced`):** Fixes `#5402` (waiting for **T**'s local AOF `fsync` to cover all copied bulk and tail keys before handover) and writes durable `PREPARE` receipts to the AOF on both shards before ownership transfers. Once **S** persists `Source PREPARE` with a reserved `claim_epoch` and discloses `FAILOVER-GRANTED`, the handover is **forward-only**: neither shard forgets the handover across crashes, restarts, or failovers, and a crashed **T** finishes without re-copying data.

### Non-Goals

* **Arbitrary network partitions:** Valkey Cluster uses asynchronous gossip without consensus. Minority partitions are mitigated by `CLUSTER_OK` and pre-disclosure cancel (Section 3, Rule 5).
* **Quorum-level stale-replica prevention:** Preventing every stale-replica election requires quorum replication. In `replica-applied` and `replica-fsynced`, **S** never grants while a known promotable replica lacks `Source PREPARE` (Section 3, Rule 5), so an automatically elected replica keeps moving slots fenced and completes the handover. This does not cover `primary` mode, `CLUSTER FAILOVER FORCE`/`TAKEOVER`, a replica losing the receipt without AOF in `replica-applied`, clearing `cluster-replica-no-failover` on an excluded replica, or a newly joined replica promoted before its first sync completes.
* **Client-write durability under `appendfsync no`:** `appendfsync no` is rejected on primaries in durable mode, and on replicas in `replica-fsynced`.
* **Cluster v2 or PacificA:** Targets `src/cluster_legacy.c`, while keeping the AOF/RDB records and replica-wait seam compatible with future replication-layer durability.

## 2. Handover Protocol

Durable handover uses two AOF receipts between **S** and **T**:

* **`Target PREPARE` (on T):** Records that all copied keys are durably on disk. **T** keeps them hidden and never deletes them unless **S** confirms the handover did not prepare.
* **`Source PREPARE` (on S):** Records that **S** is handing the slots to **T** at a reserved `claim_epoch` while blocking reads and writes on them. Once **S** persists `Source PREPARE` and **discloses** `FAILOVER-GRANTED` to **T** (Step 9, the **Point of No Return**), the handover is **forward-only**: **S** never cancels or reclaims those slots on its own.

![End-to-end durable handover protocol](images/durable-handover-protocol.jpg)

*Figure 1: End-to-end durable handover. Replica waits use `REPLCONF GETACK *` in `replica-applied`, `REPLCONF GETACK FSYNC` in `replica-fsynced`, and are skipped in `primary`.*

### Step-by-Step Flow

1. **Copy and flush the bulk snapshot (Steps 1–3).**
   Both shards verify preconditions and capture their local config mode at start. After `SNAPSHOT-EOF`, **T** waits in `SLOT_IMPORT_WAIT_BULK_DURABLE` for its local AOF `fsync` (and awaited replicas, if configured) to cover the bulk data. Because **S** is not paused yet, large migrations do not risk timing out **S**'s write pause.

2. **Pause S and persist `Target PREPARE` on T (Steps 4–6).**
   **S** briefly pauses client writes (`PAUSE_ACTIONS_SLOT_MIGRATION`, keeping replication flowing), then sends `PAUSED`. **T** takes its handover lock, writes `CLUSTER SYNCSLOTS PREPARE ROLE TARGET`, and waits in `SLOT_IMPORT_WAIT_PREPARE_DURABLE` for one durability flush covering both tail keys and `Target PREPARE`.

   If this wait fails before **T** sends `REQUEST-FAILOVER`, **T** cancels cleanly in `SLOT_IMPORT_ABORTING` by persisting and fsyncing `SYNCSLOTS FINISH STATE failed` first, then deleting hidden keys and unlocking. Once durable and `CLUSTER_OK`, **T** sends `REQUEST-FAILOVER` and enters `SLOT_IMPORT_PREPARED`.

3. **Reserve `claim_epoch`, persist `Source PREPARE`, and disclose handover on S (Steps 7–9).**
   When `REQUEST-FAILOVER` arrives, **S** re-checks its lock, pause state, external `PAUSE_ACTION_REPLICA` pause, preconditions, slot ownership, and that **T** is still the unique healthy highest-epoch primary of `target_shard_id`. Any failure before writing `Source PREPARE` queues `SYNCSLOTS FAILOVER-REJECTED` with `close_after_reply` (flushing the message before closing the socket) and unpauses immediately.

   Otherwise, **S** locks handover, lifts the node-wide write pause so unrelated slots continue, and postpones reads and writes on the moving slots up to `postpone_deadline = min(cluster_mf_timeout, max(cluster_node_timeout, 1000 ms))`. On a healthy handoff, postponed clients on **S** wake milliseconds later with clean `-MOVED` redirects; past `postpone_deadline` (or after restart/promotion), clients on **S** receive `-TRYAGAIN`. `READONLY` reads on **S'** return `-TRYAGAIN` whenever `Source PREPARE` is open (`SLOT_EXPORT_PREPARED_ON_PRIMARY`).

   **S** reserves `claim_epoch = max(currentEpoch, maxKnownConfigEpoch) + 1`, raises its own `server.cluster->currentEpoch` to `claim_epoch` (and broadcasts `PONG` so peers learn the epoch before **T** claims), writes `CLUSTER SYNCSLOTS PREPARE ROLE SOURCE ... CLAIMEPOCH <claim_epoch>`, and waits in `SLOT_EXPORT_WAIT_PREPARE_DURABLE` for its disk and every awaited replica while keeping the moving slots advertised. Every replica or rebooting node that applies `Source PREPARE` (from replication, AOF, or RDB opcode `241`) immediately raises `currentEpoch = max(currentEpoch, claim_epoch)` so a promoted **S'** is never elected on `claim_epoch`.

   Once durable, **S** reaches **disclosure** (Point of No Return): it enters `SLOT_EXPORT_PREPARED`, hides the moving slots from `hdr->myslots` and non-same-shard `clusterSendUpdate()`, advertises them via `CLUSTERMSG_EXT_TYPE_HIDDEN_SLOTS` (carrying `claim_epoch`), broadcasts `PONG`, and sends `CLUSTER SYNCSLOTS FAILOVER-GRANTED CLAIMEPOCH <claim_epoch>` (non-durable mode keeps plain `FAILOVER-GRANTED` unchanged). Answering `RESOLVE` with `PREPARED` is also disclosure. Any node restarting or promoted with open `Source PREPARE` assumes disclosure happened.

4. **Claim on T / T' and clean up on S (Steps 10–12).**
   Because **T** already synced all keys and `Target PREPARE`, **T / T'** claims immediately in `SLOT_IMPORT_FAILOVER_GRANTED` with no extra blocking AOF `fsync` gate:
   * **Epoch selection (prevents returning-T epoch collision):** The exact node named as `TARGET` in the receipt (**T**) adopts the exact reserved `claim_epoch` on every path (live `FAILOVER-GRANTED`, live `RESOLVE PREPARED`, or after its own restart). Any other primary of `target_shard_id` (a promoted successor **T'**) ensures `configEpoch > claim_epoch` (and `> owner_epoch` if triggered by `RESOLVE COMMITTED`), keeping its own elected `configEpoch` when already strictly greater.
   * **T / T'** claims the slots, syncs `nodes.conf`, unhides the migrated keys, writes `SYNCSLOTS FINISH STATE success`, unlocks, and broadcasts `PONG`.

   **S / S'** accept a claim on the moving slots from `target_shard_id` only at `epoch >= claim_epoch` (on both gossip `PING`/`PONG` and `RESOLVE_REPLY COMMITTED`). Once **S** learns that **T**'s shard (or a 3rd shard via its own gossip packets) owns all moving slots, **S** runs Step 12 (`SLOT_EXPORT_COMMITTING`) in strict order: save `nodes.conf` first, fsync `FINISH success` second, delete old keys, lift the block (`-MOVED`), and unlock.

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

Valkey persists keys and `PREPARE` receipts in the **AOF**, and slot ownership in **`nodes.conf`**. Five rules keep them consistent across crashes, restarts, and failovers.

1. **Strict persistence ordering on commit and abort.**
   * **Source cleanup (`COMMITTING`):** Save `nodes.conf` first, fsync `FINISH success` second, delete old keys last. Crashing before `FINISH` leaves `PREPARE` open so restart completes cleanup; crashing after `FINISH` already has matching `nodes.conf` on disk.
   * **Target abort (`IMPORT_ABORTING`):** Write and fsync `FINISH failed` **before** deleting hidden keys so a crash mid-abort can never leave **T / T'** able to claim a partially deleted copy. If **T** crashes between durable `FINISH failed` and key deletion, startup or promotion `verifyClusterConfigWithData()` purges leftover keys in unowned slots.

2. **Replicas wait for gossip and `nodes.conf` save before closing `PREPARE` on `FINISH success`.**
   On replicas, replication can deliver `FINISH success` slightly before the cluster-bus `PONG` arrives or before `nodes.conf` finishes saving (including under `cluster-config-save-behavior best-effort` via `BIO_CLUSTER_SAVE`). A replica only closes an open `Target PREPARE` (or `Source PREPARE`) on `FINISH success` once its local cluster slot map (`slots[]`) confirms ownership has moved **and** no `nodes.conf` save is pending. If **T** crashes before `PONG` reaches **T'**, promoted **T'** still sees `Target PREPARE` open, preserves the keys across `verifyClusterConfigWithData()`, advertises those slots in `HIDDEN_SLOTS`, and finishes claiming via `RESOLVE`. Live **S'** applies the mirror check so it never serves deleted slots.

3. **One active handover per node.**
   A node holds at most one handover lock across export and import. Concurrent `X ↔ Y` swaps break symmetry by letting the smaller `source_node_id` proceed first with small random backoff.

4. **Fresh-`PONG` guard and `HIDDEN_SLOTS`-scoped same-shard demotion (`src/cluster_legacy.c`).**
   * **Fresh-`PONG` guard:** On boot, every peer starts with `fresh_pong_received = 0`. A freshly restarted primary with no record of `job` replies `PENDING` (never `UNKNOWN`) until it receives direct `PONG`s from a majority of voting primaries (~100 ms). A restarting **T** likewise waits for majority fresh `PONG`s before probing **S**.
   * **Scoped same-shard demotion via `HIDDEN_SLOTS`:** Because promoted **S'** hides prepared moving slots from `hdr->myslots` (and promoted **T'** with an open `Target PREPARE` has not claimed them yet), a returning lower-epoch old primary (**S** or **T**) could otherwise retain `numslots > 0` and fail Valkey's existing demotion check. While a primary holds an open handover whose slots it is not claiming in `hdr->myslots` (**S / S'** in `SLOT_EXPORT_PREPARED`, or **T'** in `SLOT_IMPORT_RECOVERING_PREPARED` / `SLOT_IMPORT_FAILOVER_GRANTED`), it advertises those slots in a `PING`/`PONG` extension (`CLUSTERMSG_EXT_TYPE_HIDDEN_SLOTS`, carrying `claim_epoch` on the source side).
     * When a higher-epoch primary in the same shard advertises `HIDDEN_SLOTS`, all four Rule 4 hooks (`clusterUpdateSlotsConfigWith`, `sender_needs_slot_update`, rate-limited reverse `UPDATE` relay, and same-shard relayed `UPDATE` slot inclusion) act **only** on those advertised hidden slots—transferring them to the higher-epoch primary (setting `owner_not_claiming_slot`) so the returning old primary demotes cleanly even across a one-sided partition with lost AOF.
     * Primaries advertising no `HIDDEN_SLOTS` (including mode `no` and `primary`-mode **T'** lacking a receipt) never trigger Rule 4, preserving upstream behavior with zero extra `UPDATE` traffic or log churn.
   * **Demotion state preservation:** On same-shard demotion, an open `Source PREPARE` converts to replica tracking (`SLOT_EXPORT_PREPARED_ON_PRIMARY`) so a partial resync (`+CONTINUE`) never drops the fence—**unless** `FINISH failed` (close `FAILED`) or `FINISH success` (close `SUCCESS`) was already written before demotion. Target applies the mirror rule for `SLOT_IMPORT_ABORTING` after `FINISH failed`. If a demoting primary had no local durable handover in memory when hidden slots were transferred, full RDB v82 sync is forced.

5. **Never skip an awaited replica; cancel cleanly before disclosure.**
   In `SLOT_EXPORT_WAIT_PREPARE_DURABLE` (`replica-applied` / `replica-fsynced`), **S** never skips a disconnected or stalled replica to grant failover. If an awaited replica drops, `CLUSTER_OK` is lost, **T** ceases to be primary, or `postpone_deadline` expires *before* disclosure, **S** cancels cleanly in `SLOT_EXPORT_ABORTING_PRE_DISCLOSURE`.

   During pre-disclosure cancel, **S** keeps moving slots blocked, replies `PENDING` to `RESOLVE` until local `FINISH failed` is fsynced (then `ABORTED`), fsyncs `FINISH failed` first, and only then queues `FAILOVER-REJECTED` (`close_after_reply`) to **T**. **S** unblocks only once local `FINISH failed` is durable and either every awaited replica ACKs `FINISH failed` or **T** confirms cleanup. *(Note: the cancel-acknowledgment block does not survive a restart of **S**; a restarted **S** with `PREPARE + FINISH failed` serves immediately, with the same exposure as an ordinary failover to an unsynced replica.)* Replicas holding `Source PREPARE` omit prepared moving slots from `FAILOVER_AUTH_REQUEST->myslots`.

### Crash Recovery Summary

| Failure scenario | What happens next | Outcome |
| :--- | :--- | :--- |
| **Crash before `REQUEST-FAILOVER`**, or **S rejects pre-`PREPARE`** | **S** flushes `FAILOVER-REJECTED` and unpauses; **T** fsyncs `FINISH failed`, deletes hidden keys, unlocks. | **S** keeps slots (no data lost). |
| **S crashes before `Source PREPARE`** (after **T** wrote `Target PREPARE`) | Restarted **S** confirms primaryship via majority fresh `PONG`s (~100 ms), owns slots with no `Source PREPARE`, replies `UNKNOWN`; **T** fsyncs `FINISH failed` and deletes hidden keys. | **S** keeps slots (no data lost). |
| **Awaited replica lost in `WAIT_PREPARE_DURABLE`** (before disclosure) | **S** runs pre-disclosure cancel (Rule 5): fsyncs `FINISH failed`, flushes `FAILOVER-REJECTED`, replies `ABORTED` to `RESOLVE`; **T** fsyncs `FINISH failed` and deletes hidden keys. | **S** keeps slots (clean auto-cancel). |
| **T crashes after `Target PREPARE`** while **S** is `Source PREPARED` | **T** (adopting exact `claim_epoch`) or promoted **T'** (strictly `> claim_epoch`) preserves hidden keys, probes **S** via `RESOLVE`, receives `PREPARED (claim_epoch)`, claims slots, broadcasts `PONG`. | **T / T'** owns slots (no re-copy). |
| **T crashes after `FINISH success`, before `PONG` reaches T'** | **T'** still holds `Target PREPARE` open (Rule 2), preserves keys, advertises `HIDDEN_SLOTS` (demoting any returning old **T** before it serves), probes **S** via `RESOLVE`, and claims at `> claim_epoch`. | **T'** owns slots (zero data loss, no epoch tie). |
| **S dies after `Source PREPARE` (`S'` promotes), then old S restarts** | **S'** promotes (`> claim_epoch`), hides moving slots, advertises `HIDDEN_SLOTS`. Old **S** replies `PENDING` until majority fresh `PONG`s, learns of **S'** via `HIDDEN_SLOTS` / same-shard `UPDATE`, and demotes to a replica of **S'**. | Single primary **S'**; **T** finishes cleanly. |
| **S crashes during cleanup** (after `nodes.conf`, before `FINISH`) | **S** restarts with `Source PREPARE` open and slots gone, enters `COMMITTING`, fsyncs `FINISH success`, deletes old keys. | **T** owns slots (no empty slots served). |

*`#5402` durability fix (active in durable modes `primary | replica-applied | replica-fsynced`):* **T** advances `primary_repl_offset` during slot import even without a replication backlog, waits for local bulk (`SNAPSHOT-EOF`) and tail + `Target PREPARE` (`PAUSED`) `fsync`, and triggers off-thread `aof_background_fsync()` when `no-appendfsync-on-rewrite yes` would skip main-thread fsync during an active rewrite.

### Startup AOF Replay

AOF and RDB handover records replay passively during load—ignoring mismatched shard IDs, raising `currentEpoch` to at least `claim_epoch` on `Source PREPARE`, marking loaded records locally durable, and applying even if durable handover is later set to `no`—then reconcile against `nodes.conf`:

| Side & replayed record | `nodes.conf` state | Action after load |
| :--- | :--- | :--- |
| **S:** `Source PREPARE` (no `FINISH`) | Owns slots | Enter `SLOT_EXPORT_PREPARED`, lock, hide slots + advertise `HIDDEN_SLOTS`, block moving slots (`-TRYAGAIN`), answer `RESOLVE` with `PREPARED (claim_epoch)`. |
| **S:** `Source PREPARE` (no `FINISH`) | Slots gone | Enter `SLOT_EXPORT_COMMITTING`: fsync `FINISH success`, delete old keys, lift block, unlock. |
| **S:** `Source PREPARE + FINISH failed` | Owns slots | Closed `FAILED`; serve normally. |
| **S:** `Source PREPARE + FINISH success` | Slots gone / still owned | If gone: closed `SUCCESS`. If still owned: log `LL_WARNING` and enter `SLOT_EXPORT_PREPARED` until gossip moves slots off **S**. |
| **T:** `ESTABLISH` only, or `+ FINISH failed` | Any | Delete leftover keys in unowned moving slots; closed `FAILED`. |
| **T:** `Target PREPARE` (± `FINISH success`) | Owns all moving slots | Unhide keys immediately; emit `FINISH success` if missing (deferring via `SLOT_IMPORT_COMPLETING` if `PAUSE_ACTION_REPLICA` is active); closed `SUCCESS`. |
| **T:** `Target PREPARE` (± `FINISH success`) | Does not own all slots | Preserve hidden keys, enter `SLOT_IMPORT_RECOVERING_PREPARED` (advertising `HIDDEN_SLOTS`), wait for majority fresh `PONG`s, probe **S** via `RESOLVE`. |

## 4. Configuration and Operational Rules

One runtime-mutable config—**`cluster-slot-migration-durable-handover`** (default **`no`**)—controls durability. Each migration captures its shard's local mode at start.

| Mode | Primary disk wait | Awaited replica wait | Replica AOF required | Stale `READONLY` reads on S' | Replica `appendonly no` | Typical deployment |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **`no`** *(default)* | No | No | No | Allowed (legacy) | Allowed | Pure legacy ASM (unchanged) |
| **`primary`** | Yes (`#5402` + `PREPARE`) | No | No | Normal async lag | **Allowed** | Shared replicated storage or primary-only AOF |
| **`replica-applied`** | Yes (`#5402` + `PREPARE`) | RAM applied (`GETACK *`) | No | **Blocked (`-TRYAGAIN`)** | **Allowed** | Shared storage needing no stale replica reads |
| **`replica-fsynced`** | Yes (`#5402` + `PREPARE`) | Disk fsynced (`GETACK FSYNC`) | **Yes** (`appendfsync != no`) | **Blocked (`-TRYAGAIN`)** | **Refused** while open | Local-disk clusters (full failover safety) |

> **Note:** On local disks without shared storage, use **`replica-fsynced`** for mid-handover failover safety; `primary` and `replica-applied` protect primary restarts only.

### Preconditions and Operational Guardrails

* **Start preconditions (re-checked before `Target PREPARE` and `Source PREPARE`):** Durable handover enabled (`!= no`) on both shards, target node advertises `CLUSTER_NODE_DURABLE_HANDOVER_SUPPORTED`, `AOF_ON`, `appendfsync != no`, `aof-use-rdb-preamble yes`, and `CLUSTER_OK`.
* **Awaited replicas (`replica-applied` / `replica-fsynced`):** Every promotable cluster replica (`!NOFAILOVER`, matched via `REPLCONF SET-CLUSTER-NODE-ID` and `NODEID` carried in `REPLCONF ACK` so handshake-before-gossip self-heals without reconnect) and every attached non-RDB-only replica must be `ONLINE` (failing preconditions if any is disconnected or in full sync), advertise `REPLICA_CAPA_DURABLE_HANDOVER` (also required in `primary`), and advertise active AOF fsync in `replica-fsynced`.
* **Blocked commands while `Target PREPARE` or `Source PREPARE` is open:**
  * Whole-node blocks: `FLUSHALL`/`FLUSHDB` (`-TRYAGAIN`), `MIGRATE` (`-TRYAGAIN`), `CLUSTER FLUSHSLOTS`, `CLUSTER RESET SOFT`, and `CLUSTER BUMPEPOCH` (returns `STILL` / no-op).
  * Overlapping-slot blocks: `CLUSTER SETSLOT`, `CLUSTER DELSLOTS`, `CLUSTER DELSLOTSRANGE`.
  * AOF-safety blocks: `CONFIG SET appendonly no`, `appendfsync no`, and `aof-use-rdb-preamble no` (always refused on primaries while a handover is open; refused on replicas only in `replica-fsynced`).
  * `CLUSTER CANCELSLOTMIGRATIONS` leaves open prepared jobs untouched; `CLUSTER RESET HARD` clears with `LL_WARNING`.
* **Manual failover, pauses, and full-shard drain:** Manual/shutdown `CLUSTER FAILOVER` (excluding `TAKEOVER`, and noting that `FORCE` promotes directly on the replica without consulting the primary) is refused in transitional states (`SLOT_IMPORT_WAIT_PREPARE_DURABLE`, `SLOT_IMPORT_RECOVERING_PREPARED`, `SLOT_IMPORT_ABORTING`, `SLOT_IMPORT_FAILOVER_GRANTED`, `SLOT_EXPORT_WAIT_PREPARE_DURABLE`, `SLOT_EXPORT_ABORTING_PRE_DISCLOSURE`, `SLOT_EXPORT_COMMITTING`) and allowed on stably `Source PREPARED` **S/S'** and stably `Target PREPARED` **T/T'** (deferring takeover/`FINISH` while `MFSTART` pauses replication). Durable migration pause uses `PAUSE_ACTIONS_SLOT_MIGRATION` (omitting `PAUSE_ACTION_REPLICA`), and `PREPARE`/`FINISH` defer while any external `PAUSE_ACTION_REPLICA` pause (`CLIENT PAUSE WRITE`, `MFSTART`, `SHUTDOWN`) is active (using `SLOT_IMPORT_COMPLETING` when an already-owned target import waits to emit `FINISH success`). On a full-shard drain (`cluster-allow-replica-migration yes`), **S** finishes Step 12 before turning into a replica.
* **Old replicas & partial resync:** Both primaries and replicas record `last_durable_handover_repl_offset` whenever a durable `PREPARE` or `FINISH` record enters the replication stream (reset on full sync). Replicas lacking `REPLICA_CAPA_DURABLE_HANDOVER` fail preconditions, have `SYNC`/`PSYNC` rejected while any handover is open, and are forced to full sync whenever `psync_offset <= last_durable_handover_repl_offset` even after durable handover is disabled.
* **3rd-shard ownership & socket loss:** If a 3rd shard `U` claims the slots via its own gossip packets, **S** runs Step 12 and **T** cleans up. Migration socket closure is ignored once `PREPARE` is durable (recovery uses Cluster Bus `RESOLVE`).

### Trade-Offs and Manual Repair

* **Latency & decision point:** Making **S**'s disclosure of `Source PREPARE` (not a 3rd blocking `COMMIT` fsync on **T**) the decision point avoids re-copying data if **T** crashes after `PAUSED` and saves one fsync + RTT before **T** begins serving. Immediate replica ACK-on-fsync in `beforeSleep()` avoids 1-second `everysec` timers, keeping healthy handovers to milliseconds.
* **Availability on crash:** Consistency-first. Because handover is forward-only after disclosure, if a peer shard disappears while `Source PREPARED`, moving slots return `-TRYAGAIN` past `postpone_deadline` until the peer shard recovers and completes the handover—unless the exact `target_node_id` (**T**) named in `Source PREPARE` is still the unique healthy primary of `target_shard_id` and explicitly replies `ABORTED`, in which case **S** fsyncs `FINISH failed` and resumes serving. Unrelated slots keep serving normally unless `cluster-require-full-coverage yes` triggers `CLUSTER_FAIL` during a simultaneous **S** failure and **T** outage.
* **Remaining `claim_epoch` edge cases:** An unrelated failover election or concurrent durable handover on other shards can land on `claim_epoch` (existing epoch-collision resolution safely separates distinct shards). If **T'** missed every gossip packet carrying `claim_epoch` for a full `cluster-node-timeout` before winning an election, **T'** could land on `claim_epoch` (collision resolution is paused while a handover is open).
* **Manual operator repair for stuck `Source PREPARE`:** In `primary` mode (where **T'** promotes without `Target PREPARE`) or after permanent disk loss on **T**'s shard, **S** stays safely fenced in `SLOT_EXPORT_PREPARED`. To recover **S** manually after confirming **T**'s shard does not own or hold the slots:
  1. **Prevent or account for source failover:** Temporarily prevent replica promotion in **S**'s shard (e.g., `cluster-replica-no-failover yes` on **S**'s replicas) while **S** is stopped; otherwise a promoted **S'** will inherit the open `Source PREPARE` receipt and must be repaired as primary instead.
  2. **Append `FINISH failed` to **S**'s active incremental AOF:** Stop **S**, locate the last incremental `.incr.aof` file listed in `appendonlydir/appendonly.aof.manifest`, and append the exact RESP record for `<40-char-job-name>` (from `CLUSTER GETSLOTMIGRATIONS`):
     ```text
     *7\r\n$7\r\nCLUSTER\r\n$9\r\nSYNCSLOTS\r\n$6\r\nFINISH\r\n$5\r\nSTATE\r\n$6\r\nfailed\r\n$4\r\nNAME\r\n$40\r\n<job-name>\r\n
     ```
  3. **Restart **S** and bump its epoch above `claim_epoch`:** Start **S** (which closes the job as `FAILED` and resumes serving) and immediately run **`CLUSTER BUMPEPOCH`** on **S**. Because **S**'s `currentEpoch` is already at least `claim_epoch`, bumping puts **S** strictly above `claim_epoch`, ensuring that if a previously down **T** later returns with a claim at `claim_epoch`, every node rejects it.

## 5. Cluster-Bus Recovery and Observability

Because Valkey Cluster is peer-to-peer with no central coordinator, a node that restarts, fails over, or loses the `SYNCSLOTS` TCP socket with an open `Target PREPARE` (or `Source PREPARE`) queries the current primary of its peer shard over the cluster bus (`SLOT_MIGRATION_RESOLVE`, retrying every 1 s up to `cluster_node_timeout / 2`). Bus types `12` and `13` are gated by the node capability flag `CLUSTER_NODE_DURABLE_HANDOVER_SUPPORTED (1 << 15)` so older nodes never receive unsupported bus packets.

* **Peer targeting & validation:** Receivers accept queries only from a known primary in the expected peer shard. **T / T'** probes the highest-`configEpoch` primary in `source_shard_id` (automatically following failover from dead **S** to promoted **S'**, and waiting briefly if multiple primaries appear). **S / S'** discloses `PREPARED` only to the unique healthy highest-`configEpoch` primary of `target_shard_id`.
* **Fresh-`PONG` guard:** A freshly restarted primary with no record of `job` replies `PENDING` (never `UNKNOWN`) until it receives direct fresh `PONG`s from a majority of voting primaries (~100 ms).

### `RESOLVE` Replies

| Reply | When sent | Caller action |
| :--- | :--- | :--- |
| **`PENDING`** | Responder is loading, booting without majority fresh `PONG`s, in a transitional state (`WAIT_PREPARE_DURABLE`, `ABORTING_PRE_DISCLOSURE` before local `FINISH failed` fsync, `COMMITTING`), or demoted to a replica. | Keep retrying every 1 s. |
| **`PREPARED (claim_epoch)`** | Sent by **S / S'** in `SLOT_EXPORT_PREPARED`. Acts directly as the failover grant (no separate `REQUEST-FAILOVER` needed). | Exact receipt **T** adopts `claim_epoch`; successor **T'** ensures `configEpoch > claim_epoch`. Claims slots, unhides keys, writes `FINISH success`, broadcasts `PONG`. |
| **`COMMITTED (owner, epoch)`** | Sent from `slots[]` (using the slots bitmap in `RESOLVE`) when another shard already owns the moving slots. | **S / S'** accepts only from a primary in `target_shard_id` naming an owner in `target_shard_id` with `epoch >= claim_epoch`, then runs Step 12. **T / T'** claims (`> epoch`) if `owner` is its own shard, or aborts if a 3rd shard owns them. |
| **`ABORTED`** | Sent when `job` explicitly failed (`FAILED` history) or **S** is in `ABORTING_PRE_DISCLOSURE` after local `FINISH failed` fsync, and ownership did not move. | From **S → T**: **T / T'** fsyncs `FINISH failed` and deletes hidden keys. From exact `target_node_id` (**T**) → **S** (only while **T** is still the unique healthy highest-epoch primary of `target_shard_id`): **S / S'** fsyncs `FINISH failed`, unhides moving slots, broadcasts `PONG`, and resumes serving. |
| **`UNKNOWN`** | Job unknown and slots not moved (only sent after majority fresh `PONG`s clear the boot guard). | From **S → T** (with `SYNCSLOTS` socket closed): **T / T'** fsyncs `FINISH failed` and deletes hidden keys. From **T → S**: **S / S'** stays `PREPARED` waiting for **T** to recover. |

### Observability

* `CLUSTER GETSLOTMIGRATIONS` exposes the handover state, active `durable_handover` mode, `waiting_on_replicas`, `prepared_since`, and `resolve_attempts`.
* `INFO cluster` adds `cluster_slot_migrations_source_prepared` and `cluster_slot_migrations_target_prepared`.
* Module completion events fire only after Step 10/12 or pre-disclosure cancel finishes, and crash recovery never emits a duplicate `STARTED` event.

## 6. Upgrade, Downgrade, and Protocol Reference

* **Rolling upgrade:** Upgrade all nodes with `cluster-slot-migration-durable-handover no` (pure legacy ASM, unchanged), verify AOF settings on primaries (and replicas for `replica-fsynced`), then enable the chosen mode cluster-wide.
* **Passive wire additions in mode `no`:** Upgraded nodes advertise `CLUSTER_NODE_DURABLE_HANDOVER_SUPPORTED (1 << 15)` in cluster headers, `REPLCONF capa durable-handover` / `aof-fsync`, and `NODEID <id>` in `REPLCONF ACK`, allowing runtime toggling without reconnecting replicas. `CLUSTERMSG_EXT_TYPE_HIDDEN_SLOTS` is emitted **only** while an open durable handover exists (never in mode `no`), so older nodes do not log unknown-extension warnings during a rolling upgrade.
* **Mixed-version safety:** Old **T** rejects `ESTABLISH ... DURABLE-HANDOVER`, new enabled **T** rejects `ESTABLISH` without it, `MIGRATESLOTS` rejects targets lacking `CLUSTER_NODE_DURABLE_HANDOVER_SUPPORTED`, and `REPLCONF GETACK *` / `GETACK FSYNC` are backwards-compatible.
* **Downgrade:** Every upgraded node writes `VALKEY082` headers (AOF base, `dump.rdb`, `DUMP` payloads), which a previous-version binary rejects under default `rdb-version-check strict`. First set `cluster-slot-migration-durable-handover no` everywhere and wait until `CLUSTER GETSLOTMIGRATIONS` shows zero active/open jobs (finished `success`/`failed` history is safe; old replicas attaching while durable records remain in the backlog automatically fall back to full sync via `last_durable_handover_repl_offset`). Then use one of two paths:
  1. **Replica-based rolling downgrade (stays `strict`):** Attach previous-version replicas—which automatically receive `VALKEY081` over diskless sync via `replicaRdbVersion()` (`RDB_VERSION_MAP`)—fail over to them, and retire the newer nodes.
  2. **In-place downgrade (`rdb-version-check relaxed`):** With no rewrite or save running, run `BGREWRITEAOF` (and `BGSAVE` if `dump.rdb` is used) and confirm `ok` status to strip any `PREPARE` records and opcodes `240`/`241`. Boot the older binary once with `rdb-version-check relaxed` (loading still aborts if opcode `240` or `241` remained), run `BGREWRITEAOF`/`BGSAVE` there to rewrite headers as `VALKEY081`, then restore `strict`.
  Do not switch to `aof-use-rdb-preamble no` to skip the header—pure RESP base files omit module AUX data. During mixed-version downgrade, `RESTORE`/`MIGRATE` of v82 `DUMP` payloads onto older nodes also needs `relaxed`.

### Commands, RDB v82, and Wire Format

```bash
CLUSTER SYNCSLOTS ESTABLISH SOURCE <node-id> NAME <job> \
  SLOTSRANGE <s1 e1 ...> [DURABLE-HANDOVER SOURCESHARD <shard-id>]
CLUSTER SYNCSLOTS PREPARE ROLE <TARGET|SOURCE> NAME <job> \
  SOURCE <S-id> SOURCESHARD <S-shard-id> \
  TARGET <T-id> TARGETSHARD <T-shard-id> [CLAIMEPOCH <epoch>] SLOTSRANGE <s1 e1 ...>
CLUSTER SYNCSLOTS FAILOVER-GRANTED [CLAIMEPOCH <epoch>]
CLUSTER SYNCSLOTS FINISH STATE <success|failed> NAME <job> [MESSAGE <msg>]
```

* **AOF & RDB v82:** `PREPARE`/`FINISH` require `mustObeyClient(c)`. `CLAIMEPOCH <epoch>` is mandatory on `ROLE SOURCE` and durable `FAILOVER-GRANTED` (omitted on `ROLE TARGET` and non-durable `FAILOVER-GRANTED`). Bump `RDB_VERSION` `81 → 82`, register `{82, <release-version>}` in `RDB_VERSION_MAP` (`src/rdb.h`), fail serializing opcodes `240`/`241` when `rdbver < 82`, update `valkey-check-rdb`, and add `RDB_OPCODE_SLOT_IMPORT_PREPARE (240)` and `RDB_OPCODE_SLOT_EXPORT_PREPARE (241)` (which persists `claim_epoch` before `num_slot_ranges`) so `BGREWRITEAOF` and replica full sync preserve open `PREPARE` state.
* **Cluster-bus types `12`, `13`, capability bit `15`, and `HIDDEN_SLOTS` extension (`src/cluster_legacy.h`):**

```c
#define CLUSTER_NODE_DURABLE_HANDOVER_SUPPORTED      (1 << 15)
#define CLUSTERMSG_TYPE_SLOT_MIGRATION_RESOLVE       12
#define CLUSTERMSG_TYPE_SLOT_MIGRATION_RESOLVE_REPLY 13

typedef struct {
  char job_name[CLUSTER_NAMELEN];       /* 40 bytes */
  unsigned char slots[CLUSTER_SLOTS/8]; /* 2048 bytes: moving slots bitmap */
  uint8_t caller_role;                  /* 1=TARGET, 2=SOURCE */
  uint8_t reserved[7];                  /* Padding */
} clusterMsgDataSlotMigrationResolve;   /* 2096 bytes */

/* Status: 0=COMMITTED, 1=ABORTED, 2=PENDING, 3=UNKNOWN, 4=PREPARED */
typedef struct {
  char job_name[CLUSTER_NAMELEN];       /* 40 bytes */
  char owner_id[CLUSTER_NAMELEN];       /* 40 bytes: owner or replier */
  uint64_t epoch;                       /* Network order: claim_epoch (PREPARED) or owner/replier configEpoch */
  uint8_t status;
  uint8_t reserved[7];
} clusterMsgDataSlotMigrationResolveReply; /* 96 bytes */

/* PING/PONG TLV extension CLUSTERMSG_EXT_TYPE_HIDDEN_SLOTS (bounded to <= ~2 KB):
 * encoding 0 = uint16_t[2 * num_ranges] big-endian (start, end) pairs (num_ranges <= 512)
 * encoding 1 = unsigned char[CLUSTER_SLOTS/8] 2048-byte bitmap (num_ranges == 0) */
typedef struct {
  uint64_t claim_epoch;                 /* Network order: claim_epoch floor (0 on target receipt) */
  uint16_t num_ranges;                  /* Network order */
  uint8_t encoding;                     /* 0=ranges, 1=bitmap */
  uint8_t reserved[5];
} clusterMsgPingExtHiddenSlots;         /* 16-byte header + aligned payload */
```

## 7. Testing Strategy

Cluster tests in `tests/unit/cluster/cluster-migrateslots-durable.tcl` add `DEBUG SLOTMIGRATION` fault-injection hooks (gated by `enable-debug-command`): `HOLD-AT <point>|NONE` and `CRASH-AT <point>|NONE [TRUNCATE-UNFSYNCED]`. Every test asserts a single slot owner, exact key contents / `DEBUG DIGEST`, zero `-TRYAGAIN` on healthy handovers, and clean `owner_not_claiming_slot`.

Key test coverage:

* **Mode `no` pure legacy ASM & `#5402` durability fix (`primary` mode):** Mode `no` under `appendfsync no` (ignores durable holds, writes zero `PREPARE` records); replica-less target in `primary` mode under `everysec` and `always` with `no-appendfsync-on-rewrite yes`, active rewrite child, and `TRUNCATE-UNFSYNCED`.
* **`claim_epoch` separation:** Target crash after `FINISH success` before `PONG` leaves with `old_T_id < T'_id` verifying post-failover writes on **T'** survive returning **T**; restarted **T** claiming at exact `claim_epoch` via `RESOLVE` and crashing before `PONG`; **S** failing over to **S'** before **T** claims.
* **`HIDDEN_SLOTS`-scoped Rule 4:** Returning **T** in mode `no` and mode `primary` preserves its slot with zero data loss and zero settled `UPDATE` / topology-mismatch storm; promoted **T'** with open `Target PREPARE` advertises `HIDDEN_SLOTS` and demotes returning old **T** before it serves; returning old **S** without AOF demotes via direct `PONG` and via same-shard relayed `UPDATE` across a one-sided partition.
* **Cancel/abort ordering & demotion (Rule 5):** Crash before `FINISH failed` fsync never sends `FAILOVER-REJECTED`; flushed `FAILOVER-REJECTED` reaches **T** directly in `primary` mode; demotion mid-cancel (source) and mid-abort (target) after `FINISH failed` closes jobs immediately without stuck fences; **T** crash after durable `FINISH failed` before key deletes cleans up on restart.
* **Crash recovery, RDB v82, and replicas:** Target crash after `Target PREPARE` completing via `RESOLVE → PREPARED` without re-copy; pre-`Source PREPARE` **S** crash cleaning up via safe `UNKNOWN`; **S** crash mid-cleanup (`COMMITTING`); RDB v82 `BGREWRITEAOF` + `valkey-check-rdb`; concurrent `X ↔ Y` swap; mode matrix (`primary` / `replica-applied` / `replica-fsynced`), **S'** `READONLY` blocking, replica `NODEID` self-healing, old-replica backlog offset rejection, and downgrade paths.
* **Operational edge cases:** External `PAUSE_ACTION_REPLICA` pauses (`MFSTART`, `CLIENT PAUSE WRITE`, `SLOT_IMPORT_COMPLETING` deferred `FINISH success`), minority partition in `WAIT_PREPARE_DURABLE`, `CLUSTER RESET HARD`, full-shard drain, double migration `S → T → U` + `DEBUG LOADAOF`, exact-**T** `ABORTED` unsticking, and `postpone_deadline` expiry.
