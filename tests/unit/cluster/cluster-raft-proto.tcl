# Test the raft cluster bus protocol by simulating cluster nodes from Tcl.
# A single valkey-server is started and we connect to its cluster bus port,
# speaking the raft wire protocol directly.

source tests/support/cluster_raft.tcl

# Build a raft wire message: "RAFT" + 4-byte big-endian length + payload.
proc raft_msg {payload} {
    set len [expr {8 + [string length $payload]}]
    set hdr "RAFT"
    append hdr [binary format I $len]
    append hdr $payload
    return $hdr
}

# Connect to a node's cluster bus port and return the socket.
proc raft_connect {host port} {
    set fd [socket $host $port]
    fconfigure $fd -translation binary -buffering full
    return $fd
}

# Send a raft message on a cluster bus connection.
proc raft_send {fd payload} {
    puts -nonewline $fd [raft_msg $payload]
    flush $fd
}

# Read a raft message from a cluster bus connection. Returns the payload.
proc raft_recv {fd {timeout 5000}} {
    fconfigure $fd -blocking 0
    set deadline [expr {[clock milliseconds] + $timeout}]
    set hdr ""
    while {[string length $hdr] < 8} {
        append hdr [read $fd [expr {8 - [string length $hdr]}]]
        if {[string length $hdr] < 8} {
            if {[clock milliseconds] > $deadline} {
                error "timeout reading raft header"
            }
            after 10
        }
    }
    if {[string range $hdr 0 3] ne "RAFT"} {
        error "bad raft header: [string range $hdr 0 3]"
    }
    binary scan [string range $hdr 4 7] I totlen
    set paylen [expr {$totlen - 8}]
    set payload ""
    while {[string length $payload] < $paylen} {
        append payload [read $fd [expr {$paylen - [string length $payload]}]]
        if {[string length $payload] < $paylen} {
            if {[clock milliseconds] > $deadline} {
                error "timeout reading raft payload (got [string length $payload]/$paylen)"
            }
            after 10
        }
    }
    return $payload
}

# Read messages until one matches the pattern and return it.
proc raft_recv_until {fd pattern {timeout 5000}} {
    set deadline [expr {[clock milliseconds] + $timeout}]
    while {1} {
        set msg [raft_recv $fd [expr {max(1, $deadline - [clock milliseconds])}]]
        if {[string match $pattern $msg]} {return $msg}
    }
}

tags {tls:skip external:skip cluster singledb} {

# Use this worker's bus ports so other workers cannot reuse the address after close.
# Sets port_var and returns the listener for raft_accept.
proc raft_listen {port_var {port 0}} {
    upvar $port_var listen_port
    set key [incr ::_raft_listen_seq]
    for {set attempt 1} {1} {incr attempt} {
        set listen_port [expr {$port ? $port : 10000 + [find_available_port $::baseport $::portcount]}]
        if {![catch {socket -server [list _raft_on_accept $key] -myaddr 127.0.0.1 $listen_port} listen_fd opts]} break
        if {$port || $attempt >= $::portcount || [lindex [dict get $opts -errorcode] 1] ne "EADDRINUSE"} {
            return -options $opts $listen_fd
        }
    }
    set ::_raft_accepted($key) ""
    set ::_raft_listen_key($listen_fd) $key
    return $listen_fd
}

proc _raft_on_accept {key fd addr port} {
    fconfigure $fd -translation binary -buffering full
    set ::_raft_accepted($key) $fd
}

# Wait for a connection on a listener from raft_listen and close the listener.
# Returns the accepted client fd.
proc raft_accept {listen_fd {timeout 5000}} {
    set key $::_raft_listen_key($listen_fd)
    if {$::_raft_accepted($key) eq ""} {
        set accept_after [after $timeout [list set ::_raft_accepted($key) timeout]]
        vwait ::_raft_accepted($key)
        after cancel $accept_after
    }
    close $listen_fd
    set fd $::_raft_accepted($key)
    unset ::_raft_accepted($key) ::_raft_listen_key($listen_fd)
    if {$fd eq "timeout"} {
        error "timeout waiting for connection"
    }
    return $fd
}

# Listen on a free port, run optional setup code, accept one connection, close
# the listener. Returns the accepted client fd. Sets the listen port in the
# upvar port_var before running the setup code.
proc raft_listen_and_accept {port_var {timeout 5000} {before_accept {}}} {
    upvar $port_var listen_port
    set listen_fd [raft_listen listen_port]
    if {$before_accept ne {}} {
        uplevel 1 $before_accept
    }
    return [raft_accept $listen_fd $timeout]
}

# Connect a fake node to a cluster bus port and complete HELLO handshake.
# The fake node is in the cluster with the given cluster ID. Returns the
# connected fd.
proc raft_connect_fake_node {host cport fake_id fake_addr cluster_id} {
    set fd [raft_connect $host $cport]
    raft_send $fd "HELLO $fake_id $fake_addr $cluster_id"
    set reply [raft_recv $fd]
    assert_match "HI *" $reply
    return $fd
}

# Parse an AE message and reply with AE_ACK.
# last_index defaults to the AE's prev-log-idx plus its entry count; pass
# it explicitly to simulate a lagging follower.
proc raft_reply_ae_ack {fd ae_msg repl_offset {last_index ""}} {
    set lines [split $ae_msg "\n"]
    set fields [split [lindex $lines 0] " "]
    # AE <leader-id> <term> <prev-log-idx> <prev-log-term> <commit> <round> <count>
    set term [lindex $fields 2]
    set prev_idx [lindex $fields 3]
    set count [lindex $fields 7]
    if {$last_index eq ""} {
        set last_index [expr {$prev_idx + $count}]
    }
    raft_send $fd "AE_ACK $term 1 $last_index [lindex $fields 6] $repl_offset"
    return $last_index
}

test "Raft proto: connect to cluster bus and exchange HELLO" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft}} {
        set port [srv 0 port]
        set cport [expr {$port + 10000}]
        set node_id [R 0 CLUSTER MYID]

        # Generate a fake node ID for our simulated node.
        set fake_id [string repeat "a" 40]
        set fake_addr "127.0.0.1:9999@19999,,tls-port=0,shard-id=[string repeat b 40]"

        # Connect to the cluster bus.
        set fd [raft_connect 127.0.0.1 $cport]

        # Send HELLO.
        set cid [CI 0 cluster_raft_cluster_id]
        raft_send $fd "HELLO $fake_id $fake_addr $cid"

        # Expect HI back (response to our HELLO).
        set reply [raft_recv $fd]
        assert_match "HI *" $reply

        close $fd
    }
}

test "Raft proto: reject a HELLO address with an overlong IP" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft}} {
        set cport [expr {[srv 0 port] + 10000}]
        set fake_id [string repeat "a" 40]
        set fake_addr "127.0.0.1:9999@19999,good.host,shard-id=[string repeat b 40],voter=yes"
        set cid [CI 0 cluster_raft_cluster_id]
        set fd [raft_connect_fake_node 127.0.0.1 $cport $fake_id $fake_addr $cid]
        test_defer [list close $fd]
        set original_addr [dict get [cluster_get_node_by_id 0 $fake_id] addr]
        set bad_shard [string repeat c 40]

        foreach {iplen expected} {46 1 200 2} {
            set long_ip [string repeat "1" $iplen]
            raft_send $fd "HELLO $fake_id $long_ip:9999@19999,evil.host,shard-id=$bad_shard,voter=no $cid"
            wait_for_condition 50 100 {
                [count_log_message 0 "Bad address in HELLO"] == $expected
            } else {
                fail "The overlong HELLO address was not rejected"
            }
            assert_equal $original_addr [dict get [cluster_get_node_by_id 0 $fake_id] addr]
        }
        assert_equal PONG [R 0 PING]
    }
}

test "Raft proto: no outbound link to a node only known from its HELLO" {
    # A node that's not in the log and that we didn't MEET, e.g. a forgotten
    # node that reconnects before it resets, is only known from its HELLO. If
    # we connected back to it, it would learn us from our HELLO in the same
    # way, and the two would keep each other's leftover nodes alive.
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set listen [raft_listen fake_cport]
        set fake_id [string repeat "a" 40]
        set fake_addr "127.0.0.1:[expr {$fake_cport - 10000}]@$fake_cport,,tls-port=0"
        set cid [CI 0 cluster_raft_cluster_id]
        set fd [raft_connect_fake_node 127.0.0.1 $cport $fake_id $fake_addr $cid]
        assert_equal 2 [CI 0 cluster_known_nodes]

        # The node doesn't connect to the fake node.
        assert_error "*timeout*" {raft_accept $listen 1000}

        # Once the fake node disconnects, it's forgotten.
        close $fd
        wait_for_condition 50 100 {
            [CI 0 cluster_known_nodes] == 1
        } else {
            fail "The node didn't drop the fake node"
        }
    }
}

test "Raft proto: CLUSTER FORGET of a JOINING node is an error" {
    # A node only known from its HELLO isn't a member yet. Its NODE_JOIN may
    # be in flight, so it could still join after we answer.
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set fake_id [string repeat "a" 40]
        set cid [CI 0 cluster_raft_cluster_id]
        set fd [raft_connect_fake_node 127.0.0.1 $cport $fake_id "127.0.0.1:9994@19994,,tls-port=0" $cid]
        assert_error "*not a cluster member yet*" {R 0 CLUSTER FORGET $fake_id}
        close $fd
    }
}

test "Raft proto: reconnect to a node until it answers our MEET" {
    # A joiner defers our MEET and answers later on the link from us. If that
    # link drops after the HI, we must reconnect, or the MEET never returns.
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set listen [raft_listen fake_cport]
        set fake_port [expr {$fake_cport - 10000}]
        assert {$fake_port >= $::baseport && $fake_port < $::baseport + $::portcount}
        set fake_id [string repeat "a" 40]
        set fake_addr "127.0.0.1:$fake_port@$fake_cport,,tls-port=0,shard-id=[string repeat b 40]"
        set meet [valkey_deferring_client]
        $meet CLUSTER MEET 127.0.0.1 $fake_port

        set fd [raft_accept $listen]
        assert_match "HELLO *" [raft_recv $fd]
        assert_match "MEET *" [raft_recv $fd]
        set listen [raft_listen port $fake_cport]
        set cid [CI 0 cluster_raft_cluster_id]
        raft_send $fd "HI $fake_id $fake_addr $cid"
        wait_for_condition 50 100 {
            [cluster_get_node_by_id 0 $fake_id] ne {}
        } else {
            fail "The node didn't complete the handshake"
        }
        # Even late in the 6s joiner wait, an unanswered MEET must reconnect.
        after 4500
        close $fd

        # The node reconnects and sends the MEET again, since the answer may
        # have been lost. The MEET returns once it's answered.
        set fd [raft_accept $listen]
        assert_match "HELLO *" [raft_recv $fd]
        assert_equal "MEET fresh" [raft_recv $fd]
        raft_send $fd "ADD_ME"
        assert_equal OK [$meet read]
        $meet close
        close $fd
    }
}

test "Raft proto: a MEET from a node completes our CLUSTER MEET before its HI" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set listen [raft_listen l_cport]
        set peer_id [string repeat "b" 40]
        set peer_addr "127.0.0.1:[expr {$l_cport - 10000}]@$l_cport,,tls-port=0,shard-id=[string repeat 2 40]"

        # The peer doesn't answer our HELLO yet, so we don't know who it is.
        set meet [valkey_deferring_client]
        $meet CLUSTER MEET 127.0.0.1 [expr {$l_cport - 10000}] $l_cport
        set out [raft_accept $listen]
        assert_match "HELLO *" [raft_recv $out]
        wait_for_blocked_clients_count 1

        # It MEETs us first. We step down, so our own MEET is done too.
        set in [raft_connect_fake_node 127.0.0.1 $cport $peer_id $peer_addr 00000000000000bb]
        raft_send $in "MEET fresh"
        assert_equal "ADD_ME" [raft_recv $in]
        wait_for_blocked_clients_count 0 20 100
        assert_equal OK [$meet read]

        $meet close
        close $in
        close $out
    }
}

test "Raft proto: a new MEET to a node with an old unanswered MEET is kept until answered" {
    # The handshake of the second MEET merges into the node left by the first
    # one. That node must not be reaped for being older than an unanswered
    # MEET may be, counting from the first MEET.
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set fake_id [string repeat "a" 40]
        set listen [raft_listen fake_cport]
        set fake_addr "127.0.0.1:[expr {$fake_cport - 10000}]@$fake_cport,,tls-port=0,shard-id=[string repeat b 40]"
        set meet1 [valkey_deferring_client]
        $meet1 CLUSTER MEET 127.0.0.1 [expr {$fake_cport - 10000}]
        set fd1 [raft_accept $listen]
        assert_match "HELLO *" [raft_recv $fd1]
        assert_match "MEET *" [raft_recv $fd1]
        set cid [CI 0 cluster_raft_cluster_id]
        raft_send $fd1 "HI $fake_id $fake_addr $cid"

        # Leave the first MEET unanswered past the 6s joiner timeout.
        after 6500

        set listen [raft_listen port $fake_cport]
        set meet2 [valkey_deferring_client]
        $meet2 CLUSTER MEET 127.0.0.1 [expr {$fake_cport - 10000}]
        set fd2 [raft_accept $listen]
        assert_match "HELLO *" [raft_recv $fd2]
        assert_match "MEET *" [raft_recv $fd2]
        set listen [raft_listen port $fake_cport]
        raft_send $fd2 "HI $fake_id $fake_addr $cid"
        # The merge drops the link of the first MEET.
        fconfigure $fd1 -blocking 0
        wait_for_condition 50 100 {
            [read $fd1] eq "" && [eof $fd1]
        } else {
            fail "The handshake didn't merge into the known node"
        }
        close $fd2

        # The node reconnects, and the MEET returns once it's answered.
        set fd3 [raft_accept $listen]
        assert_match "HELLO *" [raft_recv $fd3]
        raft_send $fd3 "ADD_ME"
        assert_equal OK [$meet2 read]
        foreach c [list $meet1 $meet2] { $c close }
        foreach f [list $fd1 $fd3] { close $f }
    }
}

test "Raft proto: singleton steps down on MEET from singleton" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft}} {
        set port [srv 0 port]
        set cport [expr {$port + 10000}]

        # Singleton is its own leader.
        assert_equal [R 0 CLUSTER MYID] [CI 0 cluster_raft_leader]

        # Send HELLO + MEET(fresh) from a fake singleton.
        set fake_id [string repeat "c" 40]
        set fake_addr "127.0.0.1:9998@19998,,tls-port=0,shard-id=[string repeat d 40]"
        set cid [CI 0 cluster_raft_cluster_id]
        set fd [raft_connect 127.0.0.1 $cport]
        raft_send $fd "HELLO $fake_id $fake_addr 0123456789abcdef"
        raft_send $fd "MEET fresh"
        set reply [raft_recv $fd]
        assert_match "HI *" $reply
        set reply [raft_recv $fd]
        assert_match "ADD_ME" $reply

        # After step-down, leader should be empty (unknown). We keep our
        # cluster ID until the cluster that adds us gives us its own.
        assert_equal "" [CI 0 cluster_raft_leader]
        assert_equal "joiner" [CI 0 cluster_raft_role]
        assert_equal $cid [CI 0 cluster_raft_cluster_id]

        close $fd
    }
}

test "Raft proto: singleton steps down on MEET from cluster" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft}} {
        set port [srv 0 port]
        set cport [expr {$port + 10000}]

        # Singleton is its own leader.
        assert_equal [R 0 CLUSTER MYID] [CI 0 cluster_raft_leader]

        # Simulate a cluster member connecting and sending HELLO + MEET(cluster).
        set fake_id [string repeat "e" 40]
        set fake_addr "127.0.0.1:9997@19997,,tls-port=0,shard-id=[string repeat f 40]"
        set fd [raft_connect 127.0.0.1 $cport]
        set cid [CI 0 cluster_raft_cluster_id]
        raft_send $fd "HELLO $fake_id $fake_addr $cid"
        raft_send $fd "MEET cluster"
        set reply [raft_recv $fd]
        assert_match "HI *" $reply
        set reply [raft_recv $fd]
        assert_match "ADD_ME" $reply

        # After step-down, leader should be empty (unknown).
        assert_equal "" [CI 0 cluster_raft_leader]
        assert_equal "joiner" [CI 0 cluster_raft_role]

        close $fd
    }
}

test "Raft proto: joiner reverts to leader after timeout" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 500}} {
        set port [srv 0 port]
        set cport [expr {$port + 10000}]

        set fake_id [string repeat "f" 40]
        set fake_addr "127.0.0.1:9996@19996,,tls-port=0,shard-id=[string repeat a 40]"
        set fd [raft_connect 127.0.0.1 $cport]
        set cid [CI 0 cluster_raft_cluster_id]
        raft_send $fd "HELLO $fake_id $fake_addr $cid"
        set start [clock milliseconds]
        raft_send $fd "MEET fresh"
        raft_recv $fd; raft_recv $fd
        assert_equal "joiner" [CI 0 cluster_raft_role]
        close $fd

        # The 1000ms floor makes the joiner timeout 6s even with C = 500ms.
        set cid [CI 0 cluster_raft_cluster_id]
        wait_for_condition 100 100 {
            [CI 0 cluster_raft_role] eq "leader"
        } else {
            fail "Joiner did not revert to leader"
        }
        assert_morethan_equal [expr {[clock milliseconds] - $start}] 6000

        # The cluster ID is kept, so that a late NODE_JOIN can still add us.
        assert_equal $cid [CI 0 cluster_raft_cluster_id]
    }
}

test "Raft proto: learner join, voter promotion, demotion, and forget" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set self_id [R 0 CLUSTER MYID]
        set self_shard [string repeat "1" 40]
        set self_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=$self_shard"
        set leader_id [string repeat "2" 40]
        set leader_addr "127.0.0.1:9997@19997,,tls-port=0,shard-id=[string repeat 3 40]"
        set learner_id [string repeat "4" 40]
        set learner_shard [string repeat "5" 40]
        set learner_addr "127.0.0.1:9996@19996,,tls-port=0,shard-id=$learner_shard"

        set fd [raft_connect 127.0.0.1 $cport]
        set cid [CI 0 cluster_raft_cluster_id]
        raft_send $fd "HELLO $leader_id $leader_addr $cid"
        set reply [raft_recv $fd]
        assert_match "HI *" $reply

        set ae "AE $leader_id 1 0 0 2 0 2\n"
        append ae "1 NODE_JOIN $self_id $self_addr voter\n"
        append ae "1 NODE_JOIN $learner_id $learner_addr learner"
        raft_send $fd $ae
        set reply [raft_recv $fd]
        assert_match "AE_ACK 1 1 2 *" $reply
        assert_equal 1 [CI 0 cluster_size]
        assert {[cluster_has_flag [cluster_get_node_by_id 0 $learner_id] learner]}
        R 0 CLUSTER SAVECONFIG
        set nodes_conf "[lindex [R 0 CONFIG GET dir] 1]/nodes.conf"
        set fp [open $nodes_conf r]
        set nodes_conf_text [read $fp]
        close $fp
        assert_match "*$learner_id *learner*" $nodes_conf_text

        set ae "AE $leader_id 1 2 1 3 0 1\n"
        append ae "1 ADD_VOTER $learner_id"
        raft_send $fd $ae
        set reply [raft_recv $fd]
        assert_match "AE_ACK 1 1 3 *" $reply
        assert_equal 2 [CI 0 cluster_size]
        assert {![cluster_has_flag [cluster_get_node_by_id 0 $learner_id] learner]}

        set ae "AE $leader_id 1 3 1 4 0 1\n"
        append ae "1 DEL_VOTER $learner_id"
        raft_send $fd $ae
        set reply [raft_recv $fd]
        assert_match "AE_ACK 1 1 4 *" $reply
        assert_equal 1 [CI 0 cluster_size]
        assert {[cluster_has_flag [cluster_get_node_by_id 0 $learner_id] learner]}

        set ae "AE $leader_id 1 4 1 5 0 1\n"
        append ae "1 NODE_FORGET $learner_id 0"
        raft_send $fd $ae
        set reply [raft_recv $fd]
        assert_match "AE_ACK 1 1 5 *" $reply
        assert_equal 1 [CI 0 cluster_size]
        assert_equal {} [cluster_get_node_by_id 0 $learner_id]

        close $fd
    }
}


test "Raft proto: DEL_VOTER applies when the node it removes is the leader" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set self_id [R 0 CLUSTER MYID]
        set self_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat 1 40]"
        set leader_id [string repeat "2" 40]
        set leader_addr "127.0.0.1:9997@19997,,tls-port=0,shard-id=[string repeat 3 40]"
        set removed_id [string repeat "4" 40]
        set removed_addr "127.0.0.1:9996@19996,,tls-port=0,shard-id=[string repeat 5 40]"

        set cid [CI 0 cluster_raft_cluster_id]
        set fd [raft_connect_fake_node 127.0.0.1 $cport $leader_id $leader_addr $cid]
        set ae "AE $leader_id 1 0 0 3 0 4\n"
        append ae "1 NODE_JOIN $self_id $self_addr voter\n"
        append ae "1 NODE_JOIN $leader_id $leader_addr voter\n"
        append ae "1 NODE_JOIN $removed_id $removed_addr voter\n"
        append ae "1 DEL_VOTER $removed_id"
        raft_send $fd $ae
        assert_match "AE_ACK 1 1 4 *" [raft_recv $fd]
        assert_equal 3 [CI 0 cluster_size]

        # The removed node is elected and commits DEL_VOTER with its no-op.
        set fd_removed [raft_connect_fake_node 127.0.0.1 $cport $removed_id $removed_addr $cid]
        raft_send $fd_removed "AE $removed_id 2 4 1 5 0 1\n2 NOOP "
        assert_match "AE_ACK 2 1 5 *" [raft_recv $fd_removed]
        assert_equal 2 [CI 0 cluster_size]

        close $fd_removed
        close $fd
    }
}

test "Raft proto: a leader that applies DEL_VOTER for itself steps down" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 500}} {
        set cport [expr {[srv 0 port] + 10000}]
        set self_id [R 0 CLUSTER MYID]
        set self_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat 1 40]"
        set fake_id [string repeat "2" 40]

        # Listen for the link the server campaigns on.
        set fake_cport 0
        set fd [raft_listen_and_accept fake_cport 5000 {
            set fake_addr "127.0.0.1:[expr {$fake_cport - 10000}]@${fake_cport},,tls-port=0,shard-id=[string repeat 3 40]"
            set cid [CI 0 cluster_raft_cluster_id]
            set leader_fd [raft_connect_fake_node 127.0.0.1 $cport $fake_id $fake_addr $cid]
            set ae "AE $fake_id 2 0 0 2 0 3\n"
            append ae "2 NODE_JOIN $self_id $self_addr voter\n"
            append ae "2 NODE_JOIN $fake_id $fake_addr voter\n"
            append ae "2 DEL_VOTER $self_id"
            raft_send $leader_fd $ae
            assert_match "AE_ACK 2 1 3 *" [raft_recv $leader_fd]
        }]
        assert_match "HELLO *" [raft_recv $fd]
        raft_send $fd "HI $fake_id $fake_addr $cid"

        # Elect the server, then commit DEL_VOTER by acking its no-op.
        raft_recv_until $fd "PRE_VOTE_REQ $self_id 3 3 2"
        raft_send $fd "PRE_VOTE 3 1"
        raft_recv_until $fd "VOTE_REQ $self_id 3 3 2"
        raft_send $fd "VOTE 3 1"
        raft_recv_until $fd "AE $self_id 3 3 2 * 1\n3 NOOP*"
        raft_send $fd "AE_ACK 3 1 4 0 0"
        raft_recv_until $fd "AE $self_id 3 4 3 4 * 0"
        assert_equal "learner" [CI 0 cluster_raft_role]
        assert_equal 1 [CI 0 cluster_size]

        # Entering a minority partition may have closed the old leader's link.
        close $leader_fd
        set leader_fd [raft_connect_fake_node 127.0.0.1 $cport $fake_id $fake_addr $cid]

        # Without that commit, we still need its vote, but only once per term.
        raft_send $leader_fd "VOTE_REQ $fake_id 3 4 3"
        assert_equal "VOTE 3 0" [raft_recv_until $leader_fd "VOTE *"]
        raft_send $leader_fd "PRE_VOTE_REQ $fake_id 4 4 3"
        assert_equal "PRE_VOTE 4 1" [raft_recv_until $leader_fd "PRE_VOTE *"]
        raft_send $leader_fd "VOTE_REQ $fake_id 4 4 3"
        assert_equal "VOTE 4 1" [raft_recv_until $leader_fd "VOTE *"]

        close $fd
        close $leader_fd
    }
}

test "Raft proto: PRE_VOTE denied while leader lease is active" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set fake_id [string repeat "d" 40]
        set fake_addr "127.0.0.1:9995@19995,,tls-port=0,shard-id=[string repeat e 40]"

        set fd [raft_connect 127.0.0.1 $cport]
        set cid [CI 0 cluster_raft_cluster_id]
        raft_send $fd "HELLO $fake_id $fake_addr $cid"
        set reply [raft_recv $fd]
        assert_match "HI *" $reply

        set term [CI 0 cluster_raft_current_term]
        set next_term [expr {$term + 1}]
        raft_send $fd "PRE_VOTE_REQ $fake_id $next_term 0 0"
        set reply [raft_recv $fd]
        assert_match "PRE_VOTE $term 0" $reply
        assert_equal $term [CI 0 cluster_raft_current_term]

        close $fd
    }
}

test "Raft proto: PRE_VOTE lease expires at the minimum election timeout" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set node_id [R 0 CLUSTER MYID]
        set leader_id [string repeat "d" 40]
        set leader_addr "127.0.0.1:9995@19995,,tls-port=0,shard-id=[string repeat e 40]"

        # Connect as a fake peer and form a 2-node cluster via MEET.
        set fd1 [raft_connect 127.0.0.1 $cport]
        set cid [CI 0 cluster_raft_cluster_id]
        raft_send $fd1 "HELLO $leader_id $leader_addr $cid"
        set reply [raft_recv $fd1]
        assert_match "HI *" $reply

        # The real node is a singleton leader. MEET "cluster" makes it
        # step down to joiner and reply ADD_ME.
        raft_send $fd1 "MEET cluster"
        set reply [raft_recv $fd1]
        assert_match "ADD_ME*" $reply

        # Send AE with NODE_JOIN entries for both nodes to form the cluster.
        set node_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat a 40]"
        set term 1
        raft_send $fd1 "AE $leader_id $term 0 0 2 0 2\n1 NODE_JOIN $leader_id $leader_addr voter\n1 NODE_JOIN $node_id $node_addr voter"
        set reply [raft_recv $fd1]
        assert_match "AE_ACK *" $reply
        assert_equal "follower" [CI 0 cluster_raft_role]
        assert_equal $leader_id [CI 0 cluster_raft_leader]

        # The same up-to-date candidate is denied while the lease is active.
        set prevote_term [expr {$term + 1}]
        set request "PRE_VOTE_REQ $leader_id $prevote_term 2 1"
        raft_send $fd1 $request
        assert_match "PRE_VOTE $term 0" [raft_recv $fd1]

        # The lease expires after 500ms, even if the election timeout is longer.
        after 600
        raft_send $fd1 $request
        set reply [raft_recv $fd1]
        assert_match "PRE_VOTE $prevote_term 1" $reply

        close $fd1
    }
}

test "Raft proto: PRE_VOTE lease only counts contact with the leader" {
    # The lease must not restart with our own election timer, which happens
    # on startup and when a pre-vote round times out. Otherwise two followers
    # can deny each other's pre-votes for a long time after the leader fails.
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set node_id [R 0 CLUSTER MYID]
        set leader_id [string repeat "d" 40]
        set leader_addr "127.0.0.1:9995@19995,,tls-port=0,shard-id=[string repeat e 40]"

        # Form a 2-node cluster with a fake leader, as above.
        set cid [CI 0 cluster_raft_cluster_id]
        set fd [raft_connect_fake_node 127.0.0.1 $cport $leader_id $leader_addr $cid]
        raft_send $fd "MEET cluster"
        assert_match "ADD_ME*" [raft_recv $fd]
        set node_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat a 40]"
        raft_send $fd "AE $leader_id 1 0 0 2 0 2\n1 NODE_JOIN $leader_id $leader_addr voter\n1 NODE_JOIN $node_id $node_addr voter"
        assert_match "AE_ACK *" [raft_recv $fd]
        close $fd

        # After a restart, the persisted leader has no lease.
        restart_server 0 true false
        assert_equal $leader_id [CI 0 cluster_raft_leader]
        set fd [raft_connect_fake_node 127.0.0.1 $cport $leader_id $leader_addr $cid]
        raft_send $fd "PRE_VOTE_REQ $leader_id 2 2 1"
        assert_match "PRE_VOTE 2 1" [raft_recv $fd]

        # Nor right after our own pre-vote round times out.
        wait_for_condition 500 10 {
            [CI 0 cluster_raft_role] eq "pre-candidate"
        } else {
            fail "no pre-vote"
        }
        wait_for_condition 500 10 {
            [CI 0 cluster_raft_role] eq "follower"
        } else {
            fail "pre-vote round did not time out"
        }
        raft_send $fd "PRE_VOTE_REQ $leader_id 2 2 1"
        assert_match "PRE_VOTE 2 1" [raft_recv $fd]
        close $fd
    }
}

