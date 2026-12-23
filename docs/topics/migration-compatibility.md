---
title: Migration compatibility
description: What Valkey needs from a source server to migrate its data, and the errors that show a method won't work
---

This page lists what Valkey needs from a source server for each migration method.
To find out which methods your source server supports, run the checks in [Migration to Valkey](migration.md#find-the-method-for-your-source-server).

## What each method needs

| Method | The source server must |
|--------|------------------------|
| Replication | Accept `PSYNC` or `SYNC` from a replica and send a snapshot in an RDB format that Valkey can read. |
| Snapshot copy | Write a snapshot file in an RDB format that Valkey can read. |
| `MIGRATE` (some keys only) | Support the [MIGRATE](../commands/migrate.md) command in standalone mode, and produce `DUMP` payloads that Valkey can read. |
| Logical copy | Accept RESP connections and support [SCAN](../commands/scan.md), [TYPE](../commands/type.md), [PTTL](../commands/pttl.md), and the read commands for each data type it stores. |

Valkey reads RDB format versions up to 11, and the versions that Valkey itself writes.

### Load a snapshot with a newer format version

Use this only if the snapshot check failed with `Can't handle RDB format version N`.

Valkey 8.1 and later can try to load a snapshot with a newer format version.
Set `rdb-version-check relaxed` on a test server and start it with the snapshot.
Valkey loads every value it can read and exits at the first one it can't, with `Can't handle foreign type or opcode N`.
If it exits, use a logical copy.
If it loads, [verify the data](migration-verify.md#verify-the-migrated-data), and set `rdb-version-check` back to `strict` afterwards.

```
$ valkey-server --port <valkey-port> --dir <valkey-data-dir> --appendonly no --rdb-version-check relaxed
...
* Done loading RDB, keys loaded: 211, keys expired: 0, all fields expired hashes: 0.
* DB loaded from disk: 0.023 seconds
* Ready to accept connections tcp
$ valkey-cli -h <valkey-host> -p <valkey-port> CONFIG SET rdb-version-check strict
OK
```

Each log line starts with a process ID and a timestamp, left out here.

## Errors that identify a method

If a check from [Migration to Valkey](migration.md#find-the-method-for-your-source-server) fails, the Valkey log shows one of these errors.

| Error | Meaning | Use instead |
|-------|---------|-------------|
| `PRIMARY aborted replication with an error: ERR unknown command`, followed by `SYNC` | The source server doesn't support replication to other servers. | Snapshot copy or logical copy |
| `Primary does not support PSYNC or is in error state` followed by a failed `SYNC` | The source server doesn't support replication to other servers. | Snapshot copy or logical copy |
| `Can't handle RDB format version N` | The snapshot uses a format version Valkey doesn't read. | [Relaxed loading](#load-a-snapshot-with-a-newer-format-version), or logical copy |
| `Can't handle foreign type or opcode N in RDB with version N` | With relaxed loading, the snapshot holds a value Valkey can't read. | Logical copy |
| `ERR DUMP payload version or checksum are wrong` | Reply to `MIGRATE`: the `DUMP` payload uses a newer format than Valkey reads. | Logical copy |

## Data types

Valkey supports strings, hashes, lists, sets, sorted sets, and streams.
Bitmaps, HyperLogLogs, and geospatial indexes are stored as strings and sorted sets.

| On the source server | What happens in a logical copy |
|----------------------|--------------------------------|
| `TYPE` replies `bitmap` | The key is copied as a string. |
| `TYPE` replies `hyperloglog` | The key is skipped. Rebuild it on Valkey from your source data. |
| Members of a set or sorted set expire individually | The members are copied without their expiration. |
| Hash fields expire individually | The fields keep their expiration if the source server supports `HTTL`. Otherwise they are copied without it. |
| A stream has consumer groups | The entries are copied, but the consumer groups aren't, including their pending entries and last-delivered IDs. Before consumers connect, create each group on Valkey with `XGROUP CREATE <key> <group> <last-delivered-id>`, using the ID that `XINFO GROUPS` shows on the source server. Entries that were pending on the source server aren't delivered again. |

## Modules

Keys created by a module have a type that only that module can read.
Every migration method fails for these keys if Valkey doesn't load an equivalent module.
To find module equivalents, see [Command mapping](migration-command-mapping.md#modules-and-extended-data-types).

## Configuration

A configuration directive that Valkey doesn't know stops Valkey from starting.
Start from the default Valkey configuration and copy over the settings you recorded in [Prepare the source server](migration-prepare.md).

Next: [Prepare the source server](migration-prepare.md).
