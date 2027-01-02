proc cmdstat {cmd} {
    return [cmdrstat $cmd r]
}

proc getlru {key} {
    set objinfo [r debug object $key]
    foreach info $objinfo {
        set kvinfo [split $info ":"]
        if {[string compare [lindex $kvinfo 0] "lru"] == 0} {
            return [lindex $kvinfo 1]
        }
    }
    fail "Can't get LRU info with DEBUG OBJECT"
}

start_server {tags {"introspection"}} {
    test {The microsecond part of the TIME command will not overflow} {
        set now [r time]
        set microseconds [lindex $now 1]
        assert_morethan_equal $microseconds 0
        assert_lessthan $microseconds 1000000
    }

    test {TTL, TYPE and EXISTS do not alter the last access time of a key} {
        r set foo bar
        after 3000
        r ttl foo
        r type foo
        r exists foo
        assert {[r object idletime foo] >= 2}
    }

    test {OBJECT introspection commands return null for missing keys} {
        set rd [valkey_client]
        test_defer [list $rd close]
        $rd readraw 1
        set null_reply [expr {$::force_resp3 ? {_} : {$-1}}]
        assert_equal $null_reply [$rd object idletime missing]
        assert_equal $null_reply [$rd object refcount missing]
    }

    proc test_touch_alters_access_time {} {
        r set foo bar
        r set script_foo bar
        after 3000
        r touch foo
        r eval {redis.call('touch', KEYS[1])} 1 script_foo
        assert {[r object idletime foo] < 2}
        assert {[r object idletime script_foo] < 2}
    }

    test {TOUCH alters the last access time of a key} {
        test_touch_alters_access_time
    }

    test {TOUCH alters the last access time of a key in no-touch mode} {
        r client no-touch on
        test_touch_alters_access_time
        r client no-touch off
    }

    test {Operations in no-touch mode do not alter the last access time of a key} {
        r set foo bar
        r client no-touch on
        set oldlru [getlru foo]
        after 1100
        r get foo
        set newlru [getlru foo]
        assert_equal $newlru $oldlru
        r client no-touch off
        r get foo
        set newlru [getlru foo]
        assert_morethan $newlru $oldlru
    } {} {needs:debug}

    test {TOUCH returns the number of existing keys specified} {
        r flushdb
        r set key1{t} 1
        r set key2{t} 2
        r touch key0{t} key1{t} key2{t} key3{t}
    } 2

    test {command stats for GEOADD} {
        r config resetstat
        r GEOADD foo 0 0 bar
        assert_match {*calls=1,*} [cmdstat geoadd]
        assert_match {} [cmdstat zadd]
    } {} {needs:config-resetstat}

    test {errors stats for GEOADD} {
        r config resetstat
        # make sure geo command will failed
        r set foo 1
        assert_error {WRONGTYPE Operation against a key holding the wrong kind of value*} {r GEOADD foo 0 0 bar}
        assert_match {*calls=1*,rejected_calls=0,failed_calls=1*} [cmdstat geoadd]
        assert_match {} [cmdstat zadd]
    } {} {needs:config-resetstat}

    test {command stats for EXPIRE} {
        r config resetstat
        r SET foo bar
        r EXPIRE foo 0
        assert_match {*calls=1,*} [cmdstat expire]
        assert_match {} [cmdstat del]
    } {} {needs:config-resetstat}

    test {command stats for BRPOP} {
        r config resetstat
        r LPUSH list foo
        r BRPOP list 0
        assert_match {*calls=1,*} [cmdstat brpop]
        assert_match {} [cmdstat rpop]
    } {} {needs:config-resetstat}

    test {command stats for MULTI} {
        r config resetstat
        r MULTI
        r set foo{t} bar
        r GEOADD foo2{t} 0 0 bar
        r EXPIRE foo2{t} 0
        r EXEC
        assert_match {*calls=1,*} [cmdstat multi]
        assert_match {*calls=1,*} [cmdstat exec]
        assert_match {*calls=1,*} [cmdstat set]
        assert_match {*calls=1,*} [cmdstat expire]
        assert_match {*calls=1,*} [cmdstat geoadd]
    } {} {needs:config-resetstat}

    test {command stats for scripts} {
        r config resetstat
        r set mykey myval
        r eval {
            redis.call('set', KEYS[1], 0)
            redis.call('expire', KEYS[1], 0)
            redis.call('geoadd', KEYS[1], 0, 0, "bar")
        } 1 mykey
        assert_match {*calls=1,*} [cmdstat eval]
        assert_match {*calls=2,*} [cmdstat set]
        assert_match {*calls=1,*} [cmdstat expire]
        assert_match {*calls=1,*} [cmdstat geoadd]
    } {} {needs:config-resetstat}

    test {INCR on a missing key increments keyspace_write_misses} {
        r flushdb
        test_defer {r del counter{t}}
        r config resetstat

        assert_equal 1 [r incr counter{t}]
        set stats [r info stats]
        assert_equal 0 [getInfoProperty $stats keyspace_write_hits]
        assert_equal 1 [getInfoProperty $stats keyspace_write_misses]
        assert_equal 0 [getInfoProperty $stats keyspace_hits]
        assert_equal 0 [getInfoProperty $stats keyspace_misses]
    } {} {needs:config-resetstat}

    test {INCR on an existing key increments keyspace_write_hits} {
        r flushdb
        test_defer {r del counter{t}}
        r set counter{t} 10
        r config resetstat

        assert_equal 11 [r incr counter{t}]
        set stats [r info stats]
        assert_equal 1 [getInfoProperty $stats keyspace_write_hits]
        assert_equal 0 [getInfoProperty $stats keyspace_write_misses]
        assert_equal 0 [getInfoProperty $stats keyspace_hits]
        assert_equal 0 [getInfoProperty $stats keyspace_misses]
    } {} {needs:config-resetstat}

    test {GET does not affect keyspace_write_hits or keyspace_write_misses} {
        r flushdb
        test_defer {r del k1{t} missing{t}}
        r set k1{t} v1
        r config resetstat

        assert_equal v1 [r get k1{t}]
        assert_equal {} [r get missing{t}]
        set stats [r info stats]
        assert_equal 0 [getInfoProperty $stats keyspace_write_hits]
        assert_equal 0 [getInfoProperty $stats keyspace_write_misses]
        assert_equal 1 [getInfoProperty $stats keyspace_hits]
        assert_equal 1 [getInfoProperty $stats keyspace_misses]
    } {} {needs:config-resetstat}

    test {Write to an expired key increments keyspace_write_misses} {
        r flushdb
        test_defer {r del expkey{t}}
        r debug set-active-expire 0
        test_defer {r debug set-active-expire 1}

        r set expkey{t} 10 px 1100
        lassign [r time] start_sec start_usec
        set deadline_ms [expr {$start_sec * 1000 + $start_usec / 1000 + 1100}]

        wait_for_condition 50 50 {
            [eval {
                lassign [r time] now_sec now_usec
                expr {$now_sec * 1000 + $now_usec / 1000 > $deadline_ms}
            }]
        } else {
            fail "Server time did not pass expiration deadline"
        }


        r config resetstat

        assert_equal 1 [r incr expkey{t}]
        set stats [r info stats]
        assert_equal 0 [getInfoProperty $stats keyspace_write_hits]
        assert_equal 1 [getInfoProperty $stats keyspace_write_misses]
        assert_equal 0 [getInfoProperty $stats keyspace_hits]
        assert_equal 0 [getInfoProperty $stats keyspace_misses]
    } {} {needs:debug needs:config-resetstat}

    test {CONFIG RESETSTAT clears write lookup statistics} {
        r flushdb
        test_defer {r del counter{t}}
        r config resetstat

        r incr counter{t}
        r incr counter{t}

        set stats [r info stats]
        assert_equal 1 [getInfoProperty $stats keyspace_write_hits]
        assert_equal 1 [getInfoProperty $stats keyspace_write_misses]

        r config resetstat

        set stats [r info stats]
        assert_equal 0 [getInfoProperty $stats keyspace_write_hits]
        assert_equal 0 [getInfoProperty $stats keyspace_write_misses]
    } {} {needs:config-resetstat}

    test {AOF loading does not increment keyspace_write_hits or keyspace_write_misses} {
        r flushdb
        test_defer {r del aofkey{t}}
        test_config_set r appendonly yes
        wait_for_condition 50 100 {
            [eval {
                set info [r info persistence]
                expr {[getInfoProperty $info aof_rewrite_scheduled] == 0 &&
                      [getInfoProperty $info aof_rewrite_in_progress] == 0}
            }]
        } else {
            fail "Initial AOF rewrite did not finish"
        }


        r incr aofkey{t}
        r incr aofkey{t}
        r config resetstat

        set stats [r info stats]
        assert_equal 0 [getInfoProperty $stats keyspace_write_hits]
        assert_equal 0 [getInfoProperty $stats keyspace_write_misses]

        r debug loadaof

        set stats [r info stats]
        assert_equal 0 [getInfoProperty $stats keyspace_write_hits]
        assert_equal 0 [getInfoProperty $stats keyspace_write_misses]
        assert_equal 0 [getInfoProperty $stats keyspace_hits]
        assert_equal 0 [getInfoProperty $stats keyspace_misses]
    } {} {needs:debug needs:config-resetstat}

    test {COMMAND COUNT get total number of commands} {
        assert_morethan [r command count] 0
    }

    test {COMMAND DOCS marks sorted-set numeric arguments as doubles} {
        foreach {command argument_index} {
            zincrby 1
            zinter 2
            zinterstore 3
            zunion 2
            zunionstore 3
        } {
            set docs [dict get [r command docs $command] $command]
            set argument [lindex [dict get $docs arguments] $argument_index]
            assert_equal double [dict get $argument type]
        }
    }

    test {COMMAND DOCS allows XX with GT or LT for expiry commands} {
        foreach command {
            expire expireat pexpire pexpireat
            hexpire hexpireat hpexpire hpexpireat
        } {
            set docs [dict get [r command docs $command] $command]
            set condition [lindex [dict get $docs arguments] 2]
            set alternatives [dict get $condition arguments]
            assert_equal NX [dict get [lindex $alternatives 0] token]

            set xx_comparison [lindex $alternatives 1]
            assert_equal block [dict get $xx_comparison type]
            set options [dict get $xx_comparison arguments]
            assert_equal XX [dict get [lindex $options 0] token]
            assert_equal {optional} [dict get [lindex $options 0] flags]

            set comparison [lindex $options 1]
            assert_equal {optional} [dict get $comparison flags]
            set comparisons [dict get $comparison arguments]
            assert_equal GT [dict get [lindex $comparisons 0] token]
            assert_equal LT [dict get [lindex $comparisons 1] token]
        }
    }

    test {COMMAND DOCS marks absolute expiry timestamps as unix-time} {
        foreach command {expireat pexpireat hexpireat hpexpireat} {
            set docs [dict get [r command docs $command] $command]
            set timestamp [lindex [dict get $docs arguments] 1]
            assert_match {unix-time-*} [dict get $timestamp name]
            assert_equal unix-time [dict get $timestamp type]
        }
    }

    test {COMMAND GETKEYS GET} {
        assert_equal {key} [r command getkeys get key]
    }

    test {COMMAND DOCS marks RESTORE eviction metadata as mutually exclusive} {
        foreach command {restore restore-asking} {
            set docs [dict get [r command docs $command] $command]
            set eviction [lindex [dict get $docs arguments] 5]
            assert_equal oneof [dict get $eviction type]
            assert_equal {optional} [dict get $eviction flags]

            set options [dict get $eviction arguments]
            foreach {index token} {0 IDLETIME 1 FREQ} {
                set option [lindex $options $index]
                assert_equal integer [dict get $option type]
                assert_equal $token [dict get $option token]
                assert {![dict exists $option flags]}
            }
        }
    }

    test {COMMAND DOCS allows XX with GT or LT for ZADD} {
        set docs [dict get [r command docs zadd] zadd]
        set condition [lindex [dict get $docs arguments] 1]
        assert_equal oneof [dict get $condition type]
        assert_equal {optional} [dict get $condition flags]
        set alternatives [dict get $condition arguments]
        assert_equal NX [dict get [lindex $alternatives 0] token]

        set xx_comparison [lindex $alternatives 1]
        assert_equal block [dict get $xx_comparison type]
        set options [dict get $xx_comparison arguments]
        assert_equal XX [dict get [lindex $options 0] token]
        assert_equal {optional} [dict get [lindex $options 0] flags]

        set comparison [lindex $options 1]
        assert_equal oneof [dict get $comparison type]
        assert_equal {optional} [dict get $comparison flags]
        set comparisons [dict get $comparison arguments]
        assert_equal GT [dict get [lindex $comparisons 0] token]
        assert_equal LT [dict get [lindex $comparisons 1] token]

        # CH follows the condition directly.
        assert_equal CH [dict get [lindex [dict get $docs arguments] 2] token]
    }

    test {COMMAND DOCS marks LCS LEN and IDX as mutually exclusive} {
        set docs [dict get [r command docs lcs] lcs]
        set output [lindex [dict get $docs arguments] 2]
        assert_equal oneof [dict get $output type]
        assert_equal {optional} [dict get $output flags]

        set options [dict get $output arguments]
        foreach {index token} {0 LEN 1 IDX} {
            set option [lindex $options $index]
            assert_equal pure-token [dict get $option type]
            assert_equal $token [dict get $option token]
            assert {![dict exists $option flags]}
        }

        # MINMATCHLEN follows the output selector directly.
        assert_equal MINMATCHLEN [dict get [lindex [dict get $docs arguments] 3] token]
    }

    test {COMMAND GETKEYS EXEC} {
        assert_equal {} [r command getkeys exec]
        assert_equal {key} [r command getkeys exec ifeq key value]
    }

    test {COMMAND GETKEYSANDFLAGS} {
        assert_equal {{k1 {OW update}}} [r command getkeysandflags set k1 v1]
        assert_equal {{k1 {OW update}} {k2 {OW update}}} [r command getkeysandflags mset k1 v1 k2 v2]
        assert_equal {{k1 {RW access delete}} {k2 {RW insert}}} [r command getkeysandflags LMOVE k1 k2 left right]
        assert_equal {{k1 {RO access}} {k2 {OW update}}} [r command getkeysandflags sort k1 store k2]
    }

    test {COMMAND GETKEYSANDFLAGS EXEC} {
        assert_equal {} [r command getkeysandflags exec]
        assert_equal {{key {RO access}}} [r command getkeysandflags exec ifeq key value]
    }

    test {COMMAND GETKEYS MEMORY USAGE} {
        assert_equal {key} [r command getkeys memory usage key]
    }

    test {COMMAND GETKEYS XGROUP} {
        assert_equal {key} [r command getkeys xgroup create key groupname $]
    }

    test {COMMAND GETKEYS EVAL with keys} {
        assert_equal {key} [r command getkeys eval "return 1" 1 key]
    }

    test {COMMAND GETKEYS EVAL without keys} {
        assert_equal {} [r command getkeys eval "return 1" 0]
    }

    test {COMMAND GETKEYS EVAL with huge numkeys} {
        assert_equal {} [r command getkeys eval "return 1" 2147483647 key1]
    }

    test {COMMAND GETKEYS LCS} {
        assert_equal {key1 key2} [r command getkeys lcs key1 key2]
    }

    test {COMMAND GETKEYS PFMERGE without source keys} {
        assert_equal {k1} [r command getkeys pfmerge k1]
        assert_equal {{k1 {RW access insert}}} [r command getkeysandflags pfmerge k1]
        assert_equal {k1 k2} [r command getkeys pfmerge k1 k2]
    }

    test {COMMAND GETKEYS MORE THAN 256 KEYS} {
        set all_keys [list]
        set numkeys 260
        for {set i 1} {$i <= $numkeys} {incr i} {
            lappend all_keys "key$i"
        }
        set all_keys_with_target [linsert $all_keys 0 target]
        # we are using ZUNIONSTORE command since in order to reproduce allocation of a new buffer in getKeysPrepareResult
        # when numkeys in result > 0
        # we need a command that the final number of keys is not known in the first call to getKeysPrepareResult
        # before the fix in that case data of old buffer was not copied to the new result buffer
        # causing all previous keys (numkeys) data to be uninitialize
        assert_equal $all_keys_with_target [r command getkeys ZUNIONSTORE target $numkeys {*}$all_keys]
    }

    test {COMMAND GETKEYS MSETEX} {
        assert_equal {key1{t}} [r command getkeys msetex 1 key1{t} val1]
        assert_equal {key1{t} key2{t}} [r command getkeys msetex 2 key1{t} val1 key2{t} val2]
        assert_equal {key1{t} key2{t} key3{t}} [r command getkeys msetex 3 key1{t} val1 key2{t} val2 key3{t} val3]

        assert_equal {key1{t} key2{t}} [r command getkeys msetex 2 key1{t} val1 key2{t} val2 ex 10]
        assert_equal {key1{t} key2{t}} [r command getkeys msetex 2 key1{t} val1 key2{t} val2 keepttl]
        assert_equal {key1{t} key2{t}} [r command getkeys msetex 2 key1{t} val1 key2{t} val2 nx]
    }

    test {COMMAND GETKEYSANDFLAGS MSETEX} {
        assert_equal {{key1{t} {OW update}}} [r command getkeysandflags msetex 1 key1{t} val1]
        assert_equal {{key1{t} {OW update}} {key2{t} {OW update}}} [r command getkeysandflags msetex 2 key1{t} val1 key2{t} val2]
        assert_equal {{key1{t} {OW update}} {key2{t} {OW update}} {key3{t} {OW update}}} [r command getkeysandflags msetex 3 key1{t} val1 key2{t} val2 key3{t} val2]

        assert_equal {{key1{t} {OW update}} {key2{t} {OW update}}} [r command getkeysandflags msetex 2 key1{t} val1 key2{t} val2 ex 10]
        assert_equal {{key1{t} {OW update}} {key2{t} {OW update}}} [r command getkeysandflags msetex 2 key1{t} val1 key2{t} val2 keepttl]
        assert_equal {{key1{t} {OW update}} {key2{t} {OW update}}} [r command getkeysandflags msetex 2 key1{t} val1 key2{t} val2 nx]
    }

    test {COMMAND DOCS does not mark hash field counts as keys} {
        foreach command {
            hexpire hexpireat hexpiretime hgetdel hgetex hpersist hpexpire
            hpexpireat hpexpiretime hpttl hsetex httl
        } {
            set docs [dict get [r command docs $command] $command]
            set fields [lindex [dict get $docs arguments] end]
            set numfields [lindex [dict get $fields arguments] 0]
            assert_equal numfields [dict get $numfields name]
            assert_equal 0 [dict exists $numfields key_spec_index]
        }
    }

    test {COMMAND GETKEYS* NOT_KEY commands should report no key arguments} {
        # Shard pub/sub - shard channel is NOT_KEY
        assert_error {ERR The command has no key arguments} {r command getkeys ssubscribe mychannel}
        assert_error {ERR The command has no key arguments} {r command getkeys sunsubscribe mychannel}
        assert_error {ERR The command has no key arguments} {r command getkeys spublish mychannel mymessage}
        assert_error {ERR The command has no key arguments} {r command getkeysandflags ssubscribe mychannel}
        assert_error {ERR The command has no key arguments} {r command getkeysandflags sunsubscribe mychannel}
        assert_error {ERR The command has no key arguments} {r command getkeysandflags spublish mychannel mymessage}

        # CLUSTERSCAN - cursor is a routing token, not a key
        assert_error {ERR The command has no key arguments} {r command getkeys clusterscan 0}
        assert_error {ERR The command has no key arguments} {r command getkeys clusterscan 0-{06S}-0}
        assert_error {ERR The command has no key arguments} {r command getkeysandflags clusterscan 0}
        assert_error {ERR The command has no key arguments} {r command getkeysandflags clusterscan 0-{06S}-0}
    }

    test "COMMAND LIST syntax error" {
        assert_error "ERR syntax error*" {r command list bad_arg}
        assert_error "ERR syntax error*" {r command list filterby bad_arg}
        assert_error "ERR syntax error*" {r command list filterby bad_arg bad_arg2}
    }

    test "COMMAND LIST WITHOUT FILTERBY" {
        set commands [r command list]
        assert_not_equal [lsearch $commands "set"] -1
        assert_not_equal [lsearch $commands "client|list"] -1
    }

    test "COMMAND LIST FILTERBY ACLCAT against nonexistent category" {
        assert_equal {} [r command list filterby aclcat non_existing_category]
    }

    test "COMMAND LIST FILTERBY ACLCAT - list all commands/subcommands" {
        set commands [r command list filterby aclcat scripting]
        assert_not_equal [lsearch $commands "eval"] -1
        assert_not_equal [lsearch $commands "script|kill"] -1

        # Negative check, a command that should not be here
        assert_equal [lsearch $commands "set"] -1
    }

    test "COMMAND LIST FILTERBY PATTERN - list all commands/subcommands" {
        # Exact command match.
        assert_equal {set} [r command list filterby pattern set]
        assert_equal {get} [r command list filterby pattern get]

        # Return the parent command and all the subcommands below it.
        set commands [r command list filterby pattern config*]
        assert_not_equal [lsearch $commands "config"] -1
        assert_not_equal [lsearch $commands "config|get"] -1

        # We can filter subcommands under a parent command.
        set commands [r command list filterby pattern config|*re*]
        assert_not_equal [lsearch $commands "config|resetstat"] -1
        assert_not_equal [lsearch $commands "config|rewrite"] -1

        # We can filter subcommands across parent commands.
        set commands [r command list filterby pattern cl*help]
        assert_not_equal [lsearch $commands "client|help"] -1
        assert_not_equal [lsearch $commands "cluster|help"] -1

        # Negative check, command that doesn't exist.
        assert_equal {} [r command list filterby pattern non_exists]
        assert_equal {} [r command list filterby pattern non_exists*]
    }

    test "COMMAND LIST FILTERBY MODULE against nonexistent module" {
        # This should be empty, the real one is in subcommands.tcl
        assert_equal {} [r command list filterby module non_existing_module]
    }

    test {COMMAND INFO of invalid subcommands} {
        assert_equal {{}} [r command info get|key]
        assert_equal {{}} [r command info config|get|key]
    }

    test {COMMAND INFO subcommands field uses array not set type in RESP3 for commands with no subcommands} {
        r hello 3
        r readraw 1
        r deferred 1
        r command info ping
        assert_equal [r read] {*1}   ;# outer array: 1 command
        assert_equal [r read] {*10}  ;# command info: 10 fields
        assert_equal [r read] {$4}   ;# name (bulk string type)
        assert_equal [r read] {ping} ;# name value
        assert_equal [r read] {:-1}  ;# arity
        set flags_hdr [r read]       ;# flags (~N set)
        for {set i 0} {$i < [string range $flags_hdr 1 end]} {incr i} { r read }
        assert_equal [r read] {:0}   ;# first_key
        assert_equal [r read] {:0}   ;# last_key
        assert_equal [r read] {:0}   ;# step
        set acl_hdr [r read]         ;# acl_categories (~N set)
        for {set i 0} {$i < [string range $acl_hdr 1 end]} {incr i} { r read }
        set tips_hdr [r read]        ;# tips (~N set)
        set tips_count [string range $tips_hdr 1 end]
        for {set i 0} {$i < $tips_count} {incr i} { r read ; r read }
        assert_equal [r read] {~0}   ;# key_specs: correctly a Set
        set subcommands_hdr [r read] ;# subcommands: should be Array not Set
        r readraw 0
        r deferred 0
        r hello 2
        assert_equal {*0} $subcommands_hdr
    } {} {resp3}

    foreach cmd {SET GET MSET BITFIELD LMOVE LPOP BLPOP PING MEMORY MEMORY|USAGE RENAME GEORADIUS_RO} {
        test "$cmd command will not be marked with movablekeys" {
            set info [lindex [r command info $cmd] 0]
            assert_no_match {*movablekeys*} [lindex $info 2]
        }
    }

    foreach cmd {ZUNIONSTORE XREAD EVAL EXEC SORT SORT_RO MIGRATE GEORADIUS} {
        test "$cmd command is marked with movablekeys" {
            set info [lindex [r command info $cmd] 0]
            assert_match {*movablekeys*} [lindex $info 2]
        }
    }

    test "fuzzy traffic generator covers every data type" {
        # generate_fuzzy_traffic_on_key picks the commands to send by the type of
        # the key it is given. A data type with no command list makes the corrupt
        # dump fuzzer fail as soon as it restores a key of that type, which is
        # easy to miss because it depends on the payload it happens to corrupt.
        # Catch it here instead, where it fails on the very first CI run.

        # COMMAND DOCS group -> type name reported by TYPE.
        set type_groups [dict create string string list list set set sorted-set zset \
                                     hash hash stream stream pathhash pathhash]
        # Groups whose commands operate on the types above rather than adding one
        # of their own, plus the groups that are not about keys at all.
        set typeless_groups {bitmap cluster connection generic geo hyperloglog pubsub scripting server transactions}

        set supported [fuzzy_traffic_commands_by_type]
        set uncovered {}
        foreach {name doc} [r command docs] {
            # skip anything lacking a group field
            if {![dict exists $doc group]} continue
            # skip typeless_groups
            set group [dict get $doc group]
            if {[lsearch -exact $typeless_groups $group] != -1} continue
            if {![dict exists $type_groups $group] || ![dict exists $supported [dict get $type_groups $group]]} {
                lappend uncovered $group
            }
        }
        if {[llength $uncovered]} {
            fail "command groups with no fuzzy traffic command list: [lsort -unique $uncovered].\
                  Add them to fuzzy_traffic_commands_by_type in tests/support/util.tcl, and create a key\
                  of that type in generate_types in tests/integration/corrupt-dump-fuzzer.tcl."
        }

        foreach {type cmds} $supported {
            # SCAN validates the type name against the server's own type table, so
            # this rejects a type key that was misspelled.
            r scan 0 type $type
            foreach cmd $cmds {
                assert_not_equal {} [lindex [r command info $cmd] 0] "$type command $cmd does not exist"
            }
        }
    }

}
