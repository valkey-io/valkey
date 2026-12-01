# Test the raft cluster bus protocol by simulating cluster nodes from Tcl.
# A single valkey-server is started and we connect to its cluster bus port,
# speaking the raft wire protocol directly.

# Cluster ID of the last message received by raft_recv, as 16 hex digits.
set ::raft_last_cluster_id ""

# Build a raft wire message: "RAFT" + 4-byte big-endian length + 8-byte
# big-endian cluster ID + payload. By default the message has the server's
# cluster ID, as if we were in its cluster.
proc raft_msg {payload {cluster_id ""}} {
    if {$cluster_id eq ""} {set cluster_id [CI 0 cluster_raft_cluster_id]}
    set len [expr {16 + [string length $payload]}]
    set hdr "RAFT"
    append hdr [binary format I $len]
    append hdr [binary format H16 $cluster_id]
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
proc raft_send {fd payload {cluster_id ""}} {
    puts -nonewline $fd [raft_msg $payload $cluster_id]
    flush $fd
}

# Read a raft message from a cluster bus connection. Returns the payload.
proc raft_recv {fd {timeout 5000}} {
    # Read 16-byte header
    fconfigure $fd -blocking 0
    set deadline [expr {[clock milliseconds] + $timeout}]
    set hdr ""
    while {[string length $hdr] < 16} {
        append hdr [read $fd [expr {16 - [string length $hdr]}]]
        if {[string length $hdr] < 16} {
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
    binary scan [string range $hdr 8 15] H16 ::raft_last_cluster_id
    set paylen [expr {$totlen - 16}]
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

# Listen on a random port for one connection. Sets the listen port in the
# upvar port_var and returns the listening fd, to be passed to raft_accept.
proc raft_listen {port_var} {
    upvar $port_var listen_port
    set key [incr ::_raft_listen_seq]
    set ::_raft_accepted($key) ""
    set listen_fd [socket -server [list _raft_on_accept $key] -myaddr 127.0.0.1 0]
    set ::_raft_listen_key($listen_fd) $key
    set listen_port [lindex [fconfigure $listen_fd -sockname] 2]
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

# Listen on a random port, run optional setup code, accept one connection, close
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
# Returns the connected fd.
proc raft_connect_fake_node {host cport fake_id fake_addr} {
    set fd [raft_connect $host $cport]
    raft_send $fd "HELLO $fake_id $fake_addr"
    set reply [raft_recv $fd]
    assert_match "HI *" $reply
    return $fd
}

# Parse an AE message and reply with AE_ACK.
# Returns the last log index after applying the entries.
proc raft_reply_ae_ack {fd ae_msg repl_offset} {
    set lines [split $ae_msg "\n"]
    set fields [split [lindex $lines 0] " "]
    # AE <leader-id> <term> <prev-log-idx> <prev-log-term> <commit> <round> <count>
    set term [lindex $fields 2]
    set prev_idx [lindex $fields 3]
    set count [lindex $fields 7]
    set last_index [expr {$prev_idx + $count}]
    raft_send $fd "AE_ACK $term 1 $last_index [lindex $fields 6] $repl_offset"
    return $last_index
}

source tests/support/cluster_raft.tcl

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
        raft_send $fd "HELLO $fake_id $fake_addr singleton"

        # Expect HI back (response to our HELLO).
        set reply [raft_recv $fd]
        assert_match "HI *" $reply

        close $fd
    }
}

test "Raft proto: singleton steps down on MEET from singleton" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft}} {
        set port [srv 0 port]
        set cport [expr {$port + 10000}]

        # Singleton is its own leader.
        assert_equal [R 0 CLUSTER MYID] [CI 0 cluster_raft_leader]

        # Send HELLO + MEET(singleton) from a fake singleton.
        set fake_id [string repeat "c" 40]
        set fake_addr "127.0.0.1:9998@19998,,tls-port=0,shard-id=[string repeat d 40]"
        set cid 0123456789abcdef
        set fd [raft_connect 127.0.0.1 $cport]
        raft_send $fd "HELLO $fake_id $fake_addr" $cid
        raft_send $fd "MEET singleton" $cid
        set reply [raft_recv $fd]
        assert_match "HI *" $reply
        set reply [raft_recv $fd]
        assert_match "ADD_ME" $reply

        # After step-down, leader should be empty (unknown), and we have the
        # cluster ID of the node that MEETs us.
        assert_equal "" [CI 0 cluster_raft_leader]
        assert_equal "joiner" [CI 0 cluster_raft_role]
        assert_equal $cid [CI 0 cluster_raft_cluster_id]
        assert_equal $cid $::raft_last_cluster_id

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
        raft_send $fd "HELLO $fake_id $fake_addr"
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
        set cid 0123456789abcdef
        set fd [raft_connect 127.0.0.1 $cport]
        raft_send $fd "HELLO $fake_id $fake_addr" $cid
        raft_send $fd "MEET singleton" $cid
        raft_recv $fd; raft_recv $fd
        assert_equal "joiner" [CI 0 cluster_raft_role]
        close $fd

        # Timeout is 3x500ms = 1.5s. Wait up to 5s for slow CI.
        wait_for_condition 50 100 {
            [CI 0 cluster_raft_role] eq "leader"
        } else {
            fail "Joiner did not revert to leader"
        }

        # We are a new cluster again, not the one we tried to join, which
        # is ignored if it adds us now.
        assert {[CI 0 cluster_raft_cluster_id] ni [list $cid 0000000000000000]}
        set node_addr "127.0.0.1:$port@$cport,,tls-port=0,shard-id=[string repeat b 40]"
        set log "1 NODE_JOIN $fake_id $fake_addr voter\n1 NODE_JOIN [R 0 CLUSTER MYID] $node_addr learner"
        set term [CI 0 cluster_raft_current_term]
        set fd [raft_connect_fake_node 127.0.0.1 $cport $fake_id $fake_addr]
        raft_send $fd "AE $fake_id 5 0 0 2 0 2\n$log" $cid
        raft_send $fd "HELLO $fake_id $fake_addr" $cid
        assert_match "HI *" [raft_recv_until $fd "HI *"]
        assert_equal leader [CI 0 cluster_raft_role]
        assert_equal $term [CI 0 cluster_raft_current_term]
        close $fd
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
        raft_send $fd "HELLO $leader_id $leader_addr"
        set reply [raft_recv $fd]
        assert_match "HI *" $reply

        set ae "AE $leader_id 1 0 0 2 0 2\n"
        append ae "1 NODE_JOIN $self_id $self_addr voter\n"
        append ae "1 NODE_JOIN $learner_id $learner_addr learner"
        raft_send $fd $ae
        set reply [raft_recv $fd]
        assert_match "AE_ACK 1 1 2 *" $reply
        assert_equal 1 [CI 0 cluster_size]
        assert_match "*learner*" [raft_cluster_nodes_line [srv 0 client] $learner_id]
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
        assert {![string match "*learner*" [raft_cluster_nodes_line [srv 0 client] $learner_id]]}

        set ae "AE $leader_id 1 3 1 4 0 1\n"
        append ae "1 DEL_VOTER $learner_id"
        raft_send $fd $ae
        set reply [raft_recv $fd]
        assert_match "AE_ACK 1 1 4 *" $reply
        assert_equal 1 [CI 0 cluster_size]
        assert_match "*learner*" [raft_cluster_nodes_line [srv 0 client] $learner_id]

        set ae "AE $leader_id 1 4 1 5 0 1\n"
        append ae "1 NODE_FORGET $learner_id 0"
        raft_send $fd $ae
        set reply [raft_recv $fd]
        assert_match "AE_ACK 1 1 5 *" $reply
        assert_equal 1 [CI 0 cluster_size]
        assert_equal "" [raft_cluster_nodes_line [srv 0 client] $learner_id]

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

        set fd [raft_connect_fake_node 127.0.0.1 $cport $leader_id $leader_addr]
        set ae "AE $leader_id 1 0 0 3 0 4\n"
        append ae "1 NODE_JOIN $self_id $self_addr voter\n"
        append ae "1 NODE_JOIN $leader_id $leader_addr voter\n"
        append ae "1 NODE_JOIN $removed_id $removed_addr voter\n"
        append ae "1 DEL_VOTER $removed_id"
        raft_send $fd $ae
        assert_match "AE_ACK 1 1 4 *" [raft_recv $fd]
        assert_equal 3 [CI 0 cluster_size]

        # The removed node is elected and commits DEL_VOTER with its no-op.
        set fd_removed [raft_connect_fake_node 127.0.0.1 $cport $removed_id $removed_addr]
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
            set leader_fd [raft_connect_fake_node 127.0.0.1 $cport $fake_id $fake_addr]
            set ae "AE $fake_id 2 0 0 2 0 3\n"
            append ae "2 NODE_JOIN $self_id $self_addr voter\n"
            append ae "2 NODE_JOIN $fake_id $fake_addr voter\n"
            append ae "2 DEL_VOTER $self_id"
            raft_send $leader_fd $ae
            assert_match "AE_ACK 2 1 3 *" [raft_recv $leader_fd]
        }]
        assert_match "HELLO *" [raft_recv $fd]
        raft_send $fd "HI $fake_id $fake_addr"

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
        raft_send $fd "HELLO $fake_id $fake_addr"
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

