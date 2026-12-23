# Durable Handover for Atomic Slot Migration tests (Phase 1: primary-only, appendfsync always).

proc durable_slot_ranges_contains_slot {slot_ranges slot} {
    set ranges [split $slot_ranges " "]
    foreach slot_range $ranges {
        lassign [split $slot_range -] start end
        if {$end eq ""} {set end $start}
        if {$slot >= $start && $slot <= $end} {
            return 1
        }
    }
    return 0
}

proc durable_is_slot_on_node {node_idx slot} {
    set target_id [R $node_idx CLUSTER MYID]
    set nodes [get_cluster_nodes $node_idx]
    foreach n $nodes {
        if {[dict get $n id] eq $target_id} {
            if {[durable_slot_ranges_contains_slot [dict get $n slots] $slot]} {
                return 1
            }
        }
    }
    return 0
}

proc durable_wait_for_slot {node_idx slot {maxtries 150}} {
    wait_for_condition $maxtries 100 {
        [durable_is_slot_on_node $node_idx $slot]
    } else {
        fail "Node $node_idx did not become owner of slot $slot (nodes: [get_cluster_nodes $node_idx])"
    }
}

proc durable_get_job {node_idx slot {op ""}} {
    set migrations [R $node_idx CLUSTER GETSLOTMIGRATIONS]
    foreach m $migrations {
        if {$op ne "" && [dict get $m operation] ne $op} continue
        if {[durable_slot_ranges_contains_slot [dict get $m slot_ranges] $slot]} {
            return $m
        }
    }
    return ""
}

proc durable_get_job_by_name {node_idx name} {
    set migrations [R $node_idx CLUSTER GETSLOTMIGRATIONS]
    foreach m $migrations {
        if {[dict get $m name] eq $name} {
            return $m
        }
    }
    return ""
}

proc durable_wait_slot_job_state {node_idx slot op state {maxtries 150}} {
    wait_for_condition $maxtries 100 {
        [durable_get_job $node_idx $slot $op] ne "" &&
        [dict get [durable_get_job $node_idx $slot $op] state] eq $state
    } else {
        set m [durable_get_job $node_idx $slot $op]
        fail "Slot $slot ($op) job on node $node_idx did not reach state $state (current: $m)"
    }
}

proc durable_wait_node_dead {node_idx {maxtries 100}} {
    wait_for_condition $maxtries 100 {
        [catch {R $node_idx PING}]
    } else {
        fail "Node $node_idx did not crash as expected"
    }
}

proc durable_kill_node {node_idx} {
    set srv [lindex $::servers end-$node_idx]
    kill_server $srv
    dict unset srv "client"
    lset ::servers end-$node_idx $srv
}

proc durable_restart_node {node_idx} {
    restart_server [expr {-1 * $node_idx}] true false
}

proc durable_find_slot_owner {num_nodes slot} {
    for {set i 0} {$i < $num_nodes} {incr i} {
        if {[cluster_has_flag [get_myself $i] master] && [durable_is_slot_on_node $i $slot]} {
            return $i
        }
    }
    fail "Could not find primary owning slot $slot"
}

proc durable_find_replica_of {num_nodes primary_idx} {
    set pid [R $primary_idx CLUSTER MYID]
    for {set i 0} {$i < $num_nodes} {incr i} {
        if {$i == $primary_idx} continue
        if {[cluster_node_is_replica_of $i [R $i CLUSTER MYID] $pid]} {
            return $i
        }
    }
    fail "Could not find replica of primary $primary_idx ($pid)"
}

proc durable_node_config_epoch {node_idx} {
    return [dict get [get_myself $node_idx] config_epoch]
}

proc durable_count_log_matches {node_idx pattern} {
    set log_file [dict get [lindex $::servers end-$node_idx] stdout]
    set fp [open $log_file r]
    set data [read $fp]
    close $fp
    set count 0
    set pos 0
    while {[set idx [string first $pattern $data $pos]] != -1} {
        incr count
        set pos [expr {$idx + [string length $pattern]}]
    }
    return $count
}

proc durable_read_all_incr_aof {node_idx} {
    set dir [lindex [R $node_idx CONFIG GET dir] 1]
    set incr_files [lsort [glob -nocomplain [file join $dir "appendonlydir" "*.incr.aof"]]]
    set all ""
    foreach f $incr_files {
        set fp [open $f r]
        fconfigure $fp -translation binary
        append all [read $fp]
        close $fp
    }
    return $all
}

proc durable_populate_slot {node_idx slot count prefix} {
    set tag [key_tag_for_slot $slot]
    for {set i 0} {$i < $count} {incr i} {
        R $node_idx SET "${prefix}:{${tag}}:$i" "val-$slot-$i"
    }
    return $tag
}

proc durable_verify_slot_keys {node_idx slot count prefix tag} {
    assert_equal $count [R $node_idx CLUSTER COUNTKEYSINSLOT $slot]
    for {set i 0} {$i < $count} {incr i} {
        assert_equal "val-$slot-$i" [R $node_idx GET "${prefix}:{${tag}}:$i"]
    }
}

proc durable_assert_single_owner {num_nodes slot expected_owner_idx} {
    set expected_id [R $expected_owner_idx CLUSTER MYID]
    for {set i 0} {$i < $num_nodes} {incr i} {
        set owners 0
        set found_expected 0
        foreach n [get_cluster_nodes $i] {
            if {[durable_slot_ranges_contains_slot [dict get $n slots] $slot]} {
                incr owners
                if {[dict get $n id] eq $expected_id} {
                    set found_expected 1
                }
            }
        }
        if {$owners != 1 || $found_expected != 1} {
            fail "Node $i disagrees on owner of slot $slot (expected $expected_owner_idx=$expected_id, owners=$owners, found_expected=$found_expected): [R $i CLUSTER NODES]"
        }
    }
}

proc key_tag_for_slot {slot} {
    if {[info exists ::durable_slot_tags($slot)]} {
        return $::durable_slot_tags($slot)
    }
    for {set i 0} {$i < 300000} {incr i} {
        set tag "t$i"
        if {[R 0 CLUSTER KEYSLOT "{$tag}"] == $slot} {
            set ::durable_slot_tags($slot) $tag
            return $tag
        }
    }
    fail "Could not find hash tag for slot $slot"
}

