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

test "A replica that does not reply does not delay the other replicas" {
    test_defer {
        foreach_sentinel_id id {
            S $id SENTINEL SET mymaster parallel-syncs 10
            S $id SENTINEL SET mymaster failover-timeout 10000
            S $id SENTINEL DEBUG slave-reconf-timeout 10000
            S $id SENTINEL DEBUG publish-period 100
        }
    }
    foreach_sentinel_id id {
        S $id SENTINEL SET mymaster parallel-syncs 1
        S $id SENTINEL SET mymaster failover-timeout 180000
        S $id SENTINEL DEBUG slave-reconf-timeout 1000
        # The old primary stays up in this test. Give the other Sentinels time to
        # learn about the promotion before they fix the role of the new primary.
        S $id SENTINEL DEBUG publish-period 2000
    }

    # Sentinel 0 reconfigures the replicas in the order of SENTINEL REPLICAS.
    # Pause the first one, and wait for +sdown so that it is not promoted.
    set paused_port [dict get [lindex [S 0 SENTINEL REPLICAS mymaster] 0] port]
    set paused_id [get_instance_id_by_port valkey $paused_port]
    pause_process [get_instance_attrib valkey $paused_id pid]
    wait_for_condition 1000 50 {
        [string match "*s_down*" [dict get [lindex [S 0 SENTINEL REPLICAS mymaster] 0] flags]]
    } else {
        fail "The paused replica was not detected as down"
    }

    set old_master_id $master_id
    set old_port [RPort $master_id]
    S 0 SENTINEL FAILOVER mymaster
    wait_for_condition 1000 50 {
        [lindex [S 0 SENTINEL GET-PRIMARY-ADDR-BY-NAME mymaster] 1] != $old_port
    } else {
        fail "No failover happened"
    }
    set addr [S 0 SENTINEL GET-PRIMARY-ADDR-BY-NAME mymaster]
    set master_id [get_instance_id_by_port valkey [lindex $addr 1]]

    # The other replicas must not wait for the failover timeout.
    foreach_valkey_id id {
        if {$id in [list $master_id $old_master_id $paused_id]} continue
        wait_for_condition 1000 50 {
            [RI $id master_port] == [RPort $master_id]
        } else {
            fail "Valkey replica $id was not reconfigured"
        }
    }
}

02_test_slaves_replication
