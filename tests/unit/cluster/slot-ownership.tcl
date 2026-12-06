start_cluster 2 2 {tags {external:skip cluster}} {

    test "Verify that slot ownership transfer through gossip propagates deletes to replicas" {
        assert {[s -2 role] eq {slave}}
        wait_for_condition 1000 50 {
            [s -2 master_link_status] eq {up}
        } else {
            fail "Instance #2 master link status is not up"
        }

        assert {[s -3 role] eq {slave}}
        wait_for_condition 1000 50 {
            [s -3 master_link_status] eq {up}
        } else {
            fail "Instance #3 master link status is not up"
        }

        # Set a single key that will be used to test deletion
        set key "FOO"
        R 0 SET $key TEST
        set key_slot [R 0 cluster keyslot $key]
        set slot_keys_num [R 0 cluster countkeysinslot $key_slot]
        assert {$slot_keys_num > 0}

        # Wait for replica to have the key
        R 2 readonly
        wait_for_condition 1000 50 {
            [R 2 exists $key] eq "1"
        } else {
            fail "Test key was not replicated"
        }

        assert_equal [R 2 cluster countkeysinslot $key_slot] $slot_keys_num

        # Assert other shards in cluster doesn't have the key
        assert_equal [R 1 cluster countkeysinslot $key_slot] "0"
        assert_equal [R 3 cluster countkeysinslot $key_slot] "0"

        set nodeid [R 1 cluster myid]

        R 1 cluster bumpepoch
        # Move $key_slot to node 1
        assert_equal [R 1 cluster setslot $key_slot node $nodeid] "OK"

        wait_for_cluster_propagation

        # src master will delete keys in the slot
        wait_for_condition 50 100 {
            [R 0 cluster countkeysinslot $key_slot] eq 0
        } else {
            fail "master 'countkeysinslot $key_slot' did not eq 0"
        }

        # src replica will delete keys in the slot
        wait_for_condition 50 100 {
            [R 2 cluster countkeysinslot $key_slot] eq 0
        } else {
            fail "replica 'countkeysinslot $key_slot' did not eq 0"
        }
    }
}

# The tests below write to primary 0 right after start_cluster returns. A stall
# longer than cluster-node-timeout there would let the other nodes fail it over,
# and the write would get MOVED. Use a longer timeout so that stall cannot fail
# the primary over, while the shutdown and dirty-slot race is still exercised.
# The shutdown test relies on an automatic failover at the end, so the longer
# timeout also delays that promotion (about 4.6 s -> 10.8 s). That is expected:
# do not lower the timeout to speed the test up, or the flake comes back.
start_cluster 3 1 {tags {external:skip cluster} overrides {shutdown-timeout 100 cluster-node-timeout 10000}} {
    test "Primary lost a slot during the shutdown waiting" {
        R 0 set FOO 0

        # Pause the replica.
        pause_process [srv -3 pid]

        # Incr the key and immediately shutdown the primary.
        # The primary waits for the replica to replicate before exiting.
        R 0 incr FOO
        exec kill -SIGTERM [srv 0 pid]
        wait_for_condition 50 100 {
            [s 0 shutdown_in_milliseconds] > 0
        } else {
            fail "Primary not indicating ongoing shutdown."
        }

        # Move the slot to other primary
        R 1 cluster bumpepoch
        R 1 cluster setslot [R 1 cluster keyslot FOO] node [R 1 cluster myid]

        # Waiting for dirty slot update.
        wait_for_log_messages 0 {"*Deleting keys in dirty slot*"} 0 1000 10

        # Resume the replica and make sure primary exits normally instead of crashing.
        resume_process [srv -3 pid]
        wait_for_log_messages 0 {"*Valkey is now ready to exit, bye bye*"} 0 1000 10

        # Make sure that the replica will become the new primary and does not own the key.
        # With cluster-node-timeout 10000 a failed election is retried only after 40 s,
        # so leave room for one retry.
        wait_for_condition 2000 50 {
            [s -3 role] eq {master}
        } else {
            fail "The replica was not converted into primary"
        }
        assert_error {ERR no such key} {R 3 debug object FOO}
    }
}

start_cluster 3 1 {tags {external:skip cluster} overrides {cluster-node-timeout 10000}} {
    test "Primary lost a slot during the manual failover pausing" {
        R 0 set FOO 0

        # Set primaries to drop the FAILOVER_AUTH_REQUEST packets, so that
        # primary 0 will pause until the failover times out.
        R 1 debug drop-cluster-packet-filter 5
        R 2 debug drop-cluster-packet-filter 5

        # Replica doing the manual failover.
        R 3 cluster failover

        # Move the slot to other primary
        R 1 cluster bumpepoch
        R 1 cluster setslot [R 1 cluster keyslot FOO] node [R 1 cluster myid]

        # Waiting for dirty slot update.
        wait_for_log_messages 0 {"*Deleting keys in dirty slot*"} 0 1000 10

        # Make sure primary doesn't crash when deleting the keys.
        R 0 ping

        R 1 debug drop-cluster-packet-filter -1
        R 2 debug drop-cluster-packet-filter -1
    }
}

