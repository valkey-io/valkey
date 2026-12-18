---
title: Verify, switch clients, and roll back
description: Verify the migrated data, switch clients to Valkey, and roll back if needed
---

After the data is on Valkey, check that it matches the source server, then switch clients.

## Verify the migrated data

1. Count keys on Valkey the same way you counted them when you [prepared the source server](migration-prepare.md), and compare.
   If Valkey has fewer keys, list the missing ones:

   ```
   $ valkey-cli -h <source-host> -p <source-port> --scan --no-raw | sort -u > source-keys.txt
   $ valkey-cli -h <valkey-host> -p <valkey-port> --scan --no-raw | sort -u > valkey-keys.txt
   $ comm -23 source-keys.txt valkey-keys.txt
   ```

   No output means no keys are missing.

2. Read the sample keys you saved in step 6 of [Prepare the source server](migration-prepare.md) on Valkey, and compare the values and TTLs.
   Hash fields and set members can come back in any order, so the order may differ between the source server and Valkey. For a hash, check that each field has the same value. For a set, compare the members sorted. Lists and sorted sets keep their order, so compare them as they are.

   ```
   $ valkey-cli -h <valkey-host> -p <valkey-port> GET app:string
   "hello"
   $ valkey-cli -h <valkey-host> -p <valkey-port> HGETALL app:hash
   1) "name"
   2) "Alice"
   3) "age"
   4) "33"
   5) "country"
   6) "Brazil"
   $ valkey-cli -h <valkey-host> -p <valkey-port> LRANGE app:list 0 -1
   1) "a"
   2) "b"
   3) "c"
   4) "d"
   $ valkey-cli -h <valkey-host> -p <valkey-port> SMEMBERS app:set | sort
   x
   y
   z
   $ valkey-cli -h <valkey-host> -p <valkey-port> ZRANGE app:zset 0 -1 WITHSCORES
   1) "one"
   2) "1"
   3) "two"
   4) "2"
   5) "three"
   6) "3"
   $ valkey-cli -h <valkey-host> -p <valkey-port> XRANGE app:stream - +
   1) 1) "1-1"
      2) 1) "field"
         2) "value"
   $ valkey-cli -h <valkey-host> -p <valkey-port> PTTL app:ttl
   (integer) 3571208
   ```

## Switch clients to Valkey

Point your application at Valkey's host and port.
Writes on the source server stay stopped from the step where you stopped them on the method page.

Congratulations! You have successfully migrated to Valkey.

## Roll back

Keep the source server running, unchanged, until you have confirmed that Valkey serves your application correctly.
If you need to go back:

1. Stop writes to Valkey.
2. If the source server is still paused from the migration, end the pause with `CLIENT UNPAUSE`.
3. Point clients back at the source server. To keep the writes made to Valkey, first copy them back, as described below.

Writes made to Valkey after the switch aren't on the source server.
To keep them, copy them back with a [logical copy](migration-standalone.md#logical-copy) before you point clients back.
The copy doesn't remove keys that were deleted on Valkey, so empty the source server first: then deleted keys stay deleted.
