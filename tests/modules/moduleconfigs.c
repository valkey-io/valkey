#include "valkeymodule.h"
#include <strings.h>
#include <limits.h>
int mutable_bool_val;
int immutable_bool_val;
long long longval;
long long memval;
unsigned long long mutable_ull_val;
unsigned long long immutable_ull_val;
ValkeyModuleString *strval = NULL;
int enumval;
int flagsval;
int nested_set_on_fail = 0;

/* Series of get and set callbacks for each type of config, these rely on the privdata ptr
 * to point to the config, and they register the configs as such. Note that one could also just
 * use names if they wanted, and store anything in privdata. */
int getBoolConfigCommand(const char *name, void *privdata) {
    VALKEYMODULE_NOT_USED(name);
    return (*(int *)privdata);
}

int setBoolConfigCommand(const char *name, int new, void *privdata, ValkeyModuleString **err) {
    VALKEYMODULE_NOT_USED(name);
    VALKEYMODULE_NOT_USED(err);
    *(int *)privdata = new;
    return VALKEYMODULE_OK;
}

long long getNumericConfigCommand(const char *name, void *privdata) {
    VALKEYMODULE_NOT_USED(name);
    return (*(long long *) privdata);
}

unsigned long long getUnsignedNumericConfigCommand(const char *name, void *privdata) {
    VALKEYMODULE_NOT_USED(name);
    return (*(unsigned long long *) privdata);
}

/* Nested CONFIG SET trigger: 1 = from the set callback of "numeric",
 * 2 = from a FORK_CHILD_BORN event handler, 3 = a CONFIG SET requirepass that
 * succeeds from the set callback, 4 = a SCRIPT FLUSH from the set callback, 5 = a CONFIG SET
 * lua-enable-insecure-api yes that succeeds from the set callback. */
static int nested_config_set_mode = 0;
static long long nested_config_set_calls = 0;
static ValkeyModuleCtx *detached_ctx = NULL;

/* A CONFIG SET of requirepass whose apply phase fails (invalid locale). */
static void nestedFailingConfigSet(ValkeyModuleCtx *ctx) {
    ValkeyModuleCallReply *rep = ValkeyModule_Call(ctx, "CONFIG", "ccccc", "SET", "requirepass", "bar",
                                                   "locale-collate", "__invalid_locale__");
    if (rep && ValkeyModule_CallReplyType(rep) == VALKEYMODULE_REPLY_ERROR) nested_config_set_calls++;
    if (rep) ValkeyModule_FreeCallReply(rep);
}

int setNumericConfigCommand(const char *name, long long new, void *privdata, ValkeyModuleString **err) {
    VALKEYMODULE_NOT_USED(name);
    VALKEYMODULE_NOT_USED(err);
    *(long long *)privdata = new;
    if (nested_config_set_mode == 1 && privdata == &longval && new == 1000 && detached_ctx)
        nestedFailingConfigSet(detached_ctx);
    if ((nested_config_set_mode == 3 || nested_config_set_mode == 4 || nested_config_set_mode == 5) && privdata == &longval && new == 1000 && detached_ctx) {
        ValkeyModuleCallReply *rep = nested_config_set_mode == 3
            ? ValkeyModule_Call(detached_ctx, "CONFIG", "ccc", "SET", "requirepass", "bar")
            : nested_config_set_mode == 4
            ? ValkeyModule_Call(detached_ctx, "SCRIPT", "c", "FLUSH")
            : ValkeyModule_Call(detached_ctx, "CONFIG", "ccc", "SET", "lua-enable-insecure-api", "yes");
        if (rep && ValkeyModule_CallReplyType(rep) != VALKEYMODULE_REPLY_ERROR) nested_config_set_calls++;
        if (rep) ValkeyModule_FreeCallReply(rep);
    }
    return VALKEYMODULE_OK;
}

static void forkChildCallback(ValkeyModuleCtx *ctx, ValkeyModuleEvent e, uint64_t sub, void *data) {
    VALKEYMODULE_NOT_USED(e);
    VALKEYMODULE_NOT_USED(data);
    if (nested_config_set_mode == 2 && sub == VALKEYMODULE_SUBEVENT_FORK_CHILD_BORN) nestedFailingConfigSet(ctx);
}

