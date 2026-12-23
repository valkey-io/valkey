# Tests multi-databases in cluster mode



proc get_my_replica {cluster_nodes} {
    if {[llength $cluster_nodes] == 0} {
        assert_failed "No replica found!"
    }
    set line [lindex $cluster_nodes 0]
    if {[lindex $line 2] ne "slave"} {
        assert_failed "First node is not a replica!"
    }
    set slave_info [split [lindex $line 1] ":@"]
    set ip [lindex $slave_info 0]
    set port [lindex $slave_info 1]
    return [valkey_client_by_addr $ip $port]
}

start_cluster 1 1 {tags {external:skip cluster} } {
    config_set_all_nodes cluster-allow-replica-migration no

    set primary_id 0

    test "Cluster is up" {        
        wait_for_cluster_state ok        
    }

    test "Key-based commands can be used on multiple databases" {        
        # Switching database from 0 to 9
        R $primary_id select 9    
        # Writing a key to database 9    
        set key "key1"        
        set val "hello"     
        R $primary_id set $key $val    
        assert_equal [R $primary_id get $key] $val            
        R $primary_id flushall
    } 

    test "Key-based commands across multiple databases" {     
        set keys_per_db 100

        # Set keys in all DBs
        for {set db 0} {$db < 16} {incr db} {
            R $primary_id select $db
            for {set i 0} {$i < $keys_per_db} {incr i} {
                set key "{$db}key$i"
                set val "hello_db${db}_key$i"
                R $primary_id set $key $val
                assert_equal [R $primary_id get $key] $val
            }
            assert_equal [R $primary_id dbsize] $keys_per_db
        }

        # Verify all values
        for {set db 0} {$db < 16} {incr db} {
            R $primary_id select $db
            assert_equal [R $primary_id dbsize] $keys_per_db
            for {set i 0} {$i < $keys_per_db} {incr i} {
                set key "{$db}key$i"
                set expected_val "hello_db${db}_key$i"
                assert_equal [R $primary_id get $key] $expected_val
            }
        }

        # Delete all keys and verify deletion
        for {set db 0} {$db < 16} {incr db} {
            R $primary_id select $db
            for {set i 0} {$i < $keys_per_db} {incr i} {
                set key "{$db}key$i"
                R $primary_id del $key
            }
            assert_equal [R $primary_id dbsize] 0
        }
        
    }

    test "Validate slot statistics using cluster countkeysinslot and cluster getkeysinslot" {        
        set primary_id 0
        set keys_per_db 100

        # Set keys in all DBs with same hash slot
        for {set db 0} {$db < 16} {incr db} {
            R $primary_id select $db
            for {set i 0} {$i < $keys_per_db} {incr i} {
                set key "{x}key$i"
                set val "hello_db${db}_{x}key$i"
                R $primary_id set $key $val
                assert_equal [R $primary_id get $key] $val
            }
        }

        # Get a random key to determine the slot, which will be identical to all keys
        set random_key [R $primary_id randomkey]
        assert_not_equal $random_key ""
        
        set slot [R $primary_id cluster keyslot $random_key]
        assert_not_equal $slot ""

        # Validate slot key distribution in each database
        for {set db 0} {$db < 16} {incr db} {
            R $primary_id select $db
            set keys_in_slot [R $primary_id cluster countkeysinslot $slot]
            # Since all keys are mapped to a single slot, the number of keys in the currently selected db should match $keys_per_db
            assert_equal $keys_in_slot $keys_per_db 
        }

        # Make sure slot-stats counts keys in all databases
        set slotstats [R $primary_id CLUSTER SLOT-STATS  SLOTSRANGE  $slot $slot]    
        regexp {^\{(\d+)\s+\{key-count\s+(\d+)} $slotstats _ parsed_slot parsed_count
        set total_items [expr $keys_per_db * 16]
        assert_equal $parsed_slot $slot
        assert_equal $parsed_count $total_items

        # Verify key retrieval by slot for each database
        for {set db 0} {$db < 16} {incr db} {
            R $primary_id select $db
            set slot_keys [R $primary_id cluster getkeysinslot $slot $keys_per_db]
            assert_equal [llength $slot_keys] $keys_per_db
            foreach key $slot_keys {
                if {![regexp {^\{x\}key\d+$} $key]} {
                    error "Key format mismatch: $key"
                }
                set expected_val "hello_db${db}_$key"            
                assert_equal [R $primary_id get $key] $expected_val
            }
        }

        # Delete all keys and verify slot emptiness
        for {set db 0} {$db < 16} {incr db} {
            R $primary_id select $db
            for {set i 0} {$i < $keys_per_db} {incr i} {
                set key "{x}key$i"
                R $primary_id del $key
            }
            assert_equal [R $primary_id dbsize] 0
        }

        # Ensure the slot is empty
        set remaining_keys [R $primary_id cluster countkeysinslot $slot]
        assert_equal $remaining_keys 0
    }



    test "Replication: Write to multiple databases and verify replica" {
        set primary_id 0
        set replica [get_my_replica [R $primary_id cluster replicas [R $primary_id CLUSTER MYID]]]
        $replica READONLY
        set keys_per_db 50

        # Set keys in all DBs on the primary node
        for {set db 0} {$db < 16} {incr db} {
            R $primary_id select $db
            for {set i 0} {$i < $keys_per_db} {incr i} {
                set key "key$i"
                set val "primary_db${db}_key$i"
                R $primary_id set $key $val            
                assert_equal [R $primary_id get $key] $val
            }
            assert_equal [R $primary_id dbsize] $keys_per_db
        }


        # Wait for replication to catch up
        after 500

        # Verify data exists in the replica
        for {set db 0} {$db < 16} {incr db} {
            $replica select $db
            assert_equal [$replica dbsize] $keys_per_db
            for {set i 0} {$i < $keys_per_db} {incr i} {
                set key "key$i"
                set expected_val "primary_db${db}_key$i"
                assert_equal [$replica get $key] $expected_val
            }
        }

        # Delete all keys on the primary node
        for {set db 0} {$db < 16} {incr db} {
            R $primary_id select $db
            for {set i 0} {$i < $keys_per_db} {incr i} {
                set key "key$i"
                R $primary_id del $key
            }
            assert_equal [R $primary_id dbsize] 0
        }

        # Wait for deletion to replicate
        assert_equal 1 [R $primary_id wait 1 5000]

        # Ensure replica is also empty
        for {set db 0} {$db < 16} {incr db} {
            $replica select $db
            assert_equal [$replica dbsize] 0
        }
    }


    test "SWAPDB is not supported in cluster mode" {
        set primary_id 0

        set replica [get_my_replica [R $primary_id cluster replicas [R $primary_id CLUSTER MYID]]]

        $replica READONLY

        # Create two databases and add keys
        R $primary_id select 1
        R $primary_id set key1 "value1_db1"
        R $primary_id set key2 "value2_db1"
        
        R $primary_id select 2
        R $primary_id set key1 "value1_db2"
        R $primary_id set key2 "value2_db2"
        
        # Wait for replication to catch up
        after 500
        
        # Verify keys exist in replica
        $replica select 1
        assert_equal [$replica get key1] "value1_db1"
        assert_equal [$replica get key2] "value2_db1"
        
        $replica select 2
        assert_equal [$replica get key1] "value1_db2"
        assert_equal [$replica get key2] "value2_db2"
        
        # Swap databases on primary
        set result [catch {assert_error [R $primary_id swapdb 1 2]} err]    
        assert_match "ERR SWAPDB is not allowed in cluster mode" $err        
        
    }

    test "Cross-DB Expiry Handling" {
        set primary_id 0   
        set replica [get_my_replica [R $primary_id cluster replicas [R $primary_id CLUSTER MYID]]]
        $replica READONLY
        
        set key "key1"
        $replica select 1
        R $primary_id select 1
        R $primary_id set $key "value1"
        after 500 
        
        assert_equal [$replica exists $key] 1

        R $primary_id expire $key 1
        
        after 1500
        assert_equal [R $primary_id exists $key] 0
        assert_equal [$replica exists $key] 0
            
        
        R $primary_id flushall
    }


    test "Persistence across restart with multiple databases" {
        set primary_id 0
        set keys_per_db 100

        # Set keys in all DBs
        for {set db 0} {$db < 16} {incr db} {
            R $primary_id select $db
            for {set i 0} {$i < $keys_per_db} {incr i} {
                set key "${db}key$i"
                set val "value_db${db}_key$i"
                R $primary_id set $key $val
                assert_equal [R $primary_id get $key] $val
            }
            assert_equal [R $primary_id dbsize] $keys_per_db
        }

        # Run save to save the RDB
        R $primary_id save
        
        # Restart instance
        
        restart_server $primary_id true false

        wait_for_cluster_state ok

        # Verify keys after restart
        for {set db 0} {$db < 16} {incr db} {
            R $primary_id select $db
            assert_equal [R $primary_id dbsize] $keys_per_db
            for {set i 0} {$i < $keys_per_db} {incr i} {
                set key "${db}key$i"
                set expected_val "value_db${db}_key$i"
                assert_equal [R $primary_id get $key] $expected_val
            }
        }
        R $primary_id flushall        
    }

    test "Copy key to other database" {
        set primary_id 0

        set key "{xyz}key"
        set key_copy "{xyz}key_copy"

        # Set key "xyz" in database 0 with a test value
        R $primary_id select 0
        R $primary_id set $key "test_value"
            
        # Use the COPY command to copy key "xyz" to a new key "xyz_copy" in database 15
        R $primary_id copy $key $key_copy DB 15

        # Verify that the copied key exists in database 15 with the correct value
        R $primary_id select 15
        assert_equal [R $primary_id get $key_copy] "test_value"

        # Optionally, verify that the original key still exists in database 0
        R $primary_id select 0
        assert_equal [R $primary_id get $key] "test_value"

        R $primary_id flushall
    }

    test "CLUSTER RESET should fail if databases contain keys" {
        set primary_id 0

        R $primary_id select 0
        R $primary_id flushall
        R $primary_id select 9
        R $primary_id set "key1" "test_value"

        # CLUSTER RESET should fail as the db isn't empty
        assert_error "ERR CLUSTER RESET can't be called with master nodes containing keys" {R $primary_id CLUSTER RESET}

        R $primary_id flushall
    }

    test "Move key to other database" {
        set primary_id 0

        set key "{xyz}key1"
        

        # Set key "xyz" in database 0 with a test value
        R $primary_id select 0
        R $primary_id set $key "test_value"
          
        R $primary_id move $key 15  

        # Verify that the copied key exists in database 15 with the correct value
        R $primary_id select 15
        assert_equal [R $primary_id get $key] "test_value"

        R $primary_id flushall
    }

    test "Flushslot with multiple databases" {
        set primary_id 0
        # Add a key in each of the first 4 databases (db0 to db3)
        for {set db 0} {$db < 4} {incr db} {
            R $primary_id select $db
            R $primary_id set "key${db}" "value${db}"
        }

        # Attempt to run CLUSTER FLUSHSLOTS and expect it to fail
        assert_error "ERR DB must be empty to perform CLUSTER FLUSHSLOTS." {R $primary_id CLUSTER FLUSHSLOTS}

        # Flush database 0 and try again; it should still fail since keys remain in db1, db2, and db3
        R $primary_id select 0
        R $primary_id flushdb
        
        # Attempt to run CLUSTER FLUSHSLOTS and expect it to fail
        assert_error "ERR DB must be empty to perform CLUSTER FLUSHSLOTS." {R $primary_id CLUSTER FLUSHSLOTS}
        
        for {set db 0} {$db < 4} {incr db} {
            R $primary_id select $db
            R $primary_id flushdb
        }
        
        # FLUSHSLOTS should not fail now 
        R $primary_id CLUSTER FLUSHSLOTS
     
    }
}

# The replication stream continues in the DB it was in, without a SELECT, when a
# restarted replica partially resyncs: both the writes made while the replica was
# down, replayed from the backlog, and the next ones.
foreach persistence {rdb aof} {
    if {$persistence eq "rdb"} {
        # Without an RDB file saved at shutdown, the replica would restart from the
        # RDB file of its initial sync, and the backlog it then gets would start
        # with a SELECT.
        set overrides {appendonly no save {900 1}}
    } else {
        set overrides {appendonly yes aof-replication-offset yes}
    }
    set ::multidb_persistence $persistence
    start_cluster 1 1 [list tags {external:skip cluster} overrides $overrides] {
        test "Restarted replica partially resyncs in the DB of the replication stream ($::multidb_persistence)" {
            set primary [srv 0 client]
            set replica [srv -1 client]
            set retries [expr {$::valgrind ? 500 : 100}]
            wait_for_condition $retries 100 {
                [status $replica master_link_status] eq "up"
            } else {
                fail "Replica didn't sync"
            }
            $primary select 5
            $primary set a 1
            wait_for_ofs_sync $primary $replica
            if {$::multidb_persistence eq "aof"} {
                wait_for_condition $retries 100 {
                    [set info [$replica info persistence]] ne "" &&
                    [getInfoProperty $info aof_rewrite_scheduled] == 0 &&
                    [getInfoProperty $info aof_rewrite_in_progress] == 0
                } else {
                    fail "Replica didn't finish its initial AOF rewrite"
                }
            }
            $primary config resetstat

            catch {$replica shutdown}
            wait_for_condition $retries 100 {
                ![is_alive [srv -1 pid]]
            } else {
                fail "Replica didn't exit"
            }
            $primary set b 2
            restart_server -1 true false
            set replica [srv -1 client]
            wait_for_condition $retries 100 {
                [status $replica master_link_status] eq "up"
            } else {
                fail "Replica didn't reconnect"
            }
            assert_equal 0 [status $primary sync_full]
            assert_equal 1 [status $primary sync_partial_ok]

            # The replication stream is still in DB 5, so these writes have no SELECT.
            $primary set c 3
            wait_for_ofs_sync $primary $replica
            $replica readonly
            $replica select 5
            assert_equal 2 [$replica get b]
            assert_equal 3 [$replica get c]
            $replica select 0
            assert_equal 0 [$replica exists b]
            assert_equal 0 [$replica exists c]
        }
    }

    # Same scenario after a failover while the replica was down: the restarted
    # replica partially resyncs (+CONTINUE with the new replid) and replays the
    # pre-failover write from the backlog without a SELECT, which must land in DB 5.
    start_cluster 1 2 [list tags {external:skip cluster} overrides $overrides] {
        test "Restarted replica partially resyncs in the DB of the replication stream after failover ($::multidb_persistence)" {
            set old_primary [srv 0 client]
            set new_primary [srv -1 client]
            set replica [srv -2 client]
            set retries [expr {$::valgrind ? 500 : 100}]
            wait_for_condition $retries 100 {
                [status $new_primary master_link_status] eq "up" &&
                [status $replica master_link_status] eq "up"
            } else {
                fail "Replicas didn't sync"
            }
            $old_primary select 5
            $old_primary set a 1
            wait_for_ofs_sync $old_primary $new_primary
            wait_for_ofs_sync $old_primary $replica
            if {$::multidb_persistence eq "aof"} {
                wait_for_condition $retries 100 {
                    [set info [$replica info persistence]] ne "" &&
                    [getInfoProperty $info aof_rewrite_scheduled] == 0 &&
                    [getInfoProperty $info aof_rewrite_in_progress] == 0
                } else {
                    fail "Replica didn't finish its initial AOF rewrite"
                }
            }

            catch {$replica shutdown}
            wait_for_condition $retries 100 {
                ![is_alive [srv -2 pid]]
            } else {
                fail "Replica didn't exit"
            }
            # Written in DB 5 without a SELECT while the replica is down.
            $old_primary set b 2
            wait_for_ofs_sync $old_primary $new_primary

            # Promote the other replica to primary; the old primary becomes its replica.
            $new_primary cluster failover takeover
            wait_for_condition $retries 100 {
                [status $new_primary role] eq "master" &&
                [status $old_primary role] eq "slave" &&
                [status $old_primary master_link_status] eq "up"
            } else {
                fail "Failover didn't complete"
            }
            $old_primary config resetstat
            $new_primary config resetstat

            $new_primary select 5
            $new_primary set c 3
            wait_for_ofs_sync $new_primary $old_primary

            restart_server -2 true false
            set replica [srv -2 client]
            wait_for_condition $retries 100 {
                [status $replica master_link_status] eq "up" &&
                [status $replica master_port] eq [srv -1 port]
            } else {
                fail "Replica didn't reconnect to the new primary"
            }
            wait_for_ofs_sync $new_primary $replica
            assert_equal 0 [status $old_primary sync_full]
            assert_equal 0 [status $new_primary sync_full]
            assert {[status $new_primary sync_partial_ok] >= 1}

            $replica readonly
            $replica select 5
            assert_equal 2 [$replica get b]
            assert_equal 3 [$replica get c]
            $replica select 0
            assert_equal 0 [$replica exists b]
            assert_equal 0 [$replica exists c]
        }
    }
}

start_cluster 1 1 {tags {external:skip cluster} overrides {cluster-databases 128}} {
    config_set_all_nodes cluster-allow-replica-migration no
    set primary_id 0
    set replica_id 1

    test "Cluster is up" {
        wait_for_cluster_state ok
    }

    test "SELECT of unused databases in cluster mode does not push the server over maxmemory" {
        R $primary_id config set maxmemory-policy noeviction
        test_defer {
            R $primary_id config set maxmemory 0
            R $primary_id config set maxmemory-policy noeviction
            R $primary_id select 0
            R $primary_id flushall
        }
        set used [status [Rn $primary_id] used_memory]
        set limit [expr {$used + 20*1024*1024}]
        R $primary_id config set maxmemory $limit

        set refused 0
        for {set db 1} {$db <= 100} {incr db} {
            if {[catch {R $primary_id select $db} err]} {
                assert_match {*OOM*} $err
                incr refused
            }
        }
        assert {$refused > 0}
        R $primary_id select 0
        assert {[status [Rn $primary_id] used_memory] <= $limit}
        assert_equal [R $primary_id set foo bar] {OK}
    } {*} {needs:config-maxmemory}

    test "SELECT of an existing database still works over maxmemory" {
        R $primary_id config set maxmemory-policy noeviction
        test_defer {
            R $primary_id config set maxmemory 0
            R $primary_id config set maxmemory-policy noeviction
            R $primary_id select 0
        }
        R $primary_id select 1
        R $primary_id select 0
        R $primary_id config set maxmemory 1
        assert_equal [R $primary_id select 1] {OK}
        assert_equal [R $primary_id select 0] {OK}
        assert_error {*OOM*} {R $primary_id select 110}
        assert_equal [R $primary_id select 0] {OK}
    } {*} {needs:config-maxmemory}

    test "MOVE and COPY DB refuse to create a database that would exceed maxmemory" {
        R $primary_id config set maxmemory-policy noeviction
        test_defer {
            R $primary_id config set maxmemory 0
            R $primary_id config set maxmemory-policy noeviction
            R $primary_id select 0
            R $primary_id flushall
        }
        R $primary_id select 0
        R $primary_id set "{maxmem}srckey" value
        R $primary_id config set maxmemory 1
        assert_error {*OOM*} {R $primary_id move "{maxmem}srckey" 120}
        assert_equal [R $primary_id get "{maxmem}srckey"] {value}
        assert_error {*OOM*} {R $primary_id copy "{maxmem}srckey" "{maxmem}dstkey" DB 121}
        assert_equal [R $primary_id exists "{maxmem}dstkey"] 0
        R $primary_id config set maxmemory 0
        assert_equal [R $primary_id move "{maxmem}srckey" 120] 1
        R $primary_id select 120
        assert_equal [R $primary_id get "{maxmem}srckey"] {value}
        R $primary_id select 0
    } {*} {needs:config-maxmemory}

    test "Replica still creates a database selected on the primary when over maxmemory" {
        R $primary_id config set maxmemory 0
        R $primary_id select 5
        R $primary_id set replkey replval
        R $primary_id select 0
        wait_for_ofs_sync [Rn $primary_id] [Rn $replica_id]
        R $replica_id config set maxmemory 1
        test_defer {
            R $replica_id config set maxmemory 0
            R $primary_id config set maxmemory 0
            R $primary_id select 0
            R $primary_id flushall
        }
        R $primary_id select 122
        R $primary_id set replkey2 replval2
        R $primary_id select 0
        wait_for_ofs_sync [Rn $primary_id] [Rn $replica_id]
        R $replica_id readonly
        R $replica_id select 122
        assert_equal [R $replica_id get replkey2] {replval2}
        R $replica_id select 0
    } {*} {needs:config-maxmemory}
}
unset -nocomplain ::multidb_persistence
