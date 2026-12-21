# Create a clusterbus message packet
proc create_cluster_meet_packet {sender_name sender_port sender_cport {count 0} {extensions 0} {mflags 0}} {
    # Constants
    set CLUSTER_NAMELEN 40
    set CLUSTER_SLOTS 16384
    set NET_IP_STR_LEN 46
    set CLUSTERMSG_TYPE_MEET 2
    set CLUSTERMSG_MIN_LEN 2256

    # Build the packet
    set packet ""

    # Signature "RCmb" (4 bytes)
    append packet "RCmb"

    # totlen (uint32_t) - will be updated at the end
    append packet [binary format I 0]

    # ver (uint16_t) - protocol version 1
    append packet [binary format S 1]

    # port (uint16_t)
    append packet [binary format S $sender_port]

    # type (uint16_t) - MEET
    append packet [binary format S $CLUSTERMSG_TYPE_MEET]

    # count (uint16_t)
    append packet [binary format S $count]

    # currentEpoch (uint64_t)
    append packet [binary format W 1]

    # configEpoch (uint64_t)
    append packet [binary format W 1]

    # offset (uint64_t)
    append packet [binary format W 0]

    # sender[40] - node name
    set sender_padded [string range "${sender_name}[string repeat "\x00" $CLUSTER_NAMELEN]" 0 [expr {$CLUSTER_NAMELEN - 1}]]
    append packet $sender_padded

    # myslots[2048] - all zeros
    append packet [string repeat "\x00" [expr {$CLUSTER_SLOTS / 8}]]

    # replicaof[40] - all zeros
    append packet [string repeat "\x00" $CLUSTER_NAMELEN]

    # myip[46] - all zeros
    append packet [string repeat "\x00" $NET_IP_STR_LEN]

    # extensions (uint16_t)
    append packet [binary format S $extensions]

    # notused1[30] - reserved
    append packet [string repeat "\x00" 30]

    # pport (uint16_t)
    append packet [binary format S 0]

    # cport (uint16_t) - cluster bus port
    append packet [binary format S $sender_cport]

    # flags (uint16_t) - CLUSTER_NODE_PRIMARY
    append packet [binary format S 1]

    # state (unsigned char) - CLUSTER_OK
    append packet [binary format c 0]

    # mflags[3] - message flags (WITH CLUSTERMSG_FLAG0_EXT_DATA flag set)
    # CLUSTERMSG_FLAG0_EXT_DATA = (1 << 2) = 4
    append packet [binary format ccc $mflags 0 0]

    # Update totlen
    set totlen [string length $packet]
    set packet [string replace $packet 4 7 [binary format I $totlen]]

    return $packet
}

