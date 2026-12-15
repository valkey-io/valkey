# Full-sync streaming compression: end-to-end coverage across disk-based,
# diskless, and dual-channel full sync, both replica load paths, negative cases
# (truncation, corruption, premature EOF, non-capable cohorts), and byte
# accounting. Cohort policy: replicas parked in one BGSAVE wait are split by their
# negotiated wire codec into separate rounds, so a mixed group runs compressed and
# plaintext rounds side by side instead of downgrading the whole group to plaintext.

# --- helpers --------------------------------------------------------------

proc rdb_is_compressed {client} {
    set header [read_binary_file_prefix [server_rdb_path $client] 3]
    return [expr {$header eq "VCS"}]
}

proc rdb_compression_codec {client} {
    binary scan [read_binary_file_prefix [server_rdb_path $client] 5] cu* bytes
    return [lindex $bytes 4]
}

set ::fullsync_zstd_supported 0

# Compressible, multi-type dataset so a streaming frame is actually produced.
proc populate_compressible_dataset {client prefix {n 300}} {
    $client flushall
    for {set i 0} {$i < $n} {incr i} {
        $client set "${prefix}:str:$i" [string repeat "${prefix}:payload:$i " 16]
    }
    $client rpush "${prefix}:list" a b c d e f g h
    $client sadd "${prefix}:set" alpha beta gamma delta
    $client zadd "${prefix}:zset" 1 one 2 two 3 three 4 four
    $client hset "${prefix}:hash" f1 v1 f2 [string repeat "${prefix}:hashval " 8]
    $client xadd "${prefix}:stream" * f1 s1 f2 [string repeat "${prefix}:streamval " 4]
    $client xadd "${prefix}:stream" * f1 s2 f2 tail
}

# Wait for the link up, then assert digests match. Generous 300x100 budget for
# slow/shared primaries and the macOS timing fix for the delay-based piggyback tests.
proc assert_replica_synced {primary replica {tag ""}} {
    wait_for_condition 300 100 {
        [status $replica master_link_status] eq "up"
    } else {
        fail "replica link not up after full sync $tag"
    }
    assert_equal [$primary debug digest] [$replica debug digest] "replica digest mismatch after full sync $tag"
}

# Single-shot fake primary (tests/helpers/fake_primary.tcl): answers the handshake,
# announces $announce bytes, sends $payload, closes. Returns {pid port}.
proc start_fake_primary {payload announce} {
    set payload_file [tmpfile fake-primary-payload]
    write_binary_file $payload_file $payload
    set port [find_available_port $::baseport $::portcount]
    set pid [exec [info nameofexecutable] tests/helpers/fake_primary.tcl $port $payload_file $announce &]
    wait_for_condition 50 50 {
        [ping_server 127.0.0.1 $port]
    } else {
        fail "Failed to start fake primary"
    }
    return [list $pid $port]
}

# Park both replicas in WAIT_BGSAVE_START together: a slow manual BGSAVE
# occupies the RDB child slot (syncCommand defers to replicationCron), so the
# following round deterministically splits both waiters into cohorts by their
# negotiated wire codec. Resetting the delay lets that round run fast.
proc park_replicas_for_grouped_bgsave {primary replica1 replica2 primary_host primary_port} {
    $primary config set rdb-key-save-delay 5000
    assert_match {*Background saving started*} [$primary bgsave]
    wait_for_condition 200 10 {
        [status $primary rdb_bgsave_in_progress] eq 1
    } else {
        $primary config set rdb-key-save-delay 0
        fail "manual BGSAVE did not start"
    }

    $replica1 replicaof $primary_host $primary_port
    $replica2 replicaof $primary_host $primary_port
    wait_for_condition 200 10 {
        [status $primary connected_slaves] == 2 &&
        [status $primary rdb_bgsave_in_progress] eq 1
    } else {
        $primary config set rdb-key-save-delay 0
        fail "both replicas did not register before manual BGSAVE finished (grouping not achieved)"
    }

    $primary config set rdb-key-save-delay 0
}

# ============================================================================
# Disk-based full sync: ONE shared primary fixture. rdbcompression is MODIFIABLE,
# so each test sets its mode and repopulates its own prefix; the compression-off
# test restores the fixture default (lz4) at its end for later shared tests.
# Replicas are per-test nested start_servers because their repl-compression
# settings control which codec capabilities they advertise.
# ============================================================================

