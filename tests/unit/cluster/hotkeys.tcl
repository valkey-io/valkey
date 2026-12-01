# Hot-key state is purged when a slot leaves this node's shard, and only then.
# A failover changes which node owns a slot but not which shard, and no keys
# move, so every node keeps its entries: the promoted replica, its sibling
# replicas, and the demoted primary. Moving a slot to another shard still drops
# the entries for it.

proc hk_names {idx} {
    set names {}
    foreach e [R $idx hotkeys get] { lappend names [dict get $e key] }
    return $names
}

# Enable detection on node $idx with a short window so a snapshot freezes
# quickly. Callers stretch the window once the snapshot exists, so it cannot
# rotate during a later wait; reconfiguring resets only the live window and
# keeps the frozen one.
proc hk_enable {idx} {
    R $idx config set hotkeys-top-k 16
    R $idx config set hotkeys-sampling-percentage 100
    R $idx config set hotkeys-window-seconds 10
}

proc hk_wait_frozen {idx} {
    wait_for_condition 150 200 {
        [llength [R $idx hotkeys get]] > 0
    } else {
        fail "no hot keys reported on node $idx within the timeout"
    }
}

start_cluster 1 2 {tags {external:skip cluster}} {
    test "A failover keeps hot-key state on every node of the shard" {
        R 0 set hk_shard v
        foreach idx {1 2} {
            R $idx readonly
            wait_for_condition 50 100 {
                [R $idx exists hk_shard] == 1
            } else {
                fail "key did not replicate to node $idx"
            }
        }

        # Each node is charged only for the reads it serves itself, so build
        # an entry on all three.
        foreach idx {0 1 2} {
            hk_enable $idx
            R $idx hotkeys reset
            for {set i 0} {$i < 50} {incr i} { R $idx get hk_shard }
        }
        foreach idx {0 1 2} {
            hk_wait_frozen $idx
            assert {[lsearch [hk_names $idx] hk_shard] >= 0}
            R $idx config set hotkeys-window-seconds 300
        }

        # Node 1 takes over. Node 1 claims the slots itself, while node 2 (the
        # sibling replica) and node 0 (the demoted primary) learn of it through
        # gossip. None of the slots changes shard.
        R 1 cluster failover
        wait_for_condition 100 100 {
            [lindex [R 1 role] 0] eq "master" && [lindex [R 0 role] 0] eq "slave"
        } else {
            fail "failover did not complete"
        }
        wait_for_cluster_propagation

        foreach {idx role} {1 promoted 2 sibling 0 demoted} {
            assert_morethan_equal [lsearch [hk_names $idx] hk_shard] 0 "$role node $idx lost its hot-key state"
        }
    }
}

start_cluster 2 0 {tags {external:skip cluster}} {
    test "Moving a slot to another shard drops its hot-key entries" {
        hk_enable 0

        # Two keys node 0 owns, in different slots, so dropping one slot can be
        # told apart from dropping everything. A write succeeds only on the owner.
        set mine {}
        foreach cand {a b c d e f g h i j k l m n o p q r s t} {
            if {[catch {R 0 set $cand v}] == 0} {
                lappend mine [list $cand [R 0 cluster keyslot $cand]]
            }
        }
        set key_moved [lindex $mine 0 0]
        set slot_moved [lindex $mine 0 1]
        set key_kept ""
        foreach pair [lrange $mine 1 end] {
            if {[lindex $pair 1] != $slot_moved} { set key_kept [lindex $pair 0]; break }
        }
        assert {$key_kept ne ""}

        R 0 hotkeys reset
        for {set i 0} {$i < 50} {incr i} {
            R 0 get $key_moved
            R 0 get $key_kept
        }
        hk_wait_frozen 0
        assert {[lsearch [hk_names 0] $key_moved] >= 0}
        assert {[lsearch [hk_names 0] $key_kept] >= 0}
        R 0 config set hotkeys-window-seconds 300

        # The slot has to be empty before it can be handed over. Deleting the
        # key leaves its entry in the frozen snapshot, so only the reassignment
        # below can remove it.
        R 0 del $key_moved
        R 0 cluster setslot $slot_moved node [R 1 cluster myid]

        assert {[lsearch [hk_names 0] $key_moved] < 0}
        assert {[lsearch [hk_names 0] $key_kept] >= 0}
    }
}
