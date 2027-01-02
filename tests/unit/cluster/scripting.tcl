start_cluster 1 0 {tags {external:skip cluster}} {

    test {Eval scripts with shebangs and functions default to no cross slots} {
        # Test that scripts with shebang block cross slot operations
        assert_error "ERR Script attempted to access keys that do not hash to the same slot*" {
            r 0 eval {#!lua
                redis.call('set', 'foo', 'bar')
                redis.call('set', 'bar', 'foo')
                return 'OK'
            } 0}

        # Test the functions by default block cross slot operations
        r 0 function load REPLACE {#!lua name=crossslot
            local function test_cross_slot(keys, args)
                redis.call('set', 'foo', 'bar')
                redis.call('set', 'bar', 'foo')
                return 'OK'
            end

            server.register_function('test_cross_slot', test_cross_slot)}
        assert_error "ERR Script attempted to access keys that do not hash to the same slot*" {r FCALL test_cross_slot 0}
    }

    test {Cross slot commands are allowed by default for eval scripts and with allow-cross-slot-keys flag} {
        # Old style lua scripts are allowed to access cross slot operations
        r 0 eval "redis.call('set', 'foo', 'bar'); redis.call('set', 'bar', 'foo')" 0

        # scripts with allow-cross-slot-keys flag are allowed
        r 0 eval {#!lua flags=allow-cross-slot-keys
            redis.call('set', 'foo', 'bar'); redis.call('set', 'bar', 'foo')
        } 0

        # Retrieve data from different slot to verify data has been stored in the correct dictionary in cluster-enabled setup
        # during cross-slot operation from the above lua script.
        assert_equal "bar" [r 0 get foo]
        assert_equal "foo" [r 0 get bar]
        r 0 del foo
        r 0 del bar

        # Functions with allow-cross-slot-keys flag are allowed
        r 0 function load REPLACE {#!lua name=crossslot
            local function test_cross_slot(keys, args)
                redis.call('set', 'foo', 'bar')
                redis.call('set', 'bar', 'foo')
                return 'OK'
            end

            server.register_function{function_name='test_cross_slot', callback=test_cross_slot, flags={ 'allow-cross-slot-keys' }}}
        r FCALL test_cross_slot 0

        # Retrieve data from different slot to verify data has been stored in the correct dictionary in cluster-enabled setup
        # during cross-slot operation from the above lua function.
        assert_equal "bar" [r 0 get foo]
        assert_equal "foo" [r 0 get bar]
    }

    test {Cross slot commands are also blocked if they disagree with pre-declared keys} {
        assert_error "ERR Script attempted to access keys that do not hash to the same slot*" {
            r 0 eval {#!lua
                redis.call('set', 'foo', 'bar')
                return 'OK'
            } 1 bar}
    }

    test {Cross slot commands are allowed by default if they disagree with pre-declared keys} {
        r 0 flushall
        r 0 eval "redis.call('set', 'foo', 'bar')" 1 bar

        # Make sure the script writes to the right slot
        assert_equal 1 [r 0 cluster COUNTKEYSINSLOT 12182] ;# foo slot
        assert_equal 0 [r 0 cluster COUNTKEYSINSLOT 5061] ;# bar slot
    }

    test "Function no-cluster flag" {
        R 0 function load {#!lua name=test
            server.register_function{function_name='f1', callback=function() return 'hello' end, flags={'no-cluster'}}
        }
        catch {R 0 fcall f1 0} e
        assert_match {*Can not run script on cluster, 'no-cluster' flag is set*} $e
    }

    test "Script no-cluster flag" {
        catch {
            R 0 eval {#!lua flags=no-cluster
                return 1
            } 0
        } e

        assert_match {*Can not run script on cluster, 'no-cluster' flag is set*} $e
    }

    test "Calling cluster slots in scripts is OK" {
        assert_equal [lsort [r 0 cluster slots]] [lsort [r 0 eval "return redis.call('cluster', 'slots')" 0]]
    }

    test "Calling cluster shards in scripts is OK" {
        assert_equal [lsort [r 0 cluster shards]] [lsort [r 0 eval "return redis.call('cluster', 'shards')" 0]]
    }

    test "Cross-slot command in a script does not break later script calls" {
        assert_error "*non local key*" {r 0 eval "return redis.call('mget', 'foo', 'bar')" 0}
        assert_equal PONG [r 0 eval "return redis.call('ping')" 0]
    }
}

start_cluster 1 1 {tags {external:skip cluster}} {
    test "Write command in script on readonly replica returns READONLY" {
        R 1 READONLY
        catch {R 1 eval {return redis.call('del', KEYS[1])} 1 script_ro_key} err
        assert_match {*READONLY You can't write against a read only replica. script:*} $err
    }

    test "Write command in read-only script on readonly replica is rejected" {
        R 1 READONLY
        catch {R 1 eval_ro {return redis.call('del', KEYS[1])} 1 script_ro_key} err
        assert_match {*Write commands are not allowed from read-only scripts*} $err
    }
}

start_cluster 2 0 {tags {external:skip cluster}} {
    test "Script stays killable after its write to a non-local key is rejected" {
        R 0 flushall
        set old_threshold [lindex [R 0 config get busy-reply-threshold] 1]
        R 0 config set busy-reply-threshold 10

        set rd [valkey_deferring_client 0]

        # The test_config_set, test_defer and test_defer_fail helpers don't
        # exist on this branch, so catch a failure, clean up, then rethrow.
        set errcode [catch {
            $rd eval "server.pcall('del', 'foo'); while true do end" 0
            wait_for_condition 100 50 {
                [catch {R 0 ping} e] && [string match {BUSY*} $e]
            } else {
                fail "script never became busy"
            }

            # Nothing was written, so SCRIPT KILL must not reply UNKILLABLE.
            catch {R 0 script kill} e
            assert_equal OK $e
            assert_error {ERR*killed by user*} {$rd read}
            assert_equal 0 [R 0 dbsize]
        } errmsg options]
        if {$errcode} {
            # Don't leave the server stuck in the script on failure.
            catch {R 0 shutdown nosave}
        }
        $rd close
        catch {R 0 config set busy-reply-threshold $old_threshold}
        if {$errcode} {
            return -options $options $errmsg
        }
    }
}

start_cluster 1 0 {tags {external:skip cluster}} {
    test "SCRIPT KILL works after a script's cross-slot write was rejected" {
        R 0 flushall
        set old_threshold [lindex [R 0 config get busy-reply-threshold] 1]
        R 0 config set busy-reply-threshold 10

        set rd [valkey_deferring_client 0]

        # The test_config_set, test_defer and test_defer_fail helpers don't
        # exist on this branch, so catch a failure, clean up, then rethrow.
        set errcode [catch {
            # baz and bar hash to different slots, both owned by node 0.
            $rd eval {#!lua
                server.pcall('get', 'baz')
                server.pcall('set', 'bar', 'x')
                while true do end
            } 0
            wait_for_condition 100 50 {
                [catch {r 0 ping} e] && [string match {BUSY*} $e]
            } else {
                fail "script never became busy"
            }

            # The rejected write must not mark the script as having written.
            catch {R 0 script kill} e
            assert_equal OK $e
            assert_error {ERR*killed by user*} {$rd read}
            assert_equal 0 [R 0 dbsize]
        } errmsg options]
        if {$errcode} {
            # Don't leave the server stuck in the script on failure.
            catch {R 0 shutdown nosave}
        }
        $rd close
        catch {R 0 config set busy-reply-threshold $old_threshold}
        if {$errcode} {
            return -options $options $errmsg
        }
    }
}
