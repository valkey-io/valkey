# Run via runtest-rdma on an RXE device or an RDMA NIC.
set ip $::env(VALKEY_TEST_RDMA_IP)
set rdma_port [find_available_port $::baseport $::portcount]
set options [list rdma-bind $ip rdma-port $rdma_port rdma-rx-size 65536 \
                 forkless-infrastructure-enabled yes repl-diskless-sync-delay 0 \
                 rdbcompression no save {}]

start_server [list overrides $options] {
    set primary [srv 0 client]
    $primary select 0
    set tcp_port [srv 0 port]
    # Keep the existing control connection but close the TCP listener.
    $primary config set port 0 dual-channel-replication-enabled yes
    test "RDMA rejects a dedicated RDB channel even when dual-channel replication is enabled" {
        set cli [list $::VALKEY_CLI_BIN --rdma -h $ip -p $rdma_port --raw]
        assert_match {*single-channel replication only*} [exec {*}$cli REPLCONF rdb-channel 1]
        assert_equal OK [exec {*}$cli REPLCONF rdb-channel 0]
    }
    $primary debug populate 2000 item 256
    $primary set large [string repeat abc 25000]
    $primary set counter 0

    set replica_opts [list rdma-replication yes rdma-rx-size 65536 \
                           dual-channel-replication-enabled yes save {}]
    $primary config set forkless-policy prefer-forkless repl-diskless-sync yes
    start_server [list overrides [concat $replica_opts [list repl-diskless-load on-empty-db]]] {
        test "RDMA forkless replication starts the command stream with only the load-completion ACK" {
            set replica [srv 0 client]
            $replica select 0
            # Suppress periodic ACKs so they cannot mask a missed first ACK.
            $replica debug pause-cron 1
            $replica replicaof $ip $rdma_port
            wait_replica_online $primary
            $primary set first-incremental confirmed
            set acks [$primary wait 1 1500]
            $replica debug pause-cron 0
            assert_equal 1 $acks
            assert_equal confirmed [$replica get first-incremental]
        }
    }
    foreach {policy diskless load method} {
        require-fork yes disabled fork
        prefer-forkless yes on-empty-db forkless
        prefer-forkless yes disabled forkless
        prefer-forkless yes swapdb fork
        prefer-forkless no disabled forkless
    } {
        $primary config set forkless-policy $policy repl-diskless-sync $diskless rdb-key-save-delay 200
        start_server [list overrides [concat $replica_opts [list repl-diskless-load $load]]] {
            set replica [srv 0 client]
            $replica select 0
            test "RDMA replication: $policy, diskless=$diskless, load=$load uses $method and catches up" {
                set start [$primary get counter]
                $replica replicaof $ip $rdma_port
                wait_for_condition 200 25 {
                    [status $primary rdb_current_bgsave_type] eq $method
                } else {fail "Expected $method save"}
                $primary set ephemeral abc
                $primary del ephemeral
                $primary incr counter
                wait_for_sync $replica 200 50
                # Catch up on the buffered stream before issuing another write.
                wait_for_ofs_sync $primary $replica
                assert_equal [expr {$start + 1}] [$replica get counter]
                $primary incr counter
                $primary set large-incremental [string repeat "$policy-$load" 16000]
                wait_for_ofs_sync $primary $replica
                assert_equal [expr {$start + 2}] [$replica get counter]
                assert_equal [$primary debug digest] [$replica debug digest]
            }
            test "RDMA replication: $policy, diskless=$diskless, load=$load partially resynchronizes" {
                $replica replicaof $ip $rdma_port
                wait_for_sync $replica 200 50
                set full [status $primary sync_full]
                set partial [status $primary sync_partial_ok]
                assert_equal 1 [$primary client kill type replica]
                $primary incr counter
                wait_for_condition 200 50 {
                    [status $primary sync_partial_ok] > $partial
                } else {fail "Expected a partial resync"}
                wait_for_sync $replica
                wait_for_ofs_sync $primary $replica
                assert_equal $full [status $primary sync_full]
                assert_equal [$primary debug digest] [$replica debug digest]
            }
        }
    }
    $primary config set forkless-policy prefer-forkless repl-diskless-sync yes rdb-key-save-delay 300
    start_server [list overrides [concat $replica_opts [list bind-source-addr $ip]]] {
        set replica [srv 0 client]
        test "RDMA replication rejects a conflicting transport and recovers from a refused connection" {
            assert_error {*immutable*} {$replica config set rdma-replication no}
            assert_error {*mutually exclusive*} {$replica config set tls-replication yes}
            set loglines [count_log_lines 0]
            $replica replicaof $ip $tcp_port
            wait_for_log_messages 0 {"*Error condition on socket for SYNC*" "*Unable to connect to PRIMARY*"} $loglines 100 50
            assert_equal down [status $replica master_link_status]
            $replica replicaof no one
        }
        test "RDMA replication retries after disconnect during forkless full sync" {
            set full [status $primary sync_full]
            $replica replicaof $ip $rdma_port
            wait_for_condition 200 25 {
                [status $primary rdb_current_bgsave_type] eq "forkless"
            } else {fail "Forkless save did not start"}
            assert_equal 1 [$primary client kill type replica]
            $primary incr counter
            wait_for_sync $replica 300 50
            wait_for_ofs_sync $primary $replica
            assert {[status $primary sync_full] >= $full + 2}
            assert_equal [$primary debug digest] [$replica debug digest]
        }
    }

    $primary config set repl-timeout 2
    start_server [list overrides $replica_opts] {
        set replica [srv 0 client]
        test "Stalled RDMA replica times out and can synchronize again" {
            $replica replicaof $ip $rdma_port
            wait_for_condition 200 25 {
                [status $primary rdb_current_bgsave_type] eq "forkless"
            } else {fail "Forkless save did not start"}
            pause_process [srv 0 pid]
            assert_equal PONG [$primary ping]
            $primary incr counter
            wait_for_condition 150 50 {
                [status $primary connected_slaves] == 0
            } else {fail "Stalled replica was not dropped"}
            resume_process [srv 0 pid]
            wait_for_sync $replica 300 50
            wait_for_ofs_sync $primary $replica
            assert_equal [$primary debug digest] [$replica debug digest]
        }
    }

    $primary config set port $tcp_port repl-timeout 60 repl-diskless-sync-delay 5 repl-diskless-sync-max-replicas 2
    start_server [list overrides $replica_opts] {
        set rdma_replica [srv 0 client]
        start_server {} {
            set tcp_replica [srv 0 client]
            test "TCP and RDMA replicas share a forkless full sync and receive subsequent writes" {
                set saves [count_log_message -2 "forkless-save: beginning save to replicas"]
                $rdma_replica replicaof $ip $rdma_port
                $tcp_replica replicaof [srv -2 host] $tcp_port
                wait_for_condition 200 25 {
                    [status $primary rdb_current_bgsave_type] eq "forkless"
                } else {fail "Forkless save did not start"}
                $primary incr counter
                wait_for_sync $rdma_replica 300 50
                wait_for_sync $tcp_replica 300 50
                $primary incr counter
                assert_equal 2 [$primary wait 2 5000]
                assert_equal [expr {$saves + 1}] [count_log_message -2 "forkless-save: beginning save to replicas"]
                foreach replica [list $tcp_replica $rdma_replica] {
                    assert_equal [$primary debug digest] [$replica debug digest]
                }
            }
        }
    }
}

