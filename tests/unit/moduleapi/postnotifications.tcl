set testmodule [file normalize tests/modules/postnotifications.so]

tags "modules" {
    start_server {} {
        r module load $testmodule with_key_events

        test {Test write on post notification callback} {
            set repl [attach_to_replication_stream]

            r set string_x 1
            assert_equal {1} [r get string_changed{string_x}]
            assert_equal {1} [r get string_total]

            r set string_x 2
            assert_equal {2} [r get string_changed{string_x}]
            assert_equal {2} [r get string_total]

            # the {lpush before_overwritten string_x} is a post notification job registered when 'string_x' was overwritten
            assert_replication_stream $repl {
                {multi}
                {select *}
                {set string_x 1}
                {incr string_changed{string_x}}
                {incr string_total}
                {exec}
                {multi}
                {set string_x 2}
                {lpush before_overwritten string_x}
                {incr string_changed{string_x}}
                {incr string_total}
                {exec}
            }
            close_replication_stream $repl
        }

        test {Test write on post notification callback from module thread} {
            r flushall
            set repl [attach_to_replication_stream]

            assert_equal {OK} [r postnotification.async_set]
            assert_equal {1} [r get string_changed{string_x}]
            assert_equal {1} [r get string_total]

            assert_replication_stream $repl {
                {multi}
                {select *}
                {set string_x 1}
                {incr string_changed{string_x}}
                {incr string_total}
                {exec}
            }
            close_replication_stream $repl
        }

        test {Test active expire} {
            r flushall
            set repl [attach_to_replication_stream]

            r set x 1
            r pexpire x 10

            wait_for_condition 100 50 {
                [r keys expired] == {expired}
            } else {
                puts [r keys *]
                fail "Failed waiting for x to expired"
            }

            # the {lpush before_expired x} is a post notification job registered before 'x' got expired
            assert_replication_stream $repl {
                {select *}
                {set x 1}
                {pexpireat x *}
                {multi}
                {unlink x}
                {lpush before_expired x}
                {incr expired}
                {exec}
            }
            close_replication_stream $repl
        }

        test {Test lazy expire} {
            r flushall
            r DEBUG SET-ACTIVE-EXPIRE 0
            set repl [attach_to_replication_stream]

            r set x 1
            r pexpire x 1
            after 10
            assert_equal {} [r get x]

            # the {lpush before_expired x} is a post notification job registered before 'x' got expired
            assert_replication_stream $repl {
                {select *}
                {set x 1}
                {pexpireat x *}
                {multi}
                {unlink x}
                {lpush before_expired x}
                {incr expired}
                {exec}
            }
            close_replication_stream $repl
            r DEBUG SET-ACTIVE-EXPIRE 1
        } {OK} {needs:debug}

        test {Test lazy expire inside post job notification} {
            r flushall
            r DEBUG SET-ACTIVE-EXPIRE 0
            set repl [attach_to_replication_stream]

            r set x 1
            r pexpire x 1
            after 10
            assert_equal {OK} [r set read_x 1]

            # the {lpush before_expired x} is a post notification job registered before 'x' got expired
            assert_replication_stream $repl {
                {select *}
                {set x 1}
                {pexpireat x *}
                {multi}
                {set read_x 1}
                {unlink x}
                {lpush before_expired x}
                {incr expired}
                {exec}
            }
            close_replication_stream $repl
            r DEBUG SET-ACTIVE-EXPIRE 1
        } {OK} {needs:debug}

        test {Test nested keyspace notification} {
            r flushall
            set repl [attach_to_replication_stream]

            assert_equal {OK} [r set write_sync_write_sync_x 1]

            assert_replication_stream $repl {
                {multi}
                {select *}
                {set x 1}
                {set write_sync_x 1}
                {set write_sync_write_sync_x 1}
                {exec}
            }
            close_replication_stream $repl
        }

        test {Test eviction} {
            r flushall
            set repl [attach_to_replication_stream]
            r set x 1
            r config set maxmemory-policy allkeys-random
            r config set maxmemory 1

            assert_error {OOM *} {r set y 1}

            # the {lpush before_evicted x} is a post notification job registered before 'x' got evicted
            assert_replication_stream $repl {
                {select *}
                {set x 1}
                {multi}
                {unlink x}
                {lpush before_evicted x}
                {incr evicted}
                {exec}
            }
            close_replication_stream $repl
        } {} {needs:config-maxmemory}
    }
}

