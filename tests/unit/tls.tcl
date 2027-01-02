start_server {tags {"tls"}} {
    if {$::tls} {
        package require tls

        set ::tls_groups 0
        if {![catch {exec $::VALKEY_CLI_BIN --help} help]} {
            set ::tls_groups [string match "*--tls-groups*" $help]
        }

        proc check_client_stuck {control_client client_port {min_omem 1}} {
            set clients [$control_client CLIENT LIST]
            foreach client [split $clients "\n"] {
                if {[regexp "addr=127.0.0.1:$client_port" $client]} {
                    if {[regexp {omem=([0-9]+)} $client -> omem]} {
                        return [expr {$omem >= $min_omem}]
                    }
                }
            }
            return 0
        }

        if {$::tls_groups} {
            proc tls_valkey_cli {host port groups} {
                set cmd [valkeycli $host $port [list \
                    --tls-ciphers ECDHE-RSA-AES128-GCM-SHA256 \
                    --tls-groups $groups \
                    PING]]
                string trim [exec {*}$cmd 2>@1]
            }
        }

        test {TLS: Not accepting non-TLS connections on a TLS port} {
            set s [valkey [srv 0 host] [srv 0 port]]
            catch {$s PING} e
            set e
        } {*I/O error*}

        test {TLS: Verify tls-auth-clients behaves as expected} {
            set s [valkey [srv 0 host] [srv 0 port]]
            ::tls::import [$s channel] -cafile $::tlsdir/ca.crt
            catch {$s PING} e
            assert_match {*error*} $e

            r CONFIG SET tls-auth-clients no

            set s [valkey [srv 0 host] [srv 0 port]]
            ::tls::import [$s channel] -cafile $::tlsdir/ca.crt
            catch {$s PING} e
            assert_match {PONG} $e

            r CONFIG SET tls-auth-clients optional

            set s [valkey [srv 0 host] [srv 0 port]]
            ::tls::import [$s channel] -cafile $::tlsdir/ca.crt
            catch {$s PING} e
            assert_match {PONG} $e

            r CONFIG SET tls-auth-clients yes

            set s [valkey [srv 0 host] [srv 0 port]]
            ::tls::import [$s channel] -cafile $::tlsdir/ca.crt
            catch {$s PING} e
            assert_match {*error*} $e
        }

        test {TLS: Verify tls-protocols behaves as expected} {
            r CONFIG SET tls-protocols TLSv1.2

            set s [valkey [srv 0 host] [srv 0 port] 0 1 {-tls1.2 0}]
            catch {$s PING} e
            assert_match {*I/O error*} $e

            set s [valkey [srv 0 host] [srv 0 port] 0 1 {-tls1.2 1}]
            catch {$s PING} e
            assert_match {PONG} $e

            r CONFIG SET tls-protocols ""
        }

        test {TLS: Verify tls-ciphers behaves as expected} {
            r CONFIG SET tls-protocols TLSv1.2
            r CONFIG SET tls-ciphers "DEFAULT:-AES128-SHA256"

            set s [valkey [srv 0 host] [srv 0 port] 0 1 {-cipher "-ALL:AES128-SHA256"}]
            catch {$s PING} e
            assert_match {*I/O error*} $e

            set s [valkey [srv 0 host] [srv 0 port] 0 1 {-cipher "-ALL:AES256-SHA256"}]
            catch {$s PING} e
            assert_match {PONG} $e

            r CONFIG SET tls-ciphers "DEFAULT"

            set s [valkey [srv 0 host] [srv 0 port] 0 1 {-cipher "-ALL:AES128-SHA256"}]
            catch {$s PING} e
            assert_match {PONG} $e

            r CONFIG SET tls-protocols ""
            r CONFIG SET tls-ciphers "DEFAULT"
        }

        test {TLS: Verify tls-prefer-server-ciphers behaves as expected} {
            r CONFIG SET tls-protocols TLSv1.2
            r CONFIG SET tls-ciphers "AES128-SHA256:AES256-SHA256"

            set s [valkey [srv 0 host] [srv 0 port] 0 1 {-cipher "AES256-SHA256:AES128-SHA256"}]
            catch {$s PING} e
            assert_match {PONG} $e

            assert_equal "AES256-SHA256" [dict get [::tls::status [$s channel]] cipher]

            r CONFIG SET tls-prefer-server-ciphers yes

            set s [valkey [srv 0 host] [srv 0 port] 0 1 {-cipher "AES256-SHA256:AES128-SHA256"}]
            catch {$s PING} e
            assert_match {PONG} $e

            assert_equal "AES128-SHA256" [dict get [::tls::status [$s channel]] cipher]

            r CONFIG SET tls-protocols ""
            r CONFIG SET tls-ciphers "DEFAULT"
        }

        test {TLS: Verify tls-groups validates group names} {
            if {!$::tls_groups} {
                skip "TLS named groups are not supported by this build"
            }
            test_config_set r tls-groups prime256v1

            catch {r CONFIG SET tls-groups "invalid-group"} e
            assert_match {*Unable to update TLS configuration*} $e
        }

        test {TLS: Verify tls-groups with a common group} {
            if {!$::tls_groups} {
                skip "TLS named groups are not supported by this build"
            }
            test_config_set r tls-protocols TLSv1.2
            test_config_set r tls-ciphers ECDHE-RSA-AES128-GCM-SHA256
            test_config_set r tls-groups prime256v1

            assert_equal {PONG} [tls_valkey_cli [srv 0 host] [srv 0 port] prime256v1]
        }

        test {TLS: Verify tls-groups with disjoint groups} {
            if {!$::tls_groups} {
                skip "TLS named groups are not supported by this build"
            }
            test_config_set r tls-protocols TLSv1.2
            test_config_set r tls-ciphers ECDHE-RSA-AES128-GCM-SHA256
            test_config_set r tls-groups prime256v1

            assert_equal 1 [catch {tls_valkey_cli [srv 0 host] [srv 0 port] secp384r1} e]
            assert_no_match {*PONG*} $e
        }

        test {TLS: Verify tls-cert-file is also used as a client cert if none specified} {
            set master [srv 0 client]
            set master_host [srv 0 host]
            set master_port [srv 0 port]

            # Use a non-restricted client/server cert for the replica
            set valkey_crt [format "%s/tests/tls/valkey.crt" [pwd]]
            set valkey_key [format "%s/tests/tls/valkey.key" [pwd]]

            start_server [list overrides [list tls-cert-file $valkey_crt tls-key-file $valkey_key] \
                               omit [list tls-client-cert-file tls-client-key-file]] {
                set replica [srv 0 client]
                $replica replicaof $master_host $master_port
                wait_for_condition 30 100 {
                    [string match {*master_link_status:up*} [$replica info replication]]
                } else {
                    fail "Can't authenticate to master using just tls-cert-file!"
                }
            }
        }

        test {TLS: basic dual certificates support} {
            # backup current certificates
            set orig_server_crt [lindex [r config get tls-cert-file] 1]
            set orig_server_key [lindex [r config get tls-key-file] 1]
            set orig_server_alt_crt [lindex [r config get tls-alt-cert-file] 1]
            set orig_server_alt_key [lindex [r config get tls-alt-key-file] 1]
            set ca_file [lindex [r config get tls-ca-cert-file] 1]

            set valkey_crt [format "%s/tests/tls/valkey.crt" [pwd]]
            set valkey_key [format "%s/tests/tls/valkey.key" [pwd]]
            set valkey_ec_crt [format "%s/tests/tls/valkey-ec.crt" [pwd]]
            set valkey_ec_key [format "%s/tests/tls/valkey-ec.key" [pwd]]
            try {
                r CONFIG SET tls-cert-file $valkey_ec_crt tls-key-file $valkey_ec_key tls-alt-cert-file $valkey_crt tls-alt-key-file $valkey_key
                set s [valkey_client]
                assert_equal "PONG" [$s PING]
                $s close
                # also test connecting with openssl without ec ciphers support
                set port [lindex [r config get tls-port] 1]
                catch {exec openssl s_client -connect localhost:$port -CAfile $valkey_crt -sigalgs "rsa_pss_pss_sha256:rsa_pss_rsae_sha256" < /dev/null} out
                assert_match {*Peer signature type: [rR][sS][aA][-_][pP][sS][sS]*} $out
            } finally {
                #cleanup
                r CONFIG SET tls-cert-file $orig_server_crt tls-key-file $orig_server_key tls-alt-cert-file $orig_server_alt_crt tls-alt-key-file $orig_server_alt_key
            }
        }

        test {TLS: INFO reports each certificate against the config that loaded it} {
            set rsa_crt [format "%s/tests/tls/valkey.crt" [pwd]]
            set rsa_key [format "%s/tests/tls/valkey.key" [pwd]]
            set ec_crt [format "%s/tests/tls/valkey-ec.crt" [pwd]]
            set ec_key [format "%s/tests/tls/valkey-ec.key" [pwd]]

            # With one certificate there is nothing to attribute, so this pins which
            # serial belongs to which file.
            start_server [list overrides [list tls-cert-file $ec_crt tls-key-file $ec_key]] {
                set info [r info tls]
                set ec_serial [getInfoProperty $info tls_server_cert_serial]
                assert {$ec_serial ni {"" "none"}}
                assert_equal "none" [getInfoProperty $info tls_server_alt_cert_serial]
            }

            # OpenSSL orders its certificate slots by key algorithm, not by the order
            # the certificates were configured, so the EC certificate has to follow the
            # config it was given to rather than staying on one side.
            start_server [list overrides [list tls-cert-file $ec_crt tls-key-file $ec_key \
                                              tls-alt-cert-file $rsa_crt tls-alt-key-file $rsa_key]] {
                set info [r info tls]
                assert_equal $ec_serial [getInfoProperty $info tls_server_cert_serial]
                set rsa_serial [getInfoProperty $info tls_server_alt_cert_serial]
                assert {$rsa_serial ne $ec_serial}
            }

            start_server [list overrides [list tls-cert-file $rsa_crt tls-key-file $rsa_key \
                                              tls-alt-cert-file $ec_crt tls-alt-key-file $ec_key]] {
                set info [r info tls]
                assert_equal $rsa_serial [getInfoProperty $info tls_server_cert_serial]
                assert_equal $ec_serial [getInfoProperty $info tls_server_alt_cert_serial]
            }
        }

        test {TLS: INFO follows the config across a background reload} {
            if {$::tls_module} {
                # The auto-reload cron is only installed when TLS is built in
                skip "Not supported with TLS built as a module"
            }

            set rsa_crt [format "%s/tests/tls/valkey.crt" [pwd]]
            set rsa_key [format "%s/tests/tls/valkey.key" [pwd]]
            set ec_crt [format "%s/tests/tls/valkey-ec.crt" [pwd]]
            set ec_key [format "%s/tests/tls/valkey-ec.key" [pwd]]
            set tmp_crt [format "%s/tests/tls/reload-primary.crt" [pwd]]
            set tmp_key [format "%s/tests/tls/reload-primary.key" [pwd]]
            set tmp_alt_crt [format "%s/tests/tls/reload-alt.crt" [pwd]]
            set tmp_alt_key [format "%s/tests/tls/reload-alt.key" [pwd]]
            file copy -force $ec_crt $tmp_crt
            file copy -force $ec_key $tmp_key
            file copy -force $rsa_crt $tmp_alt_crt
            file copy -force $rsa_key $tmp_alt_key

            try {
                start_server [list overrides [list tls-cert-file $tmp_crt tls-key-file $tmp_key \
                                                  tls-alt-cert-file $tmp_alt_crt tls-alt-key-file $tmp_alt_key \
                                                  tls-auto-reload-interval 1]] {
                    set info [r info tls]
                    set before_primary [getInfoProperty $info tls_server_cert_serial]
                    set before_alt [getInfoProperty $info tls_server_alt_cert_serial]
                    assert {$before_primary ni {"" "none"}}
                    assert {$before_primary ne $before_alt}

                    # The reload builds its context off the main thread, so it has to
                    # carry its own mapping. Trade the two files, and the two reported
                    # serials have to trade with them.
                    file copy -force $rsa_crt $tmp_crt
                    file copy -force $rsa_key $tmp_key
                    file copy -force $ec_crt $tmp_alt_crt
                    file copy -force $ec_key $tmp_alt_key
                    wait_for_log_messages 0 {"*TLS materials reloaded successfully*"} 0 150 100

                    set info [r info tls]
                    assert_equal $before_alt [getInfoProperty $info tls_server_cert_serial]
                    assert_equal $before_primary [getInfoProperty $info tls_server_alt_cert_serial]
                }
            } finally {
                file delete -force $tmp_crt $tmp_key $tmp_alt_crt $tmp_alt_key
            }
        }

        test {TLS: alt cert and key files must be provided together} {
            # backup current certificates
            set orig_server_crt [lindex [r config get tls-cert-file] 1]
            set orig_server_key [lindex [r config get tls-key-file] 1]
            set orig_server_alt_crt [lindex [r config get tls-alt-cert-file] 1]
            set orig_server_alt_key [lindex [r config get tls-alt-key-file] 1]

            try {
                r CONFIG SET tls-cert-file $orig_server_crt tls-key-file $orig_server_key tls-alt-cert-file "" tls-alt-key-file ""

                catch {r CONFIG SET tls-alt-cert-file $orig_server_crt} e
                assert_match {*related to argument 'tls-alt-cert-file'*} $e
                catch {r CONFIG SET tls-alt-key-file $orig_server_key} e
                assert_match {*related to argument 'tls-alt-key-file'*} $e
            } finally {
                #cleanup
                r CONFIG SET tls-cert-file $orig_server_crt tls-key-file $orig_server_key tls-alt-cert-file $orig_server_alt_crt tls-alt-key-file $orig_server_alt_key
            }
        }

        test {TLS: the same certificate twice not allowed} {
            # backup current certificates
            set orig_server_crt [lindex [r config get tls-cert-file] 1]
            set orig_server_key [lindex [r config get tls-key-file] 1]
            set orig_server_alt_crt [lindex [r config get tls-alt-cert-file] 1]
            set orig_server_alt_key [lindex [r config get tls-alt-key-file] 1]

            try {
                catch {r CONFIG SET tls-alt-cert-file $orig_server_crt tls-alt-key-file $orig_server_key} e
                assert_match {*Unable to update TLS configuration*} $e
            } finally {
                #cleanup
                r CONFIG SET tls-cert-file $orig_server_crt tls-key-file $orig_server_key tls-alt-cert-file $orig_server_alt_crt tls-alt-key-file $orig_server_alt_key
            }
        }

        test {TLS: Two certificates of the same type not allowed} {
            # backup current certificates
            set orig_server_crt [lindex [r config get tls-cert-file] 1]
            set orig_server_key [lindex [r config get tls-key-file] 1]
            set orig_server_alt_crt [lindex [r config get tls-alt-cert-file] 1]
            set orig_server_alt_key [lindex [r config get tls-alt-key-file] 1]

            set valkey_crt [format "%s/tests/tls/valkey.crt" [pwd]]
            set valkey_key [format "%s/tests/tls/valkey.key" [pwd]]
            set valkey_ec_crt [format "%s/tests/tls/valkey-ec.crt" [pwd]]
            set valkey_ec_key [format "%s/tests/tls/valkey-ec.key" [pwd]]
            set valkey_pw_crt [format "%s/tests/tls/valkey-pw.crt" [pwd]]
            set valkey_pw_key [format "%s/tests/tls/valkey-pw.key" [pwd]]
            set valkey_ec_pw_crt [format "%s/tests/tls/valkey-ec-pw.crt" [pwd]]
            set valkey_ec_pw_key [format "%s/tests/tls/valkey-ec-pw.key" [pwd]]

            try {
                r CONFIG SET tls-cert-file $valkey_ec_crt tls-key-file $valkey_ec_key tls-alt-cert-file $valkey_crt tls-alt-key-file $valkey_key
                set s [valkey_client]
                assert_equal "PONG" [$s PING]
                $s close
                catch {r CONFIG SET tls-alt-cert-file $valkey_ec_pw_crt tls-alt-key-file $valkey_ec_pw_key tls-key-file-pass 1234} e
                assert_match {*Unable to update TLS configuration*} $e
                catch {r CONFIG SET tls-cert-file $valkey_pw_crt tls-key-file $valkey_pw_key tls-key-file-pass 1234} e
                assert_match {*Unable to update TLS configuration*} $e
                set logs [exec tail -n 100 < [srv 0 stdout]]
                assert_match {*Primary and alternate certificates must use different key algorithms*Primary and alternate certificates must use different key algorithms*} $logs
            } finally {
                #cleanup
                r CONFIG SET tls-cert-file $orig_server_crt tls-key-file $orig_server_key tls-alt-cert-file $orig_server_alt_crt tls-alt-key-file $orig_server_alt_key tls-key-file-pass ""
            }
        }

        test {TLS: Dual certificates with passphrases} {
            # backup current certificates
            set orig_server_crt [lindex [r config get tls-cert-file] 1]
            set orig_server_key [lindex [r config get tls-key-file] 1]
            set orig_server_alt_crt [lindex [r config get tls-alt-cert-file] 1]
            set orig_server_alt_key [lindex [r config get tls-alt-key-file] 1]

            set valkey_crt [format "%s/tests/tls/valkey.crt" [pwd]]
            set valkey_key [format "%s/tests/tls/valkey.key" [pwd]]
            set valkey_ec_crt [format "%s/tests/tls/valkey-ec.crt" [pwd]]
            set valkey_ec_key [format "%s/tests/tls/valkey-ec.key" [pwd]]
            set valkey_pw_crt [format "%s/tests/tls/valkey-pw.crt" [pwd]]
            set valkey_pw_key [format "%s/tests/tls/valkey-pw.key" [pwd]]
            set valkey_ec_pw_crt [format "%s/tests/tls/valkey-ec-pw.crt" [pwd]]
            set valkey_ec_pw_key [format "%s/tests/tls/valkey-ec-pw.key" [pwd]]

            try {
                r CONFIG SET tls-cert-file $valkey_ec_pw_crt tls-key-file $valkey_ec_pw_key tls-alt-cert-file $valkey_crt tls-alt-key-file $valkey_key tls-key-file-pass asdf tls-alt-key-file-pass 1234
                set s [valkey_client]
                assert_equal "PONG" [$s PING]
                $s close
                r CONFIG SET tls-cert-file $valkey_ec_pw_crt tls-key-file $valkey_ec_pw_key tls-alt-cert-file $valkey_pw_crt tls-alt-key-file $valkey_pw_key
                r CONFIG SET tls-cert-file $valkey_ec_crt tls-key-file $valkey_ec_key tls-alt-cert-file $valkey_pw_crt tls-alt-key-file $valkey_pw_key
            } finally {
                #cleanup
                r CONFIG SET tls-cert-file $orig_server_crt tls-key-file $orig_server_key tls-alt-cert-file $orig_server_alt_crt tls-alt-key-file $orig_server_alt_key tls-key-file-pass "" tls-alt-key-file-pass ""
            }
        }

        test {TLS: switch between tcp and tls ports} {
            set srv_port [srv 0 port]

            # TLS
            set rd [valkey [srv 0 host] $srv_port 0 1]
            $rd PING

            # TCP
            $rd CONFIG SET tls-port 0
            $rd CONFIG SET port $srv_port
            $rd close

            set rd [valkey [srv 0 host] $srv_port 0 0]
            $rd PING

            # TLS
            $rd CONFIG SET port 0
            $rd CONFIG SET tls-port $srv_port
            $rd close

            set rd [valkey [srv 0 host] $srv_port 0 1]
            $rd PING
            $rd close
        }

        test {TLS: Working with an encrypted keyfile} {
            # Create an encrypted version
            set keyfile [lindex [r config get tls-key-file] 1]
            set keyfile_encrypted "$keyfile.encrypted"
            exec -ignorestderr openssl rsa -in $keyfile -out $keyfile_encrypted -aes256 -passout pass:1234 2>/dev/null

            # Using it without a password fails
            catch {r config set tls-key-file $keyfile_encrypted} e
            assert_match {*Unable to update TLS*} $e

            # Now use a password
            r config set tls-key-file-pass 1234
            r config set tls-key-file $keyfile_encrypted
        }

        test {TLS: Auto-authenticate using tls-auth-clients-user (CN)} {
            # Create a user matching the CN in the client certificate (CN=Client-only)
            r ACL SETUSER {Client-only} on allcommands allkeys

            # Enable the feature to auto-authenticate based on CN
            r CONFIG SET tls-auth-clients-user CN

            # With feature on, client should be auto-authenticated using CN=Client-only
            set s [valkey_client]

            # Now no explicit AUTH is needed
            assert_equal "PONG" [$s PING]

            # Verify that the authenticated user is 'Client-only'
            assert_equal "Client-only" [$s ACL WHOAMI]

            $s close
        }

        test {TLS: Certificate CN with an embedded NUL does not authenticate as the truncated user} {
            r ACL SETUSER {Client-only} on allcommands allkeys
            r CONFIG SET tls-auth-clients-user CN
            r CONFIG RESETSTAT

            # The CN is "Client-only\0attacker". Read as a C string it is "Client-only".
            set s [valkey [srv 0 host] [srv 0 port]]
            ::tls::import [$s channel] -cafile $::tlsdir/ca.crt \
                -certfile $::tlsdir/client-nul-cn.crt -keyfile $::tlsdir/client-nul-cn.key
            assert_equal "default" [$s ACL WHOAMI]
            $s close

            # The rejected identity reaches the ACL log.
            assert_equal 1 [s acl_access_denied_tls_cert]

            r ACL DELUSER {Client-only}
            r CONFIG SET tls-auth-clients-user off
        }

        test {TLS: Auto-authenticate using tls-auth-clients-user (URI)} {
            # Enable the feature to auto-authenticate based on URI
            r CONFIG SET tls-auth-clients-user URI
            
            # Create users matching the URI in the client certificate
            r ACL SETUSER {urn:valkey:user:first} on allcommands
            r ACL SETUSER {urn:valkey:user:second} on allcommands

            # With feature on, client should be auto-authenticated using the URI from SAN
            # Verify that the authenticated user matches the first URI
            set s [valkey_client]
            assert_equal "urn:valkey:user:first" [$s ACL WHOAMI]
            $s close

            # Turn off the first user
            r ACL SETUSER {urn:valkey:user:first} off

            # Verify that the authenticated user matches the second URI
            set s [valkey_client]
            assert_equal "urn:valkey:user:second" [$s ACL WHOAMI]
            $s close

            # Turn off the second user
            r ACL SETUSER {urn:valkey:user:second} off

            # Verify that the authenticated user matches the default
            set s [valkey_client]
            assert_equal "default" [$s ACL WHOAMI]
            $s close

            # Delete all users
            r ACL DELUSER {urn:valkey:user:first} {urn:valkey:user:second}

            # Verify that the authenticated user matches the default
            set s [valkey_client]
            assert_equal "default" [$s ACL WHOAMI]
            $s close

            # Restore
            r CONFIG SET tls-auth-clients-user off
        }

        test {TLS: Verify CN and URI modes are mutually exclusive} {
            # Create both CN and URI users
            r ACL SETUSER {Client-only} on allcommands allkeys
            r ACL SETUSER {urn:valkey:user:first} on allcommands allkeys

            # Set to CN mode
            r CONFIG SET tls-auth-clients-user CN
            set s [valkey_client]
            assert_equal "Client-only" [$s ACL WHOAMI]
            $s close

            # Set to URI mode
            r CONFIG SET tls-auth-clients-user URI
            set s [valkey_client]
            assert_equal "urn:valkey:user:first" [$s ACL WHOAMI]
            $s close

            # Clean up
            r ACL DELUSER {Client-only} {urn:valkey:user:first}
            r CONFIG SET tls-auth-clients-user off
        }

        test {TLS: Auto-reload detects changes} {
            if {$::tls_module} {
                # Auto-reload requires built-in TLS
                skip "Not supported with TLS built as a module"
            }
            # Get current certificate files
            set orig_server_crt [lindex [r config get tls-cert-file] 1]
            set orig_server_key [lindex [r config get tls-key-file] 1]
            set orig_server_alt_crt [lindex [r config get tls-alt-cert-file] 1]
            set orig_server_alt_key [lindex [r config get tls-alt-key-file] 1]
            set valkey_alt_crt [format "%s/tests/tls/valkey-ec.crt" [pwd]]
            set valkey_alt_key [format "%s/tests/tls/valkey-ec.key" [pwd]]
            set orig_server_key_pass [lindex [r config get tls-alt-key-file-pass] 1]

            # Create temporary certificate files (copies of current ones)
            set temp_crt "$orig_server_crt.temp"
            set temp_key "$orig_server_key.temp"
            file copy -force $orig_server_crt $temp_crt
            file copy -force $orig_server_key $temp_key
            set temp_alt_crt "$valkey_alt_crt.temp"
            set temp_alt_key "$valkey_alt_key.temp"
            file copy -force $valkey_alt_crt $temp_alt_crt
            file copy -force $valkey_alt_key $temp_alt_key

            # Ensure cleanup happens even if test fails
            try {
                # Update server to use temporary certificate files
                r CONFIG SET tls-cert-file $temp_crt tls-key-file $temp_key tls-alt-cert-file $temp_alt_crt tls-alt-key-file $temp_alt_key tls-alt-key-file-pass "asdf"

                # Enable auto-reload with 1 second interval for faster testing
                r CONFIG SET tls-auto-reload-interval 1

                # Verify initial connection works
                set s [valkey_client]
                assert_equal "PONG" [$s PING]
                $s close
                set info1 [r info tls]
                if {![regexp {tls_server_cert_serial:([^\r\n]+)} $info1 -> serial1]} {
                    fail "INFO tls missing tls_server_cert_serial"
                }
                if {![regexp {tls_server_alt_cert_serial:([^\r\n]+)} $info1 -> alt_serial1]} {
                    fail "INFO tls missing tls_server_alt_cert_serial"
                }
                assert {$serial1 ne "none"}
                assert {$alt_serial1 ne "none"}

                # Wait for at least one auto-reload cycle to complete
                after 1100

                # Update temporary files with different certificate
                set valkey_crt [format "%s/tests/tls/valkey.crt" [pwd]]
                set valkey_key [format "%s/tests/tls/valkey.key" [pwd]]
                file copy -force $valkey_crt $temp_crt
                file copy -force $valkey_key $temp_key

                # Wait for reload to actually complete by checking server logs
                # Use generous timeout for slow/busy CI systems
                wait_for_log_messages 0 {"*TLS materials reloaded successfully*"} 0 150 100

                # Verify connection still works after reload
                set s [valkey_client]
                assert_equal "PONG" [$s PING]
                $s close
                set info2 [r info tls]
                if {![regexp {tls_server_cert_serial:([^\r\n]+)} $info2 -> serial2]} {
                    fail "INFO tls missing tls_server_cert_serial after reload"
                }
                assert {$serial2 ne "none"}
                assert {$serial1 ne $serial2}

                set valkey_alt_pw_crt [format "%s/tests/tls/valkey-ec-pw.crt" [pwd]]
                set valkey_alt_pw_key [format "%s/tests/tls/valkey-ec-pw.key" [pwd]]
                file copy -force $valkey_alt_pw_crt $temp_alt_crt
                file copy -force $valkey_alt_pw_key $temp_alt_key

                # Wait for another auto-reload cycle to complete
                after 2100

                # Wait for reload to actually complete by checking server logs
                # Use generous timeout for slow/busy CI systems
                wait_for_log_messages 0 {"*TLS materials reloaded successfully*"} 0 150 100

                # Verify connection still works after reload
                set s [valkey_client]
                assert_equal "PONG" [$s PING]
                $s close
                set info3 [r info tls]
                if {![regexp {tls_server_alt_cert_serial:([^\r\n]+)} $info3 -> alt_serial2]} {
                    fail "INFO tls missing tls_server_alt_cert_serial"
                }
                assert {$alt_serial2 ne "none"}
                assert {$alt_serial1 ne $alt_serial2}

                # Wait again to ensure filesystem timestamp will be different
                # for the second modification and next reload cycle can detect it
                after 1100

                # Restore original certificate content to temporary files
                file copy -force $orig_server_crt $temp_crt
                file copy -force $orig_server_key $temp_key
                file copy -force $valkey_alt_crt $temp_alt_crt
                file copy -force $valkey_alt_key $temp_alt_key

                # Wait for second reload to complete
                # Use generous timeout for slow/busy CI systems
                wait_for_log_messages 0 {"*TLS materials reloaded successfully*"} 0 150 100

                # Verify connection still works after restore
                set s [valkey_client]
                assert_equal "PONG" [$s PING]
                $s close
            } finally {
                # Restore original configuration
                r CONFIG SET tls-cert-file $orig_server_crt tls-key-file $orig_server_key tls-alt-cert-file $orig_server_alt_crt tls-alt-key-file $orig_server_alt_key tls-alt-key-file-pass $orig_server_key_pass

                # Disable auto-reload
                r CONFIG SET tls-auto-reload-interval 0

                # Clean up temporary files
                file delete -force $temp_crt $temp_key $temp_alt_crt $temp_alt_key
            }
        }

        test {TLS: Auto-reload picks up a certificate appended to the CA bundle} {
            if {$::tls_module} {
                # Auto-reload requires built-in TLS
                skip "Not supported with TLS built as a module"
            }
            set orig_ca [lindex [r config get tls-ca-cert-file] 1]
            set temp_ca "$orig_ca.temp"
            file copy -force $orig_ca $temp_ca

            try {
                r CONFIG SET tls-ca-cert-file $temp_ca
                r CONFIG SET tls-auto-reload-interval 1
                after 1100

                # Keep the first certificate and append another one, as a CA bundle
                # gets a new root ahead of a rotation.
                set loglines [count_log_lines 0]
                set fd [open $temp_ca a]
                puts -nonewline $fd [exec cat [format "%s/tests/tls/client.crt" [pwd]]]
                close $fd

                wait_for_log_messages 0 {"*TLS materials reloaded successfully*"} $loglines 150 100
            } finally {
                r CONFIG SET tls-ca-cert-file $orig_ca tls-auto-reload-interval 0
                file delete -force $temp_ca
            }
        }

        test {TLS: Auto-reload skips unchanged materials} {
            if {$::tls_module} {
                # Auto-reload requires built-in TLS
                skip "Not supported with TLS built as a module"
            }
            # Save original loglevel
            set orig_loglevel [lindex [r config get loglevel] 1]

            try {
                # Enable auto-reload with 1 second interval
                r CONFIG SET loglevel debug
                r CONFIG SET tls-auto-reload-interval 1

                # Wait for at least one cron cycle to ensure reload check happens
                after 1100

                # Wait for at least one reload check cycle
                # Use generous timeout for slow/busy CI systems
                wait_for_log_messages 0 {"*materials unchanged*"} 0 150 100
            } finally {
                # Disable auto-reload and restore loglevel
                r CONFIG SET tls-auto-reload-interval 0 loglevel $orig_loglevel
            }
        }

        test {TLS: Auto-reload interval validation} {
            if {$::tls_module} {
                # Auto-reload requires built-in TLS
                skip "Not supported with TLS built as a module"
            }
            try {
                # Valid intervals
                r CONFIG SET tls-auto-reload-interval 0
                r CONFIG SET tls-auto-reload-interval 5
                r CONFIG SET tls-auto-reload-interval 3600

                # Invalid intervals should fail
                catch {r CONFIG SET tls-auto-reload-interval -1} e
                assert_match {*ERR CONFIG SET failed*} $e
            } finally {
                # Reset to disabled
                r CONFIG SET tls-auto-reload-interval 0
            }
        }

        test {TLS: Auto-reload with CA cert directory} {
            if {$::tls_module} {
                # Auto-reload requires built-in TLS
                skip "Not supported with TLS built as a module"
            }
            # Get current CA cert directory
            set ca_cert_dir [lindex [r config get tls-ca-cert-dir] 1]

            if {$ca_cert_dir ne ""} {
                # Touch a file in the directory to trigger change detection
                set test_file "$ca_cert_dir/test_marker"
                set fd [open $test_file w]
                puts $fd "test"
                close $fd

                # Ensure cleanup happens even if test fails
                try {
                    # Enable auto-reload with 1 second interval
                    r CONFIG SET tls-auto-reload-interval 1

                    # Wait for reload to actually complete by checking server logs
                    wait_for_log_messages 0 {"*TLS materials reloaded successfully*"} 0 50 100

                    # Verify connection still works after reload
                    set s [valkey_client]
                    assert_equal "PONG" [$s PING]
                    $s close
                } finally {
                    # Disable auto-reload
                    r CONFIG SET tls-auto-reload-interval 0

                    # Clean up test file
                    file delete -force $test_file
                }
            }
        }

        proc test_tls_cert_rejection {cert_type cert_path expected_error {validation leaf}} {
            set tlsdir [file normalize ./tests/tls]
            set server_path $::VALKEY_SERVER_BIN
            set server_cert $tlsdir/server.crt
            set server_key $tlsdir/server.key
            set client_cert $tlsdir/client.crt
            set client_key $tlsdir/client.key
            set ca_cert_file $tlsdir/ca.crt
            set ca_cert_dir  ""

            switch -- $cert_type {
                server { set server_cert $cert_path }
                client { set client_cert $cert_path }
                "ca-file" { set ca_cert_file $cert_path }
                "ca-dir"  { set ca_cert_dir $cert_path; set ca_cert_file "" }
            }

            set cmd [list $server_path --port 0 --tls-port 16379 \
                --tls-cert-file $server_cert --tls-key-file $server_key \
                --tls-client-cert-file $client_cert --tls-client-key-file $client_key \
                --tls-cert-validation $validation]

            if {$ca_cert_file ne ""} { lappend cmd --tls-ca-cert-file $ca_cert_file }
            if {$ca_cert_dir ne ""}  { lappend cmd --tls-ca-cert-dir  $ca_cert_dir }

            if {$::tls_module} {
                lappend cmd --loadmodule $::VALKEY_TLS_MODULE
            }

            catch {exec {*}$cmd 2>@1} err
            assert_match $expected_error $err
        }

        test {TLS: Fail-fast on invalid certificates at startup} {
            set tlsdir [file normalize ./tests/tls]

            # Expired server certificate
            test_tls_cert_rejection server $tlsdir/server-expired.crt {*Server TLS certificate is invalid*}

            # Not-yet-valid server certificate
            test_tls_cert_rejection server $tlsdir/server-notyet.crt {*Server TLS certificate is invalid*}

            # Expired client certificate
            test_tls_cert_rejection client $tlsdir/client-expired.crt {*Client TLS certificate is invalid*}

            # Not-yet-valid client certificate
            test_tls_cert_rejection client $tlsdir/client-notyet.crt {*Client TLS certificate is invalid*}

            # The checks below apply to the trust store and need tls-cert-validation all

            # Expired CA certificate file
            test_tls_cert_rejection ca-file $tlsdir/ca-expired.crt {*One or more loaded CA certificates are invalid*} all

            # Not-yet-valid CA certificate file
            test_tls_cert_rejection ca-file $tlsdir/ca-notyet.crt {*One or more loaded CA certificates are invalid*} all

            # Expired CA certificate directory
            test_tls_cert_rejection ca-dir $tlsdir/ca-expired {*CA certificate*is invalid*} all

            # Not-yet-valid CA certificate directory
            test_tls_cert_rejection ca-dir $tlsdir/ca-notyet {*CA certificate*is invalid*} all

            # Empty CA certificate directory
            test_tls_cert_rejection ca-dir $tlsdir/ca-empty {*No CA certificates loaded from directory*} all
        }

        proc test_tls_cert_rejection_runtime {r cert_type cert_path} {
            switch -- $cert_type {
                server {
                    catch {$r CONFIG SET tls-cert-file $cert_path} err
                }
                client {
                    catch {$r CONFIG SET tls-client-cert-file $cert_path} err
                }
                "ca-file" {
                    catch {$r CONFIG SET tls-ca-cert-file $cert_path} err
                }
                "ca-dir" {
                    catch {$r CONFIG SET tls-ca-cert-dir $cert_path} err
                }
            }
            assert_match {*Unable to update TLS*} $err
        }

        test {TLS: Fail-fast on invalid certificates at runtime} {
            set tlsdir [file normalize ./tests/tls]

            # Expired server certificate
            test_tls_cert_rejection_runtime r server $tlsdir/server-expired.crt

            # Not-yet-valid server certificate
            test_tls_cert_rejection_runtime r server $tlsdir/server-notyet.crt

            # Expired client certificate
            test_tls_cert_rejection_runtime r client $tlsdir/client-expired.crt

            # Not-yet-valid client certificate
            test_tls_cert_rejection_runtime r client $tlsdir/client-notyet.crt

            # The checks below apply to the trust store and need tls-cert-validation all
            test_config_set r tls-cert-validation all

            # Expired CA certificate file
            test_tls_cert_rejection_runtime r ca-file $tlsdir/ca-expired.crt

            # Not-yet-valid CA certificate file
            test_tls_cert_rejection_runtime r ca-file $tlsdir/ca-notyet.crt

            # Expired CA certificate directory
            test_tls_cert_rejection_runtime r ca-dir $tlsdir/ca-expired

            # Not-yet-valid CA certificate directory
            test_tls_cert_rejection_runtime r ca-dir $tlsdir/ca-notyet

            # Empty CA certificate directory
            test_tls_cert_rejection_runtime r ca-dir $tlsdir/ca-empty
        }

        proc test_tls_cert_accepted_runtime {r config_name cert_path} {
            set orig [lindex [$r CONFIG GET $config_name] 1]
            # test_config_set restores the original even if an assertion fails.
            test_config_set $r $config_name $cert_path
            assert_equal OK [$r CONFIG SET $config_name $orig]
        }

        test {TLS: tls-cert-validation leaf accepts invalid CA certificates} {
            set tlsdir [file normalize ./tests/tls]
            assert_equal leaf [lindex [r CONFIG GET tls-cert-validation] 1]

            test_tls_cert_accepted_runtime r tls-ca-cert-file $tlsdir/ca-expired.crt
            test_tls_cert_accepted_runtime r tls-ca-cert-file $tlsdir/ca-notyet.crt
            test_tls_cert_accepted_runtime r tls-ca-cert-dir $tlsdir/ca-expired
            test_tls_cert_accepted_runtime r tls-ca-cert-dir $tlsdir/ca-notyet
            test_tls_cert_accepted_runtime r tls-ca-cert-dir $tlsdir/ca-empty
        }

        test {TLS: tls-cert-validation off accepts invalid certificates} {
            set tlsdir [file normalize ./tests/tls]
            test_config_set r tls-cert-validation off
            test_tls_cert_accepted_runtime r tls-cert-file $tlsdir/server-expired.crt
            test_tls_cert_accepted_runtime r tls-cert-file $tlsdir/server-notyet.crt
            test_tls_cert_accepted_runtime r tls-client-cert-file $tlsdir/client-expired.crt
            test_tls_cert_accepted_runtime r tls-client-cert-file $tlsdir/client-notyet.crt
            test_tls_cert_accepted_runtime r tls-ca-cert-file $tlsdir/ca-expired.crt
        }

        # Open a new TLS connection with the default test client certificate and PING.
        # Returns PONG, or the error if the handshake or the command fails.
        proc tls_new_conn_ping {} {
            set s [valkey [srv 0 host] [srv 0 port] 0 1]
            catch {$s PING} e
            catch {$s close}
            return $e
        }

        proc tls_server_cert_serial {} {
            if {![regexp {tls_server_cert_serial:([^\r\n]+)} [r INFO tls] -> serial]} {
                fail "INFO tls missing tls_server_cert_serial"
            }
            return $serial
        }

        # Write a CA bundle that holds the valid test CA followed by an expired CA, as
        # left behind by a CA rotation (#5506), and return its absolute path.
        proc tls_ca_bundle_with_expired {} {
            set tlsdir [file normalize ./tests/tls]
            set bundle [file normalize [tmpfile ca-with-expired.crt]]
            set fd [open $bundle w]
            puts -nonewline $fd [exec cat $tlsdir/ca.crt $tlsdir/ca-expired.crt]
            close $fd
            test_defer [list file delete -force $bundle]
            return $bundle
        }

        test {TLS: Failed tls-cert-validation change keeps the current TLS context} {
            set orig [lindex [r CONFIG GET tls-ca-cert-file] 1]

            # Accepted under leaf, and client certificates still verify against the
            # valid CA in the bundle.
            test_config_set r tls-ca-cert-file [tls_ca_bundle_with_expired]
            assert_equal PONG [tls_new_conn_ping]
            set serial [tls_server_cert_serial]

            catch {r CONFIG SET tls-cert-validation all} err
            assert_match {*Unable to update TLS*} $err
            assert_equal leaf [lindex [r CONFIG GET tls-cert-validation] 1]

            # The previous TLS context is still in use: new handshakes succeed and
            # INFO still reports the same certificate.
            assert_equal PONG [tls_new_conn_ping]
            assert_equal $serial [tls_server_cert_serial]

            # With only the valid CA loaded, switching to all succeeds.
            r CONFIG SET tls-ca-cert-file $orig
            test_config_set r tls-cert-validation all
            assert_equal PONG [tls_new_conn_ping]
        }

        test {TLS: Failed certificate change under leaf keeps the current TLS context} {
            set tlsdir [file normalize ./tests/tls]
            catch {r CONFIG SET tls-cert-file $tlsdir/server-expired.crt} err
            assert_match {*Unable to update TLS*} $err
            assert_equal $tlsdir/server.crt [lindex [r CONFIG GET tls-cert-file] 1]
            assert_equal PONG [tls_new_conn_ping]
        }

        test {TLS: tls-cert-validation off keeps handshake certificate verification} {
            set tlsdir [file normalize ./tests/tls]
            test_config_set r tls-cert-validation off

            # Loading an expired client certificate is allowed under off, but the
            # server still rejects it during the handshake.
            set s [valkey [srv 0 host] [srv 0 port]]
            ::tls::import [$s channel] -cafile $tlsdir/ca.crt \
                -certfile $tlsdir/client-expired.crt -keyfile $tlsdir/client.key
            catch {$s PING} e
            catch {$s close}
            assert_no_match {PONG} $e

            # A trust store that holds only an unrelated, expired CA is allowed under
            # off, but client certificates no longer verify against it.
            set orig [lindex [r CONFIG GET tls-ca-cert-file] 1]
            test_config_set r tls-ca-cert-file $tlsdir/ca-expired.crt
            assert_no_match {PONG} [tls_new_conn_ping]
            r CONFIG SET tls-ca-cert-file $orig
            assert_equal PONG [tls_new_conn_ping]
        }

        test {TLS: Hashed CA directory works in every tls-cert-validation mode} {
            set tlsdir [file normalize ./tests/tls]
            set ca_dir $tlsdir/ca-dir
            if {![file isdirectory $ca_dir]} {
                fail "missing $ca_dir; run utils/gen-test-certs.sh"
            }
            foreach mode {off leaf all} {
                # The directory is the only trust store, so client certificates must
                # verify through it. OpenSSL finds the CA by its hash link in every mode.
                start_server [list overrides [list tls-ca-cert-dir $ca_dir tls-cert-validation $mode] \
                                   omit [list tls-ca-cert-file]] {
                    assert_equal $mode [lindex [r CONFIG GET tls-cert-validation] 1]
                    assert_equal PONG [tls_new_conn_ping]

                    # Switching to an empty directory removes the trust anchor. It is
                    # rejected under all, and under off and leaf client certificates no
                    # longer verify, which shows the directory is really being used.
                    if {$mode eq "all"} {
                        catch {r CONFIG SET tls-ca-cert-dir $tlsdir/ca-empty} err
                        assert_match {*Unable to update TLS*} $err
                        assert_equal PONG [tls_new_conn_ping]
                    } else {
                        r CONFIG SET tls-ca-cert-dir $tlsdir/ca-empty
                        assert_no_match {PONG} [tls_new_conn_ping]
                        r CONFIG SET tls-ca-cert-dir $ca_dir
                        assert_equal PONG [tls_new_conn_ping]
                    }
                }
            }
        }

        test {TLS: Startup with an expired CA in the CA bundle (#5506)} {
            set bundle [tls_ca_bundle_with_expired]

            # Without the CA check (the default, off and leaf) the server starts, and
            # client certificates verify against the valid CA in the bundle.
            foreach mode {default off leaf} {
                set overrides [list tls-ca-cert-file $bundle]
                if {$mode ne "default"} { lappend overrides tls-cert-validation $mode }
                start_server [list overrides $overrides] {
                    set expected [expr {$mode eq "default" ? "leaf" : $mode}]
                    assert_equal $expected [lindex [r CONFIG GET tls-cert-validation] 1]
                    assert_equal PONG [tls_new_conn_ping]
                }
            }

            # With all, the expired CA prevents startup.
            test_tls_cert_rejection ca-file $bundle {*One or more loaded CA certificates are invalid*} all
        }

        test {TLS: tls-cert-validation all does not trust non-hashed CA directory files} {
            set tlsdir [file normalize ./tests/tls]

            # The directory holds the valid CA under a plain name, without the subject
            # hash link that OpenSSL uses to find it during the handshake.
            set plain_dir [file normalize [tmpfile ca-plain-dir]]
            file mkdir $plain_dir
            test_defer [list file delete -force $plain_dir]
            file copy -force $tlsdir/ca.crt $plain_dir/ca.pem

            # In every mode the directory is accepted at load time, and client
            # certificates don't verify through it: validation never changes which
            # CAs are trusted.
            foreach mode {off leaf all} {
                test_config_set r tls-cert-validation $mode
                test_config_set r tls-ca-cert-dir $plain_dir
                test_config_set r tls-ca-cert-file ""
                assert_no_match {PONG} [tls_new_conn_ping]
                r CONFIG SET tls-ca-cert-file $tlsdir/ca.crt
                r CONFIG SET tls-ca-cert-dir ""
                assert_equal PONG [tls_new_conn_ping]
            }
        }

        # Subject of the certificate the server presents in a new handshake, or the
        # error if the handshake fails, for example because it is expired.
        proc tls_served_cert_subject {} {
            set s [valkey [srv 0 host] [srv 0 port] 0 1]
            if {[catch {$s PING} e]} {
                catch {$s close}
                return "handshake failed: $e"
            }
            set subject [dict get [::tls::status [$s channel]] subject]
            $s close
            return $subject
        }

        test {TLS: Synchronous configuration discards a pending background reload} {
            if {$::tls_module} {
                # Auto-reload requires built-in TLS
                skip "Not supported with TLS built as a module"
            }
            set tlsdir [file normalize ./tests/tls]
            set cert [file normalize [tmpfile reload-server.crt]]
            file copy -force $tlsdir/server.crt $cert
            test_defer [list file delete -force $cert]

            test_config_set r tls-cert-validation off
            test_config_set r tls-cert-file $cert
            set valid_serial [tls_server_cert_serial]

            # Let a background reload prepare the expired certificate. The cron
            # applies it on its next run, up to a second later.
            set loglines [count_log_lines 0]
            test_config_set r tls-auto-reload-interval 1
            file copy -force $tlsdir/server-expired.crt $cert
            # The reload can start up to about 2 s after the interval is set. Keep the
            # 20 ms poll so the CONFIG SET below lands before the next cron run.
            wait_for_log_messages 0 {"*TLS materials changed, reloading in background*"} $loglines 250 20

            # A synchronous configuration in that window must win over the pending
            # reload, which was built from the previous settings.
            r CONFIG SET tls-cert-file $tlsdir/server.crt
            set served [tls_served_cert_subject]
            assert_no_match {*expired*} $served

            # INFO reports the configured files, so check the certificate the server
            # presents in new handshakes. Poll across two cron reload runs: there is
            # no event for a discarded reload.
            for {set i 0} {$i < 25} {incr i} {
                assert_equal $served [tls_served_cert_subject]
                after 100
            }
            assert_equal $valid_serial [tls_server_cert_serial]
        }

        test {TLS: Enabling the TLS port applies settings changed while TLS was disabled} {
            set tlsdir [file normalize ./tests/tls]
            start_server {} {
                set host [srv 0 host]
                set tls_port [srv 0 port]
                set plain_port [srv 0 pport]
                if {$plain_port == 0} {
                    fail "Plaintext port not available for TLS test harness"
                }
                set plain_client [valkey $host $plain_port 0 0]

                $plain_client CONFIG SET tls-replication no
                $plain_client CONFIG SET tls-cluster no
                $plain_client CONFIG SET tls-port 0

                # With TLS disabled these are accepted without building a TLS context.
                $plain_client CONFIG SET tls-cert-validation off
                $plain_client CONFIG SET tls-cert-file $tlsdir/server-expired.crt
                $plain_client CONFIG SET tls-cert-validation leaf

                # Enabling the port builds the context under leaf, which rejects the
                # expired certificate instead of serving a context built earlier.
                catch {$plain_client CONFIG SET tls-port $tls_port} err
                assert_match {*Unable to update TLS*} $err

                $plain_client CONFIG SET tls-cert-file $tlsdir/server.crt
                assert_equal OK [$plain_client CONFIG SET tls-port $tls_port]
                set tls_client [valkey $host $tls_port 0 1]
                assert_equal PONG [$tls_client PING]
                $tls_client close
                $plain_client close
            }
        }

        test {TLS: Rollback of a failed tls-port change reuses the current TLS context} {
            set tlsdir [file normalize ./tests/tls]
            set busy_port [srv 0 port]
            start_server {} {
                set host [srv 0 host]
                set tls_port [srv 0 port]
                set plain_port [srv 0 pport]
                if {$plain_port == 0} {
                    fail "Plaintext port not available for TLS test harness"
                }
                set plain_client [valkey $host $plain_port 0 0]

                # Load a valid certificate, then let it expire on disk without a reload.
                set cert [file normalize [tmpfile rollback-server.crt]]
                file copy -force $tlsdir/server.crt $cert
                $plain_client CONFIG SET tls-cert-file $cert
                file copy -force $tlsdir/server-expired.crt $cert

                # Moving to a port in use fails. The rollback must reopen the original
                # port with the loaded context instead of rebuilding from disk, which
                # leaf would reject.
                catch {$plain_client CONFIG SET tls-port $busy_port} err
                assert_match {*Unable to listen*} $err
                assert_equal $tls_port [lindex [$plain_client CONFIG GET tls-port] 1]
                set tls_client [valkey $host $tls_port 0 1]
                assert_equal PONG [$tls_client PING]
                $tls_client close
                $plain_client close
                file delete -force $cert
            }
        }

        test {TLS: CA directory is used alongside a CA file} {
            set tlsdir [file normalize ./tests/tls]
            set ca_dir $tlsdir/ca-dir
            if {![file isdirectory $ca_dir]} {
                fail "missing $ca_dir; run utils/gen-test-certs.sh"
            }

            # The CA file holds only an unrelated CA, so client certificates can only
            # verify through the hashed directory.
            foreach mode {off leaf} {
                start_server [list overrides [list tls-ca-cert-file $tlsdir/ca-expired.crt \
                                                   tls-ca-cert-dir $ca_dir \
                                                   tls-cert-validation $mode]] {
                    assert_equal PONG [tls_new_conn_ping]

                    # Without the directory, the CA file alone does not trust the client.
                    r CONFIG SET tls-ca-cert-dir ""
                    assert_no_match {PONG} [tls_new_conn_ping]
                }
            }

            # With all, every certificate in the directory is checked next to the CA
            # file, and the directory still works as a trust source.
            start_server [list overrides [list tls-ca-cert-file $tlsdir/ca.crt \
                                               tls-ca-cert-dir $ca_dir \
                                               tls-cert-validation all]] {
                assert_equal PONG [tls_new_conn_ping]
            }
        }
    }
}

start_server {} {
    test {INFO tls reports empty values when TLS disabled} {
        if {$::tls} {
            skip "TLS enabled"
        }
        set info [r info tls]
        foreach field {tls_server_cert_serial tls_client_cert_serial tls_ca_cert_serial} {
            set pattern [format {%s:([^\r\n]+)} $field]
            if {![regexp $pattern $info -> value]} {
                fail "INFO tls missing $field"
            }
            assert_equal "none" $value
        }
        foreach field {tls_server_cert_expires_in_seconds tls_client_cert_expires_in_seconds tls_ca_cert_expires_in_seconds} {
            set pattern [format {%s:(-?[0-9]+)} $field]
            if {![regexp $pattern $info -> value]} {
                fail "INFO tls missing $field"
            }
            assert_equal 0 $value
        }
    }
}

start_server {tags {"tls"}} {
    if {$::tls} {
        test {TLS: INFO tls reports decreasing expiration countdown} {
            set info1 [r info tls]
            if {![regexp {tls_server_cert_serial:([^\r\n]+)} $info1 -> server_serial]} {
                fail "INFO tls missing tls_server_cert_serial"
            }
            assert {$server_serial ne "none"}
            set client_serial [getInfoProperty $info1 tls_client_cert_serial]
            assert_not_equal $client_serial {}
            assert {$client_serial ne "none"}
            if {![regexp {tls_ca_cert_serial:([^\r\n]+)} $info1 -> ca_serial]} {
                fail "INFO tls missing tls_ca_cert_serial"
            }
            assert {$ca_serial ne "none"}
            if {![regexp {tls_server_cert_expires_in_seconds:(-?[0-9]+)} $info1 -> expire1]} {
                fail "INFO tls missing tls_server_cert_expires_in_seconds"
            }
            assert_morethan $expire1 0
            foreach field {tls_client_cert_expires_in_seconds tls_ca_cert_expires_in_seconds} {
                set pattern [format {%s:(-?[0-9]+)} $field]
                if {![regexp $pattern $info1 -> exp_value]} {
                    fail "INFO tls missing $field"
                }
                assert_morethan $exp_value 0
            }

            set expire2 -1
            wait_for_condition 10 500 {
                [regexp {tls_server_cert_expires_in_seconds:(-?[0-9]+)} [r info tls] -> expire2] &&
                $expire2 < $expire1
            } else {
                fail "INFO tls expiration countdown did not decrease"
            }

            assert_morethan $expire1 $expire2
            set delta [expr {$expire1 - $expire2}]
            assert_morethan_equal $delta 1
        }

        test {TLS: INFO tls uses earliest CA expiry in bundle} {
            set ca_cert [format "%s/tests/tls/ca.crt" [pwd]]
            set server_cert [format "%s/tests/tls/server.crt" [pwd]]
            set ca_bundle [format "%s/tests/tls/ca-multi.crt" [pwd]]
            if {![file exists $ca_bundle]} {
                fail "missing $ca_bundle; run utils/gen-test-certs.sh"
            }
            start_server [list overrides [list tls-ca-cert-file $ca_bundle]] {
                set info [r info tls]
                if {![regexp {tls_server_cert_expires_in_seconds:(-?[0-9]+)} $info -> server_exp]} {
                    fail "INFO tls missing tls_server_cert_expires_in_seconds"
                }
                if {![regexp {tls_ca_cert_expires_in_seconds:(-?[0-9]+)} $info -> ca_exp]} {
                    fail "INFO tls missing tls_ca_cert_expires_in_seconds"
                }
                if {![regexp {tls_ca_cert_serial:([^\r\n]+)} $info -> ca_serial]} {
                    fail "INFO tls missing tls_ca_cert_serial"
                }
                assert_morethan $server_exp 0
                assert_morethan $ca_exp 0
                assert {$ca_serial ne "none"}
                assert_morethan_equal $server_exp $ca_exp
            }
        }

        test {TLS: INFO tls reports CA cert info from directory} {
            set ca_dir [format "%s/tests/tls/ca-dir" [pwd]]
            if {![file isdirectory $ca_dir]} {
                fail "missing $ca_dir; run utils/gen-test-certs.sh"
            }
            start_server [list overrides [list tls-ca-cert-dir $ca_dir]] {
                set info [r info tls]
                if {![regexp {tls_ca_cert_serial:([^\r\n]+)} $info -> ca_serial]} {
                    fail "INFO tls missing tls_ca_cert_serial"
                }
                assert {$ca_serial ne "none"}
                if {![regexp {tls_ca_cert_expires_in_seconds:(-?[0-9]+)} $info -> ca_exp]} {
                    fail "INFO tls missing tls_ca_cert_expires_in_seconds"
                }
                assert_morethan $ca_exp 0
            }
        }

        test {TLS: INFO tls reports CA cert info from directory only} {
            set ca_dir [format "%s/tests/tls/ca-dir" [pwd]]
            if {![file isdirectory $ca_dir]} {
                fail "missing $ca_dir; run utils/gen-test-certs.sh"
            }
            start_server [list overrides [list tls-ca-cert-dir $ca_dir] \
                               omit [list tls-ca-cert-file]] {
                set info [r info tls]
                if {![regexp {tls_ca_cert_serial:([^\r\n]+)} $info -> ca_serial]} {
                    fail "INFO tls missing tls_ca_cert_serial"
                }
                assert {$ca_serial ne "none"}
                if {![regexp {tls_ca_cert_expires_in_seconds:(-?[0-9]+)} $info -> ca_exp]} {
                    fail "INFO tls missing tls_ca_cert_expires_in_seconds"
                }
                assert_morethan $ca_exp 0
            }
        }

        test {TLS: INFO tls shows none for missing client cert} {
            start_server [list overrides [list tls-auth-clients no] \
                               omit [list tls-client-cert-file tls-client-key-file]] {
                set info [r info tls]
                set client_serial [getInfoProperty $info tls_client_cert_serial]
                assert_not_equal $client_serial {}
                assert_equal "none" $client_serial
                if {![regexp {tls_client_cert_expires_in_seconds:(-?[0-9]+)} $info -> client_exp]} {
                    fail "INFO tls missing tls_client_cert_expires_in_seconds"
                }
                assert_equal 0 $client_exp
            }
        }

        test {TLS: INFO tls clears expiration countdown when TLS disabled} {
            set host [srv 0 host]
            set tls_port [srv 0 port]
            set plain_port [srv 0 pport]

            if {$plain_port == 0} {
                fail "Plaintext port not available for TLS test harness"
            }

            set plain_client [valkey $host $plain_port 0 0]

            # Ensure the plaintext listener is active in case a prior test disabled it.
            $plain_client CONFIG SET port $plain_port

            $plain_client CONFIG SET tls-port $tls_port
            $plain_client CONFIG SET tls-replication yes
            $plain_client CONFIG SET tls-cluster yes
            if {$::tls_module} {
                # Force TLS module to refresh cert info after re-enable.
                set cert [lindex [$plain_client config get tls-cert-file] 1]
                set key [lindex [$plain_client config get tls-key-file] 1]
                set cafile [lindex [$plain_client config get tls-ca-cert-file] 1]
                $plain_client config set tls-cert-file $cert
                $plain_client config set tls-key-file $key
                $plain_client config set tls-ca-cert-file $cafile
            }

            wait_for_condition 50 100 {
                [catch {set tls_client [valkey $host $tls_port 0 1]} err] == 0
            } else {
                fail "Timed out waiting for TLS listener to restart ($err)"
            }

            set info_enabled [$tls_client info tls]
            if {![regexp {tls_server_cert_expires_in_seconds:(-?[0-9]+)} $info_enabled -> expire_enabled]} {
                fail "INFO tls missing tls_server_cert_expires_in_seconds (enabled)"
            }
            assert_morethan $expire_enabled 0

            $tls_client close

            $plain_client CONFIG SET tls-replication no
            $plain_client CONFIG SET tls-cluster no
            $plain_client CONFIG SET tls-port 0

            wait_for_condition 50 100 {
                [regexp {tls_server_cert_serial:none} [$plain_client info tls]] &&
                [regexp {tls_client_cert_serial:none} [$plain_client info tls]] &&
                [regexp {tls_ca_cert_serial:none} [$plain_client info tls]] &&
                [regexp {tls_server_cert_expires_in_seconds:0} [$plain_client info tls]] &&
                [regexp {tls_client_cert_expires_in_seconds:0} [$plain_client info tls]] &&
                [regexp {tls_ca_cert_expires_in_seconds:0} [$plain_client info tls]]
            } else {
                fail "Timed out waiting for TLS to disable"
            }

            set info_disabled [$plain_client info tls]
            foreach field {tls_server_cert_serial tls_client_cert_serial tls_ca_cert_serial} {
                set pattern [format {%s:([^\r\n]+)} $field]
                if {![regexp $pattern $info_disabled -> serial_value]} {
                    fail "INFO tls missing $field (disabled)"
                }
                assert_equal "none" $serial_value
            }
            if {![regexp {tls_server_cert_expires_in_seconds:(-?[0-9]+)} $info_disabled -> expire_disabled]} {
                fail "INFO tls missing tls_server_cert_expires_in_seconds (disabled)"
            }
            assert_equal 0 $expire_disabled
            foreach field {tls_client_cert_expires_in_seconds tls_ca_cert_expires_in_seconds} {
                set pattern [format {%s:(-?[0-9]+)} $field]
                if {![regexp $pattern $info_disabled -> exp_value]} {
                    fail "INFO tls missing $field (disabled)"
                }
                assert_equal 0 $exp_value
            }

            $plain_client close
        }

        test {TLS: INFO tls shows expiration countdown when TLS re-enabled} {
            set host [srv 0 host]
            set tls_port [srv 0 port]
            set plain_port [srv 0 pport]

            if {$plain_port == 0} {
                fail "Plaintext port not available for TLS test harness"
            }

            set plain_client [valkey $host $plain_port 0 0]

            # Ensure the plaintext listener is active in case a prior test disabled it.
            $plain_client CONFIG SET port $plain_port

            $plain_client CONFIG SET tls-replication no
            $plain_client CONFIG SET tls-cluster no
            $plain_client CONFIG SET tls-port 0

            wait_for_condition 50 100 {
                [regexp {tls_server_cert_serial:none} [$plain_client info tls]] &&
                [regexp {tls_client_cert_serial:none} [$plain_client info tls]] &&
                [regexp {tls_ca_cert_serial:none} [$plain_client info tls]] &&
                [regexp {tls_server_cert_expires_in_seconds:0} [$plain_client info tls]] &&
                [regexp {tls_client_cert_expires_in_seconds:0} [$plain_client info tls]] &&
                [regexp {tls_ca_cert_expires_in_seconds:0} [$plain_client info tls]]
            } else {
                fail "Timed out waiting for TLS to disable"
            }

            $plain_client CONFIG SET tls-port $tls_port
            $plain_client CONFIG SET tls-replication yes
            $plain_client CONFIG SET tls-cluster yes
            if {$::tls_module} {
                # Force TLS module to refresh cert info after re-enable.
                set cert [lindex [$plain_client config get tls-cert-file] 1]
                set key [lindex [$plain_client config get tls-key-file] 1]
                set cafile [lindex [$plain_client config get tls-ca-cert-file] 1]
                $plain_client config set tls-cert-file $cert
                $plain_client config set tls-key-file $key
                $plain_client config set tls-ca-cert-file $cafile
            }

            wait_for_condition 50 100 {
                [catch {set tls_client [valkey $host $tls_port 0 1]} err] == 0
            } else {
                fail "Timed out waiting for TLS listener to restart ($err)"
            }

            set info_reenabled [$tls_client info tls]
            foreach field {tls_server_cert_serial tls_client_cert_serial tls_ca_cert_serial} {
                set pattern [format {%s:([^\r\n]+)} $field]
                if {![regexp $pattern $info_reenabled -> serial_enabled]} {
                    fail "INFO tls missing $field after re-enable"
                }
                assert {$serial_enabled ne "none"}
            }
            if {![regexp {tls_server_cert_expires_in_seconds:(-?[0-9]+)} $info_reenabled -> expire_reenabled]} {
                fail "INFO tls missing tls_server_cert_expires_in_seconds (re-enabled)"
            }
            assert_morethan $expire_reenabled 0
            foreach field {tls_client_cert_expires_in_seconds tls_ca_cert_expires_in_seconds} {
                set pattern [format {%s:(-?[0-9]+)} $field]
                if {![regexp $pattern $info_reenabled -> exp_value]} {
                    fail "INFO tls missing $field (re-enabled)"
                }
                assert_morethan $exp_value 0
            }

            $tls_client close
            $plain_client close
        }

        test {TLS: connTLSWritev stack overflow crash reproduction} {
            # Regression test for a bug where a previously failed OpenSSL write for a
            # small server response would trigger a stack overflow if immediately
            # followed by any large server response.
            # Prepare data on server
            # We use a control client (TCP) to avoid TLS write errors on control connection
            set plain_port [srv 0 pport]
            set control_client [valkey [srv 0 host] $plain_port]
            
            $control_client SELECT 0
            $control_client SET large_key [string repeat "A" 10485760] ;# 10MB
            $control_client SET small_key [string repeat "B" 10240]    ;# 10KB
            
            # Connect raw TLS client
            set fd [::valkey::valkey_connect [srv 0 host] [srv 0 port] 1]
            fconfigure $fd -translation binary -blocking 1
            
            # 1. Enable forced TLS write errors globally
            assert_equal OK [$control_client DEBUG FORCE-TLS-WRITE-ERROR 1]
            
            # 2. Send Batch 1 on TLS client: 2x GET small_key
            # They will be combined by server and fail to write, setting last_failed to ~20KB
            set payload1 ""
            append payload1 "*2\r\n\$3\r\nGET\r\n\$9\r\nsmall_key\r\n"
            append payload1 "*2\r\n\$3\r\nGET\r\n\$9\r\nsmall_key\r\n"
            puts -nonewline $fd $payload1
            flush $fd
            
            # Get local port of raw client
            set client_port [lindex [fconfigure $fd -sockname] 2]
            
            # Wait until the server has accumulated the replies for Batch 1
            # and is stuck (omem > 0).
            wait_for_condition 50 100 {
                [check_client_stuck $control_client $client_port]
            } else {
                fail "Timeout waiting for client replies to stack up"
            }
            
            # 3. Send Batch 2 on TLS client: GET large_key
            # This is appended to the reply list
            set payload2 ""
            append payload2 "*2\r\n\$3\r\nGET\r\n\$9\r\nlarge_key\r\n"
            puts -nonewline $fd $payload2
            flush $fd
            
            # Wait until the server has processed Batch 2 and queued the large reply.
            # Total expected omem is at least 10MB.
            wait_for_condition 50 100 {
                [check_client_stuck $control_client $client_port 10000000]
            } else {
                fail "Timeout waiting for large key reply to be queued"
            }
            
            # 4. Disable forced TLS write errors globally
            # This will trigger the server to resume writing to the TLS client.
            # It will call connTLSWritev with iov[0].iov_len (10KB) < last_failed (20KB),
            # and iov_bytes_len > 64KB (due to large_key), triggering the fallback path.
            assert_equal OK [$control_client DEBUG FORCE-TLS-WRITE-ERROR 0]
            
            # 5. Read replies from TLS client.
            # If the server crashed, this will fail with I/O error.
            # We expect:
            # - Reply 1: 10KB of 'B's (plus protocol helper)
            # - Reply 2: 10KB of 'B's (plus protocol helper)
            # - Reply 3: 10MB of 'A's (plus protocol helper)
            # Total expected bytes:
            # small_key reply: "$10240\r\n" (8 bytes) + 10240 bytes + "\r\n" (2 bytes) = 10250 bytes
            # large_key reply: "$10485760\r\n" (11 bytes) + 10485760 bytes + "\r\n" (2 bytes) = 10485773 bytes
            # Total = 10250 + 10250 + 10485773 = 10506273 bytes
            # Let's just read the expected number of bytes.
            
            set expected_bytes [expr {10250 + 10250 + 10485773}]
            set got 0
            set data ""
            while {$got < $expected_bytes} {
                set chunk [read $fd [expr {$expected_bytes - $got}]]
                if {[string length $chunk] == 0} {
                    if {[eof $fd]} {
                        error "EOF reached before reading all bytes"
                    }
                    # Keep trying if not EOF
                    after 10
                    continue
                }
                incr got [string length $chunk]
                # We only keep the last 100 bytes to check integrity without using too much memory
                append data $chunk
                if {[string length $data] > 100} {
                    set data [string range $data end-99 end]
                }
            }
            
            # Assert we got everything and the tail is correct (ends with 'A's + \r\n)
            assert_equal $expected_bytes $got
            assert_match "*[string repeat "A" 80]\r\n" $data
            
            close $fd
            $control_client close
        }
    }
}
