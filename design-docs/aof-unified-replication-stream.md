# Design Document: Unified Replication and AOF Stream for PSYNC from AOF

## Overview

Valkey currently maintains two independent write streams on a primary:

- **Replication stream:** carries data mutations along with replication-only
  traffic (`PING`, `REPLCONF GETACK`, standalone `PUBLISH`/`SPUBLISH`,
  `CLUSTER SETSLOT`, and proxied slot-migration streams).
- **AOF stream:** independently serializes data mutations, injecting its own
  `SELECT` commands and `#TS:` timestamp annotations while omitting
  replication-only commands.

Because the two streams diverge byte-for-byte, a replication offset cannot be
mapped to an exact byte position in an INCR AOF file. As a result, partial
resynchronization (`PSYNC`) is limited to the fixed-size in-memory replication
backlog (plus exact-offset restarts via #5425). Once a lagging replica falls
behind the in-memory backlog — or reconnects behind a restarted primary — the
primary must perform an expensive full RDB resynchronization even though the
missing mutations are already on disk in the AOF.

This design introduces an **opt-in unified alignment mode**
(`aof-replication-alignment unified`) in which a primary writes the **exact
replication byte stream** into its INCR AOF files. Every payload byte inside an
aligned INCR block maps 1:1 to a replication offset, enabling a primary to
serve unmodified PSYNC2 replicas directly from on-disk INCR AOF files and hand
them off seamlessly to the live replication backlog once caught up.

## User-Visible Interfaces

### Configuration

`aof-replication-offset` is renamed and generalized to
`aof-replication-alignment`:

```conf
# aof-replication-alignment:
#   no      - (default) Only RDB base files record replication metadata.
#   offset  - Record replid/reploff in AOF block headers for restart PSYNC.
#   unified - Primary writes the exact replication byte stream into INCR AOF
#             files, enabling offset-exact AOF replay and PSYNC from AOF.
#             On replicas, behaves identically to `offset`.
aof-replication-alignment no
```

### AOF Manifest and Header Format

INCR files written in `unified` mode are marked per-file in
`appendonly.aof.manifest` with `repl-aligned 1` (parallel to `integrity 1`):

```text
file appendonly.aof.1.base.rdb seq 1 type b integrity 1 checksum 12345
file appendonly.aof.1.incr.aof seq 1 type i integrity 1 repl-aligned 1
```

When `aof-timestamp-enabled yes` is also enabled in `unified` mode, timestamps
are stored inside the block header as an optional `ts:<unixtime>;` field rather
than as `#TS:` lines in or around the payload:

```text
#HDR:v1;len:45;replid:...;reploff:100545;ts:1700000000;checksum:1234567890123456789;\r\n
```

This keeps block payloads strictly pure replication bytes while bringing
timestamps under the block's CRC64 integrity checksum when
`aof-integrity-check yes` is enabled (without integrity, no checksum is
emitted). `no` and `offset` modes continue emitting `#TS:` annotations
unchanged. Full header and manifest syntax details are maintained in
[aof-header-spec.md](aof-header-spec.md).

### `INFO` Metrics

When disk-backed `PSYNC` is active, `INFO replication` reports:

- `state=send_aof` for replicas currently streaming from an on-disk INCR file.
- `sync_partial_aof_ok` counting partial resynchronizations served from AOF
  (incremented alongside `sync_partial_ok` so existing monitoring remains
  intact).

## Core Design

### 1. Unified Replication and AOF Stream

```text
  Mutations &            +---------------------------+
  Replication Traffic -->|    Replication Stream     |
                         +-------------+-------------+
                                       |
                        +--------------+--------------+
                        |                             |
                  (when backlog                 (when unified
                    is active)                    is active)
                        v                             v
             In-Memory Backlog                AOF Write Buffer
                                                      |
                                                      v
                                    #HDR:v1;len:L;[replid:...;]reploff:E;[ts:T;][checksum:...;]\r\n
                                    <exact L replication bytes for [E-L+1 .. E]>
```

- **Single serialization path:** In `unified` mode, mutations and Atomic Slot
  Migration target imports are serialized once into the replication stream and
  teed directly into the AOF buffer rather than being serialized separately for
  AOF. Every block's payload corresponds to the exact replication offset range
  `[reploff - len + 1 .. reploff]`.
- **Decoupled from the in-memory backlog:** Even when no replication backlog is
  allocated (e.g., before any replica connects or after `repl-backlog-ttl`
  expires), a unified primary still formats the replication stream into the AOF
  and advances its replication offset by exact byte lengths without allocating
  backlog memory. While unified mode stays active, `replid` is preserved across
  `repl-backlog-ttl` expiry; leaving unified mode with no backlog rotates
  `replid` to maintain split-brain safety.
- **`BGREWRITEAOF`-scoped lifecycle:** Like `aof-integrity-check`, whether an
  INCR file is `repl-aligned` is fixed when it is opened. Runtime configuration
  toggles into or out of `unified` mode, as well as role transitions
  (promotion/demotion), take effect via `BGREWRITEAOF` so aligned and
  non-aligned blocks are not mixed within the same file.
- **Divergence handling:** Commands that intentionally bypass one stream —
  replication-only writes (`NO_AOF` / Lua `REPL_REPLICA`) or AOF-only writes
  (`NO_REPLICAS` / Lua `REPL_AOF`) — break 1:1 alignment. When either occurs,
  the primary leaves unified mode and suspends `reploff` recording until a
  clean `BGREWRITEAOF` captures the consistent in-memory state in a new base
  file, preventing restart-PSYNC or disk-PSYNC from resuming across diverged
  state. Once that rewrite completes cleanly, `offset`-mode tracking resumes
  immediately, while `unified` mode resumes immediately if the rewrite's new
  INCR file is empty or on the next regular rewrite if writes arrived during
  recovery.
- **Primary-only scope:** Replicas continue running `offset` mode so this
  design avoids replica-specific complexities (writable replicas, bare-newline
  keepalives from chained replicas, and DB inheritance across replica-local
  rewrites). When a replica is promoted to primary, it transitions to `unified`
  mode on rewrite.

### 2. AOF Replay Filtering

Because aligned INCR files record the exact replication stream, they may
contain replication-only commands that should not take effect during AOF
replay. When loading an AOF file, Valkey resolves commands normally first (so
renamed data commands execute and renamed replication commands are still
recognized by command identity), falling back to canonical frame matching only
for disabled replication commands (such as `rename-command PING ""`):

- `PUBLISH`, `SPUBLISH` — avoids delivering stale historical messages or
  re-propagating over the cluster bus.
- `CLUSTER SETSLOT`, `CLUSTER FAILOVER` — avoids overwriting current cluster
  topology (`CLUSTER FAILOVER` emitted on graceful shutdown also bypasses AOF,
  and is skipped defensively on replay).
- `PING`, `REPLCONF GETACK` — replication liveness/acknowledgment traffic.
- Primary-only `CLUSTER SYNCSLOTS` control subcommands (`SNAPSHOT-EOF`,
  `PAUSED`, `FAILOVER-GRANTED`, `REQUEST-PAUSE`, `REQUEST-FAILOVER`, `ACK`,
  `CAPA`); `ESTABLISH` and `FINISH` continue to replay normally.

### 3. Serving `PSYNC` Directly from AOF

When a replica requests `PSYNC <replid> <offset>` and the requested offset is
no longer in the in-memory replication backlog:

```text
  PSYNC <replid> <offset> misses in-memory backlog
                        |
                        v
        Validate replid / replid2 and locate offset in the
        contiguous tail of active `repl-aligned 1` INCR files
                        |
          (not found or |                (found)
           gap/mismatch)|                   |
                        v                   v
                  +FULLRESYNC       Ensure in-memory backlog exists
                                    +CONTINUE <replid>
                                    state = send_aof
                                            |
                                            | On socket writable (bounded chunks):
                                            | read payload bytes skipping #HDR:v1
                                            | (verifying CRC64 if integrity is on;
                                            |  compressing if repl-compression is on)
                                            v
                              Has cursor reached in-memory backlog?
                               /                                 \
                             NO                                  YES
                             |                                    |
                     Continue reading                       Atomic handoff:
                                                            1. Close AOF fd
                                                            2. Transition to online
                                                               (or BG_RDB_LOAD)
                                                            3. Stream remainder from backlog
```

- **Bounded offset lookup & validation:** The primary inspects the contiguous
  suffix of active `type i` `repl-aligned 1` INCR files (stopping at any
  non-aligned file) and locates the requested offset and effective block
  `replid` (tolerating zero-length `len:0` shutdown headers). To avoid stalling
  the main event loop on large INCR files with many small blocks, lookup uses a
  lightweight in-memory sparse offset index maintained during writes and AOF
  load (or offloads initial lookup), falling back to `+FULLRESYNC` on any gap,
  suspension, or mismatch.
- **Contiguous flush & backlog preparation before streaming:** Before entering
  `send_aof`, the primary flushes any pending unified AOF buffer / in-flight
  async AOF writes so on-disk blocks reach the current replication offset
  without a gap (falling back to `+FULLRESYNC` if flushing fails). If no
  in-memory backlog exists, the primary creates one — preserving its
  replication ID and current offset — before starting disk streaming so
  concurrent writes are captured for handoff.
- **Chunked streaming & replica state:** Each replica in `send_aof` holds its
  own file descriptor and streams bounded payload chunks on socket writability,
  mirroring Valkey's disk-based RDB transfer model across plaintext TCP, TLS,
  and RDMA. When `repl-compression` is negotiated, chunks feed through the
  replica's per-client stream compressor so compression state carries
  seamlessly across handoff; when `aof-integrity-check yes` is active, each
  block's CRC64 is verified before forwarding (disconnecting the replica
  cleanly on I/O or checksum error). Replicas in `send_aof` are excluded from
  replication-buffer refcounting until handoff (pinning zero backlog memory),
  keep `REPLCONF ACK` and `repl-timeout` active, do not count toward
  `min-replicas-to-write` until online, and respect durable offset limits when
  reply blocking is enabled. Dual-channel replicas still loading RDB follow the
  standard `BG_RDB_LOAD` deferment (or fall back to `+FULLRESYNC`).
