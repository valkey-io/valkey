proc randstring {min max {type binary}} {
    set len [expr {$min+int(rand()*($max-$min+1))}]
    set output {}
    if {$type eq {binary}} {
        set minval 0
        set maxval 255
    } elseif {$type eq {alpha} || $type eq {simplealpha}} {
        set minval 48
        set maxval 122
    } elseif {$type eq {compr}} {
        set minval 48
        set maxval 52
    }
    while {$len} {
        set num [expr {$minval+int(rand()*($maxval-$minval+1))}]
        set rr [format "%c" $num]
        if {$type eq {simplealpha} && ![string is alnum $rr]} {continue}
        if {$type eq {alpha} && $num eq 92} {continue} ;# avoid putting '\' char in the string, it can mess up TCL processing
        append output $rr
        incr len -1
    }
    return $output
}

# Read and write files without applying Tcl text translations. These helpers
# are shared by persistence tests that inspect or mutate serialized data.
proc read_binary_file_prefix {path count} {
    set fd [open $path r]
    fconfigure $fd -translation binary
    set prefix [read $fd $count]
    close $fd
    return $prefix
}

proc read_binary_file {path} {
    set fd [open $path r]
    fconfigure $fd -translation binary
    set data [read $fd]
    close $fd
    return $data
}

# Compare two files without reading them entirely into memory, and without relying
# on an external tool like cmp, which isn't available in every test environment.
proc files_are_identical {path1 path2} {
    if {[file size $path1] != [file size $path2]} {
        return 0
    }
    set fd1 [open $path1 r]
    set fd2 [open $path2 r]
    fconfigure $fd1 -translation binary
    fconfigure $fd2 -translation binary
    set identical 1
    while {1} {
        set chunk1 [read $fd1 65536]
        set chunk2 [read $fd2 65536]
        if {$chunk1 ne $chunk2} {
            set identical 0
            break
        }
        if {$chunk1 eq ""} break
    }
    close $fd1
    close $fd2
    return $identical
}

proc write_binary_file {path data} {
    set fd [open $path w]
    fconfigure $fd -translation binary
    puts -nonewline $fd $data
    close $fd
}

# Create keys of all data types with predictable/consistent names for verification
proc createComplexDatasetForVerification {r count {prefix ""}} {
    for {set i 0} {$i < $count} {incr i} {
        # String keys
        {*}$r set ${prefix}before_$i "value_before_$i"
        {*}$r set ${prefix}int_$i [expr {42 + $i}]
        {*}$r set ${prefix}bits_$i "\x0f"
        
        # List keys
        {*}$r lpush ${prefix}lst_$i "L2" "L1"
        {*}$r rpush ${prefix}lst_$i "R1" "R2"
        
        # Set keys
        {*}$r sadd ${prefix}set_$i "B1" "B2"
        {*}$r sadd ${prefix}iset_$i 12 34
        
        # Sorted set keys
        {*}$r zadd ${prefix}zset_$i 1 "Z1" 2 "Z2"
        
        # Hash keys
        {*}$r hset ${prefix}hash_$i "H1" "a"
        {*}$r hset ${prefix}hash_$i "H2" 1
        
        # HyperLogLog
        {*}$r pfadd ${prefix}hll_$i "PF1"
        
        # Geo
        {*}$r geoadd ${prefix}geo_$i -122.335167 47.608013 "seattle"
        {*}$r geosearchstore ${prefix}geo_set_$i ${prefix}geo_$i FROMLONLAT -122.335167 47.608013 BYRADIUS 10 mi
        
        # Stream
        {*}$r xadd ${prefix}stream_$i "*" "D1" "V1"
        {*}$r xgroup create ${prefix}stream_$i ${prefix}group_$i 0 MKSTREAM
    }
}

# Path of the RDB file a server saves to (dir + dbfilename).
proc server_rdb_path {client} {
    return [file join [lindex [$client config get dir] 1] [lindex [$client config get dbfilename] 1]]
}

# Useful for some test
proc zlistAlikeSort {a b} {
    if {[lindex $a 0] > [lindex $b 0]} {return 1}
    if {[lindex $a 0] < [lindex $b 0]} {return -1}
    string compare [lindex $a 1] [lindex $b 1]
}

