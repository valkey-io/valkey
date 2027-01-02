set ::base_aof_suffix ".base"
set ::incr_aof_suffix ".incr"
set ::manifest_suffix ".manifest"
set ::aof_format_suffix ".aof"
set ::rdb_format_suffix ".rdb"

proc get_full_path {dir filename} {
    set _ [format "%s/%s" $dir $filename]
}

proc join_path {dir1 dir2} {
    return [format "%s/%s" $dir1 $dir2]
}

proc get_valkey_dir {} {
    set config [srv config]
    set _ [dict get $config "dir"]
}

proc check_file_exist {dir filename} {
    set file_path [get_full_path $dir $filename]
    return [file exists $file_path]
}

proc del_file {dir filename} {
    set file_path [get_full_path $dir $filename]
    catch {exec rm -rf $file_path}
}

proc get_cur_base_aof_name {manifest_filepath} {
    set fp [open $manifest_filepath r+]
    set lines {}
    while {1} {
        set line [gets $fp]
        if {[eof $fp]} {
           close $fp
           break;
        }

        lappend lines $line
    }

    if {[llength $lines] == 0} {
        return ""
    }

    foreach line $lines {
        if {[string match "#*" $line]} {
            continue
        }
        set parts [split $line " "]
        if {[llength $parts] < 6} {
            continue
        }
        set aofname [lindex $parts 1]
        set aoftype [lindex $parts 5]
        if { $aoftype eq "b" } {
            return $aofname
        }
    }

    return ""
}

proc get_last_incr_aof_name {manifest_filepath} {
    set fp [open $manifest_filepath r+]
    set lines {}
    while {1} {
        set line [gets $fp]
        if {[eof $fp]} {
           close $fp
           break;
        }

        lappend lines $line
    }

    if {[llength $lines] == 0} {
        return ""
    }

    # Iterate backwards to find the last incr file, ignoring comments
    for {set i [expr [llength $lines] - 1]} {$i >= 0} {incr i -1} {
        set line [lindex $lines $i]
        if {[string match "#*" $line]} {
            continue
        }
        set parts [split $line " "]
        if {[llength $parts] < 6} {
            continue
        }
        set aofname [lindex $parts 1]
        set aoftype [lindex $parts 5]
        if { $aoftype eq "i" } {
            return $aofname
        }
    }

    return ""
}

proc get_last_incr_aof_path {r} {
    set dir [lindex [$r config get dir] 1]
    set appenddirname [lindex [$r config get appenddirname] 1]
    set appendfilename [lindex [$r config get appendfilename] 1]
    set manifest_filepath [file join $dir $appenddirname $appendfilename$::manifest_suffix]
    set last_incr_aof_name [get_last_incr_aof_name $manifest_filepath]
    if {$last_incr_aof_name == ""} {
        return ""
    }
    return [file join $dir $appenddirname $last_incr_aof_name]
}

proc get_base_aof_path {r} {
    set dir [lindex [$r config get dir] 1]
    set appenddirname [lindex [$r config get appenddirname] 1]
    set appendfilename [lindex [$r config get appendfilename] 1]
    set manifest_filepath [file join $dir $appenddirname $appendfilename$::manifest_suffix]
    set cur_base_aof_name [get_cur_base_aof_name $manifest_filepath]
    if {$cur_base_aof_name == ""} {
        return ""
    }
    return [file join $dir $appenddirname $cur_base_aof_name]
}

proc assert_aof_manifest_content {manifest_path content} {
    set fp [open $manifest_path r+]
    set lines {}
    while {1} {
        set line [gets $fp]
        if {[eof $fp]} {
           close $fp
           break;
        }

        lappend lines $line
    }

    assert_equal [llength $lines] [llength $content]

    for { set i 0 } { $i < [llength $lines] } {incr i} {
        assert_equal [lindex $lines $i] [lindex $content $i]
    }
}

proc clean_aof_persistence {aof_dirpath} {
    catch {eval exec rm -rf [glob $aof_dirpath]}
}

proc append_to_manifest {str} {
    upvar fp fp
    puts -nonewline $fp $str
}

proc create_aof_manifest {dir aof_manifest_file code} {
    create_aof_dir $dir
    upvar fp fp
    set fp [open $aof_manifest_file w+]
    uplevel 1 $code
    close $fp
}

proc append_to_aof {str} {
    upvar fp fp
    puts -nonewline $fp $str
}

proc create_aof {dir aof_file code} {
    create_aof_dir $dir
    upvar fp fp
    set fp [open $aof_file w+]
    uplevel 1 $code
    close $fp
}

