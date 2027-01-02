# Check that replica keys and keys to slots map are right after failing to diskless load using SWAPDB.

start_cluster 1 1 {tags {external:skip cluster}} {

test "Cluster should start ok" {
    wait_for_cluster_state ok
}

test "Cluster is writable" {
    cluster_write_test [srv 0 port]
}

test "Main db not affected when fail to diskless load" {
    set master [srv 0 "client"]
    set replica [srv -1 "client"]
    set master_id 0
    set replica_id -1

    $replica READONLY
    $replica config set repl-diskless-load swapdb
    $replica config set appendonly no
    $replica config set save ""
    $replica config rewrite
    $master config set repl-backlog-size 1024
    $master config set repl-diskless-sync yes
    $master config set repl-diskless-sync-delay 0
    $master config set rdb-key-save-delay 10000
    $master config set rdbcompression no
    $master config set appendonly no
    $master config set save ""

    # Write a key that belongs to slot 0
    set slot0_key "06S"
    $master set $slot0_key 1
    wait_for_ofs_sync $master $replica
    assert_equal {1} [$replica get $slot0_key]
    assert_equal $slot0_key [$replica CLUSTER GETKEYSINSLOT 0 1]

    # Save an RDB and kill the replica
    $replica save
    pause_process [srv $replica_id pid]

    # Delete the key from master
    $master del $slot0_key

    # Replica must full sync with master when start because replication
    # backlog size is very small, and dumping rdb will cost several seconds.
    set num 10000
    set value [string repeat A 1024]
    set rd [valkey_deferring_client valkey $master_id]
    $rd client reply off
    for {set j 0} {$j < $num} {incr j} {
        $rd set $j $value
        if {$j % 1000 == 0} {$rd flush}
    }
    $rd client reply on
    assert_equal OK [$rd read]

    # Start the replica again
    resume_process [srv $replica_id pid]
    restart_server $replica_id true false
    set replica [srv -1 "client"]
    $replica READONLY

    # Start full sync, wait till after db started loading in background
    wait_for_condition 500 10 {
        [s $replica_id async_loading] eq 1
    } else {
        fail "Fail to full sync"
    }

    # Kill master, abort full sync
    pause_process [srv $master_id pid]

    # Start full sync, wait till the replica detects the disconnection
    wait_for_condition 500 10 {
        [s $replica_id async_loading] eq 0
    } else {
        fail "Fail to stop the full sync"
    }

    # Since we paused the primary node earlier, the replica may enter
    # cluster down due to primary node pfail. Here set allow read to
    # prevent subsequent read errors.
    $replica config set cluster-allow-reads-when-down yes

    # Replica keys and keys to slots map still both are right
    assert_equal {1} [$replica get $slot0_key]
    assert_equal $slot0_key [$replica CLUSTER GETKEYSINSLOT 0 1]

    resume_process [srv $master_id pid]
}

} ;# start_cluster

# Start a full sync with the same replication ID, so that replica R 1
# async loads it, and wait until the load is in progress.
proc start_async_loading {} {
    R 1 config set repl-diskless-load swapdb
    R 1 config set dual-channel-replication-enabled no
    R 1 config set loading-process-events-interval-bytes 1024
    # Keep the load in progress long enough for the test's assertions to run
    # while async_loading is still 1; finish_async_loading resets this to 0.
    R 1 config set key-load-delay 10000
    R 0 config set repl-diskless-sync yes
    R 0 config set repl-diskless-sync-delay 0
    R 0 config set rdbcompression no
    R 0 debug populate 2000 key 1000
    wait_for_ofs_sync [Rn 0] [Rn 1]

    R 0 multi
    R 0 client kill type replica
    R 0 config set repl-backlog-size 16384
    for {set j 0} {$j < 10} {incr j} {
        R 0 set "{big}$j" [string repeat A 16384]
    }
    R 0 exec

    wait_for_condition [expr {$::valgrind ? 500 : 100}] 100 {
        [s -1 async_loading] eq 1
    } else {
        fail "Replica didn't get into async_loading mode"
    }
}

proc finish_async_loading {} {
    R 1 config set key-load-delay 0
    wait_for_condition [expr {$::valgrind ? 500 : 100}] 100 {
        [s -1 async_loading] eq 0
    } else {
        fail "Replica didn't finish async loading"
    }
}

start_cluster 1 1 {tags {external:skip cluster}} {
    test "CLUSTER RESET is refused during async loading" {
        start_async_loading
        assert_error {*LOADING*} {R 1 cluster reset soft}
        finish_async_loading
        assert_equal PONG [R 1 ping]
    }
}

start_cluster 1 1 {tags {external:skip cluster}} {
    test "Replica survives its replication link being closed during async loading" {
        start_async_loading
        # Scripts skip the NO_ASYNC_LOADING check, so this takeover closes
        # the connection the load is reading from.
        R 1 eval {return server.call('cluster', 'failover', 'takeover')} 0
        finish_async_loading
        # The takeover must have landed mid-load for this test to mean anything.
        verify_log_message -1 "*Failed trying to load the PRIMARY synchronization DB*" 0
        assert_equal PONG [R 1 ping]
    }
}
