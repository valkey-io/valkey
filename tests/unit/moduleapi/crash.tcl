# This file is used to test certain crash edge cases to make sure they produce
# correct stack traces for debugging.
set testmodule [file normalize tests/modules/crash.so]
set backtrace_supported [system_backtrace_supported]

# Valgrind will complain that the process terminated by a signal, skip it.
tags {"valgrind:skip"} {
    start_server {tags {"modules"}} {
        r module load $testmodule assert
        test {Test module crash when info crashes with an assertion } {
            catch {r 0 info infocrash}
            set res [wait_for_log_messages 0 {"*=== * BUG REPORT START: Cut & paste starting from here ===*"} 0 10 1000]
            set loglines [lindex $res 1]

            set res [wait_for_log_messages 0 {"*ASSERTION FAILED*"} $loglines 10 1000]
            set loglines [lindex $res 1]

            set res [wait_for_log_messages 0 {"*RECURSIVE ASSERTION FAILED*"} $loglines 10 1000]
            set loglines [lindex $res 1]

            wait_for_log_messages 0 {"*=== * REPORT END. Make sure to include from START to END. ===*"} $loglines 10 1000
            assert_equal 1 [count_log_message 0 "=== .* BUG REPORT END. Make sure to include from START to END. ==="]
            assert_equal 2 [count_log_message 0 "ASSERTION FAILED"]
            if {$backtrace_supported} {
                # Make sure the crash trace is printed twice. There will be 3 instances of,
                # assertCrash 1 in the first stack trace and 2 in the second.
                # Skip when using libbacktrace where symbol resolution may be inconsistent
                if {[catch {exec grep -a "initLibbacktraceFrameState" $::VALKEY_SERVER_BIN}] != 0} {
                    assert_equal 3 [count_log_message 0 "assertCrash"]
                }
            }
            assert_equal 1 [count_log_message 0 "RECURSIVE ASSERTION FAILED"]
            assert_equal 1 [count_log_message 0 "=== .* BUG REPORT START: Cut & paste starting from here ==="]
        }
    }

    start_server {tags {"modules"}} {
        r module load $testmodule segfault
        test {Test module crash when info crashes with a segfault} {
            catch {r 0 info infocrash}
            set res [wait_for_log_messages 0 {"*=== * BUG REPORT START: Cut & paste starting from here ===*"} 0 10 1000]
            set loglines [lindex $res 1]

            if {$backtrace_supported} {
                set res [wait_for_log_messages 0 {"*Crashed running the instruction at*"} $loglines 10 1000]
                set loglines [lindex $res 1]

                set res [wait_for_log_messages 0 {"*Crashed running signal handler. Providing reduced version of recursive crash report*"} $loglines 10 1000]
                set loglines [lindex $res 1]
                set res [wait_for_log_messages 0 {"*Crashed running the instruction at*"} $loglines 10 1000]
                set loglines [lindex $res 1]
            }

            wait_for_log_messages 0 {"*=== * BUG REPORT END. Make sure to include from START to END. ===*"} $loglines 10 1000
            assert_equal 1 [count_log_message 0 "=== .* BUG REPORT END. Make sure to include from START to END. ==="]
            assert_equal 1 [count_log_message 0 "Crashed running signal handler. Providing reduced version of recursive crash report"]
            if {$backtrace_supported} {
                assert_equal 2 [count_log_message 0 "Crashed running the instruction at"]
                # Make sure the crash trace is printed twice. There will be 3 instances of 
                # modulesCollectInfo, 1 in the first stack trace and 2 in the second.
                # Skip when using libbacktrace where symbol resolution may be inconsistent
                if {[catch {exec grep -a "initLibbacktraceFrameState" $::VALKEY_SERVER_BIN}] != 0} {
                    assert_equal 3 [count_log_message 0 "modulesCollectInfo"]
                }
            }
            assert_equal 1 [count_log_message 0 "=== .* BUG REPORT START: Cut & paste starting from here ==="]
        }
    }

    foreach hide {yes no} {
        start_server [list tags {"modules"} overrides [list crash-memcheck-enabled no hide-user-data-from-log $hide]] {
            r module load $testmodule keyspace_segfault
            test "Test crash report with OBJ_ENCODING_INT argv (hide-user-data-from-log $hide)" {
                catch {r set k 0}
                set res [wait_for_log_messages 0 {"*=== * BUG REPORT START: Cut & paste starting from here ===*"} 0 10 1000]
                set loglines [lindex $res 1]

                wait_for_log_messages 0 {"*=== * BUG REPORT END. Make sure to include from START to END. ===*"} $loglines 10 1000
                assert_equal 1 [count_log_message 0 "=== .* BUG REPORT END. Make sure to include from START to END. ==="]
                assert_equal 0 [count_log_message 0 "Crashed running signal handler"]
                if {$hide eq "yes"} {
                    assert_morethan_equal [count_log_message 0 "argv\\\[2\\\]: 1 bytes"] 1
                } else {
                    assert_morethan_equal [count_log_message 0 "argv\\\[2\\\]: \"0\""] 1
                }
            }
        }
    }

    start_server {tags {"modules"} overrides {crash-memcheck-enabled no}} {
        r module load $testmodule keyspace_nullcall
        test "Crash report shows the original instruction pointer after a call to a NULL function pointer" {
            catch {r set k 0}
            wait_for_log_messages 0 {"*=== * BUG REPORT END. Make sure to include from START to END. ===*"} 0 10 1000
            assert_equal 0 [count_log_message 0 "Crashed running signal handler"]
            # The registers aren't logged on all platforms.
            foreach reg {RIP pc} {
                if {[count_log_message 0 "$reg:\[0-9a-f\]\\{16\\}"] > 0} {
                    assert_equal 1 [count_log_message 0 "$reg:0000000000000000"]
                }
            }
        }
    }
}