start_server {tags {"repl rdb-compression external:skip needs:debug"} overrides {save "" enable-debug-command local}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]
    set ::fullsync_zstd_supported [config_value_supported $primary rdbcompression zstd]

    $primary config set repl-diskless-sync no
    $primary config set rdbcompression lz4
    $primary config set rdb-del-sync-files no

    # Routing matrix: the primary serves a full sync disk-based when the negotiated
    # wire codec equals its on-disk (rdbcompression) whole-stream codec, sending
    # dump.rdb verbatim in that codec; otherwise it diverts to diskless in the wire
    # codec, leaving dump.rdb untouched (no-clobber is asserted in
    # rdb-compression.tcl). The wire codec is pinned via repl-compression on both
    # ends (negotiation itself is covered in repl-compression.tcl; the replica-side
    # handling of the received stream by the transcode matrix below). A swapdb
    # replica keeps the assertions on the primary's decision and dump.rdb.
    #   {rdbcompression wire target}
    set routing_matrix {
        {no   no   disk}
        {lz4  lz4  disk}
        {zstd zstd disk}
        {no   lz4  diskless}
        {lz4  no   diskless}
        {lz4  zstd diskless}
        {zstd lz4  diskless}
    }
    foreach case $routing_matrix {
        lassign $case rdbcompr wire target
        if {($rdbcompr eq "zstd" || $wire eq "zstd") && !$::fullsync_zstd_supported} continue
        test "Full sync with rdbcompression $rdbcompr + wire $wire routes to $target" {
            $primary config set rdbcompression $rdbcompr
            $primary config set repl-compression $wire
            populate_compressible_dataset $primary "route-$rdbcompr-$wire"

            start_server [list overrides [list save "" enable-debug-command local \
                                              repl-compression $wire repl-diskless-load swapdb]] {
                set replica [srv 0 client]
                set primary_loglines [count_log_lines -1]
                $replica replicaof $primary_host $primary_port
                assert_replica_synced $primary $replica "($rdbcompr/$wire -> $target)"

                if {$target eq "disk"} {
                    wait_for_log_messages -1 {"*Starting BGSAVE for SYNC with target: disk*"} \
                        $primary_loglines 50 100
                    # dump.rdb was produced by the disk-based sync, in rdbcompression.
                    if {$rdbcompr eq "no"} {
                        assert_equal 0 [rdb_is_compressed $primary]
                    } else {
                        assert_equal 1 [rdb_is_compressed $primary]
                        assert_equal [dict get {lz4 1 zstd 2} $rdbcompr] [rdb_compression_codec $primary]
                    }
                } else {
                    wait_for_log_messages -1 {"*Starting BGSAVE for SYNC with target: replicas sockets*"} \
                        $primary_loglines 50 100
                }
                $replica replicaof no one
            }
        }
    }

    # Regression: a size-framed ($<len>, no EOF mark) compressed disk RDB, loaded
    # directly from the socket via replicaLoadPrimaryRDBFromSocket. Decompression
    # was once gated on the EOF mark (usemark), so the VCS frame was read as a raw
    # RDB ("Wrong signature ... VCS"), causing an infinite resync loop.
    start_server {overrides {save "" enable-debug-command local repl-compression lz4 repl-diskless-load swapdb}} {
        set replica [srv 0 client]

        test {Disk-based compressed full sync is decompressed on a diskless-load (swapdb) replica} {
            $primary config set rdbcompression lz4
            $primary config set repl-compression lz4
            populate_compressible_dataset $primary "diskmaster"
            set replica_loglines [count_log_lines 0]

            $replica replicaof $primary_host $primary_port
            assert_replica_synced $primary $replica "(disk-master, diskless-load swapdb)"

            assert_equal 1 [rdb_is_compressed $primary]
            # Socket decode path logs "from primary"; match it so a file load cannot satisfy this.
            wait_for_log_messages 0 {"*Loading compressed RDB (algo=lz4) from primary*"} $replica_loglines 50 100

            $primary set diskmaster:post "after-sync"
            wait_for_value_to_propagate_to_replica $primary $replica diskmaster:post

            $replica replicaof no one
        }
    }

    if {$::fullsync_zstd_supported} {
        start_server {overrides {save "" enable-debug-command local repl-compression lz4}} {
            set replica [srv 0 client]

            test {ZSTD primary negotiates down to LZ4 for an LZ4-only replica} {
                $primary config set rdbcompression zstd
                $primary config set repl-compression zstd
                populate_compressible_dataset $primary "zstd-to-lz4"
                set primary_loglines [count_log_lines -1]

                $replica replicaof $primary_host $primary_port
                assert_replica_synced $primary $replica "(zstd primary, lz4-only replica)"

                # The lz4-only replica cannot decode zstd, so the wire codec
                # negotiates down to lz4 (the strongest it accepts) rather than
                # dropping to plaintext. rdbcompression (zstd) differs from the lz4
                # wire, so the sync is diskless and dump.rdb stays zstd.
                wait_for_log_messages -1 {"*target: replicas sockets*compression: lz4*"} \
                    $primary_loglines 50 100

                $replica replicaof no one
            }
        }
    }
}

# Mixed disk group: force both replicas to park in WAIT_BGSAVE_START together so
# the cohort-split decision is exercised directly. A slow manual BGSAVE occupies
# the RDB child slot; a disk replica can't start its own BGSAVE (syncCommand
# defers to replicationCron), so both park. The cron then splits them by their
# negotiated wire codec into two rounds: the capable replica gets a disk-based
# round in the on-disk codec (rdbcompression == its wire codec), the incompatible
# one a diskless round. So the capable replica keeps compression instead of being
# downgraded, and dump.rdb stays in the on-disk codec. Two rounds are asserted via
# the "Starting BGSAVE for SYNC" delta.

