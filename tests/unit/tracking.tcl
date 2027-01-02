# logreqres:skip because it seems many of these tests rely heavily on RESP2
start_server {tags {"tracking network logreqres:skip"}} {
    # Create a deferred client we'll use to redirect invalidation
    # messages to.
    set rd_redirection [valkey_deferring_client]
    $rd_redirection client id
    set redir_id [$rd_redirection read]
    $rd_redirection subscribe __redis__:invalidate
    $rd_redirection read ; # Consume the SUBSCRIBE reply.

    # Create another client that's not used as a redirection client
    # We should always keep this client's buffer clean
    set rd [valkey_deferring_client]

    # Client to be used for SET and GET commands
    # We don't read this client's buffer
    set rd_sg [valkey_client] 

    proc clean_all {} {
        uplevel {
            # We should make r TRACKING off first. If r is in RESP3,
            # r FLUSH ALL will send us tracking-redir-broken or other
            # info which will not be consumed.
            r CLIENT TRACKING off
            $rd QUIT
            $rd close
            $rd_redirection QUIT
            $rd_redirection close
            set rd [valkey_deferring_client]
            set rd_redirection [valkey_deferring_client]
            $rd_redirection client id
            set redir_id [$rd_redirection read]
            $rd_redirection subscribe __redis__:invalidate
            $rd_redirection read ; # Consume the SUBSCRIBE reply.
            r FLUSHALL
            r HELLO 2
            r config set tracking-table-max-keys 1000000
        }
    }

    test {Client tracking prefixes memory overhead} {
        r CLIENT TRACKING off
        set tot_mem_before [get_field_in_client_info [r client info] "tot-mem"]

        # We add multiple $i to prefix to avoid prefix conflicts, so in this
        # args we will have about 20000 rax nodes.
        set args {}
        for {set i 0} {$i < 10240} {incr i} {
            lappend args PREFIX
            lappend args PREFIX-$i-$i-$i-$i-$i-$i-$i
        }
        r CLIENT TRACKING on BCAST {*}$args

        set arch_bits [s arch_bits]
        set tot_mem_after [get_field_in_client_info [r client info] "tot-mem"]
        set diff [expr $tot_mem_after - $tot_mem_before]

        # In 64 bits, before we would consume about 20000 * (4 * 8), that is 640000.
        # And now we are 20000 * (4 + 8), that is 240000.
        if {$arch_bits == 64} {
            assert_lessthan $diff 300000
        } elseif {$arch_bits == 32} {
            assert_lessthan $diff 200000
        }

        r CLIENT TRACKING off
    }

    test {Clients are able to enable tracking and redirect it} {
        r CLIENT TRACKING on REDIRECT $redir_id
    } {*OK}

    test {The other connection is able to get invalidations} {
        r SET a{t} 1
        r SET b{t} 1
        r GET a{t}
        r INCR b{t} ; # This key should not be notified, since it wasn't fetched.
        r INCR a{t}
        set keys [lindex [$rd_redirection read] 2]
        assert {[llength $keys] == 1}
        assert {[lindex $keys 0] eq {a{t}}}
    }

    test {The client is now able to disable tracking} {
        # Make sure to add a few more keys in the tracking list
        # so that we can check for leaks, as a side effect.
        r MGET a{t} b{t} c{t} d{t} e{t} f{t} g{t}
        r CLIENT TRACKING off
    } {*OK}

    test {Clients can enable the BCAST mode with the empty prefix} {
        r CLIENT TRACKING on BCAST REDIRECT $redir_id
    } {*OK*}

    test {The connection gets invalidation messages about all the keys} {
        r MSET a{t} 1 b{t} 2 c{t} 3
        set keys [lsort [lindex [$rd_redirection read] 2]]
        assert {$keys eq {a{t} b{t} c{t}}}
    }

    test {Clients can enable the BCAST mode with prefixes} {
        r CLIENT TRACKING off
        r CLIENT TRACKING on BCAST REDIRECT $redir_id PREFIX a: PREFIX b:
        r MULTI
        r INCR a:1{t}
        r INCR a:2{t}
        r INCR b:1{t}
        r INCR b:2{t}
        # we should not get this key
        r INCR c:1{t}
        r EXEC
        # Because of the internals, we know we are going to receive
        # two separated notifications for the two different prefixes.
        set keys1 [lsort [lindex [$rd_redirection read] 2]]
        set keys2 [lsort [lindex [$rd_redirection read] 2]]
        set keys [lsort [list {*}$keys1 {*}$keys2]]
        assert {$keys eq {a:1{t} a:2{t} b:1{t} b:2{t}}}
    }

    test {Adding prefixes to BCAST mode works} {
        r CLIENT TRACKING on BCAST REDIRECT $redir_id PREFIX c:
        r INCR c:1234
        set keys [lsort [lindex [$rd_redirection read] 2]]
        assert {$keys eq {c:1234}}
    }

    test {Tracking NOLOOP mode in standard mode works} {
        r CLIENT TRACKING off
        r CLIENT TRACKING on REDIRECT $redir_id NOLOOP
        r MGET otherkey1{t} loopkey{t} otherkey2{t}
        $rd_sg SET otherkey1{t} 1; # We should get this
        r SET loopkey{t} 1 ; # We should not get this
        $rd_sg SET otherkey2{t} 1; # We should get this
        # Because of the internals, we know we are going to receive
        # two separated notifications for the two different keys.
        set keys1 [lsort [lindex [$rd_redirection read] 2]]
        set keys2 [lsort [lindex [$rd_redirection read] 2]]
        set keys [lsort [list {*}$keys1 {*}$keys2]]
        assert {$keys eq {otherkey1{t} otherkey2{t}}}
    }

    test {Tracking NOLOOP mode in BCAST mode works} {
        r CLIENT TRACKING off
        r CLIENT TRACKING on BCAST REDIRECT $redir_id NOLOOP
        $rd_sg SET otherkey1 1; # We should get this
        r SET loopkey 1 ; # We should not get this
        $rd_sg SET otherkey2 1; # We should get this
        # Because $rd_sg send command synchronously, we know we are
        # going to receive two separated notifications.
        set keys1 [lsort [lindex [$rd_redirection read] 2]]
        set keys2 [lsort [lindex [$rd_redirection read] 2]]
        set keys [lsort [list {*}$keys1 {*}$keys2]]
        assert {$keys eq {otherkey1 otherkey2}}
    }

    test {Tracking gets notification of expired keys} {
        r CLIENT TRACKING off
        r CLIENT TRACKING on BCAST REDIRECT $redir_id NOLOOP
        r SET mykey myval px 1
        r SET mykeyotherkey myval ; # We should not get it
        after 1000
        set keys [lsort [lindex [$rd_redirection read] 2]]
        assert {$keys eq {mykey}}
    }

    test {Tracking gets notification of lazy expired keys} {
        r CLIENT TRACKING off
        r CLIENT TRACKING on BCAST REDIRECT $redir_id NOLOOP
        # Use multi-exec to expose a race where the key gets two invalidations
        # in the same event loop, once by the client so filtered by NOLOOP, and
        # the second one by the lazy expire
        r MULTI
        r SET mykey{t} myval px 1
        r SET mykeyotherkey{t} myval ; # We should not get it
        r DEBUG SLEEP 0.1
        r GET mykey{t}
        r EXEC
        set keys [lsort [lindex [$rd_redirection read] 2]]
        assert {$keys eq {mykey{t}}}
    } {} {needs:debug}

    test {HELLO 3 reply is correct} {
        set reply [r HELLO 3]
        assert_equal [dict get $reply proto] 3
    }

    test {RESP3 based basic invalidation} {
        r CLIENT TRACKING off
        r CLIENT TRACKING on
        $rd_sg SET key1 1
        r GET key1
        $rd_sg SET key1 2
        r read
    } {invalidate key1}

    test {RESP3 tracking redirection} {
        r CLIENT TRACKING off
        r CLIENT TRACKING on REDIRECT $redir_id
        $rd_sg SET key1 1
        r GET key1
        $rd_sg SET key1 2
        set res [lindex [$rd_redirection read] 2]
        assert {$res eq {key1}}
    }

    test {Invalidations of previous keys can be redirected after switching to RESP3} {
        r HELLO 2
        $rd_sg SET key1 1
        r GET key1
        r HELLO 3
        $rd_sg SET key1 2
        set res [lindex [$rd_redirection read] 2]
        assert {$res eq {key1}}
    }

    test {Invalidations of new keys can be redirected after switching to RESP3} {
        r HELLO 3
        $rd_sg SET key1 1
        r GET key1
        $rd_sg SET key1 2
        set res [lindex [$rd_redirection read] 2]
        assert {$res eq {key1}}
    }

    test {Invalid keys should not be tracked for scripts in NOLOOP mode} {
        $rd_sg CLIENT TRACKING off
        $rd_sg CLIENT TRACKING on NOLOOP
        $rd_sg HELLO 3
        $rd_sg SET key1 1
        assert_equal "1" [$rd_sg GET key1]

        # For write command in script, invalid key should not be tracked with NOLOOP flag
        $rd_sg eval "return redis.call('set', 'key1', '2')" 1 key1
        assert_equal "2" [$rd_sg GET key1]
        $rd_sg CLIENT TRACKING off
    }

    test {Tracking only occurs for scripts when a command calls a read-only command} {
        r CLIENT TRACKING off
        r CLIENT TRACKING on
        $rd_sg MSET key2{t} 1 key2{t} 1

        # If a script doesn't call any read command, don't track any keys
        r EVAL "redis.call('set', 'key3{t}', 'bar')" 2 key1{t} key2{t} 
        $rd_sg MSET key2{t} 2 key1{t} 2
        assert_equal "PONG" [r ping]

        # If a script calls a read command, just the read keys
        r EVAL "redis.call('get', 'key2{t}')" 2 key1{t} key2{t}
        $rd_sg MSET key2{t} 2 key3{t} 2
        assert_equal {invalidate key2{t}} [r read]
        assert_equal "PONG" [r ping]

        # RO variants work like the normal variants

        # If a RO script doesn't call any read command, don't track any keys
        r EVAL_RO "redis.call('ping')" 2 key1{t} key2{t}
        $rd_sg MSET key2{t} 2 key1{t} 2
        assert_equal "PONG" [r ping]

        # If a RO script calls a read command, just the read keys
        r EVAL_RO "redis.call('get', 'key2{t}')" 2 key1{t} key2{t}
        $rd_sg MSET key2{t} 2 key3{t} 2
        assert_equal {invalidate key2{t}} [r read]
        assert_equal "PONG" [r ping]
    }

    test {RESP3 Client gets tracking-redir-broken push message after cached key changed when redirection client is terminated} {
        # make sure r is working resp 3
        r HELLO 3
        r CLIENT TRACKING on REDIRECT $redir_id
        set redir_error "tracking-redir-broken $redir_id"
        $rd_sg SET key1 1
        r GET key1
        $rd_redirection QUIT
        assert_equal OK [$rd_redirection read]
        $rd_redirection close
        $rd_sg SET key1 2

        # Reinstantiating after QUIT
        set rd_redirection [valkey_deferring_client]
        $rd_redirection CLIENT ID
        set redir_id [$rd_redirection read]
        $rd_redirection SUBSCRIBE __redis__:invalidate
        $rd_redirection read ; # Consume the SUBSCRIBE reply

        # Wait to read the tracking-redir-broken
        wait_for_condition 1000 50 {
            [set response [r PING]] != "PONG"
        } else {
            fail "Failed to get redirect broken indication"
        }
        assert_equal $redir_error $response
        # Consume PING reply
        assert_equal PONG [r read]
    }

    test {Different clients can redirect to the same connection} {
        r CLIENT TRACKING on REDIRECT $redir_id
        $rd CLIENT TRACKING on REDIRECT $redir_id 
        assert_equal OK [$rd read] ; # Consume the TRACKING reply
        $rd_sg MSET key1{t} 1 key2{t} 1
        r GET key1{t}
        $rd GET key2{t} 
        assert_equal 1 [$rd read] ; # Consume the GET reply
        $rd_sg INCR key1{t}
        $rd_sg INCR key2{t}
        set res1 [lindex [$rd_redirection read] 2]
        set res2 [lindex [$rd_redirection read] 2]
        assert {$res1 eq {key1{t}}}
        assert {$res2 eq {key2{t}}}
    }

    test {Different clients using different protocols can track the same key} {
        $rd HELLO 3 
        set reply [$rd read] ; # Consume the HELLO reply
        assert_equal 3 [dict get $reply proto]
        $rd CLIENT TRACKING on 
        assert_equal OK [$rd read] ; # Consume the TRACKING reply
        $rd_sg set key1 1
        r GET key1
        $rd GET key1 
        assert_equal 1 [$rd read] ; # Consume the GET reply
        $rd_sg INCR key1
        set res1 [lindex [$rd_redirection read] 2]
        $rd PING ; # Non redirecting client has to talk to the server in order to get invalidation message
        set res2 [lindex [split [$rd read] " "] 1] 
        assert_equal PONG [$rd read] ; # Consume the PING reply, which comes together with the invalidation message
        assert {$res1 eq {key1}}
        assert {$res2 eq {key1}}
    }

    test {No invalidation message when using OPTIN option} {
        r CLIENT TRACKING on OPTIN REDIRECT $redir_id
        $rd_sg SET key1 1
        r GET key1 ; # This key should not be notified, since OPTIN is on and CLIENT CACHING yes wasn't called
        $rd_sg SET key1 2
        # Preparing some message to consume on $rd_redirection so we don't get blocked
        r CLIENT TRACKING off
        r CLIENT TRACKING on REDIRECT $redir_id
        $rd_sg SET key2 1
        r GET key2 ; # This key should be notified
        $rd_sg SET key2 2
        set res [lindex [$rd_redirection read] 2]
        assert {$res eq {key2}}
    }

    test {Invalidation message sent when using OPTIN option with CLIENT CACHING yes} {
        r CLIENT TRACKING on OPTIN REDIRECT $redir_id
        $rd_sg SET key1 3
        r CLIENT CACHING yes
        r GET key1
        $rd_sg SET key1 4
        set res [lindex [$rd_redirection read] 2]
        assert {$res eq {key1}}
    }

    test {Invalidation message sent when using OPTOUT option} {
        r CLIENT TRACKING off
        r CLIENT TRACKING on OPTOUT REDIRECT $redir_id
        $rd_sg SET key1 1
        r GET key1 
        $rd_sg SET key1 2
        set res [lindex [$rd_redirection read] 2]
        assert {$res eq {key1}}
    }

    test {No invalidation message when using OPTOUT option with CLIENT CACHING no} {
        $rd_sg SET key1 1
        r CLIENT CACHING no
        r GET key1 ; # This key should not be notified, since OPTOUT is on and CLIENT CACHING no was called
        $rd_sg SET key1 2
        # Preparing some message to consume on $rd_redirection so we don't get blocked
        $rd_sg SET key2 1
        r GET key2 ; # This key should be notified
        $rd_sg SET key2 2
        set res [lindex [$rd_redirection read] 2]
        assert {$res eq {key2}}
    }

    test {Able to redirect to a RESP3 client} {
        $rd_redirection UNSUBSCRIBE __redis__:invalidate ; # Need to unsub first before we can do HELLO 3
        set res [$rd_redirection read] ; # Consume the UNSUBSCRIBE reply
        assert_equal {__redis__:invalidate} [lindex $res 1]
        $rd_redirection HELLO 3
        set res [$rd_redirection read] ; # Consume the HELLO reply
        assert_equal [dict get $reply proto] 3
        $rd_redirection SUBSCRIBE __redis__:invalidate
        set res [$rd_redirection read] ; # Consume the SUBSCRIBE reply
        assert_equal {__redis__:invalidate} [lindex $res 1]
        r CLIENT TRACKING on REDIRECT $redir_id
        $rd_sg SET key1 1
        r GET key1
        $rd_sg INCR key1
        set res [lindex [$rd_redirection read] 1]
        assert {$res eq {key1}}
        $rd_redirection HELLO 2
        set res [$rd_redirection read] ; # Consume the HELLO reply
        assert_equal [dict get $res proto] 2
    }

    test {After switching from normal tracking to BCAST mode, no invalidation message is produced for pre-BCAST keys} {
        r CLIENT TRACKING off
        r HELLO 3
        r CLIENT TRACKING on
        $rd_sg SET key1 1
        r GET key1
        r CLIENT TRACKING off 
        r CLIENT TRACKING on BCAST
        $rd_sg INCR key1
        set inv_msg [r PING]
        set ping_reply [r read]
        assert {$inv_msg eq {invalidate key1}}
        assert {$ping_reply eq {PONG}}
    }

    test {BCAST with prefix collisions throw errors} {
        set r [valkey_client] 
        test_defer [list $r close]
        catch {$r CLIENT TRACKING ON BCAST PREFIX FOOBAR PREFIX FOO} output
        assert_match {ERR Prefix 'FOOBAR'*'FOO'*} $output

        catch {$r CLIENT TRACKING ON BCAST PREFIX FOO PREFIX FOOBAR} output
        assert_match {ERR Prefix 'FOO'*'FOOBAR'*} $output

        $r CLIENT TRACKING ON BCAST PREFIX FOO PREFIX BAR
        catch {$r CLIENT TRACKING ON BCAST PREFIX FO} output
        assert_match {ERR Prefix 'FO'*'FOO'*} $output

        catch {$r CLIENT TRACKING ON BCAST PREFIX BARB} output
        assert_match {ERR Prefix 'BARB'*'BAR'*} $output

        $r CLIENT TRACKING OFF
    }

    test {BCAST self-collision at later index is rejected} {
        set r [valkey_client]
        catch {$r CLIENT TRACKING ON BCAST PREFIX aaa PREFIX bbb PREFIX bbbc} output
        assert_match {ERR*Prefix*overlaps*} $output
        assert_match {*off*} [$r CLIENT TRACKINGINFO]
        $r close
    }

    test {BCAST identical prefix at later index is rejected} {
        set r [valkey_client]
        catch {$r CLIENT TRACKING ON BCAST PREFIX xxx PREFIX yyy PREFIX yyy} output
        assert_match {ERR*Prefix*overlaps*} $output
        assert_match {*off*} [$r CLIENT TRACKINGINFO]
        $r close
    }

    test {BCAST empty prefix collides with any prefix} {
        set r [valkey_client]
        catch {$r CLIENT TRACKING ON BCAST PREFIX {} PREFIX foo} output
        assert_match {ERR*Prefix*overlaps*} $output
        assert_match {*off*} [$r CLIENT TRACKINGINFO]
        $r close
    }

    test {BCAST prefix removed after a matching write in the same event loop cycle} {
        r CLIENT TRACKING off
        set rc [valkey_client]
        $rc CLIENT TRACKING on BCAST PREFIX gone:
        $rc MULTI
        $rc SET gone:key 1
        $rc CLIENT TRACKING off
        $rc CLIENT TRACKING on
        $rc EXEC
        assert_equal PONG [$rc PING]
        $rc close
    }

    test {hdel deliver invalidate message after response in the same connection} {
        r CLIENT TRACKING off
        r HELLO 3
        r CLIENT TRACKING on
        r HSET myhash f 1
        r HGET myhash f
        set res [r HDEL myhash f]
        assert_equal $res 1
        set res [r read]
        assert_equal $res {invalidate myhash}
    }

    test {Tracking invalidation message is not interleaved with multiple keys response} {
        r CLIENT TRACKING off
        r HELLO 3
        r CLIENT TRACKING on
        # We need disable active expire, so we can trigger lazy expire
        r DEBUG SET-ACTIVE-EXPIRE 0
        r MULTI
        r MSET x{t} 1 y{t} 2
        r PEXPIRE y{t} 100
        r GET y{t}
        r EXEC
        after 110
        # Read expired key y{t}, generate invalidate message about this key
        set res [r MGET x{t} y{t}]
        assert_equal $res {1 {}}
        # Consume the invalidate message which is after command response
        set res [r read]
        assert_equal $res {invalidate y{t}}
        r DEBUG SET-ACTIVE-EXPIRE 1
    } {OK} {needs:debug}

    test {Tracking invalidation message is not interleaved with transaction response} {
        r CLIENT TRACKING off
        r HELLO 3
        r CLIENT TRACKING on
        r MSET a{t} 1 b{t} 2
        r GET a{t}
        # Start a transaction, make a{t} generate an invalidate message
        r MULTI
        r INCR a{t}
        r GET b{t}
        set res [r EXEC]
        assert_equal $res {2 2}
        set res [r read]
        # Consume the invalidate message which is after command response
        assert_equal $res {invalidate a{t}}
    }

    test {Tracking invalidation message of eviction keys should be before response} {
        # Get the current memory limit and calculate a new limit.
        r CLIENT TRACKING off
        r HELLO 3
        r CLIENT TRACKING on

        # make the previous test is really done before sampling used_memory
        wait_lazyfree_done r

        set used [expr {[s used_memory] - [s mem_not_counted_for_evict]}]
        set limit [expr {$used+100*1024}]
        set old_policy [lindex [r config get maxmemory-policy] 1]
        r config set maxmemory $limit
        # We set policy volatile-random, so only keys with ttl will be evicted
        r config set maxmemory-policy volatile-random
        # Add a volatile key and tracking it.
        r setex volatile-key 10000 x
        r get volatile-key
        # We use SETBIT here, so we can set a big key and get the used_memory
        # bigger than maxmemory. Next command will evict volatile keys. We
        # can't use SET, as SET uses big input buffer, so it will fail.
        r setbit big-key 1600000 0 ;# this will consume 200kb
        # volatile-key is evicted before response.
        set res [r getbit big-key 0]
        assert_equal $res {invalidate volatile-key}
        set res [r read]
        assert_equal $res 0
        r config set maxmemory-policy $old_policy
        r config set maxmemory 0
    }

    test {Unblocked BLMOVE gets notification after response} {
        r RPUSH list2{t} a
        $rd HELLO 3
        $rd read
        $rd CLIENT TRACKING on
        $rd read
        # Tracking key list2{t}
        $rd LRANGE list2{t} 0 -1
        $rd read
        # We block on list1{t}
        $rd BLMOVE list1{t} list2{t} left left 0
        wait_for_blocked_clients_count 1
        # unblock $rd, list2{t} gets element and generate invalidation message
        r rpush list1{t} foo
        assert_equal [$rd read] {foo}
        assert_equal [$rd read] {invalidate list2{t}}
    }

    test {Tracking gets notification on tracking table key eviction} {
        r CLIENT TRACKING off
        r CLIENT TRACKING on REDIRECT $redir_id NOLOOP
        r MSET key1{t} 1 key2{t} 2
        # Let the server track the two keys for us
        r MGET key1{t} key2{t}
        # Force the eviction of all the keys but one:
        r config set tracking-table-max-keys 1
        # Note that we may have other keys in the table for this client,
        # since we disabled/enabled tracking multiple time with the same
        # ID, and tracking does not do ID cleanups for performance reasons.
        # So we check that eventually we'll receive one or the other key,
        # otherwise the test will die for timeout.
        while 1 {
            set keys [lindex [$rd_redirection read] 2]
            if {$keys eq {key1{t}} || $keys eq {key2{t}}} break
        }
        # We should receive an expire notification for one of
        # the two keys (only one must remain)
        assert {$keys eq {key1{t}} || $keys eq {key2{t}}}
    }

    test {Invalidation message received for flushall} {
        clean_all
        r CLIENT TRACKING on REDIRECT $redir_id
        $rd_sg SET key1 1
        r GET key1
        $rd_sg FLUSHALL
        set msg [$rd_redirection read]
        assert {[lindex msg 2] eq {} }
    }

    test {Invalidation message received for flushdb} {
        clean_all
        r CLIENT TRACKING on REDIRECT $redir_id
        $rd_sg SET key1 1
        r GET key1
        $rd_sg FLUSHDB
        set msg [$rd_redirection read]
        assert {[lindex msg 2] eq {} }
    }

    test {Invalidation message received for swapdb} {
        clean_all
        r HELLO 3
        r CLIENT TRACKING on
        $rd_sg SELECT 9
        $rd_sg SET key1 old
        $rd_sg SELECT 10
        $rd_sg SET key1 new
        $rd_sg SELECT 9
        assert_equal [r GET key1] old
        $rd_sg SWAPDB 9 10
        # A null invalidation means that all the cached keys are invalid.
        assert_equal [r read] {invalidate {}}
        assert_equal [r GET key1] new
        r CLIENT TRACKING off
        $rd_sg SELECT 10
        $rd_sg FLUSHDB
        $rd_sg SELECT 9
    } {OK} {singledb:skip cluster:skip}

    test {Test ASYNC flushall} {
        clean_all
        r CLIENT TRACKING on REDIRECT $redir_id
        r GET key1
        r GET key2
        assert_equal [s 0 tracking_total_keys] 2
        $rd_sg FLUSHALL ASYNC
        assert_equal [s 0 tracking_total_keys] 0
        assert_equal [lindex [$rd_redirection read] 2] {}
    }

    test {flushdb tracking invalidation message is not interleaved with transaction response} {
        clean_all
        r HELLO 3
        r CLIENT TRACKING on
        r SET a{t} 1
        r GET a{t}
        r MULTI
        r FLUSHDB
        set res [r EXEC]
        assert_equal $res {OK}
        # Consume the invalidate message which is after command response
        r read
    } {invalidate {}}

    # Keys are defined to be evicted 100 at a time by default.
    # If after eviction the number of keys still surpasses the limit
    # defined in tracking-table-max-keys, we increases eviction 
    # effort to 200, and then 300, etc. 
    # This test tests this effort incrementation. 
    test {Server is able to evacuate enough keys when num of keys surpasses limit by more than defined initial effort} {
        clean_all
        set NUM_OF_KEYS_TO_TEST 250
        set TRACKING_TABLE_MAX_KEYS 1
        r CLIENT TRACKING on REDIRECT $redir_id
        for {set i 0} {$i < $NUM_OF_KEYS_TO_TEST} {incr i} {
            $rd_sg SET key$i $i
            r GET key$i
        }
        r config set tracking-table-max-keys $TRACKING_TABLE_MAX_KEYS
        # If not enough keys are evicted, we won't get enough invalidation
        # messages, and "$rd_redirection read" will block.
        # If too many keys are evicted, we will get too many invalidation
        # messages, and the assert will fail.
        for {set i 0} {$i < $NUM_OF_KEYS_TO_TEST - $TRACKING_TABLE_MAX_KEYS} {incr i} {
            $rd_redirection read
        }
        $rd_redirection PING
        assert {[$rd_redirection read] eq {pong {}}}
    }

    test {Tracking info is correct} {
        clean_all
        r CLIENT TRACKING on REDIRECT $redir_id
        $rd_sg SET key1 1
        $rd_sg SET key2 2
        r GET key1 
        r GET key2
        $rd CLIENT TRACKING on BCAST PREFIX prefix:
        assert [string match *OK* [$rd read]]
        $rd_sg SET prefix:key1 1 
        $rd_sg SET prefix:key2 2
        set info [r info]
        regexp "\r\ntracking_total_items:(.*?)\r\n" $info _ total_items
        regexp "\r\ntracking_total_keys:(.*?)\r\n" $info _ total_keys
        regexp "\r\ntracking_total_prefixes:(.*?)\r\n" $info _ total_prefixes
        regexp "\r\ntracking_clients:(.*?)\r\n" $info _ tracking_clients
        assert {$total_items == 2}
        assert {$total_keys == 2}
        assert {$total_prefixes == 1}
        assert {$tracking_clients == 2}
    }

    # ------------------------------------------------------------------------
    # The background dead-client-ID sweeper must be a no-op while every
    # registered client ID belongs to a connected client. These tests pin
    # that down:
    #  - IDs of connected clients are never removed, even while the sweeper
    #    reclaims dead IDs registered on the same keys (canary pattern).
    #  - Modifying/deleting a tracked key still invalidates every live
    #    tracking client and decrements tracking_total_items accordingly.
    #  - Redirection, NOLOOP, and BCAST delivery are unchanged.
    # Run over varied RESP versions, client counts, and NOLOOP combinations.
    # ------------------------------------------------------------------------
    foreach resp {2 3} {
        foreach noloop {0 1} {
            foreach num_clients {1 8} {
                test "Live tracking IDs are never reclaimed by the sweeper (resp $resp, noloop $noloop, $num_clients clients)" {
                    clean_all
                    set num_keys 15
                    # Seed keys that are NOT modified during the observation window.
                    for {set i 0} {$i < $num_keys} {incr i} {
                        $rd_sg SET pkey:$i v
                    }
                    # Spawn live tracking clients that read every key and STAY
                    # connected, so every registered ID references a live client.
                    set tclients {}
                    set opts "REDIRECT $redir_id"
                    if {$noloop} {set opts "$opts NOLOOP"}
                    for {set c 0} {$c < $num_clients} {incr c} {
                        set tc [valkey_deferring_client]
                        $tc HELLO $resp
                        $tc read
                        $tc CLIENT TRACKING on {*}$opts
                        assert_equal OK [$tc read]
                        for {set i 0} {$i < $num_keys} {incr i} {
                            $tc GET pkey:$i
                            $tc read
                        }
                        lappend tclients $tc
                    }
                    # A canary client tracks the same keys and disconnects,
                    # leaving dead IDs alongside the live ones.
                    set canary [valkey_deferring_client]
                    $canary HELLO 3
                    $canary read
                    $canary CLIENT TRACKING on
                    assert_equal OK [$canary read]
                    for {set i 0} {$i < $num_keys} {incr i} {
                        $canary GET pkey:$i
                        $canary read
                    }
                    # Each (key,id) pair is distinct: live clients + canary.
                    regexp "\r\ntracking_total_items:(.*?)\r\n" [r info] _ items_before
                    assert_equal [expr {($num_clients + 1) * $num_keys}] $items_before
                    $canary close
                    # Wait for the disconnect to be processed, then force a
                    # full synchronous sweep: reaching exactly the live count
                    # proves the sweep covered these keys and reclaimed only
                    # the dead canary IDs, never a live one.
                    wait_for_condition 50 100 {
                        [s tracking_clients] == $num_clients
                    } else {
                        fail "canary disconnect was not processed"
                    }
                    r debug sweep-tracking-table
                    set live_items [expr {$num_clients * $num_keys}]
                    assert_equal $live_items [s tracking_total_items]
                    # Delivery preserved: modifying a tracked key (by another
                    # client) still invalidates every live tracking client.
                    $rd_sg SET pkey:0 v2
                    for {set c 0} {$c < $num_clients} {incr c} {
                        assert_equal {pkey:0} [lindex [$rd_redirection read] 2]
                    }
                    foreach tc $tclients {$tc close}
                } {} {needs:debug}
            }
        }
    }

    # The leak scenario the sweeper exists for: every tracking client
    # disconnects and the tracked keys are never modified afterwards, so the
    # lazy reclamation in trackingInvalidateKey never runs for them. The
    # sweep must reclaim every dead ID and drop the emptied keys, returning
    # the table to empty.
    test {Sweeper reclaims the whole table after all tracking clients disconnect} {
        clean_all
        set num_keys 50
        set num_clients 5
        for {set i 0} {$i < $num_keys} {incr i} {
            $rd_sg SET skey:$i v
        }
        set tclients {}
        for {set c 0} {$c < $num_clients} {incr c} {
            set tc [valkey_deferring_client]
            $tc HELLO 3
            $tc read
            $tc CLIENT TRACKING on
            assert_equal OK [$tc read]
            for {set i 0} {$i < $num_keys} {incr i} {
                $tc GET skey:$i
                $tc read
            }
            lappend tclients $tc
        }
        assert_equal [expr {$num_clients * $num_keys}] [s tracking_total_items]
        assert_equal $num_keys [s tracking_total_keys]
        foreach tc $tclients {$tc close}
        wait_for_condition 50 100 {
            [s tracking_clients] == 0
        } else {
            fail "tracking client disconnects were not processed"
        }
        # Without modifying any tracked key, only the sweep can reclaim the
        # dead IDs. It must empty the table entirely.
        r debug sweep-tracking-table
        assert_equal 0 [s tracking_total_items]
        assert_equal 0 [s tracking_total_keys]
    } {} {needs:debug}

    # Modifying or deleting a tracked key sends invalidation to all live
    # tracking clients, frees the key's inner rax, and decrements
    # tracking_total_items by the number of registered IDs.
    test {Modify/delete frees inner IDs and decrements tracking_total_items} {
        clean_all
        set num_clients 4
        $rd_sg SET ka 1
        $rd_sg SET kb 2
        set tclients {}
        for {set c 0} {$c < $num_clients} {incr c} {
            set tc [valkey_deferring_client]
            $tc CLIENT TRACKING on REDIRECT $redir_id
            assert_equal OK [$tc read]
            $tc GET ka
            $tc read
            $tc GET kb
            $tc read
            lappend tclients $tc
        }
        # Two keys, each tracked by num_clients distinct live IDs.
        assert_equal 2 [s tracking_total_keys]
        assert_equal [expr {2 * $num_clients}] [s tracking_total_items]
        # Modify ka -> every live client invalidated; ka's inner rax freed and
        # tracking_total_items drops by the number of IDs registered for ka.
        $rd_sg SET ka v
        for {set c 0} {$c < $num_clients} {incr c} {
            assert_equal {ka} [lindex [$rd_redirection read] 2]
        }
        assert_equal 1 [s tracking_total_keys]
        assert_equal $num_clients [s tracking_total_items]
        # Delete kb -> every live client invalidated; table becomes empty.
        $rd_sg DEL kb
        for {set c 0} {$c < $num_clients} {incr c} {
            assert_equal {kb} [lindex [$rd_redirection read] 2]
        }
        assert_equal 0 [s tracking_total_keys]
        assert_equal 0 [s tracking_total_items]
        foreach tc $tclients {$tc close}
    }

    # Broadcast-mode tracking uses the prefix table, not the per-key inner
    # rax, so it never contributes to tracking_total_items and is outside the
    # dead-ID sweeper's scope. Delivery must remain unchanged.
    test {BCAST tracking does not populate inner table and delivery is unchanged} {
        clean_all
        set rd_bcast [valkey_deferring_client]
        $rd_bcast CLIENT TRACKING on BCAST REDIRECT $redir_id PREFIX bp:
        assert_equal OK [$rd_bcast read]
        # BCAST does not populate the inner per-key tracking table. Hash tags
        # keep the MSET single-slot for the external-cluster run.
        $rd_sg MSET bp:{t}1 1 bp:{t}2 2
        assert_equal 0 [s tracking_total_items]
        assert_equal 0 [s tracking_total_keys]
        # Delivery preserved: prefix-matching keys are broadcast to the client.
        assert_equal {bp:{t}1 bp:{t}2} [lsort [lindex [$rd_redirection read] 2]]
        $rd_bcast close
        # Still no inner-table growth after the sweep runs, even once the
        # BCAST client is gone: it never registered in the inner table.
        r debug sweep-tracking-table
        assert_equal 0 [s tracking_total_items]
    } {} {needs:debug}

    test {CLIENT GETREDIR provides correct client id} {
        # Establish our own precondition instead of relying on tracking state
        # left over by a preceding test (prior tests may reset it via clean_all).
        r CLIENT TRACKING on REDIRECT $redir_id
        set res [r CLIENT GETREDIR]
        assert_equal $redir_id $res
        r CLIENT TRACKING off
        set res [r CLIENT GETREDIR]
        assert_equal -1 $res
        r CLIENT TRACKING on
        set res [r CLIENT GETREDIR]
        assert_equal 0 $res
    }

    test {CLIENT TRACKINGINFO provides reasonable results when tracking off} {
        r CLIENT TRACKING off
        set res [r client trackinginfo]
        set flags [dict get $res flags]
        assert_equal {off} $flags
        set redirect [dict get $res redirect]
        assert_equal {-1} $redirect
        set prefixes [dict get $res prefixes]
        assert_equal {} $prefixes
    }

    test {CLIENT TRACKINGINFO provides reasonable results when tracking on} {
        r CLIENT TRACKING on
        set res [r client trackinginfo]
        set flags [dict get $res flags]
        assert_equal {on} $flags
        set redirect [dict get $res redirect]
        assert_equal {0} $redirect
        set prefixes [dict get $res prefixes]
        assert_equal {} $prefixes
    }

    test {CLIENT TRACKINGINFO provides reasonable results when tracking on with options} {
        r CLIENT TRACKING on REDIRECT $redir_id noloop
        set res [r client trackinginfo]
        set flags [dict get $res flags]
        assert_equal {on noloop} $flags
        set redirect [dict get $res redirect]
        assert_equal $redir_id $redirect
        set prefixes [dict get $res prefixes]
        assert_equal {} $prefixes
    }

    test {CLIENT TRACKINGINFO provides reasonable results when tracking optin} {
        r CLIENT TRACKING off
        r CLIENT TRACKING on optin
        set res [r client trackinginfo]
        set flags [dict get $res flags]
        assert_equal {on optin} $flags
        set redirect [dict get $res redirect]
        assert_equal {0} $redirect
        set prefixes [dict get $res prefixes]
        assert_equal {} $prefixes

        r CLIENT CACHING yes
        set res [r client trackinginfo]
        set flags [dict get $res flags]
        assert_equal {on optin caching-yes} $flags
    }

    test {CLIENT TRACKINGINFO provides reasonable results when tracking optout} {
        r CLIENT TRACKING off
        r CLIENT TRACKING on optout
        set res [r client trackinginfo]
        set flags [dict get $res flags]
        assert_equal {on optout} $flags
        set redirect [dict get $res redirect]
        assert_equal {0} $redirect
        set prefixes [dict get $res prefixes]
        assert_equal {} $prefixes

        r CLIENT CACHING no
        set res [r client trackinginfo]
        set flags [dict get $res flags]
        assert_equal {on optout caching-no} $flags
    }

    test {CLIENT TRACKINGINFO provides reasonable results when tracking bcast mode} {
        r CLIENT TRACKING off
        r CLIENT TRACKING on BCAST PREFIX foo PREFIX bar
        set res [r client trackinginfo]
        set flags [dict get $res flags]
        assert_equal {on bcast} $flags
        set redirect [dict get $res redirect]
        assert_equal {0} $redirect
        set prefixes [lsort [dict get $res prefixes]]
        assert_equal {bar foo} $prefixes

        r CLIENT TRACKING off
        r CLIENT TRACKING on BCAST
        set res [r client trackinginfo]
        set prefixes [dict get $res prefixes]
        assert_equal {{}} $prefixes
    }

    test {CLIENT TRACKINGINFO provides reasonable results when tracking redir broken} {
        clean_all
        r HELLO 3
        r CLIENT TRACKING on REDIRECT $redir_id
        $rd_sg SET key1 1
        r GET key1
        $rd_redirection QUIT
        assert_equal OK [$rd_redirection read]
        $rd_sg SET key1 2
        set res [lsearch -exact [r read] "tracking-redir-broken"]
        assert {$res >= 0}
        set res [r client trackinginfo]
        set flags [dict get $res flags]
        assert_equal {on broken_redirect} $flags
        set redirect [dict get $res redirect]
        assert_equal $redir_id $redirect
        set prefixes [dict get $res prefixes]
        assert_equal {} $prefixes
    }

    test {Regression test for #11715} {
        # This issue manifests when a client invalidates keys through the max key
        # limit, which invalidates keys to get the server below the limit, but no command is
        # then executed. This can occur in several ways but the simplest is through 
        # multi-exec which queues commands.
        clean_all
        r config set tracking-table-max-keys 2

        # The cron will invalidate keys if we're above the limit, so disable it.
        r debug pause-cron 1

        # Set up a client that has listened to 2 keys and start a multi, this
        # sets up the crash for later.
        $rd HELLO 3
        $rd read
        $rd CLIENT TRACKING on
        assert_match "OK" [$rd read]
        $rd mget "1{tag}" "2{tag}"
        assert_match "{} {}" [$rd read]
        $rd multi
        assert_match "OK" [$rd read]

        # Reduce the tracking table keys to 1, this doesn't immediately take affect, but
        # instead will apply on the next command.
        r config set tracking-table-max-keys 1

        # This command will get queued, so make sure this command doesn't crash.
        $rd ping
        $rd exec

        # Validate we got some invalidation message and then the command was queued.
        assert_match "invalidate *{tag}" [$rd read]
        assert_match "QUEUED" [$rd read]
        assert_match "PONG" [$rd read]

        r debug pause-cron 0
    } {OK} {needs:debug}

    foreach resp {3 2} {
        test "RESP$resp based basic invalidation with client reply off" {
            # This entire test is mostly irrelevant for RESP2, but we run it anyway just for some extra coverage.
            clean_all

            $rd hello $resp
            $rd read
            $rd client tracking on
            $rd read

            $rd_sg set foo bar
            $rd get foo
            $rd read

            $rd client reply off

            $rd_sg set foo bar2

            if {$resp == 3} {
                assert_equal {invalidate foo} [$rd read]
            } elseif {$resp == 2} { } ;# Just coverage

            # Verify things didn't get messed up and no unexpected reply was pushed to the client.
            $rd client reply on
            assert_equal {OK} [$rd read]
            $rd ping
            assert_equal {PONG} [$rd read]
        }
    }

    test {RESP3 based basic redirect invalidation with client reply off} {
        clean_all

        set rd_redir [valkey_deferring_client]
        $rd_redir hello 3
        $rd_redir read

        $rd_redir client id
        set rd_redir_id [$rd_redir read]

        $rd client tracking on redirect $rd_redir_id
        $rd read

        $rd_sg set foo bar
        $rd get foo
        $rd read

        $rd_redir client reply off

        $rd_sg set foo bar2
        assert_equal {invalidate foo} [$rd_redir read]

        # Verify things didn't get messed up and no unexpected reply was pushed to the client.
        $rd_redir client reply on
        assert_equal {OK} [$rd_redir read]
        $rd_redir ping
        assert_equal {PONG} [$rd_redir read]

        $rd_redir close
    }

    test {RESP3 based basic tracking-redir-broken with client reply off} {
        clean_all

        $rd hello 3
        $rd read
        $rd client tracking on redirect $redir_id
        $rd read

        $rd_sg set foo bar
        $rd get foo
        $rd read

        $rd client reply off

        $rd_redirection quit
        $rd_redirection read

        $rd_sg set foo bar2

        set res [lsearch -exact [$rd read] "tracking-redir-broken"]
        assert_morethan_equal $res 0

        # Verify things didn't get messed up and no unexpected reply was pushed to the client.
        $rd client reply on
        assert_equal {OK} [$rd read]
        $rd ping
        assert_equal {PONG} [$rd read]
    }

    test {Tracking source disconnect notifies the redirect client} {
        clean_all
        set rd_src [valkey_deferring_client]
        test_defer [list catch {$rd_src close}]
        $rd_src CLIENT ID
        set src_id [$rd_src read]
        $rd_src CLIENT TRACKING on REDIRECT $redir_id
        $rd_src read
        # The data connection is gone, so the redirect client must drop its
        # whole cache: it gets a NULL invalidation, meaning "all keys".
        r CLIENT KILL ID $src_id
        set msg [$rd_redirection read]
        assert_equal {message __redis__:invalidate {}} $msg
    }

    test {Tracking source disconnect notifies the redirect client - RESP3} {
        clean_all
        set rd_redir3 [valkey_deferring_client]
        test_defer [list catch {$rd_redir3 close}]
        $rd_redir3 HELLO 3
        $rd_redir3 read
        $rd_redir3 CLIENT ID
        set redir3_id [$rd_redir3 read]
        set rd_src [valkey_deferring_client]
        test_defer [list catch {$rd_src close}]
        $rd_src CLIENT ID
        set src_id [$rd_src read]
        $rd_src CLIENT TRACKING on REDIRECT $redir3_id
        $rd_src read
        r CLIENT KILL ID $src_id
        # RESP3 redirect clients get a push message instead of a Pub/Sub one.
        assert_equal {invalidate {}} [$rd_redir3 read]
    }

    test {Tracking source disconnect notifies the redirect client - mixed RESP versions} {
        clean_all
        # RESP3 source redirecting to a RESP2 Pub/Sub client. The NULL has to be
        # encoded with the RESP version of the client that receives it.
        set rd_src3 [valkey_deferring_client]
        test_defer [list catch {$rd_src3 close}]
        $rd_src3 HELLO 3
        $rd_src3 read
        $rd_src3 CLIENT ID
        set src_id [$rd_src3 read]
        $rd_src3 CLIENT TRACKING on REDIRECT $redir_id
        $rd_src3 read
        r CLIENT KILL ID $src_id
        set msg [$rd_redirection read]
        assert_equal {message __redis__:invalidate {}} $msg
    }

    test {Tracking OFF does not notify the redirect client} {
        clean_all
        set rd_src [valkey_deferring_client]
        test_defer [list catch {$rd_src close}]
        $rd_src CLIENT TRACKING on REDIRECT $redir_id
        $rd_src read
        $rd_src CLIENT TRACKING off
        $rd_src read
        # A voluntary CLIENT TRACKING off is not a disconnect. Prove nothing was
        # sent by making a second redirecting client generate the next message:
        # a stray NULL invalidation would be read instead of the key name.
        set rd_src2 [valkey_deferring_client]
        test_defer [list catch {$rd_src2 close}]
        $rd_src2 CLIENT TRACKING on REDIRECT $redir_id
        $rd_src2 read
        $rd_src2 GET offkey
        $rd_src2 read
        $rd_sg SET offkey 1
        set msg [$rd_redirection read]
        assert_equal {offkey} [lindex $msg 2]
    }

    test {RESET does not notify the redirect client} {
        clean_all
        set rd_src [valkey_deferring_client]
        test_defer [list catch {$rd_src close}]
        $rd_src CLIENT TRACKING on REDIRECT $redir_id
        $rd_src read
        $rd_src GET resetkey
        $rd_src read
        # RESET resets a live connection, so it behaves like CLIENT TRACKING off.
        $rd_src RESET
        $rd_src read ; # Consume the +RESET reply.
        set rd_src2 [valkey_deferring_client]
        test_defer [list catch {$rd_src2 close}]
        $rd_src2 CLIENT TRACKING on REDIRECT $redir_id
        $rd_src2 read
        $rd_src2 GET resetkey
        $rd_src2 read
        $rd_sg SET resetkey 1
        set msg [$rd_redirection read]
        assert_equal {resetkey} [lindex $msg 2]
    }

    test {Tracking source disconnect with a dead redirect target} {
        clean_all
        set rd_dead [valkey_deferring_client]
        $rd_dead CLIENT ID
        set dead_id [$rd_dead read]
        set rd_src [valkey_deferring_client]
        test_defer [list catch {$rd_src close}]
        $rd_src CLIENT ID
        set src_id [$rd_src read]
        # The redirect target has to exist when tracking is enabled, so set up
        # the redirection and only then let the target go away.
        $rd_src CLIENT TRACKING on REDIRECT $dead_id
        $rd_src read
        $rd_dead close
        # Closing the local connection does not mean the server has dropped the
        # client yet; wait until it is really gone so the missing-target path is
        # the one being exercised.
        wait_for_condition 50 100 {
            ![string match "*id=$dead_id *" [r client list]]
        } else {
            fail "dead redirect target still in CLIENT LIST"
        }
        r CLIENT KILL ID $src_id
        # The target is gone, so there is nothing to notify and nothing to crash.
        assert_equal {PONG} [r PING]
    }

    test {Tracking self-redirect does not crash on disconnect} {
        clean_all
        set rd_self [valkey_deferring_client]
        $rd_self CLIENT ID
        set self_id [$rd_self read]
        $rd_self CLIENT TRACKING on REDIRECT $self_id
        $rd_self read
        r CLIENT KILL ID $self_id
        # A client redirecting to itself must not have a reply appended to it
        # while it is being freed.
        assert_equal {PONG} [r PING]
    }

    $rd_redirection close
    $rd_sg close
    $rd close
}