test "Raft proto: INSTALL_SNAPSHOT validation and node removal" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set node_id [R 0 CLUSTER MYID]
        set leader_id [string repeat "d" 40]
        set migration_listener [raft_listen migration_port]
        set leader_addr "127.0.0.1:$migration_port@19995,,tls-port=0,shard-id=[string repeat e 40]"
        set node_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat a 40]"
        set c_id [string repeat "c" 40]
        set c_addr "127.0.0.1:9994@19994,,tls-port=0,shard-id=[string repeat f 40]"

        # Join the fake leader's cluster as a follower, together with a fake
        # node C. Say HELLO again once the node knows the leader and C, so
        # that their links are associated with them.
        set cid [CI 0 cluster_raft_cluster_id]
        set fd [raft_connect_fake_node 127.0.0.1 $cport $leader_id $leader_addr $cid]
        raft_send $fd "MEET cluster"
        assert_match "ADD_ME*" [raft_recv $fd]
        raft_send $fd "AE $leader_id 1 0 0 3 0 3\n1 NODE_JOIN $leader_id $leader_addr voter\n1 NODE_JOIN $node_id $node_addr voter\n1 NODE_JOIN $c_id $c_addr voter"
        assert_match "AE_ACK 1 1 *" [raft_recv $fd]
        assert_equal 3 [CI 0 cluster_raft_last_applied]
        raft_send $fd "HELLO $leader_id $leader_addr $cid"
        assert_match "HI *" [raft_recv $fd]
        set fd_c [raft_connect_fake_node 127.0.0.1 $cport $c_id $c_addr $cid]

        # A snapshot with an unknown node flag is rejected with a failed
        # AE_ACK, and the node keeps its state.
        set snapshot "INSTALL_SNAPSHOT $leader_id 1 10 1"
        append snapshot "\n$leader_id $leader_addr master - 0 0 1 connected 0-16383"
        append snapshot "\n$node_id $node_addr master,bogus - 0 0 1 connected"
        raft_send $fd $snapshot
        assert_match "AE_ACK 1 0 *" [raft_recv $fd]
        assert_equal 3 [CI 0 cluster_raft_last_applied]
        assert_equal 0 [CI 0 cluster_slots_assigned]
        assert_equal 1 [count_log_message 0 "Rejecting INSTALL_SNAPSHOT"]

        # So are snapshots with a duplicate node or a myself flag.
        set snapshot "INSTALL_SNAPSHOT $leader_id 1 10 1"
        append snapshot "\n$leader_id $leader_addr master - 0 0 1 connected 0-16383"
        append snapshot "\n$node_id $node_addr master - 0 0 1 connected"
        foreach bad [list "\n$node_id $node_addr master - 0 0 1 connected" \
                          "\n$c_id $c_addr myself,master - 0 0 1 connected"] {
            raft_send $fd "$snapshot$bad"
            while {![string match "AE_ACK *" [set reply [raft_recv $fd]]]} {}
            assert_match "AE_ACK 1 0 *" $reply
        }
        assert_equal 3 [CI 0 cluster_raft_last_applied]
        assert_equal 3 [count_log_message 0 "Rejecting INSTALL_SNAPSHOT"]

        # So is a snapshot whose term is 0 or newer than the message's term.
        foreach header [list "INSTALL_SNAPSHOT $leader_id 1 10 0" "INSTALL_SNAPSHOT $leader_id 1 10 2"] {
            raft_send $fd "$header\n$leader_id $leader_addr master - 0 0 1 connected 0-16383\n$node_id $node_addr master - 0 0 1 connected"
        }
        wait_for_condition 50 100 {
            [count_log_message 0 "Rejecting INSTALL_SNAPSHOT"] == 5
        } else {
            fail "invalid snapshot terms were not rejected"
        }
        assert_equal 3 [CI 0 cluster_raft_last_applied]
        assert_equal 1 [CI 0 cluster_raft_current_term]

        # A valid snapshot without C removes C and closes its link. The leak
        # check at shutdown catches links that aren't freed. The snapshot
        # covers all slots, so the cluster becomes ok, and CLUSTER SLOTS
        # isn't served from a cache populated before the install.
        assert_equal fail [CI 0 cluster_state]
        assert_equal {} [R 0 CLUSTER SLOTS]
        # The node's own address and nofailover come from its config, not
        # from the snapshot.
        R 0 CONFIG SET cluster-announce-hostname mynode.example.com
        R 0 CONFIG SET cluster-replica-no-failover yes
        set snapshot "INSTALL_SNAPSHOT $leader_id 1 10 1"
        append snapshot "\n$leader_id $leader_addr,client-ipv4=10.0.0.1 master - 0 0 1 connected 1-16383"
        append snapshot "\n$node_id $node_addr master - 0 0 1 connected 0"
        raft_send $fd $snapshot
        while {![string match "AE_ACK *" [set reply [raft_recv $fd]]]} {}
        assert_match "AE_ACK 1 1 10 *" $reply
        assert_equal 10 [CI 0 cluster_raft_last_applied]
        assert_equal 16384 [CI 0 cluster_slots_assigned]
        assert_no_match "*$c_id*" [R 0 CLUSTER NODES]
        wait_for_condition 50 100 {[catch {read $fd_c}] || [eof $fd_c]} else {
            fail "C's link was not closed"
        }
        wait_for_condition 50 100 {[CI 0 cluster_state] eq "ok"} else {
            fail "cluster state not updated after the install"
        }
        assert_equal 2 [llength [R 0 CLUSTER SLOTS]]
        set myself [cluster_get_node_by_id 0 $node_id]
        assert_match "*,mynode.example.com*" [dict get $myself addr]
        assert {[cluster_has_flag $myself nofailover]}

        assert_match "*10.0.0.1*" [R 0 CLUSTER SLOTS]

        # Installing a snapshot that doesn't change the owner of a slot keeps
        # the sharded pubsub subscriptions in it. An info field that the
        # snapshot no longer has is cleared.
        assert_equal 0 [R 0 CLUSTER KEYSLOT 06S]
        set rd [valkey_deferring_client]
        $rd ssubscribe 06S
        $rd read
        raft_send $fd "[string map {" 10 1" " 15 1" ",client-ipv4=10.0.0.1" ""} $snapshot]"
        while {![string match "AE_ACK *" [set reply [raft_recv $fd]]]} {}
        assert_match "AE_ACK 1 1 15 *" $reply
        assert_equal {06S 1} [R 0 PUBSUB SHARDNUMSUB 06S]
        assert_no_match "*10.0.0.1*" [R 0 CLUSTER SLOTS]
        $rd close

        # A snapshot without the sender is rejected.
        set snapshot "INSTALL_SNAPSHOT $leader_id 1 20 1"
        append snapshot "\n$node_id $node_addr master - 0 0 1 connected 0-16383"
        raft_send $fd $snapshot
        while {![string match "AE_ACK *" [set reply [raft_recv $fd]]]} {}
        assert_match "AE_ACK 1 0 *" $reply
        assert_equal 15 [CI 0 cluster_raft_last_applied]
        assert_match "*$leader_id*" [R 0 CLUSTER NODES]
        assert_equal 1 [count_log_message 0 "the sender isn't included"]

        # A snapshot that ends at an entry we already have doesn't discard
        # the entries after it, which we may have acknowledged.
        assert_equal OK [R 0 CLUSTER MIGRATESLOTS SLOTSRANGE 0 0 NODE $leader_id]
        set migration_fd [raft_accept $migration_listener]
        test_defer [list close $migration_fd]
        set ae "AE $leader_id 1 15 1 15 0 3"
        for {set j 0} {$j < 3} {incr j} {
            append ae "\n1 NODE_INFO $leader_id $leader_addr noflags"
        }
        raft_send $fd $ae
        while {![string match "AE_ACK 1 1 18 *" [set reply [raft_recv $fd]]]} {}
        set snapshot "INSTALL_SNAPSHOT $leader_id 1 17 1"
        append snapshot "\n$leader_id $leader_addr master - 0 0 1 connected 1-16383"
        append snapshot "\n$node_id $node_addr master - 0 0 1 connected 0"
        raft_send $fd $snapshot
        while {![string match "AE_ACK *" [set reply [raft_recv $fd]]]} {}
        assert_match "AE_ACK 1 1 18 *" $reply
        assert_equal 17 [CI 0 cluster_raft_last_applied]

        # A full snapshot must invalidate an export whose slot went to another node.
        set migration [lindex [R 0 CLUSTER GETSLOTMIGRATIONS] 0]
        assert {[dict get $migration state] ni {failed cancelled success}}
        set snapshot "INSTALL_SNAPSHOT $leader_id 1 20 1"
        append snapshot "\n$leader_id $leader_addr master - 0 0 1 connected 1-16383"
        append snapshot "\n$node_id $node_addr master,fail - 0 0 1 connected"
        append snapshot "\n$c_id $c_addr master - 0 0 1 connected 0"
        raft_send $fd $snapshot
        while {![string match "AE_ACK *" [set reply [raft_recv $fd]]]} {}
        assert_match "AE_ACK 1 1 20 *" $reply
        # Our FAIL flag survives the install, but we no longer own any slots.
        assert {[cluster_has_flag [cluster_get_myself 0] fail]}
        assert_equal ok [CI 0 cluster_state]
        set migration [lindex [R 0 CLUSTER GETSLOTMIGRATIONS] 0]
        assert_equal failed [dict get $migration state]
        assert_match {*Slots are no longer owned by myself*} [dict get $migration message]

        close $fd_c
        close $fd
    }
}

test "Raft proto: entries are persisted before they are trimmed" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set node_id [R 0 CLUSTER MYID]
        set node_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat a 40]"
        set leader_id [string repeat "d" 40]
        set leader_addr "127.0.0.1:9995@19995,,tls-port=0,shard-id=[string repeat e 40]"

        set cid [CI 0 cluster_raft_cluster_id]
        set fd [raft_connect_fake_node 127.0.0.1 $cport $leader_id $leader_addr $cid]
        raft_send $fd "MEET cluster"
        assert_match "ADD_ME*" [raft_recv $fd]
        set last 2
        raft_send $fd "AE $leader_id 1 0 0 $last 0 2\n1 NODE_JOIN $leader_id $leader_addr voter\n1 NODE_JOIN $node_id $node_addr voter"
        while {![string match "AE_ACK *" [set reply [raft_recv $fd]]]} {}

        # Commit batches of entries. After the second batch, nodes.conf is
        # rewritten. The third batch is only appended to it, and applying it
        # trims the log past the start of that batch.
        foreach count {98 2 90} {
            set ae "AE $leader_id 1 $last 1 [expr {$last + $count}] 0 $count"
            for {set j 0} {$j < $count} {incr j} {
                append ae "\n1 NODE_INFO $leader_id $leader_addr noflags"
            }
            raft_send $fd $ae
            incr last $count
            while {![string match "AE_ACK 1 1 $last *" [set reply [raft_recv $fd]]]} {}
        }
        assert_equal $last [CI 0 cluster_raft_last_applied]

        # After trimming, persist two uncommitted entries in separate batches.
        # The second append must skip the first entry, which is already on disk.
        set committed $last
        for {set i 0} {$i < 2} {incr i} {
            raft_send $fd "AE $leader_id 1 $last 1 $committed 0 1\n1 NODE_INFO $leader_id $leader_addr noflags"
            incr last
            while {![string match "AE_ACK 1 1 $last *" [set reply [raft_recv $fd]]]} {}
        }
        close $fd

        # Recover through the last acknowledged index after a crash.
        exec kill -9 [srv 0 pid]
        restart_server 0 true false
        assert_equal $last [expr {[CI 0 cluster_raft_last_applied] + [CI 0 cluster_raft_log_entries]}]
    }
}

test "Raft proto: MEET deferred by a joiner is answered after a snapshot" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set node_id [R 0 CLUSTER MYID]
        set node_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat a 40]"
        set leader_id [string repeat "d" 40]
        set leader_addr "127.0.0.1:9995@19995,,tls-port=0,shard-id=[string repeat e 40]"
        set d_id [string repeat "c" 40]
        set d_addr "127.0.0.1:9994@19994,,tls-port=0,shard-id=[string repeat f 40]"
        set e_id [string repeat "b" 40]
        set e_addr "127.0.0.1:9993@19993,,tls-port=0,shard-id=[string repeat 9 40]"

        # The node steps down to joiner for the fake leader. A fake singleton
        # D then MEETs it, which it defers until it's in the cluster.
        set cid [CI 0 cluster_raft_cluster_id]
        set fd [raft_connect_fake_node 127.0.0.1 $cport $leader_id $leader_addr $cid]
        raft_send $fd "MEET cluster"
        assert_match "ADD_ME*" [raft_recv $fd]
        set fd_d [raft_connect_fake_node 127.0.0.1 $cport $d_id $d_addr 00000000000000dd]
        raft_send $fd_d "MEET fresh"
        wait_for_condition 50 100 {
            [count_log_message 0 "Deferring MEET from $d_id"] == 1
        } else {
            fail "MEET from D was not deferred"
        }

        # The node joins through a snapshot. D isn't in it, since it isn't in
        # the log, but the node answers its MEET.
        set snapshot "INSTALL_SNAPSHOT $leader_id 1 10 1"
        append snapshot "\n$leader_id $leader_addr master - 0 0 1 connected 0-16383"
        append snapshot "\n$node_id $node_addr master - 0 0 1 connected"
        raft_send $fd $snapshot
        while {![string match "AE_ACK *" [set reply [raft_recv $fd]]]} {}
        assert_match "AE_ACK 1 1 10 *" $reply
        assert_equal "WELCOME" [raft_recv $fd_d]

        # Applying the next NODE_JOIN doesn't touch the deferred MEET again.
        raft_send $fd "AE $leader_id 1 10 1 11 0 1\n1 NODE_JOIN $e_id $e_addr learner"
        while {![string match "AE_ACK *" [set reply [raft_recv $fd]]]} {}
        assert_match "AE_ACK 1 1 11 *" $reply
        assert_equal PONG [R 0 PING]

        close $fd_d
        close $fd
    }
}

test "Raft proto: a joiner answers deferred MEETs like any MEET once it joins" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set node_id [R 0 CLUSTER MYID]
        set node_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat a 40]"
        set cid 00000000000000cc
        set leader_id [string repeat "d" 40]
        set leader_addr "127.0.0.1:9995@19995,,tls-port=0,shard-id=[string repeat e 40]"
        set m_id [string repeat "c" 40]
        set m_addr "127.0.0.1:9994@19994,,tls-port=0,shard-id=[string repeat f 40]"
        set x_id [string repeat "b" 40]
        set x_addr "127.0.0.1:9993@19993,,tls-port=0,shard-id=[string repeat 9 40]"
        set p_id [string repeat "8" 40]
        set p_addr "127.0.0.1:9992@19992,,tls-port=0,shard-id=[string repeat 7 40]"

        # The node steps down to join the leader's cluster. It defers the MEETs
        # of M, which joins that cluster meanwhile, of X, which is in another
        # cluster, and of P, which is a new node.
        set fd [raft_connect_fake_node 127.0.0.1 $cport $leader_id $leader_addr $cid]
        raft_send $fd "MEET cluster"
        assert_equal "ADD_ME" [raft_recv $fd]
        set fd_m [raft_connect_fake_node 127.0.0.1 $cport $m_id $m_addr 00000000000000dd]
        raft_send $fd_m "MEET fresh"
        raft_send $fd_m "JOINED $cid"
        set fd_x [raft_connect_fake_node 127.0.0.1 $cport $x_id $x_addr 00000000000000bb]
        raft_send $fd_x "MEET cluster"
        set fd_p [raft_connect_fake_node 127.0.0.1 $cport $p_id $p_addr 00000000000000ee]
        raft_send $fd_p "MEET fresh"
        wait_for_condition 50 100 {
            [count_log_message 0 "Deferring MEET from"] == 3
        } else {
            fail "The MEETs were not deferred"
        }

        # Once it has joined, M is in its cluster, X's MEET is rejected as
        # between any two clusters, and P is welcome.
        set ae "AE $leader_id 1 0 0 3 0 3\n1 NODE_JOIN $leader_id $leader_addr voter"
        append ae "\n1 NODE_JOIN $m_id $m_addr voter\n1 NODE_JOIN $node_id $node_addr learner"
        raft_send $fd $ae
        assert_equal "JOINED $cid" [raft_recv $fd]
        assert_match "AE_ACK 1 1 3 *" [raft_recv $fd]
        assert_equal "WELCOME" [raft_recv_until $fd_m "WELCOME"]
        assert_equal "MEET_REJECTED" [raft_recv_until $fd_x "MEET_REJECTED*"]
        assert_equal "WELCOME" [raft_recv_until $fd_p "WELCOME"]

        foreach f [list $fd_p $fd_x $fd_m $fd] {close $f}
    }
}

test "Raft proto: a joiner answers a repeated MEET from the node or cluster it waits for" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set a_id [string repeat "a" 40]
        set a_addr "127.0.0.1:9995@19995,,tls-port=0,shard-id=[string repeat 1 40]"
        set m_id [string repeat "b" 40]
        set m_addr "127.0.0.1:9994@19994,,tls-port=0,shard-id=[string repeat 2 40]"
        set x_id [string repeat "c" 40]
        set x_addr "127.0.0.1:9993@19993,,tls-port=0,shard-id=[string repeat 3 40]"

        # The node steps down for the new node A, which loses the answer.
        set fd [raft_connect_fake_node 127.0.0.1 $cport $a_id $a_addr 00000000000000aa]
        raft_send $fd "MEET fresh"
        assert_equal "ADD_ME" [raft_recv $fd]
        close $fd

        # Meanwhile A has joined another cluster. The node still knows A by its
        # node ID, and learns the ID of that cluster from A's HELLO.
        set fd [raft_connect_fake_node 127.0.0.1 $cport $a_id $a_addr 00000000000000cc]
        raft_send $fd "MEET cluster"
        assert_equal "ADD_ME" [raft_recv $fd]
        close $fd

        # Another member of that cluster can add the node too.
        set fd_m [raft_connect_fake_node 127.0.0.1 $cport $m_id $m_addr 00000000000000cc]
        raft_send $fd_m "MEET cluster"
        assert_equal "ADD_ME" [raft_recv $fd_m]
        close $fd_m

        # A node in any other cluster has to wait.
        set fd_x [raft_connect_fake_node 127.0.0.1 $cport $x_id $x_addr 00000000000000aa]
        raft_send $fd_x "MEET cluster"
        wait_for_condition 50 100 {
            [count_log_message 0 "Deferring MEET from $x_id"] == 1
        } else {
            fail "The MEET from X was not deferred"
        }
        close $fd_x
    }
}

test "Raft proto: a joiner that has taken a cluster ID defers a repeated MEET" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set node_id [R 0 CLUSTER MYID]
        set node_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat 1 40]"
        set a_id [string repeat "a" 40]
        set a_addr "127.0.0.1:9995@19995,,tls-port=0,shard-id=[string repeat 2 40]"
        set leader_id [string repeat "b" 40]
        set leader_addr "127.0.0.1:9994@19994,,tls-port=0,shard-id=[string repeat 3 40]"
        set cid 00000000000000cc

        # The node steps down for A, but the leader of another cluster adds it.
        # Its NODE_JOIN isn't committed yet, so it's still a joiner.
        set fd_a [raft_connect_fake_node 127.0.0.1 $cport $a_id $a_addr 00000000000000aa]
        raft_send $fd_a "MEET fresh"
        assert_equal "ADD_ME" [raft_recv $fd_a]
        set fd [raft_connect_fake_node 127.0.0.1 $cport $leader_id $leader_addr $cid]
        set ae "AE $leader_id 1 0 0 1 0 2\n1 NODE_JOIN $leader_id $leader_addr voter"
        append ae "\n1 NODE_JOIN $node_id $node_addr learner"
        raft_send $fd $ae
        assert_equal "JOINED $cid" [raft_recv $fd]
        assert_match "AE_ACK 1 1 2 *" [raft_recv $fd]
        assert_equal "joiner" [CI 0 cluster_raft_role]

        # A can't add it anymore.
        raft_send $fd_a "MEET cluster"
        wait_for_condition 50 100 {
            [count_log_message 0 "Deferring MEET from $a_id"] == 1
        } else {
            fail "The MEET from A was not deferred"
        }
        close $fd_a
        close $fd
    }
}

test "Raft proto: repeated MEETs don't extend the joiner timeout" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set a_id [string repeat "a" 40]
        set a_addr "127.0.0.1:9995@19995,,tls-port=0,shard-id=[string repeat 1 40]"
        set fd [raft_connect_fake_node 127.0.0.1 $cport $a_id $a_addr 00000000000000aa]

        # The sender may be a joiner too, so the node must revert after 6T.
        wait_for_condition 60 250 {
            [raft_send $fd "MEET fresh"; count_log_message 0 "Joiner timed out waiting to be added"] >= 1
        } else {
            fail "The joiner didn't revert to singleton leader"
        }
        close $fd
    }
}

test "Raft proto: PRE_VOTE granted when no leader lease is active" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set candidate1 [string repeat "g" 40]
        set addr1 "127.0.0.1:9994@19994,,tls-port=0,shard-id=[string repeat h 40]"
        set candidate2 [string repeat "i" 40]
        set addr2 "127.0.0.1:9993@19993,,tls-port=0,shard-id=[string repeat j 40]"

        # Link 1: move node from singleton leader -> follower by higher-term VOTE_REQ.
        set fd1 [raft_connect 127.0.0.1 $cport]
        set cid [CI 0 cluster_raft_cluster_id]
        raft_send $fd1 "HELLO $candidate1 $addr1 $cid"
        set reply [raft_recv $fd1]
        assert_match "HI *" $reply

        set term [CI 0 cluster_raft_current_term]
        set vote_term [expr {$term + 1}]
        raft_send $fd1 "VOTE_REQ $candidate1 $vote_term 0 0"
        set reply [raft_recv $fd1]
        assert_match "VOTE $vote_term 1" $reply
        assert_equal "follower" [CI 0 cluster_raft_role]
        assert_equal "" [CI 0 cluster_raft_leader]

        # Link 2: with leader unknown, PRE_VOTE should be grantable.
        set fd2 [raft_connect 127.0.0.1 $cport]
        raft_send $fd2 "HELLO $candidate2 $addr2 $cid"
        set reply [raft_recv $fd2]
        assert_match "HI *" $reply

        set prevote_term [expr {$vote_term + 1}]
        raft_send $fd2 "PRE_VOTE_REQ $candidate2 $prevote_term 0 0"
        set reply [raft_recv $fd2]
        assert_match "PRE_VOTE $prevote_term 1" $reply
        assert_equal $vote_term [CI 0 cluster_raft_current_term]

        close $fd1
        close $fd2
    }
}

test "Raft proto: PRE_VOTE denied when candidate log is stale" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]

        # 1) Seed one committed log entry so receiver's last_log is not empty.
        set seed_id [string repeat "k" 40]
        set seed_addr "127.0.0.1:9992@19992,,tls-port=0,shard-id=[string repeat l 40]"
        set joined_id [string repeat "m" 40]
        set joined_addr "127.0.0.1:9991@19991,,tls-port=0,shard-id=[string repeat l 40]"
        set fd_seed [raft_connect 127.0.0.1 $cport]
        set cid [CI 0 cluster_raft_cluster_id]
        raft_send $fd_seed "HELLO $seed_id $seed_addr $cid"
        set reply [raft_recv $fd_seed]
        assert_match "HI *" $reply

        set ae "AE $seed_id 1 0 0 1 0 1\n"
        append ae "1 NODE_JOIN $joined_id $joined_addr voter"
        raft_send $fd_seed $ae
        set reply [raft_recv $fd_seed]
        assert_match "AE_ACK 1 1 1 *" $reply
        assert {[CI 0 cluster_raft_log_entries] >= 1}

        # 2) Step down with higher-term VOTE_REQ to clear known leader lease gate.
        set voter_id [string repeat "n" 40]
        set voter_addr "127.0.0.1:9990@19990,,tls-port=0,shard-id=[string repeat o 40]"
        set fd_vote [raft_connect 127.0.0.1 $cport]
        raft_send $fd_vote "HELLO $voter_id $voter_addr $cid"
        set reply [raft_recv $fd_vote]
        assert_match "HI *" $reply

        set current_term [CI 0 cluster_raft_current_term]
        set vote_term [expr {$current_term + 1}]
        raft_send $fd_vote "VOTE_REQ $voter_id $vote_term 1 1"
        set reply [raft_recv $fd_vote]
        assert_match "VOTE $vote_term 1" $reply
        assert_equal "follower" [CI 0 cluster_raft_role]
        assert_equal "" [CI 0 cluster_raft_leader]

        # 3) Candidate with stale log (0/0) must be denied.
        set stale_id [string repeat "p" 40]
        set stale_addr "127.0.0.1:9989@19989,,tls-port=0,shard-id=[string repeat q 40]"
        set fd_prevote [raft_connect 127.0.0.1 $cport]
        raft_send $fd_prevote "HELLO $stale_id $stale_addr $cid"
        set reply [raft_recv $fd_prevote]
        assert_match "HI *" $reply

        set prevote_term [expr {$vote_term + 1}]
        raft_send $fd_prevote "PRE_VOTE_REQ $stale_id $prevote_term 0 0"
        set reply [raft_recv $fd_prevote]
        assert_match "PRE_VOTE $vote_term 0" $reply
        assert_equal $vote_term [CI 0 cluster_raft_current_term]

        close $fd_seed
        close $fd_vote
        close $fd_prevote
    }
}

test "Raft proto: pre-vote timeout does not inflate term without quorum" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 500}} {
        set cport [expr {[srv 0 port] + 10000}]
        set node_id [R 0 CLUSTER MYID]
        set fake_id [string repeat "r" 40]

        # Pre-vote and RequestVote broadcasts use node->link, not the inbound
        # leader link, so listen for the server's outbound link to the fake peer.
        set fake_cport 0
        set fd [raft_listen_and_accept fake_cport 5000 {
            set fake_port [expr {$fake_cport - 10000}]
            set fake_addr "127.0.0.1:${fake_port}@${fake_cport},,tls-port=0,shard-id=[string repeat s 40]"

            set leader_fd [raft_connect 127.0.0.1 $cport]
            set cid [CI 0 cluster_raft_cluster_id]
            raft_send $leader_fd "HELLO $fake_id $fake_addr $cid"
            set reply [raft_recv $leader_fd]
            assert_match "HI *" $reply

            # Commit both nodes into the fake leader's log. The real node must
            # see the fake peer as joined, otherwise pre-vote requests are skipped.
            set ae "AE $fake_id 2 0 0 2 0 2\n"
            append ae "2 NODE_JOIN $node_id 127.0.0.1:[srv 0 port]@[expr {[srv 0 port] + 10000}],,tls-port=0,shard-id=[string repeat t 40] voter\n"
            append ae "2 NODE_JOIN $fake_id $fake_addr voter"
            raft_send $leader_fd $ae
            set reply [raft_recv $leader_fd]
            assert_match "AE_ACK 2 1 2 *" $reply
            assert_equal "follower" [CI 0 cluster_raft_role]
            assert_equal 2 [CI 0 cluster_raft_current_term]
            assert_equal 2 [CI 0 cluster_size]
        }]

        set reply [raft_recv $fd]
        assert_match "HELLO *" $reply
        raft_send $fd "HI $fake_id $fake_addr $cid"

        # Stop heartbeats. The follower should pre-vote in term+1, but without
        # a grant it must not increment its persisted current term.
        set reply [raft_recv $fd 5000]
        assert_match "PRE_VOTE_REQ $node_id 3 2 2" $reply
        assert_equal 2 [CI 0 cluster_raft_current_term]

        # Do not respond to the first pre-vote. A later timeout starts a new
        # pre-vote without changing the persisted term.
        assert_equal 2 [CI 0 cluster_raft_current_term]

        # Granting the second pre-vote should move the
        # node into a real election and broadcast VOTE_REQ with the bumped term.
        set reply [raft_recv $fd 5000]
        assert_match "PRE_VOTE_REQ $node_id 3 2 2" $reply
        raft_send $fd "PRE_VOTE 3 1"

        set found_vote_req 0
        for {set i 0} {$i < 20} {incr i} {
            set reply [raft_recv $fd 5000]
            if {[string match "VOTE_REQ $node_id 3 2 2" $reply]} {
                set found_vote_req 1
                break
            }
        }
        assert_equal 1 $found_vote_req "pre-vote grant should start a real election"
        assert_equal 3 [CI 0 cluster_raft_current_term]

        close $fd
        close $leader_fd
    }
}

test "Raft proto: REPL_OFFSETS updates node replication offset" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft}} {
        set port [srv 0 port]
        set cport [expr {$port + 10000}]
        set node_id [R 0 CLUSTER MYID]

        # Fake node IDs: one for us (the "leader") and one for a "replica".
        set leader_id [string repeat "a" 40]
        set replica_id [string repeat "c" 40]
        set leader_shard [string repeat "b" 40]
        set leader_addr "127.0.0.1:9999@19999,,tls-port=0,shard-id=$leader_shard"
        set replica_addr "127.0.0.1:9998@19998,,tls-port=0,shard-id=$leader_shard"

        # Connect and do HELLO/HI handshake.
        set fd [raft_connect 127.0.0.1 $cport]
        set cid [CI 0 cluster_raft_cluster_id]
        raft_send $fd "HELLO $leader_id $leader_addr $cid"
        set reply [raft_recv $fd]
        assert_match "HI *" $reply

        # Send AE to establish ourselves as leader and add the replica
        # via NODE_JOIN in the log.
        # AE <leader-id> <term> <prev-log-idx> <prev-log-term> <commit> <round> <count>
        # Entry: <term> <type> <data>
        set ae "AE $leader_id 1 0 0 2 0 2\n"
        append ae "1 NODE_JOIN $replica_id $replica_addr voter\n"
        append ae "1 SET_REPLICA_OF $replica_id $leader_id $leader_shard"
        raft_send $fd $ae

        # Read AE_ACK.
        set reply [raft_recv $fd]
        assert_match "AE_ACK *" $reply

        # Verify the replica exists in CLUSTER SHARDS.
        set shards [R 0 CLUSTER SHARDS]
        set found 0
        foreach shard $shards {
            foreach node [dict get $shard nodes] {
                if {[dict get $node id] eq $replica_id} {
                    set found 1
                }
            }
        }
        assert_equal 1 $found "replica should appear in CLUSTER SHARDS"

        # Send REPL_OFFSETS to update the replica's offset.
        raft_send $fd "REPL_OFFSETS $replica_id 42000"

        # Give it a moment to process.
        after 100

        # Verify the offset was updated.
        set shards [R 0 CLUSTER SHARDS]
        foreach shard $shards {
            foreach node [dict get $shard nodes] {
                if {[dict get $node id] eq $replica_id} {
                    assert_equal 42000 [dict get $node replication-offset]
                }
            }
        }

        close $fd
    }
}

# Have the server under test MEET a fake learner and return its connection.
# Leave the first AE queued if the test needs to control when it catches up.
proc raft_join_fake_follower {fake_id fake_shard {voter_policy no} {ack_first_ae 1}} {
    # Start listening before MEET so the leader can connect.
    set cport 0
    set fd [raft_listen_and_accept cport 5000 {
        set fake_port [expr {$cport - 10000}]
        set fake_addr "127.0.0.1:${fake_port}@${cport},,tls-port=0,shard-id=$fake_shard,voter=$voter_policy"

        # Start the handshake before waiting for the MEET reply.
        set meet_client [valkey_deferring_client]
        $meet_client CLUSTER MEET 127.0.0.1 $fake_port
    }]

    # Leader sends HELLO + MEET(fresh).
    set hello [raft_recv $fd 5000]
    assert_match "HELLO *" $hello
    set reply [raft_recv $fd 5000]
    assert_match "MEET *" $reply

    # Reply with HI + ADD_ME (fake node steps down, asks to be added). The
    # fake node is in the leader's cluster, by the cluster ID in its HELLO.
    set cid [lindex [split $hello " "] 3]
    raft_send $fd "HI $fake_id $fake_addr $cid"
    raft_send $fd "ADD_ME"

    if {$ack_first_ae} {
        set reply [raft_recv $fd 5000]
        assert_match "AE *" $reply
        raft_reply_ae_ack $fd $reply 0
    }

    # MEET should now complete. Consume the deferred reply.
    assert_match {OK} [$meet_client read]
    $meet_client close
    return $fd
}

