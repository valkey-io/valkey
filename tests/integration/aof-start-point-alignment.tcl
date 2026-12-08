source tests/support/aofmanifest.tcl

proc aof_align_manifest_path {r} {
    set dir [lindex [$r config get dir] 1]
    set appenddirname [lindex [$r config get appenddirname] 1]
    set appendfilename [lindex [$r config get appendfilename] 1]
    return [file join $dir $appenddirname $appendfilename$::manifest_suffix]
}

proc aof_align_wait_aof_on {r} {
    wait_for_condition [expr {$::valgrind ? 500 : 100}] 100 {
        [set info [$r info persistence]] ne "" &&
        [getInfoProperty $info aof_rewrite_in_progress] == 0 &&
        [getInfoProperty $info aof_rewrite_scheduled] == 0
    } else {
        fail "AOF rewrite didn't finish"
    }
}

proc aof_align_wait_flushed {level} {
    wait_for_condition [expr {$::valgrind ? 500 : 100}] 100 {
        [s $level aof_buffer_length] == 0
    } else {
        fail "AOF buffer wasn't flushed"
    }
}

proc aof_align_check_aof {node} {
    catch {exec $::VALKEY_CHECK_AOF_BIN [aof_align_manifest_path $node]} out
    assert_match "*All AOF files and manifest are valid*" $out
}

# Walks RESP commands in a block payload, skipping '#' annotation lines (such as
# #TS:), while rejecting stray #HDR: lines embedded inside a payload and verifying
# exact payload boundary consumption. Returns a dict with:
#   resp_len: total RESP command bytes (excluding annotations)
#   cmds: list of dicts {name payload_start payload_end resp_end in_multi_after}
proc aof_align_walk_payload {payload} {
    set pos 0
    set total [string length $payload]
    set resp_bytes 0
    set in_multi 0
    set cmds {}

    while {$pos < $total} {
        set ch [string index $payload $pos]
        if {$ch eq "#"} {
            set nl [string first "\r\n" $payload $pos]
            if {$nl == -1} {
                fail "Unterminated annotation in AOF block payload at $pos"
            }
            set ann [string range $payload $pos [expr {$nl - 1}]]
            if {[string match "#HDR:*" $ann]} {
                fail "Unexpected embedded header '$ann' inside block payload at $pos"
            }
            set pos [expr {$nl + 2}]
            continue
        }
        if {$ch ne "*"} {
            fail "Unexpected byte '$ch' in AOF block payload at $pos"
        }
        set cmd_start $pos
        set nl [string first "\r\n" $payload $pos]
        if {$nl == -1} {
            fail "Unterminated array header in AOF block payload at $pos"
        }
        set argc [string range $payload [expr {$pos + 1}] [expr {$nl - 1}]]
        set pos [expr {$nl + 2}]
        set cmd_name ""
        for {set i 0} {$i < $argc} {incr i} {
            if {[string index $payload $pos] ne "$"} {
                fail "Expected bulk string at $pos"
            }
            set bnl [string first "\r\n" $payload $pos]
            if {$bnl == -1} {
                fail "Unterminated bulk length at $pos"
            }
            set blen [string range $payload [expr {$pos + 1}] [expr {$bnl - 1}]]
            set bstart [expr {$bnl + 2}]
            if {$i == 0} {
                set cmd_name [string toupper [string range $payload $bstart [expr {$bstart + $blen - 1}]]]
            }
            set pos [expr {$bstart + $blen + 2}]
        }
        set cmd_len [expr {$pos - $cmd_start}]
        incr resp_bytes $cmd_len
        if {$cmd_name eq "MULTI"} {
            set in_multi 1
        } elseif {$cmd_name eq "EXEC"} {
            set in_multi 0
        }
        lappend cmds [dict create \
            name $cmd_name \
            payload_start $cmd_start \
            payload_end $pos \
            resp_end $resp_bytes \
            in_multi_after $in_multi]
    }
    assert_equal $total $pos
    assert_equal 0 $in_multi
    return [dict create resp_len $resp_bytes cmds $cmds]
}

# Parses all #HDR:v1 blocks from an INCR AOF binary string, rejecting missing
# trailing semicolons and duplicate header keys.
proc aof_align_parse_blocks {data} {
    set pos 0
    set total [string length $data]
    set blocks {}
    set cur_replid ""
    set prev_reploff -1

    while {$pos < $total} {
        set nl [string first "\r\n" $data $pos]
        if {$nl == -1} {
            fail "Unterminated header line at offset $pos"
        }
        set line [string range $data $pos [expr {$nl - 1}]]
        set pos [expr {$nl + 2}]
        if {![string match "#HDR:v1;*" $line] || ![string match "*;" $line]} {
            fail "Expected valid #HDR:v1;...; header at offset $pos, got: $line"
        }
        set fields [split [string range $line 8 end-1] ";"]
        set b [dict create \
            has_len 0 len 0 \
            has_replid 0 replid "" \
            has_startoff 0 startoff -1 \
            has_reploff 0 reploff -1 \
            has_checksum 0 checksum "" \
            eff_replid "" eff_startoff -1]
        foreach f $fields {
            set colon [string first ":" $f]
            if {$colon == -1} {
                fail "Malformed header field '$f' in '$line'"
            }
            set k [string range $f 0 [expr {$colon - 1}]]
            set v [string range $f [expr {$colon + 1}] end]
            if {$k eq "len"} {
                assert_equal 0 [dict get $b has_len]
                dict set b has_len 1
                dict set b len $v
            } elseif {$k eq "replid"} {
                assert_equal 0 [dict get $b has_replid]
                dict set b has_replid 1
                dict set b replid $v
                set cur_replid $v
            } elseif {$k eq "startoff"} {
                assert_equal 0 [dict get $b has_startoff]
                dict set b has_startoff 1
                dict set b startoff $v
            } elseif {$k eq "reploff"} {
                assert_equal 0 [dict get $b has_reploff]
                dict set b has_reploff 1
                dict set b reploff $v
            } elseif {$k eq "checksum"} {
                assert_equal 0 [dict get $b has_checksum]
                dict set b has_checksum 1
                dict set b checksum $v
            }
        }
        assert_equal 1 [dict get $b has_len]
        set blen [dict get $b len]
        set payload [string range $data $pos [expr {$pos + $blen - 1}]]
        assert_equal $blen [string length $payload]
        incr pos $blen

        set walk [aof_align_walk_payload $payload]
        dict set b payload $payload
        dict set b resp_len [dict get $walk resp_len]
        dict set b cmds [dict get $walk cmds]

        if {[dict get $b has_reploff]} {
            dict set b eff_replid $cur_replid
            if {[dict get $b has_startoff]} {
                dict set b eff_startoff [dict get $b startoff]
            } else {
                assert {$prev_reploff != -1}
                dict set b eff_startoff $prev_reploff
            }
            set prev_reploff [dict get $b reploff]
        } else {
            set prev_reploff -1
        }
        lappend blocks $b
    }
    return $blocks
}

# Counts top-level execution units in a parsed command list (treating MULTI..EXEC
# as one unit, and a leading SELECT followed by one command/transaction as one
# unit since a single write with an extra SELECT produces SELECT + cmd).
proc aof_align_count_units {cmds} {
    set units 0
    set in_multi 0
    set idx 0
    set n [llength $cmds]
    while {$idx < $n} {
        set name [dict get [lindex $cmds $idx] name]
        if {$in_multi} {
            if {$name eq "EXEC"} {
                set in_multi 0
                incr units
            }
        } elseif {$name eq "MULTI"} {
            set in_multi 1
        } elseif {$name eq "SELECT" && $idx == 0 && $n > 1} {
            # Leading SELECT emitted together with the first command/transaction.
        } else {
            incr units
        }
        incr idx
    }
    assert_equal 0 $in_multi
    return $units
}

# Verifies structural start-point alignment invariants across all blocks of an
# INCR AOF file.
proc aof_align_assert_valid {blocks} {
    set seen_repl 0
    set prev_reploff -1
    set prev_replid ""
    foreach b $blocks {
        if {![dict get $b has_reploff]} {
            set prev_reploff -1
            continue
        }
        set has_replid [dict get $b has_replid]
        set has_startoff [dict get $b has_startoff]
        set eff_replid [dict get $b eff_replid]
        set eff_startoff [dict get $b eff_startoff]
        set reploff [dict get $b reploff]
        set resp_len [dict get $b resp_len]

        assert {$eff_replid ne ""}
        if {!$seen_repl} {
            # First block with reploff of an INCR file must carry both replid and startoff.
            assert_equal 1 $has_replid
            assert_equal 1 $has_startoff
            set seen_repl 1
        }
        if {$has_replid} {
            assert_equal 1 $has_startoff
        }
        if {[dict get $b len] == 0} {
            # Empty sync blocks only appear when offset/replid moved or after an un-offset block.
            assert_equal 1 $has_startoff
        }
        if {$prev_reploff == -1} {
            assert_equal 1 $has_startoff
        } elseif {$eff_replid eq $prev_replid && !$has_replid} {
            assert {$eff_startoff >= $prev_reploff}
            if {$eff_startoff == $prev_reploff} {
                assert_equal 0 $has_startoff
            } else {
                assert_equal 1 $has_startoff
            }
        } elseif {$eff_replid eq $prev_replid} {
            assert {$eff_startoff >= $prev_reploff}
        }
        assert {$eff_startoff <= $reploff}

        set delta [expr {$reploff - $eff_startoff}]
        if {$resp_len > 0 && $delta != $resp_len} {
            # Any unaligned non-empty block (including delta == 0 AOF-only writes)
            # must isolate a single command or MULTI..EXEC.
            set units [aof_align_count_units [dict get $b cmds]]
            assert_equal 1 $units
        }

        set prev_reploff $reploff
        set prev_replid $eff_replid
    }
}

# Strips '#' annotation lines from a raw payload slice so it can be replayed
# directly over a TCP client connection.
proc aof_align_strip_annotations {payload} {
    set out ""
    set pos 0
    set total [string length $payload]
    while {$pos < $total} {
        set ch [string index $payload $pos]
        if {$ch eq "#"} {
            set nl [string first "\r\n" $payload $pos]
            set pos [expr {$nl + 2}]
            continue
        }
        set nl [string first "\r\n" $payload $pos]
        set argc [string range $payload [expr {$pos + 1}] [expr {$nl - 1}]]
        set cmd_start $pos
        set pos [expr {$nl + 2}]
        for {set i 0} {$i < $argc} {incr i} {
            set bnl [string first "\r\n" $payload $pos]
            set blen [string range $payload [expr {$pos + 1}] [expr {$bnl - 1}]]
            set pos [expr {$bnl + 2 + $blen + 2}]
        }
        append out [string range $payload $cmd_start [expr {$pos - 1}]]
    }
    return $out
}

