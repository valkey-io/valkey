# Conflated Pub/Sub tests: the C* subscribe commands, PUBSUB CONFLATED and the
# interval/auto-rule behavior.
#
# The server is restarted and driven through config files below, so these tests
# only run against a locally spawned server.

start_server {tags {"pubsub external:skip"}} {
    proc conflated_stat {field} {
        return [dict get [dict create {*}[r pubsub conflated]] $field]
    }

    # Waits for 'delta' more conflated deliveries than 'base', a delivered
    # counter read before the publishes. This replaces fixed sleeps: the value
    # is delivered when the server says it is.
    proc conflated_wait_delivered {base delta {what "value"}} {
        wait_for_condition 200 20 {
            [conflated_stat delivered] >= $base + $delta
        } else {
            fail "$what was not delivered"
        }
    }

    proc conflated_deferring_client {} {
        set client [valkey_deferring_client]
        test_defer [list catch [list $client close]]
        return $client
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
        set scanned0 [conflated_stat defrag_scanned]
        set runs0 [conflated_stat defrag_runs]
        test_config_set r active-defrag-threshold-lower 0
        test_config_set r active-defrag-ignore-bytes 1
        test_config_set r activedefrag yes
        wait_for_condition 400 20 {
            [conflated_stat defrag_runs] > $runs0 &&
            [conflated_stat defrag_scanned] > $scanned0
        } else {
            fail "active defrag did not complete a walk over $what"
        }
    }

    test "CSUBSCRIBE delivers only the latest value per interval" {
        test_config_set r conflated-pubsub-interval-ms 60000
        set rd [conflated_deferring_client]
        $rd CSUBSCRIBE cfoo
        assert_equal {subscribe cfoo 1} [$rd read]
        # PUBLISH counts the subscriber that accepted the value, even though
        # delivery is deferred to the interval tick. The long interval keeps
        # the timer from delivering between the two publishes.
        set delivered0 [conflated_stat delivered]
        assert_equal 1 [r publish cfoo 1]
        assert_equal 1 [r publish cfoo 2]
        r config set conflated-pubsub-interval-ms 50
        conflated_wait_delivered $delivered0 1
        assert_equal {message cfoo 2} [$rd read]
        $rd close
    }

    test "CPSUBSCRIBE keeps one latest value per matching channel" {
        test_config_set r conflated-pubsub-interval-ms 60000
        set rd [conflated_deferring_client]
        $rd CPSUBSCRIBE cbar:*
        assert_equal {psubscribe cbar:* 1} [$rd read]
        set delivered0 [conflated_stat delivered]
        assert_equal 1 [r publish cbar:a 1]
        assert_equal 1 [r publish cbar:a 2]
        assert_equal 1 [r publish cbar:b 3]
        r config set conflated-pubsub-interval-ms 50
        conflated_wait_delivered $delivered0 2 "pattern values"
        set first [$rd read]
        set second [$rd read]
        assert_equal {pmessage cbar:* cbar:a 2} $first
        assert_equal {pmessage cbar:* cbar:b 3} $second
        $rd close
    }

    test "conflated-pubsub-auto rules route and set the interval" {
        test_config_set r conflated-pubsub-interval-ms 60000
        r acl setuser ruleuser on nopass resetchannels &* +@pubsub
        test_defer {catch {r acl deluser ruleuser}}
        test_config_set r conflated-pubsub-auto "ruleuser irule:* 30"
        set rd [conflated_deferring_client]
        $rd AUTH ruleuser x
        assert_equal OK [$rd read]
        $rd SUBSCRIBE irule:x
        assert_equal {subscribe irule:x 1} [$rd read]
        # The rule routed it to the conflated index, not the stock one.
        assert_equal {irule:x 1} [r pubsub cnumsub irule:x]
        set delivered0 [conflated_stat delivered]
        r publish irule:x one
        conflated_wait_delivered $delivered0 1
        assert_equal {message irule:x one} [$rd read]
        $rd close
    }

    test "PUBSUB CONFLATED and CNUMSUB expose conflated subscriptions" {
        test_config_set r conflated-pubsub-interval-ms 200
        set rd [conflated_deferring_client]
        $rd CSUBSCRIBE cstats
        assert_equal {subscribe cstats 1} [$rd read]
        assert_equal {cstats 1} [r pubsub cnumsub cstats]
        set stats [dict create {*}[r pubsub conflated]]
        assert_equal 1 [dict get $stats channels]
        assert_equal 1 [dict get $stats subscriptions]
        assert {[dict get $stats pending] >= 0}
        $rd close
    }

    test "pending key and byte caps bound pattern entries" {
        test_config_set r conflated-pubsub-interval-ms 60000
        test_config_set r conflated-pubsub-max-pending-keys 2
        test_config_set r conflated-pubsub-max-pending-bytes 1024
        test_config_set r conflated-pubsub-overflow-policy drop_newest
        set dropped0 [conflated_stat dropped]
        set rd [conflated_deferring_client]
        $rd CPSUBSCRIBE ccap:*
        assert_equal {psubscribe ccap:* 1} [$rd read]
        set payload [string repeat z 512]
        for {set i 0} {$i < 5} {incr i} {
            r publish ccap:$i $payload
        }
        set stats [dict create {*}[r pubsub conflated]]
        assert {[dict get $stats dropped] > $dropped0}
        assert {[dict get $stats pattern_entries] <= 2}
        assert {[dict get $stats pending_bytes] <= 1024}
        $rd close
    }

    test "CLIENT LIST exposes conflated subscription counts" {
        test_config_set r conflated-pubsub-interval-ms 100
        set rd [conflated_deferring_client]
        $rd CSUBSCRIBE clist:exact
        assert_equal {subscribe clist:exact 1} [$rd read]
        $rd CPSUBSCRIBE clist:*
        assert_equal {psubscribe clist:* 2} [$rd read]
        $rd CSSUBSCRIBE clist:shard
        assert_equal {ssubscribe clist:shard 1} [$rd read]
        set info [r client list]
        assert_match {*csub=1*} $info
        assert_match {*cpsub=1*} $info
        assert_match {*cssub=1*} $info
        $rd close
        wait_for_condition 100 10 {
            ![string match {*csub=1*} [r client list]] &&
            ![string match {*cpsub=1*} [r client list]] &&
            ![string match {*cssub=1*} [r client list]]
        } else {
            fail "closed subscriber is still present in CLIENT LIST"
        }
        set info [r client list]
        assert {![string match {*csub=1*} $info]}
    }

    test "CSSUBSCRIBE delivers only the latest shard value" {
        # The long interval guarantees both values are pending when the second
        # publish replaces the first; only the delivery waits for the short one.
        test_config_set r conflated-pubsub-interval-ms 60000
        set rd [conflated_deferring_client]
        $rd CSSUBSCRIBE cshard
        assert_equal {ssubscribe cshard 1} [$rd read]
        set delivered0 [conflated_stat delivered]
        assert_equal 1 [r spublish cshard 1]
        assert_equal 1 [r spublish cshard 2]
        assert_equal {cshard 1} [r pubsub cshardnumsub cshard]
        assert_equal {cshard} [r pubsub cshardchannels csh*]
        assert_equal 1 [conflated_stat shard_channels]
        assert_equal 1 [conflated_stat shard_subscriptions]
        r config set conflated-pubsub-interval-ms 50
        conflated_wait_delivered $delivered0 1 "shard value"
        assert_equal {smessage cshard 2} [$rd read]
        $rd CSUNSUBSCRIBE cshard
        assert_equal {sunsubscribe cshard 0} [$rd read]
        $rd close
    }

    test "SSUBSCRIBE auto rule routes to the conflated shard index" {
        test_config_set r conflated-pubsub-interval-ms 200
        r acl setuser sharduser on nopass resetchannels &* +@pubsub
        test_defer {catch {r acl deluser sharduser}}
        test_config_set r conflated-pubsub-auto "sharduser ishard:* 30"
        set rd [conflated_deferring_client]
        $rd AUTH sharduser x
        assert_equal OK [$rd read]
        $rd SSUBSCRIBE ishard:x
        assert_equal {ssubscribe ishard:x 1} [$rd read]
        assert_equal {ishard:x 1} [r pubsub cshardnumsub ishard:x]
        set delivered0 [conflated_stat delivered]
        r spublish ishard:x one
        conflated_wait_delivered $delivered0 1 "shard value"
        assert_equal {smessage ishard:x one} [$rd read]
        $rd close
    }

    test "CONFIG REWRITE persists ordered auto rules" {
        test_config_set r conflated-pubsub-interval-ms 100
        test_config_set r conflated-pubsub-auto "app tick:* 50 feed * 200"
        r config rewrite
        set config_file [srv 0 config_file]
        set f [open $config_file r]
        set content [read $f]
        close $f
        set count 0
        foreach line [split $content "\n"] {
            if {[string match "conflated-pubsub-auto *" $line]} { incr count }
        }
        assert_equal 2 $count
        set before_rules [lindex [r config get conflated-pubsub-auto] 1]
        restart_server 0 true false
        set rules [lindex [r config get conflated-pubsub-auto] 1]
        assert_equal $before_rules $rules
        # The restart loaded the rewritten file, so the deferred restore above
        # was skipped (the run id changed); leave the shared server neutral.
        r config set conflated-pubsub-auto ""
        r config set conflated-pubsub-interval-ms 0
    }

    test "auto rules support spaces, colons and equals" {
        test_config_set r conflated-pubsub-interval-ms 100
        test_config_set r conflated-pubsub-auto {* "space chan:eq=1" 50}
        r config rewrite
        set f [open [srv 0 config_file] r]
        set content [read $f]
        close $f
        assert_match {*"space chan:eq=1"*} $content

        restart_server 0 true false
        set rd [conflated_deferring_client]
        $rd SUBSCRIBE {space chan:eq=1}
        assert_equal [list subscribe "space chan:eq=1" 1] [$rd read]
        assert_equal [list "space chan:eq=1" 1] [r pubsub cnumsub {space chan:eq=1}]
        set delivered0 [conflated_stat delivered]
        r publish {space chan:eq=1} value
        conflated_wait_delivered $delivered0 1
        assert_equal [list message "space chan:eq=1" value] [$rd read]
        $rd close
        # The restart skipped the deferred restore; reset the shared server.
        r config set conflated-pubsub-auto ""
        r config set conflated-pubsub-interval-ms 0
    }

    test "CONFIG REWRITE drops an empty auto table" {
        r config set conflated-pubsub-auto "app stale:* 50"
        r config rewrite
        assert_match {*stale:*} [lindex [r config get conflated-pubsub-auto] 1]
        r config set conflated-pubsub-auto ""
        r config rewrite
        set f [open [srv 0 config_file] r]
        set content [read $f]
        close $f
        set count 0
        foreach line [split $content "\n"] {
            if {[string match "conflated-pubsub-auto *" $line]} { incr count }
        }
        assert_equal 0 $count
        restart_server 0 true false
        assert_equal {} [lindex [r config get conflated-pubsub-auto] 1]
    }

    test "ACL revocation closes conflated shard subscribers" {
        test_config_set r conflated-pubsub-interval-ms 100
        r acl setuser shardrevoke on nopass resetchannels &ok:* +@pubsub
        test_defer {catch {r acl deluser shardrevoke}}
        set rd [conflated_deferring_client]
        $rd AUTH shardrevoke x
        assert_equal OK [$rd read]
        $rd CSSUBSCRIBE ok:shard
        assert_equal {ssubscribe ok:shard 1} [$rd read]
        set line [lsearch -inline [split [r client list] "\r\n"] *cssub=1*]
        regexp {id=([0-9]+)} $line -> sub_id
        r acl setuser shardrevoke resetchannels &other:* +@pubsub
        wait_for_condition 50 100 {
            [conflated_stat shard_subscriptions] == 0 &&
            [string first "id=$sub_id " [r client list]] == -1
        } else {
            fail "ACL revocation did not close the conflated shard subscriber"
        }
        $rd close
    }

    test "conflated subscriptions survive active defrag" {
        if {![conflated_defrag_available]} {
            skip "active defrag unavailable"
        }
        test_config_set r conflated-pubsub-interval-ms 60000
        set rd [conflated_deferring_client]
        set channels {}
        for {set i 0} {$i < 50} {incr i} { lappend channels "defrag:$i" }
        $rd CSUBSCRIBE {*}$channels
        for {set i 0} {$i < 50} {incr i} { $rd read }
        for {set round 0} {$round < 10} {incr round} {
            foreach channel $channels {
                r publish $channel "v$round"
            }
        }
        # The 60 s interval keeps every payload pending while defrag walks the
        # client, so the latest value is still there to be delivered after.
        conflated_defrag_visit "the conflated client"
        set delivered0 [conflated_stat delivered]
        r config set conflated-pubsub-interval-ms 50
        conflated_wait_delivered $delivered0 50 "values kept across defrag"
        array set latest {}
        for {set i 0} {$i < 50} {incr i} {
            lassign [$rd read] _ channel payload
            set latest($channel) $payload
        }
        foreach channel $channels {
            assert_equal v9 $latest($channel)
        }
        $rd close
    }

    test "changing the interval reschedules pending values" {
        # The original interval is far beyond the wait below: if the interval
        # change did not reschedule the pending value, this test must fail
        # instead of seeing the original deadline come around.
        test_config_set r conflated-pubsub-interval-ms 60000
        set rd [conflated_deferring_client]
        $rd CSUBSCRIBE slow:interval
        assert_equal {subscribe slow:interval 1} [$rd read]
        set delivered0 [conflated_stat delivered]
        r publish slow:interval value
        r config set conflated-pubsub-interval-ms 50
        conflated_wait_delivered $delivered0 1 "rescheduled value"
        assert_equal {message slow:interval value} [$rd read]
        $rd close
    }

    test "conflated shard subscriptions survive active defrag" {
        if {![conflated_defrag_available]} {
            skip "active defrag unavailable"
        }
        test_config_set r conflated-pubsub-interval-ms 60000
        set rd [conflated_deferring_client]
        $rd CSSUBSCRIBE defrag:shard
        assert_equal {ssubscribe defrag:shard 1} [$rd read]
        for {set i 0} {$i < 20} {incr i} { r spublish defrag:shard "s$i" }
        conflated_defrag_visit "the conflated shard client"
        set delivered0 [conflated_stat delivered]
        r config set conflated-pubsub-interval-ms 50
        conflated_wait_delivered $delivered0 1 "shard value kept across defrag"
        assert_equal {smessage defrag:shard s19} [$rd read]
        $rd close
    }

    test "conflated delivery keeps empty, binary and integer payloads" {
        test_config_set r conflated-pubsub-interval-ms 100
        set rd [conflated_deferring_client]
        $rd CSUBSCRIBE cpayload
        assert_equal {subscribe cpayload 1} [$rd read]
        set delivered0 [conflated_stat delivered]
        r publish cpayload ""
        conflated_wait_delivered $delivered0 1 "empty payload"
        assert_equal [list message cpayload ""] [$rd read]
        set binary_payload [binary format H* "00ff01"]
        r publish cpayload $binary_payload
        conflated_wait_delivered $delivered0 2 "binary payload"
        assert_equal [list message cpayload $binary_payload] [$rd read]
        r publish cpayload 12345
        conflated_wait_delivered $delivered0 3 "integer payload"
        assert_equal [list message cpayload 12345] [$rd read]
        $rd close
    }

    proc conflated_client_field {name field} {
        set clients [split [string trim [r client list]] "\r\n"]
        set line [lsearch -inline $clients *name=$name*]
        if {$line eq ""} { error "client $name not found" }
        if {![regexp "$field=(\[0-9\]+)" $line - value]} {
            error "field $field not found for $name"
        }
        return $value
    }

    # The server may resize the reusable reply buffer (rbs) or the query
    # buffer at any time, and tot-mem includes both. Measure only the memory
    # the subscriptions own.
    proc conflated_client_sub_mem {name} {
        set clients [split [string trim [r client list]] "\r\n"]
        set line [lsearch -inline $clients *name=$name*]
        if {$line eq ""} { error "client $name not found" }
        if {![regexp {tot-mem=([0-9]+)} $line - total] ||
            ![regexp {rbs=([0-9]+)} $line - rbs] ||
            ![regexp {qbuf=([0-9]+)} $line - qbuf] ||
            ![regexp {qbuf-free=([0-9]+)} $line - qbuf_free]} {
            error "memory fields not found for $name"
        }
        return [expr {$total - $rbs - $qbuf - $qbuf_free}]
    }

    test "conflated memory is attributed to CLIENT LIST tot-mem" {
        test_config_set r conflated-pubsub-interval-ms 60000
        set rd [conflated_deferring_client]
        $rd client setname mem-client
        assert_equal OK [$rd read]
        set base [conflated_client_sub_mem mem-client]

        set channels {}
        for {set i 0} {$i < 100} {incr i} {
            lappend channels "mem:exact:$i:0123456789abcdef"
        }
        $rd CSUBSCRIBE {*}$channels
        for {set i 0} {$i < 100} {incr i} { $rd read }
        set exact_mem [conflated_client_sub_mem mem-client]
        # Every channel name is 28 bytes; the struct/table overhead adds more.
        assert {$exact_mem - $base >= 100 * (28 + 64)}

        $rd CUNSUBSCRIBE {*}$channels
        for {set i 0} {$i < 100} {incr i} { $rd read }
        set after_exact [conflated_client_sub_mem mem-client]
        assert {$after_exact <= $base + 32768}

        $rd CPSUBSCRIBE mempat:*
        assert_equal {psubscribe mempat:* 1} [$rd read]
        for {set i 0} {$i < 100} {incr i} {
            r publish "mempat:$i:0123456789abcdef" value
        }
        set pattern_mem [conflated_client_sub_mem mem-client]
        assert {$pattern_mem - $after_exact >= 100 * (28 + 64)}
        $rd CPUNSUBSCRIBE mempat:*
        assert_match {punsubscribe mempat:* *} [$rd read]
        set after_pattern [conflated_client_sub_mem mem-client]
        assert {$after_pattern <= $base + 32768}

        set shard_channels {}
        for {set i 0} {$i < 100} {incr i} {
            lappend shard_channels "mem:shard:$i:0123456789abcdef"
        }
        $rd CSSUBSCRIBE {*}$shard_channels
        for {set i 0} {$i < 100} {incr i} { $rd read }
        set shard_mem [conflated_client_sub_mem mem-client]
        assert {$shard_mem - $after_pattern >= 100 * (28 + 64)}
        $rd CSUNSUBSCRIBE {*}$shard_channels
        for {set i 0} {$i < 100} {incr i} { $rd read }
        set after_shard [conflated_client_sub_mem mem-client]
        assert {$after_shard <= $base + 65536}

        $rd close
    }

    test "interval 0 drops pending payloads and keeps subscriptions" {
        test_config_set r conflated-pubsub-interval-ms 60000
        set rd [conflated_deferring_client]
        $rd CSUBSCRIBE itest
        assert_equal {subscribe itest 1} [$rd read]
        r publish itest value
        assert {[conflated_stat pending] >= 1}
        assert {[conflated_stat pending_bytes] >= 5}

        r config set conflated-pubsub-interval-ms 0
        assert_equal 0 [conflated_stat pending]
        assert_equal 0 [conflated_stat pending_bytes]
        assert_equal {itest 1} [r pubsub cnumsub itest]

        # Re-subscribing captures the new interval; the old payload is gone.
        r config set conflated-pubsub-interval-ms 50
        $rd CUNSUBSCRIBE itest
        assert_equal {unsubscribe itest 0} [$rd read]
        $rd CSUBSCRIBE itest
        assert_equal {subscribe itest 1} [$rd read]
        set delivered0 [conflated_stat delivered]
        r publish itest new
        conflated_wait_delivered $delivered0 1
        assert_equal {message itest new} [$rd read]
        $rd close
    }

    test "byte caps count payload bytes and not slot overhead" {
        test_config_set r conflated-pubsub-interval-ms 60000
        test_config_set r conflated-pubsub-max-pending-bytes 100
        test_config_set r conflated-pubsub-max-total-pending-bytes 0
        test_config_set r conflated-pubsub-max-pending-keys 0
        test_config_set r conflated-pubsub-max-total-pending-keys 0
        test_config_set r conflated-pubsub-overflow-policy drop_newest
        set dropped0 [conflated_stat dropped]
        set rd [conflated_deferring_client]
        $rd CPSUBSCRIBE tiny:*
        assert_equal {psubscribe tiny:* 1} [$rd read]
        for {set i 0} {$i < 100} {incr i} {
            r publish "tiny:$i" x
        }
        assert_equal 100 [conflated_stat pending_bytes]
        assert_equal 100 [conflated_stat pattern_entries]
        r publish tiny:extra x
        assert_equal 100 [conflated_stat pending_bytes]
        assert {[conflated_stat dropped] - $dropped0 >= 1}
        $rd close
    }

    test "overflow at 20k pattern entries stays bounded" {
        wait_for_condition 50 100 {
            [conflated_stat pending] == 0 && [conflated_stat pattern_entries] == 0
        } else {
            fail "pending state did not drain"
        }
        test_config_set r conflated-pubsub-interval-ms 2147483647
        test_config_set r conflated-pubsub-max-pending-keys 20000
        test_config_set r conflated-pubsub-max-total-pending-keys 0
        test_config_set r conflated-pubsub-max-pending-bytes 0
        test_config_set r conflated-pubsub-max-total-pending-bytes 0
        test_config_set r conflated-pubsub-overflow-policy drop_newest
        set dropped0 [conflated_stat dropped]
        set evicted0 [conflated_stat evicted]
        set rd [conflated_deferring_client]
        $rd CPSUBSCRIBE ovf:*
        assert_equal {psubscribe ovf:* 1} [$rd read]

        # Performance is measured by the Rust load bench; this case only
        # exercises the functional overflow path at the cap.
        for {set i 0} {$i < 20000} {incr i} { r publish "ovf:a:$i" x }
        assert_equal 20000 [conflated_stat pattern_entries]
        assert_equal 20000 [conflated_stat pending]

        for {set i 0} {$i < 20000} {incr i} { r publish "ovf:b:$i" x }
        assert {[conflated_stat dropped] - $dropped0 >= 20000}
        assert_equal 20000 [conflated_stat pattern_entries]
        assert_equal 20000 [conflated_stat pending]

        r config set conflated-pubsub-overflow-policy drop_oldest
        for {set i 0} {$i < 20000} {incr i} { r publish "ovf:c:$i" x }
        assert {[conflated_stat evicted] - $evicted0 >= 20000}
        assert_equal 20000 [conflated_stat pattern_entries]
        assert_equal 20000 [conflated_stat pending]

        $rd close
    }

    test "rescheduled pending values are delivered from the global queue" {
        test_config_set r conflated-pubsub-interval-ms 60000
        set rd [conflated_deferring_client]
        $rd CPSUBSCRIBE batch:*
        assert_equal {psubscribe batch:* 1} [$rd read]
        for {set i 0} {$i < 5000} {incr i} { r publish "batch:$i" "v$i" }
        assert_equal 5000 [conflated_stat pending]
        set delivered0 [conflated_stat delivered]
        r config set conflated-pubsub-interval-ms 50
        conflated_wait_delivered $delivered0 5000 "rescheduled values"
        array set got {}
        for {set i 0} {$i < 5000} {incr i} {
            lassign [$rd read] _ pattern channel payload
            assert_equal batch:* $pattern
            set got($channel) $payload
        }
        assert_equal 5000 [array size got]
        assert_equal v0 $got(batch:0)
        assert_equal v4999 $got(batch:4999)
        assert_equal 0 [conflated_stat pending]
        $rd close
    }
}
