/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "io_threads.h"
#include "ae.h"
#include "cluster.h"
#include "cluster_legacy.h"
#include "connhelpers.h"
#include "cluster_migrateslots.h"
#include "connection.h"
#include "queues.h"
#include "server.h"
#include <sys/resource.h>

#define IO_MPSC_QUEUE_SIZE 16384
#define IO_SPMC_QUEUE_SIZE 4096
#define IO_SPSC_QUEUE_SIZE 4096

/* QoS Swim Lanes for I/O threads
 * High priority queues: reserved for critical internal communication such as
 * cluster bus messages, slot migration, and replication streams
 * Normal priority queues: used for normal client connections
 */
typedef enum {
    /* Normal priority jobs - used for normal client connections */
    JOB_PRIORITY_NORMAL = 0,
    /* High priority jobs - used for critical internal communication such as
     * cluster bus messages, slot migration, and replication streams */
    JOB_PRIORITY_HIGH,
    /* Number of priority levels */
    JOB_PRIORITY_COUNT
} jobPriority;

static _Thread_local int thread_id = 0;
static _Thread_local mpscTicket io_thread_ticket[JOB_PRIORITY_COUNT] = {0};
/* Backlog of responses when io_shared_outbox is full. Should be rare. */
static _Thread_local list *pending_io_responses[JOB_PRIORITY_COUNT] = {NULL, NULL};
static pthread_t io_threads[IO_THREADS_MAX_NUM] = {0};
static pthread_mutex_t io_threads_mutex[IO_THREADS_MAX_NUM];
static int cur_epoll_thread = 0;
// Main -> IO: Shared Queue (Single Producer Multi Consumer) where all IO threads pull jobs from
static spmcQueue io_shared_inbox[JOB_PRIORITY_COUNT] = {0};
// IO -> Main: Response Channel (Multi Producer Single Consumer) used by IO threads to send results back to main-thread
static mpscQueue io_shared_outbox[JOB_PRIORITY_COUNT] = {0};
// Main -> IO (Thread-Specific) for tasks that must run on specific IO thread where IO threads check their private inbox before the shared queue
static spscQueue io_private_inbox[IO_THREADS_MAX_NUM] = {0};
static size_t io_jobs_submitted;
/* Every IO thread adds to io_jobs_finished after each busy loop iteration. The wrapper gives
 * it a cache line of its own, so those updates don't invalidate the line holding the
 * main-thread-only state next to it (e.g. io_jobs_submitted). */
typedef struct {
    _Alignas(CACHE_LINE_SIZE) _Atomic(size_t) value;
} io_jobs_finished_counter;
static_assert(sizeof(io_jobs_finished_counter) == CACHE_LINE_SIZE, "io_jobs_finished must occupy exactly one cache line");
static io_jobs_finished_counter io_jobs_finished;
static size_t cluster_io_pending_responses;
static int io_threads_initialized = 0;
/* Set during process exit to stop worker response retries. */
static _Atomic int io_threads_exiting = 0;
/* Each IO thread adds to its own slot on every busy loop iteration, so each slot gets a cache
 * line of its own to keep one thread's update from invalidating its neighbours' slots
 * (false sharing). Only INFO reads these. */
typedef struct {
    _Alignas(CACHE_LINE_SIZE) _Atomic long long value;
} io_thread_active_time;
static_assert(sizeof(io_thread_active_time) == CACHE_LINE_SIZE, "each used_active_time_io_thread slot must occupy exactly one cache line");
static io_thread_active_time used_active_time_io_thread[IO_THREADS_MAX_NUM];

/* Job Types for Tagged Pointers
 * We use the lower 3 bits of the pointer to store the job type.
 * Requires data pointers to be 8-byte aligned (standard for zmalloc/ptrs). */
#define JOB_TAG_MASK 0x7
#define JOB_PTR_MASK (~(uintptr_t)JOB_TAG_MASK)

static inline jobPriority getJobPriority(const client *c) {
    return (c && connIsPriority(c->conn)) ? JOB_PRIORITY_HIGH : JOB_PRIORITY_NORMAL;
}

static inline void *tagJob(void *ptr, int type) {
    return (void *)((uintptr_t)ptr | type);
}

static inline void untagJob(void *tagged_ptr, void **ptr, int *type) {
    *type = (int)((uintptr_t)tagged_ptr & JOB_TAG_MASK);
    *ptr = (void *)((uintptr_t)tagged_ptr & JOB_PTR_MASK);
}

/* Handler prototypes */
void ioThreadReadQueryFromClient(client *c);
void ioThreadWriteToClient(client *c);
void ioThreadFreeArgv(robj **argv);
void ioThreadPoll(aeEventLoop *el);
static void ioThreadAccept(client *c);

int inMainThread(void) {
    return thread_id == 0;
}

int getCurTid(void) {
    return thread_id;
}

void commitIOJobs(void) {
    for (int i = 1; i < server.active_io_threads_num; i++) {
        spscCommit(&io_private_inbox[i]);
    }
}

/* Jobs sent but not yet processed by IO threads. */
static size_t getPendingIOThreadsJobs(void) {
    return io_jobs_submitted - atomic_load_explicit(&io_jobs_finished.value, memory_order_acquire);
}

/* Read/write jobs awaiting response from IO threads. */
static size_t getPendingIOResponsesCount(void) {
    return server.stat_io_writes_pending + server.stat_io_reads_pending + cluster_io_pending_responses;
}

/* Drains the I/O threads queue by waiting for all jobs to be processed.
 * This function must be called from the main thread. */
void drainIOThreadsQueue(void) {
    serverAssert(inMainThread());
    commitIOJobs();
    while (getPendingIOThreadsJobs()) {
        atomic_thread_fence(memory_order_acquire);
    }
}

/* Returns if there is an IO operation in progress for the given client. */
int clientHasPendingIO(client *c) {
    return c->io_read_state != CLIENT_IDLE || c->io_write_state != CLIENT_IDLE;
}

/* Wait until the IO-thread is done with the client */
void waitForClientIO(client *c) {
    /* No need to wait if the client was not offloaded to the IO thread. */
    if (c->io_read_state == CLIENT_IDLE && c->io_write_state == CLIENT_IDLE) return;

    /* Wait for read operation to complete if pending. */
    while (c->io_read_state == CLIENT_PENDING_IO) {
        atomic_thread_fence(memory_order_acquire);
    }

    /* Wait for write operation to complete if pending. */
    while (c->io_write_state == CLIENT_PENDING_IO) {
        atomic_thread_fence(memory_order_acquire);
    }

    /* Final memory barrier to ensure all changes are visible */
    atomic_thread_fence(memory_order_acquire);
}

void IOThreadsBeforeSleep(long long current_time) {
    if (server.io_threads_num == 1) return;
    serverAssert(inMainThread());

    commitIOJobs();

    if (server.io_threads_always_active) {
        /* active_all_io_threads state is for debug purposes: deactivate all threads before sleep if no pending jobs,
         * and reactivate all after sleep. We can't leave it active all the time as it will consume much CPU that will interfere with tests */
        if (server.active_io_threads_num > 1 && getPendingIOThreadsJobs() == 0) {
            for (int i = 1; i < server.active_io_threads_num; i++) {
                pthread_mutex_lock(&io_threads_mutex[i]);
            }
            server.active_io_threads_num = 1;
        }
    }

    /* If threads are not active, track main-thread active time for ignition decision */
    if (server.active_io_threads_num == 1) {
        static long long last_measurement_time = 0;
        if (current_time - last_measurement_time < 50000) return; /* Sample once in 50ms */
        last_measurement_time = current_time;
        trackInstantaneousMetric(STATS_METRIC_MAIN_THREAD_ACTIVE_TIME, server.stat_active_time, current_time, 1000000);
    }
}

