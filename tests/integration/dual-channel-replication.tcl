source tests/support/benchmark.tcl

proc log_file_matches {log pattern} {
    set fp [open $log r]
    set content [read $fp]
    close $fp
    string match $pattern $content
}

# Wait until the process enters a paused state, then resume the process.
proc wait_and_resume_process idx {
    set pid [srv $idx pid]
    wait_process_paused $pid
    resume_process $pid
}

start_server {tags {"dual-channel-replication external:skip"}} {
    set replica [srv 0 client]
    set replica_host [srv 0 host]
    set replica_port [srv 0 port]
    set replica_log [srv 0 stdout]
    $replica config set loglevel debug    
    start_server {} {
        set primary [srv 0 client]
        set primary_host [srv 0 host]
        set primary_port [srv 0 port]

        # Configure the primary in order to hang waiting for the BGSAVE
        # operation, so that the replica remains in the handshake state.
        $primary config set repl-diskless-sync yes
        $primary config set repl-diskless-sync-delay 1000
        $primary config set dual-channel-replication-enabled yes
        $primary config set loglevel debug

        test "Dual-channel loglevel defaults to inherit and rejects invalid levels" {
            assert_equal inherit [lindex [$replica config get loglevel-dual-channel] 1]
            test_config_set $replica loglevel-dual-channel nothing
            assert_error {*must be one of*} {$replica config set loglevel-dual-channel invalid}
            assert_equal nothing [lindex [$replica config get loglevel-dual-channel] 1]
            assert_error {*must be one of*} {$replica config set loglevel inherit}
            assert_equal OK [$replica config set loglevel-dual-channel inherit]
        }

        # Start the replication process...
        $replica config set dual-channel-replication-enabled yes
        $replica replicaof $primary_host $primary_port

        test "Test dual-channel-replication-enabled replica enters handshake" {
            wait_for_condition 50 1000 {
                [string match *handshake* [$replica role]]
            } else {
                fail "Replica does not enter handshake state"
            }
        }

        test "Test dual-channel-replication-enabled enters wait_bgsave" {
            wait_for_condition 50 1000 {
                [string match *state=wait_bgsave* [$primary info replication]]
            } else {
                fail "Replica does not enter wait_bgsave state"
            }
            # Restoring inherit picks up the replica's global debug level.
            verify_log_message -1 "*Dual channel replication: Received first reply from primary*" 0
        }

        $primary config set repl-diskless-sync-delay 0

        test "Test dual-channel-replication-enabled replica is able to sync" {
            verify_replica_online $primary 0 500
            wait_for_condition 50 1000 {
                [string match *connected_slaves:1* [$primary info]]
            } else {
                fail "Replica rdb connection is still open"
            }
            set offset [status $primary master_repl_offset]
            wait_for_condition 500 100 {
                [string match "*slave0:*,offset=$offset,*" [$primary info replication]] &&
                $offset == [status $replica master_repl_offset]
            } else {
                fail "Replicas and primary offsets were unable to match."
            }
        }

        test "Dual-channel replication counts snapshot bytes" {
            wait_for_condition 50 100 {
                [getInfoProperty [$primary info stats] "total_net_repl_output_bytes"] > 0
            } else {
                fail "Replication output bytes not updated"
            }
        }
    }
}

start_server {tags {"dual-channel-replication external:skip"}} {
    set replica [srv 0 client]
    start_server {} {
        set primary [srv 0 client]
        test "Dual-channel loglevel inherits notice and suppresses debug during full sync" {
            test_config_set $primary repl-diskless-sync yes
            test_config_set $primary repl-diskless-sync-delay 0
            test_config_set $primary dual-channel-replication-enabled yes
            test_config_set $replica dual-channel-replication-enabled yes
            test_config_set $replica loglevel notice
            assert_equal inherit [lindex [$replica config get loglevel-dual-channel] 1]
            set loglines [count_log_lines -1]
            $replica replicaof [srv 0 host] [srv 0 port]
            verify_replica_online $primary 0 700
            verify_log_message -1 "*Dual channel replication: PSYNC is not possible*" $loglines
            verify_no_log_message -1 "*Dual channel replication: Received first reply from primary*" $loglines
        }
    }
}

start_server {tags {"dual-channel-replication external:skip"}} {
    set replica [srv 0 client]
    set replica_host [srv 0 host]
    set replica_port [srv 0 port]
    start_server {} {
        set primary [srv 0 client]
        set primary_host [srv 0 host]
        set primary_port [srv 0 port]

        $primary config set repl-diskless-sync yes
        $primary config set repl-diskless-sync-delay 0
        $primary config set dual-channel-replication-enabled yes

        $replica config set repl-diskless-sync yes
        $replica config set repl-diskless-load swapdb
        $replica config set dual-channel-replication-enabled yes

        for {set j 0} {$j < 100} {incr j} {
            $primary set key$j [string repeat x 100]
        }

        test "dual-channel replication reports rdb transfer bytes" {
            # Exercise both directions of the override during the same full sync.
            test_config_set $replica loglevel warning
            test_config_set $replica loglevel-dual-channel debug
            test_config_set $primary loglevel debug
            test_config_set $primary loglevel-dual-channel warning
            $primary config resetstat
            $replica replicaof $primary_host $primary_port
            verify_replica_online $primary 0 700
            verify_log_message -1 "*Dual channel replication: Received first reply from primary*" 0
            verify_no_log_message 0 "*Dual channel replication: Sending to replica*" 0
            verify_log_message 0 "*asks for synchronization*" 0
            verify_no_log_message -1 "*PRIMARY <-> REPLICA sync: Loading DB in memory*" 0
            assert_equal warning [lindex [$replica config get loglevel] 1]
            wait_for_condition 50 100 {
                [getInfoProperty [$primary info stats] "total_net_repl_output_bytes"] > 1000
            } else {
                fail "Replication output bytes not updated"
            }
        }
    }
}

start_server {tags {"dual-channel-replication external:skip"}} {
    set replica [srv 0 client]
    set replica_host [srv 0 host]
    set replica_port [srv 0 port]
    set replica_log [srv 0 stdout]
    start_server {} {
        set primary [srv 0 client]
        set primary_host [srv 0 host]
        set primary_port [srv 0 port]

        $primary config set rdb-key-save-delay 200
        $primary config set dual-channel-replication-enabled yes
        $primary config set repl-diskless-sync-delay 0
        $replica config set dual-channel-replication-enabled yes
        $replica config set repl-diskless-sync no

        populate 1000 primary 10000
        set load_handle1 [start_one_key_write_load $primary_host $primary_port 100 "mykey1"]
        set load_handle2 [start_one_key_write_load $primary_host $primary_port 100 "mykey2"]
        set load_handle3 [start_one_key_write_load $primary_host $primary_port 100 "mykey3"]
        
        # wait for load handlers to start
        wait_for_condition 50 1000 {
            ([$primary get "mykey1"] != "") &&
            ([$primary get "mykey2"] != "") &&
            ([$primary get "mykey3"] != "")
        } else {
            fail "Can't set new keys"
        }

        set before_used [s 0 used_memory]

        test "Primary memory usage does not increase during dual-channel-replication sync" {        
            $replica replicaof $primary_host $primary_port

            # Verify used_memory stays low through all the sync
            set max_retry 500
            while {$max_retry} {
                # Verify memory
                set used_memory [s 0 used_memory]
                assert {$used_memory-$before_used <= 1.5*10^6}; # ~1/3 of the space
                # Check replica state
                set primary_info [$primary info]
                set replica_info [$replica info]
                if {[string match *slave0:*state=online* $primary_info] &&
                    [string match *master_link_status:up* $replica_info]} {
                    break
                } else {
                    incr max_retry -1
                    after 10
                }
            }
            if {$max_retry == 0} {
                error "assertion:Replica not in sync after 5 seconds"
            }
        }
        stop_write_load $load_handle1
        stop_write_load $load_handle2
        stop_write_load $load_handle3

        test "Steady state after dual channel sync" {
            wait_for_condition 50 1000 {
                ([$replica get "mykey1"] eq [$primary get mykey1]) &&
                ([$replica get "mykey2"] eq [$primary get mykey2]) &&
                ([$replica get "mykey3"] eq [$primary get mykey3])
            } else {
                fail "Can't set new keys"
            }
        }

        test "Dual channel replication sync doesn't impair subsequent normal syncs" {
            $replica replicaof no one
            $replica config set dual-channel-replication-enabled no
            $primary set newkey newval

            set sync_full [s 0 sync_full]
            set sync_partial [s 0 sync_partial_ok]

            $replica replicaof $primary_host $primary_port
            verify_replica_online $primary 0 500
            # Verify replica used  normal sync this time
            assert_equal [expr $sync_full + 1] [s 0 sync_full]
            assert_equal [expr $sync_partial] [s 0 sync_partial_ok]
            assert [string match *connected_slaves:1* [$primary info]]
        }
    }
}

start_server {tags {"dual-channel-replication external:skip"}} {
    set replica [srv 0 client]
    set replica_host [srv 0 host]
    set replica_port [srv 0 port]
    set replica_log [srv 0 stdout]
    start_server {} {
        foreach enable {yes no} {
            set primary [srv 0 client]
            set primary_host [srv 0 host]
            set primary_port [srv 0 port]

            $primary config set repl-diskless-sync yes
            # Set primary shared replication buffer size to a bit more than the size of
            # a replication buffer block.
            $primary config set client-output-buffer-limit "replica 1100k 0 0"
            $primary config set dual-channel-replication-enabled $enable
            $primary config set repl-diskless-sync-delay 0
            $replica config set dual-channel-replication-enabled $enable

            test "Toggle dual-channel-replication-enabled: $enable start" {    
                populate 1000 primary 10000
                $primary config set rdb-key-save-delay 0
                set prev_sync_full [s 0 sync_full]
                set prev_sync_partial [s 0 sync_partial_ok]

                $replica replicaof $primary_host $primary_port
                verify_replica_online $primary 0 500
                wait_for_sync $replica


                set cur_sync_full [s 0 sync_full]
                set cur_sync_partial [s 0 sync_partial_ok]
                if {$enable == "yes"} {
                    # Verify that dual channel replication sync was used
                    assert {$cur_sync_full == [expr $prev_sync_full + 1]}
                    assert {$cur_sync_partial == [expr $prev_sync_partial + 1]}
                } else {
                    # Verify that normal sync was used
                    assert {[s 0 sync_full] == [expr $prev_sync_full + 1]}
                    assert {[s 0 sync_partial_ok] == $prev_sync_partial}
                }

                $replica replicaof no one
                if {$enable == "yes"} {
                    # disable dual channel sync
                    $replica config set dual-channel-replication-enabled no
                    $primary config set dual-channel-replication-enabled no
                } else {
                    $replica config set dual-channel-replication-enabled yes
                    $primary config set dual-channel-replication-enabled yes
                }

                # Force replica to full sync next time
                populate 1000 primary 10000
                set prev_sync_full [s 0 sync_full]
                set prev_sync_partial [s 0 sync_partial_ok]

                $replica replicaof $primary_host $primary_port
                verify_replica_online $primary 0 500
                wait_for_sync $replica

                set cur_sync_full [s 0 sync_full]
                set cur_sync_partial [s 0 sync_partial_ok]
                if {$enable == "yes"} {
                    # Verify that normal sync was used
                    assert {$cur_sync_full == [expr $prev_sync_full + 1]}
                    assert {$cur_sync_partial == $prev_sync_partial}
                } else {
                    # Verify that dual channel replication sync was used
                    assert {$cur_sync_full == [expr $prev_sync_full + 1]}
                    assert {$cur_sync_partial == [expr $prev_sync_partial + 1]}
                }
                $replica replicaof no one
            }

            foreach test_instance {primary replica} {
                $primary config set dual-channel-replication-enabled $enable
                $replica config set dual-channel-replication-enabled $enable
                test "Online toggle dual-channel-replication-enabled on $test_instance, starting with '$enable'" {    
                    populate 1000 primary 10000
                    $primary config set rdb-key-save-delay 100000   

                    $replica replicaof $primary_host $primary_port
                    # wait for sync to start
                    if {$enable == "yes"} {
                        wait_for_condition 500 1000 {
                            [string match "*slave*,state=wait_bgsave*,type=rdb-channel*" [$primary info replication]] &&
                            [string match "*slave*,state=bg_transfer*,type=main-channel*" [$primary info replication]] &&
                            [s 0 rdb_bgsave_in_progress] eq 1
                        } else {
                            fail "replica didn't start a dual-channel sync session in time"
                        }
                    } else {
                        wait_for_condition 500 1000 {
                            [string match "*slave*,state=wait_bgsave*,type=replica*" [$primary info replication]] &&
                            [s 0 rdb_bgsave_in_progress] eq 1
                        } else {
                            fail "replica didn't start a normal full sync session in time"
                        }
                    }
                    # Toggle config
                    set new_value "yes"
                    if {$enable == "yes"} {
                        set new_value "no"
                    }
                    set instance $primary
                    if {$test_instance == "replica"} {
                        set instance $replica
                    }
                    $instance config set dual-channel-replication-enabled $new_value
                    # Wait for at least one server cron
                    after 1000

                    if {$enable == "yes"} {
                        # Verify that dual channel replication sync is still in progress
                        assert [string match "*slave*,state=wait_bgsave*,type=rdb-channel*" [$primary info replication]]
                        assert [string match "*slave*,state=bg_transfer*,type=main-channel*" [$primary info replication]]
                        assert {[s 0 rdb_bgsave_in_progress] eq 1}
                    } else {
                        # Verify that normal sync is still in progress
                        assert [string match "*slave*,state=wait_bgsave*,type=replica*" [$primary info replication]]
                        assert {[s 0 rdb_bgsave_in_progress] eq 1}
                    }
                    $replica replicaof no one
                    wait_for_condition 500 1000 {
                        [s -1 rdb_bgsave_in_progress] eq 0
                    } else {
                        fail "Primary should abort sync"
                    }
                }
            }
        }
    }
}

