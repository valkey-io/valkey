proc test_memory_efficiency {range} {
    r flushall
    set rd [valkey_deferring_client]
    $rd client reply off
    $rd flush
    set base_mem [s used_memory]
    set written 0
    for {set j 0} {$j < 10000} {incr j} {
        set key key:$j
        set val [string repeat A [expr {int(rand()*$range)}]]
        $rd set $key $val
        incr written [string length $key]
        incr written [string length $val]
        incr written 2 ;# A separator is the minimum to store key-value data.
    }
    $rd client reply on
    $rd flush
    $rd read ;# read the +OK from CLIENT REPLY ON

    set current_mem [s used_memory]
    set used [expr {$current_mem-$base_mem}]
    set efficiency [expr {double($written)/$used}]
    return $efficiency
}

start_server {tags {"memefficiency external:skip"}} {
    foreach {size_range expected_min_efficiency} {
        32    0.15
        64    0.25
        128   0.35
        1024  0.75
        16384 0.82
    } {
        test "Memory efficiency with values in range $size_range" {
            set efficiency [test_memory_efficiency $size_range]
            assert {$efficiency >= $expected_min_efficiency}
        }
    }
}


run_solo {defrag} {
    # make logging a bit more readable
    proc to_mb {bytes} {
        return [format "%6.2f MB" [expr $bytes / 1024.0 / 1024.0]]
    }

    # Utility function used to create a sequence where each key has an increasing
    # number of fields/values.  For each key, the number for fields/values will
    # increase by 2x.  Key 0 will have 2 values, key 1 will have 4, key 2 will
    # have 8, etc.  Pass in the previous key/field pair to get the next.
    # The sequence is: (0,0), (0,1), (1,0), (1,1), (1,2), (1,3), (2,0)...
    # The optional 'incby' parameter allows incrementing by 2 across the sequence.
    proc next_exp_kf {key field {incby 1}} {
        assert {$incby == 1 || $incby == 2}
        incr field $incby
        if {$field == 2 ** ($key+1)} {
            incr key
            set field 0
        }
        return [list $key $field]
    }

    # Make a deferring client with CLIENT REPLY OFF sync with the server by
    # temporarily setting CLIENT REPLY ON and waiting for the reply, then
    # switching back to CLIENT REPLY OFF.
    proc client_reply_off_wait_for_server {rd} {
        $rd client reply on
        assert_equal OK [$rd read]
        $rd client reply off
    }

    # Logs defragging state if ::verbose is true
    proc log_frag {title} {
        # Note, this delay is outside of the "if" so that behavior is the same, with and
        #  without verbose logging.  Also, this allows for assertions to follow without
        #  adding additional delay statements
        after 120  ;# serverCron only updates the info once in 100ms
        if {$::verbose} {
            puts "Frag info: $title"
            puts "    used: [to_mb [s allocator_allocated]]"
            puts "    frag: [to_mb [s allocator_frag_bytes]]"
            puts "    frag ratio: [s allocator_frag_ratio]"
            puts "    hits: [s active_defrag_hits]"
            puts "    misses: [s active_defrag_misses]"
        }
    }

    # Start defrag and wait for it to stop
    # The optional code block is executed after defrag has started
    proc perform_defrag {{code_block {}}} {
        r config set latency-monitor-threshold 5
        r latency reset

        set old_defrag_time [s total_active_defrag_time]
        r config set activedefrag yes

        # Wait for defrag to start
        wait_for_condition 10 50 {
            [s total_active_defrag_time] ne $old_defrag_time
        } else {
            log_frag "defrag not started"
            puts [r info memory]
            puts [r info stats]
            puts [r memory malloc-stats]
            fail "defrag not started."
        }

        # Execute the passed in code block
        uplevel 1 $code_block

        # Wait for the active defrag to stop working.
        wait_for_condition 150 200 {
            [s active_defrag_running] eq 0
        } else {
            log_frag "defrag didn't stop"
            puts [r info memory]
            puts [r memory malloc-stats]
            fail "defrag didn't stop."
        } debug {
            log_frag "defragging..."
        }

        r config set activedefrag no
        after 120 ;# ensure memory stats are current when function exits
    }

    # Checks for any significant latency events
    proc validate_latency {limit_ms} {
        if {!$::no_latency} {
            set max_latency 0
            foreach event [r latency latest] {
                lassign $event eventname time latency max
                if {$eventname == "active-defrag-cycle" || $eventname == "while-blocked-cron"} {
                    set max_latency $max
                }
            }
            if {$::verbose} {
                puts "Validating max latency ($max_latency) is LT $limit_ms"
                if {$max_latency > 0} {
                    puts [r latency latest]
                    puts [r latency history active-defrag-cycle]
                    puts [r latency history while-blocked-cron]
                }
            }
            assert {$max_latency <= $limit_ms}
        }
    }

    # Validate expected fragmentation ratio
    # op = "<" (less than) or ">" (greater than)
    proc validate_frag_ratio {op value} {
        set frag [s allocator_frag_ratio]
        if {$::verbose} {
            puts "Validating frag ($frag) $op $value"
        }
        set allocated_bytes [s allocator_allocated]
        if {$allocated_bytes < 20 * 1024 * 1024} {
            # If allocated bytes is too small, the ratios get wonky.  Since we use 2MB for
            # active-defrag-ignore-bytes, let's make sure that we have at least 10x that amount
            # allocated before trying to verify any fragmentation ratios.  Otherwise, the tests
            # are likely to get flaky.
            error "test error: trying to validate frag ratio with only $allocated_bytes allocated"
        }
        if {$op == "<"} {
            assert_lessthan $frag $value
        } elseif {$op == ">"} {
            assert_morethan $frag $value
        } else {
            error "Operator value($op) must be '<' or '>'"
        }
    }

    # Performs a standardized defrag test.  The "populate" block generates data.  The "fragment" block
    # fragments that data (usually by deleting half).
    #  - caller must generate at least 40 MB of data
    #  - after fragmentation, at least 20 MB of data must remain, and fragmentation ratio must exceed 1.4
    # Positional parameters:
    #    name - name of the test
    # Named parameters:
    #    populate {code} - required, populates initial unfragmented data
    #    fragment {code} - required, fragments the populated data
    #    while_defragging {code} - optional, code executed after defrag has started
    #    latency <ms> - optional, verifies the latency to a ms target (default 5)
    proc perform_defrag_test {name args} {
        set opts(latency) 5
        set opts(while_defragging) {}
        array set opts $args
        assert {[info exists opts(populate)]}
        assert {[info exists opts(fragment)]}

        r config set active-defrag-threshold-lower 5
        r config set active-defrag-cycle-min 40
        r config set active-defrag-cycle-max 60
        r config set active-defrag-ignore-bytes 2500kb
        r config set maxmemory 0

        log_frag "test start ($name)"

        # at this point, we expect fragmentation BYTES to be below a threshold
        #  (percentage is wildly variable with low memory usage)
        assert {[s allocator_frag_bytes] < 2 * 1024 * 1024}

        # populate the DB with data
        set initial_allocated [s allocator_allocated]
        uplevel 1 $opts(populate)

        log_frag "after adding data"
        # check that enough data has been populated
        set required [expr 50 * 1024 * 1024]
        set allocated [expr [s allocator_allocated] - $initial_allocated]
        if {$allocated < $required} {
            fail "Tests are required to create at least $required bytes of data before fragmentation - only $allocated bytes created"
        }
        # check that at this point, fragmentation is very low
        validate_frag_ratio < 1.05

        # fragment the data
        uplevel 1 $opts(fragment)

        log_frag "after fragmenting data"
        # we want some fragmentation, but we still want a minimum allocation
        validate_frag_ratio > 1.4
        set required [expr 25 * 1024 * 1024]
        set allocated [expr [s allocator_allocated] - $initial_allocated]
        if {$allocated < $required} {
            fail "Tests are required to retain at least $required bytes of data after fragmentation - only $allocated bytes retained"
        }

        set digest [debug_digest]

        perform_defrag $opts(while_defragging)

        log_frag "after defragging"
        validate_frag_ratio < 1.1
        validate_latency $opts(latency)

        # verify the data isn't corrupted or changed
        set newdigest [debug_digest]
        assert {$digest eq $newdigest}
        r save ;# saving an rdb iterates over all the data / pointers
    }

    proc test_main_dictionary {type} {
        set title "Active Defrag main dictionary: $type"
        test $title {
            set n 200000

            perform_defrag_test $title populate {
                # add a mass of string keys
                set rd [valkey_deferring_client]
                $rd client reply off
                for {set j 0} {$j < $n} {incr j} {
                    $rd setrange $j 250 a
                    if {$j % 3 == 0} {
                        $rd expire $j 1000 ;# put expiration on some
                    }
                    if {$j % 1000 == 999} {client_reply_off_wait_for_server $rd}
                }
                assert {[scan [regexp -inline {expires\=([\d]*)} [r info keyspace]] expires=%d] > 0}
            } fragment {
                # delete half of the keys
                for {set j 0} {$j < $n} {incr j 2} {
                    $rd del $j
                    if {$j % 1000 == 998} {client_reply_off_wait_for_server $rd}
                }
                $rd close

                # use custom slower defrag speed to start so that while_defragging has time
                r config set active-defrag-cycle-min 2
                r config set active-defrag-cycle-max 3
            } while_defragging {
                # This test runs for a while, during this interval, we verify changing the CPU range.
                set current_cpu [s active_defrag_running]
                assert_range $current_cpu 2 3

                # alter the CPU limits and check that they took effect
                r config set active-defrag-cycle-min 1
                r config set active-defrag-cycle-max 1
                after 120
                # it's possible that defrag has already completed
                assert {[s active_defrag_running] == 1}

                # now bump up the CPU to finish quickly
                r config set active-defrag-cycle-min 40
                r config set active-defrag-cycle-max 60
            }

            # in standalone mode, test AOF loading too (using the remaining data from the section above)
            if {$type eq "standalone"} {
            test "Active defrag - AOF loading" {
                # reset stats and load the AOF file
                r config resetstat
                r config set key-load-delay -25 ;# sleep on average 1/25 usec
                # Note: This test is checking if defrag is working DURING AOF loading (while
                #       timers are not active).  So we don't give any extra time, and we deactivate
                #       defrag immediately after the AOF loading is complete.  During loading,
                #       defrag will get invoked less often, causing starvation prevention.  We
                #       should expect longer latency measurements.
                r config set active-defrag-cycle-min 50
                r config set active-defrag-cycle-max 50
                r config set activedefrag yes
                # MULTI/EXEC so no defrag cycle starts between the load and disabling defrag
                r multi
                r debug loadaof
                r config set activedefrag no
                r exec
                after 50 ;# give defrag time to stop

                log_frag "after AOF loading"

                # The AOF contains simple (fast) SET commands (and the cron during loading runs every 1024 commands).
                # Even so, defrag can get starved for periods exceeding 100ms.  Using 200ms for test stability, and
                # a 50% CPU requirement, we should allow up to 200ms latency
                # (as total time = 200 non duty + 200 duty = 400ms, and 50% of 400ms is 200ms).
                # Added buffer of 300ms to accommodate for slow CI runners
                validate_latency 500

                # Make sure defrag ran during AOF loading.  Note that we don't worry about
                # the actual fragmentation ratio here.  It will vary based on when defrag stopped
                # mid-cycle.  The absolute hit count is not a stable signal either: during loading
                # defrag only runs from whileBlockedCron, about once per hz period, so the count
                # depends on how many passes fit in the replay of the trailing DELs and varies by
                # runner (#3954).  Just check that a defrag cycle ran and relocated allocations.
                # config resetstat above zeroed these counters, and MULTI/EXEC turns defrag off
                # before the event loop runs again, so they only cover the debug loadaof window.
                assert {[s total_active_defrag_time] > 0}
                assert {[s active_defrag_hits] > 0}
                assert {[s active_defrag_key_hits] > 0}
            }
            } ;# Active defrag - AOF loading
        }
    }

    proc test_eval_scripts {type} {
        set title "Active Defrag eval scripts: $type"
        test $title {
            set n 50000

            # scripts aren't defragged incrementally, expect big latency
            perform_defrag_test $title latency 200 populate {
                # Populate memory with interleaving script-key pattern of same size
                set dummy_script "--[string repeat x 450]\nreturn "
                set rd [valkey_deferring_client]
                $rd client reply off
                for {set j 0} {$j < $n} {incr j} {
                    set val "$dummy_script[format "%06d" $j]"
                    $rd script load $val
                    $rd set k$j $val
                    if {$j % 1000 == 999} {client_reply_off_wait_for_server $rd}
                }
            } fragment {
                # Delete all the keys to create fragmentation
                for {set j 0} {$j < $n} {incr j} {
                    $rd del k$j
                    if {$j % 1000 == 999} {client_reply_off_wait_for_server $rd}
                }
                $rd close
            }
        }
    }

    proc test_big_hash {type} {
        set title "Active Defrag big hash: $type"
        test $title {
            # number of total fields.  hashes are progressively increasing sizes.
            set n 200000

            perform_defrag_test $title populate {
                set rd [valkey_deferring_client]
                $rd client reply off
                set val [string repeat A 250]
                set k 0
                set f 0
                for {set j 0} {$j < $n} {incr j} {
                    $rd hset k$k f$f $val
                    lassign [next_exp_kf $k $f] k f
                    if {$j % 1000 == 999} {client_reply_off_wait_for_server $rd}
                }
            } fragment {
                set k 0
                set f 0
                for {set j 0} {$j < $n} {incr j 2} {
                    $rd hdel k$k f$f
                    lassign [next_exp_kf $k $f 2] k f
                    if {$j % 1000 == 998} {client_reply_off_wait_for_server $rd}
                }
                $rd close
            }
        }
    }

    proc test_big_list {type} {
        set title "Active Defrag big list: $type"
        test $title {
            r config set list-max-listpack-size 3 ;# only 3 items per listpack node to generate more frag
            # number of total fields.  lists are progressively increasing sizes.
            set n 200000

            perform_defrag_test $title latency 5 populate {
                set rd [valkey_deferring_client]
                $rd client reply off
                set val [string repeat A 350]
                set k 0
                set f 0
                for {set j 0} {$j < $n} {incr j} {
                    $rd lpush k$k $val
                    lassign [next_exp_kf $k $f] k f
                    if {$j % 1000 == 999} {client_reply_off_wait_for_server $rd}
                }
            } fragment {
                set k 0
                set f 0
                for {set j 0} {$j < $n} {incr j 2} {
                    $rd ltrim k$k 1 -1 ;# deletes the leftmost item
                    $rd lmove k$k k$k LEFT RIGHT ;# rotates the leftmost item to the right side
                    lassign [next_exp_kf $k $f 2] k f
                    if {$j % 1000 == 998} {client_reply_off_wait_for_server $rd}
                }
                $rd close
            }
        }
    }

    proc test_big_set {type} {
        set title "Active Defrag big set: $type"
        test $title {
            # number of total fields.  sets are progressively increasing sizes.
            set n 200000

            perform_defrag_test $title populate {
                set rd [valkey_deferring_client]
                $rd client reply off
                set val [string repeat A 300]
                set k 0
                set f 0
                for {set j 0} {$j < $n} {incr j} {
                    $rd sadd k$k $val$f
                    lassign [next_exp_kf $k $f] k f
                    if {$j % 1000 == 999} {client_reply_off_wait_for_server $rd}
                }
            } fragment {
                set k 0
                set f 0
                for {set j 0} {$j < $n} {incr j 2} {
                    $rd srem k$k $val$f
                    lassign [next_exp_kf $k $f 2] k f
                    if {$j % 1000 == 998} {client_reply_off_wait_for_server $rd}
                }
                $rd close
            }
        }
    }

    proc test_defrag_later_type_change {type} {
        set key "{t}big"
        set src "{t}h"
        foreach {kind how populate replace} {
            set RENAME {for i=1,200000 do redis.call('sadd', KEYS[1], i) end} {r rename $src $key}
            zset RENAME {for i=1,200000 do redis.call('zadd', KEYS[1], i, i) end} {r rename $src $key}
            list RENAME {for i=1,200000 do redis.call('rpush', KEYS[1], i) end} {r rename $src $key}
            set {DEL then HSET} {for i=1,200000 do redis.call('sadd', KEYS[1], i) end} {
                r multi
                r del $key
                r hset $key a 1 b 2
                r exec
            }
        } {
            test "Active Defrag replaces a deferred $kind with a hash via $how: $type" {
                r flushall
                r config set hash-max-listpack-entries 1
                r config set list-max-listpack-size 3 ;# enough quicklist nodes to defer the list
                r eval $populate 1 $key
                r hset $src a 1 b 2
                assert_encoding hashtable $src

                # Defrag regardless of fragmentation, slowly, so the key is
                # scanned over many cycles.
                r config set active-defrag-threshold-lower 0
                r config set active-defrag-ignore-bytes 1
                r config set active-defrag-cycle-min 1
                r config set active-defrag-cycle-max 1
                set steps [expr {[s active_defrag_key_hits] + [s active_defrag_key_misses]}]
                r config set activedefrag yes
                wait_for_condition 100 50 {
                    [s active_defrag_key_hits] + [s active_defrag_key_misses] > $steps + 5
                } else {
                    fail "defrag did not start scanning the $kind"
                }

                # Replace the key while its scan is in progress. The next
                # deferred step resumes on the hash with the old cursor.
                eval $replace
                assert_encoding hashtable $key
                set steps [expr {[s active_defrag_key_hits] + [s active_defrag_key_misses]}]
                wait_for_condition 100 100 {
                    [s active_defrag_key_hits] + [s active_defrag_key_misses] > $steps
                } else {
                    fail "defrag did not move past the replaced key"
                }
                r config set activedefrag no
                assert_equal {1 2} [r hmget $key a b]
            }
        }
    }

    # Active defrag scans path hash keys like any other key, but payload
    # defragmentation of OBJ_PATH_HASH values is intentionally deferred (see
    # defrag.c).  This test covers that gap: with path hash keys present in a
    # fragmented keyspace and being mutated while active defrag runs, the
    # keys must stay readable and consistent, and the digest and RDB
    # serialization must not change.  It intentionally does NOT assert that
    # the path hash payload itself gets defragmented, since that part is
    # deferred.
    proc test_path_hash {type} {
        set title "Active Defrag path hash keys remain consistent while mutated: $type"
        test $title {
            set nstrings 40000
            set npaths 1500
            set val300 [string repeat A 300]
            set val100 [string repeat B 100]

            # Populate string keys interleaved with path hash keys,
            # including one path whose field map is promoted past the
            # listpack encoding.
            set rd [valkey_deferring_client]
            $rd client reply off
            for {set j 0} {$j < $nstrings} {incr j} {
                $rd set k$j $val300
                if {$j % 1000 == 999} {client_reply_off_wait_for_server $rd}
            }
            for {set i 0} {$i < $npaths} {incr i} {
                $rd phset ph-big "p:[format %04d $i]" fields 2 f "value:$i" g $val100
                if {$i % 500 == 499} {client_reply_off_wait_for_server $rd}
            }
            for {set i 0} {$i < 600} {incr i} {
                $rd phset ph-big deep fields 1 "field:$i" "deep:$i"
                if {$i % 500 == 499} {client_reply_off_wait_for_server $rd}
            }
            $rd phmset ph-multi a fields 1 f one ab fields 1 f two abc fields 1 f three
            $rd phmset ph-temp a fields 1 f one ab fields 1 f two
            client_reply_off_wait_for_server $rd
            $rd close

            assert_equal [expr {$npaths + 1}] [r phpathcount ph-big]
            assert_equal [list "value:7" $val100] [r phget ph-big p:0007 f g]
            assert_equal 3 [r phpathcount ph-multi]
            assert_equal 2 [r phpathcount ph-temp]

            # Fragment the keyspace: free half of the string values and
            # every fourth path hash path, interleaving the holes with
            # survivors.
            set rd [valkey_deferring_client]
            $rd client reply off
            for {set j 0} {$j < $nstrings} {incr j 2} {
                $rd del k$j
                if {$j % 1000 == 998} {client_reply_off_wait_for_server $rd}
            }
            for {set i 0} {$i < $npaths} {incr i 4} {
                $rd phpathdel ph-big "p:[format %04d $i]"
                if {$i % 500 == 0} {client_reply_off_wait_for_server $rd}
            }
            client_reply_off_wait_for_server $rd
            $rd close

            set survivors {}
            set expected_paths {deep}
            for {set i 0} {$i < $npaths} {incr i} {
                if {$i % 4 != 0} {
                    lappend survivors $i
                    lappend expected_paths "p:[format %04d $i]"
                }
            }
            assert_equal [llength $expected_paths] [r phpathcount ph-big]

            # The dataset digest covers every path hash path, field, and
            # value (pathHashTypeDigest), so it detects any corruption or
            # change introduced while defrag runs.
            set digest [debug_digest]
            set hits_before [s active_defrag_hits]

            # Defrag regardless of fragmentation, slowly, so the defrag
            # cycles keep scanning while the keys are mutated below.
            r config set active-defrag-threshold-lower 0
            r config set active-defrag-ignore-bytes 1
            r config set active-defrag-cycle-min 5
            r config set active-defrag-cycle-max 5
            set scans [expr {[s active_defrag_key_hits] + [s active_defrag_key_misses]}]
            r config set activedefrag yes
            # Require a complete scan pass, so every path hash key is
            # visited by active defrag before and while it is being mutated.
            wait_for_condition 300 100 {
                [s active_defrag_key_hits] + [s active_defrag_key_misses] > $scans + [r dbsize]
            } else {
                fail "defrag did not complete a scan pass over the keyspace"
            }

            # Mutate the path hash keys while defrag keeps scanning.  Every
            # mutation is content preserving: identical rewrites, or
            # additions that are undone, so the final digest must be
            # unchanged.
            set rd [valkey_deferring_client]
            $rd client reply off
            set count 0
            foreach i $survivors {
                $rd phset ph-big "p:[format %04d $i]" fields 2 f "value:$i" g $val100
                if {[incr count] % 500 == 0} {client_reply_off_wait_for_server $rd}
            }
            client_reply_off_wait_for_server $rd
            assert_equal [list "value:9" $val100] [r phget ph-big p:0009 f g]
            assert_equal {deep} [r phprefixes ph-big deepz count 1]

            for {set i 0} {$i < $npaths} {incr i 4} {
                # Re-add and re-delete a deleted path to churn the index.
                $rd phset ph-big "p:[format %04d $i]" fields 1 f "value:$i"
                $rd phpathdel ph-big "p:[format %04d $i]"
                if {$i % 500 == 0} {client_reply_off_wait_for_server $rd}
            }
            client_reply_off_wait_for_server $rd
            assert_equal [llength $expected_paths] [r phpathcount ph-big]

            # Grow and shrink another tree with a temporary subtree.
            for {set i 0} {$i < 200} {incr i} {
                $rd phset ph-multi "temp:tmp:$i" fields 1 f "t:$i"
            }
            client_reply_off_wait_for_server $rd
            assert_equal 1 [r phpathexists ph-multi temp:tmp:0]
            assert_equal 203 [r phpathcount ph-multi]
            assert_equal 200 [r phpathdel ph-multi temp:tmp: withsubpaths]
            assert_equal 3 [r phpathcount ph-multi]

            # Delete and re-create a field, and rewrite part of the
            # promoted payload with identical values.
            assert_equal 1 [r phdel ph-multi a f]
            assert_equal [list {}] [r phget ph-multi a f]
            assert_equal OK [r phset ph-multi a fields 1 f one]
            for {set i 0} {$i < 600} {incr i 7} {
                $rd phset ph-big deep fields 1 "field:$i" "deep:$i"
            }
            client_reply_off_wait_for_server $rd
            $rd close

            # Replace a whole path hash key while defrag may be mid-scan
            # over the keyspace.
            assert_equal 1 [r del ph-temp]
            assert_equal OK [r phmset ph-temp a fields 1 f one ab fields 1 f two]
            assert_equal 2 [r phpathcount ph-temp]

            # Let defrag scan the mutated state and verify it really
            # relocated allocations (the freed string values left holes),
            # then stop defragging.
            set scans [expr {[s active_defrag_key_hits] + [s active_defrag_key_misses]}]
            wait_for_condition 300 100 {
                [s active_defrag_key_hits] + [s active_defrag_key_misses] > $scans + [r dbsize]
            } else {
                fail "defrag did not scan the mutated keyspace"
            }
            assert_morethan [expr [s active_defrag_hits] - $hits_before] 0
            r config set activedefrag no
            after 120

            # Nothing changed: the digest is insertion order independent and
            # must be byte-for-byte identical to the pre-defrag digest.
            assert_equal $digest [debug_digest]

            # Saving an RDB iterates over all the data and pointers.
            r save

            # Full read verification of every surviving path and field.
            assert_equal pathhash [r type ph-big]
            assert_equal [llength $expected_paths] [r phpathcount ph-big]
            foreach i $survivors {
                assert_equal [list "value:$i" $val100] [r phget ph-big "p:[format %04d $i]" f g]
            }
            set cursor 0
            set fields {}
            while 1 {
                lassign [r phscan ph-big deep $cursor count 37] cursor entries
                foreach {field value} $entries {dict set fields $field $value}
                if {$cursor eq "0"} break
            }
            assert_equal 600 [dict size $fields]
            assert_equal deep:0 [dict get $fields field:0]
            assert_equal deep:599 [dict get $fields field:599]
            set cursor 0
            set paths {}
            while 1 {
                lassign [r phpathscan ph-big $cursor count 100] cursor page
                lappend paths {*}$page
                if {$cursor eq "0"} break
            }
            assert_equal [lsort $expected_paths] $paths
            assert_equal {abc} [r phprefixes ph-multi abcd count 1]
            assert_equal [list one] [r phget ph-multi a f]
            assert_equal [list one] [r phget ph-temp a f]
            assert_equal [list two] [r phget ph-temp ab f]
        }
    }

    proc test_big_zset {type score} {
        set title "Active Defrag big zset: $type $score-score"
        test $title {
            # number of total fields.  zsets are progressively increasing sizes.
            set n 200000

            perform_defrag_test $title populate {
                set rd [valkey_deferring_client]
                $rd client reply off
                set val [string repeat A 250]
                set k 0
                set f 0
                for {set j 0} {$j < $n} {incr j} {
                    set s [expr {$score eq "fixed" ? 0 : rand()}]
                    $rd zadd k$k $s $val$f
                    lassign [next_exp_kf $k $f] k f
                    if {$j % 1000 == 999} {client_reply_off_wait_for_server $rd}
                }
            } fragment {
                set k 0
                set f 0
                for {set j 0} {$j < $n} {incr j 2} {
                    $rd zrem k$k $val$f
                    lassign [next_exp_kf $k $f 2] k f
                    if {$j % 1000 == 998} {client_reply_off_wait_for_server $rd}
                }
                $rd close
            }
        }
    }

    proc test_big_zset_random_score {type} {
        test_big_zset $type random
    }

    proc test_big_zset_fixed_score {type} {
        test_big_zset $type fixed
    }

    proc test_stream {type} {
        set title "Active Defrag stream: $type"
        test $title {
            set n 200000
            # shrink the node size - it's hard to create frag with 4k nodes!
            r config set stream-node-max-bytes 128

            perform_defrag_test $title populate {
                set rd [valkey_deferring_client]
                $rd client reply off
                set val [string repeat A 50]
                for {set j 0} {$j < $n} {incr j} {
                    $rd xadd k$j * field1 $val field2 $val
                    if {$j % 1000 == 999} {client_reply_off_wait_for_server $rd}
                }
            } fragment {
                for {set j 0} {$j < $n} {incr j 2} {
                    $rd del k$j
                    if {$j % 1000 == 998} {client_reply_off_wait_for_server $rd}
                }
                $rd close
            }
        }
    }

    proc test_pubsub {type} {
        set title "Active Defrag pubsub: $type"
        test $title {
            set n 100000

            set rd [valkey_deferring_client]
            set chan [string repeat A 100]

            # https://github.com/valkey-io/valkey/issues/1774
            # NOTE - pubsub defrag isn't working properly.  This wasn't caught before the
            #  test refactor.  This commented out code should work.  Instead, is substituted
            # code which verifies that defrag doesn't break the pubsub, but defrag efficacy
            # is not verified.
            # perform_defrag_test $title {
            #     for {set j 0} {$j < $n} {incr j} {
            #         set channel $chan$j
            #         $rd subscribe $channel
            #         $rd read ; # Discard subscribe replies
            #         $rd ssubscribe $channel
            #         $rd read ; # Discard ssubscribe replies
            #     }
            # } fragment {
            #     for {set j 0} {$j < $n} {incr j 2} {
            #         set channel $chan$j
            #         $rd unsubscribe $channel
            #         $rd read
            #         $rd sunsubscribe $channel
            #         $rd read
            #     }
            # }
            # --- BEGIN TEMPORARY CODE ---
            log_frag "test start (pubsub)"
            for {set j 0} {$j < $n} {incr j} {
                set channel $chan$j
                $rd subscribe $channel
                $rd read ; # Discard subscribe replies
                $rd ssubscribe $channel
                $rd read ; # Discard ssubscribe replies
            }
            log_frag "after adding data"
            for {set j 0} {$j < $n} {incr j 2} {
                set channel $chan$j
                $rd unsubscribe $channel
                $rd read
                $rd sunsubscribe $channel
                $rd read
            }
            log_frag "after fragmenting data"
            # run defrag for a limited time without validating efficacy
            r config set activedefrag yes
            after 30000
            r config set activedefrag no
            log_frag "after 30 seconds of defrag"
            after 120
            # --- END TEMPORARY CODE ---

            # now validate that the remaining channels still work
            for {set j 1} {$j < $n} {incr j 2} {
                set channel $chan$j
                r publish $channel "hello$j"
                assert_equal "message $channel hello$j" [$rd read] 
                $rd unsubscribe $channel
                $rd read
                r spublish $channel "shello$j"
                assert_equal "smessage $channel shello$j" [$rd read] 
                $rd sunsubscribe $channel
                $rd read
            }

            $rd close
        }
    }


    # CLIENT LIST line of the client named "stalled", or empty if it is gone.
    proc stalled_client_info {} {
        return [lsearch -inline [split [r client list] "\r\n"] "* name=stalled *"]
    }

    # Waits for n defrag cycles to finish after log line $from, returns the line of the last one.
    proc wait_for_defrag_cycles {from n} {
        for {set i 0} {$i < $n} {incr i} {
            set from [lindex [wait_for_log_messages 0 {"*Active defrag done in*"} $from 100 100] 1]
        }
        return $from
    }

    proc test_pubsub_pending_reply {type} {
        set title "Active Defrag pubsub with a pending channel reply: $type"
        test $title {
            # Copy avoidance makes a queued SUBSCRIBE/UNSUBSCRIBE reply hold a
            # reference to the channel object until the reply is written.
            r config set min-io-threads-avoid-copy-reply 1
            r config set client-output-buffer-limit "pubsub 0 0 0"
            r config set active-defrag-threshold-lower 0
            r config set active-defrag-ignore-bytes 1
            r config set active-defrag-cycle-min 25
            r config set active-defrag-cycle-max 75

            # Must stay over the embedded string limit, copy avoidance only
            # references RAW objects.
            set chan [string repeat c 128]
            set listener [valkey_deferring_client]
            $listener subscribe $chan
            $listener read

            # This client never reads, so once its socket is full its replies stay queued.
            set stalled [valkey_deferring_client]
            $stalled client setname stalled
            $stalled subscribe filler
            wait_for_condition 50 100 {
                [string match {*cmd=subscribe*} [stalled_client_info]]
            } else {
                fail "stalled client did not subscribe"
            }
            set payload [string repeat x [expr {1024 * 1024}]]
            for {set j 0} {$j < 32} {incr j} {
                r publish filler $payload
            }
            assert_match {* omem=[1-9]*} [stalled_client_info]

            $stalled subscribe $chan
            $stalled unsubscribe
            wait_for_condition 50 100 {
                [string match {*cmd=unsubscribe*} [stalled_client_info]]
            } else {
                fail "stalled client did not unsubscribe"
            }

            # Let defrag scan the pubsub table while the replies are queued.
            set log_from [count_log_lines 0]
            r config set activedefrag yes
            set log_from [wait_for_defrag_cycles $log_from 1]
            assert_equal PONG [r ping]
            assert_match {* omem=[1-9]*} [stalled_client_info]
            assert_equal [list $chan 1] [r pubsub numsub $chan]

            # With the extra references gone, defrag may move the channel. The
            # listener's own channel table must still point at the live object.
            $stalled close
            wait_for_condition 50 100 {
                [stalled_client_info] eq {}
            } else {
                fail "stalled client was not freed"
            }
            # The cycle already running may be past the pubsub stage.
            set log_from [count_log_lines 0]
            wait_for_defrag_cycles $log_from 2
            r config set activedefrag no

            assert_equal 1 [r publish $chan hello]
            assert_equal [list message $chan hello] [$listener read]
            $listener unsubscribe $chan
            assert_equal [list unsubscribe $chan 0] [$listener read]
            assert_equal [list $chan 0] [r pubsub numsub $chan]
            $listener close
        } {0} {logreqres:skip} ;# the req-res logger cannot log copy-avoided reply buffers
    }

    proc test_tracking_table {type} {
        set title "Active Defrag tracking table: $type"
        test $title {
            set n_keys 40000
            set n_clients 24

            perform_defrag_test $title populate {
                # Seed the keys that will be tracked. The values are sized so
                # the main dictionary contributes some data, but the bulk of
                # the retained memory is the tracking table itself.
                set rd [valkey_deferring_client]
                $rd client reply off
                set val [string repeat A 512]
                for {set j 0} {$j < $n_keys} {incr j} {
                    $rd set k$j $val
                    if {$j % 1000 == 999} {client_reply_off_wait_for_server $rd}
                }
                # Many RESP3 tracking clients read every key, registering their
                # client id in each key's inner radix tree. Iterating key-major
                # interleaves the inner-rax allocations of neighboring keys,
                # which is what lets deletion create fragmentation later.
                set tclients {}
                for {set c 0} {$c < $n_clients} {incr c} {
                    set tc [valkey_deferring_client]
                    $tc hello 3
                    $tc read
                    $tc client tracking on
                    assert_equal OK [$tc read]
                    $tc client reply off
                    lappend tclients $tc
                }
                for {set j 0} {$j < $n_keys} {incr j} {
                    foreach tc $tclients {
                        $tc get k$j
                    }
                    if {$j % 500 == 499} {
                        foreach tc $tclients {client_reply_off_wait_for_server $tc}
                    }
                }
                # Turn tracking off but keep every client connected. The ids
                # stay registered in the table (CLIENT TRACKING off is lazy),
                # no invalidation pushes are generated by the deletions below,
                # and the dead-client sweeper never removes a connected
                # client's ids, so the table contents stay stable while the
                # defrag stage relocates them.
                foreach tc $tclients {
                    $tc client reply on
                    assert_equal OK [$tc read]
                    $tc client tracking off
                    assert_equal OK [$tc read]
                }
                assert_morethan [s tracking_total_items] 0
            } fragment {
                # Deleting every other key invalidates it, freeing its inner
                # radix tree. The freed rax nodes share size classes (bins)
                # with the surviving inner raxes, fragmenting exactly the
                # allocations the tracking-table defrag stage must relocate.
                for {set j 0} {$j < $n_keys} {incr j 2} {
                    $rd del k$j
                    if {$j % 1000 == 998} {client_reply_off_wait_for_server $rd}
                }
                $rd close
            }

            # The table survived defrag and relocation: a new tracking client
            # still gets registered and still receives an invalidation push.
            set tc [valkey_deferring_client]
            $tc hello 3
            $tc read
            $tc client tracking on
            assert_equal OK [$tc read]
            $tc get k1
            $tc read
            r set k1 changed
            assert_equal {k1} [lindex [$tc read] 1]
            $tc close
            foreach tc $tclients {$tc close}
        }
    }

    set standalone_tags [list defrag external:skip standalone]
    set cluster_tags [list defrag external:skip cluster]
    set aof_overrides [list appendonly yes auto-aof-rewrite-percentage 0 save "" lazyfree-lazy-user-del no]
    set std_overrides [list appendonly no save "" lazyfree-lazy-user-del no]

    set tests {}
    lappend tests [list test_main_dictionary standalone $aof_overrides] ;# only need AOF for main dict, standalone
    lappend tests [list test_eval_scripts standalone $std_overrides]
    lappend tests [list test_big_hash standalone $std_overrides]
    lappend tests [list test_big_list standalone $std_overrides]
    lappend tests [list test_big_set standalone $std_overrides]
    lappend tests [list test_big_zset_random_score standalone $std_overrides]
    lappend tests [list test_big_zset_fixed_score standalone $std_overrides]
    lappend tests [list test_stream standalone $std_overrides]
    lappend tests [list test_pubsub standalone $std_overrides]
    lappend tests [list test_pubsub_pending_reply standalone $std_overrides]
    lappend tests [list test_tracking_table standalone $std_overrides]
    lappend tests [list test_defrag_later_type_change standalone $std_overrides]
    lappend tests [list test_path_hash standalone $std_overrides]

    lappend tests [list test_main_dictionary cluster $std_overrides]
    lappend tests [list test_eval_scripts cluster $std_overrides]
    lappend tests [list test_big_hash cluster $std_overrides]
    lappend tests [list test_big_list cluster $std_overrides]
    lappend tests [list test_big_set cluster $std_overrides]
    lappend tests [list test_big_zset_random_score cluster $std_overrides]
    lappend tests [list test_big_zset_fixed_score cluster $std_overrides]
    lappend tests [list test_stream cluster $std_overrides]
    lappend tests [list test_pubsub cluster $std_overrides]
    lappend tests [list test_tracking_table cluster $std_overrides]
    lappend tests [list test_defrag_later_type_change cluster $std_overrides]
    lappend tests [list test_path_hash cluster $std_overrides]

    # set ::verbose 1

    set have_defrag 0
    start_server [list tags $standalone_tags overrides $std_overrides] {
        # A jemalloc that was not built for defrag (such as a system jemalloc)
        # refuses to enable it, so ask the server instead of guessing.
        if {[string match {*jemalloc*} [s mem_allocator]] && [r debug mallctl arenas.page] <= 8192 &&
            ![catch {r config set activedefrag yes}]} {
            r config set activedefrag no
            set have_defrag 1
        }
    }

    if {$have_defrag} {
        foreach t $tests {
            lassign $t test_proc type overrides
            if {$type == "standalone"} {
                start_server [list tags $standalone_tags overrides $overrides] {
                    $test_proc $type
                }
            }
            if {$type == "cluster"} {
                start_cluster 1 0 [list tags $cluster_tags overrides $overrides] {
                    # Note: `start_cluster` passes the code through to another level which requires us
                    #  to do an uplevel here.  Otherwise, `test_proc` isn't recognized.
                    uplevel 1 {$test_proc $type}
                }
            }
        }
    } else {
        puts "Active defrag not supported by this build (e.g. non-jemalloc or system jemalloc).  Defrag tests skipped."
    }
} ;# run_solo
