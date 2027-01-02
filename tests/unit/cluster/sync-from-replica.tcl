# Tests for the sync-from-replica feature (issue #2767).
#
# Topology: start_cluster 2 2 -> 4 nodes total.
#   Node 0 = primary (shard 0, owns slots 0-8191)
#   Node 1 = primary (shard 1, owns slots 8192-16383)
#   Node 2 = replica of primary 0
#   Node 3 = replica of primary 1
#
# Test pattern: detach node 3 from primary 1, then CLUSTER REPLICATE to
# primary 0. With cluster-prefer-sync-from-replica enabled, node 3 should get its
# RDB from the existing replica (node 2) instead of primary 0.

# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------

# Retrieve an INFO field from cluster node idx.
proc get_info {idx field} {
    getInfoProperty [R $idx info all] $field
}

# Return the cluster node-id that a given instance replicates, per CLUSTER NODES.
proc get_cluster_primary_id {idx} {
    set nodes [R $idx cluster nodes]
    foreach line [split $nodes "\n"] {
        if {[string match "*myself*" $line]} {
            set fields [split $line " "]
            set primary_id [lindex $fields 3]
            if {$primary_id eq "-"} { return "" }
            return $primary_id
        }
    }
    return ""
}

proc get_observed_primary_id {observer node_id} {
    set nodes [R $observer cluster nodes]
    foreach line [split $nodes "\n"] {
        if {[string match "*$node_id*" $line]} {
            return [lindex [split $line " "] 3]
        }
    }
    return ""
}

proc observers_see_primary {observers node_id primary_id} {
    foreach observer $observers {
        if {[get_observed_primary_id $observer $node_id] ne $primary_id} {
            return 0
        }
    }
    return 1
}

# Wait until an instance is a replica of a specific node-id and has role=slave.
proc wait_replica_of {idx target_node_id {maxtries 200} {delay 100}} {
    wait_for_condition $maxtries $delay {
        [get_cluster_primary_id $idx] eq $target_node_id &&
        [get_info $idx role] eq {slave}
    } else {
        fail "Node $idx did not become replica of $target_node_id in time"
    }
}

# Wait until an instance finishes sync and any transient sync from a replica ends.
# The link status and the sync phase must come from ONE INFO snapshot: the
# delayed switch to the primary clears the flag and reconnects in a single
# step, so pairing the link from one INFO reply with the flag from a later one
# can catch a stale pre-switch link status and return while the node is still
# reconnecting to the primary.
proc wait_node_synced {idx {maxtries 300} {delay 100}} {
    wait_for_condition $maxtries $delay {
        [getInfoProperty [set info [R $idx info replication]] master_link_status] eq {up} &&
        ([getInfoProperty $info sync_from_replica_phase] eq "" ||
         [getInfoProperty $info sync_from_replica_phase] eq "none")
    } else {
        fail "Node $idx did not finish sync in time"
    }
}

# Check if the sync-from-replica feature is fully implemented by looking for
# the INFO field it exposes. Returns 1 if implemented, 0 if not.
proc is_sync_from_replica_implemented {} {
    # Test on node 3 (replica) since the feature is used by replicas.
    set info [R 3 info replication]
    set val [getInfoProperty $info "sync_from_replica_phase"]
    return [expr {$val ne ""}]
}

proc wait_sync_from_replica_started {idx {maxtries 100} {delay 100}} {
    wait_for_condition $maxtries $delay {
        [get_info $idx sync_from_replica_phase] ne "none"
    } else {
        fail "Node $idx did not start sync-from-replica in time"
    }
}

# Seed a fixed-size dataset on primary 0 so a slowed BGSAVE (rdb-key-save-delay
# 500 -> ~0.5ms per key) provides a guaranteed observation window of roughly a
# second, independent of what earlier tests left behind. Idempotent: rewrites
# the same keys each call.
proc ensure_seed_dataset {} {
    for {set i 0} {$i < 2000} {incr i} {
        R 0 set "{tag0}seed:$i" "seedval:$i"
    }
    wait_node_synced 2
}

proc wait_sync_from_replica_done {idx {maxtries 200} {delay 100}} {
    wait_for_condition $maxtries $delay {
        [get_info $idx sync_from_replica_phase] eq "none"
    } else {
        fail "Node $idx did not finish sync-from-replica in time"
    }
}

# Detach node 3 from its current primary and wait for it to become a primary.
proc detach_node3 {} {
    catch {R 3 cluster replicate no one}
    wait_for_condition 100 100 {
        [string match "*master*" [dict get [get_myself 3] flags]]
    } else {
        fail "Node 3 did not transition to primary after detach"
    }
}

proc require_sync_from_replica {} {
    if {![is_sync_from_replica_implemented]} {
        skip "cluster-prefer-sync-from-replica config is unavailable"
    }
}

proc sync_node3_from_primary0_via_replica {} {
    require_sync_from_replica
    wait_node_synced 2
    detach_node3
    R 3 config set cluster-prefer-sync-from-replica yes
    set primary0_id [R 0 cluster myid]
    R 3 cluster replicate $primary0_id
    wait_replica_of 3 $primary0_id
    wait_node_synced 3
    return $primary0_id
}

# Return the "myself" line from CLUSTER NODES as a dict.
proc get_myself {idx} {
    set nodes [R $idx cluster nodes]
    foreach line [split $nodes "\n"] {
        if {[string match "*myself*" $line]} {
            set fields [split [string trim $line] " "]
            return [dict create id [lindex $fields 0] flags [lindex $fields 2] role [lindex $fields 3]]
        }
    }
    return {}
}

# ---------------------------------------------------------------------------
# All tests in a single start_cluster block to avoid inter-block cleanup issues.
# ---------------------------------------------------------------------------

