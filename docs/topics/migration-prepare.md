---
title: Prepare the source server
description: Record what the source server holds and recreate its settings on Valkey before you migrate
---

Before you migrate, record what the source server holds, so that you can check later that Valkey holds the same data.
Replace `<source-host>` and `<source-port>` with the source server's host and port.

1. **Key count.** Count the keys:

   ```
   $ valkey-cli -h <source-host> -p <source-port> --scan --no-raw --count 1000 | wc -l
   212
   ```

   If the source server uses more than one database, repeat with `-n <db>` for each one.

2. **Data types.** Count the keys of each type:

   ```
   $ valkey-cli -h <source-host> -p <source-port> --bigkeys
   ...
   1 hyperloglogs with 0 ? (00.48% of keys, avg size 0.00)
   202 strings with 699 bytes (96.19% of keys, avg size 3.46)
   1 bitmaps with 0 ? (00.48% of keys, avg size 0.00)
   ...
   ```

   Check the types against [Data types](migration-compatibility.md#data-types) and [Modules](migration-compatibility.md#modules).

3. **Commands in use.** List the commands your application calls, and check them against [Command mapping](migration-command-mapping.md).

   ```
   $ valkey-cli -h <source-host> -p <source-port> INFO COMMANDSTATS
   # Commandstats
   ...
   cmdstat_set:calls=212,usec=1874,usec_per_call=8.84,rejected_calls=0,failed_calls=0
   ...
   ```

   Each `cmdstat_` line names a command and how often it was called since the source server started.
   If there are no `cmdstat_` lines, list the commands from your application code.

4. **Memory.** Record the memory the data uses, and make sure the Valkey server has room for it.

   ```
   $ valkey-cli -h <source-host> -p <source-port> INFO MEMORY | grep used_memory_human
   used_memory_human:1.96M
   ```

   > **Note:** If the command prints nothing, the source server doesn't report memory use. This is common for servers that keep data on disk. Valkey keeps all data in memory, so find out how much it needs before you migrate by following these steps: run a [logical copy](migration-standalone.md#logical-copy) into a test Valkey server, then run `valkey-cli -p <port> INFO MEMORY | grep used_memory_human` on it. If Valkey runs out of memory during a copy and `maxmemory-policy` is set to an eviction policy, such as `allkeys-lru`, Valkey removes keys to make room. The copy still reports every key as copied. Set `maxmemory` on every Valkey server or cluster node above the memory the data uses, and compare key counts after the copy. For how Valkey behaves when it runs out of memory, see [Key eviction](lru-cache.md).

5. **Settings and users.** Record the ACL users, `maxmemory`, `maxmemory-policy`, and persistence settings, and recreate them on Valkey.

   ```
   $ valkey-cli -h <source-host> -p <source-port> ACL LIST
   1) "user default on nopass sanitize-payload ~* &* +@all"
   $ valkey-cli -h <source-host> -p <source-port> CONFIG GET requirepass
   1) "requirepass"
   2) ""
   $ valkey-cli -h <source-host> -p <source-port> CONFIG GET maxmemory
   1) "maxmemory"
   2) "0"
   $ valkey-cli -h <source-host> -p <source-port> CONFIG GET maxmemory-policy
   1) "maxmemory-policy"
   2) "noeviction"
   $ valkey-cli -h <source-host> -p <source-port> CONFIG GET save
   1) "save"
   2) "3600 1 300 100 60 10000"
   $ valkey-cli -h <source-host> -p <source-port> CONFIG GET appendonly
   1) "appendonly"
   2) "no"
   ```

   If a command returns an error or nothing, read the setting from the source server's configuration file or startup options.

   > **Note:** If a command returns nothing, an empty array, or `ERR unknown command`, the source server doesn't have that setting; skip it.

6. **Sample keys.** Pick a few keys of each type and save their values and TTLs.
   You compare them with Valkey in [Verify the migrated data](migration-verify.md#verify-the-migrated-data).

   In this example, the keys are named after their type; use your own key names:

   ```
   $ valkey-cli -h <source-host> -p <source-port> GET app:string
   "hello"
   $ valkey-cli -h <source-host> -p <source-port> HGETALL app:hash
   1) "name"
   2) "Alice"
   3) "age"
   4) "33"
   5) "country"
   6) "Brazil"
   $ valkey-cli -h <source-host> -p <source-port> LRANGE app:list 0 -1
   1) "a"
   2) "b"
   3) "c"
   4) "d"
   $ valkey-cli -h <source-host> -p <source-port> SMEMBERS app:set | sort
   x
   y
   z
   $ valkey-cli -h <source-host> -p <source-port> ZRANGE app:zset 0 -1 WITHSCORES
   1) "one"
   2) "1"
   3) "two"
   4) "2"
   5) "three"
   6) "3"
   $ valkey-cli -h <source-host> -p <source-port> XRANGE app:stream - +
   1) 1) "1-1"
      2) 1) "field"
         2) "value"
   $ valkey-cli -h <source-host> -p <source-port> PTTL app:ttl
   (integer) 3574629
   ```

Next: migrate a [standalone instance](migration-standalone.md) or a [cluster](migration-cluster.md).
