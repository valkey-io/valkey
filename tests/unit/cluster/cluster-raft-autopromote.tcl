# Automatic voter management.

source tests/support/cluster_raft.tcl

# Server index in 1..n-1. Skip the bootstrap leader so demotion and FORGET do not pick it.
proc raft_find_learner {leader n} {
    for {set i 1} {$i < $n} {incr i} {
        set id [R $i CLUSTER MYID]
        if {[cluster_has_flag [cluster_get_node_by_id $leader $id] learner]} {
            return $i
        }
    }
    return -1
}

proc raft_find_voter {leader n {exclude -1}} {
    for {set i 1} {$i < $n} {incr i} {
        if {$i == $exclude} continue
        set id [R $i CLUSTER MYID]
        if {![cluster_has_flag [cluster_get_node_by_id $leader $id] learner]} {
            return $i
        }
    }
    return -1
}

# Start from cluster-voter no so the test controls the initial placement.
proc raft_set_initial_voter_zones {zones} {
    set i 0
    foreach zone $zones {
        R $i CONFIG SET availability-zone $zone cluster-voter yes
        incr i
    }
    wait_for_raft_cluster_size $i
}

# An empty heartbeat's prev index is the leader's log tail. Wait for the candidate to ACK it.
proc raft_assert_no_voter_change {candidate loglines} {
    set id [R $candidate CLUSTER MYID]
    set line [count_log_lines 0]
    for {set i 0} {$i < 2} {incr i} {
        lassign [wait_for_log_messages 0 [list "*Sending AE to $id:*count=0"] $line 100 50] ae line
        regexp { prev=([0-9]+) } $ae -> tail
        lassign [wait_for_log_messages 0 [list "*Received AE_ACK: *success=1 last_index=$tail from $id"] $line 100 50] _ line
    }
    verify_no_log_message 0 "*Leader appended *VOTER*" $loglines
}

tags {external:skip cluster singledb} {

start_cluster 2 0 {overrides {cluster-protocol raft cluster-voter yes cluster-node-timeout 10000}} {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-voter no}} {
        test "Raft autopromote: a voter policy change during admission takes effect" {
            # R 1 is the leader. Pause its only follower to keep R 0's NODE_JOIN
            # uncommitted while the joiner changes its policy.
            pause_process [srv -2 pid]
            set meet [valkey_deferring_client -1]
            $meet CLUSTER MEET [srv 0 host] [srv 0 port]
            wait_for_condition 100 50 {
                [raft_inflight_count [Rn 1] NODE_JOIN] == 1
            } else {fail "Leader did not append NODE_JOIN"}
            assert_equal OK [raft_set_voter 0 auto]
            resume_process [srv -2 pid]
            assert_equal OK [$meet read]
            $meet close

            wait_for_raft_cluster_size 3
            assert_equal follower [CI 0 cluster_raft_role]
        }
    }
}

start_cluster 5 0 {overrides {cluster-protocol raft cluster-node-timeout 1000}} {
    test "Raft autopromote: 1 voter + 4 learners converge to 5 and do not overshoot" {
        after 2000
        assert_equal 5 [CI 0 cluster_size]
        assert_equal 0 [raft_inflight_count [srv 0 client] ADD_VOTER]
    }
}

start_cluster 7 0 {overrides {cluster-protocol raft cluster-voter no loglevel debug}} {
    test "Raft autopromote: a third zone makes a 3/2 voting set tolerate a zone outage" {
        raft_set_initial_voter_zones {B A A A B}
        foreach i {1 2 3 4} {raft_set_voter $i auto}
        set loglines [count_log_lines 0]
        R 5 CONFIG SET availability-zone C cluster-voter auto
        wait_for_condition 100 50 {
            [CI 5 cluster_raft_role] eq "follower" && [CI 0 cluster_size] == 5
        } else {fail "The third zone did not replace a voter in A"}
        assert {![cluster_has_flag [cluster_get_node_by_id 0 [R 4 CLUSTER MYID]] learner]}
        verify_log_message 0 "*Applied ADD_VOTER*Applied DEL_VOTER*" $loglines

        set loglines [count_log_lines 0]
        R 6 CONFIG SET availability-zone D cluster-voter auto
        wait_for_log_messages 0 {"*Applied NODE_INFO*"} $loglines 100 50
        raft_assert_no_voter_change 6 $loglines

        foreach i {1 2 3} {pause_process [srv -$i pid]}
        assert_equal OK [R 0 CLUSTER DELSLOTS 0]
    }
}

