start_server {tags {"string"}} {
    test {SET and GET an item} {
        r set x foobar
        r get x
    } {foobar}

    test {SET and GET an empty item} {
        r set x {}
        r get x
    } {}

    test {Very big payload in GET/SET} {
        set buf [string repeat "abcd" 1000000]
        r set foo $buf
        r get foo
    } [string repeat "abcd" 1000000]

    tags {"slow"} {
        test {Very big payload random access} {
            set err {}
            array set payload {}
            for {set j 0} {$j < 100} {incr j} {
                set size [expr 1+[randomInt 100000]]
                set buf [string repeat "pl-$j" $size]
                set payload($j) $buf
                r set bigpayload_$j $buf
            }
            for {set j 0} {$j < 1000} {incr j} {
                set index [randomInt 100]
                set buf [r get bigpayload_$index]
                if {$buf != $payload($index)} {
                    set err "Values differ: I set '$payload($index)' but I read back '$buf'"
                    break
                }
            }
            unset payload
            set _ $err
        } {}

        test {SET 10000 numeric keys and access all them in reverse order} {
            r flushdb
            set err {}
            for {set x 0} {$x < 10000} {incr x} {
                r set $x $x
            }
            set sum 0
            for {set x 9999} {$x >= 0} {incr x -1} {
                set val [r get $x]
                if {$val ne $x} {
                    set err "Element at position $x is $val instead of $x"
                    break
                }
            }
            set _ $err
        } {}

        test {DBSIZE should be 10000 now} {
            r dbsize
        } {10000}
    }

    test {memoryusage of string} {
        # Simple test
        set key "key"
        set value "value"
        r set $key $value
        assert_lessthan_equal [expr [string length $key] + [string length $value]] [r memory usage key]

        # Big value
        set key "key"
        set value [string repeat A 100000]
        r set $key $value
        assert_lessthan_equal [expr [string length $key] + [string length $value]] [r memory usage key]

        # Big key
        set key [string repeat A 100000]
        set value "value"
        r set $key $value
        assert_lessthan_equal [expr [string length $key] + [string length $value]] [r memory usage key]

        # Big key for int
        set key [string repeat B 100000]
        r incr $key
        assert_lessthan_equal [string length $key] [r memory usage $key]
    }

    test "SETNX target key missing" {
        r del novar
        assert_equal 1 [r setnx novar foobared]
        assert_equal "foobared" [r get novar]
    }

    test "SETNX target key exists" {
        r set novar foobared
        assert_equal 0 [r setnx novar blabla]
        assert_equal "foobared" [r get novar]
    }

    test "SETNX against not-expired volatile key" {
        r set x 10
        r expire x 10000
        assert_equal 0 [r setnx x 20]
        assert_equal 10 [r get x]
    }

    test "SETNX against expired volatile key" {
        # Make it very unlikely for the key this test uses to be expired by the
        # active expiry cycle. This is tightly coupled to the implementation of
        # active expiry and dbAdd() but currently the only way to test that
        # SETNX expires a key when it should have been.
        for {set x 0} {$x < 9999} {incr x} {
            r setex key-$x 3600 value
        }

        # This will be one of 10000 expiring keys. A cycle is executed every
        # 100ms, sampling 10 keys for being expired or not.  This key will be
        # expired for at most 1s when we wait 2s, resulting in a total sample
        # of 100 keys. The probability of the success of this test being a
        # false positive is therefore approx. 1%.
        r set x 10
        r expire x 1

        # Wait for the key to expire
        after 2000

        assert_equal 1 [r setnx x 20]
        assert_equal 20 [r get x]
    }

    test "GETEX EX option" {
        r del foo
        r set foo bar
        r getex foo ex 10
        assert_range [r ttl foo] 5 10
    }

    test "GETEX PX option" {
        r del foo
        r set foo bar
        r getex foo px 10000
        assert_range [r pttl foo] 5000 10000
    }

    test "GETEX EXAT option" {
        r del foo
        r set foo bar
        r getex foo exat [expr [clock seconds] + 10]
        assert_range [r ttl foo] 5 10
    }

    test "GETEX PXAT option" {
        r del foo
        r set foo bar
        r getex foo pxat [expr [clock milliseconds] + 10000]
        assert_range [r pttl foo] 5000 10000
    }

    test "GETEX PERSIST option" {
        r del foo
        r set foo bar ex 10
        assert_range [r ttl foo] 5 10
        r getex foo persist
        assert_equal -1 [r ttl foo]
    }

    test "GETEX no option" {
        r del foo
        r set foo bar
        r getex foo
        assert_equal bar [r getex foo]
    }

    test "GETEX syntax errors" {
        set ex {}
        catch {r getex foo nonexistent-option} ex
        set ex
    } {*syntax*}

    test "GETEX and GET expired key or not exist" {
        r del foo
        r set foo bar px 1
        after 2
        assert_equal {} [r getex foo]
        assert_equal {} [r get foo]
    }

    test "GETEX no arguments" {
         set ex {}
         catch {r getex} ex
         set ex
     } {*wrong number of arguments for 'getex' command}

    test "GETDEL command" {
        r del foo
        r set foo bar
        assert_equal bar [r getdel foo ]
        assert_equal {} [r getdel foo ]
    }

    test {GETDEL propagate as DEL command to replica} {
        r del missing
        set repl [attach_to_replication_stream]
        assert_equal {} [r getdel missing]
        r set foo bar
        r getdel foo
        assert_replication_stream $repl {
            {select *}
            {set foo bar}
            {del foo}
        }
        close_replication_stream $repl
    } {} {needs:repl}

    test {GETDEL against key with wrong type} {
        r del foo
        r lpush foo bar
        assert_error "WRONGTYPE*" {r getdel foo}
        assert_equal 1 [r exists foo]
    }

    test {GETEX without argument does not propagate to replica} {
        set repl [attach_to_replication_stream]
        r set foo bar
        r getex foo
        r del foo
        assert_replication_stream $repl {
            {select *}
            {set foo bar}
            {del foo}
        }
        close_replication_stream $repl
    } {} {needs:repl}

    test {MGET} {
        r flushdb
        r set foo{t} BAR
        r set bar{t} FOO
        r mget foo{t} bar{t}
    } {BAR FOO}

    test {MGET against nonexistent key} {
        r mget foo{t} baazz{t} bar{t}
    } {BAR {} FOO}

    test {MGET against non-string key} {
        r sadd myset{t} ciao
        r sadd myset{t} bau
        r mget foo{t} baazz{t} bar{t} myset{t}
    } {BAR {} FOO {}}

    test {MGET expiry snapshot across encoded reply buffers} {
        set old_logging [lindex [r config get commandlog-reply-larger-than] 1]
        set old_limits [lindex [r config get client-output-buffer-limit] 1]
        r config set commandlog-reply-larger-than -1
        r config set client-output-buffer-limit {normal 0 0 0}
        set old_prefetch [lindex [r config get prefetch-batch-max-size] 1]
        set old_copy_threads [lindex [r config get min-io-threads-avoid-copy-reply] 1]
        r config set prefetch-batch-max-size 16
        r config set min-io-threads-avoid-copy-reply 1
        set value [string repeat e 128]
        set keys [lrepeat 20000 mget_expiring{t}]
        foreach limit {{normal 0 0 0} {normal 1gb 0 0}} {
            r config set client-output-buffer-limit $limit
            r multi
            r set mget_expiring{t} $value px 1
            r mget {*}$keys
            set replies [r exec]
            assert_equal OK [lindex $replies 0]
            assert_equal [lrepeat 20000 $value] [lindex $replies 1]
        }
        r config set commandlog-reply-larger-than $old_logging
        r config set client-output-buffer-limit $old_limits
        r config set prefetch-batch-max-size $old_prefetch
        r config set min-io-threads-avoid-copy-reply $old_copy_threads
        r del mget_expiring{t}
    }

    test {MGET mixed replies across encoded reply buffers} {
        set old_logging [lindex [r config get commandlog-reply-larger-than] 1]
        set old_limits [lindex [r config get client-output-buffer-limit] 1]
        r config set commandlog-reply-larger-than -1
        r config set client-output-buffer-limit {normal 0 0 0}
        set old_prefetch [lindex [r config get prefetch-batch-max-size] 1]
        set old_copy_threads [lindex [r config get min-io-threads-avoid-copy-reply] 1]
        r config set min-io-threads-avoid-copy-reply 1
        set raw [string repeat r 256]
        r set mget_raw{t} $raw
        r set mget_emb{t} small
        r set mget_int{t} 123
        r lpush mget_list{t} item
        set keys {}
        set expected {}
        for {set i 0} {$i < 300} {incr i} {
            lappend keys mget_raw{t} mget_emb{t} mget_int{t} mget_missing{t} mget_list{t}
            lappend expected $raw small 123 {} {}
        }
        foreach logging {-1 1048576} {
            r config set commandlog-reply-larger-than $logging
            foreach limit {{normal 0 0 0} {normal 1gb 0 0}} {
                r config set client-output-buffer-limit $limit
                foreach batch_size {0 1 2 16 128} {
                    r config set prefetch-batch-max-size $batch_size
                    assert_equal $expected [r mget {*}$keys]
                }
            }
        }
        wait_for_condition 50 10 {
            [r object refcount mget_raw{t}] == 1
        } else {
            fail "MGET retained a temporary reference after replies drained"
        }
        r config set commandlog-reply-larger-than -1
        r config set client-output-buffer-limit {normal 0 0 0}

        set rd [valkey_deferring_client]
        $rd client reply off
        $rd mget {*}$keys
        $rd client reply on
        assert_equal OK [$rd read]
        $rd ping
        assert_equal PONG [$rd read]
        $rd close

        r config set commandlog-reply-larger-than $old_logging
        r config set client-output-buffer-limit $old_limits
        r config set prefetch-batch-max-size $old_prefetch
        r config set min-io-threads-avoid-copy-reply $old_copy_threads
        r del mget_raw{t} mget_emb{t} mget_int{t} mget_list{t}
    }

    test {GETSET (set new value)} {
        r del foo
        list [r getset foo xyz] [r get foo]
    } {{} xyz}

    test {GETSET (replace old value)} {
        r set foo bar
        list [r getset foo xyz] [r get foo]
    } {bar xyz}

    test {MSET base case} {
        r mset x{t} 10 y{t} "foo bar" z{t} "x x x x x x x\n\n\r\n"
        r mget x{t} y{t} z{t}
    } [list 10 {foo bar} "x x x x x x x\n\n\r\n"]

    test {MSET/MSETNX wrong number of args} {
        assert_error {*wrong number of arguments for 'mset' command} {r mset x{t} 10 y{t} "foo bar" z{t}}
        assert_error {*wrong number of arguments for 'msetnx' command} {r msetnx x{t} 20 y{t} "foo bar" z{t}}
    }

    test {MSET with already existing - same key twice} {
        r set x{t} x
        list [r mset x{t} xxx x{t} yyy] [r get x{t}]
    } {OK yyy}

    test {MSETNX with already existent key} {
        list [r msetnx x1{t} xxx y2{t} yyy x{t} 20] [r exists x1{t}] [r exists y2{t}]
    } {0 0 0}

    test {MSETNX with not existing keys} {
        list [r msetnx x1{t} xxx y2{t} yyy] [r get x1{t}] [r get y2{t}]
    } {1 xxx yyy}

    test {MSETNX with not existing keys - same key twice} {
        r del x1{t}
        list [r msetnx x1{t} xxx x1{t} yyy] [r get x1{t}]
    } {1 yyy}

    test {MSETNX with already existing keys - same key twice} {
        list [r msetnx x1{t} xxx x1{t} zzz] [r get x1{t}]
    } {0 yyy}

    test {MSETEX with illegal arguments} {
        assert_error "ERR wrong number of arguments for 'msetex' command" {r msetex}
        assert_error "ERR wrong number of arguments for 'msetex' command" {r msetex key value}

        assert_error "ERR invalid numkeys value or out of range" {r msetex 0 key1{t} value}
        assert_error "ERR invalid numkeys value or out of range" {r msetex -1 key1{t} value}
        assert_error "ERR invalid numkeys value or out of range" {r msetex 1.5 key1{t} value}
        assert_error "ERR invalid numkeys value or out of range" {r msetex numkeys key1{t} value}

        assert_error "ERR syntax error" {r msetex 2 key1{t} value}
        assert_error "ERR syntax error" {r msetex 2 key1{t} value key{2}}

        assert_error "ERR syntax error" {r msetex 1 key1{t} value key{2}}
        assert_error "ERR syntax error" {r msetex 1 key1{t} value key{2} value}

        assert_error "ERR syntax error" {r msetex 1 key1{t} value nx xx}
        assert_error "ERR syntax error" {r msetex 1 key1{t} value xx nx}

        foreach ex_flag {ex px exat pxat} {
            assert_error "ERR syntax error" {r msetex 1 key1{t} value $ex_flag}
            assert_error "ERR invalid expire time in 'msetex' command" {r msetex 1 key1{t} value $ex_flag 0}
            assert_error "ERR invalid expire time in 'msetex' command" {r msetex 1 key1{t} value $ex_flag -1}
            assert_error "ERR value is not an integer or out of range" {r msetex 1 key1{t} value $ex_flag 1.5}
            assert_error "ERR value is not an integer or out of range" {r msetex 1 key1{t} value $ex_flag foo}
        }

        assert_error "ERR syntax error" {r msetex 1 key1{t} value ex 1 px 1}
        assert_error "ERR syntax error" {r msetex 1 key1{t} value ex 1 exat 1}
        assert_error "ERR syntax error" {r msetex 1 key1{t} value px 1 ex 1}
        assert_error "ERR syntax error" {r msetex 1 key1{t} value px 1 exat 1}
        assert_error "ERR syntax error" {r msetex 1 key1{t} value ex 1 keepttl}
        assert_error "ERR syntax error" {r msetex 1 key1{t} value keepttl pxat 1}

        assert_error "ERR syntax error" {r msetex 1 key1{t} value ex 1 wrong_option}
        assert_error "ERR syntax error" {r msetex 1 key1{t} value ex 1 wrong_option 1}

        # Test for (2 + numkeys * 2) overflow protection
        assert_error "ERR syntax error" {r msetex 2147483646 key1{t} value}
        assert_error "ERR syntax error" {r msetex 2147483647 key1{t} value}
        assert_error "ERR invalid numkeys value or out of range" {r msetex 2147483648 key1{t} value}
        assert_error "ERR syntax error" {r msetex 1073741822 key1{t} value}
        assert_error "ERR syntax error" {r msetex 1073741823 key1{t} value}
    }

    test {MSETEX with EX option - set the specified expire time, in seconds} {
        r del key1{t} key2{t}
        r msetex 2 key1{t} val1 key2{t} val2 ex 10
        assert_equal {val1 val2} [r mget key1{t} key2{t}]
        assert_range [r ttl key1{t}] 5 10
        assert_range [r ttl key2{t}] 5 10
    }

    test {MSETEX with PX option - set the specified expire time, in milliseconds} {
        r del key1{t} key2{t}
        r msetex 2 key1{t} val1 key2{t} val2 px 10000
        assert_equal {val1 val2} [r mget key1{t} key2{t}]
        assert_range [r pttl key1{t}] 5000 10000
        assert_range [r pttl key2{t}] 5000 10000
    }

    test {MSETEX with EXAT option- Set the specified Unix time at which the keys will expire, in seconds} {
        r del key1{t} key2{t}
        r msetex 2 key1{t} val1 key2{t} val2 exat [expr [clock seconds] + 10]
        assert_equal {val1 val2} [r mget key1{t} key2{t}]
        assert_range [r ttl key1{t}] 5 10
        assert_range [r ttl key2{t}] 5 10
    }

    test {MSETEX with PXAT option - set the specified Unix time at which the keys will expire, in milliseconds} {
        r del key1{t} key2{t}
        r msetex 2 key1{t} val1 key2{t} val2 pxat [expr [clock milliseconds] + 10000]
        assert_equal {val1 val2} [r mget key1{t} key2{t}]
        assert_range [r pttl key1{t}] 5000 10000
        assert_range [r pttl key2{t}] 5000 10000
    }

    test {MSETEX with past EXAT/PXAT - key stored but logically expired} {
        r debug set-active-expire 0
        r flushall

        assert_equal 1 [r msetex 1 key1{t} val1 exat [expr [clock seconds] - 100]]
        assert_equal 1 [r msetex 1 key2{t} val2 pxat [expr [clock milliseconds] - 100000]]

        set repl [attach_to_replication_stream]

        assert_equal 2 [r dbsize]
        assert_equal 0 [r exists key1{t} key2{t}]
        assert_equal 0 [r dbsize]

        assert_replication_stream $repl {
            {multi}
            {select *}
            {unlink *}
            {unlink *}
            {exec}
        }
        close_replication_stream $repl

        assert_equal {OK} [r debug set-active-expire 1]
    } {} {needs:debug needs:repl}

    test {MSETEX lazy expire with all expiration options} {
        r debug set-active-expire 0
        r del key1{t} key2{t} key3{t} key4{t}

        r msetex 1 key1{t} val1 ex 1
        r msetex 1 key2{t} val2 px 1
        r msetex 1 key3{t} val3 exat [expr [clock seconds] - 1]
        r msetex 1 key4{t} val4 pxat [expr [clock milliseconds] - 1]

        set repl [attach_to_replication_stream]

        wait_for_condition 5 1000 {
            [r exists key1{t}] eq 0 &&
            [r exists key2{t}] eq 0 &&
            [r exists key3{t}] eq 0 &&
            [r exists key4{t}] eq 0
        } else {
            fail "Keys did not expire"
        }

        assert_replication_stream $repl {
            {select *}
            {unlink *}
            {unlink *}
            {unlink *}
            {unlink *}
        }
        close_replication_stream $repl

        assert_equal {OK} [r debug set-active-expire 1]
    } {} {needs:debug needs:repl}

    test {MSETEX active expire with all expiration options} {
        r debug set-active-expire 0
        r flushall
        r config resetstat

        r msetex 1 key1{t} val1 ex 1
        r msetex 1 key2{t} val2 px 1
        r msetex 1 key3{t} val3 exat [expr [clock seconds] - 1]
        r msetex 1 key4{t} val4 pxat [expr [clock milliseconds] - 1]

        set repl [attach_to_replication_stream]
        r debug set-active-expire 1

        wait_for_condition 5 1000 {
            [s expired_keys] eq 4
        } else {
            fail "Keys did not expire"
        }

        assert_replication_stream $repl {
            {select *}
            {unlink *}
            {unlink *}
            {unlink *}
            {unlink *}
        }
        close_replication_stream $repl
    } {} {needs:debug needs:repl}

    test {MSETEX with KEEPTTL option - retain the time to live associated with the keys} {
        # TTL should be retained
        r del key1{t} key2{t}
        r msetex 2 key1{t} val1 key2{t} val2 ex 100
        set key1_ttl [r ttl key1{t}]
        set key2_ttl [r ttl key2{t}]
        r msetex 2 key1{t} newval1 key2{t} newval2 keepttl
        assert_equal {newval1 newval2} [r mget key1{t} key2{t}]
        assert_range [r ttl key1{t}] [expr $key1_ttl - 10] $key1_ttl
        assert_range [r ttl key2{t}] [expr $key2_ttl - 10] $key2_ttl

        # New key has no TTL
        r del key1{t} key2{t}
        r msetex 2 key1{t} val1 key2{t} val2 keepttl
        assert_equal {val1 val2} [r mget key1{t} key2{t}]
        assert_equal -1 [r ttl key1{t}]
        assert_equal -1 [r ttl key2{t}]
    }

    test {MSETEX with NX option - only set the keys if all keys do not already exist} {
        # All keys don't exist
        r del key1{t} key2{t}
        assert_equal 1 [r msetex 2 key1{t} val1 key2{t} val2 nx]
        assert_equal "val1" [r get key1{t}]
        assert_equal "val2" [r get key2{t}]

        # NX fails when key exists
        r del key1{t} key2{t}
        r set key1{t} existing
        assert_equal 0 [r msetex 2 key1{t} val1 key2{t} val2 nx]
        # key1 value should be unchanged
        assert_equal "existing" [r get key1{t}]
        # key2 should not be set
        assert_equal {} [r get key2{t}]

        # NX fails when key exists - all keys exist
        r mset key1{t} existing key2{t} existing
        assert_equal 0 [r msetex 2 key1{t} val1 key2{t} val2 nx]
        assert_equal "existing" [r get key1{t}]
        assert_equal "existing" [r get key2{t}]
    }

    test {MSETEX with XX option - only set the keys if all keys already exist} {
        # All keys exist
        r mset key1{t} existing key2{t} existing
        assert_equal 1 [r msetex 2 key1{t} val1 key2{t} val2 xx]
        assert_equal "val1" [r get key1{t}]
        assert_equal "val2" [r get key2{t}]

        # XX fails when key does not exist
        r set key1{t} existing
        r del key2{t}
        assert_equal 0 [r msetex 2 key1{t} val1 key2{t} val2 xx]
        # key1 should not be changed
        assert_equal "existing" [r get key1{t}]
        # key2 should still not exist
        assert_equal 0 [r exists key2{t}]

        # XX fails when key does not exist - all keys don't exist
        r del key1{t} key2{t}
        assert_equal 0 [r msetex 2 key1{t} val1 key2{t} val2 xx]
        # key1 and key2 should still not exist
        assert_equal 0 [r exists key1{t} key2{t}]
    }

    test {MSETEX with NX and EX options combined} {
        r del key1{t} key2{t}
        assert_equal 1 [r msetex 2 key1{t} val1 key2{t} val2 nx ex 10]
        assert_equal {val1 val2} [r mget key1{t} key2{t}]
        assert_range [r ttl key1{t}] 5 10
        assert_range [r ttl key2{t}] 5 10
    }

    test {MSETEX with XX and PX options combined} {
        r mset key1{t} old1 key2{t} old2
        assert_equal 1 [r msetex 2 key1{t} val1 key2{t} val2 xx px 10000]
        assert_equal {val1 val2} [r mget key1{t} key2{t}]
        assert_range [r pttl key1{t}] 5000 10000
        assert_range [r pttl key2{t}] 5000 10000
    }

    test {MSETEX with expired keys using NX} {
        r debug set-active-expire 0
        r del key1{t}
        r set key1{t} oldval px 1
        after 10
        # Key should be logically expired
        assert_equal 1 [r msetex 1 key1{t} newval nx]
        assert_equal "newval" [r get key1{t}]
        assert_equal {OK} [r debug set-active-expire 1]
    } {} {needs:debug}

    test {MSETEX with expired keys using XX} {
        r debug set-active-expire 0
        r del key1{t}
        r set key1{t} oldval px 1
        after 10
        # Key should be logically expired, so XX should fail and key deleted by the XX check
        assert_equal 0 [r msetex 1 key1{t} newval xx]
        assert_error {ERR no such key} {r debug object key1{t}}
        assert_equal {OK} [r debug set-active-expire 1]
    } {} {needs:debug}

    test {MSETEX with same key twice - last value wins} {
        r del key1{t}
        assert_equal 1 [r msetex 2 key1{t} val1 key1{t} val2]
        assert_equal "val2" [r get key1{t}]
    }

    test {MSETEX overwrites existing keys without options} {
        r mset key1{t} old1 key2{t} old2
        assert_equal 1 [r msetex 2 key1{t} new1 key2{t} new2]
        assert_equal {new1 new2} [r mget key1{t} key2{t}]
    }

    test {MSETEX removes TTL when setting without expiration options} {
        r del key1{t} key2{t}
        r set key1{t} old1 ex 100
        r set key2{t} old2 ex 100
        r msetex 2 key1{t} new1 key2{t} new2
        assert_equal {new1 new2} [r mget key1{t} key2{t}]
        assert_equal -1 [r ttl key1{t}]
        assert_equal -1 [r ttl key2{t}]
    }

    test {MSETEX propagate as MSETEX with PXAT to replica} {
        r del key1{t} key2{t} key3{t} key4{t} key5{t} key6{t} key7{t} key8{t}
        set repl [attach_to_replication_stream]
        r msetex 2 key1{t} val1 key2{t} val2
        assert_equal 0 [r msetex 2 key1{t} val1 key2{t} val2 nx]
        r msetex 2 key1{t} val1 key2{t} val2 ex 100
        r msetex 2 key3{t} val3 key4{t} val4 exat [expr [clock seconds] + 100]
        r msetex 2 key5{t} val5 key6{t} val6 px 100000
        r msetex 2 key7{t} val7 key8{t} val8 pxat [expr [clock milliseconds] + 100000]
        assert_replication_stream $repl {
            {select *}
            {msetex 2 key1{t} val1 key2{t} val2}
            {msetex 2 key1{t} val1 key2{t} val2 PXAT *}
            {msetex 2 key3{t} val3 key4{t} val4 PXAT *}
            {msetex 2 key5{t} val5 key6{t} val6 PXAT *}
            {msetex 2 key7{t} val7 key8{t} val8 pxat *}
        }
        close_replication_stream $repl
    } {} {needs:repl}

    test {MSETEX keyspace notifications} {
        r config set notify-keyspace-events KEA
        r del key1{t} key2{t}

        set rd [valkey_deferring_client]
        assert_equal {1 2} [psubscribe $rd {__keyspace@* __keyevent@*}]

        # Should receive set and expire events for each key
        r msetex 2 key1{t} val1 key2{t} val2 ex 100

        # key1 notifications
        assert_match "pmessage __keyspace@* __keyspace@*__:key1{t} set" [$rd read]
        assert_match "pmessage __keyevent@* __keyevent@*__:set key1{t}" [$rd read]
        assert_match "pmessage __keyspace@* __keyspace@*__:key1{t} expire" [$rd read]
        assert_match "pmessage __keyevent@* __keyevent@*__:expire key1{t}" [$rd read]

        # key2 notifications
        assert_match "pmessage __keyspace@* __keyspace@*__:key2{t} set" [$rd read]
        assert_match "pmessage __keyevent@* __keyevent@*__:set key2{t}" [$rd read]
        assert_match "pmessage __keyspace@* __keyspace@*__:key2{t} expire" [$rd read]
        assert_match "pmessage __keyevent@* __keyevent@*__:expire key2{t}" [$rd read]

        $rd close
        r config set notify-keyspace-events ""
    }

    test "STRLEN against non-existing key" {
        assert_equal 0 [r strlen notakey]
    }

    test "STRLEN against integer-encoded value" {
        r set myinteger -555
        assert_equal 4 [r strlen myinteger]
    }

    test "STRLEN against plain string" {
        r set mystring "foozzz0123456789 baz"
        assert_equal 20 [r strlen mystring]
    }

    test "SETBIT against non-existing key" {
        r del mykey
        assert_equal 0 [r setbit mykey 1 1]
        assert_equal [binary format B* 01000000] [r get mykey]
    }

    test "SETBIT against string-encoded key" {
        # Ascii "@" is integer 64 = 01 00 00 00
        r set mykey "@"

        assert_equal 0 [r setbit mykey 2 1]
        assert_equal [binary format B* 01100000] [r get mykey]
        assert_equal 1 [r setbit mykey 1 0]
        assert_equal [binary format B* 00100000] [r get mykey]
    }

    test "SETBIT against integer-encoded key" {
        # Ascii "1" is integer 49 = 00 11 00 01
        r set mykey 1
        assert_encoding int mykey

        assert_equal 0 [r setbit mykey 6 1]
        assert_equal [binary format B* 00110011] [r get mykey]
        assert_equal 1 [r setbit mykey 2 0]
        assert_equal [binary format B* 00010011] [r get mykey]
    }

    test "SETBIT against key with wrong type" {
        r del mykey
        r lpush mykey "foo"
        assert_error "WRONGTYPE*" {r setbit mykey 0 1}
    }

    test "SETBIT with out of range bit offset" {
        r del mykey
        assert_error "*out of range*" {r setbit mykey [expr 4*1024*1024*1024] 1}
        assert_error "*out of range*" {r setbit mykey -1 1}
    }

    test "SETBIT with non-bit argument" {
        r del mykey
        assert_error "*out of range*" {r setbit mykey 0 -1}
        assert_error "*out of range*" {r setbit mykey 0  2}
        assert_error "*out of range*" {r setbit mykey 0 10}
        assert_error "*out of range*" {r setbit mykey 0 20}
    }

    test "SETBIT fuzzing" {
        set str ""
        set len [expr 256*8]
        r del mykey

        for {set i 0} {$i < 2000} {incr i} {
            set bitnum [randomInt $len]
            set bitval [randomInt 2]
            set fmt [format "%%-%ds%%d%%-s" $bitnum]
            set head [string range $str 0 $bitnum-1]
            set tail [string range $str $bitnum+1 end]
            set str [string map {" " 0} [format $fmt $head $bitval $tail]]

            r setbit mykey $bitnum $bitval
            assert_equal [binary format B* $str] [r get mykey]
        }
    }

    test "GETBIT against non-existing key" {
        r del mykey
        assert_equal 0 [r getbit mykey 0]
    }

    test "GETBIT against string-encoded key" {
        # Single byte with 2nd and 3rd bit set
        r set mykey "`"

        # In-range
        assert_equal 0 [r getbit mykey 0]
        assert_equal 1 [r getbit mykey 1]
        assert_equal 1 [r getbit mykey 2]
        assert_equal 0 [r getbit mykey 3]

        # Out-range
        assert_equal 0 [r getbit mykey 8]
        assert_equal 0 [r getbit mykey 100]
        assert_equal 0 [r getbit mykey 10000]
    }

    test "GETBIT against integer-encoded key" {
        r set mykey 1
        assert_encoding int mykey

        # Ascii "1" is integer 49 = 00 11 00 01
        assert_equal 0 [r getbit mykey 0]
        assert_equal 0 [r getbit mykey 1]
        assert_equal 1 [r getbit mykey 2]
        assert_equal 1 [r getbit mykey 3]

        # Out-range
        assert_equal 0 [r getbit mykey 8]
        assert_equal 0 [r getbit mykey 100]
        assert_equal 0 [r getbit mykey 10000]
    }

    test "SETRANGE against non-existing key" {
        r del mykey
        assert_equal 3 [r setrange mykey 0 foo]
        assert_equal "foo" [r get mykey]

        r del mykey
        assert_equal 0 [r setrange mykey 0 ""]
        assert_equal 0 [r exists mykey]

        r del mykey
        assert_equal 4 [r setrange mykey 1 foo]
        assert_equal "\000foo" [r get mykey]
    }

    test "SETRANGE against string-encoded key" {
        r set mykey "foo"
        assert_equal 3 [r setrange mykey 0 b]
        assert_equal "boo" [r get mykey]

        r set mykey "foo"
        assert_equal 3 [r setrange mykey 0 ""]
        assert_equal "foo" [r get mykey]

        r set mykey "foo"
        assert_equal 3 [r setrange mykey 1 b]
        assert_equal "fbo" [r get mykey]

        r set mykey "foo"
        assert_equal 7 [r setrange mykey 4 bar]
        assert_equal "foo\000bar" [r get mykey]
    }

    test "SETRANGE against integer-encoded key" {
        r set mykey 1234
        assert_encoding int mykey
        assert_equal 4 [r setrange mykey 0 2]
        assert_encoding raw mykey
        assert_equal 2234 [r get mykey]

        # Shouldn't change encoding when nothing is set
        r set mykey 1234
        assert_encoding int mykey
        assert_equal 4 [r setrange mykey 0 ""]
        assert_encoding int mykey
        assert_equal 1234 [r get mykey]

        r set mykey 1234
        assert_encoding int mykey
        assert_equal 4 [r setrange mykey 1 3]
        assert_encoding raw mykey
        assert_equal 1334 [r get mykey]

        r set mykey 1234
        assert_encoding int mykey
        assert_equal 6 [r setrange mykey 5 2]
        assert_encoding raw mykey
        assert_equal "1234\0002" [r get mykey]
    }

    test "SETRANGE against key with wrong type" {
        r del mykey
        r lpush mykey "foo"
        assert_error "WRONGTYPE*" {r setrange mykey 0 bar}
    }

    test "SETRANGE with out of range offset" {
        r del mykey
        assert_error "*maximum allowed size*" {r setrange mykey [expr 512*1024*1024-4] world}

        r set mykey "hello"
        assert_error "*out of range*" {r setrange mykey -1 world}
        assert_error "*maximum allowed size*" {r setrange mykey [expr 512*1024*1024-4] world}
    }

    test "GETRANGE against non-existing key" {
        r del mykey
        assert_equal "" [r getrange mykey 0 -1]
    }

    test "GETRANGE against wrong key type" {
        r lpush lkey1 "list"
        assert_error {WRONGTYPE Operation against a key holding the wrong kind of value*} {r getrange lkey1 0 -1}
    }

    test "GETRANGE against string value" {
        r set mykey "Hello World"
        assert_equal "Hell" [r getrange mykey 0 3]
        assert_equal "Hello World" [r getrange mykey 0 -1]
        assert_equal "orld" [r getrange mykey -4 -1]
        assert_equal "" [r getrange mykey 5 3]
        assert_equal " World" [r getrange mykey 5 5000]
        assert_equal "Hello World" [r getrange mykey -5000 10000]
    }

    test "GETRANGE against integer-encoded value" {
        r set mykey 1234
        assert_equal "123" [r getrange mykey 0 2]
        assert_equal "1234" [r getrange mykey 0 -1]
        assert_equal "234" [r getrange mykey -3 -1]
        assert_equal "" [r getrange mykey 5 3]
        assert_equal "4" [r getrange mykey 3 5000]
        assert_equal "1234" [r getrange mykey -5000 10000]
    }

    test "GETRANGE fuzzing" {
        for {set i 0} {$i < 1000} {incr i} {
            r set bin [set bin [randstring 0 1024 binary]]
            set _start [set start [randomInt 1500]]
            set _end [set end [randomInt 1500]]
            if {$_start < 0} {set _start "end-[abs($_start)-1]"}
            if {$_end < 0} {set _end "end-[abs($_end)-1]"}
            assert_equal [string range $bin $_start $_end] [r getrange bin $start $end]
        }
    }

    test "Coverage: SUBSTR" {
        r set key abcde
        assert_equal "a" [r substr key 0 0]
        assert_equal "abcd" [r substr key 0 3]
        assert_equal "bcde" [r substr key -4 -1]
        assert_equal "" [r substr key -1 -3]
        assert_equal "" [r substr key 7 8]
        assert_equal "" [r substr nokey 0 1]
    }
    
if {[string match {*jemalloc*} [s mem_allocator]]} {
    test {trim on SET with big value} {
        # set a big value to trigger increasing the query buf
        r set key [string repeat A 100000] 
        # set a smaller value but > PROTO_MBULK_BIG_ARG (32*1024) the server will try to save the query buf itself on the DB.
        r set key [string repeat A 33000]
        # asset the value was trimmed
        assert {[r memory usage key] < 42000}; # 42K to count for Jemalloc's additional memory overhead. 
    }
} ;# if jemalloc

    test {Extended SET can detect syntax errors} {
        set e {}
        catch {r set foo bar non-existing-option} e
        set e
    } {*syntax*}

    test {Extended SET NX option} {
        r del foo
        set v1 [r set foo 1 nx]
        set v2 [r set foo 2 nx]
        list $v1 $v2 [r get foo]
    } {OK {} 1}

    test {Extended SET XX option} {
        r del foo
        set v1 [r set foo 1 xx]
        r set foo bar
        set v2 [r set foo 2 xx]
        list $v1 $v2 [r get foo]
    } {{} OK 2}

    test {Extended SET GET option} {
        r del foo
        r set foo bar
        set old_value [r set foo bar2 GET]
        set new_value [r get foo]
        list $old_value $new_value
    } {bar bar2}

    test {Extended SET GET option with no previous value} {
        r del foo
        set old_value [r set foo bar GET]
        set new_value [r get foo]
        list $old_value $new_value
    } {{} bar}

    test {Extended SET GET option with XX} {
        r del foo
        r set foo bar
        set old_value [r set foo baz GET XX]
        set new_value [r get foo]
        list $old_value $new_value
    } {bar baz}

    test {Extended SET GET option with XX and no previous value} {
        r del foo
        set old_value [r set foo bar GET XX]
        set new_value [r get foo]
        list $old_value $new_value
    } {{} {}}

    test {Extended SET GET option with NX} {
        r del foo
        set old_value [r set foo bar GET NX]
        set new_value [r get foo]
        list $old_value $new_value
    } {{} bar}

    test {Extended SET GET option with NX and previous value} {
        r del foo
        r set foo bar
        set old_value [r set foo baz GET NX]
        set new_value [r get foo]
        list $old_value $new_value
    } {bar bar}

    test {Extended SET GET with incorrect type should result in wrong type error} {
      r del foo
      r rpush foo waffle
      catch {r set foo bar GET} err1
      assert_equal "waffle" [r rpop foo]
      set err1
    } {*WRONGTYPE*}

    test "SET with IFEQ conditional" {
        r del foo

        r set foo "initial_value"

        assert_equal {OK} [r set foo "new_value" ifeq "initial_value"]
        assert_equal "new_value" [r get foo]

        assert_equal {} [r set foo "should_not_set" ifeq "wrong_value"]
        assert_equal "new_value" [r get foo]
    }

    test "SET with IFEQ conditional - non-string current value" {
        r del foo

        r sadd foo "some_set_value"
        assert_error {WRONGTYPE Operation against a key holding the wrong kind of value} {r set foo "new_value" ifeq "some_set_value"}
    }


    test "SET with IFEQ conditional - with get" {
        r del foo

        assert_equal {} [r set foo "new_value" ifeq "initial_value" get]
        assert_equal {} [r get foo]

        r set foo "initial_value"

        assert_equal "initial_value" [r set foo "new_value" ifeq "initial_value" get]
        assert_equal "new_value" [r get foo]
    }

    test "SET with IFEQ conditional - non string current value with get" {
        r del foo

        r sadd foo "some_set_value"

        assert_error {WRONGTYPE Operation against a key holding the wrong kind of value} {r set foo "new_value" ifeq "initial_value" get}
    }

    test "SET with IFEQ conditional - with xx" {
        r del foo
        assert_error {ERR syntax error} {r set foo "new_value" ifeq "initial_value" xx}
    }

    test "SET with IFEQ conditional - with nx" {
        r del foo
        assert_error {ERR syntax error} {r set foo "new_value" ifeq "initial_value" nx}
    }

    test {SET with IFNE conditional} {
        r del foo
        r set foo "initial_value"
        assert_equal {OK} [r set foo "new_value" ifne "wrong_value"]
        assert_equal "new_value" [r get foo]
        assert_equal {} [r set foo "should_not_set" ifne "new_value"]
        assert_equal "new_value" [r get foo]
    }

    test {SET with IFNE conditional - with get} {
        r del foo
        assert_equal {} [r set foo "new_value" ifne "initial_value" get]
        assert_equal "new_value" [r get foo]
        r set foo "initial_value"
        assert_equal "initial_value" [r set foo "new_value" ifne "wrong_value" get]
        assert_equal "new_value" [r get foo]
        assert_equal {new_value} [r set foo "should_not_set" ifne "new_value" get]
    }

    test "SET with IFNE conditional - non string current value with get" {
        r del foo
        r sadd foo "some_set_value"
        assert_error {WRONGTYPE Operation against a key holding the wrong kind of value} \
            {r set foo "new_value" ifne "initial_value" get}
    }

    test {SET IFEQ/IFNE with GET propagates a comparison value spelled GET} {
        r del foo
        set repl [attach_to_replication_stream]
        r set foo GET
        r set foo bar ifeq GET get
        r set foo baz ifne GET get
        assert_replication_stream $repl {
            {select *}
            {set foo GET}
            {set foo bar ifeq GET}
            {set foo baz ifne GET}
        }
        close_replication_stream $repl
    } {} {needs:repl}

    test {Extended SET EX option} {
        r del foo
        r set foo bar ex 10
        set ttl [r ttl foo]
        assert {$ttl <= 10 && $ttl > 5}
    }

    test {Extended SET PX option} {
        r del foo
        r set foo bar px 10000
        set ttl [r ttl foo]
        assert {$ttl <= 10 && $ttl > 5}
    }

    test "Extended SET EXAT option" {
        r del foo
        r set foo bar exat [expr [clock seconds] + 10]
        assert_range [r ttl foo] 5 10
    }

    test "Extended SET PXAT option" {
        r del foo
        r set foo bar pxat [expr [clock milliseconds] + 10000]
        assert_range [r ttl foo] 5 10
    }

    test "SET EXAT / PXAT Expiration time is expired" {
        r debug set-active-expire 0
        set repl [attach_to_replication_stream]

        # Key exists.
        r set foo bar
        r set foo bar exat [expr [clock seconds] - 100]
        assert_error {ERR no such key} {r debug object foo}
        r set foo bar
        r set foo bar pxat [expr [clock milliseconds] - 10000]
        assert_error {ERR no such key} {r debug object foo}

        # Key does not exist.
        r del foo
        r set foo bar exat [expr [clock seconds] - 100]
        assert_error {ERR no such key} {r debug object foo}
        r set foo bar pxat [expr [clock milliseconds] - 10000]
        assert_error {ERR no such key} {r debug object foo}

        r incr foo
        assert_replication_stream $repl {
           {select *}
           {set foo bar}
           {unlink foo}
           {set foo bar}
           {unlink foo}
           {incr foo}
        }

        r debug set-active-expire 1
        close_replication_stream $repl
    } {} {needs:debug needs:repl}

    test {Extended SET using multiple options at once} {
        r set foo val
        assert {[r set foo bar xx px 10000] eq {OK}}
        set ttl [r ttl foo]
        assert {$ttl <= 10 && $ttl > 5}
    }

    test {GETRANGE with huge ranges, Github issue #1844} {
        r set foo bar
        r getrange foo 0 4294967297
    } {bar}

    set rna1 {CACCTTCCCAGGTAACAAACCAACCAACTTTCGATCTCTTGTAGATCTGTTCTCTAAACGAACTTTAAAATCTGTGTGGCTGTCACTCGGCTGCATGCTTAGTGCACTCACGCAGTATAATTAATAACTAATTACTGTCGTTGACAGGACACGAGTAACTCGTCTATCTTCTGCAGGCTGCTTACGGTTTCGTCCGTGTTGCAGCCGATCATCAGCACATCTAGGTTTCGTCCGGGTGTG}
    set rna2 {ATTAAAGGTTTATACCTTCCCAGGTAACAAACCAACCAACTTTCGATCTCTTGTAGATCTGTTCTCTAAACGAACTTTAAAATCTGTGTGGCTGTCACTCGGCTGCATGCTTAGTGCACTCACGCAGTATAATTAATAACTAATTACTGTCGTTGACAGGACACGAGTAACTCGTCTATCTTCTGCAGGCTGCTTACGGTTTCGTCCGTGTTGCAGCCGATCATCAGCACATCTAGGTTT}
    set rnalcs {ACCTTCCCAGGTAACAAACCAACCAACTTTCGATCTCTTGTAGATCTGTTCTCTAAACGAACTTTAAAATCTGTGTGGCTGTCACTCGGCTGCATGCTTAGTGCACTCACGCAGTATAATTAATAACTAATTACTGTCGTTGACAGGACACGAGTAACTCGTCTATCTTCTGCAGGCTGCTTACGGTTTCGTCCGTGTTGCAGCCGATCATCAGCACATCTAGGTTT}

    test {LCS basic} {
        r set virus1{t} $rna1
        r set virus2{t} $rna2
        r LCS virus1{t} virus2{t}
    } $rnalcs

    test {LCS len} {
        r set virus1{t} $rna1
        r set virus2{t} $rna2
        r LCS virus1{t} virus2{t} LEN
    } [string length $rnalcs]

    test {LCS indexes} {
        dict get [r LCS virus1{t} virus2{t} IDX] matches
    } {{{238 238} {239 239}} {{236 236} {238 238}} {{229 230} {236 237}} {{224 224} {235 235}} {{1 222} {13 234}}}

    test {LCS indexes with match len} {
        dict get [r LCS virus1{t} virus2{t} IDX WITHMATCHLEN] matches
    } {{{238 238} {239 239} 1} {{236 236} {238 238} 1} {{229 230} {236 237} 2} {{224 224} {235 235} 1} {{1 222} {13 234} 222}}

    test {LCS indexes with match len and minimum match len} {
        dict get [r LCS virus1{t} virus2{t} IDX WITHMATCHLEN MINMATCHLEN 5] matches
    } {{{1 222} {13 234} 222}}

    test {SETRANGE with huge offset} {
        foreach value {9223372036854775807 2147483647} {
            catch {[r setrange K $value A]} res
            # expecting a different error on 32 and 64 bit systems
            if {![string match "*string exceeds maximum allowed size*" $res] && ![string match "*out of range*" $res]} {
                assert_equal $res "expecting an error"
           }
        }
    }

    test {APPEND modifies the encoding from int to raw} {
        r del foo
        r set foo 1
        assert_encoding "int" foo
        r append foo 2

        set res {}
        lappend res [r get foo]
        assert_encoding "raw" foo
        
        r set bar 12
        assert_encoding "int" bar
        lappend res [r get bar]
    } {12 12}

    test {DELIFEQ non-existing key} {
        r del foo
        assert_equal 0 [r delifeq foo "test"]
    }

    test {DELIFEQ existing key, matching value} {
        r set foo "test"
        assert_equal 1 [r delifeq foo "test"]
    }

    test {DELIFEQ existing key, non-matching value} {
        r set foo "nope"
        assert_equal 0 [r delifeq foo "test"]
    }

    test {DELIFEQ existing key, non-string value} {
        r del foo
        r sadd foo "test"
        assert_error "WRONGTYPE*" {r delifeq foo "test"}
    }

    test {DELIFEQ propagate as DEL command to replica} {
        set repl [attach_to_replication_stream]
        r set foo bar
        r delifeq foo bar
        assert_replication_stream $repl {
            {select *}
            {set foo bar}
            {del foo}
        }
        close_replication_stream $repl
    } {} {needs:repl}

    # DELEX tests
    test {DELEX non-existing key} {
        r del foo
        assert_equal 0 [r delex foo ifeq "test"]
    }

    test {DELEX IFEQ existing key, matching value} {
        r set foo "test"
        assert_equal 1 [r delex foo ifeq "test"]
        assert_equal 0 [r exists foo]
    }

    test {DELEX IFEQ existing key, non-matching value} {
        r set foo "nope"
        assert_equal 0 [r delex foo ifeq "test"]
        assert_equal "nope" [r get foo]
    }

    test {DELEX IFNE existing key, matching value} {
        r set foo "test"
        assert_equal 0 [r delex foo ifne "test"]
        assert_equal "test" [r get foo]
    }

    test {DELEX IFNE existing key, non-matching value} {
        r set foo "nope"
        assert_equal 1 [r delex foo ifne "test"]
        assert_equal 0 [r exists foo]
    }

    test {DELEX existing key, non-string key} {
        r del foo
        r sadd foo "test"
        assert_error "WRONGTYPE*" {r delex foo ifeq "test"}
    }

if {[string match {*jemalloc*} [s mem_allocator]]} {
    test {Memory usage of embedded string value} {
        # The 24 byte size class only exists with an 8 byte quantum, as in the
        # bundled jemalloc. A system jemalloc usually has a 16 byte quantum.
        if {[r debug mallctl arenas.quantum] != 8} {
            skip "needs jemalloc with quantum 8"
        }
        # Check that we can fit 9 bytes of key + value into a 24 byte
        # allocation, including the serverObject itself.
        r set quux xyzzy
        assert_lessthan_equal [r memory usage quux] 24

        # Check that the SDS overhead of the embedded key and value is 6 bytes
        # (sds5 + sds8). This is the memory layout:
        #
        # +-------------------+----------+---------------+----------------+
        # | robj header       | key sds  | sds5 key      | sds8 value     |
        # | excluding val_ptr | hdr size | hdr "quux" \0 | hdr "xyzzy" \0 |
        # | 8 bytes           | 1        | 1  + 4    + 1 | 3  + 5     + 1 |
        # +-------------------+----------+---------------+----------------+
        #
        # The test must work when the server is compiled for 32 bit and TCL is
        # compiled and run on a 64 bit system or vice versa. The size of a
        # pointer in the server is what matters.
        set info_server [r info server]
        regexp {arch_bits:(\d+)} $info_server _ arch_bits
        set pointer_size [expr {$arch_bits / 8}]

        set content_size [expr {[string length quux] + [string length xyzzy]}]
        regexp {robj:(\d+)} [r debug structsize] _ obj_header_size
        # remove the size of the void *ptr (which is reused when value is embedded)
        set obj_header_size [expr {$obj_header_size - $pointer_size}]
        set debug_sdslen [r debug sdslen quux]
        regexp {key_sds_len:4 key_sds_avail:0 obj_alloc:(\d+)} $debug_sdslen _ obj_alloc
        regexp {val_sds_len:5 val_sds_avail:(\d+) val_alloc:(\d+)} $debug_sdslen _ avail val_alloc
        set sds_overhead [expr {$obj_alloc + $val_alloc - $obj_header_size - 1 - $content_size - $avail}]
        assert_equal 6 $sds_overhead
    } {} {needs:debug}
} ; # if jemalloc

}
