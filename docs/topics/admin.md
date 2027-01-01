---
title: Administration
description: Advice for configuring and managing Valkey in production
---

## Valkey administration tips

### Linux

* Deploy Valkey using the Linux operating system.
  Valkey is also tested regularly on macOS and FreeBSD, and occasionally on OpenBSD, NetBSD, DragonFlyBSD and Solaris-derived systems.
  Most stress testing and most production deployments use Linux.
  For installation steps, see the [Installation guide](installation.md).

* Set `vm.overcommit_memory = 1`. Valkey turns off Transparent Huge Pages for its own process by default. See [Recommended Linux settings](installation.md#recommended-linux-settings).

### Memory

* Consider enabling some swap. Without swap, if Valkey uses too much memory, it can crash, or the Linux kernel OOM killer can stop it. Swap gives the system some extra room, but it doesn't prevent this: heavy swapping causes severe latency, and the process can still be killed. Treat latency spikes from swapping as a warning to act on. How much swap you need depends on your workload and operating system.

* Set an explicit `maxmemory` option limit in your instance so that Valkey doesn't run out of system memory. With the default `maxmemory-policy noeviction`, Valkey returns errors for writes when it reaches the limit; with an eviction policy such as `allkeys-lru`, which suits caches, it removes keys instead. Size it from the memory the host can give Valkey, after leaving room for memory fragmentation, the extra memory used while saving (see the next tip), replication buffers, the operating system and any other services on the host.

* In a write-heavy application, Valkey can use up to twice its normal memory while it saves an RDB file or rewrites the AOF. The extra memory depends on how many memory pages writes change during the save, so it often grows with the number of keys (or items in aggregate types) written during that time. Size your memory with this in mind.

* The `LATENCY DOCTOR` and `MEMORY DOCTOR` commands can help with troubleshooting.

### Process management

* When a process supervisor such as systemd or daemontools manages Valkey, use `daemonize no`. With systemd, also set `supervised systemd`, as the distribution packages do.

### Replication

* Size the replication backlog (`repl-backlog-size`, 10 MB by default) to hold the write traffic the primary receives during the longest replica disconnection you expect. When a replica reconnects within that window, it can do a partial resynchronization instead of a full one.

* Valkey uses diskless replication by default (`repl-diskless-sync yes`), so a full synchronization doesn't write an RDB file on the primary. If you turn diskless replication off, Valkey performs RDB saves for replication even if persistence is disabled.

* If you use replication, either enable persistence on the primary or make sure it doesn't restart automatically after a crash. Replicas keep an exact copy of the primary, so if the primary restarts with an empty dataset, the replicas are emptied too.

### Security

* By default, Valkey does not require any authentication. Protected mode and the shipped `valkey.conf`, which listens only on the loopback interface, limit access to the local machine, but some setups turn these off. Never expose an unsecured instance to the internet or other networks attackers can reach. See [Securing Valkey](installation.md#securing-valkey) and the [Security](security.md) page.

## Running Valkey on EC2

* Use HVM based instances, not PV based instances.
* Be careful with persistence on EBS volumes, which can have high latency.

## Upgrading or restarting a Valkey instance with minimal downtime

Valkey is designed to run for a long time without restarts. You can change many configuration options with the `CONFIG SET` command, and switch between AOF and RDB snapshot persistence, without restarting Valkey. Run `CONFIG GET *` to see the current settings.

You still need to restart to upgrade Valkey to a newer version, or to change a parameter that the `CONFIG` command doesn't support.

Follow these steps to keep downtime to a minimum. Writes pause briefly during the switch.

* Set up your new Valkey instance as a replica of your current Valkey instance, for example with `REPLICAOF <primary-host> <primary-port>`. You need a second server, or a server with enough RAM to run two Valkey instances at the same time.

* If you use a single server, give the new instance its own `port`, `dir`, `pidfile` and `logfile`. If two instances use the same `dir`, one can delete or overwrite the other's RDB and AOF files.

* Wait for the initial synchronization to complete: on the replica, `INFO replication` shows `master_link_status:up`. Use `valkey-cli` to check that the replica replies to your commands.

* On the current primary, run `FAILOVER`. If the primary has more than one replica, choose the new instance with `FAILOVER TO <ip> <port>`, using the IP address and port shown for it in the primary's `INFO replication` output. Valkey pauses writes, waits for the replica to catch up, and then swaps the roles, so acknowledged writes are not lost. Add `TIMEOUT <milliseconds>` so that, if the replica doesn't catch up in time, the primary cancels the failover and resumes writes; without it, the primary waits indefinitely. You can follow the progress in the `master_failover_state` field of `INFO replication`. See [`FAILOVER`](../commands/failover.md).

* `FAILOVER` replies `OK` before the roles swap, and the failover can still time out or be aborted. Before you continue, check `INFO replication` on the old primary: the failover is complete when it reports `role:slave` and `master_failover_state:no-failover`. The new instance reporting `role:master` isn't enough, because the old primary can abort after the new instance has promoted itself. If the old primary reports `role:master` and `master_failover_state:no-failover`, the failover was aborted. Don't move clients, and if the new instance also reports `role:master`, choose one primary first. See [Failover abort](../commands/failover.md#failover-abort).

* If the old primary had other replicas, point each of them at the new primary with `REPLICAOF <new-primary-host> <new-primary-port>`. Otherwise they keep following the old instance and stop receiving updates when you shut it down. `REPLICAOF` doesn't change the config file, so also update `replicaof` there, or run `CONFIG REWRITE`, or a restart reverts the change. Before you shut down the old instance, wait until each of them reports `master_link_status:up`.

* Configure all your clients to use the new primary. Until they do, the old instance, which is now a replica, rejects their writes with a `READONLY` error. Then shut down the old instance.

Don't make the replica writable (`replica-read-only no`) as an intermediate step. Writes could then reach both instances and make them inconsistent. See [Replication](replication.md).

With [Valkey Sentinel](sentinel.md) or [Valkey Cluster](cluster-tutorial.md), the simplest way to upgrade is to upgrade the replicas one at a time, then use a manual failover to promote an upgraded replica to primary, and finally upgrade the old primary, which is now a replica.
