set testmodule [file normalize tests/modules/deferred_reply.so]

start_server {tags {"modules logreqres:skip"}} {
    r module load $testmodule

    test {Deferred reply with postponed array length during active deferred reply buffer} {
        r deferred_reply.arm

        set rd [valkey_deferring_client]
        # SET triggers NOTIFY_STRING.  The module callback blocks the client;
        # the reply callback builds a nested array using POSTPONED_LEN while
        # the deferred reply buffer is active.
        $rd set testkey testval

        wait_for_blocked_clients_count 1
        wait_for_blocked_clients_count 0

        set set_reply [$rd read]
        set cb_reply [$rd read]

        # Drain any extra data so we can report it on failure.
        $rd ping diag
        set extra {}
        set tok [$rd read]
        while {$tok ne "diag"} {
            lappend extra $tok
            set tok [$rd read]
        }

        if {$set_reply ne "OK" || $cb_reply ne "first {a b}" || $extra ne {}} {
            fail "Malformed deferred reply output: set_reply='$set_reply' cb_reply='$cb_reply' extra='$extra'"
        }

        $rd close
    }

    test {Tracking invalidation for a client blocked by a keyspace notification follows its reply} {
        set rd [valkey_deferring_client]
        test_defer {$rd close}
        $rd hello 3
        $rd read
        $rd client tracking on
        $rd read
        $rd get trackedkey
        $rd read
        test_defer {r del trackedkey}

        # The module blocks the client from the SET's keyspace notification, so the
        # SET's reply and its own invalidation wait in the deferred reply buffer.
        r deferred_reply.arm
        $rd set trackedkey v
        wait_for_blocked_clients_count 1
        wait_for_blocked_clients_count 0
        assert_equal {OK} [$rd read]
        assert_equal {invalidate trackedkey} [$rd read]
        assert_equal {first {a b}} [$rd read]
    }

    test {Push deferred while the deferred reply buffer is empty is counted in the client's output} {
        set rd [valkey_deferring_client]
        test_defer {$rd close}
        $rd hello 3
        $rd read
        $rd client id
        set id [$rd read]
        $rd subscribe keymissch
        $rd read

        # The module publishes from GETDEL's key miss notification, before GETDEL
        # adds its reply, so the push is charged to the empty deferred reply buffer.
        r deferred_reply.publish_keymiss keymissch
        $rd getdel nosuchkey
        assert_equal {} [$rd read]
        assert_equal {message keymissch nosuchkey} [$rd read]
        assert_match {* omem=0 *} [r client list id $id]
    }

    test "Unload the module - deferred_reply" {
        assert_equal {OK} [r module unload deferred_reply]
    }
}
