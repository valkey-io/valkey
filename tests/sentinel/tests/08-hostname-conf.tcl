source "../tests/includes/utils.tcl"

proc set_redis_announce_ip {addr} {
    foreach_redis_id id {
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
    foreach_redis_id id {
        set_instance_attrib redis $id host $hostname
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
        if {![string equal [lindex [S $id SENTINEL GET-MASTER-ADDR-BY-NAME mymaster] 0] $hostname]} {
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
    set primary_port [get_instance_attrib redis $master_id port]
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

    # Cleanup: forget the sentinels added from the hello messages.
    reset_all_sentinels
}

test "Sentinel config rewrite keeps a replica address as one argument" {
    set_sentinel_config announce-hostnames yes
    set pad [string repeat x 64]
    set addr "${pad}replica-addr\nnext-line"
    set replica_id 1
    set replica_port [get_instance_attrib redis $replica_id port]
    set origin_addr [lindex [R $replica_id config get replica-announce-ip] 1]
    R $replica_id config set replica-announce-ip $addr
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

    # Cleanup: restore the address before the replica reconnects, then forget
    # the replica added under the test address.
    R $replica_id config set replica-announce-ip $origin_addr
    R $replica_id client kill type master
    wait_for_condition 100 50 {
        ![string match "*replica-addr*" [R $master_id info replication]]
    } else {
        fail "The primary still reports the replica's test address"
    }
    reset_all_sentinels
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
    S 0 SENTINEL FLUSHCONFIG

    assert_equal [sentinel_0_config_line primary-addr] \
        "sentinel monitor quoted-primary \"${pad}primary-addr\\nnext-line\" 25199 2"
    kill_instance sentinel 0
    restart_instance sentinel 0
    assert_equal [dict get [S 0 SENTINEL MASTER quoted-primary] ip] $addr

    # The unresolved primary announces an empty ip when hostnames are off.
    S 0 SENTINEL CONFIG SET announce-hostnames no
    assert_equal [sentinel_0_config_line "monitor quoted-primary"] \
        {sentinel monitor quoted-primary "" 25199 2}
    kill_instance sentinel 0
    restart_instance sentinel 0
    assert_equal [dict get [S 0 SENTINEL MASTER quoted-primary] name] quoted-primary

    # Cleanup: stop monitoring the primary loaded from the file.
    S 0 SENTINEL REMOVE quoted-primary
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