# ---------------------------------------------------------------------------
# 1. Mode "no" legacy ASM, preconditions, happy path PREPARE->FINISH AOF,
#    observability, and client postpone / -TRYAGAIN fencing
# ---------------------------------------------------------------------------
start_cluster 3 0 {tags {external:skip cluster durable_handover} overrides {
    appendonly yes
    appendfsync always
    no-appendfsync-on-rewrite no
    aof-use-rdb-preamble yes
    cluster-node-timeout 2000
    cluster-slot-migration-durable-handover yes
    enable-debug-command yes
}} {
    test "Mode no: pure legacy ASM skips PREPARE records (even under appendfsync no)" {
        config_set_all_nodes cluster-slot-migration-durable-handover no
        config_set_all_nodes appendfsync no
        set tag [durable_populate_slot 0 3 30 "legacyno"]
        set target_id [R 1 CLUSTER MYID]

        # Arming durable-only hold must have zero effect in mode "no".
        R 1 DEBUG SLOTMIGRATION HOLD-AT BEFORE_TARGET_PREPARE
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 3 3 NODE $target_id]
        durable_wait_for_slot 1 3
        wait_for_cluster_propagation
        R 1 DEBUG SLOTMIGRATION HOLD-AT NONE

        durable_verify_slot_keys 1 3 30 "legacyno" $tag
        assert_equal 0 [R 0 CLUSTER COUNTKEYSINSLOT 3]
        assert_equal "no" [dict get [durable_get_job 0 3 EXPORT] durable_handover]
        assert_equal "no" [dict get [durable_get_job 1 3 IMPORT] durable_handover]

        foreach n {0 1} {
            set aof [durable_read_all_incr_aof $n]
            assert_equal -1 [string first "PREPARE" $aof]
        }

        config_set_all_nodes appendfsync always
        config_set_all_nodes cluster-slot-migration-durable-handover yes
    }

    test "Preconditions validation and mixed-mode rejection" {
        set target_id [R 1 CLUSTER MYID]

        # Reject appendonly no on source.
        R 0 CONFIG SET appendonly no
        assert_error "*appendonly yes*" {R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 5 5 NODE $target_id}
        R 0 CONFIG SET appendonly yes
        wait_for_condition 100 100 {
            [status [Rn 0] aof_enabled] == 1 &&
            [status [Rn 0] aof_rewrite_in_progress] == 0 &&
            [status [Rn 0] aof_rewrite_scheduled] == 0 &&
            [status [Rn 0] aof_current_size] > 0
        } else {
            fail "AOF did not re-enable on node 0"
        }

        # Reject appendfsync everysec and no on source.
        R 0 CONFIG SET appendfsync everysec
        assert_error "*appendfsync always*" {R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 5 5 NODE $target_id}
        R 0 CONFIG SET appendfsync no
        assert_error "*appendfsync always*" {R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 5 5 NODE $target_id}
        R 0 CONFIG SET appendfsync always

        # Reject no-appendfsync-on-rewrite yes on source.
        R 0 CONFIG SET no-appendfsync-on-rewrite yes
        assert_error "*no-appendfsync-on-rewrite no*" {R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 5 5 NODE $target_id}
        R 0 CONFIG SET no-appendfsync-on-rewrite no

        # Mixed mode: source yes, target no -> ESTABLISH fails cleanly.
        R 1 CONFIG SET cluster-slot-migration-durable-handover no
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 5 5 NODE $target_id]
        durable_wait_slot_job_state 0 5 EXPORT failed
        assert_match "*disabled on target*" [dict get [durable_get_job 0 5 EXPORT] message]
        R 1 CONFIG SET cluster-slot-migration-durable-handover yes

        # Mixed mode: source no, target yes -> ESTABLISH fails cleanly.
        R 0 CONFIG SET cluster-slot-migration-durable-handover no
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 6 6 NODE $target_id]
        durable_wait_slot_job_state 0 6 EXPORT failed
        assert_match "*did not request durable handover*" [dict get [durable_get_job 0 6 EXPORT] message]
        R 0 CONFIG SET cluster-slot-migration-durable-handover yes

        # Target precondition failure (appendfsync everysec on target) -> ESTABLISH fails cleanly.
        R 1 CONFIG SET appendfsync everysec
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 7 7 NODE $target_id]
        durable_wait_slot_job_state 0 7 EXPORT failed
        assert_match "*appendfsync always*" [dict get [durable_get_job 0 7 EXPORT] message]
        R 1 CONFIG SET appendfsync always
    }

    test "Happy path writes explicit PREPARE -> FINISH AOF and updates observability" {
        set tag [durable_populate_slot 0 10 35 "happy10"]
        set target_id [R 1 CLUSTER MYID]

        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 10 10 NODE $target_id]
        durable_wait_for_slot 1 10
        durable_wait_slot_job_state 0 10 EXPORT success
        durable_wait_slot_job_state 1 10 IMPORT success
        wait_for_cluster_propagation

        durable_verify_slot_keys 1 10 35 "happy10" $tag
        assert_equal 0 [R 0 CLUSTER COUNTKEYSINSLOT 10]
        durable_assert_single_owner 3 10 1

        # Verify GETSLOTMIGRATIONS fields (no waiting_on_replicas).
        set sjob [durable_get_job 0 10 EXPORT]
        set tjob [durable_get_job 1 10 IMPORT]
        set job_name [dict get $sjob name]
        assert_equal "yes" [dict get $sjob durable_handover]
        assert_equal "yes" [dict get $tjob durable_handover]
        assert {[dict get $sjob prepared_since] > 0}
        assert {[dict get $tjob prepared_since] > 0}
        assert {![dict exists $sjob waiting_on_replicas]}
        assert {![dict exists $tjob waiting_on_replicas]}

        # Verify Target AOF contains PREPARE -> FINISH success (no COMMIT) in exact order.
        set taof [durable_read_all_incr_aof 1]
        set t_prep [string first "PREPARE" $taof]
        set t_fin [string first "FINISH" $taof $t_prep]
        assert {$t_prep != -1 && $t_fin > $t_prep}
        assert {[string first $job_name $taof $t_prep] != -1}
        assert_equal -1 [string first "COMMIT" $taof]

        # Verify Source AOF contains PREPARE (ROLE SOURCE) -> FINISH success in exact order.
        set saof [durable_read_all_incr_aof 0]
        set s_prep [string first "PREPARE" $saof]
        set s_fin [string first "FINISH" $saof $s_prep]
        assert {$s_prep != -1 && $s_fin > $s_prep}
        assert_equal -1 [string first "CLAIMEPOCH" $saof]

        # INFO cluster counters return to 0 after completion.
        assert_equal 0 [status [Rn 0] cluster_slot_migrations_source_prepared]
        assert_equal 0 [status [Rn 1] cluster_slot_migrations_target_prepared]
    }

    test "Source PREPARE fences moving slot (postpone -> -MOVED, then -TRYAGAIN) while unrelated slots stay live" {
        set tag_move [durable_populate_slot 0 12 20 "fence12"]
        set tag_stay [durable_populate_slot 0 13 5 "stay13"]
        set target_id [R 1 CLUSTER MYID]

        R 0 DEBUG SLOTMIGRATION HOLD-AT AFTER_PREPARE_BEFORE_GRANT
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 12 12 NODE $target_id]
        durable_wait_slot_job_state 0 12 EXPORT prepared
        durable_wait_slot_job_state 1 12 IMPORT prepared

        # INFO cluster reflects 1 prepared on S and 1 prepared on T.
        assert_equal 1 [status [Rn 0] cluster_slot_migrations_source_prepared]
        assert_equal 1 [status [Rn 1] cluster_slot_migrations_target_prepared]

        # Unrelated slot 13 on S remains readable and writable.
        assert_equal OK [R 0 SET "live:{${tag_stay}}:k" "v"]
        assert_equal "v" [R 0 GET "live:{${tag_stay}}:k"]

        # Wait past postpone_deadline -> reads and writes on moving slot 12 return -TRYAGAIN.
        wait_for_condition 100 100 {
            [catch {R 0 GET "fence12:{${tag_move}}:0"} err] && [string match "*TRYAGAIN*" $err]
        } else {
            fail "Expected -TRYAGAIN on moving slot 12 past postpone_deadline"
        }
        assert_error "*TRYAGAIN*" {R 0 SET "fence12:{${tag_move}}:new" "x"}

        # Release hold -> handover completes cleanly.
        R 0 DEBUG SLOTMIGRATION HOLD-AT NONE
        durable_wait_for_slot 1 12
        durable_wait_slot_job_state 0 12 EXPORT success
        durable_wait_slot_job_state 1 12 IMPORT success
        wait_for_cluster_propagation

        durable_verify_slot_keys 1 12 20 "fence12" $tag_move
        assert_equal 0 [R 0 CLUSTER COUNTKEYSINSLOT 12]
        assert_equal 0 [status [Rn 0] cluster_slot_migrations_source_prepared]
        assert_equal 0 [status [Rn 1] cluster_slot_migrations_target_prepared]
    }
}

