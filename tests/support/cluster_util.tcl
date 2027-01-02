# Cluster helper functions

source tests/support/cli.tcl
source tests/support/cluster.tcl

proc config_set_all_nodes {keyword value} {
    for {set j 0} {$j < [llength $::servers]} {incr j} {
        R $j config set $keyword $value
    }
}

proc get_instance_id_by_port {type port} {
    for {set j 0} {$j < [llength $::servers]} {incr j} {
        if {[srv [expr -1*$j] port] == $port} {
            return $j
        }
    }
    fail "Instance port $port not found."
}

# Check if the cluster is writable and readable. Use node "port"
# as a starting point to talk with the cluster.
proc cluster_write_test {port} {
    set prefix [randstring 20 20 alpha]
    set cluster [valkey_cluster 127.0.0.1:$port]
    for {set j 0} {$j < 100} {incr j} {
        $cluster set key.$j $prefix.$j
    }
    for {set j 0} {$j < 100} {incr j} {
        assert {[$cluster get key.$j] eq "$prefix.$j"}
    }
    $cluster close
}

# Helper function to attempt to have each node in a cluster
# meet each other.
proc join_nodes_in_cluster {} {
    # Join node 0 with 1, 1 with 2, ... and so forth.
    # If auto-discovery works all nodes will know every other node
    # eventually.
    set ids {}
    for {set id 0} {$id < [llength $::servers]} {incr id} {lappend ids $id}
    for {set j 0} {$j < [expr [llength $ids]-1]} {incr j} {
        set a [lindex $ids $j]
        set b [lindex $ids [expr $j+1]]
        set b_port [srv -$b port]
        R $a cluster meet 127.0.0.1 $b_port
    }

    for {set id 0} {$id < [llength $::servers]} {incr id} {
        wait_for_condition 1000 50 {
            [llength [get_cluster_nodes $id connected]] == [llength $ids]
        } else {
            return 0
        }
    }
    return 1
}

# Search the first node starting from ID $first that is not
# already configured as a replica.
proc cluster_find_available_replica {first} {
    for {set id 0} {$id < [llength $::servers]} {incr id} {
        if {$id < $first} continue
        set me [cluster_get_myself $id]
        if {[dict get $me slaveof] eq {-}} {return $id}
    }
    fail "No available replicas"
}

proc fix_cluster {addr} {
    set code [catch {
        exec $::VALKEY_CLI_BIN {*}[valkeycli_tls_config "./tests"] --cluster fix $addr << yes
    } result]
    if {$code != 0} {
        puts "valkey-cli --cluster fix returns non-zero exit code, output below:\n$result"
    }
    # Note: valkey-cli --cluster fix may return a non-zero exit code if nodes don't agree,
    # but we can ignore that and rely on the check below.
    wait_for_cluster_state ok
    wait_for_condition 100 100 {
        [catch {exec $::VALKEY_CLI_BIN {*}[valkeycli_tls_config "./tests"] --cluster check $addr} result] == 0
    } else {
        puts "valkey-cli --cluster check returns non-zero exit code, output below:\n$result"
        fail "Cluster could not settle with configuration"
    }
}

# Check if cluster configuration is consistent.
# All the nodes in the cluster should show same slots configuration and have health
# state "online" to be considered as consistent.
proc cluster_config_consistent {} {
    for {set j 0} {$j < [llength $::servers]} {incr j} {
        # Check if all the nodes are online
        set shards_cfg [R $j CLUSTER SHARDS]
        foreach shard_cfg $shards_cfg {
            set nodes [dict get $shard_cfg nodes]
            foreach node $nodes {
                if {[dict get $node health] ne "online"} {
                    return 0
                }
            }
        }

        if {$j == 0} {
            set base_cfg [R $j cluster slots]
        } else {
            if {[R $j cluster slots] != $base_cfg} {
                return 0
            }
        }
    }

    return 1
}

