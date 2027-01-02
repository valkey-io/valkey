# Source must not ACK a write that applying SLOT_CHANGE will delete.
# The grant-window tests stall SLOT_CHANGE and attempt writes after export
# timeout or cancellation, then resume Raft. Pre-grant failure must not stick
# a write pause.
source tests/support/cluster_raft.tcl

proc raft_migration_state {idx} {
    set m [lindex [R $idx CLUSTER GETSLOTMIGRATIONS] 0]
    if {[dict exists $m state]} { return [dict get $m state] }
    return ""
}

proc raft_begin_handoff {src dst slot key} {
    assert_equal OK [R $src SET $key before]
    R $dst DEBUG SLOTMIGRATION PREVENT-FAILOVER 1
    test_defer [list R $dst DEBUG SLOTMIGRATION PREVENT-FAILOVER 0]
    R $src CLUSTER MIGRATESLOTS SLOTSRANGE $slot $slot NODE [R $dst CLUSTER MYID]
    wait_for_condition 100 10 {
        [raft_migration_state $dst] eq "failover-granted"
    } else {
        fail "Target did not get failover-granted ([raft_migration_state $dst])"
    }
}

proc raft_handoff_write {src key} {
    after 2500
    set writer [valkey_deferring_client [expr {-$src}]]
    test_defer [list $writer close]
    $writer CLIENT ID
    set writer_id [$writer read]
    $writer SET $key after
    wait_for_condition 100 10 {
        [string match "*cmd=set*" [R $src CLIENT LIST ID $writer_id]]
    } else {
        fail "Source did not process the handoff-window write"
    }
    return $writer
}

proc raft_assert_write_not_lost {writer dst key} {
    wait_for_condition 100 50 {
        [raft_migration_state $dst] eq "success"
    } else {
        fail "Target did not finish the slot handoff ([raft_migration_state $dst])"
    }
    if {![catch {$writer read} reply]} {
        assert_equal OK $reply
        assert_equal after [R $dst GET $key] "Source acknowledged a write lost during slot handoff"
    } else {
        assert_equal before [R $dst GET $key] "Target lost imported data during slot handoff"
    }
}

start_cluster 3 0 {tags {external:skip cluster} overrides {cluster-protocol raft cluster-node-timeout 60000 cluster-manual-failover-timeout 500}} {
    assert_equal leader [CI 0 cluster_raft_role]

    test "Raft: pre-grant export failure does not stick a write pause" {
        # Hold the source at REQUEST-PAUSE until the target is frozen, then
        # let it pause. The target cannot REQUEST-FAILOVER while asleep, so
        # cancel happens in FAILOVER_PAUSED, where SLOT_CHANGE cannot follow.
        set src 2
        set dst 0
        set slot 16383
        set key "{6ZJ}:handoff"
        assert_equal $slot [R $src CLUSTER KEYSLOT $key]
        assert_equal OK [R $src SET $key before]
        R $src DEBUG SLOTMIGRATION PREVENT-PAUSE 1
        test_defer {R $src DEBUG SLOTMIGRATION PREVENT-PAUSE 0}
        set sleeper [valkey_deferring_client [expr {-$dst}]]
        test_defer [list $sleeper close]
        R $src CLUSTER MIGRATESLOTS SLOTSRANGE $slot $slot NODE [R $dst CLUSTER MYID]
        wait_for_condition 100 10 {
            [raft_migration_state $dst] eq "waiting-for-paused"
        } else {
            fail "Target did not request pause ([raft_migration_state $dst])"
        }
        $sleeper DEBUG SLEEP 2
        R $src DEBUG SLOTMIGRATION PREVENT-PAUSE 0
        wait_for_condition 100 10 {
            [raft_migration_state $src] eq "failover-paused"
        } else {
            fail "Source did not pause ([raft_migration_state $src])"
        }
        assert_equal failover-paused [raft_migration_state $src]
        R $src CLUSTER CANCELSLOTMIGRATIONS
        wait_for_condition 100 10 {
            [raft_migration_state $src] in {failed cancelled}
        } else {
            fail "Source did not cancel ([raft_migration_state $src])"
        }
        $sleeper read

        set src_id [R $src CLUSTER MYID]
        for {set i 0} {$i < 3} {incr i} {
            R $i DEBUG DISABLE-CLUSTER-RECONNECTION 1
            test_defer [list R $i DEBUG DISABLE-CLUSTER-RECONNECTION 0]
        }
        for {set i 0} {$i < 3} {incr i} {
            if {$i == $src} continue
            R $src DEBUG CLUSTERLINK KILL all [R $i CLUSTER MYID]
            R $i DEBUG CLUSTERLINK KILL all $src_id
        }
        wait_for_condition 50 20 {
            [s -$src paused_reason] eq "none"
        } else {
            fail "Raft re-paused writes after a pre-grant failure ([s -$src paused_reason])"
        }
        assert_equal OK [R $src SET $key after]
    }
}

