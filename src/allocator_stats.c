/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */
/*
 * The allocator stats thread.
 *
 * A jemalloc stats refresh merges every arena's stats under jemalloc's ctl mutex, which every
 * stats read also takes. With many arenas this takes milliseconds, so a dedicated thread refreshes
 * and reads the stats every 100 ms, and the main thread only copies its latest sample.
 */

#include "server.h"
#include "allocator_stats.h"
#include <sys/select.h>

#if defined(USE_JEMALLOC)

#define STATS_THREAD_PERIOD_US 100000
#define STATS_THREAD_STOP_WAIT_MS 300 /* The longest that allocatorStatsStopThread() waits. */

typedef struct allocatorStatsSample {
    allocatorStats stats;
    jemallocBinUsageData *bins; /* The usage of each small bin. NULL when stats_nbins is 0. */
} allocatorStatsSample;

static bool stats_thread_running; /* False before allocatorStatsStart() and in a forked child. */
static pthread_mutex_t stats_mutex = PTHREAD_MUTEX_INITIALIZER;
static allocatorStatsSample *stats_latest; /* Last published sample. */
static allocatorStatsSample *stats_next;   /* Space for the next sample. */
static unsigned stats_nbins;               /* Small bins in a sample. 0 in builds without active defrag. */

static _Atomic bool stats_thread_stop;    /* Set by allocatorStatsStopThread(), to ask the thread to stop. */
static _Atomic bool stats_thread_stopped; /* Set by the stats thread, once it has stopped. */

/* Update the statistics cached by mallctl. This merges the stats of every arena. */
static void allocatorStatsRefresh(void) {
    /* Look up the "epoch" key once. The first call runs on the main thread at start-up,
     * before the allocator stats thread exists. */
    static size_t mib[1], miblen = 0;
    if (!miblen) {
        miblen = 1; /* The size of the mib array. */
        int rc = je_mallctlnametomib("epoch", mib, &miblen);
        serverAssert(rc == 0);
    }

    uint64_t epoch = 1;
    size_t sz = sizeof(epoch);
    je_mallctlbymib(mib, miblen, &epoch, &sz, &epoch, sz);
}

/* Read the memory totals from the last stats refresh into 'stats'. */
static void sampleAllocatorTotals(allocatorStats *stats) {
    size_t sz;
    stats->allocated = stats->resident = stats->active = 0;
    /* Unlike RSS, this does not include RSS from shared libraries and other non
     * heap mappings. */
    sz = sizeof(stats->resident);
    je_mallctl("stats.resident", &stats->resident, &sz, NULL, 0);
    /* Unlike resident, this doesn't not include the pages jemalloc reserves
     * for re-use (purge will clean that). */
    sz = sizeof(stats->active);
    je_mallctl("stats.active", &stats->active, &sz, NULL, 0);
    /* Unlike zmalloc_used_memory, this matches the stats.resident by taking
     * into account all allocations done by this process (not only zmalloc). */
    sz = sizeof(stats->allocated);
    je_mallctl("stats.allocated", &stats->allocated, &sz, NULL, 0);

    /* Muzzy represents memory released with `madvised(..., MADV_FREE)`.
     * These pages will show as RSS for the process, until the OS decides to re-use them. */
    size_t pmuzzy = 0, page = 0;
    sz = sizeof(pmuzzy);
    je_mallctl("stats.arenas." STRINGIFY(MALLCTL_ARENAS_ALL) ".pmuzzy", &pmuzzy, &sz, NULL, 0);
    sz = sizeof(page);
    je_mallctl("arenas.page", &page, &sz, NULL, 0);
    stats->muzzy = pmuzzy * page;
}

#define ARENA_TO_QUERY MALLCTL_ARENAS_ALL

/* A precomputed key for querying a jemalloc statistic. je_mallctlbymib() with the key avoids
 * the name lookup that je_mallctl() does on every call. */
typedef struct jeMallctlKey {
    size_t key[6]; /* The precomputed key used to query jemalloc statistics. */
    size_t keylen; /* The length of the key array. */
} jeMallctlKey;

/* Stores MIB (Management Information Base) keys for jemalloc bin queries.
 *
 * This struct holds precomputed `jeMallctlKey` values for querying various
 * jemalloc bin-related statistics efficiently.
 */
typedef struct jeBinInfoKeys {
    jeMallctlKey curr_slabs;    /* Key to query the current number of slabs in the bin. */
    jeMallctlKey nonfull_slabs; /* Key to query the number of non-full slabs in the bin. */
    jeMallctlKey curr_regs;     /* Key to query the current number of regions in the bin. */
} jeBinInfoKeys;

static const jeBinInfo *stats_bin_info; /* The region size and regions per slab of each small bin. */
static jeBinInfoKeys *stats_bin_keys;   /* The query keys of each small bin. */