start_cluster 2 2 {tags {external:skip cluster} overrides {cluster-node-timeout 3000 repl-ping-replica-period 1}} {

    # ===== CONFIG DISABLED =====

    test "CONFIG DISABLED - Normal full sync when feature is off" {
        wait_for_cluster_state ok
        R 3 config set cluster-prefer-sync-from-replica no

        for {set i 0} {$i < 100} {incr i} {
            R 0 set "{tag0}cfg:$i" "val:$i"
        }
        wait_node_synced 2

        set p0_sync_full_before [get_info 0 sync_full]
        set s2_sync_full_before [get_info 2 sync_full]

        # Detach node 3 from primary 1.
        detach_node3

        # Feature disabled: CLUSTER REPLICATE should use normal replication.
        set primary0_id [R 0 cluster myid]
        R 3 cluster replicate $primary0_id

        wait_replica_of 3 $primary0_id
        wait_node_synced 3

        # Primary 0 should have done BGSAVE for normal full sync.
        assert {[get_info 0 sync_full] > $p0_sync_full_before}

        # Replica 2 should not have done BGSAVE.
        assert_equal $s2_sync_full_before [get_info 2 sync_full] \
            "Replica 2 sync_full should not change -- feature disabled"

        # Data should be correct on node 3.
        R 3 readonly
        for {set i 0} {$i < 100} {incr i} {
            assert_equal "val:$i" [R 3 get "{tag0}cfg:$i"]
        }
    }

    # ===== HAPPY PATH (requires feature config) =====

    test "HAPPY PATH - Sync from a replica avoids BGSAVE on primary" {
        # Write test data to primary 0.
        for {set i 0} {$i < 500} {incr i} {
            R 0 set "{tag0}key:$i" "value:$i"
        }

        # Wait for node 2 (replica of primary 0) to be fully synced.
        wait_node_synced 2

        # Record sync_full on primary 0 and replica 2 before the new node joins.
        set p0_sync_full_before [get_info 0 sync_full]
        set s2_sync_full_before [get_info 2 sync_full]

        # Detach node 3 so it can re-join fresh.
        detach_node3

        # Enable the feature on the joining node.
        if {![is_sync_from_replica_implemented]} {
            skip "cluster-prefer-sync-from-replica config is unavailable"
        }
        R 3 config set cluster-prefer-sync-from-replica yes

        # Node 3 joins as replica of primary 0.
        set primary0_id [R 0 cluster myid]
        R 3 cluster replicate $primary0_id

        # Wait for node 3 to finish syncing.
        wait_replica_of 3 $primary0_id
        wait_node_synced 3

        # Primary 0 should not have done a new BGSAVE.
        assert_equal $p0_sync_full_before [get_info 0 sync_full] \
            "Primary sync_full should not increase -- no BGSAVE on primary"

        # Replica 2 should have done a BGSAVE.
        assert_equal [expr $s2_sync_full_before + 1] [get_info 2 sync_full] \
            "Replica 2 sync_full should increase by 1 -- BGSAVE on replica 2"

        # Node 3 should have correct data.
        R 3 readonly
        for {set i 0} {$i < 500} {incr i} {
            assert_equal "value:$i" [R 3 get "{tag0}key:$i"]
        }

        # Cluster topology: node 3 shows as replica of primary 0.
        assert_equal $primary0_id [get_cluster_primary_id 3]
    }

    test "HAPPY PATH - Ongoing replication works after sync-from-replica" {
        sync_node3_from_primary0_via_replica

        for {set i 500} {$i < 600} {incr i} {
            R 0 set "{tag0}key:$i" "value:$i"
        }

        set offset [get_info 0 master_repl_offset]
        wait_for_condition 100 100 {
            [get_info 3 master_repl_offset] >= $offset
        } else {
            fail "Node 3 did not catch up to primary after sync"
        }

        R 3 readonly
        for {set i 500} {$i < 600} {incr i} {
            assert_equal "value:$i" [R 3 get "{tag0}key:$i"]
        }
    }

    test "HAPPY PATH - After sync, node 3 replicates from primary 0, not replica 2" {
        sync_node3_from_primary0_via_replica

        # Verify via cluster topology that node 3's primary is node 0,
        # not the replica (node 2). Port-based checks are unreliable
        # across TLS/non-TLS modes.
        set primary0_id [R 0 cluster myid]
        assert_equal $primary0_id [get_cluster_primary_id 3]
    }

    test "DUAL CHANNEL - Sync from a replica works with dual-channel replication" {
        if {![is_sync_from_replica_implemented]} {
            skip "cluster-prefer-sync-from-replica config is unavailable"
        }

        foreach idx {0 2 3} {
            test_config_set [list R $idx] dual-channel-replication-enabled yes
            test_config_set [list R $idx] repl-diskless-sync yes
            test_config_set [list R $idx] repl-diskless-sync-delay 0
        }

        for {set i 0} {$i < 300} {incr i} {
            R 0 set "{tag0}dual:$i" "value:$i"
        }
        wait_node_synced 2

        set p0_sync_full_before [get_info 0 sync_full]
        set s2_sync_full_before [get_info 2 sync_full]
        set s2_sync_partial_before [get_info 2 sync_partial_ok]

        detach_node3
        R 3 config set cluster-prefer-sync-from-replica yes
        set primary0_id [R 0 cluster myid]
        R 3 cluster replicate $primary0_id

        wait_replica_of 3 $primary0_id
        wait_node_synced 3

        assert_equal $p0_sync_full_before [get_info 0 sync_full] \
            "Primary sync_full should not increase -- no BGSAVE on primary"
        assert_equal [expr $s2_sync_full_before + 1] [get_info 2 sync_full] \
            "Replica 2 sync_full should increase by 1 -- BGSAVE on replica 2"
        assert_equal [expr $s2_sync_partial_before + 1] [get_info 2 sync_partial_ok] \
            "Replica 2 should accept the dual-channel main PSYNC"

        R 3 readonly
        for {set i 0} {$i < 300} {incr i} {
            assert_equal "value:$i" [R 3 get "{tag0}dual:$i"]
        }
    }

    # ===== DATA CONSISTENCY (requires feature config) =====

    test "DATA CONSISTENCY - All data types survive sync-from-replica" {
        # Write various data types to primary 0.
        R 0 set "{tag0}string_key" "hello"
        R 0 hset "{tag0}hash_key" field1 val1 field2 val2
        R 0 lpush "{tag0}list_key" a b c
        R 0 sadd "{tag0}set_key" m1 m2 m3
        R 0 zadd "{tag0}zset_key" 1 a 2 b 3 c
        R 0 xadd "{tag0}stream_key" "*" field value
        R 0 set "{tag0}expiry_key" "expires" px 300000
        R 0 incr "{tag0}counter_key"
        R 0 incr "{tag0}counter_key"
        R 0 incr "{tag0}counter_key"

        wait_node_synced 2

        detach_node3

        if {![is_sync_from_replica_implemented]} {
            skip "cluster-prefer-sync-from-replica config is unavailable"
        }
        R 3 config set cluster-prefer-sync-from-replica yes

        set primary0_id [R 0 cluster myid]
        R 3 cluster replicate $primary0_id

        wait_replica_of 3 $primary0_id
        wait_node_synced 3

        R 3 readonly

        assert_equal "hello" [R 3 get "{tag0}string_key"]
        assert_equal "val1" [R 3 hget "{tag0}hash_key" field1]
        assert_equal "val2" [R 3 hget "{tag0}hash_key" field2]
        assert_equal "c" [R 3 lindex "{tag0}list_key" 0]
        assert_equal "a" [R 3 lindex "{tag0}list_key" 2]
        assert_equal 3 [R 3 llen "{tag0}list_key"]
        assert_equal 3 [R 3 scard "{tag0}set_key"]
        assert {[R 3 sismember "{tag0}set_key" m1] == 1}
        assert_equal 3 [R 3 zcard "{tag0}zset_key"]
        assert_equal "a" [lindex [R 3 zrange "{tag0}zset_key" 0 0] 0]
        assert {[R 3 xlen "{tag0}stream_key"] >= 1}
        assert {[R 3 pttl "{tag0}expiry_key"] > 0}
        assert_equal 3 [R 3 get "{tag0}counter_key"] \
            "Counter should be exactly 3 -- no double-apply from sync"
    }

    # ===== TOPOLOGY CORRECTNESS (requires feature config) =====

    test "TOPOLOGY - Gossip shows new node as replica of P, never of S" {
        sync_node3_from_primary0_via_replica

        set primary0_id [R 0 cluster myid]
        set replica2_id [R 2 cluster myid]
        set node3_id [R 3 cluster myid]

        wait_for_condition 100 100 {
            [observers_see_primary {0 1 2 3} $node3_id $primary0_id]
        } else {
            fail "Gossip did not converge on node 3's primary in time"
        }

        foreach observer {0 1 2 3} {
            set master_field [get_observed_primary_id $observer $node3_id]
            assert_equal $primary0_id $master_field \
                "Observer $observer sees node 3 as replica of wrong node"
            assert {$master_field ne $replica2_id}
        }
    }

    test "TOPOLOGY - DBSIZE matches between primary and new replica" {
        sync_node3_from_primary0_via_replica
        assert_equal [R 0 dbsize] [R 3 dbsize]
    }

    # ===== SECOND SYNC CYCLE (catches C3: stale repl_rdb_channel_state) =====

    test "SECOND SYNC CYCLE - repeated sync-from-replica works correctly" {
        sync_node3_from_primary0_via_replica

        # Write fresh data so we can distinguish this cycle's state.
        for {set i 0} {$i < 200} {incr i} {
            R 0 set "{tag0}cycle2:$i" "second:$i"
        }

        # Wait for node 3 to have the data (it's currently synced to P0).
        set offset [get_info 0 master_repl_offset]
        wait_for_condition 100 100 {
            [get_info 3 master_repl_offset] >= $offset
        } else {
            fail "Node 3 did not catch up before second cycle"
        }

        # Record sync_full counters before second cycle.
        set p0_sync_full_before [get_info 0 sync_full]
        set s2_sync_full_before [get_info 2 sync_full]

        # Detach node 3 and re-attach to primary 0 with sync-from-replica.
        detach_node3
        R 3 config set cluster-prefer-sync-from-replica yes

        set primary0_id [R 0 cluster myid]
        R 3 cluster replicate $primary0_id

        wait_replica_of 3 $primary0_id
        wait_node_synced 3

        # Primary 0 should not have done a new BGSAVE in the second cycle.
        assert_equal $p0_sync_full_before [get_info 0 sync_full] \
            "Second cycle: primary sync_full should not increase"

        # Replica 2 should have done a BGSAVE for the second cycle.
        assert_equal [expr $s2_sync_full_before + 1] [get_info 2 sync_full] \
            "Second cycle: replica 2 sync_full should increase by 1"

        # Data from both cycles should be present.
        R 3 readonly
        for {set i 0} {$i < 200} {incr i} {
            assert_equal "second:$i" [R 3 get "{tag0}cycle2:$i"]
        }
        # Original data from the happy-path test should also be present.
        assert_equal "value:0" [R 3 get "{tag0}key:0"]
        assert_equal "value:499" [R 3 get "{tag0}key:499"]

        assert_equal [R 0 dbsize] [R 3 dbsize] \
            "Second cycle: DBSIZE should match"
    }

    # ===== WRITES DURING SYNC - delayed replica stream drain =====

    test "WRITES DURING SYNC - keys written to P during replica RDB are not lost" {
        if {![is_sync_from_replica_implemented]} {
            skip "cluster-prefer-sync-from-replica config is unavailable"
        }

        # Fixed-size dataset gives the slowed BGSAVE a predictable duration
        # regardless of what earlier tests wrote.
        ensure_seed_dataset

        set old_backlog_size [lindex [R 0 config get repl-backlog-size] 1]
        set old_delay [lindex [R 2 config get rdb-key-save-delay] 1]
        test_config_set {R 0} repl-backlog-size 1kb

        # Slow down replica's BGSAVE so writes accumulate behind the RDB.
        test_config_set {R 2} rdb-key-save-delay 500

        # Record counters before this cycle.
        set p0_sync_full_before [get_info 0 sync_full]

        detach_node3
        R 3 config set cluster-prefer-sync-from-replica yes

        set primary0_id [R 0 cluster myid]
        R 3 cluster replicate $primary0_id

        # Wait for replica to start BGSAVE (confirms N connected to S for RDB).
        wait_for_condition 100 100 {
            [get_info 2 rdb_bgsave_in_progress] == 1
        } else {
            fail "Replica did not start BGSAVE for writes-during-sync test"
        }

        # Write 1000 keys to primary during the replica RDB transfer.
        # These writes reach S during the RDB transfer. N must apply them from
        # S before switching back to P, even when P's backlog is tiny.
        for {set i 0} {$i < 1000} {incr i} {
            R 0 set "{tag0}during:$i" "written:$i"
        }
        # Also test non-idempotent commands (INCR) to detect double-apply.
        R 0 set "{tag0}incr_test" 0
        for {set i 0} {$i < 500} {incr i} {
            R 0 incr "{tag0}incr_test"
        }

        # Barrier: with a 1kb backlog on P, the switch must not fire while
        # the burst is still in flight, or P would refuse the PSYNC and the
        # designed fallback (full sync from P) would fail the sync_full
        # assertion below. Wait for S to fully drain P's stream while the
        # slowed BGSAVE still holds N in the RDB-transfer phase, so the
        # residual handoff gap fits any backlog.
        set p0_offset [get_info 0 master_repl_offset]
        wait_for_condition 500 100 {
            [get_info 2 master_repl_offset] >= $p0_offset
        } else {
            fail "Replica did not drain the write burst before the switch"
        }

        # Restore normal BGSAVE speed and wait for sync to complete.
        R 2 config set rdb-key-save-delay $old_delay
        wait_replica_of 3 $primary0_id 500 200
        wait_node_synced 3 500 200
        wait_sync_from_replica_done 3 500 200
        R 0 config set repl-backlog-size $old_backlog_size

        # Primary should not have done BGSAVE.
        assert_equal $p0_sync_full_before [get_info 0 sync_full] \
            "Writes-during-sync: primary sync_full should not increase"

        # All keys written during sync must be present on node 3.
        R 3 readonly
        for {set i 0} {$i < 1000} {incr i} {
            assert_equal "written:$i" [R 3 get "{tag0}during:$i"]
        }

        # INCR counter must be exactly 500 (no double-apply, no loss).
        assert_equal "500" [R 3 get "{tag0}incr_test"] \
            "INCR counter should be exactly 500 -- no double-apply or loss"

        # DBSIZE must match.
        assert_equal [R 0 dbsize] [R 3 dbsize] \
            "Writes-during-sync: DBSIZE should match"
    }

    test "WRITES DURING SYNC - busy primary traffic does not block switch" {
        if {![is_sync_from_replica_implemented]} {
            skip "cluster-prefer-sync-from-replica config is unavailable"
        }

        ensure_seed_dataset
        set old_delay [lindex [R 2 config get rdb-key-save-delay] 1]
        wait_node_synced 2
        set p0_sync_full_before [get_info 0 sync_full]
        set s2_sync_full_before [get_info 2 sync_full]

        detach_node3
        R 3 config set cluster-prefer-sync-from-replica yes
        test_config_set {R 2} rdb-key-save-delay 500
        # A backlog far smaller than what the primary writes while node 3
        # loads the snapshot and catches up. The switch gets a partial resync
        # only if node 3 first reads all that node 2 sent.
        test_config_set {R 0} repl-backlog-size 1mb

        set primary0_id [R 0 cluster myid]
        R 3 cluster replicate $primary0_id
        wait_sync_from_replica_started 3
        wait_for_condition 100 100 {
            [get_info 2 rdb_bgsave_in_progress] == 1
        } else {
            fail "Replica did not start BGSAVE for busy traffic test"
        }

        set load_handle [start_one_key_write_load [srv 0 host] [srv 0 port] 15 "{tag0}busy-liveness"]
        test_defer {
            stop_write_load $load_handle
            wait_for_condition 50 100 {
                ![string match {*name=LOAD_HANDLER*} [R 0 client list]]
            } else {
                fail "load handler still connected after busy switch test"
            }
        }
        wait_for_condition 100 100 {
            [string match {*name=LOAD_HANDLER*} [R 0 client list]] &&
            [R 0 exists "{tag0}busy-liveness"] == 1 &&
            [get_info 3 sync_from_replica_phase] ne "none"
        } else {
            fail "Busy traffic did not overlap with the sync from a replica"
        }
        R 2 config set rdb-key-save-delay $old_delay

        wait_replica_of 3 $primary0_id 500 100
        # Generous budget: this wait runs under active write load and is
        # much slower on valgrind.
        wait_sync_from_replica_done 3 500 100
        wait_node_synced 3 500 100
        assert_equal $p0_sync_full_before [get_info 0 sync_full] \
            "Busy traffic: primary sync_full should not increase"
        assert {[get_info 2 sync_full] > $s2_sync_full_before}
        assert_equal [srv 0 port] [get_info 3 master_port]
        assert_equal none [get_info 3 sync_from_replica_phase]
    }

    # ===== CONCURRENT WRITES - before, during, and after sync =====

    test "CONCURRENT WRITES - before, during, and after sync all present" {
        if {![is_sync_from_replica_implemented]} {
            skip "cluster-prefer-sync-from-replica config is unavailable"
        }

        # Phase A: 100 keys before starting the sync.
        for {set i 0} {$i < 100} {incr i} {
            R 0 set "{tag0}cw:before:$i" "before:$i"
        }
        wait_node_synced 2

        set old_delay [lindex [R 2 config get rdb-key-save-delay] 1]
        # Detach, enable, slow BGSAVE on replica.
        detach_node3
        R 3 config set cluster-prefer-sync-from-replica yes
        test_config_set {R 2} rdb-key-save-delay 500

        set primary0_id [R 0 cluster myid]
        R 3 cluster replicate $primary0_id

        # Phase B: 200 keys during the sync.
        for {set i 0} {$i < 200} {incr i} {
            R 0 set "{tag0}cw:during:$i" "during:$i"
        }
        # Non-idempotent: INCR 50 times + LPUSH 5 elements.
        R 0 set "{tag0}cw:counter" 0
        for {set i 0} {$i < 50} {incr i} {
            R 0 incr "{tag0}cw:counter"
        }
        R 0 lpush "{tag0}cw:list" a b c d e

        # Let sync complete.
        R 2 config set rdb-key-save-delay $old_delay
        wait_replica_of 3 $primary0_id
        wait_node_synced 3

        # Phase C: 50 keys after sync for ongoing replication check.
        for {set i 0} {$i < 50} {incr i} {
            R 0 set "{tag0}cw:after:$i" "after:$i"
        }
        set offset [get_info 0 master_repl_offset]
        wait_for_condition 100 100 {
            [get_info 3 master_repl_offset] >= $offset
        } else {
            fail "Node 3 did not catch up for post-sync writes"
        }

        # Verify all phases.
        R 3 readonly
        for {set i 0} {$i < 100} {incr i} {
            assert_equal "before:$i" [R 3 get "{tag0}cw:before:$i"]
        }
        for {set i 0} {$i < 200} {incr i} {
            assert_equal "during:$i" [R 3 get "{tag0}cw:during:$i"]
        }
        for {set i 0} {$i < 50} {incr i} {
            assert_equal "after:$i" [R 3 get "{tag0}cw:after:$i"]
        }

        # INCR must be exactly 50 (no double-apply from buffer drain).
        assert_equal 50 [R 3 get "{tag0}cw:counter"] \
            "Counter should be 50; duplicate commands would inflate this"

        # List must have 5 elements in LPUSH order (e d c b a).
        assert_equal 5 [R 3 llen "{tag0}cw:list"]
        assert_equal "e" [R 3 lindex "{tag0}cw:list" 0]
        assert_equal "a" [R 3 lindex "{tag0}cw:list" 4]

        assert_equal [R 0 dbsize] [R 3 dbsize]
    }

    # ===== RESIDUAL STATE - normal sync after sync-from-replica =====

    test "RESIDUAL STATE - normal sync works after sync-from-replica completed" {
        sync_node3_from_primary0_via_replica

        # Verify node 3 remains healthy after a sync-from-replica cycle.
        assert_equal "up" [get_info 3 master_link_status]

        # Disable the feature.
        R 3 config set cluster-prefer-sync-from-replica no

        set p0_sync_full_before [get_info 0 sync_full]
        set s2_sync_full_before [get_info 2 sync_full]

        # Detach and re-attach WITHOUT the feature.
        detach_node3

        for {set i 0} {$i < 100} {incr i} {
            R 0 set "{tag0}rs:normal:$i" "normal:$i"
        }

        set primary0_id [R 0 cluster myid]
        R 3 cluster replicate $primary0_id
        wait_replica_of 3 $primary0_id
        wait_node_synced 3

        # Primary 0 should have done BGSAVE for normal sync.
        assert {[get_info 0 sync_full] > $p0_sync_full_before}

        # Replica should not have done BGSAVE.
        assert_equal $s2_sync_full_before [get_info 2 sync_full]

        # Data correct.
        R 3 readonly
        for {set i 0} {$i < 100} {incr i} {
            assert_equal "normal:$i" [R 3 get "{tag0}rs:normal:$i"]
        }

        # Guard flag must be cleared (no residual state contamination).
        set phase [getInfoProperty [R 3 info replication] sync_from_replica_phase]
        assert {$phase eq "" || $phase eq "none"}

        assert_equal [R 0 dbsize] [R 3 dbsize]
    }

    # ===== REATTACH CYCLE (catches stale state after sync-from-replica) =====

    test "REATTACH CYCLE - detach and reattach to different primary after sync-from-replica" {
        if {![is_sync_from_replica_implemented]} {
            skip "cluster-prefer-sync-from-replica config is unavailable"
        }

        for {set i 0} {$i < 200} {incr i} {
            R 0 set "{tag0}reattach:$i" "val:$i"
        }
        wait_node_synced 2

        # Sync from a replica to primary 0.
        detach_node3
        R 3 config set cluster-prefer-sync-from-replica yes
        set primary0_id [R 0 cluster myid]
        R 3 cluster replicate $primary0_id
        wait_replica_of 3 $primary0_id
        wait_node_synced 3

        R 3 readonly
        assert_equal "val:199" [R 3 get "{tag0}reattach:199"]

        # Now detach node 3 and reattach to primary 1 (different shard).
        # Reattaching to a different primary verifies that transient state was cleared.
        detach_node3
        set primary1_id [R 1 cluster myid]
        R 3 cluster replicate $primary1_id
        wait_replica_of 3 $primary1_id
        wait_node_synced 3

        # Write to primary 1 and verify node 3 gets it.
        R 1 set "{aaa}reattach_p1" "from_p1"
        set offset [get_info 1 master_repl_offset]
        wait_for_condition 100 100 {
            [get_info 3 master_repl_offset] >= $offset
        } else {
            fail "Node 3 did not replicate from primary 1 after reattach"
        }

        R 3 readonly
        assert_equal "from_p1" [R 3 get "{aaa}reattach_p1"]
    }

    test "SYNC STATE - guard flag is visible during the sync from a replica and clears after switch" {
        if {![is_sync_from_replica_implemented]} {
            skip "sync-from-replica not implemented"
        }

        ensure_seed_dataset
        set old_delay [lindex [R 2 config get rdb-key-save-delay] 1]
        detach_node3
        R 3 config set cluster-prefer-sync-from-replica yes
        test_config_set {R 2} rdb-key-save-delay 500

        set primary0_id [R 0 cluster myid]
        R 3 cluster replicate $primary0_id

        wait_sync_from_replica_started 3
        R 2 config set rdb-key-save-delay $old_delay
        R 0 set "{tag0}sync-state-marker" "done"
        wait_replica_of 3 $primary0_id
        wait_node_synced 3
        wait_sync_from_replica_done 3

        assert_equal none [get_info 3 sync_from_replica_phase] \
            "Guard flag should be cleared after sync completes"
    }

    test "IO THREADS - replica stream catch-up switches back to primary" {
        if {!$::io_threads} {
            skip "requires --io-threads"
        }
        if {![is_sync_from_replica_implemented]} {
            skip "sync-from-replica not implemented"
        }

        ensure_seed_dataset
        set old_delay [lindex [R 2 config get rdb-key-save-delay] 1]
        detach_node3
        R 3 config set cluster-prefer-sync-from-replica yes
        test_config_set {R 2} rdb-key-save-delay 500

        set primary0_id [R 0 cluster myid]
        R 3 cluster replicate $primary0_id
        wait_sync_from_replica_started 3

        for {set i 0} {$i < 100} {incr i} {
            R 0 set "{tag0}io-thread-catchup:$i" "value:$i"
        }
        R 2 config set rdb-key-save-delay $old_delay

        wait_replica_of 3 $primary0_id
        wait_node_synced 3
        wait_sync_from_replica_done 3

        assert_equal [srv 0 port] [get_info 3 master_port]
        assert_equal none [get_info 3 sync_from_replica_phase]
        R 3 readonly
        assert_equal "value:99" [R 3 get "{tag0}io-thread-catchup:99"]
    }

    # ------------------------------------------------------------------
    # CLUSTER FAILOVER BLOCKED - explicit failover rejected during sync
    # ------------------------------------------------------------------
    test "FAILOVER BLOCKED - CLUSTER FAILOVER rejected during the sync from a replica" {
        if {![is_sync_from_replica_implemented]} {
            skip "sync-from-replica not implemented"
        }

        ensure_seed_dataset
        set old_delay [lindex [R 2 config get rdb-key-save-delay] 1]
        detach_node3
        R 3 config set cluster-prefer-sync-from-replica yes
        test_config_set {R 2} rdb-key-save-delay 500

        set primary0_id [R 0 cluster myid]
        R 3 cluster replicate $primary0_id
        wait_sync_from_replica_started 3

        set code [catch {R 3 cluster failover force} err]
        assert {$code == 1}
        assert_match {*syncing from another replica*} $err

        R 2 config set rdb-key-save-delay $old_delay
        R 0 set "{tag0}failover-block-marker" "done"
        wait_replica_of 3 $primary0_id
        wait_node_synced 3
        wait_sync_from_replica_done 3
    }

    # ===== FAILURE MODES - "every failure mode falls back safely" =====

    test "FALLBACK - replica link drop mid-RDB transfer falls back to full sync from P" {
        if {![is_sync_from_replica_implemented]} {
            skip "sync-from-replica not implemented"
        }

        ensure_seed_dataset
        set old_delay [lindex [R 2 config get rdb-key-save-delay] 1]
        detach_node3
        R 3 config set cluster-prefer-sync-from-replica yes
        test_config_set {R 2} rdb-key-save-delay 500

        set p0_sync_full_before [get_info 0 sync_full]
        set primary0_id [R 0 cluster myid]
        R 3 cluster replicate $primary0_id

        # Gate on the RDB transfer being in flight on the replica.
        wait_sync_from_replica_started 3
        wait_for_condition 100 100 {
            [get_info 2 rdb_bgsave_in_progress] == 1
        } else {
            fail "Replica did not start BGSAVE for the fallback test"
        }

        # Kill S's replica connections: an instant TCP reset on
        # the N<->S link without harming the shared cluster. This exercises
        # the cancelReplicationHandshake -> replicationAbortSyncFromReplica
        # fallback path.
        R 2 client kill type replica
        R 2 config set rdb-key-save-delay $old_delay

        # N must recover with a normal full sync from P this time.
        wait_replica_of 3 $primary0_id 500 100
        wait_node_synced 3 500 100
        wait_sync_from_replica_done 3 500 100

        assert {[get_info 0 sync_full] > $p0_sync_full_before}
        assert_equal none [get_info 3 sync_from_replica_phase]
        R 3 readonly
        assert_equal "seedval:1999" [R 3 get "{tag0}seed:1999"]
        assert_equal [R 0 dbsize] [R 3 dbsize]
    }

    test "FALLBACK - replica link drop during stream catch-up falls back to P" {
        if {![is_sync_from_replica_implemented]} {
            skip "sync-from-replica not implemented"
        }

        ensure_seed_dataset
        set old_delay [lindex [R 2 config get rdb-key-save-delay] 1]
        detach_node3
        R 3 config set cluster-prefer-sync-from-replica yes
        # With a socket-target BGSAVE the replica holds its buffered stream
        # until N acknowledges the loaded RDB, so pausing the replica during
        # the load keeps N in stream catch-up until the link is dropped.
        test_config_set {R 2} repl-diskless-sync yes
        test_config_set {R 2} rdb-key-save-delay 500
        # Slow N's RDB load and keep it answering INFO while loading.
        test_config_set {R 3} key-load-delay 100
        test_config_set {R 3} loading-process-events-interval-bytes 1024

        set primary0_id [R 0 cluster myid]
        R 3 cluster replicate $primary0_id

        wait_sync_from_replica_started 3
        wait_for_condition 100 100 {
            [get_info 2 rdb_bgsave_in_progress] == 1
        } else {
            fail "Replica did not start BGSAVE for the catch-up fallback test"
        }

        # Burst writes while the transfer is slowed so S holds a fat
        # buffered stream for N.
        for {set i 0} {$i < 1000} {incr i} {
            R 0 set "{tag0}catchup-fb:$i" "value:$i"
        }
        R 2 config set rdb-key-save-delay $old_delay

        # Freeze the replica while N loads the RDB. N then reaches the
        # stream catch-up phase and cannot leave it, since no stream byte
        # arrives. This is also the first explicit assertion of the phase
        # INFO field.
        wait_for_condition 500 20 {
            [getInfoProperty [set info [R 3 info all]] loading] == 1
        } else {
            fail "Node did not start loading the replica RDB"
        }
        assert_equal rdb_loading [getInfoProperty $info sync_from_replica_phase]
        set replica_pid [srv -2 pid]
        pause_process $replica_pid
        wait_for_condition 500 20 {
            [get_info 3 sync_from_replica_phase] eq "stream_catchup"
        } else {
            fail "Node did not reach stream catch-up (phase: [get_info 3 sync_from_replica_phase])"
        }

        # Drop the N<->S link mid catch-up: exercises the
        # replicationHandlePrimaryDisconnection -> abort fallback path.
        set lines [count_log_lines -3]
        R 3 client kill type master
        wait_for_log_messages -3 {"*aborting the sync, falling back to primary*"} $lines 1000 10
        resume_process $replica_pid

        wait_replica_of 3 $primary0_id 500 100
        wait_node_synced 3 500 100
        wait_sync_from_replica_done 3 500 100

        assert_equal "none" [get_info 3 sync_from_replica_phase]
        R 3 readonly
        for {set i 0} {$i < 1000} {incr i} {
            assert_equal "value:$i" [R 3 get "{tag0}catchup-fb:$i"]
        }
        assert_equal [R 0 dbsize] [R 3 dbsize]
    }

    test "FALLBACK - CLUSTER REPLICATE NO ONE mid-sync leaves a clean primary" {
        if {![is_sync_from_replica_implemented]} {
            skip "sync-from-replica not implemented"
        }

        ensure_seed_dataset
        set old_delay [lindex [R 2 config get rdb-key-save-delay] 1]
        detach_node3
        R 3 config set cluster-prefer-sync-from-replica yes
        test_config_set {R 2} rdb-key-save-delay 500

        set primary0_id [R 0 cluster myid]
        R 3 cluster replicate $primary0_id
        wait_sync_from_replica_started 3

        # Promote mid-sync: the promotion path must clear the guard flag.
        detach_node3
        R 2 config set rdb-key-save-delay $old_delay

        assert_equal none [get_info 3 sync_from_replica_phase] \
            "Guard flag must clear when leaving replica mode via NO ONE"
        assert_equal "master" [get_info 3 role]

        # The node must be able to replicate again afterward.
        R 3 cluster replicate $primary0_id
        wait_replica_of 3 $primary0_id
        wait_node_synced 3
        wait_sync_from_replica_done 3
        R 3 readonly
        assert_equal [R 0 dbsize] [R 3 dbsize]
    }

    test "FALLBACK - CLUSTER REPLICATE to another primary mid-sync supersedes the sync from a replica" {
        if {![is_sync_from_replica_implemented]} {
            skip "sync-from-replica not implemented"
        }

        ensure_seed_dataset
        set old_delay [lindex [R 2 config get rdb-key-save-delay] 1]
        detach_node3
        R 3 config set cluster-prefer-sync-from-replica yes
        test_config_set {R 2} rdb-key-save-delay 500

        set primary0_id [R 0 cluster myid]
        set primary1_id [R 1 cluster myid]
        R 3 cluster replicate $primary0_id
        wait_sync_from_replica_started 3

        # Re-point to the other shard's primary mid-sync: clusterSetPrimary
        # must discard the transient replica target.
        R 3 cluster replicate $primary1_id
        R 2 config set rdb-key-save-delay $old_delay

        wait_replica_of 3 $primary1_id 500 100
        wait_node_synced 3 500 100
        wait_sync_from_replica_done 3 500 100

        # P1 has no other replica, so this must be a normal sync from P1;
        # data must match P1's shard.
        R 1 set "{aaa}supersede-marker" "from_p1"
        set offset [get_info 1 master_repl_offset]
        wait_for_condition 100 100 {
            [get_info 3 master_repl_offset] >= $offset
        } else {
            fail "Node 3 did not replicate from primary 1 after supersede"
        }
        R 3 readonly
        assert_equal "from_p1" [R 3 get "{aaa}supersede-marker"]
    }

    test "FALLBACK - no eligible replica falls back to normal full sync from P" {
        if {![is_sync_from_replica_implemented]} {
            skip "sync-from-replica not implemented"
        }

        # Re-point node 3 at primary 1, whose shard has no other replica:
        # the feature must log the no-eligible-replica branch and use a
        # normal full sync from the primary.
        detach_node3
        R 3 config set cluster-prefer-sync-from-replica yes

        set p1_sync_full_before [get_info 1 sync_full]
        set lines [count_log_lines -3]
        set primary1_id [R 1 cluster myid]
        R 3 cluster replicate $primary1_id

        wait_for_log_messages -3 {"*no eligible replica*"} $lines 1000 10
        wait_replica_of 3 $primary1_id
        wait_node_synced 3

        assert {[get_info 1 sync_full] > $p1_sync_full_before}
        assert_equal none [get_info 3 sync_from_replica_phase]

        # Restore the suite's canonical topology (node 3 -> primary 0).
        detach_node3
        set primary0_id [R 0 cluster myid]
        R 3 cluster replicate $primary0_id
        wait_replica_of 3 $primary0_id
        wait_node_synced 3
        wait_sync_from_replica_done 3
    }

} ;# start_cluster