# Create a clusterbus PUBLISH (type 4) packet with attacker-controlled
# channel_len / message_len fields. The fixed clusterMsg header is laid out
# identically to create_cluster_meet_packet; the clusterMsgDataPublish payload
# (channel_len uint32, message_len uint32, then bulk_data) follows it.
proc create_cluster_publish_packet {sender_name sender_port sender_cport channel_len message_len {bulk_data ""}} {
    # Constants
    set CLUSTER_NAMELEN 40
    set CLUSTER_SLOTS 16384
    set NET_IP_STR_LEN 46
    set CLUSTERMSG_TYPE_PUBLISH 4

    # Build the packet
    set packet ""

    # Signature "RCmb" (4 bytes)
    append packet "RCmb"

    # totlen (uint32_t) - will be overwritten with the (possibly wrapped) value
    append packet [binary format I 0]

    # ver (uint16_t) - protocol version 1
    append packet [binary format S 1]

    # port (uint16_t)
    append packet [binary format S $sender_port]

    # type (uint16_t) - PUBLISH
    append packet [binary format S $CLUSTERMSG_TYPE_PUBLISH]

    # count (uint16_t)
    append packet [binary format S 0]

    # currentEpoch (uint64_t)
    append packet [binary format W 0]

    # configEpoch (uint64_t)
    append packet [binary format W 0]

    # offset (uint64_t)
    append packet [binary format W 0]

    # sender[40] - node name
    set sender_padded [string range "${sender_name}[string repeat "\x00" $CLUSTER_NAMELEN]" 0 [expr {$CLUSTER_NAMELEN - 1}]]
    append packet $sender_padded

    # myslots[2048] - all zeros
    append packet [string repeat "\x00" [expr {$CLUSTER_SLOTS / 8}]]

    # replicaof[40] - all zeros
    append packet [string repeat "\x00" $CLUSTER_NAMELEN]

    # myip[46] - all zeros
    append packet [string repeat "\x00" $NET_IP_STR_LEN]

    # extensions (uint16_t)
    append packet [binary format S 0]

    # notused1[30] - reserved
    append packet [string repeat "\x00" 30]

    # pport (uint16_t)
    append packet [binary format S 0]

    # cport (uint16_t) - cluster bus port
    append packet [binary format S $sender_cport]

    # flags (uint16_t) - CLUSTER_NODE_PRIMARY
    append packet [binary format S 1]

    # state (unsigned char) - CLUSTER_OK
    append packet [binary format c 0]

    # mflags[3] - message flags
    append packet [binary format ccc 0 0 0]

    # --- clusterMsgDataPublish payload (union clusterMsgData) starts here ---
    # channel_len (uint32_t) - attacker controlled
    append packet [binary format I $channel_len]

    # message_len (uint32_t) - attacker controlled
    append packet [binary format I $message_len]

    # bulk_data (variable) - the channel + message bytes actually present
    append packet $bulk_data

    return $packet
}

# Create a clusterbus PING packet carrying a single string extension.
proc create_cluster_ping_packet_with_ext {sender_name sender_port sender_cport ext_type ext_value} {
    set packet [create_cluster_meet_packet $sender_name $sender_port $sender_cport 0 1 4]
    # type (uint16_t) - PING
    set packet [string replace $packet 12 13 [binary format S 0]]

    # Extension: length (uint32_t), type (uint16_t), unused (uint16_t), then the
    # NUL-terminated value padded to eight bytes.
    set datalen [expr {(([string length $ext_value] + 1 + 7) / 8) * 8}]
    append packet [binary format ISS [expr {8 + $datalen}] $ext_type 0]
    append packet $ext_value [string repeat "\x00" [expr {$datalen - [string length $ext_value]}]]

    set packet [string replace $packet 4 7 [binary format I [string length $packet]]]
    return $packet
}

# Create a cluster-bus PING containing a FORGOTTEN_NODE extension.
proc create_cluster_forgotten_node_packet {sender_name sender_port sender_cport forgotten_node_name} {
    set CLUSTERMSG_TYPE_PING 0
    set CLUSTERMSG_EXT_TYPE_FORGOTTEN_NODE 2
    set CLUSTERMSG_FLAG0_EXT_DATA 4
    set CLUSTERMSG_EXT_HEADER_LEN 8
    set CLUSTERMSG_EXT_FORGOTTEN_NODE_LEN 48

    set packet [create_cluster_meet_packet \
        $sender_name $sender_port $sender_cport 0 1 $CLUSTERMSG_FLAG0_EXT_DATA]
    set packet [string replace $packet 12 13 [binary format S $CLUSTERMSG_TYPE_PING]]

    set extension_len [expr {$CLUSTERMSG_EXT_HEADER_LEN + $CLUSTERMSG_EXT_FORGOTTEN_NODE_LEN}]
    append packet [binary format I $extension_len]
    append packet [binary format S $CLUSTERMSG_EXT_TYPE_FORGOTTEN_NODE]
    append packet [binary format S 0]
    append packet $forgotten_node_name
    append packet [binary format W 60]

    set packet [string replace $packet 4 7 [binary format I [string length $packet]]]
    return $packet
}

# Send a forged PING to node 0 and wait until it has been received.
proc send_forged_ping {packet cluster_port} {
    set pings [CI 0 cluster_stats_messages_ping_received]
    set sock [socket 127.0.0.1 $cluster_port]
    fconfigure $sock -translation binary -buffering none -blocking 1
    puts -nonewline $sock $packet
    flush $sock
    close $sock
    wait_for_condition 1000 10 {
        [CI 0 cluster_stats_messages_ping_received] > $pings
    } else {
        fail "Forged PING was never received"
    }
}

