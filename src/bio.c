/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

/* Background I/O service for the server.
 *
 * This file implements operations that we need to perform in the background.
 * Currently there is only a single operation, that is a background close(2)
 * system call. This is needed as when the process is the last owner of a
 * reference to a file closing it means unlinking it, and the deletion of the
 * file is slow, blocking the server.
 *
 * In the future we'll either continue implementing new things we need or
 * we'll switch to libeio. However there are probably long term uses for this
 * file as we may want to put server specific background tasks here (for instance
 * it is not impossible that we'll need a non blocking FLUSHDB/FLUSHALL
 * implementation).
 *
 * DESIGN
 * ------
 *
 * The design is simple: We have a structure representing a job to perform,
 * and several worker threads and job queues. Every job type is assigned to
 * a specific worker thread, and a single worker may handle several different
 * job types.
 * Every thread waits for new jobs in its queue, and processes every job
 * sequentially.
 *
 * Jobs handled by the same worker are guaranteed to be processed from the
 * least-recently-inserted to the most-recently-inserted (older jobs processed
 * first).
 *
 * Currently there is no way for the creator of the job to be notified about
 * the completion of the operation, this will only be added when/if needed.
 *
 * ----------------------------------------------------------------------------
 *
 * Copyright (c) 2009-2012, Redis Ltd.
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 *   * Redistributions of source code must retain the above copyright notice,
 *     this list of conditions and the following disclaimer.
 *   * Redistributions in binary form must reproduce the above copyright
 *     notice, this list of conditions and the following disclaimer in the
 *     documentation and/or other materials provided with the distribution.
 *   * Neither the name of Redis nor the names of its contributors may be used
 *     to endorse or promote products derived from this software without
 *     specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */


#include "server.h"
#include "connection.h"
#include "cluster.h"
#include "bio.h"
#include "mutexqueue.h"
#include "tls.h"
#include <stdatomic.h>
#include <sys/uio.h>

static unsigned int bio_job_to_worker[] = {
    [BIO_CLOSE_FILE] = 0,
    [BIO_AOF_FSYNC] = 1, /* Shared FIFO worker with BIO_CLOSE_AOF; aofClearCoveredFsyncError() relies on this. */
    [BIO_CLOSE_AOF] = 1,
    [BIO_LAZY_FREE] = 2,
    [BIO_RDB_SAVE] = 3,
    [BIO_TLS_RELOAD] = 4, /* only used when BUILD_TLS=yes */
    [BIO_CLUSTER_SAVE] = 5,
};

typedef struct {
    const char *const bio_worker_title;
    pthread_t bio_thread_id;
    mutexQueue *bio_jobs;
} bio_worker_data;

static bio_worker_data bio_workers[] = {
    {"bio_close_file"},
    {"bio_aof"},
    {"bio_lazy_free"},
    {"bio_rdb_save"},
    {"bio_tls_reload"}, /* only used when BUILD_TLS=yes */
    {"bio_cluster_config_save"},
};
static const bio_worker_data *const bio_worker_end = bio_workers + (sizeof bio_workers / sizeof *bio_workers);

static size_t bioWorkerNum(const bio_worker_data *const bwd) {
    /* Ensure the pointer is valid - casting to uintptr_t to not make the comparison itself UB in case
     * the pointer is outside the valid range. It's a best effort thing anyway. */
    serverAssert((uintptr_t)bwd >= (uintptr_t)bio_workers && (uintptr_t)bwd < (uintptr_t)bio_worker_end);
    return (size_t)(bwd - bio_workers);
}

static _Atomic unsigned long bio_jobs_counter[BIO_NUM_OPS] = {0};
static _Thread_local size_t bio_worker_num = 0;

/* This structure represents a background Job. It is only used locally to this
 * file as the API does not expose the internals at all. */
