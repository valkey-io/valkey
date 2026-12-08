# Design Document: Durable Handover for Atomic Slot Migration

## 1. Problem, Goals, and Non-Goals

Atomic Slot Migration (`CLUSTER MIGRATESLOTS`, `design-docs/atomic-slot-migration.md`) moves a range of hash slots from a source primary (**S**) to a target primary (**T**). Their replicas (or promoted replicas) are written **S'** and **T'**.

Today, the final ownership handoff is not crash-safe for three reasons:

* **S forgets it handed off the slots:** S writes nothing to disk when it grants failover. If S's timer expires or S restarts, S resumes serving the slots even though **T** may already own them—causing split-brain and lost writes.
* **T claims ownership before AOF persistence completes (Issue `#5402`):** Under `appendfsync everysec`, **T** can announce ownership while copied keys are still unfsynced in memory; **S** deletes its copy, and power loss on **T** leaves **T** owning empty slots. Under `appendfsync always`, imported keys were already fsynced in earlier `beforeSleep()` passes, but `nodes.conf` saves before `beforeSleep()` flushes `SYNCSLOTS FINISH` (and keys can also remain unfsynced when `no-appendfsync-on-rewrite yes` is active during a rewrite).
* **Stale reads on S during handoff:** S pauses writes during handover, but S and its `READONLY` replicas keep serving stale reads after **T** has accepted newer writes.

### Proposed Solution (Two Parts)

1. **Always-on target safety fix:** Whenever AOF is enabled (`appendfsync always` or `everysec`), **T** waits for its own disk (`fsync`) to finish saving the copied keys before asking **S** to hand over the slots. This closes Issue `#5402` by default with zero new AOF records or availability changes on **S**.
2. **Opt-in durable handover (`cluster-slot-migration-durable-handover`):** A single enum config (`no | primary | replica-applied | replica-fsynced`, default `no`) that makes both shards write durable receipts to their AOF log so neither side can forget the handoff across crashes, restarts, or failovers—completing without re-copying data if **T** fails after **S** pauses.

### Non-Goals

