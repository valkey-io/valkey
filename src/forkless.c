#include "forkless.h"
#include "server.h"
#include "bgiteration.h"
#include "mutexqueue.h"
#include "rdb.h"
#include "bio.h"

static const void *PROCESS_COMPLETE_ITEM = (void *)-1;
static const int SNAPSHOT_FILE_CLOSE_MONITOR_INTERVAL_MS = 200;
static const int REPLICATION_MONITOR_INTERVAL_MS = 100;

typedef struct {
    rio save_rio; /* Must be 1st to permit cast from rio back to forklessSaveInfo */
    int cur_db;   /* Last selectDb issued */
    bgIterator *iterator;
    uint64_t bytes_written;
    int err_code;
    mutexQueue *foreground_queue;
    bool terminated;
    bool cancel_requested; /* Set by a cancel that arrives after iteration finished. */
    int write_target;
    streamWriter compression_writer; /* Attached to save_rio for lz4/zstd saves. */
    union {
        struct {
            sds temp_file;
            sds final_file;
        } file;
        struct {
            list *clients;
            char eofmark[RDB_EOF_MARK_SIZE];
            int req;
            int rdbver;
            compressionAlgo compr; /* The cohort's wire codec. */
            /* rdbchecksum and per-string LZF, sampled on the main thread. */
            bool checksum;
            bool string_lzf;
            sds header_buf;
            sds footer_buf;
            /* Under reply blocking, the replication offset at the end of the
             * keyspace scan; -1 otherwise. The RDB carries every write up to
             * it, so the EOF marker is held back until it is durable. */
            long long durable_cut_offset;
        } repl;
    } u;
} forklessSaveInfo;

/* Keep a global indicator of the current iterator (for cancellation purposes). */
static forklessSaveInfo *currentForklessSave = NULL;

/* True while a socket forkless save's iterator is scanning the keyspace. During
 * that time the syncing replicas are not fed from the shared replication backlog
 * like normal replicas: the iterator inlines live writes into the RDB stream
 * instead, so they don't accumulate in the backlog for the whole scan.
 * canFeedReplicaReplBuffer checks this flag to keep the replicas out of the
 * backlog.
 *
 * The flag is cleared when the iterator finishes. From then on the replicas
 * behave like those of a fork-based socket sync: they are pinned to the backlog
 * tail, the offset at that point goes into the RDB tail (repl-offset aux field),
 * and later writes are sent from the backlog after the replica ACKs. */
static bool iteratorOwnsIncomingReplication = false;

/* Orders a cancel against the snapshot rename, so that once forklessSaveCancel()
 * returns the stale snapshot cannot be renamed over a newer save. */
static pthread_mutex_t forkless_rename_mutex = PTHREAD_MUTEX_INITIALIZER;

/* rio check_abort_between_writes callback: checks if the forkless save iterator is being terminated. */
static int forklessSaveShouldAbort(rio *r) {
    static_assert(offsetof(forklessSaveInfo, save_rio) == 0, "rio must be castable to forklessSaveInfo");
    forklessSaveInfo *saveInfo = (forklessSaveInfo *)r;
    return saveInfo->iterator && bgIteratorIsTerminating(saveInfo->iterator);
}


static int connSetBlocking(connection *conn, bool blocking) {
    int rc = (blocking) ? connBlock(conn) : connNonBlock(conn);
    if (rc == ANET_ERR) {
        serverLog(LL_WARNING, "forkless-save: error setting FD blocking(%d)", blocking);
        return C_ERR;
    }

    if (blocking) {
        if (connSendTimeout(conn, server.repl_timeout * 1000) == ANET_ERR) {
            serverLog(LL_WARNING, "forkless-save: error setting send timeout");
            return C_ERR;
        }
        if (connRecvTimeout(conn, server.repl_timeout * 1000) == ANET_ERR) {
            serverLog(LL_WARNING, "forkless-save: error setting receive timeout");
            return C_ERR;
        }
    }

    return C_OK;
}

static int writeSelectDb(forklessSaveInfo *saveInfo, int new_db) {
    if (new_db == saveInfo->cur_db) return C_OK;

    if (rdbSaveType(&saveInfo->save_rio, RDB_OPCODE_SELECTDB) == -1) {
        serverLog(LL_WARNING, "forkless-save: error while writing OPCODE_SELECTDB");
        return C_ERR;
    }
    if (rdbSaveLen(&saveInfo->save_rio, new_db) == -1) {
        serverLog(LL_WARNING, "forkless-save: error while writing selectDb value");
        return C_ERR;
    }
    saveInfo->cur_db = new_db;
    return C_OK;
}

static int writeDbSizeHints(forklessSaveInfo *saveInfo) {
    serverDb *db;
    forEachCreatedDb(db) {
        if (dbSize(db) == 0) continue;
        if (writeSelectDb(saveInfo, db->id) != C_OK) return C_ERR;
        if (rdbSaveDbSizeHints(&saveInfo->save_rio, db, 0) < 0) return C_ERR;
    }
    return C_OK;
}


/* Write an inline replication command into the RDB stream using RDB_OPCODE_UPDATE.
 * The command is serialized as RESP (multi-bulk) so the replica can replay it during RDB load. */
static int writeReplicationData(forklessSaveInfo *saveInfo, bgIteratorItem *item) {
    serverAssert(item->type == BGITERATOR_ITEM_REPLICATION);

    if (rdbSaveType(&saveInfo->save_rio, RDB_OPCODE_UPDATE) == -1) return C_ERR;

    sds cmd = catAppendOnlyGenericCommand(sdsempty(), item->u.repl.argc, item->u.repl.argv);
    int ok = rioWrite(&saveInfo->save_rio, cmd, sdslen(cmd));
    sdsfree(cmd);
    return ok ? C_OK : C_ERR;
}

/* If a client is unresponsive or is being closed by the main thread, we might have to drop it
 * from the current replication activity. */
static void dropReplicaFromSaveAndQueueForMainThreadFree(forklessSaveInfo *saveInfo, client *c) {
    serverAssert(saveInfo->write_target == RDB_WRITE_TARGET_SOCKET);
    listNode *ln = listSearchKey(saveInfo->u.repl.clients, c);
    serverAssert(ln != NULL);
    listDelNode(saveInfo->u.repl.clients, ln);

    int remaining = listLength(saveInfo->u.repl.clients);
    int conn_errno = (c->conn && rioCheckType(&saveInfo->save_rio) == RIO_TYPE_CONNSET)
                         ? rioConnsetConnErrno(&saveInfo->save_rio, c->conn)
                         : 0;
    if (atomic_load_explicit(&c->repl_data->forkless_pending_close, memory_order_relaxed)) {
        serverLog(LL_WARNING, "forkless-save: client(%llu) closed by primary. %d clients remain.",
                  (unsigned long long)c->id, remaining);
    } else if (conn_errno) {
        serverLog(LL_WARNING, "forkless-save: client(%llu) connection error: %s. %d clients remain.",
                  (unsigned long long)c->id, strerror(conn_errno), remaining);
    } else {
        serverLog(LL_WARNING, "forkless-save: client(%llu) unresponsive. %d clients remain.",
                  (unsigned long long)c->id, remaining);
    }

    /* If the client connection is part of a connection set, remove it */
    if (rioCheckType(&saveInfo->save_rio) == RIO_TYPE_CONNSET) {
        rioFreeConnectionFromConnset(&saveInfo->save_rio, c->conn);
    }

    connSetBlocking(c->conn, false);

    /* Hand the client to the main thread for freeing. */
    mutexQueueAdd(saveInfo->foreground_queue, c);
}

