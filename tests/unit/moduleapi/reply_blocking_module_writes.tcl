# Reply blocking must track every key a module modifies or reads, not only the
# keys a command declares through keyspecs. A read of such a key has to wait
# until the write that produced it is durable.

set rbwmodule [file normalize tests/modules/reply_blocking_writes.so]

start_server {tags {"modules durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes}} {
    r module load $rbwmodule

    # Issue a read on a fresh connection and assert its reply is withheld
    # while the AOF is paused, then released once it resumes.
    # waiting is the number of clients expected on the waiting list once the
    # read is held (a writer whose own reply is held counts too).
    proc assert_read_held_until_resume {cmd expected waiting} {
        set rd [valkey_deferring_client]
        $rd {*}$cmd
        wait_for_condition 50 100 {
            [string match "*reply_blocking_clients_waiting_ack:$waiting*" [r info debug]]
        } else {
            r debug reply-blocking-resume aof
            fail "read '$cmd' was not held for durability"
        }
        # Give a leaked reply time to arrive before checking for it.
        after 100
        set fd [$rd channel]
        fconfigure $fd -blocking 0
        assert_equal "" [read $fd]
        fconfigure $fd -blocking 1

        r debug reply-blocking-resume aof
        r ping
        assert_equal $expected [$rd read]
        $rd close
    }

    test "Read of a key written by VM_Call from a module timer waits for durability" {
        r del rbw:timer
        r debug reply-blocking-pause aof
        r rbw.timerset rbw:timer t1
        wait_for_condition 50 100 {
            [catch {r debug object rbw:timer}] == 0
        } else {
            r debug reply-blocking-resume aof
            fail "timer did not fire"
        }
        assert_read_held_until_resume {get rbw:timer} t1 1
    }

    test "Read of a key written by VM_Call from a keyless module command waits for durability" {
        r debug reply-blocking-pause aof
        set writer [valkey_deferring_client]
        $writer rbw.callset rbw:callset v1
        wait_for_condition 50 100 {
            [catch {r debug object rbw:callset}] == 0
        } else {
            r debug reply-blocking-resume aof
            fail "write was not applied"
        }
        assert_read_held_until_resume {get rbw:callset} v1 2
        assert_equal OK [$writer read]
        $writer close
    }

    test "Read of a key written through the low-level key API waits for durability" {
        r debug reply-blocking-pause aof
        set writer [valkey_deferring_client]
        $writer rbw.keyset rbw:keyset v2
        wait_for_condition 50 100 {
            [catch {r debug object rbw:keyset}] == 0
        } else {
            r debug reply-blocking-resume aof
            fail "write was not applied"
        }
        assert_read_held_until_resume {get rbw:keyset} v2 2
        assert_equal OK [$writer read]
        $writer close
    }

    test "Read through the low-level key API of a dirty key waits for durability" {
        r set rbw:clean c
        r debug reply-blocking-pause aof
        set writer [valkey_deferring_client]
        $writer set rbw:keyget dirty
        wait_for_condition 50 100 {
            [string match "*reply_blocking_clients_waiting_ack:1*" [r info debug]]
        } else {
            r debug reply-blocking-resume aof
            fail "write was not held"
        }
        # Control: reading a clean key the same way is not held.
        assert_equal c [r rbw.keyget rbw:clean]
        assert_read_held_until_resume {rbw.keyget rbw:keyget} dirty 2
        assert_equal OK [$writer read]
        $writer close
    }

    test "Reply and MONITOR feed of a flagless module command that writes through VM_Call wait for durability" {
        r del rbw:flagless
        set mon [valkey_deferring_client]
        $mon monitor
        assert_equal OK [$mon read]
        r debug reply-blocking-pause aof
        set writer [valkey_deferring_client]
        # SET with "!" through VM_Call: propagated to the AOF, whose fsync is paused.
        $writer rbw.flaglesscallset rbw:flagless v1
        wait_for_condition 50 100 {
            [catch {r debug object rbw:flagless}] == 0
        } else {
            r debug reply-blocking-resume aof
            fail "write was not applied"
        }
        # Give a leaked reply / monitor line time to arrive.
        after 200
        set wfd [$writer channel]
        fconfigure $wfd -blocking 0
        set wgot [read $wfd]
        fconfigure $wfd -blocking 1
        set mfd [$mon channel]
        fconfigure $mfd -blocking 0
        set mgot [read $mfd]
        fconfigure $mfd -blocking 1
        r debug reply-blocking-resume aof
        $writer close
        $mon close
        assert_equal "" $wgot "writer received its reply before the SET was fsynced"
        assert_equal -1 [string first "rbw:flagless" $mgot] "MONITOR saw the SET before it was fsynced"
    }

    test "A module write that propagates nothing is not held" {
        # Nothing reaches the AOF, so the replication offset doesn't move and
        # there is nothing to wait for. The reply must not wait for an
        # unrelated write to advance the acknowledged offset.
        r set rbw:advance v
        set rd [valkey_deferring_client]
        $rd rbw.localset rbw:local v
        set fd [$rd channel]
        fconfigure $fd -blocking 0
        set got ""
        wait_for_condition 50 20 {
            [string length [append got [read $fd]]] > 0
        } else {
            fconfigure $fd -blocking 1
            $rd close
            fail "reply of a write that propagated nothing was held"
        }
        fconfigure $fd -blocking 1
        assert_equal "+OK\r\n" $got
        $rd close
    }
}

set bcmodule [file normalize tests/modules/blockedclient.so]

start_server {tags {"modules durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes}} {
    r module load $bcmodule

    test "A blocking VM_Call (K flag) served while the AOF is paused survives a demotion" {
        r del rbk:list
        set rd [valkey_deferring_client]
        $rd do_rm_call_async blpop rbk:list 0
        wait_for_blocked_clients_count 1
        r debug reply-blocking-pause aof
        set w [valkey_deferring_client]
        $w lpush rbk:list a
        wait_for_condition 50 20 {
            [getInfoProperty [r info debug] reply_blocking_clients_waiting_ack] >= 1
        } else {
            fail "the LPUSH was not held"
        }
        # Demote before the write is acknowledged, then promote again.
        r replicaof 127.0.0.1 1
        r replicaof no one
        r debug reply-blocking-resume aof
        # The popped reply was held on the LPUSH, so the demotion dropped the
        # client, as it drops every client whose reply waits on a write.
        catch {$rd read} err
        assert_match {*I/O error*} $err
        $w close
        # The module temp-client pool must still be valid.
        r lpush rbk:list b
        assert_equal {rbk:list b} [r do_rm_call_async blpop rbk:list 0]
        $rd close
        assert_equal PONG [r ping]
    }
}

set ksmodule [file normalize tests/modules/keyspace_events.so]

start_server {tags {"modules durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes notify-keyspace-events Kd}} {
    r module load $ksmodule

    test "A keyspace event that follows no write is delivered without waiting for a later one" {
        set rd [valkey_deferring_client]
        $rd psubscribe *
        $rd read
        # Notifies without writing: the event's offset is already durable.
        r keyspace.notify rbks:x
        assert_equal {pmessage * __keyspace@9__:rbks:x notify} [$rd read]
        $rd close
    }
}