test "Raft proto: leader sends REPL_OFFSETS after follower offset changes" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set fake_id [string repeat "a" 40]
        set fd [raft_join_fake_follower $fake_id [string repeat "b" 40]]

        # Wait for next AE heartbeat.
        set reply [raft_recv_until $fd "AE *"]

        # Reply with repl_offset=5000 (0 -> non-zero transition).
        raft_reply_ae_ack $fd $reply 5000

        # Read messages until we find REPL_OFFSETS with non-zero offset.
        set found 0
        for {set i 0} {$i < 30} {incr i} {
            if {[catch {set reply [raft_recv $fd 2000]} err]} break
            if {[string match "REPL_OFFSETS *$fake_id 5000*" $reply]} {
                set found 1
                break
            }
            # Reply to AE heartbeats to keep the connection alive.
            if {[string match "AE *" $reply]} {
                raft_reply_ae_ack $fd $reply 5000
            }
        }
        assert_equal 1 $found "leader should send REPL_OFFSETS with offset 5000"

        close $fd
    }
}

test "Raft proto: leader sends known offsets to a node that starts replicating" {
    # A restarted or joining node knows no offsets, and CLUSTER SLOTS hides
    # replicas with offset 0. The periodic broadcast comes 10s after the
    # leader starts, so a REPL_OFFSETS before that must be sent because the
    # node started replicating.
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000}} {
        set a_id [string repeat "a" 40]
        set b_id [string repeat "c" 40]
        set c_id [string repeat "e" 40]
        set a [raft_join_fake_follower $a_id [string repeat "b" 40]]
        test_defer [list close $a]
        raft_reply_ae_ack $a [raft_recv_until $a "AE *"] 5000
        raft_recv_until $a "REPL_OFFSETS *$a_id 5000*"

        # c never acks, so the leader doesn't know its offset. b acks its first
        # AE with offset 0 when it joins.
        set c [raft_join_fake_follower $c_id [string repeat "f" 40] no 0]
        test_defer [list close $c]
        set b [raft_join_fake_follower $b_id [string repeat "d" 40]]
        test_defer [list close $b]
        # On a slow runner, a periodic broadcast can come while b joins, without
        # b's offset. Wait for one with it.
        if {[catch {raft_recv_until $b "REPL_OFFSETS *$b_id *" 3000} msg]} {
            fail "leader should send b the offsets it knows: $msg"
        }

        # Known offsets are sent, even zero, but not c's: b would overwrite its
        # own with it.
        assert_match "* $a_id 5000 *" "$msg "
        assert_match "* $b_id 0 *" "$msg "
        assert_no_match "*$c_id*" $msg
    }
}

# Split the header line of an AE message into its fields.
proc raft_ae_header {msg} {
    return [split [lindex [split $msg "\n"] 0] " "]
}

# Read AE messages until one whose prev-log-idx isn't skip_prev.
# Returns {prev-log-idx count}, or {} if none arrives.
proc raft_next_ae_from {fd skip_prev} {
    for {set i 0} {$i < 30} {incr i} {
        set reply [raft_recv $fd 5000]
        if {![string match "AE *" $reply]} continue
        set fields [raft_ae_header $reply]
        if {[lindex $fields 3] != $skip_prev} {
            return [list [lindex $fields 3] [lindex $fields 7]]
        }
    }
    return {}
}

# Ack AEs until an empty heartbeat, so no older AE is still queued.
# Returns the leader's last applied index.
proc raft_ack_until_idle {fd} {
    set last [CI 0 cluster_raft_last_applied]
    set fields {}
    while {[lindex $fields 3] != $last || [lindex $fields 7] != 0} {
        set reply [raft_recv $fd 5000]
        if {[string match "AE *" $reply]} {
            set fields [raft_ae_header $reply]
            raft_reply_ae_ack $fd $reply 0
        }
    }
    return $last
}

# ACK on every fake peer's link until the leader reaches the expected voter count.
proc raft_wait_for_fake_voters {fds voters} {
    set deadline [expr {[clock milliseconds] + 5000}]
    while {[CI 0 cluster_size] != $voters} {
        foreach fd $fds {
            set remaining [expr {$deadline - [clock milliseconds]}]
            if {$remaining <= 0} {fail "Raft cluster did not reach $voters voters"}
            raft_reply_ae_ack $fd [raft_recv_until $fd "AE *" $remaining] 0
        }
    }
    # Drain the promotion AEs before the test inspects later proposals.
    foreach fd $fds {raft_ack_until_idle $fd}
    return [CI 0 cluster_raft_last_applied]
}

test "Raft proto: FORGET skips a voter whose policy changes to no during catch-up" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000}} {
        set target [string repeat a 40]
        set fd [raft_join_fake_follower $target [string repeat b 40] yes]
        raft_wait_for_fake_voters $fd 2
        set cport [lindex [fconfigure $fd -sockname] 2]
        set addr "127.0.0.1:[expr {$cport - 10000}]@$cport,,voter=no"
        set forget "NODE_FORGET [R 0 CLUSTER MYID] [dict get [cluster_get_myself 0] config_epoch]"
        set loglines [count_log_lines 0]

        # Hold the ACK so the leader still sees an eligible voter when FORGET arrives.
        raft_send $fd "PROPOSE NODE_INFO $target $addr -"
        set ae [raft_recv_until $fd "*NODE_INFO $target *voter=no*"]
        raft_send $fd "PROPOSE $forget"
        assert_match "REJECT transfer * $forget" [raft_recv_until $fd "REJECT *"]

        # The catch-up ACK also commits the target's new policy.
        set index [raft_reply_ae_ack $fd $ae 0]
        wait_for_condition 50 100 {
            [CI 0 cluster_raft_last_applied] >= $index
        } else {fail "The target's policy change did not commit"}
        verify_log_message 0 "*target $target is no longer eligible*" $loglines
        verify_no_log_message 0 "*sent TIMEOUT_NOW to $target*" $loglines
        close $fd
    }
}

test "Raft proto: leader backs off next_index to the follower's last index on rejection" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000}} {
        set fd [raft_join_fake_follower [string repeat "a" 40] [string repeat "b" 40]]

        for {set j 0} {$j < 20} {incr j} {
            R 0 config set cluster-announce-hostname "host-$j.com"
            raft_reply_ae_ack $fd [raft_recv_until $fd "AE *"] 0
        }
        set last [raft_ack_until_idle $fd]

        # Reject with a log 10 entries behind; the leader resends from there.
        set term [CI 0 cluster_raft_current_term]
        set behind [expr {$last - 10}]
        raft_send $fd "AE_ACK $term 0 $behind 0 0"
        assert_equal [list $behind 10] [raft_next_ae_from $fd $last]

        # A last index past next_index doesn't help; the leader steps back one.
        raft_send $fd "AE_ACK $term 0 $last 0 0"
        assert_equal [list [expr {$behind - 1}] 11] [raft_next_ae_from $fd $behind]

        close $fd
    }
}

test "Raft proto: successful AE_ACK continues catch-up without a heartbeat" {
    # A learner ACK does not advance commit. After the leader already
    # committed more log, the next AE used to wait for a heartbeat.
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 20000}} {
        set fd [raft_join_fake_follower [string repeat "a" 40] [string repeat "b" 40]]

        set last [raft_ack_until_idle $fd]

        R 0 MULTI
        for {set j 0} {$j < 10} {incr j} {
            R 0 config set cluster-announce-hostname "tail-$j.com"
        }
        R 0 EXEC
        set new_last [CI 0 cluster_raft_last_applied]
        set tail [expr {$new_last - $last}]
        assert_equal 10 $tail

        # Drain the pipelined AEs, then reject to put the leader back in
        # probing mode, where sending doesn't advance next_index.
        while {![catch {raft_recv $fd 500}]} {}
        set term [CI 0 cluster_raft_current_term]
        raft_send $fd "AE_ACK $term 0 $last 0 0"
        set reply [raft_recv $fd 1000]
        assert_match "AE *" $reply
        set fields [raft_ae_header $reply]
        assert_equal $last [lindex $fields 3]
        assert_equal $tail [lindex $fields 7]

        # Report partial progress on the probe. The ACK must trigger the
        # next AE, without waiting for a heartbeat or a new proposal.
        raft_send $fd "AE_ACK $term 1 [expr {$last + 1}] 0 0"

        # The heartbeat interval is 2.5s here.
        set reply [raft_recv $fd 1000]
        assert_match "AE *" $reply
        set fields [raft_ae_header $reply]
        assert_equal [expr {$last + 1}] [lindex $fields 3]
        assert_equal [expr {$tail - 1}] [lindex $fields 7]

        close $fd
    }
}

test "Raft proto: leader doesn't resend entries in flight" {
    # The leader drops a link without AE_ACKs after half the node timeout.
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000}} {
        set fd [raft_join_fake_follower [string repeat "a" 40] [string repeat "b" 40]]
        set last [raft_ack_until_idle $fd]

        for {set i 0} {$i < 5} {incr i} {
            R 0 MULTI
            for {set j 0} {$j < 20} {incr j} {
                R 0 config set cluster-announce-hostname "host-$i-$j.com"
            }
            R 0 EXEC
        }

        # Without AE_ACKs, each AE continues where the previous one ended.
        set next [expr {$last + 1}]
        while {$next <= $last + 100} {
            set reply [raft_recv $fd 5000]
            if {![string match "AE *" $reply]} continue
            set fields [raft_ae_header $reply]
            assert_equal [expr {$next - 1}] [lindex $fields 3]
            incr next [lindex $fields 7]
        }
        assert_equal [list [expr {$last + 100}] 0] [raft_next_ae_from $fd -1]

        close $fd
    }
}

# Ack AEs from fd until one that reaches index.
proc raft_ack_until {fd index} {
    while 1 {
        set reply [raft_recv $fd 5000]
        if {[string match "AE *" $reply] && [raft_reply_ae_ack $fd $reply 0] >= $index} return
    }
}

test "Raft proto: an entry commits on a quorum of voters, learners don't count" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000}} {
        # Hold the learners' first ACKs so all peers join before the quorum changes.
        set learner_id [string repeat "a" 40]
        set peer_fds [list [raft_join_fake_follower $learner_id [string repeat "b" 40] no]]
        foreach c {c d e} {
            lappend peer_fds [raft_join_fake_follower [string repeat $c 40] [string repeat "f" 40] yes 0]
        }
        raft_wait_for_fake_voters $peer_fds 4
        assert {[cluster_has_flag [cluster_get_node_by_id 0 $learner_id] learner]}
        lassign $peer_fds learner_fd a_fd b_fd

        # 4 voters, quorum 3: the leader and voter A aren't enough.
        set target [expr {[CI 0 cluster_raft_commit_index] + 1}]
        set rd [valkey_deferring_client]
        $rd config set cluster-announce-hostname "host-1.com"
        raft_ack_until $learner_fd $target
        raft_ack_until $a_fd $target
        after 200
        assert_equal [expr {$target - 1}] [CI 0 cluster_raft_commit_index]

        raft_ack_until $b_fd $target
        wait_for_condition 50 100 {
            [CI 0 cluster_raft_commit_index] >= $target
        } else {
            fail "entry not committed on a quorum of voters"
        }
        $rd close
        foreach fd $peer_fds {close $fd}
    }
}

test "Raft proto: a reconnected learner gets a snapshot without waiting for the retry timeout" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 20000}} {
        set id [string repeat "a" 40]
        set fd [raft_join_fake_follower $id [string repeat "b" 40] no 0]
        set cport [lindex [fconfigure $fd -sockname] 2]
        set addr [dict get [cluster_get_node_by_id 0 $id] addr]
        set term [CI 0 cluster_raft_current_term]
        set sent "Sent INSTALL_SNAPSHOT to $id"

        # Withhold ACKs until the leader trims the log and sends a snapshot.
        for {set j 0} {$j < 140} {incr j} {
            R 0 config set cluster-announce-hostname "snap-$j.com"
        }
        raft_recv_until $fd "INSTALL_SNAPSHOT *"

        # Reconnect without acknowledging the snapshot. The read timeout
        # is shorter than the 10-second snapshot retry interval.
        set listen [raft_listen port $cport]
        close $fd
        set fd [raft_accept $listen]
        assert_match "HELLO *" [raft_recv $fd]
        set cid [CI 0 cluster_raft_cluster_id]
        raft_send $fd "HI $id $addr $cid"
        raft_recv_until $fd "INSTALL_SNAPSHOT *"

        # A retry on the same link is still throttled. The PRE_VOTE reply
        # tells us the leader has processed the rejected AE.
        raft_send $fd "AE_ACK $term 0 0 0 0"
        raft_send $fd "PRE_VOTE_REQ $id $term 0 0"
        raft_recv_until $fd "PRE_VOTE *"
        assert_equal 2 [count_log_message 0 $sent]
        close $fd
    }
}

test "Raft proto: outbound link without HI is dropped and reconnected" {
    # The real node joins a fake leader. Its outbound link to the leader goes
    # to a listener that accepts the connection but never replies, like a
    # frozen process. Without HI, the link must be dropped after
    # node-timeout/2 and a new connection made.
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set node_id [R 0 CLUSTER MYID]
        set leader_id [string repeat "d" 40]

        # Silent listener for the node's outbound link to the leader.
        set ::_raft_silent_accepts {}
        proc _raft_on_silent_accept {fd addr port} {
            fconfigure $fd -blocking 0
            lappend ::_raft_silent_accepts $fd
        }
        set listen_fd [socket -server _raft_on_silent_accept -myaddr 127.0.0.1 0]
        set leader_cport [lindex [fconfigure $listen_fd -sockname] 2]
        set leader_port [expr {$leader_cport - 10000}]
        set leader_addr "127.0.0.1:${leader_port}@${leader_cport},,tls-port=0,shard-id=[string repeat e 40]"

        # Join the fake leader's cluster over an inbound link to the node.
        set fd1 [raft_connect 127.0.0.1 $cport]
        set cid [CI 0 cluster_raft_cluster_id]
        raft_send $fd1 "HELLO $leader_id $leader_addr $cid"
        assert_match "HI *" [raft_recv $fd1]
        raft_send $fd1 "MEET cluster"
        assert_match "ADD_ME*" [raft_recv $fd1]
        set node_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat a 40]"
        raft_send $fd1 "AE $leader_id 1 0 0 2 0 2\n1 NODE_JOIN $leader_id $leader_addr voter\n1 NODE_JOIN $node_id $node_addr voter"
        assert_match "AE_ACK *" [raft_recv $fd1]
        assert_equal "follower" [CI 0 cluster_raft_role]

        # Keep the node a follower with heartbeats on the inbound link while
        # counting connections on the silent listener.
        set deadline [expr {[clock milliseconds] + 5000}]
        while {[llength $::_raft_silent_accepts] < 2 && [clock milliseconds] < $deadline} {
            raft_send $fd1 "AE $leader_id 1 2 1 2 0 0"
            after 200 {set ::_raft_tick 1}
            vwait ::_raft_tick
            catch {read $fd1} ;# Discard AE_ACKs.
        }
        assert_equal "follower" [CI 0 cluster_raft_role]
        assert_morethan_equal [llength $::_raft_silent_accepts] 2

        foreach fd $::_raft_silent_accepts {catch {close $fd}}
        close $listen_fd
        close $fd1
    }
}

test "Raft proto: a new leader doesn't treat the old leader as failed if it voted" {
    # Two voters: the old leader's vote is needed, so it's alive. Its last AE
    # is older than the node timeout, but its vote replies count as contact,
    # so the new leader doesn't step down or propose NODE_FAIL for it before
    # its first AE_ACK.
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 2000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set node_id [R 0 CLUSTER MYID]
        set node_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat t 40]"
        set a_id [string repeat "a" 40]
        set listen_a [raft_listen a_cport]
        set a_addr "127.0.0.1:[expr {$a_cport - 10000}]@$a_cport,,tls-port=0,shard-id=[string repeat s 40]"

        # A leads a 2-voter cluster with the node, then goes silent.
        set cid [CI 0 cluster_raft_cluster_id]
        set fd_a [raft_connect_fake_node 127.0.0.1 $cport $a_id $a_addr $cid]
        raft_send $fd_a "AE $a_id 2 0 0 2 0 2\n2 NODE_JOIN $node_id $node_addr voter\n2 NODE_JOIN $a_id $a_addr voter"
        assert_match "AE_ACK 2 1 2 *" [raft_recv $fd_a]
        set last_ae [clock milliseconds]
        set out_a [raft_accept $listen_a]
        assert_match "HELLO *" [raft_recv $out_a]
        raft_send $out_a "HI $a_id $a_addr $cid"

        # Skip the first pre-vote so A's last AE is older than the node timeout.
        raft_recv_until $out_a "PRE_VOTE_REQ *" 10000
        assert_match "PRE_VOTE_REQ $node_id 3 *" [raft_recv_until $out_a "PRE_VOTE_REQ *" 10000]
        assert_morethan [expr {[clock milliseconds] - $last_ae}] 2000
        raft_send $out_a "PRE_VOTE 3 1"
        assert_match "VOTE_REQ $node_id 3 *" [raft_recv_until $out_a "VOTE_REQ *"]
        raft_send $out_a "VOTE 3 1"
        wait_for_condition 50 10 {
            [CI 0 cluster_raft_role] eq "leader"
        } else {
            fail "node didn't become leader"
        }

        # A doesn't ack. Before the fix, the new leader stepped down in its
        # first cron tick, since A's last AE was older than the node timeout.
        # The cron checks quorum freshness before it sends a heartbeat, so
        # the first heartbeat after the election's AE shows it stayed leader.
        for {set i 0} {$i < 2} {incr i} {
            if {[catch {raft_recv_until $out_a "AE *" 2000} ae]} {
                fail "new leader stopped sending AEs (role [CI 0 cluster_raft_role])"
            }
            assert_no_match "*NODE_FAIL*" $ae
        }
        assert_equal leader [CI 0 cluster_raft_role]

        foreach fd [list $fd_a $out_a] {close $fd}
    }
}

foreach commit {4 5} {
    test "Raft proto: a new leader recovers itself with NODE_FAIL at index 5 and commit=$commit" {
        start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 2000}} {
            set self [R 0 CLUSTER MYID]
            set cport [expr {[srv 0 port] + 10000}]
            set cid [CI 0 cluster_raft_cluster_id]
            set leader [string repeat a 40]
            set peer [string repeat b 40]
            set listener [raft_listen port]
            set addr "127.0.0.1:9991@19991,,shard-id=[string repeat c 40]"
            set peer_addr "127.0.0.1:[expr {$port - 10000}]@$port,,shard-id=[string repeat d 40]"
            set old [raft_connect_fake_node 127.0.0.1 $cport $leader $addr $cid]

            # The leader goes away before sending NODE_RECOVER. We may have
            # received NODE_FAIL without learning that it committed.
            set ae "AE $leader 2 0 0 $commit 1 5"
            append ae "\n2 NODE_JOIN $leader $addr voter"
            append ae "\n2 NODE_JOIN $self 127.0.0.1:[srv 0 port]@$cport,,shard-id=[R 0 CLUSTER MYSHARDID] voter"
            append ae "\n2 NODE_JOIN $peer $peer_addr voter"
            append ae "\n2 SLOT_CHANGE - 0 $self 0 0-16383"
            append ae "\n2 NODE_FAIL $self"
            raft_send $old $ae
            raft_recv_until $old "AE_ACK 2 1 5 *"
            close $old

            set fd [raft_accept $listener]
            raft_recv_until $fd "HELLO *"
            raft_send $fd "HI $peer $peer_addr $cid"
            raft_recv_until $fd "PRE_VOTE_REQ $self 3 *"
            raft_send $fd "PRE_VOTE 3 1"
            raft_recv_until $fd "VOTE_REQ $self 3 *"
            raft_send $fd "VOTE 3 1"
            # Replicate our recovery with the election no-op so replicas need
            # not wait another round to cancel a scheduled failover.
            set ae [raft_recv_until $fd "AE *"]
            assert_match "*NODE_RECOVER $self*" $ae
            raft_reply_ae_ack $fd $ae 0
            wait_for_condition 50 50 {
                [CI 0 cluster_raft_last_applied] > 5 && ![cluster_has_flag [cluster_get_myself 0] fail]
            } else {fail "The leader did not apply its recovery"}

            # The old leader might still retry its earlier NODE_FAIL proposal.
            set old [raft_connect_fake_node 127.0.0.1 $cport $leader $addr $cid]
            raft_send $old "PROPOSE NODE_FAIL $self"
            raft_recv_until $old "REJECT rejected * NODE_FAIL $self"
            assert_equal OK [R 0 SET key recovered]
            close $old
            close $fd
        }
    }
}

foreach pending {0 1} {
    test "Raft proto: don't fail over our newly elected primary (pending proposal=$pending)" {
        start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000 cluster-replica-validity-factor 0}} {
            set self [R 0 CLUSTER MYID]
            set primary [string repeat a 40]
            set shard [string repeat b 40]
            set old [string repeat c 40]
            set fd [raft_join_fake_follower $primary $shard yes 0]
            set old_fd [raft_join_fake_follower $old [string repeat d 40] yes 0]
            set last [raft_wait_for_fake_voters [list $fd $old_fd] 3]

            # We may learn that NODE_FAIL committed before or after the election.
            set fail_idx [expr {$last + 3}]
            set ae "AE $old 2 $last 1 [expr {$fail_idx - 1 + $pending}] 1 3"
            append ae "\n2 SET_REPLICA_OF $self [R 0 CLUSTER MYSHARDID] 0 $primary $shard 0"
            append ae "\n2 SLOT_CHANGE - 0 $primary 1 0-16383\n2 NODE_FAIL $primary"
            raft_send $old_fd $ae
            raft_recv_until $old_fd "AE_ACK 2 1 $fail_idx *"
            if {$pending} {raft_recv_until $old_fd "PROPOSE FAILOVER $self $primary *"}

            # Hold back the recovery commit across several cron ticks. Neither
            # a new proposal nor a retry should reach our primary.
            set end [expr {$fail_idx + 2}]
            raft_send $fd "AE $primary 3 $fail_idx 2 $fail_idx 1 2\n3 NODE_RECOVER $primary\n3 NOOP -"
            raft_recv_until $fd "AE_ACK 3 1 $end 1 *"
            assert {[cluster_has_flag [cluster_get_node_by_id 0 $primary] fail]}
            after 300
            raft_send $fd "AE $primary 3 $end 3 $end 2 0"
            while {![string match "AE_ACK 3 1 $end 2 *" [set msg [raft_recv $fd]]]} {
                assert_no_match "PROPOSE FAILOVER *" $msg
            }
            assert {![cluster_has_flag [cluster_get_node_by_id 0 $primary] fail]}
            assert_equal $primary [dict get [cluster_get_myself 0] slaveof]
            close $fd
            close $old_fd
        }
    }
}

test "Raft proto: proposal waits for a new leader and ignores the old leader's REJECT" {
    # Resending to the new leader restarts the 2T timeout, so the proposal
    # can still commit after its original deadline.
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 500}} {
        set cport [expr {[srv 0 port] + 10000}]
        set node_id [R 0 CLUSTER MYID]
        set node_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat a 40]"
        set a_id [string repeat "d" 40]
        set b_id [string repeat "e" 40]

        # Listeners for the node's outbound links to the fake nodes A and B.
        set listen_a [raft_listen a_cport]
        set listen_b [raft_listen b_cport]
        set a_addr "127.0.0.1:[expr {$a_cport - 10000}]@$a_cport,,tls-port=0,shard-id=[string repeat b 40],voter=no"
        set b_addr "127.0.0.1:[expr {$b_cport - 10000}]@$b_cport,,tls-port=0,shard-id=[string repeat c 40]"

        # A forms a cluster of three voters (A, B and the node) and leads it.
        set cid [CI 0 cluster_raft_cluster_id]
        set fd_a [raft_connect_fake_node 127.0.0.1 $cport $a_id $a_addr $cid]
        raft_send $fd_a "MEET cluster"
        assert_match "ADD_ME*" [raft_recv $fd_a]
        raft_send $fd_a "AE $a_id 1 0 0 3 0 3\n1 NODE_JOIN $a_id $a_addr voter\n1 NODE_JOIN $node_id $node_addr voter\n1 NODE_JOIN $b_id $b_addr voter"
        assert_match "AE_ACK *" [raft_recv $fd_a]
        set out_a [raft_accept $listen_a]
        set out_b [raft_accept $listen_b]
        assert_match "HELLO *" [raft_recv $out_a]
        raft_send $out_a "HI $a_id $a_addr $cid"
        assert_match "HELLO *" [raft_recv $out_b]
        raft_send $out_b "HI $b_id $b_addr $cid"

        # The node asks to forget A. A's reply is delayed.
        set rd [valkey_deferring_client]
        set start [clock milliseconds]
        $rd cluster forget $a_id
        set propose [raft_recv_until $out_a "PROPOSE NODE_FORGET *"]
        set entry [string range $propose [string length "PROPOSE "] end]

        # B becomes leader in term 2 before the initial 2s timeout.
        after 1250
        set fd_b [raft_connect_fake_node 127.0.0.1 $cport $b_id $b_addr $cid]
        raft_send $fd_b "AE $b_id 2 3 1 4 0 2\n2 NOOP \n2 DEL_VOTER $a_id"
        assert_equal $propose [raft_recv_until $out_b "PROPOSE *"]

        # B asks the follower to retry after applying index 5. A's late reply
        # refers to index 7 in its old log. Deliver the replies in that order.
        foreach {fd index} [list $out_b 5 $out_a 7] {
            set received [CI 0 cluster_stats_bytes_received]
            raft_send $fd "REJECT retry-after $index $entry"
            wait_for_condition 50 10 {
                [CI 0 cluster_stats_bytes_received] > $received
            } else {
                fail "follower didn't receive the REJECT for index $index"
            }
        }

        # Cross the original deadline. Applying B's demotion must still
        # wake the proposal after A's late reply.
        after 1250
        # B was silent for more than 3T/4, so it needs to reconnect.
        close $fd_b
        set fd_b [raft_connect_fake_node 127.0.0.1 $cport $b_id $b_addr $cid]
        raft_send $fd_b "AE $b_id 2 5 2 5 0 0"
        assert_equal $propose [raft_recv_until $out_b "PROPOSE NODE_FORGET *" 1000]
        raft_send $fd_b "AE $b_id 2 5 2 6 0 1\n2 $entry"
        assert_equal {OK} [$rd read]
        assert_morethan [expr {[clock milliseconds] - $start}] 2000

        $rd close
        foreach fd [list $fd_a $fd_b $out_a $out_b] {close $fd}
    }
}

test "Raft proto: NODE_JOIN of a node we welcomed waits for a new leader" {
    # The leader goes silent after receiving the NODE_JOIN, and a new leader
    # shows up more than 3x node-timeout later, e.g. when the leader was the
    # node that is reset and MEETs us. The welcomed node doesn't ask again, so
    # the NODE_JOIN is resent to the new leader instead of expiring.
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set node_id [R 0 CLUSTER MYID]
        set node_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat a 40]"
        set a_id [string repeat "d" 40]
        set b_id [string repeat "e" 40]
        set c_id [string repeat "f" 40]
        set c_addr "127.0.0.1:9993@19993,,tls-port=0,shard-id=[string repeat 9 40]"
        set c_cid 0123456789abcdef

        # Listeners for the node's outbound links to the fake nodes A and B.
        set listen_a [raft_listen a_cport]
        set listen_b [raft_listen b_cport]
        set a_addr "127.0.0.1:[expr {$a_cport - 10000}]@$a_cport,,tls-port=0,shard-id=[string repeat b 40]"
        set b_addr "127.0.0.1:[expr {$b_cport - 10000}]@$b_cport,,tls-port=0,shard-id=[string repeat c 40]"

        # A forms a cluster of three voters (A, B and the node) and leads it.
        set cid [CI 0 cluster_raft_cluster_id]
        set fd_a [raft_connect_fake_node 127.0.0.1 $cport $a_id $a_addr $cid]
        raft_send $fd_a "MEET cluster"
        assert_match "ADD_ME*" [raft_recv $fd_a]
        raft_send $fd_a "AE $a_id 1 0 0 3 0 3\n1 NODE_JOIN $a_id $a_addr voter\n1 NODE_JOIN $node_id $node_addr voter\n1 NODE_JOIN $b_id $b_addr voter"
        assert_match "AE_ACK *" [raft_recv $fd_a]
        set out_a [raft_accept $listen_a]
        set out_b [raft_accept $listen_b]
        assert_match "HELLO *" [raft_recv $out_a]
        raft_send $out_a "HI $a_id $a_addr $cid"
        assert_match "HELLO *" [raft_recv $out_b]
        raft_send $out_b "HI $b_id $b_addr $cid"

        # A singleton C MEETs the node, which welcomes it and proposes its
        # NODE_JOIN to A. A doesn't answer.
        set fd_c [raft_connect_fake_node 127.0.0.1 $cport $c_id $c_addr $c_cid]
        raft_send $fd_c "MEET fresh"
        assert_equal "WELCOME" [raft_recv $fd_c]
        set propose [raft_recv_until $out_a "PROPOSE NODE_JOIN $c_id *"]

        # B becomes leader in term 2, more than 3x node-timeout later. The node
        # resends the NODE_JOIN to B.
        after 3500
        set fd_b [raft_connect_fake_node 127.0.0.1 $cport $b_id $b_addr $cid]
        raft_send $fd_b "AE $b_id 2 3 1 3 0 0"
        assert_equal $propose [raft_recv_until $out_b "PROPOSE NODE_JOIN *"]
        assert_equal 0 [count_log_message 0 "Expiring stale proposal NODE_JOIN"]

        foreach fd [list $fd_a $fd_b $fd_c $out_a $out_b] {close $fd}
    }
}

# The shard id of a node, from CLUSTER SHARDS on server id.
proc shard_of {id node_id} {
    foreach shard [R $id cluster shards] {
        foreach node [dict get $shard nodes] {
            if {[dict get $node id] eq $node_id} {return [dict get $shard id]}
        }
    }
}

test "Raft proto: a new leader uses its no-op as the retry index for inherited conflicts" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000}} {
        set self [R 0 CLUSTER MYID]
        set peer [string repeat a 40]
        set fd [raft_join_fake_follower $peer [string repeat b 40] yes]
        set last [raft_wait_for_fake_voters $fd 2]
        set epoch [dict get [cluster_get_node_by_id 0 $self] config_epoch]

        # The peer led term 2. We have its slot grant and FORGET, but have only
        # applied its no-op. The slot grant will make the FORGET fail on apply.
        set ae "AE $peer 2 $last 1 [expr {$last + 1}] 0 3\n2 NOOP "
        append ae "\n2 SLOT_CHANGE - 0 $self $epoch 0\n2 NODE_FORGET $self $epoch"
        raft_send $fd $ae
        raft_recv_until $fd "AE_ACK 2 1 [expr {$last + 3}] *"
        raft_send $fd "TIMEOUT_NOW 2"
        raft_recv_until $fd "VOTE_REQ $self 3 *"
        raft_send $fd "VOTE 3 1"
        set noop [raft_recv_until $fd "AE *\n3 NOOP*"]
        set noop_index [expr {$last + 4}]

        # The peer may already have applied the FORGET. It must wait for our
        # no-op, even if an unrelated entry follows it.
        R 0 CONFIG SET cluster-announce-hostname after-election.example
        set slot_change "SLOT_CHANGE - 0 $self $epoch 1"
        foreach {entry reason} [list $slot_change conflict "DEL_VOTER $peer" retry-after] {
            raft_send $fd "PROPOSE $entry"
            assert_equal "REJECT $reason $noop_index $entry" [raft_recv_until $fd "REJECT *"]
        }

        raft_reply_ae_ack $fd $noop 0
        raft_send $fd "PROPOSE $slot_change"
        raft_recv_until $fd "AE *\n3 $slot_change*"
        close $fd
    }
}

