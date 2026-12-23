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
        if {[count_log_message -3 "Start of election"] != 0} {
            verify_log_message -3 "*Start of election*offset 0*" 0
        }
        if {[count_log_message -7 "Start of election"] != 0} {
            verify_log_message -7 "*Start of election*offset 0*" 0
        }

        # Make sure the right replica gets the higher rank.
        verify_log_message -4 "*Start of election*rank #0*" 0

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

        verify_log_message -4 "*Start of election*rank #0*" 0

        # The node may not be able to initiate an election in time due to
        # problems with cluster communication. If an election is initiated,
        # we make sure server 7 gets the lower rank and it's offset is 0.
        if {[count_log_message -7 "Start of election"] != 0} {
            verify_log_message -7 "*Start of election*offset 0*" 0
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
        verify_log_message -7 "*I'm a sub-replica!*" 0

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
        if {[count_log_message -3 "Start of election"] != 0} {
            verify_log_message -3 "*Start of election*offset 0*" 0
        }
        if {[count_log_message -7 "Start of election"] != 0} {
            verify_log_message -7 "*Start of election*offset 0*" 0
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

# R0 is an empty shard, R1 owns all the slots.
proc my_slot_allocation2 {masters replicas} {
    R 1 cluster ADDSLOTSRANGE 0 16383
}

start_cluster 2 1 {tags {external:skip cluster} overrides {cluster-node-timeout 1000 cluster-migration-barrier 999}} {
    test "Empty shard will not be reconfigured after the cluster soft reset" {
        # Wait for R0 to see R2 as its replica so the reconfiguration code path
        # is actually exercised.
        set RO_id [R 0 CLUSTER MYID]
        set R2_id [R 2 CLUSTER MYID]
        wait_for_condition 1000 50 {
            [cluster_node_is_replica_of 0 $R2_id $RO_id]
        } else {
            fail "R 0 does not see R 2 as its replica"
        }

        R 2 cluster reset soft

        wait_for_condition 1000 50 {
            [llength [R 0 cluster shards]] == 3 &&
            [llength [R 1 cluster shards]] == 3 &&
            [llength [R 2 cluster shards]] == 3
        } else {
            fail "R 2 does not become a new shard"
        }

        # Make sure there is no reconfiguration
        assert_equal [s 0 role] "master"
        assert_equal [s -2 role] "master"
    }
} my_slot_allocation2 cluster_allocate_replicas ;# start_cluster

start_cluster 2 1 {tags {external:skip cluster} overrides {cluster-node-timeout 1000 cluster-migration-barrier 999}} {
    test "Empty shard will not be reconfigured after CLUSTER REPLICATE NO ONE" {
        # Wait for R0 to see R2 as its replica so the reconfiguration code path
        # is actually exercised.
        set R0_id [R 0 CLUSTER MYID]
        set R2_id [R 2 CLUSTER MYID]
        wait_for_condition 1000 50 {
            [cluster_node_is_replica_of 0 $R2_id $R0_id]
        } else {
            fail "R 0 does not see R 2 as its replica"
        }

        R 2 cluster replicate no one

        wait_for_condition 1000 50 {
            [llength [R 0 cluster shards]] == 3 &&
            [llength [R 1 cluster shards]] == 3 &&
            [llength [R 2 cluster shards]] == 3
        } else {
            fail "R 2 does not become a new shard"
        }

        # Make sure there is no reconfiguration
        assert_equal [s 0 role] "master"
        assert_equal [s -2 role] "master"
    }
} my_slot_allocation2 cluster_allocate_replicas ;# start_cluster

start_cluster 2 1 {tags {external:skip cluster} overrides {cluster-node-timeout 1000 cluster-migration-barrier 999}} {
    test "Empty shard can be reconfigured after the cluster failover" {
        R 2 cluster failover
        wait_for_condition 1000 50 {
            [s 0 role] eq {slave} &&
            [s -2 role] eq {master}
        } else {
            fail "The empty shard does not reconfigured after the failover"
        }
    }
} my_slot_allocation2 cluster_allocate_replicas ;# start_cluster

# Replica migration test.
# Check that orphaned primaries are joined by replicas of primaries having
# multiple replicas attached, according to the migration barrier settings.
start_cluster 5 10 {tags {external:skip cluster} overrides {shutdown-timeout 0}} {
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
} ;# start_cluster

# Now test the migration to a primary which used to be a replica, after
# a failover.
start_cluster 5 10 {tags {external:skip cluster} overrides {shutdown-timeout 0}} {
    test "Primary #12 should get at least one migrated replica" {
        # Kill replica #7 of primary #2. Only replica left is #12 now"
        pause_process [srv -7 pid]

        # Killing primary node #2, #12 should failover
        set current_epoch [CI 1 cluster_current_epoch]
        pause_process [srv -2 pid]
        wait_for_condition 1000 50 {
            [CI 1 cluster_current_epoch] > $current_epoch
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

# Replica migration when the smallest-ID replica has failed (#4969).
# Primary 0 has replicas 3, 4, 5; primary 1 has replica 6; primary 2 has replica 7.
# Primary 2's only replica (7) and primary 0's smallest-ID replica are paused.
# Primary 0 still has 2 working replicas and can spare one with migration barrier 1.
# Verify that another live replica migrates to primary 2 even though the smallest-ID replica failed.
proc repl_mig_replica_allocation {primaries replicas} {
    set p0 [R 0 CLUSTER MYID]
    set p1 [R 1 CLUSTER MYID]
    set p2 [R 2 CLUSTER MYID]
    R 3 CLUSTER REPLICATE $p0
    R 4 CLUSTER REPLICATE $p0
    R 5 CLUSTER REPLICATE $p0
    R 6 CLUSTER REPLICATE $p1
    R 7 CLUSTER REPLICATE $p2
}

proc repl_mig_lowest_id {idxs} {
    set best -1
    set best_id ""
    foreach i $idxs {
        set id [R $i CLUSTER MYID]
        if {$best == -1 || [string compare $id $best_id] < 0} {
            set best $i
            set best_id $id
        }
    }
    return $best
}

proc repl_mig_connected_replicas {primary} {
    return [llength [lindex [R $primary role] 2]]
}

proc repl_mig_migrated {victim} {
    set p2_port [srv -2 port]
    foreach i {3 4 5} {
        if {$i == $victim} continue
        set role [R $i role]
        if {[lindex $role 0] eq "slave" && [lindex $role 2] == $p2_port} {
            return 1
        }
    }
    return 0
}

proc repl_mig_run {seconds} {
    set victim [repl_mig_lowest_id {3 4 5}]
    wait_for_condition 100 100 {
        [repl_mig_connected_replicas 0] == 3 && [repl_mig_connected_replicas 2] == 1
    } else {
        fail "replicas did not connect before the test"
    }
    set victim_pid [s -$victim process_id]
    set orphan_pid [s -7 process_id]
    pause_process $victim_pid
    pause_process $orphan_pid

    set migrated 0
    for {set k 0} {$k < [expr {$seconds * 10}]} {incr k} {
        if {[repl_mig_migrated $victim]} {
            set migrated 1
            break
        }
        after 100
    }
    resume_process $victim_pid
    resume_process $orphan_pid
    return $migrated
}

start_cluster 3 5 {tags {external:skip cluster} overrides {cluster-node-timeout 1000 cluster-migration-barrier 1 cluster-allow-replica-migration yes}} {
    test "Replica migration: a failed or pfail smallest-ID replica does not block migration" {
        assert_equal 1 [repl_mig_run 15]
    }
} continuous_slot_allocation repl_mig_replica_allocation
