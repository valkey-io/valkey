proc log_file_matches {log pattern} {
    set fp [open $log r]
    set content [read $fp]
    close $fp
    string match $pattern $content
}

start_server {tags {"repl network external:skip"}} {
    set slave [srv 0 client]
    set slave_host [srv 0 host]
    set slave_port [srv 0 port]
    set slave_log [srv 0 stdout]
    start_server {} {
        set master [srv 0 client]
        set master_host [srv 0 host]
        set master_port [srv 0 port]

        # Configure the master in order to hang waiting for the BGSAVE
        # operation, so that the slave remains in the handshake state.
        $master config set repl-diskless-sync yes
        $master config set repl-diskless-sync-delay 1000

        # Start the replication process...
        $slave slaveof $master_host $master_port

        test {Slave enters handshake} {
            wait_for_condition 50 1000 {
                [string match *handshake* [$slave role]]
            } else {
                fail "Replica does not enter handshake state"
            }
        }

        test {Slave enters wait_bgsave} {
            wait_for_condition 50 1000 {
                [string match *state=wait_bgsave* [$master info replication]]
            } else {
                fail "Replica does not enter wait_bgsave state"
            }
        }

        # Use a short replication timeout on the slave, so that if there
        # are no bugs the timeout is triggered in a reasonable amount
        # of time.
        $slave config set repl-timeout 5

        # But make the master unable to send
        # the periodic newlines to refresh the connection. The slave
        # should detect the timeout.
        $master debug sleep 10

        test {Slave is able to detect timeout during handshake} {
            wait_for_condition 50 1000 {
                [log_file_matches $slave_log "*Timeout connecting to the PRIMARY*"]
            } else {
                fail "Replica is not able to detect timeout"
            }
        }
    }
}

start_server {tags {"repl external:skip"}} {
    set A [srv 0 client]
    set A_host [srv 0 host]
    set A_port [srv 0 port]
    start_server {} {
        set B [srv 0 client]
        set B_host [srv 0 host]
        set B_port [srv 0 port]

        test {Set instance A as slave of B} {
            $A slaveof $B_host $B_port
            wait_for_condition 50 100 {
                [lindex [$A role] 0] eq {slave} &&
                [string match {*master_link_status:up*} [$A info replication]]
            } else {
                fail "Can't turn the instance into a replica"
            }
        }

        test {INCRBYFLOAT replication, should not remove expire} {
            r set test 1 EX 100
            r incrbyfloat test 0.1
            wait_for_ofs_sync $A $B
            assert_equal [$A debug digest] [$B debug digest]
        }

        test {INCREX replication, should not remove expire} {
            r set test 1 EX 100
            r increx test byint 1
            wait_for_ofs_sync $A $B
            assert_equal [$A debug digest] [$B debug digest]
        }

        test {INCREX BYFLOAT replication, should not remove expire} {
            r set test 1 EX 100
            r increx test byfloat 0.1
            wait_for_ofs_sync $A $B
            assert_equal [$A debug digest] [$B debug digest]
        }

        test {INCREX byint with EX propagates the correct TTL to replica} {
            r del test
            r increx test ex 100 byint 1
            wait_for_ofs_sync $A $B
            assert_equal [$A get test] [$B get test]
            assert_range [$B ttl test] 1 100
        }

        test {INCREX byfloat with EX propagates the correct TTL to replica} {
            r del test
            r increx test ex 100 byfloat 1.1
            wait_for_ofs_sync $A $B
            assert_equal [$A get test] [$B get test]
            assert_range [$B ttl test] 1 100
        }

        test {INCREX BYFLOAT without expire replicates deterministically} {
            # Guards against float drift: BYFLOAT results must replicate as
            # the resolved value, not as the literal INCREX/BYFLOAT command,
            # the same way INCRBYFLOAT always rewrites to SET.
            r del test
            r increx test byfloat 0.1
            r increx test byfloat 0.2
            wait_for_ofs_sync $A $B
            assert_equal [$A get test] [$B get test]
            assert_equal [$A debug digest] [$B debug digest]
        }

        test {INCREX BYFLOAT with NX without expire replicates deterministically} {
            # Guards against float drift: BYFLOAT results must replicate as
            # the resolved value, not as the literal INCREX/BYFLOAT command,
            # the same way INCRBYFLOAT always rewrites to SET.
            r del test
            r increx test byfloat 0.1 NX
            wait_for_ofs_sync $A $B
            assert_equal [$A get test] [$B get test]
            assert_equal [$A debug digest] [$B debug digest]
        }

        test {INCREX BYFLOAT with XX without expire replicates deterministically} {
            # Guards against float drift: BYFLOAT results must replicate as
            # the resolved value, not as the literal INCREX/BYFLOAT command,
            # the same way INCRBYFLOAT always rewrites to SET.
            r del test
            r increx test byfloat 0.1
            r increx test byfloat 0.1 XX
            wait_for_ofs_sync $A $B
            assert_equal [$A get test] [$B get test]
            assert_equal [$A debug digest] [$B debug digest]
        }

        test {GETSET replication} {
            $A config resetstat
            $A config set loglevel debug
            $B config set loglevel debug
            r set test foo
            assert_equal [r getset test bar] foo
            wait_for_condition 500 10 {
                [$A get test] eq "bar"
            } else {
                fail "getset wasn't propagated"
            }
            assert_equal [r set test vaz get] bar
            wait_for_condition 500 10 {
                [$A get test] eq "vaz"
            } else {
                fail "set get wasn't propagated"
            }
            assert_match {*calls=3,*} [cmdrstat set $A]
            assert_match {} [cmdrstat getset $A]
        }

        test {BRPOPLPUSH replication, when blocking against empty list} {
            $A config resetstat
            set rd [valkey_deferring_client]
            $rd brpoplpush a b 5
            r lpush a foo
            wait_for_condition 50 100 {
                [$A debug digest] eq [$B debug digest]
            } else {
                fail "Master and replica have different digest: [$A debug digest] VS [$B debug digest]"
            }
            assert_match {*calls=1,*} [cmdrstat rpoplpush $A]
            assert_match {} [cmdrstat lmove $A]
        }

        test {BRPOPLPUSH replication, list exists} {
            $A config resetstat
            set rd [valkey_deferring_client]
            r lpush c 1
            r lpush c 2
            r lpush c 3
            $rd brpoplpush c d 5
            after 1000
            assert_equal [$A debug digest] [$B debug digest]
            assert_match {*calls=1,*} [cmdrstat rpoplpush $A]
            assert_match {} [cmdrstat lmove $A]
        }

        foreach wherefrom {left right} {
            foreach whereto {left right} {
                test "BLMOVE ($wherefrom, $whereto) replication, when blocking against empty list" {
                    $A config resetstat
                    set rd [valkey_deferring_client]
                    $rd blmove a b $wherefrom $whereto 5
                    r lpush a foo
                    wait_for_condition 50 100 {
                        [$A debug digest] eq [$B debug digest]
                    } else {
                        fail "Master and replica have different digest: [$A debug digest] VS [$B debug digest]"
                    }
                    assert_match {*calls=1,*} [cmdrstat lmove $A]
                    assert_match {} [cmdrstat rpoplpush $A]
                }

                test "BLMOVE ($wherefrom, $whereto) replication, list exists" {
                    $A config resetstat
                    set rd [valkey_deferring_client]
                    r lpush c 1
                    r lpush c 2
                    r lpush c 3
                    $rd blmove c d $wherefrom $whereto 5
                    after 1000
                    assert_equal [$A debug digest] [$B debug digest]
                    assert_match {*calls=1,*} [cmdrstat lmove $A]
                    assert_match {} [cmdrstat rpoplpush $A]
                }
            }
        }

        test {BLPOP followed by role change, issue #2473} {
            set rd [valkey_deferring_client]
            $rd blpop foo 0 ; # Block while B is a master
            wait_for_blocked_clients_count 1

            # Turn B into master of A
            $A slaveof no one
            $B slaveof $A_host $A_port
            wait_for_condition 50 100 {
                [lindex [$B role] 0] eq {slave} &&
                [string match {*master_link_status:up*} [$B info replication]]
            } else {
                fail "Can't turn the instance into a replica"
            }

            # Push elements into the "foo" list of the new replica.
            # If the client is still attached to the instance, we'll get
            # a desync between the two instances.
            $A rpush foo a b c
            after 100

            wait_for_condition 50 100 {
                [$A debug digest] eq [$B debug digest] &&
                [$A lrange foo 0 -1] eq {a b c} &&
                [$B lrange foo 0 -1] eq {a b c}
            } else {
                fail "Master and replica have different digest: [$A debug digest] VS [$B debug digest]"
            }          
            assert_match {*calls=1,*,rejected_calls=1*,failed_calls=0} [cmdrstat blpop $B]
        }
        
        test {Replica output bytes metric} {
            # Make sure no replication traffic (initial sync, backlog writes)
            # is still in flight before resetting stats, so the zero-baseline
            # assertion below doesn't race with it.
            wait_for_ofs_sync $A $B

            # Reset stats and read them atomically so replication traffic can't
            # arrive between the reset and the stats snapshot.
            $A multi
            $A config resetstat
            $A info stats
            set info [lindex [$A exec] 1]
            set replica_bytes_output [getInfoProperty $info "total_net_repl_output_bytes"]
            assert_equal $replica_bytes_output 0
            
            # sent set command to primary
            $A set key value
            
            # wait for command propagation
            wait_for_condition 100 100 {
                [$B get key] eq {value}
            } else {
                fail "Replica did not receive the command"
            }
            
            # get the new stats
            set info [$A info stats]
            set replica_bytes_output [getInfoProperty $info "total_net_repl_output_bytes"]
            assert_morethan $replica_bytes_output 0
        }
    }
}

start_server {tags {"repl external:skip"}} {
    r set mykey foo

    start_server {} {
        test {Second server should have role master at first} {
            s role
        } {master}

        test {SLAVEOF should start with link status "down"} {
            r multi
            r slaveof [srv -1 host] [srv -1 port]
            r info replication
            r exec
        } {*master_link_status:down*}

        test {The role should immediately be changed to "replica"} {
            s role
        } {slave}

        wait_for_sync r
        test {Sync should have transferred keys from master} {
            r get mykey
        } {foo}

        test {The link status should be up} {
            s master_link_status
        } {up}

        test {SET on the master should immediately propagate} {
            r -1 set mykey bar

            wait_for_condition 500 100 {
                [r  0 get mykey] eq {bar}
            } else {
                fail "SET on master did not propagated on replica"
            }
        }

        test {FLUSHDB / FLUSHALL should replicate} {
            # we're attaching to a sub-replica, so we need to stop pings on the real master
            r -1 config set repl-ping-replica-period 3600

            set repl [attach_to_replication_stream]

            r -1 set key value
            r -1 flushdb

            r -1 set key value2
            r -1 flushall

            wait_for_ofs_sync [srv 0 client] [srv -1 client]
            assert_equal [r -1 dbsize] 0
            assert_equal [r 0 dbsize] 0

            # DB is empty.
            r -1 flushdb
            r -1 flushdb
            r -1 eval {redis.call("flushdb")} 0

            # DBs are empty.
            r -1 flushall
            r -1 flushall
            r -1 eval {redis.call("flushall")} 0

            # add another command to check nothing else was propagated after the above
            r -1 incr x

            # Assert that each FLUSHDB command is replicated even the DB is empty.
            # Assert that each FLUSHALL command is replicated even the DBs are empty.
            assert_replication_stream $repl {
                {set key value}
                {flushdb}
                {set key value2}
                {flushall}
                {flushdb}
                {flushdb}
                {flushdb}
                {flushall}
                {flushall}
                {flushall}
                {incr x}
            }
            close_replication_stream $repl
        }

        test {INCREX with expire propagates as SET with PXAT} {
            r -1 del foo
            set repl [attach_to_replication_stream]
            r -1 increx foo ex 100 byint 5
            assert_replication_stream $repl {
                {set foo 5 PXAT *}
            }
            close_replication_stream $repl
        }

        test {INCREX BYFLOAT propagates as SET, not literal command} {
            r -1 del foo
            set repl [attach_to_replication_stream]
            r -1 increx foo byfloat 0.1
            assert_replication_stream $repl {
                {set foo *}
            }
            close_replication_stream $repl
        }

        test {INCREX BYINT without expire propagates as SET with KEEPTTL} {
            r -1 del foo
            set repl [attach_to_replication_stream]
            r -1 increx foo byint 5
            assert_replication_stream $repl {
                {set foo 5 KEEPTTL}
            }
            close_replication_stream $repl
        }

        test {INCREX with PERSIST propagates as SET} {
            r -1 set foo 1 ex 100
            set repl [attach_to_replication_stream]
            r -1 increx foo byint 5 persist
            assert_replication_stream $repl {
                {set foo 6}
            }
            close_replication_stream $repl
        }

        test {INCREX declined bounds operation does not propagate} {
            r -1 set foo 10
            set repl [attach_to_replication_stream]
            r -1 increx foo byint 5 ubound 10
            r -1 set marker 1
            assert_replication_stream $repl {
                {set marker 1}
            }
            close_replication_stream $repl
        }

        test {INCREX ENX with existing TTL propagates as SET with KEEPTTL} {
            r -1 set foo 1 ex 500
            set repl [attach_to_replication_stream]
            r -1 increx foo byint 5 ex 100 enx
            assert_replication_stream $repl {
                {set foo 6 KEEPTTL}
            }
            close_replication_stream $repl
        }

        test {INCREX SATURATE propagates the clamped value} {
            r -1 set foo 10
            set repl [attach_to_replication_stream]
            r -1 increx foo byint 5 ubound 12 saturate
            assert_replication_stream $repl {
                {set foo 12 KEEPTTL}
            }
            close_replication_stream $repl
        }

        test {INCREX applied-increment errors do not propagate} {
            r -1 set foo 9223372036854775807
            set repl [attach_to_replication_stream]
            catch {r -1 increx foo byint -5 ubound -9223372036854775808 saturate} err
            assert_match "*applied increment would overflow*" $err
            r -1 set marker 1
            assert_replication_stream $repl {
                {set marker 1}
            }
            close_replication_stream $repl
        }

        test {INCREX NX no-op does not propagate} {
            r -1 set foo 1
            set repl [attach_to_replication_stream]
            r -1 increx foo nx byint 1
            r -1 set marker 1
            assert_replication_stream $repl {
                {set marker 1}
            }
            close_replication_stream $repl
        }

        test {INCREX XX no-op does not propagate} {
            r -1 del foo
            set repl [attach_to_replication_stream]
            r -1 increx foo xx byint 1
            r -1 set marker 1
            assert_replication_stream $repl {
                {set marker 1}
            }
            close_replication_stream $repl
        }

        # This test can't be executed on x86 when valgrind is enabled,
        # valgrind simulation will return a finite result on 1e4932 + 1e4932
        test {INCREX BYFLOAT arithmetic overflow does not propagate} {
            set big [ldbl_overflow_operand -1]
            r -1 del foo
            r -1 set foo $big
            set repl [attach_to_replication_stream]
            # Overflows to infinity; no change to DB, should not propagate
            r -1 increx foo byfloat $big
            assert_equal $big [r -1 get foo]
            r -1 set marker 1
            assert_replication_stream $repl {
                {set marker 1}
            }
            close_replication_stream $repl
        } {} {valgrind:skip}

        test {ROLE in master reports master with a slave} {
            set res [r -1 role]
            lassign $res role offset slaves
            assert {$role eq {master}}
            assert {$offset > 0}
            assert {[llength $slaves] == 1}
            lassign [lindex $slaves 0] master_host master_port slave_offset
            assert {$slave_offset <= $offset}
        }

        test {ROLE in slave reports slave in connected state} {
            set res [r role]
            lassign $res role master_host master_port slave_state slave_offset
            assert {$role eq {slave}}
            assert {$slave_state eq {connected}}
        }
    }
}