#define IO_COOLDOWN_MS 1000
#define IO_SAMPLE_RATE_MS 10
#define IO_IGNITION_EVENTS 4
/* Start using I/O threads when the main thread is active for more than the below
 * defined percentage of the time. This number is picked somewhat arbitrarily but
 * needed to be low enough to make sure we start the next thread quickly while not
 * starting too many threads unnecessarily to avoid contention. */
#define IO_IGNITION_MAIN_THREAD_ACTIVE_PERCENT 30
#define BATCH_SIZE 32

void IOThreadsAfterSleep(int numevents) {
    if (server.io_threads_num == 1) return;
    serverAssert(inMainThread());
    /* Always Active Policy */
    if (server.io_threads_always_active) {
        if (numevents > 0 && server.active_io_threads_num < server.io_threads_num) {
            for (int i = server.active_io_threads_num; i < server.io_threads_num; i++) {
                pthread_mutex_unlock(&io_threads_mutex[i]);
            }
            server.active_io_threads_num = server.io_threads_num;
        }
        return;
    }

    mstime_t now = server.mstime;
    static long long last_scale_time = 0;

    /* Ignition Policy */
    if (server.active_io_threads_num == 1) {
        int should_ignite = 0;
        float main_thread_active_time = (float)getInstantaneousMetric(STATS_METRIC_MAIN_THREAD_ACTIVE_TIME) / 10000.0;
        /* Ignite IO threads when main-thread active time exceeds the threshold (30%) */
        should_ignite = (main_thread_active_time > (float)IO_IGNITION_MAIN_THREAD_ACTIVE_PERCENT);
        if (should_ignite) {
            pthread_mutex_unlock(&io_threads_mutex[1]);
            server.active_io_threads_num++;
            last_scale_time = now;
            serverLog(LL_DEBUG, "IO threads ignition: increased to %d", server.active_io_threads_num);
        }
        return;
    }

    static mstime_t last_sample_time = 0;
    static size_t spmc_size_sum = 0;
    static size_t sample_count = 0;

    /* Scaling Up/Down Policy */
    if (now - last_sample_time < IO_SAMPLE_RATE_MS) return;
    last_sample_time = now;

    spmc_size_sum += spmcSize(&io_shared_inbox[JOB_PRIORITY_NORMAL]);
    spmc_size_sum += spmcSize(&io_shared_inbox[JOB_PRIORITY_HIGH]);
    sample_count++;

    trackInstantaneousMetric(STATS_METRIC_IO_WAIT, spmc_size_sum, sample_count, 1);

    /* Decision (Every STATS_METRIC_SAMPLES Samples) */
    if (sample_count % STATS_METRIC_SAMPLES != 0) return;

    size_t avg_q_size = getInstantaneousMetric(STATS_METRIC_IO_WAIT);
    size_t active = server.active_io_threads_num;
    size_t target = active;

    /* Calculate Target */
    if (avg_q_size > 1 && active < (size_t)server.io_threads_num) {
        target++;
    } else if (avg_q_size == 0 && (now - last_scale_time > IO_COOLDOWN_MS)) {
        if (target > 1) target--;
    }

    /* Scale Up */
    if (target > active) {
        for (size_t i = active; i < target; i++) {
            pthread_mutex_unlock(&io_threads_mutex[i]);
        }
        last_scale_time = now;
        server.active_io_threads_num = target;
        serverLog(LL_DEBUG, "IO threads increased from %zu to %zu", active, target);
    }
    /* Scale Down*/
    else if (target < active) {
        int tid = active - 1;

        /* Don't suspend if work remains in the specific thread's queue... */
        if (!spscIsEmpty(&io_private_inbox[tid])) return;
        /* ...or if we are dropping to 1 thread but the global queue still has work */
        if (target == 1 && (!spmcIsEmpty(&io_shared_inbox[JOB_PRIORITY_NORMAL]) || !spmcIsEmpty(&io_shared_inbox[JOB_PRIORITY_HIGH]))) return;

        pthread_mutex_lock(&io_threads_mutex[tid]);
        server.active_io_threads_num--;
        if (server.active_io_threads_num == 1) {
            memset(&server.inst_metric[STATS_METRIC_MAIN_THREAD_ACTIVE_TIME], 0,
                   sizeof(server.inst_metric[STATS_METRIC_MAIN_THREAD_ACTIVE_TIME]));
        }
        serverLog(LL_DEBUG, "IO threads decreased from %zu to %d", active, server.active_io_threads_num);
    }
}

/* This function performs polling on the given event loop and updates the server's
 * IO fired events count and poll state. */
void ioThreadPoll(aeEventLoop *el) {
    struct timeval tvp = {0, 0};
    int num_events = aePoll(el, &tvp);
    server.io_ae_fired_events = num_events;
    atomic_store_explicit(&server.io_poll_state, AE_IO_STATE_DONE, memory_order_release);
}

static void flushPendingIOResponsesList(list **pending_list, mpscQueue *outbox, mpscTicket *ticket, int blocking) {
    if (*pending_list == NULL) return;
    listIter li;
    listNode *ln;
    listRewind(*pending_list, &li);

    while ((ln = listNext(&li))) {
        void *job = listNodeValue(ln);
        int pushed = 0;

        /* Try to enqueue. If blocking is set, retry until success. */
        do {
            pushed = mpscEnqueue(outbox, job, ticket);
            /* The main thread does not consume responses during crash or exit. */
            if (pushed || !blocking || server.crashed ||
                atomic_load_explicit(&io_threads_exiting, memory_order_acquire))
                break;
            atomic_thread_fence(memory_order_acquire);
        } while (true);

        if (pushed) {
            listDelNode(*pending_list, ln);
        } else {
            return;
        }
    }

    /* List is fully drained */
    listRelease(*pending_list);
    *pending_list = NULL;
}

static void flushPendingIOResponses(int blocking) {
    flushPendingIOResponsesList(&pending_io_responses[JOB_PRIORITY_HIGH], &io_shared_outbox[JOB_PRIORITY_HIGH], &io_thread_ticket[JOB_PRIORITY_HIGH], blocking);
    flushPendingIOResponsesList(&pending_io_responses[JOB_PRIORITY_NORMAL], &io_shared_outbox[JOB_PRIORITY_NORMAL], &io_thread_ticket[JOB_PRIORITY_NORMAL], blocking);
}

/* Define a cleanup function that will clean all thread resources */
void cleanupThreadResources(void *dummy) {
    UNUSED(dummy);

    /* Blocking flush: ensure all pending jobs are sent before thread dies */
    flushPendingIOResponses(1);

    /* Release response lists left when the flush stops early. */
    for (int i = 0; i < JOB_PRIORITY_COUNT; i++) {
        if (pending_io_responses[i]) {
            listRelease(pending_io_responses[i]);
            pending_io_responses[i] = NULL;
        }
    }

    /* Free the shared query buffer */
    freeSharedQueryBuf();
}

