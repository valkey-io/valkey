# Copyright (c) Valkey Contributors
# All rights reserved.
# SPDX-License-Identifier: BSD-3-Clause

# Regenerate the Redis 8.8 stream fixtures using a disposable, empty Redis 8.8.x
# server. Redis 8.8 and later always save streams as RDB type 27
# (RDB_TYPE_STREAM_LISTPACKS_5), which adds a per-consumer-group "NACK zone" of
# pending entries that have no consumer owner (created with XNACK ... FORCE).
# Usage: tclsh tests/helpers/gen-redis88-streams.tcl HOST PORT MANIFEST_DIR
# The caller is responsible for copying the server's dump.rdb to
# tests/assets/redis-8.8-streams.rdb after this script runs SAVE.
source tests/support/valkey.tcl

if {[llength $argv] != 3} {
    error "Usage: gen-redis88-streams.tcl HOST PORT MANIFEST_DIR"
}
lassign $argv host port output
set r [valkey $host $port]
if {![string match "*redis_version:8.8.*\r\n*" [$r info server]]} {
    error "Fixture generation requires Redis 8.8.x"
}
if {[$r dbsize] != 0} {
    error "Fixture generation requires an empty database"
}
$r config set stream-node-max-entries 2

# "plain": entries, deletions, two groups, owned pending, claimed pending.
# No unowned entries, so Valkey imports it with no loss and full metadata
# equality holds.
for {set i 1} {$i <= 6} {incr i} {
    $r xadd plain $i-0 field $i
}
$r xadd plain 7-1 other "binary\x00\xff"
$r xdel plain 3-0
$r xgroup create plain first 0
$r xgroup create plain second 0
$r xreadgroup group first alice count 3 streams plain >
$r xreadgroup group first bob count 1 streams plain >
$r xack plain first 1-0
$r xclaim plain first bob 0 2-0 time 123456789 retrycount 7 justid
$r xdel plain 2-0
$r xgroup createconsumer plain second inactive

# "emptied": a stream drained to empty with adjusted counters.
$r xadd emptied 1-0 f v
$r xgroup create emptied group 0
$r xreadgroup group group consumer streams emptied >
$r xdel emptied 1-0
$r xsetid emptied 5-9 entriesadded 8 maxdeletedid 3-0

# "no-entries": a group and consumer on an empty stream.
$r xgroup create no-entries group 0 mkstream
$r xgroup createconsumer no-entries group inactive

# "nacked": the type-27 NACK zone. "owner" owns 1-1; 2-2 and 3-3 are forced
# into the group PEL with no consumer (the NACK zone); 4-4 stays undelivered.
# Valkey cannot represent unowned pending entries, so on import it assigns 2-2
# and 3-3 to the placeholder consumer __redis_nack_zone__ and keeps 1-1 owned
# by "owner".
$r xadd nacked 1-1 f a
$r xadd nacked 2-2 f b
$r xadd nacked 3-3 f c
$r xadd nacked 4-4 f d
$r xgroup create nacked g 0
$r xreadgroup group g owner count 1 streams nacked >
$r xnack nacked g SILENT IDS 1 2-2 FORCE
$r xnack nacked g SILENT IDS 1 3-3 FORCE

$r set sentinel after-streams

set expected {}
set dumps {}
foreach key {plain emptied no-entries nacked sentinel} {
    if {$key ne "sentinel"} {
        dict set expected $key [$r xinfo stream $key full count 0]
    }
    binary scan [$r dump $key] H* dump
    dict set dumps $key $dump
}
$r save
set fd [open [file join $output redis-8.8-streams.txt] w]
# Hex keeps binary stream values independent of the file's text encoding.
binary scan [list $expected $dumps] H* manifest
puts $fd $manifest
close $fd
$r close
puts "OK generated manifest for keys: plain emptied no-entries nacked sentinel"
