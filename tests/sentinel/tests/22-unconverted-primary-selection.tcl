# Ensure Sentinel does not select an unconverted former primary (still
# reporting role:master and never observed replicating from the current
# primary) for promotion, while still allowing recovery when a real replica
# already switched to role:master (e.g. crash-after-promotion).

source "../tests/includes/init-tests.tcl"

proc get_replica_dict {sid port} {
    foreach r [S $sid SENTINEL REPLICAS mymaster] {
        if {[dict get $r port] == $port} {
            return $r
        }
    }
    return {}
}

proc replica_has_field {sid port field expected} {
    set r [get_replica_dict $sid $port]
    return [expr {$r ne {} && [dict get $r $field] eq $expected}]
}

proc wait_for_replica_field {port field expected} {
    foreach_sentinel_id sid {
        wait_for_condition 1000 50 {
            [replica_has_field $sid $port $field $expected]
        } else {
            fail "Sentinel $sid did not see replica port $port have $field=$expected (got: [get_replica_dict $sid $port])"
        }
    }
}

proc replica_has_fresh_info {sid port max_age_ms} {
    set r [get_replica_dict $sid $port]
    if {$r eq {}} {return 0}
    return [expr {![string match "*s_down*" [dict get $r flags]] &&
                  ![string match "*disconnected*" [dict get $r flags]] &&
                  [dict get $r info-refresh] > 0 &&
                  [dict get $r info-refresh] < $max_age_ms}]
}

proc wait_for_replica_fresh_info {port max_age_ms} {
    foreach_sentinel_id sid {
        wait_for_condition 1000 50 {
            [replica_has_fresh_info $sid $port $max_age_ms]
        } else {
            fail "Sentinel $sid did not get fresh INFO for replica port $port (got: [get_replica_dict $sid $port])"
        }
    }
}

proc setup_fast_sentinel_periods {publish_period} {
    foreach_sentinel_id sid {
        S $sid sentinel debug info-period 500
        S $sid sentinel debug ping-period 500
        S $sid sentinel debug ask-period 500
        S $sid sentinel debug publish-period $publish_period
    }
    test_defer {
        foreach_sentinel_id sid {
            S $sid sentinel debug info-period 10000
            S $sid sentinel debug ping-period 1000
            S $sid sentinel debug ask-period 1000
            S $sid sentinel debug publish-period 2000
        }
    }
}

proc restore_replica_priorities {} {
    test_defer {
        foreach_valkey_id vid {
            if {[get_instance_attrib valkey $vid pid] != -1} {
                R $vid CONFIG SET replica-priority 100
                R $vid CONFIG REWRITE
            }
        }
    }
}

