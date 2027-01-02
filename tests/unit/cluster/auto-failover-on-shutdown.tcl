proc shutdown_how {srv_id how} {
    if {$how == "shutdown"} {
        catch {R $srv_id shutdown nosave failover}
    } elseif {$how == "sigterm"} {
        exec kill -SIGTERM [s -$srv_id process_id]
    }
}

# We will start a cluster with 3 primary nodes and 4 replicas, the primary 1 will have 2 replicas.
# We will pause the replica 1, and then shutdown the primary 1, and making replica 2 to become
# the new primary.
proc test_auto_failover {how shutdown_timeout} {
    test "Failover on shutdown hands over primaryship to a fully sync'd replica - $how - shutdown-timeout: $shutdown_timeout" {
        set primary [srv 0 client]
        set replica1 [srv -3 client]
        set replica1_pid [s -3 process_id]
        set replica2 [srv -6 client]
        set replica2_host [srv -6 host]
        set replica2_port [srv -6 port]

        if {$how == "sigterm"} {
            $primary config set shutdown-on-sigterm failover
        }
        $primary config set shutdown-timeout $shutdown_timeout
        $primary config set repl-ping-replica-period 3600

        # Prevent timeout-based failover without making replica2 ineligible.
        for {set id 0} {$id < 7} {incr id} {
            R $id config set cluster-node-timeout 120000
        }

        # Pause a replica so it has no chance to catch up with the offset.
        pause_process $replica1_pid

        # Primary write some data to increase the offset.
        for {set i 0} {$i < 10} {incr i} {
            $primary incr key_991803
        }

        if {$shutdown_timeout == 0} {
            # Wait the replica2 catch up with the offset
            wait_for_ofs_sync $primary $replica2
            wait_replica_acked_ofs $primary $replica2 $replica2_host $replica2_port
        } else {
            # If shutdown-timeout is enable, we expect the primary to pause writing
            # and wait for the replica to catch up with the offset.
        }

        # Shutdown the primary.
        shutdown_how 0 $how

        # Wait for the replica2 to become a primary.
        wait_for_condition 1000 50 {
            [s -6 role] eq {master}
        } else {
            puts "s -6 role: [s -6 role]"
            fail "Failover does not happened"
        }

        # Make sure that the expected logs are printed.
        verify_log_message -6 "*Forced failover primary request accepted*" 0

        resume_process $replica1_pid
    }

    test "Unable to find a replica to perform an auto failover - $how" {
        set primary [srv -6 client]
        set replica1 [srv -3 client]
        set replica1_pid [s -3 process_id]

        pause_process $replica1_pid

        if {$how == "sigterm"} {
            $primary config set shutdown-on-sigterm failover
        }
        $primary client kill type replica
        shutdown_how 6 $how
        wait_for_log_messages -6 {"*Unable to find a replica to perform the auto failover on shutdown*"} 0 1000 10

        resume_process $replica1_pid
    }
}

start_cluster 3 4 {tags {external:skip cluster}} {
    test_auto_failover "shutdown" 0
}

start_cluster 3 4 {tags {external:skip cluster}} {
    test_auto_failover "sigterm" 0
}

start_cluster 3 4 {tags {external:skip cluster}} {
    test_auto_failover "shutdown" 10
}

start_cluster 3 4 {tags {external:skip cluster}} {
    test_auto_failover "sigterm" 10
}

proc test_shutdown_respects_nofailover {how {all_nofailover 0}} {
    test "Shutdown respects nofailover - $how - all nofailover: $all_nofailover" {
        set primary [srv 0 client]
        set preferred [srv -3 client]
        set nofailover [srv -6 client]
        set preferred_id [$preferred cluster myid]
        set nofailover_id [$nofailover cluster myid]

        $primary config set shutdown-timeout 0
        if {$how eq "sigterm"} {
            $primary config set shutdown-on-sigterm failover
        }
        $nofailover config set cluster-replica-no-failover yes
        if {$all_nofailover} {
            $preferred config set cluster-replica-no-failover yes
        }
        wait_for_condition 1000 50 {
            [cluster_has_flag [cluster_get_node_by_id 0 $nofailover_id] nofailover] &&
            (!$all_nofailover ||
             [cluster_has_flag [cluster_get_node_by_id 0 $preferred_id] nofailover])
        } else {
            fail "Primary did not receive the nofailover flags"
        }

        # Reconnect the nofailover replica last so the old selection would pick it.
        wait_replica_acked_ofs $primary $preferred [srv -3 host] [srv -3 port]
        $nofailover client kill type master
        wait_for_condition 1000 50 {
            [s -6 master_link_status] eq "up"
        } else {
            fail "Nofailover replica did not reconnect"
        }
        $primary incr key_991803
        wait_replica_acked_ofs $primary $preferred [srv -3 host] [srv -3 port]
        wait_replica_acked_ofs $primary $nofailover [srv -6 host] [srv -6 port]
        $primary config set repl-ping-replica-period 3600
        wait_for_condition 1000 50 {
            [check_replica_acked_ofs $primary [srv -3 host] [srv -3 port]] &&
            [check_replica_acked_ofs $primary [srv -6 host] [srv -6 port]]
        } else {
            fail "Replicas did not acknowledge the final offset"
        }

        shutdown_how 0 $how
        if {$all_nofailover} {
            wait_for_log_messages 0 {"*Unable to find a replica to perform the auto failover on shutdown*"} 0 1000 10
            wait_for_log_messages 0 {"*Valkey is now ready to exit, bye bye*"} 0 1000 10
            assert_equal 0 [count_log_message 0 "*Perform auto failover to replica*"]
            assert_equal "slave" [s -3 role]
            assert_equal 0 [count_log_message -3 "*Forced failover primary request accepted*"]
        } else {
            wait_for_condition 1000 50 {
                [s -3 role] eq "master"
            } else {
                fail "Expected replica was not promoted"
            }
            verify_log_message -3 "*Forced failover primary request accepted*" 0
        }
        assert_equal "slave" [s -6 role]
        assert_equal 0 [count_log_message -6 "*Forced failover primary request accepted*"]
    }
}

