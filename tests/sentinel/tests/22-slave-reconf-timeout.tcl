# Test that an unresponsive replica in SRI_RECONF_SENT times out after
# slave-reconf-timeout even when parallel-syncs is 1, unblocking the remaining
# replicas before failover-timeout expires.

source "../tests/includes/init-tests.tcl"

foreach_sentinel_id id {
    S $id sentinel debug info-period 200
    S $id sentinel debug publish-period 200
    S $id sentinel debug default-down-after 2000
    S $id sentinel debug slave-reconf-timeout 500
    S $id sentinel set mymaster down-after-milliseconds 2000
    S $id sentinel set mymaster parallel-syncs 1
    S $id sentinel set mymaster failover-timeout 20000
}

test "Unresponsive replica does not block remaining replicas under parallel-syncs 1" {
    # Pick a single replica eligible for promotion; mark the remaining replicas
    # non-promotable so failover deterministically promotes $promoted_id.
    set promoted_id -1
    foreach_valkey_id id {
        if {$id == $master_id} continue
        if {$promoted_id == -1} {
            set promoted_id $id
            R $id config set replica-priority 100
        } else {
            R $id config set replica-priority 0
        }
    }
    set promoted_port [RPort $promoted_id]

    wait_for_condition 300 50 {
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
    # assert a subsequent healthy replica is reconfigured well before
    # failover-timeout (20s).
    set non_promoted_ids {}
    foreach r [S 0 SENTINEL REPLICAS mymaster] {
        set rid [get_instance_id_by_port valkey [dict get $r port]]
        if {$rid != $promoted_id} {
            lappend non_promoted_ids $rid
        }
    }
    set paused_id [lindex $non_promoted_ids 0]
    set healthy_id [lindex $non_promoted_ids end]
    set paused_pid [get_instance_attrib valkey $paused_id pid]

    pause_process $paused_pid

    wait_for_condition 300 50 {
        [catch {S 0 SENTINEL FAILOVER mymaster}] == 0
    } else {
        resume_process $paused_pid
        fail "Sentinel manual failover could not start"
    }

    set start_ms [clock milliseconds]
    wait_for_condition 160 50 {
        ([RI $healthy_id master_port] == $promoted_port) &&
        ([RI $healthy_id master_link_status] eq {up})
    } else {
        resume_process $paused_pid
        fail "Healthy replica $healthy_id was blocked past slave-reconf-timeout"
    }
    set elapsed_ms [expr {[clock milliseconds] - $start_ms}]
    assert {$elapsed_ms < 10000}

    resume_process $paused_pid

    wait_for_condition 200 50 {
        ([RI $paused_id master_port] == $promoted_port) &&
        ([RI $paused_id master_link_status] eq {up})
    } else {
        fail "Resumed replica $paused_id did not reconfigure to new primary"
    }

    # Update $master_id and restore defaults for subsequent tests.
    set master_id $promoted_id
    foreach_valkey_id id {
        R $id config set replica-priority 100
    }
    foreach_sentinel_id id {
        S $id sentinel debug slave-reconf-timeout 10000
    }
}
