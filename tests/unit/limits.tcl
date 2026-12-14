start_server {tags {"limits network external:skip"} overrides {maxclients 10}} {
    if {$::tls} {
        set expected_code "*I/O error*"
    } else {
        set expected_code "*ERR max*reached*"
    }
    test {Check if maxclients works refusing connections} {
        set c 0
        catch {
            while {$c < 50} {
                incr c
                set rd [valkey_deferring_client]
                $rd ping
                $rd read
                after 100
            }
        } e
        assert {$c > 8 && $c <= 10}
        set e
    } $expected_code
}

# A process without privileges can lower its hard open files limit but can never
# raise it again, so raising maxclients must not lower it.
if {$::tcl_platform(os) eq "Linux" && [auto_execok prlimit] ne ""} {
    start_server {tags {"limits external:skip valgrind:skip"} overrides {maxclients 20}} {
        proc get_nofile_limits {pid} {
            set fd [open "/proc/$pid/limits"]
            set data [read $fd]
            close $fd
            if {![regexp {Max open files\s+(\S+)\s+(\S+)} $data -> soft hard]} {
                fail "Cannot read the open files limits of process $pid"
            }
            return [list $soft $hard]
        }

        set pid [srv 0 pid]

        # Setting a hard limit above the inherited one needs privileges.
        if {[catch {exec prlimit --pid $pid --nofile=512:8192}]} {
            puts "Skipping the open files hard limit test: cannot set a hard limit of 8192"
        } else {
            test {Raising maxclients does not lower the hard open files limit} {
                assert_equal {512 8192} [get_nofile_limits $pid]

                r config set maxclients 2000
                lassign [get_nofile_limits $pid] soft hard
                assert_morethan_equal $soft 2000
                assert_equal 8192 $hard

                # With the hard limit lowered to 2032 a second raise would fail.
                r config set maxclients 4000
                assert_equal 4000 [lindex [r config get maxclients] 1]
                lassign [get_nofile_limits $pid] soft hard
                assert_morethan_equal $soft 4000
                assert_equal 8192 $hard
            }
        }
    }
}