test "Raft proto: PRE_VOTE granted after node-timeout even with randomized election timeout" {
    # The leader lease uses the base node-timeout, not the randomized election
    # timeout. If the lease used the randomized timeout (up to 2x node-timeout),
    # a voter could incorrectly deny pre-votes from candidates that have
    # legitimately detected a failed leader.
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set node_id [R 0 CLUSTER MYID]
        set leader_id [string repeat "d" 40]
        set leader_addr "127.0.0.1:9995@19995,,tls-port=0,shard-id=[string repeat e 40]"

        # Connect as a fake peer and form a 2-node cluster via MEET.
        set fd1 [raft_connect 127.0.0.1 $cport]
        raft_send $fd1 "HELLO $leader_id $leader_addr"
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

        # Leader goes silent. Wait just over node-timeout for lease to expire.
        after 1100

        # The old leader comes back as a candidate, sends PRE_VOTE_REQ.
        # Its log is at least as up-to-date (same 2 entries at term 1).
        set prevote_term [expr {$term + 1}]
        raft_send $fd1 "PRE_VOTE_REQ $leader_id $prevote_term 2 1"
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
        set fd [raft_connect_fake_node 127.0.0.1 $cport $leader_id $leader_addr]
        raft_send $fd "MEET cluster"
        assert_match "ADD_ME*" [raft_recv $fd]
        set node_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat a 40]"
        raft_send $fd "AE $leader_id 1 0 0 2 0 2\n1 NODE_JOIN $leader_id $leader_addr voter\n1 NODE_JOIN $node_id $node_addr voter"
        assert_match "AE_ACK *" [raft_recv $fd]
        close $fd

        # After a restart, the persisted leader has no lease.
        restart_server 0 true false
        assert_equal $leader_id [CI 0 cluster_raft_leader]
        set fd [raft_connect_fake_node 127.0.0.1 $cport $leader_id $leader_addr]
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
        set fd [raft_connect_fake_node 127.0.0.1 $cport $leader_id $leader_addr]
        raft_send $fd "MEET cluster"
        assert_match "ADD_ME*" [raft_recv $fd]
        raft_send $fd "AE $leader_id 1 0 0 3 0 3\n1 NODE_JOIN $leader_id $leader_addr voter\n1 NODE_JOIN $node_id $node_addr voter\n1 NODE_JOIN $c_id $c_addr voter"
        assert_match "AE_ACK 1 1 *" [raft_recv $fd]
        assert_equal 3 [CI 0 cluster_raft_last_applied]
        raft_send $fd "HELLO $leader_id $leader_addr"
        assert_match "HI *" [raft_recv $fd]
        set fd_c [raft_connect_fake_node 127.0.0.1 $cport $c_id $c_addr]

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
        set myself_line [raft_cluster_nodes_line [srv 0 client] $node_id]
        assert_match "*,mynode.example.com *" $myself_line
        assert_match "*nofailover*" [lindex $myself_line 2]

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
        append snapshot "\n$node_id $node_addr master - 0 0 1 connected"
        append snapshot "\n$c_id $c_addr master - 0 0 1 connected 0"
        raft_send $fd $snapshot
        while {![string match "AE_ACK *" [set reply [raft_recv $fd]]]} {}
        assert_match "AE_ACK 1 1 20 *" $reply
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

        set fd [raft_connect_fake_node 127.0.0.1 $cport $leader_id $leader_addr]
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
        close $fd

        # All committed entries must be in nodes.conf, so the node starts
        # after a crash.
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
        set fd [raft_connect_fake_node 127.0.0.1 $cport $leader_id $leader_addr]
        raft_send $fd "MEET cluster"
        assert_match "ADD_ME*" [raft_recv $fd]
        set fd_d [raft_connect_fake_node 127.0.0.1 $cport $d_id $d_addr]
        raft_send $fd_d "MEET singleton"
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

test "Raft proto: PRE_VOTE granted when no leader lease is active" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set candidate1 [string repeat "g" 40]
        set addr1 "127.0.0.1:9994@19994,,tls-port=0,shard-id=[string repeat h 40]"
        set candidate2 [string repeat "i" 40]
        set addr2 "127.0.0.1:9993@19993,,tls-port=0,shard-id=[string repeat j 40]"

        # Link 1: move node from singleton leader -> follower by higher-term VOTE_REQ.
        set fd1 [raft_connect 127.0.0.1 $cport]
        raft_send $fd1 "HELLO $candidate1 $addr1"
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
        raft_send $fd2 "HELLO $candidate2 $addr2"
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
        raft_send $fd_seed "HELLO $seed_id $seed_addr"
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
        raft_send $fd_vote "HELLO $voter_id $voter_addr"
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
        raft_send $fd_prevote "HELLO $stale_id $stale_addr"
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
            raft_send $leader_fd "HELLO $fake_id $fake_addr"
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
        raft_send $fd "HI $fake_id $fake_addr"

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
        raft_send $fd "HELLO $leader_id $leader_addr 1 3 2"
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

