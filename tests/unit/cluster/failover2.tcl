# Check the basic monitoring and failover capabilities.

start_cluster 3 4 {tags {external:skip cluster} overrides {cluster-ping-interval 1000 cluster-node-timeout 5000}} {

    test "Cluster is up" {
        wait_for_cluster_state ok
    }

    test "Cluster is writable" {
        cluster_write_test [srv 0 port]
    }

    set paused_pid [srv 0 pid]
    test "Killing one primary node" {
        pause_process_persistent $paused_pid
    }

    test "Wait for failover" {
        wait_for_condition 1000 50 {
            [s -3 role] == "master" || [s -6 role] == "master"
        } else {
            fail "No failover detected"
        }

        # A replica may have won a competing election before being demoted.
        # Wait until it is following and synced to the new primary.
        wait_for_condition 1000 50 {
            ([s -3 role] eq "master" && [s -6 role] eq "slave" &&
             [s -6 master_port] eq [srv -3 port] && [s -6 master_link_status] eq "up") ||
            ([s -6 role] eq "master" && [s -3 role] eq "slave" &&
             [s -3 master_port] eq [srv -6 port] && [s -3 master_link_status] eq "up")
        } else {
            fail "The remaining replica did not sync with the new primary"
        }
    }

    test "Killing the new primary node" {
        if {[s -3 role] == "master"} {
            set replica_to_be_primary -6
            set paused_pid2 [srv -3 pid]
        } else {
            set replica_to_be_primary -3
            set paused_pid2 [srv -6 pid]
        }
        pause_process_persistent $paused_pid2
    }

    test "Cluster should eventually be up again" {
        for {set j 0} {$j < [llength $::servers]} {incr j} {
            if {[process_is_paused [srv -$j pid]]} continue
            wait_for_condition 1000 50 {
                [CI $j cluster_state] eq "ok"
            } else {
                fail "Cluster node $j cluster_state:[CI $j cluster_state]"
            }
        }
    }

    test "wait for new failover" {
        wait_for_condition 1000 50 {
            [s $replica_to_be_primary role] == "master"
        } else {
            fail "No failover detected"
        }
    }

    test "Restarting the previously killed primary nodes" {
        resume_process $paused_pid
        resume_process $paused_pid2
    }

    test "Make sure there is no failover timeout" {
        verify_no_log_message -3 "*Failover attempt expired*" 0
        verify_no_log_message -6 "*Failover attempt expired*" 0
    }
} ;# start_cluster

# Needs to run in the body of
# start_cluster 7 3 {tags {external:skip cluster} overrides {cluster-ping-interval 1000 cluster-node-timeout 15000 cluster-replica-no-failover yes}}
proc test_same_epoch {delay} {
    test "Primaries will not time out then they are elected in the same epoch - delay $delay" {
        # Since we have the delay time, so these node may not initiate the
        # election at the same time (same epoch). But if they do, we make
        # sure there is no failover timeout.
        R 7 DEBUG CLUSTER-FAILOVER-DELAY $delay
        R 8 DEBUG CLUSTER-FAILOVER-DELAY $delay
        R 9 DEBUG CLUSTER-FAILOVER-DELAY $delay

        # Killing there primary nodes.
        set primary_ids [list [R 0 cluster myid] [R 1 cluster myid] [R 2 cluster myid]]
        exec kill -SIGSTOP [srv 0 pid] [srv -1 pid] [srv -2 pid]

        # Wait until every voter (idx 3..6) sees all three paused primaries
        # as fail, so the upcoming election is granted on the first round.
        # Otherwise voter might reply with NACK primary-up.
        wait_for_condition 1000 50 {
            [cluster_all_see_flag {3 4 5 6} $primary_ids fail]
        } else {
            fail "Voters did not mark all paused primaries as fail"
        }

        # Force the three replicas to start their election in the very same
        # epoch, so the same-epoch split vote is reproduced deterministically
        # rather than depending on the timing of the (possibly zero) delay.
        if {$delay == 0} {
            set epoch [expr [CI 3 cluster_current_epoch] + 1]
            R 7 DEBUG CLUSTER-FAILOVER-EPOCH $epoch
            R 8 DEBUG CLUSTER-FAILOVER-EPOCH $epoch
            R 9 DEBUG CLUSTER-FAILOVER-EPOCH $epoch
        }

        # Now let the replicas proceed with the election.
        R 7 CONFIG SET cluster-replica-no-failover no
        R 8 CONFIG SET cluster-replica-no-failover no
        R 9 CONFIG SET cluster-replica-no-failover no

        # All three must have contended in the very same (forced) epoch.
        if {$delay == 0} {
            wait_for_log_messages -7 [list "*Starting a failover election for epoch $epoch*"] 0 1000 50
            wait_for_log_messages -8 [list "*Starting a failover election for epoch $epoch*"] 0 1000 50
            wait_for_log_messages -9 [list "*Starting a failover election for epoch $epoch*"] 0 1000 50
        }

        # Wait for the failover
        wait_for_condition 1000 50 {
            [s -7 role] == "master" &&
            [s -8 role] == "master" &&
            [s -9 role] == "master"
        } else {
            fail "No failover detected"
        }

        # Make sure there is no false epoch 0.
        verify_no_log_message -7 "*Failover election in progress for epoch 0*" 0
        verify_no_log_message -8 "*Failover election in progress for epoch 0*" 0
        verify_no_log_message -9 "*Failover election in progress for epoch 0*" 0

        # Make sure there is no failover timeout.
        verify_no_log_message -7 "*Failover attempt expired*" 0
        verify_no_log_message -8 "*Failover attempt expired*" 0
        verify_no_log_message -9 "*Failover attempt expired*" 0

        # Resuming these primary nodes, speed up the shutdown.
        resume_process [srv 0 pid]
        resume_process [srv -1 pid]
        resume_process [srv -2 pid]
    }
}

