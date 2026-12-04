# Test higher-level Raft cluster behavior that does not require direct
# wire-protocol interaction from Tcl.

source tests/support/cluster_raft.tcl

# MEET everyone and let auto-promotion form the voting set. start_cluster is
# not used: it assigns slots, and NODE_FORGET rejects a primary that still
# owns them. Extra nodes (num_voters..num_nodes-1) keep cluster-voter no so
# they stay learners.
proc raft_form_cluster {num_voters num_nodes} {
    # Pin extra nodes before MEET so NODE_JOIN carries voter=no and auto-promote
    # never makes them voters.
    for {set i $num_voters} {$i < $num_nodes} {incr i} {
        raft_set_voter $i no
    }
    for {set i 1} {$i < $num_nodes} {incr i} {
        R 0 CLUSTER MEET [srv -$i host] [srv -$i port]
    }
    wait_for_condition 100 100 {
        [raft_cluster_formed $num_voters $num_nodes]
    } else {
        fail "Cluster did not form with $num_voters voters and [expr {$num_nodes - $num_voters}] learners"
    }
}

proc raft_cluster_formed {num_voters num_nodes} {
    if {[CI 0 cluster_raft_role] ne "leader"} { return 0 }
    for {set i 0} {$i < $num_nodes} {incr i} {
        if {[CI $i cluster_size] != $num_voters} { return 0 }
        if {$i >= $num_voters && [CI $i cluster_raft_role] ne "learner"} { return 0 }
    }
    return 1
}

tags {external:skip cluster singledb} {

start_cluster 3 0 {overrides {cluster-protocol raft cluster-node-timeout 1000}} {
    test "Raft: leader steps down after losing quorum freshness" {
        assert_equal [CI 0 cluster_raft_role] "leader"

        pause_process [srv -1 pid]
        pause_process [srv -2 pid]

        wait_for_condition 100 50 {
            [CI 0 cluster_raft_role] eq "follower"
        } else {
            resume_process [srv -1 pid]
            resume_process [srv -2 pid]
            fail "Leader did not step down after losing quorum freshness: role=[CI 0 cluster_raft_role] leader=[CI 0 cluster_raft_leader]"
        }

        resume_process [srv -1 pid]
        resume_process [srv -2 pid]
    }
}

test "Raft: CLUSTER FORGET transfers leadership when target is leader" {
    start_multiple_servers 3 {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        raft_form_cluster 2 3
        set leader_id [R 0 CLUSTER MYID]
        set target_id [R 1 CLUSTER MYID]

        assert_equal "OK" [R 2 CLUSTER FORGET $leader_id]

        wait_for_condition 100 50 {
            [CI 1 cluster_raft_leader] eq $target_id &&
            [CI 2 cluster_raft_leader] eq $target_id &&
            [CI 1 cluster_size] == 1 &&
            [CI 2 cluster_size] == 1
        } else {
            fail "Leadership was not transferred before forgetting the leader"
        }
    }
}

test "Raft: leader transfer waits for the target to catch up" {
    # Long timeout so the leader keeps its link to the paused target
    start_multiple_servers 3 {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000}} {
        raft_form_cluster 2 3
        set leader_id [R 0 CLUSTER MYID]
        set target_id [R 1 CLUSTER MYID]
        set loglines [count_log_lines 0]

        # The leader appends an entry the paused target doesn't get
        pause_process [srv -1 pid]
        R 0 CONFIG SET cluster-announce-hostname lagging-target.example.com
        set rd [valkey_deferring_client -2]
        $rd CLUSTER FORGET $leader_id

        wait_for_log_messages 0 [list "*waiting for $target_id to catch up*"] $loglines 50 100
        assert_equal [CI 0 cluster_raft_role] "leader"

        resume_process [srv -1 pid]
        assert_equal "OK" [$rd read]
        $rd close

        wait_for_condition 100 50 {
            [CI 1 cluster_raft_leader] eq $target_id &&
            [CI 2 cluster_raft_leader] eq $target_id &&
            [CI 1 cluster_size] == 1 &&
            [CI 2 cluster_size] == 1
        } else {
            fail "Leadership was not transferred to the caught-up voter"
        }
    }
}

