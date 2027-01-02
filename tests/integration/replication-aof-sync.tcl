source tests/support/aofmanifest.tcl

proc log_file_matches {log pattern} {
    set fp [open $log r]
    set content [read $fp]
    close $fp
    string match $pattern $content
}

# Test that reuses the RDB file from full sync as the AOF base file
# when aof-use-rdb-preamble is enabled and disk-based replication is used.

proc get_aof_manifest_path {r} {
    set dir [lindex [$r config get dir] 1]
    set appenddirname [lindex [$r config get appenddirname] 1]
    set appendfilename [lindex [$r config get appendfilename] 1]
    return [file join $dir $appenddirname $appendfilename$::manifest_suffix]
}

proc assert_aof_base_compression {r mode} {
    set manifest_path [get_aof_manifest_path $r]
    set base_name [get_cur_base_aof_name $manifest_path]
    assert {$base_name ne ""}
    set base_path [file join [file dirname $manifest_path] $base_name]

    if {$mode eq "no"} {
        assert_equal "VALKEY" [read_binary_file_prefix $base_path 6]
    } else {
        binary scan [read_binary_file_prefix $base_path 7] cu* envelope
        set codec [dict get {lz4 1 zstd 2} $mode]
        # V C S / envelope version / codec / reserved / RDB stream kind.
        assert_equal [list 86 67 83 1 $codec 0 1] $envelope
    }
}