/* Extract key that corresponds to the given name for fast query. This should be called once for each key_name */
static void jeQueryKeyInit(const char *key_name, jeMallctlKey *key_info) {
    key_info->keylen = sizeof(key_info->key) / sizeof(key_info->key[0]);
    int rc = je_mallctlnametomib(key_name, key_info->key, &key_info->keylen);
    serverAssert(rc == 0);
}

/* Query jemalloc control interface using previously extracted key (with jeQueryKeyInit) instead of name string.
 * This interface (named MIB in jemalloc) is faster as it avoids string dict lookup at run-time.
 * A jemalloc built without stats fails the query and leaves 'value' unchanged. */
static void jeQueryCtlInterface(const jeMallctlKey *key_info, size_t *value) {
    size_t sz = sizeof(*value);
    je_mallctlbymib(key_info->key, key_info->keylen, value, &sz, NULL, 0);
}

static void binQueryHelperInitialization(jeBinInfoKeys *helper, unsigned bin_index) {
    char mallctl_name[128];

    /* Mib of fetch number of used regions in the bin */
    snprintf(mallctl_name, sizeof(mallctl_name), "stats.arenas." STRINGIFY(ARENA_TO_QUERY) ".bins.%d.curregs", bin_index);
    jeQueryKeyInit(mallctl_name, &helper->curr_regs);
    /* Mib of fetch number of current slabs in the bin */
    snprintf(mallctl_name, sizeof(mallctl_name), "stats.arenas." STRINGIFY(ARENA_TO_QUERY) ".bins.%d.curslabs", bin_index);
    jeQueryKeyInit(mallctl_name, &helper->curr_slabs);
    /* Mib of fetch nonfull slabs */
    snprintf(mallctl_name, sizeof(mallctl_name), "stats.arenas." STRINGIFY(ARENA_TO_QUERY) ".bins.%d.nonfull_slabs", bin_index);
    jeQueryKeyInit(mallctl_name, &helper->nonfull_slabs);
}

/* Get the small bins from allocator_defrag, and look up the query keys of each bin.
 * Only active defrag uses the bin usage, so builds without it have no bins to sample. */
static void initBinSampling(void) {
    stats_bin_info = allocatorDefragGetBinInfo(&stats_nbins);
    if (stats_nbins == 0) return;
    stats_bin_keys = zcalloc_num(stats_nbins, sizeof(jeBinInfoKeys));
    for (unsigned j = 0; j < stats_nbins; j++) {
        /* init bin specific fast query keys */
        binQueryHelperInitialization(&stats_bin_keys[j], j);
    }
}

/* Read the usage of each small bin from the last stats refresh into 'usage'.
 *
 * return total size of consumed memory in unused regs in small bins (AKA external fragmentation).
 */
static unsigned long sampleBinUsage(jemallocBinUsageData *usage) {
    unsigned long frag = 0;
    for (unsigned j = 0; j < stats_nbins; j++) {
        const jeBinInfo *bin_info = &stats_bin_info[j];
        jeBinInfoKeys *info_keys = &stats_bin_keys[j];
        jemallocBinUsageData *bin_usage = &usage[j];

        /* Number of current slabs in the bin */
        jeQueryCtlInterface(&info_keys->curr_regs, &bin_usage->curr_regs);
        /* Number of current slabs in the bin */
        jeQueryCtlInterface(&info_keys->curr_slabs, &bin_usage->curr_slabs);
        /* Number of non full slabs in the bin */
        jeQueryCtlInterface(&info_keys->nonfull_slabs, &bin_usage->curr_nonfull_slabs);

        /* Calculate the fragmentation bytes for the current bin and add it to the total. Another
         * thread can refresh the stats between the reads above (MEMORY MALLOC-STATS does), so
         * skip a bin whose counts would give a negative result. */
        size_t slab_regs = bin_info->nregs * bin_usage->curr_slabs;
        if (slab_regs > bin_usage->curr_regs) frag += (slab_regs - bin_usage->curr_regs) * bin_info->reg_size;
    }
    return frag;
}

static void allocatorStatsPostforkChild(void) {
    stats_thread_running = false;
}

static allocatorStatsSample *createStatsSample(void) {
#if defined(HAVE_DEFRAG)
    serverAssert(stats_nbins > 0); // ensure nbins was initialized first
#endif
    allocatorStatsSample *sample = zcalloc(sizeof(*sample));
    if (stats_nbins > 0) sample->bins = zcalloc(stats_nbins * sizeof(jemallocBinUsageData));
    return sample;
}

/* Refresh the stats and read the totals and the usage of every bin into 'sample'. */
static void takeStatsSample(allocatorStatsSample *sample) {
    allocatorStats *stats = &sample->stats;
    stats->start = getMonotonicUs();
    allocatorStatsRefresh();
    sampleAllocatorTotals(stats);
    stats->frag_smallbins_bytes = sampleBinUsage(sample->bins);
}