/* Prunes replicas that are closing or disconnected. */
static void handleClosingClients(forklessSaveInfo *saveInfo) {
    serverAssert(saveInfo->write_target == RDB_WRITE_TARGET_SOCKET);
    listNode *ln;
    listIter li;
    listRewind(saveInfo->u.repl.clients, &li);
    while ((ln = listNext(&li)) != NULL) {
        client *c = listNodeValue(ln);
        int pending_close = c->repl_data && atomic_load_explicit(&c->repl_data->forkless_pending_close, memory_order_relaxed);
        int connset_error = c->conn && rioCheckType(&saveInfo->save_rio) == RIO_TYPE_CONNSET &&
                            rioConnsetConnErrno(&saveInfo->save_rio, c->conn);
        if (pending_close || connset_error || !c->conn || connGetState(c->conn) != CONN_STATE_CONNECTED) {
            if (pending_close) {
                serverLog(LL_DEBUG, "forkless-save: detected pending close on client(%llu).",
                          (unsigned long long)c->id);
            }
            dropReplicaFromSaveAndQueueForMainThreadFree(saveInfo, c);
        }
    }
}

static int initConnset(forklessSaveInfo *saveInfo) {
    serverAssert(!onServerMainThread());
    serverAssert(saveInfo->write_target == RDB_WRITE_TARGET_SOCKET);

    listNode *ln;
    listIter li;

    /* Set clients to blocking for direct socket writes from this thread. */
    listRewind(saveInfo->u.repl.clients, &li);
    while ((ln = listNext(&li)) != NULL) {
        client *c = listNodeValue(ln);
        if (connSetBlocking(c->conn, true) == C_ERR) {
            dropReplicaFromSaveAndQueueForMainThreadFree(saveInfo, c);
        }
    }

    int numConns = listLength(saveInfo->u.repl.clients);
    if (numConns == 0) {
        /* save_rio is still the header buffer rio; zero it so the caller's
         * unconditional rioFreeConnset only frees NULLs. */
        memset(&saveInfo->save_rio, 0, sizeof(saveInfo->save_rio));
        return C_ERR;
    }

    connection **conns = zmalloc(sizeof(connection *) * numConns);
    listRewind(saveInfo->u.repl.clients, &li);
    int pos = 0;
    while ((ln = listNext(&li)) != NULL) {
        client *c = listNodeValue(ln);
        conns[pos++] = c->conn;
    }

    rioInitWithConnset(&saveInfo->save_rio, conns, numConns);
    zfree(conns);
    return C_OK;
}

/* Write the diskless $EOF framing and the staged RDB header through the
 * connset. On failure the connset stays intact; the caller frees it. */
static int writeSyncPreamble(forklessSaveInfo *saveInfo) {
    serverAssert(!onServerMainThread());
    serverAssert(saveInfo->write_target == RDB_WRITE_TARGET_SOCKET);

    /* Write the diskless $EOF framing FIRST, with checksum still off: the
     * "$EOF:<mark>\r\n" bytes are transport framing, not part of the RDB, so
     * they must not be folded into the RDB checksum. */
    char framing[5 + RDB_EOF_MARK_SIZE + 2];
    memcpy(framing, "$EOF:", 5);
    memcpy(framing + 5, saveInfo->u.repl.eofmark, RDB_EOF_MARK_SIZE);
    framing[5 + RDB_EOF_MARK_SIZE] = '\r';
    framing[5 + RDB_EOF_MARK_SIZE + 1] = '\n';
    if (rioWrite(&saveInfo->save_rio, framing, sizeof(framing)) == 0) {
        serverLog(LL_WARNING, "forkless-save: error writing diskless EOF start marker");
        return C_ERR;
    }

    /* Now set up the RDB itself (header + body + tail): compress it in the
     * cohort's codec, and checksum it unless it is compressed or rdbchecksum
     * is off. The $EOF framing stays outside both. */
    if (rdbSaveCompressionBegin(&saveInfo->save_rio, &saveInfo->compression_writer, saveInfo->u.repl.compr,
                                saveInfo->u.repl.checksum, saveInfo->u.repl.string_lzf) == C_ERR) {
        serverLog(LL_WARNING, "forkless-save: failed to initialize RDB compression");
        return C_ERR;
    }
    if (!(saveInfo->save_rio.flags & RIO_FLAG_SKIP_RDB_CHECKSUM)) {
        saveInfo->save_rio.update_cksum = rioGenericUpdateChecksum;
    }

    /* Write the staged RDB header through the connset. */
    sds header = saveInfo->u.repl.header_buf;
    if (header != NULL && sdslen(header) > 0) {
        if (rioWrite(&saveInfo->save_rio, header, sdslen(header)) == 0) {
            serverLog(LL_WARNING, "forkless-save: error writing RDB header to connset");
            return C_ERR;
        }
    }
    return C_OK;
}

/* Entry point for background thread.
 * Upon entering:
 *  - The RDB header has been written (magic, aux fields, functions)
 *  - The DB size hints have been written
 * This function is responsible for writing all of the dictionary entries. */
/* Under reply blocking, wait until the writes the RDB carries are durable before
 * ending the stream: the replica must not load data the primary could still
 * lose on a crash. The main thread publishes the durable offset; this thread
 * only reads it. Returns C_OK to go on, or C_ERR if every replica went away.
 * Sets *terminated if the save is cancelled while waiting. */
static int waitForDurableCutOffset(forklessSaveInfo *saveInfo, bool *terminated) {
    long long cut = saveInfo->u.repl.durable_cut_offset;
    if (cut < 0 || replyBlockingDurableOffsetForThreads() >= cut) return C_OK;

    serverLog(LL_NOTICE, "forkless-save: waiting for offset %lld to be durable before the RDB EOF", cut);
    while (replyBlockingDurableOffsetForThreads() < cut) {
        if (forklessSaveShouldAbort(&saveInfo->save_rio)) {
            *terminated = true;
            return C_OK;
        }
        handleClosingClients(saveInfo);
        if (listLength(saveInfo->u.repl.clients) == 0) {
            serverLog(LL_WARNING, "forkless-save: all replicas disconnected while waiting for durability");
            return C_ERR;
        }
        usleep(1000);
    }
    /* A cancel (e.g. on demotion) can come with a durable offset of
     * LLONG_MAX, which ends the loop above before it sees the cancel. */
    if (forklessSaveShouldAbort(&saveInfo->save_rio)) *terminated = true;
    return C_OK;
}