test "Unconverted former primary does not beat a healthy lower-priority replica" {
    # Hold +convert-to-slave (4 * publish-period = 40 min) so slow runners
    # cannot convert old primary 0 before failover #2 runs.
    setup_fast_sentinel_periods 600000
    restore_replica_priorities

    # Replica 1 will be promoted first; replicas 2..4 have a lower priority
    # (higher number: 150) than Sentinel's default replica_priority (100).
    R 1 CONFIG SET replica-priority 50
    foreach vid {2 3 4} {
        R $vid CONFIG SET replica-priority 150
    }
    wait_for_replica_field [RPort 1] slave-priority 50
    foreach vid {2 3 4} {
        wait_for_replica_field [RPort $vid] slave-priority 150
    }

    # Failover #1: 0 -> 1. With publish-period=600000, Sentinel will not run
    # +convert-to-slave on old primary 0 for 40 minutes.
    assert_equal OK [S 0 SENTINEL FAILOVER mymaster]
    foreach_sentinel_id sid {
        wait_for_condition 1000 50 {
            [lindex [S $sid SENTINEL GET-PRIMARY-ADDR-BY-NAME mymaster] 1] == [RPort 1]
        } else {
            fail "Sentinel $sid did not switch primary to 1"
        }
    }

    # Wait for replicas 2..4 to replicate from 1 and write a key that old
    # primary 0 has never seen.
    foreach vid {2 3 4} {
        wait_for_condition 1000 50 {
            [RI $vid master_port] == [RPort 1] && [RI $vid master_link_status] eq "up"
        } else {
            fail "Replica $vid did not sync with new primary 1"
        }
    }
    R 1 SET post_failover_key post_failover_val
    foreach vid {2 3 4} {
        wait_for_condition 1000 50 {
            [R $vid GET post_failover_key] eq "post_failover_val"
        } else {
            fail "Replica $vid did not receive post_failover_key"
        }
    }

    # Confirm old primary 0 is still unconverted (role:master, stale data) and
    # all Sentinels have fresh INFO from both 0 and 2..4.
    wait_for_replica_field [RPort 0] role-reported master
    wait_for_replica_fresh_info [RPort 0] 2000
    foreach vid {2 3 4} {
        wait_for_replica_field [RPort $vid] role-reported slave
        wait_for_replica_field [RPort $vid] master-port [RPort 1]
        wait_for_replica_field [RPort $vid] slave-priority 150
        wait_for_replica_fresh_info [RPort $vid] 2000
    }
    assert_equal master [RI 0 role]
    assert_equal "" [R 0 GET post_failover_key]
    foreach_sentinel_id sid {
        assert_equal "?" [dict get [get_replica_dict $sid [RPort 0]] master-host]
    }

    # Failover #2: kill current primary 1. Sentinel must select one of the
    # up-to-date replicas (2..4) rather than unconverted stale primary 0.
    set p0_port [RPort 0]
    set p1_port [RPort 1]
    kill_instance valkey 1
    test_defer {restart_instance valkey 1}

    foreach_sentinel_id sid {
        wait_for_condition 1000 50 {
            [lindex [S $sid SENTINEL GET-PRIMARY-ADDR-BY-NAME mymaster] 1] != $p1_port
        } else {
            fail "Sentinel $sid did not complete failover #2"
        }
    }
    set new_port [lindex [S 0 SENTINEL GET-PRIMARY-ADDR-BY-NAME mymaster] 1]
    set new_id [get_instance_id_by_port valkey $new_port]
    assert_not_equal $p0_port $new_port
    assert_equal "post_failover_val" [R $new_id GET post_failover_key]
}

source "../tests/includes/init-tests.tcl"

test "Unconverted former primary with replica-priority 0 is not promoted" {
    setup_fast_sentinel_periods 600000
    restore_replica_priorities

    # Configure old primary 0 and replicas 2..4 with replica-priority 0 so
    # only replica 1 is eligible for failover #1, and nobody is eligible for
    # failover #2.
    R 0 CONFIG SET replica-priority 0
    R 1 CONFIG SET replica-priority 50
    foreach vid {2 3 4} {
        R $vid CONFIG SET replica-priority 0
    }
    wait_for_replica_field [RPort 1] slave-priority 50
    foreach vid {2 3 4} {
        wait_for_replica_field [RPort $vid] slave-priority 0
    }

    # Failover #1: 0 -> 1.
    assert_equal OK [S 0 SENTINEL FAILOVER mymaster]
    foreach_sentinel_id sid {
        wait_for_condition 1000 50 {
            [lindex [S $sid SENTINEL GET-PRIMARY-ADDR-BY-NAME mymaster] 1] == [RPort 1]
        } else {
            fail "Sentinel $sid did not switch primary to 1"
        }
    }

    # Wait for Sentinels to poll unconverted 0 (still role:master) and 2..4.
    wait_for_replica_field [RPort 0] role-reported master
    wait_for_replica_fresh_info [RPort 0] 2000
    foreach vid {2 3 4} {
        wait_for_replica_field [RPort $vid] slave-priority 0
        wait_for_replica_fresh_info [RPort $vid] 2000
    }

    # Failover #2 must be rejected with NOGOODSLAVE rather than promoting
    # unconverted old primary 0 in violation of replica-priority 0.
    assert_equal master [RI 0 role]
    foreach_sentinel_id sid {
        assert_equal "?" [dict get [get_replica_dict $sid [RPort 0]] master-host]
    }
    assert_error {*NOGOODSLAVE*} {S 0 SENTINEL FAILOVER mymaster}

    # Once +convert-to-slave runs, 0 becomes a replica of 1 and reports its
    # real replica-priority (0), so failover is still rejected until priority
    # is raised above 0.
    foreach_sentinel_id sid {
        S $sid sentinel debug publish-period 200
    }
    wait_for_condition 1000 50 {
        [RI 0 role] eq "slave" && [RI 0 master_port] == [RPort 1]
    } else {
        fail "Old primary 0 was not converted to replica of 1"
    }
    wait_for_replica_field [RPort 0] role-reported slave
    wait_for_replica_field [RPort 0] slave-priority 0
    assert_error {*NOGOODSLAVE*} {S 0 SENTINEL FAILOVER mymaster}

    # After raising 0's replica-priority, Sentinel can promote it cleanly.
    R 0 CONFIG SET replica-priority 100
    wait_for_replica_field [RPort 0] slave-priority 100
    assert_equal OK [S 0 SENTINEL FAILOVER mymaster]
    foreach_sentinel_id sid {
        wait_for_condition 1000 50 {
            [lindex [S $sid SENTINEL GET-PRIMARY-ADDR-BY-NAME mymaster] 1] == [RPort 0]
        } else {
            fail "Sentinel $sid did not switch primary back to 0"
        }
    }
}

