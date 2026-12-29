# Primitive tests on cluster-enabled server using valkey-cli

source tests/support/cli.tcl

# cluster creation is complicated with TLS, and the current tests don't really need that coverage
tags {tls:skip external:skip cluster singledb} {

set base_conf [list cluster-enabled yes cluster-node-timeout 1000]
start_multiple_servers 3 [list overrides $base_conf] {
    test {Create 1 node cluster} {
        exec $::VALKEY_CLI_BIN --cluster-yes --cluster create \
                            127.0.0.1:[srv 0 port]

        wait_for_condition 1000 50 {
            [CI 0 cluster_state] eq {ok}
        } else {
            fail "Cluster doesn't stabilize"
        }
    }

    test {Create 2 node cluster} {
        exec $::VALKEY_CLI_BIN --cluster-yes --cluster create \
                            127.0.0.1:[srv -1 port] \
                            127.0.0.1:[srv -2 port]

        wait_for_condition 1000 50 {
            [CI 1 cluster_state] eq {ok} &&
            [CI 2 cluster_state] eq {ok}
        } else {
            fail "Cluster doesn't stabilize"
        }
    }
}

start_cluster 3 0 {tags {tls:skip external:skip cluster singledb ipv6} overrides {bind {127.0.0.1 ::1}}} {
    test {valkey-cli --cluster check accepts bracketed IPv6 address} {
        set endpoint [format {[::1]:%s} [srv 0 port]]
        set result [exec $::VALKEY_CLI_BIN --cluster check $endpoint]
        assert_match {*All 16384 slots covered*} $result
    }
}

foreach use_atomic_slot_migration {0 1} {

# start three servers
set base_conf [list cluster-enabled yes cluster-node-timeout 1000 cluster-databases 16]
start_multiple_servers 3 [list overrides $base_conf] {

    set node1 [srv 0 client]
    set node2 [srv -1 client]
    set node3 [srv -2 client]
    set node3_pid [srv -2 pid]
    set node3_rd [valkey_deferring_client -2]

    test "Create 3 node cluster (with ASM $use_atomic_slot_migration)" {
        exec $::VALKEY_CLI_BIN --cluster-yes --cluster create \
                        127.0.0.1:[srv 0 port] \
                        127.0.0.1:[srv -1 port] \
                        127.0.0.1:[srv -2 port]

        wait_for_condition 1000 50 {
            [CI 0 cluster_state] eq {ok} &&
            [CI 1 cluster_state] eq {ok} &&
            [CI 2 cluster_state] eq {ok}
        } else {
            fail "Cluster doesn't stabilize"
        }
    }

    test "Run blocking command on cluster node3 (with ASM $use_atomic_slot_migration)" {
        # key9184688 is mapped to slot 10923 (first slot of node 3)
        $node3_rd brpop key9184688 0
        $node3_rd flush

        wait_for_condition 50 100 {
            [s -2 blocked_clients] eq {1}
        } else {
            fail "Client not blocked"
        }
    }

    test "Perform a Resharding (with ASM $use_atomic_slot_migration)" {
        if {$use_atomic_slot_migration} {
            exec $::VALKEY_CLI_BIN --cluster-yes --cluster reshard 127.0.0.1:[srv -2 port] \
                            --cluster-to [$node1 cluster myid] \
                            --cluster-from [$node3 cluster myid] \
                            --cluster-slots 1 --cluster-use-atomic-slot-migration
        } else {
            exec $::VALKEY_CLI_BIN --cluster-yes --cluster reshard 127.0.0.1:[srv -2 port] \
                            --cluster-to [$node1 cluster myid] \
                            --cluster-from [$node3 cluster myid] \
                            --cluster-slots 1
        }
    }

    test "Verify command got unblocked after resharding (with ASM $use_atomic_slot_migration)" {
        # this (read) will wait for the node3 to realize the new topology
        assert_error {*MOVED*} {$node3_rd read}

        # verify there are no blocked clients
        assert_equal [s 0 blocked_clients]  {0}
        assert_equal [s -1 blocked_clients]  {0}
        assert_equal [s -2 blocked_clients]  {0}
    }

    test "Wait for cluster to be stable (with ASM $use_atomic_slot_migration)" {
        # Cluster check just verifies the config state is self-consistent,
        # waiting for cluster_state to be okay is an independent check that all the
        # nodes actually believe each other are healthy, prevent cluster down error.
        wait_for_condition 1000 50 {
            [catch {exec $::VALKEY_CLI_BIN --cluster check 127.0.0.1:[srv 0 port]}] == 0 &&
            [catch {exec $::VALKEY_CLI_BIN --cluster check 127.0.0.1:[srv -1 port]}] == 0 &&
            [catch {exec $::VALKEY_CLI_BIN --cluster check 127.0.0.1:[srv -2 port]}] == 0 &&
            [CI 0 cluster_state] eq {ok} &&
            [CI 1 cluster_state] eq {ok} &&
            [CI 2 cluster_state] eq {ok}
        } else {
            fail "Cluster doesn't stabilize"
        }
    }

    set node1_rd [valkey_deferring_client 0]

    test "use previous hostip in \"cluster-preferred-endpoint-type unknown-endpoint\" mode (with ASM $use_atomic_slot_migration)" {
        
        # backup and set cluster-preferred-endpoint-type unknown-endpoint
        set endpoint_type_before_set [lindex [split [$node1 CONFIG GET cluster-preferred-endpoint-type] " "] 1]
        $node1 CONFIG SET cluster-preferred-endpoint-type unknown-endpoint

        # when valkey-cli not in cluster mode, return MOVE with empty host
        set slot_for_foo [$node1 CLUSTER KEYSLOT foo]
        assert_error "*MOVED $slot_for_foo :*" {$node1 set foo bar}

        # when in cluster mode, redirect using previous hostip
        assert_equal "[exec $::VALKEY_CLI_BIN -h 127.0.0.1 -p [srv 0 port] -c set foo bar]" {OK}
        assert_match "[exec $::VALKEY_CLI_BIN -h 127.0.0.1 -p [srv 0 port] -c get foo]" {bar}

        assert_equal [$node1 CONFIG SET cluster-preferred-endpoint-type "$endpoint_type_before_set"]  {OK}
    }

    test "Sanity test push cmd after resharding (with ASM $use_atomic_slot_migration)" {
        assert_error {*MOVED*} {$node3 lpush key9184688 v1}

        $node1_rd brpop key9184688 0
        $node1_rd flush

        wait_for_condition 50 100 {
            [s 0 blocked_clients] eq {1}
        } else {
            puts "Client not blocked"
            puts "read from blocked client: [$node1_rd read]"
            fail "Client not blocked"
        }

        $node1 lpush key9184688 v2
        assert_equal {key9184688 v2} [$node1_rd read]
    }

    $node3_rd close

    test "Run blocking command again on cluster node1 (with ASM $use_atomic_slot_migration)" {
        $node1 del key9184688
        # key9184688 is mapped to slot 10923 which has been moved to node1
        $node1_rd brpop key9184688 0
        $node1_rd flush

        wait_for_condition 50 100 {
            [s 0 blocked_clients] eq {1}
        } else {
            fail "Client not blocked"
        }
    }

    test "Kill a cluster node and wait for fail state (with ASM $use_atomic_slot_migration)" {
        # kill node3 in cluster
        pause_process_persistent $node3_pid

        wait_for_condition 1000 50 {
            [CI 0 cluster_state] eq {fail} &&
            [CI 1 cluster_state] eq {fail}
        } else {
            fail "Cluster doesn't fail"
        }
    }

    test "Verify command got unblocked after cluster failure (with ASM $use_atomic_slot_migration)" {
        assert_error {*CLUSTERDOWN*} {$node1_rd read}

        # verify there are no blocked clients
        assert_equal [s 0 blocked_clients]  {0}
        assert_equal [s -1 blocked_clients]  {0}
    }

    resume_process $node3_pid
    $node1_rd close

} ;# stop servers

} ;# foreach use_atomic_slot_migration

# Test valkey-cli -- cluster create, add-node, call.
# Test that functions are propagated on add-node
start_multiple_servers 5 [list overrides $base_conf] {

    set node4_rd [valkey_client -3]
    set node5_rd [valkey_client -4]

    test {Functions are added to new node on valkey-cli cluster add-node} {
        exec $::VALKEY_CLI_BIN --cluster-yes --cluster create \
                           127.0.0.1:[srv 0 port] \
                           127.0.0.1:[srv -1 port] \
                           127.0.0.1:[srv -2 port]


        wait_for_condition 1000 50 {
            [CI 0 cluster_state] eq {ok} &&
            [CI 1 cluster_state] eq {ok} &&
            [CI 2 cluster_state] eq {ok}
        } else {
            fail "Cluster doesn't stabilize"
        }

        # upload a function to all the cluster
        exec $::VALKEY_CLI_BIN --cluster-yes --cluster call 127.0.0.1:[srv 0 port] \
                           FUNCTION LOAD {#!lua name=TEST
                               server.register_function('test', function() return 'hello' end)
                           }

        # adding node to the cluster
        exec $::VALKEY_CLI_BIN --cluster-yes --cluster add-node \
                       127.0.0.1:[srv -3 port] \
                       127.0.0.1:[srv 0 port]

        wait_for_cluster_size 4

        wait_for_condition 1000 50 {
            [CI 0 cluster_state] eq {ok} &&
            [CI 1 cluster_state] eq {ok} &&
            [CI 2 cluster_state] eq {ok} &&
            [CI 3 cluster_state] eq {ok}
        } else {
            fail "Cluster doesn't stabilize"
        }

        # make sure 'test' function was added to the new node
        assert_equal {{library_name TEST engine LUA functions {{name test description {} flags {}}}}} [$node4_rd FUNCTION LIST]

        # add function to node 5
        assert_equal {TEST} [$node5_rd FUNCTION LOAD {#!lua name=TEST
            server.register_function('test', function() return 'hello' end)
        }]

        # make sure functions was added to node 5
        assert_equal {{library_name TEST engine LUA functions {{name test description {} flags {}}}}} [$node5_rd FUNCTION LIST]

        # adding node 5 to the cluster should failed because it already contains the 'test' function
        catch {
            exec $::VALKEY_CLI_BIN --cluster-yes --cluster add-node \
                        127.0.0.1:[srv -4 port] \
                        127.0.0.1:[srv 0 port]
        } e
        assert_match {*node already contains functions*} $e
    }
} ;# stop servers

# Test valkey-cli --cluster create, add-node.
# Test that one slot can be migrated to and then away from the new node.
test {Migrate the last slot away from a node using valkey-cli} {
    start_multiple_servers 4 [list overrides $base_conf] {

        # Create a cluster of 3 nodes
        exec $::VALKEY_CLI_BIN --cluster-yes --cluster create \
                           127.0.0.1:[srv 0 port] \
                           127.0.0.1:[srv -1 port] \
                           127.0.0.1:[srv -2 port]

        wait_for_condition 1000 50 {
            [CI 0 cluster_state] eq {ok} &&
            [CI 1 cluster_state] eq {ok} &&
            [CI 2 cluster_state] eq {ok}
        } else {
            fail "Cluster doesn't stabilize"
        }

        # Insert some data
        assert_equal OK [exec $::VALKEY_CLI_BIN -c -p [srv 0 port] SET foo bar]
        set slot [exec $::VALKEY_CLI_BIN -c -p [srv 0 port] CLUSTER KEYSLOT foo]

        # Add new node to the cluster
        exec $::VALKEY_CLI_BIN --cluster-yes --cluster add-node \
                     127.0.0.1:[srv -3 port] \
                     127.0.0.1:[srv 0 port]
        
        # First we wait for new node to be recognized by entire cluster
        wait_for_cluster_size 4
        
        # Cluster check just verifies the config state is self-consistent,
        # waiting for cluster_state to be okay is an independent check that all the
        # nodes actually believe each other are healthy, prevent cluster down error.
        wait_for_condition 1000 50 {
            [catch {exec $::VALKEY_CLI_BIN --cluster check 127.0.0.1:[srv 0 port]}] == 0 &&
            [catch {exec $::VALKEY_CLI_BIN --cluster check 127.0.0.1:[srv -1 port]}] == 0 &&
            [catch {exec $::VALKEY_CLI_BIN --cluster check 127.0.0.1:[srv -2 port]}] == 0 &&
            [catch {exec $::VALKEY_CLI_BIN --cluster check 127.0.0.1:[srv -3 port]}] == 0 &&
            [CI 0 cluster_state] eq {ok} &&
            [CI 1 cluster_state] eq {ok} &&
            [CI 2 cluster_state] eq {ok} &&
            [CI 3 cluster_state] eq {ok}
        } else {
            fail "Cluster doesn't stabilize"
        }

        set newnode_r [valkey_client -3]
        set newnode_id [$newnode_r CLUSTER MYID]

        # Find out which node has the key "foo" by asking the new node for a
        # redirect.
        catch { $newnode_r get foo } e
        assert_match "MOVED $slot *" $e
        lassign [split [lindex $e 2] :] owner_host owner_port
        set owner_r [valkey $owner_host $owner_port 0 $::tls]
        set owner_id [$owner_r CLUSTER MYID]

        # Move slot to new node using plain commands
        assert_equal OK [$newnode_r CLUSTER SETSLOT $slot IMPORTING $owner_id]
        assert_equal OK [$owner_r CLUSTER SETSLOT $slot MIGRATING $newnode_id]
        assert_equal {foo} [$owner_r CLUSTER GETKEYSINSLOT $slot 10]
        assert_equal OK [$owner_r MIGRATE 127.0.0.1 [srv -3 port] "" 0 5000 KEYS foo]
        assert_equal OK [$newnode_r CLUSTER SETSLOT $slot NODE $newnode_id]
        assert_equal OK [$owner_r CLUSTER SETSLOT $slot NODE $newnode_id]

        # Using --cluster check make sure we won't get `Not all slots are covered by nodes`.
        # Wait for the cluster to become stable make sure the cluster is up during MIGRATE.
        wait_for_condition 1000 50 {
            [catch {exec $::VALKEY_CLI_BIN --cluster check 127.0.0.1:[srv 0 port]}] == 0 &&
            [catch {exec $::VALKEY_CLI_BIN --cluster check 127.0.0.1:[srv -1 port]}] == 0 &&
            [catch {exec $::VALKEY_CLI_BIN --cluster check 127.0.0.1:[srv -2 port]}] == 0 &&
            [catch {exec $::VALKEY_CLI_BIN --cluster check 127.0.0.1:[srv -3 port]}] == 0 &&
            [CI 0 cluster_state] eq {ok} &&
            [CI 1 cluster_state] eq {ok} &&
            [CI 2 cluster_state] eq {ok} &&
            [CI 3 cluster_state] eq {ok}
        } else {
            fail "Cluster doesn't stabilize"
        }

        # Move the only slot back to original node using valkey-cli
        exec $::VALKEY_CLI_BIN --cluster reshard 127.0.0.1:[srv -3 port] \
            --cluster-from $newnode_id \
            --cluster-to $owner_id \
            --cluster-slots 1 \
            --cluster-yes

        # The empty node will become a replica of the new owner before the
        # `MOVED` check, so let's wait for the cluster to become stable.
        wait_for_condition 1000 50 {
            [CI 0 cluster_state] eq {ok} &&
            [CI 1 cluster_state] eq {ok} &&
            [CI 2 cluster_state] eq {ok} &&
            [CI 3 cluster_state] eq {ok}
        } else {
            fail "Cluster doesn't stabilize"
        }

        # Check that the key foo has been migrated back to the original owner.
        catch { $newnode_r get foo } e
        assert_equal "MOVED $slot $owner_host:$owner_port" $e

        # Check that the now empty primary node doesn't turn itself into
        # a replica of any other nodes
        wait_for_cluster_propagation
        assert_match *master* [$owner_r role]
    }
}

foreach ip_or_localhost {127.0.0.1 localhost} {

# Test valkey-cli --cluster create, add-node with cluster-port.
# Create five nodes, three with custom cluster_port and two with default values.
start_server [list overrides [list cluster-enabled yes cluster-node-timeout 1 cluster-port [find_available_port $::baseport $::portcount]]] {
start_server [list overrides [list cluster-enabled yes cluster-node-timeout 1]] {
start_server [list overrides [list cluster-enabled yes cluster-node-timeout 1 cluster-port [find_available_port $::baseport $::portcount]]] {
start_server [list overrides [list cluster-enabled yes cluster-node-timeout 1]] {
start_server [list overrides [list cluster-enabled yes cluster-node-timeout 1 cluster-port [find_available_port $::baseport $::portcount]]] {

    # The first three are used to test --cluster create.
    # The last two are used to test --cluster add-node

    test "valkey-cli -4 --cluster create using $ip_or_localhost with cluster-port" {
        exec $::VALKEY_CLI_BIN -4 --cluster-yes --cluster create \
                           $ip_or_localhost:[srv 0 port] \
                           $ip_or_localhost:[srv -1 port] \
                           $ip_or_localhost:[srv -2 port]

        wait_for_condition 1000 50 {
            [CI 0 cluster_state] eq {ok} &&
            [CI 1 cluster_state] eq {ok} &&
            [CI 2 cluster_state] eq {ok}
        } else {
            fail "Cluster doesn't stabilize"
        }

        # Make sure each node can meet other nodes
        assert_equal 3 [CI 0 cluster_known_nodes]
        assert_equal 3 [CI 1 cluster_known_nodes]
        assert_equal 3 [CI 2 cluster_known_nodes]
    }

    test "valkey-cli -4 --cluster add-node using $ip_or_localhost with cluster-port" {
        # Adding node to the cluster (without cluster-port)
        exec $::VALKEY_CLI_BIN -4 --cluster-yes --cluster add-node \
                           $ip_or_localhost:[srv -3 port] \
                           $ip_or_localhost:[srv 0 port]

        wait_for_cluster_size 4

        wait_for_condition 1000 50 {
            [CI 0 cluster_state] eq {ok} &&
            [CI 1 cluster_state] eq {ok} &&
            [CI 2 cluster_state] eq {ok} &&
            [CI 3 cluster_state] eq {ok}
        } else {
            fail "Cluster doesn't stabilize"
        }

        # Adding node to the cluster (with cluster-port)
        exec $::VALKEY_CLI_BIN -4 --cluster-yes --cluster add-node \
                           $ip_or_localhost:[srv -4 port] \
                           $ip_or_localhost:[srv 0 port]

        wait_for_cluster_size 5

        wait_for_condition 1000 50 {
            [CI 0 cluster_state] eq {ok} &&
            [CI 1 cluster_state] eq {ok} &&
            [CI 2 cluster_state] eq {ok} &&
            [CI 3 cluster_state] eq {ok} &&
            [CI 4 cluster_state] eq {ok}
        } else {
            fail "Cluster doesn't stabilize"
        }

        # Make sure each node can meet other nodes
        assert_equal 5 [CI 0 cluster_known_nodes]
        assert_equal 5 [CI 1 cluster_known_nodes]
        assert_equal 5 [CI 2 cluster_known_nodes]
        assert_equal 5 [CI 3 cluster_known_nodes]
        assert_equal 5 [CI 4 cluster_known_nodes]
    }
# stop 5 servers
}
}
}
}
}

} ;# foreach ip_or_localhost

foreach use_atomic_slot_migration {0 1} {

set base_conf [list cluster-enabled yes cluster-node-timeout 1000 cluster-databases 16]
start_multiple_servers 3 [list overrides $base_conf] {

    set node1 [srv 0 client]
    set node2 [srv -1 client]
    set node3 [srv -2 client]
    set node3_pid [srv -2 pid]
    set node3_rd [valkey_deferring_client -2]

    test "Create 3 node cluster (with ASM $use_atomic_slot_migration)" {
        exec $::VALKEY_CLI_BIN --cluster-yes --cluster create \
                        127.0.0.1:[srv 0 port] \
                        127.0.0.1:[srv -1 port] \
                        127.0.0.1:[srv -2 port]

        wait_for_condition 1000 50 {
            [CI 0 cluster_state] eq {ok} &&
            [CI 1 cluster_state] eq {ok} &&
            [CI 2 cluster_state] eq {ok}
        } else {
            fail "Cluster doesn't stabilize"
        }
    }

    
    test "Multi-database fill slot 0  (with ASM $use_atomic_slot_migration)" {
        # keys {3560}* mapped to slot 0
        # Iterate over databases 0, 1, 2, and 3.
        for {set db 0} {$db < 4} {incr db} {
            # Select the database on node1.            
            $node1 SELECT $db

            # Insert 100 keys into the current database.
            for {set i 0} {$i < 100} {incr i} {
                # Each key uses the hash tag {3560} to ensure it maps to slot 0.
                set key "{3560}_db${db}_$i"
                set value "value_db${db}_$i"                
                $node1 SET $key $value
            }
            
            # Verify the key count in slot 0.
            set count [$node1 CLUSTER COUNTKEYSINSLOT 0]
            if { $count != 100 } {
                fail "For DB $db, expected 100 keys in slot 0, got $count"
            }
        }
    }

    test "Perform a Multi-database Resharding (with ASM $use_atomic_slot_migration)" {
        # 4 batches to migrate 100 keys
        for {set i 0} {$i < 4} {incr i} {
            if {$use_atomic_slot_migration} {
                exec $::VALKEY_CLI_BIN --cluster-yes --cluster reshard 127.0.0.1:[srv 0 port] \
                                    --cluster-to [$node3 cluster myid] \
                                    --cluster-from [$node1 cluster myid] \
                                    --cluster-pipeline 25 \
                                    --cluster-slots 1 \
                                    --cluster-use-atomic-slot-migration
            } else {
                exec $::VALKEY_CLI_BIN --cluster-yes --cluster reshard 127.0.0.1:[srv 0 port] \
                                    --cluster-to [$node3 cluster myid] \
                                    --cluster-from [$node1 cluster myid] \
                                    --cluster-pipeline 25 \
                                    --cluster-slots 1
            }
        }
    }


    test "Verify multi-database slot migrate (with ASM $use_atomic_slot_migration)" {

        # For each database, verify that node3 now holds all 100 keys in slot 0 with correct contents.
        for {set db 0} {$db < 4} {incr db} {
            # Select the current database on node3.
            $node3 SELECT $db

            
            # First, verify the key count in slot 0 on node 3
            set count [$node3 CLUSTER COUNTKEYSINSLOT 0]
            if { $count != 100 } {
                bp 1
                fail "For DB $db, expected 100 keys in slot 0 on node3, got $count"
            }

            # First, verify the key count in slot 0 on node 1
            set count [$node1 CLUSTER COUNTKEYSINSLOT 0]
            if { $count != 0 } {
                bp 1
                fail "For DB $db, expected 100 keys in slot 0 on node3, got $count"
            }


            # Now verify that each key has the expected value.
            for {set i 0} {$i < 100} {incr i} {
                # Construct the key with hash tag {3560} which we used we filling the db
                set key "{3560}_db${db}_$i"
                # The expected value is based on the original test.
                set expected "value_db${db}_$i"
                # Retrieve the actual value stored on node3.
                set actual [$node3 GET $key]

                if { $actual ne $expected } {                    
                    fail "For DB $db, key $key: expected '$expected', got '$actual'"
                }
            }
        }
    }
}

} ;# foreach use_atomic_slot_migration

# Test valkey-cli --cluster del-node
set base_conf [list cluster-enabled yes cluster-node-timeout 1000]
start_multiple_servers 3 [list overrides $base_conf] {

    # Create cluster with 1 primary and 2 replicas for del-node tests
    exec $::VALKEY_CLI_BIN --cluster-yes --cluster create \
                    127.0.0.1:[srv 0 port] \
                    127.0.0.1:[srv -1 port] \
                    127.0.0.1:[srv -2 port] \
                    --cluster-replicas 2

    # Wait for the cluster to be ready
    wait_for_cluster_state ok

    test "del-node: Cannot delete node with slots" {
        set node1 [srv 0 client]
        set node1_id [$node1 CLUSTER MYID]

        # Try to delete node with slots - should fail
        catch {
            exec $::VALKEY_CLI_BIN --cluster-yes --cluster del-node \
                         127.0.0.1:[srv -1 port] \
                         $node1_id
        } e
        assert_match {*not empty*} $e
        wait_for_cluster_size 3
    }

    test "del-node: Delete reachable node without slots" {
        set node2 [srv -1 client]
        set node2_id [$node2 CLUSTER MYID]

        # Delete reachable node without slots
        set result [catch {
            exec $::VALKEY_CLI_BIN --cluster-yes --cluster del-node \
                         127.0.0.1:[srv 0 port] \
                         $node2_id
        } output]

        # Should succeed without stderr
        assert_equal $result 0
        assert_match {*Sending CLUSTER RESET SOFT*} $output
        assert_match {*\[OK\] Node*removed from the cluster*} $output

        # Verify cluster state after deletion:
        # - Node0 (primary): still in cluster, knows 2 nodes
        # - Node1 (deleted): reset to standalone, knows only itself
        # - Node2 (replica): still in cluster, knows 2 nodes
        wait_for_condition 1000 50 {
            [CI 0 cluster_known_nodes] == 2 &&
            [CI 1 cluster_known_nodes] == 1 &&
            [CI 2 cluster_known_nodes] == 2
        } else {
            fail "Nodes don't have expected cluster state"
        }
    }

    test "del-node: Delete unreachable node without slots" {
        set node3 [srv -2 client]
        set node3_id [$node3 CLUSTER MYID]

        # Shutdown node 3 to make it unreachable
        catch {$node3 SHUTDOWN NOSAVE}

        # Wait for cluster to detect node 3 as failed
        wait_node_marked_fail 0 $node3_id

        # Delete the unreachable empty replica
        set result [catch {
            exec $::VALKEY_CLI_BIN -t 1 --cluster-yes --cluster del-node \
                         127.0.0.1:[srv 0 port] \
                         $node3_id
        } output]

        # Result should be 1 due to stderr output
        assert_equal $result 1
        assert_match {*unable to send CLUSTER RESET*} $output
        assert_match {*Connection refused*} $output

        # Check for success message
        assert_match {*\[OK\] Node*removed from the cluster*} $output

        # Verify cluster state after deletion:
        # - Node0 (primary): only node left, knows only itself
        # - Node1 (deleted in test 2): still standalone
        # - Node2 (deleted in test 3): shutdown, can't check
        wait_for_condition 1000 50 {
            [CI 0 cluster_known_nodes] == 1 &&
            [CI 1 cluster_known_nodes] == 1
        } else {
            fail "Nodes don't have expected cluster state"
        }
    }
} ;# stop servers

set base_conf [list cluster-enabled yes cluster-node-timeout 1000]
start_multiple_servers 3 [list overrides $base_conf] {

    test "del-node: Cannot delete unreachable primary with slots" {
        # Create cluster with 3 primaries, no replicas
        exec $::VALKEY_CLI_BIN --cluster-yes --cluster create \
                        127.0.0.1:[srv 0 port] \
                        127.0.0.1:[srv -1 port] \
                        127.0.0.1:[srv -2 port]

        wait_for_cluster_state ok

        set node3 [srv -2 client]
        set node3_id [$node3 CLUSTER MYID]

        # Shutdown node3 to make it unreachable
        catch {$node3 SHUTDOWN NOSAVE}

        # Wait for cluster to mark node3 as failed
        wait_node_marked_fail 0 $node3_id

        # Try to delete the unreachable primary that still owns slots
        # This should fail with "not empty" error
        catch {
            exec $::VALKEY_CLI_BIN --cluster-yes --cluster del-node \
                         127.0.0.1:[srv 0 port] \
                         $node3_id
        } e
        assert_match {*not empty*} $e
    }
} ;# stop servers

set base_conf [list cluster-enabled yes cluster-node-timeout 1000]
start_multiple_servers 3 [list overrides $base_conf] {
    test {Create cluster for reshard migration failure test} {
        exec $::VALKEY_CLI_BIN --cluster-yes --cluster create \
                        127.0.0.1:[srv 0 port] \
                        127.0.0.1:[srv -1 port] \
                        127.0.0.1:[srv -2 port]

        wait_for_cluster_state ok
    }

    test {valkey-cli reshard propagates migration failure} {
        # key9184688 maps to slot 10923, which is initially owned by node 2.
        set key key9184688
        set slot [R 2 cluster keyslot $key]
        set source_id [R 2 cluster myid]
        set target_id [R 0 cluster myid]

        # Leave the same key on both nodes so MIGRATE fails with BUSYKEY.
        assert_equal OK [R 0 cluster setslot $slot importing $source_id]
        assert_equal OK [R 0 asking]
        assert_equal OK [R 0 set $key target]
        assert_equal OK [R 0 cluster setslot $slot stable]
        assert_equal OK [R 2 set $key source]

        set status [catch {
            exec $::VALKEY_CLI_BIN --cluster-yes --cluster reshard \
                127.0.0.1:[srv 0 port] \
                --cluster-to $target_id \
                --cluster-from $source_id \
                --cluster-slots 1
        } output]
        assert_equal 1 $status
    }
} ;# stop servers

set base_conf [list cluster-enabled yes cluster-node-timeout 1000]
start_multiple_servers 3 [list overrides $base_conf] {
    test {Create cluster for rebalance migration failure test} {
        exec $::VALKEY_CLI_BIN --cluster-yes --cluster create \
                        127.0.0.1:[srv 0 port] \
                        127.0.0.1:[srv -1 port] \
                        127.0.0.1:[srv -2 port]

        wait_for_cluster_state ok
    }

    test {valkey-cli rebalance propagates migration failure} {
        # key9184688 maps to slot 10923, which is initially owned by node 2.
        set key key9184688
        set slot [R 2 cluster keyslot $key]
        set source_id [R 2 cluster myid]

        # Either node 0 or node 1 can be selected as the first destination.
        # Leave the same key on both so MIGRATE fails in either case.
        foreach target {0 1} {
            assert_equal OK [R $target cluster setslot $slot importing $source_id]
            assert_equal OK [R $target asking]
            assert_equal OK [R $target set $key target]
            assert_equal OK [R $target cluster setslot $slot stable]
        }
        assert_equal OK [R 2 set $key source]

        set status [catch {
            exec $::VALKEY_CLI_BIN --cluster rebalance \
                127.0.0.1:[srv 0 port] \
                --cluster-weight $source_id=0
        } output]
        assert_equal 1 $status
    }
} ;# stop servers

# Test valkey-cli --cluster import. Servers 0-2 are the cluster, 3 is the source
# and 4 is a standalone server that has nothing to do with the import.
start_multiple_servers 2 {overrides {cluster-enabled no}} {
start_multiple_servers 3 [list overrides $base_conf] {
    test {Create cluster for import tests} {
        exec $::VALKEY_CLI_BIN --cluster-yes --cluster create \
                        127.0.0.1:[srv 0 port] \
                        127.0.0.1:[srv -1 port] \
                        127.0.0.1:[srv -2 port]

        wait_for_condition 1000 50 {
            [CI 0 cluster_state] eq {ok} &&
            [CI 1 cluster_state] eq {ok} &&
            [CI 2 cluster_state] eq {ok}
        } else {
            fail "Cluster doesn't stabilize"
        }
    }

    test {valkey-cli --cluster import stops when the connection to the source is lost} {
        R 3 set key source
        R 4 set key other

        # Hold MIGRATE on the source, so that the connection can be closed while
        # the import waits for the reply.
        R 3 client pause 100000 write
        test_defer {R 3 client unpause}

        # Make -h and -p point to the unrelated server.
        set fd [open [list | $::VALKEY_CLI_BIN -h 127.0.0.1 -p [srv -4 port] \
            --cluster import 127.0.0.1:[srv 0 port] \
            --cluster-from 127.0.0.1:[srv -3 port] 2>@1]]
        wait_for_condition 1000 50 {
            [string match {*cmd=migrate*} [R 3 client list]]
        } else {
            fail "The import didn't send MIGRATE"
        }
        assert_equal 1 [R 3 client kill type normal skipme yes]

        set output [read $fd]
        set failed [catch {close $fd} msg opts]
        assert_equal other [R 4 get key]
        assert_equal source [R 3 get key]
        assert_equal 1 $failed
        # A crash also makes close fail. Check that the CLI exited by itself.
        set errcode [dict get $opts -errorcode]
        assert_equal CHILDSTATUS [lindex $errcode 0]
        assert_equal 1 [lindex $errcode 2]
        assert_match {*Lost connection to source*} $output

        # The keys that are left can be imported with a new run.
        R 3 client unpause
        exec $::VALKEY_CLI_BIN --cluster import 127.0.0.1:[srv 0 port] \
            --cluster-from 127.0.0.1:[srv -3 port]
        assert_equal 0 [R 3 dbsize]
        assert_equal source [exec $::VALKEY_CLI_BIN -c -p [srv 0 port] get key]
    }

    test {valkey-cli --cluster import moves keys with null bytes} {
        R 3 flushall
        R 3 set "bin\x00x" x
        R 3 set "bin\x00y" y

        exec $::VALKEY_CLI_BIN --cluster import 127.0.0.1:[srv 0 port] \
            --cluster-from 127.0.0.1:[srv -3 port]
        assert_equal 0 [R 3 dbsize]

        set keys {}
        for {set i 0} {$i < 3} {incr i} {
            lappend keys {*}[R $i keys bin*]
        }
        assert_equal [list "bin\x00x" "bin\x00y"] [lsort $keys]
    }

    foreach {auth user} {AUTH {} AUTH2 importer} {
        # Use a new source server for each case. A source that already migrated keys
        # keeps an authenticated connection to the target for a while, so MIGRATE
        # would work without AUTH too.
        start_server {overrides {cluster-enabled no}} {
            test "valkey-cli --cluster import with a space and '%' in the password ($auth)" {
                # Server 0 is the new source here and 1-3 are the cluster.
                set password {p%d w%s}
                set user_args {}
                for {set i 1} {$i <= 3} {incr i} {
                    if {$user eq {}} {
                        test_config_set [Rn $i] requirepass $password
                    } else {
                        # The default user has another password, so AUTH can't replace AUTH2.
                        test_config_set [Rn $i] requirepass "default password"
                        R $i acl setuser $user on ">$password" ~* &* +@all
                        set user_args [list --user $user]
                    }
                }
                R 0 set auth-key value

                exec $::VALKEY_CLI_BIN --no-auth-warning {*}$user_args -a $password \
                    --cluster import 127.0.0.1:[srv -1 port] \
                    --cluster-from 127.0.0.1:[srv 0 port] --cluster-replace
                assert_equal 0 [R 0 dbsize]
            }
        }
    }
}
} ;# stop servers

}
