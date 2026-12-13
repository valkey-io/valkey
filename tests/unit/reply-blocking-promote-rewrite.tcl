# A replica with reply blocking enabled restarts its AOF after a full sync
# through the initial rewrite (aof-use-rdb-preamble no, so the received RDB is
# not adopted as the AOF base): it is in AOF_WAIT_REWRITE and its fsyncs go to
# a temp INCR file that no manifest references. Promoted before that rewrite
# completes, it must not serve reads of the synced dataset: a crash before the
# rewrite completes restarts it from the old manifest.

start_server {tags {"repl durability external:skip"}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]
    $primary debug populate 1000 rb:fill 100
    $primary set rb:k seen-by-client

    start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes repl-diskless-load disabled aof-use-rdb-preamble no}} {
        set node [srv 0 client]

        test "Reads after a promotion during the initial AOF rewrite wait for the rewrite" {
            # About 5 s for the 1001 keys of the post-sync rewrite.
            $node config set rdb-key-save-delay 5000
            $node replicaof $primary_host $primary_port
            wait_for_sync $node 100 100
            assert_equal 1 [getInfoProperty [$node info persistence] aof_rewrite_in_progress]

            $node replicaof no one
            assert_equal master [getInfoProperty [$node info replication] role]
            assert_equal 1 [getInfoProperty [$node info persistence] aof_rewrite_in_progress]

            set rd [valkey_deferring_client]
            $rd get rb:k
            set fd [$rd channel]
            fconfigure $fd -blocking 0
            after 300
            set early [read $fd]
            fconfigure $fd -blocking 1
            assert_equal 1 [getInfoProperty [$node info persistence] aof_rewrite_in_progress]
            assert_equal "" $early

            # Released once the rewrite has made the dataset durable.
            $node config set rdb-key-save-delay 0
            assert_equal seen-by-client [$rd read]
            assert_equal 0 [getInfoProperty [$node info persistence] aof_rewrite_in_progress]
            $rd close
        }
    }
}
