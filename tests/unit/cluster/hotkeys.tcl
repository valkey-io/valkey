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

# The node id node $idx believes owns $slot, or "" if none.
proc hk_slot_owner {idx slot} {
    foreach range [R $idx cluster slots] {
        if {[lindex $range 0] <= $slot && $slot <= [lindex $range 1]} {
            return [lindex $range 2 2]
        }
    }
    return ""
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

start_cluster 4 0 {tags {external:skip cluster}} {
    test "An importing node drops hot-key entries when the slot moves to a third shard" {
        set n0 [R 0 cluster myid]
        set n2 [R 2 cluster myid]
        set n3 [R 3 cluster myid]

        # key_moved: a slot node 1 owns, which node 0 will import and node 2
        # (a different shard) will then claim. key_kept: a slot node 0 owns,
        # whose entry must survive. Writing the imported key on node 0 needs
        # ASKING.
        set slot_moved ""
        set key_moved ""
        set key_kept ""
        set n1 [R 1 cluster myid]
        foreach cand {a b c d e f g h i j k l m n o p q r s t u v w x y z} {
            set sl [R 0 cluster keyslot $cand]
            set owner [hk_slot_owner 0 $sl]
            if {$key_moved eq "" && $owner eq $n1} { set key_moved $cand; set slot_moved $sl }
            if {$key_kept eq "" && $owner eq $n0} { set key_kept $cand }
        }
        assert {$key_moved ne "" && $key_kept ne ""}

        hk_enable 0
        # Import from node 3, a bystander, not from the slot's owner node 1.
        # The purge decision only compares the new owner's shard with ours, so
        # the source's identity does not change the path under test. Using a
        # bystander keeps node 1's later handover from reaching node 0 as its
        # import source dropping the slot, which would make node 0 absorb the
        # slot itself (the clusterUpdateSlotsConfigWith takeover branch) instead
        # of letting it move to node 2. That race is what we are isolating out.
        R 0 cluster setslot $slot_moved importing $n3

        # Build an entry for each: the imported key via ASKING, the owned key
        # directly. ASKING is one-shot, so it precedes every imported read.
        R 0 hotkeys reset
        R 0 asking
        R 0 set $key_moved v
        R 0 set $key_kept v
        for {set i 0} {$i < 50} {incr i} {
            R 0 asking
            R 0 get $key_moved
            R 0 get $key_kept
        }
        hk_wait_frozen 0
        assert {[lsearch [hk_names 0] $key_moved] >= 0}
        assert {[lsearch [hk_names 0] $key_kept] >= 0}
        R 0 config set hotkeys-window-seconds 300

        # Node 2 (a third shard, different from both node 0 and the import
        # source node 3) claims the slot. Give node 2 the top config epoch
        # first so node 1's gossip cannot win the slot back before the claim
        # lands, then claim it and bump again to broadcast the new ownership to
        # everyone. Node 0 learns through gossip, not a local SETSLOT, so it
        # runs the import redirect path in clusterUpdateSlotsConfigWith().
        R 2 cluster bumpepoch
        R 2 cluster setslot $slot_moved node $n2
        R 2 cluster bumpepoch
        wait_for_condition 200 100 {
            [hk_slot_owner 0 $slot_moved] eq $n2
        } else {
            fail "node 0 did not learn node 2 owns slot $slot_moved"
        }

        assert {[lsearch [hk_names 0] $key_moved] < 0}
        assert {[lsearch [hk_names 0] $key_kept] >= 0}
    }
}