test "Raft proto: a quorum wait preserves all ten epoch retries for FORGET" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set node_id [R 0 CLUSTER MYID]
        set shard [shard_of 0 $node_id]
        set node_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=$shard"
        set leader [string repeat d 40]
        set leader_shard [string repeat b 40]
        set listen [raft_listen leader_port]
        set addr "127.0.0.1:[expr {$leader_port - 10000}]@$leader_port,,tls-port=0,shard-id=$leader_shard"
        set cid [CI 0 cluster_raft_cluster_id]
        set fd [raft_connect_fake_node 127.0.0.1 $cport $leader $addr $cid]
        raft_send $fd "MEET cluster"
        raft_recv_until $fd "ADD_ME*"
        raft_send $fd "AE $leader 1 0 0 2 0 2\n1 NODE_JOIN $leader $addr voter\n1 NODE_JOIN $node_id $node_addr voter"
        raft_recv_until $fd "AE_ACK *"
        set out [raft_accept $listen]
        raft_recv_until $out "HELLO *"
        raft_send $out "HI $leader $addr $cid"

        set rd [valkey_deferring_client]
        $rd CLUSTER FORGET $leader
        set entry "NODE_FORGET $leader 0"
        assert_equal "PROPOSE $entry" [raft_recv_until $out "PROPOSE NODE_FORGET *"]

        # FORGET waits for another voter to join, then retries at the same shard epoch.
        set peer [string repeat c 40]
        set peer_addr "127.0.0.1:9991@19991,,tls-port=0,shard-id=[string repeat e 40]"
        raft_send $out "REJECT retry-after 3 $entry"
        raft_send $fd "AE $leader 1 2 1 3 0 1\n1 NODE_JOIN $peer $peer_addr voter"
        assert_equal "PROPOSE $entry" [raft_recv_until $out "PROPOSE NODE_FORGET *"]

        # Index 4 moves the target to a shard with epoch 1. All ten retries remain.
        raft_send $out "REJECT conflict 4 $entry"
        raft_send $fd "AE $leader 1 3 1 4 0 1\n1 SET_REPLICA_OF $leader $leader_shard 0 $node_id $shard 0"
        set entry "NODE_FORGET $leader 1"
        for {set i 0} {$i < 10} {incr i} {
            assert_equal "PROPOSE $entry" [raft_recv_until $out "PROPOSE NODE_FORGET *"]
            raft_send $out "REJECT conflict 4 $entry"
        }
        assert_error "*stale shard epoch*" {$rd read}
        $rd close
        close $fd
        close $out
    }
}

# Two voters (the fake leader and us) and a learner, through index 3.
proc raft_join_fake_leader {} {
    set cport [expr {[srv 0 port] + 10000}]
    set self [R 0 CLUSTER MYID]
    set shard [shard_of 0 $self]
    set self_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=$shard"
    set leader [string repeat d 40]
    set leader_shard [string repeat b 40]
    set listen [raft_listen leader_port]
    set addr "127.0.0.1:[expr {$leader_port - 10000}]@$leader_port,,tls-port=0,shard-id=$leader_shard"
    set cid [CI 0 cluster_raft_cluster_id]
    set fd [raft_connect_fake_node 127.0.0.1 $cport $leader $addr $cid]
    raft_send $fd "MEET cluster"
    raft_recv_until $fd "ADD_ME*"
    set peer [string repeat c 40]
    set peer_shard [string repeat e 40]
    set peer_addr "127.0.0.1:9991@19991,,tls-port=0,shard-id=$peer_shard"
    set entries [list "1 NODE_JOIN $leader $addr voter" "1 NODE_JOIN $self $self_addr voter" \
                      "1 NODE_JOIN $peer $peer_addr learner"]
    raft_send $fd "AE $leader 1 0 0 3 0 3\n[join $entries \n]"
    raft_recv_until $fd "AE_ACK 1 1 3 *"
    set out [raft_accept $listen]
    raft_recv_until $out "HELLO *"
    raft_send $out "HI $leader $addr $cid"
    return [list $fd $out $leader $leader_shard $self $shard $peer $peer_shard]
}

foreach side {source target} {
    test "Raft proto: a stale SET_REPLICA_OF rebuilds the $side shard fields" {
        start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000}} {
            lassign [raft_join_fake_leader] fd out leader leader_shard self shard peer peer_shard
            set rd [valkey_deferring_client]
            $rd CLUSTER REPLICATE $peer
            set original "SET_REPLICA_OF $self $shard 0 $peer $peer_shard 0"
            assert_equal "PROPOSE $original" [raft_recv_until $out "PROPOSE SET_REPLICA_OF *"]
            raft_send $fd "REJECT conflict 4 $original"

            if {$side eq "source"} {
                # A concurrent REPLICATE moved us into the leader's shard.
                set change "SET_REPLICA_OF $self $shard 0 $leader $leader_shard 0"
                set rebuilt "SET_REPLICA_OF $self $leader_shard 1 $peer $peer_shard 0"
            } else {
                # Another replica joined the requested primary's shard.
                set change "SET_REPLICA_OF $leader $leader_shard 0 $peer $peer_shard 0"
                set rebuilt "SET_REPLICA_OF $self $shard 0 $peer $peer_shard 1"
            }
            raft_send $fd "AE $leader 1 3 1 4 0 1\n1 $change"
            assert_equal "PROPOSE $rebuilt" [raft_recv_until $out "PROPOSE SET_REPLICA_OF *"]
            raft_send $fd "AE $leader 1 4 1 5 0 1\n1 $rebuilt"
            assert_equal OK [$rd read]
            assert_equal $peer [dict get [cluster_get_myself 0] slaveof]
            assert_equal $peer_shard [shard_of 0 $self]
            $rd close
            close $fd
            close $out
        }
    }
}

test "Raft proto: a stale SET_REPLICA_OF fails if the requested primary was forgotten" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000}} {
        lassign [raft_join_fake_leader] fd out leader leader_shard self shard peer peer_shard
        raft_send $fd "AE $leader 1 3 1 4 0 1\n1 SET_REPLICA_OF $self $shard 0 $leader $leader_shard 0"
        raft_recv_until $fd "AE_ACK 1 1 4 *"

        set rd [valkey_deferring_client]
        $rd CLUSTER REPLICATE $peer
        set original "SET_REPLICA_OF $self $leader_shard 1 $peer $peer_shard 0"
        assert_equal "PROPOSE $original" [raft_recv_until $out "PROPOSE SET_REPLICA_OF *"]
        raft_send $fd "REJECT conflict 5 $original"
        raft_send $fd "AE $leader 1 4 1 5 0 1\n1 NODE_FORGET $peer 0"
        assert_error "*Unknown node $peer*" {$rd read}
        assert_equal $leader [dict get [cluster_get_myself 0] slaveof]
        $rd close
        close $fd
        close $out
    }
}

test "Raft proto: a stale FORGET leaves slot ownership validation to the leader" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000}} {
        lassign [raft_join_fake_leader] fd out leader leader_shard self shard peer peer_shard
        raft_send $fd "AE $leader 1 3 1 4 0 1\n1 SET_REPLICA_OF $peer $peer_shard 0 $leader $leader_shard 0"
        raft_recv_until $fd "AE_ACK 1 1 4 *"

        set rd [valkey_deferring_client]
        $rd CLUSTER FORGET $peer
        set original "NODE_FORGET $peer 1"
        assert_equal "PROPOSE $original" [raft_recv_until $out "PROPOSE NODE_FORGET *"]
        raft_send $fd "REJECT conflict 5 $original"

        # The replica became a primary and acquired a slot before the retry.
        set promote "SET_REPLICA_OF $peer $leader_shard 1 - [string repeat f 40] 0"
        raft_send $fd "AE $leader 1 4 1 6 0 2\n1 $promote\n1 SLOT_CHANGE - 0 $peer 1 3"
        assert_equal "PROPOSE $original" [raft_recv_until $out "PROPOSE NODE_FORGET *"]
        raft_send $fd "REJECT rejected 6 $original"
        assert_error "*proposal rejected by raft leader*" {$rd read}
        assert_equal 3 [dict get [cluster_get_node_by_id 0 $peer] slots]
        $rd close
        close $fd
        close $out
    }
}

test "Raft proto: a recovered primary cancels stale automatic failover but FORCE can retry" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000 cluster-replica-no-failover no cluster-replica-validity-factor 0}} {
        lassign [raft_join_fake_leader] fd out leader leader_shard self shard peer peer_shard
        raft_send $out "AE $leader 1 3 1 5 0 2\n1 SET_REPLICA_OF $self $shard 0 $peer $peer_shard 0\n1 NODE_FAIL $peer"
        set entry "FAILOVER $self $peer $peer_shard 1"
        assert_equal "PROPOSE $entry" [raft_recv_until $out "PROPOSE FAILOVER *"]
        raft_send $fd "REJECT conflict 6 $entry"
        raft_send $fd "AE $leader 1 5 1 7 0 2\n1 SET_REPLICA_OF $leader $leader_shard 0 $peer $peer_shard 1\n1 NODE_RECOVER $peer"
        raft_recv_until $fd "AE_ACK 1 1 7 *"

        # Only FORCE should propose at epoch 2. A retry of the automatic
        # failover would leave an extra proposal at epoch 2 on the link.
        set rd [valkey_deferring_client]
        $rd CLUSTER FAILOVER FORCE
        set entry "FAILOVER $self $peer $peer_shard 2"
        assert_equal "PROPOSE $entry" [raft_recv_until $out "PROPOSE *"]
        raft_send $fd "REJECT conflict 8 $entry"
        raft_send $fd "AE $leader 1 7 1 8 0 1\n1 SET_REPLICA_OF $leader $peer_shard 2 - [string repeat f 40] 0"
        set entry "FAILOVER $self $peer $peer_shard 3"
        assert_equal "PROPOSE $entry" [raft_recv_until $out "PROPOSE *"]
        raft_send $fd "AE $leader 1 8 1 9 0 1\n1 $entry"
        assert_equal OK [$rd read]
        $rd close
        close $fd
        close $out
    }
}

test "Raft proto: a stale SLOT_CHANGE rechecks the original command and ranges" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000}} {
        lassign [raft_join_fake_leader] fd out leader leader_shard self shard peer
        raft_send $fd "AE $leader 1 3 1 5 0 2\n1 SLOT_CHANGE - 0 $leader 0 0\n1 SLOT_CHANGE - 0 $self 0 1-2"
        raft_recv_until $fd "AE_ACK 1 1 5 *"

        # DELSLOTSRANGE initially filters out slot 0, owned by the leader.
        # ADDSLOTS and SETSLOT produce identical proposals for slot 3.
        set del [valkey_deferring_client]
        set add [valkey_deferring_client]
        set assign [valkey_deferring_client]
        $del CLUSTER DELSLOTSRANGE 0 1
        set entry "SLOT_CHANGE $self 0 - 0 1"
        assert_equal "PROPOSE $entry" [raft_recv_until $out "PROPOSE SLOT_CHANGE *"]
        raft_send $out "REJECT conflict 7 $entry"
        set entry "SLOT_CHANGE - 0 $self 0 3"
        foreach cmd [list [list $add CLUSTER ADDSLOTS 3] [list $assign CLUSTER SETSLOT 3 NODE $self]] {
            {*}$cmd
            assert_equal "PROPOSE $entry" [raft_recv_until $out "PROPOSE SLOT_CHANGE *"]
            raft_send $out "REJECT conflict 7 $entry"
        }

        # A forgotten target must not turn this assignment into a deletion.
        set move [valkey_deferring_client]
        $move CLUSTER SETSLOT 2 NODE $peer
        set entry "SLOT_CHANGE $self 0 $peer 0 2"
        assert_equal "PROPOSE $entry" [raft_recv_until $out "PROPOSE SLOT_CHANGE *"]
        raft_send $out "REJECT conflict 8 $entry"

        # The leader gives us slot 0, joins our shard and grants us slot 3.
        set entries [list "1 SLOT_CHANGE $leader 0 $self 0 0" \
                          "1 SET_REPLICA_OF $leader $leader_shard 0 $self $shard 0" \
                          "1 NODE_FORGET $peer 0" \
                          "1 SLOT_CHANGE - 0 $self 1 3"]
        raft_send $fd "AE $leader 1 5 1 9 0 4\n[join $entries \n]"
        set remove "SLOT_CHANGE $self 1 - 0 0-1"
        set unchanged "SLOT_CHANGE $self 1 $self 1 3"
        assert_equal "PROPOSE $remove" [raft_recv_until $out "PROPOSE SLOT_CHANGE *"]
        assert_equal "PROPOSE $unchanged" [raft_recv_until $out "PROPOSE SLOT_CHANGE *"]
        # An older reply matching the rebuilt payload cannot confirm it.
        raft_send $fd "UNCHANGED 5 $unchanged"
        raft_send $fd "AE $leader 1 9 1 10 0 1\n1 $remove"
        assert_error "*Slot 3 is already busy*" {$add read}
        assert_error "*Unknown node*" {$move read}
        assert_equal OK [$del read]
        assert_equal 1 [s 0 blocked_clients]
        raft_send $out "UNCHANGED 9 $unchanged"
        assert_equal OK [$assign read]
        assert_equal {2-3} [dict get [cluster_get_myself 0] slots]
        foreach c [list $add $assign $del $move] {$c close}
        close $fd
        close $out
    }
}

test "Raft proto: a stale FLUSHSLOTS only unassigns original slots we still own" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000}} {
        lassign [raft_join_fake_leader] fd out leader leader_shard self shard peer peer_shard
        raft_send $fd "AE $leader 1 3 1 5 0 2\n1 SLOT_CHANGE - 0 $leader 0 0\n1 SLOT_CHANGE - 0 $self 0 1-2"
        raft_recv_until $fd "AE_ACK 1 1 5 *"

        set rd [valkey_deferring_client]
        $rd CLUSTER FLUSHSLOTS
        set original "SLOT_CHANGE $self 0 - 0 1-2"
        assert_equal "PROPOSE $original" [raft_recv_until $out "PROPOSE SLOT_CHANGE *"]
        raft_send $fd "REJECT conflict 8 $original"

        # We lost slot 1 and gained slot 3 before a new replica bumped our shard epoch.
        set entries [list "1 SLOT_CHANGE $self 0 $leader 0 1" \
                          "1 SLOT_CHANGE - 0 $self 0 3" \
                          "1 SET_REPLICA_OF $peer $peer_shard 0 $self $shard 0"]
        raft_send $fd "AE $leader 1 5 1 8 0 3\n[join $entries \n]"
        set rebuilt "SLOT_CHANGE $self 1 - 0 2"
        assert_equal "PROPOSE $rebuilt" [raft_recv_until $out "PROPOSE SLOT_CHANGE *"]
        raft_send $fd "AE $leader 1 8 1 9 0 1\n1 $rebuilt"
        assert_equal OK [$rd read]
        assert_equal 3 [dict get [cluster_get_myself 0] slots]
        assert_equal {0-1} [dict get [cluster_get_node_by_id 0 $leader] slots]
        $rd close
        close $fd
        close $out
    }
}

test "Raft proto: SET_REPLICA_OF follows a target that became a replica in its shard" {
    # Entries applied in this order by a follower: the target X of a
    # SET_REPLICA_OF fails over before it's applied, so the node replicates
    # X's new primary. Later X moves to another shard, so a SET_REPLICA_OF
    # with X's old shard is rejected.
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set node_id [R 0 CLUSTER MYID]
        set node_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat a 40]"
        set a_id [string repeat "1" 40]
        set a_addr "127.0.0.1:9991@19991,,tls-port=0,shard-id=[string repeat b 40]"
        # Fake learners, each in its own shard: X in shard sx, and so on.
        foreach n {x y z w q} id {7 8 6 5 4} sh {c d e f 9} port {9992 9993 9994 9995 9996} {
            set ${n}_id [string repeat $id 40]
            set s$n [string repeat $sh 40]
            set ${n}_addr "127.0.0.1:$port@1$port,,tls-port=0,shard-id=[set s$n]"
        }

        set cid [CI 0 cluster_raft_cluster_id]
        set fd [raft_connect_fake_node 127.0.0.1 $cport $a_id $a_addr $cid]
        raft_send $fd "MEET cluster"
        assert_match "ADD_ME*" [raft_recv $fd]
        set entries [list \
            "1 NODE_JOIN $a_id $a_addr voter" \
            "1 NODE_JOIN $node_id $node_addr voter"]
        foreach n {x y z w q} {
            lappend entries "1 NODE_JOIN [set ${n}_id] [set ${n}_addr] learner"
        }
        lappend entries \
            "1 SET_REPLICA_OF $y_id $sy 0 $x_id $sx 0" \
            "1 FAILOVER $y_id $x_id $sx 1" \
            "1 SET_REPLICA_OF $z_id $sz 0 $x_id $sx 2" \
            "1 SET_REPLICA_OF $x_id $sx 3 $w_id $sw 0" \
            "1 SET_REPLICA_OF $q_id $sq 0 $x_id $sx 4"
        set n [llength $entries]
        raft_send $fd "AE $a_id 1 0 0 $n 0 $n\n[join $entries \n]"
        assert_match "AE_ACK *" [raft_recv $fd]

        # Z replicates Y, which took over from X in shard sx.
        assert_equal $y_id [dict get [cluster_get_node_by_id 0 $z_id] slaveof]
        assert_equal $sx [shard_of 0 $z_id]
        # Q is still a primary in its own shard: X moved to shard sw.
        assert_equal $w_id [dict get [cluster_get_node_by_id 0 $x_id] slaveof]
        assert_equal $sw [shard_of 0 $x_id]
        assert_equal - [dict get [cluster_get_node_by_id 0 $q_id] slaveof]
        assert_equal $sq [shard_of 0 $q_id]
        close $fd
    }
}

test "Raft proto: one applied entry completes identical proposals" {
    # Two clients send the same slot change to a follower. The leader's entry
    # for the first one completes both, since it isn't older than either.
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set node_id [R 0 CLUSTER MYID]
        set node_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat a 40]"
        set a_id [string repeat "d" 40]
        set listen_a [raft_listen a_cport]
        set a_addr "127.0.0.1:[expr {$a_cport - 10000}]@$a_cport,,tls-port=0,shard-id=[string repeat b 40]"

        # A forms a 2-node cluster and leads it.
        set cid [CI 0 cluster_raft_cluster_id]
        set fd_a [raft_connect_fake_node 127.0.0.1 $cport $a_id $a_addr $cid]
        raft_send $fd_a "MEET cluster"
        assert_match "ADD_ME*" [raft_recv $fd_a]
        raft_send $fd_a "AE $a_id 1 0 0 2 0 2\n1 NODE_JOIN $a_id $a_addr voter\n1 NODE_JOIN $node_id $node_addr voter"
        assert_match "AE_ACK *" [raft_recv $fd_a]
        set out_a [raft_accept $listen_a]
        assert_match "HELLO *" [raft_recv $out_a]
        raft_send $out_a "HI $a_id $a_addr $cid"

        set rd [valkey_deferring_client]
        $rd cluster addslots 0
        set propose [raft_recv_until $out_a "PROPOSE SLOT_CHANGE *"]
        set rd2 [valkey_deferring_client]
        $rd2 cluster addslots 0
        assert_equal $propose [raft_recv_until $out_a "PROPOSE SLOT_CHANGE *"]

        set entry [string range $propose [string length "PROPOSE "] end]
        raft_send $fd_a "AE $a_id 1 2 1 3 0 1\n1 $entry"
        assert_equal {OK} [$rd read]
        assert_equal {OK} [$rd2 read]

        $rd close
        $rd2 close
        foreach fd [list $fd_a $out_a] {close $fd}
    }
}

test "Raft proto: a late UNCHANGED doesn't complete a later identical proposal" {
    # P1 completes when its entry is applied. The slot moves away and back,
    # and P2 asks for the same change. A late UNCHANGED for P1 describes the
    # state before P2 was made, so it doesn't complete P2.
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set node_id [R 0 CLUSTER MYID]
        set node_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat a 40]"
        set a_id [string repeat "d" 40]
        set listen_a [raft_listen a_cport]
        set a_addr "127.0.0.1:[expr {$a_cport - 10000}]@$a_cport,,tls-port=0,shard-id=[string repeat b 40]"

        # A forms a 2-node cluster and leads it.
        set cid [CI 0 cluster_raft_cluster_id]
        set fd_a [raft_connect_fake_node 127.0.0.1 $cport $a_id $a_addr $cid]
        raft_send $fd_a "MEET cluster"
        assert_match "ADD_ME*" [raft_recv $fd_a]
        raft_send $fd_a "AE $a_id 1 0 0 2 0 2\n1 NODE_JOIN $a_id $a_addr voter\n1 NODE_JOIN $node_id $node_addr voter"
        assert_match "AE_ACK *" [raft_recv $fd_a]
        set out_a [raft_accept $listen_a]
        assert_match "HELLO *" [raft_recv $out_a]
        raft_send $out_a "HI $a_id $a_addr $cid"

        # P1 is committed at index 3. Then the slot moves to A and back.
        set rd [valkey_deferring_client]
        $rd cluster addslots 0
        set propose [raft_recv_until $out_a "PROPOSE SLOT_CHANGE *"]
        set entry [string range $propose [string length "PROPOSE "] end]
        raft_send $fd_a "AE $a_id 1 2 1 3 0 1\n1 $entry"
        assert_equal {OK} [$rd read]
        set epoch [lindex [split $entry " "] 4]
        raft_send $fd_a "AE $a_id 1 3 1 5 0 2\n1 SLOT_CHANGE $node_id $epoch $a_id 0 0\n1 SLOT_CHANGE $a_id 0 - 0 0"
        wait_for_condition 50 100 {
            [CI 0 cluster_raft_last_applied] == 5
        } else {
            fail "entries 4 and 5 not applied"
        }

        # P2 asks for the same change, then the late UNCHANGED for P1 arrives.
        $rd cluster addslots 0
        assert_equal $propose [raft_recv_until $out_a "PROPOSE SLOT_CHANGE *"]
        raft_send $out_a "UNCHANGED 3 $entry"
        after 200
        wait_for_blocked_client
        assert_equal {} [lindex [R 0 cluster slots] 0]

        # Its own entry completes it.
        raft_send $fd_a "AE $a_id 1 5 1 6 0 1\n1 $entry"
        assert_equal {OK} [$rd read]
        $rd close
        foreach fd [list $fd_a $out_a] {close $fd}
    }
}

test "Raft proto: a proposal the leader says is unchanged completes once applied up to its index" {
    # The node proposes a slot change that the leader has already committed
    # but the node hasn't applied yet. The leader replies UNCHANGED with its
    # last applied index. The node replies OK only after applying that far,
    # so the client sees the change on the node it sent the command to.
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set node_id [R 0 CLUSTER MYID]
        set node_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat a 40]"
        set a_id [string repeat "d" 40]
        set listen_a [raft_listen a_cport]
        set a_addr "127.0.0.1:[expr {$a_cport - 10000}]@$a_cport,,tls-port=0,shard-id=[string repeat b 40]"

        # A forms a 2-node cluster and leads it.
        set cid [CI 0 cluster_raft_cluster_id]
        set fd_a [raft_connect_fake_node 127.0.0.1 $cport $a_id $a_addr $cid]
        raft_send $fd_a "MEET cluster"
        assert_match "ADD_ME*" [raft_recv $fd_a]
        raft_send $fd_a "AE $a_id 1 0 0 2 0 2\n1 NODE_JOIN $a_id $a_addr voter\n1 NODE_JOIN $node_id $node_addr voter"
        assert_match "AE_ACK *" [raft_recv $fd_a]
        set out_a [raft_accept $listen_a]
        assert_match "HELLO *" [raft_recv $out_a]
        raft_send $out_a "HI $a_id $a_addr $cid"

        # The node proposes slot 0 to itself.
        set rd [valkey_deferring_client]
        $rd cluster addslots 0
        set propose [raft_recv_until $out_a "PROPOSE SLOT_CHANGE *"]
        set entry [string range $propose [string length "PROPOSE "] end]

        # A says it's unchanged as of index 3, which the node doesn't have.
        raft_send $out_a "UNCHANGED 3 $entry"
        after 200
        wait_for_blocked_client
        assert_equal {} [lindex [R 0 cluster slots] 0]

        # An identical proposal made after the UNCHANGED reply. The identical
        # entry at index 3 is older, so it can't be this proposal's own entry.
        set rd2 [valkey_deferring_client]
        $rd2 cluster addslots 0
        assert_equal $propose [raft_recv_until $out_a "PROPOSE SLOT_CHANGE *"]

        # Index 3 is the identical entry, index 4 moves the slot to A. The
        # first proposal completes, the second one waits for its own entry.
        set epoch [lindex [split $entry " "] 4]
        set to_a "SLOT_CHANGE $node_id $epoch $a_id 0 0"
        raft_send $fd_a "AE $a_id 1 2 1 4 0 2\n1 $entry\n1 $to_a"
        assert_equal {OK} [$rd read]
        assert_equal $a_id [lindex [R 0 cluster slots] 0 2 2]
        assert_equal 1 [s blocked_clients]

        # Its own entry at index 5 completes it.
        raft_send $fd_a "AE $a_id 1 4 1 5 0 1\n1 $entry"
        assert_equal {OK} [$rd2 read]
        assert_equal $node_id [lindex [R 0 cluster slots] 0 2 2]

        # A slot out of range is also rejected when applying.
        raft_send $fd_a "AE $a_id 1 5 1 6 0 1\n1 SLOT_CHANGE - 0 $a_id 0 16384"
        wait_for_condition 50 10 {
            [CI 0 cluster_raft_last_applied] == 6
        } else {
            fail "entry 6 not applied"
        }
        assert_equal 1 [CI 0 cluster_slots_assigned]

        $rd close
        $rd2 close
        foreach fd [list $fd_a $out_a] {close $fd}

        # After a reset, A forms a new cluster with the node, with a shorter
        # log. The UNCHANGED index from the old cluster no longer matters.
        R 0 cluster reset hard
        set node_id [R 0 CLUSTER MYID]
        set cid [CI 0 cluster_raft_cluster_id]
        set listen_a [raft_listen a_cport]
        set a_addr "127.0.0.1:[expr {$a_cport - 10000}]@$a_cport,,tls-port=0,shard-id=[string repeat b 40]"
        set fd_a [raft_connect_fake_node 127.0.0.1 $cport $a_id $a_addr $cid]
        raft_send $fd_a "MEET cluster"
        assert_match "ADD_ME*" [raft_recv $fd_a]
        raft_send $fd_a "AE $a_id 1 0 0 2 0 2\n1 NODE_JOIN $a_id $a_addr voter\n1 NODE_JOIN $node_id $node_addr voter"
        assert_match "AE_ACK *" [raft_recv $fd_a]
        set out_a [raft_accept $listen_a]
        assert_match "HELLO *" [raft_recv $out_a]
        raft_send $out_a "HI $a_id $a_addr $cid"
        set rd [valkey_deferring_client]
        $rd cluster addslots 0
        set propose [raft_recv_until $out_a "PROPOSE SLOT_CHANGE *"]
        raft_send $fd_a "AE $a_id 1 2 1 3 0 1\n1 [string range $propose [string length "PROPOSE "] end]"
        assert_equal OK [$rd read]
        $rd close
        foreach fd [list $fd_a $out_a] {close $fd}
    }
}

test "Raft proto: the leader answers UNCHANGED only after a quorum acks a later AE" {
    # ReadIndex: before answering without an entry, the leader confirms that
    # it's still the leader, by waiting until a quorum has acked an AE sent
    # after the proposal arrived. AE carries a round, which AE_ACK echoes.
    # A long node timeout keeps heartbeats seconds apart, so the first AE
    # after a proposal is the one it triggers.
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 20000}} {
        set node_id [R 0 CLUSTER MYID]
        set f_id [string repeat "f" 40]
        R 0 cluster addslots 0 1
        set learner [raft_join_fake_follower [string repeat "c" 40] [string repeat "8" 40] no]
        set fd [raft_join_fake_follower $f_id [string repeat "9" 40] yes]
        set last [raft_wait_for_fake_voters $fd 2]
        set commit [CI 0 cluster_raft_commit_index]
        set term [CI 0 cluster_raft_current_term]

        # F forwards a SETSLOT NODE for the current owner. The leader sends an
        # AE with a new round.
        set entry "SLOT_CHANGE $node_id 1 $node_id 1 0"
        raft_send $fd "PROPOSE $entry"
        set round [lindex [raft_ae_header [raft_recv_until $fd "AE *"]] 6]

        # Queue a second request in a later round. Even an ACK of that round
        # from the learner leaves both requests pending.
        set next_entry "SLOT_CHANGE $node_id 1 $node_id 1 1"
        raft_send $fd "PROPOSE $next_entry"
        set next_round [lindex [raft_ae_header [raft_recv_until $fd "AE *"]] 6]
        assert {$next_round > $round}
        set invalid "PROPOSE SLOT_CHANGE $node_id 1 $node_id 1 16384"
        raft_send $learner "AE_ACK $term 1 $last $next_round 0"
        raft_send $learner $invalid
        raft_recv_until $learner "REJECT *"

        # An ACK of an older round doesn't confirm it. A malformed proposal
        # follows, which gets REJECT right away. If the ACK had confirmed
        # the read, UNCHANGED would come first on the same link.
        raft_send $fd "AE_ACK $term 1 $last [expr {$round - 1}] 0"
        raft_send $fd $invalid
        while {![string match "REJECT *" [set msg [raft_recv $fd]]]} {
            assert_no_match "UNCHANGED *" $msg
        }

        # Each voter ACK releases only the requests up to its round.
        raft_send $fd "AE_ACK $term 1 $last $round 0"
        assert_equal "UNCHANGED $commit $entry" [raft_recv_until $fd "UNCHANGED *"]
        raft_send $fd $invalid
        while {![string match "REJECT *" [set msg [raft_recv $fd]]]} {
            assert_no_match "UNCHANGED *" $msg
        }
        raft_send $fd "AE_ACK $term 1 $last $next_round 0"
        assert_equal "UNCHANGED $commit $next_entry" [raft_recv_until $fd "UNCHANGED *"]
        assert_equal $commit [CI 0 cluster_raft_commit_index]
        close $learner
        close $fd
    }
}

