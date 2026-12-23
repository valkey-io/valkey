proc get_cluster_role {srv_idx} {
    set flags [dict get [cluster_get_myself $srv_idx] flags]
    set role [lindex $flags 1]
    return $role
}

proc myself_primary_is_healthy {srv_idx} {
    set flags [dict get [cluster_get_myself_primary $srv_idx] flags]
    expr {"master" in $flags && "fail" ni $flags && "fail?" ni $flags}
}

proc get_myself_primary_linkstate {srv_idx} {
    set linkstate [dict get [cluster_get_myself_primary $srv_idx] linkstate]
    return $linkstate
}

proc get_port {instance_id} {
    if {$::tls} {
        set port [lindex [R $instance_id CONFIG GET tls-port] 1]
    } else {
        set port [lindex [R $instance_id CONFIG GET port] 1]
    }
}

proc wait_for_role {srv_idx role} {
    # Wait for the role, make sure the replication role matches.
    wait_for_condition 100 100 {
        [lindex [split [R $srv_idx ROLE] " "] 0] eq $role
    } else {
        puts "R $srv_idx ROLE: [R $srv_idx ROLE]"
        fail "R $srv_idx didn't assume the replication $role in time"
    }

    if {$role eq "slave"} {
        # Wait for the replication link, make sure the replication link is normal.
        wait_for_condition 100 100 {
            [s -$srv_idx master_link_status] eq "up"
        } else {
            puts "R $srv_idx INFO REPLICATION: [R $srv_idx INFO REPLICATION]"
            fail "R $srv_idx didn't assume the replication link in time"
        }
    }

    # Wait for the cluster role, make sure the cluster role matches.
    wait_for_condition 100 100 {
        [get_cluster_role $srv_idx] eq $role
    } else {
        puts "R $srv_idx CLUSTER NODES: [R $srv_idx CLUSTER NODES]"
        fail "R $srv_idx didn't assume the cluster $role in time"
    }

    if {$role eq "slave"} {
        # Wait for the flags, make sure the primary node is not failed.
        wait_for_condition 100 100 {
            [myself_primary_is_healthy $srv_idx]
        } else {
            puts "R $srv_idx CLUSTER NODES: [R $srv_idx CLUSTER NODES]"
            fail "R $srv_idx didn't assume the primary state in time"
        }

        # Wait for the cluster link, make sure that the cluster connection is normal.
        wait_for_condition 100 100 {
            [get_myself_primary_linkstate $srv_idx] eq "connected"
        } else {
            puts "R $srv_idx CLUSTER NODES: [R $srv_idx CLUSTER NODES]"
            fail "R $srv_idx didn't assume the cluster primary link in time"
        }
    }

    wait_for_cluster_propagation
}

# Freeze $server_id until $peer has taken its shard over.
proc fail_server {server_id peer} {
    set node_timeout [lindex [R 0 CONFIG GET cluster-node-timeout] 1]
    # timeout is reduced to make elections happen faster
    config_set_all_nodes cluster-node-timeout 1000
    pause_process [srv [expr -1*$server_id] pid]
    set wait_error [catch {
        wait_for_condition 200 100 {
            [get_cluster_role $peer] eq "master"
        } else {
            fail "R $peer didn't take over from R $server_id in time"
        }
    } wait_result wait_options]
    resume_process [srv [expr -1*$server_id] pid]
    config_set_all_nodes cluster-node-timeout $node_timeout
    if {$wait_error} {
        return -options $wait_options $wait_result
    }
    wait_for_role $server_id slave
}

proc migrate_slot {from to slot} {
    set from_id [R $from CLUSTER MYID]
    set to_id [R $to CLUSTER MYID]
    assert_equal {OK} [R $from CLUSTER SETSLOT $slot MIGRATING $to_id]
    assert_equal {OK} [R $to CLUSTER SETSLOT $slot IMPORTING $from_id]
}

# Returns 1 when no node in the cluster flags $node_id as pfail or fail.
proc node_seen_healthy_by_all {node_id} {
    for {set j 0} {$j < [llength $::servers]} {incr j} {
        set node [cluster_get_node_by_id $j $node_id]
        # A node turned into an empty node no longer knows the whole cluster.
        if {$node eq {}} continue
        if {[cluster_has_flag $node fail?] || [cluster_has_flag $node fail]} {
            return 0
        }
    }
    return 1
}

# Give the shard back to $primary with a manual failover.
proc failback {primary} {
    set primary_id [R $primary CLUSTER MYID]
    wait_for_condition 100 100 {
        [node_seen_healthy_by_all $primary_id] == 1
    } else {
        fail "node $primary_id is still flagged as failing by some node"
    }
    assert_equal {OK} [R $primary cluster failover]
    wait_for_role $primary master
}