static void *forklessSaveProcessor(void *arg) {
    serverAssert(!onServerMainThread());
    forklessSaveInfo *saveInfo = arg;

    /* Pin this background save thread to the configured bgsave CPU list, the
     * same way the fork-based bgsave child does */
    serverSetCpuAffinity(server.bgsave_cpulist);

    serverLog(LL_NOTICE, "forkless-save: background processor started");
    int err = C_OK;

    if (saveInfo->write_target == RDB_WRITE_TARGET_SOCKET) {
        err = initConnset(saveInfo);
        serverLog(LL_DEBUG, "forkless-save: connset init %s, %d clients remain",
                  err == C_OK ? "OK" : "FAILED", (int)listLength(saveInfo->u.repl.clients));
        if (err == C_OK) err = writeSyncPreamble(saveInfo);
    }

    saveInfo->save_rio.check_abort_between_writes = forklessSaveShouldAbort;

    /* The target RDB version: a disk save always emits the current version; a
     * socket save emits the version negotiated for its cohort. */
    int save_rdbver = (saveInfo->write_target == RDB_WRITE_TARGET_SOCKET) ? saveInfo->u.repl.rdbver : RDB_VERSION;

    const unsigned statsIntervalMs = 1000;
    monotime lastStatsTime;
    elapsedStart(&lastStatsTime);
    const unsigned closingClientsIntervalMs = 100;
    monotime lastClosingClientsTime;
    elapsedStart(&lastClosingClientsTime);

    bool done = false;
    bool terminated = false;
    long items = 0;
    while (!done && err == C_OK) {
        bgIteratorItem *item = bgIteratorRead(saveInfo->iterator);

        if (saveInfo->write_target == RDB_WRITE_TARGET_SOCKET &&
            elapsedMs(lastClosingClientsTime) >= closingClientsIntervalMs) {
            elapsedStart(&lastClosingClientsTime);
            handleClosingClients(saveInfo);
            if (listLength(saveInfo->u.repl.clients) == 0) {
                serverLog(LL_WARNING, "forkless-save: all replicas disconnected, aborting");
                err = C_ERR;
                break;
            }
        }

        switch (item->type) {
        case BGITERATOR_ITEM_COMPLETE:
            done = true;
            break;

        case BGITERATOR_ITEM_TERMINATED:
            terminated = true;
            done = true;
            break;

        case BGITERATOR_ITEM_DBENTRY:
            if ((err = writeSelectDb(saveInfo, item->dbid)) == C_ERR) break;
            items++;

            robj key;
            initStaticStringObject(key, objectGetKey(item->u.dbe.de));
            robj *o = item->u.dbe.de;

            long long expire = objectGetExpire(item->u.dbe.de);
            if (rdbSaveKeyValuePair(&saveInfo->save_rio, &key, o, expire, item->dbid, save_rdbver) == -1) {
                serverLog(LL_WARNING, "forkless-save: error writing KV pair");
                err = C_ERR;
            }
            break;

        case BGITERATOR_ITEM_REPLICATION:
            serverAssert(saveInfo->write_target == RDB_WRITE_TARGET_SOCKET);
            if ((err = writeSelectDb(saveInfo, item->dbid)) == C_ERR) break;
            err = writeReplicationData(saveInfo, item);
            break;

        case BGITERATOR_ITEM_SWAPDB:
            /* Should only get SWAPDB for inconsistent (replication) iteration. */
            serverAssert(saveInfo->write_target == RDB_WRITE_TARGET_SOCKET);
            /* Iterator tracks swapdb internally; no special action needed. */
            break;

        case BGITERATOR_ITEM_FLUSHDB:
            /* Should only get FLUSHDB for inconsistent (replication) iteration. */
            serverAssert(saveInfo->write_target == RDB_WRITE_TARGET_SOCKET);
            /* Flush command will be replicated via the replication stream. */
            break;

        default:
            /* bgIteration may deliver item types that are not necessarily relevant to us.
             * New types may also be added in the future. It is the client's responsibility
             * to filter out irrelevant types, so we simply ignore them here. */
            break;
        }

        if (elapsedMs(lastStatsTime) >= statsIntervalMs) {
            elapsedStart(&lastStatsTime);
            atomic_store_explicit(&server.stat_current_save_keys_processed, items, memory_order_relaxed);
        }
    }

    if (err != C_OK && bgIteratorIsTerminating(saveInfo->iterator) && !rioGetWriteError(&saveInfo->save_rio)) {
        /* The write returned an error because the abort check stopped it, not
         * from a real I/O failure (no RIO write error is set). Treat it as a
         * cancel. */
        terminated = true;
        err = C_OK;
    }

    char *message = "";
    if (terminated)
        message = "TERMINATED";
    else if (err != C_OK)
        message = "***ERROR***";
    serverLog(LL_NOTICE, "forkless-save: background processor finished. %ld items processed. %s",
              items, message);

    /* For socket saves, finish the stream through the connset: write the staged
     * tail (repl aux + module AFTER_RDB aux), then emit the EOF opcode + checksum,
     * complete the compressed frame (if any), and write the plain EOF end marker
     * here. */
    if (saveInfo->write_target == RDB_WRITE_TARGET_SOCKET) {
        if (!terminated && err == C_OK) err = waitForDurableCutOffset(saveInfo, &terminated);
        if (!terminated && err == C_OK) {
            sds footer = saveInfo->u.repl.footer_buf;
            if (footer == NULL) {
                /* Tail render failed on the main thread at iteration done. */
                err = C_ERR;
            } else if (rioWrite(&saveInfo->save_rio, footer, sdslen(footer)) == 0) {
                serverLog(LL_WARNING, "forkless-save: error writing RDB tail to connset");
                err = C_ERR;
            } else if (rdbWriteEofAndChecksum(&saveInfo->save_rio) == C_ERR) {
                serverLog(LL_WARNING, "forkless-save: error writing RDB EOF/checksum to connset");
                err = C_ERR;
            } else if (rdbSaveCompressionEnd(&saveInfo->save_rio, &saveInfo->compression_writer, true) == C_ERR) {
                serverLog(LL_WARNING, "forkless-save: error finishing the compressed RDB stream");
                err = C_ERR;
            } else if (rdbWriteEofMarkEnd(&saveInfo->save_rio, saveInfo->u.repl.eofmark) == C_ERR) {
                serverLog(LL_WARNING, "forkless-save: error writing diskless EOF end marker");
                err = C_ERR;
            }
            rioFlush(&saveInfo->save_rio);
        }

        /* Drop replicas that failed or were closed since the last check. */
        handleClosingClients(saveInfo);

        /* Capture total bytes written for this save. */
        saveInfo->bytes_written = saveInfo->save_rio.processed_bytes;

        /* Return clients to non-blocking IO. */
        listNode *ln;
        listIter li;
        listRewind(saveInfo->u.repl.clients, &li);
        while ((ln = listNext(&li)) != NULL) {
            client *c = listNodeValue(ln);
            if (connSetBlocking(c->conn, false) == C_ERR) {
                dropReplicaFromSaveAndQueueForMainThreadFree(saveInfo, c);
            }
        }
        if (!terminated && listLength(saveInfo->u.repl.clients) == 0) err = C_ERR;

        /* A failed or cancelled save abandons the compressed frame. */
        rdbSaveCompressionEnd(&saveInfo->save_rio, &saveInfo->compression_writer, false);
        rioFreeConnset(&saveInfo->save_rio);
    }

    saveInfo->err_code = err;
    bgIteratorClose(saveInfo->iterator);
    return NULL;
}

/* After the bg thread finishes, some clients may have been marked for close
 * (e.g., by the main thread's freeClient path). Remove them from the client
 * list so we don't try to finish the RDB stream to dead connections. */
