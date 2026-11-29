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

    test "Hot-key state is purged when a slot is unassigned with DELSLOTS" {
        hk_enable
        R 0 flushall sync
        set slot [R 0 cluster keyslot "hk_delslots"]

        R 0 set "hk_delslots" "v"
        R 0 hotkeys reset
        for {set i 0} {$i < 50} {incr i} { R 0 get "hk_delslots" }
        assert {[lsearch [hk_names] "hk_delslots"] >= 0}

        # DELSLOTS unassigns without removing the keys, so nothing on the
        # key-removal path would otherwise drop the tracked entries.
        R 0 cluster delslots $slot
        assert {[lsearch [hk_names] "hk_delslots"] < 0}
        R 0 cluster addslots $slot
    }
}
