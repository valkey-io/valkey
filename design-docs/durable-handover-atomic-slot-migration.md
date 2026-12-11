# Design Document: Durable Handover for Atomic Slot Migration

## 1. Overview and Motivation

Atomic Slot Migration (`CLUSTER MIGRATESLOTS`, see `design-docs/atomic-slot-migration.md`) moves hash slots from a source primary (**S**) to a target primary (**T**). Their replicas (or promoted replicas) are written **S'** and **T'**.

Today, the final ownership handover is not crash-safe for three reasons:

* **S can forget it handed off the slots.** S persists nothing when granting failover. If S restarts or times out, it can resume serving slots that **T** already owns, causing split-brain and lost writes.
* **T can claim slots before keys reach disk (Issue `#5402`).** Under `appendfsync everysec`, **T** can claim ownership while copied keys are still unfsynced. Under `appendfsync always`, `nodes.conf` still saves before `SYNCSLOTS FINISH` flushes, and `no-appendfsync-on-rewrite yes` can defer fsyncs during an AOF rewrite. If **S** deletes its copy and **T** loses power, **T** reboots owning empty slots.
* **Stale reads during handover.** S pauses writes during cutover, but S and its `READONLY` replicas continue serving stale reads after **T** has accepted newer writes.

### Proposed Solution

This proposal has two parts:

1. **Always-on target safety fix:** Whenever AOF is enabled (`always` or `everysec`), **T** waits for its local AOF `fsync` to cover all copied keys before requesting handover. This fixes `#5402` by default with no new AOF records and no behavior change on **S**.
2. **Opt-in durable handover:** A single runtime config, `cluster-slot-migration-durable-handover` (`no | primary | replica-applied | replica-fsynced`, default `no`), makes both shards write durable `PREPARE` receipts to the AOF before ownership transfers. Once **S** discloses its receipt, the handover is **forward-only**: neither shard forgets the handover across crashes, restarts, or failovers, and a crashed **T** finishes without re-copying data.

### Non-Goals

* **Arbitrary network partitions:** Valkey Cluster uses asynchronous gossip without consensus. Minority partitions are mitigated by `CLUSTER_OK` and pre-disclosure cancel (Section 3, Rule 5).
* **Quorum-level stale-replica prevention:** Preventing every stale-replica election requires quorum replication. In `replica-applied` and `replica-fsynced`, **S** never grants while a known promotable replica lacks `Source PREPARE` (Section 3, Rule 5), so an automatically elected replica keeps moving slots fenced and completes the handover. This does not cover `primary` mode, `CLUSTER FAILOVER FORCE`/`TAKEOVER`, a replica losing the receipt without AOF in `replica-applied`, clearing `cluster-replica-no-failover` on an excluded replica, or a newly joined replica promoted before its first sync completes.
* **Client-write durability under `appendfsync no`:** `appendfsync no` is rejected on primaries in durable mode, and on replicas in `replica-fsynced`.
* **Cluster v2 or PacificA:** Targets `src/cluster_legacy.c`, while keeping the AOF/RDB records and replica-wait seam compatible with future replication-layer durability.

## 2. Handover Protocol

Durable handover uses two AOF receipts between **S** and **T**:

* **`Target PREPARE` (on T):** Records that all copied keys are durably on disk. **T** keeps them hidden and never deletes them unless **S** confirms the handover did not prepare.
* **`Source PREPARE` (on S):** Records that **S** is handing the slots to **T** while blocking reads and writes on them. Once **S** persists `Source PREPARE` and **discloses** `FAILOVER-GRANTED` to **T** (Step 9, the **Point of No Return**), the handover is **forward-only**: **S** never cancels or reclaims those slots on its own.

![End-to-end durable handover protocol](images/durable-handover-protocol.jpg)

*Figure 1: End-to-end durable handover. Replica waits use `REPLCONF GETACK *` in `replica-applied`, `REPLCONF GETACK FSYNC` in `replica-fsynced`, and are skipped in `primary`.*

### Step-by-Step Flow

1. **Copy and flush the bulk snapshot (Steps 1–3).**
   Both shards verify preconditions and capture their local config mode at start. After `SNAPSHOT-EOF`, **T** waits for its local AOF `fsync` (and awaited replicas, if configured) to cover the bulk data. Because **S** is not paused yet, large migrations do not risk timing out **S**'s write pause.

