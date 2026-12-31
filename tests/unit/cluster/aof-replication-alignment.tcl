# Cluster tests for primary-only AOF replication alignment
# (aof-replication-alignment yes).

proc wait_for_alignment {idx state} {
    wait_for_condition [expr {$::valgrind ? 500 : 100}] 50 {
        [s -$idx aof_replication_alignment_state] eq $state
    } else {
        fail "aof_replication_alignment_state of node $idx is [s -$idx aof_replication_alignment_state], not $state"
    }
}

proc wait_for_link {idx} {
    wait_for_condition 100 100 {
        [s -$idx role] eq {slave} && [s -$idx master_link_status] eq {up}
    } else {
        fail "Node $idx isn't connected to its primary"
    }
}

set overrides {
    appendonly yes appendfsync always aof-replication-alignment yes
    repl-ping-replica-period 3600 repl-diskless-sync-delay 0
}

start_cluster 3 2 [list tags {external:skip cluster needs:debug} overrides $overrides] {
    # Node 0 has slot 0 and replica 3, and node 1 has replica 4.
    set key "{06S}k"

    test "Restarted cluster replica stays suspended and does not enter replication alignment" {
        R 0 set $key 1
        wait_for_ofs_sync [Rn 0] [Rn 3]
        assert_equal active [s 0 aof_replication_alignment_state]
        assert_equal suspended [s -3 aof_replication_alignment_state]
        R 3 bgrewriteaof
        waitForBgrewriteaof [Rn 3]
        set full [s 0 sync_full]
        restart_server -3 true false
        wait_for_link 3
        assert_equal suspended [s -3 aof_replication_alignment_state]
        assert_equal $full [s 0 sync_full]
        assert_equal 1 [s 0 sync_partial_ok]
        assert_equal [R 0 debug digest] [R 3 debug digest]
    }

    test "Loading an aligned AOF doesn't change the slot configuration" {
        R 0 set $key 1
        set dir [lindex [R 0 config get dir] 1]
        set nodes_conf $dir/[lindex [R 0 config get cluster-config-file] 1]
        file copy $nodes_conf $nodes_conf.old
        R 0 cluster setslot 0 migrating [R 1 cluster myid]
        assert_equal 1 [llength [get_open_slots 0]]
        wait_for_ofs_sync [Rn 0] [Rn 3]
        set found_setslot 0
        foreach incr_file [glob $dir/appendonlydir/*.incr.aof] {
            if {[string match -nocase "*SETSLOT*" [read_binary_file $incr_file]]} {
                set found_setslot 1
                break
            }
        }
        assert_equal 1 $found_setslot

        sigkill_server 0
        file rename -force $nodes_conf.old $nodes_conf
        restart_server 0 true false
        assert_equal 0 [llength [get_open_slots 0]]
        wait_for_cluster_state ok
        assert_equal 1 [R 0 get $key]
        wait_for_link 3
        R 0 cluster setslot 0 stable
    }

    test "Atomic slot import suspends replication alignment until a clean rewrite" {
        R 0 set $key 1
        assert_equal active [s -1 aof_replication_alignment_state]
        test_defer {catch {R 0 debug slotmigration prevent-pause 0}}
        R 0 debug slotmigration prevent-pause 1
        R 0 cluster migrateslots slotsrange 0 0 node [R 1 cluster myid]
        wait_for_alignment 1 suspended
        R 0 incr $key
        R 0 debug slotmigration prevent-pause 0
        wait_for_condition [expr {$::valgrind ? 1000 : 100}] 100 {
            [catch {R 1 get $key} value] == 0 && $value == 2
        } else {
            fail "Slot wasn't migrated: $value"
        }
        wait_for_cluster_propagation
        R 1 incr $key
        assert_equal suspended [s -1 aof_replication_alignment_state]
        R 1 bgrewriteaof
        waitForBgrewriteaof [Rn 1]
        wait_for_alignment 1 active
        R 1 incr $key

        wait_for_ofs_sync [Rn 1] [Rn 4]
        assert_equal [R 1 debug digest] [R 4 debug digest]
        sigkill_server -1
        restart_server -1 true false
        wait_for_cluster_state ok
        assert_equal 4 [R 1 get $key]
        wait_for_link 4
        assert_equal 0 [s -1 sync_full]
        assert_equal 1 [s -1 sync_partial_ok]
        assert_equal [R 1 debug digest] [R 4 debug digest]
    }

    test "Aligned primary AOF has the whole stream after SHUTDOWN FAILOVER" {
        set replid [s -1 master_replid]
        catch {R 1 shutdown failover}
        wait_for_condition 100 100 {
            [s -4 role] eq {master}
        } else {
            fail "Node 4 did not become primary after SHUTDOWN FAILOVER"
        }
        assert_equal suspended [s -4 aof_replication_alignment_state]
        set end [expr {[s -4 second_repl_offset] - 1}]
        set loglines [count_log_lines -1]
        restart_server -1 true false
        verify_log_message -1 "*Restored replication ID $replid and offset $end from*" $loglines
        wait_for_link 1
        assert_equal suspended [s -1 aof_replication_alignment_state]
        assert_equal [R 4 debug digest] [R 1 debug digest]
    }
}