start_cluster 7 0 {overrides {cluster-protocol raft cluster-voter no loglevel debug}} {
    test "Raft autopromote: reduce a majority zone one eligible follower at a time" {
        raft_set_initial_voter_zones {A A A A B}
        foreach i {0 1} {raft_set_voter $i auto}
        set loglines [count_log_lines 0]
        R 5 CONFIG SET availability-zone B cluster-voter auto
        wait_for_log_messages 0 {"*Applied NODE_INFO*"} $loglines 100 50
        raft_assert_no_voter_change 5 $loglines

        # A third zone is available, but the leader is the only auto voter in A.
        set loglines [count_log_lines 0]
        raft_set_voter 1 yes
        wait_for_log_messages 0 {"*Applied NODE_INFO*"} $loglines 100 50
        R 6 CONFIG SET availability-zone C cluster-voter auto
        wait_for_condition 100 50 {
            [string match "*availability-zone C*" [R 0 CLUSTER SHARDS]]
        } else {fail "Leader did not see node 6 in zone C"}
        raft_assert_no_voter_change 6 $loglines
        assert_equal leader [CI 0 cluster_raft_role]

        # Both learners must ACK R1's policy change before R0 chooses a zone.
        config_set_all_nodes cluster-node-timeout 30000
        R 0 DEBUG PAUSE-CRON 1
        test_defer {R 0 DEBUG PAUSE-CRON 0}
        set loglines [count_log_lines 0]
        raft_set_voter 1 auto
        wait_for_log_messages 0 {"*Applied NODE_INFO*"} $loglines 100 50
        set index [CI 0 cluster_raft_last_applied]
        foreach i {5 6} {
            set ack [format {Received AE_ACK: term=\d+ success=1 last_index=(\d+) from %s} [R $i CLUSTER MYID]]
            wait_for_condition 100 50 {
                [regexp -all $ack [read_file [srv 0 stdout]] -> last] && $last >= $index
            } else {fail "Leader did not receive an ACK through index $index from R$i"}
        }
        R 0 DEBUG PAUSE-CRON 0
        wait_for_condition 100 50 {
            [CI 1 cluster_raft_role] eq "learner" && [CI 6 cluster_raft_role] eq "follower"
        } else {fail "4/1/0 did not move to 3/1/1"}
        # Even with R4's zone unknown, A still holds three of five votes.
        set loglines [count_log_lines 0]
        R 4 CONFIG SET availability-zone ""
        wait_for_log_messages 0 {"*Applied NODE_INFO*"} $loglines 100 50
        raft_set_voter 2 auto
        wait_for_condition 100 50 {
            [CI 2 cluster_raft_role] eq "learner" && [CI 5 cluster_raft_role] eq "follower"
        } else {fail "The second eligible A voter did not move to B"}
        assert_equal 5 [CI 0 cluster_size]
    }
}

start_cluster 11 0 {overrides {cluster-protocol raft cluster-voter no}} {
    test "Raft autopromote: rebalance a majority zone with nine eligible zones" {
        raft_set_initial_voter_zones {B A A A C}
        foreach i {5 6 7 8 9 10} zone {D E F G H I} {
            R $i CONFIG SET availability-zone $zone cluster-voter auto
            wait_for_condition 100 50 {
                [string match "*availability-zone $zone*" [R 0 CLUSTER SHARDS]]
            } else {fail "Leader did not see zone $zone"}
        }
        raft_set_voter 1 auto
        wait_for_condition 100 50 {
            [CI 1 cluster_raft_role] eq "learner" && [CI 0 cluster_size] == 5
        } else {fail "Leader did not move a vote out of A with nine eligible zones"}
    }
}

start_cluster 6 0 {overrides {cluster-protocol raft cluster-voter no cluster-node-timeout 30000}} {
    test "Raft autopromote: demote a disconnected auto voter before a healthy voter in the majority zone" {
        raft_set_initial_voter_zones {A A A B B C}
        # Make A and C eligible for demotion before the leader shrinks back to five.
        R 0 DEBUG PAUSE-CRON 1
        test_defer {R 0 DEBUG PAUSE-CRON 0}
        foreach i {1 5} {
            set line [count_log_lines 0]
            raft_set_voter $i auto
            wait_for_log_messages 0 {"*Applied NODE_INFO*"} $line 100 50
        }
        set c [R 5 CLUSTER MYID]
        pause_process [srv -5 pid]
        R 0 DEBUG CLUSTERLINK KILL all $c
        R 0 DEBUG PAUSE-CRON 0

        wait_for_raft_cluster_size 5
        set node [cluster_get_node_by_id 0 $c]
        assert {![cluster_has_flag $node fail] && [cluster_has_flag $node learner]}
    }
}