int nestedConfigSetCommand(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    if (argc != 2) return ValkeyModule_WrongArity(ctx);
    long long mode;
    if (ValkeyModule_StringToLongLong(argv[1], &mode) != VALKEYMODULE_OK) return ValkeyModule_ReplyWithError(ctx, "ERR bad mode");
    nested_config_set_mode = (int)mode;
    long long calls = nested_config_set_calls;
    nested_config_set_calls = 0;
    /* Reply with the number of failed nested CONFIG SETs since the last call. */
    return ValkeyModule_ReplyWithLongLong(ctx, calls);
}

int setUnsignedNumericConfigCommand(const char *name, unsigned long long new, void *privdata, ValkeyModuleString **err) {
    VALKEYMODULE_NOT_USED(name);
    VALKEYMODULE_NOT_USED(err);
    *(unsigned long long *)privdata = new;
    return VALKEYMODULE_OK;
}

ValkeyModuleString *getStringConfigCommand(const char *name, void *privdata) {
    VALKEYMODULE_NOT_USED(name);
    VALKEYMODULE_NOT_USED(privdata);
    return strval;
}
int setStringConfigCommand(const char *name, ValkeyModuleString *new, void *privdata, ValkeyModuleString **err) {
    VALKEYMODULE_NOT_USED(name);
    VALKEYMODULE_NOT_USED(err);
    VALKEYMODULE_NOT_USED(privdata);
    size_t len;
    if (!strcasecmp(ValkeyModule_StringPtrLen(new, &len), "rejectisfreed")) {
        *err = ValkeyModule_CreateString(NULL, "Cannot set string to 'rejectisfreed'", 36);
        return VALKEYMODULE_ERR;
    }
    if (strval) ValkeyModule_FreeString(NULL, strval);
    ValkeyModule_RetainString(NULL, new);
    strval = new;
    return VALKEYMODULE_OK;
}

int getEnumConfigCommand(const char *name, void *privdata) {
    VALKEYMODULE_NOT_USED(name);
    VALKEYMODULE_NOT_USED(privdata);
    return enumval;
}

int setEnumConfigCommand(const char *name, int val, void *privdata, ValkeyModuleString **err) {
    VALKEYMODULE_NOT_USED(name);
    VALKEYMODULE_NOT_USED(err);
    VALKEYMODULE_NOT_USED(privdata);
    enumval = val;
    return VALKEYMODULE_OK;
}

int getFlagsConfigCommand(const char *name, void *privdata) {
    VALKEYMODULE_NOT_USED(name);
    VALKEYMODULE_NOT_USED(privdata);
    return flagsval;
}

int setFlagsConfigCommand(const char *name, int val, void *privdata, ValkeyModuleString **err) {
    VALKEYMODULE_NOT_USED(name);
    VALKEYMODULE_NOT_USED(err);
    VALKEYMODULE_NOT_USED(privdata);
    flagsval = val;
    return VALKEYMODULE_OK;
}

static long long bool_apply_calls = 0;
int boolApplyFunc(ValkeyModuleCtx *ctx, void *privdata, ValkeyModuleString **err) {
    bool_apply_calls++;
    VALKEYMODULE_NOT_USED(privdata);
    if (nested_set_on_fail == 6 && !mutable_bool_val) {
        /* A deeper CONFIG SET requirepass that succeeds, then this apply fails. */
        ValkeyModuleCtx *dctx = ValkeyModule_GetDetachedThreadSafeContext(ctx);
        ValkeyModuleCallReply *rep = ValkeyModule_Call(dctx, "CONFIG", "ccc", "SET", "requirepass", "deeppass");
        if (rep) ValkeyModule_FreeCallReply(rep);
        ValkeyModule_FreeThreadSafeContext(dctx);
        *err = ValkeyModule_CreateString(NULL, "Deep apply failed.", 18);
        return VALKEYMODULE_ERR;
    }
    if (nested_set_on_fail == 7 && !mutable_bool_val) {
        /* Rebuild the Lua engine with the pending value, then fail. */
        ValkeyModuleCtx *dctx = ValkeyModule_GetDetachedThreadSafeContext(ctx);
        ValkeyModuleCallReply *rep = ValkeyModule_Call(dctx, "SCRIPT", "c", "FLUSH");
        if (rep) ValkeyModule_FreeCallReply(rep);
        ValkeyModule_FreeThreadSafeContext(dctx);
        *err = ValkeyModule_CreateString(NULL, "Deep apply failed.", 18);
        return VALKEYMODULE_ERR;
    }
    if (mutable_bool_val && immutable_bool_val) {
        *err = ValkeyModule_CreateString(NULL, "Bool configs cannot both be yes.", 32);
        return VALKEYMODULE_ERR;
    }
    return VALKEYMODULE_OK;
}