static inline void processTaggedSPMCJob(void *tagged_job) {
    void *data;
    int type;
    untagJob(tagged_job, &data, &type);

    switch (type) {
    case JOB_REQ_READ_CLIENT:
        ioThreadReadQueryFromClient((client *)data);
        break;
    case JOB_REQ_WRITE_CLIENT:
        ioThreadWriteToClient((client *)data);
        break;
    case JOB_REQ_FREE_OBJ:
        decrRefCount(data);
        break;
    case JOB_REQ_ACCEPT:
        ioThreadAccept((client *)data);
        break;
    case JOB_REQ_POLL:
        ioThreadPoll((aeEventLoop *)data);
        break;
    case JOB_REQ_CLUSTER_READ:
        clusterReadJob((clusterLink *)data);
        break;
    case JOB_REQ_CLUSTER_WRITE:
        clusterWriteJob((clusterLink *)data);
        break;
    case JOB_REQ_CLUSTER_ACCEPT:
        clusterAcceptJob((connection *)data);
        break;
    default:
        serverPanic("Invalid SPMC job type: %d", type);
    }
}

static void *IOThreadMain(void *myid) {
    /* The ID is the thread ID number (from 1 to server.io_threads_num-1). ID 0 is the main thread. */
    long id = (long)myid;
    char thdname[32];

    snprintf(thdname, sizeof(thdname), "io_thd_%ld", id);
    valkey_set_thread_title(thdname);
    serverSetCpuAffinity(server.server_cpulist);
    thread_id = (int)id;
    initSharedQueryBuf();
    pthread_cleanup_push(cleanupThreadResources, NULL);

    void *batch_jobs[BATCH_SIZE];
    int processed = 0;
    monotime work_start_time = 0;
    while (1) {
        /* Cancellation point so that pthread_cancel() from main thread is honored. */
        pthread_testcancel();
        size_t batch_count = 0;
        monotime prev_work_start_time = work_start_time;
        work_start_time = getMonotonicUs();
        if (processed != 0) {
            atomic_fetch_add_explicit(&used_active_time_io_thread[id].value,
                                      work_start_time - prev_work_start_time,
                                      memory_order_relaxed);
        }
        processed = 0;
        /* PRIORITY 1: Drain Private SPSC Queue (Batch Processing) */
        while ((batch_count = spscDequeueBatch(&io_private_inbox[id], batch_jobs, BATCH_SIZE)) > 0) {
            for (size_t i = 0; i < batch_count; i++) {
                void *data;
                int type;
                untagJob(batch_jobs[i], &data, &type);

                switch (type) {
                case JOB_SPSC_FREE_ARGV:
                    ioThreadFreeArgv((robj **)data);
                    break;
                case JOB_SPSC_POLL:
                    ioThreadPoll((aeEventLoop *)data);
                    break;
                default:
                    serverPanic("Invalid SPSC job type: %d", type);
                }
            }
            processed += batch_count;
        }

        /* PRIORITY 2: Shared Global Queue (SPMC)
         * Only checked after SPSC is drained. */
        void *tagged_job;
        if ((tagged_job = spmcDequeue(&io_shared_inbox[JOB_PRIORITY_HIGH])) != NULL) {
            processTaggedSPMCJob(tagged_job);
            processed++;
        }

        if ((tagged_job = spmcDequeue(&io_shared_inbox[JOB_PRIORITY_NORMAL])) != NULL) {
            processTaggedSPMCJob(tagged_job);
            processed++;
        }

        if (processed) {
            atomic_fetch_add_explicit(&io_jobs_finished.value, processed, memory_order_release);
        }

        /* If both queues were empty (no processing done), wait for signal. */
        if (processed == 0) {
            int has_pending = 0;
            for (int p = 0; p < JOB_PRIORITY_COUNT; p++) {
                if (pending_io_responses[p]) has_pending = 1;
            }
            if (unlikely(has_pending)) {
                flushPendingIOResponses(0);
            } else {
                /* If it is locked. We should block until main thread unlocks it. */
                pthread_mutex_lock(&io_threads_mutex[id]);
                pthread_mutex_unlock(&io_threads_mutex[id]);
            }
        }
    }
    pthread_cleanup_pop(0);
    return NULL;
}

long long getIOThreadActiveTimeMicroseconds(int id) {
    return atomic_load_explicit(&used_active_time_io_thread[id].value, memory_order_relaxed);
}

static void createIOThread(int id) {
    serverAssert(server.io_threads_num > 0);
    serverAssert(id > 0 && id < server.io_threads_num);

    /* Initialize the private SPSC queue for this thread */
    spscInit(&io_private_inbox[id], IO_SPSC_QUEUE_SIZE);

    pthread_t tid;
    pthread_mutex_init(&io_threads_mutex[id], NULL);
    pthread_mutex_lock(&io_threads_mutex[id]); /* Thread will be stopped. */

    pthread_attr_t attr;
    serverInitThreadAttribute(&attr);

    int err = pthread_create(&tid, &attr, IOThreadMain, (void *)(long)id);
    pthread_attr_destroy(&attr);
    if (err) {
        serverLog(LL_WARNING, "Fatal: Can't initialize IO thread, pthread_create failed with: %s", strerror(err));
        exit(1);
    }
    io_threads[id] = tid;
}

/* Terminates the IO thread specified by id. */
static void shutdownIOThread(int id) {
    int err;
    pthread_t tid = io_threads[id];
    if (tid == pthread_self()) return;
    if (tid == 0) return;

    /* Only unlock mutex for inactive threads. Active threads are already unlocked. */
    if (id >= server.active_io_threads_num) {
        pthread_mutex_unlock(&io_threads_mutex[id]);
    }
    pthread_cancel(tid);

    if ((err = pthread_join(tid, NULL)) != 0) {
        serverLog(LL_WARNING, "IO thread(tid:%lu) cannot be joined: %s", (unsigned long)tid, strerror(err));
    } else {
        serverLog(LL_NOTICE, "IO thread(tid:%lu) terminated", (unsigned long)tid);
        if (!server.crashed) debugServerAssert(!isSharedQueryBufRegistered(id));
    }
    pthread_mutex_destroy(&io_threads_mutex[id]);

    /* The joined worker's inbox may contain uncommitted JOB_SPSC_FREE_ARGV jobs. */
    if (!server.crashed) {
        spscCommit(&io_private_inbox[id]);
        void *batch[BATCH_SIZE];
        size_t batch_count;
        size_t drained = 0;
        while ((batch_count = spscDequeueBatch(&io_private_inbox[id], batch, BATCH_SIZE)) > 0) {
            for (size_t i = 0; i < batch_count; i++) {
                void *data;
                int type;
                untagJob(batch[i], &data, &type);
                switch (type) {
                case JOB_SPSC_FREE_ARGV:
                    ioThreadFreeArgv((robj **)data);
                    break;
                case JOB_SPSC_POLL:
                    serverAssert(atomic_load_explicit(&io_threads_exiting, memory_order_acquire));
                    break;
                default:
                    serverPanic("Invalid SPSC job type: %d", type);
                }
            }
            drained += batch_count;
        }
        if (drained) atomic_fetch_add_explicit(&io_jobs_finished.value, drained, memory_order_release);
    }

    spscFree(&io_private_inbox[id]);
}

void killIOThreads(void) {
    /* The main thread does not consume responses while joining workers. */
    atomic_store_explicit(&io_threads_exiting, 1, memory_order_release);
    for (int j = 1; j < server.io_threads_num; j++) { /* We don't kill thread 0, which is the main thread. */
        shutdownIOThread(j);
    }
    server.active_io_threads_num = 1;
}

