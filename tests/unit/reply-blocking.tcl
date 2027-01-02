# Tests for reply blocking durability feature
# This test suite covers holding client replies until the write is durable.
#
# Tests are parameterized over provider_mode:
#   aof - unblock via AOF appendfsync=always (automatic in beforeSleep)

foreach provider_mode {aof} {

    if {$provider_mode eq "replica"} {
        set server_overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes}
    } else {
        # Durability is implied by appendonly + appendfsync always.
        # We use DEBUG reply-blocking-pause/resume to control blocking
        # instead of toggling appendfsync, which avoids the issue where the
        # provider reports as disabled when appendfsync != always.
        set server_overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes}
    }

    start_server [list tags {"repl durability external:skip"} overrides [list {*}$server_overrides enable-script-debug yes]] {
        set primary [srv 0 client]
        set primary_host [srv 0 host]
        set primary_port [srv 0 port]

        start_server {} {
            set replica [srv 0 client]
            set replica_host [srv 0 host]
            set replica_port [srv 0 port]

            # Helper: put the provider into a state where writes will block.
            #   replica mode: ensure no replica is connected (so no one acks writes)
            #   aof mode: pause the AOF provider so fsynced offsets are not advanced
            proc pause_provider {} {
                upvar provider_mode provider_mode
                upvar primary primary
                upvar replica replica

                if {$provider_mode eq "replica"} {
                    # Disconnect any existing replica so the next write has no one to ack it
                    $replica replicaof no one
                    wait_for_condition 50 100 {
                        [llength [$primary client list type replica]] == 0
                    } else {
                        fail "Primary didn't notice replica disconnect"
                    }
                } else {
                    # Pause the AOF provider so the next write will block
                    $primary DEBUG reply-blocking-pause aof
                }
            }

            # Helper: trigger durability acknowledgement, unblocking pending replies.
            #   replica mode: connect replica and wait for replication ack
            #   aof mode: resume the AOF provider and ping to force a beforeSleep fsync
            proc unblock_with_provider {} {
                upvar provider_mode provider_mode
                upvar primary primary
                upvar primary_host primary_host
                upvar primary_port primary_port
                upvar replica replica
                upvar replica_host replica_host
                upvar replica_port replica_port

                if {$provider_mode eq "replica"} {
                    $replica replicaof $primary_host $primary_port
                    wait_replica_online $primary
                    wait_replica_acked_ofs $primary $replica $replica_host $replica_port
                } else {
                    # Resume the AOF provider so it reports real fsynced offsets
                    $primary DEBUG reply-blocking-resume aof
                    # Issue a PING to force a beforeSleep cycle that fsyncs the AOF
                    $primary ping
                }
            }

            # ==================== bio-aof-offload-enabled config tests ====================

            test "bio-aof-offload-enabled can be toggled at runtime - $provider_mode" {
                # Server started with bio-aof-offload-enabled yes
                assert_equal [lindex [$primary config get bio-aof-offload-enabled] 1] "yes"

                $primary set key1 value1
                assert_equal [$primary get key1] "value1"

                $primary config set bio-aof-offload-enabled no
                assert_equal [lindex [$primary config get bio-aof-offload-enabled] 1] "no"

                $primary set key2 value2
                assert_equal [$primary get key2] "value2"

                # Re-enable for remaining tests
                $primary config set bio-aof-offload-enabled yes
                assert_equal [lindex [$primary config get bio-aof-offload-enabled] 1] "yes"
            }

            # ==================== Write blocking tests ====================

            test "($provider_mode) Sync replication blocks replies until provider acks" {
                assert_equal "always" [lindex [$primary config get appendfsync] 1]
                pause_provider

                set rd [valkey_deferring_client -1]
                $rd set durable:blocked value
                # Barrier: the SET must have been processed (and held) before
                # the read below, or an empty read proves nothing.
                wait_for_condition 50 100 {
                    [getInfoProperty [$primary info debug] reply_blocking_clients_waiting_ack] == 1
                } else {
                    fail "SET reply was not held"
                }

                set fd [$rd channel]
                fconfigure $fd -blocking 0
                set early_reply [read $fd]
                fconfigure $fd -blocking 1
                assert_equal "" $early_reply

                unblock_with_provider

                assert_equal "OK" [$rd read]
                $rd close
            }

            test "($provider_mode) Sync replication blocks EXEC replies until provider acks" {
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                pause_provider

                set rd [valkey_deferring_client -1]
                $rd multi
                $rd set durable:multi value

                assert_equal "OK" [$rd read]
                assert_equal "QUEUED" [$rd read]

                $rd exec
                set fd [$rd channel]
                fconfigure $fd -blocking 0
                set early_reply [read $fd]
                fconfigure $fd -blocking 1
                assert_equal "" $early_reply

                unblock_with_provider
                assert_equal {OK} [$rd read]
                $rd close
            }

            test "($provider_mode) Sync replication blocks only written keys in EXEC" {
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                # Pre-populate before pausing the provider so the SET completes immediately
                assert_equal "OK" [$primary set durable:multi-clean clean]

                pause_provider

                set rd [valkey_deferring_client -1]
                $rd multi
                $rd set durable:multi-dirty value
                $rd get durable:multi-clean

                assert_equal "OK" [$rd read]
                assert_equal "QUEUED" [$rd read]
                assert_equal "QUEUED" [$rd read]
                assert_equal {clean} [$primary get durable:multi-clean]


                $rd exec
                set fd [$rd channel]
                fconfigure $fd -blocking 0
                set early_reply [read $fd]
                fconfigure $fd -blocking 1
                assert_equal "" $early_reply

                unblock_with_provider

                assert_equal {OK clean} [$rd read]
                $rd close
            }

            test "($provider_mode) Lua script write blocks replies until provider acks" {
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                # Pre-populate with reply blocking off so the SET doesn't block
                assert_equal "OK" [$primary config set appendfsync everysec]
                assert_equal "OK" [$primary set durable:lua-clean clean]
                assert_equal "OK" [$primary config set appendfsync always]

                pause_provider

                set rd [valkey_deferring_client -1]
                $rd eval {redis.call('set', KEYS[1], ARGV[1]); return redis.call('get', KEYS[2])} 2 durable:lua-dirty durable:lua-clean value

                set fd [$rd channel]
                fconfigure $fd -blocking 0
                set early_reply [read $fd]
                fconfigure $fd -blocking 1
                assert_equal "" $early_reply

                set reader [valkey_client -1]
                assert_equal {clean} [$reader get durable:lua-clean]

                unblock_with_provider

                assert_equal {clean} [$rd read]
                $rd close
            }

            test "($provider_mode) Lua script error after partial write still blocks" {
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                pause_provider

                set rd [valkey_deferring_client -1]
                $rd eval {redis.call('set', KEYS[1], 'written'); error('deliberate error')} 1 durable:lua-error-key

                set fd [$rd channel]
                fconfigure $fd -blocking 0
                set early_reply [read $fd]
                fconfigure $fd -blocking 1
                assert_equal "" $early_reply

                unblock_with_provider

                catch {$rd read} err
                assert_match "*deliberate error*" $err
                $rd close
            }

            test "($provider_mode) Sync replication blocks reply held in the reply list until provider acks" {
                # Force the reply into the c->reply overflow list (not the static
                # buf) and use a ~100KB allowed prefix so it spans multiple blocks.
                set bigval [string repeat A 100000]
                $primary debug client-enforce-reply-list 1
                $primary set durable:committed2 $bigval
                unblock_with_provider
                pause_provider

                set rd [valkey_deferring_client -1]
                # One write, so the multi-block GET reply and the blocked SET reply
                # are built into the same reply list before the first flush.
                $rd write "[format_command get durable:committed2][format_command set durable:pending2 y]"
                $rd flush

                # Allowed prefix (the multi-block GET reply) must be released in full.
                assert_equal $bigval [$rd read]

                # Blocked suffix (SET reply) must still be withheld.
                set fd [$rd channel]
                fconfigure $fd -blocking 0
                set early_reply [read $fd]
                fconfigure $fd -blocking 1
                assert_equal "" $early_reply

                unblock_with_provider

                assert_equal "OK" [$rd read]
                $rd close
                $primary debug client-enforce-reply-list 0
            }

            test "($provider_mode) Blocked reply stays withheld during re-entrant event processing (busy script)" {
                # A busy Lua script drives the server into processEventsWhileBlocked(),
                # which re-enters beforeSleep and calls handleClientsWithPendingWrites().
                # A not-yet-durable write reply must not be flushed on that path:
                # durability is enforced by the per-client reply-blocking boundary.
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                # Lower the busy threshold so the spinning script re-enters the event
                # loop quickly, then restore it at the end.
                set saved_limit [lindex [$primary config get busy-reply-threshold] 1]
                $primary config set busy-reply-threshold 10

                pause_provider

                # Writer issues a command whose reply must block until durable.
                set writer [valkey_deferring_client -1]
                $writer set durable:reentrant pending

                # Wait until the write is registered as blocked (waiting for ack),
                # so it is queued for flushing when the re-entrant path runs.
                wait_for_condition 50 100 {
                    [string match "*reply_blocking_clients_waiting_ack:1*" [$primary info debug]]
                } else {
                    fail "Writer's reply never entered the blocked state"
                }

                # Busy read-only script forces the server into processEventsWhileBlocked.
                set busy [valkey_deferring_client -1]
                $busy eval {while true do end} 0

                # Confirm the re-entrant event loop is actually running: while busy,
                # the server answers other clients with -BUSY from beforeSleep re-entry.
                wait_for_condition 50 100 {
                    [catch {$primary ping} e] == 1 && [string match "BUSY*" $e]
                } else {
                    fail "Busy script did not enter processEventsWhileBlocked"
                }

                # Give the re-entrant beforeSleep several iterations to (not) flush it.
                after 200

                # The blocked reply must not have leaked out during the busy period.
                set fd [$writer channel]
                fconfigure $fd -blocking 0
                set early_reply [read $fd]
                fconfigure $fd -blocking 1
                assert_equal "" $early_reply

                # Stop the busy script (read-only, so SCRIPT KILL is permitted).
                $primary script kill
                wait_for_condition 50 100 {
                    [catch {$primary ping} e] == 0
                } else {
                    fail "Could not kill the busy script"
                }
                catch {$busy read} _
                $busy close

                # Once durability advances, the previously-blocked reply is released.
                unblock_with_provider
                assert_equal "OK" [$writer read]
                $writer close

                $primary config set busy-reply-threshold $saved_limit
            }

            test "($provider_mode) MONITOR output for a busy script is withheld during the yield" {
                # A MONITOR client's position is recorded when the command begins.
                # While the script yields, the monitor must not be sent the script's
                # own lines (no boundary exists for them yet), and writes that drain
                # its older output must not free the block the position points at.
                assert_equal "always" [lindex [$primary config get appendfsync] 1]
                set saved_limit [lindex [$primary config get busy-reply-threshold] 1]
                $primary config set busy-reply-threshold 10
                # Clean up even when the test fails, so a leaked monitor or a
                # paused provider doesn't break the tests that follow.
                test_defer {
                    catch {$primary script kill}
                    catch {$primary DEBUG reply-blocking-resume aof}
                    catch {$mon close}
                    catch {$busy close}
                    catch {$primary del durable:mon:filler}
                    catch {$primary config set busy-reply-threshold $saved_limit}
                }

                set mon [valkey_deferring_client -1]
                $mon monitor
                assert_equal OK [$mon read]

                # Leave several MB of monitor output unsent, more than the socket
                # buffers hold, so the server still has reply blocks queued.
                set big [string repeat x 1000000]
                for {set i 0} {$i < 20} {incr i} {
                    $primary set durable:mon:filler $big
                }

                pause_provider

                # A script that writes, then spins for ~1s so it yields repeatedly.
                set script {
                    redis.call('set', KEYS[1], 'monitored-write')
                    local t = redis.call('time')
                    while true do
                        local n = redis.call('time')
                        if (n[1] - t[1]) * 1000000 + (n[2] - t[2]) > 1000000 then break end
                    end
                    return 1
                }
                set busy [valkey_deferring_client -1]
                $busy eval $script 1 durable:mon:busy

                # Drain the monitor while the script runs, so the server writes to
                # it from the re-entrant event loop.
                set fd [$mon channel]
                fconfigure $fd -blocking 0 -translation binary
                set seen ""
                set deadline [expr {[clock milliseconds] + 800}]
                while {[clock milliseconds] < $deadline} {
                    append seen [read $fd]
                    after 5
                }

                # The script's own monitor lines must not have leaked.
                assert_equal -1 [string first "monitored-write" $seen]

                # The script wrote, so its own reply is held until the write is durable.
                wait_for_condition 100 50 {
                    [catch {$primary ping} e] == 0
                } else {
                    fail "busy script did not finish"
                }
                unblock_with_provider
                assert_equal 1 [$busy read]
                $busy close

                # Once durable, the monitor gets the script's lines and the server is alive.
                # Several MB of filler come first; search only what is new plus
                # a short overlap instead of rescanning the whole stream.
                set tail [string range $seen end-64 end]
                set seen ""
                wait_for_condition 600 50 {
                    [string first "monitored-write" [set hay "$tail[read $fd]"]] != -1 ||
                    [string length [set tail [string range $hay end-64 end]]] < 0
                } else {
                    fail "monitor never received the script's lines"
                }
                fconfigure $fd -blocking 1
                assert_equal alive [$primary echo alive]
            }

            test "($provider_mode) Key-targeting reads block per-key, not on the global dirty offset" {
                # Commands that carry a key argument (EXISTS/TYPE/TTL/...) must block
                # only on their own key's offset, not on the global offset just
                # because some unrelated key is dirty.
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                # A committed, clean key to read later (written while blocking is off).
                $primary config set appendfsync everysec
                $primary set durable:kt-clean cleanval
                $primary config set appendfsync always

                pause_provider

                # Dirty an unrelated key so the keyspace has uncommitted data.
                set rd [valkey_deferring_client -1]
                $rd set durable:kt-dirty pending
                wait_for_condition 50 100 {
                    [string match "*reply_blocking_clients_waiting_ack:1*" [$primary info debug]]
                } else {
                    fail "writer's reply never entered the blocked state"
                }

                # Reads of the clean key must return immediately despite the dirty key.
                set reader [valkey_client -1]
                assert_equal 1 [$reader exists durable:kt-clean]
                assert_equal "string" [$reader type durable:kt-clean]
                assert_equal -1 [$reader ttl durable:kt-clean]
                $reader close

                # A read of the dirty key itself must still block until durable.
                set rd2 [valkey_deferring_client -1]
                $rd2 exists durable:kt-dirty
                set fd [$rd2 channel]
                fconfigure $fd -blocking 0
                assert_equal "" [read $fd]
                fconfigure $fd -blocking 1

                unblock_with_provider
                assert_equal 1 [$rd2 read]
                assert_equal "OK" [$rd read]
                $rd2 close
                $rd close
            }

            test "($provider_mode) Whole-keyspace commands still block while any data is dirty" {
                # KEYS/SCAN/RANDOMKEY have no key argument, so a not-yet-durable
                # write can add/remove a key they would report: they must block on the
                # global offset whenever anything is dirty.
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                pause_provider

                set rd [valkey_deferring_client -1]
                $rd set durable:global-dirty pending
                wait_for_condition 50 100 {
                    [string match "*reply_blocking_clients_waiting_ack:1*" [$primary info debug]]
                } else {
                    fail "writer's reply never entered the blocked state"
                }

                set rk [valkey_deferring_client -1]
                $rk keys *
                set fd [$rk channel]
                fconfigure $fd -blocking 0
                assert_equal "" [read $fd]
                fconfigure $fd -blocking 1

                unblock_with_provider
                assert_morethan [llength [$rk read]] 0
                assert_equal "OK" [$rd read]
                $rk close
                $rd close
            }

            test "($provider_mode) OBJECT HELP is never blocked" {
                # OBJECT HELP is static help text touching no keys; it must never block.
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                pause_provider

                set rd [valkey_deferring_client -1]
                $rd set durable:oh-dirty pending
                wait_for_condition 50 100 {
                    [string match "*reply_blocking_clients_waiting_ack:1*" [$primary info debug]]
                } else {
                    fail "writer's reply never entered the blocked state"
                }

                set reader [valkey_client -1]
                assert_match "*ENCODING*" [$reader object help]
                $reader close

                unblock_with_provider
                assert_equal "OK" [$rd read]
                $rd close
            }

            test "($provider_mode) Lazy-expired key deletion is tracked and blocks later reads until durable" {
                # A key deleted by lazy expiry calls signalModifiedKey() with a NULL
                # client, which tracks it as uncommitted so a later read blocks until
                # the deletion is durable.
                # The read that triggers the expiry propagates the DEL, so it is held
                # at the post-propagation offset too.
                assert_equal "always" [lindex [$primary config get appendfsync] 1]
                $primary debug set-active-expire 0

                # Commit a key, then make it logically expired (provider still acking).
                $primary set durable:lazyexp v
                $primary pexpire durable:lazyexp 1
                after 10

                pause_provider

                # Trigger lazy expiry: deletes the key and marks the deletion dirty.
                # The triggering read propagated the DEL, so its reply waits too.
                set trigger [valkey_deferring_client -1]
                $trigger get durable:lazyexp
                wait_for_condition 50 100 {
                    [catch {$primary debug object durable:lazyexp}] == 1
                } else {
                    fail "lazy expiry did not delete the key"
                }

                # A later read of the now-deleted key must block until durable.
                set rd [valkey_deferring_client -1]
                $rd exists durable:lazyexp
                wait_for_condition 50 100 {
                    [string match "*reply_blocking_clients_waiting_ack:2*" [$primary info debug]]
                } else {
                    fail "lazy-expiry deletion was not tracked as uncommitted"
                }

                foreach client [list $trigger $rd] {
                    set fd [$client channel]
                    fconfigure $fd -blocking 0
                    assert_equal "" [read $fd]
                    fconfigure $fd -blocking 1
                }

                unblock_with_provider
                assert_equal {} [$trigger read]
                assert_equal 0 [$rd read]
                $trigger close
                $rd close
                $primary debug set-active-expire 1
            }

            test "($provider_mode) Read that lazily expires a key still waits for other dirty keys it reads" {
                # Lazy expiry propagates a DEL during a read, so the read counts
                # as having propagated something. It must still be held for the
                # dirty sibling key it returns.
                assert_equal "always" [lindex [$primary config get appendfsync] 1]
                $primary debug set-active-expire 0

                $primary set durable:mget:exp v
                $primary pexpire durable:mget:exp 1
                after 10

                pause_provider

                set writer [valkey_deferring_client -1]
                $writer client reply off
                $writer set durable:mget:dirty dirty
                wait_for_condition 50 10 {
                    [catch {$primary debug object durable:mget:dirty}] == 0
                } else {
                    fail "Writer's SET was not processed in time"
                }

                set rd [valkey_deferring_client -1]
                $rd mget durable:mget:exp durable:mget:dirty
                after 100
                set fd [$rd channel]
                fconfigure $fd -blocking 0
                set early_reply [read $fd]
                fconfigure $fd -blocking 1
                assert_equal "" $early_reply

                unblock_with_provider
                assert_equal {{} dirty} [$rd read]
                $rd close
                $writer close
                $primary debug set-active-expire 1
            }

            test "($provider_mode) Expired keyspace event waits until the active-expiry DEL is durable" {
                # Active expiry fires the 'expired' event before it propagates the
                # DEL, so the event must not be released at the pre-DEL offset.
                assert_equal "always" [lindex [$primary config get appendfsync] 1]
                set saved_events [lindex [$primary config get notify-keyspace-events] 1]
                $primary config set notify-keyspace-events Ex
                $primary debug set-active-expire 0

                set sub [valkey_deferring_client -1]
                $sub subscribe __keyevent@9__:expired
                assert_equal {subscribe __keyevent@9__:expired 1} [$sub read]

                $primary set durable:expev v
                $primary pexpire durable:expev 1
                after 10

                pause_provider
                $primary debug set-active-expire 1
                wait_for_condition 50 100 {
                    [catch {$primary debug object durable:expev}] == 1
                } else {
                    fail "Key was not actively expired"
                }
                after 100

                set fd [$sub channel]
                fconfigure $fd -blocking 0
                set early_event [read $fd]
                fconfigure $fd -blocking 1
                assert_equal "" $early_event

                unblock_with_provider
                assert_equal {message __keyevent@9__:expired durable:expev} [$sub read]
                $sub close
                $primary config set notify-keyspace-events $saved_events
            }

            # ==================== Non-blocking tests ====================

            test "($provider_mode) EVAL_RO should not block replies" {
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                # Pre-populate with reply blocking off so the SET doesn't block
                assert_equal "OK" [$primary config set appendfsync everysec]
                assert_equal "OK" [$primary set durable:eval-ro-key hello]
                assert_equal "OK" [$primary config set appendfsync always]

                set rd [valkey_deferring_client -1]
                $rd eval_ro {return redis.call('get', KEYS[1])} 1 durable:eval-ro-key

                assert_equal "hello" [$rd read]
                $rd close
            }

            test "($provider_mode) MULTI/EXEC with DISCARD does not block" {
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                set rd [valkey_deferring_client -1]
                $rd multi
                assert_equal "OK" [$rd read]

                $rd set durable:discard-key value
                assert_equal "QUEUED" [$rd read]

                $rd discard
                assert_equal "OK" [$rd read]

                $rd get durable:discard-key
                assert_equal "" [$rd read]
                $rd close
            }

            test "($provider_mode) MULTI/EXEC with no writes does not block" {
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                # Pre-populate with reply blocking off so the SET doesn't block
                assert_equal "OK" [$primary config set appendfsync everysec]
                assert_equal "OK" [$primary set durable:nowrite-key existing]
                assert_equal "OK" [$primary config set appendfsync always]

                set rd [valkey_deferring_client -1]
                $rd multi
                assert_equal "OK" [$rd read]

                $rd get durable:nowrite-key
                assert_equal "QUEUED" [$rd read]

                $rd ping
                assert_equal "QUEUED" [$rd read]

                $rd exec
                assert_equal {existing PONG} [$rd read]
                $rd close
            }

            test "($provider_mode) Admin commands are never blocked" {
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                set rd [valkey_deferring_client -1]

                $rd ping
                assert_equal "PONG" [$rd read]

                $rd info server
                set info [$rd read]
                assert_match "*valkey_version*" $info

                $rd dbsize
                set dbsize [$rd read]
                assert {[string is integer $dbsize]}

                $rd close
            }

            test "($provider_mode) Read-only commands on clean keys are not blocked" {
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                assert_equal "OK" [$primary config set appendfsync everysec]
                assert_equal "OK" [$primary set durable:clean-key cleanvalue]
                assert_equal "OK" [$primary config set appendfsync always]

                set rd [valkey_deferring_client -1]
                $rd get durable:clean-key
                assert_equal "cleanvalue" [$rd read]
                $rd close
            }

            test "($provider_mode) Sync replication disabled - writes return immediately (regression)" {
                assert_equal "OK" [$primary config set appendfsync everysec]
                assert_equal "everysec" [lindex [$primary config get appendfsync] 1]

                set rd [valkey_deferring_client -1]
                $rd set durable:norep-key value
                assert_equal "OK" [$rd read]

                $rd get durable:norep-key
                assert_equal "value" [$rd read]

                $rd multi
                assert_equal "OK" [$rd read]
                $rd set durable:norep-key2 value2
                assert_equal "QUEUED" [$rd read]
                $rd exec
                assert_equal {OK} [$rd read]

                $rd close
                assert_equal "OK" [$primary config set appendfsync always]
            }

            # ==================== Multiple clients ====================

            test "($provider_mode) Multiple concurrent writers block independently" {
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                pause_provider

                set wr1 [valkey_deferring_client -1]
                set wr2 [valkey_deferring_client -1]

                $wr1 set durable:concurrent-1 val1
                $wr2 set durable:concurrent-2 val2

                set fd1 [$wr1 channel]
                set fd2 [$wr2 channel]
                fconfigure $fd1 -blocking 0
                fconfigure $fd2 -blocking 0
                set early1 [read $fd1]
                set early2 [read $fd2]
                fconfigure $fd1 -blocking 1
                fconfigure $fd2 -blocking 1
                assert_equal "" $early1
                assert_equal "" $early2

                unblock_with_provider

                assert_equal "OK" [$wr1 read]
                assert_equal "OK" [$wr2 read]

                $wr1 close
                $wr2 close
            }

            test "($provider_mode) Write then read on same client preserves reply ordering" {
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                pause_provider

                set rd [valkey_deferring_client -1]
                $rd set durable:ordering-key orderval
                $rd get durable:ordering-key

                set fd [$rd channel]
                fconfigure $fd -blocking 0
                set early_reply [read $fd]
                fconfigure $fd -blocking 1
                assert_equal "" $early_reply

                unblock_with_provider

                assert_equal "OK" [$rd read]
                assert_equal "orderval" [$rd read]
                $rd close
            }

            # ==================== Database-level commands ====================

            test "($provider_mode) FLUSHDB inside MULTI/EXEC blocks entire database" {
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                assert_equal "OK" [$primary config set appendfsync everysec]
                assert_equal "OK" [$primary set durable:flush-pre existing]
                assert_equal "OK" [$primary config set appendfsync always]

                pause_provider

                set rd [valkey_deferring_client -1]
                $rd multi
                assert_equal "OK" [$rd read]

                $rd flushdb
                assert_equal "QUEUED" [$rd read]

                $rd exec
                set fd [$rd channel]
                fconfigure $fd -blocking 0
                set early_reply [read $fd]
                fconfigure $fd -blocking 1
                assert_equal "" $early_reply

                unblock_with_provider

                assert_equal {OK} [$rd read]
                $rd close
            }

            test "($provider_mode) FLUSHALL blocks write reply until provider acks" {
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                assert_equal "OK" [$primary set durable:flushall-key value]

                pause_provider

                set rd [valkey_deferring_client -1]
                $rd flushall

                set fd [$rd channel]
                fconfigure $fd -blocking 0
                set early_reply [read $fd]
                fconfigure $fd -blocking 1
                assert_equal "" $early_reply

                unblock_with_provider

                assert_equal "OK" [$rd read]
                $rd close
            }

            test "($provider_mode) FLUSHALL inside MULTI/EXEC blocks all databases" {
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                assert_equal "OK" [$primary config set appendfsync everysec]
                assert_equal "OK" [$primary set durable:flushall-multi-key value]
                assert_equal "OK" [$primary config set appendfsync always]

                pause_provider

                set rd [valkey_deferring_client -1]
                $rd multi
                assert_equal "OK" [$rd read]

                $rd flushall
                assert_equal "QUEUED" [$rd read]

                $rd exec
                set fd [$rd channel]
                fconfigure $fd -blocking 0
                set early_reply [read $fd]
                fconfigure $fd -blocking 1
                assert_equal "" $early_reply

                unblock_with_provider

                assert_equal {OK} [$rd read]
                $rd close
            }

            test "($provider_mode) COPY cross-database blocks write reply" {
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                assert_equal "OK" [$primary config set appendfsync everysec]
                assert_equal "OK" [$primary set durable:copy-src srcvalue]
                assert_equal "OK" [$primary config set appendfsync always]

                pause_provider

                set rd [valkey_deferring_client -1]
                $rd copy durable:copy-src durable:copy-dst db 1

                set fd [$rd channel]
                fconfigure $fd -blocking 0
                set early_reply [read $fd]
                fconfigure $fd -blocking 1
                assert_equal "" $early_reply

                unblock_with_provider

                assert_equal 1 [$rd read]
                $rd close
            }

            test "($provider_mode) SWAPDB blocks write reply until provider acks" {
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                assert_equal "OK" [$primary set durable:swap-db0 db0val]
                $primary select 1
                assert_equal "OK" [$primary set durable:swap-db1 db1val]
                $primary select 0

                pause_provider

                set rd [valkey_deferring_client -1]
                $rd swapdb 0 1

                set fd [$rd channel]
                fconfigure $fd -blocking 0
                set early_reply [read $fd]
                fconfigure $fd -blocking 1
                assert_equal "" $early_reply

                unblock_with_provider

                assert_equal "OK" [$rd read]
                $rd close

                # Swap back to restore state (with reply blocking off so it doesn't block)
                $primary config set appendfsync everysec
                $primary swapdb 0 1
                $primary config set appendfsync always
            }

            test "($provider_mode) MOVE blocks write reply until provider acks" {
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                $primary select 2
                $primary del durable:move-key
                $primary select 9
                assert_equal "OK" [$primary set durable:move-key moveval]
                assert_equal "OK" [$primary config set appendfsync always]

                pause_provider

                set rd [valkey_deferring_client -1]
                $rd move durable:move-key 2

                set fd [$rd channel]
                fconfigure $fd -blocking 0
                set early_reply [read $fd]
                fconfigure $fd -blocking 1
                assert_equal "" $early_reply

                unblock_with_provider

                assert_equal 1 [$rd read]
                $rd close
            }

            test "($provider_mode) MOVE/COPY to out-of-range destination DB does not crash" {
                # MOVE/COPY to an out-of-range DB is rejected cleanly even when it
                # reaches the reply-blocking offset path.
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                set dbnum [lindex [$primary config get databases] 1]
                $primary select 9
                assert_equal "OK" [$primary set durable:oob-move-key v]

                foreach idx [list $dbnum -1 100000] {
                    assert_error "*out of range*" {$primary move durable:oob-move-key $idx}
                    assert_equal "PONG" [$primary ping]
                    assert_error "*out of range*" {$primary copy durable:oob-move-key dst db $idx}
                    assert_equal "PONG" [$primary ping]
                }

                # Key untouched in its original DB after all rejected MOVEs/COPYs.
                assert_equal "v" [$primary get durable:oob-move-key]
                $primary del durable:oob-move-key
            }

            test "($provider_mode) MULTI/EXEC with SELECT writes to multiple databases blocks" {
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                pause_provider

                set rd [valkey_deferring_client -1]
                $rd multi
                assert_equal "OK" [$rd read]

                $rd set durable:multidb-key0 val0
                assert_equal "QUEUED" [$rd read]

                $rd select 1
                assert_equal "QUEUED" [$rd read]

                $rd set durable:multidb-key1 val1
                assert_equal "QUEUED" [$rd read]

                $rd select 0
                assert_equal "QUEUED" [$rd read]

                $rd exec
                set fd [$rd channel]
                fconfigure $fd -blocking 0
                set early_reply [read $fd]
                fconfigure $fd -blocking 1
                assert_equal "" $early_reply

                unblock_with_provider

                assert_equal {OK OK OK OK} [$rd read]
                $rd close
            }

            # ==================== Function store ====================

            test "($provider_mode) FUNCTION LOAD blocks reply until provider acks" {
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                pause_provider

                set rd [valkey_deferring_client -1]
                $rd function load "#!lua name=durtest\nserver.register_function('durfunc', function() return 'hello' end)"

                set fd [$rd channel]
                fconfigure $fd -blocking 0
                set early_reply [read $fd]
                fconfigure $fd -blocking 1
                assert_equal "" $early_reply

                unblock_with_provider

                assert_equal "durtest" [$rd read]
                $rd close
            }

            test "($provider_mode) FUNCTION DELETE blocks reply until provider acks" {
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                pause_provider

                set rd [valkey_deferring_client -1]
                $rd function delete durtest

                set fd [$rd channel]
                fconfigure $fd -blocking 0
                set early_reply [read $fd]
                fconfigure $fd -blocking 1
                assert_equal "" $early_reply

                unblock_with_provider

                assert_equal "OK" [$rd read]
                $rd close
            }

            # ==================== Dirty key reads ====================

            test "($provider_mode) Sync replication blocks reads on dirty keys" {
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                pause_provider

                set writer [valkey_deferring_client -1]
                $writer client reply off
                $writer set durable:blocked dirty

                # Barrier: ensure the writer's SET is processed before the reader's GET.
                # Different TCP connections have no ordering guarantee.
                wait_for_condition 50 10 {
                    [catch {$primary debug object durable:blocked}] == 0
                } else {
                    fail "Writer's SET was not processed in time"
                }

                set rd [valkey_deferring_client -1]
                $rd get durable:blocked

                set fd [$rd channel]
                fconfigure $fd -blocking 0
                set early_reply [read $fd]
                fconfigure $fd -blocking 1
                assert_equal "" $early_reply

                unblock_with_provider

                assert_equal "dirty" [$rd read]
                $rd close
            }

            test "($provider_mode) Pipelined non-blocking then blocking command does not leak blocked reply" {
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                pause_provider

                # Pipeline a non-blocking command (PING) followed by a blocking write (SET).
                # The PING reply is allowed to be sent, but the SET reply must be held.
                # Without proper write boundary capping, _writeToClient would send
                # both replies since they share the same c->buf.
                # Send both commands in ONE write so they are always processed from
                # the same read and their replies land in the same c->buf, regardless
                # of how the loopback happens to coalesce packets on this platform.
                set rd [valkey_deferring_client -1]
                $rd write "[format_command ping][format_command set pipe:boundary-key val1]"
                $rd flush

                # Give the server time to process both commands and attempt the write
                after 100

                # Read whatever the server has sent — should be ONLY the PING reply
                set fd [$rd channel]
                fconfigure $fd -blocking 0
                set partial [read $fd]
                fconfigure $fd -blocking 1

                # Exactly one "+PONG\r\n": no "+OK\r\n" from SET, and no re-sent PONG
                # (the write cursor must survive the capped write).
                assert_equal "+PONG\r\n" $partial

                unblock_with_provider

                # Now the SET reply should arrive
                assert_equal "OK" [$rd read]
                $rd close
            }

            test "($provider_mode) Pipelined QUIT behind a held reply closes only after all replies are sent" {
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                pause_provider

                # PING is sendable, SET is held, QUIT sets close_after_reply.
                # The connection must stay open until the held replies are sent.
                set rd [valkey_deferring_client -1]
                $rd write "[format_command ping][format_command set pipe:quit-key val1][format_command quit]"
                $rd flush

                after 100

                set fd [$rd channel]
                fconfigure $fd -blocking 0
                set partial [read $fd]
                # A second read is needed to observe EOF if the server has closed
                read $fd
                set closed [eof $fd]
                fconfigure $fd -blocking 1

                assert_equal "+PONG\r\n" $partial
                assert_equal 0 $closed

                unblock_with_provider

                # SET and QUIT replies arrive, then the server closes the connection
                assert_equal "OK" [$rd read]
                assert_equal "OK" [$rd read]
                catch {$rd read} err
                assert_match {*I/O error*} $err
                $rd close
            }

            test "($provider_mode) PSYNC is refused while a reply is held for durability" {
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                pause_provider

                # A held reply is unsent output: PSYNC must be refused, otherwise
                # the client becomes a replica with a non-empty reply buffer.
                set rd [valkey_deferring_client -1]
                $rd write "[format_command set pipe:psync-key val1][format_command psync ? -1]"
                $rd flush

                unblock_with_provider

                assert_equal "OK" [$rd read]
                assert_error {*invalid with pending output*} {$rd read}
                $rd close

                assert_equal "PONG" [$primary ping]
            }

            test "($provider_mode) SCRIPT DEBUG is refused while a reply is held for durability" {
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                pause_provider

                # A held reply still counts as being in a pipeline.
                set rd [valkey_deferring_client -1]
                $rd write "[format_command set pipe:ldb-key val1][format_command script debug yes]"
                $rd flush

                unblock_with_provider

                assert_equal "OK" [$rd read]
                assert_error {*must be called outside a pipeline*} {$rd read}
                $rd close
            }

            # ==================== Client disconnect stats ====================

            test "($provider_mode) Client disconnect while blocked updates stats" {
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                pause_provider

                set rd [valkey_deferring_client -1]
                $rd set durable:disconnect-test value

                # Barrier: wait until the SET is held. Otherwise the empty read
                # below is also true when the SET was never held.
                wait_for_condition 50 100 {
                    [getInfoProperty [$primary info debug] reply_blocking_clients_waiting_ack] == 1
                } else {
                    fail "SET reply was not held"
                }

                set fd [$rd channel]
                fconfigure $fd -blocking 0
                set early_reply [read $fd]
                assert_equal "" $early_reply

                $rd close

                wait_for_condition 50 100 {
                    [getInfoProperty [$primary info debug] reply_blocking_clients_waiting_ack] == 0
                } else {
                    fail "the closed client is still counted as waiting"
                }

                # Resume the provider so subsequent tests aren't affected
                unblock_with_provider
            }

            # ==================== Toggle / config changes ====================

            test "($provider_mode) Sync replication toggling disables reply blocking" {
                assert_equal "OK" [$primary config set appendfsync everysec]
                assert_equal "everysec" [lindex [$primary config get appendfsync] 1]

                set writer [valkey_deferring_client -1]
                $writer set durable:toggle value
                # Durability is off (everysec), so SET reply arrives immediately.
                # Reading it also serves as a barrier ensuring the key exists.
                assert_equal "OK" [$writer read]

                set rd [valkey_deferring_client -1]
                $rd get durable:toggle
                assert_equal "value" [$rd read]

                $rd close
                $writer close
                assert_equal "OK" [$primary config set appendfsync always]
            }

            test "($provider_mode) Disabling sync replication unblocks pending replies" {
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                pause_provider

                set rd [valkey_deferring_client -1]
                $rd set durable:toggle-blocked value

                # Barrier: wait until the SET is held. Otherwise the empty read
                # below is also true when the SET was never held.
                wait_for_condition 50 100 {
                    [getInfoProperty [$primary info debug] reply_blocking_clients_waiting_ack] == 1
                } else {
                    fail "SET reply was not held"
                }

                set fd [$rd channel]
                fconfigure $fd -blocking 0
                set early_reply [read $fd]
                assert_equal "" $early_reply

                assert_equal "OK" [$primary config set appendfsync everysec]

                set raw_reply ""
                set got_reply 0
                for {set i 0} {$i < 50} {incr i} {
                    append raw_reply [read $fd]
                    if {[string match "*\r\n" $raw_reply]} {
                        set got_reply 1
                        break
                    }
                    after 100
                }
                if {!$got_reply} {
                    fail "Reply didn't unblock after disabling sync replication"
                }
                fconfigure $fd -blocking 1
                assert_match "+OK*" $raw_reply

                # Resume the provider so subsequent tests aren't affected
                # (disabling reply blocking unblocked the client but did not resume the provider)
                $primary DEBUG reply-blocking-resume aof

                assert_equal "OK" [$primary config set appendfsync always]
            }

            test "($provider_mode) INFO reports sync replication stats" {
                set info [$primary info debug]
                assert_match "*reply_blocking_enabled:1*" $info
                assert_match "*reply_blocking_primary_repl_offset:*" $info
                assert_match "*reply_blocking_previous_acked_offset:*" $info
            }

            # ==================== Client tracking invalidation (held until durable) ====================

            test "($provider_mode) Key invalidation is deferred until provider acks - signalModifiedKey" {
                assert_equal "always" [lindex [$primary config get appendfsync] 1]
                set tracker [valkey_deferring_client -1]
                $tracker HELLO 3
                $tracker read ;# consume HELLO reply
                $tracker CLIENT TRACKING on
                $tracker read ;# consume TRACKING reply

                $primary config set appendfsync everysec
                $primary set durable:track-key original
                $primary config set appendfsync always

                $tracker GET durable:track-key
                $tracker read ;# consume "original" — key is now tracked

                pause_provider

                set writer [valkey_deferring_client -1]
                $writer client reply off
                $writer set durable:track-key modified

                after 100

                set tracker_fd [$tracker channel]
                fconfigure $tracker_fd -blocking 0
                set early_inval [read $tracker_fd]
                fconfigure $tracker_fd -blocking 1
                assert_equal "" $early_inval

                unblock_with_provider

                # RESP3 push: [invalidate [key1 key2 ...]]
                set inval_msg [$tracker read]
                assert_match "*durable:track-key*" $inval_msg

                $tracker CLIENT TRACKING off
                $tracker read ;# consume reply
                $tracker close
                $writer close
            }

            test "($provider_mode) Flush invalidation is deferred until provider acks - signalFlushedDb" {
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                set tracker [valkey_deferring_client -1]
                $tracker HELLO 3
                $tracker read ;# consume HELLO reply
                $tracker CLIENT TRACKING on BCAST
                $tracker read ;# consume TRACKING reply

                $primary config set appendfsync everysec
                $primary set durable:flush-track-a val_a
                $primary set durable:flush-track-b val_b
                $primary config set appendfsync always

                # Drain setup-SET invalidations. BCAST broadcasts them
                # asynchronously in beforeSleep, so poll until quiet instead of
                # using a racy fixed wait.
                set tracker_fd [$tracker channel]
                fconfigure $tracker_fd -blocking 0
                set quiet 0
                for {set i 0} {$i < 100} {incr i} {
                    if {[read $tracker_fd] eq ""} {
                        if {[incr quiet] >= 3} break
                    } else {
                        set quiet 0
                    }
                    after 20
                }
                fconfigure $tracker_fd -blocking 1

                pause_provider

                set writer [valkey_deferring_client -1]
                $writer client reply off
                $writer flushdb

                after 100

                fconfigure $tracker_fd -blocking 0
                set early_inval [read $tracker_fd]
                fconfigure $tracker_fd -blocking 1
                assert_equal "" $early_inval

                # Unblock — this releases the held flush invalidation
                unblock_with_provider

                # The tracking client should now receive an invalidation
                # For FLUSHDB, the invalidation message contains NULL to indicate all keys
                # Use a polling read with timeout to avoid hanging if message doesn't arrive
                set inval_msg ""
                set got_inval 0
                fconfigure $tracker_fd -blocking 0
                for {set i 0} {$i < 50} {incr i} {
                    append inval_msg [read $tracker_fd]
                    if {[string match "*invalidate*" $inval_msg]} {
                        set got_inval 1
                        break
                    }
                    after 100
                }
                fconfigure $tracker_fd -blocking 1
                if {!$got_inval} {
                    fail "Flush invalidation message not received within timeout"
                }
                assert_match "*invalidate*" $inval_msg

                $tracker CLIENT TRACKING off
                $tracker read ;# consume reply
                $tracker close
                $writer close
            }

            # ==================== Keyspace notifications (held until durable) ====================

            test "($provider_mode) Keyspace notification is deferred until provider acks" {
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                $primary config set notify-keyspace-events KA

                set rd1 [valkey_deferring_client -1]
                assert_equal {1} [psubscribe $rd1 "__keyspace@*__:*"]

                pause_provider

                set writer [valkey_deferring_client -1]
                $writer client reply off
                $writer set durable:keyspace-deferred-key val

                after 100

                set rd1_fd [$rd1 channel]
                fconfigure $rd1_fd -blocking 0
                set early_notif [read $rd1_fd]
                fconfigure $rd1_fd -blocking 1
                assert_equal "" $early_notif

                unblock_with_provider

                set notif_msg [$rd1 read]
                assert_match "*set*" $notif_msg

                $rd1 close
                $writer close
                $primary config set notify-keyspace-events ""
            }

            test "($provider_mode) Keyspace notification fires immediately when sync replication disabled" {
                $primary config set appendfsync everysec
                $primary config set notify-keyspace-events KA

                set rd1 [valkey_deferring_client -1]
                assert_equal {1} [psubscribe $rd1 *]
                $primary set foo bar
                assert_match "*set*" [$rd1 read]
                $rd1 close

                $primary config set notify-keyspace-events ""
                $primary config set appendfsync always
            }

            # ==================== Client tracking invalidation (reply blocking off) ====================

            test "($provider_mode) Key invalidation fires immediately when sync replication disabled" {
                $primary config set appendfsync everysec

                set tracker [valkey_deferring_client -1]
                $tracker HELLO 3
                $tracker read ;# consume HELLO reply
                $tracker CLIENT TRACKING on
                $tracker read ;# consume TRACKING reply

                $primary set durable:track-nodefer original

                $tracker GET durable:track-nodefer
                $tracker read ;# consume "original" — key is now tracked

                $primary set durable:track-nodefer changed

                set inval_msg [$tracker read]
                assert_match "*durable:track-nodefer*" $inval_msg

                $tracker CLIENT TRACKING off
                $tracker read ;# consume reply
                $tracker close

                $primary config set appendfsync always
            }

            # ==================== Durability provider edge cases ====================

            test "($provider_mode) Pause unknown provider returns error" {
                catch {$primary DEBUG reply-blocking-pause nonexistent} err
                assert_match "*No such reply-blocking provider*" $err
            }

            test "($provider_mode) Resume unknown provider returns error" {
                catch {$primary DEBUG reply-blocking-resume nonexistent} err
                assert_match "*No such reply-blocking provider*" $err
            }

            test "($provider_mode) Double pause is idempotent - writes still block" {
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                $primary DEBUG reply-blocking-pause aof
                $primary DEBUG reply-blocking-pause aof

                set rd [valkey_deferring_client -1]
                $rd set durable:double-pause-key val

                set fd [$rd channel]
                fconfigure $fd -blocking 0
                set early_reply [read $fd]
                fconfigure $fd -blocking 1
                assert_equal "" $early_reply

                $primary DEBUG reply-blocking-resume aof
                $primary ping

                assert_equal "OK" [$rd read]
                $rd close
            }

            test "($provider_mode) Resume while not paused is harmless" {
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                assert_equal "OK" [$primary DEBUG reply-blocking-resume aof]

                set rd [valkey_deferring_client -1]
                $rd set durable:resume-noop-key val
                assert_equal "OK" [$rd read]
                $rd close
            }

            test "($provider_mode) Multiple writes while paused all unblock on resume" {
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                pause_provider

                set rd [valkey_deferring_client -1]
                $rd set durable:multi-write-1 val1
                $rd set durable:multi-write-2 val2
                $rd set durable:multi-write-3 val3

                set fd [$rd channel]
                fconfigure $fd -blocking 0
                set early_reply [read $fd]
                fconfigure $fd -blocking 1
                assert_equal "" $early_reply

                unblock_with_provider

                assert_equal "OK" [$rd read]
                assert_equal "OK" [$rd read]
                assert_equal "OK" [$rd read]
                $rd close
            }

            # ==================== Failover tests ====================

            test "($provider_mode) Failover disconnects clients waiting for ack" {
                $replica flushall
                assert_equal "always" [lindex [$primary config get appendfsync] 1]

                pause_provider

                set rd [valkey_deferring_client -1]
                $rd client setname durability-waiter
                $rd read
                $rd set durable:failover value

                set fd [$rd channel]
                fconfigure $fd -blocking 0
                set early_reply [read $fd]
                assert_equal "" $early_reply
                fconfigure $fd -blocking 1

                set before [getInfoProperty [$primary info debug] reply_blocking_clients_disconnected_before_unblocking]
                $primary replicaof $replica_host $replica_port

                catch {$rd read} err
                assert_match {*I/O error*} $err
                # Counted once when the role changed, not again on the deferred free.
                # (PING would be refused: the demoted node has writes that are not durable.)
                $primary info server
                assert_equal [expr {$before + 1}] [getInfoProperty [$primary info debug] reply_blocking_clients_disconnected_before_unblocking]
            }

        }
    }
}