# ---------------------------------------------------------------------------
# 2. Core crash recovery matrix (all 6 rows of Design Doc Section 3)
# ---------------------------------------------------------------------------
start_cluster 3 0 {tags {external:skip cluster durable_handover} overrides {
    appendonly yes
    appendfsync always
    no-appendfsync-on-rewrite no
    aof-use-rdb-preamble yes
    cluster-node-timeout 2000
    cluster-slot-migration-durable-handover yes
    enable-debug-command yes
}} {
    test "Crash before Source PREPARE (after Target PREPARE): T cleans up via RESOLVE UNKNOWN" {
        set tag [durable_populate_slot 0 20 25 "crashpre20"]
        set target_id [R 1 CLUSTER MYID]

        R 0 DEBUG SLOTMIGRATION HOLD-AT BEFORE_SOURCE_PREPARE
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 20 20 NODE $target_id]
        durable_wait_slot_job_state 1 20 IMPORT prepared

        # Kill and restart S before Source PREPARE is written.
        durable_restart_node 0
        wait_for_cluster_state ok

        # T queries S via RESOLVE -> S replies UNKNOWN -> T fsyncs FINISH failed & deletes hidden keys.
        durable_wait_slot_job_state 1 20 IMPORT failed
        assert_equal 0 [R 1 CLUSTER COUNTKEYSINSLOT 20]
        durable_verify_slot_keys 0 20 25 "crashpre20" $tag
        durable_assert_single_owner 3 20 0
    }

    test "Pre-PREPARE FAILOVER-REJECTED fast-path and T crash after FINISH failed before delete" {
        set tag [durable_populate_slot 0 21 20 "abort21"]
        set target_id [R 1 CLUSTER MYID]

        # Hold S at BEFORE_SOURCE_PREPARE, arm crash on T after FINISH failed before delete.
        R 0 DEBUG SLOTMIGRATION HOLD-AT BEFORE_SOURCE_PREPARE
        R 1 DEBUG SLOTMIGRATION CRASH-AT AFTER_TARGET_ABORT_FINISH_BEFORE_DELETE
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 21 21 NODE $target_id]
        durable_wait_slot_job_state 1 21 IMPORT prepared

        # Cause S precondition failure before Source PREPARE -> S sends FAILOVER-REJECTED.
        R 0 CONFIG SET appendfsync everysec
        R 0 DEBUG SLOTMIGRATION HOLD-AT NONE
        durable_wait_slot_job_state 0 21 EXPORT failed

        # T receives FAILOVER-REJECTED, fsyncs FINISH failed, and crashes before deleting keys.
        durable_wait_node_dead 1
        R 0 CONFIG SET appendfsync always

        # Restart T: FINISH failed closes job and verifyClusterConfigWithData() purges unowned keys.
        durable_restart_node 1
        wait_for_cluster_state ok
        assert_equal 0 [R 1 CLUSTER COUNTKEYSINSLOT 21]
        durable_verify_slot_keys 0 21 20 "abort21" $tag
        durable_assert_single_owner 3 21 0
    }

    test "Failed import receipt in AOF does not purge keys of a later prepared import on the same slot" {
        set tag_a [durable_populate_slot 0 31 15 "jobA31"]
        set target_id [R 1 CLUSTER MYID]

        # Job A reaches Target PREPARE, then S rejects failover before Source PREPARE ->
        # T fsyncs FINISH failed and deletes Job A's hidden keys, leaving Job A's closed
        # FINISH failed receipt in T's incremental AOF.
        R 0 DEBUG SLOTMIGRATION HOLD-AT BEFORE_SOURCE_PREPARE
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 31 31 NODE $target_id]
        durable_wait_slot_job_state 1 31 IMPORT prepared
        set job_a_name [dict get [durable_get_job 1 31 IMPORT] name]

        R 0 CONFIG SET appendfsync everysec
        R 0 DEBUG SLOTMIGRATION HOLD-AT NONE
        durable_wait_slot_job_state 0 31 EXPORT failed
        durable_wait_slot_job_state 1 31 IMPORT failed
        R 0 CONFIG SET appendfsync always
        assert_equal 0 [R 1 CLUSTER COUNTKEYSINSLOT 31]

        # Add more keys on S and start Job B on the same slot 31 without BGREWRITEAOF,
        # so both Job A's FINISH failed and Job B's open Target PREPARE sit in T's AOF.
        set tag_b [durable_populate_slot 0 31 20 "jobB31"]
        R 0 DEBUG SLOTMIGRATION HOLD-AT AFTER_PREPARE_BEFORE_GRANT
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 31 31 NODE $target_id]
        durable_wait_slot_job_state 0 31 EXPORT prepared
        durable_wait_slot_job_state 1 31 IMPORT prepared
        set job_b_name [dict get [durable_get_job 1 31 IMPORT] name]
        assert {$job_a_name ne $job_b_name}

        set aof_t [durable_read_all_incr_aof 1]
        assert {[string first $job_a_name $aof_t] != -1}
        assert {[string first $job_b_name $aof_t] != -1}

        # Crash and restart T: startup replays Job A (FINISH failed) + Job B (open Target
        # PREPARE). Job A's closed receipt must NOT purge Job B's hidden keys.
        durable_kill_node 1
        durable_restart_node 1
        durable_wait_slot_job_state 1 31 IMPORT recovering-prepared

        # Release S -> Job B resolves PREPARED from S and commits with all 35 keys intact.
        R 0 DEBUG SLOTMIGRATION HOLD-AT NONE
        durable_wait_for_slot 1 31
        durable_wait_slot_job_state 0 31 EXPORT success
        durable_wait_slot_job_state 1 31 IMPORT success
        wait_for_cluster_propagation
        wait_for_cluster_state ok

        assert_equal 35 [R 1 CLUSTER COUNTKEYSINSLOT 31]
        for {set i 0} {$i < 15} {incr i} {
            assert_equal "val-31-$i" [R 1 GET "jobA31:{${tag_a}}:$i"]
        }
        for {set i 0} {$i < 20} {incr i} {
            assert_equal "val-31-$i" [R 1 GET "jobB31:{${tag_b}}:$i"]
        }
        assert_equal 0 [R 0 CLUSTER COUNTKEYSINSLOT 31]
        durable_assert_single_owner 3 31 1
    }

    test "Crash after Source PREPARE before nodes.conf sync (both S and T crash): resumes via RESOLVE without re-copy" {
        set tag [durable_populate_slot 0 22 30 "crashmid22"]
        set target_id [R 1 CLUSTER MYID]

        R 0 DEBUG SLOTMIGRATION HOLD-AT AFTER_PREPARE_BEFORE_GRANT
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 22 22 NODE $target_id]
        durable_wait_slot_job_state 0 22 EXPORT prepared
        durable_wait_slot_job_state 1 22 IMPORT prepared

        # Crash and restart BOTH S and T while both hold open PREPARE receipts.
        durable_kill_node 0
        durable_kill_node 1
        durable_restart_node 0
        durable_restart_node 1

        # T boots into recovering-prepared, probes S, receives PREPARED, syncs nodes.conf -> FINISH.
        durable_wait_for_slot 1 22
        durable_wait_slot_job_state 0 22 EXPORT success
        durable_wait_slot_job_state 1 22 IMPORT success
        wait_for_cluster_propagation
        wait_for_cluster_state ok

        durable_verify_slot_keys 1 22 30 "crashmid22" $tag
        assert_equal 0 [R 0 CLUSTER COUNTKEYSINSLOT 22]
        durable_assert_single_owner 3 22 1
    }

    test "T crashes after FAILOVER-GRANTED before nodes.conf: recovers via RESOLVE PREPARED without re-copy" {
        set tag [durable_populate_slot 0 23 30 "takeover23"]
        set target_id [R 1 CLUSTER MYID]

        R 1 DEBUG SLOTMIGRATION CRASH-AT AFTER_TARGET_PREPARE_BEFORE_TAKEOVER
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 23 23 NODE $target_id]
        durable_wait_node_dead 1

        # S stays forward-only in prepared; T restarts with open Target PREPARE,
        # probes S via RESOLVE -> gets PREPARED -> syncs nodes.conf -> FINISH success.
        durable_wait_slot_job_state 0 23 EXPORT prepared
        durable_restart_node 1

        durable_wait_for_slot 1 23
        durable_wait_slot_job_state 1 23 IMPORT success
        durable_wait_slot_job_state 0 23 EXPORT success
        wait_for_cluster_propagation
        wait_for_cluster_state ok

        durable_verify_slot_keys 1 23 30 "takeover23" $tag
        assert_equal 0 [R 0 CLUSTER COUNTKEYSINSLOT 23]
        durable_assert_single_owner 3 23 1
    }

    test "T crashes after nodes.conf before FINISH success: finishes even while S is down without extra epoch bump" {
        set tag [durable_populate_slot 0 24 25 "tnc24"]
        set target_id [R 1 CLUSTER MYID]
        set t_dir [lindex [R 1 CONFIG GET dir] 1]
        set t_conf_name [lindex [R 1 CONFIG GET cluster-config-file] 1]

        R 1 DEBUG SLOTMIGRATION CRASH-AT AFTER_NODES_CONF_BEFORE_FINISH
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 24 24 NODE $target_id]
        durable_wait_node_dead 1

        # Read T's persisted epoch from nodes.conf before restart.
        set fp [open [file join $t_dir $t_conf_name] r]
        set conf_data [read $fp]
        close $fp
        set saved_epoch 0
        foreach line [split [string trim $conf_data] "\n"] {
            set fields [split $line " "]
            if {[lindex $fields 0] eq $target_id} {
                set saved_epoch [lindex $fields 6]
                break
            }
        }
        assert {$saved_epoch > 0}

        # Kill S BEFORE restarting T, proving T finishes from nodes.conf + open Target PREPARE without talking to S.
        durable_kill_node 0
        durable_restart_node 1
        durable_wait_for_slot 1 24
        durable_wait_slot_job_state 1 24 IMPORT success
        assert_equal $saved_epoch [durable_node_config_epoch 1]

        assert_equal OK [R 1 CONFIG SET cluster-require-full-coverage no]
        wait_for_condition 100 100 {
            [CI 1 cluster_state] eq "ok"
        } else {
            fail "Node 1 did not reach cluster_state ok with node 2 while S is down"
        }
        durable_verify_slot_keys 1 24 25 "tnc24" $tag
        assert_equal OK [R 1 CONFIG SET cluster-require-full-coverage yes]

        # Restart S -> S sees T owns slot 24 and finishes cleanup.
        durable_restart_node 0
        durable_wait_slot_job_state 0 24 EXPORT success
        wait_for_cluster_propagation
        wait_for_cluster_state ok
        assert_equal 0 [R 0 CLUSTER COUNTKEYSINSLOT 24]
        durable_assert_single_owner 3 24 1
    }

    test "T crashes after FINISH success before PONG leaves: restarts serving and S cleans up" {
        set tag [durable_populate_slot 0 25 25 "pong25"]
        set target_id [R 1 CLUSTER MYID]

        R 1 DEBUG SLOTMIGRATION CRASH-AT AFTER_FINISH_FSYNC_BEFORE_PONG
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 25 25 NODE $target_id]
        durable_wait_node_dead 1

        durable_restart_node 1
        durable_wait_for_slot 1 25
        durable_wait_slot_job_state 0 25 EXPORT success
        wait_for_cluster_propagation
        wait_for_cluster_state ok

        durable_verify_slot_keys 1 25 25 "pong25" $tag
        assert_equal 0 [R 0 CLUSTER COUNTKEYSINSLOT 25]
        durable_assert_single_owner 3 25 1
    }

    test "S crashes during cleanup (after nodes.conf, before FINISH success): resumes and deletes old keys" {
        set tag [durable_populate_slot 0 26 25 "snc26"]
        set target_id [R 1 CLUSTER MYID]

        R 0 DEBUG SLOTMIGRATION CRASH-AT AFTER_NODES_CONF_BEFORE_FINISH
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 26 26 NODE $target_id]
        durable_wait_node_dead 0
        durable_wait_for_slot 1 26

        durable_restart_node 0
        durable_wait_slot_job_state 0 26 EXPORT success
        wait_for_cluster_propagation
        wait_for_cluster_state ok

        durable_verify_slot_keys 1 26 25 "snc26" $tag
        assert_equal 0 [R 0 CLUSTER COUNTKEYSINSLOT 26]
        durable_assert_single_owner 3 26 1
    }

    test "RDB v82 BGREWRITEAOF preserves Target PREPARE (240) & Source PREPARE (241) and passes valkey-check-rdb" {
        set tag [durable_populate_slot 0 27 25 "rdbv82"]
        set target_id [R 1 CLUSTER MYID]

        R 0 DEBUG SLOTMIGRATION HOLD-AT AFTER_PREPARE_BEFORE_GRANT
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 27 27 NODE $target_id]
        durable_wait_slot_job_state 0 27 EXPORT prepared
        durable_wait_slot_job_state 1 27 IMPORT prepared

        assert_match "*Background append only file rewriting*" [R 0 BGREWRITEAOF]
        assert_match "*Background append only file rewriting*" [R 1 BGREWRITEAOF]
        wait_for_condition 100 100 {
            [status [Rn 0] aof_rewrite_in_progress] == 0 &&
            [status [Rn 0] aof_rewrite_scheduled] == 0 &&
            [status [Rn 1] aof_rewrite_in_progress] == 0 &&
            [status [Rn 1] aof_rewrite_scheduled] == 0
        } else {
            fail "BGREWRITEAOF did not finish"
        }

        foreach idx {0 1} {
            set dir [lindex [R $idx CONFIG GET dir] 1]
            set base_files [glob -nocomplain [file join $dir "appendonlydir" "*.base.rdb"]]
            assert {[llength $base_files] > 0}
            foreach bf $base_files {
                set out [exec $::VALKEY_CHECK_RDB_BIN $bf]
                assert_match "*Checksum OK*" $out
            }
        }

        durable_restart_node 0
        durable_restart_node 1
        durable_wait_for_slot 1 27
        durable_wait_slot_job_state 0 27 EXPORT success
        durable_wait_slot_job_state 1 27 IMPORT success
        wait_for_cluster_propagation
        wait_for_cluster_state ok

        durable_verify_slot_keys 1 27 25 "rdbv82" $tag
        assert_equal 0 [R 0 CLUSTER COUNTKEYSINSLOT 27]
        durable_assert_single_owner 3 27 1
    }

    test "Pure-RESP BGREWRITEAOF (aof-use-rdb-preamble no) preserves Target & Source PREPARE across restart" {
        config_set_all_nodes aof-use-rdb-preamble no
        set tag [durable_populate_slot 0 29 25 "respaof29"]
        set target_id [R 1 CLUSTER MYID]

        R 0 DEBUG SLOTMIGRATION HOLD-AT AFTER_PREPARE_BEFORE_GRANT
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 29 29 NODE $target_id]
        durable_wait_slot_job_state 0 29 EXPORT prepared
        durable_wait_slot_job_state 1 29 IMPORT prepared

        assert_match "*Background append only file rewriting*" [R 0 BGREWRITEAOF]
        assert_match "*Background append only file rewriting*" [R 1 BGREWRITEAOF]
        wait_for_condition 100 100 {
            [status [Rn 0] aof_rewrite_in_progress] == 0 &&
            [status [Rn 0] aof_rewrite_scheduled] == 0 &&
            [status [Rn 1] aof_rewrite_in_progress] == 0 &&
            [status [Rn 1] aof_rewrite_scheduled] == 0
        } else {
            fail "Pure-RESP BGREWRITEAOF did not finish"
        }

        # Verify rewritten pure-RESP base.aof files contain CLUSTER SYNCSLOTS PREPARE.
        foreach {idx role} {0 SOURCE 1 TARGET} {
            set dir [lindex [R $idx CONFIG GET dir] 1]
            set base_files [lsort [glob -nocomplain [file join $dir "appendonlydir" "*.base.aof"]]]
            assert {[llength $base_files] > 0}
            set fp [open [lindex $base_files end] r]
            fconfigure $fp -translation binary
            set base_data [read $fp]
            close $fp
            assert {[string first "PREPARE" $base_data] != -1}
            assert {[string first $role $base_data] != -1}
        }

        durable_kill_node 0
        durable_kill_node 1
        durable_restart_node 0
        durable_restart_node 1
        durable_wait_for_slot 1 29
        durable_wait_slot_job_state 0 29 EXPORT success
        durable_wait_slot_job_state 1 29 IMPORT success
        wait_for_cluster_propagation
        wait_for_cluster_state ok

        durable_verify_slot_keys 1 29 25 "respaof29" $tag
        assert_equal 0 [R 0 CLUSTER COUNTKEYSINSLOT 29]
        durable_assert_single_owner 3 29 1
        config_set_all_nodes aof-use-rdb-preamble yes
    }

    test "Double migration S -> T -> U and DEBUG LOADAOF / restart on T never reclaims moved slot" {
        set tag [durable_populate_slot 0 28 20 "dbl28"]
        set id1 [R 1 CLUSTER MYID]
        set id2 [R 2 CLUSTER MYID]

        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 28 28 NODE $id1]
        durable_wait_for_slot 1 28
        durable_wait_slot_job_state 0 28 EXPORT success
        durable_wait_slot_job_state 1 28 IMPORT success
        wait_for_cluster_propagation

        assert_equal OK [R 1 CLUSTER MIGRATESLOTS SLOTSRANGE 28 28 NODE $id2]
        durable_wait_for_slot 2 28
        durable_wait_slot_job_state 1 28 EXPORT success
        durable_wait_slot_job_state 2 28 IMPORT success
        wait_for_cluster_propagation

        # Replay T's AOF (which contains S->T Target PREPARE + FINISH success and T->U Source PREPARE + FINISH).
        assert_equal OK [R 1 DEBUG LOADAOF]
        durable_restart_node 1
        wait_for_cluster_propagation
        wait_for_cluster_state ok

        durable_verify_slot_keys 2 28 20 "dbl28" $tag
        assert_equal 0 [R 0 CLUSTER COUNTKEYSINSLOT 28]
        assert_equal 0 [R 1 CLUSTER COUNTKEYSINSLOT 28]
        durable_assert_single_owner 3 28 2
    }

    test "Concurrent X <-> Y swap completes cleanly without deadlock" {
        set slot_x 30
        set slot_y 6000
        assert_equal 1 [durable_is_slot_on_node 0 $slot_x]
        assert_equal 1 [durable_is_slot_on_node 1 $slot_y]

        set tag_x [durable_populate_slot 0 $slot_x 25 "swapx"]
        set tag_y [durable_populate_slot 1 $slot_y 25 "swapy"]
        set id0 [R 0 CLUSTER MYID]
        set id1 [R 1 CLUSTER MYID]

        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE $slot_x $slot_x NODE $id1]
        assert_equal OK [R 1 CLUSTER MIGRATESLOTS SLOTSRANGE $slot_y $slot_y NODE $id0]

        durable_wait_for_slot 1 $slot_x
        durable_wait_for_slot 0 $slot_y
        durable_wait_slot_job_state 0 $slot_x EXPORT success
        durable_wait_slot_job_state 1 $slot_x IMPORT success
        durable_wait_slot_job_state 1 $slot_y EXPORT success
        durable_wait_slot_job_state 0 $slot_y IMPORT success
        wait_for_cluster_propagation

        durable_verify_slot_keys 1 $slot_x 25 "swapx" $tag_x
        durable_verify_slot_keys 0 $slot_y 25 "swapy" $tag_y
        assert_equal 0 [R 0 CLUSTER COUNTKEYSINSLOT $slot_x]
        assert_equal 0 [R 1 CLUSTER COUNTKEYSINSLOT $slot_y]
    }
}