# Have the server under test MEET a fake node, which joins as a follower.
# Returns the leader's connection to the fake node after the first AE_ACK.
proc raft_join_fake_follower {fake_id fake_shard} {
    # Start listening before MEET so the leader can connect.
    set cport 0
    set fd [raft_listen_and_accept cport 5000 {
        set fake_port [expr {$cport - 10000}]
        set fake_addr "127.0.0.1:${fake_port}@${cport},,tls-port=0,shard-id=$fake_shard"

        # Send CLUSTER MEET without waiting for reply (it blocks until
        # NODE_JOIN commits, which needs our AE_ACK).
        set meet_client [valkey_deferring_client]
        $meet_client CLUSTER MEET 127.0.0.1 $fake_port
    }]

    # Leader sends HELLO + MEET(singleton).
    set reply [raft_recv $fd 5000]
    assert_match "HELLO *" $reply
    set reply [raft_recv $fd 5000]
    assert_match "MEET *" $reply

    # Reply with HI + ADD_ME (fake node steps down, asks to be added).
    raft_send $fd "HI $fake_id $fake_addr"
    raft_send $fd "ADD_ME"

    # Leader receives ADD_ME, invites us, commits NODE_JOIN, sends AE.
    # Reply with offset=0.
    set reply [raft_recv $fd 5000]
    assert_match "AE *" $reply
    raft_reply_ae_ack $fd $reply 0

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
        set reply [raft_recv $fd 5000]
        assert_match "AE *" $reply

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

test "Raft proto: leader backs off next_index to the follower's last index on rejection" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set fd [raft_join_fake_follower [string repeat "a" 40] [string repeat "b" 40]]

        for {set j 0} {$j < 20} {incr j} {
            R 0 config set cluster-announce-hostname "host-$j.com"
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

        # Heartbeat interval is election_timeout/10 (>= 2s here).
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

# Send CLUSTER ADDVOTER on rd until the leader appends it. The learner's last
# ACK and the command are on different connections, so the leader may get the
# command first and reject it because the learner doesn't have the whole log.
proc raft_propose_add_voter {rd id} {
    for {set i 0} {$i < 50} {incr i} {
        set appended [count_log_message 0 "Leader appended ADD_VOTER"]
        set rejected [count_log_message 0 "rejecting ADD_VOTER"]
        $rd CLUSTER ADDVOTER $id
        wait_for_condition 100 10 {
            [count_log_message 0 "Leader appended ADD_VOTER"] > $appended ||
            [count_log_message 0 "rejecting ADD_VOTER"] > $rejected
        } else {
            fail "ADDVOTER was neither appended nor rejected"
        }
        if {[count_log_message 0 "Leader appended ADD_VOTER"] > $appended} return
        assert_error "*rejected*" {$rd read}
        after 10
    }
    fail "ADDVOTER kept being rejected"
}

test "Raft proto: an entry commits on a quorum of voters, learners don't count" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 5000}} {
        # Join all first: with two voters, a join needs a voter's ACK.
        set learner_fd [raft_join_fake_follower [string repeat "a" 40] [string repeat "b" 40]]
        foreach c {c d e} {
            lappend voter_ids [string repeat $c 40]
            lappend voter_fds [raft_join_fake_follower [lindex $voter_ids end] [string repeat "f" 40]]
        }
        lassign $voter_fds a_fd b_fd c_fd

        # ADDVOTER needs the learner to have the whole log. All voters ack it.
        set added {}
        foreach id $voter_ids fd $voter_fds {
            raft_ack_until $fd [CI 0 cluster_raft_last_applied]
            set target [expr {[CI 0 cluster_raft_commit_index] + 1}]
            set rd [valkey_deferring_client]
            raft_propose_add_voter $rd $id
            foreach v $added { raft_ack_until $v $target }
            assert_equal OK [$rd read]
            $rd close
            lappend added $fd
        }
        assert_equal 4 [CI 0 cluster_size]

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
        foreach fd [list $learner_fd $a_fd $b_fd $c_fd] { close $fd }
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
        raft_send $fd1 "HELLO $leader_id $leader_addr"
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
        set fd_a [raft_connect_fake_node 127.0.0.1 $cport $a_id $a_addr]
        raft_send $fd_a "AE $a_id 2 0 0 2 0 2\n2 NODE_JOIN $node_id $node_addr voter\n2 NODE_JOIN $a_id $a_addr voter"
        assert_match "AE_ACK 2 1 2 *" [raft_recv $fd_a]
        set out_a [raft_accept $listen_a]
        assert_match "HELLO *" [raft_recv $out_a]
        raft_send $out_a "HI $a_id $a_addr"

        # A grants the pre-vote and the vote.
        assert_match "PRE_VOTE_REQ $node_id 3 *" [raft_recv_until $out_a "PRE_VOTE_REQ *" 10000]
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
        # Without ACKs, the leader drops the link after half the node timeout.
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

test "Raft proto: proposal waits for a new leader instead of expiring" {
    # The leader goes silent after receiving a proposal, and a new leader
    # shows up more than 2x node-timeout later. The proposal is resent to the
    # new leader, which restarts its expiry, so it commits more than 3x
    # node-timeout after it was made instead of failing with TIMEOUT.
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set node_id [R 0 CLUSTER MYID]
        set node_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat a 40]"
        set a_id [string repeat "d" 40]
        set b_id [string repeat "e" 40]

        # Listeners for the node's outbound links to the fake nodes A and B.
        set listen_a [raft_listen a_cport]
        set listen_b [raft_listen b_cport]
        set a_addr "127.0.0.1:[expr {$a_cport - 10000}]@$a_cport,,tls-port=0,shard-id=[string repeat b 40]"
        set b_addr "127.0.0.1:[expr {$b_cport - 10000}]@$b_cport,,tls-port=0,shard-id=[string repeat c 40]"

        # A forms a cluster of three voters (A, B and the node) and leads it.
        set fd_a [raft_connect_fake_node 127.0.0.1 $cport $a_id $a_addr]
        raft_send $fd_a "MEET cluster"
        assert_match "ADD_ME*" [raft_recv $fd_a]
        raft_send $fd_a "AE $a_id 1 0 0 3 0 3\n1 NODE_JOIN $a_id $a_addr voter\n1 NODE_JOIN $node_id $node_addr voter\n1 NODE_JOIN $b_id $b_addr voter"
        assert_match "AE_ACK *" [raft_recv $fd_a]
        set out_a [raft_accept $listen_a]
        set out_b [raft_accept $listen_b]
        assert_match "HELLO *" [raft_recv $out_a]
        raft_send $out_a "HI $a_id $a_addr"
        assert_match "HELLO *" [raft_recv $out_b]
        raft_send $out_b "HI $b_id $b_addr"

        # The node proposes a slot change to A, which never replies.
        set rd [valkey_deferring_client]
        set start [clock milliseconds]
        $rd cluster addslots 0
        set propose [raft_recv_until $out_a "PROPOSE SLOT_CHANGE *"]
        set entry [string range $propose [string length "PROPOSE "] end]

        # B becomes leader in term 2, more than 2x node-timeout later. The node
        # resends the proposal to B.
        after 2500
        set fd_b [raft_connect_fake_node 127.0.0.1 $cport $b_id $b_addr]
        raft_send $fd_b "AE $b_id 2 3 1 3 0 0"
        assert_equal $propose [raft_recv_until $out_b "PROPOSE *"]

        # B commits it more than 3x node-timeout after it was first proposed.
        after 1000
        raft_send $fd_b "AE $b_id 2 3 1 4 0 1\n2 $entry"
        assert_equal {OK} [$rd read]
        assert_morethan [expr {[clock milliseconds] - $start}] 3000

        $rd close
        foreach fd [list $fd_a $fd_b $out_a $out_b] {close $fd}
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

        set fd [raft_connect_fake_node 127.0.0.1 $cport $a_id $a_addr]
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
        set fd_a [raft_connect_fake_node 127.0.0.1 $cport $a_id $a_addr]
        raft_send $fd_a "MEET cluster"
        assert_match "ADD_ME*" [raft_recv $fd_a]
        raft_send $fd_a "AE $a_id 1 0 0 2 0 2\n1 NODE_JOIN $a_id $a_addr voter\n1 NODE_JOIN $node_id $node_addr voter"
        assert_match "AE_ACK *" [raft_recv $fd_a]
        set out_a [raft_accept $listen_a]
        assert_match "HELLO *" [raft_recv $out_a]
        raft_send $out_a "HI $a_id $a_addr"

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
        set fd_a [raft_connect_fake_node 127.0.0.1 $cport $a_id $a_addr]
        raft_send $fd_a "MEET cluster"
        assert_match "ADD_ME*" [raft_recv $fd_a]
        raft_send $fd_a "AE $a_id 1 0 0 2 0 2\n1 NODE_JOIN $a_id $a_addr voter\n1 NODE_JOIN $node_id $node_addr voter"
        assert_match "AE_ACK *" [raft_recv $fd_a]
        set out_a [raft_accept $listen_a]
        assert_match "HELLO *" [raft_recv $out_a]
        raft_send $out_a "HI $a_id $a_addr"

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
        set fd_a [raft_connect_fake_node 127.0.0.1 $cport $a_id $a_addr]
        raft_send $fd_a "MEET cluster"
        assert_match "ADD_ME*" [raft_recv $fd_a]
        raft_send $fd_a "AE $a_id 1 0 0 2 0 2\n1 NODE_JOIN $a_id $a_addr voter\n1 NODE_JOIN $node_id $node_addr voter"
        assert_match "AE_ACK *" [raft_recv $fd_a]
        set out_a [raft_accept $listen_a]
        assert_match "HELLO *" [raft_recv $out_a]
        raft_send $out_a "HI $a_id $a_addr"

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
        set listen_a [raft_listen a_cport]
        set a_addr "127.0.0.1:[expr {$a_cport - 10000}]@$a_cport,,tls-port=0,shard-id=[string repeat b 40]"
        set fd_a [raft_connect_fake_node 127.0.0.1 $cport $a_id $a_addr]
        raft_send $fd_a "MEET cluster"
        assert_match "ADD_ME*" [raft_recv $fd_a]
        raft_send $fd_a "AE $a_id 1 0 0 2 0 2\n1 NODE_JOIN $a_id $a_addr voter\n1 NODE_JOIN $node_id $node_addr voter"
        assert_match "AE_ACK *" [raft_recv $fd_a]
        set out_a [raft_accept $listen_a]
        assert_match "HELLO *" [raft_recv $out_a]
        raft_send $out_a "HI $a_id $a_addr"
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
        set fd [raft_join_fake_follower $f_id [string repeat "9" 40]]
        R 0 cluster addslots 0
        raft_ack_until_idle $fd

        # Make F a voter, so the quorum is both of us.
        set rd [valkey_deferring_client]
        $rd cluster addvoter $f_id
        assert_equal OK [$rd read]
        $rd close
        assert_equal 2 [CI 0 cluster_size]
        set last [raft_ack_until_idle $fd]
        set commit [CI 0 cluster_raft_commit_index]
        set term [CI 0 cluster_raft_current_term]

        # F forwards a SETSLOT NODE for the current owner. The leader sends an
        # AE with a new round.
        set entry "SLOT_CHANGE $node_id 1 $node_id 1 0"
        raft_send $fd "PROPOSE $entry"
        set round [lindex [raft_ae_header [raft_recv_until $fd "AE *"]] 6]

        # An ACK of an older round doesn't confirm it. A malformed proposal
        # follows, which gets REJECT right away. If the ACK had confirmed
        # the read, UNCHANGED would come first on the same link.
        raft_send $fd "AE_ACK $term 1 $last [expr {$round - 1}] 0"
        raft_send $fd "PROPOSE SLOT_CHANGE $node_id 1 $node_id 1 16384"
        while {![string match "REJECT *" [set msg [raft_recv $fd]]]} {
            assert_no_match "UNCHANGED *" $msg
        }

        # An ACK of that round confirms it, with nothing appended for it.
        raft_send $fd "AE_ACK $term 1 $last $round 0"
        assert_equal "UNCHANGED $commit $entry" [raft_recv_until $fd "UNCHANGED *"]
        assert_equal $commit [CI 0 cluster_raft_commit_index]
        close $fd
    }
}

