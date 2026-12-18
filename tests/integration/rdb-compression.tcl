source tests/support/aofmanifest.tcl

tags {"rdb-compression external:skip needs:debug"} {

proc dump_rdb_path {client} {
    return [file join [lindex [$client config get dir] 1] dump.rdb]
}

proc read_dump_rdb_header_bytes {client} {
    return [read_binary_file_prefix [dump_rdb_path $client] 8]
}

proc assert_rdb_file_envelope {path mode} {
    binary scan [read_binary_file_prefix $path 7] cu* bytes
    set codec [dict get {lz4 1 zstd 2} $mode]
    # V C S / envelope version / codec / reserved / RDB stream kind.
    assert_equal [list 86 67 83 1 $codec 0 1] $bytes
}

proc assert_rdb_envelope {client mode} {
    assert_rdb_file_envelope [dump_rdb_path $client] $mode
}

proc assert_lz4_file_checksum_flags {path expected} {
    set vcs_envelope_size 7
    set lz4_frame_magic_size 4
    set frame_flg_offset [expr {$vcs_envelope_size + $lz4_frame_magic_size}]
    binary scan [read_binary_file_prefix $path [expr {$frame_flg_offset + 1}]] cu* bytes
    # LZ4 frame magic 0x184D2204 is stored in little-endian byte order.
    assert_equal [list 4 34 77 24] [lrange $bytes $vcs_envelope_size [expr {$frame_flg_offset - 1}]]
    set frame_flg [lindex $bytes $frame_flg_offset]
    # LZ4 Frame Format FLG bits 4 and 2 enable block and content checksums.
    set has_block_checksum [expr {($frame_flg & 0x10) != 0}]
    set has_content_checksum [expr {($frame_flg & 0x04) != 0}]
    assert_equal $expected $has_block_checksum
    assert_equal $expected $has_content_checksum
}

proc assert_zstd_file_checksum_flag {path expected} {
    # The Zstd frame descriptor follows the seven-byte VCS envelope and
    # four-byte frame magic; bit 2 declares a content checksum.
    set frame_descriptor_offset 11
    binary scan [read_binary_file_prefix $path [expr {$frame_descriptor_offset + 1}]] cu* bytes
    assert_equal [list 86 67 83 1 2 0 1] [lrange $bytes 0 6]
    assert_equal [list 40 181 47 253] [lrange $bytes 7 10]
    set frame_descriptor [lindex $bytes $frame_descriptor_offset]
    assert_equal $expected [expr {($frame_descriptor & 0x04) != 0}]
}

proc assert_rdb_file_checksum_flags {path mode expected} {
    if {$mode eq "zstd"} {
        assert_zstd_file_checksum_flag $path $expected
    } else {
        assert_lz4_file_checksum_flags $path $expected
    }
}

proc assert_rdb_checksum_flags {client mode expected} {
    assert_rdb_file_checksum_flags [dump_rdb_path $client] $mode $expected
}

set ::rdbcompression_zstd_supported 0
set ::rdbcompression_modes {lz4}

# Deterministic dataset in several types, with values well above the 20-byte
# per-string LZF threshold, so the sizes of different saves are comparable.
proc populate_compressible_dataset {} {
    for {set i 0} {$i < 200} {incr i} {
        r set "string:$i" [string repeat "value:$i " 64]
    }
    for {set i 0} {$i < 10} {incr i} {
        for {set j 0} {$j < 50} {incr j} {
            r rpush "list:$i" [string repeat "item:$j " 8]
            r hset "hash:$i" "field:$j" [string repeat "value:$j " 8]
            r sadd "set:$i" "member:$j"
            r zadd "zset:$i" $j "member:$j"
        }
    }
}

# Run a BGSAVE under the given forkless-policy and check that it really used the
# expected method, so a silent fallback to fork cannot pass a forkless test.
proc bgsave_with_policy {policy bgsave_type} {
    r config set forkless-policy $policy
    assert_match {*Background saving started*} [r bgsave]
    waitForBgsave r
    assert_equal $bgsave_type [s rdb_last_bgsave_type]
    assert_equal ok [s rdb_last_bgsave_status]
}

proc temp_rdb_files {client} {
    set dir [lindex [$client config get dir] 1]
    return [glob -nocomplain -directory $dir temp-*.rdb]
}

# Decode a whole-stream compressed RDB with the codec's command line tool and
# return the logical RDB. Skips the test only when the tool is missing or
# cannot decode a known-valid frame; once the tool works, failing to decode
# the server's frame fails the test.
proc decode_compressed_rdb_file {path mode} {
    if {[auto_execok $mode] eq ""} {
        skip "$mode command line tool is not installed"
    }
    # "VALKEY probe" with the checksums the server writes: LZ4 block and
    # content checksums, Zstd content checksum.
    set probe_hex [dict get {
        lz4 04224d187440bd0c00008056414c4b45592070726f62651c6a1c3a000000001c6a1c3a
        zstd 28b52ffd240c61000056414c4b45592070726f626569cc7c64
    } $mode]
    set probe_frame [tmpfile rdb-probe-frame]
    write_binary_file $probe_frame [binary format H* $probe_hex]
    set incompatible [catch {exec $mode -q -d -c $probe_frame} probe]
    file delete $probe_frame
    if {$incompatible || $probe ne "VALKEY probe"} {
        skip "$mode command line tool cannot decode a known-valid frame: $probe"
    }

    set frame [tmpfile rdb-frame]
    set logical [tmpfile rdb-logical]
    # Strip the 7-byte VCS envelope to get a standard LZ4 or Zstd frame.
    write_binary_file $frame [string range [read_binary_file $path] 7 end]
    set failed [catch {exec $mode -q -d -c $frame > $logical} err]
    set data [read_binary_file $logical]
    file delete $frame $logical
    if {$failed} {
        fail "$mode command line tool cannot decode the RDB frame: $err"
    }
    return $data
}

start_server {overrides {save "" enable-debug-command local forkless-infrastructure-enabled yes}} {
    set ::rdbcompression_zstd_supported [config_value_supported r rdbcompression zstd]
    if {$::rdbcompression_zstd_supported} {
        lappend ::rdbcompression_modes zstd
    }

    test {DUMP and RESTORE remain independent of whole-RDB compression} {
        r config set rdbcompression lz4
        set dump_value [string repeat "dump-restore-value " 100]
        r set dump-restore:key $dump_value
        set serialized [r dump dump-restore:key]
        assert_not_equal "VCS" [string range $serialized 0 2]
        r del dump-restore:key
        assert_equal "OK" [r restore dump-restore:key 0 $serialized]
        assert_equal $dump_value [r get dump-restore:key]
    }

    foreach mode $::rdbcompression_modes {
        test "RDB save and load round-trip with [string toupper $mode] compression" {
            r config set rdbcompression $mode
            r flushall
            createComplexDataset r 1000

            set digest [debug_digest]
            assert_equal "OK" [r save]
            assert_rdb_envelope r $mode
            assert_rdb_checksum_flags r $mode 1
            set loglines [count_log_lines 0]
            assert_equal "OK" [r debug reload nosave]
            verify_log_message 0 "*Logical RDB CRC64 skipped for streaming-compressed input*" $loglines
            r config rewrite
            restart_server 0 true false

            assert_equal $mode [lindex [r config get rdbcompression] 1]
            assert_equal $digest [debug_digest]
        }

        test "Empty [string toupper $mode]-compressed RDB saves and loads correctly" {
            r config set rdbcompression $mode
            r flushall

            assert_equal 0 [r dbsize]
            assert_equal "OK" [r save]
            r config rewrite
            assert_rdb_envelope r $mode

            restart_server 0 true false

            assert_equal $mode [lindex [r config get rdbcompression] 1]
            assert_equal 0 [r dbsize]
        }
    }

    test {RDB files load across compression configuration modes} {
        set compression_cases {
            yes yes VALKEY
            no no VALKEY
            lz4 lzf VCS
            lzf lz4 VALKEY
        }
        if {$::rdbcompression_zstd_supported} {
            lappend compression_cases \
                zstd lz4 VCS \
                lz4 zstd VCS \
                no zstd VALKEY
        }
        foreach {save_mode load_mode expected_header} $compression_cases {
            set detail "RDB saved with $save_mode and loaded with $load_mode"
            r config set rdbcompression $save_mode
            r flushall
            createComplexDataset r 1000
            set digest [debug_digest]

            assert_equal "OK" [r save]
            set actual_header [string range [read_dump_rdb_header_bytes r] 0 [expr {[string length $expected_header] - 1}]]
            assert_equal $expected_header $actual_header $detail
            r config set rdbcompression $load_mode
            r config rewrite
            restart_server 0 true false

            assert_equal $load_mode [lindex [r config get rdbcompression] 1] $detail
            assert_equal $digest [debug_digest] $detail
        }
    }

    foreach {policy bgsave_type} {require-fork fork prefer-forkless forkless} {
        foreach mode $::rdbcompression_modes {
            test "Changing compression config during active $mode $bgsave_type BGSAVE does not affect the in-flight save" {
                r config set forkless-policy $policy
                r config set rdbcompression $mode
                r config set rdb-key-save-delay 10000
                with_cleanup {
                    r flushall
                    for {set i 0} {$i < 128} {incr i} {
                        r set "bgsave-race:$mode:$i" [string repeat "payload:$i " 128]
                    }
                    set digest [debug_digest]

                    assert_match {*Background saving started*} [r bgsave]
                    wait_for_condition 200 10 {
                        [s rdb_bgsave_in_progress] eq 1
                    } else {
                        fail "$mode BGSAVE did not start in time"
                    }
                    assert_equal $bgsave_type [s rdb_current_bgsave_type]

                    # The save must keep the codec it started with.
                    r config set rdbcompression yes

                    wait_for_condition 500 10 {
                        [s rdb_bgsave_in_progress] eq 0
                    } else {
                        fail "$mode BGSAVE did not finish in time"
                    }
                    r config set rdb-key-save-delay 0

                    assert_equal ok [s rdb_last_bgsave_status]
                    assert_equal "yes" [lindex [r config get rdbcompression] 1]
                    assert_rdb_envelope r $mode
                    assert_equal "OK" [r debug reload nosave]
                    assert_equal $digest [debug_digest]

                    assert_equal "OK" [r save]
                    assert_equal "VALKEY" [string range [read_dump_rdb_header_bytes r] 0 5]
                } {
                    catch {r config set rdb-key-save-delay 0}
                    catch {r config set rdbcompression yes}
                    catch {r config set forkless-policy require-fork}
                }
            }
        }
    }

    # Per-string LZF is sampled at save start too: turning it off mid-save must
    # not leave the rest of the keyspace uncompressed.
    foreach {policy bgsave_type} {require-fork fork prefer-forkless forkless} {
        test "Disabling rdbcompression during an active $bgsave_type BGSAVE keeps per-string LZF" {
            r config set forkless-policy $policy
            with_cleanup {
                r flushall
                for {set i 0} {$i < 128} {incr i} {
                    r set "lzf-race:$i" [string repeat "payload:$i " 128]
                }
                set digest [debug_digest]
                r config set rdbcompression no
                assert_equal "OK" [r save]
                set plain_size [file size [dump_rdb_path r]]
                r config set rdbcompression yes
                assert_equal "OK" [r save]
                set lzf_size [file size [dump_rdb_path r]]
                assert {$lzf_size * 4 < $plain_size}

                r config set rdb-key-save-delay 10000
                assert_match {*Background saving started*} [r bgsave]
                wait_for_condition 200 10 {
                    [s rdb_bgsave_in_progress] eq 1
                } else {
                    fail "BGSAVE did not start in time"
                }
                assert_equal $bgsave_type [s rdb_current_bgsave_type]
                r config set rdbcompression no
                wait_for_condition 500 10 {
                    [s rdb_bgsave_in_progress] eq 0
                } else {
                    fail "BGSAVE did not finish in time"
                }
                r config set rdb-key-save-delay 0
                assert_equal ok [s rdb_last_bgsave_status]

                # Close to the LZF size, far below the plain one.
                set size [file size [dump_rdb_path r]]
                assert {$size * 2 < $lzf_size + $plain_size}
                assert_equal "OK" [r debug reload nosave]
                assert_equal $digest [debug_digest]
            } {
                catch {r config set rdb-key-save-delay 0}
                catch {r config set rdbcompression yes}
                catch {r config set forkless-policy require-fork}
            }
        }
    }

    foreach {policy bgsave_type} {require-fork fork prefer-forkless forkless} {
        test "$bgsave_type BGSAVE honors every rdbcompression mode" {
            set sizes [dict create]
            with_cleanup {
                foreach mode [list no yes lzf {*}$::rdbcompression_modes] {
                    r config set rdbcompression $mode
                    r flushall
                    populate_compressible_dataset
                    set digest [debug_digest]

                    bgsave_with_policy $policy $bgsave_type
                    if {$mode in {lz4 zstd}} {
                        assert_rdb_envelope r $mode
                        assert_rdb_checksum_flags r $mode 1
                    } else {
                        assert_equal "VALKEY" [string range [read_dump_rdb_header_bytes r] 0 5]
                    }
                    dict set sizes $mode [file size [dump_rdb_path r]]

                    assert_equal "OK" [r debug reload nosave]
                    assert_equal $digest [debug_digest] "$mode digest"
                }
                foreach mode [list yes lzf {*}$::rdbcompression_modes] {
                    assert_lessthan [dict get $sizes $mode] [dict get $sizes no] "$mode size"
                }
                # Whole-stream codecs must beat per-string LZF on this dataset.
                foreach mode $::rdbcompression_modes {
                    assert_lessthan [dict get $sizes $mode] [dict get $sizes lzf] "$mode size"
                }
            } {
                catch {r config set rdbcompression yes}
                catch {r config set forkless-policy require-fork}
            }
        }

        foreach mode $::rdbcompression_modes {
            test "Empty dataset $mode $bgsave_type BGSAVE saves and loads correctly" {
                r config set rdbcompression $mode
                r flushall
                with_cleanup {
                    bgsave_with_policy $policy $bgsave_type
                    assert_rdb_envelope r $mode
                    assert_equal "OK" [r debug reload nosave]
                    assert_equal 0 [r dbsize]
                } {
                    catch {r config set rdbcompression yes}
                    catch {r config set forkless-policy require-fork}
                }
            }

            # The loader and valkey-check-rdb skip the logical CRC64 of
            # compressed input, so decode the frame to check its trailer.
            test "$mode $bgsave_type BGSAVE writes a zero CRC64 trailer inside the frame" {
                r config set rdbcompression $mode
                r flushall
                with_cleanup {
                    populate_compressible_dataset
                    bgsave_with_policy $policy $bgsave_type
                    assert_rdb_envelope r $mode
                    set logical [decode_compressed_rdb_file [dump_rdb_path r] $mode]
                    assert_equal "VALKEY" [string range $logical 0 5]
                    # RDB_OPCODE_EOF followed by an all-zero CRC64.
                    assert_equal "\xff[string repeat \x00 8]" [string range $logical end-8 end]
                } {
                    catch {r config set rdbcompression yes}
                    catch {r config set forkless-policy require-fork}
                }
            }
        }

        foreach abort {cancel flushall} {
            test "lz4 $bgsave_type BGSAVE aborted by [string toupper $abort] leaves dump.rdb and no temp file" {
                r config set rdbcompression lz4
                with_cleanup {
                    r flushall
                    populate_compressible_dataset
                    bgsave_with_policy $policy $bgsave_type
                    set original [read_binary_file [dump_rdb_path r]]

                    r config set rdb-key-save-delay 100000
                    assert_match {*Background saving started*} [r bgsave]
                    assert_equal 1 [s rdb_bgsave_in_progress]
                    assert_equal $bgsave_type [s rdb_current_bgsave_type]
                    if {$abort eq "cancel"} {
                        assert_equal {Background saving cancelled} [r bgsave cancel]
                    } else {
                        r flushall
                    }
                    wait_for_condition 50 100 {
                        [s rdb_bgsave_in_progress] == 0 && [temp_rdb_files r] eq {}
                    } else {
                        fail "aborted BGSAVE did not clean up: [temp_rdb_files r]"
                    }
                    assert_equal $original [read_binary_file [dump_rdb_path r]]
                } {
                    catch {r config set rdb-key-save-delay 0}
                    catch {r config set rdbcompression yes}
                    catch {r config set forkless-policy require-fork}
                }
            }
        }
    }

    test {valkey-check-rdb validates an lz4 forkless BGSAVE} {
        r config set rdbcompression lz4
        r flushall
        with_cleanup {
            populate_compressible_dataset
            bgsave_with_policy prefer-forkless forkless
            set result [exec $::VALKEY_CHECK_RDB_BIN [dump_rdb_path r] --stats --format info]
            assert_match {*RDB looks OK!*} $result
            assert_match {*Logical RDB CRC64 skipped for streaming-compressed input*} $result
            assert_match {*type.string.keys.total:200*} $result
        } {
            catch {r config set rdbcompression yes}
            catch {r config set forkless-policy require-fork}
        }
    }

    test {Invalid compression config is rejected} {
        set previous [lindex [r config get rdbcompression] 1]
        assert_error {*argument(s) must be one of the following: no, yes, lzf, lz4, zstd*} {
            r config set rdbcompression snappy
        }
        assert_equal $previous [lindex [r config get rdbcompression] 1]
    }

    test {ZSTD compression config is rejected when unsupported} {
        if {$::rdbcompression_zstd_supported} {
            skip "zstd is supported by this build"
        }
        assert_error {*Zstandard compression is not available in this build*} {
            r config set rdbcompression zstd
        }
    }

    foreach mode $::rdbcompression_modes {
        test "Truncated $mode frame is rejected on load even when checksum validation is bypassed" {
            r config set rdbcompression $mode
            r flushall
            set noisy_payload [randstring 4096 4096 alpha]
            for {set i 0} {$i < 32} {incr i} {
                r set "partial:$mode:$i" "${noisy_payload}:$i"
            }

            assert_equal "OK" [r save]
            set rdbfile [dump_rdb_path r]
            assert_rdb_envelope r $mode
            set original [read_binary_file $rdbfile]

            with_cleanup {
                write_binary_file $rdbfile [string range $original 0 [expr {[string length $original] / 2}]]

                set failed [catch {r debug reload nosave} err]
                assert_equal 1 $failed
                assert_match "*Error trying to load the RDB*" $err

                r debug set-skip-checksum-validation 1
                set failed [catch {r debug reload nosave} err]
                assert_equal 1 $failed
                assert_match "*Error trying to load the RDB*" $err
            } {
                catch {r debug set-skip-checksum-validation 0}
                write_binary_file $rdbfile $original
            }
        }
    }

    foreach mode $::rdbcompression_modes {
        test "[string toupper $mode] compressed RDB detects a content checksum mismatch and allows bypass" {
            r config set rdbcompression $mode
            assert_equal "yes" [lindex [r config get rdbchecksum] 1]
            r flushall
            for {set i 0} {$i < 100} {incr i} {
                r set "$mode-footer:$i" [string repeat "payload$i " 100]
            }

            r save
            set rdbfile [dump_rdb_path r]
            set original [read_binary_file $rdbfile]

            with_cleanup {
                set checksum_offset [expr {[string length $original] - 1}]
                binary scan [string index $original $checksum_offset] cu checksum_byte
                set mutated [string replace $original $checksum_offset $checksum_offset \
                    [binary format c [expr {$checksum_byte ^ 1}]]]
                write_binary_file $rdbfile $mutated

                set failed [catch {r debug reload nosave} err]
                assert_equal 1 $failed
                assert_match "*Error trying to load the RDB*" $err

                set loglines [count_log_lines 0]
                r debug set-skip-checksum-validation 1
                assert_equal "OK" [r debug reload nosave]
                verify_log_message 0 "*Logical RDB CRC64 skipped for streaming-compressed input*" $loglines
                assert_equal [string repeat "payload10 " 100] [r get "$mode-footer:10"]
            } {
                catch {r debug set-skip-checksum-validation 0}
                write_binary_file $rdbfile $original
            }
        }
    }

    test {RDB loader rejects incompatible VCS envelope fields without changing data} {
        r config set rdbcompression lz4
        r flushall
        r set incompatible-envelope:key [string repeat "payload " 100]

        assert_equal "OK" [r save]
        set digest [debug_digest]
        set rdbfile [dump_rdb_path r]
        set original [read_binary_file $rdbfile]

        with_cleanup {
            foreach case {
                {version 3 2}
                {codec 4 127}
                {reserved-byte 5 1}
                {stream-kind 6 127}
            } {
                lassign $case field offset value
                set mutated [string replace $original $offset $offset [binary format c $value]]
                write_binary_file $rdbfile $mutated
                set loglines [count_log_lines 0]

                set failed [catch {r debug reload nosave} err]
                assert_equal 1 $failed "VCS $field should be rejected"
                assert_match "*Error trying to load the RDB*" $err
                verify_log_message 0 "*Invalid or unsupported RDB stream envelope*" $loglines
                assert_equal $digest [debug_digest]
            }
        } {
            write_binary_file $rdbfile $original
        }
    }

    foreach mode $::rdbcompression_modes {
        test "RDB loader ignores trailing data after a $mode frame like a plain RDB" {
            r config set rdbcompression $mode
            r flushall
            r set trailing-data:key value
            assert_equal "OK" [r save]

            set rdbfile [dump_rdb_path r]
            set original [read_binary_file $rdbfile]

            with_cleanup {
                write_binary_file $rdbfile "${original}trailing-data"
                assert_equal "OK" [r debug reload nosave]
                assert_equal value [r get trailing-data:key]
            } {
                write_binary_file $rdbfile $original
            }
        }
    }

    foreach mode $::rdbcompression_modes {
        test "$mode compressed RDB detects corruption in its compressed stream" {
            r config set rdbcompression $mode
            r flushall
            for {set i 0} {$i < 100} {incr i} {
                r set "corrupt:$mode:$i" [string repeat "testdata$i " 100]
            }

            assert_equal "OK" [r save]

            set rdbfile [dump_rdb_path r]
            set original [read_binary_file $rdbfile]
            set pos [expr {[string length $original] / 2}]
            binary scan [string index $original $pos] cu value
            set mutated [string replace $original $pos $pos [binary format c [expr {$value ^ 1}]]]

            with_cleanup {
                write_binary_file $rdbfile $mutated
                set failed [catch {r debug reload nosave} err]
                assert_equal 1 $failed
                assert_match "*Error trying to load the RDB*" $err
            } {
                write_binary_file $rdbfile $original
            }
        }
    }

}

start_server {overrides {save "" enable-debug-command local rdbchecksum no forkless-infrastructure-enabled yes}} {
    foreach mode $::rdbcompression_modes {
        test "rdbchecksum controls [string toupper $mode] frame checksums" {
            r config set rdbcompression $mode
            r flushall
            for {set i 0} {$i < 50} {incr i} {
                r set "$mode-nocksum:$i" [string repeat "data$i " 100]
            }

            r save
            assert_rdb_envelope r $mode
            assert_rdb_checksum_flags r $mode 0
            set digest [debug_digest]
            set loglines [count_log_lines 0]
            assert_equal "OK" [r debug reload nosave]
            verify_log_message 0 "*Logical RDB CRC64 skipped for streaming-compressed input*" $loglines

            restart_server 0 true false
            assert_equal $digest [debug_digest]
            assert_equal [string repeat "data10 " 100] [r get "$mode-nocksum:10"]
        }
    }

    foreach {policy bgsave_type} {require-fork fork prefer-forkless forkless} {
        foreach mode $::rdbcompression_modes {
            test "rdbchecksum controls [string toupper $mode] frame checksums of a $bgsave_type BGSAVE" {
                r config set rdbcompression $mode
                r flushall
                with_cleanup {
                    populate_compressible_dataset
                    set digest [debug_digest]

                    bgsave_with_policy $policy $bgsave_type
                    assert_rdb_envelope r $mode
                    assert_rdb_checksum_flags r $mode 0
                    assert_equal "OK" [r debug reload nosave]
                    assert_equal $digest [debug_digest]
                } {
                    catch {r config set forkless-policy require-fork}
                }
            }
        }
    }
}

# Each matrix row needs its own server because rdbchecksum is immutable.
#   {codec rdbchecksum}
set aof_rewrite_matrix {}
foreach mode $::rdbcompression_modes {
    lappend aof_rewrite_matrix [list $mode yes] [list $mode no]
}

foreach case $aof_rewrite_matrix {
    lassign $case mode checksum
    start_server [list overrides [list save "" appendonly yes aof-use-rdb-preamble yes \
                                      rdbcompression $mode rdbchecksum $checksum]] {
        test "AOF rewrite with [string toupper $mode] compression and rdbchecksum $checksum round-trips every load path" {
            r flushall
            r select 0
            set key_prefix "aof-$mode-$checksum"
            r set "$key_prefix:key" [string repeat "$key_prefix-value " 100]

            r bgrewriteaof
            waitForBgrewriteaof r

            set base_aof [get_base_aof_path r]
            assert {[file exists $base_aof]}
            assert_rdb_file_envelope $base_aof $mode
            assert_rdb_file_checksum_flags $base_aof $mode [expr {$checksum eq "yes"}]

            set dir [lindex [r config get dir] 1]
            set appenddirname [lindex [r config get appenddirname] 1]
            set appendfilename [lindex [r config get appendfilename] 1]
            set manifest [file join $dir $appenddirname $appendfilename$::manifest_suffix]
            assert_match "*All AOF files and manifest are valid*" [exec $::VALKEY_CHECK_AOF_BIN $manifest]

            # The decoder must stop at the compressed frame boundary so an
            # old-style AOF can continue with a RESP tail in the same file.
            set old_style_dir [file join $dir "compressed-preamble-$mode-$checksum"]
            set old_style_aof [file join $old_style_dir "appendonly.aof"]
            with_cleanup {
                file mkdir $old_style_dir
                set old_style_data [read_binary_file $base_aof]
                append old_style_data [formatCommand set "$key_prefix:old-style-tail" tail]
                write_binary_file $old_style_aof $old_style_data
                assert_match "*RDB preamble is OK, proceeding with AOF tail*is valid*" \
                    [exec $::VALKEY_CHECK_AOF_BIN $old_style_aof]

                # valkey-check-aof and the server have separate loading paths.
                # Verify that the server also resumes RESP parsing at exactly
                # the first byte after the compressed frame.
                set overrides [list dir $old_style_dir appendonly yes \
                                    aof-use-rdb-preamble yes save ""]
                start_server [list overrides $overrides keep_persistence true] {
                    r select 0
                    assert_equal [string repeat "$key_prefix-value " 100] [r get "$key_prefix:key"]
                    assert_equal tail [r get "$key_prefix:old-style-tail"]
                }
            } {
                file delete -force $old_style_dir
            }

            # Keep data in the incremental AOF too, so restart covers both files.
            r set "$key_prefix:incremental" tail
            set digest [debug_digest]

            restart_server 0 true false
            r select 0
            assert_equal $digest [debug_digest]
            assert_equal [string repeat "$key_prefix-value " 100] [r get "$key_prefix:key"]
            assert_equal tail [r get "$key_prefix:incremental"]
        }
    }
}

start_server {overrides {save "" appendonly yes aof-use-rdb-preamble yes rdbcompression lz4}} {
    test {BGREWRITEAOF writes a new RDB base after changing rdbcompression} {
        r flushall
        r select 0
        set value [string repeat "downgrade-value " 100]
        r set downgrade:key $value

        r bgrewriteaof
        waitForBgrewriteaof r
        assert_rdb_file_envelope [get_base_aof_path r] lz4

        assert_equal "OK" [r config set rdbcompression yes]
        assert_equal "OK" [r config rewrite]
        r bgrewriteaof
        waitForBgrewriteaof r
        assert_equal "VALKEY" [read_binary_file_prefix [get_base_aof_path r] 6]

        set digest [debug_digest]
        restart_server 0 true false
        r select 0
        assert_equal "yes" [lindex [r config get rdbcompression] 1]
        assert_equal $digest [debug_digest]
        assert_equal $value [r get downgrade:key]
    }
}

# Codec-level tests above cover malformed and truncated frames for every
# supported codec. This test specifically verifies AOF recovery policy: a
# damaged RDB base is never treated as a repairable RESP-tail truncation.
start_server {overrides {save "" appendonly yes aof-use-rdb-preamble yes rdbcompression lz4}} {
    test {A truncated compressed AOF base cannot be repaired or loaded as a truncated RESP tail} {
        r flushall
        r select 0
        r set damaged-aof-base:key [string repeat "damaged-aof-base-value " 100]
        r bgrewriteaof
        waitForBgrewriteaof r

        set base_aof [get_base_aof_path r]
        set dir [lindex [r config get dir] 1]
        set appenddirname [lindex [r config get appenddirname] 1]
        set appendfilename [lindex [r config get appendfilename] 1]
        set damaged_dir [file join $dir "damaged-compressed-aof"]
        set damaged_aof_dir [file join $damaged_dir $appenddirname]

        with_cleanup {
            file mkdir $damaged_dir
            file copy -force [file join $dir $appenddirname] $damaged_dir

            set damaged_base [file join $damaged_aof_dir [file tail $base_aof]]
            set original [read_binary_file $damaged_base]
            # Remove the LZ4 end mark and content checksum, leaving the logical
            # RDB complete so the failure is detected while finishing the frame.
            set truncated [string range $original 0 end-8]
            write_binary_file $damaged_base $truncated
            set damaged_manifest [file join $damaged_aof_dir "$appendfilename$::manifest_suffix"]

            set failed [catch {
                exec $::VALKEY_CHECK_AOF_BIN --fix $damaged_manifest << "y\n"
            } result]
            assert_equal 1 $failed
            assert_match "*RDB preamble of AOF file is not sane, aborting*" $result
            assert_equal $truncated [read_binary_file $damaged_base]

            set overrides [list dir $damaged_dir appendonly yes \
                                appenddirname $appenddirname \
                                appendfilename $appendfilename \
                                aof-use-rdb-preamble yes \
                                aof-load-truncated yes save ""]
            start_server [list overrides $overrides keep_persistence true wait_ready false] {
                set log [srv 0 stdout]
                wait_for_condition 100 50 {
                    ![is_alive [srv pid]]
                } else {
                    fail "Server loaded a truncated compressed AOF base"
                }
                assert_equal 1 [count_message_lines $log "Corrupt streaming-compressed RDB input"]
            }
        } {
            file delete -force $damaged_dir
        }
    }
}

# A write that fails while the forkless save finishes the compressed frame must
# fail the save. The server runs under a file size limit with SIGXFSZ ignored,
# so writes past the limit fail with EFBIG. The dataset is incompressible and
# smaller than one 64KB lz4 block, so the frame's data reaches the file only
# when the frame is finished, after the RDB footer was written successfully.
# The wrapper needs a plain server binary, and the limit is checked in
# /proc, so this runs on Linux without valgrind only.
if {$::tcl_platform(os) eq "Linux" && !$::valgrind} {
    set fsize_server [tmpfile fsize-limited-server]
    set fd [open $fsize_server w]
    # 32 blocks of ulimit -f are 16KB or 32KB, depending on the shell.
    puts $fd "#!/bin/sh\ntrap '' XFSZ\nulimit -f 32\nexec [file normalize $::VALKEY_SERVER_BIN] \"\$@\""
    close $fd
    file attributes $fsize_server -permissions 0755
    set saved_server_bin $::VALKEY_SERVER_BIN
    set ::VALKEY_SERVER_BIN $fsize_server
    start_server {overrides {save "" enable-debug-command local forkless-infrastructure-enabled yes}} {
        set ::VALKEY_SERVER_BIN $saved_server_bin

        test {lz4 forkless BGSAVE that fails to finish the frame leaves dump.rdb and no temp file} {
            # The wrapper's limit must be in effect for the save to fail.
            assert {[regexp {Max file size\s+(\d+)} [read_binary_file /proc/[srv 0 pid]/limits] -> fsize]}
            assert {$fsize == 16384 || $fsize == 32768}

            r set baseline 1
            r save
            set original [read_binary_file [dump_rdb_path r]]

            r config set rdbcompression lz4
            r config set forkless-policy prefer-forkless
            # About 44KB of random bytes: above the size limit once compressed, and
            # below the lz4 block size.
            for {set i 0} {$i < 11} {incr i} {
                r set "random:$i" [randstring 4000 4000 binary]
            }
            assert_match {*Background saving started*} [r bgsave]
            waitForBgsave r
            assert_equal forkless [s rdb_last_bgsave_type]
            assert_equal err [s rdb_last_bgsave_status]
            verify_log_message 0 "*error finishing the compressed RDB stream*" 0
            wait_for_condition 50 100 {
                [temp_rdb_files r] eq {}
            } else {
                fail "failed BGSAVE left a temp file: [temp_rdb_files r]"
            }
            assert_equal $original [read_binary_file [dump_rdb_path r]]
        }
    }
    set ::VALKEY_SERVER_BIN $saved_server_bin
    file delete $fsize_server
}

start_server {tags {"rdb-compression repl external:skip"} overrides {save ""}} {
    set replica [srv 0 client]

    start_server {overrides {save "" enable-debug-command local}} {
        set primary [srv 0 client]
        set primary_host [srv 0 host]
        set primary_port [srv 0 port]

        test {Full sync diverts to diskless when rdbcompression differs from the wire codec} {
            $primary config set rdbcompression lz4
            $primary config set rdb-del-sync-files no
            $primary flushall
            for {set i 0} {$i < 300} {incr i} {
                $primary set "repl:$i" [string repeat "payload$i " 40]
            }

            $primary config set repl-diskless-sync-delay 0
            $replica config set repl-diskless-load swapdb
            # The replica does not enable replication compression, so its
            # negotiated wire codec is plaintext while the primary stores lz4.
            $replica config set repl-compression no

            foreach diskless {no yes} {
                $replica replicaof no one
                $replica flushall
                $primary config set repl-diskless-sync $diskless
                # Prevent partial resynchronization from bypassing the RDB path
                # on the second iteration.
                $primary debug change-repl-id
                set primary_loglines [count_log_lines 0]

                $replica replicaof $primary_host $primary_port
                wait_for_sync $replica
                wait_done_loading $replica
                assert_equal [$primary debug digest] [$replica debug digest]
                assert_equal [string repeat "payload42 " 40] [$replica get repl:42]

                # rdbcompression lz4 but the replica's wire codec is plaintext:
                # the mismatch forces a diskless (socket target) sync even when
                # repl-diskless-sync is no, so dump.rdb is never written in the
                # wrong (plaintext) format, and rdbcompression does not leak into
                # the diskless wire (which follows repl-compression).
                wait_for_log_messages 0 {"*Starting BGSAVE for SYNC with target: replicas sockets*"} $primary_loglines 50 100
                verify_no_log_message 0 "*target: replicas sockets*compression: lz4*" $primary_loglines
            }

            # The mismatch never wrote a plaintext dump.rdb; any snapshot that
            # exists must be in the configured lz4 (VCS) format.
            if {[file exists [dump_rdb_path $primary]]} {
                assert_equal "VCS" [string range [read_dump_rdb_header_bytes $primary] 0 2]
            }

            $primary set repl:post-sync "after-sync"
            wait_for_condition 50 100 {
                [$replica get repl:post-sync] eq "after-sync"
            } else {
                fail "Replica did not receive post-sync write"
            }
        }

        $replica replicaof no one
    }
}

}

tags {"rdb-compression external:skip needs:debug needs:other-server compatible-redis"} {
    start_server {start-other-server 1 config "minimal.conf" overrides {save ""}} {
        set other_server [srv 0 client]
        $other_server config set rdbcompression yes
        $other_server flushall
        createComplexDataset $other_server 1000
        set compatibility_value [string repeat "other-server-lzf " 32]
        $other_server set compatibility:key $compatibility_value
        set expected_dbsize [$other_server dbsize]
        assert_equal "OK" [$other_server save]
        set other_rdb [file join [lindex [$other_server config get dir] 1] dump.rdb]

        start_server {config "minimal.conf" overrides {save "" enable-debug-command local}} {
            test {Current server loads an LZF RDB created by another server version} {
                set current_rdb [file join [lindex [r config get dir] 1] dump.rdb]
                file copy -force $other_rdb $current_rdb
                assert_equal "OK" [r debug reload nosave]
                assert_equal $expected_dbsize [r dbsize]
                assert_equal $compatibility_value [r get compatibility:key]
            }
        }
    }
}