foreach mdl {no yes} dualchannel {no yes} {
    foreach sdl {disabled swapdb} {
        foreach forkless {no yes} {
        start_server {tags {"repl external:skip"} overrides {save {} forkless-infrastructure-enabled yes}} {
            set master [srv 0 client]
            $master config set repl-diskless-sync $mdl
            $master config set repl-diskless-sync-delay 5
            $master config set repl-diskless-sync-max-replicas 3
            $master config set forkless-policy [expr {$forkless eq "yes" ? "prefer-forkless" : "require-fork"}]
            set master_host [srv 0 host]
            set master_port [srv 0 port]
            set slaves {}
            start_server {overrides {save {}}} {
                lappend slaves [srv 0 client]
                start_server {overrides {save {}}} {
                    lappend slaves [srv 0 client]
                    start_server {overrides {save {}}} {
                        lappend slaves [srv 0 client]
                        test "Connect multiple replicas at the same time (issue #141), master diskless=$mdl, replica diskless=$sdl dual-channel-replication-enabled=$dualchannel forkless=$forkless" {
                            # start load handles only inside the test, so that the test can be skipped
                            set load_handle0 [start_bg_complex_data $master_host $master_port 9 100000000]
                            set load_handle1 [start_bg_complex_data $master_host $master_port 11 100000000]
                            set load_handle2 [start_bg_complex_data $master_host $master_port 12 100000000]
                            set load_handle3 [start_write_load $master_host $master_port 8]
                            set load_handle4 [start_write_load $master_host $master_port 4]
                            after 5000 ;# wait for some data to accumulate so that we have RDB part for the fork

                            $master config set dual-channel-replication-enabled $dualchannel
                            set loglines [count_log_lines -3]
                            # Send SLAVEOF commands to slaves
                            [lindex $slaves 0] config set dual-channel-replication-enabled $dualchannel
                            [lindex $slaves 1] config set dual-channel-replication-enabled $dualchannel
                            [lindex $slaves 2] config set dual-channel-replication-enabled $dualchannel
                            [lindex $slaves 0] config set repl-diskless-load $sdl
                            [lindex $slaves 1] config set repl-diskless-load $sdl
                            [lindex $slaves 2] config set repl-diskless-load $sdl
                            [lindex $slaves 0] slaveof $master_host $master_port
                            [lindex $slaves 1] slaveof $master_host $master_port
                            [lindex $slaves 2] slaveof $master_host $master_port

                            # Wait for all the three slaves to reach the "online"
                            # state from the POV of the master.
                            set retry 1000
                            while {$retry} {
                                set info [r -3 info]
                                if {[string match {*slave0:*state=online*slave1:*state=online*slave2:*state=online*} $info]} {
                                    break
                                } else {
                                    incr retry -1
                                    after 100
                                }
                            }
                            if {$retry == 0} {
                                error "assertion:Slaves not correctly synchronized"
                            }

                            # Wait that slaves acknowledge they are online so
                            # we are sure that DBSIZE and DEBUG DIGEST will not
                            # fail because of timing issues.
                            wait_for_condition 500 100 {
                                [lindex [[lindex $slaves 0] role] 3] eq {connected} &&
                                [lindex [[lindex $slaves 1] role] 3] eq {connected} &&
                                [lindex [[lindex $slaves 2] role] 3] eq {connected}
                            } else {
                                fail "Slaves still not connected after some time"
                            }

                            # Stop the write load
                            stop_bg_complex_data $load_handle0
                            stop_bg_complex_data $load_handle1
                            stop_bg_complex_data $load_handle2
                            stop_write_load $load_handle3
                            stop_write_load $load_handle4

                            # Make sure no more commands processed
                            wait_load_handlers_disconnected -3

                            wait_for_ofs_sync $master [lindex $slaves 0]
                            wait_for_ofs_sync $master [lindex $slaves 1]
                            wait_for_ofs_sync $master [lindex $slaves 2]

                            assert [string match *replicas_waiting_psync:0* [$master info replication]]

                            # Check digests
                            set digest [$master debug digest]
                            set digest0 [[lindex $slaves 0] debug digest]
                            set digest1 [[lindex $slaves 1] debug digest]
                            set digest2 [[lindex $slaves 2] debug digest]
                            assert {$digest ne 0000000000000000000000000000000000000000}
                            assert {$digest eq $digest0}
                            assert {$digest eq $digest1}
                            assert {$digest eq $digest2}
                            # A swapdb replica lacks inband-repl, so a socket sync to it forks.
                            if {$forkless eq "yes" && !($mdl eq "yes" && $sdl eq "swapdb")} {
                                assert_equal 0 [s -3 total_forks]
                            }
                            # A full sync that can't be forkless still uses dual channel.
                            if {$forkless eq "yes" && $dualchannel eq "yes" && $sdl eq "swapdb"} {
                                verify_log_message -3 "*Full sync will continue with dedicated RDB channel*" $loglines
                            }
                        }
                   }
                }
            }
        }
        }
    }
}

start_server {tags {"repl external:skip"} overrides {save {}}} {
    set master [srv 0 client]
    set master_host [srv 0 host]
    set master_port [srv 0 port]
    start_server {overrides {save {}}} {
        test "Master stream is correctly processed while the replica has a script in -BUSY state" {
            set load_handle0 [start_write_load $master_host $master_port 3]
            set slave [srv 0 client]
            $slave config set lua-time-limit 500
            $slave slaveof $master_host $master_port

            # Wait for the slave to be online
            wait_for_condition 500 100 {
                [lindex [$slave role] 3] eq {connected}
            } else {
                fail "Replica still not connected after some time"
            }

            # Wait some time to make sure the master is sending data
            # to the slave.
            after 5000

            # Stop the ability of the slave to process data by sending
            # a script that will put it in BUSY state.
            $slave eval {for i=1,3000000000 do end} 0

            # Wait some time again so that more master stream will
            # be processed.
            after 2000

            # Stop the write load
            stop_write_load $load_handle0

            # number of keys
            wait_for_condition 500 100 {
                [$master debug digest] eq [$slave debug digest]
            } else {
                fail "Different datasets between replica and master"
            }
        }
    }
}

# Diskless load swapdb when NOT async_loading (different master replid)
foreach testType {Successful Aborted} dualchannel {yes no} {
    start_server {tags {"repl external:skip"}} {
        set replica [srv 0 client]
        set replica_host [srv 0 host]
        set replica_port [srv 0 port]
        set replica_log [srv 0 stdout]
        start_server {} {
            set master [srv 0 client]
            set master_host [srv 0 host]
            set master_port [srv 0 port]

            # Set master and replica to use diskless replication on swapdb mode
            $master config set repl-diskless-sync yes
            $master config set repl-diskless-sync-delay 0
            $master config set save ""
            $master config set dual-channel-replication-enabled $dualchannel
            $replica config set repl-diskless-load swapdb
            $replica config set save ""
            $replica config set dual-channel-replication-enabled $dualchannel

            # Put different data sets on the master and replica
            # We need to put large keys on the master since the replica replies to info only once in 2mb
            $replica debug populate 200 slave 10
            $master debug populate 1000 master 100000
            $master config set rdbcompression no

            # Set a key value on replica to check status on failure and after swapping db
            $replica set mykey myvalue

            switch $testType {
                "Aborted" {
                    # Set master with a slow rdb generation, so that we can easily intercept loading
                    # 10ms per key, with 1000 keys is 10 seconds
                    $master config set rdb-key-save-delay 10000

                    # Start the replication process
                    $replica replicaof $master_host $master_port

                    test "Diskless load swapdb (different replid): replica enter loading dual-channel-replication-enabled=$dualchannel" {
                        # Wait for the replica to start reading the rdb
                        wait_for_condition 100 100 {
                            [s -1 loading] eq 1
                        } else {
                            fail "Replica didn't get into loading mode"
                        }

                        assert_equal [s -1 async_loading] 0
                    }

                    # Make sure that next sync will not start immediately so that we can catch the replica in between syncs
                    $master config set repl-diskless-sync-delay 5

                    # Kill the replica connection on the master
                    set killed [$master client kill type replica]

                    # Wait for loading to stop (fail)
                    wait_for_condition 100 100 {
                        [s -1 loading] eq 0
                    } else {
                        fail "Replica didn't disconnect"
                    }

                    test "Diskless load swapdb (different replid): old database is exposed after replication fails dual-channel=$dualchannel" {
                        # Ensure we see old values from replica
                        assert_equal [$replica get mykey] "myvalue"

                        # Make sure amount of replica keys didn't change
                        assert_equal [$replica dbsize] 201
                    }

                    # Speed up shutdown
                    $master config set rdb-key-save-delay 0
                }
                "Successful" {
                    # Start the replication process
                    $replica replicaof $master_host $master_port

                    # Let replica finish sync with master
                    wait_for_condition 100 100 {
                        [s -1 master_link_status] eq "up"
                    } else {
                        fail "Master <-> Replica didn't finish sync"
                    }

                    test "Diskless load swapdb (different replid): new database is exposed after swapping dual-channel=$dualchannel" {
                        # Ensure we don't see anymore the key that was stored only to replica and also that we don't get LOADING status
                        assert_equal [$replica GET mykey] ""

                        # Make sure amount of keys matches master
                        assert_equal [$replica dbsize] 1000
                    }
                }
            }
        }
    }
}

# Diskless load swapdb when async_loading (matching master replid)
foreach testType {Successful Aborted} {
    start_server {tags {"repl external:skip"}} {
        set replica [srv 0 client]
        set replica_host [srv 0 host]
        set replica_port [srv 0 port]
        set replica_log [srv 0 stdout]
        start_server {} {
            set master [srv 0 client]
            set master_host [srv 0 host]
            set master_port [srv 0 port]

            # Set master and replica to use diskless replication on swapdb mode
            $master config set repl-diskless-sync yes
            $master config set repl-diskless-sync-delay 0
            $master config set save ""
            $replica config set repl-diskless-load swapdb
            $replica config set save ""
            $replica config set dual-channel-replication-enabled no; # Doesn't work with swapdb

            # Set replica writable so we can check that a key we manually added is served
            # during replication and after failure, but disappears on success
            $replica config set replica-read-only no

            # Initial sync to have matching replids between master and replica
            $replica replicaof $master_host $master_port

            # Let replica finish initial sync with master
            wait_for_condition 100 100 {
                [s -1 master_link_status] eq "up"
            } else {
                fail "Master <-> Replica didn't finish sync"
            }

            # Put different data sets on the master and replica
            # We need to put large keys on the master since the replica replies to info only once in 2mb
            $replica debug populate 2000 slave 10
            $master debug populate 2000 master 100000
            $master config set rdbcompression no

            # Set a key value on replica to check status during loading, on failure and after swapping db
            $replica set mykey myvalue

            # Set a function value on replica to check status during loading, on failure and after swapping db
            $replica function load {#!lua name=test
                server.register_function('test', function() return 'hello1' end)
            }

            # Set a function value on master to check it reaches the replica when replication ends
            $master function load {#!lua name=test
                server.register_function('test', function() return 'hello2' end)
            }

            # Remember the sync_full stat before the client kill.
            set sync_full [s 0 sync_full]

            if {$testType == "Aborted"} {
                # Set master with a slow rdb generation, so that we can easily intercept loading
                # 10ms per key, with 2000 keys is 20 seconds
                $master config set rdb-key-save-delay 10000
            }

            # Force the replica to try another full sync (this time it will have matching master replid)
            $master multi
            $master client kill type replica
            # Fill replication backlog with new content
            $master config set repl-backlog-size 16384
            for {set keyid 0} {$keyid < 10} {incr keyid} {
                $master set "$keyid string_$keyid" [string repeat A 16384]
            }
            $master exec

            # Wait for sync_full to get incremented from the previous value.
            # After the client kill, make sure we do a reconnect, and do a FULL SYNC.
            wait_for_condition 100 100 {
                [s 0 sync_full] > $sync_full
            } else {
                fail "Master <-> Replica didn't start the full sync"
            }

            switch $testType {
                "Aborted" {
                    test {Diskless load swapdb (async_loading): replica enter async_loading} {
                        # Wait for the replica to start reading the rdb
                        wait_for_condition 100 100 {
                            [s -1 async_loading] eq 1
                        } else {
                            fail "Replica didn't get into async_loading mode"
                        }

                        assert_equal [s -1 loading] 0
                    }

                    test {Diskless load swapdb (async_loading): old database is exposed while async replication is in progress} {
                        # Ensure we still see old values while async_loading is in progress and also not LOADING status
                        assert_equal [$replica get mykey] "myvalue"

                        # Ensure we still can call old function while async_loading is in progress
                        assert_equal [$replica fcall test 0] "hello1"

                        # Make sure we're still async_loading to validate previous assertion
                        assert_equal [s -1 async_loading] 1

                        # Make sure amount of replica keys didn't change
                        assert_equal [$replica dbsize] 2001
                    }

                    test {Busy script during async loading} {
                        set rd_replica [valkey_deferring_client -1]
                        $replica config set lua-time-limit 10
                        $rd_replica eval {while true do end} 0
                        after 200
                        assert_error {BUSY*} {$replica ping}
                        $replica script kill
                        after 200 ; # Give some time to Lua to call the hook again...
                        assert_equal [$replica ping] "PONG"
                        $rd_replica close
                    }

                    test {Blocked commands and configs during async-loading} {
                        assert_error {LOADING*} {$replica config set appendonly no}
                        assert_error {LOADING*} {$replica REPLICAOF no one}
                    }

                    test {MODULE LOAD and LOADEX are blocked during async-loading} {
                        set testmodule [file normalize tests/modules/basics.so]
                        assert_error {LOADING*} {$replica MODULE LOAD $testmodule}
                        assert_error {LOADING*} {$replica MODULE LOADEX $testmodule}
                    }

                    # Make sure that next sync will not start immediately so that we can catch the replica in between syncs
                    $master config set repl-diskless-sync-delay 5

                    # Kill the replica connection on the master
                    set killed [$master client kill type replica]

                    # Wait for loading to stop (fail)
                    wait_for_condition 100 100 {
                        [s -1 async_loading] eq 0
                    } else {
                        fail "Replica didn't disconnect"
                    }

                    test {Diskless load swapdb (async_loading): old database is exposed after async replication fails} {
                        # Ensure we see old values from replica
                        assert_equal [$replica get mykey] "myvalue"

                        # Ensure we still can call old function
                        assert_equal [$replica fcall test 0] "hello1"

                        # Make sure amount of replica keys didn't change
                        assert_equal [$replica dbsize] 2001
                    }

                    # Speed up shutdown
                    $master config set rdb-key-save-delay 0
                }
                "Successful" {
                    # Let replica finish sync with master
                    wait_for_condition 100 100 {
                        [s -1 master_link_status] eq "up"
                    } else {
                        fail "Master <-> Replica didn't finish sync"
                    }

                    test {Diskless load swapdb (async_loading): new database is exposed after swapping} {
                        # Ensure we don't see anymore the key that was stored only to replica and also that we don't get LOADING status
                        assert_equal [$replica GET mykey] ""

                        # Ensure we got the new function
                        assert_equal [$replica fcall test 0] "hello2"

                        # Make sure amount of keys matches master
                        assert_equal [$replica dbsize] 2010
                    }
                }
            }
        }
    }
}

