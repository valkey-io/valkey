# Durable Handover for Atomic Slot Migration tests.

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

proc durable_wait_job_state {node_idx name state {maxtries 150}} {
    wait_for_condition $maxtries 100 {
        [durable_get_job_by_name $node_idx $name] ne "" &&
        [dict get [durable_get_job_by_name $node_idx $name] state] eq $state
    } else {
        set m [durable_get_job_by_name $node_idx $name]
        fail "Job $name on node $node_idx did not reach state $state (current: $m)"
    }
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

proc durable_find_all_replicas_of {num_nodes primary_idx} {
    set pid [R $primary_idx CLUSTER MYID]
    set res {}
    for {set i 0} {$i < $num_nodes} {incr i} {
        if {$i == $primary_idx} continue
        if {[cluster_node_is_replica_of $i [R $i CLUSTER MYID] $pid]} {
            lappend res $i
        }
    }
    return $res
}

proc durable_node_config_epoch {node_idx} {
    return [dict get [get_myself $node_idx] config_epoch]
}

proc durable_peer_is_healthy_master {node_idx peer_id} {
    foreach line [split [string trim [R $node_idx CLUSTER NODES]] "\n"] {
        set fields [split $line " "]
        if {[lindex $fields 0] eq $peer_id} {
            set flags [split [lindex $fields 2] ","]
            set link [lindex $fields 7]
            if {$link eq "connected" && [lsearch -exact $flags "master"] != -1 &&
                [lsearch -exact $flags "fail"] == -1 && [lsearch -exact $flags "fail?"] == -1} {
                return 1
            }
        }
    }
    return 0
}

proc durable_peer_pong_recv {node_idx peer_id} {
    foreach line [split [string trim [R $node_idx CLUSTER NODES]] "\n"] {
        set fields [split $line " "]
        if {[lindex $fields 0] eq $peer_id} {
            return [lindex $fields 5]
        }
    }
    return 0
}

proc durable_peer_config_epoch {node_idx peer_id} {
    foreach line [split [string trim [R $node_idx CLUSTER NODES]] "\n"] {
        set fields [split $line " "]
        if {[lindex $fields 0] eq $peer_id} {
            return [lindex $fields 6]
        }
    }
    return 0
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

# Read CLAIMEPOCH value from a node's incremental AOF for the given job name.
proc durable_read_claim_epoch_from_aof {node_idx job_name} {
    set dir [lindex [R $node_idx CONFIG GET dir] 1]
    set incr_files [lsort [glob -nocomplain [file join $dir "appendonlydir" "*.incr.aof"]]]
    foreach f $incr_files {
        set fp [open $f r]
        fconfigure $fp -translation binary
        set data [read $fp]
        close $fp
        set jpos [string first $job_name $data]
        if {$jpos != -1} {
            set cpos [string first "CLAIMEPOCH" $data $jpos]
            if {$cpos != -1} {
                if {[regexp {CLAIMEPOCH\r\n\$\d+\r\n(\d+)\r\n} [string range $data $cpos [expr {$cpos + 80}]] -> ep]} {
                    return $ep
                }
            }
        }
    }
    return 0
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

# Generate a short hash tag that maps to a specific slot.
proc key_tag_for_slot {slot} {
    # Fast deterministic search (CRC16 covers all 16384 slots in ~100k tries; cache hits).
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
# 1. Mode "no" pure legacy ASM + #5402 durability fix (primary mode,
#    replica-less target, everysec + rewrite + TRUNCATE-UNFSYNCED)
# ---------------------------------------------------------------------------
start_cluster 3 0 {tags {external:skip cluster durable_handover} overrides {
    appendonly yes
    appendfsync everysec
    no-appendfsync-on-rewrite yes
    aof-use-rdb-preamble yes
    cluster-node-timeout 2000
    cluster-slot-migration-durable-handover primary
    enable-debug-command yes
}} {
    test "Mode no: pure legacy ASM skips AOF fsync waits and PREPARE records (even under appendfsync no)" {
        config_set_all_nodes cluster-slot-migration-durable-handover no
        config_set_all_nodes appendfsync no
        set tag [durable_populate_slot 0 3 40 "legacyno"]
        set target_id [R 1 CLUSTER MYID]

        # Arming durable-only bulk hold must have zero effect in mode "no".
        R 1 DEBUG SLOTMIGRATION HOLD-AT AFTER_BULK_WRITE_BEFORE_FSYNC
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 3 3 NODE $target_id]
        durable_wait_for_slot 1 3
        wait_for_cluster_propagation
        R 1 DEBUG SLOTMIGRATION HOLD-AT NONE

        durable_verify_slot_keys 1 3 40 "legacyno" $tag
        assert_equal 0 [R 0 CLUSTER COUNTKEYSINSLOT 3]
        assert_equal "no" [dict get [durable_get_job 0 3 EXPORT] durable_handover]
        assert_equal "no" [dict get [durable_get_job 1 3 IMPORT] durable_handover]

        # Verify no SYNCSLOTS PREPARE records were written to either node's AOF.
        foreach n {0 1} {
            set dir [lindex [R $n CONFIG GET dir] 1]
            set incr_files [glob -nocomplain [file join $dir "appendonlydir" "*.incr.aof"]]
            foreach f $incr_files {
                set fp [open $f r]
                fconfigure $fp -translation binary
                set data [read $fp]
                close $fp
                assert_equal -1 [string first "PREPARE" $data]
            }
        }

        config_set_all_nodes appendfsync everysec
        config_set_all_nodes cluster-slot-migration-durable-handover primary
    }

    test "#5402 fix (primary mode): replica-less target fsyncs bulk & tail+PREPARE before claiming under everysec" {
        set tag [durable_populate_slot 0 0 100 "fix5402"]
        set target_id [R 1 CLUSTER MYID]

        # In durable modes, target waits for local bulk fsync and tail+PREPARE fsync before claiming.
        R 1 DEBUG SLOTMIGRATION HOLD-AT AFTER_BULK_WRITE_BEFORE_FSYNC
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 0 0 NODE $target_id]
        durable_wait_slot_job_state 1 0 IMPORT waiting-for-bulk-durable

        # Release bulk hold and hold before REQUEST-FAILOVER to prove both durability waits execute.
        R 1 DEBUG SLOTMIGRATION HOLD-AT AFTER_TARGET_PREPARE_BEFORE_REQUEST_FAILOVER
        durable_wait_slot_job_state 1 0 IMPORT waiting-for-prepare-durable

        # Release prepare hold; migration finishes cleanly.
        R 1 DEBUG SLOTMIGRATION HOLD-AT NONE
        durable_wait_for_slot 1 0
        durable_wait_slot_job_state 0 0 EXPORT success
        wait_for_cluster_propagation

        durable_verify_slot_keys 1 0 100 "fix5402" $tag
        assert_equal 0 [R 0 CLUSTER COUNTKEYSINSLOT 0]

        # Restart target cold and verify all 100 keys survive on disk.
        durable_restart_node 1
        wait_for_cluster_state ok
        durable_verify_slot_keys 1 0 100 "fix5402" $tag
        durable_assert_single_owner 3 0 1
    }

    test "#5402 fix (primary mode): no-appendfsync-on-rewrite yes with active rewrite completes without stall" {
        set tag [durable_populate_slot 0 1 50 "rewrite5402"]
        set target_id [R 1 CLUSTER MYID]

        # Populate unrelated keys on node 1 and trigger a background rewrite while migrating.
        for {set i 0} {$i < 50} {incr i} {
            set t [key_tag_for_slot 6000]
            R 1 SET "bg:{$t}:$i" [string repeat "x" 512]
        }
        R 1 BGREWRITEAOF
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 1 1 NODE $target_id]
        durable_wait_for_slot 1 1
        wait_for_cluster_propagation

        durable_verify_slot_keys 1 1 50 "rewrite5402" $tag
        durable_restart_node 1
        wait_for_cluster_state ok
        durable_verify_slot_keys 1 1 50 "rewrite5402" $tag
    }

    test "#5402 fix (primary mode): appendfsync always + TRUNCATE-UNFSYNCED never claims unfsynced keys" {
        config_set_all_nodes appendfsync always
        set tag [durable_populate_slot 0 2 40 "trunc5402"]
        set target_id [R 1 CLUSTER MYID]

        # Crash target before Target PREPARE fsync completes and truncate unfsynced AOF bytes.
        R 1 DEBUG SLOTMIGRATION CRASH-AT BEFORE_TARGET_PREPARE TRUNCATE-UNFSYNCED
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 2 2 NODE $target_id]
        durable_wait_node_dead 1

        # Restart target cold: target must NOT own slot 2, and source still has all 40 keys!
        durable_restart_node 1
        wait_for_cluster_state ok
        durable_assert_single_owner 3 2 0
        durable_verify_slot_keys 0 2 40 "trunc5402" $tag
        assert_equal 0 [R 1 CLUSTER COUNTKEYSINSLOT 2]

        # Retry cleanly under appendfsync always + active BGREWRITEAOF -> succeeds!
        R 1 CONFIG SET appendfsync always
        R 1 BGREWRITEAOF
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 2 2 NODE $target_id]
        durable_wait_for_slot 1 2
        wait_for_cluster_propagation
        durable_verify_slot_keys 1 2 40 "trunc5402" $tag
        durable_assert_single_owner 3 2 1
        config_set_all_nodes appendfsync everysec
    }
}