static long long longlong_apply_calls = 0;
int longlongApplyFunc(ValkeyModuleCtx *ctx, void *privdata, ValkeyModuleString **err) {
    VALKEYMODULE_NOT_USED(privdata);
    longlong_apply_calls++;
    if (longval == memval) {
        if (nested_set_on_fail) {
            /* Run a CONFIG SET nested in this apply before failing it. */
            ValkeyModuleCtx *dctx = ValkeyModule_GetDetachedThreadSafeContext(ctx);
            ValkeyModuleCallReply *rep;
            if (nested_set_on_fail == 2) {
                /* Leave the Lua engine reset to insecure, then fail the outer command. */
                rep = ValkeyModule_Call(dctx, "CONFIG", "ccc", "SET", "lua-enable-insecure-api", "no");
                if (rep) ValkeyModule_FreeCallReply(rep);
                rep = ValkeyModule_Call(dctx, "CONFIG", "ccc", "SET", "lua-enable-insecure-api", "yes");
            } else if (nested_set_on_fail == 3) {
                /* Reset the Lua engine while the new config value is set but not committed. */
                rep = ValkeyModule_Call(dctx, "SCRIPT", "c", "FLUSH");
            } else if (nested_set_on_fail == 6) {
                /* A nested CONFIG SET requirepass whose module apply runs a deeper CONFIG SET, then fails. */
                rep = ValkeyModule_Call(dctx, "CONFIG", "ccccc", "SET", "requirepass", "bar", "moduleconfigs.mutable_bool", "no");
            } else if (nested_set_on_fail == 7) {
                /* A nested CONFIG SET of requirepass and the Lua API whose module apply only changes the Lua state. */
                rep = ValkeyModule_Call(dctx, "CONFIG", "ccccccc", "SET", "requirepass", "inner",
                                        "lua-enable-insecure-api", "yes", "moduleconfigs.mutable_bool", "no");
            } else if (nested_set_on_fail == 5) {
                /* A nested CONFIG SET requirepass that fails in its apply phase. */
                rep = ValkeyModule_Call(dctx, "CONFIG", "ccccc", "SET", "requirepass", "bar", "locale-collate", "__invalid_locale__");
            } else if (nested_set_on_fail == 8) {
                /* A nested CONFIG SET of the Lua API that fails in its apply phase. */
                rep = ValkeyModule_Call(dctx, "CONFIG", "ccccc", "SET", "lua-enable-insecure-api", "no", "locale-collate", "__invalid_locale__");
            } else if (nested_set_on_fail == 9) {
                /* A nested CONFIG SET requirepass that succeeds. */
                rep = ValkeyModule_Call(dctx, "CONFIG", "ccc", "SET", "requirepass", "bar");
            } else if (nested_set_on_fail == 10) {
                /* A nested CONFIG SET requirepass that fails in its set phase. */
                rep = ValkeyModule_Call(dctx, "CONFIG", "ccccc", "SET", "requirepass", "bar", "maxmemory-policy", "bogus");
            } else {
                rep = ValkeyModule_Call(dctx, "CONFIG", "ccc", "SET", "maxmemory-clients", "0");
            }
            if (rep) ValkeyModule_FreeCallReply(rep);
            ValkeyModule_FreeThreadSafeContext(dctx);
        }
        /* Build the default user's cached ACL string inside the apply, as ACL LIST would. */
        ValkeyModuleString *name = ValkeyModule_CreateString(NULL, "default", 7);
        ValkeyModuleUser *user = ValkeyModule_GetModuleUserFromUserName(name);
        if (user) {
            ValkeyModule_FreeString(NULL, ValkeyModule_GetModuleUserACLString(user));
            ValkeyModule_FreeModuleUser(user);
        }
        ValkeyModule_FreeString(NULL, name);
        *err = ValkeyModule_CreateString(NULL, "These configs cannot equal each other.", 38);
        return VALKEYMODULE_ERR;
    }
    return VALKEYMODULE_OK;
}

int unsignedlonglongApplyFunc(ValkeyModuleCtx *ctx, void *privdata, ValkeyModuleString **err) {
    VALKEYMODULE_NOT_USED(ctx);
    VALKEYMODULE_NOT_USED(privdata);
    if (mutable_ull_val == immutable_ull_val) {
        *err = ValkeyModule_CreateString(NULL, "These configs cannot equal each other.", 38);
        return VALKEYMODULE_ERR;
    }
    return VALKEYMODULE_OK;
}

