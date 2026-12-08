# A hello that reaches Sentinel through the Pub/Sub channel of a monitored
# instance can be published by any client allowed to PUBLISH there.

source "../tests/includes/utils.tcl"

# All units share the same instances. On this branch the unit that runs before
# this one, 15-config-set-config-get.tcl, leaves every Sentinel announcing the
# same port, and Sentinels that announce the same address cannot discover each
# other in the init tests.
test "(pre-init) Undo SENTINEL CONFIG SET changes" {
    restart_killed_instances
    foreach_sentinel_id id {
        assert_equal {OK} [S $id SENTINEL CONFIG SET resolve-hostnames no announce-port 0]
    }
}

source "../tests/includes/init-tests.tcl"

foreach_sentinel_id id {
    # A primary looks sane only with an INFO reply from the last 2 * info-period.
    # The default period keeps that true for a healthy primary.
    S $id sentinel debug info-period 10000
    # Sentinel converts a replica that reports itself as primary back after
    # 4 * publish-period, which must not happen while a test relies on it.
    S $id sentinel debug publish-period 10000
}

set ::hello_user "hello-publisher"
set ::hello_pass "hello-publisher-pass"

proc sentinel_knows_runid {id runid} {
    foreach s [S $id SENTINEL SENTINELS mymaster] {
        if {[dict get $s runid] eq $runid} {return 1}
    }
    return 0
}

proc replica_role_reported {id ip port} {
    foreach r [S $id SENTINEL REPLICAS mymaster] {
        if {[dict get $r ip] eq $ip && [dict get $r port] == $port} {
            return [dict get $r role-reported]
        }
    }
    return {}
}

proc wait_for_replica_role_reported {ip port role} {
    foreach_sentinel_id id {
        wait_for_condition 1000 50 {
            [replica_role_reported $id $ip $port] eq $role
        } else {
            fail "Sentinel $id did not see replica $ip:$port report role $role"
        }
    }
}

proc config_epochs {} {
    set epochs {}
    foreach_sentinel_id id {
        lappend epochs [dict get [S $id SENTINEL MASTER mymaster] config-epoch]
    }
    return $epochs
}

proc assert_primary {addr epochs} {
    foreach_sentinel_id id {
        assert_equal $addr [S $id SENTINEL GET-MASTER-ADDR-BY-NAME mymaster]
    }
    assert_equal $epochs [config_epochs]
}

# Publish, on server instance 'id' and as a user that may only PUBLISH to the
# hello channel, a hello from a new Sentinel 'runid' that names 'ip:port' as the
# primary with config epoch 'epoch'. Returns once every Sentinel processed it.
proc publish_hello {id runid epoch ip port} {
    R $id ACL SETUSER $::hello_user on >$::hello_pass resetchannels &__sentinel__:hello -@all +publish
    set sentinel_port [find_available_port $::redis_base_port $::redis_port_count]
    set c [redis_client redis $id]
    $c AUTH $::hello_user $::hello_pass
    $c PUBLISH __sentinel__:hello "127.0.0.1,$sentinel_port,$runid,$epoch,mymaster,$ip,$port,$epoch"
    $c close
    foreach_sentinel_id sid {
        wait_for_condition 1000 50 {
            [sentinel_knows_runid $sid $runid]
        } else {
            fail "Sentinel $sid did not process the hello from $runid"
        }
    }
}

test "A hello published on a monitored instance does not move a healthy primary" {
    set addr [S 0 SENTINEL GET-MASTER-ADDR-BY-NAME mymaster]
    set primary_id [get_instance_id_by_port redis [lindex $addr 1]]
    set epochs [config_epochs]
    set epoch [expr {[tcl::mathfunc::max {*}$epochs] + 1}]

    # An address no Sentinel monitors.
    set port [find_available_port $::redis_base_port $::redis_port_count]
    publish_hello $primary_id [string repeat a 40] $epoch 127.0.0.1 $port
    assert_primary $addr $epochs

    # A monitored replica.
    set replica [lindex [S 0 SENTINEL REPLICAS mymaster] 0]
    set ip [dict get $replica ip]
    set port [dict get $replica port]
    wait_for_replica_role_reported $ip $port slave
    publish_hello $primary_id [string repeat b 40] $epoch $ip $port
    assert_primary $addr $epochs
}

