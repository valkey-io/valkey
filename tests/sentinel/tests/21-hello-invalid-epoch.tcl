# Test that Sentinel ignores hello messages with invalid epochs.
source "../tests/includes/init-tests.tcl"

# The current epoch isn't exposed by any command, so flush the config and
# read it from there.
proc get_sentinel_current_epoch {id} {
    S $id SENTINEL FLUSHCONFIG
    set content [exec cat [file join "sentinel_$id" "sentinel.conf"]]
    if {![regexp -line {^sentinel current-epoch (\d+)$} $content -> epoch]} {
        fail "sentinel $id has no current-epoch in its config"
    }
    return $epoch
}

test "Sentinel ignores hello messages with a negative epoch" {
    set fake_runid 0123456789abcdef0123456789abcdef01234567
    set master_ip [get_instance_attrib valkey $master_id host]
    set master_port [get_instance_attrib valkey $master_id port]

    # Earlier units leave the current epoch wherever their failovers and votes
    # took it, and a vote is only granted for an epoch that isn't behind it.
    # Ask every Sentinel for the same epoch, one past the highest one.
    set vote_epoch 0
    foreach_sentinel_id id {
        set epoch [get_sentinel_current_epoch $id]
        if {$epoch > $vote_epoch} {set vote_epoch $epoch}
    }
    incr vote_epoch

    foreach_sentinel_id id {
        # PUBLISH on a Sentinel processes the hello before replying, so no
        # wait is needed. Negative current epoch, negative primary config
        # epoch, and a negative epoch below LLONG_MIN.
        foreach epochs {{-1 0} {1 -1} {-9223372036854775809 0}} {
            lassign $epochs cur cfg
            S $id publish __sentinel__:hello "127.0.0.1,31098,$fake_runid,$cur,mymaster,$master_ip,$master_port,$cfg"
        }

        # The whole message was dropped, so the sender was not added.
        assert_no_match "*$fake_runid*" [S $id SENTINEL SENTINELS mymaster]

        # The current epoch did not wrap around: a vote for a normal epoch
        # is still granted.
        set myid [S $id SENTINEL MYID]
        set result [S $id SENTINEL IS-PRIMARY-DOWN-BY-ADDR $master_ip $master_port $vote_epoch $myid]
        assert_equal $myid [lindex $result 1]
        assert_equal $vote_epoch [lindex $result 2]
    }
}