- **Active INCR scope (no history pinning):** Disk `PSYNC` reads only from
  active `type i` INCR files and does not pin retired history files after
  `BGREWRITEAOF`. If a rewrite completes and retires a file currently being
  streamed, the primary actively disconnects the affected replica (closing its
  fd so unlinked inodes are not pinned) and lets it reconnect cleanly against
  the backlog or new base.

## Compatibility

- **Replication wire protocol:** Fully compatible with unmodified PSYNC2
  replicas, including older Valkey versions, TLS, `repl-compression`,
  dual-channel replication, and multi-DB cluster mode.
- **AOF format and tooling:** Both the optional `#HDR:v1` `ts:` field and the
  `repl-aligned 1` manifest key are forward-compatible with existing header and
  manifest parsers, which ignore unknown fields. `valkey-check-aof` recognizes
  header `ts:` fields for `--truncate-to-timestamp` and verifies block integrity
  before truncating when `integrity 1` is active.
- **Downgrades and backups:** Older Valkey versions ignore `repl-aligned 1` and
  lack AOF replay filtering, so loading a `unified` INCR file or backup on an
  older binary would replay replication-only commands silently. Before
  downgrading (or producing backups for older versions), operators must switch
  `aof-replication-alignment` to `no`, wait for `BGREWRITEAOF` to complete
  successfully (`aof_rewrite_in_progress:0`, `aof_rewrite_scheduled:0`, and
  `aof_last_bgrewrite_status:ok`), and remove `aof-replication-alignment` from
  the older server's configuration.
