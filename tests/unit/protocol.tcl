start_server {tags {"protocol network"}} {
    test "Handle an empty query" {
        reconnect
        r write "\r\n"
        r flush
        assert_equal "PONG" [r ping]
    }

    test "Handle an empty query in pipeline" {
        reconnect
        r write "\r\n*1\r\n\$4\r\nping\r\n"
        r flush
        assert_equal PONG [r read]
    }

    test "Negative multibulk length" {
        reconnect
        r write "*-10\r\n"
        r flush
        assert_equal PONG [r ping]
    }

    test "Negative multibulk length in pipeline" {
        reconnect
        r write "*-10\r\n*1\r\n\$4\r\nping\r\n"
        r flush
        assert_equal PONG [r read]
    }

    test "Out of range multibulk length" {
        reconnect
        r write "*3000000000\r\n"
        r flush
        assert_error "*invalid multibulk length*" {r read}
    }

    test "Wrong multibulk payload header" {
        reconnect
        r write "*3\r\n\$3\r\nSET\r\n\$1\r\nx\r\nfooz\r\n"
        r flush
        assert_error "*expected '$', got 'f'*" {r read}
    }

    test "Negative multibulk payload length" {
        reconnect
        r write "*3\r\n\$3\r\nSET\r\n\$1\r\nx\r\n\$-10\r\n"
        r flush
        assert_error "*invalid bulk length*" {r read}
    }

    test "Out of range multibulk payload length" {
        reconnect
        r write "*3\r\n\$3\r\nSET\r\n\$1\r\nx\r\n\$2000000000\r\n"
        r flush
        assert_error "*invalid bulk length*" {r read}
    }

    test "Non-number multibulk payload length" {
        reconnect
        r write "*3\r\n\$3\r\nSET\r\n\$1\r\nx\r\n\$blabla\r\n"
        r flush
        assert_error "*invalid bulk length*" {r read}
    }

    test "Multi bulk request not followed by bulk arguments" {
        reconnect
        r write "*1\r\nfoo\r\n"
        r flush
        assert_error "*expected '$', got 'f'*" {r read}
    }

    test "Generic wrong number of args" {
        reconnect
        assert_error "*wrong*arguments*ping*" {r ping x y z}
    }

    test "Mixing quoted and unquoted strings" {
        reconnect
        r write "set \"\"\"tes\"t-'k'e\"y\" \"test\"'-'value\r\n"
        r write "get test'-'key\r\n"
        r flush
        assert_equal "OK" [r read]
        assert_equal "test-value" [r read]
    }

    test "Unbalanced single quotes" {
        reconnect
        r write "set foo 'b'a'r\r\n"
        r write "ping\r\n"
        r flush
        assert_error "*unbalanced*" {r read}
    }

    test "Unbalanced double quotes" {
        reconnect
        r write "set foo \"b\"a\"r\r\n"
        r write "ping\r\n"
        r flush
        assert_error "*unbalanced*" {r read}
    }

    test "Inline command with an embedded NUL byte is rejected" {
        reconnect
        # A raw NUL byte is not valid in the inline protocol. The server must
        # fail explicitly instead of silently truncating the command at the
        # NUL (sdssplitargs() treats it as end of input), and close the
        # connection like it does for other inline protocol errors.
        r write "set foo bar\x00 ex 100\r\n"
        r flush
        assert_error "*NUL*" {r read}
        wait_for_condition 100 10 {
            [catch {r ping} e] == 1
        } else {
            fail "Connection not closed after embedded NUL protocol error"
        }
        # The truncated command must not have been executed.
        reconnect
        assert_equal 0 [r exists foo]
    }

    test {Inline command with a quoted \x00 escape still works} {
        reconnect
        # The quoted hex escape is the supported way to embed binary data in
        # the inline protocol and must not be affected by the NUL rejection.
        r write "set foo \"bar\\x00baz\"\r\n"
        r flush
        assert_equal "OK" [r read]
        assert_equal 7 [r strlen foo]
    }

    test "Check CRLF when parsing the querybuf" {
        # Command) SET key value
        # RESP) *3\r\n$3\r\nSET\r\n$3\r\nkey\r\n$5\r\nvalue\r\n
        # We need to strictly check these \r\n characters.
        set proto "*3\r\n\$3\r\nSET\r\n\$3\r\nkey\r\n\$5\r\nvalue\r\n"
        reconnect; r write $proto; r flush; assert_equal "OK" [r read]

        # Check if multibulklen `*3\r\n` is followed by `\r\n`
        set proto1 "*3x\n\$3\r\nSET\r\n\$3\r\nkey\r\n\$5\r\nvalue\r\n"
        set proto2 "*3\rx\$3\r\nSET\r\n\$3\r\nkey\r\n\$5\r\nvalue\r\n"
        set proto3 "*3xx\$3\r\nSET\r\n\$3\r\nkey\r\n\$5\r\nvalue\r\n"
        r write $proto1; r flush; assert_error "*invalid multibulk length*" {r read}; reconnect
        r write $proto2; r flush; assert_error "*invalid CRLF in request*" {r read}; reconnect
        r write $proto3; r flush; assert_error "*invalid multibulk length*" {r read}; reconnect

        # Check if bulklen `$3\r\n` is followed by `\r\n`
        set proto1 "*3\r\n\$3x\nSET\r\n\$3\r\nkey\r\n\$5\r\nvalue\r\n"
        set proto2 "*3\r\n\$3\rxSET\r\n\$3\r\nkey\r\n\$5\r\nvalue\r\n"
        set proto3 "*3\r\n\$3xxSET\r\n\$3\r\nkey\r\n\$5\r\nvalue\r\n"
        r write $proto1; r flush; assert_error "*invalid bulk length*" {r read}; reconnect
        r write $proto2; r flush; assert_error "*invalid CRLF in request*" {r read}; reconnect
        r write $proto3; r flush; assert_error "*invalid bulk length*" {r read}; reconnect

        # Check if `SET\r\n` is followed by `\r\n`
        set proto1 "*3\r\n\$3\r\nSET\rx\$3\r\nkey\r\n\$5\r\nvalue\r\n"
        set proto2 "*3\r\n\$3\r\nSETx\n\$3\r\nkey\r\n\$5\r\nvalue\r\n"
        set proto3 "*3\r\n\$3\r\nSETxx\$3\r\nkey\r\n\$5\r\nvalue\r\n"
        r write $proto1; r flush; assert_error "*invalid CRLF in request*" {r read}; reconnect
        r write $proto2; r flush; assert_error "*invalid CRLF in request*" {r read}; reconnect
        r write $proto3; r flush; assert_error "*invalid CRLF in request*" {r read}; reconnect

        # Check if `key\r\n` is followed by `\r\n`
        set proto1 "*3\r\n\$3\r\nSET\r\n\$3\r\nkeyx\n\$5\r\nvalue\r\n"
        set proto2 "*3\r\n\$3\r\nSET\r\n\$3\r\nkey\rx\$5\r\nvalue\r\n"
        set proto3 "*3\r\n\$3\r\nSET\r\n\$3\r\nkeyxx\$5\r\nvalue\r\n"
        r write $proto1; r flush; assert_error "*invalid CRLF in request*" {r read}; reconnect
        r write $proto2; r flush; assert_error "*invalid CRLF in request*" {r read}; reconnect
        r write $proto3; r flush; assert_error "*invalid CRLF in request*" {r read}; reconnect

        # Check if bulklen `$5\r\n` is followed by `\r\n`
        set proto1 "*3\r\n\$3\r\nSET\r\n\$3\r\nkey\r\n\$5x\nvalue\r\n"
        set proto2 "*3\r\n\$3\r\nSET\r\n\$3\r\nkey\r\n\$5\rxvalue\r\n"
        set proto3 "*3\r\n\$3\r\nSET\r\n\$3\r\nkey\r\n\$5xxvalue\r\n"
        r write $proto1; r flush; assert_error "*invalid bulk length*" {r read}; reconnect
        r write $proto2; r flush; assert_error "*invalid CRLF in request*" {r read}; reconnect
        r write $proto3; r flush; assert_error "*invalid bulk length*" {r read}; reconnect

        # Check if `value\r\n` is followed by `\r\n`
        set proto1 "*3\r\n\$3\r\nSET\r\n\$3\r\nkey\r\n\$5\r\nvaluex\n"
        set proto2 "*3\r\n\$3\r\nSET\r\n\$3\r\nkey\r\n\$5\r\nvalue\rx"
        set proto3 "*3\r\n\$3\r\nSET\r\n\$3\r\nkey\r\n\$5\r\nvaluexx"
        r write $proto1; r flush; assert_error "*invalid CRLF in request*" {r read}; reconnect
        r write $proto2; r flush; assert_error "*invalid CRLF in request*" {r read}; reconnect
        r write $proto3; r flush; assert_error "*invalid CRLF in request*" {r read}; reconnect
    }

    set c 0
    foreach seq [list "\x00" "*\x00" "$\x00" "*1\r\n$\x00"] {
        incr c
        test "Protocol desync regression test #$c" {
            if {$::tls} {
                set s [::tls::socket [srv 0 host] [srv 0 port]]
            } else {
                set s [socket [srv 0 host] [srv 0 port]]
            }
            fconfigure $s -translation binary
            puts -nonewline $s $seq
            # PROTO_INLINE_MAX_SIZE is hardcoded in Valkey code to 64K. doing the same here 
            # since we would like to validate it is enforced. 
            set PROTO_INLINE_MAX_SIZE [expr 1024 * 64]
            set payload [string repeat A 1024]
            set payload_size 0
            while {$payload_size <= $PROTO_INLINE_MAX_SIZE} {
                if {[catch {
                    incr payload_size [string length $payload]
                    puts -nonewline $s $payload
                    flush $s
                }]} {
                    assert_morethan $payload_size $PROTO_INLINE_MAX_SIZE
                    break
                }
            }
            assert_match {*Protocol error*} [gets $s]]
            close $s
        }
    }
    unset c

    # recover the broken connection
    reconnect
    r ping

    # raw RESP response tests
    r readraw 1

    set nullres {*-1}
    if {$::force_resp3} {
        set nullres {_}
    }

    test "raw protocol response" {
        r srandmember nonexisting_key
    } "$nullres"

    r deferred 1

    test "raw protocol response - deferred" {
        r srandmember nonexisting_key
        r read
    } "$nullres"

    test "raw protocol response - multiline" {
        r sadd ss a
        assert_equal [r read] {:1}
        r srandmember ss 100
        assert_equal [r read] {*1}
        assert_equal [r read] {$1}
        assert_equal [r read] {a}
    }

    # restore connection settings
    r readraw 0
    r deferred 0

    # check the connection still works
    assert_equal [r ping] {PONG}

    # Send a command followed by PING on a deferring client and return the
    # command's reply. If a bulk reply is short, the client reads into the PING
    # reply and fails its CRLF check instead of blocking.
    proc command_and_ping {rd args} {
        $rd {*}$args
        $rd ping
        set reply [$rd read]
        assert_equal PONG [$rd read]
        return $reply
    }

    foreach proto {2 3} {
        test "Bulk string replies have exact framing at size boundaries - RESP$proto" {
            set rd [valkey_deferring_client]
            test_defer [list $rd close]
            $rd hello $proto
            $rd read

            # Lengths around the shared "$<len>\r\n" headers (< 32), the
            # header digit count change and the fused-append limit (512).
            foreach len {1 9 10 31 32 33 99 100 511 512 513 1000} {
                set v [string range [string repeat 0123456789abcdef [expr {$len / 16 + 1}]] 0 [expr {$len - 1}]]
                r set mykey $v
                r del myhash
                r hset myhash f $v
                assert_equal $v [command_and_ping $rd GET mykey]
                assert_equal $v [command_and_ping $rd GETRANGE mykey 0 -1]
                assert_equal [list f $v] [command_and_ping $rd HGETALL myhash]
            }

            # INT encoded string values. INT encoding holds a long, so the
            # bounds depend on the build (32-bit vs 64-bit).
            set long_max [expr {(1 << ([s arch_bits] - 1)) - 1}]
            set long_min [expr {-$long_max - 1}]
            foreach v [list 0 9 10 -1 123456789 $long_min $long_max] {
                r set mykey $v
                assert_encoding int mykey
                assert_equal $v [command_and_ping $rd GET mykey]
            }

            r del mykey
            r del myhash
        }
    }

    test {RESP3 attributes} {
        r hello 3
        assert_equal {Some real reply following the attribute} [r debug protocol attrib]
        assert_equal {key-popularity {key:123 90}} [r attributes]

        # make sure attributes are not kept from previous command
        r ping
        assert_error {*attributes* no such element in array} {r attributes}

        # restore state
        r hello 2
        set _ ""
    } {} {needs:debug resp3}

    test {RESP3 attributes readraw} {
        r hello 3
        r readraw 1
        r deferred 1

        r debug protocol attrib
        assert_equal [r read] {|1}
        assert_equal [r read] {$14}
        assert_equal [r read] {key-popularity}
        assert_equal [r read] {*2}
        assert_equal [r read] {$7}
        assert_equal [r read] {key:123}
        assert_equal [r read] {:90}
        assert_equal [r read] {$39}
        assert_equal [r read] {Some real reply following the attribute}

        # restore state
        r readraw 0
        r deferred 0
        r hello 2
        set _ {}
    } {} {needs:debug resp3}

    test {RESP3 attributes on RESP2} {
        r hello 2
        set res [r debug protocol attrib]
        set _ $res
    } {Some real reply following the attribute} {needs:debug}

    test "test big number parsing" {
        r hello 3
        r debug protocol bignum
    } {1234567999999999999999999999999999999} {needs:debug resp3}

    test "test bool parsing" {
        r hello 3
        assert_equal [r debug protocol true] 1
        assert_equal [r debug protocol false] 0
        r hello 2
        assert_equal [r debug protocol true] 1
        assert_equal [r debug protocol false] 0
        set _ {}
    } {} {needs:debug resp3}

    test "test verbatim str parsing" {
        r hello 3
        r debug protocol verbatim
    } "This is a verbatim\nstring" {needs:debug resp3}

    test "test large number of args" {
        r flushdb
        set args [split [string trim [string repeat "k v " 10000]]]
        lappend args "{k}2" v2
        r mset {*}$args
        assert_equal [r get "{k}2"] v2
    }
    
    test "test argument rewriting - issue 9598" {
        # INCRBYFLOAT uses argument rewriting for correct float value propagation.
        # We use it to make sure argument rewriting works properly. It's important 
        # this test is run under valgrind to verify there are no memory leaks in 
        # arg buffer handling.
        r flushdb

        # Test normal argument handling
        r set k 0
        assert_equal [r incrbyfloat k 1.0] 1
        
        # Test argument handing in multi-state buffers
        r multi
        r incrbyfloat k 1.0
        assert_equal [r exec] 2
    }

    test "Partial command after blocking command is completed on unblock" {
        reconnect
        set rd [valkey_deferring_client]
        $rd client id
        set cid [$rd read]
        $rd write "*3\r\n\$5\r\nBLPOP\r\n\$6\r\nmylist\r\n\$1\r\n0\r\n*3\r\n\$3\r\nSET\r\n\$3\r\n"
        $rd flush
        wait_for_blocked_client
        $rd write "key\r\n\$5\r\nvalue\r\n"
        $rd flush
        wait_for_condition 50 100 {
            [regexp {qbuf=([1-9][0-9]*)} [r client list id $cid]]
        } else {
            fail "completion bytes never reached the query buffer"
        }
        r rpush mylist item
        assert_equal {mylist item} [$rd read]
        assert_equal "OK" [$rd read]
        assert_equal "value" [r get key]
        $rd close
    }

}

