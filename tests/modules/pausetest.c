/* Test module to verify that module write operations are properly rejected
 * when the server is paused (CLIENT PAUSE WRITE or during CLUSTER FAILOVER).
 *
 * This module uses timer callbacks to execute writes during a pause,
 * reproducing the crash from issue #1921 where module-initiated writes
 * bypass the pause check in processCommand() and hit the assertion in
 * propagateNow().
 *
 * It also verifies that module writes made as part of the MULTI/EXEC
 * transaction that issued CLIENT PAUSE are still allowed, like native writes
 * in that transaction, and that writes from anywhere else stay rejected. The
 * commands and handlers below cover both cases.
 *
 * Commands:
 *   PAUSETEST.CALL_NOW         - synchronously calls VM_Call("SET")
 *   PAUSETEST.REPLICATE_NOW    - sets the key, then calls VM_Replicate
 *   PAUSETEST.VERBATIM_NOW     - sets the key, then calls VM_ReplicateVerbatim
 *   PAUSETEST.NESTED_NOW       - runs PAUSETEST.VERBATIM_NOW through VM_Call
 *   PAUSETEST.WRITE_NOFLAGS    - VM_Call or VM_Replicate from a non-write command
 *   PAUSETEST.PAUSE_INCR       - VM_Call("CLIENT PAUSE"), then VM_Call("INCR")
 *   PAUSETEST.TSC_INCR         - VM_Call("INCR") through a thread-safe context
 *   PAUSETEST.ARM_HOOK         - arms a one-shot disconnect, connect or postjob hook
 *   PAUSETEST.HOOK_RESULT      - returns the result of the last hook write
 *   PAUSETEST.GATE             - controls the gate that busy test scripts wait on
 *   PAUSETEST.TIMER_CALL       - schedules a timer that does VM_Call("SET")
 *   PAUSETEST.TIMER_REPLICATE  - schedules a timer that does VM_Replicate
 *   PAUSETEST.TIMER_VERBATIM   - schedules a timer that does VM_ReplicateVerbatim
 *   PAUSETEST.GET_RESULT       - returns the result of the last timer operation
 *   PAUSETEST.AVOIDTRAFFIC     - returns VM_AvoidReplicaTraffic(), also while busy
 *
 * A keyspace notification handler also counts writes to string keys on the
 * primary:
 *   pausetest_ksn:*    - VM_Call("INCR", "!") on pausetest_ksn_counter
 *   pausetest_ksnrep:* - VM_Call("INCR") on pausetest_ksnrep_counter, then
 *                        VM_Replicate("INCR")
 *
 * The hooks armed by PAUSETEST.ARM_HOOK run VM_Call("INCR", "!") on
 * pausetest_hook_counter: on the next client disconnect or connect, or in the
 * post-notification job that a second keyspace notification handler adds on
 * the next write to a pausetest_postjob:* string key.
 *
 * The WRITE_NOFLAGS and PAUSE_INCR commands have no write flag and are allowed
 * while the server is busy, so only the module-side check can reject them.
 * They reply OK or REJECTED.
 */

#include "valkeymodule.h"

#include <string.h>
#include <strings.h>

#define UNUSED(V) ((void)V)

/* Store the result of the last timer operation for the test to query.
 * "NONE" = not run, "OK" = success, "NULL" = VM_Call returned NULL,
 * "ERROR" = error reply / VM_Replicate* returned an error.
 * Only one timer runs at a time, so a single variable is enough. */
static const char *last_result = "NONE";

static int setStringKey(ValkeyModuleCtx *ctx, ValkeyModuleString *key_name, ValkeyModuleString *value) {
    ValkeyModuleKey *key = ValkeyModule_OpenKey(ctx, key_name, VALKEYMODULE_WRITE);
    if (key == NULL) return VALKEYMODULE_ERR;

    int result = ValkeyModule_StringSet(key, value);
    ValkeyModule_CloseKey(key);
    return result;
}