start_server {tags {"repl rdb-compression external:skip needs:debug"} overrides {save "" enable-debug-command local}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]

    $primary config set repl-diskless-sync no
    $primary config set rdb-del-sync-files no

    set grouped_cases {
        {lz4 lz4 no}
    }
    if {$::fullsync_zstd_supported} {
        lappend grouped_cases {zstd zstd lz4}
    }
    foreach grouped_case $grouped_cases {
        lassign $grouped_case selected_mode capable_mode incompatible_mode
        $primary config set rdbcompression $selected_mode
        $primary config set repl-compression $selected_mode
        # Enough keys so the manual BGSAVE stays alive for both replicas to register.
        populate_compressible_dataset $primary "$selected_mode-group" 800

        start_server [list overrides [list save "" enable-debug-command local repl-compression $capable_mode]] {
            set capable [srv 0 client]

            start_server [list overrides [list save "" enable-debug-command local repl-compression $incompatible_mode]] {
                set incompatible [srv 0 client]

                test "[string toupper $selected_mode] mixed cohort splits into a compressed and a plaintext round" {
                    # One round == one "Starting BGSAVE for SYNC" in the primary log.
                    # srv -2 is the primary inside this doubly-nested scope.
                    set rounds_before [count_log_message -2 {Starting BGSAVE for SYNC}]
                    set sockets_before [count_log_message -2 {target: replicas sockets}]
                    set compr_before [count_log_message -2 "target: disk using: .*compression: $selected_mode"]

                    park_replicas_for_grouped_bgsave \
                        $primary $capable $incompatible $primary_host $primary_port

                    assert_replica_synced $primary $capable "($selected_mode capable)"
                    assert_replica_synced $primary $incompatible "($selected_mode incompatible)"

                    # The cohort splits by negotiated wire codec: a disk-based round
                    # in $selected_mode for the capable replica, and a diskless round
                    # for the incompatible one whose wire codec mismatches the on-disk
                    # file. The capable replica keeps compression instead of being
                    # downgraded, and dump.rdb stays in $selected_mode.
                    assert_equal 2 [expr {[count_log_message -2 {Starting BGSAVE for SYNC}] - $rounds_before}]
                    assert_equal 1 [expr {[count_log_message -2 "target: disk using: .*compression: $selected_mode"] - $compr_before}]
                    assert_equal 1 [expr {[count_log_message -2 {target: replicas sockets}] - $sockets_before}]
                    assert_equal 1 [rdb_is_compressed $primary]
                    assert_equal [dict get {lz4 1 zstd 2} $selected_mode] [rdb_compression_codec $primary]

                    $incompatible replicaof no one
                    $capable replicaof no one
                }
            }
        }
    }
}

# A replica without EOF capability cannot be served a diskless sync, so when its
# negotiated wire codec differs from the on-disk (rdbcompression) whole-stream
# codec the full sync is rejected rather than clobbering dump.rdb with the wrong
# format. A throwaway client sends a bare SYNC (advertising no capabilities) and
# reads the raw reply, so a future change that stops rejecting fails the match
# cleanly instead of switching the client into replica mode.
start_server {tags {"repl rdb-compression external:skip"} overrides {save ""}} {
    test {Full sync without EOF capability is rejected when rdbcompression uses a whole-stream codec} {
        r config set rdbcompression lz4
        set rd [valkey_client]
        $rd readraw 1
        assert_match "-ERR Replica without EOF capability*" [$rd sync]
        $rd close
    }
}

# ============================================================================
# Piggyback (in-flight BGSAVE join): all four quadrants of (running save
# format) x (joiner negotiated codec). A joiner attaches only when its
# negotiated wire codec equals the running save's codec; otherwise it waits and
# gets its own round. The running save's codec follows the primary's
# repl-compression (gated by the trigger's capability), and the joiner's wire
# codec follows the primary's repl-compression gated by the joiner's capability,
# advertised from its repl-compression at handshake time. rdb-key-save-delay
# 13000 (~2s over 155 keys x 13ms: above one PSYNC round trip, under
# wait_for_sync's ~5s budget on slow runners) keeps the save in flight while the
# joiner arrives. Each case runs under both forkless policies: a forkless save
# writes the same file, so it must gate joiners the same way.
# ============================================================================

start_server {tags {"repl rdb-compression external:skip needs:debug"} overrides {save "" enable-debug-command local forkless-infrastructure-enabled yes}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]

    $primary config set repl-diskless-sync no
    $primary config set rdb-del-sync-files no

    start_server {overrides {save "" enable-debug-command local repl-compression lz4}} {
        set trigger [srv 0 client]

        start_server {overrides {save "" enable-debug-command local repl-compression lz4}} {
            set joiner [srv 0 client]

            foreach {policy method} {require-fork fork prefer-forkless forkless} {
                foreach {name rdbcompr primary_repl joiner_repl should_join expected_compressed} {
                    "plain save, non-capable joiner attaches"      yes no  no  1 0
                    "plain save, capable joiner attaches"          yes no  lz4 1 0
                    "compressed save, non-capable joiner diverts"  lz4 lz4 no  0 1
                    "compressed save, capable joiner attaches"     lz4 lz4 lz4 1 1
                } {
                    set label [expr {$method eq "fork" ? "" : " ($method)"}]
                    test "Piggyback$label: $name" {
                        with_cleanup {
                            $primary config set forkless-policy $policy
                            $primary config set rdbcompression $rdbcompr
                            $primary config set repl-compression $primary_repl
                            $joiner config set repl-compression $joiner_repl
                            $primary config set rdb-key-save-delay 13000
                            populate_compressible_dataset $primary piggy 150
                            set primary_loglines [count_log_lines -2]

                            $trigger replicaof $primary_host $primary_port
                            set codec [expr {$rdbcompr eq "lz4" ? "lz4" : "none"}]
                            wait_for_log_messages -2 [list "*target: disk*compression: $codec*method: $method*"] \
                                $primary_loglines 50 100

                            $joiner replicaof $primary_host $primary_port
                            if {$should_join} {
                                wait_for_log_messages -2 {"*Waiting for end of BGSAVE for SYNC*"} \
                                    $primary_loglines 50 100
                                # Prove the joiner piggybacked onto the running save rather than
                                # triggering a second BGSAVE round: the primary is -2 in this
                                # doubly-nested start_server scope, so neither the attach-refusal
                                # nor the next-save-wait message must appear.
                                verify_no_log_message -2 "*Can't attach the replica to the current BGSAVE*" $primary_loglines
                                verify_no_log_message -2 "*Waiting for next BGSAVE for SYNC*" $primary_loglines
                            } else {
                                wait_for_log_messages -2 {"*Can't attach the replica to the current BGSAVE*"} \
                                    $primary_loglines 50 100
                            }

                            $primary config set rdb-key-save-delay 0
                            assert_replica_synced $primary $trigger "($name, trigger)"
                            assert_replica_synced $primary $joiner "($name, joiner)"
                            assert_equal $expected_compressed [rdb_is_compressed $primary]
                        } {
                            $primary config set rdb-key-save-delay 0
                            $joiner replicaof no one
                            $trigger replicaof no one
                        }
                    }
                }
            }
        }
    }
}

