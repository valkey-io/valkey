start_server {tags {"repl network external:skip cluster:skip"} overrides {save "" io-threads 1 repl-diskless-sync-delay 0 repl-compression no repl-ping-replica-period 3600}} {
    set primary [srv 0 client]
    start_server {overrides {save "" io-threads 4 io-threads-always-active yes}} {
        set replica [srv 0 client]
        test {Primary link stays on the main thread with I/O threads enabled} {
            $replica replicaof [srv -1 host] [srv -1 port]
            set sync_tries [expr {$::valgrind ? 500 : 50}]
            wait_for_sync $replica $sync_tries
            wait_for_ofs_sync $primary $replica $sync_tries

            set primary_before [$primary info stats]
            set stats_before [$replica info stats]
            set io_before [getInfoProperty $stats_before io_threaded_reads_processed]
            set main_before [expr {[getInfoProperty $stats_before total_reads_processed] - $io_before}]

            set rounds 32
            set value [string repeat x 4096]
            set timeout [expr {$::valgrind ? 50000 : 5000}]
            for {set i 0} {$i < $rounds} {incr i} {
                $primary set flow-control:$i $value
                # Wait on the primary, so the next write cannot be coalesced
                # with this one and no replica-side polling adds read jobs.
                assert_equal 1 [$primary wait 1 $timeout]
            }

            set stats_after [$replica info stats]
            set io_after [getInfoProperty $stats_after io_threaded_reads_processed]
            set main_after [expr {[getInfoProperty $stats_after total_reads_processed] - $io_after}]

            # Every acknowledged round requires at least one replication read.
            # Extra reads (including EAGAIN) do not invalidate a lower bound.
            assert_morethan_equal [expr {$main_after - $main_before}] $rounds

            # Make sure the replica did not resynchronize during the measurement.
            set primary_after [$primary info stats]
            foreach field {sync_full sync_partial_ok} {
                assert_equal [getInfoProperty $primary_before $field] [getInfoProperty $primary_after $field]
            }
            wait_for_ofs_sync $primary $replica $sync_tries
            assert_equal $value [$replica get flow-control:[expr {$rounds - 1}]]

            # Verify that ordinary clients still use the I/O threads.
            set io_before [getInfoProperty [$replica info stats] io_threaded_reads_processed]
            for {set i 0} {$i < 20} {incr i} {
                assert_equal PONG [$replica ping]
            }
            set io_after [getInfoProperty [$replica info stats] io_threaded_reads_processed]
            assert_morethan $io_after $io_before
        }
    }
}