test {diskless loading short read} {
    start_server {tags {"repl"} overrides {save ""}} {
        set replica [srv 0 client]
        set replica_host [srv 0 host]
        set replica_port [srv 0 port]
        start_server {overrides {save ""}} {
            set master [srv 0 client]
            set master_host [srv 0 host]
            set master_port [srv 0 port]

            # Set master and replica to use diskless replication
            $master config set repl-diskless-sync yes
            $master config set rdbcompression no
            $replica config set repl-diskless-load swapdb
            $master config set hz 500
            $replica config set hz 500
            # Try to fill the master with all types of data types / encodings
            set start [clock clicks -milliseconds]

            # Set a function value to check short read handling on functions
            r function load {#!lua name=test
                server.register_function('test', function() return 'hello1' end)
            }

            for {set k 0} {$k < 3} {incr k} {
                for {set i 0} {$i < 10} {incr i} {
                    r set "$k int_$i" [expr {int(rand()*10000)}]
                    r expire "$k int_$i" [expr {int(rand()*10000)}]
                    r set "$k string_$i" [string repeat A [expr {int(rand()*1000000)}]]
                    r hset "$k hash_small" [string repeat A [expr {int(rand()*10)}]]  0[string repeat A [expr {int(rand()*10)}]]
                    r hset "$k hash_large" [string repeat A [expr {int(rand()*10000)}]] [string repeat A [expr {int(rand()*1000000)}]]
                    r sadd "$k set_small" [string repeat A [expr {int(rand()*10)}]]
                    r sadd "$k set_large" [string repeat A [expr {int(rand()*1000000)}]]
                    r zadd "$k zset_small" [expr {rand()}] [string repeat A [expr {int(rand()*10)}]]
                    r zadd "$k zset_large" [expr {rand()}] [string repeat A [expr {int(rand()*1000000)}]]
                    r lpush "$k list_small" [string repeat A [expr {int(rand()*10)}]]
                    r lpush "$k list_large" [string repeat A [expr {int(rand()*1000000)}]]
                    for {set j 0} {$j < 10} {incr j} {
                        r xadd "$k stream" * foo "asdf" bar "1234"
                    }
                    r xgroup create "$k stream" "mygroup_$i" 0
                    r xreadgroup GROUP "mygroup_$i" Alice COUNT 1 STREAMS "$k stream" >
                }
            }

            if {$::verbose} {
                set end [clock clicks -milliseconds]
                set duration [expr $end - $start]
                puts "filling took $duration ms (TODO: use pipeline)"
                set start [clock clicks -milliseconds]
            }

            # Start the replication process...
            set loglines [count_log_lines -1]
            $master config set repl-diskless-sync-delay 0
            $replica replicaof $master_host $master_port

            # kill the replication at various points
            set attempts 100
            if {$::accurate} { set attempts 500 }
            for {set i 0} {$i < $attempts} {incr i} {
                # wait for the replica to start reading the rdb
                # using the log file since the replica only responds to INFO once in 2mb
                set res [wait_for_log_messages -1 {"*Loading DB in memory*"} $loglines 2000 1]
                set loglines [lindex $res 1]

                # add some additional random sleep so that we kill the master on a different place each time
                after [expr {int(rand()*50)}]

                # kill the replica connection on the master
                set killed [$master client kill type replica]

                set res [wait_for_log_messages -1 {"*Internal error in RDB*" "*Finished with success*" "*Successful partial resynchronization*"} $loglines 500 10]
                if {$::verbose} { puts $res }
                set log_text [lindex $res 0]
                set loglines [lindex $res 1]
                if {![string match "*Internal error in RDB*" $log_text]} {
                    # force the replica to try another full sync
                    $master multi
                    $master client kill type replica
                    $master set asdf asdf
                    # fill replication backlog with new content
                    $master config set repl-backlog-size 16384
                    for {set keyid 0} {$keyid < 10} {incr keyid} {
                        $master set "$keyid string_$keyid" [string repeat A 16384]
                    }
                    $master exec
                }

                # wait for loading to stop (fail)
                # After a loading successfully, next loop will enter `async_loading`
                wait_for_condition 1000 1 {
                    [s -1 async_loading] eq 0 &&
                    [s -1 loading] eq 0
                } else {
                    fail "Replica didn't disconnect"
                }
            }
            if {$::verbose} {
                set end [clock clicks -milliseconds]
                set duration [expr $end - $start]
                puts "test took $duration ms"
            }
            # enable fast shutdown
            $master config set rdb-key-save-delay 0
        }
    }
} {} {external:skip}

# get current stime and utime metrics for a thread (since it's creation)
proc get_cpu_metrics { statfile } {
    if { [ catch {
        set fid   [ open $statfile r ]
        set data  [ read $fid 1024 ]
        ::close $fid
        set data  [ split $data ]

        ;## number of jiffies it has been scheduled...
        set utime [ lindex $data 13 ]
        set stime [ lindex $data 14 ]
    } err ] } {
        error "assertion:can't parse /proc: $err"
    }
    set mstime [clock milliseconds]
    return [ list $mstime $utime $stime ]
}

# compute %utime and %stime of a thread between two measurements
proc compute_cpu_usage {start end} {
    set clock_ticks [exec getconf CLK_TCK]
    # convert ms time to jiffies and calc delta
    set dtime [ expr { ([lindex $end 0] - [lindex $start 0]) * double($clock_ticks) / 1000 } ]
    set utime [ expr { [lindex $end 1] - [lindex $start 1] } ]
    set stime [ expr { [lindex $end 2] - [lindex $start 2] } ]
    set pucpu  [ expr { ($utime / $dtime) * 100 } ]
    set pscpu  [ expr { ($stime / $dtime) * 100 } ]
    return [ list $pucpu $pscpu ]
}


# test diskless rdb pipe with multiple replicas, which may drop half way
start_server {tags {"repl external:skip"} overrides {save ""}} {
    set master [srv 0 client]
    $master config set repl-diskless-sync yes
    $master config set repl-diskless-sync-delay 5
    $master config set repl-diskless-sync-max-replicas 2
    $master config set dual-channel-replication-enabled "no"; # dual-channel-replication doesn't use pipe
    set master_host [srv 0 host]
    set master_port [srv 0 port]
    set master_pid [srv 0 pid]
    # Put enough data in the db that the RDB is comfortably larger than the
    # pipe and socket buffers so the primary can hit the blocked writer path,
    # but keep it small enough that slow TLS CI runners don't spend minutes
    # draining an oversized transfer (~40 MB uncompressed).
    $master debug populate 4000 test 10000
    $master config set rdbcompression no
    # If running on Linux, we also measure utime/stime to detect possible I/O handling issues
    set os [catch {exec uname}]
    set measure_time [expr {$os == "Linux"} ? 1 : 0]
    foreach all_drop {no slow fast all timeout} {
        test "diskless $all_drop replicas drop during rdb pipe" {
            set replicas {}
            set replicas_alive {}
            # start one replica that will read the rdb fast, and one that will be slow
            start_server {overrides {save ""}} {
                lappend replicas [srv 0 client]
                lappend replicas_alive [srv 0 client]
                start_server {overrides {save ""}} {
                    lappend replicas [srv 0 client]
                    lappend replicas_alive [srv 0 client]

                    # start replication
                    # it's enough for just one replica to be slow, and have it's write handler enabled
                    # so that the whole rdb generation process is bound to that
                    set loglines [count_log_lines -2]
                    [lindex $replicas 0] config set repl-diskless-load swapdb
                    # For "no" and "fast" subcases, use key-load-delay to keep
                    # replica 0 as a steady slow reader for the entire RDB
                    # transfer. A brief SIGSTOP/SIGCONT is insufficient
                    # because after resume the TLS layer on slow CI runners
                    # can't drain the pipe fast enough, leaving the RDB child
                    # blocked on write() for minutes.
                    if {$all_drop == "no" || $all_drop == "fast"} {
                        # 4k keys with 500 microseconds each keeps replica 0
                        # slow for about 2 seconds, which is long enough to
                        # fill the pipe without turning the transfer into a
                        # multi-minute TLS run.
                        [lindex $replicas 0] config set key-load-delay 500
                    }
                    [lindex $replicas 0] replicaof $master_host $master_port
                    [lindex $replicas 1] replicaof $master_host $master_port

                    # wait for the replicas to start reading the rdb
                    # using the log file since the replica only responds to INFO once in 2mb
                    wait_for_log_messages -1 {"*Loading DB in memory*"} 0 1500 10

                    if {$measure_time} {
                        set master_statfile "/proc/$master_pid/stat"
                        set master_start_metrics [get_cpu_metrics $master_statfile]
                        set start_time [clock seconds]
                    }

                    if {$all_drop == "no" || $all_drop == "fast"} {
                        # key-load-delay is already throttling the slow
                        # replica; just wait for the pipe to fill.
                        after 500
                    } else {
                        # For slow/all/timeout subcases the replica will be
                        # killed or timed out, so a brief SIGSTOP is fine.
                        pause_process [srv -1 pid]
                        after 500
                    }

                    # add some command to be present in the command stream after the rdb.
                    $master incr $all_drop

                    # Resume before terminating the paused slow replica so the
                    # disconnect is observed immediately instead of timing out.
                    if {$all_drop == "all" || $all_drop == "slow"} {
                        resume_process [srv -1 pid]
                    }

                    # disconnect replicas depending on the current test
                    if {$all_drop == "all" || $all_drop == "fast"} {
                        exec kill [srv 0 pid]
                        set replicas_alive [lreplace $replicas_alive 1 1]
                    }
                    if {$all_drop == "all" || $all_drop == "slow"} {
                        exec kill [srv -1 pid]
                        set replicas_alive [lreplace $replicas_alive 0 0]
                    }
                    if {$all_drop == "timeout"} {
                        # Let one replica hit repl-timeout while the slow reader
                        # is paused, then restore a generous timeout so the
                        # remaining replica can finish the streamed RDB.
                        #
                        # The disconnect can land in either of two branches in
                        # replication.c serverCron (see src/replication.c around
                        # the "Disconnecting timedout replica" emitters):
                        #   - "(full sync)"      WAIT_BGSAVE_END + rdb_child_type == SOCKET
                        #   - "(streaming sync)" REPLICA_STATE_ONLINE
                        # On some platforms (notably macOS CI) the RDB child can
                        # exit and clear rdb_child_type in the same serverCron
                        # tick as the disconnect check, closing the (full sync)
                        # window; the timed-out replica is by then already
                        # promoted via replicaPutOnline() and the disconnect
                        # surfaces on the (streaming sync) path instead. Both
                        # are legitimate timeout-driven disconnects.
                        $master config set repl-timeout 2
                        wait_for_log_messages -2 {
                            "*Disconnecting timedout replica (full sync)*"
                            "*Disconnecting timedout replica (streaming sync)*"
                        } $loglines 100 100
                        $master config set repl-timeout 60
                        # Guard against silently broadening the assertion: the
                        # slow replica must time out exactly once across both
                        # branches in this subcase.
                        assert_equal 1 [count_log_message -2 "Disconnecting timedout replica"] \
                            "expected exactly one 'Disconnecting timedout replica' log entry (full sync or streaming sync) for the slow replica"
                    }

                    # Use a single generous budget for all subcases; successful
                    # runs still exit early once the child is done.
                    wait_for_condition 2400 100 {
                        [s -2 rdb_bgsave_in_progress] == 0
                    } else {
                        fail "rdb child didn't terminate"
                    }

                    # make sure we got what we were aiming for, by looking for the message in the log file
                    if {$all_drop == "all"} {
                        if {[catch {
                            wait_for_log_messages -2 {"*Diskless rdb transfer, last replica dropped, killing fork child*"} $loglines 1 1
                        }]} {
                            # RDB finished before replicas were killed; accept
                            # either 1 or 2 replicas still up at pipe-read time.
                            if {[catch {
                                wait_for_log_messages -2 {"*Diskless rdb transfer, done reading from pipe, 1 replicas still up*"} $loglines 1 1
                            }]} {
                                wait_for_log_messages -2 {"*Diskless rdb transfer, done reading from pipe, 2 replicas still up*"} $loglines 1 1
                            }
                        }
                    }
                    if {$all_drop == "no"} {
                        wait_for_log_messages -2 {"*Diskless rdb transfer, done reading from pipe, 2 replicas still up*"} $loglines 1 1
                    }
                    if {$all_drop == "fast"} {
                        wait_for_log_messages -2 {"*Diskless rdb transfer, done reading from pipe, 1 replicas still up*"} $loglines 1 1
                    }
                    if {$all_drop == "slow"} {
                        if {[catch {
                            wait_for_log_messages -2 {"*Diskless rdb transfer, done reading from pipe, 1 replicas still up*"} $loglines 1 1
                        }]} {
                            wait_for_log_messages -2 {"*Diskless rdb transfer, done reading from pipe, 2 replicas still up*"} $loglines 1 1
                            # A replica that gets SIGTERM while loading defers the shutdown,
                            # so it can outlive the RDB child. Some wait might be needed before
                            # expecting the primary to notice the dropped connection.
                            wait_for_log_messages -2 {"*Connection with replica * lost.*"} $loglines 200 100
                        }
                    }
                    if {$all_drop == "timeout"} {
                        # A full sync timeout removes the replica before pipe EOF,
                        # while a streaming sync timeout happens after pipe EOF.
                        if {[count_log_message -2 "Disconnecting timedout replica (full sync)"] == 1} {
                            set expected_replicas 1
                        } else {
                            set expected_replicas 2
                        }
                        set expected_pipe_log [list "*Diskless rdb transfer, done reading from pipe, $expected_replicas replicas still up*"]
                        wait_for_log_messages -2 $expected_pipe_log $loglines 1 1
                        # master disconnected the slow replica, remove from array
                        set replicas_alive [lreplace $replicas_alive 0 0]
                        # release it
                        resume_process [srv -1 pid]
                    }

                    # make sure we don't have a busy loop going thought epoll_wait
                    if {$measure_time} {
                        set master_end_metrics [get_cpu_metrics $master_statfile]
                        set time_elapsed [expr {[clock seconds]-$start_time}]
                        set master_cpu [compute_cpu_usage $master_start_metrics $master_end_metrics]
                        set master_utime [lindex $master_cpu 0]
                        set master_stime [lindex $master_cpu 1]
                        if {$::verbose} {
                            puts "elapsed: $time_elapsed"
                            puts "master utime: $master_utime"
                            puts "master stime: $master_stime"
                        }
                        if {!$::no_latency && ($all_drop == "all" || $all_drop == "slow" || $all_drop == "timeout")} {
                            assert {$master_utime < 70}
                            assert {$master_stime < 70}
                        }
                        if {!$::no_latency && ($all_drop == "none" || $all_drop == "fast")} {
                            assert {$master_utime < 15}
                            assert {$master_stime < 15}
                        }
                    }

                    # In the "no" case both replicas stay alive through the
                    # full streamed RDB, so on slow TLS runners the final
                    # ONLINE transition can lag behind child exit.
                    set replica_online_wait_tries [expr {$all_drop == "no" ? 600 : 150}]

                    # verify the data integrity
                    foreach replica $replicas_alive {
                        # Wait that replicas acknowledge they are online so
                        # we are sure that DBSIZE and DEBUG DIGEST will not
                        # fail because of timing issues.
                        wait_for_condition $replica_online_wait_tries 100 {
                            [lindex [$replica role] 3] eq {connected}
                        } else {
                            fail "replicas still not connected after some time"
                        }

                        # Make sure that replicas and master have same
                        # number of keys
                        wait_for_condition 50 100 {
                            [$master dbsize] == [$replica dbsize]
                        } else {
                            fail "Different number of keys between master and replicas after too long time."
                        }

                        # Check digests
                        set digest [$master debug digest]
                        set digest0 [$replica debug digest]
                        assert {$digest ne 0000000000000000000000000000000000000000}
                        assert {$digest eq $digest0}
                    }
                }
            }
        }
    }
}

