# Turning reply blocking on with CONFIG SET on a replica (the normal rollout:
# every node of a shard) must not make it refuse commands. Only a primary
# demoted with writes that are not durable refuses them, until it resyncs.

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]
    $primary set k v

    start_server {overrides {appendonly yes appendfsync everysec bio-aof-offload-enabled yes}} {
        set replica [srv 0 client]
        $replica replicaof $primary_host $primary_port
        wait_for_condition 100 100 {
            [s 0 master_link_status] eq {up}
        } else {
            fail "replica did not sync"
        }
        wait_for_ofs_sync $primary $replica

        test "Replica serves reads after CONFIG SET appendfsync always" {
            assert_equal v [$replica get k]
            $replica config set appendfsync always
            assert_equal v [$replica get k]
            assert_equal PONG [$replica ping]
            $primary set k2 v2
            wait_for_ofs_sync $primary $replica
            assert_equal v2 [$replica get k2]
        }
    }
}

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]
    $primary set k v

    start_server {overrides {appendonly no appendfsync always bio-aof-offload-enabled yes}} {
        set replica [srv 0 client]
        $replica replicaof $primary_host $primary_port
        wait_for_condition 100 100 {
            [s 0 master_link_status] eq {up}
        } else {
            fail "replica did not sync"
        }
        wait_for_ofs_sync $primary $replica

        test "Replica serves reads after CONFIG SET appendonly yes" {
            $replica config set appendonly yes
            assert_equal v [$replica get k]
            waitForBgrewriteaof $replica
            assert_equal v [$replica get k]
            assert_equal PONG [$replica ping]
        }
    }
}
