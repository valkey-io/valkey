# Check cluster info stats

proc cluster_has_no_failure_state {} {
    set node_count [llength $::servers]
    for {set i 0} {$i < $node_count} {incr i} {
        set info [R $i cluster info]
        if {[getInfoProperty $info cluster_nodes_pfail] != 0 || [getInfoProperty $info cluster_nodes_fail] != 0} {
            return 0
        }
        for {set j 0} {$j < $node_count} {incr j} {
            if {$i == $j} continue
            if {[R $i cluster count-failure-reports [R $j cluster myid]] != 0} {
                return 0
            }
        }
    }
    return 1
}

# On a slow host a node can be flagged as PFAIL during the cluster setup or by
# an earlier test. Wait until no failure flags or failure reports are left, else
# a stale report counts towards the quorum and a node is marked as FAIL too early.
proc wait_for_no_failure_state {} {
    wait_for_condition 1000 50 {
        [cluster_has_no_failure_state]
    } else {
        for {set i 0} {$i < [llength $::servers]} {incr i} {
            puts "R $i cluster nodes:\n[R $i cluster nodes]"
        }
        fail "Cluster still has failure flags or failure reports"
    }
}

# Make node "idx" drop all cluster bus messages, and return 1 if the cluster had
# no failure state and node "idx" still has none. A gossip message that the node
# did not read yet can add a failure report after cluster_has_no_failure_state,
# so the node is checked again after the filter is set. The check must be fast:
# the node does not wait for a report to expire, because it marks the other
# nodes as PFAIL once the node timeout passes. On failure, the filter is off.
proc isolate_node_without_failure_state {idx} {
    R $idx DEBUG DROP-CLUSTER-PACKET-FILTER -1
    if {![cluster_has_no_failure_state]} {
        return 0
    }
    R $idx DEBUG DROP-CLUSTER-PACKET-FILTER -2
    # With the filter on, reports can only expire and FAIL flags can only be
    # set. So read the reports first: once they are 0, no new FAIL can follow.
    set clean 1
    for {set j 0} {$clean && $j < [llength $::servers]} {incr j} {
        if {$j == $idx} continue
        if {[R $idx cluster count-failure-reports [R $j cluster myid]] != 0} {
            set clean 0
        }
    }
    if {$clean && [CI $idx cluster_nodes_fail] != 0} {
        set clean 0
    }
    if {!$clean} {
        R $idx DEBUG DROP-CLUSTER-PACKET-FILTER -1
    }
    return $clean
}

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
    }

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
    }

    test "fail reason changed" {
        # Kill one primary, so the cluster fail with not-full-coverage.
        pause_process [srv 0 pid]
        wait_for_condition 1000 50 {
            [CI 1 cluster_state] eq {fail} &&
            [CI 2 cluster_state] eq {fail}
        } else {
            fail "Cluster doesn't fail"
        }
        verify_log_message -1 "*At least one hash slot is not served by any available node*" 0
        verify_log_message -2 "*At least one hash slot is not served by any available node*" 0

        # Kill one more primary, so the cluster fail with minority-partition.
        pause_process [srv -1 pid]
        wait_for_log_messages -2 {"*minority partition*"} 0 1000 50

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
    }    
}

start_cluster 3 0 {tags {external:skip cluster} overrides {cluster-node-timeout 1000}} {
    test "count - node partial failure" {
        set status [catch {
            # Node 2 must not get a failure report that was sent before the pause.
            wait_for_condition 1000 50 {
                [isolate_node_without_failure_state 2]
            } else {
                for {set i 0} {$i < [llength $::servers]} {incr i} {
                    puts "R $i cluster nodes:\n[R $i cluster nodes]"
                }
                fail "Cluster still has failure flags or failure reports"
            }

            # Kill two primaries to observe partial failure on the remaining one.
            # The test cleanup resumes them. Node 2 drops all messages, so it
            # also flags them as PFAIL by itself. The pauses keep nodes 0 and 1
            # from marking node 2 as FAIL, like in a real partial failure.
            pause_process [srv 0 pid]
            pause_process [srv -1 pid]

            wait_for_condition 500 10 {
                [CI 2 cluster_nodes_pfail] eq 2 &&
                [CI 2 cluster_nodes_fail] eq 0 &&
                [CI 2 cluster_voting_nodes_pfail] eq 2 &&
                [CI 2 cluster_voting_nodes_fail] eq 0
            } else {
                puts [R 2 CLUSTER INFO]
                fail "Node 0/1 never timed out"
            }
        } err]

        # Turn the filter off also when the gate or an assertion fails, so the
        # next test starts with a working cluster.
        R 2 DEBUG DROP-CLUSTER-PACKET-FILTER -1
        if {$status != 0} {
            error $err $::errorInfo
        }
    }

    test "count - node complete failure" {
        wait_for_no_failure_state

        # Kill one primary. The two remaining primaries reach quorum about its
        # failure, so node 0 should be marked as FAIL on both of them.
        pause_process [srv 0 pid]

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
