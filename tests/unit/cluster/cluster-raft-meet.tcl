# Test CLUSTER MEET scenarios for the Raft cluster protocol.

source tests/support/cluster_raft.tcl

tags {external:skip cluster singledb} {

start_multiple_servers 2 {overrides {cluster-enabled yes cluster-protocol raft}} {
    test "Raft MEET: two singletons" {
        set r0 [srv 0 client]

        $r0 CLUSTER MEET [srv -1 host] [srv -1 port]
        wait_for_cluster_size 2
        wait_for_raft_cluster_size 1
        wait_for_condition 50 100 {[CI 1 cluster_raft_role] eq "learner"} else {fail "R1 did not join as a learner"}
        raft_wait_for_same_cluster_id {0 1}
    }
}

start_multiple_servers 5 {overrides {cluster-enabled yes cluster-protocol raft}} {
    test "Raft MEET: star formation - first node meets each node" {
        set r0 [srv 0 client]

        for {set i 1} {$i < 5} {incr i} {
            $r0 CLUSTER MEET [srv -$i host] [srv -$i port]
        }
        wait_for_raft_cluster_size 5
        raft_wait_for_same_cluster_id {0 1 2 3 4}
    }
}

start_multiple_servers 5 {overrides {cluster-enabled yes cluster-protocol raft}} {
    test "Raft MEET: reverse star formation - each node meets the first node" {
        for {set i 1} {$i < 5} {incr i} {
            [srv -$i client] CLUSTER MEET [srv 0 host] [srv 0 port]
        }
        wait_for_raft_cluster_size 5
        raft_wait_for_same_cluster_id {0 1 2 3 4}
    }
}

start_multiple_servers 5 {overrides {cluster-enabled yes cluster-protocol raft}} {
    test "Raft MEET: chain formation - each node meets the next" {
        set r0 [srv 0 client]

        for {set i 0} {$i < 4} {incr i} {
            [srv -$i client] CLUSTER MEET [srv -[expr {$i+1}] host] [srv -[expr {$i+1}] port]
        }
        wait_for_raft_cluster_size 5
        raft_wait_for_same_cluster_id {0 1 2 3 4}
    }
}

start_multiple_servers 2 {overrides {cluster-enabled yes cluster-protocol raft}} {
    test "Raft MEET: addslots after meet" {
        set r0 [srv 0 client]

        $r0 CLUSTER MEET [srv -1 host] [srv -1 port]
        wait_for_cluster_size 2

        $r0 CLUSTER ADDSLOTSRANGE 0 16383

        wait_for_condition 50 100 {
            [CI 0 cluster_slots_assigned] == 16384 &&
            [CI 1 cluster_slots_assigned] == 16384
        } else {
            fail "Slots: [CI 0 cluster_slots_assigned] [CI 1 cluster_slots_assigned]"
        }

        assert_equal ok [CI 0 cluster_state]
        assert_equal ok [CI 1 cluster_state]
    }
}

start_multiple_servers 2 {overrides {cluster-enabled yes cluster-protocol raft}} {
    test "Raft MEET: both nodes see each other as primary" {
        set r0 [srv 0 client]
        set r1 [srv -1 client]
        set r0_id [$r0 CLUSTER MYID]
        set r1_id [$r1 CLUSTER MYID]

        # r0 adds r1 through its own MEET handshake, and r1 adds r0 from the
        # incoming HELLO. Both ways must end with the master flag.
        $r0 CLUSTER MEET [srv -1 host] [srv -1 port]
        wait_for_cluster_size 2

        wait_for_condition 50 100 {
            [cluster_has_flag [cluster_get_node_by_id 0 $r1_id] master] &&
            [cluster_has_flag [cluster_get_node_by_id 1 $r0_id] master]
        } else {
            fail "Missing master flag: [cluster_get_node_by_id 0 $r1_id] / [cluster_get_node_by_id 1 $r0_id]"
        }
    }
}

foreach reset_both {no yes} {
    start_multiple_servers 2 {overrides {cluster-enabled yes cluster-protocol raft}} {
        test "Raft MEET: a node can join a reset node (reset both: $reset_both)" {
            set r0 [srv 0 client]
            set r1 [srv -1 client]

            $r0 CLUSTER RESET
            if {$reset_both} {$r1 CLUSTER RESET}
            $r0 CLUSTER MEET [srv -1 host] [srv -1 port]
            wait_for_cluster_size 2
            raft_wait_for_same_cluster_id {0 1}

            # The saved term must be valid, so that the node can start again.
            restart_server 0 true false
            assert_equal 2 [CI 0 cluster_known_nodes]
            assert_equal 1 [CI 0 cluster_size]
            raft_wait_for_same_cluster_id {0 1}
        }
    }
}

start_multiple_servers 3 {overrides {cluster-enabled yes cluster-protocol raft}} {
    test "Raft MEET: a member that is reset can join its cluster again" {
        R 0 CLUSTER MEET [srv -1 host] [srv -1 port]
        R 0 CLUSTER MEET [srv -2 host] [srv -2 port]
        wait_for_raft_cluster_size 3
        set cid [CI 0 cluster_raft_cluster_id]
        set old_id [R 2 CLUSTER MYID]

        # A soft reset also changes the node ID, so the node is a new node in
        # a new cluster. A MEET adds it again as a new member.
        R 2 CLUSTER RESET SOFT
        assert_not_equal $old_id [R 2 CLUSTER MYID]
        assert {[CI 2 cluster_raft_cluster_id] ne $cid}
        R 0 CLUSTER MEET [srv -2 host] [srv -2 port]
        raft_wait_for_same_cluster_id {0 1 2}
        assert_equal $cid [CI 2 cluster_raft_cluster_id]
    }
}

start_multiple_servers 3 {overrides {cluster-enabled yes cluster-protocol raft}} {
    test "Raft MEET: a member that is removed can join its cluster again after a soft reset" {
        R 0 CLUSTER MEET [srv -1 host] [srv -1 port]
        R 0 CLUSTER MEET [srv -2 host] [srv -2 port]
        wait_for_raft_cluster_size 3
        R 0 CLUSTER ADDSLOTSRANGE 0 100

        # Node 2 has no voters once it applies its own NODE_FORGET. Don't check
        # cluster_known_nodes, on either side: a node that reconnects around
        # then is known again until it's reaped.
        R 0 CLUSTER FORGET [R 2 CLUSTER MYID]
        wait_for_condition 50 100 {
            [CI 2 cluster_size] == 0
        } else {
            fail "Node 2 wasn't removed"
        }

        # The node joins as a new node. It must get its peers and slots.
        R 2 CLUSTER RESET SOFT
        R 2 CLUSTER MEET [srv 0 host] [srv 0 port]
        wait_for_condition 50 100 {
            [CI 2 cluster_known_nodes] == 3 &&
            [CI 2 cluster_size] == [CI 0 cluster_size] &&
            [CI 2 cluster_slots_assigned] == 101
        } else {
            fail "Node 2 has [CI 2 cluster_known_nodes] nodes, [CI 2 cluster_size] voters and\
                  [CI 2 cluster_slots_assigned] slots, the leader [CI 0 cluster_size] voters"
        }
        raft_wait_for_same_cluster_id {0 1 2}
    }
}

start_multiple_servers 4 {overrides {cluster-enabled yes cluster-protocol raft}} {
    test "Raft MEET: merging two clusters is rejected" {
        # Form two separate 2-node clusters.
        [srv 0 client] CLUSTER MEET [srv -1 host] [srv -1 port]
        [srv -2 client] CLUSTER MEET [srv -3 host] [srv -3 port]

        wait_for_condition 50 100 {
            [CI 1 cluster_raft_role] eq "learner" && [CI 3 cluster_raft_role] eq "learner"
        } else {fail "The two pairs did not finish joining"}
        raft_wait_for_same_cluster_id {0 1}
        raft_wait_for_same_cluster_id {2 3}
        assert_not_equal [CI 0 cluster_raft_cluster_id] [CI 2 cluster_raft_cluster_id]

        # Attempting to merge them should fail.
        catch {[srv 0 client] CLUSTER MEET [srv -2 host] [srv -2 port]} err
        assert_match "ERR Cannot merge*" $err
        raft_wait_for_same_cluster_id {0 1}
        raft_wait_for_same_cluster_id {2 3}
    }
}

start_multiple_servers 1 {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
    test "Raft MEET: all clients get an error if no node answers" {
        set port [find_available_port $::baseport $::portcount]
        set clients {}
        for {set i 0} {$i < 2} {incr i} {
            set rd [valkey_deferring_client]
            $rd CLUSTER MEET 127.0.0.1 $port
            lappend clients $rd
        }
        # A node that MEETs itself doesn't get an answer either.
        set rd [valkey_deferring_client]
        $rd CLUSTER MEET [srv 0 host] [srv 0 port]
        lappend clients $rd

        wait_for_blocked_clients_count 0 100 100
        foreach rd $clients {
            assert_error "ERR No answer from the node" {$rd read}
            $rd close
        }
        assert_equal leader [CI 0 cluster_raft_role]
    }
}

start_multiple_servers 2 {overrides {cluster-enabled yes cluster-protocol raft}} {
    test "Raft MEET: all clients that MEET the same node get an answer" {
        # The node only answers once all clients wait for it.
        pause_process [srv -1 pid]
        set clients {}
        for {set i 0} {$i < 3} {incr i} {
            set rd [valkey_deferring_client]
            $rd CLUSTER MEET [srv -1 host] [srv -1 port]
            lappend clients $rd
        }
        wait_for_blocked_clients_count 3
        resume_process [srv -1 pid]
        foreach rd $clients {
            assert_equal OK [$rd read]
            $rd close
        }
        raft_wait_for_same_cluster_id {0 1}
    }
}

start_multiple_servers 3 {overrides {cluster-enabled yes cluster-protocol raft}} {
    test "Raft MEET: MEET between members of the same cluster returns OK" {
        R 0 CLUSTER MEET [srv -1 host] [srv -1 port]
        R 0 CLUSTER MEET [srv -2 host] [srv -2 port]
        wait_for_cluster_size 3
        raft_wait_for_same_cluster_id {0 1 2}

        # To and from the leader, and between two other members.
        foreach {from to} {0 1  1 0  1 2} {
            assert_equal OK [R $from CLUSTER MEET [srv -$to host] [srv -$to port]]
        }
        wait_for_cluster_size 3
    }
}

start_multiple_servers 2 {overrides {cluster-enabled yes cluster-protocol raft}} {
    test "Raft MEET: the client gets an answer if the node announces another address" {
        # Nobody has to connect to this address. The MEET is answered on the
        # link that it was sent on.
        R 1 CONFIG SET cluster-announce-ip 127.0.0.2
        set rd [valkey_deferring_client]
        $rd CLUSTER MEET [srv -1 host] [srv -1 port]
        assert_equal OK [$rd read]
        $rd close
    }
}

} ;# tags
