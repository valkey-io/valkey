# Test raft cluster persistence (nodes.conf format, recovery, corruption).

tags {external:skip cluster singledb} {

test "Raft persistence: corrupt log line CRC prevents startup" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        # Get nodes.conf path and config file.
        set dir [lindex [R 0 CONFIG GET dir] 1]
        set nodes_conf "$dir/nodes.conf"
        set port [srv 0 port]
        set config_file [srv 0 config_file]

        # Stop server gracefully.
        catch {R 0 SHUTDOWN NOSAVE}

        # Append a corrupt log line (bad CRC) to the existing nodes.conf.
        set fake_id [string repeat f 40]
        set fake_addr "127.0.0.1:9999@19999,,tls-port=0,shard-id=[string repeat a 40]"
        set corrupt_line "log ffffffffffffffff 99 1 NODE_JOIN $fake_id $fake_addr"
        set fp [open $nodes_conf a]
        puts $fp $corrupt_line
        close $fp

        # Try to start server — it should panic.
        catch {exec $::VALKEY_SERVER_BIN $config_file --port $port --dir $dir} output
        assert_match "*Corrupt raft log line: CRC mismatch*" $output

        # Restart cleanly for framework teardown (remove corrupt line).
        set fp [open $nodes_conf w]
        close $fp
        restart_server 0 true true
    }
}


test "Raft persistence: missing log entry (index gap) prevents startup" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set dir [lindex [R 0 CONFIG GET dir] 1]
        set nodes_conf "$dir/nodes.conf"
        set port [srv 0 port]
        set config_file [srv 0 config_file]

        # Stop server gracefully.
        catch {R 0 SHUTDOWN NOSAVE}

        # Append a valid log line at index 2 (skipping index 1) to create
        # a gap. CRC is precomputed for this exact payload.
        set line "log 33420fe746511517 2 1 NODE_JOIN ffffffffffffffffffffffffffffffffffffffff 127.0.0.1:9999@19999,,tls-port=0,shard-id=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
        set fp [open $nodes_conf a]
        puts $fp $line
        close $fp

        # Try to start server — it should panic.
        catch {exec $::VALKEY_SERVER_BIN $config_file --port $port --dir $dir} output
        assert_match "*Corrupt raft log: index gap*" $output

        # Restart cleanly for framework teardown (remove corrupt line).
        set fp [open $nodes_conf w]
        close $fp
        restart_server 0 true true
    }
}

test "Raft persistence: corrupt snapshot CRC prevents startup" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set dir [lindex [R 0 CONFIG GET dir] 1]
        set nodes_conf "$dir/nodes.conf"
        set port [srv 0 port]
        set config_file [srv 0 config_file]

        # Stop server gracefully.
        catch {R 0 SHUTDOWN NOSAVE}

        # Replace the crc line with a wrong checksum.
        set fp [open $nodes_conf r]
        set content [read $fp]
        close $fp
        regsub {crc [0-9a-f]+} $content {crc ffffffffffffffff} content
        set fp [open $nodes_conf w]
        puts -nonewline $fp $content
        close $fp

        # Try to start server — it should panic due to CRC mismatch.
        catch {exec $::VALKEY_SERVER_BIN $config_file --port $port --dir $dir} output
        assert_match "*snapshot CRC mismatch*" $output
    }
}

test "Raft persistence: repeated log index with another term prevents startup" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set dir [lindex [R 0 CONFIG GET dir] 1]
        set nodes_conf "$dir/nodes.conf"
        set port [srv 0 port]
        set config_file [srv 0 config_file]

        # Stop server gracefully.
        catch {R 0 SHUTDOWN NOSAVE}

        # Append two valid log lines at index 1 with different terms. The CRCs
        # are precomputed for these exact payloads.
        set fp [open $nodes_conf a]
        puts $fp "log baba3a83b2e4d9e7 1 1 NOOP"
        puts $fp "log b544284a5f5fff70 1 2 NOOP"
        close $fp

        # Try to start server — it should panic.
        catch {exec $::VALKEY_SERVER_BIN $config_file --port $port --dir $dir} output
        assert_match "*Corrupt raft log: index gap (expected 2, got 1)*" $output

        # Restart cleanly for framework teardown (remove the log lines).
        set fp [open $nodes_conf w]
        close $fp
        restart_server 0 true true
    }
}