# Resolves target_offset (the last applied offset, i.e. psync_offset - 1) within
# an INCR AOF's parsed blocks and returns the exact RESP command stream covering
# (target_offset, EOF].
proc aof_align_slice_from_offset {blocks target_offset} {
    set out ""
    set started 0
    set prev_reploff -1
    foreach b $blocks {
        if {![dict get $b has_reploff]} {
            if {$started} {
                fail "Encountered un-offset block after target_offset $target_offset"
            }
            set prev_reploff -1
            continue
        }
        set startoff [dict get $b eff_startoff]
        set reploff [dict get $b reploff]
        set payload [dict get $b payload]
        if {$started} {
            append out [aof_align_strip_annotations $payload]
            set prev_reploff $reploff
            continue
        }
        if {$target_offset > $reploff} {
            set prev_reploff $reploff
            continue
        }
        if {$target_offset == $reploff} {
            set started 1
            set prev_reploff $reploff
            continue
        }
        if {$target_offset <= $startoff} {
            # Target lies in the non-data gap (prev_reploff, startoff] or right at startoff.
            assert {$prev_reploff == -1 || $target_offset >= $prev_reploff}
            set started 1
            append out [aof_align_strip_annotations $payload]
            set prev_reploff $reploff
            continue
        }
        # Strictly inside block: must be 1:1 aligned modulo annotations.
        set delta [expr {$reploff - $startoff}]
        set resp_len [dict get $b resp_len]
        assert_equal $delta $resp_len
        set want_resp [expr {$target_offset - $startoff}]
        set skip_pos -1
        foreach cmd [dict get $b cmds] {
            if {[dict get $cmd resp_end] == $want_resp} {
                assert_equal 0 [dict get $cmd in_multi_after]
                set skip_pos [dict get $cmd payload_end]
                break
            }
        }
        assert {$skip_pos != -1}
        set started 1
        append out [aof_align_strip_annotations [string range $payload $skip_pos end]]
        set prev_reploff $reploff
    }
    assert_equal 1 $started
    return $out
}

# Sends raw RESP commands to a Valkey server over a fresh binary socket and
# drains replies so the server has applied every command before returning.
proc aof_align_replay_resp {host port initial_db raw_resp} {
    set r [valkey $host $port 0 $::tls]
    try {
        $r select $initial_db
        if {$raw_resp ne ""} {
            $r write $raw_resp
        }
        # Append a unique PING sentinel on the same pipeline and drain all prior
        # command replies until the sentinel arrives.
        $r write [formatCommand ping "__AOF_REPLAY_DONE__"]
        $r flush
        while {1} {
            set reply [$r read]
            if {$reply eq "__AOF_REPLAY_DONE__"} break
        }
    } finally {
        catch {$r close}
    }
}

# Deterministically executes 'batch' in a single event-loop tick before
# beforeSleep() calls flushAppendOnlyFile(0). Uses CLIENT PAUSE WRITE plus a
# no-op DEL barrier to hold a dedicated connection blocked until all bytes of
# 'batch' are verified in its server-side querybuf, then unpauses so every
# command in 'batch' runs back-to-back in one processInputBuffer() pass.
proc aof_align_single_flush {ctrl host port db batch num_replies} {
    set rpipe [valkey $host $port 0 $::tls]
    set retries [expr {$::valgrind ? 500 : 100}]
    set replies {}
    try {
        $rpipe client setname aof_align_batch
        $rpipe select $db
        $ctrl client pause 30000 write
        $rpipe write [formatCommand del __aof_pause_barrier__]
        $rpipe flush
        wait_for_condition $retries 50 {
            [regexp {name=aof_align_batch[^\n]*flags=[^\s]*b} [$ctrl client list]]
        } else {
            fail "Batch client did not block under CLIENT PAUSE"
        }
        $rpipe write $batch
        $rpipe flush
        set batch_len [string length $batch]
        wait_for_condition $retries 50 {
            [regexp {name=aof_align_batch[^\n]*qbuf=(\d+)} [$ctrl client list] _ qbuf] &&
            $qbuf >= $batch_len
        } else {
            fail "Batch ($batch_len bytes) did not arrive in querybuf before unpause"
        }
        $ctrl client unpause
        assert_equal 0 [$rpipe read]
        for {set i 0} {$i < $num_replies} {incr i} {
            lappend replies [$rpipe read]
        }
    } finally {
        catch {$ctrl client unpause}
        catch {$rpipe close}
    }
    return $replies
}

# Helper to find the block containing a strictly-interior offset.
proc aof_align_find_interior_block {blocks offset} {
    foreach b $blocks {
        if {![dict get $b has_reploff]} continue
        if {[dict get $b eff_startoff] < $offset && $offset < [dict get $b reploff]} {
            return $b
        }
    }
    return ""
}