source "../tests/includes/init-tests.tcl"

test "Real replica already promoted (crash-after-promotion) remains selectable" {
    setup_fast_sentinel_periods 600000
    restore_replica_priorities

    # Make replica 1 the sole eligible replica.
    R 1 CONFIG SET replica-priority 100
    foreach vid {2 3 4} {
        R $vid CONFIG SET replica-priority 0
    }
    wait_for_replica_field [RPort 1] role-reported slave
    wait_for_replica_field [RPort 1] master-port [RPort 0]
    wait_for_replica_field [RPort 1] slave-priority 100
    foreach vid {2 3 4} {
        wait_for_replica_field [RPort $vid] slave-priority 0
    }

    # Temporarily prevent automatic failover while we simulate a leader
    # Sentinel promoting replica 1 and crashing before publishing hello.
    set sentinels [llength $::sentinel_instances]
    set orig_quorum [expr {$sentinels/2 + 1}]
    foreach_sentinel_id sid {
        S $sid SENTINEL SET mymaster quorum [expr {$sentinels + 1}]
    }
    test_defer [list apply {{quorum} {
        foreach_sentinel_id sid {
            S $sid SENTINEL SET mymaster quorum $quorum
        }
    }} $orig_quorum]

    kill_instance valkey 0
    test_defer {restart_instance valkey 0}
    foreach_sentinel_id sid {
        wait_for_condition 1000 50 {
            [string match "*s_down*" [dict get [S $sid SENTINEL PRIMARY mymaster] flags]]
        } else {
            fail "Sentinel $sid did not mark primary 0 as SDOWN"
        }
    }

    R 1 REPLICAOF NO ONE
    wait_for_replica_field [RPort 1] role-reported master

    # Restore quorum; Sentinels must still be able to promote replica 1
    # because they observed it replicating from primary 0 before promotion.
    foreach_sentinel_id sid {
        S $sid SENTINEL SET mymaster quorum $orig_quorum
    }
    foreach_sentinel_id sid {
        wait_for_condition 1000 50 {
            [lindex [S $sid SENTINEL GET-PRIMARY-ADDR-BY-NAME mymaster] 1] == [RPort 1]
        } else {
            fail "Sentinel $sid did not recover crash-after-promotion to replica 1"
        }
    }
}

source "../tests/includes/init-tests.tcl"

proc any_sentinel_logged_after {offsets pattern} {
    foreach_sentinel_id sid {
        set fd [open "sentinel_$sid/log.txt" r]
        seek $fd [dict get $offsets $sid]
        set data [read $fd]
        close $fd
        if {[string match $pattern $data]} {
            return 1
        }
    }
    return 0
}

proc failover_rejected_nogoodslave {sid} {
    set err [catch {S $sid SENTINEL FAILOVER mymaster} reply]
    if {$err && [string match "*NOGOODSLAVE*" $reply]} {
        return 1
    }
    if {$err && [string match "*INPROG*" $reply]} {
        return 0
    }
    fail "Expected NOGOODSLAVE from SENTINEL FAILOVER, got (err=$err): $reply"
}

