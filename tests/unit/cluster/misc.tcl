start_cluster 2 2 {tags {external:skip cluster}} {
    test {Key lazy expires during key migration} {
        R 0 DEBUG SET-ACTIVE-EXPIRE 0

        set key_slot [R 0 CLUSTER KEYSLOT FOO]
        R 0 set FOO BAR PX 10
        set src_id [R 0 CLUSTER MYID]
        set trg_id [R 1 CLUSTER MYID]
        R 0 CLUSTER SETSLOT $key_slot MIGRATING $trg_id
        R 1 CLUSTER SETSLOT $key_slot IMPORTING $src_id
        after 11
        assert_error {ASK*} {R 0 GET FOO}
        R 0 ping
    } {PONG}

    test "Replica should reject slot-management commands" {
        assert_error {ERR Please use ADDSLOTS/DELSLOTS only with primaries*} {R 2 CLUSTER ADDSLOTS 100}
        assert_error {ERR Please use ADDSLOTS/DELSLOTS only with primaries*} {R 3 CLUSTER DELSLOTS 100}
        assert_error {ERR Please use ADDSLOTSRANGE/DELSLOTSRANGE only with primaries*} {R 2 CLUSTER ADDSLOTSRANGE 100 200}
        assert_error {ERR Please use ADDSLOTSRANGE/DELSLOTSRANGE only with primaries*} {R 3 CLUSTER DELSLOTSRANGE 100 200}
        assert_error {ERR Please use FLUSHSLOTS only with primaries*} {R 2 CLUSTER FLUSHSLOTS}
    }

    test "Coverage: Basic cluster commands" {
        assert_equal {OK} [R 0 CLUSTER saveconfig]

        set id [R 0 CLUSTER MYID]
        assert_equal {0} [R 0 CLUSTER count-failure-reports $id]

        R 0 flushall
        assert_equal {OK} [R 0 CLUSTER flushslots]
    }
}

start_cluster 1 1 {tags {external:skip cluster}} {
    # Regression tests for WATCHed keys that hash to a different slot than the transaction's commands. EXEC
    # committed such a transaction even when the WATCHed key had expired or had been removed.
    test {WATCHed key in another slot that expired aborts EXEC} {
        set watched_key "{tag1}watched"
        set transaction_key "{tag2}written-by-exec"
        assert {[R 0 cluster keyslot $watched_key] != [R 0 cluster keyslot $transaction_key]}

        # The TTL is set before WATCH, and the key is still in the keyspace once it elapses, so nothing but
        # the key having expired can abort the transaction.
        R 0 debug set-active-expire 0
        R 0 del $transaction_key

        # Retry if timing issues occur on slow CI runners
        for {set j 0} {$j < 10} {incr j} {
            R 0 del $transaction_key
            R 0 set $watched_key alive px 100
            R 0 watch $watched_key
            set keys_before [R 0 dbsize]
            after 101
            assert_equal $keys_before [R 0 dbsize]

            R 0 multi
            R 0 set $transaction_key committed
            set reply [R 0 exec]
            if {$reply eq {}} break
        }
        if {$::verbose} { puts "WATCHed key in another slot that expired aborts EXEC attempts: $j" }

        R 0 debug set-active-expire 1

        assert_equal {} $reply
        assert_equal 0 [R 0 exists $transaction_key]
    }

    test {WATCHed key in another slot that is untouched commits EXEC} {
        set watched_key "{tag1}watched-alive"
        set transaction_key "{tag2}written-by-exec"
        assert {[R 0 cluster keyslot $watched_key] != [R 0 cluster keyslot $transaction_key]}

        R 0 set $watched_key alive
        R 0 watch $watched_key

        R 0 multi
        R 0 set $transaction_key committed
        assert_equal {OK} [R 0 exec]
        assert_equal {committed} [R 0 get $transaction_key]
    }

    test {WATCHed key in another slot flushed by a transaction aborts the watcher's EXEC} {
        set watched_key "{tag1}watched-flush"
        set transaction_key "{tag2}written-with-flush"
        assert {[R 0 cluster keyslot $watched_key] != [R 0 cluster keyslot $transaction_key]}

        set watcher [valkey_client 0]
        $watcher set $watched_key alive
        $watcher watch $watched_key

        R 0 multi
        R 0 set $transaction_key committed
        R 0 flushall
        assert_equal {OK OK} [R 0 exec]

        $watcher multi
        $watcher set $transaction_key committed-by-watcher
        set reply [$watcher exec]
        $watcher close

        assert_equal {} $reply
    }
}

proc file_inode {path} {
    file stat $path st
    return $st(ino)
}