start_server [list overrides [concat $options {io-threads 4 io-threads-always-active yes}]] {
    set primary [srv 0 client]
    start_server {overrides {rdma-replication yes rdma-rx-size 65536 save {}}} {
        test "Threaded RDMA replication preserves incremental data across window renewals" {
            r replicaof $ip $rdma_port
            wait_for_sync r
            set full [status $primary sync_full]
            set partial [status $primary sync_partial_ok]
            set writer [valkey_deferring_client -1]
            for {set i 0} {$i < 256} {incr i} {
                $writer rpush updates [string repeat [format %04x $i] 1024]
            }
            $writer wait 1 5000
            for {set i 1} {$i <= 256} {incr i} {assert_equal $i [$writer read]}
            assert_equal 1 [$writer read]
            $writer close
            assert_equal [$primary debug digest] [r debug digest]
            assert_equal $full [status $primary sync_full]
            assert_equal $partial [status $primary sync_partial_ok]
        }
    }
}

# Each node has a TCP listener on loopback and an RDMA listener on the fabric.
foreach transport {tcp rdma} {
    set p_port [find_available_port $::baseport $::portcount]
    set r_port [find_available_port $::baseport $::portcount]
    set use_rdma [expr {$transport eq "rdma" ? "yes" : "no"}]
    start_server [list overrides [concat $options [list bind $::host rdma-port $p_port]]] {
        set primary [srv 0 client]
        set tcp_port [srv 0 port]
        start_server [list overrides [concat $options [list rdma-port $r_port rdma-replication $use_rdma]]] {
            if {$transport eq "rdma"} {
                r replicaof $ip $p_port
            } else {
                r replicaof $::host $tcp_port
            }
            wait_for_sync r
            r client capa redirect
            test "Standalone redirect selects the client transport with $transport replication" {
                assert_error "REDIRECT $::host:$tcp_port" {r set redirect-test 1}
                set cli [list $::VALKEY_CLI_BIN --rdma --raw -h $ip -p $r_port]
                set reply [exec {*}$cli << "CLIENT CAPA REDIRECT\nSET redirect-test 1\n"]
                assert_equal [list OK "REDIRECT $ip:$p_port"] [split [string trim $reply] "\n"]
            }
            if {$transport eq "rdma"} {
                test "An RDMA replica drops the old TCP redirect when the primary stops advertising it" {
                    $primary config set port 0
                    set partial [status $primary sync_partial_ok]
                    assert_equal 1 [$primary client kill type replica]
                    wait_for_condition 100 50 {
                        [status $primary sync_partial_ok] > $partial
                    } else {fail "Expected a partial resync"}
                    assert_error {MASTERDOWN *} {r set redirect-test 1}
                }
            }
        }
    }
}

