# Tests for cluster AUX field control-character, delimiter and length rejection.
# Validates that isValidAuxChar rejects characters that could corrupt
# nodes.conf or enable injection attacks, and that values too long to be read
# back from nodes.conf are rejected or ignored.

start_cluster 1 0 {tags {external:skip cluster}} {
    test "cluster-announce-ip rejects control characters (newline)" {
        assert_error "ERR CONFIG SET failed*cluster-announce-ip*invalid character*" {
            R 0 CONFIG SET cluster-announce-ip "10.0.0.1\n"
        }
    }

    test "cluster-announce-ip rejects control characters (carriage return)" {
        assert_error "ERR CONFIG SET failed*cluster-announce-ip*invalid character*" {
            R 0 CONFIG SET cluster-announce-ip "10.0.0.1\r"
        }
    }

    test "cluster-announce-ip rejects control characters (null byte)" {
        assert_error "ERR CONFIG SET failed*cluster-announce-ip*invalid character*" {
            R 0 CONFIG SET cluster-announce-ip "10.0.0.1\x00"
        }
    }

    test "cluster-announce-ip rejects control characters (tab)" {
        assert_error "ERR CONFIG SET failed*cluster-announce-ip*invalid character*" {
            R 0 CONFIG SET cluster-announce-ip "10.0.0.1\t"
        }
    }

    test "cluster-announce-ip rejects space" {
        assert_error "ERR CONFIG SET failed*cluster-announce-ip*invalid character*" {
            R 0 CONFIG SET cluster-announce-ip "10.0.0.1 injected"
        }
    }

    test "cluster-announce-ip rejects comma" {
        assert_error "ERR CONFIG SET failed*cluster-announce-ip*invalid character*" {
            R 0 CONFIG SET cluster-announce-ip "10.0.0.1,evil"
        }
    }

    test "cluster-announce-ip rejects equals sign" {
        assert_error "ERR CONFIG SET failed*cluster-announce-ip*invalid character*" {
            R 0 CONFIG SET cluster-announce-ip "10.0.0.1=evil"
        }
    }

    test "cluster-announce-ip rejects double quote" {
        assert_error "ERR CONFIG SET failed*cluster-announce-ip*invalid character*" {
            R 0 CONFIG SET cluster-announce-ip "10.0.0.1\"evil"
        }
    }

    test "cluster-announce-ip rejects single quote" {
        assert_error "ERR CONFIG SET failed*cluster-announce-ip*invalid character*" {
            R 0 CONFIG SET cluster-announce-ip "10.0.0.1'evil"
        }
    }

    test "cluster-announce-ip rejects backslash" {
        assert_error "ERR CONFIG SET failed*cluster-announce-ip*invalid character*" {
            R 0 CONFIG SET cluster-announce-ip "10.0.0.1\\evil"
        }
    }

    test "cluster-announce-ip accepts valid IPv4" {
        R 0 CONFIG SET cluster-announce-ip "192.168.1.100"
        assert_equal "192.168.1.100" [lindex [R 0 CONFIG GET cluster-announce-ip] 1]
    }

    test "cluster-announce-ip accepts valid IPv6" {
        R 0 CONFIG SET cluster-announce-ip "::1"
        assert_equal "::1" [lindex [R 0 CONFIG GET cluster-announce-ip] 1]
    }

    test "cluster-announce-ip accepts empty string to reset" {
        R 0 CONFIG SET cluster-announce-ip "192.168.1.100"
        R 0 CONFIG SET cluster-announce-ip ""
        assert_equal "" [lindex [R 0 CONFIG GET cluster-announce-ip] 1]
    }

    test "cluster-announce-ip accepts a hostname" {
        R 0 CONFIG SET cluster-announce-ip "my-node.example.com"
        assert_equal "my-node.example.com" [lindex [R 0 CONFIG GET cluster-announce-ip] 1]
    }

    test "cluster-announce-ip rejects IP with port" {
        assert_error "ERR CONFIG SET failed*cluster-announce-ip*not a valid*" {
            R 0 CONFIG SET cluster-announce-ip "10.1.131.239:6380"
        }
    }

    test "cluster-announce-ip rejects value that is neither IP nor hostname" {
        assert_error "ERR CONFIG SET failed*cluster-announce-ip*not a valid*" {
            R 0 CONFIG SET cluster-announce-ip "under_score"
        }
    }

    test "cluster-announce-ip rejects value exceeding length limit" {
        assert_error "ERR CONFIG SET failed*cluster-announce-ip*too long*" {
            R 0 CONFIG SET cluster-announce-ip [string repeat "a" 100]
        }
    }

    test "cluster-announce-human-nodename rejects control characters" {
        assert_error "ERR CONFIG SET failed*cluster-announce-human-nodename*invalid character*" {
            R 0 CONFIG SET cluster-announce-human-nodename "node\ninjected"
        }
    }

    test "cluster-announce-human-nodename rejects space" {
        assert_error "ERR CONFIG SET failed*cluster-announce-human-nodename*invalid character*" {
            R 0 CONFIG SET cluster-announce-human-nodename "node injected"
        }
    }

    test "cluster-announce-human-nodename rejects comma" {
        assert_error "ERR CONFIG SET failed*cluster-announce-human-nodename*invalid character*" {
            R 0 CONFIG SET cluster-announce-human-nodename "node,injected"
        }
    }

    test "cluster-announce-human-nodename rejects equals sign" {
        assert_error "ERR CONFIG SET failed*cluster-announce-human-nodename*invalid character*" {
            R 0 CONFIG SET cluster-announce-human-nodename "node=injected"
        }
    }

    test "cluster-announce-human-nodename rejects double quote" {
        assert_error "ERR CONFIG SET failed*cluster-announce-human-nodename*invalid character*" {
            R 0 CONFIG SET cluster-announce-human-nodename "node\"injected"
        }
    }

    test "cluster-announce-human-nodename rejects single quote" {
        assert_error "ERR CONFIG SET failed*cluster-announce-human-nodename*invalid character*" {
            R 0 CONFIG SET cluster-announce-human-nodename "node'injected"
        }
    }

    test "cluster-announce-human-nodename rejects backslash" {
        assert_error "ERR CONFIG SET failed*cluster-announce-human-nodename*invalid character*" {
            R 0 CONFIG SET cluster-announce-human-nodename "node\\injected"
        }
    }

    test "cluster-announce-human-nodename rejects value exceeding length limit" {
        assert_error "ERR CONFIG SET failed*cluster-announce-human-nodename*less than 256 characters*" {
            R 0 CONFIG SET cluster-announce-human-nodename [string repeat "a" 256]
        }
    }

    test "availability-zone rejects value exceeding length limit" {
        assert_error "ERR CONFIG SET failed*availability-zone*less than 256 characters*" {
            R 0 CONFIG SET availability-zone [string repeat "a" 256]
        }
    }

    test "nodes.conf with a too long nodename and availability zone still loads" {
        set myid [R 0 CLUSTER MYID]
        set conf_path [cluster_nodes_conf_path 0]
        catch {R 0 shutdown nosave}

        # Give this node's line a nodename longer than the loader's line buffer
        # and a too long availability zone, as an older version could save.
        # Raise currentEpoch on the vars line and leave that last line without
        # a newline, to check it is still read.
        set new_lines {}
        foreach line [split [string trimright [read_file $conf_path] "\n"] "\n"] {
            if {[string first $myid $line] == 0} {
                set fields [split $line " "]
                regsub {,nodename=[^,]*} [lindex $fields 1] {} addr
                append addr ",nodename=[string repeat n 2200000],availability-zone=[string repeat z 300]"
                set line [join [lreplace $fields 1 1 $addr] " "]
            } elseif {[string match "vars *" $line]} {
                regsub {currentEpoch [0-9]+} $line {currentEpoch 7} line
            }
            lappend new_lines $line
        }
        set fd [open $conf_path w]
        puts -nonewline $fd [join $new_lines "\n"]
        close $fd

        # The node keeps its identity and slots, and only the long values are dropped.
        restart_server 0 true false
        assert_equal $myid [R 0 CLUSTER MYID]
        assert_equal 16384 [CI 0 cluster_slots_assigned]
        assert_equal 7 [CI 0 cluster_current_epoch]
        verify_log_message 0 "*Ignoring too long nodename for node $myid*" 0
        verify_log_message 0 "*Ignoring too long availability zone for node $myid*" 0
    }
}