# ---------------------------------------------------------------------------
# 2. Mode matrix, preconditions, READONLY blocking, postpone -> -MOVED,
#    postpone_deadline -> -TRYAGAIN, observability & INFO cluster
# ---------------------------------------------------------------------------
start_cluster 3 3 {tags {external:skip cluster durable_handover} overrides {
    appendonly yes
    appendfsync everysec
    aof-use-rdb-preamble yes
    cluster-node-timeout 2000
    enable-debug-command yes
}} {
    test "Mixed-mode rejection and preconditions validation" {
        set target_id [R 1 CLUSTER MYID]
        # Source durable, target "no" -> rejected.
        R 0 CONFIG SET cluster-slot-migration-durable-handover primary
        R 1 CONFIG SET cluster-slot-migration-durable-handover no
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 10 10 NODE $target_id]
        durable_wait_slot_job_state 0 10 EXPORT failed

        # Source "no", target durable -> rejected.
        R 0 CONFIG SET cluster-slot-migration-durable-handover no
        R 1 CONFIG SET cluster-slot-migration-durable-handover primary
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 10 10 NODE $target_id]
        durable_wait_slot_job_state 0 10 EXPORT failed

        # Primary appendfsync no -> rejected immediately at command time.
        R 0 CONFIG SET cluster-slot-migration-durable-handover primary
        R 0 CONFIG SET appendfsync no
        assert_error "*appendfsync*" {R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 10 10 NODE $target_id}
        R 0 CONFIG SET appendfsync everysec

        # Mode matrix: replica with appendonly no allowed in primary & replica-applied,
        # rejected in replica-fsynced!
        # Find replica of node 0 (node 3 in default 3+3 allocation).
        set r0_idx -1
        set n0_id [R 0 CLUSTER MYID]
        for {set i 3} {$i < 6} {incr i} {
            if {[cluster_node_is_replica_of $i [R $i CLUSTER MYID] $n0_id]} {
                set r0_idx $i
                break
            }
        }
        assert {$r0_idx != -1}

        R $r0_idx CONFIG SET appendonly no
        # Wait for replica ACK with AOFFSYNC 0 to reach primary.
        after 300

        config_set_all_nodes cluster-slot-migration-durable-handover replica-fsynced
        assert_error "*AOF fsync*" {R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 10 10 NODE $target_id}

        # Allowed in primary mode.
        config_set_all_nodes cluster-slot-migration-durable-handover primary
        set tag10 [durable_populate_slot 0 10 20 "modeprim"]
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 10 10 NODE $target_id]
        durable_wait_for_slot 1 10
        wait_for_cluster_propagation
        durable_verify_slot_keys 1 10 20 "modeprim" $tag10

        # Allowed in replica-applied mode even with replica appendonly no, and blocks READONLY reads on S'.
        config_set_all_nodes cluster-slot-migration-durable-handover replica-applied
        set tag11 [durable_populate_slot 0 11 20 "modera"]
        R 0 DEBUG SLOTMIGRATION HOLD-AT AFTER_PREPARE_BEFORE_GRANT
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 11 11 NODE $target_id]
        durable_wait_slot_job_state 0 11 EXPORT prepared

        # Verify READONLY read on S' is blocked with -TRYAGAIN!
        set ro_client [valkey_client_by_addr [srv -$r0_idx host] [srv -$r0_idx port]]
        assert_equal OK [$ro_client READONLY]
        assert_error "TRYAGAIN*" {$ro_client GET "modera:{${tag11}}:0"}
        $ro_client close

        # Verify observability fields & INFO cluster counters while PREPARED.
        set exp_job [durable_get_job 0 11 EXPORT]
        assert_equal "replica-applied" [dict get $exp_job durable_handover]
        assert {[dict get $exp_job prepared_since] > 0}
        assert_equal 1 [status [Rn 0] cluster_slot_migrations_source_prepared]
        assert_equal 1 [status [Rn 1] cluster_slot_migrations_target_prepared]

        # Release hold -> completes cleanly!
        R 0 DEBUG SLOTMIGRATION HOLD-AT NONE
        durable_wait_for_slot 1 11
        durable_wait_slot_job_state 0 11 EXPORT success
        durable_wait_slot_job_state 1 11 IMPORT success
        wait_for_cluster_propagation
        durable_verify_slot_keys 1 11 20 "modera" $tag11
        assert_equal 0 [status [Rn 0] cluster_slot_migrations_source_prepared]
        assert_equal 0 [status [Rn 1] cluster_slot_migrations_target_prepared]

        # Re-enable AOF on replica and verify replica-fsynced succeeds & blocks CONFIG SET appendonly no on replica while open!
        R $r0_idx CONFIG SET appendonly yes
        wait_for_condition 100 100 {
            [status [Rn $r0_idx] aof_enabled] == 1 && [status [Rn $r0_idx] aof_rewrite_in_progress] == 0
        } else {
            fail "Replica $r0_idx failed to re-enable AOF"
        }
        after 300
        config_set_all_nodes cluster-slot-migration-durable-handover replica-fsynced
        set tag12 [durable_populate_slot 0 12 20 "moderf"]
        R 0 DEBUG SLOTMIGRATION HOLD-AT AFTER_PREPARE_BEFORE_GRANT
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 12 12 NODE $target_id]
        durable_wait_slot_job_state 0 12 EXPORT prepared

        # Replica refuses CONFIG SET appendonly no in replica-fsynced while PREPARE is open!
        assert_error "*Cannot disable appendonly*" {R $r0_idx CONFIG SET appendonly no}
        # Primary refuses CONFIG SET appendonly no / appendfsync no / aof-use-rdb-preamble no.
        assert_error "*Cannot disable appendonly*" {R 0 CONFIG SET appendonly no}
        assert_error "*Cannot set appendfsync*" {R 0 CONFIG SET appendfsync no}
        assert_error "*Cannot disable aof-use-rdb-preamble*" {R 0 CONFIG SET aof-use-rdb-preamble no}

        R 0 DEBUG SLOTMIGRATION HOLD-AT NONE
        durable_wait_for_slot 1 12
        wait_for_cluster_propagation
        durable_verify_slot_keys 1 12 20 "moderf" $tag12
    }

    test "Healthy handover postpones clients to clean -MOVED; postpone_deadline expiry returns -TRYAGAIN" {
        config_set_all_nodes cluster-slot-migration-durable-handover replica-fsynced
        set target_id [R 1 CLUSTER MYID]
        set tag13 [durable_populate_slot 0 13 10 "postpone"]

        # Hold S briefly before disclosure; send a client GET to S -> postponed, NOT -TRYAGAIN!
        R 0 DEBUG SLOTMIGRATION HOLD-AT AFTER_PREPARE_BEFORE_DISCLOSURE
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 13 13 NODE $target_id]
        durable_wait_slot_job_state 0 13 EXPORT waiting-for-prepare-durable

        set rd [valkey_deferring_client_by_addr [srv -0 host] [srv -0 port]]
        $rd GET "postpone:{${tag13}}:0"
        $rd flush
        after 150

        # Release hold quickly (well before postpone_deadline) -> client receives clean -MOVED!
        R 0 DEBUG SLOTMIGRATION HOLD-AT NONE
        catch {$rd read} reply
        $rd close
        assert_match "MOVED 13 *" $reply

        durable_wait_for_slot 1 13
        wait_for_cluster_propagation
        durable_verify_slot_keys 1 13 10 "postpone" $tag13

        # Now test postpone_deadline expiry: hold S in PREPARED past cluster_node_timeout (2000ms).
        set tag14 [durable_populate_slot 0 14 10 "expire"]
        R 0 DEBUG SLOTMIGRATION HOLD-AT AFTER_PREPARE_BEFORE_GRANT
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 14 14 NODE $target_id]
        durable_wait_slot_job_state 0 14 EXPORT prepared

        # Wait past postpone_deadline (~2000ms) -> clients now receive -TRYAGAIN!
        after 2300
        assert_error "TRYAGAIN*" {R 0 GET "expire:{${tag14}}:0"}

        # Release hold -> handover completes!
        R 0 DEBUG SLOTMIGRATION HOLD-AT NONE
        durable_wait_for_slot 1 14
        wait_for_cluster_propagation
        durable_verify_slot_keys 1 14 10 "expire" $tag14
    }
}

# ---------------------------------------------------------------------------
# 3. Crash T after FINISH success before PONG leaves (Rule 2):
#    Live T' failover + cold restart of T preserving keys across verification
# ---------------------------------------------------------------------------
start_cluster 3 3 {tags {external:skip cluster durable_handover} overrides {
    appendonly yes
    appendfsync everysec
    aof-use-rdb-preamble yes
    cluster-node-timeout 2000
    cluster-slot-migration-durable-handover replica-fsynced
    enable-debug-command yes
}} {
    test "T crashes after FINISH success before PONG leaves: promoted T' preserves keys and post-failover writes even when old T < T' (K1)" {
        # Ensure target shard has old_T_id < T'_id so the old K1 epoch-tie bug
        # would always bite if claim_epoch did not separate T and T'.
        set s [durable_find_slot_owner 6 20]
        set t [durable_find_slot_owner 6 6000]
        set t_replica [durable_find_replica_of 6 $t]
        if {[string compare [R $t CLUSTER MYID] [R $t_replica CLUSTER MYID]] > 0} {
            assert_equal OK [R $t_replica CLUSTER FAILOVER]
            wait_for_condition 150 100 {
                [cluster_has_flag [get_myself $t_replica] master] &&
                [cluster_has_flag [get_myself $t] slave]
            } else {
                fail "Pre-test failover to orient T < T' did not complete"
            }
            wait_for_cluster_propagation
            set tmp $t
            set t $t_replica
            set t_replica $tmp
        }
        assert {[string compare [R $t CLUSTER MYID] [R $t_replica CLUSTER MYID]] < 0}

        set tag20 [durable_populate_slot $s 20 50 "finpong"]
        set target_id [R $t CLUSTER MYID]

        R $t DEBUG SLOTMIGRATION CRASH-AT AFTER_FINISH_FSYNC_BEFORE_PONG
        assert_equal OK [R $s CLUSTER MIGRATESLOTS SLOTSRANGE 20 20 NODE $target_id]

        # Wait for T to crash right after FINISH success hit AOF & T' before PONG left!
        durable_wait_node_dead $t

        # Wait for T' ($t_replica) to automatically fail over, preserve hidden keys across
        # verifyClusterConfigWithData(), probe S via RESOLVE, and claim slot 20!
        wait_for_condition 150 100 {
            [cluster_has_flag [get_myself $t_replica] master] && [durable_is_slot_on_node $t_replica 20]
        } else {
            fail "Promoted T' ($t_replica) did not recover slot 20 (nodes: [get_cluster_nodes $t_replica], jobs: [R $t_replica CLUSTER GETSLOTMIGRATIONS])"
        }

        # Verify S finishes Step 12 and deletes its old keys!
        durable_wait_slot_job_state $s 20 EXPORT success
        wait_for_condition 100 100 {
            [R $s CLUSTER COUNTKEYSINSLOT 20] == 0
        } else {
            fail "Source still has keys in slot 20"
        }

        # K1 regression check: write two brand-new keys on T' (one in migrated slot 20,
        # one in T''s pre-existing slot 6000) BEFORE old T (smaller node ID) restarts!
        set tag6000 [key_tag_for_slot 6000]
        assert_equal OK [R $t_replica SET "k1_new_migrated:{${tag20}}" "alive-20"]
        assert_equal OK [R $t_replica SET "k1_new_existing:{${tag6000}}" "alive-6000"]
        set tp_epoch_before [durable_node_config_epoch $t_replica]

        # Restart old T (smaller node ID): because claim_epoch was broadcast via S's
        # currentEpoch before T claimed, T' was elected strictly above T's claim_epoch,
        # so old T MUST demote cleanly without taking the shard back or losing T''s writes!
        durable_restart_node $t
        wait_for_cluster_state ok
        wait_for_cluster_propagation
        wait_for_condition 150 100 {
            [cluster_has_flag [get_myself $t] slave] &&
            [cluster_has_flag [get_myself $t_replica] master]
        } else {
            fail "Old T ($t) did not demote to replica of T' ($t_replica) (nodes: [get_cluster_nodes $t_replica])"
        }
        assert {[durable_node_config_epoch $t_replica] == $tp_epoch_before}
        durable_assert_single_owner 6 20 $t_replica
        assert_equal "alive-20" [R $t_replica GET "k1_new_migrated:{${tag20}}"]
        assert_equal "alive-6000" [R $t_replica GET "k1_new_existing:{${tag6000}}"]
        for {set i 0} {$i < 50} {incr i} {
            assert_equal "val-20-$i" [R $t_replica GET "finpong:{${tag20}}:$i"]
        }
    }
}