test "Double failure: restarted unconverted former primary aborts failover until current primary returns" {
    setup_fast_sentinel_periods 200
    restore_replica_priorities

    foreach_sentinel_id sid {
        S $sid SENTINEL SET mymaster failover-timeout 2000
    }
    test_defer {
        foreach_sentinel_id sid {
            S $sid SENTINEL SET mymaster failover-timeout 10000
        }
    }

    # Only instances 0 and 1 can be promoted (simulating a 1-primary 1-replica
    # pair where P0 dies, P1 takes writes, then P1 becomes unreachable while P0
    # is down and P0 restarts as an unconverted primary).
    R 1 CONFIG SET replica-priority 100
    foreach vid {2 3 4} {
        R $vid CONFIG SET replica-priority 0
    }
    wait_for_replica_field [RPort 1] slave-priority 100
    foreach vid {2 3 4} {
        wait_for_replica_field [RPort $vid] slave-priority 0
    }

    set p0_port [RPort 0]
    set p1_port [RPort 1]

    # Failover #1: P0 dies, Sentinels promote P1.
    kill_instance valkey 0
    test_defer {
        if {[get_instance_attrib valkey 0 pid] == -1} {
            restart_instance valkey 0
        }
    }
    foreach_sentinel_id sid {
        wait_for_condition 1000 50 {
            [lindex [S $sid SENTINEL GET-PRIMARY-ADDR-BY-NAME mymaster] 1] == $p1_port
        } else {
            fail "Sentinel $sid did not promote P1"
        }
    }

    # Write a key only on P1, then pause P1 while P0 is still down.
    R 1 SET p1_only_key p1_only_val
    set p1_pid [get_instance_attrib valkey 1 pid]
    pause_process $p1_pid
    foreach_sentinel_id sid {
        wait_for_condition 1000 50 {
            [string match "*o_down*" [dict get [S $sid SENTINEL PRIMARY mymaster] flags]]
        } else {
            fail "Sentinel $sid did not mark P1 as ODOWN"
        }
    }

    # Restart P0 while P1 is down. Because P1 is not sane, +convert-to-slave
    # cannot run and P0 remains role:master with replica_primary_host == NULL.
    restart_instance valkey 0
    assert_equal master [RI 0 role]
    assert_equal "" [R 0 GET p1_only_key]
    wait_for_replica_field $p0_port role-reported master
    wait_for_replica_fresh_info $p0_port 2000
    foreach_sentinel_id sid {
        assert_equal "?" [dict get [get_replica_dict $sid $p0_port] master-host]
    }

    # Record Sentinel log positions now that P0 is alive and reporting
    # role:master, and verify that both automatic and manual failover refuse to
    # promote stale P0.
    set log_offsets [dict create]
    foreach_sentinel_id sid {
        dict set log_offsets $sid [file size "sentinel_$sid/log.txt"]
    }
    wait_for_condition 200 50 {
        [failover_rejected_nogoodslave 0]
    } else {
        fail "SENTINEL FAILOVER stayed INPROG and did not return NOGOODSLAVE"
    }
    wait_for_condition 1000 50 {
        [any_sentinel_logged_after $log_offsets "*-failover-abort-no-good-slave*"]
    } else {
        fail "No Sentinel logged -failover-abort-no-good-slave with restarted unconverted P0"
    }
    foreach_sentinel_id sid {
        assert_equal $p1_port [lindex [S $sid SENTINEL GET-PRIMARY-ADDR-BY-NAME mymaster] 1]
    }
    assert_equal master [RI 0 role]

    # Once P1 returns, its writes are preserved and Sentinel automatically
    # converts P0 into a replica of P1.
    resume_process $p1_pid
    wait_for_condition 1000 50 {
        [RI 0 role] eq "slave" && [RI 0 master_port] == $p1_port
    } else {
        fail "P0 was not converted to a replica of P1 after P1 returned"
    }
    wait_for_condition 1000 50 {
        [R 0 GET p1_only_key] eq "p1_only_val"
    } else {
        fail "P0 did not sync p1_only_key from P1 after recovery"
    }
}