start_cluster 6 0 {overrides {cluster-protocol raft cluster-voter no}} {
    test "Raft autopromote: demote an unzoned voter to preserve a 2/2/1 split" {
        raft_set_initial_voter_zones {A A B}
        R 3 CONFIG SET availability-zone C cluster-voter auto
        raft_set_voter 4 auto
        wait_for_raft_cluster_size 5

        R 5 CONFIG SET availability-zone B cluster-voter yes
        wait_for_condition 100 50 {
            [CI 5 cluster_raft_role] eq "follower" && [CI 4 cluster_raft_role] eq "learner"
        } else {fail "The unzoned voter was not demoted"}
        assert_equal follower [CI 3 cluster_raft_role]
        wait_for_raft_cluster_size 5
    }
}

start_cluster 7 0 {overrides {cluster-protocol raft cluster-voter no cluster-node-timeout 1500}} {
    test "Raft autopromote: fill vacancies from the least represented eligible zone" {
        raft_set_initial_voter_zones {A A B}
        foreach {i zone} {3 A 4 B 5 C 6 C} {
            set loglines [count_log_lines 0]
            R $i CONFIG SET availability-zone $zone
            wait_for_log_messages 0 {"*Applied NODE_INFO*"} $loglines 100 50
        }
        # Make all three learners eligible before the leader chooses the next two voters.
        R 0 DEBUG PAUSE-CRON 1
        test_defer {R 0 DEBUG PAUSE-CRON 0}
        set applied [CI 0 cluster_raft_last_applied]
        set loglines [count_log_lines 0]
        foreach i {3 4 5} {raft_set_voter $i auto}
        wait_for_condition 100 50 {
            [CI 3 cluster_raft_last_applied] >= $applied + 3 &&
            [CI 4 cluster_raft_last_applied] >= $applied + 3 &&
            [CI 5 cluster_raft_last_applied] >= $applied + 3
        } else {fail "Learners did not catch up"}
        R 0 DEBUG PAUSE-CRON 0
        wait_for_raft_cluster_size 5
        assert_equal follower [CI 4 cluster_raft_role]
        assert_equal follower [CI 5 cluster_raft_role]
        verify_no_log_message 0 "*Leader appended DEL_VOTER*" $loglines

        # Losing C leaves two learners to choose from, one in A and one in C.
        raft_set_voter 6 auto
        pause_process [srv -5 pid]
        wait_for_condition 200 50 {
            [CI 6 cluster_raft_role] eq "follower" && [CI 0 cluster_size] == 5
        } else {fail "The failed C voter was not replaced from C"}
        assert_equal learner [CI 3 cluster_raft_role]

        R 3 CONFIG SET availability-zone ""
        pause_process [srv -4 pid]
        wait_for_condition 200 50 {
            [CI 3 cluster_raft_role] eq "follower" && [CI 0 cluster_size] == 5
        } else {fail "An unknown zone blocked the only remaining replacement"}
    }
}

start_cluster 2 0 {overrides {cluster-protocol raft}} {
    test "Raft autopromote: leader with voter policy no waits for a learner to become a voter" {
        raft_set_voter 1 no
        wait_for_raft_cluster_size 1
        assert_equal OK [raft_set_voter 0 no]
        after 300
        assert_equal leader [CI 0 cluster_raft_role]
        assert_equal 1 [CI 0 cluster_size]

        raft_set_voter 1 auto
        wait_for_condition 100 50 {
            [CI 1 cluster_raft_role] eq "leader" && [CI 0 cluster_raft_role] eq "learner"
        } else {fail "The promoted voter did not take over and demote the old leader"}
        wait_for_raft_cluster_size 1
    }
}

