set testmodule [file normalize tests/modules/pausetest.so]

# Run cmds inside MULTI; CLIENT PAUSE 10000 WRITE; ...; EXEC and return the
# EXEC reply. The pause is lifted before the reply is checked.
proc pausetest_paused_exec {client cmds} {
    $client MULTI
    $client CLIENT PAUSE 10000 WRITE
    foreach cmd $cmds {
        $client {*}$cmd
    }
    set exec_failed [catch {$client EXEC} exec_reply]
    $client CLIENT UNPAUSE
    if {$exec_failed} {
        fail "EXEC failed: $exec_reply"
    }
    return $exec_reply
}

# Start MULTI; [CLIENT PAUSE 100000 WRITE]; EVAL <500 ms loop>; EXEC on a new
# client of the primary (server level $level), and wait until the primary
# replies BUSY. Commands with the allow-busy flag can then run while the
# transaction is busy. Call pausetest_finish_busy_exec afterwards.
proc pausetest_start_busy_exec {primary pause {level -1}} {
    set rd [valkey_deferring_client $level]
    $rd MULTI
    $rd read
    if {$pause} {
        $rd CLIENT PAUSE 100000 WRITE
        $rd read
    }
    $rd EVAL {
        local start = server.call('TIME')
        local start_us = start[1] * 1000000 + start[2]
        while true do
            local now = server.call('TIME')
            if (now[1] * 1000000 + now[2]) - start_us > 500000 then break end
        end
        return 1
    } 0
    $rd read
    $rd EXEC
    wait_for_condition 200 10 {
        [catch {$primary PING} err] && [string match {*BUSY*} $err]
    } else {
        fail "EXEC did not become busy"
    }
    return $rd
}

proc pausetest_finish_busy_exec {primary rd} {
    catch {$rd read}
    $rd close
    $primary CLIENT UNPAUSE
}