test "Raft: leader doesn't append after sending TIMEOUT_NOW" {
    # Long timeout so the leader keeps its link to the paused target
    start_multiple_servers 3 {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000}} {
        raft_form_cluster 2 3
        set leader_id [R 0 CLUSTER MYID]
        set target_id [R 1 CLUSTER MYID]
        set loglines [count_log_lines 0]

        # The paused target gets TIMEOUT_NOW but can't start the election yet
        pause_process [srv -1 pid]
        set rd [valkey_deferring_client -2]
        $rd CLUSTER FORGET $leader_id
        wait_for_log_messages 0 [list "*sent TIMEOUT_NOW to $target_id*"] $loglines 50 100

        set entries [CI 0 cluster_raft_log_entries]
        R 0 CONFIG SET cluster-announce-hostname held-back.example.com
        assert_equal $entries [CI 0 cluster_raft_log_entries]

        resume_process [srv -1 pid]
        assert_equal "OK" [$rd read]
        $rd close

        wait_for_condition 100 50 {
            [CI 1 cluster_raft_leader] eq $target_id &&
            [CI 2 cluster_raft_leader] eq $target_id &&
            [CI 1 cluster_size] == 1 &&
            [CI 2 cluster_size] == 1
        } else {
            fail "Leadership was not transferred after holding back the append"
        }
    }
}

test "Raft: CLUSTER RESET cancels a leader transfer" {
    start_multiple_servers 4 {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000}} {
        raft_form_cluster 2 3
        set leader_id [R 0 CLUSTER MYID]
        set target_id [R 1 CLUSTER MYID]
        set loglines [count_log_lines 0]

        # The paused target gets TIMEOUT_NOW but can't start the election yet
        pause_process [srv -1 pid]
        set rd [valkey_deferring_client -2]
        $rd CLUSTER FORGET $leader_id
        wait_for_log_messages 0 [list "*sent TIMEOUT_NOW to $target_id*"] $loglines 50 100

        # The other old node must not disturb the new cluster either
        pause_process [srv -2 pid]
        R 0 CLUSTER RESET HARD
        R 0 CLUSTER MEET 127.0.0.1 [srv -3 port]

        # The new cluster has a voter. Node 3 may also be promoted.
        wait_for_condition 50 100 {
            [CI 0 cluster_size] >= 1 &&
            [CI 3 cluster_size] >= 1
        } else {
            fail "The new cluster has no voter: [CI 0 cluster_size] [CI 3 cluster_size]"
        }

        $rd close
        resume_process [srv -1 pid]
        resume_process [srv -2 pid]
    }
}

test "Raft: CLUSTER FORGET rejects leader transfer without another voter" {
    start_multiple_servers 2 {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        raft_form_cluster 1 2
        assert_error "*no eligible voting member available for leadership transfer*" {
            R 1 CLUSTER FORGET [R 0 CLUSTER MYID]
        }
    }
}

test "Raft: CLUSTER FORGET of a leader with slots fails without a leader transfer" {
    start_multiple_servers 3 {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        raft_form_cluster 2 3
        set leader_id [R 0 CLUSTER MYID]
        R 0 CLUSTER ADDSLOTS 0
        wait_for_condition 50 100 {
            [llength [R 2 CLUSTER SLOTS]] == 1
        } else {
            fail "Slot assignment was not propagated"
        }
        set term [CI 0 cluster_raft_current_term]

        assert_error "*proposal rejected by raft leader*" {R 2 CLUSTER FORGET $leader_id}
        assert_equal $leader_id [CI 2 cluster_raft_leader]
        assert_equal $term [CI 0 cluster_raft_current_term]
    }
}

# CLUSTER FORGET without RESET. Pause the forgotten node so commit rides
# the other follower's ACK; the commit AE must still be delivered.
test "Raft: CLUSTER FORGET of a live node must not reappear via HELLO" {
    start_multiple_servers 3 {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        raft_form_cluster 3 3
        set r0 [srv 0 client]
        set forgotten_id [R 1 CLUSTER MYID]
        pause_process [srv -1 pid]
        if {[catch {
            assert_equal "OK" [$r0 CLUSTER FORGET $forgotten_id]
            wait_for_condition 50 100 {
                [cluster_get_node_by_id 0 $forgotten_id] eq {} &&
                [CI 0 cluster_size] == 2
            } else {
                fail "NODE_FORGET did not drop the paused node on the leader: size=[CI 0 cluster_size] nodes={[R 0 CLUSTER NODES]}"
            }
        } err]} {
            resume_process [srv -1 pid]
            error $err
        }
        resume_process [srv -1 pid]

        # Once the forgotten node has applied its NODE_FORGET it has no peers,
        # so it can't HELLO back. A stub created before that is reaped.
        wait_for_condition 100 100 {
            [CI 1 cluster_raft_role] eq "learner" &&
            [CI 1 cluster_size] == 0
        } else {
            fail "forgotten node still a voter size=[CI 1 cluster_size] role=[CI 1 cluster_raft_role]"
        }
        wait_for_condition 100 100 {
            [cluster_get_node_by_id 0 $forgotten_id] eq {} &&
            [CI 0 cluster_known_nodes] == 2
        } else {
            fail "reappeared via HELLO known_nodes=[CI 0 cluster_known_nodes] nodes={[R 0 CLUSTER NODES]}"
        }

        # A restart must not turn the forgotten node into a fresh singleton leader.
        restart_server -1 true false
        wait_for_condition 50 100 {
            [CI 1 cluster_raft_role] eq "learner" &&
            [CI 1 cluster_size] == 0 &&
            [CI 1 cluster_known_nodes] == 1
        } else {
            fail "forgotten node restarted as a member role=[CI 1 cluster_raft_role] size=[CI 1 cluster_size] known=[CI 1 cluster_known_nodes]"
        }
    }
}