start_cluster 3 0 {overrides {cluster-protocol raft cluster-voter yes cluster-node-timeout 5000 loglevel debug}} {
    test "Raft autopromote: a newly promoted voter takes over on the first TIMEOUT_NOW" {
        set target [R 1 CLUSTER MYID]
        raft_set_voter 1 no
        wait_for_raft_cluster_size 2

        # Apply all three policies before reconciliation can demote R2.
        R 0 DEBUG PAUSE-CRON 1
        set applied [CI 0 cluster_raft_last_applied]
        raft_set_voter 2 no
        raft_set_voter 1 yes
        raft_set_voter 0 no
        wait_for_condition 100 50 {
            [CI 1 cluster_raft_last_applied] >= $applied + 3
        } else {fail "The learner did not apply the voter policies"}

        # R1 has the promotion entry, but only R2's ACK can commit it.
        pause_process [srv -2 pid]
        set index [expr {[CI 0 cluster_raft_last_applied] + 1}]
        set loglines [count_log_lines 0]
        R 0 DEBUG PAUSE-CRON 0
        wait_for_log_messages 0 [list "*Received AE_ACK: *last_index=$index from $target*"] $loglines 100 50

        # Release the ACK just after a heartbeat, with a cron tick due on R0.
        wait_for_log_messages 0 [list "*Sending AE to $target:*count=0*"] [count_log_lines 0] 100 50
        pause_process [srv 0 pid]
        resume_process [srv -2 pid]
        after 150
        resume_process [srv 0 pid]

        wait_for_condition 200 50 {
            [CI 1 cluster_raft_role] eq "leader" && [CI 0 cluster_raft_role] eq "learner"
        } else {fail "The newly promoted voter did not take over"}
        assert_equal 1 [count_log_message 0 "sent TIMEOUT_NOW to $target"]
    }
}

start_cluster 3 0 {overrides {cluster-protocol raft cluster-node-timeout 1200}} {
    test "Raft autopromote: leader with voter policy no skips failed and unwilling voters" {
        set term [CI 0 cluster_raft_current_term]
        set target [R 2 CLUSTER MYID]
        pause_process [srv -2 pid]
        wait_for_condition 100 50 {
            [cluster_all_see_flag {0 1} [list $target] fail]
        } else {fail "The paused voter was not marked failed"}

        # Neither the failed voter nor the unwilling voter can take over.
        set loglines [count_log_lines 0]
        raft_set_voter 1 no
        wait_for_log_messages 0 {"*Applied NODE_INFO*"} $loglines 100 50
        raft_set_voter 0 no
        wait_for_raft_cluster_size 1
        assert_equal leader [CI 0 cluster_raft_role]
        assert_equal $term [CI 0 cluster_raft_current_term]
        verify_no_log_message 0 "*sent TIMEOUT_NOW*" $loglines

        resume_process [srv -2 pid]
        wait_for_condition 100 50 {
            [CI 2 cluster_raft_role] eq "leader" && [CI 0 cluster_raft_role] eq "learner"
        } else {fail "The recovered auto voter did not take over and demote the old leader"}
        verify_log_message 0 "*sent TIMEOUT_NOW to $target*" $loglines
    }
}

start_cluster 2 0 {overrides {cluster-protocol raft cluster-voter yes cluster-node-timeout 10000}} {
    test "Raft autopromote: transfer completes if the leader returns to auto during catch-up" {
        set target [R 1 CLUSTER MYID]
        set loglines [count_log_lines 0]
        pause_process [srv -1 pid]
        raft_set_voter 0 no
        wait_for_log_messages 0 [list "*waiting for $target to catch up*"] $loglines 50 100
        raft_set_voter 0 auto
        resume_process [srv -1 pid]

        wait_for_condition 100 50 {
            [CI 1 cluster_raft_role] eq "leader" && [CI 0 cluster_raft_role] eq "learner"
        } else {fail "The target did not take over after the old leader returned to auto"}
        verify_log_message 0 "*sent TIMEOUT_NOW to $target*" $loglines
    }
}

start_cluster 6 0 {overrides {cluster-protocol raft cluster-node-timeout 1000}} {
    test "Raft autopromote: yes above target stays; extra auto voters are demoted" {
        set remaining [raft_find_learner 0 6]
        assert {$remaining > 0}
        set remaining_id [R $remaining CLUSTER MYID]
        raft_add_voter 0 $remaining
        wait_for_condition 200 100 {
            [CI 0 cluster_size] == 5 &&
            ![cluster_has_flag [cluster_get_node_by_id 0 $remaining_id] learner]
        } else {
            fail "size=[CI 0 cluster_size] remaining learner=[cluster_has_flag [cluster_get_node_by_id 0 $remaining_id] learner]"
        }
    }
}

