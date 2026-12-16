# Tests for aof-replication-alignment unified: a primary writes the replication
# stream to its AOF.

proc read_binary_file {path} {
    set fp [open $path rb]
    set data [read $fp]
    close $fp
    return $data
}

proc manifest_path_of {level} {
    return [dict get [srv $level config] dir]/appendonlydir/appendonly.aof.manifest
}

proc manifest_path {r} {
    return [lindex [$r config get dir] 1]/appendonlydir/appendonly.aof.manifest
}

# The INCR files of a server, as a list of {path kind}. The kind is r for a file with the
# replication stream, which has repl-aligned 1 in the manifest, and i for any other.
proc incr_files {r} {
    set manifest [manifest_path $r]
    set files {}
    foreach {_ name keys} [regexp -all -inline -line {^file (\S+) seq \d+ type i(.*)$} [read_binary_file $manifest]] {
        set kind [expr {[string match "* repl-aligned 1*" $keys] ? "r" : "i"}]
        lappend files [list [file dirname $manifest]/$name $kind]
    }
    return $files
}

proc incr_types {r} {
    return [lmap file [incr_files $r] {lindex $file 1}]
}

# Returns the replication stream in an INCR file. Each block must have an offset, and be
# the part of the stream that ends there. Sets 'end' to the last offset, and 'headers' to
# the header lines.
proc read_stream {path} {
    upvar 1 end end headers headers
    set data [read_binary_file $path]
    set headers {}
    set stream ""
    set end ""
    set pos 0
    while {$pos < [string length $data]} {
        if {![regexp -start $pos {\A#HDR:v1;len:(\d+);[^\r]*?reploff:(\d+);[^\r]*\r\n} $data header len reploff]} {
            fail "No block with an offset at byte $pos of $path"
        }
        incr pos [string length $header]
        append stream [string range $data $pos [expr {$pos + $len - 1}]]
        incr pos $len
        if {$end ne ""} {assert_equal [expr {$end + $len}] $reploff}
        set end $reploff
        lappend headers $header
    }
    return $stream
}

proc wait_for_alignment {r state} {
    wait_for_condition [expr {$::valgrind ? 500 : 100}] 50 {
        [status $r aof_replication_alignment_state] eq $state
    } else {
        fail "aof_replication_alignment_state is [status $r aof_replication_alignment_state], not $state"
    }
}

proc wait_for_no_rewrite {r} {
    wait_for_condition [expr {$::valgrind ? 500 : 100}] 50 {
        [status $r aof_rewrite_in_progress] == 0 && [status $r aof_rewrite_scheduled] == 0
    } else {
        fail "AOF rewrite didn't finish"
    }
}

# Starts an AOF rewrite that takes at least the given number of seconds.
proc start_slow_rewrite {r {seconds 2}} {
    $r debug populate 20 slow 10
    $r config set rdb-key-save-delay [expr {$seconds * 50000}]
    $r bgrewriteaof
    $r config set rdb-key-save-delay 0
    assert_equal 1 [status $r aof_rewrite_in_progress]
}

proc check_aof {r} {
    assert_match "*is valid*" [exec $::VALKEY_CHECK_AOF_BIN [manifest_path $r]]
}

set unified {
    appendonly yes appendfsync always aof-replication-alignment unified
    repl-ping-replica-period 3600 repl-diskless-sync-delay 0
}

foreach {integrity offload} {no no yes no no yes} {
    set tags {aof repl external:skip singledb:skip cluster:skip needs:debug}
    if {$offload} {lappend tags valgrind:skip}
    set overrides [concat $unified [list aof-integrity-check $integrity bio-aof-offload-enabled $offload aof-timestamp-enabled yes]]
    start_server [list tags $tags overrides $overrides] {
        test "Unified AOF has each byte that replicas get, integrity=$integrity offload=$offload" {
            set repl [attach_to_replication_stream]
            r set k v
            r publish ch msg
            r spublish ch msg
            r select 3
            r set large [string repeat x 100000]
            r multi
            r incr n
            r publish ch msg
            r select 4
            r rpush l a b c
            r exec
            r eval {redis.call('lpop', KEYS[1]); redis.call('publish', 'ch', 'msg')} 1 l
            r set volatile v px 1
            wait_for_condition 50 10 {[r dbsize] == 1} else {fail "Key didn't expire"}
            r wait 1 1
            wait_for_condition 50 100 {
                [s aof_buffer_length] == 0 && [s aof_offload_flush_in_flight_ms] == 0
            } else {
                fail "AOF wasn't written"
            }

            assert_equal unified [s aof_replication_alignment_state]
            assert_equal r [incr_types r]
            set stream [read_stream [lindex [incr_files r] 0 0]]
            assert_equal [s master_repl_offset] $end
            assert_equal $end [string length $stream]
            assert {[read $repl $end] eq $stream}
            close_replication_stream $repl

            # The timestamp is in the header, because it isn't part of the stream.
            assert_match "*;ts:*" [lindex $headers 0]
            check_aof r
        }
    }
}

tags {aof repl external:skip singledb:skip cluster:skip needs:debug} {
    start_server [list overrides $unified keep_persistence true] {
        start_server {overrides {appendonly no}} {
            set primary [srv -1 client]
            set replica [srv 0 client]
            $replica replicaof [srv -1 host] [srv -1 port]
            wait_for_sync $replica

            test "Replicas partially resync after a unified primary restarted" {
                foreach run {write idle crash} {
                    if {$run ne "idle"} {
                        $primary incr n
                        $primary publish ch msg
                    }
                    # If the replica has more to acknowledge, a shutdown adds a GETACK to the stream.
                    wait_for_condition 50 100 {
                        [string match "*,offset=[status $primary master_repl_offset],*" [status $primary slave0]]
                    } else {
                        fail "Replica didn't acknowledge the stream"
                    }
                    if {$run eq "crash"} {exec kill -9 [srv -1 pid]}
                    restart_server -1 true false
                    set primary [srv -1 client]
                    wait_for_sync $replica
                    assert_equal 0 [s -1 sync_full]
                    assert_equal 1 [s -1 sync_partial_ok]
                    assert_equal [$primary debug digest] [$replica debug digest]
                }
                # The stream goes on in the same file.
                assert_equal r [incr_types $primary]
                read_stream [lindex [incr_files $primary] 0 0]
                check_aof $primary
            }

            test "Loading a unified AOF doesn't publish messages" {
                $primary multi
                $primary set k v
                $primary publish ch old
                $primary spublish ch old
                $primary exec
                set rd [valkey_deferring_client -1]
                $rd subscribe ch
                $rd read
                $rd ssubscribe ch
                $rd read
                $primary debug loadaof
                assert_equal v [$primary get k]
                $primary publish ch new
                assert_equal {message ch new} [$rd read]
                $primary spublish ch new
                assert_equal {smessage ch new} [$rd read]
                $rd close
            }

            test "Unified mode selects the DB again in a new INCR file" {
                $primary select 3
                $primary set before 1
                $primary bgrewriteaof
                waitForBgrewriteaof $primary
                $primary set after 1
                wait_for_ofs_sync $primary $replica
                assert_equal r [incr_types $primary]
                read_stream [lindex [incr_files $primary] 0 0]

                set digest [$primary debug digest]
                assert_equal $digest [$replica debug digest]
                $primary debug loadaof
                assert_equal $digest [$primary debug digest]
            }
        }
    }

    start_server [list overrides $unified keep_persistence true] {
        test "A unified primary without new writes records its replication ID at shutdown" {
            r set k v
            restart_server 0 true false
            set replid [s master_replid]
            set offset [s master_repl_offset]
            restart_server 0 true false
            assert_equal $replid [s master_replid2]
            assert_equal [expr {$offset + 1}] [s second_repl_offset]
            # A SELECT, as with offset, wouldn't be part of the stream.
            read_stream [lindex [incr_files r] 0 0]
            assert_match "*#HDR:v1;len:0;replid:$replid;*" $headers
        }
    }

    # An AOF-only or a replica-only write can't be in both.
    foreach {target full} {REPL_AOF 1 REPL_REPLICA 1} {
        start_server [list overrides [concat $unified {aof-timestamp-enabled yes}] keep_persistence true] {
            start_server {overrides {appendonly no}} {
                set primary [srv -1 client]
                set replica [srv 0 client]
                $replica replicaof [srv -1 host] [srv -1 port]
                wait_for_sync $replica

                test "A $target write suspends unified mode until a rewrite" {
                    $primary select 3
                    $primary set k 1
                    # A new timestamp is due for the transaction below.
                    after 1100
                    $primary eval "
                        redis.call('set', KEYS\[1\], 2)
                        server.set_repl(server.$target)
                        redis.call('set', KEYS\[2\], 1)
                    " 2 k $target
                    assert_equal suspended [s -1 aof_replication_alignment_state]
                    $primary incr k
                    wait_for_ofs_sync $primary $replica
                    # What was in the AOF buffer already gets its timestamp.
                    assert_match "*#TS:*\r\n\$5\r\nMULTI\r\n*" [read_binary_file [lindex [incr_files $primary] 0 0]]

                    # The AOF has no offset after this write, so the replica needs a full sync.
                    restart_server -1 true false
                    set primary [srv -1 client]
                    wait_for_sync $replica
                    assert_equal 1 [s -1 sync_full]
                    $primary select 3
                    assert_equal 3 [$primary get k]
                    assert_equal [expr {$target eq "REPL_AOF"}] [$primary exists $target]
                    assert_equal [$primary debug digest] [$replica debug digest]
                }

                test "Unified mode resumes after the rewrite that follows a $target write" {
                    $primary eval "server.set_repl(server.$target); redis.call('set', KEYS\[1\], 1)" 1 $target
                    assert_equal suspended [s -1 aof_replication_alignment_state]
                    start_slow_rewrite $primary
                    $primary set during 1
                    assert_equal suspended [s -1 aof_replication_alignment_state]
                    wait_for_alignment $primary unified
                    assert_equal 1 [s -1 aof_rewrites]
                    $primary set after 1
                    wait_for_ofs_sync $primary $replica
                    read_stream [lindex [incr_files $primary] end 0]
                    assert_equal [s -1 master_repl_offset] $end
                    set digest [$primary debug digest]

                    restart_server -1 true false
                    set primary [srv -1 client]
                    wait_for_sync $replica
                    assert_equal 0 [s -1 sync_full]
                    assert_equal 1 [s -1 sync_partial_ok]
                    assert_equal $digest [$primary debug digest]
                }
            }
        }
    }

    start_server [list overrides [concat $unified {repl-backlog-ttl 1}]] {
        test "Unified mode continues the replication history without a backlog" {
            assert_equal 0 [s repl_backlog_active]
            set replid [s master_replid]
            r set k v
            read_stream [lindex [incr_files r] 0 0]
            assert_equal [s master_repl_offset] $end

            set repl [attach_to_replication_stream]
            assert_equal 1 [s repl_backlog_active]
            assert_equal $replid [s master_replid]
            close_replication_stream $repl
            wait_for_condition 50 100 {[s repl_backlog_active] == 0} else {fail "Backlog wasn't freed"}
            assert_equal $replid [s master_replid]

            r bgrewriteaof
            waitForBgrewriteaof r
            assert_equal unified [s aof_replication_alignment_state]
            assert_equal $replid [s master_replid]
        }

        # Without a backlog, the offset doesn't grow with each write in the other modes.
        foreach {what end start} {
            "the option changed" {
                r config set aof-replication-alignment offset
            } {
                r config set aof-replication-alignment unified
            }
            "the AOF was disabled" {
                r config set appendonly no
            } {
                r config set appendonly yes
            }
            "an AOF-only write" {
                r eval {server.set_repl(server.REPL_AOF); redis.call('set', 'k', 'v')} 0
            } {
                r bgrewriteaof
            }
        } {
            test "A new replication history starts when unified mode ends and starts again: $what" {
                set replid [s master_replid]
                eval $end
                assert_not_equal unified [s aof_replication_alignment_state]
                assert_not_equal $replid [set replid [s master_replid]]
                r set k v
                eval $start
                wait_for_alignment r unified
                assert_not_equal $replid [s master_replid]
                assert_equal [string repeat 0 40] [s master_replid2]
                wait_for_no_rewrite r
            }
        }
    }

    start_server {overrides {appendonly yes aof-replication-alignment no} keep_persistence true} {
        test "Unified mode can be enabled without a rewrite" {
            r set a 1
            assert_equal no [s aof_replication_alignment_state]
            r config set aof-replication-alignment unified
            wait_for_alignment r unified
            r set b 1
            assert_equal {i r} [incr_types r]
            assert_equal 0 [s aof_rewrites]
        }

        test "Disabling unified mode replaces the files that were written in it" {
            r config set rdb-key-save-delay 10000000
            r config set aof-replication-alignment offset
            assert_not_equal unified [s aof_replication_alignment_state]
            # The first rewrite fails.
            wait_for_condition 50 100 {[s aof_rewrite_in_progress] == 1} else {fail "No rewrite"}
            r set c 1
            r config set rdb-key-save-delay 0
            exec kill -9 [get_child_pid 0]
            wait_for_condition 50 100 {[incr_types r] eq {i}} else {fail "Files weren't replaced"}
            wait_for_alignment r offset
        }

        test "Unified mode that is enabled during a rewrite starts after it" {
            start_slow_rewrite r
            r config set aof-replication-alignment unified
            r set d 1
            assert_equal offset [s aof_replication_alignment_state]
            assert_equal {i i} [incr_types r]
            wait_for_alignment r unified
            assert_equal {i r} [incr_types r]
            r set e 1
            r config rewrite
            restart_server 0 true false
            assert_equal {1 1 1 1 1} [r mget a b c d e]
            assert_equal unified [s aof_replication_alignment_state]
        }

        test "A restart without unified mode replaces its files" {
            exec sed -i.bak {s/^aof-replication-alignment .*/aof-replication-alignment no/} [srv 0 config_file]
            restart_server 0 true false
            wait_for_condition 50 100 {[incr_types r] eq {i}} else {fail "Files weren't replaced"}
            assert_equal {1 1 1 1 1} [r mget a b c d e]
        }
    }

    start_server [list overrides $unified keep_persistence true] {
        start_server [list overrides $unified keep_persistence true] {
            set A [srv -1 client]
            set B [srv 0 client]
            $B replicaof [srv -1 host] [srv -1 port]
            wait_for_sync $B
            wait_for_no_rewrite $B
            $A config resetstat
            $B config resetstat

            test "A role change starts and ends unified mode without a rewrite" {
                $A set k 1
                wait_for_ofs_sync $A $B
                assert_equal unified [status $A aof_replication_alignment_state]
                assert_equal offset [status $B aof_replication_alignment_state]

                $B replicaof no one
                $A replicaof [srv 0 host] [srv 0 port]
                wait_for_sync $A
                wait_for_alignment $B unified
                wait_for_alignment $A offset
                assert_equal 1 [status $B sync_partial_ok]
                assert_equal 0 [status $B sync_full]
                $B set k 2
                wait_for_ofs_sync $B $A
                assert_equal {r i} [incr_types $A]
                assert_equal {i r} [incr_types $B]
                read_stream [lindex [incr_files $B] end 0]
                assert_equal [status $B master_repl_offset] $end
                assert_equal 0 [status $A aof_rewrites]
                assert_equal 0 [status $B aof_rewrites]
            }

            test "A demoted primary partially resyncs after a restart" {
                $A config rewrite
                restart_server -1 true false
                set A [srv -1 client]
                wait_for_sync $A
                assert_equal 2 [status $B sync_partial_ok]
                assert_equal 0 [status $B sync_full]
                assert_equal 2 [$A get k]
            }

            test "A primary that is demoted during a rewrite partially resyncs after a restart" {
                start_slow_rewrite $B 60 ;# The restart below ends it.
                $B set k 3
                wait_for_ofs_sync $B $A
                $A replicaof no one
                $B replicaof [srv -1 host] [srv -1 port]
                wait_for_sync $B
                # The rewrite needs the current file, so what isn't the stream goes there too.
                set path [lindex [incr_files $B] end 0]
                set blocks [regexp -all {reploff:} [read_binary_file $path]]
                $A set k 4
                wait_for_ofs_sync $A $B
                assert_equal suspended [status $B aof_replication_alignment_state]
                assert_equal r [lindex [incr_types $B] end]
                assert_equal $blocks [regexp -all {reploff:} [read_binary_file $path]]
                $B config rewrite
                restart_server 0 true false
                set B [srv 0 client]
                wait_for_sync $B
                assert_equal 2 [status $A sync_partial_ok]
                assert_equal 0 [status $A sync_full]
                assert_equal 4 [$B get k]
                assert_equal [$A debug digest] [$B debug digest]
            }
        }
    }

    foreach integrity {no yes} {
        set overrides [concat $unified [list aof-timestamp-enabled yes aof-integrity-check $integrity]]
        start_server [list overrides $overrides keep_persistence true] {
            test "valkey-check-aof truncates a unified AOF to a timestamp, integrity=$integrity" {
                r set k 1
                after 1100
                r set k 2
                read_stream [lindex [incr_files r] 0 0]
                assert_equal 2 [regexp -all {;ts:\d+;} $headers]
                regexp {;ts:(\d+);} $headers _ ts
                exec kill -9 [srv 0 pid]
                set output [exec $::VALKEY_CHECK_AOF_BIN --truncate-to-timestamp $ts [manifest_path_of 0]]
                assert_match "*Successfully truncated*" $output
                restart_server 0 true false
                assert_equal 1 [r get k]

                # Only the last file can be truncated.
                r set k 3
                r replicaof 127.0.0.1 1
                wait_for_condition 50 100 {[incr_types r] eq {r i}} else {fail "No new INCR file"}
                exec kill -9 [srv 0 pid]
                catch {exec $::VALKEY_CHECK_AOF_BIN --truncate-to-timestamp $ts [manifest_path_of 0]} err
                assert_match "*because it is not the last file*" $err
            }
        }
    }
}
