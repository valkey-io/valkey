set testmodule [file normalize tests/modules/rdbloadsave.so]

# The child opens its temp file after installing its SIGUSR1 handler.
# An earlier kill can make Valgrind print a stack trace that the test
# harness treats as an error.
proc wait_for_child_temp_file {pattern} {
    set child_pid [get_child_pid 0]
    assert {$child_pid ne ""}
    set temp_file [file join [lindex [r config get dir] 1] [format $pattern $child_pid]]
    wait_for_condition 1000 10 {
        [file exists $temp_file]
    } else {
        fail "Child did not create $temp_file"
    }
}

start_server {tags {"modules"}} {
    r module load $testmodule

    test "Module rdbloadsave sanity" {
        r test.sanity

        # Try to load non-existing file
        assert_error {*No such file or directory*} {r test.rdbload sanity.rdb}

        r set x 1
        assert_equal OK [r test.rdbsave sanity.rdb]

        r flushdb
        assert_equal OK [r test.rdbload sanity.rdb]
        assert_equal 1 [r get x]
    }

    test "Module rdbloadsave test with pipelining" {
        r config set save ""
        r config set loading-process-events-interval-bytes 1024
        r config set key-load-delay 50
        r flushdb

        populate 3000 a 1024
        r set x 111
        assert_equal [r dbsize] 3001

        assert_equal OK [r test.rdbsave blabla.rdb]
        r flushdb
        assert_equal [r dbsize] 0

        # Send commands with pipeline. First command will call RM_RdbLoad() in
        # the command callback. While loading RDB, the server can go to networking to
        # reply -LOADING. By sending commands in pipeline, we verify it doesn't
        # cause a problem.
        # e.g. the server won't try to process next message of the current client
        # while it is in the command callback for that client   .
        set rd1 [valkey_deferring_client]
        $rd1 test.rdbload blabla.rdb

        wait_for_condition 50 100 {
            [s loading] eq 1
        } else {
            fail "Redis did not start loading or loaded RDB too fast"
        }

        $rd1 get x
        $rd1 dbsize

        assert_equal OK [$rd1 read]
        assert_equal 111 [$rd1 read]
        assert_equal 3001 [$rd1 read]
        r flushdb
        r config set key-load-delay 0
    }

    test "Module rdbloadsave with aof" {
        r config set save ""

        # Enable the AOF
        r config set appendonly yes
        r config set auto-aof-rewrite-percentage 0 ; # Disable auto-rewrite.
        waitForBgrewriteaof r

        r set k v1
        assert_equal OK [r test.rdbsave aoftest.rdb]

        r set k v2
        r config set rdb-key-save-delay 10000000
        r bgrewriteaof

        wait_for_child_temp_file {temp-rewriteaof-%d.aof}

        # RM_RdbLoad() should kill aof fork
        assert_equal OK [r test.rdbload aoftest.rdb]

        wait_for_condition 50 100 {
            [string match {*Killing*AOF*child*} [exec tail -20 < [srv 0 stdout]]]
        } else {
            fail "Can't find 'Killing AOF child' in recent log lines"
        }

        # Verify that AOF is active.
        assert_equal 1 [s aof_enabled]

        # Verify the value in the loaded rdb
        assert_equal v1 [r get k]

        r flushdb
        r config set rdb-key-save-delay 0
        wait_for_child_temp_file {temp-rewriteaof-%d.aof}
        r config set appendonly no
    }

    test "Module rdbloadsave with bgsave" {
        r flushdb
        r config set save ""

        r set k v1
        assert_equal OK [r test.rdbsave bgsave.rdb]

        r set k v2
        r config set rdb-key-save-delay 500000
        r bgsave

        wait_for_child_temp_file {temp-%d.rdb}

        # RM_RdbLoad() should kill RDB fork
        assert_equal OK [r test.rdbload bgsave.rdb]

        wait_for_condition 10 1000 {
            [string match {*Background*saving*terminated*} [exec tail -20 < [srv 0 stdout]]]
        } else {
            fail "Can't find 'Background saving terminated' in recent log lines"
        }

        assert_equal v1 [r get k]
        r flushall
        waitForBgsave r
        r config set rdb-key-save-delay 0
    }

    test "Module rdbloadsave calls rdbsave in a module fork" {
        r flushdb
        r config set save ""
        r config set rdb-key-save-delay 500000

        r set k v1

        # Module will call RM_Fork() before calling RM_RdbSave()
        assert_equal OK [r test.rdbsave_fork rdbfork.rdb]
        assert_equal [s module_fork_in_progress] 1

        wait_for_condition 10 1000 {
            [status r module_fork_in_progress] == "0"
        } else {
            fail "Module fork didn't finish"
        }

        r set k v2
        assert_equal OK [r test.rdbload rdbfork.rdb]
        assert_equal v1 [r get k]

        r config set rdb-key-save-delay 0
    }

    test "Module rdbsave cleans up after an LZ4 write error" {
        set dir [lindex [r config get dir] 1]
        set failed_rdb [file join $dir failed-lz4-save.rdb]
        r config set rdbcompression lz4
        r flushdb
        r set lz4:write-error [read_binary_file_prefix /dev/urandom [expr {1024 * 1024}]]

        with_cleanup {
            file delete -force $failed_rdb
            exec mkfifo $failed_rdb
            # Closing the FIFO reader after one byte forces a write error while
            # rdbSaveRio is emitting the compressed RDB.
            exec dd if=$failed_rdb of=/dev/null bs=1 count=1 2>/dev/null &

            set loglines [count_log_lines 0]
            set failed [catch {r test.rdbsave $failed_rdb}]
            assert_equal 1 $failed
            verify_log_message 0 "*Write error while saving DB to the disk(rdbSaveRio):*" $loglines
            assert_equal 0 [file exists $failed_rdb]
            assert_equal PONG [r ping]
        } {
            file delete -force $failed_rdb
            catch {r config set rdbcompression yes}
            catch {r flushdb}
        }
    }

    test "Unload the module - rdbloadsave" {
        assert_equal {OK} [r module unload rdbloadsave]
    }

    tags {repl} {
        test {Module rdbloadsave on master and replica} {
            start_server [list overrides [list loadmodule "$testmodule"]] {
                set replica [srv 0 client]
                set replica_host [srv 0 host]
                set replica_port [srv 0 port]
                start_server [list overrides [list loadmodule "$testmodule"]] {
                    set master [srv 0 client]
                    set master_host [srv 0 host]
                    set master_port [srv 0 port]

                    $master set x 10000

                    # Start the replication process...
                    $replica replicaof $master_host $master_port

                    wait_for_condition 100 100 {
                        [status $master sync_full] == 1
                    } else {
                        fail "Master <-> Replica didn't start the full sync"
                    }

                    # RM_RdbSave() is allowed on replicas
                    assert_equal OK [$replica test.rdbsave rep.rdb]

                    # RM_RdbLoad() is not allowed on replicas
                    assert_error {*supported*} {$replica test.rdbload rep.rdb}

                    assert_equal OK [$master test.rdbsave master.rdb]
                    $master set x 20000

                    wait_for_condition 100 100 {
                        [$replica get x] == 20000
                    } else {
                        fail "Replica didn't get the update"
                    }

                    # Loading RDB on master will drop replicas
                    assert_equal OK [$master test.rdbload master.rdb]

                    wait_for_condition 100 100 {
                        [status $master sync_full] == 2
                    } else {
                        fail "Master <-> Replica didn't start the full sync"
                    }

                    wait_for_condition 100 100 {
                        [$replica get x] == 10000
                    } else {
                        fail "Replica didn't get the update"
                    }
                }
            }
        }

        test {Module rdbloadsave on master with a replica whose free is deferred} {
            start_server [list overrides [list loadmodule "$testmodule"]] {
                set replica [srv 0 client]
                start_server [list tags {needs:debug} overrides [list loadmodule "$testmodule" shutdown-timeout 0]] {
                    set master [srv 0 client]
                    set master_host [srv 0 host]
                    set master_port [srv 0 port]

                    $replica replicaof $master_host $master_port
                    wait_for_sync $replica
                    assert_equal OK [$master test.rdbsave master.rdb]

                    # A protected client can only be freed asynchronously, the same
                    # as a replica with a write in flight on an I/O thread.
                    regexp {id=(\d+)} [$master client list type replica] -> id
                    $master debug protect-client $id

                    # Loading drops the replica, and the master must still be
                    # able to propagate writes and attach a new replica.
                    assert_equal OK [$master test.rdbload master.rdb]
                    assert_equal OK [$master set y 1]
                    start_server {} {
                        set new_replica [srv 0 client]
                        $new_replica replicaof $master_host $master_port
                        wait_for_sync $new_replica
                        assert_equal 1 [$new_replica get y]
                    }
                }
            }
        }
    }
}
