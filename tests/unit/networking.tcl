source tests/support/cli.tcl

test {CONFIG SET port number} {
    start_server {} {
        if {$::tls} { set port_cfg tls-port} else { set port_cfg port }

        # available port
        set avail_port [find_available_port $::baseport $::portcount]
        set rd [valkey [srv 0 host] [srv 0 port] 0 $::tls]
        $rd CONFIG SET $port_cfg $avail_port
        $rd close
        set rd [valkey [srv 0 host] $avail_port 0 $::tls]
        $rd PING

        # already inuse port
        catch {$rd CONFIG SET $port_cfg $::test_server_port} e
        assert_match {*Unable to listen on this port*} $e
        $rd close

        # make sure server still listening on the previous port
        set rd [valkey [srv 0 host] $avail_port 0 $::tls]
        $rd PING
        $rd close
    }
} {} {external:skip}

test {CONFIG SET bind address} {
    start_server {} {
        # non-valid address
        catch {r CONFIG SET bind "999.999.999.999"} e
        assert_match {*Failed to bind to specified addresses*} $e

        # make sure server still bound to the previous address
        set rd [valkey [srv 0 host] [srv 0 port] 0 $::tls]
        $rd PING
        $rd close
    }
} {} {external:skip}

# Attempt to connect to host using a client bound to bindaddr,
# and return a non-zero value if successful within specified
# millisecond timeout, or zero otherwise.
proc test_loopback {host bindaddr timeout} {
    if {[exec uname] != {Linux}} {
        return 0
    }

    after $timeout set ::test_loopback_state timeout
    if {[catch {
        set server_sock [socket -server accept 0]
        set port [lindex [fconfigure $server_sock -sockname] 2] } err]} {
            return 0
    }

    proc accept {channel clientaddr clientport} {
        set ::test_loopback_state "connected"
        close $channel
    }

    if {[catch {set client_sock [socket -async -myaddr $bindaddr $host $port]} err]} {
        puts "test_loopback: Client connect failed: $err"
    } else {
        close $client_sock
    }

    vwait ::test_loopback_state
    close $server_sock

    return [expr {$::test_loopback_state == {connected}}]
}

test {CONFIG SET bind-source-addr} {
    if {[test_loopback 127.0.0.1 127.0.0.2 1000]} {
        start_server {} {
            start_server {} {
                set replica [srv 0 client]
                set master [srv -1 client]

                $master config set protected-mode no

                $replica config set bind-source-addr 127.0.0.2
                $replica replicaof [srv -1 host] [srv -1 port]

                wait_for_condition 50 100 {
                    [s 0 master_link_status] eq {up}
                } else {
                    fail "Replication not started."
                }

                assert_match {*ip=127.0.0.2*} [s -1 slave0]
            }
        }
    } else {
        if {$::verbose} { puts "Skipping bind-source-addr test." }
    }
} {} {external:skip}

