set testmodule [file normalize tests/modules/publish.so]

start_server {tags {"modules"}} {
    r module load $testmodule

    test {PUBLISH and SPUBLISH via a module} {
        set rd1 [valkey_deferring_client]
        set rd2 [valkey_deferring_client]

        assert_equal {1} [ssubscribe $rd1 {chan1}]
        assert_equal {1} [subscribe $rd2 {chan1}]
        assert_equal 1 [r publish.shard chan1 hello]
        assert_equal 1 [r publish.classic chan1 world]
        assert_equal {smessage chan1 hello} [$rd1 read]
        assert_equal {message chan1 world} [$rd2 read]
        $rd1 close
        $rd2 close
    }

    test {module publish to self with multi message} {
        r hello 3
        r subscribe foo

        # published message comes after the response of the command that issued it.
        assert_equal [r publish.classic_multi foo bar vaz] {1 1}
        assert_equal [r read] {message foo bar}
        assert_equal [r read] {message foo vaz}

        r unsubscribe foo
        r hello 2
        set _ ""
    } {} {resp3}

    test {Module publish to self from an allow-busy command during a busy script} {
        set rd [valkey_deferring_client]
        test_defer {$rd close}
        set rd_script [valkey_deferring_client]
        test_defer {$rd_script close}
        $rd hello 3
        $rd read
        $rd subscribe foo
        $rd read
        test_config_set r busy-reply-threshold 10

        $rd_script eval {while true do end} 0
        test_defer {catch {r script kill}}
        wait_for_condition 50 100 {
            [catch {r ping} e] == 1
        } else {
            fail "Can't wait for script to start running"
        }

        # The push follows the reply, as it does outside a busy script.
        $rd publish.busy foo hello
        assert_equal 1 [$rd read]
        assert_equal {message foo hello} [$rd read]
        r script kill
        assert_error {*killed*} {$rd_script read}
        $rd_script ping
        assert_equal {PONG} [$rd_script read]
    }

    test {Module publish to self from an allow-busy array reply during a busy script} {
        set rd [valkey_deferring_client]
        test_defer {$rd close}
        set rd_script [valkey_deferring_client]
        test_defer {$rd_script close}
        $rd hello 3
        $rd read
        $rd subscribe foo
        $rd read
        test_config_set r busy-reply-threshold 10

        $rd_script eval {while true do end} 0
        test_defer {catch {r script kill}}
        wait_for_condition 50 100 {
            [catch {r ping} e] == 1
        } else {
            fail "Can't wait for script to start running"
        }

        # The pushes follow the array reply, as they do outside a busy script.
        $rd publish.busy_multi foo bar vaz
        assert_equal {1 1} [$rd read]
        r script kill
        assert_error {*killed*} {$rd_script read}
        $rd_script ping
        assert_equal {PONG} [$rd_script read]
        assert_equal {message foo bar} [$rd read]
        assert_equal {message foo vaz} [$rd read]
    }

    test {Module publish from an allow-busy command to a busy script's caller follows its EXEC reply} {
        set rd [valkey_deferring_client]
        test_defer {$rd close}
        $rd hello 3
        $rd read
        $rd subscribe foo
        $rd read
        test_config_set r busy-reply-threshold 10

        $rd multi
        $rd read
        $rd ping
        $rd read
        $rd eval {while true do end} 0
        $rd read
        $rd exec
        test_defer {catch {r script kill}}
        wait_for_condition 50 100 {
            [catch {r ping} e] == 1
        } else {
            fail "Can't wait for script to start running"
        }

        assert_equal 1 [r publish.busy foo hello]
        r script kill
        assert_error {*killed*} {$rd read}
        assert_equal {message foo hello} [$rd read]
    }
}
