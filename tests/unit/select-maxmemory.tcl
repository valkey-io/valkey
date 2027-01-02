start_server {tags {"maxmemory external:skip"}} {
    test {SELECT of a new database is refused when it would exceed maxmemory} {
        r config set maxmemory-policy noeviction
        test_defer {
            r config set maxmemory 0
            r config set maxmemory-policy noeviction
            r select 0
            r flushall
        }
        r select 0
        r config set maxmemory 1
        assert_equal [r select 0] {OK}
        assert_error {*OOM*} {r select 1}
        r config set maxmemory 0
        assert_equal [r select 1] {OK}
        r select 0
    } {*} {needs:config-maxmemory}

    test {MOVE and COPY DB refuse to create a database that would exceed maxmemory} {
        r config set maxmemory-policy noeviction
        test_defer {
            r config set maxmemory 0
            r config set maxmemory-policy noeviction
            r select 0
            r flushall
        }
        r select 0
        r set srckey value
        r config set maxmemory 1
        assert_error {*OOM*} {r move srckey 2}
        assert_equal [r get srckey] {value}
        assert_error {*OOM*} {r copy srckey dstkey DB 3}
        assert_equal [r exists dstkey] 0
        r config set maxmemory 0
        assert_equal [r move srckey 2] 1
    } {*} {needs:config-maxmemory}

    test {SWAPDB refuses to create databases that would exceed maxmemory} {
        r config set maxmemory-policy noeviction
        test_defer {
            r config set maxmemory 0
            r config set maxmemory-policy noeviction
            r select 0
        }
        r select 0
        r config set maxmemory 1
        assert_error {*OOM*} {r swapdb 4 5}
        r config set maxmemory 0
        assert_equal [r swapdb 4 5] {OK}
    } {*} {needs:config-maxmemory}
}
