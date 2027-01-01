# Test higher-level Raft cluster behavior that does not require direct
# wire-protocol interaction from Tcl.

source tests/support/cluster_raft.tcl

# MEET everyone with an explicit voting set. start_cluster is
# not used: it assigns slots, and NODE_FORGET rejects a primary that still
# owns them. Extra nodes (num_voters..num_nodes-1) keep cluster-voter no so
# they stay learners.
proc raft_form_cluster {num_voters num_nodes} {
    for {set i 0} {$i < $num_nodes} {incr i} {
        raft_set_voter $i [expr {$i < $num_voters ? "yes" : "no"}]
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

start_cluster 3 0 {overrides {cluster-protocol raft cluster-node-timeout 4000}} {
    test "Raft: leader steps down after losing quorum freshness" {
        assert_equal [CI 0 cluster_raft_role] "leader"

        pause_process [srv -1 pid]
        pause_process [srv -2 pid]

        # Quorum freshness expires after 1500ms, before the earliest election at 2000ms.
        wait_for_condition 40 50 {
            [CI 0 cluster_raft_role] eq "follower"
        } else {
            fail "Leader did not step down after losing quorum freshness: role=[CI 0 cluster_raft_role] leader=[CI 0 cluster_raft_leader]"
        }

        # Stop writes 3T/4 after the last quorum ACK, even though we stepped down.
        assert_equal OK [R 0 SET 06S before]
        wait_for_condition 45 50 {
            [CI 0 cluster_state] eq "fail"
        } else {
            fail "The former leader kept accepting writes without a quorum"
        }
        assert_error {CLUSTERDOWN*} {R 0 SET 06S isolated}
    }
}

test "Raft: an isolated old leader stops writes before its replica takes over" {
    start_multiple_servers 4 {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 4000}} {
        raft_form_cluster 3 4
        R 0 CLUSTER ADDSLOTSRANGE 0 16383
        wait_for_cluster_state ok
        R 3 CLUSTER REPLICATE [R 0 CLUSTER MYID]
        assert_equal OK [R 0 SET key before]
        assert_equal 1 [R 0 WAIT 1 10000]

        # R1 loses contact with the leader, while R0 still has a quorum with R2.
        foreach i {0 1 2 3} {R $i DEBUG DISABLE-CLUSTER-RECONNECTION 1}
        set r1 [R 1 CLUSTER MYID]
        R 0 DEBUG CLUSTERLINK KILL all $r1
        R 2 DEBUG CLUSTERLINK KILL to $r1 ;# R2 cannot request R1's vote.
        pause_process [srv -1 pid]
        after 2000

        # Isolate R0. Once R2's T/2 lease expires, let R1 win its vote.
        foreach i {2 3} {R 0 DEBUG CLUSTERLINK KILL all [R $i CLUSTER MYID]}
        after 2000
        resume_process [srv -1 pid]
        wait_for_condition 200 50 {
            [lindex [R 3 ROLE] 0] eq "master" && [CI 3 cluster_state] eq "ok"
        } else {fail "The replica did not take over"}

        assert_equal OK [R 3 SET key new]
        assert_error {CLUSTERDOWN*} {R 0 SET key old}
    }
} {} {needs:debug}

test "Raft: concurrent CLUSTER FORGET requests for the same learner both return OK" {
    start_multiple_servers 3 {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000}} {
        raft_form_cluster 2 3
        set target [R 2 CLUSTER MYID]
        set first [valkey_deferring_client]
        set second [valkey_deferring_client]
        set loglines [count_log_lines 0]

        # Hold the first FORGET in the log until the leader has seen the second.
        pause_process [srv -1 pid]
        $first CLUSTER FORGET $target
        $second CLUSTER FORGET $target
        wait_for_log_messages 0 {"*Leader pre-validation: rejecting NODE_FORGET*"} $loglines 50 100
        assert_equal 3 [CI 0 cluster_known_nodes]
        resume_process [srv -1 pid]

        assert_equal OK [$first read]
        assert_equal OK [$second read]
        assert_equal 2 [CI 0 cluster_known_nodes]
        $first close
        $second close
    }
}

test "Raft: an applied FAILOVER completes its client after repeated reconnects" {
    start_multiple_servers 3 {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 30000}} {
        raft_form_cluster 2 3
        set leader [R 0 CLUSTER MYID]
        set voter [R 1 CLUSTER MYID]
        R 1 CLUSTER ADDSLOTS 1
        R 0 CLUSTER ADDSLOTS 0
        R 2 CLUSTER REPLICATE $leader
        set rd [valkey_deferring_client -2]
        set loglines [count_log_lines 0]

        # Hold the original entry uncommitted while the replica reconnects and resends it.
        pause_process [srv -1 pid]
        $rd CLUSTER FAILOVER FORCE
        wait_for_log_messages 0 {"*Leader appended proposed FAILOVER*"} $loglines 100 20
        # Reconnect more times than the shard epoch retry limit before the entry can commit.
        for {set i 0} {$i < 12} {incr i} {
            R 2 DEBUG CLUSTERLINK KILL TO $leader
            # Wait for a reply on the new link before dropping it again.
            assert_error "*proposal rejected by raft leader*" {R 2 CLUSTER FORGET $voter}
        }
        wait_for_log_messages 0 {"*Leader pre-validation: rejecting FAILOVER*"} $loglines 100 20
        resume_process [srv -1 pid]

        assert_equal OK [$rd read]
        assert_equal master [lindex [R 2 ROLE] 0]
        $rd close
    }
}

