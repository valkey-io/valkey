# Copyright (c) Valkey Contributors
# All rights reserved.
# SPDX-License-Identifier: BSD-3-Clause

# These are actual Redis 8.6.0 SAVE and DUMP outputs, not Valkey streams with a
# patched type byte. See tests/helpers/gen-redis-streams.tcl for regeneration.
# Only fields implemented by both servers are compared; Redis IDMP state is
# deliberately discarded with a warning.
proc assert_redis_stream_metadata {key expected} {
    set actual [r xinfo stream $key full count 0]
    assert_equal [dict get $expected entries] [r xrange $key - +]
    foreach field {length radix-tree-keys last-generated-id max-deleted-entry-id entries-added recorded-first-entry-id entries} {
        assert_equal [dict get $expected $field] [dict get $actual $field]
    }
    set groups [dict get $actual groups]
    assert_equal [llength [dict get $expected groups]] [llength $groups]
    foreach want [dict get $expected groups] got $groups {
        foreach field {name last-delivered-id entries-read lag pel-count pending} {
            assert_equal [dict get $want $field] [dict get $got $field]
        }
        set consumers [dict get $got consumers]
        assert_equal [llength [dict get $want consumers]] [llength $consumers]
        foreach wc [dict get $want consumers] gc $consumers {
            foreach field {name seen-time active-time pel-count pending} {
                assert_equal [dict get $wc $field] [dict get $gc $field]
            }
        }
    }
}

# Load the fixture manifests once, at the top level, so every tagged block can
# read them even when another block is filtered out by --tags (for example a
# bare "--tags repl" run must still see $dumps / $dumps88).
lassign [binary format H* [string trim [read_binary_file tests/assets/redis-8.6-streams.txt]]] expected dumps
lassign [binary format H* [string trim [read_binary_file tests/assets/redis-8.8-streams.txt]]] expected88 dumps88

