# Several replicas connecting to a primary at once, across diskless, dual-channel and forkless
# settings (moved out of replication.tcl so it runs in parallel with the rest of it).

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
