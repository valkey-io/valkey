# Test that outbound reconnect backoff to a dead peer grows and caps.

tags {external:skip cluster singledb} {

proc outbound_retry_delay {client node_id} {
    return [$client debug cluster-link-retry-delay $node_id]
}

start_multiple_servers 3 {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
    test "Raft: outbound reconnect backoff grows and caps while a peer stays down, then resets on recovery" {
        set r0 [srv 0 client]
        set r2 [srv -2 client]

        $r0 CLUSTER MEET [srv -1 host] [srv -1 port]
        $r0 CLUSTER MEET [srv -2 host] [srv -2 port]
        wait_for_raft_cluster_size 3

        set node2_id [$r2 CLUSTER MYID]
        assert_equal 0 [outbound_retry_delay $r0 $node2_id]
        assert_error "*Unknown node*" {$r0 debug cluster-link-retry-delay nonexistent-node-id}

        exec kill -9 [srv -2 pid]

        wait_for_condition 100 100 {
            [outbound_retry_delay $r0 $node2_id] >= 1000
        } else {
            fail "outbound backoff for the dead peer never reached the cap"
        }
        after 2000
        assert_equal 1000 [outbound_retry_delay $r0 $node2_id]

        set established [CI 0 total_cluster_links_established_outbound]
        restart_server -2 true false
        wait_for_condition 100 50 {
            [CI 0 total_cluster_links_established_outbound] > $established
        } else {
            fail "node 0 did not reconnect to the restarted peer"
        }
        wait_for_raft_cluster_size 3
        wait_for_condition 100 50 {
            [outbound_retry_delay $r0 $node2_id] == 0
        } else {
            fail "outbound backoff did not reset after the peer came back"
        }

        # A fresh disconnect must back off from the default again, not resume
        # from the capped value the previous outage left behind.
        exec kill -9 [srv -2 pid]
        wait_for_condition 100 10 {
            [set delay [outbound_retry_delay $r0 $node2_id]] > 0
        } else {
            fail "outbound backoff did not start growing after the second kill"
        }
        assert {$delay < 500}

        restart_server -2 true false
        wait_for_raft_cluster_size 3
    }
}

}
