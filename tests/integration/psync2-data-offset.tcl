# Tests for partial resynchronization via REPLCONF data-offset when trailing
# non-data commands (PING, REPLCONF GETACK, PUBLISH, SPUBLISH, SELECT, or a
# MULTI..EXEC containing only non-data commands) advance a replica past the
# primary's second_replid_offset.

proc wait_for_sync_long {r} {
    wait_for_condition 50 1000 {
        [status $r master_link_status] eq "up"
    } else {
        fail "Replica did not sync in time"
    }
}

proc wait_for_replid_sync {primary replica} {
    set expected [status $primary master_replid]
    wait_for_condition 50 1000 {
        [status $replica master_link_status] eq "up" &&
        [status $replica master_replid] eq $expected
    } else {
        fail "Replica did not sync with primary replid $expected"
    }
}

start_server {tags {"psync2 external:skip cluster:skip singledb:skip"} overrides {save "" repl-ping-replica-period 3600}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]

    start_server {overrides {appendonly yes appendfsync always}} {
        set replica [srv 0 client]
        set replica_host [srv 0 host]
        set replica_port [srv 0 port]

        start_server {} {
            set sub_replica [srv 0 client]

            $replica replicaof $primary_host $primary_port
            $sub_replica replicaof $replica_host $replica_port
            wait_for_sync_long $replica
            wait_for_sync_long $sub_replica

            test "PSYNC2 data-offset: partial resync after crash following PUBLISH, SPUBLISH, SELECT, GETACK, MULTI-PUBLISH, and PING" {
                $primary set k1 v1
                wait_for_ofs_sync $primary $replica
                wait_for_ofs_sync $replica $sub_replica
                set save_off [status $primary master_repl_offset]
                $primary save

                # Advance the replication stream with non-data commands, including
                # switching to DB 3, a pure-PUBLISH transaction, GETACK, and PING.
                $primary select 3
                $primary publish ch1 m1
                $primary spublish sch1 m2
                $primary eval {redis.call('publish', 'ch2', 'm3'); redis.call('publish', 'ch3', 'm4')} 0
                $primary wait 1 5000
                $primary config set repl-ping-replica-period 1
                set pre_ping_off [status $primary master_repl_offset]
                wait_for_condition 50 1000 {
                    [status $primary master_repl_offset] > $pre_ping_off
                } else {
                    fail "Primary did not send PING"
                }
                wait_for_ofs_sync $primary $replica
                wait_for_ofs_sync $replica $sub_replica
                assert {[status $replica master_repl_offset] > $save_off}

                $replica config resetstat
                # Restart the primary without saving a new RDB so it reloads save_off.
                restart_server -2 true false true now
                set primary [srv -2 client]

                wait_for_replid_sync $primary $replica
                wait_for_replid_sync $primary $sub_replica

                # Both replica and chained sub-replica partially resynced and rewound.
                assert_equal 0 [status $primary sync_full]
                assert_equal 1 [status $primary sync_partial_ok]
                assert_equal 0 [status $replica sync_full]
                assert_equal 1 [status $replica sync_partial_ok]
                assert_equal $save_off [status $primary master_repl_offset]
                assert_equal $save_off [status $replica master_repl_offset]
                assert_equal $save_off [status $sub_replica master_repl_offset]

                # Primary must emit SELECT 0 on the first write even though the
                # replicas ended in DB 3 before the crash.
                test_defer [list catch [list $primary select 9]]
                test_defer [list catch [list $replica select 9]]
                test_defer [list catch [list $sub_replica select 9]]
                $primary select 0
                $primary set k2 v2
                wait_for_ofs_sync $primary $replica
                wait_for_ofs_sync $replica $sub_replica
                $replica select 0
                $sub_replica select 0
                assert_equal v2 [$replica get k2]
                assert_equal v2 [$sub_replica get k2]
                $replica select 3
                assert_equal "" [$replica get k2]
            }

            test "PSYNC2 data-offset: WAITAOF doesn't unlock early from stale pre-rewind fsynced_reploff" {
                $replica config set appendfsync always
                $primary set w1 v1
                wait_for_ofs_sync $primary $replica
                wait_for_ofs_sync $replica $sub_replica
                set save_off [status $primary master_repl_offset]
                $primary save

                # Push replica's offset and fsynced_reploff well past save_off using
                # non-data commands.
                for {set i 0} {$i < 10} {incr i} {
                    $primary publish ch [string repeat x 30]
                }
                $primary wait 1 5000
                wait_for_ofs_sync $primary $replica
                wait_for_ofs_sync $replica $sub_replica
                set high_off [status $replica master_repl_offset]
                assert {$high_off > $save_off + 200}

                # Switch replica to appendfsync no before restarting primary so
                # flushAppendOnlyFile won't overwrite fsynced_reploff_pending on
                # an empty buffer after reconnect, and post-rewind writes won't fsync.
                $replica config set appendfsync no
                restart_server -2 true false true now
                set primary [srv -2 client]
                wait_for_replid_sync $primary $replica
                wait_for_replid_sync $primary $sub_replica
                assert_equal 0 [status $primary sync_full]
                assert_equal 1 [status $primary sync_partial_ok]

                # Write a small key whose new offset is still below the pre-rewind high_off.
                # Wait for replication first so a slow ACK can't mask a clamping bug.
                $primary set w2 v2
                wait_for_ofs_sync $primary $replica
                assert {[status $primary master_repl_offset] < $high_off}
                assert_equal {0 0} [$primary waitaof 0 1 200]

                # Once fsync runs (switching back to always), WAITAOF succeeds.
                $replica config set appendfsync always
                assert_equal {0 1} [$primary waitaof 0 1 5000]
            }

            test "PSYNC2 data-offset: range match when restored offset lies between data-offset and replica offset" {
                $primary set r1 v1
                wait_for_ofs_sync $primary $replica
                wait_for_ofs_sync $replica $sub_replica
                set data_off [status $primary master_repl_offset]

                # First PUBLISH moves offset past data_off; SAVE records that offset.
                $primary publish ch m1
                wait_for_ofs_sync $primary $replica
                set save_off [status $primary master_repl_offset]
                assert {$save_off > $data_off}
                $primary save

                # Second PUBLISH moves replica past save_off while data_offset stays at data_off.
                $primary publish ch m2
                wait_for_ofs_sync $primary $replica
                wait_for_ofs_sync $replica $sub_replica
                assert {[status $replica master_repl_offset] > $save_off}

                restart_server -2 true false true now
                set primary [srv -2 client]
                wait_for_replid_sync $primary $replica
                wait_for_replid_sync $primary $sub_replica
                assert_equal 0 [status $primary sync_full]
                assert_equal 1 [status $primary sync_partial_ok]
                assert_equal $save_off [status $replica master_repl_offset]
            }

            test "PSYNC2 data-offset: real write past restored offset forces full resync" {
                $primary set safe1 v1
                wait_for_ofs_sync $primary $replica
                wait_for_ofs_sync $replica $sub_replica
                $primary save

                $primary set lost_key should_not_survive
                $primary publish ch trailing
                wait_for_ofs_sync $primary $replica
                wait_for_ofs_sync $replica $sub_replica
                assert_equal should_not_survive [$replica get lost_key]

                restart_server -2 true false true now
                set primary [srv -2 client]
                wait_for_replid_sync $primary $replica
                wait_for_replid_sync $primary $sub_replica
                set dualchannel [lindex [$primary config get dual-channel-replication-enabled] 1]
                assert_equal 1 [status $primary sync_full]
                assert_equal 1 [status $primary sync_partial_err]
                assert_equal [expr {$dualchannel eq "yes" ? 1 : 0}] [status $primary sync_partial_ok]
                assert_equal "" [$replica get lost_key]
            }

            test "PSYNC2 data-offset: MULTI mixing write and PUBLISH forces full resync" {
                $primary set safe2 v2
                wait_for_ofs_sync $primary $replica
                wait_for_ofs_sync $replica $sub_replica
                $primary save

                # Propagated as MULTI; SET tx_lost 1; PUBLISH ch m; EXEC.
                $primary eval {redis.call('set', 'tx_lost', '1'); redis.call('publish', 'ch', 'm')} 0
                $primary publish ch trailing
                wait_for_ofs_sync $primary $replica
                wait_for_ofs_sync $replica $sub_replica
                assert_equal 1 [$replica get tx_lost]

                restart_server -2 true false true now
                set primary [srv -2 client]
                wait_for_replid_sync $primary $replica
                wait_for_replid_sync $primary $sub_replica
                set dualchannel [lindex [$primary config get dual-channel-replication-enabled] 1]
                assert_equal 1 [status $primary sync_full]
                assert_equal 1 [status $primary sync_partial_err]
                assert_equal [expr {$dualchannel eq "yes" ? 1 : 0}] [status $primary sync_partial_ok]
                assert_equal "" [$replica get tx_lost]
            }
        }
    }
}