test "Raft proto: one voter ACK confirms two reads in order while another voter lags" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 20000}} {
        set leader [R 0 CLUSTER MYID]
        R 0 cluster addslots 0 1
        # Hold the lagging peer's ACK until the other peer becomes a voter.
        set lagging [raft_join_fake_follower [string repeat "b" 40] [string repeat "9" 40] auto 0]
        set voter [raft_join_fake_follower [string repeat "a" 40] [string repeat "8" 40] auto]
        set last [raft_wait_for_fake_voters $voter 2]
        raft_ack_until $lagging $last
        set commit [raft_wait_for_fake_voters $voter 3]

        # The REJECT marks when the leader has received each read. Wait for
        # a broadcast after it before proposing the next read.
        set invalid "PROPOSE SLOT_CHANGE $leader 1 $leader 1 16384"
        set expected {}
        foreach slot {0 1} {
            set entry "SLOT_CHANGE $leader 1 $leader 1 $slot"
            lappend expected "UNCHANGED $commit $entry"
            puts -nonewline $voter "[raft_msg "PROPOSE $entry"][raft_msg $invalid]"
            flush $voter
            while {![string match "REJECT *" [set msg [raft_recv $voter]]]} {
                assert_no_match "UNCHANGED *" $msg
            }
            set ae [raft_recv_until $voter "AE *"]
        }

        # Only the up-to-date voter ACKs, and only once, for the later round.
        raft_reply_ae_ack $voter $ae 0
        foreach reply $expected {
            assert_equal $reply [raft_recv_until $voter "UNCHANGED *"]
        }
        close $voter
        close $lagging
    }
}

test "Raft proto: a read confirmed by the ACK that commits a change isn't unchanged" {
    # The ACK that confirms the read also commits a change appended after
    # it. The leader decides again before applying that change, and since it
    # hasn't applied its whole log, it appends the proposal.
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 20000}} {
        set node_id [R 0 CLUSTER MYID]
        set f_id [string repeat "f" 40]
        R 0 cluster addslots 0
        set fd [raft_join_fake_follower $f_id [string repeat "9" 40] yes]
        set last [raft_wait_for_fake_voters $fd 2]
        set term [CI 0 cluster_raft_current_term]

        # F forwards a SETSLOT NODE for the current owner, then a change of
        # slot 0 to F, which is appended.
        set entry "SLOT_CHANGE $node_id 1 $node_id 1 0"
        raft_send $fd "PROPOSE $entry"
        raft_recv_until $fd "AE *"
        raft_send $fd "PROPOSE SLOT_CHANGE $node_id 1 $f_id 0 0"
        while {![string match "*SLOT_CHANGE $node_id 1 $f_id 0 0*" [set ae [raft_recv_until $fd "AE *"]]]} {}
        set round [lindex [raft_ae_header $ae] 6]

        # One ACK confirms the read and commits the change. The proposal is
        # appended instead of answered with UNCHANGED.
        raft_send $fd "AE_ACK $term 1 [expr {$last + 1}] $round 0"
        while {![string match "*\n* $entry*" [set msg [raft_recv $fd]]]} {
            assert_no_match "UNCHANGED *" $msg
        }
        assert_equal [expr {$last + 1}] [CI 0 cluster_raft_commit_index]
        assert_equal $f_id [dict get [cluster_get_node_by_id 0 $f_id] id]
        assert_equal 0 [dict get [cluster_get_node_by_id 0 $f_id] slots]
        close $fd
    }
}

test "Raft proto: the leader completes its proposal only with its own entry" {
    # A follower forwards the same slot change that a client later sends to
    # the leader, and an entry that changes it comes in between. Committing
    # the follower's entry doesn't complete the client's proposal.
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 20000}} {
        set node_id [R 0 CLUSTER MYID]
        set f_id [string repeat "f" 40]
        R 0 cluster addslots 0
        set fd [raft_join_fake_follower $f_id [string repeat "9" 40] yes]
        set last [raft_wait_for_fake_voters $fd 2]
        set term [CI 0 cluster_raft_current_term]

        # F proposes slot 1 to the node, then to F. Then a client proposes
        # slot 1 to the node, which is the same as F's first entry.
        set entry "SLOT_CHANGE - 0 $node_id 0 1"
        raft_send $fd "PROPOSE $entry"
        raft_send $fd "PROPOSE SLOT_CHANGE - 0 $f_id 0 1"
        while {![string match "*SLOT_CHANGE - 0 $f_id 0 1*" [raft_recv_until $fd "AE *"]]} {}
        set rd [valkey_deferring_client]
        $rd cluster addslots 1
        set ae [raft_recv_until $fd "AE *"]
        assert_equal "1 $entry" [lindex [split $ae "\n"] 1]

        # Committing F's entries doesn't complete it.
        raft_send $fd "AE_ACK $term 1 [expr {$last + 2}] 0 0"
        wait_for_condition 50 100 {
            [CI 0 cluster_raft_last_applied] == $last + 2
        } else {
            fail "F's entries weren't applied"
        }
        assert_equal 1 [dict get [cluster_get_node_by_id 0 $f_id] slots]
        assert_equal 1 [s blocked_clients]

        # Its own entry does.
        raft_send $fd "AE_ACK $term 1 [expr {$last + 3}] 0 0"
        assert_equal OK [$rd read]
        $rd close
        close $fd
    }
}

test "Raft proto: a proposal completes after its leader's log tail is replaced" {
    # The leader's proposal counts its uncommitted log tail in min_index. A
    # new leader replaces that tail and commits the same change at a lower
    # index, which completes the proposal.
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 20000}} {
        set node_id [R 0 CLUSTER MYID]
        set f_id [string repeat "f" 40]
        R 0 cluster addslots 0
        set fd [raft_join_fake_follower $f_id [string repeat "9" 40] yes]
        set last [raft_wait_for_fake_voters $fd 2]
        set term [CI 0 cluster_raft_current_term]

        # Slots 1 and 2 are appended, but not committed.
        set rd1 [valkey_deferring_client]
        $rd1 cluster addslots 1
        set rd2 [valkey_deferring_client]
        $rd2 cluster addslots 2
        while {![info exists entry2]} {
            foreach line [split [raft_recv_until $fd "AE *"] "\n"] {
                if {[regexp {^[0-9]+ (SLOT_CHANGE .* ([12]))$} $line -> e slot]} {set entry$slot $e}
            }
        }

        # F wins a later term and commits slot 2 in place of slot 1.
        set new_term [expr {$term + 1}]
        raft_send $fd "AE $f_id $new_term $last $term [expr {$last + 1}] 0 1\n$new_term $entry2"
        assert_equal OK [$rd2 read]
        assert_equal 1 [s blocked_clients]

        # Then slot 1, so that no proposal is left pending.
        raft_send $fd "AE $f_id $new_term [expr {$last + 1}] $new_term [expr {$last + 2}] 0 1\n$new_term $entry1"
        assert_equal OK [$rd1 read]
        $rd1 close
        $rd2 close
        close $fd
    }
}

test "Raft proto: the leader doesn't append a slot change that changes nothing" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set node_id [R 0 CLUSTER MYID]
        set f_id [string repeat "f" 40]
        set f_shard [string repeat "9" 40]
        set fd [raft_join_fake_follower $f_id $f_shard]
        R 0 cluster addslots 0
        wait_for_condition 50 100 {
            [lindex [R 0 cluster slots] 0 0] eq 0
        } else {
            fail "slot 0 not assigned"
        }
        set last [CI 0 cluster_raft_last_applied]

        # A forwarded SETSLOT NODE for the current owner gets UNCHANGED with
        # the leader's last applied index, and nothing is appended.
        set entry "SLOT_CHANGE $node_id 1 $node_id 1 0"
        raft_send $fd "PROPOSE $entry"
        set reply [raft_recv_until $fd "UNCHANGED *"]
        assert_equal "UNCHANGED $last $entry" $reply

        # One with a slot out of range is rejected, also after an unchanged one.
        foreach ranges {16384 {0 16384}} {
            set entry "SLOT_CHANGE $node_id 1 $node_id 1 $ranges"
            raft_send $fd "PROPOSE $entry"
            assert_equal "REJECT rejected $last $entry" [raft_recv_until $fd "REJECT *"]
        }
        after 100
        assert_equal $last [CI 0 cluster_raft_commit_index]
        close $fd
    }
}

# --------------------------------------------------------------------------
# Shard epoch: stale proposal rejection tests (parameterized).
# These verify that the leader rejects stale proposals BEFORE appending
# to the raft log (commit index unchanged, cluster state unchanged).
# --------------------------------------------------------------------------

start_cluster 1 1 {overrides {cluster-protocol raft cluster-voter yes cluster-node-timeout 2000 loglevel debug}} {
    set node_id [R 0 CLUSTER MYID]
    set node1_id [R 1 CLUSTER MYID]
    set port [srv 0 port]
    set cport [expr {$port + 10000}]

    # Extract shard-id of r0 from CLUSTER SHARDS output.
    set node0_shard ""
    set shards [R 0 CLUSTER SHARDS]
    foreach shard $shards {
        foreach node [dict get $shard nodes] {
            if {[dict get $node id] eq $node_id} {
                set node0_shard [dict get $shard id]
            }
        }
    }
    assert {$node0_shard ne ""}

    set fake_id [string repeat "f" 40]
    set fake_addr "127.0.0.1:9999@19999,,tls-port=0,shard-id=[string repeat e 40]"

    # Each entry: {entry_type propose_msg state_check}
    set stale_proposals [list \
        [list "SLOT_CHANGE" "PROPOSE SLOT_CHANGE $node_id 50 $node1_id 0 0-100" {
            assert_equal 16384 [CI 0 cluster_slots_assigned]
        }] \
        [list "FAILOVER" "PROPOSE FAILOVER $node1_id $node_id $node0_shard 50" {
            set nodes [R 0 CLUSTER NODES]
            assert_match "*$node_id*myself,master*" $nodes
            assert_equal 16384 [CI 0 cluster_slots_assigned]
        }] \
    ]

    foreach case $stale_proposals {
        lassign $case entry_type propose_msg state_check

        test "Raft shard epoch: stale $entry_type is rejected (pre-validation, no log append)" {
            # Record commit index before injection.
            set commit_before [CI 0 cluster_raft_commit_index]
            set loglines [count_log_lines 0]

            # Connect and inject stale PROPOSE.
            set cid [CI 0 cluster_raft_cluster_id]
            set fd [raft_connect_fake_node 127.0.0.1 $cport $fake_id $fake_addr $cid]
            raft_send $fd $propose_msg

            # Expect a REJECT message back from the leader.
            set entry [string range $propose_msg [string length "PROPOSE "] end]
            assert_equal "REJECT conflict $commit_before $entry" [raft_recv_until $fd "REJECT *"]

            # Verify rejection logged.
            wait_for_log_messages 0 {"*Leader pre-validation: rejecting*"} $loglines 1000 10

            # Verify log index unchanged (rejected at pre-validation).
            set commit_after [CI 0 cluster_raft_commit_index]
            assert_equal $commit_before $commit_after

            # Verify cluster state unchanged (stale proposal had no effect).
            eval $state_check

            close $fd
        }
    }

    # --------------------------------------------------------------------------
    # Wrong shard-id: proposals where the shard-id doesn't match the node's
    # actual shard are rejected at pre-validation.
    # --------------------------------------------------------------------------

    set wrong_shard [string repeat "1" 40]

    set wrong_shard_proposals [list \
        [list "FAILOVER" "PROPOSE FAILOVER $node1_id $node_id $wrong_shard 0"] \
        [list "SET_REPLICA_OF" "PROPOSE SET_REPLICA_OF $node1_id $node0_shard 1 $node_id $wrong_shard 0"] \
    ]

    foreach case $wrong_shard_proposals {
        lassign $case entry_type propose_msg

        test "Raft shard epoch: $entry_type with wrong shard-id is rejected at pre-validation" {
            set commit_before [CI 0 cluster_raft_commit_index]
            set loglines [count_log_lines 0]

            set cid [CI 0 cluster_raft_cluster_id]
            set fd [raft_connect_fake_node 127.0.0.1 $cport $fake_id $fake_addr $cid]
            raft_send $fd $propose_msg

            # Expect a REJECT message back from the leader, after REMOVED since
            # the fake node has our cluster ID but isn't a member.
            raft_recv_until $fd "REJECT *" 2000

            # Verify rejection logged.
            wait_for_log_messages 0 {"*Leader pre-validation: rejecting*"} $loglines 1000 10

            # Verify log index unchanged (rejected at pre-validation, shard epoch not bumped).
            set commit_after [CI 0 cluster_raft_commit_index]
            assert_equal $commit_before $commit_after

            close $fd
        }
    }

    # An invalid shard-id is rejected before it's used as a shard-id. A short
    # one used to be read past its end, and a promoting SET_REPLICA_OF with a
    # non-hex one was committed into the node's shard-id.
    set invalid_shard_proposals [list \
        [list "FAILOVER with a short shard-id" "PROPOSE FAILOVER $node1_id $node_id x 0"] \
        [list "SET_REPLICA_OF with a short shard-id" "PROPOSE SET_REPLICA_OF $node1_id x 0 - y 0"] \
        [list "SET_REPLICA_OF with a non-hex shard-id" \
            "PROPOSE SET_REPLICA_OF $node1_id [string repeat a 40] 0 - [string repeat X 40] 0"] \
    ]

    foreach case $invalid_shard_proposals {
        lassign $case desc propose_msg

        test "Raft shard epoch: $desc is rejected at pre-validation" {
            set commit_before [CI 0 cluster_raft_commit_index]
            set loglines [count_log_lines 0]

            set cid [CI 0 cluster_raft_cluster_id]
            set fd [raft_connect_fake_node 127.0.0.1 $cport $fake_id $fake_addr $cid]
            raft_send $fd $propose_msg
            if {[catch {raft_recv_until $fd "REJECT *" 2000} reply]} {
                fail "$desc wasn't rejected: $reply"
            }
            wait_for_log_messages 0 {"*Leader pre-validation: rejecting*"} $loglines 1000 10

            assert_equal $commit_before [CI 0 cluster_raft_commit_index]
            assert {[cluster_node_is_replica_of 0 $node1_id $node_id]}

            close $fd
        }
    }

    test "Raft shard epoch: uncommitted FAILOVER rejects a second proposal for the same epoch" {
        # Long timeout so the leader stays up while the replica cannot ACK.
        R 0 CONFIG SET cluster-node-timeout 30000
        pause_process [srv -1 pid]
        test_defer [list resume_process [srv -1 pid]]

        set applied_before [CI 0 cluster_raft_last_applied]
        set logs_before [CI 0 cluster_raft_log_entries]
        set commit_before [CI 0 cluster_raft_commit_index]
        set failover_index [expr {$applied_before + 1}]

        set failover_msg "PROPOSE FAILOVER $node1_id $node_id $node0_shard 1"
        set cid [CI 0 cluster_raft_cluster_id]
        set fd [raft_connect_fake_node 127.0.0.1 $cport $fake_id $fake_addr $cid]
        raft_send $fd $failover_msg

        wait_for_condition 50 100 {
            [CI 0 cluster_raft_log_entries] == [expr {$logs_before + 1}] &&
            [CI 0 cluster_raft_last_applied] == $applied_before
        } else {
            fail "first FAILOVER was not appended without applying"
        }
        assert_equal $commit_before [CI 0 cluster_raft_commit_index]

        # A later NODE_INFO must not move the index reported for this shard.
        R 0 CONFIG SET cluster-announce-hostname after-failover.example
        assert {[raft_inflight_count [srv 0 client] NODE_INFO] > 0}
        set logs_after [CI 0 cluster_raft_log_entries]
        foreach proposal [list $failover_msg "PROPOSE SLOT_CHANGE $node_id 1 $node1_id 1 0-100"] {
            raft_send $fd $proposal
            set entry [string range $proposal [string length "PROPOSE "] end]
            assert_equal "REJECT conflict $failover_index $entry" [raft_recv_until $fd "REJECT *"]
            assert_equal $logs_after [CI 0 cluster_raft_log_entries]
            assert_equal $applied_before [CI 0 cluster_raft_last_applied]
        }

        close $fd
    }
}

test "Raft proto: INSTALL_SNAPSHOT is not ACKed past the snapshot" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft}} {
        set cport [expr {[srv 0 port] + 10000}]
        set l0_id [string repeat "c" 40]
        set l0_addr "127.0.0.1:9994@19994,,tls-port=0,shard-id=[string repeat f 40]"
        set l1_id [string repeat "d" 40]
        set l1_addr "127.0.0.1:9995@19995,,tls-port=0,shard-id=[string repeat e 40]"
 
        # Leader in term 2 sends three noop entries and commits 1 of 3 entries in log
        set cid [CI 0 cluster_raft_cluster_id]
        set fd0 [raft_connect_fake_node 127.0.0.1 $cport $l0_id $l0_addr $cid]
        raft_send $fd0 "AE $l0_id 2 0 0 1 0 3\n2 NOOP -\n2 NOOP -\n2 NOOP -"
        assert_match "AE_ACK 2 1 3 *" [raft_recv_until $fd0 "AE_ACK *"]
 
        # Leader in term 3 sends two snapshots that are not installed
        set fd1 [raft_connect_fake_node 127.0.0.1 $cport $l1_id $l1_addr $cid]
        
        # First path: our state has been applied, install snapshot ignores this
        raft_send $fd1 "INSTALL_SNAPSHOT $l1_id 3 1 2"
        set ack1 [raft_recv_until $fd1 "AE_ACK 3 1 *"]
        
        # Second path: our state is committed up to entry 2, but we should not ack more
        raft_send $fd1 "INSTALL_SNAPSHOT $l1_id 3 2 2"
        set ack2 [raft_recv_until $fd1 "AE_ACK 3 1 *"]
 
        # The last index in each ACK must not pass the snapshot.
        assert_equal {1 2} [list [lindex $ack1 3] [lindex $ack2 3]]
 
        close $fd0
        close $fd1
    }
}

test "Raft proto: AE_ACK reports verified prefix under normal AE conditions" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft}} {
        # --------------------------------------------------------------------------
        # L0 is the leader in term 2, appending a NOOP to slots 1-3, term 2
        # L1 is the leader in term 3, carrying an existing tail in slot 1, term 2
        # On bumping the term, we can only verify up to the committed prefix
        # On heartbeat, we should not move the tracked value backwards
        # --------------------------------------------------------------------------
        set cport [expr {[srv 0 port] + 10000}]
        
        # Setup
        set l0_id [string repeat "c" 40]
        set l0_addr "127.0.0.1:9994@19994,,tls-port=0,shard-id=[string repeat f 40]"
        set l1_id [string repeat "d" 40]
        set l1_addr "127.0.0.1:9995@19995,,tls-port=0,shard-id=[string repeat e 40]"
 
        # Check message on first response, can ack all AEs processed
        set cid [CI 0 cluster_raft_cluster_id]
        set fd0 [raft_connect_fake_node 127.0.0.1 $cport $l0_id $l0_addr $cid]
        raft_send $fd0 "AE $l0_id 2 0 0 0 0 3\n2 NOOP -\n2 NOOP -\n2 NOOP -"
        assert_match "AE_ACK 2 1 3 *" [raft_recv_until $fd0 "AE_ACK *"]

        # Check message on new term, should only ack 1 this term
        set fd1 [raft_connect_fake_node 127.0.0.1 $cport $l1_id $l1_addr $cid]
        raft_send $fd1 "AE $l1_id 3 1 2 0 0 0"
        assert_match "AE_ACK 3 1 1 *" [raft_recv_until $fd1 "AE_ACK *"]
 
        # A later heartbeat should not move the tracked value backwards
        raft_send $fd1 "AE $l1_id 3 0 0 0 0 0"
        assert_match "AE_ACK 3 1 1 *" [raft_recv_until $fd1 "AE_ACK *"]
 
        close $fd0
        close $fd1
    }
}

test "Raft proto: no false AE_ACK success after AE bumps term" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft}} {
        # --------------------------------------------------------------------------
        # L0 is the leader in term 2, appending a NOOP to slots 1-2, term 2
        # L1 is the leader in term 3, carrying an existing tail in slot 1, term 1
        # We stuff both messages in the wire one after the other, same event loop pass
        # We then check that the follower never sends a true AE_ACK in term 3
        # --------------------------------------------------------------------------
        set cport [expr {[srv 0 port] + 10000}]
        
        # Setup
        set l0_id [string repeat "c" 40]
        set l1_id [string repeat "d" 40]
        set l1_addr "127.0.0.1:9995@19995,,tls-port=0,shard-id=[string repeat e 40]"
        set cid [CI 0 cluster_raft_cluster_id]
        set fd [raft_connect_fake_node 127.0.0.1 $cport $l1_id $l1_addr $cid]
 
        # Wire stuffing
        puts -nonewline $fd "[raft_msg "AE $l0_id 2 0 0 0 0 1\n2 NOOP -"][raft_msg "AE $l1_id 3 1 1 0 0 0"]"
        flush $fd

        # Check first message, should be false
        assert_match "AE_ACK 3 0 1 *" [raft_recv_until $fd "AE_ACK *"]
        assert_equal $l1_id [CI 0 cluster_raft_leader]
 
        # Check subsequent messages, should not have a "true" in term 3
        raft_send $fd "AE $l1_id 3 1000 3 0 0 0"
        assert_match "AE_ACK 3 0 *" [raft_recv_until $fd "AE_ACK *"]
 
        close $fd
    }
}

test "Raft proto: NODE_FORGET resets tracking from AE_ACK" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft}} {
        # --------------------------------------------------------------------------
        # When we apply NODE_FORGET we need to truncate the log
        # The first entry fills the log with some NOOP entries but does not commit
        # The second entry commits NODE_FORGET, after which we should truncate
        # We check to ensure that on joining, we don't ack past NODE_FORGET
        # --------------------------------------------------------------------------

        set cport [expr {[srv 0 port] + 10000}]
        set self_id [R 0 CLUSTER MYID]
        set self_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat a 40]"
        set l0_id [string repeat "c" 40]
        set l0_addr "127.0.0.1:9994@19994,,tls-port=0,shard-id=[string repeat f 40]"
        set l1_id [string repeat "d" 40]
        set l1_addr "127.0.0.1:9995@19995,,tls-port=0,shard-id=[string repeat e 40]"
 
        # Put our NODE_JOIN and NODE_FORGET in the log but do not commit
        set cid [CI 0 cluster_raft_cluster_id]
        set fd0 [raft_connect_fake_node 127.0.0.1 $cport $l0_id $l0_addr $cid]
        set entries [list \
            "3 NODE_JOIN $self_id $self_addr learner" \
            "3 NOOP -" \
            "3 NODE_FORGET $self_id 0" \
            "3 NOOP -" \
            "3 NOOP -"]
        raft_send $fd0 "AE $l0_id 3 0 0 0 0 5\n[join $entries \n]"
        assert_match "AE_ACK 3 1 5 *" [raft_recv_until $fd0 "AE_ACK *"]
 
        # Now commit and truncate the log
        raft_send $fd0 "AE $l0_id 3 5 3 3 0 0"
        wait_for_condition 50 100 {
            [CI 0 cluster_raft_log_entries] == 3
        } else {
            fail "NODE_FORGET did not truncate the log"
        }
 
        # From another cluster, check we do not over-ack the log
        set fd1 [raft_connect_fake_node 127.0.0.1 $cport $l1_id $l1_addr $cid]
        raft_send $fd1 "AE $l1_id 3 0 0 0 0 0"
        set ack [raft_recv_until $fd1 "AE_ACK 3 1 *"]
        assert_lessthan_equal [lindex $ack 3] [CI 0 cluster_raft_log_entries]
 
        close $fd0
        close $fd1
    }
}

test "Raft proto: lagged learner is not auto-promoted" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000}} {
        set fake_id [string repeat "9" 40]
        set fake_shard [string repeat "8" 40]

        # MEET commits NODE_JOIN(learner) under quorum=1. Lag the AE ACK so
        # match_index stays 0 and auto-promote must not pick us.
        set fake_cport 0
        set fd [raft_listen_and_accept fake_cport 5000 {
            set fake_port [expr {$fake_cport - 10000}]
            set fake_addr "127.0.0.1:${fake_port}@${fake_cport},,tls-port=0,shard-id=$fake_shard,voter=yes"
            set meet_client [valkey_deferring_client]
            $meet_client CLUSTER MEET 127.0.0.1 $fake_port
        }]

        set reply [raft_recv $fd 5000]
        assert_match "HELLO *" $reply
        set reply [raft_recv $fd 5000]
        assert_match "MEET *" $reply
        set cid [CI 0 cluster_raft_cluster_id]
        raft_send $fd "HI $fake_id $fake_addr $cid"
        raft_send $fd "ADD_ME"

        set reply [raft_recv $fd 5000]
        assert_match "AE *" $reply
        raft_reply_ae_ack $fd $reply 0 0

        wait_for_condition 50 100 {
            [cluster_has_flag [cluster_get_node_by_id 0 $fake_id] learner]
        } else {
            fail "learner did not join"
        }

        after 2000
        assert {[cluster_has_flag [cluster_get_node_by_id 0 $fake_id] learner]}

        close $fd
        $meet_client close
    }
}

start_cluster 5 0 {overrides {cluster-protocol raft cluster-node-timeout 2500 loglevel debug}} {
    test "Raft proto: a lagging learner replaces a failed voter only after catch-up" {
        set failed [list [R 3 CLUSTER MYID] [R 4 CLUSTER MYID]]
        pause_process [srv -3 pid]
        pause_process [srv -4 pid]
        wait_for_condition 100 50 {[cluster_all_see_flag {0} $failed fail]} else {fail "Missing FAIL"}
        set learner [string repeat a 40]
        set fd [raft_join_fake_follower $learner [string repeat b 40] auto 0]
        test_defer [list close $fd]
        set loglines [count_log_lines 0]
        raft_ack_until $fd [CI 0 cluster_raft_last_applied]

        # ACK the promotion, then withhold the fourth ACK needed to commit the demotion.
        raft_reply_ae_ack $fd [raft_recv_until $fd "* ADD_VOTER $learner*"] 0
        set demotion [raft_recv_until $fd "* DEL_VOTER *"]
        set header [raft_ae_header $demotion]
        set last [expr {[lindex $header 3] + [lindex $header 7]}]
        foreach i {1 2} {
            set id [R $i CLUSTER MYID]
            wait_for_log_messages 0 [list "*Received AE_ACK: *success=1 last_index=$last from $id*"] $loglines 100 50
        }
        assert_equal 6 [CI 0 cluster_size]
        regexp { DEL_VOTER (\S+)} $demotion -> old
        assert {$old in $failed}
        assert {![cluster_has_flag [cluster_get_node_by_id 0 $old] learner]}

        raft_reply_ae_ack $fd $demotion 0
        wait_for_condition 100 50 {
            [cluster_all_see_flag {0} [list $old] learner] &&
            ![cluster_has_flag [cluster_get_node_by_id 0 $learner] learner] && [CI 0 cluster_size] == 5
        } else {fail "Caught-up learner did not replace the failed voter"}
    }
}

# Leave the replacement connected without ACKing the old voter's policy change.
proc raft_join_lagging_replacement {policy} {
    set voters [CI 0 cluster_size]
    set old_id [R 1 CLUSTER MYID]
    set fd [raft_join_fake_follower [string repeat a 40] [string repeat b 40] $policy 0]
    set loglines [count_log_lines 0]
    raft_set_voter 1 no
    set ae [raft_recv_until $fd "* NODE_INFO $old_id *voter=no*"]
    wait_for_log_messages 0 {"*Applied NODE_INFO*"} $loglines 100 50
    after 300
    assert_equal $voters [CI 0 cluster_size]
    return [list $fd $ae]
}

start_cluster 2 0 {overrides {cluster-protocol raft cluster-voter yes cluster-node-timeout 10000}} {
    test "Raft proto: keep the old voter until its yes replacement catches up" {
        set loglines [count_log_lines 0]
        lassign [raft_join_lagging_replacement yes] fd ae
        raft_reply_ae_ack $fd $ae 0
        wait_for_condition 100 50 {
            [CI 1 cluster_raft_role] eq "learner"
        } else {fail "Old voter was not demoted"}
        verify_log_message 0 "*Leader appended ADD_VOTER*Leader appended DEL_VOTER*" $loglines
        assert_equal 2 [CI 0 cluster_size]
        close $fd
    }
}

start_cluster 5 0 {overrides {cluster-protocol raft cluster-node-timeout 10000}} {
    test "Raft proto: keep the old voter until its lagging auto replacement disconnects" {
        lassign [raft_join_lagging_replacement auto] fd
        close $fd
        wait_for_raft_cluster_size 4
        assert {![cluster_has_flag [cluster_get_node_by_id 0 [string repeat a 40]] fail]}
    }
}

start_cluster 3 0 {overrides {cluster-protocol raft cluster-node-timeout 15000}} {
    test "Raft proto: at most one distinct membership transition in flight" {
        # Pause followers so the leader can append but not commit (quorum 2/3).
        pause_process [srv -1 pid]
        pause_process [srv -2 pid]

        set cport [expr {[srv 0 port] + 10000}]
        set f1 [string repeat "a" 40]
        set f2 [string repeat "b" 40]
        set a1 "127.0.0.1:9001@19001,,tls-port=0,shard-id=[string repeat "c" 40]"
        set a2 "127.0.0.1:9002@19002,,tls-port=0,shard-id=[string repeat "d" 40]"

        set cid [CI 0 cluster_raft_cluster_id]
        set fd1 [raft_connect_fake_node 127.0.0.1 $cport $f1 $a1 $cid]
        raft_send $fd1 "PROPOSE NODE_JOIN $f1 $a1 voter"
        after 500
        set idx [expr {[CI 0 cluster_raft_last_applied] + 1}]

        set fd2 [raft_connect_fake_node 127.0.0.1 $cport $f2 $a2 $cid]
        raft_send $fd2 "PROPOSE NODE_JOIN $f2 $a2 voter"
        set reply [raft_recv_until $fd2 "REJECT *" 2000]
        assert_match "REJECT retry-after $idx NODE_JOIN *" $reply

        # Same node, different payload is CONFLICT, not SAME.
        raft_send $fd1 "PROPOSE NODE_JOIN $f1 $a2 voter"
        set reply [raft_recv_until $fd1 "REJECT *" 2000]
        assert_match "REJECT retry-after $idx NODE_JOIN *" $reply
        assert_equal 1 [raft_inflight_count [srv 0 client] NODE_JOIN]

        # Re-proposing the in-flight NODE_JOIN is SAME, not a second entry.
        raft_send $fd1 "PROPOSE NODE_JOIN $f1 $a1 voter"
        set got [catch {raft_recv $fd1 400} reply]
        if {!$got} {
            assert_no_match "REJECT *" $reply
        }
        assert_equal 1 [raft_inflight_count [srv 0 client] NODE_JOIN]

        close $fd1
        close $fd2
        resume_process [srv -1 pid]
        resume_process [srv -2 pid]
    }
}

