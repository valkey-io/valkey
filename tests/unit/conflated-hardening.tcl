# Hardening regressions for conflated Pub/Sub: overflow caps, ACL revocation,
# interval buckets, active defrag and configuration edge cases.
#
# Kept separate from unit/conflated-pubsub so each test sets its own state and
# can run alone with --only.

start_server {tags {"pubsub external:skip"}} {
    proc conflated_stats {} {
        return [dict create {*}[r pubsub conflated]]
    }

    # Waits for 'delta' more conflated deliveries than 'base', a delivered
    # counter read before the publishes. This replaces fixed sleeps: the value
    # is delivered when the server says it is.
    proc conflated_wait_delivered {base delta {what "value"}} {
        wait_for_condition 200 20 {
            [dict get [conflated_stats] delivered] >= $base + $delta
        } else {
            fail "$what was not delivered"
        }
    }

    proc conflated_deferring_client {} {
        set client [valkey_deferring_client]
        test_defer [list catch [list $client close]]
        return $client
    }

    proc conflated_drain_client {client timeout_ms needle} {
        set fd [$client channel]
        fconfigure $fd -blocking 0 -translation binary
        set deadline [expr {[clock milliseconds] + $timeout_ms}]
        set data {}
        set scanned 0
        while {[clock milliseconds] < $deadline} {
            set chunk {}
            # Read back-to-back while the socket has data: a fixed sleep per
            # chunk throttles large backlogs enough to race the timeout.
            if {[catch {$client rawread 262144} chunk] == 0 && $chunk ne {}} {
                append data $chunk
                if {[string first $needle $data $scanned] >= 0} { return $data }
                set scanned [expr {[string length $data] - [string length $needle] + 1}]
                if {$scanned < 0} { set scanned 0 }
            } else {
                after 5
            }
        }
        fail "timed out waiting for '$needle' from the subscriber"
    }

    proc conflated_accept {chan addr port} {
        close $chan
    }

    # Active defrag needs a jemalloc built with defrag support: a system
    # jemalloc, or a build without the feature, refuses to enable it. Ask the
    # server instead of guessing from the allocator name alone.
    proc conflated_defrag_available {} {
        if {![string match {*jemalloc*} [s mem_allocator]]} { return 0 }
        if {[catch {r config get activedefrag} old] || [llength $old] != 2} { return 0 }
        if {[catch {r config set activedefrag yes}]} { return 0 }
        r config set activedefrag [lindex $old 1]
        return 1
    }

    # Enables active defrag regardless of the fragmentation ratio and waits for
    # one whole conflated walk, so state built before the call has been visited.
    # A walk already in progress is stopped first, so the fresh one starts after
    # the state was built. The settings are restored when the test ends.
    proc conflated_defrag_visit {what} {
        test_config_set r activedefrag no
        wait_for_condition 100 10 {
            [s active_defrag_running] eq 0
        } else {
            fail "active defrag did not stop before the next walk"
        }
        set scanned0 [dict get [conflated_stats] defrag_scanned]
        set runs0 [dict get [conflated_stats] defrag_runs]
        test_config_set r active-defrag-threshold-lower 0
        test_config_set r active-defrag-ignore-bytes 1
        test_config_set r activedefrag yes
        wait_for_condition 400 20 {
            [dict get [conflated_stats] defrag_runs] > $runs0 &&
            [dict get [conflated_stats] defrag_scanned] > $scanned0
        } else {
            fail "active defrag did not complete a walk over $what"
        }
    }

    test "stock and conflated subscriptions are mutually exclusive on exact channels" {
        test_config_set r conflated-pubsub-interval-ms 0
        test_config_set r conflated-pubsub-auto ""
        set rd [conflated_deferring_client]
        $rd SUBSCRIBE dup
        assert_equal {subscribe dup 1} [$rd read]

        r config set conflated-pubsub-interval-ms 100
        r config set conflated-pubsub-auto "default dup 100"
        $rd SUBSCRIBE dup
        assert_equal {subscribe dup 1} [$rd read]
        assert_equal {dup 0} [r pubsub numsub dup]
        assert_equal {dup 1} [r pubsub cnumsub dup]
        set delivered0 [dict get [conflated_stats] delivered]
        assert_equal 1 [r publish dup one]
        conflated_wait_delivered $delivered0 1
        assert_equal {message dup one} [$rd read]

        # Switch back to the stock index with the plain command.
        r config set conflated-pubsub-auto ""
        $rd SUBSCRIBE dup
        assert_equal {subscribe dup 1} [$rd read]
        assert_equal {dup 1} [r pubsub numsub dup]
        assert_equal {dup 0} [r pubsub cnumsub dup]
        assert_equal 1 [r publish dup two]
        assert_equal {message dup two} [$rd read]

        $rd close
    }

    test "stock and conflated subscriptions are mutually exclusive on patterns" {
        test_config_set r conflated-pubsub-interval-ms 0
        test_config_set r conflated-pubsub-auto ""
        set rd [conflated_deferring_client]
        $rd PSUBSCRIBE dup:*
        assert_equal {psubscribe dup:* 1} [$rd read]

        r config set conflated-pubsub-interval-ms 100
        r config set conflated-pubsub-auto "default dup:* 100"
        $rd PSUBSCRIBE dup:*
        assert_equal {psubscribe dup:* 1} [$rd read]
        assert_equal 0 [r pubsub numpat]
        assert_equal 1 [r pubsub cnumpat]
        set delivered0 [dict get [conflated_stats] delivered]
        assert_equal 1 [r publish dup:x one]
        conflated_wait_delivered $delivered0 1
        assert_equal {pmessage dup:* dup:x one} [$rd read]

        r config set conflated-pubsub-auto ""
        $rd PSUBSCRIBE dup:*
        assert_equal {psubscribe dup:* 1} [$rd read]
        assert_equal 1 [r pubsub numpat]
        assert_equal 0 [r pubsub cnumpat]
        assert_equal 1 [r publish dup:x two]
        assert_equal {pmessage dup:* dup:x two} [$rd read]

        $rd close
    }

    test "stock and conflated subscriptions are mutually exclusive on shard channels" {
        test_config_set r conflated-pubsub-interval-ms 0
        test_config_set r conflated-pubsub-auto ""
        set rd [conflated_deferring_client]
        $rd SSUBSCRIBE sdup
        assert_equal {ssubscribe sdup 1} [$rd read]

        r config set conflated-pubsub-interval-ms 100
        r config set conflated-pubsub-auto "default sdup 100"
        $rd SSUBSCRIBE sdup
        assert_equal {ssubscribe sdup 1} [$rd read]
        assert_equal {sdup 0} [r pubsub shardnumsub sdup]
        assert_equal {sdup 1} [r pubsub cshardnumsub sdup]
        set delivered0 [dict get [conflated_stats] delivered]
        assert_equal 1 [r spublish sdup one]
        conflated_wait_delivered $delivered0 1
        assert_equal {smessage sdup one} [$rd read]

        r config set conflated-pubsub-auto ""
        $rd SSUBSCRIBE sdup
        assert_equal {ssubscribe sdup 1} [$rd read]
        assert_equal {sdup 1} [r pubsub shardnumsub sdup]
        assert_equal {sdup 0} [r pubsub cshardnumsub sdup]
        assert_equal 1 [r spublish sdup two]
        assert_equal {smessage sdup two} [$rd read]

        $rd close
    }

    test "drop_oldest never admits a payload above the byte cap" {
        test_config_set r conflated-pubsub-interval-ms 60000
        test_config_set r conflated-pubsub-overflow-policy drop_oldest
        test_config_set r conflated-pubsub-max-pending-bytes 1000
        test_config_set r conflated-pubsub-max-total-pending-bytes 0
        test_config_set r conflated-pubsub-max-pending-keys 0
        test_config_set r conflated-pubsub-max-total-pending-keys 0
        set rd [conflated_deferring_client]
        $rd CSUBSCRIBE cap:a cap:b
        assert_equal {subscribe cap:a 1} [$rd read]
        assert_equal {subscribe cap:b 2} [$rd read]

        # cap:a due is older; the 1000-byte update needs both slots evicted.
        assert_equal 1 [r publish cap:a [string repeat a 800]]
        assert_equal 1 [r publish cap:b [string repeat b 100]]
        assert_equal 1 [r publish cap:a [string repeat c 1000]]
        assert {[dict get [conflated_stats] pending_bytes] <= 1000}

        # A payload larger than the cap itself must not evict live values.
        set evicted [dict get [conflated_stats] evicted]
        set dropped0 [dict get [conflated_stats] dropped]
        assert_equal 0 [r publish cap:a [string repeat d 3000]]
        assert_equal $evicted [dict get [conflated_stats] evicted]
        assert {[dict get [conflated_stats] pending_bytes] <= 1000}
        assert_equal [expr {$dropped0 + 1}] [dict get [conflated_stats] dropped]

        $rd close
    }

    test "publishing with interval 0 does not queue undeliverable values" {
        test_config_set r conflated-pubsub-interval-ms 1000
        set rd [conflated_deferring_client]
        $rd CSUBSCRIBE itest
        assert_equal {subscribe itest 1} [$rd read]

        # Publish, observe the pending value and disable delivery in one EXEC:
        # the timer cannot deliver "old" between the publish and the CONFIG SET.
        r multi
        r publish itest old
        r pubsub conflated
        r config set conflated-pubsub-interval-ms 0
        set res [r exec]
        assert_equal 1 [lindex $res 0]
        assert {[dict get [dict create {*}[lindex $res 1]] pending] >= 1}
        assert_equal OK [lindex $res 2]

        assert_equal 0 [dict get [conflated_stats] pending]
        assert_equal 0 [dict get [conflated_stats] pending_bytes]
        assert_equal 0 [r publish itest disabled]
        assert_equal 0 [dict get [conflated_stats] pending]
        assert_equal 0 [dict get [conflated_stats] pending_bytes]

        # Re-enable without re-subscribing: the captured 1000 ms interval is
        # what the slot already has.
        r config set conflated-pubsub-interval-ms 50
        set delivered0 [dict get [conflated_stats] delivered]
        assert_equal 1 [r publish itest new]
        conflated_wait_delivered $delivered0 1
        assert_equal {message itest new} [$rd read]
        $rd close
    }

    test "interval 0 drops pattern payloads but keeps learned channels" {
        test_config_set r conflated-pubsub-interval-ms 1000
        set rd [conflated_deferring_client]
        $rd CPSUBSCRIBE ptest:*
        assert_equal {psubscribe ptest:* 1} [$rd read]

        # Same as above: the publish and the disabling CONFIG SET run together.
        r multi
        r publish ptest:a old
        r pubsub conflated
        r config set conflated-pubsub-interval-ms 0
        set res [r exec]
        assert_equal 1 [lindex $res 0]
        set stats [dict create {*}[lindex $res 1]]
        assert_equal 1 [dict get $stats pending]
        assert_equal 1 [dict get $stats pattern_entries]
        assert_equal OK [lindex $res 2]

        assert_equal 0 [dict get [conflated_stats] pending]
        assert_equal 0 [dict get [conflated_stats] pending_bytes]
        assert_equal 1 [dict get [conflated_stats] pattern_entries]
        assert_equal 0 [r publish ptest:a disabled]

        r config set conflated-pubsub-interval-ms 50
        set delivered0 [dict get [conflated_stats] delivered]
        assert_equal 1 [r publish ptest:b new]
        conflated_wait_delivered $delivered0 1
        assert_equal {pmessage ptest:* ptest:b new} [$rd read]
        $rd close
    }

    test "failed CONFIG SET keeps pending values" {
        test_config_set r conflated-pubsub-interval-ms 60000
        set rd [conflated_deferring_client]
        $rd CSUBSCRIBE atomic
        assert_equal {subscribe atomic 1} [$rd read]
        assert_equal 1 [r publish atomic value]
        assert_equal 1 [dict get [conflated_stats] pending]

        set listener [socket -server conflated_accept 0]
        test_defer [list catch [list close $listener]]
        set busy_port [lindex [fconfigure $listener -sockname] 2]
        assert_error {*CONFIG SET failed*Unable to listen on this port*} {
            r config set conflated-pubsub-interval-ms 0 port $busy_port
        }
        close $listener

        assert_equal 60000 [lindex [r config get conflated-pubsub-interval-ms] 1]
        assert_equal 1 [dict get [conflated_stats] pending]
        r config set conflated-pubsub-interval-ms 0
        assert_equal 0 [dict get [conflated_stats] pending]
        $rd close
    }

    test "config file rejects a malformed quoted rule" {
        set dir [tmpdir "conflated-hardening"]
        set cfg [file join $dir "valkey.conf"]
        set f [open $cfg w]
        puts $f "port 0"
        puts $f "dir $dir"
        puts $f "save \"\""
        puts $f "appendonly no"
        puts $f {conflated-pubsub-auto "a \"b 10"}
        close $f
        set result [catch {exec $::VALKEY_SERVER_BIN $cfg 2>@1} output]
        file delete -force $dir
        assert_equal 1 $result
        assert_match {*Invalid quoted argument*} $output
    }

    test "config file rejects an embedded NUL in a wrapped rule" {
        set dir [tmpdir "conflated-hardening"]
        set cfg [file join $dir "valkey.conf"]
        set f [open $cfg w]
        puts $f "port 0"
        puts $f "dir $dir"
        puts $f "save \"\""
        puts $f "appendonly no"
        puts $f {conflated-pubsub-auto "* feed:* 10\x00 ignored"}
        close $f
        set result [catch {exec $::VALKEY_SERVER_BIN $cfg 2>@1} output]
        file delete -force $dir
        assert_equal 1 $result
        assert_match {*Invalid quoted argument*} $output
    }

    test "CPUNSUBSCRIBE one pattern preserves another pattern's null queue" {
        test_config_set r conflated-pubsub-interval-ms 50
        set rd [conflated_deferring_client]
        $rd CPSUBSCRIBE keep:*
        assert_equal {psubscribe keep:* 1} [$rd read]
        $rd CPSUBSCRIBE drop:*
        assert_equal {psubscribe drop:* 2} [$rd read]
        set delivered0 [dict get [conflated_stats] delivered]
        assert_equal 1 [r publish keep:a one]
        assert_equal 1 [r publish drop:a two]
        conflated_wait_delivered $delivered0 2 "values before the unsubscribe"
        set got [list [$rd read] [$rd read]]
        assert {[lsearch -exact $got {pmessage keep:* keep:a one}] >= 0}
        assert {[lsearch -exact $got {pmessage drop:* drop:a two}] >= 0}

        $rd CPUNSUBSCRIBE drop:*
        assert_match {punsubscribe drop:* *} [$rd read]
        test_config_set r conflated-pubsub-max-pending-keys 1
        test_config_set r conflated-pubsub-overflow-policy drop_newest
        set delivered0 [dict get [conflated_stats] delivered]
        assert_equal 1 [r publish keep:b three]
        conflated_wait_delivered $delivered0 1
        assert_equal {pmessage keep:* keep:b three} [$rd read]
        assert_equal 1 [dict get [conflated_stats] pattern_entries]
        $rd close
    }

    test "RESET clears pending conflated state" {
        test_config_set r conflated-pubsub-interval-ms 60000
        set rd [conflated_deferring_client]
        $rd CSUBSCRIBE reset:ch
        assert_equal {subscribe reset:ch 1} [$rd read]
        $rd CPSUBSCRIBE reset:*
        assert_equal {psubscribe reset:* 2} [$rd read]
        assert_equal 2 [r publish reset:ch value]
        assert {[dict get [conflated_stats] pending] >= 1}
        $rd RESET
        assert_equal RESET [$rd read]
        assert_equal 0 [dict get [conflated_stats] pending]
        assert_equal 0 [dict get [conflated_stats] pending_bytes]
        $rd close
    }

    test "pattern slots survive active defrag with pending and null entries" {
        if {![conflated_defrag_available]} {
            skip "active defrag unavailable"
        }
        test_config_set r conflated-pubsub-interval-ms 60000
        set rd [conflated_deferring_client]
        $rd CPSUBSCRIBE pdefrag:*
        assert_equal {psubscribe pdefrag:* 1} [$rd read]
        for {set i 0} {$i < 50} {incr i} { r publish pdefrag:$i "v$i" }
        assert_equal 50 [dict get [conflated_stats] pending]
        # Defrag walks the client while all 50 entries hold a pending payload.
        conflated_defrag_visit "the pending pattern entries"

        # Deliver them, which moves the entries to the null queue, and let
        # defrag walk that state as well.
        set delivered0 [dict get [conflated_stats] delivered]
        r config set conflated-pubsub-interval-ms 50
        conflated_wait_delivered $delivered0 50 "pattern values"
        for {set i 0} {$i < 50} {incr i} { $rd read }
        r config set conflated-pubsub-interval-ms 60000
        for {set i 50} {$i < 100} {incr i} { r publish pdefrag:$i "v$i" }
        assert_equal 50 [dict get [conflated_stats] pending]
        conflated_defrag_visit "the null-queue pattern entries"
        set delivered0 [dict get [conflated_stats] delivered]
        r config set conflated-pubsub-interval-ms 50
        conflated_wait_delivered $delivered0 50 "refilled pattern values"
        for {set i 50} {$i < 100} {incr i} { $rd read }
        $rd close
    }

    test "three intervals use their own due buckets" {
        test_config_set r conflated-pubsub-interval-ms 1000
        test_config_set r conflated-pubsub-auto "default fast:* 50 default mid:* 300 default slow:* 1000"
        set rd [conflated_deferring_client]
        $rd SUBSCRIBE fast:x
        assert_equal {subscribe fast:x 1} [$rd read]
        $rd SUBSCRIBE mid:x
        assert_equal {subscribe mid:x 2} [$rd read]
        $rd SUBSCRIBE slow:x
        assert_equal {subscribe slow:x 3} [$rd read]
        set delivered0 [dict get [conflated_stats] delivered]
        # Queue in reverse due order in one EXEC; publish order must not decide
        # delivery order.
        r multi
        assert_equal QUEUED [r publish slow:x s]
        assert_equal QUEUED [r publish mid:x m]
        assert_equal QUEUED [r publish fast:x f]
        assert_equal {1 1 1} [r exec]
        conflated_wait_delivered $delivered0 1 "fast value"
        assert_equal {message fast:x f} [$rd read]
        conflated_wait_delivered $delivered0 2 "mid value"
        assert_equal {message mid:x m} [$rd read]
        # The 1000 ms bucket is the last one due.
        conflated_wait_delivered $delivered0 3 "slow value"
        assert_equal {message slow:x s} [$rd read]
        $rd close
    }

    test "heap promotes a later bucket with an earlier due" {
        test_config_set r conflated-pubsub-interval-ms 1000
        test_config_set r conflated-pubsub-auto "default fast:* 50 default slow:* 1000"
        set rd [conflated_deferring_client]
        $rd SUBSCRIBE slow:x
        assert_equal {subscribe slow:x 1} [$rd read]
        $rd SUBSCRIBE fast:x
        assert_equal {subscribe fast:x 2} [$rd read]
        set delivered0 [dict get [conflated_stats] delivered]
        # Enqueue both in one EXEC so a test-runner pause cannot make the slow
        # value due before the fast one.
        r multi
        assert_equal QUEUED [r publish slow:x s]
        assert_equal QUEUED [r publish fast:x f]
        assert_equal {1 1} [r exec]
        # fast:x was queued second but is due first.
        conflated_wait_delivered $delivered0 1 "fast value"
        assert_equal {message fast:x f} [$rd read]
        conflated_wait_delivered $delivered0 2 "slow value"
        assert_equal {message slow:x s} [$rd read]
        $rd close
    }

    test "per-rule interval is honored under a larger global interval" {
        test_config_set r conflated-pubsub-interval-ms 60000
        test_config_set r conflated-pubsub-auto "default fast:* 30"
        set rd [conflated_deferring_client]
        $rd SUBSCRIBE fast:x
        assert_equal {subscribe fast:x 1} [$rd read]
        assert_equal {fast:x 1} [r pubsub cnumsub fast:x]
        set delivered0 [dict get [conflated_stats] delivered]
        assert_equal 1 [r publish fast:x value]
        conflated_wait_delivered $delivered0 1
        assert_equal {message fast:x value} [$rd read]
        $rd close
    }

    test "CCHANNELS, CNUMPAT and CSHARDCHANNELS expose conflated state" {
        test_config_set r conflated-pubsub-interval-ms 100
        set rd [conflated_deferring_client]
        $rd CSUBSCRIBE chan:a
        assert_equal {subscribe chan:a 1} [$rd read]
        $rd CPSUBSCRIBE pat:*
        assert_equal {psubscribe pat:* 2} [$rd read]
        $rd CSSUBSCRIBE shard:a
        assert_equal {ssubscribe shard:a 1} [$rd read]
        assert_equal {chan:a} [r pubsub cchannels chan:*]
        assert_equal 1 [r pubsub cnumpat]
        assert_equal {shard:a} [r pubsub cshardchannels shard:*]
        $rd close
    }

    test "PSUBSCRIBE auto rule routes the pattern subscription" {
        test_config_set r conflated-pubsub-interval-ms 100
        test_config_set r conflated-pubsub-auto "default tick:* 100"
        set rd [conflated_deferring_client]
        $rd PSUBSCRIBE tick:*
        assert_equal {psubscribe tick:* 1} [$rd read]
        assert_equal 0 [r pubsub numpat]
        assert_equal 1 [r pubsub cnumpat]
        set delivered0 [dict get [conflated_stats] delivered]
        assert_equal 1 [r publish tick:x value]
        conflated_wait_delivered $delivered0 1
        assert_equal {pmessage tick:* tick:x value} [$rd read]
        $rd close
    }

    test "ordered auto rules reject malformed input" {
        assert_error {*expected*} {r config set conflated-pubsub-auto "a b"}
        assert_error {*interval*} {r config set conflated-pubsub-auto "a b -1"}
        assert_error {*Invalid quoted*} {r config set conflated-pubsub-auto "a \"b 10"}
    }


    test "ACL revocation removes exact and pattern conflated pending values" {
        test_config_set r conflated-pubsub-interval-ms 60000
        r acl setuser revoke on nopass resetchannels &ok:* +@pubsub
        test_defer {catch {r acl deluser revoke}}
        set rd [conflated_deferring_client]
        $rd AUTH revoke x
        assert_equal OK [$rd read]
        $rd CSUBSCRIBE ok:exact
        assert_equal {subscribe ok:exact 1} [$rd read]
        $rd CPSUBSCRIBE ok:*
        assert_equal {psubscribe ok:* 2} [$rd read]
        assert_equal 2 [r publish ok:exact value]
        assert {[dict get [conflated_stats] pending] >= 1}
        r acl setuser revoke resetchannels &other:* +@pubsub
        wait_for_condition 50 100 {
            [dict get [conflated_stats] pending] == 0 &&
            [dict get [conflated_stats] pending_bytes] == 0
        } else {
            fail "ACL revocation left pending values"
        }
        assert_equal {ok:exact 0} [r pubsub cnumsub ok:exact]
        assert_equal 0 [r pubsub cnumpat]
        set info [r client list]
        assert {![string match {*csub=1*} $info]}
        assert {![string match {*cpsub=1*} $info]}
        $rd close
    }

    test "global key cap bounds exact slots; per-client cap is pattern-only" {
        test_config_set r conflated-pubsub-interval-ms 60000
        test_config_set r conflated-pubsub-overflow-policy drop_newest
        test_config_set r conflated-pubsub-max-pending-bytes 0
        test_config_set r conflated-pubsub-max-total-pending-bytes 0
        test_config_set r conflated-pubsub-max-total-pending-keys 2
        test_config_set r conflated-pubsub-max-pending-keys 2
        set dropped0 [dict get [conflated_stats] dropped]
        set rd [conflated_deferring_client]
        $rd CSUBSCRIBE e1 e2 e3
        assert_equal {subscribe e1 1} [$rd read]
        assert_equal {subscribe e2 2} [$rd read]
        assert_equal {subscribe e3 3} [$rd read]
        assert_equal 1 [r publish e1 one]
        assert_equal 1 [r publish e2 two]
        assert_equal 0 [r publish e3 three]
        assert_equal 2 [dict get [conflated_stats] pending]
        assert_equal 1 [expr {[dict get [conflated_stats] dropped] - $dropped0}]
        # Exact slots are bounded by the global cap; the per-client key cap is
        # documented as pattern entries only.
        r config set conflated-pubsub-max-total-pending-keys 0
        $rd CSUBSCRIBE e4 e5 e6
        for {set i 4} {$i <= 6} {incr i} { $rd read }
        for {set i 4} {$i <= 6} {incr i} { assert_equal 1 [r publish e$i v] }
        assert_equal 5 [dict get [conflated_stats] pending]
        $rd close
    }

    test "delivered pattern entries do not consume the global pending key cap" {
        test_config_set r conflated-pubsub-interval-ms 50
        set rd [conflated_deferring_client]
        $rd CPSUBSCRIBE gcap:*
        assert_equal {psubscribe gcap:* 1} [$rd read]
        set delivered0 [dict get [conflated_stats] delivered]
        for {set i 0} {$i < 100} {incr i} { r publish "gcap:$i" x }
        conflated_wait_delivered $delivered0 100 "pattern values"
        for {set i 0} {$i < 100} {incr i} { $rd read }
        assert_equal 0 [dict get [conflated_stats] pending]
        assert_equal 100 [dict get [conflated_stats] pattern_entries]

        test_config_set r conflated-pubsub-interval-ms 60000
        test_config_set r conflated-pubsub-max-pending-bytes 0
        test_config_set r conflated-pubsub-max-total-pending-bytes 0
        test_config_set r conflated-pubsub-max-pending-keys 0
        test_config_set r conflated-pubsub-max-total-pending-keys 100
        set dropped0 [dict get [conflated_stats] dropped]
        $rd CSUBSCRIBE gcap-exact
        assert_equal {subscribe gcap-exact 2} [$rd read]
        assert_equal 1 [r publish gcap-exact value]
        set stats [conflated_stats]
        assert_equal 1 [dict get $stats pending]
        assert_equal 100 [dict get $stats pattern_entries]
        assert_equal $dropped0 [dict get $stats dropped]
        $rd close
    }

    test "lowered pattern cap does not block exact publishes" {
        test_config_set r conflated-pubsub-interval-ms 60000
        test_config_set r conflated-pubsub-max-pending-bytes 0
        test_config_set r conflated-pubsub-max-total-pending-bytes 0
        test_config_set r conflated-pubsub-max-pending-keys 0
        test_config_set r conflated-pubsub-max-total-pending-keys 0
        set rd [conflated_deferring_client]
        $rd CPSUBSCRIBE lowcap:*
        assert_equal {psubscribe lowcap:* 1} [$rd read]
        for {set i 0} {$i < 5} {incr i} { r publish "lowcap:$i" x }
        assert_equal 5 [dict get [conflated_stats] pattern_entries]
        test_config_set r conflated-pubsub-max-pending-keys 2
        $rd CSUBSCRIBE lowcap-exact
        assert_equal {subscribe lowcap-exact 2} [$rd read]
        set dropped0 [dict get [conflated_stats] dropped]
        assert_equal 1 [r publish lowcap-exact value]
        assert_equal 6 [dict get [conflated_stats] pending]
        assert_equal 5 [dict get [conflated_stats] pattern_entries]
        assert_equal $dropped0 [dict get [conflated_stats] dropped]
        $rd close
    }

    test "raising the global interval does not delay a faster rule" {
        test_config_set r conflated-pubsub-interval-ms 500
        test_config_set r conflated-pubsub-auto "default fast:* 30"
        set rd [conflated_deferring_client]
        $rd SUBSCRIBE fast:x
        assert_equal {subscribe fast:x 1} [$rd read]
        set delivered0 [dict get [conflated_stats] delivered]
        r multi
        assert_equal QUEUED [r publish fast:x value]
        assert_equal QUEUED [r pubsub conflated]
        assert_equal QUEUED [r config set conflated-pubsub-interval-ms 1000]
        set res [r exec]
        assert_equal 1 [lindex $res 0]
        set mid [dict create {*}[lindex $res 1]]
        assert_equal 1 [dict get $mid pending]
        assert_equal OK [lindex $res 2]
        wait_for_condition 50 10 {
            [dict get [conflated_stats] delivered] >= $delivered0 + 1
        } else {
            fail "the captured 30 ms rule was delayed by the larger global interval"
        }
        assert_equal {message fast:x value} [$rd read]
        $rd close
    }

    test "drop_newest recycles a delivered pattern entry" {
        test_config_set r conflated-pubsub-interval-ms 60000
        test_config_set r conflated-pubsub-overflow-policy drop_newest
        test_config_set r conflated-pubsub-max-pending-keys 1
        test_config_set r conflated-pubsub-max-pending-bytes 0
        test_config_set r conflated-pubsub-max-total-pending-keys 0
        set rd [conflated_deferring_client]
        $rd CPSUBSCRIBE rec:*
        assert_equal {psubscribe rec:* 1} [$rd read]
        # Deliver the first value on demand; the entry is now in the null queue
        # and the slot's own 60 s interval keeps the next one pending.
        set delivered0 [dict get [conflated_stats] delivered]
        assert_equal 1 [r publish rec:a one]
        r config set conflated-pubsub-interval-ms 50
        conflated_wait_delivered $delivered0 1
        assert_equal {pmessage rec:* rec:a one} [$rd read]
        r config set conflated-pubsub-interval-ms 60000
        set evicted [dict get [conflated_stats] evicted]
        assert_equal 1 [r publish rec:b two]
        assert_equal $evicted [dict get [conflated_stats] evicted]
        assert_equal 1 [dict get [conflated_stats] pattern_entries]
        assert_equal 1 [dict get [conflated_stats] pending]
        r config set conflated-pubsub-interval-ms 50
        conflated_wait_delivered $delivered0 2
        assert_equal {pmessage rec:* rec:b two} [$rd read]
        $rd close
    }

    test "CLIENT KILL with pending conflated values clears the queues" {
        test_config_set r conflated-pubsub-interval-ms 60000
        set rd [conflated_deferring_client]
        $rd CLIENT ID
        set id [$rd read]
        $rd CSUBSCRIBE kill:ch
        assert_equal {subscribe kill:ch 1} [$rd read]
        assert_equal 1 [r publish kill:ch value]
        assert {[dict get [conflated_stats] pending] >= 1}
        assert_equal 1 [r client kill id $id]
        wait_for_condition 50 100 {
            [dict get [conflated_stats] pending] == 0 &&
            [dict get [conflated_stats] pending_bytes] == 0
        } else {
            fail "killed client left pending values"
        }
        $rd close
    }

    test "long RAW channel names survive defrag and unsubscribe" {
        if {![conflated_defrag_available]} {
            skip "active defrag unavailable"
        }
        test_config_set r conflated-pubsub-interval-ms 60000
        set rd [conflated_deferring_client]
        set channels {}
        for {set i 0} {$i < 400} {incr i} {
            lappend channels "raw:$i:[string repeat x 220]"
        }
        $rd CSUBSCRIBE {*}$channels
        for {set i 0} {$i < 400} {incr i} { $rd read }
        assert_equal 400 [llength [r pubsub cchannels raw:*]]
        conflated_defrag_visit "the RAW-channel client"
        $rd CUNSUBSCRIBE {*}$channels
        for {set i 0} {$i < 400} {incr i} { $rd read }
        assert_equal {} [r pubsub cchannels raw:*]
        assert_equal 0 [dict get [conflated_stats] pending]
        assert_equal 0 [dict get [conflated_stats] pending_bytes]
        $rd close
    }

    test "backpressure threshold is configurable and defaults to 1mb" {
        assert_equal 1048576 [lindex [r config get conflated-pubsub-backpressure-bytes] 1]
        test_config_set r conflated-pubsub-backpressure-bytes 2mb
        assert_equal 2097152 [lindex [r config get conflated-pubsub-backpressure-bytes] 1]
        r config set conflated-pubsub-backpressure-bytes 0
        assert_equal 0 [lindex [r config get conflated-pubsub-backpressure-bytes] 1]
    }

    test "a payload above the threshold still enters an empty output buffer" {
        test_config_set r conflated-pubsub-interval-ms 50
        test_config_set r conflated-pubsub-backpressure-bytes 64
        set rd [conflated_deferring_client]
        $rd CSUBSCRIBE large
        assert_equal {subscribe large 1} [$rd read]
        set delivered0 [dict get [conflated_stats] delivered]
        set payload [string repeat x 200]
        assert_equal 1 [r publish large $payload]
        conflated_wait_delivered $delivered0 1 "oversized value"
        assert_equal [list message large $payload] [$rd read]
        $rd close
    }

    test "backpressure defers delivery and exposes the counter" {
        test_config_set r conflated-pubsub-interval-ms 20
        test_config_set r conflated-pubsub-backpressure-bytes 1mb
        set rd [conflated_deferring_client]
        $rd SUBSCRIBE bp
        assert_equal {subscribe bp 1} [$rd read]
        $rd CSUBSCRIBE bp2
        assert_equal {subscribe bp2 2} [$rd read]
        # Fill the output buffer with stock frames; bp2 is the only conflated
        # value that can increment the backpressure counter.
        set payload [string repeat x 4194304]
        for {set i 0} {$i < 4} {incr i} {
            assert_equal 1 [r publish bp $payload]
            after 40
        }
        set bp0 [dict get [conflated_stats] backpressure]
        assert_equal 1 [r publish bp2 small]
        wait_for_condition 100 20 {
            [dict get [conflated_stats] backpressure] > $bp0
        } else {
            fail "backpressure counter did not increase"
        }
        set raw [conflated_drain_client $rd 5000 "small"]
        assert_match {*message*bp2*small*} $raw
        wait_for_condition 100 20 {
            [dict get [conflated_stats] pending] == 0
        } else {
            fail "pending values did not drain"
        }
        $rd close
    }

    test "backpressure drains parked clients independently" {
        test_config_set r conflated-pubsub-interval-ms 20
        test_config_set r conflated-pubsub-backpressure-bytes 1mb
        set a [conflated_deferring_client]
        set b [conflated_deferring_client]
        # Fill the output buffers with stock subscriptions. Stock frames are
        # delivered immediately, so neither client has a conflated fill slot
        # that could be mistaken for the parked probe.
        $a SUBSCRIBE bpa_fill
        assert_equal {subscribe bpa_fill 1} [$a read]
        $b SUBSCRIBE bpb_fill
        assert_equal {subscribe bpb_fill 1} [$b read]
        $a CSUBSCRIBE bpa_park
        assert_equal {subscribe bpa_park 2} [$a read]
        $b CSUBSCRIBE bpb_park
        assert_equal {subscribe bpb_park 2} [$b read]

        set payload [string repeat x 4194304]
        for {set i 0} {$i < 4} {incr i} {
            assert_equal 1 [r publish bpa_fill $payload]
            assert_equal 1 [r publish bpb_fill $payload]
            after 40
        }

        set bp0 [dict get [conflated_stats] backpressure]
        assert_equal 1 [r publish bpa_park a2]
        assert_equal 1 [r publish bpb_park b2]
        wait_for_condition 100 20 {
            [dict get [conflated_stats] backpressure] >= $bp0 + 2
        } else {
            fail "both clients did not park their values"
        }

        # Drain only A. B must stay parked: a per-client list removes A without
        # disturbing B, and only B's probe remains pending and parked.
        set raw [conflated_drain_client $a 5000 "a2"]
        assert_match {*message*bpa_park*a2*} $raw
        wait_for_condition 100 20 {
            [dict get [conflated_stats] pending] == 1 &&
            [dict get [conflated_stats] parked] == 1
        } else {
            fail "B stopped being parked when A drained"
        }

        set raw [conflated_drain_client $b 5000 "b2"]
        assert_match {*message*bpb_park*b2*} $raw
        wait_for_condition 100 20 {
            [dict get [conflated_stats] pending] == 0 &&
            [dict get [conflated_stats] parked] == 0
        } else {
            fail "pending values did not drain"
        }
        $a close
        $b close
    }

    test "disabled conflated subscribe commands return one error" {
        test_config_set r conflated-pubsub-interval-ms 0
        assert_error {*CSUBSCRIBE is disabled*} {r CSUBSCRIBE a b}
        assert_equal PONG [r ping]
        assert_error {*CPSUBSCRIBE is disabled*} {r CPSUBSCRIBE a:* b:*}
        assert_equal PONG [r ping]
        assert_error {*CSSUBSCRIBE is disabled*} {r CSSUBSCRIBE a b}
        assert_equal PONG [r ping]
    }

    test "byte cap does not drain the null pattern queue" {
        test_config_set r conflated-pubsub-interval-ms 60000
        set rd [conflated_deferring_client]
        $rd CPSUBSCRIBE nullc:*
        assert_equal {psubscribe nullc:* 1} [$rd read]
        set delivered0 [dict get [conflated_stats] delivered]
        for {set i 0} {$i < 20} {incr i} { r publish "nullc:$i" x }
        # Shorten only for the initial drain; the subscription captured 60 s,
        # so the later byte-cap probe remains pending after the global is
        # restored.
        test_config_set r conflated-pubsub-interval-ms 50
        conflated_wait_delivered $delivered0 20 "null queue fill"
        for {set i 0} {$i < 20} {incr i} { $rd read }
        assert_equal 20 [dict get [conflated_stats] pattern_entries]

        test_config_set r conflated-pubsub-interval-ms 60000
        set exact {}
        for {set i 0} {$i < 16} {incr i} { lappend exact "bytecap:$i" }
        $rd CSUBSCRIBE {*}$exact
        for {set i 0} {$i < 16} {incr i} { $rd read }
        for {set i 0} {$i < 16} {incr i} { r publish "bytecap:$i" x }
        test_config_set r conflated-pubsub-max-pending-bytes 16
        test_config_set r conflated-pubsub-max-pending-keys 0
        test_config_set r conflated-pubsub-max-total-pending-keys 0
        test_config_set r conflated-pubsub-overflow-policy drop_oldest
        set dropped0 [dict get [conflated_stats] dropped]

        # The byte cap needs one eviction. Null pattern entries have no payload,
        # so recycling them cannot satisfy it; the exact victim must be used.
        assert_equal 1 [r publish nullc:new y]
        set stats [conflated_stats]
        assert_equal 16 [dict get $stats pending]
        assert_equal 16 [dict get $stats pending_bytes]
        assert_equal 21 [dict get $stats pattern_entries]
        assert_equal $dropped0 [dict get $stats dropped]
        $rd close
    }

    test "pattern cap is repaired before byte evictions" {
        test_config_set r conflated-pubsub-interval-ms 60000
        test_config_set r conflated-pubsub-max-pending-bytes 17
        test_config_set r conflated-pubsub-max-total-pending-bytes 0
        test_config_set r conflated-pubsub-max-pending-keys 1
        test_config_set r conflated-pubsub-max-total-pending-keys 0
        test_config_set r conflated-pubsub-overflow-policy drop_oldest
        set rd [conflated_deferring_client]
        set exact {}
        for {set i 0} {$i < 16} {incr i} { lappend exact "mix:$i" }
        $rd CSUBSCRIBE {*}$exact
        for {set i 0} {$i < 16} {incr i} { $rd read }
        $rd CPSUBSCRIBE mix:*
        assert_equal {psubscribe mix:* 17} [$rd read]
        for {set i 0} {$i < 16} {incr i} { r publish "mix:$i" x }
        assert_equal 1 [r publish mix:old x]
        assert_equal 17 [dict get [conflated_stats] pending_bytes]
        assert_equal 1 [dict get [conflated_stats] pattern_entries]

        # The new pattern channel needs one entry and 16 bytes. The pattern
        # cap must be repaired first, otherwise the byte branch can evict all
        # 16 exact values and still reject the publish at the attempt limit.
        set dropped0 [dict get [conflated_stats] dropped]
        assert_equal 1 [r publish mix:new [string repeat y 16]]
        set stats [conflated_stats]
        assert_equal 2 [dict get $stats pending]
        assert_equal 17 [dict get $stats pending_bytes]
        assert_equal 1 [dict get $stats pattern_entries]
        assert_equal $dropped0 [dict get $stats dropped]
        $rd close
    }

    test "pattern and byte eviction plan shares one budget" {
        test_config_set r conflated-pubsub-interval-ms 60000
        test_config_set r conflated-pubsub-max-pending-bytes 18
        test_config_set r conflated-pubsub-max-total-pending-bytes 0
        test_config_set r conflated-pubsub-max-pending-keys 1
        test_config_set r conflated-pubsub-max-total-pending-keys 0
        test_config_set r conflated-pubsub-overflow-policy drop_oldest
        set rd [conflated_deferring_client]
        set exact {}
        for {set i 0} {$i < 17} {incr i} { lappend exact "pexact:$i" }
        $rd CSUBSCRIBE {*}$exact
        for {set i 0} {$i < 17} {incr i} { $rd read }
        $rd CPSUBSCRIBE plan:*
        assert_equal {psubscribe plan:* 18} [$rd read]
        for {set i 0} {$i < 17} {incr i} { r publish "pexact:$i" x }
        assert_equal 1 [r publish plan:old x]
        assert_equal 18 [dict get [conflated_stats] pending]

        set dropped0 [dict get [conflated_stats] dropped]
        set evicted0 [dict get [conflated_stats] evicted]
        # One pattern victim plus sixteen exact victims is seventeen, above the
        # shared budget: reject before deleting anything.
        assert_equal 0 [r publish plan:new [string repeat y 17]]
        set stats [conflated_stats]
        assert_equal 18 [dict get $stats pending]
        assert_equal 1 [dict get $stats pattern_entries]
        assert_equal [expr {$dropped0 + 1}] [dict get $stats dropped]
        assert_equal $evicted0 [dict get $stats evicted]

        # Sixteen total victims fit the budget and leave two exact values plus
        # the new pattern value.
        assert_equal 1 [r publish plan:new [string repeat z 16]]
        set stats [conflated_stats]
        assert_equal 3 [dict get $stats pending]
        assert_equal 18 [dict get $stats pending_bytes]
        assert_equal 1 [dict get $stats pattern_entries]
        assert_equal [expr {$evicted0 + 16}] [dict get $stats evicted]
        $rd close
    }

    test "drop_oldest rechecks capacity after the last eviction" {
        test_config_set r conflated-pubsub-interval-ms 60000
        test_config_set r conflated-pubsub-max-pending-bytes 16
        test_config_set r conflated-pubsub-max-total-pending-bytes 0
        test_config_set r conflated-pubsub-max-pending-keys 0
        test_config_set r conflated-pubsub-max-total-pending-keys 0
        test_config_set r conflated-pubsub-overflow-policy drop_oldest
        set rd [conflated_deferring_client]
        set chans [list cap16:big]
        for {set i 0} {$i < 16} {incr i} { lappend chans "cap16:$i" }
        $rd CSUBSCRIBE {*}$chans
        for {set i 0} {$i < 17} {incr i} { $rd read }
        set dropped0 [dict get [conflated_stats] dropped]
        set evicted0 [dict get [conflated_stats] evicted]
        for {set i 0} {$i < 16} {incr i} {
            assert_equal 1 [r publish cap16:$i x]
        }
        assert_equal 16 [dict get [conflated_stats] pending]
        assert_equal 16 [dict get [conflated_stats] pending_bytes]
        # Sixteen one-byte values are evicted; the new value must be admitted.
        assert_equal 1 [r publish cap16:big [string repeat y 16]]
        assert_equal 1 [dict get [conflated_stats] pending]
        assert_equal 16 [dict get [conflated_stats] pending_bytes]
        assert_equal $dropped0 [dict get [conflated_stats] dropped]
        assert_equal [expr {$evicted0 + 16}] [dict get [conflated_stats] evicted]
        $rd close
    }

    test "drop_oldest does not evict the slot being updated for itself" {
        test_config_set r conflated-pubsub-interval-ms 60000
        test_config_set r conflated-pubsub-max-pending-bytes 10
        test_config_set r conflated-pubsub-max-total-pending-bytes 0
        test_config_set r conflated-pubsub-max-pending-keys 0
        test_config_set r conflated-pubsub-max-total-pending-keys 0
        test_config_set r conflated-pubsub-overflow-policy drop_oldest
        set rd [conflated_deferring_client]
        $rd CSUBSCRIBE self:a self:b
        assert_equal {subscribe self:a 1} [$rd read]
        assert_equal {subscribe self:b 2} [$rd read]
        assert_equal 1 [r publish self:a [string repeat a 5]]
        assert_equal 1 [r publish self:b [string repeat b 4]]
        assert_equal 9 [dict get [conflated_stats] pending_bytes]
        set evicted0 [dict get [conflated_stats] evicted]
        # self:a is the oldest slot; it must not be selected as its own victim.
        assert_equal 1 [r publish self:a [string repeat c 9]]
        assert_equal 1 [expr {[dict get [conflated_stats] evicted] - $evicted0}]
        assert_equal 1 [dict get [conflated_stats] pending]
        assert_equal 9 [dict get [conflated_stats] pending_bytes]
        $rd close
    }

    test "pattern key cap does not evict unrelated exact values" {
        test_config_set r conflated-pubsub-interval-ms 60000
        test_config_set r conflated-pubsub-max-pending-bytes 0
        test_config_set r conflated-pubsub-max-total-pending-bytes 0
        test_config_set r conflated-pubsub-max-pending-keys 1
        test_config_set r conflated-pubsub-max-total-pending-keys 0
        test_config_set r conflated-pubsub-overflow-policy drop_oldest
        set rd [conflated_deferring_client]
        $rd CSUBSCRIBE cap:e
        assert_equal {subscribe cap:e 1} [$rd read]
        $rd CPSUBSCRIBE cap:p1:*
        assert_equal {psubscribe cap:p1:* 2} [$rd read]
        $rd CPSUBSCRIBE cap:p2:*
        assert_equal {psubscribe cap:p2:* 3} [$rd read]
        assert_equal 1 [r publish cap:e [string repeat e 10]]
        assert_equal 1 [r publish cap:p1:a x]
        assert_equal 2 [dict get [conflated_stats] pending]
        assert_equal 11 [dict get [conflated_stats] pending_bytes]
        set evicted0 [dict get [conflated_stats] evicted]
        # The per-client pattern cap is full. The new pattern entry evicts the
        # old pattern entry, never the unrelated exact payload.
        assert_equal 1 [r publish cap:p2:a y]
        assert_equal 2 [dict get [conflated_stats] pending]
        assert_equal 11 [dict get [conflated_stats] pending_bytes]
        assert_equal [expr {$evicted0 + 1}] [dict get [conflated_stats] evicted]
        $rd close
    }

    test "defrag cursor walks a large pattern subscription table" {
        if {![conflated_defrag_available]} {
            skip "active defrag unavailable"
        }
        test_config_set r conflated-pubsub-interval-ms 60000
        set rd [conflated_deferring_client]
        set patterns {}
        for {set i 0} {$i < 20000} {incr i} { lappend patterns "bigdefrag:$i" }
        $rd CPSUBSCRIBE {*}$patterns
        for {set i 0} {$i < 20000} {incr i} { $rd read }
        # This is the table the cursor actually traverses: 20k pattern
        # subscriptions in the client and server indexes. A single pattern
        # with 20k nested channels would only defrag the nested hashtable and
        # would not exercise the resumable cursor.
        assert_equal 20000 [dict get [conflated_stats] patterns]
        conflated_defrag_visit "the large pattern subscription table"
        assert_equal 20000 [dict get [conflated_stats] patterns]
        $rd close
    }

    test "two clients on one channel keep independent intervals" {
        # Start from a known state so the delivered counter below only counts
        # this test's values.
        test_config_set r conflated-pubsub-interval-ms 0
        assert_equal 0 [dict get [conflated_stats] pending]
        r config set conflated-pubsub-interval-ms 60000
        r acl setuser f2fast on nopass resetchannels &f2:* +@pubsub
        r acl setuser f2slow on nopass resetchannels &f2:* +@pubsub
        test_defer {catch {r acl deluser f2fast}}
        test_defer {catch {r acl deluser f2slow}}
        test_config_set r conflated-pubsub-auto "f2fast f2:* 50 f2slow f2:* 60000"
        set fast [conflated_deferring_client]
        set slow [conflated_deferring_client]
        $fast AUTH f2fast x
        assert_equal OK [$fast read]
        $slow AUTH f2slow x
        assert_equal OK [$slow read]
        $fast SUBSCRIBE f2:ch
        assert_equal {subscribe f2:ch 1} [$fast read]
        $slow SUBSCRIBE f2:ch
        assert_equal {subscribe f2:ch 1} [$slow read]
        assert_equal {f2:ch 2} [r pubsub cnumsub f2:ch]

        # Both slots hold v1; only the 50 ms rule is due during this test.
        set delivered0 [dict get [conflated_stats] delivered]
        assert_equal 2 [r publish f2:ch v1]
        conflated_wait_delivered $delivered0 1 "fast v1"
        assert_equal {message f2:ch v1} [$fast read]

        assert_equal 2 [r publish f2:ch v2]
        conflated_wait_delivered $delivered0 2 "fast v2"
        assert_equal {message f2:ch v2} [$fast read]

        # The 60 s slot still holds only v2. Shortening the interval
        # reschedules it, and it must deliver v2 rather than the replaced v1.
        assert_equal 1 [dict get [conflated_stats] pending]
        r config set conflated-pubsub-interval-ms 50
        conflated_wait_delivered $delivered0 3 "slow v2"
        assert_equal {message f2:ch v2} [$slow read]
        $fast close
        $slow close
    }

    test "pattern cap with many exact values preserves the exact slots" {
        # Start from a known state so pending counts below are this test's.
        test_config_set r conflated-pubsub-interval-ms 0
        assert_equal 0 [dict get [conflated_stats] pending]
        r config set conflated-pubsub-interval-ms 60000
        test_config_set r conflated-pubsub-max-pending-bytes 0
        test_config_set r conflated-pubsub-max-total-pending-bytes 0
        test_config_set r conflated-pubsub-max-pending-keys 1
        test_config_set r conflated-pubsub-max-total-pending-keys 0
        test_config_set r conflated-pubsub-overflow-policy drop_oldest
        set rd [conflated_deferring_client]
        set channels {}
        for {set i 0} {$i < 5000} {incr i} { lappend channels "pexact:$i" }
        $rd CSUBSCRIBE {*}$channels
        for {set i 0} {$i < 5000} {incr i} { $rd read }
        $rd CPSUBSCRIBE pat1:* pat2:*
        assert_equal {psubscribe pat1:* 5001} [$rd read]
        assert_equal {psubscribe pat2:* 5002} [$rd read]
        for {set i 0} {$i < 5000} {incr i} { r publish pexact:$i x }
        assert_equal 5000 [dict get [conflated_stats] pending]
        assert_equal 1 [r publish pat1:a x]
        assert_equal 5001 [dict get [conflated_stats] pending]
        set evicted0 [dict get [conflated_stats] evicted]
        assert_equal 1 [r publish pat2:a y]
        assert_equal 5001 [dict get [conflated_stats] pending]
        assert_equal 5001 [dict get [conflated_stats] pending_bytes]
        assert_equal 1 [dict get [conflated_stats] pattern_entries]
        assert_equal [expr {$evicted0 + 1}] [dict get [conflated_stats] evicted]
        $rd close
    }

    test "CONFIG RESETSTAT clears conflated counters" {
        # Under DEBUG_FORCE_DEFRAG active defrag starts enabled and can scan a
        # client between RESETSTAT and the PUBSUB CONFLATED read, which would
        # make the defrag counters non-zero. Stop it first; the reset itself is
        # synchronous.
        test_config_set r activedefrag no
        test_config_set r conflated-pubsub-interval-ms 50
        set rd [conflated_deferring_client]
        $rd CSUBSCRIBE resetstat
        assert_equal {subscribe resetstat 1} [$rd read]
        set delivered0 [dict get [conflated_stats] delivered]
        assert_equal 1 [r publish resetstat value]
        conflated_wait_delivered $delivered0 1 "value before RESETSTAT"
        r config resetstat
        set stats [conflated_stats]
        assert_equal 0 [dict get $stats delivered]
        assert_equal 0 [dict get $stats replaced]
        assert_equal 0 [dict get $stats dropped]
        assert_equal 0 [dict get $stats evicted]
        assert_equal 0 [dict get $stats flush_truncated]
        assert_equal 0 [dict get $stats backpressure]
        assert_equal 0 [dict get $stats defrag_scanned]
        assert_equal 0 [dict get $stats defrag_runs]
        $rd close
    }

    test "CPSUBSCRIBE delivers RESP3 push frames" {
        test_config_set r conflated-pubsub-interval-ms 100
        set rd [conflated_deferring_client]
        $rd hello 3
        $rd read
        $rd CPSUBSCRIBE r3:*
        assert_equal {psubscribe r3:* 1} [$rd read]
        set delivered0 [dict get [conflated_stats] delivered]
        assert_equal 1 [r publish r3:a value]
        conflated_wait_delivered $delivered0 1 "RESP3 value"
        assert_equal {pmessage r3:* r3:a value} [$rd read]

        # readraw exposes the protocol prefix; a normal array must not pass as
        # a RESP3 push notification.
        $rd readraw 1
        set delivered0 [dict get [conflated_stats] delivered]
        assert_equal 1 [r publish r3:b second]
        conflated_wait_delivered $delivered0 1 "RESP3 push frame"
        set frame [$rd read]
        assert {[string index $frame 0] eq ">"}
        $rd close
    } undefined {resp3}

    test "config include keeps parent auto rules" {
        set dir [tmpdir "conflated-include"]
        set inc [file normalize [file join $dir "include.conf"]]
        set f [open $inc w]
        puts $f "conflated-pubsub-auto * * 25"
        close $f
        set lines [list \
            "conflated-pubsub-interval-ms" "100" \
            "conflated-pubsub-auto" "* safe:* 0" \
            "include" $inc \
            "conflated-pubsub-auto" "* other:* 50"]
        start_server [list config_lines $lines] {
            set rules [lindex [r config get conflated-pubsub-auto] 1]
            assert_equal {"*" "safe:*" 0 "*" "*" 25 "*" "other:*" 50} $rules
        }
        file delete -force $dir
    }

    test "config rewrite with include keeps an exact auto table" {
        set dir [tmpdir "conflated-rewrite"]
        set inc [file normalize [file join $dir "include.conf"]]
        set f [open $inc w]
        puts $f "conflated-pubsub-auto * included:* 25"
        close $f
        # Use the quoted spelling on purpose: the rewrite must recognize both
        # `include` and `"include"` and place the serialized block after it.
        set lines [list \
            "conflated-pubsub-auto" "* before:* 0" \
            "\"include\"" $inc]
        start_server [list config_lines $lines] {
            set before_rules [lindex [r config get conflated-pubsub-auto] 1]
            assert_match {*before:*} $before_rules
            assert_match {*included:*} $before_rules

            r config rewrite
            set f [open [srv 0 config_file] r]
            set content [read $f]
            close $f
            set include_pos [string first "include" $content]
            set reset_pos [string first "conflated-pubsub-auto \"\"" $content]
            assert {$include_pos >= 0}
            assert {$reset_pos > $include_pos}

            restart_server 0 true false
            set rules [lindex [r config get conflated-pubsub-auto] 1]
            assert_equal $before_rules $rules

            # A runtime replacement must survive a rewrite even though the
            # include still contributes rules on a fresh start.
            r config set conflated-pubsub-auto ""
            r config rewrite
            set f [open [srv 0 config_file] r]
            set content [read $f]
            close $f
            set count 0
            foreach line [split $content "\n"] {
                if {[string match "conflated-pubsub-auto *" $line]} { incr count }
            }
            assert_equal 1 $count
            assert_match {*conflated-pubsub-auto ""*} $content

            restart_server 0 true false
            assert_equal {} [lindex [r config get conflated-pubsub-auto] 1]
        }
        file delete -force $dir
    }

    test "config rewrite protects an empty table from a later include match" {
        set dir [tmpdir "conflated-rewrite-empty"]
        set inc [file normalize [file join $dir "added.conf"]]
        # The wildcard matches nothing at startup, so no rules are recorded.
        set lines [list "include" [file join $dir "*.conf"]]
        start_server [list config_lines $lines] {
            assert_equal {} [lindex [r config get conflated-pubsub-auto] 1]

            # A file matching the include appears before CONFIG REWRITE. The
            # rewrite must still write a reset after the include; otherwise the
            # next start would load a rule the live table never had.
            set f [open $inc w]
            puts $f "conflated-pubsub-auto * fresh:* 25"
            close $f
            r config rewrite
            set f [open [srv 0 config_file] r]
            set content [read $f]
            close $f
            assert_match {*conflated-pubsub-auto ""*} $content

            restart_server 0 true false
            assert_equal {} [lindex [r config get conflated-pubsub-auto] 1]
        }
        file delete -force $dir
    }

    test "config rewrite tracks an include that resets the auto table" {
        set dir [tmpdir "conflated-rewrite-reset"]
        set inc [file normalize [file join $dir "include.conf"]]
        set f [open $inc w]
        puts $f "conflated-pubsub-auto \"\""
        puts $f "conflated-pubsub-auto * included:* 25"
        close $f
        set lines [list \
            "conflated-pubsub-auto" "* parent:* 10" \
            "include" $inc]
        start_server [list config_lines $lines] {
            # The include clears the parent rule and adds one of its own, so
            # the table length does not grow. It still contributed a directive.
            set rules [lindex [r config get conflated-pubsub-auto] 1]
            assert_match {*included:*} $rules
            assert_no_match {*parent:*} $rules

            r config set conflated-pubsub-auto ""
            r config rewrite
            set f [open [srv 0 config_file] r]
            set content [read $f]
            close $f
            assert_match {*conflated-pubsub-auto ""*} $content

            restart_server 0 true false
            assert_equal {} [lindex [r config get conflated-pubsub-auto] 1]
        }
        file delete -force $dir
    }
}
