/* Test module to verify that module write operations are properly rejected
 * when the server is paused (CLIENT PAUSE WRITE or during CLUSTER FAILOVER).
 *
 * This module uses timer callbacks to execute writes during a pause,
 * reproducing the crash from issue #1921 where module-initiated writes
 * bypass the pause check in processCommand() and hit the assertion in
 * propagateNow().
 *
 * Commands:
 *   PAUSETEST.CALL_NOW key value      - synchronously calls VM_Call("SET")
 *   PAUSETEST.REPLICATE_NOW key value - synchronously calls VM_Replicate
 *   PAUSETEST.VERBATIM_NOW key value  - mutates key and replicates verbatim
 *   PAUSETEST.TIMER_CALL       - schedules a timer that does VM_Call("SET")
 *   PAUSETEST.TIMER_REPLICATE  - schedules a timer that does VM_Replicate
 *   PAUSETEST.TIMER_VERBATIM   - schedules a timer that does VM_ReplicateVerbatim
 *   PAUSETEST.GET_RESULT       - returns the result of the last timer operation
 */

#include "valkeymodule.h"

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

    if (ValkeyModule_CreateCommand(ctx, "PAUSETEST.AVOIDTRAFFIC", PauseTestAvoidTraffic_Command, "readonly", 0, 0, 0) ==
        VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    return VALKEYMODULE_OK;
}
