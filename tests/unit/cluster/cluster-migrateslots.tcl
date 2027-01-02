proc slot_ranges_contains_slot {slot_ranges slot} {
    set ranges [split $slot_ranges " "]
    foreach slot_range $ranges {
        lassign [split $slot_range -] start end
        if {$end == {}} {set end $start}
        if {$slot >= $start && $slot <= $end} {
            return 1
        }
    }
    return 0
}

proc is_slot_migrated {node_idx slot} {
    set target_id [R $node_idx CLUSTER MYID]
    set nodes [get_cluster_nodes $node_idx]
    foreach n $nodes {
        set node_id [dict get $n id]
        if {$node_id eq $target_id} {
            set slot_ranges [dict get $n slots]
            if {[slot_ranges_contains_slot $slot_ranges $slot]} {
                return 1
            }
        }
    }
    return 0
}

proc get_job_name {node_idx slot} {
    set migrations [R $node_idx CLUSTER GETSLOTMIGRATIONS]
    foreach migration $migrations {
        set slot_ranges [dict get $migration slot_ranges]
        if {[slot_ranges_contains_slot $slot_ranges $slot]} {
            return [dict get $migration name]
        }
    }
    return ""
}

proc get_migration_by_name {node_idx name} {
    set migrations [R $node_idx CLUSTER GETSLOTMIGRATIONS]
    foreach migration $migrations {
        if {[dict get $migration name] eq $name} {
            return $migration
        }
    }
    return ""
}

proc wait_for_migration_registered {node_idx jobname} {
    # A job in a terminal state stops guarding its slots against a competing
    # migration, so require the job to be registered and still live.
    wait_for_condition 100 100 {
        [get_migration_by_name $node_idx $jobname] ne "" &&
        [dict get [get_migration_by_name $node_idx $jobname] state] ni {failed cancelled success}
    } else {
        set curr_state [get_migration_by_name $node_idx $jobname]
        fail "Migration $jobname was not registered and live on node $node_idx within 10000 ms (currently $curr_state)"
    }
}

proc wait_for_migration_field {node_idx jobname field value} {
    wait_for_condition 100 100 {
        [get_migration_by_name $node_idx $jobname] ne "" && [dict get [get_migration_by_name $node_idx $jobname] $field] eq $value
    } else {
        set curr_state [get_migration_by_name $node_idx $jobname]
        fail "Migration $jobname on node $node_idx did not have $field == $value (currently $curr_state) within 10000 ms"
    }
}

proc wait_for_countkeysinslot {node_idx slot value} {
    wait_for_condition 100 100 {
        [R $node_idx CLUSTER COUNTKEYSINSLOT $slot] eq "$value"
    } else {
        set curr_count [R $node_idx CLUSTER COUNTKEYSINSLOT $slot]
        fail "Node $node_idx did not have $value keys in slot $slot within 10000 ms (current $curr_count)"
    }
}

proc wait_for_migration {node_idx slot {maxtries 100}} {
    set target_id [R $node_idx CLUSTER MYID]
    wait_for_condition $maxtries 100 {
        [is_slot_migrated $node_idx $slot]
    } else {
        set nodes [get_cluster_nodes $node_idx]
        fail "Cluster node $target_id did not get slot $slot within [expr {$maxtries * 100}] ms (current $nodes)"
    }
    wait_for_cluster_propagation
}

# Ensure that a given hash slot is served by the specified node.
# If the slot is currently owned by a different node, move it to the target
# and wait for the migration to complete.
proc ensure_slot_on_node {node_idx slot} {
    if {[is_slot_migrated $node_idx $slot]} {return}
    set target_id [R $node_idx CLUSTER MYID]
    for {set i 0} {$i < 3} {incr i} {
        if {[is_slot_migrated $i $slot]} {
            assert_match "OK" [R $i CLUSTER MIGRATESLOTS SLOTSRANGE $slot $slot NODE $target_id]
            wait_for_migration $node_idx $slot
            return
        }
    }
    fail "Unable to find owner for slot $slot"
}

proc get_cluster_total_syncs_count {} {
    set total 0
    foreach node {0 1 2 3 4 5} {
        set total [expr [status [Rn $node] sync_full] + $total]
        set total [expr [status [Rn $node] sync_partial_ok] + $total]
        set total [expr [status [Rn $node] sync_partial_err] + $total]
    }
    return $total
}

# Helper to wrap a test, and assert it doesn't cause a resync
proc assert_does_not_resync {body} {
    set prev_syncs [get_cluster_total_syncs_count]
    uplevel 1 $body
    assert_equal $prev_syncs [get_cluster_total_syncs_count]
}

# Helper to perform eviction related tests. It sets up the configs on idx so
# that the node will begin evicting with the given policy once full. It will
# require ~1 MiB of data to be added to fill up the repl-backlog first.
proc setup_eviction_test {idx policy body} {
    R $idx CONFIG SET maxmemory-policy $policy
    set old_cob_limit [lindex [R $idx config get client-output-buffer-limit] 1]
    R $idx CONFIG SET client-output-buffer-limit "replica 10k 0 0"
    R $idx CONFIG SET lazyfree-lazy-eviction no
    R $idx CONFIG SET maxmemory-eviction-tenacity 100
    set old_repl_backlog [lindex [R $idx config get repl-backlog-size] 1]
    R $idx CONFIG SET repl-backlog-size 1mb

    set used [s -$idx used_memory]
    # limit = current used + repl backlog max size + 100kiB for keys
    set limit [expr {$used+1024*1024+100*1024}]
    R $idx config set maxmemory $limit

    uplevel 1 $body

    R $idx CONFIG SET client-output-buffer-limit $old_cob_limit
    R $idx CONFIG SET maxmemory-policy volatile-lru
    R $idx CONFIG SET maxmemory 0
    R $idx CONFIG SET lazyfree-lazy-eviction yes
    R $idx CONFIG SET maxmemory-eviction-tenacity 10
    R $idx CONFIG SET repl-backlog-size $old_repl_backlog

}

proc assert_causes_conn_drop {node_idx body} {
    upvar 1 client vc
    set vc [valkey_client_by_addr [srv -$node_idx host] [srv -$node_idx port]]
    catch {
        uplevel 1 $body
    } result
    $vc close
    assert_match "*I/O error reading reply*" $result
}

proc set_debug_prevent_pause {value} {
    for {set i 0} {$i < [llength $::servers]} {incr i} {
        assert_match "OK" [R $i DEBUG SLOTMIGRATION PREVENT-PAUSE $value]
    }

    # Inside a test, reset if the test fails. Outside a test nothing is registered
    if {$value && $::cur_test ne ""} {
        test_defer_fail { set_debug_prevent_pause 0 }
    }
}

proc set_debug_prevent_failover {value} {
    for {set i 0} {$i < [llength $::servers]} {incr i} {
        assert_match "OK" [R $i DEBUG SLOTMIGRATION PREVENT-FAILOVER $value]
    }
}

proc do_node_restart {idx} {
    set result [catch {R $idx DEBUG RESTART 0} err]

    if {$result != 0 && $err ne "I/O error reading reply"} {
        fail "Unexpected error restarting server: $err"
    }

    wait_for_condition 100 100 {
        [check_server_response $idx] eq 1
    } else {
        fail "Node didn't come back online in time"
    }
}

# Retain three cancelled slot-0 exports on a fresh three-primary cluster,
# checking that cancellation releases both the export and import guards.
proc create_cancelled_migration_history {key} {
    set target1 [R 1 CLUSTER MYID]
    set target2 [R 2 CLUSTER MYID]
    assert_equal OK [R 0 SET $key before]
    set_debug_prevent_pause 1
    for {set i 0} {$i < 3} {incr i} {
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 0 0 NODE $target1]
        set job [get_job_name 0 0]
        wait_for_migration_field 0 $job state waiting-to-pause
        assert_error {*I am already migrating slot 0*} {
            R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 0 0 NODE $target2
        }
        assert_error {*Slot export in progress*} {R 0 CLUSTER SETSLOT 1 STABLE}
        assert_error {*Slot import in progress*} {R 1 CLUSTER SETSLOT 1 STABLE}
        assert_equal OK [R 0 CLUSTER CANCELSLOTMIGRATIONS]
        wait_for_migration_field 0 $job state cancelled
        wait_for_migration_field 1 $job state failed
        wait_for_countkeysinslot 1 0 0
        assert_equal OK [R 0 CLUSTER SETSLOT 1 STABLE]
        assert_equal OK [R 1 CLUSTER SETSLOT 1 STABLE]
    }
    assert_equal 3 [llength [R 0 CLUSTER GETSLOTMIGRATIONS]]
    assert_equal before [R 0 GET $key]
    set_debug_prevent_pause 0
}

# Each history test uses a fresh cluster and creates its own prerequisites so
# it also exercises retained history when selected individually with --only.
start_cluster 3 0 {tags {logreqres:skip external:skip cluster network}} {
    test "Migration history: cancelled jobs release their slots" {
        create_cancelled_migration_history "{06S}:history"
    }
}

start_cluster 3 0 {tags {logreqres:skip external:skip cluster network}} {
    test "Migration history: concurrent exports propagate writes after cancellation" {
        set target1 [R 1 CLUSTER MYID]
        set target2 [R 2 CLUSTER MYID]
        set key0 "{06S}:history"
        set key1 "{Qi}:history"
        create_cancelled_migration_history $key0
        set_debug_prevent_pause 1
        assert_equal OK [R 0 SET $key1 before]
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 0 0 NODE $target1 SLOTSRANGE 1 1 NODE $target2]
        set job0 [get_job_name 0 0]
        set job1 [get_job_name 0 1]
        wait_for_migration_field 0 $job0 state waiting-to-pause
        wait_for_migration_field 0 $job1 state waiting-to-pause

        # Both snapshots have finished. These changes must use the live export
        # streams even though the job list also contains cancelled exports.
        assert_equal OK [R 0 SET $key0 after]
        assert_equal 1 [R 0 DEL $key1]
        assert_equal OK [R 0 SET "{Qi}:new" new]
        assert_equal OK [R 0 SET "{06S}:deleted" transient]
        assert_equal 1 [R 0 DEL "{06S}:deleted"]
        set_debug_prevent_pause 0
        wait_for_migration 1 0
        wait_for_migration 2 1
        wait_for_migration_field 0 $job0 state success
        wait_for_migration_field 0 $job1 state success
        wait_for_migration_field 1 $job0 state success
        wait_for_migration_field 2 $job1 state success
        assert_equal after [R 1 GET $key0]
        assert_equal 0 [R 1 EXISTS "{06S}:deleted"]
        assert_equal 0 [R 2 EXISTS $key1]
        assert_equal new [R 2 GET "{Qi}:new"]
        assert_equal 5 [llength [R 0 CLUSTER GETSLOTMIGRATIONS]]
        assert_equal OK [R 0 CLUSTER SETSLOT 2 STABLE]
        assert_equal OK [R 1 CLUSTER SETSLOT 2 STABLE]
        assert_equal OK [R 2 CLUSTER SETSLOT 2 STABLE]
    }
}

start_cluster 3 0 {tags {logreqres:skip external:skip cluster network}} {
    test "Migration history: pruning finished jobs allows new exports" {
        set source [R 0 CLUSTER MYID]
        set target [R 1 CLUSTER MYID]
        set key0 "{06S}:history"

        # Establish slot ownership and non-empty history before pruning it.
        assert_equal OK [R 0 SET $key0 before]
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 0 0 NODE $target]
        set job [get_job_name 0 0]
        wait_for_migration 1 0
        wait_for_migration_field 0 $job state success
        wait_for_migration_field 1 $job state success
        assert_equal before [R 1 GET $key0]
        foreach node {0 1} {
            assert_equal 1 [llength [R $node CLUSTER GETSLOTMIGRATIONS]]
        }

        foreach node {0 1 2} {
            R $node CONFIG SET cluster-slot-migration-log-max-len 0
            wait_for_condition 100 50 {
                [llength [R $node CLUSTER GETSLOTMIGRATIONS]] == 0
            } else {
                fail "Finished migrations were not pruned on node $node"
            }
            R $node CONFIG SET cluster-slot-migration-log-max-len 1000
        }
        set_debug_prevent_pause 1
        assert_equal OK [R 1 CLUSTER MIGRATESLOTS SLOTSRANGE 0 0 NODE $source]
        set job [get_job_name 1 0]
        wait_for_migration_field 1 $job state waiting-to-pause
        assert_equal OK [R 1 SET $key0 returned]
        set_debug_prevent_pause 0
        wait_for_migration 0 0
        wait_for_migration_field 1 $job state success
        wait_for_migration_field 0 $job state success
        assert_equal returned [R 0 GET $key0]
    }
}