2. **Pause S and persist `Target PREPARE` on T (Steps 4–6).**
   **S** briefly pauses client writes while keeping replication flowing, then sends `PAUSED`. **T** takes its handover lock, writes `CLUSTER SYNCSLOTS PREPARE ROLE TARGET`, and waits for one durability flush covering both tail keys and `Target PREPARE`.

   If this wait fails before **T** sends `REQUEST-FAILOVER`, **T** cancels cleanly by fsyncing `SYNCSLOTS FINISH STATE failed`, deleting hidden keys, and unlocking. Once durable and `CLUSTER_OK`, **T** sends `REQUEST-FAILOVER` and enters `SLOT_IMPORT_PREPARED`.

3. **Persist `Source PREPARE` and disclose handover on S (Steps 7–9).**
   When `REQUEST-FAILOVER` arrives, **S** re-checks its lock, pause state, `CLUSTER_OK`, awaited replicas, and that **T** is still the healthy primary of `target_shard_id`. Any failure before writing `Source PREPARE` sends `SYNCSLOTS FAILOVER-REJECTED` and unpauses immediately.

   Otherwise, **S** locks handover, lifts the node-wide write pause so unrelated slots continue, and postpones reads and writes on the moving slots. On a healthy handoff, postponed clients wake milliseconds later with clean `-MOVED` redirects; only if a crash keeps the handoff stuck past `postpone_deadline` (or after restart/promotion) do clients receive `-TRYAGAIN`.

   **S** writes `CLUSTER SYNCSLOTS PREPARE ROLE SOURCE` and waits in `WAIT_PREPARE_DURABLE` for its disk and every awaited replica while keeping the moving slots advertised. Once durable, **S** reaches **disclosure** (Point of No Return): it hides the moving slots from `hdr->myslots` and `clusterSendUpdate()`, broadcasts `PONG`, sends `FAILOVER-GRANTED`, and enters `SLOT_EXPORT_PREPARED`. Answering `RESOLVE` with `PREPARED` is also disclosure. Any node restarting or promoted with open `Source PREPARE` assumes disclosure happened.

4. **Claim on T and clean up on S (Steps 10–12).**
   Because **T** already synced all keys and `Target PREPARE`, **T** claims immediately with no extra blocking AOF fsync gate: it bumps `configEpoch` (`clusterBumpConfigEpochWithoutConsensus()`), saves `nodes.conf`, unhides the migrated keys, broadcasts `PONG`, writes `SYNCSLOTS FINISH STATE success`, and unlocks.

   Once **S** learns via cluster gossip (or `RESOLVE COMMITTED`) that **T**'s shard (or another shard) owns all moving slots, **S** runs cleanup in strict order: save `nodes.conf` first, fsync `FINISH success` second, delete old keys, lift the block (`-MOVED`), and unlock. (If **S'** promotes simultaneously with **T** claiming at a lower epoch, **S'** replies `RESOLVE_REPLY (PREPARED, S'.configEpoch)` so **T** bumps above `S'.configEpoch` and re-broadcasts `PONG`.)

### Shard State Machines

```mermaid
flowchart TD
    START(("Start")) --> STREAM["STREAMING<br/>Copy snapshot + live updates"]
    STREAM -- "REQUEST-PAUSE" --> PAUSED["FAILOVER_PAUSED<br/>Pause client writes only<br/>(replication stays open)"]
    PAUSED -- "Precond fail / timeout" --> FAIL["FAILED<br/>S unpauses and keeps slots"]
    PAUSED -- "REQUEST-FAILOVER" --> WAIT_P["WAIT_PREPARE_DURABLE<br/>Write PREPARE, lift node pause,<br/>block moving slots"]

    WAIT_P -- "Replica S' lost / timeout<br/>(Rule 5: mark PREPARE failed)" --> ABORT_PRE["ABORTING_PRE_DISCLOSURE<br/>Write FINISH failed +<br/>notify T"]
    ABORT_PRE -- "Replica or T ACK" --> FAIL

    WAIT_P -- "S disk + all awaited S' ACK<br/>(Point of No Return)" --> PREP["PREPARED<br/>Hide slots + send FAILOVER-GRANTED<br/>(Replies PREPARED to RESOLVE)"]
    BOOT_P(("Restart / S' failover<br/>PREPARE open, slots owned")) --> PREP

    PREP --> COMM["COMMITTING <br/>1. Sync nodes.conf<br/>2. Fsync FINISH success<br/>3. Delete old keys"]
    BOOT_C(("Restart<br/>PREPARE open, slots gone")) --> COMM

    COMM -- "Wake clients (-MOVED)" --> DONE["SUCCESS<br/>Handover complete"]
```

