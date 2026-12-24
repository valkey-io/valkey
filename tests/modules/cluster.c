#include "valkeymodule.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define UNUSED(x) (void)(x)

void cluster_timer_handler(ValkeyModuleCtx *ctx, void *data) {
    VALKEYMODULE_NOT_USED(data);

    ValkeyModuleCallReply *rep = ValkeyModule_Call(ctx, "CLUSTER", "c", "SLOTS");

    if (rep) {
        if (ValkeyModule_CallReplyType(rep) == VALKEYMODULE_REPLY_ARRAY) {
            ValkeyModule_Log(ctx, "notice", "Timer: CLUSTER SLOTS success");
        } else {
            ValkeyModule_Log(ctx, "notice",
                             "Timer: CLUSTER SLOTS unexpected reply type %d",
                             ValkeyModule_CallReplyType(rep));
        }
        ValkeyModule_FreeCallReply(rep);
    } else {
        ValkeyModule_Log(ctx, "warning", "Timer: CLUSTER SLOTS failed");
    }
}

int test_start_cluster_timer(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    VALKEYMODULE_NOT_USED(argv);
    VALKEYMODULE_NOT_USED(argc);

    ValkeyModule_CreateTimer(ctx, 1, cluster_timer_handler, NULL);

    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}


int test_cluster_slots(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    UNUSED(argv);

    if (argc != 1) return ValkeyModule_WrongArity(ctx);

    ValkeyModuleCallReply *rep = ValkeyModule_Call(ctx, "CLUSTER", "c", "SLOTS");
    if (!rep) {
        ValkeyModule_ReplyWithError(ctx, "ERR NULL reply returned");
    } else {
        ValkeyModule_ReplyWithCallReply(ctx, rep);
        ValkeyModule_FreeCallReply(rep);
    }

    return VALKEYMODULE_OK;
}

int test_cluster_shards(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    UNUSED(argv);

    if (argc != 1) return ValkeyModule_WrongArity(ctx);

    ValkeyModuleCallReply *rep = ValkeyModule_Call(ctx, "CLUSTER", "c", "SHARDS");
    if (!rep) {
        ValkeyModule_ReplyWithError(ctx, "ERR NULL reply returned");
    } else {
        ValkeyModule_ReplyWithCallReply(ctx, rep);
        ValkeyModule_FreeCallReply(rep);
    }

    return VALKEYMODULE_OK;
}

#define MSGTYPE_DING 1
#define MSGTYPE_DONG 2
#define MSGTYPE_TEST_UAF 3
#define MSGTYPE_TEST_MAX 255

