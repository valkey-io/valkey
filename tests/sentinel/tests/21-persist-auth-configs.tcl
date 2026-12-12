# With persist-auth-configs no, a sentinel config rewrite (FLUSHCONFIG here)
# must not write the sentinel auth values. It neither adds lines missing from
# the file nor updates lines already there, so the file keeps its old values.
# With yes, the current values are written.

source "../tests/includes/init-tests.tcl"

# Rewrite the sentinel_0 config file without its auth lines, set the policy and
# any extra lines, and restart sentinel 0 so the file takes effect.
proc sentinel_0_restart_with {policy extra_lines} {
    set conf [file join "sentinel_0" "sentinel.conf"]
    set content [exec cat $conf]
    set content [regsub -all -line {^(sentinel (auth-pass|auth-user|sentinel-user|sentinel-pass) |persist-auth-configs ).*\n} $content {}]
    set content [string trimright $content "\n"]
    append content "\npersist-auth-configs $policy"
    foreach line $extra_lines {
        append content "\n$line"
    }
    append content "\n"

    set fd [open $conf w]
    puts -nonewline $fd $content
    close $fd

    kill_instance sentinel 0
    restart_instance sentinel 0
}

proc sentinel_0_conf {} {
    return [exec cat [file join "sentinel_0" "sentinel.conf"]]
}

# Run the script, then put the sentinel_0 config file back as it was and
# restart sentinel 0, even if the script fails.
proc with_sentinel_0_conf_restored {code} {
    set conf [file join "sentinel_0" "sentinel.conf"]
    set orig [sentinel_0_conf]
    try {
        uplevel 1 $code
    } finally {
        set fd [open $conf w]
        puts -nonewline $fd $orig
        close $fd

        kill_instance sentinel 0
        restart_instance sentinel 0
    }
}

test "persist-auth-configs no does not add sentinel auth lines missing from the file" {
    with_sentinel_0_conf_restored {
        sentinel_0_restart_with no {}

        S 0 SENTINEL SET mymaster auth-pass pass1
        S 0 SENTINEL SET mymaster auth-user user1
        S 0 SENTINEL CONFIG SET sentinel-user suser1
        S 0 SENTINEL CONFIG SET sentinel-pass spass1
        S 0 SENTINEL FLUSHCONFIG

        set content [sentinel_0_conf]
        assert {[string first "sentinel monitor mymaster" $content] >= 0}
        assert {[string first "sentinel auth-pass" $content] < 0}
        assert {[string first "sentinel auth-user" $content] < 0}
        assert {[string first "sentinel sentinel-user" $content] < 0}
        assert {[string first "sentinel sentinel-pass" $content] < 0}
    }
}

test "persist-auth-configs no leaves the sentinel auth lines already in the file" {
    with_sentinel_0_conf_restored {
        sentinel_0_restart_with no {
            "sentinel auth-pass mymaster old"
            "sentinel auth-user mymaster olduser"
            "sentinel sentinel-user oldsuser"
            "sentinel sentinel-pass oldspass"
        }

        S 0 SENTINEL SET mymaster auth-pass new
        S 0 SENTINEL SET mymaster auth-user newuser
        S 0 SENTINEL CONFIG SET sentinel-user newsuser
        S 0 SENTINEL CONFIG SET sentinel-pass newspass
        S 0 SENTINEL FLUSHCONFIG

        set content [sentinel_0_conf]
        assert {[string first "sentinel auth-pass mymaster old" $content] >= 0}
        assert {[string first "sentinel auth-user mymaster olduser" $content] >= 0}
        assert {[string first "sentinel sentinel-user oldsuser" $content] >= 0}
        assert {[string first "sentinel sentinel-pass oldspass" $content] >= 0}
        assert {[string first "newspass" $content] < 0}
    }
}

test "persist-auth-configs yes writes the sentinel auth lines" {
    with_sentinel_0_conf_restored {
        sentinel_0_restart_with yes {}

        S 0 SENTINEL SET mymaster auth-pass pass1
        S 0 SENTINEL SET mymaster auth-user user1
        S 0 SENTINEL CONFIG SET sentinel-user suser1
        S 0 SENTINEL CONFIG SET sentinel-pass spass1
        S 0 SENTINEL FLUSHCONFIG

        set content [sentinel_0_conf]
        assert {[string first {sentinel auth-pass mymaster "pass1"} $content] >= 0}
        assert {[string first {sentinel auth-user mymaster "user1"} $content] >= 0}
        assert {[string first {sentinel sentinel-user "suser1"} $content] >= 0}
        assert {[string first {sentinel sentinel-pass "spass1"} $content] >= 0}
    }
}