start_cluster 7 0 {overrides {cluster-protocol raft cluster-node-timeout 30000}} {
    foreach policy {auto no} {
        test "Raft autopromote: cluster-voter $policy waits for a quorum of remaining voters" {
            for {set i 0} {$i < 7} {incr i} {raft_set_voter $i yes}
            wait_for_raft_cluster_size 7
            # Make three voters unresponsive without marking them FAIL, so the
            # controller considers R1 for demotion while only four can vote.
            R 0 DEBUG DISABLE-CLUSTER-RECONNECTION 1
            test_defer {R 0 DEBUG DISABLE-CLUSTER-RECONNECTION 0}
            foreach i {4 5 6} {
                set id [R $i CLUSTER MYID]
                pause_process [srv -$i pid]
                R 0 DEBUG CLUSTERLINK KILL all $id
            }

            set loglines [count_log_lines 0]
            raft_set_voter 1 $policy
            wait_for_log_messages 0 {"*Applied NODE_INFO*"} $loglines 100 50
            after 300
            assert_equal OK [R 0 CLUSTER DELSLOTS 0]
            assert_equal 7 [CI 0 cluster_size]

            # One recovery leaves four responsive voters even after the demotion.
            resume_process [srv -4 pid]
            R 0 DEBUG DISABLE-CLUSTER-RECONNECTION 0
            wait_for_raft_cluster_size 6
            assert_equal learner [CI 1 cluster_raft_role]
            assert_equal OK [R 0 CLUSTER ADDSLOTS 0]
            foreach i {5 6} {resume_process [srv -$i pid]}
        }
    }
}

start_cluster 5 0 {overrides {cluster-protocol raft cluster-node-timeout 1000}} {
    test "Raft autopromote: opting one of five voters out and back in changes the target" {
        set target [raft_find_voter 0 5]
        assert {$target > 0}
        set target_id [R $target CLUSTER MYID]
        raft_set_voter $target no
        wait_for_condition 100 50 {
            [CI 0 cluster_size] == 3 && [cluster_has_flag [cluster_get_node_by_id 0 $target_id] learner]
        } else {
            fail "demotion was not applied: size=[CI 0 cluster_size]"
        }
        raft_set_voter $target auto
        wait_for_condition 200 100 {
            [CI 0 cluster_size] == 5 &&
            ![cluster_has_flag [cluster_get_node_by_id 0 $target_id] learner]
        } else {
            fail "size=[CI 0 cluster_size]"
        }
    }
}

start_cluster 6 0 {overrides {cluster-protocol raft cluster-node-timeout 1000}} {
    test "Raft autopromote: DELVOTER at/above target is allowed" {
        set remaining [raft_find_learner 0 6]
        assert {$remaining > 0}
        raft_add_voter 0 $remaining
        set target [raft_find_voter 0 6 $remaining]
        assert {$target > 0}
        raft_set_voter $target no
        wait_for_raft_cluster_size 5
    }
}

start_cluster 6 0 {overrides {cluster-protocol raft cluster-node-timeout 1000}} {
    test "Raft autopromote: replace a failed yes voter and promote it again on recovery" {
        set learner [raft_find_learner 0 6]
        set old [raft_find_voter 0 6]
        set old_id [R $old CLUSTER MYID]
        set new_id [R $learner CLUSTER MYID]
        set loglines [count_log_lines 0]
        raft_set_voter $old yes
        wait_for_log_messages 0 {"*Applied NODE_INFO*"} $loglines 100 50
        pause_process [srv -$old pid]
        wait_for_condition 200 50 {
            [cluster_all_see_flag {0} [list $old_id] fail] &&
            [cluster_all_see_flag {0} [list $old_id] learner] &&
            ![cluster_has_flag [cluster_get_node_by_id 0 $new_id] learner] &&
            [CI 0 cluster_size] == 5
        } else {fail "Failed voter was not replaced"}
        verify_log_message 0 "*Applied ADD_VOTER*Applied DEL_VOTER*" $loglines
        resume_process [srv -$old pid]
        wait_for_condition 200 50 {
            ![cluster_has_flag [cluster_get_node_by_id 0 $old_id] learner] &&
            ![cluster_has_flag [cluster_get_node_by_id 0 $old_id] fail] && [CI 0 cluster_size] == 5
        } else {fail "Recovered yes voter did not regain its vote"}
    }
}