start_server {tags {"dual-channel-replication external:skip"}} {
    set replica1 [srv 0 client]
    set replica1_host [srv 0 host]
    set replica1_port [srv 0 port]
    set replica1_log [srv 0 stdout]
    start_server {} {
        set replica2 [srv 0 client]
        set replica2_host [srv 0 host]
        set replica2_port [srv 0 port]
        set replica2_log [srv 0 stdout]
        start_server {} {
            set primary [srv 0 client]
            set primary_host [srv 0 host]
            set primary_port [srv 0 port]
            set loglines [count_log_lines -1]

            populate 10000 primary 10
            $primary set key1 val1

            $primary config set repl-diskless-sync yes
            $primary config set repl-diskless-sync-delay 5; # allow both replicas to ask for sync
            $primary config set dual-channel-replication-enabled yes

            $replica1 config set dual-channel-replication-enabled yes
            $replica2 config set dual-channel-replication-enabled yes
            $replica1 config set repl-diskless-sync no
            $replica2 config set repl-diskless-sync no
            $replica1 config set loglevel debug
            $replica2 config set loglevel debug

            test "dual-channel-replication with multiple replicas" {
                $replica1 replicaof $primary_host $primary_port
                $replica2 replicaof $primary_host $primary_port
                verify_replica_online $primary 0 500
                verify_replica_online $primary 1 500

                wait_for_value_to_propagate_to_replica $primary $replica1 "key1"
                wait_for_value_to_propagate_to_replica $primary $replica2 "key1"

                assert {[s 0 total_forks] eq "1" }       
            }

            $replica1 replicaof no one
            $replica2 replicaof no one

            $replica1 config set dual-channel-replication-enabled yes
            $replica2 config set dual-channel-replication-enabled no

            $primary set key2 val2

            test "Test diverse replica sync: dual-channel on/off" {
                $replica1 replicaof $primary_host $primary_port
                $replica2 replicaof $primary_host $primary_port
                verify_replica_online $primary 0 500
                verify_replica_online $primary 1 500
                wait_for_value_to_propagate_to_replica $primary $replica1 "key2"
                wait_for_value_to_propagate_to_replica $primary $replica2 "key2"
                wait_for_condition 50 1000 {
                    [status $replica1 master_link_status] == "up"
                } else {
                    fail "Replica is not synced"
                }
            }

            $replica1 replicaof no one

            test "Test replica's buffer limit reached" {
                $primary config set repl-diskless-sync-delay 0
                $primary config set rdb-key-save-delay 10000
                # At this point we have about 10k keys in the db, 
                # We expect that the next full sync will take 100 seconds (10k*10000)ms
                # It will give us enough time to fill the replica buffer.
                $replica1 config set dual-channel-replication-enabled yes
                $replica1 config set client-output-buffer-limit "replica 16383 16383 0"

                $replica1 replicaof $primary_host $primary_port
                # Wait for replica to establish psync using main channel
                wait_for_condition 500 1000 {
                    [string match "*slave*,state=bg_transfer*,type=main-channel*" [$primary info replication]]
                } else {
                    fail "replica didn't start sync session in time"
                }  

                populate 10000 primary 10; # set ~ 100kb
                # Wait for replica's buffer limit reached
                wait_for_condition 50 1000 {
                    [log_file_matches $replica1_log "*Replication buffer limit reached (*), stopping buffering*"]
                } else {
                    fail "Replica buffer should fill"
                }
                assert {[s -2 replicas_replication_buffer_size] <= 16385*2}

                # Primary replication buffer should grow
                wait_for_condition 50 1000 {
                    [status $primary mem_total_replication_buffers] >= 81915
                } else {
                    fail "Primary should take the load"
                }
            }

            $replica1 replicaof no one
            $replica1 config set client-output-buffer-limit "replica 256mb 256mb 0"; # remove repl buffer limitation
            $primary config set rdb-key-save-delay 0

            wait_for_condition 500 1000 {
                [s 0 rdb_bgsave_in_progress] eq 0
            } else {
                fail "can't kill rdb child"
            }

            $primary set key3 val3
            
            test "dual-channel-replication fails when primary diskless disabled" {
                set cur_psync [status $primary sync_partial_ok]
                $primary config set repl-diskless-sync no

                $replica1 config set dual-channel-replication-enabled yes
                $replica1 replicaof $primary_host $primary_port

                # Wait for mitigation and resync
                wait_for_condition 50 1000 {
                    [status $replica1 master_link_status] == "up"
                } else {
                    fail "Replica is not synced"
                }
                wait_for_value_to_propagate_to_replica $primary $replica1 "key3"

                # Verify that we did not use dual-channel-replication sync
                assert {[status $primary sync_partial_ok] == $cur_psync}
            }
        }
    }
}

start_server {tags {"dual-channel-replication external:skip"}} {
    set replica [srv 0 client]
    set replica_host [srv 0 host]
    set replica_port [srv 0 port]
    set replica_log [srv 0 stdout]
    start_server {} {
        set primary [srv 0 client]
        set primary_host [srv 0 host]
        set primary_port [srv 0 port]
        # Create small enough db to be loaded before replica establish psync connection
        $primary set key1 val1

        $primary config set repl-diskless-sync yes
        $primary debug pause-after-fork 1
        $primary config set dual-channel-replication-enabled yes

        $replica config set dual-channel-replication-enabled yes
        $replica config set loglevel debug

        test "Test dual-channel-replication sync- psync established after rdb load" {
            $replica replicaof $primary_host $primary_port
            wait_for_log_messages -1 {"*Done loading RDB*"} 0 20 100
            wait_and_resume_process 0

            verify_replica_online $primary 0 500
            wait_for_condition 50 1000 {
                [status $replica master_link_status] == "up"
            } else {
                fail "Replica is not synced"
            }
            wait_for_value_to_propagate_to_replica $primary $replica "key1"
            # Confirm the occurrence of a race condition.
            wait_for_log_messages -1 {"*Dual channel replication: Psync established after rdb load*"} 0 20 100
        }

        # The test below needs the replica to have synced once, so that it has a
        # replication backlog when promoted. The test above does it, unless it was
        # skipped.
        if {![status $replica repl_backlog_active]} {
            $replica replicaof $primary_host $primary_port
            wait_and_resume_process 0
            wait_for_condition 50 100 {
                [status $replica master_link_status] eq "up"
            } else {
                fail "Replica didn't sync"
            }
        }

        test "Psync established after rdb load: replica restarts its AOF at the RDB offset" {
            # As a primary, the replica gets an offset of its own, far ahead of the
            # primary's, until the next sync replaces it.
            $replica replicaof no one
            $replica set big [string repeat x 100000]
            # The offset only moves with the backlog the previous sync created.
            assert {[status $replica master_repl_offset] > [status $primary master_repl_offset] + 50000}
            test_config_set $replica appendonly yes
            # Without fsyncs, the replica keeps acknowledging the offset at which it
            # restarted its AOF after the sync as fsynced.
            test_config_set $replica appendfsync no
            waitForBgrewriteaof $replica
            set loglines [count_log_lines -1]
            set primary_loglines [count_log_lines 0]
            set primary_replid [status $primary master_replid]

            # The primary stops itself after the fork. Resume it if the test fails
            # before it's resumed below.
            test_defer_fail [list resume_process [srv 0 pid]]
            $replica replicaof $primary_host $primary_port
            wait_for_log_messages -1 {"*PRIMARY <-> REPLICA sync: Finished with success*"} $loglines 50 100
            # The primary is paused, so PSYNC isn't established yet, but the replica
            # already took the replication ID and offset of the RDB, and reused the
            # RDB file as its AOF base.
            set endoff [lindex [wait_for_log_messages 0 {"*RDB end offset*"} $primary_loglines 50 100] 0]
            assert {[regexp {RDB end offset ([0-9]+)} $endoff -> rdb_offset]}
            set replid_before_psync [status $replica master_replid]
            set offset_before_psync [status $replica master_repl_offset]
            wait_and_resume_process 0
            assert_equal $primary_replid $replid_before_psync
            assert_equal $rdb_offset $offset_before_psync
            verify_log_message -1 "*Reused RDB file from primary sync as AOF base file*" $loglines
            wait_for_log_messages -1 {"*Dual channel replication: Psync established after rdb load*"} $loglines 50 100
            wait_for_condition 50 100 {
                [status $replica master_link_status] eq "up"
            } else {
                fail "Replica is not synced"
            }
            wait_for_ofs_sync $primary $replica
            assert_equal [status $primary master_replid] [status $replica master_replid]
            # The history it had as a primary is gone.
            assert_equal 0000000000000000000000000000000000000000 [status $replica master_replid2]

            # That offset is the one of the RDB, so the next write isn't fsynced.
            wait_replica_acked_ofs $primary $replica $replica_host $replica_port
            $primary set key2 val2
            assert_equal {0 0} [$primary waitaof 0 1 50]

            # The AOF has everything.
            wait_for_ofs_sync $primary $replica
            assert_equal [$primary debug digest] [$replica debug digest]
            $replica debug loadaof
            assert_equal [$primary debug digest] [$replica debug digest]
        }

        test "Psync established after rdb load: RESP AOF rewrite records replication offset" {
            # When aof-use-rdb-preamble is no, replicaSetupAfterRdbLoad() falls back
            # to restartAOFAfterSYNC() while repl_rdb_channel_state is
            # REPL_DUAL_CHANNEL_RDB_LOADED (before server.primary is resurrected).
            # rdbPopulateSaveInfo() must still populate replid/reploff/stream-db.
            $replica replicaof no one
            test_config_set $replica appendonly yes
            test_config_set $replica aof-use-rdb-preamble no
            test_config_set $replica aof-replication-offset yes
            waitForBgrewriteaof $replica
            set loglines [count_log_lines -1]
            set primary_loglines [count_log_lines 0]
            set primary_replid [status $primary master_replid]
            set retries [expr {$::valgrind ? 500 : 50}]

            test_defer_fail [list resume_process [srv 0 pid]]
            $replica replicaof $primary_host $primary_port
            wait_for_log_messages -1 {"*PRIMARY <-> REPLICA sync: Finished with success*"} $loglines $retries 100
            set endoff [lindex [wait_for_log_messages 0 {"*RDB end offset*"} $primary_loglines $retries 100] 0]
            assert {[regexp {RDB end offset ([0-9]+)} $endoff -> rdb_offset]}
            # Let the AOF rewrite finish while still in REPL_DUAL_CHANNEL_RDB_LOADED.
            waitForBgrewriteaof $replica
            set base_path [get_base_aof_path $replica]
            assert_match "*#HDR:v1;len:*;replid:$primary_replid;reploff:$rdb_offset;*" [read_binary_file $base_path]
            wait_and_resume_process 0
            wait_for_log_messages -1 {"*Dual channel replication: Psync established after rdb load*"} $loglines $retries 100
            wait_for_condition $retries 100 {
                [status $replica master_link_status] eq "up"
            } else {
                fail "Replica is not synced"
            }
            wait_for_ofs_sync $primary $replica
            assert_equal [$primary debug digest] [$replica debug digest]
        }
    }
}