# ============================================================================
# Cross-cutting transfer-path coverage: disk-receive (BIO) load, dual-channel,
# diskless payload compression, and byte-accounting. Diskless compression is
# deliberately enabled with repl-compression while rdbcompression is disabled.
# ============================================================================

tags {"repl external:skip"} {

# --- dual-channel: ONE shared primary fixture ------------------------------
# The byte-accounting test raises repl-diskless-sync-delay and
# repl-diskless-sync-max-replicas (both MODIFIABLE) at its start and restores them
# at its end so the shared primary stays neutral for the other tests.

start_server {overrides {save "" rdbcompression no repl-compression lz4 repl-diskless-sync yes repl-diskless-sync-delay 0 dual-channel-replication-enabled yes}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]

    # Both load paths under dual-channel: disabled -> RDB to disk (BIO), rdbLoad()
    # decompresses; swapdb -> load compressed payload from the socket (also exercises
    # LZ4 capability advertising in the dual-channel handshake).
    foreach load_mode {disabled swapdb} {
        test "Dual-channel + compression full sync delivers identical data (repl-diskless-load $load_mode)" {
            set primary_loglines [count_log_lines 0]
            populate_compressible_dataset $primary "dc-$load_mode"

            start_server [list overrides [list save "" rdbcompression lz4 repl-compression lz4 repl-diskless-load $load_mode dual-channel-replication-enabled yes]] {
                set replica [srv 0 client]
                set replica_loglines [count_log_lines 0]
                $replica replicaof $primary_host $primary_port

                assert_replica_synced $primary $replica "(dual-channel $load_mode)"

                wait_for_log_messages -1 {"*using: dual-channel*"} $primary_loglines 50 100
                wait_for_log_messages -1 {"*target: replicas sockets*compression: lz4*"} $primary_loglines 50 100
                # swapdb loads inline from the socket ("from primary"); disabled loads from the received file.
                if {$load_mode eq "swapdb"} {
                    wait_for_log_messages 0 {"*Loading compressed RDB (algo=lz4) from primary*"} $replica_loglines 50 100
                } else {
                    wait_for_log_messages 0 {"*Loading compressed RDB (algo=lz4) from *.rdb*"} $replica_loglines 50 100
                }

                $replica replicaof no one
            }
        }
    }

    # Aggregate output accounting: one BGSAVE serving TWO dual-channel replicas
    # writes the payload to both sockets from a single connset, so
    # total_net_repl_output_bytes must cover both. Old single-stream accounting
    # reported ~half and fails the >=75% check below. Needs the delay window + 2-replica cap (restored at the end).
    test {Dual-channel diskless full sync counts output bytes across all sockets} {
        $primary config set repl-diskless-sync-delay 1000
        $primary config set repl-diskless-sync-max-replicas 2
        populate_compressible_dataset $primary agg 2000

        start_server {overrides {save "" repl-compression lz4 repl-diskless-load swapdb dual-channel-replication-enabled yes}} {
            set replica1 [srv 0 client]

            start_server {overrides {save "" repl-compression lz4 repl-diskless-load swapdb dual-channel-replication-enabled yes}} {
                set replica2 [srv 0 client]

                # Attach both within the delay window so one BGSAVE groups both channels into one connset.
                set rounds_before [count_log_message -2 {Starting BGSAVE for SYNC}]
                $primary config resetstat
                $replica1 replicaof $primary_host $primary_port
                $replica2 replicaof $primary_host $primary_port

                assert_replica_synced $primary $replica1 "(agg r1)"
                assert_replica_synced $primary $replica2 "(agg r2)"

                # One grouped BGSAVE served both: precondition for the aggregation to be exercised.
                assert_equal 1 [expr {[count_log_message -2 {Starting BGSAVE for SYNC}] - $rounds_before}]

                # The child reports per-connset output bytes over the child-info pipe,
                # which the parent drains asynchronously after link-up. Wait for that
                # to land before sampling the counters.
                wait_for_condition 50 100 {
                    [status $primary total_net_repl_output_bytes] > 0
                } else {
                    fail "primary did not aggregate dual-channel output bytes"
                }

                set out [status $primary total_net_repl_output_bytes]
                set in1 [status $replica1 total_net_repl_input_bytes]
                set in2 [status $replica2 total_net_repl_input_bytes]
                set total_in [expr {$in1 + $in2}]

                assert_morethan $in1 0
                assert_morethan $in2 0
                # Lower bound catches old single-stream (~half) accounting; upper bound guards double-counting.
                assert {$out >= $total_in * 0.75}
                assert {$out <= $total_in * 1.25}

                $replica2 replicaof no one
                $replica1 replicaof no one
            }
        }

        # Restore the fixture defaults for the shared dual-channel primary.
        $primary config set repl-diskless-sync-delay 0
        $primary config set repl-diskless-sync-max-replicas 0
    }
}

# --- ordinary diskless: ONE shared primary fixture -------------------------
# Shared by the receive-to-disk (disabled) and direct-socket-load (swapdb) tests;
# replicas differ only in repl-diskless-load so they stay per-test.

