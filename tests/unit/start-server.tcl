foreach scenario {persistent transient no-free-port} {
    test "Runner handles $scenario listening failure" {
        # Exercise start_server without depending on the host's addresses or ports.
        set runner [interp create]
        test_defer [list interp delete $runner]
        set dir [tmpdir start-server]
        test_defer [list file delete -force $dir]
        $runner eval {
            source tests/support/server.tcl
            source tests/support/tmpfile.tcl
            source tests/support/util.tcl

            set ::VALKEY_SERVER_BIN [info nameofexecutable]
            set ::host 127.0.0.1
            set ::baseport 24000
            set ::portcount 10
            set ::test_server_fd {}
            foreach option {singledb external tls io_threads log_req_res force_resp3 verbose valgrind} {
                set ::$option 0
            }
            set ::attempts 0
            set ::waited {}
            set ::reported_error {}

            proc tags_acceptable {tags err} { return 1 }
            proc send_data_packet {fd status data} {
                if {$status eq "err"} { set ::reported_error $data }
            }
            proc find_available_port {start count} {
                if {$::scenario eq "no-free-port" && $::attempts > 0} {
                    error "No replacement port is available"
                }
                return [expr {$start + $::attempts}]
            }
            # The fake server returns attempt numbers, not process IDs.
            proc wait_for_process_exit {pid} {
                lappend ::waited $pid
            }
            proc spawn_server {executable config stdout stderr args} {
                set attempt [incr ::attempts]
                if {$attempt > 5} { error "Unexpected startup attempt $attempt" }
                set log [open $stdout a]
                if {$::scenario eq "transient" && $attempt == 2} {
                    puts $log " PID: $attempt # Server initialized"
                } else {
                    puts $log "Bind diagnostic for attempt $attempt"
                    puts $log "Failed listening on port, aborting."
                }
                close $log
                close [open $stderr a]
                return $attempt
            }
        }
        $runner eval [list set ::tmproot $dir]
        $runner eval [list set ::scenario $scenario]
        set srv [$runner eval {start_server {}}]
        set attempts [$runner eval {set ::attempts}]
        set diagnostic [$runner eval {set ::reported_error}]
        set waited [$runner eval {set ::waited}]
        switch $scenario {
            persistent {
                assert_equal 5 $attempts
                assert_equal {1 2 3 4 5} $waited
                assert_equal {} $srv
                assert_match {*port 24004*Server failed to listen after 5 attempts*Bind diagnostic for attempt 5*Failed listening on port*} $diagnostic
                assert_no_match {*Bind diagnostic for attempt 1*} $diagnostic
            }
            transient {
                assert_equal 2 $attempts
                assert_equal 1 $waited
                assert_equal 24001 [dict get $srv port]
                assert_equal {} $diagnostic
            }
            no-free-port {
                assert_equal 1 $attempts
                assert_equal 1 $waited
                assert_equal {} $srv
                assert_match {*No replacement port is available*Bind diagnostic for attempt 1*Failed listening on port*} $diagnostic
            }
        }
    }
}

foreach offset {0 10000} {
    test "Port selection rejects an IPv4 loopback collision at offset $offset" {
        set port [find_available_port $::baseport $::portcount]
        set listener [socket -server {} -myaddr 127.0.0.1 [expr {$port + $offset}]]
        test_defer [list close $listener]
        assert_error {Can't find a non busy port*} {find_available_port $port 1}
    }
}

# Linux routes all of 127.0.0.0/8 to loopback without adding aliases.
if {$::tcl_platform(os) eq "Linux"} {
    foreach offset {0 10000} {
        test "Port selection rejects an IPv4 collision at offset $offset on another address" {
            set port [find_available_port $::baseport $::portcount]
            set listener [socket -server {} -myaddr 127.0.0.2 [expr {$port + $offset}]]
            test_defer [list close $listener]
            assert_error {Can't find a non busy port*} {find_available_port $port 1}
        }
    }
}