# ==================== Lifecycle regressions ====================
# Each block starts its own server because the scenarios change roles or
# toggle the feature at runtime.

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes}} {
    test "REPLICAOF from a client whose own reply is held does not crash" {
        r set warm 1
        r DEBUG reply-blocking-pause aof

        # The SET reply is held waiting for the fsync; the same connection then
        # demotes the node, which frees every client on clients_waiting_ack
        # while this client's command is still executing.
        set rd [valkey_deferring_client]
        $rd set held:key value
        set fd [$rd channel]
        fconfigure $fd -blocking 0
        assert_equal "" [read $fd]
        fconfigure $fd -blocking 1
        set before [getInfoProperty [r info debug] reply_blocking_clients_disconnected_before_unblocking]
        $rd replicaof 127.0.0.1 1

        # The held client is disconnected, the server survives and is a replica.
        catch {$rd read} err
        assert_match {*I/O error*} $err
        # Alive, and refusing commands while its held write is not durable.
        catch {r ping} err
        assert_match {MASTERDOWN*not durable*} $err
        assert_equal slave [lindex [r role] 0]
        $rd close
        # Counted once when the role changed, not again on the deferred free.
        assert_equal [expr {$before + 1}] [getInfoProperty [r info debug] reply_blocking_clients_disconnected_before_unblocking]

        r replicaof no one
        r DEBUG reply-blocking-resume aof
    }

    test "Client disconnected by a role change is not re-armed when the node is promoted again" {
        r DEBUG reply-blocking-pause aof

        # The SET reply is held. The transaction demotes the node (which
        # schedules this client for close), promotes it again and writes: the
        # write must not put the dying client back on clients_waiting_ack.
        set rd [valkey_deferring_client]
        $rd set held:key value
        wait_for_condition 50 100 {
            [getInfoProperty [r info debug] reply_blocking_clients_waiting_ack] == 1
        } else {
            fail "SET reply was not held"
        }
        set before [getInfoProperty [r info debug] reply_blocking_clients_disconnected_before_unblocking]

        $rd multi
        $rd replicaof 127.0.0.1 1
        $rd replicaof no one
        $rd set held:again value
        $rd exec

        catch {$rd read} err
        assert_match {*I/O error*} $err
        $rd close
        assert_equal master [lindex [r role] 0]
        r ping
        assert_equal [expr {$before + 1}] [getInfoProperty [r info debug] reply_blocking_clients_disconnected_before_unblocking]
        assert_equal 0 [getInfoProperty [r info debug] reply_blocking_clients_waiting_ack]

        r DEBUG reply-blocking-resume aof
    } undefined {logreqres:skip} ;# The client is closed mid-EXEC, so its EXEC reply is truncated in the req-res log.
}

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes repl-diskless-load disabled}} {
    set node [srv 0 client]
    start_server {tags {"repl"}} {
        set other [srv 0 client]
        set other_host [srv 0 host]
        set other_port [srv 0 port]

        # Read on a fresh connection and fail if the reply does not arrive.
        proc assert_read_not_held {client db cmd expected} {
            set rd [valkey_deferring_client -1]
            $rd select $db
            assert_equal OK [$rd read]
            $rd {*}$cmd
            set fd [$rd channel]
            fconfigure $fd -blocking 0
            set got ""
            wait_for_condition 50 20 {
                [string length [append got [read $fd]]] > 0
            } else {
                fconfigure $fd -blocking 1
                $rd close
                fail "'$cmd' in db $db was held after the full sync"
            }
            fconfigure $fd -blocking 1
            set got [string map [list "_\r\n" "\$-1\r\n"] $got]
            assert_equal $expected $got
            $rd close
        }

        test "Tracking of not-yet-durable writes does not survive a full sync" {
            # Push this node's offset well past the other node's, so the stale
            # offsets would stay ahead of the new history after the resync.
            for {set i 0} {$i < 200} {incr i} {
                $node set rb:filler:$i [string repeat x 1000]
            }

            $node debug reply-blocking-pause aof
            set rd_key [valkey_deferring_client -1]
            $rd_key select 9
            assert_equal OK [$rd_key read]
            $rd_key set rb:stale v
            set rd_db [valkey_deferring_client -1]
            $rd_db select 10
            assert_equal OK [$rd_db read]
            $rd_db flushdb
            wait_for_condition 50 100 {
                [getInfoProperty [$node info debug] reply_blocking_clients_waiting_ack] == 2
            } else {
                fail "writes were not held"
            }

            # Demote: a full, disk-based sync replaces the dataset.
            $node replicaof $other_host $other_port
            wait_for_condition 100 100 {
                [string match {*master_link_status:up*} [$node info replication]]
            } else {
                fail "full sync did not complete"
            }
            catch {$rd_key read}
            catch {$rd_db read}
            $rd_key close
            $rd_db close
            $node debug reply-blocking-resume aof

            # Promote again. Nothing from the old dataset may hold reads.
            $node replicaof no one
            assert_equal 0 [getInfoProperty [$node info debug] reply_blocking_uncommitted_keys]
            assert_read_not_held $node 9 {get rb:stale} "\$-1\r\n"
            assert_read_not_held $node 10 {get rb:other} "\$-1\r\n"
        }
    }
}