# Check if cluster size is consistent.
proc cluster_size_consistent {cluster_size} {
    for {set j 0} {$j < $cluster_size} {incr j} {
        if {[CI $j cluster_known_nodes] ne $cluster_size} {
            return 0
        }
    }
    return 1
}

# Wait for cluster configuration to propagate and be consistent across nodes.
proc wait_for_cluster_propagation {} {
    wait_for_condition 1200 50 {
        [cluster_config_consistent] eq 1
    } else {
        for {set j 0} {$j < [llength $::servers]} {incr j} {
            puts "R $j cluster slots output: [R $j cluster slots]"
        }
        fail "cluster config did not reach a consistent state"
    }
}

# Check if the config epochs are consistent.
# All the nodes in the cluster should show the same config epoch for every node,
# and no two primaries should share one, to be considered as consistent.
proc cluster_config_epochs_consistent {} {
    for {set j 0} {$j < [llength $::servers]} {incr j} {
        set epochs {}
        set primary_epochs {}
        foreach n [get_cluster_nodes $j] {
            lappend epochs [list [dict get $n id] [dict get $n config_epoch]]
            if {[dict get $n slaveof] eq "-"} {
                lappend primary_epochs [dict get $n config_epoch]
            }
        }
        if {[llength [lsort -unique $primary_epochs]] != [llength $primary_epochs]} {
            return 0
        }

        set epochs [lsort $epochs]
        if {$j == 0} {
            set base_epochs $epochs
        } elseif {$epochs ne $base_epochs} {
            return 0
        }
    }

    return 1
}

# Wait for the config epochs to propagate and be consistent across nodes.
proc wait_for_config_epoch_propagation {} {
    wait_for_condition 1200 50 {
        [cluster_config_epochs_consistent] eq 1
    } else {
        for {set j 0} {$j < [llength $::servers]} {incr j} {
            puts "R $j cluster nodes output: [R $j cluster nodes]"
        }
        fail "cluster config epochs did not reach a consistent state"
    }
}

# Wait for cluster size to be consistent across nodes.
proc wait_for_cluster_size {cluster_size} {
    wait_for_condition 1000 50 {
        [cluster_size_consistent $cluster_size] eq 1
    } else {
        fail "cluster size did not reach a consistent size $cluster_size"
    }
}

# Check that cluster nodes agree about "state", or raise an error.
proc wait_for_cluster_state {state} {
    for {set j 0} {$j < [llength $::servers]} {incr j} {
        if {![process_is_alive [srv -$j pid]]} continue
        if {[process_is_paused [srv -$j pid]]} continue
        wait_for_condition 1000 50 {
            [CI $j cluster_state] eq $state
        } else {
            fail "Cluster node $j cluster_state:[CI $j cluster_state]"
        }
    }
}

# Default slot allocation for clusters, each master has a continuous block
# and approximately equal number of slots.
proc continuous_slot_allocation {masters replicas} {
    set avg [expr double(16384) / $masters]
    set slot_start 0
    for {set j 0} {$j < $masters} {incr j} {
        set slot_end [expr int(ceil(($j + 1) * $avg) - 1)]
        R $j cluster addslotsrange $slot_start $slot_end
        set slot_start [expr $slot_end + 1]
    }
}

# Assuming nodes are reset, this function performs slots allocation.
# Only the first 'masters' nodes are used.
proc cluster_allocate_slots {masters replicas} {
    set slot 16383
    while {$slot >= 0} {
        # Allocate successive slots to random nodes.
        set node [randomInt $masters]
        lappend slots_$node $slot
        incr slot -1
    }
    for {set j 0} {$j < $masters} {incr j} {
        R $j cluster addslots {*}[set slots_${j}]
    }
}

proc default_replica_allocation {masters replicas} {
    # Setup master/replica relationships
    set node_count [expr $masters + $replicas]
    for {set i 0} {$i < $masters} {incr i} {
        set nodeid [R $i CLUSTER MYID]
        for {set j [expr $i + $masters]} {$j < $node_count} {incr j $masters} {
            R $j CLUSTER REPLICATE $nodeid
        }
    }
}