# ---------------------------------------------------------------------------
# 3. Guardrails, pause deferral, manual repair, and CLUSTER RESET HARD
# ---------------------------------------------------------------------------
start_cluster 3 0 {tags {external:skip cluster durable_handover} overrides {
    appendonly yes
    appendfsync always
    no-appendfsync-on-rewrite no
    aof-use-rdb-preamble yes
    cluster-node-timeout 2000
    cluster-slot-migration-durable-handover yes
    enable-debug-command yes
}} {
    test "Blocked admin and config commands while durable handover is open" {
        set tag [durable_populate_slot 0 40 15 "blk40"]
        set id1 [R 1 CLUSTER MYID]
        set id2 [R 2 CLUSTER MYID]

        R 0 DEBUG SLOTMIGRATION HOLD-AT AFTER_PREPARE_BEFORE_GRANT
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 40 40 NODE $id1]
        durable_wait_slot_job_state 0 40 EXPORT prepared
        durable_wait_slot_job_state 1 40 IMPORT prepared

        # Verify all blocked admin & config commands on open primary S and T.
        foreach n {0 1} {
            assert_error "*TRYAGAIN*" {R $n FLUSHDB}
            assert_error "*TRYAGAIN*" {R $n FLUSHALL}
            assert_error "*FLUSHSLOTS*" {R $n CLUSTER FLUSHSLOTS}
            assert_error "*RESET SOFT*" {R $n CLUSTER RESET SOFT}
            assert_match "STILL *" [R $n CLUSTER BUMPEPOCH]
            assert_error "*Slot*" {R $n CLUSTER SETSLOT 40 NODE $id2}
            assert_error "*durable slot migration handover*" {R $n CLUSTER DELSLOTS 40}
            assert_error "*appendonly*" {R $n CONFIG SET appendonly no}
            assert_error "*appendfsync*" {R $n CONFIG SET appendfsync everysec}
            assert_error "*appendfsync*" {R $n CONFIG SET appendfsync no}
            assert_error "*no-appendfsync-on-rewrite*" {R $n CONFIG SET no-appendfsync-on-rewrite yes}
            assert_equal OK [R $n CONFIG SET aof-use-rdb-preamble no]
            assert_equal OK [R $n CONFIG SET aof-use-rdb-preamble yes]
            assert_error "*CANCELSLOTMIGRATIONS*" {R $n CLUSTER CANCELSLOTMIGRATIONS}
        }
        assert_error "*TRYAGAIN*" {R 0 MIGRATE 127.0.0.1 [srv -2 port] "blk40:{${tag}}:0" 0 1000}

        # Release hold -> handover finishes cleanly and commands work again.
        R 0 DEBUG SLOTMIGRATION HOLD-AT NONE
        durable_wait_for_slot 1 40
        durable_wait_slot_job_state 0 40 EXPORT success
        durable_wait_slot_job_state 1 40 IMPORT success
        wait_for_cluster_propagation
        durable_verify_slot_keys 1 40 15 "blk40" $tag
    }

    test "External CLIENT PAUSE WRITE defers Target takeover and FINISH without crashing" {
        set tag [durable_populate_slot 0 41 20 "pause41"]
        set id1 [R 1 CLUSTER MYID]

        R 0 DEBUG SLOTMIGRATION HOLD-AT AFTER_PREPARE_BEFORE_GRANT
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 41 41 NODE $id1]
        durable_wait_slot_job_state 0 41 EXPORT prepared
        durable_wait_slot_job_state 1 41 IMPORT prepared

        # Pause T with CLIENT PAUSE WRITE while releasing S's hold.
        assert_equal OK [R 1 CLIENT PAUSE 1200 WRITE]
        R 0 DEBUG SLOTMIGRATION HOLD-AT NONE

        # Handover completes cleanly once pause lifts without crashing or losing keys.
        durable_wait_for_slot 1 41
        durable_wait_slot_job_state 1 41 IMPORT success
        durable_wait_slot_job_state 0 41 EXPORT success
        wait_for_cluster_propagation
        durable_verify_slot_keys 1 41 20 "pause41" $tag
        assert_equal 0 [R 0 CLUSTER COUNTKEYSINSLOT 41]
    }

    test "Manual AOF repair unsticks open Source PREPARE and CLUSTER RESET HARD clears open handover" {
        # Flush node 1 so it has no pre-existing keys, then migrate empty slot 43 to test CLUSTER RESET HARD.
        assert_equal OK [R 1 FLUSHALL]
        set id1 [R 1 CLUSTER MYID]
        R 0 DEBUG SLOTMIGRATION HOLD-AT AFTER_PREPARE_BEFORE_GRANT
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 43 43 NODE $id1]
        durable_wait_slot_job_state 0 43 EXPORT prepared
        durable_wait_slot_job_state 1 43 IMPORT prepared
        set job_name [dict get [durable_get_job 0 43 EXPORT] name]

        # Also populate an unrelated key in slot 42 on S so we verify unrelated data survives repair.
        set tag42 [durable_populate_slot 0 42 5 "survive42"]

        # CLUSTER RESET HARD on empty primary T clears open durable handover cleanly.
        assert_equal OK [R 1 CLUSTER RESET HARD]
        assert_equal 0 [status [Rn 1] cluster_slot_migrations_target_prepared]

        # S stays forward-only in prepared (fencing slot 43 even when cluster-require-full-coverage is off).
        assert_equal 1 [status [Rn 0] cluster_slot_migrations_source_prepared]
        assert_equal OK [R 0 CONFIG SET cluster-require-full-coverage no]
        assert_equal OK [R 0 CONFIG SET cluster-allow-reads-when-down yes]
        set tag43 [key_tag_for_slot 43]
        wait_for_condition 100 100 {
            [catch {R 0 GET "repair43:{${tag43}}:0"} err] && [string match "*TRYAGAIN*" $err]
        } else {
            fail "S did not keep slot 43 fenced after T reset (last err: $err)"
        }

        # Stop S, append RESP FINISH failed to S's active incremental AOF, restart S.
        set dir0 [lindex [R 0 CONFIG GET dir] 1]
        set incr_files [lsort [glob [file join $dir0 "appendonlydir" "*.incr.aof"]]]
        set active_incr [lindex $incr_files end]
        durable_kill_node 0

        set fp [open $active_incr a]
        fconfigure $fp -translation binary
        puts -nonewline $fp "*7\r\n\$7\r\nCLUSTER\r\n\$9\r\nSYNCSLOTS\r\n\$6\r\nFINISH\r\n\$5\r\nSTATE\r\n\$6\r\nfailed\r\n\$4\r\nNAME\r\n\$40\r\n${job_name}\r\n"
        close $fp

        durable_restart_node 0
        # S boots unfenced and serves slot 43 again (and kept slot 42 intact).
        assert_equal 0 [status [Rn 0] cluster_slot_migrations_source_prepared]
        assert_equal OK [R 0 CONFIG SET cluster-require-full-coverage no]
        assert_equal OK [R 0 CONFIG SET cluster-allow-reads-when-down yes]
        assert_equal "" [R 0 GET "repair43:{${tag43}}:0"]
        durable_verify_slot_keys 0 42 5 "survive42" $tag42
    }
}