# Disable replica migration to prevent empty nodes from joining other shards.
start_cluster 3 3 {tags {logreqres:skip external:skip cluster network} overrides {cluster-allow-replica-migration no cluster-node-timeout 15000 cluster-databases 16}} {

    set node0_id [R 0 CLUSTER MYID]
    set node1_id [R 1 CLUSTER MYID]
    set node2_id [R 2 CLUSTER MYID]
    set fake_jobname "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"

    test "General command interface" {
        assert_error "*wrong number of arguments*" {R 0 CLUSTER MIGRATESLOTS}
        assert_error "*syntax error*" {R 0 CLUSTER MIGRATESLOTS INVALID 0 1}
        assert_error "*wrong number of arguments*" {R 0 CLUSTER MIGRATESLOTS SLOTSRANGE}
        assert_error "*No end slot for final slot range*" {R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 0}
        assert_error "*Invalid or out of range slot*" {R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16385 16388}
        assert_error "*Invalid or out of range slot*" {R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16380 16388}
        assert_error "*No slot ranges specified*" {R 0 CLUSTER MIGRATESLOTS SLOTSRANGE a 0}
        assert_error "*Invalid or out of range slot*" {R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 0 a}
        assert_error "*Start slot number 1 is greater than end slot number 0*" {R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 1 0}
        assert_error "*Requested slots span multiple shards*" {R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 0 16383}
        assert_error "*Slot range 3-6 overlaps with previous range 0-5*" {R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 0 5 3 6}
        assert_error "*Slot range 0-5 overlaps with previous range 3-6*" {R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 3 6 0 5}
        assert_error "*syntax error*" {R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 0 0}
        assert_error "*syntax error*" {R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 0 0 NODE}
        assert_error "*Invalid node name*" {R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 0 0 NODE blah}
        assert_error "*Unknown node name*" {R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 0 0 NODE $fake_jobname}
        assert_error "*Slot ranges in migrations overlap*" {R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 1 1 NODE $node1_id SLOTSRANGE 0 2 NODE $node2_id}
        assert_error "*Slot ranges in migrations overlap*" {R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 0 0 2 2 NODE $node1_id SLOTSRANGE 2 2 NODE $node2_id}

        set source_node_id [R 0 CLUSTER MYID]
        set target_node_id [R 1 CLUSTER MYID]
        R 0 CLUSTER SETSLOT 0 MIGRATING $target_node_id TIMEOUT 30000
        R 1 CLUSTER SETSLOT 0 IMPORTING $source_node_id TIMEOUT 30000
        assert_error "*Slots are being manually migrated*" {R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383}
        assert_error "*Slots are being manually imported*" {R 1 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383}
        R 0 CLUSTER SETSLOT 0 STABLE TIMEOUT 30000
        R 1 CLUSTER SETSLOT 0 STABLE TIMEOUT 30000

        R 0 CLUSTER DELSLOTS 0
        assert_error "*Slot 0 has no node served*" {R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 0 0}
        R 0 CLUSTER ADDSLOTS 0

        assert_error "*Slot migration can only be used on primary nodes*" {R 3 CLUSTER MIGRATESLOTS SLOTSRANGE 0 0}
        assert_error "*Slots are not served by this node*" {R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 0 0 NODE $node0_id}
        assert_error "*Target node can not be this node*" {R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 0 0 NODE $node0_id}

        assert_error "*wrong number of arguments*" {R 0 CLUSTER CANCELSLOTMIGRATIONS ARG}
        assert_error "*No migrations ongoing*" {R 0 CLUSTER CANCELSLOTMIGRATIONS}
    }

    test "CLUSTER MIGRATESLOTS AUTH syntax errors" {
        # AUTH with no username or password
        assert_error "*syntax error*" {R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 0 0 NODE $node1_id AUTH}

        # AUTH with only a username and no password
        assert_error "*syntax error*" {R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 0 0 NODE $node1_id AUTH onlyuser}

        # Duplicate AUTH in the same group
        assert_error "*syntax error*" {R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 0 0 NODE $node1_id AUTH u p AUTH u p}

        # None of the above started a migration
        assert_equal {} [R 0 CLUSTER GETSLOTMIGRATIONS]
    }

    test "CLUSTER MIGRATESLOTS AUTH credentials are redacted on synchronous failure" {
        set old_threshold [lindex [R 0 CONFIG GET commandlog-execution-slower-than] 1]
        R 0 CONFIG SET commandlog-execution-slower-than 0
        R 0 COMMANDLOG RESET slow

        # An invalid target is rejected before the parser reaches AUTH.
        assert_error "*Invalid node name*" {
            R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 0 0 NODE invalid AUTH aclusr authpwd
        }

        R 0 CONFIG SET commandlog-execution-slower-than $old_threshold
        set slowlog_resp [R 0 COMMANDLOG GET -1 slow]
        
        # Flatten all logged command args into one searchable string
        set log_text {}
        foreach entry $slowlog_resp {
            append log_text " " [join [lindex $entry 3] " "]
        }

        assert_no_match {*aclusr*} $log_text
        assert_no_match {*authpwd*} $log_text
        assert_match {*SLOTSRANGE 0 0 NODE invalid AUTH (redacted) (redacted)*} $log_text
        assert_equal {} [R 0 CLUSTER GETSLOTMIGRATIONS]
    }

    test "CLUSTER MIGRATESLOTS already migrating" {
        set_debug_prevent_pause 1
        assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
        set jobname [get_job_name 2 16383]
        wait_for_migration_field 2 $jobname state waiting-to-pause
        assert_error "*I am already migrating slot 16383*" {R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id}
        R 2 CLUSTER CANCELSLOTMIGRATIONS
        wait_for_migration_field 0 $jobname state failed

        assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16381 16383 NODE $node0_id]
        set jobname [get_job_name 2 16381]
        wait_for_migration_field 2 $jobname state waiting-to-pause
        assert_error "*I am already migrating slot 16382*" {R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16382 16382 NODE $node0_id}
        R 2 CLUSTER CANCELSLOTMIGRATIONS
        wait_for_migration_field 0 $jobname state failed

        assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16382 16382 NODE $node0_id]
        set jobname [get_job_name 2 16382]
        wait_for_migration_field 2 $jobname state waiting-to-pause
        assert_error "*I am already migrating slot 16382*" {R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16381 16383 NODE $node0_id}
        R 2 CLUSTER CANCELSLOTMIGRATIONS
        wait_for_migration_field 0 $jobname state failed
        set_debug_prevent_pause 0
    }

    test "CLUSTER GETSLOTMIGRATIONS command config enforced" {
        # Clear the migrations and ensure there are none
        assert_match "OK" [R 0 CONFIG SET cluster-slot-migration-log-max-len 0]
        wait_for_condition 100 100 {
            [R 0 CLUSTER GETSLOTMIGRATIONS] eq ""
        } else {
            fail "GETSLOTMIGRATIONS was not cleared within 10 seconds"
        }
        assert_match "OK" [R 2 CONFIG SET cluster-slot-migration-log-max-len 0]
        wait_for_condition 100 100 {
            [R 2 CLUSTER GETSLOTMIGRATIONS] eq ""
        } else {
            fail "GETSLOTMIGRATIONS was not cleared within 10 seconds"
        }
    }

    test "CLUSTER GETSLOTMIGRATIONS command reported fields" {
        assert_match "OK" [R 0 CONFIG SET cluster-slot-migration-log-max-len 1]
        assert_match "OK" [R 2 CONFIG SET cluster-slot-migration-log-max-len 1]
        set_debug_prevent_pause 1

        assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
        set jobname [get_job_name 2 16383]
        wait_for_migration_field 2 $jobname state waiting-to-pause

        set import_migration [get_migration_by_name 0 $jobname]
        set export_migration [get_migration_by_name 2 $jobname]

        assert_equal [dict get $import_migration operation] IMPORT
        assert_equal [dict get $export_migration operation] EXPORT

        assert_equal [dict get $import_migration slot_ranges] 16383-16383
        assert_equal [dict get $export_migration slot_ranges] 16383-16383

        assert_equal [dict get $import_migration source_node] [R 2 CLUSTER MYID]
        assert_equal [dict get $import_migration target_node] [R 0 CLUSTER MYID]
        assert_equal [dict get $export_migration source_node] [R 2 CLUSTER MYID]
        assert_equal [dict get $export_migration target_node] [R 0 CLUSTER MYID]

        set import_create_time [dict get $import_migration create_time]
        assert {$import_create_time ne ""}
        set export_create_time [dict get $export_migration create_time]
        assert {$export_create_time ne ""}

        set import_last_update_time [dict get $import_migration last_update_time]
        assert {$import_last_update_time ne ""}
        set export_last_update_time [dict get $import_migration last_update_time]
        assert {$export_last_update_time ne ""}

        set import_last_ack_time [dict get $import_migration last_ack_time]
        assert {$import_last_ack_time ne ""}
        set export_last_ack_time [dict get $export_migration last_ack_time]
        assert {$export_last_ack_time ne ""}
        
        wait_for_condition 100 50 {
            [dict get [get_migration_by_name 0 $jobname] last_ack_time] ne $import_last_ack_time
        } else {
            fail "Import operation last ack time was not updated within 5 seconds"
        }
        wait_for_condition 100 50 {
            [dict get [get_migration_by_name 2 $jobname] last_ack_time] ne $export_last_ack_time
        } else {
            fail "Export operation last ack time was not updated within 5 seconds"
        }

        # Wait for some time to make sure update time will change (since it is in seconds)
        after 2000
        assert_match "OK" [R 2 CLUSTER CANCELSLOTMIGRATIONS]
        wait_for_migration_field 0 $jobname state failed

        set import_migration [get_migration_by_name 0 $jobname]
        set export_migration [get_migration_by_name 2 $jobname]

        assert {[dict get $import_migration last_update_time] ne $import_last_update_time}
        assert {[dict get $export_migration last_update_time] ne $export_last_update_time}

        assert_equal [dict get $import_migration create_time] $import_create_time
        assert_equal [dict get $export_migration create_time] $export_create_time

        assert_equal [dict get $export_migration remaining_repl_size] 0
        assert_equal [dict get $import_migration remaining_repl_size] 0

        set_debug_prevent_pause 0
    }

    test "CLUSTER GETSLOTMIGRATIONS command log removed over max len" {
        set_debug_prevent_pause 1

        # Add a new entry and the old should get popped
        assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
        set jobname2 [get_job_name 2 16383]
        wait_for_migration_field 2 $jobname2 state waiting-to-pause
        assert_match "OK" [R 2 CLUSTER CANCELSLOTMIGRATIONS]

        set import_migration [get_migration_by_name 0 $jobname2]
        set export_migration [get_migration_by_name 2 $jobname2]
        assert {$import_migration ne ""}
        assert {$export_migration ne ""}

        # We enforce limits only in serverCron
        wait_for_condition 100 50 {
            [get_migration_by_name 0 $jobname] eq "" && [get_migration_by_name 2 $jobname] eq ""
        } else {
            fail "Old CLUSTER GETSLOTMIGRATIONS entry not removed after 5 seconds of max-len reached"
    }

        # Cleanup
        set_debug_prevent_pause 0
        assert_match "OK" [R 0 CONFIG SET cluster-slot-migration-log-max-len 1000]
        assert_match "OK" [R 2 CONFIG SET cluster-slot-migration-log-max-len 1000]
    }

    test "Manual and atomic slot migration are mutually exclusive" {
        set_debug_prevent_pause 1

        # Shouldn't be able to use SETSLOT when CLUSTER MIGRATESLOTS is running
        assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
        set jobname [get_job_name 2 16383]
        wait_for_migration_field 2 $jobname state waiting-to-pause
        assert_error "*Slot import in progress*" {R 0 CLUSTER SETSLOT 0 MIGRATING $node1_id}
        assert_error "*Slot import in progress*" {R 0 CLUSTER SETSLOT 0 IMPORTING $node1_id}
        assert_error "*Slot export in progress*" {R 2 CLUSTER SETSLOT 0 MIGRATING $node1_id}
        assert_error "*Slot export in progress*" {R 2 CLUSTER SETSLOT 0 IMPORTING $node1_id}
        assert_match "OK" [R 2 CLUSTER CANCELSLOTMIGRATIONS]
        wait_for_migration_field 0 $jobname state failed

        # Shouldn't be able to use CLUSTER MIGRATESLOTS when SETSLOT was used on source.
        # SETSLOT replies only after the replica acks it, and with NOREPLICAS when
        # the ack takes longer than TIMEOUT. A slow runner can exceed the default
        # 2 seconds, so allow 30 seconds.
        assert_match "OK" [R 2 CLUSTER SETSLOT 0 IMPORTING $node0_id TIMEOUT 30000]
        assert_error "*Slots are being manually imported*" {R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id}
        assert_match "OK" [R 2 CLUSTER SETSLOT 0 STABLE TIMEOUT 30000]

        # Same for the target
        assert_match "OK" [R 0 CLUSTER SETSLOT 16383 IMPORTING $node2_id TIMEOUT 30000]
        assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
        set jobname [get_job_name 2 16383]
        wait_for_migration_field 2 $jobname state failed
        assert_match {*Slots are being manually imported*} [dict get [get_migration_by_name 2 $jobname] message]
        assert_match "OK" [R 0 CLUSTER SETSLOT 16383 STABLE TIMEOUT 30000]

        # Cleanup
        set_debug_prevent_pause 0
    }

    set 0_slot_tag "{06S}"
    set 1_slot_tag "{Qi}"
    set 5462_slot_tag "{450}"
    set 16379_slot_tag "{YY}"
    set 16380_slot_tag "{wu}"
    set 16381_slot_tag "{0TG}"
    set 16382_slot_tag "{4oi}"
    set 16383_slot_tag "{6ZJ}"

    test "Test CLUSTER CANCELSLOTMIGRATIONS" {
        set_debug_prevent_pause 1
        assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16382 16382 NODE $node0_id]
        assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
        set jobname1 [get_job_name 2 16382]
        set jobname2 [get_job_name 2 16383]
        wait_for_migration_field 2 $jobname1 state waiting-to-pause
        wait_for_migration_field 2 $jobname2 state waiting-to-pause

        # Also up on the target
        assert {[dict get [get_migration_by_name 0 $jobname1] state] eq "waiting-for-paused"}
        assert {[dict get [get_migration_by_name 0 $jobname2] state] eq "waiting-for-paused"}

        assert_match "OK" [R 2 CLUSTER CANCELSLOTMIGRATIONS]

        # Jobs are no longer up, migration logs say cancelled
        assert {[dict get [get_migration_by_name 2 $jobname1] state] eq "cancelled"}
        assert {[dict get [get_migration_by_name 2 $jobname2] state] eq "cancelled"}
        wait_for_migration_field 0 $jobname1 state failed
        wait_for_migration_field 0 $jobname2 state failed

        # Do it again, but during snapshotting
        # 50 keys * 100ms/key = 5 sec snapshot time
        R 2 CONFIG SET rdb-key-save-delay 100000
        populate 50 "$16383_slot_tag:1:" 1000 -2
        assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
        set jobname [get_job_name 2 16383]
        wait_for_migration_field 2 $jobname state snapshotting
        assert_match "OK" [R 2 CLUSTER CANCELSLOTMIGRATIONS]
        R 2 CONFIG SET rdb-key-save-delay 0

        # Jobs are no longer up, migration logs say cancelled
        assert {[dict get [get_migration_by_name 2 $jobname] state] eq "cancelled"}
        wait_for_migration_field 0 $jobname state failed

        # Cleanup
        set_debug_prevent_pause 0
    }

    test "Slot migration won't migrate the functions" {
        assert_does_not_resync {
            # R 2 load a function then trigger a slot migration to R 0
            set_debug_prevent_pause 1
            populate 1 "$16383_slot_tag:" 1000 -2
            R 2 function load {#!lua name=test1
                server.register_function('test1', function() return 'hello1' end)
            }
            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
            set jobname [get_job_name 2 16383]

            # Load a function after the snapshot
            wait_for_migration_field 2 $jobname state waiting-to-pause
            populate 1 "$16383_slot_tag:" 1000 -2
            R 2 function load {#!lua name=test2
                server.register_function('test2', function() return 'hello2' end)
            }
            set_debug_prevent_pause 0
            wait_for_migration 0 16383

            # Make sure R 0 does not have any function.
            assert_match {} [R 0 function list]

            # R 0 load a function then migrate the slot back to R 2
            set_debug_prevent_pause 1
            populate 1 "$16383_slot_tag:" 1000 0
            R 0 function load {#!lua name=test1
                server.register_function('test1', function() return 'hello1' end)
            }
            assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node2_id]
            set jobname [get_job_name 0 16383]

            # Load a function after the snapshot
            wait_for_migration_field 0 $jobname state waiting-to-pause
            populate 1 "$16383_slot_tag:" 1000 0
            R 0 function load {#!lua name=test2
                server.register_function('test2', function() return 'hello2' end)
            }
            set_debug_prevent_pause 0
            wait_for_migration 2 16383

            # Cleanup for next test
            assert_match "OK" [R 0 FLUSHDB SYNC]
            assert_match "OK" [R 0 FUNCTION FLUSH SYNC]
            assert_match "OK" [R 2 FLUSHDB SYNC]
            assert_match "OK" [R 2 FUNCTION FLUSH SYNC]
        }
    }

    test "Single source import - one shot" {
        assert_does_not_resync {
            # Populate data before migration
            populate 1000 "$16383_slot_tag:" 1000 -2

            # Perform one-shot import
            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
            set jobname [get_job_name 2 16383]
            wait_for_migration 0 16383

            # Keys successfully migrated
            assert_match "1000" [R 0 CLUSTER COUNTKEYSINSLOT 16383]
            assert_match "0" [R 2 CLUSTER COUNTKEYSINSLOT 16383]

            # Also eventually reflected in replicas
            wait_for_countkeysinslot 3 16383 1000
            wait_for_countkeysinslot 5 16383 0

            # Migration log shows success on both ends
            assert {[dict get [get_migration_by_name 0 $jobname] state] eq "success"}
            assert {[dict get [get_migration_by_name 2 $jobname] state] eq "success"}

            # Cleanup for next test
            assert_match "OK" [R 0 FLUSHDB SYNC]
            assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node2_id]
            wait_for_migration 2 16383
        }
    }

    test "Slot migration DBSIZE after migration" {
        assert_does_not_resync {
            # Populate data before migration
            populate 1000 "$16381_slot_tag:" 1000 -2
            populate 1000 "$16382_slot_tag:" 1000 -2
            populate 1000 "$16383_slot_tag:" 1000 -2
            wait_for_countkeysinslot 5 16381 1000
            wait_for_countkeysinslot 5 16382 1000
            wait_for_countkeysinslot 5 16383 1000
            assert_equal "3000" [R 2 DBSIZE]
            assert_equal "0" [R 0 DBSIZE]
            assert_equal "3000" [R 5 DBSIZE]
            assert_equal "0" [R 3 DBSIZE]

            foreach slot_to_migrate {16381 16382 16383} {
                # Perform one-shot migration
                assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE $slot_to_migrate $slot_to_migrate NODE $node0_id]
                set jobname [get_job_name 2 $slot_to_migrate]
                wait_for_migration 0 $slot_to_migrate
                wait_for_migration_field 0 $jobname state success
                wait_for_migration_field 2 $jobname state success

                # Reflected in DBSIZE
                assert_match "1000" [R 0 CLUSTER COUNTKEYSINSLOT $slot_to_migrate]
                assert_match "0" [R 2 CLUSTER COUNTKEYSINSLOT $slot_to_migrate]
                assert_equal "2000" [R 2 DBSIZE]
                assert_equal "1000" [R 0 DBSIZE]
                wait_for_countkeysinslot 3 $slot_to_migrate 1000
                wait_for_countkeysinslot 5 $slot_to_migrate 0
                assert_equal "2000" [R 5 DBSIZE]
                assert_equal "1000" [R 3 DBSIZE]

                # Perform migration back
                assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE $slot_to_migrate $slot_to_migrate NODE $node2_id]
                set jobname [get_job_name 0 $slot_to_migrate]
                wait_for_migration 2 $slot_to_migrate
                wait_for_migration_field 0 $jobname state success
                wait_for_migration_field 2 $jobname state success

                # Reflected in DBSIZE
                assert_equal "3000" [R 2 DBSIZE]
                assert_equal "0" [R 0 DBSIZE]
                wait_for_countkeysinslot 5 $slot_to_migrate 1000
                wait_for_countkeysinslot 3 $slot_to_migrate 0
                assert_equal "3000" [R 5 DBSIZE]
                assert_equal "0" [R 3 DBSIZE]
            }

            # Cleanup for next test
            assert_match "OK" [R 2 FLUSHDB SYNC]
        }
    }

    test "Single source import - two phase" {
        assert_does_not_resync {
            set_debug_prevent_pause 1

            # Load data before the snapshot
            populate 333 "$16383_slot_tag:1:" 1000 -2

            # Load data while the snapshot is ongoing
            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
            set jobname [get_job_name 2 16383]
            populate 333 "$16383_slot_tag:2:" 1000 -2

            # Load data after the snapshot
            wait_for_migration_field 2 $jobname state waiting-to-pause
            populate 334 "$16383_slot_tag:3:" 1000 -2

            # Allow migration to complete and verify
            set_debug_prevent_pause 0
            wait_for_migration 0 16383
            assert_match "1000" [R 0 CLUSTER COUNTKEYSINSLOT 16383]
            assert_match "0" [R 2 CLUSTER COUNTKEYSINSLOT 16383]

            # Also eventually reflected in replicas
            wait_for_countkeysinslot 3 16383 1000
            wait_for_countkeysinslot 5 16383 0

            # Migration log shows success on both ends
            assert {[dict get [get_migration_by_name 0 $jobname] state] eq "success"}
            assert {[dict get [get_migration_by_name 2 $jobname] state] eq "success"}

            # Cleanup for the next test
            assert_match "OK" [R 0 FLUSHDB SYNC]
            assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node2_id]
            wait_for_migration 2 16383
        }
    }

    test "Slot Migration cleanup propagates CLUSTER FLUSHSLOT" {
        # Populate data before migration
        populate 1000 "$16383_slot_tag:" 1000 -2

        # Attach stream listener to Node 2 (the exporting node)
        set repl [attach_to_replication_stream_on_connection -2]

        # Perform slot migration
        assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
        set jobname [get_job_name 2 16383]
        wait_for_migration 0 16383

        # Keys successfully migrated
        assert_match "1000" [R 0 CLUSTER COUNTKEYSINSLOT 16383]
        assert_match "0" [R 2 CLUSTER COUNTKEYSINSLOT 16383]

        # Also eventually reflected in replicas
        wait_for_countkeysinslot 3 16383 1000
        wait_for_countkeysinslot 5 16383 0

        # Migration log shows success on both ends
        assert {[dict get [get_migration_by_name 0 $jobname] state] eq "success"}
        assert {[dict get [get_migration_by_name 2 $jobname] state] eq "success"}

        # Node 2 has already cleaned up slot 16383 synchronously at this point,
        # so anything it propagated for the cleanup is ahead of this FLUSHDB in
        # its replication stream. Use it as an end marker so we can verify the
        # whole cleanup without relying on timing.
        assert_match "OK" [R 2 FLUSHDB SYNC]

        set found_flushslot 0
        set found_individual_dels 0
        while 1 {
            set cmd [read_from_replication_stream $repl]
            if {$cmd eq ""} {
                fail "Timed out waiting for the FLUSHDB marker in the replication stream of node 2"
            }
            set cmdname [lindex $cmd 0]
            if {$cmdname eq "ping"} continue
            if {$cmdname eq "flushdb"} break
            if {$cmdname eq "cluster" && [string equal -nocase [lindex $cmd 1] "flushslot"]} {
                assert_equal 16383 [lindex $cmd 2]
                incr found_flushslot
            } elseif {$cmdname eq "del" || $cmdname eq "unlink"} {
                incr found_individual_dels
            }
        }

        # Exactly one CLUSTER FLUSHSLOT and no per-key DEL/UNLINK.
        assert_equal 1 $found_flushslot
        assert_equal 0 $found_individual_dels

        close_replication_stream $repl

        # Cleanup for next test
        assert_match "OK" [R 0 FLUSHDB SYNC]
        assert_match "OK" [R 0 SAVE]
        assert_match "OK" [R 2 SAVE]
        assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node2_id]
        wait_for_migration 2 16383
    }

    test "Slot Migration cleanup aborts EXEC of clients watching keys in the slot" {
        R 2 set "$16383_slot_tag:watched" "value"
        set watcher [valkey_client_by_addr [srv -2 host] [srv -2 port]]
        $watcher watch "$16383_slot_tag:watched"

        assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
        wait_for_migration 0 16383
        assert_match "0" [R 2 CLUSTER COUNTKEYSINSLOT 16383]

        # The key was dropped from node 2, so the transaction must be aborted.
        $watcher multi
        $watcher ping
        assert_equal {} [$watcher exec]
        $watcher close

        # Cleanup for next test
        assert_match "OK" [R 0 FLUSHDB SYNC]
        assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node2_id]
        wait_for_migration 2 16383
    }

    test "Slot Migration cleanup unblocks clients blocked on a stream in the slot" {
        R 2 xadd "$16383_slot_tag:stream" * field value
        R 2 xgroup create "$16383_slot_tag:stream" group $

        set rd [valkey_deferring_client_by_addr [srv -2 host] [srv -2 port]]
        $rd xreadgroup group group consumer block 0 streams "$16383_slot_tag:stream" >
        wait_for_blocked_clients_count 1 100 10 -2

        assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
        wait_for_migration 0 16383
        assert_match "0" [R 2 CLUSTER COUNTKEYSINSLOT 16383]

        # The stream is gone from node 2, so the client must not stay blocked.
        wait_for_blocked_clients_count 0 100 10 -2
        catch {$rd read} err
        assert {[string match "*MOVED*" $err] || [string match "*NOGROUP*" $err]}
        $rd close

        # Cleanup for next test
        assert_match "OK" [R 0 FLUSHDB SYNC]
        assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node2_id]
        wait_for_migration 2 16383
    }

    test "Slot Migration cleanup propagates CLUSTER FLUSHSLOT SYNC without lazyfree-lazy-server-del" {
        set orig_lazy [lindex [R 2 CONFIG GET lazyfree-lazy-server-del] 1]
        R 2 CONFIG SET lazyfree-lazy-server-del no

        populate 100 "$16383_slot_tag:" 1000 -2
        # Also a key in another database: one FLUSHSLOT covers every database.
        R 2 SELECT 1
        R 2 SET "$16383_slot_tag:db1" value
        R 2 SELECT 0
        wait_for_countkeysinslot 5 16383 100
        R 5 SELECT 1
        wait_for_condition 50 100 {
            [R 5 DBSIZE] eq 1
        } else {
            fail "Node 5 did not get the key in db 1"
        }

        set repl [attach_to_replication_stream_on_connection -2]

        assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
        wait_for_migration 0 16383
        assert_match "0" [R 2 CLUSTER COUNTKEYSINSLOT 16383]
        wait_for_countkeysinslot 5 16383 0
        wait_for_condition 50 100 {
            [R 5 DBSIZE] eq 0
        } else {
            fail "Node 5 did not drop the key in db 1"
        }
        R 5 SELECT 0

        # Node 2 has already cleaned up the slot, so use a FLUSHDB as an end
        # marker in its replication stream.
        assert_match "OK" [R 2 FLUSHDB SYNC]

        set flushslots {}
        set found_individual_dels 0
        while 1 {
            set cmd [read_from_replication_stream $repl]
            if {$cmd eq ""} {
                fail "Timed out waiting for the FLUSHDB marker in the replication stream of node 2"
            }
            set cmdname [lindex $cmd 0]
            if {$cmdname eq "flushdb"} break
            if {$cmdname eq "cluster" && [string equal -nocase [lindex $cmd 1] "flushslot"]} {
                lappend flushslots [lrange $cmd 2 end]
            } elseif {$cmdname eq "del" || $cmdname eq "unlink"} {
                incr found_individual_dels
            }
        }

        # The replica must free the slot the same way as the primary did, so
        # the FLUSHSLOT says SYNC instead of leaving it to the replica's config.
        assert_equal {{16383 SYNC}} $flushslots
        assert_equal 0 $found_individual_dels

        close_replication_stream $repl

        # Cleanup for next test. Attaching to the replication stream made node 2
        # write an RDB file with the keys above, so save again without them.
        R 2 CONFIG SET lazyfree-lazy-server-del $orig_lazy
        assert_match "OK" [R 0 FLUSHALL SYNC]
        assert_match "OK" [R 0 SAVE]
        assert_match "OK" [R 2 SAVE]
        assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node2_id]
        wait_for_migration 2 16383
    }

    test "Cancelled slot import cleanup propagates CLUSTER FLUSHSLOT on the target" {
        # 50 keys * 100ms/key = 5 sec snapshot time
        R 2 CONFIG SET rdb-key-save-delay 100000
        populate 50 "$16383_slot_tag:" 1000 -2

        # Attach stream listener to Node 0 (the importing node)
        set repl [attach_to_replication_stream_on_connection 0]

        assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
        set jobname [get_job_name 2 16383]
        wait_for_migration_field 2 $jobname state snapshotting

        # Let the target import some of the keys, then cancel on the source.
        wait_for_condition 100 100 {
            [R 0 CLUSTER COUNTKEYSINSLOT 16383] > 0
        } else {
            fail "Node 0 did not import any key"
        }
        assert_match "OK" [R 2 CLUSTER CANCELSLOTMIGRATIONS]
        R 2 CONFIG SET rdb-key-save-delay 0
        wait_for_migration_field 0 $jobname state failed
        wait_for_countkeysinslot 0 16383 0
        wait_for_countkeysinslot 3 16383 0

        # Node 0 has dropped what it imported, so anything it propagated for
        # that is ahead of this FLUSHDB in its replication stream. Use it as an
        # end marker so we can verify the whole cleanup.
        assert_match "OK" [R 0 FLUSHDB SYNC]

        # The target drops what it imported with a single CLUSTER FLUSHSLOT.
        set flushslots {}
        set found_individual_dels 0
        while 1 {
            set cmd [read_from_replication_stream $repl]
            if {$cmd eq ""} {
                fail "Timed out waiting for the FLUSHDB marker in the replication stream of node 0"
            }
            set cmdname [lindex $cmd 0]
            if {$cmdname eq "flushdb"} break
            if {$cmdname eq "cluster" && [string equal -nocase [lindex $cmd 1] "flushslot"]} {
                lappend flushslots [lrange $cmd 2 end]
            } elseif {$cmdname eq "del" || $cmdname eq "unlink"} {
                incr found_individual_dels
            }
        }
        assert_equal {{16383 ASYNC}} $flushslots
        assert_equal 0 $found_individual_dels
        close_replication_stream $repl

        # Cleanup for next test
        assert_match "OK" [R 2 FLUSHDB SYNC]
        assert_match "OK" [R 0 SAVE]
        assert_match "OK" [R 2 SAVE]
    }

    proc verify_client_flag {idx flag expected_count} {
        set clients [split [string trim [R $idx client list]] "\r\n"]
        set found 0
        foreach client $clients {
            if {[regexp "flags=\[a-zA-Z\]*$flag" $client]} {
                incr found
            }
        }
        if {$found ne $expected_count} {
            fail "Expected $flag to appear in client list $expected_count times, got $found: $clients"
        }
    }

    test "Slot migration seen in client flags" {
        assert_does_not_resync {
            set_debug_prevent_pause 1

            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
            set jobname [get_job_name 2 16383]
            wait_for_migration_field 2 $jobname state waiting-to-pause

            # Check the flags
            verify_client_flag 0 "E" 0
            verify_client_flag 2 "E" 1
            verify_client_flag 0 "i" 1
            verify_client_flag 2 "i" 0
            assert_match "id=*" [R 2 CLIENT LIST FLAGS E]
            assert_equal "" [R 2 CLIENT LIST FLAGS i]
            assert_equal "" [R 0 CLIENT LIST FLAGS E]
            assert_match "id=*" [R 0 CLIENT LIST FLAGS i]

            set_debug_prevent_pause 0
            wait_for_migration 0 16383

            # Check the flags again
            verify_client_flag 0 "E" 0
            verify_client_flag 2 "E" 0
            verify_client_flag 0 "i" 0
            verify_client_flag 2 "i" 0
            assert_equal "" [R 2 CLIENT LIST FLAGS E]
            assert_equal "" [R 2 CLIENT LIST FLAGS i]
            assert_equal "" [R 0 CLIENT LIST FLAGS E]
            assert_equal "" [R 0 CLIENT LIST FLAGS i]

            # Cleanup for the next test
            assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node2_id]
            wait_for_migration 2 16383
        }
    }

    test "Import with hz set to 1" {
        assert_does_not_resync {
            test_config_set {R 0} hz 1
            test_config_set {R 2} hz 1

            # Populate data before migration
            populate 1000 "$16383_slot_tag:" 1000 -2

            # Perform one-shot import
            assert_equal "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
            set jobname [get_job_name 2 16383]
            wait_for_migration 0 16383

            # Keys successfully migrated
            assert_equal 1000 [R 0 CLUSTER COUNTKEYSINSLOT 16383]
            assert_equal 0 [R 2 CLUSTER COUNTKEYSINSLOT 16383]

            # Also eventually reflected in replicas
            wait_for_countkeysinslot 3 16383 1000
            wait_for_countkeysinslot 5 16383 0

            # Migration log shows success on both ends
            assert_equal [dict get [get_migration_by_name 0 $jobname] state] "success"
            assert_equal [dict get [get_migration_by_name 2 $jobname] state] "success"

            # Cleanup for next test
            assert_equal "OK" [R 0 FLUSHDB SYNC]
            assert_equal "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node2_id]
            wait_for_migration 2 16383
        }
    }

    # Catch-all test for covering commands sent during incremental replication
    test "Single source import - Incremental Command Coverage" {
        assert_does_not_resync {
            set_debug_prevent_pause 1

            # Do the snapshot
            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
            set jobname [get_job_name 2 16383]
            wait_for_migration_field 2 $jobname state waiting-to-pause

            # Multi/Exec should propagate without issue
            assert_match "OK" [R 2 MULTI]
            assert_match "QUEUED" [R 2 SET $16383_slot_tag:key1 my_value1]
            assert_match "QUEUED" [R 2 SET $16383_slot_tag:key2 my_value2]
            assert_match "QUEUED" [R 2 SET $16383_slot_tag:key3 my_value3]
            assert_match "OK OK OK" [R 2 EXEC]
            wait_for_countkeysinslot 0 16383 3
            wait_for_countkeysinslot 3 16383 3

            # Other databases should SELECT and propagate as expected
            assert_match "OK" [R 2 SELECT 15]
            assert_match "OK" [R 2 SET $16383_slot_tag:key1 my_value1]
            assert_match "OK" [R 2 SELECT 0]

            # Allow migration to complete
            set_debug_prevent_pause 0
            wait_for_migration 0 16383

            # Validate MULTI/EXEC
            assert_match "3" [R 0 CLUSTER COUNTKEYSINSLOT 16383]
            assert_match "my_value1" [R 0 GET $16383_slot_tag:key1]
            assert_match "my_value2" [R 0 GET $16383_slot_tag:key2]
            assert_match "my_value3" [R 0 GET $16383_slot_tag:key3]
            assert_match "0" [R 2 CLUSTER COUNTKEYSINSLOT 16383]

            # Validate Select
            assert_match "OK" [R 0 SELECT 15]
            assert_match "1" [R 0 CLUSTER COUNTKEYSINSLOT 16383]
            assert_match "my_value1" [R 0 GET $16383_slot_tag:key1]
            assert_match "OK" [R 0 SELECT 0]
            assert_match "OK" [R 2 SELECT 15]
            assert_match "0" [R 2 CLUSTER COUNTKEYSINSLOT 16383]
            assert_match "OK" [R 2 SELECT 0]

            # Also eventually reflected in replicas
            wait_for_countkeysinslot 3 16383 3
            wait_for_countkeysinslot 5 16383 0
            assert_match "OK" [R 3 SELECT 15]
            assert_match "1" [R 3 CLUSTER COUNTKEYSINSLOT 16383]
            assert_match "OK" [R 3 SELECT 0]
            assert_match "OK" [R 5 SELECT 15]
            assert_match "0" [R 5 CLUSTER COUNTKEYSINSLOT 16383]
            assert_match "OK" [R 5 SELECT 0]

            # Migration log shows success on both ends
            assert {[dict get [get_migration_by_name 0 $jobname] state] eq "success"}
            assert {[dict get [get_migration_by_name 2 $jobname] state] eq "success"}

            # Cleanup for the next test
            assert_match "OK" [R 0 FLUSHALL SYNC]
            assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node2_id]
            wait_for_migration 2 16383
        }
    }

    test "Single source import - write during snapshot is applied to the right database" {
        assert_does_not_resync {
            set_debug_prevent_pause 1

            # A key in db 15 makes the snapshot end in db 15 on the target.
            assert_match "OK" [R 2 SET $16383_slot_tag:balance 100]
            for {set i 0} {$i < 5} {incr i} {
                assert_match "OK" [R 2 SET $16383_slot_tag:pad$i p]
            }
            assert_match "OK" [R 2 SELECT 15]
            assert_match "OK" [R 2 SET $16383_slot_tag:balance 500]
            assert_match "OK" [R 2 SELECT 0]

            # 7 keys * 200ms/key keeps the snapshot running during the write below.
            R 2 CONFIG SET rdb-key-save-delay 200000
            set errcode [catch {
                assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
                set jobname [get_job_name 2 16383]
                wait_for_migration_field 2 $jobname state snapshotting
                assert_equal 101 [R 2 INCRBY $16383_slot_tag:balance 1]
            } errmsg options]

            # Restore even on failure, a leaked delay slows every later test.
            R 2 CONFIG SET rdb-key-save-delay 0
            if {$errcode} {
                catch {R 2 CLUSTER CANCELSLOTMIGRATIONS}
                set_debug_prevent_pause 0
                R 2 SELECT 15
                R 2 DEL $16383_slot_tag:balance
                R 2 SELECT 0
                R 2 DEL $16383_slot_tag:balance $16383_slot_tag:pad0 $16383_slot_tag:pad1 $16383_slot_tag:pad2 $16383_slot_tag:pad3 $16383_slot_tag:pad4
                return -options $options $errmsg
            }

            set_debug_prevent_pause 0
            wait_for_migration 0 16383

            # The db 0 write must not run in db 15 on the target.
            assert_equal 101 [R 0 GET $16383_slot_tag:balance]
            assert_match "OK" [R 0 SELECT 15]
            assert_equal 500 [R 0 GET $16383_slot_tag:balance]
            assert_match "OK" [R 0 SELECT 0]

            # Cleanup for the next test
            assert_match "OK" [R 0 FLUSHALL SYNC]
            assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node2_id]
            wait_for_migration 2 16383
        }
    }

    # Test with both migrating slot < existing slot and vice versa, since a lot of the
    # kvstore logic is ordering dependent
    foreach testcase [list \
        [list 0 2 3 5 $node2_id 0 $0_slot_tag 16383 $16383_slot_tag] \
        [list 2 0 5 3 $node0_id 16383 $16383_slot_tag 0 $0_slot_tag] \
    ] {
        lassign $testcase source_idx target_idx source_repl_idx target_repl_idx target_id slot_to_migrate slot_to_migrate_tag slot_to_test slot_to_test_tag
        set_debug_prevent_pause 1
        test "Importing key containment (slot $slot_to_migrate from node $source_idx to $target_idx) - start migration" {
            populate 1000 "$slot_to_migrate_tag:1:" 1000 -$source_idx false 1000
            assert_match "OK" [R $source_idx CLUSTER MIGRATESLOTS SLOTSRANGE $slot_to_migrate $slot_to_migrate NODE $target_id]
            set jobname [get_job_name $source_idx $slot_to_migrate]
            wait_for_migration_field $source_idx $jobname state waiting-to-pause

            assert_match "1000" [R $target_idx CLUSTER COUNTKEYSINSLOT $slot_to_migrate]
            wait_for_countkeysinslot $target_repl_idx $slot_to_migrate 1000
        }
        foreach node_under_test [list \
            [list $target_idx "Primary"] \
            [list $target_repl_idx "Replica"] \
        ] {
            lassign $node_under_test node_idx node_type
            test "$node_type importing key containment (slot $slot_to_migrate from node $source_idx to $target_idx) - DBSIZE command excludes importing keys" {
                assert_match "0" [R $node_idx DBSIZE]
                assert_match "OK" [R $target_idx SET $slot_to_test_tag:my_key my_value]
                wait_for_countkeysinslot $node_idx $slot_to_test 1
                assert_match "1" [R $node_idx DBSIZE]
                assert_match "1" [R $target_idx DEL $slot_to_test_tag:my_key]
                wait_for_countkeysinslot $node_idx $slot_to_test 0
            }
            test "$node_type importing key containment (slot $slot_to_migrate from node $source_idx to $target_idx) - KEYS command excludes importing keys" {
                assert_match "" [R $node_idx KEYS *]
                assert_match "" [R $node_idx KEYS $slot_to_migrate_tag:*]
                assert_match "OK" [R $target_idx SET $slot_to_test_tag:my_key my_value]
                wait_for_countkeysinslot $node_idx $slot_to_test 1
                assert_match "{$slot_to_test_tag:my_key}" [R $node_idx KEYS *]
                assert_match "" [R $node_idx KEYS $slot_to_migrate_tag:*]
                assert_match "1" [R $target_idx DEL $slot_to_test_tag:my_key]
                wait_for_countkeysinslot $node_idx $slot_to_test 0
            }
            test "$node_type importing key containment (slot $slot_to_migrate from node $source_idx to $target_idx) - SCAN command excludes importing keys" {
                assert_match "0 {}" [R $node_idx SCAN 0]
                assert_match "OK" [R $target_idx SET $slot_to_test_tag:my_key my_value]
                wait_for_countkeysinslot $node_idx $slot_to_test 1
                assert_match "0 {{$slot_to_test_tag:my_key}}" [R $node_idx SCAN 0]
                assert_match "1" [R $target_idx DEL $slot_to_test_tag:my_key]
                wait_for_countkeysinslot $node_idx $slot_to_test 0
            }
            test "$node_type importing key containment (slot $slot_to_migrate from node $source_idx to $target_idx) - RANDOMKEY command excludes importing keys" {
                assert_match "" [R $node_idx RANDOMKEY]
                assert_match "OK" [R $target_idx SET $slot_to_test_tag:my_key my_value]
                wait_for_countkeysinslot $node_idx $slot_to_test 1
                assert_match "$slot_to_test_tag:my_key" [R $node_idx RANDOMKEY]
                assert_match "1" [R $target_idx DEL $slot_to_test_tag:my_key]
                wait_for_countkeysinslot $node_idx $slot_to_test 0
            }
            test "Let nodes converge after importing key containment tests" {
                wait_for_condition 50 100 {
                    [R $target_idx debug digest] eq [R $target_repl_idx debug digest]
                } else {
                    fail "Target and its replica have different digests: [R $target_idx debug digest] VS [R $target_repl_idx debug digest]"
                }
            }
        }

        foreach eviction_policy {
            allkeys-random
            allkeys-lru
            allkeys-lfu
            volatile-random
            volatile-lru
            volatile-lfu
            volatile-ttl
        } {
            test "Primary importing key containment (slot $slot_to_migrate from node $source_idx to $target_idx) - $eviction_policy eviction excludes importing keys" {
                # Eviction should only touch non-importing keys
                setup_eviction_test $target_idx $eviction_policy {
                    # Do 1000 evictions
                    set old_evictions [s -$target_idx evicted_keys]
                    set batch 1
                    while 1 {
                        populate 1000 "$slot_to_test_tag:$batch:" 1000 -$target_idx false 1000
                        incr batch
                        if {[s -$target_idx evicted_keys] > [expr $old_evictions + 1000]} {
                            break
                        }
                    }
                    # Validate keys are there
                    assert_match "1000" [R $target_idx CLUSTER COUNTKEYSINSLOT $slot_to_migrate]
                }
            }
        }

        test "Primary importing key containment (slot $slot_to_migrate from node $source_idx to $target_idx) - active expiration excludes importing keys" {
            # Populate 1000 keys with 1 second timeout, and do the snapshot
            assert_match "OK" [R $source_idx FLUSHALL SYNC]
            assert_match "OK" [R $target_idx FLUSHALL SYNC]
            assert_match "OK" [R $source_idx DEBUG SET-ACTIVE-EXPIRE 0]
            assert_match "OK" [R $target_idx DEBUG SET-ACTIVE-EXPIRE 0]
            populate 1000 "$slot_to_migrate_tag:1:" 1000 -$source_idx false 0.5
            populate 1000 "$slot_to_test_tag:1:" 1000 -$target_idx false 0.5
            assert_match "1" [R $source_idx HSETEX "$slot_to_migrate_tag:hfe" PX 500 FIELDS 1 field value]
            assert_match "1" [R $target_idx HSETEX "$slot_to_test_tag:hfe" PX 500 FIELDS 1 field value]
            assert_match "OK" [R $source_idx CLUSTER MIGRATESLOTS SLOTSRANGE $slot_to_migrate $slot_to_migrate NODE $target_id]
            set jobname [get_job_name $source_idx $slot_to_migrate]
            wait_for_migration_field $source_idx $jobname state waiting-to-pause
            assert_match "1001" [R $target_idx CLUSTER COUNTKEYSINSLOT $slot_to_migrate]

            # Unpause target expirations
            assert_match "OK" [R $target_idx DEBUG SET-ACTIVE-EXPIRE 1]

            # Wait for active expiration
            wait_for_countkeysinslot $target_idx $slot_to_test 0

            # Validate keys are still there
            assert_match "1001" [R $target_idx CLUSTER COUNTKEYSINSLOT $slot_to_migrate]

            # Resume source expirations
            assert_match "OK" [R $source_idx DEBUG SET-ACTIVE-EXPIRE 1]

            # Wait for the expirations to be propagated
            wait_for_countkeysinslot $target_idx $slot_to_migrate 0

            # Cleanup for the next test
            assert_match "OK" [R $source_idx FLUSHALL SYNC]
            assert_match "OK" [R $target_idx FLUSHALL SYNC]
            wait_for_migration_field $source_idx $jobname state failed
            wait_for_migration_field $target_idx $jobname state failed
        }
        set_debug_prevent_pause 0
    }

    test "Simultaneous imports" {
        assert_does_not_resync {
            # Populate data before migration
            populate 100 "$5462_slot_tag:1:" 1000 -1
            populate 100 "$16383_slot_tag:1:" 1000 -2

            # Prepare imports
            set_debug_prevent_pause 1
            assert_match "OK" [R 1 CLUSTER MIGRATESLOTS SLOTSRANGE 5462 5462 NODE $node0_id]
            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
            set jobname1 [get_job_name 1 5462]
            set jobname2 [get_job_name 2 16383]
            populate 100 "$5462_slot_tag:2:" 1000 -1
            populate 100 "$16383_slot_tag:2:" 1000 -2
            wait_for_migration_field 1 $jobname1 state waiting-to-pause
            wait_for_migration_field 2 $jobname2 state waiting-to-pause
            populate 100 "$5462_slot_tag:3:" 1000 -1
            populate 100 "$16383_slot_tag:3:" 1000 -2

            # Do the imports
            set_debug_prevent_pause 0
            wait_for_migration 0 5462
            wait_for_migration 0 16383
            assert_match "300" [R 0 CLUSTER COUNTKEYSINSLOT 5462]
            assert_match "300" [R 0 CLUSTER COUNTKEYSINSLOT 16383]
            assert_match "0" [R 1 CLUSTER COUNTKEYSINSLOT 5462]
            assert_match "0" [R 2 CLUSTER COUNTKEYSINSLOT 16383]

            # Also eventually reflected in replicas
            wait_for_countkeysinslot 3 5462 300
            wait_for_countkeysinslot 3 16383 300
            wait_for_countkeysinslot 4 5462 0
            wait_for_countkeysinslot 5 16383 0

            # Migration logs shows success on both ends
            assert {[dict get [get_migration_by_name 0 $jobname1] state] eq "success"}
            assert {[dict get [get_migration_by_name 1 $jobname1] state] eq "success"}
            assert {[dict get [get_migration_by_name 0 $jobname2] state] eq "success"}
            assert {[dict get [get_migration_by_name 2 $jobname2] state] eq "success"}

            # Cleanup for next test
            assert_match "OK" [R 0 FLUSHDB SYNC]
            assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 5462 5462 NODE $node1_id]
            wait_for_migration 1 5462
            assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node2_id]
            wait_for_migration 2 16383
        }
    }

    test "Simultaneous exports" {
        ensure_slot_on_node 2 16382
        ensure_slot_on_node 2 16383
        assert_does_not_resync {
            # Populate data before migration
            populate 100 "$16382_slot_tag:1:" 1000 -2
            populate 100 "$16383_slot_tag:1:" 1000 -2

            # Prepare imports
            set_debug_prevent_pause 1
            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16382 16382 NODE $node0_id]
            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node1_id]
            set jobname1 [get_job_name 2 16382]
            set jobname2 [get_job_name 2 16383]
            populate 100 "$16382_slot_tag:2:" 1000 -2
            populate 100 "$16383_slot_tag:2:" 1000 -2
            wait_for_migration_field 2 $jobname1 state waiting-to-pause
            wait_for_migration_field 2 $jobname2 state waiting-to-pause
            populate 100 "$16382_slot_tag:3:" 1000 -2
            populate 100 "$16383_slot_tag:3:" 1000 -2

            # Finish the migrations
            set_debug_prevent_pause 0
            wait_for_migration 0 16382
            assert_match "300" [R 0 CLUSTER COUNTKEYSINSLOT 16382]
            assert_match "0" [R 2 CLUSTER COUNTKEYSINSLOT 16382]

            wait_for_migration 1 16383
            assert_match "300" [R 1 CLUSTER COUNTKEYSINSLOT 16383]
            assert_match "0" [R 2 CLUSTER COUNTKEYSINSLOT 16383]

            # Also eventually reflected in replicas
            wait_for_countkeysinslot 3 16382 300
            wait_for_countkeysinslot 4 16383 300
            wait_for_countkeysinslot 5 16382 0
            wait_for_countkeysinslot 5 16383 0

            # Migration logs shows success on both ends
            assert {[dict get [get_migration_by_name 0 $jobname1] state] eq "success"}
            assert {[dict get [get_migration_by_name 2 $jobname1] state] eq "success"}
            assert {[dict get [get_migration_by_name 1 $jobname2] state] eq "success"}
            assert {[dict get [get_migration_by_name 2 $jobname2] state] eq "success"}

            # Cleanup for next test
            assert_match "OK" [R 0 FLUSHDB SYNC]
            assert_match "OK" [R 1 FLUSHDB SYNC]
            assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16382 16382 NODE $node2_id]
            wait_for_migration 2 16382
            assert_match "OK" [R 1 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node2_id]
            wait_for_migration 2 16383
        }
    }

    test "Multiple slot ranges from same source" {
        assert_does_not_resync {
            # Populate data before migration
            populate 100 "$16382_slot_tag:1:" 1000 -2
            populate 100 "$16383_slot_tag:1:" 1000 -2

            # Prepare imports
            set_debug_prevent_pause 1
            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16382 16382 NODE $node0_id]
            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
            set jobname1 [get_job_name 2 16382]
            set jobname2 [get_job_name 2 16383]
            populate 100 "$16382_slot_tag:2:" 1000 -2
            populate 100 "$16383_slot_tag:2:" 1000 -2
            wait_for_migration_field 2 $jobname1 state waiting-to-pause
            wait_for_migration_field 2 $jobname2 state waiting-to-pause
            populate 100 "$16382_slot_tag:3:" 1000 -2
            populate 100 "$16383_slot_tag:3:" 1000 -2

            # Do the imports
            set_debug_prevent_pause 0
            wait_for_migration 0 16382
            wait_for_migration 0 16383
            assert_match "300" [R 0 CLUSTER COUNTKEYSINSLOT 16382]
            assert_match "300" [R 0 CLUSTER COUNTKEYSINSLOT 16383]
            assert_match "0" [R 2 CLUSTER COUNTKEYSINSLOT 16382]
            assert_match "0" [R 2 CLUSTER COUNTKEYSINSLOT 16383]

            # Also eventually reflected in replicas
            wait_for_countkeysinslot 3 16382 300
            wait_for_countkeysinslot 3 16383 300
            wait_for_countkeysinslot 5 16382 0
            wait_for_countkeysinslot 5 16383 0

            # Migration logs shows success on both ends
            assert {[dict get [get_migration_by_name 0 $jobname1] state] eq "success"}
            assert {[dict get [get_migration_by_name 2 $jobname1] state] eq "success"}
            assert {[dict get [get_migration_by_name 0 $jobname2] state] eq "success"}
            assert {[dict get [get_migration_by_name 2 $jobname2] state] eq "success"}

            # Cleanup for next test
            assert_match "OK" [R 0 FLUSHDB SYNC]
            assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16382 16383 NODE $node2_id]
            wait_for_migration 2 16383
        }
    }

    test "Import slot range with multiple slots" {
        ensure_slot_on_node 2 16382
        ensure_slot_on_node 2 16383
        assert_does_not_resync {
            # Populate data before migration
            populate 500 "$16382_slot_tag:" 1000 -2
            populate 500 "$16383_slot_tag:" 1000 -2

            # Perform one-shot import
            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16382 16383 NODE $node0_id]
            set jobname [get_job_name 2 16382]
            wait_for_migration 0 16382

            # Keys successfully migrated
            assert_match "500" [R 0 CLUSTER COUNTKEYSINSLOT 16382]
            assert_match "500" [R 0 CLUSTER COUNTKEYSINSLOT 16383]
            assert_match "0" [R 2 CLUSTER COUNTKEYSINSLOT 16382]
            assert_match "0" [R 2 CLUSTER COUNTKEYSINSLOT 16383]

            # Also eventually reflected in replicas
            wait_for_countkeysinslot 3 16382 500
            wait_for_countkeysinslot 3 16383 500
            wait_for_countkeysinslot 5 16382 0
            wait_for_countkeysinslot 5 16383 0

            # Migration logs shows success on both ends
            assert {[dict get [get_migration_by_name 0 $jobname] state] eq "success"}
            assert {[dict get [get_migration_by_name 2 $jobname] state] eq "success"}

            # Cleanup for next test
            assert_match "OK" [R 0 FLUSHDB SYNC]
            assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16382 16383 NODE $node2_id]
            wait_for_migration 2 16383
        }
    }

    test "Import multiple slot ranges with multiple slots" {
        assert_does_not_resync {
            # Populate data before migration
            populate 250 "$16379_slot_tag:" 1000 -2
            populate 250 "$16380_slot_tag:" 1000 -2
            populate 250 "$16382_slot_tag:" 1000 -2
            populate 250 "$16383_slot_tag:" 1000 -2

            # Perform one-shot import
            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16379 16380 16382 16383 NODE $node0_id]
            set jobname [get_job_name 2 16383]
            wait_for_migration 0 16383

            # Keys successfully migrated
            foreach slot {16379 16380 16382 16383} {
                assert_match "250" [R 0 CLUSTER COUNTKEYSINSLOT $slot]
                assert_match "0" [R 2 CLUSTER COUNTKEYSINSLOT $slot]
                wait_for_countkeysinslot 3 $slot 250
                wait_for_countkeysinslot 5 $slot 0
            }

            # Migration logs shows success on both ends
            assert {[dict get [get_migration_by_name 0 $jobname] state] eq "success"}
            assert {[dict get [get_migration_by_name 2 $jobname] state] eq "success"}

            # Cleanup for next test
            assert_match "OK" [R 0 FLUSHDB SYNC]
            assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16379 16380 16382 16383 NODE $node2_id]
            wait_for_migration 2 16383
        }
    }

    test "Export all slots from node" {
        assert_does_not_resync {
            # Populate data before migration
            populate 1000 "$16383_slot_tag:" 1000 -2

            # Perform one-shot import
            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 10924 16383 NODE $node0_id]
            set jobname [get_job_name 2 10924]
            wait_for_migration 0 10924

            # Keys successfully migrated
            assert_match "1000" [R 0 CLUSTER COUNTKEYSINSLOT 16383]
            assert_match "0" [R 2 CLUSTER COUNTKEYSINSLOT 16383]

            # Also eventually reflected in replicas
            wait_for_countkeysinslot 3 16383 1000
            wait_for_countkeysinslot 5 16383 0

            # Migration logs shows success on both ends
            assert {[dict get [get_migration_by_name 0 $jobname] state] eq "success"}
            assert {[dict get [get_migration_by_name 2 $jobname] state] eq "success"}

            # Cleanup for next test
            assert_match "OK" [R 0 FLUSHDB SYNC]
            # Leave the slots in place for next test
        }
    }

    test "Import slots to node with no slots" {
        assert_does_not_resync {
            # Populate data before migration
            populate 1000 "$16383_slot_tag:" 1000 -0

            # Perform one-shot import
            assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 10924 16383 NODE $node2_id]
            set jobname [get_job_name 0 10924]
            wait_for_migration 2 10924

            # Keys successfully migrated
            assert_match "1000" [R 2 CLUSTER COUNTKEYSINSLOT 16383]
            assert_match "0" [R 0 CLUSTER COUNTKEYSINSLOT 16383]

            # Also eventually reflected in replicas
            wait_for_countkeysinslot 5 16383 1000
            wait_for_countkeysinslot 3 16383 0

            # Migration logs shows success on both ends
            assert {[dict get [get_migration_by_name 0 $jobname] state] eq "success"}
            assert {[dict get [get_migration_by_name 2 $jobname] state] eq "success"}

            # Cleanup for next test
            assert_match "OK" [R 2 FLUSHDB SYNC]
        }
    }

    test "Partial data removed on cancel" {
        assert_does_not_resync {
            # Load data before the snapshot
            populate 333 "$16383_slot_tag:1:" 1000 -2

            # Load data while the snapshot is ongoing
            set_debug_prevent_pause 1
            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
            set jobname [get_job_name 2 16383]
            populate 333 "$16383_slot_tag:2:" 1000 -2

            # Load data after the snapshot
            wait_for_migration_field 2 $jobname state waiting-to-pause
            populate 334 "$16383_slot_tag:3:" 1000 -2

            # Cancel and the data should be dropped
            assert_match "OK" [R 2 CLUSTER CANCELSLOTMIGRATIONS]
            assert {[dict get [get_migration_by_name 2 $jobname] state] eq "cancelled"}
            wait_for_migration_field 0 $jobname state failed
            assert_match "0" [R 0 CLUSTER COUNTKEYSINSLOT 16383]
            assert_match "1000" [R 2 CLUSTER COUNTKEYSINSLOT 16383]

            # Also eventually reflected in replicas
            wait_for_countkeysinslot 3 16383 0
            wait_for_countkeysinslot 5 16383 1000


            # Cleanup for the next test
            assert_match "OK" [R 2 FLUSHDB SYNC]
            set_debug_prevent_pause 0
        }
    }

    test "Import cancelled while target writes are paused" {
        set_debug_prevent_pause 1
        assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
        set jobname [get_job_name 2 16383]
        wait_for_migration_field 2 $jobname state waiting-to-pause

        R 0 CLIENT PAUSE 100000 WRITE
        assert_match "OK" [R 2 CLUSTER CANCELSLOTMIGRATIONS]
        wait_for_migration_field 0 $jobname state failed
        assert_equal "PONG" [R 0 PING]

        R 0 CLIENT UNPAUSE
        set_debug_prevent_pause 0
    }

    test "OOM on target aborts migration" {
        assert_does_not_resync {
            # Load some data before the snapshot
            populate 500 "$16383_slot_tag:1:" 1000 -2
            set_debug_prevent_pause 1
            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
            set jobname [get_job_name 2 16383]
            wait_for_migration_field 2 $jobname state waiting-to-pause

            # Set maxmemory to simulate OOM
            assert_match "OK" [R 0 CONFIG SET maxmemory 1]

            # Loading more data should cause a failure
            populate 500 "$16383_slot_tag:3:" 1000 -2
            wait_for_migration_field 2 $jobname state failed
            wait_for_migration_field 0 $jobname state failed

            # Verify the keys are eventually dropped on target
            assert_match "1000" [R 2 CLUSTER COUNTKEYSINSLOT 16383]
            wait_for_countkeysinslot 0 16383 0

            # Also eventually reflected in replicas
            wait_for_countkeysinslot 5 16383 1000
            wait_for_countkeysinslot 3 16383 0

            # Migration logs shows failure on both ends
            assert_match {*OOM*} [dict get [get_migration_by_name 0 $jobname] message]
            assert_match {*Connection lost to target*} [dict get [get_migration_by_name 2 $jobname] message]

            # Cleanup for the next test
            assert_match "OK" [R 0 CONFIG SET maxmemory 0]
            assert_match "OK" [R 2 FLUSHDB SYNC]
            set_debug_prevent_pause 0
        }
    }

    foreach mode {swapdb on-empty-db disabled} {
        foreach keys {500 0} {
            test "Full sync ($mode) of a replica during import with $keys keys in the slot keeps the import" {
                populate $keys "$16383_slot_tag:1:" 1000 -2
                set_debug_prevent_pause 1
                assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
                set jobname [get_job_name 2 16383]
                wait_for_migration_field 2 $jobname state waiting-to-pause
                wait_for_countkeysinslot 3 16383 $keys

                test_config_set {R 3} repl-diskless-load $mode
                set syncs [status [Rn 0] sync_full]
                R 0 DEBUG CHANGE-REPL-ID
                R 0 CLIENT KILL TYPE replica
                wait_for_condition 100 100 {
                    [status [Rn 0] sync_full] > $syncs && [status [Rn 3] master_link_status] eq "up"
                } else {
                    fail "Replica did not full sync"
                }
                assert_equal "occurring-on-primary" [dict get [get_migration_by_name 3 $jobname] state]

                set_debug_prevent_pause 0
                wait_for_migration 0 16383
                wait_for_migration_field 3 $jobname state success
                wait_for_countkeysinslot 3 16383 $keys
                assert_match "OK" [R 0 FLUSHDB SYNC]
                assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node2_id]
                wait_for_migration 2 16383
            }
        }
    }

    test "Partial data in replica removed on failover" {
        # Load some data before the snapshot
        populate 500 "$16383_slot_tag:1:" 1000 -2

        # Prepare and wait for ready
        set_debug_prevent_pause 1
        assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
        set jobname [get_job_name 2 16383]
        wait_for_migration_field 2 $jobname state waiting-to-pause

        # Make sure the replica has it
        wait_for_countkeysinslot 3 16383 500

        # Trigger failover. Give a large repl backlog to ensure PSYNC will
        # succeed even after the new primary cleans up the importing keys.
        test_config_set {R 3} repl-backlog-size 100mb
        assert_match "OK" [R 3 CLUSTER FAILOVER]

        # Jobs should be dropped on both ends
        wait_for_migration_field 2 $jobname state failed
        wait_for_migration_field 0 $jobname state failed

        # Keys should be dropped in target shard
        assert_match "0" [R 3 CLUSTER COUNTKEYSINSLOT 16383]
        assert_match "0" [R 0 CLUSTER COUNTKEYSINSLOT 16383]

        # Keys on existing shard are untouched
        assert_match "500" [R 2 CLUSTER COUNTKEYSINSLOT 16383]
        assert_match "500" [R 5 CLUSTER COUNTKEYSINSLOT 16383]

        # Expect error messages
        assert_match "*A failover occurred during slot import*" [dict get [get_migration_by_name 0 $jobname] message]
        assert_match {*Connection lost to target*} [dict get [get_migration_by_name 2 $jobname] message]

        # Should not cause desync
        assert_equal 0 [count_message_lines [srv -0 stdout] "inline protocol from primary"]
        assert_equal 0 [count_message_lines [srv -2 stdout] "inline protocol from primary"]
        assert_equal 0 [count_message_lines [srv -3 stdout] "inline protocol from primary"]
        assert_equal 0 [count_message_lines [srv -5 stdout] "inline protocol from primary"]

        # Cleanup for the next test
        assert_match "OK" [R 2 FLUSHDB SYNC]
        set_debug_prevent_pause 0
    }

    test "Slot export failed on failover" {
        # Load some data before the snapshot
        populate 500 "$0_slot_tag:1:" 1000 -3

        # Prepare and wait for ready
        set_debug_prevent_pause 1
        assert_match "OK" [R 3 CLUSTER MIGRATESLOTS SLOTSRANGE 0 0 NODE $node2_id]
        set jobname [get_job_name 3 0]
        wait_for_migration_field 3 $jobname state waiting-to-pause

        # Trigger failover
        assert_match "OK" [R 0 CLUSTER FAILOVER]

        # Jobs should be dropped on both ends
        wait_for_migration_field 3 $jobname state failed
        wait_for_migration_field 2 $jobname state failed

        # Keys should be dropped in target shard
        assert_match "0" [R 2 CLUSTER COUNTKEYSINSLOT 0]
        wait_for_countkeysinslot 5 0 0

        # Keys on existing shard are untouched
        assert_match "500" [R 3 CLUSTER COUNTKEYSINSLOT 0]
        assert_match "500" [R 0 CLUSTER COUNTKEYSINSLOT 0]

        # Expect error messages. There are two error messages we could see, depending on the order of events.
        assert {
            [string match {*Slots are no longer owned by myself*} [dict get [get_migration_by_name 3 $jobname] message]] ||
            [string match {*Connection lost to target*} [dict get [get_migration_by_name 3 $jobname] message]]
        }
        assert {
            [string match {*Slots are no longer owned by source node*} [dict get [get_migration_by_name 2 $jobname] message]] ||
            [string match {*Connection lost to source*} [dict get [get_migration_by_name 2 $jobname] message]]
        }

        # Should not cause desync
        assert_equal 0 [count_message_lines [srv -0 stdout] "inline protocol from primary"]
        assert_equal 0 [count_message_lines [srv -2 stdout] "inline protocol from primary"]
        assert_equal 0 [count_message_lines [srv -3 stdout] "inline protocol from primary"]
        assert_equal 0 [count_message_lines [srv -5 stdout] "inline protocol from primary"]

        # Cleanup for the next test
        assert_match "OK" [R 0 FLUSHDB SYNC]
        set_debug_prevent_pause 0
    }

    test "Slots split across shards during import" {
        assert_does_not_resync {
            # Load some data before the snapshot
            populate 500 "$0_slot_tag:1:" 1000 -0

            # Prepare and wait for ready
            set_debug_prevent_pause 1
            assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 0 1 NODE $node2_id]
            set jobname [get_job_name 0 0]
            wait_for_migration_field 0 $jobname state waiting-to-pause

            # Force slot takeover
            assert_match "*BUMPED*" [R 1 CLUSTER BUMPEPOCH]
            assert_match "OK" [R 1 CLUSTER SETSLOT 0 NODE $node1_id TIMEOUT 30000]

            # Second job should get dropped on either end
            wait_for_migration_field 0 $jobname state failed
            wait_for_migration_field 2 $jobname state failed

            # Keys should be dropped on cancelled job
            assert_match "0" [R 2 CLUSTER COUNTKEYSINSLOT 0]
            assert_match "0" [R 5 CLUSTER COUNTKEYSINSLOT 0]

            # Migration logs for jobname shows failure on both ends
            # assert_match {*Slots are no longer owned by myself*} [dict get [get_migration_by_name 0 $jobname] message]
            # assert_match {*Slots are no longer owned by source node*} [dict get [get_migration_by_name 2 $jobname] message]

            # Cleanup for the next test
            set_debug_prevent_pause 0
            assert_match "*BUMPED*" [R 0 CLUSTER BUMPEPOCH]
            assert_match "OK" [R 0 CLUSTER SETSLOT 0 NODE $node0_id TIMEOUT 30000]
            wait_for_migration 0 0
        }
    }

    test "Export unpauses itself even if slot failover doesn't occur" {
        assert_does_not_resync {
            # Lower manual failover timeout for this test
            test_config_set {R 0} cluster-manual-failover-timeout 100

            # Use debug command to prevent failover
            set_debug_prevent_failover 1
            assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 0 0 NODE $node2_id]
            set jobname [get_job_name 0 0]
            wait_for_migration_field 0 $jobname state failover-granted

            assert_match "slot_migration_in_progress" [s -0 paused_reason]

            # Our job should get dropped after pause timeout expires
            wait_for_migration_field 0 $jobname state failed
            wait_for_migration_field 2 $jobname state failed

            # Migration logs for job shows failure
            assert_match {*Unpaused before migration completed*} [dict get [get_migration_by_name 0 $jobname] message]
            assert_match {*Connection lost to source*} [dict get [get_migration_by_name 2 $jobname] message]

            # Validate no longer paused
            assert_match "none" [s -0 paused_reason]

            # Cleanup for the next test
            set_debug_prevent_failover 0
            assert_match "OK" [R 0 FLUSHDB SYNC]
        }
    }

    test "Export unpauses when cancelled" {
        assert_does_not_resync {
            # Lower manual failover timeout for this test
            test_config_set {R 0} cluster-manual-failover-timeout 100

            # Use debug command to prevent failover
            set_debug_prevent_failover 1
            assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 0 0 NODE $node2_id]
            set jobname [get_job_name 0 0]
            wait_for_migration_field 0 $jobname state failover-granted

            assert_match "slot_migration_in_progress" [s -0 paused_reason]
            assert_match "write" [s -0 paused_actions]

            # Cancel the job
            assert_match "OK" [R 0 CLUSTER CANCELSLOTMIGRATIONS]
            wait_for_migration_field 0 $jobname state cancelled
            wait_for_migration_field 2 $jobname state failed

            assert_match "none" [s -0 paused_reason]

            # Cleanup for the next test
            set_debug_prevent_failover 0
            assert_match "OK" [R 0 FLUSHDB SYNC]
        }
    }

    test "Export in failover-granted only accepts the slot claim of the target" {
        assert_does_not_resync {
            # Keep the export in failover-granted long enough for node 1 to
            # ping node 0.
            test_config_set {R 0} cluster-manual-failover-timeout 10000
            assert_match "OK" [R 0 SET $0_slot_tag:key value]

            # Make sure node 1 has a lower epoch than node 0
            R 0 CLUSTER BUMPEPOCH
            wait_for_cluster_propagation
            assert_morethan [CI 0 cluster_my_epoch] [CI 1 cluster_my_epoch]

            # Use debug command to prevent failover
            test_defer_fail { set_debug_prevent_failover 0 }
            test_defer_fail {
                for {set i 1} {$i < [llength $::servers]} {incr i} {
                    R $i DEBUG DROP-CLUSTER-PACKET-FILTER -1
                    R $i DEBUG CLOSE-CLUSTER-LINK-ON-PACKET-DROP 0
                }
            }
            test_defer_fail { R 2 CLUSTER CANCELSLOTMIGRATIONS }
            test_defer_fail { R 0 CLUSTER CANCELSLOTMIGRATIONS }
            set_debug_prevent_failover 1
            assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 0 0 NODE $node2_id]
            set jobname [get_job_name 0 0]
            wait_for_migration_field 0 $jobname state failover-granted

            # Node 1 is not the target and claims the slot with a lower epoch.
            # Node 0 rejects the claim and node 1 gives up on the slot.
            set loglines [count_log_lines 0]
            assert_match "OK" [R 1 CLUSTER SETSLOT 0 NODE $node1_id TIMEOUT 30000]
            wait_for_log_messages 0 [list "*Mismatch in topology information for sender node $node1_id*"] $loglines 100 100
            wait_for_condition 100 100 {
                ![is_slot_migrated 1 0]
            } else {
                fail "Node 1 still claims slot 0"
            }
            assert_equal 1 [is_slot_migrated 0 0]
            assert_match "1" [R 0 CLUSTER COUNTKEYSINSLOT 0]
            assert_match "failover-granted" [dict get [get_migration_by_name 0 $jobname] state]

            # Give the source a higher epoch that only the source knows about.
            # The target will bump its epoch once when it takes over the slot.
            # The other nodes must not learn the source's new epoch while they
            # still see it as the owner of the slot, or they would answer the
            # target's claim with an UPDATE that hands the slot back.
            wait_for_migration_field 2 $jobname state failover-granted
            for {set i 1} {$i < [llength $::servers]} {incr i} {
                assert_match "OK" [R $i DEBUG CLOSE-CLUSTER-LINK-ON-PACKET-DROP 1]
                assert_match "OK" [R $i DEBUG DROP-CLUSTER-PACKET-FILTER -2]
            }
            set target_epoch [CI 2 cluster_current_epoch]
            R 1 CLUSTER BUMPEPOCH
            wait_for_condition 100 100 {
                [CI 0 cluster_current_epoch] > $target_epoch
            } else {
                fail "Node 0 did not learn the higher epoch"
            }
            R 0 CLUSTER BUMPEPOCH
            assert_morethan [CI 0 cluster_my_epoch] [expr {$target_epoch + 1}]

            # The source must accept the target's claim despite its lower epoch.
            set_debug_prevent_failover 0
            wait_for_migration_field 0 $jobname state success
            wait_for_migration_field 2 $jobname state success
            assert_equal [expr {$target_epoch + 1}] [CI 2 cluster_my_epoch]
            assert_morethan [CI 0 cluster_my_epoch] [CI 2 cluster_my_epoch]
            for {set i 1} {$i < [llength $::servers]} {incr i} {
                assert_match "OK" [R $i DEBUG DROP-CLUSTER-PACKET-FILTER -1]
                assert_match "OK" [R $i DEBUG CLOSE-CLUSTER-LINK-ON-PACKET-DROP 0]
            }
            wait_for_migration 2 0
            assert_match "1" [R 2 CLUSTER COUNTKEYSINSLOT 0]

            # Cleanup for the next test. Nodes 1 and 2 share a config epoch
            # until one of them takes a higher one, which node 0 must know of
            # or its claim to the slot can lose to node 2's new epoch.
            wait_for_config_epoch_propagation
            assert_match "OK" [R 2 FLUSHDB SYNC]
            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 0 0 NODE $node0_id]
            wait_for_migration 0 0
        }
    }

    test "Blocked clients are sent MOVED after export completion" {
        assert_does_not_resync {
            # Start with a BLPOP that will block for the duration of the migration,
            # BLPOP is expected to block since the list does not exist yet
            set blpop_client [valkey_deferring_client_by_addr [srv 0 host] [srv 0 port]]
            $blpop_client BLPOP $0_slot_tag:mylist 0
            $blpop_client flush
            wait_for_blocked_clients_count 1 100 10 0

            # Use debug command to prevent failover
            set_debug_prevent_failover 1
            assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 0 0 NODE $node2_id]
            set jobname [get_job_name 0 0]
            wait_for_migration_field 0 $jobname state failover-granted

            assert_match "slot_migration_in_progress" [s -0 paused_reason]
            assert_match "write" [s -0 paused_actions]

            # While we are blocked, execute a SET on another client
            set set_client [valkey_deferring_client_by_addr [srv 0 host] [srv 0 port]]
            $set_client SET $0_slot_tag:test_key test_value
            $set_client flush

            # Also execute a SET that can be served after the migration
            set set_client_2 [valkey_deferring_client_by_addr [srv 0 host] [srv 0 port]]
            $set_client_2 SET $1_slot_tag:test_key test_value
            $set_client_2 flush

            # Complete the job
            set_debug_prevent_failover 0
            wait_for_migration_field 0 $jobname state success
            wait_for_migration_field 2 $jobname state success
            wait_for_migration 2 0
            assert_match "none" [s -0 paused_reason]

            # Read the result from the blocked clients (-MOVED)
            assert_error "MOVED 0 *:*" {$blpop_client read}
            assert_error "MOVED 0 *:*" {$set_client read}
            assert_match "OK" [$set_client_2 read]

            $blpop_client close
            $set_client close
            $set_client_2 close

            # Cleanup for the next test
            assert_match "OK" [R 2 FLUSHDB SYNC]
            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 0 0 NODE $node0_id]
            wait_for_migration 0 0
        }
    }

    test "CLUSTER SYNCSLOTS invalid state machine traversal" {
        assert_does_not_resync {
            assert_error "*ERR CLUSTER SYNCSLOTS REQUEST-PAUSE should only be used by slot migration clients*" {R 0 CLUSTER SYNCSLOTS REQUEST-PAUSE}
            assert_error "*ERR CLUSTER SYNCSLOTS REQUEST-FAILOVER should only be used by slot migration clients*" {R 0 CLUSTER SYNCSLOTS REQUEST-FAILOVER}
            assert_error "*ERR CLUSTER SYNCSLOTS SNAPSHOT-EOF should only be used by slot migration clients*" {R 0 CLUSTER SYNCSLOTS SNAPSHOT-EOF}
            assert_error "*ERR CLUSTER SYNCSLOTS PAUSED should only be used by slot migration clients*" {R 0 CLUSTER SYNCSLOTS PAUSED}
            assert_error "*ERR CLUSTER SYNCSLOTS FAILOVER-GRANTED should only be used by slot migration clients*" {R 0 CLUSTER SYNCSLOTS FAILOVER-GRANTED}
            assert_error "*ERR CLUSTER SYNCSLOTS ACK should only be used by slot migration clients*" {R 0 CLUSTER SYNCSLOTS ACK}
            assert_error "*ERR CLUSTER SYNCSLOTS FINISH should only be used by slot migration clients*" {R 0 CLUSTER SYNCSLOTS FINISH STATE failed NAME $fake_jobname}
            assert_error "*syntax error*" {R 0 CLUSTER SYNCSLOTS UNKNOWN}

            assert_causes_conn_drop 0 {
                $client CLUSTER SYNCSLOTS ESTABLISH SOURCE $node2_id NAME $fake_jobname SLOTSRANGE 16383 16383
                $client CLUSTER SYNCSLOTS SNAPSHOT-EOF
                $client CLUSTER SYNCSLOTS SNAPSHOT-EOF
            }
            assert_causes_conn_drop 0 {
                $client CLUSTER SYNCSLOTS ESTABLISH SOURCE $node2_id NAME $fake_jobname SLOTSRANGE 16383 16383
                $client CLUSTER SYNCSLOTS PAUSED
            }
            assert_causes_conn_drop 0 {
                $client CLUSTER SYNCSLOTS ESTABLISH SOURCE $node2_id NAME $fake_jobname SLOTSRANGE 16383 16383
                $client CLUSTER SYNCSLOTS FAILOVER-GRANTED
            }
        }
    }

    test "CLUSTER SYNCSLOTS ESTABLISH rejects a repeated establish on the same connection" {
        assert_does_not_resync {
            assert_causes_conn_drop 0 {
                $client CLUSTER SYNCSLOTS ESTABLISH SOURCE $node2_id NAME $fake_jobname SLOTSRANGE 16383 16383
                $client CLUSTER SYNCSLOTS ESTABLISH SOURCE $node2_id NAME $fake_jobname SLOTSRANGE 10923 10923
            }
        }
    }

    test "RESET is rejected on a slot migration client" {
        assert_does_not_resync {
            assert_causes_conn_drop 0 {
                $client CLUSTER SYNCSLOTS ESTABLISH SOURCE $node2_id NAME $fake_jobname SLOTSRANGE 16383 16383
                $client RESET
            }
            assert_equal PONG [R 0 PING]
        }
    }

    test "CLUSTER SYNCSLOTS ESTABLISH command interface" {
        assert_does_not_resync {
            # No arguments
            assert_error "*syntax error*" {R 0 CLUSTER SYNCSLOTS ESTABLISH}

            # No target
            assert_error "*syntax error*" {R 0 CLUSTER SYNCSLOTS ESTABLISH NAME $fake_jobname SLOTSRANGE 0 0}

            # No jobname
            assert_error "*syntax error*" {R 0  CLUSTER SYNCSLOTS ESTABLISH SOURCE $node2_id SLOTSRANGE 0 0}

            # No slotsrange
            assert_error "*syntax error*" {R 0 CLUSTER SYNCSLOTS ESTABLISH SOURCE $node2_id NAME $fake_jobname}

            # No end slot
            assert_error "*No end slot for final slot range*" {R 0 CLUSTER SYNCSLOTS ESTABLISH SOURCE $node2_id NAME $fake_jobname SLOTSRANGE 0}

            # Unknown target
            assert_error "*Target node does not know the source node*" {R 0 CLUSTER SYNCSLOTS ESTABLISH SOURCE $fake_jobname NAME $fake_jobname SLOTSRANGE 16383 16383}

            # Unowned slotsrange
            assert_error "*Target node does not agree about current slot ownership*" {R 0 CLUSTER SYNCSLOTS ESTABLISH SOURCE $node1_id NAME $fake_jobname SLOTSRANGE 16383 16383}

            # Not primary
            assert_error "*Slot migration can only be used on primary nodes*" {R 3 CLUSTER SYNCSLOTS ESTABLISH SOURCE $node2_id NAME $fake_jobname SLOTSRANGE 16383 16383}

            # Invalid target name
            assert_error "*syntax error*" {R 0 CLUSTER SYNCSLOTS ESTABLISH SOURCE invalid NAME $fake_jobname SLOTSRANGE 16383 16383}

            # Invalid job name
            assert_error "*syntax error*" {R 0 CLUSTER SYNCSLOTS ESTABLISH SOURCE $node2_id NAME invalid SLOTSRANGE 16383 16383}

            # Duplicated fields
            assert_error "*syntax error*" {R 0 CLUSTER SYNCSLOTS ESTABLISH SOURCE $node2_id NAME $fake_jobname SLOTSRANGE 16383 16383 SLOTSRANGE 16383 16383}
            assert_error "*syntax error*" {R 0 CLUSTER SYNCSLOTS ESTABLISH SOURCE $node2_id NAME $fake_jobname NAME $fake_jobname SLOTSRANGE 16383 16383}
            assert_error "*syntax error*" {R 0 CLUSTER SYNCSLOTS ESTABLISH SOURCE $node2_id SOURCE $node2_id NAME $fake_jobname SLOTSRANGE 16383 16383}

            # Unknown field
            assert_error "*syntax error*" {R 0 CLUSTER SYNCSLOTS ESTABLISH SOURCE $node2_id NAME $fake_jobname SLOTSRANGE 16383 16383 BAD_FIELD bad_value}

            # Already importing. The slot is rejected as soon as the import job
            # is registered on the target, so only wait for that. Waiting for a
            # later state such as waiting-for-paused would make this test depend
            # on the source finishing its snapshot, which can take much longer
            # than the wait budget on instrumented builds.
            set_debug_prevent_pause 1
            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
            set jobname [get_job_name 2 16383]
            wait_for_migration_registered 0 $jobname
            assert_error "*Slot is already being imported on the target by a different migration*" {R 0 CLUSTER SYNCSLOTS ESTABLISH SOURCE $node2_id NAME $fake_jobname SLOTSRANGE 16383 16383}
            assert_match "OK" [R 2 CLUSTER CANCELSLOTMIGRATIONS]
            wait_for_migration_field 0 $jobname state failed
            set_debug_prevent_pause 0
        }
    }

    test "FLUSH on target during import" {
        assert_does_not_resync {
            set_debug_prevent_pause 1

            # Load data before the snapshot
            populate 1000 "$16383_slot_tag:1:" 1000 -2

            foreach command {
                {FLUSHDB SYNC}
                {FLUSHDB ASYNC}
                {FLUSHALL SYNC}
                {FLUSHALL ASYNC}
            } {

                # Do the import
                assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
                set jobname [get_job_name 2 16383]

                # Keys should be on both source and destination
                assert_match "1000" [R 2 CLUSTER COUNTKEYSINSLOT 16383]
                wait_for_countkeysinslot 0 16383 1000

                # Now run FLUSHDB SYNC on the target
                assert_match "OK" [eval R 0 $command]

                # Target should fail the migration
                wait_for_migration_field 2 $jobname state failed
                wait_for_migration_field 0 $jobname state failed
                assert_match {*Data was flushed*} [dict get [get_migration_by_name 0 $jobname] message]
                assert_match {*Connection lost to target*} [dict get [get_migration_by_name 2 $jobname] message]
                wait_for_countkeysinslot 0 16383 0
                wait_for_countkeysinslot 3 16383 0
            }

            # Cleanup
            assert_match "OK" [R 2 FLUSHDB SYNC]
            set_debug_prevent_pause 0
        }
    }

    test "FLUSH on source during export" {
        assert_does_not_resync {
            set_debug_prevent_pause 1

            foreach command {
                {FLUSHDB SYNC}
                {FLUSHDB ASYNC}
                {FLUSHALL SYNC}
                {FLUSHALL ASYNC}
            } {
                # Load data before the snapshot
                populate 1000 "$16383_slot_tag:1:" 1000 -2

                # Do the import
                assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
                set jobname [get_job_name 2 16383]

                # Keys should be on both source and destination
                assert_match "1000" [R 2 CLUSTER COUNTKEYSINSLOT 16383]
                wait_for_countkeysinslot 0 16383 1000

                # FLUSH on the source should fail the import
                assert_match "OK" [eval R 2 $command]
                wait_for_migration_field 2 $jobname state failed
                wait_for_migration_field 0 $jobname state failed
                assert_match {*Data was flushed*} [dict get [get_migration_by_name 2 $jobname] message]
                assert_match {*Connection lost to source*} [dict get [get_migration_by_name 0 $jobname] message]
                assert_match "0" [R 2 CLUSTER COUNTKEYSINSLOT 16383]
                wait_for_countkeysinslot 0 16383 0
                wait_for_countkeysinslot 3 16383 0
            }

            # Cleanup
            set_debug_prevent_pause 0
        }
    }

    test "Import cancelled when source hangs" {
        assert_does_not_resync {
            R 2 CONFIG SET repl-timeout 2

            # Load data before the snapshot
            populate 333 "$0_slot_tag:1:" 1000 -0

            # Load data while the snapshot is ongoing
            set_debug_prevent_pause 1
            assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 0 0 NODE $node2_id]
            set jobname [get_job_name 0 0]
            populate 333 "$0_slot_tag:2:" 1000 -0

            # Load data after the snapshot
            wait_for_migration_field 0 $jobname state waiting-to-pause
            populate 334 "$0_slot_tag:3:" 1000 -0

            # Now pause source
            set node0_pid  [srv 0 pid]
            pause_process $node0_pid

            # The import should eventually fail due to no ACKs
            wait_for_migration_field 2 $jobname state failed
            assert_match {*Timed out after too long with no interaction*} [dict get [get_migration_by_name 2 $jobname] message]

            # After resuming, it should be reflected on source
            resume_process $node0_pid
            wait_for_migration_field 0 $jobname state failed
            assert_match {*Connection lost to target*} [dict get [get_migration_by_name 0 $jobname] message]

            # Cleanup for the next test
            assert_match "OK" [R 0 FLUSHDB SYNC]
            R 2 CONFIG SET repl-timeout 60
            set_debug_prevent_pause 0
        }
    }

    test "Export cancelled when target hangs" {
        assert_does_not_resync {
            R 0 CONFIG SET repl-timeout 2

            # Load data before the snapshot
            populate 333 "$0_slot_tag:1:" 1000 -0

            # Load data while the snapshot is ongoing
            set_debug_prevent_pause 1
            assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 0 0 NODE $node2_id]
            set jobname [get_job_name 0 0]
            populate 333 "$0_slot_tag:2:" 1000 -0

            # Load data after the snapshot
            wait_for_migration_field 0 $jobname state waiting-to-pause
            populate 334 "$0_slot_tag:3:" 1000 -0

            # Now pause target
            set node2_pid [srv -2 pid]
            pause_process $node2_pid

            # The export should eventually fail due to no ACKs
            wait_for_migration_field 0 $jobname state failed
            assert_match {*Timed out after too long with no interaction*} [dict get [get_migration_by_name 0 $jobname] message]

            # After resuming, it should be reflected on target
            resume_process $node2_pid
            wait_for_migration_field 2 $jobname state failed
            assert_match {*Connection lost to source*} [dict get [get_migration_by_name 2 $jobname] message]

            # Cleanup for the next test
            assert_match "OK" [R 0 FLUSHDB SYNC]
            R 0 CONFIG SET repl-timeout 60
            set_debug_prevent_pause 0
        }
    }

    test "Import with AUTH on" {
        assert_does_not_resync {
            R 2 CONFIG SET requirepass "mypassword"
            R 0 CONFIG SET primaryauth "mypassword"

            # Populate data before migration
            populate 1000 "$16383_slot_tag:" 1000 -2

            # Perform one-shot import
            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
            set jobname [get_job_name 2 16383]
            wait_for_migration 0 16383

            # Keys successfully migrated
            assert_match "1000" [R 0 CLUSTER COUNTKEYSINSLOT 16383]
            assert_match "0" [R 2 CLUSTER COUNTKEYSINSLOT 16383]

            # Also eventually reflected in replicas
            wait_for_countkeysinslot 3 16383 1000
            wait_for_countkeysinslot 5 16383 0

            # Migration log shows success on both ends
            assert {[dict get [get_migration_by_name 0 $jobname] state] eq "success"}
            assert {[dict get [get_migration_by_name 2 $jobname] state] eq "success"}

            # Cleanup for next test
            assert_match "OK" [R 0 FLUSHDB SYNC]
            assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node2_id]
            wait_for_migration 2 16383
            R 2 CONFIG SET requirepass ""
            R 0 CONFIG SET primaryauth ""
        }
    }

    test "Import AUTH with WRONGPASS" {
        assert_does_not_resync {
            R 0 CONFIG SET requirepass "mypassword"
            R 2 CONFIG SET primaryauth "mypassword-different"

            # Perform one-shot import
            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
            set jobname [get_job_name 2 16383]

            # Should be denied
            wait_for_migration_field 2 $jobname state failed
            assert_match {*Failed to AUTH to target node*} [dict get [get_migration_by_name 2 $jobname] message]

            # Cleanup for next test
            R 0 CONFIG SET requirepass ""
            R 2 CONFIG SET primaryauth ""
        }
    }

    test "CLUSTER MIGRATESLOTS with AUTH succeeds when target requires password" {
        assert_does_not_resync {
            R 0 CONFIG SET requirepass "targetpass"

            # Populate data before migration
            populate 1000 "$16383_slot_tag:" 1000 -2

            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id AUTH default targetpass]
            set jobname [get_job_name 2 16383]
            wait_for_migration 0 16383

            # Keys successfully migrated
            assert_match "1000" [R 0 CLUSTER COUNTKEYSINSLOT 16383]
            assert_match "0" [R 2 CLUSTER COUNTKEYSINSLOT 16383]

            # Also eventually reflected in replicas
            wait_for_countkeysinslot 3 16383 1000
            wait_for_countkeysinslot 5 16383 0

            # Migration log shows success on both ends
            assert {[dict get [get_migration_by_name 0 $jobname] state] eq "success"}
            assert {[dict get [get_migration_by_name 2 $jobname] state] eq "success"}

            # Cleanup for next test
            assert_match "OK" [R 0 FLUSHDB SYNC]
            assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node2_id]
            wait_for_migration 2 16383
            R 0 CONFIG SET requirepass ""
        }
    }

    test "CLUSTER MIGRATESLOTS AUTH with WRONGPASS fails cleanly" {
        assert_does_not_resync {
            R 0 CONFIG SET requirepass "correctpass"

            # Perform one-shot import with wrong password in AUTH option
            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id AUTH default wrongpass]
            set jobname [get_job_name 2 16383]

            # Should be denied with clear error message
            wait_for_migration_field 2 $jobname state failed
            assert_match {*Failed to AUTH to target node*} [dict get [get_migration_by_name 2 $jobname] message]

            # Cleanup for next test
            R 0 CONFIG SET requirepass ""
        }
    }

    test "CLUSTER MIGRATESLOTS with AUTH overrides primaryuser and primaryauth" {
        assert_does_not_resync {
            R 0 CONFIG SET requirepass "targetpass"
            R 2 CONFIG SET primaryauth "wrongpass"
            R 2 CONFIG SET primaryuser "wronguser"

            # Populate data before migration
            populate 1000 "$16383_slot_tag:" 1000 -2

            # AUTH overrides both configured credentials on the source
            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id AUTH default targetpass]
            set jobname [get_job_name 2 16383]
            wait_for_migration 0 16383

            # Keys successfully migrated
            assert_match "1000" [R 0 CLUSTER COUNTKEYSINSLOT 16383]
            assert_match "0" [R 2 CLUSTER COUNTKEYSINSLOT 16383]

            # Also eventually reflected in replicas
            wait_for_countkeysinslot 3 16383 1000
            wait_for_countkeysinslot 5 16383 0

            # Migration log shows success on both ends
            assert {[dict get [get_migration_by_name 0 $jobname] state] eq "success"}
            assert {[dict get [get_migration_by_name 2 $jobname] state] eq "success"}

            # Cleanup for next test
            assert_match "OK" [R 0 FLUSHDB SYNC]
            assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node2_id]
            wait_for_migration 2 16383
            R 0 CONFIG SET requirepass ""
            R 2 CONFIG SET primaryauth ""
            R 2 CONFIG SET primaryuser ""
        }
    }

    test "CLUSTER MIGRATESLOTS with AUTH succeeds for ACL user" {
        assert_does_not_resync {
            R 0 CONFIG SET requirepass "mustauth"
            R 0 ACL SETUSER alice on >s3cret ~* &* +@all

            # Populate data before migration
            populate 1000 "$16383_slot_tag:" 1000 -2

            # Authenticate as the named ACL user
            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id AUTH alice s3cret]
            set jobname [get_job_name 2 16383]
            wait_for_migration 0 16383

            # Keys successfully migrated
            assert_match "1000" [R 0 CLUSTER COUNTKEYSINSLOT 16383]
            assert_match "0" [R 2 CLUSTER COUNTKEYSINSLOT 16383]

            # Also eventually reflected in replicas
            wait_for_countkeysinslot 3 16383 1000
            wait_for_countkeysinslot 5 16383 0

            # Migration log shows success on both ends
            assert {[dict get [get_migration_by_name 0 $jobname] state] eq "success"}
            assert {[dict get [get_migration_by_name 2 $jobname] state] eq "success"}

            # Cleanup for next test
            assert_match "OK" [R 0 FLUSHDB SYNC]
            assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node2_id]
            wait_for_migration 2 16383
            R 0 ACL DELUSER alice
            R 0 CONFIG SET requirepass ""
        }
    }

    test "CLUSTER MIGRATESLOTS per-target AUTH differs in single command" {
        # Explicit AUTH default pw0 for node0, primaryauth fallback pw1 for node1.
        ensure_slot_on_node 2 16383
        ensure_slot_on_node 2 16382
        assert_does_not_resync {
            R 0 CONFIG SET requirepass "pw0"
            R 1 CONFIG SET requirepass "pw1"
            R 2 CONFIG SET primaryauth "pw1"

            populate 500 "$16383_slot_tag:" 1000 -2
            populate 500 "$16382_slot_tag:" 1000 -2

            # One command: explicit AUTH for node0, primaryauth fallback for node1
            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id AUTH default pw0 SLOTSRANGE 16382 16382 NODE $node1_id]
            set jobname0 [get_job_name 2 16383]
            set jobname1 [get_job_name 2 16382]
            wait_for_migration 0 16383
            wait_for_migration 1 16382

            # Keys migrated to correct targets
            assert_match "500" [R 0 CLUSTER COUNTKEYSINSLOT 16383]
            assert_match "0" [R 2 CLUSTER COUNTKEYSINSLOT 16383]
            assert_match "500" [R 1 CLUSTER COUNTKEYSINSLOT 16382]
            assert_match "0" [R 2 CLUSTER COUNTKEYSINSLOT 16382]

            # Replicas reflect the migration
            wait_for_countkeysinslot 3 16383 500
            wait_for_countkeysinslot 4 16382 500
            wait_for_countkeysinslot 5 16383 0
            wait_for_countkeysinslot 5 16382 0

            # Both migrations succeeded
            assert {[dict get [get_migration_by_name 0 $jobname0] state] eq "success"}
            assert {[dict get [get_migration_by_name 2 $jobname0] state] eq "success"}
            assert {[dict get [get_migration_by_name 1 $jobname1] state] eq "success"}
            assert {[dict get [get_migration_by_name 2 $jobname1] state] eq "success"}

            # Cleanup for next test
            assert_match "OK" [R 0 FLUSHDB SYNC]
            assert_match "OK" [R 1 FLUSHDB SYNC]
            assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node2_id]
            wait_for_migration 2 16383
            assert_match "OK" [R 1 CLUSTER MIGRATESLOTS SLOTSRANGE 16382 16382 NODE $node2_id]
            wait_for_migration 2 16382
            R 0 CONFIG SET requirepass ""
            R 1 CONFIG SET requirepass ""
            R 2 CONFIG SET primaryauth ""
        }
    }

    test "CLUSTER MIGRATESLOTS AUTH credentials are redacted in command log" {
        ensure_slot_on_node 2 16383

        # The commandlog entry is written synchronously when CLUSTER MIGRATESLOTS returns
        # OK, before any async auth handshake with the target.  No requirepass on node 0
        # means the async auth attempt will fail, which is fine — we only need the entry.
        set old_threshold [lindex [R 2 CONFIG GET commandlog-execution-slower-than] 1]
        R 2 CONFIG SET commandlog-execution-slower-than 0
        R 2 COMMANDLOG RESET slow
        R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id AUTH aclusr authpwd
        set jobname [get_job_name 2 16383]
        R 2 CONFIG SET commandlog-execution-slower-than $old_threshold
        set slowlog_resp [R 2 COMMANDLOG GET -1 slow]

        # Flatten all logged command args into one searchable string
        set log_text {}
        foreach entry $slowlog_resp {
            append log_text " " [join [lindex $entry 3] " "]
        }

        # Neither credential may appear verbatim
        assert_no_match {*authpwd*} $log_text
        assert_no_match {*aclusr*} $log_text

        # Username and password are both replaced with (redacted)
        assert_match {*SLOTSRANGE 16383 16383 NODE * AUTH (redacted) (redacted)*} $log_text

        # Migration fails as intended; wait for terminal state
        wait_for_migration_field 2 $jobname state failed
    }

    test "Connection drop during import causes failure" {
        assert_does_not_resync {
            # Start an import
            set_debug_prevent_pause 1
            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
            set jobname [get_job_name 2 16383]
            wait_for_migration_field 2 $jobname state waiting-to-pause
            set import_client_id [get_client_id_by_last_cmd [srv -0 client] "cluster|syncslots"]

            # Use CLIENT KILL to drop the connection
            assert_match "1" [R 0 CLIENT KILL ID $import_client_id]

            # Migration should be failed
            wait_for_migration_field 2 $jobname state failed
            wait_for_migration_field 0 $jobname state failed
            assert_match {*Connection lost to source*} [dict get [get_migration_by_name 0 $jobname] message]
            assert_match {*Connection lost to target*} [dict get [get_migration_by_name 2 $jobname] message]

            # Cleanup for next test
            set_debug_prevent_pause 0
        }
    }

    test "Export client buffer enforcement" {
        assert_does_not_resync {
            set_debug_prevent_pause 1
            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
            set jobname [get_job_name 2 16383]
            wait_for_migration_field 2 $jobname state waiting-to-pause
            test_config_set {R 2} client-output-buffer-limit "replica 10k 0 0"

            # Filling the source's output buffer can take longer than the node
            # timeout on a slow machine. Keep the paused target from being marked
            # as failed meanwhile, which would take the cluster down and let its
            # replica fail over.
            for {set j 0} {$j < 6} {incr j} {test_config_set [list R $j] cluster-node-timeout 120000}

            # Pause the target
            set node0_pid [srv -0 pid]
            pause_process $node0_pid

            set migration [get_migration_by_name 2 $jobname]
            # Accumulate a large backlog on the source, it should eventually kill the client
            for {set i 0} {$i < 100} {incr i} {
                populate 1000 "$16383_slot_tag:" 1000 -2
                set migration [get_migration_by_name 2 $jobname]
                if {[dict get $migration state] eq "failed"} {
                    break
                }
            }
            if {[dict get $migration state] ne "failed"} {
                fail "Export was not failed after writing 100 MiB of changes, current state: $migration"
            }

            resume_process $node0_pid

            # Migration should be failed
            wait_for_migration_field 2 $jobname state failed
            wait_for_migration_field 0 $jobname state failed
            assert_match {*Connection lost to source*} [dict get [get_migration_by_name 0 $jobname] message]
            assert_match {*Connection lost to target*} [dict get [get_migration_by_name 2 $jobname] message]

            # Cleanup for the next test
            assert_match "OK" [R 2 FLUSHDB SYNC]
            set_debug_prevent_pause 0
        }
    }

    test "Slot importing with some non-importing data" {
        assert_does_not_resync {
            # Load data before the snapshot
            set tags [list $16381_slot_tag $16382_slot_tag $16383_slot_tag]
            foreach tag $tags {
                populate 333 "$tag:1:" 1000 -2
            }

            # Load data while the snapshot is ongoing
            set_debug_prevent_pause 1
            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16381 16381 16383 16383 NODE $node0_id]
            set jobname [get_job_name 2 16381]
            foreach tag $tags {
                populate 333 "$tag:2:" 1000 -2
            }

            # Load data after the snapshot
            wait_for_migration_field 2 $jobname state waiting-to-pause
            foreach tag $tags {
                populate 334 "$tag:3:" 1000 -2
            }

            # We should see only those keys sent
            wait_for_countkeysinslot 0 16381 1000
            assert_match "0" [R 0 CLUSTER COUNTKEYSINSLOT 16382]
            wait_for_countkeysinslot 0 16383 1000

            wait_for_countkeysinslot 3 16381 1000
            assert_match "0" [R 3 CLUSTER COUNTKEYSINSLOT 16382]
            wait_for_countkeysinslot 3 16383 1000

            # Commit and verify
            set_debug_prevent_pause 0
            wait_for_migration 0 16381
            wait_for_migration 0 16383

            assert_match "1000" [R 0 CLUSTER COUNTKEYSINSLOT 16381]
            assert_match "0" [R 0 CLUSTER COUNTKEYSINSLOT 16382]
            assert_match "1000" [R 0 CLUSTER COUNTKEYSINSLOT 16383]

            assert_match "0" [R 2 CLUSTER COUNTKEYSINSLOT 16381]
            assert_match "1000" [R 2 CLUSTER COUNTKEYSINSLOT 16382]
            assert_match "0" [R 2 CLUSTER COUNTKEYSINSLOT 16383]

            # Also reflected in replicas
            assert_match "1000" [R 3 CLUSTER COUNTKEYSINSLOT 16381]
            assert_match "0" [R 3 CLUSTER COUNTKEYSINSLOT 16382]
            assert_match "1000" [R 3 CLUSTER COUNTKEYSINSLOT 16383]

            assert_match "0" [R 5 CLUSTER COUNTKEYSINSLOT 16381]
            assert_match "1000" [R 5 CLUSTER COUNTKEYSINSLOT 16382]
            assert_match "0" [R 5 CLUSTER COUNTKEYSINSLOT 16383]

            # Migration log shows success on both ends
            assert {[dict get [get_migration_by_name 0 $jobname] state] eq "success"}
            assert {[dict get [get_migration_by_name 2 $jobname] state] eq "success"}

            # Cleanup for the next test
            assert_match "OK" [R 0 FLUSHDB SYNC]
            assert_match "OK" [R 2 FLUSHDB SYNC]
            assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16381 16381 16383 16383 NODE $node2_id]
            wait_for_migration 2 16381
            wait_for_migration 2 16383
        }
    }

    test "Export client buffer excluded from maxmemory" {
        assert_does_not_resync {
            set_debug_prevent_pause 1
            setup_eviction_test 2 allkeys-random {
                assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
                set jobname [get_job_name 2 16383]
                wait_for_migration_field 2 $jobname state waiting-to-pause

                set prev_evictions [s -2 evicted_keys]

                # Fill source with keys until full
                set batch 1
                while 1 {
                    populate 1000 "$16383_slot_tag:$batch" 1000 -2
                    incr batch
                    if {[s -2 evicted_keys] > $prev_evictions} {
                        break
                    }
                }

                # Filling the source's output buffer can take longer than the node
                # timeout on a slow machine. Keep the paused target from being marked
                # as failed meanwhile, which would take the cluster down and let its
                # replica fail over.
                for {set j 0} {$j < 6} {incr j} {test_config_set [list R $j] cluster-node-timeout 120000}

                # Pause the target
                set node0_pid [srv -0 pid]
                pause_process $node0_pid

                # Accumulate backlog on the source, it should not cause an eviction loop
                catch {
                    for {set i 0} {$i < 100} {incr i} {
                        # Continue to add keys
                        populate 1000 "$16383_slot_tag:" 1000 -2

                        # Eventually the output buffer should go over the limit
                        set migration [get_migration_by_name 2 $jobname]
                        if {[dict get $migration state] eq "failed"} {
                            break
                        }
                    }
                } err
                if {$err != ""} {
                    fail "error during populate $err"
                }
                if {[dict get $migration state] ne "failed"} {
                    fail "Export was not failed after writing 100 MiB of changes, current state: $migration"
                }

                # If maxmemory includes the client buffer, we would see all keys evicted
                assert {[R 2 CLUSTER COUNTKEYSINSLOT 16383] > 0}

                resume_process $node0_pid

                # Import should be failed
                wait_for_migration_field 2 $jobname state failed
                wait_for_migration_field 0 $jobname state failed
                assert_match "*Connection lost to source*" [dict get [get_migration_by_name 0 $jobname] message]
                assert_match "*Connection lost to target*" [dict get [get_migration_by_name 2 $jobname] message]

                # Cleanup for the next test
                assert_match "OK" [R 2 FLUSHDB SYNC]
            }
            set_debug_prevent_pause 0
        }
    }

    test "Migration not cancelled when snapshot takes more time than repl-timeout" {
        assert_does_not_resync {
            # The target must not kill the import link while the source's
            # snapshot takes longer than repl-timeout (the source cannot send
            # ACKs while its child is snapshotting).
            R 2 CONFIG SET repl-timeout 2

            # Load keys before the snapshot to target a snapshot time > 2sec.
            # 50 * 100ms = 5 sec. Values larger than PROTO_IOBUF_LEN are
            # written directly instead of accumulating in rio's buffer, so
            # the target continues receiving data during the slow snapshot.
            # The delay must be on node 0: it is the source of this migration.
            R 0 CONFIG SET rdb-key-save-delay 100000
            populate 50 "$0_slot_tag:1:" 32768 -0

            set errcode [catch {
                assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 0 0 NODE $node2_id]
                set jobname [get_job_name 0 0]

                # The snapshot is designed to take at least 5 seconds, and
                # instrumented (gcov) builds add tens of seconds on top, so
                # the default 10 second budget has no headroom. Give the
                # migration two minutes to complete.
                wait_for_migration 2 0 1200

                # Keys successfully migrated
                assert_match "50" [R 2 CLUSTER COUNTKEYSINSLOT 0]
                assert_match "0" [R 0 CLUSTER COUNTKEYSINSLOT 0]

                # Also eventually reflected in replicas
                wait_for_countkeysinslot 5 0 50
                wait_for_countkeysinslot 3 0 0

                # Migration log shows success on both ends
                assert {[dict get [get_migration_by_name 0 $jobname] state] eq "success"}
                assert {[dict get [get_migration_by_name 2 $jobname] state] eq "success"}
            } errmsg options]

            # These must be restored even if the block above failed. Leaking
            # the key save delay makes later tests' snapshots take minutes,
            # which cascades into aborting the whole file. Also cancel the
            # migration in case it is still running (in the happy path it
            # already finished, so ignore the error).
            R 2 CONFIG SET repl-timeout 60
            R 0 CONFIG SET rdb-key-save-delay 0
            catch {R 0 CLUSTER CANCELSLOTMIGRATIONS}
            if {$errcode} { return -options $options $errmsg }

            # Cleanup for next test
            assert_match "OK" [R 2 FLUSHDB SYNC]
            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 0 0 NODE $node0_id]
            wait_for_migration 0 0
        }
    }

    foreach testcase [list \
        [list 0 0 1] \
        [list 0 1 1] \
        [list 2 0 1] \
        [list 2 1 1] \
        [list 3 0 0] \
        [list 3 1 0] \
        [list 5 0 0] \
        [list 5 1 0] \
    ] {
        lassign $testcase idx_to_restart do_save expect_fail
        set save_condition [expr { $do_save ? "with save" : "without save" }]
        set expectation [expr { $expect_fail ? "failure" : "success" }]
        switch $idx_to_restart {
            0 {set node_name "target primary"}
            2 {set node_name "source primary"}
            3 {set node_name "target replica"}
            5 {set node_name "source replica"}
        }
        test "Restart $node_name during migration ($save_condition) causes $expectation" {
            set_debug_prevent_pause 1

            # Load data before the snapshot
            populate 333 "$16379_slot_tag:1:" 1000 -2

            # Load data while the snapshot is ongoing
            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16300 16300 16379 16383 NODE $node0_id]
            set jobname [get_job_name 2 16383]
            populate 333 "$16381_slot_tag:2:" 1000 -2

            # Load data after the snapshot
            wait_for_migration_field 2 $jobname state waiting-to-pause
            populate 334 "$16383_slot_tag:3:" 1000 -2

            # Save the data if needed
            if {$do_save} {
                assert_match "OK" [R $idx_to_restart SAVE]
            }

            do_node_restart $idx_to_restart

            # Wait for resync
            wait_for_condition 50 1000 {
                [status [srv -3 client] master_link_status] == "up"
            } else {
                fail "Node 3 is not synced"
            }
            wait_for_condition 50 1000 {
                [status [srv -5 client] master_link_status] == "up"
            } else {
                fail "Node 5 is not synced"
            }

            if {$expect_fail} {
                if {$idx_to_restart != 2} {
                    wait_for_migration_field 2 $jobname state failed
                }
                if {$idx_to_restart != 0} {
                    wait_for_migration_field 0 $jobname state failed
                }
                set not_owning_prim 0
                set not_owning_repl 3
                set owning_prim 2
                set owning_repl 5
            } else {
                # Replicas should get the keys again
                wait_for_countkeysinslot 3 16379 333
                wait_for_countkeysinslot 3 16381 333
                wait_for_countkeysinslot 3 16383 334

                # Should not be exposed to user, since the migration is not yet complete
                assert_match "0" [R 0 DBSIZE]
                assert_match "0" [R 3 DBSIZE]

                # Allow migration to complete
                set_debug_prevent_pause 0
                wait_for_migration 0 16383

                # Migration log shows success on both ends
                assert {[dict get [get_migration_by_name 0 $jobname] state] eq "success"}
                assert {[dict get [get_migration_by_name 2 $jobname] state] eq "success"}

                set not_owning_prim 2
                set not_owning_repl 5
                set owning_prim 0
                set owning_repl 3
            }

            # Restart the node again to verify resync is capable. This would
            # catch if the result of the above operation caused some kind of
            # kvstore/RDB corruption.
            if {$do_save} {
                assert_match "OK" [R $idx_to_restart SAVE]
            }
            do_node_restart $idx_to_restart

            # Wait for resync
            wait_for_condition 50 1000 {
                [status [srv -3 client] master_link_status] == "up"
            } else {
                fail "Node 3 is not synced"
            }
            wait_for_condition 50 1000 {
                [status [srv -5 client] master_link_status] == "up"
            } else {
                fail "Node 5 is not synced"
            }

            if {$owning_prim == $idx_to_restart && ! $do_save} {
                assert_match "0" [R $owning_prim CLUSTER COUNTKEYSINSLOT 16379]
                assert_match "0" [R $owning_prim CLUSTER COUNTKEYSINSLOT 16381]
                assert_match "0" [R $owning_prim CLUSTER COUNTKEYSINSLOT 16383]
                wait_for_countkeysinslot $owning_repl 16379 0
                wait_for_countkeysinslot $owning_repl 16381 0
                wait_for_countkeysinslot $owning_repl 16383 0
                assert_equal "0" [R $owning_prim DBSIZE]
                wait_for_condition 50 1000 {
                    [R $owning_repl DBSIZE] == 0
                } else {
                    fail "owning_repl DBSIZE expected 0, got [R $owning_repl DBSIZE]"
                }
            } else {
                assert_match "333" [R $owning_prim CLUSTER COUNTKEYSINSLOT 16379]
                assert_match "333" [R $owning_prim CLUSTER COUNTKEYSINSLOT 16381]
                assert_match "334" [R $owning_prim CLUSTER COUNTKEYSINSLOT 16383]
                wait_for_countkeysinslot $owning_repl 16379 333
                wait_for_countkeysinslot $owning_repl 16381 333
                wait_for_countkeysinslot $owning_repl 16383 334
                assert_equal "1000" [R $owning_prim DBSIZE]
                wait_for_condition 50 1000 {
                    [R $owning_repl DBSIZE] == 1000
                } else {
                    fail "owning_repl DBSIZE expected 1000, got [R $owning_repl DBSIZE]"
                }
            }
            assert_match "0" [R $not_owning_prim CLUSTER COUNTKEYSINSLOT 16379]
            assert_match "0" [R $not_owning_prim CLUSTER COUNTKEYSINSLOT 16381]
            assert_match "0" [R $not_owning_prim CLUSTER COUNTKEYSINSLOT 16383]
            wait_for_countkeysinslot $not_owning_repl 16379 0
            wait_for_countkeysinslot $not_owning_repl 16381 0
            wait_for_countkeysinslot $not_owning_repl 16383 0
            assert_equal "0" [R $not_owning_prim DBSIZE]
            wait_for_condition 50 1000 {
                [R $not_owning_repl DBSIZE] == 0
            } else {
                fail "not_owning_repl DBSIZE expected 0, got [R $not_owning_repl DBSIZE]"
            }

            # Cleanup for the next test
            assert_match "OK" [R $owning_prim FLUSHDB SYNC]
            if {$expect_fail} {
                set_debug_prevent_pause 0
            } else {
                assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16300 16300 16379 16383 NODE $node2_id]
                wait_for_migration 2 16383
            }
            # Since we are restarting primaries, we need to ensure the cluster becomes stable
            wait_for_cluster_state ok
        }
    }

    # Writes during snapshot and during incremental forwarding must reach the
    # target. MSETEX is invisible to that path unless its keys are discovered.
    test "MSETEX writes survive atomic slot migration" {
        assert_does_not_resync {
            set slot 16383
            set tag $16383_slot_tag
            ensure_slot_on_node 2 $slot
            assert_match "OK" [R 2 FLUSHDB SYNC]
            assert_match "OK" [R 0 FLUSHDB SYNC]

            assert_equal "OK" [R 2 SET $tag:oldkey old]
            # 30 keys * 100ms keeps the child in snapshotting while we write.
            populate 30 "$tag:fill:" 100 -2

            set old_delay [lindex [R 2 CONFIG GET rdb-key-save-delay] 1]
            R 2 CONFIG SET rdb-key-save-delay 100000
            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE $slot $slot NODE $node0_id]
            set jobname [get_job_name 2 $slot]
            wait_for_migration_field 2 $jobname state snapshotting

            assert_equal 1 [R 2 MSETEX 1 $tag:oldkey new]
            assert_equal 1 [R 2 MSETEX 1 $tag:newkey created EX 1000]
            assert_equal "OK" [R 2 SET $tag:control control]
            R 2 CONFIG SET rdb-key-save-delay $old_delay

            wait_for_migration 0 $slot 300
            assert_equal new [R 0 GET $tag:oldkey]
            assert_equal created [R 0 GET $tag:newkey]
            assert_morethan [R 0 PTTL $tag:newkey] 0
            assert_equal control [R 0 GET $tag:control]
            assert_equal 0 [R 2 CLUSTER COUNTKEYSINSLOT $slot]
            assert_equal 33 [R 0 CLUSTER COUNTKEYSINSLOT $slot]
            assert_equal "success" [dict get [get_migration_by_name 0 $jobname] state]
            assert_equal "success" [dict get [get_migration_by_name 2 $jobname] state]

            set_debug_prevent_pause 1
            assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE $slot $slot NODE $node2_id]
            set jobname [get_job_name 0 $slot]
            wait_for_migration_field 0 $jobname state waiting-to-pause

            assert_equal 1 [R 0 MSETEX 1 $tag:oldkey newer]
            assert_equal 1 [R 0 MSETEX 1 $tag:incrkey forwarded EX 1000]
            assert_equal "OK" [R 0 SET $tag:control2 control2]
            set_debug_prevent_pause 0

            wait_for_migration 2 $slot 300
            assert_equal newer [R 2 GET $tag:oldkey]
            assert_equal forwarded [R 2 GET $tag:incrkey]
            assert_morethan [R 2 PTTL $tag:incrkey] 0
            assert_equal control2 [R 2 GET $tag:control2]
            assert_equal 0 [R 0 CLUSTER COUNTKEYSINSLOT $slot]
            assert_equal 35 [R 2 CLUSTER COUNTKEYSINSLOT $slot]
            assert_equal "success" [dict get [get_migration_by_name 2 $jobname] state]
            assert_equal "success" [dict get [get_migration_by_name 0 $jobname] state]

            assert_match "OK" [R 2 FLUSHDB SYNC]
            assert_match "OK" [R 0 FLUSHDB SYNC]
        }
    }
}