start_server {tags {"psync2 external:skip cluster:skip singledb:skip"} overrides {save "" repl-ping-replica-period 3600 repl-compression lz4}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]

    start_server {overrides {repl-compression lz4}} {
        set replica [srv 0 client]
        $replica replicaof $primary_host $primary_port
        wait_for_sync_long $replica

        test "PSYNC2 data-offset: rewind with non-empty backlog and repl-compression lz4" {
            test_defer [list catch [list $primary select 9]]
            test_defer [list catch [list $replica select 9]]
            $primary select 2
            $primary set pre1 v1
            wait_for_ofs_sync $primary $replica
            set save_off [status $primary master_repl_offset]
            $primary save

            # Advance replica past save_off using non-data commands in DB 4.
            $primary select 4
            $primary publish ch m1
            $primary spublish sch m2
            wait_for_ofs_sync $primary $replica
            assert {[status $replica master_repl_offset] > $save_off}

            # Detach replica so the restarted primary accumulates new writes in
            # its backlog before the replica reconnects and rewinds.
            set old_replid [status $primary master_replid]
            $replica replicaof 127.0.0.1 1
            wait_for_condition 50 100 {
                [status $replica master_link_status] eq "down"
            } else {
                fail "Replica did not disconnect"
            }

            restart_server -1 true false true now
            set primary [srv -1 client]
            assert_equal $old_replid [status $primary master_replid2]

            # Populate backlog with new writes across multiple DBs before reconnect.
            $primary select 0
            $primary set post0 val0
            $primary select 5
            for {set i 0} {$i < 20} {incr i} {
                $primary set "post5:$i" [string repeat z 200]-$i
            }
            assert {[status $primary repl_backlog_histlen] > 0}

            $replica replicaof $primary_host $primary_port
            wait_for_replid_sync $primary $replica
            wait_for_ofs_sync $primary $replica
            assert_equal 0 [status $primary sync_full]
            assert_equal 1 [status $primary sync_partial_ok]
            assert_equal [$primary debug digest] [$replica debug digest]
            $replica select 0
            assert_equal val0 [$replica get post0]
            $replica select 5
            assert_equal [string repeat z 200]-19 [$replica get post5:19]
        }
    }
}

