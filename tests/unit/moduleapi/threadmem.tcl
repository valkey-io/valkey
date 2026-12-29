set testmodule [file normalize tests/modules/threadmem.so]

start_server {tags {"modules"}} {
    r module load $testmodule

    # Run the commands returned by 'script' in one event loop iteration and return
    # their replies. They are sent in one write, but the server may still read them
    # in parts. In that case, evaluate the script and try again.
    proc run_batch {rd script} {
        for {set i 0} {$i < 50} {incr i} {
            set cmds [concat {{info stats}} [uplevel 1 $script] {{info stats}}]
            set buf ""
            foreach cmd $cmds {
                append buf [format_command {*}$cmd]
            }
            $rd write $buf
            $rd flush
            set replies {}
            foreach cmd $cmds {
                lappend replies [$rd read]
            }
            if {[getInfoProperty [lindex $replies 0] eventloop_cycles] ==
                [getInfoProperty [lindex $replies end] eventloop_cycles]} {
                return [lrange $replies 1 end-1]
            }
        }
        fail "The commands didn't run in one event loop iteration"
    }

    test {maxmemory includes memory allocated by module threads} {
        test_defer {r del k}
        test_defer {r threadmem.free}
        with_config maxmemory [expr {[s used_memory] + 10*1024*1024}] {
            assert_equal OK [r set k v]
            assert_equal OK [r threadmem.alloc [expr {20*1024*1024}]]
            assert_error {OOM *} {r set k v}
            assert_equal OK [r threadmem.free]
            assert_equal OK [r set k v]
        }
    } {} {needs:config-maxmemory}

    test {Memory freed by module threads is available to the next command} {
        set rd [valkey_deferring_client]
        test_defer [list $rd close]
        test_defer {r del k}
        test_defer {r threadmem.free}
        with_config maxmemory [expr {[s used_memory] + 10*1024*1024}] {
            assert_equal {OK OK} [run_batch $rd {
                r threadmem.alloc [expr {20*1024*1024}]
                assert_error {OOM *} {r set k v}
                list {threadmem.free} {set k v}
            }]
        }
    } {} {needs:config-maxmemory}

    test {Peak memory includes memory allocated by module threads} {
        set rd [valkey_deferring_client]
        test_defer [list $rd close]
        test_defer {r threadmem.free}
        set stats [lindex [run_batch $rd {
            r threadmem.free
            set size [expr {[s used_memory_peak] + 20*1024*1024}]
            list [list threadmem.alloc $size] {memory stats}
        }] 1]
        assert_morethan_equal [dict get $stats peak.allocated] [dict get $stats total.allocated]
        assert_equal OK [r threadmem.free]
        assert_morethan [s used_memory_peak] $size
    }

    test {Peak memory includes memory allocated by module threads before sleep} {
        set rd [valkey_deferring_client]
        test_defer [list $rd close]
        test_defer {r del l}
        test_defer {r threadmem.free}
        set size [expr {[s used_memory_peak] + 20*1024*1024}]
        # The command after BLPOP is executed in beforeSleep(), after the peak is updated there.
        $rd write [format_command blpop l 0][format_command threadmem.alloc $size]
        $rd flush
        wait_for_blocked_client
        r rpush l x
        assert_equal {l x} [$rd read]
        assert_equal OK [$rd read]
        assert_equal OK [r threadmem.free]
        assert_morethan [s used_memory_peak] $size
    }

    test {Unload the module - threadmem} {
        assert_equal {OK} [r module unload threadmem]
    }
}
