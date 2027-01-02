proc find_slots_for_node {node_idx node_id_to_find} {
    set shards_cfg [R $node_idx CLUSTER SHARDS]
    foreach shard_cfg $shards_cfg {
        set nodes [dict get $shard_cfg nodes]
        foreach node $nodes {
            if {[dict get $node id] eq $node_id_to_find} {
                return [dict get $shard_cfg slots]
            }
        }
    }
    return [list]
}

proc find_primary_node {number_of_shards shard_id} {
    # primary indexes: [0..$number_of_shards-1]
    for {set i 0}  {$i < $number_of_shards} {incr i} {
        if {[R $i CLUSTER MYSHARDID] eq $shard_id} {
            return $i
        }
    }
    fail "Can't find shard $shard_id across $number_of_shards primaries."
}

set number_of_shards 3
start_cluster $number_of_shards $number_of_shards {tags {external:skip cluster}} {
    test "Cluster should start ok" {
        wait_for_cluster_state ok
    }

    test "CLUSTER REPLICATE NO ONE should turn node into empty primary" {
        upvar number_of_shards number_of_shards
        # primary indexes: [0..$number_of_shards-1]
        # replica indexes: [$number_of_shards..2*$number_of_shards-1]
        # We are just taking first replica index for testing.
        set replica_node $number_of_shards
        set replica_node_id [R $replica_node CLUSTER MYID]
        set shard_id [R $replica_node CLUSTER MYSHARDID]
        # make sure node is replica
        wait_for_condition 100 100 {
            [string first "slave" [R $replica_node ROLE]] >= 0
        } else {
            puts "R $replica_node ROLE: [R $replica_node ROLE]"
            fail "R $replica_node didn't assume replica role in time"
        }
        # Adding some data to replica's shard
        set primary_node [find_primary_node $number_of_shards $shard_id]
        wait_for_condition 100 100 {
            ([catch {R $primary_node SET [randomKey] "some-value"} resp] == 0) && ($resp eq {OK})
        } else {
            puts "R $primary_node SCAN 0: [R $primary_node SCAN 0]"
            fail "Failed to add some key to primary node $primary_node in shard $shard_id."
        }
        # and wait for data is replicated to replica
        wait_for_condition 100 100 {
            [R $replica_node DBSIZE] > 0
        } else {
            puts "R $replica_node DBSIZE: [R $replica_node DBSIZE]"
            fail "Replica $replica_node didn't replicate data from primary."
        }

        assert_equal "OK" [R $replica_node CLUSTER REPLICATE NO ONE]

        # make sure node is turned into primary
        wait_for_condition 100 100 {
            [string first "master" [R $replica_node ROLE]] >= 0
        } else {
            puts "R $replica_node ROLE: [R $replica_node ROLE]"
            fail "R $replica_node didn't assume primary role in time"
        }

        # make sure shard id is changed
        assert_not_equal $shard_id [R $replica_node CLUSTER MYSHARDID]
        assert_equal 0 [R $replica_node DBSIZE]

        # checking that new primary has no slots across all nodes
        foreach node_idx {0 1 2 3 4 5} {
            wait_for_condition 100 100 {
                [llength [find_slots_for_node $node_idx $replica_node_id]] == 0
            } else {
                puts "R $node_idx still returns node $replica_node_id owning slots: [find_slots_for_node $node_idx $replica_node_id]"
                fail "R $node_idx didn't refresh topology after detaching replica $replica_node/$replica_node_id"
            }
        }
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

    test "Replica full syncs after CLUSTER REPLICATE NO ONE sent by its primary" {
        # "foo" hashes to a slot owned by node 1, the replica's primary now.
        R 1 SET foo bar
        wait_for_ofs_sync [srv -1 client] [srv -2 client]
        R 1 DEBUG REPLICATE CLUSTER REPLICATE NO ONE
        wait_for_condition 100 100 {
            [lindex [R 2 ROLE] 0] eq {master}
        } else {
            fail "Replica did not become a primary"
        }
        R 2 CLUSTER REPLICATE [R 1 CLUSTER MYID]
        wait_for_condition 100 100 {
            [status [srv -2 client] master_link_status] eq {up}
        } else {
            fail "Replica did not resync"
        }
        assert_equal 1 [R 2 DBSIZE]
    }
}

proc leave_last_slot_unassigned {masters replicas} {
    R 0 CLUSTER ADDSLOTSRANGE 0 16382
}

start_cluster 1 1 {tags {external:skip cluster} overrides {cluster-require-full-coverage no}} {
    test "Replica whose primary was deleted survives a primary claiming an unassigned slot" {
        # Replicate a node that is still in handshake. When the handshake
        # times out the node is deleted and R 1 is left with no primary.
        set dead_port [find_available_port $::baseport $::portcount]
        R 1 CLUSTER MEET 127.0.0.1 $dead_port
        foreach n [get_cluster_nodes 1] {
            if {[cluster_has_flag $n handshake]} {
                R 1 CLUSTER REPLICATE [dict get $n id]
            }
        }
        wait_for_condition 100 100 {
            [llength [get_cluster_nodes 1]] == 2
        } else {
            fail "Handshake node was not deleted"
        }
        assert_equal "-" [dict get [get_myself 1] slaveof]

        R 0 CLUSTER ADDSLOTS 16383
        wait_for_condition 100 100 {
            [lindex [R 1 CLUSTER SLOTS] 0 1] == 16383
        } else {
            fail "R 1 did not learn the new slot"
        }
        assert_equal PONG [R 1 PING]
    }
} leave_last_slot_unassigned

start_cluster 1 1 {tags {external:skip cluster}} {
    test "CLUSTER REPLICATE is not allowed from scripts" {
        wait_for_sync [srv -1 client]
        R 0 FUNCTION LOAD {#!lua name=detach
            server.register_function{function_name='detach', callback=function() return server.call('CLUSTER', 'REPLICATE', 'NO', 'ONE') end, flags={'no-writes'}}
        }
        wait_for_ofs_sync [srv 0 client] [srv -1 client]

        assert_error {*This Valkey command is not allowed from script*} {R 1 FCALL_RO detach 0}
        assert_error {*This Valkey command is not allowed from script*} {R 1 EVAL {return server.call('CLUSTER', 'REPLICATE', 'NO', 'ONE')} 0}
        assert_equal {slave} [lindex [R 1 ROLE] 0]
    }
}

start_cluster 1 1 {tags {external:skip cluster}} {
    test "EVAL and FCALL cannot run CLUSTER REPLICATE NO ONE on a replica with keys" {
        wait_for_sync [srv -1 client]
        R 0 function load {#!lua name=replnoonelib
            server.register_function{function_name='replnoone', flags={'no-writes'},
                callback=function() return server.call('cluster','replicate','no','one') end}}
        R 0 set foo bar
        wait_for_ofs_sync [Rn 0] [Rn 1]
        assert_equal 1 [R 1 dbsize]

        assert_error {*not allowed from script*} {R 1 eval {return server.call('cluster','replicate','no','one')} 0}
        assert_error {*not allowed from script*} {R 1 fcall replnoone 0}
        assert_equal PONG [R 1 ping]
        assert_equal 1 [R 1 dbsize]
        assert_equal slave [lindex [R 1 role] 0]
    }
}

# CLUSTER RESET and CLUSTER REPLICATE NO ONE on a replica turn the node into an
# empty primary. The replication backlog and the AOF must record the flush
# (FUNCTION FLUSH and FLUSHALL), not the cluster command, so that a partial sync
# from the old replication id, or a restart that replays the AOF, does not bring
# the flushed keys back.

# Send a raw PSYNC to the node at level $level, check the +CONTINUE reply, and
# return the socket, a replica-flagged link.
proc psync_link {level replid offset} {
    if {$::tls} {
        set s [::tls::socket [srv $level host] [srv $level port]]
    } else {
        set s [socket [srv $level host] [srv $level port]]
    }
    fconfigure $s -translation binary
    puts -nonewline $s "PSYNC $replid $offset\r\n"
    flush $s
    assert_match {+CONTINUE*} [string trim [gets $s]]
    return $s
}

# Return the commands the node at level $level sends from its backlog after
# $offset (PINGs left out).
proc psync_backlog {level replid offset} {
    set s [psync_link $level $replid $offset]
    set cmds {}
    while {1} {
        set v [read_from_replication_stream $s]
        if {$v eq ""} break
        if {$v ne "ping"} {lappend cmds $v}
    }
    close $s
    return $cmds
}

# True when some command in the backlog list matches the glob pattern.
proc backlog_has {cmds pattern} {
    foreach c $cmds {
        if {[string match -nocase $pattern $c]} {return 1}
    }
    return 0
}

# Run one reset case on R1 (replica with keys) and check the backlog, the AOF,
# the offset, and the state after a restart.
proc check_reset_case {cmd} {
    # R0 is the primary, R1 the replica under test.
    R 0 set foo bar
    wait_for_ofs_sync [Rn 0] [Rn 1]
    assert_equal 1 [R 1 dbsize]

    set old_replid [status [Rn 1] master_replid]
    set old_offset [status [Rn 1] master_repl_offset]

    R 1 {*}$cmd
    assert_equal 0 [R 1 dbsize]
    assert_equal $old_replid [status [Rn 1] master_replid2]

    # The flush records must be in the backlog after the old offset, the
    # cluster command must not be.
    assert_morethan [status [Rn 1] master_repl_offset] $old_offset
    set backlog [psync_backlog -1 $old_replid [expr {$old_offset + 1}]]
    assert_equal 0 [backlog_has $backlog "cluster *"] \
        "cluster command in backlog after offset $old_offset: $backlog"
    assert_equal 1 [backlog_has $backlog "function flush*"] \
        "no FUNCTION FLUSH in backlog after offset $old_offset: $backlog"
    assert_equal 1 [backlog_has $backlog "flushall*"] \
        "no FLUSHALL in backlog after offset $old_offset: $backlog"

    # The incr AOF holds a FLUSHALL record and no cluster record.
    set aof [read_incr_aofs 1]
    assert {[regexp -nocase {\$8\r\nflushall\r\n} $aof]}
    assert {![regexp -nocase {\$7\r\ncluster\r\n} $aof]}

    # A restart replays the AOF: the flushed keys must stay gone.
    restart_server -1 true false
    assert_equal 0 [R 1 dbsize]
}

# Each case: the command run on the replica, and its `save` config. With save
# points, the flush saves an RDB, which resets server.dirty.
foreach {::rp_cmd ::rp_save} {
    {cluster reset} {}
    {cluster reset hard} {}
    {cluster replicate no one} {}
    {cluster reset} {3600 1}
} {
    start_cluster 1 2 {tags {external:skip cluster} overrides {appendonly yes appendfsync always}} {
        test "$::rp_cmd on a replica with keys (save '$::rp_save') records the flush, not the command" {
            R 1 config set save $::rp_save
            check_reset_case $::rp_cmd
        }
    }
}

start_cluster 1 2 {tags {external:skip cluster} overrides {appendonly yes appendfsync always}} {
    test "CLUSTER RESET on a replica with a function library clears the library after a restart" {
        R 0 function load replace {#!lua name=replresetlib
            redis.register_function('replresetf', function() return 1 end)}
        wait_for_ofs_sync [Rn 0] [Rn 1]
        assert_equal {replresetlib} [dict get [lindex [R 1 function list] 0] library_name]

        set old_replid [status [Rn 1] master_replid]
        set old_offset [status [Rn 1] master_repl_offset]
        R 1 cluster reset
        assert_equal 0 [R 1 dbsize]

        set backlog [psync_backlog -1 $old_replid [expr {$old_offset + 1}]]
        assert_equal 1 [backlog_has $backlog "function flush*"] \
            "no FUNCTION FLUSH in backlog: $backlog"

        restart_server -1 true false
        assert_equal 0 [llength [R 1 function list]]
        assert_equal 0 [R 1 dbsize]
    }
}

start_cluster 1 2 {tags {external:skip cluster} overrides {appendonly yes appendfsync always}} {
    test "CLUSTER RESET on an empty replica writes the flush records and moves the offset" {
        assert_equal 0 [R 1 dbsize]
        wait_for_ofs_sync [Rn 0] [Rn 1]
        set old_replid [status [Rn 1] master_replid]
        set old_offset [status [Rn 1] master_repl_offset]

        assert_equal OK [R 1 cluster reset]
        assert_morethan [status [Rn 1] master_repl_offset] $old_offset

        set backlog [psync_backlog -1 $old_replid [expr {$old_offset + 1}]]
        assert_equal 0 [backlog_has $backlog "cluster *"] \
            "cluster command in backlog: $backlog"
        assert_equal 1 [backlog_has $backlog "function flush*"] \
            "no FUNCTION FLUSH in backlog: $backlog"
        assert_equal 1 [backlog_has $backlog "flushall*"] \
            "no FLUSHALL in backlog: $backlog"
    }
}

start_cluster 1 2 {tags {external:skip cluster} overrides {appendonly yes appendfsync always}} {
    test "CLUSTER RESET on a primary with keys still errors, and on a primary with no keys is +OK" {
        # Replication PINGs move the offset too: keep them out of the window.
        test_config_set [Rn 0] repl-ping-replica-period 3600
        R 0 set foo bar
        assert_error {*CLUSTER RESET can't be called with master nodes containing keys*} {R 0 cluster reset}
        R 0 flushall
        set old_offset [status [Rn 0] master_repl_offset]
        assert_equal OK [R 0 cluster replicate no one]
        assert_equal $old_offset [status [Rn 0] master_repl_offset]
    }
}

start_cluster 1 2 {tags {external:skip cluster} overrides {appendonly yes appendfsync always}} {
    test "MULTI with a FUNCTION LOAD queued before CLUSTER REPLICATE NO ONE on a replica keeps the load before the flush" {
        # Keyless write: any key on R1 is MOVED, because R0 owns the slots.
        R 1 config set replica-read-only no
        R 1 multi
        R 1 function load {#!lua name=r13blib
            redis.register_function('r13bf', function() return 1 end)}
        R 1 cluster replicate no one
        R 1 exec

        # The queued load must reach the AOF, so the restart does not bring
        # the library back.
        set aof [string tolower [read_incr_aofs 1]]
        set load [string first "\$4\r\nload\r\n" $aof]
        set fflush [string first "\$5\r\nflush\r\n" $aof]
        set flushall [string first "\$8\r\nflushall\r\n" $aof]
        assert_equal 1 [expr {$load >= 0}] "no FUNCTION LOAD record in the AOF"
        assert_equal 1 [expr {$fflush >= 0}] "no FUNCTION FLUSH record in the AOF"
        assert_equal 1 [expr {$flushall >= 0}] "no FLUSHALL record in the AOF"
        # The two flush records may come in either order; both follow the load.
        assert {$load < $fflush && $load < $flushall}
        assert {![regexp -nocase {\$7\r\ncluster\r\n} $aof]}
        assert_equal 0 [llength [R 1 function list]]
        assert_equal 0 [R 1 dbsize]

        restart_server -1 true false
        assert_equal 0 [llength [R 1 function list]]
        assert_equal 0 [R 1 dbsize]
    }
}

start_cluster 1 2 {tags {external:skip cluster} overrides {appendonly yes appendfsync always}} {
    test "MULTI with CLUSTER REPLICATE NO ONE on a replica with keys writes the flush records in one transaction" {
        R 0 set foo bar
        wait_for_ofs_sync [Rn 0] [Rn 1]
        assert_equal 1 [R 1 dbsize]
        set old_replid [status [Rn 1] master_replid]
        set old_offset [status [Rn 1] master_repl_offset]

        R 1 multi
        R 1 cluster replicate no one
        R 1 exec
        assert_equal 0 [R 1 dbsize]

        set backlog [psync_backlog -1 $old_replid [expr {$old_offset + 1}]]
        assert_equal 0 [backlog_has $backlog "cluster *"] \
            "cluster command in backlog: $backlog"
        assert_equal 1 [backlog_has $backlog "function flush*"] \
            "no FUNCTION FLUSH in backlog: $backlog"
        assert_equal 1 [backlog_has $backlog "flushall*"] \
            "no FLUSHALL in backlog: $backlog"
        set i_multi [lsearch -nocase -exact $backlog multi]
        set i_ff [lsearch -nocase -glob $backlog "function flush*"]
        set i_fa [lsearch -nocase -glob $backlog "flushall*"]
        set i_exec [lsearch -nocase -exact $backlog exec]
        assert {$i_multi >= 0 && $i_multi < $i_ff && $i_ff < $i_fa && $i_fa < $i_exec}

        restart_server -1 true false
        assert_equal 0 [R 1 dbsize]
    }
}

start_cluster 1 1 {tags {external:skip cluster} overrides {appendonly no save "" forkless-infrastructure-enabled yes crash-memcheck-enabled no}} {
    test "MULTI with CLUSTER REPLICATE NO ONE then a write during a forkless BGSAVE on a replica does not abort" {
        wait_for_ofs_sync [Rn 0] [Rn 1]
        R 1 debug populate 5000
        test_config_set {R 1} rdb-key-save-delay 1000
        test_config_set {R 1} forkless-policy prefer-forkless
        test_config_set {R 1} replica-read-only no
        R 1 bgsave
        test_defer {catch {R 1 bgsave cancel}}
        assert_equal 1 [status [Rn 1] rdb_bgsave_in_progress]
        assert_equal forkless [status [Rn 1] rdb_current_bgsave_type]

        R 1 multi
        R 1 cluster replicate no one
        R 1 function load {#!lua name=p1lib
            server.register_function('p1f', function() return 1 end)}
        catch {R 1 exec} e
        assert_equal 0 [count_log_message -1 "ASSERTION FAILED"] "server aborted: $e"
        assert_equal {OK p1lib} $e
        assert_equal 0 [R 1 dbsize]
        assert_equal 1 [R 1 fcall p1f 0]
    }
}

start_cluster 1 1 {tags {external:skip cluster} overrides {appendonly yes}} {
    test "CLUSTER RESET on a replica with keys under CLIENT PAUSE WRITE does not crash the server" {
        R 0 set foo bar
        wait_for_ofs_sync [Rn 0] [Rn 1]
        assert_equal 1 [R 1 dbsize]
        # With save points the flush saves an RDB.
        test_config_set [Rn 1] save "3600 1"

        R 1 client pause 60000 write
        test_defer {catch {R 1 client unpause}}
        assert_match "*paused_actions:write*" [R 1 info clients]

        set rd [valkey_deferring_client -1]
        test_defer {$rd close}
        test_defer_fail {catch {puts [exec grep -A1 "ASSERTION FAILED" [srv -1 stdout]]}}
        $rd cluster reset
        wait_for_blocked_clients_count 1 50 100 -1
        assert_equal 0 [count_log_message -1 "ASSERTION FAILED"] "the server asserted"

        assert_equal OK [R 1 client unpause]
        assert_equal OK [$rd read]
        assert_equal 0 [R 1 dbsize]
        assert_equal master [s -1 role]
    }
}

start_cluster 1 2 {tags {external:skip cluster} overrides {appendonly yes appendfsync always}} {
    test "CLUSTER RESET on a primary with no keys writes no flush records and keeps its functions" {
        # Replication PINGs move the offset too: keep them out of the window.
        test_config_set [Rn 0] repl-ping-replica-period 3600
        R 0 function load {#!lua name=primresetlib
            redis.register_function('primresetf', function() return 1 end)}
        assert_equal {primresetlib} [dict get [lindex [R 0 function list] 0] library_name]
        assert_equal 0 [R 0 dbsize]
        set old_offset [status [Rn 0] master_repl_offset]

        assert_equal OK [R 0 cluster reset]
        # The reset ran: the node forgot its replicas.
        assert_equal 1 [llength [split [string trim [R 0 cluster nodes]] "\n"]]
        assert_equal $old_offset [status [Rn 0] master_repl_offset]
        set aof [read_incr_aofs 0]
        assert {![regexp -nocase {\$5\r\nflush\r\n} $aof]}
        assert {![regexp -nocase {\$8\r\nflushall\r\n} $aof]}

        restart_server 0 true false
        assert_equal {primresetlib} [dict get [lindex [R 0 function list] 0] library_name]
    }
}

# With AOF off, the records reach the backlog only if they are queued after the
# node stops being a replica (shouldPropagate checks primary_host at queue time).
foreach ::rp_cmd {{cluster reset} {cluster replicate no one}} {
    start_cluster 1 2 {tags {external:skip cluster} overrides {appendonly no}} {
        test "$::rp_cmd on a replica with keys and AOF off records the flush in the backlog" {
            R 0 set foo bar
            wait_for_ofs_sync [Rn 0] [Rn 1]
            assert_equal 1 [R 1 dbsize]
            set old_replid [status [Rn 1] master_replid]
            set old_offset [status [Rn 1] master_repl_offset]

            R 1 {*}$::rp_cmd
            assert_equal 0 [R 1 dbsize]
            assert_morethan [status [Rn 1] master_repl_offset] $old_offset

            set backlog [psync_backlog -1 $old_replid [expr {$old_offset + 1}]]
            assert_equal 0 [backlog_has $backlog "cluster *"] \
                "cluster command in backlog: $backlog"
            assert_equal 1 [backlog_has $backlog "function flush*"] \
                "no FUNCTION FLUSH in backlog: $backlog"
            assert_equal 1 [backlog_has $backlog "flushall*"] \
                "no FLUSHALL in backlog: $backlog"
        }
    }
}

start_cluster 1 2 {tags {external:skip cluster} overrides {appendonly yes appendfsync always}} {
    test "MULTI with CLUSTER RESET SOFT on a replica replies OK, keeps the flush after restart, and writes no cluster command" {
        R 0 set foo bar
        wait_for_ofs_sync [Rn 0] [Rn 1]
        assert_equal 1 [R 1 dbsize]

        # A SET on a replica is MOVED at queue time, so queue a PING first.
        R 1 multi
        R 1 ping
        R 1 cluster reset soft
        assert_equal {PONG OK} [R 1 exec]
        assert_equal 0 [R 1 dbsize]
        assert_equal master [status [Rn 1] role]

        # The incr AOF holds a FLUSHALL record and no cluster record.
        set aof [read_incr_aofs 1]
        assert {[regexp -nocase {\$8\r\nflushall\r\n} $aof]}
        assert {![regexp -nocase {\$7\r\ncluster\r\n} $aof]}

        restart_server -1 true false
        assert_equal 0 [R 1 dbsize]
    }
}

start_cluster 1 2 {tags {external:skip cluster} overrides {appendonly yes appendfsync always}} {
    test "CLUSTER RESET on a replica clears a non-zero db too, also after a restart" {
        # Keys in two dbs: a flush record that clears only the AOF's current
        # db leaves the other one to come back on replay.
        R 0 select 1
        R 0 set dbonekey bar
        R 0 select 0
        R 0 set foo bar
        wait_for_ofs_sync [Rn 0] [Rn 1]
        assert_equal 1 [R 1 dbsize]
        R 1 select 1
        assert_equal 1 [R 1 dbsize]
        assert_match {*dbonekey*} [read_incr_aofs 1]

        R 1 cluster reset
        assert_equal 0 [R 1 dbsize]

        restart_server -1 true false
        assert_equal 0 [R 1 dbsize]
        R 1 select 1
        assert_equal 0 [R 1 dbsize]
    }
}

start_cluster 1 2 {tags {external:skip cluster} overrides {appendonly yes appendfsync always}} {
    test "CLUSTER REPLICATE NO ONE on an empty replica writes the flush records and moves the offset" {
        assert_equal slave [status [Rn 1] role]
        assert_equal 0 [R 1 dbsize]
        wait_for_ofs_sync [Rn 0] [Rn 1]
        set old_replid [status [Rn 1] master_replid]
        set old_offset [status [Rn 1] master_repl_offset]

        assert_equal OK [R 1 cluster replicate no one]
        assert_equal master [status [Rn 1] role]
        assert_morethan [status [Rn 1] master_repl_offset] $old_offset

        set backlog [psync_backlog -1 $old_replid [expr {$old_offset + 1}]]
        assert_equal 0 [backlog_has $backlog "cluster *"] \
            "cluster command in backlog: $backlog"
        assert_equal 1 [backlog_has $backlog "function flush*"] \
            "no FUNCTION FLUSH in backlog: $backlog"
        assert_equal 1 [backlog_has $backlog "flushall*"] \
            "no FLUSHALL in backlog: $backlog"

        set aof [read_incr_aofs 1]
        assert {[regexp -nocase {\$8\r\nflushall\r\n} $aof]}
        assert {![regexp -nocase {\$7\r\ncluster\r\n} $aof]}
    }
}

start_cluster 1 1 {tags {external:skip cluster} overrides {appendonly yes}} {
    test "CLUSTER REPLICATE NO ONE on a replica with keys under CLIENT PAUSE WRITE does not crash the server" {
        R 0 set foo bar
        wait_for_ofs_sync [Rn 0] [Rn 1]
        assert_equal 1 [R 1 dbsize]
        # With save points the flush saves an RDB.
        test_config_set [Rn 1] save "3600 1"

        R 1 client pause 60000 write
        test_defer {catch {R 1 client unpause}}
        assert_match "*paused_actions:write*" [R 1 info clients]

        set rd [valkey_deferring_client -1]
        test_defer {$rd close}
        $rd cluster replicate no one
        wait_for_blocked_clients_count 1 50 100 -1
        assert_equal 0 [count_log_message -1 "ASSERTION FAILED"] "the server asserted"

        assert_equal OK [R 1 client unpause]
        assert_equal OK [$rd read]
        assert_equal 0 [R 1 dbsize]
        assert_equal master [s -1 role]
    }
}

start_cluster 1 0 {tags {external:skip cluster} overrides {appendonly yes}} {
    test "CLUSTER RESET on an empty primary under CLIENT PAUSE WRITE replies at once" {
        R 0 client pause 20000 write
        test_defer {catch {R 0 client unpause}}
        assert_match "*paused_actions:write*" [R 0 info clients]
        set t [clock milliseconds]
        assert_equal OK [R 0 cluster reset]
        if {[clock milliseconds] - $t >= 10000} {fail "the reset was held by the pause"}
        assert_equal OK [R 0 client unpause]
    }
}

start_cluster 1 1 {tags {external:skip cluster} overrides {appendonly yes}} {
    test "CLUSTER RESET on a primary with keys under CLIENT PAUSE WRITE errors at once" {
        R 0 set foo bar
        wait_for_ofs_sync [Rn 0] [Rn 1]
        R 0 client pause 20000 write
        test_defer {catch {R 0 client unpause}}
        set t [clock milliseconds]
        assert_error {*can't be called with master nodes containing keys*} {R 0 cluster reset}
        if {[clock milliseconds] - $t >= 10000} {fail "the reset was held by the pause"}
        assert_equal OK [R 0 client unpause]
        assert_equal 1 [R 0 dbsize]
    }

    test "CLUSTER RESET on an empty replica under CLIENT PAUSE WRITE is postponed, then flushes" {
        # Replication PINGs move the offset too: keep them out of the window.
        test_config_set [Rn 0] repl-ping-replica-period 3600
        R 0 del foo
        wait_for_ofs_sync [Rn 0] [Rn 1]
        assert_equal 0 [R 1 dbsize]
        set before [s -1 master_repl_offset]
        R 1 client pause 60000 write
        test_defer {catch {R 1 client unpause}}
        set rd [valkey_deferring_client -1]
        test_defer {$rd close}
        $rd cluster reset
        wait_for_blocked_clients_count 1 50 100 -1
        assert_equal $before [s -1 master_repl_offset] "the reset wrote during the pause"
        assert_equal OK [R 1 client unpause]
        assert_equal OK [$rd read]
        assert_equal master [s -1 role]
        assert {[s -1 master_repl_offset] > $before}
    }
}

start_cluster 1 1 {tags {external:skip cluster} overrides {appendonly yes}} {
    foreach {cmd} {{cluster reset} {cluster replicate no one}} {
        test "MULTI with $cmd on a replica with keys under CLIENT PAUSE WRITE errors at EXEC and keeps the replica" {
            R 0 set foo bar
            wait_for_ofs_sync [Rn 0] [Rn 1]
            assert_equal 1 [R 1 dbsize]
            set rd [valkey_deferring_client -1]
            test_defer {$rd close}
            $rd multi
            assert_equal OK [$rd read]
            $rd ping
            assert_equal QUEUED [$rd read]
            $rd {*}$cmd
            assert_equal QUEUED [$rd read]
            R 1 client pause 60000 write
            test_defer {catch {R 1 client unpause}}
            $rd exec
            catch {$rd read} reply
            assert_match "*[string toupper $cmd] can't be postponed*" $reply
            assert_equal OK [R 1 client unpause]
            assert_equal 1 [R 1 dbsize]
            assert_equal slave [s -1 role]
        }
    }

    test "MULTI with FUNCTION FLUSH and CLUSTER RESET on a replica with keys is postponed as a whole under CLIENT PAUSE WRITE" {
        R 0 set foo bar
        wait_for_ofs_sync [Rn 0] [Rn 1]
        assert_equal 1 [R 1 dbsize]
        test_config_set [Rn 1] replica-read-only no
        set rd [valkey_deferring_client -1]
        test_defer {$rd close}
        # Queue before the pause: a write is postponed at queue time under a pause.
        $rd multi
        assert_equal OK [$rd read]
        $rd function flush
        assert_equal QUEUED [$rd read]
        $rd cluster reset
        assert_equal QUEUED [$rd read]
        R 1 client pause 60000 write
        test_defer {catch {R 1 client unpause}}
        $rd exec
        # EXEC holds a write, so the whole transaction is postponed.
        wait_for_blocked_clients_count 1 50 100 -1
        assert_equal 1 [R 1 dbsize] "the EXEC ran during the pause"
        assert_equal slave [s -1 role] "the reset ran during the pause"
        assert_equal OK [R 1 client unpause]
        assert_equal {OK OK} [$rd read]
        assert_equal 0 [R 1 dbsize]
        assert_equal master [s -1 role]
    }
}

start_cluster 1 1 {tags {external:skip cluster} overrides {appendonly yes}} {
    test "CLUSTER REPLICATE NO ONE on a primary under CLIENT PAUSE WRITE replies at once" {
        R 0 set foo bar
        R 0 client pause 20000 write
        test_defer {catch {R 0 client unpause}}
        set t [clock milliseconds]
        assert_equal OK [R 0 cluster replicate no one]
        if {[clock milliseconds] - $t >= 10000} {fail "the command was held by the pause"}
        assert_equal OK [R 0 client unpause]
        assert_equal 1 [R 0 dbsize]
    }

    test "CLUSTER REPLICATE NO ONE on an empty replica under CLIENT PAUSE WRITE is postponed, then flushes" {
        # Replication PINGs move the offset too: keep them out of the window.
        test_config_set [Rn 0] repl-ping-replica-period 3600
        R 0 del foo
        wait_for_ofs_sync [Rn 0] [Rn 1]
        assert_equal 0 [R 1 dbsize]
        set before [s -1 master_repl_offset]
        R 1 client pause 60000 write
        test_defer {catch {R 1 client unpause}}
        set rd [valkey_deferring_client -1]
        test_defer {$rd close}
        $rd cluster replicate no one
        wait_for_blocked_clients_count 1 50 100 -1
        assert_equal slave [s -1 role] "the command ran during the pause"
        assert_equal $before [s -1 master_repl_offset] "the command wrote during the pause"
        assert_equal OK [R 1 client unpause]
        assert_equal OK [$rd read]
        assert_equal master [s -1 role]
        assert {[s -1 master_repl_offset] > $before}
    }
}

# A replica-flagged connection skips processCommand's pause gate, so its reset reaches
# the handler under CLIENT PAUSE ALL, which does not set the client write pause action.
# Under CLIENT PAUSE ALL the test's own commands wait too, so the pause expires by itself
# and the server log shows whether the reset ran or the server aborted during it.
foreach {::link_cmd ::link_log} {{cluster reset} {Cluster reset (user request} {cluster replicate no one} {Stop replication and turning myself}} {
    start_cluster 1 1 {tags {external:skip cluster} overrides {appendonly yes}} {
        test "$::link_cmd from a replica link on an empty replica under CLIENT PAUSE ALL waits for the pause" {
            assert_equal 0 [R 1 dbsize]
            set before [s -1 master_repl_offset]
            set link [psync_link -1 [s -1 master_replid] [expr {$before + 1}]]
            test_defer {close $link}
            set loglines [count_log_lines -1]
            # The pause must outlast the checks below, which wait for it too.
            set pause_ms [expr {$::valgrind ? 30000 : 3000}]
            R 1 client pause $pause_ms all
            puts -nonewline $link [formatCommand {*}$::link_cmd]
            flush $link
            after 1000
            assert_equal 0 [count_log_message -1 "ASSERTION FAILED"]
            assert_equal 0 [count_log_message -1 "$::link_log*"] "the command ran during the pause"
            assert_equal PONG [R 1 ping]
            wait_for_log_messages -1 [list "*$::link_log*"] $loglines [expr {$pause_ms / 100 + 50}] 100
            wait_for_condition 50 100 {[s -1 role] eq "master"} else {fail "the reset did not run after the pause"}
            assert {[s -1 master_repl_offset] > $before}
        }
    }
}

# A pause set inside the same EXEC lets the reset run, as without a pause.
foreach ::ip_order {pause-first reset-first} {
    start_cluster 1 1 {tags {external:skip cluster} overrides {appendonly yes}} {
        test "MULTI with CLIENT PAUSE WRITE and CLUSTER RESET ($::ip_order) on a replica with keys runs the reset" {
            R 0 set foo bar
            wait_for_ofs_sync [Rn 0] [Rn 1]
            assert_equal 1 [R 1 dbsize]
            assert_equal slave [s -1 role]
            test_defer {catch {R 1 client unpause}}
            R 1 multi
            if {$::ip_order eq "pause-first"} {
                R 1 client pause 60000 write
                R 1 cluster reset
            } else {
                R 1 cluster reset
                R 1 client pause 60000 write
            }
            catch {R 1 exec} reply
            assert_equal write [s -1 paused_actions] "the pause in the transaction did not take effect"
            assert_equal {OK OK} $reply
            assert_equal master [s -1 role]
            assert_equal 0 [R 1 dbsize]
        }
    }
}

# Nothing propagates while loading, so an AOF's CLUSTER RESET replays under a pause.
start_cluster 1 1 {tags {external:skip cluster} overrides {appendonly yes appendfsync always}} {
    test "DEBUG LOADAOF of an AOF holding CLUSTER RESET on a replica under CLIENT PAUSE WRITE runs the reset" {
        R 0 set foo bar
        wait_for_ofs_sync [Rn 0] [Rn 1]
        assert_equal 1 [R 1 dbsize]
        append_binary_file [get_last_incr_aof_path [Rn 1]] [formatCommand cluster reset]
        R 1 client pause 60000 write
        test_defer {catch {R 1 client unpause}}
        assert_equal OK [R 1 debug loadaof]
        assert_equal 0 [count_log_message -1 "ASSERTION FAILED"]
        assert_equal master [s -1 role]
        assert_equal 0 [R 1 dbsize]
        assert_equal OK [R 1 client unpause]
    }
}