# Add 'replicas' replicas to a cluster composed of 'masters' masters.
# It assumes that masters are allocated sequentially from instance ID 0
# to N-1.
proc cluster_allocate_replicas {masters replicas} {
    for {set j 0} {$j < $replicas} {incr j} {
        set master_id [expr {$j % $masters}]
        set replica_id [cluster_find_available_replica $masters]
        set master_myself [cluster_get_myself $master_id]
        R $replica_id cluster replicate [dict get $master_myself id]
    }
}

# Replica allocator that does not attach any replica to a primary. Pass it as
# the replica_allocator argument of start_cluster when a test needs the extra
# nodes to stay unassigned at setup time, e.g. to add them later as replicas
# with a particular replication configuration.
proc no_replica_allocation {primaries replicas} {}

# Returns 1 if node 0 knows node 'i' by its node id. This is the case once the
# handshake that CLUSTER MEET started has completed. Otherwise returns 0. If
# node 0 has no handshake in progress, it dropped the handshake with node 'i',
# so in that case send CLUSTER MEET for 'host' and 'port' to node 0 again.
proc cluster_meet_completed {i host port} {
    set id [R $i CLUSTER MYID]
    set handshake_in_progress 0
    foreach n [get_cluster_nodes 0] {
        if {[dict get $n id] eq $id} {
            return 1
        }
        if {[cluster_has_flag $n handshake]} {
            set handshake_in_progress 1
        }
    }
    if {!$handshake_in_progress} {
        R 0 CLUSTER MEET $host $port
    }
    return 0
}

# Setup method to be executed to configure the cluster before the
# tests run.
proc cluster_setup {masters replicas node_count slot_allocator replica_allocator options} {
    # Make it easier to understand how a particular server interacts
    # with other nodes when reading the server logs by assigning human
    # nodenames R0, R1, R2 etc.
    set cluster_setup_default_human_nodename 1
    # Disable it if the user has explicitly assigned nodenames
    if {[dict exists $options overrides cluster-announce-human-nodename]} {
        set cluster_setup_default_human_nodename 0
    }

    set config_epoch 1
    for {set i 0} {$i < $node_count} {incr i} {
        R $i CLUSTER SET-CONFIG-EPOCH $config_epoch
        incr config_epoch
        if {$cluster_setup_default_human_nodename} {
            R $i CONFIG SET cluster-announce-human-nodename "R$i"
        }
    }

    # Have all nodes meet
    if {$::tls} {
        set tls_cluster [lindex [R 0 CONFIG GET tls-cluster] 1]
    }
    if {$::tls && !$tls_cluster} {
        set meet_port pport
    } else {
        set meet_port port
    }
    for {set i 1} {$i < $node_count} {incr i} {
        R 0 CLUSTER MEET [srv -$i host] [srv -$i $meet_port]
    }

    $slot_allocator $masters $replicas

    # CLUSTER MEET only starts a handshake. Node 0 drops a handshake that does
    # not complete within the handshake timeout, for example when node 0 is
    # blocked for longer than that. No other node knows the dropped node, so
    # nothing meets it again. Send the MEET again until node 0 knows every node.
    for {set i 1} {$i < $node_count} {incr i} {
        wait_for_condition 1000 50 {
            [cluster_meet_completed $i [srv -$i host] [srv -$i $meet_port]]
        } else {
            fail "Node 0 did not complete the handshake with node $i: [R 0 CLUSTER NODES]"
        }
    }

    wait_for_cluster_propagation

    # Setup master/replica relationships
    $replica_allocator $masters $replicas

    # A helper debug log that can print the server id in the server logs.
    # This can help us locate the corresponding server in the log file.
    for {set i 0} {$i < $masters} {incr i} {
        R $i DEBUG LOG "========== I am primary $i =========="
    }
    for {set i $i} {$i < [expr $masters+$replicas]} {incr i} {
        R $i DEBUG LOG "========== I am replica $i =========="
    }

    wait_for_cluster_propagation
    wait_for_cluster_state "ok"
}

