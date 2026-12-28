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

    foreach crash {thread_segfault thread_bad_function} {
        start_server {tags {"modules"} overrides {crash-memcheck-enabled no}} {
            r module load $testmodule $crash
            test "Second thread crashing during the crash report doesn't break the report ($crash)" {
                set pid [srv 0 pid]
                # The report stays open until SIGALRM, so don't wait for the reply.
                set rd [valkey_deferring_client]
                test_defer {$rd close}
                $rd info infocrash
                wait_for_log_messages 0 {"*Another thread crashed by signal*"} 0 100 100

                # Collect the stack traces again, now that the second thread is parked.
                exec kill -ALRM $pid

                wait_for_log_messages 0 {"*=== * BUG REPORT END. Make sure to include from START to END. ===*"} 0 300 100
                assert_equal 1 [count_log_message 0 "=== .* BUG REPORT START: Cut & paste starting from here ==="]
                assert_equal 1 [count_log_message 0 "=== .* BUG REPORT END. Make sure to include from START to END. ==="]
                assert_equal 0 [count_log_message 0 "Crashed running signal handler"]
                assert_equal 1 [count_log_message 0 "Received SIGALRM"]

                # Only Linux collects the stack traces of all threads. The second collection
                # must reach the parked thread, but can't unwind it after a bad function call.
                if {$backtrace_supported && [exec uname -s] eq {Linux}} {
                    set log [exec cat [srv 0 stdout]]
                    set counts [regexp -all -inline {(\d+)/(\d+) expected stacktraces} $log]
                    assert_equal 6 [llength $counts]
                    lassign $counts _ _ threads _ collected threads_with_parked
                    assert_equal [expr {$threads + 1}] $threads_with_parked
                    if {$crash eq {thread_segfault}} {
                        assert_equal $threads_with_parked $collected
                    }
                }
            }
        }
    }

    # The module needs glibc's makecontext() and the server has to dump the stack content.
    if {[exec uname -s] eq {Linux} && [exec uname -m] in {x86_64 aarch64} &&
        [catch {exec ldd $::VALKEY_SERVER_BIN} ldd] == 0 && [string match {*libc.so.6*} $ldd]} {
        start_server {tags {"modules"} overrides {crash-memcheck-enabled no hide-user-data-from-log no}} {
            r module load $testmodule recursion_limit
            test {Crash report ends when the recursive crash limit is reached} {
                catch {r 0 info infocrash}
                wait_for_log_messages 0 {"*=== * BUG REPORT END. Make sure to include from START to END. ===*"} 0 100 100
                assert_equal 1 [count_log_message 0 "=== .* BUG REPORT START: Cut & paste starting from here ==="]
                assert_equal 1 [count_log_message 0 "=== .* BUG REPORT END. Make sure to include from START to END. ==="]
                assert_equal 1 [count_log_message 0 "Crashed running signal handler. Providing reduced version of recursive crash report"]
                assert_equal 1 [count_log_message 0 "Recursive crashing limit reached"]
            }
        }
    }
}
