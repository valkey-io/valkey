# Tests for primary-only AOF replication alignment (aof-replication-alignment yes).

proc manifest_path_of {level} {
    return [dict get [srv $level config] dir]/appendonlydir/appendonly.aof.manifest
}

# Returns list of {path kind has_repl repl_id repl_offset repl_stream_db} for INCR files.
# kind is 'r' if repl-aligned 1 is set, else 'i'.
proc incr_entries {r} {
    set manifest [aof_manifest_path $r]
    set entries {}
    foreach {_ name keys} [regexp -all -inline -line {^file (\S+) seq \d+ type i(.*)$} [read_binary_file $manifest]] {
        set kind [expr {[string match "* repl-aligned 1*" $keys] ? "r" : "i"}]
        set has_repl [regexp {repl-id (\S+) repl-offset (\d+)} $keys _ rid roff]
        if {!$has_repl} {
            set rid ""
            set roff -1
        }
        set rdb -1
        regexp {repl-stream-db (\d+)} $keys _ rdb
        lappend entries [list [file dirname $manifest]/$name $kind $has_repl $rid $roff $rdb]
    }
    return $entries
}

proc incr_types {r} {
    return [lmap e [incr_entries $r] {lindex $e 1}]
}

# Advances `pos` past one RESP array of bulk strings without stripping `#`
# lines embedded inside bulk payloads.
proc skip_resp_command {data pos total path} {
    if {[string index $data $pos] ne "*"} {
        fail "Expected RESP array at byte $pos of $path"
    }
    set crlf [string first "\r\n" $data $pos]
    if {$crlf < 0} {fail "Unterminated array header at byte $pos of $path"}
    set argc [string range $data [expr {$pos + 1}] [expr {$crlf - 1}]]
    if {![string is integer -strict $argc] || $argc < 0} {
        fail "Invalid array length '$argc' at byte $pos of $path"
    }
    set pos [expr {$crlf + 2}]
    for {set i 0} {$i < $argc} {incr i} {
        if {$pos >= $total || [string index $data $pos] ne "\$"} {
            fail "Expected bulk string at byte $pos of $path"
        }
        set crlf [string first "\r\n" $data $pos]
        if {$crlf < 0} {fail "Unterminated bulk header at byte $pos of $path"}
        set blen [string range $data [expr {$pos + 1}] [expr {$crlf - 1}]]
        if {![string is integer -strict $blen] || $blen < 0} {
            fail "Invalid bulk length '$blen' at byte $pos of $path"
        }
        set pos [expr {$crlf + 2 + $blen}]
        if {$pos + 1 >= $total || [string range $data $pos [expr {$pos + 1}]] ne "\r\n"} {
            fail "Unterminated bulk payload at byte $pos of $path"
        }
        incr pos 2
    }
    return $pos
}