start_server {tags {"protocol hello"}} {
    test {HELLO without protover} {
        set reply [r HELLO 3]
        assert_equal [dict get $reply proto] 3

        set reply [r HELLO]
        assert_equal [dict get $reply proto] 3

        set reply [r HELLO 2]
        assert_equal [dict get $reply proto] [expr $::force_resp3 ? 3 : 2]

        set reply [r HELLO]
        assert_equal [dict get $reply proto] [expr $::force_resp3 ? 3 : 2]
    }

    test {HELLO and availability-zone} {
        r CONFIG SET availability-zone myzone

        set reply [r HELLO 3]
        assert_equal [dict get $reply availability_zone] myzone

        set reply [r HELLO 2]
        assert_equal [dict get $reply availability_zone] myzone

        r CONFIG SET availability-zone ""

        set reply [r HELLO 3]
        assert_equal [dict exists $reply availability_zone] 0

        set reply [r HELLO 2]
        assert_equal [dict exists $reply availability_zone] 0
    }
}

start_server {tags {"protocol network external:skip"} overrides {loglevel verbose hide-user-data-from-log no}} {
    test "Protocol error log includes query buffer bytes after a null byte" {
        reconnect
        r write "*3\r\n\$3\r\nSET\r\n\$1\r\nx\r\nfoo\000bar\r\n"
        r flush
        assert_error "*expected '\$', got 'f'*" {r read}
        wait_for_log_messages 0 {"*Protocol error*Query buffer: \"foo*x00bar*"} 0 10 100
    }

    test "Protocol error log samples both ends of a large binary query buffer" {
        reconnect
        # Long client info plus a fully escaped sample must not exceed the log line limit.
        r client setname [string repeat n 150]
        set payload "foo[string repeat \000 200]bar\r\n"
        r write "*3\r\n\$3\r\nSET\r\n\$1\r\nx\r\n$payload"
        r flush
        assert_error "*expected '\$', got 'f'*" {r read}
        # The line must end with the closing quote of the tail, i.e. not be truncated.
        wait_for_log_messages 0 {"*Protocol error*Query buffer: \"foo*x00\" (... more 144 bytes ...) \"*x00bar*r*n\""} 0 10 100
    }

    test "Query buffer limit log only includes the client's own buffered bytes" {
        # Queue commands in MULTI until the queued arguments alone are just
        # below the limit, so that a short final command trips the limit
        # while the query buffer itself holds only that command. The log
        # must not print bytes past the end of the query buffer, which can
        # be leftovers from another connection in the shared buffer.
        reconnect
        test_config_set r client-query-buffer-limit 1048576
        set rd [valkey_deferring_client]
        test_defer [list $rd close]
        $rd client setname qbuf-victim
        $rd read
        $rd multi
        $rd read
        set value [string repeat a 60000]
        $rd set k $value
        assert_equal QUEUED [$rd read]
        set info [lsearch -inline [split [r client list] "\r\n"] "*name=qbuf-victim *"]
        regexp {multi-mem=(\d+)} $info -> multi_mem
        # Per-command accounting beyond the argument bytes themselves.
        set overhead [expr {$multi_mem - 60004}]
        for {set i 0} {$i < 16} {incr i} {
            $rd set k $value
            assert_equal QUEUED [$rd read]
        }
        set info [lsearch -inline [split [r client list] "\r\n"] "*name=qbuf-victim *"]
        regexp {multi-mem=(\d+)} $info -> multi_mem
        # Land the queued total 32 bytes below the limit. While the final
        # SET is being read, its wire form (final_len + 30 bytes) sits in
        # the query buffer on top of the queued total, so the peak is
        # limit + 23 - overhead - 32: below the limit even where a pointer
        # is 4 bytes and overhead is only 12. The 40-byte inline PING below
        # then crosses it with only its own bytes in the query buffer,
        # still shorter than the 64 bytes the log samples.
        set final_len [expr {1048576 - 32 - $multi_mem - 4 - $overhead}]
        $rd set k [string repeat b $final_len]
        assert_equal QUEUED [$rd read]
        $rd write "PING [string repeat x 33]\r\n"
        $rd flush
        wait_for_log_messages 0 {"*max query buffer length:*qbuf initial bytes: \"PING xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx\\\\r\\\\n\")"} 0 50 100
    }
}

