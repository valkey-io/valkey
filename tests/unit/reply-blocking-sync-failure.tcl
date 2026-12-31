# Regression tests for syncAofBeforeRelease() error handling when disabling
# reply blocking via CONFIG SET appendfsync everysec|no.
# Redirecting the next INCR AOF to /dev/full triggers write errors (ENOSPC),
# while /dev/null allows writes to succeed and triggers fsync errors (EINVAL).

if {$::tcl_platform(os) eq "Linux" && [file exists /dev/full] && [file exists /dev/null]} {
    proc point_next_incr_aof_to {dev} {
        set dir [get_valkey_dir]
        set aofdir [file join $dir [lindex [r config get appenddirname] 1]]
        set aofname [lindex [r config get appendfilename] 1]
        set manifest [file join $aofdir "$aofname$::manifest_suffix"]

        set seq 0
        foreach {- s} [regexp -all -inline {seq (\d+) type i} [read_binary_file $manifest]] {
            if {$s > $seq} {set seq $s}
        }
        set next "$aofname.[expr {$seq + 1}].incr.aof"
        file link -symbolic [file join $aofdir $next] $dev

        r bgrewriteaof
        waitForBgrewriteaof r
        assert_match "*$next*" [read_binary_file $manifest]
    }

    foreach {dev what expected_err} {
        /dev/full write "*Error writing to the AOF file*"
        /dev/null fsync "*Failed to fsync the AOF before releasing held replies*"
    } {
        foreach policy {everysec no} {
            start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes}} {
                test "CONFIG SET appendfsync $policy exits instead of releasing held replies on AOF $what failure" {
                    set pid [srv 0 pid]
                    r set base ok
                    point_next_incr_aof_to $dev

                    # Pipeline SET (held under appendfsync always) followed by
                    # CONFIG SET appendfsync so syncAofBeforeRelease() flushes
                    # the buffered always-policy write under the new policy.
                    set w [valkey_deferring_client]
                    $w write "[format_command set lost:k lost:v][format_command config set appendfsync $policy]"
                    $w flush

                    set reply ""
                    catch {set reply [$w read]}
                    assert {$reply ne "OK"}
                    catch {$w close}

                    set retries [expr {$::valgrind ? 500 : 100}]
                    wait_for_condition $retries 50 {
                        ![process_is_alive $pid]
                    } else {
                        fail "server did not exit after AOF $what failure during CONFIG SET appendfsync $policy"
                    }

                    verify_log_message 0 $expected_err 0
                    verify_log_message 0 "*Can't persist AOF before releasing held replies. Exiting...*" 0
                }
            }
        }

        start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes}} {
            test "CONFIG SET appendonly no appendfsync everysec exits instead of releasing held replies on AOF $what failure" {
                set pid [srv 0 pid]
                r set base ok
                point_next_incr_aof_to $dev

                set w [valkey_deferring_client]
                $w write "[format_command set lost:k lost:v][format_command config set appendonly no appendfsync everysec]"
                $w flush

                set reply ""
                catch {set reply [$w read]}
                assert {$reply ne "OK"}
                catch {$w close}

                set retries [expr {$::valgrind ? 500 : 100}]
                wait_for_condition $retries 50 {
                    ![process_is_alive $pid]
                } else {
                    fail "server did not exit after AOF $what failure during combined CONFIG SET appendonly no appendfsync everysec"
                }

                verify_log_message 0 $expected_err 0
                verify_log_message 0 "*Can't persist AOF before stopping it while replies are held. Exiting...*" 0
            }
        }
    }

    start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync everysec bio-aof-offload-enabled yes}} {
        test "CONFIG SET appendfsync no from everysec does not exit on pre-existing AOF write error" {
            r set base ok
            point_next_incr_aof_to /dev/full

            r set everysec:k v
            wait_for_condition 50 50 {
                [s aof_last_write_status] eq "err"
            } else {
                fail "AOF write error was not recorded under everysec"
            }

            assert_equal OK [r config set appendfsync no]
            assert_equal "no" [lindex [r config get appendfsync] 1]
            assert_equal OK [r config set bio-aof-offload-enabled no]
            assert_equal OK [r config set bio-aof-offload-enabled yes]
            assert_equal OK [r config set appendonly no]
            assert_equal "no" [lindex [r config get appendonly] 1]
            assert_equal "ok" [r get base]
        }
    }
}
