# Check cluster info stats

start_cluster 2 0 {tags {external:skip cluster}} {

test "Cluster should start ok" {
    wait_for_cluster_state ok
}

set primary1 [srv 0 "client"]
set primary2 [srv -1 "client"]

proc cmdstat {instance cmd} {
    return [cmdrstat $cmd $instance]
}

proc errorstat {instance cmd} {
    return [errorrstat $cmd $instance]
}

test "errorstats: rejected call due to MOVED Redirection" {
    $primary1 config resetstat
    $primary2 config resetstat
    assert_match {} [errorstat $primary1 MOVED]
    assert_match {} [errorstat $primary2 MOVED]
    # we know that one will have a MOVED reply and one will succeed
    catch {$primary1 set key b} replyP1
    catch {$primary2 set key b} replyP2
    # sort servers so we know which one failed
    if {$replyP1 eq {OK}} {
        assert_match {MOVED*} $replyP2
        set pok $primary1
        set perr $primary2
    } else {
        assert_match {MOVED*} $replyP1
        set pok $primary2
        set perr $primary1
    }
    assert_match {} [errorstat $pok MOVED]
    assert_match {*count=1*} [errorstat $perr MOVED]
    assert_match {*calls=0,*,rejected_calls=1,failed_calls=0} [cmdstat $perr set]
}

} ;# start_cluster

start_cluster 3 0 {tags {external:skip cluster} overrides {cluster-node-timeout 1000}} {
    test "cluster bus byte stats move on a healthy cluster" {
        wait_for_condition 1000 50 {
            [CI 0 cluster_stats_bytes_sent] >= 1 &&
            [CI 0 cluster_stats_bytes_received] >= 1
        } else {
            fail "R 0 cluster bus byte stats are not as expected"
        }
    } {} {cluster-raft:skip}

    test "Cluster info reports established links counters" {
        # After the cluster is up, both peers must have (re)established
        # their links with each other: each node accepts one inbound link
        # and initiates one outbound link.
        wait_for_condition 1000 50 {
            [CI 0 total_cluster_links_established_inbound] >= 2 &&
            [CI 0 total_cluster_links_established_outbound] >= 2 &&
            [CI 1 total_cluster_links_established_inbound] >= 2 &&
            [CI 1 total_cluster_links_established_outbound] >= 2 &&
            [CI 2 total_cluster_links_established_inbound] >= 2 &&
            [CI 2 total_cluster_links_established_outbound] >= 2
        } else {
            fail "Cluster established links counters are not as expected"
        }
    } {} {cluster-raft:skip}

    test "fail reason changed" {
        # Wait for NODE_FAIL in Raft even if the election briefly lost quorum.
        set lines1 [count_log_lines -1]
        set lines2 [count_log_lines -2]
        pause_process [srv 0 pid]
        set uncovered {"*At least one hash slot is not served by any available node*"}
        wait_for_log_messages -1 $uncovered $lines1 1000 50
        wait_for_log_messages -2 $uncovered $lines2 1000 50
        assert_equal fail [CI 1 cluster_state]
        assert_equal fail [CI 2 cluster_state]

        # Losing another primary changes the failure reason to minority partition.
        set lines2 [count_log_lines -2]
        pause_process [srv -1 pid]
        wait_for_log_messages -2 {"*minority partition*"} $lines2 1000 50

        resume_process [srv 0 pid]
        resume_process [srv -1 pid]
        wait_for_cluster_state ok
    }

    test "CONFIG RESETSTAT resets cluster related stats" {
        R 0 config set cluster-link-sendbuf-limit 1
        wait_for_condition 1000 10 {
            [CI 0 cluster_stats_messages_sent] >= 1 &&
            [CI 0 cluster_stats_messages_received] >= 1 &&
            [CI 0 cluster_stats_bytes_sent] >= 1 &&
            [CI 0 cluster_stats_bytes_received] >= 1 &&
            [CI 0 total_cluster_links_buffer_limit_exceeded] >= 1 &&
            [CI 0 total_cluster_links_established_inbound] >= 1 &&
            [CI 0 total_cluster_links_established_outbound] >= 1
        } else {
            fail "R 0 related info fields are not as expected"
        }

        R 0 multi
        R 0 config resetstat
        R 0 cluster info
        set info [lindex [R 0 exec] 1]
        
        assert_equal [getInfoProperty $info cluster_stats_messages_sent] 0
        assert_equal [getInfoProperty $info cluster_stats_messages_received] 0
        assert_equal [getInfoProperty $info cluster_stats_bytes_sent] 0
        assert_equal [getInfoProperty $info cluster_stats_bytes_received] 0
        assert_equal [getInfoProperty $info cluster_stats_pubsub_bytes_sent] 0
        assert_equal [getInfoProperty $info cluster_stats_pubsub_bytes_received] 0
        assert_equal [getInfoProperty $info cluster_stats_module_bytes_sent] 0
        assert_equal [getInfoProperty $info cluster_stats_module_bytes_received] 0
        assert_equal [getInfoProperty $info total_cluster_links_buffer_limit_exceeded] 0
        assert_equal [getInfoProperty $info total_cluster_links_established_inbound] 0
        assert_equal [getInfoProperty $info total_cluster_links_established_outbound] 0

        R 0 config set cluster-link-sendbuf-limit 0
    } {OK} {cluster-raft:skip}
}

start_cluster 3 0 {tags {external:skip cluster cluster-raft:skip} overrides {cluster-node-timeout 1000}} {
    # Kill two primaries to observe partial failure on the remaining one.
    pause_process [srv 0 pid]
    pause_process [srv -1 pid]

    test "count - node partial failure" {
        wait_for_condition 500 10 {
            [CI 2 cluster_nodes_pfail] eq 2 &&
            [CI 2 cluster_nodes_fail] eq 0 &&
            [CI 2 cluster_voting_nodes_pfail] eq 2 &&
            [CI 2 cluster_voting_nodes_fail] eq 0
        } else {
            puts [R 2 CLUSTER INFO]
            fail "Node 0/1 never timed out"
        }
    }

    # Enable one more primary to reach quorum about node 0 failure
    resume_process [srv -1 pid]

    test "count - node complete failure" {
        # After reaching quorum about failure,
        # node 0 should be marked as FAIL across all nodes in the cluster
        wait_for_condition 100 100 {
            [CI 1 cluster_nodes_fail] eq 1 &&
            [CI 2 cluster_nodes_fail] eq 1 &&
            [CI 1 cluster_nodes_pfail] eq 0 &&
            [CI 2 cluster_nodes_pfail] eq 0 &&
            [CI 1 cluster_voting_nodes_fail] eq 1 &&
            [CI 2 cluster_voting_nodes_fail] eq 1

        } else {
            fail "Node 0 never completely failed"
        }
    }
}