tags {"repl aof external:skip singledb:skip cluster:skip needs:debug"} {
    foreach integrity {no yes} {
        set overrides [list appendonly yes aof-replication-offsets yes aof-integrity-check $integrity appendfsync always]

        # Fixture 1: Primary + Replica (never promoted so every test works with --only).
        start_server [list overrides [concat $overrides {repl-ping-replica-period 3600}]] {
            set primary [srv 0 client]
            set primary_host [srv 0 host]
            set primary_port [srv 0 port]

            start_server [list overrides $overrides] {
                set replica [srv 0 client]
                $replica replicaof $primary_host $primary_port
                wait_for_sync $replica
                aof_align_wait_aof_on $replica

                test "Contiguous flushes omit startoff and stay 1:1 aligned (integrity $integrity)" {
                    # First write after sync emits SELECT + INCR a (aligned on primary since
                    # replicas_eldb was -1, isolated on replica since SELECT arrives separately).
                    $primary select 0
                    $primary incr a
                    $primary incr a
                    $primary set b hello
                    wait_for_ofs_sync $primary $replica
                    aof_align_wait_flushed -1
                    aof_align_wait_flushed 0

                    set p_blocks [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $primary]]]
                    set r_blocks [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $replica]]]
                    aof_align_assert_valid $p_blocks
                    aof_align_assert_valid $r_blocks

                    # First block has replid and startoff; subsequent contiguous flushes omit both
                    # on both primary and replica.
                    foreach blocks [list $p_blocks $r_blocks] {
                        assert {[llength $blocks] >= 2}
                        assert_equal 1 [dict get [lindex $blocks 0] has_replid]
                        assert_equal 1 [dict get [lindex $blocks 0] has_startoff]
                        for {set i 1} {$i < [llength $blocks]} {incr i} {
                            set blk [lindex $blocks $i]
                            assert_equal 0 [dict get $blk has_replid]
                            assert_equal 0 [dict get $blk has_startoff]
                            assert_equal [expr {[dict get $blk reploff] - [dict get $blk eff_startoff]}] [dict get $blk resp_len]
                        }
                    }

                    # Same-tick pipelined writes merge deterministically into a single 1:1 aligned block.
                    set before_count [llength $p_blocks]
                    set batch "[formatCommand incr p1][formatCommand incr p2][formatCommand incr p3]"
                    assert_equal {1 1 1} [aof_align_single_flush $primary $primary_host $primary_port 0 $batch 3]
                    wait_for_ofs_sync $primary $replica
                    aof_align_wait_flushed -1
                    aof_align_wait_flushed 0

                    set p_blocks [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $primary]]]
                    aof_align_assert_valid $p_blocks
                    assert_equal [expr {$before_count + 1}] [llength $p_blocks]
                    set merged [lindex $p_blocks end]
                    assert_equal 0 [dict get $merged has_startoff]
                    assert_equal 3 [llength [dict get $merged cmds]]
                    assert_equal [expr {[dict get $merged reploff] - [dict get $merged eff_startoff]}] [dict get $merged resp_len]

                    aof_align_assert_valid [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $replica]]]
                    aof_align_check_aof $primary
                    aof_align_check_aof $replica
                }

                test "Same-tick and cross-tick PUBLISH splits blocks with startoff and trailing sync (integrity $integrity)" {
                    $primary select 0
                    $primary incr gap_init
                    wait_for_ofs_sync $primary $replica
                    aof_align_wait_flushed -1
                    aof_align_wait_flushed 0

                    set before_count [llength [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $primary]]]]

                    # Same-tick: SET + PUBLISH (DB 0) + SET + SET in one flush.
                    set batch "[formatCommand set g1 v1][formatCommand publish ch hello][formatCommand set g2 v2][formatCommand set g3 v3]"
                    assert_equal {OK 0 OK OK} [aof_align_single_flush $primary $primary_host $primary_port 0 $batch 4]
                    aof_align_wait_flushed -1

                    set p_blocks [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $primary]]]
                    aof_align_assert_valid $p_blocks
                    # Exactly 2 blocks: [g1] and [g2, g3] (no redundant SELECT).
                    assert_equal [expr {$before_count + 2}] [llength $p_blocks]
                    set b1 [lindex $p_blocks end-1]
                    set b2 [lindex $p_blocks end]
                    assert_equal 0 [dict get $b1 has_startoff]
                    assert_equal [expr {[dict get $b1 reploff] - [dict get $b1 eff_startoff]}] [dict get $b1 resp_len]
                    assert_equal 1 [dict get $b2 has_startoff]
                    assert {[dict get $b2 eff_startoff] > [dict get $b1 reploff]}
                    assert_equal 2 [llength [dict get $b2 cmds]]
                    assert_equal "SET" [dict get [lindex [dict get $b2 cmds] 0] name]
                    assert_equal [expr {[dict get $b2 reploff] - [dict get $b2 eff_startoff]}] [dict get $b2 resp_len]

                    # Same-tick trailing PUBLISH (DB 0): write block stays aligned, followed by
                    # an empty len:0 trailing sync block with startoff == reploff.
                    set before_count [llength $p_blocks]
                    set batch "[formatCommand set g4 v4][formatCommand publish ch tail]"
                    assert_equal {OK 0} [aof_align_single_flush $primary $primary_host $primary_port 0 $batch 2]
                    aof_align_wait_flushed -1

                    set p_blocks [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $primary]]]
                    aof_align_assert_valid $p_blocks
                    assert_equal [expr {$before_count + 2}] [llength $p_blocks]
                    set bw [lindex $p_blocks end-1]
                    set bs [lindex $p_blocks end]
                    assert_equal [expr {[dict get $bw reploff] - [dict get $bw eff_startoff]}] [dict get $bw resp_len]
                    assert_equal 0 [dict get $bs len]
                    assert_equal 1 [dict get $bs has_startoff]
                    assert_equal [dict get $bs eff_startoff] [dict get $bs reploff]
                    assert_equal [status $primary master_repl_offset] [dict get $bs reploff]

                    # Trailing round-trip DB switch (DB 0 -> DB 5 PUBLISH -> DB 0 PUBLISH) with
                    # no trailing write: db_mismatch == 0 yet aof_stream_db_changed == 1, so the
                    # trailing sync block MUST emit SELECT 0 (not len:0) so a consumer resuming
                    # from after the DB 5 PUBLISH (in DB 5) switches back to DB 0!
                    set off_before_rt [status $primary master_repl_offset]
                    set cmd_rt1 [formatCommand set rt_k1 v1]
                    set cmd_sel5 [formatCommand select 5]
                    set cmd_pub5 [formatCommand publish rt_ch5 m5]
                    set cmd_sel0 [formatCommand select 0]
                    set cmd_pub0 [formatCommand publish rt_ch0 m0]
                    set batch "${cmd_rt1}${cmd_sel5}${cmd_pub5}${cmd_sel0}${cmd_pub0}"
                    set before_count [llength $p_blocks]
                    assert_equal {OK OK 0 OK 0} [aof_align_single_flush $primary $primary_host $primary_port 0 $batch 5]
                    aof_align_wait_flushed -1

                    set mid_db5_off [expr {$off_before_rt + [string length $cmd_rt1] + [string length $cmd_sel5] + [string length $cmd_pub5]}]
                    set p_blocks [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $primary]]]
                    aof_align_assert_valid $p_blocks
                    assert_equal [expr {$before_count + 2}] [llength $p_blocks]
                    set roundtrip_sync [lindex $p_blocks end]
                    assert_equal 1 [dict get $roundtrip_sync has_startoff]
                    assert_equal [dict get $roundtrip_sync eff_startoff] [dict get $roundtrip_sync reploff]
                    assert_equal [status $primary master_repl_offset] [dict get $roundtrip_sync reploff]
                    assert_equal [formatCommand SELECT 0] [dict get $roundtrip_sync payload]

                    # Next write in DB 0 omits SELECT (relies on the trailing SELECT 0 sync block);
                    # verify delta replay from mid_db5_off (starting in DB 5) lands rt_k2 in DB 0!
                    $primary select 0
                    $primary set rt_k2 v2
                    wait_for_ofs_sync $primary $replica
                    aof_align_wait_flushed -1
                    aof_align_wait_flushed 0

                    set p_blocks [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $primary]]]
                    set r_blocks [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $replica]]]
                    aof_align_assert_valid $p_blocks
                    aof_align_assert_valid $r_blocks

                    start_server {overrides {appendonly no save ""}} {
                        set target [srv 0 client]
                        foreach blocks [list $p_blocks $r_blocks] {
                            $target flushall
                            set delta [aof_align_slice_from_offset $blocks $mid_db5_off]
                            aof_align_replay_resp [srv 0 host] [srv 0 port] 5 $delta
                            $target select 0
                            assert_equal v2 [$target get rt_k2]
                            $target select 5
                            assert_equal 0 [$target exists rt_k2]
                        }
                    }

                    # Cross-tick PUBLISH in DB 0 followed by a write emits startoff without redundant SELECT.
                    $primary select 0
                    $primary publish ch cross_tick
                    set before_count [llength $p_blocks]
                    $primary set g5 v5
                    wait_for_ofs_sync $primary $replica
                    aof_align_wait_flushed -1
                    aof_align_wait_flushed 0
                    set p_blocks [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $primary]]]
                    set r_blocks [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $replica]]]
                    aof_align_assert_valid $p_blocks
                    aof_align_assert_valid $r_blocks
                    assert_equal [expr {$before_count + 1}] [llength $p_blocks]
                    set bg5 [lindex $p_blocks end]
                    assert_equal 1 [dict get $bg5 has_startoff]
                    assert_equal "SET" [dict get [lindex [dict get $bg5 cmds] 0] name]
                    assert_equal [expr {[dict get $bg5 reploff] - [dict get $bg5 eff_startoff]}] [dict get $bg5 resp_len]

                    aof_align_check_aof $primary
                    aof_align_check_aof $replica
                }

                test "Mixed, single-write unwrapped, and PUBLISH-only MULTI/EXEC align cleanly (integrity $integrity)" {
                    $primary select 0
                    $primary set tx_setup 1
                    wait_for_ofs_sync $primary $replica
                    aof_align_wait_flushed -1
                    aof_align_wait_flushed 0
                    set before_count [llength [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $primary]]]]

                    set batch ""
                    append batch [formatCommand set before_tx 1]
                    append batch [formatCommand multi]
                    append batch [formatCommand incr tx_k1]
                    append batch [formatCommand publish tx_ch msg]
                    append batch [formatCommand incr tx_k2]
                    append batch [formatCommand exec]
                    append batch [formatCommand set after_tx1 1]
                    append batch [formatCommand set after_tx2 2]
                    set replies [aof_align_single_flush $primary $primary_host $primary_port 0 $batch 8]
                    assert_equal {OK OK QUEUED QUEUED QUEUED {1 0 1} OK OK} $replies
                    aof_align_wait_flushed -1

                    set p_blocks [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $primary]]]
                    aof_align_assert_valid $p_blocks
                    # 3 blocks in one flush: [before_tx], isolated [MULTI..EXEC], aligned [after_tx1, after_tx2].
                    assert_equal [expr {$before_count + 3}] [llength $p_blocks]
                    set b_pre [lindex $p_blocks end-2]
                    set b_tx [lindex $p_blocks end-1]
                    set b_post [lindex $p_blocks end]

                    assert_equal [expr {[dict get $b_pre reploff] - [dict get $b_pre eff_startoff]}] [dict get $b_pre resp_len]
                    assert {[expr {[dict get $b_tx reploff] - [dict get $b_tx eff_startoff]}] > [dict get $b_tx resp_len]}
                    assert_equal 1 [aof_align_count_units [dict get $b_tx cmds]]
                    assert_equal 0 [dict get $b_post has_startoff]
                    assert_equal 2 [llength [dict get $b_post cmds]]
                    assert_equal [expr {[dict get $b_post reploff] - [dict get $b_post eff_startoff]}] [dict get $b_post resp_len]

                    # Single-write + PUBLISH inside MULTI..EXEC: on the replica, also_propagate.numops == 1
                    # unwraps the transaction into a bare SET while repl_delta spans MULTI..EXEC.
                    # Also test cross-DB SELECT 5 + PUBLISH inside single-write MULTI..EXEC.
                    $primary select 0
                    $primary multi
                    $primary set uw_k1 v1
                    $primary publish uw_ch1 m1
                    $primary exec

                    $primary multi
                    $primary set uw_k2 v2
                    $primary select 5
                    $primary publish uw_ch5 m5
                    $primary exec
                    set after_uw_db5_off [status $primary master_repl_offset]

                    # PUBLISH-only MULTI..EXEC writes empty MULTI..EXEC on primary, pure gap on replica.
                    $primary select 5
                    $primary multi
                    $primary publish po_c1 m1
                    $primary publish po_c2 m2
                    $primary exec
                    $primary set after_po_db5 v_po

                    wait_for_ofs_sync $primary $replica
                    aof_align_wait_flushed -1
                    aof_align_wait_flushed 0

                    set p_blocks [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $primary]]]
                    set r_blocks [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $replica]]]
                    aof_align_assert_valid $p_blocks
                    aof_align_assert_valid $r_blocks

                    # Verify delta replay from after_uw_db5_off (in DB 5) lands after_po_db5 in DB 5.
                    start_server {overrides {appendonly no save ""}} {
                        set target [srv 0 client]
                        foreach blocks [list $p_blocks $r_blocks] {
                            $target flushall
                            set delta [aof_align_slice_from_offset $blocks $after_uw_db5_off]
                            aof_align_replay_resp [srv 0 host] [srv 0 port] 5 $delta
                            $target select 5
                            assert_equal v_po [$target get after_po_db5]
                            $target select 0
                            assert_equal 0 [$target exists after_po_db5]
                        }
                    }

                    aof_align_check_aof $primary
                    aof_align_check_aof $replica
                }

                test "BGREWRITEAOF new INCR file starts with replid, startoff, and isolates initial SELECT (integrity $integrity)" {
                    $primary select 5
                    $primary set rw_db5 1
                    wait_for_ofs_sync $primary $replica

                    $primary bgrewriteaof
                    aof_align_wait_aof_on $primary

                    # First write in the new INCR file is in DB 5 (replicas_eldb is already 5,
                    # aof_selected_db was reset to -1), so AOF emits SELECT 5 + SET while
                    # replication emits only SET. Second write in the same flush must split
                    # into its own 1:1 aligned block.
                    set batch "[formatCommand set rw_first 1][formatCommand set rw_second 2]"
                    assert_equal {OK OK} [aof_align_single_flush $primary $primary_host $primary_port 5 $batch 2]
                    aof_align_wait_flushed -1

                    set p_blocks [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $primary]]]
                    aof_align_assert_valid $p_blocks
                    assert_equal 2 [llength $p_blocks]
                    set b0 [lindex $p_blocks 0]
                    set b1 [lindex $p_blocks 1]
                    assert_equal 1 [dict get $b0 has_replid]
                    assert_equal 1 [dict get $b0 has_startoff]
                    assert_equal "SELECT" [dict get [lindex [dict get $b0 cmds] 0] name]
                    assert_equal 0 [dict get $b1 has_startoff]
                    assert_equal [expr {[dict get $b1 reploff] - [dict get $b1 eff_startoff]}] [dict get $b1 resp_len]

                    aof_align_check_aof $primary
                }

                test "End-to-end delta replay from every intermediate offset reproduces exact state across DBs (integrity $integrity)" {
                    test_config_set $primary aof-timestamp-enabled yes
                    test_config_set $replica aof-timestamp-enabled yes

                    # Start fresh INCR files on both primary and replica after a rewrite.
                    $primary flushall
                    $primary select 0
                    $primary set base_k 0
                    wait_for_ofs_sync $primary $replica
                    $primary bgrewriteaof
                    aof_align_wait_aof_on $primary
                    $replica bgrewriteaof
                    aof_align_wait_aof_on $replica

                    set checkpoints {}
                    set applied_cmds ""
                    set cur_db 0

                    # Checkpoint 0: base_offset before any writes in the INCR file (prev_reploff == -1).
                    lappend checkpoints [dict create \
                        label "base_offset" \
                        offset [status $primary master_repl_offset] \
                        db 0 \
                        prefix ""]

                    # Step 1: Initial writes in DB 0 (single flush so multiple commands share one block).
                    set batch "[formatCommand incr c0][formatCommand rpush l0 a][formatCommand incr c0]"
                    aof_align_single_flush $primary $primary_host $primary_port 0 $batch 3
                    append applied_cmds "[formatCommand select 0]$batch"
                    wait_for_ofs_sync $primary $replica
                    aof_align_wait_flushed -1
                    aof_align_wait_flushed 0
                    lappend checkpoints [dict create \
                        label "after_first_batch_db0" \
                        offset [status $primary master_repl_offset] \
                        db 0 \
                        prefix $applied_cmds]

                    # Step 2: Poll wall clock until both primary and replica advance to a new second,
                    # then immediately run a 3-command single-flush batch so #TS: lands inside that
                    # exact multi-command aligned block, and verify strictly mid-block slicing!
                    set p_sec_before [lindex [$primary time] 0]
                    set r_sec_before [lindex [$replica time] 0]
                    wait_for_condition [expr {$::valgrind ? 500 : 100}] 100 {
                        [lindex [$primary time] 0] > $p_sec_before &&
                        [lindex [$replica time] 0] > $r_sec_before
                    } else {
                        fail "Server clock did not advance"
                    }

                    set off_before_mid [status $primary master_repl_offset]
                    set mid_cmd1 [formatCommand incr c0]
                    set mid_cmd2 [formatCommand rpush l0 b]
                    set mid_cmd3 [formatCommand incr c0]
                    set mid_offset [expr {$off_before_mid + [string length $mid_cmd1]}]
                    set mid_prefix "${applied_cmds}${mid_cmd1}"
                    aof_align_single_flush $primary $primary_host $primary_port 0 "${mid_cmd1}${mid_cmd2}${mid_cmd3}" 3
                    append applied_cmds "${mid_cmd1}${mid_cmd2}${mid_cmd3}"
                    wait_for_ofs_sync $primary $replica
                    aof_align_wait_flushed -1
                    aof_align_wait_flushed 0
                    lappend checkpoints [dict create \
                        label "strictly_mid_block_with_ts" \
                        offset $mid_offset \
                        db 0 \
                        prefix $mid_prefix]
                    lappend checkpoints [dict create \
                        label "after_mid_block_with_ts" \
                        offset [status $primary master_repl_offset] \
                        db 0 \
                        prefix $applied_cmds]

                    # Step 3: Cross-DB gap DB 0 -> DB 5 (PUBLISH) -> DB 0 (PUBLISH) then write DB 0.
                    $primary select 5
                    $primary publish ch_db5 hello
                    wait_for_ofs_sync $primary $replica
                    lappend checkpoints [dict create \
                        label "mid_cross_db_gap_in_db5" \
                        offset [status $primary master_repl_offset] \
                        db 5 \
                        prefix $applied_cmds]

                    $primary select 0
                    $primary publish ch_db0 back
                    wait_for_ofs_sync $primary $replica
                    lappend checkpoints [dict create \
                        label "mid_cross_db_gap_back_in_db0" \
                        offset [status $primary master_repl_offset] \
                        db 0 \
                        prefix $applied_cmds]

                    $primary select 0
                    $primary rpush l0 after_gap
                    append applied_cmds "[formatCommand select 0][formatCommand rpush l0 after_gap]"
                    wait_for_ofs_sync $primary $replica
                    lappend checkpoints [dict create \
                        label "after_cross_db_gap_write_db0" \
                        offset [status $primary master_repl_offset] \
                        db 0 \
                        prefix $applied_cmds]

                    # Step 4: Aligned MULTI..EXEC (no PUBLISH) inside a multi-unit single flush,
                    # plus mixed MULTI..EXEC (with PUBLISH) in DB 5.
                    $primary select 5
                    $primary incr c5
                    $primary rpush l5 x
                    append applied_cmds "[formatCommand select 5][formatCommand incr c5][formatCommand rpush l5 x]"
                    wait_for_ofs_sync $primary $replica
                    aof_align_wait_flushed -1
                    aof_align_wait_flushed 0

                    set off_before_aligned_tx [status $primary master_repl_offset]
                    set pre_atx [formatCommand incr c5]
                    set atx_batch "${pre_atx}[formatCommand multi][formatCommand incr c5][formatCommand rpush l5 m1][formatCommand exec][formatCommand incr c5]"
                    aof_align_single_flush $primary $primary_host $primary_port 5 $atx_batch 6
                    set off_mid_before_atx [expr {$off_before_aligned_tx + [string length $pre_atx]}]
                    lappend checkpoints [dict create \
                        label "mid_block_before_aligned_multi" \
                        offset $off_mid_before_atx \
                        db 5 \
                        prefix "${applied_cmds}${pre_atx}"]
                    append applied_cmds "[formatCommand select 5]${pre_atx}[formatCommand incr c5][formatCommand rpush l5 m1][formatCommand incr c5]"
                    wait_for_ofs_sync $primary $replica
                    lappend checkpoints [dict create \
                        label "before_mixed_multi_db5" \
                        offset [status $primary master_repl_offset] \
                        db 5 \
                        prefix $applied_cmds]

                    $primary multi
                    $primary incr c5
                    $primary publish ch_tx inside_tx
                    $primary rpush l5 y
                    $primary exec
                    append applied_cmds "[formatCommand select 5][formatCommand incr c5][formatCommand rpush l5 y]"
                    wait_for_ofs_sync $primary $replica
                    lappend checkpoints [dict create \
                        label "after_mixed_multi_db5" \
                        offset [status $primary master_repl_offset] \
                        db 5 \
                        prefix $applied_cmds]

                    # Step 5: Multi-DB commands (COPY ... DB, MOVE, SWAPDB) exercise double-selectDb.
                    $primary select 5
                    $primary set move_src mv_val
                    $primary set copy_src cp_val
                    $primary copy copy_src copy_dst db 0
                    $primary move move_src 0
                    $primary swapdb 5 6
                    $primary swapdb 5 6
                    append applied_cmds "[formatCommand select 5][formatCommand set move_src mv_val][formatCommand set copy_src cp_val][formatCommand copy copy_src copy_dst db 0][formatCommand move move_src 0][formatCommand swapdb 5 6][formatCommand swapdb 5 6]"
                    wait_for_ofs_sync $primary $replica
                    lappend checkpoints [dict create \
                        label "after_multidb_move_copy_swapdb" \
                        offset [status $primary master_repl_offset] \
                        db 5 \
                        prefix $applied_cmds]

                    # Step 6: Same-tick cross-DB PUBLISH (DB 0 -> DB 5 -> DB 0) + write in DB 0.
                    $primary select 0
                    $primary incr c0
                    append applied_cmds "[formatCommand select 0][formatCommand incr c0]"
                    wait_for_ofs_sync $primary $replica
                    aof_align_wait_flushed -1

                    set off_before_tick_gap [status $primary master_repl_offset]
                    set sel5 [formatCommand select 5]
                    set pub5 [formatCommand publish ch5 m5]
                    set sel0 [formatCommand select 0]
                    set w0 [formatCommand rpush l0 same_tick_after_db5]
                    aof_align_single_flush $primary $primary_host $primary_port 0 "${sel5}${pub5}${sel0}${w0}" 4
                    wait_for_ofs_sync $primary $replica
                    aof_align_wait_flushed -1
                    aof_align_wait_flushed 0
                    lappend checkpoints [dict create \
                        label "same_tick_gap_in_db5" \
                        offset [expr {$off_before_tick_gap + [string length $sel5] + [string length $pub5]}] \
                        db 5 \
                        prefix $applied_cmds]
                    append applied_cmds "${sel0}${w0}"

                    # Final write in DB 5 after a PING gap + EOF checkpoint (empty delta).
                    $primary debug replicate ping
                    $primary select 5
                    $primary rpush l5 final
                    append applied_cmds "[formatCommand select 5][formatCommand rpush l5 final]"
                    wait_for_ofs_sync $primary $replica
                    aof_align_wait_flushed -1
                    aof_align_wait_flushed 0
                    lappend checkpoints [dict create \
                        label "eof_empty_delta" \
                        offset [status $primary master_repl_offset] \
                        db 5 \
                        prefix $applied_cmds]

                    set p_data [read_binary_file [get_last_incr_aof_path $primary]]
                    set r_data [read_binary_file [get_last_incr_aof_path $replica]]
                    set p_blocks [aof_align_parse_blocks $p_data]
                    set r_blocks [aof_align_parse_blocks $r_data]
                    aof_align_assert_valid $p_blocks
                    aof_align_assert_valid $r_blocks

                    # Explicitly prove mid_offset fell strictly inside a single block containing #TS:.
                    set p_mid_blk [aof_align_find_interior_block $p_blocks $mid_offset]
                    assert {$p_mid_blk ne ""}
                    assert {[string first "#TS:" [dict get $p_mid_blk payload]] != -1}
                    assert {[dict get $p_mid_blk len] > [dict get $p_mid_blk resp_len]}
                    assert {[string first "#TS:" $r_data] != -1}

                    # Explicitly prove mid_block_before_aligned_multi fell strictly inside a block on primary.
                    assert {[aof_align_find_interior_block $p_blocks $off_mid_before_atx] ne ""}

                    set expected_digest [$primary debug digest]
                    assert_equal $expected_digest [$replica debug digest]

                    # Replay from EVERY checkpoint using BOTH primary's and replica's INCR AOF.
                    start_server {overrides {appendonly no save ""}} {
                        set target [srv 0 client]
                        set target_host [srv 0 host]
                        set target_port [srv 0 port]
                        foreach source_name {primary replica} blocks [list $p_blocks $r_blocks] {
                            foreach cp $checkpoints {
                                $target flushall
                                $target select 0
                                $target set base_k 0
                                set prefix [dict get $cp prefix]
                                if {$prefix ne ""} {
                                    aof_align_replay_resp $target_host $target_port 0 $prefix
                                }
                                set delta [aof_align_slice_from_offset $blocks [dict get $cp offset]]
                                if {[dict get $cp label] eq "eof_empty_delta"} {
                                    assert_equal "" $delta
                                }
                                aof_align_replay_resp $target_host $target_port [dict get $cp db] $delta
                                set got_digest [$target debug digest]
                                if {$got_digest ne $expected_digest} {
                                    fail "Digest mismatch replaying $source_name AOF from checkpoint '[dict get $cp label]' (offset=[dict get $cp offset], db=[dict get $cp db])"
                                }
                            }
                        }
                    }

                    aof_align_check_aof $primary
                    aof_align_check_aof $replica
                }

                test "Replica same-DB SELECT after full sync and FLUSHALL preserve alignment (integrity $integrity)" {
                    $primary flushall
                    $primary select 5
                    $primary set db5_init 1
                    wait_for_ofs_sync $primary $replica
                    $primary bgrewriteaof
                    aof_align_wait_aof_on $primary
                    $replica bgrewriteaof
                    aof_align_wait_aof_on $replica

                    # Write another key in DB 5 so both AOFs are in DB 5.
                    $primary select 5
                    $primary set db5_before_sync 2
                    wait_for_ofs_sync $primary $replica
                    aof_align_wait_flushed -1
                    aof_align_wait_flushed 0

                    # Attach a second replica to trigger a full sync on primary, which resets
                    # primary's replicas_eldb to -1 (RDB repl-stream-db = 0) and re-emits SELECT 5.
                    start_server {overrides {appendonly no save ""}} {
                        set r2 [srv 0 client]
                        $r2 replicaof $primary_host $primary_port
                        wait_for_sync $r2
                        set sync_offset [status $primary master_repl_offset]

                        $primary select 5
                        $primary set db5_after_sync 3
                        # Also test FLUSHALL after a PUBLISH gap.
                        $primary publish flush_gap_ch m
                        $primary flushall
                        $primary select 5
                        $primary set db5_after_flushall 4
                        wait_for_ofs_sync $primary $replica
                        aof_align_wait_flushed -2
                        aof_align_wait_flushed -1

                        set p_blocks [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $primary]]]
                        set r_blocks [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $replica]]]
                        aof_align_assert_valid $p_blocks
                        aof_align_assert_valid $r_blocks

                        # Replay from sync_offset starting in DB 0: db5_after_flushall must land in DB 5!
                        start_server {overrides {appendonly no save ""}} {
                            set target [srv 0 client]
                            foreach blocks [list $p_blocks $r_blocks] {
                                $target flushall
                                set delta [aof_align_slice_from_offset $blocks $sync_offset]
                                aof_align_replay_resp [srv 0 host] [srv 0 port] 0 $delta
                                $target select 5
                                assert_equal 4 [$target get db5_after_flushall]
                                assert_equal 0 [$target exists db5_after_sync]
                                $target select 0
                                assert_equal 0 [$target exists db5_after_flushall]
                            }
                        }
                    }

                    aof_align_check_aof $primary
                    aof_align_check_aof $replica
                }

                test "CMD_TOUCHES_ARBITRARY_KEYS lazy-expiring multiple keys aligns cleanly (integrity $integrity)" {
                    $primary debug set-active-expire 0
                    test_defer [list catch [list $primary debug set-active-expire 1]]

                    $primary flushall
                    $primary select 0
                    $primary set exp_k1 v1 px 50
                    $primary set exp_k2 v2 px 50
                    $primary set exp_k3 v3 px 50
                    wait_for_ofs_sync $primary $replica

                    # Wait until keys are past their TTL (active expire is disabled).
                    after 120
                    # Switch DB and emit a PUBLISH gap, then SCAN DB 0 to lazily expire all 3 keys
                    # in one propagatePendingCommands() call with numops > 1 and transaction == 0.
                    $primary select 5
                    $primary publish scan_gap_ch m
                    $primary select 0
                    assert_equal {0 {}} [$primary scan 0 count 100]
                    $primary set after_scan 1
                    wait_for_ofs_sync $primary $replica
                    aof_align_wait_flushed -1
                    aof_align_wait_flushed 0

                    set p_raw [read_binary_file [get_last_incr_aof_path $primary]]
                    set r_raw [read_binary_file [get_last_incr_aof_path $replica]]
                    # Verify SCAN itself emitted DEL/UNLINK for all 3 expired keys before after_scan.
                    foreach raw [list $p_raw $r_raw] {
                        set after_pos [string first "after_scan" $raw]
                        assert {$after_pos != -1}
                        set before_after [string range $raw 0 $after_pos]
                        foreach k {exp_k1 exp_k2 exp_k3} {
                            assert {[regexp -- "(?:\\\$3\r\nDEL|\\\$6\r\nUNLINK)\r\n\\\$6\r\n${k}\r\n" $before_after]}
                        }
                    }
                    assert_equal 0 [$primary exists exp_k1 exp_k2 exp_k3]
                    assert_equal 0 [$replica exists exp_k1 exp_k2 exp_k3]
                    aof_align_assert_valid [aof_align_parse_blocks $p_raw]
                    aof_align_assert_valid [aof_align_parse_blocks $r_raw]
                    aof_align_check_aof $primary
                    aof_align_check_aof $replica
                }

                test "Blocked clients woken during replicated command do not duplicate or stamp stale reploff (integrity $integrity)" {
                    # Regression test for handleClientsBlockedOnKeys() waking multiple clients
                    # between call(server.primary) and commandProcessed(server.primary):
                    # neither the replicated LPUSH nor any woken BLPOP may stamp the stale
                    # pre-LPUSH offset; all go out un-offset followed by a sync block at X+n.
                    $primary select 0
                    $primary del blpop_list
                    wait_for_ofs_sync $primary $replica
                    $replica bgrewriteaof
                    aof_align_wait_aof_on $replica

                    test_config_set $replica replica-read-only no
                    set rblock1 [valkey [srv 0 host] [srv 0 port] 0 $::tls]
                    test_defer [list catch [list $rblock1 close]]
                    set rblock2 [valkey [srv 0 host] [srv 0 port] 0 $::tls]
                    test_defer [list catch [list $rblock2 close]]
                    set expected_blocked 0
                    foreach rb [list $rblock1 $rblock2] {
                        $rb select 0
                        $rb write [formatCommand blpop blpop_list 0]
                        $rb flush
                        incr expected_blocked
                        wait_for_condition [expr {$::valgrind ? 500 : 100}] 50 {
                            [s 0 blocked_clients] == $expected_blocked
                        } else {
                            fail "Client $expected_blocked did not block on BLPOP"
                        }
                    }

                    set off_before [status $replica master_repl_offset]
                    $primary select 0
                    $primary lpush blpop_list item_one item_two
                    set rep1 [$rblock1 read]
                    set rep2 [$rblock2 read]
                    assert_equal {blpop_list item_two} $rep1
                    assert_equal {blpop_list item_one} $rep2
                    wait_for_ofs_sync $primary $replica
                    aof_align_wait_flushed 0
                    set off_after_lpush [status $replica master_repl_offset]
                    assert {$off_after_lpush > $off_before}

                    # Follow with a normal replicated write to confirm alignment resumes cleanly.
                    $primary set after_blpop ok
                    wait_for_ofs_sync $primary $replica
                    aof_align_wait_flushed 0
                    set off_after_set [status $replica master_repl_offset]

                    set raw [read_binary_file [get_last_incr_aof_path $replica]]
                    assert_equal 1 [regexp -all {item_one} $raw]
                    assert_equal 1 [regexp -all {item_two} $raw]

                    # Inspect every #HDR:v1; header after LPUSH: NO header after LPUSH may
                    # record a reploff below off_after_lpush (prevents stale pre-LPUSH offset).
                    set lpush_idx [string first "item_one" $raw]
                    assert {$lpush_idx != -1}
                    set tail_after_lpush [string range $raw $lpush_idx end]
                    set hdr_matches [regexp -all -inline {#HDR:v1;[^\r\n]+} $tail_after_lpush]
                    assert {[llength $hdr_matches] >= 2}
                    set seen_sync_at_lpush 0
                    set seen_after_set 0
                    foreach h $hdr_matches {
                        if {[regexp {reploff:(\d+);} $h _ roff]} {
                            assert {$roff >= $off_after_lpush}
                            if {$roff == $off_after_lpush} {
                                assert {[regexp {startoff:(\d+);} $h _ soff] && $soff == $off_after_lpush}
                                set seen_sync_at_lpush 1
                            }
                            if {$roff == $off_after_set} {
                                set seen_after_set 1
                            }
                        }
                    }
                    assert_equal 1 $seen_sync_at_lpush
                    assert_equal 1 $seen_after_set

                    if {$integrity eq "yes"} {
                        aof_align_assert_valid [aof_align_parse_blocks $raw]
                    }
                    aof_align_check_aof $replica

                    $replica debug loadaof
                    $replica select 0
                    assert_equal 0 [$replica llen blpop_list]
                    assert_equal ok [$replica get after_blpop]
                }

                test "Replica clean restart appends to existing INCR file after PSYNC +CONTINUE (integrity $integrity)" {
                    $replica bgrewriteaof
                    aof_align_wait_aof_on $replica
                    $replica config rewrite
                    $primary select 0
                    $primary set r_pre_restart 1
                    # Switch stream DB via PUBLISH before shutdown so aofRecordReplicationOffset()
                    # writes a startoff==reploff SELECT 5 block on shutdown.
                    $primary select 5
                    $primary publish ch_shutdown bye
                    wait_for_ofs_sync $primary $replica
                    aof_align_wait_flushed 0
                    set pre_restart_off [status $replica master_repl_offset]
                    set same_replid [status $replica master_replid]
                    set incr_before [get_last_incr_aof_path $replica]
                    $primary config resetstat

                    restart_server 0 true false
                    set replica [srv 0 client]
                    wait_for_sync $replica
                    assert_equal $same_replid [status $replica master_replid]
                    assert_equal 0 [status $primary sync_full]
                    assert_equal 1 [status $primary sync_partial_ok]
                    assert_equal $incr_before [get_last_incr_aof_path $replica]

                    $primary select 5
                    $primary set r_post_restart 2
                    $primary set r_post_restart_2 3
                    wait_for_ofs_sync $primary $replica
                    aof_align_wait_flushed 0

                    set r_blocks [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $replica]]]
                    aof_align_assert_valid $r_blocks

                    # Verify shutdown SELECT 5 sync block was written at pre_restart_off.
                    set seen_shutdown_select 0
                    set same_id_hdrs 0
                    foreach blk $r_blocks {
                        if {[dict get $blk reploff] == $pre_restart_off &&
                            [dict get $blk eff_startoff] == $pre_restart_off &&
                            [dict get $blk payload] eq [formatCommand SELECT 5]} {
                            set seen_shutdown_select 1
                        }
                        if {[dict get $blk has_replid] && [dict get $blk replid] eq $same_replid} {
                            assert_equal 1 [dict get $blk has_startoff]
                            incr same_id_hdrs
                        }
                    }
                    assert_equal 1 $seen_shutdown_select
                    assert {$same_id_hdrs >= 2}

                    # Verify delta replay across the restart offset reproduces post-restart writes in DB 5.
                    start_server {overrides {appendonly no save ""}} {
                        set target [srv 0 client]
                        set delta [aof_align_slice_from_offset $r_blocks $pre_restart_off]
                        aof_align_replay_resp [srv 0 host] [srv 0 port] 5 $delta
                        $target select 5
                        assert_equal 2 [$target get r_post_restart]
                        assert_equal 3 [$target get r_post_restart_2]
                        $target select 0
                        assert_equal 0 [$target exists r_post_restart]
                    }

                    aof_align_check_aof $replica
                }
            }
        }

        # Fixture 2: Independent standalone primary with a persistent replication backlog
        # (every test below works independently under --only).
        start_server [list overrides [concat $overrides {repl-backlog-ttl 0 repl-ping-replica-period 3600}]] {
            set sp [srv 0 client]
            set sp_host [srv 0 host]
            set sp_port [srv 0 port]
            # Briefly sync a throwaway replica so sp allocates its replication backlog.
            start_server {overrides {appendonly no save ""}} {
                set tmp_r [srv 0 client]
                $tmp_r replicaof $sp_host $sp_port
                wait_for_sync $tmp_r
            }

            test "Mid-tick replid change splits blocks so blocks never mix replids (integrity $integrity)" {
                $sp select 0
                $sp bgrewriteaof
                aof_align_wait_aof_on $sp
                $sp set init_id_k 1
                aof_align_wait_flushed 0

                set cur_replid [status $sp master_replid]
                set before_count [llength [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $sp]]]]

                # DEBUG CHANGE-REPL-ID between two writes in one deterministic flush.
                set batch "[formatCommand set pre_id 1][formatCommand debug change-repl-id][formatCommand set post_id 2]"
                assert_equal {OK OK OK} [aof_align_single_flush $sp $sp_host $sp_port 0 $batch 3]
                aof_align_wait_flushed 0

                set changed_replid [status $sp master_replid]
                assert {$changed_replid ne $cur_replid}
                set blocks [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $sp]]]
                aof_align_assert_valid $blocks
                assert_equal [expr {$before_count + 2}] [llength $blocks]
                set b_pre [lindex $blocks end-1]
                set b_post [lindex $blocks end]
                assert_equal $cur_replid [dict get $b_pre eff_replid]
                assert_equal $changed_replid [dict get $b_post eff_replid]
                assert_equal 1 [dict get $b_post has_replid]
                assert_equal 1 [dict get $b_post has_startoff]

                # Trailing DEBUG CHANGE-REPL-ID with no subsequent write emits a
                # trailing sync block carrying the new replid and startoff == reploff.
                set before_count [llength $blocks]
                set batch "[formatCommand set pre_tail_id 1][formatCommand debug change-repl-id]"
                assert_equal {OK OK} [aof_align_single_flush $sp $sp_host $sp_port 0 $batch 2]
                aof_align_wait_flushed 0

                set tail_replid [status $sp master_replid]
                assert {$tail_replid ne $changed_replid}
                set blocks [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $sp]]]
                aof_align_assert_valid $blocks
                assert_equal [expr {$before_count + 2}] [llength $blocks]
                set bt_pre [lindex $blocks end-1]
                set bt_sync [lindex $blocks end]
                assert_equal $changed_replid [dict get $bt_pre eff_replid]
                assert_equal $tail_replid [dict get $bt_sync eff_replid]
                assert_equal 1 [dict get $bt_sync has_replid]
                assert_equal 1 [dict get $bt_sync has_startoff]
                assert_equal 0 [dict get $bt_sync len]
                assert_equal [dict get $bt_sync eff_startoff] [dict get $bt_sync reploff]

                aof_align_check_aof $sp
            }

            test "Many blocks in one flush exceed inline capacity and IOV_MAX with accurate memory stats (integrity $integrity)" {
                # 550 interleaved SET + PUBLISH pairs + INFO persistence + MEMORY STATS + final SET
                # in a single deterministic flush (>550 blocks -> >1100 iovecs > IOV_MAX = 1024),
                # exercising heap spill in server.aof_blocks, flushAppendOnlyFile(), aofWritev()
                # chunking, and live pre-flush aofBufferMemUsage() accounting!
                $sp select 0
                $sp bgrewriteaof
                aof_align_wait_aof_on $sp

                set count 550
                set batch ""
                for {set i 0} {$i < $count} {incr i} {
                    append batch [formatCommand set "iov_k_$i" "v_$i"]
                    append batch [formatCommand publish iov_ch "m_$i"]
                }
                append batch [formatCommand info persistence]
                append batch [formatCommand memory stats]
                append batch [formatCommand set iov_k_final done]

                set replies [aof_align_single_flush $sp $sp_host $sp_port 0 $batch [expr {$count * 2 + 3}]]
                for {set i 0} {$i < $count} {incr i} {
                    assert_equal "OK" [lindex $replies [expr {$i * 2}]]
                    assert_equal 0 [lindex $replies [expr {$i * 2 + 1}]]
                }
                set info_pre [lindex $replies end-2]
                set mem_pre [lindex $replies end-1]
                assert_equal "OK" [lindex $replies end]
                aof_align_wait_flushed 0

                # Pre-flush MEMORY STATS must include the heap-spilled aof_blocks array
                # (capacity >= 1024 * 80 bytes > 40 KiB on top of aof_buf).
                set aof_buf_len_pre [getInfoProperty $info_pre aof_buffer_length]
                set aof_buf_mem_pre [dict get $mem_pre aof.buffer]
                assert {$aof_buf_len_pre > 0}
                assert {$aof_buf_mem_pre > $aof_buf_len_pre + 40000}
                set aof_buf_mem_post [dict get [$sp memory stats] aof.buffer]
                assert {$aof_buf_mem_post < $aof_buf_mem_pre}

                set blocks [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $sp]]]
                aof_align_assert_valid $blocks
                # Single flush ending in a SET produces exactly count + 1 blocks (zero trailing sync blocks!).
                assert_equal [expr {$count + 1}] [llength $blocks]
                assert_equal [status $sp master_repl_offset] [dict get [lindex $blocks end] reploff]

                aof_align_check_aof $sp
            }

            test "Lua server.set_repl(REPL_AOF and REPL_REPLICA) isolate cleanly (integrity $integrity)" {
                $sp select 0
                $sp set lua_init 1
                aof_align_wait_flushed 0
                set before_count [llength [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $sp]]]]

                # Two consecutive REPL_AOF scripts must NOT merge together (each is delta==0, resp_len>0),
                # and a REPL_REPLICA script creates a pure replication gap forcing startoff on the next write.
                set batch ""
                append batch [formatCommand set lua_pre 1]
                append batch [formatCommand eval "server.set_repl(server.REPL_AOF); server.call('set', 'lua_aof_1', '1'); return 1" 0]
                append batch [formatCommand eval "server.set_repl(server.REPL_AOF); server.call('set', 'lua_aof_2', '2'); return 2" 0]
                append batch [formatCommand set lua_mid 3]
                append batch [formatCommand eval "server.set_repl(server.REPL_REPLICA); server.call('set', 'lua_repl_only', '4'); return 4" 0]
                append batch [formatCommand set lua_post 5]
                set replies [aof_align_single_flush $sp $sp_host $sp_port 0 $batch 6]
                assert_equal {OK 1 2 OK 4 OK} $replies
                aof_align_wait_flushed 0

                set blocks [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $sp]]]
                aof_align_assert_valid $blocks
                # 5 blocks: [lua_pre], [lua_aof_1], [lua_aof_2], [lua_mid], [lua_post (with startoff after REPL_REPLICA gap)].
                assert_equal [expr {$before_count + 5}] [llength $blocks]
                set b_pre [lindex $blocks end-4]
                set b_aof1 [lindex $blocks end-3]
                set b_aof2 [lindex $blocks end-2]
                set b_mid [lindex $blocks end-1]
                set b_post [lindex $blocks end]
                assert_equal [expr {[dict get $b_pre reploff] - [dict get $b_pre eff_startoff]}] [dict get $b_pre resp_len]
                assert_equal [dict get $b_aof1 eff_startoff] [dict get $b_aof1 reploff]
                assert_equal [dict get $b_aof2 eff_startoff] [dict get $b_aof2 reploff]
                assert_equal [expr {[dict get $b_mid reploff] - [dict get $b_mid eff_startoff]}] [dict get $b_mid resp_len]
                assert_equal 1 [dict get $b_post has_startoff]
                assert {[dict get $b_post eff_startoff] > [dict get $b_mid reploff]}
                assert_equal [expr {[dict get $b_post reploff] - [dict get $b_post eff_startoff]}] [dict get $b_post resp_len]

                aof_align_check_aof $sp
            }

            test "Mid-tick CONFIG SET aof-replication-offsets toggles cover prefix, untracked tail, and off-path (integrity $integrity)" {
                test_config_set $sp aof-replication-offsets yes
                $sp select 0
                $sp config set aof-replication-offsets no
                $sp bgrewriteaof
                aof_align_wait_aof_on $sp

                # Case 1: write while off -> toggle on -> write while on (prefix split).
                set batch "[formatCommand set tog_off 1][formatCommand config set aof-replication-offsets yes][formatCommand set tog_on 2]"
                assert_equal {OK OK OK} [aof_align_single_flush $sp $sp_host $sp_port 0 $batch 3]
                aof_align_wait_flushed 0

                set raw [read_binary_file [get_last_incr_aof_path $sp]]
                set replid [status $sp master_replid]
                # tog_off MUST appear BEFORE the replid/startoff/reploff header covering tog_on!
                set hdr_pos [string first "replid:$replid;startoff:" $raw]
                assert {$hdr_pos != -1}
                set off_pos [string first "tog_off" $raw]
                set on_pos [string first "tog_on" $raw]
                assert {$off_pos != -1 && $off_pos < $hdr_pos}
                assert {$on_pos > $hdr_pos}
                if {$integrity eq "yes"} {
                    set blks [aof_align_parse_blocks $raw]
                    aof_align_assert_valid $blks
                    assert_equal 0 [dict get [lindex $blks 0] has_reploff]
                    assert_equal 1 [dict get [lindex $blks 1] has_reploff]
                }

                # Case 2: write while off -> toggle on with NO trailing write (exercises
                # has_untracked_tail and !last_block->has_repl trailing sync block!).
                # First right after BGREWRITEAOF (aof_stream_db_changed == 1 -> SELECT 0 sync block),
                # then after an aligned write (aof_stream_db_changed == 0 -> len:0 sync block).
                $sp config set aof-replication-offsets no
                $sp bgrewriteaof
                aof_align_wait_aof_on $sp
                set batch "[formatCommand set tail_off 1][formatCommand config set aof-replication-offsets yes]"
                assert_equal {OK OK} [aof_align_single_flush $sp $sp_host $sp_port 0 $batch 2]
                aof_align_wait_flushed 0

                set raw2 [read_binary_file [get_last_incr_aof_path $sp]]
                set tail_off_pos [string first "tail_off" $raw2]
                set sync_hdr_pos [string first "replid:$replid;startoff:" $raw2]
                assert {$tail_off_pos != -1 && $sync_hdr_pos > $tail_off_pos}
                if {$integrity eq "yes"} {
                    set blks2 [aof_align_parse_blocks $raw2]
                    aof_align_assert_valid $blks2
                    assert_equal 2 [llength $blks2]
                    assert_equal 0 [dict get [lindex $blks2 0] has_reploff]
                    assert_equal 1 [dict get [lindex $blks2 1] has_reploff]
                    assert_equal [formatCommand SELECT 0] [dict get [lindex $blks2 1] payload]
                    assert_equal [dict get [lindex $blks2 1] eff_startoff] [dict get [lindex $blks2 1] reploff]
                    assert_equal [status $sp master_repl_offset] [dict get [lindex $blks2 1] reploff]
                }

                # Now aof_stream_db_changed == 0: off -> write -> on emits len:0 trailing sync block.
                $sp config set aof-replication-offsets no
                set batch "[formatCommand set tail_off_zero 1][formatCommand config set aof-replication-offsets yes]"
                assert_equal {OK OK} [aof_align_single_flush $sp $sp_host $sp_port 0 $batch 2]
                aof_align_wait_flushed 0
                if {$integrity eq "yes"} {
                    set blks2b [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $sp]]]
                    aof_align_assert_valid $blks2b
                    assert_equal 0 [dict get [lindex $blks2b end-1] has_reploff]
                    assert_equal 1 [dict get [lindex $blks2b end] has_reploff]
                    assert_equal 0 [dict get [lindex $blks2b end] len]
                    assert_equal [dict get [lindex $blks2b end] eff_startoff] [dict get [lindex $blks2b end] reploff]
                    assert_equal [status $sp master_repl_offset] [dict get [lindex $blks2b end] reploff]
                }

                # Case 3: write while on -> toggle off -> write while off (must emit NO reploff header).
                $sp bgrewriteaof
                aof_align_wait_aof_on $sp
                set batch "[formatCommand set tog_on2 3][formatCommand config set aof-replication-offsets no][formatCommand set tog_off2 4]"
                assert_equal {OK OK OK} [aof_align_single_flush $sp $sp_host $sp_port 0 $batch 3]
                aof_align_wait_flushed 0
                set raw3 [read_binary_file [get_last_incr_aof_path $sp]]
                assert_no_match "*reploff:*" $raw3
                assert_no_match "*startoff:*" $raw3

                aof_align_check_aof $sp
                $sp debug loadaof
                $sp select 0
                assert_equal 3 [$sp get tog_on2]
                assert_equal 4 [$sp get tog_off2]
            }

            test "Clean restart appends to same INCR file with explicit replid and startoff (integrity $integrity)" {
                $sp config set aof-replication-offsets yes
                $sp config rewrite
                $sp select 0
                $sp bgrewriteaof
                aof_align_wait_aof_on $sp
                $sp set before_restart 1
                aof_align_wait_flushed 0
                set pre_replid [status $sp master_replid]
                set pre_off [status $sp master_repl_offset]
                set incr_before [get_last_incr_aof_path $sp]

                restart_server 0 true false
                set sp [srv 0 client]
                assert_equal $incr_before [get_last_incr_aof_path $sp]
                assert_equal $pre_replid [status $sp master_replid2]
                assert_equal [expr {$pre_off + 1}] [status $sp second_repl_offset]
                set new_replid [status $sp master_replid]
                assert {$new_replid ne $pre_replid}

                $sp set after_restart 2
                $sp set after_restart_2 3
                aof_align_wait_flushed 0

                set blocks [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $sp]]]
                aof_align_assert_valid $blocks

                # Verify pre-restart shutdown sync block (no gap -> omitted startoff)
                # and that the block containing the first post-restart write explicitly
                # records the new replid and startoff.
                set found_shutdown 0
                set found_post_write 0
                foreach blk $blocks {
                    if {[dict get $blk eff_replid] eq $pre_replid &&
                        [dict get $blk reploff] == $pre_off &&
                        [dict get $blk payload] eq [formatCommand SELECT 0]} {
                        assert_equal 0 [dict get $blk has_startoff]
                        set found_shutdown 1
                    }
                    if {[string first "after_restart" [dict get $blk payload]] != -1 &&
                        [string first "after_restart_2" [dict get $blk payload]] == -1} {
                        assert_equal 1 [dict get $blk has_replid]
                        assert_equal $new_replid [dict get $blk replid]
                        assert_equal 1 [dict get $blk has_startoff]
                        set found_post_write 1
                    }
                }
                assert_equal 1 $found_shutdown
                assert_equal 1 $found_post_write

                aof_align_check_aof $sp
            }
        }
    }

    # Dedicated standalone lifecycle & edge-case tests (each self-contained for --only).
    test "appendfsync everysec with mid-block #TS: inside a merged aligned block" {
        start_server {overrides {appendonly yes aof-replication-offsets yes aof-integrity-check yes appendfsync everysec aof-timestamp-enabled no repl-backlog-ttl 0}} {
            set sp [srv 0 client]
            set sp_host [srv 0 host]
            set sp_port [srv 0 port]
            start_server {overrides {appendonly no save ""}} {
                set tmp_r [srv 0 client]
                $tmp_r replicaof $sp_host $sp_port
                wait_for_sync $tmp_r
            }
            $sp select 0
            $sp bgrewriteaof
            aof_align_wait_aof_on $sp
            $sp set everysec_init 1
            aof_align_wait_flushed 0

            # Enabling aof-timestamp-enabled mid-batch puts #TS: strictly BETWEEN
            # mid_ts_1 and mid_ts_2 inside ONE merged aligned block (exercising
            # aof_buf_ts_bytes subtraction in aofAlignmentFinishUnit() on a merged unit!).
            set off_before [status $sp master_repl_offset]
            set c1 [formatCommand set mid_ts_1 v1]
            set c_cfg [formatCommand config set aof-timestamp-enabled yes]
            set c2 [formatCommand set mid_ts_2 v2]
            set c3 [formatCommand set mid_ts_3 v3]
            set replies [aof_align_single_flush $sp $sp_host $sp_port 0 "${c1}${c_cfg}${c2}${c3}" 4]
            assert_equal {OK OK OK OK} $replies
            aof_align_wait_flushed 0

            set blocks [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $sp]]]
            aof_align_assert_valid $blocks
            set merged [lindex $blocks end]
            assert_equal 3 [llength [dict get $merged cmds]]
            set ts_idx [string first "#TS:" [dict get $merged payload]]
            set c1_idx [string first "mid_ts_1" [dict get $merged payload]]
            set c2_idx [string first "mid_ts_2" [dict get $merged payload]]
            # Prove #TS: is strictly BETWEEN cmd 1 and cmd 2 inside the merged block!
            assert {$c1_idx != -1 && $ts_idx > $c1_idx && $c2_idx > $ts_idx}
            assert_equal [expr {[dict get $merged reploff] - [dict get $merged eff_startoff]}] [dict get $merged resp_len]
            assert {[dict get $merged len] > [dict get $merged resp_len]}

            # Slice before #TS: (after c1) and after #TS: (after c2) and verify exact replay!
            set off_after_c1 [expr {$off_before + [string length $c1]}]
            set off_after_c2 [expr {$off_after_c1 + [string length $c2]}]
            start_server {overrides {appendonly no save ""}} {
                set target [srv 0 client]
                $target flushall
                $target select 0
                aof_align_replay_resp [srv 0 host] [srv 0 port] 0 [aof_align_slice_from_offset $blocks $off_after_c1]
                assert_equal 0 [$target exists mid_ts_1]
                assert_equal v2 [$target get mid_ts_2]
                assert_equal v3 [$target get mid_ts_3]

                $target flushall
                $target select 0
                aof_align_replay_resp [srv 0 host] [srv 0 port] 0 [aof_align_slice_from_offset $blocks $off_after_c2]
                assert_equal 0 [$target exists mid_ts_1]
                assert_equal 0 [$target exists mid_ts_2]
                assert_equal v3 [$target get mid_ts_3]
            }

            aof_align_check_aof $sp
        }
    }

    test "Standalone primary repl_backlog NULL -> non-NULL -> NULL and un-offset block merge" {
        start_server {overrides {appendonly yes aof-replication-offsets yes aof-integrity-check yes appendfsync always repl-backlog-ttl 1}} {
            set sp [srv 0 client]
            set sp_host [srv 0 host]
            set sp_port [srv 0 port]
            $sp select 0
            $sp bgrewriteaof
            aof_align_wait_aof_on $sp

            # No backlog yet: two writes in one flush merge as one un-offset block (!has_repl && !last->has_repl).
            assert_equal {OK OK} [aof_align_single_flush $sp $sp_host $sp_port 0 "[formatCommand set nb1 v1][formatCommand set nb2 v2]" 2]
            aof_align_wait_flushed 0
            set blocks [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $sp]]]
            assert_equal 1 [llength $blocks]
            assert_equal 0 [dict get [lindex $blocks 0] has_reploff]
            assert_equal 2 [aof_align_count_units [dict get [lindex $blocks 0] cmds]]

            # Attach replica -> repl_backlog becomes non-NULL -> next write emits replid + startoff + reploff.
            start_server {overrides {appendonly no save ""}} {
                set r [srv 0 client]
                $r replicaof $sp_host $sp_port
                wait_for_sync $r
                $sp set with_bl 1
                aof_align_wait_flushed -1
            }
            set blocks [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $sp]]]
            aof_align_assert_valid $blocks
            assert_equal 1 [dict get [lindex $blocks end] has_replid]
            assert_equal 1 [dict get [lindex $blocks end] has_startoff]
            assert_equal 1 [dict get [lindex $blocks end] has_reploff]

            # After replica disconnects and repl-backlog-ttl expires, repl_backlog returns to NULL.
            wait_for_condition [expr {$::valgrind ? 500 : 100}] 100 {
                [status $sp repl_backlog_active] == 0
            } else {
                fail "Replication backlog did not expire"
            }
            $sp set after_bl_gone 1
            aof_align_wait_flushed 0
            set blocks [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $sp]]]
            aof_align_assert_valid $blocks
            assert_equal 0 [dict get [lindex $blocks end] has_reploff]

            aof_align_check_aof $sp
        }
    }

    test "AOF_WAIT_REWRITE active writes, killed rewrite cleanup, multi-INCR failure, and stopAppendOnly" {
        start_server {overrides {appendonly no aof-replication-offsets yes aof-integrity-check yes appendfsync always repl-backlog-ttl 0}} {
            set sp [srv 0 client]
            set sp_host [srv 0 host]
            set sp_port [srv 0 port]
            start_server {overrides {appendonly no save ""}} {
                set tmp_r [srv 0 client]
                $tmp_r replicaof $sp_host $sp_port
                wait_for_sync $tmp_r
            }

            $sp select 0
            for {set i 0} {$i < 50} {incr i} {
                $sp set "init_$i" "val_$i"
            }

            # Slow down initial AOF rewrite so writes + PUBLISH gaps execute during AOF_WAIT_REWRITE.
            test_config_set $sp rdb-key-save-delay 50000
            $sp config set appendonly yes
            wait_for_condition [expr {$::valgrind ? 500 : 100}] 50 {
                [s 0 aof_rewrite_in_progress] == 1
            } else {
                fail "Initial AOF rewrite did not start"
            }

            # Writes + PUBLISH gap during AOF_WAIT_REWRITE -> then kill child to hit cleanup path.
            # Reduce rdb-key-save-delay BEFORE killing child #1 so serverCron's automatic
            # AOF_WAIT_REWRITE retry uses the shorter delay (parent config does not affect child #1).
            $sp set wait_rw_killed_1 a
            $sp publish wait_rw_gap m
            $sp set wait_rw_killed_2 b
            aof_align_wait_flushed 0
            $sp config set rdb-key-save-delay 10000
            set killed_pid [get_child_pid 0]
            assert {$killed_pid ne ""}
            catch {exec kill -9 $killed_pid}
            wait_for_condition [expr {$::valgrind ? 500 : 100}] 50 {
                [s 0 aof_rewrites_consecutive_failures] == 1 &&
                [s 0 aof_rewrite_in_progress] == 1
            } else {
                fail "Killed AOF_WAIT_REWRITE child did not trigger automatic retry rewrite"
            }

            # Write + PUBLISH while the retried AOF_WAIT_REWRITE child succeeds.
            $sp set wait_rw_ok_1 a
            $sp publish wait_rw_gap_2 m
            $sp set wait_rw_ok_2 b
            $sp config set rdb-key-save-delay 0
            aof_align_wait_aof_on $sp
            aof_align_wait_flushed 0

            set blocks [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $sp]]]
            aof_align_assert_valid $blocks
            aof_align_check_aof $sp

            # Failed BGREWRITEAOF in AOF_ON leaves two INCR files in the manifest; validate both.
            $sp config set rdb-key-save-delay 50000
            set incr1 [get_last_incr_aof_path $sp]
            $sp bgrewriteaof
            wait_for_condition [expr {$::valgrind ? 500 : 100}] 50 {
                [s 0 aof_rewrite_in_progress] == 1
            } else {
                fail "Second BGREWRITEAOF did not start"
            }
            $sp set in_incr2_1 x
            $sp publish in_incr2_gap m
            $sp set in_incr2_2 y
            aof_align_wait_flushed 0
            set killed_pid2 [get_child_pid 0]
            assert {$killed_pid2 ne ""}
            catch {exec kill -9 $killed_pid2}
            $sp config set rdb-key-save-delay 0
            wait_for_condition [expr {$::valgrind ? 500 : 100}] 50 {
                [s 0 aof_rewrite_in_progress] == 0
            } else {
                fail "Killed AOF_ON rewrite child did not exit"
            }
            set incr2 [get_last_incr_aof_path $sp]
            assert {$incr2 ne $incr1}
            aof_align_assert_valid [aof_align_parse_blocks [read_binary_file $incr1]]
            aof_align_assert_valid [aof_align_parse_blocks [read_binary_file $incr2]]
            aof_align_check_aof $sp

            # stopAppendOnly() -> startAppendOnly() (appendonly yes -> no -> yes).
            $sp config set appendonly no
            $sp set while_aof_off 1
            $sp config set appendonly yes
            aof_align_wait_aof_on $sp
            $sp set after_re_enable 2
            aof_align_wait_flushed 0
            aof_align_assert_valid [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $sp]]]
            aof_align_check_aof $sp
        }
    }

    test "3-node failover +CONTINUE <new_replid> preserves alignment and stream DB" {
        set overrides {appendonly yes aof-replication-offsets yes aof-integrity-check yes appendfsync always repl-ping-replica-period 3600}
        start_server [list overrides $overrides] {
            set p [srv 0 client]
            set p_host [srv 0 host]
            set p_port [srv 0 port]
            start_server [list overrides $overrides] {
                set r1 [srv 0 client]
                set r1_host [srv 0 host]
                set r1_port [srv 0 port]
                $r1 replicaof $p_host $p_port
                wait_for_sync $r1
                aof_align_wait_aof_on $r1

                start_server [list overrides $overrides] {
                    set r2 [srv 0 client]
                    $r2 replicaof $p_host $p_port
                    wait_for_sync $r2
                    aof_align_wait_aof_on $r2

                    $p select 5
                    $p set pre_failover 1
                    wait_for_ofs_sync $p $r1
                    wait_for_ofs_sync $p $r2
                    aof_align_wait_flushed 0
                    set failover_off [status $p master_repl_offset]

                    # Promote R1 -> new replid; point R2 at R1 (+CONTINUE <new_replid>).
                    $r1 replicaof no one
                    set new_replid [status $r1 master_replid]
                    $r1 config resetstat
                    $r2 replicaof $r1_host $r1_port
                    wait_for_sync $r2
                    assert_equal 0 [status $r1 sync_full]
                    assert_equal 1 [status $r1 sync_partial_ok]

                    # Write on R1 in DB 5 (same DB as before failover) and then in DB 0.
                    $r1 select 5
                    $r1 set post_failover_db5 2
                    $r1 select 0
                    $r1 set post_failover_db0 3
                    wait_for_ofs_sync $r1 $r2
                    aof_align_wait_flushed 0

                    set r2_blocks [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $r2]]]
                    aof_align_assert_valid $r2_blocks

                    set seen_new_id 0
                    foreach blk $r2_blocks {
                        if {[dict get $blk has_replid] && [dict get $blk replid] eq $new_replid} {
                            assert_equal 1 [dict get $blk has_startoff]
                            set seen_new_id 1
                            break
                        }
                    }
                    assert_equal 1 $seen_new_id

                    # Delta-replay R2's INCR AOF from failover_off (in DB 5): post_failover_db5 in DB 5, post_failover_db0 in DB 0.
                    start_server {overrides {appendonly no save ""}} {
                        set target [srv 0 client]
                        set delta [aof_align_slice_from_offset $r2_blocks $failover_off]
                        aof_align_replay_resp [srv 0 host] [srv 0 port] 5 $delta
                        $target select 5
                        assert_equal 2 [$target get post_failover_db5]
                        $target select 0
                        assert_equal 3 [$target get post_failover_db0]
                    }

                    aof_align_check_aof $r2
                }
            }
        }
    }

    test "Dual-channel replication INCR AOF satisfies start-point alignment and delta replay" {
        start_server {overrides {repl-diskless-sync yes repl-diskless-sync-delay 0 dual-channel-replication-enabled yes rdbcompression no repl-ping-replica-period 3600}} {
            set p [srv 0 client]
            set p_host [srv 0 host]
            set p_port [srv 0 port]
            populate 500 base 500

            start_server {overrides {appendonly yes aof-replication-offsets yes aof-integrity-check yes appendfsync always repl-diskless-load disabled dual-channel-replication-enabled yes loading-process-events-interval-bytes 1024}} {
                set r [srv 0 client]
                set retries [expr {$::valgrind ? 1000 : 200}]
                test_config_set $r key-load-delay 30000
                $r replicaof $p_host $p_port
                wait_for_condition $retries 50 {
                    [status $r loading] == 1 &&
                    [string match "*slave*,state=bg_transfer*,type=main-channel*" [$p info replication]]
                } else {
                    fail "Dual-channel sync didn't start"
                }

                # Buffer writes + PUBLISH gap + DB switch while RDB is loading.
                set buf_before [status $r replicas_repl_buffer_size]
                set val [string repeat x 1000]
                for {set i 0} {$i < 25} {incr i} {
                    $p set dc_k_$i $val-$i
                }
                $p publish dc_gap_ch m
                $p select 5
                $p set dc_db5_k v5
                set dc_mid_off [status $p master_repl_offset]
                wait_for_condition $retries 50 {
                    [status $r loading] == 1 &&
                    [status $r replicas_repl_buffer_size] > $buf_before
                } else {
                    fail "Replica didn't buffer writes during dual-channel RDB load"
                }

                $r config set key-load-delay 0
                wait_for_condition [expr {$::valgrind ? 500 : 100}] 100 {
                    [s -1 rdb_bgsave_in_progress] == 0 && [status $r master_link_status] eq "up"
                } else {
                    fail "Dual-channel sync didn't finish"
                }
                aof_align_wait_aof_on $r

                $p select 5
                $p set dc_after_sync ok
                wait_for_ofs_sync $p $r
                aof_align_wait_flushed 0

                set r_blocks [aof_align_parse_blocks [read_binary_file [get_last_incr_aof_path $r]]]
                aof_align_assert_valid $r_blocks
                aof_align_check_aof $r
                assert_equal [$p debug digest] [$r debug digest]

                # Verify delta replay from the mid-RDB-load checkpoint reproduces dc_after_sync in DB 5.
                start_server {overrides {appendonly no save ""}} {
                    set target [srv 0 client]
                    set delta [aof_align_slice_from_offset $r_blocks $dc_mid_off]
                    aof_align_replay_resp [srv 0 host] [srv 0 port] 5 $delta
                    $target select 5
                    assert_equal ok [$target get dc_after_sync]
                    assert_equal 0 [$target exists dc_db5_k]
                    $target select 0
                    assert_equal 0 [$target exists dc_after_sync]
                }
            }
        }
    }
}
