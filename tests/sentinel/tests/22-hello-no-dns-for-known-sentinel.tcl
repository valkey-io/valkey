# Test that a hello from an already known Sentinel does not resolve its
# hostname. The lookup blocks the event loop, and Sentinels get a hello from
# every other Sentinel several times a second.
source "../tests/includes/init-tests.tcl"

proc count_resolve_failures {id hostname} {
    set content [exec cat [file join "sentinel_$id" "log.txt"]]
    return [regexp -all "Failed to resolve hostname '$hostname'" $content]
}

test "(pre) Enable resolve-hostnames" {
    foreach_sentinel_id id {
        S $id sentinel config set resolve-hostnames yes
    }
}

test "Sentinel does not resolve the hostname of a known Sentinel on hello" {
    # A hostname that cannot resolve, so every lookup leaves a log line.
    set hostname "sentinel-hello.invalid"
    set fake_runid 0123456789abcdef0123456789abcdef01234567
    set master_ip [get_instance_attrib valkey $master_id host]
    set master_port [get_instance_attrib valkey $master_id port]
    set hello "$hostname,31099,$fake_runid,0,mymaster,$master_ip,$master_port,0"

    set id 0
    # PUBLISH on a Sentinel processes the hello before replying. The first
    # one adds the sender, under an unresolved hostname.
    S $id publish __sentinel__:hello $hello
    assert_match "*$fake_runid*" [S $id SENTINEL SENTINELS mymaster]

    set before [count_resolve_failures $id $hostname]
    for {set i 0} {$i < 50} {incr i} {
        S $id publish __sentinel__:hello $hello
    }
    set after [count_resolve_failures $id $hostname]

    # Reconnecting to the unreachable Sentinel still resolves its hostname,
    # at most once per ping period, so allow for a couple of those.
    assert_lessthan [expr {$after - $before}] 5
}

test "(post-cleanup) Forget the fake Sentinel and disable resolve-hostnames" {
    foreach_sentinel_id id {
        S $id sentinel config set resolve-hostnames no
    }
    S 0 SENTINEL RESET mymaster
}