# ---------------------------------------------------------------------------
# 4. Full-shard drain with cluster-allow-replica-migration yes
# ---------------------------------------------------------------------------
start_cluster 3 0 {tags {external:skip cluster durable_handover} overrides {
    appendonly yes
    appendfsync always
    no-appendfsync-on-rewrite no
    aof-use-rdb-preamble yes
    cluster-node-timeout 2000
    cluster-allow-replica-migration yes
    cluster-slot-migration-durable-handover yes
    enable-debug-command yes
}} {
    test "Full-shard drain completes source cleanup before stepping down to replica" {
        set id1 [R 1 CLUSTER MYID]
        set my_slots [dict get [get_myself 0] slots]
        lassign [split [lindex $my_slots 0] -] s_start s_end
        assert {$s_start == 0 && $s_end >= 5460}

        set tag_first [durable_populate_slot 0 $s_start 15 "drain0"]
        set tag_last [durable_populate_slot 0 $s_end 15 "drainlast"]

        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE $s_start $s_end NODE $id1]
        durable_wait_for_slot 1 0
        durable_wait_for_slot 1 $s_end
        durable_wait_slot_job_state 1 0 IMPORT success

        wait_for_condition 150 100 {
            [cluster_has_flag [get_myself 0] slave] &&
            [dict get [get_myself 0] slaveof] eq $id1
        } else {
            fail "Drained source did not migrate to replica of target (myself: [get_myself 0])"
        }
        assert {[durable_count_log_matches 0 "Deferring replica migration"] >= 1}
        assert {[durable_count_log_matches 0 "state transition: committing -> success"] >= 1}

        wait_for_cluster_propagation
        durable_verify_slot_keys 1 0 15 "drain0" $tag_first
        durable_verify_slot_keys 1 $s_end 15 "drainlast" $tag_last
        wait_for_condition 100 100 {
            [R 1 DEBUG DIGEST] eq [R 0 DEBUG DIGEST]
        } else {
            fail "Target and drained-now-replica digests diverged"
        }
    }
}

