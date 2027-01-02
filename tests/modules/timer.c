
#include "valkeymodule.h"
#include <string.h>

typedef struct {
    ValkeyModuleTimerID id;
    ValkeyModuleString *keyname;
} selfstopTimerData;

static void timer_callback(ValkeyModuleCtx *ctx, void *data)
{
    ValkeyModuleString *keyname = data;
    ValkeyModuleCallReply *reply;

    reply = ValkeyModule_Call(ctx, "INCR", "s", keyname);
    if (reply != NULL)
        ValkeyModule_FreeCallReply(reply);
    ValkeyModule_FreeString(ctx, keyname);
}

/* Stops the currently firing timer from inside its own callback.
 * This used to double-free the ValkeyModuleTimer in moduleTimerHandler(). */
static void selfstop_timer_callback(ValkeyModuleCtx *ctx, void *data)
{
    selfstopTimerData *d = data;
    ValkeyModuleCallReply *reply;
    void *timer_data = NULL;

    ValkeyModule_Assert(ValkeyModule_StopTimer(ctx, d->id, &timer_data) == VALKEYMODULE_OK);
    ValkeyModule_Assert(timer_data == d);

    reply = ValkeyModule_Call(ctx, "INCR", "s", d->keyname);
    if (reply != NULL)
        ValkeyModule_FreeCallReply(reply);
    ValkeyModule_FreeString(ctx, d->keyname);
    ValkeyModule_Free(d);
}

int test_createtimer(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc)
{
    if (argc != 3) {
        ValkeyModule_WrongArity(ctx);
        return VALKEYMODULE_OK;
    }

    long long period;
    if (ValkeyModule_StringToLongLong(argv[1], &period) == VALKEYMODULE_ERR) {
        ValkeyModule_ReplyWithError(ctx, "Invalid time specified.");
        return VALKEYMODULE_OK;
    }

    ValkeyModuleString *keyname = argv[2];
    ValkeyModule_RetainString(ctx, keyname);

    ValkeyModuleTimerID id = ValkeyModule_CreateTimer(ctx, period, timer_callback, keyname);
    ValkeyModule_ReplyWithLongLong(ctx, id);

    return VALKEYMODULE_OK;
}

int test_gettimer(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc)
{
    if (argc != 2) {
        ValkeyModule_WrongArity(ctx);
        return VALKEYMODULE_OK;
    }

    long long id;
    if (ValkeyModule_StringToLongLong(argv[1], &id) == VALKEYMODULE_ERR) {
        ValkeyModule_ReplyWithError(ctx, "Invalid id specified.");
        return VALKEYMODULE_OK;
    }

    uint64_t remaining;
    ValkeyModuleString *keyname;
    if (ValkeyModule_GetTimerInfo(ctx, id, &remaining, (void **)&keyname) == VALKEYMODULE_ERR) {
        ValkeyModule_ReplyWithNull(ctx);
    } else {
        ValkeyModule_ReplyWithArray(ctx, 2);
        ValkeyModule_ReplyWithString(ctx, keyname);
        ValkeyModule_ReplyWithLongLong(ctx, remaining);
    }

    return VALKEYMODULE_OK;
}

int test_stoptimer(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc)
{
    if (argc != 2) {
        ValkeyModule_WrongArity(ctx);
        return VALKEYMODULE_OK;
    }

    long long id;
    if (ValkeyModule_StringToLongLong(argv[1], &id) == VALKEYMODULE_ERR) {
        ValkeyModule_ReplyWithError(ctx, "Invalid id specified.");
        return VALKEYMODULE_OK;
    }

    int ret = 0;
    ValkeyModuleString *keyname;
    if (ValkeyModule_StopTimer(ctx, id, (void **) &keyname) == VALKEYMODULE_OK) {
        ValkeyModule_FreeString(ctx, keyname);
        ret = 1;
    }

    ValkeyModule_ReplyWithLongLong(ctx, ret);
    return VALKEYMODULE_OK;
}