start_cluster 7 3 {tags {external:skip cluster} overrides {cluster-ping-interval 1000 cluster-node-timeout 15000 cluster-replica-no-failover yes}} {
    test_same_epoch 500
} ;# start_cluster

start_cluster 7 3 {tags {external:skip cluster} overrides {cluster-ping-interval 1000 cluster-node-timeout 15000 cluster-replica-no-failover yes}} {
    test_same_epoch 0
} ;# start_cluster

run_solo {cluster} {
    start_cluster 32 15 {tags {external:skip cluster} overrides {cluster-ping-interval 1000 cluster-node-timeout 15000}} {
        test "Multiple primary nodes are down, rank them based on the failed primary" {
            # Killing these primary nodes.
            for {set j 0} {$j < 15} {incr j} {
                pause_process [srv -$j pid]
            }

            # Make sure that a node starts failover.
            wait_for_condition 1000 100 {
                [s -40 role] == "master"
            } else {
                fail "No failover detected"
            }

            # Wait for the cluster state to become ok.
            for {set j 0} {$j < [llength $::servers]} {incr j} {
                if {[process_is_paused [srv -$j pid]]} continue
                wait_for_condition 1000 100 {
                    [CI $j cluster_state] eq "ok"
                } else {
                    fail "Cluster node $j cluster_state:[CI $j cluster_state]"
                }
            }

            # Resuming these primary nodes, speed up the shutdown.
            for {set j 0} {$j < 15} {incr j} {
                resume_process [srv -$j pid]
            }
        }
    } ;# start_cluster
} ;# run_solo

