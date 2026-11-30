# A primary whose offloaded AOF write is stuck past aof-offload-failover-timeout
# hands over to a replica that received every write.

start_cluster 3 3 {tags {logreqres:skip external:skip cluster durability} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes auto-aof-rewrite-percentage 0 cluster-node-timeout 60000}} {
    test "A primary with a stuck AOF write fails over to a replica that has the write" {
        set replica_idx -1
        for {set i 3} {$i < 6} {incr i} {
            if {[lindex [R $i role] 2] == [srv 0 port]} { set replica_idx $i }
        }
        assert {$replica_idx >= 0}
        # A key in a slot node 0 serves.
        set key ""
        for {set i 0} {$key eq ""} {incr i} {
            if {[R 0 cluster countkeysinslot [R 0 cluster keyslot k$i]] >= 0 &&
                [catch {R 0 get k$i} e] == 0} { set key k$i }
        }
        R 0 config set aof-offload-failover-timeout 1000
        # The next offloaded write on the primary takes 10s, like a hung disk.
        R 0 debug aof-flush-sleep 10000000
        set w [valkey_deferring_client 0]
        $w set $key not-acked
        # The replica takes over once the primary gives up on the write.
        wait_for_condition 200 50 {
            [s -$replica_idx role] eq {master}
        } else {
            fail "the replica did not take over"
        }
        verify_log_message 0 "*Perform auto failover to replica*" 0
        # The write was never acknowledged, but the replica got it.
        assert_equal not-acked [R $replica_idx get $key]
        assert_error {*I/O error*} {$w read}
        R 0 debug aof-flush-sleep 0
        # The old primary rejoins as a replica.
        wait_for_condition 200 50 {
            [s 0 role] eq {slave} && [s 0 master_link_status] eq {up}
        } else {
            fail "the old primary did not rejoin as a replica"
        }
        $w close
    }
}