# Return all log lines starting with the first line that contains a warning.
# Generally, this will be an assertion error with a stack trace.
proc crashlog_from_file {filename} {
    set lines [split [exec cat $filename] "\n"]
    set matched 0
    set logall 0
    set result {}
    foreach line $lines {
        if {[string match {*BUG REPORT START*} $line]} {
            set logall 1
        }
        if {[regexp {^\[\d+\]\s+\d+\s+\w+\s+\d{2}:\d{2}:\d{2} \#} $line]} {
            set matched 1
        }
        if {$logall || $matched} {
            lappend result $line
        }
    }
    join $result "\n"
}

# Return sanitizer log lines
proc sanitizer_errors_from_file {filename} {
    set log [exec cat $filename]
    set lines [split [exec cat $filename] "\n"]

    foreach line $lines {
        # Ignore huge allocation warnings
        if ([string match {*WARNING: AddressSanitizer failed to allocate*} $line]) {
            continue
        }

        # GCC UBSAN output does not contain 'Sanitizer' but 'runtime error'.
        if {[string match {*runtime error*} $line] ||
            [string match {*Sanitizer*} $line]} {
            return $log
        }
    }

    return ""
}

proc getInfoProperty {infostr property} {
    if {[regexp -lineanchor "^$property:(.*?)\r\n" $infostr _ value]} {
        return $value
    }
}

# Return value for INFO property
proc status {r property} {
    set _ [getInfoProperty [{*}$r info] $property]
}

proc waitForBgsave r {
    while 1 {
        if {[status $r rdb_bgsave_in_progress] eq 1} {
            if {$::verbose} {
                puts -nonewline "\nWaiting for background save to finish... "
                flush stdout
            }
            after 50
        } else {
            break
        }
    }
}

proc waitForBgrewriteaof r {
    while 1 {
        if {[status $r aof_rewrite_in_progress] eq 1} {
            if {$::verbose} {
                puts -nonewline "\nWaiting for background AOF rewrite to finish... "
                flush stdout
            }
            after 50
        } else {
            break
        }
    }
}

proc wait_for_sync {r {maxtries 50} {delay 100}} {
    # A replica that fails to load the payload terminates, so catch the error
    # from the lost connection and report it as a test failure rather than
    # letting it surface as an I/O error aborting the whole run.
    wait_for_condition $maxtries $delay {
        [catch {status $r master_link_status} res] == 0 && $res eq "up"
    } else {
        fail "replica didn't sync in time (master_link_status: '$res')"
    }
}

proc wait_replica_online r {
    wait_for_condition 50 100 {
        [string match "*slave0:*,state=online*" [$r info replication]]
    } else {
        fail "replica didn't online in time"
    }
}

proc check_replica_acked_ofs {primary replica_host replica_port} {
    set infostr [$primary info replication]
    set master_repl_offset [getInfoProperty $infostr master_repl_offset]
    if {[regexp -lineanchor "^slave\\d+:ip=$replica_host,port=$replica_port,state=online,offset=(\\d+).*\r\n" $infostr _ offset]} {
        if {$master_repl_offset == $offset} {
            return 1
        }
        return 0
    }
    return 0
}

proc wait_replica_acked_ofs {primary replica replica_host replica_port} {
    $primary config set repl-ping-replica-period 3600
    $replica config set hz 500
    wait_for_condition 1000 50 {
        [check_replica_acked_ofs $primary $replica_host $replica_port] eq 1
    } else {
        puts "INFO REPLICATION: [$primary info replication]"
        fail "replica $replica_host:$replica_port acked offset didn't match in time"
    }
    $primary config set repl-ping-replica-period 10
    $replica config set hz 10
}

proc wait_for_ofs_sync {r1 r2 {maxtries 50} {delay 100}} {
    wait_for_condition $maxtries $delay {
        [status $r1 master_repl_offset] eq [status $r2 master_repl_offset]
    } else {
        fail "replica offset didn't match in time ([status $r1 master_repl_offset] vs [status $r2 master_repl_offset])"
    }
}

proc wait_done_loading r {
    wait_for_condition 50 100 {
        [catch {{*}$r ping} e] == 0
    } else {
        fail "Loading DB is taking too much time."
    }
}

proc wait_lazyfree_done r {
    wait_for_condition 50 100 {
        [status $r lazyfree_pending_objects] == 0
    } else {
        fail "lazyfree isn't done"
    }
}

# count current log lines in server's stdout
proc count_log_lines {srv_idx} {
    set _ [string trim [exec wc -l < [srv $srv_idx stdout]]]
}

# returns the number of times a line with that pattern appears in a file
proc count_message_lines {file pattern} {
    set res 0
    # exec fails when grep exists with status other than 0 (when the pattern wasn't found)
    catch {
        set res [string trim [exec grep $pattern $file 2> /dev/null | wc -l]]
    }
    return $res
}

# returns the number of times a line with that pattern appears in the log
proc count_log_message {srv_idx pattern} {
    set stdout [srv $srv_idx stdout]
    return [count_message_lines $stdout $pattern]
}

# verify pattern exists in server's stdout after a certain line number
proc verify_log_message {srv_idx pattern from_line} {
    incr from_line
    set result [exec tail -n +$from_line < [srv $srv_idx stdout]]
    if {![string match $pattern $result]} {
        fail "expected pattern found in srv $srv_idx log file: $pattern, but instead got: $result"
    }
}

# verify pattern does not exists in server's stout after a certain line number
proc verify_no_log_message {srv_idx pattern from_line} {
    incr from_line
    set result [exec tail -n +$from_line < [srv $srv_idx stdout]]
    if {[string match $pattern $result]} {
        fail "expected pattern not found in srv $srv_idx log file: $pattern, but instead got: $result"
    }
}

# wait for pattern to be found in server's stdout after certain line number
# return value is a list containing the line that matched the pattern and the line number
proc wait_for_log_messages {srv_idx patterns from_line maxtries delay} {
    set retry $maxtries
    set next_line [expr $from_line + 1] ;# searching form the line after
    set stdout [srv $srv_idx stdout]
    while {$retry} {
        # re-read the last line (unless it's before to our first), last time we read it, it might have been incomplete
        set next_line [expr $next_line - 1 > $from_line + 1 ? $next_line - 1 : $from_line + 1]
        set result [exec tail -n +$next_line < $stdout]
        set result [split $result "\n"]
        foreach line $result {
            foreach pattern $patterns {
                if {[string match $pattern $line]} {
                    return [list $line $next_line]
                }
            }
            incr next_line
        }
        incr retry -1
        after $delay
    }
    if {$retry == 0} {
        if {$::verbose} {
            puts "content of $stdout from line: $from_line:"
            puts [exec tail -n +$from_line < $stdout]
        }
        fail "log message of '$patterns' not found in $stdout after line: $from_line till line: [expr $next_line -1]"
    }
}

# write line to server log file
proc write_log_line {srv_idx msg} {
    set logfile [srv $srv_idx stdout]
    set fd [open $logfile "a+"]
    puts $fd "### $msg"
    close $fd
}

# Random integer between 0 and max (excluded).
proc randomInt {max} {
    expr {int(rand()*$max)}
}

# Random integer between min and max (excluded).
proc randomRange {min max} {
    expr {int(rand()*[expr $max - $min]) + $min}
}

# Random signed integer between -max and max (both extremes excluded).
proc randomSignedInt {max} {
    set i [randomInt $max]
    if {rand() > 0.5} {
        set i -$i
    }
    return $i
}

proc randpath args {
    set path [expr {int(rand()*[llength $args])}]
    uplevel 1 [lindex $args $path]
}

proc randomValue {} {
    randpath {
        # Small enough to likely collide
        randomSignedInt 1000
    } {
        # 32 bit compressible signed/unsigned
        randpath {randomSignedInt 2000000000} {randomSignedInt 4000000000}
    } {
        # 64 bit
        randpath {randomSignedInt 1000000000000}
    } {
        # Random string
        randpath {randstring 0 256 alpha} \
                {randstring 0 256 compr} \
                {randstring 0 256 binary}
    }
}

proc randomKey {} {
    randpath {
        # Small enough to likely collide
        randomInt 1000
    } {
        # 32 bit compressible signed/unsigned
        randpath {randomInt 2000000000} {randomInt 4000000000}
    } {
        # 64 bit
        randpath {randomInt 1000000000000}
    } {
        # Random string
        randpath {randstring 1 256 alpha} \
                {randstring 1 256 compr}
    }
}

proc findKeyWithType {r type} {
    for {set j 0} {$j < 20} {incr j} {
        set k [{*}$r randomkey]
        if {$k eq {}} {
            return {}
        }
        if {[{*}$r type $k] eq $type} {
            return $k
        }
    }
    return {}
}

proc createComplexDataset {r ops {opt {}}} {
    set useexpire [expr {[lsearch -exact $opt useexpire] != -1}]
    if {[lsearch -exact $opt usetag] != -1} {
        set tag "{t}"
    } else {
        set tag ""
    }
    for {set j 0} {$j < $ops} {incr j} {
        set k [randomKey]$tag
        set k2 [randomKey]$tag
        set f [randomValue]
        set v [randomValue]

        if {$useexpire} {
            if {rand() < 0.1} {
                {*}$r expire [randomKey] [randomInt 2]
            }
        }

        randpath {
            set d [expr {rand()}]
        } {
            set d [expr {rand()}]
        } {
            set d [expr {rand()}]
        } {
            set d [expr {rand()}]
        } {
            set d [expr {rand()}]
        } {
            randpath {set d +inf} {set d -inf}
        }
        set t [{*}$r type $k]

        if {$t eq {none}} {
            randpath {
                {*}$r set $k $v
            } {
                {*}$r lpush $k $v
            } {
                {*}$r sadd $k $v
            } {
                {*}$r zadd $k $d $v
            } {
                {*}$r hset $k $f $v
            } {
                {*}$r del $k
            }
            set t [{*}$r type $k]
        }

        switch $t {
            {string} {
                # Nothing to do
            }
            {list} {
                randpath {{*}$r lpush $k $v} \
                        {{*}$r rpush $k $v} \
                        {{*}$r lrem $k 0 $v} \
                        {{*}$r rpop $k} \
                        {{*}$r lpop $k}
            }
            {set} {
                randpath {{*}$r sadd $k $v} \
                        {{*}$r srem $k $v} \
                        {
                            set otherset [findKeyWithType {*}$r set]
                            if {$otherset ne {}} {
                                randpath {
                                    {*}$r sunionstore $k2 $k $otherset
                                } {
                                    {*}$r sinterstore $k2 $k $otherset
                                } {
                                    {*}$r sdiffstore $k2 $k $otherset
                                }
                            }
                        }
            }
            {zset} {
                randpath {{*}$r zadd $k $d $v} \
                        {{*}$r zrem $k $v} \
                        {
                            set otherzset [findKeyWithType {*}$r zset]
                            if {$otherzset ne {}} {
                                randpath {
                                    {*}$r zunionstore $k2 2 $k $otherzset
                                } {
                                    {*}$r zinterstore $k2 2 $k $otherzset
                                }
                            }
                        }
            }
            {hash} {
                randpath {{*}$r hset $k $f $v} \
                        {{*}$r hdel $k $f}
            }
        }
    }
}

proc formatCommand {args} {
    set cmd "*[llength $args]\r\n"
    foreach a $args {
        append cmd "$[string length $a]\r\n$a\r\n"
    }
    set _ $cmd
}

proc csvdump r {
    wait_done_loading $r
    set o {}
    if {$::singledb} {
        set maxdb 1
    } else {
        set maxdb 16
    }
    for {set db 0} {$db < $maxdb} {incr db} {
        if {!$::singledb} {
            {*}$r select $db
        }
        foreach k [lsort [{*}$r keys *]] {
            set type [{*}$r type $k]
            append o [csvstring $db] , [csvstring $k] , [csvstring $type] ,
            switch $type {
                string {
                    append o [csvstring [{*}$r get $k]] "\n"
                }
                list {
                    foreach e [{*}$r lrange $k 0 -1] {
                        append o [csvstring $e] ,
                    }
                    append o "\n"
                }
                set {
                    foreach e [lsort [{*}$r smembers $k]] {
                        append o [csvstring $e] ,
                    }
                    append o "\n"
                }
                zset {
                    foreach e [{*}$r zrange $k 0 -1 withscores] {
                        append o [csvstring $e] ,
                    }
                    append o "\n"
                }
                hash {
                    set fields [{*}$r hgetall $k]
                    set newfields {}
                    foreach {k v} $fields {
                        lappend newfields [list $k $v]
                    }
                    set fields [lsort -index 0 $newfields]
                    foreach kv $fields {
                        append o [csvstring [lindex $kv 0]] ,
                        append o [csvstring [lindex $kv 1]] ,
                    }
                    append o "\n"
                }
            }
        }
    }
    if {!$::singledb} {
        {*}$r select 9
    }
    return $o
}

proc csvstring s {
    return "\"$s\""
}

proc roundFloat f {
    format "%.10g" $f
}

set ::last_port_attempted 0
proc find_available_port {start count} {
    set port [expr $::last_port_attempted + 1]
    for {set attempts 0} {$attempts < $count} {incr attempts} {
        if {$port < $start || $port >= $start+$count} {
            set port $start
        }
        set fd1 -1
        if {[catch {set fd1 [socket -server 127.0.0.1 $port]}] ||
            [catch {set fd2 [socket -server 127.0.0.1 [expr $port+10000]]}]} {
            if {$fd1 != -1} {
                close $fd1
            }
        } else {
            close $fd1
            close $fd2
            set ::last_port_attempted $port
            return $port
        }
        incr port
    }
    error "Can't find a non busy port in the $start-[expr {$start+$count-1}] range."
}

# Test if TERM looks like to support colors
proc color_term {} {
    expr {[info exists ::env(TERM)] && [string match *xterm* $::env(TERM)]}
}

proc colorstr {color str} {
    if {[color_term]} {
        set b 0
        if {[string range $color 0 4] eq {bold-}} {
            set b 1
            set color [string range $color 5 end]
        }
        switch $color {
            red {set colorcode {31}}
            green {set colorcode {32}}
            yellow {set colorcode {33}}
            blue {set colorcode {34}}
            magenta {set colorcode {35}}
            cyan {set colorcode {36}}
            white {set colorcode {37}}
            default {set colorcode {37}}
        }
        if {$colorcode ne {}} {
            return "\033\[$b;${colorcode};49m$str\033\[0m"
        }
    } else {
        return $str
    }
}

proc find_valgrind_errors {stderr on_termination} {
    set fd [open $stderr]
    set buf [read $fd]
    close $fd

    # Look for stack trace (" at 0x") and other errors (Invalid, Mismatched, etc).
    # Look for "Warnings", but not the "set address range perms". These don't indicate any real concern.
    # corrupt-dump unit, not sure why but it seems they don't indicate any real concern.
    if {[regexp -- { at 0x} $buf] ||
        [regexp -- {^(?=.*Warning)(?:(?!set address range perms).)*$} $buf] ||
        [regexp -- {Invalid} $buf] ||
        [regexp -- {Mismatched} $buf] ||
        [regexp -- {uninitialized} $buf] ||
        [regexp -- {has a fishy} $buf] ||
        [regexp -- {overlap} $buf]} {
        return $buf
    }

    # If the process didn't terminate yet, we can't look for the summary report
    if {!$on_termination} {
        return ""
    }

    # Look for the absence of a leak free summary (happens when the server isn't terminated properly).
    if {(![regexp -- {definitely lost: 0 bytes} $buf] &&
         ![regexp -- {no leaks are possible} $buf])} {
        return $buf
    }

    return ""
}

# Execute a background process writing random data for the specified number
# of seconds to the specified the server instance.
proc start_write_load {host port seconds} {
    set tclsh [info nameofexecutable]
    set db [expr {$::singledb ? 0 : 9}]
    exec $tclsh tests/helpers/gen_write_load.tcl $host $port $seconds $::tls $db "" &
}

# Execute a background process writing only one key for the specified number
# of seconds to the specified Redis instance. This load handler is useful for
# tests which requires heavy replication stream but no memory load. 
proc start_one_key_write_load {host port seconds key} {
    set tclsh [info nameofexecutable]
    set db [expr {$::singledb ? 0 : 9}]
    exec $tclsh tests/helpers/gen_write_load.tcl $host $port $seconds $::tls $db $key &
}

# Stop a process generating write load executed with start_write_load.
proc stop_write_load {handle} {
    catch {exec kill -9 $handle}
}

proc wait_load_handlers_disconnected {{level 0}} {
    wait_for_condition 50 100 {
        ![string match {*name=LOAD_HANDLER*} [r $level client list]]
    } else {
        fail "load_handler(s) still connected after too long time."
    }
}

proc K { x y } { set x } 

# Shuffle a list with Fisher-Yates algorithm.
proc lshuffle {list} {
    set n [llength $list]
    while {$n>1} {
        set j [expr {int(rand()*$n)}]
        incr n -1
        if {$n==$j} continue
        set v [lindex $list $j]
        lset list $j [lindex $list $n]
        lset list $n $v
    }
    return $list
}

# Execute a background process writing complex data for the specified number
# of ops to the specified server instance.
proc start_bg_complex_data {host port db ops} {
    set tclsh [info nameofexecutable]
    exec $tclsh tests/helpers/bg_complex_data.tcl $host $port $db $ops $::tls &
}

# Stop a process generating write load executed with start_bg_complex_data.
proc stop_bg_complex_data {handle} {
    catch {exec kill -9 $handle}
}

# Write num keys with the given key prefix and value size (in bytes). If idx is
# given, it's the index (AKA level) used with the srv procedure and it specifies
# to which server instance to write the keys.
proc populate {num {prefix key:} {size 3} {idx 0} {prints false} {expires 0}} {
    r $idx deferred 1
    if {$num > 16} {set pipeline 16} else {set pipeline $num}
    set val [string repeat A $size]
    for {set j 0} {$j < $pipeline} {incr j} {
        if {$expires > 0} {
            if {$expires < 1} {
                set pexpires [expr int($expires * 1000)]
                r $idx set $prefix$j $val px $pexpires
            } else {
                r $idx set $prefix$j $val ex $expires
            }
        } else {
            r $idx set $prefix$j $val
        }
        if {$prints} {puts $j}
    }
    for {} {$j < $num} {incr j} {
        if {$expires > 0} {
            if {$expires < 1} {
                set pexpires [expr int($expires * 1000)]
                r $idx set $prefix$j $val px $pexpires
            } else {
                r $idx set $prefix$j $val ex $expires
            }
        } else {
            r $idx set $prefix$j $val
        }
        r $idx read
        if {$prints} {puts $j}
    }
    for {set j 0} {$j < $pipeline} {incr j} {
        r $idx read
        if {$prints} {puts $j}
    }
    r $idx deferred 0
}

proc get_child_pid {idx} {
    set pid [srv $idx pid]
    if {[file exists "/usr/bin/pgrep"]} {
        set fd [open "|pgrep -P $pid" "r"]
        set child_pid [string trim [lindex [split [read $fd] \n] 0]]
    } else {
        set fd [open "|ps --ppid $pid -o pid" "r"]
        set child_pid [string trim [lindex [split [read $fd] \n] 1]]
    }
    close $fd

    return $child_pid
}

proc process_is_alive pid {
    if {[catch {exec ps -p $pid -f} err]} {
        return 0
    } else {
        if {[string match "*<defunct>*" $err]} { return 0 }
        return 1
    }
}

# Wait for a process to exit, and fail if it is still alive after
# maxtries * delay milliseconds.
#
# Call it for a server that exits on its own, or that the test has signalled,
# before kill_server runs (also at the end of a start_server block).
# kill_server signals a process that is still alive, and a signal that lands
# while the server runs its exit-time leak check (sanitizer builds) makes that
# check fail. The process is polled with is_alive, the check kill_server makes.
proc wait_for_process_exit {pid {maxtries 100} {delay 100}} {
    wait_for_condition $maxtries $delay {
        ![is_alive $pid]
    } else {
        fail "process $pid did not exit"
    }
}

# Return true if the specified process is paused by pause_process.
proc process_is_paused pid {
    return [string match {*T*} [lindex [exec ps j $pid] 16]]
}

# Wait until the process enters a paused state.
#
# Callers that arm a self-stopping debug point (DEBUG PAUSE-AFTER-FORK,
# DEBUG PAUSE-BEFORE-PSYNC) also wait for the server to reach it, which under
# valgrind can take longer than 5 seconds. Scale the budget for them, but only
# under valgrind so normal runs keep failing fast.
proc wait_process_paused {pid {retries auto}} {
    if {$retries eq "auto"} {
        if {$::valgrind} {set retries 1000} else {set retries 50}
    }
    wait_for_condition $retries 100 {
        [process_is_paused $pid]
    } else {
        puts [exec ps j $pid]
        fail "process didn't stop"
    }
}

# The process is resumed automatically when the current test ends. Use
# pause_process_persistent to keep it paused across tests. Outside a test it
# behaves like pause_process_persistent.
proc pause_process pid {
    if {$::cur_test eq ""} {
        pause_process_persistent $pid
        return
    }
    if {[lsearch -exact $::test_paused_pids $pid] < 0} {
        lappend ::test_paused_pids $pid
    }
    pause_process_persistent $pid
}

# Like pause_process, but the process stays paused until resume_process is
# called, even after the current test ends.
proc pause_process_persistent pid {
    exec kill -SIGSTOP $pid
    # We sent the signal, so the stop is near-immediate. Keep the short budget.
    wait_process_paused $pid 50
}

proc resume_process pid {
    exec kill -SIGCONT $pid
    set idx [lsearch -exact $::test_paused_pids $pid]
    if {$idx >= 0} {
        set ::test_paused_pids [lreplace $::test_paused_pids $idx $idx]
    }
}

proc cmdrstat {cmd r} {
    if {[regexp "\r\ncmdstat_$cmd:(.*?)\r\n" [$r info commandstats] _ value]} {
        set _ $value
    }
}

proc errorrstat {cmd r} {
    if {[regexp "\r\nerrorstat_$cmd:(.*?)\r\n" [$r info errorstats] _ value]} {
        set _ $value
    }
}

proc latencyrstat_percentiles {cmd r} {
    if {[regexp "\r\nlatency_percentiles_usec_$cmd:(.*?)\r\n" [$r info latencystats] _ value]} {
        set _ $value
    }
}

# When adding a new data type & its commands here, do create a key of that type
# in generate_types in tests/integration/corrupt-dump-fuzzer.tcl, otherwise the
# fuzzer has no coverage for it.
proc fuzzy_traffic_commands_by_type {} {
    # Commands per type, blocking commands removed
    # TODO: extract these from COMMAND DOCS, and improve to include other types
    set string_commands {APPEND BITCOUNT BITFIELD BITOP BITPOS DECR DECRBY GET GETBIT GETRANGE GETSET INCR INCRBY INCRBYFLOAT MGET MSET MSETNX PSETEX SET SETBIT SETEX SETNX SETRANGE LCS STRLEN}
    set hash_commands {HDEL HEXISTS HGET HGETALL HINCRBY HINCRBYFLOAT HKEYS HLEN HMGET HMSET HSCAN HSET HSETNX HSTRLEN HVALS HRANDFIELD}
    set zset_commands {ZADD ZCARD ZCOUNT ZINCRBY ZINTERSTORE ZLEXCOUNT ZPOPMAX ZPOPMIN ZRANGE ZRANGEBYLEX ZRANGEBYSCORE ZRANK ZREM ZREMRANGEBYLEX ZREMRANGEBYRANK ZREMRANGEBYSCORE ZREVRANGE ZREVRANGEBYLEX ZREVRANGEBYSCORE ZREVRANK ZSCAN ZSCORE ZUNIONSTORE ZRANDMEMBER}
    set list_commands {LINDEX LINSERT LLEN LPOP LPOS LPUSH LPUSHX LRANGE LREM LSET LTRIM RPOP RPOPLPUSH RPUSH RPUSHX}
    set set_commands {SADD SCARD SDIFF SDIFFSTORE SINTER SINTERSTORE SISMEMBER SMEMBERS SMOVE SPOP SRANDMEMBER SREM SSCAN SUNION SUNIONSTORE}
    set stream_commands {XACK XADD XCLAIM XDEL XGROUP XINFO XLEN XPENDING XRANGE XREAD XREADGROUP XREVRANGE XTRIM}
    set pathhash_commands {PHPATHCOUNT PHDEL PHPATHDEL PHPATHEXISTS PHGET PHGETALL PHMGET PHMSET PHPREFIXES PHSCAN PHPATHSCAN PHSET}
    return [dict create string $string_commands hash $hash_commands zset $zset_commands list $list_commands set $set_commands stream $stream_commands pathhash $pathhash_commands]
}

proc generate_fuzzy_traffic_on_key {key duration} {
    set commands [fuzzy_traffic_commands_by_type]

    set type [r type $key]
    # A type missing from the list above would fail with an opaque "key not known in dictionary" error.
    if {![dict exists $commands $type]} {
        error "generate_fuzzy_traffic_on_key: no command list for type '$type', add one to fuzzy_traffic_commands_by_type"
    }
    set cmds [dict get $commands $type]
    set start_time [clock seconds]
    set sent {}
    set succeeded 0
    while {([clock seconds]-$start_time) < $duration} {
        # find a random command for our key type
        set cmd_idx [expr {int(rand()*[llength $cmds])}]
        set cmd [lindex $cmds $cmd_idx]
        # get the command details from the server
        if { [ catch {
            set cmd_info [lindex [r command info $cmd] 0]
        } err ] } {
            # if we failed, it means the server crashed after the previous command
            return $sent
        }
        # try to build a valid command argument
        set arity [lindex $cmd_info 1]
        set arity [expr $arity < 0 ? - $arity: $arity]
        set firstkey [lindex $cmd_info 3]
        set lastkey [lindex $cmd_info 4]
        set i 1
        if {$cmd == "XINFO"} {
            lappend cmd "STREAM"
            lappend cmd $key
            lappend cmd "FULL"
            incr i 3
        }
        if {$cmd == "XREAD"} {
            lappend cmd "STREAMS"
            lappend cmd $key
            randpath {
                lappend cmd \$
            } {
                lappend cmd [randomValue]
            }
            incr i 3
        }
        if {$cmd == "XADD"} {
            lappend cmd $key
            randpath {
                lappend cmd "*"
            } {
                lappend cmd [randomValue]
            }
            lappend cmd [randomValue]
            lappend cmd [randomValue]
            incr i 4
        }
        if {$cmd == "PHSET"} {
            lappend cmd $key
            lappend cmd [randomValue]
            lappend cmd "FIELDS"
            lappend cmd 1
            lappend cmd [randomValue]
            lappend cmd [randomValue]
            incr i 6
        }
        for {} {$i < $arity} {incr i} {
            if {$i == $firstkey || $i == $lastkey} {
                lappend cmd $key
            } else {
                lappend cmd [randomValue]
            }
        }
        # execute the command, we expect commands to fail on syntax errors
        lappend sent $cmd
        if { ! [ catch {
            r {*}$cmd
        } err ] } {
            incr succeeded
        } else {
            set err [format "%s" $err] ;# convert to string for pattern matching
            if {[string match "*SIGTERM*" $err]} {
                puts "commands caused test to hang:"
                foreach cmd $sent {
                    foreach arg $cmd {
                        puts -nonewline "[string2printable $arg] "
                    }
                    puts ""
                }
                # Re-raise, let handler up the stack take care of this.
                error $err $::errorInfo
            }
        }
    }

    # print stats so that we know if we managed to generate commands that actually made sense
    #if {$::verbose} {
    #    set count [llength $sent]
    #    puts "Fuzzy traffic sent: $count, succeeded: $succeeded"
    #}

    # return the list of commands we sent
    return $sent
}

proc string2printable s {
    set res {}
    set has_special_chars false
    foreach i [split $s {}] {
        scan $i %c int
        # non printable characters, including space and excluding: " \ $ { }
        if {$int < 32 || $int > 122 || $int == 34 || $int == 36 || $int == 92} {
            set has_special_chars true
        }
        # TCL8.5 has issues mixing \x notation and normal chars in the same
        # source code string, so we'll convert the entire string.
        append res \\x[format %02X $int]
    }
    if {!$has_special_chars} {
        return $s
    }
    set res "\"$res\""
    return $res
}

# Calculation value of Chi-Square Distribution. By this value
# we can verify the random distribution sample confidence.
# Based on the following wiki:
# https://en.wikipedia.org/wiki/Chi-square_distribution
#
# param res    Random sample list
# return       Value of Chi-Square Distribution
#
# x2_value: return of chi_square_value function
# df: Degrees of freedom, Number of independent values minus 1
#
# By using x2_value and df to back check the cardinality table,
# we can know the confidence of the random sample.
proc chi_square_value {res} {
    unset -nocomplain mydict
    foreach key $res {
        dict incr mydict $key 1
    }

    set x2_value 0
    set p [expr [llength $res] / [dict size $mydict]]
    foreach key [dict keys $mydict] {
        set value [dict get $mydict $key]

        # Aggregate the chi-square value of each element
        set v [expr {pow($value - $p, 2) / $p}]
        set x2_value [expr {$x2_value + $v}]
    }

    return $x2_value
}

#subscribe to Pub/Sub channels
proc consume_subscribe_messages {client type channels} {
    set numsub -1
    set counts {}

    for {set i [llength $channels]} {$i > 0} {incr i -1} {
        set msg [$client read]
        assert_equal $type [lindex $msg 0]

        # when receiving subscribe messages the channels names
        # are ordered. when receiving unsubscribe messages
        # they are unordered
        set idx [lsearch -exact $channels [lindex $msg 1]]
        if {[string match "*unsubscribe" $type]} {
            assert {$idx >= 0}
        } else {
            assert {$idx == 0}
        }
        set channels [lreplace $channels $idx $idx]

        # aggregate the subscription count to return to the caller
        lappend counts [lindex $msg 2]
    }

    # we should have received messages for channels
    assert {[llength $channels] == 0}
    return $counts
}

proc subscribe {client channels} {
    $client subscribe {*}$channels
    consume_subscribe_messages $client subscribe $channels
}

proc ssubscribe {client channels} {
    $client ssubscribe {*}$channels
    consume_subscribe_messages $client ssubscribe $channels
}

proc unsubscribe {client {channels {}}} {
    $client unsubscribe {*}$channels
    consume_subscribe_messages $client unsubscribe $channels
}

proc sunsubscribe {client {channels {}}} {
    $client sunsubscribe {*}$channels
    consume_subscribe_messages $client sunsubscribe $channels
}

proc psubscribe {client channels} {
    $client psubscribe {*}$channels
    consume_subscribe_messages $client psubscribe $channels
}

proc punsubscribe {client {channels {}}} {
    $client punsubscribe {*}$channels
    consume_subscribe_messages $client punsubscribe $channels
}

proc debug_digest_value {key} {
    if {[lsearch $::denytags "needs:debug"] >= 0 || $::ignoredigest} {
        return "dummy-digest-value"
    }
    r debug digest-value $key
}

proc debug_digest {{level 0}} {
    if {[lsearch $::denytags "needs:debug"] >= 0 || $::ignoredigest} {
        return "dummy-digest"
    }
    r $level debug digest
}

proc main_hash_table_size {{level 0}} {
    set dbnum [expr {$::singledb ? 0 : 9}]
    append re \
        {^\[Dictionary HT\]\n} \
        {Hash table 0 stats \(main hash table\):\n} \
        { table size: (\d+)}
    regexp $re [r $level DEBUG HTSTATS $dbnum] -> table_size
    return $table_size
}

# Returns the number of keys that can be added before rehashing starts. Insert
# this number of keys and no rehashing happens. Insert one more key and
# rehashing can be triggered by the cron function. Insert two more keys and
# rehashing is triggered immediately.
proc main_hash_table_keys_before_rehashing_starts {{level 0}} {
    # This fill factor is defined internally in hashtable.c and duplicated here.
    # If we change the fill factor, this needs to be updated accordingly.
    set MAX_FILL_PERCENT_SOFT 100
    set table_size [main_hash_table_size $level]
    set dbsize [r $level dbsize]
    set free_space [expr {$table_size * $MAX_FILL_PERCENT_SOFT / 100 - $dbsize - 1}]
    return $free_space
}

proc wait_for_blocked_client {{idx 0}} {
    wait_for_condition 50 100 {
        [s $idx blocked_clients] ne 0
    } else {
        fail "no blocked clients"
    }
}

proc wait_for_blocked_clients_count {count {maxtries 100} {delay 10} {idx 0}} {
    wait_for_condition $maxtries $delay  {
        [s $idx blocked_clients] == $count
    } else {
        fail "Timeout waiting for blocked clients"
    }
}

proc wait_for_watched_clients_count {count {maxtries 100} {delay 10} {idx 0}} {
    wait_for_condition $maxtries $delay  {
        [s $idx watching_clients] == $count
    } else {
        fail "Timeout waiting for watched clients"
    }
}

proc read_from_aof {fp} {
    # Input fp is a blocking binary file descriptor of an opened AOF file.
    # Annotations, such as integrity headers, are skipped.
    while {1} {
        if {[gets $fp count] == -1} return ""
        if {[string index $count 0] ne "#"} break
    }
    set count [string range $count 1 end]

    # Return a list of arguments for the command.
    set res {}
    for {set j 0} {$j < $count} {incr j} {
        read $fp 1
        set arg [::valkey::valkey_bulk_read $fp]
        if {$j == 0} {set arg [string tolower $arg]}
        lappend res $arg
    }
    return $res
}

proc assert_aof_content {aof_path patterns} {
    set fp [open $aof_path r]
    fconfigure $fp -translation binary
    fconfigure $fp -blocking 1

    for {set j 0} {$j < [llength $patterns]} {incr j} {
        assert_match [lindex $patterns $j] [read_from_aof $fp]
    }
}

proc config_set {param value {options {}}} {
    set mayfail 0
    foreach option $options {
        switch $option {
            "mayfail" {
                set mayfail 1
            }
            default {
                error "Unknown option $option"
            }
        }
    }

    if {[catch {r config set $param $value} err]} {
        if {!$mayfail} {
            error $err
        } else {
            if {$::verbose} {
                puts "Ignoring CONFIG SET $param $value failure: $err"
            }
        }
    }
}

proc config_get_set {param value {options {}}} {
    set config [lindex [r config get $param] 1]
    config_set $param $value $options
    return $config
}

# Return whether a CONFIG parameter accepts a value without changing its
# current setting.
proc config_value_supported {client param value} {
    set old [lindex [$client config get $param] 1]
    set supported [expr {[catch {$client config set $param $value}] == 0}]
    if {$supported} {
        $client config set $param $old
    }
    return $supported
}

proc delete_lines_with_pattern {filename tmpfilename pattern} {
    set fh_in [open $filename r]
    set fh_out [open $tmpfilename w]
    while {[gets $fh_in line] != -1} {
        if {![regexp $pattern $line]} {
            puts $fh_out $line
        }
    }
    close $fh_in
    close $fh_out
    file rename -force $tmpfilename $filename
}

proc get_nonloopback_addr {} {
    set addrlist [list {}]
    catch { set addrlist [exec hostname -I] }
    return [lindex $addrlist 0]
}

proc get_nonloopback_client {} {
    return [valkey [get_nonloopback_addr] [srv 0 "port"] 0 $::tls {-servername localhost}]
}

# The following functions and variables are used only when running large-memory
# tests. We avoid defining them when not running large-memory tests because the 
# global variables takes up lots of memory.
proc init_large_mem_vars {} {
    if {![info exists ::str500]} {
        set ::str500 [string repeat x 500000000] ;# 500mb
        set ::str500_len [string length $::str500]
    }
}

# Utility function to write big argument into a server client connection
proc write_big_bulk {size {prefix ""} {skip_read no}} {
    init_large_mem_vars

    assert {[string length prefix] <= $size}
    r write "\$$size\r\n"
    r write $prefix
    incr size -[string length $prefix]
    while {$size >= 500000000} {
        r write $::str500
        incr size -500000000
    }
    if {$size > 0} {
        r write [string repeat x $size]
    }
    r write "\r\n"
    if {!$skip_read} {
        r flush
        r read
    }
}

# Utility to read big bulk response (work around Tcl limitations)
proc read_big_bulk {code {compare no} {prefix ""}} {
    init_large_mem_vars

    r readraw 1
    set resp_len [uplevel 1 $code] ;# get the first line of the RESP response
    assert_equal [string range $resp_len 0 0] "$"
    set resp_len [string range $resp_len 1 end]
    set prefix_len [string length $prefix]
    if {$compare} {
        assert {$prefix_len <= $resp_len}
        assert {$prefix_len <= $::str500_len}
    }

    set remaining $resp_len
    while {$remaining > 0} {
        set l $remaining
        if {$l > $::str500_len} {set l $::str500_len} ; # can't read more than 2gb at a time, so read 500mb so we can easily verify read data
        set read_data [r rawread $l]
        set nbytes [string length $read_data]
        if {$compare} {
            set comp_len $nbytes
            # Compare prefix part
            if {$remaining == $resp_len} {
                assert_equal $prefix [string range $read_data 0 [expr $prefix_len - 1]]
                set read_data [string range $read_data $prefix_len $nbytes]
                incr comp_len -$prefix_len
            }
            # Compare rest of data, evaluate and then assert to avoid huge print in case of failure
            set data_equal [expr {$read_data == [string range $::str500 0 [expr $comp_len - 1]]}]
            assert $data_equal
        }
        incr remaining -$nbytes
    }
    assert_equal [r rawread 2] "\r\n"
    r readraw 0
    return $resp_len
}

proc prepare_value {size} {
    set _v "c"
    for {set i 1} {$i < $size} {incr i} {
        append _v 0
    }
    return $_v
}

proc memory_usage {key} {
    set usage [r memory usage $key]
    if {![string match {*jemalloc*} [s mem_allocator]]} {
        # libc allocator can sometimes return a different size allocation for the same requested size
        # this makes tests that rely on MEMORY USAGE unreliable, so instead we return a constant 1
        set usage 1
    }
    return $usage
}

# forward compatibility, lmap missing in TCL 8.5
proc lmap args {
    set body [lindex $args end]
    set args [lrange $args 0 end-1]
    set n 0
    set pairs [list]
    foreach {varnames listval} $args {
        set varlist [list]
        foreach varname $varnames {
            upvar 1 $varname var$n
            lappend varlist var$n
            incr n
        }
        lappend pairs $varlist $listval
    }
    set temp [list]
    foreach {*}$pairs {
        lappend temp [uplevel 1 $body]
    }
    set temp
}

proc format_command {args} {
    set cmd "*[llength $args]\r\n"
    foreach a $args {
        append cmd "$[string length $a]\r\n$a\r\n"
    }
    set _ $cmd
}

# Returns whether or not the system supports stack traces
proc system_backtrace_supported {} {
    set system_name [string tolower [exec uname -s]]
    if {$system_name eq {darwin}} {
        return 1
    } elseif {$system_name ne {linux}} {
        return 0
    }

    # Check if built with USE_LIBBACKTRACE (for musl/Alpine)
    # Look for libbacktrace function symbol in the binary
    if {[catch {exec grep -a "initLibbacktraceFrameState" $::VALKEY_SERVER_BIN} buildinfo] == 0} {
        return 1
    }

    # libmusl does not support backtrace natively. Also return 0 on
    # static binaries (ldd exit code 1) where we can't detect libmusl
    catch {
        set ldd [exec ldd $::VALKEY_SERVER_BIN]
        if {![string match {*libc.*musl*} $ldd]} {
            return 1
        }
    }
    return 0
}

proc generate_largevalue_test_array {} {
    array set largevalue {}
    set largevalue(listpack) "hello"
    set largevalue(quicklist) [string repeat "x" 8192]
    return [array get largevalue]
}

proc get_client_id_by_last_cmd {r cmd} {
    set client_list [$r client list]
    set client_id ""
    set lines [split $client_list "\n"]
    foreach line $lines {
        if {[string match *cmd=$cmd* $line]} {
            set parts [split $line " "]
            foreach part $parts {
                if {[string match id=* $part]} {
                    set client_id [lindex [split $part "="] 1]
                    return $client_id
                }
            }
        }
    }
    return $client_id
}

# Breakpoint function, which invokes a minimal debugger.
# This function can be placed within the desired Tcl tests for debugging purposes.
# 
# Arguments:
# * 's': breakpoint label, which is printed when breakpoints are hit for unique identification.
# 
# Source: https://wiki.tcl-lang.org/page/A+minimal+debugger
proc bp {{s {}}} {
    if ![info exists ::bp_skip] {
        set ::bp_skip [list]
    } elseif {[lsearch -exact $::bp_skip $s]>=0} return
    if [catch {info level -1} who] {set who ::}
    while 1 {
        puts -nonewline "$who/$s> "; flush stdout
        gets stdin line
        if {$line=="c"} {puts "continuing.."; break}
        if {$line=="i"} {set line "info locals"}
        catch {uplevel 1 $line} res
        puts $res
    }
}

# Compares two version strings. Returns 1 if a >= b, 0 otherwise.
proc version_greater_or_equal {a b} {
    regexp {^([0-9]+)\.([0-9]+)\.([0-9]+)$} $a -> a_major a_minor a_patch
    regexp {^([0-9]+)\.([0-9]+)\.([0-9]+)$} $b -> b_major b_minor b_patch
    if {$a_major < $b_major} {
        return 0
    } elseif {$a_major > $b_major} {
        return 1
    } elseif {$a_minor < $b_minor} {
        return 0
    } elseif {$a_minor > $b_minor} {
        return 1
    } elseif {$a_patch < $b_patch} {
        return 0
    } else {
        return 1
    }
}

proc memcmp {string1 string2} {
    set len1 [string length $string1]
    set len2 [string length $string2]
    set minLen [expr min($len1, $len2)]

    for {set i 0} {$i < $minLen} {incr i} {
        set char1 [scan [string index $string1 $i] %c]
        set char2 [scan [string index $string2 $i] %c]
        if {$char1 != $char2} {
            return [expr {$char1 - $char2}]
        }
    }
    return [expr {$len1 - $len2}]
}

# Execute body with a temporary config override, restoring the original
# value even if the body fails.
proc with_config {config value body} {
    set old [lindex [r config get $config] 1]
    r config set $config $value
    catch {uplevel 1 $body} result opts
    r config set $config $old
    dict incr opts -level
    return -options $opts $result
}

# Execute body and always run cleanup, preserving the body's completion status.
proc with_cleanup {body cleanup} {
    catch {uplevel 1 $body} result opts
    uplevel 1 $cleanup
    dict incr opts -level
    return -options $opts $result
}

# Escape a string for use as a JSON string value.
#
# Beyond the characters with a short escape, every C0 control character has to
# be escaped: JSON forbids them raw, and one raw byte makes the whole file
# unparsable, taking every failure in the run with it. Failure messages carry
# server output and memory-tool reports, which do contain control bytes, and an
# incomplete ANSI sequence survives colour stripping.
proc json_escape_string {s} {
    set s [string map {
        "\\" "\\\\" "\"" "\\\"" "\n" "\\n" "\r" "\\r"
        "\t" "\\t" "\b" "\\b" "\f" "\\f"
    } $s]
    set out ""
    foreach ch [split $s ""] {
        scan $ch %c code
        if {$code < 0x20} {
            append out [format {\u%04x} $code]
        } else {
            append out $ch
        }
    }
    return $out
}

proc read_file {path} {
    set fd [open $path r]
    set data [read $fd]
    close $fd
    return $data
}

proc write_file {path content} {
    set fd [open $path w]
    puts $fd $content
    close $fd
}

proc file_has_pattern {path pattern} {
    if {![file exists $path]} {
        return 0
    }
    return [regexp $pattern [read_file $path]]
}

proc cluster_nodes_conf_path {id} {
    set dir [lindex [R $id config get dir] 1]
    set conf [lindex [R $id config get cluster-config-file] 1]
    return [file join $dir $conf]
}

# Return a finite operand `x` such that `x + x` overflows the server's `long double`.
#
# The width of `long double` is platform dependent, so no single constant works
# everywhere:
#
#   x86-64 / aarch64 Linux   80-bit or 128-bit, LDBL_MAX ~1.19e4932
#   Apple Silicon            long double == double, LDBL_MAX ~1.80e308
#
# Rather than branch on the build, ask the server: a value it cannot represent is
# rejected when parsed as a long double, so the first candidate it accepts is the
# right magnitude for this build.
#
# `level` selects the server instance, matching the convention of `r` (0 is the
# current server, -1 the previous one, and so on).
proc ldbl_overflow_operand {{level 0}} {
    foreach candidate {1e4932 1e308} {
        r $level set __ldbl_probe $candidate
        if {![catch {r $level increx __ldbl_probe byfloat 0}]} {
            r $level del __ldbl_probe
            return $candidate
        }
    }
    r $level del __ldbl_probe
    error "no long double operand large enough to overflow on this platform"
}

proc get_keys_with_volatile_items {r {db *}} {
    foreach line [split [$r info keyspace] "\n"] {
        if {[string match "db$db:*" $line] && [regexp {keys_with_volatile_items=(\d+)} $line -> val]} {
            return $val
        }
    }
    return 0
}

proc setup_single_keyspace_notification {r} {
    $r config set notify-keyspace-events KEA
    set rd [valkey_deferring_client]
    assert_equal {1} [psubscribe $rd __keyevent@*]
    return $rd
}

proc assert_keyevent_patterns {rd key args} {
    foreach event_type $args {
        set event [$rd read]
        assert_match "pmessage __keyevent@* __keyevent@*:$event_type $key" $event
    }
}

proc validate_aof_content {aof_file pxat_count del_count {del_command HDEL}} {
    wait_for_condition 100 100 {
        [file exists $aof_file]
    } else {
        fail "AOF file $aof_file was not created"
    }

    set fp [open $aof_file r]
    fconfigure $fp -translation binary
    fconfigure $fp -blocking 1

    set got_pxat_count 0
    set got_del_count 0
    set del_command [string tolower $del_command]
    while {[set cmd_argv [read_from_aof $fp]] ne ""} {
        if {[lindex $cmd_argv 0] eq $del_command} {
            incr got_del_count
        }
        # read_from_aof lowercases only the command name, so match PXAT as written.
        foreach arg [lrange $cmd_argv 1 end] {
            if {$arg eq "PXAT"} {
                incr got_pxat_count
            }
        }
    }
    close $fp

    assert_equal $pxat_count $got_pxat_count
    assert_equal $del_count $got_del_count
}