# ---------------------------------------------------------------------------
# 4. Target crash after Target PREPARE (no re-copy) + pre-Source PREPARE crash
# ---------------------------------------------------------------------------
start_cluster 3 0 {tags {external:skip cluster durable_handover} overrides {
    appendonly yes
    appendfsync everysec
    aof-use-rdb-preamble yes
    cluster-node-timeout 2000
    cluster-slot-migration-durable-handover primary
    enable-debug-command yes
}} {
    test "T crashes after Target PREPARE while S is Source PREPARED: cold restart finishes via RESOLVE without re-copy" {
        set tag30 [durable_populate_slot 0 30 40 "tprepcrash"]
        set target_id [R 1 CLUSTER MYID]

        R 1 DEBUG SLOTMIGRATION CRASH-AT AFTER_TARGET_PREPARE_BEFORE_TAKEOVER
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 30 30 NODE $target_id]

        durable_wait_node_dead 1
        durable_wait_slot_job_state 0 30 EXPORT prepared

        # Restart T cold: T loads Target PREPARE from AOF, waits for majority fresh PONGs,
        # probes S via RESOLVE, gets PREPARED, claims slot 30 without re-copy!
        durable_restart_node 1
        durable_wait_for_slot 1 30
        durable_wait_slot_job_state 0 30 EXPORT success
        wait_for_cluster_propagation
        wait_for_cluster_state ok

        durable_verify_slot_keys 1 30 40 "tprepcrash" $tag30
        assert_equal 0 [R 0 CLUSTER COUNTKEYSINSLOT 30]
        durable_assert_single_owner 3 30 1
    }

    test "S crashes before Source PREPARE while T wrote Target PREPARE: T cleans up via RESOLVE UNKNOWN" {
        set tag31 [durable_populate_slot 0 31 30 "preprep"]
        set target_id [R 1 CLUSTER MYID]

        R 0 DEBUG SLOTMIGRATION CRASH-AT BEFORE_SOURCE_PREPARE
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 31 31 NODE $target_id]

        durable_wait_node_dead 0
        durable_wait_slot_job_state 1 31 IMPORT prepared

        # Restart S: S owns slot 31 with no Source PREPARE -> confirms majority fresh PONGs ->
        # answers UNKNOWN -> T deletes hidden keys and writes FINISH failed!
        durable_restart_node 0
        wait_for_cluster_state ok

        durable_wait_slot_job_state 1 31 IMPORT failed
        set j31 [durable_get_job 1 31 IMPORT]
        assert_match "*RESOLVE UNKNOWN*" [dict get $j31 message]
        wait_for_condition 100 100 {
            [R 1 CLUSTER COUNTKEYSINSLOT 31] == 0
        } else {
            fail "Target did not clean up hidden keys after pre-Source PREPARE S crash"
        }

        durable_verify_slot_keys 0 31 30 "preprep" $tag31
        durable_assert_single_owner 3 31 0
    }

    test "S crashes between nodes.conf and FINISH success (AFTER_NODES_CONF_BEFORE_FINISH)" {
        set tag32 [durable_populate_slot 0 32 30 "midcleanup"]
        set target_id [R 1 CLUSTER MYID]

        R 0 DEBUG SLOTMIGRATION CRASH-AT AFTER_NODES_CONF_BEFORE_FINISH
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 32 32 NODE $target_id]

        durable_wait_for_slot 1 32
        durable_wait_node_dead 0

        # Restart S: Source PREPARE open + slot 32 gone in nodes.conf -> COMMITTING ->
        # fsync FINISH success -> delete old keys -> SUCCESS!
        durable_restart_node 0
        wait_for_cluster_state ok

        durable_wait_slot_job_state 0 32 EXPORT success
        wait_for_condition 100 100 {
            [R 0 CLUSTER COUNTKEYSINSLOT 32] == 0
        } else {
            fail "Restarted S did not delete old keys after COMMITTING recovery"
        }
        durable_verify_slot_keys 1 32 30 "midcleanup" $tag32
        durable_assert_single_owner 3 32 1
    }

    test "RDB v82 BGREWRITEAOF preserves Target PREPARE (240) & Source PREPARE (241) and passes valkey-check-rdb" {
        set tag33 [durable_populate_slot 0 33 25 "rdbv82"]
        set target_id [R 1 CLUSTER MYID]

        # Hold S at PREPARED (before grant) so S holds Source PREPARE and T holds Target PREPARE!
        R 0 DEBUG SLOTMIGRATION HOLD-AT AFTER_PREPARE_BEFORE_GRANT
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 33 33 NODE $target_id]
        durable_wait_slot_job_state 0 33 EXPORT prepared
        durable_wait_slot_job_state 1 33 IMPORT prepared

        # Trigger BGREWRITEAOF on both S and T while receipts are open!
        assert_match "*Background append only file rewriting started*" [R 0 BGREWRITEAOF]
        assert_match "*Background append only file rewriting started*" [R 1 BGREWRITEAOF]
        wait_for_condition 100 100 {
            [status [Rn 0] aof_rewrite_in_progress] == 0 &&
            [status [Rn 1] aof_rewrite_in_progress] == 0
        } else {
            fail "BGREWRITEAOF did not finish"
        }

        # Validate both base RDB files with valkey-check-rdb!
        foreach idx {0 1} {
            set dir [lindex [R $idx CONFIG GET dir] 1]
            set aof_dir [file join $dir appendonlydir]
            set base_files [glob -nocomplain [file join $aof_dir "*.base.rdb"]]
            assert {[llength $base_files] > 0}
            foreach bf $base_files {
                set out [exec $::VALKEY_CHECK_RDB_BIN $bf]
                assert_match "*Checksum OK*" $out
            }
        }

        # Restart BOTH S and T from their RDB v82 AOF base files and confirm recovery completes!
        durable_restart_node 0
        durable_restart_node 1
        durable_wait_for_slot 1 33
        durable_wait_slot_job_state 0 33 EXPORT success
        durable_wait_slot_job_state 1 33 IMPORT success
        wait_for_cluster_propagation
        wait_for_cluster_state ok

        durable_verify_slot_keys 1 33 25 "rdbv82" $tag33
        assert_equal 0 [R 0 CLUSTER COUNTKEYSINSLOT 33]
        durable_assert_single_owner 3 33 1
    }
}

# ---------------------------------------------------------------------------
# 5. Returning old S after S' promotion (Rule 4 — direct PONG + relayed UPDATE)
# ---------------------------------------------------------------------------
start_cluster 3 3 {tags {external:skip cluster durable_handover} overrides {
    appendonly yes
    appendfsync everysec
    aof-use-rdb-preamble yes
    cluster-node-timeout 2000
    cluster-slot-migration-durable-handover replica-fsynced
    enable-debug-command yes
}} {
    test "Rule 4: S dies while Source PREPARED, S' promotes hiding moving slots, returning old S demotes cleanly" {
        set tag40 [durable_populate_slot 0 40 35 "rule4"]
        set s0_id [R 0 CLUSTER MYID]
        set target_id [R 1 CLUSTER MYID]
        set s_replica -1
        for {set i 3} {$i < 6} {incr i} {
            if {[cluster_node_is_replica_of $i [R $i CLUSTER MYID] $s0_id]} {
                set s_replica $i
                break
            }
        }
        assert {$s_replica != -1}

        # Hold T before takeover so S' stays PREPARED long enough to test returning old S while prepared!
        R 1 DEBUG SLOTMIGRATION HOLD-AT AFTER_TARGET_PREPARE_BEFORE_TAKEOVER
        R 0 DEBUG SLOTMIGRATION CRASH-AT AFTER_PREPARE_BEFORE_GRANT
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 40 40 NODE $target_id]

        durable_wait_node_dead 0

        # Wait for S' ($s_replica) to promote to primary while holding PREPARE (slots hidden)!
        wait_for_condition 150 100 {
            [cluster_has_flag [get_myself $s_replica] master]
        } else {
            fail "S' ($s_replica) did not promote after S crashed while PREPARED"
        }
        durable_wait_slot_job_state $s_replica 40 EXPORT prepared

        # Restart old S (node 0) while S' is still PREPARED (hiding slot 40).
        # Rule 4 must unconditionally demote old S to a replica of S'!
        durable_restart_node 0
        wait_for_condition 150 100 {
            [cluster_has_flag [get_myself 0] slave]
        } else {
            fail "Returning old S did not demote to replica of S' (nodes: [get_cluster_nodes 0])"
        }

        # Release T -> T claims slot 40, S' completes Step 12!
        R 1 DEBUG SLOTMIGRATION HOLD-AT NONE
        durable_wait_for_slot 1 40
        durable_wait_slot_job_state $s_replica 40 EXPORT success
        wait_for_cluster_propagation
        wait_for_cluster_state ok

        durable_verify_slot_keys 1 40 35 "rule4" $tag40
        assert_equal 0 [R $s_replica CLUSTER COUNTKEYSINSLOT 40]
        durable_assert_single_owner 6 40 1
        wait_for_condition 100 100 {
            [R $s_replica DEBUG DIGEST] eq [R 0 DEBUG DIGEST]
        } else {
            fail "S' and demoted old S digests diverged"
        }
    }

    test "Rule 4: returning old S without AOF demotes cleanly, and manual CLUSTER FAILOVER works on stably PREPARED S" {
        # Note: after previous test, $s_replica is primary for shard 0 and node 0 is its replica.
        # Identify current primary and replica of slot 41.
        set cur_s -1
        for {set i 0} {$i < 6} {incr i} {
            if {[cluster_has_flag [get_myself $i] master] && [durable_is_slot_on_node $i 41]} {
                set cur_s $i
                break
            }
        }
        assert {$cur_s != -1}
        set cur_s_id [R $cur_s CLUSTER MYID]
        set cur_s_repl -1
        for {set i 0} {$i < 6} {incr i} {
            if {$i != $cur_s && [cluster_node_is_replica_of $i [R $i CLUSTER MYID] $cur_s_id]} {
                set cur_s_repl $i
                break
            }
        }
        assert {$cur_s_repl != -1}
        set target_id [R 1 CLUSTER MYID]

        # Part A: Manual CLUSTER FAILOVER refused in transitional WAIT_PREPARE_DURABLE.
        set tag41 [durable_populate_slot $cur_s 41 20 "manfo"]
        R $cur_s DEBUG SLOTMIGRATION HOLD-AT AFTER_PREPARE_BEFORE_DISCLOSURE
        assert_equal OK [R $cur_s CLUSTER MIGRATESLOTS SLOTSRANGE 41 41 NODE $target_id]
        durable_wait_slot_job_state $cur_s 41 EXPORT waiting-for-prepare-durable

        # MFSTART is ignored on S while in WAIT_PREPARE_DURABLE (cur_s remains master!).
        R $cur_s_repl CLUSTER FAILOVER
        after 300
        assert {[cluster_has_flag [get_myself $cur_s] master]}

        # Advance to stably PREPARED (hold T before takeover so S stays PREPARED).
        R 1 DEBUG SLOTMIGRATION HOLD-AT AFTER_TARGET_PREPARE_BEFORE_TAKEOVER
        R $cur_s DEBUG SLOTMIGRATION HOLD-AT NONE
        durable_wait_slot_job_state $cur_s 41 EXPORT prepared

        # Part B: Manual CLUSTER FAILOVER ALLOWED on stably PREPARED S!
        # S' promotes hiding slot 41, Rule 4 demotes old S, then T finishes against S'.
        assert_equal OK [R $cur_s_repl CLUSTER FAILOVER]
        wait_for_condition 150 100 {
            [cluster_has_flag [get_myself $cur_s_repl] master] &&
            [cluster_has_flag [get_myself $cur_s] slave]
        } else {
            fail "Manual CLUSTER FAILOVER on stably PREPARED S did not complete"
        }
        durable_wait_slot_job_state $cur_s_repl 41 EXPORT prepared

        R 1 DEBUG SLOTMIGRATION HOLD-AT NONE
        durable_wait_for_slot 1 41
        durable_wait_slot_job_state $cur_s_repl 41 EXPORT success
        wait_for_cluster_propagation
        wait_for_cluster_state ok
        durable_verify_slot_keys 1 41 20 "manfo" $tag41
        durable_assert_single_owner 6 41 1

        # Part C: Returning old S WITHOUT AOF (deleted appendonlydir) after crash in PREPARED.
        set tag42 [durable_populate_slot $cur_s_repl 42 20 "noaof"]
        set old_s_aof [file join [lindex [R $cur_s_repl CONFIG GET dir] 1] appendonlydir]
        R 1 DEBUG SLOTMIGRATION HOLD-AT AFTER_TARGET_PREPARE_BEFORE_TAKEOVER
        R $cur_s_repl DEBUG SLOTMIGRATION CRASH-AT AFTER_PREPARE_BEFORE_GRANT
        assert_equal OK [R $cur_s_repl CLUSTER MIGRATESLOTS SLOTSRANGE 42 42 NODE $target_id]
        durable_wait_node_dead $cur_s_repl

        # Wait for $cur_s to promote while holding PREPARE.
        wait_for_condition 150 100 {
            [cluster_has_flag [get_myself $cur_s] master]
        } else {
            fail "Replica $cur_s did not promote after crash in PREPARED"
        }
        durable_wait_slot_job_state $cur_s 42 EXPORT prepared

        # Wipe old S's appendonlydir before restarting so it boots WITHOUT PREPARE!
        file delete -force $old_s_aof
        durable_restart_node $cur_s_repl

        # Rule 4 must still unconditionally demote returning old S (even without AOF!).
        wait_for_condition 150 100 {
            [cluster_has_flag [get_myself $cur_s_repl] slave]
        } else {
            fail "Returning old S without AOF did not demote to replica"
        }

        # Release T -> T finishes cleanly against $cur_s with zero data loss!
        R 1 DEBUG SLOTMIGRATION HOLD-AT NONE
        durable_wait_for_slot 1 42
        durable_wait_slot_job_state $cur_s 42 EXPORT success
        wait_for_cluster_propagation
        wait_for_cluster_state ok
        durable_verify_slot_keys 1 42 20 "noaof" $tag42
        durable_assert_single_owner 6 42 1
    }
}