start_server {config "minimal.conf" tags {"external:skip"}} {
    test {Default bind address configuration handling} {
        # Default is explicit and sane
        assert_equal "* -::*" [lindex [r CONFIG GET bind] 1]

        # CONFIG REWRITE acknowledges this as a default
        r CONFIG REWRITE
        assert_equal 0 [count_message_lines [srv 0 config_file] bind]

        # Removing the bind address works
        r CONFIG SET bind ""
        assert_equal "" [lindex [r CONFIG GET bind] 1]

        # No additional clients can connect
        catch {valkey_client} err
        assert_match {*connection refused*} $err

        # CONFIG REWRITE handles empty bindaddr
        r CONFIG REWRITE
        assert_equal 1 [count_message_lines [srv 0 config_file] bind]

        # Make sure we're able to restart
        restart_server 0 0 0 0

        # Make sure bind parameter is as expected and server handles binding
        # accordingly.
        # (it seems that valkeycli_exec behaves differently in RESP3, possibly
        # because CONFIG GET returns a dict instead of a list so valkey-cli emits
        # it in a single line)
        if {$::force_resp3} {
            assert_equal {{bind }} [valkeycli_exec 0 config get bind]
        } else {
            assert_equal {bind {}} [valkeycli_exec 0 config get bind]
        }
        catch {reconnect 0} err
        assert_match {*connection refused*} $err

        assert_equal {OK} [valkeycli_exec 0 config set bind *]
        reconnect 0
        r ping
    } {PONG}

    test {Protected mode works as expected} {
        # Get a non-loopback address of this instance for this test.
        set myaddr [get_nonloopback_addr]
        if {$myaddr != "" && ![string match {127.*} $myaddr]} {
            # Non-loopback client should fail by default
            set r2 [get_nonloopback_client]
            catch {$r2 ping} err
            assert_match {*DENIED*} $err
            $r2 close

            # Bind configuration should not matter
            assert_equal {OK} [r config set bind "*"]
            set r2 [get_nonloopback_client]
            catch {$r2 ping} err
            assert_match {*DENIED*} $err
            $r2 close

            # Setting a password should disable protected mode
            assert_equal {OK} [r config set requirepass "secret"]
            set r2 [valkey $myaddr [srv 0 "port"] 0 $::tls]
            assert_equal {OK} [$r2 auth secret]
            assert_equal {PONG} [$r2 ping]
            $r2 close

            # Clearing the password re-enables protected mode
            assert_equal {OK} [r config set requirepass ""]
            set r2 [valkey $myaddr [srv 0 "port"] 0 $::tls]
            assert_match {*DENIED*} $err
            $r2 close

            # Explicitly disabling protected-mode works
            assert_equal {OK} [r config set protected-mode no]
            set r2 [valkey $myaddr [srv 0 "port"] 0 $::tls]
            assert_equal {PONG} [$r2 ping]
            $r2 close
        }
    }
}