# Extracts raw replication stream bytes from an INCR file (stripping #HDR:v1
# lines in integrity mode and #TS: lines at RESP boundaries in non-integrity
# mode). Sets 'headers' to any #HDR:v1 lines and 'ts_lines' to any #TS: lines.
proc extract_stream {path integrity} {
    upvar 1 headers headers ts_lines ts_lines
    set data [read_binary_file $path]
    set headers {}
    set ts_lines {}
    set stream ""
    set pos 0
    set total [string length $data]
    while {$pos < $total} {
        set ch [string index $data $pos]
        if {$ch eq "#"} {
            set ann_pos $pos
            set nl [string first "\n" $data $pos]
            if {$nl < 0} {fail "Unterminated annotation at byte $ann_pos of $path"}
            set line [string range $data $pos $nl]
            set pos [expr {$nl + 1}]
            if {[string match "#HDR:v1;*" $line]} {
                if {!$integrity} {fail "Unexpected #HDR:v1 header in non-integrity file $path"}
                if {![regexp {\A#HDR:v1;len:(\d+);[^\r]*checksum:\d+;\r\n\Z} $line _ len]} {
                    fail "Malformed integrity header: $line"
                }
                if {$pos + $len > $total} {
                    fail "Truncated integrity payload at byte $pos of $path"
                }
                lappend headers $line
                append stream [string range $data $pos [expr {$pos + $len - 1}]]
                incr pos $len
            } elseif {[string match "#TS:*" $line]} {
                lappend ts_lines $line
            } else {
                fail "Unexpected annotation at byte $ann_pos of $path: $line"
            }
        } else {
            if {$integrity} {fail "Unheadered byte at offset $pos of integrity file $path"}
            set end [skip_resp_command $data $pos $total $path]
            append stream [string range $data $pos [expr {$end - 1}]]
            set pos $end
        }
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

proc rewrite_and_align {r} {
    $r bgrewriteaof
    wait_for_no_rewrite $r
    assert_equal ok [status $r aof_last_bgrewrite_status]
    assert_equal active [status $r aof_replication_alignment_state]
}

proc check_aof {r} {
    assert_match "*All AOF files and manifest are valid*" [exec $::VALKEY_CHECK_AOF_BIN [aof_manifest_path $r]]
}

set aligned_overrides {
    appendonly yes appendfsync always aof-replication-alignment yes
    repl-ping-replica-period 3600 repl-diskless-sync-delay 0
}

foreach {integrity offload} {no no yes no no yes yes yes} {
    set tags {aof repl external:skip singledb:skip cluster:skip needs:debug}
    if {$offload} {lappend tags valgrind:skip}
    set overrides [concat $aligned_overrides [list aof-integrity-check $integrity bio-aof-offload-enabled $offload aof-timestamp-enabled yes]]
    start_server [list tags $tags overrides [concat $aligned_overrides [list aof-integrity-check $integrity aof-timestamp-enabled yes]]] {
        set replica [srv 0 client]
        start_server [list overrides $overrides] {
            set primary [srv 0 client]
            $replica replicaof [srv 0 host] [srv 0 port]
            wait_for_sync $replica
            wait_for_no_rewrite $replica

            test "Primary aligned AOF matches exact replication stream (integrity=$integrity offload=$offload)" {
                set repl [attach_to_replication_stream]
                test_defer [list catch [list close_replication_stream $repl]]
                set start_off [s 0 master_repl_offset]
                $primary set k v
                $primary publish ch msg
                $primary spublish ch msg
                $primary select 3
                $primary set large "a\r\n#TS:123\r\nb[string repeat x 100000]"
                $primary multi
                $primary incr n
                $primary publish ch msg
                $primary select 4
                $primary rpush l a b c
                $primary exec
                $primary eval {redis.call('lpop', KEYS[1]); redis.call('publish', 'ch', 'msg')} 1 l
                $primary set volatile v px 1
                wait_for_condition [expr {$::valgrind ? 500 : 50}] 100 {[$primary dbsize] == 1} else {fail "Key didn't expire"}
                # Request more ACKs than connected replicas so WAIT cannot return early
                # without emitting REPLCONF GETACK * into the replication stream.
                $primary wait 3 1
                wait_for_ofs_sync $primary $replica
                wait_for_condition 50 100 {
                    [s 0 aof_buffer_length] == 0 && [s 0 aof_offload_flush_in_flight_ms] == 0
                } else {
                    fail "AOF wasn't written"
                }

                assert_equal active [s 0 aof_replication_alignment_state]
                assert_equal suspended [s -1 aof_replication_alignment_state]

                # Primary INCR stream matches wire stream byte-for-byte.
                set pentry [lindex [incr_entries $primary] end]
                assert_equal r [lindex $pentry 1]
                assert_equal 1 [lindex $pentry 2]
                set pstream [extract_stream [lindex $pentry 0] [expr {$integrity eq "yes"}]]
                set end_off [s 0 master_repl_offset]
                assert_equal $end_off [expr {[lindex $pentry 4] + [string length $pstream]}]
                set delta [expr {$end_off - $start_off}]
                set wire [read $repl $delta]
                assert {[string first [formatCommand REPLCONF GETACK *] $wire] != -1}
                assert {[string range $pstream [expr {[string length $pstream] - $delta}] end] eq $wire}
                close_replication_stream $repl

                if {$integrity eq "yes"} {
                    assert_match "*;ts:*" [lindex $headers 0]
                    assert_equal 0 [llength $ts_lines]
                } else {
                    assert_equal 0 [llength $headers]
                    assert {[llength $ts_lines] >= 1}
                }

                check_aof $primary
                check_aof $replica
            }
        }
    }
}

tags {aof repl external:skip singledb:skip cluster:skip needs:debug} {
    # Verify appendfsync no, everysec, and always rotations all work cleanly.
    foreach fsync {no everysec always} {
        set foverrides [list appendonly yes appendfsync $fsync aof-replication-alignment yes repl-ping-replica-period 3600 repl-diskless-sync-delay 0]
        start_server [list overrides $foverrides keep_persistence true] {
            set primary [srv 0 client]
            start_server {overrides {appendonly no}} {
                set replica [srv 0 client]

                test "Alignment rotations work cleanly under appendfsync $fsync" {
                    # A replid change leaves in place; only the rewrite rotates the INCR.
                    $primary set k1 v1
                    $primary debug change-repl-id
                    $primary set k2 v2
                    assert_equal suspended [status $primary aof_replication_alignment_state]
                    assert_equal 1 [llength [incr_entries $primary]]
                    rewrite_and_align $primary
                    $primary set k3 v3

                    # Attach replica under the current replid, write k4, then restart primary.
                    $replica replicaof [srv -1 host] [srv -1 port]
                    wait_for_sync $replica
                    $primary set k4 v4
                    wait_for_ofs_sync $primary $replica
                    wait_for_condition 50 100 {[s -1 aof_buffer_length] == 0} else {fail "AOF buffer not flushed"}

                    restart_server -1 true false
                    set primary [srv -1 client]
                    wait_for_sync $replica
                    assert_equal 0 [status $primary sync_full]
                    assert_equal 1 [status $primary sync_partial_ok]
                    assert_equal {v1 v2 v3 v4} [$primary mget k1 k2 k3 k4]
                    assert_equal [$primary debug digest] [$replica debug digest]
                    check_aof $primary
                }
            }
        }
    }

    start_server [list overrides $aligned_overrides keep_persistence true] {
        test "Loading an aligned AOF doesn't publish messages" {
            set repl [attach_to_replication_stream]
            test_defer [list catch [list close_replication_stream $repl]]
            r multi
            r set k v
            r publish ch old
            r spublish ch old
            r exec
            assert_match "*old*" [read_binary_file [lindex [incr_entries r] end 0]]
            set rd [valkey_deferring_client]
            test_defer [list catch [list $rd close]]
            $rd subscribe ch
            $rd read
            $rd ssubscribe ch
            $rd read
            r debug loadaof
            assert_equal v [r get k]
            r publish ch new
            assert_equal {message ch new} [$rd read]
            r spublish ch new
            assert_equal {smessage ch new} [$rd read]
            $rd close
            close_replication_stream $repl
        }
    }

    # An empty unaligned INCR does not imply that the offset still matches
    # the RDB base: PING or PUBLISH can advance just the replication stream.
    start_server {overrides {appendonly yes appendfsync always aof-replication-alignment no aof-use-rdb-preamble yes repl-ping-replica-period 3600 repl-diskless-sync-delay 0} keep_persistence true} {
        set primary [srv 0 client]
        start_server {overrides {appendonly no}} {
            set replica [srv 0 client]
            $replica replicaof [srv -1 host] [srv -1 port]
            wait_for_sync $replica

            test "Runtime enable with an empty unaligned INCR waits for a rewrite before PSYNC" {
                $primary set before_rw 1
                wait_for_ofs_sync $primary $replica
                $primary bgrewriteaof
                waitForBgrewriteaof $primary
                set entries [incr_entries $primary]
                assert_equal 1 [llength $entries]
                assert_equal i [lindex $entries 0 1]
                assert_equal 0 [file size [lindex $entries 0 0]]
                set base_off [status $primary master_repl_offset]

                # Advance replication offset without writing to the non-aligned INCR file.
                $primary publish ch advance_past_base
                wait_for_ofs_sync $primary $replica
                assert {[status $primary master_repl_offset] > $base_off}
                assert_equal 0 [file size [lindex $entries 0 0]]

                # Enabling alone must neither rotate the INCR nor schedule a rewrite.
                set rewrites [status $primary aof_rewrites]
                $primary config set aof-replication-alignment yes
                wait_for_no_rewrite $primary
                assert_equal $rewrites [status $primary aof_rewrites]
                assert_equal suspended [status $primary aof_replication_alignment_state]
                assert_equal $entries [incr_entries $primary]
                rewrite_and_align $primary
                assert_equal {r} [incr_types $primary]
                $primary set after_enable 2
                wait_for_ofs_sync $primary $replica

                # Persist config and restart primary: must restore offset cleanly and PSYNC.
                $primary config rewrite
                restart_server -1 true false
                set primary [srv -1 client]
                wait_for_sync $replica
                assert_equal 0 [status $primary sync_full]
                assert_equal 1 [status $primary sync_partial_ok]
                assert_equal {1 2} [$primary mget before_rw after_enable]
                assert_equal [$primary debug digest] [$replica debug digest]
                check_aof $primary
            }
        }
    }

    # Eager startup rotation preserves previous INCR repl-id and opens a fresh
    # aligned INCR file for the new replid. An explicit replid change instead
    # leaves alignment in-place and requires a rewrite.
    start_server [list overrides $aligned_overrides keep_persistence true] {
        test "Eager replid rotation preserves previous INCR repl-id on restart and writes into new INCR" {
            r set k v
            set replid1 [s master_replid]
            set offset1 [s master_repl_offset]
            assert_equal 1 [llength [incr_entries r]]

            restart_server 0 true false
            assert_equal active [s aof_replication_alignment_state]
            assert_equal $replid1 [s master_replid2]
            assert_equal [expr {$offset1 + 1}] [s second_repl_offset]
            set replid2 [s master_replid]
            # Startup eagerly rotated past the non-empty INCR #1 to a 0-byte INCR #2.
            set entries [incr_entries r]
            assert_equal 2 [llength $entries]
            set e1 [lindex $entries 0]
            set e2 [lindex $entries 1]
            assert_equal 1 [lindex $e1 2]
            assert_equal $replid1 [lindex $e1 3]
            assert_equal 1 [lindex $e2 2]
            assert_equal $replid2 [lindex $e2 3]
            assert_equal $offset1 [lindex $e2 4]
            assert_equal 0 [file size [lindex $e2 0]]

            # Writes under replid2 go directly into INCR #2 without opening a third file.
            r set k2 v2
            assert_equal 2 [llength [incr_entries r]]
            assert {[file size [lindex $e2 0]] > 0}

            set offset2 [s master_repl_offset]
            restart_server 0 true false
            assert_equal $replid2 [s master_replid2]
            assert_equal [expr {$offset2 + 1}] [s second_repl_offset]
            assert_equal 3 [llength [incr_entries r]]
            assert_equal 0 [file size [lindex [incr_entries r] end 0]]
            assert_equal v2 [r get k2]
            check_aof r
        }

        test "DEBUG CHANGE-REPL-ID leaves alignment in place across restart until a rewrite" {
            r set before_chg 1
            set entries [incr_entries r]
            set e [lindex $entries end]
            r debug change-repl-id
            r set after_chg 1
            assert_equal suspended [s aof_replication_alignment_state]
            # Only repl-id and repl-offset are stripped; the same file still needs its stream DB.
            lset entries end [lreplace $e 2 4 0 "" -1]
            assert_equal $entries [incr_entries r]
            restart_server 0 true false
            assert_equal suspended [s aof_replication_alignment_state]
            assert_equal [string repeat 0 40] [s master_replid2]
            assert_equal $entries [incr_entries r]
            assert_equal 1 [r get before_chg]
            assert_equal 1 [r get after_chg]
            rewrite_and_align r
        }

        test "DEBUG REPLICATE suspends replication alignment so unexecuted command never enters primary AOF" {
            r debug replicate set fake_debug_key 999
            assert_equal suspended [s aof_replication_alignment_state]
            assert_equal {} [r get fake_debug_key]
            restart_server 0 true false
            assert_equal {} [r get fake_debug_key]
            assert_equal [string repeat 0 40] [s master_replid2]
        }
    }

    # Empty-file in-place replid reuse on startup: repeated primary restarts +
    # replica reconnects (+CONTINUE and +FULLRESYNC) must not multiply 0-byte INCR files.
    start_server [list overrides $aligned_overrides keep_persistence true] {
        set replica [srv 0 client]
        start_server [list overrides $aligned_overrides keep_persistence true] {
            set primary [srv 0 client]
            test "Empty-file in-place replid reuse prevents multiplying 0-byte INCR files on restarts, +CONTINUE, and +FULLRESYNC" {
                $replica replicaof [srv 0 host] [srv 0 port]
                wait_for_sync $replica
                wait_for_no_rewrite $replica
                $primary set k 1
                wait_for_ofs_sync $primary $replica
                assert_equal 1 [llength [incr_entries $primary]]

                # Pause replica cron across primary restarts and wait for the primary's
                # first replicationCron() tick (uptime_in_seconds >= 2, where
                # replication_cron_loops advances from 0 to >= 1 with 0 replicas) so
                # no startup PING is emitted into the empty INCR file for 3600s.

                # 1st idle restart: INCR #1 is non-empty, so startup eagerly rotates to INCR #2 (0 bytes)
                # while keeping INCR #1's repl-id so the replica still PSYNCs with +CONTINUE.
                test_defer [list catch [list $replica debug pause-cron 0]]
                $replica debug pause-cron 1
                restart_server 0 true false
                set primary [srv 0 client]
                set entries [incr_entries $primary]
                assert_equal 2 [llength $entries]
                assert_equal [status $primary master_replid] [lindex $entries end 3]
                assert_equal 0 [file size [lindex $entries end 0]]
                set empty_incr_path [lindex $entries end 0]

                wait_for_condition 50 100 {[status $primary uptime_in_seconds] >= 2} else {fail "uptime did not reach 2"}
                $replica debug pause-cron 0
                wait_for_sync $replica
                assert_equal 1 [status $primary sync_partial_ok]
                assert_equal 0 [status $primary sync_full]
                assert_equal 2 [llength [incr_entries $primary]]
                assert_equal 0 [file size $empty_incr_path]

                # 2nd idle restart (kill -9 so graceful SHUTDOWN does not emit REPLCONF GETACK into INCR #2)
                # + replica +CONTINUE: INCR #2 is still 0 bytes, so startup reuses it in place!
                $replica debug pause-cron 1
                restart_killed_server 0
                set primary [srv 0 client]
                set entries [incr_entries $primary]
                assert_equal 2 [llength $entries]
                assert_equal $empty_incr_path [lindex $entries end 0]
                assert_equal 0 [file size $empty_incr_path]
                assert_equal [status $primary master_replid] [lindex $entries end 3]

                wait_for_condition 50 100 {[status $primary uptime_in_seconds] >= 2} else {fail "uptime did not reach 2"}
                $replica debug pause-cron 0
                wait_for_sync $replica
                assert_equal 1 [status $primary sync_partial_ok]
                assert_equal 0 [status $primary sync_full]
                assert_equal 2 [llength [incr_entries $primary]]
                assert_equal 0 [file size $empty_incr_path]

                # 3rd idle restart (detach replica first so SHUTDOWN emits no GETACK):
                # startup and +FULLRESYNC reuse INCR #2 in place!
                $replica replicaof no one
                restart_server 0 true false
                set primary [srv 0 client]
                wait_for_condition 50 100 {[status $primary uptime_in_seconds] >= 2} else {fail "uptime did not reach 2"}
                set third_id [status $primary master_replid]
                assert_equal 2 [llength [incr_entries $primary]]
                assert_equal $empty_incr_path [lindex [incr_entries $primary] end 0]
                assert_equal 0 [file size $empty_incr_path]
                assert_equal $third_id [lindex [incr_entries $primary] end 3]

                $replica flushall
                $replica replicaof [srv 0 host] [srv 0 port]
                wait_for_sync $replica
                assert_equal 1 [status $primary sync_full]
                set entries [incr_entries $primary]
                assert_equal 2 [llength $entries]
                assert_equal $empty_incr_path [lindex $entries end 0]
                assert_equal 0 [file size $empty_incr_path]
                assert_equal $third_id [lindex $entries end 3]

                $primary set k2 2
                wait_for_ofs_sync $primary $replica
                assert_equal 2 [llength [incr_entries $primary]]
                assert {[file size $empty_incr_path] > 0}
                check_aof $primary
            }
        }
    }

    # An AOF-only or a replica-only write leaves replication alignment in-place (0 extra files).
    foreach {target} {REPL_AOF REPL_REPLICA} {
        start_server [list overrides [concat $aligned_overrides {aof-timestamp-enabled yes}] keep_persistence true] {
            start_server {overrides {appendonly no}} {
                set primary [srv -1 client]
                set replica [srv 0 client]
                $replica replicaof [srv -1 host] [srv -1 port]
                wait_for_sync $replica

                test "A $target write leaves alignment in-place, suspends across restart, and resumes after rewrite" {
                    assert_equal active [s -1 aof_replication_alignment_state]
                    $primary select 3
                    $primary set k 1
                    set files_before [llength [incr_entries $primary]]
                    # Pipeline SET pre_leave 1 with the diverging EVAL in one batch.
                    # Exact #TS: prepend for buffered writes is verified by
                    # AofReplAlignmentTest.leaveBlocksBufferedWritesUntilManifestIsDurable.
                    set rd [valkey_deferring_client -1]
                    test_defer [list catch [list $rd close]]
                    set script "
                        redis.call('set', KEYS\[1\], 2)
                        server.set_repl(server.$target)
                        redis.call('set', KEYS\[2\], 1)
                    "
                    $rd write [format_command select 3]
                    $rd write [format_command set pre_leave 1]
                    $rd write [format_command eval $script 2 k $target]
                    $rd flush
                    assert_equal OK [$rd read]
                    assert_equal OK [$rd read]
                    $rd read
                    $rd close
                    assert_equal suspended [s -1 aof_replication_alignment_state]
                    $primary incr k
                    wait_for_ofs_sync $primary $replica
                    $replica select 3
                    assert_equal [expr {$target eq "REPL_REPLICA"}] [$replica exists $target]
                    # In-place leave did not create a second INCR file; stripped has_repl only.
                    assert_equal $files_before [llength [incr_entries $primary]]
                    set e [lindex [incr_entries $primary] end]
                    assert_equal r [lindex $e 1]
                    assert_equal 0 [lindex $e 2]
                    assert_match "*pre_leave*MULTI\r\n*" [read_binary_file [lindex $e 0]]

                    restart_server -1 true false
                    set primary [srv -1 client]
                    wait_for_sync $replica
                    assert_equal 1 [s -1 sync_full]
                    assert_equal suspended [s -1 aof_replication_alignment_state]
                    $primary select 3
                    assert_equal 1 [$primary get pre_leave]
                    assert_equal 3 [$primary get k]
                    assert_equal [expr {$target eq "REPL_AOF"}] [$primary exists $target]
                    assert_equal [$primary debug digest] [$replica debug digest]

                    # Resume alignment from the same suspension, capturing writes from fork.
                    hold_aof_rewrite $primary
                    set fork_offset [s -1 master_repl_offset]
                    $primary set during 1
                    $primary publish ch during_rewrite
                    assert_equal suspended [s -1 aof_replication_alignment_state]
                    $primary debug pause-cron 0
                    wait_for_alignment $primary active
                    assert_equal 1 [s -1 aof_rewrites]
                    # The one surviving INCR must already cover the wire stream from fork.
                    assert_equal {r} [incr_types $primary]
                    set e [lindex [incr_entries $primary] end]
                    assert_equal $fork_offset [lindex $e 4]
                    set stream [extract_stream [lindex $e 0] 0]
                    assert_match "*during_rewrite*" $stream
                    assert_equal [s -1 master_repl_offset] [expr {$fork_offset + [string length $stream]}]
                    $primary set after 1
                    wait_for_ofs_sync $primary $replica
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

    start_server [list overrides [concat $aligned_overrides {repl-backlog-ttl 1}] keep_persistence true] {
        test "Replication alignment continues the replication history without a backlog across restart" {
            assert_equal 0 [s repl_backlog_active]
            set replid [s master_replid]
            r set k v
            set e [lindex [incr_entries r] 0]
            assert_equal $replid [lindex $e 3]
            assert_equal 0 [lindex $e 4]
            assert_equal 0 [lindex $e 5]
            assert_no_match "*#HDR:*" [read_binary_file [lindex $e 0]]

            set repl [attach_to_replication_stream]
            test_defer [list catch [list close_replication_stream $repl]]
            assert_equal 1 [s repl_backlog_active]
            assert_equal $replid [s master_replid]
            close_replication_stream $repl
            wait_for_condition 50 100 {[s repl_backlog_active] == 0} else {fail "Backlog wasn't freed"}
            assert_equal $replid [s master_replid]

            r bgrewriteaof
            waitForBgrewriteaof r
            assert_equal active [s aof_replication_alignment_state]
            assert_equal $replid [s master_replid]

            set offset [s master_repl_offset]
            restart_server 0 true false
            assert_equal v [r get k]
            assert_equal $replid [s master_replid2]
            assert_equal [expr {$offset + 1}] [s second_repl_offset]
        }

        foreach {what end start} {
            "the option changed" {
                r config set aof-replication-alignment no
                wait_for_no_rewrite r
            } {
                r config set aof-replication-alignment yes
                assert_equal suspended [s aof_replication_alignment_state]
                r bgrewriteaof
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
            test "A new replication history starts when replication alignment ends and starts again: $what" {
                wait_for_condition 50 100 {[s repl_backlog_active] == 0} else {fail "Backlog wasn't freed"}
                set replid [s master_replid]
                test_defer_fail {catch {r config set aof-replication-alignment yes}}
                test_defer_fail {catch {r config set appendonly yes}}
                eval $end
                assert_not_equal active [s aof_replication_alignment_state]
                assert_not_equal $replid [set replid [s master_replid]]
                r set k v
                eval $start
                wait_for_alignment r active
                assert_not_equal $replid [s master_replid]
                assert_equal [string repeat 0 40] [s master_replid2]
                wait_for_no_rewrite r
            }
        }
    }

    start_server {overrides {appendonly yes aof-replication-alignment no} keep_persistence true} {
        test "Disabling replication alignment schedules rewrite even after in-place leave" {
            r config set aof-replication-alignment yes
            rewrite_and_align r
            r set pre_disable 1
            r debug change-repl-id
            assert_equal suspended [s aof_replication_alignment_state]
            assert_equal {r} [incr_types r]
            test_defer {catch {r config set rdb-key-save-delay 0}}
            r config set rdb-key-save-delay 10000000
            r config set aof-replication-alignment no
            assert_equal no [s aof_replication_alignment_state]
            wait_for_condition 50 100 {[s aof_rewrite_in_progress] == 1} else {fail "No rewrite"}
            r set c 1
            r config set rdb-key-save-delay 0
            exec kill -9 [get_child_pid 0]
            wait_for_condition 50 100 {[incr_types r] eq {i}} else {fail "Files weren't replaced"}
            wait_for_alignment r no
        } {} {valgrind:skip}

        test "Enabling alignment during an unaligned rewrite stays suspended across restart" {
            r config set aof-replication-alignment no
            wait_for_no_rewrite r
            r set pre_rw 1
            hold_aof_rewrite r
            r config set aof-replication-alignment yes
            r set d 1
            assert_equal suspended [s aof_replication_alignment_state]
            r debug pause-cron 0
            wait_for_no_rewrite r
            assert_equal suspended [s aof_replication_alignment_state]
            assert_equal {i} [incr_types r]
            r set e 1
            r config rewrite
            restart_server 0 true false
            assert_equal {1 1 1} [r mget pre_rw d e]
            assert_equal suspended [s aof_replication_alignment_state]
            assert_equal {i} [incr_types r]
        }

        test "A restart without replication alignment replaces its files" {
            r config set aof-replication-alignment yes
            rewrite_and_align r
            r set restart_k 1
            r config rewrite
            set conf [srv 0 config_file]
            set cfg_text [read_binary_file $conf]
            regsub -all -line {^aof-replication-alignment .*} $cfg_text {aof-replication-alignment no} cfg_text
            set fp [open $conf wb]
            puts -nonewline $fp $cfg_text
            close $fp
            restart_server 0 true false
            wait_for_condition 50 100 {[incr_types r] eq {i}} else {fail "Files weren't replaced"}
            assert_equal 1 [r get restart_k]
        }
    }

    start_server [list overrides $aligned_overrides keep_persistence true] {
        start_server [list overrides $aligned_overrides keep_persistence true] {
            set A [srv -1 client]
            set B [srv 0 client]
            $B replicaof [srv -1 host] [srv -1 port]
            wait_for_sync $B
            wait_for_no_rewrite $B
            $A config resetstat
            $B config resetstat

            test "Demotion leaves alignment in place and promotion waits for a clean rewrite" {
                $A set k 1
                wait_for_ofs_sync $A $B
                assert_equal active [status $A aof_replication_alignment_state]
                assert_equal suspended [status $B aof_replication_alignment_state]
                set a_incr_before [llength [incr_entries $A]]
                set b_entries [incr_entries $B]

                $B replicaof no one
                $A replicaof [srv 0 host] [srv 0 port]
                wait_for_sync $A
                assert_equal suspended [status $B aof_replication_alignment_state]
                wait_for_alignment $A suspended
                assert_equal 1 [status $B sync_partial_ok]
                assert_equal 0 [status $B sync_full]
                $B set k 2
                wait_for_ofs_sync $B $A
                assert_equal 0 [status $A aof_rewrites]
                assert_equal 0 [status $B aof_rewrites]
                assert_equal [$B debug digest] [$A debug digest]
                # Neither role change should have opened a new INCR file.
                assert_equal $a_incr_before [llength [incr_entries $A]]
                assert_equal r [lindex [incr_entries $A] end 1]
                assert_equal 0 [lindex [incr_entries $A] end 2]
                assert_equal $b_entries [incr_entries $B]
                rewrite_and_align $B
                assert_equal 1 [lindex [incr_entries $B] end 2]
                check_aof $A
                check_aof $B
            }
        }
    }

    start_server [list overrides [concat $aligned_overrides {aof-timestamp-enabled yes aof-integrity-check yes}] keep_persistence true] {
        test "valkey-check-aof truncates an aligned AOF to a timestamp (integrity=yes)" {
            r set k 1
            set t0 [lindex [r time] 0]
            wait_for_condition 50 100 {[lindex [r time] 0] > $t0} else {
                fail "Clock did not advance"
            }
            r set k 2
            set path [lindex [incr_entries r] 0 0]
            extract_stream $path 1
            assert_equal 2 [regexp -all {;ts:\d+;} $headers]
            regexp {;ts:(\d+);} $headers _ ts
            sigkill_server 0
            set output [exec $::VALKEY_CHECK_AOF_BIN --truncate-to-timestamp $ts [manifest_path_of 0]]
            assert_match "*Successfully truncated*" $output
            restart_server 0 true false
            assert_equal 1 [r get k]
            check_aof r
        }
    }

    # Restart aof-integrity-check yes -> no downgrade + --truncate-to-timestamp
    # through the manifest (removing the trailing 0-byte INCR opened on restart).
    start_server [list overrides [concat $aligned_overrides [list aof-timestamp-enabled yes aof-integrity-check yes]] keep_persistence true] {
        test "Restart integrity yes->no downgrade supports valkey-check-aof --truncate-to-timestamp via manifest" {
            r set k 1
            set off_after_k1 [s master_repl_offset]
            set replid1 [s master_replid]
            set t0 [lindex [r time] 0]
            wait_for_condition 50 100 {[lindex [r time] 0] > $t0} else {
                fail "Clock did not advance"
            }
            r set k 2
            set path [lindex [incr_entries r] end 0]
            extract_stream $path 1
            assert_equal 2 [regexp -all {;ts:\d+;} $headers]
            regexp {;ts:(\d+);} $headers _ ts1

            set conf [srv 0 config_file]
            set cfg_text [read_binary_file $conf]
            regsub -all {aof-integrity-check yes} $cfg_text {aof-integrity-check no} cfg_text
            set fp [open $conf wb]
            puts -nonewline $fp $cfg_text
            close $fp
            restart_server 0 true false
            assert_equal no [lindex [r config get aof-integrity-check] 1]

            set entries [incr_entries r]
            assert_equal 2 [llength $entries]
            set empty_incr_path [lindex $entries end 0]
            assert_equal 0 [file size $empty_incr_path]

            set mdata [read_binary_file [aof_manifest_path r]]
            assert_no_match "*type i*integrity 1*" $mdata
            assert_match "*#HDR:v1;*" [read_binary_file $path]

            sigkill_server 0
            set output [exec $::VALKEY_CHECK_AOF_BIN --truncate-to-timestamp $ts1 [manifest_path_of 0]]
            assert_match "*Successfully truncated*" $output
            assert {![file exists $empty_incr_path]}
            assert_no_match "*[file tail $empty_incr_path]*" [read_binary_file [manifest_path_of 0]]

            set loglines [count_log_lines 0]
            restart_server 0 true false
            assert_equal 1 [r get k]
            assert_equal $replid1 [s master_replid2]
            assert_equal [expr {$off_after_k1 + 1}] [s second_repl_offset]
            verify_no_log_message 0 "*Replication offset gap*" $loglines
            check_aof r
        }

        test "REPLICAOF NO ONE is a no-op on an aligned primary" {
            set before_id [s master_replid]
            set before_id2 [s master_replid2]
            assert_equal OK [r replicaof no one]
            assert_equal $before_id [s master_replid]
            assert_equal $before_id2 [s master_replid2]
            assert_equal active [s aof_replication_alignment_state]
        }
    }

    # valkey-check-aof --truncate-to-timestamp on a restarted aligned primary with
    # aof-integrity-check yes removes trailing 0-byte INCR files and recomputes
    # the manifest checksum, while still refusing when a trailing INCR is non-empty.
    start_server [list overrides [concat $aligned_overrides [list aof-timestamp-enabled yes aof-integrity-check yes]] keep_persistence true] {
        test "valkey-check-aof --truncate-to-timestamp removes trailing 0-byte INCR and preserves integrity and offset" {
            r set k 1
            set off_after_k1 [s master_repl_offset]
            set replid1 [s master_replid]
            set t0 [lindex [r time] 0]
            wait_for_condition 50 100 {[lindex [r time] 0] > $t0} else {
                fail "Clock did not advance"
            }
            r set k 2
            set path [lindex [incr_entries r] end 0]
            extract_stream $path 1
            assert_equal 2 [regexp -all {;ts:\d+;} $headers]
            regexp {;ts:(\d+);} $headers _ ts1

            # Restart idly so eager startup rotation appends a 0-byte INCR #2.
            restart_server 0 true false
            set entries [incr_entries r]
            assert_equal 2 [llength $entries]
            set empty_incr_path [lindex $entries end 0]
            assert_equal 0 [file size $empty_incr_path]

            sigkill_server 0
            set output [exec $::VALKEY_CHECK_AOF_BIN --truncate-to-timestamp $ts1 [manifest_path_of 0]]
            assert_match "*Successfully truncated*" $output
            assert {![file exists $empty_incr_path]}
            assert_no_match "*[file tail $empty_incr_path]*" [read_binary_file [manifest_path_of 0]]
            assert_match "*All AOF files and manifest are valid*" [exec $::VALKEY_CHECK_AOF_BIN [manifest_path_of 0]]

            set loglines [count_log_lines 0]
            restart_server 0 true false
            assert_equal 1 [r get k]
            assert_equal $replid1 [s master_replid2]
            assert_equal [expr {$off_after_k1 + 1}] [s second_repl_offset]
            verify_no_log_message 0 "*Replication offset gap*" $loglines
            check_aof r

            # Once a later INCR file has data, truncating an earlier INCR file must still fail.
            set t1 [lindex [r time] 0]
            wait_for_condition 50 100 {[lindex [r time] 0] > $t1} else {
                fail "Clock did not advance"
            }
            r set k 3
            set path2 [lindex [incr_entries r] end 0]
            extract_stream $path2 1
            regexp {;ts:(\d+);} $headers _ ts_in_incr2
            # Wait a second, write k=4 into INCR #2, then restart and write k=5 into INCR #3.
            set t2 [lindex [r time] 0]
            wait_for_condition 50 100 {[lindex [r time] 0] > $t2} else {
                fail "Clock did not advance"
            }
            r set k 4
            restart_server 0 true false
            r set k 5
            assert {[file size [lindex [incr_entries r] end 0]] > 0}

            sigkill_server 0
            catch {exec $::VALKEY_CHECK_AOF_BIN --truncate-to-timestamp $ts_in_incr2 [manifest_path_of 0]} err_out
            assert_match "*Failed to truncate AOF*to timestamp*because it is not the last file*" $err_out
            restart_server 0 true false
            assert_equal 5 [r get k]
            check_aof r
        }
    }

    # Leaving after fork invalidates the rewrite for re-entry, not the writes.
    start_server [list overrides $aligned_overrides keep_persistence true] {
        test "DEBUG CHANGE-REPL-ID during BGREWRITEAOF retains all writes and stays suspended" {
            hold_aof_rewrite r
            set post_fork [lindex [incr_entries r] end 0]
            r set rw_k1 1
            r debug change-repl-id
            assert_equal suspended [s aof_replication_alignment_state]
            r set rw_k2 2
            assert_equal 1 [s aof_rewrite_in_progress]
            r debug pause-cron 0
            wait_for_no_rewrite r
            assert_equal suspended [s aof_replication_alignment_state]
            assert_equal {r} [incr_types r]
            assert_equal $post_fork [lindex [incr_entries r] end 0]
            assert_equal 0 [lindex [incr_entries r] end 2]
            check_aof r
            restart_server 0 true false
            assert_equal 1 [r get rw_k1]
            assert_equal 2 [r get rw_k2]
            assert_equal suspended [s aof_replication_alignment_state]
            rewrite_and_align r
            check_aof r
        }
    }

    # With no keys the RESP base consists solely of the footer and optional CRC.
    foreach integrity {no yes} {
        set overrides [concat $aligned_overrides [list aof-use-rdb-preamble no aof-integrity-check $integrity]]
        start_server [list overrides $overrides keep_persistence true] {
            test "Empty RESP base stores replication metadata before the CRC (integrity=$integrity)" {
                r select 3
                r set tmp 1
                r del tmp
                set replid [s master_replid]
                set offset [s master_repl_offset]
                rewrite_and_align r
                set expected "#REPL:v1;id:$replid;offset:$offset;db:3;\r\n"
                if {$integrity} {append expected "#CRC:[crc64 0 $expected]\r\n"}
                assert_equal $expected [read_binary_file [get_base_aof_path r]]
                assert_equal 1 [regexp -line {^file \S+ seq \d+ type b.*$} [read_binary_file [aof_manifest_path r]] base]
                assert_no_match "*repl-*" $base
                check_aof r
                restart_server 0 true false
                assert_equal active [s aof_replication_alignment_state]
                assert_equal $replid [s master_replid2]
                assert_equal [expr {$offset + 1}] [s second_repl_offset]
                r select 3
                assert_equal 0 [r dbsize]
            }
        }
    }

    test "A torn RESP base footer is truncated without restoring an offset" {
        set server_path [tmpdir server.resp-base-trunc]
        set aof_dir "$server_path/appendonlydir"
        file mkdir $aof_dir
        set replid 0123456789abcdef0123456789abcdef01234567
        set set_a [formatCommand set a 1]
        set fp [open "$aof_dir/appendonly.aof.1.base.aof" wb]
        puts -nonewline $fp "$set_a#REPL:v1;id:$replid;offset:500;db:0;"
        close $fp
        set fp [open "$aof_dir/appendonly.aof.manifest" wb]
        puts -nonewline $fp "file appendonly.aof.1.base.aof seq 1 type b\n"
        close $fp

        start_server [list overrides [list dir $server_path appendonly yes appenddirname appendonlydir \
                                           aof-load-truncated yes aof-replication-alignment yes \
                                           aof-integrity-check no aof-use-rdb-preamble no] \
                           keep_persistence true] {
            r select 0
            assert_equal 1 [r get a]
            assert_equal $set_a [read_binary_file [get_base_aof_path r]]
            assert_equal suspended [s aof_replication_alignment_state]
            assert_equal [string repeat 0 40] [s master_replid2]
            restart_server 0 true false
            assert_equal suspended [s aof_replication_alignment_state]
            assert_equal [string repeat 0 40] [s master_replid2]
            assert_equal -1 [s second_repl_offset]
        }
    }

    # Enabling appendonly at runtime (AOF_WAIT_REWRITE) enters alignment once
    # the initial rewrite finishes, or stays suspended if a diverging write
    # happened during the initial rewrite.
    start_server {overrides {appendonly no appendfsync always aof-replication-alignment yes} keep_persistence true} {
        test "CONFIG SET appendonly no -> yes enters alignment after initial rewrite and stays suspended on divergence" {
            test_defer_fail {catch {r debug pause-cron 0}}
            r debug pause-cron 1
            r config set appendonly yes
            assert_equal 1 [s aof_rewrite_in_progress]
            set fork_offset [s master_repl_offset]
            set replid [s master_replid]
            r set wait_k1 v1
            assert_equal suspended [s aof_replication_alignment_state]
            r debug pause-cron 0
            wait_for_no_rewrite r
            wait_for_alignment r active
            assert_equal {r} [incr_types r]
            set e [lindex [incr_entries r] end]
            assert_equal $fork_offset [lindex $e 4]
            assert_equal [s master_repl_offset] [expr {$fork_offset + [file size [lindex $e 0]]}]
            r config rewrite
            restart_server 0 true false
            assert_equal $replid [s master_replid2]
            assert_equal v1 [r get wait_k1]
            assert_equal active [s aof_replication_alignment_state]

            r config set appendonly no
            r debug pause-cron 1
            r config set appendonly yes
            assert_equal 1 [s aof_rewrite_in_progress]
            r debug replicate ping
            r set wait_k2 v2
            r debug pause-cron 0
            wait_for_no_rewrite r
            assert_equal suspended [s aof_replication_alignment_state]
            assert_equal 0 [lindex [incr_entries r] end 2]
            restart_server 0 true false
            assert_equal suspended [s aof_replication_alignment_state]
            assert_equal v2 [r get wait_k2]
            check_aof r
        }
    }

    # Standalone 0-replica aligned primary: WAITAOF 1 0 must not inject phantom
    # REPLCONF GETACK * commands into the AOF.
    start_server {overrides {appendonly yes appendfsync everysec aof-replication-alignment yes repl-ping-replica-period 3600} keep_persistence true} {
        test "Standalone WAITAOF does not emit phantom GETACK into aligned AOF" {
            r set w1 v1
            assert_equal {1 0} [r waitaof 1 0 5000]
            set p1 [lindex [incr_entries r] end 0]
            assert_no_match "*GETACK*" [read_binary_file $p1]

            # Restart idly so startup creates a 0-byte INCR #2; WAITAOF 1 0 with
            # no new writes must not inject GETACK or grow INCR #2.
            restart_server 0 true false
            assert_equal 2 [llength [incr_entries r]]
            set p2 [lindex [incr_entries r] end 0]
            assert_equal 0 [file size $p2]
            set off_before [s master_repl_offset]
            assert_equal {1 0} [r waitaof 1 0 5000]
            assert_equal 2 [llength [incr_entries r]]
            assert_equal 0 [file size $p2]
            assert_equal $off_before [s master_repl_offset]

            # Write under the new replid and WAITAOF 1 0; crash right after and
            # verify w2 survived without any GETACK in INCR #2.
            r set w2 v2
            assert_equal {1 0} [r waitaof 1 0 5000]
            assert_equal 2 [llength [incr_entries r]]
            assert_no_match "*GETACK*" [read_binary_file $p2]
            restart_killed_server 0
            assert_equal {v1 v2} [r mget w1 w2]
            check_aof r
        }
    }

    test "A RESP base footer alone does not trigger a downgrade rewrite" {
        set server_path [tmpdir server.resp-base-downgrade]
        set aof_dir "$server_path/appendonlydir"
        file mkdir $aof_dir
        set replid 0123456789abcdef0123456789abcdef01234567
        set set_a [formatCommand set a 1]
        set fp [open "$aof_dir/appendonly.aof.1.base.aof" wb]
        puts -nonewline $fp "$set_a#REPL:v1;id:$replid;offset:500;db:0;\r\n"
        close $fp
        set fp [open "$aof_dir/appendonly.aof.1.incr.aof" wb]
        close $fp
        set fp [open "$aof_dir/appendonly.aof.manifest" wb]
        puts -nonewline $fp "file appendonly.aof.1.base.aof seq 1 type b\nfile appendonly.aof.1.incr.aof seq 1 type i\n"
        close $fp

        start_server [list overrides [list dir $server_path appendonly yes appenddirname appendonlydir \
                                           aof-replication-alignment no aof-use-rdb-preamble no aof-integrity-check no] \
                           keep_persistence true] {
            wait_for_no_rewrite r
            assert_equal 0 [s aof_rewrites]
            # The empty INCR has no metadata, so only the footer can restore the offset.
            assert_equal $replid [s master_replid2]
            assert_equal 501 [s second_repl_offset]
            with_config aof-replication-alignment yes {
                assert_equal suspended [s aof_replication_alignment_state]
            }
            wait_for_no_rewrite r
            assert_equal 0 [s aof_rewrites]
            assert_equal {i} [incr_types r]
            r select 0
            assert_equal 1 [r get a]
            check_aof r
        }
    }

    # AOF/manifest write error suspends replication alignment under appendfsync
    # everysec so PUBLISH does not grow aof_buf while failing. Restoring write
    # permissions allows writes again, but not re-entry until a clean rewrite.
    if {[exec id -u] != 0} {
        start_server {overrides {appendonly yes appendfsync everysec aof-replication-alignment yes repl-ping-replica-period 3600}} {
            test "Manifest/AOF write failure suspends replication alignment without unbounded PUBLISH growth and recovers" {
                set repl [attach_to_replication_stream]
                test_defer [list catch [list close_replication_stream $repl]]

                r set ok1 v1
                r publish ch_before_err payload_before_err
                wait_for_condition 50 100 {[s aof_buffer_length] == 0} else {fail "Initial write not flushed"}
                assert_equal active [s aof_replication_alignment_state]
                # Confirm PUBLISH genuinely enters the aligned AOF stream before the error.
                assert_match "*payload_before_err*" [read_binary_file [lindex [incr_entries r] end 0]]

                set aof_dir "[lindex [r config get dir] 1]/appendonlydir"
                test_defer [list catch [list file attributes $aof_dir -permissions 0755]]
                file attributes $aof_dir -permissions 0555

                # Force a manifest persist failure when leaving alignment in a read-only dir.
                r debug change-repl-id
                wait_for_alignment r suspended
                wait_for_condition 50 100 {[s aof_last_write_status] eq "err"} else {
                    fail "Expected aof_last_write_status err, got [s aof_last_write_status]"
                }
                assert_error "*MISCONF*" {r set fail_rot 1}
                assert_error "*Can't load AOF while pending AOF data could not be flushed*" {r debug loadaof}
                set buf_after_fail [s aof_buffer_length]
                assert_equal 0 $buf_after_fail

                # While suspended due to AOF/manifest error, PUBLISH must not grow aof_buf.
                for {set i 0} {$i < 20} {incr i} {
                    r publish ch_err [string repeat x 1000]
                }
                assert_equal $buf_after_fail [s aof_buffer_length]

                # Restore directory permissions so serverCron can persist the pending leave.
                file attributes $aof_dir -permissions 0755
                wait_for_condition 100 100 {
                    [s aof_last_write_status] eq "ok"
                } else {
                    fail "Did not recover: status=[s aof_last_write_status] state=[s aof_replication_alignment_state]"
                }
                r set recovered 1
                assert_equal 1 [r get recovered]
                wait_for_condition 50 100 {[s aof_buffer_length] == 0} else {fail "Recovered write not flushed"}
                assert_equal suspended [s aof_replication_alignment_state]
                assert_equal {r} [incr_types r]
                assert_equal 0 [lindex [incr_entries r] end 2]
                rewrite_and_align r
                check_aof r
            }
        }
    }

    # AOF write(2) failure (ENOSPC via /dev/full) leaves replication alignment
    # so replica-only PUBLISH traffic does not grow aof_buf unboundedly.
    if {[file exists /dev/full]} {
        start_server {overrides {appendonly yes appendfsync everysec aof-replication-alignment yes repl-ping-replica-period 3600}} {
            test "AOF write(2) ENOSPC leaves replication alignment so PUBLISH does not grow aof_buf" {
                set repl [attach_to_replication_stream]
                test_defer [list catch [list close_replication_stream $repl]]

                r set before 1
                r publish ch_before payload_before
                wait_for_condition 50 100 {[s aof_buffer_length] == 0} else {fail "Initial write not flushed"}
                assert_equal active [s aof_replication_alignment_state]
                assert_match "*payload_before*" [read_binary_file [lindex [incr_entries r] end 0]]

                # Point the next INCR file at /dev/full so opening/rotating succeeds
                # and the subsequent write(2) fails with ENOSPC.
                set aof_dir "[lindex [r config get dir] 1]/appendonlydir"
                set max_seq 0
                foreach e [incr_entries r] {
                    if {[regexp {appendonly\.aof\.(\d+)\.incr\.aof$} [lindex $e 0] _ seq]} {
                        if {$seq > $max_seq} {set max_seq $seq}
                    }
                }
                set next_seq [expr {$max_seq + 1}]
                file link -symbolic "$aof_dir/appendonly.aof.$next_seq.incr.aof" /dev/full

                rewrite_and_align r
                r set fail_write 1
                wait_for_condition 50 100 {[s aof_last_write_status] eq "err"} else {
                    fail "Expected aof_last_write_status err, got [s aof_last_write_status]"
                }

                # Check buffer stability BEFORE checking alignment state so a missing
                # aofLeaveReplAlignment() on the write-error path fails this assertion directly.
                set buf_after_fail [s aof_buffer_length]
                assert {$buf_after_fail > 0}
                for {set i 0} {$i < 200} {incr i} {
                    r publish ch_full [string repeat x 1000]
                }
                assert_equal $buf_after_fail [s aof_buffer_length]
                assert_equal suspended [s aof_replication_alignment_state]
                assert_error "*Can't load AOF while pending AOF data could not be flushed*" {r debug loadaof}
            }
        }
    }

    test "valkey-check-aof --truncate-to-timestamp removes the RESP base footer and trailing empty INCR" {
        set server_path [tmpdir server.resp-base-ts-trunc]
        set aof_dir "$server_path/appendonlydir"
        file mkdir $aof_dir
        set replid 0123456789abcdef0123456789abcdef01234567
        set set_a [formatCommand set a 1]
        set set_b [formatCommand set b 2]
        set fp [open "$aof_dir/appendonly.aof.1.base.aof" wb]
        puts -nonewline $fp "#TS:1000\r\n$set_a#TS:2000\r\n$set_b#REPL:v1;id:$replid;offset:500;db:0;\r\n"
        close $fp
        set empty_incr "$aof_dir/appendonly.aof.1.incr.aof"
        set fp [open $empty_incr wb]
        close $fp
        set mpath "$aof_dir/appendonly.aof.manifest"
        set fp [open $mpath wb]
        puts -nonewline $fp "file appendonly.aof.1.base.aof seq 1 type b\n"
        puts -nonewline $fp "file appendonly.aof.1.incr.aof seq 1 type i repl-aligned 1 repl-id $replid repl-offset 500 repl-stream-db 0\n"
        close $fp

        set output [exec $::VALKEY_CHECK_AOF_BIN --truncate-to-timestamp 1500 $mpath]
        assert_match "*Successfully truncated*" $output
        assert {![file exists $empty_incr]}
        assert_no_match "*#REPL:*" [read_binary_file "$aof_dir/appendonly.aof.1.base.aof"]
        set mdata [read_binary_file $mpath]
        assert_no_match "*appendonly.aof.1.incr.aof*" $mdata
        assert_no_match "*repl-id*" $mdata
        assert_no_match "*repl-offset*" $mdata
        assert_no_match "*repl-stream-db*" $mdata
        assert_match "*All AOF files and manifest are valid*" [exec $::VALKEY_CHECK_AOF_BIN $mpath]

        start_server [list overrides [list dir $server_path appendonly yes appenddirname appendonlydir \
                                           aof-replication-alignment no aof-integrity-check no \
                                           aof-use-rdb-preamble no] \
                           keep_persistence true] {
            r select 0
            assert_equal 1 [r get a]
            assert_equal {} [r get b]
            assert_equal [string repeat 0 40] [s master_replid2]
            assert_equal -1 [s second_repl_offset]
            check_aof r
            restart_server 0 true false
            r select 0
            assert_equal 1 [r get a]
            assert_equal {} [r get b]
        }
    }
}