typedef union bio_job {
    struct {
        int type; /* Job-type tag. This needs to appear as the first element in all union members. */
    } header;

    /* Job specific arguments.*/
    struct {
        int type;
        int fd;                          /* Fd for file based background jobs */
        long long offset;                /* A job-specific offset, if applicable. For AOF fsync
                                          * jobs this is the replication offset to publish via
                                          * fsynced_reploff_pending once the fsync completes. */
        uint64_t aof_fd_gen;             /* Incremental AOF fd generation when job was queued */
        sds buf;                         /* If non-NULL, the worker writes this buffer before
                                          * fsyncing and notifies the main thread via
                                          * server.aof_pipe[1] when done. Used for the
                                          * appendfsync=always offload path. The worker owns
                                          * the buffer and frees it. */
        unsigned need_fsync : 1;         /* A flag to indicate that a fsync is required before
                                          * the file is closed. */
        unsigned need_reclaim_cache : 1; /* A flag to indicate that reclaim cache is required before
                                          * the file is closed. */
        int sleep_us;                    /* DEBUG aof-flush-sleep for the offloaded AOF write. */
        size_t short_write;              /* DEBUG aof-offload-short-write: bytes to write, 0 = all. */
        aofHeader aof_hdr[];             /* The header of the offloaded AOF write. Only a job with a
                                          * buf has it, so that it doesn't make other jobs larger. */
    } fd_args;

    struct {
        int type;
        lazy_free_fn *free_fn; /* Function that will free the provided arguments */
        void *free_args[];     /* List of arguments to be passed to the free function */
    } free_args;

    struct {
        int type;
        connection *conn;            /* Connection to download the RDB from */
        int is_dual_channel;         /* Single vs dual channel */
        compressionAlgo target_algo; /* Target on-disk codec, resolved when the job was created */
    } save_to_disk_args;

    struct {
        int type;
    } tls_reload_args;

    struct {
        int type;
        sds content;   /* Cluster config file content. */
        bool do_fsync; /* A flag to indicate that a fsync is required. */
    } cluster_save_args;
} bio_job;

void *bioProcessBackgroundJobs(void *arg);

/* Allocate a bio_job. Marked noinline so that it appears as a distinct frame in valgrind
 * stack traces, allowing a targeted Valgrind suppression for BIO job leaks */
__attribute__((noinline)) static bio_job *allocBioJob(size_t extra) {
    return zmalloc(sizeof(bio_job) + extra);
}


/* Initialize the background system, spawning the thread. */
void bioInit(void) {
    pthread_attr_t attr;

    /* Initialization of state vars and objects */
    for (bio_worker_data *bwd = bio_workers; bwd != bio_worker_end; ++bwd) {
        bwd->bio_jobs = mutexQueueCreate();
    }

    /* Set the stack size as by default it may be small in some system */
    serverInitThreadAttribute(&attr);

    /* Ready to spawn our threads. We use the single argument the thread
     * function accepts in order to pass a pointer to the data that the
     * thread is responsible for. */
    for (bio_worker_data *bwd = bio_workers; bwd != bio_worker_end; ++bwd) {
        int err = pthread_create(&bwd->bio_thread_id, &attr, bioProcessBackgroundJobs, (void *)bwd);
        if (err) {
            serverLog(LL_WARNING, "Fatal: Can't initialize Background Jobs. Error message: %s", strerror(err));
            exit(1);
        }
    }
    pthread_attr_destroy(&attr);
}

void bioSubmitJob(int type, bio_job *job) {
    job->header.type = type;
    bio_worker_data *const bwd = &bio_workers[bio_job_to_worker[type]];
    mutexQueueAdd(bwd->bio_jobs, job);
    atomic_fetch_add(&bio_jobs_counter[type], 1);
}

void bioCreateLazyFreeJob(lazy_free_fn free_fn, int arg_count, ...) {
    va_list valist;
    /* Allocate memory for the job structure and all required
     * arguments */
    bio_job *job = allocBioJob(sizeof(void *) * (arg_count));
    job->free_args.free_fn = free_fn;

    va_start(valist, arg_count);
    for (int i = 0; i < arg_count; i++) {
        job->free_args.free_args[i] = va_arg(valist, void *);
    }
    va_end(valist);
    bioSubmitJob(BIO_LAZY_FREE, job);
}

void bioCreateCloseJob(int fd, int need_fsync, int need_reclaim_cache) {
    bio_job *job = allocBioJob(0);
    job->fd_args.fd = fd;
    job->fd_args.buf = NULL;
    job->fd_args.need_fsync = need_fsync;
    job->fd_args.need_reclaim_cache = need_reclaim_cache;

    bioSubmitJob(BIO_CLOSE_FILE, job);
}

void bioCreateCloseAofJob(int fd, long long offset, int need_reclaim_cache) {
    bio_job *job = allocBioJob(0);
    job->fd_args.fd = fd;
    job->fd_args.offset = offset;
    job->fd_args.aof_fd_gen = server.aof_fd_gen;
    job->fd_args.buf = NULL;
    job->fd_args.need_fsync = 1;
    job->fd_args.need_reclaim_cache = need_reclaim_cache;

    bioSubmitJob(BIO_CLOSE_AOF, job);
}

