# Hot-key tracking interacts with slot ownership: entries are purged when the
# keys stop being served by this node, and kept when a slot is merely
# reassigned back to us (failover promotion, slot-import failover, SETSLOT to
# ourselves). The purge is deliberately NOT in clusterDelSlot(), which
# maintains the global slot -> node map; see hotkeysPurgeSlot().

start_cluster 1 0 {tags {external:skip cluster}} {
    proc hk_enable {} {
        R 0 config set hotkeys-top-k 16
        R 0 config set hotkeys-sampling-percentage 100
        R 0 config set hotkeys-window-seconds 1
    }

    # HOTKEYS GET reports the last *completed* window, so poll until the window
    # holding our accesses has been frozen rather than sleeping a fixed time.
    proc hk_names {} {
        set names {}
        wait_for_condition 50 100 {
            [llength [set hk [R 0 hotkeys get]]] > 0
        } else {
            return {}
        }
        foreach e $hk { lappend names [dict get $e key] }
        return $names
    }

    test "Hot-key state survives reassigning a slot back to ourselves" {
        hk_enable
        R 0 flushall sync
        set slot [R 0 cluster keyslot "hk_keep"]
        set myid [R 0 cluster myid]

        R 0 set "hk_keep" "v"
        R 0 hotkeys reset
        for {set i 0} {$i < 50} {incr i} { R 0 get "hk_keep" }
        assert {[lsearch [hk_names] "hk_keep"] >= 0}

        # The slot is already ours. This still runs clusterDelSlot() followed by
        # clusterAddSlot(), which used to purge the slot's hot-key state even
        # though the keys never moved.
        R 0 hotkeys reset
        for {set i 0} {$i < 50} {incr i} { R 0 get "hk_keep" }
        R 0 cluster setslot $slot node $myid
        assert {[lsearch [hk_names] "hk_keep"] >= 0}
    }

    test "Hot-key state is purged when the slot's keys are flushed" {
        hk_enable
        R 0 flushall sync
        set slot [R 0 cluster keyslot "hk_gone"]

        R 0 set "hk_gone" "v"
        R 0 hotkeys reset
        for {set i 0} {$i < 50} {incr i} { R 0 get "hk_gone" }
        assert {[lsearch [hk_names] "hk_gone"] >= 0}

        # FLUSHSLOT removes the keys, so their hot-key state goes with them.
        R 0 cluster flushslot $slot sync
        assert_equal 0 [R 0 cluster countkeysinslot $slot]
        assert {[lsearch [hk_names] "hk_gone"] < 0}
    }

    test "DELSLOTS clears only the slots it unassigns" {
        hk_enable
        R 0 flushall sync

        # Two keys in different slots. DELSLOTS on one must not disturb the other.
        set slot_gone [R 0 cluster keyslot "hk_delslots"]
        set slot_kept [R 0 cluster keyslot "hk_other"]
        assert {$slot_gone != $slot_kept}

        R 0 set "hk_delslots" "v"
        R 0 set "hk_other" "v"
        R 0 hotkeys reset
        for {set i 0} {$i < 50} {incr i} {
            R 0 get "hk_delslots"
            R 0 get "hk_other"
        }
        set names [hk_names]
        assert {[lsearch $names "hk_delslots"] >= 0}
        assert {[lsearch $names "hk_other"] >= 0}

        # DELSLOTS unassigns without removing the keys, so nothing on the
        # key-removal path would otherwise drop the tracked entries.
        R 0 hotkeys reset
        for {set i 0} {$i < 50} {incr i} {
            R 0 get "hk_delslots"
            R 0 get "hk_other"
        }
        R 0 cluster delslots $slot_gone
        set names [hk_names]
        assert {[lsearch $names "hk_delslots"] < 0}
        assert {[lsearch $names "hk_other"] >= 0}

        R 0 cluster addslots $slot_gone
    }

    test "FLUSHSLOTS clears hot-key entries left by lookup misses" {
        hk_enable
        R 0 flushall sync

        # FLUSHSLOTS requires an empty DB, so the only entries that can be
        # present come from misses: keys that were asked for but never written.
        R 0 hotkeys reset
        for {set i 0} {$i < 50} {incr i} { R 0 get "hk_never_written" }
        assert {[lsearch [hk_names] "hk_never_written"] >= 0}

        # Unassigns every local slot without any key removal to piggyback on.
        R 0 hotkeys reset
        for {set i 0} {$i < 50} {incr i} { R 0 get "hk_never_written" }
        R 0 cluster flushslots
        assert {[lsearch [hk_names] "hk_never_written"] < 0}

        R 0 cluster addslotsrange 0 16383
    }
}

