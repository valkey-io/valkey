# Unified Replication and AOF Stream

## Status: Work in Progress

This document describes the high-level target design for writing the replication stream
to the AOF. Primary-side alignment is implemented in
[#6321](https://github.com/valkey-io/valkey/pull/6321); replica-side alignment and
atomic slot migration changes are not yet implemented. Detailed edge cases, state
transitions, and benchmarks live in the implementation PRs and code. Serving `PSYNC`
directly from aligned AOF files is out of scope and will be designed separately.

## Overview

Today, primaries format every write twice (once for replication, once for AOF), and
replicas re-format commands received from the primary's wire stream. The two streams
also differ: replication carries replica-only commands (`PING`, `PUBLISH`, `SPUBLISH`,
`REPLCONF GETACK`, `CLUSTER SETSLOT`, and `CLUSTER FAILOVER`), while the AOF has its
own `SELECT` commands and `#TS:` annotations. Because replication offsets do not map to
AOF byte positions, a replica that falls behind the in-memory backlog must full-resync
even when everything it missed is still in the primary's AOF.

The unreleased `aof-replication-offset` option on `unstable` (#5425) enables partial
resync after a restart by stamping `replid` and `reploff` into a `#HDR:v1` header on
every AOF flush without aligning the streams. That adds per-flush header overhead even
when integrity checks are off, and still cannot support streaming missed offsets from
the AOF.

With `aof-replication-alignment yes` (replacing `aof-replication-offset` rather than
maintaining a separate non-aligned mode), primaries and replicas write the replication
stream directly to the AOF so each RESP payload byte in an aligned incremental (INCR)
file maps to a specific replication offset. Base files record their snapshot position
inline, and aligned INCR files record their starting metadata once per file in
`appendonly.aof.manifest`. This keeps `#HDR:v1` strictly an integrity header (zero
headers without `aof-integrity-check`), enables restart `PSYNC` without per-flush
headers, avoids duplicate command formatting, and lays the on-disk foundation for
AOF-backed `PSYNC`.

## User-Visible Interfaces

- **Configuration:** `aof-replication-alignment` is a runtime-modifiable boolean (`no`
  default, `yes` unified mode) replacing the unreleased `aof-replication-offset`.
  Enabling it on an existing unaligned AOF does not trigger a rewrite; it takes effect
  after the next clean rewrite.
- **`INFO persistence`:** Exposes `aof_replication_alignment_state` when AOF is
  enabled: `no` (disabled), `active` (writing aligned bytes), or `suspended` (enabled,
  waiting for a clean rewrite on a primary or a full sync on a replica).
### Manifest and Base Metadata

Base files carry no new manifest keys; aligned INCR entries add four optional keys to
`appendonly.aof.manifest` (ignored by older parsers, covered by `# manifest-checksum`
when integrity is enabled):

| File type | Replication metadata location | Notes |
| :--- | :--- | :--- |
| RDB base (`type b`, `.rdb`) | RDB AUX fields (`repl-id`, `repl-offset`, `repl-stream-db`) | Reuses existing format. |
| RESP base (`type b`, `.aof`) | Terminal `#REPL:v1` footer (`id`, `offset`, `db`), before optional `#CRC:` | Self-contained: truncating the base drops its offset automatically. |
| Aligned INCR (`type i`, active) | Manifest: `repl-aligned 1 repl-id <id> repl-offset <off> repl-stream-db <db>` | Replication-stream bytes starting after `repl-offset`. |
| Aligned INCR (`type i`, suspended) | Manifest: `repl-aligned 1 repl-stream-db <db>` | `repl-id` and `repl-offset` stripped in place on suspension. |

For a base file, the offset is the snapshot offset at fork time; for an aligned INCR
file, `repl-offset` is the offset immediately before the file's first byte. Because
aligned INCR files cannot inject extra `SELECT` commands without shifting offsets,
`repl-stream-db` sets the initial database on load. Keeping `repl-aligned 1` and
`repl-stream-db` on a suspended entry lets the loader preserve initial database
selection, discard the file's offset, and still schedule downgrade cleanup if alignment
is later disabled.

### AOF Headers (`#HDR:v1`)

`#HDR:v1` becomes strictly an integrity header (see
[aof-header-spec.md](aof-header-spec.md)). Unreleased `replid` and `reploff` fields
are removed, `len` and `checksum` stay, and an optional `ts` field carries Unix
timestamps (in seconds, covered by `checksum`) when both integrity and
`aof-timestamp-enabled` are on so `len` stays equal to exact replication-stream bytes.
If alignment is suspended mid-file, subsequent non-aligned writes resume standard
`#TS:` annotations while prior headers retain their `ts` fields. `valkey-check-aof
--truncate-to-timestamp` truncates the header and its entire payload when
`ts > target`, even if `aof-integrity-check` was later disabled. No `#HDR:v1` headers
are written when integrity is off.

| Integrity | Timestamps | On-disk INCR format | Restart `PSYNC` | Timestamp truncation |
| :--- | :--- | :--- | :--- | :--- |
| No | No | Raw RESP replication stream | Exact (`repl-offset + cmd_bytes`); torn tail truncated at last complete command | N/A |
| No | Yes | Raw RESP with `#TS:<t>` between flushes (≤ 1/sec) | Exact (`#TS:` excluded from byte count) | Native `#TS:` |
| Yes | No | `#HDR:v1;len:L;checksum:C;` + `L` stream bytes | Exact, CRC64-verified (`repl-offset + sum(L)`) | N/A |
| Yes | Yes | `#HDR:v1;len:L;ts:T;checksum:C;` + `L` stream bytes | Exact, CRC64-verified | Reads `ts` from `#HDR:v1` (and `#TS:` if alignment or integrity is later disabled) |

## Design

### 1. Writing the Unified Stream

```text
Primary:
  writes, PING, PUBLISH, ...
            |
            v
    replication stream ------> backlog and replicas
            |
            v
        AOF buffer ----------> aligned INCR file (manifest: repl-id, repl-offset, repl-stream-db)

Replica:
  primary wire stream -------> execute commands locally
            |
            v
        AOF buffer ----------> aligned INCR file (manifest: primary's repl-id, repl-offset, repl-stream-db)
```

- **Primary write path and activation:** Commands are formatted once and written
  identically to both the replication stream and the AOF buffer (including replica-only
  commands), advancing the replication offset by exact RESP bytes even without replicas
  or a backlog. A fresh empty primary AOF starts aligned immediately, and an
  uninterrupted restart continues aligned. Otherwise — including after enabling on an
  existing AOF, promotion, or any suspension — a primary stays `suspended` and
  re-enters alignment only when a clean `BGREWRITEAOF` completes (capturing bytes
  provisionally during the rewrite and publishing the offset once the new base
  installs). Eliminating duplicate formatting reduces main-thread CPU overhead on
  primaries (see [#6321](https://github.com/valkey-io/valkey/pull/6321) for
  benchmarks).
- **Replica write path and divergence:** Replicas append raw bytes from the primary's
  wire stream directly to the AOF buffer as commands commit (excluding idle newline
  keepalives). Any local divergence (e.g., writable-replica writes, local evictions,
  module side effects, or failed primary commands) suspends alignment. Because the
  primary is authoritative, a replica `BGREWRITEAOF` does not clear divergence (and
  omits replication metadata from its base); the replica recovers only on a full sync,
  or after promotion followed by a clean rewrite. Planned demotion of an undiverged
  primary preserves alignment across `PSYNC`.
- **Suspending alignment:** When a stream can no longer stay aligned — such as a
  single-target write to only the AOF or only replicas (e.g., Lua `server.set_repl()`,
  single-target module flags, or `DEBUG REPLICATE`), an AOF persistence failure,
  replica divergence, or disabling the option — the server strips `repl-id` and
  `repl-offset` from the current INCR manifest entry **in place** before any
  non-aligned bytes hit disk, avoiding file churn from opening a new file.
- **Replication ID rotation:** Because each aligned INCR file belongs to one `repl-id`,
  continuity-preserving transitions (an uninterrupted primary restart, or a replica
  receiving `+CONTINUE` with a new `replid`) open a new aligned INCR file, reusing the
  current entry in place if the file is still empty.

### 2. Atomic Slot Migration (ASM)

During atomic slot migration, the importing primary currently proxies raw command bytes
from the source primary directly to its replicas, bypassing normal propagation. If
local execution triggers different side effects (e.g., module hooks), the importing
primary's AOF and replication stream diverge.

This design replaces raw import proxying with normal command propagation on the
importing primary (falling back to verbatim propagation for replicated module commands
that do not explicitly replicate), keeping both the importing primary and its replicas
aligned throughout migrations. With unified AOF enabled, single formatting avoids
duplicate work; without AOF, re-formatting overhead is small compared to execution and
network I/O.

### 3. Loading and `valkey-check-aof`

- Regardless of whether `aof-replication-alignment` is enabled, loading restores
  replication metadata from aligned files and skips executing replica-only commands
  while still counting their RESP bytes toward the offset.
- Offsets are reconstructed from the base snapshot (RDB AUX or terminal `#REPL:v1`
  footer) across contiguous aligned INCR files, excluding `#TS:` and `#HDR:v1`
  annotations. Because aligned generations begin only at a clean rewrite, any missing
  or invalid base anchor, offset gap, non-aligned write, or suspended entry invalidates
  offset restoration for the remainder of the load.
- `valkey-check-aof` drops `#REPL:v1` footers on repair or truncation and supports
  `--truncate-to-timestamp` across both `#TS:` annotations and `#HDR:v1` `ts` fields.

## Compatibility

- **Replication wire protocol:** Unchanged; mixed versions, `repl-compression`, TLS,
  and dual-channel replication continue to work as before.
- **Downgrades:** Older versions ignore the new manifest keys and would execute
  replica-only commands or ignore `repl-stream-db`. Before downgrading (or taking a
  backup for an older version), set `aof-replication-alignment no`, wait for the
  scheduled rewrite to finish, and remove the directive from `valkey.conf`.
- **Pub/Sub:** Outside cluster mode, `PUBLISH` and `SPUBLISH` are in the replication
  backlog today and are therefore written to the aligned AOF until the next rewrite;
  heavy standalone Pub/Sub workloads should keep the option disabled. (Because the AOF
  tracks the replication backlog, omitting ephemeral messages from the backlog later
  would avoid logging them without changing the on-disk format.)
- **`appendfsync always`:** Because periodic `PING` commands are written to the AOF,
  disk write failures can exit the server even while idle.

## References

- [aof-header-spec.md](aof-header-spec.md): AOF metadata header specification
- [atomic-slot-migration.md](atomic-slot-migration.md): Atomic slot migration design
- [#3884](https://github.com/valkey-io/valkey/issues/3884),
  [#4412](https://github.com/valkey-io/valkey/issues/4412): aligning AOF with
  replication and AOF-backed `PSYNC`
- [#5425](https://github.com/valkey-io/valkey/pull/5425): restart partial resync with
  `aof-replication-offset`
- [#6321](https://github.com/valkey-io/valkey/pull/6321): primary-side implementation
  of `aof-replication-alignment`
- [src/aof.c](../src/aof.c), [src/replication.c](../src/replication.c),
  [src/cluster_migrateslots.c](../src/cluster_migrateslots.c)
