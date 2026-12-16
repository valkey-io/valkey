# Unified Replication and AOF Stream

## Status: Work in Progress

This design has two steps:

1. Write the replication stream to the AOF (sections 1 and 2). Implemented in
   [#6046](https://github.com/valkey-io/valkey/pull/6046). On its own, this saves the
   CPU time to format each command twice. After a crash of the primary, a replica can
   also partially resync if it got e.g. a `PING` after the last write.
2. Serve `PSYNC` from the AOF (section 3). Not started.

Approving this design covers the configuration, the file format and both steps, but
not the answers to these open questions. The pull request for step 2 adds them to this
document, which is another major decision:

- How far behind may a replica be to be served from the AOF? Is that limit an option,
  which can also turn this off?
- Which thread reads, verifies and compresses the AOF?
- Can a replica get the rest of a file that a rewrite has replaced, as it can with an
  RDB file?

## Overview

A primary writes each change twice: to the replication stream, and to the AOF.
The replication stream also has commands that are only for replicas, like `PING`,
`PUBLISH`, `REPLCONF GETACK`, `CLUSTER SETSLOT` and `CLUSTER FAILOVER`, and the AOF has its own
`SELECT` commands and timestamps. Since the bytes differ, an offset in the
replication stream can't be found in the AOF. A replica that is too far behind for
the in-memory backlog therefore needs a full resync, even if everything that it
missed is in the primary's AOF.

With `aof-replication-alignment unified`, a primary writes the replication stream
itself to the AOF. Each byte of it then has a replication offset. The primary can
send what a replica missed from the AOF, and continue from the backlog once the
replica has caught up with it.

## User-Visible Interfaces

### Configuration

`aof-replication-alignment` replaces `aof-replication-offset`, which isn't in any
release yet.

- `no` (default): Only RDB base files record the replication ID and offset.
- `offset`: On a server that has or is a replica, each write to the AOF records them,
  so it can partially resync after a restart. The same as `aof-replication-offset yes`.
- `unified`: Like `offset`, but a primary writes the replication stream to the AOF.

### AOF Files

An INCR file with the replication stream has `repl-aligned 1` in the manifest. Each
block in it is the part of the stream that ends at the `reploff` in its header. A
`#TS:` annotation isn't part of the stream, so the header has the timestamp:

```text
#HDR:v1;len:45;replid:...;reploff:100545;ts:1700000000;\r\n
```

`valkey-check-aof --truncate-to-timestamp` reads `ts` from `#HDR:v1` headers the same
way as `#TS:` annotations (verifying checksums before truncating integrity-protected
files). [aof-header-spec.md](aof-header-spec.md) has the details.

### `INFO` Fields

- `aof_replication_alignment_state` in `INFO persistence` is what's in effect:
  `no`, `offset`, `unified`, or `suspended` while no offsets are recorded.
- Step 2 adds `state=send_aof` for a replica in `INFO replication`, and
  `sync_partial_aof_ok` in `INFO stats`. It counts the partial resyncs from the
  AOF, which `sync_partial_ok` includes.

## Design

### 1. Writing the Stream to the AOF

```text
  writes, PING, PUBLISH, ...
            |
            v
    replication stream ------> backlog and replicas
            |
            v
        AOF buffer ----------> #HDR:v1;len:L;reploff:E;...\r\n
                               <bytes E-L+1 to E of the stream>
```

A command is formatted once, and the AOF buffer gets the same bytes as the replicas.
Unified mode starts with a new INCR file, which doesn't need a rewrite. When it ends,
the server switches to a new non-aligned INCR file on the next `beforeSleep()` once
buffered bytes are flushed. While waiting to switch (normally at most one block, or
longer while a rewrite child is running or an AOF write fails), any further blocks
appended to the old file omit `reploff` so readers see where the aligned stream ended.

After a restart, the stream continues in the same file if the AOF ends with a recorded
offset. Otherwise it starts again at offset 0 in a new file, with a new replication ID.

| Unified mode ends when | It starts again |
| :--- | :--- |
| the server becomes a replica. It then does the same as with `offset`. | when it's promoted |
| an atomic slot migration to this node starts. Replicas get the stream of the source node, which lacks what its commands cause on this node, e.g. the writes of a module. | when the migration has ended |
| an AOF write fails (e.g. disk full). `PUBLISH` etc. would otherwise keep growing the AOF buffer while writes are rejected. | when writes succeed again |
| a write goes only to the replicas or only to the AOF, e.g. with `server.set_repl()` in a script. | after the next rewrite, because until then one of them lacks this write, or after a restart |
| the option is changed. This also schedules a rewrite, which replaces the files with `repl-aligned 1`. | |

The replication offset of a unified primary grows by the exact byte length of each
write, even without a backlog. So it keeps its replication ID when the backlog is
created or freed. In `no` and `offset` modes without a backlog, `primary_repl_offset`
only increments by 1 per write (for `WAITAOF`), so it doesn't match the byte offsets of
the replication stream. That's why the server rotates its replication ID (and clears
`replid2`) if unified mode starts or ends without a backlog, preventing a replica from
matching an incompatible offset range.

### 2. Loading the AOF