void bioCreateFsyncJob(int fd, long long offset, int need_reclaim_cache) {
    bio_job *job = allocBioJob(0);
    job->fd_args.fd = fd;
    job->fd_args.offset = offset;
    job->fd_args.aof_fd_gen = server.aof_fd_gen;
    job->fd_args.buf = NULL;
    job->fd_args.need_reclaim_cache = need_reclaim_cache;

    bioSubmitJob(BIO_AOF_FSYNC, job);
}

void bioCreateSaveRDBToDiskJob(connection *conn, int is_dual_channel, compressionAlgo target_algo) {
    bio_job *job = allocBioJob(0);
    job->save_to_disk_args.conn = conn;
    job->save_to_disk_args.is_dual_channel = is_dual_channel;
    job->save_to_disk_args.target_algo = target_algo;
    bioSubmitJob(BIO_RDB_SAVE, job);
}

void bioCreateTlsReloadJob(void) {
    bio_job *job = allocBioJob(0);
    bioSubmitJob(BIO_TLS_RELOAD, job);
}

/* Submit an AOF fsync job that also writes the provided buffer and notifies
 * the main thread through server.aof_pipe[1] when complete. Used by the
 * appendfsync=always offload path. The worker takes ownership of `buf` and
 * frees it after writing. The reploff is the replication offset to publish
 * via server.fsynced_reploff_pending once write+fsync succeeds.
 *
 * The worker puts a header with the fields set in `hdr` in front of the buffer,
 * or none if no field is set. It works on its own copy of `hdr`. If the header
 * has a checksum, hdr->checksum is the running checksum before this write, and
 * the worker publishes the one after it in server.aof_bio_flush_checksum. */
void bioCreateAofFsyncNotifyJob(int fd, sds buf, long long reploff, const aofHeader *hdr) {
    bio_job *job = allocBioJob(sizeof(*hdr));
    job->fd_args.fd = fd;
    job->fd_args.offset = reploff;
    job->fd_args.aof_fd_gen = server.aof_fd_gen;
    job->fd_args.buf = buf;
    job->fd_args.need_reclaim_cache = 0;
    job->fd_args.aof_hdr[0] = *hdr;
    /* Read on the main thread, which DEBUG aof-flush-sleep writes. */
    job->fd_args.sleep_us = server.aof_flush_sleep;
    /* One-shot: the next offloaded write stops after this many bytes. */
    job->fd_args.short_write = server.debug_aof_offload_short_write;
    server.debug_aof_offload_short_write = 0;
    bioSubmitJob(BIO_AOF_FSYNC, job);
}

/* appendfsync=always offload path: the main thread handed us an AOF buffer to
 * write and fsync as one bio job (via bioCreateAofFsyncNotifyJob) and asked to
 * be notified via server.aof_pipe[1] when done. Publishes the result through
 * server.aof_bio_flush_state for the main thread to reap. */
static void bioProcessAofFlushOffload(bio_job *job) {
    sds buf = job->fd_args.buf;
    aofHeader *hdr = &job->fd_args.aof_hdr[0];
    int err = 0;
    /* Like the synchronous path, DEBUG aof-flush-sleep delays the write. */
    if (job->fd_args.sleep_us && sdslen(buf)) usleep(job->fd_args.sleep_us);

    char hdr_buf[AOF_HDR_BUF_SIZE];
    size_t hdr_len = aofFormatHeader(hdr_buf, sizeof(hdr_buf), buf, sdslen(buf), hdr);
    size_t len = hdr_len + sdslen(buf);
    struct iovec iov[2] = {
        {.iov_base = hdr_buf, .iov_len = hdr_len},
        {.iov_base = buf, .iov_len = sdslen(buf)},
    };
    /* DEBUG aof-offload-short-write: write only part of the block, as a full
     * disk would, to exercise the short-write handling. */
    size_t short_write = job->fd_args.short_write;
    if (short_write && short_write < len) {
        iov[0].iov_len = min(hdr_len, short_write);
        iov[1].iov_len = short_write - iov[0].iov_len;
    }
    ssize_t nwritten = aofWritev(job->fd_args.fd, iov, 2);
    if (nwritten != (ssize_t)len) {
        err = (nwritten == -1) ? errno : ENOSPC;
    } else if (aofFsync(job->fd_args.fd) == -1) {
        err = errno;
    }

    if (err) {
        /* On a short write, tell the main thread how much reached the file,
         * so it can truncate the partial block (0 when nothing did, or
         * when the write was complete and the fsync failed). */
        off_t partial = (nwritten > 0 && nwritten != (ssize_t)len) ? (off_t)nwritten : 0;
        atomic_store_explicit(&server.aof_bio_flush_size, partial, memory_order_relaxed);
        atomic_store_explicit(&server.aof_bio_flush_errno, err, memory_order_relaxed);
        atomic_store_explicit(&server.aof_bio_flush_state, AOF_BIO_FLUSH_ERR, memory_order_release);
    } else {
        if (atomic_load_explicit(&server.aof_bio_fsync_status, memory_order_acquire) == C_OK) {
            atomic_store_explicit(&server.fsynced_reploff_pending, job->fd_args.offset, memory_order_relaxed);
        }
        atomic_store_explicit(&server.aof_bio_flush_size, len, memory_order_relaxed);
        atomic_store_explicit(&server.aof_bio_flush_checksum, hdr->checksum, memory_order_relaxed);
        atomic_store_explicit(&server.aof_bio_flush_state, AOF_BIO_FLUSH_DONE, memory_order_release);
    }
    sdsfree(buf);
    if (write(server.aof_pipe[1], "x", 1) == -1) { /* best-effort wakeup */
    }
}