# Restore the layout the tests assume.
proc normalize_cluster {pairs} {
    foreach {primary replica} $pairs {
        if {[get_cluster_role $primary] eq "slave"} {
            # $replica took the shard over and never gave it back.
            failback $primary
        } elseif {[get_cluster_role $replica] ne "slave"} {
            # $replica was turned into an empty node and never re-attached.
            assert_equal {OK} [R $replica CLUSTER MEET [srv [expr {-1*$primary}] host] [srv [expr {-1*$primary}] port]]
            wait_for_role $primary master
            assert_equal {OK} [R $replica CLUSTER REPLICATE [R $primary CLUSTER MYID]]
            wait_for_role $replica slave
        }
    }
}

# Turn $id into an empty node. With Raft, CLUSTER RESET also gives the node a
# new node ID, so its old one is forgotten, like a node that is gone.
proc reset_to_empty_node {id} {
    set old_id [R $id CLUSTER MYID]
    assert_equal {OK} [R $id CLUSTER RESET]
    if {$::cluster_raft} {
        # FORGET needs a leader. If $id was the leader, the others elect a new
        # one once its lease has expired.
        set other [expr {$id == 0 ? 1 : 0}]
        wait_for_condition 600 100 {
            [CI $other cluster_raft_leader] ni [list "" $old_id]
        } else {
            fail "No new Raft leader after node $id was reset"
        }
        assert_equal {OK} [R $other CLUSTER FORGET $old_id]
    }
}