test "Raft: stale commands recheck the old primary after failover" {
    start_multiple_servers 5 {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000}} {
        raft_form_cluster 2 5
        set primary [R 0 CLUSTER MYID]
        R 0 CLUSTER ADDSLOTS 7 8
        R 4 CLUSTER REPLICATE $primary
        R 2 CLUSTER REPLICATE $primary
        wait_for_condition 100 20 {
            [CI 3 cluster_raft_last_applied] == [CI 0 cluster_raft_last_applied] &&
            [CI 4 cluster_raft_last_applied] == [CI 0 cluster_raft_last_applied]
        } else {
            fail "Proposers did not catch up before failover"
        }

        # Hold the failover uncommitted so all requests still see node 0 as primary.
        set failover [valkey_deferring_client -2]
        set replicate [valkey_deferring_client -3]
        set delslots [valkey_deferring_client]
        set other [valkey_deferring_client -4]
        set forget [valkey_deferring_client -4]
        set lines [count_log_lines 0]
        pause_process [srv -1 pid]
        $failover CLUSTER FAILOVER FORCE
        wait_for_log_messages 0 {"*Leader appended proposed FAILOVER*"} $lines 100 20
        $replicate CLUSTER REPLICATE $primary
        $delslots CLUSTER DELSLOTS 7
        $other CLUSTER FAILOVER FORCE
        $forget CLUSTER FORGET [R 2 CLUSTER MYID]
        foreach type {SET_REPLICA_OF SLOT_CHANGE FAILOVER NODE_FORGET} {
            wait_for_log_messages 0 [list "*rejecting $type*stale shard epoch*"] $lines 100 20
        }
        resume_process [srv -1 pid]

        assert_equal OK [$failover read]
        assert_error "*not a replica*" {$replicate read}
        assert_error "*only with primaries*" {$delslots read}
        assert_error "*Primary changed during failover*" {$other read}
        assert_error "*Can't forget my master*" {$forget read}
        assert_equal - [dict get [cluster_get_myself 3] slaveof]
        assert_equal {7-8} [dict get [cluster_get_myself 2] slots]
        assert_equal [R 2 CLUSTER MYID] [dict get [cluster_get_myself 4] slaveof]
        foreach c [list $failover $replicate $delslots $other $forget] {$c close}
    }
}

test "Raft: a stale coordinated failover is not retried after the primary resumes writes" {
    start_multiple_servers 4 {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 10000 cluster-manual-failover-timeout 1000}} {
        raft_form_cluster 2 4
        set primary [R 0 CLUSTER MYID]
        R 0 CLUSTER ADDSLOTS 7 8
        R 2 CLUSTER REPLICATE $primary
        wait_for_sync [Rn 2]
        wait_for_condition 100 20 {
            [CI 3 cluster_raft_last_applied] == [CI 0 cluster_raft_last_applied]
        } else {
            fail "Node 3 did not catch up before joining the shard"
        }

        # Keep the epoch bump uncommitted until the primary's write pause expires.
        set attach [valkey_deferring_client -3]
        set failover [valkey_deferring_client -2]
        test_defer [list $attach close]
        test_defer [list $failover close]
        set lines [count_log_lines 0]
        pause_process [srv -1 pid]
        $attach CLUSTER REPLICATE $primary
        wait_for_log_messages 0 {"*Leader appended proposed SET_REPLICA_OF*"} $lines 100 20
        $failover CLUSTER FAILOVER
        wait_for_log_messages 0 {"*rejecting FAILOVER*stale shard epoch*"} $lines 100 20
        wait_for_log_messages 0 {"*Manual failover timed out.*"} $lines 150 20
        resume_process [srv -1 pid]

        assert_equal OK [$attach read]
        assert_error "*Manual failover no longer coordinated*" {$failover read}
        assert_equal {7-8} [dict get [cluster_get_myself 0] slots]
        assert_equal $primary [dict get [cluster_get_myself 2] slaveof]
    }
}

