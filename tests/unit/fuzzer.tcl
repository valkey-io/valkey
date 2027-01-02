tags {"slow"} {
    run_solo {fuzzer} {
        # Solo code can run in another test client, so load the helper here.
        source tests/support/benchmark.tcl

        # Run the fuzzer against the current server. Fail on a malformed reply, or if it doesn't
        # finish with "Total commands sent" above 0; a client timeout alone doesn't fail the test.
        proc run_fuzzer {args} {
            # The daily sanitizer jobs set FUZZ_DURATION to fuzz for that many seconds.
            if {[info exists ::env(FUZZ_DURATION)]} {
                set limit [list --duration $::env(FUZZ_DURATION)]
            } else {
                set limit [list -n 100000]
            }
            set cmd [valkeybenchmark [srv 0 host] [srv 0 port] [list -c 20 {*}$limit --fuzz --fuzz-loglevel info {*}$args]]
            set err [catch {exec {*}$cmd 2>@1} output]
            set malformed [regexp {Malformed replies: [1-9]} $output]
            set sent [regexp {Total commands sent: [1-9]} $output]
            if {$malformed || !$sent || ($err && $::verbose)} {
                puts $output
            }
            if {$malformed} {
                fail "valkey-benchmark got a malformed reply, see its output above"
            }
            if {!$sent} {
                fail "valkey-benchmark didn't finish or sent no commands, see its output above"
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