# Start a cluster with the given number of masters and replicas. Replicas
# will be allocated to masters by round robin.
proc start_cluster {masters replicas options code {slot_allocator continuous_slot_allocation} {replica_allocator default_replica_allocation}} {
    set node_count [expr $masters + $replicas]

    # Set the final code to be the tests + cluster setup
    set setup_code [list cluster_setup $masters $replicas $node_count $slot_allocator $replica_allocator $options]
    set teardown_code {}
    set code [list test_fixture "start_cluster" $setup_code $teardown_code $code]

    # Configure the starting of multiple servers. Set cluster node timeout
    # aggressively since many tests depend on ping/pong messages.

    set cluster_options [list overrides [list cluster-enabled yes cluster-ping-interval 100 cluster-node-timeout 3000 cluster-databases 16 cluster-slot-stats-enabled yes latency-monitor-threshold 1]]
    set options [concat $cluster_options $options]

    # Cluster mode only supports a single database, so before executing the tests
    # it needs to be configured correctly and needs to be reset after the tests.
    set old_singledb $::singledb
    set ::singledb 1
    start_multiple_servers $node_count $options $code
    set ::singledb $old_singledb
}

# Test node for flag.
proc cluster_has_flag {node flag} {
    expr {[lsearch -exact [dict get $node flags] $flag] != -1}
}

# Returns 1 only when every server instance in `srv_idxs` sees every
# node id in `node_ids` carrying `flag` in its CLUSTER NODES output.
proc cluster_all_see_flag {srv_idxs node_ids flag} {
    foreach idx $srv_idxs {
        foreach id $node_ids {
            set node [cluster_get_node_by_id $idx $id]
            if {![cluster_has_flag $node $flag]} {
                return 0
            }
        }
    }
    return 1
}

# Returns the parsed "myself" node entry as a dictionary.
proc cluster_get_myself id {
    set nodes [get_cluster_nodes $id]
    foreach n $nodes {
        if {[cluster_has_flag $n myself]} {return $n}
    }
    return {}
}

# Returns the parsed "myself's primary" CLUSTER NODES entry as a dictionary.
proc cluster_get_myself_primary id {
    set myself [cluster_get_myself $id]
    set replicaof [dict get $myself slaveof]
    set node [cluster_get_node_by_id $id $replicaof]
    return $node
}

# Get a specific node by ID by parsing the CLUSTER NODES output
# of the instance Number 'instance_id'
proc cluster_get_node_by_id {instance_id node_id} {
    set nodes [get_cluster_nodes $instance_id]
    foreach n $nodes {
        if {[dict get $n id] eq $node_id} {return $n}
    }
    return {}
}

# Returns a parsed CLUSTER NODES output as a list of dictionaries. Optional status field
# can be specified to only returns entries that match the provided status.
proc get_cluster_nodes {id {status "*"}} {
    set lines [split [R $id cluster nodes] "\r\n"]
    set nodes {}
    foreach l $lines {
        set l [string trim $l]
        if {$l eq {}} continue
        set args [split $l]
        set node [dict create \
            id [lindex $args 0] \
            addr [lindex $args 1] \
            flags [split [lindex $args 2] ,] \
            slaveof [lindex $args 3] \
            ping_sent [lindex $args 4] \
            pong_recv [lindex $args 5] \
            config_epoch [lindex $args 6] \
            linkstate [lindex $args 7] \
            slots [lrange $args 8 end] \
        ]
        if {[string match $status [lindex $args 7]]} {
            lappend nodes $node
        }
    }
    return $nodes
}

# Returns the parsed myself node entry as a dictionary.
proc get_myself id {
    set nodes [get_cluster_nodes $id]
    foreach n $nodes {
        if {[cluster_has_flag $n myself]} {return $n}
    }
    return {}
}