start_server {tags {"dual-channel-replication external:skip"}} {
    set replica [srv 0 client]
    set replica_host [srv 0 host]
    set replica_port [srv 0 port]
    set replica_log [srv 0 stdout]
    start_server {} {
        set primary [srv 0 client]
        set primary_host [srv 0 host]
        set primary_port [srv 0 port]
        set backlog_size [expr {10 ** 5}]
        set loglines [count_log_lines -1]

        $primary config set repl-diskless-sync yes
        $primary config set dual-channel-replication-enabled yes
        $primary config set repl-backlog-size $backlog_size
        $primary config set loglevel debug
        $primary config set repl-diskless-sync-delay 0
        if {$::valgrind} {
            $primary config set repl-timeout 100
            $replica config set repl-timeout 100
        } else {
            $primary config set repl-timeout 30
            $replica config set repl-timeout 30
        }

        # Avoids timeout by keeping the RDB child alive longer while the replica is inactive
        $primary config set rdb-key-save-delay 200
        populate 10000 primary 10000
        
        set load_handle1 [start_one_key_write_load $primary_host $primary_port 100 "mykey1"]
        set load_handle2 [start_one_key_write_load $primary_host $primary_port 100 "mykey2"]
        set load_handle3 [start_one_key_write_load $primary_host $primary_port 100 "mykey3"]

        $replica config set dual-channel-replication-enabled yes
        $replica config set loglevel debug
        
        # Pause replica after primary fork
        $replica debug pause-after-fork 1

        test "dual-channel-replication: Primary COB growth with inactive replica" {
            $replica replicaof $primary_host $primary_port
            # Verify repl backlog can grow
            wait_for_condition 2000 10 {
                [s 0 mem_total_replication_buffers] > [expr {2 * $backlog_size}]
            } else {
                set cur [s 0 mem_total_replication_buffers]
                fail "Primary should allow backlog (have=$cur, need>[expr {2 * $backlog_size}]) to grow beyond its limits during dual-channel-replication sync handshake"
            }
            wait_and_resume_process -1

            verify_replica_online $primary 0 500
            wait_for_condition 50 1000 {
                [status $replica master_link_status] == "up"
            } else {
                fail "Replica is not synced"
            }
        }

        stop_write_load $load_handle1
        stop_write_load $load_handle2
        stop_write_load $load_handle3

    }
}

start_server {tags {"dual-channel-replication external:skip"}} {
    set replica1 [srv 0 client]
    set replica1_host [srv 0 host]
    set replica1_port [srv 0 port]
    set replica1_log [srv 0 stdout]
    start_server {} {
        set replica2 [srv 0 client]
        set replica2_host [srv 0 host]
        set replica2_port [srv 0 port]
        set replica2_log [srv 0 stdout]
        start_server {} {
            set primary [srv 0 client]
            set primary_host [srv 0 host]
            set primary_port [srv 0 port]
            set backlog_size [expr {10 ** 6}]
            set loglines [count_log_lines -1]

            $primary config set repl-diskless-sync yes
            $primary config set dual-channel-replication-enabled yes
            $primary config set repl-backlog-size $backlog_size
            $primary config set loglevel debug
            $primary config set repl-timeout 10
            $primary config set rdb-key-save-delay 10
            populate 1024 primary 16
            
            set load_handle0 [start_write_load $primary_host $primary_port 20]

            $replica1 config set dual-channel-replication-enabled yes
            $replica2 config set dual-channel-replication-enabled yes
            $replica1 config set loglevel debug
            $replica2 config set loglevel debug
            $replica1 config set repl-timeout 10
            $replica2 config set repl-timeout 10

            # Pause replicas after primary forks for
            $replica1 debug pause-after-fork 1
            $replica2 debug pause-after-fork 1
            test "Test dual-channel: primary tracking replica backlog refcount - start with empty backlog" {
                $replica1 replicaof $primary_host $primary_port
                set res [wait_for_log_messages 0 {"*Add rdb replica * no repl-backlog to track*"} $loglines 40 100]
                set res [wait_for_log_messages 0 {"*Attach replica rdb client*"} $loglines 20 100]
                set loglines [lindex $res 1]
                incr $loglines
                wait_and_resume_process -2
                verify_replica_online $primary 0 [expr {$::valgrind ? 7000 : 700}]
                wait_for_condition 50 1000 {
                    [status $replica1 master_link_status] == "up"
                } else {
                    fail "Replica is not synced"
                }
                $replica1 replicaof no one
                assert [string match *replicas_waiting_psync:0* [$primary info replication]]
            }

            test "Test dual-channel: primary tracking replica backlog refcount - start with backlog" {
                $replica2 replicaof $primary_host $primary_port
                set res [wait_for_log_messages 0 {"*Add rdb replica * tracking repl-backlog tail*"} $loglines 40 100]
                set loglines [lindex $res 1]
                incr $loglines
                wait_and_resume_process -1
                verify_replica_online $primary 0 [expr {$::valgrind ? 7000 : 700}]
                wait_for_condition 50 1000 {
                    [status $replica2 master_link_status] == "up"
                } else {
                    fail "Replica is not synced"
                }
                assert [string match *replicas_waiting_psync:0* [$primary info replication]]
            }

            stop_write_load $load_handle0
        }
    }
}

start_server {tags {"dual-channel-replication external:skip"}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]
    
    $primary config set repl-diskless-sync yes
    $primary config set dual-channel-replication-enabled yes
    $primary config set repl-backlog-size [expr {10 ** 6}]
    $primary config set loglevel debug
    $primary config set repl-timeout 10
    # generate small db
    populate 10 primary 10
    # Pause primary main process after fork
    $primary debug pause-after-fork 1
    # Give replica two second grace period before disconnection
    $primary debug delay-rdb-client-free-seconds 2

    start_server {} {
        set replica [srv 0 client]
        set replica_host [srv 0 host]
        set replica_port [srv 0 port]
        set replica_log [srv 0 stdout]
        set replica_pid  [srv 0 pid]
        set loglines [count_log_lines 0]
        
        set load_handle0 [start_write_load $primary_host $primary_port 20]

        $replica config set dual-channel-replication-enabled yes
        $replica config set loglevel debug
        $replica config set repl-timeout 10 

        test "Psync established after rdb load - within grace period" {
            # Test Sequence:
            # 1. Replica initiates synchronization via RDB channel.
            # 2. Primary's main process is suspended.
            # 3. Replica completes RDB loading and pauses before establishing PSYNC connection.
            # 4. Primary resumes operation and detects closed RDB channel.
            # 5. Replica resumes operation.
            # Expected outcome: Primary maintains RDB channel until replica establishes PSYNC connection.
            $replica replicaof $primary_host $primary_port
            wait_for_log_messages 0 {"*Done loading RDB*"} $loglines 100 100
            pause_process $replica_pid
            wait_and_resume_process -1
            wait_for_condition 50 100 {
                [string match {*replicas_waiting_psync:1*} [$primary info replication]]
            } else {
                fail "Primary freed RDB client before psync was established"
            }
            resume_process $replica_pid

            verify_replica_online $primary 0 500
            wait_for_condition 50 100 {
                [string match {*replicas_waiting_psync:0*} [$primary info replication]]
            } else {
                fail "Primary did not free repl buf block after psync establishment"
            }
            $replica replicaof no one
        }
        stop_write_load $load_handle0
    }
}

start_server {tags {"dual-channel-replication external:skip"}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]

    $primary config set repl-diskless-sync yes
    $primary config set dual-channel-replication-enabled yes
    $primary config set repl-backlog-size [expr {10 ** 6}]
    $primary config set loglevel debug
    $primary config set repl-timeout 10
    # generate small db
    populate 10 primary 10
    # Pause primary main process after fork
    $primary debug pause-after-fork 1
    # Give replica two second grace period before disconnection
    $primary debug delay-rdb-client-free-seconds 2

    start_server {} {
        set replica [srv 0 client]
        set replica_host [srv 0 host]
        set replica_port [srv 0 port]
        set replica_log [srv 0 stdout]
        set replica_pid  [srv 0 pid]
        set loglines [count_log_lines 0]
        
        set load_handle0 [start_write_load $primary_host $primary_port 20]

        $replica config set dual-channel-replication-enabled yes
        $replica config set loglevel debug
        $replica config set repl-timeout 10

        test "Psync established after RDB load - beyond grace period" {
            # Test Sequence:
            # 1. Replica initiates synchronization via RDB channel.
            # 2. Primary's main process is suspended.
            # 3. Replica completes RDB loading and pauses before establishing PSYNC connection.
            # 4. Primary resumes operation and detects closed RDB channel.
            # Expected outcome: Primary drops the RDB channel after grace period is done.
            $replica replicaof $primary_host $primary_port
            wait_for_log_messages 0 {"*Done loading RDB*"} $loglines 100 100
            pause_process $replica_pid
            wait_and_resume_process -1
            wait_for_condition 50 100 {
                [string match {*replicas_waiting_psync:1*} [$primary info replication]]
            } else {
                fail "Primary should wait before freeing repl block"
            }

            # Sync should fail once the replica ask for PSYNC using main channel
            set res [wait_for_log_messages -1 {"*Replica main channel failed to establish PSYNC within the grace period*"} 0 40 100]
            wait_for_condition 50 100 {
                [string match {*replicas_waiting_psync:0*} [$primary info replication]]
            } else {
                fail "Primary did not free waiting psync replica after grace period"
            }
            resume_process $replica_pid
        }
        stop_write_load $load_handle0
    }
}