test "Raft persistence: incomplete last log line (short write) is discarded" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        set dir [lindex [R 0 CONFIG GET dir] 1]
        set nodes_conf "$dir/nodes.conf"
        set port [srv 0 port]

        # Stop server gracefully.
        catch {R 0 SHUTDOWN NOSAVE}

        # Append a corrupt log line WITHOUT trailing newline (simulates
        # a crash during write — the line was never fully written).
        set fp [open $nodes_conf a]
        puts -nonewline $fp "log ffffffffffffffff 99 1 NODE_JOIN [string repeat f 40] 127.0.0.1:9999@19999"
        close $fp

        # Server should start normally (discard the incomplete line).
        restart_server 0 true true

        # Only myself should be known (the corrupt entry was discarded).
        assert_equal 1 [CI 0 cluster_known_nodes]

        # Verify the warning was logged.
        verify_log_message 0 "*Discarding incomplete last log line*" 0
    }
}

test "Raft persistence: singleton slot changes survive a crash" {
    start_server {overrides {cluster-enabled yes cluster-protocol raft cluster-node-timeout 1000}} {
        # Before the first MEET the log is empty and slot changes are applied
        # locally, so nodes.conf is the only copy.
        assert_equal OK [R 0 CLUSTER ADDSLOTSRANGE 0 31]
        exec kill -9 [srv 0 pid]
        restart_server 0 true false
        assert_equal 32 [CI 0 cluster_slots_assigned]

        assert_equal OK [R 0 CLUSTER DELSLOTSRANGE 0 15]
        exec kill -9 [srv 0 pid]
        restart_server 0 true false
        assert_equal 16 [CI 0 cluster_slots_assigned]
    }
}

start_cluster 3 0 {tags {external:skip cluster} overrides {cluster-protocol raft cluster-node-timeout 5000}} {
    test "Raft persistence: node restarts after a crash following CLUSTER SAVECONFIG" {
        # R 0 is the leader, so CONFIG SET appends an entry right away and the
        # save runs before beforeSleep has persisted it.
        assert_equal leader [CI 0 cluster_raft_role]
        R 0 MULTI
        R 0 CONFIG SET cluster-announce-hostname saved.example.com
        R 0 CLUSTER SAVECONFIG
        assert_equal {OK OK} [R 0 EXEC]
        exec kill -9 [srv 0 pid]
        restart_server 0 true false
        wait_for_cluster_state ok
    }

    test "Raft persistence: log entries that are already applied are skipped" {
        # As on a follower that applied the entries before CLUSTER SAVECONFIG.
        set path [cluster_nodes_conf_path 1]
        set port [srv -1 port]
        set config_file [srv -1 config_file]
        set dir [file dirname $path]
        catch {R 1 SHUTDOWN NOSAVE}
        set fp [open $path r]
        set content [read $fp]
        close $fp
        assert {[regexp {lastApplied (\d+) snapshotTerm (\d+)} $content -> applied term]}

        # The last applied entry with another term is still an error. A CRC of
        # 0 isn't checked.
        set fp [open $path a]
        puts $fp "log 0 $applied [expr {$term + 1}] NOOP"
        close $fp
        catch {exec $::VALKEY_SERVER_BIN $config_file --port $port --dir $dir} output
        assert_match "*Corrupt raft log: index gap (expected *, got $applied)*" $output

        set fp [open $path w]
        puts -nonewline $fp $content
        puts $fp "log 0 [expr {$applied - 1}] 1 NOOP"
        puts $fp "log 0 $applied $term NOOP"
        close $fp
        restart_server -1 true false
        wait_for_cluster_state ok
    }
}
} ;# tags