/* PAUSETEST.CALL_NOW key value - Execute and replicate SET through VM_Call. */
int PauseTestCallNow_Command(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    if (argc != 3) return ValkeyModule_WrongArity(ctx);

    ValkeyModuleCallReply *reply = ValkeyModule_Call(ctx, "SET", "ss!E", argv[1], argv[2]);
    if (reply == NULL || ValkeyModule_CallReplyType(reply) == VALKEYMODULE_REPLY_ERROR) {
        if (reply != NULL) ValkeyModule_FreeCallReply(reply);
        return ValkeyModule_ReplyWithError(ctx, "ERR VM_Call failed");
    }

    ValkeyModule_FreeCallReply(reply);
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

/* PAUSETEST.REPLICATE_NOW key value - Mutate locally, then replicate SET. */
int PauseTestReplicateNow_Command(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    if (argc != 3) return ValkeyModule_WrongArity(ctx);
    if (setStringKey(ctx, argv[1], argv[2]) == VALKEYMODULE_ERR)
        return ValkeyModule_ReplyWithError(ctx, "ERR local mutation failed");
    if (ValkeyModule_Replicate(ctx, "SET", "ss", argv[1], argv[2]) == VALKEYMODULE_ERR)
        return ValkeyModule_ReplyWithError(ctx, "ERR VM_Replicate failed");
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

/* PAUSETEST.VERBATIM_NOW key value - Mutate locally, then replay this command. */
int PauseTestVerbatimNow_Command(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    if (argc != 3) return ValkeyModule_WrongArity(ctx);
    if (setStringKey(ctx, argv[1], argv[2]) == VALKEYMODULE_ERR)
        return ValkeyModule_ReplyWithError(ctx, "ERR local mutation failed");
    if (ValkeyModule_ReplicateVerbatim(ctx) == VALKEYMODULE_ERR)
        return ValkeyModule_ReplyWithError(ctx, "ERR VM_ReplicateVerbatim failed");
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

#define KSN_CALL_PREFIX "pausetest_ksn:"
#define KSN_CALL_COUNTER "pausetest_ksn_counter"
#define KSN_REPLICATE_PREFIX "pausetest_ksnrep:"
#define KSN_REPLICATE_COUNTER "pausetest_ksnrep_counter"

static int hasPrefix(const char *name, size_t len, const char *prefix) {
    size_t prefix_len = strlen(prefix);
    return len >= prefix_len && memcmp(name, prefix, prefix_len) == 0;
}

/* Keyspace notification handler: count writes to keys with a KSN_*_PREFIX by
 * incrementing the matching counter, either through VM_Call with replication
 * or through a local VM_Call followed by VM_Replicate. The counter keys do not
 * match either prefix, so the handler does not trigger itself. On a replica
 * the INCR arrives through replication, so the handler skips it. */
static int ksnStringHandler(ValkeyModuleCtx *ctx, int type, const char *event, ValkeyModuleString *key) {
    UNUSED(type);
    UNUSED(event);
    if (!(ValkeyModule_GetContextFlags(ctx) & VALKEYMODULE_CTX_FLAGS_PRIMARY)) return VALKEYMODULE_OK;

    size_t len;
    const char *name = ValkeyModule_StringPtrLen(key, &len);
    ValkeyModuleCallReply *reply = NULL;
    if (hasPrefix(name, len, KSN_CALL_PREFIX)) {
        reply = ValkeyModule_Call(ctx, "INCR", "c!", KSN_CALL_COUNTER);
    } else if (hasPrefix(name, len, KSN_REPLICATE_PREFIX)) {
        reply = ValkeyModule_Call(ctx, "INCR", "c", KSN_REPLICATE_COUNTER);
        if (reply != NULL && ValkeyModule_CallReplyType(reply) != VALKEYMODULE_REPLY_ERROR) {
            ValkeyModule_Replicate(ctx, "INCR", "c", KSN_REPLICATE_COUNTER);
        }
    }
    if (reply != NULL) ValkeyModule_FreeCallReply(reply);
    return VALKEYMODULE_OK;
}

/* Free a replicated VM_Call reply and return "OK" if the call succeeded,
 * "REJECTED" otherwise. */
static const char *callResult(ValkeyModuleCallReply *reply) {
    if (reply == NULL) return "REJECTED";
    const char *result = ValkeyModule_CallReplyType(reply) == VALKEYMODULE_REPLY_ERROR ? "REJECTED" : "OK";
    ValkeyModule_FreeCallReply(reply);
    return result;
}

/* PAUSETEST.NESTED_NOW key value - Run PAUSETEST.VERBATIM_NOW through VM_Call,
 * so its VM_ReplicateVerbatim runs on VM_Call's temporary client. */
int PauseTestNestedNow_Command(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    if (argc != 3) return ValkeyModule_WrongArity(ctx);
    ValkeyModuleCallReply *reply = ValkeyModule_Call(ctx, "PAUSETEST.VERBATIM_NOW", "ss!E", argv[1], argv[2]);
    if (reply == NULL) return ValkeyModule_ReplyWithError(ctx, "ERR VM_Call failed");
    ValkeyModule_ReplyWithCallReply(ctx, reply);
    ValkeyModule_FreeCallReply(reply);
    return VALKEYMODULE_OK;
}

/* PAUSETEST.WRITE_NOFLAGS CALL|REPLICATE key - CALL runs VM_Call("INCR key")
 * with replication. REPLICATE runs VM_Replicate("SET key replicated") without
 * a local write, so only a replica can show it. */
int PauseTestWriteNoFlags_Command(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    if (argc != 3) return ValkeyModule_WrongArity(ctx);
    const char *api = ValkeyModule_StringPtrLen(argv[1], NULL);
    if (!strcasecmp(api, "call")) {
        return ValkeyModule_ReplyWithSimpleString(ctx, callResult(ValkeyModule_Call(ctx, "INCR", "s!", argv[2])));
    } else if (!strcasecmp(api, "replicate")) {
        if (ValkeyModule_Replicate(ctx, "SET", "sc", argv[2], "replicated") == VALKEYMODULE_ERR)
            return ValkeyModule_ReplyWithSimpleString(ctx, "REJECTED");
        return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
    }
    return ValkeyModule_ReplyWithError(ctx, "ERR unknown API");
}

/* PAUSETEST.PAUSE_INCR key - Issue CLIENT PAUSE 100000 WRITE through VM_Call,
 * then VM_Call("INCR") with replication. */
int PauseTestPauseIncr_Command(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    if (argc != 2) return ValkeyModule_WrongArity(ctx);
    ValkeyModuleCallReply *reply = ValkeyModule_Call(ctx, "CLIENT", "ccc", "PAUSE", "100000", "WRITE");
    if (reply != NULL) ValkeyModule_FreeCallReply(reply);
    return ValkeyModule_ReplyWithSimpleString(ctx, callResult(ValkeyModule_Call(ctx, "INCR", "s!", argv[1])));
}

/* PAUSETEST.TSC_INCR key - VM_Call("INCR") with replication through a
 * detached thread-safe context, used synchronously on the main thread. */
int PauseTestTscIncr_Command(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    if (argc != 2) return ValkeyModule_WrongArity(ctx);
    ValkeyModuleCtx *tsc = ValkeyModule_GetDetachedThreadSafeContext(ctx);
    const char *result = callResult(ValkeyModule_Call(tsc, "INCR", "s!", argv[1]));
    ValkeyModule_FreeThreadSafeContext(tsc);
    return ValkeyModule_ReplyWithSimpleString(ctx, result);
}

/* One-shot hooks. When armed, the next client disconnect or connect event, or
 * the post-notification job added by the next write to a string key with
 * POSTJOB_KEY_PREFIX, runs VM_Call("INCR", "!") on pausetest_hook_counter and
 * records whether it was allowed. */
#define POSTJOB_KEY_PREFIX "pausetest_postjob:"
static int hook_disconnect = 0, hook_connect = 0, hook_postjob = 0;
static const char *hook_result = "NONE";

static void hookIncr(ValkeyModuleCtx *ctx) {
    hook_result = callResult(ValkeyModule_Call(ctx, "INCR", "c!", "pausetest_hook_counter"));
}

static void clientChangeHook(ValkeyModuleCtx *ctx, ValkeyModuleEvent e, uint64_t sub, void *data) {
    UNUSED(e);
    UNUSED(data);
    if (sub == VALKEYMODULE_SUBEVENT_CLIENT_CHANGE_DISCONNECTED && hook_disconnect) {
        hook_disconnect = 0;
    } else if (sub == VALKEYMODULE_SUBEVENT_CLIENT_CHANGE_CONNECTED && hook_connect) {
        hook_connect = 0;
    } else {
        return;
    }
    hookIncr(ctx);
}

static void postJobHook(ValkeyModuleCtx *ctx, void *pd) {
    UNUSED(pd);
    hookIncr(ctx);
}

/* Keyspace notification handler for the postjob hook. The job it adds runs
 * after the command that fired the notification returns, and for a command in
 * MULTI/EXEC after execCommand() returns. */
static int postJobKsnHandler(ValkeyModuleCtx *ctx, int type, const char *event, ValkeyModuleString *key) {
    UNUSED(type);
    UNUSED(event);
    if (!hook_postjob) return VALKEYMODULE_OK;

    size_t len;
    const char *name = ValkeyModule_StringPtrLen(key, &len);
    if (!hasPrefix(name, len, POSTJOB_KEY_PREFIX)) return VALKEYMODULE_OK;
    hook_postjob = 0;
    ValkeyModule_AddPostNotificationJob(ctx, postJobHook, NULL, NULL);
    return VALKEYMODULE_OK;
}

/* PAUSETEST.ARM_HOOK disconnect|connect|postjob - Arm a one-shot hook. */
int PauseTestArmHook_Command(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    if (argc != 2) return ValkeyModule_WrongArity(ctx);
    const char *hook = ValkeyModule_StringPtrLen(argv[1], NULL);
    if (!strcasecmp(hook, "disconnect")) {
        hook_disconnect = 1;
    } else if (!strcasecmp(hook, "connect")) {
        hook_connect = 1;
    } else if (!strcasecmp(hook, "postjob")) {
        hook_postjob = 1;
    } else {
        return ValkeyModule_ReplyWithError(ctx, "ERR unknown hook");
    }
    hook_result = "NONE";
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

/* PAUSETEST.HOOK_RESULT - Get the result of the last hook write. */
int PauseTestHookResult_Command(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    UNUSED(argv);
    UNUSED(argc);
    return ValkeyModule_ReplyWithSimpleString(ctx, hook_result);
}

/* Busy test scripts loop until the gate is open, so a transaction stays busy
 * until the test opens it. */
static int gate_open = 1;

/* PAUSETEST.GATE CLOSE|OPEN|ISOPEN - Close or open the gate, or reply 1 if it
 * is open and 0 otherwise. */
int PauseTestGate_Command(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    if (argc != 2) return ValkeyModule_WrongArity(ctx);
    const char *op = ValkeyModule_StringPtrLen(argv[1], NULL);
    if (!strcasecmp(op, "close")) {
        gate_open = 0;
    } else if (!strcasecmp(op, "open")) {
        gate_open = 1;
    } else if (!strcasecmp(op, "isopen")) {
        return ValkeyModule_ReplyWithLongLong(ctx, gate_open);
    } else {
        return ValkeyModule_ReplyWithError(ctx, "ERR unknown gate operation");
    }
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

/* Timer callback: VM_Call with replication. */
void timerCallHandler(ValkeyModuleCtx *ctx, void *data) {
    UNUSED(data);
    ValkeyModuleCallReply *reply = ValkeyModule_Call(ctx, "SET", "cc!", "pause_timer_key", "from_call");
    /* Without "E" in the format, a rejected write is reported as a NULL reply,
     * not an error reply, so record the two cases distinctly. */
    if (reply == NULL) {
        last_result = "NULL";
        return;
    }
    if (ValkeyModule_CallReplyType(reply) == VALKEYMODULE_REPLY_ERROR) {
        last_result = "ERROR";
    } else {
        last_result = "OK";
    }
    ValkeyModule_FreeCallReply(reply);
}

/* Timer callback: VM_Replicate. */
void timerReplicateHandler(ValkeyModuleCtx *ctx, void *data) {
    UNUSED(data);
    int ret = ValkeyModule_Replicate(ctx, "SET", "cc", "pause_timer_key", "from_replicate");
    last_result = (ret == VALKEYMODULE_OK) ? "OK" : "ERROR";
}

/* Timer callback: VM_ReplicateVerbatim.
 * Tests that ReplicateVerbatim is rejected when replica traffic is paused. */
void timerVerbatimHandler(ValkeyModuleCtx *ctx, void *data) {
    UNUSED(data);
    int ret = ValkeyModule_ReplicateVerbatim(ctx);
    last_result = (ret == VALKEYMODULE_OK) ? "OK" : "ERROR";
}

/* PAUSETEST.TIMER_CALL [delay_ms] - Schedule a timer that does VM_Call. */
int PauseTestTimerCall_Command(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    long long delay = 100;
    if (argc > 1) ValkeyModule_StringToLongLong(argv[1], &delay);
    last_result = "NONE";
    ValkeyModule_CreateTimer(ctx, delay, timerCallHandler, NULL);
    ValkeyModule_ReplyWithSimpleString(ctx, "OK");
    return VALKEYMODULE_OK;
}

/* PAUSETEST.TIMER_REPLICATE [delay_ms] - Schedule a timer that does VM_Replicate. */
int PauseTestTimerReplicate_Command(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    long long delay = 100;
    if (argc > 1) ValkeyModule_StringToLongLong(argv[1], &delay);
    last_result = "NONE";
    ValkeyModule_CreateTimer(ctx, delay, timerReplicateHandler, NULL);
    ValkeyModule_ReplyWithSimpleString(ctx, "OK");
    return VALKEYMODULE_OK;
}

/* PAUSETEST.TIMER_VERBATIM [delay_ms] - Schedule a timer that does VM_ReplicateVerbatim. */
int PauseTestTimerVerbatim_Command(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    long long delay = 100;
    if (argc > 1) ValkeyModule_StringToLongLong(argv[1], &delay);
    last_result = "NONE";
    ValkeyModule_CreateTimer(ctx, delay, timerVerbatimHandler, NULL);
    ValkeyModule_ReplyWithSimpleString(ctx, "OK");
    return VALKEYMODULE_OK;
}

/* PAUSETEST.GET_RESULT - Get the result of the last timer op. */
int PauseTestGetResult_Command(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    UNUSED(argv);
    UNUSED(argc);
    ValkeyModule_ReplyWithSimpleString(ctx, last_result);
    return VALKEYMODULE_OK;
}

/* PAUSETEST.AVOIDTRAFFIC - Check VM_AvoidReplicaTraffic. */
int PauseTestAvoidTraffic_Command(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    UNUSED(argv);
    UNUSED(argc);
    ValkeyModule_ReplyWithLongLong(ctx, ValkeyModule_AvoidReplicaTraffic());
    return VALKEYMODULE_OK;
}

int ValkeyModule_OnLoad(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    UNUSED(argv);
    UNUSED(argc);

    if (ValkeyModule_Init(ctx, "pausetest", 1, VALKEYMODULE_APIVER_1) == VALKEYMODULE_ERR) return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "PAUSETEST.CALL_NOW", PauseTestCallNow_Command, "write", 1, 1, 1) ==
        VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "PAUSETEST.REPLICATE_NOW", PauseTestReplicateNow_Command, "write", 1, 1, 1) ==
        VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "PAUSETEST.VERBATIM_NOW", PauseTestVerbatimNow_Command, "write", 1, 1, 1) ==
        VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "PAUSETEST.NESTED_NOW", PauseTestNestedNow_Command, "write", 1, 1, 1) ==
        VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "PAUSETEST.WRITE_NOFLAGS", PauseTestWriteNoFlags_Command, "allow-busy", 0, 0,
                                   0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "PAUSETEST.PAUSE_INCR", PauseTestPauseIncr_Command, "allow-busy", 0, 0, 0) ==
        VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "PAUSETEST.TSC_INCR", PauseTestTscIncr_Command, "write", 1, 1, 1) ==
        VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "PAUSETEST.ARM_HOOK", PauseTestArmHook_Command, "allow-busy", 0, 0, 0) ==
        VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "PAUSETEST.HOOK_RESULT", PauseTestHookResult_Command, "readonly allow-busy", 0,
                                   0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "PAUSETEST.GATE", PauseTestGate_Command, "allow-busy", 0, 0, 0) ==
        VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_SubscribeToKeyspaceEvents(ctx, VALKEYMODULE_NOTIFY_STRING, ksnStringHandler) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_SubscribeToServerEvent(ctx, ValkeyModuleEvent_ClientChange, clientChangeHook) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_SubscribeToKeyspaceEvents(ctx, VALKEYMODULE_NOTIFY_STRING, postJobKsnHandler) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "PAUSETEST.TIMER_CALL", PauseTestTimerCall_Command, "", 0, 0, 0) ==
        VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "PAUSETEST.TIMER_REPLICATE", PauseTestTimerReplicate_Command, "", 0, 0, 0) ==
        VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "PAUSETEST.TIMER_VERBATIM", PauseTestTimerVerbatim_Command, "", 0, 0, 0) ==
        VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "PAUSETEST.GET_RESULT", PauseTestGetResult_Command, "readonly", 0, 0, 0) ==
        VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "PAUSETEST.AVOIDTRAFFIC", PauseTestAvoidTraffic_Command, "readonly allow-busy", 0,
                                   0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    return VALKEYMODULE_OK;
}