int updateIOThreads(const char **err) {
    serverAssert(inMainThread());

    int prev_threads_num = 1;
    for (int i = IO_THREADS_MAX_NUM - 1; i > 0; i--) {
        if (io_threads[i]) {
            prev_threads_num = i + 1;
            break;
        }
    }
    if (prev_threads_num == server.io_threads_num) return 1;

    /* DEADLOCK PREVENTION:
     * Check if the pending workload fits in the return queue.
     * If the number of pending jobs is greater than the capacity of the Global MPSC queue,
     * the worker threads might fill the queue and block. If we enter drainIOThreadsQueue
     * in that state, we will deadlock (Main thread waits for worker, Worker waits for queue space). */
    size_t pending = getPendingIOResponsesCount();

    /* Since pending is the sum of all in-flight read/write jobs, in the worst-case scenario where
     * 100% of the traffic happens to be on one priority lane, that outbox will receive at most pending
     * responses. If pending fits within each queue's capacity, neither queue can ever overflow or cause
     * workers to block while draining*/
    if (pending > io_shared_outbox[JOB_PRIORITY_NORMAL].queue_size ||
        pending > io_shared_outbox[JOB_PRIORITY_HIGH].queue_size) {
        if (err) *err = "Can't update IO threads under load, try again later";
        return 0;
    }

    serverLog(LL_NOTICE, "Changing number of IO threads from %d to %d.", prev_threads_num, server.io_threads_num);
    drainIOThreadsQueue();

    /* Set active threads to 1, will be adjusted based on workload later. */
    for (int i = 1; i < server.active_io_threads_num; i++) {
        pthread_mutex_lock(&io_threads_mutex[i]);
    }
    if (server.active_io_threads_num > 1) {
        /* Not sampled while workers run; a stale ring re-ignites on the next loop. */
        memset(&server.inst_metric[STATS_METRIC_MAIN_THREAD_ACTIVE_TIME], 0,
               sizeof(server.inst_metric[STATS_METRIC_MAIN_THREAD_ACTIVE_TIME]));
    }
    server.active_io_threads_num = 1;

    if (server.io_threads_num > prev_threads_num) {
        initIOThreads(prev_threads_num);
    } else {
        for (int i = prev_threads_num - 1; i >= server.io_threads_num; i--) {
            /* The thread is inactive, shutdownIOThread unlocks its mutex. */
            shutdownIOThread(i);
            io_threads[i] = 0;
        }
    }
    return 1;
}

/* Initialize the data structures needed for I/O threads. */
void initIOThreads(int prev_threads_num) {
    /* Don't spawn any thread if the user selected a single thread:
     * we'll handle I/O directly from the main thread. */
    if (server.io_threads_num == 1) return;

    serverAssert(server.io_threads_num <= IO_THREADS_MAX_NUM);

    if (!io_threads_initialized) {
        server.active_io_threads_num = 1; /* We start with threads not active. */
        server.io_poll_state = AE_IO_STATE_NONE;
        server.io_ae_fired_events = 0;
        for (int p = 0; p < JOB_PRIORITY_COUNT; p++) {
            spmcInit(&io_shared_inbox[p], IO_SPMC_QUEUE_SIZE);
            mpscInit(&io_shared_outbox[p], IO_MPSC_QUEUE_SIZE);
        }
        io_jobs_submitted = 0;
        atomic_init(&io_jobs_finished.value, 0);
        cluster_io_pending_responses = 0;
        prefetchCommandsBatchInit();
        io_threads_initialized = 1;
    }

    /* Spawn and initialize the I/O threads. */
    for (int i = prev_threads_num; i < server.io_threads_num; i++) {
        createIOThread(i);
    }
}

void testOnlyInitIOThreadQueues(void) {
    for (int p = 0; p < JOB_PRIORITY_COUNT; p++) {
        if (io_shared_inbox[p].buffer) spmcFree(&io_shared_inbox[p]);
        if (io_shared_outbox[p].buffer) mpscFree(&io_shared_outbox[p]);
        if (pending_io_responses[p]) {
            listRelease(pending_io_responses[p]);
            pending_io_responses[p] = NULL;
        }
        spmcInit(&io_shared_inbox[p], IO_SPMC_QUEUE_SIZE);
        mpscInit(&io_shared_outbox[p], IO_MPSC_QUEUE_SIZE);
        io_thread_ticket[p] = (mpscTicket){0};
    }
    io_jobs_submitted = 0;
    atomic_store_explicit(&io_jobs_finished.value, 0, memory_order_relaxed);
    cluster_io_pending_responses = 0;
}

void testOnlyFreeIOThreadQueues(void) {
    for (int p = 0; p < JOB_PRIORITY_COUNT; p++) {
        if (pending_io_responses[p]) {
            listRelease(pending_io_responses[p]);
            pending_io_responses[p] = NULL;
        }
        spmcFree(&io_shared_inbox[p]);
        mpscFree(&io_shared_outbox[p]);
        io_thread_ticket[p] = (mpscTicket){0};
    }
    io_jobs_submitted = 0;
    atomic_store_explicit(&io_jobs_finished.value, 0, memory_order_relaxed);
    cluster_io_pending_responses = 0;
}

/* Fill the shared inbox so the next dispatch has to take its enqueue-failure
 * path. The queue is file-static, so tests cannot do this themselves. */
void testOnlyFillIOThreadInbox(void) {
    for (int p = 0; p < JOB_PRIORITY_COUNT; p++) {
        while (spmcEnqueue(&io_shared_inbox[p], (void *)-1)) {
            /* Keep going until the queue rejects the push. */
        }
    }
}

/* Expose the cluster pending-response count so tests can assert that a failed
 * or completed dispatch leaves no response outstanding. */
size_t testOnlyGetClusterIOPendingResponses(void) {
    return cluster_io_pending_responses;
}

/* Addresses of the IO thread counters, so unit tests can check their cache line layout. */
const void *testOnlyGetIOThreadActiveTimeSlot(int id) {
    return &used_active_time_io_thread[id].value;
}

const void *testOnlyGetIOJobsFinishedCounter(void) {
    return &io_jobs_finished.value;
}

const void *testOnlyGetIOJobsSubmittedCounter(void) {
    return &io_jobs_submitted;
}

/* This function attempts to offload the client's read to an I/O thread.
 * Returns C_OK if the read was offloaded, or if an I/O thread is already reading
 * or writing for this client, so the main thread must not read now.
 * Returns C_ERR if the client is not eligible for offloading, or the job queue
 * is full, and the main thread should read the client itself. */
