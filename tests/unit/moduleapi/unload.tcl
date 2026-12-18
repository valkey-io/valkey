# MODULE UNLOAD frees the module's commands. Clients that still hold a pointer
# to one of them (a queued MULTI command, a pipelined or postponed command,
# their last command) must not read the freed command afterwards.
set testmodule [file normalize tests/modules/zset.so]

proc load_and_populate {module} {
    r module load $module
    r del k
    r zadd k 0 a 0 b 0 c
}

start_server {tags {"modules"}} {
    test {MODULE UNLOAD aborts a transaction that queued a module command} {
        load_and_populate $testmodule
        set rd [valkey_client]
        $rd multi
        assert_equal QUEUED [$rd zset.rangebylex k - +]
        r module unload zset
        assert_error {EXECABORT*} {$rd exec}
        $rd close
        assert_equal PONG [r ping]
    }

    test {MODULE UNLOAD inside a transaction fails the module commands queued after it} {
        load_and_populate $testmodule
        r multi
        r zset.rangebylex k - +
        r module unload zset
        r zset.rangebylex k - +
        # The reply array holds an error, read it raw so the client doesn't throw.
        r readraw 1
        set raw [list [r exec]]
        for {set i 0} {$i < 9} {incr i} { lappend raw [r read] }
        r readraw 0
        assert_equal [list *3 *3 {$1} a {$1} b {$1} c +OK] [lrange $raw 0 end-1]
        assert_match {-ERR unknown command*} [lindex $raw end]
        assert_equal PONG [r ping]
    }

    test {MODULE UNLOAD clears the last command of clients that ran a module command} {
        load_and_populate $testmodule
        set rd [valkey_client]
        assert_equal {a b c} [$rd zset.rangebylex k - +]
        set id [$rd client id]
        assert_match {*cmd=client|id*} [r client list id $id]
        assert_equal {a b c} [$rd zset.rangebylex k - +]
        r module unload zset
        assert_match {*cmd=NULL*} [r client list id $id]
        $rd close
    }

    test {MODULE UNLOAD fails pipelined module commands parsed before the unload} {
        load_and_populate $testmodule
        set rd [valkey_deferring_client]
        # One write, so the server parses and looks up both commands before
        # running the unload.
        $rd write [format_command module unload zset]
        $rd write [format_command zset.rangebylex k - +]
        $rd flush
        assert_equal OK [$rd read]
        assert_error {ERR unknown command*} {$rd read}
        $rd close
        assert_equal PONG [r ping]
    }

    test {MODULE UNLOAD fails a module command postponed by CLIENT PAUSE} {
        load_and_populate $testmodule
        r client pause 100000 write
        set rd [valkey_deferring_client]
        $rd zset.add k 1 d
        wait_for_blocked_clients_count 1
        r module unload zset
        r client unpause
        assert_error {ERR unknown command*} {$rd read}
        $rd close
        assert_equal PONG [r ping]
    }
}

# Clients whose commands an IO thread looked up before the unload. Timing
# dependent, so a run without the fix crashes only sometimes.
start_server {tags {"modules external:skip"} overrides {io-threads 3 io-threads-always-active yes}} {
    test {MODULE UNLOAD while clients pipeline module commands through IO threads} {
        load_and_populate $testmodule
        r module unload zset
        set clients {}
        for {set i 0} {$i < 4} {incr i} { lappend clients [valkey_deferring_client] }
        set pipeline 100
        for {set round 0} {$round < 20} {incr round} {
            r module load $testmodule
            foreach rd $clients {
                for {set k 0} {$k < $pipeline} {incr k} {
                    $rd write [format_command zset.rangebylex k - +]
                }
                $rd flush
            }
            r module unload zset
            foreach rd $clients {
                for {set k 0} {$k < $pipeline} {incr k} {
                    catch {$rd read} reply
                    if {$reply ne {a b c} && ![string match {ERR unknown command*} $reply]} {
                        fail "unexpected reply: $reply"
                    }
                }
            }
        }
        foreach rd $clients { $rd close }
        assert_equal PONG [r ping]
    }
}