start_cluster 4 0 {overrides {cluster-protocol raft cluster-node-timeout 1000}} {
    test "Raft autopromote: four auto members keep three voters and replace a failed one" {
        set learner [raft_find_learner 0 4]
        set old [raft_find_voter 0 4]
        set other [raft_find_voter 0 4 $old]
        assert {$learner > 0 && $old > 0 && $other > 0}
        set failed [R $old CLUSTER MYID]
        set loglines [count_log_lines 0]
        pause_process [srv -$old pid]
        wait_for_condition 100 50 {
            [CI $learner cluster_raft_role] eq "follower" && [CI 0 cluster_size] == 3 &&
            [cluster_has_flag [cluster_get_node_by_id 0 $failed] learner]
        } else {fail "Failed voter was not replaced in the three-voter cluster"}
        verify_log_message 0 "*Applied ADD_VOTER*Applied DEL_VOTER*" $loglines

        # The leader and the replacement can still commit with another voter down.
        pause_process [srv -$other pid]
        assert_equal OK [R 0 CLUSTER DELSLOTS 0]
    }
}

start_cluster 7 0 {overrides {cluster-protocol raft cluster-node-timeout 1500}} {
    test "Raft autopromote: replace two failed voters one at a time" {
        set learners {}
        set failed_ids {}
        for {set i 1} {$i < 7} {incr i} {
            set id [R $i CLUSTER MYID]
            if {[cluster_has_flag [cluster_get_node_by_id 0 $id] learner]} {
                lappend learners $i
                raft_set_voter $i no
            }
        }
        assert_equal 2 [llength $learners]
        set loglines [count_log_lines 0]
        for {set i 1} {[llength $failed_ids] < 2} {incr i} {
            if {$i in $learners} continue
            lappend failed_ids [R $i CLUSTER MYID]
            pause_process [srv -$i pid]
        }
        wait_for_condition 100 50 {[cluster_all_see_flag {0} $failed_ids fail]} else {fail "Missing FAIL flags"}
        assert_equal 5 [CI 0 cluster_size]
        verify_no_log_message 0 "*Leader appended DEL_VOTER*" $loglines
        R 0 DEBUG PAUSE-CRON 1
        set index [CI 0 cluster_raft_last_applied]
        foreach i $learners {raft_set_voter $i auto}
        wait_for_condition 100 50 {
            [CI 0 cluster_raft_last_applied] >= $index + 2
        } else {fail "Learner policies did not apply"}
        R 0 DEBUG PAUSE-CRON 0
        wait_for_condition 200 50 {
            [cluster_all_see_flag {0} $failed_ids learner] && [CI 0 cluster_size] == 5
        } else {fail "Both failed voters were not replaced"}
        foreach i $learners {assert_equal follower [CI $i cluster_raft_role]}
        set log [exec tail -n +[expr {$loglines + 1}] < [srv 0 stdout]]
        assert_equal {{Applied ADD_VOTER} {Applied DEL_VOTER} {Applied ADD_VOTER} {Applied DEL_VOTER}} \
            [regexp -all -inline {Applied (?:ADD|DEL)_VOTER} $log]
    }
}

start_cluster 8 0 {overrides {cluster-protocol raft cluster-voter yes cluster-node-timeout 1500}} {
    test "Raft autopromote: two surplus failed voters are demoted before a learner is promoted" {
        raft_set_voter 7 no
        wait_for_raft_cluster_size 7
        set failed_ids {}
        foreach i {4 5 6} {
            lappend failed_ids [R $i CLUSTER MYID]
            pause_process [srv -$i pid]
        }
        wait_for_condition 200 50 {
            [cluster_all_see_flag {0} $failed_ids fail] && [CI 0 cluster_size] == 5
        } else {fail "Leader did not demote the two surplus failed voters"}
        set failed_voters 0
        foreach id $failed_ids {
            if {![cluster_has_flag [cluster_get_node_by_id 0 $id] learner]} {incr failed_voters}
        }
        assert_equal 1 $failed_voters
        assert_equal learner [CI 7 cluster_raft_role]

        raft_set_voter 7 auto
        wait_for_condition 200 50 {
            [cluster_all_see_flag {0} $failed_ids learner] && [CI 7 cluster_raft_role] eq "follower" &&
            [CI 0 cluster_size] == 5
        } else {fail "The last failed voter was not replaced"}
        foreach i {4 5 6} {resume_process [srv -$i pid]}
    }
}

