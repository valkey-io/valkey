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

See [Upgrading Valkey](upgrade.md).