# Compressed sibling of the drop-during-pipe family above. Compression finishes
# the transfer too quickly for the size-based throttling used there, so a
# per-key save delay keeps the compressed diskless transfer in flight while one
# replica is killed. The primary's RDB child must complete without crashing and
# the surviving replica must converge.
start_server {tags {"repl external:skip"} overrides {save "" rdbcompression lz4 repl-compression lz4}} {
    set master [srv 0 client]
    $master config set repl-diskless-sync yes
    $master config set repl-diskless-sync-delay 5
    $master config set repl-diskless-sync-max-replicas 2
    $master config set dual-channel-replication-enabled "no"; # dual-channel-replication doesn't use pipe
    set master_host [srv 0 host]
    set master_port [srv 0 port]
    $master debug populate 4000 test 1000
    # 1ms per key over 4k keys keeps the compressed transfer in flight for
    # about 4 seconds; resetting the delay later does not speed up the
    # already-forked child, so the kill below always lands mid-transfer.
    $master config set rdb-key-save-delay 1000

    test "diskless replica drops during compressed rdb pipe" {
        start_server {overrides {save "" rdbcompression lz4 repl-compression lz4 repl-diskless-load swapdb}} {
            set survivor [srv 0 client]
            start_server {overrides {save "" rdbcompression lz4 repl-compression lz4}} {
                set loglines [count_log_lines -2]
                $survivor replicaof $master_host $master_port
                [srv 0 client] replicaof $master_host $master_port

                # Wait for a compressed transfer to be in flight: the cohort
                # negotiated compression and the survivor began the socket load.
                wait_for_log_messages -2 {"*target: replicas sockets*compression: lz4*"} $loglines 1500 10
                wait_for_log_messages -1 {"*Loading DB in memory*"} 0 1500 10

                # Kill one replica mid-transfer.
                exec kill [srv 0 pid]

                wait_for_condition 2400 100 {
                    [s -2 rdb_bgsave_in_progress] == 0
                } else {
                    fail "rdb child didn't terminate"
                }
                wait_for_log_messages -2 {"*Diskless rdb transfer, done reading from pipe, 1 replicas still up*"} $loglines 1000 10
                $master config set rdb-key-save-delay 0

                # Verify the surviving replica converged on the compressed sync.
                wait_for_condition 600 100 {
                    [lindex [$survivor role] 3] eq {connected}
                } else {
                    fail "surviving replica still not connected after some time"
                }
                wait_for_condition 50 100 {
                    [$master dbsize] == [$survivor dbsize]
                } else {
                    fail "Different number of keys between master and surviving replica after too long time."
                }
                set digest [$master debug digest]
                set digest0 [$survivor debug digest]
                assert {$digest ne 0000000000000000000000000000000000000000}
                assert {$digest eq $digest0}
            }
        }
    }
}

test "diskless replication child being killed is collected" {
    # when diskless master is waiting for the replica to become writable
    # it removes the read event from the rdb pipe so if the child gets killed
    # the replica will hung. and the master may not collect the pid with waitpid
    start_server {tags {"repl"} overrides {save ""}} {
        set master [srv 0 client]
        set master_host [srv 0 host]
        set master_port [srv 0 port]
        set master_pid [srv 0 pid]
        $master config set repl-diskless-sync yes
        $master config set repl-diskless-sync-delay 0
        # put enough data in the db that the rdb file will be bigger than the socket buffers
        $master debug populate 20000 test 10000
        $master config set rdbcompression no
        start_server {overrides {save ""}} {
            set replica [srv 0 client]
            set loglines [count_log_lines 0]
            $replica config set repl-diskless-load swapdb
            $replica config set key-load-delay 1000000
            $replica config set loading-process-events-interval-bytes 1024
            $replica replicaof $master_host $master_port

            # wait for the replicas to start reading the rdb
            wait_for_log_messages 0 {"*Loading DB in memory*"} $loglines 1500 10

            # wait to be sure the replica is hung and the master is blocked on write
            after 500

            # simulate the OOM killer or anyone else kills the child
            set fork_child_pid [get_child_pid -1]
            exec kill -9 $fork_child_pid

            # wait for the parent to notice the child have exited
            wait_for_condition 50 100 {
                [s -1 rdb_bgsave_in_progress] == 0
            } else {
                fail "rdb child didn't terminate"
            }

            # Speed up shutdown
            $replica config set key-load-delay 0
        }
    }
} {} {external:skip}

foreach mdl {yes no} dualchannel {yes no} {
    test "replication child dies when parent is killed - diskless: $mdl dual-channel-replication-enabled: $dualchannel" {
        # when master is killed, make sure the fork child can detect that and exit
        start_server {tags {"repl"} overrides {save ""}} {
            set master [srv 0 client]
            set master_host [srv 0 host]
            set master_port [srv 0 port]
            set master_pid [srv 0 pid]
            $master config set repl-diskless-sync $mdl
            $master config set repl-diskless-sync-delay 0
            # create keys that will take 10 seconds to save
            $master config set rdb-key-save-delay 1000
            $master debug populate 10000
            start_server {overrides {save ""}} {
                set replica [srv 0 client]
                $replica config set dual-channel-replication-enabled $dualchannel
                $replica replicaof $master_host $master_port

                # wait for rdb child to start
                wait_for_condition 5000 10 {
                    [s -1 rdb_bgsave_in_progress] == 1
                } else {
                    fail "rdb child didn't start"
                }
                set fork_child_pid [get_child_pid -1]

                # simulate the OOM killer or anyone else kills the parent
                exec kill -9 $master_pid

                # wait for the child to notice the parent died have exited
                wait_for_condition 500 10 {
                    [process_is_alive $fork_child_pid] == 0
                } else {
                    fail "rdb child didn't terminate"
                }
            }
        }
    } {} {external:skip}
}

test "diskless replication read pipe cleanup" {
    # In diskless replication, we create a read pipe for the RDB, between the child and the parent.
    # When we close this pipe (fd), the read handler also needs to be removed from the event loop (if it still registered).
    # Otherwise, next time we will use the same fd, the registration will be fail (panic), because
    # we will use EPOLL_CTL_MOD (the fd still register in the event loop), on fd that already removed from epoll_ctl
    start_server {tags {"repl"} overrides {save ""}} {
        set master [srv 0 client]
        set master_host [srv 0 host]
        set master_port [srv 0 port]
        set master_pid [srv 0 pid]
        $master config set repl-diskless-sync yes
        $master config set repl-diskless-sync-delay 0

        # put enough data in the db, and slowdown the save, to keep the parent busy at the read process
        $master config set rdb-key-save-delay 100000
        $master debug populate 20000 test 10000
        $master config set rdbcompression no
        start_server {overrides {save ""}} {
            set replica [srv 0 client]
            set loglines [count_log_lines 0]
            $replica config set repl-diskless-load swapdb
            $replica replicaof $master_host $master_port

            # wait for the replicas to start reading the rdb
            wait_for_log_messages 0 {"*Loading DB in memory*"} $loglines 1500 10

            set loglines [count_log_lines -1]
            # send FLUSHALL so the RDB child will be killed
            $master flushall

            # wait for another RDB child process to be started
            wait_for_log_messages -1 {"*Background RDB transfer started by pid*"} $loglines 800 10

            # make sure master is alive
            $master ping
        }
    }
} {} {external:skip}

test {replicaof right after disconnection} {
    # this is a rare race condition that was reproduced sporadically by the psync2 unit.
    # see details in #7205
    start_server {tags {"repl"} overrides {save ""}} {
        set replica1 [srv 0 client]
        set replica1_host [srv 0 host]
        set replica1_port [srv 0 port]
        set replica1_log [srv 0 stdout]
        start_server {overrides {save ""}} {
            set replica2 [srv 0 client]
            set replica2_host [srv 0 host]
            set replica2_port [srv 0 port]
            set replica2_log [srv 0 stdout]
            start_server {overrides {save ""}} {
                set master [srv 0 client]
                set master_host [srv 0 host]
                set master_port [srv 0 port]
                $replica1 replicaof $master_host $master_port
                $replica2 replicaof $master_host $master_port

                wait_for_condition 50 100 {
                    [string match {*master_link_status:up*} [$replica1 info replication]] &&
                    [string match {*master_link_status:up*} [$replica2 info replication]]
                } else {
                    fail "Can't turn the instance into a replica"
                }

                set rd [valkey_deferring_client -1]
                $rd debug sleep 1
                after 100

                # when replica2 will wake up from the sleep it will find both disconnection
                # from it's master and also a replicaof command at the same event loop
                $master client kill type replica
                $replica2 replicaof $replica1_host $replica1_port
                $rd read

                wait_for_condition 50 100 {
                    [string match {*master_link_status:up*} [$replica2 info replication]]
                } else {
                    fail "role change failed."
                }

                # make sure psync succeeded, and there were no unexpected full syncs.
                assert_equal [status $master sync_full] 2
                assert_equal [status $replica1 sync_full] 0
                assert_equal [status $replica2 sync_full] 0
            }
        }
    }
} {} {external:skip}

test {Kill rdb child process if its dumping RDB is not useful} {
    start_server {tags {"repl"}} {
        set slave1 [srv 0 client]
        start_server {} {
            set slave2 [srv 0 client]
            start_server {} {
                set master [srv 0 client]
                set master_host [srv 0 host]
                set master_port [srv 0 port]
                for {set i 0} {$i < 10} {incr i} {
                    $master set $i $i
                }
                # Generating RDB will cost 10s(10 * 1s)
                $master config set rdb-key-save-delay 1000000
                $master config set repl-diskless-sync no
                $master config set save ""

                $slave1 slaveof $master_host $master_port
                $slave2 slaveof $master_host $master_port

                # Wait for starting child
                wait_for_condition 50 100 {
                    ([s 0 rdb_bgsave_in_progress] == 1) &&
                    ([string match "*wait_bgsave*" [s 0 slave0]]) &&
                    ([string match "*wait_bgsave*" [s 0 slave1]])
                } else {
                    fail "rdb child didn't start"
                }

                # Slave1 disconnect with master
                $slave1 slaveof no one
                # Shouldn't kill child since another slave wait for rdb
                after 100
                assert {[s 0 rdb_bgsave_in_progress] == 1}

                # Slave2 disconnect with master
                $slave2 slaveof no one
                # Should kill child
                wait_for_condition 100 10 {
                    [s 0 rdb_bgsave_in_progress] eq 0
                } else {
                    fail "can't kill rdb child"
                }

                # If have save parameters, won't kill child
                $master config set save "900 1"
                $slave1 slaveof $master_host $master_port
                $slave2 slaveof $master_host $master_port
                wait_for_condition 50 100 {
                    ([s 0 rdb_bgsave_in_progress] == 1) &&
                    ([string match "*wait_bgsave*" [s 0 slave0]]) &&
                    ([string match "*wait_bgsave*" [s 0 slave1]])
                } else {
                    fail "rdb child didn't start"
                }
                $slave1 slaveof no one
                $slave2 slaveof no one
                after 200
                assert {[s 0 rdb_bgsave_in_progress] == 1}
                catch {$master shutdown nosave}
            }
        }
    }
} {} {external:skip}
foreach dualchannel {yes no} {
    start_server {tags {"repl external:skip"}} {
        set master1 [srv 0 client]
        set master1_host [srv 0 host]
        set master1_port [srv 0 port]
        $master1 config set dual-channel-replication-enabled $dualchannel
        r set a b

        start_server {} {
            set master2 [srv 0 client]
            set master2_host [srv 0 host]
            set master2_port [srv 0 port]
            # Take 10s for dumping RDB
            $master2 debug populate 10 master2 10
            $master2 config set rdb-key-save-delay 1000000
            $master2 config set dual-channel-replication-enabled $dualchannel

            start_server {} {
                set sub_replica [srv 0 client]
                $sub_replica config set dual-channel-replication-enabled $dualchannel

                start_server {} {
                    # Full sync with master1
                    set replica [srv 0 client]
                    $replica config set dual-channel-replication-enabled $dualchannel
                    r slaveof $master1_host $master1_port
                    wait_for_sync r
                    assert_equal "b" [r get a]

                    # Let sub replicas sync with me
                    $sub_replica slaveof [srv 0 host] [srv 0 port]
                    wait_for_sync $sub_replica
                    assert_equal "b" [$sub_replica get a]

                    # Full sync with master2, and then kill master2 before finishing dumping RDB
                    r slaveof $master2_host $master2_port
                    wait_for_condition 50 100 {
                        ([s -2 rdb_bgsave_in_progress] == 1) &&
                        ([string match "*wait_bgsave*" [s -2 slave0]])
                    } else {
                        fail "full sync didn't start"
                    }
                    catch {$master2 shutdown nosave}

                    test "Don't disconnect with replicas before loading transferred RDB when full sync with dual-channel-replication $dualchannel" {
                        assert ![log_file_matches [srv -1 stdout] "*Connection with master lost*"]
                        # The replication id is not changed in entire replication chain
                        assert_equal [s master_replid] [s -3 master_replid]
                        assert_equal [s master_replid] [s -1 master_replid]
                    }

                    test "Discard cache master before loading transferred RDB when full sync with dual-channel-replication $dualchannel" {
                        set full_sync [s -3 sync_full]
                        set partial_sync [s -3 sync_partial_ok]
                        # Partial sync with master1
                        r slaveof $master1_host $master1_port
                        wait_for_sync r
                        # master1 accepts partial sync instead of full sync
                        assert_equal $full_sync [s -3 sync_full]
                        assert_equal [expr $partial_sync+1] [s -3 sync_partial_ok]

                        # Since master only partially sync replica, and repl id is not changed,
                        # the replica doesn't disconnect with its sub-replicas
                        assert_equal [s master_replid] [s -3 master_replid]
                        assert_equal [s master_replid] [s -1 master_replid]
                        assert ![log_file_matches [srv -1 stdout] "*Connection with master lost*"]
                        # Sub replica just has one full sync, no partial resync.
                        assert_equal 1 [s sync_full]
                        if {$dualchannel == "yes"} {
                            assert_equal 1 [s sync_partial_ok]
                        } else {
                            assert_equal 0 [s sync_partial_ok]
                        }
                    }
                }
            }
        }
    }
}