start_server {overrides {save "" rdbcompression no repl-compression lz4 repl-diskless-sync yes repl-diskless-sync-delay 0}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]

    set diskless_compression_modes {lz4}
    if {$::fullsync_zstd_supported} {
        lappend diskless_compression_modes zstd
    }

    # disabled: replica copies the payload to a temp file, then rdbLoad() auto-decompresses.
    foreach mode $diskless_compression_modes {
        test "[string toupper $mode] disk-receive (repl-diskless-load disabled) loads a diskless compressed save" {
            $primary config set repl-compression $mode
            set primary_loglines [count_log_lines 0]
            populate_compressible_dataset $primary "$mode-diskrecv"

            start_server [list overrides [list save "" rdbcompression $mode repl-compression $mode repl-diskless-load disabled]] {
                set replica [srv 0 client]
                set replica_loglines [count_log_lines 0]
                $replica replicaof $primary_host $primary_port

                assert_replica_synced $primary $replica "($mode disk-receive)"

                wait_for_log_messages -1 {"*target: replicas sockets*"} $primary_loglines 50 100
                wait_for_log_messages -1 [list "*target: replicas sockets*compression: $mode*"] \
                    $primary_loglines 50 100
                # Path B: disabled load reads from the received file; match
                # "from <file>.rdb", not "from primary".
                wait_for_log_messages 0 [list "*Loading compressed RDB (algo=$mode) from *.rdb*"] \
                    $replica_loglines 50 100

                $replica replicaof no one
            }
        }
    }

    # The VCS payload uses the selected codec while the $EOF:<mark> framing
    # stays uncompressed, so transfer boundaries are unchanged.
    foreach mode $diskless_compression_modes {
        test "[string toupper $mode] diskless full sync loads directly from the socket" {
            $primary config set repl-compression $mode
            set primary_loglines [count_log_lines 0]
            populate_compressible_dataset $primary "$mode-diskless"

            start_server [list overrides [list save "" repl-compression $mode repl-diskless-load swapdb]] {
                set replica [srv 0 client]
                set replica_loglines [count_log_lines 0]
                $replica replicaof $primary_host $primary_port

                assert_replica_synced $primary $replica "($mode diskless swapdb)"
                wait_for_log_messages -1 {"*target: replicas sockets*"} $primary_loglines 50 100
                wait_for_log_messages -1 [list "*target: replicas sockets*compression: $mode*"] \
                    $primary_loglines 50 100
                wait_for_log_messages 0 [list "*Loading compressed RDB (algo=$mode) from primary*"] \
                    $replica_loglines 50 100

                $primary set "$mode-diskless:post" after
                wait_for_value_to_propagate_to_replica $primary $replica "$mode-diskless:post"
                $replica replicaof no one
            }
        }
    }

}

# Forkless full sync honors repl-compression on both targets, like fork: a
# diskless round streams the cohort's codec, and a disk round sends a dump.rdb
# that the forkless save wrote in rdbcompression (equal to the wire codec, or the
# sync would divert to diskless). total_forks proves which method ran. The
# replica loads on-empty-db: a swapdb replica lacks inline replication and would
# make forkless fall back to fork.
start_server {tags {"repl rdb-compression external:skip"} overrides {save "" forkless-infrastructure-enabled yes repl-diskless-sync-delay 0 rdb-del-sync-files no}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]

    set modes {lz4}
    if {$::fullsync_zstd_supported} {
        lappend modes zstd
    }

    foreach {policy method} {require-fork fork prefer-forkless forkless} {
        foreach mode $modes {
            foreach {diskless target} {yes "replicas sockets" no disk} {
                test "[string toupper $mode] full sync to $target with forkless-policy $policy uses $method" {
                    $primary config set forkless-policy $policy
                    $primary config set repl-diskless-sync $diskless
                    $primary config set rdbcompression $mode
                    $primary config set repl-compression $mode
                    populate_compressible_dataset $primary "fl-$mode-$diskless"

                    start_server [list overrides [list save "" repl-compression $mode repl-diskless-load on-empty-db]] {
                        set replica [srv 0 client]
                        set primary_loglines [count_log_lines -1]
                        set replica_loglines [count_log_lines 0]
                        set forks [s -1 total_forks]
                        $replica replicaof $primary_host $primary_port

                        assert_replica_synced $primary $replica "($mode $target $policy)"
                        wait_for_log_messages -1 [list "*target: $target*compression: $mode*method: $method*"] \
                            $primary_loglines 50 100
                        wait_for_log_messages 0 [list "*Loading compressed RDB (algo=$mode)*"] \
                            $replica_loglines 50 100
                        if {$method eq "forkless"} {
                            assert_equal $forks [s -1 total_forks]
                        } else {
                            assert_morethan [s -1 total_forks] $forks
                        }
                        if {$diskless eq "no"} {
                            assert_equal [dict get {lz4 1 zstd 2} $mode] [rdb_compression_codec $primary]
                        }

                        $primary set "fl-$mode-$diskless:post" after
                        wait_for_value_to_propagate_to_replica $primary $replica "fl-$mode-$diskless:post"
                        $replica replicaof no one
                    }
                }
            }
        }
    }
}