static void *allocatorStatsThreadMain(void *arg) {
    UNUSED(arg);
    valkey_set_thread_title("allocator_stats");
    /* Like the bio threads: stay off the main thread's CPU and leave SIGALRM to it. */
    serverSetCpuAffinity(server.bio_cpulist);
    sigset_t sigset;
    sigemptyset(&sigset);
    sigaddset(&sigset, SIGALRM);
    pthread_sigmask(SIG_BLOCK, &sigset, NULL);

    while (1) {
        /* Wake on a fixed 100 ms grid, so the time a sample takes doesn't add to the period. */
        const uint64_t ONE_MS = 1000; // avoid double collection in a single us.
        uint64_t delay_us = ONE_MS + STATS_THREAD_PERIOD_US - (getMonotonicUs() % STATS_THREAD_PERIOD_US);
        usleep(delay_us);
        if (atomic_load_explicit(&stats_thread_stop, memory_order_relaxed)) {
            /* Stop here, where the thread holds no lock. It doesn't exit, because a thread's
             * exit runs jemalloc's cleanup, which uses memory and takes locks. */
            atomic_store_explicit(&stats_thread_stopped, true, memory_order_relaxed);
            while (1) pause();
        }
        takeStatsSample(stats_next);

        /* Publish the new sample, and reuse the previous one for the next. Only this thread
         * changes stats_latest, so it reads it here without the lock. */
        allocatorStatsSample *prev = stats_latest;
        pthread_mutex_lock(&stats_mutex);
        stats_latest = stats_next;
        pthread_mutex_unlock(&stats_mutex);
        stats_next = prev;
    }
    return NULL;
}

/* Start the stats thread. Call it after allocatorDefragInit(), which sizes the bin usage. */
void allocatorStatsStart(void) {
    initBinSampling();
    stats_latest = createStatsSample();
    stats_next = createStatsSample();
    /* Take the first sample here, so that there is always one to copy. */
    takeStatsSample(stats_latest);

    int pthread_rc = pthread_atfork(NULL, NULL, allocatorStatsPostforkChild);
    serverAssert(pthread_rc == 0); // Fails only without memory

    pthread_t thread_id;
    pthread_attr_t attr;
    pthread_rc = pthread_attr_init(&attr);
    serverAssert(pthread_rc == 0); // Can't fail in linux
    pthread_rc = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    serverAssert(pthread_rc == 0); // Can't fail in linux
    pthread_rc = pthread_create(&thread_id, &attr, &allocatorStatsThreadMain, NULL);
    serverAssert(pthread_rc == 0); // Very unlikely to fail (big issues if we can't start a thread)
    pthread_rc = pthread_attr_destroy(&attr);
    serverAssert(pthread_rc == 0); // Can't fail in linux
    stats_thread_running = true;
}

/* Stop the stats thread, so that it doesn't use memory during the crash report's memory test.
 * The thread stops by itself at its next wake-up. Wait for that, but not for long: it never
 * comes when the stats thread is the one that crashed, or when it is blocked on a lock that
 * the crashed thread or a killed thread holds. */
void allocatorStatsStopThread(void) {
    if (!stats_thread_running) return;
    atomic_store_explicit(&stats_thread_stop, true, memory_order_relaxed);
    for (int ms = 0; ms < STATS_THREAD_STOP_WAIT_MS; ms++) {
        if (atomic_load_explicit(&stats_thread_stopped, memory_order_relaxed)) return;
        struct timeval tv = {.tv_sec = 0, .tv_usec = 1000};
        select(0, NULL, NULL, NULL, &tv); /* usleep isn't listed as signal safe */
    }
}

/* Copy the latest sample: the totals into 'stats', and the usage of each small bin into
 * 'bin_usage'. Either can be NULL. Both are copied under the lock, so they come from the
 * same sample, and the stats thread can't refill that sample during the copy.
 * A forked child has no stats thread, so there 'stats' gets the totals from before the fork
 * and 'bin_usage' is left unchanged.
 * Callers hold the GIL. */
void allocatorStatsGet(allocatorStats *stats, jemallocBinUsageData *bin_usage) {
    if (!server.crashed && stats_thread_running) {
        pthread_mutex_lock(&stats_mutex);
        if (stats) *stats = stats_latest->stats;
        if (bin_usage && stats_nbins > 0) memcpy(bin_usage, stats_latest->bins, stats_nbins * sizeof(jemallocBinUsageData));
        pthread_mutex_unlock(&stats_mutex);
    } else if (stats) {
        /* Without the lock: before allocatorStatsStart(), in a forked child, or in a crash report. */
        *stats = stats_latest ? stats_latest->stats : (allocatorStats){0};
    }
}

#else

void allocatorStatsStart(void) {
}

void allocatorStatsStopThread(void) {
}

/* Other allocators don't report these stats. */
void allocatorStatsGet(allocatorStats *stats, jemallocBinUsageData *bin_usage) {
    UNUSED(bin_usage);
    if (!stats) return;
    memset(stats, 0, sizeof(*stats));
    stats->start = getMonotonicUs();
}

#endif