start_server {tags {"repl durability external:skip"} overrides {appendonly no appendfsync always bio-aof-offload-enabled yes save ""}} {
    test "Replies are held while the initial AOF rewrite after enabling appendonly runs" {
        # Until the rewrite completes, fsyncs go to an INCR file the manifest
        # does not reference yet, so a write is not durable before then.
        r debug populate 1000
        r config set rdb-key-save-delay 2000
        r config set appendonly yes
        assert_equal 1 [getInfoProperty [r info persistence] aof_rewrite_in_progress]

        set rd [valkey_deferring_client]
        $rd set rewrite:key v
        after 300
        assert_equal 1 [getInfoProperty [r info persistence] aof_rewrite_in_progress]
        set fd [$rd channel]
        fconfigure $fd -blocking 0
        assert_equal "" [read $fd]
        fconfigure $fd -blocking 1

        # The child keeps the delay it forked with (~2s for 1000 keys, but
        # sleeps run much longer on a loaded macOS runner, up to ~16s seen).
        wait_for_condition 300 100 {
            [getInfoProperty [r info persistence] aof_rewrite_in_progress] == 0
        } else {
            fail "AOF rewrite did not finish"
        }
        assert_equal OK [$rd read]
        $rd close
        r config set rdb-key-save-delay 0
    }
}

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes notify-keyspace-events KEA}} {
    # A tracking client caches the key, a subscriber listens for its events, and a
    # writer modifies it with the AOF paused and then disconnects, so nothing but
    # the held messages can deliver the invalidation and the event.
    proc setup_deferred_tasks {key} {
        set tracker [valkey_deferring_client]
        $tracker HELLO 3
        $tracker read
        $tracker CLIENT TRACKING on
        $tracker read
        r set $key original
        $tracker GET $key
        assert_equal original [$tracker read]

        set sub [valkey_deferring_client]
        $sub subscribe __keyspace@9__:$key
        $sub read

        r DEBUG reply-blocking-pause aof
        set writer [valkey_deferring_client]
        $writer set $key modified
        # The writer's reply, the tracker's invalidation and the subscriber's
        # event are all held.
        wait_for_condition 50 100 {
            [getInfoProperty [r info debug] reply_blocking_clients_waiting_ack] == 3
        } else {
            fail "write was not held"
        }
        $writer close
        wait_for_condition 50 100 {
            [getInfoProperty [r info debug] reply_blocking_clients_waiting_ack] == 2
        } else {
            fail "writer was not freed"
        }
        return [list $tracker $sub]
    }

    # True if the client receives a message matching pattern within ~1s.
    proc received {client pattern} {
        set fd [$client channel]
        fconfigure $fd -blocking 0
        set got ""
        for {set i 0} {$i < 50} {incr i} {
            append got [read $fd]
            if {[string match $pattern $got]} break
            after 20
        }
        fconfigure $fd -blocking 1
        return [string match $pattern $got]
    }

    foreach {name disable enable} {
        "appendfsync everysec" {config set appendfsync everysec} {config set appendfsync always}
        "bio-aof-offload-enabled no" {config set bio-aof-offload-enabled no} {config set bio-aof-offload-enabled yes}
    } {
        test "Turning reply blocking off ($name) delivers deferred invalidations and events" {
            lassign [setup_deferred_tasks rb:task:off] tracker sub
            assert_equal 0 [received $tracker *rb:task:off*]

            r {*}$disable
            assert_equal 1 [received $tracker *invalidate*rb:task:off*]
            assert_equal 1 [received $sub *message*rb:task:off*set*]

            $tracker close
            $sub close
            r DEBUG reply-blocking-resume aof
            r {*}$enable
        }
    }

    test "Demotion disconnects a tracker and a subscriber whose messages are held for writes not known durable" {
        lassign [setup_deferred_tasks rb:task:demote] tracker sub

        r replicaof 127.0.0.1 1
        # The invalidation is held in the tracker's output like a reply, so the
        # tracker is disconnected with the other held clients. A client-side
        # cache must drop its keys when the connection is lost, so it is not
        # left stale.
        set fd [$tracker channel]
        fconfigure $fd -blocking 0
        wait_for_condition 50 100 {
            [catch {read $fd} data] || [eof $fd]
        } else {
            fail "the tracker was not disconnected"
        }
        # The write may not survive: its event, held in the subscriber's
        # output, is never sent, and the subscriber is disconnected too.
        set fd [$sub channel]
        fconfigure $fd -blocking 0
        set got ""
        wait_for_condition 50 100 {
            [catch {append got [read $fd]}] || [eof $fd]
        } else {
            fail "the subscriber was not disconnected"
        }
        assert_no_match *rb:task:demote*set* $got

        r replicaof no one
        r DEBUG reply-blocking-resume aof
        catch {$tracker close}
        catch {$sub close}
    }
}

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes loglevel debug}} {
    test "A held write with a MONITOR client and debug logging does not crash" {
        # The monitor is held on the write's offset too, and it has no command
        # of its own, which the debug log of the hold must tolerate.
        set mon [valkey_deferring_client]
        $mon monitor
        assert_equal OK [$mon read]
        r set rb:monitor:debug v
        assert_match {*rb:monitor:debug*} [$mon read]
        assert_equal PONG [r ping]
        $mon close
    }
}

