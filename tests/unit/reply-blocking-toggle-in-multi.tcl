# A FLUSHALL inside MULTI/EXEC is only stamped at the end of the EXEC
# (all_dbs_dirty_in_current_cmd, src/uncommitted_keys.c:169-186, 347-353).
# A CONFIG SET appendfsync everysec queued after it in the same transaction
# disables reply blocking, and replyBlockingReset() -> replyBlockingClearDatasetState()
# -> clearAllUncommittedKeys() resets all_dbs_dirty_in_current_cmd to false
# (src/reply_blocking.c:1177-1185, 1064-1068, src/uncommitted_keys.c:281).
# The following CONFIG SET appendfsync always re-enables the feature. The
# FLUSHALL (still unpropagated, so not covered by syncAofBeforeRelease()) must
# still hold a read of a flushed key from another client until the FLUSHALL is
# durable.
#
# DEBUG reply-blocking-pause aof freezes the durable offset before the
# transaction, standing in for the offloaded write+fsync of the EXEC that has
# not completed yet.

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes}} {
    proc rb_waiting_ack {} {
        getInfoProperty [r info debug] reply_blocking_clients_waiting_ack
    }

    proc rb_resume {} {
        r DEBUG reply-blocking-resume aof
        wait_for_condition 100 20 {
            [r ping] eq {PONG} && [rb_waiting_ack] == 0 &&
            [getInfoProperty [r info debug] reply_blocking_uncommitted_keys] == 0
        } else {
            fail "held replies or uncommitted keys were not released"
        }
    }

    proc rb_prepare {body} {
        rb_resume
        r flushall
        uplevel 1 $body
        rb_resume
        r DEBUG reply-blocking-pause aof
    }

    proc rb_client {} {
        return [valkey_deferring_client]
    }

    proc rb_raw_reply {rd {timeout_ms 2000}} {
        set fd [$rd channel]
        fconfigure $fd -blocking 0
        set data ""
        set deadline [expr {[clock milliseconds] + $timeout_ms}]
        while {[clock milliseconds] < $deadline} {
            append data [read $fd]
            if {[string match "*\r\n" $data]} break
            after 10
        }
        fconfigure $fd -blocking 1
        return [string map [list "_\r\n" "\$-1\r\n"] $data]
    }

    proc rb_queue {rd args} {
        $rd multi
        assert_equal OK [$rd read]
        foreach cmd $args {
            $rd {*}$cmd
            assert_equal QUEUED [$rd read]
        }
        $rd exec
    }

    test "Control: FLUSHALL inside MULTI holds a later read of a flushed key" {
        rb_prepare {
            r set x 1
        }
        set rd [rb_client]
        rb_queue $rd {flushall}
        wait_for_condition 50 20 {[rb_waiting_ack] >= 1} else { fail "EXEC not held" }
        set rx [rb_client]
        $rx get x
        wait_for_condition 50 20 {[rb_waiting_ack] >= 2} else {
            fail "GET x not held: [rb_raw_reply $rx 100]"
        }
        assert_equal "" [rb_raw_reply $rx 50]
        rb_resume
        assert_equal "\$-1\r\n" [rb_raw_reply $rx]
        $rd close
        $rx close
    }

    test "FLUSHALL then appendfsync off/on inside MULTI must still hold reads of flushed keys" {
        rb_prepare {
            r set x 1
        }
        set durable_before [getInfoProperty [r info debug] reply_blocking_previous_acked_offset]
        set rd [rb_client]
        rb_queue $rd {flushall} {config set appendfsync everysec} {config set appendfsync always}
        # The transaction has run once a plain command from r is served.
        assert_equal PONG [r ping]
        set exec_reply [rb_raw_reply $rd 300]

        # Another client reads a key the (not yet durable) FLUSHALL deleted.
        set rx [rb_client]
        $rx get x
        set early [rb_raw_reply $rx 300]
        # Expected: the read is held until the FLUSHALL is durable (no bytes yet).
        assert_equal "" $early

        rb_resume
        $rd close
        $rx close
    }

    rb_resume
}
