set testmodule [file normalize tests/modules/auth.so]

start_server {tags {"modules"}} {
    r module load $testmodule

    test {Modules can create a user that can be authenticated} {
        # Make sure we start authenticated with default user
        r auth default ""
        assert_equal [r acl whoami] "default"
        r auth.createmoduleuser

        set id [r auth.authmoduleuser]
        assert_equal [r client id] $id

        # Verify returned id is the same as our current id and
        # we are authenticated with the specified user
        assert_equal [r acl whoami] "global"
    }

    test {De-authenticating clients is tracked and kills clients} {
        assert_equal [r auth.changecount] 0
        r auth.createmoduleuser

        # Catch the I/O exception that was thrown when the server
        # disconnected with us. 
        catch { [r ping] } e
        assert_match {*I/O*} $e

        # Check that a user change was registered
        assert_equal [r auth.changecount] 1
    }

    test {Modules can't authenticate with ACLs users that dont exist} {
        catch { [r auth.authrealuser auth-module-test-fake] } e
        assert_match {*Invalid user*} $e
    }

    test {Modules can authenticate with ACL users} {
        assert_equal [r acl whoami] "default"

        # Create user to auth into
        r acl setuser auth-module-test on allkeys allcommands

        set id [r auth.authrealuser auth-module-test]

        # Verify returned id is the same as our current id and
        # we are authenticated with the specified user
        assert_equal [r client id] $id
        assert_equal [r acl whoami] "auth-module-test"
    }

    test {Client callback is called on user switch} {
        assert_equal [r auth.changecount] 0

        # Auth again and validate change count
        r auth.authrealuser auth-module-test
        assert_equal [r auth.changecount] 1

        # Re-auth with the default user
        r auth default ""
        assert_equal [r auth.changecount] 1
        assert_equal [r acl whoami] "default"

        # Re-auth with the default user again, to
        # verify the callback isn't fired again
        r auth default ""
        assert_equal [r auth.changecount] 0
        assert_equal [r acl whoami] "default"
    }

    test {Module API user switch filters RESP3 subscriptions} {
        r auth default ""
        r ACL SETUSER module_sub_a reset on >module_sub_a_pass ~* resetchannels \
            &module:keep &module:drop +@all
        test_defer {r ACL DELUSER module_sub_a module_sub_b}
        r ACL SETUSER module_sub_b reset on >module_sub_b_pass ~* resetchannels \
            &module:keep +@all

        set rd [valkey_deferring_client]
        test_defer [list $rd close]
        $rd HELLO 3
        $rd read
        $rd AUTH module_sub_a module_sub_a_pass
        assert_equal OK [$rd read]
        $rd SUBSCRIBE module:keep module:drop
        $rd read
        $rd read

        $rd auth.authrealuser module_sub_b
        $rd read
        assert_equal {unsubscribe module:drop 1} [$rd read]
        $rd ACL WHOAMI
        assert_equal module_sub_b [$rd read]
        assert_equal {module:drop 0} [r PUBSUB NUMSUB module:drop]
        assert_equal {module:keep 1} [r PUBSUB NUMSUB module:keep]

    }

    test {Module API user switch in MULTI removes subscription immediately} {
        r auth default ""
        r ACL SETUSER module_multi_a reset on >module_multi_a_pass ~* resetchannels &module:multi +@all
        test_defer {r ACL DELUSER module_multi_a module_multi_b}
        r ACL SETUSER module_multi_b reset on >module_multi_b_pass ~* resetchannels +@all

        set rd [valkey_deferring_client]
        test_defer [list $rd close]
        $rd HELLO 3
        $rd read
        $rd AUTH module_multi_a module_multi_a_pass
        assert_equal OK [$rd read]
        $rd SUBSCRIBE module:multi
        $rd read
        $rd MULTI
        assert_equal OK [$rd read]
        $rd auth.authrealuser module_multi_b
        assert_equal QUEUED [$rd read]
        $rd EXEC
        assert_equal 1 [llength [$rd read]]
        assert_equal {unsubscribe module:multi 0} [$rd read]
        assert_equal {module:multi 0} [r PUBSUB NUMSUB module:multi]
        $rd PING
        assert_equal PONG [$rd read]
    }

    if {!$::force_resp3} {
        test {Module API user switch in MULTI closes after final RESP2 reply} {
            r auth default ""
            r ACL SETUSER module_multi2_a reset on >module_multi2_a_pass ~* resetchannels &module:multi2 +@all
            test_defer {r ACL DELUSER module_multi2_a module_multi2_b}
            r ACL SETUSER module_multi2_b reset on >module_multi2_b_pass ~* resetchannels +@all

            set rd [valkey_deferring_client]
            test_defer [list $rd close]
            $rd HELLO 3
            $rd read
            $rd AUTH module_multi2_a module_multi2_a_pass
            assert_equal OK [$rd read]
            $rd SUBSCRIBE module:multi2
            $rd read
            $rd MULTI
            assert_equal OK [$rd read]
            $rd HELLO 2
            assert_equal QUEUED [$rd read]
            $rd auth.authrealuser module_multi2_b
            assert_equal QUEUED [$rd read]
            $rd EXEC
            set exec_reply [$rd read]
            assert_equal 2 [dict get [lindex $exec_reply 0] proto]
            assert_equal 2 [llength $exec_reply]
            assert_equal {} [$rd rawread 1]
            assert_equal {module:multi2 0} [r PUBSUB NUMSUB module:multi2]
        }
    }

    test {modules can redact arguments} {
        r config set slowlog-log-slower-than 0
        r slowlog reset
        r auth.redact 1 2 3 4
        r auth.redact 1 2 3
        r config set slowlog-log-slower-than -1
        set slowlog_resp [r slowlog get]

        # There will be 3 records, slowlog reset and the
        # two auth redact calls.
        assert_equal 3 [llength $slowlog_resp]
        assert_equal {slowlog reset} [lindex [lindex $slowlog_resp 2] 3]
        assert_equal {auth.redact 1 (redacted) 3 (redacted)} [lindex [lindex $slowlog_resp 1] 3]
        assert_equal {auth.redact (redacted) 2 (redacted)} [lindex [lindex $slowlog_resp 0] 3]
    }

    test "Unload the module - testacl" {
        assert_equal {OK} [r module unload testacl]
    }
}