*Figure 2: Source shard (**S / S'**) state machine.*

```mermaid
flowchart TD
    START(("Start")) --> SNAP["RECEIVING_SNAPSHOT<br/>Hide importing keys"]
    SNAP -- "SNAPSHOT-EOF" --> BULK["WAIT_BULK_DURABLE<br/>Flush snapshot (#5402 fix)<br/>S is NOT paused yet"]
    BULK -- "REQUEST-PAUSE" --> WAIT_P["WAIT_FOR_PAUSED<br/>Wait for PAUSED from S"]
    WAIT_P -- "PAUSED" --> WAIT_PREP["WAIT_PREPARE_DURABLE<br/>Write + fsync PREPARE<br/>(+ awaited T' per mode)"]

    WAIT_PREP -- "Error / disconnect" --> ABORT["IMPORT_ABORTING<br/>Delete hidden keys +<br/>fsync FINISH failed"]
    WAIT_PREP -- "REQUEST-FAILOVER" --> PREP["PREPARED<br/>Keys + PREPARE on disk"]

    PREP -- "FAILOVER-GRANTED" --> TAKE["TAKEOVER<br/>Sync nodes.conf, unhide and serve,<br/>broadcast PONG, write FINISH success<br/>(No 3rd blocking COMMIT fsync)"]
    PREP -- "FAILOVER-REJECTED" --> ABORT
    PREP -- "Crash / T' failover" --> REC["RECOVERING_PREPARED<br/>Keep hidden keys safe,<br/>send RESOLVE to S / S'"]

    TAKE -- "Normal finish" --> DONE["SUCCESS<br/>T owns and serves slots<br/>(PREPARE closed)"]
    TAKE -- "Crash before PONG<br/>(Rule 2 on T')" --> REC

    BOOT_P(("Restart / T' failover<br/>PREPARE open, slots on S")) --> REC
    REC -- "RESOLVE: PREPARED<br/>(acts as grant)" --> TAKE
    REC -- "RESOLVE: ABORTED<br/>or UNKNOWN" --> ABORT
    ABORT --> FAIL["FAILED<br/>S keeps slots"]
```

*Figure 3: Target shard (**T / T'**) state machine.*

## 3. Core Safety Rules and Crash Recovery

Valkey persists keys and `PREPARE` receipts in the **AOF**, and slot ownership in **`nodes.conf`**. Five simple rules keep them consistent across crashes, restarts, and failovers.

1. **Save `nodes.conf` before `FINISH`, and delete keys last.**
   Crashing before `FINISH` leaves `PREPARE` open so restart completes the step. Crashing after `FINISH` already has matching `nodes.conf` on disk.

2. **Replicas wait for gossip before closing `PREPARE` on `FINISH success`.**
   On replicas, replication can deliver `FINISH success` slightly before the cluster-bus `PONG` arrives. A replica only closes an open `Target PREPARE` (or `Source PREPARE`) on `FINISH success` once its local cluster slot map (`slots[]`) also confirms ownership has moved. If **T** crashes in that window before `PONG` reaches **T'**, promoted **T'** still sees `Target PREPARE` open, preserves the keys across `verifyClusterConfigWithData()`, and finishes claiming via `RESOLVE`. Live **S'** applies the mirror check so it never serves deleted slots.

3. **One active handover per node.**
   A node holds at most one handover lock across export and import. Concurrent `X ↔ Y` swaps break symmetry by letting the smaller `source_node_id` proceed first with small random backoff.

4. **Fresh-`PONG` guard and returning old S demotion (`src/cluster_legacy.c`).**
   * **Fresh-`PONG` guard:** On boot, every peer starts with `fresh_pong_received = 0`. A freshly restarted primary with no record of `job` replies `PENDING` (never `UNKNOWN`) until it receives direct `PONG`s from a majority of voting primaries (~100 ms). A restarting **T** likewise waits for majority fresh `PONG`s before probing **S**.
   * **Same-shard demotion:** Because promoted **S'** hides prepared moving slots from `hdr->myslots`, a returning old **S** retains `numslots > 0` and fails Valkey's existing demotion check, leaving two primaries in `source_shard_id`. Whenever a node receives a direct `PONG` or relayed `UPDATE` from another primary in its **same shard** with a strictly higher `configEpoch`, it unconditionally transfers all remaining slots (setting `owner_not_claiming_slot`) to the sender and demotes to a replica, even if 100% of slots were hidden, skipping `delete_dirty_slots` and clearing local export state. This is an unconditional cluster-bus fix (active regardless of config, and required for manual failover of a prepared **S**).

5. **Never skip an awaited replica; cancel cleanly before disclosure.**
   In `WAIT_PREPARE_DURABLE` (`replica-applied` / `replica-fsynced`), **S** never skips a disconnected or stalled replica to grant failover. If an awaited replica drops, `CLUSTER_OK` is lost, **T** ceases to be primary, or `postpone_deadline` expires *before* disclosure, **S** cancels cleanly.

   During pre-disclosure cancel, **S** keeps moving slots blocked, replies `PENDING` to `RESOLVE`, fsyncs `FINISH failed`, and sends `FAILOVER-REJECTED` to **T**. **S** unblocks only once local `FINISH failed` is durable and either every awaited replica ACKs `FINISH failed` or **T** confirms cleanup. Replicas holding `Source PREPARE` omit prepared moving slots from `FAILOVER_AUTH_REQUEST->myslots`.

### Crash Recovery Summary

| Failure scenario | What happens next | Outcome |
| :--- | :--- | :--- |
| **Crash before `REQUEST-FAILOVER`**, or **S rejects pre-`PREPARE`** | **T** fsyncs `FINISH failed`, deletes hidden keys, unlocks; **S** unpauses. | **S** keeps slots (no data lost). |
| **S crashes before `Source PREPARE`** (after **T** wrote `Target PREPARE`) | Restarted **S** confirms primaryship via majority fresh `PONG`s (~100 ms), owns slots with no `Source PREPARE`, replies `UNKNOWN`; **T** deletes hidden keys and writes `FINISH failed`. | **S** keeps slots (no data lost). |
| **Awaited replica lost in `WAIT_PREPARE_DURABLE`** (before disclosure) | **S** runs pre-disclosure cancel (Rule 5): fsyncs `FINISH failed`, sends `FAILOVER-REJECTED`, replies `ABORTED` to `RESOLVE`; **T** deletes hidden keys. | **S** keeps slots (clean auto-cancel). |
| **T crashes after `Target PREPARE`** while **S** is `Source PREPARED` | **T** or promoted **T'** preserves hidden keys, probes **S** via `RESOLVE`, receives `PREPARED`, bumps `configEpoch`, claims slots, broadcasts `PONG`. | **T / T'** owns slots (no re-copy). |
| **T crashes after `FINISH success`, before `PONG` reaches T'** | **T'** still holds `Target PREPARE` open (Rule 2), preserves keys, probes **S** via `RESOLVE` (receives `PREPARED` or `COMMITTED`), claims slots. | **T'** owns slots (zero data loss). |
| **S dies after `Source PREPARE` (`S'` promotes), then old S restarts** | **S'** finishes with **T**. Old **S** replies `PENDING` until majority fresh `PONG`s, learns of **S'** (Rule 4), transfers hidden slots, and demotes to a replica of **S'**. | Single primary **S'**; **T** finishes cleanly. |
| **S crashes during cleanup** (after `nodes.conf`, before `FINISH`) | **S** restarts with `Source PREPARE` open and slots gone, enters `COMMITTING`, fsyncs `FINISH success`, deletes old keys. | **T** owns slots (no empty slots served). |

*Always-on `#5402` fix (even in mode `no`):* **T** advances `primary_repl_offset` during slot import even without a replication backlog, waits for local bulk (`SNAPSHOT-EOF`) and tail (`PAUSED`) `fsync`, and triggers off-thread `aof_background_fsync()` when `no-appendfsync-on-rewrite yes` would skip main-thread fsync during an active rewrite.

### Startup AOF Replay

AOF and RDB handover records replay passively during load—ignoring mismatched shard IDs, marking loaded records locally durable, and applying even if durable handover is later set to `no`—then reconcile against `nodes.conf`:

| Side & replayed record | `nodes.conf` state | Action after load |
| :--- | :--- | :--- |
| **S:** `Source PREPARE` (no `FINISH`) | Owns slots | Enter `SLOT_EXPORT_PREPARED`, lock, hide slots from gossip, block moving slots (`-TRYAGAIN`), answer `RESOLVE` with `PREPARED`. |
| **S:** `Source PREPARE` (no `FINISH`) | Slots gone | Enter `SLOT_EXPORT_COMMITTING`: fsync `FINISH success`, delete old keys, lift block, unlock. |
| **S:** `Source PREPARE + FINISH failed` | Owns slots | Closed `FAILED`; serve normally. |
| **S:** `Source PREPARE + FINISH success` | Slots gone / still owned | If gone: closed `SUCCESS`. If still owned: log `LL_WARNING` and enter `SLOT_EXPORT_PREPARED` until gossip moves slots off **S**. |
| **T:** `ESTABLISH` only, or `+ FINISH failed` | Any | Delete leftover keys in unowned moving slots; closed `FAILED`. |
| **T:** `Target PREPARE` (± `FINISH success`) | Owns all moving slots | Emit `FINISH success` if missing; closed `SUCCESS`. |
| **T:** `Target PREPARE` (± `FINISH success`) | Does not own all slots | Preserve hidden keys, enter `SLOT_IMPORT_RECOVERING_PREPARE`, wait for majority fresh `PONG`s, probe **S** via `RESOLVE`. |

## 4. Configuration and Operational Rules

One runtime-mutable config—**`cluster-slot-migration-durable-handover`** (default **`no`**)—controls durability. Each migration captures its shard's local mode at start.

| Mode | Primary disk wait | Awaited replica wait | Replica AOF required | Stale `READONLY` reads on S' | Replica `appendonly no` | Typical deployment |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **`no`** *(default)* | Target keys (`#5402` fix) | No | No | Allowed (legacy) | Allowed | Existing behavior |
| **`primary`** | Yes | No | No | Normal async lag | **Allowed** | Shared replicated storage or primary-only AOF |
| **`replica-applied`** | Yes | RAM applied (`GETACK *`) | No | **Blocked before grant** | **Allowed** | Shared storage needing no stale replica reads |
| **`replica-fsynced`** | Yes | Disk fsynced (`GETACK FSYNC`) | **Yes** (`appendfsync != no`) | **Blocked before grant** | **Refused** while open | Local-disk clusters (full failover safety) |

> **Note:** On local disks without shared storage, use **`replica-fsynced`** for mid-handover failover safety; `primary` and `replica-applied` protect primary restarts only.

### Preconditions and Operational Guardrails

* **Start preconditions (re-checked before `Target PREPARE` and `Source PREPARE`):** Durable handover enabled (`!= no`) on both shards, `AOF_ON`, `appendfsync != no`, `aof-use-rdb-preamble yes`, and `CLUSTER_OK`.
* **Awaited replicas (`replica-applied` / `replica-fsynced`):** Every promotable cluster replica (`!NOFAILOVER`, matched via `REPLCONF SET-CLUSTER-NODE-ID`) and every attached non-RDB-only replica must be `ONLINE` (failing preconditions if any is disconnected or in full sync), advertise durable-handover `REPLCONF capa` (also required in `primary`), and advertise active AOF fsync in `replica-fsynced`.
* **Blocked commands while `Target PREPARE` or `Source PREPARE` is open:** `FLUSHALL`/`FLUSHDB` (`-TRYAGAIN`), overlapping `CLUSTER SETSLOT`/`DELSLOTS`/`FLUSHSLOTS`/`MIGRATE`, `CLUSTER RESET SOFT`, `CLUSTER BUMPEPOCH` (deferred), and `CONFIG SET appendonly no` / `appendfsync no` / `aof-use-rdb-preamble no` (always refused on primaries; refused on replicas only in `replica-fsynced`). `CLUSTER CANCELSLOTMIGRATIONS` leaves open prepared jobs untouched; `CLUSTER RESET HARD` clears with `LL_WARNING`.
* **Manual failover, pauses, and full-shard drain:** Manual/shutdown `CLUSTER FAILOVER` is refused in transitional states (`WAIT_PREPARE`, `RECOVERING_PREPARE`, `COMMITTING`) and allowed on stably `Source PREPARED` **S** (deferring `FINISH` while `MFSTART` pauses replication). Migration pause uses `PAUSE_ACTIONS_SLOT_MIGRATION` (omitting `PAUSE_ACTION_REPLICA`), and `PREPARE`/`FINISH` defer while any external `PAUSE_ACTION_REPLICA` pause is active. On a full-shard drain (`cluster-allow-replica-migration yes`), **S** finishes Step 12 before turning into a replica.
* **Old replicas & 3rd-shard ownership:** Replicas lacking protocol capability fail preconditions and have `PSYNC` rejected during open `PREPARE`. If a 3rd shard `U` takes the slots, **S** runs Step 12 and **T** cleans up; migration socket closure is ignored once `PREPARE` is durable (recovery uses Cluster Bus `RESOLVE`).

### Trade-Offs

* **Latency:** Adds two durability gates (`tail + Target PREPARE` on **T**, `Source PREPARE` on **S**; none in Step 10). Immediate replica ACK-on-fsync in `beforeSleep()` avoids 1-second `everysec` timers, keeping healthy handovers to milliseconds.
* **Availability on crash:** Consistency-first. Because handover is forward-only after disclosure, if a peer shard disappears while `Source PREPARED`, moving slots return `-TRYAGAIN` past `postpone_deadline` until the peer shard recovers and completes the handover. Unrelated slots keep serving normally unless `cluster-require-full-coverage yes` triggers `CLUSTER_FAIL` during a simultaneous **S** failure and **T** outage.

## 5. Cluster-Bus Recovery and Observability

Because Valkey Cluster is peer-to-peer with no central coordinator, a node that restarts, fails over, or loses the `SYNCSLOTS` TCP socket with an open `Target PREPARE` (or `Source PREPARE`) queries the current primary of its peer shard over the cluster bus (`SLOT_MIGRATION_RESOLVE`, retrying every 1 s up to `cluster_node_timeout / 2`).

* **Peer targeting & validation:** Receivers accept queries only from a known primary in the expected peer shard. **T / T'** probes the highest-`configEpoch` primary in `source_shard_id` (automatically following failover from dead **S** to promoted **S'**, and waiting briefly if multiple primaries appear). **S / S'** discloses `PREPARED` only to the healthy highest-`configEpoch` primary of `target_shard_id`.
* **Fresh-`PONG` guard:** A freshly restarted primary with no record of `job` replies `PENDING` (never `UNKNOWN`) until it receives direct fresh `PONG`s from a majority of voting primaries (~100 ms).

### `RESOLVE` Replies

| Reply | When sent | Caller action |
| :--- | :--- | :--- |
| **`PENDING`** | Responder is loading, booting without majority fresh `PONG`s, in a transitional state (`WAIT_PREPARE_DURABLE`, pre-disclosure cancel, `COMMITTING`), or demoted to a replica. | Keep retrying every 1 s. |
| **`PREPARED (epoch)`** | Sent by **S / S'** in `SLOT_EXPORT_PREPARED`. Acts directly as the failover grant (no separate `REQUEST-FAILOVER` needed). | **T / T'** bumps `configEpoch` (`> epoch`), claims slots, unhides keys, broadcasts `PONG`, and writes `FINISH success`. |
| **`COMMITTED (owner, epoch)`** | Sent from `slots[]` (using the slots bitmap in `RESOLVE`) when another shard already owns the moving slots. | **S / S'** runs Step 12 cleanup. **T / T'** claims if `owner` is its own shard, or deletes hidden keys if a 3rd shard owns them. |
| **`ABORTED`** | Sent by **S / S'** when `job` explicitly failed before disclosure (`FAILED` history) and **S** still owns the slots. | **T / T'** deletes hidden keys and writes `FINISH failed`. |
| **`UNKNOWN`** | Job unknown and slots not moved (only sent after majority fresh `PONG`s clear the boot guard). | From **S → T** (with `SYNCSLOTS` socket closed): **T / T'** deletes hidden keys and writes `FINISH failed`. From **T → S**: **S / S'** stays `PREPARED` waiting for **T** to recover. |

### Observability

* `CLUSTER GETSLOTMIGRATIONS` exposes the handover state, active `durable_handover` mode, `waiting_on_replicas`, `prepared_since`, and `resolve_attempts`.
* `INFO cluster` adds `cluster_slot_migrations_source_prepared` and `cluster_slot_migrations_target_prepared`.
* Module completion events fire only after Step 10/12 or pre-disclosure cancel finishes, and crash recovery never emits a duplicate `STARTED` event.

## 6. Upgrade, Downgrade, and Protocol Reference

* **Rolling upgrade:** Upgrade all nodes with `cluster-slot-migration-durable-handover no` (activating the `#5402` fix immediately), verify AOF settings on primaries (and replicas for `replica-fsynced`), then enable the chosen mode cluster-wide.
* **Mixed-version safety:** Old **T** rejects `ESTABLISH ... DURABLE-HANDOVER`, new enabled **T** rejects `ESTABLISH` without it, and `REPLCONF GETACK *` / `GETACK FSYNC` are backwards-compatible.
* **Downgrade:** Every upgraded node writes `VALKEY082` headers (AOF base, `dump.rdb`, `DUMP` payloads), which a previous-version binary rejects under default `rdb-version-check strict`. First set `cluster-slot-migration-durable-handover no` everywhere and wait until `CLUSTER GETSLOTMIGRATIONS` shows zero active/open jobs (finished `success`/`failed` history is safe). Then use one of two paths:
  1. **Replica-based rolling downgrade (stays `strict`):** Attach previous-version replicas—which automatically receive `VALKEY081` over diskless sync via `replicaRdbVersion()` (`RDB_VERSION_MAP`)—fail over to them, and retire the newer nodes.
  2. **In-place downgrade (`rdb-version-check relaxed`):** With no rewrite or save running, run `BGREWRITEAOF` (and `BGSAVE` if `dump.rdb` is used) and confirm `ok` status to strip any `PREPARE` records and opcodes `240`/`241`. Boot the older binary once with `rdb-version-check relaxed` (loading still aborts if opcode `240` or `241` remained), run `BGREWRITEAOF`/`BGSAVE` there to rewrite headers as `VALKEY081`, then restore `strict`.
  Do not switch to `aof-use-rdb-preamble no` to skip the header—pure RESP base files omit module AUX data. During mixed-version downgrade, `RESTORE`/`MIGRATE` of v82 `DUMP` payloads onto older nodes also needs `relaxed`.
* **Design trade-off:** Making **S**'s disclosure of `Source PREPARE` (not a 3rd blocking `COMMIT` fsync on **T**) the decision point avoids re-copying data if **T** crashes after `PAUSED` and saves one fsync + RTT before **T** begins serving.

### Commands, RDB v82, and Wire Format

```bash
CLUSTER SYNCSLOTS ESTABLISH SOURCE <node-id> NAME <job> \
  SLOTSRANGE <s1 e1 ...> [DURABLE-HANDOVER SOURCESHARD <shard-id>]
CLUSTER SYNCSLOTS PREPARE ROLE <TARGET|SOURCE> NAME <job> \
  SOURCE <S-id> SOURCESHARD <S-shard-id> \
  TARGET <T-id> TARGETSHARD <T-shard-id> SLOTSRANGE <s1 e1 ...>
CLUSTER SYNCSLOTS FINISH STATE <success|failed> NAME <job> [MESSAGE <msg>]
```

* **AOF & RDB v82:** Records require `mustObeyClient(c)`. Bump `RDB_VERSION` `81 → 82`, register `{82, <release-version>}` in `RDB_VERSION_MAP` (`src/rdb.h`), fail serializing opcodes `240`/`241` when `rdbver < 82`, update `valkey-check-rdb`, and add `RDB_OPCODE_SLOT_IMPORT_PREPARE (240)` and `RDB_OPCODE_SLOT_EXPORT_PREPARE (241)` so `BGREWRITEAOF` and replica full sync preserve open `Target PREPARE` / `Source PREPARE` state.
* **Cluster-bus types `12` and `13` (`src/cluster_legacy.h`):** Fit inside existing 2096-byte `union clusterMsgData`:

```c
#define CLUSTERMSG_TYPE_SLOT_MIGRATION_RESOLVE       12
#define CLUSTERMSG_TYPE_SLOT_MIGRATION_RESOLVE_REPLY 13

typedef struct {
  char job_name[CLUSTER_NAMELEN];       /* 40 bytes */
  unsigned char slots[CLUSTER_SLOTS/8]; /* 2048 bytes: moving slots bitmap */
  uint8_t reserved[8];                  /* Padding */
} clusterMsgDataSlotMigrationResolve;   /* 2096 bytes */

/* Status: 0=COMMITTED, 1=ABORTED, 2=PENDING, 3=UNKNOWN, 4=PREPARED */
typedef struct {
  char job_name[CLUSTER_NAMELEN];       /* 40 bytes */
  char owner_id[CLUSTER_NAMELEN];       /* 40 bytes: owner or replier */
  uint64_t epoch;                       /* Network order: owner or replier configEpoch */
  uint8_t status;
  uint8_t reserved[7];
} clusterMsgDataSlotMigrationResolveReply; /* 96 bytes */
```

## 7. Testing Strategy

Cluster tests in `tests/unit/cluster/cluster-migrateslots-durable.tcl` add two `DEBUG SLOTMIGRATION` fault-injection hooks (gated by `enable-debug-command`): `HOLD-AT <point>|NONE` and `CRASH-AT <point>|NONE [TRUNCATE-UNFSYNCED]`. Every test asserts a single slot owner, exact `DEBUG DIGEST`, zero `-TRYAGAIN` on healthy handovers, and clean `owner_not_claiming_slot`.

Key test coverage:

* **Always-on `#5402` fix:** Replica-less target (no backlog) under `everysec` and `always` with `no-appendfsync-on-rewrite yes`, active rewrite child, and `TRUNCATE-UNFSYNCED`.
* **Returning old S after S' promotion:** Crash **S** while `Source PREPARED`, promote **S'**, restart old **S** (with and without AOF)—verify `PENDING` before majority fresh `PONG`s, same-shard demotion via direct `PONG` and relayed `UPDATE` without deleting keys, and **T** finishing against **S'**.
* **`FINISH`-before-`PONG` crash:** Crash **T** after `FINISH success` replicates and before `PONG` leaves the socket—verify live **T'** failover preserves keys across `verifyClusterConfigWithData()` and completes via `RESOLVE` (`PREPARED` or `COMMITTED` via slot bitmap).
* **Crash & recovery paths:** Target crash after `Target PREPARE` completing via `RESOLVE → PREPARED` without re-copy; pre-`Source PREPARE` **S** crash cleaning up `Target PREPARE` via safe `UNKNOWN`; **S** crash between `nodes.conf` and `FINISH success` completing `COMMITTING`; RDB v82 persistence across `BGREWRITEAOF` + `valkey-check-rdb`; concurrent `X ↔ Y` swap.
* **Partitions, replica modes & downgrade:** Lost awaited replica or minority partition in `WAIT_PREPARE_DURABLE` (pre-disclosure cancel, block held until acknowledged); mode matrix (`primary` / `replica-applied` / `replica-fsynced`) with `appendonly no` replicas (`CONFIG SET appendonly no`, **S'** `READONLY` blocking, old-replica rejection); both downgrade paths against a previous-version binary running `strict`.
* **Operational edge cases:** External `PAUSE_ACTION_REPLICA` pauses (`MFSTART`, `CLIENT PAUSE WRITE`, `SHUTDOWN`), `CLUSTER RESET`/`FORGET`, full-shard drain, double migration `S → T → U` + `DEBUG LOADAOF`, and `postpone_deadline` expiry.
