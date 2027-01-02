set testmodule [file normalize tests/modules/keyspace_events.so]

# Helper Functions
# Allows us to probe behaviours of triggered commands

# Helper: Arms a command for an event, then triggers it and returns whether the
# command ran (1), ran and failed or errored (-1), or didn't run (0)
proc trigger_cmd {channel event cmd trigger} {
    r keyspace.set_trigger $channel $event {*}$cmd
    r {*}$trigger
    r keyspace.get_trigger
}

# Helper: Arms a command for the hexpired notification from active field expiry,
# and returns whether the command ran
proc trigger_cmd_on_active_expiry {cmd} {
    r keyspace.set_trigger ks hexpired {*}$cmd
    r hpexpire k 1 FIELDS 1 f
    wait_for_condition 100 50 {
        [r keyspace.get_trigger] != 0
    } else {
        fail "active field expiry didn't reclaim the field"
    }
    r keyspace.get_trigger
}

# Helper: Sweeps triggers and read commands. Each read must run without error,
# and the emptied key must be deleted afterwards.
proc assert_reads_after_emptying {enc setup triggers reads} {
    # Setup: we need to assert the server exercises the encoding we intend
    r del k
    r {*}$setup
    assert_encoding $enc k

    foreach {event trigger} $triggers {
        foreach read $reads {
            r del k k2
            r {*}$setup
            assert_equal 1 [trigger_cmd ks $event $read $trigger] "$trigger, then $read"
            assert_equal 0 [r exists k]
        }
    }
}