proc create_aof_dir {dir_path} {
    file mkdir $dir_path
}

proc start_server_aof {overrides code} {
    upvar defaults defaults srv srv server_path server_path aof_basename aof_basename aof_dirpath aof_dirpath aof_manifest_file aof_manifest_file aof_manifest_file2 aof_manifest_file2
    set config [concat $defaults $overrides]
    start_server [list overrides $config keep_persistence true] $code
}

proc start_server_aof_ex {overrides options code} {
    upvar defaults defaults srv srv server_path server_path
    set config [concat $defaults $overrides]
    start_server [concat [list overrides $config keep_persistence true] $options] $code
}

# CRC-64/Jones as computed by crc64() in src/crc64.c (reflected, no final xor).
proc crc64 {crc data} {
    if {![info exists ::crc64_table]} {
        set ::crc64_table {}
        for {set i 0} {$i < 256} {incr i} {
            set c $i
            for {set j 0} {$j < 8} {incr j} {
                if {$c & 1} {
                    set c [expr {($c >> 1) ^ 0x95ac9329ac4bc9b5}]
                } else {
                    set c [expr {$c >> 1}]
                }
            }
            lappend ::crc64_table $c
        }
    }
    binary scan $data cu* bytes
    foreach b $bytes {
        set crc [expr {[lindex $::crc64_table [expr {($crc ^ $b) & 0xff}]] ^ ($crc >> 8)}]
    }
    return $crc
}

proc append_binary_file {path data} {
    set fp [open $path a]
    fconfigure $fp -translation binary
    puts -nonewline $fp $data
    close $fp
}

# Returns the running checksum after the last integrity block in an AOF file.
proc aof_last_block_checksum {path} {
    set checksums [regexp -all -inline {#HDR:v1;[^\r\n]*checksum:([0-9]+);[^\r\n]*\r\n} [read_binary_file $path]]
    return [lindex $checksums end]
}

# Builds an integrity block (header and payload) chained from the running checksum
# `seed`, as flushAppendOnlyFile() writes it. The header's len defaults to the payload
# length; a smaller len leaves the rest of the payload outside the block. `before` and
# `after` hold additional header fields to put before len and after checksum, e.g.
# "foo:bar;".
proc aof_integrity_block {seed payload {len {}} {before {}} {after {}}} {
    if {$len eq {}} {set len [string length $payload]}
    set prefix "#HDR:v1;${before}len:$len;checksum:"
    set suffix ";$after\r\n"
    set checksum [crc64 [crc64 [crc64 $seed $prefix] $suffix] [string range $payload 0 [expr {$len - 1}]]]
    return "$prefix$checksum$suffix$payload"
}

# Returns the active AOF manifest path for client `r`.
proc aof_manifest_path {r} {
    set dir [lindex [$r config get dir] 1]
    set appenddirname [lindex [$r config get appenddirname] 1]
    set appendfilename [lindex [$r config get appendfilename] 1]
    return [file join $dir $appenddirname $appendfilename$::manifest_suffix]
}

# Waits until no AOF rewrite is in progress or scheduled.
proc wait_for_no_rewrite {r} {
    wait_for_condition [expr {$::valgrind ? 500 : 50}] 100 {
        [set info [$r info persistence]] ne "" &&
        [getInfoProperty $info aof_rewrite_in_progress] == 0 &&
        [getInfoProperty $info aof_rewrite_scheduled] == 0
    } else {
        fail "AOF rewrite didn't finish"
    }
}

# Force-kills the server at `level` (simulating a crash) and waits for it to exit.
proc sigkill_server {level} {
    mark_sigkilled_server $level
    catch {exec kill -9 [srv $level pid]}
    wait_for_condition 50 100 {
        ![is_alive [srv $level pid]]
    } else {
        fail "Killed server did not exit"
    }
}

# Waits for pending AOF writes to flush, SIGKILLs the server at `level`, and
# restarts it so shutdown does not write anything extra.
proc restart_killed_server {level} {
    wait_for_condition 50 100 {
        [s $level aof_buffer_length] == 0
    } else {
        fail "AOF buffer wasn't written"
    }
    sigkill_server $level
    restart_server $level true false
}

# Starts BGREWRITEAOF with serverCron paused so the parent does not reap or
# publish the child until the caller runs `debug pause-cron 0`. This does not
# keep the child process alive; use rdb-key-save-delay when killing the child.
proc hold_aof_rewrite {r} {
    test_defer_fail [list catch [list $r debug pause-cron 0]]
    $r debug pause-cron 1
    $r bgrewriteaof
    assert_equal 1 [status $r aof_rewrite_in_progress]
}