* **Arbitrary network partitions:** Valkey Cluster uses asynchronous gossip without cluster-wide consensus; minority partitions are mitigated during handover by `CLUSTER_OK` and the `> 2 × cluster-node-timeout` replica-exclusion rule ([Section 3](#3-core-safety-rules-and-crash-recovery), Rule 5).
* **Stale replicas elected after missing records:** Preventing stale-replica elections requires quorum replication; however, this design prevents a stale replica from falsely resuming **S** or deleting already-served keys on **T** ([Section 5](#5-recovery-over-the-cluster-bus-and-operator-override)).
* **Full client-write durability under `everysec`/`no`, or pre-`SNAPSHOT-EOF` streaming changes:** `appendfsync no` is refused on primaries in durable mode (and on replicas in `replica-fsynced`).
* **Cluster v2 or replication-layer consensus (PacificA):** Targets `src/cluster_legacy.c`, while keeping the AOF/RDB records and replica-ack seam composable with future replication-layer durability ([Section 6](#6-upgrade-compatibility-and-protocol-reference)).

## 2. How Durable Handover Works

Durable handover is a two-receipt handshake between **S** and **T**:

* **T** writes a **`READY`** receipt: *"All copied keys are saved on disk; I will not delete them on my own unless S confirms the move did not prepare."*
* **S** writes a **`PREPARE`** receipt (**Point of No Return**): *"I am handing these slots to T, stopping reads and writes on them, and I will never cancel on my own."*

```mermaid
sequenceDiagram
  autonumber
  participant S as Source Shard (S, S')
  participant T as Target Shard (T, T')

  S->>T: 1. ESTABLISH (durable handover, SOURCESHARD)
  T-->>S: +OK (preconditions verified, mode captured)
  S->>T: 2. Copy snapshot + live updates + SNAPSHOT-EOF
  Note over T: 3. Bulk disk wait (S is not paused yet)<br/>Wait for T (and eligible T' per config) to sync snapshot
  T->>S: 4. REQUEST-PAUSE
  Note over S: Pause client writes on S (keep replication flowing)
  S->>T: 5. PAUSED
  Note over T: 6. Target READY:<br/>Lock handover, freeze T.configEpoch,<br/>write READY, wait for T (and eligible T' per config)
  T->>S: 7. REQUEST-FAILOVER (T_curEpoch)
  Note over S: 8. Source PREPARE (POINT OF NO RETURN):<br/>Verify lock/pause/replicas/CLUSTER_OK (else reject);<br/>lock, freeze E_S, set E_commit, block/omit slots, unpause node,<br/>write PREPARE, wait for S (and eligible S' per config)
  S->>T: 9. FAILOVER-GRANTED (E_S, E_commit)
  Note over T: 10. Target Takeover (no extra AOF fsync gate):<br/>Verify no fence/3rd owner, claim at max(configEpoch, E_commit),<br/>save nodes.conf, unhide keys, PONG, write FINISH success, unlock
  T-->>S: 11. PONG (cluster gossip: T owns the slots)
  Note over S: 12. Source Cleanup:<br/>Save nodes.conf FIRST, fsync FINISH success SECOND,<br/>delete old keys, redirect waiting clients (-MOVED), unlock
```

*Figure 1: End-to-end durable handover (`T-READY` + `S-PREPARE`-decides). Replica waits use `REPLCONF GETACK *` (`repl_ack_off`) in `replica-applied`, `REPLCONF GETACK FSYNC` (`repl_aof_off`) in `replica-fsynced`, and are skipped in `primary`.*

### Step-by-Step Walkthrough

1. **Copy data and flush the bulk snapshot (Steps 1–3):** Both shards check preconditions ([Section 4](#4-configuration-modes-and-operational-rules)), capture their local config mode, and stream the snapshot as today. After `SNAPSHOT-EOF`, **T** waits until its local AOF `fsync` (and eligible replicas, if configured) covers the bulk data (`bulk_offset`). Because **S** is not paused yet, large migrations do not risk timing out **S**'s write pause; the wait fails only if progress stalls for `repl-timeout` or an awaited replica disconnects.
2. **Pause S and record `READY` on T (Steps 4–6):** **S** briefly pauses client writes using `PAUSE_ACTIONS_SLOT_MIGRATION` (keeping replication flowing) and sends `PAUSED`. **T** checks preconditions and its handover lock, freezes its version number (`myself->configEpoch`), appends `SYNCSLOTS READY` to its AOF and replication stream, and waits (up to `cluster-manual-failover-timeout * 2`) for one durability flush covering both the final tail keys and `READY`.
   * If `WAIT_READY_DURABLE` fails or times out *before* **T** sends `REQUEST-FAILOVER`, **T** cancels cleanly by propagating and fsyncing `SYNCSLOTS FINISH STATE failed`, deleting hidden keys, and unlocking.
   * Once durable and `CLUSTER_OK`, **T** sends `REQUEST-FAILOVER EPOCH <T_curEpoch>` and enters `SLOT_IMPORT_READY`—**never deleting copied keys unilaterally afterward**.
3. **Record `PREPARE` on S — Point of No Return (Steps 7–9):** When `REQUEST-FAILOVER` arrives, **S** checks that its handover lock is free, it is still paused and `CLUSTER_OK`, no external `PAUSE_ACTION_REPLICA` pause is active, and online replicas still meet preconditions. If any check fails *before* writing `PREPARE`, **S** records `FAILED`, replies `SYNCSLOTS FAILOVER-REJECTED`, and unpauses so **T** cleans up immediately.
   * Otherwise, **S** locks its handover state, freezes its own epoch at `E_S`, sets `E_commit = max(server.cluster->currentEpoch, T_curEpoch, E_S) + 1` (strictly exceeding `E_S`, **T**'s epoch, and **S**'s current epoch), omits the moving slots from `hdr->myslots` and `clusterSendUpdate()`, releases the node-wide write pause so unrelated slots continue, and activates per-slot postponing/blocking on the moving slots.
   * **Client handling during handoff:** Instead of returning immediate errors, **S** (and **S'**) postpones reads and writes for moving slots via `blockPostponeClient(c)` up to `postpone_deadline = mstime() + cluster-manual-failover-timeout * 2`. On a healthy handoff, those clients wake up milliseconds later and receive clean `-MOVED` redirects to **T** (zero errors). Only if a crash keeps the handoff stuck past the deadline (or on boot/promotion, where `postpone_deadline = 0`) do clients receive `-TRYAGAIN`.
   * **S** writes `SYNCSLOTS PREPARE` to AOF and replication and waits in `WAIT_PREPARE_DURABLE` for its local disk (and eligible **S'** per config) while `CLUSTER_OK`. **Once `PREPARE` is persisted, S never aborts unilaterally** (only emergency operator `ABORT FORCE` can override). When ready, **S** broadcasts `PONG`, queues `FAILOVER-GRANTED (E_S, E_commit)`, and enters `SLOT_EXPORT_PREPARED`.
4. **Claim on T and clean up on S (Steps 10–12):**
   * Because **T** already synced all keys and `READY` in Step 6, **T** needs **no extra AOF fsync** before taking over. **T** checks that no node in `source_shard_id` claims the slots at `> E_S` (without `owner_not_claiming_slot`) and no 3rd shard owns them at `> E_commit` (if a source-shard node claims the slots in gossip, **T** confirms `ABORTED` or safe `UNKNOWN` via `RESOLVE` to the highest-epoch primary before deleting unserved keys, emitting `FINISH failed`, and unlocking). **T** then claims the slots at `max(myself->configEpoch, E_commit)` (never `currentEpoch + 1`), sync-fsyncs `nodes.conf`, reveals the keys, broadcasts `PONG`, emits `SYNCSLOTS FINISH STATE success`, and unlocks.
   * Once **S** learns via gossip or `RESOLVE COMMITTED` that **T**'s shard (or a 3rd shard at `>= E_commit`) owns all moving slots, **S** executes in strict order: (1) apply owner and sync-fsync `nodes.conf`; (2) propagate and locally fsync `FINISH success`; (3) delete its old keys, lift the slot block (redirecting postponed clients with `-MOVED`), and unlock.

## 3. Core Safety Rules and Crash Recovery

Valkey stores **data and receipts** in the **AOF** and **slot ownership** in **`nodes.conf`**. Because those are two separate files—and cluster nodes communicate asynchronously—six rules keep every crash, failover, and restart safe:

1. **Always save `nodes.conf` before writing `FINISH`, and delete keys last:** A crash before `FINISH` leaves the receipt open so restart finishes the step cleanly; a crash after `FINISH` already has the matching `nodes.conf` on disk.
2. **Never close `FINISH success` until your cluster map confirms ownership:** Inside `beforeSleep()` (`src/server.c`), `flushAppendOnlyFile()` and replication writes (`handleClientsWithPendingWrites()`) run *before* queued cluster-bus `PONG`s leave the network socket (`src/cluster_legacy.c`). If **T** crashes in that split second, a promoted replica **T'** (or a node replaying a shared AOF against its local `nodes.conf`) sees `FINISH success` while `nodes.conf` still maps the slots to **S**—causing `verifyClusterConfigWithData()` to delete all migrated keys. **Rule:** Keep `READY` pending (`READY_ON_PRIMARY` / `RECOVERING_READY`, preserving keys across `verifyClusterConfigWithData()`) even after `FINISH success`, until `server.cluster->slots[]` shows this shard owns all moving slots at `>= E_commit`. Apply the mirror rule on live **S'**: keep `PREPARED_ON_PRIMARY` open across replicated `FINISH success` until gossip moves slots off `myself->replicaof`.
3. **Version-number freeze, epoch fence, and `owner_not_claiming_slot` fix:** Freezing **S** at `E_S` and having **T** claim at `max(configEpoch, E_commit)` lets the cluster accept **T** (and promoted **S'** accepts **T**'s shard via `clusterSlotFailoverGranted()`). On emergency operator `ABORT` / `ABORT FORCE`, **S** computes `E_abort = max(currentEpoch, E_commit) + 1` and first writes and fsyncs a replicated `SYNCSLOTS ABORTING` record (carrying `E_abort`) to AOF and replication (waiting for eligible replicas per active mode, or proceeding past dead replicas after the partition window under `FORCE`) before bumping `configEpoch` to `E_abort` in `nodes.conf` and fsyncing `FINISH failed`. The abort takes effect only when `E_abort` is saved in `nodes.conf`; if **T** (or a 3rd shard at `>= E_commit`) claims the moving slots before that save, **S** cancels the abort and completes the normal commit instead (Step 12). If **S** dies mid-abort and **S'** promotes, **S'** inherits `SLOT_EXPORT_ABORTING` and finishes the abort; any node restarting with open `ABORTING` keeps moving slots omitted and replies `PENDING` until majority fresh `PONG`s confirm it is still its shard's primary and no other shard owns the slots before resuming. To ensure other nodes accept **S**'s re-advertised slots after an abort, `clusterProcessPacket()` must call `clusterUpdateSlotsConfigWith()` whenever any slot claimed in `msg->myslots` has `owner_not_claiming_slot` set for `sender` (not only when `memcmp(sender->slots, msg->myslots) != 0`).
4. **One handover at a time per node (no deadlocks):** If Node X migrates to Node Y while Node Y migrates to Node X, freezing both epochs simultaneously would deadlock both claims. **Rule:** A node holds at most one active handover critical section at a time across both export (`WAIT_PREPARE`..`ABORTING`) and import (`WAIT_READY`..`RECOVERING_READY`), breaking symmetry on concurrent swaps by letting the lexicographically smaller `source_node_id` proceed first with small random retry backoff.
5. **Wait out partitions before skipping a replica, and verify majority on restart:** Cluster failure detection (`CLUSTER_FAIL`) can take up to `1.5 × cluster-node-timeout`. Pre-decision (`WAIT_READY`), an awaited-replica disconnect fails cleanly. In `WAIT_PREPARE_DURABLE` (`replica-applied` / `replica-fsynced`), **S** may stop waiting on a disconnected or stalled replica only after `> max(repl-timeout, 2 × cluster-node-timeout)` (or `cluster-ping-interval + cluster-node-timeout` if raised) **and** while `CLUSTER_OK`—and without disconnecting it (avoiding `PSYNC` re-loops while keeping `PREPARE` in replica memory). On restart, **T** waits for a dedicated **direct fresh-`PONG` marker** (cleared at boot, set only by a `PONG` arriving on that peer's own link—never by `nodes.conf` load or third-party gossip) from a majority of voting primaries (`(size/2)+1`) before probing **S**, ensuring **T** demotes if **T'** already won failover.
6. **Promoted replica always demotes its old primary (`src/cluster_legacy.c`):** Because a promoted **S'** hides prepared moving slots from outgoing `hdr->myslots`, a returning old **S** loses its other slots to **S'** while keeping the hidden moving slots—leaving `cur_primary->numslots > 0`, which prevents Valkey's existing `clusterUpdateSlotsConfigWith()` check from demoting old **S** and leaves two primaries in `source_shard_id`. **Rule:** Whenever a node receives a packet from another primary in its **same shard** (`are_in_same_shard && sender != cur_primary && nodeIsPrimary(sender)`) with a strictly higher `configEpoch` (`senderConfigEpoch > nodeEpoch(cur_primary)`), it unconditionally rebinds any remaining slots still assigned to `cur_primary` (the hidden prepared slots, setting `owner_not_claiming_slot` on them) to `sender` and **demotes the old primary to a replica of `sender`** (even if 100% of the shard's slots were prepared and hidden), skipping `delete_dirty_slots` and clearing local export state. This rule also applies when a node learns of the higher-epoch same-shard primary via a relayed `UPDATE` packet (not only direct `PING`/`PONG`). It is an unconditional cluster-bus change in `src/cluster_legacy.c` (active regardless of `cluster-slot-migration-durable-handover`, and also required for manual failover of a prepared **S**).

### What Happens When Things Crash

| What crashed / failed | What happens next | Result |
| :--- | :--- | :--- |
| **Crash before T sends `REQUEST-FAILOVER`**, or **S rejects before `PREPARE`** | **T** fsyncs `FINISH failed`, deletes hidden keys, unlocks; **S** unpauses. | **S** keeps slots (no data lost). |
| **S crashes before writing `PREPARE`** (after **T** wrote `READY`) | Restarted **S** confirms primaryship via majority fresh PONGs, owns slots with no `PREPARE`, replies `UNKNOWN`; **T** (`!finish_replayed`, socket closed) safely deletes unserved keys. | **S** keeps slots (no data lost). |
| **T crashes after `READY`** while **S** wrote `PREPARE` (restart or **T'** failover) | **T** (or **T'**) sees `READY` on disk (already locally durable on restart; waits local fsync if AOF on during live failover), keeps keys hidden, probes **S**, gets `PREPARED (E_S, E_commit)`, claims slots. | **T / T'** owns slots (**no re-copy needed**). |
| **T crashes right after `FINISH success`, before `PONG` leaves** | **T'** keeps `READY` pending because `slots[]` doesn't show ownership yet, probes **S**, gets `PREPARED` (or `COMMITTED` via slot bitmap even if **S** restarted), claims slots. | **T'** owns slots (zero data loss). |
| **S dies after `PREPARE` (`S'` promotes), then old S restarts** | **S'** inherits `PREPARED`, hides slots, accepts **T**'s claim. Old **S** replies `PENDING` until majority fresh PONGs, hears **S'** (same shard, higher epoch), transfers hidden slots to **S'**, and demotes to replica. | Single primary **S'**; **T** finishes cleanly. |
| **S crashes during cleanup** (after `nodes.conf`, before `FINISH`) | **S** restarts with `PREPARE` open and slots gone from `nodes.conf`, enters `COMMITTING`, fsyncs `FINISH success`, deletes leftover keys. | **T** owns slots (no empty slots served). |
| **S / S' crashes mid-operator `ABORT FORCE`**, or slow **T** wakes later | `SYNCSLOTS ABORTING` (replicated with `E_abort`) lets whichever primary survives (**S** or promoted **S'**) confirm primaryship via majority fresh PONGs, sync `nodes.conf` at `E_abort` (resuming `ABORTING`), and fsync `FINISH failed`; `E_abort > E_commit` fences out slow **T**. | **S / S'** keeps slots (fence holds). |

*Always-on target safety fix (`#5402`):* Even when durable handover is `no`, **T** fixes `replicationFeedStreamFromSlotImport()` (`src/replication.c`) to advance `server.primary_repl_offset` when `server.repl_backlog == NULL` and AOF is on, waits for local bulk (`SNAPSHOT-EOF`) and tail (`PAUSED`) `fsync`, and schedules off-thread `aof_background_fsync(server.aof_fd)` under both `everysec` and `always` whenever `no-appendfsync-on-rewrite yes` and an active rewrite child would skip main-thread fsync.

### AOF Replay Tables (Startup Recovery)

On startup, Valkey replays AOF/RDB records passively (never mutating `slots[]` or `configEpoch` during load, ignoring mismatched `SOURCESHARD`/`TARGETSHARD`, marking loaded records `local_durable = true`, and honoring them even if durable handover is later set to `no`), then reconciles against `nodes.conf`:

#### Source-Side AOF Replay

| Replayed (`SOURCESHARD` match) | `nodes.conf` state | Action after load |
| :--- | :--- | :--- |
| `PREPARE + ABORTING` (no `FINISH`) | Owns slots | **`SLOT_EXPORT_ABORTING`:** keep slots omitted & reply `PENDING` until majority fresh `PONG`s confirm primaryship and no other owner, then sync `nodes.conf` (`>= E_abort`), fsync `FINISH failed`, lift block, `PONG`. |
| `PREPARE` (no `ABORTING`/`FINISH`) | Owns slots | **`SLOT_EXPORT_PREPARED`** (`postpone_deadline = 0`, `local_durable = true`), lock, omit slots, query **T**. |
| `PREPARE (± ABORTING)` (no `FINISH`) | Slots gone | **`SLOT_EXPORT_COMMITTING`:** fsync `FINISH success`, delete keys, lift block. |
| `PREPARE` + `FINISH failed` | Owns slots | Closed `FAILED`; serve normally. |
| `PREPARE` + `FINISH success` | Slots gone | Closed `SUCCESS`. |
| `PREPARE` + `FINISH success` | Still owns slots (`FINISH`-before-gossip) | Log `LL_WARNING`; enter **`SLOT_EXPORT_PREPARED`** rather than serving potentially emptied slots. |

#### Target-Side AOF Replay

| Replayed (`TARGETSHARD` match) | `nodes.conf` state | Action after load |
| :--- | :--- | :--- |
| `ESTABLISH` only | Any | Existing `clusterCleanSlotImportsAfterLoad()`: abort & delete hidden keys. |
| `READY` (± `FINISH success`) | `myself` owns all moving slots | Emit `FINISH success` if missing; closed `SUCCESS`. |
| `READY` (± `FINISH success`) | `myself` does **not** own all moving slots | Preserve hidden keys across `verifyClusterConfigWithData()`, lock, enter **`SLOT_IMPORT_RECOVERING_READY`** (`local_durable = true`, `finish_replayed` set if `FINISH success` seen), wait fresh majority PONGs, probe **S**. |
| `READY` or `ESTABLISH` + `FINISH failed` | Any | Closed `FAILED`; delete leftover keys in unowned moving slots. |

## 4. Configuration Modes and Operational Rules

One runtime-mutable setting—**`cluster-slot-migration-durable-handover`** (default **`no`**)—controls both durable handover and how strictly each shard waits for replicas. Each migration captures its local shard's mode at `MIGRATESLOTS` / `ESTABLISH`.

| Mode | Waits on primary disk? | Waits on eligible replicas? | Replica AOF required? | Stale `READONLY` reads on S' | Replica `CONFIG SET appendonly no` | When to use |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **`no`** *(default)* | Target keys only (`#5402` fix) | No | No | Allowed (legacy) | Allowed | Default / existing behavior |
| **`primary`** | Yes | No | No | Normal async replica lag | **Allowed** | Shared replicated storage (replicas run `appendonly no`) or primary-only AOF |
| **`replica-applied`** | Yes | Yes, applied in RAM (`GETACK *`) | No | **Blocked before grant** | **Allowed** | Shared storage where read replicas must not serve stale reads |
| **`replica-fsynced`** | Yes | Yes, saved to disk (`GETACK FSYNC`) | **Yes** (`appendfsync != no`) | **Blocked before grant** | **Refused** while open | Standard local-disk clusters (full failover durability) |

> **Important:** On local-disk clusters without shared storage, `primary` and `replica-applied` protect against primary restarts, **not** mid-handover shard failovers. Use **`replica-fsynced`** for failover safety on local disks.

### Preconditions, Eligible Replicas, and Admin Guardrails

* **Start preconditions (re-checked before `READY` and `PREPARE`):** Both **S** and **T** must have durable handover enabled (`!= no`; each shard enforces its own replica level independently), `server.aof_state == AOF_ON`, `appendfsync != no`, `aof-use-rdb-preamble yes`, and `CLUSTER_OK`.
* **Eligible replicas:** Local-shard clients in `server.replicas` with `repl_state == REPLICA_STATE_ONLINE`, `!flag.pre_psync`, and `!flag.repl_rdbonly`. Across all three active modes, every eligible replica must advertise durable-handover protocol support (`RDB_VERSION 82`, `READY`/`PREPARE`, `GETACK FSYNC`) via `REPLCONF capa`; in `replica-fsynced`, they must also advertise active AOF fsync (`AOF_ON`, `appendfsync != no`). Replicas still in full sync (`WAIT_BGSAVE_*`, `SEND_BULK`, `BG_RDB_LOAD`) are not waited on and receive state via RDB v82 or the post-fork stream.
* **Old-version replicas:** Replicas lacking durable-handover protocol support fail preconditions at start and have `PSYNC` rejected while `READY` or `PREPARE` is open (across all three active modes) so they never encounter `READY`, `PREPARE`, or RDB v82 opcodes.
* **`CLUSTER FAILOVER` and full-shard drain ordering:** Manual or shutdown failover is **refused** during `WAIT_READY`, `READY`, `RECOVERING_READY`, `WAIT_PREPARE`, `COMMITTING`, and `ABORTING`; it is **allowed** on **S** once stably `PREPARED` (deferring `FINISH` while `MFSTART` pauses replication so **S'** cleanly inherits `PREPARED`). Under `cluster-allow-replica-migration yes`, when **S** drains its last slot, **S** completes Step 12 (`nodes.conf` sync, `FINISH success` fsync, and key deletion) before reconfiguring as a replica.
* **Pause handling:** Use `PAUSE_ACTIONS_SLOT_MIGRATION` (`CLIENT_WRITE | EXPIRE | EVICT`, omitting `PAUSE_ACTION_REPLICA`, retaining `server.server_del_keys_in_slot` for `delKeysInSlot()`). Defer emitting `READY`, `PREPARE`, or `FINISH` whenever an external `PAUSE_ACTION_REPLICA` pause (`MFSTART`, `CLIENT PAUSE WRITE`, graceful `SHUTDOWN`) is active.

### Unilateral Events Reference Table

| Event | Before decision (`WAIT_BULK`, `WAIT_READY`, `FAILOVER_PAUSED`) | Prepared on S / S' (`WAIT_PREPARE`, `PREPARED`, `PREPARED_ON_PRIMARY`) | Ready on T / T' (`READY`, `RECOVERING_READY`, `READY_ON_PRIMARY`) |
| :--- | :--- | :--- | :--- |
| **`FLUSHALL` / `FLUSHDB`** | Fails cleanly (`FINISH failed` if `READY` written). | **Refused** (`-TRYAGAIN`). | **Refused** (`-TRYAGAIN`). |
| **`CLUSTER SETSLOT` / `DELSLOTS` / `FLUSHSLOTS` / `MIGRATE`** | Refused for overlapping slots. | **Refused** for prepared slots. | **Refused** for ready slots. |
| **`CLUSTER BUMPEPOCH` / collision bump** | Normal before `WAIT_READY`; deferred from `WAIT_READY`. | **Refused / deferred** on **S**. | **Refused / deferred** on **T**. |
| **`CLUSTER CANCELSLOTMIGRATIONS`** | Cancels normally. | Leaves prepared exports untouched; directs to `RESOLVESLOTMIGRATION`. | Leaves `READY` untouched; directs to `RESOLVESLOTMIGRATION`. |
| **Manual / shutdown `CLUSTER FAILOVER`** | Fails pre-decision job first. | Refused in `WAIT_PREPARE`/`COMMITTING`/`ABORTING`; allowed in `PREPARED`. | **Refused** in `WAIT_READY`/`READY`/`RECOVERING_READY`. |
| **`CLUSTER RESET` (`SOFT` / `HARD`)** | Fails pre-decision jobs first. | `SOFT`: refused. `HARD`: clears (`LL_WARNING`). | `SOFT`: refused. `HARD`: clears (`LL_WARNING`). |
| **`CLUSTER FORGET` of peer** | Fails cleanly. | All peer-shard nodes forgotten → `RESOLVESLOTMIGRATION` without `FORCE`. | Same on **T** if all `source_shard_id` nodes forgotten. |
| **Old-version / non-AOF replica attaching** | Re-checked before `READY`/`PREPARE`; fails cleanly. | **Reject `PSYNC`** if lacking protocol capa (all modes). Non-AOF new replica logs `LL_WARNING` & excluded in `replica-fsynced`; normal in `primary`/`replica-applied`. | Same on **T** / **T'**. |
| **`CONFIG SET appendonly no`, `appendfsync no`, or `aof-use-rdb-preamble no`** | Refused on primaries; on replicas refused only in `replica-fsynced`. | Refused on primaries; on replicas refused only in `replica-fsynced`. | Refused on primaries; on replicas refused only in `replica-fsynced`. |
| **3rd shard `U` owns slots / socket close** | Fails job as today. | `U` at `>= E_commit` → commit (Step 12); socket close ignored (uses `RESOLVE`). | `U` at `> E_commit` (or `E_commit` unknown) → abort; socket close ignored (uses `RESOLVE`). |

### Key Trade-Offs

* **Latency:** Adds two durability gates (`tail + READY` on **T**, `PREPARE` on **S**; no extra fsync in Step 10). `REPLCONF GETACK *` / `GETACK FSYNC` (with immediate replica ACK-on-fsync in `beforeSleep()`) avoids 1-second `everysec` timers, keeping healthy handovers to milliseconds.
* **Availability on crash:** Deliberate consistency-first trade-off. If a peer shard disappears after `PREPARE`, moving slots return `-TRYAGAIN` after the postpone deadline until the peer recovers or an operator resolves; unrelated slots continue serving normally (unless `cluster-require-full-coverage yes` triggers `CLUSTER_FAIL` when **S** fails while **T** is simultaneously unreachable).

## 5. Recovery Over the Cluster Bus and Operator Override

When a node restarts, fails over, or loses the migration socket while holding an open `READY` or `PREPARE` receipt, it queries the peer shard over the cluster bus (`SLOT_MIGRATION_RESOLVE`, carrying `job_name` and a 2048-byte moving-slot bitmap, retrying every 1s with backoff capped at `cluster_node_timeout / 2`):

* **Who may send `RESOLVE` (validation):** Receivers accept queries only from a known primary belonging to the expected peer shard (`target_shard_id` on **S**, `source_shard_id` on **T**; or any known primary for read-only slot-ownership checks on unknown jobs). Unverified senders are ignored.
* **Target selection & booting-primary guard (protecting against returning old S):**
  * **T** always sends `RESOLVE` to the **highest-`configEpoch` primary** in `source_shard_id`; if multiple primaries temporarily appear in `source_shard_id`, **T** waits rather than acting on `UNKNOWN` from a lower-epoch node.
  * A freshly restarted primary with no record of `job` replies **`PENDING`** (never `UNKNOWN`) until it has received direct fresh `PONG`s from a majority of voting primaries (`(size/2)+1`), confirming no replica in its shard took over.
* **How callers act on replies:**
  * **`PENDING`:** Keep retrying.
  * **`PREPARED (E_S, E_commit)`:** **T**/**T'** claims the slots at `max(configEpoch, E_commit)`.
  * **`COMMITTED (owner, epoch)`:** Sent **only** from `server.cluster->slots[]` (never job history alone). **S** runs Step 12 cleanup; **T'** claims if `owner` is in its own shard, or aborts if a 3rd shard owns the slots.
  * **`ABORTED`:** **T** deletes hidden keys. (Once **S** persists `PREPARE`, **S** never aborts automatically on `ABORTED` or `UNKNOWN`; it logs `LL_WARNING` and awaits an operator.)
  * **`UNKNOWN`:** From **T → S**, **S** stays `PREPARED` for an operator. From **S → T** (only after **S** confirmed primaryship via majority fresh PONGs), if **T** has `finish_replayed == false` and the migration socket is closed, **T** safely deletes hidden keys and emits `FINISH failed`; if `finish_replayed == true`, **T** stays blocked for an operator.

### `RESOLVE` Response Reference Tables

#### Target-Shard (T) `RESOLVE` Responses

| T's state for `job_name` / `slots` bitmap | Action | Reply |
| :--- | :--- | :--- |
| Loading, booting without majority fresh PONGs, `WAIT_READY`, `RECOVERING_READY`, `CLEANING_UP`, or demoted | None | `PENDING` |
| Live `SLOT_IMPORT_READY` (`FAILOVER-GRANTED` dropped) | Immediately send `RESOLVE` back to **S** | `PENDING` |
| `slots[]` assigns all moving slots to `myself` (or 3rd shard `U`) at `>= E_commit` | None | `COMMITTED` (`owner`, `owner->configEpoch`) |
| Open before `READY` (`WAIT_ACK`..`WAIT_BULK`) or durable `FAILED` history | Abort & clean up if open | `ABORTED` (`myself`, `configEpoch`) |
| Unknown job (and slots not owned by `myself` or 3rd shard) | None (no AOF write) | `UNKNOWN` (**S** stays `PREPARED` for operator) |

#### Source-Shard (S) `RESOLVE` Responses

| S's state for `job_name` / `slots` bitmap | Action | Reply |
| :--- | :--- | :--- |
| Loading, booting without majority fresh PONGs, `FAILOVER_PAUSED`, `WAIT_PREPARE`, `COMMITTING`, `ABORTING`, or demoted | None | `PENDING` |
| `SLOT_EXPORT_PREPARED` | Stay `PREPARED` | `PREPARED` (`myself`, `epoch = E_commit`, `source_epoch = E_S`) |
| `slots[]` assigns all moving slots to another shard `owner` (even if history evicted) | None | `COMMITTED` (`owner`, `owner->configEpoch`) |
| `FAILED` history (pre-`PREPARE` reject or operator `ABORT FORCE`) | None | `ABORTED` (`myself`, `configEpoch`) |
| Unknown job (and `myself` still owns moving slots, after majority fresh PONGs) | None (no AOF write) | `UNKNOWN` (`myself`, `configEpoch`) |

### Emergency Operator Override and Observability

```bash
CLUSTER RESOLVESLOTMIGRATION <job-name> ABORT|COMMIT [FORCE]
```

* **Where accepted & safety guard:** Accepted on **S**/**S'** (`WAIT_PREPARE` / `PREPARED`) and on **T**/**T'** (`READY` / `RECOVERING_READY`). By default, refused unless zero nodes of the peer shard remain in the local cluster table (`CLUSTER FORGET`); `FORCE` overrides for disaster recovery and logs an `LL_WARNING`.
* **Actions:** On **S**, `ABORT` computes `E_abort = max(currentEpoch, E_commit) + 1`, propagates and fsyncs `SYNCSLOTS ABORTING` (with `E_abort`; waiting on eligible replicas per mode, or proceeding past dead replicas after the partition window under `FORCE`), syncs `nodes.conf` at `max(configEpoch, E_abort)`, fsyncs `FINISH failed`, lifts the block, and broadcasts `PONG` (the abort takes effect when `E_abort` is saved in `nodes.conf`; if **T** claims the slots before that save, **S** completes the normal commit instead); `COMMIT` calls `clusterDelSlot()`, syncs `nodes.conf`, fsyncs `FINISH success`, deletes keys, and lifts the block. On **T**, `COMMIT` claims at `max(configEpoch, E_commit)` (or `currentEpoch + 1` if `E_commit` unknown), syncs `nodes.conf`, unhides keys, broadcasts `PONG`, and emits `FINISH success`; `ABORT` deletes hidden keys, emits `FINISH failed`, and unlocks.
* **Observability & module events:** `CLUSTER GETSLOTMIGRATIONS` exposes the handover states, active `durable_handover` mode (`no | primary | replica-applied | replica-fsynced`), `commit_epoch`, `waiting_on_replicas`, `prepared_since`, and `resolve_attempts`. `INFO cluster` adds `cluster_slot_migrations_prepared` and `cluster_slot_migrations_ready`. Module completion events (`VALKEYMODULE_EVENT_ATOMIC_SLOT_MIGRATION`) fire only after Step 10/12 or abort completes; recovery never emits duplicate `STARTED` events.

## 6. Upgrade, Compatibility, and Protocol Reference

* **Rolling upgrade:** (1) Upgrade all binaries with `cluster-slot-migration-durable-handover no` (the always-on `#5402` target safety fix activates immediately); (2) verify `appendonly yes`, `appendfsync always|everysec`, and `aof-use-rdb-preamble yes` on primaries (and replicas for `replica-fsynced`); (3) enable `replica-fsynced`, `replica-applied`, or `primary` cluster-wide.
* **Mixed-version safety:** Old **T** rejects `ESTABLISH ... DURABLE-HANDOVER`; enabled new **T** rejects `ESTABLISH` without it; old replicas fail preconditions and have `PSYNC` rejected during open `READY`/`PREPARE`. `REPLCONF GETACK *` and `GETACK FSYNC` are backwards-compatible (`src/replication.c` ignores `GETACK`'s argument on old replicas).
* **Downgrade:** Set `no` everywhere, wait until `CLUSTER GETSLOTMIGRATIONS` shows zero active/ready/prepared jobs, run `BGREWRITEAOF` on nodes that ran durable migrations (stripping `READY`/`PREPARE`/`ABORTING` and RDB v82 opcodes), then downgrade.
* **Why `T-READY` + `S-PREPARE`-decides:** Compared to making **T**'s `COMMIT` the decision point, `T-READY` avoids discarding and re-copying large slot ranges if **T** crashes after `PAUSED` and eliminates one fsync + RTT before claiming, while keeping the epoch fence for operator `ABORT FORCE`.
* **Compatibility with upstream replication-layer durability (PacificA / quorum replication):** Because `READY`, `PREPARE`, and `FINISH` are standard replicated AOF records and replica waits sit behind one config seam (`primary` / `replica-applied` / `replica-fsynced`), durable handover composes cleanly if Valkey later delegates replica durability to a synchronous/PacificA replication layer.

### Protocol and Persistence Reference

```bash
CLUSTER SYNCSLOTS ESTABLISH SOURCE <node-id> NAME <job> \
  SLOTSRANGE <s1 e1 ...> [DURABLE-HANDOVER SOURCESHARD <shard-id>]
CLUSTER SYNCSLOTS READY NAME <job> \
  TARGET <T-id> TARGETSHARD <T-shard-id> \
  SOURCE <S-id> SOURCESHARD <S-shard-id> SLOTSRANGE <s1 e1 ...>
CLUSTER SYNCSLOTS PREPARE NAME <job> \
  SOURCE <S-id> SOURCESHARD <S-shard-id> \
  TARGET <T-id> TARGETSHARD <T-shard-id> \
  SOURCEEPOCH <E_S> COMMITEPOCH <E_commit> SLOTSRANGE <s1 e1 ...>
CLUSTER SYNCSLOTS ABORTING NAME <job> SOURCESHARD <S-shard-id> ABORTEPOCH <E_abort>
CLUSTER SYNCSLOTS FINISH STATE <success|failed> NAME <job> [MESSAGE <msg>]
```

* **Replay & RDB v82:** Records require `mustObeyClient(c)`, are passive during load, ignore mismatched `SOURCESHARD`/`TARGETSHARD`, count as already locally durable on startup (`local_durable = true`), and are honored regardless of local config. Bump `RDB_VERSION` `81 → 82` with mandatory opcodes `RDB_OPCODE_SLOT_IMPORT_READY (240)` (including `finish_replayed`) and `RDB_OPCODE_SLOT_EXPORT_PREPARE (241)` (including `aborting` flag and `abort_epoch`).
* **Cluster-bus types `12` and `13` (`src/cluster_legacy.h`):** Fixed-size structs that do not grow `union clusterMsgData` (already 2096 bytes):

```c
#define CLUSTERMSG_TYPE_SLOT_MIGRATION_RESOLVE       12
#define CLUSTERMSG_TYPE_SLOT_MIGRATION_RESOLVE_REPLY 13

typedef struct {
  char job_name[CLUSTER_NAMELEN];       /* 40 bytes */
  unsigned char slots[CLUSTER_SLOTS/8]; /* 2048 bytes: moving slots bitmap */
  uint8_t flags;                        /* Reserved (0) */
  uint8_t reserved[7];                  /* Padding */
} clusterMsgDataSlotMigrationResolve;   /* 2096 bytes */

/* Status: 0=COMMITTED, 1=ABORTED, 2=PENDING, 3=UNKNOWN, 4=PREPARED */
typedef struct {
  char job_name[CLUSTER_NAMELEN];       /* 40 bytes */
  char owner_id[CLUSTER_NAMELEN];       /* 40 bytes: owner or replier */
  uint64_t epoch;                       /* Network order: E_commit or owner epoch */
  uint64_t source_epoch;                /* Network order: E_S (when PREPARED) */
  uint8_t status;
  uint8_t reserved[7];
} clusterMsgDataSlotMigrationResolveReply; /* 104 bytes */
```

## 7. Testing Strategy

### Fault-Injection Testing (`tests/unit/cluster/cluster-migrateslots.tcl`)

Tests add two `DEBUG SLOTMIGRATION` hooks (gated by `enable-debug-command`): `HOLD-AT <point>|NONE` and `CRASH-AT <point>|NONE [TRUNCATE-UNFSYNCED]` (truncating incremental AOF to `aof_last_incr_fsync_offset`). Every failure test asserts a single cluster-wide owner, exact `DEBUG DIGEST`, zero `-TRYAGAIN` on healthy handovers, and clean `owner_not_claiming_slot`. Key scenarios:

* **Always-on `#5402` fix:** Replica-less target (no backlog) under `everysec` and `always` with `no-appendfsync-on-rewrite yes`, active rewrite child, and `TRUNCATE-UNFSYNCED`.
* **Returning old S after S' promotion:** **S** crashes while `PREPARED`, **S'** promotes (hiding moving slots), and old **S** restarts (with and without AOF)—verify old **S** replies `PENDING` before majority fresh PONGs, transfers hidden slots to **S'** and demotes without deleting keys, and **T** resolves against **S'** and finishes claiming.
* **`FINISH`-before-`PONG` crash (`AFTER_FINISH_FSYNC_BEFORE_PONG`):** Crash **T** after `FINISH success` hits AOF/replication and before `PONG` leaves the socket—verify both live **T'** failover and cold-restart replay against stale `nodes.conf` preserve keys across `verifyClusterConfigWithData()` and complete via `RESOLVE` (including restarted **S** answering `COMMITTED` via slot bitmap).
* **Crash & recovery paths:** Target crash after `READY` completing via `RESOLVE → PREPARED` without re-copy; pre-`PREPARE` **S** crash cleaning up `READY`; crash and failover to **S'** mid-operator `ABORT FORCE` (replicated `SYNCSLOTS ABORTING` + majority fresh `PONG` check on restarted old **S**) + delayed **T** hitting fence; concurrent `X ↔ Y` swap.
* **Partitions & replica modes:** Minority partition in `WAIT_PREPARE_DURABLE` (`repl-timeout < cluster-node-timeout`); stalled-replica exclusion without disconnect; mode matrix (`primary` / `replica-applied` / `replica-fsynced`) with `appendonly no` replicas (preconditions, replica `CONFIG SET appendonly no`, **S'** `READONLY` blocking in `replica-applied`, old-replica rejection across all modes).
* **Operational edge cases:** External `PAUSE_ACTION_REPLICA` (`MFSTART`, `CLIENT PAUSE WRITE`, `SHUTDOWN`), `CLUSTER RESET`/`FORGET`, full-shard drain, double migration `S → T → U` + `DEBUG LOADAOF`, and `postpone_deadline` expiry.
