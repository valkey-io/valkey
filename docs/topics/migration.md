---
title: Migration to Valkey
description: Choose how to move to Valkey from a RESP-compatible server
---

This guide helps you to move to Valkey from a server that speaks the RESP protocol.
In this guide, that server is called the *source server*.
It covers standalone instances and clusters.
To move from a key-value store that doesn't speak RESP, export the data with that store's tools and import it into Valkey; this guide does **not** cover that.

## What Valkey accepts

Valkey accepts the following:

* Clients: Valkey speaks RESP2 and RESP3. Client libraries that connect to the source server can connect to Valkey.
* Replication: Valkey can replicate from a source server that supports `PSYNC` or `SYNC` and sends a snapshot Valkey can read.
* Snapshot files: Valkey loads RDB files up to format version 11.
* Any RESP server: If none of the above applies, Valkey can still receive a copy of every key over RESP.
* Commands: For commands your application calls that Valkey doesn't have, see [Command mapping](migration-command-mapping.md).

The examples in this guide were tested with Valkey 9.2.1.
For more information on installation, refer to the [Install Valkey](installation.md) page.

## Choose how to move

Answer the following three questions in order and stop at the first yes:

1. **Is the source server only a cache, with the data kept in another database?**
   Point your application at an empty Valkey server.
   It fills up again as the application reads data that is missing from the cache.
   The impact depends on client query throughput. Until Valkey has warmed up, increased cache misses can put more load on the other database and may trigger a cache stampede.
   You don't need the rest of this guide.