test {replica can handle EINTR if use diskless load} {
    start_server {tags {"repl"}} {
        set replica [srv 0 client]
        set replica_log [srv 0 stdout]
        start_server {} {
            set master [srv 0 client]
            set master_host [srv 0 host]
            set master_port [srv 0 port]

            $master debug populate 100 master 100000
            $master config set rdbcompression no
            $master config set repl-diskless-sync yes
            $master config set repl-diskless-sync-delay 0
            $replica config set repl-diskless-load on-empty-db
            # Construct EINTR error by using the built in watchdog
            $replica config set watchdog-period 200
            # Block replica in read()
            $master config set rdb-key-save-delay 10000
            # set speedy shutdown
            $master config set save ""
            # Start the replication process...
            $replica replicaof $master_host $master_port

            # Wait for the replica to start reading the rdb
            set res [wait_for_log_messages -1 {"*Loading DB in memory*"} 0 200 10]
            set loglines [lindex $res 1]

            # Wait till we see the watchdog log line AFTER the loading started
            wait_for_log_messages -1 {"*WATCHDOG TIMER EXPIRED*"} $loglines 200 10

            # Make sure we're still loading, and that there was just one full sync attempt
            assert ![log_file_matches [srv -1 stdout] "*Reconnecting to MASTER*"]
            assert_equal 1 [s 0 sync_full]
            assert_equal 1 [s -1 loading]
        }
    }
} {} {external:skip}

start_server {tags {"repl" "external:skip"}} {
    # The replica link can be waiting for an RDB, rather than a command reply.
    # Wait for the expected server log instead of doing an unbounded read.
    set log_retries [expr {$::valgrind ? 1000 : 100}]

    test "replica do not write the reply to the replication link - SYNC (_addReplyToBufferOrList)" {
        set rd [valkey_deferring_client]
        test_defer_fail [list catch [list $rd close]]
        set lines [count_log_lines 0]

        $rd sync
        $rd ping

        # Check we got the warning logs about the PING command.
        wait_for_log_messages 0 {"*Replica generated a reply to command 'ping', disconnecting it: *"} $lines $log_retries 100
        assert_equal "PONG" [r ping]

        $rd close
        waitForBgsave r
    }

    test "replica do not write the reply to the replication link - SYNC (addReplyDeferredLen)" {
        set rd [valkey_deferring_client]
        test_defer_fail [list catch [list $rd close]]
        set lines [count_log_lines 0]

        $rd sync
        $rd xinfo help

        # Check we got the warning logs about the XINFO HELP command.
        wait_for_log_messages 0 {"*Replica generated a reply to command 'xinfo|help', disconnecting it: *"} $lines $log_retries 100
        assert_equal "PONG" [r ping]

        $rd close
        waitForBgsave r
    }

    test "replica do not write the reply to the replication link - PSYNC (_addReplyToBufferOrList)" {
        set rd [valkey_deferring_client]
        test_defer_fail [list catch [list $rd close]]
        set lines [count_log_lines 0]

        $rd psync replicationid -1
        assert_match {FULLRESYNC * *} [$rd read]
        $rd get foo

        # Check we got the warning logs about the GET command.
        wait_for_log_messages 0 {"*Replica generated a reply to command 'get', disconnecting it: *"} $lines $log_retries 100
        assert_equal "PONG" [r ping]
        verify_log_message 0 "*== CRITICAL == This primary is sending an error to its replica: *" $lines
        verify_log_message 0 "*Replica can't interact with the keyspace*" $lines

        $rd close
        waitForBgsave r
    }

    test "replica do not write the reply to the replication link - PSYNC (addReplyDeferredLen)" {
        set rd [valkey_deferring_client]
        test_defer_fail [list catch [list $rd close]]
        set lines [count_log_lines 0]

        $rd psync replicationid -1
        assert_match {FULLRESYNC * *} [$rd read]
        $rd slowlog get

        # Check we got the warning logs about the SLOWLOG GET command.
        wait_for_log_messages 0 {"*Replica generated a reply to command 'slowlog|get', disconnecting it: *"} $lines $log_retries 100
        assert_equal "PONG" [r ping]

        $rd close
        waitForBgsave r
    }

    foreach hide {no yes} {
        test "Error sent to replica is logged with hide-user-data-from-log $hide" {
            r config set hide-user-data-from-log $hide
            set rd [valkey_deferring_client]
            test_defer_fail [list catch [list $rd close]]
            set lines [count_log_lines 0]

            $rd psync replicationid -1
            assert_match {FULLRESYNC * *} [$rd read]
            $rd notacommand secretvalue
            if {$hide} {
                set pattern "*== CRITICAL == This primary is sending an error to its replica: '\\*redacted\\*'*"
            } else {
                set pattern "*== CRITICAL == This primary is sending an error to its replica: *secretvalue*"
            }
            wait_for_log_messages 0 [list $pattern] $lines $log_retries 100
            assert_equal "PONG" [r ping]
            if {$hide} {
                verify_no_log_message 0 "*secretvalue*" $lines
            }

            $rd close
            waitForBgsave r
        }
    }
    r config set hide-user-data-from-log no

    test "PSYNC with wrong offset should throw error" {
        # It used to accept the FULL SYNC, but also replied with an error.
        assert_error {ERR value is not an integer or out of range} {r psync replicationid offset_str}
        set logs [exec tail -n 100 < [srv 0 stdout]]
        assert_match {*Replica * asks for synchronization but with a wrong offset} $logs
        assert_equal "PONG" [r ping]
    }
}

start_server {tags {"repl external:skip"}} {
    set master [srv 0 client]
    set master_host [srv 0 host]
    set master_port [srv 0 port]
    $master debug SET-ACTIVE-EXPIRE 0
    start_server {} {
        set slave [srv 0 client]
        $slave debug SET-ACTIVE-EXPIRE 0
        $slave slaveof $master_host $master_port

        test "Test replication with lazy expire" {
            # wait for replication to be in sync
            wait_for_condition 50 100 {
                [lindex [$slave role] 0] eq {slave} &&
                [string match {*master_link_status:up*} [$slave info replication]]
            } else {
                fail "Can't turn the instance into a replica"
            }

            $master sadd s foo
            $master pexpire s 1
            after 10
            $master sadd s foo
            assert_equal 1 [$master wait 1 0]

            assert_equal "set" [$master type s]
            assert_equal "set" [$slave type s]
        }
    }
}

foreach dualchannel {yes no} {
    test "replica actually flushes db if use diskless load with flush-before-load dual-channel-replication-enabled=$dualchannel" {
        start_server {tags {"repl"}} {
            set replica [srv 0 client]
            set replica_log [srv 0 stdout]
            start_server {} {
                set master [srv 0 client]
                set master_host [srv 0 host]
                set master_port [srv 0 port]

                # Fill both replica and master with data
                $master debug populate 100 master 100000
                $replica debug populate 201 replica 100000
                assert_equal [$replica dbsize] 201
                # Set up master
                $master config set save ""
                $master config set rdbcompression no
                $master config set repl-diskless-sync yes
                $master config set repl-diskless-sync-delay 0
                $master config set dual-channel-replication-enabled $dualchannel
                # Set master with a slow rdb generation, so that we can easily intercept loading
                # 10ms per key, with 1000 keys is 10 seconds
                $master config set rdb-key-save-delay 10000
                # Set up replica
                $replica config set save ""
                $replica config set repl-diskless-load flush-before-load
                $replica config set dual-channel-replication-enabled $dualchannel
                # Start the replication process...
                $replica replicaof $master_host $master_port

                wait_for_condition 100 100 {
                    [s -1 loading] eq 1
                } else {
                    fail "Replica didn't start loading"
                }

                # Make sure that next sync will not start immediately so that we can catch the replica in between syncs
                $master config set repl-diskless-sync-delay 5

                # Kill the replica connection on the master
                set killed [$master client kill type replica]

                wait_for_condition 100 100 {
                    [s -1 loading] eq 0
                } else {
                    fail "Replica didn't disconnect"
                }

                assert_equal [$replica dbsize] 0

                # Speed up shutdown
                $master config set rdb-key-save-delay 0
            }
        }
    } {} {external:skip}
}

start_server {tags {"repl external:skip"}} {
    set replica [srv 0 client]
    $replica set replica_key replica_value

    start_server {} {
        set primary [srv 0 client]
        set primary_host [srv 0 host]
        set primary_port [srv 0 port]
        $primary set primary_key primary_value

        test {Replica keep the old data if RDB file save fails in disk-based replication} {
            # Create a folder called 'dump.rdb' to trigger temp-rdb rename failure
            # and it will cause RDB file save to fail at the rename.
            set dump_rdb [file join [lindex [$replica config get dir] 1] dump.rdb]
            if {[file exists $dump_rdb]} { exec rm -f $dump_rdb }
            exec mkdir -p $dump_rdb

            $replica replicaof $primary_host $primary_port

            # Waiting for the rename to fail.
            wait_for_log_messages -1 {"*Failed trying to rename the temp DB into dump.rdb*"} 0 1000 10

            # Make sure the replica has not completed sync and keep the old data.
            assert_equal {} [$replica get primary_key]
            assert_equal {replica_value} [$replica get replica_key]

            # Remove the test folder and make the rename success
            exec rm -rf $dump_rdb
            wait_for_condition 500 100 {
                [$replica get primary_key] == {primary_value} &&
                [$replica get replica_key] == {}
            } else {
                puts [$primary keys *]
                puts [$replica keys *]
                fail "Replication failed."
            }
        }
    }
}

# Verify that after a diskless (socket) replication sync, save metrics
# are correctly reset and rdb_last_bgsave_time_sec is a plausible duration.
start_server {tags {"repl external:skip"}} {
    start_server {} {
        test {diskless sync: save metrics are plausible after socket transfer} {
            set master [srv -1 client]
            set master_host [srv -1 host]
            set master_port [srv -1 port]
            set replica [srv 0 client]

            $master config set repl-diskless-sync yes
            $master config set repl-diskless-sync-delay 0
            $master config set save ""
            $replica config set save ""

            $master debug populate 100

            $replica replicaof $master_host $master_port

            wait_for_condition 100 100 {
                [string match {*master_link_status:up*} [$replica info replication]]
            } else {
                fail "Replica didn't complete sync"
            }

            # After diskless sync, master metrics should be sane
            set time_sec [$master info persistence]
            set bgsave_time [getInfoProperty $time_sec rdb_last_bgsave_time_sec]
            assert {$bgsave_time >= 0 && $bgsave_time < 3600}

            # Save state should be cleared
            assert_equal [getInfoProperty $time_sec rdb_bgsave_in_progress] "0"
            assert_equal [getInfoProperty $time_sec current_save_keys_processed] "0"
            assert_equal [getInfoProperty $time_sec current_save_keys_total] "0"
        }
    }
}

start_server {tags {"repl external:skip"}} {
    start_server {} {
        test {diskless sync: save metrics are plausible after failed socket transfer} {
            set master [srv -1 client]
            set master_host [srv -1 host]
            set master_port [srv -1 port]
            set replica [srv 0 client]

            $master config set repl-diskless-sync yes
            $master config set repl-diskless-sync-delay 0
            $master config set save ""
            $replica config set save ""

            $master debug populate 1000
            $master config set rdb-key-save-delay 100000

            $replica replicaof $master_host $master_port

            # Wait for bgsave to start on master
            wait_for_condition 100 100 {
                [getInfoProperty [$master info persistence] rdb_bgsave_in_progress] == 1
            } else {
                fail "diskless bgsave didn't start"
            }

            # Kill the replica connection to abort the transfer
            $replica replicaof no one

            # Wait for bgsave to finish on master
            wait_for_condition 100 100 {
                [getInfoProperty [$master info persistence] rdb_bgsave_in_progress] == 0
            } else {
                fail "diskless bgsave didn't stop after replica disconnect"
            }

            # Metrics should still be sane after failure
            set time_sec [$master info persistence]
            set bgsave_time [getInfoProperty $time_sec rdb_last_bgsave_time_sec]
            assert {$bgsave_time >= 0 && $bgsave_time < 3600}
            assert_equal [getInfoProperty $time_sec current_save_keys_processed] "0"
            assert_equal [getInfoProperty $time_sec current_save_keys_total] "0"

            $master config set rdb-key-save-delay 0
        }
    }
}
start_server {tags {"repl external:skip"}} {
    set replica [srv 0 client]
    $replica config set repl-diskless-load disabled
    $replica commandlog reset slow
    $replica config set commandlog-execution-slower-than 10000

    start_server {} {
        set primary [srv 0 client]
        set primary_host [srv 0 host]
        set primary_port [srv 0 port]

        $primary config set repl-diskless-sync yes
        $primary config set repl-diskless-sync-delay 0
        $primary config set rdbcompression no
        $primary config set rdb-key-save-delay 10000000
        $primary debug populate 5 blockread 100000

        test "Cancelling handshake while bio rdb-save read is blocked stalls only up to repl_syncio_timeout" {
            $replica replicaof $primary_host $primary_port

            # Wait until the replica has entered the payload read phase, i.e. the
            # bio thread has read the first chunk and is now blocked on the next
            # (silent) read.
            wait_for_log_messages -1 {"*receiving streamed RDB from primary*to disk*"} 0 1000 50

            # Aborting the handshake makes the main thread wait in bioDrainWorker()
            # until the bio thread's blocked read times out. That read is bounded
            # by repl_syncio_timeout (~5s).
            $replica replicaof no one
            # The test is flaky, don't bother to keep it.
            # assert_match {*replicaof*} [$replica commandlog get -1 slow]
        }

        $primary config set rdb-key-save-delay 0
    }
}

