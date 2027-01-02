# Test ACL permissions for cluster commands

tags {tls:skip external:skip cluster} {
    start_cluster 2 0 {tags {"external:skip cluster acl"}} {
        test {Test CLUSTER MIGRATESLOTS with database permissions} {
            set target_id [R 1 CLUSTER MYID]
            
            R 0 ACL SETUSER cluster-migrate-user on nopass +cluster +select ~* db=0
            
            set r2 [valkey [srv 0 host] [srv 0 port] 0 $::tls]
            $r2 auth cluster-migrate-user ""
            $r2 select 0
            
            catch {$r2 cluster migrateslots slotsrange 100 100 node $target_id} e
            assert_match "*NOPERM*database*" $e
            
            R 0 ACL SETUSER cluster-migrate-user alldbs
            
            catch {$r2 cluster migrateslots slotsrange 100 100 node $target_id} e
            assert {![string match "*NOPERM*database*" $e]}
            
            $r2 close
            R 0 ACL DELUSER cluster-migrate-user
        }

        test {Test CLUSTER CANCELSLOTMIGRATIONS with database permissions} {
            R 0 ACL SETUSER cluster-cancel-user on nopass +cluster +select ~* db=0
            
            set r2 [valkey [srv 0 host] [srv 0 port] 0 $::tls]
            $r2 auth cluster-cancel-user ""
            $r2 select 0
            
            catch {$r2 cluster cancelslotmigrations} e
            assert_match "*NOPERM*database*" $e
            
            R 0 ACL SETUSER cluster-cancel-user alldbs
            
            catch {$r2 cluster cancelslotmigrations} e
            assert {![string match "*NOPERM*database*" $e]}
            
            $r2 close
            R 0 ACL DELUSER cluster-cancel-user
        }

        test {Test CLUSTER FLUSHSLOT with database permissions} {
            R 0 ACL SETUSER cluster-flushslot-user on nopass +cluster +select ~* db=0

            set r2 [valkey [srv 0 host] [srv 0 port] 0 $::tls]
            $r2 auth cluster-flushslot-user ""
            $r2 select 0

            set key_slot [R 0 CLUSTER KEYSLOT FC]

            assert_error "*NOPERM*database*" {$r2 cluster flushslot $key_slot}
            assert_error "*NOPERM*database*" {$r2 cluster flushslot $key_slot SYNC}
            assert_error "*NOPERM*database*" {$r2 cluster flushslot $key_slot ASYNC}

            R 0 ACL SETUSER cluster-flushslot-user alldbs

            assert_equal {OK} [$r2 cluster flushslot $key_slot]

            $r2 close
            R 0 ACL DELUSER cluster-flushslot-user
        }
    }

    start_cluster 2 1 {tags {"external:skip cluster acl"}} {
        test {CLUSTER SYNCSLOTS ESTABLISH rejects scripting and MULTI commands} {
            set node1_id [R 1 CLUSTER MYID]

            # Find a hash tag owned by primary 0 (slots 0..8191) and use a slot
            # owned by primary 1 (8192..16383) as the importing slot.
            set primary_tag ""
            for {set i 0} {$i < 1000} {incr i} {
                if {[R 0 CLUSTER KEYSLOT "{$i}"] < 8192} {
                    set primary_tag "{$i}"
                    break
                }
            }
            assert {$primary_tag ne ""}
            set secret_key "secret_${primary_tag}"
            set import_slot 8192

            R 0 SET $secret_key orig
            R 0 FUNCTION LOAD REPLACE "#!lua name=syncslots_acl_lib\nserver.register_function('f', function() server.pcall('SET', '$secret_key', 'changed') return 1 end)\nserver.register_function{function_name='f_ro', callback=function() server.pcall('GET', '$secret_key') return 1 end, flags={'no-writes'}}"
            set sha [R 0 SCRIPT LOAD "server.pcall('SET', '$secret_key', 'changed') return 1"]
            set sha_ro [R 0 SCRIPT LOAD "server.pcall('GET', '$secret_key') return 1"]
            wait_for_ofs_sync [Rn 0] [Rn 2]
            R 2 READONLY

            # Grant a restricted user access to scripting, transactions, and syncslots.
            foreach idx {0 2} {
                R $idx ACL SETUSER syncuser on >pw ~u:* +@read +@write +eval +eval_ro +evalsha +evalsha_ro +fcall +fcall_ro +multi +exec +cluster|syncslots
            }
            test_defer {R 0 ACL DELUSER syncuser}
            test_defer {R 2 ACL DELUSER syncuser}

            set cases [list \
                [list EVAL "server.pcall('SET', '$secret_key', 'changed') return 1" 0] \
                [list EVALSHA $sha 0] \
                [list EVAL_RO "server.pcall('GET', '$secret_key') return 1" 0] \
                [list EVALSHA_RO $sha_ro 0] \
                [list FCALL f 0] \
                [list FCALL_RO f_ro 0] \
                [list MULTI] \
            ]

            set job_idx 0
            foreach cmd $cases {
                incr job_idx
                set jobname [format "%040d" $job_idx]
                set cmd_loglines [count_log_lines 0]
                set c [valkey_deferring_client_by_addr [srv 0 host] [srv 0 port]]
                $c auth syncuser pw
                assert_equal {OK} [$c read]
                $c CLUSTER SYNCSLOTS ESTABLISH SOURCE $node1_id NAME $jobname SLOTSRANGE $import_slot $import_slot
                assert_equal {OK} [$c read]

                # After ESTABLISH the server sets reply_off and drops the client
                # on any error reply, so send the command and wait for the job to fail.
                $c {*}$cmd
                $c flush

                wait_for_condition 50 100 {
                    [catch {
                        set m [R 0 CLUSTER GETSLOTMIGRATIONS]
                        set found 0
                        foreach entry $m {
                            if {[dict get $entry name] eq $jobname && [dict get $entry state] eq "failed"} {
                                set found 1
                            }
                        }
                        set found
                    } res] == 0 && $res == 1
                } else {
                    $c close
                    fail "Expected migration job $jobname to fail after sending $cmd (got [R 0 CLUSTER GETSLOTMIGRATIONS], replica=[R 2 GET $secret_key])"
                }

                catch {$c close}

                set cmd_name [string tolower [lindex $cmd 0]]
                wait_for_log_messages 0 [list "*Command '$cmd_name' is not allowed on a slot import client*"] $cmd_loglines 50 100

                # Force a round trip to the replica so any leaked command would apply.
                R 0 INCR "u:${primary_tag}marker_$job_idx"
                wait_for_ofs_sync [Rn 0] [Rn 2]

                assert_equal {orig} [R 0 GET $secret_key]
                assert_equal {orig} [R 2 GET $secret_key]
            }
        }

        test {CLUSTER SYNCSLOTS is not allowed inside MULTI} {
            set node1_id [R 1 CLUSTER MYID]
            set fake_jobname [string repeat "a" 40]
            R 0 ACL SETUSER syncuser on >pw +multi +exec +discard +cluster|syncslots
            test_defer {R 0 ACL DELUSER syncuser}
            set mc [valkey [srv 0 host] [srv 0 port] 0 $::tls]
            $mc auth syncuser pw
            assert_equal {OK} [$mc MULTI]
            assert_error "*ERR Command 'cluster|syncslots' not allowed inside a transaction*" {
                $mc CLUSTER SYNCSLOTS ESTABLISH SOURCE $node1_id NAME $fake_jobname SLOTSRANGE 8192 8192
            }
            $mc DISCARD
            $mc close
        }
    }
}
