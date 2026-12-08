# Test that cluster bus messages with certain invalid packets are rejected
# and don't crash the system.
proc create_cluster_meet_packet {sender_name sender_port sender_cport} {
    # Constants
    set CLUSTER_NAMELEN 40
    set CLUSTER_SLOTS 16384
    set NET_IP_STR_LEN 46
    set CLUSTERMSG_TYPE_MEET 2
    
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
    
    # count (uint16_t) - 100 gossip messages
    # Value intentionally set to a high value, even though no gossip
    # messages are included. 
    append packet [binary format S 100]
    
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
    
    # extensions (uint16_t) - Set to 2
    append packet [binary format S 2000000000]
    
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
    append packet [binary format ccc 4 0 0]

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

proc nodes_conf_contains {path text} {
    if {![file exists $path]} {return 0}
    set fd [open $path r]
    set contents [read $fd]
    close $fd
    return [expr {[string first $text $contents] >= 0}]
}

# Create a clusterbus PING packet carrying a single string extension.
proc create_cluster_ping_packet_with_ext {sender_name sender_port sender_cport ext_type ext_value} {
    set packet [create_cluster_meet_packet $sender_name $sender_port $sender_cport]
    set packet [string replace $packet 14 15 [binary format S 0]]
    set packet [string replace $packet 2214 2215 [binary format S 1]]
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
    set CLUSTERMSG_EXT_TYPE_FORGOTTEN_NODE 2
    set CLUSTERMSG_EXT_HEADER_LEN 8
    set CLUSTERMSG_EXT_FORGOTTEN_NODE_LEN 48

    set packet [create_cluster_meet_packet $sender_name $sender_port $sender_cport]
    set packet [string replace $packet 14 15 [binary format S 0]]
    set packet [string replace $packet 2214 2215 [binary format S 1]]
    # type (uint16_t) - PING
    set packet [string replace $packet 12 13 [binary format S 0]]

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
        set nodes_conf [file join [lindex [R 0 config get dir] 1] [lindex [R 0 config get cluster-config-file] 1]]

        # Keep the real node 1 from overwriting the forged values.
        pause_process [srv -1 pid]

        # A valid value is applied, so the forged packets are processed.
        send_forged_ping [create_cluster_ping_packet_with_ext $sender $sender_port [expr {$sender_port + 10000}] \
            0 "valid-host"] $cluster_port
        wait_for_condition 1000 10 {
            [nodes_conf_contains $nodes_conf valid-host]
        } else {
            fail "Forged hostname was never applied"
        }

        # Hostname and human nodename are the string extensions supported by 7.2.
        foreach {ext_type ext_value} {0 "forged\nhost" 1 "forged\nname"} {
            send_forged_ping [create_cluster_ping_packet_with_ext $sender $sender_port [expr {$sender_port + 10000}] \
                $ext_type $ext_value] $cluster_port
            assert_equal 0 [nodes_conf_contains $nodes_conf forged]
        }

        resume_process [srv -1 pid]
    }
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
        set rd [redis_deferring_client]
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

proc cluster_bus_socket_is_closed {sock} {
    if {[catch {read $sock}]} {
        return 1
    }
    return [eof $sock]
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
        
        # Create a packet with extensions=0 but CLUSTERMSG_FLAG0_EXT_DATA flag set
        set packet [create_cluster_meet_packet $fake_node_id $base_port $cluster_port]
        
        # Verify packet length
        set packet_len [string length $packet]
        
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
        set rd [redis_deferring_client]

        # Queue the PINGs and then a client command while the node is stopped,
        # so both are readable on the first event loop after it resumes.
        pause_process $pid
        puts -nonewline $sock [string repeat $ping $count]
        $rd cluster info
        resume_process $pid

        # Zero-valued per-message counters are omitted from CLUSTER INFO.
        set seen 0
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


start_cluster 2 0 {tags {external:skip cluster}} {
    test "PUBLISH larger than the cluster bus packet cap reaches other nodes" {
        set rd [redis_deferring_client -1]
        subscribe $rd {bigchannel}

        set data [string repeat x [expr {20 * 1024 * 1024}]]
        R 0 PUBLISH bigchannel $data
        wait_for_condition 100 100 {
            [CI 1 cluster_stats_messages_publish_received] eq 1
        } else {
            fail "node 1 didn't receive the clusterbus publish packet"
        }
        assert_equal [string length $data] [string length [lindex [$rd read] 2]]
        $rd close
    }
}

start_cluster 1 0 {tags {external:skip cluster tls:skip}} {
    test "Invalid cluster signature and length are rejected after eight bytes" {
        set cluster_port [expr {[srv 0 port] + 10000}]
        foreach header [list "BAD![binary format I 2256]" "RCmb[binary format I 0]"] {
            set sock [socket 127.0.0.1 $cluster_port]
            fconfigure $sock -translation binary -buffering none -blocking 0
            puts -nonewline $sock $header
            wait_for_condition 100 50 {
                [read $sock] eq "" && [eof $sock]
            } else {
                fail "Node stopped rejecting an invalid eight-byte cluster header"
            }
            close $sock
        }
    }

    test "Oversized unknown packet with a fragmented header is rejected" {
        set cluster_port [expr {[srv 0 port] + 10000}]
        set sock [socket 127.0.0.1 $cluster_port]
        fconfigure $sock -translation binary -buffering none -blocking 0
        puts -nonewline $sock "RCmb[binary format I [expr {16 * 1024 * 1024 + 1}]]"
        after 50
        puts -nonewline $sock [binary format SSS 1 0 65535]
        wait_for_condition 100 50 {
            [read $sock] eq "" && [eof $sock]
        } else {
            fail "Node kept the link open waiting for an oversized unknown packet"
        }
        close $sock
    }

    test "Cluster packet cap preserves large Pub/Sub and module headers" {
        set cluster_port [expr {[srv 0 port] + 10000}]
        # PUBLISH, MODULE and PUBLISHSHARD retain their existing payload limits.
        foreach type {4 9 10} {
            set sock [socket 127.0.0.1 $cluster_port]
            fconfigure $sock -translation binary -buffering none -blocking 0
            puts -nonewline $sock "RCmb[binary format ISSS [expr {20 * 1024 * 1024}] 1 0 $type]"
            after 200
            assert_equal "" [read $sock]
            assert {![eof $sock]}
            close $sock
        }
    }
}

start_cluster 2 0 {tags {external:skip cluster tls:skip}} {
    test "Gossip entry with the MYSELF flag does not create a second myself node" {
        set cluster_port [expr {[srv 0 port] + 10000}]
        set gossip_id "0000000000000000000000000000000000c0ffee"

        # A PING from a known node with one gossip entry: nodename, ping_sent,
        # pong_received, ip, port, cport, flags (MASTER | MYSELF), pport, notused1.
        set packet [create_cluster_meet_packet [R 1 cluster myid] [srv -1 port] [expr {[srv -1 port] + 10000}]]
        # The native helper deliberately advertises malformed extensions for older tests.
        # Make this a valid PING with one gossip entry, leaving those fixtures unchanged.
        set packet [string replace $packet 12 15 [binary format SS 0 1]]
        set packet [string replace $packet 2214 2215 [binary format S 0]]
        set packet [string replace $packet end-2 end [binary format ccc 0 0 0]]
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