test "Raft: a proposal that changes nothing is answered without a log entry" {
    start_multiple_servers 3 {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 2000}} {
        raft_form_cluster 2 3
        foreach n {0 1 2} { R $n cluster addslots $n }
        wait_for_condition 50 100 {
            [CI 0 cluster_slots_assigned] == 3 &&
            [CI 1 cluster_raft_last_applied] == [CI 0 cluster_raft_last_applied] &&
            [CI 2 cluster_raft_last_applied] == [CI 0 cluster_raft_last_applied]
        } else {
            fail "slots not applied everywhere"
        }
        set applied [CI 0 cluster_raft_last_applied]

        # SETSLOT NODE for the owner, on the leader, a follower and a learner.
        foreach n {0 1 2} {
            foreach slot {0 1 2} {
                assert_equal OK [R $n cluster setslot $slot node [R $slot cluster myid]]
            }
        }
        assert_equal $applied [CI 0 cluster_raft_last_applied]
    }
}

test "Raft: a replica restarted with a stale shard id doesn't become a second primary" {
    start_multiple_servers 4 {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 2000}} {
        # --------------------------------------------------------------------------
        # A (leader), Q, P and R are voters. Q owns 8192-16383, R replicates P
        # While R is down, P replicates Q and takes R along into Q's shard
        # R restarts with its old nodes.conf, and its HELLO puts R back in P's old
        # shard on A, Q and P, outside the log
        # Then only crashes, with cluster-replica-no-failover picking the winners:
        #   - Q crashes and R takes over
        #   - Q restarts, and gets R's real shard from R's HELLO
        #   - R crashes and P takes over. Q and R skip that FAILOVER, because their
        #     view of R's shard differs from the one P stamped
        # Every node should agree that P is the primary and R its replica
        # --------------------------------------------------------------------------
        set a 0; set q 1; set p 2; set r 3

        # Setup
        raft_form_cluster 4 4
        foreach n {a q p r} {set ${n}_id [R [set $n] CLUSTER MYID]}
        assert_equal OK [R $a CLUSTER ADDSLOTSRANGE 0 8191]
        assert_equal OK [R $q CLUSTER ADDSLOTSRANGE 8192 16383]
        assert_equal OK [R $r CLUSTER REPLICATE $p_id]

        # R goes down while P replicates Q, then restarts with its old nodes.conf
        exec kill -9 [srv -$r pid]
        wait_for_condition 50 100 {![process_is_alive [srv -$r pid]]} else {fail "R didn't stop"}
        assert_equal OK [R $p CLUSTER REPLICATE $q_id]
        restart_server -$r true false
        wait_for_condition 100 100 {
            [cluster_node_is_replica_of $r $r_id $q_id]
        } else {
            fail "R didn't follow P to Q: [R $r CLUSTER NODES]"
        }

        # Q crashes, and R takes over
        R $p CONFIG SET cluster-replica-no-failover yes
        exec kill -9 [srv -$q pid]
        foreach i [list $a $p $r] {
            wait_for_condition 100 200 {
                [cluster_node_is_replica_of $i $q_id $r_id]
            } else {
                fail "R didn't take over from Q on node $i: [R $i CLUSTER NODES]"
            }
        }

        # Q restarts as R's replica
        restart_server -$q true false
        wait_for_condition 100 200 {
            [cluster_node_is_replica_of $q $q_id $r_id] &&
            ![cluster_has_flag [cluster_get_node_by_id $a $q_id] fail]
        } else {
            fail "Q didn't rejoin as R's replica: [R $q CLUSTER NODES]"
        }

        # R crashes, and P takes over
        R $q CONFIG SET cluster-replica-no-failover yes
        R $p CONFIG SET cluster-replica-no-failover no
        exec kill -9 [srv -$r pid]
        wait_for_condition 100 200 {
            [cluster_node_is_replica_of $a $r_id $p_id]
        } else {
            fail "P didn't take over from R: [R $a CLUSTER NODES]"
        }

        # R restarts. Every node agrees P is the primary, and R replicates it
        restart_server -$r true false
        foreach i [list $a $q $p $r] {
            wait_for_condition 100 200 {
                [cluster_node_is_replica_of $i $r_id $p_id]
            } else {
                fail "node $i doesn't have R as P's replica: [R $i CLUSTER NODES]"
            }
        }
        assert_equal slave [s -$r role]
    }
}

} ;# tags
