# Test that a hello from an already known Sentinel does not resolve its
# hostname. The lookup blocks the event loop, and Sentinels get a hello from
# every other Sentinel several times a second.
source "../tests/includes/init-tests.tcl"

proc count_resolve_failures {id hostname} {
    set content [exec cat [file join "sentinel_$id" "log.txt"]]
    return [regexp -all "Failed to resolve hostname '$hostname'" $content]
}

# Set a Sentinel config for the current test only, and forget the fake
# Sentinels it added when the test ends, whether it passed or failed.
proc sentinel_config_for_test {id param value} {
    set old [lindex [S $id SENTINEL CONFIG GET $param] 1]
    S $id SENTINEL CONFIG SET $param $value
    test_defer [list S $id SENTINEL CONFIG SET $param $old]
}

proc known_sentinel_field {id runid field} {
    foreach s [S $id SENTINEL SENTINELS mymaster] {
        if {[dict get $s runid] eq $runid} {
            return [dict get $s $field]
        }
    }
    fail "sentinel $id does not know $runid"
}

test "Sentinel does not resolve the hostname of a known Sentinel on hello" {
    set id 0
    test_defer [list S $id SENTINEL RESET mymaster]
    sentinel_config_for_test $id resolve-hostnames yes
    # Earlier units can leave the log level at nothing.
    sentinel_config_for_test $id loglevel warning

    # A hostname that cannot resolve, so every lookup leaves a log line. Port 0
    # keeps Sentinel from connecting to the fake peer, which would resolve the
    # hostname on its own schedule and blur the count.
    set hostname "sentinel-hello.invalid"
    set fake_runid 0123456789abcdef0123456789abcdef01234567
    set master_ip [get_instance_attrib valkey $master_id host]
    set master_port [get_instance_attrib valkey $master_id port]
    set hello "$hostname,0,$fake_runid,0,mymaster,$master_ip,$master_port,0"

    # PUBLISH on a Sentinel processes the hello before replying. The first
    # one adds the sender, under an unresolved hostname.
    S $id publish __sentinel__:hello $hello
    assert_match "*$fake_runid*" [S $id SENTINEL SENTINELS mymaster]

    # Adding the sender had to resolve it, so the log line counted below exists.
    set before [count_resolve_failures $id $hostname]
    assert_morethan $before 0
    for {set i 0} {$i < 50} {incr i} {
        S $id publish __sentinel__:hello $hello
    }
    assert_equal $before [count_resolve_failures $id $hostname]
}

test "Sentinel keeps the hostname a Sentinel known by IP announces" {
    set id 0
    test_defer [list S $id SENTINEL RESET mymaster]
    sentinel_config_for_test $id resolve-hostnames yes
    sentinel_config_for_test $id announce-hostnames no

    set fake_runid 89abcdef0123456789abcdef0123456789abcdef
    set master_ip [get_instance_attrib valkey $master_id host]
    set master_port [get_instance_attrib valkey $master_id port]
    set tail "0,$fake_runid,0,mymaster,$master_ip,$master_port,0"

    # Find the address localhost resolves to here.
    S $id publish __sentinel__:hello "localhost,$tail"
    set ip [known_sentinel_field $id $fake_runid ip]
    S $id SENTINEL RESET mymaster

    # Know the Sentinel by that IP, as a known-sentinel line saved without
    # announce-hostnames does after a restart, then get a hello naming it
    # localhost. It is the same Sentinel, and it is now known as localhost.
    S $id publish __sentinel__:hello "$ip,$tail"
    # With announce-hostnames the ip field shows the stored hostname.
    S $id SENTINEL CONFIG SET announce-hostnames yes
    assert_equal $ip [known_sentinel_field $id $fake_runid ip]
    S $id publish __sentinel__:hello "localhost,$tail"
    assert_equal localhost [known_sentinel_field $id $fake_runid ip]

    # Once known by a hostname, a hello with its IP leaves the hostname.
    S $id publish __sentinel__:hello "$ip,$tail"
    assert_equal localhost [known_sentinel_field $id $fake_runid ip]
}
