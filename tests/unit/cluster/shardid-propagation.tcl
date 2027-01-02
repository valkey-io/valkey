tags {tls:skip external:skip cluster singledb} {
    set base_conf [list cluster-enabled yes save ""] 
    start_multiple_servers 2 [list overrides $base_conf] {
        test "Cluster nodes are reachable" {
            for {set id 0} {$id < [llength $::servers]} {incr id} {
                # Every node should be reachable.
                wait_for_condition 1000 50 {
                    ([catch {R $id ping} ping_reply] == 0) &&
                    ($ping_reply eq {PONG})
                } else {
                    catch {R $id ping} err
                    fail "Node #$id keeps replying '$err' to PING."
                }
            }
        }

        test "Before slots allocation, all nodes report cluster failure" {
            wait_for_cluster_state fail
        }

        test "Cluster nodes haven't met each other" {
            assert {[llength [get_cluster_nodes 1]] == 1}
            assert {[llength [get_cluster_nodes 0]] == 1}
        }

        test "Allocate slots" {
            cluster_allocate_slots 1 1
        }

        test "Restart of node in cluster mode doesn't cause nodes.conf corruption due to shard id mismatch" {
            set primary_id [R 0 CLUSTER MYID]
            R 1 CLUSTER MEET 127.0.0.1 [srv 0 port]
            set pattern *$primary_id*
            wait_for_condition 100 50 {
                [string match $pattern [R 1 CLUSTER NODES]]
            } else {
                fail "Meet took longer"
            }
            R 1 CLUSTER REPLICATE $primary_id
            wait_replica_online [srv 0 client]
            set result [catch {R 0 DEBUG RESTART 0} err]

            if {$result != 0 && $err ne "I/O error reading reply"} {
                fail "Unexpected error restarting server: $err"
            }

             wait_for_condition 100 100 {
                [check_server_response 0] eq 1
            } else {
                fail "Server didn't come back online in time"
            }
        }
    }
}

start_cluster 3 1 {tags {external:skip cluster}} {
    test "The replica will have a new shard_id after cluster reset soft" {
        assert_equal [R 0 cluster myshardid] [R 3 cluster myshardid]

        R 3 cluster reset
        assert_not_equal [R 0 cluster myshardid] [R 3 cluster myshardid]

        wait_for_condition 1000 50 {
            [llength [R 0 cluster shards]] == 4 &&
            [llength [R 1 cluster shards]] == 4 &&
            [llength [R 2 cluster shards]] == 4
        } else {
            fail "R 3 does not become a new shard"
        }
    }
}

# Same helpers as in noflags-role-recovery.tcl. On this branch they are not
# in a shared support file, so define them here as well.
proc cluster_nodes_conf_path {id} {
    set dir [lindex [R $id config get dir] 1]
    set conf [lindex [R $id config get cluster-config-file] 1]
    return [file join $dir $conf]
}

proc read_file {path} {
    set fd [open $path r]
    set data [read $fd]
    close $fd
    return $data
}

proc write_file {path content} {
    set fd [open $path w]
    puts $fd $content
    close $fd
}

start_cluster 1 2 {tags {external:skip cluster} overrides {cluster-node-timeout 10000 cluster-allow-replica-migration no}} {
    test "Failover with divergent shard ids keeps the replica following the promoted primary" {
        set b_id [R 1 CLUSTER MYID]
        set c_id [R 2 CLUSTER MYID]
        set b_conf [cluster_nodes_conf_path 1]
        set c_conf [cluster_nodes_conf_path 2]

        # B and C have different local shard ids, like nodes upgraded from a
        # pre-7.2 primary that did not advertise a shard id. A is stopped so it
        # cannot converge them before B is promoted.
        set shard_b [string repeat a 40]
        set shard_c [string repeat b 40]

        catch {R 0 shutdown nosave}
        catch {R 1 shutdown nosave}
        catch {R 2 shutdown nosave}

        set content [read_file $b_conf]
        regsub -all {shard-id=[0-9a-f]+} $content "shard-id=$shard_b" content
        write_file $b_conf $content

        set content [read_file $c_conf]
        regsub -all {shard-id=[0-9a-f]+} $content "shard-id=$shard_c" content
        write_file $c_conf $content

        restart_server -2 true false
        restart_server -1 true false

        wait_for_condition 1000 50 {
            [R 1 CLUSTER MYSHARDID] eq $shard_b &&
            [R 2 CLUSTER MYSHARDID] eq $shard_c &&
            [llength [get_cluster_nodes 1]] == 3 &&
            [llength [get_cluster_nodes 2]] == 3
        } else {
            fail "B and C did not start with divergent shard ids"
        }

        R 1 CLUSTER FAILOVER TAKEOVER
        wait_for_condition 1000 50 {
            [lindex [R 1 role] 0] eq {master}
        } else {
            fail "B did not take over as primary"
        }

        # C used to see B in its own shard while B was still a replica, so
        # B's promotion should make C follow B instead of treating B as a
        # node in another shard.
        wait_for_condition 1000 50 {
            [dict get [cluster_get_node_by_id 2 $b_id] slaveof] eq {-} &&
            [dict get [cluster_get_node_by_id 2 $c_id] slaveof] eq $b_id
        } else {
            fail "C did not follow B after B was promoted"
        }
    }
}
