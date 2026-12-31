source tests/support/aofmanifest.tcl

# Waits for the AOF rewrite that follows a full sync, so that the AOF is on.
proc wait_for_aof_on {r} {
    wait_for_no_rewrite $r
}

# Restarts the replica at level 0, after killing it if 'crash' is set, and checks
# that it restored the replication ID and offset it had from its AOF.
proc restart_replica {crash} {
    upvar 1 replica replica
    set restored "*Restored replication ID [status $replica master_replid], offset [status $replica master_repl_offset] and DB *"
    set loglines [count_log_lines 0]
    if {$crash} {
        restart_killed_server 0
    } else {
        restart_server 0 true false
    }
    set replica [srv 0 client]
    verify_log_message 0 $restored $loglines
}

proc last_incr_aof_entry {r} {
    set manifest [read_binary_file [aof_manifest_path $r]]
    return [lindex [regexp -all -inline -line {^file .* type i.*$} $manifest] end]
}

# The replication footer ends the RESP base and is covered by its optional CRC.
proc assert_resp_base_repl {r replid offset db integrity} {
    set base [read_binary_file [get_base_aof_path $r]]
    if {$integrity} {
        assert {[regexp {^(.*)#CRC:([0-9]+)\r\n$} $base _ body crc]}
        assert_equal [crc64 0 $body] $crc
        set base $body
    }
    assert_match "*#REPL:v1;id:$replid;offset:$offset;db:$db;\r\n" $base
    assert {![regexp -line {^file .* type b .*repl-} [read_binary_file [aof_manifest_path $r]]]}
}

# Creates an AOF with an optional RESP base and the given INCR files.
# Each entry in args is a list {manifest_extra data}.
proc create_test_aof {aof_dirpath base args} {
    exec rm -rf $aof_dirpath
    set manifest ""
    if {$base ne ""} {
        create_aof $aof_dirpath "$aof_dirpath/appendonly.aof.1.base.aof" {append_to_aof $base}
        append manifest "file appendonly.aof.1.base.aof seq 1 type b\n"
    }
    set seq 0
    foreach entry $args {
        incr seq
        lassign $entry extra data
        create_aof $aof_dirpath "$aof_dirpath/appendonly.aof.$seq.incr.aof" {append_to_aof $data}
        if {$extra ne ""} {
            append manifest "file appendonly.aof.$seq.incr.aof seq $seq type i $extra\n"
        } else {
            append manifest "file appendonly.aof.$seq.incr.aof seq $seq type i\n"
        }
    }
    create_aof_manifest $aof_dirpath "$aof_dirpath/appendonly.aof.manifest" {append_to_manifest $manifest}
}

tags {"repl aof external:skip singledb:skip cluster:skip needs:debug"} {
    foreach integrity {no yes} {
        set overrides [list appendonly yes aof-replication-alignment yes aof-integrity-check $integrity]
        start_server [list overrides [concat $overrides {repl-ping-replica-period 3600}]] {
            set primary [srv 0 client]
            set primary_host [srv 0 host]
            set primary_port [srv 0 port]

            start_server [list overrides $overrides] {
                set replica [srv 0 client]
                $replica replicaof $primary_host $primary_port
                # Stay a replica after a restart.
                $replica config rewrite
                wait_for_sync $replica
                wait_for_aof_on $replica

                test "Primary lets its replicas partially resync after a restart (write and idle, integrity $integrity)" {
                    assert_equal active [status $primary aof_replication_alignment_state]
                    assert_equal suspended [status $replica aof_replication_alignment_state]
                    $primary select 0
                    $primary incr a
                    $primary select 5
                    $primary incr b
                    # The offset grows with PUBLISH too, which is part of the aligned stream.
                    $primary publish ch hello
                    wait_for_ofs_sync $primary $replica
                    set replid [status $primary master_replid]

                    restart_server -1 true false
                    set primary [srv -1 client]
                    wait_for_sync $replica
                    assert_equal $replid [status $primary master_replid2]
                    assert_equal 0 [status $primary sync_full]
                    assert_equal 1 [status $primary sync_partial_ok]
                    assert_equal [$primary debug digest] [$replica debug digest]

                    # Idle restart (no write/publish before restarting) also allows PSYNC.
                    wait_for_ofs_sync $primary $replica
                    set idle_replid [status $primary master_replid]
                    restart_server -1 true false
                    set primary [srv -1 client]
                    wait_for_sync $replica
                    assert_equal $idle_replid [status $primary master_replid2]
                    assert_equal 0 [status $primary sync_full]
                    assert_equal 1 [status $primary sync_partial_ok]
                    assert_equal [$primary debug digest] [$replica debug digest]
                }

                test "Primary lets its replicas partially resync after a crash (integrity $integrity)" {
                    # Prevent an initial replicationCron PING from advancing the
                    # primary offset between reading it and kill -9.
                    test_defer_fail [list catch [list $primary debug pause-cron 0]]
                    $primary debug pause-cron 1
                    $primary incr counter
                    $primary publish ch after_write
                    wait_for_ofs_sync $primary $replica
                    wait_for_condition 50 100 {
                        [s -1 aof_buffer_length] == 0
                    } else {
                        fail "AOF buffer wasn't written"
                    }
                    set replid [status $primary master_replid]
                    set offset [status $primary master_repl_offset]

                    restart_killed_server -1
                    set primary [srv -1 client]
                    wait_for_sync $replica
                    wait_for_ofs_sync $primary $replica
                    assert_equal $replid [status $primary master_replid2]
                    assert_equal [expr {$offset + 1}] [status $primary second_repl_offset]
                    assert_equal 0 [status $primary sync_full]
                    assert_equal 1 [status $primary sync_partial_ok]
                    assert_equal [$primary debug digest] [$replica debug digest]
                } {} {valgrind:skip}

                test "Primary lets replicas partially resync with several INCR files (integrity $integrity)" {
                    $primary incr multi_incr_k
                    wait_for_ofs_sync $primary $replica
                    test_defer_fail [list catch [list $primary config set rdb-key-save-delay 0]]
                    $primary config set rdb-key-save-delay 10000000
                    $primary bgrewriteaof
                    catch {exec kill -9 [get_child_pid -1]}
                    waitForBgrewriteaof $primary
                    $primary config set rdb-key-save-delay 0
                    assert {[regexp -all {type i} [read_binary_file [aof_manifest_path $primary]]] >= 2}
                    $primary incr multi_incr_k
                    wait_for_ofs_sync $primary $replica
                    $primary config resetstat

                    restart_killed_server -1
                    set primary [srv -1 client]
                    wait_for_sync $replica
                    wait_for_ofs_sync $primary $replica
                    assert_equal 0 [status $primary sync_full]
                    assert_equal 1 [status $primary sync_partial_ok]
                    assert_equal [$primary debug digest] [$replica debug digest]
                } {} {valgrind:skip}

                test "Runtime toggle no -> yes requires a clean rewrite before PSYNC (integrity $integrity)" {
                    test_defer_fail [list catch [list $primary config set aof-replication-alignment yes]]
                    $primary config set aof-replication-alignment no
                    wait_for_aof_on $primary
                    set incr_path [get_last_incr_aof_path $primary]
                    $primary incr toggle_off
                    wait_for_ofs_sync $primary $replica
                    set rw_before [status $primary aof_rewrites]
                    $primary config set aof-replication-alignment yes
                    $primary incr toggle_on
                    wait_for_ofs_sync $primary $replica
                    assert_equal suspended [status $primary aof_replication_alignment_state]
                    assert_equal $rw_before [status $primary aof_rewrites]
                    assert_equal $incr_path [get_last_incr_aof_path $primary]
                    assert_no_match "*repl-id *" [last_incr_aof_entry $primary]

                    restart_server -1 true false
                    set primary [srv -1 client]
                    wait_for_sync $replica
                    wait_for_ofs_sync $primary $replica
                    wait_for_aof_on $replica
                    assert_equal suspended [status $primary aof_replication_alignment_state]
                    assert_equal 1 [status $primary sync_full]
                    assert_equal 0 [status $primary sync_partial_ok]

                    $primary bgrewriteaof
                    wait_for_aof_on $primary
                    assert_equal active [status $primary aof_replication_alignment_state]
                    $primary incr toggle_on
                    wait_for_ofs_sync $primary $replica
                    assert_match "*repl-aligned 1 repl-id * repl-offset *" [last_incr_aof_entry $primary]

                    restart_server -1 true false
                    set primary [srv -1 client]
                    wait_for_sync $replica
                    wait_for_ofs_sync $primary $replica
                    assert_equal active [status $primary aof_replication_alignment_state]
                    assert_equal 0 [status $primary sync_full]
                    assert_equal 1 [status $primary sync_partial_ok]
                    assert_equal [$primary debug digest] [$replica debug digest]
                }

                test "Primary falls back to full sync when its AOF loses its tail (integrity $integrity)" {
                    # Prevent an initial replicationCron PING from shifting the
                    # offset between sampling the file size and reading old_offset.
                    test_defer_fail [list catch [list $primary debug pause-cron 0]]
                    $primary debug pause-cron 1
                    $primary incr lost_tail_counter
                    wait_for_ofs_sync $primary $replica
                    wait_for_condition 50 100 {
                        [s -1 aof_buffer_length] == 0
                    } else {
                        fail "AOF buffer wasn't written"
                    }
                    set incr_path [get_last_incr_aof_path $primary]
                    set truncated_size [file size $incr_path]
                    set old_replid [status $primary master_replid]
                    set old_offset [status $primary master_repl_offset]

                    $primary incr lost_tail_counter
                    wait_for_ofs_sync $primary $replica
                    wait_for_condition 50 100 {
                        [s -1 aof_buffer_length] == 0
                    } else {
                        fail "AOF buffer wasn't written"
                    }
                    assert {[file size $incr_path] > $truncated_size}
                    assert_equal 2 [$replica get lost_tail_counter]

                    sigkill_server -1
                    set fh [open $incr_path r+]
                    chan truncate $fh $truncated_size
                    close $fh

                    restart_server -1 true false
                    set primary [srv -1 client]
                    wait_for_sync $replica
                    wait_for_ofs_sync $primary $replica
                    wait_for_aof_on $replica
                    assert_equal $old_replid [status $primary master_replid2]
                    assert_equal [expr {$old_offset + 1}] [status $primary second_repl_offset]
                    assert_equal 1 [status $primary sync_full]
                    assert_equal 0 [status $primary sync_partial_ok]
                    assert_equal 1 [status $primary sync_partial_err]
                    assert_equal 1 [$primary get lost_tail_counter]
                    assert_equal 1 [$replica get lost_tail_counter]
                    assert_equal [$primary debug digest] [$replica debug digest]
                } {} {valgrind:skip}

                test "A new INCR file preserves the replication stream DB across BGREWRITEAOF (integrity $integrity)" {
                    test_config_set $primary aof-disable-auto-gc yes
                    set rd [valkey_deferring_client -1]
                    test_defer [list catch [list $rd close]]
                    $rd select 3
                    $rd read
                    $rd set k0 v0
                    $rd read
                    wait_for_condition 50 100 {
                        [s -1 aof_buffer_length] == 0
                    } else {
                        fail "AOF buffer wasn't flushed after k0"
                    }
                    $rd write [format_command set k1 v1]
                    $rd write [format_command select 5]
                    $rd write [format_command publish ch hello]
                    $rd write [format_command bgrewriteaof]
                    $rd flush
                    for {set i 0} {$i < 4} {incr i} {
                        $rd read
                    }
                    $rd set k2 v2
                    $rd read
                    $rd close
                    wait_for_aof_on $primary
                    assert_match "*type i*repl-aligned 1*repl-stream-db 5*" [read_binary_file [aof_manifest_path $primary]]
                    $primary config set aof-disable-auto-gc no
                    $primary debug loadaof
                    $primary select 5
                    assert_equal v2 [$primary get k2]
                }

                test "Disconnected replica preserves offset across BGREWRITEAOF and shutdown (integrity $integrity)" {
                    # Replicas restore replication offsets from their AOF base file (RDB AUX).
                    $primary incr cached_k
                    wait_for_ofs_sync $primary $replica
                    $primary config resetstat
                    set primary_pid [srv -1 pid]
                    pause_process $primary_pid
                    $replica client kill type master
                    wait_for_condition [expr {$::valgrind ? 500 : 50}] 100 {
                        [status $replica master_link_status] eq "down"
                    } else {
                        fail "Replica didn't disconnect from paused primary"
                    }
                    set expected_replid [status $replica master_replid]
                    set expected_off [status $replica master_repl_offset]
                    $replica bgrewriteaof
                    wait_for_aof_on $replica
                    assert_equal 0 [file size [get_last_incr_aof_path $replica]]
                    assert_match "*$expected_replid*" [read_binary_file [get_base_aof_path $replica]]
                    set loglines [count_log_lines 0]
                    set restored "*Restored replication ID $expected_replid, offset $expected_off and DB *"
                    restart_server 0 true false
                    set replica [srv 0 client]
                    verify_log_message 0 $restored $loglines
                    resume_process $primary_pid
                    wait_for_sync $replica
                    wait_for_ofs_sync $primary $replica
                    assert_equal 0 [status $primary sync_full]
                    assert_equal 1 [status $primary sync_partial_ok]
                    assert_equal [$primary debug digest] [$replica debug digest]
                }

                test "Promoted replica enters replication alignment only after rewrite (integrity $integrity)" {
                    $replica replicaof no one
                    $replica config rewrite
                    assert_equal suspended [status $replica aof_replication_alignment_state]
                    $replica bgrewriteaof
                    wait_for_aof_on $replica
                    assert_equal active [status $replica aof_replication_alignment_state]
                    set replid [status $replica master_replid]
                    $replica set i 9
                    set manifest [aof_manifest_path $replica]
                    wait_for_condition 50 100 {
                        [string match "*type i*repl-aligned 1 repl-id $replid repl-offset *" [read_binary_file $manifest]]
                    } else {
                        fail "The manifest doesn't have the new replication ID"
                    }

                    set offset [status $replica master_repl_offset]
                    restart_server 0 true false
                    set replica [srv 0 client]
                    assert_equal $replid [status $replica master_replid2]
                    assert_equal [expr {$offset + 1}] [status $replica second_repl_offset]
                }
            }
        }
    }

    foreach preamble {yes no} {
        foreach integrity {no yes} {
            set overrides [list appendonly yes aof-replication-alignment yes aof-integrity-check $integrity aof-use-rdb-preamble $preamble]
            start_server [list tags {"valgrind:skip"} overrides [concat $overrides {repl-ping-replica-period 3600}]] {
                set primary [srv 0 client]
                set primary_host [srv 0 host]
                set primary_port [srv 0 port]

                start_server [list overrides $overrides] {
                    set replica [srv 0 client]
                    $replica replicaof $primary_host $primary_port
                    $replica config rewrite
                    wait_for_sync $replica
                    wait_for_aof_on $replica

                    test "Replica partially resyncs from the base file (preamble $preamble, integrity $integrity)" {
                        # Avoid an initial replicationCron PING advancing the
                        # replica's offset past the base file before kill -9.
                        test_defer [list catch [list $primary debug pause-cron 0]]
                        $primary debug pause-cron 1
                        $primary select 3
                        $primary incr a
                        # The replication stream moves to DB 5 without a write, so the base
                        # file has no data in the DB of the replication stream.
                        $primary select 5
                        $primary publish ch hello
                        wait_for_ofs_sync $primary $replica
                        $replica bgrewriteaof
                        wait_for_aof_on $replica
                        if {!$preamble} {
                            assert_resp_base_repl $replica [status $replica master_replid] [status $replica master_repl_offset] 5 $integrity
                        }
                        catch {exec $::VALKEY_CHECK_AOF_BIN [aof_manifest_path $replica]} output
                        assert_match "*All AOF files and manifest are valid*" $output
                        # Only the base file has data; INCR is empty.
                        assert_equal 0 [file size [get_last_incr_aof_path $replica]]
                        $primary config resetstat

                        restart_replica 1
                        $primary debug pause-cron 0
                        wait_for_sync $replica
                        assert_equal 0 [status $primary sync_full]
                        assert_equal 1 [status $primary sync_partial_ok]

                        # The DB of the replication stream is restored too: this write has
                        # no SELECT.
                        $primary set b 2
                        wait_for_ofs_sync $primary $replica
                        $replica select 5
                        assert_equal 2 [$replica get b]
                        assert_equal [$primary debug digest] [$replica debug digest]
                    }

                    if {$integrity eq "no"} {
                        test "Replica fully resyncs if base repl-stream-db exceeds databases (preamble $preamble)" {
                            # The base file records DB 10 as repl-stream-db, and the replica
                            # restarts with databases 10.
                            test_defer [list catch [list $primary debug pause-cron 0]]
                            $primary debug pause-cron 1
                            $primary select 10
                            $primary publish ch hello
                            wait_for_ofs_sync $primary $replica
                            $replica bgrewriteaof
                            wait_for_aof_on $replica
                            $primary config resetstat
                            set fd [open [srv 0 config_file] a]
                            puts $fd "databases 10"
                            close $fd

                            restart_killed_server 0
                            set replica [srv 0 client]
                            $primary debug pause-cron 0
                            wait_for_sync $replica
                            assert_equal 1 [status $primary sync_full]
                            assert_equal 0 [status $primary sync_partial_ok]
                        }
                    }
                }
            }
        }
    }

    # Verify a primary can enable aof-integrity-check across a restart and still
    # serve PSYNC to existing replicas.
    start_server {overrides {appendonly yes aof-replication-alignment yes aof-integrity-check no appendfsync always repl-ping-replica-period 3600}} {
        set primary [srv 0 client]
        set primary_host [srv 0 host]
        set primary_port [srv 0 port]

        start_server {overrides {appendonly yes aof-replication-alignment yes aof-integrity-check no}} {
            set replica [srv 0 client]
            $replica replicaof $primary_host $primary_port
            $replica config rewrite
            wait_for_sync $replica
            wait_for_aof_on $replica

            test "Primary partially resyncs replicas after aof-integrity-check is enabled across a restart" {
                $primary incr counter
                wait_for_ofs_sync $primary $replica
                set fd [open [srv -1 config_file] a]
                puts $fd "aof-integrity-check yes"
                close $fd

                restart_killed_server -1
                set primary [srv -1 client]
                assert_equal yes [lindex [$primary config get aof-integrity-check] 1]
                wait_for_sync $replica
                wait_for_ofs_sync $primary $replica
                assert_equal 0 [status $primary sync_full]
                assert_equal 1 [status $primary sync_partial_ok]
                assert_equal [$primary debug digest] [$replica debug digest]
            }
        }
    }

    # Verify a primary fails to load an aligned INCR file if repl-stream-db >= databases.
    start_server {tags {"valgrind:skip"} overrides {appendonly yes aof-replication-alignment yes appendfsync always}} {
        test "Primary fails to load if repl-stream-db exceeds configured databases" {
            # Leave DB 10 empty before BGREWRITEAOF so the RDB base contains no
            # DB 10 keys and loads cleanly under databases 10, while the new
            # aligned INCR manifest entry records repl-stream-db 10.
            r select 10
            r set k v
            r del k
            r bgrewriteaof
            wait_for_aof_on r
            assert_match "*repl-stream-db 10*" [read_binary_file [aof_manifest_path r]]
            set dir [lindex [r config get dir] 1]
            mark_sigkilled_server 0
            catch {exec kill -9 [srv 0 pid]}
            wait_for_condition 50 100 {![is_alive [srv 0 pid]]} else {fail "Primary did not exit"}
            start_server [list overrides [list dir $dir appendonly yes aof-replication-alignment yes databases 10] keep_persistence true wait_ready false] {
                wait_for_log_messages 0 {"*invalid repl-stream-db 10*"} 0 50 100
                wait_for_condition 50 100 {![is_alive [srv 0 pid]]} else {fail "Primary did not exit on AOF_FAILED"}
            }
        }
    }

    # Crafted INCR-only AOF files, without integrity.
    set defaults {appendonly yes appendfilename appendonly.aof appenddirname appendonlydir aof-replication-alignment yes aof-integrity-check no}
    set server_path [tmpdir server.aof-repl-offsets]
    set aof_dirpath "$server_path/appendonlydir"
    set replid 0123456789abcdef0123456789abcdef01234567
    set replid2 fedcba9876543210fedcba9876543210fedcba98
    set set_a [formatCommand set a 1]
    set set_b [formatCommand set b 2]
    set set_c [formatCommand set c 3]
    set ping_cmd [formatCommand PING]
    set len_a [string length $set_a]
    set len_b [string length $set_b]
    set len_ping [string length $ping_cmd]

    foreach {desc files restored expected_id} [list \
        "an aligned INCR file with has_repl" \
            [list [list "repl-aligned 1 repl-id $replid repl-offset 100 repl-stream-db 0" $set_a]] \
            [expr {100 + $len_a}] $replid \
        "an aligned INCR file counting replica-only commands and excluding #TS" \
            [list [list "repl-aligned 1 repl-id $replid repl-offset 100 repl-stream-db 0" "#TS:100\r\n$ping_cmd$set_a"]] \
            [expr {100 + $len_ping + $len_a}] $replid \
        "an empty aligned INCR file" \
            [list [list "repl-aligned 1 repl-id $replid repl-offset 150 repl-stream-db 0" ""]] \
            150 $replid \
        "an in-place left INCR file (repl-aligned without repl-id/repl-offset)" \
            [list [list "repl-aligned 1 repl-stream-db 0" $set_a]] \
            {} {} \
        "an unaligned INCR file after an aligned INCR file" \
            [list \
                [list "repl-aligned 1 repl-id $replid repl-offset 100 repl-stream-db 0" $set_a] \
                [list "" $set_b]] \
            {} {} \
        "continuous aligned INCR files across a replid rotation" \
            [list \
                [list "repl-aligned 1 repl-id $replid repl-offset 100 repl-stream-db 0" $set_a] \
                [list "repl-aligned 1 repl-id $replid2 repl-offset [expr {100 + $len_a}] repl-stream-db 0" $set_b]] \
            [expr {100 + $len_a + $len_b}] $replid2 \
        "two aligned INCR files with an offset gap" \
            [list \
                [list "repl-aligned 1 repl-id $replid repl-offset 100 repl-stream-db 0" $set_a] \
                [list "repl-aligned 1 repl-id $replid2 repl-offset [expr {100 + $len_a + 10}] repl-stream-db 0" $set_b]] \
            {} {} \
        "a torn command at EOF truncated with aof-load-truncated yes" \
            [list [list "repl-aligned 1 repl-id $replid repl-offset 100 repl-stream-db 0" "$set_a[string range $set_b 0 end-3]"]] \
            [expr {100 + $len_a}] $replid \
        "an incomplete MULTI rewound with aof-load-truncated yes" \
            [list [list "repl-aligned 1 repl-id $replid repl-offset 100 repl-stream-db 0" "$set_a[formatCommand multi]$set_b"]] \
            [expr {100 + $len_a}] $replid \
        "an offset of LLONG_MAX" \
            [list [list "repl-aligned 1 repl-id $replid repl-offset 9223372036854775807 repl-stream-db 0" ""]] \
            {} {} \
    ] {
        set verb [expr {$restored eq {} ? "doesn't restore" : "restores"}]
        test "Primary $verb the offset from crafted AOF files: $desc" {
            create_test_aof $aof_dirpath {} {*}$files
            start_server [list overrides [concat $defaults [list dir $server_path aof-load-truncated yes]] keep_persistence true] {
                if {$restored eq {}} {
                    assert_equal 0000000000000000000000000000000000000000 [s master_replid2]
                    assert_equal suspended [s aof_replication_alignment_state]
                } else {
                    assert_equal active [s aof_replication_alignment_state]
                    assert_equal $expected_id [s master_replid2]
                    assert_equal [expr {$restored + 1}] [s second_repl_offset]
                    assert_equal $restored [s master_repl_offset]
                    assert_equal 1 [s repl_backlog_active]
                    if {[string match "*aof-load-truncated*" $desc]} {
                        r select 0
                        assert_equal {1 {}} [r mget a b]
                        assert_equal $len_a [file size "$aof_dirpath/appendonly.aof.1.incr.aof"]
                    }
                }
            }
        }
    }

    test "Primary restores an already-recorded offset even with aof-replication-alignment no" {
        create_test_aof $aof_dirpath {} [list "repl-aligned 1 repl-id $replid repl-offset 100 repl-stream-db 0" $set_a]
        start_server [list overrides [concat $defaults [list dir $server_path aof-replication-alignment no]] keep_persistence true] {
            r select 0
            assert_equal 1 [r get a]
            assert_equal $replid [s master_replid2]
            assert_equal [expr {100 + $len_a + 1}] [s second_repl_offset]
        }
    }

    set base_path "$aof_dirpath/appendonly.aof.1.base.aof"
    set incr_path "$aof_dirpath/appendonly.aof.1.incr.aof"
    set footer "#REPL:v1;id:$replid;offset:500;db:0;\r\n"

    # A later aligned INCR cannot compensate for an untrusted base position.
    foreach {desc tail} [list \
        missing "" \
        malformed [string map {offset:500 offset:bad} $footer] \
        duplicate "$footer$footer" \
        non-terminal "$footer$set_b" \
    ] {
        test "RESP base with a $desc replication footer loads data but prevents PSYNC" {
            create_test_aof $aof_dirpath "$set_a$tail" [list "repl-aligned 1 repl-id $replid repl-offset 500 repl-stream-db 0" $set_c]
            start_server [list overrides [concat $defaults [list dir $server_path]] keep_persistence true] {
                r select 0
                assert_equal {1 3} [r mget a c]
                assert_equal -1 [s second_repl_offset]
                assert_equal suspended [s aof_replication_alignment_state]
            }
        }
    }

    test "Empty ordinary INCR preserves a RESP base offset without enabling alignment" {
        create_test_aof $aof_dirpath "$set_a$footer" [list {} {}]
        start_server [list overrides [concat $defaults [list dir $server_path]] keep_persistence true] {
            assert_equal $replid [s master_replid2]
            assert_equal 501 [s second_repl_offset]
            assert_equal suspended [s aof_replication_alignment_state]
            r set after_base 1
            restart_server 0 true false
            assert_equal 1 [r get after_base]
            assert_equal -1 [s second_repl_offset]
            assert_equal suspended [s aof_replication_alignment_state]
        }
    }

    # Repair and timestamp truncation must regenerate only #CRC, never #REPL.
    test "valkey-check-aof --fix drops the RESP base replication footer and updates #CRC" {
        set bad_c [string map [list "\$1\r\nc\r\n" "\$X\r\nc\r\n"] $set_c]
        exec rm -rf $aof_dirpath
        # A misplaced footer must not become valid by removing the damaged tail.
        set base_body "$set_a$footer$bad_c"
        create_aof $aof_dirpath $base_path {
            append_to_aof "$base_body#CRC:[crc64 0 $base_body]\r\n"
        }
        set manifest "file appendonly.aof.1.base.aof seq 1 type b integrity 1\n"
        create_aof_manifest $aof_dirpath "$aof_dirpath/appendonly.aof.manifest" {
            append_to_manifest "$manifest# manifest-checksum: [crc64 0 $manifest]\n"
        }
        exec $::VALKEY_CHECK_AOF_BIN --fix "$aof_dirpath/appendonly.aof.manifest" << "y\n"
        exec $::VALKEY_CHECK_AOF_BIN "$aof_dirpath/appendonly.aof.manifest"
        assert_no_match "*#REPL:*" [read_binary_file $base_path]
        start_server [list overrides [concat $defaults [list dir $server_path aof-integrity-check yes aof-load-truncated no]] keep_persistence true] {
            r select 0
            assert_equal 1 [r get a]
            assert_equal 0 [r exists c]
            assert_equal 0000000000000000000000000000000000000000 [s master_replid2]
        }
    }

    test "valkey-check-aof --truncate-to-timestamp drops the RESP base replication footer and honors header ts" {
        exec rm -rf $aof_dirpath
        set base_body "#TS:100\r\n$set_a#TS:200\r\n$set_b$footer"
        create_aof $aof_dirpath $base_path {
            append_to_aof "$base_body#CRC:[crc64 0 $base_body]\r\n"
        }
        set manifest "file appendonly.aof.1.base.aof seq 1 type b integrity 1\n"
        create_aof_manifest $aof_dirpath "$aof_dirpath/appendonly.aof.manifest" {
            append_to_manifest "$manifest# manifest-checksum: [crc64 0 $manifest]\n"
        }
        exec $::VALKEY_CHECK_AOF_BIN --truncate-to-timestamp 150 "$aof_dirpath/appendonly.aof.manifest"
        exec $::VALKEY_CHECK_AOF_BIN "$aof_dirpath/appendonly.aof.manifest"
        assert_no_match "*#REPL:*" [read_binary_file $base_path]
        start_server [list overrides [concat $defaults [list dir $server_path aof-integrity-check yes aof-load-truncated no]] keep_persistence true] {
            r select 0
            assert_equal 1 [r get a]
            assert_equal 0 [r exists b]
            assert_equal 0000000000000000000000000000000000000000 [s master_replid2]
        }

        # Header ts: is also honored on downgraded non-integrity INCR files.
        set hdr1 "#HDR:v1;len:[string length $set_a];ts:100;\r\n$set_a"
        set hdr2 "#HDR:v1;len:[string length $set_b];ts:200;\r\n$set_b"
        create_test_aof $aof_dirpath {} [list "repl-aligned 1 repl-id $replid repl-offset 100 repl-stream-db 0" "$hdr1$hdr2"]
        exec $::VALKEY_CHECK_AOF_BIN --truncate-to-timestamp 150 "$aof_dirpath/appendonly.aof.manifest"
        assert_equal [string length $hdr1] [file size $incr_path]
        start_server [list overrides [concat $defaults [list dir $server_path aof-load-truncated no]] keep_persistence true] {
            r select 0
            assert_equal 1 [r get a]
            assert_equal 0 [r exists b]
            assert_equal $replid [s master_replid2]
            assert_equal [expr {100 + $len_a + 1}] [s second_repl_offset]
        }
    }

    # A verified empty integrity block advances the safe truncation boundary.
    test "A torn header after an empty integrity block is truncated" {
        set base_cmd "[formatCommand set k v]#REPL:v1;id:$replid;offset:100;db:0;\r\n"
        set p1 "#HDR:v1;len:[string length $set_a];checksum:"
        set c1 [crc64 [crc64 0 $p1] ";\r\n$set_a"]
        set p2 "#HDR:v1;len:0;checksum:"
        set c2 [crc64 [crc64 $c1 $p2] ";\r\n"]
        set valid "$p1$c1;\r\n$set_a$p2$c2;\r\n"
        exec rm -rf $aof_dirpath
        create_aof $aof_dirpath "$aof_dirpath/appendonly.aof.1.base.aof" {
            append_to_aof "$base_cmd#CRC:[crc64 0 $base_cmd]\r\n"
        }
        create_aof $aof_dirpath $incr_path {append_to_aof "$valid#HDR:v1;len:10"}
        set manifest "file appendonly.aof.1.base.aof seq 1 type b integrity 1 checksum 0\nfile appendonly.aof.1.incr.aof seq 1 type i integrity 1 repl-aligned 1 repl-id $replid repl-offset 100 repl-stream-db 0\n"
        create_aof_manifest $aof_dirpath "$aof_dirpath/appendonly.aof.manifest" {
            append_to_manifest "$manifest# manifest-checksum: [crc64 0 $manifest]\n"
        }
        set overrides [concat $defaults [list dir $server_path aof-integrity-check yes aof-load-truncated yes]]
        start_server [list overrides $overrides keep_persistence true] {
            r select 0
            assert_equal [string length $valid] [file size $incr_path]
            assert_equal 1 [r get a]
            assert_equal $replid [s master_replid2]
            assert_equal [expr {100 + $len_a + 1}] [s second_repl_offset]
        }
    }

    test "aof-timestamp-enabled works end-to-end with aof-replication-alignment" {
        set ts_overrides {appendonly yes aof-replication-alignment yes aof-timestamp-enabled yes appendfsync always repl-ping-replica-period 3600}
        start_server [list overrides $ts_overrides] {
            set primary [srv 0 client]
            set primary_host [srv 0 host]
            set primary_port [srv 0 port]

            start_server [list overrides $ts_overrides] {
                set replica [srv 0 client]
                $replica replicaof $primary_host $primary_port
                $replica config rewrite
                wait_for_sync $replica
                wait_for_aof_on $replica

                $primary set ts1 a
                wait_for_ofs_sync $primary $replica
                set incr_aof [get_last_incr_aof_path $primary]
                set ts_matches [regexp -all -inline {#TS:([0-9]+)} [read_binary_file $incr_aof]]
                assert {[llength $ts_matches] >= 2}
                set ts1 [lindex $ts_matches end]
                wait_for_condition 50 100 {
                    [lindex [$primary time] 0] > $ts1
                } else {
                    fail "Clock did not advance past ts1"
                }
                $primary set ts2 b
                wait_for_ofs_sync $primary $replica
                assert_match "*#TS:*ts2*" [read_binary_file $incr_aof]

                restart_server -1 true false
                set primary [srv -1 client]
                wait_for_sync $replica
                wait_for_ofs_sync $primary $replica
                assert_equal 0 [status $primary sync_full]
                assert_equal 1 [status $primary sync_partial_ok]
                assert_equal a [$primary get ts1]
                assert_equal b [$primary get ts2]

                # Write ts3 and ts4 into the new (last) INCR file after restart, then
                # truncate to ts3 so ts4 is dropped cleanly while ts1..ts3 survive.
                $primary set ts3 c
                wait_for_ofs_sync $primary $replica
                set manifest [aof_manifest_path $primary]
                set incr_aof [get_last_incr_aof_path $primary]
                set ts3_matches [regexp -all -inline {#TS:([0-9]+)} [read_binary_file $incr_aof]]
                assert {[llength $ts3_matches] >= 2}
                set ts3 [lindex $ts3_matches end]
                wait_for_condition 50 100 {
                    [lindex [$primary time] 0] > $ts3
                } else {
                    fail "Clock did not advance past ts3"
                }
                $primary set ts4 d
                wait_for_ofs_sync $primary $replica
                assert_match "*#TS:*ts4*" [read_binary_file $incr_aof]

                catch {$primary shutdown}
                wait_for_condition [expr {$::valgrind ? 500 : 50}] 100 {
                    ![is_alive [srv -1 pid]]
                } else {
                    fail "Primary didn't exit"
                }
                set size_pre_trunc [file size $incr_aof]
                exec $::VALKEY_CHECK_AOF_BIN --truncate-to-timestamp $ts3 $manifest
                assert {[file size $incr_aof] < $size_pre_trunc}
                assert_no_match "*ts4*" [read_binary_file $incr_aof]
                exec $::VALKEY_CHECK_AOF_BIN $manifest
                restart_server -1 true false
                set primary [srv -1 client]
                wait_for_sync $replica
                wait_for_ofs_sync $primary $replica
                assert_equal a [$primary get ts1]
                assert_equal b [$primary get ts2]
                assert_equal c [$primary get ts3]
                assert_equal {} [$primary get ts4]
                assert_equal [$primary debug digest] [$replica debug digest]
            }
        }
    }

    test "Pre-PSYNC (SYNC fallback) replica does not write invalid manifest metadata" {
        start_server {overrides {save ""}} {
            r save
            set rdb_path [file join [lindex [r config get dir] 1] [lindex [r config get dbfilename] 1]]
            set rdb_data [read_binary_file $rdb_path]
        }
        set fake_port [find_available_port $::baseport $::portcount]
        set rdb_file [file join [tmpdir pre_psync_rdb] empty.rdb]
        write_binary_file $rdb_file $rdb_data
        set ready_file [file join [file dirname $rdb_file] ready]
        set fake_script [format {
            set rdb_fh [open %s rb]
            set rdb [read $rdb_fh]
            close $rdb_fh
            set srv [socket -server accept -myaddr 127.0.0.1 %d]
            proc read_resp_cmd {sock} {
                if {[gets $sock line] < 0} { return {} }
                set line [string trimright $line "\r\n"]
                if {[string index $line 0] ne "*"} { return [list $line] }
                set argc [string range $line 1 end]
                set argv {}
                for {set i 0} {$i < $argc} {incr i} {
                    if {[gets $sock bline] < 0} { return {} }
                    set blen [string range [string trimright $bline "\r\n"] 1 end]
                    set arg [read $sock $blen]
                    read $sock 2
                    lappend argv $arg
                }
                return $argv
            }
            proc accept {sock addr port} {
                global rdb
                fconfigure $sock -translation binary -buffering full -blocking 1
                while {1} {
                    set argv [read_resp_cmd $sock]
                    if {[llength $argv] == 0} { break }
                    set cmd [string toupper [lindex $argv 0]]
                    if {$cmd eq "PING"} {
                        puts -nonewline $sock "+PONG\r\n"
                        flush $sock
                    } elseif {$cmd eq "REPLCONF"} {
                        puts -nonewline $sock "+OK\r\n"
                        flush $sock
                    } elseif {$cmd eq "PSYNC"} {
                        puts -nonewline $sock "-ERR unknown command 'PSYNC'\r\n"
                        flush $sock
                    } elseif {$cmd eq "SYNC"} {
                        puts -nonewline $sock "\$[string length $rdb]\r\n$rdb"
                        puts -nonewline $sock "*3\r\n\$3\r\nSET\r\n\$7\r\nsync_k1\r\n\$2\r\nv1\r\n"
                        flush $sock
                        fconfigure $sock -blocking 0
                        fileevent $sock readable [list apply {{s} {
                            if {[eof $s]} { catch {close $s} } else { catch {read $s 4096} }
                        }} $sock]
                        return
                    } else {
                        puts -nonewline $sock "+OK\r\n"
                        flush $sock
                    }
                }
                catch {close $sock}
            }
            set fh [open %s w]
            puts $fh ready
            close $fh
            vwait forever
        } [list $rdb_file] $fake_port [list $ready_file]]
        set fake_pid [exec [info nameofexecutable] << $fake_script &]
        test_defer [list catch [list exec kill -9 $fake_pid]]
        wait_for_condition [expr {$::valgrind ? 500 : 100}] 50 {
            [file exists $ready_file]
        } else {
            fail "Fake pre-PSYNC primary didn't start"
        }

        start_server {overrides {appendonly yes aof-replication-alignment yes aof-integrity-check yes aof-use-rdb-preamble no appendfsync always}} {
            set replica [srv 0 client]
            $replica select 0
            $replica replicaof 127.0.0.1 $fake_port
            wait_for_condition [expr {$::valgrind ? 500 : 100}] 100 {
                [replica_value_matches_or_is_loading $replica sync_k1 v1]
            } else {
                fail "Replica didn't receive write from pre-PSYNC primary"
            }
            wait_for_aof_on $replica
            set manifest [aof_manifest_path $replica]
            set mcontent [read_binary_file $manifest]
            assert_no_match "*repl-id*" $mcontent
            assert_no_match "*repl-aligned*" $mcontent
            assert_no_match "*#REPL:*" [read_binary_file [get_base_aof_path $replica]]
            restart_server 0 true false
            set replica [srv 0 client]
            $replica select 0
            assert_equal v1 [$replica get sync_k1]
            exec $::VALKEY_CHECK_AOF_BIN $manifest
        }
    } {} {tls:skip}

    foreach preamble {yes no} {
        foreach integrity {no yes} {
            set overrides [list appendonly yes aof-replication-alignment yes aof-integrity-check $integrity aof-use-rdb-preamble $preamble appendfsync always repl-ping-replica-period 3600]
            start_server [list overrides $overrides] {
                set primary [srv 0 client]
                set primary_host [srv 0 host]
                set primary_port [srv 0 port]

                start_server [list overrides $overrides] {
                    set replica [srv 0 client]
                    $replica replicaof $primary_host $primary_port
                    $replica config rewrite
                    wait_for_sync $replica
                    wait_for_aof_on $primary
                    wait_for_aof_on $replica

                    test "Replica-only write suspends alignment until rewrite (preamble $preamble, integrity $integrity)" {
                        # Non-dirty commands under REPL_REPLICA do not suspend alignment.
                        $primary set base_k 1
                        wait_for_ofs_sync $primary $replica
                        set loglines [count_log_lines -1]
                        $primary eval {
                            server.set_repl(server.REPL_REPLICA)
                            server.call('GET', 'base_k')
                            server.call('DEL', 'missing_k')
                            server.call('PUBLISH', 'ch', 'hi')
                        } 0
                        verify_no_log_message -1 "*suspending AOF replication alignment*" $loglines
                        assert_equal active [status $primary aof_replication_alignment_state]
                        $primary set after_nodirty 1
                        wait_for_ofs_sync $primary $replica

                        # A dirty write sent only to replicas logs a warning and suspends
                        # alignment in-place, so a restart forces a full sync instead of
                        # diverging primary and replica.
                        set loglines [count_log_lines -1]
                        $primary eval {
                            server.set_repl(server.REPL_REPLICA)
                            server.call('SET', 'no_aof_k', '1')
                        } 0
                        wait_for_log_messages -1 {"*propagated to replicas without the AOF; suspending AOF replication alignment*"} $loglines 50 100
                        wait_for_ofs_sync $primary $replica
                        assert_equal suspended [status $primary aof_replication_alignment_state]
                        assert_equal 1 [$replica get no_aof_k]

                        $primary set after_div 1
                        wait_for_ofs_sync $primary $replica
                        set last_incr_line [last_incr_aof_entry $primary]
                        assert_match "*repl-aligned 1*" $last_incr_line
                        assert_no_match "*repl-id *" $last_incr_line
                        exec $::VALKEY_CHECK_AOF_BIN [aof_manifest_path $primary]

                        restart_server -1 true false
                        set primary [srv -1 client]
                        wait_for_sync $replica
                        wait_for_ofs_sync $primary $replica
                        wait_for_aof_on $replica
                        assert_equal 1 [status $primary sync_full]
                        assert_equal 0 [status $primary sync_partial_ok]
                        assert_equal suspended [status $primary aof_replication_alignment_state]
                        assert_equal {} [$primary get no_aof_k]
                        assert_equal {} [$replica get no_aof_k]
                        assert_equal 1 [$primary get after_div]
                        assert_equal 1 [$replica get after_div]
                        assert_equal [$primary debug digest] [$replica debug digest]

                        # After a clean BGREWRITEAOF, the new base includes the write and
                        # alignment resumes, so a restart allows partial resync.
                        $primary eval {
                            server.set_repl(server.REPL_REPLICA)
                            server.call('SET', 'recovered_k', '42')
                        } 0
                        wait_for_ofs_sync $primary $replica
                        # Keep cron from reaping the child. Capture aligned bytes from
                        # the fork, but don't publish a usable offset until success.
                        test_defer_fail [list catch [list $primary debug pause-cron 0]]
                        $primary debug pause-cron 1
                        set fork_info [$primary info replication]
                        set fork_id [getInfoProperty $fork_info master_replid]
                        set fork_offset [getInfoProperty $fork_info master_repl_offset]
                        $primary bgrewriteaof
                        $primary publish ch during_rw
                        $primary incr fork_write
                        assert_equal 1 [status $primary aof_rewrite_in_progress]
                        assert_equal suspended [status $primary aof_replication_alignment_state]
                        set incr_path [get_last_incr_aof_path $primary]
                        assert_no_match "*repl-id *" [last_incr_aof_entry $primary]
                        assert {[string first [formatCommand publish ch during_rw] [read_binary_file $incr_path]] != -1}
                        $primary debug pause-cron 0
                        wait_for_aof_on $primary
                        assert_equal active [status $primary aof_replication_alignment_state]
                        assert_equal $incr_path [get_last_incr_aof_path $primary]
                        assert_match "*repl-aligned 1 repl-id $fork_id repl-offset $fork_offset *" [last_incr_aof_entry $primary]
                        if {!$preamble} {
                            assert_resp_base_repl $primary $fork_id $fork_offset 9 $integrity
                        }
                        $primary set post_rw 1
                        wait_for_ofs_sync $primary $replica
                        exec $::VALKEY_CHECK_AOF_BIN [aof_manifest_path $primary]

                        restart_server -1 true false
                        set primary [srv -1 client]
                        wait_for_sync $replica
                        wait_for_ofs_sync $primary $replica
                        assert_equal 0 [status $primary sync_full]
                        assert_equal 1 [status $primary sync_partial_ok]
                        assert_equal 42 [$primary get recovered_k]
                        assert_equal 42 [$replica get recovered_k]
                        assert_equal 1 [$primary get fork_write]
                        assert_equal 1 [$primary get post_rw]
                        assert_equal [$primary debug digest] [$replica debug digest]
                    }

                    if {$preamble eq "yes" && $integrity eq "no"} {
                        test "Failed rewrite, write during rewrite, and pre-enable write keep alignment suspended" {
                            # 1. A failed/killed BGREWRITEAOF must not resume alignment.
                            $primary set pad1 1
                            $primary set pad2 2
                            $primary set pad3 3
                            $primary eval {
                                server.set_repl(server.REPL_REPLICA)
                                server.call('SET', 'failed_rw_k', '1')
                            } 0
                            wait_for_ofs_sync $primary $replica

                            test_defer_fail [list catch [list $primary config set rdb-key-save-delay 0]]
                            $primary config set rdb-key-save-delay 10000000
                            $primary bgrewriteaof
                            wait_for_condition 50 100 {
                                [s -1 aof_rewrite_in_progress] == 1
                            } else {
                                fail "AOF rewrite did not start"
                            }
                            catch {exec kill -9 [get_child_pid -1]}
                            waitForBgrewriteaof $primary
                            $primary config set rdb-key-save-delay 0

                            $primary set after_failed_rw 1
                            wait_for_ofs_sync $primary $replica
                            assert_equal suspended [status $primary aof_replication_alignment_state]

                            restart_server -1 true false
                            set primary [srv -1 client]
                            wait_for_sync $replica
                            wait_for_ofs_sync $primary $replica
                            wait_for_aof_on $replica
                            assert_equal 1 [status $primary sync_full]
                            assert_equal 0 [status $primary sync_partial_ok]
                            assert_equal suspended [status $primary aof_replication_alignment_state]
                            assert_equal {} [$primary get failed_rw_k]
                            assert_equal {} [$replica get failed_rw_k]
                            assert_equal [$primary debug digest] [$replica debug digest]

                            # 2. A replica-only write occurring while BGREWRITEAOF is running
                            # must keep alignment suspended even after that rewrite finishes.
                            set loglines [count_log_lines -1]
                            hold_aof_rewrite $primary
                            $primary eval {
                                server.set_repl(server.REPL_REPLICA)
                                server.call('SET', 'during_rw_k', '1')
                            } 0
                            assert_equal 1 [s -1 aof_rewrite_in_progress]
                            $primary debug pause-cron 0
                            wait_for_aof_on $primary
                            verify_no_log_message -1 "*Resuming AOF replication alignment*" $loglines

                            $primary set after_during_rw 1
                            wait_for_ofs_sync $primary $replica
                            assert_equal suspended [status $primary aof_replication_alignment_state]

                            restart_server -1 true false
                            set primary [srv -1 client]
                            wait_for_sync $replica
                            wait_for_ofs_sync $primary $replica
                            wait_for_aof_on $replica
                            assert_equal 1 [status $primary sync_full]
                            assert_equal 0 [status $primary sync_partial_ok]
                            assert_equal suspended [status $primary aof_replication_alignment_state]
                            assert_equal {} [$primary get during_rw_k]
                            assert_equal {} [$replica get during_rw_k]
                            assert_equal [$primary debug digest] [$replica debug digest]

                            # 3. Single-target writes (REPL_REPLICA and REPL_AOF) while
                            # aof-replication-alignment is disabled keep alignment suspended
                            # once enabled at runtime until a clean rewrite.
                            foreach div_mode {REPL_REPLICA REPL_AOF} {
                                test_defer_fail [list catch [list $primary config set aof-replication-alignment yes]]
                                $primary config set aof-replication-alignment no
                                wait_for_aof_on $primary
                                $primary eval "
                                    server.set_repl(server.$div_mode)
                                    server.call('SET', 'pre_enable_$div_mode', '1')
                                " 0
                                set loglines [count_log_lines -1]
                                $primary config set aof-replication-alignment yes
                                wait_for_log_messages -1 {"*AOF replication alignment will start with the next clean AOF rewrite.*"} $loglines 50 100

                                $primary set after_enable_$div_mode 1
                                wait_for_ofs_sync $primary $replica
                                assert_equal suspended [status $primary aof_replication_alignment_state]

                                restart_server -1 true false
                                set primary [srv -1 client]
                                wait_for_sync $replica
                                wait_for_ofs_sync $primary $replica
                                wait_for_aof_on $replica
                                assert_equal suspended [status $primary aof_replication_alignment_state]
                                assert_equal 1 [status $primary sync_full]
                                assert_equal 0 [status $primary sync_partial_ok]
                                assert_equal [expr {$div_mode eq "REPL_AOF"}] [$primary exists pre_enable_$div_mode]
                                assert_equal [$primary debug digest] [$replica debug digest]
                            }
                        } {} {valgrind:skip}
                    }
                }
            }
        }
    }
}

# RDB base files always record replication aux fields and loading always
# restores a recorded offset when the AOF ends at one, even with
# aof-replication-alignment no. Any unaligned incremental write after the base
# invalidates the base offset and falls back safely to a full sync.
tags {"repl aof external:skip singledb:skip cluster:skip needs:debug"} {
    foreach preamble {yes no} {
        set overrides [list appendonly yes aof-replication-alignment no aof-use-rdb-preamble $preamble]
        start_server [list overrides [concat $overrides {repl-ping-replica-period 3600}]] {
            set primary [srv 0 client]
            set primary_host [srv 0 host]
            set primary_port [srv 0 port]

            start_server [list overrides $overrides] {
                set replica [srv 0 client]
                $replica replicaof $primary_host $primary_port
                $replica config rewrite
                wait_for_sync $replica
                wait_for_aof_on $replica

                if {$preamble eq "yes"} {
                    test "Replica partially resyncs after full-sync RDB base with aof-replication-alignment no" {
                        $primary config resetstat
                        set loglines [count_log_lines 0]
                        restart_server 0 true false
                        set replica [srv 0 client]
                        verify_log_message 0 "*Restored replication ID *, offset * and DB * from the append only file*" $loglines
                        wait_for_sync $replica
                        wait_for_aof_on $replica
                        assert_equal 0 [status $primary sync_full]
                        assert_equal 1 [status $primary sync_partial_ok]
                    }

                    test "Replica and primary partially resync after RDB-base rewrite with aof-replication-alignment no" {
                        $primary select 3
                        $primary incr rdb_default_k
                        wait_for_ofs_sync $primary $replica

                        $replica bgrewriteaof
                        wait_for_aof_on $replica
                        $primary config resetstat
                        restart_replica 0
                        wait_for_sync $replica
                        wait_for_aof_on $replica
                        assert_equal 0 [status $primary sync_full]
                        assert_equal 1 [status $primary sync_partial_ok]

                        # Verify stream DB 3 was restored by writing without a DB switch.
                        $primary incr rdb_default_k
                        wait_for_ofs_sync $primary $replica
                        $replica select 3
                        assert_equal 2 [$replica get rdb_default_k]

                        # Primary restart right after RDB-base rewrite allows replica PSYNC
                        # (with shutdown-timeout 0 so shutdown doesn't emit REPLCONF GETACK *
                        # past the base offset when aof-replication-alignment is disabled).
                        $primary config set shutdown-timeout 0
                        $primary bgrewriteaof
                        wait_for_aof_on $primary
                        restart_server -1 true false
                        set primary [srv -1 client]
                        wait_for_sync $replica
                        wait_for_ofs_sync $primary $replica
                        assert_equal 0 [status $primary sync_full]
                        assert_equal 1 [status $primary sync_partial_ok]
                        assert_equal [$primary debug digest] [$replica debug digest]
                    }

                    test "Unaligned INCR write after RDB base falls back to full sync with aof-replication-alignment no" {
                        $primary bgrewriteaof
                        wait_for_aof_on $primary
                        $replica bgrewriteaof
                        wait_for_aof_on $replica

                        $primary select 3
                        $primary incr unheadered_after_base
                        wait_for_ofs_sync $primary $replica
                        assert_no_match "*#HDR:v1*" [read_binary_file [get_last_incr_aof_path $primary]]
                        assert_no_match "*#HDR:v1*" [read_binary_file [get_last_incr_aof_path $replica]]

                        # Replica restart must full sync.
                        $primary config resetstat
                        restart_server 0 true false
                        set replica [srv 0 client]
                        wait_for_sync $replica
                        wait_for_aof_on $replica
                        assert_equal 1 [status $primary sync_full]
                        assert_equal 0 [status $primary sync_partial_ok]

                        # Primary restart after an unaligned INCR write must also full sync.
                        $primary incr unheadered_after_base2
                        wait_for_ofs_sync $primary $replica
                        restart_server -1 true false
                        set primary [srv -1 client]
                        wait_for_sync $replica
                        wait_for_aof_on $replica
                        assert_equal 1 [status $primary sync_full]
                        assert_equal 0 [status $primary sync_partial_ok]
                        assert_equal [$primary debug digest] [$replica debug digest]
                    }
                } else {
                    test "RESP base omits its replication footer with aof-replication-alignment no" {
                        $primary set resp_base_k 1
                        wait_for_ofs_sync $primary $replica
                        $primary bgrewriteaof
                        wait_for_aof_on $primary
                        $replica bgrewriteaof
                        wait_for_aof_on $replica

                        assert_no_match "*#REPL:*" [read_binary_file [get_base_aof_path $primary]]
                        assert_no_match "*#REPL:*" [read_binary_file [get_base_aof_path $replica]]

                        $primary config resetstat
                        restart_server 0 true false
                        set replica [srv 0 client]
                        wait_for_sync $replica
                        wait_for_aof_on $replica
                        assert_equal 1 [status $primary sync_full]
                        assert_equal 0 [status $primary sync_partial_ok]

                        restart_server -1 true false
                        set primary [srv -1 client]
                        wait_for_sync $replica
                        wait_for_aof_on $replica
                        assert_equal 1 [status $primary sync_full]
                        assert_equal 0 [status $primary sync_partial_ok]
                        assert_equal [$primary debug digest] [$replica debug digest]
                    }
                }
            }
        }
    }
}

# bio-aof-offload-enabled with appendfsync always offloads primary AOF writes to
# a BIO thread (zero-copy with optional #TS: or #HDR:v1;ts: framing); verify
# aof-replication-alignment works with and without aof-integrity-check so
# replicas partially resync after clean shutdown and crash, and
# --truncate-to-timestamp works on BIO-framed #TS: lines.
tags {"repl aof external:skip singledb:skip cluster:skip needs:debug"} {
    foreach integrity {no yes} {
        set overrides [list appendonly yes appendfsync always bio-aof-offload-enabled yes \
            aof-replication-alignment yes aof-timestamp-enabled yes aof-integrity-check $integrity \
            repl-ping-replica-period 3600]
        start_server [list overrides $overrides keep_persistence true] {
            set primary [srv 0 client]
            set primary_host [srv 0 host]
            set primary_port [srv 0 port]

            start_server [list overrides [list appendonly yes aof-replication-alignment yes aof-integrity-check $integrity]] {
                set replica [srv 0 client]
                $replica replicaof $primary_host $primary_port
                $replica config rewrite
                wait_for_sync $replica
                wait_for_aof_on $replica

                test "Primary with bio-aof-offload-enabled (integrity=$integrity) frames timestamps, aligns AOF, and allows PSYNC and --truncate-to-timestamp" {
                    assert_equal 1 [getInfoProperty [$primary info debug] reply_blocking_enabled]
                    assert_equal active [s -1 aof_replication_alignment_state]

                    # In one flush, a write in DB 2 and then a PUBLISH from DB 4, which
                    # enters the aligned replication/AOF stream on the primary.
                    set rd [valkey_deferring_client -1]
                    test_defer [list catch [list $rd close]]
                    $rd write [formatCommand select 2][formatCommand incr offload_k][formatCommand select 4][formatCommand publish offload_ch msg]
                    $rd flush
                    for {set i 0} {$i < 4} {incr i} {$rd read}
                    $rd close
                    wait_for_condition 50 100 {
                        [s -1 aof_buffer_length] == 0 && [s -1 aof_offload_flush_in_flight_ms] == 0
                    } else {
                        fail "Offloaded AOF flush did not complete"
                    }
                    assert_match "*[formatCommand SELECT 4][formatCommand publish offload_ch msg]" [read_binary_file [get_last_incr_aof_path $primary]]

                    set t0 [lindex [$primary time] 0]
                    wait_for_condition 50 100 {[lindex [$primary time] 0] > $t0} else {
                        fail "Clock did not advance"
                    }
                    $primary select 2
                    $primary incr offload_k
                    wait_for_ofs_sync $primary $replica
                    wait_for_condition 50 100 {
                        [s -1 aof_buffer_length] == 0 && [s -1 aof_offload_flush_in_flight_ms] == 0
                    } else {
                        fail "Offloaded AOF flush did not complete"
                    }
                    set incr_aof [read_binary_file [get_last_incr_aof_path $primary]]
                    if {$integrity eq "yes"} {
                        assert_match "*#HDR:v1;*;ts:*;checksum:*" $incr_aof
                        assert_no_match "*#TS:*" $incr_aof
                        assert_no_match "*replid:*" $incr_aof
                        set ts_re {;ts:([0-9]+);}
                    } else {
                        assert_no_match "*#HDR:v1*" $incr_aof
                        set ts_re {#TS:([0-9]+)}
                    }
                    set ts_matches [regexp -all -inline $ts_re $incr_aof]
                    assert {[llength $ts_matches] >= 4}
                    assert {[lindex $ts_matches end] > [lindex $ts_matches 1]}
                    assert_match "*repl-aligned 1 repl-id * repl-offset *" [read_binary_file [aof_manifest_path $primary]]

                    # Clean primary shutdown + restart -> replica partially resyncs.
                    restart_server -1 true false
                    set primary [srv -1 client]
                    wait_for_sync $replica
                    assert_equal 0 [status $primary sync_full]
                    assert_equal 1 [status $primary sync_partial_ok]

                    # Crash (kill -9) after offloaded write -> replica partially resyncs.
                    $primary select 2
                    $primary incr offload_k
                    wait_for_ofs_sync $primary $replica
                    wait_for_condition 50 100 {
                        [s -1 aof_offload_flush_in_flight_ms] == 0
                    } else {
                        fail "Offloaded AOF flush still in flight"
                    }
                    restart_killed_server -1
                    set primary [srv -1 client]
                    wait_for_sync $replica
                    assert_equal 0 [status $primary sync_full]
                    assert_equal 1 [status $primary sync_partial_ok]
                    assert_equal [$primary debug digest] [$replica debug digest]

                    # Post-restart BIO-offloaded #TS: framing (integrity=no) supports
                    # --truncate-to-timestamp via the manifest.
                    if {$integrity eq "no"} {
                        $primary select 2
                        $primary incr offload_k
                        wait_for_ofs_sync $primary $replica
                        wait_for_condition 50 100 {
                            [s -1 aof_buffer_length] == 0 && [s -1 aof_offload_flush_in_flight_ms] == 0
                        } else {
                            fail "Offloaded AOF flush did not complete"
                        }
                        set incr_path2 [get_last_incr_aof_path $primary]
                        set ts_post [regexp -all -inline {#TS:([0-9]+)} [read_binary_file $incr_path2]]
                        assert {[llength $ts_post] >= 2}
                        set ts3 [lindex $ts_post end]
                        wait_for_condition 50 100 {[lindex [$primary time] 0] > $ts3} else {
                            fail "Clock did not advance past ts3"
                        }
                        $primary incr offload_k
                        wait_for_ofs_sync $primary $replica
                        wait_for_condition 50 100 {
                            [s -1 aof_buffer_length] == 0 && [s -1 aof_offload_flush_in_flight_ms] == 0
                        } else {
                            fail "Offloaded AOF flush did not complete"
                        }
                        set ts_post2 [regexp -all -inline {#TS:([0-9]+)} [read_binary_file $incr_path2]]
                        assert {[lindex $ts_post2 end] > $ts3}

                        set manifest [aof_manifest_path $primary]
                        sigkill_server -1
                        set output [exec $::VALKEY_CHECK_AOF_BIN --truncate-to-timestamp $ts3 $manifest]
                        assert_match "*Successfully truncated*" $output

                        restart_server -1 true false
                        set primary [srv -1 client]
                        $primary select 2
                        assert_equal 4 [$primary get offload_k]
                        assert_match "*All AOF files and manifest are valid*" [exec $::VALKEY_CHECK_AOF_BIN $manifest]
                    }
                } {} {valgrind:skip}
            }
        }
    }
}
