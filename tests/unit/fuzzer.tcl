tags {"slow"} {
    run_solo {fuzzer} {
        # Run the fuzzer against the current server and fail on a malformed reply.
        # A non-zero exit, for example from a client timeout, doesn't fail the test.
        proc run_fuzzer {args} {
            # The daily sanitizer jobs set FUZZ_DURATION to fuzz for that many seconds.
            if {[info exists ::env(FUZZ_DURATION)]} {
                set limit [list --duration $::env(FUZZ_DURATION)]
            } else {
                set limit [list -n 100000]
            }
            set err [catch {exec $::VALKEY_BENCHMARK_BIN -p [srv 0 port] -c 20 {*}$limit --fuzz --fuzz-loglevel info {*}$args 2>@1} output]
            set malformed [regexp {Malformed replies: [1-9]} $output]
            if {$malformed || ($err && $::verbose)} {
                puts $output
            }
            if {$malformed} {
                fail "valkey-benchmark got a malformed reply, see its output above"
            }
            # Verify server is still responsive after the fuzzer run
            # Create a new client connection in case the previous one was closed by the fuzzer.
            set rr [valkey_client]
            assert_equal [$rr ping] {PONG}
            $rr close
        }

        start_server {} {
            test {FUZZ stresser with valkey-benchmark} {
                run_fuzzer
            }
        }

        start_server {} {
            test {FUZZ stresser with valkey-benchmark in malformed-commands mode} {
                run_fuzzer --fuzz-mode malformed-commands
            }
        }

        start_cluster 1 0 {tags {"external:skip cluster"}} {
            test {FUZZ stresser with valkey-benchmark on a 1-node cluster} {
                run_fuzzer --cluster
            }
        }

        start_cluster 1 0 {tags {"external:skip cluster"}} {
            test {FUZZ stresser with valkey-benchmark on a 1-node cluster in malformed-commands mode} {
                run_fuzzer --cluster --fuzz-mode malformed-commands
            }
        }
    }
}
