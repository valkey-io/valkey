# A coordinated failover hands over with FAILOVER TO, which the primary refuses
# unless the target is one of its own online replicas. Sentinel must only select
# such a replica, and when the primary refuses anyway, Sentinel must abort at
# once instead of leaving the primary's writes paused until failover-timeout.

source "../tests/includes/init-tests.tcl"

foreach_sentinel_id id {
    S $id sentinel debug info-period 2000
    S $id sentinel debug publish-period 1000
    # Long enough that waiting it out fails the checks below.
    S $id SENTINEL SET mymaster failover-timeout 60000
}

set replicas {}
foreach_valkey_id id {
    if {$id != $master_id} {lappend replicas $id}
}
set target [lindex $replicas 0]
set upstream [lindex $replicas 1]
proc retries {} {expr {$::valgrind ? 300 : 100}}

proc replicate_from {id from} {
    R $id REPLICAOF [get_instance_attrib valkey $from host] [get_instance_attrib valkey $from port]
}

# The primary's INFO as Sentinel 0 last cached it.
proc cached_primary_info {} {
    lindex [lindex [lindex [S 0 SENTINEL INFO-CACHE mymaster] 1] 0] 1
}

proc wait_for_cached_primary_info {pattern} {
    wait_for_condition [retries] 100 {
        [string match $pattern [cached_primary_info]]
    } else {
        fail "Sentinel's cached INFO of the primary never matched $pattern"
    }
}

proc failover_in_progress {} {
    string match "*failover_in_progress*" [dict get [S 0 SENTINEL PRIMARY mymaster] flags]
}

# Sentinel publishes each event on a channel of the same name. Subscribe on
# Sentinel 0 until the test ends.
proc subscribe_refused_events {} {
    set rd [valkey_deferring_client sentinel 0]
    $rd subscribe -failover-abort-refused
    $rd read
    test_defer [list $rd close]
    return $rd
}

# What the subscription received so far, without waiting for more.
proc received {rd} {
    set fd [$rd channel]
    fconfigure $fd -blocking 0
    set data [read $fd]
    fconfigure $fd -blocking 1
    return $data
}

proc wait_for_refused_event {rd pattern} {
    set got {}
    wait_for_condition [retries] 100 {
        [string match $pattern [append got [received $rd]]]
    } else {
        fail "No -failover-abort-refused event matching $pattern, got: $got"
    }
}

# Leave the target as the only replica Sentinel may select, until the test ends.
proc only_target_selectable {replicas target} {
    foreach id $replicas {
        if {$id == $target} continue
        set priority [lindex [R $id CONFIG GET replica-priority] 1]
        R $id CONFIG SET replica-priority 0
        test_defer [list R $id CONFIG SET replica-priority $priority]
        set port [RPort $id]
        wait_for_condition [retries] 100 {
            [lsearch -exact [lmap r [S 0 SENTINEL REPLICAS mymaster] {
                expr {[dict get $r port] == $port ? [dict get $r slave-priority] : {}}
            }] 0] != -1
        } else {
            fail "Sentinel did not see replica-priority 0 on replica $id"
        }
    }
}

# Sentinel may still have the target's INFO from while its link was down: retry
# until it starts the failover, as 17-manual-coordinated.tcl does.
proc start_coordinated_failover {} {
    wait_for_condition [retries] 100 {
        [catch {S 0 SENTINEL FAILOVER mymaster COORDINATED}] == 0
    } else {
        catch {S 0 SENTINEL FAILOVER mymaster COORDINATED} reply
        fail "Sentinel did not start the coordinated failover: $reply"
    }
}

proc wait_for_target_online {primary target} {
    set port [RPort $target]
    wait_for_condition [retries] 100 {
        [string match "*port=$port,state=online*" [R $primary INFO replication]]
    } else {
        fail "The primary does not list the target as online"
    }
    wait_for_cached_primary_info "*port=$port,state=online*"
}

test "Coordinated failover does not select a replica of another replica" {
    only_target_selectable $replicas $target
    replicate_from $target $upstream
    test_defer [list replicate_from $target $master_id]
    wait_for_cached_primary_info "*role:master*"
    set port [RPort $target]
    wait_for_condition [retries] 100 {
        ![string match "*port=$port,*" [cached_primary_info]]
    } else {
        fail "Sentinel's cached INFO of the primary still lists the target"
    }

    catch {S 0 SENTINEL FAILOVER mymaster COORDINATED} reply
    assert_match {*NOGOODSLAVE*} $reply
    assert_equal none [RI $master_id paused_actions]
}