start_server {tags {"dual-channel-replication external:skip"}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]
    set loglines [count_log_lines 0]

    $primary config set repl-diskless-sync yes
    $primary config set dual-channel-replication-enabled yes
    $primary config set client-output-buffer-limit "replica 1100k 0 0"
    $primary config set loglevel debug
    $primary debug delay-rdb-client-free-seconds 60
    # generate small db
    populate 10 primary 10
    start_server {} {
        set replica [srv 0 client]
        set replica_host [srv 0 host]
        set replica_port [srv 0 port]
        set replica_log [srv 0 stdout]
        set replica_pid  [srv 0 pid]
        
        set load_handle0 [start_write_load $primary_host $primary_port 60]
        set load_handle1 [start_write_load $primary_host $primary_port 60]
        set load_handle2 [start_write_load $primary_host $primary_port 60]
        set replica_loglines [count_log_lines 0]

        $replica config set dual-channel-replication-enabled yes
        $replica config set loglevel debug
        $replica config set repl-timeout 60
        $primary config set repl-backlog-size 1mb

        test "Test dual-channel-replication primary gets cob overrun before established psync" {
            # Pause primary main process after fork
            $primary debug pause-after-fork 1
            $replica replicaof $primary_host $primary_port
            wait_for_log_messages 0 {"*Done loading RDB*"} 0 5000 10

            # At this point rdb is loaded but psync hasn't been established yet. 
            # Pause the replica so the primary main process will wake up while the
            # replica is unresponsive. We expect the main process to fill the COB and disconnect the replica.
            pause_process $replica_pid
            wait_and_resume_process -1
            $primary debug pause-after-fork 0
            # Use a generous retry budget: under valgrind the primary fills the
            # COB much more slowly, and the write load needs time to overflow
            # the limit before the disconnect log appears.
            wait_for_log_messages -1 {"*Client * closed * for overcoming of output buffer limits.*"} $loglines 500 100
            wait_for_condition 50 100 {
                [string match {*replicas_waiting_psync:0*} [$primary info replication]]
            } else {
                fail "Primary did not free repl buf block after sync failure"
            }
            # Full sync will be triggered after the replica is reconnected, pause primary main process after fork.
            # In this way, in the subsequent replicaof no one, we won't get the LOADING error if the replica reconnects
            # too quickly and enters the loading state.
            $primary debug pause-after-fork 1
            set replica_loglines [count_log_lines 0]
            resume_process $replica_pid
            set res [wait_for_log_messages -1 {"*Unable to partial resync with replica * for lack of backlog*"} $loglines 200 100]
            set loglines [lindex $res 1]

            # Waiting for the primary to enter the paused state, that is, make sure that bgsave is triggered.
            wait_process_paused [srv -1 pid]
            wait_for_log_messages 0 {"*Done loading RDB*"} $replica_loglines 5000 10
            $replica replicaof no one
            # Resume the primary and make sure the sync is dropped.
            resume_process [srv -1 pid]
            $primary debug pause-after-fork 0
            wait_for_condition 500 1000 {
                [s -1 rdb_bgsave_in_progress] eq 0
            } else {
                fail "Primary should abort sync"
            }
        }
        # On failure the test skips its own resume_process, leaving the primary armed with
        # pause-after-fork. It then stops itself when the fork lands and blocks the commands below,
        # which have no read timeout. Resume, disarm, resume again in case the fork landed in
        # between. No-ops when the test passed.
        resume_process [srv -1 pid]
        $primary debug pause-after-fork 0
        resume_process [srv -1 pid]
        stop_write_load $load_handle0
        stop_write_load $load_handle1
        stop_write_load $load_handle2
    }
    # speed up termination
    $primary config set shutdown-timeout 0
}

start_server {tags {"dual-channel-replication external:skip"}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]
    set loglines [count_log_lines 0]

    $primary config set repl-diskless-sync yes
    $primary config set dual-channel-replication-enabled yes
    $primary config set client-output-buffer-limit "replica 1100k 0 0"
    $primary config set loglevel debug
    start_server {} {
        set replica [srv 0 client]
        set replica_host [srv 0 host]
        set replica_port [srv 0 port]
        set replica_log [srv 0 stdout]
        set replica_pid  [srv 0 pid]
        
        set load_handle0 [start_write_load $primary_host $primary_port 60]
        set load_handle1 [start_write_load $primary_host $primary_port 60]
        set load_handle2 [start_write_load $primary_host $primary_port 60]

        $replica config set dual-channel-replication-enabled yes
        $replica config set loglevel debug
        $replica config set repl-timeout 60
        $primary config set repl-backlog-size 1mb
        
        $primary debug populate 1000 primary 100000
        # Set primary with a slow rdb generation, so that we can easily intercept loading
        # 10ms per key, with 1000 keys is 10 seconds
        $primary config set rdb-key-save-delay 10000

        test "Test dual-channel-replication primary gets cob overrun during replica rdb load" {
            set cur_client_closed_count [s -1 client_output_buffer_limit_disconnections]
            $replica debug pause-after-fork 1
            $replica replicaof $primary_host $primary_port
            wait_for_condition 500 1000 {
                [s -1 client_output_buffer_limit_disconnections] > $cur_client_closed_count
            } else {
                fail "Primary should disconnect replica due to COB overrun"
            }

            wait_for_condition 50 100 {
                [string match {*replicas_waiting_psync:0*} [$primary info replication]]
            } else {
                fail "Primary did not free repl buf block after sync failure"
            }

            # Increase the delay to make sure the replica doesn't start another sync
            # after it resumes after the first one.
            $primary config set repl-diskless-sync-delay 100
            wait_and_resume_process 0
            $replica debug pause-after-fork 0
            set res [wait_for_log_messages -1 {"*Unable to partial resync with replica * for lack of backlog*"} $loglines 200 100]
            set loglines [lindex $res 0]
        }
        stop_write_load $load_handle0
        stop_write_load $load_handle1
        stop_write_load $load_handle2
    }
}

start_server {tags {"dual-channel-replication external:skip"}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]
    set loglines [count_log_lines 0]

    $primary config set repl-diskless-sync yes
    $primary config set dual-channel-replication-enabled yes
    $primary config set loglevel debug
    $primary config set repl-diskless-sync-delay 5
    $primary config set client-output-buffer-limit "replica 0 0 0"

    # Generating RDB will cost 5s(10000 * 0.0005s)
    $primary debug populate 10000 primary 1
    $primary config set rdb-key-save-delay 500
    $primary config set dual-channel-replication-enabled yes

    start_server {} {
        set replica1 [srv 0 client]
        $replica1 config set dual-channel-replication-enabled yes
        $replica1 config set loglevel debug
        start_server {} {
            set replica2 [srv 0 client]
            $replica2 config set dual-channel-replication-enabled yes
            $replica2 config set loglevel debug
            $replica2 config set repl-timeout 60

            set load_handle [start_one_key_write_load $primary_host $primary_port 100 "mykey1"]
            test "Sync should continue if not all slaves dropped" {
                $replica1 replicaof $primary_host $primary_port
                $replica2 replicaof $primary_host $primary_port

                wait_for_condition 50 1000 {
                    [status $primary rdb_bgsave_in_progress] == 1
                } else {
                    fail "Sync did not start"
                }
                # Wait for both replicas main conns to establish psync
                wait_for_condition 50 1000 {
                    [status $primary sync_partial_ok] == 2
                } else {
                    fail "Replicas main conns didn't establish psync [status $primary sync_partial_ok]"
                }
                catch {$replica1 shutdown nosave}
                wait_for_condition 50 2000 {
                    [status $replica2 master_link_status] == "up" &&
                    [status $primary sync_full] == 2 &&
                    ([status $primary sync_partial_ok] == 2)
                } else {
                    fail "Sync session interrupted\n
                        sync_full:[status $primary sync_full]\n
                        sync_partial_ok:[status $primary sync_partial_ok]"
                }
            }
            
            $replica2 replicaof no one

            # Generating RDB will cost 500s(1000000 * 0.0001s)
            $primary debug populate 1000000 primary 1
            $primary config set rdb-key-save-delay 100
    
            test "Primary abort sync if all slaves dropped dual-channel-replication" {
                set cur_psync [status $primary sync_partial_ok]
                $replica2 replicaof $primary_host $primary_port

                wait_for_condition 50 1000 {
                    [status $primary rdb_bgsave_in_progress] == 1
                } else {
                    fail "Sync did not start"
                }
                # Wait for both replicas main conns to establish psync
                wait_for_condition 50 1000 {
                    [status $primary sync_partial_ok] == $cur_psync + 1
                } else {
                    fail "Replicas main conns didn't establish psync [status $primary sync_partial_ok]"
                }

                catch {$replica2 shutdown nosave}
                wait_for_condition 50 1000 {
                    [status $primary rdb_bgsave_in_progress] == 0
                } else {
                    fail "Primary should abort the sync"
                }
            }
            stop_write_load $load_handle
        }
    }
}


start_server {tags {"dual-channel-replication external:skip"}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]
    set loglines [count_log_lines 0]

    $primary config set repl-diskless-sync yes
    $primary config set dual-channel-replication-enabled yes
    $primary config set loglevel debug
    $primary config set repl-diskless-sync-delay 0
    # Generating RDB will cost 500s(1000000 * 0.0001s)
    $primary debug populate 1000000 primary 1
    $primary config set rdb-key-save-delay 100
    
    start_server {} {
        set replica [srv 0 client]
        set replica_host [srv 0 host]
        set replica_port [srv 0 port]
        set replica_log [srv 0 stdout]

        set load_handle [start_write_load $primary_host $primary_port 20]

        $replica config set dual-channel-replication-enabled yes
        $replica config set loglevel debug
        $replica config set repl-timeout 10
        test "Test dual-channel-replication replica main channel disconnected" {
            $replica replicaof $primary_host $primary_port
            # Wait for sync session to start
            wait_for_condition 500 1000 {
                [string match "*slave*,state=wait_bgsave*,type=rdb-channel*" [$primary info replication]] &&
                [string match "*slave*,state=bg_transfer*,type=main-channel*" [$primary info replication]] &&
                [s -1 rdb_bgsave_in_progress] eq 1
            } else {
                fail "replica didn't start sync session in time"
            }            

            $primary debug log "killing replica main connection"
            set replica_main_conn_id [get_client_id_by_last_cmd $primary "psync"]
            assert {$replica_main_conn_id != ""}
            set loglines [count_log_lines -1]
            $primary config set repl-diskless-sync-delay 5; # allow catch failed sync before retry
            $primary client kill id $replica_main_conn_id
            # Wait for primary to abort the sync
            wait_for_condition 50 1000 {
                [string match {*replicas_waiting_psync:0*} [$primary info replication]]
            } else {
                fail "Primary did not free repl buf block after sync failure"
            }
            wait_for_log_messages -1 {"*Background RDB transfer error*"} $loglines 100 100
        }

        test "Test dual channel replication slave of no one after main conn kill" {
            $replica replicaof no one
            wait_for_condition 500 1000 {
                [s -1 rdb_bgsave_in_progress] eq 0
            } else {
                fail "Primary should abort sync"
            }
        }

        test "Test dual-channel-replication replica rdb connection disconnected" {
            $primary config set repl-diskless-sync-delay 0
            $replica replicaof $primary_host $primary_port
            # Wait for sync session to start
            wait_for_condition 500 1000 {
                [string match "*slave*,state=wait_bgsave*,type=rdb-channel*" [$primary info replication]] &&
                [string match "*slave*,state=bg_transfer*,type=main-channel*" [$primary info replication]] &&
                [s -1 rdb_bgsave_in_progress] eq 1
            } else {
                fail "replica didn't start sync session in time"
            }            

            set replica_rdb_channel_id [get_client_id_by_last_cmd $primary "sync"]
            $primary debug log "killing replica rdb connection $replica_rdb_channel_id"
            assert {$replica_rdb_channel_id != ""}
            set loglines [count_log_lines -1]
            $primary config set repl-diskless-sync-delay 5; # allow catch failed sync before retry
            $primary client kill id $replica_rdb_channel_id
            # Wait for primary to abort the sync
            wait_for_log_messages -1 {"*Background RDB transfer error*"} $loglines 100 100
        }

        test "Test dual channel replication slave of no one after rdb conn kill" {
            $replica replicaof no one
            wait_for_condition 500 1000 {
                [s -1 rdb_bgsave_in_progress] eq 0
            } else {
                fail "Primary should abort sync"
            }
        }

        test "Test dual-channel-replication primary reject set-rdb-client after client killed" {
            $primary config set repl-diskless-sync-delay 0
            # Ensure replica main channel will not handshake before rdb client is killed
            $replica debug pause-after-fork 1
            $replica replicaof $primary_host $primary_port
            # Wait for sync session to start
            wait_for_condition 500 1000 {
                [string match "*slave*,state=wait_bgsave*,type=rdb-channel*" [$primary info replication]] &&
                [s -1 rdb_bgsave_in_progress] eq 1
            } else {
                fail "replica didn't start sync session in time"
            }

            set replica_rdb_channel_id [get_client_id_by_last_cmd $primary "sync"]
            assert {$replica_rdb_channel_id != ""}
            $primary debug log "killing replica rdb connection $replica_rdb_channel_id"
            $primary config set repl-diskless-sync-delay 5; # allow catch failed sync before retry
            $primary client kill id $replica_rdb_channel_id
            # Wait for primary to abort the sync
            wait_and_resume_process 0
            wait_for_condition 10000000 10 {
                [s -1 rdb_bgsave_in_progress] eq 0 &&
                [string match {*replicas_waiting_psync:0*} [$primary info replication]]
            } else {
                fail "Primary should abort sync"
            }
            # Verify primary reject replconf set-rdb-client-id
            set res [catch {$primary replconf set-rdb-client-id $replica_rdb_channel_id} err]
            assert [string match *ERR* $err]
        }
        stop_write_load $load_handle
    }
}