set testmodule2 [file normalize tests/modules/keyspace_events.so]

tags "modules" {
    start_server {} {
        r module load $testmodule with_key_events
        r module load $testmodule2
        test {Test write on post notification callback} {
            set repl [attach_to_replication_stream]

            r set string_x 1
            assert_equal {1} [r get string_changed{string_x}]
            assert_equal {1} [r get string_total]

            r set string_x 2
            assert_equal {2} [r get string_changed{string_x}]
            assert_equal {2} [r get string_total]

            r set string1_x 1
            assert_equal {1} [r get string_changed{string1_x}]
            assert_equal {3} [r get string_total]

            # the {lpush before_overwritten string_x} is a post notification job registered before 'string_x' got overwritten
            assert_replication_stream $repl {
                {multi}
                {select *}
                {set string_x 1}
                {incr string_changed{string_x}}
                {incr string_total}
                {exec}
                {multi}
                {set string_x 2}
                {lpush before_overwritten string_x}
                {incr string_changed{string_x}}
                {incr string_total}
                {exec}
                {multi}
                {set string1_x 1}
                {incr string_changed{string1_x}}
                {incr string_total}
                {exec}
            }
            close_replication_stream $repl
        }
    }
}

tags "modules" {
    start_server [list overrides [list loadmodule "$testmodule with_nowrite_jobs" appendonly yes]] {
        proc nowrite_stats {{level 0}} {
            return [dict create {*}[r $level postnotification.nowrite_stats]]
        }

        test {Test no-writes post job runs once after a transaction} {
            set before [nowrite_stats]
            r multi
            r set nowrite_a 1
            r set nowrite_b 2
            r exec
            set after [nowrite_stats]
            assert_equal [expr {[dict get $before added] + 1}] [dict get $after added]
            assert_equal [expr {[dict get $before run] + 1}] [dict get $after run]
            assert_equal 0 [dict get $after mid_unit]
            # The job's own write is refused.
            assert_equal [expr {[dict get $before refused] + 1}] [dict get $after refused]
            assert_equal 0 [r exists nowrite_job_write]
        }

        test {Test no-writes post job runs once after a script} {
            set before [nowrite_stats]
            r eval {redis.call('set', KEYS[1], '1'); redis.call('set', KEYS[2], '2')} 2 nowrite_c nowrite_d
            set after [nowrite_stats]
            assert_equal [expr {[dict get $before run] + 1}] [dict get $after run]
            assert_equal 0 [dict get $after mid_unit]
        }

        set primary [srv 0 client]
        set primary_host [srv 0 host]
        set primary_port [srv 0 port]
        start_server {} {
            r module load $testmodule with_nowrite_jobs
            set replica [srv 0 client]
            $replica replicaof $primary_host $primary_port
            wait_replica_online $primary

            test {Test no-writes post job on a replica applying a transaction} {
                set before [nowrite_stats]
                r -1 multi
                r -1 set nowrite_r1 1
                r -1 set nowrite_r2 2
                r -1 exec
                wait_for_ofs_sync $primary $replica
                set after [nowrite_stats]
                assert_equal 0 [dict get $after failed]
                assert_equal [expr {[dict get $before run] + 1}] [dict get $after run]
                assert_equal 0 [dict get $after mid_unit]
            }
        }

        test {Test no-writes post job while loading the AOF} {
            r multi
            r set nowrite_aof_a 1
            r set nowrite_aof_b 2
            r exec
            restart_server 0 true false
            set stats [nowrite_stats]
            assert_equal 0 [dict get $stats failed]
            assert_lessthan 0 [dict get $stats run]
            assert_equal [dict get $stats added] [dict get $stats run]
            assert_equal 0 [dict get $stats mid_unit]
        }
    }
}