start_cluster 3 0 {overrides {cluster-protocol raft cluster-node-timeout 15000}} {
    test "Raft proto: duplicate FORGET shares an entry and a conflicting FORGET retries after apply" {
        # The leader retries the second quorum change once it applies the first.
        # Pause followers so the first cannot commit until we resume them.
        set id1 [R 1 CLUSTER MYID]
        set id2 [R 2 CLUSTER MYID]
        assert_equal OK [R 1 CLUSTER FLUSHSLOTS]
        assert_equal OK [R 2 CLUSTER FLUSHSLOTS]

        pause_process [srv -1 pid]
        pause_process [srv -2 pid]
        set c1 [valkey_deferring_client]
        $c1 CLUSTER FORGET $id1
        wait_for_blocked_client
        assert_equal 1 [raft_inflight_count [srv 0 client] NODE_FORGET]

        # Put a NODE_INFO after the FORGET so the duplicate must match an entry before the log tail.
        R 0 CONFIG SET cluster-announce-hostname after-forget.example
        assert {[raft_inflight_count [srv 0 client] NODE_INFO] > 0}
        set duplicate [valkey_deferring_client]
        $duplicate CLUSTER FORGET $id1

        set c2 [valkey_deferring_client]
        $c2 CLUSTER FORGET $id2
        wait_for_blocked_clients_count 3
        assert_equal 1 [raft_inflight_count [srv 0 client] NODE_FORGET]

        resume_process [srv -1 pid]
        resume_process [srv -2 pid]
        wait_for_condition 100 50 {
            [CI 0 cluster_size] == 1
        } else {
            fail "second FORGET did not retry after the first was applied: size=[CI 0 cluster_size]"
        }
        wait_for_blocked_clients_count 0
        assert_equal OK [$c1 read]
        assert_equal OK [$duplicate read]
        assert_equal OK [$c2 read]
        $c1 close
        $duplicate close
        $c2 close
        pause_process [srv -1 pid]
        pause_process [srv -2 pid]
    }
}

start_cluster 3 0 {overrides {cluster-protocol raft cluster-node-timeout 15000}} {
    test "Raft proto: second DEL_VOTER waits on the in-flight entry" {
        set id [R 1 CLUSTER MYID]
        pause_process [srv -1 pid]
        pause_process [srv -2 pid]

        set cport [expr {[srv 0 port] + 10000}]
        set cid [CI 0 cluster_raft_cluster_id]
        set fd [raft_connect_fake_node 127.0.0.1 $cport [string repeat "e" 40] \
            "127.0.0.1:9001@19001,,tls-port=0,shard-id=[string repeat "f" 40]" $cid]
        raft_send $fd "PROPOSE DEL_VOTER $id"
        after 300
        raft_send $fd "PROPOSE DEL_VOTER $id"
        after 300
        assert_equal 1 [raft_inflight_count [srv 0 client] DEL_VOTER]

        close $fd
        resume_process [srv -1 pid]
        resume_process [srv -2 pid]
        wait_for_condition 100 50 {
            [raft_inflight_count [srv 0 client] DEL_VOTER] == 0
        } else {
            fail "DEL_VOTER did not apply"
        }
    }
}

test "Raft proto: an isolated primary waits for the leader's commit index before resuming writes" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000 cluster-require-full-coverage no}} {
        set cport [expr {[srv 0 port] + 10000}]
        set cid [CI 0 cluster_raft_cluster_id]
        set self_id [R 0 CLUSTER MYID]
        set self_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat a 40]"
        set leader_id [string repeat "1" 40]
        set leader_addr "127.0.0.1:9991@19991,,tls-port=0,shard-id=[string repeat b 40]"
        set fd [raft_connect_fake_node 127.0.0.1 $cport $leader_id $leader_addr $cid]
        test_defer [list close $fd]
        raft_send $fd "MEET cluster"
        assert_match "ADD_ME*" [raft_recv $fd]

        # We own the key's slot. The other two voters can still commit without us.
        set entries [list \
            "1 NODE_JOIN $leader_id $leader_addr voter" \
            "1 NODE_JOIN $self_id $self_addr voter" \
            "1 NODE_JOIN [string repeat 2 40] 127.0.0.1:9992@19992,,tls-port=0,shard-id=[string repeat c 40] voter" \
            "1 SLOT_CHANGE - 0 $self_id 0 [R 0 CLUSTER KEYSLOT key]"]
        raft_send $fd "AE $leader_id 1 0 0 4 0 4\n[join $entries \n]"
        assert_match "AE_ACK 1 1 4 *" [raft_recv_until $fd "AE_ACK *"]
        assert_equal OK [R 0 SET key before]

        # Let the delayed heartbeat reach us before cron notices the timeout.
        # Its old commit index must not let us resume writes.
        R 0 DEBUG PAUSE-CRON 1
        after 1000
        raft_send $fd "AE $leader_id 1 4 1 4 1 0"
        wait_for_condition 50 20 {[catch {read $fd}] || [eof $fd]} else {
            R 0 DEBUG PAUSE-CRON 0
            fail "The delayed heartbeat's link stayed open"
        }
        R 0 DEBUG PAUSE-CRON 0
        assert_error {CLUSTERDOWN*} {R 0 SET key late}

        # On a fresh link, the first batch triggers a coverage check but lacks entry 6.
        set fd [raft_connect_fake_node 127.0.0.1 $cport $leader_id $leader_addr $cid]
        test_defer [list close $fd]
        raft_send $fd "AE $leader_id 1 4 1 6 0 1\n1 SLOT_CHANGE - 0 $leader_id 0 1"
        assert_match "AE_ACK 1 1 5 *" [raft_recv_until $fd "AE_ACK *"]
        assert_equal 5 [CI 0 cluster_raft_last_applied]
        assert_error {CLUSTERDOWN*} {R 0 SET key behind}

        set loglines [count_log_lines 0]
        raft_send $fd "AE $leader_id 1 5 1 6 0 1\n1 NOOP -"
        assert_match "AE_ACK 1 1 6 *" [raft_recv_until $fd "AE_ACK *"]
        wait_for_cluster_state ok
        assert_equal OK [R 0 SET key recovered]
        verify_log_message 0 "*No longer part of a minority partition*" $loglines

        # With no further AE, cron must also stop writes on its own.
        wait_for_condition 40 50 {[CI 0 cluster_state] eq "fail"} else {
            fail "The isolated primary stayed up without a leader"
        }
        assert_error {CLUSTERDOWN*} {R 0 SET key isolated}
        wait_for_condition 50 20 {[catch {read $fd}] || [eof $fd]} else {
            fail "Cron did not close the old leader's link"
        }

        # This time we catch up to a committed NODE_FAIL for ourselves.
        # Even with partial coverage allowed, our slots must stay down.
        set fd [raft_connect_fake_node 127.0.0.1 $cport $leader_id $leader_addr $cid]
        test_defer [list close $fd]
        raft_send $fd "AE $leader_id 1 6 1 7 0 1\n1 NODE_FAIL $self_id"
        raft_recv_until $fd "AE_ACK 1 1 7 *"
        assert {[cluster_has_flag [cluster_get_myself 0] fail]}
        assert_error {CLUSTERDOWN*} {R 0 SET key failed}

        raft_send $fd "AE $leader_id 1 7 1 8 0 1\n1 NODE_RECOVER $self_id"
        raft_recv_until $fd "AE_ACK 1 1 8 *"
        assert_equal OK [R 0 SET key recovered]
    }
} {} {needs:debug}

proc raft_test_rejoining_primary {restart} {
    # On restart, keep 3T/4 above the host uptime so cron can't mask a missing
    # startup write restriction when the last leader contact is zero.
    set timeout [expr {$restart ? 1000000000000 : 1000}]
    start_server [list overrides [list cluster-enabled yes cluster-protocol raft cluster-node-timeout $timeout]] {
        set cport [expr {[srv 0 port] + 10000}]
        set cid [CI 0 cluster_raft_cluster_id]
        set self_id [R 0 CLUSTER MYID]
        set shard [R 0 CLUSTER MYSHARDID]
        set self_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=$shard"
        set old_leader [string repeat 1 40]
        set new_leader [string repeat 2 40]
        set old_shard [string repeat b 40]
        set old_addr "127.0.0.1:9991@19991,,tls-port=0,shard-id=$old_shard"
        set new_addr "127.0.0.1:9992@19992,,tls-port=0,shard-id=[string repeat c 40]"

        # The old Raft leader is our data replica. We own all slots.
        set old_fd [raft_connect_fake_node 127.0.0.1 $cport $old_leader $old_addr $cid]
        test_defer [list close $old_fd]
        raft_send $old_fd "MEET cluster"
        assert_match "ADD_ME*" [raft_recv $old_fd]
        set entries [list \
            "1 NODE_JOIN $old_leader $old_addr voter" \
            "1 NODE_JOIN $self_id $self_addr voter" \
            "1 NODE_JOIN $new_leader $new_addr voter" \
            "1 SLOT_CHANGE - 0 $self_id 0 0-16383" \
            "1 SET_REPLICA_OF $old_leader $old_shard 0 $self_id $shard 0"]
        raft_send $old_fd "AE $old_leader 1 0 0 5 1 5\n[join $entries \n]"
        assert_match "AE_ACK 1 1 5 *" [raft_recv_until $old_fd "AE_ACK *"]
        assert_equal OK [R 0 SET key before]
        if {$restart} {
            restart_server 0 true false
            assert_error {CLUSTERDOWN*} {R 0 SET key restarted}
        } else {
            wait_for_cluster_state fail
        }

        # The old leader promoted itself before it died. The new leader has
        # that entry at 7 but advertises commit=5 until its NOOP at 8 commits.
        # We haven't applied our own NODE_FAIL yet, so only the minority check blocks writes.
        set new_fd [raft_connect_fake_node 127.0.0.1 $cport $new_leader $new_addr $cid]
        test_defer [list close $new_fd]
        raft_send $new_fd "AE $new_leader 2 5 1 5 1 3\n1 NODE_FAIL $self_id\n1 FAILOVER $old_leader $self_id $shard 1\n2 NOOP -"
        assert_match "AE_ACK 2 1 8 *" [raft_recv_until $new_fd "AE_ACK *"]
        assert_equal 5 [CI 0 cluster_raft_last_applied]
        assert_error {CLUSTERDOWN*} {R 0 SET key during}

        raft_send $new_fd "AE $new_leader 2 8 2 8 2 0"
        assert_match "AE_ACK 2 1 8 *" [raft_recv_until $new_fd "AE_ACK *"]
        assert_error {MOVED * 127.0.0.1:9991} {R 0 SET key after}
    }
}

test "Raft proto: a rejoining primary stays down until the new leader commits in its term" {
    raft_test_rejoining_primary 0
}

test "Raft proto: a restarted primary stays down until it catches up" {
    raft_test_rejoining_primary 1
}

test "Raft proto: partially processed AE should not commit past what's verified" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft}} {
        set cport [expr {[srv 0 port] + 10000}]
        
        set l0_id [string repeat "c" 40]
        set l0_addr "127.0.0.1:9994@19994,,tls-port=0,shard-id=[string repeat f 40]"
        set l1_id [string repeat "d" 40]
        set l1_addr "127.0.0.1:9995@19995,,tls-port=0,shard-id=[string repeat e 40]"
 
        # Leader in term 2 sends two noop entries and commit 0
        # Follower responds acknowledging term, success=1, last index=2
        set cid [CI 0 cluster_raft_cluster_id]
        set fd0 [raft_connect_fake_node 127.0.0.1 $cport $l0_id $l0_addr $cid]
        raft_send $fd0 "AE $l0_id 2 0 0 0 0 2\n2 NOOP -\n2 NOOP -"
        assert_match "AE_ACK 2 1 2 *" [raft_recv_until $fd0 "AE_ACK *"]

        # Leader in term 3 sends a noop, then a new entry type, with commit 2
        # If follower doesn't have this entry type, we can't have it committed
        set fd1 [raft_connect_fake_node 127.0.0.1 $cport $l1_id $l1_addr $cid]
        raft_send $fd1 "AE $l1_id 3 0 0 2 0 2\n2 NOOP -\n3 FUTURE_ENTRY_TYPE -"
        raft_recv_until $fd1 "AE_ACK *"
        assert_equal 1 [CI 0 cluster_raft_commit_index]

        close $fd0
        close $fd1
    }
}

test "Raft proto: commit index never moves backwards on an incompatible entry" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft}} {
        set cport [expr {[srv 0 port] + 10000}]
        set l0_id [string repeat "c" 40]
        set l0_addr "127.0.0.1:9994@19994,,tls-port=0,shard-id=[string repeat f 40]"
        set l1_id [string repeat "d" 40]
        set l1_addr "127.0.0.1:9995@19995,,tls-port=0,shard-id=[string repeat e 40]"

        # First we commit two entries
        set cid [CI 0 cluster_raft_cluster_id]
        set fd0 [raft_connect_fake_node 127.0.0.1 $cport $l0_id $l0_addr $cid]
        raft_send $fd0 "AE $l0_id 2 0 0 0 0 2\n2 NOOP -\n2 NOOP -"
        assert_match "AE_ACK 2 1 2 *" [raft_recv_until $fd0 "AE_ACK *"]
        raft_send $fd0 "AE $l0_id 2 2 2 2 0 0"
        raft_recv_until $fd0 "AE_ACK *"
        assert_equal 2 [CI 0 cluster_raft_commit_index]

        # Then, we get the new entry to try with an incompatible entry
        set fd1 [raft_connect_fake_node 127.0.0.1 $cport $l1_id $l1_addr $cid]
        raft_send $fd1 "AE $l1_id 3 0 0 3 0 1\n3 FUTURE_ENTRY_TYPE -"
        raft_recv_until $fd1 "AE_ACK *"

        assert_equal 2 [CI 0 cluster_raft_commit_index]
        assert_equal 2 [CI 0 cluster_raft_last_applied]

        close $fd0
        close $fd1
    }
}

test "Raft proto: another node at a member's address doesn't count as the member" {
    # A member is replaced by a new node that reuses its address without its
    # nodes.conf, e.g. a new pod with the same IP. The leader reconnects, and
    # the new node answers HI with its own ID. Its ACK must not count as the
    # old member's.
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000}} {
        set f_id [string repeat "f" 40]
        # Hold F's first ACK so the slot assignment commits before promotion.
        set fd [raft_join_fake_follower $f_id [string repeat "9" 40] yes 0]
        R 0 cluster addslots 0
        set last [raft_wait_for_fake_voters $fd 2]
        set commit [CI 0 cluster_raft_commit_index]
        set term [CI 0 cluster_raft_current_term]
        set f_addr [dict get [cluster_get_node_by_id 0 $f_id] addr]
        set f_cport [lindex [split [lindex [split $f_addr "@"] 1] ","] 0]

        # F is gone, and an entry is appended that needs its ACK.
        set listen [raft_listen port $f_cport]
        close $fd
        set rd [valkey_deferring_client]
        $rd cluster addslots 1

        # A new node answers on F's address with its own ID, and acks.
        set fd [raft_accept $listen]
        assert_match "HELLO *" [raft_recv $fd]
        set listen [raft_listen port $f_cport]
        set y_id [string repeat "e" 40]
        set y_addr "127.0.0.1:[expr {$f_cport - 10000}]@$f_cport,,tls-port=0,shard-id=[string repeat 8 40]"
        set cid [CI 0 cluster_raft_cluster_id]
        raft_send $fd "HI $y_id $y_addr $cid"
        raft_send $fd "AE_ACK $term 1 [expr {$last + 1}] 0 0"

        # The leader drops that link before the ACK and connects again, and
        # the entry isn't committed. It proposes NODE_FAIL for F, but only
        # once, though the same happens on every reconnect.
        set fd2 [raft_accept $listen]
        assert_equal $commit [CI 0 cluster_raft_commit_index]
        assert_equal 1 [s blocked_clients]
        assert_match "HELLO *" [raft_recv $fd2]
        set listen [raft_listen port $f_cport]
        raft_send $fd2 "HI $y_id $y_addr $cid"
        set fd3 [raft_accept $listen]
        assert_equal 2 [count_log_message 0 "answered on the link to $f_id"]
        assert_equal 1 [count_log_message 0 "answers at the address of $f_id, proposing NODE_FAIL"]

        $rd close
        foreach f [list $fd $fd2 $fd3] { close $f }
    }
}

test "Raft proto: the link to a member's old address is dropped when the address changes" {
    # The leader connects to F's address, then learns F's new address before
    # the HI. It drops the link to the old address, like gossip, so a node
    # that now has the old address can't answer on it as F.
    # Make a heartbeat due on every cron tick, including the one that reconnects.
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000 hz 1}} {
        set f_id [string repeat "f" 40]
        set fd [raft_join_fake_follower $f_id [string repeat "9" 40]]
        R 0 cluster addslots 0
        raft_ack_until_idle $fd
        set f_addr [dict get [cluster_get_node_by_id 0 $f_id] addr]
        set f_cport [lindex [split [lindex [split $f_addr "@"] 1] ","] 0]

        # The leader reconnects to F's old address and sends HELLO.
        set listen [raft_listen port $f_cport]
        close $fd
        set fd [raft_accept $listen]
        assert_match "HELLO *" [raft_recv $fd]

        # F says HELLO from its new address before the HI.
        set new_listen [raft_listen new_cport]
        set new_addr "127.0.0.1:[expr {$new_cport - 10000}]@$new_cport,,tls-port=0"
        set in_fd [raft_connect 127.0.0.1 [expr {[srv 0 port] + 10000}]]
        set cid [CI 0 cluster_raft_cluster_id]
        raft_send $in_fd "HELLO $f_id $new_addr $cid"
        assert_match "HI *" [raft_recv $in_fd]
        assert_equal $f_addr [dict get [cluster_get_node_by_id 0 $f_id] addr]

        # The link to the old address is closed right away, before the cron
        # would drop it for not getting a HI, and the leader connects to the
        # new address.
        fconfigure $fd -blocking 0
        wait_for_condition 10 100 {
            [read $fd] eq "" && [eof $fd]
        } else {
            fail "the leader didn't drop the link to the old address"
        }
        assert_equal 1 [count_log_message 0 "Address of node $f_id changed to 127.0.0.1:$new_cport"]
        set fd2 [raft_accept $new_listen]
        assert_match "HELLO *" [raft_recv $fd2]
        foreach f [list $fd $fd2 $in_fd] { close $f }
    }
}

test "Raft proto: the leader reaches a voter that has moved to commit its new address" {
    # F is one of two voters, so its new address can't be committed without it.
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000}} {
        set f_id [string repeat "f" 40]
        set cid [CI 0 cluster_raft_cluster_id]
        set fd [raft_join_fake_follower $f_id [string repeat "9" 40] yes 0]
        raft_wait_for_fake_voters $fd 2
        close $fd

        # The leader can't connect to the address in F's HELLO at first.
        close [raft_listen new_cport]
        set new_addr "127.0.0.1:[expr {$new_cport - 10000}]@$new_cport,,tls-port=0"
        set in_fd [raft_connect_fake_node 127.0.0.1 [expr {[srv 0 port] + 10000}] $f_id $new_addr $cid]
        raft_send $in_fd "PROPOSE NODE_INFO $f_id $new_addr noflags"
        wait_for_log_messages 0 [list "*at 127.0.0.1:$new_cport failed*"] 0 50 100

        set fd [raft_accept [raft_listen port $new_cport]]
        assert_match "HELLO *" [raft_recv $fd]
        raft_send $fd "HI $f_id $new_addr $cid"
        raft_reply_ae_ack $fd [raft_recv_until $fd "AE *NODE_INFO $f_id *"] 0
        wait_for_condition 50 100 {
            [string match "*@$new_cport*" [dict get [cluster_get_node_by_id 0 $f_id] addr]]
        } else {fail "The new address wasn't committed"}
        close $fd
        close $in_fd
    }
}

test "Raft proto: another node at the address in an outdated HELLO doesn't fail the member" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000}} {
        set f_id [string repeat "f" 40]
        set cid [CI 0 cluster_raft_cluster_id]
        set fd [raft_join_fake_follower $f_id [string repeat "9" 40]]
        raft_ack_until_idle $fd
        set f_addr [dict get [cluster_get_node_by_id 0 $f_id] addr]
        set f_cport [lindex [split [lindex [split $f_addr "@"] 1] ","] 0]

        # The leader gets a HELLO with F's previous address, where Y is now.
        set listen [raft_listen y_cport]
        set y_addr "127.0.0.1:[expr {$y_cport - 10000}]@$y_cport,,tls-port=0"
        set in_fd [raft_connect_fake_node 127.0.0.1 [expr {[srv 0 port] + 10000}] $f_id $y_addr $cid]
        set y_fd [raft_accept $listen]
        assert_match "HELLO *" [raft_recv $y_fd]
        set listen [raft_listen port $f_cport]
        raft_send $y_fd "HI [string repeat e 40] $y_addr $cid"

        # It goes back to F's committed address.
        set fd2 [raft_accept $listen]
        assert_match "HELLO *" [raft_recv $fd2]
        assert_equal 0 [count_log_message 0 "proposing NODE_FAIL"]

        # F answers there. When Y answers there later, it has replaced F.
        raft_send $fd2 "HI $f_id $f_addr $cid"
        set listen [raft_listen port $f_cport]
        close $fd2
        set fd2 [raft_accept $listen]
        raft_send $fd2 "HI [string repeat e 40] $f_addr $cid"
        wait_for_log_messages 0 [list "*answers at the address of $f_id, proposing NODE_FAIL*"] 0 20 100
        foreach f [list $fd $fd2 $y_fd $in_fd] { close $f }
    }
}

test "Raft proto: CLUSTER MEET with a member that has moved is answered" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000}} {
        set f_id [string repeat "f" 40]
        set cid [CI 0 cluster_raft_cluster_id]
        set fd [raft_join_fake_follower $f_id [string repeat "9" 40]]
        raft_ack_until_idle $fd
        set f_cport [lindex [fconfigure $fd -sockname] 2]
        close $fd

        # Nothing answers at F's committed address.
        set rd_old [valkey_deferring_client]
        $rd_old cluster meet 127.0.0.1 [expr {$f_cport - 10000}]
        wait_for_blocked_clients_count 1

        # The leader connects to F's new address, which isn't committed.
        set listen [raft_listen new_cport]
        set new_addr "127.0.0.1:[expr {$new_cport - 10000}]@$new_cport,,tls-port=0"
        set in_fd [raft_connect_fake_node 127.0.0.1 [expr {[srv 0 port] + 10000}] $f_id $new_addr $cid]
        set fd [raft_accept $listen]

        # F answers a MEET there.
        set listen [raft_listen port $new_cport]
        set rd [valkey_deferring_client]
        $rd cluster meet 127.0.0.1 [expr {$new_cport - 10000}]
        set meet_fd [raft_accept $listen]
        raft_recv_until $meet_fd "MEET cluster"
        raft_send $meet_fd "HI $f_id $new_addr $cid"
        raft_send $meet_fd "MEET_REJECTED"

        # Only the client that gave the new address gets the answer.
        wait_for_blocked_clients_count 1 100 20
        $rd_old close
        wait_for_blocked_clients_count 0 100 20
        assert_error "*Cannot merge two existing clusters*" {$rd read}
        $rd close
        foreach f [list $fd $meet_fd $in_fd] { close $f }
    }
}

test "Raft proto: a HELLO from myself is dropped" {
    # A node that took over another node's address connects to that node,
    # i.e. to itself, and gets its own HELLO.
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set node_id [R 0 CLUSTER MYID]
        set node_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0"
        set fd [raft_connect 127.0.0.1 $cport]
        set cid [CI 0 cluster_raft_cluster_id]
        raft_send $fd "HELLO $node_id $node_addr $cid"

        # The node closes the link instead of answering HI.
        fconfigure $fd -blocking 0
        wait_for_condition 50 100 {
            [read $fd] eq "" && [eof $fd]
        } else {
            fail "the node didn't close the link"
        }
        assert_equal 1 [count_log_message 0 "Received HELLO from myself"]
        assert_equal 1 [llength [get_cluster_nodes 0]]
        close $fd
    }
}

# Join the fake cluster a_cid, whose leader is a_id, as a voter.
proc raft_join_fake_cluster {cport a_id a_addr a_cid node_addr} {
    set fd [raft_connect_fake_node 127.0.0.1 $cport $a_id $a_addr $a_cid]
    raft_send $fd "MEET cluster"
    assert_match "ADD_ME*" [raft_recv $fd]
    set log "1 NODE_JOIN $a_id $a_addr voter\n1 NODE_JOIN [R 0 CLUSTER MYID] $node_addr voter"
    raft_send $fd "AE $a_id 1 0 0 2 0 2\n$log"
    assert_equal "JOINED $a_cid" [raft_recv $fd]
    assert_match "AE_ACK *" [raft_recv $fd]
    assert_equal $a_cid [CI 0 cluster_raft_cluster_id]
    close $fd
}

test "Raft proto: a reset node ignores its old cluster, also while joining another one" {
    # After CLUSTER RESET, the old cluster can still send the node votes and
    # proposals, until it forgets the node. Following them would pull the node
    # back into the old cluster. AE isn't sent: the old leader's link to the
    # node is dropped at HI, since the node has a new node ID.
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set node_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat a 40]"
        set a_id [string repeat "d" 40]
        set a_addr "127.0.0.1:9991@19991,,tls-port=0,shard-id=[string repeat b 40]"
        set a_cid 00000000000000aa
        set old_cid [CI 0 cluster_raft_cluster_id]
        raft_join_fake_cluster $cport $a_id $a_addr $a_cid $node_addr

        R 0 cluster reset hard
        set node_id [R 0 CLUSTER MYID]
        set term [CI 0 cluster_raft_current_term]
        assert {[CI 0 cluster_raft_cluster_id] ni [list $a_cid $old_cid]}

        # A node of the old cluster reconnects. A vote request and a stale
        # AE_ACK with a higher term and a proposal follow. The HELLO after them
        # is answered once they have been handled.
        set fd [raft_connect_fake_node 127.0.0.1 $cport $a_id $a_addr $a_cid]
        raft_send $fd "VOTE_REQ $a_id 5 2 1"
        raft_send $fd "AE_ACK 5 1 2 0 0"
        raft_send $fd "PROPOSE NOOP"
        raft_send $fd "HELLO $a_id $a_addr $a_cid"
        assert_match "HI *" [raft_recv_until $fd "HI *"]
        assert_equal $term [CI 0 cluster_raft_current_term]
        assert_equal leader [CI 0 cluster_raft_role]
        assert_equal 0 [CI 0 cluster_raft_last_applied]
        assert_equal 0 [CI 0 cluster_raft_log_entries]

        # The node MEETs a peer, which hasn't answered yet.
        set p_cid 00000000000000bb
        set listen_p [raft_listen p_cport]
        set p_id [string repeat "e" 40]
        set p_addr "127.0.0.1:[expr {$p_cport - 10000}]@$p_cport,,tls-port=0,shard-id=[string repeat c 40]"
        set rd [valkey_deferring_client]
        $rd cluster meet 127.0.0.1 [expr {$p_cport - 10000}] $p_cport
        set fd_p [raft_accept $listen_p]
        assert_match "HELLO *" [raft_recv $fd_p]
        assert_match "MEET *" [raft_recv $fd_p]

        # The peer answers, and the node steps down to join the peer's
        # cluster. The old cluster is still ignored.
        raft_send $fd_p "HI $p_id $p_addr $p_cid"
        raft_send $fd_p "WELCOME"
        assert_equal OK [$rd read]
        assert_equal joiner [CI 0 cluster_raft_role]
        raft_send $fd "VOTE_REQ $a_id 5 2 1"
        raft_send $fd "HELLO $a_id $a_addr $a_cid"
        assert_match "HI *" [raft_recv_until $fd "HI *"]
        assert_equal $term [CI 0 cluster_raft_current_term]
        assert_equal joiner [CI 0 cluster_raft_role]

        # The leader of the new cluster is followed, once it has added us.
        set l_id [string repeat "f" 40]
        set l_addr "127.0.0.1:9993@19993,,tls-port=0,shard-id=[string repeat 9 40]"
        set fd_l [raft_connect_fake_node 127.0.0.1 $cport $l_id $l_addr $p_cid]
        raft_send $fd_l "AE $l_id 1 0 0 2 0 2\n1 NODE_JOIN $l_id $l_addr voter\n1 NODE_JOIN $node_id $node_addr learner"
        assert_equal "JOINED $p_cid" [raft_recv $fd_l]
        assert_match "AE_ACK *" [raft_recv $fd_l]
        assert_equal $p_cid [CI 0 cluster_raft_cluster_id]
        assert_equal $l_id [CI 0 cluster_raft_leader]
        assert_equal 2 [CI 0 cluster_raft_last_applied]
        assert_equal learner [CI 0 cluster_raft_role]

        close $fd_l
        $rd close
        close $fd_p
        close $fd
    }
}

test "Raft proto: a reset node still ignores its old cluster after a restart" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set node_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat a 40]"
        set a_id [string repeat "d" 40]
        set a_addr "127.0.0.1:9991@19991,,tls-port=0,shard-id=[string repeat b 40]"
        set a_cid 00000000000000aa
        raft_join_fake_cluster $cport $a_id $a_addr $a_cid $node_addr

        # The new cluster ID is saved, and that the node is new.
        R 0 cluster reset
        set node_id [R 0 CLUSTER MYID]
        set node_cid [CI 0 cluster_raft_cluster_id]
        restart_server 0 true false
        assert_equal $node_cid [CI 0 cluster_raft_cluster_id]
        set term [CI 0 cluster_raft_current_term]

        set fd [raft_connect_fake_node 127.0.0.1 $cport $a_id $a_addr $a_cid]
        raft_send $fd "VOTE_REQ $a_id 5 2 1"
        raft_send $fd "HELLO $a_id $a_addr $a_cid"
        assert_match "HI *" [raft_recv_until $fd "HI *"]
        assert_equal $term [CI 0 cluster_raft_current_term]
        assert_equal leader [CI 0 cluster_raft_role]

        # A MEET from the old cluster adds the node again, as a new node.
        raft_send $fd "MEET cluster"
        assert_match "ADD_ME*" [raft_recv_until $fd "ADD_ME*"]
        raft_send $fd "AE $a_id 2 0 0 2 0 2\n1 NODE_JOIN $a_id $a_addr voter\n1 NODE_JOIN $node_id $node_addr learner"
        assert_equal "JOINED $a_cid" [raft_recv $fd]
        assert_match "AE_ACK *" [raft_recv $fd]
        assert_equal 2 [CI 0 cluster_raft_current_term]
        assert_equal $a_cid [CI 0 cluster_raft_cluster_id]
        close $fd
    }
}