static void freeClientsMarkedForCloseAfterBgThreadStopped(forklessSaveInfo *saveInfo) {
    serverAssert(onServerMainThread());

    listNode *ln;
    listIter li;
    listRewind(saveInfo->u.repl.clients, &li);
    while ((ln = listNext(&li)) != NULL) {
        client *c = listNodeValue(ln);
        if (c->repl_data && atomic_load_explicit(&c->repl_data->forkless_pending_close, memory_order_relaxed)) {
            serverLog(LL_WARNING, "forkless-save: replica %s closed by primary.", replicationGetReplicaName(c));
            listDelNode(saveInfo->u.repl.clients, ln);
            c->flag.forkless_managed = 0;
            atomic_store_explicit(&c->repl_data->forkless_pending_close, 0, memory_order_relaxed);
            freeClient(c);
        }
    }
}


static void resumeRegularReplicaActivity(client *c) {
    serverAssert(onServerMainThread());


    connSetBlocking(c->conn, false);

    c->flag.forkless_managed = 0;
    connSetPostponeUpdateState(c->conn, clientConnPostponeMaskFromIOState(c));

    /* Since this is a replica client, re-register with priority */
    connSetReadHandler(c->conn, readQueryFromClient);
    connSetPrivateData(c->conn, c);
    connUpdateState(c->conn);
}

static void resumeClientsAndFreeClientList(forklessSaveInfo *saveInfo, bool successful) {
    serverAssert(onServerMainThread());

    listNode *ln;
    listIter li;
    listRewind(saveInfo->u.repl.clients, &li);
    while ((ln = listNext(&li)) != NULL) {
        client *c = listNodeValue(ln);
        if (successful) {
            resumeRegularReplicaActivity(c);
        } else {
            c->flag.forkless_managed = 0;
            freeClient(c);
        }
    }

    listRelease(saveInfo->u.repl.clients);
    saveInfo->u.repl.clients = NULL;
}

static void cleanupSaveInfoAndEmitEndMetrics(forklessSaveInfo *saveInfo) {
    bool cancelled = saveInfo->terminated && saveInfo->err_code == C_OK;
    bool success = !saveInfo->terminated && saveInfo->err_code == C_OK;

    /* A cancel must not count as a failed save, so skip the metrics that set
     * lastbgsave_status (like the fork child's SIGUSR1 whitelist). */
    if (!cancelled && saveInfo->write_target == RDB_WRITE_TARGET_DISK) {
        rdbRecordEndMetrics(RDB_BGSAVE_TYPE_FORKLESS, saveInfo->err_code, time(NULL));
    }
    /* startSaving() fired the persistence start event in this process, so a
     * terminal event must be emitted even on cancel to balance it. */
    stopSaving(success);
    /* Finalize the save state in any case. */
    rdbClearSaveState(time(NULL));
    server.rdb_child_sync_algo = ALGO_NONE;

    if (cancelled) {
        serverLog(LL_WARNING, "forkless-save: forkless save cancelled. %lld seconds.", (long long)server.rdb_save_time_last);
    } else if (success) {
        serverLog(LL_NOTICE, "forkless-save: forkless save complete. %lld seconds.", (long long)server.rdb_save_time_last);
    } else {
        serverLog(LL_WARNING, "forkless-save: forkless save failed. %lld seconds.", (long long)server.rdb_save_time_last);
    }

    /* Notify replicas waiting for BGSAVE to complete */
    updateReplicasWaitingBgsave(success ? C_OK : C_ERR, saveInfo->write_target);

    currentForklessSave = NULL;
    iteratorOwnsIncomingReplication = false;
    atomic_store_explicit(&server.stat_current_save_keys_processed, 0, memory_order_relaxed);
    atomic_store_explicit(&server.stat_current_save_keys_total, 0, memory_order_relaxed);

    if (saveInfo->write_target == RDB_WRITE_TARGET_DISK) {
        serverAssert(saveInfo->save_rio.stream_writer == NULL);
        serverAssert(saveInfo->u.file.temp_file == NULL);
        serverAssert(saveInfo->u.file.final_file == NULL);
    } else {
        serverAssert(saveInfo->write_target == RDB_WRITE_TARGET_SOCKET);
        serverAssert(saveInfo->u.repl.clients == NULL);
        serverAssert(saveInfo->u.repl.header_buf == NULL);
        serverAssert(saveInfo->u.repl.footer_buf == NULL);
    }
    zfree(saveInfo);
}

/* Routine for background thread to close and rename the forkless save snapshot file.
 * Closing the file requires synchronously flushing the content to disk, which can
 * take some time. */
static void forklessSaveCloseSnapshotFile(void *args[]) {
    serverAssert(!onServerMainThread());
    forklessSaveInfo *saveInfo = (forklessSaveInfo *)args[0];
    /* Error or not, close the file... */
    /* Flush the RIO buffer to the OS before fsync, otherwise any bytes still
     * buffered (including the tail written after the last autosync boundary and
     * the RDB footer) are not covered by the fsync below. */
    if (rioFlush(&saveInfo->save_rio) == 0) {
        serverLog(LL_WARNING, "forkless-save: error flushing temp file [%s]: %s",
                  saveInfo->u.file.temp_file, strerror(errno));
        saveInfo->err_code = C_ERR;
    }
    if (valkey_fsync(fileno(saveInfo->save_rio.io.file.fp)) != 0) {
        serverLog(LL_WARNING, "forkless-save: error fsyncing temp file [%s]: %s",
                  saveInfo->u.file.temp_file, strerror(errno));
        saveInfo->err_code = C_ERR;
    }
    if (fclose(saveInfo->save_rio.io.file.fp) != 0) {
        serverLog(LL_WARNING, "forkless-save: error closing temp file [%s]: %s",
                  saveInfo->u.file.temp_file, strerror(errno));
        saveInfo->err_code = C_ERR;
    }

    pthread_mutex_lock(&forkless_rename_mutex);
    if (saveInfo->cancel_requested) saveInfo->terminated = true;
    if (!saveInfo->terminated && saveInfo->err_code == C_OK) {
        if (rename(saveInfo->u.file.temp_file, saveInfo->u.file.final_file) != 0) {
            serverLog(LL_WARNING, "forkless-save: error moving temp file [%s] to destination [%s]: %s",
                      saveInfo->u.file.temp_file, saveInfo->u.file.final_file, strerror(errno));
            saveInfo->err_code = C_ERR;
        } else if (fsyncFileDir(saveInfo->u.file.final_file) != 0) {
            /* fsync the directory so the rename itself survives a crash. */
            serverLog(LL_WARNING, "forkless-save: error syncing directory for [%s]: %s",
                      saveInfo->u.file.final_file, strerror(errno));
            saveInfo->err_code = C_ERR;
        }
    }
    pthread_mutex_unlock(&forkless_rename_mutex);

    if (saveInfo->terminated || saveInfo->err_code != C_OK) {
        bg_unlink(saveInfo->u.file.temp_file);
    }
    sdsfree(saveInfo->u.file.temp_file);
    sdsfree(saveInfo->u.file.final_file);
    saveInfo->u.file.temp_file = NULL;
    saveInfo->u.file.final_file = NULL;
    /* Notify the main thread that I am done closing the file. */
    mutexQueueAdd(saveInfo->foreground_queue, (void *)PROCESS_COMPLETE_ITEM);
}

/* Timer proc which runs in the main valkey event loop. It monitors to see when the background thread
 * completes the action to close and rename the snapshot file at the end of disk based forkless save,
 * and performs the final clean-up actions. */