void bioCreateClusterConfigSaveJob(sds content, bool do_fsync) {
    bio_job *job = allocBioJob(0);
    job->cluster_save_args.content = content;
    job->cluster_save_args.do_fsync = do_fsync;
    bioSubmitJob(BIO_CLUSTER_SAVE, job);
}

#define CONFIG_SAVE_LOG_ERROR_RATE 30 /* Seconds between errors logging. */
void *bioProcessBackgroundJobs(void *arg) {
    bio_worker_data *const bwd = arg;
    sigset_t sigset;

    valkey_set_thread_title(bwd->bio_worker_title);

    serverSetCpuAffinity(server.bio_cpulist);

    makeThreadKillable();

    /* Block SIGALRM so we are sure that only the main thread will
     * receive the watchdog signal. */
    sigemptyset(&sigset);
    sigaddset(&sigset, SIGALRM);
    int err = pthread_sigmask(SIG_BLOCK, &sigset, NULL);
    if (err)
        serverLog(LL_WARNING, "Warning: can't mask SIGALRM in bio.c thread: %s", strerror(err));

    bio_worker_num = bioWorkerNum(bwd);

    while (1) {
        bio_job *job = mutexQueuePop(bwd->bio_jobs, true);

        /* Process the job accordingly to its type. */
        int job_type = job->header.type;

        if (job_type == BIO_CLOSE_FILE) {
            if (job->fd_args.need_fsync && valkey_fsync(job->fd_args.fd) == -1 && errno != EBADF && errno != EINVAL) {
                serverLog(LL_WARNING, "Fail to fsync the AOF file: %s", strerror(errno));
            }
            if (job->fd_args.need_reclaim_cache) {
                if (reclaimFilePageCache(job->fd_args.fd, 0, 0) == -1) {
                    serverLog(LL_NOTICE, "Unable to reclaim page cache: %s", strerror(errno));
                }
            }
            close(job->fd_args.fd);
        } else if (job_type == BIO_AOF_FSYNC || job_type == BIO_CLOSE_AOF) {
            if (job->fd_args.buf != NULL) {
                /* Only bioCreateAofFsyncNotifyJob attaches a buf, and it always
                 * submits as BIO_AOF_FSYNC (never BIO_CLOSE_AOF); the buf pointer
                 * is what distinguishes the offload job from a regular fsync. */
                serverAssert(job_type == BIO_AOF_FSYNC);
                bioProcessAofFlushOffload(job);
            } else {
                /* Keep a background AOF fsync error latched until a covering rewrite or
                 * AOF reopen clears it: retrying fdatasync() on the failed fd (such as via
                 * BIO_CLOSE_AOF) can return 0 under errseq_t without proving discarded pages
                 * reached disk, and syncing a newer incremental file does not cover the
                 * failed prefix until a replacement base commits. */
                int last_status = atomic_load_explicit(&server.aof_bio_fsync_status, memory_order_acquire);
                if (last_status == C_OK) {
                    /* The fd may be closed by main thread and reused for another
                     * socket, pipe, or file. We just ignore these errno because
                     * aof fsync did not really fail. */
                    if (aofFsync(job->fd_args.fd) == -1 && errno != EBADF && errno != EINVAL) {
                        atomic_store_explicit(&server.aof_bio_fsync_errno, errno, memory_order_relaxed);
                        atomic_store_explicit(&server.aof_bio_fsync_error_gen, job->fd_args.aof_fd_gen,
                                              memory_order_relaxed);
                        atomic_store_explicit(&server.aof_bio_fsync_status, C_ERR, memory_order_release);
                        serverLog(LL_WARNING,
                                  "Fail to fsync the AOF file: %s. Writes will be rejected until a covering "
                                  "background AOF rewrite succeeds (scheduled automatically or via BGREWRITEAOF) "
                                  "or AOF is reopened.",
                                  strerror(errno));
                    } else {
                        atomic_store_explicit(&server.fsynced_reploff_pending, job->fd_args.offset,
                                              memory_order_relaxed);
                        atomic_store_explicit(&server.aof_bio_fsync_status, C_OK, memory_order_release);
                    }
                }

                if (job->fd_args.need_reclaim_cache) {
                    if (reclaimFilePageCache(job->fd_args.fd, 0, 0) == -1) {
                        serverLog(LL_NOTICE, "Unable to reclaim page cache: %s", strerror(errno));
                    }
                }
                if (job_type == BIO_CLOSE_AOF) close(job->fd_args.fd);
            }
        } else if (job_type == BIO_LAZY_FREE) {
            job->free_args.free_fn(job->free_args.free_args);
        } else if (job_type == BIO_RDB_SAVE) {
            replicaReceiveRDBFromPrimaryToDisk(job->save_to_disk_args.conn, job->save_to_disk_args.is_dual_channel,
                                               job->save_to_disk_args.target_algo);
        } else if (job_type == BIO_TLS_RELOAD) {
#if defined(USE_OPENSSL) && USE_OPENSSL == 1 /* BUILD_YES */
            tlsConfigureAsync();
#else
            serverPanic("BIO_TLS_RELOAD job type requires built-in TLS (BUILD_TLS=yes).");
#endif
        } else if (job_type == BIO_CLUSTER_SAVE) {
            static time_t last_save_error_log = 0;
            if (clusterSaveConfigFromBio(job->cluster_save_args.content, job->cluster_save_args.do_fsync) == C_ERR) {
                /* Limit logging rate to 1 line per CONFIG_SAVE_LOG_ERROR_RATE seconds. */
                if ((server.unixtime - last_save_error_log) > CONFIG_SAVE_LOG_ERROR_RATE) {
                    serverLog(LL_WARNING, "Failed to save the cluster config file in background. Cluster config "
                                          "updated even though writing the cluster config file to disk failed.");
                    last_save_error_log = server.unixtime;
                }
                atomic_store_explicit(&server.cluster_config_save_status, C_ERR, memory_order_relaxed);
            } else {
                atomic_store_explicit(&server.cluster_config_save_status, C_OK, memory_order_relaxed);
                atomic_store_explicit(&server.cluster_config_last_save_time, time(NULL), memory_order_relaxed);
                last_save_error_log = 0;
            }
        } else {
            serverPanic("Wrong job type in bioProcessBackgroundJobs().");
        }
        zfree(job);
        atomic_fetch_sub(&bio_jobs_counter[job_type], 1);
    }
}