start_cluster 2 0 {tags {external:skip cluster tls:skip}} {
    test "Ping extension values that nodes.conf cannot load are ignored" {
        set sender [R 1 cluster myid]
        set sender_port [srv -1 port]
        set cluster_port [expr {[srv 0 port] + 10000}]
        set nodes_conf [cluster_nodes_conf_path 0]

        # Keep the real node 1 from overwriting the forged values.
        pause_process [srv -1 pid]

        # A valid value is applied, so the forged packets are processed.
        send_forged_ping [create_cluster_ping_packet_with_ext $sender $sender_port [expr {$sender_port + 10000}] \
            0 "valid-host"] $cluster_port
        wait_for_condition 1000 10 {
            [file_has_pattern $nodes_conf valid-host]
        } else {
            fail "Forged hostname was never applied"
        }

        # Hostname, human nodename, client IPv4, client IPv6, availability zone.
        foreach {ext_type ext_value} {0 "forged\nhost" 1 "forged\nname" 4 "forged" 5 "forged" 8 "forged\naz"} {
            send_forged_ping [create_cluster_ping_packet_with_ext $sender $sender_port [expr {$sender_port + 10000}] \
                $ext_type $ext_value] $cluster_port
            assert_equal 0 [file_has_pattern $nodes_conf forged]
        }

        resume_process [srv -1 pid]
    }
}

proc cluster_bus_socket_is_closed {sock} {
    if {[catch {read $sock}]} {
        return 1
    }
    return [eof $sock]
}

start_cluster 1 0 {tags {external:skip cluster tls:skip}} {
    test "Forged PUBLISH packet with wrapped length does not crash the server" {
        set base_port [srv 0 port]
        set cluster_port [expr {$base_port + 10000}]
        # PUBLISH is only processed from a known sender; use our own id.
        set sender_node_id [R 0 cluster myid]

        # Sanity: server is responsive before the attack.
        assert_equal "PONG" [R 0 ping]

        # The vulnerable object creation only runs when a subscriber exists.
        set rd [valkey_deferring_client]
        subscribe $rd {attacker-channel}

        # channel_len 0xffffffff + message_len 1 wraps the 32-bit explen down to
        # the 2264-byte packet size. Payload carries only the two length fields.
        set packet [create_cluster_publish_packet $sender_node_id $base_port $cluster_port \
            0xffffffff 1 ""]

        # Set totlen to the wrapped value so it matches the computed explen.
        set packet [string replace $packet 4 7 [binary format I 2264]]
        assert_equal 2264 [string length $packet]

        # Send the forged packet to the cluster bus port.
        set sock [socket 127.0.0.1 $cluster_port]
        fconfigure $sock -translation binary -buffering none -blocking 1
        puts -nonewline $sock $packet
        flush $sock
        close $sock

        # Wait until the packet has reached the validator.
        wait_for_condition 1000 10 {
            [CI 0 cluster_stats_messages_publish_received] == 1
        } else {
            fail "Forged PUBLISH packet was never delivered to the validator"
        }

        # The packet must be rejected and the node must stay up.
        assert_equal "PONG" [R 0 ping]
        assert_match "*cluster_state:ok*" [R 0 cluster info]

        unsubscribe $rd {attacker-channel}
        $rd close
    }
}

start_cluster 2 0 {tags {external:skip cluster tls:skip}} {
    test "A node cannot forget itself through a PING extension" {
        set sender_node_id [R 1 cluster myid]
        set receiver_cluster_port [expr {[srv 0 port] + 10000}]
        set sender_port [srv -1 port]
        set ping_received [CI 0 cluster_stats_messages_ping_received]
        set packet [create_cluster_forgotten_node_packet \
            $sender_node_id $sender_port [expr {$sender_port + 10000}] $sender_node_id]

        set sock [socket 127.0.0.1 $receiver_cluster_port]
        fconfigure $sock -translation binary -buffering none -blocking 1
        puts -nonewline $sock $packet
        flush $sock
        fconfigure $sock -blocking 0

        wait_for_condition 1000 10 {
            [CI 0 cluster_stats_messages_ping_received] > $ping_received
        } else {
            fail "Forged PING packet was never processed"
        }
        wait_for_condition 1000 10 {
            [cluster_bus_socket_is_closed $sock]
        } else {
            fail "Link remained open after a self-forget PING extension"
        }
        catch {close $sock}

        assert_equal "PONG" [R 0 ping]
        assert_match "*$sender_node_id*" [R 0 cluster nodes]
    }
}

