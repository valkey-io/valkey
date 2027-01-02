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
    set sock [::valkey::valkey_connect 127.0.0.1 $cluster_port]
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
        set sock [::valkey::valkey_connect 127.0.0.1 $cluster_port]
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

        set sock [::valkey::valkey_connect 127.0.0.1 $receiver_cluster_port]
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
    test "Reject extension count without extension data flag" {
        set base_port [srv 0 port]
        set cluster_port [expr {$base_port + 10000}]
        set sender_node_id [R 0 cluster myid]

        set packet [create_cluster_meet_packet \
            $sender_node_id $base_port $cluster_port 0 1 0]

        set loglines [count_log_lines 0]
        set sock [socket 127.0.0.1 $cluster_port]
        fconfigure $sock -translation binary -buffering none -blocking 1
        puts -nonewline $sock $packet
        flush $sock
        close $sock

        wait_for_log_messages 0 \
            [list "*Received invalid meet packet with 1 extensions but no extension data flag*"] \
            $loglines 1000 10
        assert_equal "PONG" [R 0 ping]
    }

    test "Reject cluster bus extensions shorter than their type requires" {
        set base_port [srv 0 port]
        set cluster_port [expr {$base_port + 10000}]
        set sender_node_id [R 0 cluster myid]

        foreach extension_type {0 1 2 3 4 5 6 7 8 9} {
            set packet [create_cluster_meet_packet \
                $sender_node_id $base_port $cluster_port 0 1 4]

            # Append only the common eight-byte extension header. Every known
            # extension type requires an additional data payload.
            append packet [binary format I 8]
            append packet [binary format S $extension_type]
            append packet [binary format S 0]
            set packet [string replace $packet 4 7 [binary format I [string length $packet]]]

            set loglines [count_log_lines 0]
            set sock [socket 127.0.0.1 $cluster_port]
            fconfigure $sock -translation binary -buffering none -blocking 1
            puts -nonewline $sock $packet
            flush $sock
            close $sock

            wait_for_log_messages 0 \
                [list "*Received invalid meet packet with extension type $extension_type that is 8 bytes*"] \
                $loglines 1000 10
            assert_equal "PONG" [R 0 ping]
        }
    }

    test "Accept header-only unknown cluster bus extensions" {
        set base_port [srv 0 port]
        set cluster_port [expr {$base_port + 10000}]
        set sender_node_id [R 0 cluster myid]

        set packet [create_cluster_meet_packet \
            $sender_node_id $base_port $cluster_port 0 1 4]
        append packet [binary format I 8]
        # 10 is the first value beyond the currently known extension types.
        append packet [binary format S 10]
        append packet [binary format S 0]
        set packet [string replace $packet 4 7 [binary format I [string length $packet]]]

        set loglines [count_log_lines 0]
        set sock [socket 127.0.0.1 $cluster_port]
        fconfigure $sock -translation binary -buffering none -blocking 1
        puts -nonewline $sock $packet
        flush $sock
        close $sock

        wait_for_log_messages 0 [list "*Received unknown extension type 10*"] $loglines 1000 10
        assert_equal "PONG" [R 0 ping]
    }

    test "Reject unterminated string extensions in cluster bus packets" {
        set base_port [srv 0 port]
        set cluster_port [expr {$base_port + 10000}]
        set sender_node_id [R 0 cluster myid]

        foreach extension_type {0 1 4 5 8} {
            set packet [create_cluster_meet_packet \
                $sender_node_id $base_port $cluster_port 0 1 4]

            # Append an aligned 16-byte string extension whose eight data bytes
            # contain no NUL terminator.
            append packet [binary format I 16]
            append packet [binary format S $extension_type]
            append packet [binary format S 0]
            append packet "abcdefgh"
            set packet [string replace $packet 4 7 [binary format I [string length $packet]]]

            set loglines [count_log_lines 0]
            set sock [socket 127.0.0.1 $cluster_port]
            fconfigure $sock -translation binary -buffering none -blocking 1
            puts -nonewline $sock $packet
            flush $sock
            close $sock

            wait_for_log_messages 0 \
                [list "*Received invalid meet packet with unterminated string extension type $extension_type*"] \
                $loglines 1000 10
            assert_equal "PONG" [R 0 ping]
        }
    }

    test "String extension termination is limited to its declared length" {
        set base_port [srv 0 port]
        set cluster_port [expr {$base_port + 10000}]
        set sender_node_id [R 0 cluster myid]

        set packet [create_cluster_meet_packet \
            $sender_node_id $base_port $cluster_port 0 2 4]

        # The hostname payload has no NUL. The following unknown extension does,
        # but those bytes are outside the hostname extension's declared length.
        append packet [binary format I 16]
        append packet [binary format S 0]
        append packet [binary format S 0]
        append packet "abcdefgh"
        append packet [binary format I 16]
        append packet [binary format S 10]
        append packet [binary format S 0]
        append packet [string repeat "\x00" 8]
        set packet [string replace $packet 4 7 [binary format I [string length $packet]]]

        set loglines [count_log_lines 0]
        set sock [socket 127.0.0.1 $cluster_port]
        fconfigure $sock -translation binary -buffering none -blocking 1
        puts -nonewline $sock $packet
        flush $sock
        close $sock

        wait_for_log_messages 0 \
            [list "*Received invalid meet packet with unterminated string extension type 0*"] \
            $loglines 1000 10
        assert_equal "PONG" [R 0 ping]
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
        set sock [::valkey::valkey_connect 127.0.0.1 $cluster_port]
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

        set sock [::valkey::valkey_connect 127.0.0.1 $cluster_port]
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
        set sock [::valkey::valkey_connect 127.0.0.1 $cluster_port]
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

        set sock [::valkey::valkey_connect 127.0.0.1 $cluster_port]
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

        set sock [::valkey::valkey_connect 127.0.0.1 $cluster_port]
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

        set sock [::valkey::valkey_connect 127.0.0.1 $cluster_port]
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

proc create_unknown_sender_ping {} {
    set CLUSTERMSG_MIN_LEN 2256 ;# clusterMsg header before the gossip array
    # A minimal PING whose sender name (40 'f's) the node does not know, so it
    # replies but does not add the sender to its table.
    # sig totlen ver port type count currentEpoch configEpoch offset sender
    # myslots replicaof myip extensions notused1 pport cport flags state mflags
    binary format a4ISSSSWWWa40x2048x40x46Sx30SSScccc \
        RCmb $CLUSTERMSG_MIN_LEN 1 0 0 0 0 0 0 [string repeat f 40] 0 0 0 1 0 4 0 0
}

proc read_cluster_bus_pong {sock} {
    set CLUSTERMSG_MIN_LEN 2256 ;# clusterMsg header before the gossip array
    set GOSSIP_LEN 104          ;# sizeof(clusterMsgDataGossip), one gossip entry
    set msg [read $sock $CLUSTERMSG_MIN_LEN]
    assert_equal [string length $msg] $CLUSTERMSG_MIN_LEN "link closed before a full PONG header"
    # Header fields by byte offset: type @12, count @14, extensions @2214.
    binary scan $msg a4Iu@12Su@14Su@2214Su sig totlen type count exts
    assert_equal $sig RCmb "bad signature, totlen $totlen"
    assert_equal $type 1 "not a PONG"
    append msg [read $sock [expr {$GOSSIP_LEN * $count}]]
    for {set i 0} {$i < $exts} {incr i} {
        set ext [read $sock 8]
        assert_equal [string length $ext] 8 "link closed inside the extensions"
        binary scan $ext IuSu extlen exttype
        if {$extlen < 8 || $extlen % 8 || [string length $msg] + $extlen > $totlen} {
            fail "PONG extension $i of $exts has length $extlen type $exttype (totlen $totlen)"
        }
        append msg $ext [read $sock [expr {$extlen - 8}]]
    }
    assert_equal $totlen [string length $msg] "PONG totlen does not match its gossip and extensions"
    return $msg
}

start_cluster 1 0 {tags {external:skip cluster tls:skip}} {
    test "PONG fits its send block when the node knows only itself and has many forgotten nodes" {
        set CLUSTERMSG_MIN_LEN 2256 ;# clusterMsg header before the gossip array
        set cport [expr {[srv 0 port] + 10000}]
        set n 51

        # Ping as an unknown sender and keep the node's PONG reply.
        set sock [::valkey::valkey_connect 127.0.0.1 $cport]
        fconfigure $sock -translation binary -buffering none -blocking 1
        puts -nonewline $sock [create_unknown_sender_ping]
        set pong [read_cluster_bus_pong $sock]

        # Build $n gossip entries for brand-new nodes, and a FORGOTTEN_NODE
        # extension for each of the same names.
        set names {}
        set gossip ""
        set forget ""
        for {set i 0} {$i < $n} {incr i} {
            set name [format %040x [expr {0xc0ffee00 + $i}]]
            lappend names $name
            # nodename ping_sent pong_received ip port cport flags(PRIMARY) pport notused1
            append gossip [binary format a40IIa46SSSSS $name 0 0 127.0.0.1 1 2 1 0 0]
            # length type(FORGOTTEN_NODE) unused name ttl
            append forget [binary format ISSa40W 56 2 0 $name 300]
        }

        # Replay the PONG back to the node as a PING carrying those $n gossip
        # nodes and $n FORGOTTEN_NODE extensions, so it adds then forgets them
        # and is left knowing only itself while still sending extensions. Its
        # next PONG exercises the small-table send-block sizing.
        binary scan $pong @2214Su pong_exts ;# extensions count at offset 2214
        set ping [string range $pong 0 [expr {$CLUSTERMSG_MIN_LEN - 1}]]
        set ping [string replace $ping 12 15 [binary format SS 0 $n]] ;# type PING @12, count @14
        set ping [string replace $ping 2214 2215 [binary format S [expr {$pong_exts + $n}]]] ;# extensions @2214
        append ping $gossip [string range $pong $CLUSTERMSG_MIN_LEN end] $forget
        set ping [string replace $ping 4 7 [binary format I [string length $ping]]] ;# totlen @4
        puts -nonewline $sock $ping
        read_cluster_bus_pong $sock
        close $sock

        assert_equal [llength [split [string trim [R 0 cluster nodes]] "\n"]] 1
        assert_equal [R 0 cluster forget [lindex $names end]] OK

        set burst 200
        set sock [::valkey::valkey_connect 127.0.0.1 $cport]
        fconfigure $sock -translation binary -buffering none -blocking 1
        puts -nonewline $sock [string repeat [create_unknown_sender_ping] $burst]
        for {set i 0} {$i < $burst} {incr i} {
            read_cluster_bus_pong $sock
        }
        close $sock

        assert_equal [R 0 ping] PONG
    }
}