start_cluster 3 4 {tags {external:skip cluster}} {
    test_shutdown_respects_nofailover shutdown
}

start_cluster 3 4 {tags {external:skip cluster}} {
    test_shutdown_respects_nofailover sigterm
}

start_cluster 3 4 {tags {external:skip cluster}} {
    test_shutdown_respects_nofailover shutdown 1
}

start_cluster 3 4 {tags {external:skip cluster}} {
    test_shutdown_respects_nofailover sigterm 1
}

# A replica that acknowledged the entire replication stream before the initial
# AOF rewrite began can still be handed primaryship on a forced shutdown,
# provided the stream has not advanced (including PING or GETACK).
foreach repl_compression {no yes} {
    start_cluster 3 3 [list tags {external:skip cluster durability} overrides [list repl-compression $repl_compression]] {
        test "Failover on shutdown during initial AOF rewrite (compression=[lindex [R 0 config get repl-compression] 1])" {
            set primary [srv 0 client]
            set replica [srv -3 client]
            test_config_set $primary appendfsync always
            test_config_set $primary bio-aof-offload-enabled yes
            test_config_set $primary repl-ping-replica-period 3600
            for {set id 0} {$id < 6} {incr id} {
                test_config_set [list R $id] cluster-node-timeout 120000
            }

            for {set i 0} {$i < 100} {incr i} {
                $primary set "{key_991803}:$i" $i
            }
            wait_for_condition 1000 50 {
                [check_replica_acked_ofs $primary [srv -3 host] [srv -3 port]]
            } else {
                fail "Replica did not acknowledge the pre-rewrite offset"
            }
            set before [status $primary master_repl_offset]

            # An additional replication stream at the same offset, without a
            # cluster node ID, is not eligible for the shutdown handoff.
            set observer [valkey_deferring_client]
            test_defer [list $observer close]
            $observer replconf listening-port 1 version [s valkey_version] capa psync2
            assert_equal OK [$observer read]
            $observer psync [status $primary master_replid] [expr {$before + 1}]
            assert_match "CONTINUE*" [$observer read]
            $observer replconf ack $before
            wait_for_condition 1000 50 {
                [check_replica_acked_ofs $primary [srv 0 host] 1]
            } else {
                fail "Observer did not acknowledge the pre-rewrite offset"
            }

            test_config_set $primary rdb-key-save-delay 1000000
            test_config_set $primary appendonly yes
            assert_equal 1 [status $primary aof_rewrite_in_progress]
            assert {[getInfoProperty [$primary info debug] reply_blocking_previous_acked_offset] < $before}
            assert_equal $before [status $primary master_repl_offset]

            # A normal shutdown must still refuse to interrupt the initial rewrite.
            assert_error {*Errors trying to SHUTDOWN*} {$primary shutdown nosave failover}
            assert_equal 1 [status $primary aof_rewrite_in_progress]

            catch {$primary shutdown nosave failover force}
            wait_for_log_messages 0 {"*Perform auto failover to replica*"} 0 1000 10
            wait_for_log_messages -3 {"*Forced failover primary request accepted*"} 0 [expr {$::valgrind ? 1000 : 200}] 50
            wait_for_condition 1000 50 {
                [s -3 role] eq "master"
            } else {
                fail "Synchronized replica was not promoted"
            }
            assert_equal 99 [$replica get "{key_991803}:99"]

            # The non-target stream must receive no bytes beyond its original
            # offset, even though the selected replica got the failover command.
            set fd [$observer channel]
            fconfigure $fd -blocking 0
            set received ""
            wait_for_condition 1000 50 {
                [catch {append received [read $fd]}] || $received ne "" || [eof $fd]
            } else {
                fail "Observer connection did not close"
            }
            assert_equal "" $received
        }
    }
}