2. **Can you change the application to write to both servers?**
   [Write to both servers](#write-to-both-servers): new writes go to the source server and Valkey, and you switch reads to Valkey when it holds everything.
   This works with any source server.

3. **Otherwise, move the data.**
   Run the two checks below to find the method that works best for your source server.

## Find the method for your source server

> **Tip:** If you already know which method works for your source server, go straight to [Replication](migration-standalone.md#replication), [Snapshot copy](migration-standalone.md#snapshot-copy), [Logical copy](migration-standalone.md#logical-copy), or [Migrate a cluster](migration-cluster.md).

Run these checks against a test Valkey server, **not** your production target.
Replace `<source-host>` and `<source-port>` with the source server's host and port.
The test server must be able to reach the source server over the network.

1. Start a test Valkey server on port 6400:

   ```
   $ valkey-server --port 6400 --logfile "$PWD/replication-test.log" --daemonize yes
   $ sleep 1
   $ valkey-cli -p 6400 PING
   PONG
   ```

2. Run the checks in order: if the first check passes, skip the second.

   **Replication:**
      Make the test server a replica of the source server, wait a few seconds, and compare the link and the key counts:

      ```
      $ valkey-cli -p 6400 REPLICAOF <source-host> <source-port>
      OK
      $ sleep 10
      $ valkey-cli -p 6400 INFO REPLICATION | grep master_link_status
      master_link_status:up
      $ valkey-cli -p 6400 DBSIZE
      (integer) 212
      $ valkey-cli -h <source-host> -p <source-port> --scan | wc -l
      212
      ```

      The check passes if the link is `up` and the two key counts match.
      The check fails if the link stays `down` and `DBSIZE` returns `(integer) 0`. The reason is in `replication-test.log`.
      Detach the test server when you're done:

      ```
      $ valkey-cli -p 6400 REPLICAOF NO ONE
      OK
      ```

   **Snapshot:**
      Make the source server write a snapshot file, copy it into a new folder, and start a second test server on port 6401 with that folder as its data directory.
      Replace `<snapshot-file>` with the source server's snapshot file; [Snapshot copy](migration-standalone.md#snapshot-copy), step 1, shows how to find it.

      ```
      $ valkey-cli -h <source-host> -p <source-port> LASTSAVE
      (integer) 1797422172
      $ valkey-cli -h <source-host> -p <source-port> BGSAVE
      Background saving started
      $ valkey-cli -h <source-host> -p <source-port> LASTSAVE
      (integer) 1797422268
      $ mkdir snapshot-test
      $ scp <source-host>:<snapshot-file> snapshot-test/dump.rdb
      $ valkey-server --port 6401 --dir "$PWD/snapshot-test" --logfile "$PWD/snapshot-test.log" --daemonize yes
      $ sleep 5
      $ valkey-cli -p 6401 DBSIZE
      (integer) 212
      $ valkey-cli -p 6401 SHUTDOWN NOSAVE
      ```

      `BGSAVE` writes the snapshot in the background, so the source server keeps serving clients. Run `LASTSAVE` until it returns a newer time than before `BGSAVE`, then copy the file.
      If `BGSAVE` returns `ERR Background save already in progress`, the source server is already writing a snapshot. Wait until `LASTSAVE` returns a newer time, then run `BGSAVE` again.
      The check passes if the key count matches.
      If `DBSIZE` returns `LOADING`, Valkey is still loading the snapshot: wait a few seconds and run it again.
      If `DBSIZE` can't connect, Valkey couldn't load the snapshot, and the check fails. The reason is in `snapshot-test.log`.

      > **Tip:** If Valkey couldn't load the snapshot because of `Can't handle RDB format version N`, you can try [relaxed loading](migration-compatibility.md#load-a-snapshot-with-a-newer-format-version) before you count the check as failed.

3. When you're done with the checks, stop the test server:

   ```
   $ valkey-cli -p 6400 SHUTDOWN NOSAVE
   ```

| Result | Use | Downtime | If that doesn't suit you |
|--------|-----|----------|--------------------------|
| Replication passes | [Replication](migration-standalone.md#replication), or for a cluster, [add Valkey nodes and fail over](migration-cluster.md#add-valkey-nodes-and-fail-over) | Seconds | [Snapshot copy](migration-standalone.md#snapshot-copy) |
| Only the snapshot passes | [Snapshot copy](migration-standalone.md#snapshot-copy) | Grows with the size of the data | [Logical copy](migration-standalone.md#logical-copy) |
| Both fail | [Logical copy](migration-standalone.md#logical-copy), or for a cluster, [copy into a new Valkey cluster](migration-cluster.md#copy-into-a-new-valkey-cluster) | Grows with the size of the data | |

> **Tip:** To move only some keys, use [`MIGRATE`](migration-standalone.md#move-only-some-keys) if the replication check passed, or a [logical copy](migration-standalone.md#logical-copy) with `--match` otherwise.

## Migration steps

With your chosen method from the table above:

1. Check what your data needs:
   * For a logical copy, check [Data types](migration-compatibility.md#data-types) and [Modules](migration-compatibility.md#modules), then go to step 2.
   * For other methods, read the full [Migration compatibility](migration-compatibility.md) page.
2. [Prepare the source server](migration-prepare.md): record the key count, types, and TTLs, check the commands your application calls, and recreate configuration and ACL users on Valkey.
3. Migrate the data: [standalone instance](migration-standalone.md) or [cluster](migration-cluster.md).
   With replication, the source keeps accepting writes until a short stop while you switch to Valkey.
   With a snapshot copy or a logical copy, stop writes to the source from the start of the copy until clients use Valkey.
4. When the method page sends you there: [verify the data](migration-verify.md#verify-the-migrated-data), [switch clients](migration-verify.md#switch-clients-to-valkey), and keep a way to [roll back](migration-verify.md#roll-back).

## Write to both servers

This is an alternative for teams that can change their application code. New writes go to both servers while older keys are copied over, so it is not required to know whether Valkey can replicate from the source or load its snapshots.

1. Create the Valkey server and recreate the source server's configuration and ACL users on it.
2. Change the application so that every write, including deletes and expirations, goes to both servers.
   If a write fails on one server, the application must retry it or record it, or the two servers drift apart.
3. Copy the keys that existed before step 2.
   If every key has a TTL, you can wait for the old keys to expire instead.
   Otherwise, run a [logical copy](migration-standalone.md#logical-copy) while the application writes to both servers.
   A key that the application changes or deletes while the copy reads it can end up on Valkey with its older value, or come back after the delete. This was rare in tests, but key counts and sample values don't show it. If every key must be exact, stop writes before you switch reads and run the copy again.
4. [Verify the data](migration-verify.md#verify-the-migrated-data).
5. Switch reads to Valkey, then stop writing to the source server.