start_server {tags {"dual-channel-replication external:skip"}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]
    set loglines [count_log_lines 0]

    $primary config set repl-diskless-sync yes
    $primary config set dual-channel-replication-enabled yes
    $primary config set loglevel debug
    $primary config set repl-diskless-sync-delay 0; # don't wait for other replicas

    # Generating RDB will cost 100s
    $primary debug populate 10000 primary 1
    $primary config set rdb-key-save-delay 10000
    
    start_server {} {
        set replica_1 [srv 0 client]
        set replica_host_1 [srv 0 host]
        set replica_port_1 [srv 0 port]
        set replica_log_1 [srv 0 stdout]
        
        $replica_1 config set dual-channel-replication-enabled yes
        $replica_1 config set loglevel debug
        $replica_1 config set repl-timeout 10
        start_server {} {
            set replica_2 [srv 0 client]
            set replica_host_2 [srv 0 host]
            set replica_port_2 [srv 0 port]
            set replica_log_2 [srv 0 stdout]
            
            set load_handle [start_write_load $primary_host $primary_port 20]

            $replica_2 config set dual-channel-replication-enabled yes
            $replica_2 config set loglevel debug
            $replica_2 config set repl-timeout 10
            test "Test replica unable to join dual channel replication sync after started" {
                $replica_1 replicaof $primary_host $primary_port
                # Wait for sync session to start
                wait_for_condition 50 100 {
                    [s -2 rdb_bgsave_in_progress] eq 1
                } else {
                    fail "replica didn't start sync session in time1"
                }
                $replica_2 replicaof $primary_host $primary_port
                wait_for_log_messages -2 {"*Current BGSAVE has socket target. Waiting for next BGSAVE for SYNC*"} $loglines 100 1000
            }
            stop_write_load $load_handle
        }
    }
}

start_server {tags {"dual-channel-replication external:skip"}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]
    set loglines [count_log_lines 0]

    $primary config set repl-diskless-sync yes
    $primary config set dual-channel-replication-enabled yes
    $primary config set loglevel debug
    $primary config set repl-diskless-sync-delay 0

    # Generating RDB will cost 100 sec to generate
    $primary debug populate 100000 primary 1
    $primary config set rdb-key-save-delay 1000
    
    start_server {} {
        set replica [srv 0 client]
        set replica_host [srv 0 host]
        set replica_port [srv 0 port]
        set replica_log [srv 0 stdout]
        
        $replica config set dual-channel-replication-enabled yes
        $replica config set loglevel debug
        $replica config set repl-timeout 10
        $replica config set loading-process-events-interval-bytes 1024
        set load_handle [start_one_key_write_load $primary_host $primary_port 100 "mykey"]
        test "Replica recover rdb-connection killed" {
            $replica replicaof $primary_host $primary_port
            # Wait for sync session to start
            wait_for_condition 500 1000 {
                [string match "*slave*,state=wait_bgsave*,type=rdb-channel*" [$primary info replication]] &&
                [string match "*slave*,state=bg_transfer*,type=main-channel*" [$primary info replication]] &&
                [s -1 rdb_bgsave_in_progress] eq 1
            } else {
                fail "replica didn't start sync session in time"
            }            

            $primary debug log "killing replica rdb connection"
            set replica_rdb_channel_id [get_client_id_by_last_cmd $primary "sync"]
            assert {$replica_rdb_channel_id != ""}
            set loglines [count_log_lines -1]
            $primary config set repl-diskless-sync-delay 5; # allow catch failed sync before retry
            $primary client kill id $replica_rdb_channel_id
            # Wait for primary to abort the sync
            wait_for_condition 50 1000 {
                [string match {*replicas_waiting_psync:0*} [$primary info replication]]
            } else {
                fail "Primary did not free repl buf block after sync failure"
            }
            $primary config set repl-diskless-sync-delay 0
            wait_for_log_messages -1 {"*Background RDB transfer error*"} $loglines 100 100
            # Replica should retry
            wait_for_condition 500 1000 {
                [string match "*slave*,state=wait_bgsave*,type=rdb-channel*" [$primary info replication]] &&
                [string match "*slave*,state=bg_transfer*,type=main-channel*" [$primary info replication]] &&
                [s -1 rdb_bgsave_in_progress] eq 1
            } else {
                fail "replica didn't retry after connection close"
            }
        }
        stop_write_load $load_handle
    }
}

start_server {tags {"dual-channel-replication external:skip"}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]
    set loglines [count_log_lines 0]

    $primary config set repl-diskless-sync yes
    $primary config set dual-channel-replication-enabled yes
    $primary config set loglevel debug
    $primary config set repl-diskless-sync-delay 0

    # Generating RDB will cost 100 sec to generate
    $primary debug populate 100000 primary 1
    $primary config set rdb-key-save-delay 1000
    
    start_server {} {
        set replica [srv 0 client]
        set replica_host [srv 0 host]
        set replica_port [srv 0 port]
        set replica_log [srv 0 stdout]
        
        $replica config set dual-channel-replication-enabled yes
        $replica config set loglevel debug
        $replica config set repl-timeout 10
        $replica config set loading-process-events-interval-bytes 1024
        set load_handle [start_one_key_write_load $primary_host $primary_port 100 "mykey"]
        test "Replica recover main-connection killed" {
            $replica replicaof $primary_host $primary_port
            # Wait for sync session to start
            wait_for_condition 500 1000 {
                [string match "*slave*,state=wait_bgsave*,type=rdb-channel*" [$primary info replication]] &&
                [string match "*slave*,state=bg_transfer*,type=main-channel*" [$primary info replication]] &&
                [s -1 rdb_bgsave_in_progress] eq 1
            } else {
                fail "replica didn't start sync session in time"
            }            
            $primary debug log "killing replica main connection"
            set replica_main_conn_id [get_client_id_by_last_cmd $primary "psync"]
            assert {$replica_main_conn_id != ""}
            set loglines [count_log_lines -1]
            $primary config set repl-diskless-sync-delay 5; # allow catch failed sync before retry
            $primary client kill id $replica_main_conn_id
            # Wait for primary to abort the sync
            wait_for_condition 50 1000 {
                [string match {*replicas_waiting_psync:0*} [$primary info replication]]
            } else {
                fail "Primary did not free repl buf block after sync failure"
            }
            $primary config set repl-diskless-sync-delay 0
            wait_for_log_messages -1 {"*Background RDB transfer error*"} $loglines 100 100
            # Replica should retry
            wait_for_condition 500 1000 {
                [string match "*slave*,state=wait_bgsave*,type=rdb-channel*" [$primary info replication]] &&
                [string match "*slave*,state=bg_transfer*,type=main-channel*" [$primary info replication]] &&
                [s -1 rdb_bgsave_in_progress] eq 1
            } else {
                fail "replica didn't retry after connection close"
            }    
        }
        stop_write_load $load_handle
    }
}


start_server {tags {"dual-channel-replication external:skip"}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]

    $primary config set repl-diskless-sync yes
    $primary config set dual-channel-replication-enabled yes
    $primary config set repl-diskless-sync-delay 0

    # Generating RDB will take 100 sec to generate
    $primary debug populate 1000000 primary 1
    $primary config set rdb-key-save-delay 10
    
    start_server {} {
        set replica [srv 0 client]
        set replica_host [srv 0 host]
        set replica_port [srv 0 port]
        set replica_log [srv 0 stdout]

        $replica config set dual-channel-replication-enabled yes
        $replica config set loglevel debug
        $replica config set repl-diskless-load flush-before-load
        $replica config set loading-process-events-interval-bytes 1024

        if {$::valgrind} {
            $primary config set repl-timeout 100
            $replica config set repl-timeout 100
            set max_tries 5000
        } else {
            $primary config set repl-timeout 10
            $replica config set repl-timeout 10
            set max_tries 1000
        }

        test "Replica notice main-connection killed during rdb load callback" {; # https://github.com/valkey-io/valkey/issues/1152
            set loglines [count_log_lines 0]
            $replica replicaof $primary_host $primary_port
            # Wait for sync session to start
            wait_for_condition 500 1000 {
                [string match "*slave*,state=wait_bgsave*,type=rdb-channel*" [$primary info replication]] &&
                [string match "*slave*,state=bg_transfer*,type=main-channel*" [$primary info replication]] &&
                [s -1 rdb_bgsave_in_progress] eq 1
            } else {
                fail "replica didn't start sync session in time"
            }
            wait_for_log_messages 0 {"*Loading RDB produced by Valkey version*"} $loglines 100 100
            $primary set key val
            set replica_main_conn_id [get_client_id_by_last_cmd $primary "psync"]
            $primary config set repl-diskless-sync-delay 5; # allow catch failed sync before retry
            $primary debug log "killing replica main connection $replica_main_conn_id"
            assert {$replica_main_conn_id != ""}
            set loglines [count_log_lines 0]
            $primary config set rdb-key-save-delay 0; # disable delay to allow next sync to succeed
            $primary client kill id $replica_main_conn_id
            # Wait for primary to abort the sync
            wait_for_condition 50 1000 {
                [string match {*replicas_waiting_psync:0*} [$primary info replication]]
            } else {
                fail "Primary did not free repl buf block after sync failure"
            }
            wait_for_log_messages 0 {"*Failed trying to load the PRIMARY synchronization DB from socket*"} $loglines $max_tries 10
            verify_replica_online $primary 0 $max_tries
        }
    }
}

start_server {tags {"dual-channel-replication external:skip"}} {
    set primary [srv 0 client]
    $primary config set dual-channel-replication-enabled yes
    $primary config set repl-diskless-sync yes
    $primary config set repl-diskless-sync-delay 0
    $primary debug populate 20000 key 100
    start_server {} {
        set replica [srv 0 client]
        set replica_pid [srv 0 pid]
        $replica config set dual-channel-replication-enabled yes
        $replica config set repl-diskless-load disabled
        $replica config set loading-process-events-interval-bytes 1024
        # 20000 keys * 500 us: the load takes about 10 s.
        $replica config set key-load-delay 500
        test "Disk-loading replica survives a main channel drop during the RDB load" {
            set loglines [count_log_lines 0]
            $replica replicaof [srv -1 host] [srv -1 port]
            wait_for_log_messages 0 {"*Loading RDB produced by*"} $loglines 1000 10
            # Abort with replication data buffered on the replica.
            $primary set key val
            wait_for_condition 500 10 {
                [s 0 replicas_repl_buffer_size] > 0
            } else {
                fail "Replica did not buffer the write during the load"
            }
            $primary client kill type replica
            wait_for_log_messages 0 {"*RDB load aborted because the replication link was lost*"} $loglines 1000 10
            wait_for_log_messages 0 {"*Failed trying to load the PRIMARY synchronization DB from disk*"} $loglines 1000 10
            assert {[process_is_alive $replica_pid]}

            # The aborted load is discarded and the next full sync completes.
            $replica config set key-load-delay 0
            wait_for_condition 500 20 {
                [s 0 master_link_status] eq {up} && [$replica dbsize] == [$primary dbsize]
            } else {
                fail "Replica did not resync after the aborted load"
            }
        }
    }
}