test "Raft proto: a read confirmed by the ACK that commits a change isn't unchanged" {
    # The ACK that confirms the read also commits a change appended after
    # it. The leader decides again before applying that change, and since it
    # hasn't applied its whole log, it appends the proposal.
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 20000}} {
        set node_id [R 0 CLUSTER MYID]
        set f_id [string repeat "f" 40]
        set fd [raft_join_fake_follower $f_id [string repeat "9" 40]]
        R 0 cluster addslots 0
        raft_ack_until_idle $fd

        # Make F a voter, so the quorum is both of us.
        set rd [valkey_deferring_client]
        $rd cluster addvoter $f_id
        assert_equal OK [$rd read]
        $rd close
        set last [raft_ack_until_idle $fd]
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
        set fd [raft_join_fake_follower $f_id [string repeat "9" 40]]
        R 0 cluster addslots 0
        raft_ack_until_idle $fd

        # Make F a voter, so nothing commits without its ACK.
        set rd [valkey_deferring_client]
        $rd cluster addvoter $f_id
        assert_equal OK [$rd read]
        $rd close
        set last [raft_ack_until_idle $fd]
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
        set fd [raft_join_fake_follower $f_id [string repeat "9" 40]]
        R 0 cluster addslots 0
        raft_ack_until_idle $fd

        # Make F a voter, so nothing commits without its ACK.
        set rd [valkey_deferring_client]
        $rd cluster addvoter $f_id
        assert_equal OK [$rd read]
        $rd close
        set last [raft_ack_until_idle $fd]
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
            assert_equal "REJECT rejected $entry" [raft_recv_until $fd "REJECT *"]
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

start_multiple_servers 2 {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 2000 loglevel debug}} {
    # Shared setup: form cluster and assign slots.
    R 0 CLUSTER MEET [srv -1 host] [srv -1 port]
    raft_add_voter [srv 0 client] [R 1 CLUSTER MYID]

    wait_for_condition 50 100 {
        [CI 0 cluster_size] == 2 &&
        [CI 1 cluster_size] == 2
    } else {
        fail "Cluster did not form"
    }

    R 0 CLUSTER ADDSLOTSRANGE 0 16383

    wait_for_condition 50 100 {
        [CI 0 cluster_slots_assigned] == 16384 &&
        [CI 1 cluster_slots_assigned] == 16384
    } else {
        fail "Slots not assigned"
    }

    set node_id [R 0 CLUSTER MYID]
    set node1_id [R 1 CLUSTER MYID]

    # Make r1 a replica of r0. This commits a SET_REPLICA_OF entry
    # which bumps the shard epoch from 0 to 1.
    R 1 CLUSTER REPLICATE $node_id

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
            set fd [raft_connect_fake_node 127.0.0.1 $cport $fake_id $fake_addr]
            raft_send $fd $propose_msg

            # Expect a REJECT message back from the leader.
            set reply [raft_recv $fd 2000]
            assert_match "REJECT *" $reply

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

            set fd [raft_connect_fake_node 127.0.0.1 $cport $fake_id $fake_addr]
            raft_send $fd $propose_msg

            # Expect a REJECT message back from the leader.
            set reply [raft_recv $fd 2000]
            assert_match "REJECT *" $reply

            # Verify rejection logged.
            wait_for_log_messages 0 {"*Leader pre-validation: rejecting*"} $loglines 1000 10

            # Verify log index unchanged (rejected at pre-validation, epoch not bumped).
            set commit_after [CI 0 cluster_raft_commit_index]
            assert_equal $commit_before $commit_after

            close $fd
        }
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
        set fd0 [raft_connect_fake_node 127.0.0.1 $cport $l0_id $l0_addr]
        raft_send $fd0 "AE $l0_id 2 0 0 1 0 3\n2 NOOP -\n2 NOOP -\n2 NOOP -"
        assert_match "AE_ACK 2 1 3 *" [raft_recv_until $fd0 "AE_ACK *"]
 
        # Leader in term 3 sends two snapshots that are not installed
        set fd1 [raft_connect_fake_node 127.0.0.1 $cport $l1_id $l1_addr]
        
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
        set fd0 [raft_connect_fake_node 127.0.0.1 $cport $l0_id $l0_addr]
        raft_send $fd0 "AE $l0_id 2 0 0 0 0 3\n2 NOOP -\n2 NOOP -\n2 NOOP -"
        assert_match "AE_ACK 2 1 3 *" [raft_recv_until $fd0 "AE_ACK *"]

        # Check message on new term, should only ack 1 this term
        set fd1 [raft_connect_fake_node 127.0.0.1 $cport $l1_id $l1_addr]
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
        set fd [raft_connect_fake_node 127.0.0.1 $cport $l1_id $l1_addr]
 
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
        set l0_id [string repeat "c" 40]
        set l0_addr "127.0.0.1:9994@19994,,tls-port=0,shard-id=[string repeat f 40]"
        set l1_id [string repeat "d" 40]
        set l1_addr "127.0.0.1:9995@19995,,tls-port=0,shard-id=[string repeat e 40]"
 
        # Put NODE_FORGET in the log but do not commit
        set fd0 [raft_connect_fake_node 127.0.0.1 $cport $l0_id $l0_addr]
        raft_send $fd0 "AE $l0_id 3 0 0 0 0 5\n3 NOOP -\n3 NOOP -\n3 NODE_FORGET $self_id 0\n3 NOOP -\n3 NOOP -"
        assert_match "AE_ACK 3 1 5 *" [raft_recv_until $fd0 "AE_ACK *"]
 
        # Now commit and truncate the log
        raft_send $fd0 "AE $l0_id 3 5 3 3 0 0"
        wait_for_condition 50 100 {
            [CI 0 cluster_raft_log_entries] == 3
        } else {
            fail "NODE_FORGET did not truncate the log"
        }
 
        # From another cluster, check we do not over-ack the log
        set fd1 [raft_connect_fake_node 127.0.0.1 $cport $l1_id $l1_addr]
        raft_send $fd1 "AE $l1_id 3 0 0 0 0 0"
        set ack [raft_recv_until $fd1 "AE_ACK 3 1 *"]
        assert_lessthan_equal [lindex $ack 3] [CI 0 cluster_raft_log_entries]
 
        close $fd0
        close $fd1
    }
}