start_server {tags {"psync2 external:skip cluster:skip"} overrides {save "" repl-ping-replica-period 3600}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]

    start_server {overrides {io-threads 4 io-threads-always-active yes repl-ping-replica-period 3600}} {
        set replica [srv 0 client]
        set replica_host [srv 0 host]
        set replica_port [srv 0 port]

        start_server {overrides {io-threads 4 io-threads-always-active yes}} {
            set sub_replica [srv 0 client]
            $replica replicaof $primary_host $primary_port
            $sub_replica replicaof $replica_host $replica_port
            wait_for_sync_long $replica
            wait_for_sync_long $sub_replica

            test "PSYNC2 data-offset: chained replica rewind under io-threads load" {
                $primary set iot_base 1
                wait_for_ofs_sync $primary $replica
                wait_for_ofs_sync $replica $sub_replica
                set payload [string repeat p 2048]
                set io_writes_before [status $replica io_threaded_writes_processed]

                # Repeat a few rounds: blast trailing PUBLISH traffic so replica
                # offloads sub-replica writes to active I/O threads right as primary restarts.
                for {set round 0} {$round < 3} {incr round} {
                    $primary save
                    set save_off [status $primary master_repl_offset]
                    set rd [valkey_deferring_client -2]
                    test_defer [list catch [list $rd close]]
                    for {set i 0} {$i < 60} {incr i} {
                        $rd publish "ch:$round" "$payload-$i"
                    }
                    $rd flush
                    for {set i 0} {$i < 60} {incr i} {
                        $rd read
                    }
                    $rd close
                    wait_for_ofs_sync $primary $replica

                    restart_server -2 true false true now
                    set primary [srv -2 client]
                    wait_for_replid_sync $primary $replica
                    wait_for_replid_sync $primary $sub_replica
                    assert_equal 0 [status $primary sync_full]
                    assert_equal 1 [status $primary sync_partial_ok]
                    assert_equal $save_off [status $replica master_repl_offset]
                    assert_equal $save_off [status $sub_replica master_repl_offset]

                    $primary set "iot_after_$round" $round
                    wait_for_ofs_sync $primary $replica
                    wait_for_ofs_sync $replica $sub_replica
                    assert_equal $round [$sub_replica get "iot_after_$round"]
                }
                assert {[status $replica io_threaded_writes_processed] > $io_writes_before}
            }
        }
    }
}

