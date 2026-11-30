# Test PUBLISH propagation across the cluster.

start_cluster 5 5 {tags {external:skip cluster}} {

proc test_cluster_publish {instance instances} {
    # Subscribe all the instances but the one we use to send.
    for {set j 0} {$j < $instances} {incr j} {
        if {$j != $instance} {
            R $j deferred 1
            R $j subscribe testchannel
            R $j read; # Read the subscribe reply
        }
    }

    set data [randomValue]
    R $instance PUBLISH testchannel $data

    # Read the message back from all the nodes.
    for {set j 0} {$j < $instances} {incr j} {
        if {$j != $instance} {
            set msg [R $j read]
            assert {$data eq [lindex $msg 2]}
            R $j unsubscribe testchannel
            R $j read; # Read the unsubscribe reply
            R $j deferred 0
        }
    }
}

test "Test publishing to master" {
    test_cluster_publish 0 10
}

test "Test publishing to slave" {
    test_cluster_publish 5 10
}
} ;# start_cluster

start_cluster 3 0 {tags {external:skip cluster}} {
    test "Test cluster info stats for publish" {
        R 0 CONFIG RESETSTAT
        R 1 CONFIG RESETSTAT
        R 2 CONFIG RESETSTAT

        R 0 PUBLISH hello world
        assert_equal 2 [CI 0 cluster_stats_messages_publish_sent]
        wait_for_condition 50 100 {
            [CI 1 cluster_stats_messages_publish_received] eq 1 &&
            [CI 2 cluster_stats_messages_publish_received] eq 1 &&
            [CI 1 cluster_stats_pubsub_bytes_received] > 0 &&
            [CI 2 cluster_stats_pubsub_bytes_received] > 0
        } else {
            fail "node 2 or node 3 didn't receive clusterbus publish packet"
        }

        set sender_pubsub_bytes [CI 0 cluster_stats_pubsub_bytes_sent]
        set receiver_pubsub_bytes [expr {[CI 1 cluster_stats_pubsub_bytes_received] + [CI 2 cluster_stats_pubsub_bytes_received]}]
        assert_morethan $sender_pubsub_bytes 0
        assert_equal $sender_pubsub_bytes $receiver_pubsub_bytes
    }
}

start_cluster 3 3 {tags {external:skip cluster}} {
    test "SPUBLISH is only sent to nodes in the same shard" {
        for {set j 0} {$j < 6} {incr j} {
            R $j CONFIG RESETSTAT
        }

        # Slot 866 is served by node 0.
        R 0 SPUBLISH hello world
        set sent [CI 0 cluster_stats_pubsub_bytes_sent]
        assert_morethan $sent 0

        set shard [R 0 CLUSTER MYSHARDID]
        for {set j 1} {$j < 6} {incr j} {
            if {[R $j CLUSTER MYSHARDID] eq $shard} {
                wait_for_condition 50 100 {
                    [CI $j cluster_stats_pubsub_bytes_received] == $sent
                } else {
                    fail "node $j in the same shard didn't receive the SPUBLISH"
                }
            } else {
                assert_equal 0 [CI $j cluster_stats_pubsub_bytes_received]
            }
        }
    }
}

start_cluster 2 0 {tags {external:skip cluster}} {
    test "PUBLISH larger than the cluster bus packet cap reaches other nodes" {
        set rd [valkey_deferring_client -1]
        subscribe $rd {bigchannel}

        set data [string repeat x [expr {20 * 1024 * 1024}]]
        R 0 PUBLISH bigchannel $data
        wait_for_condition 100 100 {
            [CI 1 cluster_stats_messages_publish_received] eq 1
        } else {
            fail "node 1 didn't receive the clusterbus publish packet"
        }
        assert_equal [string length $data] [string length [lindex [$rd read] 2]]
        $rd close
    }
}