start_server {config "minimal.conf" tags {"external:skip"} overrides {enable-debug-command {yes}}} {
    set server_pid [s process_id]
    # Skip if non io-threads mode - as it is relevant only for io-threads mode
    if {[r config get io-threads] ne "io-threads 1"} {
        test {prefetch works as expected when killing a client from the middle of prefetch commands batch} {
            # Create 16 (prefetch batch size) +1 clients
            for {set i 0} {$i < 16} {incr i} {
                set rd$i [valkey_deferring_client]
            }

            # set a key that will be later be prefetch
            r set a 0

            # Get the client ID of rd4
            $rd4 client id
            set rd4_id [$rd4 read]

            # Create a batch of commands by suspending the server for a while
            # before responding to the first command
            pause_process $server_pid

            # The first client will kill the fourth client
            $rd0 client kill id $rd4_id

            # Send set commands for all clients except the first
            for {set i 1} {$i < 16} {incr i} {
                [set rd$i] set a $i
                [set rd$i] flush
            }

            # Resume the server
            resume_process $server_pid

            # Read the results
            assert_equal {1} [$rd0 read]
            catch {$rd4 read} err
            assert_match {I/O error reading reply} $err

            # verify the prefetch stats are as expected
            set info [r info stats]
            set prefetch_entries [getInfoProperty $info io_threaded_total_prefetch_entries]
            assert_range $prefetch_entries 2 15; # With slower machines, the number of prefetch entries can be lower
            set prefetch_batches [getInfoProperty $info io_threaded_total_prefetch_batches]
            assert_range $prefetch_batches 1 7; # With slower machines, the number of batches can be higher

            # Verify the final state
            $rd15 get a
            assert_equal {OK} [$rd15 read]
            assert_equal {15} [$rd15 read]
        }

        # A queued command whose argc violates its arity used to be handed to
        # getKeysFromCommand() by the prefetch path, which assumes the arity check
        # has already passed. GET with argc 1 panicked on the legacy range spec;
        # EVAL and MIGRATE read past the end of argv.
        test {Pipelined commands with bad arity do not reach the key prefetcher} {
            set rd [valkey_deferring_client]

            # Suspend the server so the whole pipeline arrives in a single read and
            # is parsed into the client's command queue, which is the path that
            # skipped the arity check.
            pause_process $server_pid
            $rd ping
            $rd get
            $rd eval x
            $rd migrate a b
            $rd flush
            resume_process $server_pid

            assert_equal {PONG} [$rd read]
            assert_error "ERR wrong number of arguments*" {$rd read}
            assert_error "ERR wrong number of arguments*" {$rd read}
            assert_error "ERR wrong number of arguments*" {$rd read}
            $rd close

            assert_equal {PONG} [r ping]
        }

        test {prefetch works as expected when changing the batch size while executing the commands batch} {
            # Create 16 (default prefetch batch size) clients
            for {set i 0} {$i < 16} {incr i} {
                set rd$i [valkey_deferring_client]
            }

            # Create a batch of commands by suspending the server for a while
            # before responding to the first command
            pause_process $server_pid

            # Send set commands for all clients the 5th client will change the prefetch batch size
            for {set i 0} {$i < 16} {incr i} {
                if {$i == 4} {
                    [set rd$i] config set prefetch-batch-max-size 1
                }
                [set rd$i] set a $i
                [set rd$i] flush
            }
            # Resume the server
            resume_process $server_pid
            # Read the results
            for {set i 0} {$i < 16} {incr i} {
                assert_equal {OK} [[set rd$i] read]
            }
            
            # assert the configured prefetch batch size was changed
            assert {[r config get prefetch-batch-max-size] eq "prefetch-batch-max-size 1"}
        }
          
        test {no prefetch when the batch size is set to 0} {
            # set the batch size to 0
            r config set prefetch-batch-max-size 0
            # save the current value of prefetch entries
            set info [r info stats]
            set prefetch_entries [getInfoProperty $info io_threaded_total_prefetch_entries]
            
            # Create 16 (default prefetch batch size) clients
            for {set i 0} {$i < 16} {incr i} {
                set rd$i [valkey_deferring_client]
            }

            # Create a batch of commands by suspending the server for a while
            # before responding to the first command
            pause_process $server_pid

            # Send set commands for all clients
            for {set i 0} {$i < 16} {incr i} {
                [set rd$i] set a $i
                [set rd$i] flush
            }

            # Resume the server
            resume_process $server_pid

            # Read the results
            for {set i 0} {$i < 16} {incr i} {
                assert_equal {OK} [[set rd$i] read]
            }
            
            # assert the prefetch entries did not change
            set info [r info stats]
            set new_prefetch_entries [getInfoProperty $info io_threaded_total_prefetch_entries]
            assert_equal $prefetch_entries $new_prefetch_entries
      }

      start_server {} {
            test {replicas writes are offloaded to IO threads} {
                set primary [srv -1 client]
                set primary_host [srv -1 host]
                set primary_port [srv -1 port]
    
                set replica [srv 0 client]
                $replica replicaof $primary_host $primary_port
    
                wait_for_condition 500 100 {
                    [s 0 master_link_status] eq {up}
                } else {
                    fail "Replication not started."
                }
                
                # get the current io_threaded_writes_processed
                set info [$primary info stats]
                set io_threaded_writes_processed [getInfoProperty $info io_threaded_writes_processed]
                
                # Send a write command to the primary
                $primary set a 1
    
                # Wait for the write to be propagated to the replica
                wait_for_condition 50 100 {
                    [$replica get a] eq {1}
                } else {
                    fail "Replication not propagated."
                }
                
                # Get the new io_threaded_writes_processed
                set info [$primary info stats]
                set new_io_threaded_writes_processed [getInfoProperty $info io_threaded_writes_processed]
                # Assert new is old + 3, 3 for the write to the info-client, set-client and to the replica.
                assert {$new_io_threaded_writes_processed >= $io_threaded_writes_processed + 3} ;
    
                # Verify the write was propagated to the replica
                assert_equal {1} [$replica get a]
            }
        }
    }
}