start_cluster 3 3 {tags {external:skip cluster} overrides {cluster-allow-replica-migration no cluster-node-timeout 5000} } {

    set shard_pairs {0 3 1 4 2 5}
    set R0_id [R 0 CLUSTER MYID]
    set R1_id [R 1 CLUSTER MYID]
    set R2_id [R 2 CLUSTER MYID]
    set R3_id [R 3 CLUSTER MYID]
    set R4_id [R 4 CLUSTER MYID]
    set R5_id [R 5 CLUSTER MYID]
    R 0 SET "{aga}2" banana

    test "Slot migration states are replicated" {
        test_defer_fail { normalize_cluster $shard_pairs }
        # Validate initial states
        assert_not_equal [get_open_slots 0] "\[609->-$R1_id\]"
        assert_not_equal [get_open_slots 1] "\[609-<-$R0_id\]"
        assert_not_equal [get_open_slots 3] "\[609->-$R1_id\]"
        assert_not_equal [get_open_slots 4] "\[609-<-$R0_id\]"
        # Kick off the migration of slot 609 from R0 to R1
        assert_equal {OK} [R 0 CLUSTER SETSLOT 609 MIGRATING $R1_id]
        assert_equal {OK} [R 1 CLUSTER SETSLOT 609 IMPORTING $R0_id]
        # Validate that R0 is migrating slot 609 to R1
        assert_equal [get_open_slots 0] "\[609->-$R1_id\]"
        # Validate that R1 is importing slot 609 from R0 
        assert_equal [get_open_slots 1] "\[609-<-$R0_id\]"
        # Validate final states
        wait_for_slot_state 0 "\[609->-$R1_id\]"
        wait_for_slot_state 1 "\[609-<-$R0_id\]"
        wait_for_slot_state 3 "\[609->-$R1_id\]"
        wait_for_slot_state 4 "\[609-<-$R0_id\]"
    }

    test "Migration target is auto-updated after failover in target shard" {
        test_defer_fail { normalize_cluster $shard_pairs }
        # Trigger an auto-failover from R1 to R4
        fail_server 1 4
        # Validate final states
        wait_for_slot_state 0 "\[609->-$R4_id\]"
        wait_for_slot_state 1 "\[609-<-$R0_id\]"
        wait_for_slot_state 3 "\[609->-$R4_id\]"
        wait_for_slot_state 4 "\[609-<-$R0_id\]"
        # Restore R1's primaryship
        failback 1
        # Validate initial states
        wait_for_slot_state 0 "\[609->-$R1_id\]"
        wait_for_slot_state 1 "\[609-<-$R0_id\]"
        wait_for_slot_state 3 "\[609->-$R1_id\]"
        wait_for_slot_state 4 "\[609-<-$R0_id\]"
    }

    test "Migration source is auto-updated after failover in source shard" {
        test_defer_fail { normalize_cluster $shard_pairs }
        # Trigger an auto-failover from R0 to R3
        fail_server 0 3
        # Validate final states
        wait_for_slot_state 0 "\[609->-$R1_id\]"
        wait_for_slot_state 1 "\[609-<-$R3_id\]"
        wait_for_slot_state 3 "\[609->-$R1_id\]"
        wait_for_slot_state 4 "\[609-<-$R3_id\]"
        # Restore R0's primaryship
        failback 0
        # Validate final states
        wait_for_slot_state 0 "\[609->-$R1_id\]"
        wait_for_slot_state 1 "\[609-<-$R0_id\]"
        wait_for_slot_state 3 "\[609->-$R1_id\]"
        wait_for_slot_state 4 "\[609-<-$R0_id\]"
    }

    test "Replica redirects key access in migrating slots" {
        test_defer_fail { normalize_cluster $shard_pairs }
        # Validate initial states. Use wait_for_slot_state since the replicas
        # (R3/R4) learn the migration state via the cluster bus, which may still be
        # propagating when this test starts.
        wait_for_slot_state 0 "\[609->-$R1_id\]"
        wait_for_slot_state 1 "\[609-<-$R0_id\]"
        wait_for_slot_state 3 "\[609->-$R1_id\]"
        wait_for_slot_state 4 "\[609-<-$R0_id\]"
        catch {[R 3 get aga]} e
        set port0 [srv 0 port]
        assert_equal "MOVED 609 127.0.0.1:$port0" $e
    }

    test "Replica of migrating node returns ASK redirect after READONLY" {
        test_defer_fail { normalize_cluster $shard_pairs }
        # Validate initial states. Use wait_for_slot_state since the replicas
        # (R3/R4) learn the migration state via the cluster bus, which may still be
        # propagating when this test starts.
        wait_for_slot_state 0 "\[609->-$R1_id\]"
        wait_for_slot_state 1 "\[609-<-$R0_id\]"
        wait_for_slot_state 3 "\[609->-$R1_id\]"
        wait_for_slot_state 4 "\[609-<-$R0_id\]"
        # Read missing key in readonly replica in migrating state.
        assert_equal OK [R 3 READONLY]
        set port1 [srv -1 port]
        catch {[R 3 get aga]} e
        assert_equal "ASK 609 127.0.0.1:$port1" $e
        assert_equal OK [R 3 READWRITE]
    }

    test "Replica of migrating node returns TRYAGAIN after READONLY" {
        test_defer_fail { normalize_cluster $shard_pairs }
        # Validate initial states. Use wait_for_slot_state since the replicas
        # (R3/R4) learn the migration state via the cluster bus, which may still be
        # propagating when this test starts.
        wait_for_slot_state 0 "\[609->-$R1_id\]"
        wait_for_slot_state 1 "\[609-<-$R0_id\]"
        wait_for_slot_state 3 "\[609->-$R1_id\]"
        wait_for_slot_state 4 "\[609-<-$R0_id\]"
        # Read some existing and some missing keys in readonly replica in
        # migrating state results in TRYAGAIN, just like its primary would do.
        assert_equal OK [R 3 READONLY]
        catch {[R 3 mget "{aga}1" "{aga}2"]} e
        assert_match "TRYAGAIN *" $e
        assert_equal OK [R 3 READWRITE]
    }

    test "Replica of importing node returns TRYAGAIN after READONLY and ASKING" {
        test_defer_fail { normalize_cluster $shard_pairs }
        # Validate initial states. Use wait_for_slot_state since the replicas
        # (R3/R4) learn the migration state via the cluster bus, which may still be
        # propagating when this test starts.
        wait_for_slot_state 0 "\[609->-$R1_id\]"
        wait_for_slot_state 1 "\[609-<-$R0_id\]"
        wait_for_slot_state 3 "\[609->-$R1_id\]"
        wait_for_slot_state 4 "\[609-<-$R0_id\]"
        # A client follows an ASK redirect to a primary, but wants to read from a replica.
        # The replica returns TRYAGAIN just like a primary would do for two missing keys.
        assert_equal OK [R 4 READONLY]
        assert_equal OK [R 4 ASKING]
        catch {R 4 MGET "{aga}1" "{aga}2"} e
        assert_match "TRYAGAIN *" $e
        assert_equal OK [R 4 READWRITE]
    }

    test "New replica inherits migrating slot" {
        test_defer_fail { normalize_cluster $shard_pairs }
        # Reset R3 to turn it into an empty node
        assert_equal [get_open_slots 3] "\[609->-$R1_id\]"
        reset_to_empty_node 3
        assert_not_equal [get_open_slots 3] "\[609->-$R1_id\]"
        # Add R3 back as a replica of R0
        assert_equal {OK} [R 3 CLUSTER MEET [srv 0 "host"] [srv 0 "port"]]
        wait_for_role 0 master
        assert_equal {OK} [R 3 CLUSTER REPLICATE $R0_id]
        wait_for_role 3 slave
        # Validate that R3 now sees slot 609 open
        wait_for_slot_state 3 "\[609->-$R1_id\]"
    }

    test "New replica inherits importing slot" {
        test_defer_fail { normalize_cluster $shard_pairs }
        # Reset R4 to turn it into an empty node
        assert_equal [get_open_slots 4] "\[609-<-$R0_id\]"
        reset_to_empty_node 4
        assert_not_equal [get_open_slots 4] "\[609-<-$R0_id\]"
        # Add R4 back as a replica of R1
        assert_equal {OK} [R 4 CLUSTER MEET [srv -1 "host"] [srv -1 "port"]]
        wait_for_role 1 master
        assert_equal {OK} [R 4 CLUSTER REPLICATE $R1_id]
        wait_for_role 4 slave
        # Validate that R4 now sees slot 609 open
        wait_for_slot_state 4 "\[609-<-$R0_id\]"
    }
}

