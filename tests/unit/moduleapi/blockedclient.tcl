set testmodule [file normalize tests/modules/blockedclient.so]

start_server {tags {"modules"}} {
    r module load $testmodule

    test {Locked GIL acquisition} {
        assert_match "OK" [r acquire_gil]
    }

    test {Locked GIL acquisition during multi} {
    	r multi
    	r acquire_gil
    	assert_equal {{Blocked client is not supported inside multi}} [r exec]
    }

    test {Locked GIL acquisition from RM_Call} {
    	assert_equal {Blocked client is not allowed} [r do_rm_call acquire_gil]
    }

    test {Blocking command are not block the client on RM_Call} {
    	r lpush l test
    	assert_equal [r do_rm_call blpop l 0] {l test}
    	
    	r lpush l test
    	assert_equal [r do_rm_call brpop l 0] {l test}
    	
    	r lpush l1 test
    	assert_equal [r do_rm_call brpoplpush l1 l2 0] {test}
    	assert_equal [r do_rm_call brpop l2 0] {l2 test}

    	r lpush l1 test
    	assert_equal [r do_rm_call blmove l1 l2 LEFT LEFT 0] {test}
    	assert_equal [r do_rm_call brpop l2 0] {l2 test}

    	r ZADD zset1 0 a 1 b 2 c
    	assert_equal [r do_rm_call bzpopmin zset1 0] {zset1 a 0}
    	assert_equal [r do_rm_call bzpopmax zset1 0] {zset1 c 2}

    	r xgroup create s g $ MKSTREAM
    	r xadd s * foo bar
    	assert {[r do_rm_call xread BLOCK 0 STREAMS s 0-0] ne {}}
    	assert {[r do_rm_call xreadgroup group g c BLOCK 0 STREAMS s >] ne {}}

    	assert {[r do_rm_call blpop empty_list 0] eq {}}
        assert {[r do_rm_call brpop empty_list 0] eq {}}
        assert {[r do_rm_call brpoplpush empty_list1 empty_list2 0] eq {}}
        assert {[r do_rm_call blmove empty_list1 empty_list2 LEFT LEFT 0] eq {}}
        
        assert {[r do_rm_call bzpopmin empty_zset 0] eq {}}
        assert {[r do_rm_call bzpopmax empty_zset 0] eq {}}
       
        r xgroup create empty_stream g $ MKSTREAM
        assert {[r do_rm_call xread BLOCK 0 STREAMS empty_stream $] eq {}}
        assert {[r do_rm_call xreadgroup group g c BLOCK 0 STREAMS empty_stream >] eq {}}

    }

    test {Monitor disallow inside RM_Call} {
        set e {}
        catch {
            r do_rm_call monitor
        } e
        set e
    } {*ERR*DENY BLOCKING*}

    test {subscribe disallow inside RM_Call} {
        set e {}
        catch {
            r do_rm_call subscribe x
        } e
        set e
    } {*ERR*DENY BLOCKING*}

    test {RM_Call from blocked client} {
        r hset hash foo bar
        r do_bg_rm_call hgetall hash
    } {foo bar}

    test {RM_Call from blocked client with script mode} {
        r do_bg_rm_call_format S hset k foo bar
    } {1}

    test {RM_Call from blocked client with oom mode} {
        r config set maxmemory 1
        # will set server.pre_command_oom_state to 1
        assert_error {OOM command not allowed*} {r hset hash foo bar}
        r config set maxmemory 0
        # now its should be OK to call OOM commands
        r do_bg_rm_call_format M hset k1 foo bar
    } {1} {needs:config-maxmemory}

    test {RESP version carries through to blocked client} {
        for {set client_proto 2} {$client_proto <= 3} {incr client_proto} {
            if {[lsearch $::denytags "resp3"] >= 0} {
                if {$client_proto == 3} {continue}
            } elseif {$::force_resp3} {
                if {$client_proto == 2} {continue}
            }
            r hello $client_proto
            r readraw 1
            set ret [r do_fake_bg_true]
            if {$client_proto == 2} {
                assert_equal $ret {:1}
            } else {
                assert_equal $ret "#t"
            }
            r readraw 0
            r hello 2
        }
    }

    test {RESP3 Pub/Sub client can be blocked by a module command} {
        if {[lsearch $::denytags "resp3"] >= 0} {
            error "skipped:resp3 denied"
        }
        set rd [valkey_client]
        $rd hello 3
        $rd readraw 1
        assert_equal {#t} [$rd do_fake_bg_true]
        $rd readraw 0
        assert_equal {subscribe foo 1} [$rd subscribe foo]
        $rd readraw 1
        assert_equal {#t} [$rd do_fake_bg_true]
        $rd close
    }

foreach call_type {nested normal} {
    test "Busy module command - $call_type" {
        set busy_time_limit 50
        set old_time_limit [lindex [r config get busy-reply-threshold] 1]
        r config set busy-reply-threshold $busy_time_limit
        set rd [valkey_deferring_client]

        # run command that blocks until released
        set start [clock clicks -milliseconds]
        if {$call_type == "nested"} {
            $rd do_rm_call slow_fg_command 0
        } else {
            $rd slow_fg_command 0
        }
        $rd flush

        # send another command after the blocked one, to make sure we don't attempt to process it
        $rd ping
        $rd flush
        after 100
        # make sure we get BUSY error, and that we didn't get it too early
        assert_error {*BUSY Slow module operation*} {r ping}
        assert_morethan_equal [expr [clock clicks -milliseconds]-$start] $busy_time_limit

        # abort the blocking operation
        r stop_slow_fg_command
        wait_for_condition 50 100 {
            [catch {r ping} e] == 0
        } else {
            fail "Failed waiting for busy command to end"
        }
        assert_equal [$rd read] "1"
        assert_equal [$rd read] "PONG"

        # run command that blocks for 200ms
        set start [clock clicks -milliseconds]
        if {$call_type == "nested"} {
            $rd do_rm_call slow_fg_command 200000
        } else {
            $rd slow_fg_command 200000
        }
        $rd flush
        after 10 ;# try to make sure the server started running the command before we proceed

        # make sure we didn't get BUSY error, it simply blocked till the command was done
        r ping
        assert_morethan_equal [expr [clock clicks -milliseconds]-$start] 200
        $rd read

        $rd close
        r config set busy-reply-threshold $old_time_limit
    }
}

    # Cleanup after each test that runs slow_fg_command 0, so a failed test
    # does not leave it yielding. Stop it, wait for it to end, then clear the
    # stop in case it arrived while nothing ran, so the next slow_fg_command
    # does not return at once.
    proc release_busy_slow_fg_command {} {
        r stop_slow_fg_command
        wait_for_condition 50 100 {
            [catch {r ping}] == 0
        } else {
            fail "Failed waiting for busy command to end"
        }
        r reset_slow_fg_command
    }

    test {Busy module command called from a script} {
        test_config_set r busy-reply-threshold 50
        set rd [valkey_deferring_client]
        test_defer [list $rd close]
        test_defer release_busy_slow_fg_command

        # The script is not timed out, but the module command it calls yields
        # and lets the server serve other clients until it is released.
        $rd eval {return redis.call('slow_fg_command', 0)} 0
        $rd flush
        wait_for_condition 50 100 {
            [catch {r ping} e] == 1 && [string match {*BUSY Slow module operation*} $e]
        } else {
            fail "Busy module command didn't make PING return BUSY: $e"
        }

        # abort the blocking operation
        r stop_slow_fg_command
        wait_for_condition 50 100 {
            [catch {r ping} e] == 0
        } else {
            fail "Failed waiting for busy command to end"
        }
        assert_equal [$rd read] "1"
    }

    test {Busy module command called from MULTI/EXEC} {
        test_config_set r busy-reply-threshold 50
        set rd [valkey_deferring_client]
        test_defer [list $rd close]
        test_defer release_busy_slow_fg_command

        # The module command yields inside EXEC and lets the server serve
        # other clients until it is released.
        $rd multi
        assert_equal [$rd read] OK
        $rd slow_fg_command 0
        assert_equal [$rd read] QUEUED
        $rd set mk mv
        assert_equal [$rd read] QUEUED
        $rd exec
        $rd flush
        wait_for_condition 50 100 {
            [catch {r ping} e] == 1 && [string match {*BUSY Slow module operation*} $e]
        } else {
            fail "Busy module command didn't make PING return BUSY: $e"
        }

        # abort the blocking operation
        r stop_slow_fg_command
        wait_for_condition 50 100 {
            [catch {r ping} e] == 0
        } else {
            fail "Failed waiting for busy command to end"
        }
        assert_equal [$rd read] {1 OK}
        assert_equal mv [r get mk]
    }

    test {ALLOW_BUSY command served while a module command yields from a script or MULTI/EXEC} {
        test_config_set r busy-reply-threshold 50
        set rd [valkey_deferring_client]
        test_defer [list $rd close]
        test_defer release_busy_slow_fg_command
        test_defer [list r client setname ""]

        foreach mode {script exec} {
            if {$mode eq "script"} {
                $rd eval {return redis.call('slow_fg_command', 0)} 0
            } else {
                $rd multi
                assert_equal [$rd read] OK
                $rd slow_fg_command 0
                assert_equal [$rd read] QUEUED
                $rd exec
            }
            $rd flush
            wait_for_condition 50 100 {
                [catch {r ping} e] == 1 && [string match {*BUSY Slow module operation*} $e]
            } else {
                fail "Busy module command didn't make PING return BUSY: $e"
            }

            # CLIENT SETNAME is ALLOW_BUSY: it runs nested inside the yield.
            assert_equal OK [r client setname "yield-$mode"]
            assert_equal "yield-$mode" [r client getname]

            r stop_slow_fg_command
            wait_for_condition 50 100 {
                [catch {r ping} e] == 0
            } else {
                fail "Failed waiting for busy command to end"
            }
            assert_equal 1 [$rd read]
            assert_equal "yield-$mode" [r client getname]
        }
    }

    test {Module command yielding without FLAG_CLIENTS called from a script or MULTI/EXEC} {
        test_config_set r busy-reply-threshold 50
        set rd [valkey_deferring_client]
        test_defer [list $rd close]
        set rd2 [valkey_deferring_client]
        test_defer [list $rd2 close]

        # slow_fg_command with a timeout yields without
        # VALKEYMODULE_YIELD_FLAG_CLIENTS: the event loop runs, but other
        # clients' commands are postponed until the command ends. With
        # until-postponed the command ends as soon as it postpones a client, and
        # replies 2 (1 if it hit the timeout first), so the commands below
        # are sent while it runs.
        foreach mode {script exec} {
            set loglines [count_log_lines 0]
            set finished [count_log_message 0 "finished slow_fg_command"]
            if {$mode eq "script"} {
                $rd eval {
                    redis.log(redis.LOG_WARNING, 'starting slow_fg_command')
                    local reply = redis.call('slow_fg_command', 10000000, 'until-postponed')
                    redis.log(redis.LOG_WARNING, 'finished slow_fg_command')
                    return reply
                } 0
            } else {
                $rd multi
                $rd debug log "starting slow_fg_command"
                $rd slow_fg_command 10000000 until-postponed
                $rd debug log "finished slow_fg_command"
                $rd exec
            }
            $rd flush
            wait_for_log_messages 0 {"*starting slow_fg_command*"} $loglines 100 10

            # Both are postponed until the module command ends: CLIENT ID
            # (allow-busy) is not served during the yield, and PING is not
            # rejected with BUSY.
            $rd2 client id
            $rd2 ping
            $rd2 flush
            $rd2 read
            assert_equal [expr {$finished + 1}] [count_log_message 0 "finished slow_fg_command"]
            assert_equal PONG [$rd2 read]
            if {$mode eq "script"} {
                assert_equal 2 [$rd read]
            } else {
                assert_equal OK [$rd read]
                assert_equal QUEUED [$rd read]
                assert_equal QUEUED [$rd read]
                assert_equal QUEUED [$rd read]
                assert_equal {OK 2 OK} [$rd read]
            }
        }
    }

    test {RM_Call from blocked client} {
        set busy_time_limit 5
        set old_time_limit [lindex [r config get busy-reply-threshold] 1]
        r config set busy-reply-threshold $busy_time_limit

        # trigger slow operation
        r set_slow_bg_operation 1
        r hset hash foo bar
        set rd [valkey_deferring_client]
        set start [clock clicks -milliseconds]
        $rd do_bg_rm_call hgetall hash

        # send another command after the blocked one, to make sure we don't attempt to process it
        $rd ping
        $rd flush

        # wait till we know we're blocked inside the module
        wait_for_condition 50 100 {
            [r is_in_slow_bg_operation] eq 1
        } else {
            fail "Failed waiting for slow operation to start"
        }

        # make sure we get BUSY error, and that we didn't get here too early
        assert_error {*BUSY Slow module operation*} {r ping}
        assert_morethan_equal [expr [clock clicks -milliseconds]-$start] $busy_time_limit
        # abort the blocking operation
        r set_slow_bg_operation 0

        wait_for_condition 50 100 {
            [r is_in_slow_bg_operation] eq 0
        } else {
            fail "Failed waiting for slow operation to stop"
        }
        assert_equal [r ping] {PONG}

        r config set busy-reply-threshold $old_time_limit
        assert_equal [$rd read] {foo bar}
        assert_equal [$rd read] {PONG}
        $rd close
    }

    test {blocked client reaches client output buffer limit} {
        r hset hash big [string repeat x 50000]
        r hset hash bada [string repeat x 50000]
        r hset hash boom [string repeat x 50000]
        r config set client-output-buffer-limit {normal 100000 0 0}
        r client setname myclient
        catch {r do_bg_rm_call hgetall hash} e
        assert_match "*I/O error*" $e
        reconnect
        set clients [r client list]
        assert_no_match "*name=myclient*" $clients
    }

    test {module client error stats} {
        r config resetstat

        # simple module command that replies with string error
        assert_error "ERR unknown command 'hgetalllll', with args beginning with:" {r do_rm_call hgetalllll}
        assert_equal [errorrstat ERR r] {count=1}

        # simple module command that replies with string error
        assert_error "ERR unknown subcommand 'bla'. Try CONFIG HELP." {r do_rm_call config bla}
        assert_equal [errorrstat ERR r] {count=2}

        # module command that replies with string error from bg thread
        assert_error "NULL reply returned" {r do_bg_rm_call hgetalllll}
        assert_equal [errorrstat NULL r] {count=1}

        # module command that returns an arity error
        r do_rm_call set x x
        assert_error "ERR wrong number of arguments for 'do_rm_call' command" {r do_rm_call}
        assert_equal [errorrstat ERR r] {count=3}

        # RM_Call that propagates an error
        assert_error "WRONGTYPE*" {r do_rm_call hgetall x}
        assert_equal [errorrstat WRONGTYPE r] {count=1}
        assert_match {*calls=1,*,rejected_calls=0,failed_calls=1} [cmdrstat hgetall r]

        # RM_Call from bg thread that propagates an error
        assert_error "WRONGTYPE*" {r do_bg_rm_call hgetall x}
        assert_equal [errorrstat WRONGTYPE r] {count=2}
        assert_match {*calls=2,*,rejected_calls=0,failed_calls=2} [cmdrstat hgetall r]

        assert_equal [s total_error_replies] 6
        assert_match {*calls=5,*,rejected_calls=0,failed_calls=4} [cmdrstat do_rm_call r]
        assert_match {*calls=2,*,rejected_calls=0,failed_calls=2} [cmdrstat do_bg_rm_call r]
    }

    set master [srv 0 client]
    set master_host [srv 0 host]
    set master_port [srv 0 port]
    start_server [list overrides [list loadmodule "$testmodule"]] {
        set replica [srv 0 client]
        set replica_host [srv 0 host]
        set replica_port [srv 0 port]

        # Start the replication process...
        $replica replicaof $master_host $master_port
        wait_for_sync $replica

        test {WAIT command on module blocked client} {
            pause_process [srv 0 pid]

            $master do_bg_rm_call_format ! hset bk1 foo bar

            assert_equal [$master wait 1 1000] 0
            resume_process [srv 0 pid]
            assert_equal [$master wait 1 1000] 1
            assert_equal [$replica hget bk1 foo] bar
        }
    }

    test {Unblock by timer} {
        # When the client is unlock, we will get the OK reply.
        assert_match "OK" [r unblock_by_timer 100 0]
    }

    test {block time is shorter than timer period} {
        # This command does not have the reply.
        set rd [valkey_deferring_client]
        $rd unblock_by_timer 100 10
        # Wait for the client to unlock.
        after 120
        $rd close
    }

    test {block time is equal to timer period} {
        # These time is equal, they will be unlocked in the same event loop,
        # when the client is unlock, we will get the OK reply from timer.
        assert_match "OK" [r unblock_by_timer 100 100]
    }
    
    test {Unmatched POSTPONED_LEN reply from a thread safe context does not crash the server} {
        assert_equal {} [r postponed_unmatched_thread]
        assert_equal OK [r postponed_unmatched_free]
        assert_equal PONG [r ping]
    }

    test "Unload the module - blockedclient" {
        assert_equal {OK} [r module unload blockedclient]
    }
}

source tests/support/aofmanifest.tcl

tags {"modules external:skip"} {
    set server_path [tmpdir server.module-yield-aof]
    set aof_dirpath "$server_path/appendonlydir"

    # During loading, VM_Yield runs the event loop without setting
    # busy_module_yield_flags. Replay a MULTI/EXEC whose module command yields,
    # and check that a client served from that yield gets -LOADING.
    create_aof $aof_dirpath "$aof_dirpath/appendonly.aof.1$::incr_aof_suffix$::aof_format_suffix" {
        append_to_aof [formatCommand multi]
        append_to_aof [formatCommand debug log "starting slow_fg_command"]
        append_to_aof [formatCommand slow_fg_command 0]
        append_to_aof [formatCommand set k v]
        append_to_aof [formatCommand exec]
    }
    create_aof_manifest $aof_dirpath "$aof_dirpath/appendonly.aof$::manifest_suffix" {
        append_to_manifest "file appendonly.aof.1.incr.aof seq 1 type i\n"
    }

    start_server [list overrides [list loadmodule $testmodule dir $server_path appendonly yes appendfilename appendonly.aof appenddirname appendonlydir] keep_persistence true wait_ready false] {
        test {Module command yielding inside MULTI/EXEC replayed from the AOF} {
            wait_for_log_messages 0 {"*starting slow_fg_command*"} 0 100 10
            set rr [valkey [srv host] [srv port] 0 $::tls]
            test_defer [list $rr close]

            # INFO is allowed while loading, but not from inside the replayed transaction.
            assert_error {*LOADING*} {$rr info}
            assert_error {*LOADING*} {$rr ping}
            # Checked: end the yield so the load goes on.
            assert_equal 1 [$rr stop_slow_fg_command]

            wait_done_loading $rr
            assert_equal v [$rr get k]
        }
    }
}

tags {"modules external:skip"} {
    set server_path [tmpdir server.module-yield-aof-client-multi]
    set aof_dirpath "$server_path/appendonlydir"

    # The first yield is outside a transaction, so clients can enter MULTI.
    # The second yield is inside a replayed MULTI/EXEC, where their EXEC and
    # DISCARD are rejected.
    create_aof $aof_dirpath "$aof_dirpath/appendonly.aof.1$::incr_aof_suffix$::aof_format_suffix" {
        append_to_aof [formatCommand debug log "first slow_fg_command"]
        append_to_aof [formatCommand slow_fg_command 0]
        append_to_aof [formatCommand multi]
        append_to_aof [formatCommand debug log "second slow_fg_command"]
        append_to_aof [formatCommand slow_fg_command 0]
        append_to_aof [formatCommand set k v]
        append_to_aof [formatCommand exec]
    }
    create_aof_manifest $aof_dirpath "$aof_dirpath/appendonly.aof$::manifest_suffix" {
        append_to_manifest "file appendonly.aof.1.incr.aof seq 1 type i\n"
    }

    start_server [list overrides [list loadmodule $testmodule dir $server_path appendonly yes appendfilename appendonly.aof appenddirname appendonlydir] keep_persistence true wait_ready false] {
        test {EXEC and DISCARD rejected inside a replayed MULTI/EXEC end the client's transaction} {
            wait_for_log_messages 0 {"*first slow_fg_command*"} 0 100 10
            set rr1 [valkey [srv host] [srv port] 0 $::tls]
            test_defer [list $rr1 close]
            set rr2 [valkey [srv host] [srv port] 0 $::tls]
            test_defer [list $rr2 close]
            set rr3 [valkey [srv host] [srv port] 0 $::tls]
            test_defer [list $rr3 close]
            assert_equal OK [$rr1 multi]
            assert_equal OK [$rr2 multi]
            # Checked: end the yield so the load goes on. rr1 and rr2 are
            # in MULTI, so the stop goes through rr3.
            assert_equal 1 [$rr3 stop_slow_fg_command]

            wait_for_log_messages 0 {"*second slow_fg_command*"} 0 100 10
            assert_error {EXECABORT*LOADING*} {$rr1 exec}
            assert_equal OK [$rr2 discard]
            # Checked: end the yield so the load goes on.
            assert_equal 1 [$rr1 stop_slow_fg_command]

            # Neither client is still in MULTI.
            wait_done_loading $rr1
            assert_equal v [$rr1 get k]
            assert_equal v [$rr2 get k]
        }
    }
}

tags {"modules external:skip"} {
    set server_path [tmpdir server.module-yield-aof-select]
    set aof_dirpath "$server_path/appendonlydir"

    create_aof $aof_dirpath "$aof_dirpath/appendonly.aof.1$::incr_aof_suffix$::aof_format_suffix" {
        append_to_aof [formatCommand multi]
        append_to_aof [formatCommand debug log "starting slow_fg_command"]
        append_to_aof [formatCommand slow_fg_command 0]
        append_to_aof [formatCommand set k v]
        append_to_aof [formatCommand exec]
    }
    create_aof_manifest $aof_dirpath "$aof_dirpath/appendonly.aof$::manifest_suffix" {
        append_to_manifest "file appendonly.aof.1.incr.aof seq 1 type i\n"
    }

    start_server [list overrides [list loadmodule $testmodule dir $server_path appendonly yes appendfilename appendonly.aof appenddirname appendonlydir] keep_persistence true wait_ready false] {
        test {Allow-busy loading commands are served during a yield in a replayed MULTI/EXEC} {
            wait_for_log_messages 0 {"*starting slow_fg_command*"} 0 100 10
            set rr [valkey [srv host] [srv port] 0 $::tls]
            test_defer [list $rr close]

            # SELECT is allowed while loading and while busy, so it is served here.
            catch {$rr select 0} e
            assert_equal OK $e
            # Still inside the replayed transaction: INFO is refused there.
            assert_error {*LOADING*} {$rr info}
            # Checked: end the yield so the load goes on.
            assert_equal 1 [$rr stop_slow_fg_command]

            wait_done_loading $rr
            assert_equal v [$rr get k]
        }
    }
}

tags {"modules external:skip"} {
    set server_path [tmpdir server.module-yield-eval-aof]
    set aof_dirpath "$server_path/appendonlydir"

    # Same as above, but the module command yields from inside a replayed EVAL,
    # so scriptIsRunning() is true while a client is served from the yield.
    create_aof $aof_dirpath "$aof_dirpath/appendonly.aof.1$::incr_aof_suffix$::aof_format_suffix" {
        append_to_aof [formatCommand eval "redis.log(redis.LOG_WARNING, 'starting slow_fg_command'); redis.call('set', 'a', '1'); redis.call('slow_fg_command', 0); redis.call('set', 'b', '2')" 0]
        append_to_aof [formatCommand set k v]
    }
    create_aof_manifest $aof_dirpath "$aof_dirpath/appendonly.aof$::manifest_suffix" {
        append_to_manifest "file appendonly.aof.1.incr.aof seq 1 type i\n"
    }

    start_server [list overrides [list loadmodule $testmodule dir $server_path appendonly yes appendfilename appendonly.aof appenddirname appendonlydir] keep_persistence true wait_ready false] {
        test {Module command yielding inside EVAL replayed from the AOF} {
            wait_for_log_messages 0 {"*starting slow_fg_command*"} 0 100 10
            set rr [valkey [srv host] [srv port] 0 $::tls]
            test_defer [list $rr close]

            assert_error {*LOADING*} {$rr ping}
            # Checked: end the yield so the load goes on.
            assert_equal 1 [$rr stop_slow_fg_command]

            wait_done_loading $rr
            assert_equal {1 2 v} [$rr mget a b k]
        }
    }
}