# Just some extra coverage for --log-req-res, because we do not
# run the full tracking unit in that mode
start_server {tags {"tracking network"}} {
    test {CLIENT TRACKINGINFO when start} {
        set res [r client trackinginfo]
        set flags [dict get $res flags]
        assert_equal {off} $flags
        set redirect [dict get $res redirect]
        assert_equal {-1} $redirect
        set prefixes [dict get $res prefixes]
        assert_equal {} $prefixes
    }

    test {Coverage: Basic CLIENT CACHING} {
        set rd_redirection [valkey_deferring_client]
        test_defer [list $rd_redirection close]
        $rd_redirection client id
        set redir_id [$rd_redirection read]
        assert_equal {OK} [r CLIENT TRACKING on OPTIN REDIRECT $redir_id]
        assert_equal {OK} [r CLIENT CACHING yes]
        r CLIENT TRACKING off
    } {OK}

    test {Coverage: Basic CLIENT REPLY} {
        r CLIENT REPLY on
    } {OK}

    test {Coverage: Basic CLIENT TRACKINGINFO} {
        r CLIENT TRACKINGINFO
    } {flags off redirect -1 prefixes {}}

    test {Coverage: Basic CLIENT GETREDIR} {
        r CLIENT GETREDIR
    } {-1}
}