proc create_empty_shard {p r} {
    reset_to_empty_node $p
    reset_to_empty_node $r
    assert_equal {OK} [R $p CLUSTER MEET [srv 0 "host"] [srv 0 "port"]]
    assert_equal {OK} [R $r CLUSTER MEET [srv 0 "host"] [srv 0 "port"]]
    wait_for_role $p master
    assert_equal {OK} [R $r CLUSTER REPLICATE [R $p CLUSTER MYID]]
    wait_for_role $r slave
    wait_for_role $p master
}

start_cluster 3 5 {tags {external:skip cluster} overrides {cluster-allow-replica-migration no cluster-node-timeout 5000} } {

    set R0_id [R 0 CLUSTER MYID]
    set R1_id [R 1 CLUSTER MYID]
    set R2_id [R 2 CLUSTER MYID]
    set R3_id [R 3 CLUSTER MYID]
    set R4_id [R 4 CLUSTER MYID]
    set R5_id [R 5 CLUSTER MYID]

    create_empty_shard 6 7
    set R6_id [R 6 CLUSTER MYID]
    set R7_id [R 7 CLUSTER MYID]
    set shard_pairs {0 3 1 4 2 5 6 7}

    test "Empty-shard migration replicates slot importing states" {
        test_defer_fail { normalize_cluster $shard_pairs }
        # Validate initial states
        assert_not_equal [get_open_slots 0] "\[609->-$R6_id\]"
        assert_not_equal [get_open_slots 6] "\[609-<-$R0_id\]"
        assert_not_equal [get_open_slots 3] "\[609->-$R6_id\]"
        assert_not_equal [get_open_slots 7] "\[609-<-$R0_id\]"
        # Kick off the migration of slot 609 from R0 to R6
        assert_equal {OK} [R 0 CLUSTER SETSLOT 609 MIGRATING $R6_id]
        assert_equal {OK} [R 6 CLUSTER SETSLOT 609 IMPORTING $R0_id]
        # Validate that R0 is migrating slot 609 to R6
        assert_equal [get_open_slots 0] "\[609->-$R6_id\]"
        # Validate that R6 is importing slot 609 from R0 
        assert_equal [get_open_slots 6] "\[609-<-$R0_id\]"
        # Validate final states
        wait_for_slot_state 0 "\[609->-$R6_id\]"
        wait_for_slot_state 6 "\[609-<-$R0_id\]"
        wait_for_slot_state 3 "\[609->-$R6_id\]"
        wait_for_slot_state 7 "\[609-<-$R0_id\]"
    }

    test "Empty-shard migration target is auto-updated after failover in target shard" {
        test_defer_fail { normalize_cluster $shard_pairs }
        # Trigger an auto-failover from R6 to R7
        fail_server 6 7
        # Validate final states
        wait_for_slot_state 0 "\[609->-$R7_id\]"
        wait_for_slot_state 6 "\[609-<-$R0_id\]"
        wait_for_slot_state 3 "\[609->-$R7_id\]"
        wait_for_slot_state 7 "\[609-<-$R0_id\]"
        # Restore R6's primaryship
        failback 6
        # Validate final states
        wait_for_slot_state 0 "\[609->-$R6_id\]"
        wait_for_slot_state 6 "\[609-<-$R0_id\]"
        wait_for_slot_state 3 "\[609->-$R6_id\]"
        wait_for_slot_state 7 "\[609-<-$R0_id\]"
    }

    test "Empty-shard migration source is auto-updated after failover in source shard" {
        test_defer_fail { normalize_cluster $shard_pairs }
        # Trigger an auto-failover from R0 to R3
        fail_server 0 3
        # Validate final states
        wait_for_slot_state 0 "\[609->-$R6_id\]"
        wait_for_slot_state 6 "\[609-<-$R3_id\]"
        wait_for_slot_state 3 "\[609->-$R6_id\]"
        wait_for_slot_state 7 "\[609-<-$R3_id\]"
        # Restore R0's primaryship
        failback 0
        # Validate final states
        wait_for_slot_state 0 "\[609->-$R6_id\]"
        wait_for_slot_state 6 "\[609-<-$R0_id\]"
        wait_for_slot_state 3 "\[609->-$R6_id\]"
        wait_for_slot_state 7 "\[609-<-$R0_id\]"
    }
}

