proc find_slots_for_node {node_idx node_id_to_find} {
    set shards_cfg [R $node_idx CLUSTER SHARDS]
    foreach shard_cfg $shards_cfg {
        set nodes [dict get $shard_cfg nodes]
        foreach node $nodes {
            if {[dict get $node id] eq $node_id_to_find} {
                return [dict get $shard_cfg slots]
            }
        }
    }
    return [list]
}

proc find_primary_node {number_of_shards shard_id} {
    # primary indexes: [0..$number_of_shards-1]
    for {set i 0}  {$i < $number_of_shards} {incr i} {
        if {[R $i CLUSTER MYSHARDID] eq $shard_id} {
            return $i
        }
    }
    fail "Can't find shard $shard_id across $number_of_shards primaries."
}

set number_of_shards 3
start_cluster $number_of_shards $number_of_shards {tags {external:skip cluster}} {
    test "Cluster should start ok" {
        wait_for_cluster_state ok
    }

    test "CLUSTER REPLICATE NO ONE should turn node into empty primary" {
        upvar number_of_shards number_of_shards
        # primary indexes: [0..$number_of_shards-1]
        # replica indexes: [$number_of_shards..2*$number_of_shards-1]
        # We are just taking first replica index for testing.
        set replica_node $number_of_shards
        set replica_node_id [R $replica_node CLUSTER MYID]
        set shard_id [R $replica_node CLUSTER MYSHARDID]
        # make sure node is replica
        wait_for_condition 100 100 {
            [string first "slave" [R $replica_node ROLE]] >= 0
        } else {
            puts "R $replica_node ROLE: [R $replica_node ROLE]"
            fail "R $replica_node didn't assume replica role in time"
        }
        # Adding some data to replica's shard
        set primary_node [find_primary_node $number_of_shards $shard_id]
        wait_for_condition 100 100 {
            ([catch {R $primary_node SET [randomKey] "some-value"} resp] == 0) && ($resp eq {OK})
        } else {
            puts "R $primary_node SCAN 0: [R $primary_node SCAN 0]"
            fail "Failed to add some key to primary node $primary_node in shard $shard_id."
        }
        # and wait for data is replicated to replica
        wait_for_condition 100 100 {
            [R $replica_node DBSIZE] > 0
        } else {
            puts "R $replica_node DBSIZE: [R $replica_node DBSIZE]"
            fail "Replica $replica_node didn't replicate data from primary."
        }

        assert_equal "OK" [R $replica_node CLUSTER REPLICATE NO ONE]

        # make sure node is turned into primary
        wait_for_condition 100 100 {
            [string first "master" [R $replica_node ROLE]] >= 0
        } else {
            puts "R $replica_node ROLE: [R $replica_node ROLE]"
            fail "R $replica_node didn't assume primary role in time"
        }

        # make sure shard id is changed
        assert_not_equal $shard_id [R $replica_node CLUSTER MYSHARDID]
        assert_equal 0 [R $replica_node DBSIZE]

        # checking that new primary has no slots across all nodes
        foreach node_idx {0 1 2 3 4 5} {
            wait_for_condition 100 100 {
                [llength [find_slots_for_node $node_idx $replica_node_id]] == 0
            } else {
                puts "R $node_idx still returns node $replica_node_id owning slots: [find_slots_for_node $node_idx $replica_node_id]"
                fail "R $node_idx didn't refresh topology after detaching replica $replica_node/$replica_node_id"
            }
        }
    }
}

start_cluster 2 1 {tags {external:skip cluster needs:debug}} {
    test "Replica survives CLUSTER REPLICATE sent by its primary" {
        wait_for_cluster_state ok
        set new_primary_id [R 1 CLUSTER MYID]
        R 0 DEBUG REPLICATE CLUSTER REPLICATE $new_primary_id
        wait_for_condition 100 100 {
            [dict get [cluster_get_myself 2] slaveof] eq $new_primary_id
        } else {
            fail "Replica did not switch to the new primary"
        }
        assert_equal {PONG} [R 2 PING]
    }

    test "Replica full syncs after CLUSTER REPLICATE NO ONE sent by its primary" {
        # "foo" hashes to a slot owned by node 1, the replica's primary now.
        R 1 SET foo bar
        wait_for_ofs_sync [srv -1 client] [srv -2 client]
        R 1 DEBUG REPLICATE CLUSTER REPLICATE NO ONE
        wait_for_condition 100 100 {
            [lindex [R 2 ROLE] 0] eq {master}
        } else {
            fail "Replica did not become a primary"
        }
        R 2 CLUSTER REPLICATE [R 1 CLUSTER MYID]
        wait_for_condition 100 100 {
            [status [srv -2 client] master_link_status] eq {up}
        } else {
            fail "Replica did not resync"
        }
        assert_equal 1 [R 2 DBSIZE]
    }
}