start_server {tags {"repl durability external:skip"}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]
    $primary debug populate 2000
    start_server {overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes repl-diskless-load disabled loading-process-events-interval-bytes 1024 key-load-delay 500}} {
        set replica [srv 0 client]
        set replica_host [srv 0 host]
        set replica_port [srv 0 port]

        test "A client that connected while the AOF was off for a sync load can FLUSHDB after promotion" {
            # The replica stops its AOF to load the primary's RDB and restarts it
            # afterwards. A client that connects during the load is created while
            # reply blocking is off, so it has no per-client reply-blocking state.
            $replica replicaof $primary_host $primary_port
            wait_for_condition 100 50 {
                [getInfoProperty [$replica info persistence] loading] == 1
            } else {
                fail "replica did not start loading the sync RDB"
            }
            assert_equal 0 [getInfoProperty [$replica info persistence] aof_enabled]
            # Connect without sending anything (no SELECT) while loading; works
            # with TLS too.
            set rc [valkey $replica_host $replica_port 1 $::tls]

            $replica config set key-load-delay 0
            wait_for_condition 100 100 {
                [string match {*master_link_status:up*} [$replica info replication]]
            } else {
                fail "sync did not complete"
            }
            $replica replicaof no one

            # The client's reply-blocking state must be initialized on demand
            # before this reply is held.
            $rc flushdb sync
            set fd [$rc channel]
            fconfigure $fd -blocking 0
            set got ""
            wait_for_condition 50 20 {
                [string match "*\r\n" [append got [read $fd]]]
            } else {
                fail "no reply from the promoted replica"
            }
            fconfigure $fd -blocking 1
            $rc close
            assert_equal "+OK\r\n" $got
            assert_equal PONG [$replica ping]
        }
    }
}

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes forkless-infrastructure-enabled yes forkless-policy prefer-forkless repl-diskless-sync yes repl-diskless-sync-delay 0 save ""}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]
    start_server {} {
        set replica [srv 0 client]

        test "Forkless sync holds back the EOF marker until the writes it carries are durable" {
            # A forkless socket sync inlines writes made during the sync into
            # the RDB stream, and the RDB's repl-offset covers everything up to
            # the end of the keyspace scan. The replica must not finish loading
            # it while that offset is not durable on the primary.
            $primary debug populate 1000
            $primary debug reply-blocking-pause aof
            set writer [valkey_deferring_client -1]
            $writer set rb:forkless:dirty v
            wait_for_condition 50 100 {
                [getInfoProperty [$primary info debug] reply_blocking_clients_waiting_ack] == 1
            } else {
                fail "write was not held"
            }

            $replica replicaof $primary_host $primary_port
            wait_for_log_messages -1 {"*method: forkless*"} 0 100 50
            after 1000
            assert_match {*master_link_status:down*} [$replica info replication]

            $primary debug reply-blocking-resume aof
            wait_for_condition 100 100 {
                [string match {*master_link_status:up*} [$replica info replication]]
            } else {
                fail "forkless sync did not complete once the writes were durable"
            }
            assert_equal OK [$writer read]
            $writer close
            wait_for_ofs_sync $primary $replica
            assert_equal v [$replica get rb:forkless:dirty]
        }
    }
}

start_server {tags {"repl durability external:skip"} overrides {appendonly no}} {
    test "Enabling reply blocking at runtime initializes fake clients created earlier" {
        # A Lua write pools a module temp client with no reply-blocking state.
        assert_equal 1 [r eval {redis.call('set', 'k1', 'v') return 1} 0]

        r config set appendfsync always
        r config set bio-aof-offload-enabled yes
        r config set appendonly yes
        wait_for_condition 100 50 {
            [s aof_rewrite_in_progress] == 0 && [s aof_rewrite_scheduled] == 0
        } else {
            fail "AOF rewrite did not finish"
        }

        # The next script write reuses the pooled client.
        assert_equal 1 [r eval {redis.call('set', 'k2', 'v') return 1} 0]
        assert_equal v [r get k2]
        assert_equal 1 [r eval {redis.call('hset', 'h', 'f', 'v') return 1} 0]
        assert_equal PONG [r ping]
    }
}

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes forkless-infrastructure-enabled yes save ""}} {
    test "Forkless consistent save with in-place writes under reply blocking" {
        r hset h f 0
        r debug populate 2000
        r config set rdb-key-save-delay 1000
        r config set forkless-policy prefer-forkless
        r bgsave
        assert_equal 1 [s rdb_bgsave_in_progress]
        assert_equal forkless [s rdb_current_bgsave_type]

        # In-place writes to an existing key must reach the background
        # iterator's modification bookkeeping even though the tracking
        # invalidation is held by reply blocking.
        r hset h f 1
        r hset h f 2
        assert_equal 2 [r hget h f]

        r config set rdb-key-save-delay 0
        waitForBgsave r
        assert_equal ok [s rdb_last_bgsave_status]

        # The snapshot holds the value from before the writes.
        r debug reload nosave
        assert_equal 0 [r hget h f]
    }
}