test "Raft proto: a cluster ID is created by a new node and by CLUSTER RESET" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft}} {
        set cid [CI 0 cluster_raft_cluster_id]
        assert_match {[0-9a-f]*} $cid
        assert {$cid ne "0000000000000000"}

        # It's sent in HI.
        set fd [raft_connect 127.0.0.1 [expr {[srv 0 port] + 10000}]]
        raft_send $fd "HELLO [string repeat a 40] 127.0.0.1:9999@19999,,tls-port=0,shard-id=[string repeat b 40] $cid"
        assert_equal $cid [lindex [split [raft_recv $fd] " "] 3]
        close $fd

        # Both resets also change the node ID, so the node is new to its old
        # cluster.
        foreach mode {soft hard} {
            set id [R 0 CLUSTER MYID]
            R 0 cluster reset $mode
            assert {[CI 0 cluster_raft_cluster_id] ni [list $cid 0000000000000000]}
            assert_not_equal $id [R 0 CLUSTER MYID]
            set cid [CI 0 cluster_raft_cluster_id]
        }
    }
}

test "Raft proto: a restart keeps the cluster ID, also of a singleton" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft}} {
        set cid [CI 0 cluster_raft_cluster_id]
        restart_server 0 true false
        assert_equal $cid [CI 0 cluster_raft_cluster_id]
    }
}

test "Raft proto: a node that has been in a cluster doesn't start without a cluster ID" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set node_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat a 40]"
        set a_id [string repeat "d" 40]
        set a_addr "127.0.0.1:9991@19991,,tls-port=0,shard-id=[string repeat b 40]"
        raft_join_fake_cluster $cport $a_id $a_addr 00000000000000aa $node_addr
        set dir [lindex [R 0 CONFIG GET dir] 1]
        set nodes_conf "$dir/nodes.conf"
        catch {R 0 SHUTDOWN NOSAVE}

        # E.g. one saved by a version without cluster IDs. A zero CRC isn't
        # checked.
        set fp [open $nodes_conf r]
        set content [read $fp]
        close $fp
        assert {[regsub { clusterId [0-9a-f]+} $content {} content]}
        regsub {crc [0-9a-f]+} $content {crc 0000000000000000} content
        set fp [open $nodes_conf w]
        puts -nonewline $fp $content
        close $fp

        catch {exec $::VALKEY_SERVER_BIN [srv 0 config_file] --port [srv 0 port] --dir $dir} output
        assert_match "*No cluster ID in the cluster config file*" $output

        # Restart cleanly for the teardown.
        set fp [open $nodes_conf w]
        close $fp
        restart_server 0 true true
    }
}

test "Raft proto: a joiner takes the cluster ID and term of the cluster that adds it" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 500}} {
        set cport [expr {[srv 0 port] + 10000}]
        set self_id [R 0 CLUSTER MYID]
        set self_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[R 0 CLUSTER MYSHARDID]"
        set leader_id [string repeat "2" 40]
        set leader_addr "127.0.0.1:9997@19997,,tls-port=0,shard-id=[string repeat 3 40]"
        set cid 0123456789abcdef

        # A joiner that times out takes a new term, so ours gets higher than
        # the other cluster's.
        set fd [raft_connect_fake_node 127.0.0.1 $cport $leader_id $leader_addr $cid]
        raft_send $fd "MEET cluster"
        assert_equal "ADD_ME" [raft_recv $fd]
        # The joiner timeout is 6s, see "joiner reverts to leader after timeout".
        wait_for_condition 100 100 {
            [CI 0 cluster_raft_role] eq "leader"
        } else {
            fail "Joiner did not revert to leader"
        }
        assert_morethan [CI 0 cluster_raft_current_term] 1
        # Our cluster is still fresh, which is saved until we join one.
        set nodes_conf "[lindex [R 0 CONFIG GET dir] 1]/nodes.conf"
        assert_match "* freshCluster 1*" [exec cat $nodes_conf]

        # The other cluster adds us later. We take its cluster ID and term,
        # tell it with JOINED, and accept its entries.
        set ae "AE $leader_id 1 0 0 2 0 2\n"
        append ae "1 NODE_JOIN $leader_id $leader_addr voter\n"
        append ae "1 NODE_JOIN $self_id $self_addr learner"
        raft_send $fd $ae
        assert_equal "JOINED $cid" [raft_recv $fd]
        assert_match "AE_ACK 1 1 2 *" [raft_recv $fd]
        assert_equal $cid [CI 0 cluster_raft_cluster_id]
        assert_equal 1 [CI 0 cluster_raft_current_term]
        assert_equal "learner" [CI 0 cluster_raft_role]
        close $fd

        restart_server 0 true false
        assert_equal $cid [CI 0 cluster_raft_cluster_id]
        assert_no_match "*freshCluster*" [exec cat $nodes_conf]
    }
}

test "Raft proto: a singleton that has applied its own NODE_JOIN can join a cluster" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft}} {
        set cport [expr {[srv 0 port] + 10000}]
        set self_id [R 0 CLUSTER MYID]
        set self_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[R 0 CLUSTER MYSHARDID]"

        # A singleton can add itself to its log before it joins a cluster, e.g.
        # when it retries a proposal after the joiner timeout. Propose the entry
        # from a fake node to avoid depending on the timing.
        set fake_id [string repeat "4" 40]
        set fake_addr "127.0.0.1:9996@19996,,tls-port=0,shard-id=[string repeat 5 40]"
        set fake_fd [raft_connect_fake_node 127.0.0.1 $cport $fake_id $fake_addr [CI 0 cluster_raft_cluster_id]]
        raft_send $fake_fd "PROPOSE NODE_JOIN $self_id $self_addr voter"
        wait_for_condition 50 100 {
            [CI 0 cluster_raft_last_applied] == 1
        } else {
            fail "NODE_JOIN was not applied"
        }
        assert_equal "leader" [CI 0 cluster_raft_role]
        assert_equal 1 [CI 0 cluster_size]

        # Another cluster adds us as a learner. Its leader is the only voter.
        set leader_id [string repeat "2" 40]
        set leader_addr "127.0.0.1:9997@19997,,tls-port=0,shard-id=[string repeat 3 40]"
        set cid 0123456789abcdef
        set fd [raft_connect_fake_node 127.0.0.1 $cport $leader_id $leader_addr $cid]
        set ae "AE $leader_id 1 0 0 2 0 2\n"
        append ae "1 NODE_JOIN $leader_id $leader_addr voter\n"
        append ae "1 NODE_JOIN $self_id $self_addr learner"
        raft_send $fd $ae
        assert_equal "JOINED $cid" [raft_recv $fd]
        assert_match "AE_ACK 1 1 2 *" [raft_recv $fd]
        assert_equal "learner" [CI 0 cluster_raft_role]
        assert_equal 1 [CI 0 cluster_size]

        close $fd
        close $fake_fd
    }
}

test "Raft proto: a singleton that MEETs a cluster joins it without WELCOME" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set self_id [R 0 CLUSTER MYID]
        set self_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[R 0 CLUSTER MYSHARDID]"
        set self_cid [CI 0 cluster_raft_cluster_id]
        set leader_id [string repeat "2" 40]
        set cid 0123456789abcdef

        # We MEET the other cluster's leader, but its WELCOME is lost.
        set fake_cport 0
        set out_fd [raft_listen_and_accept fake_cport 5000 {
            set leader_addr "127.0.0.1:[expr {$fake_cport - 10000}]@${fake_cport},,tls-port=0,shard-id=[string repeat 3 40]"
            set meet_client [valkey_deferring_client]
            $meet_client CLUSTER MEET 127.0.0.1 [expr {$fake_cport - 10000}]
        }]
        set hello [raft_recv $out_fd]
        assert_match "HELLO *" $hello
        assert_equal $self_cid [lindex [split $hello " "] 3]
        assert_equal "MEET fresh" [raft_recv $out_fd]
        raft_send $out_fd "HI $leader_id $leader_addr $cid"
        assert_equal "leader" [CI 0 cluster_raft_role]

        # We also MEET a node that doesn't answer.
        set silent_client [valkey_deferring_client]
        $silent_client CLUSTER MEET 127.0.0.1 9992 19992
        wait_for_blocked_clients_count 2

        # Its cluster adds us. A snapshot makes us step down and take the
        # cluster's ID, which we tell it on both links, and unblocks our MEET.
        set fd [raft_connect_fake_node 127.0.0.1 $cport $leader_id $leader_addr $cid]
        set snapshot "INSTALL_SNAPSHOT $leader_id 1 10 1"
        append snapshot "\n$leader_id $leader_addr master - 0 0 1 connected 0-16383"
        append snapshot "\n$self_id $self_addr master - 0 0 1 connected"
        raft_send $fd $snapshot
        assert_equal "JOINED $cid" [raft_recv $fd]
        assert_match "AE_ACK 1 1 10 *" [raft_recv_until $fd "AE_ACK *"]
        assert_equal "JOINED $cid" [raft_recv_until $out_fd "JOINED *"]
        assert_equal $cid [CI 0 cluster_raft_cluster_id]
        assert_equal "follower" [CI 0 cluster_raft_role]
        assert_equal 1 [CI 0 cluster_raft_current_term]
        assert_equal OK [$meet_client read]
        $meet_client close

        # The MEET of the node that isn't in the snapshot is still pending.
        wait_for_blocked_clients_count 1
        $silent_client close

        # We take a cluster ID only once, so another cluster that has us
        # can't take us, e.g. one whose node we MEET.
        set other_id [string repeat "4" 40]
        set other_addr "127.0.0.1:9996@19996,,tls-port=0,shard-id=[string repeat 5 40]"
        set other_cid fedcba9876543210
        set other_fd [raft_connect_fake_node 127.0.0.1 $cport $other_id $other_addr $other_cid]
        raft_send $other_fd "AE $other_id 5 10 1 10 0 0"
        raft_send $other_fd "HELLO $other_id $other_addr $other_cid"
        raft_recv_until $other_fd "HI *"
        assert_equal $cid [CI 0 cluster_raft_cluster_id]
        assert_equal 1 [CI 0 cluster_raft_current_term]
        assert_equal $leader_id [CI 0 cluster_raft_leader]

        close $other_fd
        close $fd
        close $out_fd
    }
}

test "Raft proto: a joiner takes a cluster ID only once, also before its first entry" {
    # A new node MEETs two clusters by mistake, and both add it. It joins the
    # first one that sends it AE, also if it rejects that AE, so that its log
    # is still empty.
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set self_id [R 0 CLUSTER MYID]
        set self_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[R 0 CLUSTER MYSHARDID]"
        set x_id [string repeat "2" 40]
        set x_addr "127.0.0.1:9997@19997,,tls-port=0,shard-id=[string repeat 3 40]"
        set x_cid 00000000000000aa
        set y_id [string repeat "4" 40]
        set y_addr "127.0.0.1:9996@19996,,tls-port=0,shard-id=[string repeat 5 40]"
        set y_cid 00000000000000bb

        set fd_x [raft_connect_fake_node 127.0.0.1 $cport $x_id $x_addr $x_cid]
        raft_send $fd_x "MEET cluster"
        assert_equal "ADD_ME" [raft_recv $fd_x]
        set fd_y [raft_connect_fake_node 127.0.0.1 $cport $y_id $y_addr $y_cid]
        raft_send $fd_y "MEET cluster"

        # X's first AE is a probe that we reject.
        raft_send $fd_x "AE $x_id 3 5 2 5 0 0"
        assert_equal "JOINED $x_cid" [raft_recv $fd_x]
        assert_match "AE_ACK 3 0 *" [raft_recv $fd_x]
        assert_equal "JOINED $x_cid" [raft_recv $fd_y]
        assert_equal $x_cid [CI 0 cluster_raft_cluster_id]
        assert_equal 0 [CI 0 cluster_raft_last_applied]

        # Y's AE is dropped.
        raft_send $fd_y "AE $y_id 1 0 0 2 0 2\n1 NODE_JOIN $y_id $y_addr voter\n1 NODE_JOIN $self_id $self_addr learner"
        raft_send $fd_y "HELLO $y_id $y_addr $y_cid"
        assert_match "HI *" [raft_recv_until $fd_y "HI *"]
        assert_equal $x_cid [CI 0 cluster_raft_cluster_id]
        assert_equal 3 [CI 0 cluster_raft_current_term]
        assert_equal 0 [CI 0 cluster_raft_last_applied]

        close $fd_y
        close $fd_x

        # After a restart, we're the leader of a cluster with X's cluster ID,
        # but we must not tell X that it was removed.
        restart_server 0 true false
        assert_equal leader [CI 0 cluster_raft_role]
        set fd_x [raft_connect_fake_node 127.0.0.1 $cport $x_id $x_addr $x_cid]
        raft_send $fd_x "MEET cluster"
        assert_equal "WELCOME" [raft_recv $fd_x]
        close $fd_x
    }
}

test "Raft proto: messages of a node that joins us are dropped until its JOINED" {
    # It got our MEET with its old cluster ID in HI.
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set self_cid [CI 0 cluster_raft_cluster_id]
        set fake_id [string repeat "a" 40]
        set cid 0123456789abcdef

        # We MEET a new node, which asks to join us.
        set fake_cport 0
        set fd [raft_listen_and_accept fake_cport 5000 {
            set fake_addr "127.0.0.1:[expr {$fake_cport - 10000}]@${fake_cport},,tls-port=0,shard-id=[string repeat b 40]"
            set meet_client [valkey_deferring_client]
            $meet_client CLUSTER MEET 127.0.0.1 [expr {$fake_cport - 10000}]
        }]
        assert_match "HELLO *" [raft_recv $fd]
        assert_equal "MEET fresh" [raft_recv $fd]
        raft_send $fd "HI $fake_id $fake_addr $cid"
        raft_send $fd "ADD_ME"
        assert_equal OK [$meet_client read]
        $meet_client close
        raft_recv_until $fd "AE *"

        # It proposes to forget nodes we don't have, which we answer with
        # UNCHANGED, once it has taken our cluster ID.
        set x1 [string repeat "1" 40]
        set x2 [string repeat "2" 40]
        raft_send $fd "PROPOSE NODE_FORGET $x1 0"
        raft_send $fd "JOINED $self_cid"
        raft_send $fd "PROPOSE NODE_FORGET $x2 0"
        assert_match "UNCHANGED * NODE_FORGET $x2 0" [raft_recv_until $fd "UNCHANGED *"]

        close $fd
    }
}

test "Raft proto: HELLO goes before what was queued while connecting" {
    # The peer drops other messages until HELLO tells it who we are, e.g. a
    # proposal that a follower sends to its leader while it reconnects.
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set self_id [R 0 CLUSTER MYID]
        set self_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[R 0 CLUSTER MYSHARDID]"
        set cid 00000000000000aa
        set listen [raft_listen l_cport]
        set l_id [string repeat "2" 40]
        set l_addr "127.0.0.1:[expr {$l_cport - 10000}]@$l_cport,,tls-port=0,shard-id=[string repeat 3 40]"

        # We join the cluster of the leader L, and connect to it.
        set fd [raft_connect_fake_node 127.0.0.1 $cport $l_id $l_addr $cid]
        raft_send $fd "MEET cluster"
        assert_equal "ADD_ME" [raft_recv $fd]
        raft_send $fd "AE $l_id 1 0 0 2 0 2\n1 NODE_JOIN $l_id $l_addr voter\n1 NODE_JOIN $self_id $self_addr learner"
        assert_equal "JOINED $cid" [raft_recv $fd]
        assert_match "AE_ACK *" [raft_recv $fd]
        set out [raft_accept $listen]
        assert_match "HELLO $self_id *" [raft_recv $out]
        raft_send $out "HI $l_id $l_addr $cid"

        # Our link to L is dropped, so the proposal waits for a new one, and
        # is queued while it connects.
        set listen [raft_listen l_cport $l_cport]
        set rd [valkey_deferring_client]
        $rd write [format_command DEBUG CLUSTERLINK KILL to $l_id][format_command CLUSTER ADDSLOTS 100]
        $rd flush
        assert_equal OK [$rd read]
        set out2 [raft_accept $listen]
        assert_match "HELLO $self_id *" [raft_recv $out2]
        assert_match "PROPOSE SLOT_CHANGE *" [raft_recv_until $out2 "PROPOSE *"]

        $rd close
        foreach f [list $out2 $out $fd] {close $f}
    }
}

test "Raft proto: a node whose cluster shrank to just itself acts like a cluster" {
    # Only a fresh cluster joins another cluster. Another cluster may still have
    # a node that has had peers, and could take it. It needs CLUSTER RESET first.
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set self_id [R 0 CLUSTER MYID]
        set self_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[R 0 CLUSTER MYSHARDID]"
        set self_cid [CI 0 cluster_raft_cluster_id]
        set f_id [string repeat "a" 40]
        set f_cid 0123456789abcdef
        set y_id [string repeat "4" 40]
        set y_addr "127.0.0.1:9996@19996,,tls-port=0,shard-id=[string repeat 5 40]"
        set y_cid 00000000000000bb

        # We add a new node F after our MEET, and forget it.
        set f_cport 0
        set fd_f [raft_listen_and_accept f_cport 5000 {
            set f_addr "127.0.0.1:[expr {$f_cport - 10000}]@${f_cport},,tls-port=0,shard-id=[string repeat b 40]"
            set meet_client [valkey_deferring_client]
            $meet_client CLUSTER MEET 127.0.0.1 [expr {$f_cport - 10000}]
        }]
        assert_match "HELLO *" [raft_recv $fd_f]
        assert_equal "MEET fresh" [raft_recv $fd_f]
        raft_send $fd_f "HI $f_id $f_addr $f_cid"
        raft_send $fd_f "ADD_ME"
        assert_equal OK [$meet_client read]
        $meet_client close
        wait_for_condition 50 100 {
            [cluster_has_flag [cluster_get_node_by_id 0 $f_id] learner]
        } else {
            fail "F wasn't added"
        }
        assert_equal OK [R 0 CLUSTER FORGET $f_id]
        close $fd_f

        # Another cluster that has us sends AE, which we drop.
        set fd_y [raft_connect_fake_node 127.0.0.1 $cport $y_id $y_addr $y_cid]
        raft_send $fd_y "AE $y_id 5 0 0 2 0 2\n1 NODE_JOIN $y_id $y_addr voter\n1 NODE_JOIN $self_id $self_addr learner"
        raft_send $fd_y "HELLO $y_id $y_addr $y_cid"
        assert_match "HI *" [raft_recv_until $fd_y "HI *"]
        assert_equal $self_cid [CI 0 cluster_raft_cluster_id]
        assert_equal leader [CI 0 cluster_raft_role]
        close $fd_y

        # In MEET we act like a cluster, also after a restart. A MEET from
        # another cluster is rejected, and a new node that MEETs us is added.
        restart_server 0 true false
        wait_for_condition 50 100 {
            [CI 0 cluster_raft_role] eq "leader"
        } else {
            fail "The node didn't elect itself"
        }
        set fd_y [raft_connect_fake_node 127.0.0.1 $cport $y_id $y_addr $y_cid]
        raft_send $fd_y "MEET cluster"
        assert_equal "MEET_REJECTED" [raft_recv $fd_y]
        set p_id [string repeat "e" 40]
        set p_addr "127.0.0.1:9995@19995,,tls-port=0,shard-id=[string repeat c 40]"
        set fd_p [raft_connect_fake_node 127.0.0.1 $cport $p_id $p_addr 00000000000000ee]
        raft_send $fd_p "MEET fresh"
        assert_equal "WELCOME" [raft_recv $fd_p]
        assert_equal leader [CI 0 cluster_raft_role]
        assert_equal $self_cid [CI 0 cluster_raft_cluster_id]

        # Our own MEET says that we're in a cluster.
        set q_cport 0
        set fd_q [raft_listen_and_accept q_cport 5000 {
            set rd [valkey_deferring_client]
            $rd CLUSTER MEET 127.0.0.1 [expr {$q_cport - 10000}]
        }]
        assert_match "HELLO *" [raft_recv $fd_q]
        assert_equal "MEET cluster" [raft_recv $fd_q]

        $rd close
        foreach fd [list $fd_q $fd_p $fd_y] {close $fd}
    }
}

# Two nodes with our cluster ID connect to us before we're elected. One was
# removed. The other one's NODE_JOIN is in our log but we haven't applied it.
foreach voters {1 2} {
    test "Raft proto: a new leader tells only the removed node that it was removed (voters=$voters)" {
        start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000}} {
            lassign [raft_join_fake_leader] fd out leader leader_shard self
            set cport [expr {[srv 0 port] + 10000}]
            set cid [CI 0 cluster_raft_cluster_id]
            set old_id [string repeat a 40]
            set old_addr "127.0.0.1:9992@19992,,tls-port=0,shard-id=[string repeat 2 40]"
            set new_id [string repeat f 40]
            set new_addr "127.0.0.1:9993@19993,,tls-port=0,shard-id=[string repeat 3 40]"
            set old_fd [raft_connect_fake_node 127.0.0.1 $cport $old_id $old_addr $cid]
            set new_fd [raft_connect_fake_node 127.0.0.1 $cport $new_id $new_addr $cid]

            set join "1 NODE_JOIN $new_id $new_addr learner"
            if {$voters == 1} {
                # The only voter elects itself and appends no no-op.
                raft_send $fd "AE $leader 1 3 1 4 0 2\n1 DEL_VOTER $leader\n$join"
                raft_recv_until $fd "AE_ACK 1 1 5 *"
                raft_send $fd "TIMEOUT_NOW 1"
            } else {
                raft_send $fd "AE $leader 1 3 1 3 0 1\n$join"
                raft_recv_until $fd "AE_ACK 1 1 4 *"
                raft_send $fd "TIMEOUT_NOW 1"
                raft_recv_until $out "VOTE_REQ $self 2 *"
                raft_send $out "VOTE 2 1"
                set noop [raft_recv_until $out "AE *\n2 NOOP*"]

                # We're the leader but can't tell them apart yet.
                foreach link [list $old_fd $new_fd] {
                    raft_send $link "MEET cluster"
                    assert_equal "WELCOME" [raft_recv $link]
                }
                raft_reply_ae_ack $out $noop 0
            }

            assert_equal "REMOVED 2" [raft_recv $old_fd]
            raft_send $new_fd "MEET cluster"
            assert_equal "WELCOME" [raft_recv $new_fd]
            foreach link [list $fd $out $old_fd $new_fd] {close $link}
        }
    }
}

test "Raft proto: REMOVED is only accepted from our cluster and not from an earlier term" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000}} {
        lassign [raft_join_fake_leader] fd out leader leader_shard self
        set cport [expr {[srv 0 port] + 10000}]
        raft_send $fd "AE $leader 2 3 1 4 0 1\n2 SLOT_CHANGE - 0 $self 0 42"
        raft_recv_until $fd "AE_ACK 2 1 4 *"

        set other_addr "127.0.0.1:9992@19992,,tls-port=0,shard-id=[string repeat 2 40]"
        set other_fd [raft_connect_fake_node 127.0.0.1 $cport [string repeat a 40] $other_addr 00000000000000aa]
        raft_send $other_fd "REMOVED 3"
        raft_send $other_fd "MEET cluster"
        assert_equal "MEET_REJECTED" [raft_recv $other_fd]
        raft_send $fd "REMOVED 1"
        raft_send $fd "MEET cluster"
        assert_equal "WELCOME" [raft_recv $fd]
        assert_equal follower [CI 0 cluster_raft_role]
        assert_equal 1 [CI 0 cluster_slots_assigned]

        # In our own cluster and term. We also missed that our slot moved.
        set client [valkey_deferring_client]
        $client CLUSTER ADDSLOTS 43
        raft_recv_until $out "PROPOSE SLOT_CHANGE *"
        raft_send $out "REMOVED 2"
        wait_for_condition 100 50 {
            [CI 0 cluster_raft_role] eq "learner"
        } else {
            fail "REMOVED was ignored"
        }
        assert_equal 0 [CI 0 cluster_slots_assigned]
        assert_error "*removed from its cluster*CLUSTER RESET*" {$client read}
        assert_error "*removed from its cluster*CLUSTER RESET*" {R 0 CLUSTER ADDSLOTS 44}
        $client close
        foreach link [list $fd $out $other_fd] {close $link}
    }
}

test "Raft proto: a node that gets REMOVED keeps its log and vote" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000}} {
        lassign [raft_join_fake_leader] fd out leader leader_shard self
        set cid [CI 0 cluster_raft_cluster_id]
        # We ack an entry and vote for the leader in term 2.
        raft_send $fd "AE $leader 1 3 1 3 0 1\n1 SLOT_CHANGE - 0 $self 0 42"
        raft_recv_until $fd "AE_ACK 1 1 4 *"
        raft_send $fd "VOTE_REQ $leader 2 4 1"
        assert_equal "VOTE 2 1" [raft_recv_until $fd "VOTE *"]
        raft_send $fd "REMOVED 2"
        wait_for_condition 50 100 {
            [CI 0 cluster_known_nodes] == 1
        } else {
            fail "REMOVED was ignored"
        }

        # Another member asks for our vote: in the same term, without our entry
        # and with it.
        set id [string repeat a 40]
        set addr "127.0.0.1:9992@19992,,tls-port=0,shard-id=[string repeat 2 40]"
        set fd2 [raft_connect_fake_node 127.0.0.1 [expr {[srv 0 port] + 10000}] $id $addr $cid]
        foreach {request reply} {"2 4 1" "VOTE 2 0" "3 3 1" "VOTE 3 0" "4 4 1" "VOTE 4 1"} {
            raft_send $fd2 "VOTE_REQ $id $request"
            assert_equal $reply [raft_recv_until $fd2 "VOTE *"]
        }
        foreach link [list $fd $out $fd2] {close $link}
    }
}

test "Raft proto: a removed node that MEETs the leader gets REMOVED before WELCOME" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000}} {
        set out [raft_join_fake_follower [string repeat a 40] [string repeat b 40]]
        set addr "127.0.0.1:9992@19992,,tls-port=0,shard-id=[string repeat 2 40]"
        set fd [raft_connect 127.0.0.1 [expr {[srv 0 port] + 10000}]]
        set hello [raft_msg "HELLO [string repeat c 40] $addr [CI 0 cluster_raft_cluster_id]"]
        puts -nonewline $fd "$hello[raft_msg "MEET cluster"]"
        flush $fd
        assert_match "HI *" [raft_recv $fd]
        assert_match "REMOVED *" [raft_recv $fd]
        close $fd
        close $out
    }
}

test "Raft proto: a leader ignores REMOVED in its own term" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000}} {
        set fd [raft_join_fake_follower [string repeat a 40] [string repeat b 40]]
        raft_send $fd "REMOVED [CI 0 cluster_raft_current_term]"
        raft_send $fd "MEET cluster"
        raft_recv_until $fd "WELCOME"
        assert_equal leader [CI 0 cluster_raft_role]
        close $fd
    }
}

test "Raft proto: a node removed from its cluster can't MEET before CLUSTER RESET" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set node_id [R 0 CLUSTER MYID]
        set node_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat a 40]"
        set l_id [string repeat "d" 40]
        set l_addr "127.0.0.1:9991@19991,,tls-port=0,shard-id=[string repeat b 40]"
        set m_id [string repeat "e" 40]
        set m_addr "127.0.0.1:9992@19992,,tls-port=0,shard-id=[string repeat c 40]"
        set m_cid 00000000000000ee

        set cid [CI 0 cluster_raft_cluster_id]
        set fd [raft_connect_fake_node 127.0.0.1 $cport $l_id $l_addr $cid]
        set log "1 NODE_JOIN $l_id $l_addr voter\n1 NODE_JOIN $node_id $node_addr learner"
        raft_send $fd "AE $l_id 1 0 0 2 0 2\n$log"
        wait_for_condition 50 100 {
            [CI 0 cluster_raft_role] eq "learner" && [CI 0 cluster_known_nodes] == 2
        } else {
            fail "the node didn't join"
        }

        # Commands that are still pending when we are removed fail.
        set rd [valkey_deferring_client]
        $rd cluster meet 127.0.0.1 9992 19992
        set rd2 [valkey_deferring_client]
        $rd2 cluster addslots 1
        wait_for_blocked_clients_count 2
        # The leader's final AE can commit both our failure and our removal.
        raft_send $fd "AE $l_id 1 2 1 4 0 2\n1 NODE_FAIL $node_id\n1 NODE_FORGET $node_id 0"
        wait_for_condition 50 100 {
            [CI 0 cluster_known_nodes] == 1
        } else {
            fail "the node wasn't removed"
        }
        assert {![cluster_has_flag [cluster_get_myself 0] fail]}
        foreach client [list $rd $rd2] {
            assert_error "*removed from its cluster*CLUSTER RESET*" {$client read}
            $client close
        }
        close $fd

        # Also after a restart, both ways: our MEET, and a MEET from another
        # cluster.
        restart_server 0 true false
        assert_equal learner [CI 0 cluster_raft_role]
        assert {![cluster_has_flag [cluster_get_myself 0] fail]}
        assert_error "*CLUSTER RESET*" {R 0 CLUSTER MEET 127.0.0.1 9992 19992}
        set fd [raft_connect_fake_node 127.0.0.1 $cport $m_id $m_addr $m_cid]
        raft_send $fd "MEET cluster"
        assert_equal "MEET_REJECTED forgotten" [raft_recv_until $fd "MEET_REJECTED*"]
        close $fd

        R 0 CLUSTER RESET
        set fd [raft_connect_fake_node 127.0.0.1 $cport $m_id $m_addr $m_cid]
        raft_send $fd "MEET cluster"
        assert_equal ADD_ME [raft_recv_until $fd "ADD_ME"]
        assert_equal joiner [CI 0 cluster_raft_role]
        close $fd
    }
}

test "Raft proto: CLUSTER MEET of a node removed from its cluster fails" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set listen_p [raft_listen p_cport]
        set p_port [expr {$p_cport - 10000}]
        set p_id [string repeat "e" 40]
        set p_addr "127.0.0.1:$p_port@$p_cport,,tls-port=0,shard-id=[string repeat c 40]"
        set rd [valkey_deferring_client]
        $rd cluster meet 127.0.0.1 $p_port $p_cport
        set fd_p [raft_accept $listen_p]
        assert_match "HELLO *" [raft_recv $fd_p]
        assert_match "MEET fresh" [raft_recv $fd_p]
        raft_send $fd_p "HI $p_id $p_addr 00000000000000ee"
        raft_send $fd_p "MEET_REJECTED forgotten"
        assert_error "*removed from its cluster*CLUSTER RESET*" {$rd read}
        assert_equal leader [CI 0 cluster_raft_role]
        $rd close
        close $fd_p
    }
}

