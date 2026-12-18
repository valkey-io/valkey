proc valkeycli_tls_config {testsdir} {
    set tlsdir [file join $testsdir tls]
    set cert [file join $tlsdir client.crt]
    set key [file join $tlsdir client.key]
    set cacert [file join $tlsdir ca.crt]

    if {$::tls} {
        return [list --tls --cert $cert --key $key --cacert $cacert]
    } else {
        return {}
    }
}

# Returns command line for executing valkey-cli
proc valkeycli {host port {opts {}}} {
    set cmd [list $::VALKEY_CLI_BIN -h $host -p $port]
    lappend cmd {*}[valkeycli_tls_config "tests"]
    lappend cmd {*}$opts
    return $cmd
}

proc valkeycliuri {scheme host port {opts {}}} {
    set cmd [list $::VALKEY_CLI_BIN -u $scheme$host:$port]
    lappend cmd {*}[valkeycli_tls_config "tests"]
    lappend cmd {*}$opts
    return $cmd
}

# Returns command line for executing valkey-cli with a unix socket address
proc valkeycli_unixsocket {unixsocket {opts {}}} {
    return [list $::VALKEY_CLI_BIN -s $unixsocket {*}$opts]
}

# Run valkey-cli with specified args on the server of specified level.
# Returns output broken down into individual lines.
proc valkeycli_exec {level args} {
    set cmd [valkeycli_unixsocket [srv $level unixsocket] $args]
    set fd [open "|$cmd" "r"]
    set ret [lrange [split [read $fd] "\n"] 0 end-1]
    close $fd

    return $ret
}

# Run a CLI command with a deadline, preserving nonzero exit status and output.
proc valkeycli_exec_with_timeout {timeout args} {
    set fd [open [list | $::VALKEY_CLI_BIN {*}$args 2>@1] r]
    fconfigure $fd -blocking 0
    set deadline [expr {[clock milliseconds] + $timeout}]
    set output ""
    while {1} {
        append output [read $fd]
        if {[eof $fd]} {break}
        if {[clock milliseconds] >= $deadline} {
            foreach child [pid $fd] {catch {exec /bin/kill -KILL $child}}
            catch {close $fd}
            error "valkey-cli exceeded its ${timeout}ms deadline"
        }
        after 10
    }
    fconfigure $fd -blocking 1
    if {[catch {close $fd} err options]} {
        return -options $options "$output$err"
    }
    return [string trimright $output "\n"]
}