# ==================== Tracking edge cases ====================
# Writes are tracked in signalModifiedKey() whatever their origin and stamped
# with the replication offset once their execution unit has been propagated;
# reads are tracked in lookupKey() and through the command's key specs. Each
# test checks that a reply is held while the AOF provider is paused and is
# released once it resumes. Replies are read raw (RESP2) with a deadline so a
# reply that is wrongly held fails the test instead of hanging it.

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes}} {
    proc rb_waiting_ack {} {
        getInfoProperty [r info debug] reply_blocking_clients_waiting_ack
    }

    # Resume the provider and wait until every held reply is released and every
    # uncommitted key is drained: a placeholder offset that was never stamped
    # would stay behind and fail here.
    proc rb_resume {} {
        r DEBUG reply-blocking-resume aof
        wait_for_condition 100 20 {
            [r ping] eq {PONG} && [rb_waiting_ack] == 0 &&
            [getInfoProperty [r info debug] reply_blocking_uncommitted_keys] == 0
        } else {
            fail "held replies or uncommitted keys were not released"
        }
    }

    # Start from an empty, durable keyspace, run the setup body with the
    # provider running, then pause the provider.
    proc rb_prepare {body} {
        rb_resume
        r flushall
        uplevel 1 $body
        rb_resume
        r DEBUG reply-blocking-pause aof
    }

    proc rb_client {{db 9}} {
        set rd [valkey_deferring_client]
        if {$db != 9} {
            $rd select $db
            assert_equal OK [$rd read]
        }
        return $rd
    }

    # Read whatever reply bytes arrive within the deadline, never blocking.
    proc rb_raw_reply {rd {timeout_ms 2000}} {
        set fd [$rd channel]
        fconfigure $fd -blocking 0
        set data ""
        set deadline [expr {[clock milliseconds] + $timeout_ms}]
        while {[clock milliseconds] < $deadline} {
            append data [read $fd]
            if {[string match "*\r\n" $data]} break
            after 10
        }
        fconfigure $fd -blocking 1
        return [rb_resp2 $data]
    }

    # Map the RESP3 encodings these tests can see to RESP2, so raw replies
    # compare the same in --force-resp3 runs.
    proc rb_resp2 {data} {
        return [string map [list "_\r\n" "\$-1\r\n"] $data]
    }

    # The command sent on rd is held: wait until n clients wait for the ack
    # (so it has been processed), then check nothing was sent.
    proc rb_assert_held {rd n} {
        wait_for_condition 50 20 {
            [rb_waiting_ack] >= $n
        } else {
            fail "reply was not held: [rb_raw_reply $rd 100]"
        }
        assert_equal "" [rb_raw_reply $rd 50]
    }

    # Send MULTI, queue each command, then EXEC (whose reply is not read).
    proc rb_queue {rd args} {
        $rd multi
        assert_equal OK [$rd read]
        foreach cmd $args {
            $rd {*}$cmd
            assert_equal QUEUED [$rd read]
        }
        $rd exec
    }

    test "MGET of a lazily expired key and a dirty key is held" {
        rb_prepare {
            r debug set-active-expire 0
            r set k1 v
            r pexpire k1 1
            r set k2 old
            after 10
        }
        set w [rb_client]
        $w set k2 dirty
        rb_assert_held $w 1
        # Lazily expiring k1 propagates a DEL, which must still run the read check.
        set rd [rb_client]
        $rd mget k1 k2
        rb_assert_held $rd 2
        # Control: a read of a clean key is not held.
        set c [rb_client]
        $c get k3
        assert_equal "\$-1\r\n" [rb_raw_reply $c]

        rb_resume
        assert_equal "+OK\r\n" [rb_raw_reply $w]
        assert_equal "*2\r\n\$-1\r\n\$5\r\ndirty\r\n" [rb_raw_reply $rd]
        r debug set-active-expire 1
    }

    test "MULTI/EXEC: SET then GET of the same key holds EXEC and later readers" {
        rb_prepare {}
        set rd [rb_client]
        rb_queue $rd {set mk v} {get mk}
        rb_assert_held $rd 1
        set r2 [rb_client]
        $r2 get mk
        rb_assert_held $r2 2

        rb_resume
        assert_equal "*2\r\n+OK\r\n\$1\r\nv\r\n" [rb_raw_reply $rd]
        assert_equal "\$1\r\nv\r\n" [rb_raw_reply $r2]
    }

    test "MULTI/EXEC: keys written in a transaction hold reads in later commands" {
        rb_prepare {r set clean c}
        set rd [rb_client]
        rb_queue $rd {set tk1 v} {incr tk2}
        rb_assert_held $rd 1
        set r1 [rb_client]
        $r1 get tk1
        rb_assert_held $r1 2
        set r2 [rb_client]
        $r2 get tk2
        rb_assert_held $r2 3
        set c [rb_client]
        $c get clean
        assert_equal "\$1\r\nc\r\n" [rb_raw_reply $c]

        rb_resume
        assert_equal "*2\r\n+OK\r\n:1\r\n" [rb_raw_reply $rd]
        assert_equal "\$1\r\nv\r\n" [rb_raw_reply $r1]
        assert_equal "\$1\r\n1\r\n" [rb_raw_reply $r2]
    }

    test "MULTI/EXEC: SWAPDB holds reads in both databases" {
        rb_prepare {
            r set a v9
            r select 10
            r set a v10
            r select 11
            r set other o
            r select 9
        }
        set rd [rb_client]
        rb_queue $rd {set before x} {swapdb 9 10} {set after y}
        rb_assert_held $rd 1
        set r9 [rb_client]
        $r9 get a
        rb_assert_held $r9 2
        set r10 [rb_client 10]
        $r10 get a
        rb_assert_held $r10 3
        # 'before' was written in db 9, then moved to db 10 by the swap.
        set rbefore [rb_client 10]
        $rbefore get before
        rb_assert_held $rbefore 4
        set c [rb_client 11]
        $c get other
        assert_equal "\$1\r\no\r\n" [rb_raw_reply $c]

        rb_resume
        assert_equal "*3\r\n+OK\r\n+OK\r\n+OK\r\n" [rb_raw_reply $rd]
        assert_equal "\$3\r\nv10\r\n" [rb_raw_reply $r9]
        assert_equal "\$2\r\nv9\r\n" [rb_raw_reply $r10]
        assert_equal "\$1\r\nx\r\n" [rb_raw_reply $rbefore]

        # Once durable, neither database stays dirty.
        r DEBUG reply-blocking-pause aof
        set r9 [rb_client]
        $r9 get a
        assert_equal "\$3\r\nv10\r\n" [rb_raw_reply $r9]
        set r10 [rb_client 10]
        $r10 get a
        assert_equal "\$2\r\nv9\r\n" [rb_raw_reply $r10]
    }

    test "MULTI/EXEC: FLUSHALL holds reads in every database" {
        rb_prepare {
            r set x 1
            r select 10
            r set y 1
            r select 9
        }
        set rd [rb_client]
        rb_queue $rd {set pre 1} {flushall} {set post 1}
        rb_assert_held $rd 1
        set rx [rb_client]
        $rx get x
        rb_assert_held $rx 2
        set ry [rb_client 10]
        $ry get y
        rb_assert_held $ry 3
        set rp [rb_client]
        $rp get post
        rb_assert_held $rp 4

        rb_resume
        assert_equal "*3\r\n+OK\r\n+OK\r\n+OK\r\n" [rb_raw_reply $rd]
        assert_equal "\$-1\r\n" [rb_raw_reply $rx]
        assert_equal "\$-1\r\n" [rb_raw_reply $ry]
        assert_equal "\$1\r\n1\r\n" [rb_raw_reply $rp]

        # Once durable, no database stays dirty.
        r DEBUG reply-blocking-pause aof
        set c [rb_client 10]
        $c get y
        assert_equal "\$-1\r\n" [rb_raw_reply $c]
    }

    test "MULTI/EXEC: lazy expiry inside a transaction holds EXEC and later readers" {
        rb_prepare {
            r debug set-active-expire 0
            r set e1 v
            r pexpire e1 1
            r set e2 clean
            after 10
        }
        set rd [rb_client]
        rb_queue $rd {get e1} {get e2}
        rb_assert_held $rd 1
        set re [rb_client]
        $re exists e1
        rb_assert_held $re 2

        rb_resume
        assert_equal "*2\r\n\$-1\r\n\$5\r\nclean\r\n" [rb_raw_reply $rd]
        assert_equal ":0\r\n" [rb_raw_reply $re]
        r debug set-active-expire 1
    }

    test "EVAL: keys built inside the script, not declared in KEYS, are tracked" {
        rb_prepare {}
        set rd [rb_client]
        $rd eval {redis.call('set', ARGV[1], 'v'); redis.call('set', 'lit:' .. ARGV[1], 'w'); return 1} 0 evk
        rb_assert_held $rd 1
        set r1 [rb_client]
        $r1 get evk
        rb_assert_held $r1 2
        set r2 [rb_client]
        $r2 get lit:evk
        rb_assert_held $r2 3

        rb_resume
        assert_equal ":1\r\n" [rb_raw_reply $rd]
        assert_equal "\$1\r\nv\r\n" [rb_raw_reply $r1]
        assert_equal "\$1\r\nw\r\n" [rb_raw_reply $r2]
    }

    test "RENAME and RENAMENX hold reads of both source and destination" {
        rb_prepare {
            r set src v
            r set src2 v2
        }
        set a [rb_client]
        $a rename src dst
        rb_assert_held $a 1
        set b [rb_client]
        $b renamenx src2 dst2
        rb_assert_held $b 2
        set n 2
        set readers {}
        foreach k {src dst src2 dst2} {
            set c [rb_client]
            $c exists $k
            rb_assert_held $c [incr n]
            lappend readers $c
        }

        rb_resume
        assert_equal "+OK\r\n" [rb_raw_reply $a]
        assert_equal ":1\r\n" [rb_raw_reply $b]
        foreach c $readers expected [list ":0\r\n" ":1\r\n" ":0\r\n" ":1\r\n"] {
            assert_equal $expected [rb_raw_reply $c]
        }
    }

    test "COPY to another database holds reads of the destination, also when it fails" {
        rb_prepare {
            r set cs v
            r set cs2 v2
        }
        set a [rb_client]
        $a copy cs cd db 10
        rb_assert_held $a 1
        set b [rb_client 10]
        $b get cd
        rb_assert_held $b 2
        # The destination of this COPY exists and is dirty: the COPY fails and
        # propagates nothing, but its reply depends on that write.
        set w [rb_client 10]
        $w set cd2 dirty
        rb_assert_held $w 3
        set f [rb_client]
        $f copy cs2 cd2 db 10
        rb_assert_held $f 4

        rb_resume
        assert_equal ":1\r\n" [rb_raw_reply $a]
        assert_equal "\$1\r\nv\r\n" [rb_raw_reply $b]
        assert_equal "+OK\r\n" [rb_raw_reply $w]
        assert_equal ":0\r\n" [rb_raw_reply $f]
    }

    test "MOVE holds reads in both databases, also when it fails" {
        rb_prepare {
            r set mk v
            r set mk2 v2
        }
        set a [rb_client]
        $a move mk 10
        rb_assert_held $a 1
        set b [rb_client 10]
        $b get mk
        rb_assert_held $b 2
        set c [rb_client]
        $c exists mk
        rb_assert_held $c 3
        # The key exists, dirty, in the destination: the MOVE fails.
        set w [rb_client 10]
        $w set mk2 dirty
        rb_assert_held $w 4
        set f [rb_client]
        $f move mk2 10
        rb_assert_held $f 5

        rb_resume
        assert_equal ":1\r\n" [rb_raw_reply $a]
        assert_equal "\$1\r\nv\r\n" [rb_raw_reply $b]
        assert_equal ":0\r\n" [rb_raw_reply $c]
        assert_equal "+OK\r\n" [rb_raw_reply $w]
        assert_equal ":0\r\n" [rb_raw_reply $f]
    }

    test "SORT ... STORE holds reads of the destination" {
        rb_prepare {r rpush l 3 1 2}
        set a [rb_client]
        $a sort l store out
        rb_assert_held $a 1
        set b [rb_client]
        $b lrange out 0 -1
        rb_assert_held $b 2

        rb_resume
        assert_equal ":3\r\n" [rb_raw_reply $a]
        assert_equal "*3\r\n\$1\r\n1\r\n\$1\r\n2\r\n\$1\r\n3\r\n" [rb_raw_reply $b]
    }

    test "SORT ... BY/GET reading a dirty key outside the key specs is held" {
        rb_prepare {
            r rpush l2 1 2
            r set obj_1 a
            r set obj_2 b
            r set wt_1 1
            r set wt_2 2
        }
        set w [rb_client]
        $w set obj_1 dirty
        rb_assert_held $w 1
        set g [rb_client]
        $g sort l2 get obj_*
        rb_assert_held $g 2
        set w2 [rb_client]
        $w2 set wt_2 0
        rb_assert_held $w2 3
        set by [rb_client]
        $by sort l2 by wt_*
        rb_assert_held $by 4
        # Control: sorting the clean list alone is not held.
        set c [rb_client]
        $c sort l2
        assert_equal "*2\r\n\$1\r\n1\r\n\$1\r\n2\r\n" [rb_raw_reply $c]

        rb_resume
        assert_equal "*2\r\n\$5\r\ndirty\r\n\$1\r\nb\r\n" [rb_raw_reply $g]
        assert_equal "*2\r\n\$1\r\n2\r\n\$1\r\n1\r\n" [rb_raw_reply $by]
    }

    test "A blocking command served by a later write is held, and so are reads of its destination" {
        rb_prepare {}
        set b [rb_client]
        $b blmove bsrc bdst left right 0
        wait_for_blocked_clients_count 1
        set p [rb_client]
        $p lpush bsrc x
        rb_assert_held $p 1
        # The BLMOVE runs inside an execution unit of its own and is held at
        # the offset its LMOVE gets once that unit propagates.
        rb_assert_held $b 2
        set c [rb_client]
        $c lrange bdst 0 -1
        rb_assert_held $c 3

        rb_resume
        assert_equal ":1\r\n" [rb_raw_reply $p]
        assert_equal "\$1\r\nx\r\n" [rb_raw_reply $b]
        assert_equal "*1\r\n\$1\r\nx\r\n" [rb_raw_reply $c]
    }

    test "A blocking command woken by a write that propagates nothing is held until its own write is durable" {
        rb_prepare {}
        set b [rb_client]
        $b blmove bsrc2 bdst2 left right 0
        wait_for_blocked_clients_count 1
        # The waking LPUSH replicates nothing, so the source key carries no
        # offset that is not durable yet. The BLMOVE's own LMOVE does.
        assert_equal 1 [r eval {
            redis.set_repl(redis.REPL_NONE)
            return redis.call('lpush', KEYS[1], 'x')
        } 1 bsrc2]
        rb_assert_held $b 1
        rb_resume
        assert_equal "\$1\r\nx\r\n" [rb_raw_reply $b]
    }

    test "A key evicted by maxmemory holds later reads until the eviction is durable" {
        rb_prepare {r set ev [string repeat x 200000]}
        r config set maxmemory-policy allkeys-random
        set before [s evicted_keys]
        r config set maxmemory [expr {[s used_memory] - 100000}]
        wait_for_condition 50 20 {
            [s evicted_keys] > $before
        } else {
            fail "key was not evicted"
        }
        r config set maxmemory 0
        r config set maxmemory-policy noeviction
        set rd [rb_client]
        $rd get ev
        rb_assert_held $rd 1

        rb_resume
        assert_equal "\$-1\r\n" [rb_raw_reply $rd]
    }

    test "HMGET of a lazily expired field and a dirty field is held" {
        rb_prepare {
            r debug set-active-expire 0
            r hset h f1 v1 f2 old
            r hpexpire h 200 fields 1 f1
        }
        set w [rb_client]
        $w hset h f2 dirty
        rb_assert_held $w 1
        after 250
        set rd [rb_client]
        $rd hmget h f1 f2
        rb_assert_held $rd 2

        rb_resume
        assert_equal ":0\r\n" [rb_raw_reply $w]
        assert_equal "*2\r\n\$-1\r\n\$5\r\ndirty\r\n" [rb_raw_reply $rd]
        r debug set-active-expire 1
    }

    test "SET ... GET, GETDEL and GETEX hold the writer and later readers" {
        rb_prepare {
            r set g1 old
            r set g2 v
            r set g3 v
            r set g4 v
        }
        set a [rb_client]
        $a set g1 new get
        rb_assert_held $a 1
        set b [rb_client]
        $b getdel g2
        rb_assert_held $b 2
        set c [rb_client]
        $c getex g3 ex 100
        rb_assert_held $c 3
        set r1 [rb_client]
        $r1 get g1
        rb_assert_held $r1 4
        set r2 [rb_client]
        $r2 exists g2
        rb_assert_held $r2 5
        set r3 [rb_client]
        $r3 ttl g3
        rb_assert_held $r3 6
        # Control: GETEX without options writes nothing and g4 is clean.
        set d [rb_client]
        $d getex g4
        assert_equal "\$1\r\nv\r\n" [rb_raw_reply $d]

        rb_resume
        assert_equal "\$3\r\nold\r\n" [rb_raw_reply $a]
        assert_equal "\$1\r\nv\r\n" [rb_raw_reply $b]
        assert_equal "\$1\r\nv\r\n" [rb_raw_reply $c]
        assert_equal "\$3\r\nnew\r\n" [rb_raw_reply $r1]
        assert_equal ":0\r\n" [rb_raw_reply $r2]
        assert_match ":*\r\n" [rb_raw_reply $r3]
    }

    test "DEL of a key whose deletion is not durable yet is held" {
        rb_prepare {r set dk v}
        set w [rb_client]
        $w del dk
        rb_assert_held $w 1
        # Nothing is deleted or propagated and DEL never looks the key up, but
        # its reply depends on the first DEL.
        set a [rb_client]
        $a del dk
        rb_assert_held $a 2

        rb_resume
        assert_equal ":1\r\n" [rb_raw_reply $w]
        assert_equal ":0\r\n" [rb_raw_reply $a]
    }

    test "FUNCTION LOAD inside MULTI holds FCALL from another client" {
        rb_prepare {r function flush}
        set code "#!lua name=rbtest\nserver.register_function('rbfunc', function() return 'hi' end)"
        set a [rb_client]
        rb_queue $a [list function load $code]
        rb_assert_held $a 1
        set b [rb_client]
        $b fcall rbfunc 0
        rb_assert_held $b 2

        rb_resume
        assert_equal "*1\r\n\$6\r\nrbtest\r\n" [rb_raw_reply $a]
        assert_equal "\$2\r\nhi\r\n" [rb_raw_reply $b]

        # Once durable, the function store is clean again.
        r DEBUG reply-blocking-pause aof
        set c [rb_client]
        $c fcall rbfunc 0
        assert_equal "\$2\r\nhi\r\n" [rb_raw_reply $c]
        rb_resume
        r function flush
    }

    test "Commands that read nothing dirty are not held while other data is dirty" {
        rb_prepare {r set clean c}
        set w [rb_client]
        $w set dirty d
        rb_assert_held $w 1

        set c [rb_client]
        $c eval_ro {return redis.call('get', KEYS[1])} 1 clean
        assert_equal "\$1\r\nc\r\n" [rb_raw_reply $c]
        # EVAL_RO is judged by what it reads, not by its declared keys.
        $c eval_ro {return 1} 1 dirty
        assert_equal ":1\r\n" [rb_raw_reply $c]
        set oh [rb_client]
        $oh object help
        assert_match "*ENCODING*" [rb_raw_reply $oh]
        $c ping
        assert_equal "+PONG\r\n" [rb_raw_reply $c]
        # PUBLISH propagates, but is not tracked for reply blocking.
        $c publish rbchannel msg
        assert_equal ":0\r\n" [rb_raw_reply $c]
        $c get clean
        assert_equal "\$1\r\nc\r\n" [rb_raw_reply $c]
        assert_equal 1 [rb_waiting_ack]

        # A read-only script reading the dirty key is held.
        set e [rb_client]
        $e eval_ro {return redis.call('get', KEYS[1])} 1 dirty
        rb_assert_held $e 2

        rb_resume
        assert_equal "+OK\r\n" [rb_raw_reply $w]
        assert_equal "\$1\r\nd\r\n" [rb_raw_reply $e]
    }

    rb_resume
}

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes}} {
    test "Shutdown with reply blocking enabled exits cleanly" {
        # Module unload during shutdown runs before the reply-blocking state is
        # freed, and may trigger post-execution-unit work.
        r set k v
        catch {r shutdown nosave}
        wait_for_log_messages 0 {"*ready to exit, bye bye*"} 0 100 50
        verify_no_log_message 0 "*crashed by signal*" 0
    }
}

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes}} {
    # Run a ~3s busy script that writes, while a MONITOR client with a backlog
    # (so its write handler is installed) is drained, and return what the
    # monitor received during the yield. $during runs once the script yields.
    proc rb_busy_script_with_monitor {mon during} {
        r config set busy-reply-threshold 10
        set big [string repeat x 1000000]
        for {set i 0} {$i < 4} {incr i} { r set rbmon:filler $big }
        r DEBUG reply-blocking-pause aof
        set busy [valkey_deferring_client]
        $busy eval {
            redis.call('set', KEYS[1], 'monitored-write')
            local t = redis.call('time')
            while true do
                local n = redis.call('time')
                if (n[1] - t[1]) * 1000000 + (n[2] - t[2]) > 3000000 then break end
            end
            return 1
        } 1 rbmon:busy
        wait_for_condition 100 20 {
            [catch {r ping} e] == 1 && [string match {BUSY*} $e]
        } else {
            fail "script did not become busy"
        }
        uplevel 1 $during
        set fd [$mon channel]
        fconfigure $fd -blocking 0 -translation binary
        set seen ""
        set deadline [expr {[clock milliseconds] + 2000}]
        while {[clock milliseconds] < $deadline} {
            append seen [read $fd]
            after 5
        }
        fconfigure $fd -blocking 1 -translation auto
        wait_for_condition 200 50 {
            [catch {r ping} e] == 0
        } else {
            fail "busy script did not finish"
        }
        r DEBUG reply-blocking-resume aof
        assert_equal 1 [$busy read]
        $busy close
        r config set busy-reply-threshold 5000
        return $seen
    }

    test "MONITOR with a write handler installed gets no busy-script lines during the yield" {
        set mon [valkey_deferring_client]
        $mon monitor
        assert_equal OK [$mon read]
        set seen [rb_busy_script_with_monitor $mon {}]
        assert_equal -1 [string first "monitored-write" $seen]
        $mon close
        assert_equal PONG [r ping]
    }

    test "A command from the MONITOR client during the yield does not release its hold" {
        set mon [valkey_deferring_client]
        $mon monitor
        assert_equal OK [$mon read]
        set seen [rb_busy_script_with_monitor $mon {$mon client id}]
        assert_equal -1 [string first "monitored-write" $seen]
        $mon close
        assert_equal PONG [r ping]
    }

    test "A transaction that demotes, then one that promotes, does not use a stale reply position" {
        r set rbmulti:big [string repeat y 100000]
        # The promoting transaction queues a SET while still a replica.
        r config set replica-read-only no
        set rd [valkey_deferring_client]
        # The big reply is still queued when EXEC starts, so EXEC records a
        # position inside a reply block that is freed once it is written.
        $rd get rbmulti:big
        $rd multi
        $rd replicaof 127.0.0.1 1
        $rd exec
        assert_equal 100000 [string length [$rd read]]
        assert_equal OK [$rd read]
        assert_equal QUEUED [$rd read]
        assert_equal OK [$rd read]
        assert_equal slave [s role]
        $rd ping
        assert_equal PONG [$rd read]
        # Promote inside a transaction that also writes, so the reply is held.
        $rd multi
        $rd replicaof no one
        $rd set rbmulti:k v
        $rd exec
        assert_equal OK [$rd read]
        assert_equal QUEUED [$rd read]
        assert_equal QUEUED [$rd read]
        assert_equal {OK OK} [$rd read]
        $rd close
        assert_equal master [s role]
        r config set replica-read-only yes
        assert_equal PONG [r ping]
    }
}

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync everysec bio-aof-offload-enabled yes}} {
    test "MONITOR after a read replies when reply blocking is not active (appendfsync everysec)" {
        set rd [valkey_deferring_client]
        $rd get rbev:k
        assert_equal {} [$rd read]
        $rd monitor
        assert_equal OK [$rd read]
        $rd close
    }
}

