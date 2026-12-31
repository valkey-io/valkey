# A primary with bio-aof-offload-enabled yes and appendfsync always but
# appendonly no has reply blocking off, so its writes are not tracked. CONFIG
# SET appendonly yes turns it on and starts the initial rewrite
# (AOF_WAIT_REWRITE): until the rewrite completes nothing is durable. Writes
# are held (getAofDurableOffset() stays at the watermark), and a read of a key
# written before the enable must be held too: a kill -9 before the rewrite
# completes loses the value the client read.

start_server {tags {"repl durability external:skip"} overrides {appendonly no appendfsync always bio-aof-offload-enabled yes save ""}} {
    set node [srv 0 client]
    set node_pid [srv 0 pid]
    set dir [lindex [$node config get dir] 1]

    test "A read is not released before it is durable while the initial AOF rewrite after CONFIG SET appendonly yes runs" {
        $node debug populate 1000 rb:fill 100
        $node set rb:k seen-by-client
        # ~5 s for the 1001 keys of the initial rewrite.
        $node config set rdb-key-save-delay 5000
        $node config set appendonly yes
        set rewriting [getInfoProperty [$node info persistence] aof_rewrite_in_progress]
        set prev [getInfoProperty [$node info debug] reply_blocking_previous_acked_offset]
        assert_equal 1 $rewriting

        # A write is held because nothing is durable yet.
        set wr [valkey_deferring_client]
        $wr set rb:new v
        after 300
        set wfd [$wr channel]
        fconfigure $wfd -blocking 0
        set wgot [read $wfd]
        fconfigure $wfd -blocking 1

        # A read of a key written before the enable, on a fresh connection.
        set rd [valkey_deferring_client]
        $rd get rb:k
        set rfd [$rd channel]
        fconfigure $rfd -blocking 0
        set got ""
        for {set i 0} {$i < 50 && [string length $got] == 0} {incr i} {
            after 20
            append got [read $rfd]
        }
        fconfigure $rfd -blocking 1
        set rewriting_after [getInfoProperty [$node info persistence] aof_rewrite_in_progress]

        # Crash before the initial rewrite completes (kill its child too).
        set kids {}
        catch {set kids [exec pgrep -P $node_pid]}
        mark_sigkilled_server
        exec kill -9 $node_pid
        foreach k $kids { catch {exec kill -9 $k} }
        wait_for_condition 100 50 {
            ![process_is_alive $node_pid]
        } else {
            fail "the node did not die"
        }
        catch {$rd close}
        catch {$wr close}

        # Restart from the same directory with appendonly yes.
        start_server [list overrides [list dir $dir appendonly yes appendfsync always] keep_persistence true] {
            set exists_after [r exists rb:k]
            set dbsize_after [r dbsize]
        }

        assert_equal "" $wgot
        if {[string length $got] > 0} {
            fail "GET rb:k after CONFIG SET appendonly yes returned '[string map {"\r\n" "\\r\\n"} $got]' while aof_rewrite_in_progress=$rewriting_after and reply_blocking_previous_acked_offset=$prev (SET reply so far: '[string map {"\r\n" "\\r\\n"} $wgot]'); after kill -9 and restart from the same dir exists(rb:k)=$exists_after dbsize=$dbsize_after"
        }
    }
}