- **Pub/Sub trade-off:** In cluster mode, `PUBLISH`/`SPUBLISH` travel over the
  cluster bus and never enter the replication stream, incurring zero AOF
  overhead. In standalone mode, `PUBLISH`/`SPUBLISH` enter the replication
  stream and are therefore persisted to the INCR AOF until the next rewrite
  (even though skipped on replay). Standalone workloads with heavy Pub/Sub
  volume or ephemeral payloads that must not be written to disk should remain
  on `no` or `offset`.

## Future Work

- **Persistent on-disk offset index:** Add a lightweight sparse offset index
  (or sidecar index) for O(1) offset lookup on multi-GB INCR files without
  changing the AOF format.
- **Cross-rewrite history retention:** Optionally retain rewritten `type h`
  `repl-aligned 1` INCR files with bounded size/lag controls so replicas can
  `PSYNC` from disk across `BGREWRITEAOF` boundaries.
- **Replica-side unified mode:** Extend `unified` mode to replicas so newly
  promoted primaries can immediately serve disk-backed `PSYNC` for offsets
  predating promotion.

## References

- **AOF Header Specification:** [aof-header-spec.md](aof-header-spec.md)
- **Related Issues & PRs:**
  - [#3565](https://github.com/valkey-io/valkey/pull/3565) — AOF data integrity check (`#HDR:v1`)
  - [#3381](https://github.com/valkey-io/valkey/pull/3381) — Async AOF offload (`bio-aof-offload-enabled`)
  - [#5425](https://github.com/valkey-io/valkey/pull/5425) — Restore replication offset from AOF after restart
  - [#3884](https://github.com/valkey-io/valkey/issues/3884), [#4412](https://github.com/valkey-io/valkey/issues/4412) — Replication/AOF alignment and PSYNC from AOF discussions
- **Relevant Code:**
  - [src/aof.c](../src/aof.c) — AOF manifest, `#HDR:v1` framing, loading, and rewrite lifecycle
  - [src/replication.c](../src/replication.c) — Replication stream, `PSYNC`, and replica state machine
  - [src/valkey-check-aof.c](../src/valkey-check-aof.c) — AOF verification and timestamp truncation
