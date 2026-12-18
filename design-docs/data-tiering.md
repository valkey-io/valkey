# Valkey Data Tiering: Design

# Status

This design is a work in progress. Nothing is implemented in upstream Valkey yet. This section is removed by the pull request that completes the implementation.

Open questions:

| Question | Section |
| :---- | :---- |
|  |  |

# Summary

Valkey keeps every byte of data in memory. Data tiering lets the dataset grow past memory. Cold values move out to a storage engine, usually backed by a local SSD, and come back on access. Clients see no change. Existing applications run unmodified.

```mermaid
flowchart LR
    subgraph MEM["Memory (stays)"]
        K["key name<br/>type<br/>expiry<br/>LRU / LFU clock<br/>tiering state<br/><i>value pointer: empty</i>"]
    end
    subgraph SE["Storage engine (moves)"]
        R["record (db id, key)<br/>value, serialized"]
    end
    K -- "spill (cold)" --> R
    R -. "fetch (on access)" .-> K
```

The design rests on four ideas:

1. **Values move, keys stay.** Every key keeps its name, type, expiry, access clock and a 3 bit tiering state in memory. Only the value moves. So `SCAN`, `DBSIZE`, `TYPE`, `TTL`, active expiry and LRU/LFU work exactly as they do today, and a key that is in memory costs one bit test more than before.
2. **The main thread does not wait on storage.** A command that needs a value held by the storage engine blocks only its own client. The storage engine reads and deserializes the value on its own thread, and the command re-executes when the value is back.
3. **Spilling replaces eviction.** Over `maxmemory`, the server spills its coldest values instead of deleting keys, picked by the sampler eviction already uses.
4. **The storage engine is pluggable.** The tiering logic lives in Valkey core. The storage engine sits behind one small interface: open, close, flush, asynchronous put, get and delete, and a poll for completions. One storage engine ships with the server as the default. Any other engine can be compiled in or loaded as a module through the same call path.