# ---------------------------------------------------------------------------
# 5. Primary+Replica cluster: passive replication without replica waits,
#    replica AOF config freedom, and manual failover on stably PREPARED S & T
# ---------------------------------------------------------------------------
start_cluster 3 3 {tags {external:skip cluster durable_handover} overrides {
    appendonly yes
    appendfsync always
    no-appendfsync-on-rewrite no
    aof-use-rdb-preamble yes
    cluster-node-timeout 2000
    cluster-slot-migration-durable-handover yes
    enable-debug-command yes
}} {
    test "Replicas passively replicate PREPARE/FINISH without blocking primary and allow disabling AOF" {
        set s [durable_find_slot_owner 6 50]
        set t [durable_find_slot_owner 6 6000]
        set sr [durable_find_replica_of 6 $s]
        set tr [durable_find_replica_of 6 $t]
        set t_id [R $t CLUSTER MYID]

        # Replicas do NOT need appendonly yes in primary-only mode.
        assert_equal OK [R $sr CONFIG SET appendonly no]
        assert_equal OK [R $tr CONFIG SET appendonly no]

        set tag [durable_populate_slot $s 50 30 "repl50"]
        assert_equal OK [R $s CLUSTER MIGRATESLOTS SLOTSRANGE 50 50 NODE $t_id]
        durable_wait_for_slot $t 50
        durable_wait_slot_job_state $s 50 EXPORT success
        durable_wait_slot_job_state $t 50 IMPORT success
        wait_for_cluster_propagation

        durable_verify_slot_keys $t 50 30 "repl50" $tag
        assert_equal 0 [R $s CLUSTER COUNTKEYSINSLOT 50]
        durable_wait_slot_job_state $tr 50 IMPORT success
        durable_wait_slot_job_state $sr 50 EXPORT success

        wait_for_condition 100 100 {
            [R $t DEBUG DIGEST] eq [R $tr DEBUG DIGEST] &&
            [R $s DEBUG DIGEST] eq [R $sr DEBUG DIGEST]
        } else {
            fail "Replica digests diverged after primary-only durable handover"
        }
    }

    test "Manual CLUSTER FAILOVER allowed on stably PREPARED S and T, blocked in transitional COMMITTING" {
        set s [durable_find_slot_owner 6 55]
        set t [durable_find_slot_owner 6 6000]
        set sr [durable_find_replica_of 6 $s]
        set tr [durable_find_replica_of 6 $t]
        set t_id [R $t CLUSTER MYID]

        set tag [durable_populate_slot $s 55 20 "mf55"]
        R $s DEBUG SLOTMIGRATION HOLD-AT AFTER_PREPARE_BEFORE_GRANT
        assert_equal OK [R $s CLUSTER MIGRATESLOTS SLOTSRANGE 55 55 NODE $t_id]
        durable_wait_slot_job_state $s 55 EXPORT prepared
        durable_wait_slot_job_state $t 55 IMPORT prepared

        # Replica AOF config change allowed even while handover is open.
        assert_equal OK [R $sr CONFIG SET appendonly no]
        assert_equal OK [R $tr CONFIG SET appendonly no]
        assert_equal OK [R $sr CONFIG SET appendonly yes]
        assert_equal OK [R $tr CONFIG SET appendonly yes]
        wait_for_condition 100 100 {
            [status [Rn $sr] aof_enabled] == 1 &&
            [status [Rn $sr] aof_rewrite_in_progress] == 0 &&
            [status [Rn $sr] aof_rewrite_scheduled] == 0 &&
            [status [Rn $sr] aof_current_size] > 0 &&
            [status [Rn $tr] aof_enabled] == 1 &&
            [status [Rn $tr] aof_rewrite_in_progress] == 0 &&
            [status [Rn $tr] aof_rewrite_scheduled] == 0 &&
            [status [Rn $tr] aof_current_size] > 0
        } else {
            fail "AOF did not re-enable on replicas"
        }

        # Manual failover is allowed on stably PREPARED T -> T' promotes and completes via RESOLVE once S releases!
        assert_equal OK [R $tr CLUSTER FAILOVER]
        wait_for_condition 100 100 {
            [cluster_has_flag [get_myself $tr] master]
        } else {
            fail "Manual CLUSTER FAILOVER on stably Target PREPARED T did not complete"
        }

        # Release hold on S -> promoted T' resolves PREPARED from S and commits!
        R $s DEBUG SLOTMIGRATION HOLD-AT NONE
        durable_wait_for_slot $tr 55
        durable_wait_slot_job_state $tr 55 IMPORT success
        durable_wait_slot_job_state $s 55 EXPORT success
        wait_for_cluster_propagation

        durable_verify_slot_keys $tr 55 20 "mf55" $tag
        assert_equal 0 [R $s CLUSTER COUNTKEYSINSLOT 55]

        # Verify manual failover is blocked during transitional SLOT_IMPORT_COMMITTING.
        set s2 [durable_find_slot_owner 6 56]
        set t2 [durable_find_slot_owner 6 6000]
        set t2r [durable_find_replica_of 6 $t2]
        set t2_id [R $t2 CLUSTER MYID]
        set tag2 [durable_populate_slot $s2 56 10 "mf56"]

        R $t2 DEBUG SLOTMIGRATION HOLD-AT AFTER_NODES_CONF_BEFORE_FINISH
        assert_equal OK [R $s2 CLUSTER MIGRATESLOTS SLOTSRANGE 56 56 NODE $t2_id]
        durable_wait_slot_job_state $t2 56 IMPORT committing

        # Primary must ignore MFSTART while in transitional SLOT_IMPORT_COMMITTING.
        assert_equal OK [R $t2r CLUSTER FAILOVER]
        wait_for_condition 100 50 {
            [durable_count_log_matches $t2 "Ignoring MFSTART message"] >= 1
        } else {
            fail "Target primary did not ignore MFSTART during transitional COMMITTING"
        }
        assert {[cluster_has_flag [get_myself $t2] master]}

        R $t2 DEBUG SLOTMIGRATION HOLD-AT NONE
        durable_wait_slot_job_state $s2 56 EXPORT success
        wait_for_cluster_propagation
        # After FINISH completes, either t2 or t2r (if the pending failover retried) owns slot 56 with all keys intact.
        set owner56 [durable_find_slot_owner 6 56]
        assert {$owner56 == $t2 || $owner56 == $t2r}
        durable_verify_slot_keys $owner56 56 10 "mf56" $tag2
        assert_equal 0 [R $s2 CLUSTER COUNTKEYSINSLOT 56]
    }

    if {!$::tls} {
        test "RDB v82 is negotiated on REPLICA_CAPA_DURABLE_HANDOVER even for version 9.2.0" {
            set s [durable_find_slot_owner 6 57]
            set t [durable_find_slot_owner 6 6000]
            set t_id [R $t CLUSTER MYID]
            R $s CONFIG SET repl-diskless-sync yes
            R $s CONFIG SET repl-diskless-sync-delay 0

            proc durable_read_psync_rdb_magic {host port capa_cmd} {
                set sock [socket $host $port]
                fconfigure $sock -translation binary -buffering full
                foreach cmd [list $capa_cmd "REPLCONF version 9.2.0"] {
                    puts -nonewline $sock "$cmd\r\n"
                    flush $sock
                    assert_equal {+OK} [string trim [gets $sock]]
                }
                puts -nonewline $sock "PSYNC ? -1\r\n"
                flush $sock
                set line [string trim [gets $sock]]
                assert_match "+FULLRESYNC *" $line
                # Skip empty newline keepalives until the $EOF:<marker> or $<len> header.
                while {1} {
                    set hdr [string trim [gets $sock]]
                    if {$hdr ne ""} break
                }
                assert_match {$*} $hdr
                set magic [read $sock 9]
                close $sock
                return $magic
            }

            set host [srv [expr {-1 * $s}] host]
            set port [srv [expr {-1 * $s}] port]

            # Without durable-handover capability, a 9.2.0 replica still gets RDB 81.
            assert_equal "VALKEY081" [durable_read_psync_rdb_magic $host $port "REPLCONF capa eof capa psync2"]

            # With durable-handover capability, a 9.2.0 replica negotiates RDB 82
            # and succeeds during an open Source PREPARE.
            set tag [durable_populate_slot $s 57 10 "rdb82"]
            R $s DEBUG SLOTMIGRATION HOLD-AT AFTER_PREPARE_BEFORE_GRANT
            assert_equal OK [R $s CLUSTER MIGRATESLOTS SLOTSRANGE 57 57 NODE $t_id]
            durable_wait_slot_job_state $s 57 EXPORT prepared

            assert_equal "VALKEY082" [durable_read_psync_rdb_magic $host $port "REPLCONF capa eof capa psync2 capa durable-handover"]

            R $s DEBUG SLOTMIGRATION HOLD-AT NONE
            durable_wait_for_slot $t 57
            durable_wait_slot_job_state $s 57 EXPORT success
            durable_wait_slot_job_state $t 57 IMPORT success
            wait_for_cluster_propagation
            durable_verify_slot_keys $t 57 10 "rdb82" $tag
        }
    }

    test "AOF replay of FINISH deletes stale keys for crashed export and aborted import even if slot is unassigned" {
        set s [durable_find_slot_owner 6 58]
        set t [durable_find_slot_owner 6 6000]
        set s_id [R $s CLUSTER MYID]
        set t_id [R $t CLUSTER MYID]

        # 1) Source crashes at AFTER_SOURCE_FINISH_BEFORE_DELETE (keys still in AOF,
        #    followed by FINISH success). Even if target's slot ownership is missing
        #    from S's nodes.conf, replaying FINISH success deletes the exported keys
        #    so S never adopts slot 58 back.
        set tag1 [durable_populate_slot $s 58 15 "expdel58"]
        set s_conf [file join [lindex [R $s CONFIG GET dir] 1] [lindex [R $s CONFIG GET cluster-config-file] 1]]
        R $s DEBUG SLOTMIGRATION CRASH-AT AFTER_SOURCE_FINISH_BEFORE_DELETE
        assert_equal OK [R $s CLUSTER MIGRATESLOTS SLOTSRANGE 58 58 NODE $t_id]
        durable_wait_node_dead $s
        durable_wait_slot_job_state $t 58 IMPORT success

        # Strip target's slots from S's nodes.conf so slot 58 is unassigned on S.
        set fp [open $s_conf r]; set lines [split [read $fp] "\n"]; close $fp
        set out {}
        foreach line $lines {
            if {[string match "$t_id *" $line]} {
                set line [join [lrange [split $line " "] 0 7] " "]
            }
            lappend out $line
        }
        set fp [open $s_conf w]; puts -nonewline $fp [join $out "\n"]; close $fp

        durable_restart_node $s
        assert_equal 0 [R $s CLUSTER COUNTKEYSINSLOT 58]
        assert {![durable_is_slot_on_node $s 58]}
        wait_for_cluster_propagation
        wait_for_cluster_state ok
        durable_verify_slot_keys $t 58 15 "expdel58" $tag1

        # 2) Target crashes at AFTER_TARGET_ABORT_FINISH_BEFORE_DELETE (hidden keys
        #    still in AOF, followed by FINISH failed). Even if S's slot ownership is
        #    missing from T's nodes.conf, replaying FINISH failed deletes the aborted
        #    import's keys so T never adopts slot 59.
        set s2 [durable_find_slot_owner 6 59]
        set s2_id [R $s2 CLUSTER MYID]
        set t_conf [file join [lindex [R $t CONFIG GET dir] 1] [lindex [R $t CONFIG GET cluster-config-file] 1]]
        set tag2 [durable_populate_slot $s2 59 15 "impdel59"]

        R $s2 DEBUG SLOTMIGRATION HOLD-AT BEFORE_SOURCE_PREPARE
        R $t DEBUG SLOTMIGRATION CRASH-AT AFTER_TARGET_ABORT_FINISH_BEFORE_DELETE
        assert_equal OK [R $s2 CLUSTER MIGRATESLOTS SLOTSRANGE 59 59 NODE $t_id]
        durable_wait_slot_job_state $t 59 IMPORT prepared

        R $s2 CONFIG SET appendfsync everysec
        R $s2 DEBUG SLOTMIGRATION HOLD-AT NONE
        durable_wait_node_dead $t
        R $s2 CONFIG SET appendfsync always

        # Strip source's slots from T's nodes.conf so slot 59 is unassigned on T.
        set fp [open $t_conf r]; set lines [split [read $fp] "\n"]; close $fp
        set out {}
        foreach line $lines {
            if {[string match "$s2_id *" $line]} {
                set line [join [lrange [split $line " "] 0 7] " "]
            }
            lappend out $line
        }
        set fp [open $t_conf w]; puts -nonewline $fp [join $out "\n"]; close $fp

        durable_restart_node $t
        assert_equal 0 [R $t CLUSTER COUNTKEYSINSLOT 59]
        assert {![durable_is_slot_on_node $t 59]}
        wait_for_cluster_propagation
        wait_for_cluster_state ok
        durable_verify_slot_keys $s2 59 15 "impdel59" $tag2
    }
}