start_server {tags {"regression"}} {
    test "Regression for a crash on zero-length multibulk" {
        reconnect
        r write "*0\r\nPING\r\n"
        r flush
        assert_equal "PONG" [r ping]
    }

    test "Regression for a crash with blocking ops and pipelining" {
        set rd [valkey_deferring_client]
        set fd [r channel]
        set proto "*3\r\n\$5\r\nBLPOP\r\n\$6\r\nnolist\r\n\$1\r\n0\r\n"
        puts -nonewline $fd $proto$proto
        flush $fd
        set res {}

        $rd rpush nolist a
        $rd read
        $rd rpush nolist a
        $rd read
        $rd close
    }
}

start_server {tags {"regression needs:debug"} overrides {io-threads 2 io-threads-always-active yes}} {

    test "Stale argc with DONT_PARSE should not crash" {
        if {$::tls} {
            set fd [::tls::socket [srv 0 host] [srv 0 port]]
        } else {
            set fd [socket [srv 0 host] [srv 0 port]]
        }
        fconfigure $fd -translation binary -buffering full

        # Get client ID.
        puts -nonewline $fd "CLIENT ID\r\n"
        flush $fd
        set cid [string trim [string range [gets $fd] 1 end]]

        # Send PING + incomplete SET.
        # IO thread parses PING, SET is incomplete → stale argc after consumeCommandQueue.
        puts -nonewline $fd "PING\r\n*3\r\n\$3\r\nSET\r\n\$1\r\na\r\n\$10\r\nhello"
        flush $fd
        read $fd 7 ;# consume +PONG\r\n

        # The reply can arrive before the main thread has handled the IO
        # thread's write. A client marked for closure is closed when that
        # write is handled, so wait until no reply is pending.
        wait_for_condition 50 100 {
            [get_field_in_client_list $cid [r client list id $cid] "obl"] == 0
        } else {
            fail "PING reply is still pending: [r client list id $cid]"
        }

        # Simulate an event that marks the client for closure.
        r DEBUG SET-CLOSE-AFTER-REPLY $cid
        set net_in [get_field_in_client_list $cid [r client list id $cid] "tot-net-in"]

        # Send more data → DONT_PARSE → stale argc > 0 → pending_command → crash.
        puts -nonewline $fd "world\r\n"
        flush $fd

        # Wait until the server has read the 7 bytes above. The read is counted
        # in the same main-thread pass that would hit the crash.
        wait_for_condition 50 100 {
            [get_field_in_client_list $cid [r client list id $cid] "tot-net-in"] == $net_in + 7
        } else {
            fail "server did not read the remaining bytes"
        }
        assert_equal [r PING] PONG
        catch {close $fd}
    }
}
