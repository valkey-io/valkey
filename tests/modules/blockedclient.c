/* define macros for having usleep */
#define _BSD_SOURCE
#define _DEFAULT_SOURCE
#include <string.h>
#include <unistd.h>

#include "valkeymodule.h"
#include <assert.h>
#include <stdio.h>
#include <pthread.h>
#include <strings.h>
#include <errno.h>
#include <stdatomic.h>

#define UNUSED(V) ((void) V)

/* Forward declarations of module API functions not publicly exposed */
extern int moduleCallArgv(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc, int flags, const ValkeyModuleReplyHandlers *resp_handlers, void *reply_ctx);
extern int VM_CallArgvAbort(ValkeyModuleCallArgvBlockedHandle *handle);
extern int VM_ReplyRaw(ValkeyModuleCtx *ctx, const char *proto, size_t proto_len);
#define ValkeyModule_CallArgv moduleCallArgv
#define ValkeyModule_CallArgvAbort VM_CallArgvAbort
#define ValkeyModule_ReplyRaw VM_ReplyRaw

/* used to test processing events during slow bg operation
 * accessed in main thread via yield */
static int g_slow_bg_operation = 0;
static _Atomic int g_is_in_slow_bg_operation = 0;
/* set while slow_fg_command runs, on the main thread or on another thread */
static _Atomic int g_is_in_slow_fg_command = 0;

void *sub_worker(void *arg) {
    // Get module context
    ValkeyModuleCtx *ctx = (ValkeyModuleCtx *)arg;

    // Try acquiring GIL
    int res = ValkeyModule_ThreadSafeContextTryLock(ctx);

    // GIL is already taken by the calling thread expecting to fail.
    assert(res != VALKEYMODULE_OK);

    return NULL;
}

void *worker(void *arg) {
    // Retrieve blocked client
    ValkeyModuleBlockedClient *bc = (ValkeyModuleBlockedClient *)arg;

    // Get module context
    ValkeyModuleCtx *ctx = ValkeyModule_GetThreadSafeContext(bc);

    // Acquire GIL
    ValkeyModule_ThreadSafeContextLock(ctx);

    // Create another thread which will try to acquire the GIL
    pthread_t tid;
    int res = pthread_create(&tid, NULL, sub_worker, ctx);
    assert(res == 0);

    // Wait for thread
    pthread_join(tid, NULL);

    // Release GIL
    ValkeyModule_ThreadSafeContextUnlock(ctx);

    // Reply to client
    ValkeyModule_ReplyWithSimpleString(ctx, "OK");

    // Unblock client
    ValkeyModule_UnblockClient(bc, NULL);

    // Free the module context
    ValkeyModule_FreeThreadSafeContext(ctx);

    return NULL;
}

int acquire_gil(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc)
{
    UNUSED(argv);
    UNUSED(argc);

    int flags = ValkeyModule_GetContextFlags(ctx);
    int allFlags = ValkeyModule_GetContextFlagsAll();
    if ((allFlags & VALKEYMODULE_CTX_FLAGS_MULTI) &&
        (flags & VALKEYMODULE_CTX_FLAGS_MULTI)) {
        ValkeyModule_ReplyWithSimpleString(ctx, "Blocked client is not supported inside multi");
        return VALKEYMODULE_OK;
    }

    if ((allFlags & VALKEYMODULE_CTX_FLAGS_DENY_BLOCKING) &&
        (flags & VALKEYMODULE_CTX_FLAGS_DENY_BLOCKING)) {
        ValkeyModule_ReplyWithSimpleString(ctx, "Blocked client is not allowed");
        return VALKEYMODULE_OK;
    }

    /* This command handler tries to acquire the GIL twice
     * once in the worker thread using "ValkeyModule_ThreadSafeContextLock"
     * second in the sub-worker thread
     * using "ValkeyModule_ThreadSafeContextTryLock"
     * as the GIL is already locked. */
    ValkeyModuleBlockedClient *bc = ValkeyModule_BlockClient(ctx, NULL, NULL, NULL, 0);

    pthread_t tid;
    int res = pthread_create(&tid, NULL, worker, bc);
    assert(res == 0);

    return VALKEYMODULE_OK;
}

/* Misuses the API: the postponed length is never set. The thread safe context
 * is kept until postponed_unmatched_free, after the client was unblocked. */
static ValkeyModuleCtx *postponed_unmatched_ctx = NULL;

void *postponed_unmatched_worker(void *arg) {
    ValkeyModuleBlockedClient *bc = arg;
    postponed_unmatched_ctx = ValkeyModule_GetThreadSafeContext(bc);
    ValkeyModule_ReplyWithArray(postponed_unmatched_ctx, VALKEYMODULE_POSTPONED_LEN);
    ValkeyModule_UnblockClient(bc, NULL);
    return NULL;
}

int postponed_unmatched_thread(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    UNUSED(argv);
    UNUSED(argc);

    ValkeyModuleBlockedClient *bc = ValkeyModule_BlockClient(ctx, NULL, NULL, NULL, 0);

    pthread_t tid;
    int res = pthread_create(&tid, NULL, postponed_unmatched_worker, bc);
    assert(res == 0);
    pthread_detach(tid);

    return VALKEYMODULE_OK;
}

