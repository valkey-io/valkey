---
title: Upgrading Valkey
description: Step-by-step instructions for upgrading an existing Valkey instance with minimal downtime
---

Valkey is designed to run as a long-running process. Many configuration options can be modified without restarting the server using the `CONFIG SET` command. However, some changes, such as upgrading the Valkey process to a newer version or modifying unsupported configuration parameters, require a restart.

You can minimize downtime during an upgrade by starting a new Valkey instance, synchronizing it with the existing instance, and switching clients to the new instance.

## Upgrading a standalone Valkey instance

Follow these steps to upgrade a standalone Valkey instance with minimal downtime.

### 1. Prepare the new Valkey instance

Set up a new Valkey instance using the version you want to upgrade to.

You need either:
- A different server to run the new instance.
- A server with enough available RAM to run both the existing and new Valkey instances simultaneously.

If you are running both instances on the same server, give the new instance its own `port`, `dir`, `pidfile` and `logfile`. If two instances use the same `dir`, one can delete or overwrite the other's RDB and AOF files.

### 2. Configure the new instance as a replica

If the existing instance requires a password, first give the new instance the same `requirepass` and ACL users. Then set `primaryauth` (and `primaryuser`, if replication uses an ACL user) on both instances, so the new instance can replicate now and the old primary can replicate from it after the failover. See [Setting a replica to authenticate to a primary](replication.md#setting-a-replica-to-authenticate-to-a-primary).

Configure the new Valkey instance to replicate from the existing instance using the `REPLICAOF` command:

```bash
valkey-cli -h <new-instance-host> -p <new-instance-port>
```

Then execute:

```text
REPLICAOF <old-primary-host> <old-primary-port>
```

The new instance will connect to the existing primary and begin synchronizing its dataset.

### 3. Wait for initial synchronization

Wait for the initial replication synchronization to complete. Check the new instance's log file for replication progress.

You can also inspect the replication status:

```bash
valkey-cli -h <new-instance-host> -p <new-instance-port> INFO replication
```

Verify that `master_link_status` is `up` and `master_sync_in_progress` is `0`. These values indicate that the replication link is established and the initial synchronization has completed.

### 4. Verify the dataset

Use the `INFO` command on both instances to compare their key counts.

```bash
valkey-cli -h <old-primary-host> -p <old-primary-port> INFO keyspace
```

```bash
valkey-cli -h <new-instance-host> -p <new-instance-port> INFO keyspace
```

Compare the key counts to check for obvious differences between the instances. Since replication is asynchronous, matching key counts alone do not guarantee that the replica has received all recent writes. Before switching clients, ensure that the replica has caught up with the primary. You can compare replication offsets using the `INFO replication` command on both instances.

### 5. Fail over to the new instance

The preferred way to switch is the [`FAILOVER`](../commands/failover.md) command on the old primary:

```bash
valkey-cli -h <old-primary-host> -p <old-primary-port> FAILOVER TO <new-instance-host> <new-instance-port>
```

`FAILOVER` pauses writes, waits for the new instance to process the whole replication stream, promotes it, and demotes the old primary to a replica of the new one. Clients that still write to the old primary get an error instead of writing data that the new primary never receives. Use the IP address and port shown for the new instance in the old primary's `INFO replication` output. Add `TIMEOUT <milliseconds>` so that, if the new instance doesn't catch up in time, the old primary cancels the failover and resumes writes; without it, the old primary waits indefinitely.

`FAILOVER` replies `OK` before the roles swap, and the failover can still time out or be aborted. The failover is complete when `master_failover_state` in `INFO replication` on the old primary is back to `no-failover` and its `role` is `slave`. The new instance reporting `role:master` isn't enough, because the old primary can abort after the new instance has promoted itself. If the old primary reports `role:master` and `master_failover_state:no-failover`, the failover was aborted. Don't move clients, and if the new instance also reports `role:master`, choose one primary first. See [Failover abort](../commands/failover.md#failover-abort).

Configure application clients to connect to the new primary, then go to step 6.

To fail over by hand instead, do the following steps on the old primary and the new instance.

1. Pause writes to the old primary:

   ```bash
   valkey-cli -h <old-primary-host> -p <old-primary-port> CLIENT PAUSE <timeout-in-milliseconds> WRITE
   ```

   Clients are unblocked when the timeout expires. If it expires before step 3 below, pause again and repeat from step 2.

2. Wait for the new instance to catch up. Compare `master_repl_offset` in `INFO replication` on the old primary with `slave_repl_offset` on the new instance. They are equal once the new instance has processed every write. Don't use `slave_read_repl_offset`, which counts data the new instance has read but not yet processed.

3. Promote the new instance:

   ```bash
   valkey-cli -h <new-instance-host> -p <new-instance-port> REPLICAOF NO ONE
   ```

4. Demote the old primary to a replica of the new instance, before the pause expires:

   ```bash
   valkey-cli -h <old-primary-host> -p <old-primary-port> REPLICAOF <new-instance-host> <new-instance-port>
   ```

   Until this step, the old primary is still a writable primary. Writes it accepts after the new instance is promoted are lost.

5. Configure application clients to connect to the new primary.

### 6. Shut down the old primary

If the old primary had other replicas, point each of them at the new primary with `REPLICAOF <new-primary-host> <new-primary-port>`. Otherwise they keep following the old instance and stop receiving updates when you shut it down. `REPLICAOF` doesn't change the config file, so also update `replicaof` there, or run `CONFIG REWRITE`, or a restart reverts the change. Before you shut down the old primary, wait until each of them reports `master_link_status:up`.

After confirming that the new instance is serving client traffic correctly, shut down the old primary.

## Upgrading Valkey Sentinel or Cluster deployments

If you are using [Valkey Sentinel](sentinel.md) or [Valkey Cluster](cluster-tutorial.md#upgrade-nodes-in-a-valkey-cluster), the simplest way to upgrade to newer versions is to upgrade one replica after the other. Then you can perform a manual failover to promote one of the upgraded replicas to primary, and finally upgrade the old primary, which is now a replica.