test "Test dual-channel-replication replica can lazyfree the local buffer" {
    start_server {tags {"dual-channel-replication external:skip"}} {
        set primary [srv 0 client]
        set primary_host [srv 0 host]
        set primary_port [srv 0 port]

        $primary config set repl-diskless-sync yes
        $primary config set dual-channel-replication-enabled yes
        $primary config set repl-diskless-sync-delay 0
        # Generating RDB will cost 500s (1000000 * 0.0001s)
        $primary debug populate 1000000 primary 1
        $primary config set rdb-key-save-delay 100

        start_server {} {
            set replica [srv 0 client]

            $replica config set dual-channel-replication-enabled yes

            # Wait for sync session to start
            $replica replicaof $primary_host $primary_port
            wait_for_condition 1000 50 {
                [string match "*slave*,state=wait_bgsave*,type=rdb-channel*" [$primary info replication]] &&
                [string match "*slave*,state=bg_transfer*,type=main-channel*" [$primary info replication]] &&
                [s -1 rdb_bgsave_in_progress] eq 1
            } else {
                fail "replica didn't start sync session in time"
            }

            # Get the main channel connection id while sync is still in progress.
            set replica_main_conn_id [get_client_id_by_last_cmd $primary "psync"]
            assert_not_equal $replica_main_conn_id ""

            # Adding more data to replica local buffer
            set bigstr [string repeat x 1000000]
            for {set j 0} {$j < 10} {incr j} {
                $primary set key $bigstr
            }

            # Kill the main channel so that the replica will abort the sync
            $primary client kill id $replica_main_conn_id

            # Wait for replica to abort the sync and lazyfree the local buffer.
            wait_for_condition 1000 50 {
                [s lazyfreed_objects] > 0
            } else {
                fail "Replica did not lazyfree repl buf block after sync failure"
            }
        }
    }
}

test "Test dual-channel-replication replica can lazyfree the local buffer" {
    start_server {tags {"dual-channel-replication external:skip"}} {
        set primary [srv 0 client]
        set primary_host [srv 0 host]
        set primary_port [srv 0 port]

        $primary config set repl-diskless-sync yes
        $primary config set dual-channel-replication-enabled yes
        $primary config set repl-diskless-sync-delay 0
        # Generating RDB will cost 500s (1000000 * 0.0001s)
        $primary debug populate 1000000 primary 1
        $primary config set rdb-key-save-delay 100

        start_server {} {
            set replica [srv 0 client]

            $replica config set dual-channel-replication-enabled yes

            # Wait for sync session to start
            $replica replicaof $primary_host $primary_port
            wait_for_condition 1000 50 {
                [string match "*slave*,state=wait_bgsave*,type=rdb-channel*" [$primary info replication]] &&
                [string match "*slave*,state=bg_transfer*,type=main-channel*" [$primary info replication]] &&
                [s -1 rdb_bgsave_in_progress] eq 1
            } else {
                fail "replica didn't start sync session in time"
            }

            # Get the main channel connection id while sync is still in progress.
            set replica_main_conn_id [get_client_id_by_last_cmd $primary "psync"]
            assert_not_equal $replica_main_conn_id ""

            # Adding more data to replica local buffer
            set bigstr [string repeat x 1000000]
            for {set j 0} {$j < 10} {incr j} {
                $primary set key $bigstr
            }

            # Kill the main channel so that the replica will abort the sync
            $primary client kill id $replica_main_conn_id

            # Wait for replica to abort the sync and lazyfree the local buffer.
            wait_for_condition 1000 50 {
                [s lazyfreed_objects] > 0
            } else {
                fail "Replica did not lazyfree repl buf block after sync failure"
            }
        }
    }
}

start_server {tags {"dual-channel-replication external:skip"}} {
    set replica [srv 0 client]
    set replica_host [srv 0 host]
    set replica_port [srv 0 port]
    start_server {} {
        set primary [srv 0 client]
        set primary_host [srv 0 host]
        set primary_port [srv 0 port]

        # Configure primary with delayed sync to observe handshake state
        $primary config set repl-diskless-sync yes
        $primary config set repl-diskless-sync-delay 1000
        $primary config set dual-channel-replication-enabled yes

        # Configure replica with announced IP
        $replica config set dual-channel-replication-enabled yes
        $replica config set replica-announce-ip "5.5.5.5"

        test "dual-channel-replication rdb-channel reports replica-announce-ip" {
            $replica replicaof $primary_host $primary_port

            # Wait for replica to enter wait_bgsave state (rdb-channel established)
            wait_for_condition 50 1000 {
                [string match *state=wait_bgsave* [$primary info replication]]
            } else {
                fail "Replica does not enter wait_bgsave state"
            }

            # Verify the rdb-channel shows the announced IP, not connection IP
            set info [$primary info replication]
            assert_match "*ip=5.5.5.5,*type=rdb-channel*" $info
        }

        # Allow sync to complete
        $primary config set repl-diskless-sync-delay 0

        test "dual-channel-replication sync completes with replica-announce-ip" {
            verify_replica_online $primary 0 500
            wait_for_condition 50 1000 {
                [string match *connected_slaves:1* [$primary info]]
            } else {
                fail "Replica failed to sync"
            }
        }
    }
}

test "Dual channel replication buffer memory fields" {
    start_server {tags {"dual-channel-replication external:skip"}} {
        set primary [srv 0 client]
        set primary_host [srv 0 host]
        set primary_port [srv 0 port]
        set primary_srv_id -1

        $primary config set repl-diskless-sync yes
        $primary config set repl-diskless-sync-delay 0
        $primary config set dual-channel-replication-enabled yes
        $primary config set repl-backlog-size 1
        $primary config set client-output-buffer-limit "replica 0 0 0"

        $primary config set rdb-key-save-delay 2000000
        for {set j 0} {$j < 1000} {incr j} {
            $primary set "key-$j" $j
        }

        start_server {} {
            set replica [srv 0 client]
            set replica_srv_id 0

            $replica config set dual-channel-replication-enabled yes
            $replica config set loading-process-events-interval-bytes 1024
            $replica config set client-output-buffer-limit "replica 0 0 0"

            $replica replicaof $primary_host $primary_port

            # Ensure that all states meet our expectations.
            wait_for_condition 1000 50 {
                [string match "*slave*,state=wait_bgsave*,type=rdb-channel*" [$primary info replication]] &&
                [string match "*slave*,state=bg_transfer*,type=main-channel*" [$primary info replication]] &&
                [s $primary_srv_id rdb_bgsave_in_progress] eq 1 &&
                [s $replica_srv_id master_sync_in_progress] eq 1
            } else {
                fail "replica didn't start a dual-channel sync session in time"
            }

            # Added some data to primary, the replica will cache it in its local buffer.
            # Here we will use 50MB memory.
            set bigstr [string repeat x 1024000]
            for {set j 0} {$j < 50} {incr j} {
                $primary set key $bigstr
            }

            # Waiting for data to be transferred from the primary to the replica.
            wait_for_condition 1000 50 {
               [s $primary_srv_id mem_total_replication_buffers] < [expr 1024000 * 10] &&
               [s $replica_srv_id mem_total_replication_buffers] > [expr 1024000 * 40]
            } else {
                fail "replica didn't receive the data in time"
            }

            # Primary side check. Capture INFO and MEMORY STATS in one EXEC so the
            # replication buffer cannot change between the two snapshots.
            $primary multi
            $primary info
            $primary memory stats
            lassign [$primary exec] primary_info primary_memory_stats

            # Primary's total replication buffers check.
            assert_lessthan_equal [getInfoProperty $primary_info mem_total_replication_buffers] [expr 1024000 * 10]

            # Primary's replicas replication buffer should be 0.
            assert_equal 0 [getInfoProperty $primary_info mem_replicas_repl_buffer]
            assert_equal 0 [dict get $primary_memory_stats replicas.repl.buffer]

            # Replica side check. The pending replication buffer keeps growing while
            # the RDB transfer is in progress, so take both views from one EXEC.
            $replica multi
            $replica info
            $replica memory stats
            lassign [$replica exec] replica_info replica_memory_stats

            # Replica's memory overhead check.
            assert_morethan_equal [getInfoProperty $replica_info used_memory_overhead] [expr 1024000 * 40]
            assert_equal [getInfoProperty $replica_info used_memory_overhead] [dict get $replica_memory_stats overhead.total]

            # Replica's total replication buffers check. It should be equal to the replica replication buffer.
            assert_morethan_equal [getInfoProperty $replica_info mem_total_replication_buffers] [expr 1024000 * 40]
            assert_equal [getInfoProperty $replica_info mem_replicas_repl_buffer] [getInfoProperty $replica_info mem_total_replication_buffers]
            assert_equal [getInfoProperty $replica_info mem_replicas_repl_buffer] [dict get $replica_memory_stats replicas.repl.buffer]

            # Replica's replica replication buffer size check.
            assert_morethan_equal [getInfoProperty $replica_info replicas_repl_buffer_size] [expr 1024000 * 40]
            assert_morethan_equal [getInfoProperty $replica_info replicas_repl_buffer_peak] [expr 1024000 * 40]
        }
    }
}

start_server {tags {"dual-channel-replication external:skip"}} {
    set replica [srv 0 client]
    set replica_host [srv 0 host]
    set replica_port [srv 0 port]
    set replica_log [srv 0 stdout]
    start_server {} {
        set primary [srv 0 client]
        set primary_host [srv 0 host]
        set primary_port [srv 0 port]

        $primary config set dual-channel-replication-enabled yes
        $primary config set repl-diskless-sync yes
        $primary config set repl-diskless-sync-delay 0
        $replica config set dual-channel-replication-enabled yes

        # A small hash with field-level TTLs (HEXPIRE) keeps the listpack
        # encoding with tagged expiry metadata, which can only be serialized
        # in RDB version >= 81 (or as HASH_2 triplets for RDB 80 targets).
        # The primary must learn the replica's version over the RDB connection
        # to pick a new enough RDB version; otherwise it falls back to RDB 11
        # and the full sync fails with "Can't store key ... in RDB version 11".
        $primary hset myhash field1 value1 field2 value2 field3 value3
        $primary hexpire myhash 3600 FIELDS 3 field1 field2 field3
        assert_encoding listpack myhash

        test "Dual channel full sync succeeds with hash field expiration data" {
            set sync_full [s 0 sync_full]

            $replica replicaof $primary_host $primary_port
            wait_for_sync $replica
            wait_replica_online $primary

            # A full (RDB) sync must have happened.
            assert_equal [expr $sync_full + 1] [s 0 sync_full]
            # The primary never failed to serialize the HFE hash.
            verify_no_log_message 0 "*Can't store key*" 0

            # The hash and its field TTLs made it across.
            assert_equal [lsort [$replica hgetall myhash]] [lsort {field1 value1 field2 value2 field3 value3}]
            assert_range [lindex [$replica httl myhash FIELDS 1 field1] 0] 1 3600
        }
    }
}

