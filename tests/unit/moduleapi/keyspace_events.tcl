set testmodule [file normalize tests/modules/keyspace_events.so]

tags "modules" {
    start_server [list overrides [list loadmodule "$testmodule"]] {

        test {Test loaded key space event} {
            r set x 1
            r hset y f v
            r lpush z 1 2 3
            r sadd p 1 2 3
            r zadd t 1 f1 2 f2
            r xadd s * f v
            r debug reload
            assert_equal {1 x} [r keyspace.is_key_loaded x]
            assert_equal {1 y} [r keyspace.is_key_loaded y]
            assert_equal {1 z} [r keyspace.is_key_loaded z]
            assert_equal {1 p} [r keyspace.is_key_loaded p]
            assert_equal {1 t} [r keyspace.is_key_loaded t]
            assert_equal {1 s} [r keyspace.is_key_loaded s]
        }

        test {Nested multi due to RM_Call} {
            r del multi
            r del lua

            r set x 1
            r set x_copy 1
            r keyspace.del_key_copy x
            r keyspace.incr_case1 x
            r keyspace.incr_case2 x
            r keyspace.incr_case3 x
            assert_equal {} [r get multi]
            assert_equal {} [r get lua]
            r get x
        } {3}
        
        test {Nested multi due to RM_Call, with client MULTI} {
            r del multi
            r del lua

            r set x 1
            r set x_copy 1
            r multi
            r keyspace.del_key_copy x
            r keyspace.incr_case1 x
            r keyspace.incr_case2 x
            r keyspace.incr_case3 x
            r exec
            assert_equal {1} [r get multi]
            assert_equal {} [r get lua]
            r get x
        } {3}
        
        test {Nested multi due to RM_Call, with EVAL} {
            r del multi
            r del lua

            r set x 1
            r set x_copy 1
            r eval {
                redis.pcall('keyspace.del_key_copy', KEYS[1])
                redis.pcall('keyspace.incr_case1', KEYS[1])
                redis.pcall('keyspace.incr_case2', KEYS[1])
                redis.pcall('keyspace.incr_case3', KEYS[1])
            } 1 x
            assert_equal {} [r get multi]
            assert_equal {1} [r get lua]
            r get x
        } {3}

        test {Test module key space event} {
            r keyspace.notify x
            assert_equal {1 x} [r keyspace.is_module_key_notified x]
        }

        test "Keyspace notifications: module events test" {
            r config set notify-keyspace-events Kd
            r del x
            set rd1 [valkey_deferring_client]
            assert_equal {1} [psubscribe $rd1 *]
            r keyspace.notify x
            assert_equal {pmessage * __keyspace@9__:x notify} [$rd1 read]
            $rd1 close
        }

        test {Test expired key space event} {
            set prev_expired [s expired_keys]
            r set exp 1 PX 10
            wait_for_condition 100 10 {
                [s expired_keys] eq $prev_expired + 1
            } else {
                fail "key not expired"
            }
            assert_equal [r get testkeyspace:expired] 1
        }

        test {MOVE restores client DB after module keyspace notification} {
            # MOVE fires move_from/move_to notifications on the source and
            # destination DBs. The module subscribes to NOTIFY_GENERIC, and
            # the bug left the client selected on the destination DB.
            r flushall
            r select 0
            r set movekey value

            # The client must stay on its original DB (c->db unchanged).
            assert_equal 1 [r move movekey 10]
            assert_match {*db=0*} [r client info]

            # If the client was still on db10, this would fail with
            # "source and destination objects are the same" instead of 0.
            assert_equal 0 [r move movekey 10]
            assert_match {*db=0*} [r client info]
        } {} {singledb:skip}

        test {EXEC fires a module-only exec notification} {
            r del testkeyspace:exec testkeyspace:exec_in_multi
            r multi
            r set execnotify 1
            assert_equal {OK} [r exec]
            assert_equal 1 [r get testkeyspace:exec]
            # Transaction state is already cleared when the event is delivered.
            assert_equal {} [r get testkeyspace:exec_in_multi]
        }

        test {Empty EXEC still fires exec notification} {
            r del testkeyspace:exec
            r multi
            assert_equal {} [r exec]
            assert_equal 1 [r get testkeyspace:exec]
        }

        test {Deferred EXEC replies respect the hard output buffer limit} {
            set disconnected [s client_output_buffer_limit_disconnections]
            set client [valkey_client]
            test_defer [list $client close]
            with_config client-output-buffer-limit {normal 4096 0 0} {
                $client multi
                assert_equal QUEUED [$client echo [string repeat x 8192]]
                assert_error {I/O error reading reply} {$client exec}
            }
            assert_equal [expr {$disconnected + 1}] [s client_output_buffer_limit_disconnections]
        } {} {logreqres:skip}

        test {DISCARD does not fire exec notification} {
            r del testkeyspace:exec
            r multi
            r set execnotify 1
            assert_equal {OK} [r discard]
            assert_equal {} [r get testkeyspace:exec]
        }

        test {EXECABORT does not fire exec notification} {
            r del testkeyspace:exec
            r multi
            r set execnotify 1
            catch {r non-existing-command}
            assert_error {EXECABORT*} {r exec}
            assert_equal {} [r get testkeyspace:exec]
        }

        test {WATCH failure does not fire exec notification} {
            r del testkeyspace:exec
            r set watched 1
            r watch watched
            r set watched 2
            r multi
            r incr watched
            assert_equal {} [r exec]
            assert_equal {} [r get testkeyspace:exec]
        }

        test {AOF load does not fire exec notification} {
            test_config_set r appendonly yes
            test_config_set r auto-aof-rewrite-percentage 0
            waitForBgrewriteaof r

            r del testkeyspace:exec
            r multi
            r set execnotify 1
            assert_equal {OK} [r exec]
            assert_equal 1 [r get testkeyspace:exec]

            r debug loadaof
            # Replay must not deliver a second exec notification.
            assert_equal 1 [r get testkeyspace:exec]
        } {} {needs:debug}

        test {COPY restores client DB after module keyspace notification} {
            # COPY fires a copy_to notification on the destination DB. The
            # module subscribes to NOTIFY_GENERIC, and the bug left the client
            # selected on the destination DB.
            r flushall
            r select 0
            r set copykey value

            # The client must stay on its original DB (c->db unchanged).
            assert_equal 1 [r copy copykey copykey DB 10]
            assert_match {*db=0*} [r client info]

            # If the client was still on db10, this would fail with
            # "source and destination objects are the same" instead of 0
            assert_equal 0 [r copy copykey copykey DB 10]
            assert_match {*db=0*} [r client info]
        } {} {singledb:skip}

        test "Unload the module - testkeyspace" {
            assert_equal {OK} [r module unload testkeyspace]
        }

        test "Verify RM_StringDMA with expiration are not causing invalid memory access" {
            assert_equal {OK} [r set x 1 EX 1]
        }
    }

    start_server {} {
        test {OnLoad failure will handle un-registration} {
            catch {r module load $testmodule noload}
            r set x 1
            r hset y f v
            r lpush z 1 2 3
            r sadd p 1 2 3
            r zadd t 1 f1 2 f2
            r xadd s * f v
            r ping
        }
    }
}
