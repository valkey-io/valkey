# Allocate slot 0 to the last primary and evenly distribute the remaining
# slots to the remaining primaries.
proc my_slot_allocation {masters replicas} {
    set avg [expr double(16384) / [expr $masters-1]]
    set slot_start 1
    for {set j 0} {$j < $masters-1} {incr j} {
        set slot_end [expr int(ceil(($j + 1) * $avg) - 1)]
        R $j cluster addslotsrange $slot_start $slot_end
        set slot_start [expr $slot_end + 1]
    }
    R [expr $masters-1] cluster addslots 0
}

proc get_my_primary_peer {srv_idx} {
    set role_response [R $srv_idx role]
    set primary_ip [lindex $role_response 1]
    set primary_port [lindex $role_response 2]
    set primary_peer "$primary_ip:$primary_port"
    return $primary_peer
}

proc test_migrated_replica {type} {
    test "Migrated replica reports zero repl offset and rank, and fails to win election - $type" {
        # Write a key to primary 0, slot 1, make a small repl_offset.
        set small_value [string repeat "x" 1024]
        R 0 set key_991803 $small_value
        assert_equal $small_value [R 0 get key_991803]

        # Write a key to primary 3, slot 0, make a big repl_offset.
        set large_value [string repeat "y" 10240]
        R 3 set key_977613 $large_value
        assert_equal $large_value [R 3 get key_977613]

        # 10s, make sure primary 0 will hang in the save.
        R 0 config set rdb-key-save-delay 100000000

        # Move the slot 0 from primary 3 to primary 0
        set addr "[srv 0 host]:[srv 0 port]"
        set myid [R 3 CLUSTER MYID]
        set code [catch {
            exec $::VALKEY_CLI_BIN {*}[valkeycli_tls_config "./tests"] --cluster rebalance $addr --cluster-weight $myid=0
        } result]
        if {$code != 0} {
            fail "valkey-cli --cluster rebalance returns non-zero exit code, output below:\n$result"
        }

        # Validate that shard 3's primary and replica can convert to replicas after
        # they lose the last slot.
        R 3 config set cluster-replica-validity-factor 0
        R 7 config set cluster-replica-validity-factor 0
        R 3 config set cluster-allow-replica-migration yes
        R 7 config set cluster-allow-replica-migration yes

        # Make server 4 (the freshest replica) win deterministically: servers 3/7
        # honor the delay, while rank #0 server 4 fires immediately via the fast path.
        R 3 debug cluster-failover-delay 3000
        R 4 debug cluster-failover-delay 3000
        R 7 debug cluster-failover-delay 3000

        if {$type == "shutdown"} {
            # Shutdown primary 0.
            catch {R 0 shutdown nosave}
        } elseif {$type == "sigstop"} {
            # Pause primary 0.
            set primary0_pid [s 0 process_id]
            pause_process $primary0_pid
        }

        # Wait for the replica to become a primary, and make sure
        # the other primary become a replica.
        wait_for_condition 1000 50 {
            [s -4 role] eq {master} &&
            [s -3 role] eq {slave} &&
            [s -7 role] eq {slave}
        } else {
            puts "s -4 role: [s -4 role]"
            puts "s -3 role: [s -3 role]"
            puts "s -7 role: [s -7 role]"
            fail "Failover does not happened"
        }

        # The node may not be able to initiate an election in time due to
        # problems with cluster communication. If an election is initiated,
        # we make sure the offset of server 3 / 7 is 0.
        if {[count_log_message -3 "Start of election\\|scheduling failover"] != 0} {
            verify_log_message_re -3 {(Start of election|scheduling failover).*offset 0} 0
        }
        if {[count_log_message -7 "Start of election\\|scheduling failover"] != 0} {
            verify_log_message_re -7 {(Start of election|scheduling failover).*offset 0} 0
        }

        # Make sure the right replica gets the higher rank.
        verify_log_message_re -4 {(Start of election|scheduling failover).*rank #0} 0

        # Wait for the cluster to be ok.
        wait_for_condition 1000 50 {
            [R 3 cluster slots] eq [R 4 cluster slots] &&
            [R 4 cluster slots] eq [R 7 cluster slots] &&
            [CI 3 cluster_state] eq "ok" &&
            [CI 4 cluster_state] eq "ok" &&
            [CI 7 cluster_state] eq "ok"
        } else {
            puts "R 3: [R 3 cluster info]"
            puts "R 4: [R 4 cluster info]"
            puts "R 7: [R 7 cluster info]"
            fail "Cluster is down"
        }

        # Make sure the key exists and is consistent.
        R 3 readonly
        R 7 readonly
        wait_for_condition 1000 50 {
            [R 3 get key_991803] eq $small_value && [R 3 get key_977613] eq $large_value &&
            [R 4 get key_991803] eq $small_value && [R 4 get key_977613] eq $large_value &&
            [R 7 get key_991803] eq $small_value && [R 7 get key_977613] eq $large_value
        } else {
            catch {puts "R 3: [R 3 keys *]"}
            catch {puts "R 4: [R 4 keys *]"}
            catch {puts "R 7: [R 7 keys *]"}
            fail "Key not consistent"
        }

        if {$type == "sigstop"} {
            assert_equal 0 [count_log_message -7 "I'm a sub-replica"]

            resume_process $primary0_pid

            # Wait for the old primary to go online and become a replica.
            wait_for_condition 1000 50 {
                [s 0 role] eq {slave}
            } else {
                fail "The old primary was not converted into replica"
            }
        }
    }
} ;# proc

start_cluster 4 4 {tags {external:skip cluster} overrides {cluster-node-timeout 1000 cluster-migration-barrier 999 shutdown-timeout 0}} {
    test_migrated_replica "shutdown"
} my_slot_allocation cluster_allocate_replicas ;# start_cluster

start_cluster 4 4 {tags {external:skip cluster} overrides {cluster-node-timeout 1000 cluster-migration-barrier 999 shutdown-timeout 0}} {
    test_migrated_replica "sigstop"
} my_slot_allocation cluster_allocate_replicas ;# start_cluster

proc test_nonempty_replica {type} {
    test "New non-empty replica reports zero repl offset and rank, and fails to win election - $type" {
        # Write a key to primary 0, slot 1, make a small repl_offset.
        set small_value [string repeat "x" 1024]
        R 0 set key_991803 $small_value
        assert_equal $small_value [R 0 get key_991803]

        # Write a key to primary 3, slot 0, make a big repl_offset.
        set large_value [string repeat "y" 10240]
        R 3 set key_977613 $large_value
        assert_equal $large_value [R 3 get key_977613]

        # 10s, make sure primary 0 will hang in the save.
        R 0 config set rdb-key-save-delay 100000000

        # Make server 7 a replica of server 0.
        R 7 config set cluster-replica-validity-factor 0
        R 7 config set cluster-allow-replica-migration yes
        R 7 cluster replicate [R 0 cluster myid]

        # Make server 4 (the freshest replica) win deterministically: server 7
        # honors the delay, while rank #0 server 4 fires immediately via the fast path.
        R 4 debug cluster-failover-delay 3000
        R 7 debug cluster-failover-delay 3000

        if {$type == "shutdown"} {
            # Shutdown primary 0.
            catch {R 0 shutdown nosave}
        } elseif {$type == "sigstop"} {
            # Pause primary 0.
            set primary0_pid [s 0 process_id]
            pause_process $primary0_pid
        }

        # Wait for the replica to become a primary.
        wait_for_condition 1000 50 {
            [s -4 role] eq {master} &&
            [s -7 role] eq {slave}
        } else {
            puts "s -4 role: [s -4 role]"
            puts "s -7 role: [s -7 role]"
            fail "Failover does not happened"
        }

        verify_log_message_re -4 {(Start of election|scheduling failover).*rank #0} 0

        # The node may not be able to initiate an election in time due to
        # problems with cluster communication. If an election is initiated,
        # we make sure server 7 gets the lower rank and it's offset is 0.
        if {[count_log_message -7 "Start of election\\|scheduling failover"] != 0} {
            verify_log_message_re -7 {(Start of election|scheduling failover).*offset 0} 0
        }

        # Wait for the cluster to be ok.
        wait_for_condition 1000 50 {
            [R 4 cluster slots] eq [R 7 cluster slots] &&
            [CI 4 cluster_state] eq "ok" &&
            [CI 7 cluster_state] eq "ok"
        } else {
            puts "R 4: [R 4 cluster info]"
            puts "R 7: [R 7 cluster info]"
            fail "Cluster is down"
        }

        # Make sure the key exists and is consistent.
        R 7 readonly
        wait_for_condition 1000 50 {
            [R 4 get key_991803] eq $small_value &&
            [R 7 get key_991803] eq $small_value
        } else {
            catch {puts "R 4: [R 4 get key_991803]"}
            catch {puts "R 7: [R 7 get key_991803]"}
            fail "Key not consistent"
        }

        if {$type == "sigstop"} {
            resume_process $primary0_pid

            # Wait for the old primary to go online and become a replica.
            wait_for_condition 1000 50 {
                [s 0 role] eq {slave}
            } else {
                fail "The old primary was not converted into replica"
            }
        }
    }
} ;# proc

start_cluster 4 4 {tags {external:skip cluster} overrides {cluster-node-timeout 1000 cluster-migration-barrier 999 shutdown-timeout 0}} {
    test_nonempty_replica "shutdown"
} my_slot_allocation cluster_allocate_replicas ;# start_cluster

start_cluster 4 4 {tags {external:skip cluster} overrides {cluster-node-timeout 1000 cluster-migration-barrier 999 shutdown-timeout 0}} {
    test_nonempty_replica "sigstop"
} my_slot_allocation cluster_allocate_replicas ;# start_cluster

# A replica whose link to its primary is down holds a cached primary. If it
# moves to another shard, that cached primary must not be used to report an
# offset, or the replica can win a failover of the new shard without its data.
start_cluster 4 4 {tags {external:skip cluster} overrides {cluster-node-timeout 1000 cluster-migration-barrier 999 shutdown-timeout 0}} {
    test "Migrated replica with a cached primary does not win the failover" {
        # Give the old shard a higher offset than the new shard.
        R 0 set key_991803 [string repeat "x" 1024]
        R 3 set key_977613 [string repeat "y" 10240]
        wait_for_ofs_sync [srv 0 client] [srv -4 client]
        wait_for_ofs_sync [srv -3 client] [srv -7 client]

        # Keep the full sync with the new primary from finishing.
        R 0 config set rdb-key-save-delay 100000000
        R 4 config set cluster-replica-validity-factor 0
        R 7 config set cluster-replica-validity-factor 0

        # Cut 7 off from its primary 3 so that 7 keeps a cached primary.
        R 3 config set requirepass cached-primary-test
        R 3 client kill type replica
        wait_for_condition 100 100 {
            [s -7 master_link_status] eq {down}
        } else {
            fail "Replica 7 is still connected to primary 3"
        }
        set old_offset [s -7 slave_repl_offset]

        # Move 7 to shard 0.
        R 7 cluster replicate [R 0 cluster myid]
        wait_for_condition 100 100 {
            [get_my_primary_peer 7] eq "[srv 0 host]:[srv 0 port]"
        } else {
            fail "Replica 7 did not move to primary 0"
        }

        set offset_after_move [s -7 slave_repl_offset]

        # Fail primary 0. Replica 4 has the data and must win.
        catch {R 0 shutdown nosave}
        wait_for_condition 1000 50 {
            [s -4 role] eq {master} || [s -7 role] eq {master}
        } else {
            fail "No failover happened"
        }
        assert_equal {master} [s -4 role]
        assert_equal {slave} [s -7 role]

        # 7 had none of shard 0's data, so it must not have reported the
        # old shard's offset.
        assert_lessthan $offset_after_move $old_offset

        R 3 config set requirepass ""
    }
} my_slot_allocation cluster_allocate_replicas ;# start_cluster

proc test_sub_replica {type} {
    test "Sub-replica reports zero repl offset and rank, and fails to win election - $type" {
        # Write a key to primary 0, slot 1, make a small repl_offset.
        set small_value [string repeat "x" 1024]
        R 0 set key_991803 $small_value
        assert_equal $small_value [R 0 get key_991803]

        # Write a key to primary 3, slot 0, make a big repl_offset.
        set large_value [string repeat "y" 10240]
        R 3 set key_977613 $large_value
        assert_equal $large_value [R 3 get key_977613]

        R 3 config set cluster-replica-validity-factor 0
        R 7 config set cluster-replica-validity-factor 0
        R 3 config set cluster-allow-replica-migration yes
        R 7 config set cluster-allow-replica-migration no

        # Make server 4 (the freshest replica) win deterministically: servers 3/7
        # honor the delay, while rank #0 server 4 fires immediately via the fast path.
        R 3 debug cluster-failover-delay 3000
        R 4 debug cluster-failover-delay 3000
        R 7 debug cluster-failover-delay 3000

        # 10s, make sure primary 0 will hang in the save.
        R 0 config set rdb-key-save-delay 100000000

        # Move slot 0 from primary 3 to primary 0.
        set addr "[srv 0 host]:[srv 0 port]"
        set myid [R 3 CLUSTER MYID]
        set code [catch {
            exec $::VALKEY_CLI_BIN {*}[valkeycli_tls_config "./tests"] --cluster rebalance $addr --cluster-weight $myid=0
        } result]
        if {$code != 0} {
            fail "valkey-cli --cluster rebalance returns non-zero exit code, output below:\n$result"
        }

        # Make sure server 3 and server 7 becomes a replica of primary 0.
        wait_for_condition 1000 50 {
            [get_my_primary_peer 3] eq $addr &&
            [get_my_primary_peer 7] eq $addr
        } else {
            puts "R 3 role: [R 3 role]"
            puts "R 7 role: [R 7 role]"
            fail "Server 3 and 7 role response has not changed"
        }

        # Make sure server 7 got a sub-replica log.
        verify_log_message_re -7 {I'm a sub-replica!|My primary .* became a replica} 0

        if {$type == "shutdown"} {
            # Shutdown primary 0.
            catch {R 0 shutdown nosave}
        } elseif {$type == "sigstop"} {
            # Pause primary 0.
            set primary0_pid [s 0 process_id]
            pause_process $primary0_pid
        }

        # Wait for the replica to become a primary, and make sure
        # the other primary become a replica.
        wait_for_condition 1000 50 {
            [s -4 role] eq {master} &&
            [s -3 role] eq {slave} &&
            [s -7 role] eq {slave}
        } else {
            puts "s -4 role: [s -4 role]"
            puts "s -3 role: [s -3 role]"
            puts "s -7 role: [s -7 role]"
            fail "Failover does not happened"
        }

        # The node may not be able to initiate an election in time due to
        # problems with cluster communication. If an election is initiated,
        # we make sure the offset of server 3 / 7 is 0.
        if {[count_log_message -3 "Start of election\\|scheduling failover"] != 0} {
            verify_log_message_re -3 {(Start of election|scheduling failover).*offset 0} 0
        }
        if {[count_log_message -7 "Start of election\\|scheduling failover"] != 0} {
            verify_log_message_re -7 {(Start of election|scheduling failover).*offset 0} 0
        }

        # Wait for the cluster to be ok.
        wait_for_condition 1000 50 {
            [R 3 cluster slots] eq [R 4 cluster slots] &&
            [R 4 cluster slots] eq [R 7 cluster slots] &&
            [CI 3 cluster_state] eq "ok" &&
            [CI 4 cluster_state] eq "ok" &&
            [CI 7 cluster_state] eq "ok"
        } else {
            puts "R 3: [R 3 cluster info]"
            puts "R 4: [R 4 cluster info]"
            puts "R 7: [R 7 cluster info]"
            fail "Cluster is down"
        }

        # Make sure the key exists and is consistent.
        R 3 readonly
        R 7 readonly
        wait_for_condition 1000 50 {
            [R 3 get key_991803] eq $small_value && [R 3 get key_977613] eq $large_value &&
            [R 4 get key_991803] eq $small_value && [R 4 get key_977613] eq $large_value &&
            [R 7 get key_991803] eq $small_value && [R 7 get key_977613] eq $large_value
        } else {
            catch {puts "R 3: [R 3 keys *]"}
            catch {puts "R 4: [R 4 keys *]"}
            catch {puts "R 7: [R 7 keys *]"}
            fail "Key not consistent"
        }

        if {$type == "sigstop"} {
            resume_process $primary0_pid

            # Wait for the old primary to go online and become a replica.
            wait_for_condition 1000 50 {
                [s 0 role] eq {slave}
            } else {
                fail "The old primary was not converted into replica"
            }
        }
    }
}

start_cluster 4 4 {tags {external:skip cluster} overrides {cluster-node-timeout 1000 cluster-migration-barrier 999 shutdown-timeout 0}} {
    test_sub_replica "shutdown"
} my_slot_allocation cluster_allocate_replicas ;# start_cluster

start_cluster 4 4 {tags {external:skip cluster} overrides {cluster-node-timeout 1000 cluster-migration-barrier 999 shutdown-timeout 0}} {
    test_sub_replica "sigstop"
} my_slot_allocation cluster_allocate_replicas ;# start_cluster

proc test_cluster_setslot {type} {
    test "valkey-cli make source node ignores NOREPLICAS error when doing the last CLUSTER SETSLOT - $type" {
        R 3 config set cluster-allow-replica-migration no
        R 7 config set cluster-allow-replica-migration yes

        if {$type == "setslot"} {
            # Make R 7 drop the PING message so that we have a higher
            # chance to trigger the migration from CLUSTER SETSLOT.
            R 7 DEBUG DROP-CLUSTER-PACKET-FILTER 1
        }

        # Move slot 0 from primary 3 to primary 0.
        set addr "[srv 0 host]:[srv 0 port]"
        set myid [R 3 CLUSTER MYID]
        set code [catch {
            exec $::VALKEY_CLI_BIN {*}[valkeycli_tls_config "./tests"] --cluster rebalance $addr --cluster-weight $myid=0
        } result]
        if {$code != 0} {
            fail "valkey-cli --cluster rebalance returns non-zero exit code, output below:\n$result"
        }

        # Wait for R 3 to report that it is an empty primary (cluster-allow-replica-migration no)
        wait_for_log_messages -3 {"*I am now an empty primary*"} 0 1000 50

        if {$type == "setslot"} {
            R 7 DEBUG DROP-CLUSTER-PACKET-FILTER -1
        }

        # Make sure server 3 lost its replica (server 7) and server 7 becomes a replica of primary 0.
        wait_for_condition 1000 50 {
            [s -3 role] eq {master} &&
            [s -3 connected_slaves] eq 0 &&
            [s -7 role] eq {slave} &&
            [get_my_primary_peer 7] eq $addr
        } else {
            puts "R 3 role: [R 3 role]"
            puts "R 7 role: [R 7 role]"
            fail "Server 3 and 7 role response has not changed"
        }
    }
}

start_cluster 4 4 {tags {external:skip cluster} overrides {cluster-node-timeout 1000 cluster-migration-barrier 999}} {
    test_cluster_setslot "gossip"
} my_slot_allocation cluster_allocate_replicas ;# start_cluster

start_cluster 4 4 {tags {external:skip cluster} overrides {cluster-node-timeout 1000 cluster-migration-barrier 999}} {
    test_cluster_setslot "setslot"
} my_slot_allocation cluster_allocate_replicas ;# start_cluster

start_cluster 3 0 {tags {external:skip cluster} overrides {cluster-node-timeout 1000 cluster-migration-barrier 999}} {
    test "Empty primary will check and delete the dirty slots" {
        R 2 config set cluster-allow-replica-migration no

        # Write a key to slot 0.
        R 2 incr key_977613

        # Move slot 0 from primary 2 to primary 0.
        R 0 cluster bumpepoch
        R 0 cluster setslot 0 node [R 0 cluster myid]

        # Wait for R 2 to report that it is an empty primary (cluster-allow-replica-migration no)
        wait_for_log_messages -2 {"*I am now an empty primary*"} 0 1000 50

        # Make sure primary 0 will delete the dirty slots.
        verify_log_message -2 "*Deleting keys in dirty slot 0*" 0
        assert_equal [R 2 dbsize] 0
    }
} my_slot_allocation cluster_allocate_replicas ;# start_cluster

# Replica migration test.
# Check that orphaned primaries are joined by replicas of primaries having
# multiple replicas attached, according to the migration barrier settings.
start_cluster 5 10 {tags {external:skip cluster} overrides {shutdown-timeout 0}} {
test "Replica migration to orphaned primaries" {

    # In Raft mode, voters are chosen at random. Make sure the replicas we
    # pause aren't voters, so that pausing them doesn't lose the quorum.
    if {$::cluster_raft} {
        set ids {}
        foreach i {5 10 6 11} {
            R $i CONFIG SET cluster-voter no
            lappend ids [R $i CLUSTER MYID]
        }
        wait_for_condition 100 100 {
            [cluster_all_see_flag {0} $ids learner]
        } else {
            fail "The replicas to pause are still voters"
        }
    }

    # Killing all the replicas of primary #0 and #1
    pause_process [srv -5 pid]
    pause_process [srv -10 pid]
    pause_process [srv -6 pid]
    pause_process [srv -11 pid]

    # R0 and R1 will trigger replica migration.
    wait_for_condition 1000 50 {
        [expr {[count_log_message -7 "Migrating to orphaned primary"] +
              [count_log_message -8 "Migrating to orphaned primary"] +
              [count_log_message -9 "Migrating to orphaned primary"] +
              [count_log_message -12 "Migrating to orphaned primary"] +
              [count_log_message -13 "Migrating to orphaned primary"] +
              [count_log_message -14 "Migrating to orphaned primary"]}] == 2
    } else {
        fail "Replicas did not trigger replica migration "
    }

    # Primary should have at least one replica"
    for {set id 0} {$id < 5} {incr id} {
        wait_for_condition 1000 50 {
            [llength [lindex [R $id role] 2]] >= 1
        } else {
            fail "Primary #$id has no replicas"
        }
    }

    resume_process [srv -5 pid]
    resume_process [srv -10 pid]
    resume_process [srv -6 pid]
    resume_process [srv -11 pid]
} ;# test
} ;# start_cluster

# Now test the migration to a primary which used to be a replica, after
# a failover.
start_cluster 5 10 {tags {external:skip cluster} overrides {shutdown-timeout 0}} {
    test "Primary #12 should get at least one migrated replica" {
        # Kill replica #7 of primary #2. Only replica left is #12 now"
        pause_process [srv -7 pid]

        # Killing primary node #2, #12 should failover
        pause_process [srv -2 pid]
        wait_for_condition 1000 50 {
            [s -12 role] eq {master}
        } else {
            fail "No failover detected"
        }

        wait_for_cluster_state ok
        cluster_write_test [srv -1 port]
        assert {[s -12 role] eq {master}}

        # The remaining instance is now without replicas. Some other replica
        # should migrate to it.
        wait_for_condition 1000 50 {
            [llength [lindex [R 12 role] 2]] >= 1
        } else {
            fail "Primary #12 has no replicas"
        }

        resume_process [srv -7 pid]
        resume_process [srv -2 pid]
    }
} ;# start_cluster

# R2 is an empty primary with replicas R3 and R4.
proc empty_primary_slot_allocation {masters replicas} {
    R 0 cluster addslotsrange 0 8191
    R 1 cluster addslotsrange 8192 16383
}

proc empty_primary_replica_allocation {masters replicas} {
    set r2_id [R 2 cluster myid]
    R 3 cluster replicate $r2_id
    R 4 cluster replicate $r2_id
}

start_cluster 3 2 {tags {external:skip cluster} overrides {cluster-node-timeout 1000}} {
    test "Replicas follow an empty primary that becomes a replica" {
        set addr "[srv 0 host]:[srv 0 port]"
        R 2 cluster replicate [R 0 cluster myid]
        wait_for_condition 1000 50 {
            [get_my_primary_peer 2] eq $addr &&
            [get_my_primary_peer 3] eq $addr &&
            [get_my_primary_peer 4] eq $addr
        } else {
            fail "R2, R3 and R4 didn't all become replicas of R0"
        }
        set shard_id [R 0 cluster myshardid]
        wait_for_condition 1000 50 {
            [R 2 cluster myshardid] eq $shard_id &&
            [R 3 cluster myshardid] eq $shard_id &&
            [R 4 cluster myshardid] eq $shard_id
        } else {
            fail "R2, R3 and R4 aren't in R0's shard"
        }
        wait_for_cluster_propagation
    }
} empty_primary_slot_allocation empty_primary_replica_allocation ;# start_cluster
