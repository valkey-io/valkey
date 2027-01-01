# Check that slaves are reconfigured at a latter time if they are partitioned.
#
# Here we should test:
# 1) That slaves point to the new master after failover.
# 2) That partitioned slaves point to new master when they are partitioned
#    away during failover and return at a latter time.

source "../tests/includes/init-tests.tcl"

proc 02_test_slaves_replication {} {
    uplevel 1 {
        test "Check that slaves replicate from current primary" {
            set master_port [RPort $master_id]
            foreach_valkey_id id {
                if {$id == $master_id} continue
                if {[instance_is_killed valkey $id]} continue
                wait_for_condition 1000 50 {
                    ([RI $id master_port] == $master_port) &&
                    ([RI $id master_link_status] eq {up})
                } else {
                    fail "Valkey slave $id is replicating from wrong master"
                }
            }
        }
    }
}

proc 02_crash_and_failover {} {
    uplevel 1 {
        test "Crash the primary and force a failover" {
            set old_port [RPort $master_id]
            set addr [S 0 SENTINEL GET-PRIMARY-ADDR-BY-NAME mymaster]
            assert {[lindex $addr 1] == $old_port}
            kill_instance valkey $master_id
            foreach_sentinel_id id {
                wait_for_condition 1000 50 {
                    [lindex [S $id SENTINEL GET-PRIMARY-ADDR-BY-NAME mymaster] 1] != $old_port
                } else {
                    fail "At least one Sentinel did not receive failover info"
                }
            }
            restart_instance valkey $master_id
            set addr [S 0 SENTINEL GET-PRIMARY-ADDR-BY-NAME mymaster]
            set master_id [get_instance_id_by_port valkey [lindex $addr 1]]
        }
    }
}

02_test_slaves_replication
02_crash_and_failover

foreach_sentinel_id id {
    S $id sentinel debug info-period 100
    S $id sentinel debug default-down-after 1000
    S $id sentinel debug publish-period 100
}

02_test_slaves_replication

test "Kill a slave instance" {
    foreach_valkey_id id {
        if {$id == $master_id} continue
        set killed_slave_id $id
        kill_instance valkey $id
        break
    }
}

02_crash_and_failover
02_test_slaves_replication

test "Wait for failover to end" {
    set inprogress 1
    while {$inprogress} {
        set inprogress 0
        foreach_sentinel_id id {
            if {[dict exists [S $id SENTINEL PRIMARY mymaster] failover-state]} {
                incr inprogress
            }
        }
        if {$inprogress} {after 100}
    }
}

test "Restart killed slave and test replication of slaves again..." {
    restart_instance valkey $killed_slave_id
}

# Now we check if the slave rejoining the partition is reconfigured even
# if the failover finished.
02_test_slaves_replication