start_cluster 1 0 {tags {external:skip cluster tls:skip}} {
    test "Packet with missing gossip messages don't cause invalid read" {
        set base_port [srv 0 port]
        set cluster_port [expr {$base_port + 10000}]
        set fake_node_id "abcdef1234567890abcdef1234567890abcdef12"

        # Get initial total messages received
        set info_before [R 0 cluster info]
        regexp {cluster_stats_messages_received:(\d+)} $info_before -> initial_received

        # Intentionally malformed packet: count=100 with no gossip data,
        # Create a packet with extensions=0 but CLUSTERMSG_FLAG0_EXT_DATA flag set
        # bogus extensions value, and EXT_DATA flag set.
        set packet [create_cluster_meet_packet $fake_node_id $base_port $cluster_port 100 2000000000 4]

        # Send the packet after configuring the socket to accept binary data
        set sock [socket 127.0.0.1 $cluster_port]
        fconfigure $sock -translation binary -buffering none -blocking 1
        puts -nonewline $sock $packet
        flush $sock
        close $sock

        wait_for_condition 1000 10 {
            [CI 0 cluster_stats_messages_received] == 1
        } else {
            fail "Packet was never received"
        }    
    }
}

start_cluster 1 0 {tags {external:skip cluster tls:skip}} {
    test "A cluster bus peer with a read backlog does not starve clients" {
        set cluster_port [expr {[srv 0 port] + 10000}]
        set pid [srv 0 pid]

        # Header-only PINGs with protocol version 0. Each is counted and then
        # dropped, leaving the link open.
        set ping "RCmb[binary format ISSS 2256 0 0 0][string repeat "\x00" 2242]"
        set count 1000

        set sock [socket 127.0.0.1 $cluster_port]
        fconfigure $sock -translation binary -buffering none -blocking 0
        set rd [valkey_deferring_client]

        # Queue the PINGs and then a client command while the node is stopped,
        # so both are readable on the first event loop after it resumes.
        pause_process $pid
        puts -nonewline $sock [string repeat $ping $count]
        $rd cluster info
        resume_process $pid

        regexp {cluster_stats_messages_ping_received:(\d+)} [$rd read] -> seen
        assert_lessthan $seen $count

        # Send whatever did not fit in the kernel buffers.
        fconfigure $sock -blocking 1
        flush $sock
        wait_for_condition 1000 10 {
            [CI 0 cluster_stats_messages_ping_received] == $count
        } else {
            fail "PINGs were never all received"
        }
        $rd close
        close $sock
    }
}

start_cluster 1 0 {tags {external:skip cluster tls:skip}} {
    test "Oversized PING length is rejected before the body is buffered" {
        set cluster_port [expr {[srv 0 port] + 10000}]

        # Only the 14-byte header: signature, totlen of 256MB, ver, port, type PING.
        set sock [socket 127.0.0.1 $cluster_port]
        fconfigure $sock -translation binary -buffering none -blocking 0
        puts -nonewline $sock "RCmb[binary format ISSS [expr {256 * 1024 * 1024}] 1 0 0]"

        # The node must drop the link rather than wait for 256MB of body.
        wait_for_condition 100 50 {
            [read $sock] eq "" && [eof $sock]
        } else {
            fail "Node kept the link open waiting for an oversized packet"
        }
        close $sock
    }
}

