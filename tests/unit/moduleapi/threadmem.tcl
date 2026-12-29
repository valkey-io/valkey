set testmodule [file normalize tests/modules/threadmem.so]

start_server {tags {"modules"}} {
    r module load $testmodule

    # Send all commands in one write, so that they are executed in the same
    # event loop iteration. Returns the replies.
    proc run_batch {rd args} {
        set buf ""
        foreach cmd $args {
            append buf [format_command {*}$cmd]
        }
        $rd write $buf
        $rd flush
        set replies {}
        foreach cmd $args {
            lappend replies [$rd read]
        }
        return $replies
    }

    test {maxmemory includes memory allocated by module threads} {
        with_config maxmemory [expr {[s used_memory] + 10*1024*1024}] {
            assert_equal OK [r set k v]
            assert_equal OK [r threadmem.alloc [expr {20*1024*1024}]]
            assert_error {OOM *} {r set k v}
            assert_equal OK [r threadmem.free]
            assert_equal OK [r set k v]
        }
    }

    test {Memory freed by module threads is available to the next command} {
        set rd [valkey_deferring_client]
        assert_equal OK [r threadmem.alloc [expr {20*1024*1024}]]
        with_config maxmemory [expr {[s used_memory] - 10*1024*1024}] {
            assert_error {OOM *} {r set k v}
            assert_equal {OK OK} [run_batch $rd {threadmem.free} {set k v}]
        }
        $rd close
    }

    test {Peak memory includes memory allocated by module threads} {
        set rd [valkey_deferring_client]
        set size [expr {[s used_memory_peak] + 20*1024*1024}]
        set stats [lindex [run_batch $rd [list threadmem.alloc $size] {memory stats}] 1]
        assert_morethan_equal [dict get $stats peak.allocated] [dict get $stats total.allocated]
        assert_equal OK [r threadmem.free]
        assert_morethan [s used_memory_peak] $size
        $rd close
    }

    test {Unload the module - threadmem} {
        assert_equal {OK} [r module unload threadmem]
    }
}