start_cluster 2 2 {tags {external:skip cluster} overrides {cluster-protocol raft cluster-voter yes cluster-node-timeout 60000}} {
    test "Raft: a stale import fails instead of retrying a granted handoff" {
        set key "{6ZJ}:handoff"
        raft_begin_handoff 1 0 16383 $key

        # Hold a change to the destination shard in the log until the leader
        # has rejected the import's SLOT_CHANGE against the pending epoch.
        set attach [valkey_deferring_client -2]
        test_defer [list $attach close]
        set lines [count_log_lines 0]
        foreach i {1 3} {pause_process [srv -$i pid]}
        $attach CLUSTER REPLICATE [R 0 CLUSTER MYID]
        wait_for_log_messages 0 {"*Leader appended proposed SET_REPLICA_OF*"} $lines 100 20
        R 0 DEBUG SLOTMIGRATION PREVENT-FAILOVER 0
        wait_for_log_messages 0 {"*rejecting SLOT_CHANGE*stale shard epoch*"} $lines 100 20
        foreach i {1 3} {resume_process [srv -$i pid]}

        assert_equal OK [$attach read]
        wait_for_condition 100 50 {
            [raft_migration_state 0] eq "failed"
        } else {
            fail "Unexpected import result: [R 0 CLUSTER GETSLOTMIGRATIONS]"
        }
        assert_equal "slot ownership commit failed" [dict get [lindex [R 0 CLUSTER GETSLOTMIGRATIONS] 0] message]
        assert_equal before [R 1 GET $key]
    }
} continuous_slot_allocation no_replica_allocation

start_cluster 4 0 {tags {external:skip cluster} overrides {cluster-protocol raft cluster-voter yes cluster-node-timeout 60000 cluster-manual-failover-timeout 500}} {
    assert_equal leader [CI 0 cluster_raft_role]

    test "Raft: partitioned source does not ACK writes lost to SLOT_CHANGE" {
        # Follower source: quorum commits without this node applying.
        set src 3
        set dst 0
        set slot 16383
        set key "{6ZJ}:handoff"
        assert_equal $slot [R $src CLUSTER KEYSLOT $key]
        raft_begin_handoff $src $dst $slot $key

        set src_id [R $src CLUSTER MYID]
        for {set i 0} {$i < 4} {incr i} {
            R $i DEBUG DISABLE-CLUSTER-RECONNECTION 1
            test_defer [list R $i DEBUG DISABLE-CLUSTER-RECONNECTION 0]
        }
        for {set i 0} {$i < 4} {incr i} {
            if {$i == $src} continue
            R $src DEBUG CLUSTERLINK KILL all [R $i CLUSTER MYID]
            R $i DEBUG CLUSTERLINK KILL all $src_id
        }
        R $dst DEBUG SLOTMIGRATION PREVENT-FAILOVER 0
        wait_for_condition 100 10 {
            [raft_migration_state $dst] eq "success"
        } else {
            fail "Quorum did not commit the handoff ([raft_migration_state $dst])"
        }
        set committed [CI $dst cluster_raft_commit_index]
        assert {$committed > [CI $src cluster_raft_last_applied]}
        assert_equal before [R $dst GET $key]

        set writer [raft_handoff_write $src $key]
        for {set i 0} {$i < 4} {incr i} {R $i DEBUG DISABLE-CLUSTER-RECONNECTION 0}
        wait_for_condition 100 50 {
            [CI $src cluster_raft_last_applied] >= $committed
        } else {
            fail "Source did not apply the committed slot handoff"
        }
        raft_assert_write_not_lost $writer $dst $key
    }

    foreach {slot key cancel_export name} {
        0 06S 0 {Raft: leader source does not ACK writes while SLOT_CHANGE is uncommitted}
        1 Qi 1 {Raft: cancelling an export cannot release a pending slot handoff pause}
    } {
        test $name {
            # Leader source: entry is in the local log, but sleeping voters withhold ACK.
            set src 0
            set dst 2
            assert_equal $slot [R $src CLUSTER KEYSLOT $key]
            raft_begin_handoff $src $dst $slot $key

            set sleepers {}
            foreach i {1 3} {
                set c [valkey_deferring_client [expr {-$i}]]
                test_defer [list $c close]
                $c DEBUG SLEEP 6
                lappend sleepers $c
            }
            after 200
            set log_before [CI $src cluster_raft_log_entries]
            set commit_before [CI $src cluster_raft_commit_index]
            R $dst DEBUG SLOTMIGRATION PREVENT-FAILOVER 0
            wait_for_condition 100 10 {
                [CI $src cluster_raft_log_entries] > $log_before &&
                [CI $src cluster_raft_commit_index] == $commit_before
            } else {
                fail "Leader did not keep SLOT_CHANGE uncommitted"
            }

            if {$cancel_export} {
                set writer [valkey_deferring_client [expr {-$src}]]
                test_defer [list $writer close]
                # Process cancellation and SET without another beforeSleep in between.
                set fd [$writer channel]
                puts -nonewline $fd "CLUSTER CANCELSLOTMIGRATIONS\r\nSET $key after\r\n"
                flush $fd
                assert_equal OK [$writer read]
            } else {
                set writer [raft_handoff_write $src $key]
            }
            assert_equal $commit_before [CI $src cluster_raft_commit_index]
            assert_equal awaiting-cluster-commit [raft_migration_state $dst]
            foreach c $sleepers {$c read}
            wait_for_condition 100 50 {
                [CI $src cluster_raft_last_applied] > $commit_before
            } else {
                fail "Leader did not apply the slot handoff after followers woke"
            }
            raft_assert_write_not_lost $writer $dst $key
        }
    }
}