start_cluster 3 0 {tags {logreqres:skip external:skip cluster network}} {
    set 16383_slot_tag "{6ZJ}"
    set node0_id [R 0 CLUSTER MYID]

    test "Import with default user having no permission" {
        # Configure ACLs on both source and target nodes
        R 2 ACL SETUSER admin on >S3cureAdmin! ~* &* +@all
        R 2 ACL SETUSER default off -@all
        R 2 AUTH admin S3cureAdmin!

        R 0 ACL SETUSER admin on >S3cureAdmin! ~* &* +@all
        R 0 ACL SETUSER default off -@all
        R 0 AUTH admin S3cureAdmin!

        # Set primaryuser and primaryauth on the source node
        R 2 CONFIG SET primaryuser admin
        R 2 CONFIG SET primaryauth S3cureAdmin!

        # Populate data before migration
        populate 1000 "$16383_slot_tag:" 1000 -2

        # Perform one-shot import
        assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
        set jobname [get_job_name 2 16383]
        wait_for_migration 0 16383

        # Keys successfully migrated
        assert_match "1000" [R 0 CLUSTER COUNTKEYSINSLOT 16383]
        assert_match "0" [R 2 CLUSTER COUNTKEYSINSLOT 16383]

        # Migration log shows success on both ends
        assert {[dict get [get_migration_by_name 0 $jobname] state] eq "success"}
        assert {[dict get [get_migration_by_name 2 $jobname] state] eq "success"}
    }
}

