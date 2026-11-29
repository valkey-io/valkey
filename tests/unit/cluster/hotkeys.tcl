# A failover moves no keys. The promoted node claims every slot its old primary
# held and goes on serving exactly the same keys, so the hot-key state it built
# up as a replica is still accurate. clusterDelSlot() purges hot-key state for
# the slot it unassigns, and the claim loop calls it once per slot, so without
# suppression a promotion discards that valid state and pays a summary scan with
# a hash per entry for every slot it claims.

proc hk_names {hk} {
    set names {}
    foreach e $hk { lappend names [dict get $e key] }
    return $names
}

start_cluster 1 1 {tags {external:skip cluster}} {
    test "A promoted replica keeps its hot-key state" {
        R 1 config set hotkeys-top-k 16
        R 1 config set hotkeys-sampling-percentage 100
        R 1 config set hotkeys-window-seconds 10

        R 0 set hk_promote v
        R 1 readonly
        wait_for_condition 50 100 {
            [R 1 exists hk_promote] == 1
        } else {
            fail "key did not replicate to the replica"
        }

        # Reads served by the replica are charged to the replica's own summary;
        # it never records the replication stream.
        R 1 hotkeys reset
        for {set i 0} {$i < 50} {incr i} { R 1 get hk_promote }
        wait_for_condition 150 200 {
            [llength [R 1 hotkeys get]] > 0
        } else {
            fail "no hot keys reported on the replica within the timeout"
        }
        assert {[lsearch [hk_names [R 1 hotkeys get]] hk_promote] >= 0}

        # The frozen snapshot exists now, so stretch the window past the waits
        # below: a rotation in that span would empty the report and fail this
        # test even with the state correctly retained. Changing the config
        # resets only the live window and keeps the frozen one, so what was
        # just sampled is undisturbed.
        R 1 config set hotkeys-window-seconds 300

        R 1 cluster failover
        wait_for_condition 100 100 {
            [lindex [R 1 role] 0] eq "master"
        } else {
            fail "failover did not complete"
        }
        wait_for_cluster_propagation

        # The promoted node claimed the slots and kept the keys, so it must have
        # kept their hot-key entries too.
        assert {[lsearch [hk_names [R 1 hotkeys get]] hk_promote] >= 0}
    }
}
