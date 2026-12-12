set testmodule [file normalize tests/modules/misc.so]

start_server {overrides {save {900 1}} tags {"modules"}} {
    r module load $testmodule

    foreach cmd {call_info call_argv_info} {
        test "call with $cmd" {
            set info [r test.$cmd commandstats]
            # cmdstat is not in a default section, so we also test an argument was passed
            assert { [string match "*cmdstat_module*" $info] }
        }
    }

    foreach cmd {call_generic call_argv_generic} {
        test "call args array with $cmd" {
            set info [r test.$cmd info commandstats]
            # cmdstat is not in a default section, so we also test an argument was passed
            assert { [string match "*cmdstat_module*" $info] }
        }

        test "call recursive with $cmd" {
            set info [r test.$cmd test.$cmd info commandstats]
            assert { [string match "*cmdstat_module*" $info] }
        }
    }

    test {test valkey version} {
        assert_equal [s valkey_version] [r test.serverversion]
    }

    test {test long double conversions} {
        set ld [r test.ld_conversion]
        assert {[string match $ld "0.00000000000000001"]}
    }

    test {test unsigned long long conversions} {
        set ret [r test.ull_conversion]
        assert {[string match $ret "ok"]}
    }

    test {test module db commands} {
        r set x foo
        set key [r test.randomkey]
        assert_equal $key "x"
        assert_equal [r test.dbsize] 1
        r test.flushall
        assert_equal [r test.dbsize] 0
    }

    test {test RedisModule_ResetDataset do not reset functions} {
        r function load {#!lua name=lib
            server.register_function('test', function() return 1 end)
        }
        assert_equal [r function list] {{library_name lib engine LUA functions {{name test description {} flags {}}}}}
        r test.flushall
        assert_equal [r function list] {{library_name lib engine LUA functions {{name test description {} flags {}}}}}
        r function flush
    }

    test {test module keyexists} {
        r set x foo
        assert_equal 1 [r test.keyexists x]
        r del x
        assert_equal 0 [r test.keyexists x]
    }

    test {test module lru api} {
        r config set maxmemory-policy allkeys-lru
        r set x foo
        set lru [r test.getlru x]
        assert { $lru <= 1000 }
        set was_set [r test.setlru x 100000]
        assert { $was_set == 1 }
        set idle [r object idletime x]
        assert { $idle >= 100 }
        set lru [r test.getlru x]
        assert { $lru >= 100000 }
        r config set maxmemory-policy allkeys-lfu
        set lru [r test.getlru x]
        assert { $lru == -1 }
        set was_set [r test.setlru x 100000]
        assert { $was_set == 0 }
    }
    r config set maxmemory-policy allkeys-lru

    test {test module lru/lfu api with nonexistent key} {
        assert_error {*key not found*} {r test.getlru nonexistent_key}
        assert_error {*key not found*} {r test.setlru nonexistent_key 100}
        assert_error {*key not found*} {r test.getlfu nonexistent_key}
        assert_error {*key not found*} {r test.setlfu nonexistent_key 100}
    }

    test {test module lfu api} {
        r config set maxmemory-policy allkeys-lfu
        r set x foo
        set lfu [r test.getlfu x]
        assert { $lfu >= 1 }
        set was_set [r test.setlfu x 100]
        assert { $was_set == 1 }
        set freq [r object freq x]
        assert { $freq <= 100 }
        set lfu [r test.getlfu x]
        assert { $lfu <= 100 }
        r config set maxmemory-policy allkeys-lru
        set lfu [r test.getlfu x]
        assert { $lfu == -1 }
        set was_set [r test.setlfu x 100]
        assert { $was_set == 0 }
    }

    proc parse_client_flags {flags} {
        set flag_list [split $flags ":"]
        set parsed_flags {}

        # Just collect all non-empty flags
        foreach flag $flag_list {
            if {$flag ne ""} {
                lappend parsed_flags $flag
            }
        }

        return $parsed_flags
    }

    test {test module clientinfo api} {
        # Test basic sanity and SSL flag
        set info [r test.clientinfo]
        assert { [dict get $info db] == 9 }

        set flags [parse_client_flags [dict get $info flags]]

        # Check initial state - should have auth flags, maybe SSL
        if {$::tls} {
            assert { "ssl" in $flags }
        }
        assert { "authenticated" in $flags }
        assert { "ever_authenticated" in $flags }
        assert { "multi" ni $flags }
        assert { "tracking" ni $flags }
        assert { "readonly" ni $flags }

        # Test MULTI flag
        r multi
        r test.clientinfo
        set info [lindex [r exec] 0]
        set flags [parse_client_flags [dict get $info flags]]
        assert { "multi" in $flags }
        assert { "authenticated" in $flags }
        assert { "ever_authenticated" in $flags }

        # Test TRACKING flag
        r client tracking on
        set info [r test.clientinfo]
        set flags [parse_client_flags [dict get $info flags]]
        assert { "tracking" in $flags }
        assert { "multi" ni $flags }
        assert { "authenticated" in $flags }
        assert { "ever_authenticated" in $flags }
        r CLIENT TRACKING off

        # Test READONLY flag
        r readonly
        set info [r test.clientinfo]
        set flags [parse_client_flags [dict get $info flags]]
        assert { "readonly" in $flags }
        assert { "tracking" ni $flags }
        assert { "multi" ni $flags }
        assert { "authenticated" in $flags }
        assert { "ever_authenticated" in $flags }

        r readwrite
        set info [r test.clientinfo]
        set flags [parse_client_flags [dict get $info flags]]
        assert { "readonly" ni $flags }
        assert { "authenticated" in $flags }
        assert { "ever_authenticated" in $flags }
    }

    test {test module clientinfo api - primary/replica/monitor flags} {
        # Normal client should not have primary, replica, or monitor flags
        set info [r test.clientinfo]
        set flags [parse_client_flags [dict get $info flags]]
        assert { "primary" ni $flags }
        assert { "replica" ni $flags }
        assert { "monitor" ni $flags }
        assert { "module" ni $flags }
        assert { "fake" ni $flags }
    }

    test {test module clientinfo api - called from a script} {
        # The script runs the command through a fake client without a
        # connection. Its info must be returned instead of crashing.
        set res [r eval {return server.call('test.clientinfo')} 0]
        set info [dict create {*}$res]
        assert { [dict get $info db] == 9 }
        assert_equal "" [dict get $info addr]
        assert_equal 0 [dict get $info port]
        set flags [parse_client_flags [dict get $info flags]]
        assert { "fake" in $flags }
        assert { "ssl" ni $flags }
    }

    foreach cmd {rm_call vm_call_argv} {
        test "tracking with $cmd sanity" {
            set rd_trk [valkey_client]
            $rd_trk HELLO 3
            $rd_trk CLIENT TRACKING on
            r MSET key1{t} 1 key2{t} 1

            # GET triggers tracking, SET does not
            $rd_trk test.$cmd GET key1{t}
            $rd_trk test.$cmd SET key2{t} 2
            r MSET key1{t} 2 key2{t} 2
            assert_equal {invalidate key1{t}} [$rd_trk read]
            assert_equal "PONG" [$rd_trk ping]
            $rd_trk close
        }

        test "tracking with $cmd with script" {
            set rd_trk [valkey_client]
            $rd_trk HELLO 3
            $rd_trk CLIENT TRACKING on
            r MSET key1{t} 1 key2{t} 1

            # GET triggers tracking, SET does not
            $rd_trk test.$cmd EVAL "redis.call('get', 'key1{t}')" 2 key1{t} key2{t}
            r MSET key1{t} 2 key2{t} 2
            assert_equal {invalidate key1{t}} [$rd_trk read]
            assert_equal "PONG" [$rd_trk ping]
            $rd_trk close
        }
    }

    foreach cmd {rm_call vm_call_argv} {
        test "publish to self inside $cmd" {
            r hello 3
            r subscribe foo

            # published message comes after the response of the command that issued it.
            assert_equal [r test.$cmd publish foo bar] {1}
            assert_equal [r read] {message foo bar}

            r unsubscribe foo
            r hello 2
            set _ ""
        } {} {resp3}
    }

    test {test module get/set client name by id api} {
        catch { r test.getname } e
        assert_equal "-ERR No name" $e
        r client setname nobody
        catch { r test.setname "name with spaces" } e
        assert_match "*Invalid argument*" $e
        assert_equal nobody [r client getname]
        assert_equal nobody [r test.getname]
        r test.setname somebody
        assert_equal somebody [r client getname]
    }

    test {test module getclientcert api} {
        set cert [r test.getclientcert]

        if {$::tls} {
            assert {$cert != ""}
        } else {
            assert {$cert == ""}
        }
    }

    test {test detached thread safe cnotext} {
        r test.log_tsctx "info" "Test message"
        verify_log_message 0 "*<misc> Test message*" 0
    }

    test {test RM_Call CLIENT INFO} {
        assert_match "*fd=-1*" [r test.call_generic client info]
    }

    test {Unsafe command names are sanitized in INFO output} {
        r test.weird:cmd
        set info [r info commandstats]
        assert_match {*cmdstat_test.weird_cmd:calls=1*} $info
    }

    test {test monotonic time} {
        set x [r test.monotonic_time]
        assert { [r test.monotonic_time] >= $x }
    }

    foreach {cmd flags_cmd} {rm_call rm_call_flags vm_call_argv vm_call_argv_flags} {
        test "rm_call OOM with $cmd" {
            r config set maxmemory 1
            r config set maxmemory-policy volatile-lru

            # sanity test plain call
            assert_equal {OK} [
                r test.$cmd set x 1
            ]

            # add the M flag
            assert_error {OOM *} {
                r test.$flags_cmd M set x 1
            }

            # test a non deny-oom command
            assert_equal {1} [
                r test.$flags_cmd M get x
            ]

            r config set maxmemory 0
        } {OK} {needs:config-maxmemory}
    }

    foreach cmd {rm_call_flags vm_call_argv_flags} {
        test "rm_call clear OOM with $cmd" {
            r config set maxmemory 1

            # verify rm_call fails with OOM
            assert_error {OOM *} {
                r test.$cmd M set x 1
            }

            # clear OOM state
            r config set maxmemory 0

            # test set command is allowed
            r test.$cmd M set x 1
        } {OK} {needs:config-maxmemory}
    }

    foreach cmd {rm_call_flags vm_call_argv_flags} {
        test "rm_call OOM Eval with $cmd" {
            r config set maxmemory 1
            r config set maxmemory-policy volatile-lru

            # use the M flag without allow-oom shebang flag
            assert_error {OOM *} {
                r test.$cmd M eval {#!lua
                    redis.call('set','x',1)
                    return 1
                } 1 x
            }

            # add the M flag with allow-oom shebang flag
            assert_equal {1} [
                r test.$cmd M eval {#!lua flags=allow-oom
                    redis.call('set','x',1)
                    return 1
                } 1 x
            ]

            r config set maxmemory 0
        } {OK} {needs:config-maxmemory}
    }

    foreach cmd {rm_call_flags vm_call_argv_flags} {
        test "rm_call write flag with $cmd" {
            # add the W flag
            assert_error {ERR Write command 'set' was called while write is not allowed.} {
                r test.$cmd W set x 1
            }

            # test a non deny-oom command
            r test.$cmd W get x
        } {1}
    }

    foreach cmd {rm_call vm_call_argv} {
        test "rm_call EVAL with $cmd" {
            r test.$cmd eval {
                redis.call('set','x',1)
                return 1
            } 1 x

            assert_error {ERR Write commands are not allowed from read-only scripts.*} {
                r test.$cmd eval {#!lua flags=no-writes
                    redis.call('set','x',1)
                    return 1
                } 1 x
            }
        }
    }

    # Note: each script is unique, to check that flags are extracted correctly
    foreach cmd {rm_call_flags vm_call_argv_flags} {
        test "rm_call EVAL - OOM - with M flag with $cmd" {
            r config set maxmemory 1

            # script without shebang, but uses SET, so fails
            assert_error {*OOM command not allowed when used memory > 'maxmemory'*} {
                r test.$cmd M eval {
                    redis.call('set','x',1)
                    return 1
                } 1 x
            }

            # script with an allow-oom flag, succeeds despite using SET
            r test.$cmd M eval {#!lua flags=allow-oom
                redis.call('set','x', 1)
                return 2
            } 1 x

            # script with no-writes flag, implies allow-oom, succeeds
            r test.$cmd M eval {#!lua flags=no-writes
                redis.call('get','x')
                return 2
            } 1 x

            # script with shebang using default flags, so fails regardless of using only GET
            assert_error {*OOM command not allowed when used memory > 'maxmemory'*} {
                r test.$cmd M eval {#!lua
                    redis.call('get','x')
                    return 3
                } 1 x
            }

            # script without shebang, but uses GET, so succeeds
            r test.$cmd M eval {
                redis.call('get','x')
                return 4
            } 1 x

            r config set maxmemory 0
        } {OK} {needs:config-maxmemory}
    }

    # All RM_Call for script succeeds in OOM state without using the M flag
    foreach cmd {rm_call vm_call_argv} {
        test "rm_call EVAL - OOM - without M flag with $cmd" {
            r config set maxmemory 1

            # no shebang at all
            r test.$cmd eval {
                redis.call('set','x',1)
                return 6
            } 1 x

            # Shebang without flags
            r test.$cmd eval {#!lua
                redis.call('set','x', 1)
                return 7
            } 1 x

            # with allow-oom flag
            r test.$cmd eval {#!lua flags=allow-oom
                redis.call('set','x', 1)
                return 8
            } 1 x

            r config set maxmemory 0
        } {OK} {needs:config-maxmemory}
    }

    foreach {cmd flags_cmd} {rm_call rm_call_flags vm_call_argv vm_call_argv_flags} {
        test "not enough good replicas with $cmd" {
            r set x "some value"
            r config set min-replicas-to-write 1

            # rm_call in script mode
            assert_error {NOREPLICAS *} {r test.$flags_cmd S set x s}

            assert_equal [
                r test.$cmd eval {#!lua flags=no-writes
                    return redis.call('get','x')
                } 1 x
            ] "some value"

            assert_equal [
                r test.$cmd eval {
                    return redis.call('get','x')
                } 1 x
            ] "some value"

            assert_error {NOREPLICAS *} {
                r test.$cmd eval {#!lua
                    return redis.call('get','x')
                } 1 x
            }

            assert_error {NOREPLICAS *} {
                r test.$cmd eval {
                    return redis.call('set','x', 1)
                } 1 x
            }

            r config set min-replicas-to-write 0
        }
    }

    foreach {cmd flags_cmd} {rm_call rm_call_flags vm_call_argv vm_call_argv_flags} {
        test "rm_call EVAL - read-only replica with $cmd" {
            r replicaof 127.0.0.1 1

            # rm_call in script mode
            assert_error {READONLY *} {r test.$flags_cmd S set x 1}

            assert_error {READONLY You can't write against a read only replica. script*} {
                r test.$cmd eval {
                    redis.call('set','x',1)
                    return 1
                } 1 x
            }

            r test.$cmd eval {#!lua flags=no-writes
                redis.call('get','x')
                return 2
            } 1 x

            assert_error {READONLY Can not run script with write flag on readonly replica*} {
                r test.$cmd eval {#!lua
                    redis.call('get','x')
                    return 3
                } 1 x
            }

            r test.$cmd eval {
                redis.call('get','x')
                return 4
            } 1 x

            r replicaof no one
        } {OK} {needs:config-maxmemory}
    }

    foreach {cmd flags_cmd} {rm_call rm_call_flags vm_call_argv vm_call_argv_flags} {
        test "rm_call EVAL - stale replica with $cmd" {
            r replicaof 127.0.0.1 1
            r config set replica-serve-stale-data no

            # rm_call in script mode
            assert_error {MASTERDOWN *} {
                r test.$flags_cmd S get x
            }

            assert_error {MASTERDOWN *} {
                r test.$cmd eval {#!lua flags=no-writes
                    redis.call('get','x')
                    return 2
                } 1 x
            }

            assert_error {MASTERDOWN *} {
                r test.$cmd eval {
                    redis.call('get','x')
                    return 4
                } 1 x
            }

            r replicaof no one
            r config set replica-serve-stale-data yes
        } {OK} {needs:config-maxmemory}
    }

    foreach {cmd flags_cmd} {rm_call rm_call_flags vm_call_argv vm_call_argv_flags} {
        test "rm_call EVAL - failed bgsave prevents writes with $cmd" {
            r config set rdb-key-save-delay 10000000
            populate 1000
            r set x x
            r bgsave
            set pid1 [get_child_pid 0]
            catch {exec kill -9 $pid1}
            waitForBgsave r

            # make sure a read command succeeds
            assert_equal [r get x] x

            # make sure a write command fails
            assert_error {MISCONF *} {r set x y}

            # rm_call in script mode
            assert_error {MISCONF *} {r test.$flags_cmd S set x 1}

            # repeat with script
            assert_error {MISCONF *} {r test.$cmd eval {
                return redis.call('set','x',1)
                } 1 x
            }
            assert_equal {x} [r test.$cmd eval {
                return redis.call('get','x')
                } 1 x
            ]

            # again with script using shebang
            assert_error {MISCONF *} {r test.$cmd eval {#!lua
                return redis.call('set','x',1)
                } 1 x
            }
            assert_equal {x} [r test.$cmd eval {#!lua flags=no-writes
                return redis.call('get','x')
                } 1 x
            ]

            r config set rdb-key-save-delay 0
            r bgsave
            waitForBgsave r

            # server is writable again
            r set x y
        } {OK}
    }

    test "malloc API" {
        assert_equal {OK} [r test.malloc_api 0]
    }

    test "TryCalloc fails when nmemb * size overflows" {
        assert_equal 1 [r test.trycalloc_overflow]
    }

    test "Cluster keyslot" {
        assert_equal 12182 [r test.keyslot foo]
    }

    foreach {cond initial} {IFEQ GET IFNE other} {
        test "RM_Call SET $cond GET with one object as comparison value and GET option" {
            r del k
            r set k $initial
            set repl [attach_to_replication_stream]
            assert_equal $initial [r test.set_shared_get k newval $cond]
            assert_equal newval [r get k]
            assert_replication_stream $repl [list {select *} "set k newval $cond GET"]
            r del k
            close_replication_stream $repl
        } {} {needs:repl}
    }

    test "module OverMaxmemoryAfterAlloc" {
        r config set maxmemory 0
        assert_equal 0 [r test.overalloc 0]
        assert_equal 0 [r test.overalloc 1000000000]

        r config set maxmemory [expr {[s used_memory] + 100000000}]
        assert_equal 0 [r test.overalloc 0]
        assert_equal 1 [r test.overalloc 1000000000]

        r config set maxmemory 1
        assert_equal 1 [r test.overalloc 0]
        r config set maxmemory 0
    } {OK} {needs:config-maxmemory}

    test "Unload the module - misc" {
        assert_equal {OK} [r module unload misc]
    }
}