start_cluster 3 0 {tags {logreqres:skip external:skip cluster network}} {
    set 16383_slot_tag "{6ZJ}"
    set node0_id [R 0 CLUSTER MYID]

    test "Busy script on the source does not fail the slot migration" {
        populate 100 "$16383_slot_tag:" 10 -2
        R 2 CONFIG SET busy-reply-threshold 100

        set_debug_prevent_pause 1
        assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
        set jobname [get_job_name 2 16383]
        wait_for_migration_field 2 $jobname state waiting-to-pause

        set rd [valkey_deferring_client_by_addr [srv -2 host] [srv -2 port]]
        $rd EVAL {while true do end} 0
        $rd flush
        wait_for_condition 50 100 {
            [catch {R 2 PING} e] == 1 && [string match {BUSY*} $e]
        } else {
            fail "Script did not become busy"
        }

        # The target sends an ACK every second
        after 1500
        assert_match "OK" [R 2 SCRIPT KILL]
        catch {$rd read}
        $rd close

        set_debug_prevent_pause 0
        wait_for_migration 0 16383
        assert_match "100" [R 0 CLUSTER COUNTKEYSINSLOT 16383]
        assert {[dict get [get_migration_by_name 0 $jobname] state] eq "success"}
        assert {[dict get [get_migration_by_name 2 $jobname] state] eq "success"}
    }
}

