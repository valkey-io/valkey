# A reply a module writes to a client it unblocked (VM_BlockClientOnKeys reply
# callback, or a VM_UnblockClient reply glued in by AddReplyFromClient) is
# written outside processCommand. It must still wait until the writes it may
# depend on are durable.

set bokmodule [file normalize tests/modules/blockonkeys.so]
set bcmodule [file normalize tests/modules/blockedclient.so]

start_server {tags {"modules durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes}} {
    r module load $bokmodule
    r module load $bcmodule

    # Returns whatever $rd has received so far, without blocking.
    proc pending_bytes {rd} {
        set fd [$rd channel]
        fconfigure $fd -blocking 0
        set data [read $fd]
        fconfigure $fd -blocking 1
        return $data
    }

    # Control: a plain BLPOP served by the same kind of push is held (its
    # re-execution goes through processCommand and the reply-blocking hooks).
    test "Control: plain BLPOP reply waits for durability" {
        r del ctl:list
        set b [valkey_deferring_client]
        $b blpop ctl:list 0
        wait_for_blocked_clients_count 1
        r debug reply-blocking-pause aof
        set a [valkey_deferring_client]
        $a lpush ctl:list v
        wait_for_condition 50 100 {
            [getInfoProperty [r info debug] reply_blocking_clients_waiting_ack] >= 1
        } else {
            r debug reply-blocking-resume aof
            fail "the LPUSH reply was not held"
        }
        after 200
        set a_seen [pending_bytes $a]
        set b_seen [pending_bytes $b]
        r debug reply-blocking-resume aof
        r ping
        assert_equal {ctl:list v} [$b read]
        $a close
        $b close
        assert_equal "" $a_seen
        assert_equal "" $b_seen
    }

    test "VM_BlockClientOnKeys reply callback reply waits for durability" {
        r del fslk
        set b [valkey_deferring_client]
        $b fsl.bpop fslk 0
        wait_for_blocked_clients_count 1

        r debug reply-blocking-pause aof
        set a [valkey_deferring_client]
        $a fsl.push fslk 1
        # The writer A's reply is held until the fsync.
        wait_for_condition 50 100 {
            [getInfoProperty [r info debug] reply_blocking_clients_waiting_ack] >= 1
        } else {
            r debug reply-blocking-resume aof
            fail "the FSL.PUSH reply was not held"
        }
        after 200
        set a_seen [pending_bytes $a]
        set b_seen [pending_bytes $b]
        r debug reply-blocking-resume aof
        r ping
        $a close
        $b close
        assert_equal "" $a_seen
        # B's popped value comes from A's not-yet-fsynced push: it must be held too.
        assert_equal "" $b_seen
    }

    test "VM_UnblockClient reply (do_rm_call_async blpop) waits for durability" {
        r del rbk2:list
        set b [valkey_deferring_client]
        $b do_rm_call_async blpop rbk2:list 0
        wait_for_blocked_clients_count 1

        r debug reply-blocking-pause aof
        set a [valkey_deferring_client]
        $a lpush rbk2:list v
        wait_for_condition 50 100 {
            [getInfoProperty [r info debug] reply_blocking_clients_waiting_ack] >= 1
        } else {
            r debug reply-blocking-resume aof
            fail "the LPUSH reply was not held"
        }
        after 200
        set a_seen [pending_bytes $a]
        set b_seen [pending_bytes $b]
        r debug reply-blocking-resume aof
        r ping
        $a close
        $b close
        assert_equal "" $a_seen
        assert_equal "" $b_seen
    }

    test "Flagless module command reading a key that is not durable waits for durability" {
        r del fslr
        r debug reply-blocking-pause aof
        set a [valkey_deferring_client]
        $a fsl.push fslr 3
        wait_for_condition 50 100 {
            [getInfoProperty [r info debug] reply_blocking_clients_waiting_ack] >= 1
        } else {
            r debug reply-blocking-resume aof
            fail "the FSL.PUSH reply was not held"
        }
        set b [valkey_deferring_client]
        # FSL.GETALL is registered with no "readonly" or "write" flag.
        $b fsl.getall fslr
        after 200
        set b_seen [pending_bytes $b]
        r debug reply-blocking-resume aof
        assert_equal "" $b_seen
        assert_equal 3 [$b read]
        $a close
        $b close
    }

    test "VM_BlockClientOnKeys holds both the reply and the client's own keyspace notification until durable" {
        test_config_set r notify-keyspace-events Kd
        r del fslk2
        set b [valkey_deferring_client]
        $b hello 3
        $b read
        set db [expr {$::singledb ? 0 : 9}]
        set channel __keyspace@${db}__:fslk2
        subscribe $b [list $channel]
        $b fsl.bpop fslk2 0
        wait_for_blocked_clients_count 1
        r debug reply-blocking-pause aof
        set a [valkey_deferring_client]
        $a fsl.push fslk2 7
        wait_for_condition 50 100 {
            [getInfoProperty [r info debug] reply_blocking_clients_waiting_ack] >= 2
        } else {
            r debug reply-blocking-resume aof
            fail "the FSL.BPOP reply was not held"
        }
        # The callback replies before publishing. The hold must cover both.
        set b_seen [pending_bytes $b]
        r debug reply-blocking-resume aof
        assert_equal "" $b_seen
        assert_equal OK [$a read]
        assert_equal 7 [$b read]
        assert_equal [list message $channel fsl.bpop] [$b read]
        $a close
        $b close
    }
}

set bgmodule [file normalize tests/modules/blockonbackground.so]

start_server {tags {"modules durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes}} {
    r module load $bgmodule

    proc pending_bytes {rd} {
        set fd [$rd channel]
        fconfigure $fd -blocking 0
        set data [read $fd]
        fconfigure $fd -blocking 1
        return $data
    }

    test "VM_BlockClient reply callback reply waits for durability" {
        set b [valkey_deferring_client]
        $b block.block 0
        wait_for_blocked_clients_count 1
        r debug reply-blocking-pause aof
        set a [valkey_deferring_client]
        $a set pk v
        wait_for_condition 50 100 {
            [getInfoProperty [r info debug] reply_blocking_clients_waiting_ack] >= 1
        } else {
            r debug reply-blocking-resume aof
            fail "SET not held"
        }
        r block.release x
        after 200
        set b_seen [pending_bytes $b]
        r debug reply-blocking-resume aof
        assert_equal "" $b_seen
        assert_equal x [$b read]
        assert_equal OK [$a read]
        $a close
        $b close
    }

    test "VM_BlockClient timeout callback reply waits for durability" {
        set b [valkey_deferring_client]
        r debug reply-blocking-pause aof
        set a [valkey_deferring_client]
        $a set pk2 v
        wait_for_condition 50 100 {
            [getInfoProperty [r info debug] reply_blocking_clients_waiting_ack] >= 1
        } else {
            r debug reply-blocking-resume aof
            fail "SET not held"
        }
        $b block.block 100
        after 400
        set b_seen [pending_bytes $b]
        r debug reply-blocking-resume aof
        assert_equal "" $b_seen
        assert_equal {Timed out} [$b read]
        assert_equal OK [$a read]
        $a close
        $b close
    }
}