# Skipped under valgrind (this branch has no valgrind:skip tag).
if {!$::valgrind} {
    # events-per-io-thread 0 offloads all events to the I/O threads, so the
    # commands sent while the server is paused are read by the I/O threads and
    # go through the prefetch batch.
    start_server {config "minimal.conf" tags {"scripting" "external:skip"} overrides {io-threads 5 events-per-io-thread 0 busy-reply-threshold 1}} {
        # Use a long-running Lua script to reproduce the crash when disabling
        # prefetching. See PR 4803 for other affected scenarios.
        test {Disabling prefetching during reentrant batch processing does not free an active batch} {
            set server_pid [s process_id]

            set cfg [valkey_deferring_client]
            set ev [valkey_deferring_client]
            set rds {}
            for {set i 0} {$i < 16} {incr i} {
                lappend rds [valkey_deferring_client]
            }

            for {set round 0} {$round < 50} {incr round} {
                if {[catch {r config set prefetch-batch-max-size 16} res]} {
                    fail "server is gone at round $round: $res"
                }
                assert_equal {OK} $res

                pause_process $server_pid

                [lindex $rds 0] get a
                $cfg config set prefetch-batch-max-size 0
                $ev eval {local x = 0 for i=1,2000000 do x = x + i end return x} 0
                foreach rd [lrange $rds 1 end] {
                    $rd get a
                }

                resume_process $server_pid
                assert_equal 2000001000000 [$ev read]

                if {[catch {$cfg read} res]} {
                    assert_match "BUSY*" $res
                } else {
                    assert_equal {OK} $res
                }
                foreach rd $rds {
                    if {[catch {$rd read} res]} {
                        assert_match "BUSY*" $res
                    } else {
                        assert_equal {} $res
                    }
                }
            }

            foreach rd [list $cfg $ev {*}$rds] {
                $rd close
            }
            assert_equal {PONG} [r ping]
        }
    }

    start_server {config "minimal.conf" tags {"scripting" "external:skip"} overrides {enable-debug-command {yes} io-threads 2 events-per-io-thread 0 busy-reply-threshold 10}} {
        test {Command batched behind a busy script is served while the script runs} {
            set server_pid [s process_id]
            set rd_sleep [valkey_deferring_client]
            set rd_script [valkey_deferring_client]
            set rd_ping [valkey_deferring_client]

            set errcode [catch {
                # The single IO thread finishes both reads while DEBUG SLEEP holds the
                # main thread, so the script and the PING land in one command batch.
                pause_process $server_pid
                $rd_sleep debug sleep 0.1
                $rd_script eval {while true do end} 0
                $rd_ping ping
                resume_process $server_pid
                assert_equal {OK} [$rd_sleep read]

                wait_for_condition 50 100 {
                    [catch {r ping} e] == 1
                } else {
                    fail "Script did not become busy."
                }
                r script kill
                assert_error {ERR*killed by user*} {$rd_script read}
                # A PONG means the PING waited for the script to end.
                assert_error {BUSY*} {$rd_ping read}
            } errmsg options]

            # Clean up even on failure (this branch has no test_defer), so the
            # endless script never outlives the test.
            catch {r script kill}
            $rd_sleep close
            $rd_script close
            $rd_ping close
            if {$errcode} {
                return -options $options $errmsg
            }
        }
    }
}

# logreqres:skip because the req-res logger cannot read replies built with copy avoidance.
start_server {tags {"logreqres:skip"}} {
    test {MGET with 343+ empty RAW strings does not overflow the iov prefix buffer} {
        # writevToClient sizes its per-call prefix array as iovmax/3+1,
        # assuming each bulk string costs 3 iov entries (prefix, data, CRLF).
        # An empty RAW string costs only 2: addPlainBufferToReplyIOV skips
        # the zero-length data iov, so 343 or more empty strings overflow
        # the array and corrupt the adjacent iov_arr on the stack.
        #
        # Setting min-io-threads-avoid-copy-reply to 1 enables copy avoidance
        # on the default single-threaded server so the test does not need
        # io-threads 7. SET creates an EMBSTR object; APPEND on the existing
        # key calls dbUnshareStringValue which converts it to RAW encoding.
        set orig [lindex [r config get min-io-threads-avoid-copy-reply] 1]
        r config set min-io-threads-avoid-copy-reply 1

        set keys {}
        for {set i 0} {$i < 343} {incr i} {
            r set "{k:iov}:$i" ""
            r append "{k:iov}:$i" ""
            lappend keys "{k:iov}:$i"
        }

        # Before the fix, the overflow writes past the prefix array into
        # adjacent stack data. Under ASAN this is caught directly; on a
        # plain build the corrupted iov entries typically cause writev to
        # return EFAULT and drop this connection.
        set results [r mget {*}$keys]
        r config set min-io-threads-avoid-copy-reply $orig

        assert_equal 343 [llength $results]
        foreach val $results {
            assert_equal {} $val
        }
    }
}