int trySendReadToIOThreads(client *c) {
    if (server.active_io_threads_num <= 1) return C_ERR;
    /* Fake/teardown clients may have no connection; never offload those. */
    if (!c->conn) return C_ERR;
    /* If IO thread is still reading, return C_OK so the main thread does not race it. */
    if (c->io_read_state == CLIENT_PENDING_IO) return C_OK;
    /* A completed read must be finished by processClientIOReadsDone on the main thread
     * before we try to offload another read; do not treat it like PENDING_IO. */
    if (c->io_read_state == CLIENT_COMPLETED_IO) return C_ERR;
    if (c->io_write_state == CLIENT_PENDING_IO) return C_OK;
    /* For simplicity, don't offload replica clients reads as read traffic from replica is negligible */
    if (getClientType(c) == CLIENT_TYPE_REPLICA) return C_ERR;
    /* Keep the primary link on the main thread: readQueryFromClient drains multiple
     * full reads per event before serving other clients, and the IO-thread read path
     * does not decode the replication stream. */
    if (c->flag.primary) return C_ERR;
    /* With Lua debug client we may call connWrite directly in the main thread */
    if (c->flag.lua_debug) return C_ERR;
    /* For simplicity let the main-thread handle the blocked clients */
    if (c->flag.blocked || c->flag.unblocked) return C_ERR;
    if (c->flag.close_asap) return C_ERR;
    /* Don't offload reads for slot migration export clients. While snapshotting, the main thread
     * writes snapshot data directly via connWrite(). And while a script is busy, their commands must
     * be held back (see canParseCommand()), which is only decided right before execution on the main
     * thread. A read parsed by an IO thread before the script became busy would get -BUSY instead.
     * Read traffic from the target is negligible (mostly ACKs). */
    if (getClientType(c) == CLIENT_TYPE_SLOT_EXPORT) return C_ERR;

    c->read_flags = canParseCommand(c) ? 0 : READ_FLAGS_DONT_PARSE;
    c->read_flags |= authRequired(c) ? READ_FLAGS_AUTH_REQUIRED : 0;
    c->read_flags |= isReplicatedClient(c) ? READ_FLAGS_REPLICATED : 0;

    c->io_read_state = CLIENT_PENDING_IO;
    connSetPostponeUpdateState(c->conn, clientConnPostponeMaskFromIOState(c));

    jobPriority qidx = getJobPriority(c);
    if (unlikely(spmcEnqueue(&io_shared_inbox[qidx], tagJob(c, JOB_REQ_READ_CLIENT)) == false)) {
        c->read_flags = 0;
        c->io_read_state = CLIENT_IDLE;
        connSetPostponeUpdateState(c->conn, 0);
        return C_ERR;
    }

    io_jobs_submitted++;
    server.stat_io_reads_pending++;
    c->flag.pending_read = 1;
    return C_OK;
}

/* This function attempts to offload the client's write to an I/O thread.
 * Returns C_OK if the client's writes were successfully offloaded to an I/O thread,
 * or C_ERR if the client is not eligible for offloading. */
int trySendWriteToIOThreads(client *c) {
    if (server.active_io_threads_num <= 1) return C_ERR;
    if (!c->conn) return C_ERR;
    /* The I/O thread is already writing for this client. */
    if (c->io_write_state != CLIENT_IDLE) return C_OK;
    if (c->io_read_state == CLIENT_PENDING_IO) return C_ERR;
    /* Nothing to write */
    if (!clientHasPendingReplies(c)) return C_ERR;
    /* For simplicity, avoid offloading non-online replicas */
    if (getClientType(c) == CLIENT_TYPE_REPLICA && c->repl_data->repl_state != REPLICA_STATE_ONLINE) return C_ERR;
    /* We can't offload debugged clients as the main-thread may read at the same time  */
    if (c->flag.lua_debug) return C_ERR;
    /* Avoid offloading writes to IO thread for the slot migration export job while snapshotting.
     * During this phase, replies accumulate in the output buffer but must not be flushed
     * as concurrent IO thread writes would race with the main thread processing incoming
     * ACKs on the same client's query buffer. */
    if (c->slot_migration_job && !clusterSlotMigrationShouldInstallWriteHandler(c)) return C_ERR;

    int is_replica = getClientType(c) == CLIENT_TYPE_REPLICA;
    clientReplyBlock *block = NULL;
    if (is_replica) {
        /* Snapshot the send limit rather than the buffer tail: under reply
         * blocking the IO thread must stop at the last durable byte too. No
         * limit means nothing to send; let the main thread handle it. */
        if (!getReplicationSendLimit(&c->io_last_reply_block, &c->io_last_bufpos)) return C_ERR;
    } else {
        /* Save the last block of the reply list to io_last_reply_block and the used
         * position to io_last_bufpos. The I/O thread will write only up to
         * io_last_bufpos, regardless of the c->bufpos value. This is to prevent I/O
         * threads from reading data that might be invalid in their local CPU cache. */
        c->io_last_reply_block = listLast(c->reply);
        if (c->io_last_reply_block) {
            block = (clientReplyBlock *)listNodeValue(c->io_last_reply_block);
            c->io_last_bufpos = block->used;
        } else {
            c->io_last_bufpos = (size_t)c->bufpos;
        }
        /* Under reply blocking, stop the snapshot at the first held reply. The
         * I/O thread must not read blocked_responses: the main thread frees its
         * entries when an fsync completes, which can happen while this write is
         * in flight. */
        if (isClientReplyBufferLimited(c)) {
            const blockedResponse *br = listNodeValue(listFirst(c->reply_blocking_state.blocked_responses));
            if (br->disallowed_reply_block == NULL) {
                /* The boundary is in c->buf; every reply block comes after it. */
                c->io_last_reply_block = NULL;
                c->io_last_bufpos = min(br->disallowed_byte_offset, (size_t)c->bufpos);
            } else {
                c->io_last_reply_block = br->disallowed_reply_block;
                c->io_last_bufpos = br->disallowed_byte_offset;
            }
        }
    }

    serverAssert(c->bufpos > 0 || c->io_last_bufpos > 0 || c->io_last_reply_block || is_replica);

    /* The main-thread will update the client state after the I/O thread completes the write. */
    c->write_flags = is_replica ? WRITE_FLAGS_IS_REPLICA : 0;
    c->io_write_state = CLIENT_PENDING_IO;
    connSetPostponeUpdateState(c->conn, clientConnPostponeMaskFromIOState(c));
    void *job = tagJob(c, JOB_REQ_WRITE_CLIENT);

    jobPriority qidx = getJobPriority(c);
    if (unlikely(spmcEnqueue(&io_shared_inbox[qidx], job) == false)) {
        c->io_write_state = CLIENT_IDLE;
        connSetPostponeUpdateState(c->conn, 0);
        c->write_flags = 0;
        c->io_last_reply_block = NULL;
        c->io_last_bufpos = 0;
        return C_ERR;
    }
    /* Force new header after successful enqueue so the main thread doesn't
     * extend a header the I/O thread is currently reading. */
    if (!is_replica) {
        if (block) {
            if (block->flag.buf_encoded) block->last_header = NULL;
        } else {
            if (c->flag.buf_encoded) c->last_header = NULL;
        }
    }
    if (c->flag.pending_write) {
        listUnlinkNode(server.clients_pending_write, &c->clients_pending_write_node);
        c->flag.pending_write = 0;
    }

    io_jobs_submitted++;
    server.stat_io_writes_pending++;
    return C_OK;
}

/* Try to offload a cluster link read to an I/O thread.
 * Enqueues a tagged job onto io_shared_inbox (SPMC queue).
 * Returns C_OK if offloaded or if a job is already pending (to prevent
 *   the caller from falling back to synchronous I/O on a connection
 *   with an in-flight worker job).
 * Returns C_ERR if fallback is needed (pool inactive or spmcEnqueue fails). */