# ---------------------------------------------------------------------------
# 6. Promotion of a replica that never learned the owner of the moving slot
# ---------------------------------------------------------------------------
proc durable_slot_owner_in_view {view_idx slot} {
    foreach n [get_cluster_nodes $view_idx] {
        if {[durable_slot_ranges_contains_slot [dict get $n slots] $slot]} {
            return [dict get $n id]
        }
    }
    return ""
}

start_cluster 3 3 {tags {external:skip cluster durable_handover} overrides {
    appendonly yes
    appendfsync always
    no-appendfsync-on-rewrite no
    aof-use-rdb-preamble yes
    cluster-node-timeout 2000
    cluster-allow-replica-migration no
    cluster-slot-migration-durable-handover yes
    enable-debug-command yes
}} {
    test "Replica that joined during open Source PREPARE keeps the handover open when promoted" {
        set s [durable_find_slot_owner 6 60]
        set t [durable_find_slot_owner 6 6000]
        set other [durable_find_slot_owner 6 12000]
        set sr [durable_find_replica_of 6 $s]
        set j [durable_find_replica_of 6 $other]
        set s_id [R $s CLUSTER MYID]
        set t_id [R $t CLUSTER MYID]

        set tag [durable_populate_slot $s 60 20 "join60"]
        R $s DEBUG SLOTMIGRATION HOLD-AT AFTER_PREPARE_BEFORE_GRANT
        assert_equal OK [R $s CLUSTER MIGRATESLOTS SLOTSRANGE 60 60 NODE $t_id]
        durable_wait_slot_job_state $s 60 EXPORT prepared
        durable_wait_slot_job_state $t 60 IMPORT prepared

        # S no longer announces slot 60, so a node that joins the cluster now
        # learns the owner of every other slot of S but not of slot 60.
        assert_equal OK [R $j CLUSTER RESET HARD]
        R $j CLUSTER MEET [srv [expr {-1 * $s}] host] [srv [expr {-1 * $s}] port]
        wait_for_condition 100 100 {
            [durable_slot_owner_in_view $j 61] eq $s_id
        } else {
            fail "Joining node did not learn the slots of S: [R $j CLUSTER NODES]"
        }
        assert_equal "" [durable_slot_owner_in_view $j 60]

        # It becomes a replica of S and receives the open Source PREPARE.
        assert_equal OK [R $j CLUSTER REPLICATE $s_id]
        durable_wait_slot_job_state $j 60 EXPORT prepared-on-primary
        wait_for_condition 100 100 {
            [status [Rn $j] master_link_status] eq {up} &&
            [R $j CLUSTER COUNTKEYSINSLOT 60] == 20
        } else {
            fail "Joining node did not sync from S"
        }
        assert_equal "" [durable_slot_owner_in_view $j 60]

        # S dies before the grant, and the joined node is the one promoted.
        assert_equal OK [R $sr CONFIG SET cluster-replica-no-failover yes]
        exec kill -9 [srv [expr {-1 * $s}] pid]
        wait_for_condition 200 100 {
            [cluster_has_flag [get_myself $j] master]
        } else {
            fail "Joined replica was not promoted: [R $j CLUSTER NODES]"
        }

        # The promoted node must not treat the unassigned slot as moved. It
        # keeps Source PREPARE open, T takes over, and no key is lost.
        durable_wait_slot_job_state $t 60 IMPORT success
        durable_wait_for_slot $t 60
        durable_wait_slot_job_state $j 60 EXPORT success
        durable_verify_slot_keys $t 60 20 "join60" $tag
        assert_equal 0 [R $j CLUSTER COUNTKEYSINSLOT 60]
    }
}
