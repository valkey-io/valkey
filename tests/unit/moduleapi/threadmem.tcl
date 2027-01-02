set testmodule [file normalize tests/modules/threadmem.so]

start_server {tags {"modules"}} {
    r module load $testmodule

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

    test {Unload the module - threadmem} {
        assert_equal {OK} [r module unload threadmem]
    }
}