# A forkless socket sync renders the RDB header (aux fields, functions) and tail
# on the main thread into buffers, which the bg thread then writes through the
# stream codec. Those strings must follow the save's sampled settings, as on the
# fork path: no per-string LZF inside an lz4 frame. A disk-load replica with
# rdbcompression no writes the decoded RDB plain, so the library code must
# appear in its dump.rdb verbatim.
start_server {tags {"repl rdb-compression external:skip"} overrides {save "" forkless-infrastructure-enabled yes repl-diskless-sync yes repl-diskless-sync-delay 0 rdbcompression yes repl-compression lz4}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]
    set code "#!lua name=hdrlib\n-- [string repeat {compressible } 64]\nserver.register_function('hdrf', function() return 1 end)"
    $primary function load $code
    $primary set hdr:key value

    foreach {policy method} {require-fork fork prefer-forkless forkless} {
        test "LZ4 diskless full sync with forkless-policy $policy does not LZF-compress header strings" {
            $primary config set forkless-policy $policy
            start_server [list overrides [list save "3600 1000000000" rdbcompression no \
                                              repl-compression lz4 repl-diskless-load disabled]] {
                set replica [srv 0 client]
                set primary_loglines [count_log_lines -1]
                $replica replicaof $primary_host $primary_port
                assert_replica_synced $primary $replica "($policy)"
                wait_for_log_messages -1 [list "*target: replicas sockets*compression: lz4*method: $method*"] \
                    $primary_loglines 50 100
                assert_equal [$primary function list withcode] [$replica function list withcode]

                set fd [open [server_rdb_path $replica] rb]
                set rdb [read $fd]
                close $fd
                assert_morethan_equal [string first $code $rdb] 0 "library code is not stored verbatim in the synced RDB"
                $replica replicaof no one
            }
        }
    }
}

# Transcode matrix: doing a disk-based load, the replica writes dump.rdb in its
# own rdbcompression codec, transcoding the received full-sync stream when the
# wire codec differs (verbatim / decode / encode / recode). `framing` selects the
# receive path exercised: eof = diskless ($EOF-marked), size = disk-based
# ($<len>). The replica's dump.rdb must end up in the `disk` codec and the data
# must load (a bad recomputed CRC64 on a plaintext target would fail the load). A
# non-empty save point keeps the synced dump.rdb so its format can be inspected.
proc assert_replica_dump {client codec} {
    set path [file join [lindex [$client config get dir] 1] dump.rdb]
    if {$codec eq "no"} {
        assert_equal "VALKEY" [string range [read_binary_file_prefix $path 6] 0 5]
    } else {
        binary scan [read_binary_file_prefix $path 7] cu* bytes
        # V C S / version / codec id / reserved / RDB stream kind.
        assert_equal [list 86 67 83 1 [dict get {lz4 1 zstd 2} $codec] 0 1] $bytes
    }
}

start_server {tags {"repl external:skip"} overrides {save ""}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]

    #   {wire disk framing}
    set transcode_matrix {
        {lz4  lz4  size}
        {lz4  no   size}
        {lz4  no   eof}
        {no   lz4  eof}
        {no   zstd size}
        {zstd lz4  size}
        {lz4  zstd eof}
        {zstd zstd size}
    }
    foreach case $transcode_matrix {
        lassign $case wire disk framing
        if {($wire eq "zstd" || $disk eq "zstd") && !$::fullsync_zstd_supported} continue
        test "Disk-receive transcodes a $framing-framed $wire wire to a $disk dump.rdb" {
            if {$framing eq "eof"} {
                $primary config set repl-diskless-sync yes
                $primary config set repl-diskless-sync-delay 0
                $primary config set rdbcompression no
                $primary config set repl-compression $wire
            } else {
                $primary config set repl-diskless-sync no
                $primary config set rdbcompression $wire
                $primary config set repl-compression $wire
                $primary config set rdb-del-sync-files no
            }
            populate_compressible_dataset $primary "xcode-$wire-$disk-$framing"
            $primary set xcode:key value

            start_server [list overrides [list save "3600 1000000000" rdbcompression $disk \
                                              repl-compression $wire repl-diskless-load disabled]] {
                set replica [srv 0 client]
                $replica replicaof $primary_host $primary_port
                assert_replica_synced $primary $replica "($wire -> $disk, $framing)"
                assert_replica_dump $replica $disk
                if {$wire eq $disk && $framing eq "size"} {
                    # Verbatim disk-based: the replica copies the primary's RDB
                    # byte-for-byte (a re-encode would produce a different frame).
                    set primary_rdb [server_rdb_path $primary]
                    set replica_rdb [server_rdb_path $replica]
                    assert_equal 1 [files_are_identical $primary_rdb $replica_rdb] \
                        "primary and replica dump.rdb differ ([file size $primary_rdb] vs [file size $replica_rdb] bytes)"
                }
                assert_equal [$primary dbsize] [$replica dbsize]
                assert_equal value [$replica get xcode:key]
                $replica replicaof no one
            }
        }
    }
}

# Checksum interaction: a compressed diskless full sync loads under rdbchecksum no.
# Isolated because rdbchecksum is an immutable startup-only override.

start_server {overrides {save "" rdbcompression no repl-compression lz4 repl-diskless-sync yes repl-diskless-sync-delay 0 rdbchecksum no}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]

    test {Compressed diskless full sync loads with rdbchecksum no on the primary} {
        assert_equal "no" [lindex [$primary config get rdbchecksum] 1]
        set primary_loglines [count_log_lines 0]
        populate_compressible_dataset $primary "cksum-off"

        start_server {overrides {save "" rdbcompression lz4 repl-compression lz4 repl-diskless-load disabled}} {
            set replica [srv 0 client]
            set replica_loglines [count_log_lines 0]
            $replica replicaof $primary_host $primary_port

            assert_replica_synced $primary $replica "(checksum off)"

            wait_for_log_messages -1 {"*target: replicas sockets*compression: lz4*"} $primary_loglines 50 100
            # Disabled load reads from the received file; match "from <file>.rdb", not "from primary".
            wait_for_log_messages 0 {"*Loading compressed RDB (algo=lz4) from *.rdb*"} $replica_loglines 50 100

            $replica replicaof no one
        }
    }
}

# Mid-transfer link drop on a compressed diskless full sync: swapdb's inline
# socket decompressor (replicaLoadPrimaryRDBFromSocket TRUNCATED path) sees a clean
# EOF before the LZ4 frame end. That is recoverable truncation, NOT corruption, so
# the replica must survive, retry, and resync. Determinism: compression finishes
# almost instantly, so stretch the child with a per-key save delay over a large
# dataset; watch the replica log (not INFO) since it is blocked in the synchronous load.

