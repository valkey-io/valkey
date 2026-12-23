# Design Document: Inline In-memory Compression

_Issue: [valkey-io/valkey #3423](https://github.com/valkey-io/valkey/issues/3423)_

## Overview

Inline compression lets Valkey users fit more data in the same amount of
memory by compressing string values. The feature is opt-in. The first version
uses LZ4 workers to compress values outside the client request path and keeps
the compressed form only when it uses less memory than the original value. Future versions may add Zstandard (zstd), with or
without a compression dictionary.

The memory saving has a cost. Compression and decompression use CPU, reduce
throughput, and increase latency.

Compression does not benefit every dataset. Repetitive data, such as JSON, can
shrink a great deal. Data that is already compressed, such as common image and
video formats, may shrink very little or not at all. Valkey keeps the compressed
form only when it saves memory, but users still need to measure the benefit for
their own workload.

Clients continue to read and write the same logical bytes. Physical
introspection, such as `OBJECT ENCODING` and `MEMORY USAGE`, may expose the
compressed representation.

### Scope

The first version supports:

- string values;
- the LZ4 block compression backend, without dictionaries;
- background compression of cold values;
- reads use `copy`: the stored value remains compressed and the read uses a
  temporary plain copy; supported read commands use I/O threads for
  decompression when available;
- prioritized compression of slot-import writes;
- transparent reads and writes;
- RDB, AOF, replication, slot migration, and module access; and
- resource and performance metrics.

## Client-visible Changes

Creating new compressed values is opt-in. Command replies and semantics remain
unchanged whether compression is enabled or disabled.

The following changes are visible:

- New configuration settings enable compression and control its workers and
  limits.
- `OBJECT ENCODING` may report `compressed`.
- `MEMORY USAGE` reflects the smaller stored representation.
- `INFO compression` reports memory savings, work queues, CPU time,
  decompression activity, and slot-import throttling.
- `DUMP` and legacy `MIGRATE` emit plain string data. `RESTORE` rejects the
  compressed-string RDB type.

## Read-path Design Rationale

The measurements below led to two design choices: reads use `copy`, and
supported read commands decompress temporary copies on I/O threads when
available.

The benchmark setup was:

- server: 64-core ARM64, 123.52 GiB of memory, 12 I/O threads, 12 compression
  threads, the `allkeys-lfu` policy, and active defrag;
- client: 512 connections and 16 client threads; and
- data: 5 million JSON values of about 2 KiB.

Without active defrag, RSS does not follow the memory reduction reported by
Valkey. The I/O-thread comparison kept the I/O threads always active; the
`copy` vs in-place comparison did not. Results should therefore be compared
only within the same table. The 100K limit shows latency under a fixed
workload. The no-limit run shows the maximum throughput.

### Main thread vs I/O-thread decompression

In this test, clients read all keys with `GET`. Both compressed variants used
`copy`, so the stored values stayed compressed. The only difference was whether
the main thread or an I/O thread decompressed the temporary copy.

| Rate | Variant | Memory | RSS | RPS | p99 |
|---|---|---:|---:|---:|---:|
| 100K limit | No compression | 10.82 GiB | 10.95 GiB | 99,977 | 0.453 ms |
| 100K limit | Decompress on main thread | 5.30 GiB | 5.50 GiB | 99,967 | 0.711 ms |
| 100K limit | Decompress on I/O thread | 5.29 GiB | 5.51 GiB | 99,949 | 0.595 ms |
| No limit | No compression | 10.84 GiB | 10.97 GiB | 1,338,244 | 0.471 ms |
| No limit | Decompress on main thread | 5.30 GiB | 5.51 GiB | 545,935 | 1.215 ms |
| No limit | Decompress on I/O thread | 5.30 GiB | 5.52 GiB | 936,795 | 0.679 ms |

At the 100K limit, both compressed variants sustained the requested rate, and
I/O-thread decompression had the lower p99. With no limit, I/O-thread
decompression gave 72% more RPS than main-thread decompression with the same
memory saving. The design therefore uses I/O-thread decompression when
available and falls back to main-thread decompression when needed.

### `copy` vs in-place decompression

In this test, clients ran one `SET` for every four `GET` commands. Both
compressed variants decompressed values on the main thread. `copy` kept the
stored value compressed, while the other variant changed it to plain on its
first read. Memory was measured immediately after the workload. It is higher
than in the pure `GET` test because each `SET` wrote a plain, hot value that had
not yet become eligible for compression.

| Rate | Read behavior | Immediate memory / RSS | RPS | p99 |
|---|---|---:|---:|---:|
| 100K limit | No compression | 10.83 / 11.03 GiB | 99,965 | 1.639 ms |
| 100K limit | `copy` | 6.31 / 7.42 GiB | 99,961 | 1.431 ms |
| 100K limit | Decompress in place | 10.72 / 11.40 GiB | 99,589 | 4.671 ms |
| No limit | No compression | 10.82 / 11.00 GiB | 1,240,307 | 0.539 ms |
| No limit | `copy` | 6.33 / 7.50 GiB | 441,745 | 2.047 ms |
| No limit | Decompress in place | 10.82 / 12.60 GiB | 1,062,857 | 1.019 ms |

At the 100K limit, `copy` kept most of the memory saving and had a much lower
p99 than in-place decompression. With no limit, in-place decompression gave more
throughput, but it lost almost all of the memory saving while the workload was
active. The current design therefore uses `copy`.

## Architecture

The main thread owns candidate selection and all keyspace changes. Workers only
read job-owned snapshots and produce immutable frames.

```text
                         +--------------------+
 keyspace scan ----------> candidate checks   |
 slot import ------------> and admission      |  main thread
                         +---------+----------+
                                   |
                          owned byte snapshot
                                   |
                    bounded request queue
                                   |
                         +---------v----------------+
                         | Compression worker pool  |
                         +---------+----------------+
                                   |
                         immutable frame
                                   |
                    bounded completion queue
                                   |
                         +---------v----------+
                         | freshness check    |  main thread
                         | and installation   |
                         +--------------------+
```

Both the number of jobs and their total owned bytes are bounded. Candidate
selection also has per-cycle key and byte budgets, so one event-loop cycle
cannot copy an unbounded amount of data.

Compression workers create frames for stored values. I/O threads only
decompress temporary read replies and never modify the keyspace.

## Candidate Selection

A cursor scan visits each database and eventually examines every key. The scan
keeps its position between cron calls. If a full pass finds no compression
candidates, the sweeper waits for the configured backoff period before starting
another pass. This avoids repeatedly scanning a stable dataset. The scan does
not update access metadata.

A background candidate must be:

- a raw string with a single owner;
- inside the configured size range;
- cold under the active LRU or LFU policy; and
- allowed by the configured `compressible-keys` patterns.

### Key pattern filter

`compressible-keys` controls which keys may be compressed. Its value is a
comma-separated list of glob patterns. The default is `*`.

Positive patterns include keys. An unescaped leading `-` marks an exclusion,
and exclusions take priority. If the list contains only exclusions, all other
keys are included.

```text
compressible-keys "users:*,sessions:*,-users:bitmap:*"
```

Unescaped commas separate patterns. A backslash escapes the next character, so
`\,`, `\\`, and `\-` represent a literal comma, backslash, or leading dash.
The filter applies to the sweeper and slot-import compression. Changes affect
future compression only; existing compressed values remain compressed.

Candidate selection is bounded to limit memory use and event-loop work.

## Job Safety and Installation

A worker must never access a live keyspace object. At admission, the main thread
copies the value bytes into memory owned by the job. This prevents use-after-free
and torn reads while commands continue to modify the keyspace.

The job retains that snapshot until installation. The main thread installs a
completed frame only when:

- the key still contains a raw string that passes the type, size, and ownership
  checks;
- its length and bytes still match the snapshot; and
- the compressed form uses less memory than the original value.

Before storing a background compression result, Valkey checks that the key is
still cold because it may have been read while the worker was running. Values
received through slot migration do not need to be cold; Valkey queues them for
compression without waiting for them to become cold. In both cases, Valkey
throws away the result if the key was deleted or changed, no longer passes the
checks above, or compression does not save memory.

Compression and decompression do not emit keyspace notifications because they
do not change the logical value.

## Slot Import and Incremental Replication

Atomic slot migration and incremental replication carry uncompressed logical
commands, but their destinations handle compression differently.

The slot-import destination gives eligible values priority over the background
scan. After applying an eligible write, Valkey must admit its compression job
before reading more commands from that slot-import connection. If the job-count
or byte limit is full, Valkey pauses the connection until capacity becomes
available. Slot-import jobs skip the coldness check but retain all other
eligibility and safety checks.

Incremental replication installs the logical value as plain data, just like a
normal client write. It does not create a priority compression job or pause the
primary connection for compression. The normal sweeper may compress the value
after it becomes cold. This keeps compression work from adding replication lag
and keeps the replica's memory profile roughly aligned with the primary.

## Reads, Writes, and Modules

### Client reads

Normal client reads that need the value bytes use `copy`: the stored value stays
compressed and the read uses a temporary plain copy. When a command supports
the I/O-thread path, an active I/O thread decompresses the temporary reply. In
the first version, this includes `GET` and `MGET`. If no I/O thread is available,
or the client cannot use this path, the main thread decompresses the copy
instead.

Commands that only inspect key existence, type, expiry, or logical length can
read frame metadata without decompressing the value.

### Reads during a save

Normal reads already use temporary copies, so forked and forkless saves do not
change the read behavior. The temporary copy also avoids copy-on-write memory
growth while a forked child is running.

### Writes

A write that replaces the whole value, such as `SET`, does not decompress the old
value. It installs the new value as plain data. A write that needs the existing
bytes, such as `APPEND` or `SETRANGE`, synchronously decompresses the stored
value on the main thread before applying the change. The raw result becomes
eligible for later background compression.

### Modules

A module key opened for reading receives a handle-owned raw copy when the stored
value is compressed. All read APIs, including `ValkeyModule_StringDMA`, operate
on that copy, which remains valid until `ValkeyModule_CloseKey`.

A module key opened for writing follows the normal write path and decompresses
the stored value. A module therefore observes the same logical string regardless
of its physical encoding.

## Stored Frame

`OBJ_ENCODING_COMPRESSED` marks a compressed object, while the object type
remains unchanged. In the first version, only string objects use this encoding.
The SDS payload is an immutable frame containing:

- the uncompressed length;
- the compression algorithm identifier;
- the frame format version; and
- the compressed body.

Fields use fixed byte order and stable identifiers because RDB files persist the
frame. The format contains no process pointers or library-owned state.

Valkey keeps a compressed value only when it uses less memory than the original
value.

## Persistence and Data Movement

The stored representation is preserved only by RDB-based persistence and full
synchronization. Outgoing logical command streams and locally generated
single-value transfer payloads use plain bytes. When an outgoing path needs a
plain value, it uses a temporary copy and leaves the stored value compressed.
Client read behavior does not apply to persistence or data movement.

| Path | Representation |
|---|---|
| Client writes | Plain; background compression may replace it later. |
| RDB save and RDB-format AOF base | Preserve plain values and compressed frames as stored. |
| RDB load | Restore values as stored. Validate compressed frames by decompressing them into a temporary buffer. |
| Command-format AOF and incremental AOF | Plain logical commands. |
| Incremental replication | Install plain logical values; the normal sweeper may compress them later. |
| Atomic slot migration | Plain command stream; the target prioritizes resulting compression jobs. |
| `DUMP` and legacy `MIGRATE` of a compressed string | Emit an ordinary uncompressed RDB string payload. |
| `RESTORE` of a string | Accept ordinary RDB string payloads and reject compressed-string payloads. |

The RDB format uses a dedicated type for compressed strings, and its version is
bumped for this change. A compressed entry contains the frame bytes. `RESTORE`
rejects this dedicated type. External persisted input can therefore restore
compressed frames only through RDB files, RDB-format AOF bases, and full
synchronization. A server that accepts this RDB format must keep support for
decoding the v1 LZ4 frame format, even when new compression is disabled.
Standalone payloads still carry the current RDB version, so an older target may
reject them after the version bump even though the string data is plain.

Malformed or unsupported compressed data fails RDB loading before the keyspace
becomes available.

For an explicit downgrade save, or a full sync to an older replica, Valkey
writes the target RDB version. Replicas report their version during the
replication handshake. If the target version does not support compressed
strings, the save process writes them as ordinary strings without changing the
in-memory values. If the target version cannot represent the dataset, or the
sync transport cannot produce it, the operation fails before the snapshot
starts. Commands received after a full-sync snapshot remain plain until the
normal sweeper selects them.

An RDB-format AOF base follows the RDB rules. A command-format base and all
incremental AOF files remain independent of the compressed frame format.

## Resource and Threading Rules

Valkey limits compression work so it cannot use unlimited memory or keep the
event loop busy for too long. It limits the value size, the work started in one
cycle, and the total work waiting or running.

Workers compress private copies of values and never access the keyspace. The
main thread checks each result and decides whether to store it.

Normal client writes do not wait for compression. A slot import may pause when
the compression queue is full. During a forked save, Valkey stops starting new
compression jobs and waits until the child exits before storing completed
results. This avoids copy-on-write for values that were written before the fork
and would otherwise remain shared with the child.

The compression mode and worker count are selected at startup. Other limits can
be changed while Valkey is running.

## Observability

`INFO compression` reports:

- the active mode and worker count;
- current compressed-value count and memory saved;
- queued, running, and completed job memory;
- slot-import backpressure events and time spent paused while the compression
  queue catches up;
- scan progress and rejection reasons;
- successful results and results discarded because they were stale or did not
  save memory;
- compression and decompression time; and
- coldness rejections, temporary read copies, I/O-thread reply decompressions,
  main-thread fallbacks, and write decompressions.

## Failure Handling

Compression is an optimization. Failure to allocate or compress a candidate
leaves its raw value unchanged. A changed or deleted key causes the completed
job to be discarded.

Persisted input is treated differently. A malformed frame, unsupported
algorithm, or decompression-length mismatch fails RDB loading before the
keyspace becomes available. A decompression failure for a frame that was already
validated indicates an internal invariant violation and stops the server rather
than returning incorrect data.

## Testing

Unit tests will cover frame validation, memory savings, job limits, and stale
results.

The full Tcl suite will run twice: once with compression off, and once with LZ4
and a test-only mode that compresses eligible values immediately after writes.
This ensures that normal command tests exercise compressed values. Tests that
check physical encoding or exact memory use will be adjusted or skipped.

Focused integration tests will cover `GET` and `MGET` with and without active
I/O threads, persistence, replication, migration, modules, forked and forkless
saves, and the `DUMP`, `MIGRATE`, and `RESTORE` rules.