static long long snapshotEndMonitorTimeProc(struct aeEventLoop *eventLoop, long long id, void *clientData) {
    UNUSED(eventLoop);
    UNUSED(id);
    serverAssert(onServerMainThread());

    forklessSaveInfo *saveInfo = (forklessSaveInfo *)clientData;

    /* I own this mutex queue from the main thread, check to see if the background
       job is done or not. Note we only expect a single notification event here. */
    if (mutexQueuePop(saveInfo->foreground_queue, false) != NULL) {
        mutexQueueRelease(saveInfo->foreground_queue);
        saveInfo->foreground_queue = NULL;
        cleanupSaveInfoAndEmitEndMetrics(saveInfo);
        return AE_NOMORE;
    }
    return SNAPSHOT_FILE_CLOSE_MONITOR_INTERVAL_MS;
}


/* Retire a replica client that is owned by a forkless save from the server's
 * replication tracking. The client object is left alive (the forkless save is
 * still using its connection) and will be freed later by the save; this only
 * removes it from the shared replica state so the rest of the server stops
 * treating it as an attached replica: it is taken out of
 * server.replicas / server.monitors, the derived replica counters are
 * refreshed, its replica/monitor flags are cleared and its referenced
 * replication buffer is released. */
void retireForklessManagedReplica(client *c) {
    list *client_list = (c->flag.monitor) ? server.monitors : server.replicas;
    listNode *ln = listSearchKey(client_list, c);
    serverAssert(ln != NULL);
    listDelNode(client_list, ln);

    if (!(c->flag.monitor)) {
        if (listLength(server.replicas) == 0) server.repl_no_replicas_since = server.unixtime;
        refreshGoodReplicasCount();
    }
    c->flag.replica = 0;
    c->flag.monitor = 0;

    freeReplicaReferencedReplBuffer(c);
}

/* Free a replica the bg thread abandoned onto the foreground queue: clear the
 * forkless flags, reset its repl state, and free it. Runs on the main thread. */
static void freeAbandonedForklessReplica(client *c) {
    serverAssert(onServerMainThread());
    c->flag.forkless_managed = 0;
    if (c->repl_data) {
        atomic_store_explicit(&c->repl_data->forkless_pending_close, 0, memory_order_relaxed);
        c->repl_data->repl_state = REPL_STATE_NONE;
    }
    freeClient(c);
}

static void forklessSaveComplete(bool terminated, void *privdata) {
    serverAssert(onServerMainThread());
    serverLog(LL_NOTICE, "forkless-save: completion proc - %s", (terminated) ? "terminated" : "ok");

    forklessSaveInfo *saveInfo = privdata;
    saveInfo->terminated = terminated;
    /* The save iterator should be terminated and freed at this point in time. */
    saveInfo->iterator = NULL;
    iteratorOwnsIncomingReplication = false;

    if (saveInfo->write_target == RDB_WRITE_TARGET_SOCKET) {
        /* Abandoned forkless replicas are usually freed by the timer proc, but
         * drain the queue here too: anything queued after the last timer tick and
         * before this sync completion must be freed now. */
        if (saveInfo->foreground_queue) {
            void *item;
            while ((item = mutexQueuePop(saveInfo->foreground_queue, false)) != NULL) {
                freeAbandonedForklessReplica((client *)item);
            }
        }

        /* Get rid of any clients which may have been closed after the bg thread completed. */
        freeClientsMarkedForCloseAfterBgThreadStopped(saveInfo);
        if (listLength(saveInfo->u.repl.clients) == 0) saveInfo->terminated = true;

        /* The bg thread already wrote the entire RDB stream (header, body, and
         * the staged footer/EOF) through the connset. Free the buffers. */
        sdsfree(saveInfo->u.repl.header_buf);
        saveInfo->u.repl.header_buf = NULL;
        sdsfree(saveInfo->u.repl.footer_buf);
        saveInfo->u.repl.footer_buf = NULL;

        resumeClientsAndFreeClientList(saveInfo, !saveInfo->terminated && saveInfo->err_code == C_OK);

        /* Shut down the replication monitor timer */
        mutexQueueAdd(saveInfo->foreground_queue, (void *)PROCESS_COMPLETE_ITEM);
        saveInfo->foreground_queue = NULL;

        cleanupSaveInfoAndEmitEndMetrics(saveInfo);
    } else {
        /* For file based forkless save, we need to generate the RDB end marker. and complete the save */
        if (!saveInfo->terminated && saveInfo->err_code == C_OK) {
            saveInfo->err_code = rdbWriteFooter(&saveInfo->save_rio, REPLICA_REQ_NONE) == C_ERR ? C_ERR : C_OK;
        }
        /* Complete the compressed frame (if any) while still on the main thread;
         * the background close job only flushes the bytes already buffered. A
         * failed or cancelled save just releases the codec, and the temp file is
         * deleted by the close job. */
        bool finish = !saveInfo->terminated && saveInfo->err_code == C_OK;
        if (rdbSaveCompressionEnd(&saveInfo->save_rio, &saveInfo->compression_writer, finish) == C_ERR) {
            serverLog(LL_WARNING, "forkless-save: error finishing the compressed RDB stream");
            saveInfo->err_code = C_ERR;
        }

        /* Done writing, capture bytes written (regardless of pass/fail) */
        saveInfo->bytes_written = saveInfo->save_rio.processed_bytes;

        /* Start a cron job to check for the background job completion */
        aeCreateTimeEvent(server.el, SNAPSHOT_FILE_CLOSE_MONITOR_INTERVAL_MS, snapshotEndMonitorTimeProc, saveInfo, NULL);
        /* Submit a background job to close and rename the snapshot file */
        saveInfo->foreground_queue = mutexQueueCreate(); // The monitor proc will delete this
        bioCreateLazyFreeJob(forklessSaveCloseSnapshotFile, 1, saveInfo);
        serverLog(LL_NOTICE, "forkless-save: created background thread to perform snapshot file close and rename");
        /* We will now wait for the background closeSnapshotFile job to complete.
         * The remainder of the cleanup will be performed in the snapshotEndMonitorTimeProc. */
    }
}

static int forklessSaveCommonStart(forklessSaveInfo *saveInfo, int req, int rdbver) {
    serverAssert(onServerMainThread());

    saveInfo->cur_db = -1;

    serverLog(LL_NOTICE, "Using forkless save for next backup");
    rdbRecordStartMetrics(RDB_BGSAVE_TYPE_FORKLESS, saveInfo->write_target);
    startSaving(RDBFLAGS_FORKLESS_SAVE);

    rdbSaveInfo rsi, *rsiptr = NULL;
    /* A socket save's offset is only known at the cut and is emitted in the RDB
     * tail. Don't emit a stale start offset here. */
    if (saveInfo->write_target == RDB_WRITE_TARGET_DISK) rsiptr = rdbPopulateSaveInfo(&rsi);
    if (rdbWriteHeader(&saveInfo->save_rio, req, rdbver, RDBFLAGS_NONE, rsiptr) == C_ERR) return C_ERR;

    /* A data-excluded (functions-only) save has no keyspace, so skip the
     * per-db size hints that would otherwise scan it. */
    if (!(req & REPLICA_REQ_RDB_EXCLUDE_DATA) && writeDbSizeHints(saveInfo) == C_ERR) return C_ERR;

    return C_OK;
}

