# Integration tests for aof-replication-alignment unified (PR 1: unified primary
# replication/AOF stream, BGREWRITEAOF-scoped `repl-aligned 1` lifecycle,
# integrity-protected `ts:` in `#HDR:v1`, AOF replay skip list, and #3381 offload).

# Parse every #HDR:v1 block in a unified INCR file and verify:
# 1. No #TS: annotations appear anywhere (timestamps are carried in `#HDR:v1` `ts:`).
# 2. Every non-empty block's payload aligns 1:1 with replication offsets:
#    block_start = reploff - len + 1 == prev_reploff + 1 (contiguous).
#    Zero-length shutdown headers (len:0) keep reploff == prev_reploff.
# 3. If expect_ts is 1, at least one `#HDR:v1` header carries `ts:<unixtime>;`.
# Returns [list block_count first_start last_reploff ts_list].
proc verify_unified_incr_file {filepath {expect_ts 0}} {
    set fp [open $filepath r]
    fconfigure $fp -translation binary
    set content [read $fp]
    close $fp

    set pos 0
    set total [string length $content]
    set blocks 0
    set first_start -1
    set prev_reploff -1
    set ts_list {}

    while {$pos < $total} {
        set nl [string first "\r\n" $content $pos]
        if {$nl == -1} {
            fail "Unterminated line at byte $pos in $filepath"
        }
        set line [string range $content $pos [expr {$nl - 1}]]
        set pos [expr {$nl + 2}]

        if {[string match "#TS:*" $line]} {
            fail "Unexpected #TS: annotation in unified INCR file $filepath: $line"
        }
        if {![string match "#HDR:v1;*" $line]} {
            fail "Expected #HDR:v1 line at offset $pos in $filepath, got: $line"
        }
        if {![regexp {;len:([0-9]+);} $line -> blk_len]} {
            fail "Missing len field in header: $line"
        }
        if {![regexp {;reploff:([0-9]+);} $line -> blk_reploff]} {
            fail "Missing reploff field in header: $line"
        }
        if {[regexp {;ts:([0-9]+);} $line -> blk_ts]} {
            lappend ts_list $blk_ts
        }
        if {$pos + $blk_len > $total} {
            fail "Block payload extends past EOF in $filepath"
        }
        if {$blk_len > 0} {
            set payload [string range $content $pos [expr {$pos + $blk_len - 1}]]
            if {[string first "\r\n#TS:" $payload] != -1 || [string match "#TS:*" $payload]} {
                fail "Found #TS: inside unified block payload in $filepath"
            }
            set blk_start [expr {$blk_reploff - $blk_len + 1}]
            if {$prev_reploff != -1} {
                assert_equal [expr {$prev_reploff + 1}] $blk_start
            } else {
                set first_start $blk_start
            }
            set prev_reploff $blk_reploff
            set pos [expr {$pos + $blk_len}]
        } else {
            if {$prev_reploff != -1} {
                assert_equal $prev_reploff $blk_reploff
            } else {
                set prev_reploff $blk_reploff
            }
        }
        incr blocks
    }

    assert {$blocks > 0}
    if {$expect_ts} {
        assert {[llength $ts_list] > 0}
    }
    return [list $blocks $first_start $prev_reploff $ts_list]
}

proc read_manifest_lines {dir} {
    set mpath [file join $dir appendonlydir appendonly.aof.manifest]
    set fp [open $mpath r]
    set data [read $fp]
    close $fp
    set lines {}
    foreach l [split $data "\n"] {
        set l [string trim $l]
        if {$l ne "" && ![string match "#*" $l]} {
            lappend lines $l
        }
    }
    return $lines
}

proc get_incr_entries_from_manifest {dir} {
    set res {}
    foreach l [read_manifest_lines $dir] {
        if {[regexp {^file ([^ ]+) seq ([0-9]+) type i(.*)$} $l -> fname seq rest]} {
            set is_unified [expr {[string first "repl-aligned 1" $rest] != -1}]
            lappend res [list $fname $seq $is_unified]
        }
    }
    return $res
}

proc is_aof_rewrite_idle {client} {
    set pinfo [$client info persistence]
    return [expr {[regexp {aof_rewrite_scheduled:0\r\n} $pinfo] &&
                  [regexp {aof_rewrite_in_progress:0\r\n} $pinfo]}]
}

proc wait_for_no_aof_rewrite {client} {
    wait_for_condition 100 100 {
        [is_aof_rewrite_idle $client]
    } else {
        fail "AOF rewrite did not finish"
    }
}