source tests/support/benchmark.tcl
source tests/support/cli.tcl

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes io-threads 4}} {
    test "MONITOR clients with IO threads under write load do not crash" {
        # Each write records the monitors' positions while their IO writes are
        # in flight; completing those writes outside the IO response queue
        # would trip an assertion.
        set host [srv 0 host]
        set port [srv 0 port]
        set pids {}
        for {set i 0} {$i < 2} {incr i} {
            lappend pids [exec {*}[valkeycli $host $port] monitor > /dev/null 2>@1 &]
        }
        test_defer {foreach pid $pids {catch {exec kill $pid}}}
        wait_for_condition 100 50 {
            [regexp -all {flags=O} [r client list]] == 2
        } else {
            fail "monitors did not connect"
        }
        catch {exec {*}[valkeybenchmark $host $port {-t set,get -n 400000 -c 50 -P 16 -d 256 -q}]}
        assert_equal PONG [r ping]
        verify_no_log_message 0 "*ASSERTION FAILED*" 0
    }
}

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes}} {
    test "NOLOOP: a deferred invalidation is not sent to the client that wrote the key" {
        set rd [valkey_deferring_client]
        $rd hello 3
        $rd read
        $rd client tracking on noloop
        $rd read
        $rd get nl:own
        $rd read
        $rd get nl:other
        $rd read
        # Our own write must not invalidate; another client's must.
        $rd set nl:own v
        assert_equal OK [$rd read]
        r set nl:other v
        $rd ping
        set got {}
        while 1 {
            set m [$rd read]
            if {$m eq {PONG}} break
            lappend got $m
        }
        assert_equal {{invalidate nl:other}} $got
        $rd close
    }

    test "NOLOOP in BCAST mode: a deferred invalidation skips the writer" {
        set rd [valkey_deferring_client]
        $rd hello 3
        $rd read
        $rd client tracking on bcast prefix nlb: noloop
        $rd read
        $rd set nlb:own v
        assert_equal OK [$rd read]
        r set nlb:other v
        $rd ping
        set got {}
        while 1 {
            set m [$rd read]
            if {$m eq {PONG}} break
            lappend got $m
        }
        assert_equal {{invalidate nlb:other}} $got
        $rd close
    }

    # The redirect client gets a pubsub message on RESP2 and a push on RESP3 (--force-resp3).
    proc rb_invalidate_msg {key} {
        if {$::force_resp3} { return [list invalidate $key] }
        return [list message __redis__:invalidate $key]
    }

    test "REDIRECT: a read after a write stays tracked when the write's invalidation is delivered" {
        set rd_inv [valkey_deferring_client]
        $rd_inv client id
        set inv_id [$rd_inv read]
        $rd_inv subscribe __redis__:invalidate
        $rd_inv read
        set rd_reader [valkey_deferring_client]
        $rd_reader client tracking on redirect $inv_id
        assert_equal OK [$rd_reader read]
        r set rd:k v1
        $rd_reader get rd:k
        assert_equal v1 [$rd_reader read]

        r DEBUG reply-blocking-pause aof
        # While paused, reads and writes from a synchronous client would wait.
        set off0 [s master_repl_offset]
        set w1 [valkey_deferring_client]
        $w1 set rd:k v2
        wait_for_condition 50 20 {[s master_repl_offset] > $off0} else {fail "write not applied"}
        set off_a [s master_repl_offset]
        # A later write the reader's reply also waits for.
        set w2 [valkey_deferring_client]
        $w2 set rd:other x
        # The reader reads the new value, which tracks rd:k again.
        $rd_reader multi
        $rd_reader read
        $rd_reader get rd:k
        $rd_reader read
        $rd_reader get rd:other
        $rd_reader read
        $rd_reader exec

        # The first write is durable: its invalidation goes out.
        r DEBUG reply-blocking-ack aof $off_a
        assert_equal OK [$w1 read]
        assert_equal [rb_invalidate_msg {rd:k}] [$rd_inv read]
        r DEBUG reply-blocking-resume aof
        assert_equal {v2 x} [$rd_reader read]

        # The reader's second read is still tracked.
        r set rd:k v3
        assert_equal [rb_invalidate_msg {rd:k}] [$rd_inv read]
        foreach c [list $w1 $w2 $rd_reader $rd_inv] { $c close }
    }

    test "FLUSHALL: a read after the flush stays tracked when the flush's invalidation is delivered" {
        set rd_inv [valkey_deferring_client]
        $rd_inv client id
        set inv_id [$rd_inv read]
        $rd_inv subscribe __redis__:invalidate
        $rd_inv read
        set rd_reader [valkey_deferring_client]
        $rd_reader client tracking on redirect $inv_id
        assert_equal OK [$rd_reader read]
        r DEBUG reply-blocking-pause aof
        set off0 [s master_repl_offset]
        set w [valkey_deferring_client]
        $w flushall
        wait_for_condition 50 20 {[s master_repl_offset] > $off0} else {fail "flush not applied"}
        set w2 [valkey_deferring_client]
        $w2 set fl:k v
        $rd_reader get fl:k
        r DEBUG reply-blocking-resume aof
        assert_equal OK [$w read]
        assert_equal OK [$w2 read]
        $w2 close
        assert_equal v [$rd_reader read]
        assert_equal [rb_invalidate_msg {}] [$rd_inv read]
        r set fl:k v2
        assert_equal [rb_invalidate_msg {fl:k}] [$rd_inv read]
        foreach c [list $w $rd_reader $rd_inv] { $c close }
    }

    test "A tracking client that reads a key while its write is held gets the invalidation before the new value" {
        set rd [valkey_deferring_client]
        $rd hello 3
        $rd read
        $rd client tracking on
        $rd read
        r set ord:k old
        $rd get ord:k
        assert_equal old [$rd read]

        r DEBUG reply-blocking-pause aof
        set w [valkey_deferring_client]
        $w set ord:k new
        wait_for_condition 50 20 {
            [getInfoProperty [r info debug] reply_blocking_clients_waiting_ack] == 2
        } else {
            fail "the write and the invalidation were not held"
        }
        # The read sees the new value; its reply waits for the write too.
        $rd get ord:k
        set fd [$rd channel]
        fconfigure $fd -blocking 0
        after 100
        assert_equal "" [read $fd]
        fconfigure $fd -blocking 1

        r DEBUG reply-blocking-resume aof
        assert_equal OK [$w read]
        # Stock order: the invalidation first, then the new value.
        assert_equal {invalidate ord:k} [$rd read]
        assert_equal new [$rd read]
        # The read tracked the key again.
        r set ord:k newer
        assert_equal {invalidate ord:k} [$rd read]
        $w close
        $rd close
    }

    test "An invalidation is released with its write, not behind a later held reply of the tracking client" {
        set rd [valkey_deferring_client]
        $rd hello 3
        $rd read
        $rd client tracking on
        $rd read
        r set ord2:k v1
        $rd get ord2:k
        assert_equal v1 [$rd read]

        r DEBUG reply-blocking-pause aof
        set off0 [s master_repl_offset]
        set w1 [valkey_deferring_client]
        $w1 set ord2:k v2
        wait_for_condition 50 20 {[s master_repl_offset] > $off0} else {fail "write not applied"}
        set off_a [s master_repl_offset]
        set w2 [valkey_deferring_client]
        $w2 set ord2:other x
        wait_for_condition 50 20 {[s master_repl_offset] > $off_a} else {fail "write not applied"}
        # The tracking client reads the key of the later write: that reply is
        # held after the invalidation in its output.
        $rd get ord2:other

        # Only the first write is durable: its invalidation goes out now.
        r DEBUG reply-blocking-ack aof $off_a
        assert_equal OK [$w1 read]
        assert_equal {invalidate ord2:k} [$rd read]
        r DEBUG reply-blocking-resume aof
        assert_equal OK [$w2 read]
        assert_equal x [$rd read]
        foreach c [list $w1 $w2 $rd] { $c close }
    }

    test "SWAPDB: the tracking flush message is held until the swap is durable" {
        set rd [valkey_deferring_client]
        $rd hello 3
        $rd read
        $rd client tracking on
        $rd read
        $rd get swp:k
        $rd read

        r DEBUG reply-blocking-pause aof
        set w [valkey_deferring_client]
        $w swapdb 0 1
        wait_for_condition 50 20 {
            [getInfoProperty [r info debug] reply_blocking_clients_waiting_ack] >= 1
        } else {
            fail "SWAPDB reply was not held"
        }
        set fd [$rd channel]
        fconfigure $fd -blocking 0
        after 300
        set early [read $fd]
        fconfigure $fd -blocking 1
        assert_equal "" $early

        r DEBUG reply-blocking-resume aof
        assert_equal OK [$w read]
        assert_equal {invalidate {}} [$rd read]
        $w close
        $rd close
        # Restore the databases for the tests that follow.
        r swapdb 0 1
    }
}

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes hz 1}} {
    test "BCAST: the invalidation goes out with the writer's reply, not a loop later" {
        set b [valkey_deferring_client]
        $b hello 3
        $b read
        $b client tracking on bcast prefix bc:
        $b read
        r DEBUG reply-blocking-pause aof
        set w [valkey_deferring_client]
        $w set bc:k v
        after 100
        r DEBUG reply-blocking-resume aof
        assert_equal OK [$w read]
        # With hz 1, a broadcast left for the next beforeSleep() can wait ~1s.
        set fd [$b channel]
        fconfigure $fd -blocking 0
        set got ""
        set start [clock milliseconds]
        while {[clock milliseconds] - $start < 300 && ![string match *bc:k* $got]} {
            append got [read $fd]
            after 5
        }
        fconfigure $fd -blocking 1
        assert_match {*bc:k*} $got
        $w close
        $b close
    }
}

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes notify-keyspace-events KEA busy-reply-threshold 10}} {
    test "An allow-busy command during a busy script does not release the script's keyspace event" {
        set sub [valkey_deferring_client]
        $sub subscribe __keyspace@9__:ab:k
        $sub read
        r DEBUG reply-blocking-pause aof
        set busy [valkey_deferring_client]
        set off0 [s master_repl_offset]
        $busy set ab:before x
        wait_for_condition 50 20 {[s master_repl_offset] > $off0} else {fail "write not applied"}
        set off_before [s master_repl_offset]
        $busy eval {
            redis.call('set', KEYS[1], 'v')
            local t = redis.call('time')
            while true do
                local n = redis.call('time')
                if (n[1] - t[1]) * 1000000 + (n[2] - t[2]) > 1000000 then break end
            end
            return 1
        } 1 ab:k
        wait_for_condition 100 20 {
            [catch {r ping} e] == 1 && [string match {BUSY*} $e]
        } else {
            fail "script did not become busy"
        }
        # CLIENT ID is allowed while the script runs, and is finalized then.
        set other [valkey_deferring_client]
        $other client id
        $other read
        wait_for_condition 100 50 {[catch {r ping} e] == 0} else {fail "script did not finish"}
        # Only the write before the script is durable: the script's event,
        # which belongs to a later offset, must stay held.
        r DEBUG reply-blocking-ack aof $off_before
        assert_equal OK [$busy read]
        set fd [$sub channel]
        fconfigure $fd -blocking 0
        set got ""
        set start [clock milliseconds]
        while {[clock milliseconds] - $start < 300} { append got [read $fd]; after 5 }
        fconfigure $fd -blocking 1
        assert_equal "" $got
        r DEBUG reply-blocking-resume aof
        assert_equal 1 [$busy read]
        assert_equal {message __keyspace@9__:ab:k set} [$sub read]
        foreach c [list $sub $busy $other] { $c close }
    }
}

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes}} {
    foreach how {timeout unblock} {
        test "A blocking pop ended by $how on a key emptied by a non-durable pop is held" {
            r del bp:list
            r rpush bp:list a
            r DEBUG reply-blocking-pause aof
            # Empties the list; not durable yet.
            set w [valkey_deferring_client]
            $w lpop bp:list
            set rd [valkey_deferring_client]
            $rd client id
            set id [$rd read]
            $rd blpop bp:list [expr {$how eq {timeout} ? 0.2 : 0}]
            wait_for_blocked_clients_count 1
            if {$how eq {unblock}} { r client unblock $id timeout }
            wait_for_blocked_clients_count 0
            after 200
            set fd [$rd channel]
            fconfigure $fd -blocking 0
            set got [read $fd]
            fconfigure $fd -blocking 1
            assert_equal "" $got
            r DEBUG reply-blocking-resume aof
            assert_equal a [$w read]
            assert_equal {} [$rd read]
            $w close
            $rd close
        }
    }
}

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]
    start_server {overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes}} {
        set replica [srv 0 client]
        test "A promoted replica has its AOF on disk before it serves reads as a primary" {
            $replica replicaof $primary_host $primary_port
            wait_for_condition 100 50 {
                [s 0 master_link_status] eq {up}
            } else {
                fail "replica did not sync"
            }
            # The replica's AOF write takes 2s.
            $replica debug aof-flush-sleep 2000000
            $primary set promo:k promoted-value
            wait_for_condition 100 20 {[$replica get promo:k] eq {promoted-value}} else {fail "write did not replicate"}
            $replica replicaof no one
            # Once promoted, reads of promo:k are served without being held,
            # so its write must already be in the AOF.
            set dir [file join [lindex [$replica config get dir] 1] [lindex [$replica config get appenddirname] 1]]
            set found 0
            foreach f [glob -nocomplain -directory $dir *.incr.aof] {
                set fh [open $f r]
                fconfigure $fh -translation binary
                if {[string first promoted-value [read $fh]] != -1} { set found 1 }
                close $fh
            }
            $replica debug aof-flush-sleep 0
            assert_equal 1 $found
        }
    }
}

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]
    start_server {} {
        set replica [srv 0 client]
        test "A demoted primary does not send its replicas writes that are not durable" {
            $replica replicaof $primary_host $primary_port
            wait_for_condition 100 50 {[s 0 master_link_status] eq {up}} else {fail "replica did not sync"}
            wait_for_ofs_sync $primary $replica
            # Stop the replica so durable writes queue up in its output and its
            # write handler stays installed.
            set replica_pid [srv 0 pid]
            pause_process $replica_pid
            set big [string repeat x 100000]
            for {set i 0} {$i < 50} {incr i} { $primary set dem:fill:$i $big }
            wait_for_condition 50 20 {
                [getInfoProperty [$primary info debug] reply_blocking_clients_waiting_ack] == 0
            } else {
                fail "filler writes were not acked"
            }
            $primary debug reply-blocking-pause aof
            set w [valkey_deferring_client -1]
            $w set dem:k not-durable
            # Demote to a primary that does not exist, so the replica cannot
            # resync from us afterwards.
            $primary replicaof 127.0.0.1 1
            resume_process $replica_pid
            after 1500
            assert_equal {} [$replica get dem:k]
            $primary debug reply-blocking-resume aof
            $primary replicaof no one
            catch {$w close}
        }
    }
}

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes forkless-infrastructure-enabled yes forkless-policy prefer-forkless repl-diskless-sync yes repl-diskless-sync-delay 0 save ""}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]
    start_server {} {
        set replica [srv 0 client]
        test "Demotion cancels a forkless sync that waits for the durable offset" {
            $primary debug populate 1000
            $primary debug reply-blocking-pause aof
            set w [valkey_deferring_client -1]
            $w set dem:forkless not-durable
            wait_for_condition 50 100 {
                [getInfoProperty [$primary info debug] reply_blocking_clients_waiting_ack] == 1
            } else {
                fail "write was not held"
            }
            $replica replicaof $primary_host $primary_port
            wait_for_log_messages -1 {"*waiting for offset * to be durable before the RDB EOF*"} 0 100 50
            $primary replicaof 127.0.0.1 1
            after 1500
            assert_equal {} [$replica get dem:forkless]
            assert_match {*master_link_status:down*} [$replica info replication]
            $primary debug reply-blocking-resume aof
            $primary replicaof no one
            catch {$w close}
        }
    }
}

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes notify-keyspace-events KEA}} {
    # Read whatever the subscriber has received within ms milliseconds.
    proc rb_drain {rd ms} {
        set fd [$rd channel]
        fconfigure $fd -blocking 0
        set got ""
        set start [clock milliseconds]
        while {[clock milliseconds] - $start < $ms} { append got [read $fd]; after 5 }
        fconfigure $fd -blocking 1
        return $got
    }

    foreach {cmd sub} {publish subscribe spublish ssubscribe} {
        test "$cmd in a transaction after a write is delivered once the write is durable" {
            set s [valkey_deferring_client]
            $s $sub pb:ch
            $s read
            r DEBUG reply-blocking-pause aof
            set w [valkey_deferring_client]
            $w multi
            $w read
            $w set pb:k v
            $w read
            $w $cmd pb:ch v
            $w read
            $w exec
            assert_equal "" [rb_drain $s 300]
            r DEBUG reply-blocking-resume aof
            assert_equal {OK 1} [$w read]
            assert_equal [list [string map {subscribe message ssubscribe smessage} $sub] pb:ch v] [$s read]
            $w close
            $s close
        }
    }

    test "A script that publishes a key that is not durable yet is held" {
        set s [valkey_deferring_client]
        $s subscribe pb:ch2
        $s read
        r DEBUG reply-blocking-pause aof
        set w [valkey_deferring_client]
        $w set pb:dirty secret
        set e [valkey_deferring_client]
        $e eval {return redis.call('publish', 'pb:ch2', redis.call('get', KEYS[1]))} 1 pb:dirty
        assert_equal "" [rb_drain $s 300]
        r DEBUG reply-blocking-resume aof
        assert_equal OK [$w read]
        assert_equal 1 [$e read]
        assert_equal {message pb:ch2 secret} [$s read]
        foreach c [list $s $w $e] { $c close }
    }

    test "A publish with nothing pending is delivered at once" {
        set s [valkey_deferring_client]
        $s subscribe pb:ch3
        $s read
        r DEBUG reply-blocking-pause aof
        assert_equal 1 [r publish pb:ch3 now]
        assert_equal {message pb:ch3 now} [$s read]
        r DEBUG reply-blocking-resume aof
        $s close
    }

    foreach {cmd sub} {publish subscribe spublish ssubscribe} {
        test "$cmd before a write in a transaction is delivered once the write is durable" {
            set s [valkey_deferring_client]
            $s $sub pb:ch4
            $s read
            r DEBUG reply-blocking-pause aof
            set w [valkey_deferring_client]
            $w multi
            $w read
            $w $cmd pb:ch4 v
            $w read
            $w set pb:k4 v
            $w read
            $w exec
            wait_for_condition 50 20 {
                [getInfoProperty [r info debug] reply_blocking_clients_waiting_ack] >= 1
            } else {
                fail "EXEC reply was not held"
            }
            assert_equal "" [rb_drain $s 300]
            r DEBUG reply-blocking-resume aof
            assert_equal {1 OK} [$w read]
            assert_equal [list [string map {subscribe message ssubscribe smessage} $sub] pb:ch4 v] [$s read]
            $w close
            $s close
        }
    }

    test "A publish before a write in a script is delivered once the write is durable" {
        set s [valkey_deferring_client]
        $s subscribe pb:ch5
        $s read
        r DEBUG reply-blocking-pause aof
        set w [valkey_deferring_client]
        $w eval {redis.call('publish', 'pb:ch5', 'v'); redis.call('set', 'pb:k5', 'v')} 0
        wait_for_condition 50 20 {
            [getInfoProperty [r info debug] reply_blocking_clients_waiting_ack] >= 1
        } else {
            fail "EVAL reply was not held"
        }
        assert_equal "" [rb_drain $s 300]
        r DEBUG reply-blocking-resume aof
        assert_equal {} [$w read]
        assert_equal {message pb:ch5 v} [$s read]
        $w close
        $s close
    }

    test "A publish in a transaction or script with no write is delivered at once" {
        set s [valkey_deferring_client]
        $s subscribe pb:ch6
        $s read
        r DEBUG reply-blocking-pause aof
        r multi
        r publish pb:ch6 m1
        assert_equal {1} [r exec]
        assert_equal {message pb:ch6 m1} [$s read]
        assert_equal 1 [r eval {return redis.call('publish', 'pb:ch6', 'm2')} 0]
        assert_equal {message pb:ch6 m2} [$s read]
        r DEBUG reply-blocking-resume aof
        $s close
    }

    test "A deferred publish keeps its order with keyspace events" {
        set s [valkey_deferring_client]
        $s psubscribe pb:ord* __keyspace@9__:pb:ordk
        $s read
        $s read
        r DEBUG reply-blocking-pause aof
        set w [valkey_deferring_client]
        $w multi
        $w read
        $w set pb:ordk 1
        $w read
        $w publish pb:ord a
        $w read
        $w set pb:ordk 2
        $w read
        $w exec
        r DEBUG reply-blocking-resume aof
        assert_equal {OK 1 OK} [$w read]
        assert_equal {pmessage __keyspace@9__:pb:ordk __keyspace@9__:pb:ordk set} [$s read]
        assert_equal {pmessage pb:ord* pb:ord a} [$s read]
        assert_equal {pmessage __keyspace@9__:pb:ordk __keyspace@9__:pb:ordk set} [$s read]
        $w close
        $s close
    }

    test "The receivers of a held publish are the clients subscribed when it runs" {
        set early [valkey_deferring_client]
        $early subscribe pb:rcv
        $early read
        r DEBUG reply-blocking-pause aof
        set w [valkey_deferring_client]
        $w set pb:rcvk v
        assert_equal 1 [r publish pb:rcv m]
        # A client that subscribes after the publish does not get it.
        set late [valkey_deferring_client]
        $late subscribe pb:rcv
        assert_equal {subscribe pb:rcv 1} [$late read]
        # One that unsubscribes after it still gets it, before its reply.
        $early unsubscribe pb:rcv
        assert_equal "" [rb_drain $early 200]
        r DEBUG reply-blocking-resume aof
        assert_equal OK [$w read]
        assert_equal {message pb:rcv m} [$early read]
        assert_equal {unsubscribe pb:rcv 0} [$early read]
        assert_equal "" [rb_drain $late 200]
        foreach c [list $early $late $w] { $c close }
    }

    # A RESP3 client subscribed to a channel runs a command that publishes to
    # it. Its reply comes first and the message after it, as in stock, and
    # neither leaves before the write in front of them is durable.
    foreach {name sub cmd reply msg} {
        PUBLISH subscribe {publish pb:self m} 1 {message pb:self m}
        SPUBLISH ssubscribe {spublish pb:self m} 1 {smessage pb:self m}
        MULTI {subscribe} {multi_publish} {OK v 1} {message pb:self m}
        EVAL {subscribe} {eval {redis.call('set', 'pb:selfk', 'v') return redis.call('publish', 'pb:self', 'm')} 0} 1 {message pb:self m}
    } {
        test "A RESP3 subscriber that runs $name to its own channel gets the reply, then the message, once durable" {
            set c [valkey_deferring_client]
            $c hello 3
            $c read
            $c $sub pb:self
            $c read
            r DEBUG reply-blocking-pause aof
            set w [valkey_deferring_client]
            $w set pb:before v
            wait_for_condition 50 20 {
                [getInfoProperty [r info debug] reply_blocking_clients_waiting_ack] == 1
            } else {
                fail "the write was not held"
            }
            if {$cmd eq "multi_publish"} {
                $c multi
                $c read
                $c set pb:selfk v
                $c read
                $c get pb:selfk
                $c read
                $c publish pb:self m
                $c read
                $c exec
            } else {
                $c {*}$cmd
            }
            assert_equal "" [rb_drain $c 200]
            r DEBUG reply-blocking-resume aof
            assert_equal OK [$w read]
            assert_equal $reply [$c read]
            assert_equal $msg [$c read]
            $w close
            $c close
        }
    }

    test "A RESP3 client subscribed to its own keyspace events gets the reply, then the event, once durable" {
        set c [valkey_deferring_client]
        $c hello 3
        $c read
        $c subscribe __keyspace@9__:pb:own
        $c read
        r DEBUG reply-blocking-pause aof
        $c set pb:own v
        assert_equal "" [rb_drain $c 200]
        r DEBUG reply-blocking-resume aof
        assert_equal OK [$c read]
        assert_equal {message __keyspace@9__:pb:own set} [$c read]
        $c close
    }
}

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes}} {
    test "aof-offload-write-timeout defaults to 2s soft and 15s hard and a short stall does not exit" {
        assert_equal {2000 15000} [lindex [r config get aof-offload-write-timeout] 1]
        r config set aof-offload-write-timeout {100 15000}
        r debug aof-flush-sleep 500000
        r set stall:k v
        assert_equal v [r get stall:k]
        assert_equal PONG [r ping]
        r debug aof-flush-sleep 0
    }

    test "aof-offload-write-timeout CONFIG SET/GET/REWRITE and invalid values" {
        set orig [lindex [r config get aof-offload-write-timeout] 1]
        r config set aof-offload-write-timeout {300 4000}
        assert_equal {300 4000} [lindex [r config get aof-offload-write-timeout] 1]
        r config set aof-offload-write-timeout {0 4000}
        r config set aof-offload-write-timeout {300 0}
        r config set aof-offload-write-timeout {0 0}
        r config set aof-offload-write-timeout {500 500}
        assert_error {*soft timeout must not be greater*} {r config set aof-offload-write-timeout {5000 4000}}
        assert_error {*requires two arguments*} {r config set aof-offload-write-timeout {100}}
        assert_error {*non-negative integers*} {r config set aof-offload-write-timeout {-1 100}}
        assert_error {*non-negative integers*} {r config set aof-offload-write-timeout {abc 100}}
        assert_equal {500 500} [lindex [r config get aof-offload-write-timeout] 1]
        r config set aof-offload-write-timeout {321 6543}
        r config rewrite
        restart_server 0 true false
        assert_equal {321 6543} [lindex [r config get aof-offload-write-timeout] 1]
        r config set aof-offload-write-timeout $orig
    }

    test "An offloaded AOF write hung past the hard aof-offload-write-timeout exits the server" {
        r config set aof-offload-write-timeout {100 1000}
        # The next offloaded write takes 10s, like a hung disk.
        r debug aof-flush-sleep 10000000
        set w [valkey_deferring_client]
        $w set hang:k v
        wait_for_log_messages 0 {"*Can't persist AOF for fsync policy 'always': the offloaded write has been hung for * ms*Exiting*"} 0 100 50
        # The log line comes before exit(); sanitizer builds take a while to exit.
        wait_for_condition 100 50 {
            ![process_is_alive [srv 0 pid]]
        } else {
            fail "the server did not exit"
        }
        catch {$w close}
    }
}

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]
    start_server {overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes}} {
        set replica [srv 0 client]
        test "A replica writes its AOF synchronously instead of offloading it" {
            $replica replicaof $primary_host $primary_port
            wait_for_condition 100 50 {
                [s 0 master_link_status] eq {up}
            } else {
                fail "the replica did not sync"
            }
            # A hung write on the replica blocks it (synchronous path), it is not offloaded.
            $replica debug aof-flush-sleep 500000
            $primary set rep:k v
            after 100
            assert_equal 0 [getInfoProperty [$replica info persistence] aof_offload_flush_in_flight_ms]
            $replica debug aof-flush-sleep 0
            wait_for_condition 100 50 {
                [$replica get rep:k] eq {v}
            } else {
                fail "the replica did not apply the write"
            }
        }
    }
}

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes auto-aof-rewrite-percentage 0}} {
    foreach cmd {bgrewriteaof {config set appendonly no}} {
        test "Every write acknowledged around $cmd with an offloaded AOF write in flight survives kill -9" {
            r config set appendonly yes
            waitForBgrewriteaof r
            r flushall
            set acked {}
            for {set i 0} {$i < 20} {incr i} {
                assert_equal OK [r set "before:$i" v]
                lappend acked "before:$i"
            }
            # The next offloaded write takes 1s, so it is still in flight when
            # the command below forces a flush: that drains the bio worker and,
            # for BGREWRITEAOF, switches to a new INCR file.
            r debug aof-flush-sleep 1000000
            set w [valkey_deferring_client]
            $w set inflight v
            wait_for_condition 100 50 {
                [getInfoProperty [r info debug] reply_blocking_clients_waiting_ack] == 1
            } else {
                fail "the write was not held"
            }
            r {*}$cmd
            assert_equal OK [$w read]
            lappend acked inflight
            r debug aof-flush-sleep 0
            if {$cmd eq "bgrewriteaof"} {
                waitForBgrewriteaof r
                # Writes that go to the new INCR file.
                for {set i 0} {$i < 20} {incr i} {
                    assert_equal OK [r set "after:$i" v]
                    lappend acked "after:$i"
                }
                # One more write, still in flight (10s) when the server is
                # killed: its reply was never sent, so it may be lost.
                r debug aof-flush-sleep 10000000
                $w set notacked v
                wait_for_condition 100 50 {
                    [getInfoProperty [r info debug] reply_blocking_clients_waiting_ack] == 1
                } else {
                    fail "the last write was not held"
                }
            }
            $w close
            # Crash, then start again from the files on disk.
            mark_sigkilled_server
            catch {exec kill -9 [srv 0 pid]}
            wait_for_condition 100 50 {
                ![process_is_alive [srv 0 pid]]
            } else {
                fail "the server did not die"
            }
            restart_server 0 true false
            foreach key $acked {
                assert_equal v [r get $key]
            }
        }
    }
}

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes}} {
    test "SORT ... STORE over a destination whose deletion is not durable is held, and the destination survives kill -9" {
        assert_equal OK [r set sst:dst v]
        # The next offloaded write takes 10s: the DEL is applied but not durable.
        r debug aof-flush-sleep 10000000
        set w [valkey_deferring_client]
        $w del sst:dst
        wait_for_condition 100 50 {
            [getInfoProperty [r info debug] reply_blocking_clients_waiting_ack] == 1
        } else {
            fail "the DEL was not held"
        }
        # The source is missing, so SORT deletes the destination directly
        # (it is already gone, nothing propagates) and replies 0.
        set s [valkey_deferring_client]
        $s sort sst:nosuch store sst:dst
        wait_for_condition 100 50 {
            [getInfoProperty [r info debug] reply_blocking_clients_waiting_ack] == 2
        } else {
            fail "the SORT reply was not held"
        }
        set fd [$s channel]
        fconfigure $fd -blocking 0
        after 300
        set early [read $fd]
        fconfigure $fd -blocking 1
        assert_equal "" $early

        $w close
        $s close
        mark_sigkilled_server
        catch {exec kill -9 [srv 0 pid]}
        wait_for_condition 100 50 {
            ![process_is_alive [srv 0 pid]]
        } else {
            fail "the server did not die"
        }
        restart_server 0 true false
        assert_equal 1 [r exists sst:dst]
    }
}

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes}} {
    test "A FLUSHALL that fails does not hold reads in other databases" {
        r select 10
        r set fa:clean v
        r select 9
        r DEBUG reply-blocking-pause aof
        # A write in db 9 that is not durable yet.
        set w [valkey_deferring_client]
        $w set fa:dirty v
        wait_for_condition 50 20 {
            [getInfoProperty [r info debug] reply_blocking_clients_waiting_ack] == 1
        } else {
            fail "write was not held"
        }
        set f [valkey_deferring_client]
        $f flushall bad-arg
        assert_error {*syntax*} {$f read}
        # A read of a clean key in db 10 is not held.
        set rd [valkey_deferring_client]
        $rd select 10
        assert_equal OK [$rd read]
        $rd get fa:clean
        set fd [$rd channel]
        fconfigure $fd -blocking 0
        set got ""
        set start [clock milliseconds]
        while {[clock milliseconds] - $start < 300 && $got eq ""} { append got [read $fd]; after 5 }
        fconfigure $fd -blocking 1
        r DEBUG reply-blocking-resume aof
        assert_equal OK [$w read]
        assert_equal "\$1\r\nv\r\n" $got
        foreach c [list $w $f $rd] { $c close }
    }
}

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes}} {
    test "A write with CLIENT REPLY OFF is not counted as a held reply" {
        r DEBUG reply-blocking-pause aof
        set w [valkey_deferring_client]
        $w client reply off
        $w set ro:k v
        after 100
        assert_equal 0 [getInfoProperty [r info debug] reply_blocking_clients_waiting_ack]
        r DEBUG reply-blocking-resume aof
        $w client reply on
        assert_equal OK [$w read]
        $w close
    }
}

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes}} {
    test "KEYS is held after a FLUSHDB that is not durable, with no reply waiting" {
        r set kf:k v
        r DEBUG reply-blocking-pause aof
        set w [valkey_deferring_client]
        $w client reply off
        $w flushdb
        set off0 [s master_repl_offset]
        wait_for_condition 50 20 {[getInfoProperty [r info keyspace] db9] eq {}} else {fail "flush not applied"}
        assert_equal 0 [getInfoProperty [r info debug] reply_blocking_clients_waiting_ack]
        set rd [valkey_deferring_client]
        $rd keys *
        set fd [$rd channel]
        fconfigure $fd -blocking 0
        after 300
        set got [read $fd]
        fconfigure $fd -blocking 1
        r DEBUG reply-blocking-resume aof
        assert_equal "" $got
        assert_equal {} [$rd read]
        $w close
        $rd close
    }
}

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes}} {
    test "MEMORY USAGE of a key that is not durable is held" {
        r select 9
        r DEBUG reply-blocking-pause aof
        set w [valkey_deferring_client]
        $w set mu:k v
        set rd [valkey_deferring_client]
        $rd memory usage mu:k
        set fd [$rd channel]
        fconfigure $fd -blocking 0
        after 300
        set got [read $fd]
        fconfigure $fd -blocking 1
        r DEBUG reply-blocking-resume aof
        assert_equal "" $got
        assert_equal OK [$w read]
        assert_morethan [$rd read] 0
        $w close
        $rd close
    }
}