static void startBackgroundThread(forklessSaveInfo *saveInfo) {
    serverAssert(onServerMainThread());

    pthread_t thread_id;
    pthread_attr_t attr;
    int pthread_rc;
    serverInitThreadAttribute(&attr);
    pthread_rc = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    serverAssert(pthread_rc == 0);
    pthread_rc = pthread_create(&thread_id, &attr, &forklessSaveProcessor, saveInfo);
    serverAssert(pthread_rc == 0);
    pthread_rc = pthread_attr_destroy(&attr);
    serverAssert(pthread_rc == 0);
}

static void forklessMarkSaveFailed(forklessSaveInfo *saveInfo) {
    saveInfo->err_code = C_ERR;
    if (saveInfo->write_target == RDB_WRITE_TARGET_DISK) {
        rdbRecordEndMetrics(RDB_BGSAVE_TYPE_FORKLESS, C_ERR, time(NULL));
    }
    rdbClearSaveState(time(NULL));
    stopSaving(0);
    currentForklessSave = NULL;
    iteratorOwnsIncomingReplication = false;
    serverLog(LL_WARNING, "forkless-save: save failed. %lld seconds.", (long long)server.rdb_save_time_last);
}

/* Save a point-in-time snapshot to the given filename.
 * The filename must be under the server's current working directory.
 * Writes to a temp file and renames to the final filename on completion. */
int forklessSaveToDisk(const char *filename) {
    serverAssert(onServerMainThread());
    serverAssert(currentForklessSave == NULL);
    serverAssert(!isSaveInProgress());
    serverAssert(filename);
    serverLog(LL_NOTICE, "Beginning forklessSaveToDisk");

    server.stat_rdb_saves++;

    /* Use a forkless-specific name with a unique counter so the temp file can't
     * collide with a fork-based rdbSave() (same process) or another forkless
     * save. */
    char tmpfile[256];
    snprintf(tmpfile, sizeof(tmpfile), "temp-forkless-%d-%lld.rdb", (int)getpid(), (long long)server.stat_rdb_saves);

    /* The rename and unlink run later on a BIO thread, after CONFIG SET dir may
     * have changed the cwd. Resolve both paths now so the snapshot lands in the
     * dir the save started in, as it does for a fork-based save. */
    char cwd[MAXPATHLEN];
    if (getcwd(cwd, sizeof(cwd)) == NULL) {
        serverLog(LL_WARNING, "forkless-save: failed to get current directory: %s", strerror(errno));
        return C_ERR;
    }

    FILE *file = fopen(tmpfile, "wb");
    if (file == NULL) {
        serverLog(LL_WARNING, "forkless-save: failed to open temp file [%s] for forkless save: %s",
                  tmpfile, strerror(errno));
        return C_ERR;
    }

    forklessSaveInfo *saveInfo = zcalloc(sizeof(forklessSaveInfo));
    saveInfo->u.file.temp_file = sdscatfmt(sdsempty(), "%s/%s", cwd, tmpfile);
    saveInfo->u.file.final_file = sdscatfmt(sdsempty(), "%s/%s", cwd, filename);
    saveInfo->write_target = RDB_WRITE_TARGET_DISK;

    rioInitWithFile(&saveInfo->save_rio, file);
    if (server.rdb_save_incremental_fsync) {
        rioSetAutoSync(&saveInfo->save_rio, REDIS_AUTOSYNC_BYTES);
        rioSetReclaimCache(&saveInfo->save_rio, 1);
    }

    /* Honor rdbcompression like a fork-based save. The codec and rdbchecksum
     * are sampled here once, before the header is written. */
    compressionAlgo compression_algo = rdbCompressionAlgorithm(server.rdb_compression);
    if (rdbSaveCompressionBegin(&saveInfo->save_rio, &saveInfo->compression_writer, compression_algo,
                                server.rdb_checksum, server.rdb_compression != RDB_COMPRESSION_NO) == C_ERR) {
        /* Nothing was started yet, so skip the save-failed bookkeeping in werr. */
        serverLog(LL_WARNING, "forkless-save: failed to initialize RDB compression");
        goto cleanup;
    }

    int rc = forklessSaveCommonStart(saveInfo, REPLICA_REQ_NONE, RDB_VERSION);
    if (rc != C_OK) goto werr;

    /* Saving to a file indicates a consistent snapshot (a backup at a point in time) */
    saveInfo->iterator = bgIteratorCreateFullScanIter(FORKLESS_SAVE_FILE_ITER_NAME,
                                                      BGITERATOR_CONSISTENCY_START, NULL, forklessSaveComplete, saveInfo);
    if (saveInfo->iterator == NULL) {
        serverLog(LL_WARNING, "forkless-save: error creating iterator");
        goto werr;
    }
    currentForklessSave = saveInfo;

    atomic_store_explicit(&server.stat_current_save_keys_total, dbTotalServerKeyCount(), memory_order_relaxed);
    atomic_store_explicit(&server.stat_current_save_keys_processed, 0, memory_order_relaxed);

    startBackgroundThread(saveInfo);

    /* at this point, background iteration has started (saveInfo will be freed later) */
    return C_OK;

werr:
    forklessMarkSaveFailed(saveInfo);

cleanup:
    rdbSaveCompressionEnd(&saveInfo->save_rio, &saveInfo->compression_writer, false);
    if (file != NULL) {
        if (fclose(file) != 0) {
            serverLog(LL_WARNING, "forkless-save: Could not close temp file [%s]: %s",
                      saveInfo->u.file.temp_file, strerror(errno));
        }
        if (unlink(saveInfo->u.file.temp_file) != 0) {
            serverLog(LL_WARNING, "forkless-save: Could not delete temp file [%s]: %s",
                      saveInfo->u.file.temp_file, strerror(errno));
        }
    }
    sdsfree(saveInfo->u.file.temp_file);
    sdsfree(saveInfo->u.file.final_file);
    zfree(saveInfo);
    return C_ERR;
}

/* Cancels the currently running forkless save, if one is in progress. */
void forklessSaveCancel(void) {
    serverAssert(onServerMainThread());
    if (currentForklessSave == NULL) return;
    if (currentForklessSave->iterator != NULL) {
        bgIteratorTerminate(currentForklessSave->iterator);
    } else {
        /* Iteration is done and the snapshot file is being closed in the background. */
        pthread_mutex_lock(&forkless_rename_mutex);
        currentForklessSave->cancel_requested = true;
        pthread_mutex_unlock(&forkless_rename_mutex);
    }
}

/* Cancels the running forkless save if it streams to replicas. */
void forklessSaveCancelReplicaSync(void) {
    serverAssert(onServerMainThread());
    if (currentForklessSave == NULL || currentForklessSave->write_target != RDB_WRITE_TARGET_SOCKET) return;
    serverLog(LL_NOTICE, "forkless-save: cancelling the replica sync");
    forklessSaveCancel();
}

int isForklessSaveInProgress(void) {
    return server.cur_bgsave_type == RDB_BGSAVE_TYPE_FORKLESS;
}

/* True while a forkless socket save's iterator is still scanning the keyspace
 * and inlining live writes into the RDB stream (see iteratorOwnsIncomingReplication). */
int forklessIteratorOwnsIncomingReplication(void) {
    return iteratorOwnsIncomingReplication;
}