start_cluster 10 0 {tags {external:skip cluster tls:skip}} {
    test "Gossip count scales with higher percentage of `cluster-message-gossip-perc`" {
        R 0 config set cluster-message-gossip-perc 80

        set base_port [srv 0 port]
        set cluster_port [expr {$base_port + 10000}]
        set packet [create_cluster_meet_packet \
            "fakenode2234567890fakenode2234567890fake12" \
            $base_port $cluster_port 0 0 0]

        set sock [socket 127.0.0.1 $cluster_port]
        fconfigure $sock -translation binary -buffering full -blocking 1
        puts -nonewline $sock $packet
        flush $sock

        set hdr [read $sock 16]
        binary scan $hdr @4I totlen
        set rest [read $sock [expr {$totlen - 16}]]
        set reply "${hdr}${rest}"
        close $sock

        binary scan $reply @12Su type
        binary scan $reply @14Su count

        assert_equal 1 $type
        # The exact count depends on the membership-table state at the moment
        # the reply is crafted (the fake MEET node may or may not be counted
        # yet), so allow some slack. The property under test is scaling: at 80%
        # gossip-perc the count must be far above the default-perc baseline
        # of 1-2 entries.
        assert_morethan_equal $count 5
        assert_lessthan_equal $count 10
    }
}

start_cluster 1 0 {tags {external:skip cluster tls:skip}} {
    test "MEET from an unknown sender does not add the nodes in its gossip" {
        set base_port [srv 0 port]
        set cluster_port [expr {$base_port + 10000}]
        set gossip_id "abcdef1234567890abcdef1234567890abcdef12"

        set packet [create_cluster_meet_packet \
            "fakenode1234567890fakenode1234567890fake" $base_port $cluster_port 1]

        # A single clusterMsgDataGossip entry for a primary we have never seen.
        append packet $gossip_id
        append packet [binary format II 0 0]                ;# ping_sent, pong_received
        append packet [string range "127.0.0.1[string repeat "\x00" 46]" 0 45]
        append packet [binary format SSSSS 1 10001 1 0 0]   ;# port, cport, flags, pport, notused1
        set packet [string replace $packet 4 7 [binary format I [string length $packet]]]

        set sock [socket 127.0.0.1 $cluster_port]
        fconfigure $sock -translation binary -buffering none -blocking 1
        puts -nonewline $sock $packet
        flush $sock

        # The PONG reply is sent after the gossip is processed.
        set hdr [read $sock 16]
        binary scan $hdr @12Su type
        assert_equal 1 $type
        close $sock

        assert_no_match "*$gossip_id*" [R 0 cluster nodes]
    }
}

start_cluster 2 0 {tags {external:skip cluster tls:skip}} {
    test "Gossip entry with the MYSELF flag does not create a second myself node" {
        set cluster_port [expr {[srv 0 port] + 10000}]
        set gossip_id "0000000000000000000000000000000000c0ffee"

        # A PING from a known node with one gossip entry: nodename, ping_sent,
        # pong_received, ip, port, cport, flags (PRIMARY | MYSELF), pport, notused1.
        set packet [create_cluster_meet_packet [R 1 cluster myid] [srv -1 port] [expr {[srv -1 port] + 10000}] 1]
        set packet [string replace $packet 12 13 [binary format S 0]]
        append packet $gossip_id [binary format II 0 0]
        append packet "127.0.0.1" [string repeat "\x00" 37]
        append packet [binary format SSSSS 1 2 0x11 0 0]
        set packet [string replace $packet 4 7 [binary format I [string length $packet]]]

        set sock [socket 127.0.0.1 $cluster_port]
        fconfigure $sock -translation binary -buffering none -blocking 1
        puts -nonewline $sock $packet
        flush $sock
        close $sock

        wait_for_condition 1000 10 {
            [string match "*$gossip_id*" [R 0 cluster nodes]]
        } else {
            fail "Gossiped node was never added"
        }

        # A second myself node is saved to nodes.conf and fails the next load.
        assert_equal 1 [regexp -all {myself} [R 0 cluster nodes]]
    }
}

# Save the bus connection the server opens to our listener.
proc accept_outbound_link {channel addr port} {
    fconfigure $channel -translation binary -buffering none -blocking 0
    set ::outbound_link $channel
}