start_server {tags {"psync2 external:skip cluster:skip"} overrides {save "" repl-ping-replica-period 3600}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]

    start_server {overrides {save "" repl-ping-replica-period 3600}} {
        set replica [srv 0 client]
        set replica_host [srv 0 host]
        set replica_port [srv 0 port]
        $replica replicaof $primary_host $primary_port
        wait_for_sync_long $replica

        test "PSYNC2 data-offset: demoted primary tracks pure-PUBLISH vs mixed-write MULTI" {
            $primary set dm_init 1
            wait_for_ofs_sync $primary $replica

            # Promote replica first so it stops receiving from primary while primary's
            # backlog remains active, then advance primary with pure-PUBLISH MULTI and
            # standalone SPUBLISH before demoting primary -> must partial resync.
            $replica replicaof no one
            $primary eval {redis.call('publish', 'c1', 'a'); redis.call('publish', 'c2', 'b')} 0
            $primary spublish sc1 c
            assert {[status $primary master_repl_offset] > [status $replica master_repl_offset]}

            $replica config resetstat
            $primary replicaof $replica_host $replica_port
            wait_for_replid_sync $replica $primary
            assert_equal 0 [status $replica sync_full]
            assert_equal 1 [status $replica sync_partial_ok]

            # Swap roles back for the mixed-write MULTI test (now $replica is primary).
            $primary replicaof no one
            $replica eval {redis.call('set', 'dm_lost', '1'); redis.call('publish', 'c1', 'a')} 0
            $replica publish c2 trailing
            assert {[status $replica master_repl_offset] > [status $primary master_repl_offset]}

            $primary config resetstat
            $replica replicaof $primary_host $primary_port
            wait_for_replid_sync $primary $replica
            set dualchannel [lindex [$primary config get dual-channel-replication-enabled] 1]
            assert_equal 1 [status $primary sync_full]
            assert_equal 1 [status $primary sync_partial_err]
            assert_equal [expr {$dualchannel eq "yes" ? 1 : 0}] [status $primary sync_partial_ok]
            assert_equal "" [$replica get dm_lost]
        }
    }
}