# ---------------------------------------------------------------------------
# 6. Rule 5 pre-disclosure cancel on lost awaited replica
# ---------------------------------------------------------------------------
start_cluster 3 3 {tags {external:skip cluster durable_handover} overrides {
    appendonly yes
    appendfsync everysec
    aof-use-rdb-preamble yes
    cluster-node-timeout 2000
    cluster-slot-migration-durable-handover replica-fsynced
    enable-debug-command yes
}} {
    test "Rule 5: lost awaited replica in WAIT_PREPARE_DURABLE triggers pre-disclosure cancel" {
        set tag50 [durable_populate_slot 0 50 30 "rule5"]
        set s0_id [R 0 CLUSTER MYID]
        set target_id [R 1 CLUSTER MYID]
        set s_replica -1
        for {set i 3} {$i < 6} {incr i} {
            if {[cluster_node_is_replica_of $i [R $i CLUSTER MYID] $s0_id]} {
                set s_replica $i
                break
            }
        }
        assert {$s_replica != -1}

        R 0 DEBUG SLOTMIGRATION HOLD-AT AFTER_PREPARE_BEFORE_DISCLOSURE
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 50 50 NODE $target_id]
        durable_wait_slot_job_state 0 50 EXPORT waiting-for-prepare-durable

        # Kill the awaited replica S' before disclosure!
        durable_kill_node $s_replica

        # Release hold -> Rule 5 detects lost replica, cancels pre-disclosure,
        # notifies T via FAILOVER-REJECTED, T aborts Target PREPARE, S unblocks and keeps slot 50!
        R 0 DEBUG SLOTMIGRATION HOLD-AT NONE
        durable_wait_slot_job_state 0 50 EXPORT failed
        durable_wait_slot_job_state 1 50 IMPORT failed

        wait_for_condition 100 100 {
            [R 1 CLUSTER COUNTKEYSINSLOT 50] == 0
        } else {
            fail "Target did not delete hidden keys after Rule 5 pre-disclosure cancel"
        }

        durable_verify_slot_keys 0 50 30 "rule5" $tag50
        # Restart S' so cluster is clean.
        durable_restart_node $s_replica
    }
}

# ---------------------------------------------------------------------------
# 7. Forward-only resilience: T crashes before REQUEST-FAILOVER (clean UNKNOWN
#    cleanup) and T outage after disclosure (S stays PREPARED until T returns)
# ---------------------------------------------------------------------------
start_cluster 3 0 {tags {external:skip cluster durable_handover} overrides {
    appendonly yes
    appendfsync everysec
    aof-use-rdb-preamble yes
    cluster-node-timeout 2000
    cluster-slot-migration-durable-handover primary
    enable-debug-command yes
}} {
    test "T crashes after Target PREPARE before REQUEST-FAILOVER: cleans up via RESOLVE UNKNOWN" {
        set tag60 [durable_populate_slot 0 60 25 "tprecrash"]
        set target_id [R 1 CLUSTER MYID]

        R 1 DEBUG SLOTMIGRATION CRASH-AT AFTER_TARGET_PREPARE_BEFORE_REQUEST_FAILOVER
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 60 60 NODE $target_id]
        durable_wait_node_dead 1

        # S never received REQUEST-FAILOVER -> S failed pre-prepare and still owns slot 60.
        durable_wait_slot_job_state 0 60 EXPORT failed
        durable_verify_slot_keys 0 60 25 "tprecrash" $tag60

        # Restart T: loads Target PREPARE from AOF, probes S via RESOLVE ->
        # S replies ABORTED (or UNKNOWN) -> T deletes hidden keys and writes FINISH failed!
        durable_restart_node 1
        wait_for_cluster_state ok
        durable_wait_slot_job_state 1 60 IMPORT failed
        wait_for_condition 100 100 {
            [R 1 CLUSTER COUNTKEYSINSLOT 60] == 0
        } else {
            fail "Restarted T did not clean up hidden keys after crashing before REQUEST-FAILOVER"
        }
        durable_verify_slot_keys 0 60 25 "tprecrash" $tag60
        durable_assert_single_owner 3 60 0
    }

    test "Forward-only after Point of No Return: S stays PREPARED while T is down, then finishes when T returns" {
        set tag61 [durable_populate_slot 0 61 30 "fwdonly"]
        set target_id [R 1 CLUSTER MYID]

        R 0 DEBUG SLOTMIGRATION HOLD-AT AFTER_PREPARE_BEFORE_GRANT
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 61 61 NODE $target_id]
        durable_wait_slot_job_state 0 61 EXPORT prepared
        durable_wait_slot_job_state 1 61 IMPORT prepared

        # Crash T while S is Source PREPARED and release S's hold!
        durable_kill_node 1
        R 0 DEBUG SLOTMIGRATION HOLD-AT NONE
        wait_node_marked_fail 0 $target_id

        # S must stay stably PREPARED (never auto-aborting after Point of No Return),
        # refuse CANCELSLOTMIGRATIONS, and return -TRYAGAIN past postpone_deadline!
        after 500
        assert_equal "prepared" [dict get [durable_get_job 0 61 EXPORT] state]
        assert_error "*Cannot cancel*open durable handover*" {R 0 CLUSTER CANCELSLOTMIGRATIONS}
        R 0 CONFIG SET cluster-require-full-coverage no
        assert_error "TRYAGAIN*" {R 0 GET "fwdonly:{${tag61}}:0"}

        # Bring T back online: T loads Target PREPARE, probes S via RESOLVE ->
        # gets PREPARED -> claims slot 61 -> S runs Step 12 cleanup!
        durable_restart_node 1
        R 0 CONFIG SET cluster-require-full-coverage yes
        durable_wait_for_slot 1 61
        durable_wait_slot_job_state 0 61 EXPORT success
        durable_wait_slot_job_state 1 61 IMPORT success
        wait_for_cluster_propagation
        wait_for_cluster_state ok

        durable_verify_slot_keys 1 61 30 "fwdonly" $tag61
        assert_equal 0 [R 0 CLUSTER COUNTKEYSINSLOT 61]
        durable_assert_single_owner 3 61 1
    }
}

# ---------------------------------------------------------------------------
# 8. Operational guardrails, double migration S -> T -> U + DEBUG LOADAOF,
#    concurrent X <-> Y swap, and full-shard drain
# ---------------------------------------------------------------------------
start_cluster 3 0 {tags {external:skip cluster durable_handover} overrides {
    appendonly yes
    appendfsync everysec
    aof-use-rdb-preamble yes
    cluster-node-timeout 2000
    cluster-slot-migration-durable-handover primary
    enable-debug-command yes
}} {
    test "Blocked admin commands while durable handover is open" {
        set tag70 [durable_populate_slot 0 70 10 "guard"]
        set target_id [R 1 CLUSTER MYID]

        R 0 DEBUG SLOTMIGRATION HOLD-AT AFTER_PREPARE_BEFORE_GRANT
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 70 70 NODE $target_id]
        durable_wait_slot_job_state 0 70 EXPORT prepared
        durable_wait_slot_job_state 1 70 IMPORT prepared

        assert_error "TRYAGAIN*" {R 0 FLUSHALL}
        assert_error "TRYAGAIN*" {R 0 FLUSHDB}
        assert_error "TRYAGAIN*" {R 1 FLUSHALL}
        assert_error "*Slot*" {R 0 CLUSTER DELSLOTS 70}
        assert_error "*durable*" {R 0 CLUSTER FLUSHSLOT 70}
        assert_error "*durable*" {R 0 CLUSTER FLUSHSLOTS}
        assert_error "*Slot*" {R 0 CLUSTER SETSLOT 70 STABLE}
        assert_error "*Cannot cancel*open durable handover*" {R 0 CLUSTER CANCELSLOTMIGRATIONS}
        assert_error "*CLUSTER RESET SOFT*" {R 0 CLUSTER RESET SOFT}
        assert_match "STILL *" [R 0 CLUSTER BUMPEPOCH]

        # Release hold and complete cleanly.
        R 0 DEBUG SLOTMIGRATION HOLD-AT NONE
        durable_wait_for_slot 1 70
        wait_for_cluster_propagation
        durable_verify_slot_keys 1 70 10 "guard" $tag70
    }

    test "Double migration S -> T -> U and DEBUG LOADAOF replay on all shards" {
        set tag71 [durable_populate_slot 0 71 30 "dblmig"]
        set id1 [R 1 CLUSTER MYID]
        set id2 [R 2 CLUSTER MYID]

        # Migrate slot 71: node 0 -> node 1 -> node 2.
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 71 71 NODE $id1]
        durable_wait_for_slot 1 71
        wait_for_cluster_propagation
        durable_verify_slot_keys 1 71 30 "dblmig" $tag71

        assert_equal OK [R 1 CLUSTER MIGRATESLOTS SLOTSRANGE 71 71 NODE $id2]
        durable_wait_for_slot 2 71
        wait_for_cluster_propagation
        durable_verify_slot_keys 2 71 30 "dblmig" $tag71

        # Replay AOF on all 3 nodes via DEBUG LOADAOF -> all succeed cleanly!
        foreach idx {0 1 2} {
            assert_equal OK [R $idx DEBUG LOADAOF]
        }
        durable_verify_slot_keys 2 71 30 "dblmig" $tag71
        assert_equal 0 [R 0 CLUSTER COUNTKEYSINSLOT 71]
        assert_equal 0 [R 1 CLUSTER COUNTKEYSINSLOT 71]
        durable_assert_single_owner 3 71 2
    }

    test "Concurrent X <-> Y swap breaks symmetry cleanly without deadlock" {
        set tag80 [durable_populate_slot 0 80 25 "swapA"]
        set tag6000 [durable_populate_slot 1 6000 25 "swapB"]
        set id0 [R 0 CLUSTER MYID]
        set id1 [R 1 CLUSTER MYID]

        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 80 80 NODE $id1]
        assert_equal OK [R 1 CLUSTER MIGRATESLOTS SLOTSRANGE 6000 6000 NODE $id0]

        durable_wait_for_slot 1 80
        durable_wait_for_slot 0 6000
        wait_for_cluster_propagation

        durable_verify_slot_keys 1 80 25 "swapA" $tag80
        durable_verify_slot_keys 0 6000 25 "swapB" $tag6000
        durable_assert_single_owner 3 80 1
        durable_assert_single_owner 3 6000 0
    }
}

