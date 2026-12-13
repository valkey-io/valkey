foreach ack_order {before after} {
    start_server {tags {repl external:skip tls:skip} overrides {save {} appendonly yes forkless-policy require-fork repl-diskless-sync yes repl-diskless-sync-delay 0}} {
        test "Diskless replication starts with one ACK $ack_order RDB save completion" {
            set peer [socket [srv 0 host] [srv 0 port]]
            test_defer [list close $peer]
            fconfigure $peer -translation binary -buffering none
            puts -nonewline $peer "REPLCONF capa eof\r\n"
            assert_equal +OK [string trim [gets $peer]]
            # valkey-cli --replica uses ACK 0 even at a nonzero snapshot offset.
            if {$ack_order eq "after"} {
                r set in-snapshot original
                assert {[s master_repl_offset] > 0}
            }
            set offset [s master_repl_offset]
            set ack "REPLCONF ACK 0\r\n"
            set request "PSYNC ? -1\r\n"
            # In the same read as PSYNC, the ACK runs before the main thread
            # can drain the child's RDB pipe and finish the save.
            if {$ack_order eq "before"} {
                r debug pause-cron 1
                test_defer_fail {r debug pause-cron 0}
                append request $ack
            }
            puts -nonewline $peer $request
            assert_match "+FULLRESYNC * $offset" [string trim [gets $peer]]
            set header [string trim [gets $peer]]
            assert_match {$EOF:*} $header
            set eofmark [string range $header 5 end]

            fconfigure $peer -blocking 0
            set wire {}
            set retries [expr {$::valgrind ? 5000 : 500}]
            wait_for_condition $retries 10 {
                [string first $eofmark [append wire [read $peer]]] >= 0
            } else {fail "Missing RDB EOF marker"}
            set stream [string range $wire [expr {[string first $eofmark $wire] + [string length $eofmark]}] end]
            if {$ack_order eq "after"} {
                wait_replica_online r
            } else {
                assert_match {*slave0:*,state=wait_bgsave,*} [r info replication]
            }
            r set first-incremental confirmed
            # With only one prerequisite satisfied, both SET and GETACK stay queued.
            assert_equal 0 [r wait 1 50]
            append stream [read $peer]
            assert_equal {} $stream
            if {$ack_order eq "before"} {
                r debug pause-cron 0
            } else {
                puts -nonewline $peer $ack
            }
            wait_for_condition $retries 10 {
                [string first "confirmed\r\n" [append stream [read $peer]]] >= 0
            } else {fail "Incremental stream waited for another ACK"}
            puts -nonewline $peer $ack
            r set second-incremental done
            wait_for_condition $retries 10 {
                [string first "done\r\n" [append stream [read $peer]]] >= 0
            } else {fail "Incremental stream stalled after a duplicate ACK"}
            assert_equal 1 [regexp -all {first-incremental\r\n} $stream]
        }
    }
}