test "Coordinated failover does not select a replica still in its initial sync" {
    wait_for_target_online $master_id $target
    only_target_selectable $replicas $target
    # Hold the next full sync, so the target stays listed as wait_bgsave.
    foreach {param value} {repl-diskless-sync yes repl-diskless-sync-delay 60} {
        set old [lindex [R $master_id CONFIG GET $param] 1]
        R $master_id CONFIG SET $param $value
        test_defer [list R $master_id CONFIG SET $param $old]
    }
    # A replica that was a primary in between cannot continue partially.
    R $target REPLICAOF NO ONE
    replicate_from $target $master_id
    wait_for_cached_primary_info "*port=[RPort $target],state=wait_bgsave*"

    catch {S 0 SENTINEL FAILOVER mymaster COORDINATED} reply
    assert_match {*NOGOODSLAVE*} $reply
    assert_equal none [RI $master_id paused_actions]
}

test "A refused FAILOVER aborts the failover at once and lifts the write pause" {
    wait_for_target_online $master_id $target
    only_target_selectable $replicas $target
    # Keep Sentinel's view of the primary from before the target moves away,
    # so that it still selects it and the primary refuses the FAILOVER.
    S 0 sentinel debug info-period 60000
    test_defer {S 0 sentinel debug info-period 2000}
    replicate_from $target $upstream
    test_defer [list replicate_from $target $master_id]
    wait_for_condition [retries] 100 {
        ![string match "*port=[RPort $target],*" [R $master_id INFO replication]]
    } else {
        fail "The primary still lists the target"
    }

    set rd [subscribe_refused_events]
    start_coordinated_failover
    wait_for_refused_event $rd "*not a replica*"
    assert_equal 0 [failover_in_progress]
    wait_for_condition [retries] 100 {
        [RI $master_id paused_actions] eq {none}
    } else {
        fail "The primary's writes are still paused"
    }
    assert_equal master [RI $master_id role]
    assert_equal [RPort $master_id] [lindex [S 0 SENTINEL GET-PRIMARY-ADDR-BY-NAME mymaster] 1]
}

test "A FAILOVER rejected before EXEC aborts the failover at once" {
    wait_for_target_online $master_id $target
    only_target_selectable $replicas $target
    # Sentinel connects as the default user: FAILOVER is refused when queued.
    R $master_id ACL SETUSER default -failover
    test_defer [list R $master_id ACL SETUSER default +failover]

    set rd [subscribe_refused_events]
    start_coordinated_failover
    wait_for_refused_event $rd "*EXECABORT*"
    assert_equal 0 [failover_in_progress]
    assert_equal none [RI $master_id paused_actions]
    assert_equal master [RI $master_id role]
}

test "A late refusal from an earlier failover does not abort a newer one" {
    # Keep the links to the paused primary open, and the other Sentinels quiet.
    foreach_sentinel_id id {
        S $id SENTINEL SET mymaster down-after-milliseconds 60000
        test_defer [list S $id SENTINEL SET mymaster down-after-milliseconds 2000]
    }
    # The first failover's FAILOVER is an unknown command, so its EXEC fails.
    S 0 SENTINEL SET mymaster rename-command FAILOVER NOSUCHFAILOVER
    test_defer {S 0 SENTINEL SET mymaster rename-command FAILOVER FAILOVER failover-timeout 60000}

    set port [RPort $master_id]
    set rd [subscribe_refused_events]
    set pid [get_instance_attrib valkey $master_id pid]
    pause_process $pid
    test_defer_fail [list catch [list R $master_id CLIENT UNPAUSE]]
    start_coordinated_failover
    wait_for_condition [retries] 100 {
        [dict get [S 0 SENTINEL PRIMARY mymaster] failover-state] eq {wait_promotion}
    } else {
        fail "The first failover did not reach wait_promotion"
    }
    S 0 SENTINEL SET mymaster failover-timeout 2000
    wait_for_condition [retries] 100 {
        [failover_in_progress] == 0
    } else {
        fail "The first failover did not time out"
    }
    # Its EXEC is still waiting for a reply when the next failover starts.
    S 0 SENTINEL SET mymaster rename-command FAILOVER FAILOVER failover-timeout 60000
    start_coordinated_failover
    wait_for_condition [retries] 100 {
        [dict get [S 0 SENTINEL PRIMARY mymaster] failover-state] eq {wait_promotion}
    } else {
        fail "The second failover did not reach wait_promotion"
    }
    resume_process $pid

    wait_for_condition [retries] 100 {
        [dict get [S 0 SENTINEL PRIMARY mymaster] port] != $port
    } else {
        fail "The second failover did not complete: [received $rd]"
    }
    assert_no_match {*-failover-abort-refused*} [received $rd]
}

test "Restore the Sentinels' default INFO and hello periods" {
    foreach_sentinel_id id {
        S $id sentinel debug info-period 10000
        S $id sentinel debug publish-period 2000
    }
}
