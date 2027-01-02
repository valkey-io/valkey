source tests/support/aofmanifest.tcl
tags {"aof-integrity external:skip"} {
    
    test "AOF headers are generated when aof-integrity-check is enabled" {
        set sp1 [tmpdir server.aof-integrity-1]
        start_server [list overrides [list dir $sp1 appendonly yes appendfsync always aof-integrity-check yes aof-use-rdb-preamble yes] keep_persistence true] {
            set rd [valkey [srv host] [srv port] 0 $::tls]
            set ai1 [file join [dict get [srv config] dir] "appendonlydir" "appendonly.aof.1.incr.aof"]
            $rd set foo bar
            $rd set baz qux
            
            wait_for_condition 50 100 {
                [file exists $ai1] && [file size $ai1] > 0
            } else {
                fail "AOF file not created"
            }
            
            set fp [open $ai1 r]
            fconfigure $fp -translation binary
            set content [read $fp]
            close $fp
            
            assert_match {*#HDR:v1;*checksum:*} $content
            set sp1_actual [dict get [srv config] dir]
        }

        # Restart and verify data restoration
        start_server [list overrides [list dir $sp1_actual appendonly yes aof-integrity-check yes]] {
            set rd [valkey [srv host] [srv port] 0 $::tls]
            assert_equal "bar" [$rd get foo]
            assert_equal "qux" [$rd get baz]
        }
    }

    test "Server fails to start if checksum mismatch is detected" {
        set sp3 [tmpdir server.aof-integrity-3]
        start_server [list overrides [list dir $sp3 appendonly yes appendfsync always aof-integrity-check yes aof-use-rdb-preamble yes] keep_persistence true] {
            set rd [valkey [srv host] [srv port] 0 $::tls]
            set ai3_path [file join [dict get [srv config] dir] "appendonlydir" "appendonly.aof.1.incr.aof"]
            set sp3_actual [dict get [srv config] dir]
            $rd set a 1
            wait_for_condition 50 100 {
                [file size $ai3_path] > 0
            } else {
                fail "AOF file not created"
            }
        }
        
        # Flip a bit in the data to break the checksum
        set fp [open $ai3_path r]
        fconfigure $fp -translation binary
        set content [read $fp]
        close $fp
        
        set new_content [string map { "\r\na\r\n" "\r\nb\r\n" } $content]
        
        set fp [open $ai3_path w]
        fconfigure $fp -translation binary
        puts -nonewline $fp $new_content
        close $fp
        
        start_server [list overrides [list dir $sp3_actual appendonly yes aof-integrity-check yes aof-use-rdb-preamble yes] wait_ready false] {
            wait_for_log_messages 0 {"*AOF checksum mismatch*"} 0 10 1000
            wait_for_condition 50 100 {
                [is_alive [srv pid]] == 0
            } else {
                fail "Server is still running despite AOF checksum mismatch"
            }
        }
    }
    test "AOF integrity: strict header enforcement fails on missing header" {
        set sp [tmpdir server.aof-integrity-strict]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes aof-use-rdb-preamble yes] keep_persistence true] {
            set rd [valkey [srv host] [srv port] 0 $::tls]
            set ai_path [file join [dict get [srv config] dir] "appendonlydir" "appendonly.aof.1.incr.aof"]
            set sp_actual [dict get [srv config] dir]
            $rd set a 1
            wait_for_condition 50 100 {
                [file exists $ai_path] && [file size $ai_path] > 0
            } else {
                fail "AOF file not created"
            }
        }

        # Append a command WITHOUT a header
        set fp [open $ai_path a]
        fconfigure $fp -translation binary
        puts -nonewline $fp "*3\r\n\$3\r\nSET\r\n\$1\r\nb\r\n\$1\r\n2\r\n"
        close $fp

        # After a downgrade, loading the AOF without verification keeps the writes that --fix would drop.
        catch {exec $::VALKEY_CHECK_AOF_BIN [file join $sp_actual appendonlydir appendonly.aof.manifest]} output
        assert_match {*lacks an integrity header*--fix*set aof-integrity-check to no*} $output

        start_server [list overrides [list dir $sp_actual appendonly yes aof-integrity-check yes] wait_ready false] {
            wait_for_log_messages 0 {"*lacks an integrity header*"} 0 10 1000
            wait_for_condition 50 100 {
                [is_alive [srv pid]] == 0
            } else {
                fail "Server is still running despite missing integrity header"
            }
        }
    }

    test "AOF preamble integrity check works even if rdbchecksum is off" {
        set sp_pre [tmpdir server.aof-integrity-preamble]
        start_server [list overrides [list dir $sp_pre appendonly yes appendfsync always aof-integrity-check yes aof-use-rdb-preamble yes rdbchecksum no] keep_persistence true] {
            set rd [valkey [srv host] [srv port] 0 $::tls]
            set sp_pre_actual [dict get [srv config] dir]
            $rd set x 123
            $rd bgrewriteaof
            waitForBgrewriteaof $rd
            set base_path [get_base_aof_path $rd]
        }

        set fp [open $base_path r]
        fconfigure $fp -translation binary
        set content [read $fp]
        close $fp

        # Flip a bit in the middle of the RDB preamble
        set content "[string range $content 0 10]X[string range $content 12 end]"

        set fp [open $base_path w]
        fconfigure $fp -translation binary
        puts -nonewline $fp $content
        close $fp

        start_server [list overrides [list dir $sp_pre_actual appendonly yes aof-integrity-check yes aof-use-rdb-preamble yes rdbchecksum no] wait_ready false] {
            wait_for_log_messages 0 {"*RDB CRC error*"} 0 10 1000
            wait_for_condition 50 100 {
                [is_alive [srv pid]] == 0
            } else {
                fail "Server is still running despite RDB CRC error in AOF preamble"
            }
        }
    }

    test "AOF integrity: large command incremental CRC verification" {
        set sp [tmpdir server.aof-integrity-large]
        # Blocks up to 1 MB are checked in memory, larger ones are read again from the file.
        set mid_val [string repeat "B" [expr 1000 * 1000]]
        set large_val [string repeat "A" [expr 1024 * 1024]]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes aof-use-rdb-preamble yes] keep_persistence true] {
            set rd [valkey [srv host] [srv port] 0 $::tls]
            $rd set mid_key $mid_val
            $rd set large_key $large_val
            $rd set small_key small
            set sp_actual [dict get [srv config] dir]
        }
        
        start_server [list overrides [list dir $sp_actual appendonly yes aof-integrity-check yes]] {
            set rd [valkey [srv host] [srv port] 0 $::tls]
            assert_equal $mid_val [$rd get mid_key]
            assert_equal $large_val [$rd get large_key]
            assert_equal small [$rd get small_key]
        }
    }

    test "AOF integrity: toggling at runtime applies to the files of a scheduled rewrite" {
        set sp [tmpdir server.aof-integrity-toggle]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes] keep_persistence true] {
            set manifest [file join [lindex [r config get dir] 1] appendonlydir appendonly.aof.manifest]
            r set a 1
            r config set aof-integrity-check no
            wait_for_condition 100 100 {
                [s aof_rewrites] >= 1 && [s aof_rewrite_scheduled] == 0 && [s aof_rewrite_in_progress] == 0
            } else {
                fail "AOF rewrite didn't run"
            }
            r set b 2
            assert_no_match {*#HDR:*} [read_binary_file [get_last_incr_aof_path r]]
            assert_no_match {*integrity*} [read_binary_file $manifest]

            r config set aof-integrity-check yes
            wait_for_condition 100 100 {
                [s aof_rewrites] >= 2 && [s aof_rewrite_scheduled] == 0 && [s aof_rewrite_in_progress] == 0
            } else {
                fail "AOF rewrite didn't run"
            }
            r set c 3
            assert_match {*#HDR:v1;*} [read_binary_file [get_last_incr_aof_path r]]
            assert_match {*type i integrity 1*# manifest-checksum: *} [read_binary_file $manifest]
        }

        start_server [list overrides [list dir $sp appendonly yes aof-integrity-check yes aof-load-truncated no] keep_persistence true] {
            assert_equal 1 [r get a]
            assert_equal 2 [r get b]
            assert_equal 3 [r get c]
        }
    }

    test "AOF integrity: a RESP base written on startup, with a timestamp, ends with a CRC that verifies" {
        set sp [tmpdir server.aof-integrity-startup-resp-base]
        set overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes \
                           aof-use-rdb-preamble no aof-timestamp-enabled yes]
        start_server [list overrides $overrides keep_persistence true] {
            # The base created for the empty dataset holds only a timestamp and its CRC.
            assert_match "#TS:*\r\n#CRC:*\r\n" [read_binary_file [get_base_aof_path r]]
            r set k1 v1
            set manifest [file join [lindex [r config get dir] 1] appendonlydir appendonly.aof.manifest]
        }
        assert_match {*All AOF files and manifest are valid*} [exec $::VALKEY_CHECK_AOF_BIN $manifest]
        start_server [list overrides [concat $overrides aof-load-truncated no] keep_persistence true] {
            assert_equal v1 [r get k1]
        }
    }

    test "AOF integrity: checksum persistence through AOF rewrite" {
        set sp [tmpdir server.aof-integrity-checksum-persistence]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes aof-use-rdb-preamble yes] keep_persistence true] {
            set rd [valkey [srv host] [srv port] 0 $::tls]
            $rd set a 1
            $rd set b 2
            $rd bgrewriteaof
            waitForBgrewriteaof $rd
            
            $rd set c 3
            
            set incr_path [get_last_incr_aof_path $rd]
            set content [read_binary_file $incr_path]
            
            # The file should contain integrity headers.
            assert_match {*#HDR:v1;*checksum:*} $content
            set sp_actual [dict get [srv config] dir]
        }

        # Restart and verify data restoration
        start_server [list overrides [list dir $sp_actual appendonly yes aof-integrity-check yes]] {
            set rd [valkey [srv host] [srv port] 0 $::tls]
            assert_equal "1" [$rd get a]
            assert_equal "2" [$rd get b]
            assert_equal "3" [$rd get c]
        }
    }

    test "valkey-check-aof detects integrity issues and handles multiple INCR files" {
        set sp6 [tmpdir server.aof-integrity-tool-multi]
        start_server [list overrides [list dir $sp6 appendonly yes appendfsync always aof-integrity-check yes aof-use-rdb-preamble yes] keep_persistence true] {
            set am6_path [file join [dict get [srv config] dir] "appendonlydir" "appendonly.aof.manifest"]
            r set a 1
            r bgrewriteaof
            waitForBgrewriteaof r
            r set b 2
            # A failed rewrite closes the first INCR file so the next write goes to a second one.
            r config set rdb-key-save-delay 10000000
            r bgrewriteaof
            catch {exec kill -9 [get_child_pid 0]}
            wait_for_condition 50 100 {
                [s aof_rewrite_in_progress] == 0
            } else {
                fail "AOF rewrite didn't stop"
            }
            r set c 3
            set ai6_path [get_last_incr_aof_path r]
        }

        catch {exec $::VALKEY_CHECK_AOF_BIN $am6_path} output
        assert_match {*All AOF files and manifest are valid*} $output
        set valid_second [read_binary_file $ai6_path]

        # A second INCR file must also start with an integrity header from byte 0.
        write_binary_file $ai6_path [regsub {#HDR:[^\r]*\r\n} $valid_second {}]
        catch {exec $::VALKEY_CHECK_AOF_BIN $am6_path} output
        assert_match {*lacks an integrity header*} $output

        # Restore and append a well-formed header with a bad checksum.
        write_binary_file $ai6_path "$valid_second#HDR:v1;len:22;checksum:123456789;\r\n*3\r\n\$3\r\nSET\r\n\$1\r\nd\r\n\$1\r\n4\r\n"
        catch {exec $::VALKEY_CHECK_AOF_BIN $am6_path} output
        assert_match {*AOF checksum mismatch*} $output
    }

    test "AOF manifest contains checksums when integrity check is enabled" {
        set sp [tmpdir server.aof-integrity-manifest-checksum]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes aof-use-rdb-preamble yes] keep_persistence true] {
            set rd [valkey [srv host] [srv port] 0 $::tls]
            $rd set x 1
            $rd bgrewriteaof
            waitForBgrewriteaof $rd
            $rd set y 2
            
            set manifest_path [file join [dict get [srv config] dir] "appendonlydir" "appendonly.aof.manifest"]
            set fp [open $manifest_path r]
            set content [read $fp]
            close $fp
            
            assert {[string match {*# manifest-checksum: *} $content]}
            assert {[string match {*type b integrity 1 checksum *} $content]}
            assert {[string match {*type i integrity 1*} $content]}
        }
    }

    test "AOF manifest does not contain checksums when integrity check is disabled" {
        set sp [tmpdir server.aof-integrity-manifest-no-checksum]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check no aof-use-rdb-preamble yes] keep_persistence true] {
            set rd [valkey [srv host] [srv port] 0 $::tls]
            $rd set x 1
            $rd bgrewriteaof
            waitForBgrewriteaof $rd
            $rd set y 2
            
            set manifest_path [file join [dict get [srv config] dir] "appendonlydir" "appendonly.aof.manifest"]
            set fp [open $manifest_path r]
            set content [read $fp]
            close $fp
            
            assert {! [string match {*# manifest-checksum: *} $content]}
            assert {! [string match {*checksum *} $content]}
            assert {! [string match {*integrity*} $content]}
        }
    }

    test "AOF integrity: test helper builds blocks the server accepts" {
        assert_equal 16845390139448941002 [crc64 0 "123456789"]
        set sp [tmpdir server.aof-integrity-helper]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes] keep_persistence true] {
            r set k1 v1
            set incr [get_last_incr_aof_path r]
        }
        set payload "*3\r\n\$3\r\nSET\r\n\$2\r\nk2\r\n\$2\r\nv2\r\n"
        append_binary_file $incr [aof_integrity_block [aof_last_block_checksum $incr] $payload]
        start_server [list overrides [list dir $sp appendonly yes aof-integrity-check yes aof-load-truncated no] keep_persistence true] {
            assert_equal v1 [r get k1]
            assert_equal v2 [r get k2]
        }
    }

    test "AOF integrity: a torn header at the end of the file is truncated with aof-load-truncated" {
        foreach torn [list "#H" "#HDR:v1;" "#HDR:v1;len:45" "#HDR:v1;len:45;checksum:" "#HDR:v1;len:45;checksum:123;\r"] {
            set sp [tmpdir server.aof-integrity-torn-header]
            start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes] keep_persistence true] {
                r set k1 v1
                set incr [get_last_incr_aof_path r]
            }
            append_binary_file $incr $torn
            start_server [list overrides [list dir $sp appendonly yes aof-integrity-check yes aof-load-truncated yes] keep_persistence true] {
                assert_equal v1 [r get k1]
                verify_log_message 0 "*Truncating the AOF*" 0
                r set k2 v2
            }
            # The torn bytes are gone, so the next append continues a valid chain.
            start_server [list overrides [list dir $sp appendonly yes aof-integrity-check yes aof-load-truncated no] keep_persistence true] {
                assert_equal v1 [r get k1]
                assert_equal v2 [r get k2]
            }
        }
    }

    test "AOF integrity: a torn header at the end of the file fails to load without aof-load-truncated" {
        set sp [tmpdir server.aof-integrity-torn-header-strict]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes] keep_persistence true] {
            r set k1 v1
            set incr [get_last_incr_aof_path r]
        }
        append_binary_file $incr "#HDR:v1;len:45"
        start_server [list overrides [list dir $sp appendonly yes aof-integrity-check yes aof-load-truncated no] keep_persistence true wait_ready false] {
            wait_for_log_messages 0 {"*Unexpected end of file reading the append only file*"} 0 10 1000
            wait_for_condition 50 100 {
                [is_alive [srv pid]] == 0
            } else {
                fail "Server is still running despite a torn header"
            }
        }
    }

    test "AOF: a torn annotation at the end of the file is truncated with aof-load-truncated" {
        set sp [tmpdir server.aof-torn-annotation]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check no] keep_persistence true] {
            r set k1 v1
            set incr [get_last_incr_aof_path r]
        }
        append_binary_file $incr "#TS:17"
        start_server [list overrides [list dir $sp appendonly yes aof-integrity-check no aof-load-truncated yes] keep_persistence true] {
            assert_equal v1 [r get k1]
            r set k2 v2
        }
        # The torn line was removed, so the write after it starts on a new line and the
        # file loads without aof-load-truncated.
        start_server [list overrides [list dir $sp appendonly yes aof-integrity-check no aof-load-truncated no] keep_persistence true] {
            assert_equal v1 [r get k1]
            assert_equal v2 [r get k2]
        }
    }

    test "AOF integrity: a torn block at the end of the file is truncated and the chain continues" {
        set sp [tmpdir server.aof-integrity-torn-block]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes] keep_persistence true] {
            r set k1 v1
            r set k2 v2
            set incr [get_last_incr_aof_path r]
        }
        # Cut the end of the last block (SET k2 v2).
        set content [read_binary_file $incr]
        write_binary_file $incr [string range $content 0 end-5]
        start_server [list overrides [list dir $sp appendonly yes aof-integrity-check yes aof-load-truncated yes] keep_persistence true] {
            assert_equal v1 [r get k1]
            assert_equal {} [r get k2]
            r set k3 v3
        }
        start_server [list overrides [list dir $sp appendonly yes aof-integrity-check yes aof-load-truncated no] keep_persistence true] {
            assert_equal v1 [r get k1]
            assert_equal v3 [r get k3]
        }
    }

    test "AOF integrity: an incomplete transaction inside a verified block is a format error" {
        set sp [tmpdir server.aof-integrity-incomplete-multi]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes] keep_persistence true] {
            r set k1 v1
            set incr [get_last_incr_aof_path r]
        }
        set payload "*1\r\n\$5\r\nMULTI\r\n*3\r\n\$3\r\nSET\r\n\$2\r\nk2\r\n\$2\r\nv2\r\n"
        append_binary_file $incr [aof_integrity_block [aof_last_block_checksum $incr] $payload]
        start_server [list overrides [list dir $sp appendonly yes aof-integrity-check yes aof-load-truncated yes] keep_persistence true wait_ready false] {
            wait_for_log_messages 0 {"*Incomplete data inside a verified integrity block*"} 0 10 1000
            wait_for_condition 50 100 {
                [is_alive [srv pid]] == 0
            } else {
                fail "Server is still running despite an incomplete transaction"
            }
        }
    }

    test "AOF integrity: a command extending past its block is a format error" {
        # The block's len ends inside the command, so the rest of it isn't covered: inside
        # its first line, or inside an argument.
        foreach len {1 10} {
            set sp [tmpdir server.aof-integrity-command-past-block]
            start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes] keep_persistence true] {
                r set k1 v1
                set incr [get_last_incr_aof_path r]
            }
            set payload "*3\r\n\$3\r\nSET\r\n\$2\r\nk2\r\n\$2\r\nv2\r\n"
            append_binary_file $incr [aof_integrity_block [aof_last_block_checksum $incr] $payload $len]
            start_server [list overrides [list dir $sp appendonly yes aof-integrity-check yes] keep_persistence true wait_ready false] {
                wait_for_log_messages 0 {"*extends past the end of its integrity block*"} 0 10 1000
                wait_for_condition 50 100 {
                    [is_alive [srv pid]] == 0
                } else {
                    fail "Server is still running despite a command outside its block"
                }
            }
        }
    }

    test "AOF integrity: the file is never truncated inside a verified block" {
        set sp [tmpdir server.aof-integrity-truncate-inside-block]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes] keep_persistence true] {
            r set k1 v1
            set incr [get_last_incr_aof_path r]
        }
        # A verified block holding SET k2 and the start of SET k3, with the file ending
        # inside SET k3. SET k2 runs before the end of the file is reached.
        set k2 "*3\r\n\$3\r\nSET\r\n\$2\r\nk2\r\n\$2\r\nv2\r\n"
        set k3 "*3\r\n\$3\r\nSET\r\n\$2\r\nk3\r\n\$2\r\nv3\r\n"
        set payload "$k2[string range $k3 0 19]"
        set len [expr {[string length $k2] + 10}]
        append_binary_file $incr [aof_integrity_block [aof_last_block_checksum $incr] $payload $len]
        start_server [list overrides [list dir $sp appendonly yes aof-integrity-check yes aof-load-truncated yes] keep_persistence true wait_ready false] {
            wait_for_log_messages 0 {"*Incomplete data inside a verified integrity block*"} 0 10 1000
            wait_for_condition 50 100 {
                [is_alive [srv pid]] == 0
            } else {
                fail "Server is still running after truncating inside a verified block"
            }
        }
    }

    test "AOF integrity: unknown header fields, anywhere in the header, are ignored by the loader and valkey-check-aof" {
        set sp [tmpdir server.aof-integrity-unknown-field]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes] keep_persistence true] {
            r set k1 v1
            set incr [get_last_incr_aof_path r]
            set manifest [file join [lindex [r config get dir] 1] appendonlydir appendonly.aof.manifest]
        }
        set payload "*3\r\n\$3\r\nSET\r\n\$2\r\nk2\r\n\$2\r\nv2\r\n"
        append_binary_file $incr [aof_integrity_block [aof_last_block_checksum $incr] $payload {} "foo:bar;" "baz:qux;"]
        catch {exec $::VALKEY_CHECK_AOF_BIN $manifest} output
        assert_match {*All AOF files and manifest are valid*} $output
        start_server [list overrides [list dir $sp appendonly yes aof-integrity-check yes aof-load-truncated no] keep_persistence true] {
            assert_equal v2 [r get k2]
        }
    }

    test "AOF integrity: a command after a malformed header or a header of an unknown version is a format error" {
        # A header of an unknown version is skipped like any annotation, so the command
        # after it lacks a header.
        foreach {hdr err} [list "#HDR:v1;len:abc;checksum:1;\r\n" "*Malformed AOF integrity header*invalid len*" \
                                "#HDR:v2;len:4;checksum:1;\r\n" "*lacks an integrity header*"] {
            set sp [tmpdir server.aof-integrity-malformed-header]
            start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes] keep_persistence true] {
                r set k1 v1
                set incr [get_last_incr_aof_path r]
            }
            append_binary_file $incr "$hdr*1\r\n"
            start_server [list overrides [list dir $sp appendonly yes aof-integrity-check yes aof-load-truncated yes] keep_persistence true wait_ready false] {
                wait_for_log_messages 0 [list $err] 0 10 1000
                wait_for_condition 50 100 {
                    [is_alive [srv pid]] == 0
                } else {
                    fail "Server is still running despite a malformed header"
                }
            }
        }
    }

    test "AOF integrity: a block longer than the rest of the file is truncated" {
        set sp [tmpdir server.aof-integrity-len-past-eof]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes] keep_persistence true] {
            r set k1 v1
            set incr [get_last_incr_aof_path r]
        }
        append_binary_file $incr "#HDR:v1;len:1000000;checksum:1;\r\n*3\r\n"
        start_server [list overrides [list dir $sp appendonly yes aof-integrity-check yes aof-load-truncated yes] keep_persistence true] {
            assert_equal v1 [r get k1]
            verify_log_message 0 "*extends past the end of the file*" 0
            r set k2 v2
        }
        start_server [list overrides [list dir $sp appendonly yes aof-integrity-check yes aof-load-truncated no] keep_persistence true] {
            assert_equal v1 [r get k1]
            assert_equal v2 [r get k2]
        }
    }

    test "valkey-check-aof --fix truncates a torn integrity header" {
        set sp [tmpdir server.aof-integrity-fix-torn]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes] keep_persistence true] {
            r set k1 v1
            set incr [get_last_incr_aof_path r]
            set manifest [file join [lindex [r config get dir] 1] appendonlydir appendonly.aof.manifest]
        }
        set size [file size $incr]
        append_binary_file $incr "#HDR:v1;len:45"
        catch {exec $::VALKEY_CHECK_AOF_BIN $manifest} output
        assert_match {*Torn annotation at the end of the file*} $output
        exec $::VALKEY_CHECK_AOF_BIN --fix $manifest << "y\n"
        assert_equal $size [file size $incr]
        start_server [list overrides [list dir $sp appendonly yes aof-integrity-check yes aof-load-truncated no] keep_persistence true] {
            assert_equal v1 [r get k1]
        }
    }

    test "valkey-check-aof --fix can truncate a file and update the manifest checksum in one run" {
        set sp [tmpdir server.aof-integrity-fix-two-prompts]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes] keep_persistence true] {
            r set k1 v1
            set incr [get_last_incr_aof_path r]
            set manifest [file join [lindex [r config get dir] 1] appendonlydir appendonly.aof.manifest]
        }
        set size [file size $incr]
        append_binary_file $incr "#HDR:v1;len:45"
        # A trailing space only changes the manifest's checksum.
        write_binary_file $manifest [regsub {\n} [read_binary_file $manifest] " \n"]
        set output [exec $::VALKEY_CHECK_AOF_BIN --fix $manifest << "y\ny\n"]
        assert_match {*Successfully truncated AOF*Updated the AOF manifest checksum*} $output
        assert_equal $size [file size $incr]
        start_server [list overrides [list dir $sp appendonly yes aof-integrity-check yes aof-load-truncated no] keep_persistence true] {
            assert_equal v1 [r get k1]
        }
    }

    test "valkey-check-aof --fix truncates a corrupt integrity block" {
        set sp [tmpdir server.aof-integrity-fix-corrupt]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes] keep_persistence true] {
            r set k1 v1
            set incr [get_last_incr_aof_path r]
            set manifest [file join [lindex [r config get dir] 1] appendonlydir appendonly.aof.manifest]
            set size [file size $incr]
            r set k2 v2
        }
        # Change "v2" to "x2" in the last block.
        set content [read_binary_file $incr]
        write_binary_file $incr [string replace $content end-3 end-3 "x"]
        exec $::VALKEY_CHECK_AOF_BIN --fix $manifest << "y\n"
        assert_equal $size [file size $incr]
        start_server [list overrides [list dir $sp appendonly yes aof-integrity-check yes aof-load-truncated no] keep_persistence true] {
            assert_equal v1 [r get k1]
            assert_equal {} [r get k2]
        }
    }

    test "valkey-check-aof --fix truncates a block whose command extends past it" {
        set sp [tmpdir server.aof-integrity-fix-past-block]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes] keep_persistence true] {
            r set k1 v1
            set incr [get_last_incr_aof_path r]
            set manifest [file join [lindex [r config get dir] 1] appendonlydir appendonly.aof.manifest]
        }
        set size [file size $incr]
        set payload "*3\r\n\$3\r\nSET\r\n\$2\r\nk2\r\n\$2\r\nv2\r\n"
        append_binary_file $incr [aof_integrity_block [aof_last_block_checksum $incr] $payload 10]
        catch {exec $::VALKEY_CHECK_AOF_BIN $manifest} output
        assert_match {*extends past the end of its integrity block*} $output
        exec $::VALKEY_CHECK_AOF_BIN --fix $manifest << "y\n"
        assert_equal $size [file size $incr]
    }

    test "valkey-check-aof --truncate-to-timestamp truncates whole integrity blocks" {
        set sp [tmpdir server.aof-integrity-truncate-ts]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes aof-timestamp-enabled yes] keep_persistence true] {
            r set k1 v1
            after 1100
            r set k2 v2
            after 1100
            r set k3 v3
            set incr [get_last_incr_aof_path r]
            set manifest [file join [lindex [r config get dir] 1] appendonlydir appendonly.aof.manifest]
        }
        # Each block starts with #HDR followed by the #TS of its second.
        set timestamps [regexp -all -inline {#TS:([0-9]+)\r\n} [read_binary_file $incr]]
        set ts1 [lindex $timestamps 1]
        set ts2 [lindex $timestamps 3]
        set full_size [file size $incr]
        catch {exec $::VALKEY_CHECK_AOF_BIN --truncate-to-timestamp [expr {$ts1 - 1}] $manifest} output
        assert_match {*has nothing before timestamp*} $output
        assert_equal $full_size [file size $incr]

        exec $::VALKEY_CHECK_AOF_BIN --truncate-to-timestamp [expr {$ts2 - 1}] $manifest
        catch {exec $::VALKEY_CHECK_AOF_BIN $manifest} output
        assert_match {*All AOF files and manifest are valid*} $output
        start_server [list overrides [list dir $sp appendonly yes aof-integrity-check yes aof-load-truncated no] keep_persistence true] {
            assert_equal v1 [r get k1]
            assert_equal {} [r get k2]
            assert_equal {} [r get k3]
        }
    }

    test "AOF integrity: restarting with integrity disabled continues the last file without it" {
        set sp [tmpdir server.aof-integrity-restart-disabled]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes] keep_persistence true] {
            r set k1 v1
            r set k2 v2
            set incr [get_last_incr_aof_path r]
            set manifest [file join [lindex [r config get dir] 1] appendonlydir appendonly.aof.manifest]
        }
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check no] keep_persistence true] {
            assert_equal v2 [r get k2]
            verify_log_message 0 "*no longer treated as an integrity file*" 0
            # Writes continue in the same file, without headers, and nothing is rewritten.
            assert_equal 0 [s aof_rewrite_scheduled]
            assert_equal $incr [get_last_incr_aof_path r]
            set size [file size $incr]
            r set k3 v3
            assert_no_match "*#HDR:*" [string range [read_binary_file $incr] $size end]
        }
        # The base keeps its marker.
        assert_match "*type b integrity 1*file [file tail $incr] seq 1 type i\n*" [read_binary_file $manifest]
        # Enabling it again starts a new file with integrity, and rewrites the AOF.
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes] keep_persistence true] {
            wait_for_condition 100 100 {
                [s aof_rewrites] >= 1 && [s aof_rewrite_scheduled] == 0 && [s aof_rewrite_in_progress] == 0
            } else {
                fail "AOF rewrite didn't run"
            }
            assert_equal ok [s aof_last_bgrewrite_status]
            r set k4 v4
        }
        foreach line [split [read_binary_file $manifest] "\n"] {
            if {[string match "file *" $line]} {
                assert_match "*integrity 1*" $line
            }
        }
        start_server [list overrides [list dir $sp appendonly yes aof-integrity-check yes aof-load-truncated no] keep_persistence true] {
            assert_equal v2 [r get k2]
            assert_equal v3 [r get k3]
            assert_equal v4 [r get k4]
        }
    }

    test "AOF integrity: restarting with integrity enabled starts a new file and rewrites the AOF" {
        set sp [tmpdir server.aof-integrity-restart-enabled]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check no] keep_persistence true] {
            r set k1 v1
        }
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes] keep_persistence true] {
            wait_for_condition 100 100 {
                [s aof_rewrites] >= 1 && [s aof_rewrite_scheduled] == 0 && [s aof_rewrite_in_progress] == 0
            } else {
                fail "AOF rewrite didn't run"
            }
            r set k2 v2
            assert_match {*#HDR:v1;*} [read_binary_file [get_last_incr_aof_path r]]
        }
        start_server [list overrides [list dir $sp appendonly yes aof-integrity-check yes aof-load-truncated no] keep_persistence true] {
            assert_equal v1 [r get k1]
            assert_equal v2 [r get k2]
        }
    }

    test "AOF integrity: an integrity file needs headers from its first byte" {
        set sp [tmpdir server.aof-integrity-stripped]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes] keep_persistence true] {
            r set k1 v1
            set incr [get_last_incr_aof_path r]
        }
        write_binary_file $incr [regsub -all {#HDR:[^\r]*\r\n} [read_binary_file $incr] {}]
        start_server [list overrides [list dir $sp appendonly yes aof-integrity-check yes] keep_persistence true wait_ready false] {
            wait_for_log_messages 0 {"*lacks an integrity header*"} 0 10 1000
            wait_for_log_messages 0 {"*set aof-integrity-check to no*"} 0 10 1000
            wait_for_condition 50 100 {
                [is_alive [srv pid]] == 0
            } else {
                fail "Server is still running despite missing integrity headers"
            }
        }
        # With integrity disabled, the file is loaded without verification.
        start_server [list overrides [list dir $sp appendonly yes aof-integrity-check no] keep_persistence true] {
            assert_equal v1 [r get k1]
        }
    }

    test "AOF integrity: blocks lost from the end of a closed file break the chain into the next one" {
        set sp [tmpdir server.aof-integrity-closed-file-end]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes rdb-key-save-delay 10000000] keep_persistence true] {
            r set k1 v1
            r set k2 v2
            set incr [get_last_incr_aof_path r]
            set manifest [file join [lindex [r config get dir] 1] appendonlydir appendonly.aof.manifest]
            # A failed rewrite leaves the INCR file closed, and the next write goes to a new one.
            r bgrewriteaof
            catch {exec kill -9 [get_child_pid 0]}
            wait_for_condition 50 100 {
                [s aof_rewrite_in_progress] == 0
            } else {
                fail "AOF rewrite didn't stop"
            }
            r set k3 v3
        }
        # Drop the last block (SET k2) of the closed file.
        set content [read_binary_file $incr]
        write_binary_file $incr [string range $content 0 [expr {[string last "#HDR:" $content] - 1}]]
        catch {exec $::VALKEY_CHECK_AOF_BIN $manifest} output
        assert_match {*AOF checksum mismatch*first block of the file*missing blocks at its end*} $output
        # --fix would empty the next file, and also offers loading without verification.
        catch {exec $::VALKEY_CHECK_AOF_BIN --fix $manifest << "n\n"} output
        assert_match {*to 0 bytes*set aof-integrity-check to no*Aborting*} $output
        start_server [list overrides [list dir $sp appendonly yes aof-integrity-check yes] keep_persistence true wait_ready false] {
            wait_for_log_messages 0 {"*AOF checksum mismatch in*"} 0 10 1000
            wait_for_log_messages 0 {"*first block of*missing blocks at its end*"} 0 10 1000
            wait_for_condition 50 100 {
                [is_alive [srv pid]] == 0
            } else {
                fail "Server is still running despite a shortened closed file"
            }
        }
    }

    test "AOF integrity: disabling during a rewrite keeps the AOF loadable" {
        set sp [tmpdir server.aof-integrity-toggle-during-rewrite]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes rdb-key-save-delay 500000] keep_persistence true] {
            r set k1 v1
            r bgrewriteaof
            r config set aof-integrity-check no
            r set k2 v2
            wait_for_condition 100 100 {
                [s aof_rewrite_scheduled] == 0 && [s aof_rewrite_in_progress] == 0
            } else {
                fail "AOF rewrites didn't run"
            }
            r set k3 v3
        }
        start_server [list overrides [list dir $sp appendonly yes aof-integrity-check yes aof-load-truncated no] keep_persistence true] {
            assert_equal v1 [r get k1]
            assert_equal v2 [r get k2]
            assert_equal v3 [r get k3]
        }
    }

    test "AOF integrity: the manifest checksum is verified, also by valkey-check-aof" {
        set sp [tmpdir server.aof-integrity-manifest-corrupt]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes] keep_persistence true] {
            r set k1 v1
            set manifest [file join [lindex [r config get dir] 1] appendonlydir appendonly.aof.manifest]
        }
        # A trailing space doesn't change how the line is parsed, only its checksum.
        set content [read_binary_file $manifest]
        write_binary_file $manifest [regsub {\n} $content " \n"]
        catch {exec $::VALKEY_CHECK_AOF_BIN $manifest} output
        assert_match {*checksum mismatch*valkey-check-aof --fix*} $output
        start_server [list overrides [list dir $sp appendonly yes aof-integrity-check yes] keep_persistence true wait_ready false] {
            wait_for_log_messages 0 {"*AOF manifest checksum mismatch*"} 0 10 1000
            wait_for_condition 50 100 {
                [is_alive [srv pid]] == 0
            } else {
                fail "Server is still running despite a corrupt manifest"
            }
        }
        # A manifest edited on purpose can get its checksum updated.
        set output [exec $::VALKEY_CHECK_AOF_BIN --fix $manifest << "y\n"]
        assert_match {*Updated the AOF manifest checksum*All AOF files and manifest are valid*} $output
        start_server [list overrides [list dir $sp appendonly yes aof-integrity-check yes] keep_persistence true] {
            assert_equal v1 [r get k1]
        }
    }

    test "AOF integrity: the manifest checksum line allows whitespace, and nothing may follow it" {
        set sp [tmpdir server.aof-integrity-manifest-line]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes] keep_persistence true] {
            r set k1 v1
            set manifest [file join [lindex [r config get dir] 1] appendonlydir appendonly.aof.manifest]
        }
        set content [read_binary_file $manifest]

        # A manifest with integrity files needs its checksum line; --fix adds it back.
        write_binary_file $manifest [regsub {# manifest-checksum: [0-9]+\n$} $content {}]
        catch {exec $::VALKEY_CHECK_AOF_BIN $manifest} output
        assert_match {*Missing AOF manifest checksum*} $output
        start_server [list overrides [list dir $sp appendonly yes aof-integrity-check yes] keep_persistence true wait_ready false] {
            wait_for_log_messages 0 {"*Missing AOF manifest checksum*"} 0 10 1000
            wait_for_condition 50 100 {
                [is_alive [srv pid]] == 0
            } else {
                fail "Server is still running despite a missing manifest checksum"
            }
        }
        set output [exec $::VALKEY_CHECK_AOF_BIN --fix $manifest << "y\n"]
        assert_match {*Updated the AOF manifest checksum*} $output
        assert_equal $content [read_binary_file $manifest]

        # Unknown integrity values are refused even without verification.
        write_binary_file $manifest [string map {"type i integrity 1" "type i integrity 2"} $content]
        start_server [list overrides [list dir $sp appendonly yes aof-integrity-check no] keep_persistence true wait_ready false] {
            wait_for_log_messages 0 {"*Invalid integrity value in AOF manifest*"} 0 10 1000
            wait_for_condition 50 100 {
                [is_alive [srv pid]] == 0
            } else {
                fail "Server is still running despite an unknown integrity value"
            }
        }

        write_binary_file $manifest [string map {"# manifest-checksum: " "#  Manifest-Checksum :  "} $content]
        start_server [list overrides [list dir $sp appendonly yes aof-integrity-check yes aof-load-truncated no] keep_persistence true] {
            assert_equal v1 [r get k1]
        }
        append_binary_file $manifest "file appendonly.aof.9.incr.aof seq 9 type i\n"
        start_server [list overrides [list dir $sp appendonly yes aof-integrity-check yes] keep_persistence true wait_ready false] {
            wait_for_log_messages 0 {"*Unexpected content after the AOF manifest checksum*"} 0 10 1000
            wait_for_condition 50 100 {
                [is_alive [srv pid]] == 0
            } else {
                fail "Server is still running despite content after the manifest checksum"
            }
        }
    }

    test "AOF integrity: a RESP base ends with its CRC, which is verified" {
        set sp [tmpdir server.aof-integrity-resp-base]
        set overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes aof-use-rdb-preamble no]
        start_server [list overrides $overrides keep_persistence true] {
            r set k1 v1
            r set k2 v2
            r bgrewriteaof
            waitForBgrewriteaof r
            set base [get_base_aof_path r]
            set manifest [file join [lindex [r config get dir] 1] appendonlydir appendonly.aof.manifest]
            assert_match "*#CRC:*\r\n" [read_binary_file $base]
            assert_match {*type b integrity 1 checksum *} [read_binary_file $manifest]
        }
        start_server [list overrides [concat $overrides aof-load-truncated no] keep_persistence true] {
            assert_equal v1 [r get k1]
            assert_equal v2 [r get k2]
        }
        catch {exec $::VALKEY_CHECK_AOF_BIN $manifest} output
        assert_match {*All AOF files and manifest are valid*} $output

        # A changed byte fails the CRC.
        set orig [read_binary_file $base]
        set idx [string first "v1" $orig]
        write_binary_file $base [string replace $orig $idx $idx "x"]
        catch {exec $::VALKEY_CHECK_AOF_BIN $manifest} output
        assert_match {*checksum mismatch*} $output
        start_server [list overrides $overrides keep_persistence true wait_ready false] {
            wait_for_log_messages 0 {"*AOF base file*checksum mismatch*"} 0 10 1000
            wait_for_condition 50 100 {
                [is_alive [srv pid]] == 0
            } else {
                fail "Server is still running despite a corrupt base"
            }
        }

        # So does a missing CRC.
        write_binary_file $base [regsub {#CRC:[0-9]+\r\n$} $orig {}]
        catch {exec $::VALKEY_CHECK_AOF_BIN $manifest} output
        assert_match {*lacks its checksum*} $output
        start_server [list overrides $overrides keep_persistence true wait_ready false] {
            wait_for_log_messages 0 {"*AOF base file*lacks its checksum*"} 0 10 1000
            wait_for_condition 50 100 {
                [is_alive [srv pid]] == 0
            } else {
                fail "Server is still running despite a base without its CRC"
            }
        }

        # Nothing may follow the CRC line.
        write_binary_file $base "$orig[formatCommand set k3 v3]"
        catch {exec $::VALKEY_CHECK_AOF_BIN $manifest} output
        assert_match {*lacks its checksum*} $output
        start_server [list overrides $overrides keep_persistence true wait_ready false] {
            wait_for_log_messages 0 {"*Unexpected data after the checksum of AOF base file*"} 0 10 1000
            wait_for_condition 50 100 {
                [is_alive [srv pid]] == 0
            } else {
                fail "Server is still running despite data after the CRC of its base"
            }
        }

        # A torn RESP base is refused and isn't truncated on disk, even with aof-load-truncated yes.
        set cut [string range $orig 0 [expr {[string first "#CRC:" $orig] - 4}]]
        write_binary_file $base $cut
        start_server [list overrides [concat $overrides aof-load-truncated yes] keep_persistence true wait_ready false] {
            wait_for_log_messages 0 {"*AOF base file*is incomplete*"} 0 10 1000
            wait_for_condition 50 100 {
                [is_alive [srv pid]] == 0
            } else {
                fail "Server is still running despite a torn base"
            }
        }
        assert_equal $cut [read_binary_file $base]
    }

    test "AOF integrity: an RDB base loads with rdbchecksum disabled" {
        set sp [tmpdir server.aof-integrity-rdb-base-no-rdbchecksum]
        set overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes rdbchecksum no]
        start_server [list overrides $overrides keep_persistence true] {
            r set k1 v1
            r bgrewriteaof
            waitForBgrewriteaof r
            set base [get_base_aof_path r]
            set manifest [file join [lindex [r config get dir] 1] appendonlydir appendonly.aof.manifest]
        }
        start_server [list overrides [concat $overrides aof-load-truncated no] keep_persistence true] {
            assert_equal v1 [r get k1]
        }

        # Such a base always has a checksum, so a zeroed one is corruption rather than a
        # disabled checksum.
        set raw [read_binary_file $base]
        write_binary_file $base "[string range $raw 0 end-8][string repeat "\x00" 8]"
        catch {exec $::VALKEY_CHECK_AOF_BIN $manifest} output
        assert_match {*RDB CRC error*} $output
        start_server [list overrides $overrides keep_persistence true wait_ready false] {
            wait_for_log_messages 0 {"*Wrong RDB checksum*"} 0 10 1000
            wait_for_condition 50 100 {
                [is_alive [srv pid]] == 0
            } else {
                fail "Server is still running despite a zeroed RDB checksum"
            }
        }

        set sp_lz4 [tmpdir server.aof-integrity-rdb-base-lz4-no-rdbchecksum]
        set overrides_lz4 [concat $overrides [list dir $sp_lz4 rdbcompression lz4]]
        set val [string repeat "abcdefghijklmnopqrstuvwxyz0123456789" 30]
        start_server [list overrides $overrides_lz4 keep_persistence true] {
            r set k1 $val
            r bgrewriteaof
            waitForBgrewriteaof r
            set lz4_base_path [get_base_aof_path r]
        }
        start_server [list overrides [concat $overrides_lz4 aof-load-truncated no] keep_persistence true] {
            assert_equal $val [r get k1]
        }

        # With rdbchecksum disabled, the logical RDB CRC is skipped for streaming-compressed
        # input, so corrupt a literal byte inside the compressed payload rather than the end mark.
        set raw [read_binary_file $lz4_base_path]
        set pos [string first "klmnop" $raw]
        assert {$pos > 0}
        write_binary_file $lz4_base_path [string replace $raw $pos $pos "K"]
        start_server [list overrides $overrides_lz4 keep_persistence true wait_ready false] {
            wait_for_log_messages 0 {"*Corrupt streaming-compressed RDB input*"} 0 10 1000
            wait_for_condition 50 100 {
                [is_alive [srv pid]] == 0
            } else {
                fail "Server is still running despite a corrupted compressed RDB base"
            }
        }
    }

    test "AOF integrity: nothing may follow the RDB in a base written with integrity" {
        set sp [tmpdir server.aof-integrity-rdb-base-tail]
        set overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes aof-use-rdb-preamble yes]
        start_server [list overrides $overrides keep_persistence true] {
            r set k1 v1
            r bgrewriteaof
            waitForBgrewriteaof r
            set base [get_base_aof_path r]
            set manifest [file join [lindex [r config get dir] 1] appendonlydir appendonly.aof.manifest]
        }
        # The RDB checksum doesn't cover a command after the RDB.
        append_binary_file $base "*3\r\n\$3\r\nSET\r\n\$2\r\nk2\r\n\$2\r\nv2\r\n"
        catch {exec $::VALKEY_CHECK_AOF_BIN $manifest} output
        assert_match {*has data after its RDB*} $output
        start_server [list overrides $overrides keep_persistence true wait_ready false] {
            wait_for_log_messages 0 {"*AOF base file*has data after its RDB*"} 0 10 1000
            wait_for_condition 50 100 {
                [is_alive [srv pid]] == 0
            } else {
                fail "Server is still running despite data after the RDB of its base"
            }
        }
    }

    # A disk-based load reuses the primary's RDB file as the base, which is marked as written
    # with integrity if the RDB has a checksum, so a restart doesn't need to rewrite the AOF.
    foreach {mode primary_rdbchecksum} {disabled yes disabled no swapdb yes} {
        test "AOF integrity: a replica's AOF stays verifiable after a full sync (repl-diskless-load $mode, primary rdbchecksum $primary_rdbchecksum)" {
            set sp [tmpdir server.aof-integrity-repl-$mode-$primary_rdbchecksum]
            start_server [list overrides [list save "" rdbchecksum $primary_rdbchecksum]] {
                set primary [srv 0 client]
                set primary_host [srv 0 host]
                set primary_port [srv 0 port]
                $primary set k1 v1
                set overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes \
                                   aof-use-rdb-preamble yes repl-diskless-load $mode]
                start_server [list overrides $overrides keep_persistence true] {
                    set replica [srv 0 client]
                    # Writes before the sync advance the replica's chain, which the sync restarts.
                    $replica set local x
                    $replica replicaof $primary_host $primary_port
                    wait_for_sync $replica
                    wait_for_condition 50 100 {
                        [status $replica aof_rewrite_scheduled] == 0 && [status $replica aof_rewrite_in_progress] == 0
                    } else {
                        fail "Replica AOF rewrite didn't finish"
                    }
                    $primary set k2 v2
                    wait_for_ofs_sync $primary $replica
                    set dir [lindex [$replica config get dir] 1]
                }
                set manifest [file join $dir appendonlydir appendonly.aof.manifest]
                assert_match {*All AOF files and manifest are valid*} [exec $::VALKEY_CHECK_AOF_BIN $manifest]
                set base_marked [string match "*type b integrity 1*" [read_binary_file $manifest]]
                assert_equal [expr {$primary_rdbchecksum eq "yes"}] $base_marked
                start_server [list overrides [list dir $dir appendonly yes aof-integrity-check yes aof-load-truncated no] keep_persistence true] {
                    assert_equal v1 [r get k1]
                    assert_equal v2 [r get k2]
                    assert_equal {} [r get local]
                    # A base without integrity is rewritten.
                    assert_equal [expr {!$base_marked}] [expr {[s aof_rewrite_scheduled] || [s aof_rewrites] > 0}]
                }
            }
        }
    }

    test "AOF integrity: enabling appendonly at runtime writes integrity files" {
        set sp [tmpdir server.aof-integrity-enable-aof]
        start_server [list overrides [list dir $sp appendonly no appendfsync always aof-integrity-check yes] keep_persistence true] {
            # Changing aof-integrity-check while appendonly is off must not schedule a rewrite.
            r config set aof-integrity-check no
            r config set aof-integrity-check yes
            assert_equal 0 [s aof_rewrite_scheduled]
            r set k1 v1
            r config set appendonly yes
            wait_for_condition 100 100 {
                [s aof_rewrite_scheduled] == 0 && [s aof_rewrite_in_progress] == 0
            } else {
                fail "AOF rewrite didn't finish"
            }
            r set k2 v2
            set dir [lindex [r config get dir] 1]
        }
        set manifest [file join $dir appendonlydir appendonly.aof.manifest]
        assert_match {*type b integrity 1*type i integrity 1*} [read_binary_file $manifest]
        assert_match {*All AOF files and manifest are valid*} [exec $::VALKEY_CHECK_AOF_BIN $manifest]
        start_server [list overrides [list dir $dir appendonly yes aof-integrity-check yes aof-load-truncated no] keep_persistence true] {
            assert_equal v1 [r get k1]
            assert_equal v2 [r get k2]
        }
    }

    test "AOF integrity: the chain continues across a failed rewrite and a successful one" {
        set sp [tmpdir server.aof-integrity-failed-rewrite]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes] keep_persistence true] {
            r set k0 v0
            r bgrewriteaof
            waitForBgrewriteaof r
            r set k1 v1
            set dir [lindex [r config get dir] 1]
            set manifest [file join $dir appendonlydir appendonly.aof.manifest]
            set base_line [lindex [split [read_binary_file $manifest] "\n"] 0]
            assert_match "*type b integrity 1 checksum *" $base_line

            r config set rdb-key-save-delay 10000000
            r bgrewriteaof
            catch {exec kill -9 [get_child_pid 0]}
            waitForBgrewriteaof r
            r config set rdb-key-save-delay 0
            r set k2 v2
            # Before the successful rewrite cleans up the two INCR files, verify that the
            # base checksum was kept and the chain continues from the first INCR into the second.
            assert_equal $base_line [lindex [split [read_binary_file $manifest] "\n"] 0]
            assert_match "*type i integrity 1*type i integrity 1*" [read_binary_file $manifest]
            assert_match {*All AOF files and manifest are valid*} [exec $::VALKEY_CHECK_AOF_BIN $manifest]
        }
        start_server [list overrides [list dir $dir appendonly yes appendfsync always aof-integrity-check yes aof-load-truncated no] keep_persistence true] {
            assert_equal v0 [r get k0]
            assert_equal v1 [r get k1]
            assert_equal v2 [r get k2]
            r bgrewriteaof
            waitForBgrewriteaof r
            assert_equal ok [s aof_last_bgrewrite_status]
            r set k3 v3
        }
        assert_match {*All AOF files and manifest are valid*} [exec $::VALKEY_CHECK_AOF_BIN $manifest]
        start_server [list overrides [list dir $dir appendonly yes aof-integrity-check yes aof-load-truncated no] keep_persistence true] {
            assert_equal v0 [r get k0]
            assert_equal v1 [r get k1]
            assert_equal v2 [r get k2]
            assert_equal v3 [r get k3]
        }
    }

    test "AOF integrity: the last file loaded without verification is no longer an integrity file" {
        set payload "*3\r\n\$3\r\nSET\r\n\$2\r\nk2\r\n\$2\r\nv2\r\n"
        # The file ends with a block cut in the middle of its command, or with a header
        # whose block never reached the disk.
        foreach tail {cut header} {
            set sp [tmpdir server.aof-integrity-unverified-$tail]
            start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes] keep_persistence true] {
                r set k1 v1
                set incr [get_last_incr_aof_path r]
                set dir [lindex [r config get dir] 1]
            }
            set block [aof_integrity_block [aof_last_block_checksum $incr] $payload]
            if {$tail eq "cut"} {
                append_binary_file $incr [string range $block 0 end-5]
            } else {
                append_binary_file $incr [string range $block 0 [expr {[string first "\r\n" $block] + 1}]]
            }
            start_server [list overrides [list dir $dir appendonly yes appendfsync always aof-integrity-check no aof-load-truncated yes] keep_persistence true] {
                assert_equal v1 [r get k1]
                assert_equal {} [r get k2]
                verify_log_message 0 "*no longer treated as an integrity file*" 0
                r set k3 v3
            }
            set manifest [read_binary_file [file join $dir appendonlydir appendonly.aof.manifest]]
            assert_match "*file [file tail $incr] seq 1 type i\n*" $manifest
            start_server [list overrides [list dir $dir appendonly yes aof-integrity-check yes aof-load-truncated no] keep_persistence true] {
                assert_equal v1 [r get k1]
                assert_equal v3 [r get k3]
            }
        }
    }

    test "AOF integrity: enabling it with only a base, after upgrading an old AOF, rewrites the AOF" {
        set sp [tmpdir server.aof-integrity-upgrade]
        set fp [open [file join $sp appendonly.aof] w]
        fconfigure $fp -translation binary
        puts -nonewline $fp [formatCommand select [expr {$::singledb ? 0 : 9}]][formatCommand set k1 v1]
        close $fp
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes] keep_persistence true] {
            wait_for_condition 100 100 {
                [s aof_rewrite_scheduled] == 0 && [s aof_rewrite_in_progress] == 0
            } else {
                fail "AOF rewrite didn't run"
            }
            assert_equal ok [s aof_last_bgrewrite_status]
            assert_equal v1 [r get k1]
            set dir [lindex [r config get dir] 1]
        }
        assert_match {*type b integrity 1*} [read_binary_file [file join $dir appendonlydir appendonly.aof.manifest]]
        start_server [list overrides [list dir $dir appendonly yes aof-integrity-check yes aof-load-truncated no] keep_persistence true] {
            assert_equal v1 [r get k1]
        }
    }

    test "valkey-check-aof --truncate-to-timestamp reports the commands it truncates before the timestamp" {
        set sp [tmpdir server.aof-integrity-truncate-ts-mid-block]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes] keep_persistence true] {
            r set k1 v1
            set incr [get_last_incr_aof_path r]
            set manifest [file join [lindex [r config get dir] 1] appendonlydir appendonly.aof.manifest]
        }
        set size [file size $incr]
        # A block with a command before the timestamp, which is truncated with the block.
        set before [formatCommand set k2 v2]
        set payload "${before}#TS:1700000000\r\n[formatCommand set k3 v3]"
        append_binary_file $incr [aof_integrity_block [aof_last_block_checksum $incr] $payload]
        set output [exec $::VALKEY_CHECK_AOF_BIN --truncate-to-timestamp 1600000000 $manifest]
        assert_match "*the [string length $before] bytes of the block before it were truncated too*" $output
        assert_equal $size [file size $incr]
    }

    test "AOF integrity: DEBUG LOADAOF keeps the chain" {
        set sp [tmpdir server.aof-integrity-debug-loadaof]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes] keep_persistence true] {
            r set k1 v1
            r debug loadaof
            r set k2 v2
            set dir [lindex [r config get dir] 1]
        }
        assert_match {*All AOF files and manifest are valid*} \
            [exec $::VALKEY_CHECK_AOF_BIN [file join $dir appendonlydir appendonly.aof.manifest]]
        start_server [list overrides [list dir $dir appendonly yes aof-integrity-check yes aof-load-truncated no] keep_persistence true] {
            assert_equal v1 [r get k1]
            assert_equal v2 [r get k2]
        }
    }

    test "AOF integrity: a failed DEBUG LOADAOF keeps the chain" {
        set sp [tmpdir server.aof-integrity-failed-debug-loadaof]
        set overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes aof-use-rdb-preamble no]
        start_server [list overrides $overrides keep_persistence true] {
            r set k1 v1
            r bgrewriteaof
            waitForBgrewriteaof r
            r set k2 v2
            set dir [lindex [r config get dir] 1]
            set manifest [file join $dir appendonlydir appendonly.aof.manifest]
            set base [get_base_aof_path r]
            # An unknown command in place of the base's only write fails the load before it
            # replays anything or reaches the INCR file the writer keeps appending to.
            set base_content [read_binary_file $base]
            set idx [string first "SET\r\n" $base_content]
            assert {$idx >= 0}
            write_binary_file $base [string replace $base_content $idx $idx+2 "XYZ"]
            assert_error {*Error trying to load the AOF files*} {r debug loadaof}
            assert_equal 1 [s aof_enabled]
            # The block of this write has to chain from the checksum the writer had before
            # the failed load, not from the one the load left half rebuilt.
            r set k3 v3
            write_binary_file $base $base_content
        }
        # Catch it: the checker exits non-zero on a broken chain, and an uncaught exec would
        # abort the rest of this file instead of failing this test.
        catch {exec $::VALKEY_CHECK_AOF_BIN $manifest} output
        assert_match {*All AOF files and manifest are valid*} $output
        start_server [list overrides [concat $overrides aof-load-truncated no] keep_persistence true] {
            assert_equal v1 [r get k1]
            assert_equal v2 [r get k2]
            assert_equal v3 [r get k3]
        }
    }

    test "AOF integrity: DEBUG LOADAOF before a runtime disable is applied keeps the chain" {
        set sp [tmpdir server.aof-integrity-debug-loadaof-disable]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes] keep_persistence true] {
            r set k1 v1
            # A BGSAVE holds back the rewrite that applies the change, so the INCR file
            # keeps getting headers after DEBUG LOADAOF.
            r config set rdb-key-save-delay 10000000
            r bgsave
            wait_for_condition 50 100 {
                [s rdb_bgsave_in_progress] == 1
            } else {
                fail "BGSAVE didn't start"
            }
            r config set aof-integrity-check no
            r debug loadaof
            r set k2 v2
            assert_equal 1 [s aof_rewrite_scheduled]
            set dir [lindex [r config get dir] 1]
        }
        start_server [list overrides [list dir $dir appendonly yes aof-integrity-check yes aof-load-truncated no] keep_persistence true] {
            assert_equal v1 [r get k1]
            assert_equal v2 [r get k2]
        }
    }

    test "AOF integrity: the chain restarts after a file that lost its integrity marker" {
        set sp [tmpdir server.aof-integrity-chain-restart]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes] keep_persistence true] {
            r set k1 v1
            # Give the base a non-zero checksum so resetting the chain after the non-integrity
            # INCR file actually changes the running checksum.
            r bgrewriteaof
            waitForBgrewriteaof r
            r set k1b v1b
            r config set rdb-key-save-delay 10000000
            r bgsave
            wait_for_condition 50 100 {
                [s rdb_bgsave_in_progress] == 1
            } else {
                fail "BGSAVE didn't start"
            }
            # Loading without verification removes the marker of the INCR file. Enabling
            # integrity again before the rewrite runs doesn't change the writer's setting.
            r config set aof-integrity-check no
            r debug loadaof
            r config set aof-integrity-check yes
            r set k2 v2
            # The scheduled rewrite starts once the BGSAVE is gone, and then fails.
            catch {exec kill -9 [get_child_pid 0]}
            wait_for_condition 100 100 {
                [s aof_rewrite_in_progress] == 1
            } else {
                fail "AOF rewrite didn't start"
            }
            r set k3 v3
            catch {exec kill -9 [get_child_pid 0]}
            # The rewrite is retried, since an INCR file lacks integrity, so wait for the
            # failure to be handled.
            wait_for_condition 100 100 {
                [s aof_last_bgrewrite_status] eq "err"
            } else {
                fail "AOF rewrite failure wasn't handled"
            }
            set dir [lindex [r config get dir] 1]
        }
        assert_match {*All AOF files and manifest are valid*} \
            [exec $::VALKEY_CHECK_AOF_BIN [file join $dir appendonlydir appendonly.aof.manifest]]
        start_server [list overrides [list dir $dir appendonly yes aof-integrity-check yes aof-load-truncated no] keep_persistence true] {
            assert_equal v1 [r get k1]
            assert_equal v1b [r get k1b]
            assert_equal v2 [r get k2]
            assert_equal v3 [r get k3]
        }
    }

    test "AOF integrity: a failed rewrite is retried while any file lacks integrity, also after a restart" {
        set sp [tmpdir server.aof-integrity-failed-enable]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check no rdb-key-save-delay 10000000] keep_persistence true] {
            r set k1 v1
            # The rewrite that applies the change fails, so the first INCR file stays without integrity.
            r config set aof-integrity-check yes
            wait_for_condition 100 100 {
                [s aof_rewrite_in_progress] == 1
            } else {
                fail "AOF rewrite didn't start"
            }
            set rewrites [s aof_rewrites]
            catch {exec kill -9 [get_child_pid 0]}
            wait_for_condition 100 100 {
                [s aof_rewrites] > $rewrites && [s aof_rewrite_in_progress] == 1
            } else {
                fail "The failed AOF rewrite wasn't retried"
            }
            r set k2 v2
            set manifest [file join [lindex [r config get dir] 1] appendonlydir appendonly.aof.manifest]
        }
        assert_match "*seq 1 type i\n*seq 2 type i integrity 1*" [read_binary_file $manifest]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes] keep_persistence true] {
            wait_for_condition 100 100 {
                [s aof_rewrites] >= 1 && [s aof_rewrite_scheduled] == 0 && [s aof_rewrite_in_progress] == 0
            } else {
                fail "AOF rewrite didn't run"
            }
            assert_equal ok [s aof_last_bgrewrite_status]
            assert_equal v1 [r get k1]
            assert_equal v2 [r get k2]
        }
        foreach line [split [read_binary_file $manifest] "\n"] {
            if {[string match "file *" $line]} {
                assert_match "*integrity 1*" $line
            }
        }
    }

    test "AOF integrity: a verified file that isn't the last one is never truncated" {
        set sp [tmpdir server.aof-integrity-closed-not-truncated]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes rdb-key-save-delay 10000000] keep_persistence true] {
            r set k1 v1
            r set k2 v2
            set incr [get_last_incr_aof_path r]
            # A failed rewrite closes the INCR file.
            r bgrewriteaof
            catch {exec kill -9 [get_child_pid 0]}
            wait_for_condition 50 100 {
                [s aof_rewrite_in_progress] == 0
            } else {
                fail "AOF rewrite didn't stop"
            }
        }
        # A corrupted len makes the last block of the closed file look longer than the file.
        set content [read_binary_file $incr]
        set pos [expr {[string first "len:" $content [string last "#HDR:" $content]] + 4}]
        write_binary_file $incr [string replace $content $pos $pos 9]
        set size [file size $incr]
        start_server [list overrides [list dir $sp appendonly yes aof-integrity-check yes aof-load-truncated yes] keep_persistence true wait_ready false] {
            wait_for_log_messages 0 {"*isn't the last AOF file*set aof-integrity-check to no*"} 0 10 1000
            wait_for_condition 50 100 {
                [is_alive [srv pid]] == 0
            } else {
                fail "Server is still running despite a corrupted closed file"
            }
        }
        assert_equal $size [file size $incr]
        # Disabling integrity loads the file without verification, as the error suggests.
        start_server [list overrides [list dir $sp appendonly yes aof-integrity-check no] keep_persistence true] {
            assert_equal v1 [r get k1]
            assert_equal v2 [r get k2]
        }
    }

    test "AOF integrity: an empty base written with integrity is a format error" {
        set sp [tmpdir server.aof-integrity-empty-base]
        # Enabling integrity at runtime records checksum 0 for the base, so the INCR file
        # would still verify without it.
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check no] keep_persistence true] {
            r set k1 v1
            r config set aof-integrity-check yes
            wait_for_condition 100 100 {
                [s aof_rewrites] >= 1 && [s aof_rewrite_scheduled] == 0 && [s aof_rewrite_in_progress] == 0
            } else {
                fail "AOF rewrite didn't run"
            }
            r set k2 v2
            set base [get_base_aof_path r]
        }
        write_binary_file $base ""
        start_server [list overrides [list dir $sp appendonly yes aof-integrity-check yes] keep_persistence true wait_ready false] {
            wait_for_log_messages 0 {"*AOF base file*is empty, but it was written with integrity*"} 0 10 1000
            wait_for_condition 50 100 {
                [is_alive [srv pid]] == 0
            } else {
                fail "Server is still running despite an empty base"
            }
        }
    }

    test "AOF integrity: aof-integrity-check can't be changed while loading" {
        start_server [list overrides [list appendonly yes appendfsync everysec aof-integrity-check yes key-load-delay 500]] {
            populate 5000
            restart_server 0 false false
            wait_for_condition 200 100 {
                [s loading] eq 1
            } else {
                fail "Server didn't start loading"
            }
            assert_error {*LOADING*} {r config set aof-integrity-check no}
            wait_for_condition 300 100 {
                [s loading] eq 0
            } else {
                fail "Loading didn't finish"
            }
            assert_equal yes [lindex [r config get aof-integrity-check] 1]
            assert_equal 5000 [r dbsize]
        }
    }

    test "AOF integrity: changing it while appendonly is being enabled keeps the AOF loadable" {
        set sp [tmpdir server.aof-integrity-wait-rewrite]
        start_server [list overrides [list dir $sp appendonly no appendfsync always aof-integrity-check no] keep_persistence true] {
            r set k1 v1
            # The rewrite that enables appendonly takes ~1 second, and the one scheduled by
            # changing aof-integrity-check is held back so the temporary INCR file stays on disk.
            r config set rdb-key-save-delay 1000000
            r config set appendonly yes
            r config set aof-integrity-check yes
            r set k2 v2
            r config set rdb-key-save-delay 100000000
            set manifest [file join [lindex [r config get dir] 1] appendonlydir appendonly.aof.manifest]
            wait_for_condition 100 100 {
                [file exists $manifest] && [string match "*seq 1 type i*" [read_binary_file $manifest]]
            } else {
                fail "appendonly wasn't enabled"
            }
        }
        # SET k2 was written without a header, so its file isn't marked as an integrity file.
        assert_match "*seq 1 type i\n*" [read_binary_file $manifest]
        start_server [list overrides [list dir $sp appendonly yes aof-integrity-check yes aof-load-truncated no rdb-key-save-delay 100000000] keep_persistence true] {
            assert_equal v1 [r get k1]
            assert_equal v2 [r get k2]
        }
    }

    test "AOF integrity: history files written with integrity keep the manifest checksum" {
        set sp [tmpdir server.aof-integrity-history-manifest]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always aof-integrity-check yes aof-disable-auto-gc yes] keep_persistence true] {
            r set k1 v1
            r config set aof-integrity-check no
            wait_for_condition 100 100 {
                [s aof_rewrites] >= 1 && [s aof_rewrite_scheduled] == 0 && [s aof_rewrite_in_progress] == 0
            } else {
                fail "AOF rewrite didn't run"
            }
            set manifest [file join [lindex [r config get dir] 1] appendonlydir appendonly.aof.manifest]
        }
        set content [read_binary_file $manifest]
        assert_match "*type h integrity 1*" $content
        assert_no_match "*type b integrity*" $content
        assert_no_match "*type i integrity*" $content
        start_server [list overrides [list dir $sp appendonly yes aof-integrity-check yes] keep_persistence true] {
            assert_equal v1 [r get k1]
        }
    }

    test "AOF integrity: bio-aof-offload-enabled writes valid checksum chain across rewrites and restarts" {
        set sp [tmpdir server.aof-integrity-bio-offload]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always \
            bio-aof-offload-enabled yes aof-integrity-check yes aof-replication-offset yes \
            repl-ping-replica-period 3600] keep_persistence true] {
            set primary [srv 0 client]
            set primary_host [srv 0 host]
            set primary_port [srv 0 port]
            set primary_dir [lindex [$primary config get dir] 1]

            start_server {overrides {appendonly no}} {
                set replica [srv 0 client]
                $replica replicaof $primary_host $primary_port
                wait_for_sync $replica

                # A write with integrity is offloaded: it's reported as in flight while
                # the BIO thread sleeps before writing it (2s, as in reply-blocking.tcl).
                set big_val [string repeat "b" 70000]
                test_defer_fail [list catch [list $primary debug aof-flush-sleep 0]]
                $primary debug aof-flush-sleep 2000000
                set writer [valkey_deferring_client -1]
                test_defer [list catch [list $writer close]]
                $writer set bio:offloaded $big_val
                wait_for_condition 100 10 {
                    [s -1 aof_offload_flush_in_flight_ms] > 0
                } else {
                    fail "Expected an offloaded AOF integrity flush to be in flight"
                }
                $primary debug aof-flush-sleep 0
                assert_equal OK [$writer read]
                $writer close

                # Build a multi-block chain before and after BGREWRITEAOF, including
                # starting BGREWRITEAOF while an offloaded write is in flight.
                for {set i 0} {$i < 5} {incr i} {
                    $primary set bio:pre:$i val:$i
                }
                $primary debug aof-flush-sleep 2000000
                set writer2 [valkey_deferring_client -1]
                test_defer [list catch [list $writer2 close]]
                $writer2 set bio:inflight_before_rw v_rw
                wait_for_condition 100 10 {
                    [s -1 aof_offload_flush_in_flight_ms] > 0
                } else {
                    fail "Expected offloaded flush in flight before BGREWRITEAOF"
                }
                $primary debug aof-flush-sleep 0
                $primary bgrewriteaof
                assert_equal OK [$writer2 read]
                $writer2 close
                waitForBgrewriteaof $primary

                for {set i 0} {$i < 5} {incr i} {
                    $primary set bio:post:$i val:$i
                }
                wait_for_ofs_sync $primary $replica

                # Verify replid is recorded only once in the post-rewrite INCR file.
                set incr_aof [read_binary_file [get_last_incr_aof_path $primary]]
                assert_equal 1 [llength [regexp -all -inline {replid:} $incr_aof]]

                set manifest [file join $primary_dir appendonlydir appendonly.aof.manifest]
                assert_match "*All AOF files and manifest are valid*" [exec $::VALKEY_CHECK_AOF_BIN $manifest]

                # Restart primary with integrity enabled and verify full reload + PSYNC.
                restart_server -1 true false
                set primary [srv -1 client]
                wait_for_sync $replica
                assert_equal $big_val [$primary get bio:offloaded]
                assert_equal v_rw [$primary get bio:inflight_before_rw]
                for {set i 0} {$i < 5} {incr i} {
                    assert_equal val:$i [$primary get bio:pre:$i]
                    assert_equal val:$i [$primary get bio:post:$i]
                }
                assert_equal 0 [status $primary sync_full]
                assert_equal 1 [status $primary sync_partial_ok]
            }
        }
    } {} {needs:debug}

    test "AOF integrity: runtime CONFIG SET toggles with bio-aof-offload-enabled preserve valid chain" {
        set sp [tmpdir server.aof-integrity-bio-toggle]
        start_server [list overrides [list dir $sp appendonly yes appendfsync always \
            bio-aof-offload-enabled yes aof-integrity-check yes] keep_persistence true] {
            set dir [lindex [r config get dir] 1]
            r set t:1 offloaded1
            # Toggle offload off -> sync write -> toggle offload back on -> offloaded write.
            r config set bio-aof-offload-enabled no
            r set t:2 synced2
            r config set bio-aof-offload-enabled yes
            r set t:3 offloaded3
            # Toggle integrity off -> rewrite -> toggle integrity back on -> rewrite -> offloaded write.
            proc aof_rewrite_reached {min_rewrites} {
                set pinfo [r info persistence]
                return [expr {[regexp {aof_rewrites:([0-9]+)\r\n} $pinfo -> rws] && $rws >= $min_rewrites &&
                              [regexp {aof_rewrite_scheduled:0\r\n} $pinfo] &&
                              [regexp {aof_rewrite_in_progress:0\r\n} $pinfo] &&
                              [regexp {aof_last_bgrewrite_status:ok\r\n} $pinfo]}]
            }
            r config set aof-integrity-check no
            wait_for_condition 100 100 {
                [aof_rewrite_reached 1]
            } else {
                fail "AOF rewrite after disabling integrity didn't complete"
            }
            r set t:4 no_integrity4
            assert_no_match {*#HDR:*} [read_binary_file [get_last_incr_aof_path r]]
            r config set aof-integrity-check yes
            wait_for_condition 100 100 {
                [aof_rewrite_reached 2]
            } else {
                fail "AOF rewrite after re-enabling integrity didn't complete"
            }
            r set t:5 integrity5
            assert_match {*#HDR:v1;*checksum:*} [read_binary_file [get_last_incr_aof_path r]]

            set manifest [file join $dir appendonlydir appendonly.aof.manifest]
            assert_match "*All AOF files and manifest are valid*" [exec $::VALKEY_CHECK_AOF_BIN $manifest]

            restart_server 0 true false
            assert_equal offloaded1 [r get t:1]
            assert_equal synced2 [r get t:2]
            assert_equal offloaded3 [r get t:3]
            assert_equal no_integrity4 [r get t:4]
            assert_equal integrity5 [r get t:5]
        }
    }

    foreach short_bytes {10 80} {
        test "AOF integrity: bio-aof-offload short write ($short_bytes bytes) truncates cleanly before exit" {
            set sp [tmpdir server.aof-integrity-bio-short-$short_bytes]
            start_server [list overrides [list dir $sp appendonly yes appendfsync always \
                bio-aof-offload-enabled yes aof-integrity-check yes aof-load-truncated no] keep_persistence true] {
                set dir [lindex [r config get dir] 1]
                set pid [srv 0 pid]
                r set sw:before durable
                # Stop inside the header (10 bytes) or inside the payload (80 bytes).
                r debug aof-offload-short-write $short_bytes
                set w [valkey_deferring_client]
                test_defer [list catch [list $w close]]
                $w set sw:partial [string repeat x 1000]
                wait_for_condition 100 50 {
                    ![process_is_alive $pid]
                } else {
                    fail "the server did not exit after the short write"
                }
                catch {$w close}
                verify_log_message 0 "*Short write while writing to the AOF file: (nwritten=$short_bytes)*" 0
                verify_log_message 0 "*Can't persist AOF for fsync policy 'always'*" 0
                set manifest [file join $dir appendonlydir appendonly.aof.manifest]
                assert_match "*All AOF files and manifest are valid*" [exec $::VALKEY_CHECK_AOF_BIN $manifest]
                # Reload with aof-integrity-check yes and aof-load-truncated no, then
                # write another block to confirm the checksum chain continues cleanly.
                start_server [list overrides [list dir $dir appendonly yes appendfsync always \
                    bio-aof-offload-enabled yes aof-integrity-check yes aof-load-truncated no] keep_persistence true] {
                    assert_equal durable [r get sw:before]
                    assert_equal 0 [r exists sw:partial]
                    r set sw:after ok
                }
                assert_match "*All AOF files and manifest are valid*" [exec $::VALKEY_CHECK_AOF_BIN $manifest]
            }
        } {} {needs:debug valgrind:skip}
    }
}