test "Raft proto: a reset node ignores its old cluster, also after joining another one" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set node_id [R 0 CLUSTER MYID]
        set node_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat a 40]"
        set a_id [string repeat "d" 40]
        set a_addr "127.0.0.1:9991@19991,,tls-port=0,shard-id=[string repeat b 40]"
        set a_cid 00000000000000aa

        set fd [raft_connect_fake_node 127.0.0.1 $cport $a_id $a_addr]
        raft_send $fd "MEET cluster" $a_cid
        assert_match "ADD_ME*" [raft_recv $fd]
        set log "1 NODE_JOIN $a_id $a_addr voter\n1 NODE_JOIN $node_id $node_addr voter"
        raft_send $fd "AE $a_id 1 0 0 2 0 2\n$log" $a_cid
        assert_match "AE_ACK *" [raft_recv $fd]
        close $fd

        R 0 cluster reset hard
        set term [CI 0 cluster_raft_current_term]
        assert {[CI 0 cluster_raft_cluster_id] ne $a_cid}

        # The old leader reconnects and replays its log in a later term. A
        # stale AE_ACK with a higher term and a proposal follow. The HELLO
        # after them is answered once they have been handled.
        set fd [raft_connect_fake_node 127.0.0.1 $cport $a_id $a_addr]
        raft_send $fd "AE $a_id 2 0 0 2 0 2\n$log" $a_cid
        raft_send $fd "AE_ACK 5 1 2 0 0" $a_cid
        raft_send $fd "PROPOSE NOOP" $a_cid
        raft_send $fd "HELLO $a_id $a_addr" $a_cid
        assert_match "HI *" [raft_recv_until $fd "HI *"]
        assert_equal $term [CI 0 cluster_raft_current_term]
        assert_equal leader [CI 0 cluster_raft_role]
        assert_equal 0 [CI 0 cluster_raft_last_applied]
        assert_equal 0 [CI 0 cluster_raft_log_entries]

        # The node MEETs a peer, which hasn't answered yet.
        set listen_p [raft_listen p_cport]
        set p_id [string repeat "e" 40]
        set p_addr "127.0.0.1:[expr {$p_cport - 10000}]@$p_cport,,tls-port=0,shard-id=[string repeat c 40]"
        set p_cid 00000000000000bb
        set rd [valkey_deferring_client]
        $rd cluster meet 127.0.0.1 [expr {$p_cport - 10000}] $p_cport
        set fd_p [raft_accept $listen_p]
        assert_match "HELLO *" [raft_recv $fd_p]
        assert_match "MEET *" [raft_recv $fd_p]
        raft_send $fd "AE $a_id 2 0 0 2 0 2\n$log" $a_cid
        raft_send $fd "HELLO $a_id $a_addr" $a_cid
        assert_match "HI *" [raft_recv_until $fd "HI *"]
        assert_equal $term [CI 0 cluster_raft_current_term]

        # The peer answers, and the node steps down to join the peer's
        # cluster. The old leader is still ignored.
        raft_send $fd_p "HI $p_id $p_addr" $p_cid
        raft_send $fd_p "WELCOME" $p_cid
        assert_equal OK [$rd read]
        assert_equal joiner [CI 0 cluster_raft_role]
        assert_equal $p_cid [CI 0 cluster_raft_cluster_id]
        raft_send $fd "AE $a_id 2 0 0 2 0 2\n$log" $a_cid
        raft_send $fd "HELLO $a_id $a_addr" $a_cid
        assert_match "HI *" [raft_recv_until $fd "HI *"]
        assert_equal joiner [CI 0 cluster_raft_role]
        assert_equal 0 [CI 0 cluster_raft_last_applied]
        assert_equal "" [CI 0 cluster_raft_leader]

        # The leader of the new cluster is followed.
        set l_id [string repeat "f" 40]
        set l_addr "127.0.0.1:9993@19993,,tls-port=0,shard-id=[string repeat 9 40]"
        set fd_l [raft_connect_fake_node 127.0.0.1 $cport $l_id $l_addr]
        set new_log "1 NODE_JOIN $l_id $l_addr voter\n1 NODE_JOIN $node_id $node_addr learner"
        raft_send $fd_l "AE $l_id 1 0 0 2 0 2\n$new_log" $p_cid
        assert_match "AE_ACK *" [raft_recv $fd_l]
        assert_equal $l_id [CI 0 cluster_raft_leader]
        assert_equal 2 [CI 0 cluster_raft_last_applied]

        $rd close
        close $fd_l
        close $fd_p
        close $fd
    }
}