start_server {tags {"dual-channel-replication external:skip"}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]

    $primary config set dual-channel-replication-enabled yes
    $primary config set repl-diskless-sync yes
    $primary config set repl-diskless-sync-delay 0
    $primary config set client-output-buffer-limit "replica 1100k 0 0"
    $primary config set repl-backlog-size 1mb
    $primary debug populate 20000 key 100

    start_server {} {
        set replica [srv 0 client]

        $replica config set dual-channel-replication-enabled yes
        $replica config set loglevel debug
        # A small local buffer makes the replica stop reading the main channel early.
        $replica config set client-output-buffer-limit "replica 256k 0 0"
        $replica config set loading-process-events-interval-bytes 1024
        # Hold the RDB load until the test releases it. Events are served every
        # 1 KB of RDB (~30 keys, ~60ms here), so the replica keeps reading the
        # main channel and sending keepalives; the full load would take ~40s.
        $replica config set key-load-delay 2000

        test "Replica aborts streaming local buffer when primary drops main channel" {
            set loglines [count_log_lines 0]
            set cob_disconnections [s -1 client_output_buffer_limit_disconnections]
            $replica replicaof $primary_host $primary_port
            wait_for_log_messages 0 {"*Loading RDB produced by*"} $loglines 1000 10

            # Fill the replica's local buffer first, so it stops reading the main
            # channel and won't see the primary close it.
            for {set i 0} {$i < 100} {incr i} {
                populate 10 fillkey$i 10000 -1
                if {[count_log_message 0 "Replication buffer limit reached"] > 0} break
                after 100
            }
            wait_for_log_messages 0 {"*Replication buffer limit reached*"} $loglines 100 100

            # Then overrun the primary's output buffer limit so it drops the main
            # channel while the RDB is loading. Write in 1 MB chunks until it does,
            # since socket buffers absorb a varying amount before the limit is reached.
            for {set i 0} {$i < 50} {incr i} {
                populate 100 bigkey$i 10000 -1
                if {[s -1 client_output_buffer_limit_disconnections] > $cob_disconnections} break
            }
            wait_for_condition 100 100 {
                [s -1 client_output_buffer_limit_disconnections] > $cob_disconnections
            } else {
                fail "Primary should disconnect the replica main channel due to COB overrun"
            }

            # The drop happened while the replica was still loading.
            assert_equal 1 [s 0 loading] "Replica finished loading before the primary dropped the main channel"
            # Give the replica's keepalive writes time to fail, so the link is
            # already marked broken when streaming starts.
            after 3000
            set sync_full [s -1 sync_full]

            # Release the load; the replica now streams its local buffer on a dead link.
            $replica config set key-load-delay 0

            # The replica notices the broken link while streaming its local buffer.
            wait_for_log_messages 0 {"*Primary connection lost while streaming local replication buffer*"} $loglines 1000 10

            # Relax the limits and let the replica resync.
            $replica config set client-output-buffer-limit "replica 0 0 0"
            $primary config set client-output-buffer-limit "replica 0 0 0"
            wait_for_condition 500 100 {
                [s 0 master_link_status] eq "up"
            } else {
                fail "Replica didn't resync"
            }
            # The replica reconnected and did a new full sync.
            assert_morethan [s -1 sync_full] $sync_full
            wait_for_ofs_sync $primary $replica
            assert_equal [$primary debug digest] [$replica debug digest]
        }
    }
}

foreach compression {no lz4} {
    start_server {tags {"dual-channel-replication external:skip"}} {
        set primary [srv 0 client]
        set primary_host [srv 0 host]
        set primary_port [srv 0 port]

        $primary config set dual-channel-replication-enabled yes
        $primary config set repl-diskless-sync yes
        $primary config set repl-diskless-sync-delay 0
        $primary config set repl-compression $compression
        $primary config set client-output-buffer-limit "replica 0 0 0"
        $primary debug populate 20000 key 10
        # Each SUNIONSTORE of this set takes a while to apply, so streaming the
        # buffered ones takes long enough to break the link in the middle of it.
        # SUNIONSTORE is idempotent, so the result doesn't depend on where the
        # resync resumes. Valgrind runs each union ~100x slower, so a smaller
        # set keeps both the flood and the gaps between link checks short.
        set bigset_members [expr {$::valgrind ? 1000 : 10000}]
        for {set i 0} {$i < $bigset_members} {incr i} {lappend members m$i}
        $primary sadd bigset {*}$members

        start_server {} {
            set replica [srv 0 client]

            $replica config set dual-channel-replication-enabled yes
            $replica config set repl-compression $compression
            $replica config set loglevel debug
            $replica config set client-output-buffer-limit "replica 0 0 0"
            $replica config set loading-process-events-interval-bytes 1024
            # Hold the RDB load until the test releases it. Events are served
            # every 1 KB of RDB, so the replica keeps reading the main channel.
            # Hold it long enough (~200s) for slow builds to buffer the commands.
            $replica config set key-load-delay 10000

            test "Replica aborts streaming when the primary link breaks mid-stream (repl-compression $compression)" {
                set loglines [count_log_lines 0]
                $replica replicaof $primary_host $primary_port
                wait_for_log_messages 0 {"*Loading RDB produced by*"} $loglines 1000 10

                # Buffer slow commands on the replica while it is still loading.
                # Streaming them takes ~3 s natively (~5 s under valgrind), long
                # enough for the kill below to land mid-stream. The long name of
                # a missing key adds easily compressed bytes to each. With lz4 a
                # link check runs once per 1 MB decoded, so under valgrind, where
                # each union is slow, a longer name keeps that to ~16 commands.
                set rd [valkey_deferring_client -1]
                set pad [string repeat x [expr {$::valgrind ? 64000 : 4000}]]
                set n [expr {$::valgrind ? 150 : 3000}]
                for {set i 0} {$i < $n} {incr i} {$rd sunionstore dst bigset $pad}
                for {set i 0} {$i < $n} {incr i} {$rd read}
                $rd close
                assert_equal 1 [s 0 loading]
                set syncs [expr {[s -1 sync_full] + [s -1 sync_partial_ok]}]

                # Release the load, then kill the main channel while the replica
                # streams its buffer. Kill only after the load is over: losing
                # the link during a disk-based load is a different path.
                $replica config set key-load-delay 0
                wait_for_log_messages 0 {"*Done loading RDB*"} $loglines 1000 10
                assert_equal 0 [s 0 loading]
                assert_morethan [$primary client kill type replica] 0

                wait_for_log_messages 0 {"*Primary connection lost while streaming local replication buffer*"} $loglines 1000 10
                verify_no_log_message 0 "*Successfully streamed replication data into memory*" $loglines

                wait_for_condition 500 100 {
                    [s 0 master_link_status] eq "up"
                } else {
                    fail "Replica didn't resync"
                }
                # The replica reconnected (full or partial resync).
                assert_morethan [expr {[s -1 sync_full] + [s -1 sync_partial_ok]}] $syncs
                # Default waiting budget of 5s is not sufficient on slow CI runs
                wait_for_ofs_sync $primary $replica 300 100
                assert_equal [$primary debug digest] [$replica debug digest]
            }
        }
    }
}

# Return the number of times the REPLCONF command has been processed by the server.
proc replconf_calls {client} {
    set stats [$client info commandstats]
    if {[regexp {cmdstat_replconf:calls=(\d+)} $stats -> calls]} {
        return $calls
    }
    return 0
}

start_server {tags {"dual-channel-replication external:skip"}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]

    $primary config set repl-diskless-sync yes
    $primary config set repl-diskless-sync-delay 0
    $primary config set dual-channel-replication-enabled yes
    $primary config set repl-backlog-size [expr {10 ** 6}]
    $primary config set loglevel notice

    test "Dual channel: freed rdb client is removed from replicas_waiting_psync after REPLCONF rdb-channel 0" {
        # freeReplicaReferencedReplBuffer() must remove the rdb client from
        # replicas_waiting_psync unconditionally. Gating it on repl_rdb_channel
        # leaves a dangling pointer when a client clears that flag (REPLCONF
        # rdb-channel 0) while still tracked. Follow-up actions may dereference the
        # dangling pointer.

        # Drive the real dual-channel rdb-channel handshake:
        set rdb_chan [valkey $primary_host $primary_port 0 $::tls {} 1]
        test_defer { catch {$rdb_chan close} }
        assert_equal "+OK" [$rdb_chan REPLCONF capa eof rdb-only 1 rdb-channel 1 listening-port 0]

        # SYNC returns the $ENDOFF line once the fork has admitted this client.
        # The 4th field is the rdb client id we need.
        set endoff_line [$rdb_chan SYNC]
        assert_match {$ENDOFF:*} $endoff_line
        set rdb_client_id [lindex [split $endoff_line " "] 3]
        assert {$rdb_client_id ne ""}

        # The fork admits this client to the wait set. Wait for it to appear.
        wait_for_condition 50 100 {
            [string match {*replicas_waiting_psync:1*} [$primary info replication]]
        } else {
            fail "rdb-channel client was not added to replicas_waiting_psync"
        }

        # Clear repl_rdb_channel on this client while it is still tracked in replicas_waiting_psync.
        # To observe that this change took effect we check for changes on `cmdstat_replconf`.
        set replconf_before [replconf_calls $primary]
        # Deferred. The reply would sit behind the RDB payload on this socket, so it cannot be read here.
        $rdb_chan deferred 1
        $rdb_chan REPLCONF rdb-channel 0
        wait_for_condition 50 100 {
            [replconf_calls $primary] > $replconf_before
        } else {
            fail "primary did not process REPLCONF rdb-channel 0 on the waiting rdb client"
        }
        # Skip the default grace period
        $primary debug delay-rdb-client-free-seconds 0
        $rdb_chan close

        # Wait until the RDB client is unregistered. The "Freeing RDB client" log
        # line is written before a free that can still be deferred by pending I/O.
        wait_for_condition 100 200 {
            [$primary client list id $rdb_client_id] eq ""
        } else {
            fail "primary did not free the disconnected rdb client within the grace period"
        }

        # Trigger the use-after-free. set-rdb-client-id only does a rax lookup, so
        # it cannot crash by itself. The dereference happens in PSYNC and on the next
        # propagated write. PSYNC needs the real replid and an offset inside the backlog range,
        # so write a few keys first.
        set replid [status $primary master_replid]
        for {set i 0} {$i < 100} {incr i} { $primary set key-$i $i }
        set offset [status $primary repl_backlog_first_byte_offset]

        set main_chan [valkey $primary_host $primary_port 0 $::tls {} 1]
        test_defer { catch {$main_chan close} }
        assert_equal "+OK" [$main_chan REPLCONF capa eof capa psync2]

        # With the fix, the freed id was removed from the rax on free, so
        # set-rdb-client-id returns an error here and we never reach PSYNC. Without
        # the fix, it is accepted and the PSYNC below dereferences freed memory.
        set idreply [$main_chan REPLCONF set-rdb-client-id $rdb_client_id]
        if {[string match "+OK*" $idreply]} {
            # Deferred: the PSYNC reply is not needed. The dereference happens
            # while the primary processes this command, and a read could hang or
            # fail if the primary has already aborted.
            $main_chan deferred 1
            catch {$main_chan PSYNC $replid $offset}
        }

        # Validate server is still responsive with correct info stats
        assert_match "-ERR Unrecognized RDB client id*" $idreply
        assert_match {*replicas_waiting_psync:0*} [$primary info replication]

        $main_chan close
    }
}

# The fake primary only speaks plain TCP.
if {!$::tls} {
    start_server {tags {"dual-channel-replication external:skip"}} {
        test "Dual channel replica aborts the sync when the main link write fails after \$ENDOFF" {
            set port [find_available_port $::baseport $::portcount]
            set pid [exec [info nameofexecutable] tests/helpers/fake_dual_channel_primary_reset.tcl $port &]
            test_defer [list catch [list exec kill -9 $pid]]
            set replica [srv 0 client]
            set replica_pid [srv 0 pid]

            wait_for_condition 50 50 {
                [ping_server 127.0.0.1 $port]
            } else {
                fail "Failed to start fake primary"
            }

            set loglines [count_log_lines 0]
            $replica config set dual-channel-replication-enabled yes
            $replica replicaof 127.0.0.1 $port

            # The write of REPLCONF set-rdb-client-id on the reset main link
            # fails, which aborts the whole dual channel sync.
            wait_for_log_messages 0 {"*Aborting dual channel sync. Main channel psync result*"} $loglines 100 100
            # The replica must stay up and keep trying to sync.
            wait_for_log_messages 0 [list "*Reconnecting to PRIMARY 127.0.0.1:$port after failure*"] $loglines 100 100
            assert_equal PONG [$replica ping]
            assert_equal $replica_pid [s 0 process_id]
            assert_equal 0 [count_log_message 0 "crashed by signal"]
            assert_equal 0 [count_log_message 0 "ASSERTION FAILED"]
        }
    }
}