When loading an AOF, the server skips commands that are only for replicas: `PING`,
`PUBLISH`, `SPUBLISH`, `REPLCONF GETACK`, `CLUSTER SETSLOT`, and `CLUSTER FAILOVER`.
Running them would re-publish old messages, revert slot ownership to an earlier owner,
or trigger an old failover. Commands are matched by their command handler so
`rename-command` still skips them, with a fallback to the command name if a command is
disabled. Any new replica-only command added in the future must be added to this filter
(`aofIsReplicaOnlyCommand()`).

### 3. `PSYNC` from the AOF

```text
      PSYNC <replid> <offset>, but the offset isn't in the backlog
                              |
          valid ID, and the AOF has all of the missing bytes,
                   and there aren't too many of them?
                 /                                \
               no                                 yes
               |                                   |
          full resync                   +CONTINUE, state=send_aof
                                                   |
                                        send blocks from the AOF
                                                   |
                                        reached the backlog: online,
                                        continue from the backlog
```

- **ID:** As for any `PSYNC`, the ID has to be `replid`, or `replid2` with an offset
  up to `second_replid_offset`. The IDs stored in `#HDR:v1` headers aren't compared
  with it: each primary restart rotates `replid`, so a replica can accept the new ID
  via `+CONTINUE`, disconnect, and later ask with that new ID for an offset inside a
  pre-restart block still tagged with the older ID.
- **Limit:** After `+CONTINUE` a replica counts as connected, however far behind it
  is. It reports `master_link_status:up`, and it can win a failover and lose all that
  it didn't get yet. So the primary only serves a replica from the AOF while it misses
  less than a limit. If it falls further behind, it's disconnected and gets a full
  resync.
- **Reach:** The AOF is only used while it gets the stream, and only as far back as its
  blocks form a contiguous range ending at the current offset (`prev.reploff ==
  cur.reploff - cur.len`) with no gaps. A gap is a file without `repl-aligned 1`, a
  block without `reploff`, or a mismatch between adjacent blocks. Older blocks before a
  gap can reuse the same offsets in another history (e.g. if the primary couldn't
  restore its offset after a restart), so the search stops at the first gap — at most
  back to the last rewrite or promotion. Right after a rewrite, that can be less than
  the backlog. Replicas don't serve `PSYNC` from their AOF.
- **Old failover requests:** `SHUTDOWN FAILOVER` ends the stream with a `CLUSTER
  FAILOVER` for one replica. If the primary is restarted without that failover, a replica
  that gets this command from the AOF would take over, and the writes after it would be
  lost. So the AOF isn't used for offsets before it.
- **Sending:** The primary first creates the backlog if there is none, so that it has
  everything from then on. It locates the starting block by stepping through `#HDR:v1`
  headers using `len` (without parsing RESP payloads), and begins sending at byte
  `requested_off - (block.reploff - block.len + 1)` inside that block, since a replica
  can stop after any command. Each later block has to start where the last one ended.
  If there is none, because unified mode ended, the replica continues from the backlog
  if that has its offset, or else is disconnected. Until it's online, it doesn't count
  for `WAIT` and `min-replicas-to-write`.
- **Damaged files:** Only files with `integrity 1` are used, since damage in others
  would reach the replica unnoticed. Each block is verified before it's sent. If one
  is damaged or can't be read, the replica is disconnected. The primary doesn't serve
  this block and older ones again, so the next attempt is a full resync.
- **Cost:** The AOF usually isn't in the page cache, because background fsyncs drop
  it from there, and one block can be as large as one flush of the AOF buffer.
  Reading, verifying and compressing it must not block the main thread.
- **Rewrites:** If a rewrite replaces the file that a replica is served from, the
  replica is disconnected. It needs a full resync if neither the backlog nor the new
  files have its offset.

## Compatibility

- **Replicas:** They get the same stream as from the backlog, so older versions,
  `repl-compression` and TLS work without changes. The main channel of a dual-channel
  sync is always served from the backlog. A replica runs old `CLUSTER SETSLOT` commands
  from the AOF, so it can have an outdated slot owner until the next cluster bus
  message from the current one.
- **Older versions:** They ignore `repl-aligned 1` and load the files, but run the
  commands that are only for replicas. A cluster node that runs an old `CLUSTER
  SETSLOT` can delete keys in slots that it still owns. Before a downgrade, set
  `aof-replication-alignment` to `no`, wait for the rewrite that this schedules to
  succeed, and remove the `aof-replication-alignment` directive from the config file
  (older versions reject unknown directives at startup). The same rewrite step applies
  to a backup that an older version should load.
- **Pub/Sub:** Except in cluster mode, `PUBLISH` and `SPUBLISH` are in the replication
  stream, and so in the AOF until the next rewrite. They make it grow, and wait for the
  fsync with `appendfsync always`. With a lot of messages, `offset` is the better choice.
- **`appendfsync always`:** The server exits if an AOF write fails. With `unified`
  that can also happen when there are no writes, because of the `PING` to replicas.

## References

- [aof-header-spec.md](aof-header-spec.md): AOF headers and manifest
- [#3884](https://github.com/valkey-io/valkey/issues/3884),
  [#4412](https://github.com/valkey-io/valkey/issues/4412): discussions about aligning
  the AOF with replication, and `PSYNC` from the AOF
- [#5425](https://github.com/valkey-io/valkey/pull/5425): partial resync after a
  restart with `aof-replication-offset`
- [src/aof.c](../src/aof.c), [src/replication.c](../src/replication.c)