int test_selfstoptimer(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc)
{
    if (argc != 3) {
        ValkeyModule_WrongArity(ctx);
        return VALKEYMODULE_OK;
    }

    long long period;
    if (ValkeyModule_StringToLongLong(argv[1], &period) == VALKEYMODULE_ERR) {
        ValkeyModule_ReplyWithError(ctx, "Invalid time specified.");
        return VALKEYMODULE_OK;
    }

    ValkeyModuleString *keyname = argv[2];
    ValkeyModule_RetainString(ctx, keyname);

    selfstopTimerData *d = ValkeyModule_Alloc(sizeof(*d));
    d->keyname = keyname;
    d->id = ValkeyModule_CreateTimer(ctx, period, selfstop_timer_callback, d);
    ValkeyModule_ReplyWithLongLong(ctx, d->id);

    return VALKEYMODULE_OK;
}


/* Writes or deletes <count> keys (<prefix>0..<prefix><count-1>) through the key API
 * from a timer callback, replicating each write directly instead of executing a
 * client command.  Keys that are currently in use by a forkless sync make
 * ValkeyModule_OpenKey(WRITE) return NULL, so the timer reschedules itself and
 * retries the remaining keys. */
#define TIMERWRITE_SET 0
#define TIMERWRITE_DELETE 1
#define TIMERWRITE_INCR 2
#define TIMERWRITE_MSET 3

typedef struct {
    ValkeyModuleString *prefix;
    ValkeyModuleString *value;
    long long period;
    long long count;
    long long remaining;
    int mode;
    unsigned char *done;
} timerWriteData;

static long long timerwrite_done = 0;
static long long timerwrite_written = 0;

static void timerwrite_callback(ValkeyModuleCtx *ctx, void *data)
{
    timerWriteData *d = data;
    size_t prefix_len;
    const char *prefix = ValkeyModule_StringPtrLen(d->prefix, &prefix_len);

    for (long long i = 0; i < d->count; i++) {
        if (d->done[i]) continue;

        if (d->mode == TIMERWRITE_MSET && i + 1 < d->count) {
            if (d->done[i + 1]) continue;
            ValkeyModuleString *key1 = ValkeyModule_CreateStringPrintf(ctx, "%.*s%lld", (int)prefix_len, prefix, i);
            ValkeyModuleString *key2 = ValkeyModule_CreateStringPrintf(ctx, "%.*s%lld", (int)prefix_len, prefix, i + 1);
            ValkeyModuleKey *k1 = ValkeyModule_OpenKey(ctx, key1, VALKEYMODULE_WRITE);
            ValkeyModuleKey *k2 = k1 ? ValkeyModule_OpenKey(ctx, key2, VALKEYMODULE_WRITE) : NULL;
            if (k1 && k2) {
                ValkeyModule_StringSet(k1, d->value);
                ValkeyModule_StringSet(k2, d->value);
                ValkeyModule_CloseKey(k1);
                ValkeyModule_CloseKey(k2);
                ValkeyModule_Replicate(ctx, "MSET", "ssss", key1, d->value, key2, d->value);
                d->done[i] = 1;
                d->done[i + 1] = 1;
                d->remaining -= 2;
                timerwrite_written += 2;
            } else {
                if (k1) ValkeyModule_CloseKey(k1);
            }
            ValkeyModule_FreeString(ctx, key1);
            ValkeyModule_FreeString(ctx, key2);
            i++;
            continue;
        }

        ValkeyModuleString *keyname = ValkeyModule_CreateStringPrintf(ctx, "%.*s%lld", (int)prefix_len, prefix, i);
        if (d->mode == TIMERWRITE_DELETE) {
            if (!ValkeyModule_KeyExists(ctx, keyname)) {
                d->done[i] = 1;
                d->remaining--;
                timerwrite_written++;
            } else {
                ValkeyModuleKey *key = ValkeyModule_OpenKey(ctx, keyname, VALKEYMODULE_WRITE);
                if (key) {
                    ValkeyModule_DeleteKey(key);
                    ValkeyModule_CloseKey(key);
                    ValkeyModule_Replicate(ctx, "DEL", "s", keyname);
                    d->done[i] = 1;
                    d->remaining--;
                    timerwrite_written++;
                }
            }
        } else {
            ValkeyModuleKey *key = ValkeyModule_OpenKey(ctx, keyname, VALKEYMODULE_WRITE);
            if (key) {
                ValkeyModule_StringSet(key, d->value);
                ValkeyModule_CloseKey(key);
                if (d->mode == TIMERWRITE_INCR)
                    ValkeyModule_Replicate(ctx, "INCR", "s", keyname);
                else
                    ValkeyModule_Replicate(ctx, "SET", "ss", keyname, d->value);
                d->done[i] = 1;
                d->remaining--;
                timerwrite_written++;
            }
        }
        ValkeyModule_FreeString(ctx, keyname);
    }

    if (d->remaining == 0) {
        timerwrite_done = 1;
        ValkeyModule_FreeString(NULL, d->prefix);
        if (d->value) ValkeyModule_FreeString(NULL, d->value);
        ValkeyModule_Free(d->done);
        ValkeyModule_Free(d);
        return;
    }
    ValkeyModule_CreateTimer(ctx, d->period, timerwrite_callback, d);
}

