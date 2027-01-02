# Design Document: Durable Handover and Replica Prefix Consistency for Atomic Slot Migration

> **Status: Work in Progress.** Pending review with the Cluster v2 (Raft) working group.
>
> **Open Questions:**
> 1. **Gossip crash recovery scope:** Should upstream include Part 2 (Gossip crash recovery, default off) for existing Gossip clusters before Cluster v2 is GA?
> 2. **How slot-ownership sync turns on (Part 1B):** Should it activate automatically once every replica in a shard advertises `slot-ownership`, or also have its own config flag (separate from Part 2's Gossip config)?
> 3. **Unsticking `Source PREPARE` (if Part 2 ships):** Keep offline manual AOF repair (Section 3), or add an admin command so operators do not have to hand-edit raw AOF framing?

---

## 1. Overview

Atomic Slot Migration (`CLUSTER MIGRATESLOTS`, see [atomic-slot-migration.md](atomic-slot-migration.md)) moves slots from a source primary (**S**) to a target primary (**T**). Today, four things can go wrong during cutover:

1. **S can forget the handoff.** **S** saves nothing to disk when granting takeover. After a crash or timeout, **S** can resume serving slots that **T** already owns, causing split-brain and lost writes.
2. **T has no saved cutover state.** If **T** crashes mid-cutover, neither shard has durable state to finish or cancel safely.
3. **Stale reads on S.** **S** pauses writes during cutover, but still serves reads on the moving slots while **T** takes over.
4. **Replicas can serve impossible states (prefix consistency).** Replicas get cluster metadata (Raft `SLOT_CHANGE` or gossip `PONG`) on one channel and key writes/deletes on the replication stream. On **T**'s replica, metadata can arrive before copied keys, so `READONLY` reads return `nil` for old keys. On **S**'s replica, key deletes can arrive before metadata updates, so reads see a half-deleted slot.

### Structure: Two Parts

This proposal splits shared work (useful for both **Gossip** and **Raft / Cluster v2**) from **Gossip-only** crash recovery:

| Part | What it covers | Applies to |
| :--- | :--- | :--- |
| **Part 1: Common (Handover Core + Stream-Ordered Slot Ownership)** | Block reads/writes on moving slots on **S**, persist copied keys on **T** before claiming, and fix replica prefix consistency via two-view slot ownership in the AOF and replication stream. | **Gossip & Raft** |
| **Part 2: Gossip Crash Recovery** | Primary-only crash recovery for Gossip (`PREPARE`, RDB v82, `RESOLVE`, default off). | **Gossip only** |

Under **Cluster v2 (Raft)**, Raft itself handles crash recovery via [Jacob Murphy's shard-epoch bump proposal](https://github.com/valkey-io/valkey/pull/5829#issuecomment-8233617358) (summarized briefly in Section 2.3), so Raft uses **Part 1 only** and needs none of Part 2.

---

## 2. Part 1 — Common Design (Gossip + Raft)

### 2.1 Handover Core

Three rules in the shared slot-migration layer:

1. **Fence moving slots on S during cutover:** Once **S** grants takeover (after pausing writes and draining tail updates), **S** lifts the node-wide write pause and blocks **only the moving slots**—no reads, writes, active expiry, or eviction on them while other slots stay live. Commands on fenced slots wait briefly so a normal cutover wakes them with `-MOVED`, then return `-TRYAGAIN` if cutover stalls.
2. **Persist copied keys on T before claiming slots:** Copied keys stay hidden on **T** during transfer and must be saved to disk the same way as **T**'s other data (following **T**'s `appendfsync` setting) *before* **T** claims ownership (proposing `SLOT_CHANGE` in Raft, or claiming in Gossip). This makes the handover as durable as the rest of the shard's data without requiring `appendfsync always` on Raft (`appendfsync always` is a Part 2 Gossip requirement only).
3. **Keep hidden keys across restart or promotion:** A restarting or promoted node does not drop imported keys until the cluster protocol decides who owns the slots.

### 2.2 Stream-Ordered Slot Ownership & Replica Prefix Consistency

#### Why This Is Needed

Cluster metadata (~1 ms) and the replication stream (bulk keys or deletes) travel separately:
* **On T's replica (metadata arrives first):** Metadata says shard **T** owns slot `10`, but `user:1 = "Alice"` has not arrived from **T** yet. `READONLY GET user:1` returns `nil`—a state no primary ever had.
* **On S's replica (deletes arrive first):** **S** hands off slot `10` and deletes its old keys. If those deletes reach **S**'s replica before metadata moves slot `10` away, `READONLY` reads see a half-deleted slot.

**Raft alone cannot fix this**, because Raft orders cluster metadata, not the replication stream.

#### Two-View Serving and Command Hold

Each node keeps two separate views of slot ownership:

```mermaid
flowchart LR
    META["Cluster Metadata<br/>(Raft or Gossip)"] --> RV["Routing View<br/>(all shards: redirects, health, primary ID)"]
    REPL["Replication Stream / AOF<br/>(keys + CLUSTER SLOTOWNERSHIP)<br/>+ Full-Sync / Base RDB (owned-slots)"] --> DO["Data-Ownership Set<br/>(this shard's slots in stream order)"]

    RV --> GATE{"Both views say<br/>our shard owns slot s?"}
    DO --> GATE

    GATE -- "Yes" --> SERVE["Serve command"]
    GATE -- "Routing = ours,<br/>Data-Ownership = not ours" --> HOLD["Hold command briefly until<br/>both views agree<br/>(timeout → -TRYAGAIN)"]
    GATE -- "Routing = other shard" --> MOVED["Redirect (-MOVED)"]
```

*Figure 1: Two-view serving for replica prefix consistency on both Raft and Gossip.*

1. **Routing view (from Raft or Gossip):** Applied right away on both primaries and replicas for `-MOVED` redirects, failure detection, and tracking the shard's primary. Replicas do **not** filter cluster events.
2. **Data-ownership set (from the data stream):** Tracks which slots belong to this shard *at this point in the AOF / replication stream*.
   * **Replicas** update it **only** from full-sync RDB (`owned-slots`) and inline `CLUSTER SLOTOWNERSHIP` commands—never directly from Raft or gossip.
   * **Primaries** write every ownership change into their AOF and replication stream in order with the data.
3. **Serving rule and command hold:** When active, a node serves slot `s` **only when both views say its shard owns `s`**:
   * **Routing = another shard:** Return `-MOVED` right away.
   * **Routing = ours, Data-Ownership = not ours:** Hold the command briefly **until both views agree** (reusing the same hold used during failover redirects), or return `-TRYAGAIN` after a short timeout:
     * On **T**'s replica (metadata beat the keys): wakes and **serves** once `CLUSTER SLOTOWNERSHIP ADD` arrives after the copied keys (or returns `-MOVED` if routing changes away).
     * On **S**'s replica (`CLUSTER SLOTOWNERSHIP DEL` beat the metadata): wakes with **`-MOVED`** once routing drops the slot, before any key deletes are exposed.

#### Protocol Changes

This protocol is self-contained and does **not** rely on Part 2's `PREPARE` or `FINISH` jobs (under Raft, **S** never writes a migration job to its stream, and commands like `ADDSLOTS` have no migration job at all).

1. **`"owned-slots"` RDB AUX field (no RDB version bump):**
   * Stored in a standard RDB AUX field (older versions skip unknown AUX fields, so no RDB version bump is needed).
   * Format: comma-separated slot ranges like `0-5460,6000-6099` (or `""` if the primary owns no slots).
   * Written only by **cluster primaries** in AOF base RDBs and full-sync RDBs sent to capable replicas (never in standalone mode or on replicas).

2. **`CLUSTER SLOTOWNERSHIP` stream/AOF command:**
   ```text
   CLUSTER SLOTOWNERSHIP ADD <start1> <end1> [<start2> <end2> ...]
   CLUSTER SLOTOWNERSHIP DEL <start1> <end1> [<start2> <end2> ...]
   CLUSTER SLOTOWNERSHIP SET [<start1> <end1> ...]
   ```
   * Accepted **only** from the primary or AOF replay, never from normal clients. Updates **only** the data-ownership set (never the routing view).
   * **When primaries write it:**
     * **ASM gain on T:** `ADD <ranges>` **strictly after** all copied keys and unhiding them (once Raft `SLOT_CHANGE` applies, or on Gossip takeover).
     * **ASM loss on S:** `DEL <ranges>` **strictly before** deleting the moved keys, so **S**'s replicas drop those slots before applying any deletes.
     * **Other slot commands:** `ADD` for `ADDSLOTS`/`ADDSLOTSRANGE`/`SETSLOT ... NODE <myself>`, `DEL` for `DELSLOTS`/`DELSLOTSRANGE`/`SETSLOT ... NODE <other>`, and `SET` (empty) for `FLUSHSLOTS`.
     * **Pure-RESP AOF rewrites (`aof-use-rdb-preamble no`):** `SET [ranges]` at the top of the rewritten AOF.

3. **Primary startup and promotion diff (routing view wins):**
   * Before serving traffic on startup or promotion, a primary compares its **routing view** against its **data-ownership set**.
   * **Which view wins:** In Raft and standard Gossip, the **routing view wins**. If they differ, the primary updates its data-ownership set and writes `CLUSTER SLOTOWNERSHIP SET [routing ranges]` (or `ADD`/`DEL` deltas) to its AOF and replication stream **before** serving clients and **before** deleting keys in unowned slots.
   * **Only exception (Part 2 Gossip):** A Gossip primary restarting or promoted with an unclaimed `Target FINISH success` (where `nodes.conf` still assigns those slots to **S**) waits for `RESOLVE` to decide those slots first.

#### Activation, Rolling Upgrades, and Metrics

* **Own gate (independent of Part 2):** Does **not** depend on `cluster-slot-migration-durable-handover`. Replicas advertise **`REPLCONF capa slot-ownership`**; two-view sync turns on once all attached replicas support it (or with its own config flag; see Open Question 2).
* **Upgraded primary with an older AOF (no `"owned-slots"`):** Reports `cluster_aof_owned_slots_recorded:0`, initializes its data-ownership set from its routing view once cluster state loads, writes `CLUSTER SLOTOWNERSHIP SET [ranges]` to its AOF/stream (and schedules a background `BGREWRITEAOF` when `aof-use-rdb-preamble yes` to add `"owned-slots"` to the base file), and starts serving.
* **Old replica + upgraded primary:** The primary omits `"owned-slots"` from full-sync RDBs to non-capable replicas and withholds `CLUSTER SLOTOWNERSHIP` from the replication stream while any connected replica lacks `slot-ownership` (it still writes ownership to its own AOF). If an old replica tries to PSYNC past a backlog containing `CLUSTER SLOTOWNERSHIP`, the primary sends a full sync without `"owned-slots"`.
* **Upgraded replica + old primary:** Because the old primary sends neither `"owned-slots"` nor `CLUSTER SLOTOWNERSHIP`, the replica falls back to today's behavior (routing view alone) with no stalled reads, and switches to two-view mode once the primary upgrades.
* **Protocol & observability additions:** `"owned-slots"` RDB AUX field, `CLUSTER SLOTOWNERSHIP <ADD|DEL|SET>`, `REPLCONF capa slot-ownership`, and `INFO cluster` field `cluster_aof_owned_slots_recorded` (`0` or `1`).

### 2.3 How Part 1 Works with Raft (Cluster v2)

In Cluster v2, crash recovery is handled in Raft without any Part 2 handover records, following [Jacob Murphy's proposal](https://github.com/valkey-io/valkey/pull/5829#issuecomment-8233617358): every `SLOT_CHANGE` is already epoch-checked, any restarting or promoted primary bumps its shard epoch in Raft before serving, and either side bumps its shard epoch before unpausing, cancelling, or deleting keys after a timeout. **T** persists copied keys (Part 1A), proposes `SLOT_CHANGE` to Raft, and emits `CLUSTER SLOTOWNERSHIP ADD` once committed (Part 1B); **S** emits `CLUSTER SLOTOWNERSHIP DEL` before deleting its old keys (Part 1B). Pauses stay in memory, AOF load deletes nothing, and failovers work without synchronous replication.

---

## 3. Part 2 — Gossip Crash Recovery (Gossip Only)

*For existing Gossip clusters that need crash-safe ASM before Cluster v2 is GA (see Open Question 1).*

Because Gossip has no global log to order a cancel or restart against a takeover, Part 2 adds primary-only crash recovery behind runtime config **`cluster-slot-migration-durable-handover`** (`no | yes`, default **`no`**), isolated behind the cluster-protocol callback so Raft never runs it. Requires `appendonly yes`, **`appendfsync always`**, and `no-appendfsync-on-rewrite no`.

### Non-Guarantees in Gossip

Primaries do not wait for replica ACKs, so Part 2 protects restarts of the same primary, **not** every async failover:
* **T fails over to a replica missing `Target PREPARE`:** The new primary aborts; **S** stays fenced until manual repair (no data lost).
* **S fails over to a replica missing `Source PREPARE`:** That replica keeps serving writes, which **T**'s claim later drops if **T**'s claim did not reach it before promotion.
* **Takeover epoch:** **T** still picks its `configEpoch` without consensus, as in today's Gossip ASM.

### Handover Flow & Safety Rules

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
    Note over T: 1. Fsync Target PREPARE (AOF + repl, no replica wait)

    T->>S: REQUEST-FAILOVER
    Note over S: 2. Fence moving slots, lift node pause,<br/>fsync Source PREPARE (Point of No Return),<br/>hide moving slots from gossip
    S->>T: FAILOVER-GRANTED

    Note over T: 3. Fsync FINISH success (+ SLOTOWNERSHIP ADD)<br/>4. Bump configEpoch (if needed), claim slots, save nodes.conf<br/>5. Unhide keys & serve
    T-->>S: PONG (gossip confirms T owns slots)

    Note over S: 6. Save nodes.conf<br/>7. Fsync FINISH success (+ SLOTOWNERSHIP DEL)<br/>8. Delete old keys, wake waiting clients (-MOVED)
```

*Figure 2: Gossip durable handover (**T**: `PREPARE` → `FINISH` → `nodes.conf`; **S**: `PREPARE` → `nodes.conf` → `FINISH` → delete keys).*

1. **No cancel after `Source PREPARE`:** **S** keeps moving slots fenced and hidden in gossip, polling **T**'s shard via `RESOLVE`. Via gossip (`PONG`) or on startup, **S** cleans up once *any* other shard owns all moving slots; via `RESOLVE` (`COMMITTED`), **S** accepts only **T**'s shard.
2. **`Target FINISH success` before `nodes.conf`:** Keeps `nodes.conf` from claiming ahead of the AOF (so a node replaying the AOF with an older `nodes.conf` still sees the committed handover). If **T** crashes in that gap—or a replica is promoted after `FINISH success` before `PONG`, having kept the import open—it confirms shard-primary status and asks **S** via `RESOLVE` (trade-off: needs **S**'s shard reachable here). On `ABORTED`/`UNKNOWN`/3rd-shard `COMMITTED`, **T** fsyncs `FINISH failed` (+ `SLOTOWNERSHIP DEL`) and deletes the imported keys. A `FINISH success` import re-enters recovery only if no later handover record (`PREPARE`/`FINISH`) in the AOF covers its slots **and** `nodes.conf` leaves all of them on **S**'s shard and none on **T** (so later `T → U` moves never reclaim).
3. **Confirm shard primary before target recovery:** Recovering imports wait for (a) a majority of slot-owning primaries (no timeout), (b) no known primary in **T**'s shard with a strictly higher `configEpoch` (no timeout; equal epochs use normal collision handling), and (c) every known peer in **T**'s shard or `1 × cluster-node-timeout` from the first cluster cron. (An in-memory promoted replica passes right away.)
4. **Startup/promotion reconciliation & ordering:** Open `Source PREPARE` cleans up if another shard owns all moving slots, else claims unassigned/same-shard moving slots and stays `PREPARED`. Open `Target PREPARE` (no `FINISH`) writes `FINISH success` and unhides keys if **T** already owns all slots (e.g., promoted replica that saw `PONG` first), else enters recovery. **S** writes `nodes.conf` → `FINISH success` (+ `SLOTOWNERSHIP DEL`) → deletes keys; on abort, **T** fsyncs `FINISH failed` before deleting keys. Write pauses (`CLIENT PAUSE WRITE`, manual failover, `SHUTDOWN`) defer `PREPARE`/`FINISH`. Metadata-dependent reconciliation runs via the cluster-protocol callback after cluster state loads.

### Crash Recovery Summary

| Failure window | Recovery | Outcome |
| :--- | :--- | :--- |
| **Before `Target PREPARE`** | **S** resumes; **T** aborts and deletes hidden keys. | **S** keeps slots. |
| **S crashes before `Source PREPARE`** | **T** confirms shard primary → `RESOLVE` (`UNKNOWN`) → fsyncs `FINISH failed`, deletes hidden keys. | **S** keeps slots. |
| **After `Source PREPARE`, before `Target FINISH`** | **S** stays fenced and replies `PREPARED`. **T** confirms primary → `RESOLVE` (`PREPARED`) → `FINISH success` → claims & saves `nodes.conf` → unhides & sends `PONG`. | **T** owns slots (no re-copy). |
| **After `Target FINISH`, before `nodes.conf`** (or replica promoted before `PONG`) | Keys stay visible but unserved while slots stay on **S**. Primary confirms not replaced → `RESOLVE`. `PREPARED` / same-shard `COMMITTED` → claims & sends `PONG`; `ABORTED` / `UNKNOWN` / 3rd-shard `COMMITTED` → `FINISH failed` + deletes imported keys. | **T** (or promoted replica) owns slots intact; aborts cleanly if **S** rejects. |
| **After `nodes.conf`, before `PONG`** | **T** restarts owning the slots; sends `PONG` and replies `COMMITTED` to **S**. | **T** owns slots; **S** cleans up. |
| **S crashes after `nodes.conf`, before `Source FINISH`** | **S** reloads `Source PREPARE` with slots gone → `FINISH success` and deletes old keys. | **T** owns slots. |

### Operations, `RESOLVE`, Upgrades & Format (Gossip Only)

* **Preconditions** (checked at start and right before `Target`/`Source PREPARE`, not after): config `yes` on both shards, peer supports durable handover, `appendonly yes`, `appendfsync always`, `no-appendfsync-on-rewrite no`, `cluster_state:ok`, and all attached replicas advertise `REPLCONF capa durable-handover` (non-capable replicas are refused while open and get a full sync while the backlog holds handover records). Before `Source PREPARE`, **S** also re-checks it still owns all moving slots and **T** is still the unique healthy highest-epoch primary of **T**'s shard.
* **Blocked while open on a primary:** `FLUSHALL`/`FLUSHDB`, `MIGRATE`, `CLUSTER FLUSHSLOTS`, `CLUSTER RESET SOFT`, `CLUSTER BUMPEPOCH` (`STILL`), automatic `configEpoch` collision handling, overlapping `CLUSTER SETSLOT`/`DELSLOTS`, and changing AOF fsync settings. Manual failover is allowed while stably `PREPARED` and blocked mid-transition; full-shard drain finishes source cleanup before stepping down.
* **Manual repair (stuck `Source PREPARE`):** Safe **only** after confirming no other shard owns the moving slots and no live primary in **T**'s shard holds an open `Target PREPARE` or unclaimed `Target FINISH success` (e.g., permanent target shard loss, or **T** failed over to a replica missing `Target PREPARE`). Prevent failover on **S** while stopped, append `CLUSTER SYNCSLOTS FINISH STATE failed NAME <job>` to **S**'s active incremental AOF, and restart **S**. (See Open Question 3.)
* **`RESOLVE` (`SLOT_MIGRATION_RESOLVE (12)` / `RESOLVE_REPLY (13)`, polled every 1 s):** `PENDING` → retry; `PREPARED` (sent by **S** only to **T**'s unique healthy highest-epoch primary) → **T** commits; `COMMITTED (owner, epoch)` → **S** cleans up if `owner` is in **T**'s shard, while **T** ignores a strictly higher-epoch primary in its own shard, commits if same shard, or aborts if 3rd shard; `ABORTED`/`UNKNOWN` → **T** aborts (**S** stays `PREPARED`).
* **Upgrade (`RDB 81 → 82`) & downgrade (`RDB 82 → 81`):** Upgrade with config `no` (capabilities already advertised), then enable at runtime. To downgrade, set `no` everywhere, wait for open handovers to finish, then fail over to older replicas (sent RDB 81) or run `BGREWRITEAOF`/`BGSAVE` and start the older binary once with `rdb-version-check relaxed`.
* **Gossip additions:** `CLUSTER SYNCSLOTS` (`ESTABLISH ... DURABLE-HANDOVER SOURCESHARD`, `PREPARE ROLE <TARGET|SOURCE>`, `FAILOVER-REJECTED`, and extending `FINISH` to durable exports/AOF); RDB v82 opcodes `240`/`241` (`REPLCONF capa durable-handover`, validated by `valkey-check-rdb`; pure-RESP emits `PREPARE` alongside `ESTABLISH`); cluster-bus **bit 15** + messages `12`/`13`; `CLUSTER GETSLOTMIGRATIONS` states `prepared`, `recovering-prepared`, `aborting`, `committing`, `prepared-on-primary` and fields `durable_handover`, `prepared_since`, `resolve_attempts`; `INFO cluster` fields `cluster_slot_migrations_source_prepared`, `cluster_slot_migrations_target_prepared`.

---

## 4. Phased Plan

> *Note:* The existing prototype bundles Part 1A, Part 2, and the AOF-only half of Part 1B (`owned-slots` in the AOF base RDB). Splitting it lets Raft and Gossip adopt each piece independently:

| Phase | Scope | Depends on |
| :--- | :--- | :--- |
| **Phase 1 (Part 1A)** | Per-slot fencing on **S** + persist copied keys on **T** before claiming. | None |
| **Phase 2 (Part 1B)** | `"owned-slots"` RDB AUX, `CLUSTER SLOTOWNERSHIP`, `REPLCONF capa slot-ownership`, primary diff, and command hold. | None |
| **Phase 3 (Part 2)** | Gossip crash recovery behind the cluster-protocol callback (default off; see Open Question 1). | Phase 1 |

Cluster v2 (Raft) crash recovery composes directly on top of Phase 1 (and Phase 2 for replicas) using Jacob Murphy's three shard-epoch bump rules, with no dependency on Phase 3.