start_cluster 3 3 {tags {external:skip cluster} overrides {cluster-allow-replica-migration no cluster-node-timeout 1000} } {

    set R0_id [R 0 CLUSTER MYID]
    set R1_id [R 1 CLUSTER MYID]
    set R2_id [R 2 CLUSTER MYID]
    set R3_id [R 3 CLUSTER MYID]
    set R4_id [R 4 CLUSTER MYID]
    set R5_id [R 5 CLUSTER MYID]

    test "Multiple slot migration states are replicated" {
        migrate_slot 0 1 13
        migrate_slot 0 1 7
        migrate_slot 0 1 17
        # Validate final states
        wait_for_slot_state 0 "\[7->-$R1_id\] \[13->-$R1_id\] \[17->-$R1_id\]"
        wait_for_slot_state 1 "\[7-<-$R0_id\] \[13-<-$R0_id\] \[17-<-$R0_id\]"
        wait_for_slot_state 3 "\[7->-$R1_id\] \[13->-$R1_id\] \[17->-$R1_id\]"
        wait_for_slot_state 4 "\[7-<-$R0_id\] \[13-<-$R0_id\] \[17-<-$R0_id\]"
    }

    test "New replica inherits multiple migrating slots" {
        # Reset R3 to turn it into an empty node
        reset_to_empty_node 3
        # Add R3 back as a replica of R0
        assert_equal {OK} [R 3 CLUSTER MEET [srv 0 "host"] [srv 0 "port"]]
        wait_for_role 0 master
        assert_equal {OK} [R 3 CLUSTER REPLICATE $R0_id]
        wait_for_role 3 slave
        # Validate final states
        wait_for_slot_state 3 "\[7->-$R1_id\] \[13->-$R1_id\] \[17->-$R1_id\]"
    }

    test "Slot finalization succeeds on both primary and replicas" {
        assert_equal {OK} [R 1 CLUSTER SETSLOT 7 NODE $R1_id]
        wait_for_slot_state 1 "\[13-<-$R0_id\] \[17-<-$R0_id\]"
        wait_for_slot_state 4 "\[13-<-$R0_id\] \[17-<-$R0_id\]"
        assert_equal {OK} [R 1 CLUSTER SETSLOT 13 NODE $R1_id]
        wait_for_slot_state 1 "\[17-<-$R0_id\]"
        wait_for_slot_state 4 "\[17-<-$R0_id\]"
        assert_equal {OK} [R 1 CLUSTER SETSLOT 17 NODE $R1_id]
        wait_for_slot_state 1 ""
        wait_for_slot_state 4 ""
    }

}

start_cluster 3 3 {tags {external:skip cluster} overrides {cluster-allow-replica-migration no cluster-node-timeout 1000} } {

    set node_timeout [lindex [R 0 CONFIG GET cluster-node-timeout] 1]
    set R0_id [R 0 CLUSTER MYID]
    set R1_id [R 1 CLUSTER MYID]

    test "Slot is auto-claimed by target after source relinquishes ownership" {
        migrate_slot 0 1 609
        #Validate that R1 doesn't own slot 609
        catch {[R 1 get aga]} e
        assert_equal {MOVED} [lindex [split $e] 0]
        #Finalize the slot on the source first
        assert_equal {OK} [R 0 CLUSTER SETSLOT 609 NODE $R1_id]
        after $node_timeout
        #R1 should claim slot 609 since it is still importing slot 609
        #from R0 but R0 no longer owns this slot
        assert_equal {OK} [R 1 set aga foo]
    }
}

start_cluster 3 3 {tags {external:skip cluster} overrides {cluster-allow-replica-migration no cluster-node-timeout 1000} } {
    set R1_id [R 1 CLUSTER MYID]

    test "CLUSTER SETSLOT with invalid timeouts" {
        catch {R 0 CLUSTER SETSLOT 609 MIGRATING $R1_id TIMEOUT} e
        assert_equal $e "ERR Missing timeout value"

        catch {R 0 CLUSTER SETSLOT 609 MIGRATING $R1_id TIMEOUT -1} e
        assert_equal $e "ERR timeout is negative"

        catch {R 0 CLUSTER SETSLOT 609 MIGRATING $R1_id TIMEOUT 99999999999999999999} e
        assert_equal $e "ERR timeout is not an integer or out of range"

        catch {R 0 CLUSTER SETSLOT 609 MIGRATING $R1_id TIMEOUT abc} e
        assert_equal $e "ERR timeout is not an integer or out of range"

        catch {R 0 CLUSTER SETSLOT 609 TIMEOUT 100 MIGRATING $R1_id} e
        assert_equal $e "ERR Invalid CLUSTER SETSLOT action or number of arguments. Try CLUSTER HELP"
    }

    test "CLUSTER SETSLOT MIGRATING/IMPORTING should not be allowed to target self" {
        assert_error {ERR Target node is myself} {R 0 CLUSTER SETSLOT 609 MIGRATING [R 0 CLUSTER MYID]}
        assert_error {ERR Target node is myself} {R 1 CLUSTER SETSLOT 609 IMPORTING [R 1 CLUSTER MYID]}
    }

    test "CLUSTER SETSLOT inside MULTI does not block on replicas" {
        R 0 MULTI
        R 0 CLUSTER SETSLOT 609 MIGRATING $R1_id
        assert_equal {OK} [R 0 EXEC]
        wait_for_slot_state 3 "\[609->-$R1_id\]"
        R 0 CLUSTER SETSLOT 609 STABLE
    }
}