set rename_lines [list rename-command {PUBLISH ""} rename-command {DEL PUBLISH}]
start_server [list tags {"psync2 external:skip cluster:skip"} config_lines $rename_lines overrides {save "" repl-ping-replica-period 3600}] {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]

    start_server [list config_lines $rename_lines overrides {save "" repl-ping-replica-period 3600}] {
        set replica [srv 0 client]
        set replica_host [srv 0 host]
        set replica_port [srv 0 port]
        $replica replicaof $primary_host $primary_port
        wait_for_sync_long $replica

        test "PSYNC2 data-offset: rename-command DEL->PUBLISH is tracked as data on both replica and demoted primary" {
            # 1) Replica-side check (networking.c isNonDataReplCommand(c->cmd)):
            #    Primary saves, sends renamed DEL ("PUBLISH") + trailing PING, then restarts.
            #    Replica must treat the replicated "PUBLISH" (delCommand) as data and full-sync.
            $primary set rk_rep survive
            wait_for_ofs_sync $primary $replica
            $primary save
            assert_equal 1 [$primary publish rk_rep]
            $primary config set repl-ping-replica-period 1
            set post_del_off [status $primary master_repl_offset]
            wait_for_condition 50 1000 {
                [status $primary master_repl_offset] > $post_del_off
            } else {
                fail "Primary did not send trailing PING"
            }
            wait_for_ofs_sync $primary $replica
            assert_equal "" [$replica get rk_rep]

            restart_server -1 true false true now
            set primary [srv -1 client]
            wait_for_replid_sync $primary $replica
            set dualchannel [lindex [$primary config get dual-channel-replication-enabled] 1]
            assert_equal 1 [status $primary sync_full]
            assert_equal 1 [status $primary sync_partial_err]
            assert_equal [expr {$dualchannel eq "yes" ? 1 : 0}] [status $primary sync_partial_ok]
            assert_equal survive [$replica get rk_rep]

            # 2) Demoted-primary check: primary runs renamed DEL after replica promotes.
            $primary set rename_k survive
            wait_for_ofs_sync $primary $replica
            $replica replicaof no one
            assert_equal 1 [$primary publish rename_k]
            assert_equal "" [$primary get rename_k]
            assert_equal survive [$replica get rename_k]

            $replica config resetstat
            $primary replicaof $replica_host $replica_port
            wait_for_replid_sync $replica $primary
            set dualchannel [lindex [$replica config get dual-channel-replication-enabled] 1]
            assert_equal 1 [status $replica sync_full]
            assert_equal 1 [status $replica sync_partial_err]
            assert_equal [expr {$dualchannel eq "yes" ? 1 : 0}] [status $replica sync_partial_ok]
            assert_equal survive [$primary get rename_k]
        }
    }
}