# Module writes made as part of the transaction that issued CLIENT PAUSE
# propagate like its native writes, and writes from anywhere else stay
# rejected. The replica shows what the primary propagated.
start_server {tags {"modules needs:repl"}} {
    r module load $testmodule
    r config set busy-reply-threshold 100
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]

    start_server {} {
        set replica [srv 0 client]
        $replica module load $testmodule
        $replica replicaof $primary_host $primary_port
        wait_for_condition 50 100 {
            [string match {*master_link_status:up*} [$replica info replication]]
        } else {
            fail "Replica did not connect"
        }

        foreach {apiname cmdname} {
            Call CALL_NOW
            Replicate REPLICATE_NOW
            ReplicateVerbatim VERBATIM_NOW
        } {
            foreach pause_mode {WRITE ALL} {
                test "VM_$apiname succeeds after CLIENT PAUSE $pause_mode inside EXEC" {
                    set key "pause_txn_[string tolower $apiname]_[string tolower $pause_mode]"
                    # CLIENT PAUSE ALL blocks every client, including a CLIENT
                    # UNPAUSE, so it uses a short timeout and is left to expire.
                    # CLIENT PAUSE WRITE does not block CLIENT UNPAUSE, so it is
                    # lifted right after EXEC.
                    set pause_ms [expr {$pause_mode eq "ALL" ? 500 : 10000}]

                    $primary MULTI
                    $primary CLIENT PAUSE $pause_ms $pause_mode
                    $primary PAUSETEST.$cmdname $key value
                    # Lift the pause before checking the reply, so a failed
                    # command does not leave the primary paused for later tests.
                    set exec_failed [catch {$primary EXEC} exec_reply]
                    if {$pause_mode eq "WRITE"} {
                        $primary CLIENT UNPAUSE
                    }

                    if {$exec_failed} {
                        fail "EXEC failed: $exec_reply"
                    }
                    assert_equal {OK OK} $exec_reply
                    assert_equal value [$primary GET $key]
                    wait_for_condition 50 20 {
                        [$replica GET $key] eq "value"
                    } else {
                        fail "VM_$apiname did not replicate during transaction-local pause"
                    }
                }
            }
        }

        # A keyspace notification handler fired by a write inside the pausing
        # EXEC runs in the executing client's context, so its replicated
        # writes are allowed and reach the replica, like the write itself.
        foreach {apiname prefix counter} {
            Call pausetest_ksn: pausetest_ksn_counter
            Replicate pausetest_ksnrep: pausetest_ksnrep_counter
        } {
            foreach pause_mode {WRITE ALL} {
                test "Keyspace notification VM_$apiname succeeds after CLIENT PAUSE $pause_mode inside EXEC" {
                    set key "$prefix[string tolower $pause_mode]"
                    $primary DEL $counter
                    set pause_ms [expr {$pause_mode eq "ALL" ? 500 : 10000}]

                    $primary MULTI
                    $primary CLIENT PAUSE $pause_ms $pause_mode
                    $primary SET $key value
                    set exec_failed [catch {$primary EXEC} exec_reply]
                    if {$pause_mode eq "WRITE"} {
                        $primary CLIENT UNPAUSE
                    }

                    if {$exec_failed} {
                        fail "EXEC failed: $exec_reply"
                    }
                    assert_equal {OK OK} $exec_reply
                    assert_equal 1 [$primary GET $counter]
                    wait_for_condition 50 20 {
                        [$replica GET $key] eq "value" && [$replica GET $counter] eq "1"
                    } else {
                        fail "Keyspace notification VM_$apiname did not replicate during transaction-local pause"
                    }
                }
            }
        }

        # Writes made by nested calls of the pausing transaction are part of
        # it too: a module command run through VM_Call, and Lua server.call().
        test "Nested module command succeeds after CLIENT PAUSE inside EXEC" {
            assert_equal {OK OK} [pausetest_paused_exec $primary {{PAUSETEST.NESTED_NOW pause_nested value}}]
            wait_for_ofs_sync $primary $replica
            assert_equal value [$replica GET pause_nested]
        }

        foreach {name script} {
            native {return server.call('SET', KEYS[1], 'value')}
            module {return server.call('PAUSETEST.VERBATIM_NOW', KEYS[1], 'value')}
        } {
            test "Script $name write succeeds after CLIENT PAUSE inside EXEC" {
                set key "pause_script_$name"
                assert_equal {OK OK} [pausetest_paused_exec $primary [list [list EVAL $script 1 $key]]]
                wait_for_ofs_sync $primary $replica
                assert_equal value [$replica GET $key]
            }
        }

        # Server event handlers fired by the transaction's own commands are
        # part of it as well.
        test "Disconnect event write from CLIENT KILL succeeds after CLIENT PAUSE inside EXEC" {
            set victim [valkey_client -1]
            set victim_id [$victim CLIENT ID]
            $primary DEL pausetest_hook_counter
            $primary PAUSETEST.ARM_HOOK disconnect
            pausetest_paused_exec $primary [list [list CLIENT KILL ID $victim_id]]
            catch {$victim close}
            assert_equal OK [$primary PAUSETEST.HOOK_RESULT]
            wait_for_ofs_sync $primary $replica
            assert_equal 1 [$replica GET pausetest_hook_counter]
        }

        # The exception covers only the transaction that paused replica
        # traffic itself. Writes from anywhere else stay rejected.
        test "Module write in a pausing EXEC is rejected while another client's pause is active" {
            set other [valkey_client -1]
            $other CLIENT PAUSE 60000 WRITE
            set offset_before [status $primary master_repl_offset]
            $primary MULTI
            $primary CLIENT PAUSE 1000 WRITE
            $primary PAUSETEST.WRITE_NOFLAGS CALL pause_preexisting
            set exec_failed [catch {$primary EXEC} exec_reply]
            set offset_after [status $primary master_repl_offset]
            $other CLIENT UNPAUSE
            $other close

            if {$exec_failed} {
                fail "EXEC failed: $exec_reply"
            }
            assert_equal {OK REJECTED} $exec_reply
            assert_equal $offset_before $offset_after
        }

        test "Another client's module write is rejected during CLIENT PAUSE WRITE" {
            set other [valkey_client -1]
            $other CLIENT PAUSE 60000 WRITE
            set res [$primary PAUSETEST.WRITE_NOFLAGS CALL pause_other_client]
            $other CLIENT UNPAUSE
            $other close
            assert_equal REJECTED $res
        }

        test "Thread-safe context write is rejected after CLIENT PAUSE inside EXEC" {
            assert_equal OK [$primary PAUSETEST.TSC_INCR pause_tsc_unpaused]
            assert_equal {OK REJECTED} [pausetest_paused_exec $primary {{PAUSETEST.TSC_INCR pause_tsc}}]
        }

        test "Another client's module write succeeds during a busy EXEC that did not pause" {
            set rd [pausetest_start_busy_exec $primary 0]
            set res [$primary PAUSETEST.WRITE_NOFLAGS CALL pause_busy_unpaused]
            pausetest_finish_busy_exec $primary $rd
            assert_equal OK $res
        }

        foreach apiname {Call Replicate} {
            test "Another client's VM_$apiname is rejected during a busy EXEC that paused" {
                set key "pause_busy_[string tolower $apiname]"
                set rd [pausetest_start_busy_exec $primary 1]
                set res [$primary PAUSETEST.WRITE_NOFLAGS $apiname $key]
                pausetest_finish_busy_exec $primary $rd
                wait_for_ofs_sync $primary $replica
                assert_equal REJECTED $res
                assert_equal 0 [$replica EXISTS $key]
            }
        }

        test "Connect event write is rejected during a busy EXEC that paused" {
            set rd [pausetest_start_busy_exec $primary 1]
            $primary PAUSETEST.ARM_HOOK connect
            # Send a command so the connection is set up while the transaction
            # is busy, including the TLS handshake when TLS is enabled.
            set conn [valkey_deferring_client_by_addr $primary_host $primary_port]
            $conn PING
            wait_for_condition 100 10 {
                [$primary PAUSETEST.HOOK_RESULT] ne "NONE"
            } else {
                fail "Connect event did not fire"
            }
            set res [$primary PAUSETEST.HOOK_RESULT]
            $conn close
            pausetest_finish_busy_exec $primary $rd
            assert_equal REJECTED $res
        }

        test "Another client's CLIENT PAUSE during a busy EXEC does not exempt its own write" {
            set rd [pausetest_start_busy_exec $primary 0]
            set res [$primary PAUSETEST.PAUSE_INCR pause_busy_pauser]
            pausetest_finish_busy_exec $primary $rd
            wait_for_ofs_sync $primary $replica
            assert_equal REJECTED $res
            assert_equal 0 [$replica EXISTS pause_busy_pauser]
        }
    }
}

