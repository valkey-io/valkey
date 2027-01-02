proc get_function_code {args} {
    return [format "#!%s name=%s\nserver.register_function('%s', function(KEYS, ARGV)\n %s \nend)" [lindex $args 0] [lindex $args 1] [lindex $args 2] [lindex $args 3]]
}

tags {"check-rdb external:skip logreqres:skip"} {
    # Legacy snapshot: "emptied" has no paths; "kept" contains p -> f = v.
    test {RDB loading skips a legacy empty Path Hash} {
        set server_path [tmpdir "server.rdb-path-hash-empty-key"]
        exec cp tests/assets/path-hash-empty-key.rdb $server_path
        start_server [list overrides [list dir $server_path dbfilename path-hash-empty-key.rdb]] {
            r select 0
            assert_equal 1 [r dbsize]
            assert_equal 0 [r exists emptied]
            assert_equal {v} [r phget kept p f]
            verify_log_message 0 "*skipping empty key: emptied*" 0
        }
    }

    foreach fixture {path-hash-empty-key.rdb corrupt_empty_keys.rdb} {
        test "Check legacy empty containers: $fixture" {
            set result [exec $::VALKEY_CHECK_RDB_BIN tests/assets/$fixture]
            assert_match {*RDB looks OK!*} $result
            set result [exec $::VALKEY_CHECK_RDB_BIN tests/assets/$fixture --stats --format info]
            assert_match {*RDB looks OK!*} $result
        }
    }

    test {Check old valid RDB} {
        catch {
            exec $::VALKEY_CHECK_RDB_BIN tests/assets/encodings.rdb
        } result
        assert_match {*\[offset ???\] \\o/ RDB looks OK! \\o/*} $result
    }

    test {Check --output without a file name prints usage} {
        catch {
            exec $::VALKEY_CHECK_RDB_BIN tests/assets/encodings.rdb --output
        } result
        assert_match {Usage: *} $result
    }

    test {Check foreign RDB without unknown data} {
        catch {
            exec $::VALKEY_CHECK_RDB_BIN tests/assets/encodings-rdb12.rdb
        } result
        assert_match {*\[offset ?\] Foreign RDB version 12 detected*} $result
        assert_match {*\[offset ???\] \\o/ RDB looks OK, but loading requires config 'rdb-version-check relaxed'*} $result
    }

    test {Check foreign RDB with unknown data} {
        catch {
            exec $::VALKEY_CHECK_RDB_BIN tests/assets/encodings-rdb75-unknown-types.rdb
        } result
        assert_match {*\[offset ?\] Foreign RDB version 75 detected*} $result
        assert_match {*--- RDB ERROR DETECTED ---*} $result
        assert_match {*\[offset ??\] Unknown object type 150 in RDB file with foreign version 75*} $result
        assert_no_match {*RDB looks OK*} $result
    }

    test {Check future RDB without unknown data} {
        catch {
            exec $::VALKEY_CHECK_RDB_BIN tests/assets/encodings-rdb987.rdb
        } result
        assert_match {*\[offset ?\] Future RDB version 987 detected*} $result
        assert_match {*\[offset ???\] \\o/ RDB looks OK, but loading requires config 'rdb-version-check relaxed'*} $result
    }

    test {Check future RDB with unknown data} {
        catch {
            exec $::VALKEY_CHECK_RDB_BIN tests/assets/encodings-rdb987-unknown-types.rdb
        } result
        assert_match {*\[offset ?\] Future RDB version 987 detected*} $result
        assert_match {*--- RDB ERROR DETECTED ---*} $result
        assert_match {*\[offset ??\] Unknown object type 150 in RDB file with future version 987*} $result
        assert_no_match {*RDB looks OK*} $result
    }

    test {Check RDB stats when the highest selected DB has no keys} {
        # SELECTDB 2, EOF, zero checksum.
        set rdb [tmpfile empty-last-db.rdb]
        write_binary_file $rdb [binary format a9H* REDIS0009 fe02ff0000000000000000]
        catch {
            exec $::VALKEY_CHECK_RDB_BIN $rdb --stats --format info
        } result
        assert_match {*db.2.type.string.keys.total:0*} $result
    }

    test {Check RDB stats when a key precedes any SELECTDB} {
        # String key "k" -> "v" without SELECTDB, EOF, zero checksum.
        set rdb [tmpfile no-selectdb.rdb]
        write_binary_file $rdb [binary format a9H* REDIS0009 00016b0176ff0000000000000000]
        set status [catch {
            exec $::VALKEY_CHECK_RDB_BIN $rdb --stats --format info
        } result]
        assert_equal 0 $status
        assert_match {*db.0.type.string.keys.total:1*} $result
    }

    test {Check RDB with a DB ID too large for the stats} {
        # SELECTDB 4294967295, string key "k" -> "v", EOF, zero checksum.
        set rdb [tmpfile huge-selectdb.rdb]
        write_binary_file $rdb [binary format a9H* REDIS0009 fe80ffffffff00016b0176ff0000000000000000]
        set status [catch {
            exec $::VALKEY_CHECK_RDB_BIN $rdb --stats --format info
        } result options]
        assert_equal 1 $status
        set errorcode [dict get $options -errorcode]
        assert_equal CHILDSTATUS [lindex $errorcode 0]
        assert_equal 1 [lindex $errorcode 2]
        assert_match {*Invalid DB ID 4294967295*} $result
    }

    test {Check RDB stats cost does not grow with the highest selected DB ID} {
        # One string key k=v in DB 100000: SELECTDB 100000, key, EOF, zero
        # checksum. The DB ID is valid (databases accepts up to INT_MAX).
        set rdb [tmpfile high-db-id.rdb]
        write_binary_file $rdb [binary format a9H* REDIS0009 fe80000186a000016b0176ff0000000000000000]
        set failed [catch {
            exec $::VALKEY_CHECK_RDB_BIN $rdb --stats --format info
        } result]
        assert_equal 0 $failed
        assert_match {*RDB looks OK!*} $result
        assert_match {*db.0.type.string.keys.total:0*} $result
        assert_match {*db.100000.type.string.keys.total:1*} $result
        # DB 99999 was never selected and holds nothing.
        assert_no_match {*db.99999.*} $result
    }

    test {Check RDB stats prints selected DBs in ascending order and skips unselected ones} {
        # SELECTDB 5 with key k=v, SELECTDB 2 with key m=v, EOF, zero checksum.
        set rdb [tmpfile unordered-dbs.rdb]
        write_binary_file $rdb [binary format a9H* REDIS0009 fe0500016b0176fe0200016d0176ff0000000000000000]
        set failed [catch {
            exec $::VALKEY_CHECK_RDB_BIN $rdb --stats --format info
        } result]
        assert_equal 0 $failed
        assert_match {*db.2.type.string.keys.total:1*} $result
        assert_match {*db.5.type.string.keys.total:1*} $result
        assert_no_match {*db.1.*} $result
        assert_no_match {*db.3.*} $result
        assert_no_match {*db.4.*} $result
        set pos0 [string first "db.0.type.string" $result]
        set pos2 [string first "db.2.type.string" $result]
        set pos5 [string first "db.5.type.string" $result]
        assert_equal 1 [expr {$pos0 >= 0 && $pos0 < $pos2 && $pos2 < $pos5}]
    }

    test {Check RDB stats reports DB 0 once when the file selects it} {
        # SELECTDB 0 with key k=v, SELECTDB 2 with key m=v, EOF, zero checksum.
        set rdb [tmpfile explicit-db0.rdb]
        write_binary_file $rdb [binary format a9H* REDIS0009 fe0000016b0176fe0200016d0176ff0000000000000000]
        set failed [catch {
            exec $::VALKEY_CHECK_RDB_BIN $rdb --stats --format info
        } result]
        assert_equal 0 $failed
        assert_match {*db.0.type.string.keys.total:1*} $result
        assert_equal 1 [llength [regexp -all -inline {db\.0\.type\.string\.keys\.total:} $result]]
    }

    test {Check RDB with an inline replication command} {
        # A replica that loads a forkless sync from disk can save RDB_OPCODE_UPDATE (242)
        # entries: SET k v as a RESP command, then EOF and a zero checksum.
        set rdb [tmpfile inline-update.rdb]
        write_binary_file $rdb [binary format a9ca*H* VALKEY081 242 "*3\r\n\$3\r\nSET\r\n\$1\r\nk\r\n\$1\r\nv\r\n" ff0000000000000000]
        catch {
            exec $::VALKEY_CHECK_RDB_BIN $rdb
        } result
        assert_match {*RDB looks OK!*} $result
    }

    test {Check RDB rejects an inline replication command before version 81} {
        set rdb [tmpfile inline-update-old.rdb]
        write_binary_file $rdb [binary format a9ca*H* REDIS0011 242 "*3\r\n\$3\r\nSET\r\n\$1\r\nk\r\n\$1\r\nv\r\n" ff0000000000000000]
        catch {
            exec $::VALKEY_CHECK_RDB_BIN $rdb
        } result
        assert_match {*--- RDB ERROR DETECTED ---*} $result
        assert_no_match {*RDB looks OK*} $result
    }

    test {Check RDB with an inline replication command between keys} {
        # SELECTDB 0, string key a=b, SET k v as a RESP command, string key c=d, EOF and a
        # zero checksum. The checker must resume right after the command and read key c.
        set rdb [tmpfile inline-update-mixed.rdb]
        write_binary_file $rdb [binary format a9H*ca*H* VALKEY081 fe000001610162 242 "*3\r\n\$3\r\nSET\r\n\$1\r\nk\r\n\$1\r\nv\r\n" 0001630164ff0000000000000000]
        set rc [catch {
            exec $::VALKEY_CHECK_RDB_BIN $rdb
        } result]
        assert_equal 0 $rc
        assert_match {*RDB looks OK!*} $result
        assert_match {*2 keys read*} $result
    }

    test {Check RDB rejects a malformed or truncated inline replication command} {
        # A RESP reply instead of a command array, then EOF and a zero checksum.
        set rdb [tmpfile inline-update-bad.rdb]
        write_binary_file $rdb [binary format a9ca*H* VALKEY081 242 "+OK\r\n" ff0000000000000000]
        assert_equal 1 [catch {exec $::VALKEY_CHECK_RDB_BIN $rdb} result]
        assert_match {*--- RDB ERROR DETECTED ---*} $result
        assert_match {*Malformed inline replication command in RDB*} $result
        assert_match {*While doing: read-inline-command*} $result
        assert_no_match {*Invalid object type*} $result
        assert_no_match {*RDB looks OK*} $result

        # The file ends inside the command.
        set rdb [tmpfile inline-update-trunc.rdb]
        write_binary_file $rdb [binary format a9ca* VALKEY081 242 "*3\r\n\$3\r\nSET\r\n\$1\r\nk"]
        assert_equal 1 [catch {exec $::VALKEY_CHECK_RDB_BIN $rdb} result]
        assert_match {*Unexpected EOF reading RDB file*} $result
        assert_no_match {*RDB looks OK*} $result
    }
}

tags {"check-rdb network external:skip logreqres:skip"} {
    start_server {} {
        foreach mode {lz4 zstd} {
            test "valkey-check-rdb validates the contents of a [string toupper $mode]-compressed RDB" {
                if {$mode eq "zstd" && ![config_value_supported r rdbcompression zstd]} {
                    skip "zstd is not supported by this build"
                }

                r config set rdbcompression $mode
                with_cleanup {
                    r flushall
                    r set "$mode:key" [string repeat "payload " 200]
                    r save

                    set dump_rdb [file join [lindex [r config get dir] 1] dump.rdb]
                    set failed [catch {
                        exec $::VALKEY_CHECK_RDB_BIN $dump_rdb --stats --format info
                    } result]

                    assert_equal 0 $failed
                    assert_match {*RDB looks OK!*} $result
                    assert_match {*\[logical offset *, physical offset *\] Logical RDB CRC64 skipped for streaming-compressed input*} $result
                    assert_match {*type.string.keys.total:1*} $result
                    assert_no_match {*Checksum OK*} $result
                } {
                    catch {r config set rdbcompression yes}
                }
            }
        }

        test "valkey-check-rdb rejects an incompatible VCS envelope" {
            r config set rdbcompression lz4
            set dir [lindex [r config get dir] 1]
            set incompatible_rdb [file join $dir incompatible-vcs.rdb]
            with_cleanup {
                r flushall
                r set lz4:incompatible payload
                r save

                set dump_rdb [file join $dir dump.rdb]
                set data [read_binary_file $dump_rdb]
                set data [string replace $data 3 3 [binary format c 2]]
                write_binary_file $incompatible_rdb $data

                set failed [catch {
                    exec $::VALKEY_CHECK_RDB_BIN $incompatible_rdb
                } result]

                assert_equal 1 $failed
                assert_match {*Invalid or unsupported RDB stream envelope*} $result
                assert_no_match {*RDB looks OK*} $result
            } {
                file delete -force $incompatible_rdb
                catch {r config set rdbcompression yes}
            }
        }

        foreach mode {lz4 zstd} {
            test "valkey-check-rdb rejects a [string toupper $mode]-compressed RDB with a truncated frame trailer" {
                if {$mode eq "zstd" && ![config_value_supported r rdbcompression zstd]} {
                    skip "zstd is not supported by this build"
                }

                r config set rdbcompression $mode
                set dir [lindex [r config get dir] 1]
                set truncated_rdb [file join $dir "truncated-$mode-vcs.rdb"]
                with_cleanup {
                    r flushall
                    r set "$mode:truncated" [string repeat "payload " 200]
                    r save

                    set dump_rdb [file join $dir dump.rdb]
                    set data [read_binary_file $dump_rdb]
                    write_binary_file $truncated_rdb [string range $data 0 end-1]

                    set failed [catch {
                        exec $::VALKEY_CHECK_RDB_BIN $truncated_rdb
                    } result]

                    assert_equal 1 $failed
                    assert_match {*\[logical offset *, physical offset *\] Compressed RDB stream did not end cleanly*} $result
                    assert_no_match {*RDB looks OK*} $result
                } {
                    file delete -force $truncated_rdb
                    catch {r config set rdbcompression yes}
                }
            }
        }

        test "valkey-check-rdb rejects a compressed RDB truncated mid-frame" {
            r config set rdbcompression lz4
            set dir [lindex [r config get dir] 1]
            set midframe_rdb [file join $dir midframe-vcs.rdb]
            with_cleanup {
                r flushall
                r set lz4:midframe [string repeat "payload " 200]
                r save

                set dump_rdb [file join $dir dump.rdb]
                set data [read_binary_file $dump_rdb]
                # Cut mid-frame rather than dropping the trailer: a file has no
                # more bytes coming, so this is corruption.
                set keep [expr {[string length $data] * 6 / 10}]
                write_binary_file $midframe_rdb [string range $data 0 [expr {$keep - 1}]]

                set failed [catch {
                    exec $::VALKEY_CHECK_RDB_BIN $midframe_rdb
                } result]

                assert_equal 1 $failed
                assert_match {*Corrupt compressed RDB stream*} $result
                assert_no_match {*RDB looks OK*} $result
            } {
                file delete -force $midframe_rdb
                catch {r config set rdbcompression yes}
            }
        }

        test "valkey-check-rdb ignores trailing data after a compressed RDB" {
            r config set rdbcompression lz4
            set dir [lindex [r config get dir] 1]
            set trailing_rdb [file join $dir trailing-vcs.rdb]
            with_cleanup {
                r flushall
                r set lz4:trailing payload
                r save

                set dump_rdb [file join $dir dump.rdb]
                set data [read_binary_file $dump_rdb]
                write_binary_file $trailing_rdb "${data}trailing-data"

                set failed [catch {
                    exec $::VALKEY_CHECK_RDB_BIN $trailing_rdb
                } result]

                assert_equal 0 $failed
                assert_match {*RDB looks OK*} $result
            } {
                file delete -force $trailing_rdb
                catch {r config set rdbcompression yes}
            }
        }

        test "valkey-check-rdb rejects corruption in a compressed RDB stream" {
            set dir [lindex [r config get dir] 1]
            set corrupt_rdb [file join $dir corrupt-vcs.rdb]
            r config set rdbcompression lz4
            with_cleanup {
                r flushall
                for {set i 0} {$i < 100} {incr i} {
                    r set "lz4:corrupt:$i" [string repeat "payload-$i " 100]
                }
                r save

                set dump_rdb [file join $dir dump.rdb]
                set data [read_binary_file $dump_rdb]
                set offset [expr {[string length $data] / 2}]
                binary scan [string index $data $offset] cu value
                set data [string replace $data $offset $offset [binary format c [expr {$value ^ 1}]]]

                write_binary_file $corrupt_rdb $data
                set failed [catch {
                    exec $::VALKEY_CHECK_RDB_BIN $corrupt_rdb
                } result]

                assert_equal 1 $failed
                assert_match {*Corrupt compressed RDB stream*} $result
                assert_no_match {*RDB looks OK*} $result
            } {
                file delete -force $corrupt_rdb
                catch {r config set rdbcompression yes}
            }
        }

        test "test valkey-check-rdb stats with empty RDB" {
            r flushall
            r save
            set dump_rdb [file join [lindex [r config get dir] 1] dump.rdb]
            catch {
                exec $::VALKEY_CHECK_RDB_BIN $dump_rdb --stats --format info
            } result
            assert_match "*db.0.type.string.keys.total:0*" $result
            assert_match "*db.0.type.list.keys.total:0*" $result
            assert_match "*db.0.type.set.keys.total:0*" $result
            assert_match "*db.0.type.zset.keys.total:0*" $result
            assert_match "*db.0.type.hash.keys.total:0*" $result
            assert_match "*db.0.type.stream.keys.total:0*" $result
        }

        test "test valkey-check-rdb stats function" {
            set function_num 11
            for {set i 0} {$i < $function_num} {incr i} {
                r function load [get_function_code LUA "test_$i" "test_$i" {return '$i'}]
            }
            r save
            
            set dump_rdb [file join [lindex [r config get dir] 1] dump.rdb]
            catch {
                exec $::VALKEY_CHECK_RDB_BIN $dump_rdb
            } result
            assert_match "*$function_num functions*" $result
        }

        test "test valkey-check-rdb stats key space" {
            r select 0
            for {set i 10} {$i < 20} {incr i} {
                set key [string repeat "$i" 10]
                set value [string repeat "$i" 100]
                r set $key $value
            }
            r select 1
            for {set i 20} {$i < 30} {incr i} {
                set key [string repeat "$i" 10]
                for {set j 0} {$j < 5} {incr j} {
                    r lpush $key [string repeat "$i" 100]
                }
            }
            r select 2
            for {set i 30} {$i < 40} {incr i} {
                set key [string repeat "$i" 10]
                for {set j 10} {$j < 20} {incr j} {
                    r sadd $key [string repeat "$j" 100]
                }
            }
            r select 3
            for {set i 40} {$i < 50} {incr i} {
                set key [string repeat "$i" 10]
                for {set j 10} {$j < 20} {incr j} {
                    set score $j
                    set member [string repeat "$j" 100]
                    r zadd $key $score $member
                }
            }
            r select 4
            for {set i 50} {$i < 60} {incr i} {
                set key [string repeat "$i" 10]
                for {set j 10} {$j < 20} {incr j} {
                    set field [string repeat "$j" 10]
                    set field_value [string repeat "$j" 10]
                    r hset $key $field $field_value
                }
            }
            r select 5
            for {set i 60} {$i < 70} {incr i} {
                set key [string repeat "$i" 10]
                for {set j 10} {$j < 20} {incr j} {
                    set field [string repeat "$j" 10]
                    set field_value [string repeat "$j" 10]
                    r xadd $key * $field $field_value
                }
            }
            r save
            
            set dump_rdb [file join [lindex [r config get dir] 1] dump.rdb]
            catch {
                exec $::VALKEY_CHECK_RDB_BIN $dump_rdb --stats --format info
            } result

            assert_match "*db.0.type.string.keys.total:10*" $result
            assert_match "*db.1.type.list.keys.total:10*" $result
            assert_match "*db.2.type.set.keys.total:10*" $result
            assert_match "*db.3.type.zset.keys.total:10*" $result
            assert_match "*db.4.type.hash.keys.total:10*" $result
            assert_match "*db.5.type.stream.keys.total:10*" $result
        }
    }
}

tags {"check-rdb network external:skip logreqres:skip"} {
    start_server {overrides {save "" rdbchecksum no}} {
        test "valkey-check-rdb accepts compressed RDBs created with rdbchecksum no" {
            r flushall
            r config set rdbcompression lz4
            r set lz4:no-cksum [string repeat "payload " 200]
            r save

            set dump_rdb [file join [lindex [r config get dir] 1] dump.rdb]
            set failed [catch {
                exec $::VALKEY_CHECK_RDB_BIN $dump_rdb
            } result]
            assert_equal 0 $failed
            assert_match {*Logical RDB CRC64 skipped for streaming-compressed input*} $result
            assert_match {*RDB looks OK!*} $result
            assert_no_match {*Checksum OK*} $result
        }
    }
}