start_cluster 3 3 {tags {external:skip cluster} overrides {cluster-allow-replica-migration no cluster-node-timeout 1000} } {
    set R1_id [R 1 CLUSTER MYID]

    test "CLUSTER SETSLOT with an explicit timeout" {
        # Pause the replica to simulate a failure
        pause_process [srv -3 pid]

        # Setslot with an explicit 1ms timeout
        set start_time [clock milliseconds]
        catch {R 0 CLUSTER SETSLOT 609 MIGRATING $R1_id TIMEOUT 3000} e
        set end_time [clock milliseconds]
        set duration [expr {$end_time - $start_time}]

        # Assert that the execution time is greater than the default 2s timeout
        assert {$duration > 2000}

        # Setslot should fail with not enough good replicas to write after the timeout
        assert_equal {NOREPLICAS Not enough good replicas to write.} $e

        resume_process [srv -3 pid]
    }
}

start_cluster 2 0 {tags {external:skip cluster} overrides {cluster-voter yes cluster-node-timeout 10000}} {
    test "SETSLOT keeps redirecting writes until the slot moves" {
        set slot [R 0 CLUSTER KEYSLOT bar]
        set target [R 1 CLUSTER MYID]
        R 0 CLUSTER SETSLOT $slot MIGRATING $target

        assert_error "ASK $slot *" {R 0 SET bar value}

        set rd [valkey_deferring_client]
        pause_process [srv -1 pid]
        $rd CLUSTER SETSLOT $slot NODE $target
        if {$::cluster_raft} {
            wait_for_blocked_clients_count 1
            assert_error "ASK $slot *" {R 0 SET bar value}
        } else {
            wait_for_slot_state 0 {}
            assert_error "MOVED $slot *" {R 0 SET bar value}
        }

        resume_process [srv -1 pid]
        assert_equal OK [$rd read]
        $rd close
        assert_equal {} [get_open_slots 0]
        assert_error "MOVED $slot *" {R 0 SET bar value}
    }

    test "SETSLOT keeps accepting redirected writes until the slot moves" {
        set slot [R 0 CLUSTER KEYSLOT foo]
        migrate_slot 1 0 $slot
        assert_error "ASK $slot *" {R 1 SET foo value}

        set rd [valkey_deferring_client]
        pause_process [srv -1 pid]
        $rd CLUSTER SETSLOT $slot NODE [R 0 CLUSTER MYID]
        if {$::cluster_raft} {
            # CLUSTER SETSLOT NODE blocks until the ownership change is
            # committed. Both nodes are voters, so the commit needs R 1
            # and happens once it's unpaused.
            wait_for_blocked_clients_count 1
            assert_error "MOVED $slot *" {R 0 SET foo value}
            assert_equal OK [R 0 ASKING]
        } else {
            wait_for_slot_state 0 {}
        }
        assert_equal OK [R 0 SET foo value]

        resume_process [srv -1 pid]
        assert_equal OK [$rd read]
        $rd close
        assert_equal {} [get_open_slots 0]
        assert_equal value [R 0 GET foo]
    }
}

start_cluster 2 0 {tags {tls:skip external:skip cluster regression} overrides {cluster-allow-replica-migration no cluster-node-timeout 1000} } {
    # Issue #563 regression test
    test "Client blocked on XREADGROUP while stream's slot is migrated" {
        set stream_name aga
        set slot 609

        # Start a deferring client to simulate a blocked client on XREADGROUP
        R 0 XGROUP CREATE $stream_name mygroup $ MKSTREAM
        set rd [valkey_deferring_client]
        $rd xreadgroup GROUP mygroup consumer BLOCK 0 streams $stream_name >
        wait_for_blocked_client

        # Migrate the slot to the target node
        R 0 CLUSTER SETSLOT $slot MIGRATING [dict get [cluster_get_myself 1] id]
        R 1 CLUSTER SETSLOT $slot IMPORTING [dict get [cluster_get_myself 0] id]

        # This line should cause the crash
        R 0 MIGRATE 127.0.0.1 [lindex [R 1 CONFIG GET port] 1] $stream_name 0 5000
    }
}