start_cluster 3 6 {tags {logreqres:skip external:skip cluster network}} {
    set node0_id [R 0 CLUSTER MYID]
    set node1_id [R 1 CLUSTER MYID]
    set node2_id [R 2 CLUSTER MYID]

    set 16383_slot_tag "{6ZJ}"

    test "Failover cancels slot migration in transferred replica" {
        # Load some data before the snapshot
        populate 500 "$16383_slot_tag:1:" 1000 -2

        # Prepare and wait for ready
        set_debug_prevent_pause 1
        assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
        set jobname [get_job_name 2 16383]
        wait_for_migration_field 2 $jobname state waiting-to-pause

        # Make sure the replicas have it
        wait_for_countkeysinslot 3 16383 500
        wait_for_countkeysinslot 6 16383 500

        # Trigger failover. Give a large repl backlog to ensure PSYNC will
        # succeed even after the new primary cleans up the importing keys.
        test_config_set {R 3} repl-backlog-size 100mb
        assert_match "OK" [R 3 CLUSTER FAILOVER]

        # Jobs should be dropped on both ends
        wait_for_migration_field 2 $jobname state failed
        wait_for_migration_field 0 $jobname state failed
        wait_for_migration_field 3 $jobname state failed
        wait_for_migration_field 6 $jobname state failed

        # Keys should be dropped in target shard
        assert_match "0" [R 6 CLUSTER COUNTKEYSINSLOT 16383]
        assert_match "0" [R 3 CLUSTER COUNTKEYSINSLOT 16383]
        assert_match "0" [R 0 CLUSTER COUNTKEYSINSLOT 16383]

        # Keys on existing shard are untouched
        assert_match "500" [R 2 CLUSTER COUNTKEYSINSLOT 16383]
        assert_match "500" [R 5 CLUSTER COUNTKEYSINSLOT 16383]
        assert_match "500" [R 8 CLUSTER COUNTKEYSINSLOT 16383]

        # Expect error messages
        assert_match "*A failover occurred during slot import*" [dict get [get_migration_by_name 0 $jobname] message]
        assert_match {*A failover occurred during slot import*} [dict get [get_migration_by_name 3 $jobname] message]
        assert_match "*A failover occurred during slot import*" [dict get [get_migration_by_name 6 $jobname] message]
        assert_match {*Connection lost to target*} [dict get [get_migration_by_name 2 $jobname] message]

        # Cleanup for the next test
        assert_match "OK" [R 2 FLUSHDB SYNC]
        set_debug_prevent_pause 0
    }
}