test "Raft proto: a reset node still ignores its old leader after a restart" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set node_id [R 0 CLUSTER MYID]
        set node_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat a 40]"
        set a_id [string repeat "d" 40]
        set a_addr "127.0.0.1:9991@19991,,tls-port=0,shard-id=[string repeat b 40]"
        set a_cid 00000000000000aa

        set fd [raft_connect_fake_node 127.0.0.1 $cport $a_id $a_addr]
        raft_send $fd "MEET cluster" $a_cid
        assert_match "ADD_ME*" [raft_recv $fd]
        set log "1 NODE_JOIN $a_id $a_addr voter\n1 NODE_JOIN $node_id $node_addr voter"
        raft_send $fd "AE $a_id 1 0 0 2 0 2\n$log" $a_cid
        assert_match "AE_ACK *" [raft_recv $fd]
        close $fd

        # After a restart, the node is still in a new cluster.
        R 0 cluster reset
        restart_server 0 true false
        set term [CI 0 cluster_raft_current_term]

        set fd [raft_connect_fake_node 127.0.0.1 $cport $a_id $a_addr]
        raft_send $fd "AE $a_id 2 0 0 2 0 2\n$log" $a_cid
        raft_send $fd "HELLO $a_id $a_addr" $a_cid
        assert_match "HI *" [raft_recv_until $fd "HI *"]
        assert_equal $term [CI 0 cluster_raft_current_term]
        assert_equal leader [CI 0 cluster_raft_role]

        # A MEET from the old cluster joins it again.
        raft_send $fd "MEET cluster" $a_cid
        assert_match "ADD_ME*" [raft_recv_until $fd "ADD_ME*"]
        assert_equal $a_cid [CI 0 cluster_raft_cluster_id]
        raft_send $fd "AE $a_id 2 0 0 2 0 2\n$log" $a_cid
        wait_for_condition 50 100 {
            [CI 0 cluster_raft_current_term] == 2
        } else {
            fail "the node didn't follow the AE after the MEET"
        }
        close $fd
    }
}

test "Raft proto: a cluster ID is created by a new node and by CLUSTER RESET" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft}} {
        set cid [CI 0 cluster_raft_cluster_id]
        assert_match {[0-9a-f]*} $cid
        assert {$cid ne "0000000000000000"}
        set fd [raft_connect_fake_node 127.0.0.1 [expr {[srv 0 port] + 10000}] [string repeat a 40] \
                    "127.0.0.1:9999@19999,,tls-port=0,shard-id=[string repeat b 40]"]
        assert_equal $cid $::raft_last_cluster_id
        close $fd

        foreach mode {soft hard} {
            R 0 cluster reset $mode
            assert {[CI 0 cluster_raft_cluster_id] ni [list $cid 0000000000000000]}
            set cid [CI 0 cluster_raft_cluster_id]
        }
    }
}

test "Raft proto: a restart keeps the cluster ID of a member, but not of a joiner" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set node_id [R 0 CLUSTER MYID]
        set node_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat a 40]"
        set a_id [string repeat "d" 40]
        set a_addr "127.0.0.1:9991@19991,,tls-port=0,shard-id=[string repeat b 40]"
        set a_cid 00000000000000aa
        set log "1 NODE_JOIN $a_id $a_addr voter\n1 NODE_JOIN $node_id $node_addr voter"

        # A joiner isn't saved, so it restarts as a new singleton.
        set fd [raft_connect_fake_node 127.0.0.1 $cport $a_id $a_addr]
        raft_send $fd "MEET cluster" $a_cid
        assert_match "ADD_ME*" [raft_recv $fd]
        assert_equal $a_cid [CI 0 cluster_raft_cluster_id]
        close $fd
        restart_server 0 true false
        assert_equal leader [CI 0 cluster_raft_role]
        assert {[CI 0 cluster_raft_cluster_id] ni [list $a_cid 0000000000000000]}

        # The cluster it tried to join is ignored, until it MEETs us again.
        set term [CI 0 cluster_raft_current_term]
        set fd [raft_connect_fake_node 127.0.0.1 $cport $a_id $a_addr]
        raft_send $fd "AE $a_id 5 0 0 2 0 2\n$log" $a_cid
        raft_send $fd "HELLO $a_id $a_addr" $a_cid
        assert_match "HI *" [raft_recv_until $fd "HI *"]
        assert_equal leader [CI 0 cluster_raft_role]
        assert_equal $term [CI 0 cluster_raft_current_term]
        raft_send $fd "MEET cluster" $a_cid
        assert_match "ADD_ME*" [raft_recv_until $fd "ADD_ME*"]
        raft_send $fd "AE $a_id 1 0 0 2 0 2\n$log" $a_cid
        assert_match "AE_ACK *" [raft_recv $fd]
        close $fd
        restart_server 0 true false
        assert_equal $a_cid [CI 0 cluster_raft_cluster_id]
    }
}

test "Raft proto: a singleton takes the cluster ID from WELCOME" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cid fedcba9876543210
        set listen_p [raft_listen p_cport]
        set p_id [string repeat "e" 40]
        set p_addr "127.0.0.1:[expr {$p_cport - 10000}]@$p_cport,,tls-port=0,shard-id=[string repeat c 40]"
        set rd [valkey_deferring_client]
        $rd cluster meet 127.0.0.1 [expr {$p_cport - 10000}] $p_cport
        set fd_p [raft_accept $listen_p]
        assert_match "HELLO *" [raft_recv $fd_p]
        assert_match "MEET singleton" [raft_recv $fd_p]
        raft_send $fd_p "HI $p_id $p_addr" $cid
        raft_send $fd_p "WELCOME" $cid
        assert_equal OK [$rd read]
        assert_equal joiner [CI 0 cluster_raft_role]
        assert_equal $cid [CI 0 cluster_raft_cluster_id]
        $rd close
        close $fd_p
    }
}

test "Raft proto: a singleton ignores WELCOME and ADD_ME from a node it didn't MEET" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set cid [CI 0 cluster_raft_cluster_id]
        set p_id [string repeat "e" 40]
        set p_addr "127.0.0.1:9991@19991,,tls-port=0,shard-id=[string repeat c 40]"
        set fd [raft_connect_fake_node 127.0.0.1 $cport $p_id $p_addr]
        raft_send $fd "WELCOME" 00000000000000ee
        raft_send $fd "ADD_ME"
        raft_send $fd "HELLO $p_id $p_addr"
        assert_match "HI *" [raft_recv_until $fd "HI *"]
        assert_equal leader [CI 0 cluster_raft_role]
        assert_equal $cid [CI 0 cluster_raft_cluster_id]
        assert_equal 0 [CI 0 cluster_raft_log_entries]
        close $fd
    }
}