foreach mode {automatic explicit force no-rdma-port changed-rdma-port tcp-source unknown-rdma-address} {
    set primary_rdma_port [find_available_port $::baseport $::portcount]
    set replica_rdma_port 0
    if {$mode ne "no-rdma-port"} {
        set replica_rdma_port [find_available_port $::baseport $::portcount]
    }
    set failover_opts [concat $options {rdma-replication yes}]
    start_server [list overrides [concat $failover_opts [list rdma-port $primary_rdma_port]]] {
        set primary [srv 0 client]
        set wildcard [expr {[string first : $ip] < 0 ? "*" : "::*"}]
        set target_opts [list rdma-port $replica_rdma_port replica-announce-ip $::host]
        if {$mode eq "automatic"} {lappend target_opts rdma-bind $wildcard}
        if {$mode in {tcp-source unknown-rdma-address}} {
            lappend target_opts rdma-replication no
        }
        start_server [list overrides [concat $failover_opts $target_opts]] {
            set replica [srv 0 client]
            set replica_tcp_port [srv 0 port]
            test "RDMA FAILOVER uses the target RDMA endpoint ($mode)" {
                $primary set before-failover initial
                if {$mode in {tcp-source unknown-rdma-address}} {
                    $replica replicaof $::host [srv -1 port]
                } else {
                    $replica replicaof $ip $primary_rdma_port
                }
                wait_for_sync $replica
                assert_equal 1 [$primary wait 1 5000]
                assert_match "*port=$replica_tcp_port,state=online,*" [status $primary slave0]

                if {$mode eq "unknown-rdma-address"} {
                    # The TCP link no longer identifies a concrete RDMA listener address.
                    $replica config set rdma-bind $wildcard
                    $primary incr after-rebind
                    assert_equal 1 [$primary wait 1 5000]
                }
                if {$mode in {no-rdma-port unknown-rdma-address}} {
                    assert_error {*advertise*compatible replication endpoint*} {$primary failover}
                    assert_error {*advertise*compatible replication endpoint*} {$primary failover to $::host $replica_tcp_port}
                    assert_equal no-failover [status $primary master_failover_state]
                    assert_equal OK [$primary set after-rejection writable]
                } else {
                    switch $mode {
                        automatic { $primary failover timeout 5000 }
                        tcp-source { $primary failover to $::host $replica_tcp_port timeout 5000 }
                        explicit {
                            set blocked [valkey_deferring_client -1]
                            $blocked client capa redirect
                            $blocked read
                            $blocked blpop absent 0
                            wait_for_blocked_clients_count 1 100 10 -1
                            $primary failover to $::host $replica_tcp_port timeout 5000
                        }
                        changed-rdma-port {
                            set partial [status $primary sync_partial_ok]
                            set replica_rdma_port [find_available_port $::baseport $::portcount]
                            $replica config set rdma-port $replica_rdma_port
                            $primary set after-port-change updated
                            assert_equal 1 [$primary wait 1 5000]
                            assert_equal $partial [status $primary sync_partial_ok]
                            $primary failover to $::host $replica_tcp_port timeout 5000
                        }
                        force {
                            # Queue one more write with periodic ACKs disabled, so FORCE
                            # takes the timeout path and uses the saved reverse endpoint.
                            $replica debug pause-cron 1
                            $primary set before-force unacknowledged
                            set loglines [count_log_lines -1]
                            $primary failover to $::host $replica_tcp_port timeout 4000 force
                            assert_equal 1 [$primary client kill type replica]
                            # The replacement connection advertises its new port before PSYNC is rejected.
                            set replica_rdma_port [find_available_port $::baseport $::portcount]
                            $replica config set rdma-port $replica_rdma_port
                            $replica debug pause-cron 0
                            wait_for_log_messages 0 {"*Can't SYNC while failing over*"} 0 100 50
                            wait_for_log_messages -1 {"*time out exceeded, failing over.*"} $loglines 150 50
                        }
                    }
                    wait_for_condition 100 100 {
                        [status $primary master_failover_state] eq "no-failover" &&
                        [lindex [$replica role] 0] eq "master"
                    } else {fail "RDMA failover did not finish"}
                    wait_for_sync $primary
                    assert_equal $ip [status $primary master_host]
                    assert_equal $replica_rdma_port [status $primary master_port]
                    if {$mode eq "explicit"} {
                        assert_error "REDIRECT $::host:$replica_tcp_port" {$blocked read}
                        $blocked close
                    }
                    $replica set after-failover confirmed
                    assert_equal 1 [$replica wait 1 5000]
                    assert_equal confirmed [$primary get after-failover]
                }
            }
        }
    }
}