# ---------------------------------------------------------------------------
# Selection with multiple candidates. Separate topology: one shard
# with three replicas, so highest-offset selection is exercised with a real
# choice. Offsets between in-sync replicas are near-tied and the tie winner is
# unspecified, so the losing candidate is frozen (SIGSTOP) and P takes a write
# burst to engineer a deterministic offset gap.
# ---------------------------------------------------------------------------

# Return the replication offset that `observer` currently gossips for node
# `node_id`, per CLUSTER SHARDS.
proc observed_replication_offset {observer node_id} {
    foreach shard [R $observer cluster shards] {
        foreach node [dict get $shard nodes] {
            if {[dict get $node id] eq $node_id} {
                return [dict get $node replication-offset]
            }
        }
    }
    return -1
}

# A long node timeout keeps the frozen replica from being flagged PFAIL on
# slow runners (valgrind) before the selection runs.
start_cluster 1 3 {tags {external:skip cluster} overrides {cluster-node-timeout 15000 repl-ping-replica-period 1}} {

    test "SELECTION - joiner picks the replica with the highest gossip offset" {
        if {![is_sync_from_replica_implemented]} {
            skip "sync-from-replica not implemented"
        }

        # Topology: node 0 = primary; nodes 1, 2, 3 replicas of it.
        for {set i 0} {$i < 500} {incr i} {
            R 0 set "sel:$i" "value:$i"
        }
        wait_node_synced 1
        wait_node_synced 2

        set replica1_id [R 1 cluster myid]
        set replica2_id [R 2 cluster myid]
        set primary0_id [R 0 cluster myid]
        set node2_pid [srv -2 pid]

        # Freeze replica 2 so its gossiped offset stops advancing, then
        # push replica 1 ahead with a write burst.
        pause_process $node2_pid
        set frozen_offset [observed_replication_offset 3 $replica2_id]
        for {set i 0} {$i < 500} {incr i} {
            R 0 set "sel:gap:$i" "value:$i"
        }

        # Wait until the joiner-to-be observes replica 1 strictly ahead of
        # the frozen replica 2, so the selection has a deterministic winner.
        wait_for_condition 100 100 {
            [observed_replication_offset 3 $replica1_id] > $frozen_offset
        } else {
            fail "Gossip did not propagate replica 1's offset lead"
        }

        detach_node3
        R 3 config set cluster-prefer-sync-from-replica yes
        # The frozen replica must still be a candidate, so that the offset
        # comparison picks the winner rather than the failure flags.
        set node2 [cluster_get_node_by_id 3 $replica2_id]
        if {[cluster_has_flag $node2 fail?] || [cluster_has_flag $node2 fail]} {
            fail "Node 3 flagged the frozen replica ([dict get $node2 flags]) before the selection"
        }
        set lines [count_log_lines -3]
        R 3 cluster replicate $primary0_id

        # The selection log names the chosen replica.
        wait_for_log_messages -3 [list "*selected replica $replica1_id*"] $lines 1000 10

        wait_replica_of 3 $primary0_id
        wait_node_synced 3
        wait_sync_from_replica_done 3
        R 3 readonly
        assert_equal "value:499" [R 3 get "sel:gap:499"]

        # Let the frozen replica rejoin cleanly before the suite tears down.
        resume_process $node2_pid
        wait_node_synced 2
        wait_for_cluster_state ok
    }

} ;# start_cluster 1 3