/* Return the number of pending jobs of the specified type. */
unsigned long bioPendingJobsOfType(int type) {
    return atomic_load(&bio_jobs_counter[type]);
}

/* Wait for the job queue of the worker for jobs of specified type to become empty. */
void bioDrainWorker(int type) {
    while (bioPendingJobsOfType(type) > 0) {
        usleep(100);
    }
}

/* Kill the running bio threads in an unclean way. This function should be
 * used only when it's critical to stop the threads for some reason.
 * Currently the server does this only on crash (for instance on SIGSEGV) in order
 * to perform a fast memory check without other threads messing with memory. */
void bioKillThreads(void) {
    int err;

    for (bio_worker_data *bwd = bio_workers; bwd != bio_worker_end; ++bwd) {
        if (pthread_equal(bwd->bio_thread_id, pthread_self())) continue;
        if (bwd->bio_thread_id && pthread_cancel(bwd->bio_thread_id) == 0) {
            if ((err = pthread_join(bwd->bio_thread_id, NULL)) != 0) {
                serverLog(LL_WARNING, "Bio worker thread #%zu cannot be joined: %s", bioWorkerNum(bwd), strerror(err));
            } else {
                serverLog(LL_WARNING, "Bio worker thread #%zu terminated", bioWorkerNum(bwd));
            }
        }
    }
}

int inBioThread(void) {
    return bio_worker_num != 0;
}
