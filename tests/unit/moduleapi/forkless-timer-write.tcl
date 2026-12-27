set testmodule [file normalize tests/modules/timer.so]

set forkless_overrides {save {} forkless-infrastructure-enabled yes forkless-policy prefer-forkless repl-diskless-sync yes repl-diskless-sync-delay 0 repl-timeout 60}

proc forkless_timer_start_sync {primary primary_host primary_port replica} {
    # Keep the forkless iteration active while the module timer writes.
    test_config_set $primary rdb-key-save-delay 20000
    $replica replicaof $primary_host $primary_port
    wait_for_condition 500 10 {
        [s -1 rdb_current_bgsave_type] eq {forkless} &&
        [s -1 current_save_keys_processed] >= 100
    } else {
        fail "forkless full sync did not reach 100 processed keys"
    }
}

proc forkless_timer_finish_sync {primary replica} {
    test_config_set $primary rdb-key-save-delay 0
    wait_for_sync $replica
    wait_for_ofs_sync $primary $replica
}

proc forkless_timer_wait_written {primary expected} {
    wait_for_condition 200 10 {
        [lindex [$primary test.gettimerwritestats] 1] > 0
    } else {
        fail "module timer write did not start: [$primary test.gettimerwritestats]"
    }
    assert_equal {forkless} [s -1 rdb_current_bgsave_type]
    assert_equal 1 [s -1 rdb_bgsave_in_progress]
    wait_for_condition 1000 10 {
        [lindex [$primary test.gettimerwritestats] 0] == 1
    } else {
        fail "module timer write did not complete: [$primary test.gettimerwritestats]"
    }
    assert_equal [list 1 $expected] [$primary test.gettimerwritestats]
}

start_server [list tags {"modules repl external:skip"} overrides $forkless_overrides] {
    r module load $testmodule handle-forkless
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]
    $primary debug populate 1000 key 10

    start_server {overrides {save {}}} {
        set replica [srv 0 client]

        test {Module timer overwrites during a forkless full sync reach the replica} {
            forkless_timer_start_sync $primary $primary_host $primary_port $replica

            assert_equal {OK} [$primary test.createtimerwrite 1 key: 1000 new]
            forkless_timer_wait_written $primary 1000

            forkless_timer_finish_sync $primary $replica
            assert_equal 1000 [$primary dbsize]
            assert_equal 1000 [$replica dbsize]
            assert_equal {new} [$primary get key:0]
            assert_equal {new} [$primary get key:999]
            assert_equal {new} [$replica get key:0]
            assert_equal {new} [$replica get key:999]
            assert_equal [$primary debug digest] [$replica debug digest]
        }
    }
}

start_server [list tags {"modules repl external:skip"} overrides $forkless_overrides] {
    r module load $testmodule handle-forkless
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]
    $primary debug populate 1000 key 10

    start_server {overrides {save {}}} {
        set replica [srv 0 client]

        test {Module timer creates new keys during a forkless full sync on the replica} {
            forkless_timer_start_sync $primary $primary_host $primary_port $replica

            assert_equal {OK} [$primary test.createtimerwrite 1 new: 1000 newval]
            forkless_timer_wait_written $primary 1000

            forkless_timer_finish_sync $primary $replica
            assert_equal 2000 [$primary dbsize]
            assert_equal 2000 [$replica dbsize]
            assert_equal {newval} [$replica get new:0]
            assert_equal {newval} [$replica get new:999]
            assert_equal [$primary debug digest] [$replica debug digest]
        }
    }
}

start_server [list tags {"modules repl external:skip"} overrides $forkless_overrides] {
    r module load $testmodule handle-forkless
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]
    $primary debug populate 1000 key 10
    for {set i 0} {$i < 1000} {incr i} {
        $primary set key:$i 5
    }

    start_server {overrides {save {}}} {
        set replica [srv 0 client]

        test {Module timer non-idempotent writes during a forkless full sync reach the replica} {
            forkless_timer_start_sync $primary $primary_host $primary_port $replica

            assert_equal {OK} [$primary test.createtimerincr 1 key: 1000 6]
            forkless_timer_wait_written $primary 1000

            forkless_timer_finish_sync $primary $replica
            assert_equal 1000 [$primary dbsize]
            assert_equal 1000 [$replica dbsize]
            assert_equal {6} [$primary get key:0]
            assert_equal {6} [$replica get key:0]
            assert_equal {6} [$primary get key:999]
            assert_equal {6} [$replica get key:999]
            assert_equal [$primary debug digest] [$replica debug digest]
        }
    }
}

start_server [list tags {"modules repl external:skip"} overrides $forkless_overrides] {
    r module load $testmodule handle-forkless
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]
    $primary debug populate 1000 key 10

    start_server {overrides {save {}}} {
        set replica [srv 0 client]

        test {Module timer multi-key writes during a forkless full sync reach the replica} {
            forkless_timer_start_sync $primary $primary_host $primary_port $replica

            assert_equal {OK} [$primary test.createtimermset 1 key: 1000 new]
            forkless_timer_wait_written $primary 1000

            forkless_timer_finish_sync $primary $replica
            assert_equal 1000 [$primary dbsize]
            assert_equal 1000 [$replica dbsize]
            assert_equal {new} [$replica get key:0]
            assert_equal {new} [$replica get key:999]
            assert_equal [$primary debug digest] [$replica debug digest]
        }
    }
}

start_server [list tags {"modules repl external:skip"} overrides $forkless_overrides] {
    r module load $testmodule handle-forkless
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]
    $primary debug populate 1000 key 10

    start_server {overrides {save {}}} {
        set replica [srv 0 client]

        test {Module timer deletions during a forkless full sync reach the replica} {
            forkless_timer_start_sync $primary $primary_host $primary_port $replica

            assert_equal {OK} [$primary test.createtimerdelete 1 key: 1000]
            forkless_timer_wait_written $primary 1000

            forkless_timer_finish_sync $primary $replica
            assert_equal 0 [$primary dbsize]
            assert_equal 0 [$replica dbsize]
            assert_equal [$primary debug digest] [$replica debug digest]
        }
    }
}

start_server [list tags {"modules repl external:skip"} overrides $forkless_overrides] {
    r module load $testmodule handle-forkless
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]
    $primary debug populate 1000 key 10

    start_server {overrides {save {}}} {
        set replica [srv 0 client]
        $replica module load $testmodule handle-forkless

        test {Module keyless timer writes during a forkless full sync reach the replica} {
            forkless_timer_start_sync $primary $primary_host $primary_port $replica

            assert_equal {OK} [$primary test.createtimerkeyless 1 200]
            wait_for_condition 200 10 {
                [lindex [$primary test.gettimerbumpstats] 1] > 0
            } else {
                fail "keyless timer did not start"
            }
            assert_equal {forkless} [s -1 rdb_current_bgsave_type]
            assert_equal 1 [s -1 rdb_bgsave_in_progress]
            wait_for_condition 500 10 {
                [lindex [$primary test.gettimerbumpstats] 0] == 1
            } else {
                fail "keyless timer did not complete"
            }
            assert_equal [list 1 200] [$primary test.gettimerbumpstats]

            forkless_timer_finish_sync $primary $replica
            assert_equal [list 0 200] [$replica test.gettimerbumpstats]
        }
    }
}