/* test.createtimerwrite <period-ms> <prefix> <count> <value> */
int test_createtimerwrite(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc)
{
    if (argc != 5) {
        ValkeyModule_WrongArity(ctx);
        return VALKEYMODULE_OK;
    }

    long long period, count;
    if (ValkeyModule_StringToLongLong(argv[1], &period) == VALKEYMODULE_ERR ||
        ValkeyModule_StringToLongLong(argv[3], &count) == VALKEYMODULE_ERR ||
        count < 0) {
        ValkeyModule_ReplyWithError(ctx, "Invalid argument.");
        return VALKEYMODULE_OK;
    }

    timerWriteData *d = ValkeyModule_Alloc(sizeof(*d));
    d->prefix = ValkeyModule_CreateStringFromString(NULL, argv[2]);
    d->value = ValkeyModule_CreateStringFromString(NULL, argv[4]);
    d->period = period;
    d->count = count;
    d->remaining = count;
    d->mode = TIMERWRITE_SET;
    d->done = ValkeyModule_Alloc(count ? count : 1);
    for (long long i = 0; i < count; i++) d->done[i] = 0;
    timerwrite_done = (count == 0);
    timerwrite_written = 0;
    ValkeyModule_CreateTimer(ctx, period, timerwrite_callback, d);
    ValkeyModule_ReplyWithSimpleString(ctx, "OK");
    return VALKEYMODULE_OK;
}

/* test.createtimerdelete <period-ms> <prefix> <count> */
int test_createtimerdelete(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc)
{
    if (argc != 4) {
        ValkeyModule_WrongArity(ctx);
        return VALKEYMODULE_OK;
    }

    long long period, count;
    if (ValkeyModule_StringToLongLong(argv[1], &period) == VALKEYMODULE_ERR ||
        ValkeyModule_StringToLongLong(argv[3], &count) == VALKEYMODULE_ERR ||
        count < 0) {
        ValkeyModule_ReplyWithError(ctx, "Invalid argument.");
        return VALKEYMODULE_OK;
    }

    timerWriteData *d = ValkeyModule_Alloc(sizeof(*d));
    d->prefix = ValkeyModule_CreateStringFromString(NULL, argv[2]);
    d->value = NULL;
    d->period = period;
    d->count = count;
    d->remaining = count;
    d->mode = TIMERWRITE_DELETE;
    d->done = ValkeyModule_Alloc(count ? count : 1);
    for (long long i = 0; i < count; i++) d->done[i] = 0;
    timerwrite_done = (count == 0);
    timerwrite_written = 0;
    ValkeyModule_CreateTimer(ctx, period, timerwrite_callback, d);
    ValkeyModule_ReplyWithSimpleString(ctx, "OK");
    return VALKEYMODULE_OK;
}