int trySendClusterReadToIOThreads(struct clusterLink *link) {
    /* If any I/O job is already in flight for this link, return C_OK
     * so the caller does NOT fall back to synchronous I/O. */
    if (link->io_read_state != CLUSTER_LINK_IO_IDLE) return C_OK;
    if (link->io_write_state != CLUSTER_LINK_IO_IDLE) {
        link->io_read_deferred = 1;
        return C_OK;
    }
    link->io_read_deferred = 0;

    /* Invariant: io_refs must be 0 when both states are IDLE. */
    serverAssert(link->io_refs == 0);

    /* clusterReadHandler() drains any queued complete packets before
     * attempting a new dispatch. */
    serverAssert(link->io_complete_bytes == 0);
    serverAssert(link->io_complete_packets == 0);

    /* The connection is not established yet. See the equivalent guard in
     * trySendClusterWriteToIOThreads() for why we return C_OK here. */
    if (connGetState(link->conn) != CONN_STATE_CONNECTED) return C_OK;

    /* No I/O thread pool available — synchronous fallback. */
    if (server.active_io_threads_num <= 1) {
        server.stat_cluster_io_main_thread_fallbacks++;
        return C_ERR;
    }

    /* Postpone connection state updates while the I/O thread operates. */
    connSetPostponeUpdateState(link->conn, 1);

    /* Transition link to pending-read state. */
    link->io_read_state = CLUSTER_LINK_IO_PENDING;
    link->io_refs++;
    link->rcvbuf_alloc_at_dispatch = link->rcvbuf_alloc;

    /* Enqueue the read job. */
    if (unlikely(spmcEnqueue(&io_shared_inbox[JOB_PRIORITY_HIGH], tagJob(link, JOB_REQ_CLUSTER_READ)) == false)) {
        /* Rollback on enqueue failure. */
        link->io_read_state = CLUSTER_LINK_IO_IDLE;
        link->io_refs--;
        connSetPostponeUpdateState(link->conn, 0);
        server.stat_cluster_io_main_thread_fallbacks++;
        return C_ERR;
    }

    io_jobs_submitted++;
    cluster_io_pending_responses++;
    return C_OK;
}

/* Try to offload a cluster link write to an I/O thread.
 * Enqueues a tagged job onto io_shared_inbox after snapshotting the current
 * head offset and the last queue node visible to the worker. New messages
 * appended by clusterSendMessage during the write stay queued on the main
 * thread and are picked up by a later dispatch.
 * Returns C_OK if offloaded or if a job is already pending (to prevent
 *   the caller from falling back to synchronous I/O on a connection
 *   with an in-flight worker job).
 * Returns C_ERR if fallback is needed (pool inactive or spmcEnqueue fails). */
int trySendClusterWriteToIOThreads(struct clusterLink *link) {
    listNode *last_send_block;

    /* If any I/O job is already in flight for this link, return C_OK
     * so the caller does NOT fall back to synchronous I/O. */
    if (link->io_write_state != CLUSTER_LINK_IO_IDLE) return C_OK;
    if (link->io_read_state != CLUSTER_LINK_IO_IDLE) return C_OK;

    /* Invariant: io_refs must be 0 when both states are IDLE. */
    serverAssert(link->io_refs == 0);

    /* Nothing to write. */
    if (listLength(link->send_msg_queue) == 0) return C_OK;

    /* The connection is still being established (TCP connect or TLS handshake
     * in progress). Don't dispatch: connWrite() fails with a non-EAGAIN error
     * on a connection that isn't connected yet, the worker reports
     * CLUSTER_IO_WRITE_ERROR and the completion handler turns that into a link
     * teardown, so a slow handshake would kill the link. Nothing is stranded:
     * the caller installed the write handler and the connection layer drives it
     * once the handshake completes. Return C_OK so the caller neither retries
     * synchronously (which fails the same way, see clusterWriteHandler) nor
     * records a main-thread fallback. */
    if (connGetState(link->conn) != CONN_STATE_CONNECTED) return C_OK;

    /* No I/O thread pool available — synchronous fallback. */
    if (server.active_io_threads_num <= 1) {
        server.stat_cluster_io_main_thread_fallbacks++;
        return C_ERR;
    }

    /* Yield one dispatch to a read skipped earlier: WRITE_BARRIER fires writable
     * first, so a never-empty send queue would re-claim the link and never read. */
    if (link->io_read_deferred) {
        link->io_read_deferred = 0;
        return C_OK;
    }

    last_send_block = listLast(link->send_msg_queue);
    serverAssert(last_send_block != NULL);

    /* Postpone connection state updates while the I/O thread operates. */
    connSetPostponeUpdateState(link->conn, 1);

    /* Snapshot the canonical queue for one write job. */
    link->io_last_send_block = last_send_block;
    link->io_head_offset = link->head_msg_send_offset;
    link->io_nodes_sent = 0;

    /* Transition link to pending-write state. */
    link->io_write_state = CLUSTER_LINK_IO_PENDING;
    link->io_refs++;

    /* Enqueue the write job. */
    if (unlikely(spmcEnqueue(&io_shared_inbox[JOB_PRIORITY_HIGH], tagJob(link, JOB_REQ_CLUSTER_WRITE)) == false)) {
        link->io_write_state = CLUSTER_LINK_IO_IDLE;
        link->io_refs--;
        link->io_last_send_block = NULL;
        link->io_head_offset = 0;
        link->io_nodes_sent = 0;
        connSetPostponeUpdateState(link->conn, 0);
        server.stat_cluster_io_main_thread_fallbacks++;
        return C_ERR;
    }

    io_jobs_submitted++;
    cluster_io_pending_responses++;
    return C_OK;
}

/* Try to offload a cluster TLS accept to an I/O thread.
 * Called from clusterAcceptHandler BEFORE any clusterLink exists.
 * Returns C_OK if offloaded, C_ERR if fallback is needed. */
int trySendClusterAcceptToIOThreads(connection *conn) {
    if (!(conn->flags & CONN_FLAG_ALLOW_ACCEPT_OFFLOAD)) return C_ERR;
    /* A cluster accept job is already in flight for this connection. */
    if (conn->flags & CONN_FLAG_ACCEPT_OFFLOAD_PENDING) return C_OK;
    if (server.active_io_threads_num <= 1) {
        server.stat_cluster_io_main_thread_fallbacks++;
        return C_ERR;
    }

    conn->flags |= CONN_FLAG_ACCEPT_OFFLOAD_PENDING;
    connSetPostponeUpdateState(conn, 1);
    connIncrRefs(conn);

    if (unlikely(spmcEnqueue(&io_shared_inbox[JOB_PRIORITY_HIGH], tagJob(conn, JOB_REQ_CLUSTER_ACCEPT)) == false)) {
        connDecrRefs(conn);
        connSetPostponeUpdateState(conn, 0);
        conn->flags &= ~CONN_FLAG_ACCEPT_OFFLOAD_PENDING;
        server.stat_cluster_io_main_thread_fallbacks++;
        return C_ERR;
    }

    io_jobs_submitted++;
    cluster_io_pending_responses++;
    return C_OK;
}

/* Internal function to free the client's argv in an IO thread. */
void ioThreadFreeArgv(robj **argv) {
    int last_arg = 0;
    for (int i = 0;; i++) {
        robj *o = argv[i];
        if (o == NULL) {
            continue;
        }

        /* The main-thread set the refcount to 0 to indicate that this is the last argument to free */
        if (objectGetRefcount(o) == 0) {
            last_arg = 1;
            o->refcount = 1;
        }

        decrRefCount(o);

        if (last_arg) {
            break;
        }
    }

    zfree(argv);
}