# ---------------------------------------------------------------------------
# 9. Full-shard drain with cluster-allow-replica-migration yes
# ---------------------------------------------------------------------------
start_cluster 3 0 {tags {external:skip cluster durable_handover} overrides {
    appendonly yes
    appendfsync everysec
    aof-use-rdb-preamble yes
    cluster-node-timeout 2000
    cluster-allow-replica-migration yes
    cluster-slot-migration-durable-handover primary
    enable-debug-command yes
}} {
    test "Full-shard drain completes Step 12 before stepping down to replica" {
        set id1 [R 1 CLUSTER MYID]

        # Find exact slot range owned by node 0 (default 0-5461 in 3-primary cluster).
        set my_slots [dict get [get_myself 0] slots]
        lassign [split [lindex $my_slots 0] -] s_start s_end
        assert {$s_start == 0 && $s_end >= 5460}

        set tag_first [durable_populate_slot 0 $s_start 15 "drain0"]
        set tag_last [durable_populate_slot 0 $s_end 15 "drainlast"]

        # Migrate ALL slots of shard 0 to node 1.
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE $s_start $s_end NODE $id1]
        durable_wait_for_slot 1 0
        durable_wait_for_slot 1 $s_end

        # Verify node 1 finished IMPORT success and node 0 completed Step 12
        # before stepping down to replica of node 1 (check node 0's log rather
        # than polling CLUSTER GETSLOTMIGRATIONS on node 0, because full sync
        # after demotion can clear node 0's job list within milliseconds).
        durable_wait_slot_job_state 1 0 IMPORT success
        wait_for_condition 150 100 {
            [cluster_has_flag [get_myself 0] slave] &&
            [dict get [get_myself 0] slaveof] eq $id1
        } else {
            fail "Drained source did not migrate to replica of target after Step 12 (myself: [get_myself 0])"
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
# 10. Regression tests for review findings: cancel order, demoted-source PSYNC
#     fence, manual failover on Target PREPARED, and exact-T ABORTED recovery
# ---------------------------------------------------------------------------
start_cluster 3 3 {tags {external:skip cluster durable_handover} overrides {
    appendonly yes
    appendfsync everysec
    aof-use-rdb-preamble yes
    cluster-node-timeout 2000
    cluster-slot-migration-durable-handover replica-fsynced
    enable-debug-command yes
}} {
    test "Rule 5 cancel order: crash before FINISH failed fsync does not send FAILOVER-REJECTED" {
        set s [durable_find_slot_owner 6 90]
        set t [durable_find_slot_owner 6 6000]
        set sr [durable_find_replica_of 6 $s]
        set tag90 [durable_populate_slot $s 90 25 "cancelord"]
        set tid [R $t CLUSTER MYID]

        R $s DEBUG SLOTMIGRATION HOLD-AT AFTER_PREPARE_BEFORE_DISCLOSURE
        assert_equal OK [R $s CLUSTER MIGRATESLOTS SLOTSRANGE 90 90 NODE $tid]
        durable_wait_slot_job_state $s 90 EXPORT waiting-for-prepare-durable
        durable_wait_slot_job_state $sr 90 EXPORT prepared-on-primary
        durable_wait_slot_job_state $t 90 IMPORT prepared

        # Wait until Source PREPARE is durably fsynced on S and ACKed by awaited replicas,
        # then arm pre-fsync abort crash and kill awaited replica S'.
        wait_for_condition 100 50 {
            [dict get [durable_get_job $s 90 EXPORT] waiting_on_replicas] == 0 &&
            [s -$s aof_pending_bio_fsync] == 0
        } else {
            fail "Source PREPARE did not become durable before abort test"
        }
        R $s DEBUG SLOTMIGRATION CRASH-AT AFTER_ABORT_FINISH_BEFORE_FSYNC TRUNCATE-UNFSYNCED
        durable_kill_node $sr
        durable_wait_node_dead $s

        # T must NOT have received FAILOVER-REJECTED (keeps hidden keys in prepared)!
        after 300
        set jt [durable_get_job $t 90 IMPORT]
        assert_equal "prepared" [dict get $jt state]
        assert_equal 25 [R $t CLUSTER COUNTKEYSINSLOT 90]

        # Restart S (Source PREPARE still open because FINISH failed was truncated)
        # and restart S' -> T resolves PREPARED and claims slot 90 cleanly!
        durable_restart_node $s
        durable_restart_node $sr
        wait_for_cluster_state ok
        durable_wait_for_slot $t 90
        durable_wait_slot_job_state $s 90 EXPORT success
        wait_for_cluster_propagation
        durable_verify_slot_keys $t 90 25 "cancelord" $tag90
        durable_assert_single_owner 6 90 $t
    }

    test "Demoted source keeps Source PREPARE fence across PSYNC and re-election" {
        set s [durable_find_slot_owner 6 91]
        set t [durable_find_slot_owner 6 6000]
        set sr [durable_find_replica_of 6 $s]
        set tag91 [durable_populate_slot $s 91 25 "demfence"]
        set tid [R $t CLUSTER MYID]

        R $t DEBUG SLOTMIGRATION HOLD-AT AFTER_TARGET_PREPARE_BEFORE_TAKEOVER
        R $s DEBUG SLOTMIGRATION HOLD-AT AFTER_PREPARE_BEFORE_GRANT
        assert_equal OK [R $s CLUSTER MIGRATESLOTS SLOTSRANGE 91 91 NODE $tid]
        durable_wait_slot_job_state $s 91 EXPORT prepared
        durable_wait_slot_job_state $sr 91 EXPORT prepared-on-primary
        durable_wait_slot_job_state $t 91 IMPORT prepared

        # Promote S' via manual failover -> old S demotes via Rule 4 and PSYNCs from S'.
        assert_equal OK [R $sr CLUSTER FAILOVER]
        wait_for_condition 150 100 {
            [cluster_has_flag [get_myself $sr] master] &&
            [cluster_has_flag [get_myself $s] slave]
        } else {
            fail "Manual failover from S to S' did not complete"
        }
        durable_wait_slot_job_state $sr 91 EXPORT prepared
        durable_wait_slot_job_state $s 91 EXPORT prepared-on-primary

        # Wait for demoted old S to come back online as replica of S' and verify fence still holds!
        wait_for_condition 100 100 {
            [string match "*master_link_status:up*" [R $s INFO replication]]
        } else {
            fail "Demoted old S did not reconnect to S'"
        }
        set js [durable_get_job $s 91 EXPORT]
        assert_equal "prepared-on-primary" [dict get $js state]
        assert_equal OK [R $s READONLY]
        assert_error "TRYAGAIN*handover*" {R $s GET "demfence:{$tag91}:0"}
        assert_equal OK [R $s READWRITE]

        # Re-elect old S back to primary while T is still held -> must stay PREPARED (fenced)!
        assert_equal OK [R $s CLUSTER FAILOVER]
        wait_for_condition 150 100 {
            [cluster_has_flag [get_myself $s] master] &&
            [cluster_has_flag [get_myself $sr] slave]
        } else {
            fail "Re-election back to old S did not complete"
        }
        durable_wait_slot_job_state $s 91 EXPORT prepared
        assert_error "TRYAGAIN*handover*" {R $s GET "demfence:{$tag91}:0"}

        # Release T -> completes handover cleanly against re-elected old S!
        R $t DEBUG SLOTMIGRATION HOLD-AT NONE
        durable_wait_for_slot $t 91
        durable_wait_slot_job_state $s 91 EXPORT success
        wait_for_cluster_propagation
        durable_verify_slot_keys $t 91 25 "demfence" $tag91
        assert_equal 0 [R $s CLUSTER COUNTKEYSINSLOT 91]
        durable_assert_single_owner 6 91 $t
    }

    test "Manual CLUSTER FAILOVER and FORCE allowed on stably Target PREPARED T'" {
        set s [durable_find_slot_owner 6 92]
        set t [durable_find_slot_owner 6 6000]
        set tr [durable_find_replica_of 6 $t]
        set tag92 [durable_populate_slot $s 92 25 "tmf1"]
        set tid [R $t CLUSTER MYID]

        R $s DEBUG SLOTMIGRATION HOLD-AT AFTER_PREPARE_BEFORE_GRANT
        assert_equal OK [R $s CLUSTER MIGRATESLOTS SLOTSRANGE 92 92 NODE $tid]
        durable_wait_slot_job_state $s 92 EXPORT prepared
        durable_wait_slot_job_state $t 92 IMPORT prepared
        durable_wait_slot_job_state $tr 92 IMPORT prepared-on-primary

        # Coordinated manual failover on stably Target PREPARED T' must be allowed!
        assert_equal OK [R $tr CLUSTER FAILOVER]
        wait_for_condition 150 100 {
            [cluster_has_flag [get_myself $tr] master] &&
            [cluster_has_flag [get_myself $t] slave]
        } else {
            fail "Manual failover on Target PREPARED T' did not complete"
        }
        durable_wait_slot_job_state $tr 92 IMPORT recovering-prepared

        R $s DEBUG SLOTMIGRATION HOLD-AT NONE
        durable_wait_for_slot $tr 92
        durable_wait_slot_job_state $s 92 EXPORT success
        wait_for_cluster_propagation
        durable_verify_slot_keys $tr 92 25 "tmf1" $tag92
        durable_assert_single_owner 6 92 $tr

        # Also verify CLUSTER FAILOVER FORCE on T' when T crashes while Target PREPARED.
        set s2 [durable_find_slot_owner 6 93]
        set t2 [durable_find_slot_owner 6 6000]
        set tr2 [durable_find_replica_of 6 $t2]
        set tag93 [durable_populate_slot $s2 93 25 "tmf2"]
        set tid2 [R $t2 CLUSTER MYID]

        R $s2 DEBUG SLOTMIGRATION HOLD-AT AFTER_PREPARE_BEFORE_GRANT
        assert_equal OK [R $s2 CLUSTER MIGRATESLOTS SLOTSRANGE 93 93 NODE $tid2]
        durable_wait_slot_job_state $s2 93 EXPORT prepared
        durable_wait_slot_job_state $t2 93 IMPORT prepared
        durable_wait_slot_job_state $tr2 93 IMPORT prepared-on-primary

        durable_kill_node $t2
        assert_equal OK [R $tr2 CLUSTER FAILOVER FORCE]
        wait_for_condition 150 100 {
            [cluster_has_flag [get_myself $tr2] master]
        } else {
            fail "CLUSTER FAILOVER FORCE on Target PREPARED T' did not complete"
        }
        R $s2 DEBUG SLOTMIGRATION HOLD-AT NONE
        durable_wait_for_slot $tr2 93
        durable_wait_slot_job_state $s2 93 EXPORT success
        durable_restart_node $t2
        wait_for_cluster_state ok
        wait_for_cluster_propagation
        durable_verify_slot_keys $tr2 93 25 "tmf2" $tag93
        durable_assert_single_owner 6 93 $tr2
    }
}

start_cluster 3 0 {tags {external:skip cluster durable_handover} overrides {
    appendonly yes
    appendfsync everysec
    aof-use-rdb-preamble yes
    cluster-node-timeout 2000
    cluster-slot-migration-durable-handover primary
    enable-debug-command yes
}} {
    test "Prepared S safely aborts when exact receipt target node T explicitly replies ABORTED" {
        set tag94 [durable_populate_slot 0 94 25 "exactab"]
        set tid [R 1 CLUSTER MYID]

        R 0 DEBUG SLOTMIGRATION HOLD-AT AFTER_PREPARE_BEFORE_GRANT
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 94 94 NODE $tid]
        durable_wait_slot_job_state 0 94 EXPORT prepared
        durable_wait_slot_job_state 1 94 IMPORT prepared
        set job_name [dict get [durable_get_job 0 94 EXPORT] name]

        # Simulate exact target T explicitly aborting (FINISH failed in T's AOF).
        set t_dir [lindex [R 1 CONFIG GET dir] 1]
        durable_kill_node 1
        set aof_dir [file join $t_dir "appendonlydir"]
        set incr_files [lsort [glob [file join $aof_dir "*.incr.aof"]]]
        set incr_file [lindex $incr_files end]
        set fp [open $incr_file a]
        fconfigure $fp -translation binary
        puts -nonewline $fp "*7\r\n\$7\r\nCLUSTER\r\n\$9\r\nSYNCSLOTS\r\n\$6\r\nFINISH\r\n\$5\r\nSTATE\r\n\$6\r\nfailed\r\n\$4\r\nNAME\r\n\$40\r\n${job_name}\r\n"
        close $fp

        durable_restart_node 1
        wait_for_cluster_state ok
        durable_wait_slot_job_state 1 94 IMPORT failed

        # Release S -> S probes exact T, hears ABORTED, fsyncs FINISH failed, unhides slot 94!
        R 0 DEBUG SLOTMIGRATION HOLD-AT NONE
        durable_wait_slot_job_state 0 94 EXPORT failed
        wait_for_cluster_propagation
        durable_verify_slot_keys 0 94 25 "exactab" $tag94
        assert_equal 0 [R 1 CLUSTER COUNTKEYSINSLOT 94]
        durable_assert_single_owner 3 94 0
    }
}

# ---------------------------------------------------------------------------
# 11. K1 (claim_epoch across restart & source failover) and J4 (HIDDEN_SLOTS
#     on promoted T' and relay-only same-shard UPDATE)
# ---------------------------------------------------------------------------
start_cluster 3 3 {tags {external:skip cluster durable_handover} overrides {
    appendonly yes
    appendfsync everysec
    aof-use-rdb-preamble yes
    cluster-node-timeout 2000
    cluster-slot-migration-durable-handover replica-fsynced
    enable-debug-command yes
}} {
    test "K1: restarted T claims at exact claim_epoch via RESOLVE and crashes before PONG -> T' ends above" {
        set s [durable_find_slot_owner 6 100]
        set t [durable_find_slot_owner 6 6000]
        set tr [durable_find_replica_of 6 $t]
        if {[string compare [R $t CLUSTER MYID] [R $tr CLUSTER MYID]] > 0} {
            assert_equal OK [R $tr CLUSTER FAILOVER]
            wait_for_condition 150 100 {
                [cluster_has_flag [get_myself $tr] master] &&
                [cluster_has_flag [get_myself $t] slave]
            } else {
                fail "Pre-test failover to orient T < T' failed"
            }
            wait_for_cluster_propagation
            set tmp $t; set t $tr; set tr $tmp
        }
        assert {[string compare [R $t CLUSTER MYID] [R $tr CLUSTER MYID]] < 0}

        set tag100 [durable_populate_slot $s 100 30 "k1rst"]
        set tid [R $t CLUSTER MYID]
        set t_cfg [file join [lindex [R $t CONFIG GET dir] 1] [lindex [R $t CONFIG GET cluster-config-file] 1]]

        R $s DEBUG SLOTMIGRATION HOLD-AT AFTER_PREPARE_BEFORE_GRANT
        assert_equal OK [R $s CLUSTER MIGRATESLOTS SLOTSRANGE 100 100 NODE $tid]
        durable_wait_slot_job_state $s 100 EXPORT prepared
        durable_wait_slot_job_state $t 100 IMPORT prepared
        set job_name [dict get [durable_get_job $s 100 EXPORT] name]
        set claim_ep [durable_read_claim_epoch_from_aof $s $job_name]
        assert {$claim_ep > 0}

        # Kill T before takeover, restart T into recovering-prepared while S is still held.
        durable_kill_node $t
        durable_restart_node $t
        durable_wait_slot_job_state $t 100 IMPORT recovering-prepared

        # Arm crash-before-PONG on restarted T, then release S so T claims via RESOLVE PREPARED
        # at exact claim_epoch and crashes before PONG leaves!
        R $t DEBUG SLOTMIGRATION CRASH-AT AFTER_FINISH_FSYNC_BEFORE_PONG
        R $s DEBUG SLOTMIGRATION HOLD-AT NONE
        durable_wait_node_dead $t

        # Verify T's persisted nodes.conf recorded exact claim_epoch!
        set fp [open $t_cfg r]
        set cfg_data [read $fp]
        close $fp
        set found_t_ep 0
        foreach line [split $cfg_data "\n"] {
            if {[string first $tid $line] == 0} {
                set found_t_ep [lindex [split $line " "] 6]
                break
            }
        }
        assert_equal $claim_ep $found_t_ep

        # T' promotes strictly above claim_epoch and takes over slot 100!
        wait_for_condition 150 100 {
            [cluster_has_flag [get_myself $tr] master] && [durable_is_slot_on_node $tr 100]
        } else {
            fail "Promoted T' ($tr) did not take over slot 100"
        }
        assert {[durable_node_config_epoch $tr] > $claim_ep}
        durable_wait_slot_job_state $s 100 EXPORT success

        set tag6000 [key_tag_for_slot 6000]
        assert_equal OK [R $tr SET "k1rst_new1:{${tag100}}" "v1"]
        assert_equal OK [R $tr SET "k1rst_new2:{${tag6000}}" "v2"]

        durable_restart_node $t
        wait_for_cluster_state ok
        wait_for_cluster_propagation
        wait_for_condition 150 100 {
            [cluster_has_flag [get_myself $t] slave] && [cluster_has_flag [get_myself $tr] master]
        } else {
            fail "Returning T ($t) did not demote cleanly to replica of T' ($tr)"
        }
        assert_equal "v1" [R $tr GET "k1rst_new1:{${tag100}}"]
        assert_equal "v2" [R $tr GET "k1rst_new2:{${tag6000}}"]
        durable_assert_single_owner 6 100 $tr
    }

    test "K1: S fails over to S' before T claims -> T claims at exact claim_epoch below S' and S' accepts" {
        set s [durable_find_slot_owner 6 101]
        set t [durable_find_slot_owner 6 6000]
        set sr [durable_find_replica_of 6 $s]
        set tag101 [durable_populate_slot $s 101 30 "k1sfail"]
        set tid [R $t CLUSTER MYID]

        R $t DEBUG SLOTMIGRATION HOLD-AT AFTER_TARGET_PREPARE_BEFORE_TAKEOVER
        R $s DEBUG SLOTMIGRATION HOLD-AT AFTER_PREPARE_BEFORE_GRANT
        assert_equal OK [R $s CLUSTER MIGRATESLOTS SLOTSRANGE 101 101 NODE $tid]
        durable_wait_slot_job_state $s 101 EXPORT prepared
        durable_wait_slot_job_state $sr 101 EXPORT prepared-on-primary
        durable_wait_slot_job_state $t 101 IMPORT prepared
        set job_name [dict get [durable_get_job $s 101 EXPORT] name]
        set claim_ep [durable_read_claim_epoch_from_aof $s $job_name]
        assert {$claim_ep > 0}

        # Fail over S -> S' BEFORE T claims (S' gets configEpoch > claim_epoch).
        assert_equal OK [R $sr CLUSTER FAILOVER]
        wait_for_condition 150 100 {
            [cluster_has_flag [get_myself $sr] master] &&
            [dict get [durable_get_job $sr 101 EXPORT] state] eq "prepared"
        } else {
            fail "S' ($sr) did not promote into prepared state"
        }
        assert {[durable_node_config_epoch $sr] > $claim_ep}
        R $s DEBUG SLOTMIGRATION HOLD-AT NONE

        # Release T -> T resolves PREPARED from S', claims at exact claim_epoch (< S'.configEpoch),
        # and S' accepts T's claim!
        R $t DEBUG SLOTMIGRATION HOLD-AT NONE
        durable_wait_for_slot $t 101
        durable_wait_slot_job_state $sr 101 EXPORT success
        wait_for_cluster_propagation

        assert_equal $claim_ep [durable_node_config_epoch $t]
        durable_verify_slot_keys $t 101 30 "k1sfail" $tag101
        durable_assert_single_owner 6 101 $t
    }

    test "J4 (replica-fsynced): promoted T' with open Target PREPARE advertises HIDDEN_SLOTS and demotes returning old T" {
        set s [durable_find_slot_owner 6 102]
        set t [durable_find_slot_owner 6 6000]
        set tr [durable_find_replica_of 6 $t]
        set tag102 [durable_populate_slot $s 102 35 "j4hidt"]
        set tid [R $t CLUSTER MYID]

        # Hold T' before takeover so old T returns while T' is still in failover-granted!
        R $tr DEBUG SLOTMIGRATION HOLD-AT AFTER_TARGET_PREPARE_BEFORE_TAKEOVER
        R $t DEBUG SLOTMIGRATION CRASH-AT AFTER_FINISH_FSYNC_BEFORE_PONG
        assert_equal OK [R $s CLUSTER MIGRATESLOTS SLOTSRANGE 102 102 NODE $tid]
        durable_wait_node_dead $t

        wait_for_condition 150 100 {
            [cluster_has_flag [get_myself $tr] master] &&
            [durable_get_job $tr 102 IMPORT] ne "" &&
            [dict get [durable_get_job $tr 102 IMPORT] state] eq "failover-granted"
        } else {
            fail "Promoted T' ($tr) did not reach failover-granted hold"
        }

        # Restart old T while T' holds open Target PREPARE (advertising slot 102 in HIDDEN_SLOTS).
        # Old T MUST demote to replica of T' and never accept writes to slot 102!
        durable_restart_node $t
        wait_for_condition 150 100 {
            [cluster_has_flag [get_myself $t] slave]
        } else {
            fail "Old T ($t) did not demote via T''s HIDDEN_SLOTS advertisement"
        }
        assert_error "*MOVED*" {R $t SET "lost:{${tag102}}:0" "should-not-write"}

        # Release T' -> completes takeover cleanly with all 35 keys intact!
        R $tr DEBUG SLOTMIGRATION HOLD-AT NONE
        durable_wait_for_slot $tr 102
        durable_wait_slot_job_state $s 102 EXPORT success
        wait_for_cluster_propagation
        durable_verify_slot_keys $tr 102 35 "j4hidt" $tag102
        durable_assert_single_owner 6 102 $tr
    }

    test "J4 (relay-only UPDATE): returning old S without AOF demotes via relayed UPDATE from a third node" {
        set s [durable_find_slot_owner 6 103]
        set t [durable_find_slot_owner 6 6000]
        set sr [durable_find_replica_of 6 $s]
        set tag103 [durable_populate_slot $s 103 30 "j4relay"]
        set tid [R $t CLUSTER MYID]

        R $t DEBUG SLOTMIGRATION HOLD-AT AFTER_TARGET_PREPARE_BEFORE_TAKEOVER
        R $s DEBUG SLOTMIGRATION HOLD-AT AFTER_PREPARE_BEFORE_GRANT
        assert_equal OK [R $s CLUSTER MIGRATESLOTS SLOTSRANGE 103 103 NODE $tid]
        durable_wait_slot_job_state $s 103 EXPORT prepared
        durable_wait_slot_job_state $sr 103 EXPORT prepared-on-primary
        durable_wait_slot_job_state $t 103 IMPORT prepared

        set s_dir [lindex [R $s CONFIG GET dir] 1]
        durable_kill_node $s

        # Wait for S' to auto-promote into prepared and broadcast HIDDEN_SLOTS to all peers.
        wait_for_condition 150 100 {
            [cluster_has_flag [get_myself $sr] master] &&
            [durable_get_job $sr 103 EXPORT] ne "" &&
            [dict get [durable_get_job $sr 103 EXPORT] state] eq "prepared"
        } else {
            fail "S' ($sr) did not promote into prepared state"
        }
        after 500

        # Wipe old S's AOF AND freeze S' (SIGSTOP) so S' can neither send nor receive
        # any cluster-bus packets — old S must demote solely via a third node's relayed UPDATE!
        foreach f [glob -nocomplain [file join $s_dir "appendonlydir" "*"]] {
            file delete -force $f
        }
        set sr_pid [srv -$sr pid]
        pause_process $sr_pid

        durable_restart_node $s
        wait_for_condition 150 100 {
            [cluster_has_flag [get_myself $s] slave]
        } else {
            resume_process $sr_pid
            fail "Returning old S ($s) without AOF did not demote via relayed UPDATE while S' was frozen (nodes: [get_cluster_nodes $s])"
        }
        resume_process $sr_pid
        assert {[durable_count_log_matches $s "Processing UPDATE message"] >= 1}
        R $t DEBUG SLOTMIGRATION HOLD-AT NONE
        durable_wait_for_slot $t 103
        durable_wait_slot_job_state $sr 103 EXPORT success
        wait_for_cluster_state ok
        wait_for_cluster_propagation
        durable_verify_slot_keys $t 103 30 "j4relay" $tag103
        durable_assert_single_owner 6 103 $t
    }
}

# ---------------------------------------------------------------------------
# 12. J4 regression tests: mode "no" and mode "primary" preserve returning T's
#     slot with zero data loss and zero settled UPDATE/Mismatch log storm
# ---------------------------------------------------------------------------
start_cluster 3 3 {tags {external:skip cluster durable_handover} overrides {
    appendonly yes
    appendfsync everysec
    aof-use-rdb-preamble yes
    cluster-node-timeout 5000
    cluster-slot-migration-durable-handover no
    enable-debug-command yes
}} {
    test "J4 (mode no): returning T keeps slot without data loss and produces zero settled UPDATE storm" {
        set s [durable_find_slot_owner 6 110]
        set t [durable_find_slot_owner 6 6000]
        set u [durable_find_slot_owner 6 12000]
        set tr [durable_find_replica_of 6 $t]
        set tag110 [durable_populate_slot $s 110 50 "j4no"]
        set tid [R $t CLUSTER MYID]

        # Drop cluster-bus packets on every node except T so nobody hears T's claim.
        for {set i 0} {$i < 6} {incr i} {
            if {$i != $t} { R $i DEBUG DROP-CLUSTER-PACKET-FILTER -2 }
        }
        assert_equal OK [R $s CLUSTER MIGRATESLOTS SLOTSRANGE 110 110 NODE $tid]
        durable_wait_for_slot $t 110
        after 300

        # Kill T, clear drop filters, bump unrelated primary U's epoch, wait for T'
        # to observe U's epoch, and promote T' via TAKEOVER strictly above T's epoch.
        set sid [R $s CLUSTER MYID]
        set uid [R $u CLUSTER MYID]
        set t_epoch [durable_node_config_epoch $t]
        durable_kill_node $t
        # Drain any in-flight packet from T while drop filter -2 is still active.
        after 250
        for {set i 0} {$i < 6} {incr i} {
            if {$i != $t} { R $i DEBUG DROP-CLUSTER-PACKET-FILTER -1 }
        }
        # Confirm T' never learned of T's claim on slot 110.
        assert_equal 1 [durable_slot_ranges_contains_slot [dict get [cluster_get_node_by_id $tr $sid] slots] 110]
        R $u CLUSTER BUMPEPOCH
        set u_epoch [durable_node_config_epoch $u]
        wait_for_condition 100 50 {
            [durable_peer_config_epoch $tr $uid] >= $u_epoch
        } else {
            fail "T' ($tr) did not observe U's bumped configEpoch ($u_epoch)"
        }
        assert_equal OK [R $tr CLUSTER FAILOVER TAKEOVER]
        wait_for_condition 150 100 {
            [cluster_has_flag [get_myself $tr] master]
        } else {
            fail "T' ($tr) did not promote after T died"
        }
        assert {[durable_node_config_epoch $tr] > $t_epoch}

        # Restart T: T' has no HIDDEN_SLOTS, so T keeps slot 110 with all 50 keys intact!
        durable_restart_node $t
        wait_for_cluster_state ok
        wait_for_cluster_propagation
        durable_assert_single_owner 6 110 $t
        durable_verify_slot_keys $t 110 50 "j4no" $tag110

        # Settled traffic check: zero extra UPDATE or Mismatch spam once settled!
        after 500
        set upd_before [durable_count_log_matches $t "Processing UPDATE message"]
        set miss_before [durable_count_log_matches $u "Mismatch in topology information"]
        after 2000
        set upd_after [durable_count_log_matches $t "Processing UPDATE message"]
        set miss_after [durable_count_log_matches $u "Mismatch in topology information"]
        assert_equal $upd_before $upd_after
        assert_equal $miss_before $miss_after
    }
}

start_cluster 3 3 {tags {external:skip cluster durable_handover} overrides {
    appendonly yes
    appendfsync everysec
    aof-use-rdb-preamble yes
    cluster-node-timeout 5000
    cluster-slot-migration-durable-handover primary
    enable-debug-command yes
}} {
    test "J4 (mode primary): T' without Target PREPARE advertises no HIDDEN_SLOTS; returning T keeps slot" {
        set s [durable_find_slot_owner 6 111]
        set t [durable_find_slot_owner 6 6000]
        set u [durable_find_slot_owner 6 12000]
        set tr [durable_find_replica_of 6 $t]
        set tag111 [durable_populate_slot $s 111 40 "j4prim"]
        set tid [R $t CLUSTER MYID]

        # Kill T' before migration so in primary mode T' never receives Target PREPARE.
        durable_kill_node $tr
        for {set i 0} {$i < 6} {incr i} {
            if {$i != $t && $i != $tr} { R $i DEBUG DROP-CLUSTER-PACKET-FILTER -2 }
        }
        assert_equal OK [R $s CLUSTER MIGRATESLOTS SLOTSRANGE 111 111 NODE $tid]
        durable_wait_for_slot $t 111
        after 300

        set uid [R $u CLUSTER MYID]
        set t_epoch [durable_node_config_epoch $t]
        durable_kill_node $t
        # Drain any in-flight packet from T while drop filter -2 is still active.
        after 250
        for {set i 0} {$i < 6} {incr i} {
            if {$i != $t && $i != $tr} { R $i DEBUG DROP-CLUSTER-PACKET-FILTER -1 }
        }
        durable_restart_node $tr
        R $u CLUSTER BUMPEPOCH
        set u_epoch [durable_node_config_epoch $u]
        wait_for_condition 100 100 {
            [durable_peer_config_epoch $tr $uid] >= $u_epoch
        } else {
            fail "T' ($tr) did not observe U's bumped configEpoch ($u_epoch)"
        }
        assert_equal OK [R $tr CLUSTER FAILOVER TAKEOVER]
        wait_for_condition 150 100 {
            [cluster_has_flag [get_myself $tr] master]
        } else {
            fail "T' ($tr) did not promote after T died"
        }
        assert {[durable_node_config_epoch $tr] > $t_epoch}

        durable_restart_node $t
        wait_for_cluster_state ok
        wait_for_cluster_propagation
        durable_assert_single_owner 6 111 $t
        durable_verify_slot_keys $t 111 40 "j4prim" $tag111
    }
}

# ---------------------------------------------------------------------------
# 13. K2 (Source & Target demotion mid-abort), T abort order crash, flushed
#     FAILOVER-REJECTED, HOLD-AT hooks, pause-guarded FINISH, & Section 7 edges
# ---------------------------------------------------------------------------
start_cluster 3 6 {tags {external:skip cluster durable_handover} overrides {
    appendonly yes
    appendfsync everysec
    aof-use-rdb-preamble yes
    cluster-node-timeout 2000
    cluster-slot-migration-durable-handover replica-fsynced
    enable-debug-command yes
}} {
    test "K2 (Source): demotion after FINISH failed closes job immediately without stuck fence" {
        set s [durable_find_slot_owner 9 120]
        set t [durable_find_slot_owner 9 6000]
        set s_reps [durable_find_all_replicas_of 9 $s]
        assert_equal 2 [llength $s_reps]
        set sr1 [lindex $s_reps 0]
        set sr2 [lindex $s_reps 1]
        set tag120 [durable_populate_slot $s 120 25 "k2src"]
        set tid [R $t CLUSTER MYID]

        R $s DEBUG SLOTMIGRATION HOLD-AT AFTER_PREPARE_BEFORE_DISCLOSURE
        R $t DEBUG SLOTMIGRATION HOLD-AT AFTER_TARGET_ABORT_FINISH_BEFORE_DELETE
        assert_equal OK [R $s CLUSTER MIGRATESLOTS SLOTSRANGE 120 120 NODE $tid]
        durable_wait_slot_job_state $s 120 EXPORT waiting-for-prepare-durable
        durable_wait_slot_job_state $sr1 120 EXPORT prepared-on-primary
        durable_wait_slot_job_state $sr2 120 EXPORT prepared-on-primary
        wait_for_condition 100 50 {
            [dict get [durable_get_job $s 120 EXPORT] waiting_on_replicas] == 0
        } else {
            fail "Awaited replicas did not ACK Source PREPARE"
        }

        # Kill sr1 while AFTER_PREPARE_BEFORE_DISCLOSURE is still armed:
        # S detects lost_replica -> enters aborting-pre-disclosure, writes & fsyncs
        # FINISH failed, replicates it to sr2, and waits for sr1 or T (held in aborting)!
        durable_kill_node $sr1
        durable_wait_slot_job_state $s 120 EXPORT aborting-pre-disclosure
        durable_wait_slot_job_state $sr2 120 EXPORT failed

        # Promote sr2 via FORCE while S is still in aborting-pre-disclosure (finish_propagated=true).
        assert_equal OK [R $sr2 CLUSTER FAILOVER FORCE]
        wait_for_condition 150 100 {
            [cluster_has_flag [get_myself $sr2] master] && [cluster_has_flag [get_myself $s] slave]
        } else {
            fail "sr2 did not promote via FORCE"
        }
        R $s DEBUG SLOTMIGRATION HOLD-AT NONE
        R $t DEBUG SLOTMIGRATION HOLD-AT NONE
        durable_wait_slot_job_state $t 120 IMPORT failed

        # Old S MUST have closed the cancelled job as failed (NOT stuck in prepared-on-primary)!
        durable_wait_slot_job_state $s 120 EXPORT failed
        assert_equal OK [R $s READONLY]
        assert_equal "val-120-0" [R $s GET "k2src:{${tag120}}:0"]
        assert_equal OK [R $s READWRITE]

        # Fail back to old S -> serves slot 120 immediately without getting fenced!
        assert_equal OK [R $s CLUSTER FAILOVER]
        wait_for_condition 150 100 {
            [cluster_has_flag [get_myself $s] master]
        } else {
            fail "Failback to old S did not complete"
        }
        assert_equal "val-120-0" [R $s GET "k2src:{${tag120}}:0"]
        durable_restart_node $sr1
        wait_for_cluster_state ok
        durable_assert_single_owner 9 120 $s
    }

    test "K2 (Target) and T abort order crash before deletes clean up without stuck receipt" {
        set s [durable_find_slot_owner 9 121]
        set t [durable_find_slot_owner 9 6000]
        set t_reps [durable_find_all_replicas_of 9 $t]
        set tr1 [lindex $t_reps 0]
        set tag121 [durable_populate_slot $s 121 20 "k2tgt"]
        set tid [R $t CLUSTER MYID]

        # Hold T right after FINISH failed is fsynced and before deletes; trigger pre-disclosure
        # rejection via external CLIENT PAUSE WRITE on S when S holds at BEFORE_SOURCE_PREPARE.
        R $s DEBUG SLOTMIGRATION HOLD-AT BEFORE_SOURCE_PREPARE
        R $t DEBUG SLOTMIGRATION HOLD-AT AFTER_TARGET_ABORT_FINISH_BEFORE_DELETE
        assert_equal OK [R $s CLUSTER MIGRATESLOTS SLOTSRANGE 121 121 NODE $tid]
        durable_wait_slot_job_state $s 121 EXPORT failover-paused
        durable_wait_slot_job_state $t 121 IMPORT prepared

        assert_equal OK [R $s CLIENT PAUSE 5000 WRITE]
        R $s DEBUG SLOTMIGRATION HOLD-AT NONE
        durable_wait_slot_job_state $t 121 IMPORT aborting
        durable_wait_slot_job_state $tr1 121 IMPORT failed
        assert_equal OK [R $s CLIENT UNPAUSE]

        # Promote T' while T is still in SLOT_IMPORT_ABORTING (finish_propagated=true).
        assert_equal OK [R $tr1 CLUSTER FAILOVER FORCE]
        wait_for_condition 150 100 {
            [cluster_has_flag [get_myself $tr1] master] && [cluster_has_flag [get_myself $t] slave]
        } else {
            fail "tr1 did not promote via FORCE"
        }
        R $t DEBUG SLOTMIGRATION HOLD-AT NONE
        durable_wait_slot_job_state $t 121 IMPORT failed
        wait_for_cluster_propagation

        # Now test T abort order crash: crash new target ($tr1) right after durable FINISH failed
        # and BEFORE hidden key deletes; restart must purge all leftover keys in unowned slot 122!
        set tag122 [durable_populate_slot $s 122 25 "tabort"]
        set tr1_id [R $tr1 CLUSTER MYID]
        R $s DEBUG SLOTMIGRATION HOLD-AT BEFORE_SOURCE_PREPARE
        R $tr1 DEBUG SLOTMIGRATION CRASH-AT AFTER_TARGET_ABORT_FINISH_BEFORE_DELETE
        assert_equal OK [R $s CLUSTER MIGRATESLOTS SLOTSRANGE 122 122 NODE $tr1_id]
        durable_wait_slot_job_state $s 122 EXPORT failover-paused
        durable_wait_slot_job_state $tr1 122 IMPORT prepared

        assert_equal OK [R $s CLIENT PAUSE 5000 WRITE]
        R $s DEBUG SLOTMIGRATION HOLD-AT NONE
        durable_wait_node_dead $tr1
        assert_equal OK [R $s CLIENT UNPAUSE]

        durable_restart_node $tr1
        wait_for_cluster_state ok
        wait_for_cluster_propagation
        assert_equal 0 [R $tr1 CLUSTER COUNTKEYSINSLOT 122]
        durable_verify_slot_keys $s 122 25 "tabort" $tag122
        durable_assert_single_owner 9 122 $s
    }
}

start_cluster 3 0 {tags {external:skip cluster durable_handover} overrides {
    appendonly yes
    appendfsync everysec
    aof-use-rdb-preamble yes
    cluster-node-timeout 2000
    cluster-slot-migration-durable-handover primary
    enable-debug-command yes
}} {
    test "HOLD-AT BEFORE_SOURCE_PREPARE resumes cleanly and flushed FAILOVER-REJECTED reaches T in primary mode" {
        set tag130 [durable_populate_slot 0 130 20 "holdbsp"]
        set tid [R 1 CLUSTER MYID]

        # 1) HOLD-AT BEFORE_SOURCE_PREPARE holds in failover-paused and resumes on HOLD-AT NONE.
        R 0 DEBUG SLOTMIGRATION HOLD-AT BEFORE_SOURCE_PREPARE
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 130 130 NODE $tid]
        durable_wait_slot_job_state 0 130 EXPORT failover-paused
        durable_wait_slot_job_state 1 130 IMPORT prepared
        after 200
        assert_equal "failover-paused" [dict get [durable_get_job 0 130 EXPORT] state]
        R 0 DEBUG SLOTMIGRATION HOLD-AT NONE
        durable_wait_for_slot 1 130
        durable_wait_slot_job_state 0 130 EXPORT success
        durable_verify_slot_keys 1 130 20 "holdbsp" $tag130

        # 2) In primary mode, pre-PREPARE rejection flushes FAILOVER-REJECTED before closing
        #    so T learns via FAILOVER-REJECTED ("Failover rejected by source"), not RESOLVE.
        set tag131 [durable_populate_slot 0 131 20 "flrej"]
        R 0 DEBUG SLOTMIGRATION HOLD-AT BEFORE_SOURCE_PREPARE
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 131 131 NODE $tid]
        durable_wait_slot_job_state 0 131 EXPORT failover-paused
        durable_wait_slot_job_state 1 131 IMPORT prepared
        assert_equal OK [R 0 CLIENT PAUSE 5000 WRITE]
        R 0 DEBUG SLOTMIGRATION HOLD-AT NONE
        durable_wait_slot_job_state 1 131 IMPORT failed
        durable_wait_slot_job_state 0 131 EXPORT failed
        assert_equal OK [R 0 CLIENT UNPAUSE]
        assert_equal "Failover rejected by source" [dict get [durable_get_job 1 131 IMPORT] message]
        durable_verify_slot_keys 0 131 20 "flrej" $tag131
    }

    test "Pause-guarded FINISH success (SLOT_IMPORT_COMPLETING), minority partition cancel, and CLUSTER RESET HARD" {
        set tag132 [durable_populate_slot 0 132 20 "pfin"]
        set tid [R 1 CLUSTER MYID]

        # 1) Migrate slot 132 to node 1, strip the trailing FINISH success from node 1's
        #    incremental AOF (simulating crash after nodes.conf before FINISH reached disk),
        #    then run DEBUG LOADAOF while CLIENT PAUSE WRITE is active -> must enter completing
        #    without asserting/crashing and finish SUCCESS once pause ends!
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 132 132 NODE $tid]
        durable_wait_for_slot 1 132
        durable_wait_slot_job_state 0 132 EXPORT success
        durable_wait_slot_job_state 1 132 IMPORT success
        wait_for_cluster_propagation
        set job132 [dict get [durable_get_job 1 132 IMPORT] name]

        # Wait for node 1's AOF to flush, then strip the final CLUSTER SYNCSLOTS FINISH command.
        wait_for_condition 100 50 {
            [s -1 aof_pending_bio_fsync] == 0
        } else {
            fail "Node 1 AOF did not flush"
        }
        set t_dir [lindex [R 1 CONFIG GET dir] 1]
        set incr_file [lindex [lsort [glob [file join $t_dir "appendonlydir" "*.incr.aof"]]] end]
        set fp [open $incr_file r]
        fconfigure $fp -translation binary
        set data [read $fp]
        close $fp
        set fin_pos [string last "*7\r\n\$7\r\nCLUSTER\r\n\$9\r\nSYNCSLOTS\r\n\$6\r\nFINISH\r\n" $data]
        assert {$fin_pos > 0}
        set fp [open $incr_file w]
        fconfigure $fp -translation binary
        puts -nonewline $fp [string range $data 0 [expr {$fin_pos - 1}]]
        close $fp

        assert_equal OK [R 1 CLIENT PAUSE 1500 WRITE]
        assert_equal OK [R 1 DEBUG LOADAOF]
        assert_equal "completing" [dict get [durable_get_job_by_name 1 $job132] state]
        assert_equal "val-132-0" [R 1 GET "pfin:{${tag132}}:0"]
        assert_equal OK [R 1 CLIENT UNPAUSE]
        durable_wait_job_state 1 $job132 success
        durable_verify_slot_keys 1 132 20 "pfin" $tag132

        # 2) Minority partition during WAIT_PREPARE_DURABLE: drop packets on S until S sees
        #    cluster_state:fail -> Rule 5 auto-cancels pre-disclosure cleanly!
        set tag133 [durable_populate_slot 0 133 20 "minpart"]
        R 0 DEBUG SLOTMIGRATION HOLD-AT AFTER_PREPARE_BEFORE_DISCLOSURE
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 133 133 NODE $tid]
        durable_wait_slot_job_state 0 133 EXPORT waiting-for-prepare-durable
        R 0 DEBUG DROP-CLUSTER-PACKET-FILTER -2
        wait_for_condition 150 100 {
            [string match "*cluster_state:fail*" [R 0 CLUSTER INFO]]
        } else {
            fail "S did not enter cluster_state:fail during partition"
        }
        R 0 DEBUG SLOTMIGRATION HOLD-AT NONE
        durable_wait_slot_job_state 0 133 EXPORT failed
        R 0 DEBUG DROP-CLUSTER-PACKET-FILTER -1
        wait_for_cluster_state ok
        durable_wait_slot_job_state 1 133 IMPORT failed
        durable_verify_slot_keys 0 133 20 "minpart" $tag133

        # 3) CLUSTER RESET SOFT is refused during open durable handover;
        #    CLUSTER RESET HARD clears open Target/Source PREPARE cleanly on empty primaries.
        assert_equal OK [R 0 FLUSHALL]
        assert_equal OK [R 1 FLUSHALL]
        R 0 DEBUG SLOTMIGRATION HOLD-AT AFTER_PREPARE_BEFORE_GRANT
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 134 134 NODE $tid]
        durable_wait_slot_job_state 1 134 IMPORT prepared
        assert_error "*CLUSTER RESET SOFT cannot be called*" {R 1 CLUSTER RESET SOFT}
        assert_error "*CLUSTER RESET SOFT cannot be called*" {R 0 CLUSTER RESET SOFT}
        assert_equal OK [R 1 CLUSTER RESET HARD]
        assert_equal {} [R 1 CLUSTER GETSLOTMIGRATIONS]
        assert_equal OK [R 0 CLUSTER RESET HARD]
        assert_equal {} [R 0 CLUSTER GETSLOTMIGRATIONS]
    }
}