/* test.pingall */
int PingallCommand(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    VALKEYMODULE_NOT_USED(argv);
    VALKEYMODULE_NOT_USED(argc);

    ValkeyModule_SendClusterMessage(ctx, NULL, MSGTYPE_DING, "Hey", 3);
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

/* Test that an impossible size is rejected before reading the payload. */
int test_send_oversized_msg(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    UNUSED(argv);
    if (argc != 1) return ValkeyModule_WrongArity(ctx);

    if (ValkeyModule_SendClusterMessage(ctx, NULL, MSGTYPE_DING, "x", UINT32_MAX) != VALKEYMODULE_ERR) {
        return ValkeyModule_ReplyWithError(ctx, "ERR oversized cluster module message was accepted");
    }
    return ValkeyModule_ReplyWithSimpleString(ctx, "REJECTED");
}

void DingReceiver(ValkeyModuleCtx *ctx, const char *sender_id, uint8_t type, const unsigned char *payload, uint32_t len) {
    ValkeyModule_Log(ctx, "notice", "DING (type %d) RECEIVED from %.*s: '%.*s'", type, VALKEYMODULE_NODE_ID_LEN, sender_id, (int)len, payload);
    /* Ensure sender_id is null-terminated for cross-version compatibility */
    char null_terminated_sender_id[VALKEYMODULE_NODE_ID_LEN + 1];
    memcpy(null_terminated_sender_id, sender_id, VALKEYMODULE_NODE_ID_LEN);
    null_terminated_sender_id[VALKEYMODULE_NODE_ID_LEN] = '\0';
    ValkeyModule_SendClusterMessage(ctx, null_terminated_sender_id, MSGTYPE_DONG, "Message Received!", 17);
}

void DongReceiver(ValkeyModuleCtx *ctx, const char *sender_id, uint8_t type, const unsigned char *payload, uint32_t len) {
    ValkeyModule_Log(ctx, "notice", "DONG (type %d) RECEIVED from %.*s: '%.*s'", type, VALKEYMODULE_NODE_ID_LEN, sender_id, (int)len, payload);
}

int test_register_receiver(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    UNUSED(argv);
    UNUSED(argc);
    ValkeyModule_RegisterClusterMessageReceiver(ctx, MSGTYPE_TEST_UAF, DingReceiver);
    ValkeyModule_RegisterClusterMessageReceiver(ctx, MSGTYPE_TEST_MAX, DingReceiver);
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

int test_unregister_receiver(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    UNUSED(argv);
    UNUSED(argc);
    ValkeyModule_RegisterClusterMessageReceiver(ctx, MSGTYPE_TEST_UAF, NULL);
    ValkeyModule_RegisterClusterMessageReceiver(ctx, MSGTYPE_TEST_MAX, NULL);
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

int test_send_msg_uaf(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    UNUSED(argv);
    UNUSED(argc);
    ValkeyModule_SendClusterMessage(ctx, NULL, MSGTYPE_TEST_UAF, "TestUAF", 7);
    ValkeyModule_SendClusterMessage(ctx, NULL, MSGTYPE_TEST_MAX, "TestMAX", 7);
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}


int test_openkey_cross_slot(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    if (argc < 4) return ValkeyModule_WrongArity(ctx);

    size_t op_len;
    const char *op = ValkeyModule_StringPtrLen(argv[3], &op_len);

    if (!strcmp(op, "read")) {
        ValkeyModuleKey *key = ValkeyModule_OpenKey(ctx, argv[2], VALKEYMODULE_READ);
        if (!key) {
            return ValkeyModule_ReplyWithNull(ctx);
        }
        size_t len;
        char *s = ValkeyModule_StringDMA(key, &len, VALKEYMODULE_READ);
        if (!s) {
            ValkeyModule_CloseKey(key);
            return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
        }
        ValkeyModule_ReplyWithStringBuffer(ctx, s, len);
        ValkeyModule_CloseKey(key);
        return VALKEYMODULE_OK;
    } else if (!strcmp(op, "write")) {
        if (argc < 5) return ValkeyModule_WrongArity(ctx);
        ValkeyModuleKey *key = ValkeyModule_OpenKey(ctx, argv[2], VALKEYMODULE_WRITE);
        if (!key) {
            return ValkeyModule_ReplyWithError(ctx, "ERR OpenKey failed");
        }
        ValkeyModule_StringSet(key, argv[4]);
        ValkeyModule_CloseKey(key);
        return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
    } else if (!strcmp(op, "expire")) {
        if (argc < 5) return ValkeyModule_WrongArity(ctx);
        long long expire_ms;
        if (ValkeyModule_StringToLongLong(argv[4], &expire_ms) != VALKEYMODULE_OK) {
            return ValkeyModule_ReplyWithError(ctx, "ERR invalid expire");
        }
        ValkeyModuleKey *key = ValkeyModule_OpenKey(ctx, argv[2], VALKEYMODULE_WRITE);
        if (!key) {
            return ValkeyModule_ReplyWithError(ctx, "ERR OpenKey failed");
        }
        if (ValkeyModule_SetExpire(key, expire_ms) != VALKEYMODULE_OK) {
            ValkeyModule_CloseKey(key);
            return ValkeyModule_ReplyWithError(ctx, "ERR SetExpire failed");
        }
        ValkeyModule_CloseKey(key);
        return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
    }

    return ValkeyModule_ReplyWithError(ctx, "ERR unknown op");
}

/* test.call_after_sleep runs a command once from the next event loop wakeup,
 * before the server handles any event, and test.after_sleep_reply returns its
 * reply. */
static ValkeyModuleString **after_sleep_argv = NULL;
static int after_sleep_argc = 0;
static char after_sleep_reply[256];

void after_sleep_callback(ValkeyModuleCtx *ctx, ValkeyModuleEvent eid, uint64_t subevent, void *data) {
    VALKEYMODULE_NOT_USED(eid);
    VALKEYMODULE_NOT_USED(data);
    if (subevent != VALKEYMODULE_SUBEVENT_EVENTLOOP_AFTER_SLEEP || after_sleep_argv == NULL) return;

    const char *cmd = ValkeyModule_StringPtrLen(after_sleep_argv[0], NULL);
    ValkeyModuleCallReply *rep = ValkeyModule_Call(ctx, cmd, "Ev", after_sleep_argv + 1, (size_t)after_sleep_argc - 1);
    size_t len = 0;
    const char *str = rep ? ValkeyModule_CallReplyStringPtr(rep, &len) : NULL;
    if (str) {
        snprintf(after_sleep_reply, sizeof(after_sleep_reply), "%.*s", (int)len, str);
    } else {
        snprintf(after_sleep_reply, sizeof(after_sleep_reply), "no string reply");
    }
    if (rep) ValkeyModule_FreeCallReply(rep);

    for (int i = 0; i < after_sleep_argc; i++) ValkeyModule_FreeString(NULL, after_sleep_argv[i]);
    ValkeyModule_Free(after_sleep_argv);
    after_sleep_argv = NULL;
}

int test_call_after_sleep(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    if (argc < 2) return ValkeyModule_WrongArity(ctx);
    if (after_sleep_argv != NULL) return ValkeyModule_ReplyWithError(ctx, "ERR a call is already pending");

    after_sleep_argc = argc - 1;
    after_sleep_argv = ValkeyModule_Alloc(sizeof(ValkeyModuleString *) * after_sleep_argc);
    for (int i = 0; i < after_sleep_argc; i++) after_sleep_argv[i] = ValkeyModule_HoldString(NULL, argv[i + 1]);
    after_sleep_reply[0] = '\0';
    ValkeyModule_SubscribeToServerEvent(ctx, ValkeyModuleEvent_EventLoop, after_sleep_callback);
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

int test_after_sleep_reply(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    UNUSED(argv);
    if (argc != 1) return ValkeyModule_WrongArity(ctx);
    return ValkeyModule_ReplyWithCString(ctx, after_sleep_reply);
}

int ValkeyModule_OnLoad(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    VALKEYMODULE_NOT_USED(argv);
    VALKEYMODULE_NOT_USED(argc);

    if (ValkeyModule_Init(ctx, "cluster", 1, VALKEYMODULE_APIVER_1)== VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "test.pingall", PingallCommand, "readonly", 0, 0, 0) ==
        VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "test.send_oversized_msg", test_send_oversized_msg, "readonly", 0, 0, 0) ==
        VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "test.cluster_slots", test_cluster_slots, "", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "test.cluster_shards", test_cluster_shards, "", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "test.start_cluster_timer", test_start_cluster_timer, "", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "test.register_receiver", test_register_receiver, "", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;
    if (ValkeyModule_CreateCommand(ctx, "test.unregister_receiver", test_unregister_receiver, "", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;
    if (ValkeyModule_CreateCommand(ctx, "test.send_msg_uaf", test_send_msg_uaf, "", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;
    if (ValkeyModule_CreateCommand(ctx, "test.openkey_cross_slot", test_openkey_cross_slot, "write", 1, 1, 1) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;
    if (ValkeyModule_CreateCommand(ctx, "test.call_after_sleep", test_call_after_sleep, "", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;
    if (ValkeyModule_CreateCommand(ctx, "test.after_sleep_reply", test_after_sleep_reply, "", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    /* Register our handlers for different message types. */
    ValkeyModule_RegisterClusterMessageReceiver(ctx, MSGTYPE_DING, DingReceiver);
    ValkeyModule_RegisterClusterMessageReceiver(ctx, MSGTYPE_DONG, DongReceiver);

    return VALKEYMODULE_OK;
}