# Offsets alone cannot show that a replica's dataset matches the primary.
# Exercise the rejection on the serving replica and its config history with a
# single candidate, so selection is deterministic.
start_cluster 1 2 {tags {external:skip cluster} overrides {cluster-node-timeout 3000 repl-ping-replica-period 1}} {
    set primary_id [R 0 cluster myid]
    R 1 readonly
    R 2 readonly
    wait_node_synced 1
    wait_node_synced 2

    foreach mode {writable writable-reverted evicting evicting-reverted} {
        test "ELIGIBILITY - Reject $mode replica snapshots" {
            # Start every case from an authoritative full sync.
            R 1 config set replica-read-only yes replica-ignore-maxmemory yes maxmemory 0
            R 1 cluster replicate no one
            R 1 cluster replicate $primary_id
            wait_node_synced 1
            R 0 flushall
            for {set i 0} {$i < 100} {incr i} {
                R 0 set "safety:$i" [string repeat x 8192]
            }
            wait_for_ofs_sync [srv 0 client] [srv -1 client]
            set evictions [get_info 1 evicted_keys]
            if {[string match writable* $mode]} {
                R 1 config set replica-read-only no
                R 1 flushall
                assert_equal 0 [R 1 exists safety:0]
            } else {
                R 1 config set replica-ignore-maxmemory no maxmemory-policy allkeys-lru maxmemory 1
                wait_for_condition 100 10 {
                    [get_info 1 evicted_keys] > $evictions && [R 1 dbsize] == 0
                } else {
                    fail "Replica did not evict its local dataset"
                }
            }
            assert_equal 1 [R 0 exists safety:0]
            if {[string match *reverted $mode]} {
                R 1 config set replica-read-only yes replica-ignore-maxmemory yes maxmemory 0
                set full_syncs [get_info 0 sync_full]
                R 1 client kill type primary
                wait_node_synced 1
                assert_equal $full_syncs [get_info 0 sync_full]
            }
            assert_error "*Replica snapshot is not consistent*" {R 1 replconf sync-from-replica $primary_id}

            R 2 cluster replicate no one
            R 2 config set cluster-prefer-sync-from-replica yes
            set primary_syncs [get_info 0 sync_full]
            set replica_syncs [get_info 1 sync_full]
            set lines [count_log_lines -2]
            R 2 cluster replicate $primary_id
            wait_node_synced 2
            wait_for_log_messages -2 [list "*replica rejected the request*"] $lines 1000 10
            assert {[get_info 0 sync_full] > $primary_syncs}
            assert_equal $replica_syncs [get_info 1 sync_full]
            for {set i 0} {$i < 100} {incr i} {
                assert_equal [R 0 get "safety:$i"] [R 2 get "safety:$i"]
            }
        }
    }

    test "ELIGIBILITY - Rejected request falls back to the primary" {
        R 1 config set replica-read-only yes replica-ignore-maxmemory yes maxmemory 0
        R 1 cluster replicate no one
        R 1 cluster replicate $primary_id
        wait_node_synced 1
        R 2 cluster replicate no one
        set primary_syncs [get_info 0 sync_full]
        set replica_syncs [get_info 1 sync_full]
        # Reject the handshake as an older or incompatible replica would.
        R 1 acl setuser default -replconf
        test_defer {R 1 acl setuser default +replconf}
        R 2 cluster replicate $primary_id
        wait_node_synced 2
        assert {[get_info 0 sync_full] > $primary_syncs}
        assert_equal $replica_syncs [get_info 1 sync_full]
        assert_equal [R 0 get safety:0] [R 2 get safety:0]
    }

    test "ELIGIBILITY - Authoritative full sync restores eligibility" {
        R 1 config set replica-read-only no
        R 1 flushall
        R 1 config set replica-read-only yes
        assert_error "*Replica snapshot is not consistent*" {R 1 replconf sync-from-replica $primary_id}
        R 1 cluster replicate no one
        R 1 cluster replicate $primary_id
        wait_node_synced 1
        set replica_id [R 1 cluster myid]
        wait_for_condition 100 20 {
            [observed_replication_offset 2 $replica_id] > 0 &&
            [get_observed_primary_id 2 $replica_id] eq $primary_id
        } else {
            fail "Restored eligibility did not propagate through gossip"
        }
        R 2 cluster replicate no one
        set primary_syncs [get_info 0 sync_full]
        set replica_syncs [get_info 1 sync_full]
        R 2 cluster replicate $primary_id
        wait_node_synced 2
        assert_equal $primary_syncs [get_info 0 sync_full]
        assert {[get_info 1 sync_full] > $replica_syncs}
        assert_equal [R 0 get safety:0] [R 2 get safety:0]
    }

    test "ELIGIBILITY - Unsafe config disconnects an accepted sync client" {
        set link [valkey [srv -1 host] [srv -1 port] 0 $::tls]
        test_defer {$link close}
        test_defer {R 1 config set replica-ignore-maxmemory yes}
        assert_equal OK [$link replconf sync-from-replica $primary_id]
        R 1 config set replica-ignore-maxmemory no
        assert_error "*" {$link ping}
        R 1 config set replica-ignore-maxmemory yes
        assert_error "*Replica snapshot is not consistent*" {R 1 replconf sync-from-replica $primary_id}
    }
}