# Returns 1 if the instance 'instance_id' agrees that the node 'replica_id' is a
# replica and is a replica of the node 'primary_id'.
proc cluster_node_is_replica_of {instance_id replica_id primary_id} {
    set node [cluster_get_node_by_id $instance_id $replica_id]
    expr {[cluster_has_flag $node slave] && [dict get $node slaveof] eq $primary_id}
}

# Returns 1 if no node knows node_id, 0 if any node knows it.
proc node_is_forgotten {node_id} {
    for {set j 0} {$j < [llength $::servers]} {incr j} {
        set cluster_nodes [R $j CLUSTER NODES]
        if { [string match "*$node_id*" $cluster_nodes] } {
            return 0
        }
    }
    return 1
}

# Isolate a node from the cluster and give it a new nodeid
proc isolate_node {id} {
    set node_id [R $id CLUSTER MYID]
    R $id CLUSTER RESET HARD
    # Here we additionally test that CLUSTER FORGET propagates to all nodes.
    set other_id [expr $id == 0 ? 1 : 0]
    R $other_id CLUSTER FORGET $node_id
    wait_for_condition 50 100 {
        [node_is_forgotten $node_id]
    } else {
        fail "CLUSTER FORGET was not propagated to all nodes"
    }
}

# Check if cluster's view of hostnames is consistent
proc are_hostnames_propagated {match_string} {
    for {set j 0} {$j < [llength $::servers]} {incr j} {
        set cfg [R $j cluster slots]
        foreach node $cfg {
            for {set i 2} {$i < [llength $node]} {incr i} {
                if {! [string match $match_string [lindex [lindex [lindex $node $i] 3] 1]] } {
                    return 0
                }
            }
        }
    }
    return 1
}

# Check if cluster's announced IPs or ports are consistent and come from a predefined list
# Optionally, a list of clients can be supplied.
proc are_cluster_announced_values_propagated {type expected_values {clients {}}} {
    if {$type eq "ip"} {
        set value_index 0
    } elseif {$type eq "port"} {
        set value_index 1
    } else {
        fail "Unknown announced value type $type for node"
    }
    for {set j 0} {$j < [llength $::servers]} {incr j} {
        if {$clients eq {}} {
            set client [srv [expr -1*$j] "client"]
        } else {
            set client [lindex $clients $j]
        }
        set cfg [$client cluster slots]
        foreach node $cfg {
            for {set i 2} {$i < [llength $node]} {incr i} {
                if {[lsearch -exact $expected_values [lindex [lindex $node $i] $value_index]] < 0} {
                    return 0
                }
            }
        }
    }
    return 1
}

proc wait_node_marked_fail {ref_node_index instance_id_to_check} {
    wait_for_condition 1000 50 {
        [check_cluster_node_mark fail $ref_node_index $instance_id_to_check]
    } else {
        fail "Replica node never marked as FAIL ('fail')"
    }
}

proc wait_node_marked_pfail {ref_node_index instance_id_to_check} {
    wait_for_condition 1000 50 {
        [check_cluster_node_mark fail\? $ref_node_index $instance_id_to_check]
    } else {
        fail "Replica node never marked as PFAIL ('fail?')"
    }
}

proc check_cluster_node_mark {flag ref_node_index instance_id_to_check} {
    set nodes [get_cluster_nodes $ref_node_index]

    foreach n $nodes {
        if {[dict get $n id] eq $instance_id_to_check} {
            return [cluster_has_flag $n $flag]
        }
    }
    fail "Unable to find instance id in cluster nodes. ID: $instance_id_to_check"
}

proc get_slot_field {slot_output shard_id node_id attrib_id} {
    return [lindex [lindex [lindex $slot_output $shard_id] $node_id] $attrib_id]
}