start_server {tags {"psync2 external:skip cluster:skip"} overrides {save "" repl-ping-replica-period 3600 repl-diskless-sync yes repl-diskless-sync-delay 0}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]

    start_server {} {
        set replica [srv 0 client]

        proc wait_primary_idle {primary} {
            wait_for_condition 50 1000 {
                [status $primary connected_slaves] == 0 &&
                [status $primary rdb_bgsave_in_progress] == 0
            } else {
                fail "Primary still has connected slaves or active BGSAVE"
            }
        }

        test "PSYNC2 data-offset: data_offset == 0 boundary" {
            # Create the replication backlog at offset 0 without sending the
            # initial stream-start PING (which only fires after replica ACK).
            set rd [valkey_deferring_client -1]
            test_defer [list catch [list $rd close]]
            $rd replconf capa eof capa psync2
            assert_equal OK [$rd read]
            $rd psync ? -1
            assert_match "FULLRESYNC *" [$rd read]
            wait_for_condition 50 1000 {
                [status $primary rdb_bgsave_in_progress] == 0
            } else {
                fail "BGSAVE did not finish"
            }
            assert_equal 0 [status $primary master_repl_offset]
            $primary save
            $rd close
            wait_primary_idle $primary

            # Advance past offset 0 with a non-data PUBLISH, then restart from the RDB saved at 0.
            set old_replid [status $primary master_replid]
            $primary publish ch m0
            set high_off [status $primary master_repl_offset]
            assert {$high_off > 0}

            restart_server -1 true false true now
            set primary [srv -1 client]
            set new_replid [status $primary master_replid]
            assert_equal $old_replid [status $primary master_replid2]
            assert_equal 1 [status $primary second_repl_offset]

            set rd [valkey_deferring_client -1]
            test_defer [list catch [list $rd close]]
            $rd replconf capa eof capa psync2
            assert_equal OK [$rd read]
            $rd replconf data-offset 0
            assert_equal OK [$rd read]
            $rd psync $old_replid [expr {$high_off + 1}]
            assert_equal "CONTINUE $new_replid 0" [$rd read]
            $rd close
            wait_primary_idle $primary

            # Attach replica for the next test.
            $replica replicaof $primary_host $primary_port
            wait_for_sync_long $replica
        }

        test "PSYNC2 data-offset: protocol validation and backlog/capability gates" {
            $primary set p1 v1
            wait_for_ofs_sync $primary $replica
            set save_off [status $primary master_repl_offset]
            $primary save
            $primary publish ch m1
            wait_for_ofs_sync $primary $replica
            set high_off [status $primary master_repl_offset]
            set old_replid [status $primary master_replid]

            # Stop the replica so we can probe the restarted primary directly.
            $replica replicaof no one

            restart_server -1 true false true now
            set primary [srv -1 client]
            set new_replid [status $primary master_replid]
            assert_equal $old_replid [status $primary master_replid2]
            assert_equal [expr {$save_off + 1}] [status $primary second_repl_offset]

            # Negative and non-integer data-offset values are rejected.
            assert_error {*Invalid data-offset*} {$primary replconf data-offset -1}
            assert_error {*not an integer*} {$primary replconf data-offset abc}

            # Legacy replica (no REPLCONF data-offset) gets FULLRESYNC.
            set rd [valkey_deferring_client -1]
            test_defer [list catch [list $rd close]]
            $rd replconf capa eof capa psync2
            assert_equal OK [$rd read]
            $rd psync $old_replid [expr {$high_off + 1}]
            assert_match "FULLRESYNC *" [$rd read]
            $rd close
            wait_primary_idle $primary

            # Replica sending data-offset without capa psync2 gets FULLRESYNC.
            set rd [valkey_deferring_client -1]
            test_defer [list catch [list $rd close]]
            $rd replconf capa eof
            assert_equal OK [$rd read]
            $rd replconf data-offset $save_off
            assert_equal OK [$rd read]
            $rd psync $old_replid [expr {$high_off + 1}]
            assert_match "FULLRESYNC *" [$rd read]
            $rd close
            wait_primary_idle $primary

            # Exact off-by-one boundary: data-offset == second_replid_offset gets FULLRESYNC.
            set rd [valkey_deferring_client -1]
            test_defer [list catch [list $rd close]]
            $rd replconf capa eof capa psync2
            assert_equal OK [$rd read]
            $rd replconf data-offset [expr {$save_off + 1}]
            assert_equal OK [$rd read]
            $rd psync $old_replid [expr {$high_off + 1}]
            assert_match "FULLRESYNC *" [$rd read]
            $rd close
            wait_primary_idle $primary

            # Reused connection (dual-channel +DUALCHANNELSYNC): REPLCONF data-offset
            # from the first PSYNC must be consumed and not leak into a second PSYNC.
            set old_dc [lindex [$primary config get dual-channel-replication-enabled] 1]
            test_defer [list catch [list $primary config set dual-channel-replication-enabled $old_dc]]
            $primary config set dual-channel-replication-enabled yes
            set rd [valkey_deferring_client -1]
            test_defer [list catch [list $rd close]]
            $rd replconf capa eof capa psync2 capa dual-channel
            assert_equal OK [$rd read]
            $rd replconf data-offset $save_off
            assert_equal OK [$rd read]
            $rd psync [string repeat c 40] 1
            assert_equal "DUALCHANNELSYNC" [$rd read]
            # Second PSYNC on the same connection without a fresh REPLCONF data-offset
            # must NOT rewind using the consumed data-offset from the first attempt.
            $rd psync $old_replid [expr {$high_off + 1}]
            assert_equal "DUALCHANNELSYNC" [$rd read]
            $rd close
            $primary config set dual-channel-replication-enabled $old_dc
            wait_primary_idle $primary

            # Replica sending capa psync2 and data-offset gets +CONTINUE <new_replid> <save_off>.
            set rd [valkey_deferring_client -1]
            test_defer [list catch [list $rd close]]
            $rd replconf capa eof capa psync2
            assert_equal OK [$rd read]
            $rd replconf data-offset $save_off
            assert_equal OK [$rd read]
            $rd psync $old_replid [expr {$high_off + 1}]
            assert_equal "CONTINUE $new_replid $save_off" [$rd read]
            $rd close
            wait_primary_idle $primary

            # Once the backlog evicts second_replid_offset, data-offset fallback
            # must fall back to FULLRESYNC.
            $primary config set repl-backlog-size 16384
            for {set i 0} {$i < 50} {incr i} {
                $primary set "evict:$i" [string repeat a 1024]
            }
            assert {[status $primary repl_backlog_first_byte_offset] > [status $primary second_repl_offset]}
            set rd [valkey_deferring_client -1]
            test_defer [list catch [list $rd close]]
            $rd replconf capa eof capa psync2
            assert_equal OK [$rd read]
            $rd replconf data-offset $save_off
            assert_equal OK [$rd read]
            $rd psync $old_replid [expr {$high_off + 1}]
            assert_match "FULLRESYNC *" [$rd read]
            $rd close
            wait_primary_idle $primary
        }
    }
}