int postponed_unmatched_free(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    UNUSED(argv);
    UNUSED(argc);

    ValkeyModule_FreeThreadSafeContext(postponed_unmatched_ctx);
    postponed_unmatched_ctx = NULL;
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

/* Replies and returns 1 if the command runs inside MULTI or the context denies blocking. */
static int reply_if_blocking_denied(ValkeyModuleCtx *ctx) {
    int flags = ValkeyModule_GetContextFlags(ctx);
    int allFlags = ValkeyModule_GetContextFlagsAll();
    if ((allFlags & VALKEYMODULE_CTX_FLAGS_MULTI) && (flags & VALKEYMODULE_CTX_FLAGS_MULTI)) {
        ValkeyModule_ReplyWithSimpleString(ctx, "Blocked client is not supported inside multi");
        return 1;
    }
    if ((allFlags & VALKEYMODULE_CTX_FLAGS_DENY_BLOCKING) && (flags & VALKEYMODULE_CTX_FLAGS_DENY_BLOCKING)) {
        ValkeyModule_ReplyWithSimpleString(ctx, "Blocked client is not allowed");
        return 1;
    }
    return 0;
}

/* Progress of the thread of trylock_gil_thread or lock_after_slow: 1 when it
 * is about to lock or waits for a slow operation, plus the number of TryLock
 * calls that failed with EBUSY. The thread sets it back to 0 before it unblocks
 * its client. */
static _Atomic long long g_gil_thread_progress = 0;

/* Set while the thread of yield_race is in its slow operation. */
static _Atomic int g_race_in_slow = 0;
/* Counts the starts of the slow operations of yield_race and slow_fg_command.
 * A thread that waits for a start compares it with the value it saw before,
 * so it cannot miss a start, however late it runs. */
static _Atomic long long g_slow_epoch = 0;

typedef struct {
    ValkeyModuleCtx *ctx;
    long long ms;
} RaceSlowArgs;

/* Thread A of yield_race: locks a thread safe context and yields for a fixed
 * time. It ends on its own, so no client command has to stop it. */
static void *race_slow_worker(void *arg) {
    RaceSlowArgs *a = arg;
    ValkeyModuleCtx *ctx = a->ctx;
    uint64_t limit = (uint64_t)a->ms * 1000;
    ValkeyModule_Free(a);
    ValkeyModule_ThreadSafeContextLock(ctx);
    g_race_in_slow = 1;
    g_slow_epoch++;
    uint64_t start = ValkeyModule_MonotonicMicroseconds();
    while (ValkeyModule_MonotonicMicroseconds() - start < limit) {
        ValkeyModule_Yield(ctx, VALKEYMODULE_YIELD_FLAG_CLIENTS, "Slow module operation");
        usleep(1000);
    }
    g_race_in_slow = 0;
    ValkeyModule_ThreadSafeContextUnlock(ctx);
    ValkeyModule_FreeThreadSafeContext(ctx);
    return NULL;
}

typedef struct {
    ValkeyModuleBlockedClient *bc;
    int trylock;
    long long epoch;    /* g_slow_epoch before the slow operation started */
    int has_slow;       /* 1: slow_tid is thread A of yield_race */
    pthread_t slow_tid;
} RaceWaiterArgs;

/* Thread B: waits, holding no lock, until thread A of yield_race or a
 * slow_fg_command on another thread starts its slow operation. Then it locks a
 * thread safe context. Replies with an error if it got the lock during that
 * operation. It joins thread A before it replies, so that no thread runs module
 * code once the client has its reply. */
static void *race_waiter_worker(void *arg) {
    RaceWaiterArgs *a = arg;
    ValkeyModuleBlockedClient *bc = a->bc;
    int trylock = a->trylock;
    long long epoch = a->epoch;
    int has_slow = a->has_slow;
    pthread_t slow_tid = a->slow_tid;
    ValkeyModule_Free(a);
    ValkeyModuleCtx *ctx = ValkeyModule_GetThreadSafeContext(bc);
    const char *err = NULL;
    uint64_t start = ValkeyModule_MonotonicMicroseconds();
    g_gil_thread_progress = 1;
    while (g_slow_epoch == epoch) {
        if (ValkeyModule_MonotonicMicroseconds() - start > 10 * 1000 * 1000) {
            err = "ERR the slow operation did not start";
            break;
        }
        usleep(100);
    }
    if (err == NULL && trylock) {
        start = ValkeyModule_MonotonicMicroseconds();
        for (;;) {
            int res = ValkeyModule_ThreadSafeContextTryLock(ctx);
            if (res == VALKEYMODULE_OK) break;
            if (res != VALKEYMODULE_ERR || errno != EBUSY) {
                err = "ERR TryLock failed without EBUSY";
                break;
            }
            g_gil_thread_progress++;
            if (ValkeyModule_MonotonicMicroseconds() - start > 30 * 1000 * 1000) {
                err = "ERR TryLock did not get the lock";
                break;
            }
            usleep(100);
        }
    } else if (err == NULL) {
        ValkeyModule_ThreadSafeContextLock(ctx);
    }
    if (err == NULL) {
        if (g_race_in_slow || g_is_in_slow_fg_command)
            err = "ERR got the lock during the slow operation of another thread";
        ValkeyModule_ThreadSafeContextUnlock(ctx);
    }
    if (has_slow) pthread_join(slow_tid, NULL);
    if (err)
        ValkeyModule_ReplyWithError(ctx, err);
    else
        ValkeyModule_ReplyWithSimpleString(ctx, "OK");
    g_gil_thread_progress = 0;
    ValkeyModule_UnblockClient(bc, NULL);
    ValkeyModule_FreeThreadSafeContext(ctx);
    return NULL;
}

/* Starts thread B, and thread A of yield_race when ms > 0. Replies and
 * returns 0 on an error. */
static int start_race(ValkeyModuleCtx *ctx, ValkeyModuleString *mode_arg, long long ms) {
    const char *mode = ValkeyModule_StringPtrLen(mode_arg, NULL);
    if (strcasecmp(mode, "lock") && strcasecmp(mode, "trylock")) {
        ValkeyModule_ReplyWithError(ctx, "ERR mode must be LOCK or TRYLOCK");
        return 0;
    }
    if (reply_if_blocking_denied(ctx)) return 0;
    ValkeyModuleBlockedClient *bc = ValkeyModule_BlockClient(ctx, NULL, NULL, NULL, 0);
    if (bc == NULL) {
        ValkeyModule_ReplyWithError(ctx, "ERR the client cannot be blocked");
        return 0;
    }
    g_gil_thread_progress = 0;
    RaceWaiterArgs *a = ValkeyModule_Alloc(sizeof(*a));
    a->bc = bc;
    a->trylock = !strcasecmp(mode, "trylock");
    a->epoch = g_slow_epoch;
    a->has_slow = ms > 0;
    int res;
    if (a->has_slow) {
        RaceSlowArgs *s = ValkeyModule_Alloc(sizeof(*s));
        s->ctx = ValkeyModule_GetDetachedThreadSafeContext(ctx);
        s->ms = ms;
        res = pthread_create(&a->slow_tid, NULL, race_slow_worker, s);
        assert(res == 0);
    }
    pthread_t tid;
    res = pthread_create(&tid, NULL, race_waiter_worker, a);
    assert(res == 0);
    pthread_detach(tid);
    return 1;
}

/* YIELD_RACE LOCK|TRYLOCK <ms> */
int yield_race(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    if (argc != 3) return ValkeyModule_WrongArity(ctx);
    long long ms;
    if (ValkeyModule_StringToLongLong(argv[2], &ms) != VALKEYMODULE_OK || ms <= 0)
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid time");
    start_race(ctx, argv[1], ms);
    return VALKEYMODULE_OK;
}

/* LOCK_AFTER_SLOW LOCK|TRYLOCK: thread B of yield_race alone, for a
 * slow_fg_command that runs on another thread. */
int lock_after_slow(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    if (argc != 2) return ValkeyModule_WrongArity(ctx);
    start_race(ctx, argv[1], 0);
    return VALKEYMODULE_OK;
}

/* Calls ValkeyModule_ThreadSafeContextTryLock from a thread until it gets the
 * lock. Replies with an error if a call got the lock during the slow operation
 * of do_bg_rm_call or while slow_fg_command ran, failed without EBUSY, or no
 * call got it in 10 seconds. */
void *trylock_gil_worker(void *arg) {
    ValkeyModuleBlockedClient *bc = arg;
    ValkeyModuleCtx *ctx = ValkeyModule_GetThreadSafeContext(bc);
    const char *err = "ERR TryLock did not get the lock";
    uint64_t start = ValkeyModule_MonotonicMicroseconds();
    g_gil_thread_progress = 1;
    while (ValkeyModule_MonotonicMicroseconds() - start < 10 * 1000 * 1000) {
        int res = ValkeyModule_ThreadSafeContextTryLock(ctx);
        if (res == VALKEYMODULE_OK) {
            if (g_is_in_slow_bg_operation || g_is_in_slow_fg_command)
                err = "ERR got the lock during the slow operation of another thread";
            else
                err = NULL;
            ValkeyModule_ThreadSafeContextUnlock(ctx);
            break;
        }
        if (res != VALKEYMODULE_ERR || errno != EBUSY) {
            err = "ERR TryLock failed without EBUSY";
            break;
        }
        g_gil_thread_progress++;
    }
    if (err)
        ValkeyModule_ReplyWithError(ctx, err);
    else
        ValkeyModule_ReplyWithSimpleString(ctx, "OK");
    g_gil_thread_progress = 0;
    ValkeyModule_UnblockClient(bc, NULL);
    ValkeyModule_FreeThreadSafeContext(ctx);
    return NULL;
}

static int start_gil_thread(ValkeyModuleCtx *ctx, int argc, void *(*worker)(void *)) {
    if (argc != 1) return ValkeyModule_WrongArity(ctx);
    if (reply_if_blocking_denied(ctx)) return VALKEYMODULE_OK;
    ValkeyModuleBlockedClient *bc = ValkeyModule_BlockClient(ctx, NULL, NULL, NULL, 0);
    if (bc == NULL) return ValkeyModule_ReplyWithError(ctx, "ERR the client cannot be blocked");
    g_gil_thread_progress = 0;
    pthread_t tid;
    int res = pthread_create(&tid, NULL, worker, bc);
    assert(res == 0);
    pthread_detach(tid);
    return VALKEYMODULE_OK;
}

int trylock_gil_thread(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    UNUSED(argv);
    return start_gil_thread(ctx, argc, trylock_gil_worker);
}

int gil_thread_progress(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    UNUSED(argv);
    UNUSED(argc);
    return ValkeyModule_ReplyWithLongLong(ctx, g_gil_thread_progress);
}

/* A thread that locks and unlocks a thread safe context in a loop until
 * gil_spin_stop, with Lock or with TryLock. */
static _Atomic int g_gil_spin_stop = 0;
static _Atomic int g_gil_spin_running = 0;
static _Atomic long long g_gil_spin_locks = 0;
static int g_gil_spin_trylock = 0;

static void *gil_spin_worker(void *arg) {
    ValkeyModuleCtx *ctx = arg;
    while (!g_gil_spin_stop) {
        if (g_gil_spin_trylock) {
            if (ValkeyModule_ThreadSafeContextTryLock(ctx) != VALKEYMODULE_OK) {
                usleep(100);
                continue;
            }
        } else {
            ValkeyModule_ThreadSafeContextLock(ctx);
        }
        g_gil_spin_locks++;
        ValkeyModule_ThreadSafeContextUnlock(ctx);
    }
    ValkeyModule_FreeThreadSafeContext(ctx);
    g_gil_spin_running = 0;
    return NULL;
}

/* GIL_SPIN_START LOCK|TRYLOCK */
int gil_spin_start(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    if (argc != 2) return ValkeyModule_WrongArity(ctx);
    const char *mode = ValkeyModule_StringPtrLen(argv[1], NULL);
    if (strcasecmp(mode, "lock") && strcasecmp(mode, "trylock"))
        return ValkeyModule_ReplyWithError(ctx, "ERR mode must be LOCK or TRYLOCK");
    if (g_gil_spin_running) return ValkeyModule_ReplyWithError(ctx, "ERR already running");
    g_gil_spin_trylock = !strcasecmp(mode, "trylock");
    g_gil_spin_stop = 0;
    g_gil_spin_locks = 0;
    g_gil_spin_running = 1;
    pthread_t tid;
    int res = pthread_create(&tid, NULL, gil_spin_worker, ValkeyModule_GetDetachedThreadSafeContext(ctx));
    assert(res == 0);
    pthread_detach(tid);
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

/* The number of locks the thread of gil_spin_start got so far. */
int gil_spin_count(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    UNUSED(argv);
    UNUSED(argc);
    return ValkeyModule_ReplyWithLongLong(ctx, g_gil_spin_locks);
}

/* Asks the thread of gil_spin_start to stop. gil_spin_running replies 0 once
 * it has ended. */
int gil_spin_stop(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    UNUSED(argv);
    UNUSED(argc);
    g_gil_spin_stop = 1;
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

int gil_spin_running(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    UNUSED(argv);
    UNUSED(argc);
    return ValkeyModule_ReplyWithLongLong(ctx, g_gil_spin_running);
}

typedef struct {
    ValkeyModuleString **argv;
    int argc;
    ValkeyModuleBlockedClient *bc;
} bg_call_data;

void *bg_call_worker(void *arg) {
    bg_call_data *bg = arg;
    ValkeyModuleBlockedClient *bc = bg->bc;

    // Get module context
    ValkeyModuleCtx *ctx = ValkeyModule_GetThreadSafeContext(bg->bc);

    // Acquire GIL
    ValkeyModule_ThreadSafeContextLock(ctx);

    // Test slow operation yielding
    if (g_slow_bg_operation) {
        g_is_in_slow_bg_operation = 1;
        while (g_slow_bg_operation) {
            ValkeyModule_Yield(ctx, VALKEYMODULE_YIELD_FLAG_CLIENTS, "Slow module operation");
            usleep(1000);
        }
        g_is_in_slow_bg_operation = 0;
    }

    // Call the command
    const char *module_cmd = ValkeyModule_StringPtrLen(bg->argv[0], NULL);
    int cmd_pos = 1;
    ValkeyModuleString *format_valkey_str = ValkeyModule_CreateString(NULL, "v", 1);
    if (!strcasecmp(module_cmd, "do_bg_rm_call_format")) {
        cmd_pos = 2;
        size_t format_len;
        const char *format = ValkeyModule_StringPtrLen(bg->argv[1], &format_len);
        ValkeyModule_StringAppendBuffer(NULL, format_valkey_str, format, format_len);
        ValkeyModule_StringAppendBuffer(NULL, format_valkey_str, "E", 1);
    }
    const char *format = ValkeyModule_StringPtrLen(format_valkey_str, NULL);
    const char *cmd = ValkeyModule_StringPtrLen(bg->argv[cmd_pos], NULL);
    ValkeyModuleCallReply *rep = ValkeyModule_Call(ctx, cmd, format, bg->argv + cmd_pos + 1, (size_t)bg->argc - cmd_pos - 1);
    ValkeyModule_FreeString(NULL, format_valkey_str);

    /* Free the arguments within GIL to prevent simultaneous freeing in main thread. */
    for (int i=0; i<bg->argc; i++)
        ValkeyModule_FreeString(ctx, bg->argv[i]);
    ValkeyModule_Free(bg->argv);
    ValkeyModule_Free(bg);

    // Release GIL
    ValkeyModule_ThreadSafeContextUnlock(ctx);

    // Reply to client
    if (!rep) {
        ValkeyModule_ReplyWithError(ctx, "NULL reply returned");
    } else {
        ValkeyModule_ReplyWithCallReply(ctx, rep);
        ValkeyModule_FreeCallReply(rep);
    }

    // Unblock client
    ValkeyModule_UnblockClient(bc, NULL);

    // Free the module context
    ValkeyModule_FreeThreadSafeContext(ctx);

    return NULL;
}

int do_bg_rm_call(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc)
{
    UNUSED(argv);
    UNUSED(argc);

    /* Make sure we're not trying to block a client when we shouldn't */
    int flags = ValkeyModule_GetContextFlags(ctx);
    int allFlags = ValkeyModule_GetContextFlagsAll();
    if ((allFlags & VALKEYMODULE_CTX_FLAGS_MULTI) &&
        (flags & VALKEYMODULE_CTX_FLAGS_MULTI)) {
        ValkeyModule_ReplyWithSimpleString(ctx, "Blocked client is not supported inside multi");
        return VALKEYMODULE_OK;
    }
    if ((allFlags & VALKEYMODULE_CTX_FLAGS_DENY_BLOCKING) &&
        (flags & VALKEYMODULE_CTX_FLAGS_DENY_BLOCKING)) {
        ValkeyModule_ReplyWithSimpleString(ctx, "Blocked client is not allowed");
        return VALKEYMODULE_OK;
    }

    /* Make a copy of the arguments and pass them to the thread. */
    bg_call_data *bg = ValkeyModule_Alloc(sizeof(bg_call_data));
    bg->argv = ValkeyModule_Alloc(sizeof(ValkeyModuleString*)*argc);
    bg->argc = argc;
    for (int i=0; i<argc; i++)
        bg->argv[i] = ValkeyModule_HoldString(ctx, argv[i]);

    /* Block the client */
    bg->bc = ValkeyModule_BlockClient(ctx, NULL, NULL, NULL, 0);

    /* Start a thread to handle the request */
    pthread_t tid;
    int res = pthread_create(&tid, NULL, bg_call_worker, bg);
    assert(res == 0);

    return VALKEYMODULE_OK;
}

int do_rm_call(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc){
    UNUSED(argv);
    UNUSED(argc);

    if(argc < 2){
        return ValkeyModule_WrongArity(ctx);
    }

    const char* cmd = ValkeyModule_StringPtrLen(argv[1], NULL);

    ValkeyModuleCallReply* rep = ValkeyModule_Call(ctx, cmd, "Ev", argv + 2, (size_t)argc - 2);
    if(!rep){
        ValkeyModule_ReplyWithError(ctx, "NULL reply returned");
    }else{
        ValkeyModule_ReplyWithCallReply(ctx, rep);
        ValkeyModule_FreeCallReply(rep);
    }

    return VALKEYMODULE_OK;
}

static void rm_call_async_send_reply(ValkeyModuleCtx *ctx, ValkeyModuleCallReply *reply) {
    ValkeyModule_ReplyWithCallReply(ctx, reply);
    ValkeyModule_FreeCallReply(reply);
}

/* Called when the command that was blocked on 'RM_Call' gets unblocked
 * and send the reply to the blocked client. */
static void rm_call_async_on_unblocked(ValkeyModuleCtx *ctx, ValkeyModuleCallReply *reply, void *private_data) {
    UNUSED(ctx);
    ValkeyModuleBlockedClient *bc = private_data;
    ValkeyModuleCtx *bctx = ValkeyModule_GetThreadSafeContext(bc);
    rm_call_async_send_reply(bctx, reply);
    ValkeyModule_FreeThreadSafeContext(bctx);
    ValkeyModule_UnblockClient(bc, ValkeyModule_BlockClientGetPrivateData(bc));
}

int do_rm_call_async_fire_and_forget(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc){
    UNUSED(argv);
    UNUSED(argc);

    if(argc < 2){
        return ValkeyModule_WrongArity(ctx);
    }
    const char* cmd = ValkeyModule_StringPtrLen(argv[1], NULL);

    ValkeyModuleCallReply* rep = ValkeyModule_Call(ctx, cmd, "!KEv", argv + 2, (size_t)argc - 2);

    if(ValkeyModule_CallReplyType(rep) != VALKEYMODULE_REPLY_PROMISE) {
        ValkeyModule_ReplyWithCallReply(ctx, rep);
    } else {
        ValkeyModule_ReplyWithSimpleString(ctx, "Blocked");
    }
    ValkeyModule_FreeCallReply(rep);

    return VALKEYMODULE_OK;
}

static void do_rm_call_async_free_pd(ValkeyModuleCtx * ctx, void *pd) {
    UNUSED(ctx);
    ValkeyModule_FreeCallReply(pd);
}

static void do_rm_call_async_disconnect(ValkeyModuleCtx *ctx, struct ValkeyModuleBlockedClient *bc) {
    UNUSED(ctx);
    ValkeyModuleCallReply* rep = ValkeyModule_BlockClientGetPrivateData(bc);
    ValkeyModule_CallReplyPromiseAbort(rep, NULL);
    ValkeyModule_FreeCallReply(rep);
    ValkeyModule_AbortBlock(bc);
}

/*
 * Callback for do_rm_call_async / do_rm_call_async_script_mode
 * Gets the command to invoke as the first argument to the command and runs it,
 * passing the rest of the arguments to the command invocation.
 * If the command got blocked, blocks the client and unblock it when the command gets unblocked,
 * this allows check the K (allow blocking) argument to RM_Call.
 */
int do_rm_call_async(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc){
    UNUSED(argv);
    UNUSED(argc);

    if(argc < 2){
        return ValkeyModule_WrongArity(ctx);
    }

    size_t format_len = 0;
    char format[6] = {0};

    if (!(ValkeyModule_GetContextFlags(ctx) & VALKEYMODULE_CTX_FLAGS_DENY_BLOCKING)) {
        /* We are allowed to block the client so we can allow RM_Call to also block us */
        format[format_len++] = 'K';
    }

    const char* invoked_cmd = ValkeyModule_StringPtrLen(argv[0], NULL);
    if (strcasecmp(invoked_cmd, "do_rm_call_async_script_mode") == 0) {
        format[format_len++] = 'S';
    }

    format[format_len++] = 'E';
    format[format_len++] = 'v';
    if (strcasecmp(invoked_cmd, "do_rm_call_async_no_replicate") != 0) {
        /* Notice, without the '!' flag we will have inconsistency between master and replica.
         * This is used only to check '!' flag correctness on blocked commands. */
        format[format_len++] = '!';
    }

    const char* cmd = ValkeyModule_StringPtrLen(argv[1], NULL);

    ValkeyModuleCallReply* rep = ValkeyModule_Call(ctx, cmd, format, argv + 2, (size_t)argc - 2);

    if(ValkeyModule_CallReplyType(rep) != VALKEYMODULE_REPLY_PROMISE) {
        rm_call_async_send_reply(ctx, rep);
    } else {
        ValkeyModuleBlockedClient *bc = ValkeyModule_BlockClient(ctx, NULL, NULL, do_rm_call_async_free_pd, 0);
        ValkeyModule_SetDisconnectCallback(bc, do_rm_call_async_disconnect);
        ValkeyModule_BlockClientSetPrivateData(bc, rep);
        ValkeyModule_CallReplyPromiseSetUnblockHandler(rep, rm_call_async_on_unblocked, bc);
    }

    return VALKEYMODULE_OK;
}

typedef struct ThreadedAsyncRMCallCtx{
    ValkeyModuleBlockedClient *bc;
    ValkeyModuleCallReply *reply;
} ThreadedAsyncRMCallCtx;

void *send_async_reply(void *arg) {
    ThreadedAsyncRMCallCtx *ta_rm_call_ctx = arg;
    rm_call_async_on_unblocked(NULL, ta_rm_call_ctx->reply, ta_rm_call_ctx->bc);
    ValkeyModule_Free(ta_rm_call_ctx);
    return NULL;
}

/* Called when the command that was blocked on 'RM_Call' gets unblocked
 * and schedule a thread to send the reply to the blocked client. */
static void rm_call_async_reply_on_thread(ValkeyModuleCtx *ctx, ValkeyModuleCallReply *reply, void *private_data) {
    UNUSED(ctx);
    ThreadedAsyncRMCallCtx *ta_rm_call_ctx = ValkeyModule_Alloc(sizeof(*ta_rm_call_ctx));
    ta_rm_call_ctx->bc = private_data;
    ta_rm_call_ctx->reply = reply;
    pthread_t tid;
    int res = pthread_create(&tid, NULL, send_async_reply, ta_rm_call_ctx);
    assert(res == 0);
}

/*
 * Callback for do_rm_call_async_on_thread.
 * Gets the command to invoke as the first argument to the command and runs it,
 * passing the rest of the arguments to the command invocation.
 * If the command got blocked, blocks the client and unblock on a background thread.
 * this allows check the K (allow blocking) argument to RM_Call, and make sure that the reply
 * that passes to unblock handler is owned by the handler and are not attached to any
 * context that might be freed after the callback ends.
 */
int do_rm_call_async_on_thread(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc){
    UNUSED(argv);
    UNUSED(argc);

    if(argc < 2){
        return ValkeyModule_WrongArity(ctx);
    }

    const char* cmd = ValkeyModule_StringPtrLen(argv[1], NULL);

    ValkeyModuleCallReply* rep = ValkeyModule_Call(ctx, cmd, "KEv", argv + 2, (size_t)argc - 2);

    if(ValkeyModule_CallReplyType(rep) != VALKEYMODULE_REPLY_PROMISE) {
        rm_call_async_send_reply(ctx, rep);
    } else {
        ValkeyModuleBlockedClient *bc = ValkeyModule_BlockClient(ctx, NULL, NULL, NULL, 0);
        ValkeyModule_CallReplyPromiseSetUnblockHandler(rep, rm_call_async_reply_on_thread, bc);
        ValkeyModule_FreeCallReply(rep);
    }

    return VALKEYMODULE_OK;
}

/* Private data for wait_and_do_rm_call_async that holds information about:
 * 1. the block client, to unblock when done.
 * 2. the arguments, contains the command to run using RM_Call */
typedef struct WaitAndDoRMCallCtx {
    ValkeyModuleBlockedClient *bc;
    ValkeyModuleString **argv;
    int argc;
} WaitAndDoRMCallCtx;

/*
 * This callback will be called when the 'wait' command invoke on 'wait_and_do_rm_call_async' will finish.
 * This callback will continue the execution flow just like 'do_rm_call_async' command.
 */
static void wait_and_do_rm_call_async_on_unblocked(ValkeyModuleCtx *ctx, ValkeyModuleCallReply *reply, void *private_data) {
    WaitAndDoRMCallCtx *wctx = private_data;
    if (ValkeyModule_CallReplyType(reply) != VALKEYMODULE_REPLY_INTEGER) {
        goto done;
    }

    if (ValkeyModule_CallReplyInteger(reply) != 1) {
        goto done;
    }

    ValkeyModule_FreeCallReply(reply);
    reply = NULL;

    const char* cmd = ValkeyModule_StringPtrLen(wctx->argv[0], NULL);
    reply = ValkeyModule_Call(ctx, cmd, "!EKv", wctx->argv + 1, (size_t)wctx->argc - 1);

done:
    if(ValkeyModule_CallReplyType(reply) != VALKEYMODULE_REPLY_PROMISE) {
        ValkeyModuleCtx *bctx = ValkeyModule_GetThreadSafeContext(wctx->bc);
        rm_call_async_send_reply(bctx, reply);
        ValkeyModule_FreeThreadSafeContext(bctx);
        ValkeyModule_UnblockClient(wctx->bc, NULL);
    } else {
        ValkeyModule_CallReplyPromiseSetUnblockHandler(reply, rm_call_async_on_unblocked, wctx->bc);
        ValkeyModule_FreeCallReply(reply);
    }
    for (int i = 0 ; i < wctx->argc ; ++i) {
        ValkeyModule_FreeString(NULL, wctx->argv[i]);
    }
    ValkeyModule_Free(wctx->argv);
    ValkeyModule_Free(wctx);
}

/*
 * Callback for wait_and_do_rm_call
 * Gets the command to invoke as the first argument, runs 'wait'
 * command (using the K flag to RM_Call). Once the wait finished, runs the
 * command that was given (just like 'do_rm_call_async').
 */
int wait_and_do_rm_call_async(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    UNUSED(argv);
    UNUSED(argc);

    if(argc < 2){
        return ValkeyModule_WrongArity(ctx);
    }

    int flags = ValkeyModule_GetContextFlags(ctx);
    if (flags & VALKEYMODULE_CTX_FLAGS_DENY_BLOCKING) {
        return ValkeyModule_ReplyWithError(ctx, "Err can not run wait, blocking is not allowed.");
    }

    ValkeyModuleCallReply* rep = ValkeyModule_Call(ctx, "wait", "!EKcc", "1", "0");
    if(ValkeyModule_CallReplyType(rep) != VALKEYMODULE_REPLY_PROMISE) {
        rm_call_async_send_reply(ctx, rep);
    } else {
        ValkeyModuleBlockedClient *bc = ValkeyModule_BlockClient(ctx, NULL, NULL, NULL, 0);
        WaitAndDoRMCallCtx *wctx = ValkeyModule_Alloc(sizeof(*wctx));
        *wctx = (WaitAndDoRMCallCtx){
                .bc = bc,
                .argv = ValkeyModule_Alloc((argc - 1) * sizeof(ValkeyModuleString*)),
                .argc = argc - 1,
        };

        for (int i = 1 ; i < argc ; ++i) {
            wctx->argv[i - 1] = ValkeyModule_HoldString(NULL, argv[i]);
        }
        ValkeyModule_CallReplyPromiseSetUnblockHandler(rep, wait_and_do_rm_call_async_on_unblocked, wctx);
        ValkeyModule_FreeCallReply(rep);
    }

    return VALKEYMODULE_OK;
}

static void blpop_and_set_multiple_keys_on_unblocked(ValkeyModuleCtx *ctx, ValkeyModuleCallReply *reply, void *private_data) {
    /* ignore the reply */
    ValkeyModule_FreeCallReply(reply);
    WaitAndDoRMCallCtx *wctx = private_data;
    for (int i = 0 ; i < wctx->argc ; i += 2) {
        ValkeyModuleCallReply* rep = ValkeyModule_Call(ctx, "set", "!ss", wctx->argv[i], wctx->argv[i + 1]);
        ValkeyModule_FreeCallReply(rep);
    }

    ValkeyModuleCtx *bctx = ValkeyModule_GetThreadSafeContext(wctx->bc);
    ValkeyModule_ReplyWithSimpleString(bctx, "OK");
    ValkeyModule_FreeThreadSafeContext(bctx);
    ValkeyModule_UnblockClient(wctx->bc, NULL);

    for (int i = 0 ; i < wctx->argc ; ++i) {
        ValkeyModule_FreeString(NULL, wctx->argv[i]);
    }
    ValkeyModule_Free(wctx->argv);
    ValkeyModule_Free(wctx);

}

/*
 * Performs a blpop command on a given list and when unblocked set multiple string keys.
 * This command allows checking that the unblock callback is performed as a unit
 * and its effect are replicated to the replica and AOF wrapped with multi exec.
 */
int blpop_and_set_multiple_keys_with_rm_call(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    UNUSED(argv);
    UNUSED(argc);

    if(argc < 2 || argc % 2 != 0){
        return ValkeyModule_WrongArity(ctx);
    }

    int flags = ValkeyModule_GetContextFlags(ctx);
    if (flags & VALKEYMODULE_CTX_FLAGS_DENY_BLOCKING) {
        return ValkeyModule_ReplyWithError(ctx, "Err can not run wait, blocking is not allowed.");
    }

    ValkeyModuleCallReply* rep = ValkeyModule_Call(ctx, "blpop", "!EKsc", argv[1], "0");
    if(ValkeyModule_CallReplyType(rep) != VALKEYMODULE_REPLY_PROMISE) {
        rm_call_async_send_reply(ctx, rep);
    } else {
        ValkeyModuleBlockedClient *bc = ValkeyModule_BlockClient(ctx, NULL, NULL, NULL, 0);
        WaitAndDoRMCallCtx *wctx = ValkeyModule_Alloc(sizeof(*wctx));
        *wctx = (WaitAndDoRMCallCtx){
                .bc = bc,
                .argv = ValkeyModule_Alloc((argc - 2) * sizeof(ValkeyModuleString*)),
                .argc = argc - 2,
        };

        for (int i = 0 ; i < argc - 2 ; ++i) {
            wctx->argv[i] = ValkeyModule_HoldString(NULL, argv[i + 2]);
        }
        ValkeyModule_CallReplyPromiseSetUnblockHandler(rep, blpop_and_set_multiple_keys_on_unblocked, wctx);
        ValkeyModule_FreeCallReply(rep);
    }

    return VALKEYMODULE_OK;
}

struct CallArgvAsyncContext {
    int is_async;
    ValkeyModuleCallArgvBlockedHandle *abort_handle;
    ValkeyModuleBlockedClient *bc;
};

static int call_argv_raw_resp_handler(void *ctx, ValkeyModuleCtx *mctx, const char *proto, size_t proto_len) {
    UNUSED(proto_len);

    struct CallArgvAsyncContext *actx = (struct CallArgvAsyncContext *)(void *)ctx;

    if (actx->bc) {
        ValkeyModuleCtx *bctx = ValkeyModule_GetThreadSafeContext(actx->bc);
        ValkeyModule_ReplyRaw(bctx, proto, proto_len);
        ValkeyModule_FreeThreadSafeContext(bctx);
        ValkeyModule_UnblockClient(actx->bc, ValkeyModule_BlockClientGetPrivateData(actx->bc));
    } else if (!actx->is_async) {
        ValkeyModule_ReplyRaw(mctx, proto, proto_len);
    } else {
        /* The client disconnected */
    }

    ValkeyModule_Free(actx);
    return 0; /* continue parsing */
}

static void do_vm_call_argv_async_disconnect(ValkeyModuleCtx *ctx, struct ValkeyModuleBlockedClient *bc) {
    UNUSED(ctx);
    struct CallArgvAsyncContext *actx = ValkeyModule_BlockClientGetPrivateData(bc);
    ValkeyModule_CallArgvAbort(actx->abort_handle);
    ValkeyModule_AbortBlock(bc);
    actx->bc = NULL;
    actx->abort_handle = NULL;
    ValkeyModule_Free(actx);
}

static void call_argv_deferred_reply_handle(void *ctx, ValkeyModuleCtx *mctx,
                                             ValkeyModuleCallArgvBlockedHandle *abort_handle) {
    struct CallArgvAsyncContext *actx = (struct CallArgvAsyncContext *)(void *)ctx;
    actx->is_async = 1;
    actx->abort_handle = abort_handle;

    if (!actx->bc) {
        ValkeyModuleBlockedClient *bc = ValkeyModule_BlockClient(mctx, NULL, NULL, NULL, 0);
        ValkeyModule_SetDisconnectCallback(bc, do_vm_call_argv_async_disconnect);
        ValkeyModule_BlockClientSetPrivateData(bc, ctx);
        actx->bc = bc;
    }
}

int do_vm_call_argv_async_aux(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc, int flags, ValkeyModuleBlockedClient *bc) {
    if(argc < 1){
        return ValkeyModule_WrongArity(ctx);
    }

    struct CallArgvAsyncContext *actx = ValkeyModule_Alloc(sizeof(*actx));
    *actx = (struct CallArgvAsyncContext){
        .is_async = 0,
        .abort_handle = NULL,
        .bc = bc,
    };

    ValkeyModuleReplyHandlers resp_handlers = {
        .version = VALKEYMODULE_REPLY_HANDLERS_VERSION,
        .onBlocked = call_argv_deferred_reply_handle,
        .onRespAvailable = call_argv_raw_resp_handler,
    };

     ValkeyModule_CallArgv(ctx, argv, (size_t)argc, flags, &resp_handlers, (void *)actx);
     return VALKEYMODULE_OK;
}


/*
 * Callback for do_vm_call_argv_async
 * Gets the command to invoke as the first argument to the command and runs it,
 * passing the rest of the arguments to the command invocation.
 * If the command got blocked, blocks the client and unblock it when the command gets unblocked,
 * this allows check the VALKEYMODULE_CALL_ARGV_ALLOW_BLOCK flag to VM_CallArgv.
 */
int do_vm_call_argv_async(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    int flags = VALKEYMODULE_CALL_ARGV_ERRORS_AS_REPLIES;

    const char *invoked_cmd = ValkeyModule_StringPtrLen(argv[0], NULL);
    if (strcasecmp(invoked_cmd, "do_vm_call_argv_async_no_replicate") != 0) {
        /* Notice, without the REPLICATE flag we will have inconsistency between
         * primary and replica. This is used only to test the flag's correctness
         * on blocked commands. */
        flags |= VALKEYMODULE_CALL_ARGV_REPLICATE;
    }

    if (strcasecmp(invoked_cmd, "do_vm_call_argv_async_script_mode") == 0) {
        flags |= VALKEYMODULE_CALL_ARGV_SCRIPT_MODE;
    }

    if (!(ValkeyModule_GetContextFlags(ctx) & VALKEYMODULE_CTX_FLAGS_DENY_BLOCKING)) {
        /* We are allowed to block the client so we can allow VM_CallArgv to also block us */
        flags |= VALKEYMODULE_CALL_ARGV_ALLOW_BLOCK;
    }

    return do_vm_call_argv_async_aux(ctx, argv + 1, argc - 1, flags, NULL);
}

int do_vm_call_argv_async_script_mode_available_reply_handle(void *ctx, ValkeyModuleCtx *mctx,
                                                             const char *proto, size_t proto_len) {
    UNUSED(ctx);
    ValkeyModule_ReplyRaw(mctx, proto, proto_len);
    return 0; /* continue parsing */
}

void do_vm_call_argv_async_script_mode_deferred_reply_handle(void *ctx, ValkeyModuleCtx *mctx,
                                                             ValkeyModuleCallArgvBlockedHandle *abort_handle) {
    UNUSED(ctx);
    UNUSED(abort_handle);
    ValkeyModule_ReplyWithSimpleString(mctx, "Blocked");
}

int do_vm_call_argv_async_fire_and_forget(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc){
    if(argc < 2){
        return ValkeyModule_WrongArity(ctx);
    }

    int flags = VALKEYMODULE_CALL_ARGV_ERRORS_AS_REPLIES |
        VALKEYMODULE_CALL_ARGV_REPLICATE |
        VALKEYMODULE_CALL_ARGV_ALLOW_BLOCK;

    ValkeyModuleReplyHandlers resp_handlers = {
        .version = VALKEYMODULE_REPLY_HANDLERS_VERSION,
        .onRespAvailable = do_vm_call_argv_async_script_mode_available_reply_handle,
        .onBlocked = do_vm_call_argv_async_script_mode_deferred_reply_handle,
    };

    ValkeyModule_CallArgv(ctx, argv + 1, (size_t)argc - 1, flags, &resp_handlers, NULL);
    return VALKEYMODULE_OK;
}

typedef struct ThreadedAsyncCallArgvCtx{
    ValkeyModuleBlockedClient *bc;
    char *proto;
    size_t proto_len;
} ThreadedAsyncCallArgvCtx;

void *send_call_argv_async_reply(void *arg) {
    ThreadedAsyncCallArgvCtx *ta_call_ctx = arg;
    ValkeyModuleCtx *bctx = ValkeyModule_GetThreadSafeContext(ta_call_ctx->bc);
    ValkeyModule_ReplyRaw(bctx, ta_call_ctx->proto, ta_call_ctx->proto_len);
    ValkeyModule_FreeThreadSafeContext(bctx);
    ValkeyModule_UnblockClient(ta_call_ctx->bc, ValkeyModule_BlockClientGetPrivateData(ta_call_ctx->bc));
    ValkeyModule_Free(ta_call_ctx->proto);
    ValkeyModule_Free(ta_call_ctx);
    return NULL;
}

static int call_argv_async_on_thread_available_handler(void *ctx, ValkeyModuleCtx *mctx, const char *proto, size_t proto_len) {
    UNUSED(proto_len);

    struct CallArgvAsyncContext *actx = (struct CallArgvAsyncContext *)(void *)ctx;

    if (actx->bc) {
        ThreadedAsyncCallArgvCtx *ta_call_ctx = ValkeyModule_Alloc(sizeof(*ta_call_ctx));
        ta_call_ctx->bc = actx->bc;
        ta_call_ctx->proto = ValkeyModule_Alloc(proto_len);
        strncpy(ta_call_ctx->proto, proto, proto_len);
        ta_call_ctx->proto_len = proto_len;
        pthread_t tid;
        int res = pthread_create(&tid, NULL, send_call_argv_async_reply, ta_call_ctx);
        assert(res == 0);
    } else if (!actx->is_async) {
        ValkeyModule_ReplyRaw(mctx, proto, proto_len);
    } else {
        /* The client disconnected */
    }

    ValkeyModule_Free(actx);
    return 0; /* continue parsing */
}

int do_vm_call_argv_async_on_thread(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    if(argc < 2){
        return ValkeyModule_WrongArity(ctx);
    }

    int flags = VALKEYMODULE_CALL_ARGV_ERRORS_AS_REPLIES |
        VALKEYMODULE_CALL_ARGV_ALLOW_BLOCK;

    struct CallArgvAsyncContext *actx = ValkeyModule_Alloc(sizeof(*actx));
    *actx = (struct CallArgvAsyncContext){
        .is_async = 0,
        .abort_handle = NULL,
        .bc = NULL,
    };

    ValkeyModuleReplyHandlers resp_handlers = {
        .version = VALKEYMODULE_REPLY_HANDLERS_VERSION,
        .onBlocked = call_argv_deferred_reply_handle,
        .onRespAvailable = call_argv_async_on_thread_available_handler,
    };

    ValkeyModule_CallArgv(ctx, argv + 1, (size_t)argc - 1, flags, &resp_handlers, actx);
    return VALKEYMODULE_OK;
}

struct WaitAndCallArgvAsyncContext {
    int is_async;
    ValkeyModuleBlockedClient *bc;
    ValkeyModuleString **argv;
    int argc;
};

int wait_and_call_argv_raw_resp_handler(void *ctx, ValkeyModuleCtx *mctx, const char *proto, size_t proto_len) {
    struct WaitAndCallArgvAsyncContext *actx = (struct WaitAndCallArgvAsyncContext *)ctx;

    if (actx->is_async) {
        int flags = VALKEYMODULE_CALL_ARGV_ALLOW_BLOCK |
            VALKEYMODULE_CALL_ARGV_ERRORS_AS_REPLIES |
            VALKEYMODULE_CALL_ARGV_REPLICATE;
        do_vm_call_argv_async_aux(mctx, actx->argv, actx->argc, flags, actx->bc);
    } else {
        ValkeyModule_ReplyRaw(mctx, proto, proto_len);
    }

    ValkeyModule_Free(actx);
    return 0; /* stop parsing */
}

void wait_and_call_argv_deferred_reply_handle(void *ctx, ValkeyModuleCtx *mctx,
                                               ValkeyModuleCallArgvBlockedHandle *abort_handle) {
    UNUSED(abort_handle);
    struct WaitAndCallArgvAsyncContext *actx = (struct WaitAndCallArgvAsyncContext *)ctx;
    ValkeyModuleBlockedClient *bc = ValkeyModule_BlockClient(mctx, NULL, NULL, NULL, 0);
    actx->is_async = 1;
    actx->bc = bc;
}

static void forward_call_to_unblock_handler(ValkeyModuleCtx *ctx,
                                            ValkeyModuleString **argv,
                                            int argc,
                                            ValkeyModuleString **fw_args,
                                            int fw_argc,
                                            int flags,
                                            const ValkeyModuleReplyHandlers *resp_handlers) {

    struct WaitAndCallArgvAsyncContext *actx = ValkeyModule_Alloc(sizeof(struct WaitAndCallArgvAsyncContext));
    *actx = (struct WaitAndCallArgvAsyncContext){
        .is_async = 0,
        .bc = NULL,
        .argv = fw_args,
        .argc = fw_argc,
    };

    ValkeyModule_CallArgv(ctx, argv, argc, flags, resp_handlers, actx);
}

int wait_and_do_vm_call_argv_async(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    if(argc < 2){
        return ValkeyModule_WrongArity(ctx);
    }

    ValkeyModuleString *wait_argv[3];
    wait_argv[0] = ValkeyModule_CreateString(NULL, "wait", 4);
    wait_argv[1] = ValkeyModule_CreateString(NULL, "1", 1);
    wait_argv[2] = ValkeyModule_CreateString(NULL, "0", 1);

    int flags = ValkeyModule_GetContextFlags(ctx);
    if (flags & VALKEYMODULE_CTX_FLAGS_DENY_BLOCKING) {
        return ValkeyModule_ReplyWithError(ctx, "Err can not run wait, blocking is not allowed.");
    }

    ValkeyModuleReplyHandlers resp_handlers = {
        .version = VALKEYMODULE_REPLY_HANDLERS_VERSION,
        .onBlocked = wait_and_call_argv_deferred_reply_handle,
        .onRespAvailable = wait_and_call_argv_raw_resp_handler,
    };

    flags = VALKEYMODULE_CALL_ARGV_ALLOW_BLOCK |
            VALKEYMODULE_CALL_ARGV_ERRORS_AS_REPLIES |
            VALKEYMODULE_CALL_ARGV_REPLICATE;

    forward_call_to_unblock_handler(
        ctx, (ValkeyModuleString **)wait_argv, 3, argv + 1, argc - 1, flags, &resp_handlers);

    ValkeyModule_FreeString(NULL, wait_argv[0]);
    ValkeyModule_FreeString(NULL, wait_argv[1]);
    ValkeyModule_FreeString(NULL, wait_argv[2]);

    return VALKEYMODULE_OK;
}

static int blpop_and_set_multiple_keys_on_available(void *ctx, ValkeyModuleCtx *mctx, const char *proto, size_t proto_len) {
    struct WaitAndCallArgvAsyncContext *actx = (struct WaitAndCallArgvAsyncContext *)(void *)ctx;

    if (actx->is_async) {
        int flags = VALKEYMODULE_CALL_ARGV_REPLICATE;

        ValkeyModuleString *set_argv[3];
        set_argv[0] = ValkeyModule_CreateString(NULL, "set", 3);

        for (int i = 0 ; i < actx->argc ; i += 2) {
            set_argv[1] = actx->argv[i];
            set_argv[2] = actx->argv[i + 1];
            ValkeyModule_CallArgv(mctx, set_argv, 3, flags, NULL, NULL);
        }

        ValkeyModule_FreeString(NULL, set_argv[0]);

        ValkeyModuleCtx *bctx = ValkeyModule_GetThreadSafeContext(actx->bc);
        ValkeyModule_ReplyWithSimpleString(bctx, "OK");
        ValkeyModule_FreeThreadSafeContext(bctx);
        ValkeyModule_UnblockClient(actx->bc, NULL);

    } else {
        ValkeyModule_ReplyRaw(mctx, proto, proto_len);
    }

    for (int i = 0 ; i < actx->argc ; i++) {
        ValkeyModule_FreeString(NULL, actx->argv[i]);
    }
    ValkeyModule_Free(actx->argv);
    ValkeyModule_Free(actx);
    return 0; /* stop parsing */
}

int blpop_and_set_multiple_keys_with_vm_call_argv(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    if(argc < 2){
        return ValkeyModule_WrongArity(ctx);
    }

    ValkeyModuleString *blpop_argv[3];
    blpop_argv[0] = ValkeyModule_CreateString(NULL, "blpop", 5);
    blpop_argv[1] = argv[1];
    blpop_argv[2] = ValkeyModule_CreateString(NULL, "0", 1);

    int flags = ValkeyModule_GetContextFlags(ctx);
    if (flags & VALKEYMODULE_CTX_FLAGS_DENY_BLOCKING) {
        return ValkeyModule_ReplyWithError(ctx, "Err can not run wait, blocking is not allowed.");
    }

    ValkeyModuleReplyHandlers resp_handlers = {
        .version = VALKEYMODULE_REPLY_HANDLERS_VERSION,
        .onBlocked = wait_and_call_argv_deferred_reply_handle,
        .onRespAvailable = blpop_and_set_multiple_keys_on_available,
    };

    flags = VALKEYMODULE_CALL_ARGV_ALLOW_BLOCK |
            VALKEYMODULE_CALL_ARGV_ERRORS_AS_REPLIES |
            VALKEYMODULE_CALL_ARGV_REPLICATE;

    ValkeyModuleString **fw_argv = ValkeyModule_Alloc((argc - 2) * sizeof(ValkeyModuleString*));
    for (int i = 0 ; i < argc - 2 ; ++i) {
        fw_argv[i] = ValkeyModule_HoldString(NULL, argv[i + 2]);
    }

    forward_call_to_unblock_handler(
        ctx, (ValkeyModuleString **)blpop_argv, 3, fw_argv, argc - 2, flags, &resp_handlers);

    ValkeyModule_FreeString(NULL, blpop_argv[0]);
    ValkeyModule_FreeString(NULL, blpop_argv[2]);

    return VALKEYMODULE_OK;
}

/* simulate a blocked client replying to a thread safe context without creating a thread */
int do_fake_bg_true(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    UNUSED(argv);
    UNUSED(argc);

    ValkeyModuleBlockedClient *bc = ValkeyModule_BlockClient(ctx, NULL, NULL, NULL, 0);
    if (!bc) return ValkeyModule_ReplyWithError(ctx, "block failed");
    ValkeyModuleCtx *bctx = ValkeyModule_GetThreadSafeContext(bc);

    ValkeyModule_ReplyWithBool(bctx, 1);

    ValkeyModule_FreeThreadSafeContext(bctx);
    ValkeyModule_UnblockClient(bc, NULL);

    return VALKEYMODULE_OK;
}


/* this flag is used to work with busy commands, that might take a while
 * and ability to stop the busy work with a different command*/
static volatile int abort_flag = 0;

int slow_fg_command(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    if (argc != 2) {
        ValkeyModule_WrongArity(ctx);
        return VALKEYMODULE_OK;
    }
    long long block_time = 0;
    if (ValkeyModule_StringToLongLong(argv[1], &block_time) != VALKEYMODULE_OK) {
        ValkeyModule_ReplyWithError(ctx, "Invalid integer value");
        return VALKEYMODULE_OK;
    }

    uint64_t start_time = ValkeyModule_MonotonicMicroseconds();
    /* when not blocking indefinitely, we don't process client commands in this test. */
    int yield_flags = block_time? VALKEYMODULE_YIELD_FLAG_NONE: VALKEYMODULE_YIELD_FLAG_CLIENTS;
    g_is_in_slow_fg_command = 1;
    g_slow_epoch++;
    while (!abort_flag) {
        ValkeyModule_Yield(ctx, yield_flags, "Slow module operation");
        usleep(1000);
        if (block_time && ValkeyModule_MonotonicMicroseconds() - start_time > (uint64_t)block_time)
            break;
    }
    g_is_in_slow_fg_command = 0;

    abort_flag = 0;
    ValkeyModule_ReplyWithLongLong(ctx, 1);
    return VALKEYMODULE_OK;
}

int stop_slow_fg_command(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    VALKEYMODULE_NOT_USED(argv);
    VALKEYMODULE_NOT_USED(argc);
    abort_flag = 1;
    ValkeyModule_ReplyWithLongLong(ctx, 1);
    return VALKEYMODULE_OK;
}

int get_repl_read_offset(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    VALKEYMODULE_NOT_USED(argv);
    if (argc != 1) return ValkeyModule_WrongArity(ctx);

    ValkeyModuleServerInfoData *info = ValkeyModule_GetServerInfo(ctx, "replication");
    int err = VALKEYMODULE_OK;
    long long offset = ValkeyModule_ServerInfoGetFieldSigned(info, "slave_read_repl_offset", &err);
    ValkeyModule_FreeServerInfo(ctx, info);
    if (err != VALKEYMODULE_OK) return ValkeyModule_ReplyWithError(ctx, "replication offset unavailable");
    return ValkeyModule_ReplyWithLongLong(ctx, offset);
}

/* used to enable or disable slow operation in do_bg_rm_call */
static int set_slow_bg_operation(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    if (argc != 2) {
        ValkeyModule_WrongArity(ctx);
        return VALKEYMODULE_OK;
    }
    long long ll;
    if (ValkeyModule_StringToLongLong(argv[1], &ll) != VALKEYMODULE_OK) {
        ValkeyModule_ReplyWithError(ctx, "Invalid integer value");
        return VALKEYMODULE_OK;
    }
    g_slow_bg_operation = ll;
    ValkeyModule_ReplyWithSimpleString(ctx, "OK");
    return VALKEYMODULE_OK;
}

/* used to test if we reached the slow operation in do_bg_rm_call */
static int is_in_slow_bg_operation(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    UNUSED(argv);
    if (argc != 1) {
        ValkeyModule_WrongArity(ctx);
        return VALKEYMODULE_OK;
    }

    ValkeyModule_ReplyWithLongLong(ctx, g_is_in_slow_bg_operation);
    return VALKEYMODULE_OK;
}

static void timer_callback(ValkeyModuleCtx *ctx, void *data)
{
    UNUSED(ctx);

    ValkeyModuleBlockedClient *bc = data;

    // Get module context
    ValkeyModuleCtx *reply_ctx = ValkeyModule_GetThreadSafeContext(bc);

    // Reply to client
    ValkeyModule_ReplyWithSimpleString(reply_ctx, "OK");

    // Unblock client
    ValkeyModule_UnblockClient(bc, NULL);

    // Free the module context
    ValkeyModule_FreeThreadSafeContext(reply_ctx);
}

/* unblock_by_timer <period_ms> <timeout_ms>
 * period_ms is the period of the timer.
 * timeout_ms is the blocking timeout. */
int unblock_by_timer(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc)
{
    if (argc != 3)
        return ValkeyModule_WrongArity(ctx);

    long long period;
    long long timeout;
    if (ValkeyModule_StringToLongLong(argv[1],&period) != VALKEYMODULE_OK)
        return ValkeyModule_ReplyWithError(ctx,"ERR invalid period");
    if (ValkeyModule_StringToLongLong(argv[2],&timeout) != VALKEYMODULE_OK) {
        return ValkeyModule_ReplyWithError(ctx,"ERR invalid timeout");
    }

    ValkeyModuleBlockedClient *bc = ValkeyModule_BlockClient(ctx, NULL, NULL, NULL, timeout);
    ValkeyModule_CreateTimer(ctx, period, timer_callback, bc);
    return VALKEYMODULE_OK;
}

int ValkeyModule_OnLoad(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    VALKEYMODULE_NOT_USED(argv);
    VALKEYMODULE_NOT_USED(argc);

    if (ValkeyModule_Init(ctx, "blockedclient", 1, VALKEYMODULE_APIVER_1)== VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    /* "handle-forkless" lets the server use forkless saves with this module loaded. */
    if (argc >= 1 && !strcasecmp(ValkeyModule_StringPtrLen(argv[0], NULL), "handle-forkless"))
        ValkeyModule_SetModuleOptions(ctx, VALKEYMODULE_OPTIONS_HANDLE_FORKLESS);

    if (ValkeyModule_CreateCommand(ctx, "acquire_gil", acquire_gil, "", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "yield_race", yield_race, "", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "lock_after_slow", lock_after_slow, "", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "trylock_gil_thread", trylock_gil_thread, "allow-busy", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "gil_thread_progress", gil_thread_progress, "allow-busy", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "gil_spin_start", gil_spin_start, "", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "gil_spin_stop", gil_spin_stop, "", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "gil_spin_count", gil_spin_count, "", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "gil_spin_running", gil_spin_running, "", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "do_rm_call", do_rm_call,
                                  "write", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "do_rm_call_async", do_rm_call_async,
                                  "write", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "do_vm_call_argv_async", do_vm_call_argv_async,
                                  "write", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "do_vm_call_argv_async_no_replicate", do_vm_call_argv_async,
                                  "write", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "do_rm_call_async_on_thread", do_rm_call_async_on_thread,
                                      "write", 0, 0, 0) == VALKEYMODULE_ERR)
            return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "do_vm_call_argv_async_on_thread", do_vm_call_argv_async_on_thread,
                                      "write", 0, 0, 0) == VALKEYMODULE_ERR)
            return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "do_rm_call_async_script_mode", do_rm_call_async,
                                  "write", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "do_vm_call_argv_async_script_mode", do_vm_call_argv_async,
                                  "write", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "do_rm_call_async_no_replicate", do_rm_call_async,
                                  "write", 0, 0, 0) == VALKEYMODULE_ERR)
            return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "do_rm_call_fire_and_forget", do_rm_call_async_fire_and_forget,
                                  "write", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "do_vm_call_argv_fire_and_forget", do_vm_call_argv_async_fire_and_forget,
                                  "write", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "wait_and_do_rm_call", wait_and_do_rm_call_async,
                                  "write", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "wait_and_do_vm_call_argv", wait_and_do_vm_call_argv_async,
                                  "write", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "blpop_and_set_multiple_keys_with_rm_call", blpop_and_set_multiple_keys_with_rm_call,
                                      "write", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "blpop_and_set_multiple_keys_with_vm_call_argv", blpop_and_set_multiple_keys_with_vm_call_argv,
                                      "write", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "do_bg_rm_call", do_bg_rm_call, "", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "do_bg_rm_call_format", do_bg_rm_call, "", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "do_fake_bg_true", do_fake_bg_true, "", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "slow_fg_command", slow_fg_command,"", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "stop_slow_fg_command", stop_slow_fg_command,"allow-busy", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "get_repl_read_offset", get_repl_read_offset, "allow-busy", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "set_slow_bg_operation", set_slow_bg_operation, "allow-busy", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "is_in_slow_bg_operation", is_in_slow_bg_operation, "allow-busy", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "unblock_by_timer", unblock_by_timer, "", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "postponed_unmatched_thread", postponed_unmatched_thread, "", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    if (ValkeyModule_CreateCommand(ctx, "postponed_unmatched_free", postponed_unmatched_free, "", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;

    return VALKEYMODULE_OK;
}