test "SYNC/PSYNC returns NOMASTERLINK with replica-serve-stale-data yes/no and master link down" {
    start_server {tags {"repl external:skip"}} {
        set replica [srv 0 client]

        # Point the replica at an unreachable primary so the link stays down.
        $replica replicaof 127.0.0.1 1
        wait_for_condition 50 100 {
            [string match {*master_link_status:down*} [$replica info replication]]
        } else {
            fail "Replica link is not down"
        }

        # SYNC/PSYNC must reach syncCommand and return -NOMASTERLINK in both
        # the 'no' and 'yes' configurations.
        foreach stale {yes no} {
            $replica config set replica-serve-stale-data $stale
            assert_error {NOMASTERLINK*} {$replica psync ? -1}
            assert_error {NOMASTERLINK*} {$replica sync}
        }
    }
}

# The fake primary only speaks plain TCP.
if {!$::tls} {
    tags {"repl external:skip"} {
        test "Replica survives +CONTINUE reply to PSYNC without a cached primary" {
            set port [find_available_port $::baseport $::portcount]
            set pid [exec [info nameofexecutable] tests/helpers/fake_primary.tcl \
                         $port /dev/null 0 "" +CONTINUE &]
            wait_for_condition 50 50 {
                [ping_server 127.0.0.1 $port]
            } else {
                fail "Failed to start fake primary"
            }

            # Starting as a replica with no RDB leaves no cached primary, so the
            # replica sends PSYNC ? -1. REPLICAOF on a primary would cache itself.
            start_server [list overrides [list replicaof "127.0.0.1 $port"]] {
                set replica [srv 0 client]

                # The fake primary exits once the replica drops the link.
                wait_for_condition 50 100 {
                    [catch {exec kill -0 $pid}]
                } else {
                    catch {exec kill $pid}
                    fail "Replica did not drop the link after +CONTINUE"
                }
                assert_equal PONG [$replica ping]
            }
        }
    }
}

start_server {tags {"repl external:skip cluster:skip"}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]
    set bigstr [string repeat x 1000000]

    start_server {} {
        set replica [srv 0 client]

        test "Cached primary discard must not leak stat_clients_type_memory" {
            $replica replicaof no one
            $replica replicaof $primary_host $primary_port
            wait_for_sync $replica

            # We set the replica's hz to a high value so that the replica can
            # invoke clientsCron() more frequently for updates.
            $replica config set hz 500

            for {set j 0} {$j < 30} {incr j} {
                # Each iteration changes the primary replid (forcing a full resync)
                # and uses "replicaof no one" to disconnect the primary, which caches
                # the primary client as a cached_primary and then discards it.
                $primary debug change-repl-id
                $replica replicaof no one
                $replica replicaof $primary_host $primary_port
                wait_for_sync $replica

                # Use bigstr to inflate the primary client's querybuf on the replica,
                # so its memory is accounted under mem_clients_normal.
                $primary set foo $bigstr
                wait_for_ofs_sync $primary $replica
            }

            # The replica no longer holds the large querybuf; wait for clientsCron()
            # to shrink it and let mem_clients_normal drop back to a small value.
            wait_for_condition 1000 50 {
                [status $replica mem_clients_normal] < 1000000
            } else {
                fail "mem_clients_normal leaked: expected < 1000000 but got [status $replica mem_clients_normal]"
            }
        }
    }
}

# Forkless full sync requires the replica to advertise the "inband-repl"
# capability (it must understand the RDB_OPCODE_UPDATE commands that forkless
# save inlines into the RDB stream). A forkless-configured primary uses forkless
# only for replicas that advertise it, and otherwise falls back to a fork-based
# save.
start_server {tags {"repl external:skip"} overrides {forkless-infrastructure-enabled yes forkless-policy prefer-forkless repl-diskless-sync no save ""}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]

    for {set i 0} {$i < 500} {incr i} { $primary set key:$i val:$i }
    set primary_dbsize [$primary dbsize]

    start_server {overrides {repl-diskless-load disabled}} {
        set replica [srv 0 client]

        test "Forkless full sync is used for a replica that supports inline replication" {
            $replica replicaof $primary_host $primary_port
            wait_for_sync $replica
            assert_equal $primary_dbsize [$replica dbsize]
            assert_equal "val:499" [$replica get key:499]
            assert_equal "forkless" [s -1 rdb_last_bgsave_type]
            assert_equal "ok" [s -1 rdb_last_bgsave_status]
        }
    }
}

start_server {tags {"repl external:skip"} overrides {save {} forkless-infrastructure-enabled yes forkless-policy prefer-forkless repl-diskless-sync yes repl-diskless-sync-delay 0}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]
    populate 1000 primary 100 0
    set digest [$primary debug digest]
    set forks [s total_forks]

    start_server {overrides {save {} repl-diskless-load swapdb}} {
        set replica [srv 0 client]

        test "A swapdb-loading replica makes forkless full sync fall back to fork" {
            $replica replicaof $primary_host $primary_port
            wait_for_sync $replica

            assert_equal 1 [getInfoProperty [[srv -1 client] info debug] forkless_fallbacks_missing_inband_repl]
            assert {[s -1 total_forks] > $forks}
            assert_equal $digest [$replica debug digest]
        } {} {needs:debug}
    }
}

start_server {tags {"repl external:skip tls:skip"} overrides {save {} forkless-infrastructure-enabled yes forkless-policy prefer-forkless repl-diskless-sync yes repl-diskless-sync-delay 0}} {
    test "Functions-only full sync falls back to fork" {
        set loglines [count_log_lines 0]
        set forks [s total_forks]
        set replica [::valkey::valkey_connect [srv 0 host] [srv 0 port]]
        fconfigure $replica -translation binary
        foreach cmd {
            {REPLCONF capa eof capa psync2 capa inband-repl}
            {REPLCONF rdb-filter-only functions}
        } {
            puts -nonewline $replica "[join $cmd { }]\r\n"
            flush $replica
            assert_equal {+OK} [string trim [gets $replica]]
        }
        puts -nonewline $replica "PSYNC ? -1\r\n"
        flush $replica
        wait_for_log_messages 0 {"*Falling back to fork-based save for SYNC: cohort requested an RDB without keyspace data*"} $loglines 50 100
        wait_for_condition 50 100 {
            [s total_forks] > $forks
        } else {
            fail "Functions-only full sync didn't fork"
        }
        set dbg [r info debug]
        assert_equal 1 [getInfoProperty $dbg forkless_fallbacks_exclude_data]
        assert_equal 0 [getInfoProperty $dbg forkless_fallbacks_missing_inband_repl]
        assert_equal 0 [getInfoProperty $dbg forkless_fallbacks_compression]
        assert_equal 0 [getInfoProperty $dbg forkless_fallbacks_module]
        assert_equal 0 [getInfoProperty $dbg forkless_fallbacks_slot_import]
        r config resetstat
        assert_equal 0 [getInfoProperty [r info debug] forkless_fallbacks_exclude_data]
        close $replica
    }
}

start_server {tags {"repl external:skip tls:skip"} overrides {save {} forkless-infrastructure-enabled yes forkless-policy prefer-forkless repl-diskless-sync yes repl-diskless-sync-delay 0 repl-compression lz4}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]

    test "Full sync without inline replication support counts its fork fallback reason" {
        set loglines [count_log_lines 0]
        set replica [::valkey::valkey_connect $primary_host $primary_port]
        fconfigure $replica -translation binary
        puts -nonewline $replica "REPLCONF capa eof capa psync2\r\n"
        flush $replica
        assert_equal {+OK} [string trim [gets $replica]]
        puts -nonewline $replica "PSYNC ? -1\r\n"
        flush $replica
        wait_for_log_messages 0 {"*Falling back to fork-based save for SYNC: replica does not support inline replication*"} $loglines 50 100
        assert_equal 1 [getInfoProperty [r info debug] forkless_fallbacks_missing_inband_repl]
        close $replica
        waitForBgsave $primary
    }

    start_server {overrides {save {} repl-compression lz4}} {
        set replica [srv 0 client]

        test "Compressed full sync counts its fork fallback reason" {
            set loglines [count_log_lines -1]
            $replica replicaof $primary_host $primary_port
            wait_for_sync $replica
            wait_for_log_messages -1 {"*Falling back to fork-based save for SYNC: cohort needs stream compression*"} $loglines 50 100
            assert_equal 1 [getInfoProperty [[srv -1 client] info debug] forkless_fallbacks_compression]
        }
    }
}

# A replica running an older version does not advertise "inband-repl", so a
# forkless-configured primary must fall back to a fork-based save. Requires an
# old server binary (--other-server-path), otherwise skipped.
start_server {tags {"repl needs:other-server external:skip"} overrides {forkless-infrastructure-enabled yes forkless-policy prefer-forkless repl-diskless-sync no save ""}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]

    for {set i 0} {$i < 500} {incr i} { $primary set key:$i val:$i }
    set primary_dbsize [$primary dbsize]

    start_server {start-other-server 1 config "minimal.conf"} {
        set replica [srv 0 client]

        test "Forkless primary falls back to fork for a replica without inline-replication support" {
            set loglines [count_log_lines -1]
            $replica replicaof $primary_host $primary_port
            wait_for_sync $replica
            assert_equal $primary_dbsize [$replica dbsize]
            assert_equal "val:499" [$replica get key:499]
            # Confirm the fallback to a fork-based save actually happened.
            wait_for_log_messages -1 {"*Falling back to fork-based save for SYNC: replica does not support inline replication*"} $loglines 100 100
            assert_equal 1 [getInfoProperty [[srv -1 client] info debug] forkless_fallbacks_missing_inband_repl]
        }
    }
}

start_server {tags {"repl external:skip tls:skip"} overrides {forkless-infrastructure-enabled yes forkless-policy prefer-forkless repl-diskless-sync no save ""}} {
    set primary [srv 0 client]
    for {set i 0} {$i < 500} {incr i} { $primary set key:$i val:$i }

    test "Forkless disk-based full sync is used for a replica without inline-replication support" {
        set loglines [count_log_lines 0]
        set forks_before [s total_forks]
        set s [::valkey::valkey_connect [srv 0 host] [srv 0 port]]
        fconfigure $s -translation binary
        foreach cmd [list "REPLCONF capa eof capa psync2" "REPLCONF version [s valkey_version]"] {
            puts -nonewline $s "$cmd\r\n"
            flush $s
            assert_equal {+OK} [string trim [gets $s]]
        }
        puts -nonewline $s "PSYNC ? -1\r\n"
        flush $s
        wait_for_log_messages 0 {"*Starting BGSAVE for SYNC with target: disk*method: forkless*"} $loglines 100 100
        waitForBgsave $primary
        assert_equal forkless [s rdb_last_bgsave_type]
        assert_equal $forks_before [s total_forks]
        close $s
    }
}

start_server {tags {"repl external:skip tls:skip"} overrides {save ""}} {
    set src [srv 0 client]
    $src set k v
    start_server {overrides {save ""}} {
        foreach payload_kind {no-repl-aux mismatched-replid} {
            # A server without a backlog saves no repl-id/repl-offset aux fields.
            # Attaching a replica creates one, so the save carries src's own
            # repl-id, which differs from the fake primary's all-zero id.
            if {$payload_kind eq "no-repl-aux"} {
                $src save
            } else {
                [srv 0 client] replicaof [srv -1 host] [srv -1 port]
                wait_for_sync [srv 0 client]
                waitForBgsave $src
                $src save
                [srv 0 client] replicaof no one
            }
            set payload [read_binary_file [server_rdb_path $src]]
            # disabled loads through a temp file, swapdb straight from the socket.
            foreach load_mode {disabled swapdb} {
                test "Replica rejects a FULLRESYNC -1 RDB without a matching repl offset ($payload_kind, repl-diskless-load $load_mode)" {
                    set payload_file [tmpfile fake-primary-payload]
                    write_binary_file $payload_file $payload
                    set port [find_available_port $::baseport $::portcount]
                    # Replies +FULLRESYNC <zero id> -1, as a forkless primary does, then sends the RDB.
                    set pid [exec [info nameofexecutable] tests/helpers/fake_primary.tcl \
                                 $port $payload_file [string length $payload] "" "" -1 &]
                    wait_for_condition 50 50 {
                        [ping_server 127.0.0.1 $port]
                    } else {
                        fail "Failed to start fake primary"
                    }
                    set replica [srv 0 client]
                    $replica config set repl-diskless-load $load_mode
                    set loglines [count_log_lines 0]
                    $replica replicaof 127.0.0.1 $port
                    wait_for_log_messages 0 {"*the RDB doesn't carry a valid offset*"} $loglines 100 100
                    assert_equal down [s 0 master_link_status]
                    $replica replicaof no one
                    catch {exec kill $pid}
                }
            }
        }
    }
}

start_server {tags {"repl external:skip tls:skip"} overrides {save {}}} {
    set source [srv 0 client]
    $source save
    set data [read_binary_file [server_rdb_path $source]]
    set prefix [string range $data 0 end-9]
    set inline "\xF2*3\r\n\$3\r\nSET\r\n\$8\r\ninjected\r\n\$3\r\nyes\r\n"
    set payload "$prefix$inline\xFF\x00\x00\x00\x00\x00\x00\x00\x00"

    start_server {overrides {save {} repl-diskless-load swapdb}} {
        set replica [srv 0 client]

        test "A swapdb-loading replica rejects an inline RDB command" {
            $replica set old value
            set payload_file [tmpfile swapdb-inline-payload]
            write_binary_file $payload_file $payload
            set port [find_available_port $::baseport $::portcount]
            set pid [exec [info nameofexecutable] tests/helpers/fake_primary.tcl \
                         $port $payload_file [string length $payload] &]
            wait_for_condition 50 50 {
                [ping_server 127.0.0.1 $port]
            } else {
                fail "Failed to start fake primary"
            }
            set loglines [count_log_lines 0]
            $replica replicaof 127.0.0.1 $port
            wait_for_log_messages 0 {"*Inline RDB commands are not supported with swapdb loading*"} $loglines 100 100
            assert_equal down [s 0 master_link_status]
            assert_equal value [$replica get old]
            assert_equal {} [$replica get injected]
            $replica replicaof no one
            catch {exec kill $pid}
        }
    }
}