start_cluster 1 2 {tags {external:skip cluster} overrides {cluster-node-timeout 3000 repl-ping-replica-period 1}} {
    test "ELIGIBILITY - Deferred old primary cannot bypass the eligibility check" {
        R 0 set deferred-safety-key authoritative
        wait_node_synced 1
        wait_node_synced 2
        wait_for_ofs_sync [srv 0 client] [srv -1 client]
        wait_for_ofs_sync [srv 0 client] [srv -2 client]
        set primary_id [R 0 cluster myid]
        set replica_id [R 1 cluster myid]
        wait_for_condition 100 20 {
            [observed_replication_offset 2 $replica_id] > 0
        } else {
            fail "Replica offset did not propagate through gossip"
        }
        R 1 config set replica-read-only no
        R 1 flushall
        assert_equal 0 [R 1 dbsize]
        assert_equal 1 [R 0 exists deferred-safety-key]
        R 2 config set cluster-prefer-sync-from-replica yes
        set lines [count_log_lines -2]

        # Keep the old primary alive through both the detach and reattach.
        # Its eventual free must not abort or downgrade the new replica link.
        R 2 multi
        R 2 debug force-free-primary-async 1
        R 2 cluster replicate no one
        R 2 debug force-free-primary-async 1
        R 2 cluster replicate $primary_id
        R 2 debug force-free-primary-async 0
        assert_equal {OK OK OK OK OK} [R 2 exec]
        wait_node_synced 2
        R 2 readonly
        assert_equal authoritative [R 2 get deferred-safety-key]
        wait_for_log_messages -2 [list "*replica rejected the request*"] $lines 1000 10
    }
}