tags {"repl external:skip"} {

    # Test 1: Disk-based full sync with aof-use-rdb-preamble yes should
    # reuse the RDB file as AOF base file
    test "Reuse RDB from disk-based full sync as AOF base file" {
        start_server {overrides {appendonly yes aof-use-rdb-preamble yes repl-diskless-sync no save ""}} {
            set primary [srv 0 client]
            set primary_host [srv 0 host]
            set primary_port [srv 0 port]

            for {set i 0} {$i < 100} {incr i} {
                $primary set "key:$i" "value:$i"
            }
            waitForBgrewriteaof $primary

            start_server {overrides {appendonly yes aof-use-rdb-preamble yes repl-diskless-sync no save ""}} {
                set replica [srv 0 client]
                set replica_log [srv 0 stdout]

                # Start replication
                $replica replicaof $primary_host $primary_port
                wait_for_sync $replica

                # Check AOF state is ON (not WAIT_REWRITE)
                wait_for_condition 50 100 {
                    [string match "*aof_rewrite_in_progress:0*" [$replica info persistence]]
                } else {
                    fail "AOF rewrite still in progress"
                }

                # Verify the log message about reusing RDB
                wait_for_condition 50 100 {
                    [log_file_matches $replica_log "*Reused RDB file from primary sync as AOF base file*"]
                } else {
                    fail "Expected log message about reusing RDB file not found"
                }

                # Verify AOF base file exists and is RDB format
                set manifest_path [get_aof_manifest_path $replica]
                set base_name [get_cur_base_aof_name $manifest_path]
                assert {$base_name ne ""}
                assert {[string match "*.rdb" $base_name]}

                # Verify data integrity
                assert_equal 100 [$replica dbsize]
                for {set i 0} {$i < 100} {incr i} {
                    assert_equal "value:$i" [$replica get "key:$i"]
                }
            }
        }
    }

    # Test 2: After sync, new writes should go to AOF incr file
    test "New writes after RDB-reuse sync go to AOF incr file" {
        start_server {overrides {appendonly yes aof-use-rdb-preamble yes repl-diskless-sync no save ""}} {
            set primary [srv 0 client]
            set primary_host [srv 0 host]
            set primary_port [srv 0 port]

            for {set i 0} {$i < 50} {incr i} {
                $primary set "key:$i" "value:$i"
            }
            waitForBgrewriteaof $primary

            start_server {overrides {appendonly yes aof-use-rdb-preamble yes repl-diskless-sync no save ""}} {
                set replica [srv 0 client]
                set replica_log [srv 0 stdout]

                $replica replicaof $primary_host $primary_port
                wait_for_sync $replica

                wait_for_condition 50 100 {
                    [log_file_matches $replica_log "*Reused RDB file from primary sync as AOF base file*"]
                } else {
                    fail "Expected log message not found"
                }

                # Write new data to primary after sync
                for {set i 50} {$i < 100} {incr i} {
                    $primary set "key:$i" "value:$i"
                }

                # Wait for replication to propagate
                wait_for_ofs_sync $primary $replica

                # Verify incr AOF file exists
                set manifest_path [get_aof_manifest_path $replica]
                set incr_name [get_last_incr_aof_name $manifest_path]
                assert {$incr_name ne ""}

                # Verify all data is present
                assert_equal 100 [$replica dbsize]
                for {set i 0} {$i < 100} {incr i} {
                    assert_equal "value:$i" [$replica get "key:$i"]
                }
            }
        }
    }

    # Test 3: Replica restart should load AOF correctly after RDB-reuse sync
    test "Replica restart loads AOF correctly after RDB-reuse sync" {
        start_server {overrides {appendonly yes aof-use-rdb-preamble yes repl-diskless-sync no save ""}} {
            set primary [srv 0 client]
            set primary_host [srv 0 host]
            set primary_port [srv 0 port]

            for {set i 0} {$i < 50} {incr i} {
                $primary set "key:$i" "value:$i"
            }
            waitForBgrewriteaof $primary

            start_server {overrides {appendonly yes aof-use-rdb-preamble yes repl-diskless-sync no save ""}} {
                set replica [srv 0 client]
                set replica_log [srv 0 stdout]

                $replica replicaof $primary_host $primary_port
                wait_for_sync $replica

                wait_for_condition 50 100 {
                    [log_file_matches $replica_log "*Reused RDB file from primary sync as AOF base file*"]
                } else {
                    fail "Expected log message not found"
                }

                # Write more data
                for {set i 50} {$i < 80} {incr i} {
                    $primary set "key:$i" "value:$i"
                }
                wait_for_ofs_sync $primary $replica

                # Stop replica and disconnect from primary
                $replica replicaof no one

                # Restart replica (this tests AOF loading)
                restart_server 0 true false
                set replica [srv 0 client]
                wait_done_loading $replica

                # Verify data integrity after restart
                assert_equal 80 [$replica dbsize]
                for {set i 0} {$i < 80} {incr i} {
                    assert_equal "value:$i" [$replica get "key:$i"]
                }
            }
        }
    }

    # The primary selects the disk-based sync codec, while the replica selects
    # the on-disk format that is reused as its AOF base.
    foreach case {
        {no lz4}
        {lz4 lz4}
        {lz4 no}
        {lz4 zstd}
        {zstd zstd}
    } {
        lassign $case primary_mode replica_mode
        test "Disk-based [string toupper $primary_mode] sync is reused using replica rdbcompression $replica_mode" {
            start_server {overrides {repl-diskless-sync no save ""}} {
                set primary [srv 0 client]
                set primary_host [srv 0 host]
                set primary_port [srv 0 port]

                if {($primary_mode eq "zstd" || $replica_mode eq "zstd") &&
                    ![config_value_supported $primary rdbcompression zstd]} {
                    skip "zstd is not supported by this build"
                }
                $primary config set rdbcompression $primary_mode
                $primary config set repl-compression $primary_mode
                set expected_sync_compression [expr {$primary_mode eq "no" ? "none" : $primary_mode}]

                set key_prefix "rcomp-$primary_mode-$replica_mode"
                for {set i 0} {$i < 40} {incr i} {
                    $primary set "$key_prefix-key:$i" "value:$i"
                }
                set primary_loglines [count_log_lines 0]

                start_server {overrides {appendonly yes aof-use-rdb-preamble yes repl-diskless-sync no save ""}} {
                    set replica [srv 0 client]
                    set replica_log [srv 0 stdout]
                    $replica config set rdbcompression $replica_mode
                    $replica config set repl-compression $primary_mode

                    $replica replicaof $primary_host $primary_port
                    wait_for_sync $replica
                    wait_for_log_messages -1 \
                        [list "*Starting BGSAVE for SYNC with target: disk*compression: $expected_sync_compression*"] \
                        $primary_loglines 50 100

                    # The locally encoded sync RDB is reused without another rewrite.
                    wait_for_condition 50 100 {
                        [log_file_matches $replica_log "*Reused RDB file from primary sync as AOF base file*"]
                    } else {
                        fail "Expected sync RDB to be reused as the AOF base"
                    }
                    assert_equal 0 [count_message_lines $replica_log "Background append only file rewriting started"]
                    assert_aof_base_compression $replica $replica_mode

                    # Data is correct after loading the locally encoded sync RDB.
                    assert_equal 40 [$replica dbsize]
                    for {set i 0} {$i < 40} {incr i} {
                        assert_equal "value:$i" [$replica get "$key_prefix-key:$i"]
                    }

                    # Add an incremental command, then verify both AOF files reload.
                    $primary set "$key_prefix-after-sync" incremental
                    wait_for_ofs_sync $primary $replica
                    $replica replicaof no one
                    restart_server 0 true false
                    set replica [srv 0 client]
                    wait_done_loading $replica

                    assert_equal 41 [$replica dbsize]
                    for {set i 0} {$i < 40} {incr i} {
                        assert_equal "value:$i" [$replica get "$key_prefix-key:$i"]
                    }
                    assert_equal incremental [$replica get "$key_prefix-after-sync"]
                }
            }
        }
    }

    # Test 4: aof-use-rdb-preamble no should fall back to bgrewriteaof
    test "Disk-based sync with aof-use-rdb-preamble no uses bgrewriteaof" {
        start_server {overrides {appendonly yes aof-use-rdb-preamble no repl-diskless-sync no save ""}} {
            set primary [srv 0 client]
            set primary_host [srv 0 host]
            set primary_port [srv 0 port]

            for {set i 0} {$i < 50} {incr i} {
                $primary set "key:$i" "value:$i"
            }

            start_server {overrides {appendonly yes aof-use-rdb-preamble no repl-diskless-sync no save ""}} {
                set replica [srv 0 client]
                set replica_log [srv 0 stdout]

                $replica replicaof $primary_host $primary_port
                wait_for_sync $replica

                # Should NOT see the RDB reuse log message
                after 1000
                assert {![log_file_matches $replica_log "*Reused RDB file from primary sync as AOF base file*"]}

                # Structural assertion: AOF base exists (produced by bgrewriteaof)
                # and uses .aof suffix (not .rdb) since rdb-preamble is off.
                waitForBgrewriteaof $replica
                set manifest_path [get_aof_manifest_path $replica]
                set base_name [get_cur_base_aof_name $manifest_path]
                assert {$base_name ne ""}
                assert {[string match "*.aof" $base_name]}

                assert_equal 50 [$replica dbsize]
                for {set i 0} {$i < 50} {incr i} {
                    assert_equal "value:$i" [$replica get "key:$i"]
                }
            }
        }
    }

    # Test 5: Diskless sync with aof-use-rdb-preamble yes should fall back
    # to bgrewriteaof (no RDB file on disk to reuse)
    test "Diskless sync with aof-use-rdb-preamble yes uses bgrewriteaof fallback" {
        start_server {overrides {appendonly yes aof-use-rdb-preamble yes repl-diskless-sync yes repl-diskless-sync-delay 0 save ""}} {
            set primary [srv 0 client]
            set primary_host [srv 0 host]
            set primary_port [srv 0 port]

            for {set i 0} {$i < 50} {incr i} {
                $primary set "key:$i" "value:$i"
            }

            start_server {overrides {appendonly yes aof-use-rdb-preamble yes repl-diskless-load flush-before-load save ""}} {
                set replica [srv 0 client]
                set replica_log [srv 0 stdout]

                $replica replicaof $primary_host $primary_port
                wait_for_sync $replica

                after 1000
                assert {![log_file_matches $replica_log "*Reused RDB file from primary sync as AOF base file*"]}

                # Structural assertion: bgrewriteaof should produce an AOF base
                # file with .rdb suffix (since rdb-preamble is yes).
                waitForBgrewriteaof $replica
                set manifest_path [get_aof_manifest_path $replica]
                set base_name [get_cur_base_aof_name $manifest_path]
                assert {$base_name ne ""}
                assert {[string match "*.rdb" $base_name]}

                assert_equal 50 [$replica dbsize]
                for {set i 0} {$i < 50} {incr i} {
                    assert_equal "value:$i" [$replica get "key:$i"]
                }
            }
        }
    }

    # Test 6: Diskless sync with a stale local RDB must NOT reuse it.
    # This verifies that disk_based_sync=0 prevents the optimization even
    # when a leftover dump.rdb exists on the replica.
    test "Diskless sync with stale local RDB does not reuse it as AOF base" {
        start_server {overrides {appendonly yes aof-use-rdb-preamble yes repl-diskless-sync yes repl-diskless-sync-delay 0 save ""}} {
            set primary [srv 0 client]
            set primary_host [srv 0 host]
            set primary_port [srv 0 port]

            for {set i 0} {$i < 50} {incr i} {
                $primary set "key:$i" "value:$i"
            }

            start_server {overrides {appendonly yes aof-use-rdb-preamble yes repl-diskless-load flush-before-load save ""}} {
                set replica [srv 0 client]
                set replica_log [srv 0 stdout]

                # Create stale data and persist it as a local RDB so that
                # dump.rdb exists when the diskless sync completes.
                $replica set stale_key stale_value
                $replica bgsave
                waitForBgsave $replica

                # Now do a diskless full sync
                $replica replicaof $primary_host $primary_port
                wait_for_sync $replica

                # The stale RDB must NOT have been reused
                after 1000
                assert {![log_file_matches $replica_log "*Reused RDB file from primary sync as AOF base file*"]}

                # Structural assertion: bgrewriteaof produced the base file
                waitForBgrewriteaof $replica
                set manifest_path [get_aof_manifest_path $replica]
                set base_name [get_cur_base_aof_name $manifest_path]
                assert {$base_name ne ""}

                # Data must come from the primary, not the stale RDB
                assert_equal 50 [$replica dbsize]
                for {set i 0} {$i < 50} {incr i} {
                    assert_equal "value:$i" [$replica get "key:$i"]
                }
                assert_equal "" [$replica get stale_key]

                # Restart replica and verify data again. This catches the regression
                # where a stale dump.rdb was incorrectly reused as AOF base: at
                # runtime memory is correct (from socket), but after restart the
                # wrong AOF base would load stale data.
                $replica replicaof no one
                restart_server 0 true false
                set replica [srv 0 client]
                wait_done_loading $replica

                assert_equal 50 [$replica dbsize]
                for {set i 0} {$i < 50} {incr i} {
                    assert_equal "value:$i" [$replica get "key:$i"]
                }
                assert_equal "" [$replica get stale_key]
            }
        }
    }

    # Test 7: A dual channel sync applies the writes it buffered while loading the
    # RDB, which doesn't have them, so the AOF must get them too. A disk-based sync
    # with aof-use-rdb-preamble reuses the RDB file as the AOF base and writes them
    # to the INCR file. The other combinations rewrite the AOF instead.
    foreach diskless_load {disabled swapdb on-empty-db} {
        foreach preamble {yes no} {
            test "Dual channel sync keeps the buffered writes in the AOF (repl-diskless-load $diskless_load, aof-use-rdb-preamble $preamble)" {
                start_server {overrides {repl-diskless-sync yes repl-diskless-sync-delay 0 dual-channel-replication-enabled yes rdbcompression no repl-ping-replica-period 3600 save ""}} {
                    set primary [srv 0 client]
                    set primary_host [srv 0 host]
                    set primary_port [srv 0 port]
                    populate 1000 base 1000

                    start_server [list overrides [list appendonly yes aof-use-rdb-preamble $preamble repl-diskless-load $diskless_load dual-channel-replication-enabled yes loading-process-events-interval-bytes 1024 save ""]] {
                        set replica [srv 0 client]
                        set replica_log [srv 0 stdout]
                        # A diskless load must not take an RDB file left from before as
                        # the AOF base.
                        $replica set stale_key stale_value
                        $replica save
                        $replica flushall

                        # Keep RDB loading unfinished (30s for 1000 keys) until
                        # the writes below are buffered on the replica.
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
                        set val [string repeat x 1000]
                        for {set i 0} {$i < 50} {incr i} {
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
                            [s -1 rdb_bgsave_in_progress] == 0 && [status $replica master_link_status] eq "up"
                        } else {
                            fail "Replica didn't sync"
                        }
                        wait_for_ofs_sync $primary $replica
                        assert {[status $replica replicas_repl_buffer_peak] >= $buf_before + 32768}
                        assert_equal 1 [count_message_lines $replica_log "PRIMARY <-> REPLICA sync: Finished with success"]
                        set reused [log_file_matches $replica_log "*Reused RDB file from primary sync as AOF base file*"]
                        if {$diskless_load eq "disabled" && $preamble} {
                            assert {$reused}
                            assert_equal 0 [count_message_lines $replica_log "Background append only file rewriting started"]
                        } else {
                            assert {!$reused}
                            waitForBgrewriteaof $replica
                        }
                        assert_equal 1050 [$replica dbsize]
                        assert_equal [$primary debug digest] [$replica debug digest]
                        $replica debug loadaof
                        assert_equal 1050 [$replica dbsize]
                        assert_equal [$primary debug digest] [$replica debug digest]
                    }
                }
            }
        }
    }

    test "RDB-reuse sync drops externally removed history files with aof-disable-auto-gc" {
        start_server {overrides {appendonly yes aof-use-rdb-preamble yes repl-diskless-sync no save ""}} {
            set primary [srv 0 client]
            set primary_host [srv 0 host]
            set primary_port [srv 0 port]
            $primary set foo bar

            start_server {overrides {appendonly yes aof-use-rdb-preamble yes repl-diskless-sync no save "" aof-disable-auto-gc yes}} {
                set replica [srv 0 client]
                set replica_log [srv 0 stdout]
                set manifest_path [get_aof_manifest_path $replica]
                set aof_dir [file dirname $manifest_path]

                $replica replicaof $primary_host $primary_port
                wait_for_sync $replica
                wait_for_condition 50 100 {
                    [log_file_matches $replica_log "*Reused RDB file from primary sync as AOF base file*"]
                } else {
                    fail "The first sync did not reuse the RDB file"
                }

                # The first sync keeps the startup files as history. Remove them externally.
                set removed {}
                foreach line [split [exec cat $manifest_path] "\n"] {
                    if {[string match "* type h*" $line]} {
                        lappend removed [lindex $line 1]
                    }
                }
                assert {[llength $removed] > 0}
                foreach name $removed {
                    file delete [file join $aof_dir $name]
                }
                set old_base [get_cur_base_aof_name $manifest_path]
                set old_incr [get_last_incr_aof_name $manifest_path]

                # Force a second full sync, which rotates the files into history again.
                $primary debug change-repl-id
                $replica client kill type master
                wait_for_condition 50 100 {
                    [count_log_message 0 "Reused RDB file from primary sync as AOF base file"] == 2
                } else {
                    fail "The second sync did not reuse the RDB file"
                }
                wait_for_sync $replica

                set manifest [exec cat $manifest_path]
                foreach name $removed {
                    assert_no_match "*$name *" $manifest
                }
                assert_match "*$old_base * type h*" $manifest
                assert_match "*$old_incr * type h*" $manifest
                assert_equal bar [$replica get foo]
            }
        }
    }

    # Test 8: Trailing bytes after the RDB EOF in a disk-based full sync must
    # prevent reusing the synced RDB as the AOF base; otherwise restart replays
    # those bytes as AOF commands through cmd->proc(), bypassing processCommand()
    # checks such as enable-debug-command.
    test "Disk-based sync with trailing bytes after RDB EOF falls back to bgrewriteaof" {
        start_server {overrides {save ""}} {
            set source [srv 0 client]
            $source set legit value
            $source save
            set rdb [read_binary_file [server_rdb_path $source]]
            set trailing "*3\r\n\$3\r\nSET\r\n\$8\r\ninjected\r\n\$3\r\nyes\r\n*2\r\n\$5\r\nDEBUG\r\n\$14\r\nCHANGE-REPL-ID\r\n"
            set payload "$rdb$trailing"
            set payload_file [tmpfile rdb-trailing-payload]
            write_binary_file $payload_file $payload
            set stream_file [tmpfile rdb-trailing-stream]
            write_binary_file $stream_file "*1\r\n\$4\r\nPING\r\n"

            start_server {overrides {appendonly yes aof-use-rdb-preamble yes aof-integrity-check no repl-diskless-load disabled enable-debug-command no save ""}} {
                set replica [srv 0 client]
                set replica_log [srv 0 stdout]
                set port [find_available_port $::baseport $::portcount]
                set pid [exec [info nameofexecutable] tests/helpers/fake_primary.tcl \
                             $port $payload_file [string length $payload] $stream_file &]
                test_defer [list catch [list exec kill $pid]]
                wait_for_condition 50 50 {
                    [ping_server 127.0.0.1 $port]
                } else {
                    fail "Failed to start fake primary"
                }

                set loglines [count_log_lines 0]
                $replica replicaof 127.0.0.1 $port
                wait_for_log_messages 0 {"*PRIMARY <-> REPLICA sync: Finished with success*"} $loglines 100 100

                # The sync load stops at RDB EOF, so trailing commands are not executed.
                assert_equal value [$replica get legit]
                assert_equal {} [$replica get injected]

                # The synced RDB must not be reused as the AOF base; a rewrite runs instead.
                waitForBgrewriteaof $replica
                assert {![log_file_matches $replica_log "*Reused RDB file from primary sync as AOF base file*"]}
                assert {[count_message_lines $replica_log "Background append only file rewriting started"] >= 1}

                # The generated AOF base must not contain the trailing payload.
                set manifest_path [get_aof_manifest_path $replica]
                set base_name [get_cur_base_aof_name $manifest_path]
                assert {$base_name ne ""}
                set base_content [read_binary_file [file join [file dirname $manifest_path] $base_name]]
                assert {[string first "injected" $base_content] == -1}
                assert {[string first "CHANGE-REPL-ID" $base_content] == -1}

                # Restarting the replica must not replay any trailing command.
                $replica replicaof no one
                restart_server 0 true false
                set replica [srv 0 client]
                wait_done_loading $replica
                assert_equal value [$replica get legit]
                assert_equal {} [$replica get injected]
                assert_equal 0 [count_message_lines $replica_log "Changing replication IDs after receiving DEBUG change-repl-id"]
            }
        }
    } {} {tls:skip}
}