test "Raft proto: a node that announces another address can answer our MEET" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set listen_p [raft_listen p_cport]
        set p_port [expr {$p_cport - 10000}]
        set p_id [string repeat "e" 40]
        # As with cluster-announce-ip and cluster-announce-bus-port.
        set p_addr "127.0.0.1:9991@19991,,tls-port=0,shard-id=[string repeat c 40]"
        set rd [valkey_deferring_client]
        $rd cluster meet 127.0.0.1 $p_port $p_cport
        set fd_p [raft_accept $listen_p]
        assert_match "HELLO *" [raft_recv $fd_p]
        assert_match "MEET singleton" [raft_recv $fd_p]
        raft_send $fd_p "HI $p_id $p_addr"
        raft_send $fd_p "ADD_ME"
        assert_equal OK [$rd read]
        wait_for_condition 50 100 {
            [CI 0 cluster_raft_log_entries] > 0
        } else {
            fail "The node wasn't invited"
        }
        $rd close
        close $fd_p
    }
}

test "Raft proto: CLUSTER MEET is answered after its client disconnects, and all clients get the answer" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set listen_p [raft_listen p_cport]
        set p_port [expr {$p_cport - 10000}]
        set p_id [string repeat "e" 40]
        set p_addr "127.0.0.1:$p_port@$p_cport,,tls-port=0,shard-id=[string repeat c 40]"
        set rd1 [valkey_deferring_client]
        set rd2 [valkey_deferring_client]
        set rd3 [valkey_deferring_client]
        $rd1 client id
        set rd1_id [$rd1 read]
        $rd1 cluster meet 127.0.0.1 $p_port $p_cport
        $rd2 cluster meet 127.0.0.1 $p_port $p_cport
        $rd3 cluster meet 127.0.0.1 $p_port $p_cport
        set fd_p [raft_accept $listen_p]
        assert_match "HELLO *" [raft_recv $fd_p]
        assert_match "MEET singleton" [raft_recv $fd_p]
        $rd1 close
        wait_for_condition 50 100 {
            [R 0 CLIENT LIST ID $rd1_id] eq ""
        } else {
            fail "The client didn't disconnect"
        }
        raft_send $fd_p "HI $p_id $p_addr" 00000000000000ee
        raft_send $fd_p "WELCOME" 00000000000000ee
        assert_equal OK [$rd2 read]
        assert_equal OK [$rd3 read]
        assert_equal joiner [CI 0 cluster_raft_role]
        assert_equal 00000000000000ee [CI 0 cluster_raft_cluster_id]
        $rd2 close
        $rd3 close
        close $fd_p
    }
}

test "Raft proto: a node that took our old cluster ID gets the new one once we have joined" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set node_id [R 0 CLUSTER MYID]
        set node_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat 9 40]"
        set old_cid [CI 0 cluster_raft_cluster_id]

        # We MEET C, and before C answers, A MEETs us and we take its ID.
        set listen_c [raft_listen c_cport]
        set c_id [string repeat "c" 40]
        set c_addr "127.0.0.1:[expr {$c_cport - 10000}]@$c_cport,,tls-port=0,shard-id=[string repeat 2 40]"
        set rd [valkey_deferring_client]
        $rd cluster meet 127.0.0.1 [expr {$c_cport - 10000}] $c_cport
        set fd_c [raft_accept $listen_c]
        assert_match "HELLO *" [raft_recv $fd_c]
        assert_match "MEET singleton" [raft_recv $fd_c]
        set a_cid 00000000000000aa
        set a_id [string repeat "a" 40]
        set a_addr "127.0.0.1:9991@19991,,tls-port=0,shard-id=[string repeat 1 40]"
        set fd_a [raft_connect 127.0.0.1 $cport]
        raft_send $fd_a "HELLO $a_id $a_addr" $a_cid
        raft_send $fd_a "MEET singleton" $a_cid
        assert_equal ADD_ME [raft_recv_until $fd_a "ADD_ME"]

        # C took our old ID. We are a joiner, so we don't send it A's ID.
        raft_send $fd_c "HI $c_id $c_addr" $old_cid
        raft_send $fd_c "ADD_ME" $old_cid
        assert_equal OK [$rd read]

        # A joins X, gives us X's ID, and X adds us. Then we send it to C.
        set x_cid 00000000000000ee
        raft_send $fd_a "WELCOME" $x_cid
        raft_send $fd_a "AE $a_id 2 0 0 2 0 2\n2 NODE_JOIN $a_id $a_addr voter\n2 NODE_JOIN $node_id $node_addr learner" $x_cid
        assert_match "AE_ACK *" [raft_recv_until $fd_a "AE_ACK *"]
        assert_equal learner [CI 0 cluster_raft_role]
        assert_equal WELCOME [raft_recv_until $fd_c "WELCOME"]
        assert_equal $x_cid $::raft_last_cluster_id

        $rd close
        close $fd_a
        close $fd_c
    }
}

test "Raft proto: a joiner takes the cluster ID of a WELCOME only from the node it stepped down for" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set b_id [string repeat "b" 40]
        set b_addr "127.0.0.1:9993@19993,,tls-port=0,shard-id=[string repeat 3 40]"
        set fd [raft_connect 127.0.0.1 $cport]
        raft_send $fd "HELLO $b_id $b_addr" 00000000000000bb
        raft_send $fd "MEET singleton" 00000000000000bb
        assert_equal ADD_ME [raft_recv_until $fd "ADD_ME"]

        set d_id [string repeat "d" 40]
        set d_addr "127.0.0.1:9994@19994,,tls-port=0,shard-id=[string repeat 4 40]"
        set fd_d [raft_connect_fake_node 127.0.0.1 $cport $d_id $d_addr]
        raft_send $fd_d "WELCOME" 00000000000000dd
        raft_send $fd_d "HELLO $d_id $d_addr"
        assert_match "HI *" [raft_recv_until $fd_d "HI *"]
        assert_equal 00000000000000bb [CI 0 cluster_raft_cluster_id]
        close $fd_d

        raft_send $fd "WELCOME" 00000000000000aa
        wait_for_condition 50 100 {
            [CI 0 cluster_raft_cluster_id] eq "00000000000000aa"
        } else {
            fail "The joiner didn't take the cluster ID from WELCOME"
        }
        assert_equal joiner [CI 0 cluster_raft_role]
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

        set fd [raft_connect_fake_node 127.0.0.1 $cport $l_id $l_addr]
        set log "1 NODE_JOIN $l_id $l_addr voter\n1 NODE_JOIN $node_id $node_addr learner"
        raft_send $fd "AE $l_id 1 0 0 2 0 2\n$log"
        wait_for_condition 50 100 {
            [CI 0 cluster_raft_role] eq "learner" && [CI 0 cluster_known_nodes] == 2
        } else {
            fail "the node didn't join"
        }

        # A MEET that is still pending when we are removed fails.
        set rd [valkey_deferring_client]
        $rd cluster meet 127.0.0.1 9992 19992
        wait_for_blocked_client
        raft_send $fd "AE $l_id 1 2 1 3 0 1\n1 NODE_FORGET $node_id 0"
        wait_for_condition 50 100 {
            [CI 0 cluster_known_nodes] == 1
        } else {
            fail "the node wasn't removed"
        }
        assert_error "*removed from its cluster*CLUSTER RESET*" {$rd read}
        $rd close
        close $fd

        # Also after a restart, both ways: our MEET, and a MEET from another
        # cluster.
        restart_server 0 true false
        assert_equal learner [CI 0 cluster_raft_role]
        assert_error "*CLUSTER RESET*" {R 0 CLUSTER MEET 127.0.0.1 9992 19992}
        set fd [raft_connect_fake_node 127.0.0.1 $cport $m_id $m_addr]
        raft_send $fd "MEET cluster" 00000000000000ee
        assert_equal "MEET_REJECTED forgotten" [raft_recv_until $fd "MEET_REJECTED*"]
        close $fd

        R 0 CLUSTER RESET
        set fd [raft_connect_fake_node 127.0.0.1 $cport $m_id $m_addr]
        raft_send $fd "MEET cluster" 00000000000000ee
        assert_equal ADD_ME [raft_recv_until $fd "ADD_ME"]
        assert_equal 00000000000000ee [CI 0 cluster_raft_cluster_id]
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
        assert_match "MEET singleton" [raft_recv $fd_p]
        raft_send $fd_p "HI $p_id $p_addr" 00000000000000ee
        raft_send $fd_p "MEET_REJECTED forgotten" 00000000000000ee
        assert_error "*removed from its cluster*CLUSTER RESET*" {$rd read}
        assert_equal leader [CI 0 cluster_raft_role]
        $rd close
        close $fd_p
    }
}

