source "../tests/includes/utils.tcl"

proc set_redis_announce_ip {addr} {
    foreach_valkey_id id {
        R $id config set replica-announce-ip $addr
    }
}

proc set_sentinel_config {keyword value} {
    foreach_sentinel_id id {
        S $id sentinel config set $keyword $value
    }
}

proc set_all_instances_hostname {hostname} {
    foreach_sentinel_id id {
        set_instance_attrib sentinel $id host $hostname
    }
    foreach_valkey_id id {
        set_instance_attrib valkey $id host $hostname
    }
}

test "(pre-init) Configure instances and sentinel for hostname use" {
    set ::host "localhost"
    restart_killed_instances
    set_all_instances_hostname $::host
    set_redis_announce_ip $::host
    set_sentinel_config resolve-hostnames yes
    set_sentinel_config announce-hostnames yes
}

source "../tests/includes/init-tests.tcl"

proc verify_hostname_announced {hostname} {
    foreach_sentinel_id id {
        # Master is reported with its hostname
        if {![string equal [lindex [S $id SENTINEL GET-PRIMARY-ADDR-BY-NAME mymaster] 0] $hostname]} {
            return 0
        }

        # Replicas are reported with their hostnames
        foreach replica [S $id SENTINEL REPLICAS mymaster] {
            if {![string equal [dict get $replica ip] $hostname]} {
                return 0
            }
        }
    }
    return 1
}

test "Sentinel announces hostnames" {
    # Check initial state
    verify_hostname_announced $::host

    # Disable announce-hostnames and confirm IPs are used
    set_sentinel_config announce-hostnames no
    assert {[verify_hostname_announced "127.0.0.1"] || [verify_hostname_announced "::1"]}
}

# Return the addresses Sentinel 0 reports for 'kind' (SENTINELS or REPLICAS).
proc sentinel_0_known_addrs {kind} {
    set addrs {}
    foreach instance [S 0 SENTINEL $kind mymaster] {
        lappend addrs [dict get $instance ip]
    }
    return $addrs
}

# Return the line of Sentinel 0's config file that contains 'pattern'.
proc sentinel_0_config_line {pattern} {
    set fp [open [file join "sentinel_0" "sentinel.conf"]]
    set content [read $fp]
    close $fp
    return [lsearch -inline [split $content "\n"] "*$pattern*"]
}

proc reset_all_sentinels {} {
    foreach_sentinel_id id {
        S $id SENTINEL RESET mymaster
    }
}

test "Sentinel config rewrite keeps hello addresses as one argument" {
    set_sentinel_config announce-hostnames yes
    set primary_port [get_instance_attrib valkey $master_id port]
    test_defer reset_all_sentinels
    # Unresolved addresses compare equal by their empty ip, so each needs its
    # own port.
    # The names are one DNS label longer than 63 characters, so musl rejects
    # them without a DNS query. Sentinel resolves them on the main thread.
    set pad [string repeat x 64]
    set cases [list \
        "${pad}hello-addr\nnext-line" 25199 [string repeat 0 40] "\"${pad}hello-addr\\nnext-line\"" \
        "${pad}hello'addr" 25198 [string repeat 1 40] "\"${pad}hello'addr\""]
    foreach {addr port runid quoted} $cases {
        R $master_id publish __sentinel__:hello "$addr,$port,$runid,0,mymaster,$::host,$primary_port,0"
        wait_for_condition 100 50 {
            [lsearch -exact [sentinel_0_known_addrs SENTINELS] $addr] != -1
        } else {
            fail "Sentinel 0 did not add the sentinel from the hello message"
        }
        assert_equal [sentinel_0_config_line $runid] \
            "sentinel known-sentinel mymaster $quoted $port \"$runid\""
    }

    kill_instance sentinel 0
    restart_instance sentinel 0
    foreach {addr port runid quoted} $cases {
        assert_not_equal -1 [lsearch -exact [sentinel_0_known_addrs SENTINELS] $addr]
    }
}

test "Sentinel config rewrite keeps a replica address as one argument" {
    set_sentinel_config announce-hostnames yes
    set pad [string repeat x 64]
    set addr "${pad}replica-addr\nnext-line"
    set replica_id 1
    set replica_port [get_instance_attrib valkey $replica_id port]
    test_defer reset_all_sentinels
    # Deferred scripts run in reverse, so the address is restored before the
    # replica reconnects.
    test_defer {
        R $replica_id client kill type master
        wait_for_condition 100 50 {
            ![string match "*replica-addr*" [R $master_id info replication]]
        } else {
            fail "The primary still reports the replica's test address"
        }
    }
    test_config_set [list R $replica_id] replica-announce-ip $addr
    R $replica_id client kill type master
    wait_for_condition 1000 50 {
        [lsearch -exact [sentinel_0_known_addrs REPLICAS] $addr] != -1
    } else {
        fail "Sentinel 0 did not add the replica from the primary's INFO"
    }

    assert_equal [sentinel_0_config_line replica-addr] \
        "sentinel known-replica mymaster \"${pad}replica-addr\\nnext-line\" $replica_port"
    kill_instance sentinel 0
    restart_instance sentinel 0
    assert_not_equal -1 [lsearch -exact [sentinel_0_known_addrs REPLICAS] $addr]
}

