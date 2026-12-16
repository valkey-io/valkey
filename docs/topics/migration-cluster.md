---
title: Migrate a cluster
description: Migrate a cluster to Valkey by adding Valkey nodes as replicas and failing over, or by copying into a new Valkey cluster
---

This page describes two ways to migrate a source cluster to Valkey.
To find out which one your source cluster supports, run the checks in [Migration to Valkey](migration.md#find-the-method-for-your-source-server) against one of its primaries.

* [Add Valkey nodes and fail over](#add-valkey-nodes-and-fail-over): Valkey nodes join the source cluster as replicas and take over each shard. Works if Valkey can replicate from the source server and the source cluster accepts Valkey nodes through the cluster bus.
* [Copy into a new Valkey cluster](#copy-into-a-new-valkey-cluster): build a separate Valkey cluster and copy the data into it. Works with every source cluster.

Before you start, [prepare the source cluster](migration-prepare.md). Run the steps against every primary.

Replace the values in angle brackets with your own. `<source-node-host>` and `<valkey-node-host>` stand for one node; repeat the step for each node.

## Add Valkey nodes and fail over

You add one Valkey node per primary as a replica, let it sync, and promote it with `CLUSTER FAILOVER`.
Clients that follow cluster redirects keep working throughout, and each shard is briefly unavailable for writes during its failover.

The example was tested with a source cluster of three primaries and Valkey 9.2.1, all on the same network.

1. List the nodes of the source cluster and check that every node is `connected`:

   ```
   $ valkey-cli -h <source-node-host> -p <source-node-port> CLUSTER NODES
   6820ff30a5a7708121bbf6a039cfea073ea0a42e 172.18.0.11:6379@16379 myself,master - 0 0 1 connected 0-5460
   07b146747e89c6a8c0d79c0f7138603ede4cdf5c 172.18.0.12:6379@16379 master - 0 1764763021000 2 connected 5461-10922
   1aa9bfd1c4a1dcd45c7f8ea32dcda756846d72b4 172.18.0.13:6379@16379 master - 0 1764763021512 3 connected 10923-16383
   ```

   The first field is the node ID. You need the IDs of the primaries in step 3.

2. Start one Valkey node per source primary with cluster mode on. For example, with this `valkey.conf`:

   ```
   port <valkey-node-port>
   cluster-enabled yes
   cluster-config-file nodes.conf
   cluster-node-timeout 5000
   ```

   ```
   $ valkey-server valkey.conf
   ```

3. Add each Valkey node as a replica of one primary:

   ```
   $ valkey-cli --cluster add-node <valkey-node-host>:<valkey-node-port> <source-node-host>:<source-node-port> \
       --cluster-replica --cluster-master-id <source-primary-id>
   ...
   [OK] New node added correctly.
   ```

   The first address is the new node; the second is any node already in the cluster.
   `<source-primary-id>` is the ID of the primary from step 1.
   Repeat for each primary.

4. Wait until each Valkey node has synced. On each Valkey node, `INFO REPLICATION` shows `master_link_status:up`, and `DBSIZE` matches its primary.

   ```
   $ valkey-cli -h <valkey-node-host> -p <valkey-node-port> INFO REPLICATION | grep master_link_status
   master_link_status:up
   $ valkey-cli -h <valkey-node-host> -p <valkey-node-port> DBSIZE
   (integer) 70
   $ valkey-cli -h <source-node-host> -p <source-node-port> DBSIZE
   (integer) 70
   ```

   If a Valkey node's link stays `down` or keeps restarting on a busy source node, see the note in [Replication](migration-standalone.md#replication), step 3.

5. Stop writes, then compare replication offsets for each pair: `master_repl_offset` on the primary must equal `slave_repl_offset` on its Valkey replica.

   ```
   $ valkey-cli -h <source-node-host> -p <source-node-port> CLIENT PAUSE 600000 WRITE
   OK
   $ valkey-cli -h <source-node-host> -p <source-node-port> INFO REPLICATION | grep master_repl_offset
   master_repl_offset:14
   $ valkey-cli -h <valkey-node-host> -p <valkey-node-port> INFO REPLICATION | grep slave_repl_offset
   slave_repl_offset:14
   ```

   Run `CLIENT PAUSE` on every source primary. As in [Replication](migration-standalone.md#replication), step 5: choose a time longer than the rest of the migration, and if the source server replies with an error, stop the applications that write to it instead.

6. On each Valkey node, take over its shard:

   ```
   $ valkey-cli -h <valkey-node-host> -p <valkey-node-port> CLUSTER FAILOVER
   OK
   ```

   `CLUSTER NODES` now shows the Valkey nodes as `master` and the source nodes as `slave`.

   Until you remove the source nodes in step 7, you can roll back: on each source node, end the pause from step 5 and take its shard back.
   The source nodes keep replicating from Valkey, so they have the writes made to Valkey since this step.

   ```
   $ valkey-cli -h <source-node-host> -p <source-node-port> CLIENT UNPAUSE
   OK
   $ valkey-cli -h <source-node-host> -p <source-node-port> CLUSTER FAILOVER
   OK
   ```

   > **Note:** Pointing clients back at the source nodes doesn't roll back. The source nodes redirect every request to the Valkey nodes, which own the slots.

7. Remove the source nodes. For each one, pass any remaining node and the ID of the node to remove:

   ```
   $ valkey-cli --cluster del-node <valkey-node-host>:<valkey-node-port> <source-node-id>
   ...
   [OK] Node <source-node-id> removed from the cluster.
   ```

   The removed node keeps running, outside the cluster and empty. Stop it:

   ```
   $ valkey-cli -h <source-node-host> -p <source-node-port> SHUTDOWN NOSAVE
   ```

Do this step only when you no longer need to roll back (see step 6). After it, the source nodes can't take their shards back.

8. Check the cluster: `CLUSTER INFO` shows `cluster_state:ok`, and the key counts across the Valkey primaries add up to the source total.

   ```
   $ valkey-cli -h <valkey-node-host> -p <valkey-node-port> CLUSTER INFO | grep cluster_state
   cluster_state:ok
   $ valkey-cli --cluster info <valkey-node-host>:<valkey-node-port>
   ...
   [OK] 212 keys in 3 primaries.
   ...
   ```

   `--cluster info` prints one line per primary with its key count, then the total.

9. Add Valkey replicas for each primary, as in step 3, to restore redundancy.

## Copy into a new Valkey cluster

Use this method if Valkey can't replicate from the source server, or if the source cluster doesn't accept Valkey nodes.

1. Create a Valkey cluster with enough memory for the dataset. See [Cluster tutorial](cluster-tutorial.md).
2. Stop writes on the source.
3. Run the [logical copy script](migration-standalone.md#logical-copy) with `--cluster`, once for each source primary, or once for a standalone source server.
   Pass the address of any node in the Valkey cluster:

   ```
   $ python3 valkey_copy.py <source-node-host> <source-node-port> <valkey-node-host> <valkey-node-port> --cluster
   copied 70 keys, skipped 0
   ```

   Each run copies the keys of one source primary.

4. [Verify the data](migration-verify.md#verify-the-migrated-data): add up the key counts of all primaries on each side.
5. Point clients at the Valkey cluster.
