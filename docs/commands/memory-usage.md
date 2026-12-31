The `MEMORY USAGE` command reports the number of bytes that a key and its value
require to be stored in RAM.

The reported usage is the total of memory allocations for data and
administrative overheads that a key and its value require.

For aggregate data types (lists, sets, hashes, path hashes, sorted sets, and
streams), the optional `SAMPLES` option can be provided, where `count` is the
number of samples. Sets, hashes, path hashes, and sorted sets sample elements.
Lists and streams sample internal nodes, each of which can hold many elements.
The samples are averaged to estimate the total size. By default, this option is
set to `5`. To sample everything, use `SAMPLES 0`. Module data types that
implement the `mem_usage2` callback receive `count`, with `SAMPLES 0` passed as
a very large value instead of `0`, and decide how to use it. The `SAMPLES` option has no effect on
strings, whose size is always measured exactly.

## Reply

One of the following:

* Integer: the memory usage in bytes.
* Null: if the key does not exist.

## Examples

With Valkey v7.2.4 64-bit and **jemalloc**, the empty string measures as follows:

```
> SET "" ""
OK
> MEMORY USAGE ""
(integer) 56
```

These bytes are pure overhead at the moment as no actual data is stored, and are
used for maintaining the internal data structures of the server (include internal allocator fragmentation). Longer keys and
values show asymptotically linear usage.

```
> SET foo bar
OK
> MEMORY USAGE foo
(integer) 56
> SET foo2 mybar
OK
> MEMORY USAGE foo2
(integer) 64
> SET foo3 0123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789
OK
> MEMORY USAGE foo3
(integer) 160
```