test "Raft: stale FLUSHSLOTS, DELSLOTS and SETSLOT recheck their own preconditions" {
    start_multiple_servers 3 {overrides {cluster-enabled yes cluster-protocol raft cluster-require-full-coverage no cluster-node-timeout 5000}} {
        raft_form_cluster 2 3
        R 0 CLUSTER ADDSLOTS 0
        wait_for_condition 100 50 {[CI 0 cluster_state] eq "ok"} else {fail "Cluster not ready"}

        set attach [valkey_deferring_client -2]
        set flush [valkey_deferring_client]
        set del [valkey_deferring_client]
        set move [valkey_deferring_client]
        set add [valkey_deferring_client]
        set target [R 1 CLUSTER MYID]
        set lines [count_log_lines 0]
        pause_process [srv -1 pid]
        $attach CLUSTER REPLICATE [R 0 CLUSTER MYID]
        wait_for_log_messages 0 {"*Leader appended proposed SET_REPLICA_OF*"} $lines 100 20

        # The deferred proposal retains its slot range even when the client disconnects.
        $add CLUSTER ADDSLOTSRANGE 1 2
        wait_for_blocked_clients_count 1
        $add close
        wait_for_blocked_clients_count 0

        # FLUSHSLOTS and DELSLOTS encode the same SLOT_CHANGE. The write
        # invalidates FLUSHSLOTS and SETSLOT NODE but DELSLOTS stays valid.
        $move CLUSTER SETSLOT 0 NODE $target
        $flush CLUSTER FLUSHSLOTS
        $del CLUSTER DELSLOTS 0
        wait_for_blocked_clients_count 3
        assert_equal OK [R 0 SET 06S value]
        resume_process [srv -1 pid]

        assert_equal OK [$attach read]
        assert_error "*still hold keys*" {$move read}
        assert_error "*DB must be empty*" {$flush read}
        assert_equal OK [$del read]
        assert_equal {1-2} [dict get [cluster_get_myself 0] slots]
        foreach c [list $attach $flush $del $move] {$c close}
    }
}

test "Raft: FORGET retries after its target moves to a shard with a lower epoch" {
    start_multiple_servers 4 {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000}} {
        raft_form_cluster 2 4
        set leader [R 0 CLUSTER MYID]
        set voter [R 1 CLUSTER MYID]
        set target [R 2 CLUSTER MYID]
        # Joining both learners raises the source shard's epoch to 2.
        R 3 CLUSTER REPLICATE $leader
        R 2 CLUSTER REPLICATE $leader

        set move [valkey_deferring_client -2]
        set forget [valkey_deferring_client]
        set loglines [count_log_lines 0]
        pause_process [srv -1 pid]
        $move CLUSTER REPLICATE $voter
        wait_for_log_messages 0 {"*Leader appended proposed SET_REPLICA_OF*"} $loglines 100 20
        $forget CLUSTER FORGET $target
        wait_for_log_messages 0 {"*Leader pre-validation: rejecting NODE_FORGET*"} $loglines 100 20
        resume_process [srv -1 pid]

        assert_equal OK [$move read]
        assert_equal OK [$forget read]
        assert_equal {} [cluster_get_node_by_id 0 $target]
        $move close
        $forget close
    }
}

test "Raft: a skipped FORGET lets a deferred slot change retry at the same epoch" {
    start_multiple_servers 3 {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000}} {
        raft_form_cluster 2 3
        set target [R 2 CLUSTER MYID]
        set first [valkey_deferring_client -2]
        set forget [valkey_deferring_client]
        set second [valkey_deferring_client -2]
        set loglines [count_log_lines 0]

        # FORGET passes pre-validation while slot 0 is uncommitted. Its predicted
        # shard epoch bump then prevents the leader from appending the request for slot 1.
        pause_process [srv -1 pid]
        $first CLUSTER ADDSLOTS 0
        wait_for_log_messages 0 {"*Leader appended proposed SLOT_CHANGE*"} $loglines 100 20
        $forget CLUSTER FORGET $target
        wait_for_log_messages 0 {"*Leader appended NODE_FORGET*"} $loglines 100 20
        $second CLUSTER ADDSLOTS 1
        wait_for_log_messages 0 {"*Leader pre-validation: rejecting SLOT_CHANGE*"} $loglines 100 20
        resume_process [srv -1 pid]

        assert_equal OK [$first read]
        assert_error "*proposal rejected by raft leader*" {$forget read}
        assert_equal OK [$second read]
        assert_equal 2 [CI 2 cluster_slots_assigned]
        $first close
        $forget close
        $second close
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
        set target_loglines [count_log_lines -1]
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
        # The target must learn the commit index before it starts the election.
        verify_log_message -1 "*Applied NODE_INFO*Received TIMEOUT_NOW*" $target_loglines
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

test "Raft: CLUSTER RESET during a leader transfer waits for the new leader" {
    start_multiple_servers 4 {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 10000}} {
        raft_form_cluster 2 3
        set leader_id [R 0 CLUSTER MYID]
        set target_id [R 1 CLUSTER MYID]
        set loglines [count_log_lines 0]

        # The reset waits for our removal, which the new leader commits
        # before the transfer deadline.
        set rd [valkey_deferring_client -2]
        $rd CLUSTER FORGET $leader_id
        wait_for_log_messages 0 [list "*sent TIMEOUT_NOW to $target_id*"] $loglines 50 100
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
    }
}