Tiering is a compile-time option (`BUILD_EXT_STORAGE=yes`), off by default at runtime, and configured by a handful of `ext-storage-*` configs. A build without it behaves as upstream, verified by the three-binary benchmark in [Verification](#verification).

The rest of this document gives the motivation, the requirements, the building blocks, how tiering interacts with the rest of the server, and the alternatives we considered. An interactive version of the flows is at [dt-flows.html](https://dubey02.github.io/valkey-data-tiering/design-docs/data-tiering/dt-flows.html).

# Background and Motivation

## The gap

Valkey's dataset is capped by the memory on the node, and the node's cost scales with bytes stored, not bytes read. A workload whose keyspace is accessed unevenly pays memory prices for data it rarely touches. Its operator can accept the size cap, evict and refetch cold data from the application, or move it to a second store with its own consistency model and client code.

Local NVMe is a standard option on memory-optimized instances and costs roughly 35x less per gigabyte-month than RAM, at read latencies of 100 to 150 microseconds. Keeping infrequently accessed data there, behind the same API, removes the choice between paying RAM prices for cold data and giving up the single store.

## Who this is for

Operators whose dataset has outgrown the RAM they want to pay for, where a small share of keys gets most of the reads, and who want to keep Valkey and keep the application unchanged. Uniform access, full scans and values of a few bytes are explicit non-targets.

## Challenges

Valkey assumes every value is in memory when a command runs. Moving values out raises four problems:

- **Transparency.** Every command must behave the same whether the value is in memory or not, and the main thread cannot wait for IO. The value has to be fetched asynchronously, the one client blocked, and the command re-executed.
- **Bounded memory.** Memory must stay near `maxmemory` while values move out slower than clients write them in. The server decides what to move and when, replaces eviction without fighting it, and has a defined response when the storage engine is slow or full.
- **One consistent dataset.** A value is in memory, in the storage engine, or in motion between them. Writes, deletes, expiry, snapshots, replication and failover must each see exactly one copy and agree on it.
- **Performance and fit.** A build without tiering must match upstream. A command on a value in memory must run at upstream speed. A miss must cost about one device read. The storage engine must serve a cache's mix of random reads and a steady write stream without write amplification consuming the device's bandwidth.

# Requirements

## Compatibility

- **Full API compatibility.** A command's reply does not depend on where the key's value is, in memory or in the storage engine. No new commands are needed to use tiering.
- **All data types.** Every core type, and every module type with thread-safe RDB callbacks, tiers as a whole value, including keys with a TTL. Hashes with field TTLs and the Search module are deferred.
- **Engine features keep working.** Expiry, replication, failover, RDB and AOF behave as upstream for tiered values.
- **Standard persistence.** RDB, AOF and full sync produce files a server without tiering can load.
- **Safe adoption and rollback.** Turning tiering on or off is a config change and a restart, with no data loss and no migration.

## Performance

- **Zero cost when off.** A build without tiering performs the same as upstream. A build with it, disabled at runtime, performs the same as upstream.
- **Memory hits at upstream speed.** A command on a value in memory performs the same as without tiering.
- **Miss cost is one device read.** A command on a value in the storage engine adds one device read plus one deserialize. Reads are submitted concurrently, so a burst of misses does not queue one behind another. None of it runs on the main thread.

## Operational safety

- **Defined behaviour under pressure.** Memory full, storage full, storage slow and queue buildup each have a bounded response. No unbounded queue, no silent drop.
- **Configuration-driven.** Enabled, disabled and tuned through configs. No code change, no module to install for the default engine.
- **Guardrails.** Values that would cost too much IO or latency can be kept in memory.

## Observability

- **Runtime metrics.** Hit rates, spill and fetch rates, items and bytes in the storage engine, in-flight counts and throttle state through INFO.
- **Suitability before enabling.** Tooling to estimate, from a workload's access pattern, whether tiering will help it.

## Architecture

- **Pluggable storage.** One interface. A default engine ships with the server. Other engines load as modules through the same call path.
- **Asynchronous storage.** Spill, fetch and delete run off the main thread with completion-based flow.
- **Hooks only in core.** Tiering logic lives behind a small number of core hooks, compiled out when tiering is not built.

# Design Tenets

The requirements say what must be true. These four rules decide between designs that both meet them.

1. **Transparent by default.** Existing applications run unmodified and need no new commands. Where tiering changes behaviour, the change is documented, never silent.
2. **The main thread does not wait on storage.** IO and serialization run on the storage engine's thread.
3. **Mechanism in core, policy replaceable.** The state machine, asynchronous movement and memory accounting are core mechanism. What to move, when, and whether to bring it back are policy, and a policy can change without touching the mechanism.
4. **Scope to win, design to evolve.** The first release targets the workloads where tiering clearly pays, and nothing in it forecloses key spilling, partial-object tiering or more storage engines.

# Design Decisions

Four decisions shape everything else.

## 1. Where the tiering logic lives

Two approaches were explored:

1. **Everything as a module.** Tiering ships as a loadable module. The module API grows the hooks it needs.
2. **Tiering logic in core, storage engine pluggable.** The state machine, command interception, spill controller, eviction integration and throttling are core code. The storage engine sits behind one interface, with a built-in default and a module path for custom engines.

**The project is proceeding with tiering logic in core.** The reasons:

- **Tiering is a first-class feature.** It is built and tested with every change to the server. A change that breaks it fails a named test on the PR, instead of surfacing downstream and being patched after the fact.
- **The hooks it needs are core paths.** Blocking a client mid-command, re-executing it, hooking eviction, carrying state in the object header and reading values inside the snapshot stream are not reachable from the module API. Exposing them would turn core internals into a public, versioned interface for one consumer, a bigger and more permanent change than the tiering code itself.
- **The part that varies is pluggable.** Storage engines differ by target workload, so they sit behind one interface. A custom engine loads as a module and is called through the same path as the built-in one.
- **Lowest barrier to adoption.** Tiering turns on with a config. Nothing to download, load, version or operate.
- **No cost to anyone else.** Off by default behind an immutable config, a bit test when on, and no storage library in a build without it.

## 2. What moves: values only, or keys too

Two architectures were built and benchmarked on identical hardware with matched throttle settings:

1. **Key spilling.** Cold keys leave memory with their values. A bloom filter resolves whether a missing key exists in the storage engine. SCAN, DBSIZE, RANDOMKEY and active expiry are redesigned to see keys that are not in memory.
2. **Values only.** Every key, its type, expiry and metadata stay in memory. Only the value moves.

**The project is proceeding with values only, with key spilling as a follow-up mode.** The reasons:

- **The gain-to-complexity ratio decides it.** On the value-dominated workloads the first release targets, key spilling adds 6 to 23% throughput. The complexity it brings touches most of the server. A missing key no longer means a non-existent key, so every lookup needs a bloom filter and a storage round trip on a miss, and roughly 200 call sites that rely on a hashtable miss have to be audited. SCAN, KEYS, DBSIZE and RANDOMKEY have to merge keys from two places. Active expiry has to find and expire keys it cannot see. LRU and LFU need access clocks for keys that are not in memory. Snapshots and full sync have to enumerate keys from the storage engine. Memory accounting has to cover an index for keys it no longer holds.
- **Every keyspace semantic stays intact.** Every key stays in the hashtable, so nothing visible to a client changes.
- **Nothing is thrown away.** The storage engine already stores both key and value. Values only just keeps a copy of the key in memory. Everything else, from the state machine to persistence, carries over to key spilling unchanged. This is sequencing, not rejection.
- **Key spilling comes later.** It is better when keys are large relative to values, since it frees the key's memory too. It can be added as a mode on this same foundation.

The cost is the memory that cannot be reclaimed: the key share of the data, roughly 20% for small keys. See [Appendix A](#appendix-a-key-spilling-evidence).

## 3. What happens to a value after it is read back

Four policies were considered:

1. **Always promote.** The value moves back to memory and the stored copy is dropped.
2. **Never promote.** The value is served from the storage engine and stays there.
3. **Conditional promotion.** Promote after repeated access, by size, or by operator rule.
4. **Manual control.** Commands to tier and untier a key by hand.

**The project is proceeding with always promote as the default, never promote as the planned alternative, and the rest as follow-ups.** The reasons:

- **Always promote fits the target workload.** An accessed value is treated as hot, and repeated access is served from memory after the first touch. That is the skewed, read-heavy pattern the first release targets.
- **Never promote covers what the default handles poorly.** Scans and one-shot reads churn memory and the spill pipeline under always promote. Operators with those patterns keep memory contents predictable instead.
- **Demand decides the rest.** Conditional promotion and manual tier and untier commands are future work. They wait for usage data on what operators need.

## 4. Which storage engine ships as the default

Two engines were integrated behind the storage interface and compared, first inside the server and then as raw libraries:

1. **RocksDB.** A log-structured merge tree with ordered keys, synchronous reads and background compaction.
2. **FlashCache.** A log-structured cache store with an in-memory hash index, an append-only log and asynchronous reads from one thread.

**The project is proceeding with FlashCache as the default.** The reasons:

- **Measured in two settings.** Inside the server, FlashCache sustained about twice the throughput at a third of the tail latency. As raw libraries on the 80:20 read:write mix tiering targets, it served about twice the operations at a quarter of the read tail latency.
- **The gap is architectural, not tuning.** FlashCache submits reads asynchronously, so one thread saturates the device. Synchronous reads need a thread per outstanding IO, so the thread pool becomes the ceiling before the device does.
- **An LSM pays for what a cache never uses.** Compaction cost 18 to 28x write amplification against 1.4 to 1.7x for the log-structured design, with multi-second write stalls at p100. Ordered iteration, the thing that cost buys, is something tiering never asks of storage.
- **No lock-in.** Nothing engine-specific sits above the storage interface. RocksDB stays buildable behind it, the benchmark configs are published, and switching engines is configuration.

See [Appendix B](#appendix-b-storage-engine-comparison).

# Architecture Overview

```mermaid
flowchart TB
    subgraph MAIN["Main thread (Valkey core)"]
        CALL["processCommand()<br/>fetch check: block the client if a key is in the storage engine"]
        EVICT["performEvictions()<br/>over maxmemory: spill instead of evict"]
        SLEEP["beforeSleep()<br/>poll completions, free spilled values,<br/>attach fetched values, unblock clients"]
        EXT["ext_storage.c<br/>state machine, candidate selection,<br/>spill accounting, throttle, INFO"]
        CALL --> EXT
        EVICT --> EXT
        SLEEP --> EXT
    end
    IFACE["storage.h<br/>storageEngine vtable: open, close, put_async,<br/>get_async, del_async, poll_completions, info"]
    EXT -- "robj*, (db id, key)" --> IFACE
    IFACE -. "completions" .-> EXT
    subgraph ENG["Storage engine (own thread)"]
        FC["FlashCache (built in)<br/>log structured, async IO, GC"]
        MOCK["mock (built in, tests)"]
        MOD["module engine<br/>ValkeyModule_RegisterStorageEngine"]
    end
    IFACE --> FC
    IFACE --> MOCK
    IFACE --> MOD
    SERDES["Serialize / deserialize<br/>DUMP format, runs on the storage engine thread"]
    FC -.- SERDES
    NVME[("local NVMe / SSD")]
    FC --> NVME
```

Three layers, one contract between them:

| Layer | Does |
| :---- | :---- |
| Tiering logic | The state machine, candidate selection, spill accounting, the fetch check, the throttle and INFO. Runs on the valkey server's main thread. |
| Storage engine interface | One struct of function pointers, a completion struct, status codes, and a config struct that carries the serialization callbacks. |
| Storage engines | FlashCache, the mock, or a module. Own their threads and their media. Serialize on their own thread. Post completions. |

The valkey server reaches the tiering logic through five hooks: `processCommand()` just before a command runs (the fetch check), `performEvictions()` where eviction would run (spill instead), `beforeSleep()` once per event loop iteration (handle completions, spill if over `maxmemory`), `serverCron()` every 100 ms (adjust the throttle), and startup and shutdown. Every hook compiles to nothing when tiering is not built, and the storage engine is reached only through the interface. The tiering logic never calls a storage engine by name.

# Building Blocks

## 1. Tiering state in the object header

Each key carries a 3-bit `storage_state` in its object header. The bits come from `refcount`, which drops from 29 to 26 bits, about 67 million references. The object does not grow. A record in the storage engine is addressed by database id and key. `SWAPDB` swaps a logical to physical database id map, so records never move.

```mermaid
stateDiagram-v2
    direction LR
    ONLY_MEMORY: ONLY_MEMORY<br/>value in memory
    COPYING_TO_FLASH: COPYING_TO_FLASH<br/>put in flight, value still in memory
    ONLY_FLASH: ONLY_FLASH<br/>value in the storage engine, key and metadata in memory
    COPYING_TO_MEMORY: COPYING_TO_MEMORY<br/>get in flight

    ONLY_MEMORY --> COPYING_TO_FLASH: spill candidate picked, put_async accepted
    COPYING_TO_FLASH --> ONLY_FLASH: put completion, free the memory value
    ONLY_FLASH --> COPYING_TO_MEMORY: command touches the key, get_async, block the client
    COPYING_TO_MEMORY --> ONLY_MEMORY: get completion, attach the value, unblock the client, record consumed
```

| State | Value is | Meaning |
| :---- | :---- | :---- |
| `ONLY_MEMORY` | in memory | The default. Every key starts here. |
| `COPYING_TO_FLASH` | in memory | A put is in flight. The value is still readable and still counted in memory. |
| `ONLY_FLASH` | in the storage engine | The in-memory value is freed. Key, type, expiry and header stay. |
| `COPYING_TO_MEMORY` | in the storage engine | A get or a delete is in flight. A get brings the value back. A delete brings nothing back, and the key is removed when it completes. |

Three rules make the races well-defined:

- **The fetch check blocks on any in-flight state.** The fetch check is the step in `processCommand()` that reads the tiering state of every key a command names. It starts a fetch for a key in the storage engine and blocks the client on any key whose value is in motion, until the completion. No command reads, writes or deletes a value mid-flight.
- **An in-flight entry is pinned.** The valkey server holds a reference on the entry from submit until the completion is polled. While pinned, defrag does not move it, and spill selection, eviction and expiry skip it. A path that reaches the entry without the fetch check cannot free it either: the entry stays allocated until the completion runs, even if the key has left the keyspace.
- **An accepted request completes.** A put the storage engine accepted succeeds, so the completion always frees the in-memory value. A get the storage engine accepted returns the value, unless the storage engine dropped the record first, see [Eviction and expiry](#7-eviction-and-expiry). A delete it accepted removes the record. A storage engine that reports an IO error on any of them has broken its contract, and the valkey server crashes rather than serve a dataset it can no longer trust. The alternative, marking the key lost and continuing, means a key that reports not found while its value sits on disk, with nothing to tell the client or the operator which keys are affected.

What each event does to an in-flight key:

| Event | Key is `COPYING_TO_FLASH` | Key is `COPYING_TO_MEMORY` |
| :---- | :---- | :---- |
| Read or write command on the key | The client blocks until the put completes, then the value is fetched back and the command runs. | The client blocks on the request already in flight. No second get. After a delete, the command sees no key. |
| Metadata command, such as `EXPIRE` or `PERSIST` | Blocks until the put completes, then runs on the key. | Blocks until the fetch completes, then runs. |
| `DEL`, `UNLINK` | Blocks until the put completes. Then it removes the key and submits a delete for the record. | Blocks until the fetch completes, then deletes the key. The fetch consumed the record. |
| Expiry, active or lazy | Skipped. Expiry only acts on `ONLY_MEMORY` and `ONLY_FLASH` keys. The key expires on the next pass after the completion. | Skipped, same rule. |
| Eviction pool pop | Skipped. The pool filter accepts only `ONLY_MEMORY` and `ONLY_FLASH` keys, so the pop takes the next entry. | Skipped, same rule. |
| Second spill of the same key | Cannot happen. The spill candidate filter requires `ONLY_MEMORY`. | Cannot happen. |
| Crash | The record is lost with the process. Nothing was durable, see [Properties](#properties-and-guarantees). | Same. |

### Deleting a key

`DEL` and `UNLINK` need no value. On a key whose value is in the storage engine they run without a fetch. The key leaves the keyspace, the client gets its reply and the command is replicated. The record in the storage engine is deleted afterwards. On a key in flight they wait for the request to complete first, like any command.

- **The entry is set aside.** The valkey server keeps the removed entry until the delete completes, then frees it.
- **The name is held.** Until the delete completes, a new key of that name is not spilled. Spill selection skips it.
- **A full queue defers the delete.** The delete waits and is submitted before any new spill.
- **A command that is refused or never runs changes nothing.** The record is only deleted after the key is gone.
- **Flush and save settle them first.** `FLUSHDB`, `FLUSHALL` and a save wait for every outstanding delete, so memory and the storage engine agree before they start, see [Snapshotting](#9-snapshotting).

## 2. Spilling

Spilling moves a cold value from memory to the storage engine. It runs where eviction used to run, is triggered by the same condition, and picks its victims with the same sampler.

```mermaid
flowchart TB
    subgraph MAIN["Main thread"]
        S1["write arrives, used memory over maxmemory"]
        S2["performEvictions() calls extStorageSpillOverMaxmemory()"]
        S3["sample the eviction pool by the spill policy<br/>keep only spillable keys (ONLY_MEMORY, own allocation)"]
        S4["put_async(key, robj*) for the coldest keys<br/>state COPYING_TO_FLASH<br/>stop when in-flight spills cover the shortfall"]
        S5["write proceeds<br/>(OOM only past the upper band,<br/>or nothing spillable and nothing in flight)"]
        S6["beforeSleep(): poll_completions()<br/>free the memory value, state ONLY_FLASH<br/>unblock clients that waited on the key"]
        S1 --> S2 --> S3 --> S4 --> S5 --> S6
    end
    subgraph IO["Storage engine thread"]
        I1["serialize robj* (DUMP format)<br/>report its memory size for accounting"]
        I2["append the record to the log"]
        I3["post completion"]
        I1 --> I2 --> I3
    end
    S4 -.-> I1
    I3 -.-> S6
```

**Trigger.** When used memory passes `maxmemory`, `performEvictions()` calls `extStorageSpillOverMaxmemory(mem_tofree)` instead of evicting. Replicas spill from `beforeSleep()`, whatever `replica-ignore-maxmemory` says.

**Candidate selection.** Spill reuses the eviction pool and sampler in `evict.c`. The only addition is a filter that admits spillable keys. A key is spillable when its state is `ONLY_MEMORY`, its value has its own allocation (not an embedded string, not `INT`), and its refcount is 1, so nothing else holds it.

**Spill policy.** `ext-storage-spill-policy` decides how candidates are ranked. It takes two values: `allkeys-lru`, least recently used first, and `allkeys-lfu`, least frequently used first. Spill always samples every key, never only keys with a TTL, because spilling deletes nothing. It runs under every `maxmemory-policy`, including `noeviction`.

Each key has one access field, holding either an LRU clock or an LFU counter, never both. So when `maxmemory-policy` also ranks by LRU or LFU, the two settings must agree:

| `maxmemory-policy` | Spill ranks by | `ext-storage-spill-policy` |
| :---- | :---- | :---- |
| `allkeys-lru`, `volatile-lru` | LRU | must be `allkeys-lru` |
| `allkeys-lfu`, `volatile-lfu` | LFU | must be `allkeys-lfu` |
| `noeviction`, `volatile-ttl`, `allkeys-random`, `volatile-random` | the spill policy | either value. The access field follows the spill policy. |

A mismatch is refused. At startup the server exits with an error. A `CONFIG SET` of either setting alone that would create a mismatch fails and changes nothing. To switch from LRU to LFU, set both in one `CONFIG SET`. Existing keys keep their old access value and are re-scored as they are touched, the same as when `maxmemory-policy` is switched today.

Where eviction still runs in memory, it follows `maxmemory-policy`: by idle time or frequency under the LRU and LFU policies, nearest expiry under `volatile-ttl`, at random under the random policies. Spill and eviction share one pool, and the pool is emptied whenever the next caller ranks on a different scale, so a TTL score is never compared with an idle time.

**What is spilled.** Every data type spills as a whole value, including keys with a TTL and module types. The TTL stays on the key in memory, so the storage engine needs nothing to expire it. A module type spills only if its module declares thread-safe RDB save and load callbacks. Upstream's `VALKEYMODULE_OPTIONS_HANDLE_FORKLESS` already declares this for save. Tiering adds a separate option for load. Without it, the value stays in memory. A few values stay in memory. A value with no allocation of its own, an embedded string or an `INT`, frees nothing by spilling. A value with per-field expiration, such as a hash with field TTLs, changes in place when a field expires, from a background cycle that cannot wait for a fetch. Spilling those values, and supporting the Search module, are deferred to future work.

**Submission.** The server passes the `robj*` to `put_async`. No copy, no serialization on the main thread. The engine borrows the object until its completion is polled. The state moves to `COPYING_TO_FLASH`.

**Accounting.** Spill IO takes time, and during that time the memory is still in use. The server keeps a running estimate of what the spills in flight will free: each spill is sized on the storage engine's thread at serialize time, and spills not yet sized count as the mean of recent ones. `extStorageSpillOverMaxmemory` submits only until that estimate covers the shortfall. Without this the server would spill far past `maxmemory` on every write burst.

**Completion.** `beforeSleep()` polls the storage engine. For each finished put the memory value is freed, the state becomes `ONLY_FLASH`, and any client blocked on the key is unblocked. The free follows `lazyfree-lazy-eviction`, as eviction does, so a large value is freed on a background thread.

The write that triggered the spill proceeds. What happens as memory climbs is [Memory pressure](#6-memory-pressure-throttling-and-oom).

**Size gate.** A value above a configurable size, 128 MB by default, is never spilled. Moving a value that large ties up the storage engine and holds its client for the whole read. A storage engine may also refuse a value with `ERR_REJECTED`, which leaves the key in memory.

## 3. Fetching and client blocking

A command on an `ONLY_FLASH` value must see the real value, so the server fetches it before the command runs.

```mermaid
flowchart TB
    subgraph MAIN["Main thread"]
        A1["client sends GET k"]
        A2["processCommand(): fetch check reads the state of k"]
        A3["ONLY_FLASH: submit get_async(k)<br/>mark COPYING_TO_MEMORY<br/>block this client on k"]
        A4["other clients keep running"]
        A5["beforeSleep(): poll_completions()<br/>attach the value, state ONLY_MEMORY<br/>unblock clients waiting on k"]
        A6["GET k re-executes from memory<br/>reply sent"]
        A1 --> A2 --> A3 --> A4 --> A5 --> A6
    end
    subgraph IO["Storage engine thread"]
        B1["read the record from the device"]
        B2["deserialize bytes to a value object"]
        B3["post completion"]
        B1 --> B2 --> B3
    end
    A3 -.-> B1
    B3 -.-> A5
```

The fetch check runs in `processCommand()` just before the command executes. It reads each key the command names. For every `ONLY_FLASH` key it submits `get_async` and marks the key `COPYING_TO_MEMORY`. Commands flagged as needing no value, deletes and metadata-only commands, pass without a fetch, see [Command Semantics](#command-semantics). If any key is in any non-memory state, it blocks the client on those keys, through the same path a command blocked on a key in use takes today, and returns without running the command. Other clients keep going.

On the storage engine's thread the record is read, deserialized into a value object, and posted as a completion. In `beforeSleep()` the value is attached to the entry by a pointer swap, the state returns to `ONLY_MEMORY`, the key's access clock is touched so it is not the next spill candidate, and the waiting clients are unblocked. The command re-executes from memory.

Following details matter:

- **A get consumes the record in the storage engine.** After a fetch the value lives only in memory. This is the always-promote policy. It keeps the two tiers from ever holding two copies of one value.
- **One fetch per key.** A second client arriving while the key is `COPYING_TO_MEMORY` blocks on the same key and submits nothing. Both wake on the one completion.
- **A fetch has no timeout.** A client blocked on a fetch waits until the fetch completes, or until the client library times out and closes the connection. The idle `timeout` config skips blocked clients, as today.
- **A busy storage engine defers the fetch, it does not stall the server.** A storage engine that cannot take a request right now refuses it with `WOULDBLOCK`. The fetch then goes on a deferred list and the client stays blocked. Each event loop iteration retries the list after handling completions and before submitting new spills, so reads get first claim on the room completions free up.

**A fetch grows memory.** A fetched value lands in memory while the server is at `maxmemory`, so the next spill round moves another cold value out. That is the normal churn of a cache: a read pulls a value in, a later spill pushes a colder one out. The throttle covers reads the same way as writes. Any command on a key whose value is not in memory counts against the throttle band, so once memory passes 105% of `maxmemory`, reads that fetch slow down alongside writes until spilling catches up. A read is never refused. Above 120% it waits while a spill can still free memory. Refusing a write leaves the client's data intact, refusing a read would return no value for a key that exists.

**Promotion.** A fetched value is promoted to memory and the record in the storage engine is consumed. That is always promote, the V1 policy, [the promotion decision](#3-what-happens-to-a-value-after-it-is-read-back). Never promote needs a non-consuming get in the interface and is planned.

**Commands that run outside the fetch check.** The fetch check runs once, in `processCommand()`, before a command runs. A client woken from `BLPOP` or `XREAD BLOCK` re-enters `processCommand()`, so it is checked again and needs nothing special. Some paths run commands later, or reach keys they did not name up front:

- **Transactions.** The fetch check runs at `EXEC`, over every queued command. It follows queued `SELECT` and `SWAPDB`, so each key is looked up in the database where it will run. Values not in memory are fetched in parallel. `EXEC` blocks until all of them are in memory, and they are held until `EXEC` completes. When `EXEC` is unblocked it runs the fetch check again, so a `SWAPDB` by another client during the wait is picked up. A script queued in the transaction can reach keys nobody named, or swap databases under the commands after it. Any key a queued command reaches that is not in memory gets the synchronous read.
- **Scripts.** A script can reach keys it never declared, and a `SELECT` inside the script can move a declared key to another database, so its key set cannot be known before it runs. Declared keys are fetched up front as a prefetch and held. Any key the script then reaches that is not in memory gets the synchronous read. The same applies to keys a command names only while it runs, such as the `BY` and `GET` patterns of `SORT`.
- **Module key access.** `VM_OpenKey`, and `VM_Call` with blocking off, get the synchronous read.
- **Load replay.** AOF replay and the inline commands of a forkless full sync (`RDB_OPCODE_UPDATE`) call the command directly, not through `processCommand()`. A replayed command can name a key spilled earlier in the same load. It gets the synchronous read. No client is served while loading.
- **Replicated commands on a replica.** The replication client cannot block. See [Replication](#10-replication).

**The synchronous read.** The main thread submits a get and polls the storage engine in a loop until its completion arrives, about 100 to 150 µs on local NVMe. If the storage engine refuses the get as busy, the main thread polls completions and submits it again. If a get is already in flight, it waits for that one. If a put is in flight, it waits for the put, then gets. This is an exception to tenet 2, and a path on which a stalled storage engine stalls the main thread. A module thread that holds the module lock does this read itself.

**Keeping a value in memory.** A key that was just fetched can be picked for spilling again before the command that needed it runs. A hold keeps it in memory for that window. The hold is a count per key in a small table in the tiering code, keyed by physical database id and key name. The object header and the core dict are not touched. Spill selection skips any key in the table. Whoever needs a set of keys at once takes one hold over all of them and releases it at one point it already has. A transaction holds every key its queued commands fetched, until `EXEC` completes. A blocked multi-key command holds every key it names, until the command runs. A script holds its declared keys, until it returns. `BRPOPLPUSH` and `BLMOVE` hold their destination key, until the client is served or stops waiting. Freeing the client releases its hold, so a disconnect never leaks one. A key held twice stays until both releases. Deleting a held key is allowed, since the hold only stops spill. The destination of `BLMOVE` is pushed to in the same step that serves the client, with no second pass through the fetch check, so it must already be in memory. A destination that does not exist yet is held on creation.

## 4. The storage engine interface

A storage engine is a C struct of function pointers, defined in `src/storage/storage.h`. The valkey server calls those functions directly, whether the storage engine is compiled in or loaded as a module. The struct carries the interface version it was built for, and the valkey server refuses a storage engine built for another version.

**What the storage engine does.**

| Call | What it does | Rule |
| :---- | :---- | :---- |
| `open(config)` | Starts the storage engine with the path, capacity, database count, eviction mode, serializer and the storage engine's own configs. Starts any threads the storage engine needs. | Called once, before the first request. |
| `close()` | Stops the storage engine and releases its resources. | Refuses with `WOULDBLOCK` while any request is unpolled, since an unpolled get may hold the only copy of a value. The valkey server polls and retries. |
| `put_async(db_id, key, object, request_ctx)` | Stores a value. The storage engine serializes the object on its own thread and writes the bytes under (database id, key). | The object stays valid until the completion is polled. Accepting the request means the write will succeed. |
| `get_async(db_id, key, request_ctx)` | Reads a value. The storage engine reads the bytes, deserializes them on its own thread, and returns a value object in the completion. | Consumes the record. A second get of the same key reports `NOT_FOUND` until it is put again. |
| `del_async(db_id, key, request_ctx)` | Removes a record. | Completes with `OK` whether or not a record existed. An accepted delete always succeeds. |
| `poll_completions(out, max)` | Hands back finished requests, up to `max`, in the order they finished. | Never blocks. Requests may finish out of submission order. |
| `info(sink)` | Reports the storage engine's own counters through the sink for the `Storage_engine` INFO section. | Runs on the main thread, so a storage engine with its own threads reports a snapshot it refreshes itself. |
| `flush(db_id)` | Drops every record of one database, or of all of them. Backs `FLUSHDB`, `FLUSHALL` and the flush before a replica loads. | Synchronous. Called with no request in flight, after the valkey server has drained them. |

The table shows the main calls. The full interface has more, such as a call that changes a storage engine config at runtime.

A call returns `OK`, `NOT_FOUND`, `WOULDBLOCK` for busy and retry later, or one of `ERR_IO`, `ERR_FULL` and `ERR_REJECTED`. A request the storage engine accepted always completes.

**What the valkey server promises.**

- **Database ids are physical.** The `db_id` on every call is a physical id the storage engine can use as a plain namespace. The valkey server keeps the map from the logical database a client selects to that physical id, and `SWAPDB` swaps two entries in the map. No record moves and the storage engine never sees the swap.
- **One caller at a time.** Every call into the storage engine comes from the valkey server's main thread, or from a module thread while it holds the module lock, which keeps the main thread out. The storage engine can run as many threads as it likes behind that. It never has to guard against a second caller.
- **The object stays put.** The object a put or get names is not freed, moved or changed until the storage engine reports the completion and the valkey server polls it.
- **The request context is the valkey server's.** The valkey server passes `request_ctx` with every asynchronous call and gets the same pointer back in the completion, so matching a completion to its request costs nothing.
- **Serialization is the valkey server's job, done on the storage engine's thread.** The config carries three callbacks: `serialize`, `deserialize` and `free_serialized`. The storage engine calls them on its own thread, never the main thread. They use the DUMP wire format, so every type and encoding is covered, and the bytes on disk are the same bytes a snapshot would write.
- **The config has everything else the storage engine needs.** A directory on local disk where it may keep its files, a byte capacity, how many databases exist, the eviction mode of [Eviction and expiry](#7-eviction-and-expiry), a logger, a monotonic clock, a hook that runs when a thread starts, and the storage engine's own configs. For a built-in storage engine those are core configs under its prefix. A module storage engine reads its own.

**What the storage engine promises.**

- It stores bytes and returns bytes. It never sees the object layout.
- A put reports the value's in-memory size in its completion, measured at serialize time, so spill accounting costs the main thread nothing.
- It reports the memory it uses, its index included. The valkey server adds that to used memory, so `maxmemory` covers it, and spill, throttle and OOM all see it.
- Requests on one key are applied in submission order, so a delete followed by a put of the same key leaves the put. Completions may still arrive in any order.
- It owns its threads, its capacity and its reclaim. When it is out of room it says `ERR_FULL`, and when it cannot take a request it says `WOULDBLOCK`. Under eviction mode `ALL` it frees room by dropping records of its choosing. Each drop is reported as a completion. A drop is reported after the completion of the put that wrote the record, and before the completion of any later request on that key. Under `OFF` it drops nothing.

## 5. FlashCache, the default storage engine

FlashCache is a log-structured key-value store built for caching on local SSD. It keeps a small index in memory and the records in one append-only, circular file on disk. It is maintained under `valkey-io` as its own repository, under the same license as Valkey, and vendored into `deps/flashcache`. It is built only with `BUILD_EXT_STORAGE=yes`. It is chosen over a general-purpose store for the reasons in [the storage engine decision](#4-which-storage-engine-ships-as-the-default).

Four properties make it fit tiering:

- **One thread, asynchronous IO.** A single IO thread drives the device through the kernel's native asynchronous IO, with thousands of reads in flight. Throughput is bounded by the device, not by a thread pool.
- **Sequential writes.** Records are staged in memory and appended to the log in 1 MiB writes. Every write the device sees is sequential.
- **Low write amplification.** Garbage collection rewrites only live records. Measured amplification is 1.4 to 1.7x at every read/write mix, against 18 to 28x for an LSM.
- **No ordering.** A hash index, not a sorted one. Tiering never asks the storage engine to iterate in key order, so nothing is paid for it.

```mermaid
flowchart LR
    MAIN["valkey server<br/>main thread"]
    subgraph FC["FlashCache"]
        RQ["request queue"]
        IO["IO thread<br/>serialize, index,<br/>submit IO, garbage collect"]
        CQ["completion queue"]
        IDX["hash index (memory)<br/>16 B per record:<br/>log offset, page count, hash bits"]
        STG["staging buffer (memory)<br/>new records, flushed<br/>to the log at 1 MiB"]
        LOG[("log file (local SSD)<br/>circular: append at head,<br/>garbage collect from tail")]
        RQ --> IO
        IO -.- IDX
        IO -- "put" --> STG
        STG -- "sequential write" --> LOG
        LOG -- "async read, up to 4096 in flight" --> IO
        IO --> CQ
    end
    MAIN -- "put / get / del" --> RQ
    CQ -- "poll_completions" --> MAIN
```

**Request flow.** The valkey server's main thread enqueues a request and returns. The IO thread dequeues it, does the work, and posts the result on a completion queue the main thread polls. FlashCache is not thread-safe. Every call goes through that one thread.

| Operation | What the IO thread does |
| :---- | :---- |
| put | Serializes the value, appends the record to the staging buffer, adds an index entry. |
| get | Looks the key up in the index, issues one asynchronous read for the record, verifies the checksums, deserializes, posts the value. A miss costs the index lookup only. |
| delete | Drops the index entry. The record on disk is now garbage. |
| idle | Runs garbage collection, so GC keeps moving between requests. |

**The log.** Records are appended at the head. Deleted keys, overwritten keys and records a get consumed leave dead space. GC reads a block from the tail, rewrites its live records at the head, and frees the block. The log is circular, so freed space is reused. The GC rate rises with the share of dead space and is capped per pass.

```mermaid
flowchart LR
    T(["tail<br/>(oldest)"])
    A["dead"]
    B["live"]
    C["dead"]
    D["live"]
    E["live"]
    F["live"]
    G["new"]
    H(["head<br/>(newest)"])
    FREE["free space"]
    T --- A --- B --- C --- D --- E --- F --- G --- H
    H -.- FREE
    B -. "GC rewrites live records from tail to head" .-> G
    D -.-> G
```

**Reads.** The log is opened with direct IO, so every get is a device read and the kernel keeps no second copy in its page cache. A record up to about 1 MB is one read. A larger value takes several. The index keeps a short hash per key, so two keys that collide are told apart only by reading the record. INFO counts those wasted reads.

**What it costs.** The saving from spilling is net of what FlashCache uses.

| Cost | Where | Size |
| :---- | :---- | :---- |
| Index | memory | 16 B per record, plus a bucket array that doubles as it grows. It counts against `maxmemory`. |
| Staging buffer | memory | Up to 1 MiB. |
| Record header | disk | Lengths, database id, CRC32 of header, key and value. The key is stored with the value. |
| Write amplification | device | 1.4 to 1.7x. |

FlashCache allocates with `malloc`, not the valkey server's allocator, so its memory is outside `used_memory` and `maxmemory`. An operator adds it when sizing a node. INFO reports it.

**What an operator needs to know.**

|  |  |
| :---- | :---- |
| **Capacity** | `ext-storage-capacity` is a multiple of 4 KB. Size it at about 1.3 times the expected cold bytes after serialization, so GC has room. At exactly the cold size, GC runs continuously. When the log is full, puts are refused until GC frees room and the valkey server retries. How records leave a full store is [Eviction and expiry](#7-eviction-and-expiry). |
| **Durability** | None. Records are checksummed and verified on read, but the index is rebuilt empty on restart, so nothing from a previous run is ever read. The dataset comes from the RDB or AOF. The log file is preallocated to capacity at open and reused. |
| **Data at rest** | Values are written in the clear. Encrypt the volume if encryption at rest is needed. |
| **Platform** | Linux only, because of `libaio`. Elsewhere, a build with `BUILD_EXT_STORAGE=yes` leaves FlashCache out and selecting it fails at startup with an error naming the platform. A module storage engine built for that platform works as usual. |
| **Filesystem** | `ext-storage-path` must support direct IO. tmpfs does not. |
| **Tuning** | FlashCache's own settings, such as the GC rate, are core configs under the FlashCache prefix, added one at a time with a written reason. |

## 6. Memory pressure, throttling and OOM

With tiering on, memory over `maxmemory` is a normal, bounded condition. It is the lag between a write arriving and a spill freeing room for it. The design keeps that lag small and never lets it run away.

```mermaid
flowchart LR
    Z0["below maxmemory<br/><br/>normal operation<br/>no spill, no throttle"]
    Z1["100% to 105%<br/><br/>spill the coldest values<br/>throttle measures the rate"]
    Z2["105% to 120%<br/><br/>spill, and slow writes<br/>linearly toward zero"]
    Z3["above 120%<br/><br/>writes refused with OOM<br/>until spills catch up"]
    Z0 --> Z1 --> Z2 --> Z3
```

| Used memory, as a share of `maxmemory` | What happens |
| :---- | :---- |
| below 100% | Nothing. No spill, no throttle, no cost. |
| 100% to 105% | Spill the coldest values. The throttle measures the rate of commands that can grow memory but does not slow them. |
| 105% to 120% | Spill, and slow commands that can grow memory, reads that fetch included. Their allowed rate falls in a straight line from the measured rate at 105% to zero at 120%. Once memory is back under 105% the rate rises again, step by step. |
| above 120% | Writes are refused with OOM. A read that needs a fetch is not refused. Its client stays blocked until memory is back under 120%, as long as a spill can still free memory. If a spill round finds nothing to spill, one waiting client is served at a time. Every value its command or transaction needs is fetched, it runs, and spilling is tried again before the next client. Fetches already in flight land as usual. Spilling continues. |

The thresholds are configurable. The throttle is on by default.

**What is throttled.** Any command that can make memory grow: writes, scripts, and any command on a key whose value is in the storage engine, since serving it brings the value back into memory. Deletes and replication traffic are never slowed. A read on a key whose value is in memory is never touched.

**Two decisions behind the shape.**

- **Slow writers, do not evict.** With tiering on, the coldest keys are already in the storage engine. Evicting one frees only the key's metadata, roughly 100 bytes, see [Appendix A](#appendix-a-key-spilling-evidence). Spilling is what frees memory. So the response to pressure is to slow the writers until spills land, and eviction runs only when nothing is left to spill, see [Eviction and expiry](#7-eviction-and-expiry).
- **No separate cap on spills in flight.** The storage engine bounds its own queue and refuses a put with `WOULDBLOCK` when it is full. The spill accounting in [Spilling](#2-spilling) stops submitting once the spills already in flight cover the shortfall, which is long before the queue fills.
- **Fetches in flight count toward the bands.** A fetched value is not in used memory until it lands. So the throttle compares used memory plus the expected size of fetches in flight against the bands. The expected size of one fetch is the mean size of recent spills. A burst of reads then slows down before its values land, not after.

**Other pressures.** Memory is one of four. Each has a bounded response.

| Pressure | What happens | How it is bounded |
| :---- | :---- | :---- |
| **Memory over `maxmemory`** | Spill, then throttle, then refuse, as in the zone table above. When a spill round finds nothing left to spill, the valkey server evicts from memory under `maxmemory-policy` instead, [Eviction and expiry](#7-eviction-and-expiry). | The OOM cap. |
| **Storage engine slow** | Spills land late, so memory climbs into the throttle band and writers slow down. Fetches land late, so each blocked client waits, and fetches the storage engine refuses are deferred and retried each loop. | A fetch has no deadline. A blocked client waits until the fetch lands, or until the client library times out and closes the connection. The idle `timeout` config skips blocked clients, as today. A refused spill leaves the key in memory and the round ends. |
| **Storage engine full** | Puts are refused, so spilling stops freeing memory. The storage engine makes room by dropping records of its own choosing and reports each one, and the valkey server deletes the key, [Eviction and expiry](#7-eviction-and-expiry). Until room is freed, the throttle slows writers, and memory can reach the OOM cap. | `ext-storage-capacity`, sized per [FlashCache](#5-flashcache-the-default-storage-engine). |
| **Storage engine failing** | A storage engine that stops responding looks like a slow one: blocked clients wait until it recovers, or until their client library closes the connection. A storage engine that returns an IO error has broken its contract, and the valkey server crashes. | [Failure modes](#failure-modes). |

## 7. Eviction and expiry

With tiering on, "eviction" covers three different actions with three different triggers. Expiry is a fourth path that reaches a key's value without a command. This block sets out all four.

### Eviction

| Trigger | Action | Who picks the victim | Victim | Frees |
| :---- | :---- | :---- | :---- | :---- |
| Memory over `maxmemory`, a spillable key exists and the resident share is above the floor | **Spill.** Move the value to the storage engine. | The valkey server, from the eviction pool, ranked by `ext-storage-spill-policy`. | The coldest key whose value is in memory and can move. | Memory, by the size of the value. |
| Memory over `maxmemory`, nothing left to spill or the resident share is at the floor | **Evict from memory.** Delete the key. | The valkey server, from the eviction pool, ranked by `maxmemory-policy`. | Under `allkeys-*`, the coldest key, which may have its value in the storage engine. Under `volatile-*`, the coldest key with a TTL. Under `noeviction`, nobody: writes are refused above the cap. | Memory, by whatever the key holds. For a key whose value is in the storage engine, only its metadata, and the record is deleted too. |
| Storage engine full | **Evict from the storage engine.** Delete the record, then the key. | The storage engine, at its own position. | Random in effect. The storage engine reports each record it drops, and the valkey server deletes the key. | Room in the storage engine, and the key's metadata in memory. |

```mermaid
flowchart TB
    Q1{"used memory over maxmemory?"}
    OK["nothing to do"]
    Q2{"a spillable key in memory,<br/>and the resident share above the floor?"}
    SPILL["spill the coldest<br/>by the spill policy"]
    Q3{"maxmemory-policy"}
    NOEV["refuse writes (OOM)<br/>above the cap"]
    EVICT["evict from memory<br/>by maxmemory-policy<br/>(a stored key: delete the record too)"]
    Q4{"storage engine full?"}
    MODE{"eviction mode"}
    OFF["drop nothing<br/>puts refused"]
    ALL["storage engine drops<br/>records of its choosing,<br/>valkey server deletes the key"]
    Q1 -- "no" --> OK
    Q1 -- "yes" --> Q2
    Q2 -- "yes" --> SPILL
    Q2 -- "no" --> Q3
    Q3 -- "noeviction" --> NOEV
    Q3 -- "any other" --> EVICT
    SPILL -. "put" .-> Q4
    Q4 -- "yes" --> MODE
    MODE -- "OFF" --> OFF
    MODE -- "ALL" --> ALL
```

**Spill first, always.** A key leaves the dataset only when nothing can move. Spilling is what frees memory. Evicting a key whose value is already in the storage engine frees only its metadata, so it is the last resort, not the first.

**A floor on what stays in memory.** Spilling everything is a trap. Once every value is in the storage engine, memory holds only key metadata, every read is a fetch, and every fetch pushes another spill out to make room. The valkey server is then a slow proxy for the device. To stay out of that state, a configurable floor names the share of spillable values that must stay in memory, measured as values in memory over values in memory plus records in the storage engine. Above the floor, pressure is answered by spilling. At the floor, spilling stops and the valkey server evicts under `maxmemory-policy`, exactly as it does when nothing is left to spill. Under `noeviction` that means writes are refused above the cap. The floor is a runtime config.

**Spill ranks by one policy, eviction keeps `maxmemory-policy`.** Spill is not deletion, so it needs no policy of its own beyond LRU or LFU, and it runs under every `maxmemory-policy`, including `noeviction`. Eviction from memory, when it runs, means exactly what it means today. Eviction by the storage engine has one exception under `volatile-*`, below. The two share one pool and one access field per key, which is why `ext-storage-spill-policy` must agree with an LRU or LFU `maxmemory-policy`, see [Spilling](#2-spilling).

**The storage engine owns reclaim of its own space.** When it is full it drops records of its own choosing and tells the valkey server, which deletes the key. The valkey server does not rank records in the storage engine and does not keep a second pool. The storage engine is told, through an eviction mode, whether it may drop at all. The mode is set at open. It is updated through the storage engine's config call when `maxmemory-policy` changes or the node changes role. The update is synchronous. No drop starts after it returns, and a drop reported before that is still applied. A change that turns drops off updates the storage engine first. A change that turns them on updates it last. The modes:

| Eviction mode | Set under | Storage engine when full |
| :---- | :---- | :---- |
| `OFF` | `noeviction`, any replica | Drops nothing. Puts are refused. On a primary, writes get OOM once memory passes the cap. |
| `ALL` | every other `maxmemory-policy` | Drops records of its choosing and reports each. The valkey server deletes the key. |

Under a `volatile-*` policy this means the storage engine may drop a key that has no TTL, which the policy would keep in memory. That is a documented limitation of the first release. A `VOLATILE_ONLY` mode is future work: it needs a TTL flag in the record, kept current by `EXPIRE` and `PERSIST`, and a storage engine that can skip a block it may not drop from.

**A drop notice is checked against the key's state.** The notice names a database id and a key. What the valkey server does depends on the key's state when the notice is polled:

- `ONLY_FLASH`: the key is deleted as an eviction. `DEL` is propagated and `evicted_keys` counts it.
- `COPYING_TO_MEMORY`: the drop is remembered. When the request in flight completes, the key is deleted, whatever it returned. `NOT_FOUND` here is not a broken contract.
- Any other state, or no key: the notice is ignored. It names an older record.

A key in `COPYING_TO_FLASH` never sees a notice for its own record, because the put's completion is polled first.

**Replicas spill, and by default never evict.** A replica spills under its own `maxmemory`, whatever `replica-ignore-maxmemory` says. Spilling changes no key, so it cannot make the replica diverge. Eviction follows that config, as upstream. With `yes`, the default, the replica deletes only what its primary deletes. With `no`, it evicts under `maxmemory-policy` and may diverge. A replica's storage engine never drops records: its mode is `OFF`. A replica whose storage engine is too small, or full, is a misconfiguration: the primary can hold data the replica cannot. Size it to hold the dataset minus the replica's own `maxmemory`. A replica whose storage engine is slow falls behind, its replication link times out as today, and a full sync follows.

**In-flight keys are skipped** by every picker. A key whose value is moving is neither spilled again nor evicted, see [Tiering state](#1-tiering-state-in-the-object-header).

Per policy:

| `maxmemory-policy` | Spill picks | Evict from memory, when nothing is spillable | Storage engine when full | Writes refused when |
| :---- | :---- | :---- | :---- | :---- |
| `noeviction` | coldest, all keys | never | drops nothing | memory over the cap, or storage engine full with nothing left to spill |
| `allkeys-lru`, `allkeys-lfu` | same | coldest, any key | drops, random | never |
| `volatile-lru`, `volatile-lfu`, `volatile-ttl` | same | by policy, keys with a TTL only | drops, random, TTL not checked | no TTL key left to evict and nothing to spill |
| `allkeys-random`, `volatile-random` | same | random, by policy | drops, random | as above |

### Expiry

The TTL lives on the key in memory. The storage engine stores no time and never expires anything. Keys with a TTL spill like any other key.

**An expired key in the storage engine is deleted without a fetch.** Fetching a value only to drop it costs a device read for nothing. The valkey server sends a delete to the storage engine and removes the key when it completes. While the delete is in flight the key is `COPYING_TO_MEMORY` and logically gone: no command may read or write it, and it never comes back.

| Path | Key in memory | Key in the storage engine |
| :---- | :---- | :---- |
| Lazy expiry, a command names the key | Upstream deletes it, as today. | Upstream's expiry policy decides first, so replicas, import mode, loading and paused expiry behave as upstream. If the key is to be deleted, the valkey server submits the delete and blocks the command on the key name. No fetch. The command runs when the delete completes and sees no key. |
| Active expiry, the background cycle | Upstream deletes it, as today. | The valkey server submits the delete and counts the key as expired, so the cycle does not stall on a database full of expired keys in the storage engine. |
| Key in flight | Skipped, retried next pass. | Skipped, retried next pass. |
| Storage engine busy | n/a | Nothing is submitted. Lazy expiry falls back to a fetch, and upstream then deletes the key in memory. Active expiry retries next cycle. Expiry never waits on the storage engine. |

**Completion.** On a primary the key is removed as an expired key: `DEL` is propagated, the `expired` event fires, `expired_keys` counts it. Clients blocked on the key wake and see no key. During `CLIENT PAUSE WRITE` or a failover the removal is deferred until the pause ends, so primary and replica hold the same keys at the same offset, and the `DEL` goes out before any postponed write on that key.

**Decisions.**

- Commands wait for the delete to complete. They then see no key, and no `SET` or new spill of that name can land before the delete.
- Upstream's expiry policy decides whether to delete. Tiering only changes how.
- `FLUSHDB` and `FLUSHALL` drain every delete first, in flight or waiting for a queue slot, from expiry and from `DEL` or `UNLINK`. An expiry completion looks up a key the flush would drop. A `DEL` leaves an entry set aside and a record still to delete, and the flush starts only when both layers are settled. `SWAPDB` needs no drain: requests and completions carry the physical database id, which a swap does not change, and blocked clients are tracked by key name.

## 8. Built-in and module storage engines

Both paths implement the identical `storageEngine` struct and are called through the identical function pointers. A built-in engine is selected by name at startup. A module calls `ValkeyModule_RegisterStorageEngine` when it loads, and `ext-storage-engine` names it. The storage engine is opened after modules load, so the registry already holds the module's engine. Selection is resolved once at startup and is immutable.

Two engines ship built in: `flashcache`, the default, and `mock`, which keeps records in memory and completes every request on the main thread. The mock exists for tests and CI and keeps no data. `tests/modules/hellostorage.c` is the reference module engine. Benchmarks showed the built-in and module paths within noise of each other, which is what a direct function-pointer call should give.

The module API for storage engines is **internal in V1**: usable today, header and sample in the tree, but the signatures may change until more engines and more usage show where the interface has stopped moving. Stabilizing it is a planned step, not an open question.

## 9. Snapshotting

A snapshot is any path that writes the dataset to a file: `BGSAVE`, `SAVE`, forkless save, AOF rewrite, `DEBUG RELOAD`. With tiering, some of the values it must write are in the storage engine, not in memory. The design question is how those values get into the file.

**What we optimized for.**

|  |  |
| :---- | :---- |
| **Portability** | One plain RDB, no new opcode. A record from the storage engine is written as a standard entry, the same bytes the memory side writes. Any Valkey loads it, tiered or not. Every RDB tool reads it. |
| **Point in time** | The file shows the dataset as it was at the cut, which falls inside `BGSAVE`. |
| **`BGSAVE` as today** | Replies once requests in flight complete, about one device read. No spill pause before it. |
| **Fork and forkless** | One design runs in a fork child or on the background iteration thread. |
| **Extensibility** | The two producers write to a sink, not to a file. Point the sink at a replica socket and full sync uses the same design, fork or forkless, with nothing new on the wire. |
| **Performance** | Values in the storage engine are read in log order, sequentially, in large batches. Memory values and values in the storage engine are written in parallel. |
| **No memory growth** | Values in the storage engine are copied as bytes. Nothing is fetched into memory to be saved. |
| **Pluggable storage** | The storage engine contributes one streaming read of its records. Nothing above the interface knows the engine. |
| **Key spilling later** | The stream carries key and value, so an engine that holds keys the valkey server does not is saved the same way. |

**What we traded.**

|  |  |
| :---- | :---- |
| **Client latency during a save** | The storage engine's one IO thread serves the save and client fetches at the same time. Under load, fetches wait behind the save. Measured: ops drop about 55% in the save window on a 9.8 GB dataset. A per-pass budget for the save stream is the planned fix. |
| **Placement on restore** | A restored node loads into memory, spilling as it goes, and the hot set rebuilds itself by access. Measured: 16 s of reduced throughput after loading 9.8 GB, then steady at 74k ops/s against 80k for a node that restored its placement. |

**Approaches considered.** Four shapes. The first two were built and measured on the same host and datasets.

| Approach | How values in the storage engine reach the file | Why not, or why |
| :---- | :---- | :---- |
| **Dual producer** | Two producers, one writer. The memory side writes values in memory. The storage engine streams its records in log order. If a write is about to change a record the stream has not reached, the storage engine sends that record first. One writer merges both into the file. | **Chosen.** • One plain RDB. • Exact cut at `BGSAVE` time. • Fork and forkless. • Fastest measured. • Its costs are the two traded rows above. Both have fixes in code. |
| **Two files** | The RDB carries a marker for each value in the storage engine. The storage engine writes its own file at the same instant. Restore loads both. | **Rejected.** • Not portable. Loads only on a node with the same storage engine and format. • Fails restore into a non-tiered node and every RDB tool. • Fast, since the storage engine dumps its own format. • The fallback if portability is ever dropped. |
| **Fetch on encounter** | The save walks the keyspace. Each time it meets a key whose value is in the storage engine, it reads that value. | **Rejected.** • Portable, simple, exact, fork and forkless. • Slow. Every value in the storage engine is a separate device read, in key order, which is random order on the device. • With most of the dataset in the storage engine, the save is bounded by random read latency, not by sequential bandwidth. |
| **Sweep before fork** | Stream values in the storage engine into the file first, then fork and let the child write what is in memory. A time budget bounds the sweep. | **Rejected.** • The cut is at fork time, not `BGSAVE` time, and drifts by the sweep length. • The fork and the reply wait for the sweep. • No forkless mode. |

**Why dual producer and not fetch on encounter.** Both are portable and exact. The difference is read order. Fetch on encounter reads values in key order, one device read each. Dual producer reads them in log order, the order they sit on the device, in large sequential batches. Measured, dual producer saved a 9.8 GB dataset in 66 s.

```
BGSAVE
  wait for requests in flight
  fork, or start the background iteration thread
  memory side (fork child, or background iteration thread): walks keys with a value in memory, writes them
  storage engine side: streams records in log order, writes them
  a write, get or delete on a key whose value is in the storage engine and whose record the stream has not reached:
      the storage engine sends that record first, then the command proceeds
  one writer, one RDB
```

**The one writer.** In a fork save the child is the writer. The storage engine's thread in the parent streams its records into a pipe. The child reads them and writes them, with its own memory entries, into the one RDB. It computes the checksum over everything it writes, so one checksum covers both sides. In a forkless save the background iteration thread is the writer, and no pipe is needed.

**The cut.**

- `BGSAVE` does not return to the event loop before the cut. From `BGSAVE` to the cut the main thread only polls completions. It runs no command and submits no spill, so no write lands in that window.
- The cut is the moment the last request in flight completes. Deletes waiting for a queue slot are submitted and counted as in flight. At that moment every value is in memory or in the storage engine, none is in motion, and every record in the storage engine has a key.
- At the cut the storage engine starts its stream, and the valkey server forks or starts the background iteration thread. Both sides see the dataset as of that moment.
- The wait has no deadline. An accepted request always completes, so the wait lasts as long as the requests in flight, about one device read in practice. A storage engine that never completes a request is a hung storage engine, see [Failure Modes](#failure-modes).

**Spilling during a save** continues. Spills during a forkless save slow it, since each spilled value is written by the background iteration thread first, and holding them instead costs memory.

**No new RDB opcode.** A record in the storage engine is a DUMP payload: the type byte, the value, a 2-byte RDB version and an 8-byte CRC64. The producer drops the version and the CRC and writes it as `[expire time] type key value`, the same entry the memory side writes. Each key appears once, as it was at the cut. In-flight requests drain before the cut, and a value is in one place at the cut. The storage engine's stream holds every record as it was at the cut, even one that a later get or delete consumes. How it does that is the storage engine's choice. The loader needs no duplicate handling.

**AOF rewrite** uses the same path when the base file has an RDB preamble, which is the default. With tiering enabled, `aof-use-rdb-preamble no` is refused, at startup and on `CONFIG SET`. A command-only base file would need each record written as a `RESTORE`, which is future work. The AOF stream itself records commands only. Spill and fetch never appear in it.

**Load.** An RDB loads into memory. Once over `maxmemory`, the loader spills as it goes, so a dataset larger than memory loads without exceeding the limit. A restart loads from the RDB or AOF, and the storage engine starts empty: nothing from a previous run is read.

## 10. Replication

Replication is a snapshot sent over the wire, then a stream of commands. Tiering changes neither. What it adds is on the replica: values arrive into memory and must find their own way to the storage engine, and a replicated command may name a key whose value is there.

How it works, in four steps:

1. **Full sync** uses the same method chosen for snapshotting, the **dual producer**, with its stream pointed at the replica's socket instead of a file. Fork or forkless, it sends each key once with its value, from memory or from the storage engine, as a plain RDB.
2. **Writes during the sync** go into the replication backlog as commands, as today.
3. **The replica loads** into memory and spills under its own `maxmemory` as it goes. It decides its own placement.
4. **Steady state** is commands only. Spill and fetch stay local to each node. A command on a key whose value is in the replica's storage engine fetches first. Expiry and eviction on the primary arrive as `DEL`.

**What we optimized for.**

|  |  |
| :---- | :---- |
| **No new protocol** | Full sync is the snapshot above. The stream carries commands only. Spill and fetch never appear in it. |
| **A replica of any shape** | Tiered or not, more memory or less, the same stream loads. |
| **One source of truth for what exists** | With `replica-ignore-maxmemory yes`, the default, the replica never evicts. It deletes what the primary deletes, and spills under its own `maxmemory`. Primary and replica always agree on the key set. |
| **Forkless full sync** | Records in the storage engine join upstream's one ordered stream, so its rule holds: each key once, then writes inline. |

**What we traded.**

|  |  |
| :---- | :---- |
| **Placement** | Primary and replica hold the same keys and values, not the same split between memory and storage engine. After a failover, the hot set is whatever the new primary had in memory. |
| **Replica load** | The replica loads and spills like a restore, with the same 16 s post-load dip. |
| **Main thread during forkless sync** | In a fork sync the child holds a frozen copy, so order is free. In a forkless sync live writes go into the stream, so a record in the storage engine must be ordered against them. That ordering is done on the primary's main thread, one key lookup per record from the storage engine, measured at about 7% of the main thread for the length of the sync. |

**Loading on the replica.** The replica loads into memory and spills under its own `maxmemory` as it goes. A replica with less memory than its primary holds more in the storage engine, so its storage engine is sized for that.

**Steady state.** The replica applies the primary's commands in order. The replication client itself never blocks. Each command is handed to a fake client from a pool. A fake client whose key is in the replica's storage engine blocks on the fetch like any client, and a queue keeps the commands in stream order. Each fake client carries the offset of its command, and the replica's applied offset moves only when that command has run. So the offset never passes a command that waits on a fetch, and `WAIT` and synchronous replication count only writes the replica has applied. A primary's expiry or eviction of a key whose value is in the storage engine arrives as `DEL`. The replica removes its key and then deletes its record, with no fetch.

**Failover.** A promoted replica has every key. Values in its storage engine are served from there. Nothing reloads.

**Slot migration** is designed separately. That design is in progress and is not part of this document. Until it lands, `CLUSTER MIGRATESLOTS` is refused with an error while tiering is enabled. It forks a child that reads values from memory, so it would miss values in the storage engine. `MIGRATE` works, since it is a keyed command and fetches first.

**Alternatives considered.** Replicating placement, so a replica spills what its primary spills: couples two nodes with possibly different memory, for no gain in correctness. Spill and fetch as replicated operations: neither changes the dataset, and both would double the stream.

# Command Semantics

Keys stay in memory, so most commands need no tiering awareness. One rule covers them: **before a command runs, the fetch check brings back every value it names that is in the storage engine, then the command runs unchanged.** What follows is where that rule is refined, and the few places it does not reach.

| Commands | Behavior on a key whose value is in the storage engine |
| :---- | :---- |
| **Reads** `GET`, `HGET`, `LRANGE`, `ZSCORE`, `SMEMBERS`, `DUMP`, `SORT`, `GETDEL`, ... | Fetched, then run. The value is promoted to memory. |
| **Writes** `SET`, `HSET`, `LPUSH`, `INCR`, `APPEND`, `RESTORE`, ... | Fetched, then run. This includes a write that replaces the whole value, such as a plain `SET`. A refused write then leaves the old value in place. |
| **Deletes** `DEL`, `UNLINK` | Run without a fetch. The key is removed, then the record is deleted in the background, see [Deleting a key](#deleting-a-key). |
| **Metadata only** `EXISTS`, `TYPE`, `TTL`, `PTTL`, `EXPIRETIME`, `EXPIRE`, `PERSIST`, `TOUCH`, `OBJECT IDLETIME`, `OBJECT FREQ` | Run without a fetch. They read or write the key entry only, which is in memory. A command flag marks them, and the fetch check passes them. The list is exact: `OBJECT ENCODING`, `MEMORY USAGE`, `DEBUG OBJECT` and `DUMP` read the value, so they fetch. `TYPE` on a module type reads the type name from the value, so it fetches. A metadata command on a key in flight blocks until the completion, like `DEL`, since `EXPIRE` and `PERSIST` can replace the object. A cold key stays cold when a client only polls it. |
| **Keyspace scans** `SCAN`, `KEYS`, `DBSIZE`, `RANDOMKEY` | See every key, since every key is in memory. They name no key, so nothing is fetched. |
| **Multi-key** `MGET`, `SUNIONSTORE`, `RENAME`, `COPY`, `MOVE`, ... | Every value in the storage engine that the command names is fetched, and the client blocks once for all of them. The keys are held in memory until the command runs, so one that lands early is not spilled again. |
| **Blocking** `BLPOP`, `BLMPOP`, `XREAD BLOCK`, `BRPOPLPUSH`, `BLMOVE` | Keys are fetched before the command blocks, and again when the client is served. `BRPOPLPUSH` and `BLMOVE` hold their destination key in memory while blocked, because the push to it happens as the client is served. |
| **Transactions** `MULTI` / `EXEC` | At `EXEC`, the keys of every queued command are fetched in parallel, following queued `SELECT` and `SWAPDB`, and held until `EXEC` completes. A key a queued command reaches that is not in memory, such as one behind a `SWAPDB` run by a queued script, gets the synchronous read. |
| **Scripts** `EVAL`, `FCALL` | Declared keys are fetched before the script runs, as a prefetch. A key the script reaches that is not in memory, undeclared or moved by `SELECT`, is read synchronously, once. The main thread waits for it. |
| **Module key access** `VM_OpenKey`, `VM_Call` | A module that opens a key directly, or runs a command through `VM_Call` with blocking off, cannot be parked the way a client can. In V1 it gets the synchronous read. Module commands that reach the valkey server as a normal client command pass the fetch check like any other command. |
| **Load replay** AOF, forkless full sync | A replayed command on a key not in memory gets the synchronous read. |
| **Expiry** active, lazy | An expired key in the storage engine is deleted, no fetch. [Eviction and expiry](#7-eviction-and-expiry). |
| **`WATCH`** | A spill or fetch is not a modification. The watch is not broken. |
| **Keyspace notifications, `CLIENT TRACKING`** | A spill or fetch emits nothing and invalidates nothing. A command on a fetched key behaves as it always did. |
| **`FLUSHDB`, `FLUSHALL`** | Wait for requests in flight, drop the keyspace, and tell the storage engine to drop the database's records. |
| **`SWAPDB`** | Records are addressed by database id, so the valkey server keeps a logical to physical id map and swaps that. Records do not move. |
| **`MIGRATE`** | A keyed command. It fetches, then `DUMP` runs. |
| **`CLUSTER MIGRATESLOTS`** | Refused with an error while tiering is enabled, until the slot migration design lands. |

Three things a reader may expect that are not there:

- **No new commands.** Tiering is enabled, tuned and observed through configs and INFO.
- **No command behaves differently because its value was in the storage engine**, except for latency. The reply is the same.
- **No command is refused because of tiering**, except writes above the memory cap, which is the existing OOM error.

# Configuration and Observability

**Build option.** Tiering is a compile time option, following the `BUILD_TLS` pattern. A build without it compiles every hook to a stub and has no storage engine dependency. A build with it is upstream until tiering is enabled.

**Server-side configuration.** Tiering is off by default and costs nothing while off. One config turns it on and one names the storage engine. The rest of the configs fall into two groups. Configs that size and place the storage engine are fixed at startup. Configs that tune behaviour, such as the spill policy and the throttle band, can change at runtime.

**Storage engine configs.** A built-in storage engine's configs are core configs under its own prefix, added one at a time with a written reason. A module storage engine registers its configs through the module config API, like any module. The core carries no generic option pass-through.

**No client changes.** No new commands, nothing to opt into. A client learns whether a node is tiered, and which storage engine it runs, from the `INFO` section. Nothing else differs, except latency.

**Observability.** `INFO` gains one section per layer. The valkey server's section counts what the valkey server does: spills, fetches, deletes, what is in flight, what was refused or deferred, and the throttle's state. The storage engine's section is generic: every field the storage engine reports through its info sink appears under one prefix, so a new storage engine adds fields without touching the core. Hit rates follow fixed definitions. Memory hit is served from memory over total, storage hit is served from the storage engine over total, miss is in neither over total. The three sum to 100%.

# Cross-Feature Interactions

| Feature | Status | Interaction with data tiering |
| :---- | :---- | :---- |
| **Forkless save** ([#4460](https://github.com/valkey-io/valkey/issues/4460)) | Merged | The snapshot of [Snapshotting](#9-snapshotting) runs in a fork child or on the background iteration thread, one design. Tiering keeps its state in header bits, not in the per-object metadata slot `bgiteration` uses, so the two do not collide. A spill during a forkless save is written by the background iteration thread first. |
| **Throttling infrastructure and replication throttling** ([#4356](https://github.com/valkey-io/valkey/issues/4356)) | Merged | The memory band throttle of [Memory pressure](#6-memory-pressure-throttling-and-oom) registers as one more throttler in that infrastructure. It pauses a writer's read handler and releases it at a rate. No second mechanism. |
| **Streaming compression for replication** ([#3853](https://github.com/valkey-io/valkey/issues/3853)) | Merged | The full sync stream from the dual producer is compressed like any other. Tiering adds no codec of its own. |
| **Hash field expiration** ([#3212](https://github.com/valkey-io/valkey/issues/3212)) | Merged | A hash with field TTLs stays in memory. Expiring a field would mean fetch, change and re-spill. Future work. |
| **Conditional `EXEC`** ([#4019](https://github.com/valkey-io/valkey/issues/4019)) | Merged | A transaction fetches its keys at `EXEC` and holds them in memory until `EXEC` completes. The condition is checked on values in memory. No special handling. |
| **Synchronous replication and durability** ([#3037](https://github.com/valkey-io/valkey/issues/3037)) | In progress | Uncommitted key tracking works by key name, so where the value lives does not matter. A fetch delays execution and the commit delays the reply, and the two compose. Every committed write also exists on the sync replicas, so a durable shard can tier to local storage that is not durable itself. |
| **Read commands on I/O threads** ([#2022](https://github.com/valkey-io/valkey/issues/2022)) | Proposed | The fetch check runs before a read is served, wherever it executes. A read offloaded to an I/O thread whose key is in the storage engine falls back to the main thread, which fetches. |
| **Full sync from replica** ([#2767](https://github.com/valkey-io/valkey/issues/2767)) | Proposed | A replica serving a full sync runs the dual producer over its own memory and storage engine. Nothing changes. |
| **Active-active replication** ([#512](https://github.com/valkey-io/valkey/issues/512)) | Proposed | Placement is per node and never replicated. Peers exchange commands, as today. No interaction. |
| **Module data types and the Search module** ([#81](https://github.com/dubey02/valkey-data-tiering/issues/81)) | In progress | A module value spills once its module declares thread-safe RDB callbacks. A module that opens a key directly, from a command, a timer or a background thread, gets the synchronous read of Module key access. A module that needs many keys resident at once, Search being the case, needs a residency call: give it N keys, the valkey server fetches the missing ones in parallel, holds them, and signals when ready. The internal version of that call is what transactions and scripts use today. The module entry point with a callback is planned, not V1. |

# Properties and Guarantees

What a client, an operator and a replica can rely on.

| Property | Holds because |
| :---- | :---- |
| **One live copy.** A value is in memory or in the storage engine, never both. | A put frees the memory value only on completion. A get consumes the record in the storage engine. |
| **No stale read, no mid-flight read.** A command never sees a value older than the last write, and never sees a value in transit. | A write fetches first, then writes in memory. The fetch check blocks on `COPYING_TO_FLASH` and `COPYING_TO_MEMORY`, and the entry is pinned until the completion. |
| **Same logical dataset everywhere.** A snapshot, a replica and a non-tiered node loading the RDB hold the same keys and values. | Records in the storage engine are written as plain RDB entries. Placement is not part of the dataset. |
| **The storage engine is not durable state.** A restart starts from the RDB or AOF, never from the storage engine's data. | The storage engine starts empty on open. Nothing reads an old log. |
| **Keyspace semantics unchanged.** `SCAN`, `KEYS`, `DBSIZE`, `RANDOMKEY`, `TYPE`, `TTL`, active expiry and LRU/LFU see every key. | Every key stays in the hashtable with its header. |
| **Bounded memory over `maxmemory`.** Used memory exceeds `maxmemory` by at most the throttle band, the spills and fetches in flight, and the allocation of one command. | Spill rounds stop when in-flight bytes cover the shortfall. Fetches count when submitted. Writes slow from 105% and stop at 120%. Reads that need a fetch wait above 120%. When no spill can free memory, they are served one client at a time. |
| **Off means off.** A build without tiering is upstream. A build with it and tiering disabled pays a header bit test. | Every hook is behind the build flag and one enabled check. Verified by the three-binary benchmark in Verification. |

What is not promised:

- Primary and replica do not hold the same values in memory. Only the logical dataset matches.
- A fetch has no latency bound. A client on a stalled storage engine waits until the fetch lands, or until its client library times out and closes the connection. Tiering adds no timeout of its own, and the idle `timeout` config skips blocked clients.
- A replica has a looser bound. Replication traffic is never slowed. A replicated command whose key is in the storage engine runs on a fake client from a fixed pool. When the pool is used up, the replica stops reading from its primary until a fake client frees up. So fetches in flight on a replica are bounded by the pool size. Writes to keys in memory are not. A replica whose spills lag its primary's write rate grows past `maxmemory`. If the replica stays paused long enough, the primary drops the link at `client-output-buffer-limit replica`, and a full sync follows.
- A value's position in the storage engine is not LRU order. The storage engine moves records as it reclaims space.

# Failure Modes

| Failure | Behavior |
| :---- | :---- |
| A read, write or delete returns an IO error, a checksum mismatch, or not found for a record that was not dropped | The valkey server crashes. A storage engine that cannot return a value it accepted has broken its contract, and the valkey server does not continue on a dataset it can no longer trust. |
| Storage engine queue full | A spill is refused and the key stays in memory. A fetch is deferred and retried each loop. The client waits, the main thread does not. |
| Storage engine full | Under eviction mode `ALL` the storage engine drops records of its own choosing and reports each, and the valkey server deletes the key, [Eviction and expiry](#7-eviction-and-expiry). Under `OFF` puts are refused and the throttle holds writers until room frees. |
| Storage engine thread dies or hangs | Blocked clients wait until the storage engine recovers, the valkey server restarts, or the client library closes the connection. The key stays where it is. Spills in flight hold their memory, so memory climbs into the throttle band and then to the OOM cap, and writes are refused until the storage engine recovers or the valkey server is restarted. The valkey server does not detect a stall itself. Detection is the operator's, through the INFO counters for requests in flight and blocked clients, which stop moving. |
| Host disk full | FlashCache preallocates its file at open to the configured capacity, so a later disk-full elsewhere does not reach it. |
| Crash with requests in flight | Process state is gone with the process. On restart nothing is read from the storage engine. No partial record is ever visible. |
| Tiering enabled on a build without it, bad path, bad capacity | The valkey server exits at startup with an error naming the cause. |

One rule holds across the table. A failure on a spill never loses data, because the memory value is freed only after the storage engine confirms the write.

# Upgrade and Downgrade

| Move | Steps | Risk |
| :---- | :---- | :---- |
| Non-tiered to tiered | Install a build with tiering. Enable it, name the storage engine, give it a path and a capacity. Restart. The RDB loads into memory, and the loader spills once over `maxmemory`. | None to the data. The hot set rebuilds by access after the load. |
| Tiered to non-tiered | Remove the tiering configs from the config file. Run `SHUTDOWN SAVE`. It writes a standard RDB with every value in it, and no write lands after it. Restart on any build. A node with AOF on loads its AOF instead, which is also a standard file that holds every write. | The dataset must fit in memory. A build without tiering exits at startup if tiering is still enabled in the config, so the downgrade cannot run by accident. |
| Tiered RDB into an older Valkey | Load it. | None beyond the usual RDB version rule. The file has no new opcode. |
| Replica mix | A tiered primary can have non-tiered replicas and the reverse. Full sync is a standard RDB. | A non-tiered replica must fit the dataset in memory. A tiered replica spills under its own `maxmemory`. A replica on an older RDB version needs records re-encoded for it, since records are copied as bytes. Open question. |

# Workload Fit

V1 targets a profile. It does not try to make every workload fast. The numbers are from the published [benchmark summary](https://github.com/dubey02/valkey-data-tiering/blob/dt-snapshot/design-docs/data-tiering/data-tiering-benchmark-summary.md), run on one r7gd.4xlarge with 1 GB `maxmemory`, a 2.4 GB dataset and 200 clients.

| Fit | Workload | Measured |
| :---- | :---- | :---- |
| **Target** | Read-heavy, skewed access with a cold tail. Values 500 B to 5 KB. Dataset well over memory. Session stores, catalogs, TTL-heavy data. | Zipfian 80/20: 134K ops/s at 82% memory hit, about 24% below the all-in-memory baseline of 176K. With TTLs: 159K. |
| **Works, slower** | Uniform access. Very large values. Balanced read/write. | Uniform: 86K ops/s. 500 KB values: about 1.6K ops/s, bound by device bandwidth, no cliff. |
| **Poor fit** | Values around 100 B, where per-key metadata dominates. Always-hot datasets. Full scans. Sustained write-heavy. | 100 B values: the lowest throughput of any size. Scans defeat LRU/LFU. |

A fetch of a 512 B value adds about 1.1 ms at idle on this hardware, and 2 to 4 ms at p99 under 200-client load. All core data types tier as whole values.

# Roadmap

| Milestone | Capability | Key work | Tracking |
| :---- | :---- | :---- | :---- |
| **I. Foundation, spilling and fetching** | A tiered node that spills over `maxmemory` and fetches on access. A build without tiering is upstream. | Build flag, storage engine interface, FlashCache and mock engines, header state, IO executor, spill path and completions, fetch check with client blocking, memory band throttle, INFO sections, benchmark tooling. | [#22](https://github.com/dubey02/valkey-data-tiering/issues/22) to [#44](https://github.com/dubey02/valkey-data-tiering/issues/44) except #35 and #43, [#80](https://github.com/dubey02/valkey-data-tiering/issues/80), [#81](https://github.com/dubey02/valkey-data-tiering/issues/81) |
| **II. Commands** | Every command is correct on a key whose value is in the storage engine. | `MULTI`/`EXEC`, scripts, blocking commands, multi-key commands, `DEL`/`UNLINK`, `FLUSHDB`/`FLUSHALL`, `SWAPDB` id map, metadata-only commands without a fetch, size gate for large values, module-issued commands, a correctness pass over the full command table. | [#45](https://github.com/dubey02/valkey-data-tiering/issues/45) to [#55](https://github.com/dubey02/valkey-data-tiering/issues/55), [#125](https://github.com/dubey02/valkey-data-tiering/issues/125), [#167](https://github.com/dubey02/valkey-data-tiering/issues/167) |
| **III. Eviction and expiry** | A node that stays correct and bounded under every `maxmemory-policy`. | Expiry of keys in the storage engine without a fetch, passive and active, propagated to replicas. Storage engine owned reclaim with a drop notice and the eviction mode. Eviction from memory when nothing can spill. Defrag and `used_memory` accounting. | [#56](https://github.com/dubey02/valkey-data-tiering/issues/56) to [#63](https://github.com/dubey02/valkey-data-tiering/issues/63), [#163](https://github.com/dubey02/valkey-data-tiering/issues/163) |
| **IV. Snapshot and replication** | One plain RDB from a tiered node. Full sync to a replica of any shape, fork and forkless. | Dual producer, point in time proof under load, GC-safe snapshot, load bigger than memory by spilling, AOF. Full sync in both modes, steady state replication through fake clients, failover and partial resync, RDB portability verification. | [#64](https://github.com/dubey02/valkey-data-tiering/issues/64) to [#76](https://github.com/dubey02/valkey-data-tiering/issues/76), [#84](https://github.com/dubey02/valkey-data-tiering/issues/84) |
| **V. Cluster mode and slot migration** | Tiered shards in cluster mode. | Designed separately. That design is in progress. | [#77](https://github.com/dubey02/valkey-data-tiering/issues/77) |

Related work: a data tiering fuzzer ([#43](https://github.com/dubey02/valkey-data-tiering/issues/43)), operational readiness ([#79](https://github.com/dubey02/valkey-data-tiering/issues/79)), a compatibility pass over other features ([#78](https://github.com/dubey02/valkey-data-tiering/issues/78)), and documentation ([#83](https://github.com/dubey02/valkey-data-tiering/issues/83)).

# Verification

**Correctness.** Unit and integration suites run against both the mock engine and FlashCache, under ASan and TSan. A FlashCache fuzzer with reproducible seeds runs in CI.

**Fault injection.** A mock engine that returns an IO error on a chosen request, refuses every request, drops a completion, or stops its thread, so the failure table's rows have tests.

**Portability.** An RDB saved from a tiered node with most values in the storage engine is loaded on an upstream `valkey-server`, on a build without tiering, and on a tiered node. `DEBUG DIGEST` matches on all. `valkey-check-rdb` passes.

**Zero overhead when off, and on memory hits.** Three binaries are built from one commit: upstream, built without tiering, and built with tiering. The last one runs twice: with tiering disabled, and with tiering enabled and `maxmemory` above the dataset so nothing spills. Each runs the same `valkey-benchmark` configs at least five times on a pinned, otherwise idle host. Medians and 95% confidence intervals are reported, not means. The build without tiering must match upstream within the interval on every config. The build with tiering disabled must match too, which is the cost of the header bit test. The run with tiering enabled must match as well, which shows a command on a value in memory runs at upstream speed. An ambiguous result is re-run, not rounded to a pass.

# Future Work

- **Key spilling** as a config mode. Keys and their index leave memory. Needs a bloom filter, SCAN/DBSIZE/expiry redesign, `expire_ms` in the record so the storage engine can expire keys the valkey server no longer holds, and a drop notice that carries the key name.
- **Never-promote** and conditional promotion. A promotion policy setting, and a non-consuming get in the storage interface so a value can be served without being moved.
- **Partial-object tiering** for large hashes, lists, sets and streams. Needs per-type on-disk formats.
- **Load straight into the storage engine.** A loader that writes a record from the RDB to the storage engine without passing through memory. Removes the post-load dip at the cost of a second load path.
- **Values with per-field expiration**, such as hashes with field TTLs. Field expiry would need to fetch, change and re-spill the value, or the storage engine would need to expire fields itself.
- **The Search module.** Its index must keep working when the values it indexes are in the storage engine.
- **Admission policies**, rules for which values may spill, once usage shows what operators need.
- **Stable public module API** for storage engines, once the interface stops changing.

# Alternatives Considered

Alternatives tied to one decision or one block are discussed there. These are the rest.

- **A separate side table for key state.** A second lookup on every command. Three bits taken from `refcount` in the existing header cost nothing.
- **Two states only, in memory or in the storage engine.** Cannot express in-flight transitions, so delete-during-fetch and write-during-spill become undefined races.
- **A second eviction pool for spill.** One pool of cold keys serves both. The pool is a cache of cold keys, not state.
- **A hard memory cap above which the valkey server evicts instead of spilling.** The spill queue already bounds the lag, and evicting spilled keys frees only metadata. Throttle the writer, evict only when spill is stuck.
- **Refuse writes with OOM whenever a spill round finds nothing to spill.** A round can find nothing while plenty is in flight, so this refuses writes a few bytes over `maxmemory`. Writes are refused only above the 120% cap, and the throttle covers the band below it.
- **Spin the main thread when the storage engine queue is full on a fetch.** A stalled storage engine then stalls every client. A deferred list retried each loop blocks only the clients on the key.
- **Per-segment age tracking in the storage engine for LRU reclaim.** Segment headers, a second segment picker beside GC, 16 bytes per record. Random reclaim costs nothing and is good enough while the hot set is in memory.
- **Runtime storage engine swap.** No safe story for in-flight data. Selection is immutable at startup.
- **Deliberate compression in the tiering path.** Upstream's streaming compression ([#3853](https://github.com/valkey-io/valkey/issues/3853)) covers the replication stream. Tiering adds no codec of its own.

# References

**Code**

- [Integration branch `data-tiering-unstable`](https://github.com/dubey02/valkey-data-tiering/tree/data-tiering-unstable), [pull requests](https://github.com/dubey02/valkey-data-tiering/pulls)
- [Proof-of-concept branch `dt-snapshot`](https://github.com/dubey02/valkey-data-tiering/tree/dt-snapshot), including the snapshot path
- [`src/storage/storage.h`](https://github.com/dubey02/valkey-data-tiering/blob/data-tiering-unstable/src/storage/storage.h), the engine interface
- [Interactive flows](https://dubey02.github.io/valkey-data-tiering/design-docs/data-tiering/dt-flows.html)

**Design and alignment**

- [Overview](https://github.com/dubey02/valkey-data-tiering/blob/dt-snapshot/design-docs/data-tiering/valkey-data-tiering-overview.md)
- [TSC alignment](https://github.com/dubey02/valkey-data-tiering/blob/dt-snapshot/design-docs/data-tiering/valkey-data-tiering-tsc-alignment.md)
- [Community alignment meeting](https://github.com/dubey02/valkey-data-tiering/blob/dt-snapshot/design-docs/data-tiering/valkey-data-tiering-community-alignment.md)
- [Discussion summary](https://github.com/dubey02/valkey-data-tiering/blob/dt-snapshot/design-docs/data-tiering/valkey-data-tiering-discussion-summary.md)

**Benchmarks**

- [Data tiering benchmark summary](https://github.com/dubey02/valkey-data-tiering/blob/dt-snapshot/design-docs/data-tiering/data-tiering-benchmark-summary.md)
- [FlashCache storage benchmark](https://github.com/dubey02/valkey-data-tiering/blob/dt-snapshot/design-docs/data-tiering/flashcache-benchmark-summary.md)
- [FlashCache vs RocksDB, raw libraries](https://github.com/dubey02/valkey-data-tiering/blob/dt-snapshot/design-docs/data-tiering/raw-storage-benchmark-flashcache-vs-rocksdb.md)

**Upstream**

- [valkey#83 Data tiering (community issue)](https://github.com/valkey-io/valkey/issues/83)
- [valkey#3296 Key-spilling prototype (Yandex Cloud)](https://github.com/valkey-io/valkey/pull/3296)
- [valkey#4460 Forkless save](https://github.com/valkey-io/valkey/pull/4460)
- [valkey#3853 Streaming compression for replication](https://github.com/valkey-io/valkey/pull/3853)

# Appendix A: Key Spilling Evidence

Both architectures were built and benchmarked on identical hardware with matched throttle settings.

|  | Values only (V1) | Key spilling |
| :---- | :---- | :---- |
| Key metadata | Memory, roughly 80 to 160 B per spilled key depending on key size | Leaves memory. Bloom filter and storage index keep a 16 B per key floor. |
| Lookup miss | Hashtable miss means the key does not exist | Ambiguous. A quarter to a third of reads took the bloom-miss path in our build. |
| SCAN, DBSIZE, RANDOMKEY, active expiry | Unchanged | Redesign, each must see keys held only in the storage engine |
| Lookup call sites | Unchanged | About 200 to audit |
| Throughput on target workloads (500 B to 5 KB values) | baseline | +6 to 23% |
| Throughput on metadata-heavy workloads | baseline | +35 to 44% |
| Irreclaimable DRAM | The key fraction of the data, about 20% for small keys, 21% on the production trace | Near zero, minus index |
| Cost cut vs all-DRAM on the production trace | 65% | higher, not measured end to end |

Rule of thumb: values only for small keys, uniform-ish access, fast local NVMe and a first release the community must trust. Key spilling when keys are large relative to values, access is skewed, or memory efficiency dominates. Everything built for values only (state machine, async IO, interface, throttle, eviction integration, persistence) is required by key spilling unchanged.

# Appendix B: Storage Engine Comparison

Raw library comparison, no Valkey, 200M keys, 16 B keys, 1 KB values, uniform access, one r7gd.4xlarge NVMe. RocksDB at 4 threads is the integration-realistic column, since that is the IO thread budget a server would grant.

Detailed result: [FlashCache vs RocksDB, raw libraries](https://github.com/dubey02/valkey-data-tiering/blob/dt-snapshot/design-docs/data-tiering/raw-storage-benchmark-flashcache-vs-rocksdb.md).

|  | FlashCache (1 thread) | RocksDB (4 threads) |
| :---- | :---- | :---- |
| Single read latency, p50 | 130 µs | 140 µs |
| 80:20 read:write, disk-served reads/s | 164K | 26K |
| 80:20, writes/s | 63K | 6.6K |
| 50:50, disk-served reads/s | 119K | 18K |
| 50:50, writes/s | 146K | 18K |
| Write amplification | 1.4 to 1.7x | up to 26x (33x at 80:20) |
| Pure read-only reads/s | 179K | 266K |
| CPU cores used | 0.9 | 0.9 to 1.1 |

RocksDB wins only the pure read column. Spilling is a write stream, so the mixed rows are the target. The reason is structural: LSM compaction saturates the device with its own traffic, and each in-flight RocksDB read holds a blocking thread. FlashCache drives the device from one thread with async IO.