# Helper: Runs the trigger on a missing key and checks, from the "new"
# notification, that the key has a type and at least one element
proc assert_key_complete_on_new {setup trigger} {
    set check {
        local t = redis.call('type', KEYS[1])['ok']
        local len = ({list = 'llen', set = 'scard', zset = 'zcard', hash = 'hlen'})[t]
        if not len or redis.call(len, KEYS[1]) == 0 then
            return redis.error_reply('incomplete ' .. t)
        end
    }
    r flushdb
    if {$setup ne {}} { r {*}$setup }
    assert_equal 1 [trigger_cmd ks new [list EVAL $check 1 k] $trigger] $trigger
}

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

    # Sorted set: sweep read and deletion commands
    # Read commands should not crash the server
    set zset_reads {
        {ZRANK k a}
        {ZREVRANK k a WITHSCORE}
        {ZRANDMEMBER k}
        {ZRANDMEMBER k -2}
        {ZRANDMEMBER k -2 WITHSCORES}
        {DEBUG DIGEST-VALUE k}
    }
    set zset_triggers {
        zpopmin {ZPOPMIN k}
        zpopmax {ZPOPMAX k 5}
        zpopmin {ZMPOP 1 k MIN}
        zpopmin {BZPOPMIN k 0}
    }
    # We check both listpack and btree encodings
    foreach {enc max} {listpack 128 btree 0} {
        start_server [list overrides [list loadmodule $testmodule zset-max-listpack-entries $max]] {
            test "Emptied sorted set: reads from the pop notification - $enc" {
                assert_reads_after_emptying $enc {zadd k 1 a} $zset_triggers $zset_reads
            }
        }
    }

    # Set: sweep read and deletion commands
    # Read commands should not crash the server
    set set_reads {
        {SRANDMEMBER k}
        {SRANDMEMBER k -2}
    }
    # We check intset, listpack, and hashtable encodings
    foreach {enc member max_intset max_listpack} {intset 1 512 128 listpack a 512 128 hashtable a 0 0} {
        set set_triggers [list spop {SPOP k} srem [list SMOVE k k2 $member]]
        start_server [list overrides [list loadmodule $testmodule set-max-intset-entries $max_intset set-max-listpack-entries $max_listpack]] {
            test "Emptied set: reads from the pop notification - $enc" {
                assert_reads_after_emptying $enc [list sadd k $member] $set_triggers $set_reads
            }
        }
    }

    # Hash: sweep read and deletion commands
    # Read commands should not crash the server
    set hash_reads {
        {HRANDFIELD k -2}
        {HRANDFIELD k -2 WITHVALUES}
    }
    set hash_triggers {
        hexpired {HPEXPIRE k 0 FIELDS 1 f}
        hexpired {HGETEX k PXAT 1 FIELDS 1 f}
        hexpired {HSETEX k PXAT 1 FIELDS 1 f v}
    }
    # We check listpack and hashtable encodings
    foreach {enc max} {listpack 128 hashtable 0} {
        start_server [list overrides [list loadmodule $testmodule hash-max-listpack-entries $max]] {
            test "Emptied hash: reads from the field expiry notification - $enc" {
                assert_reads_after_emptying $enc {hset k f v} $hash_triggers $hash_reads

                # Active field expiry: the notification comes from the server cron.
                foreach read $hash_reads {
                    r del k
                    r hset k f v
                    assert_equal 1 [trigger_cmd_on_active_expiry $read] "active expiry, $read"
                    assert_equal 0 [r exists k]
                }
            }
        }
    }

    # List: sweep read and deletion commands
    # Read commands should not crash the server
    set list_reads {
        {MEMORY USAGE k}
    }
    # We check listpack and quicklist encodings
    foreach {enc m} [list listpack a quicklist [string repeat x 10000]] {
        set list_triggers [list \
            lpop {LPOP k} \
            rpop {RPOP k 5} \
            lpop {LMPOP 1 k LEFT} \
            lpop {BLPOP k 0} \
            lpop {LMOVE k k2 LEFT LEFT} \
            rpop {RPOPLPUSH k k2} \
            ltrim {LTRIM k 1 0} \
            lrem [list LREM k 0 $m]]
        start_server [list overrides [list loadmodule $testmodule]] {
            test "Emptied list: reads from the pop notification - $enc" {
                assert_reads_after_emptying $enc [list rpush k $m] $list_triggers $list_reads
            }
        }
    }

    # Key-deleted events: across multiple collections
    # Ensure that read commands don't crash the server
    set key_del_cases [list \
        {zadd k 1 a} {ZREM k a} {ZRANDMEMBER k -2} \
        {sadd k a} {SREM k a} {SRANDMEMBER k -2} \
        {hset k f v} {HDEL k f} {HRANDFIELD k -2} \
        [list rpush k [string repeat x 10000]] {LPOP k} {MEMORY USAGE k}]
    start_server [list overrides [list loadmodule $testmodule zset-max-listpack-entries 0 set-max-intset-entries 0 set-max-listpack-entries 0]] {
        test "Emptied collections: reads from the key-deleted event" {
            foreach {setup trigger read} $key_del_cases {
                r del k
                r {*}$setup
                assert_equal 1 [trigger_cmd kev * $read $trigger] "$trigger, then $read"
                assert_equal 0 [r exists k]
            }
        }
    }

    start_server [list overrides [list loadmodule $testmodule]] {
        # New-key events: ensure module sees the key once it has elements
        # Cases are checked from where keys can be added
        test "Created collections: the key is complete in the new notification" {
            assert_key_complete_on_new {} {RPUSH k a}
            assert_key_complete_on_new {rpush src a} {LMOVE src k LEFT LEFT}
            assert_key_complete_on_new {} {SADD k a}
            assert_key_complete_on_new {sadd src a} {SMOVE src k a}
            assert_key_complete_on_new {} {ZADD k 1 a}
            assert_key_complete_on_new {} {HSET k f v}
            assert_key_complete_on_new {} {HSETNX k f v}
            assert_key_complete_on_new {} {HINCRBY k f 1}
            assert_key_complete_on_new {} {HINCRBYFLOAT k f 1.5}
            assert_key_complete_on_new {} {HSETEX k EX 100 FIELDS 1 f v}
        }

        # For coverage, ensure that an empty collection can't be seen
        # Because of the expiry, fields are deleted as they are set
        # The read must see a missing key, not crash
        test "Created collections: HSETEX with a past expiry, reads from the new notification" {
            r flushdb
            assert_equal 1 [trigger_cmd ks new {HRANDFIELD k -2} {HSETEX k PXAT 1 FIELDS 1 f v}]
            assert_equal 0 [r exists k]
        }
    }
}