test "Sentinel config rewrite keeps primary addresses as one argument" {
    set_sentinel_config announce-hostnames yes
    set pad [string repeat x 64]
    set addr "${pad}primary-addr\nnext-line"
    # SENTINEL MONITOR rejects control characters, so load it from the file.
    kill_instance sentinel 0
    set fp [open [file join "sentinel_0" "sentinel.conf"] a]
    puts $fp "sentinel monitor quoted-primary \"${pad}primary-addr\\nnext-line\" 25199 2"
    close $fp
    restart_instance sentinel 0
    test_defer {S 0 SENTINEL REMOVE quoted-primary}
    S 0 SENTINEL FLUSHCONFIG

    assert_equal [sentinel_0_config_line primary-addr] \
        "sentinel monitor quoted-primary \"${pad}primary-addr\\nnext-line\" 25199 2"
    kill_instance sentinel 0
    restart_instance sentinel 0
    assert_equal [dict get [S 0 SENTINEL PRIMARY quoted-primary] ip] $addr

    # The unresolved primary announces an empty ip when hostnames are off.
    S 0 SENTINEL CONFIG SET announce-hostnames no
    assert_equal [sentinel_0_config_line "monitor quoted-primary"] \
        {sentinel monitor quoted-primary "" 25199 2}
    kill_instance sentinel 0
    restart_instance sentinel 0
    assert_equal [dict get [S 0 SENTINEL PRIMARY quoted-primary] name] quoted-primary
}

# Return how many times Sentinel 0 has logged a primary switch.
proc sentinel_0_switch_count {} {
    set fp [open [file join "sentinel_0" "log.txt"]]
    set content [read $fp]
    close $fp
    return [regexp -all {\+switch-master} $content]
}

# Return true if Sentinel 0 got a hello from each other Sentinel after 'since'.
proc sentinel_0_got_hellos_since {since} {
    set elapsed [expr {[clock milliseconds] - $since}]
    foreach sentinel [S 0 SENTINEL SENTINELS mymaster] {
        if {[dict get $sentinel last-hello-message] >= $elapsed} {return 0}
    }
    return 1
}

source "../tests/includes/init-tests.tcl"

test "Sentinel retries a switch after the new primary's hostname fails to resolve" {
    set_sentinel_config announce-hostnames yes
    # An earlier test file can leave Sentinel 0 logging nothing.
    set loglevel [lindex [S 0 SENTINEL CONFIG GET loglevel] 1]
    S 0 SENTINEL CONFIG SET loglevel notice
    test_defer [list S 0 SENTINEL CONFIG SET loglevel $loglevel]

    set old_addr [S 0 SENTINEL GET-PRIMARY-ADDR-BY-NAME mymaster]
    set old_epoch [dict get [S 0 SENTINEL PRIMARY mymaster] config-epoch]
    set old_switches [sentinel_0_switch_count]

    # With resolve-hostnames off only IP addresses resolve, so the new
    # primary's hostname fails to resolve on Sentinel 0 alone.
    S 0 SENTINEL CONFIG SET resolve-hostnames no
    test_defer {S 0 SENTINEL CONFIG SET resolve-hostnames yes}

    wait_for_condition 300 50 {
        [catch {S 1 SENTINEL FAILOVER mymaster}] == 0
    } else {
        fail "Sentinel manual failover did not start"
    }
    foreach_sentinel_id id {
        if {$id == 0} continue
        wait_for_condition 1000 50 {
            [S $id SENTINEL GET-PRIMARY-ADDR-BY-NAME mymaster] ne $old_addr
        } else {
            fail "Sentinel $id did not switch to the new primary"
        }
    }
    set new_addr [S 1 SENTINEL GET-PRIMARY-ADDR-BY-NAME mymaster]
    set new_epoch [dict get [S 1 SENTINEL PRIMARY mymaster] config-epoch]

    set switched [clock milliseconds]
    wait_for_condition 1000 50 {
        [sentinel_0_got_hellos_since $switched]
    } else {
        fail "Sentinel 0 did not get the other Sentinels' hellos"
    }
    set unresolved_addr [S 0 SENTINEL GET-PRIMARY-ADDR-BY-NAME mymaster]
    set unresolved_epoch [dict get [S 0 SENTINEL PRIMARY mymaster] config-epoch]
    set unresolved_switches [sentinel_0_switch_count]

    S 0 SENTINEL CONFIG SET resolve-hostnames yes
    wait_for_condition 1000 50 {
        [S 0 SENTINEL GET-PRIMARY-ADDR-BY-NAME mymaster] eq $new_addr
    } else {
        fail "Sentinel 0 did not switch once the hostname resolved"
    }
    assert_equal $new_epoch [dict get [S 0 SENTINEL PRIMARY mymaster] config-epoch]

    assert_equal $old_addr $unresolved_addr
    assert_equal $old_epoch $unresolved_epoch
    assert_equal $old_switches $unresolved_switches
    assert_equal [expr {$old_switches + 1}] [sentinel_0_switch_count]
}