proc leave_last_slot_unassigned {masters replicas} {
    R 0 CLUSTER ADDSLOTSRANGE 0 16382
}

start_cluster 1 1 {tags {external:skip cluster} overrides {cluster-require-full-coverage no}} {
    test "Replica whose primary was deleted survives a primary claiming an unassigned slot" {
        # Replicate a node that is still in handshake. When the handshake
        # times out the node is deleted and R 1 is left with no primary.
        set dead_port [find_available_port $::baseport $::portcount]
        R 1 CLUSTER MEET 127.0.0.1 $dead_port
        foreach n [get_cluster_nodes 1] {
            if {[cluster_has_flag $n handshake]} {
                R 1 CLUSTER REPLICATE [dict get $n id]
            }
        }
        wait_for_condition 100 100 {
            [llength [get_cluster_nodes 1]] == 2
        } else {
            fail "Handshake node was not deleted"
        }
        assert_equal "-" [dict get [get_myself 1] slaveof]

        R 0 CLUSTER ADDSLOTS 16383
        wait_for_condition 100 100 {
            [lindex [R 1 CLUSTER SLOTS] 0 1] == 16383
        } else {
            fail "R 1 did not learn the new slot"
        }
        assert_equal PONG [R 1 PING]
    }
} leave_last_slot_unassigned

start_cluster 1 1 {tags {external:skip cluster}} {
    test "CLUSTER REPLICATE is not allowed from scripts" {
        wait_for_sync [srv -1 client]
        R 0 FUNCTION LOAD {#!lua name=detach
            server.register_function{function_name='detach', callback=function() return server.call('CLUSTER', 'REPLICATE', 'NO', 'ONE') end, flags={'no-writes'}}
        }
        wait_for_ofs_sync [srv 0 client] [srv -1 client]

        assert_error {*This Valkey command is not allowed from script*} {R 1 FCALL_RO detach 0}
        assert_error {*This Valkey command is not allowed from script*} {R 1 EVAL {return server.call('CLUSTER', 'REPLICATE', 'NO', 'ONE')} 0}
        assert_equal {slave} [lindex [R 1 ROLE] 0]
    }
}

start_cluster 2 1 {tags {external:skip cluster} overrides {forkless-infrastructure-enabled yes forkless-policy prefer-forkless}} {
    test "Forkless full sync to a sub-replica survives CLUSTER REPLICATE to another shard" {
        # Node 2 replicates node 0 and is moved to the shard of node 1. The
        # "key_977613" hash tag is in slot 0, owned by node 0, and "foo" hashes
        # to a slot owned by node 1.
        set node [Rn 2]
        set node_host [srv -2 host]
        set node_port [srv -2 port]
        set new_primary [Rn 1]
        set new_primary_id [R 1 CLUSTER MYID]
        wait_for_sync $node
        for {set i 0} {$i < 100} {incr i} {
            R 0 SET "{key_977613}:$i" $i
        }
        R 1 SET foo bar
        wait_for_ofs_sync [Rn 0] $node
        assert_equal 100 [$node DBSIZE]

        start_server {overrides {save ""}} {
            set subreplica [srv 0 client]

            # Hold the scan of the node's keyspace open (1s * 100 keys).
            test_config_set $node rdb-key-save-delay 1000000
            $subreplica REPLICAOF $node_host $node_port
            wait_for_condition 100 100 {
                [status $node rdb_bgsave_in_progress] == 1 &&
                [status $subreplica master_sync_in_progress] == 1
            } else {
                fail "Full sync to the sub-replica didn't start"
            }
            assert_equal forkless [status $node rdb_current_bgsave_type]

            # Hold the node's own full sync, so that it has no link to its new
            # primary when the scan ends.
            test_config_set $new_primary repl-diskless-sync-delay 3600
            assert_equal OK [$node CLUSTER REPLICATE $new_primary_id]
            $node CONFIG SET rdb-key-save-delay 0
            wait_for_condition 300 100 {
                [status $subreplica master_sync_in_progress] == 0
            } else {
                fail "Full sync to the sub-replica didn't end"
            }

            $new_primary CONFIG SET repl-diskless-sync-delay 0
            wait_for_sync $node [expr {$::valgrind ? 500 : 100}]
            assert_equal 1 [$node DBSIZE]
            wait_for_condition 300 100 {
                [catch {$subreplica GET foo} value] == 0 && $value eq {bar}
            } else {
                fail "Sub-replica didn't get the dataset of the node's new primary (GET foo: '$value')"
            }
            assert_equal 1 [$subreplica DBSIZE]
        }
    }
}
