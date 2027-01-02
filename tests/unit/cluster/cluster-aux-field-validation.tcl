# Tests for cluster AUX field control-character and delimiter rejection.
# Validates that isValidAuxChar rejects characters that could corrupt
# nodes.conf or enable injection attacks.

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

    test "availability-zone rejects space" {
        assert_error "ERR CONFIG SET failed*availability-zone*invalid character*" {
            R 0 CONFIG SET availability-zone "Zone A"
        }
    }

    test "availability-zone rejects comma" {
        assert_error "ERR CONFIG SET failed*availability-zone*invalid character*" {
            R 0 CONFIG SET availability-zone "az,1"
        }
    }

    test "availability-zone rejects equals sign" {
        assert_error "ERR CONFIG SET failed*availability-zone*invalid character*" {
            R 0 CONFIG SET availability-zone "a=b"
        }
    }

    test "availability-zone rejects control characters (newline)" {
        assert_error "ERR CONFIG SET failed*availability-zone*invalid character*" {
            R 0 CONFIG SET availability-zone "zone-a\n"
        }
    }

    test "availability-zone rejects value exceeding length limit" {
        assert_error "ERR CONFIG SET failed*availability-zone*too long*" {
            R 0 CONFIG SET availability-zone [string repeat "a" 300]
        }
    }

    test "availability-zone accepts a valid value" {
        test_config_set {R 0} availability-zone "us-east-1a"
        assert_equal "us-east-1a" [lindex [R 0 CONFIG GET availability-zone] 1]
    }

    test "availability-zone accepts empty string to reset" {
        R 0 CONFIG SET availability-zone "us-east-1a"
        R 0 CONFIG SET availability-zone ""
        assert_equal "" [lindex [R 0 CONFIG GET availability-zone] 1]
    }
}

start_server {tags {external:skip}} {
    test "availability-zone accepts a value with a space on a standalone server" {
        r config set availability-zone "Zone A"
        assert_equal "Zone A" [lindex [r config get availability-zone] 1]
        r config set availability-zone ""
    }
}
