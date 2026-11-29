set testmodule [file normalize tests/modules/pausetest.so]

# Synchronous module writes invoked by the transaction that issued CLIENT
# PAUSE follow the same transaction-local exemption as native writes. Each API
# mutates an observable key so both the primary and replica can be checked.
start_server {tags {"modules needs:repl"}} {
    r module load $testmodule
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
