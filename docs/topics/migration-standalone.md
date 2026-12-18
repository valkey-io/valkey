---
title: Migrate a standalone instance
description: Migrate a standalone server to Valkey with replication, a snapshot copy, MIGRATE, or a logical copy
---

This page describes three ways to migrate a standalone source server to Valkey, and one way to move only some keys.
To find out which ones your source server supports, see [Migration to Valkey](migration.md#find-the-method-for-your-source-server).

* [Replication](#replication): Valkey replicates from the source server, then you promote it. Downtime of seconds.
* [Snapshot copy](#snapshot-copy): copy a snapshot file from the source server and start Valkey with it.
* [Logical copy](#logical-copy): read every key over RESP and write it to Valkey. Works with any source server.
* [Move only some keys](#move-only-some-keys): move selected keys with `MIGRATE`. Only if the replication check passed.

The examples were tested with Valkey 9.2.1.
Replace the values in angle brackets, such as `<source-host>`, with your own.

Before you start, [prepare the source server](migration-prepare.md).

## Replication

Valkey connects to the source server as a replica, receives a full copy of the data, and then receives every write as it happens.
You switch clients after Valkey has caught up.

1. If the source server requires a password, set it on Valkey.
   Set `masteruser` only if the source server uses ACL users.

   ```
   $ valkey-cli -h <valkey-host> -p <valkey-port> CONFIG SET masterauth <password>
   OK
   $ valkey-cli -h <valkey-host> -p <valkey-port> CONFIG SET masteruser <user>
   OK
   ```

2. On Valkey, start replicating from the source server. Valkey connects to the source server's port:

   ```
   $ valkey-cli -h <valkey-host> -p <valkey-port> REPLICAOF <source-host> <source-port>
   OK
   ```

3. Check the replication status:

   ```
   $ valkey-cli -h <valkey-host> -p <valkey-port> INFO REPLICATION
   # Replication
   role:slave
   master_host:<source-host>
   master_port:<source-port>
   master_link_status:up
   ...
   ```

   `master_link_status:up` means the initial copy has finished and Valkey is receiving writes.

   > **Note:** If the source server receives many writes during the initial copy, the link can stay `down` or drop and restart. If the source server's log shows `exceeding output buffer hard limit`, record the current limit, remove the limit for replicas until the link is `up`, then set the recorded value back:

      ```
      $ valkey-cli -h <source-host> -p <source-port> CONFIG GET client-output-buffer-limit
      $ valkey-cli -h <source-host> -p <source-port> CONFIG SET client-output-buffer-limit "replica 0 0 0"
      ```

4. Compare key counts on both servers, as described in [Verify the migrated data](migration-verify.md#verify-the-migrated-data).

5. Stop writes on the source server, and wait until the replication offsets match:
   `master_repl_offset` on the source server must equal `slave_repl_offset` on Valkey.

   ```
   $ valkey-cli -h <source-host> -p <source-port> CLIENT PAUSE 600000 WRITE
   OK
   $ valkey-cli -h <source-host> -p <source-port> INFO REPLICATION | grep master_repl_offset
   master_repl_offset:4874
   $ valkey-cli -h <valkey-host> -p <valkey-port> INFO REPLICATION | grep slave_repl_offset
   slave_repl_offset:4874
   ```

   `CLIENT PAUSE ... WRITE` holds write commands for the given time, here 600000 milliseconds (10 minutes), and lets reads through.
   Choose a time longer than the rest of the migration: when the pause ends, clients that still point at the source server write to it again, and those writes don't reach Valkey.
   If the source server replies with an error, stop the applications that write to it instead.

6. Promote Valkey:

   ```
   $ valkey-cli -h <valkey-host> -p <valkey-port> REPLICAOF NO ONE
   OK
   ```

   `INFO REPLICATION` now shows `role:master` and `connected_slaves:0`.

7. Point clients at Valkey. Keep the source server running until you no longer need to [roll back](migration-verify.md#roll-back).

## Snapshot copy

The source server writes its data to a snapshot file, and Valkey loads the file when it starts.
Writes made to the source server after the snapshot aren't copied, so writes stay stopped from step 2 until clients point at Valkey.

1. Find where the source server writes its snapshot:

   ```
   $ valkey-cli -h <source-host> -p <source-port> CONFIG GET dir
   1) "dir"
   2) "/data"
   $ valkey-cli -h <source-host> -p <source-port> CONFIG GET dbfilename
   1) "dbfilename"
   2) "dump.rdb"
   ```

   The snapshot file is the `dir` value followed by the `dbfilename` value, here `/data/dump.rdb`.
   It's `<snapshot-file>` in the steps below.

2. Stop writes on the source server.

   ```
   $ valkey-cli -h <source-host> -p <source-port> CLIENT PAUSE 600000 WRITE
   OK
   ```

   As in [Replication](#replication), step 5: choose a time longer than the rest of the migration, and if the source server replies with an error, stop the applications that write to it instead.

3. Write the snapshot:

   ```
   $ valkey-cli -h <source-host> -p <source-port> SAVE
   OK
   ```

   > **Note:** `SAVE` blocks the source server until the file is written.

   > **Tip:** On a large dataset, run `BGSAVE` instead, and wait until `LASTSAVE` returns a newer time.

   ```
   $ valkey-cli -h <source-host> -p <source-port> LASTSAVE
   (integer) 1796818573
   $ valkey-cli -h <source-host> -p <source-port> BGSAVE
   Background saving started
   $ valkey-cli -h <source-host> -p <source-port> LASTSAVE
   (integer) 1796818580
   ```

4. Copy the file to the Valkey data directory, `<valkey-data-dir>`, as `dump.rdb`:

   ```
   $ scp <source-host>:<snapshot-file> <valkey-data-dir>/dump.rdb
   ```

5. Start Valkey with AOF turned off:

   ```
   $ valkey-server --port <valkey-port> --dir <valkey-data-dir> --appendonly no
   ```

   > **Note:** AOF must be off when Valkey starts. Otherwise Valkey ignores the snapshot and starts empty.

6. Check that Valkey loaded the file:

   ```
   $ valkey-cli -h <valkey-host> -p <valkey-port> DBSIZE
   (integer) 212
   ```

7. Turn on AOF, if you use it.

   ```
   $ valkey-cli -h <valkey-host> -p <valkey-port> CONFIG SET appendonly yes
   OK
   ```

   Also set `appendonly yes` in Valkey's configuration file, so that AOF stays on after a restart.

8. [Verify the data](migration-verify.md#verify-the-migrated-data), then point clients at Valkey.

## Logical copy

A logical copy reads each key from the source server over RESP and writes it to Valkey.
It needs no replication support and no shared file format, so it works with every source server.
It is a point-in-time copy: stop writes on the source server before you start, and keep them stopped until clients point at Valkey.

The following script does a logical copy. Save it as `valkey_copy.py`.
The script is an example, not a supported tool, read it before you run it, and adapt it to your data.
It copies one key at a time and reads each value whole, so it is slow on large datasets.
In tests it copied about 1,400 to 2,300 keys per second, or 10 to 16 minutes per million keys.
It walks the keyspace with `SCAN`, reads each key with the command for its type, writes it to Valkey with its TTL, and reports the keys it skipped.

The script needs Python 3 and the [valkey-py](https://github.com/valkey-io/valkey-py) client library.
Install the library in a virtual environment:

```
$ python3 -m venv valkey-migration
$ source valkey-migration/bin/activate
$ pip install valkey
```

Run the script from the same shell, so that it uses the virtual environment.

```python
import argparse
import valkey

parser = argparse.ArgumentParser(description="Copy every key from a source server to Valkey.")
parser.add_argument("source_host")
parser.add_argument("source_port", type=int)
parser.add_argument("valkey_host")
parser.add_argument("valkey_port", type=int)
parser.add_argument("--db", type=int, default=0, help="database number to copy (default 0)")
parser.add_argument("--source-user", default=None)
parser.add_argument("--source-password", default=None)
parser.add_argument("--valkey-user", default=None)
parser.add_argument("--valkey-password", default=None)
parser.add_argument("--cluster", action="store_true", help="Valkey is a cluster")
parser.add_argument("--match", default="*", help="copy only keys whose names match this pattern (default: all keys)")
args = parser.parse_args()

src = valkey.Valkey(host=args.source_host, port=args.source_port, db=args.db,
                    username=args.source_user, password=args.source_password)
if args.cluster:
    dst = valkey.ValkeyCluster(host=args.valkey_host, port=args.valkey_port,
                               username=args.valkey_user, password=args.valkey_password)
else:
    dst = valkey.Valkey(host=args.valkey_host, port=args.valkey_port, db=args.db,
                        username=args.valkey_user, password=args.valkey_password)
copied, skipped = 0, []
try:  # does the source support hash field expirations?
    src.execute_command("HTTL", "valkey-copy-probe", "FIELDS", 1, "f")
    field_ttls = True
except valkey.ResponseError:
    field_ttls = False

def write(p, key, kind):
    if kind == "string":
        p.set(key, src.get(key))
    elif kind == "hash":
        fields = src.hgetall(key)
        p.hset(key, mapping=fields)
        if field_ttls and fields:
            ttls = src.execute_command("HTTL", key, "FIELDS", len(fields), *fields)
            for field, ttl in zip(fields, ttls):
                if ttl >= 0:
                    p.execute_command("HEXPIRE", key, max(ttl, 1), "FIELDS", 1, field)
                elif ttl == -2:
                    p.hdel(key, field)
    elif kind == "list":
        p.rpush(key, *src.lrange(key, 0, -1))
    elif kind == "set":
        p.sadd(key, *src.smembers(key))
    elif kind == "zset":
        p.zadd(key, dict(src.zrange(key, 0, -1, withscores=True)))
    elif kind == "stream":
        entries = src.xrange(key)
        if not entries:
            raise ValueError("empty stream")
        for entry_id, fields in entries:
            p.xadd(key, fields, id=entry_id)
    else:
        raise ValueError("unsupported type")

for key in src.scan_iter(match=args.match, count=1000):
    kind = src.type(key).decode()
    if kind == "bitmap":
        kind = "string"
    elif kind == "none" and src.exists(key):
        kind = "stream"
    p = dst.pipeline()
    p.delete(key)
    try:
        ttl = src.pttl(key)
        write(p, key, kind)
        if ttl > 0:
            p.pexpire(key, ttl)
        p.execute()
    except (ValueError, valkey.ValkeyError) as e:
        if not src.exists(key):
            e = "expired or deleted during the copy"
        skipped.append((key, kind, e))
        continue
    copied += 1

print(f"copied {copied} keys, skipped {len(skipped)}")
for key, kind, e in skipped:
    print(f"  skipped {key.decode()} (type {kind}): {e}")
```

The script copies database 0 without a password by default. Add these options if you need them:

* `--db <number>`: copy another database.
* `--source-user <user>` and `--source-password <password>`: log in to the source server.
* `--valkey-user <user>` and `--valkey-password <password>`: log in to Valkey.
* `--cluster`: Valkey is a cluster. See [Copy into a new Valkey cluster](migration-cluster.md#copy-into-a-new-valkey-cluster).
* `--match <pattern>`: copy only keys whose names match the pattern, for example `--match "user:*"`.

To migrate with a logical copy:

1. Stop writes on the source server, as in [Replication](#replication), step 5:

   ```
   $ valkey-cli -h <source-host> -p <source-port> CLIENT PAUSE 600000 WRITE
   OK
   ```

2. Record the key count with `SCAN`, as described in [Prepare the source server](migration-prepare.md).
3. Run the copy, with the source server first and Valkey second:

   ```
   $ python3 valkey_copy.py <source-host> <source-port> <valkey-host> <valkey-port>
   copied 211 keys, skipped 1
     skipped app:hll (type hyperloglog): unsupported type
   ```

4. Check the skipped keys against [Data types](migration-compatibility.md#data-types).
5. [Verify the data](migration-verify.md#verify-the-migrated-data).
6. Point clients at Valkey.

> **Tip:** The script copies one key at a time. Run it once against a test Valkey server to measure how long your data takes. If that's longer than the downtime you can accept, and the replication or snapshot check passed, use that method instead.

## Move only some keys

Use this section only if the replication check in [Migration to Valkey](migration.md#find-the-method-for-your-source-server) passed.
Otherwise, move only some keys with a [logical copy](#logical-copy) and `--match`.

[MIGRATE](../commands/migrate.md) moves one or more keys from the source server to Valkey.
The source server serializes each key with `DUMP` and sends it to Valkey, which restores it with its TTL.

1. Check the keys on the source server:

   ```
   $ valkey-cli -h <source-host> -p <source-port> GET greeting
   "Hello Valkey"
   $ valkey-cli -h <source-host> -p <source-port> HGETALL user:1
   1) "name"
   2) "Alice"
   3) "country"
   4) "Brazil"
   ```

2. On the source server, run `MIGRATE` with Valkey's host and port:

   ```
   $ valkey-cli -h <source-host> -p <source-port> MIGRATE <valkey-host> <valkey-port> "" 0 5000 COPY REPLACE KEYS greeting user:1 session:1
   OK
   ```

   where:

   * `""`: an empty key name, because the keys follow `KEYS`. To move one key, put its name here and leave out `KEYS`.
   * `0`: the database number on Valkey.
   * `5000`: the timeout in milliseconds.
   * `COPY`: keep the keys on the source server.
   * `REPLACE`: overwrite keys that already exist on Valkey.
   * `KEYS`: the keys to move. Replace `greeting user:1 session:1` with your key names.

   If Valkey requires a password, add `AUTH <password>` or `AUTH2 <user> <password>` before `KEYS`.

3. Check the keys on Valkey. Keys with a TTL keep it:

   ```
   $ valkey-cli -h <valkey-host> -p <valkey-port> GET greeting
   "Hello Valkey"
   $ valkey-cli -h <valkey-host> -p <valkey-port> TTL session:1
   (integer) 3594
   ```

Next: [Verify the data, switch clients, and roll back](migration-verify.md).