test "Unresponsive replica does not block remaining replicas under parallel-syncs 1" {
    set scale [expr {$::valgrind ? 4 : 1}]
    set failover_timeout [expr {20000 * $scale}]

    foreach_sentinel_id id {
        set primary_info [S $id SENTINEL PRIMARY mymaster]
        set orig_down_after [dict get $primary_info down-after-milliseconds]
        set orig_parallel_syncs [dict get $primary_info parallel-syncs]
        set orig_failover_timeout [dict get $primary_info failover-timeout]

        S $id sentinel debug info-period 200
        S $id sentinel debug publish-period 200
        S $id sentinel debug default-down-after 10000
        S $id sentinel debug slave-reconf-timeout 500
        S $id sentinel set mymaster down-after-milliseconds 10000
        S $id sentinel set mymaster parallel-syncs 1
        S $id sentinel set mymaster failover-timeout $failover_timeout

        # Restore settings that were active prior to this test (lines 53-55 set 100/100/1000).
        test_defer [list S $id sentinel debug info-period 100]
        test_defer [list S $id sentinel debug publish-period 100]
        test_defer [list S $id sentinel debug default-down-after 1000]
        test_defer [list S $id sentinel debug slave-reconf-timeout 10000]
        test_defer [list S $id sentinel set mymaster down-after-milliseconds $orig_down_after]
        test_defer [list S $id sentinel set mymaster parallel-syncs $orig_parallel_syncs]
        test_defer [list S $id sentinel set mymaster failover-timeout $orig_failover_timeout]
    }

    # Pick a single replica eligible for promotion; mark the remaining replicas
    # non-promotable so failover deterministically promotes $promoted_id.
    set promoted_id -1
    foreach_valkey_id id {
        if {$id == $master_id} continue
        if {$promoted_id == -1} {
            set promoted_id $id
            test_config_set [list R $id] replica-priority 100
        } else {
            test_config_set [list R $id] replica-priority 0
        }
    }
    set promoted_port [RPort $promoted_id]

    wait_for_condition [expr {300 * $scale}] 50 {
        [catch {
            set replicas [S 0 SENTINEL REPLICAS mymaster]
            assert {[llength $replicas] == 4}
            foreach r $replicas {
                set rid [get_instance_id_by_port valkey [dict get $r port]]
                if {$rid == $promoted_id} {
                    assert {[dict get $r slave-priority] == 100}
                } else {
                    assert {[dict get $r slave-priority] == 0}
                }
            }
        }] == 0
    } else {
        fail "Sentinels did not observe updated replica priorities"
    }

    # Sentinel 0 iterates its replicas dictionary in the same order returned by
    # SENTINEL REPLICAS. Pause the first non-promoted replica in that order and
    # assert that it enters SRI_RECONF_SENT and times out before the healthy
    # replica reconfigures, well before failover-timeout (20s).
    set non_promoted_ids {}
    foreach r [S 0 SENTINEL REPLICAS mymaster] {
        set rid [get_instance_id_by_port valkey [dict get $r port]]
        if {$rid != $promoted_id} {
            lappend non_promoted_ids $rid
        }
    }
    set paused_id [lindex $non_promoted_ids 0]
    set healthy_id [lindex $non_promoted_ids end]
    set paused_port [RPort $paused_id]
    set paused_pid [get_instance_attrib valkey $paused_id pid]

    set log_fds {}
    set sentinel_logs ""
    foreach_sentinel_id id {
        set fd [open "sentinel_${id}/log.txt" r]
        seek $fd 0 end
        lappend log_fds $fd
        test_defer [list close $fd]
    }

    test_defer [list resume_process $paused_pid]
    pause_process $paused_pid

    wait_for_condition [expr {300 * $scale}] 50 {
        [catch {S 0 SENTINEL FAILOVER mymaster}] == 0
    } else {
        fail "Sentinel manual failover could not start"
    }

    wait_for_condition [expr {160 * $scale}] 50 {
        [catch {
            foreach fd $log_fds {
                append sentinel_logs [read $fd]
            }
            assert_match "*-slave-reconf-sent-timeout slave * $paused_port @ *" $sentinel_logs
        }] == 0
    } else {
        fail "Paused replica $paused_id ($paused_port) never emitted -slave-reconf-sent-timeout"
    }
    assert_match "*+slave-reconf-sent slave * $paused_port @ *" $sentinel_logs

    wait_for_condition [expr {160 * $scale}] 50 {
        ([RI $healthy_id master_port] == $promoted_port) &&
        ([RI $healthy_id master_link_status] eq {up})
    } else {
        fail "Healthy replica $healthy_id was blocked past slave-reconf-timeout"
    }

    resume_process $paused_pid

    wait_for_condition [expr {200 * $scale}] 50 {
        ([RI $paused_id master_port] == $promoted_port) &&
        ([RI $paused_id master_link_status] eq {up})
    } else {
        fail "Resumed replica $paused_id did not reconfigure to new primary"
    }

    set master_id $promoted_id
}