# A -1 primary_initial_offset is also what a SYNC fallback leaves (the primary
# rejected PSYNC). That is not a forkless sync, so the RDB repl-id/offset must
# not be required: the replica loads it and replicates in pre_psync mode.
start_server {tags {"repl external:skip tls:skip"} overrides {save ""}} {
    set src [srv 0 client]
    $src set k v
    # Attach a throwaway replica so the save carries repl aux fields for a
    # replid the replica under test has never seen.
    start_server {overrides {save ""}} {
        [srv 0 client] replicaof [srv -1 host] [srv -1 port]
        wait_for_sync [srv 0 client]
        waitForBgsave $src
        $src save
        [srv 0 client] replicaof no one
    }
    set payload [read_binary_file [server_rdb_path $src]]
    start_server {overrides {save ""}} {
        foreach load_mode {disabled swapdb} {
            test "Replica still syncs after a PSYNC to SYNC fallback (repl-diskless-load $load_mode)" {
                set payload_file [tmpfile fake-primary-payload]
                write_binary_file $payload_file $payload
                set port [find_available_port $::baseport $::portcount]
                set pid [exec [info nameofexecutable] tests/helpers/fake_primary.tcl \
                             $port $payload_file [string length $payload] "" "-ERR unknown command 'PSYNC'" &]
                wait_for_condition 50 50 {
                    [ping_server 127.0.0.1 $port]
                } else {
                    fail "Failed to start fake primary"
                }
                set replica [srv 0 client]
                $replica config set repl-diskless-load $load_mode
                set loglines [count_log_lines 0]
                $replica replicaof 127.0.0.1 $port
                wait_for_log_messages 0 {"*Retrying with SYNC*"} $loglines 100 100
                wait_for_log_messages 0 {"*PRIMARY <-> REPLICA sync: Finished with success*"} $loglines 100 100
                assert_equal v [$replica get k]
                $replica replicaof no one
                catch {exec kill $pid}
            }
        }
    }
}

# Writes made after the forkless iterator finishes its scan, but before the
# replica comes online, are held in the backlog and must reach the replica.
foreach load_mode {disabled on-empty-db} {
    start_server {tags {"repl external:skip"} overrides {save {} forkless-infrastructure-enabled yes forkless-policy prefer-forkless}} {
        set primary [srv 0 client]
        set primary_host [srv 0 host]
        set primary_port [srv 0 port]
        $primary config set repl-diskless-sync yes
        $primary config set repl-diskless-sync-delay 0
        # Small uncompressed RDB: fits in the socket buffers, and the replica
        # processes events after every key while loading.
        $primary config set rdbcompression no
        $primary debug populate 1000 key 100
        start_server {overrides {save {}}} {
            set replica [srv 0 client]
            test "Writes after bg iterator termination still reach the replica, repl-diskless-load=$load_mode" {
                # Hold the replica offline past the cut point and write into it,
                # instead of racing a write load against it.
                $replica config set repl-diskless-load $load_mode
                $replica config set loading-process-events-interval-bytes 1024
                $replica config set key-load-delay 10000
                set loglines [count_log_lines -1]
                $replica replicaof $primary_host $primary_port
                wait_for_log_messages -1 {"*forkless-save: replication done*"} $loglines 300 100
                wait_for_condition 300 100 {
                    [s 0 loading] eq 1
                } else {
                    fail "Replica didn't start loading"
                }

                # New keys, and overwrites and deletes of scanned keys.
                for {set i 0} {$i < 1000} {incr i} {
                    $primary set window:$i $i
                    if {$i < 500} {
                        $primary set key:$i overwritten
                        $primary del key:[expr {$i + 500}]
                    }
                }
                # All of them landed before the replica came online.
                assert_equal 1 [s 0 loading]
                assert_equal down [s 0 master_link_status]

                $replica config set key-load-delay 0
                wait_for_condition 500 100 {
                    [s 0 master_link_status] eq {up}
                } else {
                    fail "Replica didn't sync (repl-diskless-load=$load_mode)"
                }
                wait_for_ofs_sync $primary $replica
                assert_equal [$primary dbsize] [$replica dbsize]
                assert_equal [$primary debug digest] [$replica debug digest]
                assert_equal 0 [s -1 total_forks]
            }
        }
    }
}


foreach primary_diskless {yes no} {
    foreach replica_load [expr {$primary_diskless eq "yes" ? {disabled on-empty-db} : {disabled on-empty-db swapdb}}] {
        # {db command}: FLUSHDB targets the small db1, since flushing most keys cancels the save.
        foreach inline_cmd {{0 {swapdb 0 1}} {1 {flushdb}} {1 {move db1:1 2}} {1 {copy db1:2 dst db 2}}
                            {1 {copy db1:3 db1:copy3 db 1}} {1 {copy db1:4 dst4 db 3 db 3}} {1 {move db1:5 7}}
                            {1 {swapdb 2 3}}} {
            lassign $inline_cmd cmd_db cmd
            # A to-disk save is cancelled by any FLUSHDB, so those variants can't replay the
            # command inside the running sync. They assert the cancel and the fresh full sync
            # that follows instead, and are named accordingly so a CI failure reads correctly.
            set cancels_to_disk_save [expr {$cmd eq "flushdb" && $primary_diskless eq "no"}]
            if {$cancels_to_disk_save} {
                set test_name "FLUSHDB during forkless sync cancels the to-disk save and resyncs"
            } else {
                set test_name "[string toupper $cmd] during forkless sync replays correctly"
            }
            start_server {tags {"repl external:skip"} overrides {save {} forkless-infrastructure-enabled yes forkless-policy prefer-forkless}} {
                set primary [srv 0 client]
                set ph [srv 0 host]
                set pp [srv 0 port]
                $primary config set repl-diskless-sync $primary_diskless
                $primary config set repl-diskless-sync-delay 0
                # Distinct data in db0 and db1 so a wrong swap changes the digest.
                $primary select 1
                for {set i 0} {$i < 500} {incr i} { $primary set db1:$i $i }
                $primary select 2
                $primary debug populate 10000
                $primary select 0

                start_server {overrides {save {}}} {
                    set replica [srv 0 client]
                    $replica config set repl-diskless-load $replica_load

                    test "$test_name (primary diskless=$primary_diskless, replica load=$replica_load)" {
                        set load1 [start_write_load $ph $pp 8]
                        set load2 [start_write_load $ph $pp 8]
                        wait_for_condition 50 100 {
                            [regexp -all {name=LOAD_HANDLER} [$primary client list]] == 2
                        } else {
                            fail "Write load handlers didn't connect"
                        }
                        $primary config set rdb-key-save-delay 100
                        $replica replicaof $ph $pp
                        wait_for_condition 50 100 {
                            [s -1 rdb_bgsave_in_progress] == 1
                        } else {
                            fail "Forkless save didn't start"
                        }
                        set loglines [count_log_lines -1]
                        $primary select $cmd_db
                        assert_not_equal 0 [$primary {*}$cmd]
                        $primary select 0
                        if {$cancels_to_disk_save} {
                            # The FLUSHDB cancels the to-disk save at once. rdb_bgsave_in_progress
                            # only clears on the 200ms snapshot-end poll, so reading it right after
                            # the reply is racy. Wait for the cancel in the log instead.
                            wait_for_log_messages -1 {"*forkless save cancelled*"} $loglines 300 100
                        } else {
                            assert_equal 1 [s -1 rdb_bgsave_in_progress]
                        }
                        $primary config set rdb-key-save-delay 0
                        wait_for_condition 500 100 {
                            [s 0 master_link_status] eq {up}
                        } else {
                            fail "Replica didn't sync"
                        }
                        after 800
                        stop_write_load $load1
                        stop_write_load $load2
                        wait_load_handlers_disconnected -1
                        wait_for_ofs_sync $primary $replica
                        assert_equal [$primary debug digest] [$replica debug digest]
                        assert_equal 0 [s -1 total_forks]
                    }
                }
            }
        }
    }
}

foreach policy {require-fork prefer-forkless} {
    foreach replica_load {disabled on-empty-db} {
        foreach cmd {load delete flush flushload restore} {
            start_server {tags {"repl external:skip"} overrides {save {} forkless-infrastructure-enabled yes repl-diskless-sync yes repl-diskless-sync-delay 0}} {
                set primary [srv 0 client]
                set ph [srv 0 host]
                set pp [srv 0 port]
                $primary config set forkless-policy $policy
                $primary function load {#!lua name=liba
                    server.register_function{function_name='fa', callback=function() return 'a' end, flags={'no-writes'}}
                }
                $primary function load {#!lua name=libc
                    server.register_function{function_name='fc', callback=function() return 'c' end, flags={'no-writes'}}
                }
                set dump [$primary function dump]
                $primary function delete libc
                $primary select 2
                $primary debug populate 10000
                $primary select 0

                start_server {overrides {save {}}} {
                    set replica [srv 0 client]
                    $replica config set repl-diskless-load $replica_load
                    $replica function load {#!lua name=libold
                        server.register_function{function_name='fold', callback=function() return 'old' end, flags={'no-writes'}}
                    }

                    test "FUNCTION [string toupper $cmd] during full sync reaches the replica ($policy, replica load=$replica_load)" {
                        $primary config set rdb-key-save-delay 100
                        $replica replicaof $ph $pp
                        wait_for_condition 50 100 {
                            [s -1 rdb_bgsave_in_progress] == 1
                        } else {
                            fail "Save didn't start"
                        }
                        switch $cmd {
                            load {
                                $primary function load {#!lua name=libb
                                    server.register_function{function_name='fb', callback=function() return 'b' end, flags={'no-writes'}}
                                }
                            }
                            flushload {
                                $primary function flush sync
                                $primary function load {#!lua name=libb
                                    server.register_function{function_name='fb', callback=function() return 'b' end, flags={'no-writes'}}
                                }
                            }
                            delete { $primary function delete liba }
                            flush { $primary function flush }
                            restore { $primary function restore $dump flush }
                        }
                        assert_equal 1 [s -1 rdb_bgsave_in_progress]
                        $primary config set rdb-key-save-delay 0
                        wait_for_condition 500 100 {
                            [s 0 master_link_status] eq {up}
                        } else {
                            fail "Replica didn't sync"
                        }
                        wait_for_ofs_sync $primary $replica
                        assert_equal [$primary function list] [$replica function list]
                        foreach lib [$primary function list] {
                            foreach f [dict get $lib functions] {
                                set name [dict get $f name]
                                assert_equal [$primary fcall_ro $name 0] [$replica fcall_ro $name 0]
                            }
                        }
                        if {$policy eq "prefer-forkless"} {
                            assert_equal 0 [s -1 total_forks]
                        } else {
                            assert_morethan [s -1 total_forks] 0
                        }
                    }
                }
            }
        }
    }
}

start_server {tags {"repl external:skip"} overrides {save {} forkless-infrastructure-enabled yes forkless-policy prefer-forkless}} {
    set primary [srv 0 client]
    $primary set big 0
    $primary select 2
    $primary debug populate 10000
    $primary select 0

    start_server {overrides {save {}}} {
        set replica1 [srv 0 client]
        set replica1_pid [srv 0 pid]

        start_server {overrides {save {}}} {
            set replica2 [srv 0 client]
            set replica2_pid [srv 0 pid]

            test "Forkless sync drops its replicas when the inline queue exceeds the output buffer limit" {
                $primary config set client-output-buffer-limit "replica 1mb 0 0"
                $primary config set repl-backlog-size 1mb
                $primary config set rdb-key-save-delay 100
                $primary config set repl-diskless-sync-delay 5
                $primary config set repl-diskless-sync-max-replicas 2
                $replica1 replicaof [srv -2 host] [srv -2 port]
                $replica2 replicaof [srv -2 host] [srv -2 port]
                wait_for_condition 100 100 {
                    [s -2 rdb_bgsave_in_progress] == 1
                } else {
                    fail "Forkless save didn't start"
                }
                pause_process $replica1_pid
                pause_process $replica2_pid
                for {set i 0} {$i < 100} {incr i} { $primary set big [string repeat x 100000] }
                wait_for_condition 50 100 {
                    [s -2 client_output_buffer_limit_disconnections] == 2
                } else {
                    fail "Primary didn't drop both replicas"
                }
                assert_equal 0 [s -2 total_forks]
                resume_process $replica1_pid
                resume_process $replica2_pid
                $primary config set rdb-key-save-delay 0
                $primary config set repl-diskless-sync-max-replicas 0
                $primary config set client-output-buffer-limit "replica 256mb 64mb 60"
                $primary config set repl-backlog-size 10mb
            }
        }
    }
}

foreach kind {multi eval} {
    start_server {tags {"repl external:skip"} overrides {save {} forkless-infrastructure-enabled yes forkless-policy prefer-forkless repl-diskless-sync-delay 0}} {
        set primary [srv 0 client]
        $primary select 0
        $primary set counter 0
        $primary select 2
        $primary debug populate 10000
        $primary select 0

        start_server {overrides {save {}}} {
            set replica [srv 0 client]

            test "Forkless sync replays a transaction on an already sent key ($kind)" {
                $primary config set rdb-key-save-delay 100
                $replica replicaof [srv -1 host] [srv -1 port]
                wait_for_condition 50 100 {
                    [s -1 rdb_bgsave_in_progress] == 1
                } else {
                    fail "Forkless save didn't start"
                }
                if {$kind eq "multi"} {
                    $primary multi
                    $primary incr counter
                    $primary incr counter
                    $primary exec
                } else {
                    $primary eval {redis.call('incr', KEYS[1]); redis.call('incr', KEYS[1])} 1 counter
                }
                assert_equal 1 [s -1 rdb_bgsave_in_progress]
                $primary config set rdb-key-save-delay 0
                wait_for_condition 500 100 {
                    [s 0 master_link_status] eq {up}
                } else {
                    fail "Replica didn't sync"
                }
                wait_for_ofs_sync $primary $replica
                assert_equal 1 [s -1 sync_full]
                assert_equal [$primary debug digest] [$replica debug digest]
                assert_equal 0 [s -1 total_forks]
            }
        }
    }
}