tags {external:skip cluster singledb} {
    set old_singledb $::singledb
    set ::singledb 1
    start_server {overrides {cluster-enabled yes}} {
        test {nodes.conf stays locked after the config is saved} {
            set dir [lindex [r config get dir] 1]
            set cluster_conf [lindex [r config get cluster-config-file] 1]
            set conf_path [file join $dir $cluster_conf]

            # Every save publishes nodes.conf with rename(), which puts a new inode
            # under the name. Force one, then confirm the running node still holds
            # the lock that stops a second node from using the same file.
            set inode_before [file_inode $conf_path]
            assert_equal {OK} [r cluster saveconfig]
            wait_for_condition 50 100 {
                [file_inode $conf_path] != $inode_before
            } else {
                fail "the save did not replace $cluster_conf"
            }

            # flock() does not exist on Solaris, so clusterLockConfig() does not lock
            # at all there and a second node is expected to start.
            if {$::tcl_platform(os) ne "SunOS"} {
                set logfile [file join $dir second-node.log]
                set pid [exec $::VALKEY_SERVER_BIN --port 0 \
                             --unixsocket [file join $dir second-node.sock] \
                             --cluster-enabled yes \
                             --dir $dir \
                             --cluster-config-file $cluster_conf \
                             --logfile $logfile &]

                wait_for_condition 100 100 {
                    ![process_is_alive $pid]
                } else {
                    catch {exec kill -9 $pid}
                    fail "a second node started while $cluster_conf was already in use"
                }
                assert_match "*already used by a different Cluster node*" [exec cat $logfile]
            }
        }
    }
    set ::singledb $old_singledb
}

start_cluster 2 0 {tags {cluster external:skip needs:debug}} {
    test "A lost PING does not leave a node stuck in PFAIL when the peer keeps sending PINGs" {
        set CLUSTER_PACKET_TYPE_MEET 2
        set CLUSTER_PACKET_TYPE_NONE -1
        set CLUSTER_PACKET_TYPE_ALL -2
        set R1_nodeid [R 1 cluster myid]

        # Configure different timeout values to better reproduce the issue.
        R 0 config set cluster-node-timeout 15000
        R 1 config set cluster-node-timeout 1500

        # Drop all packets on R0 and wait for pfail.
        R 0 debug drop-cluster-packet-filter $CLUSTER_PACKET_TYPE_ALL
        wait_for_condition 1000 50 {
           [cluster_has_flag [cluster_get_node_by_id 0 $R1_nodeid] "fail?"]
        } else {
            puts "R 0 cluster nodes:"
            puts [R 0 cluster nodes]
            fail "R0 did not mark R1 as PFAIL"
        }

        # Remember some information after the PFAIL.
        set R0_ping_sent [dict get [cluster_get_node_by_id 0 $R1_nodeid] ping_sent]
        set R0_ping_received [CI 0 cluster_stats_messages_ping_received]

        # Restore the DEBUG setting on R0, but exclude MEET first to avoid
        # multiple MEET reconnections. We will restore it after R0 receives
        # the PING and refreshes data_received.
        R 0 debug drop-cluster-packet-filter $CLUSTER_PACKET_TYPE_MEET
        wait_for_condition 1000 50 {
           [CI 0 cluster_stats_messages_ping_received] > $R0_ping_received
        } else {
            fail "R0 did not receive the PING"
        }
        R 0 debug drop-cluster-packet-filter $CLUSTER_PACKET_TYPE_NONE

        # Ensure ping_sent does not get stuck and R0 can send PINGs.
        wait_for_condition 1000 50 {
           [dict get [cluster_get_node_by_id 0 $R1_nodeid] ping_sent] != $R0_ping_sent
        } else {
            puts "R 0 cluster nodes:"
            puts [R 0 cluster nodes]
            fail "R0 did not send the PING"
        }

        # All packets are being sent and received normally, and R0 should be
        # able to remove the PFAIL flag.
        wait_for_condition 1000 50 {
            ![cluster_has_flag [cluster_get_node_by_id 0 $R1_nodeid] "fail?"]
        } else {
            puts "R 0 cluster nodes:"
            puts [R 0 cluster nodes]
            fail "R0 did not remove the PFAIL flag"
        }
        wait_for_cluster_state ok
    }
}

start_cluster 2 1 {tags {external:skip cluster needs:debug}} {
    test "Replica survives CLUSTER REPLICATE sent by its primary" {
        wait_for_cluster_state ok
        set new_primary_id [R 1 CLUSTER MYID]
        R 0 DEBUG REPLICATE CLUSTER REPLICATE $new_primary_id
        wait_for_condition 100 100 {
            [dict get [cluster_get_myself 2] slaveof] eq $new_primary_id
        } else {
            fail "Replica did not switch to the new primary"
        }
        assert_equal {PONG} [R 2 PING]
    }
}