/* test.createtimerincr <period-ms> <prefix> <count> <value> */
int test_createtimerincr(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc)
{
    if (argc != 5) {
        ValkeyModule_WrongArity(ctx);
        return VALKEYMODULE_OK;
    }

    long long period, count;
    if (ValkeyModule_StringToLongLong(argv[1], &period) == VALKEYMODULE_ERR ||
        ValkeyModule_StringToLongLong(argv[3], &count) == VALKEYMODULE_ERR ||
        count < 0) {
        ValkeyModule_ReplyWithError(ctx, "Invalid argument.");
        return VALKEYMODULE_OK;
    }

    timerWriteData *d = ValkeyModule_Alloc(sizeof(*d));
    d->prefix = ValkeyModule_CreateStringFromString(NULL, argv[2]);
    d->value = ValkeyModule_CreateStringFromString(NULL, argv[4]);
    d->period = period;
    d->count = count;
    d->remaining = count;
    d->mode = TIMERWRITE_INCR;
    d->done = ValkeyModule_Alloc(count ? count : 1);
    for (long long i = 0; i < count; i++) d->done[i] = 0;
    timerwrite_done = (count == 0);
    timerwrite_written = 0;
    ValkeyModule_CreateTimer(ctx, period, timerwrite_callback, d);
    ValkeyModule_ReplyWithSimpleString(ctx, "OK");
    return VALKEYMODULE_OK;
}

/* test.createtimermset <period-ms> <prefix> <count> <value> */
int test_createtimermset(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc)
{
    if (argc != 5) {
        ValkeyModule_WrongArity(ctx);
        return VALKEYMODULE_OK;
    }

    long long period, count;
    if (ValkeyModule_StringToLongLong(argv[1], &period) == VALKEYMODULE_ERR ||
        ValkeyModule_StringToLongLong(argv[3], &count) == VALKEYMODULE_ERR ||
        count < 0 || (count % 2) != 0) {
        ValkeyModule_ReplyWithError(ctx, "Invalid argument.");
        return VALKEYMODULE_OK;
    }

    timerWriteData *d = ValkeyModule_Alloc(sizeof(*d));
    d->prefix = ValkeyModule_CreateStringFromString(NULL, argv[2]);
    d->value = ValkeyModule_CreateStringFromString(NULL, argv[4]);
    d->period = period;
    d->count = count;
    d->remaining = count;
    d->mode = TIMERWRITE_MSET;
    d->done = ValkeyModule_Alloc(count ? count : 1);
    for (long long i = 0; i < count; i++) d->done[i] = 0;
    timerwrite_done = (count == 0);
    timerwrite_written = 0;
    ValkeyModule_CreateTimer(ctx, period, timerwrite_callback, d);
    ValkeyModule_ReplyWithSimpleString(ctx, "OK");
    return VALKEYMODULE_OK;
}

/* test.gettimerwritestats -> [done, written] */
int test_gettimerwritestats(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc)
{
    VALKEYMODULE_NOT_USED(argv);
    if (argc != 1) {
        ValkeyModule_WrongArity(ctx);
        return VALKEYMODULE_OK;
    }
    ValkeyModule_ReplyWithArray(ctx, 2);
    ValkeyModule_ReplyWithLongLong(ctx, timerwrite_done);
    ValkeyModule_ReplyWithLongLong(ctx, timerwrite_written);
    return VALKEYMODULE_OK;
}

/* A keyless module write: it updates module state but names no keys. */
static long long timerbump_done = 0;
static long long timerbump_count = 0;
static long long timerbump_remaining = 0;
static long long timerbump_period = 1;

int test_timerbump(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc)
{
    VALKEYMODULE_NOT_USED(argv);
    if (argc != 1) {
        ValkeyModule_WrongArity(ctx);
        return VALKEYMODULE_OK;
    }
    timerbump_count++;
    ValkeyModule_ReplyWithSimpleString(ctx, "OK");
    return VALKEYMODULE_OK;
}