tags {"rdb stream external:skip"} {
    set path [tmpdir redis-rdb-streams]
    file copy tests/assets/redis-8.6-streams.rdb [file join $path dump.rdb]

    start_server [list overrides [list dir $path rdb-version-check relaxed] keep_persistence true] {
        r select 0
        test {Redis RDB 13 stream entries, groups, consumers and pending metadata survive import} {
            dict for {key info} $expected {
                assert_redis_stream_metadata $key $info
            }
            assert_equal 6 [r dbsize]
            binary scan [r dump idmp] c type
            assert_equal 21 $type
            assert_equal after-streams [r get sentinel]
            assert_equal 2 [count_log_message 0 "Discarding Redis stream IDMP state"]
            verify_log_message 0 "*discarded 2 Redis stream IDMP states*" 0
        }

        test {Imported Redis streams remain writable and persist in Valkey format} {
            assert_equal 1 [r xack plain first 2-0]
            assert_equal 8-0 [r xadd plain 8-0 f appended]
            set info [r xinfo stream plain full count 0]
            r save
            r debug reload
            assert_redis_stream_metadata plain $info
            assert_equal after-streams [r get sentinel]
        } {} {needs:debug}
    }

    start_server {overrides {rdb-version-check relaxed}} {
        test {RESTORE imports Redis 8.6 type-26 streams} {
            dict for {key hex} $dumps {
                assert_equal OK [r restore $key 0 [binary format H* $hex]]
                assert_redis_stream_metadata $key [dict get $expected $key]
            }
            verify_log_message 0 "*Discarding Redis stream IDMP state*" 0
        }

        test {RESTORE does not warn for streams without IDMP state} {
            set warnings [count_log_message 0 "Discarding Redis stream IDMP state"]
            r restore plain 0 [binary format H* [dict get $dumps plain]] replace
            assert_equal $warnings [count_log_message 0 "Discarding Redis stream IDMP state"]
        }

        test {RESTORE warns when non-default IDMP configuration is discarded without producer entries} {
            set warnings [count_log_message 0 "Discarding Redis stream IDMP state"]
            assert_equal OK [r restore idmp-custom 0 [binary format H* [dict get $dumps idmp-custom]] replace]
            assert_equal [expr {$warnings + 1}] [count_log_message 0 "Discarding Redis stream IDMP state"]
        }

        test {RESTORE does not warn when rejecting trailing data after an IDMP trailer} {
            set warnings [count_log_message 0 "Discarding Redis stream IDMP state"]
            test_defer [list r debug set-skip-checksum-validation 0]
            r debug set-skip-checksum-validation 1
            set dump [binary format H* [dict get $dumps idmp-custom]]
            set body [string range $dump 0 end-10]
            set footer [string range $dump end-9 end]
            assert_error "*Bad data format*" {r restore invalid 0 "$body\x00$footer"}
            assert_equal 0 [r exists invalid]
            assert_equal $warnings [count_log_message 0 "Discarding Redis stream IDMP state"]
        } {} {needs:debug}

        test {Strict mode still rejects Redis RDB 13 DUMP payloads} {
            test_config_set r rdb-version-check strict
            assert_error "*DUMP payload version or checksum are wrong*" {
                r restore rejected 0 [binary format H* [dict get $dumps plain]]
            }
        }

        test {IDMP string allocation failures are read errors, not corruption} {
            test_config_set r loglevel verbose
            test_defer [list r debug set-skip-checksum-validation 0]
            r debug set-skip-checksum-validation 1
            set dump [binary format H* [dict get $dumps no-entries]]
            set prefix [string range $dump 0 end-17]
            set footer [string range $dump end-9 end]
            set trailer [binary format H* 406440640181fffffffffffffff0]
            set read_errors [count_log_message 0 "Redis stream IDMP metadata loading failed"]
            assert_error "*Bad data format*" {r restore oom 0 "$prefix$trailer$footer"}
            assert_equal [expr {$read_errors + 1}] \
                [count_log_message 0 "Redis stream IDMP metadata loading failed"]
        } {} {needs:debug}

        test {Truncated Redis stream IDMP trailers fail without replacing an existing key} {
            r set protected value
            test_defer [list r debug set-skip-checksum-validation 0]
            r debug set-skip-checksum-validation 1
            # Retain the Redis version/footer but truncate at every position
            # in the type-26 object, including both final counters.
            set dump [binary format H* [dict get $dumps idmp]]
            set body [string range $dump 0 end-10]
            set footer [string range $dump end-9 end]
            for {set len 1} {$len < [string length $body]} {incr len} {
                set truncated "[string range $body 0 [expr {$len - 1}]]$footer"
                assert_error "*Bad data format*" {r restore protected 0 $truncated replace}
                assert_equal value [r get protected]
            }
        } {} {needs:debug}

        test {Redis IDMP metadata validates integer encodings, counts and payload boundaries} {
            test_defer [list r debug set-skip-checksum-validation 0]
            r debug set-skip-checksum-validation 1
            set dump [binary format H* [dict get $dumps no-entries]]
            # The fixture ends with duration=100, maxsize=100, zero producers,
            # zero added/duplicate counters (7 bytes), then the 10-byte footer.
            set prefix [string range $dump 0 end-17]
            set footer [string range $dump end-9 end]
            r set protected value
            foreach trailer {
                004064000000
                80000151814064000000
                406400000000
                40646711000000
                40644064c00000
                4064406481ffffffffffffffff
                4064406401017081ffffffffffffffff
                4064406400000000
            } {
                set corrupt "$prefix[binary format H* $trailer]$footer"
                assert_error "*Bad data format*" {r restore protected 0 $corrupt replace}
                assert_equal value [r get protected]
            }

            # Full-width counters are legal uint64_t values, not RDB_LENERR.
            set warnings [count_log_message 0 "Discarding Redis stream IDMP state"]
            set trailer [binary format H* 406440640081ffffffffffffffff81ffffffffffffffff]
            assert_equal OK [r restore history 0 "$prefix$trailer$footer"]
            assert_redis_stream_metadata history [dict get $expected no-entries]
            assert_equal [expr {$warnings + 1}] [count_log_message 0 "Discarding Redis stream IDMP state"]

            # Producer and IID strings may use RDB integer encoding.
            set warnings [count_log_message 0 "Discarding Redis stream IDMP state"]
            set trailer [binary format H* 4064406401c02a01c00701020000]
            assert_equal OK [r restore integer-ids 0 "$prefix$trailer$footer"]
            assert_equal [expr {$warnings + 1}] [count_log_message 0 "Discarding Redis stream IDMP state"]

            # Do not interpret Valkey type 26 as a Redis stream.
            set native_footer "[binary format cc 81 0][string repeat \x00 8]"
            assert_error "*Bad data format*" {r restore protected 0 "$prefix$trailer$native_footer" replace}
            assert_equal value [r get protected]

            # Do not reinterpret conflicting Redis hash types as Valkey hashes
            # or Path Hashes when loading a foreign dump.
            foreach type {22 23} {
                set foreign "[binary format c $type][string range $dump 1 end]"
                assert_error "*Unsupported foreign data type*" {r restore protected 0 $foreign replace}
                assert_equal value [r get protected]
            }
        } {} {needs:debug}

        test {RESTORE rejects Redis type 26 in RDB version 12} {
            test_defer [list r debug set-skip-checksum-validation 0]
            r debug set-skip-checksum-validation 1
            set dump [binary format H* [dict get $dumps idmp]]
            set body [string range $dump 0 end-10]
            set footer "[binary format cc 12 0][string repeat \x00 8]"
            assert_error "*Bad data format*" {r restore version12 0 "$body$footer"}
            assert_equal 0 [r exists version12]
        } {} {needs:debug}

        test {RESTORE rejects the Redis type-26 layout outside RDB version 13} {
            test_defer [list r debug set-skip-checksum-validation 0]
            r debug set-skip-checksum-validation 1
            set dump [binary format H* [dict get $dumps idmp]]
            # Redis only ever wrote type 26 at RDB version 13 (Redis 8.6). From
            # 8.8 (RDB 14) on, streams are type 27, so a type-26 body under any
            # other foreign version cannot occur and must be rejected.
            foreach version {12 14 15 17} {
                set key "idmp-v$version"
                set footer "[binary format cc $version 0][string repeat \x00 8]"
                assert_error "*Bad data format*" {r restore $key 0 "[string range $dump 0 end-10]$footer"}
                assert_equal 0 [r exists $key]
            }
        } {} {needs:debug}
    }

    test {valkey-check-rdb understands Redis RDB 13 streams} {
        set result [exec $::VALKEY_CHECK_RDB_BIN tests/assets/redis-8.6-streams.rdb]
        assert_match "*RDB looks OK, but loading requires config 'rdb-version-check relaxed'*" $result
    }

    test {valkey-check-rdb rejects the type-26 layout under a later Redis version} {
        set data [read_binary_file tests/assets/redis-8.6-streams.rdb]
        set filename [tmpfile type26-wrong-version.rdb]
        foreach version {14 15 17} {
            # A later header over a type-26 body cannot be produced by a real
            # Redis (8.8+ uses type 27), so the checker must flag type 26 as
            # unknown at that version rather than accept it.
            write_binary_file $filename "REDIS[format %04d $version][string range $data 9 end-8][string repeat \x00 8]"
            assert_equal 1 [catch {exec $::VALKEY_CHECK_RDB_BIN $filename} result]
            assert_match "*Unknown object type 26 in RDB file with foreign version $version*" $result
        }
    }

    test {Redis stream type 26 is rejected outside the foreign RDB namespace} {
        set data [read_binary_file tests/assets/redis-8.6-streams.rdb]
        set filename [tmpfile foreign-stream-type.rdb]
        foreach header {REDIS0011 VALKEY013 VALKEY081} {
            write_binary_file $filename "$header[string range $data 9 end]"
            assert_equal 1 [catch {exec $::VALKEY_CHECK_RDB_BIN $filename} result]
            assert_match "*Invalid object type: 26*" $result
        }
        write_binary_file $filename "REDIS0012[string range $data 9 end]"
        assert_equal 1 [catch {exec $::VALKEY_CHECK_RDB_BIN $filename} result]
        assert_match "*Unknown object type 26 in RDB file with foreign version 12*" $result
    }

}