start_server {tags {"psync2 external:skip cluster:skip tls:skip"} overrides {save "" repl-ping-replica-period 3600}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]

    start_server {} {
        set replica [srv 0 client]
        $replica replicaof $primary_host $primary_port
        wait_for_sync_long $replica

        test "PSYNC2 data-offset: replica ignores -ERR on REPLCONF data-offset from older primary" {
            $primary set old1 v1
            $primary publish ch m1
            wait_for_ofs_sync $primary $replica

            # Create a minimal valid RDB file to serve on full resync.
            $primary save
            set rdb_path [file join [lindex [$primary config get dir] 1] [lindex [$primary config get dbfilename] 1]]

            # Spawn a fake older primary that properly parses RESP commands,
            # rejects REPLCONF data-offset with -ERR, and serves FULLRESYNC.
            set port [find_available_port $::baseport $::portcount]
            set script_file [tmpfile fake-old-primary.tcl]
            test_defer [list file delete -force $script_file]
            set fd [open $script_file w]
            puts $fd [format {
                set port %d
                set rdb_path %s
                set fd [open $rdb_path rb]
                set rdb [read $fd]
                close $fd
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
                proc accept {sock host port} {
                    global rdb
                    fconfigure $sock -translation binary -buffering full -blocking 1
                    set keep_open 0
                    catch {
                        while {1} {
                            set argv [read_resp_cmd $sock]
                            if {[llength $argv] == 0} { break }
                            set cmd [string toupper [lindex $argv 0]]
                            if {$cmd eq "PING"} {
                                puts -nonewline $sock "+PONG\r\n"
                                flush $sock
                            } elseif {$cmd eq "REPLCONF"} {
                                set has_doff 0
                                for {set i 1} {$i < [llength $argv]} {incr i 2} {
                                    if {[string tolower [lindex $argv $i]] eq "data-offset"} {
                                        set has_doff 1
                                    }
                                }
                                if {$has_doff} {
                                    puts -nonewline $sock "-ERR Unrecognized REPLCONF option: data-offset\r\n"
                                } else {
                                    puts -nonewline $sock "+OK\r\n"
                                }
                                flush $sock
                            } elseif {$cmd eq "PSYNC"} {
                                puts -nonewline $sock "+FULLRESYNC [string repeat a 40] 0\r\n"
                                puts -nonewline $sock "\$[string length $rdb]\r\n$rdb"
                                flush $sock
                                fconfigure $sock -blocking 0
                                fileevent $sock readable [list apply {{s} {
                                    catch {read $s 4096}
                                    if {[eof $s]} { catch {close $s} }
                                }} $sock]
                                set keep_open 1
                                break
                            } else {
                                puts -nonewline $sock "+OK\r\n"
                                flush $sock
                            }
                        }
                    }
                    if {!$keep_open} { catch {close $sock} }
                }
                set srv [socket -server accept -myaddr 127.0.0.1 $port]
                vwait forever
            } $port [list $rdb_path]]
            close $fd

            set pid [exec [info nameofexecutable] $script_file &]
            test_defer [list catch [list exec kill -9 $pid]]
            wait_for_condition 100 50 {
                [ping_server 127.0.0.1 $port]
            } else {
                fail "Fake old primary did not start"
            }

            set loglines [count_log_lines 0]
            $replica replicaof 127.0.0.1 $port
            wait_for_sync_long $replica
            verify_log_message 0 "*Primary does not understand REPLCONF data-offset*" $loglines
            assert_equal v1 [$replica get old1]
        }

        test "PSYNC2 data-offset: replica rejects malformed and unsolicited +CONTINUE offsets" {
            # Re-sync with the real primary first to get a known data_off < high_off.
            $replica replicaof $primary_host $primary_port
            wait_for_sync_long $replica
            $primary set badcont_k 1
            wait_for_ofs_sync $primary $replica
            set data_off [status $replica master_repl_offset]
            $primary publish ch m1
            wait_for_ofs_sync $primary $replica
            set high_off [status $replica master_repl_offset]
            set old_replid [status $replica master_replid]
            set new_replid [string repeat b 40]
            assert {$high_off > $data_off}

            # 6 invalid attempts, then valid rewind on 7th:
            # 1) negative offset, 2) < data_reploff, 3) == reploff, 4) unchanged replid,
            # 5) non-numeric, 6) unsolicited (primary rejected REPLCONF data-offset with -ERR).
            set replies [list \
                "+CONTINUE $new_replid -1" \
                "+CONTINUE $new_replid [expr {$data_off - 1}]" \
                "+CONTINUE $new_replid $high_off" \
                "+CONTINUE $old_replid $data_off" \
                "+CONTINUE $new_replid abc" \
                "+CONTINUE $new_replid $data_off" \
                "+CONTINUE $new_replid $data_off" \
            ]
            set port [find_available_port $::baseport $::portcount]
            set script_file [tmpfile fake-bad-continue.tcl]
            test_defer [list file delete -force $script_file]
            set fd [open $script_file w]
            puts $fd [format {
                set port %d
                set replies %s
                set attempt 0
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
                proc accept {sock host port} {
                    global replies attempt
                    fconfigure $sock -translation binary -buffering full -blocking 1
                    set keep_open 0
                    catch {
                        while {1} {
                            set argv [read_resp_cmd $sock]
                            if {[llength $argv] == 0} { break }
                            set cmd [string toupper [lindex $argv 0]]
                            if {$cmd eq "PING"} {
                                puts -nonewline $sock "+PONG\r\n"
                                flush $sock
                            } elseif {$cmd eq "REPLCONF"} {
                                set has_doff 0
                                for {set i 1} {$i < [llength $argv]} {incr i 2} {
                                    if {[string tolower [lindex $argv $i]] eq "data-offset"} {
                                        set has_doff 1
                                    }
                                }
                                # On attempt 5 (6th attempt), reject REPLCONF data-offset so the
                                # subsequent 3-token +CONTINUE tests the unsolicited-offset guard.
                                if {$has_doff && $attempt == 5} {
                                    puts -nonewline $sock "-ERR Unrecognized REPLCONF option: data-offset\r\n"
                                } else {
                                    puts -nonewline $sock "+OK\r\n"
                                }
                                flush $sock
                            } elseif {$cmd eq "PSYNC"} {
                                set idx $attempt
                                if {$idx >= [llength $replies]} { set idx [expr {[llength $replies] - 1}] }
                                incr attempt
                                puts -nonewline $sock "[lindex $replies $idx]\r\n"
                                flush $sock
                                fconfigure $sock -blocking 0
                                fileevent $sock readable [list apply {{s} {
                                    catch {read $s 4096}
                                    if {[eof $s]} { catch {close $s} }
                                }} $sock]
                                set keep_open 1
                                break
                            } else {
                                puts -nonewline $sock "+OK\r\n"
                                flush $sock
                            }
                        }
                    }
                    if {!$keep_open} { catch {close $sock} }
                }
                set srv [socket -server accept -myaddr 127.0.0.1 $port]
                vwait forever
            } $port [list $replies]]
            close $fd

            set pid [exec [info nameofexecutable] $script_file &]
            test_defer [list catch [list exec kill -9 $pid]]
            wait_for_condition 100 50 {
                [ping_server 127.0.0.1 $port]
            } else {
                fail "Fake primary did not start"
            }

            set before_bad [count_log_message 0 "Primary replied +CONTINUE with invalid offset"]
            $replica replicaof 127.0.0.1 $port
            wait_for_sync_long $replica
            assert_equal $new_replid [status $replica master_replid]
            assert_equal $data_off [status $replica master_repl_offset]
            assert_equal [expr {$before_bad + 6}] [count_log_message 0 "Primary replied +CONTINUE with invalid offset"]
        }
    }
}