# Sentinel 0 alone monitors "solo", so no other Sentinel sends hellos about it.
# Return the port of its primary.
proc monitor_solo {} {
    set port [lindex [S 0 SENTINEL GET-PRIMARY-ADDR-BY-NAME mymaster] 1]
    S 0 SENTINEL MONITOR solo $::host $port 5
    return $port
}

# Return the start of a hello about "solo" from a Sentinel that does not exist.
proc solo_hello_from {runid} {
    set sentinel_port [find_available_port $::valkey_base_port $::valkey_port_count]
    return "127.0.0.1,$sentinel_port,$runid,0,solo"
}

# Publish 'hello', from Sentinel 'runid', on the server with port 'port', and
# return once Sentinel 0 has processed it.
proc publish_pubsub_hello {port runid hello} {
    set id [get_instance_id_by_port valkey $port]
    # Sentinel 0 may not have subscribed yet, so publish until it knows the runid.
    wait_for_condition 1000 50 {
        [R $id publish __sentinel__:hello $hello] >= 0 &&
        [string match "*$runid*" [S 0 SENTINEL SENTINELS solo]]
    } else {
        fail "Sentinel 0 did not process the hello from $runid"
    }
}

proc solo_config_epoch {} {
    return [dict get [S 0 SENTINEL PRIMARY solo] config-epoch]
}

test "Sentinel waits after a failed lookup, except for a newer config epoch" {
    set_sentinel_config announce-hostnames yes
    set port [monitor_solo]
    test_defer {S 0 SENTINEL REMOVE solo}
    set period [dict get [S 0 SENTINEL DEBUG] PUBLISH-PERIOD]
    test_defer [list S 0 SENTINEL DEBUG publish-period $period]
    S 0 SENTINEL DEBUG publish-period 600000
    set other [find_available_port $::valkey_base_port $::valkey_port_count]
    set from [solo_hello_from [string repeat a 40]]
    set unresolvable [string repeat x 64]

    S 0 publish __sentinel__:hello "$from,$unresolvable,$other,1"
    S 0 publish __sentinel__:hello "$from,$::host,$other,1"
    assert_equal 0 [solo_config_epoch]
    S 0 publish __sentinel__:hello "$from,$::host,$other,2"
    assert_equal 2 [solo_config_epoch]

    # SENTINEL RESET ends the wait.
    S 0 publish __sentinel__:hello "$from,$unresolvable,$port,3"
    S 0 SENTINEL RESET solo
    S 0 publish __sentinel__:hello "$from,$::host,$port,3"
    assert_equal 3 [solo_config_epoch]

    # Even with no wait left, only a direct hello with the failed epoch retries.
    S 0 publish __sentinel__:hello "$from,$unresolvable,$other,5"
    S 0 SENTINEL RESET solo
    set runid [string repeat b 40]
    publish_pubsub_hello $port $runid "[solo_hello_from $runid],$::host,$port,5"
    S 0 publish __sentinel__:hello "$from,$::host,$port,4"
    assert_equal 3 [solo_config_epoch]
    S 0 publish __sentinel__:hello "$from,$::host,$port,5"
    assert_equal 5 [solo_config_epoch]

    # The wait also ends by itself. A slow failed lookup makes it longer, so
    # send the hello until it is applied.
    S 0 SENTINEL DEBUG publish-period 1
    S 0 publish __sentinel__:hello "$from,$unresolvable,$other,6"
    wait_for_condition 1000 50 {
        [S 0 publish __sentinel__:hello "$from,$::host,$port,6"] >= 0 &&
        [solo_config_epoch] == 6
    } else {
        fail "Sentinel 0 did not retry after the wait"
    }
}

test "An ignored Pub/Sub hello does not delay a direct hello" {
    set_sentinel_config announce-hostnames yes
    set port [monitor_solo]
    test_defer {S 0 SENTINEL REMOVE solo}
    set period [dict get [S 0 SENTINEL DEBUG] PUBLISH-PERIOD]
    test_defer [list S 0 SENTINEL DEBUG publish-period $period]
    S 0 SENTINEL DEBUG publish-period 600000
    set other [find_available_port $::valkey_base_port $::valkey_port_count]
    set runid [string repeat c 40]
    set from [solo_hello_from $runid]

    publish_pubsub_hello $port $runid "$from,[string repeat x 64],$other,1"
    assert_equal 0 [solo_config_epoch]
    S 0 publish __sentinel__:hello "$from,$::host,$other,1"
    assert_equal [list $::host $other] [S 0 SENTINEL GET-PRIMARY-ADDR-BY-NAME solo]
    assert_equal 1 [solo_config_epoch]
}

# We need to revert any special configuration because all tests currently
# share the same instances.
test "(post-cleanup) Configure instances and sentinel for IPs" {
    set ::host "127.0.0.1"
    set_all_instances_hostname $::host
    set_redis_announce_ip $::host
    set_sentinel_config resolve-hostnames no
    set_sentinel_config announce-hostnames no
}