start_server {tags {"repl durability external:skip"} overrides {appendonly no appendfsync always bio-aof-offload-enabled yes forkless-infrastructure-enabled yes forkless-policy prefer-forkless repl-diskless-sync yes repl-diskless-sync-delay 0 save ""}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]
    start_server {} {
        set replica [srv 0 client]
        test "Enabling appendonly during a forkless sync does not hold writes until the sync gives up" {
            $primary debug populate 200
            # Slow the scan down so the sync is still iterating.
            $primary config set rdb-key-save-delay 20000
            $replica replicaof $primary_host $primary_port
            wait_for_log_messages -1 {"*method: forkless*"} 0 100 50
            # Reply blocking turns on with the AOF; its initial rewrite has to
            # wait for the forkless save.
            $primary config set appendonly yes
            $primary config set rdb-key-save-delay 0
            set w [valkey_deferring_client -1]
            $w set ao:k v
            # The write is acknowledged once the rewrite ran, not when the
            # replica gives up on the sync.
            wait_for_condition 200 50 {
                [getInfoProperty [$primary info persistence] aof_rewrite_in_progress] == 0 &&
                [getInfoProperty [$primary info persistence] aof_last_bgrewrite_status] eq {ok} &&
                [getInfoProperty [$primary info persistence] aof_rewrites] >= 1
            } else {
                fail "the initial AOF rewrite did not run"
            }
            assert_equal OK [$w read]
            wait_for_condition 200 50 {
                [string match {*master_link_status:up*} [$replica info replication]]
            } else {
                fail "the replica did not sync"
            }
            wait_for_ofs_sync $primary $replica
            assert_equal v [$replica get ao:k]
            $w close
        }
    }
}

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes}} {
    test "An AOF buffer in an offloaded write is not counted against maxmemory" {
        set before [s mem_not_counted_for_evict]
        r debug aof-flush-sleep 2000000
        set w [valkey_deferring_client]
        $w set mm:big [string repeat x 5000000]
        wait_for_condition 50 20 {
            [getInfoProperty [r info persistence] aof_offload_flush_in_flight_ms] > 0
        } else {
            fail "the offloaded write did not start"
        }
        assert_morethan [s mem_not_counted_for_evict] [expr {$before + 4000000}]
        assert_morethan [s mem_aof_buffer] 4000000
        r debug aof-flush-sleep 0
        assert_equal OK [$w read]
        wait_for_condition 50 20 {
            [s mem_not_counted_for_evict] < $before + 1000000
        } else {
            fail "the buffer is still excluded after the write"
        }
        $w close
    }
}

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes aof-load-truncated no}} {
    test "A short offloaded AOF write is truncated before the server exits" {
        set dir [lindex [r config get dir] 1]
        set pid [srv 0 pid]
        r set sw:before durable
        # The next offloaded write stops after 10 bytes, like a full disk.
        r debug aof-offload-short-write 10
        set w [valkey_deferring_client]
        $w set sw:partial [string repeat x 1000]
        wait_for_condition 100 50 {
            ![process_is_alive $pid]
        } else {
            fail "the server did not exit after the short write"
        }
        catch {$w close}
        verify_log_message 0 "*Short write while writing to the AOF file: (nwritten=10)*" 0
        verify_log_message 0 "*Can't persist AOF for fsync policy 'always'*" 0
        # The AOF has no partial command, so it loads with aof-load-truncated no.
        start_server [list overrides [list dir $dir appendonly yes appendfsync always aof-load-truncated no] keep_persistence true] {
            assert_equal durable [r get sw:before]
            assert_equal 0 [r exists sw:partial]
        }
    }
}

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes}} {
    test "A demoted primary refuses reads while it has writes that are not durable" {
        r set dem:base v0
        r debug reply-blocking-pause aof
        set w [valkey_deferring_client]
        $w set dem:k not-durable
        wait_for_condition 50 20 {
            [getInfoProperty [r info debug] reply_blocking_clients_waiting_ack] == 1
        } else {
            fail "the write was not held"
        }
        # Demote to a primary that does not exist, so no resync ends the window.
        r replicaof 127.0.0.1 1
        catch {r get dem:k} err
        assert_match {MASTERDOWN*not durable*} $err
        catch {r get dem:base} err
        assert_match {MASTERDOWN*not durable*} $err
        catch {r eval {return server.call("get", "dem:k")} 0} err
        assert_match {*MASTERDOWN*} $err
        assert_match {*role:slave*} [r info replication] ;# stale-allowed commands still run
        # Turning the feature off before the resync does not end the window.
        r config set appendfsync everysec
        catch {r get dem:k} err
        assert_match {MASTERDOWN*not durable*} $err
        r config set appendfsync always
        r debug reply-blocking-resume aof
        r replicaof no one
        # Re-promoted: the AOF is synced at promotion, so the key is served.
        wait_for_condition 50 20 {[catch {r get dem:k} v] == 0 && $v eq {not-durable}} else {
            fail "read not served after re-promotion"
        }
        catch {$w close}
    }

    test "A demoted primary with every write durable serves reads" {
        r set dem:ok v1
        r replicaof 127.0.0.1 1
        assert_equal v1 [r get dem:ok]
        r replicaof no one
    }
}

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]
    start_server {} {
        set replica [srv 0 client]
        $replica replicaof $primary_host $primary_port
        wait_for_condition 50 100 {
            [string match {*master_link_status:up*} [$replica info replication]]
        } else {
            fail "replica did not connect"
        }

        test "Ephemeral replication traffic (PUBLISH/SPUBLISH/GETACK) does not hold replies or Pub/Sub pushes" {
            set s [valkey_deferring_client -1]
            $s subscribe eph:ch
            $s read
            set ss [valkey_deferring_client -1]
            $ss ssubscribe eph:sch
            $ss read
            set tr [valkey_deferring_client -1]
            $tr hello 3
            $tr read
            $tr client tracking on bcast prefix eph:
            $tr read
            set w [valkey_deferring_client -1]
            set kr [valkey_deferring_client -1]
            set gr [valkey_deferring_client -1]
            set mw [valkey_deferring_client -1]

            # Ensure baseline data is durable before pausing AOF.
            $primary set eph:base ok
            wait_for_ofs_sync $primary $replica
            assert_equal {invalidate eph:base} [$tr read]
            set off0 [s -1 master_repl_offset]
            set aof_sz0 [s -1 aof_current_size]

            $primary DEBUG reply-blocking-pause aof
            try {
                # Consecutive PUBLISH / SPUBLISH, MULTI+PUBLISH, EVAL+PUBLISH,
                # and WAIT (REPLCONF GETACK) advance master_repl_offset without
                # any AOF data write. Neither replies nor Pub/Sub pushes may block.
                assert_equal 1 [$primary publish eph:ch m1]
                assert_equal {message eph:ch m1} [$s read]
                assert_morethan [s -1 master_repl_offset] $off0
                assert_equal $off0 [getInfoProperty [$primary info debug] reply_blocking_last_data_write_repl_offset]

                assert_equal 1 [$primary publish eph:ch m2]
                assert_equal {message eph:ch m2} [$s read]

                assert_equal 1 [$primary spublish eph:sch sm1]
                assert_equal {smessage eph:sch sm1} [$ss read]

                $primary multi
                $primary publish eph:ch m3
                assert_equal {1} [$primary exec]
                assert_equal {message eph:ch m3} [$s read]

                # Multi-op MULTI/EXEC and EVAL with 2+ PUBLISH commands wrap in
                # MULTI/EXEC with PROPAGATE_REPL only and must not grow AOF or block.
                $primary multi
                $primary publish eph:ch m3a
                $primary publish eph:ch m3b
                assert_equal {1 1} [$primary exec]
                assert_equal {message eph:ch m3a} [$s read]
                assert_equal {message eph:ch m3b} [$s read]

                assert_equal 1 [$primary eval {return redis.call('publish', 'eph:ch', 'm4')} 0]
                assert_equal {message eph:ch m4} [$s read]

                assert_equal 2 [$primary eval {
                    return redis.call('publish', 'eph:ch', 'm4a') + redis.call('publish', 'eph:ch', 'm4b')
                } 0]
                assert_equal {message eph:ch m4a} [$s read]
                assert_equal {message eph:ch m4b} [$s read]

                # WAIT sends REPLCONF GETACK * to replicas (ephemeral); must not hold.
                assert_equal 1 [$primary wait 1 2000]
                assert_equal 1 [$primary publish eph:ch m_after_wait]
                assert_equal {message eph:ch m_after_wait} [$s read]

                # No empty MULTI/EXEC was written to the AOF for replication-only units.
                assert_equal $aof_sz0 [s -1 aof_current_size]

                # A real data write at off_w followed in the same tick (pipelined
                # before beforeSleep runs trackingBroadcastInvalidationMessages)
                # by an ephemeral PUBLISH advancing master_repl_offset to
                # off_pub > off_w: writer, dirty-key GET, CMD_KEYSPACE_GLOBAL
                # (KEYS *), tracking BCAST invalidation, and Pub/Sub push are
                # all held at off_w and unblock on ack(off_w) without waiting
                # for off_pub.
                $w write "*3\r\n\$3\r\nSET\r\n\$5\r\neph:k\r\n\$1\r\nv\r\n*3\r\n\$7\r\nPUBLISH\r\n\$6\r\neph:ch\r\n\$2\r\nm5\r\n"
                $w flush
                wait_for_condition 50 20 {
                    [getInfoProperty [$primary info debug] reply_blocking_clients_waiting_ack] == 3
                } else {
                    fail "data write, subscriber, and BCAST tracking client were not held"
                }
                set off_w [getInfoProperty [$primary info debug] reply_blocking_last_data_write_repl_offset]
                set off_pub [s -1 master_repl_offset]
                assert_morethan $off_pub $off_w

                $kr keys *
                $gr get eph:k
                wait_for_condition 50 20 {
                    [getInfoProperty [$primary info debug] reply_blocking_clients_waiting_ack] == 5
                } else {
                    fail "expected writer, subscriber, tracker, keys, and get to wait for ack"
                }
                assert_equal PONG [$primary ping]
                set fd [$s channel]
                fconfigure $fd -blocking 0
                set got [read $fd]
                fconfigure $fd -blocking 1
                assert_equal "" $got

                # Acknowledge only off_w (strictly below off_pub): everything releases.
                $primary DEBUG reply-blocking-ack aof $off_w
                assert_equal OK [$w read]
                assert_equal 1 [$w read]
                assert_equal {message eph:ch m5} [$s read]
                assert_equal {invalidate eph:k} [$tr read]
                assert_equal {eph:base eph:k} [lsort [$kr read]]
                assert_equal v [$gr read]

                # Mixed MULTI/EXEC (PUBLISH + SET and SET + PUBLISH) still holds
                # both the EXEC reply and the Pub/Sub message until durable.
                $mw multi
                $mw read
                $mw publish eph:ch m_mix1
                $mw read
                $mw set eph:mix1 1
                $mw read
                $mw exec
                wait_for_condition 50 20 {
                    [getInfoProperty [$primary info debug] reply_blocking_clients_waiting_ack] >= 2
                } else {
                    fail "mixed PUBLISH+SET transaction was not held"
                }
                $primary DEBUG reply-blocking-resume aof
                assert_equal {1 OK} [$mw read]
                assert_equal {message eph:ch m_mix1} [$s read]
                assert_equal {invalidate eph:mix1} [$tr read]

                $primary DEBUG reply-blocking-pause aof
                $mw multi
                $mw read
                $mw set eph:mix2 2
                $mw read
                $mw publish eph:ch m_mix2
                $mw read
                $mw exec
                wait_for_condition 50 20 {
                    [getInfoProperty [$primary info debug] reply_blocking_clients_waiting_ack] >= 2
                } else {
                    fail "mixed SET+PUBLISH transaction was not held"
                }
                $primary DEBUG reply-blocking-resume aof
                assert_equal {OK 1} [$mw read]
                assert_equal {message eph:ch m_mix2} [$s read]
                assert_equal {invalidate eph:mix2} [$tr read]
            } finally {
                catch {$primary DEBUG reply-blocking-resume aof}
                catch {$mw close}
                catch {$gr close}
                catch {$kr close}
                catch {$w close}
                catch {$tr close}
                catch {$s close}
                catch {$ss close}
            }
        }

        test "AOF-only (REPL_AOF) single- and multi-op writes remain durable with replica attached" {
            $primary set aofonly:base durable
            wait_for_ofs_sync $primary $replica

            # 1. Idle primary with replica: 1-op and 2-op REPL_AOF must sync
            # synchronously before replying (verified via flush latency and AOF reload).
            set bg ""
            $primary debug aof-flush-sleep 200000
            try {
                set t0 [clock milliseconds]
                assert_equal OK [$primary eval {
                    redis.set_repl(redis.REPL_AOF)
                    redis.call('set', 'aofonly:r1', 'v1')
                    return 'OK'
                } 0]
                set dt1 [expr {[clock milliseconds] - $t0}]
                assert_morethan_equal $dt1 150

                set t0 [clock milliseconds]
                assert_equal OK [$primary eval {
                    redis.set_repl(redis.REPL_AOF)
                    redis.call('set', 'aofonly:r2a', 'v2a')
                    redis.call('set', 'aofonly:r2b', 'v2b')
                    return 'OK'
                } 0]
                set dt2 [expr {[clock milliseconds] - $t0}]
                assert_morethan_equal $dt2 150

                # 2. Mid-flight BIO flush: start a normal write in BIO, then run
                # a multi-op REPL_AOF. It must drain the in-flight BIO job and
                # fsync the REPL_AOF writes before returning.
                $primary debug aof-flush-sleep 500000
                set bg [valkey_deferring_client -1]
                $bg set aofonly:bg bgval
                wait_for_condition 50 20 {
                    [getInfoProperty [$primary info debug] reply_blocking_clients_waiting_ack] == 1
                } else {
                    fail "bg write did not enter BIO offload"
                }
                set t0 [clock milliseconds]
                assert_equal OK [$primary eval {
                    redis.set_repl(redis.REPL_AOF)
                    redis.call('set', 'aofonly:mf1', 'm1')
                    redis.call('set', 'aofonly:mf2', 'm2')
                    return 'OK'
                } 0]
                set dt3 [expr {[clock milliseconds] - $t0}]
                assert_morethan_equal $dt3 400
                assert_equal OK [$bg read]

                # 3. With no-appendfsync-on-rewrite yes and an active BGSAVE child,
                # aofSyncNextFlush() must still fsync. Pipeline PUBLISH + REPL_AOF
                # in the same tick: if try_fsync returns early due to
                # no-appendfsync-on-rewrite, fsynced_reploff_pending stays behind
                # master_repl_offset for the entire BGSAVE.
                $primary debug aof-flush-sleep 0
                $primary config set no-appendfsync-on-rewrite yes
                $primary config set rdb-key-save-delay 50000
                for {set i 0} {$i < 20} {incr i} {
                    $primary set aofonly:pad:$i $i
                }
                wait_for_ofs_sync $primary $replica
                $primary bgsave
                wait_for_condition 50 20 {
                    [s -1 rdb_bgsave_in_progress] == 1
                } else {
                    fail "BGSAVE did not start"
                }
                set p2 [valkey_deferring_client -1]
                set lua_norw "redis.set_repl(redis.REPL_AOF); redis.call('set', 'aofonly:norw', 'synced'); return 'OK'"
                $p2 write "*3\r\n\$7\r\nPUBLISH\r\n\$8\r\naof:norw\r\n\$1\r\nx\r\n*3\r\n\$4\r\nEVAL\r\n\$[string length $lua_norw]\r\n$lua_norw\r\n\$1\r\n0\r\n"
                $p2 flush
                assert_equal 0 [$p2 read]
                assert_equal OK [$p2 read]
                $p2 close
                assert_equal 1 [s -1 rdb_bgsave_in_progress]
                set off_norw [s -1 master_repl_offset]
                assert_equal $off_norw [getInfoProperty [$primary info debug] reply_blocking_previous_acked_offset]
                wait_for_condition 200 50 {
                    [s -1 rdb_bgsave_in_progress] == 0
                } else {
                    fail "BGSAVE did not finish"
                }
            } finally {
                catch {$primary debug aof-flush-sleep 0}
                catch {$primary config set rdb-key-save-delay 0}
                catch {$primary config set no-appendfsync-on-rewrite no}
                if {$bg ne ""} {catch {$bg close}}
            }
            # Verify replica did not receive the AOF-only writes, while primary's AOF has them.
            wait_for_ofs_sync $primary $replica
            assert_equal {} [$replica get aofonly:r2a]
            assert_equal {} [$replica get aofonly:mf1]
            assert_equal {} [$replica get aofonly:norw]
            $primary debug loadaof
            assert_equal v1 [$primary get aofonly:r1]
            assert_equal v2a [$primary get aofonly:r2a]
            assert_equal v2b [$primary get aofonly:r2b]
            assert_equal m1 [$primary get aofonly:mf1]
            assert_equal m2 [$primary get aofonly:mf2]
            assert_equal synced [$primary get aofonly:norw]
        }

        test "AOF-only (REPL_AOF) DEL during AOF_WAIT_REWRITE is held until initial rewrite finishes" {
            $primary set aofonly:victim ZOMBIE
            for {set i 0} {$i < 20} {incr i} {
                $primary set aofonly:rwpad:$i $i
            }
            wait_for_ofs_sync $primary $replica

            $primary config set appendonly no
            $primary config set rdb-key-save-delay 50000
            set dw [valkey_deferring_client -1]
            try {
                $primary config set appendonly yes
                wait_for_condition 50 20 {
                    [s -1 aof_rewrite_in_progress] == 1
                } else {
                    fail "initial AOF rewrite did not start"
                }
                # EVAL with REPL_AOF + DEL does not advance primary_repl_offset
                # when a replica is attached, yet must stay held until the rewrite ends.
                $dw eval {
                    redis.set_repl(redis.REPL_AOF)
                    return redis.call('del', 'aofonly:victim')
                } 0
                wait_for_condition 50 20 {
                    [getInfoProperty [$primary info debug] reply_blocking_clients_waiting_ack] >= 1
                } else {
                    fail "REPL_AOF DEL during AOF_WAIT_REWRITE was not held"
                }
                assert_equal 1 [s -1 aof_rewrite_in_progress]
                wait_for_condition 200 50 {
                    [s -1 aof_rewrite_in_progress] == 0
                } else {
                    fail "initial AOF rewrite did not finish"
                }
                assert_equal 1 [$dw read]
            } finally {
                catch {$primary config set rdb-key-save-delay 0}
                catch {$primary config set appendonly yes}
                catch {$dw close}
            }
        }
    }
}