start_cluster 3 6 {tags {external:skip cluster} overrides {cluster-node-timeout 1000 cluster-voter yes} } {
    test "Slot migration is ok when the replicas are down" {
        # Killing all replicas in primary 0.
        assert_equal 2 [s 0 connected_slaves]
        catch {R 3 shutdown nosave}
        catch {R 6 shutdown nosave}
        wait_for_condition 50 100 {
            [s 0 connected_slaves] == 0
        } else {
            fail "The replicas in primary 0 are still connecting"
        }

        # Killing one replica in primary 1.
        assert_equal 2 [s -1 connected_slaves]
        catch {R 4 shutdown nosave}
        wait_for_condition 50 100 {
            [s -1 connected_slaves] == 1
        } else {
            fail "The replica in primary 1 is still connecting"
        }

        # Check slot migration is ok when the replicas are down.
        migrate_slot 0 1 0
        migrate_slot 0 2 1
        assert_equal {OK} [R 0 CLUSTER SETSLOT 0 NODE [R 1 CLUSTER MYID]]
        assert_equal {OK} [R 0 CLUSTER SETSLOT 1 NODE [R 2 CLUSTER MYID]]
        wait_for_slot_state 0 ""
        wait_for_slot_state 1 ""
        wait_for_slot_state 2 ""
    }
}

start_cluster 3 3 {tags {external:skip cluster} } {
    test "Multi/Exec Validation During Slot Migration with Multiple Databases" {
        set primary_id_src 0
        set primary_id_src_nodeid [R $primary_id_src CLUSTER MYID]
        set primary_id_src_port [get_port $primary_id_src]
        set primary_id_target 1
        set primary_id_target_port [get_port $primary_id_target]
        set primary_id_target_nodeid [R $primary_id_target CLUSTER MYID]

        R $primary_id_src select 0
        R $primary_id_src set "{3560}key1" "value1_db0"
        assert_equal [R $primary_id_src get "{3560}key1"] "value1_db0"

        R $primary_id_src select 1
        R $primary_id_src set "{3560}key2" "value2_db1"
        assert_equal [R $primary_id_src get "{3560}key2"] "value2_db1"

        set slot0 [R $primary_id_src cluster keyslot "{3560}key1"]
        
        R $primary_id_src select 0
        
        R $primary_id_target cluster setslot $slot0 importing $primary_id_src_nodeid
        R $primary_id_src cluster setslot $slot0 migrating $primary_id_target_nodeid

        # Ensure correct database is selected before running MULTI/EXEC during migration
        R $primary_id_src select 0
        # Ensure key is still accessible before running MULTI/EXEC
        assert_equal [R $primary_id_src get "{3560}key1"] "value1_db0"
        R $primary_id_src multi
        R $primary_id_src exists "{3560}key1"
        set result [R $primary_id_src exec]
        assert_equal $result {1}

        # Multi/Exec on source before migration should pass
        R $primary_id_src multi
        R $primary_id_src exists "{3560}key1"
        R $primary_id_src select 1
        R $primary_id_src exists "{3560}key2"
        set result [R $primary_id_src exec]
        assert_equal $result {1 OK 1}

        # Multi/Exec on source before migration, bad select command would be allowed to fail
        R $primary_id_src select 0
        R $primary_id_src multi
        R $primary_id_src select 100
        R $primary_id_src exists "{3560}key1"
        R $primary_id_src select 1
        R $primary_id_src exists "{3560}key2"
        set result [catch {R $primary_id_src exec} err]
        assert_match "ERR DB index is out of range" $err

        # Multi/Exec on source before migration, mixed key existence
        R $primary_id_src select 0
        R $primary_id_src multi
        R $primary_id_src exists "{3560}key1"
        R $primary_id_src select 1
        R $primary_id_src exists "{3560}key2"
        R $primary_id_src select 2
        R $primary_id_src exists "{3560}no_key"
        assert_error "TRYAGAIN Multiple keys*" {R $primary_id_src exec}
        # Connection must still be on db 0 after aborted MULTI
        assert_equal [R $primary_id_src get "{3560}key1"] "value1_db0"

        # Multi/Exec on target before migration should fail at EXEC
        R $primary_id_target ASKING
        R $primary_id_target multi
        R $primary_id_target exists "{3560}key1"
        R $primary_id_src select 1
        R $primary_id_target exists "{3560}key2"
        set result [catch {R $primary_id_target exec} err]
        assert_match "TRYAGAIN Multiple keys request during rehashing of slot" $err

        # Multi/Exec on source - select invalid db num
        R $primary_id_src multi        
        R $primary_id_src select 100                
        set result [catch {R $primary_id_src exec} err]
        assert_match "ERR DB index is out of range" $err

        # Migrate keys        
        R $primary_id_src select 0
        R $primary_id_src MIGRATE 127.0.0.1 $primary_id_target_port "{3560}key1" 0 5000
        R $primary_id_src select 1
        R $primary_id_src MIGRATE 127.0.0.1 $primary_id_target_port "{3560}key2" 1 5000

        # Multi/exec accessing both keys should pass in the target
        R $primary_id_target select 0
        R $primary_id_target ASKING
        R $primary_id_target multi
        R $primary_id_target exists "{3560}key1"
        R $primary_id_target select 1
        R $primary_id_target exists "{3560}key2"        
        set result [R $primary_id_target exec]        
        assert_equal $result {1 OK 1}        
    }
}