# A pause that another part of the server sets while the transaction is busy
# is not the transaction's own: here the cluster bus handles a manual failover
# request from the replica.
start_cluster 1 1 [list tags [list modules external:skip cluster] overrides [list loadmodule $testmodule busy-reply-threshold 100]] {
    test "Module write is rejected during a busy EXEC when a manual failover pauses writes" {
        wait_for_condition 50 100 {
            [string match {*master_link_status:up*} [R 1 info replication]]
        } else {
            fail "Replica did not connect"
        }
        set primary [Rn 0]
        set rd [pausetest_start_busy_exec $primary 0 0]
        R 1 CLUSTER FAILOVER
        wait_for_condition 50 10 {
            [$primary PAUSETEST.AVOIDTRAFFIC] == 1
        } else {
            fail "Manual failover did not pause the primary"
        }
        set res [$primary PAUSETEST.WRITE_NOFLAGS CALL pause_failover]
        pausetest_finish_busy_exec $primary $rd
        assert_equal REJECTED $res
    }
}

# Each timer test gets its own server pair since the crash kills the server.

# Map each API to its command suffix (differs from the VM_ name for verbatim)
# and expected result: VM_Call rejects with a NULL reply, VM_Replicate* error.
foreach {apiname cmdsuffix expected} {
    Call CALL NULL
    Replicate REPLICATE ERROR
    ReplicateVerbatim VERBATIM ERROR
} {
    start_server {tags {"modules needs:repl"}} {
        r module load $testmodule
        set primary [srv 0 client]
        set primary_host [srv 0 host]
        set primary_port [srv 0 port]

        start_server {} {
            set replica [srv 0 client]
            $replica replicaof $primary_host $primary_port
            wait_for_condition 50 100 {
                [string match {*master_link_status:up*} [$replica info replication]]
            } else {
                fail "Replica did not connect"
            }

            test "VM_$apiname write returns error during CLIENT PAUSE WRITE with replica" {
                # TIMER_* is not a write command, so it can be scheduled after the
                # pause; the write runs inside the timer callback while paused.
                $primary CLIENT PAUSE 60000 WRITE
                $primary PAUSETEST.TIMER_$cmdsuffix 1
                # Without fix: server crashes (assertion in propagateNow)
                # With fix: the write is rejected (result != OK)
                wait_for_condition 50 20 {
                    [$primary PAUSETEST.GET_RESULT] ne "NONE"
                } else {
                    fail "Timer result not ready"
                }
                set result [$primary PAUSETEST.GET_RESULT]
                $primary CLIENT UNPAUSE
                assert_equal $expected $result
            }
        }
    }
}

start_server {tags {"modules needs:repl"}} {
    r module load $testmodule
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]

    start_server {} {
        set replica [srv 0 client]
        $replica replicaof $primary_host $primary_port
        wait_for_condition 50 100 {
            [string match {*master_link_status:up*} [$replica info replication]]
        } else {
            fail "Replica did not connect"
        }

        test {Module timer VM_Call succeeds when not paused} {
            $primary PAUSETEST.TIMER_CALL 1
            wait_for_condition 50 20 {
                [$primary PAUSETEST.GET_RESULT] ne "NONE"
            } else {
                fail "Timer result not ready"
            }
            set result [$primary PAUSETEST.GET_RESULT]
            assert_equal "OK" $result
        }
    }
}
