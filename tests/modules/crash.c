#include "valkeymodule.h"

#include <pthread.h>
#include <signal.h>
#include <strings.h>
#include <sys/mman.h>
#include <unistd.h>
#ifdef __GLIBC__
#include <ucontext.h>
#endif

#define UNUSED(V) ((void) V)

void assertCrash(ValkeyModuleInfoCtx *ctx, int for_crash_report) {
    UNUSED(ctx);
    UNUSED(for_crash_report);
    ValkeyModule_Assert(0);
}

void segfaultCrash(ValkeyModuleInfoCtx *ctx, int for_crash_report) {
    UNUSED(ctx);
    UNUSED(for_crash_report);
    /* Compiler gives warnings about writing to a random address
     * e.g "*((char*)-1) = 'x';". As a workaround, we map a read-only area
     * and try to write there to trigger segmentation fault. */
    char *p = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    *p = 'x';
}

int keyspaceSegfaultCrash(ValkeyModuleCtx *ctx, int type, const char *event, ValkeyModuleString *key) {
    UNUSED(ctx);
    UNUSED(type);
    UNUSED(event);
    UNUSED(key);
    segfaultCrash(NULL, 0);
    return VALKEYMODULE_OK;
}

static int call_bad_function = 0;

void *crashingThread(void *arg) {
    UNUSED(arg);
    if (call_bad_function) {
        /* Not NULL: the unwinder stops at a zero PC, but faults on reading this one. */
        void (*volatile bad_function)(void) = (void (*)(void))0x10;
        bad_function();
    } else {
        segfaultCrash(NULL, 0);
    }
    return NULL;
}

/* Crash the main thread, then crash a second thread while the main thread is
 * writing the crash report. */
void secondThreadCrash(ValkeyModuleInfoCtx *ctx, int for_crash_report) {
    if (!for_crash_report) segfaultCrash(ctx, for_crash_report);

    /* Keep the report open until the test sends SIGALRM. It's blocked until
     * sigsuspend(), so it isn't lost if it arrives early. */
    sigset_t mask, old_mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGALRM);
    pthread_sigmask(SIG_BLOCK, &mask, &old_mask);

    pthread_t tid;
    if (pthread_create(&tid, NULL, crashingThread, NULL) == 0) sigsuspend(&old_mask);
    pthread_sigmask(SIG_SETMASK, &old_mask, NULL);
}

#ifdef __GLIBC__
static void segfaultOnContext(void) {
    segfaultCrash(NULL, 0);
}

/* Crash the main thread, then crash again inside the report with the stack pointer
 * right below an unreadable page, so that dumping the stack content crashes too. */
void recursionLimitCrash(ValkeyModuleInfoCtx *ctx, int for_crash_report) {
    if (!for_crash_report) segfaultCrash(ctx, for_crash_report);

    size_t stack_size = 1024 * 1024;
    size_t guard_size = sysconf(_SC_PAGESIZE);
    char *stack = mmap(NULL, stack_size + guard_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (stack == MAP_FAILED || mprotect(stack + stack_size, guard_size, PROT_NONE) != 0) return;

    static ucontext_t context;
    getcontext(&context);
    context.uc_stack.ss_sp = stack;
    context.uc_stack.ss_size = stack_size;
    context.uc_link = NULL;
    makecontext(&context, segfaultOnContext, 0);
    setcontext(&context);
}
#endif

int ValkeyModule_OnLoad(ValkeyModuleCtx *ctx, ValkeyModuleString **argv, int argc) {
    VALKEYMODULE_NOT_USED(argv);
    VALKEYMODULE_NOT_USED(argc);
    if (ValkeyModule_Init(ctx,"infocrash",1,VALKEYMODULE_APIVER_1)
            == VALKEYMODULE_ERR) return VALKEYMODULE_ERR;
    ValkeyModule_Assert(argc == 1);
    if (!strcasecmp(ValkeyModule_StringPtrLen(argv[0], NULL), "segfault")) {
        if (ValkeyModule_RegisterInfoFunc(ctx, segfaultCrash) == VALKEYMODULE_ERR) return VALKEYMODULE_ERR;
    } else if(!strcasecmp(ValkeyModule_StringPtrLen(argv[0], NULL), "assert")) {
        if (ValkeyModule_RegisterInfoFunc(ctx, assertCrash) == VALKEYMODULE_ERR) return VALKEYMODULE_ERR;
    } else if (!strcasecmp(ValkeyModule_StringPtrLen(argv[0], NULL), "keyspace_segfault")) {
        if (ValkeyModule_SubscribeToKeyspaceEvents(ctx, VALKEYMODULE_NOTIFY_STRING, keyspaceSegfaultCrash) == VALKEYMODULE_ERR)
            return VALKEYMODULE_ERR;
    } else if (!strcasecmp(ValkeyModule_StringPtrLen(argv[0], NULL), "thread_segfault")) {
        if (ValkeyModule_RegisterInfoFunc(ctx, secondThreadCrash) == VALKEYMODULE_ERR) return VALKEYMODULE_ERR;
    } else if (!strcasecmp(ValkeyModule_StringPtrLen(argv[0], NULL), "thread_bad_function")) {
        call_bad_function = 1;
        if (ValkeyModule_RegisterInfoFunc(ctx, secondThreadCrash) == VALKEYMODULE_ERR) return VALKEYMODULE_ERR;
#ifdef __GLIBC__
    } else if (!strcasecmp(ValkeyModule_StringPtrLen(argv[0], NULL), "recursion_limit")) {
        if (ValkeyModule_RegisterInfoFunc(ctx, recursionLimitCrash) == VALKEYMODULE_ERR) return VALKEYMODULE_ERR;
#endif
    } else {
        return VALKEYMODULE_ERR;
    }

    return VALKEYMODULE_OK;
}
