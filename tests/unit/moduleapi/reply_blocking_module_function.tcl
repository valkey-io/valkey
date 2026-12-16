# A FUNCTION LOAD issued by a module outside a client command (a VM_Call from
# a thread-safe context under the GIL; a module timer behaves the same) must
# hold the next FCALL / FUNCTION LIST until the library change is durable.

set bcmodule [file normalize tests/modules/blockedclient.so]

start_server {tags {"modules durability external:skip"} overrides {appendonly yes appendfsync always bio-aof-offload-enabled yes}} {
    r module load $bcmodule

    test "FCALL after a module-issued FUNCTION LOAD waits for durability" {
        r function flush
        r debug reply-blocking-pause aof
        set code "#!lua name=modlib\nserver.register_function('modfunc', function() return 'hi' end)"
        set off0 [status r master_repl_offset]

        # The module loads the library from a background thread holding the GIL,
        # with "!" so FUNCTION LOAD is propagated to the AOF and replicas.
        # Both connections are opened first: valkey_deferring_client sends SELECT.
        set loader [valkey_deferring_client]
        set rd [valkey_deferring_client]
        $loader do_bg_rm_call_format ! function load $code
        # Let the worker thread finish (GIL lock, VM_Call, unlock = end of the
        # unit, which propagates FUNCTION LOAD). Send no command meanwhile: any
        # client command's finalizeCommandReplyBlocking() applies the deferred
        # flag, so the window is "the first client command after the unit".
        after 300

        # A client calls the new function while the AOF is paused: the library
        # it runs is not durable, so the reply must be held.
        $rd fcall modfunc 0
        after 300
        set fd [$rd channel]
        fconfigure $fd -blocking 0
        set early [read $fd]
        fconfigure $fd -blocking 1
        set info [r info debug]
        set off1 [status r master_repl_offset]

        r debug reply-blocking-resume aof
        catch {$loader read}
        $loader close
        if {$early eq ""} { $rd read }
        $rd close
        assert_equal "" $early
    }
}