static void timerbump_callback(ValkeyModuleCtx *ctx, void *data)
{
    VALKEYMODULE_NOT_USED(data);
    timerbump_count++;
    ValkeyModule_Replicate(ctx, "test.timerbump", "");
    timerbump_remaining--;
    if (timerbump_remaining > 0) {
        ValkeyModule_CreateTimer(ctx, timerbump_period, timerbump_callback, NULL);
    } else {
        timerbump_done = 1;
    }
}

/* test.createtimerkeyless <period-ms> <count> */
int test_createtimerkeyless(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc)
{
    if (argc != 3) {
        ValkeyModule_WrongArity(ctx);
        return VALKEYMODULE_OK;
    }

    long long period, count;
    if (ValkeyModule_StringToLongLong(argv[1], &period) == VALKEYMODULE_ERR ||
        ValkeyModule_StringToLongLong(argv[2], &count) == VALKEYMODULE_ERR ||
        count < 0) {
        ValkeyModule_ReplyWithError(ctx, "Invalid argument.");
        return VALKEYMODULE_OK;
    }

    timerbump_period = period;
    timerbump_count = 0;
    timerbump_remaining = count;
    timerbump_done = (count == 0);
    if (count > 0) ValkeyModule_CreateTimer(ctx, period, timerbump_callback, NULL);
    ValkeyModule_ReplyWithSimpleString(ctx, "OK");
    return VALKEYMODULE_OK;
}

/* test.gettimerbumpstats -> [done, count] */
int test_gettimerbumpstats(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc)
{
    VALKEYMODULE_NOT_USED(argv);
    if (argc != 1) {
        ValkeyModule_WrongArity(ctx);
        return VALKEYMODULE_OK;
    }
    ValkeyModule_ReplyWithArray(ctx, 2);
    ValkeyModule_ReplyWithLongLong(ctx, timerbump_done);
    ValkeyModule_ReplyWithLongLong(ctx, timerbump_count);
    return VALKEYMODULE_OK;
}

int ValkeyModule_OnLoad(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    if (ValkeyModule_Init(ctx,"timer",1,VALKEYMODULE_APIVER_1)== VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (argc == 1 && !strcmp(ValkeyModule_StringPtrLen(argv[0], NULL), "handle-forkless"))
        ValkeyModule_SetModuleOptions(ctx, VALKEYMODULE_OPTIONS_HANDLE_FORKLESS);

    if (ValkeyModule_CreateCommand(ctx,"test.createtimer", test_createtimer,"",0,0,0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;
    if (ValkeyModule_CreateCommand(ctx,"test.gettimer", test_gettimer,"",0,0,0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;
    if (ValkeyModule_CreateCommand(ctx,"test.stoptimer", test_stoptimer,"",0,0,0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;
    if (ValkeyModule_CreateCommand(ctx,"test.selfstoptimer", test_selfstoptimer,"",0,0,0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;
    if (ValkeyModule_CreateCommand(ctx,"test.createtimerwrite", test_createtimerwrite,"",0,0,0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;
    if (ValkeyModule_CreateCommand(ctx,"test.createtimerdelete", test_createtimerdelete,"",0,0,0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;
    if (ValkeyModule_CreateCommand(ctx,"test.createtimerincr", test_createtimerincr,"",0,0,0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;
    if (ValkeyModule_CreateCommand(ctx,"test.createtimermset", test_createtimermset,"",0,0,0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;
    if (ValkeyModule_CreateCommand(ctx,"test.gettimerwritestats", test_gettimerwritestats,"",0,0,0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;
    if (ValkeyModule_CreateCommand(ctx,"test.createtimerkeyless", test_createtimerkeyless,"",0,0,0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;
    if (ValkeyModule_CreateCommand(ctx,"test.gettimerbumpstats", test_gettimerbumpstats,"",0,0,0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;
    if (ValkeyModule_CreateCommand(ctx,"test.timerbump", test_timerbump,"write",0,0,0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    return VALKEYMODULE_OK;
}
