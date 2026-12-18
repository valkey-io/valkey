set testmodule [file normalize tests/modules/moduleconfigs.so]
set testmoduletwo [file normalize tests/modules/moduleconfigstwo.so]
set testmoduleparameter [file normalize tests/modules/moduleparameter.so]

proc module_get_args {mod} {
    foreach line [r module list] {
        if {[dict get $line name] eq $mod} {
            return [dict get $line args]
        }
    }
    throw error {module not found}
}

start_server {tags {"modules"}} {
    r module load $testmodule
    test {Config get commands work} {
        # Make sure config get module config works
        assert_not_equal [lsearch [lmap x [r module list] {dict get $x name}] moduleconfigs] -1
        assert_equal [r config get moduleconfigs.mutable_bool] "moduleconfigs.mutable_bool yes"
        assert_equal [r config get moduleconfigs.immutable_bool] "moduleconfigs.immutable_bool no"
        assert_equal [r config get moduleconfigs.memory_numeric] "moduleconfigs.memory_numeric 1024"
        assert_equal [r config get moduleconfigs.string] "moduleconfigs.string {secret password}"
        assert_equal [r config get moduleconfigs.enum] "moduleconfigs.enum one"
        assert_equal [r config get moduleconfigs.flags] "moduleconfigs.flags {one two}"
        assert_equal [r config get moduleconfigs.numeric] "moduleconfigs.numeric -1"
    }

    test {Config set commands work} {
        # Make sure that config sets work during runtime
        r config set moduleconfigs.mutable_bool no
        assert_equal [r config get moduleconfigs.mutable_bool] "moduleconfigs.mutable_bool no"
        r config set moduleconfigs.memory_numeric 1mb
        assert_equal [r config get moduleconfigs.memory_numeric] "moduleconfigs.memory_numeric 1048576"
        r config set moduleconfigs.string wafflewednesdays
        assert_equal [r config get moduleconfigs.string] "moduleconfigs.string wafflewednesdays"
        set not_embstr [string repeat A 50]
        r config set moduleconfigs.string $not_embstr
        assert_equal [r config get moduleconfigs.string] "moduleconfigs.string $not_embstr"
        r config set moduleconfigs.string \x73\x75\x70\x65\x72\x20\x00\x73\x65\x63\x72\x65\x74\x20\x70\x61\x73\x73\x77\x6f\x72\x64
        assert_equal [r config get moduleconfigs.string] "moduleconfigs.string {super \0secret password}"
        r config set moduleconfigs.enum two
        assert_equal [r config get moduleconfigs.enum] "moduleconfigs.enum two"
        r config set moduleconfigs.flags two
        assert_equal [r config get moduleconfigs.flags] "moduleconfigs.flags two"
        r config set moduleconfigs.numeric -2
        assert_equal [r config get moduleconfigs.numeric] "moduleconfigs.numeric -2"
    }

    test {Config set commands enum flags} {
        r config set moduleconfigs.flags "none"
        assert_equal [r config get moduleconfigs.flags] "moduleconfigs.flags none"

        r config set moduleconfigs.flags "two four"
        assert_equal [r config get moduleconfigs.flags] "moduleconfigs.flags {two four}"

        r config set moduleconfigs.flags "five"
        assert_equal [r config get moduleconfigs.flags] "moduleconfigs.flags five"

        r config set moduleconfigs.flags "one four"
        assert_equal [r config get moduleconfigs.flags] "moduleconfigs.flags five"

        r config set moduleconfigs.flags "one two four"
        assert_equal [r config get moduleconfigs.flags] "moduleconfigs.flags {five two}"
    }

    test {Immutable flag works properly and rejected strings dont leak} {
        # Configs flagged immutable should not allow sets
        catch {[r config set moduleconfigs.immutable_bool yes]} e
        assert_match {*can't set immutable config*} $e
        catch {[r config set moduleconfigs.string rejectisfreed]} e
        assert_match {*Cannot set string to 'rejectisfreed'*} $e
    }
    
    test {Numeric limits work properly} {
        # Configs over/under the limit shouldn't be allowed, and memory configs should only take memory values
        catch {[r config set moduleconfigs.memory_numeric 200gb]} e
        assert_match {*argument must be between*} $e
        catch {[r config set moduleconfigs.memory_numeric -5]} e
        assert_match {*argument must be a memory value*} $e
        catch {[r config set moduleconfigs.numeric -10]} e
        assert_match {*argument must be between*} $e
    }

    test {Unsigned numeric limits work properly} {
        catch {[r config set moduleconfigs.unsigned_numeric 9223372036854790000]} e
        assert_match {*argument must be between*} $e
        catch {[r config set moduleconfigs.unsigned_numeric 184467440737095516150]} e
        assert_match {*argument couldn't be parsed as an unsigned*} $e
        catch {[r config set moduleconfigs.unsigned_numeric -5]} e
        assert_match {*argument couldn't be parsed as an unsigned*} $e
    }

    test {Enums only able to be set to passed in values} {
        # Module authors specify what values are valid for enums, check that only those values are ok on a set
        catch {[r config set moduleconfigs.enum asdf]} e
        assert_match {*must be one of the following*} $e
    }

    test {test blocking of config registration and load outside of OnLoad} {
        assert_equal [r block.register.configs.outside.onload] OK
    }

    test {Unload removes module configs} {
        r module unload moduleconfigs
        assert_equal [r config get moduleconfigs.*] ""
        r module load $testmodule
        # these should have reverted back to their module specified values
        assert_equal [r config get moduleconfigs.mutable_bool] "moduleconfigs.mutable_bool yes"
        assert_equal [r config get moduleconfigs.immutable_bool] "moduleconfigs.immutable_bool no"
        assert_equal [r config get moduleconfigs.memory_numeric] "moduleconfigs.memory_numeric 1024"
        assert_equal [r config get moduleconfigs.string] "moduleconfigs.string {secret password}"
        assert_equal [r config get moduleconfigs.enum] "moduleconfigs.enum one"
        assert_equal [r config get moduleconfigs.flags] "moduleconfigs.flags {one two}"
        assert_equal [r config get moduleconfigs.numeric] "moduleconfigs.numeric -1"
        assert_equal [r config get moduleconfigs.unsigned_numeric] "moduleconfigs.unsigned_numeric 1"
        r module unload moduleconfigs
    }

    test {test loadex functionality} {
        r module loadex $testmodule CONFIG moduleconfigs.mutable_bool no CONFIG moduleconfigs.immutable_bool yes CONFIG moduleconfigs.memory_numeric 2mb CONFIG moduleconfigs.string tclortickle
        assert_not_equal [lsearch [lmap x [r module list] {dict get $x name}] moduleconfigs] -1
        assert_equal [r config get moduleconfigs.mutable_bool] "moduleconfigs.mutable_bool no"
        assert_equal [r config get moduleconfigs.immutable_bool] "moduleconfigs.immutable_bool yes"
        assert_equal [r config get moduleconfigs.memory_numeric] "moduleconfigs.memory_numeric 2097152"
        assert_equal [r config get moduleconfigs.string] "moduleconfigs.string tclortickle"
        # Configs that were not changed should still be their module specified value
        assert_equal [r config get moduleconfigs.enum] "moduleconfigs.enum one"
        assert_equal [r config get moduleconfigs.flags] "moduleconfigs.flags {one two}"
        assert_equal [r config get moduleconfigs.numeric] "moduleconfigs.numeric -1"
        assert_equal [r config get moduleconfigs.unsigned_numeric] "moduleconfigs.unsigned_numeric 1"
    }

    test {apply function works} {
        catch {[r config set moduleconfigs.mutable_bool yes]} e
        assert_match {*Bool configs*} $e
        assert_equal [r config get moduleconfigs.mutable_bool] "moduleconfigs.mutable_bool no"
        catch {[r config set moduleconfigs.memory_numeric 1000 moduleconfigs.numeric 1000]} e
        assert_match {*cannot equal*} $e
        assert_equal [r config get moduleconfigs.memory_numeric] "moduleconfigs.memory_numeric 2097152"
        assert_equal [r config get moduleconfigs.numeric] "moduleconfigs.numeric -1"
        r module unload moduleconfigs
    }

    test {test double config argument to loadex} {
        r module loadex $testmodule CONFIG moduleconfigs.mutable_bool yes CONFIG moduleconfigs.mutable_bool no
        assert_equal [r config get moduleconfigs.mutable_bool] "moduleconfigs.mutable_bool no"
        r module unload moduleconfigs
    }

    test {missing loadconfigs call} {
        catch {[r module loadex $testmodule CONFIG moduleconfigs.string "cool" ARGS noload]} e
        assert_match {*ERR*} $e
    }

    test {test loadex rejects bad configs} {
        # Bad config 200gb is over the limit
        catch {[r module loadex $testmodule CONFIG moduleconfigs.memory_numeric 200gb ARGS]} e
        assert_match {*ERR*} $e
        # We should completely remove all configs on a failed load
        assert_equal [r config get moduleconfigs.*] ""
        # No value for config, should error out
        catch {[r module loadex $testmodule CONFIG moduleconfigs.mutable_bool CONFIG moduleconfigs.enum two ARGS]} e
        assert_match {*ERR*} $e
        assert_equal [r config get moduleconfigs.*] ""
        # Asan will catch this if this string is not freed
        catch {[r module loadex $testmodule CONFIG moduleconfigs.string rejectisfreed]}
        assert_match {*ERR*} $e
        assert_equal [r config get moduleconfigs.*] ""
        # test we can't set random configs
        catch {[r module loadex $testmodule CONFIG maxclients 333]}
        assert_match {*ERR*} $e
        assert_equal [r config get moduleconfigs.*] ""
        assert_not_equal [r config get maxclients] "maxclients 333"
        # test we can't set other module's configs
        r module load $testmoduletwo
        catch {[r module loadex $testmodule CONFIG configs.test no]}
        assert_match {*ERR*} $e
        assert_equal [r config get configs.test] "configs.test yes"
        r module unload configs
    }

    test {test config rewrite with dynamic load} {
        #translates to: super \0secret password
        r module loadex $testmodule CONFIG moduleconfigs.string \x73\x75\x70\x65\x72\x20\x00\x73\x65\x63\x72\x65\x74\x20\x70\x61\x73\x73\x77\x6f\x72\x64 ARGS
        assert_not_equal [lsearch [lmap x [r module list] {dict get $x name}] moduleconfigs] -1
        assert_equal [r config get moduleconfigs.string] "moduleconfigs.string {super \0secret password}"
        r config set moduleconfigs.mutable_bool yes
        r config set moduleconfigs.memory_numeric 750
        r config set moduleconfigs.enum two
        r config set moduleconfigs.flags "four two"
        r config set moduleconfigs.unsigned_numeric 9223372036854775808
        r config rewrite
        restart_server 0 true false
        # Ensure configs we rewrote are present and that the conf file is readable
        assert_equal [r config get moduleconfigs.mutable_bool] "moduleconfigs.mutable_bool yes"
        assert_equal [r config get moduleconfigs.memory_numeric] "moduleconfigs.memory_numeric 750"
        assert_equal [r config get moduleconfigs.string] "moduleconfigs.string {super \0secret password}"
        assert_equal [r config get moduleconfigs.enum] "moduleconfigs.enum two"
        assert_equal [r config get moduleconfigs.flags] "moduleconfigs.flags {two four}"
        assert_equal [r config get moduleconfigs.numeric] "moduleconfigs.numeric -1"
        assert_equal [r config get moduleconfigs.unsigned_numeric] "moduleconfigs.unsigned_numeric 9223372036854775808"
        r module unload moduleconfigs
    }

    test {test multiple modules with configs} {
        r module load $testmodule
        r module loadex $testmoduletwo CONFIG configs.test yes
        assert_equal [r config get moduleconfigs.mutable_bool] "moduleconfigs.mutable_bool yes"
        assert_equal [r config get moduleconfigs.immutable_bool] "moduleconfigs.immutable_bool no"
        assert_equal [r config get moduleconfigs.memory_numeric] "moduleconfigs.memory_numeric 1024"
        assert_equal [r config get moduleconfigs.string] "moduleconfigs.string {secret password}"
        assert_equal [r config get moduleconfigs.enum] "moduleconfigs.enum one"
        assert_equal [r config get moduleconfigs.numeric] "moduleconfigs.numeric -1"
        assert_equal [r config get configs.test] "configs.test yes"
        r config set moduleconfigs.mutable_bool no
        r config set moduleconfigs.string nice
        r config set moduleconfigs.enum two
        r config set configs.test no
        assert_equal [r config get moduleconfigs.mutable_bool] "moduleconfigs.mutable_bool no"
        assert_equal [r config get moduleconfigs.string] "moduleconfigs.string nice"
        assert_equal [r config get moduleconfigs.enum] "moduleconfigs.enum two"
        assert_equal [r config get configs.test] "configs.test no"
        r config rewrite
        # test we can load from conf file with multiple different modules.
        restart_server 0 true false
        assert_equal [r config get moduleconfigs.mutable_bool] "moduleconfigs.mutable_bool no"
        assert_equal [r config get moduleconfigs.string] "moduleconfigs.string nice"
        assert_equal [r config get moduleconfigs.enum] "moduleconfigs.enum two"
        assert_equal [r config get configs.test] "configs.test no"
        r module unload moduleconfigs
        r module unload configs
    }

    test {test 1.module load 2.config rewrite 3.module unload 4.config rewrite works} {
        # Configs need to be removed from the old config file in this case.
        r module loadex $testmodule CONFIG moduleconfigs.memory_numeric 500 ARGS
        assert_not_equal [lsearch [lmap x [r module list] {dict get $x name}] moduleconfigs] -1
        r config rewrite
        r module unload moduleconfigs
        r config rewrite
        restart_server 0 true false
        # Ensure configs we rewrote are no longer present
        assert_equal [r config get moduleconfigs.*] ""
    }
    test {startup moduleconfigs} {
        # No loadmodule directive
        catch {exec $::VALKEY_SERVER_BIN --moduleconfigs.string "hello"} err
        assert_match {*Module Configuration detected without loadmodule directive or no ApplyConfig call: aborting*} $err

        # Bad config value
        catch {exec $::VALKEY_SERVER_BIN --loadmodule "$testmodule" --moduleconfigs.string "rejectisfreed"} err
        assert_match {*Issue during loading of configuration moduleconfigs.string : Cannot set string to 'rejectisfreed'*} $err

        # missing LoadConfigs call
        catch {exec $::VALKEY_SERVER_BIN --loadmodule "$testmodule" noload --moduleconfigs.string "hello"} err
        assert_match {*Module Configurations were not set, likely a missing LoadConfigs call. Unloading the module.*} $err

        # successful
        start_server [list overrides [list loadmodule "$testmodule" moduleconfigs.string "bootedup" moduleconfigs.enum two moduleconfigs.flags "two four"]] {
            assert_equal [r config get moduleconfigs.string] "moduleconfigs.string bootedup"
            assert_equal [r config get moduleconfigs.mutable_bool] "moduleconfigs.mutable_bool yes"
            assert_equal [r config get moduleconfigs.immutable_bool] "moduleconfigs.immutable_bool no"
            assert_equal [r config get moduleconfigs.enum] "moduleconfigs.enum two"
            assert_equal [r config get moduleconfigs.flags] "moduleconfigs.flags {two four}"
            assert_equal [r config get moduleconfigs.numeric] "moduleconfigs.numeric -1"
            assert_equal [r config get moduleconfigs.memory_numeric] "moduleconfigs.memory_numeric 1024"
        }
    }
    test {Module Update Args} {
        r module load $testmoduleparameter 10 20 30

        set t [r module list]
        set modulename [lmap x [r module list] {dict get $x name}]
        assert_not_equal [lsearch $modulename moduleparameter] -1
        assert_equal {10 20 30} [module_get_args moduleparameter]
        assert_equal OK [r testmoduleparameter.update.parameter 40 50 60 70]
        assert_equal {40 50 60 70} [module_get_args moduleparameter]
    }
}

start_server {tags {"modules acl"}} {
    r module load $testmodule

    test {Failed module config apply with requirepass keeps the default user's ACL password} {
        # SHA-256 of "secret".
        set h 2bb80d537b1da3e38bd30361aa855686bde0eacd7162fef6a25fe97bf527a25b
        r acl setuser default on #$h
        test_defer {r acl setuser default on nopass}
        # Equal values fail the module apply.
        catch {r config set requirepass foo moduleconfigs.memory_numeric 1000 moduleconfigs.numeric 1000} err
        assert_match {*cannot equal*} $err
        assert_equal {} [lindex [r config get requirepass] 1]
        set u [r acl getuser default]
        assert_equal [list $h] [dict get $u passwords]
        assert_equal -1 [lsearch [dict get $u flags] nopass]
    }

    test {Failed module config apply with requirepass keeps ACL LIST in sync with the restored password} {
        # SHA-256 of "secret".
        set h 2bb80d537b1da3e38bd30361aa855686bde0eacd7162fef6a25fe97bf527a25b
        r acl setuser default on #$h
        test_defer {r acl setuser default on nopass}
        # The failing apply caches the default user's ACL string while requirepass is "foo".
        catch {r config set requirepass foo moduleconfigs.memory_numeric 1000 moduleconfigs.numeric 1000} err
        assert_match {*cannot equal*} $err
        set line [lsearch -inline -glob [r acl list] {user default *}]
        assert_match "* #$h *" $line
    }

    test {Failed module config apply after a nested CONFIG SET keeps the default user's ACL password} {
        # SHA-256 of "secret".
        set h 2bb80d537b1da3e38bd30361aa855686bde0eacd7162fef6a25fe97bf527a25b
        r acl setuser default on #$h
        test_defer {r acl setuser default on nopass}
        # The failing apply first runs CONFIG SET maxmemory-clients 0 through ValkeyModule_Call.
        set old_mc [lindex [r config get maxmemory-clients] 1]
        test_defer {r config set maxmemory-clients $old_mc}
        r config set maxmemory-clients 1mb
        r moduleconfigs.nested_set_on_fail 1
        test_defer {r moduleconfigs.nested_set_on_fail 0}
        catch {r config set requirepass foo moduleconfigs.memory_numeric 1000 moduleconfigs.numeric 1000} err
        assert_match {*cannot equal*} $err
        # A raw client: valkey_client runs SELECT, which needs auth now.
        set c [valkey [srv 0 host] [srv 0 port] 0 $::tls]
        test_defer {$c close}
        assert_error {WRONGPASS*} {$c auth foo}
        assert_equal [list $h] [dict get [r acl getuser default] passwords]
        # The nested CONFIG SET took effect and was not rolled back with the outer one.
        assert_equal {maxmemory-clients 0} [r config get maxmemory-clients]
    }

    test {Failed CONFIG SET keeps the Lua engine in sync with a nested lua-enable-insecure-api change} {
        test_defer {r config set lua-enable-insecure-api no}
        # The failing apply runs CONFIG SET lua-enable-insecure-api no, then yes, before failing.
        r moduleconfigs.nested_set_on_fail 2
        test_defer {r moduleconfigs.nested_set_on_fail 0}
        r config resetstat
        catch {r config set lua-enable-insecure-api yes moduleconfigs.memory_numeric 1000 moduleconfigs.numeric 1000} err
        assert_match {*cannot equal*} $err
        # Both nested CONFIG SETs succeeded; only the outer one failed.
        assert_match {calls=3,*,failed_calls=1} [cmdrstat config\\|set r]
        assert_equal {lua-enable-insecure-api no} [r config get lua-enable-insecure-api]
        assert_error {*nonexistent global variable 'getfenv'*} {r eval "return getfenv()" 0}
    }

    test {Failed CONFIG SET keeps the Lua engine in sync after a SCRIPT FLUSH in a module apply} {
        test_defer {r config set lua-enable-insecure-api no}
        # The failing apply runs SCRIPT FLUSH, which rebuilds the engine with the new value.
        r moduleconfigs.nested_set_on_fail 3
        test_defer {r moduleconfigs.nested_set_on_fail 0}
        r config resetstat
        catch {r config set lua-enable-insecure-api yes moduleconfigs.memory_numeric 1000 moduleconfigs.numeric 1000} err
        assert_match {*cannot equal*} $err
        # The nested SCRIPT FLUSH ran and succeeded.
        assert_match {calls=1,*,failed_calls=0} [cmdrstat script\\|flush r]
        assert_equal {lua-enable-insecure-api no} [r config get lua-enable-insecure-api]
        assert_error {*nonexistent global variable 'getfenv'*} {r eval "return getfenv()" 0}
    }

    test {Failed module config apply after a failed nested CONFIG SET requirepass keeps the ACL password} {
        # SHA-256 of "secret".
        set h 2bb80d537b1da3e38bd30361aa855686bde0eacd7162fef6a25fe97bf527a25b
        r acl setuser default on #$h
        test_defer {r acl setuser default on nopass}
        # The failing apply runs CONFIG SET requirepass bar with a config that fails to apply.
        r moduleconfigs.nested_set_on_fail 5
        test_defer {r moduleconfigs.nested_set_on_fail 0}
        catch {r config set requirepass foo moduleconfigs.memory_numeric 1000 moduleconfigs.numeric 1000} err
        assert_match {*cannot equal*} $err
        assert_equal {requirepass {}} [r config get requirepass]
        set u [r acl getuser default]
        assert_equal [list $h] [dict get $u passwords]
        assert_equal -1 [lsearch [dict get $u flags] nopass]
    }

    test {Failed module config apply after a nested CONFIG SET requirepass fails its set phase keeps the ACL password} {
        # SHA-256 of "secret".
        set h 2bb80d537b1da3e38bd30361aa855686bde0eacd7162fef6a25fe97bf527a25b
        r acl setuser default on #$h
        test_defer {r acl setuser default on nopass}
        # The failing apply runs CONFIG SET requirepass bar maxmemory-policy bogus.
        r moduleconfigs.nested_set_on_fail 10
        test_defer {r moduleconfigs.nested_set_on_fail 0}
        r config resetstat
        catch {r config set requirepass foo moduleconfigs.memory_numeric 1000 moduleconfigs.numeric 1000} err
        assert_match {*cannot equal*} $err
        # Both the outer and the nested CONFIG SET ran and failed.
        assert_match {calls=2,*,failed_calls=2} [cmdrstat config\\|set r]
        assert_equal {requirepass {}} [r config get requirepass]
        set u [r acl getuser default]
        assert_equal [list $h] [dict get $u passwords]
        assert_equal -1 [lsearch [dict get $u flags] nopass]
    }

    test {Failed module config apply does not re-run module applies that never ran} {
        set calls [r moduleconfigs.bool_apply_calls]
        # numeric's apply fails, so mutable_bool's apply never runs.
        catch {r config set moduleconfigs.numeric 5 moduleconfigs.memory_numeric 5 moduleconfigs.mutable_bool no} err
        assert_match {*cannot equal*} $err
        assert_equal {moduleconfigs.mutable_bool yes} [r config get moduleconfigs.mutable_bool]
        assert_equal $calls [r moduleconfigs.bool_apply_calls]
    }

    test {Failed nested CONFIG SET keeps requirepass and the default user in sync after a deeper CONFIG SET} {
        test_defer {r acl setuser default on nopass}
        # The failing apply runs CONFIG SET requirepass bar moduleconfigs.mutable_bool no;
        # mutable_bool's apply runs CONFIG SET requirepass deeppass, which succeeds, then fails.
        r moduleconfigs.nested_set_on_fail 6
        test_defer {r moduleconfigs.nested_set_on_fail 0}
        set bool_calls [r moduleconfigs.bool_apply_calls]
        r config resetstat
        catch {r config set moduleconfigs.memory_numeric 1000 moduleconfigs.numeric 1000} err
        assert_match {*cannot equal*} $err
        # The depth-2 apply ran, and of the three CONFIG SETs only the deepest one succeeded.
        assert_morethan [r moduleconfigs.bool_apply_calls] $bool_calls
        assert_match {calls=3,*,failed_calls=2} [cmdrstat config\\|set r]
        assert_equal {moduleconfigs.mutable_bool yes} [r config get moduleconfigs.mutable_bool]
        # The middle command's rollback restored the empty requirepass and reconciled the default user.
        assert_equal {requirepass {}} [r config get requirepass]
        set c [valkey [srv 0 host] [srv 0 port] 0 $::tls]
        test_defer {$c close}
        assert_equal PONG [$c ping]
    }

    test {Failed nested CONFIG SET reconciles only the flagged config a deeper command changed} {
        # SHA-256 of "secret".
        set h 2bb80d537b1da3e38bd30361aa855686bde0eacd7162fef6a25fe97bf527a25b
        r acl setuser default on #$h
        test_defer {r acl setuser default on nopass}
        test_defer {r config set lua-enable-insecure-api no}
        # The failing apply runs CONFIG SET requirepass inner lua-enable-insecure-api yes
        # moduleconfigs.mutable_bool no; mutable_bool's apply runs SCRIPT FLUSH, then fails.
        r moduleconfigs.nested_set_on_fail 7
        test_defer {r moduleconfigs.nested_set_on_fail 0}
        catch {r config set requirepass outer moduleconfigs.memory_numeric 1000 moduleconfigs.numeric 1000} err
        assert_match {*cannot equal*} $err
        assert_equal {requirepass {}} [r config get requirepass]
        set u [r acl getuser default]
        assert_equal [list $h] [dict get $u passwords]
        assert_equal -1 [lsearch [dict get $u flags] nopass]
        assert_equal {lua-enable-insecure-api no} [r config get lua-enable-insecure-api]
        assert_error {*nonexistent global variable 'getfenv'*} {r eval "return getfenv()" 0}
    }

    test {Failed CONFIG SET requirepass keeps the default user in sync after a successful nested CONFIG SET requirepass} {
        test_defer {r acl setuser default on nopass}
        # The failing apply runs CONFIG SET requirepass bar, which succeeds.
        r moduleconfigs.nested_set_on_fail 9
        test_defer {r moduleconfigs.nested_set_on_fail 0}
        r config resetstat
        catch {r config set requirepass outer moduleconfigs.memory_numeric 1000 moduleconfigs.numeric 1000} err
        assert_match {*cannot equal*} $err
        # Two CONFIG SET calls ran, and only the outer one failed.
        assert_match {calls=2,*,failed_calls=1} [cmdrstat config\\|set r]
        assert_equal {requirepass {}} [r config get requirepass]
        set c [valkey [srv 0 host] [srv 0 port] 0 $::tls]
        test_defer {$c close}
        catch {$c ping} res
        assert_equal PONG $res
    }

    test {Failed nested CONFIG SET of lua-enable-insecure-api keeps the script cache} {
        test_defer {r config set lua-enable-insecure-api no}
        set sha [r script load {return 1}]
        # The failing apply runs CONFIG SET lua-enable-insecure-api no locale-collate <invalid>.
        r moduleconfigs.nested_set_on_fail 8
        test_defer {r moduleconfigs.nested_set_on_fail 0}
        r config resetstat
        catch {r config set lua-enable-insecure-api yes moduleconfigs.memory_numeric 1000 moduleconfigs.numeric 1000} err
        assert_match {*cannot equal*} $err
        # The nested CONFIG SET ran and failed too.
        assert_match {calls=2,*,failed_calls=2} [cmdrstat config\\|set r]
        assert_equal {lua-enable-insecure-api no} [r config get lua-enable-insecure-api]
        assert_equal {1} [r script exists $sha]
        assert_error {*nonexistent global variable 'getfenv'*} {r eval "return getfenv()" 0}
    }

    test {Failed module config apply re-runs the failing apply on rollback} {
        set calls [r moduleconfigs.longlong_apply_calls]
        # numeric's apply fails forward, and is re-run once with the restored values.
        catch {r config set moduleconfigs.numeric 7 moduleconfigs.memory_numeric 7} err
        assert_match {*cannot equal*} $err
        assert_equal [expr {$calls + 2}] [r moduleconfigs.longlong_apply_calls]
    }

    # Keep last: on failure the server may no longer listen on its port.
    test {Failed module config apply rolls back a port change made by the same CONFIG SET} {
        # Under --tls, [srv 0 port] is the tls-port; this test changes the plain port.
        set old [lindex [r config get port] 1]
        set new [find_available_port $::baseport $::portcount]
        catch {r config set port $new moduleconfigs.memory_numeric 1000 moduleconfigs.numeric 1000} err
        assert_match {*cannot equal*} $err
        assert_equal [list port $old] [r config get port]
        if {![catch {socket 127.0.0.1 $new} sock]} {
            close $sock
            fail "still listening on port $new"
        }
        set c [valkey [srv 0 host] $old 0 0]
        test_defer {$c close}
        assert_equal PONG [$c ping]
    }
}

start_server {tags {"modules acl"}} {
    r module load $testmodule
    # SHA-256 of "secret".
    set h 2bb80d537b1da3e38bd30361aa855686bde0eacd7162fef6a25fe97bf527a25b

    # The default user still has only the password set with ACL SETUSER, and a
    # new connection without AUTH is refused.
    proc assert_default_password_kept {h} {
        assert_equal {requirepass {}} [r config get requirepass]
        set u [r acl getuser default]
        assert_equal [list $h] [dict get $u passwords]
        assert_equal -1 [lsearch [dict get $u flags] nopass]
        set rd [valkey [srv 0 host] [srv 0 port] 0 $::tls]
        catch {$rd ping} e
        $rd close
        assert_match {NOAUTH*} $e
    }

    test {Failed CONFIG SET requirepass keeps the ACL password when a module set callback runs a failing CONFIG SET} {
        r acl setuser default on #$h
        test_defer {r acl setuser default on nopass}
        # numeric's set callback runs CONFIG SET requirepass bar locale-collate <invalid>.
        r moduleconfigs.nested_config_set 1
        test_defer {r moduleconfigs.nested_config_set 0}
        catch {r config set requirepass foo moduleconfigs.memory_numeric 1000 moduleconfigs.numeric 1000} err
        assert_match {*cannot equal*} $err
        # The nested CONFIG SET ran once, and failed.
        assert_equal 1 [r moduleconfigs.nested_config_set 0]
        assert_default_password_kept $h
    }

    test {Failed CONFIG SET requirepass keeps the ACL password when a FORK_CHILD_BORN handler runs a failing CONFIG SET} {
        r acl setuser default on #$h
        test_defer {r acl setuser default on nopass}
        # The appendonly apply forks the AOF rewrite; the module's fork-born
        # handler runs CONFIG SET requirepass bar locale-collate <invalid>.
        r moduleconfigs.nested_config_set 2
        test_defer {r moduleconfigs.nested_config_set 0}
        test_defer {r config set appendonly no}
        catch {r config set requirepass foo appendonly yes moduleconfigs.memory_numeric 1000 moduleconfigs.numeric 1000} err
        assert_match {*cannot equal*} $err
        assert_equal 1 [r moduleconfigs.nested_config_set 0]
        assert_equal {appendonly no} [r config get appendonly]
        assert_default_password_kept $h
    }

    test {Set-phase failure after a nested CONFIG SET requirepass from a set callback reconciles the default user} {
        r acl setuser default on #$h
        test_defer {r acl setuser default on nopass}
        # numeric's set callback runs CONFIG SET requirepass bar, which succeeds.
        r moduleconfigs.nested_config_set 3
        test_defer {r moduleconfigs.nested_config_set 0}
        catch {r config set requirepass foo moduleconfigs.numeric 1000 maxmemory-policy bogus} err
        assert_match {*maxmemory-policy*} $err
        assert_equal 1 [r moduleconfigs.nested_config_set 0]
        # The default user follows the restored, empty requirepass.
        assert_equal {requirepass {}} [r config get requirepass]
        assert_equal {} [dict get [r acl getuser default] passwords]
        # A later CONFIG SET requirepass bar is applied.
        r acl setuser default on resetpass >q
        r config set requirepass bar
        test_defer {r config set requirepass ""}
        set rd [valkey [srv 0 host] [srv 0 port] 0 $::tls]
        assert_equal OK [$rd auth bar]
        $rd close
    }

    test {Set-phase failure after a nested SCRIPT FLUSH from a set callback reconciles the Lua engine} {
        test_defer {r config set lua-enable-insecure-api no}
        # numeric's set callback runs SCRIPT FLUSH, which rebuilds the engine with the pending value.
        r moduleconfigs.nested_config_set 4
        test_defer {r moduleconfigs.nested_config_set 0}
        catch {r config set lua-enable-insecure-api yes moduleconfigs.numeric 1000 maxmemory-policy bogus} err
        assert_match {*maxmemory-policy*} $err
        assert_equal 1 [r moduleconfigs.nested_config_set 0]
        assert_equal {lua-enable-insecure-api no} [r config get lua-enable-insecure-api]
        assert_error {*nonexistent global variable 'getfenv'*} {r eval "return getfenv()" 0}
    }

    test {Failed module config apply reconciles lua-enable-insecure-api that a set callback already set} {
        test_defer {r config set lua-enable-insecure-api no}
        # numeric's set callback runs CONFIG SET lua-enable-insecure-api yes, so the
        # outer command's own yes is unchanged and queues no apply.
        r moduleconfigs.nested_config_set 5
        test_defer {r moduleconfigs.nested_config_set 0}
        catch {r config set moduleconfigs.memory_numeric 1000 moduleconfigs.numeric 1000 lua-enable-insecure-api yes} err
        assert_match {*cannot equal*} $err
        assert_equal 1 [r moduleconfigs.nested_config_set 0]
        assert_equal {lua-enable-insecure-api no} [r config get lua-enable-insecure-api]
        assert_error {*nonexistent global variable 'getfenv'*} {r eval "return getfenv()" 0}
    }

    test {Failed module config apply reconciles requirepass that a set callback already set} {
        r acl setuser default on #$h
        test_defer {r acl setuser default on nopass}
        # numeric's set callback runs CONFIG SET requirepass bar, so the outer
        # command's own requirepass bar is unchanged and queues no apply.
        r moduleconfigs.nested_config_set 3
        test_defer {r moduleconfigs.nested_config_set 0}
        catch {r config set moduleconfigs.memory_numeric 1000 moduleconfigs.numeric 1000 requirepass bar} err
        assert_match {*cannot equal*} $err
        assert_equal 1 [r moduleconfigs.nested_config_set 0]
        # The default user follows the restored, empty requirepass.
        assert_equal {requirepass {}} [r config get requirepass]
        assert_equal {} [dict get [r acl getuser default] passwords]
    }

    test {Set-phase failure on lua-enable-insecure-api after a nested CONFIG SET of it reconciles the Lua engine} {
        test_defer {r config set lua-enable-insecure-api no}
        # numeric's set callback runs CONFIG SET lua-enable-insecure-api yes, which succeeds.
        r moduleconfigs.nested_config_set 5
        test_defer {r moduleconfigs.nested_config_set 0}
        catch {r config set moduleconfigs.numeric 1000 lua-enable-insecure-api bogus} err
        assert_match {*lua-enable-insecure-api*} $err
        assert_equal 1 [r moduleconfigs.nested_config_set 0]
        assert_equal {lua-enable-insecure-api no} [r config get lua-enable-insecure-api]
        assert_error {*nonexistent global variable 'getfenv'*} {r eval "return getfenv()" 0}
    }

    test {Failed core apply after a nested CONFIG SET lua-enable-insecure-api from a set callback reconciles the Lua engine} {
        test_defer {r config set lua-enable-insecure-api no}
        # Hold a port so the port apply fails after the set phase.
        set busy [find_available_port $::baseport $::portcount]
        set ln [socket -server dummy -myaddr 127.0.0.1 $busy]
        test_defer {close $ln}
        # numeric's set callback runs CONFIG SET lua-enable-insecure-api yes, which succeeds.
        r moduleconfigs.nested_config_set 5
        test_defer {r moduleconfigs.nested_config_set 0}
        catch {r config set moduleconfigs.numeric 1000 lua-enable-insecure-api yes port $busy} err
        assert_match {*port*} $err
        assert_equal 1 [r moduleconfigs.nested_config_set 0]
        assert_equal {lua-enable-insecure-api no} [r config get lua-enable-insecure-api]
        assert_error {*nonexistent global variable 'getfenv'*} {r eval "return getfenv()" 0}
    }
}