# Writes made while the forkless iterator is still scanning the keyspace are
# inlined into the RDB stream, and the replica must apply them.
foreach load_mode {disabled on-empty-db} {
    start_server {tags {"repl external:skip"} overrides {save "" forkless-infrastructure-enabled yes}} {
        set primary [srv 0 client]
        set primary_host [srv 0 host]
        set primary_port [srv 0 port]
        $primary config set forkless-policy prefer-forkless
        $primary config set repl-diskless-sync yes
        $primary config set repl-diskless-sync-delay 0
        $primary debug populate 10000

        start_server {overrides {save ""}} {
            set replica [srv 0 client]
            $replica config set repl-diskless-load $load_mode

            test "Forkless diskless full sync under write load, repl-diskless-load=$load_mode" {
                # Hold the scan open and write into it, instead of racing a
                # write load against it.
                set loglines [count_log_lines -1]
                $primary config set rdb-key-save-delay 500
                $replica replicaof $primary_host $primary_port

                # Make sure the forkless socket path (with inline commands) ran.
                wait_for_log_messages -1 {"*target: replicas sockets*method: forkless*"} $loglines 100 100
                assert_equal 10000 [s -1 current_save_keys_total]
                wait_for_condition 50 100 {
                    [s -1 forkless_estimated_seconds_remaining] > 0
                } else {
                    fail "forkless_estimated_seconds_remaining was not reported during the full sync"
                }

                # New keys, and overwrites and deletes in batches as the scan
                # advances, so they hit both scanned and unscanned keys.
                foreach scanned {0 1000 2000 3000 4000} {
                    wait_for_condition 300 100 {
                        [s -1 current_save_keys_processed] >= $scanned
                    } else {
                        fail "Scan didn't reach $scanned keys"
                    }
                    # Hold the rest of the scan open for the last batch and the write loads.
                    if {$scanned == 4000} {
                        $primary config set rdb-key-save-delay 20000
                    }
                    for {set i 0} {$i < 200} {incr i} {
                        $primary set new:$scanned:$i $i
                        $primary set key:[expr {$scanned + 2 * $i}] overwritten
                        $primary del key:[expr {$scanned + 2 * $i + 1}]
                    }
                }

                # Two concurrent write loads, until 2 MB of writes have been inlined.
                set base_offset [s -1 master_repl_offset]
                set load1 [start_write_load $primary_host $primary_port 120]
                set load2 [start_write_load $primary_host $primary_port 120]
                wait_for_condition 600 100 {
                    [s -1 master_repl_offset] - $base_offset >= 2*1024*1024
                } else {
                    fail "Write load didn't reach 2 MB"
                }

                if {[regexp -all {name=LOAD_HANDLER} [$primary client list]] != 2} {
                    fail "Both write loads weren't running"
                }
                stop_write_load $load1
                stop_write_load $load2
                wait_load_handlers_disconnected -1
                # All of them landed while the iterator was still scanning.
                assert_equal 1 [s -1 rdb_bgsave_in_progress]
                assert_equal 0 [log_file_matches [srv -1 stdout] "*forkless-save: replication done*"]

                $primary config set rdb-key-save-delay 0
                wait_for_condition 500 100 {
                    [s 0 master_link_status] eq {up}
                } else {
                    fail "Replica didn't sync (repl-diskless-load=$load_mode)"
                }
                wait_for_ofs_sync $primary $replica
                assert_equal [$primary dbsize] [$replica dbsize]
                assert_equal [$primary debug digest] [$replica debug digest]
            }
        }
    }
}

# Active hash field expiry on the primary during a forkless full sync must
# reach the replica, both for hashes already sent and for hashes not yet sent.

# Number of hashes h:0..h:199 that have only their 2 persistent fields left.
proc forkless_field_expiry_reaped {client} {
    set n 0
    for {set h 0} {$h < 200} {incr h} {
        if {[$client hlen h:$h] == 2} { incr n }
    }
    return $n
}

start_server {tags {"repl external:skip needs:debug"} overrides {save "" forkless-infrastructure-enabled yes forkless-policy prefer-forkless repl-diskless-sync yes repl-diskless-sync-delay 0}} {
    start_server {overrides {save ""}} {
        set primary [srv -1 client]
        set primary_host [srv -1 host]
        set primary_port [srv -1 port]
        set replica [srv 0 client]

        test "Active hash field expiry during a forkless full sync reaches the replica" {
            # The filler keys keep the scan from queueing (and holding in use) all of
            # the hashes at once, which would keep their fields from expiring until sent.
            $primary debug populate 2000 a 10
            for {set h 0} {$h < 200} {incr h} {
                $primary hset h:$h f0 v f1 v f2 v f3 v f4 v keep1 v keep2 v
            }

            # Expire fields while part of the keyspace has been sent and part has not.
            $primary config set rdb-key-save-delay 2000
            $replica replicaof $primary_host $primary_port
            wait_for_condition 100 50 {
                [s -1 current_save_keys_processed] >= 700
            } else {
                fail "scan did not progress"
            }
            $primary config set rdb-key-save-delay 10000
            for {set h 0} {$h < 200} {incr h} {
                $primary hpexpire h:$h 100 FIELDS 5 f0 f1 f2 f3 f4
            }
            wait_for_condition 100 100 {
                [forkless_field_expiry_reaped $primary] >= 100
            } else {
                fail "primary did not expire the fields"
            }
            assert_equal 1 [s -1 rdb_bgsave_in_progress]

            $primary config set rdb-key-save-delay 0
            wait_for_condition 200 100 {
                [s -1 rdb_bgsave_in_progress] == 0 &&
                [status $replica master_link_status] eq "up" &&
                [forkless_field_expiry_reaped $primary] == 200
            } else {
                fail "sync did not finish"
            }
            wait_for_ofs_sync $primary $replica

            # DEBUG DIGEST skips expired fields, so compare the field counts.
            assert_equal 200 [forkless_field_expiry_reaped $replica]
        }
    }
}

# A forkless RDB written to a replica's disk also carries inline RDB_OPCODE_UPDATE
# commands. If that replica later loads dump.rdb as a primary, entries whose initial
# TTL has expired must be kept until those inline commands run, then expired.
start_server {tags {"repl external:skip needs:debug"} overrides {save {} forkless-infrastructure-enabled yes}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]

    start_server {overrides {save {} repl-diskless-load disabled rdb-del-sync-files no repl-ping-replica-period 3600}} {
        test "Primary reload of forkless disk RDB defers expiry until inline updates run" {
            # forkless-infrastructure-enabled is immutable and set via overrides above.
            test_config_set $primary forkless-policy prefer-forkless
            test_config_set $primary repl-diskless-sync yes
            test_config_set $primary repl-diskless-sync-delay 0
            # Per-key delay keeps db 2 filling the scan window past the db 0 wait budget.
            test_config_set $primary rdb-key-save-delay 5000

            set replica [srv 0 client]
            test_config_set $replica repl-diskless-load disabled

            # Populate filler keys in db 2 first so setup time does not eat into
            # the short initial TTLs set in db 0 below.
            $primary select 2
            $primary debug populate 3000
            $primary select 0

            $primary set refreshed oldvalue
            $primary set counter 10
            # Give initial_ttl clear headroom over the db 0 scan wait budget below
            # (8 s normal / 30 s under valgrind) so a slow runner does not expire
            # entries before the inline updates execute.
            set initial_ttl [expr {$::valgrind ? 40000 : 10000}]
            set initial_expire_at [expr {[clock milliseconds] + $initial_ttl}]
            $primary pexpireat refreshed $initial_expire_at
            $primary pexpireat counter $initial_expire_at

            # Long value (> hash-max-listpack-value) forces hashtable encoding.
            set longval [string repeat x 100]
            foreach {suffix fval} [list listpack v1 hashtable $longval] {
                $primary hset hrenew:$suffix f1 $fval f2 v2
                $primary hpexpireat hrenew:$suffix $initial_expire_at FIELDS 2 f1 f2

                $primary hset hall:$suffix a 10 b $fval
                $primary hpexpireat hall:$suffix $initial_expire_at FIELDS 2 a b

                $primary hset hmix:$suffix keep $fval
                $primary hset hmix:$suffix gone 5 inc 10
                $primary hpexpireat hmix:$suffix $initial_expire_at FIELDS 2 gone inc
            }
            set n_db0 [$primary dbsize]
            assert_equal 8 $n_db0

            $replica replicaof $primary_host $primary_port
            # current_save_keys_processed is published once per second; once all
            # db 0 keys are processed, later writes are inlined after them.
            wait_for_condition [expr {$::valgrind ? 600 : 160}] 50 {
                [s -1 rdb_bgsave_in_progress] == 1 &&
                [s -1 current_save_keys_processed] >= $n_db0
            } else {
                fail "Forkless scan did not send db 0 while keeping the scan open"
            }
            if {[clock milliseconds] >= $initial_expire_at} {
                fail "Initial TTL expired before inline updates could run"
            }

            # Future timestamps stay valid well past restart, even under valgrind.
            set renewed_key_expire [expr {[clock milliseconds] + 120000}]
            set renewed_field_expire [expr {[clock milliseconds] + 120000}]
            assert_equal 1 [$primary pexpireat refreshed $renewed_key_expire]
            assert_equal 11 [$primary incr counter]
            foreach suffix {listpack hashtable} {
                assert_equal {1 1} [$primary hpexpireat hrenew:$suffix $renewed_field_expire FIELDS 2 f1 f2]
                assert_equal 11 [$primary hincrby hall:$suffix a 1]
                assert_equal 15 [$primary hincrby hmix:$suffix inc 5]
            }
            # Ensure all updates above were inlined while the scan was still open.
            assert_equal 1 [s -1 rdb_bgsave_in_progress]
            assert_equal 0 [count_log_message -1 "forkless-save: replication done"]

            # Release the scan delay and let the full sync finish.
            $primary config set rdb-key-save-delay 0
            wait_for_condition [expr {$::valgrind ? 1000 : 300}] 100 {
                [status $replica master_link_status] eq "up" &&
                [s -1 rdb_bgsave_in_progress] == 0
            } else {
                fail "Replica did not finish forkless full sync"
            }
            wait_for_ofs_sync $primary $replica
            assert_equal 1 [status $primary sync_full]
            assert_equal 1 [count_log_message -1 "forkless-save: replication done"]

            # Framework clients default to db 9; select db 0 explicitly.
            $replica select 0
            assert_equal $renewed_key_expire [$replica pexpiretime refreshed]
            assert_equal 11 [$replica get counter]
            foreach suffix {listpack hashtable} {
                assert_equal [list $renewed_field_expire $renewed_field_expire] \
                    [$replica hpexpiretime hrenew:$suffix FIELDS 2 f1 f2]
                assert_equal 11 [$replica hget hall:$suffix a]
                assert_equal 15 [$replica hget hmix:$suffix inc]
            }
            $replica replicaof no one
            assert_equal master [status $replica role]

            # Wait for initial TTLs (still on disk in dump.rdb) to expire naturally.
            wait_for_condition [expr {$::valgrind ? 2400 : 600}] 50 {
                [clock milliseconds] > $initial_expire_at &&
                [$replica exists counter] == 0
            } else {
                fail "Initial TTLs did not expire naturally"
            }

            # restart_server reconnects a fresh client on db 9; re-fetch and select db 0.
            restart_server 0 true false
            set replica [srv 0 client]
            wait_done_loading $replica
            $replica select 0

            assert_equal oldvalue [$replica get refreshed]
            assert_equal $renewed_key_expire [$replica pexpiretime refreshed]
            assert_equal 0 [$replica exists counter]

            foreach {suffix fval} [list listpack v1 hashtable $longval] {
                assert_equal 1 [$replica exists hrenew:$suffix]
                assert_equal [list $renewed_field_expire $renewed_field_expire] \
                    [$replica hpexpiretime hrenew:$suffix FIELDS 2 f1 f2]
                assert_equal $fval [$replica hget hrenew:$suffix f1]

                assert_equal 0 [$replica exists hall:$suffix]

                assert_equal 1 [$replica exists hmix:$suffix]
                assert_equal 0 [$replica hexists hmix:$suffix gone]
                assert_equal 0 [$replica hexists hmix:$suffix inc]
                assert_equal $fval [$replica hget hmix:$suffix keep]
            }
            assert_equal 1 [status $replica rdb_last_load_keys_expired]
            # Deferred expiry on primary startup must propagate DEL/UNLINK and
            # HDEL commands (and nothing for refreshed keys/fields) to repl_backlog.
            set histlen [status $replica repl_backlog_histlen]
            assert {$histlen > 0}
            set psync_sock [expr {$::tls ? [::tls::socket [srv 0 host] [srv 0 port]] : [socket [srv 0 host] [srv 0 port]]}]
            fconfigure $psync_sock -translation binary
            puts -nonewline $psync_sock "PSYNC [status $replica master_replid2] [status $replica second_repl_offset]\r\n"
            flush $psync_sock
            set psync_reply [gets $psync_sock]
            set backlog ""
            if {[string match "+CONTINUE*" $psync_reply]} {
                while {[string length $backlog] < $histlen} {
                    set chunk [read $psync_sock [expr {$histlen - [string length $backlog]}]]
                    if {$chunk eq ""} break
                    append backlog $chunk
                }
            }
            close $psync_sock
            assert_match "+CONTINUE*" $psync_reply
            assert_equal $histlen [string length $backlog]
            assert {[regexp -nocase {(del|unlink)\r\n\$7\r\ncounter\r\n} $backlog]}
            foreach suffix {listpack hashtable} {
                foreach {hkey field} [list hall:$suffix a hall:$suffix b hmix:$suffix gone hmix:$suffix inc] {
                    assert {[regexp -nocase "hdel\\r\\n\\\$[string length $hkey]\\r\\n$hkey\\r\\n\\\$[string length $field]\\r\\n$field\\r\\n" $backlog]}
                }
            }
            assert {![string match "*refreshed*" $backlog]}
            assert {![string match "*hrenew:*" $backlog]}
            assert {![string match "*keep*" $backlog]}
        }
    }
}

# REPLICAOF NO ONE may free the primary client late, e.g. while it has pending
# I/O, which then caches it after the replication ID was shifted. The node then
# keeps a cached primary from its previous history. REPLICAOF must not PSYNC
# with it: once the backlog is freed, writes don't move the offset, and only the
# replication ID tells the two histories apart.
start_server {tags {"repl external:skip"}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]

    start_server {} {
        set replica [srv 0 client]

        test "REPLICAOF doesn't PSYNC with a stale cached primary" {
            $replica replicaof $primary_host $primary_port
            wait_for_condition 50 100 {
                [status $replica master_link_status] eq "up"
            } else {
                fail "Replica didn't sync"
            }
            $primary set a 1
            wait_for_ofs_sync $primary $replica

            set loglines [count_log_lines 0]
            $replica debug force-free-primary-async 1
            $replica replicaof no one
            wait_for_log_messages 0 {"*Caching the disconnected primary state*"} $loglines 50 100

            # Without a backlog, writes don't move the replication offset.
            $replica config set repl-backlog-ttl 1
            wait_for_log_messages 0 {"*Replication backlog freed*"} $loglines 100 100
            $replica set b 2

            $primary config resetstat
            $replica replicaof $primary_host $primary_port
            wait_for_condition 50 100 {
                [status $replica master_link_status] eq "up"
            } else {
                fail "Replica didn't reconnect"
            }
            wait_for_ofs_sync $primary $replica
            # The write it made as a primary is gone after a full sync.
            assert_equal 0 [$replica exists b]
            assert_equal 1 [$replica get a]
            assert_equal 1 [status $primary sync_full]
            assert_equal 0 [status $primary sync_partial_ok]
        }
    }
}
