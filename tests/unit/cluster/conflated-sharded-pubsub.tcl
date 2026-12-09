start_cluster 1 0 {tags {external:skip cluster}} {
    set primary [Rn 0]

    test "conflated shard subscriptions are untracked when their slot is deleted" {
        $primary config set conflated-pubsub-interval-ms 60000
        set channel "conflated-slot-cleanup"
        set slot [$primary cluster keyslot $channel]
        set rd [valkey_deferring_client 0]
        $rd CSSUBSCRIBE $channel
        assert_equal [list ssubscribe $channel 1] [$rd read]

        # Slot deletion removes the subscription without visiting the
        # unsubscribe-all path. Closing the client used to trip the assertion
        # that requires the conflated-client index to be empty.
        assert_equal OK [$primary cluster delslots $slot]
        assert_equal [list sunsubscribe $channel 0] [$rd read]
        $rd close
        assert_equal PONG [$primary ping]

        assert_equal OK [$primary cluster addslots $slot]
        $primary config set conflated-pubsub-interval-ms 0
    }
}
