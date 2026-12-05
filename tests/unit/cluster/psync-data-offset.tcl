source tests/support/cluster.tcl

# Verify REPLCONF data-offset in cluster mode, exercising:
# - the cluster handshake transition REPL_STATE_RECEIVE_NODEID_REPLY ->
#   REPL_STATE_RECEIVE_DATA_OFFSET_REPLY -> REPL_STATE_SEND_PSYNC
# - CLUSTER SETSLOT (replicated via forceCommandPropagation) as a non-data command
# - trailing PING vs real writes followed by CLUSTER SETSLOT after RDB save.
start_cluster 2 2 {tags {external:skip cluster} overrides {save "" repl-ping-replica-period 3600 cluster-replica-no-failover yes}} {
    # Find a key owned by primary 0 (slots 0..8191), avoiding slot 0 which is
    # used for CLUSTER SETSLOT MIGRATING below.
    proc find_primary0_key {primary prefix} {
        for {set i 0} {$i < 1000} {incr i} {
            set k "${prefix}_${i}"
            set s [$primary cluster keyslot $k]
            if {$s > 0 && $s < 8192} {
                return $k
            }
        }
        fail "Could not find a key in primary 0 slots"
    }

    test "Cluster replica partially resyncs after trailing CLUSTER SETSLOT" {
        wait_for_cluster_state ok
        set primary [srv 0 client]
        set peer [srv -1 client]
        set replica [srv -2 client]
        wait_for_condition 50 1000 {
            [status $replica master_link_status] eq "up"
        } else {
            fail "Replica didn't sync"
        }

        set k1 [find_primary0_key $primary setslot_k1]
        $primary set $k1 v1
        wait_for_ofs_sync $primary $replica
        set save_off [status $primary master_repl_offset]
        $primary save

        # CLUSTER SETSLOT is force-replicated to online replicas (8.0+) without
        # mutating the dataset, so it must not advance data_reploff.
        set peer_id [$peer cluster myid]
        $primary cluster setslot 0 migrating $peer_id
        wait_for_ofs_sync $primary $replica
        assert {[status $replica master_repl_offset] > $save_off}

        restart_server 0 true false true now
        set primary [srv 0 client]
        set expected_replid [status $primary master_replid]
        wait_for_condition 50 1000 {
            [status $replica master_link_status] eq "up" &&
            [status $replica master_replid] eq $expected_replid
        } else {
            fail "Cluster replica didn't reconnect and rewind after CLUSTER SETSLOT"
        }
        wait_for_cluster_state ok

        assert_equal 0 [status $primary sync_full]
        assert_equal 1 [status $primary sync_partial_ok]
        assert_equal $save_off [status $primary master_repl_offset]
        assert_equal $save_off [status $replica master_repl_offset]

        # Clear migrating state on slot 0 and verify post-rewind replication works.
        $primary cluster setslot 0 stable
        set k2 [find_primary0_key $primary setslot_k2]
        $primary set $k2 v2
        wait_for_ofs_sync $primary $replica
        $replica readonly
        assert_equal v2 [$replica get $k2]
    }

    test "Cluster replica partially resyncs after trailing PING" {
        set primary [srv 0 client]
        set replica [srv -2 client]
        set k1 [find_primary0_key $primary ping_k1]
        $primary set $k1 v1
        wait_for_ofs_sync $primary $replica
        set save_off [status $primary master_repl_offset]
        $primary save

        $primary config set repl-ping-replica-period 1
        set pre_ping_off [status $primary master_repl_offset]
        wait_for_condition 50 1000 {
            [status $primary master_repl_offset] > $pre_ping_off
        } else {
            fail "Primary didn't send PING"
        }
        wait_for_ofs_sync $primary $replica
        assert {[status $replica master_repl_offset] > $save_off}

        restart_server 0 true false true now
        set primary [srv 0 client]
        set expected_replid [status $primary master_replid]
        wait_for_condition 50 1000 {
            [status $replica master_link_status] eq "up" &&
            [status $replica master_replid] eq $expected_replid
        } else {
            fail "Cluster replica didn't reconnect and rewind after PING"
        }
        wait_for_cluster_state ok

        assert_equal 0 [status $primary sync_full]
        assert_equal 1 [status $primary sync_partial_ok]
        assert_equal $save_off [status $primary master_repl_offset]
        assert_equal $save_off [status $replica master_repl_offset]

        set k2 [find_primary0_key $primary ping_k2]
        $primary set $k2 v2
        wait_for_ofs_sync $primary $replica
        $replica readonly
        assert_equal v2 [$replica get $k2]
    }

    test "Cluster replica falls back to full sync when real write and trailing CLUSTER SETSLOT follow RDB save" {
        set primary [srv 0 client]
        set peer [srv -1 client]
        set replica [srv -2 client]
        $primary save
        set lost_k [find_primary0_key $primary lost_k]
        $primary set $lost_k v_lost
        wait_for_ofs_sync $primary $replica
        set after_write_off [status $replica master_repl_offset]

        # Follow the write with a replicated non-data CLUSTER SETSLOT so the
        # replica has data_reploff < reploff and actually sends REPLCONF data-offset.
        $primary cluster setslot 0 migrating [$peer cluster myid]
        wait_for_ofs_sync $primary $replica
        assert {[status $replica master_repl_offset] > $after_write_off}

        restart_server 0 true false true now
        set primary [srv 0 client]
        set expected_replid [status $primary master_replid]
        wait_for_condition 50 1000 {
            [status $replica master_link_status] eq "up" &&
            [status $replica master_replid] eq $expected_replid
        } else {
            fail "Cluster replica didn't full-resync"
        }
        wait_for_cluster_state ok

        assert_equal 1 [status $primary sync_full]
        assert_equal 1 [status $primary sync_partial_err]
        $primary cluster setslot 0 stable
        $replica readonly
        assert_equal "" [$replica get $lost_k]
    }
}