# Return the create-time of node 0's outbound link to the given node, or "" if there is none.
proc outbound_link_create_time {node_id} {
    foreach link [R 0 cluster links] {
        if {[dict get $link direction] eq "to" && [dict get $link node] eq $node_id} {
            return [dict get $link create-time]
        }
    }
    return ""
}

start_cluster 1 0 {tags {external:skip cluster tls:skip network}} {
    test "Self-named gossip on our outbound link does not free the link being read" {
        # F is a fake peer.
        set fake_node_id "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
        set fake_tcp_port 45678

        # F never answers A's PINGs, so use a long timeout to stop A from
        # dropping the link mid-test.
        R 0 config set cluster-node-timeout 15000

        # Make A connect to our listener. This becomes A's outbound link to F.
        set listener [socket -server accept_outbound_link -myaddr 127.0.0.1 0]
        test_defer {close $listener}
        set listener_port [lindex [fconfigure $listener -sockname] 2]
        R 0 cluster meet 127.0.0.1 $fake_tcp_port $listener_port
        set accept_timer [after 5000 {set ::outbound_link timeout}]
        vwait ::outbound_link
        after cancel $accept_timer
        assert_not_equal $::outbound_link timeout "A never dialed the listener"
        set conn $::outbound_link
        test_defer {close $conn}

        # Reply as F to finish the handshake, so A knows this link belongs to F.
        set pongpkt [create_cluster_meet_packet $fake_node_id $fake_tcp_port $listener_port 0 0 0]
        set pongpkt [string replace $pongpkt 12 13 [binary format S 1]]   ;# type PONG
        puts -nonewline $conn $pongpkt
        flush $conn
        wait_for_condition 1000 10 {
            [set node [cluster_get_node_by_id 0 $fake_node_id]] ne {} &&
            ![cluster_has_flag $node handshake]
        } else {
            fail "Handshake with fake node never completed"
        }
        set addr_before [dict get [cluster_get_node_by_id 0 $fake_node_id] addr]
        set link_before [outbound_link_create_time $fake_node_id]

        # A only takes a new address from gossip for a failing node, so mark F as
        # FAIL. One FAIL message is enough.
        set failpkt [create_cluster_meet_packet $fake_node_id $fake_tcp_port $listener_port 0 0 0]
        set failpkt [string replace $failpkt 12 13 [binary format S 3]]   ;# type FAIL
        append failpkt $fake_node_id
        set failpkt [string replace $failpkt 4 7 [binary format I [string length $failpkt]]]
        puts -nonewline $conn $failpkt
        flush $conn
        wait_for_condition 1000 10 {
            [cluster_has_flag [cluster_get_node_by_id 0 $fake_node_id] fail]
        } else {
            fail "Fake node was never marked FAIL"
        }

        # Send a PING whose only gossip entry is F itself at a new address.
        # Without the fix, A frees this link while still reading the PING.
        set pongs [CI 0 cluster_stats_messages_pong_sent]
        set pingpkt [create_cluster_meet_packet $fake_node_id $fake_tcp_port $listener_port 1 0 0]
        set pingpkt [string replace $pingpkt 12 13 [binary format S 0]]   ;# type PING
        append pingpkt $fake_node_id
        append pingpkt [binary format II 0 0]                             ;# ping_sent, pong_received
        append pingpkt [string range "127.0.0.2[string repeat "\x00" 46]" 0 45]
        append pingpkt [binary format SSSSS 45679 $listener_port 1 0 0]   ;# port, cport, flags, pport, notused1
        set pingpkt [string replace $pingpkt 4 7 [binary format I [string length $pingpkt]]]
        puts -nonewline $conn $pingpkt
        flush $conn

        # A replies with a PONG only to a valid PING.
        wait_for_condition 1000 10 {
            [CI 0 cluster_stats_messages_pong_sent] > $pongs
        } else {
            fail "Self-named gossip PING was never answered with a PONG"
        }

        # A is still up, kept the same link to F and ignored the new address.
        assert_equal "PONG" [R 0 ping]
        assert_equal $link_before [outbound_link_create_time $fake_node_id]
        assert_equal $addr_before [dict get [cluster_get_node_by_id 0 $fake_node_id] addr]
    }
}