start_cluster 3 0 {tags {logreqres:skip external:skip cluster network}} {

    set node0_id [R 0 CLUSTER MYID]
    set node1_id [R 1 CLUSTER MYID]
    set node2_id [R 2 CLUSTER MYID]

    set 16383_slot_tag "{6ZJ}"

    test "Migration with no replicas" {
        set_debug_prevent_pause 1

        # Load data before the snapshot
        populate 333 "$16383_slot_tag:1:" 1000 -2

        # Load data while the snapshot is ongoing
        assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
        set jobname [get_job_name 2 16383]
        populate 333 "$16383_slot_tag:2:" 1000 -2

        # Load data after the snapshot
        wait_for_migration_field 2 $jobname state waiting-to-pause
        populate 334 "$16383_slot_tag:3:" 1000 -2

        # Allow migration to complete and verify
        set_debug_prevent_pause 0
        wait_for_migration 0 16383
        assert_match "1000" [R 0 CLUSTER COUNTKEYSINSLOT 16383]
        assert_match "0" [R 2 CLUSTER COUNTKEYSINSLOT 16383]

        # Cleanup
        assert_match "OK" [R 0 FLUSHALL SYNC]
        assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node2_id]
    }

    test "Read syncslots establish response timeout" {
        R 0 CONFIG SET repl-timeout 2
        
        # Pause to prevent connection success
        set target_pid  [srv -2 pid]
        pause_process $target_pid

        assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 0 0 NODE $node2_id]
        set jobname [get_job_name 0 0]

        # Connecting will fail
        wait_for_migration_field 0 $jobname state failed
        assert_match "*Timed out after too long with no interaction*" [dict get [get_migration_by_name 0 $jobname] message]

        resume_process $target_pid
        R 0 CONFIG SET repl-timeout 60
    }

    test "Migration cannot connect to target" {
        # Shutdown to prevent connection success
        catch {R 2 shutdown nosave}
        # Exercise credential cleanup when the connection fails before AUTH is sent.
        assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 0 0 NODE $node2_id AUTH default authpwd]
        set jobname [get_job_name 0 0]

        # Connecting will fail
        wait_for_migration_field 0 $jobname state failed
        assert_match "*Unable to connect to target node: Connection refused*" [dict get [get_migration_by_name 0 $jobname] message]
    }

}