# Redis 8.8+ saves streams as RDB type 27 (RDB_TYPE_STREAM_LISTPACKS_5). These
# fixtures are genuine Redis 8.8.4 SAVE/DUMP outputs. Type 27 adds a per-group
# NACK zone of pending entries with no consumer owner; Valkey has no such state,
# so on import those entries are assigned to a placeholder consumer
# (__redis_nack_zone__). They stay pending and claimable, so a message returned
# for redelivery is not silently acknowledged.

# The "nacked" fixture's pending entries after import: 1-1 is still owned by
# "owner" with its delivery count, and the unowned 2-2 and 3-3 belong to the
# placeholder with Redis' delivery count of 0.
proc assert_nacked_pending {pending} {
    assert_equal 3 [llength $pending]
    assert_equal {1-1 owner} [lrange [lindex $pending 0] 0 1]
    assert_equal 1 [lindex $pending 0 3]
    foreach i {1 2} id {2-2 3-3} {
        assert_equal [list $id __redis_nack_zone__] [lrange [lindex $pending $i] 0 1]
        assert_equal 0 [lindex $pending $i 3]
    }
}

tags {"rdb stream external:skip"} {
    set path88 [tmpdir redis-rdb-streams-88]
    file copy tests/assets/redis-8.8-streams.rdb [file join $path88 dump.rdb]

    start_server [list overrides [list dir $path88 rdb-version-check relaxed] keep_persistence true] {
        r select 0
        test {Redis RDB 14 type-27 streams import with full metadata fidelity} {
            foreach key {plain emptied no-entries} {
                assert_redis_stream_metadata $key [dict get $expected88 $key]
            }
            assert_equal 5 [r dbsize]
            assert_equal after-streams [r get sentinel]
            # An imported type-27 stream is stored in native Valkey form (type 21).
            binary scan [r dump plain] c type
            assert_equal 21 $type
        }

        test {Type-27 NACK zone is assigned to a placeholder consumer on import} {
            # "nacked": owner owns 1-1; 2-2 and 3-3 were unowned (XNACK FORCE);
            # 4-4 was never delivered. All four entries survive, and the two
            # unowned pending entries stay pending under the placeholder.
            assert_equal [dict get $expected88 nacked entries] [r xrange nacked - +]
            assert_nacked_pending [r xpending nacked g - + 10]
            set consumers [r xinfo consumers nacked g]
            assert_equal 2 [llength $consumers]
            assert_equal {name __redis_nack_zone__ pending 2} [lrange [lindex $consumers 0] 0 3]
            # One per-key warning plus the end-of-load summary both match.
            assert_equal 2 [count_log_message 0 "unowned pending entries"]
            verify_log_message 0 "*assigned unowned pending entries to placeholder consumer '__redis_nack_zone__' in 1 Redis streams*" 0
        }

        test {Imported type-27 streams remain writable and persist in Valkey format} {
            assert_equal 5-0 [r xadd nacked 5-0 f appended]
            r save
            r debug reload
            assert_equal 5 [r xlen nacked]
            assert_nacked_pending [r xpending nacked g - + 10]
            assert_equal after-streams [r get sentinel]
        } {} {needs:debug}

        test {Imported NACK zone entries can be claimed with XAUTOCLAIM} {
            # The placeholder's entries carry Redis' zero delivery time, so any
            # min-idle-time claims them; their delivery count then becomes 1.
            set claimed [r xautoclaim nacked g worker 0 2-2 count 2]
            assert_equal {2-2 3-3} [list [lindex $claimed 1 0 0] [lindex $claimed 1 1 0]]
            set pending [r xpending nacked g - + 10]
            foreach i {1 2} id {2-2 3-3} {
                assert_equal [list $id worker] [lrange [lindex $pending $i] 0 1]
                assert_equal 1 [lindex $pending $i 3]
            }
        }
    }

    start_server {overrides {rdb-version-check relaxed}} {
        test {RESTORE imports Redis 8.8 type-27 streams with full fidelity} {
            foreach key {plain emptied no-entries} {
                assert_equal OK [r restore $key 0 [binary format H* [dict get $dumps88 $key]]]
                assert_redis_stream_metadata $key [dict get $expected88 $key]
            }
            binary scan [r dump plain] c type
            assert_equal 21 $type
        }

        test {RESTORE of a type-27 stream assigns the NACK zone and warns} {
            set warnings [count_log_message 0 "unowned pending entries"]
            assert_equal OK [r restore nacked 0 [binary format H* [dict get $dumps88 nacked]]]
            assert_equal [dict get $expected88 nacked entries] [r xrange nacked - +]
            assert_nacked_pending [r xpending nacked g - + 10]
            assert_equal [expr {$warnings + 1}] [count_log_message 0 "unowned pending entries"]
        }

        test {NACK zone placeholder does not reuse an imported consumer with its name} {
            # Rename the "nacked" fixture's consumer "owner" (length-prefixed
            # in the payload) to the placeholder name. This breaks the DUMP
            # checksum, so skip checksum validation for this RESTORE.
            set hex [dict get $dumps88 nacked]
            binary scan __redis_nack_zone__ H* name_hex
            set patched [string map [list 056f776e6572 13$name_hex] $hex]
            assert_equal [expr {[string length $hex] + 28}] [string length $patched]
            r debug set-skip-checksum-validation 1
            assert_equal OK [r restore nacked-taken 0 [binary format H* $patched]]
            r debug set-skip-checksum-validation 0

            # The imported consumer keeps only its own entry; the unowned
            # entries go to a fresh, suffixed placeholder.
            set pending [r xpending nacked-taken g - + 10]
            assert_equal {1-1 __redis_nack_zone__} [lrange [lindex $pending 0] 0 1]
            assert_equal {2-2 __redis_nack_zone__-1} [lrange [lindex $pending 1] 0 1]
            assert_equal {3-3 __redis_nack_zone__-1} [lrange [lindex $pending 2] 0 1]

            # Retiring the imported consumer must not drop the unowned entries.
            assert_equal 1 [r xgroup delconsumer nacked-taken g __redis_nack_zone__]
            set pending [r xpending nacked-taken g - + 10]
            assert_equal 2 [llength $pending]
            assert_equal {2-2 __redis_nack_zone__-1} [lrange [lindex $pending 0] 0 1]
            assert_equal {3-3 __redis_nack_zone__-1} [lrange [lindex $pending 1] 0 1]
        } {} {needs:debug}

        test {RESTORE does not warn for a type-27 stream without a NACK zone} {
            set warnings [count_log_message 0 "unowned pending entries"]
            r restore plain 0 [binary format H* [dict get $dumps88 plain]] replace
            assert_equal $warnings [count_log_message 0 "unowned pending entries"]
        }

        test {Strict mode rejects Redis type-27 DUMP payloads} {
            test_config_set r rdb-version-check strict
            assert_error "*DUMP payload version or checksum are wrong*" {
                r restore rejected 0 [binary format H* [dict get $dumps88 plain]]
            }
        }

        test {RESTORE rejects Redis type 27 in RDB version 13} {
            test_defer [list r debug set-skip-checksum-validation 0]
            r debug set-skip-checksum-validation 1
            # Type 27 did not exist at RDB 13 (Redis 8.6), so reject it there.
            set dump [binary format H* [dict get $dumps88 plain]]
            set footer "[binary format cc 13 0][string repeat \x00 8]"
            assert_error "*Bad data format*" {r restore v27-13 0 "[string range $dump 0 end-10]$footer"}
            assert_equal 0 [r exists v27-13]
        } {} {needs:debug}
    }

    test {valkey-check-rdb labels Redis RDB 14 type-27 streams} {
        set result [exec $::VALKEY_CHECK_RDB_BIN tests/assets/redis-8.8-streams.rdb]
        assert_match "*RDB looks OK, but loading requires config 'rdb-version-check relaxed'*" $result
    }

    test {Redis stream type 27 is rejected outside the foreign RDB namespace} {
        set data [read_binary_file tests/assets/redis-8.8-streams.rdb]
        set filename [tmpfile foreign-stream27-type.rdb]
        # Under a Valkey magic, 27 is an unassigned Valkey type, not a stream.
        write_binary_file $filename "VALKEY081[string range $data 9 end]"
        assert_equal 1 [catch {exec $::VALKEY_CHECK_RDB_BIN $filename} result]
        assert_match "*Invalid object type: 27*" $result
        # Under RDB 13 (Redis 8.6), type 27 did not exist yet.
        write_binary_file $filename "REDIS0013[string range $data 9 end]"
        assert_equal 1 [catch {exec $::VALKEY_CHECK_RDB_BIN $filename} result]
        assert_match "*Unknown object type 27 in RDB file with foreign version 13*" $result
    }
}

