# Reply blocking on the target of an atomic slot migration: a key the import
# client writes must not be served before it is durable on the target.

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

start_cluster 3 0 {tags {logreqres:skip external:skip cluster network durability} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes auto-aof-rewrite-percentage 0}} {
    set tag "{6ZJ}"
    set node0_id [R 0 CLUSTER MYID]

    test "A key imported by slot migration is held until it is durable on the target" {
        R 2 set $tag:k imported-value
        R 0 DEBUG reply-blocking-pause aof
        assert_match "OK" [R 2 CLUSTER MIGRATESLOTS SLOTSRANGE 16383 16383 NODE $node0_id]
        wait_for_condition 100 100 {
            [is_slot_migrated 0 16383]
        } else {
            R 0 DEBUG reply-blocking-resume aof
            fail "slot was not migrated"
        }
        set rd [valkey_deferring_client 0]
        $rd get $tag:k
        after 300
        set fd [$rd channel]
        fconfigure $fd -blocking 0
        set got [read $fd]
        fconfigure $fd -blocking 1
        R 0 DEBUG reply-blocking-resume aof
        assert_equal "" $got
        assert_equal imported-value [$rd read]
        $rd close
    }

    test "SYNCSLOTS ACK control frames do not advance data-write offset, while imported writes after ESTABLISH do" {
        set src_id [R 2 CLUSTER MYID]
        set tag2 "{15179}"
        set slot2 [R 2 cluster keyslot $tag2:k]
        assert_equal 16382 $slot2
        set imp [valkey_deferring_client 0]
        set sub [valkey_deferring_client 0]
        set rd [valkey_deferring_client 0]
        $sub subscribe asm:ch
        $sub read
        try {
            set job_name [string repeat "a" 40]
            $imp cluster syncslots establish name $job_name source $src_id slotsrange $slot2 $slot2
            assert_equal OK [$imp read]
            set est_off [getInfoProperty [R 0 info debug] reply_blocking_last_data_write_repl_offset]
            wait_for_condition 100 20 {
                [getInfoProperty [R 0 info debug] reply_blocking_previous_acked_offset] >= $est_off
            } else {
                fail "ESTABLISH did not become durable"
            }
            R 0 DEBUG reply-blocking-pause aof
            set repl0 [getInfoProperty [R 0 info replication] master_repl_offset]
            # 1. Non-data control frame advances master_repl_offset without
            # advancing last_data_write_repl_offset or holding PUBLISH/KEYS.
            $imp cluster syncslots ack
            wait_for_condition 50 20 {
                [getInfoProperty [R 0 info replication] master_repl_offset] > $repl0
            } else {
                fail "SYNCSLOTS ACK did not advance master_repl_offset"
            }
            assert_equal $est_off [getInfoProperty [R 0 info debug] reply_blocking_last_data_write_repl_offset]
            assert_equal 1 [R 0 publish asm:ch m1]
            assert_equal {message asm:ch m1} [$sub read]
            assert_morethan_equal [llength [R 0 keys *]] 0

            # 2. A single real imported write after ESTABLISH is durable must
            # advance master_repl_offset by 1 (not double-incremented by
            # propagateNow) and advance last_data_write_repl_offset so a read
            # of the imported key is held until durable.
            set repl1 [getInfoProperty [R 0 info replication] master_repl_offset]
            $imp set $tag2:single v-single
            wait_for_condition 50 20 {
                [getInfoProperty [R 0 info replication] master_repl_offset] > $repl1
            } else {
                fail "imported SET did not advance master_repl_offset"
            }
            assert_equal [expr {$repl1 + 1}] [getInfoProperty [R 0 info replication] master_repl_offset]
            assert_equal [expr {$repl1 + 1}] [getInfoProperty [R 0 info debug] reply_blocking_last_data_write_repl_offset]
            assert_equal 1 [R 0 publish asm:ch m2]
            $rd keys *
            wait_for_condition 50 20 {
                [getInfoProperty [R 0 info debug] reply_blocking_clients_waiting_ack] == 2
            } else {
                fail "subscriber and KEYS * were not held behind imported write"
            }
            R 0 DEBUG reply-blocking-resume aof
            assert_equal {message asm:ch m2} [$sub read]
            assert_morethan_equal [llength [$rd read]] 0
        } finally {
            catch {R 0 DEBUG reply-blocking-resume aof}
            catch {$rd close}
            catch {$imp close}
            catch {$sub close}
            wait_for_condition 100 50 {
                ![string match "*state*wait-ack*" [R 0 CLUSTER GETSLOTMIGRATIONS]] &&
                ![string match "*state*receiving-snapshot*" [R 0 CLUSTER GETSLOTMIGRATIONS]] &&
                ![string match "*state*cleaning-up*" [R 0 CLUSTER GETSLOTMIGRATIONS]]
            } else {
                fail "synthetic slot import did not clean up"
            }
        }
    }
}

start_cluster 1 0 {tags {logreqres:skip external:skip cluster durability} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes auto-aof-rewrite-percentage 0}} {
    test "CLUSTER GETKEYSINSLOT is held while a write to the slot is not durable" {
        set slot [R 0 cluster keyslot gk:k]
        R 0 DEBUG reply-blocking-pause aof
        set w [valkey_deferring_client 0]
        $w set gk:k v
        set rd [valkey_deferring_client 0]
        $rd cluster getkeysinslot $slot 10
        after 300
        set fd [$rd channel]
        fconfigure $fd -blocking 0
        set got [read $fd]
        fconfigure $fd -blocking 1
        R 0 DEBUG reply-blocking-resume aof
        assert_equal "" $got
        assert_equal OK [$w read]
        assert_equal {gk:k} [$rd read]
        $w close
        $rd close
    }
    test "CLUSTER GETKEYSINSLOT is held after a FLUSHALL that is not durable, with no reply waiting" {
        R 0 set gk:k v
        set slot [R 0 cluster keyslot gk:k]
        R 0 DEBUG reply-blocking-pause aof
        set w [valkey_deferring_client 0]
        $w client reply off
        $w flushall
        wait_for_condition 50 20 {[getInfoProperty [R 0 info keyspace] db0] eq {}} else {fail "flush not applied"}
        assert_equal 0 [getInfoProperty [R 0 info debug] reply_blocking_clients_waiting_ack]
        set rd [valkey_deferring_client 0]
        $rd cluster getkeysinslot $slot 10
        after 300
        set fd [$rd channel]
        fconfigure $fd -blocking 0
        set got [read $fd]
        fconfigure $fd -blocking 1
        R 0 DEBUG reply-blocking-resume aof
        assert_equal "" $got
        assert_equal {} [$rd read]
        $w close
        $rd close
    }
}
