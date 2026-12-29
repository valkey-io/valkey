/* Allocates and frees memory in threads other than the one executing the command. */
#include "valkeymodule.h"
#include <pthread.h>

static void *mem = NULL;

static void *threadAlloc(void *arg) {
    mem = ValkeyModule_Alloc(*(long long *)arg);
    return NULL;
}

static void *threadFree(void *arg) {
    (void)arg;
    ValkeyModule_Free(mem);
    mem = NULL;
    return NULL;
}

static void runInThread(void *(*fn)(void *), void *arg) {
    pthread_t tid;
    int err = pthread_create(&tid, NULL, fn, arg);
    ValkeyModule_Assert(err == 0);
    err = pthread_join(tid, NULL);
    ValkeyModule_Assert(err == 0);
}

/* THREADMEM.ALLOC <bytes> */
static int threadmem_alloc(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    long long size;
    if (argc != 2) return ValkeyModule_WrongArity(ctx);
    if (ValkeyModule_StringToLongLong(argv[1], &size) != VALKEYMODULE_OK || size <= 0)
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid size");
    if (mem) return ValkeyModule_ReplyWithError(ctx, "ERR already allocated");
    runInThread(threadAlloc, &size);
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

/* THREADMEM.FREE */
static int threadmem_free(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    (void)argv;
    if (argc != 1) return ValkeyModule_WrongArity(ctx);
    runInThread(threadFree, NULL);
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

int ValkeyModule_OnLoad(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    (void)argv;
    (void)argc;
    if (ValkeyModule_Init(ctx, "threadmem", 1, VALKEYMODULE_APIVER_1) == VALKEYMODULE_ERR) return VALKEYMODULE_ERR;
    if (ValkeyModule_CreateCommand(ctx, "threadmem.alloc", threadmem_alloc, "", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;
    if (ValkeyModule_CreateCommand(ctx, "threadmem.free", threadmem_free, "", 0, 0, 0) == VALKEYMODULE_ERR)
        return VALKEYMODULE_ERR;
    return VALKEYMODULE_OK;
}

int ValkeyModule_OnUnload(ValkeyModuleCtx *ctx) {
    (void)ctx;
    ValkeyModule_Free(mem);
    return VALKEYMODULE_OK;
}