start_server {tags {"modules"}} {
    r module load $testmodule

    test "VM_Call script-mode validation errors without error replies do not crash" {
        assert_equal {ERR ENOENT} [r test.call_script_mode nosuchcmd]
        assert_equal {ERR EINVAL} [r test.call_script_mode set]
        assert_equal {ERR ESPIPE} [r test.call_script_mode shutdown]
        assert_equal {OK 0} [r test.call_script_mode ping]
        assert_equal PONG [r ping]
    }

    foreach cmd {rm_call_flags vm_call_argv_flags} {
        test "test Dry Run - OK OOM/ACL with $cmd" {
            set x 5
            r set x $x
            catch {r test.$cmd DMC set x 10} e
            assert_match {*NULL reply returned*} $e
            assert_equal [r get x] 5
        }

        test "test Dry Run - Fail OOM with $cmd" {
            set x 5
            r set x $x
            r config set maxmemory 1
            catch {r test.$cmd DM set x 10} e
            assert_match {*OOM*} $e
            assert_equal [r get x] $x
            r config set maxmemory 0
        } {OK} {needs:config-maxmemory}

        test "test Dry Run - Fail ACL with $cmd" {
            set x 5
            r set x $x
            # deny all permissions besides the dryrun command
            r acl setuser default resetkeys

            catch {r test.$cmd DC set x 10} e
            assert_match {*NOPERM No permissions to access a key*} $e
            r acl setuser default +@all ~*
            assert_equal [r get x] $x
        }
    }

    test {test silent open key} {
        r debug set-active-expire 0
        r test.clear_n_events
        r set x 1 PX 10
        after 1000
        # now the key has been expired, open it silently and make sure not event were fired.
        assert_error {key not found} {r test.silent_open_key x}
        assert_equal {0} [r test.get_n_events]
    }

if {[string match {*jemalloc*} [s mem_allocator]]} {
    test {test RM_Call with large arg for SET command} {
        # set a big value to trigger increasing the query buf
        r set foo [string repeat A 100000]
        # set a smaller value but > PROTO_MBULK_BIG_ARG (32*1024) the server will try to save the query buf itself on the DB.
        r test.call_generic set bar [string repeat A 33000]
        # asset the value was trimmed
        assert {[r memory usage bar] < 42000}; # 42K to count for Jemalloc's additional memory overhead.
    }
} ;# if jemalloc

    test "Unload the module - misc" {
        assert_equal {OK} [r module unload misc]
    }
}

# Valgrind will complain that the process terminated by a signal, skip it.
tags {"valgrind:skip"} {
    start_server {tags {"modules external:skip"} overrides {crash-memcheck-enabled no}} {
        r module load $testmodule
        test "Calloc panics when nmemb * size overflows" {
            catch {r test.calloc_overflow}
            wait_for_log_messages 0 {"*ValkeyModule_Calloc(*, 2) overflows*"} 0 10 1000
        }
    }
}