start_server {overrides {save "" rdbcompression no repl-compression lz4 repl-diskless-sync yes repl-diskless-sync-delay 0}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]

    test {Compressed diskless full sync recovers from a mid-transfer link drop (truncation, not corruption)} {
        populate_compressible_dataset $primary "trunc" 2000
        set sync_full_before [status $primary sync_full]

        start_server {overrides {save "" repl-compression lz4 repl-diskless-load swapdb}} {
            set replica [srv 0 client]
            set replica_loglines [count_log_lines 0]

            # 5ms/key over ~2000 keys keeps the compressed stream in flight long enough to interrupt.
            $primary config set rdb-key-save-delay 5000

            $replica replicaof $primary_host $primary_port

            # Catch the replica once it starts the inline socket decode (the TRUNCATED
            # path under test); the log line is emitted at decode start.
            wait_for_log_messages 0 {"*Loading compressed RDB*"} $replica_loglines 300 100

            # Kill the in-flight transfer so the stream reader hits a clean EOF mid-frame.
            # The ~5s remaining load window dwarfs the detect-and-kill latency.
            $primary client kill type replica

            $primary config set rdb-key-save-delay 0

            assert_equal {PONG} [$replica ping]

            # Retries and converges on a clean resync (reconnect driven by the cron, ~1s).
            assert_replica_synced $primary $replica "(truncation recovery)"

            # Interrupted attempt + retry each count one full sync, proving the kill landed mid-transfer.
            assert {[status $primary sync_full] >= $sync_full_before + 2}

            # The interrupted transfer was handled as a recoverable load failure, not a
            # crash or corruption abort (no panic/assertion below).
            assert {[count_log_message 0 "Loading compressed RDB"] >= 1}
            assert {[count_log_message 0 "Failed trying to load the PRIMARY synchronization DB"] >= 1}
            assert_equal 0 [count_log_message 0 "=== ASSERTION FAILED ==="]
            assert {[count_log_message 0 "REPLICA sync: Finished with success"] >= 1}

            $primary set trunc:post "after-recovery"
            wait_for_value_to_propagate_to_replica $primary $replica trunc:post

            $replica replicaof no one
        }
    }
}
# Mixed diskless cohort (one capable, one not) splits into two rounds by negotiated
# wire codec: the capable replica gets a compressed diskless round, the non-capable
# one a plaintext diskless round, so the capable replica keeps compression. A slow
# manual BGSAVE occupies the child slot so both replicas park in WAIT_BGSAVE_START
# together, exercising the split deterministically.
start_server {overrides {save "" rdbcompression no repl-compression lz4 repl-diskless-sync yes repl-diskless-sync-delay 0}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]

    # Enough keys so the manual BGSAVE stays alive for both replicas to register.
    populate_compressible_dataset $primary mixed-diskless 800

    start_server {overrides {save "" repl-compression lz4 repl-diskless-load swapdb}} {
        set replica_capable [srv 0 client]

        start_server {overrides {save "" repl-compression no repl-diskless-load swapdb}} {
            set replica_plain [srv 0 client]

            test {Mixed diskless cohort splits into a compressed and a plaintext round} {
                set rounds_before [count_log_message -2 {Starting BGSAVE for SYNC}]
                set sockets_before [count_log_message -2 {target: replicas sockets}]
                set compr_before [count_log_message -2 {target: replicas sockets using: .*compression: lz4}]

                park_replicas_for_grouped_bgsave $primary $replica_capable $replica_plain $primary_host $primary_port

                assert_replica_synced $primary $replica_capable "(mixed diskless capable)"
                assert_replica_synced $primary $replica_plain "(mixed diskless plain)"

                # Two rounds, both diskless, exactly one compressed: the cohort
                # split by negotiated wire codec into a compressed round (capable)
                # and a plaintext round (non-capable).
                assert_equal 2 [expr {[count_log_message -2 {Starting BGSAVE for SYNC}] - $rounds_before}]
                assert_equal 2 [expr {[count_log_message -2 {target: replicas sockets}] - $sockets_before}]
                assert_equal 1 [expr {[count_log_message -2 {target: replicas sockets using: .*compression: lz4}] - $compr_before}]

                $replica_plain replicaof no one
                $replica_capable replicaof no one
            }
        }
    }
}

# Fake-primary negative coverage for the size-framed compressed socket load. A
# complete VCS/LZ4 stream is captured from a throwaway server's dump.rdb (SAVE with
# rdbcompression lz4 writes a full VCS stream), then replayed by fake_primary.tcl
# with a controlled bulk header and payload. The fake primary is plain TCP, so skip under TLS.