# We and a peer MEET each other, and both step down for the other: we take its
# cluster ID, and it takes ours. Returns the fds of our link to the peer and of
# the peer's link to us.
proc raft_meet_each_other {p_id p_addr_var p_cport_var old_cid p_cid} {
    upvar $p_addr_var p_addr $p_cport_var p_cport
    set cport [expr {[srv 0 port] + 10000}]
    set listen_p [raft_listen p_cport]
    set p_addr "127.0.0.1:[expr {$p_cport - 10000}]@$p_cport,,tls-port=0,shard-id=[string repeat c 40]"
    set rd [valkey_deferring_client]
    $rd cluster meet 127.0.0.1 [expr {$p_cport - 10000}] $p_cport
    set fd_out [raft_accept $listen_p]
    assert_match "HELLO *" [raft_recv $fd_out]
    assert_match "MEET singleton" [raft_recv $fd_out]
    set fd_in [raft_connect 127.0.0.1 $cport]
    raft_send $fd_in "HELLO $p_id $p_addr singleton" $p_cid
    raft_send $fd_in "MEET singleton" $p_cid
    assert_equal ADD_ME [raft_recv_until $fd_in "ADD_ME"]
    assert_equal OK [$rd read]
    $rd close
    assert_equal joiner [CI 0 cluster_raft_role]
    assert_equal $p_cid [CI 0 cluster_raft_cluster_id]
    raft_send $fd_out "HI $p_id $p_addr" $old_cid
    raft_send $fd_out "ADD_ME" $old_cid
    return [list $fd_out $fd_in]
}

test "Raft proto: nodes that MEET each other, the one with the lower name leads again" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set old_cid [CI 0 cluster_raft_cluster_id]
        set p_cid 00000000000000ee
        set p_id [string repeat "f" 40]
        lassign [raft_meet_each_other $p_id p_addr p_cport $old_cid $p_cid] fd_out fd_in

        # We lead again with the peer's cluster ID, give it to the peer and
        # add it.
        assert_equal WELCOME [raft_recv_until $fd_out "WELCOME"]
        assert_equal $p_cid $::raft_last_cluster_id
        assert_equal leader [CI 0 cluster_raft_role]
        assert_equal $p_cid [CI 0 cluster_raft_cluster_id]
        set ae [raft_recv_until $fd_out "AE *"]
        assert_match "*NODE_JOIN $p_id *" $ae
        assert_equal $p_cid $::raft_last_cluster_id
        close $fd_out
        close $fd_in
    }
}

test "Raft proto: nodes that MEET each other, the one with the higher name waits for WELCOME" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set cport [expr {[srv 0 port] + 10000}]
        set node_id [R 0 CLUSTER MYID]
        set node_addr "127.0.0.1:[srv 0 port]@$cport,,tls-port=0,shard-id=[string repeat 9 40]"
        set old_cid [CI 0 cluster_raft_cluster_id]
        set p_cid 00000000000000ee
        set p_id [string repeat "0" 40]
        lassign [raft_meet_each_other $p_id p_addr p_cport $old_cid $p_cid] fd_out fd_in

        # We wait, and the peer leads again with our old cluster ID.
        raft_send $fd_in "HELLO $p_id $p_addr" $old_cid
        assert_match "HI *" [raft_recv_until $fd_in "HI *"]
        assert_equal joiner [CI 0 cluster_raft_role]
        raft_send $fd_out "WELCOME" $old_cid
        raft_send $fd_out "AE $p_id 2 0 0 2 0 2\n2 NODE_JOIN $p_id $p_addr voter\n2 NODE_JOIN $node_id $node_addr learner" $old_cid
        wait_for_condition 50 100 {
            [CI 0 cluster_raft_role] eq "learner"
        } else {
            fail "We didn't join the peer's cluster"
        }
        assert_equal $old_cid [CI 0 cluster_raft_cluster_id]
        close $fd_out
        close $fd_in
    }
}

test "Raft proto: a singleton that has invited a node answers its MEET with WELCOME" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 3000}} {
        set old_cid [CI 0 cluster_raft_cluster_id]
        set listen_p [raft_listen p_cport]
        set p_id [string repeat "f" 40]
        set p_addr "127.0.0.1:[expr {$p_cport - 10000}]@$p_cport,,tls-port=0,shard-id=[string repeat c 40]"
        set rd [valkey_deferring_client]
        $rd cluster meet 127.0.0.1 [expr {$p_cport - 10000}] $p_cport
        set fd_p [raft_accept $listen_p]
        assert_match "HELLO *" [raft_recv $fd_p]
        assert_match "MEET singleton" [raft_recv $fd_p]

        # P steps down for our MEET, and its MEET to us crosses ours. Both are
        # read in one event loop iteration, so our NODE_JOIN for P isn't
        # committed yet and we are still a singleton.
        set msgs [raft_msg "HI $p_id $p_addr" $old_cid]
        append msgs [raft_msg "ADD_ME" $old_cid]
        append msgs [raft_msg "MEET singleton" $old_cid]
        puts -nonewline $fd_p $msgs
        flush $fd_p
        assert_equal OK [$rd read]

        # We don't step down for a node joining us, well before the joiner
        # timeout.
        assert_equal WELCOME [raft_recv_until $fd_p "WELCOME"]
        assert_match "*NODE_JOIN $p_id *" [raft_recv_until $fd_p "AE *"]
        assert_equal leader [CI 0 cluster_raft_role]
        assert_equal $old_cid [CI 0 cluster_raft_cluster_id]

        $rd close
        close $fd_p
    }
}

} ;# tags
