# r11 regression tests for conflated Pub/Sub hardening.
# Kept separate from unit/conflated-pubsub so each test sets its own state and
# can run alone with --only.

start_server {tags {"pubsub"}} {
    proc conflated_stats {} {
        return [dict create {*}[r pubsub conflated]]
    }

    test "stock and conflated subscriptions are mutually exclusive on exact channels" {
        r config set conflated-pubsub-interval-ms 0
        r config set conflated-pubsub-auto ""
        set rd [valkey_deferring_client]
        $rd SUBSCRIBE dup
        assert_equal {subscribe dup 1} [$rd read]

        r config set conflated-pubsub-interval-ms 100
        r config set conflated-pubsub-auto "default dup 100"
        $rd SUBSCRIBE dup
        assert_equal {subscribe dup 1} [$rd read]
        assert_equal {dup 0} [r pubsub numsub dup]
        assert_equal {dup 1} [r pubsub cnumsub dup]
        assert_equal 1 [r publish dup one]
        after 1200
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
        r config set conflated-pubsub-interval-ms 0
    }

    test "stock and conflated subscriptions are mutually exclusive on patterns" {
        r config set conflated-pubsub-interval-ms 0
        r config set conflated-pubsub-auto ""
        set rd [valkey_deferring_client]
        $rd PSUBSCRIBE dup:*
        assert_equal {psubscribe dup:* 1} [$rd read]

        r config set conflated-pubsub-interval-ms 100
        r config set conflated-pubsub-auto "default dup:* 100"
        $rd PSUBSCRIBE dup:*
        assert_equal {psubscribe dup:* 1} [$rd read]
        assert_equal 0 [r pubsub numpat]
        assert_equal 1 [r pubsub cnumpat]
        assert_equal 1 [r publish dup:x one]
        after 1200
        assert_equal {pmessage dup:* dup:x one} [$rd read]

        r config set conflated-pubsub-auto ""
        $rd PSUBSCRIBE dup:*
        assert_equal {psubscribe dup:* 1} [$rd read]
        assert_equal 1 [r pubsub numpat]
        assert_equal 0 [r pubsub cnumpat]
        assert_equal 1 [r publish dup:x two]
        assert_equal {pmessage dup:* dup:x two} [$rd read]

        $rd close
        r config set conflated-pubsub-interval-ms 0
    }

    test "stock and conflated subscriptions are mutually exclusive on shard channels" {
        r config set conflated-pubsub-interval-ms 0
        r config set conflated-pubsub-auto ""
        set rd [valkey_deferring_client]
        $rd SSUBSCRIBE sdup
        assert_equal {ssubscribe sdup 1} [$rd read]

        r config set conflated-pubsub-interval-ms 100
        r config set conflated-pubsub-auto "default sdup 100"
        $rd SSUBSCRIBE sdup
        assert_equal {ssubscribe sdup 1} [$rd read]
        assert_equal {sdup 0} [r pubsub shardnumsub sdup]
        assert_equal {sdup 1} [r pubsub cshardnumsub sdup]
        assert_equal 1 [r spublish sdup one]
        after 1200
        assert_equal {smessage sdup one} [$rd read]

        r config set conflated-pubsub-auto ""
        $rd SSUBSCRIBE sdup
        assert_equal {ssubscribe sdup 1} [$rd read]
        assert_equal {sdup 1} [r pubsub shardnumsub sdup]
        assert_equal {sdup 0} [r pubsub cshardnumsub sdup]
        assert_equal 1 [r spublish sdup two]
        assert_equal {smessage sdup two} [$rd read]

        $rd close
        r config set conflated-pubsub-interval-ms 0
    }

    test "drop_oldest never admits a payload above the byte cap" {
        r config set conflated-pubsub-interval-ms 60000
        r config set conflated-pubsub-overflow-policy drop_oldest
        r config set conflated-pubsub-max-pending-bytes 1000
        r config set conflated-pubsub-max-total-pending-bytes 0
        r config set conflated-pubsub-max-pending-keys 0
        r config set conflated-pubsub-max-total-pending-keys 0
        set rd [valkey_deferring_client]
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
        r config set conflated-pubsub-overflow-policy drop_newest
        r config set conflated-pubsub-max-pending-bytes 67108864
        r config set conflated-pubsub-max-total-pending-bytes 268435456
        r config set conflated-pubsub-max-pending-keys 100000
        r config set conflated-pubsub-max-total-pending-keys 1000000
        r config set conflated-pubsub-interval-ms 0
    }

    test "publishing with interval 0 does not queue undeliverable values" {
        r config set conflated-pubsub-interval-ms 1000
        set rd [valkey_deferring_client]
        $rd CSUBSCRIBE itest
        assert_equal {subscribe itest 1} [$rd read]
        assert_equal 1 [r publish itest old]
        assert {[dict get [conflated_stats] pending] >= 1}

        r config set conflated-pubsub-interval-ms 0
        assert_equal 0 [dict get [conflated_stats] pending]
        assert_equal 0 [dict get [conflated_stats] pending_bytes]
        assert_equal 0 [r publish itest disabled]
        assert_equal 0 [dict get [conflated_stats] pending]
        assert_equal 0 [dict get [conflated_stats] pending_bytes]

        # Re-enable without re-subscribing: the captured 1000 ms interval is
        # what the slot already has.
        r config set conflated-pubsub-interval-ms 50
        assert_equal 1 [r publish itest new]
        after 1500
        assert_equal {message itest new} [$rd read]
        $rd close
        r config set conflated-pubsub-interval-ms 0
    }

    test "interval 0 drops pattern payloads but keeps learned channels" {
        r config set conflated-pubsub-interval-ms 1000
        set rd [valkey_deferring_client]
        $rd CPSUBSCRIBE ptest:*
        assert_equal {psubscribe ptest:* 1} [$rd read]
        assert_equal 1 [r publish ptest:a old]
        assert_equal 1 [dict get [conflated_stats] pending]
        assert_equal 1 [dict get [conflated_stats] pattern_entries]

        r config set conflated-pubsub-interval-ms 0
        assert_equal 0 [dict get [conflated_stats] pending]
        assert_equal 0 [dict get [conflated_stats] pending_bytes]
        assert_equal 1 [dict get [conflated_stats] pattern_entries]
        assert_equal 0 [r publish ptest:a disabled]

        r config set conflated-pubsub-interval-ms 50
        assert_equal 1 [r publish ptest:b new]
        after 1500
        assert_equal {pmessage ptest:* ptest:b new} [$rd read]
        $rd close
        r config set conflated-pubsub-interval-ms 0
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

    test "CPUNSUBSCRIBE one pattern preserves another pattern's null queue" {
        r config set conflated-pubsub-interval-ms 50
        set rd [valkey_deferring_client]
        $rd CPSUBSCRIBE keep:*
        assert_equal {psubscribe keep:* 1} [$rd read]
        $rd CPSUBSCRIBE drop:*
        assert_equal {psubscribe drop:* 2} [$rd read]
        assert_equal 1 [r publish keep:a one]
        assert_equal 1 [r publish drop:a two]
        after 1200
        set got [list [$rd read] [$rd read]]
        assert {[lsearch -exact $got {pmessage keep:* keep:a one}] >= 0}
        assert {[lsearch -exact $got {pmessage drop:* drop:a two}] >= 0}

        $rd CPUNSUBSCRIBE drop:*
        assert_match {punsubscribe drop:* *} [$rd read]
        assert_equal 1 [r publish keep:b three]
        after 1200
        assert_equal {pmessage keep:* keep:b three} [$rd read]
        $rd close
        r config set conflated-pubsub-interval-ms 0
    }

    test "RESET clears pending conflated state" {
        r config set conflated-pubsub-interval-ms 60000
        set rd [valkey_deferring_client]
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
        r config set conflated-pubsub-interval-ms 0
    }

    test "pattern slots survive active defrag with pending and null entries" {
        r config set conflated-pubsub-interval-ms 1000
        set rd [valkey_deferring_client]
        $rd CPSUBSCRIBE pdefrag:*
        assert_equal {psubscribe pdefrag:* 1} [$rd read]
        set defrag0 [dict get [conflated_stats] defrag_scanned]
        for {set i 0} {$i < 50} {incr i} { r publish pdefrag:$i "v$i" }
        r config set activedefrag yes
        r config set active-defrag-threshold-lower 0
        r config set active-defrag-ignore-bytes 1
        wait_for_condition 200 20 {
            [dict get [conflated_stats] defrag_scanned] > $defrag0
        } else {
            fail "active defrag did not visit the conflated pattern client"
        }
        after 1500
        for {set i 0} {$i < 50} {incr i} { $rd read }
        # The first 50 entries are now in the null queue. Add 50 more,
        # deliver again, and let defrag touch both states.
        for {set i 50} {$i < 100} {incr i} { r publish pdefrag:$i "v$i" }
        after 1500
        for {set i 50} {$i < 100} {incr i} { $rd read }
        $rd close
        r config set activedefrag no
        r config set active-defrag-threshold-lower 10
        r config set active-defrag-ignore-bytes 100mb
        r config set conflated-pubsub-interval-ms 0
    }

    test "three intervals use their own due buckets" {
        r config set conflated-pubsub-interval-ms 1000
        r config set conflated-pubsub-auto "default fast:* 50 default mid:* 300 default slow:* 1000"
        set rd [valkey_deferring_client]
        $rd SUBSCRIBE fast:x
        assert_equal {subscribe fast:x 1} [$rd read]
        $rd SUBSCRIBE mid:x
        assert_equal {subscribe mid:x 2} [$rd read]
        $rd SUBSCRIBE slow:x
        assert_equal {subscribe slow:x 3} [$rd read]
        assert_equal 1 [r publish fast:x f]
        assert_equal 1 [r publish mid:x m]
        assert_equal 1 [r publish slow:x s]
        after 500
        set got [list [$rd read] [$rd read]]
        assert {[lsearch -exact $got {message fast:x f}] >= 0}
        assert {[lsearch -exact $got {message mid:x m}] >= 0}
        after 900
        assert_equal {message slow:x s} [$rd read]
        $rd close
        r config set conflated-pubsub-auto ""
        r config set conflated-pubsub-interval-ms 0
    }

    test "heap promotes a later bucket with an earlier due" {
        r config set conflated-pubsub-interval-ms 1000
        r config set conflated-pubsub-auto "default fast:* 50 default slow:* 1000"
        set rd [valkey_deferring_client]
        $rd SUBSCRIBE slow:x
        assert_equal {subscribe slow:x 1} [$rd read]
        $rd SUBSCRIBE fast:x
        assert_equal {subscribe fast:x 2} [$rd read]
        assert_equal 1 [r publish slow:x s]
        assert_equal 1 [r publish fast:x f]
        after 300
        assert_equal {message fast:x f} [$rd read]
        after 1000
        assert_equal {message slow:x s} [$rd read]
        $rd close
        r config set conflated-pubsub-auto ""
        r config set conflated-pubsub-interval-ms 0
    }

    test "per-rule interval is honored under a larger global interval" {
        r config set conflated-pubsub-interval-ms 1000
        r config set conflated-pubsub-auto "default fast:* 30"
        set rd [valkey_deferring_client]
        $rd SUBSCRIBE fast:x
        assert_equal {subscribe fast:x 1} [$rd read]
        assert_equal {fast:x 1} [r pubsub cnumsub fast:x]
        assert_equal 1 [r publish fast:x value]
        after 500
        assert_equal {message fast:x value} [$rd read]
        $rd close
        r config set conflated-pubsub-auto ""
        r config set conflated-pubsub-interval-ms 0
    }

    test "CCHANNELS, CNUMPAT and CSHARDCHANNELS expose conflated state" {
        r config set conflated-pubsub-interval-ms 100
        set rd [valkey_deferring_client]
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
        r config set conflated-pubsub-interval-ms 0
    }

    test "PSUBSCRIBE auto rule routes the pattern subscription" {
        r config set conflated-pubsub-interval-ms 100
        r config set conflated-pubsub-auto "default tick:* 100"
        set rd [valkey_deferring_client]
        $rd PSUBSCRIBE tick:*
        assert_equal {psubscribe tick:* 1} [$rd read]
        assert_equal 0 [r pubsub numpat]
        assert_equal 1 [r pubsub cnumpat]
        assert_equal 1 [r publish tick:x value]
        after 500
        assert_equal {pmessage tick:* tick:x value} [$rd read]
        $rd close
        r config set conflated-pubsub-auto ""
        r config set conflated-pubsub-interval-ms 0
    }

    test "ordered auto table wins over the single-line lists" {
        r config set conflated-pubsub-interval-ms 100
        r config set conflated-pubsub-auto-users "default=50"
        r config set conflated-pubsub-auto-patterns "list:*=50"
        r config set conflated-pubsub-auto "default table:* 100"
        set rd [valkey_deferring_client]
        $rd SUBSCRIBE list:x
        assert_equal {subscribe list:x 1} [$rd read]
        assert_equal {list:x 0} [r pubsub cnumsub list:x]
        $rd SUBSCRIBE table:x
        assert_equal {subscribe table:x 2} [$rd read]
        assert_equal {table:x 1} [r pubsub cnumsub table:x]
        $rd close
        r config set conflated-pubsub-auto ""
        r config set conflated-pubsub-auto-users ""
        r config set conflated-pubsub-auto-patterns ""
        r config set conflated-pubsub-interval-ms 0
    }

    test "single-line lists use AND and literal suffix semantics" {
        r config set conflated-pubsub-interval-ms 100
        r config set conflated-pubsub-auto ""
        r config set conflated-pubsub-auto-users "default=50"
        r config set conflated-pubsub-auto-patterns "tick:*=50,app=0,inv=abc"
        set rd [valkey_deferring_client]
        $rd SUBSCRIBE tick:x
        assert_equal {subscribe tick:x 1} [$rd read]
        assert_equal {tick:x 1} [r pubsub cnumsub tick:x]
        $rd SUBSCRIBE other:x
        assert_equal {subscribe other:x 2} [$rd read]
        assert_equal {other:x 0} [r pubsub cnumsub other:x]
        # A suffix that is not a positive decimal integer is a literal name.
        $rd SUBSCRIBE app=0
        assert_equal {subscribe app=0 3} [$rd read]
        assert_equal {app=0 1} [r pubsub cnumsub app=0]
        $rd SUBSCRIBE app
        assert_equal {subscribe app 4} [$rd read]
        assert_equal {app 0} [r pubsub cnumsub app]
        $rd SUBSCRIBE inv=abc
        assert_equal {subscribe inv=abc 5} [$rd read]
        assert_equal {inv=abc 1} [r pubsub cnumsub inv=abc]
        $rd SUBSCRIBE inv
        assert_equal {subscribe inv 6} [$rd read]
        assert_equal {inv 0} [r pubsub cnumsub inv]
        $rd close
        assert_error {*expected*} {r config set conflated-pubsub-auto "a b"}
        assert_error {*interval*} {r config set conflated-pubsub-auto "a b -1"}
        assert_error {*Invalid quoted*} {r config set conflated-pubsub-auto "a \"b 10"}
        r config set conflated-pubsub-auto-users ""
        r config set conflated-pubsub-auto-patterns ""
        r config set conflated-pubsub-interval-ms 0
    }

    test "ACL revocation removes exact and pattern conflated pending values" {
        r config set conflated-pubsub-interval-ms 60000
        r acl setuser revoke on nopass resetchannels &ok:* +@pubsub
        set rd [valkey_deferring_client]
        $rd AUTH revoke x
        assert_equal OK [$rd read]
        $rd CSUBSCRIBE ok:exact
        assert_equal {subscribe ok:exact 1} [$rd read]
        $rd CPSUBSCRIBE ok:*
        assert_equal {psubscribe ok:* 2} [$rd read]
        assert_equal 2 [r publish ok:exact value]
        assert {[dict get [conflated_stats] pending] >= 1}
        r acl setuser revoke resetchannels &other:* +@pubsub
        after 100
        assert_equal {ok:exact 0} [r pubsub cnumsub ok:exact]
        assert_equal 0 [r pubsub cnumpat]
        assert_equal 0 [dict get [conflated_stats] pending]
        assert_equal 0 [dict get [conflated_stats] pending_bytes]
        set info [r client list]
        assert {![string match {*csub=1*} $info]}
        assert {![string match {*cpsub=1*} $info]}
        $rd close
        r acl deluser revoke
        r config set conflated-pubsub-interval-ms 0
    }

    test "global key cap bounds exact slots; per-client cap is pattern-only" {
        set old_bytes [lindex [r config get conflated-pubsub-max-pending-bytes] 1]
        set old_total_bytes [lindex [r config get conflated-pubsub-max-total-pending-bytes] 1]
        set old_keys [lindex [r config get conflated-pubsub-max-pending-keys] 1]
        set old_total_keys [lindex [r config get conflated-pubsub-max-total-pending-keys] 1]
        r config set conflated-pubsub-interval-ms 60000
        r config set conflated-pubsub-overflow-policy drop_newest
        r config set conflated-pubsub-max-pending-bytes 0
        r config set conflated-pubsub-max-total-pending-bytes 0
        r config set conflated-pubsub-max-total-pending-keys 2
        r config set conflated-pubsub-max-pending-keys 2
        set dropped0 [dict get [conflated_stats] dropped]
        set rd [valkey_deferring_client]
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
        r config set conflated-pubsub-max-total-pending-keys $old_total_keys
        r config set conflated-pubsub-max-pending-keys $old_keys
        r config set conflated-pubsub-max-total-pending-bytes $old_total_bytes
        r config set conflated-pubsub-max-pending-bytes $old_bytes
        r config set conflated-pubsub-interval-ms 0
    }

    test "drop_newest recycles a delivered pattern entry" {
        set old_bytes [lindex [r config get conflated-pubsub-max-pending-bytes] 1]
        set old_keys [lindex [r config get conflated-pubsub-max-pending-keys] 1]
        set old_total_keys [lindex [r config get conflated-pubsub-max-total-pending-keys] 1]
        r config set conflated-pubsub-interval-ms 100
        r config set conflated-pubsub-overflow-policy drop_newest
        r config set conflated-pubsub-max-pending-keys 1
        r config set conflated-pubsub-max-pending-bytes 0
        r config set conflated-pubsub-max-total-pending-keys 0
        set rd [valkey_deferring_client]
        $rd CPSUBSCRIBE rec:*
        assert_equal {psubscribe rec:* 1} [$rd read]
        assert_equal 1 [r publish rec:a one]
        after 300
        assert_equal {pmessage rec:* rec:a one} [$rd read]
        set evicted [dict get [conflated_stats] evicted]
        assert_equal 1 [r publish rec:b two]
        assert_equal $evicted [dict get [conflated_stats] evicted]
        assert_equal 1 [dict get [conflated_stats] pattern_entries]
        assert_equal 1 [dict get [conflated_stats] pending]
        after 300
        assert_equal {pmessage rec:* rec:b two} [$rd read]
        $rd close
        r config set conflated-pubsub-max-pending-keys $old_keys
        r config set conflated-pubsub-max-total-pending-keys $old_total_keys
        r config set conflated-pubsub-max-pending-bytes $old_bytes
        r config set conflated-pubsub-interval-ms 0
    }

    test "CLIENT KILL with pending conflated values clears the queues" {
        r config set conflated-pubsub-interval-ms 60000
        set rd [valkey_deferring_client]
        $rd CLIENT ID
        set id [$rd read]
        $rd CSUBSCRIBE kill:ch
        assert_equal {subscribe kill:ch 1} [$rd read]
        assert_equal 1 [r publish kill:ch value]
        assert {[dict get [conflated_stats] pending] >= 1}
        assert_equal 1 [r client kill id $id]
        after 100
        assert_equal 0 [dict get [conflated_stats] pending]
        assert_equal 0 [dict get [conflated_stats] pending_bytes]
        $rd close
        r config set conflated-pubsub-interval-ms 0
    }

    test "long RAW channel names survive defrag and unsubscribe" {
        r config set conflated-pubsub-interval-ms 60000
        set rd [valkey_deferring_client]
        set channels {}
        for {set i 0} {$i < 400} {incr i} {
            lappend channels "raw:$i:[string repeat x 220]"
        }
        $rd CSUBSCRIBE {*}$channels
        for {set i 0} {$i < 400} {incr i} { $rd read }
        set defrag0 [dict get [conflated_stats] defrag_scanned]
        r config set activedefrag yes
        r config set active-defrag-threshold-lower 0
        r config set active-defrag-ignore-bytes 1
        wait_for_condition 200 20 {
            [dict get [conflated_stats] defrag_scanned] > $defrag0
        } else {
            fail "active defrag did not visit the RAW-channel client"
        }
        after 1000
        $rd CUNSUBSCRIBE {*}$channels
        for {set i 0} {$i < 400} {incr i} { $rd read }
        assert_equal 0 [dict get [conflated_stats] pending]
        assert_equal 0 [dict get [conflated_stats] pending_bytes]
        $rd close
        r config set activedefrag no
        r config set active-defrag-threshold-lower 10
        r config set active-defrag-ignore-bytes 100mb
        r config set conflated-pubsub-interval-ms 0
    }

    test "backpressure threshold is configurable and defaults to 1mb" {
        assert_equal 1048576 [lindex [r config get conflated-pubsub-backpressure-bytes] 1]
        r config set conflated-pubsub-backpressure-bytes 2mb
        assert_equal 2097152 [lindex [r config get conflated-pubsub-backpressure-bytes] 1]
        r config set conflated-pubsub-backpressure-bytes 0
        assert_equal 0 [lindex [r config get conflated-pubsub-backpressure-bytes] 1]
        r config set conflated-pubsub-backpressure-bytes 1mb
    }

    test "backpressure defers delivery and exposes the counter" {
        r config set conflated-pubsub-interval-ms 20
        r config set conflated-pubsub-backpressure-bytes 1mb
        set rd [valkey_deferring_client]
        $rd CSUBSCRIBE bp
        assert_equal {subscribe bp 1} [$rd read]
        set payload [string repeat x 4194304]
        for {set i 0} {$i < 4} {incr i} {
            assert_equal 1 [r publish bp $payload]
            after 40
        }
        after 200
        set bp0 [dict get [conflated_stats] backpressure]
        assert_equal 1 [r publish bp small]
        wait_for_condition 100 20 {
            [dict get [conflated_stats] backpressure] > $bp0
        } else {
            fail "backpressure counter did not increase"
        }
        set last {}
        while {1} {
            set last [$rd read]
            if {[lindex $last 2] eq "small"} break
        }
        assert_equal {message bp small} $last
        after 100
        assert_equal 0 [dict get [conflated_stats] pending]
        $rd close
        r config set conflated-pubsub-backpressure-bytes 1mb
        r config set conflated-pubsub-interval-ms 0
    }

    test "disabled conflated subscribe commands return one error" {
        r config set conflated-pubsub-interval-ms 0
        assert_error {*CSUBSCRIBE is disabled*} {r CSUBSCRIBE a b}
        assert_equal PONG [r ping]
        assert_error {*CPSUBSCRIBE is disabled*} {r CPSUBSCRIBE a:* b:*}
        assert_equal PONG [r ping]
        assert_error {*CSSUBSCRIBE is disabled*} {r CSSUBSCRIBE a b}
        assert_equal PONG [r ping]
    }

    test "drop_oldest rechecks capacity after the last eviction" {
        set old_bytes [lindex [r config get conflated-pubsub-max-pending-bytes] 1]
        set old_total_bytes [lindex [r config get conflated-pubsub-max-total-pending-bytes] 1]
        set old_keys [lindex [r config get conflated-pubsub-max-pending-keys] 1]
        set old_total_keys [lindex [r config get conflated-pubsub-max-total-pending-keys] 1]
        set old_policy [lindex [r config get conflated-pubsub-overflow-policy] 1]
        r config set conflated-pubsub-interval-ms 60000
        r config set conflated-pubsub-max-pending-bytes 16
        r config set conflated-pubsub-max-total-pending-bytes 0
        r config set conflated-pubsub-max-pending-keys 0
        r config set conflated-pubsub-max-total-pending-keys 0
        r config set conflated-pubsub-overflow-policy drop_oldest
        set rd [valkey_deferring_client]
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
        r config set conflated-pubsub-max-pending-bytes $old_bytes
        r config set conflated-pubsub-max-total-pending-bytes $old_total_bytes
        r config set conflated-pubsub-max-pending-keys $old_keys
        r config set conflated-pubsub-max-total-pending-keys $old_total_keys
        r config set conflated-pubsub-overflow-policy $old_policy
        r config set conflated-pubsub-interval-ms 0
    }

    test "drop_oldest does not evict the slot being updated for itself" {
        set old_bytes [lindex [r config get conflated-pubsub-max-pending-bytes] 1]
        set old_total_bytes [lindex [r config get conflated-pubsub-max-total-pending-bytes] 1]
        set old_keys [lindex [r config get conflated-pubsub-max-pending-keys] 1]
        set old_total_keys [lindex [r config get conflated-pubsub-max-total-pending-keys] 1]
        set old_policy [lindex [r config get conflated-pubsub-overflow-policy] 1]
        r config set conflated-pubsub-interval-ms 60000
        r config set conflated-pubsub-max-pending-bytes 10
        r config set conflated-pubsub-max-total-pending-bytes 0
        r config set conflated-pubsub-max-pending-keys 0
        r config set conflated-pubsub-max-total-pending-keys 0
        r config set conflated-pubsub-overflow-policy drop_oldest
        set rd [valkey_deferring_client]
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
        r config set conflated-pubsub-max-pending-bytes $old_bytes
        r config set conflated-pubsub-max-total-pending-bytes $old_total_bytes
        r config set conflated-pubsub-max-pending-keys $old_keys
        r config set conflated-pubsub-max-total-pending-keys $old_total_keys
        r config set conflated-pubsub-overflow-policy $old_policy
        r config set conflated-pubsub-interval-ms 0
    }

    test "pattern key cap does not evict unrelated exact values" {
        set old_bytes [lindex [r config get conflated-pubsub-max-pending-bytes] 1]
        set old_total_bytes [lindex [r config get conflated-pubsub-max-total-pending-bytes] 1]
        set old_keys [lindex [r config get conflated-pubsub-max-pending-keys] 1]
        set old_total_keys [lindex [r config get conflated-pubsub-max-total-pending-keys] 1]
        set old_policy [lindex [r config get conflated-pubsub-overflow-policy] 1]
        r config set conflated-pubsub-interval-ms 60000
        r config set conflated-pubsub-max-pending-bytes 0
        r config set conflated-pubsub-max-total-pending-bytes 0
        r config set conflated-pubsub-max-pending-keys 1
        r config set conflated-pubsub-max-total-pending-keys 0
        r config set conflated-pubsub-overflow-policy drop_oldest
        set rd [valkey_deferring_client]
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
        r config set conflated-pubsub-max-pending-bytes $old_bytes
        r config set conflated-pubsub-max-total-pending-bytes $old_total_bytes
        r config set conflated-pubsub-max-pending-keys $old_keys
        r config set conflated-pubsub-max-total-pending-keys $old_total_keys
        r config set conflated-pubsub-overflow-policy $old_policy
        r config set conflated-pubsub-interval-ms 0
    }

    test "defrag cursor walks a large pattern table" {
        r config set conflated-pubsub-interval-ms 60000
        set rd [valkey_deferring_client]
        $rd CPSUBSCRIBE bigdefrag:*
        assert_equal {psubscribe bigdefrag:* 1} [$rd read]
        for {set i 0} {$i < 20000} {incr i} { r publish bigdefrag:$i x }
        assert_equal 20000 [dict get [conflated_stats] pattern_entries]
        assert_equal 20000 [dict get [conflated_stats] pending]
        set defrag0 [dict get [conflated_stats] defrag_scanned]
        set runs0 [dict get [conflated_stats] defrag_runs]
        r config set activedefrag yes
        r config set active-defrag-threshold-lower 0
        r config set active-defrag-ignore-bytes 1
        wait_for_condition 200 20 {
            [dict get [conflated_stats] defrag_scanned] > $defrag0 &&
            [dict get [conflated_stats] defrag_runs] > $runs0
        } else {
            fail "active defrag did not complete the large pattern table walk"
        }
        assert_equal 20000 [dict get [conflated_stats] pattern_entries]
        assert_equal 20000 [dict get [conflated_stats] pending]
        $rd close
        r config set activedefrag no
        r config set active-defrag-threshold-lower 10
        r config set active-defrag-ignore-bytes 100mb
        r config set conflated-pubsub-interval-ms 0
    }

    test "two clients on one channel keep independent intervals" {
        wait_for_condition 100 20 {
            [dict get [conflated_stats] pending] == 0
        } else {
            fail "pending state did not drain before the two-client test"
        }
        r config set conflated-pubsub-interval-ms 1000
        r acl setuser f2fast on nopass resetchannels &f2:* +@pubsub
        r acl setuser f2slow on nopass resetchannels &f2:* +@pubsub
        r config set conflated-pubsub-auto "f2fast f2:* 50 f2slow f2:* 1000"
        set fast [valkey_deferring_client]
        set slow [valkey_deferring_client]
        $fast AUTH f2fast x
        assert_equal OK [$fast read]
        $slow AUTH f2slow x
        assert_equal OK [$slow read]
        $fast SUBSCRIBE f2:ch
        assert_equal {subscribe f2:ch 1} [$fast read]
        $slow SUBSCRIBE f2:ch
        assert_equal {subscribe f2:ch 1} [$slow read]
        assert_equal {f2:ch 2} [r pubsub cnumsub f2:ch]
        assert_equal 2 [r publish f2:ch v1]
        wait_for_condition 100 20 {
            [dict get [conflated_stats] pending] == 1
        } else {
            fail "fast subscriber did not receive v1"
        }
        assert_equal {message f2:ch v1} [$fast read]
        assert_equal 2 [r publish f2:ch v2]
        wait_for_condition 100 20 {
            [dict get [conflated_stats] pending] == 1
        } else {
            fail "fast subscriber did not receive v2"
        }
        assert_equal {message f2:ch v2} [$fast read]
        wait_for_condition 100 20 {
            [dict get [conflated_stats] pending] == 0
        } else {
            fail "slow subscriber did not receive the latest value"
        }
        # The slow slot started at v1 but was replaced by v2 before its due.
        assert_equal {message f2:ch v2} [$slow read]
        $fast close
        $slow close
        r acl deluser f2fast
        r acl deluser f2slow
        r config set conflated-pubsub-auto ""
        r config set conflated-pubsub-interval-ms 0
    }

    test "pattern cap with many exact values preserves the exact slots" {
        wait_for_condition 100 20 {
            [dict get [conflated_stats] pending] == 0
        } else {
            fail "pending state did not drain before the pattern cap test"
        }
        set old_bytes [lindex [r config get conflated-pubsub-max-pending-bytes] 1]
        set old_total_bytes [lindex [r config get conflated-pubsub-max-total-pending-bytes] 1]
        set old_keys [lindex [r config get conflated-pubsub-max-pending-keys] 1]
        set old_total_keys [lindex [r config get conflated-pubsub-max-total-pending-keys] 1]
        set old_policy [lindex [r config get conflated-pubsub-overflow-policy] 1]
        r config set conflated-pubsub-interval-ms 60000
        r config set conflated-pubsub-max-pending-bytes 0
        r config set conflated-pubsub-max-total-pending-bytes 0
        r config set conflated-pubsub-max-pending-keys 1
        r config set conflated-pubsub-max-total-pending-keys 0
        r config set conflated-pubsub-overflow-policy drop_oldest
        set rd [valkey_deferring_client]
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
        r config set conflated-pubsub-max-pending-bytes $old_bytes
        r config set conflated-pubsub-max-total-pending-bytes $old_total_bytes
        r config set conflated-pubsub-max-pending-keys $old_keys
        r config set conflated-pubsub-max-total-pending-keys $old_total_keys
        r config set conflated-pubsub-overflow-policy $old_policy
        r config set conflated-pubsub-interval-ms 0
    }

    test "CONFIG RESETSTAT clears conflated counters" {
        r config set conflated-pubsub-interval-ms 50
        set rd [valkey_deferring_client]
        $rd CSUBSCRIBE resetstat
        assert_equal {subscribe resetstat 1} [$rd read]
        set delivered0 [dict get [conflated_stats] delivered]
        assert_equal 1 [r publish resetstat value]
        wait_for_condition 100 20 {
            [dict get [conflated_stats] delivered] > $delivered0
        } else {
            fail "value was not delivered before RESETSTAT"
        }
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
        r config set conflated-pubsub-interval-ms 0
    }

    test "CPSUBSCRIBE delivers RESP3 push frames" {
        r config set conflated-pubsub-interval-ms 100
        set rd [valkey_deferring_client]
        $rd hello 3
        $rd read
        $rd CPSUBSCRIBE r3:*
        assert_equal {psubscribe r3:* 1} [$rd read]
        set delivered0 [dict get [conflated_stats] delivered]
        assert_equal 1 [r publish r3:a value]
        wait_for_condition 100 20 {
            [dict get [conflated_stats] delivered] > $delivered0
        } else {
            fail "RESP3 value was not delivered"
        }
        assert_equal {pmessage r3:* r3:a value} [$rd read]
        $rd RESET
        assert_equal RESET [$rd read]
        $rd close
        r config set conflated-pubsub-interval-ms 0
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
            assert_match {*safe:*} $rules
            assert_match {*25*} $rules
            assert_match {*other:*} $rules
        }
        file delete -force $dir
    }
}