/* Timer proc that runs on the main thread during socket-based forkless save.
 * The bg thread may need to abandon unresponsive replicas, but can't free
 * clients from a non-main thread. It queues them to foreground_queue, and
 * this timer frees them. Also handles the PROCESS_COMPLETE_ITEM sentinel
 * which signals the timer to stop. */
static long long replicationMonitorTimeProc(struct aeEventLoop *eventLoop, long long id, void *clientData) {
    UNUSED(eventLoop);
    UNUSED(id);
    serverAssert(onServerMainThread());

    mutexQueue *monitorQueue = clientData;

    void *item;
    while ((item = mutexQueuePop(monitorQueue, false)) != NULL) {
        if (item == PROCESS_COMPLETE_ITEM) {
            serverLog(LL_DEBUG, "forkless-save: replication monitor timer proc completing");
            mutexQueueRelease(monitorQueue);
            return AE_NOMORE;
        }

        client *c = item;
        freeAbandonedForklessReplica(c);
    }
    return REPLICATION_MONITOR_INTERVAL_MS;
}

/* The socket save renders the RDB header and tail into buffer rios on the main
 * thread, and the bg thread writes them through the cohort's stream. Give them
 * the settings sampled at save start, as rdbSaveCompressionBegin() does for the
 * stream rio: no per-string LZF under a stream codec, and no change when
 * rdbcompression is set during the save. */
static void forklessSetSampledStringLzf(forklessSaveInfo *saveInfo, rio *r) {
    compressionAlgo compr = saveInfo->u.repl.compr;
    r->flags |= RIO_FLAG_STRING_LZF_SAMPLED;
    if (saveInfo->u.repl.string_lzf && (compr == ALGO_NONE || compr == ALGO_LZF)) r->flags |= RIO_FLAG_STRING_LZF;
}

/* Render the RDB tail's main-thread-only parts into the footer_buf
 * for the bg thread to write.
 *
 * The EOF opcode + trailing checksum are NOT written here: this is a main-thread
 * function, and the main thread produces the header and this tail but not the
 * keyspace data, so it cannot compute an accurate checksum.
 *
 * Returns C_OK with footer_buf set, or C_ERR with footer_buf left NULL. */
static int renderForklessRdbTail(forklessSaveInfo *saveInfo) {
    serverAssert(onServerMainThread());

    rio tail;
    rioInitWithBuffer(&tail, sdsempty());
    forklessSetSampledStringLzf(saveInfo, &tail);
    rdbSaveInfo rsi, *rsiptr = rdbPopulateSaveInfo(&rsi);
    serverAssert(rsiptr);

    if (rdbSaveInfoReplAuxFields(&tail, rsiptr) == -1 ||
        rdbWriteModulesAuxAfter(&tail, saveInfo->u.repl.req) == C_ERR) {
        sdsfree(tail.io.buffer.ptr);
        return C_ERR;
    }
    saveInfo->u.repl.footer_buf = tail.io.buffer.ptr;
    return C_OK;
}

/* Pin each replica of the save to the current tail of the shared replication
 * backlog. From the iteration-done cut point on, live writes accumulate in the
 * shared backlog rather than being inlined into the RDB; the bytes are withheld
 * until the replica ACKs. */
static void pinForklessCohortToBacklog(void) {
    serverAssert(onServerMainThread());

    listNode *target_node = listLast(server.repl_buffer_blocks);
    if (target_node == NULL) return;
    size_t target_pos = ((replBufBlock *)listNodeValue(target_node))->used;

    listNode *ln;
    listIter li;
    /* Walk server.replicas rather then the save's client list, since the bg thread may still be
     * removing replicas from the save's list. */
    listRewind(server.replicas, &li);
    while ((ln = listNext(&li)) != NULL) {
        client *c = listNodeValue(ln);
        if (!c->flag.forkless_managed) continue;
        if (c->repl_data && atomic_load_explicit(&c->repl_data->forkless_pending_close, memory_order_relaxed)) continue;
        serverAssert(c->repl_data);
        ((replBufBlock *)listNodeValue(target_node))->refcount++;
        if (c->repl_data->ref_repl_buf_node != NULL) {
            ((replBufBlock *)listNodeValue(c->repl_data->ref_repl_buf_node))->refcount--;
        }
        c->repl_data->ref_repl_buf_node = target_node;
        c->repl_data->ref_block_pos = target_pos;
    }
}

/* Called on the main thread when the bg iterator finishes iterating all keys.
 * This is the iteration-done cut point. The bg thread has written all key data
 * but not the RDB tail yet. Two independent things happen here:
 *
 *   1. We render the RDB tail (repl aux fields — carrying the offset — plus the
 *      module AFTER_RDB aux) into footer_buf for the bg thread to emit after the
 *      keyspace (renderForklessRdbTail).
 *
 *   2. We pick this instant as the offset cut point: from here on, live writes
 *      stop being inlined into the RDB and instead accumulate in the shared
 *      replication backlog, so we pin each replica to the backlog tail now
 *      (pinForklessCohortToBacklog). */
static bool forklessDoneIteratingKeyspace(void *privdata) {
    serverAssert(onServerMainThread());

    forklessSaveInfo *saveInfo = privdata;
    serverAssert(saveInfo->write_target == RDB_WRITE_TARGET_SOCKET);

    serverLog(LL_NOTICE, "forkless-save: replication done - primary_repl_offset: %lld",
              server.primary_repl_offset);

    /* Writes made during the scan were inlined into the RDB and the keyspace
     * reflects them, so the replica must not finish loading it before they are
     * durable on this node. Record the offset the bg thread waits for, and
     * publish the current durable offset so the wait does not start from a
     * value left over from before reply blocking was enabled. */
    if (isPrimaryReplyBlockingEnabled()) {
        saveInfo->u.repl.durable_cut_offset = server.primary_repl_offset;
        replyBlockingPublishDurableOffset();
    } else {
        saveInfo->u.repl.durable_cut_offset = -1;
    }

    /* Stage the RDB tail for the bg thread. On failure, footer_buf stays NULL
     * and the bg thread fails the save cleanly when it finds no tail to write. */
    if (renderForklessRdbTail(saveInfo) == C_ERR) {
        serverLog(LL_WARNING, "forkless-save: error rendering RDB tail at iteration done");
    } else {
        /* Move the cohort onto the shared backlog for post-cut-point writes. */
        pinForklessCohortToBacklog();
    }

    /* The iterator is done inlining replication. from here,
     * live writes reach the cohort through the shared backlog. */
    iteratorOwnsIncomingReplication = false;

    return true;
}