/* This function attempts to offload the client's argv to an IO thread.
 * Returns C_OK if the client's argv were successfully offloaded to an IO thread,
 * C_ERR otherwise. */
int tryOffloadFreeArgvToIOThreads(client *c, int argc, robj **argv) {
    if (server.active_io_threads_num <= 1 || argc == 0) {
        return C_ERR;
    }

    int target_id = c->cur_tid;
    if (target_id < 1 || target_id >= server.active_io_threads_num) {
        target_id = (c->id % (server.active_io_threads_num - 1)) + 1;
    }

    if (spscIsFull(&io_private_inbox[target_id])) {
        return C_ERR;
    }

    int last_arg_to_free = -1;

    /* Prepare the argv */
    for (int j = 0; j < argc; j++) {
        if (argv[j]->refcount > 1) {
            decrRefCount(argv[j]);
            /* Set argv[j] to NULL to avoid double free */
            argv[j] = NULL;
        } else {
            last_arg_to_free = j;
        }
    }

    /* If no argv to free, free the argv array at the main thread */
    if (last_arg_to_free == -1) {
        zfree(argv);
        return C_OK;
    }

    /* We set the refcount of the last arg to free to 0 to indicate that
     * this is the last argument to free. With this approach, we don't need to
     * send the argc to the IO thread and we can send just the argv ptr. */
    argv[last_arg_to_free]->refcount = 0;
    void *job = tagJob(argv, JOB_SPSC_FREE_ARGV);
    /* We pass false to enqueue the job without committing the queue index immediately.
     * This allows us to batch multiple free jobs together and
     * commit them in a single operation later in the event loop. This reduces the overhead
     * of memory barriers and cache line bouncing associated
     * with updating the queue's write pointer per job. */
    spscEnqueue(&io_private_inbox[target_id], job, false);
    io_jobs_submitted++;

    return C_OK;
}

/* This function attempts to offload the free of an object to an IO thread.
 * Returns C_OK if the object was successfully offloaded to an IO thread,
 * C_ERR otherwise.*/
int tryOffloadFreeObjToIOThreads(robj *obj) {
    if (server.active_io_threads_num <= 1) {
        return C_ERR;
    }

    if (obj->refcount > 1) return C_ERR;

    if (obj->encoding != OBJ_ENCODING_RAW || obj->type != OBJ_STRING) return C_ERR;

    void *job = tagJob(obj, JOB_REQ_FREE_OBJ);
    if (unlikely(spmcEnqueue(&io_shared_inbox[JOB_PRIORITY_NORMAL], job) == false)) return C_ERR;
    io_jobs_submitted++;
    server.stat_io_freed_objects++;
    return C_OK;
}

/* This function retrieves the results of the IO Thread poll.
 * returns the number of fired events if the IO thread has finished processing poll events, 0 otherwise. */
static int getIOThreadPollResults(aeEventLoop *eventLoop) {
    int io_state;
    io_state = atomic_load_explicit(&server.io_poll_state, memory_order_acquire);
    if (io_state == AE_IO_STATE_POLL) {
        /* IO thread is still processing poll events. */
        return 0;
    }

    /* IO thread is done processing poll events. */
    serverAssert(io_state == AE_IO_STATE_DONE);
    server.stat_poll_processed_by_io_threads++;
    server.io_poll_state = AE_IO_STATE_NONE;

    /* Remove the custom poll proc. */
    aeSetCustomPollProc(eventLoop, NULL);
    aeSetPollProtect(eventLoop, 0);
    return server.io_ae_fired_events;
}

void trySendPollJobToIOThreads(void) {
    if (server.active_io_threads_num <= 1) {
        return;
    }

    /* If there are no pending jobs, let the main thread do the poll-wait by itself. */
    if (getPendingIOResponsesCount() == 0) {
        return;
    }

    /* If the IO thread is already processing poll events, don't send another job. */
    if (server.io_poll_state != AE_IO_STATE_NONE) {
        return;
    }

    server.io_poll_state = AE_IO_STATE_POLL;
    aeSetPollProtect(server.el, 1);

    /* Use SPMC to minimize polling overhead. At high thread counts, use private SPSC queues for lower latency. */
    if (server.active_io_threads_num <= 9) {
        if (unlikely(spmcEnqueue(&io_shared_inbox[JOB_PRIORITY_NORMAL], tagJob(server.el, JOB_REQ_POLL)) == false)) {
            server.io_poll_state = AE_IO_STATE_NONE;
            aeSetPollProtect(server.el, 0);
            return;
        }
    } else {
        cur_epoll_thread = ((cur_epoll_thread) % (server.active_io_threads_num - 1)) + 1;
        if (unlikely(spscIsFull(&io_private_inbox[cur_epoll_thread]))) {
            server.io_poll_state = AE_IO_STATE_NONE;
            aeSetPollProtect(server.el, 0);
            return;
        }
        spscEnqueue(&io_private_inbox[cur_epoll_thread], tagJob(server.el, JOB_SPSC_POLL), true);
    }

    aeSetCustomPollProc(server.el, getIOThreadPollResults);
    io_jobs_submitted++;
}

void sendToMainThread(void *data, int type) {
    jobPriority qidx = JOB_PRIORITY_NORMAL;
    if (type == JOB_RES_READ_CLIENT || type == JOB_RES_WRITE_CLIENT) {
        client *c = (client *)data;
        qidx = getJobPriority(c);
    } else if (type == JOB_RES_CLUSTER_READ || type == JOB_RES_CLUSTER_WRITE || type == JOB_RES_CLUSTER_ACCEPT) {
        qidx = JOB_PRIORITY_HIGH;
    }
    if (unlikely(pending_io_responses[qidx])) {
        flushPendingIOResponsesList(&pending_io_responses[qidx], &io_shared_outbox[qidx], &io_thread_ticket[qidx], 0);
    }
    void *job = tagJob(data, type);
    if (unlikely(pending_io_responses[qidx] || !mpscEnqueue(&io_shared_outbox[qidx], job, &io_thread_ticket[qidx]))) {
        if (pending_io_responses[qidx] == NULL) {
            pending_io_responses[qidx] = listCreate();
        }
        listAddNodeTail(pending_io_responses[qidx], job);
    }
}

static void ioThreadAccept(client *c) {
    connAccept(c->conn, NULL);
    atomic_thread_fence(memory_order_release);
    c->io_read_state = CLIENT_COMPLETED_IO;
    sendToMainThread(c, JOB_RES_READ_CLIENT);
}

/*
 * Attempts to offload an Accept operation (currently used for TLS accept) for a client
 * connection to I/O threads.
 *
 * Returns:
 *   C_OK  - If the accept operation was successfully queued for processing
 *   C_ERR - If the connection is not eligible for offloading
 *
 * Parameters:
 *   conn - The connection object to perform the accept operation on
 */