# The resharding flow does not go through either path above. MIGRATE deletes the
# keys on the source itself, so by the time the source learns the new owner the
# slot is empty and the dirty-slot path (gated on countKeysInSlot) never runs.
# A later SETSLOT on the source is also too late, because the slot is no longer
# ours by then. The ownership change arrives through
# clusterUpdateSlotsConfigWith(), which is where the purge has to happen.
start_cluster 2 0 {tags {external:skip cluster}} {
    test "Losing a slot through gossip clears its hot-key entries" {
        # The window length matters here: at one second an entry ages out within
        # two seconds on its own, so the test would pass whether or not the
        # purge happened. Ten seconds is long enough to sample under, and the
        # window is stretched below before the slot changes hands so the frozen
        # snapshot cannot rotate during the wait.
        foreach idx {0 1} {
            R $idx config set hotkeys-top-k 16
            R $idx config set hotkeys-sampling-percentage 100
            R $idx config set hotkeys-window-seconds 10
        }

        # Two keys node 0 owns, in different slots, so a targeted purge can be
        # told apart from a wholesale one. A write succeeds only on the owner.
        set target [R 1 cluster myid]
        set mine {}
        foreach cand {a b c d e f g h i j k l m n o p q r s t} {
            if {[catch {R 0 set $cand v}] == 0} {
                lappend mine [list $cand [R 0 cluster keyslot $cand]]
            }
        }
        assert {[llength $mine] >= 2}
        set key_lost [lindex $mine 0 0]
        set slot_lost [lindex $mine 0 1]
        set key_kept ""
        foreach pair [lrange $mine 1 end] {
            if {[lindex $pair 1] != $slot_lost} { set key_kept [lindex $pair 0]; break }
        }
        assert {$key_kept ne ""}

        # Emulate MIGRATE having already emptied the slot on the source: the
        # delete is charged to the key, and it leaves no keys behind for the
        # dirty-slot path to notice.
        R 0 hotkeys reset
        for {set i 0} {$i < 50} {incr i} {
            R 0 get $key_lost
            R 0 get $key_kept
        }
        R 0 del $key_lost

        # Wait for the 10 second window to freeze so both keys are reported.
        wait_for_condition 150 200 {
            [llength [R 0 hotkeys get]] > 0
        } else {
            fail "no hot keys reported on node 0 within the timeout"
        }
        proc hk_names_of {hk} {
            set names {}
            foreach e $hk { lappend names [dict get $e key] }
            return $names
        }
        set names [hk_names_of [R 0 hotkeys get]]
        assert {[lsearch $names $key_lost] >= 0}
        assert {[lsearch $names $key_kept] >= 0}

        # The frozen snapshot now exists, so stretch the window past the wait
        # below: wait_for_cluster_propagation allows 60 seconds, and a rotation
        # in that span would drop $key_lost for the wrong reason — making the
        # purge assertion pass on an entry that merely aged out — and drop
        # $key_kept, failing the test with correct behaviour. Changing the
        # config resets only the live window and keeps the frozen one.
        R 0 config set hotkeys-window-seconds 300

        # Hand the slot to node 1 by telling node 1, so node 0 finds out through
        # gossip rather than through its own SETSLOT, where slot_was_mine would
        # already be false.
        R 1 cluster setslot $slot_lost node $target
        wait_for_cluster_propagation

        # The frozen window cannot have rotated, so a missing entry was purged.
        set names [hk_names_of [R 0 hotkeys get]]
        assert {[lsearch $names $key_lost] < 0}
        assert {[lsearch $names $key_kept] >= 0}
    }
}

# A failover inside our own shard is the case the whole change exists to
# protect: the promoted node gossips a claim for every slot of the shard, but
# no keys move and the other nodes go on serving them, so their hot-key state
# is still accurate and must survive.
start_cluster 1 1 {tags {external:skip cluster}} {
    test "A failover inside our own shard keeps hot-key state" {
        R 0 config set hotkeys-top-k 16
        R 0 config set hotkeys-sampling-percentage 100
        R 0 config set hotkeys-window-seconds 10

        R 0 set hk_shard v
        R 0 hotkeys reset
        for {set i 0} {$i < 50} {incr i} { R 0 get hk_shard }
        wait_for_condition 150 200 {
            [llength [R 0 hotkeys get]] > 0
        } else {
            fail "no hot keys reported on the primary within the timeout"
        }
        set names {}
        foreach e [R 0 hotkeys get] { lappend names [dict get $e key] }
        assert {[lsearch $names hk_shard] >= 0}

        # The frozen snapshot now exists, so stretch the window well past the
        # failover and propagation budget below: wait_for_cluster_propagation
        # alone allows 60 seconds, so a 10 second window could rotate mid-test
        # and fail it even though the state was correctly retained. Changing the
        # config resets only the live window and keeps the frozen one, so this
        # does not disturb what was just sampled.
        R 0 config set hotkeys-window-seconds 300

        # A coordinated handover: the replica is promoted and gossips its claim
        # for every slot of the shard. The demoted primary psyncs from it and
        # goes on serving the same keys, so its hot-key state is still accurate
        # and must survive. This is the case the whole change exists to protect.
        R 1 cluster failover
        wait_for_condition 100 100 {
            [lindex [R 1 role] 0] eq "master" && [lindex [R 0 role] 0] eq "slave"
        } else {
            fail "failover did not complete"
        }
        wait_for_cluster_propagation

        set names {}
        foreach e [R 0 hotkeys get] { lappend names [dict get $e key] }
        assert {[lsearch $names hk_shard] >= 0}
    }
}