proc get_open_slots {srv_idx} {
    set slots [dict get [cluster_get_myself $srv_idx] slots]
    if {[regexp {\[.*} $slots slots]} {
        set slots [regsub -all {[{}]} $slots ""]
        return $slots
    } else {
        return {}
    }
}

proc wait_for_slot_state {srv_idx pattern} {
    wait_for_condition 100 100 {
        [get_open_slots $srv_idx] eq $pattern
    } else {
        fail "incorrect slot state on R $srv_idx: expected $pattern; got [get_open_slots $srv_idx]"
    }
}

# Clear the slot states left behind by a failed SETSLOT that got NOREPLICAS.
# The primary propagates SETSLOT to its replicas before executing it. When
# the primary then times out, the replicas keep the MIGRATING or IMPORTING
# state for the slot and the primary never executes it. So each replica that
# shows a migrating or importing entry gets CLUSTER SETSLOT <slot> STABLE on
# its primary.
proc clear_stale_migrating_slots {} {
    set ids {}
    for {set j 0} {$j < [llength $::servers]} {incr j} {
        lappend ids [R $j cluster myid]
    }
    for {set j 0} {$j < [llength $::servers]} {incr j} {
        foreach line [split [R $j cluster nodes] "\r\n"] {
            if {![string match "*myself*" $line]} continue
            set master_id [lindex $line 3]
            set src $j
            if {$master_id ne "-"} { set src [lsearch -exact $ids $master_id] }
            foreach {match slot target} [regexp -all -inline {\[(\d+)(?:->-|-<-)([0-9a-f]+)\]} $line] {
                # STABLE also waits for the replicas' acks, so a replica that
                # stalls again makes it fail with NOREPLICAS. Retry that case.
                for {set try 1} {1} {incr try} {
                    if {![catch {R $src cluster setslot $slot stable} err]} break
                    if {$try >= 5 || ![string match "*NOREPLICAS*" $err]} {
                        fail "CLUSTER SETSLOT $slot STABLE on R $src failed: $err"
                    }
                    after 1000
                }
            }
        }
    }
}

# Run "valkey-cli --cluster rebalance" with the given options. Each CLUSTER
# SETSLOT on a primary blocks until its replicas ack it, for at most
# CLUSTER_OPERATION_TIMEOUT (2 s), and then fails with NOREPLICAS. valkey-cli
# aborts the whole rebalance on that first error, so a single replica that
# stalls for a few seconds on a loaded runner fails the test. On NOREPLICAS,
# wait for the cluster to settle, close the slot the failed move left open
# (valkey-cli fix, then clear_stale_migrating_slots), and rebalance again.
proc rebalance_retry_on_noreplicas {args} {
    set cli_tls [valkeycli_tls_config "./tests"]
    for {set attempt 1} {1} {incr attempt} {
        set rc [catch {exec $::VALKEY_CLI_BIN --cluster rebalance \
            127.0.0.1:[srv 0 port] {*}$cli_tls {*}$args 2>@1} output]
        puts $output
        if {!$rc} return
        if {$attempt >= 3 || ![string match "*NOREPLICAS*" $output]} {
            fail "valkey-cli --cluster rebalance failed: $output"
        }
        wait_for_cluster_propagation
        wait_for_cluster_state "ok"
        # fix fails when the only leftover state is IMPORTING on the target's
        # replicas, which it cannot repair. clear_stale_migrating_slots covers
        # that case, so the fix exit status is not checked.
        catch {exec $::VALKEY_CLI_BIN --cluster fix --cluster-yes \
            127.0.0.1:[srv 0 port] {*}$cli_tls >@ stdout}
        clear_stale_migrating_slots
        wait_for_cluster_propagation
    }
}

# Return the content of every incr AOF file of cluster node $n.
proc read_incr_aofs {n} {
    set dir [lindex [R $n config get dir] 1]
    set aofdir [lindex [R $n config get appenddirname] 1]
    set content ""
    foreach f [lsort -dictionary [glob -nocomplain [file join $dir $aofdir *.incr.aof]]] {
        append content [read_binary_file $f]
    }
    return $content
}
