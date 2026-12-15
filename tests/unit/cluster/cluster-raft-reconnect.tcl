# Test that outbound reconnect attempts to a dead peer are throttled instead
# of retried on every cron tick, and recover once the peer is back.

tags {external:skip cluster singledb} {

start_multiple_servers 3 {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 4000}} {
    test "Raft: outbound reconnect to a dead peer is throttled, and recovers once the peer is back" {
        set r0 [srv 0 client]

        $r0 CLUSTER MEET [srv -1 host] [srv -1 port]
        $r0 CLUSTER MEET [srv -2 host] [srv -2 port]
        wait_for_raft_cluster_size 3

        exec kill -9 [srv -2 pid]

        set before [count_log_message 0 "Connection with Node"]
        after 2000
        set attempts [expr {[count_log_message 0 "Connection with Node"] - $before}]

        # Backoff is cluster-node-timeout/20 = 200ms here, so 2 seconds should
        # yield roughly 10 attempts. Without it, cron retries every 100ms
        # (CLUSTER_CRON_PERIOD_MS), i.e. roughly 20. Leave generous slack for
        # scheduling jitter while still catching a regression to unthrottled
        # retries.
        assert {$attempts > 0}
        assert {$attempts < 15}

        set established [CI 0 total_cluster_links_established_outbound]
        restart_server -2 true false
        wait_for_condition 100 50 {
            [CI 0 total_cluster_links_established_outbound] > $established
        } else {
            fail "node 0 did not reconnect to the restarted peer"
        }
        wait_for_raft_cluster_size 3
    }
}

}