start_cluster 3 3 {tags {external:skip cluster} } {
    test "MOVE should not be allowed while migrating slots with multi databases" {
        set primary_id_src 0
        set primary_id_src_nodeid [R $primary_id_src CLUSTER MYID]    
        set primary_id_target 1
        set primary_id_target_nodeid [R $primary_id_target CLUSTER MYID]

        R $primary_id_src select 0
        R $primary_id_src set "{3560}key1" "value1_db1"
        assert_equal [R $primary_id_src get "{3560}key1"] "value1_db1"
    
        set slot [R $primary_id_src cluster keyslot "{3560}key1"]

        R $primary_id_target cluster setslot $slot importing $primary_id_src_nodeid
        R $primary_id_src cluster setslot $slot migrating $primary_id_target_nodeid

        
        set result [catch {assert_error [R $primary_id_src MOVE "{3560}key1" 2]} err]
        assert_match "TRYAGAIN Multiple keys request during rehashing of slot" $err

        set result [catch {assert_error [R $primary_id_target MOVE "{3560}key1" 2]} err]
        assert_match "TRYAGAIN Multiple keys request during rehashing of slot" $err
    }

}


start_cluster 3 3 {tags {external:skip cluster} } {
    test "Cross-DB COPY command should not be allow during slot migration" {
        set primary_id_src 0
        set primary_id_src_nodeid [R $primary_id_src CLUSTER MYID]
        set primary_id_target 1
        set primary_id_target_nodeid [R $primary_id_target CLUSTER MYID]

        R $primary_id_src select 0
        R $primary_id_src set "{3560}key1" "value1_db1"
        R $primary_id_src set "{3560}key2" "value2_db1"


        set slot [R $primary_id_src cluster keyslot "{3560}key1"]

        R $primary_id_target cluster setslot $slot importing $primary_id_src_nodeid
        R $primary_id_src cluster setslot $slot migrating $primary_id_target_nodeid

        # Cross slot should still fail
        set result [catch {assert_error [R $primary_id_src COPY "{3560}key1" "{3561}key1"]} err]
        assert_match "CROSSSLOT Keys in request don't hash to the same slot" $err

        # Same DB, source key exist, dest key doesn't exist, should still fail
        set result [catch {assert_error [R $primary_id_src COPY "{3560}key1" "{3560}key3"]} err]
        assert_match "TRYAGAIN Multiple keys request during rehashing of slot" $err

        # Cross-DB COPY should NOT be allowed
        set result [catch {assert_error [R $primary_id_src COPY "{3560}key1" "{3560}key1" DB 7 REPLACE]} err]
        assert_match "TRYAGAIN Multiple keys request during rehashing of slot" $err

        # A DB token with no value is a syntax error, not an out-of-range read.
        assert_error "ERR syntax error" {R $primary_id_src COPY "{3560}key1" "{3560}key2" DB}
        assert_error "ERR syntax error" {R $primary_id_src COPY "{3560}key1" "{3560}key2" REPLACE DB}
        assert_equal {PONG} [R $primary_id_src PING]

        # DB and REPLACE are order-independent, so a cross-DB COPY must be blocked
        # no matter where the DB clause appears.
        assert_error "TRYAGAIN*" {R $primary_id_src COPY "{3560}key1" "{3560}key2" REPLACE DB 7}
        assert_error "TRYAGAIN*" {R $primary_id_src COPY "{3560}key1" "{3560}key2" DB 0 DB 7}

        # Both keys exist, should work, but both keys must exist.
        R $primary_id_src COPY "{3560}key1" "{3560}key2"
        # And it should work if DB param is provided, as long as it matches the selected DB
        R $primary_id_src COPY "{3560}key1" "{3560}key2" DB 0 REPLACE
        R $primary_id_src COPY "{3560}key1" "{3560}key2" REPLACE DB 0

    }

}