test "Raft proto: SET_REPLICA_OF of a node that owns slots is rejected" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        # --------------------------------------------------------------------------
        # L leads a cluster of L and us (voters). L commits:
        # - Slot 100 to us
        # - Us as L's replica
        # Pre-validation allows both, but apply must reject the second: a replica
        # that owns a slot crashes on clusterSetPrimary's assert that it owns none
        # --------------------------------------------------------------------------
        set cport [expr {[srv 0 port] + 10000}]

        # Setup
        set self_id [R 0 CLUSTER MYID]
        set self_shard [string repeat a 40]
        set self_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=$self_shard"

        set l_id [string repeat "1" 40]
        set l_shard [string repeat b 40]
        set l_addr "127.0.0.1:9991@19991,,tls-port=0,shard-id=$l_shard"

        set cid [CI 0 cluster_raft_cluster_id]
        set fd [raft_connect_fake_node 127.0.0.1 $cport $l_id $l_addr $cid]
        raft_send $fd "MEET cluster"
        assert_match "ADD_ME*" [raft_recv $fd]

        set entries [list \
            "1 NODE_JOIN $l_id $l_addr voter" \
            "1 NODE_JOIN $self_id $self_addr voter" \
            "1 SLOT_CHANGE - 0 $self_id 0 100" \
            "1 SET_REPLICA_OF $self_id $self_shard 0 $l_id $l_shard 0"]
        raft_send $fd "AE $l_id 1 0 0 4 0 4\n[join $entries \n]"
        assert_match "AE_ACK 1 1 4 *" [raft_recv_until $fd "AE_ACK *"]

        set me [get_myself 0]
        assert_equal - [dict get $me slaveof]       ; # We're still a primary
        assert_equal {100} [dict get $me slots]     ; # that owns slot 100

        close $fd
    }
}

test "Raft proto: SET_REPLICA_OF doesn't move a primary away from its replicas" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        # --------------------------------------------------------------------------
        # L leads a cluster of L and us (voters). L commits:
        # - Us as L's replica, and slot 100 to L
        # - FAILOVER us to primary, so L becomes our replica
        # - Our stale CLUSTER REPLICATE NO ONE
        # The last entry must not move us and slot 100 to a new shard, away from
        # our replica L
        # --------------------------------------------------------------------------
        set cport [expr {[srv 0 port] + 10000}]

        # Setup
        set self_id [R 0 CLUSTER MYID]
        set self_shard [string repeat a 40]
        set self_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=$self_shard"

        set l_id [string repeat "1" 40]
        set l_shard [string repeat b 40]
        set l_addr "127.0.0.1:9991@19991,,tls-port=0,shard-id=$l_shard"

        set new_shard [string repeat e 40]

        set cid [CI 0 cluster_raft_cluster_id]
        set fd [raft_connect_fake_node 127.0.0.1 $cport $l_id $l_addr $cid]
        raft_send $fd "MEET cluster"
        assert_match "ADD_ME*" [raft_recv $fd]

        set entries [list \
            "1 NODE_JOIN $l_id $l_addr voter" \
            "1 NODE_JOIN $self_id $self_addr voter" \
            "1 SET_REPLICA_OF $self_id $self_shard 0 $l_id $l_shard 0" \
            "1 SLOT_CHANGE - 0 $l_id 1 100" \
            "1 FAILOVER $self_id $l_id $l_shard 1" \
            "1 SET_REPLICA_OF $self_id $l_shard 2 - $new_shard 0"]
        raft_send $fd "AE $l_id 1 0 0 6 0 6\n[join $entries \n]"
        assert_match "AE_ACK 1 1 6 *" [raft_recv_until $fd "AE_ACK *"]

        set me [get_myself 0]
        assert_equal - [dict get $me slaveof]                                    ; # We're a primary
        assert_equal {100} [dict get $me slots]                                  ; # that owns slot 100
        assert_equal $self_id [dict get [cluster_get_node_by_id 0 $l_id] slaveof]; # L replicates us
        assert_equal [shard_of 0 $self_id] [shard_of 0 $l_id]                    ; # in our shard

        close $fd
    }
}

test "Raft proto: SET_REPLICA_OF is rejected when attempting to promote an existing primary" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        # --------------------------------------------------------------------------
        # L leads a cluster of L and us (voters). L owns every slot and we
        # replicate L:
        # - We run CLUSTER REPLICATE NO ONE, proposing our promotion
        # - L commits FAILOVER us to primary and we accept a write
        # - L commits our proposal, now stale
        # Retrying the promotion should fail locally. Reporting success would
        # make the command flush the data we now serve.
        # --------------------------------------------------------------------------
        set cport [expr {[srv 0 port] + 10000}]

        # Setup
        set self_id [R 0 CLUSTER MYID]
        set self_shard [string repeat a 40]
        set self_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=$self_shard"

        set listen_l [raft_listen l_cport]
        set l_id [string repeat "1" 40]
        set l_shard [string repeat b 40]
        set l_addr "127.0.0.1:[expr {$l_cport - 10000}]@$l_cport,,tls-port=0,shard-id=$l_shard"

        set cid [CI 0 cluster_raft_cluster_id]
        set fd [raft_connect_fake_node 127.0.0.1 $cport $l_id $l_addr $cid]
        raft_send $fd "MEET cluster"
        assert_match "ADD_ME*" [raft_recv $fd]

        # L sends everything up to the FAILOVER, but commits only up to us
        # replicating L (4)
        set entries [list \
            "1 NODE_JOIN $l_id $l_addr voter" \
            "1 NODE_JOIN $self_id $self_addr voter" \
            "1 SLOT_CHANGE - 0 $l_id 0 0-16383" \
            "1 SET_REPLICA_OF $self_id $self_shard 0 $l_id $l_shard 0" \
            "1 FAILOVER $self_id $l_id $l_shard 1"]
        raft_send $fd "AE $l_id 1 0 0 4 0 5\n[join $entries \n]"
        assert_match "AE_ACK 1 1 5 *" [raft_recv_until $fd "AE_ACK *"]
        set out_l [raft_accept $listen_l]

        # We propose our promotion
        set rd [valkey_deferring_client]
        $rd cluster replicate no one
        set propose [raft_recv_until $out_l "PROPOSE SET_REPLICA_OF *"]
        set entry [string range $propose [string length "PROPOSE "] end]

        # Write as the new primary before our stale promotion is applied.
        raft_send $fd "AE $l_id 1 5 1 5 0 0"
        assert_match "AE_ACK 1 1 5 *" [raft_recv_until $fd "AE_ACK *"]
        assert_equal OK [R 0 SET foo bar]
        raft_send $fd "AE $l_id 1 5 1 6 0 1\n1 $entry"
        assert_match "AE_ACK 1 1 6 *" [raft_recv_until $fd "AE_ACK *"]
        assert_error "*rejected*" {$rd read}            ; # The promotion fails
        assert_equal bar [R 0 GET foo]                  ; # Our data isn't flushed

        $rd close
        close $fd
        close $out_l
    }
}

test "Raft proto: SET_REPLICA_OF to create a replica of a JOINING node is rejected" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        # --------------------------------------------------------------------------
        # L leads a cluster of L and us (voters)
        # X connects to us before its NODE_JOIN, so we hold it as JOINING. Nodes
        # it doesn't connect to don't hold it
        # L commits us as X's replica: every node should reject it, as one without
        # X does, so we stay a primary
        # --------------------------------------------------------------------------
        set cport [expr {[srv 0 port] + 10000}]

        # Setup
        set self_id [R 0 CLUSTER MYID]
        set self_shard [string repeat a 40]
        set self_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=$self_shard"

        set l_id [string repeat "1" 40]
        set l_addr "127.0.0.1:9991@19991,,tls-port=0,shard-id=[string repeat b 40]"

        set x_id [string repeat "7" 40]
        set x_shard [string repeat e 40]
        set x_addr "127.0.0.1:9997@19997,,tls-port=0,shard-id=$x_shard"

        set cid [CI 0 cluster_raft_cluster_id]
        set fd [raft_connect_fake_node 127.0.0.1 $cport $l_id $l_addr $cid]
        raft_send $fd "MEET cluster"
        assert_match "ADD_ME*" [raft_recv $fd]

        set entries [list \
            "1 NODE_JOIN $l_id $l_addr voter" \
            "1 NODE_JOIN $self_id $self_addr voter"]
        raft_send $fd "AE $l_id 1 0 0 2 0 2\n[join $entries \n]"
        assert_match "AE_ACK 1 1 2 *" [raft_recv_until $fd "AE_ACK *"]

        # X says HELLO, so we hold it as JOINING
        set x_fd [raft_connect_fake_node 127.0.0.1 $cport $x_id $x_addr $cid]
        assert_not_equal {} [cluster_get_node_by_id 0 $x_id]

        raft_send $fd "AE $l_id 1 2 1 3 0 1\n1 SET_REPLICA_OF $self_id $self_shard 0 $x_id $x_shard 0"
        assert_match "AE_ACK 1 1 3 *" [raft_recv_until $fd "AE_ACK *"]

        assert_equal - [dict get [get_myself 0] slaveof]    ; # We're still a primary

        close $x_fd
        close $fd
    }
}

test "Raft proto: SET_REPLICA_OF to create a replica from a JOINING node is rejected" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        # --------------------------------------------------------------------------
        # L leads a cluster of L and us (voters)
        # X connects to us before its NODE_JOIN, so we hold it as JOINING. Nodes
        # it doesn't connect to don't hold it
        # L commits X as L's replica: every node should reject it, as one without
        # X does, so X replicates nothing
        # --------------------------------------------------------------------------
        set cport [expr {[srv 0 port] + 10000}]

        # Setup
        set self_id [R 0 CLUSTER MYID]
        set self_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat a 40]"

        set l_id [string repeat "1" 40]
        set l_shard [string repeat b 40]
        set l_addr "127.0.0.1:9991@19991,,tls-port=0,shard-id=$l_shard"

        set x_id [string repeat "7" 40]
        set x_shard [string repeat e 40]
        set x_addr "127.0.0.1:9997@19997,,tls-port=0,shard-id=$x_shard"

        set cid [CI 0 cluster_raft_cluster_id]
        set fd [raft_connect_fake_node 127.0.0.1 $cport $l_id $l_addr $cid]
        raft_send $fd "MEET cluster"
        assert_match "ADD_ME*" [raft_recv $fd]

        set entries [list \
            "1 NODE_JOIN $l_id $l_addr voter" \
            "1 NODE_JOIN $self_id $self_addr voter"]
        raft_send $fd "AE $l_id 1 0 0 2 0 2\n[join $entries \n]"
        assert_match "AE_ACK 1 1 2 *" [raft_recv_until $fd "AE_ACK *"]

        # X says HELLO, so we hold it as JOINING
        set x_fd [raft_connect_fake_node 127.0.0.1 $cport $x_id $x_addr $cid]
        assert_not_equal {} [cluster_get_node_by_id 0 $x_id]

        raft_send $fd "AE $l_id 1 2 1 3 0 1\n1 SET_REPLICA_OF $x_id $x_shard 0 $l_id $l_shard 0"
        assert_match "AE_ACK 1 1 3 *" [raft_recv_until $fd "AE_ACK *"]

        assert_equal - [dict get [cluster_get_node_by_id 0 $x_id] slaveof]    ; # X doesn't replicate L

        close $x_fd
        close $fd
    }
}

test "Raft proto: SLOT_CHANGE to move slots to a replica is rejected" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        # --------------------------------------------------------------------------
        # L leads a cluster of L and us (voters). L commits:
        # - Us as L's replica
        # - Slot 100 to us
        # Pre-validation allows both, but apply must reject the second: a replica
        # must not own slots
        # --------------------------------------------------------------------------
        set cport [expr {[srv 0 port] + 10000}]

        # Setup
        set self_id [R 0 CLUSTER MYID]
        set self_shard [string repeat a 40]
        set self_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=$self_shard"

        set l_id [string repeat "1" 40]
        set l_shard [string repeat b 40]
        set l_addr "127.0.0.1:9991@19991,,tls-port=0,shard-id=$l_shard"

        set cid [CI 0 cluster_raft_cluster_id]
        set fd [raft_connect_fake_node 127.0.0.1 $cport $l_id $l_addr $cid]
        raft_send $fd "MEET cluster"
        assert_match "ADD_ME*" [raft_recv $fd]

        set entries [list \
            "1 NODE_JOIN $l_id $l_addr voter" \
            "1 NODE_JOIN $self_id $self_addr voter" \
            "1 SET_REPLICA_OF $self_id $self_shard 0 $l_id $l_shard 0" \
            "1 SLOT_CHANGE - 0 $self_id 1 100"]
        raft_send $fd "AE $l_id 1 0 0 4 0 4\n[join $entries \n]"
        assert_match "AE_ACK 1 1 4 *" [raft_recv_until $fd "AE_ACK *"]

        assert_equal $l_id [dict get [get_myself 0] slaveof]    ; # We're still L's replica
        assert_equal {} [R 0 CLUSTER SLOTS]                     ; # and slot 100 is unassigned

        close $fd
    }
}

test "Raft proto: SLOT_CHANGE to a forgotten node is rejected" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        # --------------------------------------------------------------------------
        # L leads a cluster of L and us (voters) and T (learner). L commits:
        # - Slot 5 to us
        # - NODE_FORGET T
        # - Slot 5 to T
        # T no longer exists when the last entry applies, so it must be rejected:
        # we keep slot 5
        # --------------------------------------------------------------------------
        set cport [expr {[srv 0 port] + 10000}]

        # Setup
        set self_id [R 0 CLUSTER MYID]
        set self_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat a 40]"

        set l_id [string repeat "1" 40]
        set l_addr "127.0.0.1:9991@19991,,tls-port=0,shard-id=[string repeat b 40]"

        set t_id [string repeat "4" 40]
        set t_addr "127.0.0.1:9994@19994,,tls-port=0,shard-id=[string repeat f 40]"

        set cid [CI 0 cluster_raft_cluster_id]
        set fd [raft_connect_fake_node 127.0.0.1 $cport $l_id $l_addr $cid]
        raft_send $fd "MEET cluster"
        assert_match "ADD_ME*" [raft_recv $fd]

        set entries [list \
            "1 NODE_JOIN $l_id $l_addr voter" \
            "1 NODE_JOIN $self_id $self_addr voter" \
            "1 NODE_JOIN $t_id $t_addr learner" \
            "1 SLOT_CHANGE - 0 $self_id 0 5" \
            "1 NODE_FORGET $t_id 0" \
            "1 SLOT_CHANGE $self_id 0 $t_id 0 5"]
        raft_send $fd "AE $l_id 1 0 0 6 0 6\n[join $entries \n]"
        assert_match "AE_ACK 1 1 6 *" [raft_recv_until $fd "AE_ACK *"]

        assert_equal {} [cluster_get_node_by_id 0 $t_id]    ; # T is forgotten
        assert_equal {5} [dict get [get_myself 0] slots]    ; # We still own slot 5

        close $fd
    }
}

test "Raft proto: SLOT_CHANGE to a JOINING node is rejected" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        # --------------------------------------------------------------------------
        # L leads a cluster of L and us (voters). We own slot 100
        # X connects to us before its NODE_JOIN, so we hold it as JOINING. Nodes
        # it doesn't connect to don't hold it
        # L commits slot 100 to X: every node should reject it, as one without X
        # does, so we keep slot 100
        # --------------------------------------------------------------------------
        set cport [expr {[srv 0 port] + 10000}]

        # Setup
        set self_id [R 0 CLUSTER MYID]
        set self_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat a 40]"

        set l_id [string repeat "1" 40]
        set l_addr "127.0.0.1:9991@19991,,tls-port=0,shard-id=[string repeat b 40]"

        set x_id [string repeat "7" 40]
        set x_addr "127.0.0.1:9997@19997,,tls-port=0,shard-id=[string repeat e 40]"

        set cid [CI 0 cluster_raft_cluster_id]
        set fd [raft_connect_fake_node 127.0.0.1 $cport $l_id $l_addr $cid]
        raft_send $fd "MEET cluster"
        assert_match "ADD_ME*" [raft_recv $fd]

        set entries [list \
            "1 NODE_JOIN $l_id $l_addr voter" \
            "1 NODE_JOIN $self_id $self_addr voter" \
            "1 SLOT_CHANGE - 0 $self_id 0 100"]
        raft_send $fd "AE $l_id 1 0 0 3 0 3\n[join $entries \n]"
        assert_match "AE_ACK 1 1 3 *" [raft_recv_until $fd "AE_ACK *"]

        # X says HELLO, so we hold it as JOINING
        set x_fd [raft_connect_fake_node 127.0.0.1 $cport $x_id $x_addr $cid]
        assert_not_equal {} [cluster_get_node_by_id 0 $x_id]

        raft_send $fd "AE $l_id 1 3 1 4 0 1\n1 SLOT_CHANGE $self_id 0 $x_id 0 100"
        assert_match "AE_ACK 1 1 4 *" [raft_recv_until $fd "AE_ACK *"]

        assert_equal {100} [dict get [get_myself 0] slots]    ; # We still own slot 100

        close $x_fd
        close $fd
    }
}

test "Raft proto: NODE_FORGET of a JOINING node doesn't bump its shard's epoch" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        # --------------------------------------------------------------------------
        # L leads a cluster of L and us (voters) and P (learner)
        # X was in P's shard and was forgotten while down
        # X restarts and connects to us, announcing its old shard
        #
        # When X reconnects to us, it announces its old shard, so it is held as
        # JOINING in P's shard. However, nodes it doesn't connect to don't hold this
        # state. When we commit NODE_FORGET X, all nodes should apply the same state.
        # X should be treated as already forgotten, and the shard epoch should be unchanged
        # --------------------------------------------------------------------------
        set cport [expr {[srv 0 port] + 10000}]

        # Setup
        set self_id [R 0 CLUSTER MYID]
        set self_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat a 40]"

        set l_id [string repeat "1" 40]
        set l_shard [string repeat b 40]
        set l_addr "127.0.0.1:9991@19991,,tls-port=0,shard-id=$l_shard"

        set x_id [string repeat "7" 40]
        set x_addr "127.0.0.1:9997@19997,,tls-port=0,shard-id=$l_shard"

        set cid [CI 0 cluster_raft_cluster_id]
        set fd [raft_connect_fake_node 127.0.0.1 $cport $l_id $l_addr $cid]
        raft_send $fd "MEET cluster"
        assert_match "ADD_ME*" [raft_recv $fd]

        set entries [list \
            "1 NODE_JOIN $l_id $l_addr voter" \
            "1 NODE_JOIN $self_id $self_addr voter"]
        raft_send $fd "AE $l_id 1 0 0 2 0 2\n[join $entries \n]"
        assert_match "AE_ACK 1 1 2 *" [raft_recv_until $fd "AE_ACK *"]

        # X says HELLO in L's shard, so we hold it as JOINING
        set x_fd [raft_connect_fake_node 127.0.0.1 $cport $x_id $x_addr $cid]
        assert_not_equal {} [cluster_get_node_by_id 0 $x_id]

        raft_send $fd "AE $l_id 1 2 1 3 0 1\n1 NODE_FORGET $x_id 0"
        assert_match "AE_ACK 1 1 3 *" [raft_recv_until $fd "AE_ACK *"]

        assert_equal 0 [dict get [cluster_get_node_by_id 0 $l_id] config_epoch]    ; # L's shard epoch is unchanged

        close $x_fd
        close $fd
    }
}

test "Raft proto: the leader reconnects to a failed node that doesn't dial back" {
    # Scaled up under valgrind, where this margin before node_timeout/2
    # can run out before the test below even gets there.
    set node_timeout [expr {$::valgrind ? 10000 : 1000}]
    start_server [list overrides [list cluster-enabled yes cluster-protocol raft cluster-node-timeout $node_timeout]] {
        # --------------------------------------------------------------------------
        # We lead a cluster of us (voter) and F (learner)
        # F goes down. We commit NODE_FAIL F.
        # F listens again, but never dials us, like a node that doesn't know us
        # because we joined while it was down. Only our own dials can bring it back.
        # A freshly connected link must be given time to ack, not be killed
        # immediately by the next failure-detection pass.
        # --------------------------------------------------------------------------
        set f_id [string repeat "a" 40]
        set fd [raft_join_fake_follower $f_id [string repeat "b" 40]]
        set f_cport [lindex [fconfigure $fd -sockname] 2]

        # F goes down
        close $fd
        wait_for_condition 100 100 {
            "fail" in [dict get [cluster_get_node_by_id 0 $f_id] flags]
        } else {
            fail "F wasn't marked as failed"
        }

        # F is back. We dial on a fixed backoff, so this allows several dials
        set established [CI 0 total_cluster_links_established_outbound]
        set listen_fd [raft_listen port $f_cport]
        test_defer [list catch [list close $listen_fd]] ;# raft_accept closes it, unless we fail first
        wait_for_condition 100 100 {
            [CI 0 total_cluster_links_established_outbound] > $established
        } else {
            fail "The leader never reconnected to F"
        }

        # Identify as F so the leader doesn't free this link for staying
        # silent, then confirm it survives node_timeout/2, its window to
        # get an AE_ACK through. A premature drop can't hide behind a
        # later successful retry: our listener is already gone.
        set fd2 [raft_accept $listen_fd]
        set f_addr "127.0.0.1:[expr {$f_cport - 10000}]@$f_cport,,tls-port=0,shard-id=[string repeat "b" 40]"
        assert_match "HELLO *" [raft_recv $fd2]
        set cid [CI 0 cluster_raft_cluster_id]
        raft_send $fd2 "HI $f_id $f_addr $cid"

        fconfigure $fd2 -blocking 0 -translation binary
        set closed 0
        # Between the bug's close (fast) and the real node_timeout/2 deadline.
        set deadline [expr {[clock milliseconds] + $node_timeout / 2 * 3 / 5}]
        while {[clock milliseconds] < $deadline} {
            read $fd2 65536
            if {[eof $fd2]} {
                set closed 1
                break
            }
            after 10
        }
        close $fd2
        assert_equal 0 $closed
    }
}

test "Raft proto: outbound reconnect to a dead peer is throttled" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 4000}} {
        # F goes down, but a listener takes its place so each reconnect
        # attempt completes (and gets closed) instead of being refused
        # outright, letting us count how often the leader dials.
        set f_id [string repeat "a" 40]
        set fd [raft_join_fake_follower $f_id [string repeat "b" 40]]
        set f_cport [lindex [fconfigure $fd -sockname] 2]
        close $fd

        wait_for_condition 100 100 {
            "fail" in [dict get [cluster_get_node_by_id 0 $f_id] flags]
        } else {
            fail "F wasn't marked as failed"
        }

        set ::dial_count 0
        set listen_fd [socket -server {apply {{fd addr port} {
            incr ::dial_count
            close $fd
        }}} -myaddr 127.0.0.1 $f_cport]
        test_defer [list catch [list close $listen_fd]]

        set ::wait_done 0
        after 2000 {set ::wait_done 1}
        vwait ::wait_done

        # Backoff is cluster-node-timeout/20 = 200ms here, so 2 seconds
        # should yield roughly 10 dials. Without it, cron retries every
        # 100ms (CLUSTER_CRON_PERIOD_MS), i.e. roughly 20. Leave generous
        # slack for scheduling jitter while still catching a regression to
        # unthrottled retries.
        assert {$::dial_count > 0}
        assert {$::dial_count < 15}
    }
}

test "Raft proto: HELLO from a member doesn't change its shard or address" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        # --------------------------------------------------------------------------
        # L leads a cluster of L and us (voters), and Q, P and R (learners)
        # Q owns slot 100, and R replicates P
        # L commits P as Q's replica, which takes R along into Q's shard
        # R missed that, so it reconnects with its old nodes.conf, and its HELLO
        # says it's still in P's shard
        # L then commits two failovers, stamped with the shards in the log:
        #   - First, R takes over from Q
        #   - Second, Q takes back over from R
        # If the HELLO moved R back to P's shard, we skip the second FAILOVER
        # ("shard mismatch") and R stays primary here, unlike on every other node
        # --------------------------------------------------------------------------
        set cport [expr {[srv 0 port] + 10000}]

        # Setup
        set self_id [R 0 CLUSTER MYID]
        set self_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat a 40]"

        set l_id [string repeat 1 40]
        set l_addr "127.0.0.1:9991@19991,,tls-port=0,shard-id=[string repeat b 40]"
        set cid 00000000000000aa

        set q_id [string repeat 2 40]
        set q_shard [string repeat c 40]
        set q_addr "127.0.0.1:9992@19992,,tls-port=0,shard-id=$q_shard"

        set p_id [string repeat 3 40]
        set p_shard [string repeat d 40]
        set p_addr "127.0.0.1:9993@19993,,tls-port=0,shard-id=$p_shard"

        set r_id [string repeat 4 40]
        set r_shard [string repeat e 40]
        set r_addr "127.0.0.1:9994@19994,,tls-port=0,shard-id=$r_shard"

        # Once L is a member, only its address in NODE_JOIN counts
        set fd [raft_connect_fake_node 127.0.0.1 $cport $l_id "$l_addr,availability-zone=old" $cid]
        raft_send $fd "MEET cluster"
        assert_match "ADD_ME*" [raft_recv $fd]

        # L commits the cluster, R as P's replica, then P as Q's replica
        set entries [list \
            "1 NODE_JOIN $l_id $l_addr voter" \
            "1 NODE_JOIN $self_id $self_addr voter" \
            "1 NODE_JOIN $q_id $q_addr learner" \
            "1 NODE_JOIN $p_id $p_addr learner" \
            "1 NODE_JOIN $r_id $r_addr learner" \
            "1 SLOT_CHANGE - 0 $q_id 0 100" \
            "1 SET_REPLICA_OF $r_id $r_shard 0 $p_id $p_shard 0" \
            "1 SET_REPLICA_OF $p_id $p_shard 1 $q_id $q_shard 0"]
        set n [llength $entries]
        raft_send $fd "AE $l_id 1 0 0 $n 0 $n\n[join $entries \n]"
        assert_match "AE_ACK 1 1 $n *" [raft_recv_until $fd "AE_ACK *"]

        assert_no_match "*availability-zone*" [R 0 CLUSTER SHARDS]

        # R reconnects, saying it's in P's shard and at another address
        set r_fd [raft_connect_fake_node 127.0.0.1 $cport $r_id \
            "127.0.0.1:9995@19995,old.host,tls-port=0,shard-id=$p_shard" $cid]

        # R should actually stay in Q's shard and at its committed address
        assert_equal $q_shard [shard_of 0 $r_id]
        assert_equal "127.0.0.1:9994@19994" [dict get [cluster_get_node_by_id 0 $r_id] addr]

        # L commits R taking over from Q, then Q taking back over
        set entries [list \
            "1 FAILOVER $r_id $q_id $q_shard 1" \
            "1 FAILOVER $q_id $r_id $q_shard 2"]
        raft_send $fd "AE $l_id 1 $n 1 [expr {$n + 2}] 1 2\n[join $entries \n]"
        assert_match "AE_ACK 1 1 [expr {$n + 2}] *" [raft_recv_until $fd "AE_ACK *"]

        # Probe with an AE we know is rejected, read in a later pass, as an end marker
        raft_send $fd "AE $l_id 1 1000 1 0 2 0"
        raft_recv_until $fd "AE_ACK 1 0 *"

        # Q is primary of slot 100 again, R is its replica, and R is in Q's shard
        assert [cluster_node_is_replica_of 0 $r_id $q_id]
        assert_equal {100} [dict get [cluster_get_node_by_id 0 $q_id] slots]
        assert_equal $q_shard [shard_of 0 $r_id]

        close $r_fd
        close $fd
    }
}

test "Raft proto: a reset member is invited only after its NODE_FORGET is applied" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        # --------------------------------------------------------------------------
        # Handles a scenario where a node, X, is soft reset and changes shards.
        # - Initially, X is a member of a shard OLD
        # - On reset, X takes on a new shard id NEW
        # - When X MEETs us, its NODE_FORGET is in our log before we apply it
        # - X is still a member, so when NODE_JOIN is built it carries shard OLD
        # - We don't invite X until after its NODE_FORGET is applied
        # - This allows X to MEET us and be invited with shard NEW
        # This happens via snapshot so we can capture a state where the initial
        # NODE_JOIN is trimmed from the log.
        # --------------------------------------------------------------------------
        set cport [expr {[srv 0 port] + 10000}]

        # Setup
        set self_id [R 0 CLUSTER MYID]
        set self_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat a 40]"

        set l_id [string repeat 1 40]
        set listen_l [raft_listen l_cport]
        set l_addr "127.0.0.1:[expr {$l_cport - 10000}]@$l_cport,,tls-port=0,shard-id=[string repeat b 40]"
        set cid 00000000000000aa

        set x_id [string repeat 2 40]
        set x_old_addr "127.0.0.1:9992@19992,,tls-port=0,shard-id=[string repeat c 40]"
        set x_new_shard [string repeat d 40]
        set x_new_addr "127.0.0.1:9992@19992,,tls-port=0,shard-id=$x_new_shard"
        set x_cid 00000000000000bb

        set fd [raft_connect_fake_node 127.0.0.1 $cport $l_id $l_addr $cid]
        raft_send $fd "MEET cluster"
        assert_match "ADD_ME*" [raft_recv $fd]
        set snapshot "INSTALL_SNAPSHOT $l_id 1 10 1"
        append snapshot "\n$l_id $l_addr master - 0 0 1 connected 0-16383"
        append snapshot "\n$self_id $self_addr master - 0 0 1 connected"
        append snapshot "\n$x_id $x_old_addr master - 0 0 1 connected"
        raft_send $fd $snapshot
        assert_match "AE_ACK 1 1 10 *" [raft_recv_until $fd "AE_ACK *"]

        set out [raft_accept $listen_l]
        assert_match "HELLO *" [raft_recv $out]
        raft_send $out "HI $l_id $l_addr $cid"

        # L appends X's NODE_FORGET without committing it
        raft_send $fd "AE $l_id 1 10 1 10 1 1\n1 NODE_FORGET $x_id 1"
        assert_match "AE_ACK 1 1 11 *" [raft_recv_until $fd "AE_ACK *"]

        # X MEETs us while it's still a member here
        set x_fd [raft_connect_fake_node 127.0.0.1 $cport $x_id $x_new_addr $x_cid]
        raft_send $x_fd "MEET fresh"
        assert_equal "WELCOME" [raft_recv $x_fd]

        # L commits the NODE_FORGET, and X MEETs us again
        raft_send $fd "AE $l_id 1 11 1 11 2 0"
        assert_match "AE_ACK 1 1 11 *" [raft_recv_until $fd "AE_ACK *"]
        close $x_fd
        set x_fd [raft_connect_fake_node 127.0.0.1 $cport $x_id $x_new_addr $x_cid]
        raft_send $x_fd "MEET fresh"
        assert_equal "WELCOME" [raft_recv $x_fd]

        # The first proposal L receives is X's NODE_JOIN, with NEW
        assert_match "PROPOSE NODE_JOIN $x_id *shard-id=$x_new_shard*" [raft_recv $out]

        close $x_fd
        close $out
        close $fd
    }
}

} ;# tags