int forklessSaveToSockets(int req, int rdbver, compressionAlgo compr) {
    serverAssert(onServerMainThread());
    serverAssert(currentForklessSave == NULL);

    forklessSaveInfo *saveInfo = zmalloc(sizeof(forklessSaveInfo));
    memset(saveInfo, 0, sizeof(forklessSaveInfo));
    saveInfo->terminated = false;
    saveInfo->write_target = RDB_WRITE_TARGET_SOCKET;
    saveInfo->u.repl.req = req;
    saveInfo->u.repl.rdbver = rdbver;
    /* Sample the stream settings here; the bg thread applies them. */
    saveInfo->u.repl.compr = compr;
    saveInfo->u.repl.checksum = server.rdb_checksum;
    saveInfo->u.repl.string_lzf = server.rdb_compression != RDB_COMPRESSION_NO;

    /* Collect matching replicas in WAIT_BGSAVE_END state (already set up by startBgsaveForReplication) */
    saveInfo->u.repl.clients = listCreate();
    sds client_ids = sdsempty();
    listNode *ln;
    listIter li;
    listRewind(server.replicas, &li);
    while ((ln = listNext(&li)) != NULL) {
        client *c = listNodeValue(ln);
        serverAssert(c->repl_data);
        if (c->repl_data->repl_state == REPLICA_STATE_WAIT_BGSAVE_END &&
            isReplicaInCohort(c, req, rdbver, compr)) {
            client_ids = sdscatprintf(client_ids, " %s (client %llu)", replicationGetReplicaName(c),
                                      (unsigned long long)c->id);
            listAddNodeTail(saveInfo->u.repl.clients, c);
            c->flag.forkless_managed = 1;
        }
    }
    serverAssert(listLength(saveInfo->u.repl.clients) > 0);
    serverLog(LL_NOTICE, "forkless-save: beginning save to replicas:%s", client_ids);
    sdsfree(client_ids);
    saveInfo->foreground_queue = NULL;

    /* Render the RDB header into a buffer up front. The bg thread writes the
     * diskless $EOF framing (NOT part of the RDB, so excluded from the RDB
     * checksum), then this header buffer, then the keyspace; there is no
     * per-replica COB. The replica expects:
     *   $EOF:<40-byte-marker>\r\n<RDB data><marker> */
    saveInfo->u.repl.header_buf = sdsempty();
    saveInfo->u.repl.footer_buf = NULL;
    rioInitWithBuffer(&saveInfo->save_rio, saveInfo->u.repl.header_buf);
    forklessSetSampledStringLzf(saveInfo, &saveInfo->save_rio);

    /* Generate the EOF marker here on the main thread */
    getRandomHexChars(saveInfo->u.repl.eofmark, RDB_EOF_MARK_SIZE);

    int rc = forklessSaveCommonStart(saveInfo, saveInfo->u.repl.req, saveInfo->u.repl.rdbver);
    if (rc != C_OK) goto werr;

    /* The buffer rio may have reallocated the sds; keep the saved pointer in
     * sync so the bg thread writes the full header and we free the right sds. */
    saveInfo->u.repl.header_buf = saveInfo->save_rio.io.buffer.ptr;

    /* Disable read handlers on replica connections. We don't want the main
     * thread processing REPLCONF ACK or other commands from replicas while
     * the bg thread is writing to their sockets. Read handlers are restored
     * in resumeRegularReplicaActivity(). */
    listRewind(saveInfo->u.repl.clients, &li);
    while ((ln = listNext(&li)) != NULL) {
        client *c = listNodeValue(ln);
        waitForClientIO(c);
        connSetReadHandler(c->conn, NULL);
        connSetPostponeUpdateState(c->conn, clientConnPostponeMaskFromIOState(c));
    }

    /* Create a timer to process abandoned clients from the bg thread.
     * The bg thread can't free clients directly — it queues them to
     * foreground_queue, and this timer frees them on the main thread. */
    saveInfo->foreground_queue = mutexQueueCreate();
    long long timeProcId = aeCreateTimeEvent(server.el, REPLICATION_MONITOR_INTERVAL_MS,
                                             replicationMonitorTimeProc, saveInfo->foreground_queue, NULL);
    if (timeProcId == AE_ERR) {
        mutexQueueRelease(saveInfo->foreground_queue);
        saveInfo->foreground_queue = NULL;
        serverLog(LL_WARNING, "forkless-save: error creating replicationMonitorTimeProc");
        goto werr;
    }

    /* Create iterator with CONSISTENCY_EVENTUAL flag (no consistent snapshot needed).
     * forklessDoneIteratingKeyspace is called on the main thread when iteration finishes. */
    saveInfo->iterator = bgIteratorCreateFullScanIter(FORKLESS_SOCKET_ITER_NAME,
                                                      BGITERATOR_CONSISTENCY_EVENTUAL, forklessDoneIteratingKeyspace, forklessSaveComplete, saveInfo);
    if (saveInfo->iterator == NULL) {
        serverLog(LL_WARNING, "forkless-save: error creating iterator");
        goto werr;
    }
    currentForklessSave = saveInfo;
    iteratorOwnsIncomingReplication = true;

    atomic_store_explicit(&server.stat_current_save_keys_total, dbTotalServerKeyCount(), memory_order_relaxed);
    atomic_store_explicit(&server.stat_current_save_keys_processed, 0, memory_order_relaxed);

    startBackgroundThread(saveInfo);

    return C_OK;

werr:
    forklessMarkSaveFailed(saveInfo);
    if (saveInfo->foreground_queue) {
        /* Signal the monitor timer to stop */
        mutexQueueAdd(saveInfo->foreground_queue, (void *)PROCESS_COMPLETE_ITEM);
        saveInfo->foreground_queue = NULL;
    }
    if (saveInfo->u.repl.clients) {
        resumeClientsAndFreeClientList(saveInfo, false);
    }
    sdsfree(saveInfo->u.repl.header_buf);
    saveInfo->u.repl.header_buf = NULL;
    sdsfree(saveInfo->u.repl.footer_buf);
    saveInfo->u.repl.footer_buf = NULL;
    zfree(saveInfo);
    return C_ERR;
}

/* Appends forkless save INFO metrics to the provided sds string. */
sds forkless_catInfo(sds info) {
    long long estimated_seconds_remaining = -1;

    if (onServerMainThread()) {
        bgIterator *iter = currentForklessSave ? currentForklessSave->iterator : NULL;
        if (iter != NULL) {
            bgIteratorStatus status = {0};
            bgIteratorGetStatus(iter, &status);

            if (status.dbentries_processed > 0) {
                long long total_keys =
                    (long long)atomic_load_explicit(&server.stat_current_save_keys_total, memory_order_relaxed);
                /* The ETA is best effort. Clamp at 0 since dbentries_processed
                 * can exceed total_keys (e.g. a full sync may process more than
                 * the start-time key count). */
                long long remaining = max(total_keys - (long long)status.dbentries_processed, 0);
                estimated_seconds_remaining = remaining * status.runtime_ms / status.dbentries_processed / 1000;
            }
        }
    }

    return sdscatprintf(info, "forkless_estimated_seconds_remaining:%lld\r\n", estimated_seconds_remaining);
}

/* Appends forkless debug metrics to the provided sds string. */
sds forkless_catDebugInfo(sds info) {
    bgIteratorStatus status = {0};
    long long current_item_ms = -1;

    if (onServerMainThread()) {
        bgIterator *iter = currentForklessSave ? currentForklessSave->iterator : NULL;
        if (iter != NULL) {
            bgIteratorGetStatus(iter, &status);
            current_item_ms = status.current_item_ms;
        }
    }

    return sdscatprintf(info,
                        "forkless_current_item_ms:%lld\r\n"
                        "forkless_current_queue_length:%lu\r\n"
                        "forkless_queue_length_target:%lu\r\n"
                        "forkless_dbentries_queued:%lu\r\n"
                        "forkless_dbentries_processed:%lu\r\n",
                        current_item_ms,
                        status.queue_length,
                        status.queue_length_target,
                        status.dbentries_queued,
                        status.dbentries_processed);
}