# Give slow restarts time to reconnect. These AOF tests need R0 to remain
# the primary even if its replica sees it as failed during a restart.
start_cluster 3 3 {tags {logreqres:skip external:skip cluster aofrw network} overrides {appendonly yes auto-aof-rewrite-percentage 0 cluster-node-timeout 15000 cluster-replica-no-failover yes}} {
    set node0_id [R 0 CLUSTER MYID]
    set node1_id [R 1 CLUSTER MYID]
    set node2_id [R 2 CLUSTER MYID]

    set 16383_slot_tag "{6ZJ}"

    test "Replica migration persisted through AOF" {
        # Load some data before the snapshot
        populate 500 "$16383_slot_tag:1:" 1000 -2

        # Prepare and wait for ready
        set_debug_prevent_pause 1
        assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
        set jobname [get_job_name 2 16383]
        wait_for_migration_field 2 $jobname state waiting-to-pause

        # Make sure the replicas have it
        wait_for_countkeysinslot 3 16383 500

        # Disconnect the replica and load the AOF, it should still be in there
        # but should fail and cleanup on load.
        assert_match "OK" [R 3 CLUSTER REPLICATE NO ONE]
        assert_match "OK" [R 3 DEBUG LOADAOF]
        wait_for_migration_field 3 $jobname state failed
        assert_match "0" [R 3 DBSIZE]
        assert_match "0" [R 3 CLUSTER COUNTKEYSINSLOT 16383]

        # Reconnect the replica and wait for AOF rewrite
        assert_match "OK" [R 3 CLUSTER REPLICATE $node0_id]
        wait_for_sync [srv -3 client] 50 1000
        assert_match "occurring-on-primary" [dict get [get_migration_by_name 3 $jobname] state]
        assert_match "0" [R 3 DBSIZE]
        assert_match "500" [R 3 CLUSTER COUNTKEYSINSLOT 16383]
        waitForBgrewriteaof [srv -3 client]

        # Restart the replica and wait for resync
        do_node_restart 3
        wait_for_sync [srv -3 client] 50 1000

        # Replica should still see the migration. Note that since AOF does not
        # persist the replication ID, this is because of a full resync.
        wait_for_migration_field 3 $jobname state occurring-on-primary
        assert_match "0" [R 3 DBSIZE]
        assert_match "500" [R 3 CLUSTER COUNTKEYSINSLOT 16383]

        # Fail the migration and wait for AOF rewrite
        assert_match "OK" [R 2 CLUSTER CANCELSLOTMIGRATIONS]
        wait_for_migration_field 3 $jobname state failed
        assert_match "0" [R 3 DBSIZE]
        assert_match "0" [R 3 CLUSTER COUNTKEYSINSLOT 16383]
        waitForBgrewriteaof [srv -3 client]

        # Disconnect the replica and load the AOF, it should still be in there
        # but in failed state.
        assert_match "OK" [R 3 CLUSTER REPLICATE NO ONE]
        assert_match "OK" [R 3 DEBUG LOADAOF]
        assert_match "failed" [dict get [get_migration_by_name 3 $jobname] state]
        assert_match "0" [R 3 DBSIZE]
        assert_match "0" [R 3 CLUSTER COUNTKEYSINSLOT 16383]

        # Reconnect the replica and wait for AOF rewrite
        assert_match "OK" [R 3 CLUSTER REPLICATE $node0_id]
        wait_for_sync [srv -3 client] 50 1000
        assert_match "0" [R 3 DBSIZE]
        assert_match "0" [R 3 CLUSTER COUNTKEYSINSLOT 16383]
        waitForBgrewriteaof [srv -3 client]

        # Cleanup
        set_debug_prevent_pause 0
        assert_match "OK" [R 2 FLUSHALL SYNC]
    }

    test "Imported keys are persisted through AOF" {
        # Load some data before the migration
        populate 500 "$16383_slot_tag:1:" 1000 -2

        # Do the migration
        assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
        set jobname [get_job_name 2 16383]
        wait_for_migration 0 16383

        assert_match "500" [R 0 CLUSTER COUNTKEYSINSLOT 16383]
        wait_for_countkeysinslot 3 16383 500
        assert_match "0" [R 2 CLUSTER COUNTKEYSINSLOT 16383]
        wait_for_countkeysinslot 5 16383 0

        assert_match "1 *" [R 0 WAITAOF 1 0 0]

        # Reload the data on the primary
        R 0 DEBUG LOADAOF

        assert_match "500" [R 0 CLUSTER COUNTKEYSINSLOT 16383]

        # Reload the data on the replica. R3 is still attached, and a PING
        # sent during the load makes it panic, since PING lacks the LOADING
        # flag. Raise the period so no new PING is sent, and wait for R3 to
        # consume any PING already sent before the change.
        test_config_set {R 0} repl-ping-replica-period 3600
        wait_for_ofs_sync [Rn 0] [Rn 3]
        R 3 DEBUG LOADAOF
        R 0 config set repl-ping-replica-period 10
        assert_match "500" [R 3 CLUSTER COUNTKEYSINSLOT 16383]

        # Cleanup for next test
        assert_match "OK" [R 0 FLUSHDB SYNC]
        assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node2_id]
        wait_for_migration 2 16383
    }

    test "RESP BGREWRITEAOF during slot import preserves keys and import state" {
        # Disable RDB preamble so BGREWRITEAOF uses rewriteAppendOnlyFileRio()
        assert_match "OK" [R 0 CONFIG SET aof-use-rdb-preamble no]
        test_defer {R 0 CONFIG SET aof-use-rdb-preamble yes}
        test_config_set {R 3} aof-use-rdb-preamble no
        test_defer_fail {
            set_debug_prevent_pause 0
            catch {R 2 CLUSTER CANCELSLOTMIGRATIONS}
            catch {R 0 CLUSTER CANCELSLOTMIGRATIONS}
            catch {ensure_slot_on_node 2 16383}
            catch {R 0 FLUSHDB SYNC}
            catch {R 2 FLUSHDB SYNC}
        }

        # Load data into slot 16383 on source node 2
        populate 500 "$16383_slot_tag:1:" 1000 -2

        # Pause migration after snapshot is imported while slot is still importing
        set_debug_prevent_pause 1
        assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
        set jobname [get_job_name 2 16383]
        wait_for_migration_field 2 $jobname state waiting-to-pause
        wait_for_countkeysinslot 0 16383 500
        wait_for_countkeysinslot 3 16383 500

        # Rewrite AOF in RESP format on target primary and its replica while importing
        assert_match "0" [R 0 DBSIZE]
        assert_match "0" [R 3 DBSIZE]
        R 0 BGREWRITEAOF
        waitForBgrewriteaof [srv 0 client]
        assert_equal ok [status [srv 0 client] aof_last_bgrewrite_status]
        R 3 BGREWRITEAOF
        waitForBgrewriteaof [srv -3 client]
        assert_equal ok [status [srv -3 client] aof_last_bgrewrite_status]

        # Allow migration to complete and verify keys survive AOF reload
        set_debug_prevent_pause 0
        wait_for_migration 0 16383
        wait_for_countkeysinslot 3 16383 500
        assert_match "1 1" [R 0 WAITAOF 1 1 0]

        R 0 DEBUG LOADAOF
        assert_match "500" [R 0 CLUSTER COUNTKEYSINSLOT 16383]
        assert_match "500" [R 0 DBSIZE]

        # R3 is still attached. A PING sent during the load makes it panic,
        # since PING lacks the LOADING flag. Raise the period so no new PING
        # is sent, and wait for R3 to consume any PING already sent before
        # the change.
        test_config_set {R 0} repl-ping-replica-period 3600
        wait_for_ofs_sync [Rn 0] [Rn 3]
        R 3 DEBUG LOADAOF
        R 0 config set repl-ping-replica-period 10
        assert_match "500" [R 3 CLUSTER COUNTKEYSINSLOT 16383]
        assert_match "500" [R 3 DBSIZE]

        # Move slot back to node 2 to test mid-import restart cleanup after RESP BGREWRITEAOF
        assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node2_id]
        wait_for_migration 2 16383
        assert_match "500" [R 2 CLUSTER COUNTKEYSINSLOT 16383]
        assert_match "0" [R 0 CLUSTER COUNTKEYSINSLOT 16383]

        set_debug_prevent_pause 1
        assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
        set jobname [get_job_name 2 16383]
        wait_for_migration_field 2 $jobname state waiting-to-pause
        wait_for_countkeysinslot 0 16383 500

        # Rewrite AOF in RESP format on target primary while importing, then restart mid-import
        R 0 BGREWRITEAOF
        waitForBgrewriteaof [srv 0 client]
        assert_equal ok [status [srv 0 client] aof_last_bgrewrite_status]
        do_node_restart 0
        wait_for_cluster_state ok
        wait_for_migration_field 2 $jobname state failed

        # Partial importing keys must be cleaned up on restart, not exposed
        wait_for_countkeysinslot 0 16383 0
        assert_match "0" [R 0 DBSIZE]
        wait_for_sync [srv -3 client] 50 1000
        wait_for_countkeysinslot 3 16383 0

        # Restore defaults and clean up
        set_debug_prevent_pause 0
        assert_match "OK" [R 2 FLUSHDB SYNC]
    }

    test "AOF reload tolerates SYNCSLOTS ESTABLISH whose ranges now span multiple shards" {
        test_defer_fail {
            catch {R 2 CLUSTER CANCELSLOTMIGRATIONS}
            catch {R 0 CLUSTER CANCELSLOTMIGRATIONS}
            catch {R 1 CLUSTER CANCELSLOTMIGRATIONS}
            catch {
                if {[is_slot_migrated 0 16200]} {
                    R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16200 16300 16350 16382 NODE $node2_id
                    wait_for_migration 2 16200
                    wait_for_migration 2 16382
                }
            }
            catch {ensure_slot_on_node 2 16383}
        }

        # Import a two-range job into node 0 from node 2; ESTABLISH is persisted
        # to node 0's AOF with both ranges.
        assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16200 16300 16350 16383 NODE $node0_id]
        wait_for_migration 0 16200
        wait_for_migration 0 16383

        # Move one slot out to node 1 so the persisted ESTABLISH ranges now span
        # multiple shards (node 0 and node 1).
        assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node1_id]
        wait_for_migration 1 16383
        assert_match "1 *" [R 0 WAITAOF 1 0 0]

        # Replaying ESTABLISH during AOF reload must skip the single-shard
        # ownership check rather than failing/panicking under
        # propagation-error-behavior panic.
        assert_match "OK" [R 0 DEBUG LOADAOF]

        # Restore slot ownership to node 2 for subsequent tests.
        assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16200 16300 16350 16382 NODE $node2_id]
        wait_for_migration 2 16200
        wait_for_migration 2 16382
        assert_match "OK" [R 1 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node2_id]
        wait_for_migration 2 16383
    }

    test "Restart after RESP BGREWRITEAOF does not claim unassigned importing slot" {
        assert_match "OK" [R 0 CONFIG SET aof-use-rdb-preamble no]
        test_defer {R 0 CONFIG SET aof-use-rdb-preamble yes}
        test_defer {
            catch {R 2 CLUSTER CANCELSLOTMIGRATIONS}
            catch {R 0 CLUSTER CANCELSLOTMIGRATIONS}
            catch {R 1 CLUSTER CANCELSLOTMIGRATIONS}
            catch {set_debug_prevent_pause 0}
            set has_owner 0
            foreach idx {0 1 2} {
                if {![catch {is_slot_migrated $idx 16383} owned] && $owned} {
                    set has_owner 1
                    break
                }
            }
            if {$has_owner} {
                catch {ensure_slot_on_node 2 16383}
            } else {
                catch {R 2 CLUSTER ADDSLOTS 16383}
                catch {wait_for_migration 2 16383}
            }
            catch {wait_for_cluster_state ok}
            catch {R 0 FLUSHDB SYNC}
            catch {R 2 FLUSHDB SYNC}
        }

        # Populate slot 16383 on node 2 and start importing into node 0.
        populate 500 "$16383_slot_tag:1:" 1000 -2
        set_debug_prevent_pause 1
        test_defer_fail {
            catch {R 2 CLUSTER CANCELSLOTMIGRATIONS}
        }
        assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
        set jobname [get_job_name 2 16383]
        wait_for_migration_field 2 $jobname state waiting-to-pause
        wait_for_countkeysinslot 0 16383 500

        # Rewrite node 0's AOF in RESP format while importing so ESTABLISH and
        # the partial keys are persisted without FINISH.
        R 0 BGREWRITEAOF
        waitForBgrewriteaof [srv 0 client]
        assert_equal ok [status [srv 0 client] aof_last_bgrewrite_status]

        # Unassign slot 16383 on both source and target so node 0 persists
        # nodes.conf with slot 16383 unassigned, then restart node 0 before FINISH.
        assert_match "OK" [R 2 CLUSTER DELSLOTS 16383]
        assert_match "OK" [R 0 CLUSTER DELSLOTS 16383]
        assert_match "PONG" [R 0 PING]

        do_node_restart 0
        wait_for_migration_field 2 $jobname state failed

        # Node 0 must not claim the unassigned slot or expose the partial keys.
        wait_for_countkeysinslot 0 16383 0
        assert_match "0" [R 0 DBSIZE]
        assert_equal 0 [is_slot_migrated 0 16383]
        wait_for_sync [srv -3 client] 50 1000
        wait_for_countkeysinslot 3 16383 0
    }

    test "AOF maintains consistency through many migrations" {
        # Load some data before the migration
        populate 500 "$16383_slot_tag:1:" 1 -2
        set slots_start [R 0 CLUSTER SLOTS]

        # Do many migrations
        for {set i 0} {$i < 10} {incr i} {
            # Move a slot with content, an empty slot, a disjoint slot range
            # with content, and an empty disjoint slot range
            foreach migration_pair [list \
                    [list [list 16383 16383] 2 0 $node2_id $node0_id] \
                    [list [list 0 0] 0 2 $node0_id $node2_id] \
                    [list [list 16200 16300 16350 16383] 2 0 $node2_id $node0_id] \
                    [list [list 0 100 200 300] 0 2 $node0_id $node2_id] \
                ] {
                lassign $migration_pair slotranges source_idx target_idx source_id target_id
                # Slot 16383: Node 2 -> Node 0 (success)
                assert_match "OK" [R $source_idx CLUSTER MIGRATESLOTS SLOTSRANGE {*}$slotranges NODE $target_id]
                wait_for_migration $target_idx [lindex $slotranges 0]
                # Slot 16383: Node 0 -> Node 2 (success)
                assert_match "OK" [R $target_idx CLUSTER MIGRATESLOTS SLOTSRANGE {*}$slotranges NODE $source_id]
                wait_for_migration $source_idx [lindex $slotranges 0]
                set_debug_prevent_pause 1
                # Slot 16383: Node 2 -> Node 0 (cancelled)
                assert_match "OK" [R $source_idx CLUSTER MIGRATESLOTS SLOTSRANGE {*}$slotranges NODE $target_id]
                assert_match "OK" [R $source_idx CLUSTER CANCELSLOTMIGRATIONS]
                set_debug_prevent_pause 0

                # Make sure replicas have caught up
                assert_match "1" [R $source_idx WAIT 1 0]
                assert_match "1" [R $target_idx WAIT 1 0]
            }
        }

        # Reload all the AOFs and validate we have the same state as the start
        R 0 DEBUG LOADAOF
        assert_match "0" [R 0 CLUSTER COUNTKEYSINSLOT 16383]
        R 2 DEBUG LOADAOF
        assert_match "500" [R 2 CLUSTER COUNTKEYSINSLOT 16383]
        assert_match "0" [R 3 CLUSTER COUNTKEYSINSLOT 16383]
        assert_match "500" [R 5 CLUSTER COUNTKEYSINSLOT 16383]
        assert_equal $slots_start [R 0 CLUSTER SLOTS]
        assert_match "OK" [R 2 FLUSHDB SYNC]
    }
}