# Starts a dual-channel full sync from the primary (at primary_level) to the
# replica (at level 0), buffers >= 1 MB of writes while the RDB loads (with a
# leading DEBUG SLEEP so the replica yields to clients before applying the rest),
# and retries 'cmd' on LOADING until it runs while the buffer is being applied
# (and matches 'expect_reply' when non-empty).
proc dual_channel_interrupt_while_streaming {primary primary_level primary_host primary_port replica cmd {expect_reply ""}} {
    $replica replicaof $primary_host $primary_port
    wait_for_condition 100 50 {
        [s $primary_level rdb_bgsave_in_progress] == 1 &&
        [string match "*slave*,state=bg_transfer*,type=main-channel*" [$primary info replication]]
    } else {
        fail "Sync didn't start"
    }
    # The replica sleeps when it starts applying the buffer. The interval
    # between the times it serves clients has then passed, so it serves
    # the request below before it applies the rest, however fast it is.
    $primary debug replicate debug sleep 1
    # About 4.5 MB of writes for the replica to buffer while it loads the RDB.
    set load_handle [exec {*}[valkeybenchmark $primary_host $primary_port {-t set -n 100000 -r 100000 --sequential -P 32 -q}] >/dev/null &]
    test_defer [list stop_write_load $load_handle]
    wait_for_condition 400 50 {
        [s 0 loading] == 1 &&
        [s 0 replicas_repl_buffer_size] >= 1000000
    } else {
        fail "Replica didn't load the RDB and buffer writes"
    }
    stop_write_load $load_handle
    $replica config set key-load-delay 2000

    # Keep sending 'cmd' while the RDB loads (which refuses commands with LOADING).
    # The first clients served after that are served while the buffer is applied.
    set rd [valkey_deferring_client]
    test_defer [list catch [list $rd close]]
    set deadline [expr {[clock milliseconds] + 30000}]
    while 1 {
        $rd {*}$cmd
        if {[catch {$rd read} reply]} {
            assert_match "*LOADING*" $reply
        } elseif {$expect_reply eq "" || $reply eq $expect_reply} {
            break
        } else {
            after 10
        }
        if {[clock milliseconds] > $deadline} {
            fail "Timed out waiting for '$cmd' to run while streaming buffer"
        }
    }
    $rd close
}

# Clients are served while dual channel sync applies the replication data it
# buffered, so a REPLICAOF or link drop can abort the sync then. Writes made
# while the primary produces the RDB fill that buffer.
if {!$::valgrind} {
start_server {tags {"dual-channel-replication external:skip"}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]

    $primary config set repl-diskless-sync yes
    $primary config set repl-diskless-sync-delay 0
    $primary config set dual-channel-replication-enabled yes
    # Producing the RDB takes about 5 seconds.
    populate 1000 base 100
    $primary config set rdb-key-save-delay 5000

    start_server {overrides {appendonly yes}} {
        set replica [srv 0 client]
        $replica config set dual-channel-replication-enabled yes
        $replica config set repl-diskless-load disabled
        # Load the RDB slowly, and serve clients often while applying the buffer.
        $replica config set key-load-delay 20000
        $replica config set loading-process-events-interval-bytes 1024

        test "Replica promoted while dual channel sync applies its buffer, with AOF" {
            dual_channel_interrupt_while_streaming $primary -1 $primary_host $primary_port $replica {replicaof no one}
            wait_for_log_messages 0 {"*Failed to stream local replication buffer into memory*"} 0 100 100
            assert_equal master [s role]
            assert_equal [s -1 master_replid] [s 0 master_replid2]
            assert_equal [expr {[s 0 master_repl_offset] + 1}] [s 0 second_repl_offset]
            verify_no_log_message 0 "*Finished with success*" 0
            verify_log_message 0 "*Reused RDB file from primary sync as AOF base file*" 0

            # The AOF has the data applied before the promotion.
            $replica config set key-load-delay 0
            set digest [$replica debug digest]
            $replica debug loadaof
            assert_equal $digest [$replica debug digest]
        }
    }
}

# Losing the primary link while the buffer is applied also aborts the sync, and the
# replica then partially resyncs from the data it applied.
start_server {tags {"dual-channel-replication external:skip"}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]

    $primary config set repl-diskless-sync yes
    $primary config set repl-diskless-sync-delay 0
    $primary config set dual-channel-replication-enabled yes
    # Keep the buffered writes for the partial resync.
    $primary config set repl-backlog-size 20mb
    # Producing the RDB takes about 5 seconds.
    populate 1000 base 100
    $primary config set rdb-key-save-delay 5000

    start_server {overrides {appendonly yes}} {
        set replica [srv 0 client]
        $replica config set dual-channel-replication-enabled yes
        $replica config set repl-diskless-load disabled
        # Load the RDB slowly, and serve clients often while applying the buffer.
        $replica config set key-load-delay 20000
        $replica config set loading-process-events-interval-bytes 1024

        test "Replica losing its primary while dual channel sync applies its buffer resyncs partially" {
            set partial_ok [s -1 sync_partial_ok]
            set full [s -1 sync_full]
            dual_channel_interrupt_while_streaming $primary -1 $primary_host $primary_port $replica {client kill type master} 1
            wait_for_log_messages 0 {"*Failed to stream local replication buffer into memory*"} 0 100 100
            wait_for_condition 100 100 {
                [status $replica master_link_status] eq "up"
            } else {
                fail "Replica didn't reconnect to its primary"
            }
            verify_no_log_message 0 "*Finished with success*" 0
            wait_for_ofs_sync $primary $replica
            # The initial dual-channel sync accounts for 1 full sync + 1 main-channel
            # PSYNC; reconnecting after the kill must be a partial resync (+1).
            assert_equal [expr {$partial_ok + 2}] [s -1 sync_partial_ok]
            assert_equal [expr {$full + 1}] [s -1 sync_full]
            assert_equal [$primary debug digest] [$replica debug digest]

            # The AOF has the data applied before and after the link was lost.
            $replica config set key-load-delay 0
            set digest [$replica debug digest]
            $replica debug loadaof
            assert_equal $digest [$replica debug digest]
        }
    }
}

start_server {tags {"dual-channel-replication external:skip"}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]

    $primary config set repl-diskless-sync yes
    $primary config set repl-diskless-sync-delay 0
    $primary config set dual-channel-replication-enabled yes
    populate 1000 base 100

    start_server {overrides {repl-backlog-size 20mb}} {
        set replica1 [srv 0 client]
        set replica1_host [srv 0 host]
        set replica1_port [srv 0 port]
        $replica1 replicaof $primary_host $primary_port
        wait_for_sync $replica1
        # Producing the RDB for the next replica takes about 5 seconds.
        $primary config set rdb-key-save-delay 5000

        start_server {} {
            set replica2 [srv 0 client]
            $replica2 config set dual-channel-replication-enabled yes
            $replica2 config set repl-diskless-load disabled
            # Load the RDB slowly, and serve clients often while applying the buffer.
            $replica2 config set key-load-delay 20000
            $replica2 config set loading-process-events-interval-bytes 1024

            test "Replica switching primary while dual channel sync applies its buffer keeps its offset" {
                dual_channel_interrupt_while_streaming $primary -2 $primary_host $primary_port $replica2 [list replicaof $replica1_host $replica1_port]
                wait_for_log_messages 0 {"*Failed to stream local replication buffer into memory*"} 0 100 100

                # It continues from the offset of the data it applied.
                wait_for_condition 100 100 {
                    [status $replica2 master_link_status] eq "up"
                } else {
                    fail "Replica didn't connect to its new primary"
                }
                verify_no_log_message 0 "*Finished with success*" 0
                assert_equal 1 [s -1 sync_partial_ok]
                assert_equal 0 [s -1 sync_full]
                wait_for_ofs_sync $replica1 $replica2
                assert_equal [$replica1 debug digest] [$replica2 debug digest]
            }
        }
    }
}
}

# Dual channel sync creates the backlog before it applies the replication data it
# buffered, so the backlog has that data, and a sub-replica that stopped right
# before it can partially resync from the replica.
start_server {tags {"dual-channel-replication external:skip"}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]

    $primary config set repl-diskless-sync yes
    $primary config set repl-diskless-sync-delay 0
    $primary config set dual-channel-replication-enabled yes
    $primary config set rdbcompression no
    # Without pings, only the writes below move the offset.
    $primary config set repl-ping-replica-period 3600
    populate 1000 base 1000

    start_server {} {
        set replica [srv 0 client]
        set replica_host [srv 0 host]
        set replica_port [srv 0 port]
        $replica config set dual-channel-replication-enabled yes
        $replica config set loading-process-events-interval-bytes 1024

        start_server {} {
            set sub_replica [srv 0 client]

            test "Sub-replica partially resyncs from the data dual channel sync buffered" {
                $sub_replica replicaof $primary_host $primary_port
                wait_for_sync $sub_replica
                wait_for_ofs_sync $primary $sub_replica
                # Detach it without promoting it, which would change its replication ID.
                $sub_replica replicaof 127.0.0.1 1

                # Keep RDB loading unfinished (30s for 1000 keys) until the
                # writes below are buffered on the replica.
                $replica config set key-load-delay 30000
                test_defer [list catch [list $replica config set key-load-delay 0]]
                $replica replicaof $primary_host $primary_port
                wait_for_condition 200 50 {
                    [status $replica loading] == 1 &&
                    [string match "*slave*,state=bg_transfer*,type=main-channel*" [$primary info replication]]
                } else {
                    fail "Sync didn't start"
                }
                # The replica buffers these writes while it loads the RDB. Send
                # enough data to allocate at least two 16 KB buffer blocks.
                set buf_before [status $replica replicas_repl_buffer_size]
                set val [string repeat x 500]
                for {set i 0} {$i < 100} {incr i} {
                    $primary set during$i $val-$i
                }
                wait_for_condition 200 50 {
                    [status $replica loading] == 1 &&
                    [status $replica replicas_repl_buffer_size] >= $buf_before + 32768
                } else {
                    fail "Replica didn't buffer the writes while loading the RDB"
                }
                $replica config set key-load-delay 0
                wait_for_condition 100 100 {
                    [s -2 rdb_bgsave_in_progress] == 0 && [status $replica master_link_status] eq "up"
                } else {
                    fail "Replica didn't sync"
                }
                wait_for_ofs_sync $primary $replica
                assert {[status $replica replicas_repl_buffer_peak] >= $buf_before + 32768}

                # The sub-replica continues from the offset of the RDB.
                $sub_replica replicaof $replica_host $replica_port
                wait_for_condition 100 100 {
                    [status $sub_replica master_link_status] eq "up"
                } else {
                    fail "Sub-replica didn't connect to the replica"
                }
                assert_equal 1 [s -1 sync_partial_ok]
                assert_equal 0 [s -1 sync_full]
                wait_for_ofs_sync $replica $sub_replica
                assert_equal [$primary debug digest] [$sub_replica debug digest]
            }
        }
    }
}

# A replica serving a dual-channel sync proxies its primary's stream without
# re-emitting SELECT, so $ENDOFF must carry the DB the stream is in.
foreach load_mode {disabled swapdb} {
    start_multiple_servers 3 [list tags {"dual-channel-replication external:skip"} overrides [list dual-channel-replication-enabled yes repl-diskless-load $load_mode]] {
        set primary [srv -2 client]
        set primary_host [srv -2 host]
        set primary_port [srv -2 port]
        set replica1 [srv -1 client]
        set replica1_host [srv -1 host]
        set replica1_port [srv -1 port]
        set replica2 [srv 0 client]

        test "Chained dual-channel replica applies the stream in the right DB (diskless-load $load_mode)" {
            $replica1 replicaof $primary_host $primary_port
            wait_for_condition 50 100 {
                [status $replica1 master_link_status] eq "up"
            } else {
                fail "replica1 didn't sync"
            }

            # Select DB 3 in the replication stream before replica2 syncs.
            $primary select 3
            $primary set k0 v0
            wait_for_ofs_sync $primary $replica1

            $replica2 replicaof $replica1_host $replica1_port
            wait_for_condition 50 100 {
                [status $replica2 master_link_status] eq "up"
            } else {
                fail "replica2 didn't sync"
            }

            # No new SELECT reaches replica2 for this write.
            $primary set k1 v1
            wait_for_ofs_sync $primary $replica2

            $replica2 select 0
            assert_equal 0 [$replica2 dbsize]
            $replica2 select 3
            assert_equal v0 [$replica2 get k0]
            assert_equal v1 [$replica2 get k1]
        }
    }
}