if {!$::tls} {

# Capture a complete compressed stream once for all fake-primary tests.
set compressed_payload ""
start_server {overrides {save "" rdbcompression lz4}} {
    set src [srv 0 client]
    for {set i 0} {$i < 32} {incr i} {
        $src set src:key:$i [string repeat "srcval:$i " 8]
    }
    $src save
    set src_dump [server_rdb_path $src]
    set compressed_payload [read_binary_file $src_dump]
    assert_equal "VCS" [string range $compressed_payload 0 2]
}

# Recoverable outcomes share one replica. Each test clears the dataset and
# counters, then always detaches and stops its fake primary.

start_server {overrides {save "" rdbcompression lz4 repl-diskless-load swapdb}} {
    set replica [srv 0 client]

    # Both size-framing mismatches decode a complete frame but fail the
    # consumed-equals-announced check: either fewer bytes arrive than announced,
    # or trailing bytes remain after the frame boundary.
    set padded_payload "$compressed_payload[string repeat J 100]"
    foreach {name payload announced_size} [list \
        "stream ends before the announced size" \
            $compressed_payload [expr {[string length $compressed_payload] + 100}] \
        "trailing bytes remain inside the announced size" \
            $padded_payload [string length $padded_payload] \
    ] {
        test "Compressed socket load fails when $name" {
            set fake_pid ""
            with_cleanup {
                $replica replicaof no one
                $replica flushall
                $replica config resetstat
                set replica_loglines [count_log_lines 0]
                lassign [start_fake_primary $payload $announced_size] fake_pid fake_port

                $replica replicaof 127.0.0.1 $fake_port
                wait_for_log_messages 0 {"*ended before the announced transfer size*"} \
                    $replica_loglines 100 100

                assert_equal {PONG} [$replica ping]
                assert_equal 0 [$replica dbsize]
            } {
                $replica replicaof no one
                if {$fake_pid ne ""} {catch {exec kill $fake_pid}}
            }
        }
    }

    # Complete frame with the exact announced size: the load succeeds and input
    # accounting must count every encoded wire byte: total_net_repl_input_bytes ==
    # N + "$<N>\r\n" bulk header. Tight enough to catch a lost footer.
    test {Compressed socket load counts exactly the encoded wire bytes on a successful load} {
        set fake_pid ""
        with_cleanup {
            $replica replicaof no one
            $replica flushall
            $replica config resetstat
            set n [string length $compressed_payload]
            lassign [start_fake_primary $compressed_payload $n] fake_pid fake_port

            $replica replicaof 127.0.0.1 $fake_port
            wait_for_condition 100 100 {
                [$replica dbsize] > 0
            } else {
                fail "replica did not load the compressed payload"
            }
            # Stop before the dropped link (fake primary closed) can reconnect.
            $replica replicaof no one

            # Bulk header "$<N>\r\n" = 1 ('$') + digits(N) + 2 ("\r\n").
            set meta [expr {3 + [string length $n]}]
            set expected [expr {$n + $meta}]
            set got [status $replica total_net_repl_input_bytes]
            assert_equal $expected $got \
                "net-input $got != N $n + bulk header $meta (expected $expected)"
        } {
            $replica replicaof no one
            if {$fake_pid ne ""} {catch {exec kill $fake_pid}}
        }
    }

    # Announce N but send a truncated prefix and close: the load fails before the
    # frame end, but residual wire bytes must be counted first. Truncation is
    # recoverable, so the replica survives; input == bytes sent + "$<N>\r\n" header.
    test {Compressed socket load counts every wire byte received on a failing (truncated) transfer} {
        set fake_pid ""
        with_cleanup {
            $replica replicaof no one
            $replica flushall
            $replica config resetstat
            set full_len [string length $compressed_payload]
            set bytes_sent [expr {$full_len / 2}]
            set truncated [string range $compressed_payload 0 [expr {$bytes_sent - 1}]]
            set announce $full_len

            set replica_loglines [count_log_lines 0]
            lassign [start_fake_primary $truncated $announce] fake_pid fake_port

            $replica replicaof 127.0.0.1 $fake_port
            wait_for_log_messages 0 {"*Failed trying to load the PRIMARY synchronization DB*"} \
                $replica_loglines 100 100

            # Stop retrying before reading stats to keep the accounting window clean.
            $replica replicaof no one
            assert_equal {PONG} [$replica ping]

            # "$<N>\r\n" bulk header = 1 ('$') + digits(N) + 2 ("\r\n").
            set meta [expr {3 + [string length $announce]}]
            set expected [expr {$bytes_sent + $meta}]
            set got [status $replica total_net_repl_input_bytes]
            assert_equal $expected $got \
                "net-input $got != bytes_sent $bytes_sent + bulk header $meta (expected $expected)"
        } {
            $replica replicaof no one
            if {$fake_pid ne ""} {catch {exec kill $fake_pid}}
        }
    }
}

# Corrupt compressed payloads: a flipped byte mid-frame (caught during parse) and a
# flipped last byte (checksum mismatch at frame finish) converge on the same fatal
# path. A corrupt diskless load is terminal (rdbReportError exits), so each variant runs in its own fresh replica.
test {Corrupted compressed stream (mid-frame and footer) aborts the diskless load} {
    foreach {label offset_expr} {
        mid-frame {[string length $compressed_payload] / 2}
        footer    {[string length $compressed_payload] - 1}
    } {
        start_server {overrides {save "" rdbcompression lz4 repl-diskless-load swapdb}} {
            set replica [srv 0 client]
            set corrupt_at [expr $offset_expr]
            assert {$corrupt_at > 8} ;# flip a byte well past the 7-byte VCS envelope
            binary scan [string index $compressed_payload $corrupt_at] c byte_val
            set corrupted [string replace $compressed_payload $corrupt_at $corrupt_at \
                               [binary format c [expr {$byte_val ^ 0xff}]]]
            lassign [start_fake_primary $corrupted [string length $corrupted]] fake_pid fake_port

            $replica replicaof 127.0.0.1 $fake_port

            wait_for_condition 100 100 {
                ![is_alive [srv 0 pid]]
            } else {
                fail "replica did not exit on a corrupt compressed stream ($label)"
            }
            set stdout [srv 0 stdout]
            assert_equal 1 [count_message_lines $stdout "Corrupt streaming-compressed RDB input"]
            assert_equal 1 [count_message_lines $stdout "Terminating server after rdb file reading failure."]
            catch {exec kill $fake_pid}
        }
    }
}

} ;# end !tls

} ;# end tags
