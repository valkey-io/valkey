# A fake primary that breaks the replica's main link right after a dual channel
# handshake. It answers the handshake (PING -> +PONG, REPLCONF -> +OK each),
# answers PSYNC with +DUALCHANNELSYNC and keeps the main link open. When the
# RDB channel connection asks for SYNC, it closes the main link while the rest
# of the PSYNC command is still unread, so the close resets the connection and
# the replica's next write on the main link fails, and then answers SYNC with a
# valid $ENDOFF reply. Serves every connection until the replica kills it, so a
# replica that retries keeps getting the same behavior.
#
# Usage: tclsh fake_dual_channel_primary_reset.tcl PORT

set port [lindex $argv 0]
set main_sock ""

proc accept {sock host port} {
    global main_sock
    set keep 0
    # Read one byte at a time so a close leaves the unread tail of the PSYNC
    # command in the kernel buffer, which makes the close send an RST.
    fconfigure $sock -translation binary -blocking 1 -buffersize 1
    catch {
        while {[gets $sock line] >= 0} {
            set cmd [string toupper [string trim $line]]
            if {$cmd eq "PING"} {
                puts -nonewline $sock "+PONG\r\n"
                flush $sock
            } elseif {$cmd eq "REPLCONF"} {
                puts -nonewline $sock "+OK\r\n"
                flush $sock
            } elseif {$cmd eq "PSYNC"} {
                puts -nonewline $sock "+DUALCHANNELSYNC\r\n"
                flush $sock
                # Leave the connection open and the tail of PSYNC unread.
                set main_sock $sock
                set keep 1
                break
            } elseif {$cmd eq "SYNC"} {
                if {$main_sock ne ""} {
                    catch {close $main_sock}
                    set main_sock ""
                    after 300
                }
                puts -nonewline $sock "\$ENDOFF:0 [string repeat 0 40] 0 1\r\n"
                flush $sock
                # Keep the RDB channel open until the replica drops it.
                while {![eof $sock]} {
                    read $sock 4096
                }
                break
            }
        }
    }
    if {!$keep} {catch {close $sock}}
}

socket -server accept $port
vwait forever