int setNestedOnFail(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    if (argc != 2) return ValkeyModule_WrongArity(ctx);
    long long v;
    if (ValkeyModule_StringToLongLong(argv[1], &v) != VALKEYMODULE_OK) return ValkeyModule_ReplyWithError(ctx, "ERR invalid value");
    nested_set_on_fail = (int)v;
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

int registerBlockCheck(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    VALKEYMODULE_NOT_USED(argv);
    VALKEYMODULE_NOT_USED(argc);
    int response_ok = 0;
    int result = ValkeyModule_RegisterBoolConfig(ctx, "mutable_bool", 1, VALKEYMODULE_CONFIG_DEFAULT, getBoolConfigCommand, setBoolConfigCommand, boolApplyFunc, &mutable_bool_val);
    response_ok |= (result == VALKEYMODULE_OK);

    result = ValkeyModule_RegisterStringConfig(ctx, "string", "secret password", VALKEYMODULE_CONFIG_DEFAULT, getStringConfigCommand, setStringConfigCommand, NULL, NULL);
    response_ok |= (result == VALKEYMODULE_OK);

    const char *enum_vals[] = {"none", "five", "one", "two", "four"};
    const int int_vals[] = {0, 5, 1, 2, 4};
    result = ValkeyModule_RegisterEnumConfig(ctx, "enum", 1, VALKEYMODULE_CONFIG_DEFAULT, enum_vals, int_vals, 5, getEnumConfigCommand, setEnumConfigCommand, NULL, NULL);
    response_ok |= (result == VALKEYMODULE_OK);

    result = ValkeyModule_RegisterNumericConfig(ctx, "numeric", -1, VALKEYMODULE_CONFIG_DEFAULT, -5, 2000, getNumericConfigCommand, setNumericConfigCommand, longlongApplyFunc, &longval);
    response_ok |= (result == VALKEYMODULE_OK);
    
    result = ValkeyModule_RegisterUnsignedNumericConfig(ctx, "unsigned_numeric", 1, VALKEYMODULE_CONFIG_DEFAULT | VALKEYMODULE_CONFIG_UNSIGNED, 0, LLONG_MAX * 1ULL + 1000, getUnsignedNumericConfigCommand, setUnsignedNumericConfigCommand, unsignedlonglongApplyFunc, &mutable_ull_val);
    response_ok |= (result == VALKEYMODULE_OK);

    result = ValkeyModule_LoadConfigs(ctx);
    response_ok |= (result == VALKEYMODULE_OK);
    
    /* This validates that it's not possible to register/load configs outside OnLoad,
     * thus returns an error if they succeed. */
    if (response_ok) {
        ValkeyModule_ReplyWithError(ctx, "UNEXPECTEDOK");
    } else {
        ValkeyModule_ReplyWithSimpleString(ctx, "OK");
    }
    return VALKEYMODULE_OK;
}

int boolApplyCalls(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    VALKEYMODULE_NOT_USED(argv);
    VALKEYMODULE_NOT_USED(argc);
    return ValkeyModule_ReplyWithLongLong(ctx, bool_apply_calls);
}

int longlongApplyCalls(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    VALKEYMODULE_NOT_USED(argv);
    VALKEYMODULE_NOT_USED(argc);
    return ValkeyModule_ReplyWithLongLong(ctx, longlong_apply_calls);
}

int ValkeyModule_OnLoad(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    VALKEYMODULE_NOT_USED(argv);
    VALKEYMODULE_NOT_USED(argc);

    if (ValkeyModule_Init(ctx, "moduleconfigs", 1, VALKEYMODULE_APIVER_1) == VALKEYMODULE_ERR) return VALKEYMODULE_ERR;

    if (ValkeyModule_RegisterBoolConfig(ctx, "mutable_bool", 1, VALKEYMODULE_CONFIG_DEFAULT, getBoolConfigCommand, setBoolConfigCommand, boolApplyFunc, &mutable_bool_val) == VALKEYMODULE_ERR) {
        return VALKEYMODULE_ERR;
    }
    /* Immutable config here. */
    if (ValkeyModule_RegisterBoolConfig(ctx, "immutable_bool", 0, VALKEYMODULE_CONFIG_IMMUTABLE, getBoolConfigCommand, setBoolConfigCommand, boolApplyFunc, &immutable_bool_val) == VALKEYMODULE_ERR) {
        return VALKEYMODULE_ERR;
    }
    if (ValkeyModule_RegisterStringConfig(ctx, "string", "secret password", VALKEYMODULE_CONFIG_DEFAULT, getStringConfigCommand, setStringConfigCommand, NULL, NULL) == VALKEYMODULE_ERR) {
        return VALKEYMODULE_ERR;
    }

    /* On the stack to make sure we're copying them. */
    const char *enum_vals[] = {"none", "five", "one", "two", "four"};
    const int int_vals[] = {0, 5, 1, 2, 4};

    if (ValkeyModule_RegisterEnumConfig(ctx, "enum", 1, VALKEYMODULE_CONFIG_DEFAULT, enum_vals, int_vals, 5, getEnumConfigCommand, setEnumConfigCommand, NULL, NULL) == VALKEYMODULE_ERR) {
        return VALKEYMODULE_ERR;
    }
    if (ValkeyModule_RegisterEnumConfig(ctx, "flags", 3, VALKEYMODULE_CONFIG_DEFAULT | VALKEYMODULE_CONFIG_BITFLAGS, enum_vals, int_vals, 5, getFlagsConfigCommand, setFlagsConfigCommand, NULL, NULL) == VALKEYMODULE_ERR) {
        return VALKEYMODULE_ERR;
    }
    /* Memory config here. */
    if (ValkeyModule_RegisterNumericConfig(ctx, "memory_numeric", 1024, VALKEYMODULE_CONFIG_DEFAULT | VALKEYMODULE_CONFIG_MEMORY, 0, 3000000, getNumericConfigCommand, setNumericConfigCommand, longlongApplyFunc, &memval) == VALKEYMODULE_ERR) {
        return VALKEYMODULE_ERR;
    }
    if (ValkeyModule_RegisterNumericConfig(ctx, "numeric", -1, VALKEYMODULE_CONFIG_DEFAULT, -5, 2000, getNumericConfigCommand, setNumericConfigCommand, longlongApplyFunc, &longval) == VALKEYMODULE_ERR) {
        return VALKEYMODULE_ERR;
    }
    if (ValkeyModule_RegisterUnsignedNumericConfig(ctx, "unsigned_numeric", 1, VALKEYMODULE_CONFIG_DEFAULT | VALKEYMODULE_CONFIG_UNSIGNED, 0, LLONG_MAX * 1ULL + 1000, getUnsignedNumericConfigCommand, setUnsignedNumericConfigCommand, NULL, &mutable_ull_val) == VALKEYMODULE_ERR) {
        return VALKEYMODULE_ERR;
    }
    size_t len;
    if (argc && !strcasecmp(ValkeyModule_StringPtrLen(argv[0], &len), "noload")) {
        return VALKEYMODULE_OK;
    } else if (ValkeyModule_LoadConfigs(ctx) == VALKEYMODULE_ERR) {
        if (strval) {
            ValkeyModule_FreeString(ctx, strval);
            strval = NULL;
        }
        return VALKEYMODULE_ERR;
    }
    /* Creates a command which registers configs outside OnLoad() function. */
    if (ValkeyModule_CreateCommand(ctx,"block.register.configs.outside.onload", registerBlockCheck, "write", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;
    if (ValkeyModule_CreateCommand(ctx, "moduleconfigs.bool_apply_calls", boolApplyCalls, "", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;
    if (ValkeyModule_CreateCommand(ctx, "moduleconfigs.longlong_apply_calls", longlongApplyCalls, "", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;
    if (ValkeyModule_CreateCommand(ctx, "moduleconfigs.nested_set_on_fail", setNestedOnFail, "", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;
    if (ValkeyModule_CreateCommand(ctx, "moduleconfigs.nested_config_set", nestedConfigSetCommand, "", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;
    if (ValkeyModule_SubscribeToServerEvent(ctx, ValkeyModuleEvent_ForkChild, forkChildCallback) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;
    detached_ctx = ValkeyModule_GetDetachedThreadSafeContext(ctx);
  
    return VALKEYMODULE_OK;
}

int ValkeyModule_OnUnload(ValkeyModuleCtx *ctx) {
    VALKEYMODULE_NOT_USED(ctx);
    if (detached_ctx) {
        ValkeyModule_FreeThreadSafeContext(detached_ctx);
        detached_ctx = NULL;
    }
    if (strval) {
        ValkeyModule_FreeString(ctx, strval);
        strval = NULL;
    }
    return VALKEYMODULE_OK;
}