# Setup: R3 is the only replica of R0. While R3 is network-isolated,
# we bump R0's configEpoch and let R1/R2 learn the new value through
# gossip. R3's view is therefore stale. We then pause R0 and let R3
# attempt failover: the voters reject it with STALE_CONFIG, send back
# both an UPDATE (with R0's fresh slot config) and a NACK, and R3 must
# eventually win a second election with the refreshed configEpoch.
#
# `type`      : "automatic" or "manual" failover.
# `drop_nack` : 1 -> drop FAILOVER_AUTH_NACK on R3 to exercise the
#                    legacy timeout-based retry.
#               0 -> let NACKs through and exercise the fast-fail
#                    path that retries without waiting for the timeout.
#
# Needs to run in the body of
# start_cluster 3 1 {tags {external:skip cluster} overrides {cluster-replica-validity-factor 0}}
proc test_replica_config_epoch_failover {type drop_nack} {
    test "Replica can update the config epoch when trigger the failover - $type - drop_nack $drop_nack" {
        set CLUSTER_PACKET_TYPE_NONE -1
        set CLUSTER_PACKET_TYPE_ALL -2
        set CLUSTER_PACKET_TYPE_FAILOVER_AUTH_NACK 11

        if {$type == "automatic"} {
            R 3 CONFIG SET cluster-replica-no-failover no
        } elseif {$type == "manual"} {
            R 3 CONFIG SET cluster-replica-no-failover yes
        }
        # Enable closing the link before the filter, so every dropped packet
        # closes its link. Traffic queued on that link cannot be processed
        # after the filter is lifted.
        R 3 DEBUG CLOSE-CLUSTER-LINK-ON-PACKET-DROP 1
        R 3 DEBUG DROP-CLUSTER-PACKET-FILTER $CLUSTER_PACKET_TYPE_ALL

        set R0_nodeid [R 0 cluster myid]

        # R 0 is the first node, so we expect its epoch to be the smallest,
        # so bumpepoch must succeed and it's config epoch will be changed.
        set res [R 0 cluster bumpepoch]
        assert_match {BUMPED *} $res
        set R0_config_epoch [lindex $res 1]

        # Wait for the config epoch to propagate across the cluster.
        wait_for_condition 1000 10 {
            $R0_config_epoch == [dict get [cluster_get_node_by_id 1 $R0_nodeid] config_epoch] &&
            $R0_config_epoch == [dict get [cluster_get_node_by_id 2 $R0_nodeid] config_epoch]
        } else {
            fail "Other primaries does not update config epoch"
        }
        # Make sure that replica do not update config epoch.
        assert_not_equal $R0_config_epoch [dict get [cluster_get_node_by_id 3 $R0_nodeid] config_epoch]

        # Pause R0 and resume R3's debug.
        # drop_nack=1 keeps NACKs filtered so the legacy timeout path is exercised.
        # drop_nack=0 lets NACKs through for the fast-fail path.
        pause_process [srv 0 pid]
        if {$drop_nack} {
            R 3 DEBUG DROP-CLUSTER-PACKET-FILTER $CLUSTER_PACKET_TYPE_FAILOVER_AUTH_NACK
        } else {
            R 3 DEBUG DROP-CLUSTER-PACKET-FILTER $CLUSTER_PACKET_TYPE_NONE
        }
        R 3 DEBUG CLOSE-CLUSTER-LINK-ON-PACKET-DROP 0

        # Wait for R3 to reconnect to both voters before triggering anything
        # that depends on bidirectional traffic, otherwise an immediate failover
        # request can race the link rebuild and the NACK reply may be lost.
        set R1_nodeid [R 1 cluster myid]
        set R2_nodeid [R 2 cluster myid]
        set R3_nodeid [R 3 cluster myid]
        wait_for_condition 1000 50 {
            [dict get [cluster_get_node_by_id 1 $R3_nodeid] linkstate] eq "connected" &&
            [dict get [cluster_get_node_by_id 3 $R1_nodeid] linkstate] eq "connected" &&
            [dict get [cluster_get_node_by_id 2 $R3_nodeid] linkstate] eq "connected" &&
            [dict get [cluster_get_node_by_id 3 $R2_nodeid] linkstate] eq "connected"
        } else {
            fail "R3 did not reconnect its bus links to the voters"
        }

        if {$drop_nack} {
            wait_for_condition 1000 50 {
                [CI 1 cluster_state] == "fail" &&
                [CI 2 cluster_state] == "fail" &&
                [CI 3 cluster_state] == "fail"
            } else {
                fail "Cluster does not fail"
            }
        }

        if {$type == "manual"} {
            R 3 cluster failover force
        }

        if {$drop_nack} {
            # Make sure both the automatic and the manual failover will fail in the first time.
            if {$type == "automatic"} {
                wait_for_log_messages -3 {"*Failover attempt expired*"} 0 1200 50
            } elseif {$type == "manual"} {
                wait_for_log_messages -3 {"*Manual failover timed out*"} 0 1200 50
            }
        } else {
            # Fast-fail path: NACK accounting trips the quorum check
            # and "attempt expired" / "timed out" must never appear.
            wait_for_log_messages -3 {"*cannot reach quorum*"} 0 1200 50
            verify_no_log_message -3 "*Failover attempt expired*" 0
            if {$type == "manual"} {
                verify_no_log_message -3 "*Manual failover timed out*" 0
            }
        }

        # Make sure the primaries prints the relevant logs.
        wait_for_log_messages -1 {"*Failover auth denied to* epoch * > reqConfigEpoch*"} 0 1200 50
        wait_for_log_messages -1 {"*has old slots configuration, sending an UPDATE message about*"} 0 1200 50
        wait_for_log_messages -2 {"*Failover auth denied to* epoch * > reqConfigEpoch*"} 0 1200 50
        wait_for_log_messages -2 {"*has old slots configuration, sending an UPDATE message about*"} 0 1200 50

        # Make sure the replica has updated the config epoch.
        wait_for_condition 1000 10 {
            $R0_config_epoch == [dict get [cluster_get_node_by_id 1 $R0_nodeid] config_epoch]
        } else {
            fail "The replica does not update the config epoch"
        }

        if {$drop_nack && $type == "manual"} {
            # The second manual failure will succeed because the config epoch
            # has already propagated.
            R 3 cluster failover force
        }

        # Wait for the failover to success.
        wait_for_condition 1000 50 {
            [s -3 role] == "master" &&
            [CI 1 cluster_state] == "ok" &&
            [CI 2 cluster_state] == "ok" &&
            [CI 3 cluster_state] == "ok"
        } else {
            fail "Failover does not happen"
        }

        # Restore the old primary, make sure it can covert
        resume_process [srv 0 pid]
        wait_for_condition 1000 50 {
            [s 0 role] == "slave" &&
            [CI 0 cluster_state] == "ok"
        } else {
            fail "The old primary was not converted into replica"
        }
    }
}

start_cluster 3 1 {tags {external:skip cluster} overrides {cluster-replica-validity-factor 0}} {
    test_replica_config_epoch_failover "automatic" 1
}

start_cluster 3 1 {tags {external:skip cluster} overrides {cluster-replica-validity-factor 0}} {
    test_replica_config_epoch_failover "manual" 1
}

start_cluster 3 1 {tags {external:skip cluster} overrides {cluster-replica-validity-factor 0}} {
    test_replica_config_epoch_failover "automatic" 0
}

start_cluster 3 1 {tags {external:skip cluster} overrides {cluster-replica-validity-factor 0}} {
    test_replica_config_epoch_failover "manual" 0
}