tags {"aof-unified-stream aof repl external:skip singledb:skip cluster:skip needs:debug"} {
    foreach integrity {no yes} {
        test "Unified alignment writes 1:1 reploff INCR blocks and verifies with valkey-check-aof (integrity $integrity)" {
            start_server [list overrides [list appendonly yes appendfsync always \
                aof-replication-alignment unified aof-integrity-check $integrity \
                repl-ping-replica-period 3600] keep_persistence true] {
                set primary [srv 0 client]
                set primary_host [srv 0 host]
                set primary_port [srv 0 port]
                set primary_dir [lindex [$primary config get dir] 1]

                assert_equal unified [lindex [$primary config get aof-replication-alignment] 1]

                start_server {overrides {appendonly no}} {
                    set replica [srv 0 client]
                    $replica replicaof $primary_host $primary_port
                    wait_for_sync $replica

                    $primary set k1 v1
                    $primary publish ch1 hello
                    $primary spublish sch1 shardhello
                    $primary select 2
                    $primary set db2k db2v
                    $primary multi
                    $primary set m1 mv1
                    $primary publish ch2 inmulti
                    $primary set m2 mv2
                    $primary exec
                    $primary select 0
                    $primary wait 1 5000

                    wait_for_ofs_sync $primary $replica
                    set expected_digest [$primary debug digest]
                    set primary_off [status $primary master_repl_offset]

                    # Verify manifest marks the INCR file `repl-aligned 1` and all
                    # blocks satisfy exact [reploff - len + 1 .. reploff] contiguity.
                    set incrs [get_incr_entries_from_manifest $primary_dir]
                    assert_equal 1 [llength $incrs]
                    lassign [lindex $incrs 0] incr_name _ is_unified
                    assert_equal 1 $is_unified

                    set incr_path [file join $primary_dir appendonlydir $incr_name]
                    lassign [verify_unified_incr_file $incr_path 0] blocks _ last_off _
                    assert_equal $primary_off $last_off

                    # valkey-check-aof must accept the manifest and unified INCR file.
                    set manifest_path [file join $primary_dir appendonlydir appendonly.aof.manifest]
                    set out [exec $::VALKEY_CHECK_AOF_BIN $manifest_path]
                    assert_match {*is valid*} $out

                    # Restart primary twice: first after writes, second with 0 writes
                    # (testing len:0 shutdown header persisting the post-restart replid).
                    restart_server -1 true false
                    set primary [srv -1 client]
                    wait_for_condition 50 100 {
                        [status $replica master_link_status] eq "up"
                    } else {
                        fail "Replica did not reconnect after first primary restart"
                    }
                    assert_equal $expected_digest [$primary debug digest]
                    assert_equal 0 [status $primary sync_full]
                    assert_equal 1 [status $primary sync_partial_ok]

                    # Second restart with 0 writes: replica already adopted the new replid,
                    # so the len:0 shutdown header must allow PSYNC again without full sync.
                    restart_server -1 true false
                    set primary [srv -1 client]
                    wait_for_condition 50 100 {
                        [status $replica master_link_status] eq "up"
                    } else {
                        fail "Replica did not reconnect after second 0-write restart"
                    }
                    assert_equal $expected_digest [$primary debug digest]
                    assert_equal 0 [status $primary sync_full]
                    assert_equal 1 [status $primary sync_partial_ok]

                    # INCR file must remain valid unified format after both restarts.
                    set incrs [get_incr_entries_from_manifest $primary_dir]
                    lassign [lindex $incrs end] incr_name _ is_unified
                    assert_equal 1 $is_unified
                    verify_unified_incr_file [file join $primary_dir appendonlydir $incr_name] 0
                    set out [exec $::VALKEY_CHECK_AOF_BIN $manifest_path]
                    assert_match {*is valid*} $out
                }
            }
        }
    }

    test "Unified alignment with aof-timestamp-enabled records checksum-protected ts: in #HDR:v1" {
        start_server {overrides {appendonly yes appendfsync always aof-replication-alignment unified \
            aof-integrity-check yes aof-timestamp-enabled yes repl-ping-replica-period 3600} keep_persistence true} {
            set primary [srv 0 client]
            set primary_host [srv 0 host]
            set primary_port [srv 0 port]
            set primary_dir [lindex [$primary config get dir] 1]

            start_server {overrides {appendonly no}} {
                set replica [srv 0 client]
                $replica replicaof $primary_host $primary_port
                wait_for_sync $replica

                $primary set ts1 a
                set start_sec [lindex [$primary time] 0]
                wait_for_condition 50 100 {
                    [lindex [$primary time] 0] > $start_sec
                } else {
                    fail "Server clock did not advance to the next second"
                }
                $primary set ts2 b
                $primary publish tsch msg
                wait_for_ofs_sync $primary $replica
                set primary_off [status $primary master_repl_offset]

                set incrs [get_incr_entries_from_manifest $primary_dir]
                assert_equal 1 [llength $incrs]
                lassign [lindex $incrs 0] incr_name _ is_unified
                assert_equal 1 $is_unified

                set incr_path [file join $primary_dir appendonlydir $incr_name]
                lassign [verify_unified_incr_file $incr_path 1] blocks _ last_off ts_list
                assert {[llength $ts_list] >= 2}
                assert_equal $primary_off $last_off

                set manifest_path [file join $primary_dir appendonlydir appendonly.aof.manifest]
                set out [exec $::VALKEY_CHECK_AOF_BIN $manifest_path]
                assert_match {*is valid*} $out

                # Restart and verify PSYNC works with inline ts: headers.
                restart_server -1 true false
                set primary [srv -1 client]
                wait_for_condition 50 100 {
                    [status $replica master_link_status] eq "up"
                } else {
                    fail "Replica did not reconnect after restart"
                }
                assert_equal a [$primary get ts1]
                assert_equal b [$primary get ts2]
                assert_equal 0 [status $primary sync_full]
                assert_equal 1 [status $primary sync_partial_ok]

                # Shut down primary before running offline valkey-check-aof truncation tests.
                catch {$primary shutdown}
                wait_for_condition 50 100 {
                    ![is_alive [srv -1 pid]]
                } else {
                    fail "Primary did not shut down"
                }

                # Verify tampering with a ts: digit fails integrity check rather than truncating.
                set fp [open $incr_path r]
                fconfigure $fp -translation binary
                set orig_data [read $fp]
                close $fp
                set ts1 [lindex $ts_list 0]
                set ts2 [lindex $ts_list 1]
                assert {$ts2 > $ts1}

                set tampered_ts [expr {$ts1 + 9999}]
                regsub "ts:$ts1;" $orig_data "ts:$tampered_ts;" tampered_data
                assert_not_equal $orig_data $tampered_data
                set fp [open $incr_path w]
                fconfigure $fp -translation binary
                puts -nonewline $fp $tampered_data
                close $fp
                catch {exec $::VALKEY_CHECK_AOF_BIN --truncate-to-timestamp $ts1 $manifest_path} err
                assert_match {*checksum mismatch*} $err

                # Restore original file and verify valid --truncate-to-timestamp truncates ts2 block.
                set fp [open $incr_path w]
                fconfigure $fp -translation binary
                puts -nonewline $fp $orig_data
                close $fp
                set out [exec $::VALKEY_CHECK_AOF_BIN --truncate-to-timestamp $ts1 $manifest_path]
                assert_match {*Successfully truncated*} $out
                set out [exec $::VALKEY_CHECK_AOF_BIN $manifest_path]
                assert_match {*is valid*} $out

                restart_server -1 true false
                set primary [srv -1 client]
                assert_equal a [$primary get ts1]
                assert_equal {} [$primary get ts2]
            }
        }
    }

    test "Unified AOF replay skips PUBLISH/SPUBLISH even with active subscriber during DEBUG LOADAOF" {
        start_server {overrides {appendonly yes appendfsync always aof-replication-alignment unified}} {
            set primary [srv 0 client]
            set primary_host [srv 0 host]
            set primary_port [srv 0 port]

            set primary_dir [lindex [$primary config get dir] 1]

            # Create backlog via a brief replica so standalone PUBLISH enters the replication stream.
            start_server {overrides {appendonly no}} {
                set replica [srv 0 client]
                $replica replicaof $primary_host $primary_port
                wait_for_sync $replica

                $primary set keepkey keepval
                $primary publish replay_ch ghost_msg
                $primary spublish replay_sch ghost_smsg
                $primary multi
                $primary set keepm1 v1
                $primary publish replay_ch ghost_multi_msg
                $primary exec
                wait_for_ofs_sync $primary $replica
            }

            # Verify PUBLISH and SPUBLISH actually landed in the unified INCR file on disk.
            set incrs [get_incr_entries_from_manifest $primary_dir]
            set incr_path [file join $primary_dir appendonlydir [lindex [lindex $incrs 0] 0]]
            set fp [open $incr_path r]
            fconfigure $fp -translation binary
            set raw_pub [read $fp]
            close $fp
            assert {[string first "ghost_msg" $raw_pub] != -1}
            assert {[string first "ghost_smsg" $raw_pub] != -1}

            set sub [valkey_deferring_client]
            $sub subscribe replay_ch
            assert_equal {subscribe replay_ch 1} [$sub read]
            set ssub [valkey_deferring_client]
            $ssub ssubscribe replay_sch
            assert_equal {ssubscribe replay_sch 1} [$ssub read]

            assert_equal OK [$primary debug loadaof]
            assert_equal keepval [$primary get keepkey]
            assert_equal v1 [$primary get keepm1]

            # Send fresh sentinel messages; subscribers must receive ONLY them (no ghost messages).
            $primary publish replay_ch live_sentinel
            assert_equal {message replay_ch live_sentinel} [$sub read]
            $primary spublish replay_sch live_ssentinel
            assert_equal {smessage replay_sch live_ssentinel} [$ssub read]
            $sub close
            $ssub close
        }
    }

    test "Unified AOF replays canonical PING cleanly even with rename-command PING disabled" {
        start_server {overrides {appendonly yes appendfsync always aof-replication-alignment unified \
            rename-command {PING ""} repl-ping-replica-period 3600} keep_persistence true} {
            set primary [srv 0 client]
            set primary_dir [lindex [$primary config get dir] 1]

            $primary set before_ping v1
            $primary debug replicate ping
            $primary set after_ping v2

            # Verify PING actually landed in the unified INCR file.
            set incrs [get_incr_entries_from_manifest $primary_dir]
            set incr_path [file join $primary_dir appendonlydir [lindex [lindex $incrs 0] 0]]
            set fp [open $incr_path r]
            fconfigure $fp -translation binary
            set raw [read $fp]
            close $fp
            assert {[string first "\$4\r\nPING\r\n" $raw] != -1 || [string first "\$4\r\nping\r\n" $raw] != -1}

            restart_server 0 true false
            set primary [srv 0 client]
            assert_equal v1 [$primary get before_ping]
            assert_equal v2 [$primary get after_ping]
        }
    }

    test "Multi-DB BGREWRITEAOF emits SELECT into new unified INCR and PING-only INCR preserves DB" {
        start_server {overrides {appendonly yes appendfsync always aof-replication-alignment unified \
            aof-integrity-check yes repl-ping-replica-period 3600} keep_persistence true} {
            set primary [srv 0 client]
            set primary_host [srv 0 host]
            set primary_port [srv 0 port]
            set primary_dir [lindex [$primary config get dir] 1]

            start_server {overrides {appendonly no}} {
                set replica [srv 0 client]
                $replica replicaof $primary_host $primary_port
                wait_for_sync $replica

                $primary select 3
                $primary set before_rw v1
                $primary bgrewriteaof
                waitForBgrewriteaof $primary

                # First write after rewrite must emit SELECT 3 into the new unified INCR file.
                $primary set after_rw v2
                wait_for_ofs_sync $primary $replica

                set incrs [get_incr_entries_from_manifest $primary_dir]
                assert_equal 1 [llength $incrs]
                lassign [lindex $incrs 0] incr_name _ is_unified
                assert_equal 1 $is_unified
                set post_rw_incr [file join $primary_dir appendonlydir $incr_name]
                verify_unified_incr_file $post_rw_incr 0
                set fp [open $post_rw_incr r]
                fconfigure $fp -translation binary
                set post_rw_raw [read $fp]
                close $fp
                assert {[string first "\$6\r\nSELECT\r\n\$1\r\n3\r\n" $post_rw_raw] != -1}

                # Trigger a second rewrite followed by only a PING (no DB writes).
                $primary bgrewriteaof
                waitForBgrewriteaof $primary
                $primary debug replicate ping
                wait_for_ofs_sync $primary $replica

                restart_server -1 true false
                set primary [srv -1 client]
                wait_for_condition 50 100 {
                    [status $replica master_link_status] eq "up"
                } else {
                    fail "Replica did not reconnect"
                }
                $primary select 3
                assert_equal v1 [$primary get before_rw]
                assert_equal v2 [$primary get after_rw]
                assert_equal 0 [status $primary sync_full]
                assert_equal 1 [status $primary sync_partial_ok]

                # Subsequent write in DB 3 must replicate to DB 3 on the PSYNCed replica.
                $primary set after_ping_restart v3
                wait_for_ofs_sync $primary $replica
                $replica select 3
                assert_equal v3 [$replica get after_ping_restart]
            }
        }
    }

    test "Unified primary advances exact byte offsets without repl_backlog and preserves replid across TTL" {
        start_server {overrides {appendonly yes appendfsync always aof-replication-alignment unified \
            repl-backlog-ttl 1}} {
            set primary [srv 0 client]
            set primary_host [srv 0 host]
            set primary_port [srv 0 port]
            set primary_dir [lindex [$primary config get dir] 1]

            assert_equal 0 [status $primary repl_backlog_active]
            set id0 [status $primary master_replid]

            $primary set solo1 value1
            $primary set solo2 value2
            set off1 [status $primary master_repl_offset]
            # Exact RESP byte lengths (>> 2 commands).
            assert {$off1 > 50}

            set incrs [get_incr_entries_from_manifest $primary_dir]
            assert_equal 1 [llength $incrs]
            lassign [lindex $incrs 0] incr_name _ is_unified
            assert_equal 1 $is_unified
            lassign [verify_unified_incr_file [file join $primary_dir appendonlydir $incr_name] 0] _ _ last_off _
            assert_equal $off1 $last_off

            # Connect a replica (triggers createReplicationBacklog): replid must NOT change.
            start_server {overrides {appendonly no}} {
                set replica [srv 0 client]
                $replica replicaof $primary_host $primary_port
                wait_for_sync $replica
                assert_equal $id0 [status $primary master_replid]
                $primary set with_rep val
                wait_for_ofs_sync $primary $replica
            }

            # Wait for repl-backlog-ttl expiry: replid must STILL be preserved in unified mode.
            wait_for_condition 50 100 {
                [status $primary repl_backlog_active] == 0
            } else {
                fail "repl_backlog did not expire"
            }
            assert_equal $id0 [status $primary master_replid]

            # Turning unified mode off schedules a rewrite; once the rewrite opens
            # a non-unified INCR file without a backlog, replid rotates (split-brain safety).
            $primary config set aof-replication-alignment no
            wait_for_condition 50 100 {
                [status $primary master_replid] ne $id0
            } else {
                fail "replid did not rotate after leaving unified mode without backlog"
            }
            wait_for_no_aof_rewrite $primary
        }
    }

    test "CONFIG SET appendonly yes (AOF_WAIT_REWRITE) produces repl-aligned 1 INCR file" {
        start_server {overrides {appendonly no appendfsync always aof-replication-alignment unified}} {
            set primary [srv 0 client]
            set primary_dir [lindex [$primary config get dir] 1]

            $primary set pre_aof v0
            $primary config set appendonly yes
            $primary set during_init v1
            waitForBgrewriteaof $primary
            $primary set post_init v2

            set incrs [get_incr_entries_from_manifest $primary_dir]
            assert_equal 1 [llength $incrs]
            lassign [lindex $incrs 0] incr_name _ is_unified
            assert_equal 1 $is_unified
            lassign [verify_unified_incr_file [file join $primary_dir appendonlydir $incr_name] 0] _ _ last_off _
            assert_equal [status $primary master_repl_offset] $last_off
        }
    }

    test "Runtime CONFIG SET toggles apply cleanly via BGREWRITEAOF (including mid-rewrite)" {
        start_server {overrides {appendonly yes appendfsync always aof-replication-alignment no \
            aof-integrity-check yes} keep_persistence true} {
            set primary [srv 0 client]
            set primary_dir [lindex [$primary config get dir] 1]

            $primary set non_unif_1 a
            set incrs [get_incr_entries_from_manifest $primary_dir]
            assert_equal 1 [llength $incrs]
            assert_equal 0 [lindex [lindex $incrs 0] 2]

            # Toggle no -> unified: schedules BGREWRITEAOF, applying repl-aligned 1 on new INCR.
            set rw_before [status $primary aof_rewrites]
            $primary config set aof-replication-alignment unified
            wait_for_condition 100 100 {
                [status $primary aof_rewrites] > $rw_before &&
                [status $primary aof_rewrite_in_progress] == 0
            } else {
                fail "Scheduled rewrite for no -> unified did not complete"
            }
            $primary set unif_1 b
            $primary set unif_2 c
            set incrs [get_incr_entries_from_manifest $primary_dir]
            assert_equal 1 [llength $incrs]
            assert_equal 1 [lindex [lindex $incrs 0] 2]
            lassign [lindex $incrs 0] u_name _ _
            lassign [verify_unified_incr_file [file join $primary_dir appendonlydir $u_name] 0] _ _ last_off _
            assert_equal [status $primary master_repl_offset] $last_off

            # Toggle unified -> offset: schedules BGREWRITEAOF, applying repl-aligned 0 on new INCR.
            set rw_before [status $primary aof_rewrites]
            $primary config set aof-replication-alignment offset
            wait_for_condition 100 100 {
                [status $primary aof_rewrites] > $rw_before &&
                [status $primary aof_rewrite_in_progress] == 0
            } else {
                fail "Scheduled rewrite for unified -> offset did not complete"
            }
            $primary set non_unif_2 d
            set incrs [get_incr_entries_from_manifest $primary_dir]
            assert_equal 1 [llength $incrs]
            assert_equal 0 [lindex [lindex $incrs 0] 2]

            # Mid-rewrite toggle: slow the RDB base rewrite with enough keys that it
            # remains in progress across CONFIG SET, confirming a follow-up rewrite
            # applies repl-aligned 1 cleanly.
            for {set i 0} {$i < 15} {incr i} {
                $primary set pad_$i val_$i
            }
            set rw_before_mid [status $primary aof_rewrites]
            $primary config set rdb-key-save-delay 200000
            $primary bgrewriteaof
            wait_for_condition 50 50 {
                [status $primary aof_rewrite_in_progress] == 1
            } else {
                fail "BGREWRITEAOF did not start"
            }
            $primary set mid_rw_before_toggle x
            $primary config set aof-replication-alignment unified
            assert_equal 1 [status $primary aof_rewrite_in_progress]
            $primary set mid_rw_after_toggle y
            $primary config set rdb-key-save-delay 0
            wait_for_condition 100 100 {
                [status $primary aof_rewrites] == $rw_before_mid + 2 &&
                [status $primary aof_rewrite_scheduled] == 0 &&
                [status $primary aof_rewrite_in_progress] == 0
            } else {
                fail "Follow-up rewrite after mid-rewrite toggle did not complete"
            }
            $primary set post_toggle z

            set incrs [get_incr_entries_from_manifest $primary_dir]
            assert_equal 1 [llength $incrs]
            assert_equal 1 [lindex [lindex $incrs 0] 2]
            verify_unified_incr_file [file join $primary_dir appendonlydir [lindex [lindex $incrs 0] 0]] 0

            set manifest_path [file join $primary_dir appendonlydir appendonly.aof.manifest]
            set out [exec $::VALKEY_CHECK_AOF_BIN $manifest_path]
            assert_match {*is valid*} $out

            restart_server 0 true false
            set primary [srv 0 client]
            assert_equal a [$primary get non_unif_1]
            assert_equal b [$primary get unif_1]
            assert_equal c [$primary get unif_2]
            assert_equal d [$primary get non_unif_2]
            assert_equal x [$primary get mid_rw_before_toggle]
            assert_equal y [$primary get mid_rw_after_toggle]
            assert_equal z [$primary get post_toggle]
        }
    }

    test "REPL_AOF and REPL_REPLICA symmetrically suspend unified mode until BGREWRITEAOF completes" {
        start_server {overrides {appendonly yes appendfsync always aof-replication-alignment unified \
            aof-integrity-check yes repl-ping-replica-period 3600} keep_persistence true} {
            set primary [srv 0 client]
            set primary_host [srv 0 host]
            set primary_port [srv 0 port]
            set primary_dir [lindex [$primary config get dir] 1]

            start_server {overrides {appendonly no}} {
                set replica [srv 0 client]
                $replica replicaof $primary_host $primary_port
                wait_for_sync $replica

                $primary set u_before 1
                wait_for_ofs_sync $primary $replica

                # REPL_AOF (NO_REPLICAS): suspends unified mode and reploff recording
                # until BGREWRITEAOF completes, so a restart before rewrite forces full sync.
                $primary select 3
                $primary eval {server.set_repl(server.REPL_AOF); redis.call('SET', 'aof_only', 'yes')} 0
                $primary set after_aof_only 2
                wait_for_ofs_sync $primary $replica

                # Restart before rewrite: replica must full-sync (cannot skip aof_only)
                # and aof_only must survive in DB 3 (including via DEBUG LOADAOF).
                restart_server -1 true false
                set primary [srv -1 client]
                wait_for_condition 50 100 {
                    [status $replica master_link_status] eq "up"
                } else {
                    fail "Replica did not reconnect after REPL_AOF restart"
                }
                assert_equal 1 [status $primary sync_full]
                $primary select 3
                assert_equal yes [$primary get aof_only]
                assert_equal 2 [$primary get after_aof_only]
                $replica select 3
                assert_equal yes [$replica get aof_only]

                # DEBUG LOADAOF must also restore DB 3 cleanly.
                assert_equal OK [$primary debug loadaof]
                $primary select 3
                assert_equal yes [$primary get aof_only]
                assert_equal 2 [$primary get after_aof_only]

                # REPL_REPLICA (NO_AOF): suspends unified mode until BGREWRITEAOF completes.
                $primary select 0
                $primary eval {server.set_repl(server.REPL_REPLICA); redis.call('SET', 'repl_only', '1')} 0
                $primary set while_suspended 3

                $primary bgrewriteaof
                waitForBgrewriteaof $primary
                wait_for_no_aof_rewrite $primary
                $primary set post_recovery 4
                wait_for_ofs_sync $primary $replica

                set incrs [get_incr_entries_from_manifest $primary_dir]
                set last_entry [lindex $incrs end]
                assert_equal 1 [lindex $last_entry 2]
                verify_unified_incr_file [file join $primary_dir appendonlydir [lindex $last_entry 0]] 0

                restart_server -1 true false
                set primary [srv -1 client]
                wait_for_condition 50 100 {
                    [status $replica master_link_status] eq "up"
                } else {
                    fail "Replica did not reconnect after post-recovery restart"
                }
                assert_equal 0 [status $primary sync_full]
                assert_equal 1 [status $primary sync_partial_ok]
                assert_equal 1 [$primary get u_before]
                $primary select 0
                assert_equal 1 [$primary get repl_only]
                assert_equal 3 [$primary get while_suspended]
                assert_equal 4 [$primary get post_recovery]

                # Busy divergence recovery: writes arriving during the recovery
                # BGREWRITEAOF leave the new INCR file non-aligned, resume offset-mode
                # reploff recording immediately, and must NOT trigger a back-to-back
                # second BGREWRITEAOF; the next regular rewrite re-enables unified.
                for {set i 0} {$i < 12} {incr i} {
                    $primary set busy_pad_$i $i
                }
                $primary eval {server.set_repl(server.REPL_REPLICA); redis.call('SET', 'repl_only_2', '1')} 0
                set rw_before [status $primary aof_rewrites]
                $primary config set rdb-key-save-delay 200000
                $primary bgrewriteaof
                wait_for_condition 50 50 {
                    [status $primary aof_rewrite_in_progress] == 1
                } else {
                    fail "Divergence recovery rewrite did not start"
                }
                $primary set during_busy_recovery 5
                assert_equal 1 [status $primary aof_rewrite_in_progress]
                $primary config set rdb-key-save-delay 0
                wait_for_condition 100 100 {
                    [status $primary aof_rewrites] == $rw_before + 1 &&
                    [status $primary aof_rewrite_in_progress] == 0
                } else {
                    fail "Busy divergence recovery rewrite did not finish"
                }
                # Wait across multiple serverCron ticks to verify no follow-up rewrite starts.
                after 300
                assert_equal [expr {$rw_before + 1}] [status $primary aof_rewrites]
                assert_equal 0 [status $primary aof_rewrite_in_progress]
                assert_equal 0 [status $primary aof_rewrite_scheduled]

                set incrs [get_incr_entries_from_manifest $primary_dir]
                set last_entry [lindex $incrs end]
                assert_equal 0 [lindex $last_entry 2]

                # Offset-mode reploff resumed immediately, so a restart still PSYNCs.
                $primary set after_busy_recovery 6
                wait_for_ofs_sync $primary $replica

                # A subsequent regular rewrite (before any restart) re-enters repl-aligned 1 cleanly.
                $primary bgrewriteaof
                waitForBgrewriteaof $primary
                set incrs [get_incr_entries_from_manifest $primary_dir]
                assert_equal 1 [llength $incrs]
                assert_equal 1 [lindex [lindex $incrs 0] 2]

                restart_server -1 true false
                set primary [srv -1 client]
                wait_for_condition 50 100 {
                    [status $replica master_link_status] eq "up"
                } else {
                    fail "Replica did not reconnect after busy-recovery restart"
                }
                assert_equal 0 [status $primary sync_full]
                assert_equal 1 [status $primary sync_partial_ok]
                $primary select 0
                assert_equal 5 [$primary get during_busy_recovery]
                assert_equal 6 [$primary get after_busy_recovery]
            }
        }
    }

    test "Replica with aof-replication-alignment unified stays non-unified until promotion rewrite" {
        start_server {overrides {appendonly no repl-ping-replica-period 3600}} {
            set primary [srv 0 client]
            set primary_host [srv 0 host]
            set primary_port [srv 0 port]

            start_server {overrides {appendonly yes appendfsync always aof-replication-alignment unified \
                repl-ping-replica-period 3600} keep_persistence true} {
                set replica [srv 0 client]
                set replica_dir [lindex [$replica config get dir] 1]

                $replica replicaof $primary_host $primary_port
                wait_for_sync $replica
                wait_for_no_aof_rewrite $replica

                set incrs [get_incr_entries_from_manifest $replica_dir]
                assert_equal 0 [lindex [lindex $incrs end] 2]

                $primary set k1 v1
                wait_for_ofs_sync $primary $replica

                # Promote replica to primary: schedules rewrite to enter unified mode.
                set rw_before [status $replica aof_rewrites]
                $replica replicaof no one
                wait_for_condition 100 100 {
                    [status $replica aof_rewrites] > $rw_before &&
                    [status $replica aof_rewrite_in_progress] == 0
                } else {
                    fail "Promotion rewrite did not complete"
                }
                $replica set after_promo v2

                set incrs [get_incr_entries_from_manifest $replica_dir]
                set last_entry [lindex $incrs end]
                assert_equal 1 [lindex $last_entry 2]
                lassign [verify_unified_incr_file [file join $replica_dir appendonlydir [lindex $last_entry 0]] 0] _ _ last_off _
                assert_equal [status $replica master_repl_offset] $last_off

                # Demote back to replica: leaves unified mode cleanly.
                $replica replicaof $primary_host $primary_port
                wait_for_sync $replica
                wait_for_no_aof_rewrite $replica
                set incrs [get_incr_entries_from_manifest $replica_dir]
                assert_equal 0 [lindex [lindex $incrs end] 2]
            }
        }
    }

    test "0-write shutdown with RESP base persists new replid via len:0 header" {
        start_server {overrides {appendonly no repl-ping-replica-period 3600}} {
            set primary [srv 0 client]
            set primary_host [srv 0 host]
            set primary_port [srv 0 port]

            start_server {overrides {appendonly yes appendfsync always aof-use-rdb-preamble no \
                aof-replication-alignment unified aof-integrity-check yes repl-ping-replica-period 3600} \
                keep_persistence true} {
                set replica [srv 0 client]
                set replica_dir [lindex [$replica config get dir] 1]

                $replica replicaof $primary_host $primary_port
                wait_for_sync $replica
                wait_for_no_aof_rewrite $replica
                $primary set promo0 val0
                wait_for_ofs_sync $primary $replica

                # Promote, let the scheduled promotion rewrite complete, then shut down with 0 writes.
                set rw_before [status $replica aof_rewrites]
                $replica replicaof no one
                wait_for_condition 100 100 {
                    [status $replica aof_rewrites] > $rw_before &&
                    [status $replica aof_rewrite_in_progress] == 0
                } else {
                    fail "Promotion rewrite did not complete"
                }
                set new_id [status $replica master_replid]
                set promo_off [status $replica master_repl_offset]

                # First restart creates a new replid on startup; second 0-write restart must emit len:0.
                restart_server 0 true false
                set promoted [srv 0 client]
                assert_equal $new_id [status $promoted master_replid2]
                assert_equal $promo_off [status $promoted master_repl_offset]
                assert_equal val0 [$promoted get promo0]
                set restarted_id [status $promoted master_replid]

                restart_server 0 true false
                set promoted [srv 0 client]
                assert_equal $restarted_id [status $promoted master_replid2]
                assert_equal $promo_off [status $promoted master_repl_offset]

                set incrs [get_incr_entries_from_manifest $replica_dir]
                set incr_path [file join $replica_dir appendonlydir [lindex [lindex $incrs end] 0]]
                set fp [open $incr_path r]
                fconfigure $fp -translation binary
                set raw_zero [read $fp]
                close $fp
                assert {[string first ";len:0;" $raw_zero] != -1}

                set manifest_path [file join $replica_dir appendonlydir appendonly.aof.manifest]
                set out [exec $::VALKEY_CHECK_AOF_BIN $manifest_path]
                assert_match {*is valid*} $out
            }
        }
    }

    test "Unified mode with repl-compression lz4 preserves 1:1 plaintext offsets and PSYNCs after restart" {
        start_server {overrides {appendonly yes appendfsync always aof-replication-alignment unified \
            aof-integrity-check yes repl-compression lz4 repl-ping-replica-period 3600} \
            keep_persistence true} {
            set primary [srv 0 client]
            set primary_host [srv 0 host]
            set primary_port [srv 0 port]
            set primary_dir [lindex [$primary config get dir] 1]

            start_server {overrides {appendonly no repl-compression lz4}} {
                set replica [srv 0 client]
                $replica replicaof $primary_host $primary_port
                wait_for_sync $replica

                for {set i 0} {$i < 20} {incr i} {
                    $primary set comp_$i [string repeat "abcdef" 30]
                }
                wait_for_ofs_sync $primary $replica
                set expected_digest [$primary debug digest]

                set incrs [get_incr_entries_from_manifest $primary_dir]
                assert_equal 1 [llength $incrs]
                lassign [lindex $incrs 0] incr_name _ is_unified
                assert_equal 1 $is_unified
                lassign [verify_unified_incr_file [file join $primary_dir appendonlydir $incr_name] 0] _ _ last_off _
                assert_equal [status $primary master_repl_offset] $last_off

                restart_server -1 true false
                set primary [srv -1 client]
                wait_for_condition 50 100 {
                    [status $replica master_link_status] eq "up"
                } else {
                    fail "Replica did not reconnect with repl-compression"
                }
                assert_equal $expected_digest [$primary debug digest]
                assert_equal 0 [status $primary sync_full]
                assert_equal 1 [status $primary sync_partial_ok]
            }
        }
    }

    test "Primary with bio-aof-offload-enabled and unified mode records aligned blocks and restarts cleanly" {
        start_server {tags {"valgrind:skip"} overrides {appendonly yes appendfsync always \
            bio-aof-offload-enabled yes aof-replication-alignment unified repl-ping-replica-period 3600} keep_persistence true} {
            set primary [srv 0 client]
            set primary_host [srv 0 host]
            set primary_port [srv 0 port]
            set primary_dir [lindex [$primary config get dir] 1]

            start_server {overrides {appendonly no}} {
                set replica [srv 0 client]
                $replica replicaof $primary_host $primary_port
                wait_for_sync $replica

                $primary set bio1 a
                $primary publish bio_ch msg
                $primary eval {return redis.call('PUBLISH', 'bio_ch', 'from_eval')} 0
                $primary set bio2 b
                wait_for_ofs_sync $primary $replica

                set incrs [get_incr_entries_from_manifest $primary_dir]
                assert_equal 1 [llength $incrs]
                lassign [lindex $incrs 0] incr_name _ is_unified
                assert_equal 1 $is_unified
                lassign [verify_unified_incr_file [file join $primary_dir appendonlydir $incr_name] 0] _ _ last_off _
                assert_equal [status $primary master_repl_offset] $last_off

                # Crash primary with cron paused so no background PING races kill -9.
                test_defer_fail [list catch [list $primary debug pause-cron 0]]
                $primary debug pause-cron 1
                $primary incr bio_cnt
                wait_for_ofs_sync $primary $replica
                wait_for_condition 50 100 {
                    [s -1 aof_offload_flush_in_flight_ms] == 0 &&
                    [s -1 aof_buffer_length] == 0
                } else {
                    fail "Offloaded AOF flush still in flight"
                }

                # Kill -9 the primary and restart cleanly.
                catch {exec kill -9 [srv -1 pid]}
                restart_server -1 true false
                set primary [srv -1 client]
                wait_for_condition 50 100 {
                    [status $replica master_link_status] eq "up"
                } else {
                    fail "Replica did not reconnect after crash"
                }
                assert_equal a [$primary get bio1]
                assert_equal b [$primary get bio2]
                assert_equal 1 [$primary get bio_cnt]
                assert_equal 0 [status $primary sync_full]
                assert_equal 1 [status $primary sync_partial_ok]
            }
        }
    }
}
