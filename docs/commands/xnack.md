The `XNACK` command releases one or more stream messages to be immediately
reclaimed by another consumer in the consumer group. This avoids having to
wait for the `<min-idle-time>` of [XAUTOCLAIM](xautoclaim.md) to claim the
message from the pending entries list (PEL) if a consumer is not able to
handle it.

In addition to setting the delivery time of the message's PEL entry to 0,
`XNACK` provides several modes to control the delivery count:

- `SILENT`: decrements the delivery count, returning it to the value before it was claimed
- `FAIL`: does nothing, allowing the delivery count to tick up with each claim
- `FATAL`: sets the delivery count to the max value (`LLONG_MAX`)

While waiting to be reclaimed, the PEL entry has no consumer listed as owning
it. `XPENDING` reports the entry with an empty consumer name and an idle time
of -1. And, [XREADGROUP](xreadgroup.md) does not read the message, as it has
a PEL entry, unless the group cursor moves behind its ID via `XGROUP SETID`.
Thus, the message can only be reacquired with [XCLAIM](xclaim.md) or
[XAUTOCLAIM](xautoclaim.md).

There are also 2 internal options: `FORCE` and `RETRYCOUNT`. These mirror the
[XCLAIM](xclaim.md) options of the same names, but unlike [XCLAIM](xclaim.md)
these are not intended for use by clients. These options are necessary for AOF
and replication and make the command's effects explicit & not dependent on the
prior state of the PEL.

## Reply

Integer: This command returns the number of messages that were successfully
released. Message IDs that are not in the group's PEL are not counted, unless
they were created by `FORCE`. Note that a message can be in the PEL despite no
longer (or never) existing in the stream; such entries still count as released.

## Examples

Below, we create 2 messages, read & then `XNACK` them. These show in [XPENDING](xpending.md)
as not owned and can be immediately reclaimed with [XAUTOCLAIM](xautoclaim.md)
despite not meeting the `<min-idle-time>` of `999999999`.

```
127.0.0.1:6379> XADD mystream 1526569495631-0 message apple
"1526569495631-0"
127.0.0.1:6379> XADD mystream 1526569498956-0 message banana
"1526569498956-0"
127.0.0.1:6379> XGROUP CREATE mystream mygroup 0
OK
127.0.0.1:6379> XREADGROUP GROUP mygroup Alice COUNT 10 STREAMS mystream >
1) 1) "mystream"
   2) 1) 1) "1526569495631-0"
         2) 1) "message"
            2) "apple"
      2) 1) "1526569498956-0"
         2) 1) "message"
            2) "banana"
127.0.0.1:6379> XPENDING mystream mygroup - + 10
1) 1) "1526569495631-0"
   2) "Alice"
   3) (integer) 0
   4) (integer) 1
2) 1) "1526569498956-0"
   2) "Alice"
   3) (integer) 0
   4) (integer) 1
127.0.0.1:6379> XNACK mystream mygroup SILENT IDS 2 1526569495631-0 1526569498956-0
(integer) 2
127.0.0.1:6379> XPENDING mystream mygroup - + 10
1) 1) "1526569495631-0"
   2) ""
   3) (integer) -1
   4) (integer) 0
2) 1) "1526569498956-0"
   2) ""
   3) (integer) -1
   4) (integer) 0
127.0.0.1:6379> XAUTOCLAIM mystream mygroup Bob 999999999 0-0
1) "0-0"
2) 1) 1) "1526569495631-0"
      2) 1) "message"
         2) "apple"
   2) 1) "1526569498956-0"
      2) 1) "message"
         2) "banana"
3) (empty array)
```
