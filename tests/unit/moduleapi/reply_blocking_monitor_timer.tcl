# MONITOR output is held behind the same durability boundary as replies
# (PR description). A write that a module runs through VM_Call from a timer,
# outside any client command, must not show up on a MONITOR client before it is
# durable, the same way a GET of the key it wrote is held.

set rbwmodule [file normalize tests/modules/reply_blocking_writes.so]

start_server {tags {"modules durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes}} {
    r module load $rbwmodule

    # Drain whatever the deferring client $rd has received for $ms milliseconds.
    proc rbmon_drain {rd ms} {
        set fd [$rd channel]
        fconfigure $fd -blocking 0 -translation binary
        set seen ""
        set deadline [expr {[clock milliseconds] + $ms}]
        while {[clock milliseconds] < $deadline} {
            append seen [read $fd]
            after 5
        }
        fconfigure $fd -blocking 1 -translation auto
        return $seen
    }

    test "Control: MONITOR line of a client SET is held until durable" {
        set mon [valkey_deferring_client]
        $mon monitor
        assert_equal OK [$mon read]
        r debug reply-blocking-pause aof
        set w [valkey_deferring_client]
        $w set rbmon:client c1
        wait_for_condition 50 100 {
            [getInfoProperty [r info debug] reply_blocking_clients_waiting_ack] >= 1
        } else {
            r debug reply-blocking-resume aof
            fail "client SET was not held"
        }
        set seen [rbmon_drain $mon 300]
        set waiting [getInfoProperty [r info debug] reply_blocking_clients_waiting_ack]
        r debug reply-blocking-resume aof
        assert_equal OK [$w read]
        $w close
        $mon close
        if {[string first {"set" "rbmon:client"} $seen] != -1} {
            fail "MONITOR got the client SET before it was durable (waiting_ack:$waiting): $seen"
        }
    }

    test "MONITOR line of a VM_Call SET from a module timer is held until durable" {
        set mon [valkey_deferring_client]
        $mon monitor
        assert_equal OK [$mon read]
        r del rbmon:timer
        r debug reply-blocking-pause aof
        r rbw.timerset rbmon:timer t1
        wait_for_condition 50 100 {
            [catch {r debug object rbmon:timer}] == 0
        } else {
            r debug reply-blocking-resume aof
            fail "timer did not fire"
        }
        set waiting_before_get [getInfoProperty [r info debug] reply_blocking_clients_waiting_ack]
        # The timer's write is not durable yet: a GET of the key is held.
        set rd [valkey_deferring_client]
        $rd get rbmon:timer
        set get_early [rbmon_drain $rd 300]
        set seen [rbmon_drain $mon 300]
        set waiting [getInfoProperty [r info debug] reply_blocking_clients_waiting_ack]
        r debug reply-blocking-resume aof
        r ping
        set get_late [rbmon_drain $rd 500]
        $rd close
        $mon close
        assert_equal "" $get_early
        assert_equal "\$2\r\nt1\r\n" $get_late
        if {[string first {"SET" "rbmon:timer"} $seen] != -1} {
            fail "MONITOR got the timer's SET before it was durable while the GET of the key was still held (reply_blocking_clients_waiting_ack:$waiting): $seen"
        }
    }
}