test "Raft: CLUSTER RESET leaves the cluster, and the node can join again" {
    start_multiple_servers 4 {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        raft_form_cluster 3 4
        set id3 [R 3 CLUSTER MYID]

        assert_equal OK [R 3 CLUSTER RESET]
        wait_for_condition 50 100 {
            [CI 0 cluster_known_nodes] == 3 &&
            [CI 1 cluster_known_nodes] == 3 &&
            [CI 2 cluster_known_nodes] == 3
        } else {
            fail "The cluster still knows the reset node"
        }

        assert_not_equal $id3 [R 3 CLUSTER MYID]
        assert_equal OK [R 3 CLUSTER MEET [srv 0 host] [srv 0 port]]
        wait_for_condition 50 100 {
            [CI 3 cluster_known_nodes] == 4 &&
            [CI 3 cluster_raft_role] eq "learner"
        } else {
            fail "The node didn't rejoin: [R 3 CLUSTER NODES]"
        }
        after 1000
        assert_equal 4 [CI 3 cluster_known_nodes]
        assert_equal 4 [CI 0 cluster_known_nodes]
    }
}

test "Raft: CLUSTER RESET of the leader removes it, then another node leads" {
    start_multiple_servers 3 {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        raft_form_cluster 3 3
        set id0 [R 0 CLUSTER MYID]

        assert_equal OK [R 0 CLUSTER RESET]
        wait_for_condition 50 100 {
            [CI 1 cluster_known_nodes] == 2 &&
            [CI 1 cluster_size] == 2 &&
            [CI 2 cluster_size] == 2 &&
            [CI 1 cluster_raft_leader] ne "" &&
            [CI 1 cluster_raft_leader] ne $id0 &&
            [CI 1 cluster_raft_leader] eq [CI 2 cluster_raft_leader]
        } else {
            fail "No new leader without the reset node"
        }
    }
}

test "Raft: CLUSTER RESET of the leader with one other voter hands off leadership first" {
    start_multiple_servers 2 {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        raft_form_cluster 2 2
        set id1 [R 1 CLUSTER MYID]

        assert_equal OK [R 0 CLUSTER RESET]
        wait_for_condition 50 100 {
            [CI 1 cluster_raft_leader] eq $id1 &&
            [CI 1 cluster_size] == 1 &&
            [CI 1 cluster_known_nodes] == 1
        } else {
            fail "The other voter didn't take over"
        }
    }
}

test "Raft: CLUSTER RESET of a leader that was handed leadership earlier" {
    start_multiple_servers 2 {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        raft_form_cluster 2 2
        set id1 [R 1 CLUSTER MYID]

        # Node 0 hands leadership to node 1, leaves and joins again.
        assert_equal OK [R 0 CLUSTER RESET]
        wait_for_condition 50 100 {
            [CI 1 cluster_raft_leader] eq $id1 &&
            [CI 1 cluster_size] == 1 &&
            [CI 1 cluster_known_nodes] == 1
        } else {
            fail "The other voter didn't take over"
        }
        assert_equal OK [R 1 CLUSTER MEET [srv 0 host] [srv 0 port]]
        wait_for_condition 50 100 {
            [CI 0 cluster_size] == 2 && [CI 1 cluster_size] == 2
        } else {
            fail "Node 0 didn't join again as a voter"
        }
        set id0 [R 0 CLUSTER MYID]

        # Node 1 still leads in the term it was handed. Node 0 isn't leaving
        # now, so node 1 hands leadership back.
        assert_equal OK [R 1 CLUSTER RESET]
        wait_for_condition 50 100 {
            [CI 0 cluster_raft_leader] eq $id0 &&
            [CI 0 cluster_size] == 1 &&
            [CI 0 cluster_known_nodes] == 1
        } else {
            fail "Node 0 didn't take over"
        }
    }
}

foreach n {2 3} {
    test "Raft: CLUSTER RESET of all $n voters at the same time" {
        start_multiple_servers $n {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
            raft_form_cluster $n $n
            set rds {}
            for {set i 0} {$i < $n} {incr i} {
                set rd [valkey_deferring_client [expr {-$i}]]
                $rd CLUSTER RESET
                lappend rds $rd
            }
            foreach rd $rds {
                assert_equal OK [$rd read]
                $rd close
            }
            # A node that was reset first may still know a node from its HELLO.
            for {set i 0} {$i < $n} {incr i} {
                wait_for_condition 50 100 {
                    [CI $i cluster_known_nodes] == 1
                } else {
                    fail "Node $i still knows another node"
                }
            }
        }
    }
}

test "Raft: CLUSTER RESET of the only voter is refused while it has other members" {
    start_multiple_servers 2 {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        raft_form_cluster 1 2
        assert_error "*only voter*" {R 0 CLUSTER RESET}
        assert_equal 2 [CI 0 cluster_known_nodes]
    }
}