start_cluster 3 1 {tags {external:skip cluster} overrides {cluster-node-timeout 10000}} {
    test "Primary lost a slot during the client pause command" {
        R 0 set FOO 0

        R 0 client pause 1000000000 write

        # Move the slot to other primary
        R 1 cluster bumpepoch
        R 1 cluster setslot [R 1 cluster keyslot FOO] node [R 1 cluster myid]

        # Waiting for dirty slot update.
        wait_for_log_messages 0 {"*Deleting keys in dirty slot*"} 0 1000 10

        # Make sure primary doesn't crash when deleting the keys.
        R 0 ping

        R 0 client unpause
    }
}

# Returns the ID of the node that node idx sees as the owner of the slot.
proc slot_owner_seen_by {idx slot} {
    foreach range [R $idx CLUSTER SLOTS] {
        if {$slot >= [lindex $range 0] && $slot <= [lindex $range 1]} {
            return [lindex $range 2 2]
        }
    }
    return ""
}

start_cluster 3 0 {tags {external:skip cluster}} {
    test "A slot claimed again by its owner rejects a stale claim" {
        set node0_id [R 0 CLUSTER MYID]
        set node1_id [R 1 CLUSTER MYID]
        set node2_id [R 2 CLUSTER MYID]

        # Node 1 must claim the slot with a lower epoch than node 0.
        R 0 CLUSTER BUMPEPOCH
        assert_morethan [CI 0 cluster_my_epoch] [CI 1 cluster_my_epoch]

        # Node 0 stops claiming slot 0. Node 2 keeps the slot bound to node 0
        # but marks it as not claimed by its owner.
        set loglines [count_log_lines -2]
        assert_match "OK" [R 0 CLUSTER DELSLOTS 0]
        wait_for_log_messages -2 [list "*Mismatch in topology information for sender node $node0_id*"] $loglines 100 100
        assert_equal $node0_id [slot_owner_seen_by 2 0]

        # Node 0 claims slot 0 again. Kill the links between node 2 and node 0,
        # so every packet node 2 gets from node 0 from now on claims the slot.
        # Then wait until node 2 has processed such a packet.
        assert_match "OK" [R 0 CLUSTER ADDSLOTS 0]
        assert_match "OK" [R 2 DEBUG CLUSTERLINK KILL ALL $node0_id]
        set killed_at [clock milliseconds]
        wait_for_condition 100 100 {
            [dict get [cluster_get_node_by_id 2 $node0_id] pong_recv] > $killed_at
        } else {
            fail "Node 2 did not get a PONG from node 0"
        }

        # Node 1 claims slot 0 with a lower epoch. Node 1 drops all packets, so
        # it cannot give up the slot before node 2 has seen the claim. Killing
        # the link to node 2 makes node 1 send the claim right away.
        set loglines [count_log_lines -2]
        assert_match "OK" [R 1 DEBUG CLOSE-CLUSTER-LINK-ON-PACKET-DROP 1]
        assert_match "OK" [R 1 DEBUG DROP-CLUSTER-PACKET-FILTER -2]
        assert_match "OK" [R 1 CLUSTER SETSLOT 0 NODE $node1_id]
        assert_match "OK" [R 1 DEBUG CLUSTERLINK KILL TO $node2_id]
        wait_for_log_messages -2 [list "*Mismatch in topology information for sender node $node1_id*"] $loglines 100 100

        # Node 0 claims the slot with a higher epoch, so node 2 must reject
        # the claim of node 1.
        assert_equal $node0_id [slot_owner_seen_by 2 0]

        assert_match "OK" [R 1 DEBUG DROP-CLUSTER-PACKET-FILTER -1]
        assert_match "OK" [R 1 DEBUG CLOSE-CLUSTER-LINK-ON-PACKET-DROP 0]
        wait_for_condition 100 100 {
            [slot_owner_seen_by 1 0] eq $node0_id
        } else {
            fail "Node 1 still claims slot 0"
        }

        # If node 2 took the claim, a later packet from node 0 moves the slot
        # back. Make sure that this did not happen either.
        verify_no_log_message -2 "*Slot range \\\[0, 0\\\] is migrated from node $node1_id*" $loglines
        assert_equal $node0_id [slot_owner_seen_by 2 0]
    }
}