start_cluster 3 3 {tags {external:skip cluster durability}} {
    test "Failover on shutdown during initial AOF rewrite rejects a replica missing writes" {
        set primary [srv 0 client]
        set replica [srv -3 client]
        test_config_set $primary appendfsync always
        test_config_set $primary bio-aof-offload-enabled yes
        test_config_set $primary repl-ping-replica-period 3600
        test_config_set $primary shutdown-timeout 0
        for {set id 0} {$id < 6} {incr id} {
            test_config_set [list R $id] cluster-node-timeout 120000
        }

        for {set i 0} {$i < 100} {incr i} {
            $primary set "{key_991803}:$i" $i
        }
        wait_for_condition 1000 50 {
            [check_replica_acked_ofs $primary [srv -3 host] [srv -3 port]]
        } else {
            fail "Replica did not acknowledge the pre-rewrite offset"
        }
        set before [status $primary master_repl_offset]

        test_config_set $primary rdb-key-save-delay 1000000
        test_config_set $primary appendonly yes
        assert_equal 1 [status $primary aof_rewrite_in_progress]
        set rd [valkey_deferring_client]
        test_defer [list $rd close]
        $rd set "{key_991803}:held" value
        wait_for_condition 1000 50 {
            [status $primary master_repl_offset] > $before
        } else {
            fail "Write was not propagated to the replication buffer"
        }
        assert_equal $before [status $replica master_repl_offset]
        assert_equal 1 [status $primary aof_rewrite_in_progress]

        catch {$primary shutdown nosave failover force}
        wait_for_log_messages 0 {"*Unable to find a replica to perform the auto failover on shutdown*"} 0 1000 10
        wait_for_log_messages 0 {"*Valkey is now ready to exit, bye bye*"} 0 1000 10
        assert_equal 0 [count_log_message 0 "*Perform auto failover to replica*"]
        assert_equal "slave" [s -3 role]
        assert_equal 0 [count_log_message -3 "*Forced failover primary request accepted*"]
        assert_equal $before [status $replica master_repl_offset]
    }
}

# Once a periodic PING is held by the frozen send limit, the replica is no
# longer fully caught up. The shutdown exception must not bypass eligibility
# just because the additional replication bytes are control traffic.
start_cluster 3 3 {tags {external:skip cluster durability}} {
    test "Failover on shutdown during initial AOF rewrite rejects a replica missing a PING" {
        set primary [srv 0 client]
        set replica [srv -3 client]
        test_config_set $primary appendfsync always
        test_config_set $primary bio-aof-offload-enabled yes
        # Keep the offset stable during setup, then restore the default PING
        # interval during the rewrite so the only new traffic is a heartbeat.
        test_config_set $primary repl-ping-replica-period 3600
        test_config_set $primary shutdown-timeout 0
        for {set id 0} {$id < 6} {incr id} {
            test_config_set [list R $id] cluster-node-timeout 120000
        }

        for {set i 0} {$i < 100} {incr i} {
            $primary set "{key_991803}:$i" $i
        }
        wait_for_condition 1000 50 {
            [check_replica_acked_ofs $primary [srv -3 host] [srv -3 port]]
        } else {
            fail "Replica did not acknowledge the pre-rewrite offset"
        }
        set before [status $primary master_repl_offset]

        test_config_set $primary rdb-key-save-delay 1000000
        test_config_set $primary appendonly yes
        assert_equal 1 [status $primary aof_rewrite_in_progress]
        $primary config set repl-ping-replica-period 10
        wait_for_condition [expr {$::valgrind ? 1000 : 400}] 50 {
            [status $primary master_repl_offset] > $before
        } else {
            fail "Periodic replication PING was not queued"
        }
        assert_equal 1 [status $primary aof_rewrite_in_progress]
        assert_equal $before [status $replica master_repl_offset]

        catch {$primary shutdown nosave failover force}
        wait_for_log_messages 0 {"*Unable to find a replica to perform the auto failover on shutdown*"} 0 1000 10
        wait_for_log_messages 0 {"*Valkey is now ready to exit, bye bye*"} 0 1000 10
        assert_equal 0 [count_log_message 0 "*Perform auto failover to replica*"]
        assert_equal "slave" [s -3 role]
        assert_equal 0 [count_log_message -3 "*Forced failover primary request accepted*"]
        assert_equal $before [status $replica master_repl_offset]
    }
}
