# forward compatibility, lmap missing in TCL 8.5
proc lmap args {
    set body [lindex $args end]
    set args [lrange $args 0 end-1]
    set n 0
    set pairs [list]
    foreach {varnames listval} $args {
        set varlist [list]
        foreach varname $varnames {
            upvar 1 $varname var$n
            lappend varlist var$n
            incr n
        }
        lappend pairs $varlist $listval
    }
    set temp [list]
    foreach {*}$pairs {
        lappend temp [uplevel 1 $body]
    }
    set temp
}

# Tcl 8.5 has no try. Supports only "try body finally script".
if {[info commands try] eq {}} {
    proc try {body finally script} {
        if {$finally ne "finally"} {
            error "try: only \"try body finally script\" is supported in TCL 8.5"
        }
        catch {uplevel 1 $body} result options
        uplevel 1 $script
        dict incr options -level
        return -options $options $result
    }
}