# Full syncs run much slower under valgrind.
set sync_retries [expr {$::valgrind ? 500 : 100}]

tags {"repl external:skip"} {
    start_server {overrides {appendonly yes aof-use-rdb-preamble no save "" rdb-version-check relaxed}} {
        set primary [srv 0 client]
        set primary_host [srv 0 host]
        set primary_port [srv 0 port]

        start_server {overrides {rdb-version-check strict}} {
            set replica [srv 0 client]
            test {RESTORE propagates native stream payloads to strict replicas and AOF} {
                $replica replicaof $primary_host $primary_port
                wait_for_sync $replica 1000 50

                set dump [binary format H* [dict get $dumps idmp]]
                assert_equal OK [$primary restore imported 0 $dump]
                wait_for_condition $sync_retries 50 {
                    [$replica exists imported] &&
                    [status $replica master_link_status] eq {up}
                } else {
                    fail "Strict replica did not receive imported stream: [$replica info replication]"
                }
                binary scan [$replica dump imported] c type
                assert_equal 21 $type

                $primary config set rdb-version-check strict
                $primary config rewrite
                restart_server -1 true false
                set primary [srv -1 client]
                assert_equal 1 [$primary exists imported]
                binary scan [$primary dump imported] c type
                assert_equal 21 $type
            }
        }
    }
}