# CLUSTER RESET forgets the primary node before it promotes myself, so it must
# discard a sync from a replica itself. Separate topology, since the reset node
# leaves the cluster.
start_cluster 1 2 {tags {external:skip cluster} overrides {cluster-node-timeout 3000 repl-ping-replica-period 1}} {
    test "FALLBACK - CLUSTER RESET mid-sync clears the sync-from-replica state" {
        set primary_id [R 0 cluster myid]
        for {set i 0} {$i < 2000} {incr i} {
            R 0 set "reset:$i" "value:$i"
        }
        wait_node_synced 1
        wait_node_synced 2

        R 2 cluster replicate no one
        R 2 config set cluster-prefer-sync-from-replica yes
        test_config_set {R 1} rdb-key-save-delay 500
        R 2 cluster replicate $primary_id
        wait_sync_from_replica_started 2

        set lines [count_log_lines -2]
        R 2 cluster reset soft

        assert_equal master [get_info 2 role]
        assert_equal none [get_info 2 sync_from_replica_phase]
        assert_error "*should send CLUSTER FAILOVER to a replica*" {R 2 cluster failover}
        verify_log_message -2 "*discarding the sync because the topology changed*" $lines
    }
}

# A failover does not end eligibility: the surviving replicas continue the
# same history with a partial resync. Separate topology: one shard with three
# replicas. Node 1 takes over, node 2 follows it, node 3 rejoins through node 2.
start_cluster 1 3 {tags {external:skip cluster} overrides {cluster-node-timeout 3000 repl-ping-replica-period 1}} {
    test "ELIGIBILITY - A replica stays eligible after a failover with a partial resync" {
        R 0 set failover-eligibility-key authoritative
        foreach idx {1 2 3} {
            wait_node_synced $idx
            wait_for_ofs_sync [srv 0 client] [srv -$idx client]
        }

        # Take the primary away for both tests, so it is not a candidate
        # later, and promote node 1 without it.
        pause_process_persistent [srv 0 pid]
        wait_for_condition 100 50 {
            [get_info 1 master_repl_offset] eq [get_info 2 master_repl_offset] &&
            [get_info 1 master_repl_offset] eq [get_info 3 master_repl_offset]
        } else {
            fail "The replicas did not reach the same offset"
        }
        R 1 cluster failover takeover
        wait_for_condition 100 100 {
            [get_info 1 role] eq {master}
        } else {
            fail "Node 1 did not take over"
        }
        set primary_id [R 1 cluster myid]
        foreach idx {2 3} {
            wait_replica_of $idx $primary_id
            wait_node_synced $idx
        }
        # Both followed with a partial resync, so node 2 did not become
        # eligible through a new full sync.
        assert_equal 0 [get_info 1 sync_full]

        set replica_id [R 2 cluster myid]
        R 3 cluster replicate no one
        wait_for_condition 100 100 {
            [observed_replication_offset 3 $replica_id] > 0 &&
            [get_observed_primary_id 3 $replica_id] eq $primary_id
        } else {
            fail "Node 3 does not see node 2 as a replica of the new primary"
        }
        R 3 config set cluster-prefer-sync-from-replica yes
        set replica_syncs [get_info 2 sync_full]
        R 3 cluster replicate $primary_id
        wait_replica_of 3 $primary_id
        wait_node_synced 3

        assert_equal 0 [get_info 1 sync_full]
        assert_equal [expr {$replica_syncs + 1}] [get_info 2 sync_full]
        R 3 readonly
        assert_equal authoritative [R 3 get failover-eligibility-key]
    }

    # Node 1 was eligible as a replica, then the primary, and is a replica
    # again after node 2 takes over. Node 3 rejoins through node 1.
    test "ELIGIBILITY - A replica stays eligible after it was the primary in between" {
        # Let the old primary rejoin before the suite tears down.
        test_defer {resume_process [srv 0 pid]}
        # A coordinated failover: node 1 stops at the offset node 2 reached,
        # so it can follow node 2 with a partial resync.
        R 2 cluster failover
        wait_for_condition 100 100 {
            [get_info 2 role] eq {master}
        } else {
            fail "Node 2 was not promoted"
        }
        set primary_id [R 2 cluster myid]
        set primary_syncs [get_info 2 sync_full]
        foreach idx {1 3} {
            wait_replica_of $idx $primary_id
            wait_node_synced $idx
        }
        assert_equal $primary_syncs [get_info 2 sync_full]

        set replica_id [R 1 cluster myid]
        R 3 cluster replicate no one
        wait_for_condition 100 100 {
            [observed_replication_offset 3 $replica_id] > 0 &&
            [get_observed_primary_id 3 $replica_id] eq $primary_id
        } else {
            fail "Node 3 does not see node 1 as a replica of the new primary"
        }
        set replica_syncs [get_info 1 sync_full]
        R 3 cluster replicate $primary_id
        wait_replica_of 3 $primary_id
        wait_node_synced 3

        assert_equal $primary_syncs [get_info 2 sync_full]
        assert_equal [expr {$replica_syncs + 1}] [get_info 1 sync_full]
        R 3 readonly
        assert_equal authoritative [R 3 get failover-eligibility-key]
    }
}