int trySendAcceptToIOThreads(connection *conn) {
    if (server.io_threads_num <= 1) {
        return C_ERR;
    }

    if (!(conn->flags & CONN_FLAG_ALLOW_ACCEPT_OFFLOAD)) {
        return C_ERR;
    }

    /* Cluster TLS accepts have no client private-data yet. Route them to the
     * dedicated cluster accept offload path. */
    if (connGetOwnerKind(conn) == CONN_OWNER_CLUSTER_LINK) {
        return trySendClusterAcceptToIOThreads(conn);
    }

    client *c = connGetPrivateData(conn);
    serverAssert(c != NULL);
    if (c->io_read_state != CLIENT_IDLE) {
        return C_OK;
    }

    if (server.active_io_threads_num <= 1) {
        return C_ERR;
    }

    c->io_read_state = CLIENT_PENDING_IO;
    c->flag.pending_read = 1;
    connSetPostponeUpdateState(c->conn, clientConnPostponeMaskFromIOState(c));

    void *job = tagJob(c, JOB_REQ_ACCEPT);
    if (unlikely(spmcEnqueue(&io_shared_inbox[JOB_PRIORITY_NORMAL], job) == false)) {
        c->io_read_state = CLIENT_IDLE;
        c->flag.pending_read = 0;
        connSetPostponeUpdateState(c->conn, 0);
        return C_ERR;
    }

    server.stat_io_reads_pending++;
    server.stat_io_accept_offloaded++;
    io_jobs_submitted++;
    return C_OK;
}

#define JOB_BATCH_SIZE (16)

typedef struct ioResponseBatch {
    client *read_jobs[JOB_BATCH_SIZE];
    client *write_jobs[JOB_BATCH_SIZE];
    int read_count;
    int write_count;
    int next_read;
    int next_write;
} ioResponseBatch;

/* Main-thread only. A command may yield while processing an outbox batch.
 * Keep its remaining completions reachable from the nested event loop. */
static ioResponseBatch *active_io_batch;

/* Function to handle read jobs */
static int handleReadJobs(ioResponseBatch *batch) {
    uint64_t read_client_ids[JOB_BATCH_SIZE];
    int id_count = 0;
    int read_count = 0;
    /* Claim each completion before calling code that can re-enter the loop.
     * Unclaimed clients retain their pending I/O state and counter. */
    while (batch->next_read < batch->read_count) {
        client *c = batch->read_jobs[batch->next_read++];
        server.stat_io_reads_pending--;
        serverAssert(server.stat_io_reads_pending >= 0);
        read_count++;
        uint64_t id = c->id;
        if (processClientIOReadsDone(c)) read_client_ids[id_count++] = id;
    }

    /* Process commands in batch if we processed any reads */
    if (read_count) {
        server.stat_io_reads_processed += read_count;
        processClientsCommandsBatch();

        /* Resume transport after draining pending input and command queue. */
        for (int i = 0; i < id_count; i++) {
            client *c = lookupClientByID(read_client_ids[i]);
            if (!c || !c->conn) continue;

            if (processPendingCommandAndInputBuffer(c) == C_ERR) continue;
            beforeNextClient(c);

            c = lookupClientByID(read_client_ids[i]);
            if (!c || !c->conn) continue;
            connSetPostponeUpdateState(c->conn, clientConnPostponeMask(c));
            connUpdateState(c->conn);
        }
    }
    return read_count;
}

/* Function to handle write jobs */
static int handleWriteJobs(ioResponseBatch *batch) {
    int write_count = 0;
    while (batch->next_write < batch->write_count) {
        client *c = batch->write_jobs[batch->next_write++];
        server.stat_io_writes_pending--;
        serverAssert(server.stat_io_writes_pending >= 0);
        server.stat_io_writes_processed++;
        write_count++;
        processClientIOWriteDone(c);
    }
    return write_count;
}

static int handleResponseBatch(ioResponseBatch *batch) {
    int processed = handleReadJobs(batch);
    return processed + handleWriteJobs(batch);
}

static int processOutboxBatch(mpscQueue *outbox) {
    void *jobs[JOB_BATCH_SIZE];
    ioResponseBatch batch = {0};
    int received_responses = 0;

    /* Try to dequeue JOB_BATCH_SIZE */
    while (received_responses < JOB_BATCH_SIZE) {
        int dequeued_count = mpscDequeueBatch(outbox, jobs, JOB_BATCH_SIZE - received_responses);

        /* Stop if we can't get more jobs from the queue. */
        if (dequeued_count == 0) break;

        received_responses += dequeued_count;

        for (int i = 0; i < dequeued_count; i++) {
            void *data;
            int job_type;
            untagJob(jobs[i], &data, &job_type);
            if (job_type == JOB_RES_READ_CLIENT) {
                client *c = (client *)data;
                serverAssert(c->io_read_state == CLIENT_COMPLETED_IO);
                batch.read_jobs[batch.read_count++] = c;
            } else if (job_type == JOB_RES_WRITE_CLIENT) {
                client *c = (client *)data;
                serverAssert(c->io_write_state == CLIENT_COMPLETED_IO);
                batch.write_jobs[batch.write_count++] = c;
            } else if (job_type == JOB_RES_CLUSTER_READ) {
                serverAssert(cluster_io_pending_responses > 0);
                cluster_io_pending_responses--;
                server.stat_cluster_threaded_reads_processed++;
                clusterHandleReadCompletion((struct clusterLink *)data);
            } else if (job_type == JOB_RES_CLUSTER_WRITE) {
                serverAssert(cluster_io_pending_responses > 0);
                cluster_io_pending_responses--;
                server.stat_cluster_threaded_writes_processed++;
                clusterHandleWriteCompletion((struct clusterLink *)data);
            } else if (job_type == JOB_RES_CLUSTER_ACCEPT) {
                serverAssert(cluster_io_pending_responses > 0);
                cluster_io_pending_responses--;
                server.stat_cluster_threaded_accepts_processed++;
                clusterHandleAcceptCompletion((connection *)data);
            } else {
                serverPanic("Unknown job type %d", job_type);
            }
        }
    }

    /* Publish the batch only after collecting the client completions. Nested
     * calls consume the same cursors, and a nested batch restores this pointer
     * before returning. Count only completions handled by this invocation. */
    ioResponseBatch *previous_batch = active_io_batch;
    active_io_batch = &batch;
    int processed = received_responses - batch.read_count - batch.write_count;
    processed += handleResponseBatch(&batch);
    active_io_batch = previous_batch;
    return processed;
}

/* Process completed IO jobs from worker threads back onto the main thread.
 * Drains the high-priority outbox first to guarantee control-plane responsiveness,
 * and performs periodic preemptive polling of QoS events while consuming normal jobs. */
int processIOThreadsResponses(void) {
    /* We don't check for threads number since some threads may return jobs then deactivate/shut-down */

    /* A yielding command may have left already-dequeued completions in its
     * caller's batch. Drain those before checking the worker outboxes. */
    int total_processed = active_io_batch ? handleResponseBatch(active_io_batch) : 0;

    /* Quick check if any pending operations exist across any priority level */
    if (getPendingIOResponsesCount() == 0) return total_processed;

    /* Loop until we consume all pending jobs */
    while (1) {
        /* 1. Strict Priority: First, drain high-priority events (cluster bus, replication, and slot migration jobs) */
        int processed = processOutboxBatch(&io_shared_outbox[JOB_PRIORITY_HIGH]);
        if (processed == 0) {
            /* 2. Preemptive Poll: When high-priority outbox is empty, check if any new
             * high-priority events arrived on QoS channels before processing normal traffic. */
            aeProcessQoSEventsPreemptively(server.el);
        }
        /* 3. Drain normal client events */
        processed += processOutboxBatch(&io_shared_outbox[JOB_PRIORITY_NORMAL]);
        total_processed += processed;
        if (processed == 0) return total_processed;
    }
}