start_cluster 3 0 {tags {logreqres:skip external:skip cluster network} overrides {cluster-require-full-coverage no slot-migration-max-failover-repl-bytes 0 repl-timeout 3600}} {
    test "Slot migration remaining_repl_size on the source node" {
        set 16383_slot_tag "{6ZJ}"
        set_debug_prevent_pause 1

        # Move 16383 from R2 to R0.
        assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE [R 0 CLUSTER MYID]]
        set jobname [get_job_name 2 16383]
        wait_for_migration_field 2 $jobname state waiting-to-pause

        # Check before the migration.
        set import_migration [get_migration_by_name 0 $jobname]
        set export_migration [get_migration_by_name 2 $jobname]
        assert_equal [dict get $export_migration remaining_repl_size] 0
        assert_equal [dict get $import_migration remaining_repl_size] 0

        # Pause R0 and generate some data to populate the buffer.
        pause_process [srv 0 pid]
        set bigstr [string repeat x 1024000]
        for {set j 0} {$j < 50} {incr j} {
            R 2 set "$16383_slot_tag:key" $bigstr
        }

        # Check R0 remaining repl size is OK.
        set export_migration [get_migration_by_name 2 $jobname]
        assert_morethan_equal [dict get $export_migration remaining_repl_size] [expr 1024000 * 25]

        # Resume R0 and wait for R0 to finish the migration.
        resume_process [srv 0 pid]
        set_debug_prevent_pause 0
        wait_for_migration 0 16383

        # Check after the migration.
        set import_migration [get_migration_by_name 0 $jobname]
        set export_migration [get_migration_by_name 2 $jobname]
        assert_equal [dict get $export_migration remaining_repl_size] 0
        assert_equal [dict get $import_migration remaining_repl_size] 0

        # Check the remaining_repl_size log is OK.
        verify_log_message -2 "*Pausing writes (remaining_repl_size is 0) to allow slot migration*" 0
    }
}

start_cluster 3 0 {tags {logreqres:skip external:skip cluster network} overrides {cluster-require-full-coverage no slot-migration-max-failover-repl-bytes -1 repl-timeout 3600}} {
    test "slot-migration-max-failover-repl-bytes -1 disables repl bytes limit" {
        set 16383_slot_tag "{6ZJ}"

        # Use PREVENT-PAUSE to hold the migration at the waiting-to-pause
        # state so we can fill the replication buffer first.
        R 2 DEBUG SLOTMIGRATION PREVENT-PAUSE 1

        # Move slot 16383 from R2 to R0.
        assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE [R 0 CLUSTER MYID]]
        set jobname [get_job_name 2 16383]
        wait_for_migration_field 2 $jobname state waiting-to-pause

        # Pause the target (R0) process and generate data to fill the
        # replication buffer on the source (R2).
        pause_process [srv 0 pid]
        set bigstr [string repeat x 1024000]
        for {set j 0} {$j < 50} {incr j} {
            R 2 set "$16383_slot_tag:key" $bigstr
        }

        # Confirm the replication buffer has accumulated data.
        set export_migration [get_migration_by_name 2 $jobname]
        set remaining_repl_size [dict get $export_migration remaining_repl_size]
        assert_morethan $remaining_repl_size [expr 1024000 * 25]

        # Resume the PREVENT-PAUSE.
        # With slot-migration-max-failover-repl-bytes -1, the source (R2) should proceed
        # to pause writes regardless of the large remaining_repl_size.
        R 2 DEBUG SLOTMIGRATION PREVENT-PAUSE 0
        # The logged remaining_repl_size is racy: the migration cron appends
        # SYNCSLOTS ACKs to the same job->client buffer and R0 is paused so it
        # never drains. Assert a lower bound against the snapshot.
        set log_line [lindex [wait_for_log_messages -2 {"*Pausing writes*"} 0 1000 10] 0]
        if {![regexp {remaining_repl_size is (\d+)} $log_line _ actual_repl_size]} {
            fail "could not parse remaining_repl_size from log line: $log_line"
        }
        assert_morethan_equal $actual_repl_size $remaining_repl_size

        # Resume R0 and wait for R0 to finish the migration.
        resume_process [srv 0 pid]
        wait_for_migration 0 16383
    }
}

# Configure node idx to start evicting once about $headroom bytes of keys are
# stored, with evictions done inline in processCommand(). Unlike
# setup_eviction_test, this keeps the default replica output buffer limit, so
# replicas stay connected: a resync would hide a primary/replica divergence.
# Only keys with a TTL are evicted, so that the keys written by
# fill_until_evicting can be evicted, but not the imported ones.
proc setup_import_eviction {idx headroom} {
    set saved [dict create]
    foreach config {maxmemory maxmemory-policy lazyfree-lazy-eviction maxmemory-eviction-tenacity repl-backlog-size} {
        dict set saved $config [lindex [R $idx CONFIG GET $config] 1]
    }
    R $idx CONFIG SET maxmemory-policy volatile-random
    R $idx CONFIG SET lazyfree-lazy-eviction no
    R $idx CONFIG SET maxmemory-eviction-tenacity 100
    R $idx CONFIG SET repl-backlog-size 1mb
    # limit = current used + repl backlog max size + headroom for keys
    R $idx CONFIG SET maxmemory [expr {[s -$idx used_memory] + 1024*1024 + $headroom}]
    return $saved
}

proc teardown_import_eviction {idx saved} {
    R $idx CONFIG SET maxmemory 0
    dict for {config value} $saved {
        R $idx CONFIG SET $config $value
    }
}

# Write keys with a TTL to node idx through a normal client until it starts
# evicting.
proc fill_until_evicting {idx prefix} {
    set start [s -$idx evicted_keys]
    for {set batch 0} {[s -$idx evicted_keys] == $start} {incr batch} {
        if {$batch > 200} {
            fail "Node $idx did not start evicting"
        }
        populate 100 "$prefix:$batch:" 1000 -$idx false 100000
    }
}

# Wait for the replica to catch up with its primary, then assert that both
# hold the same data in each of the given dbs. A primary at maxmemory can
# evict on any command, including the ones checking it, so it must not evict
# until the check is done.
proc assert_in_sync {primary replica dbs} {
    set policy [lindex [R $primary CONFIG GET maxmemory-policy] 1]
    R $primary CONFIG SET maxmemory-policy noeviction
    wait_for_ofs_sync [Rn $primary] [Rn $replica]
    foreach db $dbs {
        R $primary SELECT $db
        R $replica SELECT $db
        assert_equal [R $primary DBSIZE] [R $replica DBSIZE] "DBSIZE of db $db"
    }
    R $primary SELECT 0
    R $replica SELECT 0
    assert_equal [R $primary DEBUG DIGEST] [R $replica DEBUG DIGEST]
    R $primary CONFIG SET maxmemory-policy $policy
}

# The import target evicts keys of the slots it owns to make room for the
# imported ones. Those evictions are not part of the import stream that is
# proxied to its replicas, so they must be replicated like any other eviction.
start_cluster 3 3 {tags {logreqres:skip external:skip cluster} overrides {cluster-allow-replica-migration no cluster-node-timeout 15000 cluster-databases 1}} {
    set node0_id [R 0 CLUSTER MYID]
    set node2_id [R 2 CLUSTER MYID]

    set 0_slot_tag "{06S}"
    set 16383_slot_tag "{6ZJ}"

    # Node 0 is the import target, node 3 its replica and node 2 the source.
    test "Evictions on a full import target are replicated" {
        assert_does_not_resync {
            set saved [setup_import_eviction 0 [expr {300*1024}]]
            fill_until_evicting 0 "$0_slot_tag:own"
            assert_in_sync 0 3 {0}

            populate 100 "$16383_slot_tag:imported:" 1000 -2
            set evicted_before [s -0 evicted_keys]
            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
            set jobname [get_job_name 2 16383]
            wait_for_migration 0 16383
            wait_for_migration_field 0 $jobname state success
            wait_for_migration_field 2 $jobname state success

            # The target made room by evicting keys of the slots it owns
            assert_morethan [s -0 evicted_keys] $evicted_before
            assert_equal 100 [R 0 CLUSTER COUNTKEYSINSLOT 16383]

            # And its replica must have dropped the same keys
            assert_in_sync 0 3 {0}

            teardown_import_eviction 0 $saved
        }

        # Cleanup for the next test
        assert_match "OK" [R 0 FLUSHALL SYNC]
        assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node2_id]
        wait_for_migration 2 16383
    }

    test "Evictions on an import target that runs out of memory are replicated" {
        assert_does_not_resync {
            set saved [setup_import_eviction 0 [expr {200*1024}]]
            fill_until_evicting 0 "$0_slot_tag:own"
            assert_in_sync 0 3 {0}

            # More than the target can make room for: it evicts all the keys it
            # owns and then fails the import, dropping the imported keys.
            populate 2000 "$16383_slot_tag:imported:" 1000 -2
            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
            set jobname [get_job_name 2 16383]
            wait_for_migration_field 0 $jobname state failed
            assert_match {*OOM*} [dict get [get_migration_by_name 0 $jobname] message]
            wait_for_countkeysinslot 0 16383 0
            wait_for_countkeysinslot 3 16383 0

            # The replica must not keep the keys its primary evicted
            assert_in_sync 0 3 {0}

            teardown_import_eviction 0 $saved
            wait_for_migration_field 2 $jobname state failed
        }

        # Cleanup for the next test
        assert_match "OK" [R 0 FLUSHALL SYNC]
        assert_match "OK" [R 2 FLUSHALL SYNC]
    }
}

# The import stream proxied to the target's replicas can select a db (e.g. the
# snapshot of keys in db 2), and the target also propagates its own writes and
# evictions to the same replicas. Both must leave the replicas in the db that
# the next command is meant for.
start_cluster 3 3 {tags {logreqres:skip external:skip cluster} overrides {cluster-allow-replica-migration no cluster-node-timeout 15000 cluster-databases 16}} {
    set node0_id [R 0 CLUSTER MYID]
    set node2_id [R 2 CLUSTER MYID]

    set 0_slot_tag "{06S}"
    set 16383_slot_tag "{6ZJ}"

    # Node 0 is the import target, node 3 its replica and node 2 the source.
    test "Writes in other DBs during a slot import are replicated to the right DB" {
        assert_does_not_resync {
            # The target last replicated a write in db 1
            R 0 SELECT 1
            assert_match "OK" [R 0 SET $0_slot_tag:pre value]
            R 0 SELECT 0

            # Snapshot of keys in db 2
            R 2 SELECT 2
            populate 10 "$16383_slot_tag:snapshot:" 100 -2
            R 2 SELECT 0
            set_debug_prevent_pause 1
            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
            set jobname [get_job_name 2 16383]
            wait_for_migration_field 2 $jobname state waiting-to-pause

            # Incremental write in db 2, proxied after the snapshot
            R 2 SELECT 2
            assert_match "OK" [R 2 SET $16383_slot_tag:incremental1 value]
            R 0 SELECT 2
            wait_for_countkeysinslot 0 16383 11

            # The target's own writes, while the proxied stream is in db 2
            R 0 SELECT 1
            assert_match "OK" [R 0 SET $0_slot_tag:a value]
            R 0 SELECT 0
            assert_match "OK" [R 0 SET $0_slot_tag:b value]

            # Proxied again, after the target selected db 0 for its replicas
            assert_match "OK" [R 2 SET $16383_slot_tag:incremental2 value]
            R 2 SELECT 0
            R 0 SELECT 2
            wait_for_countkeysinslot 0 16383 12
            R 0 SELECT 0

            set_debug_prevent_pause 0
            wait_for_migration 0 16383
            wait_for_migration_field 0 $jobname state success

            assert_in_sync 0 3 {0 1 2}
            foreach {db slot count} {0 0 1 0 16383 0 1 0 2 2 16383 12} {
                R 3 SELECT $db
                assert_equal $count [R 3 CLUSTER COUNTKEYSINSLOT $slot] "replica db $db slot $slot"
            }
            R 3 SELECT 0
        }

        # Cleanup for the next test
        assert_match "OK" [R 0 FLUSHALL SYNC]
        assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node2_id]
        wait_for_migration 2 16383
    }

    test "Evictions in another DB than the imported keys are replicated to the right DB" {
        assert_does_not_resync {
            # Dbs are created on first use, create them before sizing maxmemory
            R 0 SELECT 2
            R 0 SELECT 1
            set saved [setup_import_eviction 0 [expr {300*1024}]]
            fill_until_evicting 0 "$0_slot_tag:own"
            R 0 SELECT 0
            assert_in_sync 0 3 {0 1 2}

            R 2 SELECT 2
            populate 100 "$16383_slot_tag:imported:" 1000 -2
            R 2 SELECT 0
            set evicted_before [s -0 evicted_keys]
            assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
            set jobname [get_job_name 2 16383]
            wait_for_migration 0 16383
            wait_for_migration_field 0 $jobname state success
            assert_morethan [s -0 evicted_keys] $evicted_before

            assert_in_sync 0 3 {0 1 2}
            R 3 SELECT 2
            assert_equal 100 [R 3 CLUSTER COUNTKEYSINSLOT 16383]
            R 3 SELECT 0

            teardown_import_eviction 0 $saved
        }

        # Cleanup for the next test
        assert_match "OK" [R 0 FLUSHALL SYNC]
        assert_match "OK" [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node2_id]
        wait_for_migration 2 16383
    }
}

start_cluster 3 3 {tags {logreqres:skip external:skip cluster} overrides {repl-diskless-sync yes repl-diskless-sync-delay 0}} {
    test "Replica takes the primary's FINISH after a swapdb full sync during an import" {
        set key "{6ZJ}:full-sync-import"
        assert_equal 16383 [R 2 CLUSTER KEYSLOT $key]
        R 3 config set repl-diskless-load swapdb
        set_debug_prevent_pause 1
        assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE [R 0 CLUSTER MYID]]
        set job_name [get_job_name 2 16383]
        wait_for_migration_field 3 $job_name state occurring-on-primary
        wait_for_migration_field 0 $job_name state waiting-for-paused

        # The replica keeps tracking the import across the full sync, while the
        # primary's import is still waiting for the source to pause.
        set syncs [status [Rn 0] sync_full]
        R 0 debug change-repl-id
        R 0 client kill type replica
        wait_for_condition 100 100 {
            [status [Rn 0] sync_full] > $syncs && [status [Rn 3] master_link_status] eq "up"
        } else {
            fail "Replica did not full sync"
        }
        assert_equal occurring-on-primary [dict get [get_migration_by_name 3 $job_name] state]

        # Verify writes made after the full sync survive FINISH reconciliation.
        assert_equal OK [R 2 SET $key value]
        set_debug_prevent_pause 0
        wait_for_migration_field 0 $job_name state success
        wait_for_ofs_sync [Rn 0] [Rn 3]
        assert_equal success [dict get [get_migration_by_name 3 $job_name] state]
        assert_equal value [R 0 GET $key]
        assert_equal [R 0 DEBUG DIGEST] [R 3 DEBUG DIGEST]
        wait_for_countkeysinslot 2 16383 0
    }
}

start_cluster 2 1 {tags {logreqres:skip external:skip cluster} overrides {cluster-require-full-coverage no forkless-infrastructure-enabled yes forkless-policy prefer-forkless save "" repl-diskless-sync yes repl-diskless-sync-delay 0}} {
    set node0_id [R 0 CLUSTER MYID]

    test "Forkless BGSAVE falls back to fork while a slot import is in progress" {
        set_debug_prevent_pause 1
        assert_match "OK" [R 1 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
        set jobname [get_job_name 1 16383]
        wait_for_migration_registered 0 $jobname
        R 0 bgsave
        waitForBgsave [Rn 0]
        assert_equal fork [getInfoProperty [R 0 info persistence] rdb_last_bgsave_type]
        assert_equal 1 [getInfoProperty [R 0 info debug] forkless_fallbacks_slot_import]
        R 1 CLUSTER CANCELSLOTMIGRATIONS
        wait_for_migration_field 0 $jobname state failed
        set_debug_prevent_pause 0
    }

    test "Forkless sync to a replica falls back to fork when a slot migration starts during the scan" {
        R 0 debug populate 2000 {b}
        test_config_set {R 0} rdb-key-save-delay 1000
        set loglines [count_log_lines 0]
        R 0 debug change-repl-id
        R 0 client kill type replica
        wait_for_log_messages 0 {"*Starting BGSAVE for SYNC*method: forkless*"} $loglines 50 100
        # Keep the replica paused until the key delay is reset. Otherwise its
        # reconnect after the cancel can fork before the reset, and the fork
        # child inherits rdb-key-save-delay and runs far past the wait below.
        set_debug_prevent_pause 1
        set replica_pid [srv -2 pid]
        pause_process $replica_pid
        assert_match "OK" [R 1 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
        test_defer_fail {catch {R 1 CLUSTER CANCELSLOTMIGRATIONS}}
        set jobname [get_job_name 1 16383]
        wait_for_log_messages 0 {"*forkless save cancelled*"} $loglines 50 100
        R 0 config set rdb-key-save-delay 0
        resume_process $replica_pid
        wait_for_log_messages 0 {"*Starting BGSAVE for SYNC*method: fork"} $loglines 100 100
        wait_for_condition 100 100 {
            [getInfoProperty [R 2 info replication] master_link_status] eq "up"
        } else {
            fail "Replica didn't resync"
        }
        R 1 CLUSTER CANCELSLOTMIGRATIONS
        wait_for_migration_field 0 $jobname state failed
        set_debug_prevent_pause 0
        R 0 flushall
    }

    test "Slot export snapshot that cannot fork during a forkless BGSAVE leaves the source able to migrate again" {
        # A forkless BGSAVE has no child process, so the export does not wait
        # for it, but serverFork() still refuses to fork while it runs. The
        # export then takes its fork-failure path.
        R 1 debug populate 100 {fk} 10
        # Hold 'bgsave' (1s * 100 = 100s) until the fork fails.
        # It is released after fork failure us confirmed.
        R 1 config set rdb-key-save-delay 1000000
        R 1 bgsave
        assert_equal 1 [getInfoProperty [R 1 info persistence] rdb_bgsave_in_progress]
        assert_equal forkless [getInfoProperty [R 1 info persistence] rdb_current_bgsave_type]

        set loglines [count_log_lines -1]
        assert_match "OK" [R 1 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
        set jobname [get_job_name 1 16383]
        wait_for_log_messages -1 {"*Can't begin slot migration snapshot in background: fork: Operation already in progress*"} $loglines 100 100
        wait_for_migration_field 1 $jobname state failed
        assert_equal 1 [getInfoProperty [R 1 info persistence] rdb_bgsave_in_progress]

        # Release the save.
        R 1 config set rdb-key-save-delay 0
        waitForBgsave [Rn 1]

        # The failed attempt must not leave snapshot pipe state behind: the
        # next export asserts that none is set when it starts.
        assert_match "OK" [R 1 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
        wait_for_migration 0 16383
        assert_equal PONG [R 1 ping]
        R 1 flushall
    }

    test "Dropping a slot cancels a forkless BGSAVE" {
        # The slot's tables are detached and released at once, which a
        # forkless save that is iterating them cannot follow.
        # Quoted, so that the keys carry the {fk} hash tag and share one slot.
        set slot [R 1 cluster keyslot "{fk}"]
        R 1 debug populate 100 "{fk}" 10
        assert_equal 100 [R 1 CLUSTER COUNTKEYSINSLOT $slot]
        # Hold 'bgsave' (1s * 100 = 100s) until it is cancelled.
        R 1 config set rdb-key-save-delay 1000000
        # The child of the previous test's export may still be exiting.
        wait_for_condition 50 100 {
            ![catch {R 1 bgsave}]
        } else {
            fail "Node 1 could not start a BGSAVE"
        }
        assert_equal 1 [getInfoProperty [R 1 info persistence] rdb_bgsave_in_progress]
        assert_equal forkless [getInfoProperty [R 1 info persistence] rdb_current_bgsave_type]

        set loglines [count_log_lines -1]
        assert_match "OK" [R 1 CLUSTER FLUSHSLOT $slot]
        wait_for_log_messages -1 {"*forkless save cancelled*"} $loglines 100 100
        R 1 config set rdb-key-save-delay 0
        waitForBgsave [Rn 1]

        assert_equal 0 [R 1 CLUSTER COUNTKEYSINSLOT $slot]
        assert_equal PONG [R 1 ping]
        R 1 flushall
    }

    test "Slot migration target disconnect during snapshot does not busy-spin event loop" {
        # Pick a slot owned by node 1 (no replica) and populate keys so the
        # snapshot child stays alive long enough to disconnect the target.
        set tag ""
        set slot 0
        for {set i 0} {$i < 1000} {incr i} {
            set s [R 1 CLUSTER KEYSLOT "{$i}"]
            if {$s >= 8192 && $s < 16383} {
                set tag "{$i}"
                set slot $s
                break
            }
        }
        assert {$tag ne ""}
        R 1 debug populate 50 $tag 100
        R 1 config set rdb-key-save-delay 100000
        R 1 config set hz 1

        set loglines [count_log_lines -1]
        assert_match "OK" [R 1 CLUSTER MIGRATESLOTS SLOTSRANGE $slot $slot NODE $node0_id]
        set jobname [get_job_name 1 $slot]

        # Wait until snapshotting begins (triggered from serverCron, so the
        # next serverCron with hz=1 is ~1s away).
        wait_for_condition 500 20 {
            [dict get [get_migration_by_name 1 $jobname] state] eq "snapshotting"
        } else {
            fail "Migration did not enter snapshotting state"
        }

        set cycles_before [getInfoProperty [R 1 info stats] eventloop_cycles]

        # Cancel/disconnect the target during snapshotting.
        R 1 CLUSTER CANCELSLOTMIGRATIONS
        wait_for_log_messages -1 {"*Slot migration target dropped, killing fork child.*"} $loglines 200 20
        wait_for_log_messages -1 {"*Background SLOT MIGRATION transfer terminated by signal*"} $loglines 200 50

        set cycles_after [getInfoProperty [R 1 info stats] eventloop_cycles]
        set delta [expr {$cycles_after - $cycles_before}]

        # Restore config before asserting so subsequent tests stay clean.
        R 1 config set rdb-key-save-delay 0
        R 1 config set hz 10
        R 1 flushall

        # Without the fix, slotMigrationPipeReadHandler busy-spins in epoll_wait
        # until serverCron reaps the child (~1s), causing tens/hundreds of
        # thousands of event loop cycles.
        if {$delta >= 10000} {
            fail "Event loop busy-spun after slot migration target disconnect ($delta cycles)"
        }
    }
}