test "A hello published on a monitored instance updates the config epoch of the current primary" {
    set addr [S 0 SENTINEL GET-MASTER-ADDR-BY-NAME mymaster]
    set primary_id [get_instance_id_by_port redis [lindex $addr 1]]
    set epoch [expr {[tcl::mathfunc::max {*}[config_epochs]] + 1}]

    publish_hello $primary_id [string repeat 0 40] $epoch {*}$addr
    assert_primary $addr [lrepeat [llength $::sentinel_instances] $epoch]
}

test "A hello published on a monitored instance does not move a healthy primary to a replica reporting itself as primary" {
    set addr [S 0 SENTINEL GET-MASTER-ADDR-BY-NAME mymaster]
    set primary_id [get_instance_id_by_port redis [lindex $addr 1]]
    set epochs [config_epochs]
    set epoch [expr {[tcl::mathfunc::max {*}$epochs] + 1}]

    set replica [lindex [S 0 SENTINEL REPLICAS mymaster] 0]
    set ip [dict get $replica ip]
    set port [dict get $replica port]
    set replica_id [get_instance_id_by_port redis $port]

    # This is also how the old primary looks to Sentinel after a failover,
    # until Sentinel converts it.
    R $replica_id REPLICAOF NO ONE
    wait_for_replica_role_reported $ip $port master

    publish_hello $primary_id [string repeat c 40] $epoch $ip $port
    assert_primary $addr $epochs
    foreach_sentinel_id id {
        assert_equal master [replica_role_reported $id $ip $port]
    }

    # Cleanup: make the replica follow the primary again.
    R $replica_id REPLICAOF [get_instance_attrib redis $primary_id host] [lindex $addr 1]
}

test "A hello published on a monitored instance moves a down primary only to a replica reporting itself as primary" {
    set addr [S 0 SENTINEL GET-MASTER-ADDR-BY-NAME mymaster]
    set primary_id [get_instance_id_by_port redis [lindex $addr 1]]
    set epochs [config_epochs]
    set epoch [expr {[tcl::mathfunc::max {*}$epochs] + 1}]

    set replicas [S 0 SENTINEL REPLICAS mymaster]
    set ip [dict get [lindex $replicas 0] ip]
    set port [dict get [lindex $replicas 0] port]
    set replica_id [get_instance_id_by_port redis $port]
    set other_ip [dict get [lindex $replicas 1] ip]
    set other_port [dict get [lindex $replicas 1] port]
    wait_for_replica_role_reported $other_ip $other_port slave
    set unknown_port [find_available_port $::redis_base_port $::redis_port_count]

    # Without a reachable quorum Sentinel does not fail the primary over itself.
    set quorums {}
    foreach_sentinel_id id {
        lappend quorums [dict get [S $id SENTINEL MASTER mymaster] quorum]
        S $id SENTINEL SET mymaster quorum [expr {[llength $::sentinel_instances] + 1}]
    }
    kill_instance redis $primary_id
    foreach_sentinel_id id {
        wait_for_condition 1000 50 {
            [string match "*s_down*" [dict get [S $id SENTINEL MASTER mymaster] flags]]
        } else {
            fail "Sentinel $id did not mark the primary as down"
        }
    }

    publish_hello $replica_id [string repeat d 40] $epoch 127.0.0.1 $unknown_port
    assert_primary $addr $epochs
    publish_hello $replica_id [string repeat e 40] $epoch $other_ip $other_port
    assert_primary $addr $epochs

    R $replica_id REPLICAOF NO ONE
    wait_for_replica_role_reported $ip $port master
    publish_hello $replica_id [string repeat f 40] $epoch $ip $port
    assert_primary [list $ip $port] [lrepeat [llength $::sentinel_instances] $epoch]

    # Cleanup: restart the old primary and restore the quorum of each Sentinel.
    restart_instance redis $primary_id
    foreach_sentinel_id id {
        S $id SENTINEL SET mymaster quorum [lindex $quorums $id]
    }
}

test "(post-cleanup) Remove the hello publisher user and restore the publish period" {
    foreach_redis_id id {
        R $id ACL DELUSER $::hello_user
    }
    foreach_sentinel_id id {
        S $id sentinel debug publish-period 2000
    }
}