start_cluster 6 0 {overrides {cluster-protocol raft cluster-node-timeout 500}} {
    test "Raft autopromote: leader change: yes stays a voter after auto demotes back to 5" {
        set remaining [raft_find_learner 0 6]
        assert {$remaining > 0}

        set old_term [CI 0 cluster_raft_current_term]
        pause_process [srv 0 pid]
        wait_for_condition 200 100 {
            [CI 1 cluster_raft_current_term] > $old_term &&
            ([CI 1 cluster_raft_role] eq "leader" ||
             [CI 2 cluster_raft_role] eq "leader" ||
             [CI 3 cluster_raft_role] eq "leader" ||
             [CI 4 cluster_raft_role] eq "leader" ||
             [CI 5 cluster_raft_role] eq "leader")
        } else {
            resume_process [srv 0 pid]
            fail "no new leader elected after pause"
        }

        set new_leader_idx 0
        for {set i 1} {$i < 6} {incr i} {
            if {[CI $i cluster_raft_role] eq "leader"} {
                set new_leader_idx $i
                break
            }
        }
        assert {$new_leader_idx > 0}

        set remaining_id [R $remaining CLUSTER MYID]
        raft_set_voter $remaining yes
        set config [cluster_nodes_conf_path $new_leader_idx]
        set policy [format {(?m)^%s \S*,voter=yes(?:,| )} $remaining_id]
        wait_for_condition 100 50 {
            [R $new_leader_idx CLUSTER SAVECONFIG] eq "OK" &&
            [file_has_pattern $config $policy] &&
            ![cluster_has_flag [cluster_get_node_by_id $new_leader_idx $remaining_id] learner]
        } else {fail "New leader did not apply the yes policy and promote the voter"}
        resume_process [srv 0 pid]
        wait_for_raft_cluster_size 5
        assert {![cluster_has_flag [cluster_get_node_by_id $new_leader_idx $remaining_id] learner]}
    }
}

start_cluster 6 0 {overrides {cluster-protocol raft cluster-node-timeout 1000}} {
    test "Raft autopromote: forgetting a voter promotes another learner" {
        set learner [raft_find_learner 0 6]
        set target [raft_find_voter 0 6]
        assert {$learner > 0 && $target > 0}
        set learner_id [R $learner CLUSTER MYID]
        set target_id [R $target CLUSTER MYID]
        # start_cluster assigns slots; NODE_FORGET rejects a primary that still
        # owns any. Flush before pause so the target can propose the DELSLOTS.
        assert_equal OK [R $target CLUSTER FLUSHSLOTS]
        pause_process [srv -$target pid]
        assert_equal OK [R 0 CLUSTER FORGET $target_id]
        wait_for_condition 200 100 {
            [CI 0 cluster_size] == 5 &&
            [cluster_get_node_by_id 0 $target_id] eq {} &&
            ![cluster_has_flag [cluster_get_node_by_id 0 $learner_id] learner]
        } else {
            resume_process [srv -$target pid]
            fail "size=[CI 0 cluster_size]"
        }
        resume_process [srv -$target pid]
    }
}

start_cluster 3 0 {overrides {cluster-protocol raft cluster-voter yes cluster-node-timeout 1000}} {
    test "Raft autopromote: FORGET can shrink the voter set to one node" {
        assert_equal OK [R 2 CLUSTER FLUSHSLOTS]
        assert_equal OK [R 0 CLUSTER FORGET [R 2 CLUSTER MYID]]
        pause_process [srv -2 pid]
        wait_for_condition 100 100 {
            [CI 0 cluster_size] == 2
        } else {
            resume_process [srv -2 pid]
            fail "size=[CI 0 cluster_size]"
        }
        assert_equal OK [R 1 CLUSTER FLUSHSLOTS]
        assert_equal OK [R 0 CLUSTER FORGET [R 1 CLUSTER MYID]]
        pause_process [srv -1 pid]
        wait_for_condition 100 100 {
            [CI 0 cluster_size] == 1
        } else {
            resume_process [srv -1 pid]
            resume_process [srv -2 pid]
            fail "size=[CI 0 cluster_size]"
        }
        after 1000
        assert_equal 1 [CI 0 cluster_size]
        resume_process [srv -1 pid]
        resume_process [srv -2 pid]
    }
}

} ;# tags
