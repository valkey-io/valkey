# a transaction that turns bio-aof-offload-enabled on mid-EXEC.
#
# Stock Valkey with appendonly yes + appendfsync always writes and fsyncs the
# AOF synchronously in beforeSleep() before any reply is written, so a client
# never sees +OK for a write that is not on disk.
#
# Here the EXEC starts with bio_aof_offload_enabled = 0 (src/server.c:5134), so
# beginCommandReplyBlocking() records no position and finalize never runs. The
# CONFIG SET inside the EXEC turns the feature on (src/config.c:2902,
# src/reply_blocking.c:1164). In the next beforeSleep the AOF flush is offloaded
# to the bio thread (src/aof.c:1435) and the EXEC reply is sent at once, before
# the SET is written or fsynced.
#
# DEBUG aof-flush-sleep makes the offloaded write take 3 s
# (src/bio.c:278, 294), the same lever the PR's own tests use to keep a write
# in flight, so the window is wide enough to observe deterministically.

proc dwl4_in_aof {needle} {
    set dir [file join [lindex [r config get dir] 1] [lindex [r config get appenddirname] 1]]
    set found 0
    foreach f [glob -nocomplain -directory $dir *.incr.aof] {
        set fh [open $f r]
        fconfigure $fh -translation binary
        if {[string first $needle [read $fh]] != -1} { set found 1 }
        close $fh
    }
    return $found
}

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled no}} {
    test "Control: stock appendfsync always replies only after the write is in the AOF" {
        wait_for_condition 100 50 {
            [s aof_rewrite_in_progress] == 0 && [s aof_enabled] == 1
        } else {
            fail "AOF not ready"
        }
        r debug aof-flush-sleep 1000000
        r multi
        r set dwl4:ctl dwl4-control-value
        set t0 [clock milliseconds]
        set res [r exec]
        set elapsed [expr {[clock milliseconds] - $t0}]
        r debug aof-flush-sleep 0
        set found [dwl4_in_aof dwl4-control-value]
        assert_equal {OK} $res
        assert_equal 1 $found
    }

    test "EXEC that enables bio-aof-offload does not reply before its write is in the AOF" {
        wait_for_condition 100 50 {
            [s aof_rewrite_in_progress] == 0 && [s aof_enabled] == 1
        } else {
            fail "AOF not ready"
        }
        assert_equal {no} [lindex [r config get bio-aof-offload-enabled] 1]
        # The next AOF write takes 3s (both the stock and the offloaded path).
        r debug aof-flush-sleep 3000000

        r multi
        r set dwl4:k dwl4-acked-value
        r config set bio-aof-offload-enabled yes
        set t0 [clock milliseconds]
        set res [r exec]
        set elapsed [expr {[clock milliseconds] - $t0}]
        assert_equal {OK OK} $res

        # The client has the +OK for the SET. Is the SET in the AOF file?
        set dir [file join [lindex [r config get dir] 1] [lindex [r config get appenddirname] 1]]
        set found 0
        foreach f [glob -nocomplain -directory $dir *.incr.aof] {
            set fh [open $f r]
            fconfigure $fh -translation binary
            if {[string first dwl4-acked-value [read $fh]] != -1} { set found 1 }
            close $fh
        }

        # Let the in-flight offloaded write finish before the server is torn down.
        r debug aof-flush-sleep 0
        wait_for_condition 100 100 {
            [s aof_last_write_status] eq {ok}
        } else {
            fail "AOF write did not complete"
        }
        after 3500
        set found_later 0
        foreach f [glob -nocomplain -directory $dir *.incr.aof] {
            set fh [open $f r]
            fconfigure $fh -translation binary
            if {[string first dwl4-acked-value [read $fh]] != -1} { set found_later 1 }
            close $fh
        }

        # Intended behavior: the acknowledged write is on disk when the reply arrives.
        assert_equal 1 $found
    }
}
