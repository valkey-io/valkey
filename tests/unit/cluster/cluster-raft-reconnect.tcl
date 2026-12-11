# Test that outbound reconnect backoff to a dead peer grows and caps.

tags {external:skip cluster singledb} {

# Millisecond gaps between consecutive failed-connect log lines for a peer.
proc reconnect_failure_deltas {srv_idx node_id from_line} {
    set stdout [srv $srv_idx stdout]
    set content [exec tail -n +[expr {$from_line + 1}] $stdout]
    set times {}
    foreach line [split $content "\n"] {
        if {([string match "*Connection with Node $node_id*" $line] ||
             [string match "*Unable to connect to Cluster Node*" $line]) &&
            [regexp {(\d\d):(\d\d):(\d\d)\.(\d\d\d)} $line -> h m s ms]} {
            # scan as decimal: expr reads a leading zero as octal otherwise.
            scan "$h $m $s $ms" {%d %d %d %d} h m s ms
            lappend times [expr {(($h * 60 + $m) * 60 + $s) * 1000 + $ms}]
        }
    }
    set deltas {}
    for {set i 0} {$i < [llength $times] - 1} {incr i} {
        lappend deltas [expr {[lindex $times [expr {$i + 1}]] - [lindex $times $i]}]
    }
    return $deltas
}

start_multiple_servers 3 {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
    test "Raft: outbound reconnect backoff grows and caps while a peer stays down, then resets on recovery" {
        set r0 [srv 0 client]
        set r2 [srv -2 client]

        $r0 CLUSTER MEET [srv -1 host] [srv -1 port]
        $r0 CLUSTER MEET [srv -2 host] [srv -2 port]
        wait_for_raft_cluster_size 3

        set node2_id [$r2 CLUSTER MYID]
        set from_line [count_log_lines 0]

        exec kill -9 [srv -2 pid]

        wait_for_condition 50 100 {
            [llength [reconnect_failure_deltas 0 $node2_id $from_line]] >= 5
        } else {
            fail "not enough reconnect attempts were logged while the peer was down"
        }
        after 2000
        set deltas [reconnect_failure_deltas 0 $node2_id $from_line]

        assert {[lindex $deltas 0] < 500}
        assert {[lindex $deltas end] > 700}
        foreach d $deltas {
            assert {$d < 2500}
        }

        set established [CI 0 total_cluster_links_established_outbound]
        restart_server -2 true false
        wait_for_condition 100 50 {
            [CI 0 total_cluster_links_established_outbound] > $established
        } else {
            fail "node 0 did not reconnect to the restarted peer"
        }
        wait_for_raft_cluster_size 3

        # A fresh disconnect must back off from the default again.
        set from_line2 [count_log_lines 0]
        exec kill -9 [srv -2 pid]
        wait_for_condition 50 100 {
            [llength [reconnect_failure_deltas 0 $node2_id $from_line2]] >= 1
        } else {
            fail "no reconnect attempt was logged after the peer came back and died again"
        }
        set deltas2 [reconnect_failure_deltas 0 $node2_id $from_line2]
        assert {[lindex $deltas2 0] < 500}

        restart_server -2 true false
        wait_for_raft_cluster_size 3
    }
}

}