proc raft_last_slot_on_node_3 {masters replicas} {
    R 0 CLUSTER ADDSLOTSRANGE 0 16382
    R 3 CLUSTER ADDSLOTS 16383
}

start_cluster 4 0 {tags {external:skip cluster} overrides {cluster-protocol raft cluster-voter yes cluster-node-timeout 60000 cluster-manual-failover-timeout 500}} {
    test "Raft: a source removed before it learns the slot handoff resumes writes" {
        set src 3
        set dst 0
        set src_id [R $src CLUSTER MYID]
        raft_begin_handoff $src $dst 16383 "{6ZJ}:handoff"

        # The source hands off its last slot, and is removed while it's cut off.
        # Before that, it acks an entry that it never learns is committed.
        for {set i 0} {$i < 4} {incr i} {
            R $i DEBUG DISABLE-CLUSTER-RECONNECTION 1
            test_defer [list R $i DEBUG DISABLE-CLUSTER-RECONNECTION 0]
        }
        foreach i {1 2} {pause_process [srv -$i pid]}
        R 0 CONFIG SET cluster-announce-hostname host-0
        wait_for_condition 100 10 {
            [CI $src cluster_raft_log_entries] > [CI $src cluster_raft_last_applied]
        } else {
            fail "The source didn't get the entry"
        }
        for {set i 0} {$i < 4} {incr i} {
            if {$i == $src} continue
            if {$i != 0} {resume_process [srv -$i pid]}
            R $src DEBUG CLUSTERLINK KILL all [R $i CLUSTER MYID]
            R $i DEBUG CLUSTERLINK KILL all $src_id
        }
        R $dst DEBUG SLOTMIGRATION PREVENT-FAILOVER 0
        wait_for_condition 100 10 {
            [raft_migration_state $dst] eq "success"
        } else {
            fail "Quorum did not commit the handoff ([raft_migration_state $dst])"
        }
        assert_equal OK [R 0 CLUSTER FORGET $src_id]
        assert_equal slot_migration_in_progress [s -$src paused_reason]

        for {set i 0} {$i < 4} {incr i} {R $i DEBUG DISABLE-CLUSTER-RECONNECTION 0}
        wait_for_condition 100 50 {
            [CI $src cluster_size] == 0 && [s -$src paused_reason] eq "none"
        } else {
            fail "Writes are still paused ([s -$src paused_reason], size [CI $src cluster_size])"
        }

        # The node can be emptied, reset and used again.
        assert_equal failed [raft_migration_state $src]
        assert_equal OK [R $src FLUSHALL]
        assert_equal OK [R $src CLUSTER RESET]
    }
} raft_last_slot_on_node_3
