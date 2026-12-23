tags {"external:skip logreqres:skip"} {

# Get info about a server client connection:
# name - name of client we want to query
# f - field name from "CLIENT LIST" we want to get
proc client_field {name f} {
    set clients [split [string trim [r client list]] "\r\n"]
    set c [lsearch -inline $clients *name=$name*]
    if {![regexp $f=(\[a-zA-Z0-9-\]+) $c - res]} {
        error "no client named $name found with field $f"
    }
    return $res
}

proc client_exists {name} {
    if {[catch { client_field $name tot-mem } e]} {
        return false
    }
    return true
}

# Block-wait until the named client's query buffer reaches exactly
# the given size. The fill is monotonic and settles at exactly this
# value, so a generous budget cannot hide a stall or a wrong value;
# it only tolerates slow CLIENT LIST polling on loaded CI runners.
proc wait_for_qbuf_size {name size} {
    wait_for_condition 500 100 {
        [client_field $name qbuf] == $size
    } else {
        fail "Failed to fill qbuf for $name"
    }
}

proc gen_client {} {
    set rr [valkey_client]
    set name "tst_[randstring 4 4 simplealpha]"
    $rr client setname $name
    assert {[client_exists $name]}
    return [list $rr $name]
}

# Sum a value across all server client connections:
# f - the field name from "CLIENT LIST" we want to sum
proc clients_sum {f} {
    set sum 0
    set clients [split [string trim [r client list]] "\r\n"]
    foreach c $clients {
        if {![regexp $f=(\[a-zA-Z0-9-\]+) $c - res]} {
            error "field $f not found in $c"
        }
        incr sum $res
    }
    return $sum
}

proc mb {v} {
    return [expr $v * 1024 * 1024]
}

proc kb {v} {
    return [expr $v * 1024]
}

start_server {} {
    set maxmemory_clients 3000000
    r config set maxmemory-clients $maxmemory_clients
    # Disable copy avoidance because it affects memory usage
    r config set min-io-threads-avoid-copy-reply 0
    r config set min-string-size-avoid-copy-reply 0
    r config set min-string-size-avoid-copy-reply-threaded 0

    test "client evicted due to large argv" {
        r flushdb
        lassign [gen_client] rr cname
        # Attempt a large multi-bulk command under eviction limit
        $rr mset k v k2 [string repeat v 1000000]
        assert_equal [$rr get k] v
        # Attempt another command, now causing client eviction
        catch { $rr mset k v k2 [string repeat v $maxmemory_clients] } e
        assert {![client_exists $cname]}
        $rr close
    }

    test "client evicted due to large query buf" {
        r flushdb
        lassign [gen_client] rr cname
        # Attempt to fill the query buff without completing the argument above the limit, causing client eviction
        catch {
            $rr write [join [list "*1\r\n\$$maxmemory_clients\r\n" [string repeat v $maxmemory_clients]] ""]
            $rr flush
            $rr read
        } e
        assert {![client_exists $cname]}
        $rr close
    }

    test "client evicted due to percentage of maxmemory" {
        set maxmemory [mb 6]
        r config set maxmemory $maxmemory
        # Set client eviction threshold to 7% of maxmemory
        set maxmemory_clients_p 7
        r config set maxmemory-clients $maxmemory_clients_p%
        r flushdb

        set maxmemory_clients_actual [expr $maxmemory * $maxmemory_clients_p / 100]

        lassign [gen_client] rr cname
        # Attempt to fill the query buff with only half the percentage threshold verify we're not disconnected
        set n [expr $maxmemory_clients_actual / 2]
        # send incomplete command (n - 1) to make sure we don't use the shared qb
        $rr write [join [list "*1\r\n\$$n\r\n" [string repeat v [expr {$n - 1}]]] ""]
        $rr flush
        # Wait for the client to start using a private query buffer. 
        wait_for_condition 10 10 {
            [client_field $cname qbuf] > 0
        } else {
            fail "client should start using a private query buffer"
        }
        set tot_mem [client_field $cname tot-mem]
        assert {$tot_mem >= $n && $tot_mem < $maxmemory_clients_actual}

        # Attempt to fill the query buff with the percentage threshold of maxmemory and verify we're evicted
        $rr close
        lassign [gen_client] rr cname
        # send incomplete command (maxmemory_clients_actual - 1) to make sure we don't use the shared qb
        catch {
            $rr write [join [list "*1\r\n\$$maxmemory_clients_actual\r\n" [string repeat v [expr {$maxmemory_clients_actual - 1}]]] ""]
            $rr flush
            # Wait for the client to start using a private query buffer. 
            wait_for_condition 10 10 {
                [client_field $cname qbuf] > 0
            } else {
                fail "client should start using a private query buffer"
            }
        } e
        assert {![client_exists $cname]}
        $rr close

        # Restore settings
        r config set maxmemory 0
        r config set maxmemory-clients $maxmemory_clients
    }

    test "client evicted due to large multi buf" {
        r flushdb
        lassign [gen_client] rr cname

        # Attempt a multi-exec where sum of commands is less than maxmemory_clients
        $rr multi
        $rr set k [string repeat v [expr $maxmemory_clients / 4]]
        $rr set k [string repeat v [expr $maxmemory_clients / 4]]
        assert_equal [$rr exec] {OK OK}

        # Attempt a multi-exec where sum of commands is more than maxmemory_clients, causing client eviction
        $rr multi
        catch {
            for {set j 0} {$j < 5} {incr j} {
                $rr set k [string repeat v [expr $maxmemory_clients / 4]]
            }
        } e
        assert {![client_exists $cname]}
        $rr close
    }

    test "client evicted due to watched key list" {
        r flushdb
        set rr [valkey_client]

        # Since watched key list is a small overhead this test uses a minimal maxmemory-clients config
        set temp_maxmemory_clients 200000
        r config set maxmemory-clients $temp_maxmemory_clients

        # Append watched keys until list maxes out maxmemory clients and causes client eviction
        catch {
            for {set j 0} {$j < $temp_maxmemory_clients} {incr j} {
                $rr watch $j
            }
        } e
        assert_match {I/O error reading reply} $e
        $rr close

        # Restore config for next tests
        r config set maxmemory-clients $maxmemory_clients
    }

    test "client evicted due to pubsub subscriptions" {
        r flushdb

        # Since pubsub subscriptions cause a small overhead this test uses a minimal maxmemory-clients config
        set temp_maxmemory_clients 200000
        r config set maxmemory-clients $temp_maxmemory_clients

        # Test eviction due to pubsub patterns
        set rr [valkey_client]
        # Add patterns until list maxes out maxmemory clients and causes client eviction
        catch {
            for {set j 0} {$j < $temp_maxmemory_clients} {incr j} {
                $rr psubscribe $j
            }
        } e
        assert_match {I/O error reading reply} $e
        $rr close

        # Test eviction due to pubsub channels
        set rr [valkey_client]
        # Subscribe to global channels until list maxes out maxmemory clients and causes client eviction
        catch {
            for {set j 0} {$j < $temp_maxmemory_clients} {incr j} {
                $rr subscribe $j
            }
        } e
        assert_match {I/O error reading reply} $e
        $rr close

        # Test eviction due to sharded pubsub channels
        set rr [valkey_client]
        # Subscribe to sharded pubsub channels until list maxes out maxmemory clients and causes client eviction
        catch {
            for {set j 0} {$j < $temp_maxmemory_clients} {incr j} {
                $rr ssubscribe $j
            }
        } e
        assert_match {I/O error reading reply} $e
        $rr close

        # Restore config for next tests
        r config set maxmemory-clients $maxmemory_clients
    }

    test "client evicted due to tracking redirection" {
        r flushdb
        set rr [valkey_client]
        set redirected_c [valkey_client]
        $redirected_c client setname redirected_client
        set redir_id [$redirected_c client id]
        $redirected_c SUBSCRIBE __redis__:invalidate
        $rr client tracking on redirect $redir_id bcast
        # Use a big key name to fill the redirected tracking client's buffer quickly
        set key_length [expr 1024*200]
        set long_key [string repeat k $key_length]
        # Use a script so we won't need to pass the long key name when dirtying it in the loop
        set script_sha [$rr script load "redis.call('incr', '$long_key')"]

        # Pause serverCron so it won't update memory usage since we're testing the update logic when
        # writing tracking redirection output
        r debug pause-cron 1

        # Read and write to same (long) key until redirected_client's buffers cause it to be evicted
        catch {
            while true {
                set mem [client_field redirected_client tot-mem]
                assert {$mem < $maxmemory_clients}
                $rr evalsha $script_sha 0
            }
        } e
        assert_match {no client named redirected_client found*} $e

        r debug pause-cron 0
        $rr close
        $redirected_c close
    } {0} {needs:debug}

    test "client evicted due to client tracking prefixes" {
        r flushdb
        set rr [valkey_client]
        test_defer { $rr close }
        # RESP3 so the client can still run CLIENT TRACKING after subscribing below
        $rr hello 3

        # The tracking prefixes list is only charged ~12 bytes per rax node , and registering a prefix scans
        # all existing ones, so the cost grows quadratically with the number of prefixes. Since maxmemory-clients
        # can't go below 128kb (see getClientEvictionLimit), pad the client  with pubsub channel names to get close
        # to the limit, so only a couple thousand prefixes are needed to trigger eviction.
        set temp_maxmemory_clients [kb 128]
        test_config_set r maxmemory-clients $temp_maxmemory_clients
        # The headroom must absorb the reply buffers being resized by clientsCron while we pad.
        set headroom [kb 20]
        set c 0
        while {[set gap [expr {$temp_maxmemory_clients - $headroom - [clients_sum tot-mem]}]] > 0} {
            $rr subscribe [string repeat x [expr {min($gap, [kb 8])}]][incr c]
        }

        # Append tracking prefixes until list maxes out maxmemory clients and causes client eviction.
        # Send many prefixes per command to reduce the number of round trips.
        set prefixes_per_cmd 100
        set n 0
        catch {
            for {set j 0} {$j < 100} {incr j} {
                set cmd [list client tracking on bcast]
                for {set k 0} {$k < $prefixes_per_cmd} {incr k} {
                    lappend cmd prefix [format %010d $n]
                    incr n
                }
                $rr {*}$cmd
            }
        } e
        assert_match {I/O error reading reply} $e
        # Eviction must have been driven by the prefix list, not by the padding
        assert {$j > 0}
    }

    test "client evicted due to output buf" {
        r flushdb
        r setrange k 200000 v
        set rr [valkey_deferring_client]
        $rr client setname test_client
        $rr flush
        assert {[$rr read] == "OK"}
        # Attempt a large response under eviction limit
        $rr get k
        $rr flush
        assert {[string length [$rr read]] == 200001}
        set mem [client_field test_client tot-mem]
        assert {$mem < $maxmemory_clients}

        # Fill output buff in loop without reading it and make sure
        # we're eventually disconnected, but before reaching maxmemory_clients
        while true {
            if { [catch {
                set mem [client_field test_client tot-mem]
                assert {$mem < $maxmemory_clients}
                $rr get k
                $rr flush
               } e]} {
                assert {![client_exists test_client]}
                break
            }
        }
        $rr close
    }

    foreach {no_evict} {on off} {
        test "client no-evict $no_evict" {
            r flushdb
            r client setname control
            r client no-evict on ;# Avoid evicting the main connection
            lassign [gen_client] rr cname
            $rr client no-evict $no_evict

            # Overflow maxmemory-clients
            set qbsize [expr {$maxmemory_clients + 1}]
            if {[catch {
                $rr write [join [list "*1\r\n\$$qbsize\r\n" [string repeat v $qbsize]] ""]
                $rr flush
                wait_for_qbuf_size $cname $qbsize
            } e] && $no_evict == off} {
                assert {![client_exists $cname]}
            } elseif {$no_evict == on} {
                assert {[client_field $cname tot-mem] > $maxmemory_clients}
            }
            $rr close
        }
    }
}

start_server {} {
    set server_pid [s process_id]
    set maxmemory_clients [mb 10]
    set obuf_limit [mb 3]
    r config set maxmemory-clients $maxmemory_clients
    r config set client-output-buffer-limit "normal $obuf_limit 0 0"
    # Disable copy avoidance
    r config set min-io-threads-avoid-copy-reply 0
    r config set min-string-size-avoid-copy-reply 0
    r config set min-string-size-avoid-copy-reply-threaded 0

    test "avoid client eviction when client is freed by output buffer limit" {
        r flushdb
        set obuf_size [expr {$obuf_limit + [mb 1]}]
        r setrange k $obuf_size v
        set rr1 [valkey_client]
        $rr1 client setname "qbuf-client"
        set rr2 [valkey_deferring_client]
        $rr2 client setname "obuf-client1"
        assert_equal [$rr2 read] OK
        set rr3 [valkey_deferring_client]
        $rr3 client setname "obuf-client2"
        assert_equal [$rr3 read] OK

        # Occupy client's query buff with less than output buffer limit left to exceed maxmemory-clients
        set qbsize [expr {$maxmemory_clients - $obuf_size}]
        $rr1 write [join [list "*1\r\n\$$qbsize\r\n" [string repeat v $qbsize]] ""]
        $rr1 flush
        # Wait for qbuf to be as expected.
        wait_for_qbuf_size qbuf-client $qbsize

        # Make the other two obuf-clients pass obuf limit and also pass maxmemory-clients
        # We use two obuf-clients to make sure that even if client eviction is attempted
        # between two command processing (with no sleep) we don't perform any client eviction
        # because the obuf limit is enforced with precedence.
        pause_process $server_pid
        $rr2 get k
        $rr2 flush
        $rr3 get k
        $rr3 flush
        resume_process $server_pid
        r ping ;# make sure a full event loop cycle is processed before issuing CLIENT LIST

        # Validate obuf-clients were disconnected (because of obuf limit)
        catch {client_field obuf-client1 name} e
        assert_match {no client named obuf-client1 found*} $e
        catch {client_field obuf-client2 name} e
        assert_match {no client named obuf-client2 found*} $e

        # Validate qbuf-client is still connected and wasn't evicted
        assert_equal [client_field qbuf-client name] {qbuf-client}

        $rr1 close
        $rr2 close
        $rr3 close
    }
}

start_server {} {
    # Disable copy avoidance
    r config set min-io-threads-avoid-copy-reply 0
    r config set min-string-size-avoid-copy-reply 0
    r config set min-string-size-avoid-copy-reply-threaded 0

    test "decrease maxmemory-clients causes client eviction" {
        set maxmemory_clients [mb 4]
        set client_count 10
        set qbsize [expr ($maxmemory_clients - [mb 1]) / $client_count]
        r config set maxmemory-clients $maxmemory_clients

        # Make multiple clients consume together roughly 1mb less than maxmemory_clients
        set rrs {}
        for {set j 0} {$j < $client_count} {incr j} {
            set rr [valkey_client]
            lappend rrs $rr
            $rr client setname client$j
            $rr write [join [list "*2\r\n\$$qbsize\r\n" [string repeat v $qbsize]] ""]
            $rr flush
            wait_for_condition 200 10 {
                [client_field client$j qbuf] >= $qbsize
            } else {
                fail "Failed to fill qbuf for test"
            }
        }

        # Make sure all clients are still connected
        set connected_clients [llength [lsearch -all [split [string trim [r client list]] "\r\n"] *name=client*]]
        assert {$connected_clients == $client_count}

        # Decrease maxmemory_clients and expect client eviction
        r config set maxmemory-clients [expr $maxmemory_clients / 2]
        wait_for_condition 50 10 {
            [llength [lsearch -all [split [string trim [r client list]] "\r\n"] *name=client*]] < $client_count
        } else {
            fail "Failed to evict clients"
        }
        set connected_clients [llength [lsearch -all [split [string trim [r client list]] "\r\n"] *name=client*]]
        assert {$connected_clients > 0 && $connected_clients < $client_count}

        foreach rr $rrs {$rr close}
    }
}

start_server {} {
    # Disable copy avoidance
    r config set min-io-threads-avoid-copy-reply 0
    r config set min-string-size-avoid-copy-reply 0
    r config set min-string-size-avoid-copy-reply-threaded 0

    test "evict clients only until below limit" {
        set client_count 10
        set client_mem [mb 1]
        r debug replybuffer resizing 0
        r config set maxmemory-clients 0
        r client setname control
        r client no-evict on


        # Make multiple clients consume together roughly 1mb less than maxmemory_clients
        set total_client_mem 0
        set max_client_mem 0
        set rrs {}
        for {set j 0} {$j < $client_count} {incr j} {
            set rr [valkey_client]
            lappend rrs $rr
            $rr client setname client$j
            $rr write [join [list "*2\r\n\$$client_mem\r\n" [string repeat v $client_mem]] ""]
            $rr flush
            wait_for_condition 200 10 {
                [client_field client$j tot-mem] >= $client_mem
            } else {
                fail "Failed to fill qbuf for test"
            }
            # In theory all these clients should use the same amount of memory (~1mb). But in practice
            # some allocators (libc) can return different allocation sizes for the same malloc argument causing
            # some clients to use slightly more memory than others. We find the largest client and make sure
            # all clients are roughly the same size (+-1%). Then we can safely set the client eviction limit and
            # expect consistent results in the test.
            set cmem [client_field client$j tot-mem]
            if {$max_client_mem > 0} {
                set size_ratio [expr $max_client_mem.0/$cmem.0]
                assert_range $size_ratio 0.99 1.01
            }
            if {$cmem > $max_client_mem} {
                set max_client_mem $cmem
            }
        }

        # Make sure all clients are still connected
        set connected_clients [llength [lsearch -all [split [string trim [r client list]] "\r\n"] *name=client*]]
        assert {$connected_clients == $client_count}

        # Set maxmemory-clients to accommodate half our clients (taking into account the control client)
        set maxmemory_clients [expr ($max_client_mem * $client_count) / 2 + [client_field control tot-mem]]
        r config set maxmemory-clients $maxmemory_clients

        # Make sure total used memory is below maxmemory_clients
        set total_client_mem [clients_sum tot-mem]
        assert {$total_client_mem <= $maxmemory_clients}

        # Make sure we have only half of our clients now
        set connected_clients [llength [lsearch -all [split [string trim [r client list]] "\r\n"] *name=client*]]
        assert {$connected_clients == [expr $client_count / 2]}

        # Restore the reply buffer resize to default
        r debug replybuffer resizing 1

        foreach rr $rrs {$rr close}
    } {} {needs:debug tls:skip}
}

start_server {} {
    # Disable copy avoidance
    r config set min-io-threads-avoid-copy-reply 0
    r config set min-string-size-avoid-copy-reply 0
    r config set min-string-size-avoid-copy-reply-threaded 0

    test "evict clients in right order (large to small)" {
        # Note that each size step needs to be at least x2 larger than previous step
        # because of how the client-eviction size bucketing works
        set sizes [list [kb 128] [mb 1] [mb 3]]
        set clients_per_size 3
        r client setname control
        r client no-evict on
        r config set maxmemory-clients 0
        r debug replybuffer resizing 0

        # Run over all sizes and create some clients using up that size
        set total_client_mem 0
        set rrs {}
        for {set i 0} {$i < [llength $sizes]} {incr i} {
            set size [lindex $sizes $i]

            for {set j 0} {$j < $clients_per_size} {incr j} {
                set rr [valkey_client]
                lappend rrs $rr
                $rr client setname client-$i
                $rr write [join [list "*2\r\n\$$size\r\n" [string repeat v $size]] ""]
                $rr flush
            }
            set client_mem [client_field client-$i tot-mem]

            # Update our size list based on actual used up size (this is usually
            # slightly more than expected because of allocator bins
            assert {$client_mem >= $size}
            set sizes [lreplace $sizes $i $i $client_mem]

            # Account total client memory usage
            incr total_mem [expr $clients_per_size * $client_mem]
        }

        # Make sure all clients are connected
        set clients [split [string trim [r client list]] "\r\n"]
        for {set i 0} {$i < [llength $sizes]} {incr i} {
            assert_equal [llength [lsearch -all $clients "*name=client-$i *"]] $clients_per_size
        }

        # For each size reduce maxmemory-clients so relevant clients should be evicted
        # do this from largest to smallest
        foreach size [lreverse $sizes] {
            set control_mem [client_field control tot-mem]
            set total_mem [expr $total_mem - $clients_per_size * $size]
            # Set the limit half a client above the memory of the clients that
            # should remain. The server then evicts all clients of this size
            # and no others, even if the memory it has recorded for the control
            # client is not exactly what we just read. For a no-evict client
            # the server only updates that value in cron, where it can include
            # a reply that is still queued.
            r config set maxmemory-clients [expr $total_mem + $control_mem + $size / 2]
            set clients [split [string trim [r client list]] "\r\n"]
            # Verify only relevant clients were evicted
            for {set i 0} {$i < [llength $sizes]} {incr i} {
                set verify_size [lindex $sizes $i]
                set count [llength [lsearch -all $clients "*name=client-$i *"]]
                if {$verify_size < $size} {
                    assert_equal $count $clients_per_size
                } else {
                    assert_equal $count 0
                }
            }
        }

        # Restore the reply buffer resize to default
        r debug replybuffer resizing 1

        foreach rr $rrs {$rr close}
    } {} {needs:debug tls:skip}
}

start_server {} {
    # Disable copy avoidance
    r config set min-io-threads-avoid-copy-reply 0
    r config set min-string-size-avoid-copy-reply 0
    r config set min-string-size-avoid-copy-reply-threaded 0

    foreach type {"client no-evict" "maxmemory-clients disabled"} {
        r flushall
        r client no-evict on
        r config set maxmemory-clients 0

        test "client total memory grows during $type" {
            r setrange k [mb 1] v
            set rr [valkey_client]
            $rr client setname test_client
            if {$type eq "client no-evict"} {
                $rr client no-evict on
                r config set maxmemory-clients 1
            }
            $rr deferred 1

            # Fill output buffer in loop without reading it and make sure
            # the tot-mem of client has increased (OS buffers didn't swallow it)
            # and eviction not occurring.
            while {true} {
                $rr get k
                $rr flush
                after 10
                if {[client_field test_client tot-mem] > [mb 10]} {
                    break
                }
            }

            # Trigger the client eviction, by flipping the no-evict flag to off
            if {$type eq "client no-evict"} {
                $rr client no-evict off
            } else {
                r config set maxmemory-clients 1
            }

            # wait for the client to be disconnected
            wait_for_condition 5000 50 {
                ![client_exists test_client]
            } else {
                puts [r client list]
                fail "client was not disconnected"
            }
            $rr close
        }
    }
}

# Regression: BLPOP reexec → evictClients() freeing a same-key successor
# must not UAF the ready-key waiter list (same class as #4198, no module).
start_server {} {
    test {BLPOP + maxmemory-clients: successor eviction during ready-key reexec} {
        r flushdb
        r client no-evict on
        r config set maxmemory-clients 100mb
        r config set client-output-buffer-limit "normal 0 0 0"
        # Disable copy avoidance so unread replies stay in client output buffers
        r config set min-io-threads-avoid-copy-reply 0
        r config set min-string-size-avoid-copy-reply 0
        r config set min-string-size-avoid-copy-reply-threaded 0

        r setrange fat 300000 x

        # First waiter (served first). Must not be the eviction victim.
        set rdA [valkey_deferring_client]
        $rdA client no-evict on
        $rdA flush
        assert_equal OK [$rdA read]
        $rdA client setname blpop_a
        $rdA flush
        assert_equal OK [$rdA read]
        $rdA blpop mylist 0
        $rdA flush

        # Second waiter: inflate server-side output buffer, then block as successor.
        set rdB [valkey_deferring_client]
        $rdB client setname blpop_b
        $rdB flush
        assert_equal OK [$rdB read]
        while {[client_field blpop_b tot-mem] < 2000000} {
            set expected_commands [expr {[client_field blpop_b tot-cmds] + 1}]
            $rdB get fat
            $rdB flush
            # CLIENT LIST runs on another connection and can observe B before its
            # queued GETs execute. Wait for each GET so setup cannot overshoot the
            # 100MB limit and evict B before the intended 128KiB trigger.
            # Keep replies unread to retain the output-buffer pressure.
            wait_for_condition 100 10 {
                [client_field blpop_b tot-cmds] >= $expected_commands
            } else {
                fail "GET was not processed while preparing the blocked successor"
            }
        }
        # Leave GET replies unread so tot-mem stays large while blocked.
        $rdB blpop mylist 0
        $rdB flush

        wait_for_blocked_clients_count 2
        assert {[client_field blpop_b tot-mem] >= 2000000}

        # 128KiB is the server's minimum client-eviction limit.
        set low_limit [expr {128 * 1024}]
        r multi
        r config set maxmemory-clients $low_limit
        r lpush mylist v1
        assert_equal {OK 1} [r exec]

        # Surviving here (especially under ASan) means the ready-key iterator
        # did not UAF when the successor was freed mid-iteration.
        assert_equal PONG [r ping]
        assert_equal {mylist v1} [$rdA read]
        assert {![client_exists blpop_b]}

        catch {$rdA close}
        catch {$rdB close}
    }
}

# A blocked client served after another client's command made its key ready is re-executed under
# server.current_client = <blocked client>, and processCommand() evicts clients first. The client that
# made the key ready is still executing then, and must not be freed: it is not server.current_client,
# so freeClient() would free it right away and the outer command would go on to use it.
start_server {} {
    test {BLMPOP + maxmemory-clients: eviction during ready-key reexec does not free the executing client} {
        r flushdb
        r client no-evict on
        r config set maxmemory-clients 100mb
        r config set client-output-buffer-limit "normal 0 0 0"
        # Disable copy avoidance so unread replies stay in client output buffers
        r config set min-io-threads-avoid-copy-reply 0
        r config set min-string-size-avoid-copy-reply 0
        r config set min-string-size-avoid-copy-reply-threaded 0

        r setrange fat 300000 x
        # Many small elements: a BLMPOP of half of them is a ~2MB reply that is copied into the
        # output buffer of the client that gets it.
        set count 20000
        # Load from a short-lived client: r is no-evict, so its memory is only refreshed by
        # clientsCron, and a stale charge for this ~4MB command could drop after the total is sampled.
        set loader [valkey_client]
        $loader rpush src {*}[lrepeat [expr {$count * 2}] [string repeat e 100]]
        $loader close
        wait_for_condition 50 100 {
            [s connected_clients] == 1
        } else {
            fail "loader client did not disconnect"
        }

        # Two blocked clients on the same key. The first one served adds its reply to the clients'
        # memory, the second one is the one whose command evicts.
        set rdA [valkey_deferring_client]
        set rdB [valkey_deferring_client]
        foreach {name rd} [list waiter_a $rdA waiter_b $rdB] {
            $rd client setname $name
            $rd flush
            assert_equal OK [$rd read]
            $rd blmpop 0 1 mylist left count $count
            $rd flush
        }
        wait_for_blocked_clients_count 2

        # The largest client, holding GET replies it does not read. Its commands are what ready the key.
        set rdX [valkey_deferring_client]
        $rdX client setname executing
        $rdX flush
        assert_equal OK [$rdX read]
        set gets 0
        while {[client_field executing tot-mem] < [mb 3]} {
            $rdX get fat
            $rdX flush
            incr gets
            wait_for_condition 100 10 {
                [client_field executing tot-cmds] >= $gets + 1
            } else {
                fail "executing client did not run its GET"
            }
        }

        # The first served reply (~2.17MB) pushes the total over the limit while the executing client is
        # still mid-command. The margin must stay below one reply to keep covering that path, and above
        # both replies minus the executing client's memory so waiter_a is not evicted too.
        set total [s mem_clients_normal]
        r config set maxmemory-clients [expr {$total + [mb 1] + [kb 512]}]
        set evicted [s evicted_clients]

        $rdX rename src mylist
        $rdX flush

        # Evicting the executing client here would free it under its own command: the server
        # crashes, or reports a use after free under ASan. Once the command is done it is an
        # ordinary eviction candidate, so the client itself may be evicted shortly after.
        wait_for_condition 100 10 {
            [s evicted_clients] > $evicted
        } else {
            fail "no client was evicted"
        }
        assert_equal PONG [r ping]
        assert_equal 0 [r exists src]
        foreach rd [list $rdA $rdB] {
            set reply [$rd read]
            assert_equal mylist [lindex $reply 0]
            assert_equal $count [llength [lindex $reply 1]]
        }
        wait_for_condition 100 10 {
            ![client_exists executing]
        } else {
            fail "executing client was not evicted"
        }

        catch {$rdA close}
        catch {$rdB close}
        catch {$rdX close}
    }
}

start_server {} {
    # Disable copy avoidance
    r config set min-io-threads-avoid-copy-reply 0
    r config set min-string-size-avoid-copy-reply 0
    r config set min-string-size-avoid-copy-reply-threaded 0

    test "a client pending an async free doesn't cause over-eviction of other clients" {
        r debug replybuffer resizing 0
        r client setname control
        r client no-evict on
        r config set maxmemory-clients 0

        # A large client we'll protect (simulating a deferred/async close), plus two
        # small clients that must survive once the protected client's memory is accounted for.
        set big_size [mb 2]
        set small_size [kb 100]

        set rr_big [valkey_client]
        $rr_big client setname big_client
        $rr_big write [join [list "*2\r\n\$$big_size\r\n" [string repeat v $big_size]] ""]
        $rr_big flush
        wait_for_condition 200 10 {
            [client_field big_client tot-mem] >= $big_size
        } else {
            fail "Failed to fill qbuf for big_client"
        }

        set small_rrs {}
        for {set j 0} {$j < 2} {incr j} {
            set rr [valkey_client]
            lappend small_rrs $rr
            $rr client setname small_client$j
            $rr write [join [list "*2\r\n\$$small_size\r\n" [string repeat v $small_size]] ""]
            $rr flush
            wait_for_condition 200 10 {
                [client_field small_client$j tot-mem] >= $small_size
            } else {
                fail "Failed to fill qbuf for small_client$j"
            }
        }

        set big_mem [client_field big_client tot-mem]
        set small0_mem [client_field small_client0 tot-mem]
        set small1_mem [client_field small_client1 tot-mem]
        set control_mem [client_field control tot-mem]

        # Protect big_client so freeClient() can only defer to an async close.
        # Fetch its id via CLIENT LIST (rr_big's own connection is mid-parse, see above).
        set big_id [client_field big_client id]
        r debug protect-client $big_id

        # Set the limit so freeing just the big client's memory suffices; the
        # small clients must not need to be touched.
        set limit [expr {$control_mem + $small0_mem + $small1_mem + $small_size / 2}]
        r config set maxmemory-clients $limit

        # The big client should be marked for (async) close: flags contains 'A'.
        wait_for_condition 50 100 {
            [string match {*A*} [client_field big_client flags]]
        } else {
            fail "protected big client was not scheduled for close"
        }

        # Still present (only unlinked once actually freed), and the small clients
        # must not have been evicted to compensate.
        assert {[client_exists big_client]}
        assert {[client_exists small_client0]}
        assert {[client_exists small_client1]}

        r debug replybuffer resizing 1
        catch {$rr_big close}
        foreach rr $small_rrs {$rr close}
    } {} {needs:debug tls:skip}
}

# The caller of a yielding script is protected, so this was never a use after free: before the
# processing_command skip, eviction marked it close_asap mid-script and its reply was dropped.
# Now it is left alone until the script returns and evicted afterwards.
start_server {} {
    test {Yielding EVAL caller is not evicted mid-script by another client's command} {
        r flushdb
        r client no-evict on
        r config set maxmemory-clients 100mb
        r config set client-output-buffer-limit "normal 0 0 0"
        r config set busy-reply-threshold 10
        r config set min-io-threads-avoid-copy-reply 0
        r config set min-string-size-avoid-copy-reply 0
        r config set min-string-size-avoid-copy-reply-threaded 0
        r setrange fat 1000000 x

        # The largest client: holds ~30MB of unread GET replies, then runs a long script. It must stay
        # larger than the pusher below, so it is always the first eviction candidate.
        set rdX [valkey_deferring_client]
        $rdX client setname executing
        $rdX flush
        assert_equal OK [$rdX read]
        set gets 0
        while {[client_field executing tot-mem] < [mb 30]} {
            $rdX get fat
            $rdX flush
            incr gets
            wait_for_condition 100 10 {
                [client_field executing tot-cmds] >= $gets + 1
            } else {
                fail "executing client did not run its GET"
            }
        }

        set rdW [valkey_deferring_client]
        $rdW client setname pusher
        $rdW flush
        assert_equal OK [$rdW read]

        set total [s mem_clients_normal]
        r config set maxmemory-clients [expr {$total + [mb 1]}]
        set evicted [s evicted_clients]

        # The script yields past busy-reply-threshold, records evicted_clients at its end, and returns.
        # It keeps yielding until the pusher's replies have pushed the total 1MB past the limit, so
        # the post-script eviction does not depend on how many replies the server got through in a
        # fixed time. INFO is checked only every 10ms, so the loop stays cheap and the server still
        # reads the pusher's socket often (the Lua hook is the only yield point). A 3 second cap
        # keeps a stuck pusher from hanging the test.
        $rdX eval {
            local limit = tonumber(ARGV[1])
            local t0 = redis.call('TIME')
            local start = t0[1] * 1000000 + t0[2]
            local last = start
            while true do
                -- Pure Lua work between redis.call()s, so the 100000-instruction hook fires often.
                for _ = 1, 1000 do end
                local t = redis.call('TIME')
                local now = t[1] * 1000000 + t[2]
                if now - start > 3000000 then break end
                if now - last > 10000 then
                    last = now
                    local mem = string.match(redis.call('INFO', 'memory'), 'mem_clients_normal:(%d+)')
                    if tonumber(mem) > limit then break end
                end
            end
            local info = redis.call('INFO', 'stats')
            redis.call('SET', 'evicted_during_script', string.match(info, 'evicted_clients:(%d+)'))
            return 'done'
        } 0 [expr {$total + [mb 2]}]
        $rdX flush
        wait_for_condition 100 10 {
            [catch {r ping} e] && [string match {BUSY*} $e]
        } else {
            fail "script did not start"
        }

        # While the script yields, the pusher's unread -BUSY replies push the total over the limit.
        # Its commands run evictClients() with the executing client counted as pending, so the
        # pusher is not evicted, and the script ends once the pusher's memory is over the limit.
        # The kernel socket buffers may absorb some replies, which is why the script waits on the
        # memory condition rather than on time.
        $rdW write [string repeat "PING\r\n" 200000]
        $rdW flush

        wait_for_condition 100 50 {
            ![catch {r exists evicted_during_script} e] && $e
        } else {
            fail "script did not finish"
        }
        # The pusher's commands must have run while the script was still running.
        catch {$rdW read} e
        assert_match {BUSY*} $e
        assert_equal $evicted [r get evicted_during_script]
        wait_for_condition 100 10 {
            ![client_exists executing]
        } else {
            fail "executing client was not evicted after its script (limit [r config get maxmemory-clients], mem_clients_normal [s mem_clients_normal], evicted_clients [s evicted_clients])"
        }
        catch {$rdX close}
        catch {$rdW close}
    }
}

} ;# tags