tags {"repl external:skip tls:skip"} {
    start_server {overrides {save {} rdb-version-check relaxed repl-diskless-load swapdb}} {
        test {Replica survives an IDMP string allocation failure} {
            set complete [read_binary_file tests/assets/redis-8.6-idmp.rdb]
            set config [string first "\x40\x64\x40\x64\x01" $complete]
            assert {$config >= 0}
            set length_offset [expr {$config + 5}]
            # Plain concatenation keeps this compatible with Tcl 8.5 (no "string cat").
            set allocation_failure [string range $complete 0 [expr {$length_offset - 1}]]
            append allocation_failure [binary format H* 81fffffffffffffff0]
            append allocation_failure [string range $complete [expr {$length_offset + 1}] end]
            set malformed_file [tmpfile idmp-allocation-failure]
            write_binary_file $malformed_file $allocation_failure

            set port [find_available_port $::baseport $::portcount]
            set pid [exec [info nameofexecutable] tests/helpers/fake_primary.tcl \
                         $port $malformed_file [string length $allocation_failure] &]
            test_defer [list catch [list exec kill $pid]]
            wait_for_condition 50 50 {
                [ping_server 127.0.0.1 $port]
            } else {
                fail "Failed to start fake primary for IDMP allocation failure"
            }

            set replica [srv 0 client]
            $replica replicaof 127.0.0.1 $port
            wait_for_condition $sync_retries 50 {
                [string match {*assuming connection error*} [exec cat [srv 0 stdout]]]
            } else {
                fail "IDMP allocation failure did not report a recoverable read error: [exec cat [srv 0 stdout]]"
            }
            assert_equal PONG [$replica ping]
            $replica replicaof no one
        }

        test {Replica survives IDMP trailer disconnect and accepts a later full sync} {
            set complete [read_binary_file tests/assets/redis-8.6-idmp.rdb]
            # The single-stream fixture ends with the IDMP producer counters,
            # followed by the RDB EOF marker and checksum. Drop the final
            # counter and footer while still announcing the complete size.
            set partial [string range $complete 0 end-11]
            set partial_file [tmpfile truncated-idmp-rdb]
            write_binary_file $partial_file $partial

            set port [find_available_port $::baseport $::portcount]
            set pid [exec [info nameofexecutable] tests/helpers/fake_primary.tcl \
                         $port $partial_file [string length $complete] &]
            test_defer [list catch [list exec kill $pid]]
            wait_for_condition 50 50 {
                [ping_server 127.0.0.1 $port]
            } else {
                fail "Failed to start fake primary for interrupted full sync"
            }

            set replica [srv 0 client]
            $replica select 0
            set loglines [count_log_lines 0]
            $replica replicaof 127.0.0.1 $port
            wait_for_log_messages 0 {"*Redis stream IDMP metadata loading failed*"} $loglines $sync_retries 50
            assert_equal PONG [$replica ping]
            catch {exec kill $pid}

            $replica replicaof no one
            set port [find_available_port $::baseport $::portcount]
            set pid [exec [info nameofexecutable] tests/helpers/fake_primary.tcl \
                         $port tests/assets/redis-8.6-idmp.rdb \
                         [string length $complete] &]
            test_defer [list catch [list exec kill $pid]]
            wait_for_condition 50 50 {
                [ping_server 127.0.0.1 $port]
            } else {
                fail "Failed to start fake primary for retry full sync"
            }
            $replica replicaof 127.0.0.1 $port
            wait_for_condition $sync_retries 50 {
                [$replica dbsize] == 1
            } else {
                fail "Replica did not load the complete Redis stream after retry (dbsize=[$replica dbsize], keys=[$replica keys *]): [exec cat [srv 0 stdout]]"
            }
            assert_equal 1 [$replica exists interrupted]
            assert_equal 1 [$replica xlen interrupted]
            assert_equal {f v} [lindex [$replica xrange interrupted - +] 0 1]
            assert_equal PONG [$replica ping]
        }
    }
}