foreach slots {0 16384} {
    test "Raft: CLUSTER RESET without a quorum fails if SOFT, and resets anyway if HARD ($slots slots)" {
        start_multiple_servers 3 {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
            raft_form_cluster 3 3
            set id2 [R 2 CLUSTER MYID]
            if {$slots} {
                assert_equal OK [R 2 CLUSTER ADDSLOTSRANGE 0 16383]
            }

            pause_process [srv 0 pid]
            pause_process [srv -1 pid]
            set rd [valkey_deferring_client -2]
            $rd CLUSTER RESET
            wait_for_blocked_clients_count 1 100 10 -2
            assert_error "*already in progress*" {R 2 CLUSTER RESET}
            assert_error "*TIMEOUT*CLUSTER RESET HARD*" {$rd read}
            $rd close
            assert_equal $id2 [R 2 CLUSTER MYID]
            assert_equal 3 [CI 2 cluster_known_nodes]
            assert_equal $slots [CI 2 cluster_slots_assigned]
            assert_equal none [s -2 paused_reason]
            assert_equal OK [R 2 CLUSTER RESET HARD]
            assert_not_equal $id2 [R 2 CLUSTER MYID]
            assert_equal 1 [CI 2 cluster_known_nodes]
            resume_process [srv 0 pid]
            resume_process [srv -1 pid]
        }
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

test "Raft: replica reconnects after its primary restarts on new ports" {
    set overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1500}
    start_multiple_servers 4 [list overrides $overrides] {
        raft_form_cluster 3 4
        continuous_slot_allocation 3 1
        R 3 config set cluster-replica-no-failover yes
        set primary_id [R 1 cluster myid]
        assert_equal OK [R 3 cluster replicate $primary_id]
        wait_for_sync [Rn 3]
        set old_port [srv -1 port]
        assert_equal $old_port [s -3 master_port]

        set nodes_conf [file join [lindex [R 1 config get dir] 1] [lindex [R 1 config get cluster-config-file] 1]]
        assert_equal OK [R 1 cluster saveconfig]
        catch {R 1 shutdown nosave}
        wait_for_condition 100 100 {
            [CI 3 cluster_state] eq "fail" && [s -3 master_link_status] eq "down"
        } else {
            fail "Replica did not see its primary go offline"
        }

        # Pause the other voters so the restarted primary can send HELLO before any NODE_INFO can commit.
        set paused_voters [list [srv 0 pid] [srv -2 pid]]
        foreach pid $paused_voters {
            pause_process $pid
        }

        start_server [list overrides [concat $overrides [list cluster-config-file $nodes_conf]]] {
            assert_equal $primary_id [R 0 cluster myid]
            set new_port [srv 0 port]
            set new_bus_port [expr {$new_port + 10000}]
            assert {$new_port != $old_port}
            wait_for_condition 100 100 {
                [string match "*direction from node $primary_id *" [R 4 cluster links]]
            } else {
                fail "Replica did not get HELLO from its primary"
            }
            # The replica only follows the committed address.
            assert_match "*:$old_port@*" [dict get [cluster_get_node_by_id 4 $primary_id] addr]
            assert_equal $old_port [s -4 master_port]
            assert_equal fail [CI 4 cluster_state]

            # An expired NODE_INFO is proposed again as soon as quorum returns.
            wait_for_log_messages 0 {"*Expiring stale proposal NODE_INFO*"} 0 100 100
            foreach pid $paused_voters {
                resume_process $pid
            }
            wait_for_condition 50 100 {
                [CI 4 cluster_state] eq "ok" &&
                [string match "*:$new_port@$new_bus_port" [dict get [cluster_get_node_by_id 4 $primary_id] addr]] &&
                [s -4 master_port] == $new_port && [s -4 master_link_status] eq "up"
            } else {
                fail "Cluster or replication did not recover after quorum returned"
            }
        }
    }
}

start_multiple_servers 2 {overrides {cluster-enabled yes cluster-protocol raft cluster-manual-failover-timeout 10000}} {
    test "Raft: reconnecting to a new primary port aborts manual failover" {
        raft_form_cluster 1 2
        assert_equal OK [R 0 cluster addslotsrange 0 16383]
        set primary_id [R 0 cluster myid]
        assert_equal OK [R 1 cluster replicate $primary_id]
        wait_for_sync [Rn 1]

        R 1 DEBUG PAUSE-CRON 1
        test_defer {R 1 DEBUG PAUSE-CRON 0}
        set failover_client [valkey_deferring_client -1]
        test_defer [list $failover_client close]
        $failover_client CLUSTER FAILOVER
        wait_for_log_messages -1 {"*Primary paused writes at offset*"} 0 100 20

        set old_port [srv 0 port]
        set bus_port [expr {$old_port + 10000}]
        set new_port [find_available_port $::baseport $::portcount]
        set port_config [expr {$::tls ? "tls-port" : "port"}]
        assert_equal $old_port [s -1 master_port]
        # Keep the bus address so the port change is propagated over the existing links.
        assert_equal OK [R 0 config set $port_config $new_port cluster-announce-bus-port $bus_port]
        wait_for_condition 100 100 {
            [string match "*:$new_port@$bus_port" [dict get [cluster_get_node_by_id 1 $primary_id] addr]]
        } else {
            fail "Replica did not receive the updated NODE_INFO"
        }
        wait_for_condition 100 100 {
            [s -1 master_port] == $new_port && [s -1 master_link_status] eq "up"
        } else {
            fail "Replica did not reconnect to its primary on port $new_port"
        }

        R 1 DEBUG PAUSE-CRON 0
        assert_error "*manual failover aborted*" {$failover_client read}
    } {} {needs:debug}
}

test "Raft: replica defers a primary port change while loading an RDB" {
    start_multiple_servers 2 {overrides {cluster-enabled yes cluster-protocol raft repl-diskless-sync-delay 0 rdbcompression no}} {
        raft_form_cluster 1 2
        assert_equal OK [R 0 cluster addslotsrange 0 16383]
        set primary_id [R 0 cluster myid]
        set old_port [srv 0 port]
        set bus_port [expr {$old_port + 10000}]
        set new_port [find_available_port $::baseport $::portcount]
        set port_config [expr {$::tls ? "tls-port" : "port"}]

        R 1 config set repl-diskless-load swapdb key-load-delay 10000 loading-process-events-interval-bytes 1024
        set value [string repeat A 2048]
        for {set i 0} {$i < 300} {incr i} {
            R 0 set key$i $value
        }
        assert_equal OK [R 1 cluster replicate $primary_id]
        wait_for_condition 100 20 {
            [s -1 loading] == 1
        } else {
            fail "Replica did not begin loading the primary's RDB"
        }

        assert_equal OK [R 0 config set $port_config $new_port cluster-announce-bus-port $bus_port]
        wait_for_condition 100 20 {
            [string match "*:$new_port@$bus_port" [dict get [cluster_get_node_by_id 1 $primary_id] addr]]
        } else {
            fail "Replica did not apply NODE_INFO during RDB loading"
        }
        assert_equal 1 [s -1 loading]
        assert_equal $old_port [s -1 master_port]

        wait_for_condition 100 100 {
            [s -1 master_port] == $new_port && [s -1 master_link_status] eq "up"
        } else {
            fail "Replica did not reconnect after RDB loading"
        }
    }
}

test "Raft: replica keeps its connection when a NODE_INFO batch ends with port zero" {
    start_multiple_servers 2 {overrides {cluster-enabled yes cluster-protocol raft}} {
        raft_form_cluster 1 2
        assert_equal OK [R 0 cluster addslotsrange 0 16383]
        set primary_id [R 0 cluster myid]
        assert_equal OK [R 1 cluster replicate $primary_id]
        wait_for_sync [Rn 1]

        set old_port [srv 0 port]
        set bus_port [expr {$old_port + 10000}]
        set new_port [find_available_port $::baseport $::portcount]
        set port_config [expr {$::tls ? "tls-port" : "port"}]
        R 0 MULTI
        R 0 CONFIG SET $port_config $new_port cluster-announce-bus-port $bus_port
        R 0 CONFIG SET $port_config 0
        assert_equal {OK OK} [R 0 EXEC]
        wait_for_condition 100 100 {
            [string match "*:0@$bus_port" [dict get [cluster_get_node_by_id 1 $primary_id] addr]]
        } else {
            fail "Replica did not apply the final port change"
        }
        assert_equal $old_port [s -1 master_port]
        assert_equal up [s -1 master_link_status]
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

# Setting cluster-replica-no-failover to yes after the failover was scheduled
# must hold it back, and setting it back to no must let it go ahead.
start_cluster 3 3 {tags {needs:debug} overrides {cluster-protocol raft}} {
    test "Raft: no-failover set after scheduling holds the failover back" {
        # Leave enough time to change the config before the failover fires.
        R 3 DEBUG cluster-failover-delay 3000
        wait_for_condition 1000 50 {
            [s -3 master_link_status] eq {up}
        } else {
            fail "Instance #3 master link status is not up"
        }

        set loglines [count_log_lines -3]
        pause_process [srv 0 pid]
        wait_for_log_messages -3 {"*scheduling failover in 3000 milliseconds*"} $loglines 1000 10
        R 3 CONFIG SET cluster-replica-no-failover yes

        # Wait past the scheduled time.
        after 4000
        assert_equal {slave} [s -3 role]

        R 3 CONFIG SET cluster-replica-no-failover no
        wait_for_condition 1000 50 {
            [s -3 role] eq {master}
        } else {
            fail "Instance #3 did not fail over after no-failover was turned off"
        }

        resume_process [srv 0 pid]
    }
} ;# start_cluster

# Setting cluster-replica-no-failover to no after our primary has failed must
# let the failover go ahead, as when it is turned off after scheduling.
start_cluster 3 3 {overrides {cluster-protocol raft}} {
    test "Raft: no-failover turned off after the primary failed lets the failover go ahead" {
        set R0_nodeid [R 0 CLUSTER MYID]
        R 3 CONFIG SET cluster-replica-no-failover yes
        wait_for_condition 1000 50 {
            [s -3 master_link_status] eq {up}
        } else {
            fail "Instance #3 master link status is not up"
        }

        set expected_failed 0
        foreach range [R 3 CLUSTER SLOTS] {
            lassign $range first last primary
            if {[lindex $primary 2] eq $R0_nodeid} {
                incr expected_failed [expr {$last - $first + 1}]
            }
        }
        assert {$expected_failed > 0}

        pause_process [srv 0 pid]
        wait_for_condition 1000 50 {
            [cluster_has_flag [cluster_get_node_by_id 3 $R0_nodeid] fail]
        } else {
            fail "Instance #3 doesn't see R0 as failed"
        }

        set info [R 3 CLUSTER INFO]
        assert_equal 16384 [getInfoProperty $info cluster_slots_assigned]
        assert_equal $expected_failed [getInfoProperty $info cluster_slots_fail]
        assert_equal [expr {16384 - $expected_failed}] [getInfoProperty $info cluster_slots_ok]
        assert_equal 0 [getInfoProperty $info cluster_slots_pfail]

        # Wait past the time an immediate failover would have fired.
        after 2000
        assert_equal {slave} [s -3 role]

        R 3 CONFIG SET cluster-replica-no-failover no
        wait_for_condition 1000 50 {
            [s -3 role] eq {master}
        } else {
            fail "Instance #3 did not fail over after no-failover was turned off"
        }

        wait_for_condition 1000 50 {
            [CI 3 cluster_slots_ok] == 16384 && [CI 3 cluster_slots_fail] == 0
        } else {
            fail "Instance #3 did not report all slots as healthy after failover"
        }

        resume_process [srv 0 pid]
    }
} ;# start_cluster

# A failover scheduled for our old primary must not fire for a new primary.
# When we move to a primary that has already failed, a new failover must be
# scheduled with the offset and rank we have in the new shard.
start_cluster 5 5 {tags {needs:debug} overrides {cluster-protocol raft}} {
    test "Raft: moving to a failed primary schedules a new failover" {
        set R1_nodeid [R 1 CLUSTER MYID]
        # Keep the shard of R1 down, so that R5 is the only one to fail over.
        R 6 CONFIG SET cluster-replica-no-failover yes
        R 5 DEBUG cluster-failover-delay 5000
        wait_for_condition 1000 50 {
            [s -5 master_link_status] eq {up}
        } else {
            fail "Instance #5 master link status is not up"
        }

        pause_process [srv -1 pid]
        wait_for_condition 1000 50 {
            [cluster_has_flag [cluster_get_node_by_id 5 $R1_nodeid] fail]
        } else {
            fail "Instance #5 doesn't see R1 as failed"
        }

        set loglines [count_log_lines -5]
        pause_process [srv 0 pid]
        wait_for_log_messages -5 {"*scheduling failover in 5000 milliseconds*"} $loglines 1000 10

        # Move R5 to the failed R1 while the failover for R0 is pending.
        set loglines [count_log_lines -5]
        R 5 CLUSTER REPLICATE $R1_nodeid
        wait_for_log_messages -5 [list "*Primary $R1_nodeid failed, scheduling failover*offset 0*"] $loglines 1000 10

        resume_process [srv 0 pid]
        resume_process [srv -1 pid]
    }
} ;# start_cluster


test "Raft: CLUSTER RESET of a primary hands its slots over to a replica first" {
    start_multiple_servers 4 {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        raft_form_cluster 3 4
        set id1 [R 1 CLUSTER MYID]
        set id3 [R 3 CLUSTER MYID]
        assert_equal OK [R 3 CLUSTER ADDSLOTSRANGE 0 16383]
        assert_equal OK [R 1 CLUSTER REPLICATE $id3]
        wait_for_condition 50 100 {[s -1 master_link_status] eq "up"} else {fail "Replica didn't sync"}
        wait_for_cluster_state ok

        # The replica has just sent its periodic ack of a write. The reset
        # doesn't wait a second for the next one.
        R 3 CONFIG SET cluster-manual-failover-timeout 500
        assert_equal OK [R 3 SET foo bar]
        assert_equal 1 [R 3 DEL foo]
        wait_for_condition 200 10 {
            [regexp {offset=(\d+)} [s -3 slave0] -> ack] && $ack == [s -3 master_repl_offset]
        } else {
            fail "The replica didn't ack the write"
        }
        assert_equal OK [R 3 CLUSTER RESET]
        foreach i {0 1 2} {
            wait_for_condition 50 100 {
                [CI $i cluster_known_nodes] == 3 &&
                [dict get [cluster_get_node_by_id $i $id1] slots] eq {0-16383}
            } else {
                fail "Node $i doesn't have the slots on the replica: [R $i CLUSTER NODES]"
            }
        }
        assert_equal OK [R 1 SET foo bar]
    }
}

test "Raft: CLUSTER RESET of a primary without replicas unassigns its slots first" {
    start_multiple_servers 4 {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        raft_form_cluster 3 4
        assert_equal OK [R 3 CLUSTER ADDSLOTSRANGE 0 100]

        assert_equal OK [R 3 CLUSTER RESET]
        foreach i {0 1 2} {
            wait_for_condition 50 100 {
                [CI $i cluster_known_nodes] == 3 &&
                [CI $i cluster_slots_assigned] == 0
            } else {
                fail "Node $i still has the slots: [R $i CLUSTER NODES]"
            }
        }
    }
}

test "Raft: CLUSTER RESET of a primary fails if no replica catches up, and resets anyway if HARD" {
    start_multiple_servers 4 {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        raft_form_cluster 3 4
        set id3 [R 3 CLUSTER MYID]
        assert_equal OK [R 3 CLUSTER ADDSLOTSRANGE 0 16383]
        assert_equal OK [R 1 CLUSTER REPLICATE $id3]
        wait_for_condition 50 100 {[s -1 master_link_status] eq "up"} else {fail "Replica didn't sync"}
        R 3 CONFIG SET cluster-manual-failover-timeout 1000

        # The replica has acked everything. It must still answer the reset.
        wait_for_condition 200 10 {
            [regexp {offset=(\d+)} [s -3 slave0] -> ack] && $ack == [s -3 master_repl_offset]
        } else {
            fail "The replica didn't ack everything"
        }
        pause_process [srv -1 pid]
        assert_error "*No replica caught up*" {R 3 CLUSTER RESET}

        # It's still the primary, and takes writes again
        assert_equal 4 [CI 0 cluster_known_nodes]
        assert_equal 16384 [CI 3 cluster_slots_assigned]
        assert_equal OK [R 3 SET foo bar]
        assert_equal 1 [R 3 DEL foo]

        # A hard reset goes on without a replica.
        assert_equal OK [R 3 CLUSTER RESET HARD]
        assert_not_equal $id3 [R 3 CLUSTER MYID]
        assert_equal 1 [CI 3 cluster_known_nodes]
        resume_process [srv -1 pid]
    }
}

test "Raft: CLUSTER RESET of the leader as a primary hands over, then leaves" {
    start_multiple_servers 3 {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        raft_form_cluster 3 3
        set id0 [R 0 CLUSTER MYID]
        set id1 [R 1 CLUSTER MYID]
        assert_equal $id0 [CI 0 cluster_raft_leader]
        assert_equal OK [R 0 CLUSTER ADDSLOTSRANGE 0 16383]
        assert_equal OK [R 1 CLUSTER REPLICATE $id0]
        wait_for_condition 50 100 {[s -1 master_link_status] eq "up"} else {fail "Replica didn't sync"}

        assert_equal OK [R 0 CLUSTER RESET]
        foreach i {1 2} {
            wait_for_condition 50 100 {
                [CI $i cluster_known_nodes] == 2 &&
                [dict get [cluster_get_node_by_id $i $id1] slots] eq {0-16383} &&
                [CI $i cluster_raft_leader] ne "" &&
                [CI $i cluster_raft_leader] ne $id0
            } else {
                fail "Node $i: [R $i CLUSTER NODES]"
            }
        }
        assert_equal OK [R 1 SET foo bar]
    }
}

test "Raft: CLUSTER RESET waits for a busy script to end" {
    start_multiple_servers 3 {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 10000}} {
        raft_form_cluster 3 3
        assert_equal OK [R 0 CLUSTER ADDSLOTSRANGE 0 16383]
        assert_equal OK [R 2 CLUSTER REPLICATE [R 0 CLUSTER MYID]]
        wait_for_condition 50 100 {[s -2 master_link_status] eq "up"} else {fail "Replica didn't sync"}
        wait_for_cluster_state ok
        assert_equal OK [R 0 SET foo bar]
        wait_for_condition 50 100 {[R 2 DBSIZE] == 1} else {fail "The key didn't reach the replica"}
        R 2 CONFIG SET busy-reply-threshold 100

        # The leader is stalled, so the replica's removal is committed while
        # the script runs. The reset flushes a replica.
        set rd [valkey_deferring_client -2]
        set script [valkey_deferring_client -2]
        set loglines [count_log_lines -2]
        pause_process [srv 0 pid]
        $rd CLUSTER RESET
        $script EVAL {
            local t0 = tonumber(redis.call('TIME')[1])
            while tonumber(redis.call('TIME')[1]) - t0 < 3 do end
            redis.log(redis.LOG_WARNING, 'Keys at the end of the script: ' .. redis.call('DBSIZE'))
        } 0
        after 1000
        resume_process [srv 0 pid]
        wait_for_log_messages -2 {"*Keys at the end of the script: 1*"} $loglines 50 100
        assert_equal OK [$rd read]
        assert_equal 0 [R 2 DBSIZE]
        $rd close
        $script close
    }
}

} ;# tags
