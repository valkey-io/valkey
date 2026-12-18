# Cluster integration test for aof-replication-alignment unified:
# Verifies that a restarted cluster replica does not falsely enable unified
# mode before clusterCron() sets primary_host, does not schedule a BGREWRITEAOF,
# and reconnects to its primary via PSYNC.

proc manifest_has_repl_aligned {dir} {
    set mpath [file join $dir appendonlydir appendonly.aof.manifest]
    set fp [open $mpath r]
    set data [read $fp]
    close $fp
    return [expr {[string first "repl-aligned 1" $data] != -1}]
}

start_cluster 1 1 {tags {external:skip cluster} overrides {appendonly yes appendfsync always aof-replication-alignment unified repl-ping-replica-period 3600}} {
    test "Cluster replica with aof-replication-alignment unified restarts without rewrite and PSYNCs" {
        set primary [srv 0 client]
        set replica [srv -1 client]
        set primary_dir [lindex [$primary config get dir] 1]
        set replica_dir [lindex [$replica config get dir] 1]

        $primary set ck1 cv1
        wait_for_ofs_sync $primary $replica

        # Primary uses repl-aligned 1; replica does not.
        assert_equal 1 [manifest_has_repl_aligned $primary_dir]
        assert_equal 0 [manifest_has_repl_aligned $replica_dir]

        set full_before [status $primary sync_full]
        set partial_before [status $primary sync_partial_ok]

        # Restart the cluster replica keeping persistence.
        restart_server -1 true false
        set replica [srv -1 client]
        wait_for_condition 100 100 {
            [status $replica master_link_status] eq "up"
        } else {
            fail "Cluster replica did not reconnect after restart"
        }

        # Wait across cron ticks: replica must not have enabled unified mode or scheduled a rewrite.
        after 300
        assert_equal 0 [manifest_has_repl_aligned $replica_dir]
        assert_equal 0 [status $replica aof_rewrites]
        assert_equal 0 [status $replica aof_rewrite_scheduled]
        assert_equal 0 [status $replica aof_rewrite_in_progress]
        assert_equal $full_before [status $primary sync_full]
        assert_equal [expr {$partial_before + 1}] [status $primary sync_partial_ok]

        $primary set ck2 cv2
        wait_for_ofs_sync $primary $replica
        $replica readonly
        assert_equal cv1 [$replica get ck1]
        assert_equal cv2 [$replica get ck2]
    }
}