start_server {tags {"durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes}} {
    test "AOF-only (REPL_AOF) single- and multi-op writes are held when standalone (no replica)" {
        r set sa:base ok
        r DEBUG reply-blocking-pause aof
        set w1 [valkey_deferring_client]
        set w2 [valkey_deferring_client]
        set gr [valkey_deferring_client]
        try {
            $w1 eval {
                redis.set_repl(redis.REPL_AOF)
                redis.call('set', 'sa:one', 'v1')
                return 'OK'
            } 0
            $w2 eval {
                redis.set_repl(redis.REPL_AOF)
                redis.call('set', 'sa:two1', 'v2a')
                redis.call('set', 'sa:two2', 'v2b')
                return 'OK'
            } 0
            $gr get sa:two1
            wait_for_condition 50 20 {
                [getInfoProperty [r info debug] reply_blocking_clients_waiting_ack] == 3
            } else {
                fail "standalone REPL_AOF writes and read were not held"
            }
            r DEBUG reply-blocking-resume aof
            assert_equal OK [$w1 read]
            assert_equal OK [$w2 read]
            assert_equal v2a [$gr read]
        } finally {
            catch {r DEBUG reply-blocking-resume aof}
            catch {$gr close}
            catch {$w2 close}
            catch {$w1 close}
        }
    }
}

start_server {tags {"repl durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes forkless-infrastructure-enabled yes forkless-policy prefer-forkless repl-diskless-sync yes repl-diskless-sync-delay 0 save ""}} {
    set primary [srv 0 client]
    set primary_host [srv 0 host]
    set primary_port [srv 0 port]
    start_server {} {
        set replica1 [srv 0 client]
        $replica1 replicaof $primary_host $primary_port
        wait_for_condition 50 100 {
            [string match {*master_link_status:up*} [$replica1 info replication]]
        } else {
            fail "replica1 did not connect"
        }
        start_server {} {
            set replica2 [srv 0 client]
            test "Forkless sync does not stall behind ephemeral PUBLISH while AOF is paused" {
                $primary set fk:base ok
                wait_for_ofs_sync $primary $replica1
                set off0 [s -2 master_repl_offset]

                $primary debug reply-blocking-pause aof
                try {
                    assert_equal 0 [$primary publish fk:ch msg]
                    assert_morethan [s -2 master_repl_offset] $off0

                    $replica2 replicaof $primary_host $primary_port
                    wait_for_condition 100 100 {
                        [string match {*master_link_status:up*} [$replica2 info replication]]
                    } else {
                        fail "forkless sync stalled behind ephemeral PUBLISH"
                    }
                    assert_equal ok [$replica2 get fk:base]
                } finally {
                    catch {$primary debug reply-blocking-resume aof}
                }
            }
        }
    }
}
