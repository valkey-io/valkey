/* Asynchronous replication implementation.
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
/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "server.h"
#include "sds.h"
#include "cluster.h"
#include "cluster_slot_stats.h"
#include "bio.h"
#include "functions.h"
#include "connection.h"
#include "module.h"
#include "cluster_migrateslots.h"
#include "io_threads.h"
#include "rdb_transcoder.h"
#include "bgiteration.h"
#include "forkless.h"

#include <memory.h>
#include <stddef.h>
#include <sys/time.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <ctype.h>

void cleanupTransferResources(void);
void replicationAbortSyncTransfer(void);
void replicationDiscardCachedPrimary(void);
void replicationResurrectCachedPrimary(connection *conn);
void replicationResurrectProvisionalPrimary(void);
void replicationSendAck(void);
static int replicaPutOnline(client *replica);
static void replicaStartCommandStream(client *replica);
int cancelReplicationHandshake(int reconnect);
void replicationSteadyStateInit(void);
void dualChannelSetupMainConnForPsync(connection *conn);
int dualChannelSyncHandleRdbLoadCompletion(int disk_based_sync);
static void dualChannelFullSyncWithPrimary(connection *conn);
void syncWithPrimary(connection *conn);
int connectWithPrimary(void);
void replicationMaybeSwitchToPrimaryAfterSyncFromReplica(void);
static void replicationArmSwitchToPrimaryAfterSyncFromReplica(void);

/* We take a global flag to remember if this instance generated an RDB
 * because of replication, so that we can remove the RDB file in case
 * the instance is configured to have no persistence. */
int RDBGeneratedByReplication = 0;

/* Bumped by every cancelReplicationHandshake() that cancels a sync. Loading
 * a primary RDB from disk processes events, and one of them (e.g. a cluster
 * bus message that moves us to a new primary) can cancel the sync being
 * loaded. */
static unsigned long long repl_handshake_cancellations = 0;

/* --------------------------- Utility functions ---------------------------- */
ConnectionType *connTypeOfReplication(void) {
    if (server.tls_replication) {
        return connectionTypeTls();
    }

    return connectionTypeTcp();
}

static compressionAlgo replCompressionAlgorithm(void) {
    switch ((repl_compression_mode)server.repl_compression) {
    case REPL_COMPRESSION_NO: return ALGO_NONE;
    case REPL_COMPRESSION_YES:
    case REPL_COMPRESSION_LZ4: return ALGO_LZ4;
    case REPL_COMPRESSION_ZSTD: return ALGO_ZSTD;
    default: serverPanic("Unknown repl compression mode: %d", server.repl_compression);
    }
}

/* Append the capabilities advertised for a configured compression mode.
 * argv and lens must have room for four entries beyond argc. Zstd-capable
 * replicas also advertise LZ4 so an LZ4 primary can use the compatible codec
 * instead of dropping to plaintext. */
static int appendReplCompressionCapabilities(char **argv, size_t *lens, size_t argv_capacity, int argc, compressionAlgo algo) {
    serverAssert(argv_capacity >= (size_t)argc + 4);
    switch (algo) {
    case ALGO_NONE: return argc;
    case ALGO_ZSTD:
        argv[argc] = "capa";
        lens[argc++] = strlen("capa");
        argv[argc] = REPLICA_CAPA_ZSTD_STR;
        lens[argc++] = strlen(REPLICA_CAPA_ZSTD_STR);
        /* fall through */
    case ALGO_LZ4:
        argv[argc] = "capa";
        lens[argc++] = strlen("capa");
        argv[argc] = REPLICA_CAPA_LZ4_STR;
        lens[argc++] = strlen(REPLICA_CAPA_LZ4_STR);
        return argc;
    default: serverPanic("Unsupported replication compression algorithm: %d", algo);
    }
}

/* The whole-stream compression codec of the on-disk RDB (dump.rdb) format, i.e.
 * the codec that frames the entire RDB and is therefore what a disk-based full
 * sync sends verbatim. Derived from the configured rdbcompression codec, mapping
 * LZF to ALGO_NONE: LZF is a per-string codec inside a plain RDB envelope, not a
 * whole-stream frame. Any future whole-stream codec (e.g. zstd) flows through
 * unchanged. Ungated by replica capability, since it describes the file itself. */
static compressionAlgo rdbStreamCompressionAlgorithm(void) {
    compressionAlgo algo = rdbCompressionAlgorithm(server.rdb_compression);
    return algo == ALGO_LZF ? ALGO_NONE : algo;
}

/* Whether a replica accepts the codec used for a streaming-compressed payload. */
static bool replicaAcceptsCompressionAlgorithm(int replica_capa, compressionAlgo compression_algo) {
    switch (compression_algo) {
    case ALGO_NONE: return true;
    case ALGO_LZ4: return replica_capa & REPLICA_CAPA_LZ4;
    case ALGO_ZSTD: return replica_capa & REPLICA_CAPA_ZSTD;
    default: return false;
    }
}

/* Negotiate the wire compression codec for a replica: the strongest codec that
 * the configured repl-compression permits (as a ceiling) and that the replica
 * advertised it can decode. Codec strength follows the compressionAlgo enum
 * order (higher value = stronger), so this walks down from the configured codec
 * and returns the first the replica accepts; ALGO_NONE (plaintext) is always
 * accepted and forms the floor. A codec stronger than configured is never used,
 * and a replica that cannot decode the configured codec falls back to the
 * strongest weaker one it can (e.g. a zstd primary serves an lz4-only replica
 * with lz4 rather than dropping to plaintext). */
static compressionAlgo replicaNegotiatedCompressionAlgorithm(int replica_capa) {
    for (int algo = replCompressionAlgorithm(); algo > ALGO_NONE; algo--) {
        if (replicaAcceptsCompressionAlgorithm(replica_capa, algo)) return algo;
    }
    return ALGO_NONE;
}

/* True when the replica's live transport no longer matches what the current
 * config would negotiate for it. */
static bool replicaCompressionNeedsRenegotiation(client *replica) {
    compressionAlgo active = replica->repl_data->repl_compression ? replica->repl_data->repl_compression->compressor.algo : ALGO_NONE;
    return replicaNegotiatedCompressionAlgorithm(replica->repl_data->replica_capa) != active;
}

/* Runtime repl-compression changes converge by reconnect, since a live link
 * cannot switch between plaintext and compressed mid-stream; the reconnects
 * attempt partial resync before falling back to a full sync. Both reconcile
 * steps run from replicationCron: that is always after the CONFIG SET that
 * requested them has finished, and they pause during a failover so a transport
 * change never disconnects the failover target. */

/* Disconnect at most one online replica whose transport mismatches the
 * current setting. Stateless and idempotent, called every cron tick: at most
 * one link converges per tick, so a config change never disconnects the
 * whole fleet at once. Still-syncing replicas keep their frozen decision and
 * become eligible for reconciliation after they are online. */
static void reconcileReplicaCompression(void) {
    listIter li;
    listNode *ln;

    listRewind(server.replicas, &li);
    while ((ln = listNext(&li))) {
        client *replica = ln->value;
        if (replica->repl_data->repl_state != REPLICA_STATE_ONLINE) continue;
        if (replica->repl_data->repl_start_cmd_stream_on_ack || replica->flag.close_asap) continue;
        if (!replicaCompressionNeedsRenegotiation(replica)) continue;

        serverLog(LL_NOTICE, "Disconnecting replica %s to renegotiate replication compression (now %s)",
                  replicationGetReplicaName(replica), compressionAlgoName(replCompressionAlgorithm()));
        freeClientAsync(replica);
        return;
    }
}

/* Drop an established upstream link when its advertised capability no longer
 * matches the current configuration. A change made during handshake or full
 * sync waits until the link is connected, preserving the in-progress sync. */
static void reconcileUpstreamCompression(void) {
    if (!server.primary_host || server.repl_state != REPL_STATE_CONNECTED) return;
    if (server.repl_compression_advertised == REPL_COMPRESSION_CAPA_UNKNOWN) return;
    serverAssert(server.primary != NULL);
    if (server.primary->flag.close_asap) return;

    compressionAlgo configured_algo = replCompressionAlgorithm();
    compressionAlgo advertised_algo = (compressionAlgo)server.repl_compression_advertised;
    if (configured_algo == advertised_algo) return;

    /* A retired reader means the live stream was classified as plaintext.
     * Disabling compression then needs no reconnect; a future handshake will
     * advertise the new setting. */
    if (configured_algo == ALGO_NONE && !server.repl_stream_reader) return;

    serverLog(LL_NOTICE, "Disconnecting from primary to renegotiate replication compression (now %s)",
              compressionAlgoName(configured_algo));
    server.repl_compression_advertised = REPL_COMPRESSION_CAPA_UNKNOWN;
    freeClientAsync(server.primary);
}

/* Enable framed transport compression for a replica at PSYNC completion when
 * it advertised support for the primary's selected codec. The write path emits
 * the VCS envelope with the first compressed batch. No-ops when the link stays
 * plaintext or is already compressed (dual-channel reaches both the +CONTINUE
 * and put-online paths). Returns C_ERR when initialization failed; the caller
 * drops the link. */
static int replicaEnableCompressionIfNegotiated(client *replica) {
    compressionAlgo algo = replicaNegotiatedCompressionAlgorithm(replica->repl_data->replica_capa);
    if (algo == ALGO_NONE) return C_OK;
    if (replica->repl_data->repl_compression) return C_OK;

    serverAssert(replica->io_write_state == CLIENT_IDLE);

    replicaCompressionState *compression = zcalloc(sizeof(*compression));
    bool want_integrity = !connIsIntegrityChecked(replica->conn);
    uint8_t checksum_flags = want_integrity ? streamCodecIntegrityChecksumFlags(algo) : 0;
    if (streamCompressorInit(&compression->compressor, algo, 0, checksum_flags) != C_OK) {
        zfree(compression);
        serverLog(LL_WARNING, "Failed to initialize compression for replica %s", replicationGetReplicaName(replica));
        return C_ERR;
    }
    compression->out_buf = sdsempty();
    if (want_integrity && streamCodecNeedsBoundedFramesForIntegrity(algo))
        compression->frame_max_bytes = REPL_COMPRESSION_BATCH_SIZE;

    replica->repl_data->repl_compression = compression;

    serverLog(LL_NOTICE, "Replication compression enabled for replica %s (algo=%s)", replicationGetReplicaName(replica),
              compressionAlgoName(algo));
    return C_OK;
}

static void replFreeStreamReader(void) {
    if (server.repl_stream_reader) {
        streamPushReaderFree(server.repl_stream_reader);
        zfree(server.repl_stream_reader);
        server.repl_stream_reader = NULL;
    }
}

/* (Re)create the replica-side push reader for a fresh primary stream. A primary
 * can compress only with the codec this replica advertised in the current
 * handshake, so keep the ordinary read path when it advertised none. The
 * primary may still choose plaintext; classify that from the leading bytes. */
static void replResetStreamReader(void) {
    replFreeStreamReader();
    serverAssert(server.repl_compression_advertised != REPL_COMPRESSION_CAPA_UNKNOWN);
    if (server.repl_compression_advertised == ALGO_NONE) return;
    server.repl_stream_reader = zmalloc(sizeof(*server.repl_stream_reader));
    streamPushReaderInit(server.repl_stream_reader, VCS_STREAM_REPL);
}

bool replStreamHasPendingDecode(void) {
    return server.repl_stream_reader && streamPushReaderHasPendingDecode(server.repl_stream_reader);
}

/* Decode wire bytes into primary->querybuf, advancing read_reploff by the
 * decoded byte count. handleReadResult accounts the encoded bytes in network
 * statistics but skips read_reploff while this reader is active. Returns the
 * decoded byte count (0 means a partial envelope or compressed block was
 * buffered), or -1 when the stream is corrupt and the caller should disconnect
 * the link. Once the probe classifies the stream as plaintext, the reader
 * retires itself: later reads take the regular read path on the main thread
 * (callers gate on server.repl_stream_reader). */
ssize_t replDecodeToQueryBuf(client *primary, const void *wire_buf, size_t wire_len, size_t output_budget) {
    streamPushReader *reader = server.repl_stream_reader;
    serverAssert(reader != NULL);
    if (wire_len == 0 && !streamPushReaderHasPendingDecode(reader)) return 0;
    serverAssert(output_budget > 0);

    /* Decoded output grows the query buffer, so it must be private. The
     * reader path never assigns the thread-shared query buffer, so the
     * buffer here is always private or NULL. */
    if (primary->querybuf == NULL) primary->querybuf = sdsempty();

    size_t before = sdslen(primary->querybuf);
    const void *input = wire_buf;
    size_t input_len = wire_len;
    streamPushReaderResult result;
    do {
        size_t produced = sdslen(primary->querybuf) - before;
        result = streamPushReaderFeed(reader, input, input_len, &primary->querybuf, output_budget - produced);
        if (result == STREAM_PUSH_READER_ERR) return -1;
        input = NULL;
        input_len = 0;
        if (result == STREAM_PUSH_READER_FRAME_DONE &&
            streamPushReaderStartNextFrame(reader) != C_OK) {
            return -1;
        }
    } while (result == STREAM_PUSH_READER_FRAME_DONE &&
             streamPushReaderHasPendingDecode(reader) &&
             sdslen(primary->querybuf) - before < output_budget);

    size_t produced = sdslen(primary->querybuf) - before;
    if (primary->querybuf_peak < sdslen(primary->querybuf)) primary->querybuf_peak = sdslen(primary->querybuf);

    primary->repl_data->read_reploff += (long long)produced;

    /* Plaintext stream confirmed: the reader is pure overhead from here on. */
    if (reader->state == STREAM_PUSH_READER_PASSTHROUGH) replFreeStreamReader();
    return (ssize_t)produced;
}

/* Return the pointer to a string representing the replica ip:listening_port
 * pair. Mostly useful for logging, since we want to log a replica using its
 * IP address and its listening port which is more clear for the user, for
 * example: "Closing connection with replica 10.1.2.3:6380". */
char *replicationGetReplicaName(client *c) {
    static char buf[NET_HOST_PORT_STR_LEN];
    char ip[NET_IP_STR_LEN];

    ip[0] = '\0';
    buf[0] = '\0';
    if (c->repl_data->replica_addr || connAddrPeerName(c->conn, ip, sizeof(ip), NULL) != -1) {
        char *addr = c->repl_data->replica_addr ? c->repl_data->replica_addr : ip;
        if (c->repl_data->replica_listening_port)
            formatAddr(buf, sizeof(buf), addr, c->repl_data->replica_listening_port);
        else
            snprintf(buf, sizeof(buf), "%s:<unknown-replica-port>", addr);
    } else {
        snprintf(buf, sizeof(buf), "client id #%llu", (unsigned long long)c->id);
    }
    return buf;
}

/* Plain unlink() can block for quite some time in order to actually apply
 * the file deletion to the filesystem. This call removes the file in a
 * background thread instead. We actually just do close() in the thread,
 * by using the fact that if there is another instance of the same file open,
 * the foreground unlink() will only remove the fs name, and deleting the
 * file's storage space will only happen once the last reference is lost. */
int bg_unlink(const char *filename) {
    int fd = open(filename, O_RDONLY | O_NONBLOCK);
    if (fd == -1) {
        /* Can't open the file? Fall back to unlinking in the main thread. */
        return unlink(filename);
    } else {
        /* The following unlink() removes the name but doesn't free the
         * file contents because a process still has it open. */
        int retval = unlink(filename);
        if (retval == -1) {
            /* If we got an unlink error, we just return it, closing the
             * new reference we have to the file. */
            int old_errno = errno;
            close(fd); /* This would overwrite our errno. So we saved it. */
            errno = old_errno;
            return -1;
        }
        bioCreateCloseJob(fd, 0, 0);
        return 0; /* Success. */
    }
}

/* ---------------------------------- PRIMARY -------------------------------- */

void createReplicationBacklog(void) {
    serverAssert(server.repl_backlog == NULL);
    server.repl_backlog = zmalloc(sizeof(replBacklog));
    server.repl_backlog->ref_repl_buf_node = NULL;
    server.repl_backlog->unindexed_count = 0;
    server.repl_backlog->blocks_index = raxNew();
    server.repl_backlog->histlen = 0;
    /* We don't have any data inside our buffer, but virtually the first
     * byte we have is the next byte that will be generated for the
     * replication stream. */
    server.repl_backlog->offset = server.primary_repl_offset + 1;
}

/* This function is called when the user modifies the replication backlog
 * size at runtime. It is up to the function to resize the buffer and setup it
 * so that it contains the same data as the previous one (possibly less data,
 * but the most recent bytes, or the same data and more free space in case the
 * buffer is enlarged). */
void resizeReplicationBacklog(void) {
    if (server.repl_backlog_size < CONFIG_REPL_BACKLOG_MIN_SIZE)
        server.repl_backlog_size = CONFIG_REPL_BACKLOG_MIN_SIZE;
    if (server.repl_backlog) incrementalTrimReplicationBacklog(REPL_BACKLOG_TRIM_BLOCKS_PER_CALL);
}

void freeReplicationBacklog(void) {
    serverAssert(listLength(server.replicas) == 0);
    if (server.repl_backlog == NULL) return;

    /* Decrease the start buffer node reference count. */
    if (server.repl_backlog->ref_repl_buf_node) {
        replBufBlock *o = listNodeValue(server.repl_backlog->ref_repl_buf_node);
        serverAssert(o->refcount == 1); /* Last reference. */
        o->refcount--;
    }

    /* Replication buffer blocks are completely released when we free the
     * backlog, since the backlog is released only when there are no replicas
     * and the backlog keeps the last reference of all blocks. */
    freeReplicationBacklogRefMemAsync(server.repl_buffer_blocks, server.repl_backlog->blocks_index);
    resetReplicationBuffer();
    zfree(server.repl_backlog);
    server.repl_backlog = NULL;
}

/* To make search offset from replication buffer blocks quickly
 * when replicas ask partial resynchronization, we create one index
 * block every REPL_BACKLOG_INDEX_PER_BLOCKS blocks. */
void createReplicationBacklogIndex(listNode *ln) {
    server.repl_backlog->unindexed_count++;
    if (server.repl_backlog->unindexed_count >= REPL_BACKLOG_INDEX_PER_BLOCKS) {
        replBufBlock *o = listNodeValue(ln);
        uint64_t encoded_offset = htonu64(o->repl_offset);
        raxInsert(server.repl_backlog->blocks_index, (unsigned char *)&encoded_offset, sizeof(uint64_t), ln, NULL);
        server.repl_backlog->unindexed_count = 0;
    }
}

/* Rebase replication buffer blocks' offset since the initial
 * setting offset starts from 0 when primary restart. */
void rebaseReplicationBuffer(long long base_repl_offset) {
    raxFree(server.repl_backlog->blocks_index);
    server.repl_backlog->blocks_index = raxNew();
    server.repl_backlog->unindexed_count = 0;

    listIter li;
    listNode *ln;
    listRewind(server.repl_buffer_blocks, &li);
    while ((ln = listNext(&li))) {
        replBufBlock *o = listNodeValue(ln);
        o->repl_offset += base_repl_offset;
        createReplicationBacklogIndex(ln);
    }
}

/* Return a client by ID, or NULL if the client ID is not in the set
 * of replicas waiting psync clients. */
static inline client *lookupRdbClientByID(uint64_t id) {
    id = htonu64(id);
    void *c = NULL;
    raxFind(server.replicas_waiting_psync, (unsigned char *)&id, sizeof(id), &c);
    return c;
}

/* Decide which RDB version to send to a replica. */
int replicaRdbVersion(client *replica) {
    if (!(replica->repl_data->replica_capa & REPLICA_CAPA_EOF)) {
        /* The replica doesn't have CAPA EOF, so we need to use disk-based
         * replication, but we don't want to write an old RDB version to disk,
         * because it can be reused for disk-based full sync to other replicas,
         * so we force the latest RDB version. */
        return RDB_VERSION;
    }
    /* Search the version map backwards to select the highest RDB version the
     * replica understands. */
    const int n = sizeof(RDB_VERSION_MAP) / sizeof(RDB_VERSION_MAP[0]);
    for (int i = n - 1; i >= 0; i--) {
        if (replica->repl_data->replica_version >= RDB_VERSION_MAP[i][1]) {
            return RDB_VERSION_MAP[i][0];
        }
    }
    /* Fallback to RDB 11, which was introduced in 7.2.
     *
     * 7.2 and older don't report their version. If no version was provided, we
     * assume it's 7.2. We don't currently produce RDB 10 (7.0) and RDB 9
     * (5.0--6.2). */
    return 11;
}

/* Replication: Primary side - connections association.
 * During dual channel sync, association is used to keep replication data
 * in the backlog until the replica requests PSYNC.
 * Association occurs in two forms:
 * 1. If there's an existing buffer block at fork time, the replica is attached to the tail.
 * 2. If there's no tail, the replica is attached when a new buffer block is created
 *    (see the Retrospect function below).
 * The replica RDB client ID is used as a unique key for this association.
 * If a COB overrun occurs, the association is deleted and the RDB connection is dropped. */
void addRdbReplicaToPsyncWait(client *replica_rdb_client) {
    listNode *ln = NULL;
    replBufBlock *tail = NULL;
    if (server.repl_backlog == NULL) {
        createReplicationBacklog();
    } else {
        ln = listLast(server.repl_buffer_blocks);
        tail = ln ? listNodeValue(ln) : NULL;
        if (tail) {
            tail->refcount++;
        }
    }
    dualChannelServerLog(LL_DEBUG, "Add rdb replica %s to waiting psync, with cid %llu, %s ",
                         replicationGetReplicaName(replica_rdb_client), (unsigned long long)replica_rdb_client->id,
                         tail ? "tracking repl-backlog tail" : "no repl-backlog to track");
    replica_rdb_client->repl_data->ref_repl_buf_node = tail ? ln : NULL;
    /* Prevent rdb client from being freed before psync is established. */
    replica_rdb_client->flag.protected_rdb_channel = 1;
    uint64_t id = htonu64(replica_rdb_client->id);
    raxInsert(server.replicas_waiting_psync, (unsigned char *)&id, sizeof(id), replica_rdb_client, NULL);
}

/* Attach waiting psync replicas with new replication backlog head. */
void backfillRdbReplicasToPsyncWait(void) {
    listNode *ln = listFirst(server.repl_buffer_blocks);
    replBufBlock *head = ln ? listNodeValue(ln) : NULL;
    raxIterator iter;

    if (head == NULL) return;
    /* Update waiting psync replicas to wait on new buffer block */
    raxStart(&iter, server.replicas_waiting_psync);
    raxSeek(&iter, "^", NULL, 0);
    while (raxNext(&iter)) {
        client *replica_rdb_client = iter.data;
        if (replica_rdb_client->repl_data->ref_repl_buf_node) continue;
        replica_rdb_client->repl_data->ref_repl_buf_node = ln;
        head->refcount++;
        dualChannelServerLog(LL_DEBUG, "Attach replica rdb client %llu to repl buf block",
                             (long long unsigned int)replica_rdb_client->id);
    }
    raxStop(&iter);
}

void removeReplicaFromPsyncWait(client *replica_main_client) {
    listNode *ln;
    replBufBlock *o;
    /* Get replBufBlock pointed by this replica */
    client *replica_rdb_client = lookupRdbClientByID(replica_main_client->repl_data->associated_rdb_client_id);
    /* Callers must confirm the rdb client exists via lookupRdbClientByID() first. */
    serverAssert(replica_rdb_client != NULL);
    ln = replica_rdb_client->repl_data->ref_repl_buf_node;
    o = ln ? listNodeValue(ln) : NULL;
    if (o != NULL) {
        serverAssert(o->refcount > 0);
        o->refcount--;
    }
    replica_rdb_client->repl_data->ref_repl_buf_node = NULL;
    replica_rdb_client->flag.protected_rdb_channel = 0;
    dualChannelServerLog(LL_DEBUG, "Remove psync waiting replica %s with cid %llu, repl buffer block %s",
                         replicationGetReplicaName(replica_main_client),
                         (long long unsigned int)replica_main_client->repl_data->associated_rdb_client_id,
                         o ? "ref count decreased" : "doesn't exist");
    uint64_t id = htonu64(replica_rdb_client->id);
    raxRemove(server.replicas_waiting_psync, (unsigned char *)&id, sizeof(id), NULL);
}

void resetReplicationBuffer(void) {
    server.repl_buffer_mem = 0;
    server.repl_buffer_blocks = listCreate();
    listSetFreeMethod(server.repl_buffer_blocks, zfree);
}

int canFeedReplicaReplBuffer(client *replica) {
    /* Don't feed replicas that only want the RDB. */
    if (replica->flag.repl_rdbonly) return 0;

    /* Don't feed replicas that are still waiting for BGSAVE to start. */
    if (replica->repl_data->repl_state == REPLICA_STATE_WAIT_BGSAVE_START) return 0;

    /* Don't feed replicas that are syncing via forkless-save-to-socket while the
     * iterator is still scanning the keyspace: replication is inlined into the
     * RDB stream by the iterator, so the shared backlog is not needed yet. */
    if (replica->flag.forkless_managed && isForklessSaveInProgress() &&
        forklessIteratorOwnsIncomingReplication())
        return 0;

    return 1;
}

/* Similar with 'prepareClientToWrite', note that we must call this function
 * before feeding replication stream into global replication buffer, since
 * clientHasPendingReplies in prepareClientToWrite will access the global
 * replication buffer to make judgements. */
int prepareReplicasToWrite(void) {
    listIter li;
    listNode *ln;
    int prepared = 0;

    listRewind(server.replicas, &li);
    while ((ln = listNext(&li))) {
        client *replica = ln->value;
        if (!canFeedReplicaReplBuffer(replica)) continue;
        if (prepareClientToWrite(replica) == C_ERR) continue;
        prepared++;
    }

    return prepared;
}

/* Resolve the end of the replication-buffer range that may be sent to
 * replicas now, as a (node, pos) pair with pos in (0, used], so the last
 * block of a send range is never empty.
 *
 * Without reply blocking this is the buffer tail. With it, this is the last
 * byte whose AOF record is fsynced, so a replica never receives a write the
 * primary could still lose on a crash. Bytes past the limit stay in the
 * shared buffer until the fsync covering them completes.
 *
 * Returns 0 when nothing may be sent: the buffer is empty, or the durable
 * offset lies before the first retained block. */
int getReplicationSendLimit(listNode **last_node, size_t *last_pos) {
    listNode *ln = listLast(server.repl_buffer_blocks);
    if (ln == NULL) return 0;
    replBufBlock *block = listNodeValue(ln);

    if (!isPrimaryReplyBlockingEnabled()) {
        *last_node = ln;
        *last_pos = block->used;
        return 1;
    }

    long long durable = getAofDurableOffset();
    if (durable >= server.primary_repl_offset) {
        /* Everything fed so far is durable. */
        *last_node = ln;
        *last_pos = block->used;
        return 1;
    }

    /* Walk back to the block holding the last durable byte. Only bytes fed
     * since the in-flight fsync started can lie past it, so this is short. */
    while (block->repl_offset > durable) {
        ln = listPrevNode(ln);
        if (ln == NULL) return 0;
        block = listNodeValue(ln);
    }
    *last_node = ln;
    /* The loop leaves block->repl_offset <= durable, so pos is at least 1.
     * Blocks are offset-contiguous and durable < primary_repl_offset, so pos
     * is at most block->used. The assert checks that in debug builds; the
     * clamp keeps a release build from sending past the block if it fails. */
    size_t pos = (size_t)(durable - block->repl_offset + 1);
    debugServerAssert(pos > 0 && pos <= block->used);
    *last_pos = MIN(pos, block->used);
    return 1;
}

/* Return 1 if replica c's cursor is strictly before the send limit, i.e. it
 * has bytes that may be sent now. Compares absolute replication offsets, so a
 * cursor at the start of one block equals a limit at the end of the previous
 * block, and a limit that has fallen behind the cursor (the durable offset
 * restarts after CONFIG SET appendonly yes) reads as nothing to send. Relies
 * on blocks being offset-contiguous, as PSYNC lookup already does. */
int replicaCursorBeforeSendLimit(client *c, listNode *limit_node, size_t limit_pos) {
    replBufBlock *cur = listNodeValue(c->repl_data->ref_repl_buf_node);
    replBufBlock *lim = listNodeValue(limit_node);
    long long cursor_offset = cur->repl_offset + (long long)c->repl_data->ref_block_pos;
    long long limit_offset = lim->repl_offset + (long long)limit_pos;
    return cursor_offset < limit_offset;
}

/* Queue replicas parked at the durable send limit so the next
 * handleClientsWithPendingWrites() sends the bytes that became durable.
 *
 * A parked replica has no pending replies, so postWriteToClient() removed its
 * write handler, and once the limit moves prepareClientToWrite() skips it
 * because a client with pending replies is assumed to be armed already. */
void wakeReplicasForDurableProgress(void) {
    listIter li;
    listNode *ln;

    listRewind(server.replicas, &li);
    while ((ln = listNext(&li))) {
        client *replica = ln->value;
        if (!canFeedReplicaReplBuffer(replica)) continue;
        if (replica->flag.close_asap) continue;
        /* Already armed: the write handler or IO job will pick up the new
         * limit. */
        if (replica->io_write_state != CLIENT_IDLE || connHasWriteHandler(replica->conn)) continue;
        if (clientHasPendingReplies(replica)) putClientInPendingWriteQueue(replica);
    }
}

/* Wrapper for feedReplicationBuffer() that takes string Objects
 * as input. */
void feedReplicationBufferWithObject(robj *o) {
    char llstr[LONG_STR_SIZE];
    void *p;
    size_t len;

    if (objectGetEncoding(o) == OBJ_ENCODING_INT) {
        len = ll2string(llstr, sizeof(llstr), (long)objectGetVal(o));
        p = llstr;
    } else {
        len = sdslen(objectGetVal(o));
        p = objectGetVal(o);
    }
    feedReplicationBuffer(p, len);
}

/* Generally, we only have one replication buffer block to trim when replication
 * backlog size exceeds our setting and no replica reference it. But if replica
 * clients disconnect, we need to free many replication buffer blocks that are
 * referenced. It would cost much time if there are a lots blocks to free, that
 * will freeze server, so we trim replication backlog incrementally. */
void incrementalTrimReplicationBacklog(size_t max_blocks) {
    serverAssert(server.repl_backlog != NULL);

    size_t trimmed_blocks = 0;
    while (server.repl_backlog->histlen > server.repl_backlog_size && trimmed_blocks < max_blocks) {
        /* We never trim backlog to less than one block. */
        if (listLength(server.repl_buffer_blocks) <= 1) break;

        /* Replicas increment the refcount of the first replication buffer block
         * they refer to, in that case, we don't trim the backlog even if
         * backlog_histlen exceeds backlog_size. This implicitly makes backlog
         * bigger than our setting, but makes the primary accept partial resync as
         * much as possible. So that backlog must be the last reference of
         * replication buffer blocks. */
        listNode *first = listFirst(server.repl_buffer_blocks);
        serverAssert(first == server.repl_backlog->ref_repl_buf_node);
        replBufBlock *fo = listNodeValue(first);
        if (fo->refcount != 1) break;

        /* We don't try trim backlog if backlog valid size will be lessen than
         * setting backlog size once we release the first repl buffer block. */
        if (server.repl_backlog->histlen - (long long)fo->size <= server.repl_backlog_size) break;

        /* Decr refcount and release the first block later. */
        fo->refcount--;
        trimmed_blocks++;
        server.repl_backlog->histlen -= fo->size;

        /* Go to use next replication buffer block node. */
        listNode *next = listNextNode(first);
        server.repl_backlog->ref_repl_buf_node = next;
        serverAssert(server.repl_backlog->ref_repl_buf_node != NULL);
        /* Incr reference count to keep the new head node. */
        ((replBufBlock *)listNodeValue(next))->refcount++;

        /* Remove the node in recorded blocks. */
        uint64_t encoded_offset = htonu64(fo->repl_offset);
        raxRemove(server.repl_backlog->blocks_index, (unsigned char *)&encoded_offset, sizeof(uint64_t), NULL);

        /* Delete the first node from global replication buffer. */
        serverAssert(fo->refcount == 0 && fo->used == fo->size);
        server.repl_buffer_mem -= (fo->size + sizeof(listNode) + sizeof(replBufBlock));
        listDelNode(server.repl_buffer_blocks, first);
    }

    /* Set the offset of the first byte we have in the backlog. */
    server.repl_backlog->offset = server.primary_repl_offset - server.repl_backlog->histlen + 1;
}

/* Free replication buffer blocks that are referenced by this client. */
void freeReplicaReferencedReplBuffer(client *replica) {
    /* Remove the client from the psync-wait set keyed on its own id. We do this
     * unconditionally rather than gating on replica->flag.repl_rdb_channel, as the
     * flag can be cleared while an entry is still tracked, and raxRemove() is a
     * no-op when the key is absent. Gating on the flag could leave a freed client
     * pointer in the rax that a later PSYNC would dereference. */
    uint64_t rdb_cid = htonu64(replica->id);
    if (raxRemove(server.replicas_waiting_psync, (unsigned char *)&rdb_cid, sizeof(rdb_cid), NULL)) {
        dualChannelServerLog(LL_DEBUG, "Remove psync waiting replica %s with cid %llu from replicas rax.",
                             replicationGetReplicaName(replica), (long long unsigned int)replica->id);
    }
    if (replica->repl_data->ref_repl_buf_node != NULL) {
        /* Decrease the start buffer node reference count. */
        replBufBlock *o = listNodeValue(replica->repl_data->ref_repl_buf_node);
        serverAssert(o->refcount > 0);
        o->refcount--;
        incrementalTrimReplicationBacklog(REPL_BACKLOG_TRIM_BLOCKS_PER_CALL);
    }
    replica->repl_data->ref_repl_buf_node = NULL;
    replica->repl_data->ref_block_pos = 0;
}

/* Replication: Primary side.
 * Append bytes into the global replication buffer list, replication backlog and
 * all replica clients use replication buffers collectively, this function replace
 * 'addReply*', 'feedReplicationBacklog' for replicas and replication backlog,
 * First we add buffer into global replication buffer block list, and then
 * update replica / replication-backlog referenced node and block position. */
void feedReplicationBuffer(char *s, size_t len) {
    static long long repl_block_id = 0;

    if (server.repl_backlog == NULL) return;

    clusterSlotStatsIncrNetworkBytesOutForReplication(len);

    while (len > 0) {
        size_t start_pos = 0;        /* The position of referenced block to start sending. */
        listNode *start_node = NULL; /* Replica/backlog starts referenced node. */
        int add_new_block = 0;       /* Create new block if current block is total used. */
        listNode *ln = listLast(server.repl_buffer_blocks);
        replBufBlock *tail = ln ? listNodeValue(ln) : NULL;
        int empty_backlog = (tail == NULL);

        /* Append to tail string when possible. */
        if (tail && tail->size > tail->used) {
            start_node = listLast(server.repl_buffer_blocks);
            start_pos = tail->used;
            /* Copy the part we can fit into the tail, and leave the rest for a
             * new node */
            size_t avail = tail->size - tail->used;
            size_t copy = (avail >= len) ? len : avail;
            memcpy(tail->buf + tail->used, s, copy);
            tail->used += copy;
            s += copy;
            len -= copy;
            server.primary_repl_offset += copy;
            server.repl_backlog->histlen += copy;
        }
        if (len) {
            /* Create a new node, make sure it is allocated to at
             * least PROTO_REPLY_CHUNK_BYTES */
            size_t usable_size;
            /* Avoid creating nodes smaller than PROTO_REPLY_CHUNK_BYTES, so that we can append more data into them,
             * and also avoid creating nodes bigger than repl_backlog_size / 16, so that we won't have huge nodes that
             * can't trim when we only still need to hold a small portion from them. */
            size_t limit = max((size_t)server.repl_backlog_size / 16, (size_t)PROTO_REPLY_CHUNK_BYTES);
            size_t size = min(max(len, (size_t)PROTO_REPLY_CHUNK_BYTES), limit);
            tail = zmalloc_usable(size + sizeof(replBufBlock), &usable_size);
            /* Take over the allocation's internal fragmentation */
            tail->size = usable_size - sizeof(replBufBlock);
            size_t copy = (tail->size >= len) ? len : tail->size;
            tail->used = copy;
            tail->refcount = 0;
            tail->repl_offset = server.primary_repl_offset + 1;
            tail->id = repl_block_id++;
            memcpy(tail->buf, s, copy);
            listAddNodeTail(server.repl_buffer_blocks, tail);
            /* We also count the list node memory into replication buffer memory. */
            server.repl_buffer_mem += (usable_size + sizeof(listNode));
            add_new_block = 1;
            if (start_node == NULL) {
                start_node = listLast(server.repl_buffer_blocks);
                start_pos = 0;
            }
            s += copy;
            len -= copy;
            server.primary_repl_offset += copy;
            server.repl_backlog->histlen += copy;
        }
        if (empty_backlog && raxSize(server.replicas_waiting_psync) > 0) {
            /* Increase refcount for pending replicas. */
            backfillRdbReplicasToPsyncWait();
        }

        /* For output buffer of replicas. */
        listIter li;
        listRewind(server.replicas, &li);
        while ((ln = listNext(&li))) {
            client *replica = ln->value;
            if (!canFeedReplicaReplBuffer(replica) && !(replica->flag.protected_rdb_channel)) continue;
            /* Update shared replication buffer start position. */
            if (replica->repl_data->ref_repl_buf_node == NULL) {
                replica->repl_data->ref_repl_buf_node = start_node;
                replica->repl_data->ref_block_pos = start_pos;
                /* Only increase the start block reference count. */
                ((replBufBlock *)listNodeValue(start_node))->refcount++;
            }

            /* Check output buffer limit only when add new block. */
            if (add_new_block) closeClientOnOutputBufferLimitReached(replica, 1);
        }

        /* For replication backlog */
        if (server.repl_backlog->ref_repl_buf_node == NULL) {
            server.repl_backlog->ref_repl_buf_node = start_node;
            /* Only increase the start block reference count. */
            ((replBufBlock *)listNodeValue(start_node))->refcount++;

            /* Replication buffer must be empty before adding replication stream
             * into replication backlog. */
            serverAssert(add_new_block == 1 && start_pos == 0);
        }
        if (add_new_block) {
            createReplicationBacklogIndex(listLast(server.repl_buffer_blocks));
            /* It is important to trim after adding replication data to keep the backlog size close to
             * repl_backlog_size in the common case. We wait until we add a new block to avoid repeated
             * unnecessary trimming attempts when small amounts of data are added. See comments in
             * freeMemoryGetNotCountedMemory() for details on replication backlog memory tracking. */
            incrementalTrimReplicationBacklog(REPL_BACKLOG_TRIM_BLOCKS_PER_CALL);
        }
    }
}

/* Bulk values larger than this threshold bypass the staging buffer in
 * replicationFeedReplicas() and are handed to feedReplicationBuffer() directly.
 * Below it, the extra memcpy through the staging buffer is cheaper than the
 * fixed per-call cost of feedReplicationBuffer (replica-list walk, slot stats
 * accounting, backlog tail lookup, output-buffer-limit checks). */
#define REPL_BULK_INLINE_THRESHOLD 256

/* Append the RESP bulk-length prefix `$<len>\r\n` for a payload of `len` bytes.
 * Uses ll2string explicitly so 64-bit lengths are encoded correctly regardless
 * of sdscatfmt's specifier choice. */
static sds catReplicationBulkLen(sds frame, size_t len) {
    char aux[LONG_STR_SIZE + 3];
    aux[0] = '$';
    int n = ll2string(aux + 1, sizeof(aux) - 1, (long long)len);
    aux[n + 1] = '\r';
    aux[n + 2] = '\n';
    return sdscatlen(frame, aux, n + 3);
}

/* Send a SELECT command to every replica, unless they already have this db
 * selected. */
static void replicationFeedSelectDb(int dictid) {
    if (server.replicas_eldb == dictid) return;

    robj *selectcmd = generateSelectCommand(dictid);
    feedReplicationBufferWithObject(selectcmd);

    /* Although the SELECT command is not associated with any slot,
     * its per-slot network-bytes-out accumulation is made by the above function call.
     * To cancel-out this accumulation, below adjustment is made. */
    clusterSlotStatsDecrNetworkBytesOutForReplication(sdslen(objectGetVal(selectcmd)));

    decrRefCount(selectcmd);

    server.replicas_eldb = dictid;
}

/* Propagate write commands to replication stream.
 *
 * This function is used if the instance is a primary: we use the commands
 * received by our clients in order to create the replication stream.
 * Instead if the instance is a replica and has sub-replicas attached, we use
 * replicationFeedStreamFromPrimaryStream() */
void replicationFeedReplicas(int dictid, robj **argv, int argc) {
    /* In case we propagate a command that doesn't touch keys (PING, REPLCONF) we
     * pass dbid=-1 that indicate there is no need to replicate `select` command. */
    serverAssert(dictid == -1 || (dictid >= 0 && dictid < server.dbnum));

    /* If the instance is not a top level primary, return ASAP: we'll just proxy
     * the stream of data we receive from our primary instead, in order to
     * propagate *identical* replication stream. In this way this replica can
     * advertise the same replication ID as the primary (since it shares the
     * primary replication history and has the same backlog and offsets). */
    if (server.primary_host != NULL) return;

    /* If there aren't replicas, and there is no backlog buffer to populate,
     * we can return ASAP. */
    if (server.repl_backlog == NULL && listLength(server.replicas) == 0) {
        /* We increment the repl_offset anyway, since we use that for tracking AOF fsyncs
         * even when there's no replication active. This code will not be reached if AOF
         * is also disabled. */
        server.primary_repl_offset += 1;
        return;
    }

    /* We can't have replicas attached and no backlog. */
    serverAssert(!(listLength(server.replicas) != 0 && server.repl_backlog == NULL));

    /* Must install write handler for all replicas first before feeding
     * replication stream. */
    prepareReplicasToWrite();

    /* Send SELECT command to every replica if needed. */
    if (dictid != -1) replicationFeedSelectDb(dictid);

    /* Build the RESP frame for this command in a staging buffer, then push it
     * to feedReplicationBuffer in as few calls as possible. Collapses the
     * fragmented calls to feedReplicationBuffer into one call
     * for typical commands.
     *
     * For bulks larger than REPL_BULK_INLINE_THRESHOLD we flush the staging
     * buffer and feed the bulk bytes directly, avoiding an extra full-buffer
     * memcpy. */
    sds frame = sdsempty();
    /* Add the multi bulk reply length. */
    frame = sdscatfmt(frame, "*%i\r\n", argc);

    for (int j = 0; j < argc; j++) {
        robj *o = argv[j];
        if (o->encoding == OBJ_ENCODING_INT) {
            char aux[LONG_STR_SIZE];
            size_t dlen = ll2string(aux, sizeof(aux), (long)objectGetVal(o));
            frame = catReplicationBulkLen(frame, dlen);
            frame = sdscatlen(frame, aux, dlen);
            frame = sdscatlen(frame, "\r\n", 2);
        } else {
            size_t objlen = stringObjectLen(o);
            frame = catReplicationBulkLen(frame, objlen);
            if (objlen > REPL_BULK_INLINE_THRESHOLD) {
                /* Zero-copy path: flush header bytes accumulated so far,
                 * then feed the bulk payload straight from the object. */
                feedReplicationBuffer(frame, sdslen(frame));
                sdsclear(frame);
                feedReplicationBuffer(objectGetVal(o), objlen);
                frame = sdscatlen(frame, "\r\n", 2);
            } else {
                frame = sdscatlen(frame, objectGetVal(o), objlen);
                frame = sdscatlen(frame, "\r\n", 2);
            }
        }
    }
    feedReplicationBuffer(frame, sdslen(frame));
    sdsfree(frame);
}

/* This is a debugging function that gets called when we detect something
 * wrong with the replication protocol: the goal is to peek into the
 * replication backlog and show a few final bytes to make simpler to
 * guess what kind of bug it could be. */
void showLatestBacklog(void) {
    if (server.repl_backlog == NULL) return;
    if (listLength(server.repl_buffer_blocks) == 0) return;
    if (server.hide_user_data_from_log) {
        serverLog(LL_NOTICE,
                  "hide-user-data-from-log is on, skip logging backlog content to avoid spilling user data.");
        return;
    }

    size_t dumplen = 256;
    if (server.repl_backlog->histlen < (long long)dumplen) dumplen = server.repl_backlog->histlen;

    sds dump = sdsempty();
    listNode *node = listLast(server.repl_buffer_blocks);
    while (dumplen) {
        if (node == NULL) break;
        replBufBlock *o = listNodeValue(node);
        size_t thislen = o->used >= dumplen ? dumplen : o->used;
        sds head = sdscatrepr(sdsempty(), o->buf + o->used - thislen, thislen);
        sds tmp = sdscatsds(head, dump);
        sdsfree(dump);
        dump = tmp;
        dumplen -= thislen;
        node = listPrevNode(node);
    }

    /* Finally log such bytes: this is vital debugging info to
     * understand what happened. */
    serverLog(LL_NOTICE, "Latest backlog is: '%s'", dump);
    sdsfree(dump);
}

/* This function is used in order to proxy what we receive from our primary
 * to our sub-replicas. */
#include <ctype.h>
void replicationFeedStreamFromPrimaryStream(char *buf, size_t buflen) {
    /* Debugging: this is handy to see the stream sent from primary
     * to replicas. Disabled with if(0). */
    if (0) {
        if (!server.hide_user_data_from_log) {
            printf("%zu:", buflen);
            for (size_t j = 0; j < buflen; j++) {
                printf("%c", isprint(buf[j]) ? buf[j] : '.');
            }
            printf("\n");
        }
    }

    /* There must be replication backlog if having attached replicas. */
    if (listLength(server.replicas)) serverAssert(server.repl_backlog != NULL);
    if (server.repl_backlog) {
        /* Must install write handler for all replicas first before feeding
         * replication stream. */
        prepareReplicasToWrite();
        feedReplicationBuffer(buf, buflen);
    }
}

/* Proxy what a slot import client applied to our replicas. The proxied
 * stream assumes the replicas are in 'start_dbid' (the db the import client
 * was in before applying it), and leaves them in 'end_dbid'. As a primary we
 * also feed our replicas with our own commands (e.g. our clients' writes and
 * our evictions), so make sure the replicas are in the db the proxied stream
 * expects, and keep track of the db it leaves them in. */
void replicationFeedStreamFromSlotImport(int start_dbid, int end_dbid, char *buf, size_t buflen) {
    /* Only primaries import slots: when we are demoted, the import client is
     * unlinked from its job (see clusterUpdateSlotImportsOnOwnershipChange()). */
    serverAssert(server.primary_host == NULL);

    /* There must be replication backlog if having attached replicas. */
    if (listLength(server.replicas)) serverAssert(server.repl_backlog != NULL);
    if (server.repl_backlog) {
        /* Must install write handler for all replicas first before feeding
         * replication stream. */
        prepareReplicasToWrite();
        replicationFeedSelectDb(start_dbid);
        feedReplicationBuffer(buf, buflen);
        server.replicas_eldb = end_dbid;
    } else if (server.aof_state != AOF_OFF) {
        /* As in replicationFeedReplicas(): without a backlog the offset still
         * advances, since AOF fsyncs (and reply blocking) are tracked by it. */
        server.primary_repl_offset += 1;
    }
}

void replicationFeedMonitors(client *c, list *monitors, int dictid, robj **argv, int argc) {
    /* Fast path to return if the monitors list is empty or the server is in loading. */
    if (monitors == NULL || listLength(monitors) == 0 || server.loading) return;
    listNode *ln;
    listIter li;
    int j;
    sds cmdrepr = sdsnew("+");
    robj *cmdobj;
    struct timeval tv;

    gettimeofday(&tv, NULL);
    cmdrepr = sdscatprintf(cmdrepr, "%ld.%06ld ", (long)tv.tv_sec, (long)tv.tv_usec);
    if (c->flag.script) {
        cmdrepr = sdscatprintf(cmdrepr, "[%d lua] ", dictid);
    } else if (c->flag.unix_socket) {
        cmdrepr = sdscatprintf(cmdrepr, "[%d unix:%s] ", dictid, server.unixsocket);
    } else {
        cmdrepr = sdscatprintf(cmdrepr, "[%d %s] ", dictid, getClientPeerId(c));
    }

    for (j = 0; j < argc; j++) {
        if (clientCommandArgShouldBeRedacted(c, j)) {
            cmdrepr = sdscatrepr(cmdrepr, (char *)objectGetVal(shared.redacted), sdslen(objectGetVal(shared.redacted)));
        } else if (argv[j]->encoding == OBJ_ENCODING_INT) {
            cmdrepr = sdscatprintf(cmdrepr, "\"%ld\"", (long)objectGetVal(argv[j]));
        } else {
            cmdrepr = sdscatrepr(cmdrepr, (char *)objectGetVal(argv[j]), sdslen(objectGetVal(argv[j])));
        }
        if (j != argc - 1) cmdrepr = sdscatlen(cmdrepr, " ", 1);
    }
    cmdrepr = sdscatlen(cmdrepr, "\r\n", 2);
    cmdobj = createObject(OBJ_STRING, cmdrepr);

    listRewind(monitors, &li);
    while ((ln = listNext(&li))) {
        client *monitor = ln->value;
        addReply(monitor, cmdobj);
        updateClientMemUsageAndBucket(monitor);
    }
    decrRefCount(cmdobj);
}

/* Feed the replica 'c' with the replication backlog starting from the
 * specified 'offset' up to the end of the backlog. */
long long addReplyReplicationBacklog(client *c, long long offset) {
    long long skip;

    serverLog(LL_DEBUG, "[PSYNC] Replica request offset: %lld", offset);

    if (server.repl_backlog->histlen == 0) {
        serverLog(LL_DEBUG, "[PSYNC] Backlog history len is zero");
        return 0;
    }

    serverLog(LL_DEBUG, "[PSYNC] Backlog size: %lld", server.repl_backlog_size);
    serverLog(LL_DEBUG, "[PSYNC] First byte: %lld", server.repl_backlog->offset);
    serverLog(LL_DEBUG, "[PSYNC] History len: %lld", server.repl_backlog->histlen);

    /* Compute the amount of bytes we need to discard. */
    skip = offset - server.repl_backlog->offset;
    serverLog(LL_DEBUG, "[PSYNC] Skipping: %lld", skip);

    /* Iterate recorded blocks, quickly search the approximate node. */
    listNode *node = NULL;
    if (raxSize(server.repl_backlog->blocks_index) > 0) {
        uint64_t encoded_offset = htonu64(offset);
        raxIterator ri;
        raxStart(&ri, server.repl_backlog->blocks_index);
        raxSeek(&ri, ">", (unsigned char *)&encoded_offset, sizeof(uint64_t));
        if (raxEOF(&ri)) {
            /* No found, so search from the last recorded node. */
            raxSeek(&ri, "$", NULL, 0);
            raxPrev(&ri);
            node = (listNode *)ri.data;
        } else {
            raxPrev(&ri); /* Skip the sought node. */
            /* We should search from the prev node since the offset of current
             * sought node exceeds searching offset. */
            if (raxPrev(&ri))
                node = (listNode *)ri.data;
            else
                node = server.repl_backlog->ref_repl_buf_node;
        }
        raxStop(&ri);
    } else {
        /* No recorded blocks, just from the start node to search. */
        node = server.repl_backlog->ref_repl_buf_node;
    }

    /* Search the exact node. */
    while (node != NULL) {
        replBufBlock *o = listNodeValue(node);
        if (o->repl_offset + (long long)o->used >= offset) break;
        node = listNextNode(node);
    }
    serverAssert(node != NULL);

    /* Install a writer handler first.*/
    prepareClientToWrite(c);
    /* Setting output buffer of the replica. */
    replBufBlock *o = listNodeValue(node);
    o->refcount++;
    c->repl_data->ref_repl_buf_node = node;
    c->repl_data->ref_block_pos = offset - o->repl_offset;

    return server.repl_backlog->histlen - skip;
}

/* Return the offset to provide as reply to the PSYNC command received
 * from the replica. The returned value is only valid immediately after
 * the BGSAVE process started and before executing any other command
 * from clients. */
long long getPsyncInitialOffset(void) {
    return server.primary_repl_offset;
}

/* Send a FULLRESYNC reply in the specific case of a full resynchronization,
 * as a side effect set up the replica for a full sync in different ways:
 *
 * 1) Remember, into the replica client structure, the replication offset
 *    we sent here, so that if new replicas will later attach to the same
 *    background RDB saving process (by duplicating this client output
 *    buffer), we can get the right offset from this replica.
 * 2) Set the replication state of the replica to WAIT_BGSAVE_END so that
 *    we start accumulating differences from this point.
 * 3) Force the replication stream to re-emit a SELECT statement so
 *    the new replica incremental differences will start selecting the
 *    right database number.
 *
 * Normally this function should be called immediately after a successful
 * BGSAVE for replication was started, or when there is one already in
 * progress that we attached our replica to. */
int replicationSetupReplicaForFullResync(client *replica, long long offset) {
    char buf[128];
    int buflen;

    replica->repl_data->psync_initial_offset = offset;
    replica->repl_data->repl_state = REPLICA_STATE_WAIT_BGSAVE_END;
    /* We are going to accumulate the incremental changes for this
     * replica as well. Set replicas_eldb to -1 in order to force to re-emit
     * a SELECT statement in the replication stream. */
    server.replicas_eldb = -1;

    /* Don't send this reply to replicas that approached us with
     * the old SYNC command. */
    if (!(replica->flag.pre_psync)) {
        buflen = snprintf(buf, sizeof(buf), "+FULLRESYNC %s %lld\r\n", server.replid, offset);
        if (connWrite(replica->conn, buf, buflen) != buflen) {
            freeClientAsync(replica);
            return C_ERR;
        }
    }
    return C_OK;
}

/* This function handles the PSYNC command from the point of view of a
 * primary receiving a request for partial resynchronization.
 *
 * On success return C_OK; otherwise, C_ERR is returned and we proceed
 * with the usual full resync. */
int primaryTryPartialResynchronization(client *c, long long psync_offset) {
    long long psync_len;
    char *primary_replid = objectGetVal(c->argv[1]);
    char buf[128];
    int buflen;

    /* Is the replication ID of this primary the same advertised by the wannabe
     * replica via PSYNC? If the replication ID changed this primary has a
     * different replication history, and there is no way to continue.
     *
     * Note that there are two potentially valid replication IDs: the ID1
     * and the ID2. The ID2 however is only valid up to a specific offset. */
    if (strcasecmp(primary_replid, server.replid) &&
        (strcasecmp(primary_replid, server.replid2) || psync_offset > server.second_replid_offset)) {
        /* Replid "?" is used by replicas that want to force a full resync. */
        if (primary_replid[0] != '?') {
            if (strcasecmp(primary_replid, server.replid) && strcasecmp(primary_replid, server.replid2)) {
                serverLog(LL_NOTICE,
                          "Partial resynchronization not accepted: "
                          "Replication ID mismatch (Replica asked for '%s', my "
                          "replication IDs are '%s' and '%s')",
                          primary_replid, server.replid, server.replid2);
            } else {
                serverLog(LL_NOTICE,
                          "Partial resynchronization not accepted: "
                          "Requested offset for second ID was %lld, but I can reply "
                          "up to %lld",
                          psync_offset, server.second_replid_offset);
            }
        } else {
            serverLog(LL_NOTICE, "Full resync requested by replica %s", replicationGetReplicaName(c));
        }
        goto need_full_resync;
    }

    /* We still have the data our replica is asking for? */
    if (!server.repl_backlog || psync_offset < server.repl_backlog->offset ||
        psync_offset > (server.repl_backlog->offset + server.repl_backlog->histlen)) {
        if (!server.repl_backlog) {
            serverLog(LL_NOTICE,
                      "Unable to partial resync with replica %s for lack of backlog (Replica request was: %s:%lld).",
                      replicationGetReplicaName(c), primary_replid, psync_offset);
        } else {
            serverLog(LL_NOTICE,
                      "Unable to partial resync with replica %s for lack of backlog (Replica request was %s:%lld, "
                      "and I can only reply with the range [%lld, %lld]).",
                      replicationGetReplicaName(c), primary_replid, psync_offset, server.repl_backlog->offset,
                      server.repl_backlog->offset + server.repl_backlog->histlen);
        }
        if (psync_offset > server.primary_repl_offset) {
            serverLog(LL_WARNING,
                      "Warning: replica %s tried to PSYNC with an offset (%lld) that is greater than "
                      "the primary replication offset (%lld)",
                      replicationGetReplicaName(c), psync_offset, server.primary_repl_offset);
        }
        goto need_full_resync;
    }

    /* There are two scenarios that lead to this point. One is that we are able
     * to perform a partial resync with the replica. The second is that the replica
     * is using dual-channel-replication, while loading the snapshot in the background.
     * in both cases:
     * 1) Make sure no IO operations are being performed before changing the client state.
     * 2) Set client state to make it a replica.
     * 3) Inform the client we can continue with +CONTINUE
     * 4) Send the backlog data (from the offset to the end) to the replica. */
    waitForClientIO(c);
    c->flag.replica_or_monitor = 1;
    if (c->repl_data->associated_rdb_client_id && lookupRdbClientByID(c->repl_data->associated_rdb_client_id)) {
        c->repl_data->repl_state = REPLICA_STATE_BG_RDB_LOAD;
        removeReplicaFromPsyncWait(c);
    } else {
        c->repl_data->repl_state = REPLICA_STATE_ONLINE;
    }
    c->repl_data->repl_ack_time = server.unixtime;
    c->repl_data->repl_start_cmd_stream_on_ack = 0;
    listAddNodeTail(server.replicas, c);
    /* We can't use the connection buffers since they are used to accumulate
     * new commands at this stage. But we are sure the socket send buffer is
     * empty so this write will never fail actually. */
    if (c->repl_data->replica_capa & REPLICA_CAPA_PSYNC2) {
        buflen = snprintf(buf, sizeof(buf), "+CONTINUE %s\r\n", server.replid);
    } else {
        buflen = snprintf(buf, sizeof(buf), "+CONTINUE\r\n");
    }
    if (connWrite(c->conn, buf, buflen) != buflen) {
        freeClientAsync(c);
        return C_OK;
    }

    /* Initialize compression after +CONTINUE (plaintext) and before
     * addReplyReplicationBacklog so backlog data goes through the compressed
     * path. The command stream starts here; a dual-channel replica reaches
     * put-online later in REPLICA_STATE_BG_RDB_LOAD, which tells put-online
     * this decision is live and must not be re-made mid-stream. */
    if (replicaEnableCompressionIfNegotiated(c) != C_OK) {
        freeClientAsync(c);
        return C_OK;
    }

    psync_len = addReplyReplicationBacklog(c, psync_offset);
    serverLog(
        LL_NOTICE,
        "Partial resynchronization request from %s accepted. Sending %lld bytes of backlog starting from offset %lld.",
        replicationGetReplicaName(c), psync_len, psync_offset);
    /* Note that we don't need to set the selected DB at server.replicas_eldb
     * to -1 to force the primary to emit SELECT, since the replica already
     * has this state from the previous connection with the primary. */

    refreshGoodReplicasCount();

    /* Fire the replica change modules event. */
    moduleFireServerEvent(VALKEYMODULE_EVENT_REPLICA_CHANGE, VALKEYMODULE_SUBEVENT_REPLICA_CHANGE_ONLINE, NULL);

    return C_OK; /* The caller can return, no full resync needed. */

need_full_resync:
    /* We need a full resync for some reason... Note that we can't
     * reply to PSYNC right now if a full SYNC is needed. The reply
     * must include the primary offset at the time the RDB file we transfer
     * is generated, so we need to delay the reply to that moment. */
    return C_ERR;
}

/* The whole-stream codec a replica receives for a full sync. An EOF-capable
 * replica can be served diskless, so it gets its negotiated wire codec (the
 * strongest that repl-compression permits and it can decode); a replica without
 * EOF can only receive a disk-based sync, so it gets the on-disk rdbcompression
 * codec if it can decode it (a non-EOF replica that cannot is rejected earlier in
 * syncCommand). Cohort grouping, the disk-round attach filter, the in-flight join
 * gate, the diskless-round filter (rdb.c), and the disk-vs-diskless decision all
 * use this, so every path agrees on the codec a given replica actually gets. */
compressionAlgo replSelectFullSyncCompression(int replica_capa) {
    if (replica_capa & REPLICA_CAPA_EOF) return replicaNegotiatedCompressionAlgorithm(replica_capa);
    compressionAlgo disk_algo = rdbStreamCompressionAlgorithm();
    return replicaAcceptsCompressionAlgorithm(replica_capa, disk_algo) ? disk_algo : ALGO_NONE;
}

/* Whether a full sync to this replica can be a forkless sync. Assumes a socket
 * target, as dual channel is only negotiated with diskless sync. */
static bool replicaCanUseForklessSync(client *c) {
    int capa = c->repl_data->replica_capa;
    return server.forkless_policy == FORKLESS_POLICY_PREFER_FORKLESS &&
           forklessSaveFallbackReason() == FORKLESS_FALLBACK_NONE &&
           forklessSyncFallbackReason(1, c->repl_data->replica_req, capa, replSelectFullSyncCompression(capa)) ==
               FORKLESS_FALLBACK_NONE;
}

/* The cohort a replica waiting for a full sync belongs to. */
static replCohortKey replicaCohortKey(client *replica) {
    replCohortKey cohort_key;
    cohort_key.req = replica->repl_data->replica_req;
    cohort_key.rdbver = replicaRdbVersion(replica);
    cohort_key.compr = replSelectFullSyncCompression(replica->repl_data->replica_capa);
    return cohort_key;
}

/* Whether a replica waiting for a full sync belongs to the given cohort, i.e.
 * whether it can share that sync. Replicas that don't match are served by a
 * separate one. */
bool isReplicaInCohort(client *replica, const replCohortKey *cohort_key) {
    replCohortKey replica_key = replicaCohortKey(replica);
    return replica_key.req == cohort_key->req && replica_key.rdbver == cohort_key->rdbver &&
           replica_key.compr == cohort_key->compr;
}

/* Set up every WAIT_BGSAVE_START replica of this cohort for full resync at the
 * given initial offset */
static void setupCohortReplicasForFullResync(const replCohortKey *cohort_key, long long offset) {
    listIter li;
    listNode *ln;
    listRewind(server.replicas, &li);
    while ((ln = listNext(&li))) {
        client *replica = ln->value;
        if (replica->repl_data->repl_state != REPLICA_STATE_WAIT_BGSAVE_START) continue;
        if (!isReplicaInCohort(replica, cohort_key)) continue;
        replicationSetupReplicaForFullResync(replica, offset);
    }
}

/* Start a BGSAVE for replication goals, which is, selecting the disk or
 * socket target depending on the configuration.
 *
 * The mincapa argument is the bitwise AND among all the replicas capabilities
 * of the replicas waiting for this BGSAVE, so represents the replica capabilities
 * all the replicas support. Can be tested via REPLICA_CAPA_* macros.
 *
 * The cohort_key argument describes the cohort of waiting replicas this BGSAVE
 * serves, including the RDB version to use.
 *
 * Side effect, other than starting a BGSAVE: the replicas in WAIT_START state
 * are handled, by preparing them for a full sync if the BGSAVE was successfully
 * started, or sending them an error and dropping them from the list of replicas.
 *
 * Returns C_OK on success or C_ERR otherwise. */
int startBgsaveForReplication(int mincapa, const replCohortKey *cohort_key) {
    int socket_target = 0;
    const char *fail_msg = NULL;
    int req = cohort_key->req;
    int rdbver = cohort_key->rdbver;
    compressionAlgo sync_compression_algo = cohort_key->compr;
    listIter li;
    listNode *ln;

    /* A disk-based sync sends dump.rdb verbatim, so a cohort that needs anything else
     * falls back to diskless, which keeps the file on disk reusable for the cohorts
     * that can be served from it. */
    if ((req & REPLICA_REQ_RDB_MASK) || rdbver != RDB_VERSION ||
        sync_compression_algo != rdbStreamCompressionAlgorithm()) {
        if (!(mincapa & REPLICA_CAPA_EOF)) {
            fail_msg = "Replica without EOF capability can't be served a diskless full sync";
            goto error;
        }
        socket_target = 1;
    } else {
        socket_target = (mincapa & REPLICA_CAPA_EOF) && server.repl_diskless_sync;
    }

    /* Only do rdbSave* when rsiptr is not NULL;
     * otherwise, replica will miss repl-stream-db. */
    rdbSaveInfo rsi, *rsiptr;
    rsiptr = rdbPopulateSaveInfo(&rsi);
    if (!rsiptr) {
        fail_msg = "Replication information not available, can't generate the RDB file right now. Try later.";
        goto error;
    }

    int chosen_save_type = resolveBgsaveType();

    /* For any cohort forkless cannot serve, fall back to fork. */
    if (chosen_save_type == RDB_BGSAVE_TYPE_FORKLESS) {
        const char *reason = NULL;
        switch (forklessSyncFallbackReason(socket_target, req, mincapa, sync_compression_algo)) {
        case FORKLESS_FALLBACK_EXCLUDE_DATA:
            server.stat_forkless_fallbacks_exclude_data++;
            reason = "cohort requested an RDB without keyspace data";
            break;
        case FORKLESS_FALLBACK_MISSING_INBAND_REPL:
            server.stat_forkless_fallbacks_missing_inband_repl++;
            reason = "replica does not support inline replication";
            break;
        case FORKLESS_FALLBACK_COMPRESSION:
            server.stat_forkless_fallbacks_compression++;
            reason = "cohort needs stream compression";
            break;
        default: break;
        }
        if (reason != NULL) {
            serverLog(LL_NOTICE, "Falling back to fork-based save for SYNC: %s", reason);
            chosen_save_type = RDB_BGSAVE_TYPE_FORK;
        }
    }

    serverLog(LL_NOTICE, "Starting BGSAVE for SYNC with target: %s using: %s, compression: %s, method: %s",
              (socket_target) ? "replicas sockets" : "disk",
              (req & REPLICA_REQ_RDB_CHANNEL) ? "dual-channel" : "normal sync",
              compressionAlgoName(sync_compression_algo),
              (chosen_save_type == RDB_BGSAVE_TYPE_FORKLESS) ? "forkless" : "fork");

    /* Set up this cohort's replicas for full resync before the save, in one place
     * for every path. A forkless socket save starts at offset -1: the real
     * starting offset is carried in the RDB repl-offset aux field and adopted by
     * the replica after it loads the RDB. On failure the error label unwinds the
     * setup. */
    long long offset =
        (chosen_save_type == RDB_BGSAVE_TYPE_FORKLESS && socket_target) ? -1 : getPsyncInitialOffset();
    setupCohortReplicasForFullResync(cohort_key, offset);

    /* The RDB snapshot bypasses the durable send limit that caps the
     * replication stream. Drain any offloaded AOF flush first so everything
     * in the snapshot is fsynced before it can reach a replica. A forkless
     * socket sync also carries writes made during the sync; it holds back
     * the RDB EOF marker until those are durable (see forkless.c). */
    if (isPrimaryReplyBlockingEnabled()) {
        flushAppendOnlyFile(1);
        debugServerAssert(atomic_load_explicit(&server.fsynced_reploff_pending, memory_order_relaxed) ==
                          server.primary_repl_offset);
    }

    if (chosen_save_type == RDB_BGSAVE_TYPE_FORKLESS) {
        if (socket_target) {
            if (forklessSaveToSockets(req, rdbver) == C_ERR) {
                fail_msg = "Can't start the forkless process for a diskless full sync";
                goto error;
            }
        } else {
            if (forklessSaveToDisk(server.rdb_filename) == C_ERR) {
                fail_msg = "Can't start the forkless process for a disk-based full sync";
                goto error;
            }
        }
    } else if (socket_target) {
        if (rdbSaveToReplicasSockets(req, rdbver, sync_compression_algo, rsiptr) == C_ERR) {
            fail_msg = "Can't start the child process for a diskless full sync";
            goto error;
        }
    } else {
        /* The forked child reads this global to pick the sync codec. A disk-based
         * sync is only chosen when the wire codec equals the on-disk one, so
         * dump.rdb is written in, and sent verbatim as, that format. */
        server.rdb_child_sync_algo = sync_compression_algo;
        /* Keep the page cache since it'll get used soon */
        if (rdbSaveBackground(req, server.rdb_filename, rsiptr, RDBFLAGS_REPLICATION | RDBFLAGS_KEEP_CACHE) == C_ERR) {
            fail_msg = "Can't start the child process for a disk-based full sync";
            goto error;
        }
    }
    if (server.debug_pause_after_fork) debugPauseProcess();

    /* The save started successfully; force the next replicated command to
     * re-emit a SELECT so the live stream that follows the RDB (whether mirrored
     * into the save COB or served from the shared backlog) is DB-framed and the
     * replica does not desync. */
    server.replicas_eldb = -1;

    /* Remember that dump.rdb was generated for replication so that we can later
     * delete the file if needed. Note that we don't set the flag if the feature is
     * disabled, otherwise it would never be cleared: the file is not deleted. This
     * way if the user enables it later with CONFIG SET, we are fine. */
    if (!socket_target && server.rdb_del_sync_files) RDBGeneratedByReplication = 1;

    return C_OK;

error:
    /* Remove the replicas of this cohort waiting for a full resynchronization from
     * the list of replicas, inform them with an error about what happened, close the
     * connection ASAP. The other cohorts are served by their own rounds. Setup may
     * have already advanced them to WAIT_BGSAVE_END, so clean up both states. */
    serverAssert(fail_msg != NULL);
    serverLog(LL_WARNING, "BGSAVE for replication failed: %s", fail_msg);
    listRewind(server.replicas, &li);
    while ((ln = listNext(&li))) {
        client *replica = ln->value;

        if (replica->repl_data->repl_state == REPLICA_STATE_WAIT_BGSAVE_START ||
            replica->repl_data->repl_state == REPLICA_STATE_WAIT_BGSAVE_END) {
            if (!isReplicaInCohort(replica, cohort_key)) continue;
            replica->repl_data->repl_state = REPL_STATE_NONE;
            replica->flag.replica_or_monitor = 0;
            listDelNode(server.replicas, ln);
            addReplyError(replica, fail_msg);
            replica->flag.close_after_reply = 1;
        }
    }
    return C_ERR;
}

/* Disconnect the replicas that are in a sync-from-replica from this node. */
static void replicationDisconnectSyncFromReplicaClients(void) {
    if (!server.clients) return;
    listIter li;
    listNode *ln;
    listRewind(server.clients, &li);
    while ((ln = listNext(&li))) {
        client *c = listNodeValue(ln);
        if (c->repl_data && c->repl_data->sync_from_replica) freeClientAsync(c);
    }
}

/* Replication offsets do not cover replica-local writes or evictions. Only a
 * full snapshot from the topology primary, or from a replica that passed this
 * check, lets this replica serve a sync-from-replica. Config changes revoke
 * that even if those settings change back.
 *
 * A partial resync does not revoke it. The primary accepts a PSYNC only when
 * this node's history is a prefix of its own, so the dataset still matches,
 * also after a failover and when this node was the primary in between. */
void replicationStopServingSyncFromReplica(void) {
    server.repl_dataset_authoritative = false;
    server.repl_full_sync_authoritative = false;
    replicationDisconnectSyncFromReplicaClients();
}

static bool replicationCanServeSyncFromReplica(void) {
    return server.cluster_enabled && server.cluster->myself->replicaof &&
           server.primary_host && server.repl_state == REPL_STATE_CONNECTED &&
           !server.cluster_syncing_from_replica && server.repl_dataset_authoritative &&
           server.repl_replica_ro && server.repl_replica_ignore_maxmemory;
}

/* SYNC and PSYNC command implementation. */
void syncCommand(client *c) {
    /* ignore SYNC if already replica or in monitor mode */
    if (c->flag.replica_or_monitor) return;

    initClientReplicationData(c);

    /* Wait for any IO pending operation to finish before changing the client state to replica */
    waitForClientIO(c);

    /* Check if this is a failover request to a replica with the same replid and
     * become a primary if so. */
    if (c->argc > 3 && !strcasecmp(objectGetVal(c->argv[0]), "psync") && !strcasecmp(objectGetVal(c->argv[3]), "failover")) {
        serverLog(LL_NOTICE, "Failover request received for replid %s.", (unsigned char *)objectGetVal(c->argv[1]));
        if (!server.primary_host) {
            addReplyError(c, "PSYNC FAILOVER can't be sent to a master.");
            return;
        }

        if (!strcasecmp(objectGetVal(c->argv[1]), server.replid)) {
            if (server.cluster_enabled) {
                clusterPromoteSelfToPrimary();
            } else {
                replicationUnsetPrimary();
            }
            sds client = catClientInfoShortString(sdsempty(), c, server.hide_user_data_from_log);
            serverLog(LL_NOTICE, "PRIMARY MODE enabled (failover request from '%s')", client);
            sdsfree(client);
        } else {
            addReplyError(c, "PSYNC FAILOVER replid must match my replid.");
            return;
        }
    }

    /* Don't let replicas sync with us while we're failing over */
    if (server.failover_state != NO_FAILOVER) {
        addReplyError(c, "-NOMASTERLINK Can't SYNC while failing over");
        return;
    }

    if (c->repl_data->sync_from_replica && !replicationCanServeSyncFromReplica()) {
        addReplyError(c, "Replica snapshot is not consistent with the cluster primary");
        return;
    }

    /* Refuse SYNC requests if we are a replica but the link with our primary
     * is not ok... */
    if (server.primary_host && server.repl_state != REPL_STATE_CONNECTED) {
        addReplyError(c, "-NOMASTERLINK Can't SYNC while not connected with my master");
        return;
    }

    /* SYNC can't be issued when the server has pending data to send to
     * the client about already issued commands. We need a fresh reply
     * buffer registering the differences between the BGSAVE and the current
     * dataset, so that we can copy to other replicas if needed. A reply held
     * by reply blocking counts too: a replica must have empty buffers. */
    if (clientHasUnsentOutput(c)) {
        addReplyError(c, "SYNC and PSYNC are invalid with pending output");
        return;
    }

    /* Fail sync if replica doesn't support EOF capability but wants a filtered RDB. This is because we force filtered
     * RDB's to be generated over a socket and not through a file to avoid conflicts with the snapshot files. Forcing
     * use of a socket is handled, if needed, in `startBgsaveForReplication`. */
    if (c->repl_data->replica_req & REPLICA_REQ_RDB_MASK && !(c->repl_data->replica_capa & REPLICA_CAPA_EOF)) {
        addReplyError(c, "Filtered replica requires EOF capability");
        return;
    }

    serverLog(LL_NOTICE, "Replica %s asks for synchronization", replicationGetReplicaName(c));
    /* Upgrade incoming replica connection to high priority so that replication
     * command streaming and ACK heartbeats are not delayed by normal client commands. */
    if (connSetPriority(c->conn, true) == C_ERR) {
        serverLog(LL_WARNING, "Failed to upgrade priority for replica connection %d", c->conn->fd);
    }

    /* Try a partial resynchronization if this is a PSYNC command.
     * If it fails, we continue with usual full resynchronization, however
     * when this happens replicationSetupReplicaForFullResync will replied
     * with:
     *
     * +FULLRESYNC <replid> <offset>
     *
     * So the replica knows the new replid and offset to try a PSYNC later
     * if the connection with the primary is lost. */
    if (!strcasecmp(objectGetVal(c->argv[0]), "psync")) {
        long long psync_offset;
        if (getLongLongFromObjectOrReply(c, c->argv[2], &psync_offset, NULL) != C_OK) {
            serverLog(LL_WARNING, "Replica %s asks for synchronization but with a wrong offset",
                      replicationGetReplicaName(c));
            return;
        }

        if (primaryTryPartialResynchronization(c, psync_offset) == C_OK) {
            server.stat_sync_partial_ok++;
            return; /* No full resync needed, return. */
        } else {
            char *primary_replid = objectGetVal(c->argv[1]);

            /* Increment stats for failed PSYNCs, but only if the
             * replid is not "?", as this is used by replicas to force a full
             * resync on purpose when they are not able to partially
             * resync. */
            if (primary_replid[0] != '?') server.stat_sync_partial_err++;
            if (c->repl_data->replica_capa & REPLICA_CAPA_DUAL_CHANNEL) {
                if (replicaCanUseForklessSync(c)) {
                    dualChannelServerLog(LL_NOTICE,
                                         "Replica %s is capable of dual channel synchronization, but a forkless "
                                         "full sync is preferred.",
                                         replicationGetReplicaName(c));
                } else {
                    dualChannelServerLog(LL_NOTICE,
                                         "Replica %s is capable of dual channel synchronization, and partial sync "
                                         "isn't possible. "
                                         "Full sync will continue with dedicated RDB channel.",
                                         replicationGetReplicaName(c));
                    const char *buf = "+DUALCHANNELSYNC\r\n";
                    if (connWrite(c->conn, buf, strlen(buf)) != (int)strlen(buf)) {
                        freeClientAsync(c);
                    }
                    return;
                }
            }
        }
    } else {
        /* If a replica uses SYNC, we are dealing with an old implementation
         * of the replication protocol (like valkey-cli --replica). Flag the client
         * so that we don't expect to receive REPLCONF ACK feedbacks. */
        c->flag.pre_psync = 1;
    }

    /* Full resynchronization. */

    if (!(c->repl_data->replica_capa & REPLICA_CAPA_EOF) &&
        !replicaAcceptsCompressionAlgorithm(c->repl_data->replica_capa, rdbStreamCompressionAlgorithm())) {
        addReplyError(c, "Replica without EOF capability cannot full sync while rdbcompression uses a whole-stream codec");
        return;
    }

    server.stat_sync_full++;

    /* Set up the replica as one waiting for BGSAVE to start. The following code
     * paths will change the state if we handle the replica differently. */
    c->repl_data->repl_state = REPLICA_STATE_WAIT_BGSAVE_START;
    if (server.repl_disable_tcp_nodelay) anetDisableTcpNoDelay(NULL, c->conn->fd); /* Non critical if it fails. */
    c->repl_data->repldbfd = -1;
    c->flag.replica_or_monitor = 1;
    listAddNodeTail(server.replicas, c);

    /* Create the replication backlog if needed. */
    if (listLength(server.replicas) == 1 && server.repl_backlog == NULL) {
        /* When we create the backlog from scratch, we always use a new
         * replication ID and clear the ID2, since there is no valid
         * past history. */
        changeReplicationId();
        clearReplicationId2();
        createReplicationBacklog();
        serverLog(LL_NOTICE,
                  "Replication backlog created, my new "
                  "replication IDs are '%s' and '%s'",
                  server.replid, server.replid2);
    }

    /* CASE 1: BGSAVE is in progress, with disk target. */
    if (server.rdb_write_target == RDB_WRITE_TARGET_DISK) {
        /* Ok a background save is in progress. Let's check if it is a good
         * one for replication, i.e. if there is another replica that is
         * registering differences since the server forked to save. */
        client *replica;
        listNode *ln;
        listIter li;

        listRewind(server.replicas, &li);
        while ((ln = listNext(&li))) {
            replica = ln->value;
            /* If the client needs a buffer of commands, we can't use
             * a replica without replication buffer. */
            if (replica->repl_data->repl_state == REPLICA_STATE_WAIT_BGSAVE_END &&
                (!(replica->flag.repl_rdbonly) || (c->flag.repl_rdbonly)))
                break;
        }
        /* To attach this replica, we check that it has at least all the
         * capabilities of the replica that triggered the current BGSAVE and its
         * exact requirements. Compression capabilities are handled separately:
         * a replica may join the in-progress disk-based save only when its own
         * negotiated wire codec equals the codec the save is being written in
         * (server.rdb_child_sync_algo), since the file is sent verbatim. The
         * compression capability bits are masked out of the superset check so
         * that check concerns only the non-compression capabilities. */
        int trigger_capa = ln ? (replica->repl_data->replica_capa & ~REPLICA_CAPA_COMPRESSION_MASK) : 0;
        if (ln && ((c->repl_data->replica_capa & trigger_capa) == trigger_capa) &&
            c->repl_data->replica_req == replica->repl_data->replica_req &&
            replSelectFullSyncCompression(c->repl_data->replica_capa) == server.rdb_child_sync_algo) {
            /* Perfect, the server is already registering differences for
             * another replica. Set the right state, and copy the buffer.
             * We don't copy buffer if clients don't want. */
            if (!c->flag.repl_rdbonly) copyReplicaOutputBuffer(c, replica);
            replicationSetupReplicaForFullResync(c, replica->repl_data->psync_initial_offset);
            serverLog(LL_NOTICE, "Waiting for end of BGSAVE for SYNC");
        } else {
            /* No way, we need to wait for the next BGSAVE in order to
             * register differences. */
            serverLog(LL_NOTICE, "Can't attach the replica to the current BGSAVE. Waiting for next BGSAVE for SYNC");
        }

        /* CASE 2: BGSAVE is in progress, with socket target. */
    } else if (server.rdb_write_target == RDB_WRITE_TARGET_SOCKET) {
        /* There is an RDB child process but it is writing directly to
         * children sockets. We need to wait for the next BGSAVE
         * in order to synchronize. */
        serverLog(LL_NOTICE, "Current BGSAVE has socket target. Waiting for next BGSAVE for SYNC");

        /* CASE 3: There is no BGSAVE is in progress. */
    } else {
        if (server.repl_diskless_sync && (c->repl_data->replica_capa & REPLICA_CAPA_EOF) && server.repl_diskless_sync_delay) {
            /* Diskless replication RDB child is created inside
             * replicationCron() since we want to delay its start a
             * few seconds to wait for more replicas to arrive. */
            serverLog(LL_NOTICE, "Delay next BGSAVE for diskless SYNC");
        } else {
            /* We don't have a BGSAVE in progress, let's start one. Diskless
             * or disk-based mode is determined by replica's capacity. */
            if (!hasActiveChildProcess() && !replicationWaitsForAofRewrite()) {
                replCohortKey cohort_key = replicaCohortKey(c);
                startBgsaveForReplication(c->repl_data->replica_capa, &cohort_key);
            } else {
                serverLog(LL_NOTICE, "No BGSAVE in progress, but another BG operation is active. "
                                     "BGSAVE for replication delayed");
            }
        }
    }
    return;
}

/* Check if there is any other replica waiting dumping RDB finished expect me.
 * This function is useful to judge current dumping RDB can be used for full
 * synchronization or not. */
int anyOtherReplicaWaitRdb(client *except_me) {
    listIter li;
    listNode *ln;

    listRewind(server.replicas, &li);
    while ((ln = listNext(&li))) {
        client *replica = ln->value;
        if (replica != except_me && replica->repl_data->repl_state == REPLICA_STATE_WAIT_BGSAVE_END) {
            return 1;
        }
    }
    return 0;
}

void initClientReplicationData(client *c) {
    if (c->repl_data) return;
    c->repl_data = (ClientReplicationData *)zcalloc(sizeof(ClientReplicationData));
}

void freeClientReplicationData(client *c) {
    if (!c->repl_data) return;
    serverAssert(!clientHasPendingIO(c));
    if (c->repl_data->repl_compression) {
        replicaCompressionState *compression = c->repl_data->repl_compression;
        streamCompressorFree(&compression->compressor);
        sdsfree(compression->out_buf);
        zfree(compression);
    }
    freeReplicaReferencedReplBuffer(c);
    /* Primary/replica cleanup Case 1:
     * we lost the connection with a replica. */
    if (c->flag.replica_or_monitor) {
        /* If there is no any other replica waiting dumping RDB finished, the
         * current child process need not continue to dump RDB, then we kill it.
         * So child process won't use more memory, and we also can fork a new
         * child process asap to dump rdb for next full synchronization or bgsave.
         * But we also need to check if users enable 'save' RDB, if enable, we
         * should not remove directly since that means RDB is important for users
         * to keep data safe and we may delay configured 'save' for full sync. */
        if (server.saveparamslen == 0 && c->repl_data->repl_state == REPLICA_STATE_WAIT_BGSAVE_END &&
            server.child_type == CHILD_TYPE_RDB && server.rdb_write_target == RDB_WRITE_TARGET_DISK &&
            anyOtherReplicaWaitRdb(c) == 0) {
            serverLog(LL_NOTICE, "Background saving, persistence disabled, last replica dropped, killing fork child.");
            killRDBChild();
        }
        if (c->repl_data->repl_state == REPLICA_STATE_SEND_BULK) {
            if (c->repl_data->repldbfd != -1) close(c->repl_data->repldbfd);
            if (c->repl_data->replpreamble) sdsfree(c->repl_data->replpreamble);
        }
        list *l = (c->flag.monitor) ? server.monitors : server.replicas;
        listNode *ln = listSearchKey(l, c);
        serverAssert(ln != NULL);
        listDelNode(l, ln);
        /* We need to remember the time when we started to have zero
         * attached replicas, as after some time we'll free the replication
         * backlog. */
        if (getClientType(c) == CLIENT_TYPE_REPLICA && listLength(server.replicas) == 0)
            server.repl_no_replicas_since = server.unixtime;
        refreshGoodReplicasCount();
        /* Fire the replica change modules event. */
        if (c->repl_data->repl_state == REPLICA_STATE_ONLINE)
            moduleFireServerEvent(VALKEYMODULE_EVENT_REPLICA_CHANGE, VALKEYMODULE_SUBEVENT_REPLICA_CHANGE_OFFLINE,
                                  NULL);
    }
    if (c->flag.primary) replicationHandlePrimaryDisconnection();
    sdsfree(c->repl_data->replica_addr);
    sdsfree(c->repl_data->replica_nodeid);
    zfree(c->repl_data);
    c->repl_data = NULL;
}

/* REPLCONF <option> <value> <option> <value> ...
 * This command is used by a replica in order to configure the replication
 * process before starting it with the SYNC command.
 * This command is also used by a primary in order to get the replication
 * offset from a replica.
 *
 * Currently we support these options:
 *
 * - listening-port <port>
 * - ip-address <ip>
 * What is the listening ip and port of the Replica instance, so that
 * the primary can accurately lists replicas and their listening ports in the
 * INFO output.
 *
 * - capa <eof|psync2|dual-channel|skip-rdb-checksum|lz4|zstd|inband-repl>
 * What is the capabilities of this instance.
 * eof: supports EOF-style RDB transfer for diskless replication.
 * psync2: supports PSYNC v2, so understands +CONTINUE <new repl ID>.
 * dual-channel: supports full sync using rdb channel.
 * skip-rdb-checksum: supports skipping RDB checksum calculations during diskless sync using
 *                    a connection that has integrity checks (such as TLS).
 * lz4: accepts LZ4 streaming-compressed replication payloads.
 * zstd: accepts Zstd streaming-compressed replication payloads.
 * inband-repl: supports RDB_OPCODE_UPDATE for inline replication during forkless sync;
 *              replicas configured for swapdb loading or with a module that does not
 *              handle forkless operations do not advertise it.
 *
 * - ack <offset> [fack <aofofs>]
 * Replica informs the primary the amount of replication stream that it
 * processed so far, and optionally the replication offset fsynced to the AOF file.
 * This special pattern doesn't reply to the caller.
 *
 * - getack <dummy>
 * Unlike other subcommands, this is used by primary to get the replication
 * offset from a replica.
 *
 * - rdb-only <0|1>
 * Only wants RDB snapshot without replication buffer.
 *
 * - rdb-filter-only <include-filters>
 * Define "include" filters for the RDB snapshot. Currently we only support
 * a single include filter: "functions". Passing an empty string "" will
 * result in an empty RDB.
 *
 * - version <major.minor.patch>
 * The replica reports its version.
 *
 * - rdb-channel <1|0>
 * Used to identify the client as a replica's rdb connection in a dual channel
 * sync session.
 *
 * - set-rdb-client-id <client-id>
 * Used to identify the current replica main channel with existing rdb-connection
 * with the given id.
 *
 * - set-cluster-node-id <node-id>
 * Used to inform the primary of the node-id of the replica in cluster mode.
 * */
void replconfCommand(client *c) {
    int j;

    if ((c->argc % 2) == 0) {
        /* Number of arguments must be odd to make sure that every
         * option has a corresponding value. */
        addReplyErrorObject(c, shared.syntaxerr);
        return;
    }

    initClientReplicationData(c);

    /* Process every option-value pair. */
    for (j = 1; j < c->argc; j += 2) {
        if (!strcasecmp(objectGetVal(c->argv[j]), "listening-port")) {
            long port;

            if ((getLongFromObjectOrReply(c, c->argv[j + 1], &port, NULL) != C_OK)) return;
            c->repl_data->replica_listening_port = port;
        } else if (!strcasecmp(objectGetVal(c->argv[j]), "ip-address")) {
            sds addr = objectGetVal(c->argv[j + 1]);
            if (sdslen(addr) < NET_HOST_STR_LEN) {
                if (c->repl_data->replica_addr) sdsfree(c->repl_data->replica_addr);
                c->repl_data->replica_addr = sdsdup(addr);
            } else {
                addReplyErrorFormat(c,
                                    "REPLCONF ip-address provided by "
                                    "replica instance is too long: %zd bytes",
                                    sdslen(addr));
                return;
            }
        } else if (!strcasecmp(objectGetVal(c->argv[j]), "capa")) {
            /* Ignore capabilities not understood by this primary. */
            if (!strcasecmp(objectGetVal(c->argv[j + 1]), "eof"))
                c->repl_data->replica_capa |= REPLICA_CAPA_EOF;
            else if (!strcasecmp(objectGetVal(c->argv[j + 1]), "psync2"))
                c->repl_data->replica_capa |= REPLICA_CAPA_PSYNC2;
            else if (!strcasecmp(objectGetVal(c->argv[j + 1]), "dual-channel") && server.dual_channel_replication) {
                /* If dual-channel is disable on this primary, treat this command as unrecognized
                 * replconf option. */
                if (server.repl_diskless_sync) {
                    c->repl_data->replica_capa |= REPLICA_CAPA_DUAL_CHANNEL;
                } else {
                    /* repl-diskless-sync is disabled, unable to use the dual channel replication,
                     * print a log so that user will get to know that they are missing something. */
                    serverLog(LL_NOTICE, "Dual channel capability ignored: repl-diskless-sync disabled");
                }
            } else if (!strcasecmp(objectGetVal(c->argv[j + 1]), REPLICA_CAPA_SKIP_RDB_CHECKSUM_STR))
                c->repl_data->replica_capa |= REPLICA_CAPA_SKIP_RDB_CHECKSUM;
            /* "lz4": the replica accepts LZ4 streaming-compressed replication payloads. */
            else if (!strcasecmp(objectGetVal(c->argv[j + 1]), REPLICA_CAPA_LZ4_STR))
                c->repl_data->replica_capa |= REPLICA_CAPA_LZ4;
            /* "zstd": the replica accepts Zstd streaming-compressed replication payloads. */
            else if (!strcasecmp(objectGetVal(c->argv[j + 1]), REPLICA_CAPA_ZSTD_STR))
                c->repl_data->replica_capa |= REPLICA_CAPA_ZSTD;
            else if (!strcasecmp(objectGetVal(c->argv[j + 1]), REPLICA_CAPA_INBAND_REPL_STR))
                c->repl_data->replica_capa |= REPLICA_CAPA_INBAND_REPL;
        } else if (!strcasecmp(objectGetVal(c->argv[j]), "ack")) {
            /* REPLCONF ACK is used by replica to inform the primary the amount
             * of replication stream that it processed so far. It is an
             * internal only command that normal clients should never use. */
            long long offset;

            if (getClientType(c) != CLIENT_TYPE_REPLICA) return;
            if ((getLongLongFromObject(c->argv[j + 1], &offset) != C_OK)) return;
            if (offset > c->repl_data->repl_ack_off) c->repl_data->repl_ack_off = offset;
            if (c->argc > j + 3 && !strcasecmp(objectGetVal(c->argv[j + 2]), "fack")) {
                if ((getLongLongFromObject(c->argv[j + 3], &offset) != C_OK)) return;
                if (offset > c->repl_data->repl_aof_off) c->repl_data->repl_aof_off = offset;
            }
            c->repl_data->repl_ack_time = server.unixtime;
            /* If this was a diskless replication, we need to really put
             * the replica online when the first ACK is received (which
             * confirms replica is online and ready to get more data). This
             * allows for simpler and less CPU intensive EOF detection
             * when streaming RDB files.
             * There's a chance the ACK got to us before we detected that the
             * bgsave is done (since that depends on cron ticks), so run a
             * quick check first (instead of waiting for the next ACK. */
            if (server.child_type == CHILD_TYPE_RDB && c->repl_data->repl_state == REPLICA_STATE_WAIT_BGSAVE_END)
                checkChildrenDone();
            if (c->repl_data->repl_start_cmd_stream_on_ack && c->repl_data->repl_state == REPLICA_STATE_ONLINE) {
                replicaStartCommandStream(c);
            }
            if (c->repl_data->repl_state == REPLICA_STATE_BG_RDB_LOAD) {
                if (!replicaPutOnline(c)) freeClientAsync(c);
            }
            /* Note: this command does not reply anything! */
            return;
        } else if (!strcasecmp(objectGetVal(c->argv[j]), "getack")) {
            /* REPLCONF GETACK is used in order to request an ACK ASAP
             * to the replica. */
            if (server.primary_host && server.primary) replicationSendAck();
            return;
        } else if (!strcasecmp(objectGetVal(c->argv[j]), "rdb-only")) {
            /* REPLCONF RDB-ONLY is used to identify the client only wants
             * RDB snapshot without replication buffer. */
            long rdb_only = 0;
            if (getRangeLongFromObjectOrReply(c, c->argv[j + 1], 0, 1, &rdb_only, NULL) != C_OK) return;
            if (rdb_only == 1)
                c->flag.repl_rdbonly = 1;
            else
                c->flag.repl_rdbonly = 0;
        } else if (!strcasecmp(objectGetVal(c->argv[j]), "rdb-filter-only")) {
            /* REPLCONFG RDB-FILTER-ONLY is used to define "include" filters
             * for the RDB snapshot. Currently we only support a single
             * include filter: "functions". In the future we may want to add
             * other filters like key patterns, key types, non-volatile, module
             * aux fields, ...
             * We might want to add the complementing "RDB-FILTER-EXCLUDE" to
             * filter out certain data. */
            int filter_count, i;
            sds *filters;
            if (!(filters = sdssplitargs(objectGetVal(c->argv[j + 1]), &filter_count))) {
                addReplyError(c, "Missing rdb-filter-only values");
                return;
            }
            /* By default filter out all parts of the rdb */
            c->repl_data->replica_req |= REPLICA_REQ_RDB_EXCLUDE_DATA;
            c->repl_data->replica_req |= REPLICA_REQ_RDB_EXCLUDE_FUNCTIONS;
            for (i = 0; i < filter_count; i++) {
                if (!strcasecmp(filters[i], "functions"))
                    c->repl_data->replica_req &= ~REPLICA_REQ_RDB_EXCLUDE_FUNCTIONS;
                else {
                    addReplyErrorFormat(c, "Unsupported rdb-filter-only option: %s", (char *)filters[i]);
                    sdsfreesplitres(filters, filter_count);
                    return;
                }
            }
            sdsfreesplitres(filters, filter_count);
        } else if (!strcasecmp(objectGetVal(c->argv[j]), "version")) {
            /* REPLCONF VERSION x.y.z */
            int version = version2num(objectGetVal(c->argv[j + 1]));
            if (version >= 0) {
                c->repl_data->replica_version = version;
            } else {
                addReplyErrorFormat(c, "Unrecognized version format: %s", (char *)objectGetVal(c->argv[j + 1]));
                return;
            }
        } else if (!strcasecmp(objectGetVal(c->argv[j]), "rdb-channel")) {
            long start_with_offset = 0;
            if (getRangeLongFromObjectOrReply(c, c->argv[j + 1], 0, 1, &start_with_offset, NULL) != C_OK) {
                return;
            }
            if (start_with_offset == 1) {
                c->flag.repl_rdb_channel = 1;
                c->repl_data->replica_req |= REPLICA_REQ_RDB_CHANNEL;
            } else {
                c->flag.repl_rdb_channel = 0;
                c->repl_data->replica_req &= ~REPLICA_REQ_RDB_CHANNEL;
            }
        } else if (!strcasecmp(objectGetVal(c->argv[j]), "set-rdb-client-id")) {
            /* REPLCONF identify <client-id> is used to identify the current replica main channel with existing
             * rdb-connection with the given id. */
            long long client_id = 0;
            if (getLongLongFromObjectOrReply(c, c->argv[j + 1], &client_id, NULL) != C_OK) {
                return;
            }
            if (!lookupRdbClientByID(client_id)) {
                addReplyErrorFormat(c, "Unrecognized RDB client id %lld", client_id);
                return;
            }
            c->repl_data->associated_rdb_client_id = (uint64_t)client_id;
        } else if (!strcasecmp(objectGetVal(c->argv[j]), "sync-from-replica")) {
            if (!replicationCanServeSyncFromReplica() ||
                sdslen(objectGetVal(c->argv[j + 1])) != CLUSTER_NAMELEN ||
                memcmp(objectGetVal(c->argv[j + 1]), server.cluster->myself->replicaof->name, CLUSTER_NAMELEN)) {
                addReplyError(c, "Replica snapshot is not consistent with the cluster primary");
                return;
            }
            c->repl_data->sync_from_replica = true;
        } else if (!strcasecmp(objectGetVal(c->argv[j]), "set-cluster-node-id")) {
            /* REPLCONF SET-CLUSTER-NODE-ID <node-id> */
            if (!server.cluster_enabled) {
                addReplyError(c, "This instance has cluster support disabled");
                return;
            }

            clusterNode *n = clusterLookupNode(objectGetVal(c->argv[j + 1]), sdslen(objectGetVal(c->argv[j + 1])));
            if (!n) {
                addReplyErrorFormat(c, "Unknown node %s", (char *)objectGetVal(c->argv[j + 1]));
                return;
            }

            if (c->repl_data->replica_nodeid) sdsfree(c->repl_data->replica_nodeid);
            c->repl_data->replica_nodeid = sdsdup(objectGetVal(c->argv[j + 1]));
        } else {
            addReplyErrorFormat(c, "Unrecognized REPLCONF option: %s", (char *)objectGetVal(c->argv[j]));
            return;
        }
    }
    addReply(c, shared.ok);
}

/* This function puts a replica in the online state, and should be called just
 * after a replica received the RDB file for the initial synchronization.
 *
 * It does a few things:
 * 1) Put the replica in ONLINE state.
 * 2) Update the count of "good replicas".
 * 3) Trigger the module event.
 *
 * the return value indicates that the replica should be disconnected.
 * */
static int replicaPutOnline(client *replica) {
    if (replica->flag.repl_rdbonly) {
        replica->repl_data->repl_state = REPLICA_STATE_RDB_TRANSMITTED;
        /* The client asked for RDB only so we should close it ASAP */
        serverLog(LL_NOTICE, "RDB transfer completed, rdb only replica (%s) should be disconnected asap",
                  replicationGetReplicaName(replica));
        return 0;
    }
    /* A dual-channel command stream started at +CONTINUE while the RDB was
     * loading, so keep that transport until cron reconciles it after the
     * replica is online. */
    bool command_stream_already_started = replica->repl_data->repl_state == REPLICA_STATE_BG_RDB_LOAD;
    if (!command_stream_already_started && replicaEnableCompressionIfNegotiated(replica) != C_OK) return 0;

    replica->repl_data->repl_state = REPLICA_STATE_ONLINE;
    replica->repl_data->repl_ack_time = server.unixtime; /* Prevent false timeout. */

    refreshGoodReplicasCount();
    /* Fire the replica change modules event. */
    moduleFireServerEvent(VALKEYMODULE_EVENT_REPLICA_CHANGE, VALKEYMODULE_SUBEVENT_REPLICA_CHANGE_ONLINE, NULL);
    serverLog(LL_NOTICE, "Synchronization with replica %s succeeded", replicationGetReplicaName(replica));

    return 1;
}

/* This function should be called just after a replica received the RDB file
 * for the initial synchronization, and we are finally ready to send the
 * incremental stream of commands.
 *
 * It does a few things:
 * 1) Close the replica's connection async if it doesn't need replication
 *    commands buffer stream, since it actually isn't a valid replica.
 * 2) Make sure the writable event is re-installed, since when calling the SYNC
 *    command we had no replies and it was disabled, and then we could
 *    accumulate output buffer data without sending it to the replica so it
 *    won't get mixed with the RDB stream. */
static void replicaStartCommandStream(client *replica) {
    serverAssert(!(replica->flag.repl_rdbonly));
    replica->repl_data->repl_start_cmd_stream_on_ack = 0;

    /* If the replication stream is empty, send a PING so that replication
     * offset becomes non-zero. In cluster mode, this allows replicas to be
     * reported as available in CLUSTER SLOTS/SHARDS right away. */
    if (server.primary_repl_offset == 0) {
        robj *ping_argv[1] = {shared.ping};
        replicationFeedReplicas(-1, ping_argv, 1);
    }

    putClientInPendingWriteQueue(replica);
}

/* We call this function periodically to remove an RDB file that was
 * generated because of replication, in an instance that is otherwise
 * without any persistence. We don't want instances without persistence
 * to take RDB files around, this violates certain policies in certain
 * environments. */
void removeRDBUsedToSyncReplicas(void) {
    /* If the feature is disabled, return ASAP but also clear the
     * RDBGeneratedByReplication flag in case it was set. Otherwise, if the
     * feature was enabled, but gets disabled later with CONFIG SET, the
     * flag may remain set to one: then next time the feature is re-enabled
     * via CONFIG SET we have it set even if no RDB was generated
     * because of replication recently. */
    if (!server.rdb_del_sync_files) {
        RDBGeneratedByReplication = 0;
        return;
    }

    if (allPersistenceDisabled() && RDBGeneratedByReplication) {
        client *replica;
        listNode *ln;
        listIter li;

        int delrdb = 1;
        listRewind(server.replicas, &li);
        while ((ln = listNext(&li))) {
            replica = ln->value;
            if (replica->repl_data->repl_state == REPLICA_STATE_WAIT_BGSAVE_START ||
                replica->repl_data->repl_state == REPLICA_STATE_WAIT_BGSAVE_END ||
                replica->repl_data->repl_state == REPLICA_STATE_SEND_BULK) {
                delrdb = 0;
                break; /* No need to check the other replicas. */
            }
        }
        if (delrdb) {
            struct stat sb;
            if (lstat(server.rdb_filename, &sb) != -1) {
                RDBGeneratedByReplication = 0;
                serverLog(LL_NOTICE, "Removing the RDB file used to feed replicas "
                                     "in a persistence-less instance");
                bg_unlink(server.rdb_filename);
            }
        }
    }
}

/* Close the repldbfd and reclaim the page cache if the client hold
 * the last reference to replication DB */
void closeRepldbfd(client *myself) {
    listNode *ln;
    listIter li;
    int reclaim = 1;
    listRewind(server.replicas, &li);
    while ((ln = listNext(&li))) {
        client *replica = ln->value;
        if (replica != myself && replica->repl_data->repl_state == REPLICA_STATE_SEND_BULK) {
            reclaim = 0;
            break;
        }
    }

    if (reclaim) {
        bioCreateCloseJob(myself->repl_data->repldbfd, 0, 1);
    } else {
        close(myself->repl_data->repldbfd);
    }
    myself->repl_data->repldbfd = -1;
}

void sendBulkToReplica(connection *conn) {
    client *replica = connGetPrivateData(conn);
    char buf[PROTO_IOBUF_LEN];
    ssize_t nwritten, buflen;

    /* Before sending the RDB file, we send the preamble as configured by the
     * replication process. Currently the preamble is just the bulk count of
     * the file in the form "$<length>\r\n". */
    if (replica->repl_data->replpreamble) {
        nwritten = connWrite(conn, replica->repl_data->replpreamble, sdslen(replica->repl_data->replpreamble));
        if (nwritten == -1) {
            serverLog(LL_WARNING, "Write error sending RDB preamble to replica: %s", connGetLastError(conn));
            freeClient(replica);
            return;
        }
        server.stat_net_repl_output_bytes += nwritten;
        sdsrange(replica->repl_data->replpreamble, nwritten, -1);
        if (sdslen(replica->repl_data->replpreamble) == 0) {
            sdsfree(replica->repl_data->replpreamble);
            replica->repl_data->replpreamble = NULL;
            /* fall through sending data. */
        } else {
            return;
        }
    }

    /* If the preamble was already transferred, send the RDB bulk data.
     *
     * Each replica holds its own private fd (opened independently via open()),
     * so in the normal case (full write succeeds) read() advances the file
     * offset by exactly buflen and repldboff is incremented by the same amount,
     * keeping them in sync without needing lseek().
     *
     * We only need to lseek() on the retry paths where the file offset has
     * drifted ahead of repldboff (EAGAIN or short write). Error paths that
     * call freeClient() don't need recovery since the fd will be closed. */
    buflen = read(replica->repl_data->repldbfd, buf, PROTO_IOBUF_LEN);
    if (buflen <= 0) {
        serverLog(LL_WARNING, "Read error sending DB to replica: %s",
                  (buflen == 0) ? "premature EOF" : strerror(errno));
        freeClient(replica);
        return;
    }
    if ((nwritten = connWrite(conn, buf, buflen)) == -1) {
        if (connGetState(conn) != CONN_STATE_CONNECTED) {
            serverLog(LL_WARNING, "Write error sending DB to replica: %s", connGetLastError(conn));
            freeClient(replica);
        } else {
            /* EAGAIN: write blocked, but read() already advanced the file
             * offset by buflen. Seek back to repldboff so the next invocation
             * re-reads the same chunk. */
            if (lseek(replica->repl_data->repldbfd, replica->repl_data->repldboff, SEEK_SET) == -1) {
                serverLog(LL_WARNING, "Seek error sending DB to replica: %s", strerror(errno));
                freeClient(replica);
                return;
            }
        }
        return;
    }
    replica->repl_data->repldboff += nwritten;
    server.stat_net_repl_output_bytes += nwritten;
    if (nwritten < buflen) {
        /* Short write: only part of the data was sent. The file offset is
         * now at repldboff_old + buflen, but we need it at the new repldboff
         * (repldboff_old + nwritten) for the next read. Seek back. */
        if (lseek(replica->repl_data->repldbfd, replica->repl_data->repldboff, SEEK_SET) == -1) {
            serverLog(LL_WARNING, "Seek error sending DB to replica: %s", strerror(errno));
            freeClient(replica);
            return;
        }
    }
    if (replica->repl_data->repldboff == replica->repl_data->repldbsize) {
        closeRepldbfd(replica);
        connSetWriteHandler(replica->conn, NULL);
        if (!replicaPutOnline(replica)) {
            freeClient(replica);
            return;
        }
        replicaStartCommandStream(replica);
    }
}

/* Remove one write handler from the list of connections waiting to be writable
 * during rdb pipe transfer. */
void rdbPipeWriteHandlerConnRemoved(struct connection *conn) {
    if (!connHasWriteHandler(conn)) return;
    connSetWriteHandler(conn, NULL);
    client *replica = connGetPrivateData(conn);
    replica->repl_data->repl_last_partial_write = 0;
    server.rdb_pipe_numconns_writing--;
    /* if there are no more writes for now for this conn, or write error: */
    if (server.rdb_pipe_numconns_writing == 0) {
        if (aeCreateFileEvent(server.el, server.rdb_pipe_read, AE_READABLE, rdbPipeReadHandler, NULL) == AE_ERR) {
            serverPanic("Unrecoverable error creating server.rdb_pipe_read file event.");
        }
    }
}

/* Called in diskless primary during transfer of data from the rdb pipe, when
 * the replica becomes writable again. */
void rdbPipeWriteHandler(struct connection *conn) {
    serverAssert(server.rdb_pipe_bufflen > 0);
    client *replica = connGetPrivateData(conn);
    ssize_t nwritten;
    if ((nwritten = connWrite(conn, server.rdb_pipe_buff + replica->repl_data->repldboff,
                              server.rdb_pipe_bufflen - replica->repl_data->repldboff)) == -1) {
        if (connGetState(conn) == CONN_STATE_CONNECTED) return; /* equivalent to EAGAIN */
        serverLog(LL_WARNING, "Write error sending DB to replica: %s", connGetLastError(conn));
        freeClient(replica);
        return;
    } else {
        replica->repl_data->repldboff += nwritten;
        server.stat_net_repl_output_bytes += nwritten;
        if (replica->repl_data->repldboff < server.rdb_pipe_bufflen) {
            replica->repl_data->repl_last_partial_write = server.unixtime;
            return; /* more data to write.. */
        }
    }
    rdbPipeWriteHandlerConnRemoved(conn);
}

/* Called in diskless primary, when there's data to read from the child's rdb pipe */
void rdbPipeReadHandler(struct aeEventLoop *eventLoop, int fd, void *clientData, int mask) {
    UNUSED(mask);
    UNUSED(clientData);
    UNUSED(eventLoop);
    int i;
    if (!server.rdb_pipe_buff) server.rdb_pipe_buff = zmalloc(PROTO_IOBUF_LEN);
    serverAssert(server.rdb_pipe_numconns_writing == 0);

    while (1) {
        server.rdb_pipe_bufflen = read(fd, server.rdb_pipe_buff, PROTO_IOBUF_LEN);
        if (server.rdb_pipe_bufflen < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;
            serverLog(LL_WARNING, "Diskless rdb transfer, read error sending DB to replicas: %s", strerror(errno));
            for (i = 0; i < server.rdb_pipe_numconns; i++) {
                connection *conn = server.rdb_pipe_conns[i];
                if (!conn) continue;
                client *replica = connGetPrivateData(conn);
                freeClient(replica);
                server.rdb_pipe_conns[i] = NULL;
            }
            killRDBChild();
            return;
        }

        if (server.rdb_pipe_bufflen == 0) {
            /* EOF - write end was closed. */
            int stillUp = 0;
            aeDeleteFileEvent(server.el, server.rdb_pipe_read, AE_READABLE);
            for (i = 0; i < server.rdb_pipe_numconns; i++) {
                connection *conn = server.rdb_pipe_conns[i];
                if (!conn) continue;
                stillUp++;
            }
            if (stillUp) {
                serverLog(LL_NOTICE, "Diskless rdb transfer, done reading from pipe, %d replicas still up.", stillUp);
            }
            /* Now that the replicas have finished reading, notify the child that it's safe to exit.
             * When the server detects the child has exited, it can mark the replica as online, and
             * start streaming the replication buffers. */
            close(server.rdb_child_exit_pipe);
            server.rdb_child_exit_pipe = -1;
            return;
        }

        for (i = 0; i < server.rdb_pipe_numconns; i++) {
            ssize_t nwritten;
            connection *conn = server.rdb_pipe_conns[i];
            if (!conn) continue;

            client *replica = connGetPrivateData(conn);
            if ((nwritten = connWrite(conn, server.rdb_pipe_buff, server.rdb_pipe_bufflen)) == -1) {
                if (connGetState(conn) != CONN_STATE_CONNECTED) {
                    serverLog(LL_WARNING, "Diskless rdb transfer, write error sending DB to replica: %s",
                              connGetLastError(conn));
                    freeClient(replica);
                    server.rdb_pipe_conns[i] = NULL;
                    continue;
                }
                /* An error and still in connected state, is equivalent to EAGAIN */
                replica->repl_data->repldboff = 0;
            } else {
                /* Note: when use diskless replication, 'repldboff' is the offset
                 * of 'rdb_pipe_buff' sent rather than the offset of entire RDB. */
                replica->repl_data->repldboff = nwritten;
                server.stat_net_repl_output_bytes += nwritten;
            }
            /* If we were unable to write all the data to one of the replicas,
             * setup write handler (and disable pipe read handler, below) */
            if (nwritten != server.rdb_pipe_bufflen) {
                replica->repl_data->repl_last_partial_write = server.unixtime;
                server.rdb_pipe_numconns_writing++;
                connSetWriteHandler(conn, rdbPipeWriteHandler);
            }
        }

        /*  Remove the pipe read handler if at least one write handler was set. */
        if (server.rdb_pipe_numconns_writing) {
            aeDeleteFileEvent(server.el, server.rdb_pipe_read, AE_READABLE);
            break;
        }
    }
}

/* Called in slot migration source during transfer of data from the slot migration pipe, when
 * the target becomes writable again. */
void slotMigrationPipeWriteHandler(struct connection *conn) {
    serverAssert(server.slot_migration_pipe_bufflen > 0);
    client *target = connGetPrivateData(conn);
    ssize_t nwritten;
    if ((nwritten = connWrite(conn, server.slot_migration_pipe_buff + target->repl_data->repldboff,
                              server.slot_migration_pipe_bufflen - target->repl_data->repldboff)) == -1) {
        if (connGetState(conn) == CONN_STATE_CONNECTED) return; /* equivalent to EAGAIN */
        serverLog(LL_WARNING, "Write error sending slot migration snapshot to target: %s", connGetLastError(conn));
        freeClient(target);
        return;
    } else {
        target->repl_data->repldboff += nwritten;
        server.stat_net_cluster_slot_export_bytes += nwritten;
        if (target->repl_data->repldboff < server.slot_migration_pipe_bufflen) {
            target->repl_data->repl_last_partial_write = server.unixtime;
            return; /* more data to write.. */
        }
    }

    /* Remove the write handler and set up the pipe read handler. */
    connSetWriteHandler(conn, NULL);
    target->repl_data->repl_last_partial_write = 0;
    if (aeCreateFileEvent(server.el, server.slot_migration_pipe_read, AE_READABLE, slotMigrationPipeReadHandler, NULL) == AE_ERR) {
        serverPanic("Unrecoverable error creating server.slot_migration_pipe_read file event.");
    }
}

/* Called in slot migration source, when there's data to read from the child's slot migration pipe. */
void slotMigrationPipeReadHandler(struct aeEventLoop *eventLoop, int fd, void *clientData, int mask) {
    UNUSED(mask);
    UNUSED(clientData);
    UNUSED(eventLoop);
    /* No work to do if our connection has been closed. Drop the read event
     * because the pipe is level-triggered, and ensure the child is killed in
     * case slot_migration_pipe_conn was cleared before unlinkClient() ran
     * (e.g. if freeClient() went async in the error paths below). */
    if (!server.slot_migration_pipe_conn) {
        aeDeleteFileEvent(server.el, server.slot_migration_pipe_read, AE_READABLE);
        killSlotMigrationChild();
        return;
    }

    if (!server.slot_migration_pipe_buff) server.slot_migration_pipe_buff = zmalloc(PROTO_IOBUF_LEN);

    while (1) {
        server.slot_migration_pipe_bufflen = read(fd, server.slot_migration_pipe_buff, PROTO_IOBUF_LEN);
        if (server.slot_migration_pipe_bufflen < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;
            serverLog(LL_WARNING, "Slot migration, read error sending snapshot to target: %s", strerror(errno));
            client *target = connGetPrivateData(server.slot_migration_pipe_conn);
            freeClient(target); /* Free client will kill the slot migration child */
            server.slot_migration_pipe_conn = NULL;
            return;
        }

        if (server.slot_migration_pipe_bufflen == 0) {
            /* EOF - write end was closed. */
            aeDeleteFileEvent(server.el, server.slot_migration_pipe_read, AE_READABLE);
            /* Now that the target have finished reading, notify the child that it's safe to exit.
             * When the server detects the child has exited, it can mark the target as online, and
             * start streaming the slot replication buffers. */
            close(server.slot_migration_child_exit_pipe);
            server.slot_migration_child_exit_pipe = -1;
            return;
        }

        ssize_t nwritten;
        connection *conn = server.slot_migration_pipe_conn;
        client *target = connGetPrivateData(conn);
        if ((nwritten = connWrite(conn, server.slot_migration_pipe_buff, server.slot_migration_pipe_bufflen)) == -1) {
            if (connGetState(conn) != CONN_STATE_CONNECTED) {
                serverLog(LL_WARNING, "Slot migration transfer, write error sending DB to target: %s",
                          connGetLastError(conn));
                freeClient(target); /* Free client will kill the slot migration child */
                server.slot_migration_pipe_conn = NULL;
                return;
            }
            /* An error and still in connected state, is equivalent to EAGAIN */
            target->repl_data->repldboff = 0;
        } else {
            /* Note: when use diskless replication, 'repldboff' is the offset
             * of 'slot_migration_pipe_buff' sent rather than the offset of entire snapshot. */
            target->repl_data->repldboff = nwritten;
            server.stat_net_cluster_slot_export_bytes += nwritten;
        }
        /* If we were unable to write all the data to the target,
         * setup write handler and disable pipe read handler. */
        if (nwritten != server.slot_migration_pipe_bufflen) {
            connSetWriteHandler(conn, slotMigrationPipeWriteHandler);
            aeDeleteFileEvent(server.el, server.slot_migration_pipe_read, AE_READABLE);
            return;
        }
    }
}

/* This function is called at the end of every background saving.
 *
 * The argument bgsaveerr is C_OK if the background saving succeeded;
 * otherwise, C_ERR is passed to the function.
 * The 'type' argument is the type of the child that terminated
 * (if it had a disk or socket target). */
void updateReplicasWaitingBgsave(int bgsaveerr, int type) {
    listNode *ln;
    listIter li;

    /* Note: there's a chance we got here from within the REPLCONF ACK command
     * so we must avoid using freeClient; otherwise, we'll crash on our way up. */

    listRewind(server.replicas, &li);
    while ((ln = listNext(&li))) {
        client *replica = ln->value;

        if (replica->repl_data->repl_state == REPLICA_STATE_WAIT_BGSAVE_END) {
            int repldbfd;
            struct valkey_stat buf;

            if (bgsaveerr != C_OK) {
                /* If bgsaveerr is error, there is no need to protect the rdb channel. */
                replica->flag.protected_rdb_channel = 0;
                freeClientAsync(replica);
                serverLog(LL_WARNING, "SYNC failed. BGSAVE child returned an error");
                continue;
            }

            /* If this was an RDB on disk save, we have to prepare to send
             * the RDB from disk to the replica socket. Otherwise, if this was
             * already an RDB -> Replicas socket transfer, used in the case of
             * diskless replication, our work is trivial, we can just put
             * the replica online. */
            if (type == RDB_WRITE_TARGET_SOCKET) {
                serverLog(LL_NOTICE,
                          "Streamed RDB transfer with replica %s succeeded (socket). Waiting for REPLCONF ACK from "
                          "replica to enable streaming",
                          replicationGetReplicaName(replica));
                /* Note: we wait for a REPLCONF ACK message from the replica in
                 * order to really put it online (install the write handler
                 * so that the accumulated data can be transferred). However
                 * we change the replication state ASAP, since our replica
                 * is technically online now.
                 *
                 * So things work like that:
                 *
                 * 1. We end transferring the RDB file via socket.
                 * 2. The replica is put ONLINE but the write handler
                 *    is not installed.
                 * 3. The replica however goes really online, and pings us
                 *    back via REPLCONF ACK commands.
                 * 4. Now we finally install the write handler, and send
                 *    the buffers accumulated so far to the replica.
                 *
                 * But why we do that? Because the replica, when we stream
                 * the RDB directly via the socket, must detect the RDB
                 * EOF (end of file), that is a special random string at the
                 * end of the RDB (for streamed RDBs we don't know the length
                 * in advance). Detecting such final EOF string is much
                 * simpler and less CPU intensive if no more data is sent
                 * after such final EOF. So we don't want to glue the end of
                 * the RDB transfer with the start of the other replication
                 * data. */
                if (!replicaPutOnline(replica)) {
                    freeClientAsync(replica);
                    continue;
                }
                replica->repl_data->repl_start_cmd_stream_on_ack = 1;
            } else {
                repldbfd = open(server.rdb_filename, O_RDONLY);
                if (repldbfd == -1) {
                    freeClientAsync(replica);
                    serverLog(LL_WARNING, "SYNC failed. Can't open DB after BGSAVE: %s", strerror(errno));
                    continue;
                }
                if (valkey_fstat(repldbfd, &buf) == -1) {
                    freeClientAsync(replica);
                    serverLog(LL_WARNING, "SYNC failed. Can't stat DB after BGSAVE: %s", strerror(errno));
                    close(repldbfd);
                    continue;
                }
                replica->repl_data->repldbfd = repldbfd;
                replica->repl_data->repldboff = 0;
                replica->repl_data->repldbsize = buf.st_size;
                replica->repl_data->repl_state = REPLICA_STATE_SEND_BULK;
                replica->repl_data->replpreamble = sdscatprintf(sdsempty(), "$%lld\r\n", (unsigned long long)replica->repl_data->repldbsize);

                /* When repl_state changes to REPLICA_STATE_SEND_BULK, we will release
                 * the resources in freeClient. */
                connSetWriteHandler(replica->conn, NULL);
                if (connSetWriteHandler(replica->conn, sendBulkToReplica) == C_ERR) {
                    freeClientAsync(replica);
                    continue;
                }
            }
        }
    }
}

/* Change the current instance replication ID with a new, random one.
 * This will prevent successful PSYNCs between this primary and other
 * replicas, so the command should be called when something happens that
 * alters the current story of the dataset. */
void changeReplicationId(void) {
    getRandomHexChars(server.replid, CONFIG_RUN_ID_SIZE);
    server.replid[CONFIG_RUN_ID_SIZE] = '\0';
}

/* Clear (invalidate) the secondary replication ID. This happens, for
 * example, after a full resynchronization, when we start a new replication
 * history. */
void clearReplicationId2(void) {
    memset(server.replid2, '0', sizeof(server.replid));
    server.replid2[CONFIG_RUN_ID_SIZE] = '\0';
    server.second_replid_offset = -1;
}

/* Use the current replication ID / offset as secondary replication
 * ID, and change the current one in order to start a new history.
 * This should be used when an instance is switched from replica to primary
 * so that it can serve PSYNC requests performed using the primary
 * replication ID. */
void shiftReplicationId(void) {
    memcpy(server.replid2, server.replid, sizeof(server.replid));
    /* We set the second replid offset to the primary offset + 1, since
     * the replica will ask for the first byte it has not yet received, so
     * we need to add one to the offset: for example if, as a replica, we are
     * sure we have the same history as the primary for 50 bytes, after we
     * are turned into a primary, we can accept a PSYNC request with offset
     * 51, since the replica asking has the same history up to the 50th
     * byte, and is asking for the new bytes starting at offset 51. */
    server.second_replid_offset = server.primary_repl_offset + 1;
    changeReplicationId();
    serverLog(LL_NOTICE, "Setting secondary replication ID to %s, valid up to offset: %lld. New replication ID is %s",
              server.replid2, server.second_replid_offset, server.replid);
}

/* ----------------------------------- REPLICA -------------------------------- */

/* Returns 1 if the given replication state is a handshake state,
 * 0 otherwise. */
int replicaIsInHandshakeState(void) {
    return server.repl_state >= REPL_STATE_RECEIVE_PING_REPLY && server.repl_state <= REPL_STATE_RECEIVE_PSYNC_REPLY;
}

/* Avoid the primary to detect the replica is timing out while loading the
 * RDB file in initial synchronization. We send a single newline character
 * that is valid protocol but is guaranteed to either be sent entirely or
 * not, since the byte is indivisible.
 *
 * The function is called in two contexts: while we flush the current
 * data with emptyData(), and while we load the new data received as an
 * RDB file from the primary. */
void replicationSendNewlineToPrimary(void) {
    static time_t newline_sent;
    if (time(NULL) != newline_sent) {
        newline_sent = time(NULL);
        /* Pinging back in this stage is best-effort. */
        if (server.repl_transfer_s) connWrite(server.repl_transfer_s, "\n", 1);
    }
}

/* Callback used by emptyData() while flushing away old data to load
 * the new dataset received by the primary and by discardTempDb()
 * after loading succeeded or failed. */
void replicationEmptyDbCallback(hashtable *ht) {
    UNUSED(ht);
    if (server.repl_state == REPL_STATE_TRANSFER) replicationSendNewlineToPrimary();
}

/* Once we have a link with the primary and the synchronization was
 * performed, this function materializes the primary client we store
 * at server.primary, starting from the specified file descriptor. */
void replicationCreatePrimaryClientWithHandler(connection *conn, int dbid, ConnectionCallbackFunc handler) {
    server.primary = createClient(conn);
    if (conn) connSetReadHandler(server.primary->conn, handler);

    /**
     * Important note:
     * The CLIENT_DENY_BLOCKING flag is not, and should not, be set here.
     * For commands like BLPOP, it makes no sense to block the primary
     * connection, and such blocking attempt will probably cause deadlock and
     * break the replication. We consider such a thing as a bug because
     * commands as BLPOP should never be sent on the replication link.
     * A possible use-case for blocking the replication link is if a module wants
     * to pass the execution to a background thread and unblock after the
     * execution is done. This is the reason why we allow blocking the replication
     * connection. */
    server.primary->flag.primary = 1;
    clientSetUser(server.primary, NULL, 1);

    /* Allocate a private query buffer for the primary client instead of using the shared query buffer.
     * This is done because the primary's query buffer data needs to be preserved for my sub-replicas to use. */
    server.primary->querybuf = sdsempty();
    initClientReplicationData(server.primary);
    server.primary->repl_data->reploff = server.primary_initial_offset;
    server.primary->repl_data->read_reploff = server.primary->repl_data->reploff;
    server.primary->user = NULL; /* This client can do everything. */
    memcpy(server.primary->repl_data->replid, server.primary_replid, sizeof(server.primary_replid));
    /* If primary offset is set to -1, this primary is old and is not
     * PSYNC capable, so we flag it accordingly. */
    if (server.primary->repl_data->reploff == -1) server.primary->flag.pre_psync = 1;
    if (dbid != -1) selectDb(server.primary, dbid);
}

/* Wrapper for replicationCreatePrimaryClientWithHandler, init primary connection handler
 * with ordinary client connection handler */
void replicationCreatePrimaryClient(connection *conn, int dbid) {
    replicationCreatePrimaryClientWithHandler(conn, dbid, readQueryFromClient);
}

/* This function will try to re-enable the AOF file after the
 * primary-replica synchronization: if it fails after multiple attempts
 * the replica cannot be considered reliable and exists with an
 * error. */
void restartAOFAfterSYNC(void) {
    unsigned int tries, max_tries = 10;
    for (tries = 0; tries < max_tries; ++tries) {
        if (startAppendOnly() == C_OK) break;
        serverLog(LL_WARNING, "Failed enabling the AOF after successful primary synchronization! "
                              "Trying it again in one second.");
        sleep(1);
    }
    if (tries == max_tries) {
        serverLog(LL_WARNING, "FATAL: this replica instance finished the synchronization with "
                              "its primary, but the AOF can't be turned on. Exiting now.");
        exit(1);
    }
}

static int useDisklessLoad(void) {
    /* compute boolean decision to use diskless load */
    int enabled = server.repl_diskless_load == REPL_DISKLESS_LOAD_SWAPDB ||
                  server.repl_diskless_load == REPL_DISKLESS_LOAD_FLUSH_BEFORE_LOAD ||
                  (server.repl_diskless_load == REPL_DISKLESS_LOAD_WHEN_DB_EMPTY && dbTotalServerKeyCount() == 0);

    if (enabled) {
        /* Check all modules handle read errors; otherwise, it's not safe to use diskless load. */
        if (!moduleAllDatatypesHandleErrors()) {
            serverLog(LL_NOTICE, "Skipping diskless-load because there are modules that don't handle read errors.");
            enabled = 0;
        }
        /* Check all modules handle async replication; otherwise, it's not safe to use diskless load. */
        else if (server.repl_diskless_load == REPL_DISKLESS_LOAD_SWAPDB && !moduleAllModulesHandleReplAsyncLoad()) {
            serverLog(LL_NOTICE,
                      "Skipping diskless-load because there are modules that are not aware of async replication.");
            enabled = 0;
        }
    }
    return enabled;
}

/* Returns 1 if the node can skip RDB checksum during full sync.
 * We can RDB checksum when data is transmitted through a verified stream. */
int replicationSupportSkipRDBChecksum(connection *conn, int is_replica_stream_verified, int is_primary_stream_verified) {
    return is_replica_stream_verified && is_primary_stream_verified && connIsIntegrityChecked(conn);
}

/* Helper function for replicaLoadPrimaryRDBFromSocket() to initialize tempDb
 * before socket-loading the new db from primary. The tempDb may be populated
 * by swapMainDbWithTempDb or freed by disklessLoadDiscardTempDb later. */
serverDb **disklessLoadInitTempDb(void) {
    return zcalloc(sizeof(serverDb *) * server.dbnum);
}

/* Helper function for replicaLoadPrimaryRDBFromSocket() to discard our tempDb
 * when the loading succeeded or failed. */
void disklessLoadDiscardTempDb(serverDb **tempDb) {
    discardTempDb(tempDb);
}

/* Helper function to initialize temp function lib context.
 * The temp ctx may be populated by functionsLibCtxSwapWithCurrent or
 * freed by disklessLoadDiscardFunctionsLibCtx later. */
functionsLibCtx *disklessLoadFunctionsLibCtxCreate(void) {
    return functionsLibCtxCreate();
}

/* Helper function to discard our temp function lib context
 * when the loading succeeded or failed. */
void disklessLoadDiscardFunctionsLibCtx(functionsLibCtx *temp_functions_lib_ctx) {
    freeFunctionsAsync(temp_functions_lib_ctx, NULL);
}

/* If we know we got an entirely different data set from our primary
 * we have no way to incrementally feed our replicas after that.
 * We want our replicas to resync with us as well, if we have any sub-replicas.
 * This is useful on replicaLoadPrimaryRDBFromSocket/Disk in places where we just finished transferring db. */
void replicationAttachToNewPrimary(void) {
    /* Replica starts to apply data from new primary, we must discard the cached
     * primary structure. */
    serverAssert(server.primary == NULL);
    replicationDiscardCachedPrimary();

    disconnectReplicas();     /* Force our replicas to resync with us as well. */
    freeReplicationBacklog(); /* Don't allow our chained replicas to PSYNC. */

    /* The dataset is being replaced, so nothing tracked as not yet durable in
     * the old one can still hold reads after a later promotion. */
    replyBlockingClearDatasetState();
}


/* During replication, the primary sends sync metadata as the first line
 * which can be either a standard bulk format ($<count>) or an EOF-delimited
 * format ($EOF:<delimiter>) for diskless transfers. We need this data in order
 * to detect transfer completion. This function reads and parses that
 * metadata line.
 * The primary may also send an error message starting with '-' or a ping
 * (newline) to keep the connection alive, in which case this function
 * should be called again later.
 * Returns C_OK on success, C_ERR on error, or C_RETRY for primary ping. */
int tryReadBulkPayloadMetadata(connection *conn, char *buf, char *eofmark, char *lastbytes, int *usemark, off_t *repl_transfer_size) {
    ssize_t nread = connSyncReadLine(conn, buf, 1024, server.repl_syncio_timeout * 1000);
    if (nread == -1) {
        serverLog(LL_WARNING, "I/O error reading bulk count from PRIMARY: %s", connGetLastError(conn));
        return C_ERR;
    } else {
        /* nread here is returned by connSyncReadLine(), which calls syncReadLine() and
         * convert "\r\n" to '\0' so 1 byte is lost. */
        if (inBioThread())
            server.bio_stat_net_repl_input_bytes += nread + 1;
        else
            server.stat_net_repl_input_bytes += nread + 1;
    }

    /* Check the bulk payload header for errors */
    if (buf[0] == '-') {
        serverLog(LL_WARNING, "PRIMARY aborted replication with an error: %s", buf + 1);
        return C_ERR;
    } else if (buf[0] == '\0') {
        /* At this stage just a newline works as a PING in order to take
         * the connection live. So we refresh our last interaction
         * timestamp. */
        server.repl_transfer_lastio = server.unixtime;
        return C_RETRY;
    } else if (buf[0] != '$') {
        serverLog(LL_WARNING,
                  "Bad protocol from PRIMARY, the first byte is not '$' (we received '%s'), are you sure the host "
                  "and port are right?",
                  buf);
        return C_ERR;
    }

    /* Check if this is an EOF-based transfer ($EOF:<delimiter>) or size-based ($<size>) */
    if (strncmp(buf + 1, "EOF:", 4) == 0 && strlen(buf + 5) >= RDB_EOF_MARK_SIZE) {
        /* EOF-based transfer: extract the delimiter */
        memcpy(eofmark, buf + 5, RDB_EOF_MARK_SIZE);
        memset(lastbytes, 0, RDB_EOF_MARK_SIZE);
        *usemark = true;
        *repl_transfer_size = 0;
    } else {
        /* Size-based transfer: parse the size */
        *usemark = false;
        *repl_transfer_size = strtol(buf + 1, NULL, 10);
    }

    return C_OK;
}

void replicaBeforeLoadPrimaryRDB(connection *conn, int use_diskless_load) {
    /* We need to stop any AOF rewriting child before flushing and parsing
     * the RDB; otherwise, we'll create a copy-on-write disaster. */
    if (server.aof_state != AOF_OFF) stopAppendOnly();
    /* Also try to stop save RDB child before flushing and parsing the RDB:
     * 1. Ensure background save doesn't overwrite synced data after being loaded.
     * 2. Avoid copy-on-write disaster. */
    if (server.child_type == CHILD_TYPE_RDB) {
        if (!use_diskless_load) {
            serverLog(LL_NOTICE,
                      "Replica is about to load the RDB file received from the "
                      "primary, but there is a pending RDB child running. "
                      "Killing process %ld and removing its temp file to avoid "
                      "any race",
                      (long)server.child_pid);
        }
        killRDBChild();
    }

    /* Before loading the DB into memory we need to delete the readable
     * handler; otherwise, it will get called recursively since
     * rdbLoad() will call the event loop to process events from time to
     * time for non blocking loading. */
    connSetReadHandler(conn, NULL);
}

/* Helper function to update the full sync duration metric for both single/dual channel replication. */
static void captureReplFullSyncCompleteDuration(void) {
    if (server.repl_full_sync_start_time) {
        server.repl_full_sync_complete_duration_ms = elapsedMs(server.repl_full_sync_start_time);
        server.repl_full_sync_start_time = 0;
    }
}

static int replicaCheckFullSyncOffsetFromRdb(rdbSaveInfo *rsi) {
    /* Only a forkless sync sends -1 in +FULLRESYNC and its offset inside the RDB.
     * Dual channel sync also has -1 here, but gets its offset from the main channel,
     * not the RDB, so it is validated elsewhere. */
    if (!server.primary_initial_offset_in_rdb || server.repl_rdb_channel_state != REPL_DUAL_CHANNEL_STATE_NONE) return C_OK;
    if (!rsi->repl_id_is_set || rsi->repl_offset < 0 ||
        memcmp(rsi->repl_id, server.primary_replid, CONFIG_RUN_ID_SIZE) != 0) {
        serverLog(LL_WARNING, "PRIMARY <-> REPLICA sync: the RDB doesn't carry a valid offset for replication ID %s",
                  server.primary_replid);
        return C_ERR;
    }
    return C_OK;
}

/* Sets up the replication state and restarts the AOF after a full sync, while
 * the data matches the RDB received from the primary. */
static void replicaSetupAfterRdbLoad(int disk_based_sync) {
    if (server.repl_state == REPL_STATE_CONNECTED) {
        /* After a full resynchronization we use the replication ID and
         * offset of the primary. The secondary ID / offset are cleared since
         * we are starting a new history. */
        memcpy(server.replid, server.primary->repl_data->replid, sizeof(server.replid));
        server.primary_repl_offset = server.primary->repl_data->reploff;
    } else if (server.repl_rdb_channel_state == REPL_DUAL_CHANNEL_RDB_LOADED) {
        memcpy(server.replid, server.repl_provisional_primary.replid, sizeof(server.replid));
        server.primary_repl_offset = server.repl_provisional_primary.reploff;
    }
    clearReplicationId2();

    /* Let's create the replication backlog if needed. Replicas need to
     * accumulate the backlog regardless of the fact they have sub-replicas
     * or not, in order to behave correctly if they are promoted to
     * primaries after a failover. */
    if (server.repl_backlog == NULL) createReplicationBacklog();

    /* Restart the AOF subsystem now that we finished the sync.
     *
     * When disk-based sync was used and aof-use-rdb-preamble is enabled,
     * reuse the RDB file received from the primary as the AOF base file
     * directly, avoiding a redundant bgrewriteaof. Otherwise (diskless
     * sync or rdb-preamble disabled), fall back to bgrewriteaof. */
    if (server.aof_enabled) {
        bool aof_rdb_base_candidate = disk_based_sync && server.aof_use_rdb_preamble;
        if (!aof_rdb_base_candidate || restartAOFWithSyncRdb() == C_ERR) {
            restartAOFAfterSYNC();
        }
    }
}

void replicaAfterLoadPrimaryRDB(connection *conn, rdbSaveInfo *rsi, int disk_based_sync) {
    bool set_up = false;
    /* Final setup of the connected replica <- primary link */
    if (conn == server.repl_rdb_transfer_s) {
        if (dualChannelSyncHandleRdbLoadCompletion(disk_based_sync) == C_ERR) return;
        /* Unless it waits for PSYNC, dual channel sync did the setup before
         * applying the replication data it buffered. */
        set_up = server.repl_rdb_channel_state != REPL_DUAL_CHANNEL_RDB_LOADED;
    } else {
        /* A forkless (socket) full sync signalled its offset as -1 in
         * +FULLRESYNC; adopt the real offset from the RDB repl-offset aux field
         * now that the RDB is loaded. */
        if (server.primary_initial_offset_in_rdb) server.primary_initial_offset = rsi->repl_offset;
        replicationCreatePrimaryClient(server.repl_transfer_s, rsi->repl_stream_db);
        server.repl_state = REPL_STATE_CONNECTED;
        server.repl_down_since = 0;
        /* The ACK allows the primary to start the command stream, so install
         * the reader first even though this path does not currently yield. */
        replResetStreamReader();
        /* Send the initial ACK immediately to put this replica in online state. */
        replicationSendAck();
        /* Finalize full sync duration here for single channel replication.
         * Exclude backlog draining/streaming time for simplicity. */
        captureReplFullSyncCompleteDuration();
    }

    /* Fire the primary link modules event. */
    moduleFireServerEvent(VALKEYMODULE_EVENT_PRIMARY_LINK_CHANGE, VALKEYMODULE_SUBEVENT_PRIMARY_LINK_UP, NULL);
    if (!set_up) replicaSetupAfterRdbLoad(disk_based_sync);
    serverLog(LL_NOTICE, "PRIMARY <-> REPLICA sync: Finished with success");

    if (server.supervised_mode == SUPERVISED_SYSTEMD) {
        serverCommunicateSystemd("STATUS=PRIMARY <-> REPLICA sync: Finished with success. Ready to accept connections "
                                 "in read-write mode.\n");
    }

    /* In case of dual channel replication sync we want to close the RDB connection
     * once the connection is established */
    if (conn == server.repl_rdb_transfer_s) {
        connClose(conn);
        server.repl_rdb_transfer_s = NULL;
    }

    server.repl_dataset_authoritative = server.repl_full_sync_authoritative;
    replicationArmSwitchToPrimaryAfterSyncFromReplica();
}

int replicaLoadPrimaryRDBFromSocket(connection *conn, char *buf, char *eofmark, int *usemark, rdbSaveInfo *rsi) {
    rio rdb;
    serverDb **dbarray;
    functionsLibCtx *functions_lib_ctx;
    serverDb **diskless_load_tempDb = NULL;
    functionsLibCtx *temp_functions_lib_ctx = NULL;
    int empty_db_flags = server.repl_replica_lazy_flush ? EMPTYDB_ASYNC : EMPTYDB_NO_FLAGS;
    int asyncLoading = 0;

    if (server.repl_diskless_load == REPL_DISKLESS_LOAD_SWAPDB) {
        /* Initialize empty tempDb dictionaries. */
        diskless_load_tempDb = disklessLoadInitTempDb();
        temp_functions_lib_ctx = disklessLoadFunctionsLibCtxCreate();

        moduleFireServerEvent(VALKEYMODULE_EVENT_REPL_ASYNC_LOAD, VALKEYMODULE_SUBEVENT_REPL_ASYNC_LOAD_STARTED, NULL);
        /* Async loading means we continue serving read commands during full resync, and
         * "swap" the new db with the old db only when loading is done.
         * It is enabled only on SWAPDB diskless replication when primary replication ID hasn't changed,
         * because in that state the old content of the db represents a different point in time of the same
         * data set we're currently receiving from the primary. */
        if (memcmp(server.replid, server.primary_replid, CONFIG_RUN_ID_SIZE) == 0) {
            asyncLoading = 1;
        }
        dbarray = diskless_load_tempDb;
        functions_lib_ctx = temp_functions_lib_ctx;
    } else {
        /* We will soon start loading the RDB from socket, the replication history is changed,
         * we must discard the cached primary structure and force resync of sub-replicas. */
        replicationAttachToNewPrimary();
        dbarray = server.db;
        functions_lib_ctx = functionsLibCtxGetCurrent();
    }

    rioInitWithConn(&rdb, conn, server.repl_transfer_size);

    /* Put the socket in blocking mode to simplify RDB transfer.
     * We'll restore it when the RDB is received. */
    connBlock(conn);
    connRecvTimeout(conn, server.repl_timeout * 1000);

    serverLog(LL_NOTICE, "PRIMARY <-> REPLICA sync: Loading DB in memory");
    startLoading(server.repl_transfer_size, RDBFLAGS_REPLICATION, asyncLoading);
    if (replicationSupportSkipRDBChecksum(conn, 1, *usemark)) rdb.flags |= RIO_FLAG_SKIP_RDB_CHECKSUM;
    int loadingFailed = 0;
    rdbLoadingCtx loadingCtx = {.dbarray = dbarray, .functions_lib_ctx = functions_lib_ctx};
    int flags = RDBFLAGS_REPLICATION;
    /* If we aren't using the swapdb method, then we want to empty the data before loading the rdb */
    if (server.repl_diskless_load != REPL_DISKLESS_LOAD_SWAPDB) flags |= RDBFLAGS_EMPTY_DATA;
    int retval = rdbLoadRioWithLoadingCtx(&rdb, flags, rsi, &loadingCtx, "primary replication stream");
    if (retval != RDB_OK) {
        /* RDB loading failed. */
        serverLog(LL_WARNING, "Failed trying to load the PRIMARY synchronization DB "
                              "from socket, check server logs.");
        loadingFailed = 1;
    } else if (*usemark) {
        /* Verify the end mark is correct (plaintext, follows any frame). */
        if (!rioRead(&rdb, buf, RDB_EOF_MARK_SIZE) || memcmp(buf, eofmark, RDB_EOF_MARK_SIZE) != 0) {
            serverLog(LL_WARNING, "Replication stream EOF marker is broken");
            loadingFailed = 1;
        }
    }

    if (loadingFailed) {
        stopLoading(0);
        rioFreeConn(&rdb, NULL);

        if (server.repl_diskless_load == REPL_DISKLESS_LOAD_SWAPDB) {
            /* Discard potentially partially loaded tempDb. */
            moduleFireServerEvent(VALKEYMODULE_EVENT_REPL_ASYNC_LOAD, VALKEYMODULE_SUBEVENT_REPL_ASYNC_LOAD_ABORTED,
                                  NULL);

            disklessLoadDiscardTempDb(diskless_load_tempDb);
            disklessLoadDiscardFunctionsLibCtx(temp_functions_lib_ctx);
            serverLog(LL_NOTICE, "PRIMARY <-> REPLICA sync: Discarding temporary DB in background");
        } else {
            /* If we received RDB_INCOMPATIBLE, the old data was preserved */
            if (retval == RDB_INCOMPATIBLE) {
                serverLog(LL_NOTICE, "PRIMARY <-> REPLICA sync: RDB version or signature incompatible, old data preserved");
            } else {
                /* Remove the half-loaded data in case the load failed for other reasons. */
                serverLog(LL_NOTICE, "PRIMARY <-> REPLICA sync: Discarding the half-loaded data");
                emptyData(-1, empty_db_flags, replicationEmptyDbCallback);
            }
        }

        /* Note that there's no point in restarting the AOF on SYNC
         * failure, it'll be restarted when sync succeeds or the replica
         * gets promoted. */
        return C_ERR;
    }

    /* RDB loading succeeded if we reach this point. */
    if (server.repl_diskless_load == REPL_DISKLESS_LOAD_SWAPDB) {
        /* We will soon swap main db with tempDb and replicas will start
         * to apply data from new primary, we must discard the cached
         * primary structure and force resync of sub-replicas. */
        replicationAttachToNewPrimary();

        serverLog(LL_NOTICE, "PRIMARY <-> REPLICA sync: Swapping active DB with loaded DB");
        swapMainDbWithTempDb(diskless_load_tempDb);

        /* swap existing functions ctx with the temporary one */
        functionsLibCtxSwapWithCurrent(temp_functions_lib_ctx, 1);

        moduleFireServerEvent(VALKEYMODULE_EVENT_REPL_ASYNC_LOAD, VALKEYMODULE_SUBEVENT_REPL_ASYNC_LOAD_COMPLETED,
                              NULL);

        /* Delete the old db as it's useless now. */
        disklessLoadDiscardTempDb(diskless_load_tempDb);
        serverLog(LL_NOTICE, "PRIMARY <-> REPLICA sync: Discarding old DB in background");
    }

    /* Inform about db change, as replication was diskless and didn't cause a save. */
    server.dirty++;

    stopLoading(1);

    /* Cleanup and restore the socket to the original state to continue
     * with the normal replication. */
    rioFreeConn(&rdb, NULL);
    connNonBlock(conn);
    connRecvTimeout(conn, 0);
    return C_OK;
}

int replicaLoadPrimaryRDBFromDisk(rdbSaveInfo *rsi) {
    int empty_db_flags = server.repl_replica_lazy_flush ? EMPTYDB_ASYNC : EMPTYDB_NO_FLAGS;
    /* Make sure the new file (also used for persistence) is fully synced
     * (not covered by earlier calls to rdb_fsync_range). */
    if (fsync(server.repl_transfer_fd) == -1) {
        serverLog(LL_WARNING,
                  "Failed trying to sync the temp DB to disk in "
                  "PRIMARY <-> REPLICA synchronization: %s",
                  strerror(errno));
        return C_ERR;
    }

    /* Rename rdb like renaming rewrite aof asynchronously. */
    int old_rdb_fd = open(server.rdb_filename, O_RDONLY | O_NONBLOCK);
    if (rename(server.repl_transfer_tmpfile, server.rdb_filename) == -1) {
        serverLog(LL_WARNING,
                  "Failed trying to rename the temp DB into %s in "
                  "PRIMARY <-> REPLICA synchronization: %s",
                  server.rdb_filename, strerror(errno));
        if (old_rdb_fd != -1) close(old_rdb_fd);
        return C_ERR;
    }
    /* Close old rdb asynchronously. */
    if (old_rdb_fd != -1) bioCreateCloseJob(old_rdb_fd, 0, 0);

    /* Sync the directory to ensure rename is persisted */
    if (fsyncFileDir(server.rdb_filename) == -1) {
        serverLog(LL_WARNING,
                  "Failed trying to sync DB directory %s in "
                  "PRIMARY <-> REPLICA synchronization: %s",
                  server.rdb_filename, strerror(errno));
        return C_ERR;
    }

    /* We will soon start loading the RDB from disk, the replication history is changed,
     * we must discard the cached primary structure and force resync of sub-replicas. */
    replicationAttachToNewPrimary();

    /* We pass RDBFLAGS_EMPTY_DATA to call emptyData() after validating rdb compatibility
     * and before loading the data from the RDB */
    serverLog(LL_NOTICE, "PRIMARY <-> REPLICA sync: Loading DB in memory");
    unsigned long long cancellations = repl_handshake_cancellations;
    int retval = rdbLoad(server.rdb_filename, rsi, RDBFLAGS_REPLICATION | RDBFLAGS_EMPTY_DATA);
    if (retval == RDB_OK && cancellations != repl_handshake_cancellations) {
        /* The sync was cancelled during the load. Its transfer state is gone
         * or belongs to a newer sync, so don't finalize it. */
        serverLog(LL_WARNING, "PRIMARY <-> REPLICA sync: Sync was cancelled while loading the DB");
        retval = RDB_FAILED;
    }

    if (retval != RDB_OK) {
        serverLog(LL_WARNING, "Failed trying to load the PRIMARY synchronization "
                              "DB from disk, check server logs.");
        if (server.rdb_del_sync_files && allPersistenceDisabled()) {
            serverLog(LL_NOTICE, "Removing the RDB file obtained from "
                                 "the primary. This replica has persistence "
                                 "disabled");
            bg_unlink(server.rdb_filename);
        }

        /* If RDB failed compatibility check, we did not load the new data set or flush our old data. */
        if (retval == RDB_INCOMPATIBLE) {
            serverLog(LL_NOTICE, "PRIMARY <-> REPLICA sync: Skipping flush, no new data was loaded.");
        } else {
            /* If disk-based RDB loading fails, remove the half-loaded dataset. */
            serverLog(LL_NOTICE, "PRIMARY <-> REPLICA sync: Discarding the loaded data");
            emptyData(-1, empty_db_flags, replicationEmptyDbCallback);
        }


        /* Note that there's no point in restarting the AOF on sync failure,
         * it'll be restarted when sync succeeds or replica promoted. */
        return C_ERR;
    }

    /* Cleanup. When aof-use-rdb-preamble is enabled and AOF is on, keep the
     * RDB file so it can be reused as the AOF base file, avoiding a redundant
     * bgrewriteaof that would produce an almost identical snapshot. */
    if (!(server.aof_enabled && server.aof_use_rdb_preamble) &&
        server.rdb_del_sync_files && allPersistenceDisabled()) {
        serverLog(LL_NOTICE, "Removing the RDB file obtained from "
                             "the primary. This replica has persistence "
                             "disabled");
        bg_unlink(server.rdb_filename);
    }

    zfree(server.repl_transfer_tmpfile);
    close(server.repl_transfer_fd);
    server.repl_transfer_fd = -1;
    server.repl_transfer_tmpfile = NULL;
    return C_OK;
}

/* Asynchronously read the SYNC payload we receive from a primary, parse it,
 * and load it directly to memory without going through the disk */
void replicaReceiveRDBFromPrimaryToMemory(connection *conn) {
    /* During full sync, the functions engine is freed right before loading
     * the RDB. To avoid this happening while a function is still running,
     * delay full sync processing until it finishes. */
    if (isInsideYieldingLongCommand()) return;

    char buf[PROTO_IOBUF_LEN];
    int ret;
    rdbSaveInfo rsi = RDB_SAVE_INFO_INIT;

    /* Static vars used to hold the EOF mark, and the last bytes received
     * from the server: when they match, we reached the end of the transfer. */
    static char eofmark[RDB_EOF_MARK_SIZE];
    static char lastbytes[RDB_EOF_MARK_SIZE];
    static int usemark = 0;

    /* If repl_transfer_size != -1 then we have already read the metadata
     * from the primary reply in a previous call to this handler. */
    if (server.repl_transfer_size != -1) goto read_from_socket;

    ret = tryReadBulkPayloadMetadata(conn, buf, eofmark, lastbytes, &usemark, &server.repl_transfer_size);
    /* If we got C_RETRY, then tryReadBulkPayloadMetadata will be re-attempted in the next call to this handler,
     * since server.repl_transfer_size is still -1. If we got C_OK, then server.repl_transfer_size is not -1, and we
     * will skip directly to the read-from-socket part. */
    if (ret == C_OK) {
        serverAssert(server.repl_transfer_size >= 0);
        return;
    } else if (ret == C_RETRY) {
        serverAssert(server.repl_transfer_size == -1);
        return;
    } else if (ret == C_ERR) {
        serverLog(LL_WARNING, "Failed to read sync metadata");
        cancelReplicationHandshake(1);
        return;
    }

read_from_socket:
    if (server.repl_transfer_size == 0) {
        serverLog(LL_NOTICE, "PRIMARY <-> REPLICA sync: receiving streamed RDB from primary with EOF to parser");
    } else {
        serverLog(LL_NOTICE, "PRIMARY <-> REPLICA sync: receiving %lld bytes from primary to parser", (long long)server.repl_transfer_size);
    }

    replicaBeforeLoadPrimaryRDB(conn, 1);
    if (replicaLoadPrimaryRDBFromSocket(conn, buf, eofmark, &usemark, &rsi) == C_ERR ||
        replicaCheckFullSyncOffsetFromRdb(&rsi) == C_ERR) {
        serverLog(LL_WARNING, "Failed to load RDB");
        cancelReplicationHandshake(1);
        return;
    }
    replicaAfterLoadPrimaryRDB(conn, &rsi, 0);
}

int tryReadBulkPayload(connection *conn, char *buf, int usemark, ssize_t *nread_out) {
    ssize_t readlen, nread;
    off_t left;

    if (usemark) {
        readlen = sizeof(buf[0]) * PROTO_IOBUF_LEN;
    } else {
        left = server.bio_repl_transfer_size - server.bio_repl_transfer_read;
        readlen = (left < (signed)(sizeof(buf[0]) * PROTO_IOBUF_LEN)) ? left : (signed)(sizeof(buf[0]) * PROTO_IOBUF_LEN);
    }

    nread = connRead(conn, buf, readlen);
    if (nread <= 0) {
        if (connGetState(conn) == CONN_STATE_CONNECTED) {
            /* equivalent to EAGAIN */
            memset(buf, 0, PROTO_IOBUF_LEN);
            return C_RETRY;
        }
        replicaBioSaveServerLog(LL_WARNING, "I/O error trying to sync with PRIMARY: %s",
                                (nread == -1) ? connGetLastError(conn) : "connection lost");
        return C_ERR;
    }

    server.bio_stat_net_repl_input_bytes += nread;
    *nread_out = nread;
    return C_OK;
}

/* Emit callback + context for the RDB transcoder: append transcoded bytes to the
 * temp file and track the file offset (which differs from the wire offset once
 * the codec changes). */
typedef struct {
    int fd;
    off_t written;
} replicaRDBDiskWriteCtx;

static int replicaRDBDiskWrite(void *ctx, const uint8_t *data, size_t len) {
    replicaRDBDiskWriteCtx *w = ctx;
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(w->fd, data + off, len - off);
        if (n <= 0) {
            if (n == -1 && errno == EINTR) continue;
            return C_ERR;
        }
        off += (size_t)n;
    }
    w->written += (off_t)len;
    return C_OK;
}

/* Receive the full-sync RDB payload from the primary and write it to the
 * temporary RDB file, used when the replica loads via disk rather than diskless
 * load. This always runs in a BIO thread with the connection in blocking mode;
 * on completion the main thread (watching server.replica_bio_disk_save_state)
 * renames the temp file to the RDB file and loads it.
 *
 * The payload is either size-prefixed ($<len>) or EOF-marked ($EOF:<mark>). It is
 * persisted through a transcoder so the file lands in the replica's own
 * rdbcompression codec regardless of the wire codec. */
void replicaReceiveRDBFromPrimaryToDisk(connection *conn, int is_dual_channel, compressionAlgo target_algo) {
    int usemark;
    char lastbytes[RDB_EOF_MARK_SIZE];
    size_t lastbytes_len = 0;
    char buf[PROTO_IOBUF_LEN];
    char eofmark[RDB_EOF_MARK_SIZE];
    ssize_t nread;
    off_t repl_transfer_last_fsync_off = 0;
    bool error = 0, eof_reached = 0;
    int ret = 0;
    replicaRDBDiskWriteCtx disk_write = {.fd = server.repl_transfer_fd, .written = 0};
    rdbTranscoder transcoder;
    rdbTranscoderInit(&transcoder, target_algo, server.rdb_checksum, replicaRDBDiskWrite, &disk_write);

    /* There is currently only a background thread implementation for replica disk-based sync */
    debugServerAssert(inBioThread());

    /* Put the socket in blocking mode to simplify RDB transfer.
     * We'll restore it when the RDB is received. */
    connBlock(conn);
    /* Bound this read with the short repl_syncio_timeout (as the other sync
     * replication reads do), not the large repl-timeout: the abort flag is only
     * checked between reads, so on a silent primary this stalls the main thread
     * in cancelReplicationHandshake() for at most repl_syncio_timeout. */
    connRecvTimeout(conn, server.repl_syncio_timeout * 1000);

    atomic_store_explicit(&server.replica_bio_disk_save_state, REPL_BIO_DISK_SAVE_STATE_IN_PROGRESS, memory_order_release);
    /* Loop until we can read the sync metadata or fail */
    do {
        if (server.replica_bio_abort_save) {
            replicaBioSaveServerLog(LL_WARNING, "Main thread asked to abort the save while Bio thread is reading the sync metadata");
            error = 1;
            goto done;
        }
        ret = tryReadBulkPayloadMetadata(conn, buf, eofmark, lastbytes, &usemark, &server.bio_repl_transfer_size);
        if (ret == C_ERR) {
            replicaBioSaveServerLog(LL_WARNING, "Error reading sync metadata");
            error = 1;
            goto done;
        }
    } while (ret == C_RETRY);
    debugServerAssert(ret == C_OK);

    if (server.bio_repl_transfer_size == 0) {
        /* 0 bytes means we don't know the size of the payload beforehand, we will read until we see EOF */
        replicaBioSaveServerLog(LL_NOTICE, "PRIMARY <-> REPLICA sync: receiving streamed RDB from primary with EOF to disk");
    } else {
        replicaBioSaveServerLog(LL_NOTICE, "PRIMARY <-> REPLICA sync: receiving %lld bytes from primary to disk", (long long)server.bio_repl_transfer_size);
    }

    /* Now read the actual sync data and save it to disk */
    do {
        if (server.replica_bio_abort_save) {
            replicaBioSaveServerLog(LL_WARNING, "Main thread asked to abort the save while Bio thread is reading the sync payload");
            error = 1;
            goto done;
        }

        ret = tryReadBulkPayload(conn, buf, usemark, &nread);
        if (ret == C_RETRY) {
            continue;
        } else if (ret == C_ERR) {
            replicaBioSaveServerLog(LL_WARNING, "Error reading sync payload");
            error = 1;
            goto done;
        }

        /* Update the last I/O time for the replication transfer (used in
         * order to detect timeouts during replication). */
        server.repl_transfer_lastio = server.unixtime;
        server.bio_repl_transfer_read += nread;

        /* Persist the received body through the transcoder. When a mark is used,
         * hold back the trailing RDB_EOF_MARK_SIZE bytes so the $EOF mark is never
         * persisted: feed only the bytes that scroll out of the trailing window and
         * keep the newest RDB_EOF_MARK_SIZE in lastbytes, which doubles as the EOF
         * detection window. Size-framed transfers carry no mark, so everything is fed. */
        if (!usemark) {
            rdbTranscoderWrite(&transcoder, buf, nread);
        } else {
            size_t total = lastbytes_len + (size_t)nread;
            if (total <= RDB_EOF_MARK_SIZE) {
                memcpy(lastbytes + lastbytes_len, buf, nread);
                lastbytes_len = total;
            } else {
                size_t emit = total - RDB_EOF_MARK_SIZE;
                size_t from_win = emit < lastbytes_len ? emit : lastbytes_len;
                size_t from_buf = emit - from_win;
                if (from_win) rdbTranscoderWrite(&transcoder, lastbytes, from_win);
                if (from_buf) rdbTranscoderWrite(&transcoder, buf, from_buf);
                size_t rem = lastbytes_len - from_win;
                if (rem) memmove(lastbytes, lastbytes + from_win, rem);
                memcpy(lastbytes + rem, buf + from_buf, (size_t)nread - from_buf);
                lastbytes_len = RDB_EOF_MARK_SIZE;
            }
            /* A partial window can't be the mark, so gate on a full window. */
            eof_reached = lastbytes_len == RDB_EOF_MARK_SIZE && memcmp(lastbytes, eofmark, RDB_EOF_MARK_SIZE) == 0;
        }
        /* Transcoder errors are sticky, so one check after the feed suffices. */
        if (transcoder.failed) {
            replicaBioSaveServerLog(LL_WARNING,
                                    "Error writing the received RDB to the DB dump file "
                                    "needed for PRIMARY <-> REPLICA synchronization");
            error = 1;
            goto done;
        }

        /* Sync data on disk from time to time; otherwise, at the end of the
         * transfer we may suffer a big delay as the memory buffers are copied
         * into the actual disk. Keyed on the file offset, which the transcoder
         * advances (it differs from the wire offset once the codec changes). */
        if (disk_write.written >= repl_transfer_last_fsync_off + REPL_MAX_WRITTEN_BEFORE_FSYNC) {
            off_t sync_size = disk_write.written - repl_transfer_last_fsync_off;
            rdb_fsync_range(server.repl_transfer_fd, repl_transfer_last_fsync_off, sync_size);
            repl_transfer_last_fsync_off += sync_size;
        }

        /* Check if the transfer is now complete */
        if (!usemark) {
            if (server.bio_repl_transfer_read == server.bio_repl_transfer_size) eof_reached = 1;
        }
    } while (!eof_reached);

    /* Finalize the on-disk stream: close the codec frame or write the recomputed
     * plaintext CRC64 trailer. The held-back bytes (the $EOF mark) are dropped. */
    if (rdbTranscoderFinish(&transcoder) == C_ERR) {
        replicaBioSaveServerLog(LL_WARNING, "Error finalizing the received RDB on disk during PRIMARY <-> REPLICA sync");
        error = 1;
    } else if (disk_write.written > repl_transfer_last_fsync_off) {
        rdb_fsync_range(server.repl_transfer_fd, repl_transfer_last_fsync_off,
                        disk_write.written - repl_transfer_last_fsync_off);
    }

done:
    rdbTranscoderFree(&transcoder);
    /* Restore the socket to the original state to continue
     * with normal replication. */
    connNonBlock(conn);
    connRecvTimeout(conn, 0);

    /* We will not use the primary's connection any more, it is now safe to restore the main thread's access to it */
    if (is_dual_channel) {
        server.repl_rdb_transfer_s = conn;
    } else {
        server.repl_transfer_s = conn;
    }

    /* Handle completion */
    if (error) {
        replicaBioSaveServerLog(LL_WARNING, "Error downloading RDB");
        atomic_store_explicit(&server.replica_bio_disk_save_state, REPL_BIO_DISK_SAVE_STATE_FAIL, memory_order_release);
    } else {
        replicaBioSaveServerLog(LL_NOTICE, "Done downloading RDB");
        atomic_store_explicit(&server.replica_bio_disk_save_state, REPL_BIO_DISK_SAVE_STATE_FINISHED, memory_order_release);
    }
}

sds receiveSynchronousResponse(connection *conn) {
    char buf[256];
    /* Read the reply from the server. */
    if (connSyncReadLine(conn, buf, sizeof(buf), server.repl_syncio_timeout * 1000) == -1) {
        serverLog(LL_WARNING, "Failed to read response from the server: %s", connGetLastError(conn));
        return NULL;
    }
    server.repl_transfer_lastio = server.unixtime;
    return sdsnew(buf);
}

/* Send a pre-formatted multi-bulk command to the connection. */
sds sendCommandRaw(connection *conn, sds cmd) {
    if (connSyncWrite(conn, cmd, sdslen(cmd), server.repl_syncio_timeout * 1000) == -1) {
        return sdscatprintf(sdsempty(), "-Writing to master: %s", connGetLastError(conn));
    }
    return NULL;
}

/* Compose a multi-bulk command and send it to the connection.
 * Used to send AUTH and REPLCONF commands to the primary before starting the
 * replication.
 *
 * Takes a list of char* arguments, terminated by a NULL argument.
 *
 * The command returns an sds string representing the result of the
 * operation. On error the first byte is a "-".
 */
sds sendCommand(connection *conn, ...) {
    va_list ap;
    sds cmd = sdsempty();
    sds cmdargs = sdsempty();
    size_t argslen = 0;
    char *arg;

    /* Create the command to send to the primary, we use binary
     * protocol to make sure correct arguments are sent. This function
     * is not safe for all binary data. */
    va_start(ap, conn);
    while (1) {
        arg = va_arg(ap, char *);
        if (arg == NULL) break;
        cmdargs = sdscatprintf(cmdargs, "$%zu\r\n%s\r\n", strlen(arg), arg);
        argslen++;
    }

    cmd = sdscatprintf(cmd, "*%zu\r\n", argslen);
    cmd = sdscatsds(cmd, cmdargs);
    sdsfree(cmdargs);

    va_end(ap);
    sds err = sendCommandRaw(conn, cmd);
    sdsfree(cmd);
    if (err) return err;
    return NULL;
}

/* Compose a multi-bulk command and send it to the connection.
 * Used to send AUTH and REPLCONF commands to the primary before starting the
 * replication.
 *
 * argv_lens is optional, when NULL, strlen is used.
 *
 * The command returns an sds string representing the result of the
 * operation. On error the first byte is a "-".
 */
sds sendCommandArgv(connection *conn, int argc, char **argv, size_t *argv_lens) {
    sds cmd = sdsempty();
    char *arg;
    int i;

    /* Create the command to send to the primary. */
    cmd = sdscatfmt(cmd, "*%i\r\n", argc);
    for (i = 0; i < argc; i++) {
        int len;
        arg = argv[i];
        len = argv_lens ? argv_lens[i] : strlen(arg);
        cmd = sdscatfmt(cmd, "$%i\r\n", len);
        cmd = sdscatlen(cmd, arg, len);
        cmd = sdscatlen(cmd, "\r\n", 2);
    }
    sds err = sendCommandRaw(conn, cmd);
    sdsfree(cmd);
    if (err) return err;
    return NULL;
}

/* Replication: Replica side.
 * Returns an sds represent this replica port to be used by the primary (mostly
 * for logs) */
sds getReplicaPortString(void) {
    long long replica_port;
    if (server.replica_announce_port) {
        replica_port = server.replica_announce_port;
    } else if (server.tls_replication && server.tls_port) {
        replica_port = server.tls_port;
    } else {
        replica_port = server.port;
    }
    return sdsfromlonglong(replica_port);
}

/* Replication: Replica side.
 * Free replica's local replication buffer */
void freePendingReplDataBuf(void) {
    if (server.pending_repl_data.blocks) freePendingReplDataBufAsync(server.pending_repl_data.blocks);
    server.pending_repl_data.blocks = NULL;
    server.pending_repl_data.mem = 0;
    server.pending_repl_data.len = 0;
}

void receiveRDBinBioThread(bool is_dual_channel) {
    serverLog(LL_NOTICE, "Replica main thread creating Bio thread to save RDB to disk");
    connection *conn;
    /* Thread safety: revoke the main thread's access to the connection while the Bio thread uses it.
     * We'll restore it once the Bio thread terminates */
    if (is_dual_channel) {
        conn = server.repl_rdb_transfer_s;
        server.repl_rdb_transfer_s = NULL;
    } else {
        conn = server.repl_transfer_s;
        server.repl_transfer_s = NULL;
    }
    connSetReadHandler(conn, NULL);
    /* Resolve the on-disk target codec now, on the main thread, so a runtime
     * CONFIG SET rdbcompression cannot retarget an already-started transfer. */
    bioCreateSaveRDBToDiskJob(conn, is_dual_channel, rdbStreamCompressionAlgorithm());
}

void receiveRDBinBioThreadSingleChannel(connection *conn) {
    UNUSED(conn);
    receiveRDBinBioThread(0);
}

void receiveRDBinBioThreadDualChannel(connection *conn) {
    UNUSED(conn);
    receiveRDBinBioThread(1);
}

/* Replication: Replica side.
 * Upon dual-channel sync failure, close rdb-connection, reset repl-state, reset
 * provisional primary struct, and free local replication buffer. */
void replicationAbortDualChannelSyncTransfer(void) {
    serverAssert(server.repl_rdb_channel_state != REPL_DUAL_CHANNEL_STATE_NONE);
    dualChannelServerLog(LL_NOTICE, "Aborting dual channel sync");
    if (server.repl_rdb_transfer_s) {
        connClose(server.repl_rdb_transfer_s);
        server.repl_rdb_transfer_s = NULL;
    }
    cleanupTransferResources();
    server.repl_rdb_channel_state = REPL_DUAL_CHANNEL_STATE_NONE;
    server.repl_provisional_primary.read_reploff = 0;
    server.repl_provisional_primary.reploff = 0;
    server.repl_provisional_primary.conn = NULL;
    server.repl_provisional_primary.dbid = -1;
    server.rdb_client_id = -1;
    server.repl_full_sync_start_time = 0;
    freePendingReplDataBuf();
    return;
}

/* ---------------------------------------------------------------------------
 * Replication: Replica side.
 * Sync-from-replica: chain approach (P->S->N), where
 *   P = the cluster primary,
 *   S = an in-sync replica of P serving as the temporary sync source,
 *   N = this node, the newly joining replica.
 *
 * Instead of a separate side-channel, N does standard replication from S.
 * S does BGSAVE, sends RDB, and forwards P's stream.
 * After N reaches steady state with S, it switches to P via partial resync.
 * S's replid is P's replid, so P recognizes the PSYNC.
 * --------------------------------------------------------------------------- */

static void replicationClearSyncFromReplicaState(void) {
    server.cluster_syncing_from_replica = false;
    server.cluster_sync_from_replica_initial_offset = -1;
    server.cluster_sync_from_replica_target_offset = -1;
    server.cluster_sync_from_replica_target_time = 0;
}

/* Forget a transient sync from a replica without redirecting primary_host. For
 * callers that supersede the replica target themselves: a topology change
 * establishes a new primary via replicationSetPrimary(), and a promotion
 * tears replication down via replicationUnsetPrimary(). Unlike
 * replicationAbortSyncFromReplica() this cannot fail, since no fallback target
 * is needed. Callers log the reason for the discard. */
void replicationDiscardSyncFromReplica(void) {
    replicationClearSyncFromReplicaState();
}

/* Cancel an in-progress sync from a replica and redirect primary_host back to the
 * primary in the cluster topology. Safe if no sync from a replica is active.
 *
 * Returns C_ERR without changing any state when the cluster topology has no
 * primary for this node: there is nothing to fall back to, so the replica
 * remains the replication target and the guard flag stays set. INFO and the
 * failover checks key off that flag, so it must keep reflecting that the node
 * still depends on that replica. Reconnects in that state fail the handshake,
 * which needs the primary's name, and retry until gossip provides a primary.
 * Callers that need a different target must establish it themselves (see
 * clusterSetPrimary()), and replicationUnsetPrimary() discards the state. */
static int replicationAbortSyncFromReplica(void) {
    if (!server.cluster_syncing_from_replica) return C_OK;

    clusterNode *pn = NULL;
    if (server.cluster_enabled && server.cluster)
        pn = server.cluster->myself->replicaof;
    if (pn == NULL) {
        serverLog(LL_WARNING,
                  "Sync-from-replica: cannot fall back because no cluster primary is known, "
                  "keeping the replica as replication target");
        return C_ERR;
    }

    serverLog(LL_NOTICE,
              "Sync-from-replica: aborting the sync, falling back to primary");
    replicationClearSyncFromReplicaState();
    sdsfree(server.primary_host);
    server.primary_host = sdsnew(pn->ip);
    server.primary_port = getNodeDefaultReplicationPort(pn);
    return C_OK;
}

/* Start a sync from a replica: replace the connection to the primary, which
 * replicationSetPrimary() just started, with a transient connection to the
 * replica at ip:port. When that connection cannot be started, fall back to
 * the primary right away. */
void replicationStartSyncFromReplica(char *ip, int port) {
    cancelReplicationHandshake(0);
    sdsfree(server.primary_host);
    server.primary_host = sdsnew(ip);
    server.primary_port = port;
    /* Set the state after cancelReplicationHandshake(), which clears it. */
    server.cluster_syncing_from_replica = true;
    server.cluster_sync_from_replica_initial_offset = -1;
    server.cluster_sync_from_replica_target_offset = -1;
    server.cluster_sync_from_replica_target_time = 0;
    serverLog(LL_NOTICE, "Sync-from-replica: redirecting replication to replica %s:%d", ip, port);
    if (connectWithPrimary() == C_OK) return;

    serverLog(LL_WARNING, "Sync-from-replica: failed to connect to replica, falling back to primary");
    if (replicationAbortSyncFromReplica() == C_OK && server.primary_host && connectWithPrimary() == C_ERR) {
        serverLog(LL_WARNING, "Sync-from-replica: failed to connect to primary after the fallback");
    }
}

/* After loading S's RDB, flush ACK so S can stream commands queued during
 * the transfer. With I/O threads enabled, readQueryFromClient() can enqueue
 * the read; the switch to P runs after the main thread applies S's stream.
 *
 * Dual-channel replication can complete from either the RDB-load callback or
 * the main PSYNC channel. Keep this helper idempotent so both paths can call it
 * once the primary client is available. */
static void replicationArmSwitchToPrimaryAfterSyncFromReplica(void) {
    if (!server.cluster_syncing_from_replica || !server.cluster_enabled ||
        server.primary == NULL || server.cluster_sync_from_replica_initial_offset != -1)
        return;

    server.cluster_sync_from_replica_initial_offset = server.primary->repl_data->reploff;
    /* Freeze the catch-up target once, at arm time. Chasing a live offset
     * would move the goalpost on every write and under sustained traffic the
     * switch would never fire. The target is a lower bound: after reaching it
     * N also waits until it has read all that S sent, see
     * replicationMaybeSwitchToPrimaryAfterSyncFromReplica(). */
    server.cluster_sync_from_replica_target_offset = server.cluster_sync_from_replica_initial_offset;
    clusterNode *pn = server.cluster->myself->replicaof;
    if (pn && pn->repl_offset > server.cluster_sync_from_replica_target_offset) {
        server.cluster_sync_from_replica_target_offset = pn->repl_offset;
    }
    if (clientHasPendingReplies(server.primary) &&
        writeToClient(server.primary) == C_ERR) {
        replicationAbortSyncFromReplica();
        return;
    }
    readQueryFromClient(server.primary->conn);
}

static bool primaryAtAppliedCommandBoundary(client *c) {
    if (c == NULL || c->flag.close_asap || c->flag.blocked) return false;
    /* Queued commands or a parsed command mean S still has post-RDB stream
     * data pending on N. Unread query buffer bytes are past reploff and can be
     * replayed by PSYNC from the real primary. */
    if (c->cmd_queue.off < c->cmd_queue.len) return false;
    if (c->argc != 0 || c->flag.pending_command) return false;
    return true;
}

/* True when N has read everything S sent so far: nothing waits in the socket,
 * in the connection layer (TLS keeps decrypted data) or in the stream decoder.
 * The size of the last read cannot tell, since a TLS read returns one record
 * at a time. */
static bool primaryStreamDrained(client *c) {
    if (server.repl_stream_reader && replStreamHasPendingDecode()) return false;
    if (connTypeHasPendingData()) return false;
    return aeWait(c->conn->fd, AE_READABLE, 0) == 0;
}

/* Switch from S to P after N has applied S's post-RDB stream at a command
 * boundary. */
void replicationMaybeSwitchToPrimaryAfterSyncFromReplica(void) {
    if (!server.cluster_syncing_from_replica || !server.cluster_enabled ||
        server.primary == NULL)
        return;

    long long applied_offset = server.primary->repl_data->reploff;
    if (server.cluster_sync_from_replica_initial_offset == -1 ||
        applied_offset <= server.cluster_sync_from_replica_initial_offset)
        return;

    clusterNode *pn = server.cluster->myself->replicaof;
    if (pn == NULL) {
        /* No topology primary to switch to. Keep the sync-from-replica state (and
         * with it the failover guard and INFO reporting) since N is still
         * replicating from S; retry once gossip provides a primary. Limit
         * logging rate to 1 line per second since this runs after every
         * primary-client read. */
        static time_t lastlog_time = 0;
        if (server.unixtime - lastlog_time > 0) {
            lastlog_time = server.unixtime;
            serverLog(LL_WARNING,
                      "Sync-from-replica: no primary in cluster topology, staying connected to replica");
        }
        return;
    }

    /* replicationCron() can reach here while an I/O thread owns the primary
     * client's input buffers, so only inspect and cache the client when idle. */
    if (server.primary->io_read_state != CLIENT_IDLE ||
        server.primary->io_write_state != CLIENT_IDLE)
        return;
    if (applied_offset < server.cluster_sync_from_replica_target_offset) return;
    if (!primaryAtAppliedCommandBoundary(server.primary)) return;

    /* The target is P's offset as last seen in gossip when the snapshot was
     * loaded. P kept writing since, and what N has not applied at the switch
     * must still be in P's backlog. So also wait until N has read all that S
     * sent. S follows P closely, so the backlog then only has to cover the
     * reconnect.
     *
     * This does not chase an offset. A replica that keeps up empties its
     * socket all the time, also under sustained traffic. One that does not
     * keep up would wait forever, so it switches anyway after repl-timeout. */
    if (server.cluster_sync_from_replica_target_time == 0) server.cluster_sync_from_replica_target_time = server.unixtime;
    if (primaryStreamDrained(server.primary)) {
        serverLog(LL_NOTICE,
                  "Sync-from-replica: replica stream drained (replid=%s offset=%lld), "
                  "switching to primary %.40s",
                  server.replid, applied_offset, pn->name);
    } else if (server.unixtime - server.cluster_sync_from_replica_target_time > server.repl_timeout) {
        serverLog(LL_NOTICE,
                  "Sync-from-replica: replica stream not drained after %d seconds (replid=%s offset=%lld), "
                  "switching to primary %.40s",
                  server.repl_timeout, server.replid, applied_offset, pn->name);
    } else {
        return;
    }
    replicationClearSyncFromReplicaState();
    /* Set primary_host before caching; replicationCachePrimary() reconnects
     * through replicationHandlePrimaryDisconnection(). */
    sdsfree(server.primary_host);
    server.primary_host = sdsnew(pn->ip);
    server.primary_port = getNodeDefaultReplicationPort(pn);
    /* replicationCachePrimary() unlinks the current server.primary client and
     * reconnects through replicationHandlePrimaryDisconnection(); callers must
     * not access that client after this helper returns. */
    replicationCachePrimary(server.primary);
}

/* Replication: Primary side.
 * Send current replication offset to replica. Use the following structure:
 * $ENDOFF:<repl-offset> <primary-repl-id> <current-db-id> <client-id>
 *
 * dbid is the DB the replication stream is in at the snapshot offset, the same
 * value saved as repl-stream-db in the RDB. server.replicas_eldb can't be used:
 * it was already reset to -1 for the full sync, and a replica serving this sync
 * proxies its primary's stream without emitting a new SELECT. */
int sendCurrentOffsetToReplica(client *replica, int dbid) {
    char buf[128];
    int buflen;
    buflen = snprintf(buf, sizeof(buf), "$ENDOFF:%lld %s %d %llu\r\n", server.primary_repl_offset, server.replid,
                      dbid, (long long unsigned int)replica->id);
    dualChannelServerLog(LL_NOTICE, "Sending to replica %s RDB end offset %lld and client-id %llu",
                         replicationGetReplicaName(replica), server.primary_repl_offset,
                         (long long unsigned int)replica->id);
    if (connSyncWrite(replica->conn, buf, buflen, server.repl_syncio_timeout * 1000) != buflen) {
        freeClientAsync(replica);
        return C_ERR;
    }
    return C_OK;
}

sds replicationSendAuth(connection *conn, const char *user, size_t user_len, const char *pass, size_t pass_len) {
    char *args[] = {"AUTH", NULL, NULL};
    size_t lens[] = {4, 0, 0};
    int argc = 1;
    if (user) {
        args[argc] = (char *)user;
        lens[argc] = user_len;
        argc++;
    }
    args[argc] = (char *)pass;
    lens[argc] = pass_len;
    argc++;
    return sendCommandArgv(conn, argc, args, lens);
}

robj *generateSelectCommand(int dictid) {
    /* For a few DBs we have pre-computed SELECT command. */
    if (dictid >= 0 && dictid < PROTO_SHARED_SELECT_CMDS) {
        return shared.select[dictid];
    }
    char llstr[LONG_STR_SIZE];
    int dictid_len;
    dictid_len = ll2string(llstr, sizeof(llstr), dictid);
    return createObject(
        OBJ_STRING, sdscatfmt(sdsempty(), "*2\r\n$6\r\nSELECT\r\n$%i\r\n%s\r\n", dictid_len, llstr));
}

static int dualChannelReplHandleHandshake(connection *conn, sds *err) {
    dualChannelServerLog(LL_DEBUG, "Received first reply from primary using rdb connection.");
    /* AUTH with the primary if required. */
    if (server.primary_auth) {
        const char *user = server.primary_user;
        size_t user_len = user ? strlen(user) : 0;
        *err = replicationSendAuth(conn, user, user_len, server.primary_auth, sdslen(server.primary_auth));
        if (*err) {
            dualChannelServerLog(LL_WARNING, "Sending command to primary in dual channel replication handshake: %s", *err);
            return C_ERR;
        }
    }
    /* Send replica listening port to primary for clarification */
    sds portstr = getReplicaPortString();
    /* Also inform the primary of our version and advertise accepted codecs. */
    char *argv[17] = {"REPLCONF", "capa", "eof", "rdb-only", "1", "rdb-channel", "1", "listening-port", portstr,
                      "version", VALKEY_VERSION, NULL, NULL, NULL, NULL};
    size_t lens[17];
    int argc = 11;
    for (int i = 0; i < argc; i++) {
        lens[i] = strlen(argv[i]);
    }
    argc = appendReplCompressionCapabilities(argv, lens, sizeof(argv) / sizeof(*argv), argc,
                                             replCompressionAlgorithm());
    if (server.cluster_syncing_from_replica) {
        if (server.cluster->myself->replicaof == NULL) {
            sdsfree(portstr);
            *err = sdsnew("Sync-from-replica: no cluster primary known for the handshake");
            return C_ERR;
        }
        argv[argc] = "sync-from-replica";
        lens[argc++] = strlen("sync-from-replica");
        argv[argc] = server.cluster->myself->replicaof->name;
        lens[argc++] = CLUSTER_NAMELEN;
    }
    *err = sendCommandArgv(conn, argc, argv, lens);
    sdsfree(portstr);
    if (*err) {
        dualChannelServerLog(LL_WARNING, "Sending command to primary in dual channel replication handshake: %s", *err);
        return C_ERR;
    }

    if (server.replica_announce_ip) {
        *err = sendCommand(conn, "REPLCONF", "ip-address", server.replica_announce_ip, NULL);
        if (*err) {
            dualChannelServerLog(LL_WARNING, "Sending command to primary in dual channel replication handshake: %s", *err);
            return C_ERR;
        }
    }

    if (connSetReadHandler(conn, dualChannelFullSyncWithPrimary) == C_ERR) {
        char conninfo[CONN_INFO_LEN];
        dualChannelServerLog(LL_WARNING, "Can't create readable event for SYNC: %s (%s)", strerror(errno),
                             connGetInfo(conn, conninfo, sizeof(conninfo)));
        return C_ERR;
    }
    return C_OK;
}

static int dualChannelReplHandleAuthReply(connection *conn, sds *err) {
    *err = receiveSynchronousResponse(conn);
    if (*err == NULL) {
        dualChannelServerLog(LL_WARNING, "Primary did not respond to auth command during SYNC handshake");
        return C_ERR;
    }
    if ((*err)[0] == '-') {
        dualChannelServerLog(LL_WARNING, "Unable to AUTH to Primary: %s", *err);
        return C_ERR;
    }
    server.repl_rdb_channel_state = REPL_DUAL_CHANNEL_RECEIVE_REPLCONF_REPLY;
    return C_OK;
}

static int dualChannelReplHandleReplconfReply(connection *conn, sds *err) {
    *err = receiveSynchronousResponse(conn);
    if (*err == NULL) {
        dualChannelServerLog(LL_WARNING, "Primary did not respond to replconf command during SYNC handshake");
        return C_ERR;
    }

    if (*err[0] == '-') {
        dualChannelServerLog(LL_NOTICE, "Server does not support sync with offset, dual channel sync approach cannot be used: %s",
                             *err);
        return C_ERR;
    }

    /* If replica-announce-ip is configured, we sent an additional REPLCONF ip-address command
     * and need to read its response as well. */
    if (server.replica_announce_ip) {
        sdsfree(*err);
        *err = receiveSynchronousResponse(conn);
        if (*err == NULL) {
            dualChannelServerLog(LL_WARNING, "Primary did not respond to REPLCONF ip-address command during SYNC handshake");
            return C_ERR;
        }
        if ((*err)[0] == '-') {
            dualChannelServerLog(LL_WARNING, "Primary rejected REPLCONF ip-address: %s", *err);
            return C_ERR;
        }
    }

    if (connSyncWrite(conn, "SYNC\r\n", 6, server.repl_syncio_timeout * 1000) == -1) {
        dualChannelServerLog(LL_WARNING, "I/O error writing to Primary: %s", connGetLastError(conn));
        return C_ERR;
    }
    return C_OK;
}

static int dualChannelReplHandleEndOffsetResponse(connection *conn, sds *err) {
    uint64_t rdb_client_id;
    *err = receiveSynchronousResponse(conn);
    if (*err == NULL) {
        return C_ERR;
    }
    if (*err[0] == '\0') {
        /* Retry again later */
        dualChannelServerLog(LL_DEBUG, "Received empty $ENDOFF response");
        return C_RETRY;
    }
    long long reploffset;
    char primary_replid[CONFIG_RUN_ID_SIZE + 1];
    int dbid;
    /* Parse end offset response */
    char *endoff_format = "$ENDOFF:%lld %40s %d %llu";
    if (sscanf(*err, endoff_format, &reploffset, primary_replid, &dbid, &rdb_client_id) != 4) {
        dualChannelServerLog(LL_WARNING, "Received unexpected $ENDOFF response: %s", *err);
        return C_ERR;
    }
    server.rdb_client_id = rdb_client_id;
    server.primary_initial_offset = reploffset;

    /* Initiate repl_provisional_primary to act as this replica temp primary until RDB is loaded */
    server.repl_provisional_primary.conn = server.repl_transfer_s;
    memcpy(server.repl_provisional_primary.replid, primary_replid, sizeof(server.repl_provisional_primary.replid));
    server.repl_provisional_primary.reploff = reploffset;
    server.repl_provisional_primary.read_reploff = reploffset;
    server.repl_provisional_primary.dbid = dbid;

    /* Now that we have the snapshot end-offset, we can ask for psync from that offset. Prepare the
     * main connection accordingly.*/
    server.repl_transfer_s->state = CONN_STATE_CONNECTED;
    server.repl_state = REPL_STATE_SEND_HANDSHAKE;
    serverAssert(connSetReadHandler(server.repl_transfer_s, dualChannelSetupMainConnForPsync) != C_ERR);
    dualChannelSetupMainConnForPsync(server.repl_transfer_s);
    if (server.repl_rdb_channel_state == REPL_DUAL_CHANNEL_STATE_NONE) {
        /* The main channel setup already aborted the whole sync. C_ERR would abort it again and assert. */
        return C_RETRY;
    }

    /* As the next block we will receive using this connection is the rdb, we need to prepare
     * the connection accordingly */
    server.repl_transfer_size = -1;
    server.repl_transfer_read = 0;
    server.repl_transfer_last_fsync_off = 0;
    server.repl_transfer_lastio = server.unixtime;
    server.bio_repl_transfer_size = -1;
    server.bio_repl_transfer_read = 0;
    if (!useDisklessLoad()) {
        /* Only create the Bio thread once the first piece of data is sent by the primary */
        serverAssert(connSetReadHandler(server.repl_rdb_transfer_s, receiveRDBinBioThreadDualChannel) != C_ERR);
    } else {
        serverAssert(connSetReadHandler(server.repl_rdb_transfer_s, replicaReceiveRDBFromPrimaryToMemory) != C_ERR);
    }

    return C_OK;
}

/* Replication: Replica side.
 * This connection handler is used to initialize the RDB connection (dual-channel-replication).
 * Once a replica with dual-channel-replication enabled, denied from PSYNC with its primary,
 * dualChannelFullSyncWithPrimary begins its role. The connection handler prepares server.repl_rdb_transfer_s
 * for a rdb stream, and server.repl_transfer_s for incremental replication data stream. */
static void dualChannelFullSyncWithPrimary(connection *conn) {
    char *err = NULL;
    int ret = 0;
    serverAssert(conn == server.repl_rdb_transfer_s);
    /* If this event fired after the user turned the instance into a primary
     * with REPLICAOF NO ONE we must just return ASAP. */
    if (server.repl_state == REPL_STATE_NONE) {
        goto error;
    }
    /* Check for errors in the socket: after a non blocking connect() we
     * may find that the socket is in error state. */
    if (connGetState(conn) != CONN_STATE_CONNECTED) {
        dualChannelServerLog(LL_WARNING, "Error condition on socket for dual channel replication: %s",
                             connGetLastError(conn));
        goto error;
    }
    switch (server.repl_rdb_channel_state) {
    case REPL_DUAL_CHANNEL_SEND_HANDSHAKE:
        ret = dualChannelReplHandleHandshake(conn, &err);
        if (ret == C_OK) server.repl_rdb_channel_state = REPL_DUAL_CHANNEL_RECEIVE_AUTH_REPLY;
        break;
    case REPL_DUAL_CHANNEL_RECEIVE_AUTH_REPLY:
        if (server.primary_auth) {
            ret = dualChannelReplHandleAuthReply(conn, &err);
            if (ret == C_OK) server.repl_rdb_channel_state = REPL_DUAL_CHANNEL_RECEIVE_REPLCONF_REPLY;
            /* Wait for next bulk before trying to read replconf reply. */
            break;
        }
        server.repl_rdb_channel_state = REPL_DUAL_CHANNEL_RECEIVE_REPLCONF_REPLY;
        /* fall through */
    case REPL_DUAL_CHANNEL_RECEIVE_REPLCONF_REPLY:
        ret = dualChannelReplHandleReplconfReply(conn, &err);
        if (ret == C_OK) server.repl_rdb_channel_state = REPL_DUAL_CHANNEL_RECEIVE_ENDOFF;
        break;
    case REPL_DUAL_CHANNEL_RECEIVE_ENDOFF:
        ret = dualChannelReplHandleEndOffsetResponse(conn, &err);
        if (ret == C_OK) server.repl_rdb_channel_state = REPL_DUAL_CHANNEL_RDB_LOAD;
        break;
    default:
        serverPanic("Unexpected dual replication state: %d", server.repl_rdb_channel_state);
    }
    if (ret == C_ERR) goto error;
    sdsfree(err);
    return;

error:
    if (err) {
        serverLog(LL_WARNING, "Dual channel sync failed with error %s", err);
        sdsfree(err);
    }
    if (server.repl_transfer_s) {
        connClose(server.repl_transfer_s);
        server.repl_transfer_s = NULL;
    }
    replicationAbortDualChannelSyncTransfer();
    server.repl_state = REPL_STATE_CONNECT;
}

/* Replication: Replica side.
 * Initialize server.pending_repl_data infrastructure, we will allocate the buffer
 * itself once we need it */
void replDataBufInit(void) {
    serverAssert(server.pending_repl_data.blocks == NULL);
    server.pending_repl_data.mem = 0;
    server.pending_repl_data.len = 0;
    server.pending_repl_data.peak = 0;
    server.pending_repl_data.blocks = listCreate();
    server.pending_repl_data.blocks->free = zfree;
}

/* Replication: Replica side.
 * Track the local repl-data buffer streaming progress and serve clients from time to time */
void replStreamProgressCallback(size_t offset, size_t length, time_t *last_progress_callback) {
    time_t now = mstime();
    if (server.loading_process_events_interval_bytes &&
        ((offset + length) / server.loading_process_events_interval_bytes >
         offset / server.loading_process_events_interval_bytes) &&
        (now - *last_progress_callback > server.loading_process_events_interval_ms)) {
        replicationSendNewlineToPrimary();
        processEventsWhileBlocked();
        *last_progress_callback = now;
    }
}

/* Link list block, used by replDataBuf during dual-channel-replication to store
 * replication data */
typedef struct replDataBufBlock {
    size_t size, used;
    char buf[];
} replDataBufBlock;

/* Replication: Replica side.
 * Reads replication data from primary into specified repl buffer block */
int readIntoReplDataBlock(connection *conn, replDataBufBlock *data_block, size_t read) {
    int nread = connRead(conn, data_block->buf + data_block->used, read);
    if (nread <= 0) {
        if (nread == 0 || connGetState(conn) != CONN_STATE_CONNECTED) {
            dualChannelServerLog(LL_WARNING, "Provisional primary closed connection");
            /* Abort the ongoing RDB load, from socket or disk. The loader treats
             * this as a cancelled sync, not as a corrupt RDB. */
            if (server.loading_rio) rioCloseASAP(server.loading_rio);
            cancelReplicationHandshake(1);
        }
        return C_ERR;
    }
    data_block->used += nread;
    server.stat_total_reads_processed++;
    return read - nread;
}

/* Replication: Replica side.
 * Read handler for buffering incoming repl data during RDB download/loading. */
void bufferReplData(connection *conn) {
    size_t readlen = PROTO_IOBUF_LEN;
    int remaining_bytes = 0;

    while (readlen > 0) {
        listNode *ln = listLast(server.pending_repl_data.blocks);
        replDataBufBlock *tail = ln ? listNodeValue(ln) : NULL;

        /* Append to tail string when possible */
        if (tail && tail->used < tail->size) {
            size_t avail = tail->size - tail->used;
            remaining_bytes = min(readlen, avail);
            readlen -= remaining_bytes;
            remaining_bytes = readIntoReplDataBlock(conn, tail, remaining_bytes);
        }
        if (readlen && remaining_bytes == 0) {
            if (server.client_obuf_limits[CLIENT_TYPE_REPLICA].hard_limit_bytes &&
                server.pending_repl_data.len > server.client_obuf_limits[CLIENT_TYPE_REPLICA].hard_limit_bytes) {
                dualChannelServerLog(LL_NOTICE,
                                     "Replication buffer limit reached (%llu bytes), stopping buffering. "
                                     "Further accumulation will occur on primary side.",
                                     server.client_obuf_limits[CLIENT_TYPE_REPLICA].hard_limit_bytes);
                /* Stop accumulating primary commands. */
                connSetReadHandler(conn, NULL);
                break;
            }
            /* Create a new node, make sure it is allocated to at least PROTO_REPLY_CHUNK_BYTES.
             * Use the same upper boundary as the shared replication buffer (feedReplicationBuffer),
             * as they share the same purpose */
            size_t usable_size;
            size_t limit = max((size_t)server.repl_backlog_size / 16, (size_t)PROTO_REPLY_CHUNK_BYTES);
            size_t size = min(max(readlen, (size_t)PROTO_REPLY_CHUNK_BYTES), limit);
            tail = zmalloc_usable(size + sizeof(replDataBufBlock), &usable_size);
            tail->size = usable_size - sizeof(replDataBufBlock);
            tail->used = 0;
            listAddNodeTail(server.pending_repl_data.blocks, tail);
            server.pending_repl_data.mem += (usable_size + sizeof(listNode));
            server.pending_repl_data.len += tail->size;
            /* Update buffer's peak */
            if (server.pending_repl_data.peak < server.pending_repl_data.len)
                server.pending_repl_data.peak = server.pending_repl_data.len;

            remaining_bytes = min(readlen, tail->size);
            readlen -= remaining_bytes;
            remaining_bytes = readIntoReplDataBlock(conn, tail, remaining_bytes);
        }
        if (remaining_bytes > 0) {
            /* Stop reading in case we read less than we anticipated */
            break;
        }
        if (remaining_bytes == C_ERR) {
            return;
        }
    }
}

/* Replication: Replica side.
 * While the local buffer is streamed into the DB the primary client has no
 * read handler, so a dropped connection is only noticed when the progress
 * callback's write to it fails. When that happens the rest of the buffer is
 * discarded and the sync is aborted, the same way the transfer is aborted when
 * the main channel is lost while buffering (see readIntoReplDataBlock). The
 * replica can't complete or acknowledge the sync without the link, and it
 * resyncs once it reconnects. */
static int primaryConnBrokenWhileStreaming(client *c) {
    if (!c->conn || connGetState(c->conn) == CONN_STATE_CONNECTED) return 0;
    dualChannelServerLog(LL_WARNING, "Primary connection lost while streaming local replication buffer: %s",
                         connGetLastError(c->conn));
    return 1;
}

/* Replication: Replica side.
 * Streams accumulated replication data into the database while freeing read nodes */
int streamReplDataBufToDb(client *c) {
    serverAssert(c->flag.primary);
    blockingOperationStarts();
    size_t used, processed_bytes = 0;
    listNode *cur = NULL;
    time_t last_progress_callback = mstime();
    while (server.pending_repl_data.blocks && (cur = listFirst(server.pending_repl_data.blocks))) {
        /* Buffered blocks hold wire bytes: with the push reader active they
         * decode straight into the query buffer (which also advances
         * read_reploff by the decoded count); once the reader has retired to
         * passthrough, blocks append as-is. */
        replDataBufBlock *o = listNodeValue(cur);
        used = o->used;
        if (server.repl_stream_reader) {
            const void *input = o->buf;
            size_t input_len = used;
            do {
                ssize_t decoded = replDecodeToQueryBuf(c, input, input_len, REPL_DECODE_EVENT_BUDGET);
                if (decoded < 0) {
                    serverLog(LL_WARNING, "Dual-channel replication stream decompression failure");
                    blockingOperationEnds();
                    return C_ERR;
                }
                processInputBuffer(c);
                input = NULL;
                input_len = 0;

                /* Compressed wire bytes can expand far beyond their input
                 * size. Account progress in decoded bytes so highly
                 * compressible streams still yield at the configured rate. */
                replStreamProgressCallback(processed_bytes, (size_t)decoded, &last_progress_callback);
                processed_bytes += (size_t)decoded;
                if (!server.pending_repl_data.blocks || primaryConnBrokenWhileStreaming(c)) {
                    blockingOperationEnds();
                    return C_ERR;
                }
            } while (replStreamHasPendingDecode());
        } else {
            c->querybuf = sdscatlen(c->querybuf, o->buf, used);
            c->repl_data->read_reploff += used;
            processInputBuffer(c);
            replStreamProgressCallback(processed_bytes, used, &last_progress_callback);
            processed_bytes += used;
            if (!server.pending_repl_data.blocks || primaryConnBrokenWhileStreaming(c)) {
                blockingOperationEnds();
                return C_ERR;
            }
        }
        server.pending_repl_data.mem -= (used + sizeof(replDataBufBlock) + sizeof(listNode));
        server.pending_repl_data.len -= used;
        listDelNode(server.pending_repl_data.blocks, cur);
    }
    blockingOperationEnds();
    if (!server.pending_repl_data.blocks) {
        /* If we encounter a `replicaof` command during the replStreamProgressCallback,
         * pending_repl_data.blocks will be NULL, and we should return an error and
         * abort the current sync session. */
        return C_ERR;
    }
    return C_OK;
}

/* Replication: Replica side.
 * After done loading the snapshot using the rdb-channel prepare this replica for steady state by
 * initializing the primary client, and stream local incremental buffer into memory.
 *
 * If the RDB was just loaded, the replication state and the AOF are set up first,
 * as after any RDB load: the buffered data then goes to the backlog and the AOF
 * like the rest of the stream, and the RDB file can still be the AOF base. If PSYNC
 * was established after the load, that was already done. */
int dualChannelSyncSuccess(bool rdb_just_loaded, int disk_based_sync) {
    server.primary_initial_offset = server.repl_provisional_primary.reploff;
    replicationResurrectProvisionalPrimary();
    /* Finalize full sync duration here to exclude backlog draining/streaming time to be consistent with single channel. */
    captureReplFullSyncCompleteDuration();
    if (rdb_just_loaded) replicaSetupAfterRdbLoad(disk_based_sync);
    /* Wait for the accumulated buffer to be processed before reading any more replication updates */
    if (server.pending_repl_data.blocks && streamReplDataBufToDb(server.primary) == C_ERR) {
        /* Sync session aborted during repl data streaming. */
        dualChannelServerLog(LL_WARNING, "Failed to stream local replication buffer into memory");
        /* Verify sync is still in progress */
        if (server.repl_rdb_channel_state != REPL_DUAL_CHANNEL_STATE_NONE) {
            replicationAbortDualChannelSyncTransfer();
            freeClientAsync(server.primary);
        }
        return C_ERR;
    }
    freePendingReplDataBuf();
    dualChannelServerLog(LL_NOTICE, "Successfully streamed replication data into memory");
    /* We can resume reading from the primary connection once the local replication buffer has been loaded. */
    replicationSteadyStateInit();
    replicationSendAck(); /* Send ACK to notify primary that replica is synced */
    server.rdb_client_id = -1;
    server.repl_rdb_channel_state = REPL_DUAL_CHANNEL_STATE_NONE;
    replicationArmSwitchToPrimaryAfterSyncFromReplica();
    return C_OK;
}

/* Replication: Replica side.
 * Main channel successfully established psync with primary. Check whether the rdb channel
 * has completed its part and act accordingly. */
int dualChannelSyncHandlePsync(void) {
    serverAssert(server.repl_state == REPL_STATE_RECEIVE_PSYNC_REPLY);
    if (server.repl_rdb_channel_state < REPL_DUAL_CHANNEL_RDB_LOADED) {
        /* RDB is still loading */
        if (connSetReadHandler(server.repl_provisional_primary.conn, bufferReplData) == C_ERR) {
            dualChannelServerLog(LL_WARNING, "Error while setting readable handler: %s", strerror(errno));
            cancelReplicationHandshake(1);
            return C_ERR;
        }
        replDataBufInit();
        return C_OK;
    }
    serverAssert(server.repl_rdb_channel_state == REPL_DUAL_CHANNEL_RDB_LOADED);
    /* RDB is loaded */
    dualChannelServerLog(LL_DEBUG, "Psync established after rdb load");
    return dualChannelSyncSuccess(false, 0);
}

/* Replication: Replica side.
 * RDB channel done loading the RDB. Check whether the main channel has completed its part
 * and act accordingly. */
int dualChannelSyncHandleRdbLoadCompletion(int disk_based_sync) {
    serverAssert(server.repl_rdb_channel_state == REPL_DUAL_CHANNEL_RDB_LOAD);
    if (server.repl_state < REPL_STATE_TRANSFER) {
        /* Main psync channel hasn't been established yet */
        server.repl_rdb_channel_state = REPL_DUAL_CHANNEL_RDB_LOADED;
        return C_OK;
    }
    serverAssert(server.repl_state == REPL_STATE_TRANSFER);
    connSetReadHandler(server.repl_transfer_s, NULL);
    return dualChannelSyncSuccess(true, disk_based_sync);
}

/* Handles the initial step of the partial resynchronization process by
 * preparing and sending a PSYNC command to the primary server.
 * This function determines the appropriate replication ID (replid)
 * and replication offset based on the server's state. If successful,
 * the function signals readiness for the reply processing phase, which is
 * processed in replicaProcessPsyncReply().
 *
 * Return Values:
 * - PSYNC_WRITE_ERROR: There was an error writing the command to the socket.
 * - PSYNC_WAIT_REPLY: PSYNC was successfully sent, awaiting a reply. The next
 *   step is to call replicaProcessPsyncReply(). */
#define PSYNC_WRITE_ERROR 0
#define PSYNC_WAIT_REPLY 1
#define PSYNC_CONTINUE 2
#define PSYNC_FULLRESYNC 3
#define PSYNC_NOT_SUPPORTED 4
#define PSYNC_TRY_LATER 5
#define PSYNC_FULLRESYNC_DUAL_CHANNEL 6
int replicaSendPsyncCommand(connection *conn) {
    char *psync_replid;
    char psync_offset[32];
    sds reply;

    /* Initially set primary_initial_offset to -1 to mark the current
     * primary replid and offset as not valid. Later if we'll be able to do
     * a FULL resync using the PSYNC command we'll set the offset at the
     * right value, so that this information will be propagated to the
     * client structure representing the primary into server.primary. */
    server.primary_initial_offset = -1;
    server.primary_initial_offset_in_rdb = false;

    if (server.repl_rdb_channel_state != REPL_DUAL_CHANNEL_STATE_NONE) {
        /* While in dual channel replication, we should use our prepared repl id and offset. */
        psync_replid = server.repl_provisional_primary.replid;
        snprintf(psync_offset, sizeof(psync_offset), "%lld", server.repl_provisional_primary.reploff + 1);
        dualChannelServerLog(LL_NOTICE,
                             "Trying a partial resynchronization using main channel (request %s:%s).",
                             psync_replid, psync_offset);
    } else if (server.cached_primary) {
        psync_replid = server.cached_primary->repl_data->replid;
        snprintf(psync_offset, sizeof(psync_offset), "%lld", server.cached_primary->repl_data->reploff + 1);
        serverLog(LL_NOTICE, "Trying a partial resynchronization (request %s:%s).", psync_replid, psync_offset);
    } else {
        serverLog(LL_NOTICE, "Partial resynchronization not possible (no cached primary)");
        psync_replid = "?";
        memcpy(psync_offset, "-1", 3);
    }

    /* Issue the PSYNC command, if this is a primary with a failover in
     * progress then send the failover argument to the replica to cause it
     * to become a primary */
    if (server.failover_state == FAILOVER_IN_PROGRESS) {
        reply = sendCommand(conn, "PSYNC", psync_replid, psync_offset, "FAILOVER", NULL);
    } else {
        reply = sendCommand(conn, "PSYNC", psync_replid, psync_offset, NULL);
    }

    if (reply != NULL) {
        serverLog(LL_WARNING, "Unable to send PSYNC to primary: %s", reply);
        sdsfree(reply);
        connSetReadHandler(conn, NULL);
        return PSYNC_WRITE_ERROR;
    }
    return PSYNC_WAIT_REPLY;
}

/* Processes the reply from the primary server following a PSYNC command that
 * was sent with replicaSendPsyncCommand().
 * This function interprets the reply to determine if partial resynchronization
 * can proceed or if a full synchronization is required.
 *
 * Return Values:
 * - PSYNC_TRY_LATER: Primary is currently in a transient error condition.
 * - PSYNC_FULLRESYNC: If PSYNC is supported but a full resync is needed.
 *                     In this case the primary replid and global replication
 *                     offset is saved.
 * - PSYNC_CONTINUE:  If the PSYNC command succeeded and we can continue
 * - PSYNC_WAIT_REPLY: Still awaiting a reply, call this function again.
 * - PSYNC_NOT_SUPPORTED: If the server does not understand PSYNC at all and
 *                        the caller should fall back to SYNC.
 * - PSYNC_FULLRESYNC_DUAL_CHANNEL: If partial synchronization is not possible
 *                      but the primary supports full synchronization using
 *                      a dedicated RDB channel. In this case, the RDB channel
 *                      is initialized, and full synchronization will continue
 *                      via the dual-channel approach. */
int replicaProcessPsyncReply(connection *conn) {
    sds reply;

    /* Reading half */
    reply = receiveSynchronousResponse(conn);
    /* Primary did not reply to PSYNC */
    if (reply == NULL) {
        connSetReadHandler(conn, NULL);
        serverLog(LL_WARNING, "Primary did not reply to PSYNC, will try later");
        return PSYNC_TRY_LATER;
    }

    if (sdslen(reply) == 0) {
        /* The primary may send empty newlines after it receives PSYNC
         * and before to reply, just to keep the connection alive. */
        sdsfree(reply);
        return PSYNC_WAIT_REPLY;
    }

    connSetReadHandler(conn, NULL);

    if (!strncmp(reply, "+FULLRESYNC", 11)) {
        char *replid = NULL, *offset = NULL;

        /* FULL RESYNC, parse the reply in order to extract the replid
         * and the replication offset. */
        replid = strchr(reply, ' ');
        if (replid) {
            replid++;
            offset = strchr(replid, ' ');
            if (offset) offset++;
        }
        if (!replid || !offset || (offset - replid - 1) != CONFIG_RUN_ID_SIZE) {
            serverLog(LL_WARNING, "Primary replied with wrong +FULLRESYNC syntax.");
            /* This is an unexpected condition, actually the +FULLRESYNC
             * reply means that the primary supports PSYNC, but the reply
             * format seems wrong. To stay safe we blank the primary
             * replid to make sure next PSYNCs will fail. */
            memset(server.primary_replid, 0, CONFIG_RUN_ID_SIZE + 1);
        } else {
            memcpy(server.primary_replid, replid, offset - replid - 1);
            server.primary_replid[CONFIG_RUN_ID_SIZE] = '\0';
            server.primary_initial_offset = strtoll(offset, NULL, 10);
            server.primary_initial_offset_in_rdb = (server.primary_initial_offset == -1);
            serverLog(LL_NOTICE, "Full resync from primary: %s:%lld", server.primary_replid,
                      server.primary_initial_offset);
        }
        sdsfree(reply);
        return PSYNC_FULLRESYNC;
    }

    if (!strncmp(reply, "+CONTINUE", 9)) {
        if (server.repl_rdb_channel_state != REPL_DUAL_CHANNEL_STATE_NONE) {
            /* During dual channel sync session, primary struct is already initialized. */
            sdsfree(reply);
            return PSYNC_CONTINUE;
        }
        /* We sent PSYNC ? -1, so there is no cached primary to continue from. */
        if (server.cached_primary == NULL) {
            serverLog(LL_WARNING, "Primary replied +CONTINUE to a full resynchronization request, will try later.");
            sdsfree(reply);
            return PSYNC_TRY_LATER;
        }
        /* Partial resync was accepted. */
        serverLog(LL_NOTICE, "Successful partial resynchronization with primary.");

        /* Check the new replication ID advertised by the primary. If it
         * changed, we need to set the new ID as primary ID, and set
         * secondary ID as the old primary ID up to the current offset, so
         * that our sub-replicas will be able to PSYNC with us after a
         * disconnection. */
        char *start = reply + 10;
        char *end = reply + 9;
        while (end[0] != '\r' && end[0] != '\n' && end[0] != '\0') end++;
        if (end - start == CONFIG_RUN_ID_SIZE) {
            char new[CONFIG_RUN_ID_SIZE + 1];
            memcpy(new, start, CONFIG_RUN_ID_SIZE);
            new[CONFIG_RUN_ID_SIZE] = '\0';

            if (strcmp(new, server.cached_primary->repl_data->replid)) {
                /* Primary ID changed. */
                serverLog(LL_NOTICE, "Primary replication ID changed to %s", new);

                /* Set the old ID as our ID2, up to the current offset+1. */
                memcpy(server.replid2, server.cached_primary->repl_data->replid, sizeof(server.replid2));
                server.second_replid_offset = server.primary_repl_offset + 1;

                /* Update the cached primary ID and our own primary ID to the
                 * new one. */
                memcpy(server.replid, new, sizeof(server.replid));
                memcpy(server.cached_primary->repl_data->replid, new, sizeof(server.replid));

                /* Disconnect all the sub-replicas: they need to be notified. */
                disconnectReplicas();
            }
        }

        /* Set up the replication to continue. */
        sdsfree(reply);
        replicationResurrectCachedPrimary(conn);

        /* If this instance was restarted and we read the metadata to
         * PSYNC from the persistence file, our replication backlog could
         * be still not initialized. Create it. */
        if (server.repl_backlog == NULL) createReplicationBacklog();
        return PSYNC_CONTINUE;
    }

    /* If we reach this point we received either an error (since the primary does
     * not understand PSYNC or because it is in a special state and cannot
     * serve our request), or an unexpected reply from the primary.
     *
     * Return PSYNC_NOT_SUPPORTED on errors we don't understand; otherwise,
     * return PSYNC_TRY_LATER if we believe this is a transient error. */

    /* The primary replied with a transient error: it cannot serve a PSYNC
     * right now, but will be able to in the future. Retry PSYNC later instead
     * of falling back to the legacy SYNC command, because a SYNC full resync
     * does not carry the +FULLRESYNC offset baseline, which would leave the
     * replica in pre_psync mode (no ACKs, breaking WAIT / psync / failover). */
    if (!strncmp(reply, "-NOMASTERLINK", 13) || !strncmp(reply, "-LOADING", 8) || !strncmp(reply, "-BUSY", 5)) {
        serverLog(LL_NOTICE,
                  "Primary is currently unable to PSYNC "
                  "but should be in the future: %s",
                  reply);
        sdsfree(reply);
        return PSYNC_TRY_LATER;
    }

    if (!strncmp(reply, "+DUALCHANNELSYNC", strlen("+DUALCHANNELSYNC"))) {
        /* A response of +DUALCHANNELSYNC from the primary implies that partial
         * synchronization is not possible and that the primary supports full
         * sync using dedicated RDB channel. Full sync will continue that way. */
        dualChannelServerLog(LL_NOTICE, "PSYNC is not possible, initialize RDB channel.");
        sdsfree(reply);
        return PSYNC_FULLRESYNC_DUAL_CHANNEL;
    }

    if (strncmp(reply, "-ERR", 4)) {
        /* If it's not an error, log the unexpected event. */
        serverLog(LL_WARNING, "Unexpected reply to PSYNC from primary: %s", reply);
    } else {
        serverLog(LL_NOTICE,
                  "Primary does not support PSYNC or is in "
                  "error state (reply: %s)",
                  reply);
    }
    sdsfree(reply);
    return PSYNC_NOT_SUPPORTED;
}


sds getTryPsyncString(int result) {
    switch (result) {
    case PSYNC_WRITE_ERROR: return sdsnew("PSYNC_WRITE_ERROR");
    case PSYNC_WAIT_REPLY: return sdsnew("PSYNC_WAIT_REPLY");
    case PSYNC_CONTINUE: return sdsnew("PSYNC_CONTINUE");
    case PSYNC_FULLRESYNC: return sdsnew("PSYNC_FULLRESYNC");
    case PSYNC_NOT_SUPPORTED: return sdsnew("PSYNC_NOT_SUPPORTED");
    case PSYNC_TRY_LATER: return sdsnew("PSYNC_TRY_LATER");
    case PSYNC_FULLRESYNC_DUAL_CHANNEL: return sdsnew("PSYNC_FULLRESYNC_DUAL_CHANNEL");
    default: return sdsnew("Unknown result");
    }
}

int dualChannelReplMainConnSendHandshake(connection *conn, sds *err) {
    char llstr[LONG_STR_SIZE];
    ull2string(llstr, sizeof(llstr), server.rdb_client_id);
    *err = sendCommand(conn, "REPLCONF", "set-rdb-client-id", llstr, NULL);
    if (*err) return C_ERR;
    return C_OK;
}

int dualChannelReplMainConnRecvCapaReply(connection *conn, sds *err) {
    *err = receiveSynchronousResponse(conn);
    if (*err == NULL) return C_ERR;
    if ((*err)[0] == '-') {
        dualChannelServerLog(LL_NOTICE, "Primary does not understand REPLCONF identify: %s", *err);
        return C_ERR;
    }
    return C_OK;
}

int dualChannelReplMainConnSendPsync(connection *conn, sds *err) {
    if (server.debug_pause_after_fork) debugPauseProcess();
    if (replicaSendPsyncCommand(conn) == PSYNC_WRITE_ERROR) {
        dualChannelServerLog(LL_WARNING, "Aborting dual channel sync. Write error.");
        *err = sdsnew(connGetLastError(conn));
        return C_ERR;
    }
    return C_OK;
}

int dualChannelReplMainConnRecvPsyncReply(connection *conn, sds *err) {
    int psync_result = replicaProcessPsyncReply(conn);
    if (psync_result == PSYNC_WAIT_REPLY) return C_OK; /* Try again later... */

    if (psync_result == PSYNC_CONTINUE) {
        dualChannelServerLog(LL_NOTICE, "PRIMARY <-> REPLICA sync: Primary accepted a Partial Resynchronization%s",
                             server.repl_rdb_transfer_s != NULL ? ", RDB load in background." : ".");
        if (server.supervised_mode == SUPERVISED_SYSTEMD) {
            serverCommunicateSystemd("STATUS=PRIMARY <-> REPLICA sync: Partial Resynchronization accepted. Ready to "
                                     "accept connections in read-write mode.\n");
        }
        replResetStreamReader();
        dualChannelSyncHandlePsync();
        return C_OK;
    }
    *err = getTryPsyncString(psync_result);
    return C_ERR;
}

/* Replication: Replica side.
 * This connection handler fires after rdb-connection was initialized. We use it
 * to adjust the replica main for loading incremental changes into the local buffer. */
void dualChannelSetupMainConnForPsync(connection *conn) {
    char *err = NULL;
    int ret;

    switch (server.repl_state) {
    case REPL_STATE_SEND_HANDSHAKE:
        ret = dualChannelReplMainConnSendHandshake(conn, &err);
        if (ret == C_OK) server.repl_state = REPL_STATE_RECEIVE_CAPA_REPLY;
        break;
    case REPL_STATE_RECEIVE_CAPA_REPLY:
        ret = dualChannelReplMainConnRecvCapaReply(conn, &err);
        if (ret == C_ERR) {
            break;
        }
        if (ret == C_OK) server.repl_state = REPL_STATE_SEND_PSYNC;
        sdsfree(err);
        err = NULL;
        /* fall through */
    case REPL_STATE_SEND_PSYNC:
        ret = dualChannelReplMainConnSendPsync(conn, &err);
        if (ret == C_OK) server.repl_state = REPL_STATE_RECEIVE_PSYNC_REPLY;
        break;
    case REPL_STATE_RECEIVE_PSYNC_REPLY:
        ret = dualChannelReplMainConnRecvPsyncReply(conn, &err);
        if (ret == C_OK && server.repl_rdb_channel_state != REPL_DUAL_CHANNEL_STATE_NONE)
            server.repl_state = REPL_STATE_TRANSFER;
        /*  In case the RDB is already loaded, the repl_state will be set during establishPrimaryConnection. */
        break;
    default:
        serverPanic("Unexpected replication state: %d", server.repl_state);
    }

    if (ret == C_ERR) {
        dualChannelServerLog(LL_WARNING, "Aborting dual channel sync. Main channel psync result %d %s", ret, err ? err : "");
        cancelReplicationHandshake(1);
    }
    sdsfree(err);
}


int syncWithPrimaryHandleConnectingState(connection *conn) {
    serverLog(LL_NOTICE, "Non blocking connect for SYNC fired the event.");
    /* Delete the writable event so that the readable event remains
     * registered and we can wait for the PONG reply. */
    connSetReadHandler(conn, syncWithPrimary);
    connSetWriteHandler(conn, NULL);
    /* Send the PING, don't check for errors at all, we have the timeout
     * that will take care about this. */
    sds err = sendCommand(conn, "PING", NULL);
    if (err) {
        serverLog(LL_WARNING, "Sending command to primary in replication handshake: %s", err);
        sdsfree(err);
        return C_ERR;
    }
    return C_OK;
}

int syncWithPrimaryHandleReceivePingReplyState(connection *conn) {
    sds err = receiveSynchronousResponse(conn);

    /* The primary did not reply */
    if (err == NULL) return C_ERR;

    /* We accept only two replies as valid, a positive +PONG reply
     * (we just check for "+") or an authentication error.
     * Note that older versions of Redis OSS replied with "operation not
     * permitted" instead of using a proper error code, so we test
     * both. */
    if (err[0] != '+' && strncmp(err, "-NOAUTH", 7) != 0 && strncmp(err, "-NOPERM", 7) != 0 &&
        strncmp(err, "-ERR operation not permitted", 28) != 0) {
        serverLog(LL_WARNING, "Error reply to PING from primary: '%s'", err);
        sdsfree(err);
        return C_ERR;
    } else {
        serverLog(LL_NOTICE, "Primary replied to PING, replication can continue...");
    }
    sdsfree(err);
    return C_OK;
}

int syncWithPrimaryHandleSendHandshakeState(connection *conn) {
    sds err;
    clusterNode *pn = server.cluster_enabled ? server.cluster->myself->replicaof : NULL;
    /* The sync-from-replica request below names the cluster primary. Without one
     * there is nothing to name, so fail the handshake and let the error
     * path fall back or retry. */
    if (server.cluster_syncing_from_replica && pn == NULL) {
        err = sdsnew("Sync-from-replica: no cluster primary known for the handshake");
        goto err;
    }
    server.repl_full_sync_authoritative = server.repl_replica_ro && server.repl_replica_ignore_maxmemory && pn &&
                                          (server.cluster_syncing_from_replica ||
                                           (!strcmp(server.primary_host, pn->ip) && server.primary_port == getNodeDefaultReplicationPort(pn)));
    /* AUTH with the primary if required. */
    if (server.primary_auth) {
        const char *user = server.primary_user;
        size_t user_len = user ? strlen(user) : 0;
        err = replicationSendAuth(conn, user, user_len, server.primary_auth, sdslen(server.primary_auth));
        if (err) goto err;
    }

    /* Set the replica port, so that primary's INFO command can list the
     * replica listening port correctly. */
    {
        sds portstr = getReplicaPortString();
        err = sendCommand(conn, "REPLCONF", "listening-port", portstr, NULL);
        sdsfree(portstr);
        if (err) goto err;
    }

    /* Set the replica ip, so that primary's INFO command can list the
     * replica IP address port correctly in case of port forwarding or NAT.
     * Skip REPLCONF ip-address if there is no replica-announce-ip option set. */
    if (server.replica_announce_ip) {
        err = sendCommand(conn, "REPLCONF", "ip-address", server.replica_announce_ip, NULL);
        if (err) goto err;
    }

    /* Inform the primary of our (replica) capabilities.
     *
     * EOF: supports EOF-style RDB transfer for diskless replication.
     * PSYNC2: supports PSYNC v2, so understands +CONTINUE <new repl ID>.
     * skip-rdb-checksum: supports skipping RDB checksum during full sync.
     *                    Inform the primary of this capa only during diskless sync
     *                    using a connection that has integrity checks (such as TLS).
     *                    In non-diskless sync, or non-integrity-checked connection, there is more
     *                    concern for data corruption so we keep this extra layer of detection.
     *
     * The primary will ignore capabilities it does not understand. */

    // we can ignore primary's conditions when sending capa (is_primary_stream_verified=1)
    int send_skip_rdb_checksum_capa = replicationSupportSkipRDBChecksum(conn, useDisklessLoad(), 1);
    char *argv[15] = {"REPLCONF", "capa", "eof", "capa", "psync2", NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL};
    size_t lens[15] = {8, 4, 3, 4, 6, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    int argc = 5;
    if (send_skip_rdb_checksum_capa) {
        argv[argc] = "capa";
        lens[argc] = strlen("capa");
        argc++;
        argv[argc] = REPLICA_CAPA_SKIP_RDB_CHECKSUM_STR;
        lens[argc] = strlen(REPLICA_CAPA_SKIP_RDB_CHECKSUM_STR);
        argc++;
    }
    /* Inline commands require direct loading and modules that handle forkless operations. */
    if (server.repl_diskless_load != REPL_DISKLESS_LOAD_SWAPDB && moduleAllModulesHandleForkless()) {
        argv[argc] = "capa";
        lens[argc] = strlen("capa");
        argc++;
        argv[argc] = REPLICA_CAPA_INBAND_REPL_STR;
        lens[argc] = strlen(REPLICA_CAPA_INBAND_REPL_STR);
        argc++;
    }
    if (server.dual_channel_replication) {
        argv[argc] = "capa";
        lens[argc] = strlen("capa");
        argc++;
        argv[argc] = "dual-channel";
        lens[argc] = strlen("dual-channel");
        argc++;
    }
    compressionAlgo advertised_algo = replCompressionAlgorithm();
    argc = appendReplCompressionCapabilities(argv, lens, sizeof(argv) / sizeof(*argv), argc,
                                             advertised_algo);
    err = sendCommandArgv(conn, argc, argv, lens);
    if (err) goto err;
    server.repl_compression_advertised = advertised_algo;

    /* Inform the primary of our (replica) version. */
    err = sendCommand(conn, "REPLCONF", "version", VALKEY_VERSION, NULL);
    if (err) goto err;

    /* Inform the primary of our (replica) node name. */
    if (server.cluster_enabled) {
        char *argv[] = {"REPLCONF", "SET-CLUSTER-NODE-ID", server.cluster->myself->name,
                        "sync-from-replica", pn ? pn->name : NULL};
        size_t lens[] = {strlen(argv[0]), strlen(argv[1]), CLUSTER_NAMELEN, strlen(argv[3]), CLUSTER_NAMELEN};
        err = sendCommandArgv(conn, server.cluster_syncing_from_replica ? 5 : 3, argv, lens);
        if (err) goto err;
    }

    return C_OK;

err:
    serverLog(LL_WARNING, "Sending command to primary in replication handshake: %s", err);
    sdsfree(err);
    return C_ERR;
}

int syncWithPrimaryHandleReceiveAuthReplyState(connection *conn) {
    if (server.primary_auth) {
        sds err = receiveSynchronousResponse(conn);
        if (err == NULL) return C_ERR;
        if (err[0] == '-') {
            serverLog(LL_WARNING, "Unable to AUTH to PRIMARY: %s", err);
            sdsfree(err);
            return C_ERR;
        }
        sdsfree(err);
    }
    return C_OK;
}

int syncWithPrimaryHandleReceivePortReplyState(connection *conn) {
    sds err = receiveSynchronousResponse(conn);
    if (err == NULL) return C_ERR;
    /* Ignore the error if any, not all the Redis OSS versions support
     * REPLCONF listening-port. */
    if (err[0] == '-') {
        serverLog(LL_NOTICE,
                  "(Non critical) Primary does not understand "
                  "REPLCONF listening-port: %s",
                  err);
    }
    sdsfree(err);
    return C_OK;
}

int syncWithPrimaryHandleReceiveIPReplyState(connection *conn) {
    if (server.replica_announce_ip) {
        sds err = receiveSynchronousResponse(conn);
        if (err == NULL) return C_ERR;
        /* Ignore the error if any, not all the Redis OSS versions support
         * REPLCONF ip-address. */
        if (err[0] == '-') {
            serverLog(LL_NOTICE,
                      "(Non critical) Primary does not understand "
                      "REPLCONF ip-address: %s",
                      err);
        }
        sdsfree(err);
    }
    return C_OK;
}

int syncWithPrimaryHandleReceiveCapaReplyState(connection *conn) {
    sds err = receiveSynchronousResponse(conn);
    if (err == NULL) return C_ERR;
    /* Ignore the error if any, not all the Redis OSS versions support
     * REPLCONF capa. */
    if (err[0] == '-') {
        serverLog(LL_NOTICE,
                  "(Non critical) Primary does not understand "
                  "REPLCONF capa: %s",
                  err);
    }
    sdsfree(err);
    return C_OK;
}

int syncWithPrimaryHandleReceiveVersionReplyState(connection *conn) {
    sds err = receiveSynchronousResponse(conn);
    if (err == NULL) return C_ERR;
    /* Ignore the error if any. Valkey >= 8 supports REPLCONF VERSION. */
    if (err[0] == '-') {
        serverLog(LL_NOTICE,
                  "(Non critical) Primary does not understand "
                  "REPLCONF VERSION: %s",
                  err);
    }
    sdsfree(err);
    return C_OK;
}

int syncWithPrimaryHandleReceiveNodeIDReplyState(connection *conn) {
    sds err = receiveSynchronousResponse(conn);
    if (err == NULL) return C_ERR;
    /* Ordinary replication treats node IDs as best effort. A sync from a replica
     * requires that the replica accepts the request, so a replica on an older
     * version, which does not know the option, is not used either. */
    if (err[0] == '-' && server.cluster_syncing_from_replica) {
        serverLog(LL_NOTICE, "Sync-from-replica: replica rejected the request: %s", err);
        sdsfree(err);
        return C_ERR;
    }
    if (err[0] == '-') {
        serverLog(LL_NOTICE,
                  "(Non critical) Primary does not understand "
                  "REPLCONF SET-CLUSTER-NODE-ID: %s",
                  err);
    }
    sdsfree(err);
    return C_OK;
}

int syncWithPrimaryHandleSendPsyncState(connection *conn) {
    /* Debug hook: pause the replica right before it sends PSYNC to its
     * primary, so a test can put the primary into a transient (e.g. BUSY)
     * state and deterministically reproduce the PSYNC -> SYNC downgrade race. */
    if (server.debug_pause_before_psync) {
        server.debug_pause_before_psync = 0;
        debugPauseProcess();
    }

    if (replicaSendPsyncCommand(conn) == PSYNC_WRITE_ERROR) {
        sds err = sdsnew("Write error sending the PSYNC command.");
        abortFailover(err);
        serverLog(LL_WARNING, "Sending command to primary in replication handshake: %s", err);
        sdsfree(err);
        return C_ERR;
    }
    return C_OK;
}

void syncWithPrimaryHandleError(connection **conn) {
    connClose(*conn);
    *conn = NULL;
    server.repl_transfer_s = NULL;
    if (server.repl_rdb_transfer_s) {
        connClose(server.repl_rdb_transfer_s);
        server.repl_rdb_transfer_s = NULL;
    }
    replicationAbortSyncTransfer();
    /* Handshake failure on the transient replica target falls back to the
     * cluster primary. If no topology primary is known yet, keep the replica
     * as target: the CONNECT state below retries it, and a later abort
     * succeeds once gossip provides a primary. */
    if (server.cluster_syncing_from_replica && server.cluster_enabled) {
        replicationAbortSyncFromReplica();
    }
    server.repl_state = REPL_STATE_CONNECT;
}

/*
 * Dual channel for full sync
 *
 * * Motivation *
 *  - Reduce primary memory load. We do that by moving the COB tracking to the replica side. This also decrease
 *    the chance for COB overruns. Note that primary's input buffer limits at the replica side are less restricted
 *    then primary's COB as the replica plays less critical part in the replication group. While increasing the
 *    primary's COB may end up with primary reaching swap and clients suffering, at replica side we're more at
 *    ease with it. Larger COB means better chance to sync successfully.
 *  - Reduce primary main process CPU load. By opening a new, dedicated channel for the RDB transfer, child
 *    processes can have direct access to the new channel. Due to TLS connection restrictions, this was not
 *    possible using one main channel. We eliminate the need for the child process to use the primary's
 *    child-proc -> main-proc pipeline, thus freeing up the main process to process clients queries.
 *
 * * High level interface design *
 *  - Dual channel sync begins when the replica sends a REPLCONF capa dual-channel to the primary during initial
 *    handshake. This allows the replica to verify whether the primary supports dual-channel-replication and, if
 *    so, state that this is the replica's main channel, which is not used for snapshot transfer.
 *  - When replica lacks sufficient data for PSYNC, the primary will send +DUALCHANNELSYNC response instead
 *    of RDB data. As a next step, the replica creates a new channel (rdb-channel) and configures it against
 *    the primary with the appropriate capabilities and requirements. The replica then requests a sync
 *    using the RDB channel.
 *  - Prior to forking, the primary sends the replica the snapshot's end repl-offset, and attaches the replica
 *    to the replication backlog to keep repl data until the replica requests psync. The replica uses the main
 *    channel to request a PSYNC starting at the snapshot end offset.
 *  - The primary main threads sends incremental changes via the main channel, while the bgsave process
 *    sends the RDB directly to the replica via the rdb-channel. As for the replica, the incremental
 *    changes are stored on a local buffer, while the RDB is loaded into memory.
 *  - Once the replica completes loading the rdb, it drops the rdb channel and streams the accumulated incremental
 *    changes into memory. Repl steady state continues normally.
 *
 * * Replica state machine *
 * ┌───────────────────┐             Dual channel sync
 * │RECEIVE_PING_REPLY │          ┌──────────────────────────────────────────────────────────────┐
 * └────────┬──────────┘          │     RDB channel states               Main channel state      │
 *          │+PONG                │     ┌────────────────────────────┐   ┌───────────────────┐   │
 * ┌────────▼──────────┐        ┌─┼─────►DUAL_CHANNEL_SEND_HANDSHAKE │ ┌─►SEND_HANDSHAKE     │   │
 * │SEND_HANDSHAKE     │        │ │     └────┬───────────────────────┘ │ └──┬────────────────┘   │
 * └────────┬──────────┘        │ │          │                         │    │REPLCONF set-rdb-client-id
 *          │                   │ │  ┌───────▼───────────────────────┐ │ ┌──▼────────────────┐   │
 * ┌────────▼──────────┐        │ │  │DUAL_CHANNEL_RECEIVE_AUTH_REPLY│ │ │RECEIVE_CAPA_REPLY │   │
 * │RECEIVE_AUTH_REPLY │        │ │  └───────┬───────────────────────┘ │ └──┬────────────────┘   │
 * └────────┬──────────┘        │ │          │+OK                      │    │+OK                 │
 *          │+OK                │ │  ┌───────▼───────────────────────┐ │ ┌──▼────────────────┐   │
 * ┌────────▼──────────┐        │ │  │DUAL_CHANNEL_RECEIVE_REPLCONF_REPLY│SEND_PSYNC         │   │
 * │RECEIVE_PORT_REPLY │        │ │  └───────┬───────────────────────┘ │ └──┬────────────────┘   │
 * └────────┬──────────┘        │ │          │+OK                      │    │PSYNC use snapshot  │
 *          │+OK                │ │  ┌───────▼───────────────────┐     │    │end-offset provided │
 * ┌────────▼──────────┐        │ │  │DUAL_CHANNEL_RECEIVE_ENDOFF│     │    │by the primary      │
 * │RECEIVE_IP_REPLY   │        │ │  └───────┬───────────────────┘     │ ┌──▼────────────────┐   │
 * └────────┬──────────┘        │ │          │$ENDOFF                  │ │RECEIVE_PSYNC_REPLY│   │
 *          │+OK                │ │          ├─────────────────────────┘ └──┬────────────────┘   │
 * ┌────────▼──────────┐        │ │          │                              │+CONTINUE           │
 * │RECEIVE_CAPA_REPLY │        │ │  ┌───────▼───────────────┐           ┌──▼────────────────┐   │
 * └────────┬──────────┘        │ │  │DUAL_CHANNEL_RDB_LOAD  │           │TRANSFER           │   │
 *          │+OK                │ │  └───────┬───────────────┘           └─────┬─────────────┘   │
 * ┌────────▼─────────────┐     │ │          │Done loading                     │                 │
 * │RECEIVE_VERSION_REPLY │     │ │  ┌───────▼───────────────┐                 │                 │
 * └────────┬─────────────┘     │ │  │DUAL_CHANNEL_RDB_LOADED│                 │                 │
 *          │+OK                │ │  └───────┬───────────────┘                 │                 │
 * ┌────────▼───┐               │ │          │                                 │                 │
 * │SEND_PSYNC  │               │ │          │Replica loads local replication  │                 │
 * └─┬──────────┘               │ │          │buffer into memory               │                 │
 *   │PSYNC (use cached-primary)│ │          └─────────┬───────────────────────┘                 │
 * ┌─▼─────────────────┐        │ │                    │                                         │
 * │RECEIVE_PSYNC_REPLY│        │ └────────────────────┼─────────────────────────────────────────┘
 * └────────┬─┬────────┘        │                      │
 * +CONTINUE│ │+DUALCHANNELSYNC │                      │
 *   │      │ └─────────────────┘                      │
 *   │      │+FULLRESYNC                               │
 *   │    ┌─▼─────────────────┐                   ┌────▼──────────────┐
 *   │    │TRANSFER           ├───────────────────►CONNECTED          │
 *   │    └───────────────────┘                   └────▲──────────────┘
 *   │                                                 │
 *   └─────────────────────────────────────────────────┘
 */
/* This handler fires when the non blocking connect was able to
 * establish a connection with the primary. */
void syncWithPrimary(connection *conn) {
    char tmpfile[256];
    int psync_result;

    /* If this event fired after the user turned the instance into a primary
     * with REPLICAOF NO ONE we must just return ASAP. */
    if (server.repl_state == REPL_STATE_NONE) {
        connClose(conn);
        return;
    }

    /* Check for errors in the socket: after a non blocking connect() we
     * may find that the socket is in error state. */
    if (connGetState(conn) != CONN_STATE_CONNECTED) {
        serverLog(LL_WARNING, "Error condition on socket for SYNC: %s", connGetLastError(conn));
        syncWithPrimaryHandleError(&conn);
        return;
    }
    switch (server.repl_state) {
    /* Send a PING to check the primary is able to reply without errors. */
    case REPL_STATE_CONNECTING:
        if (syncWithPrimaryHandleConnectingState(conn) == C_ERR) {
            syncWithPrimaryHandleError(&conn);
            return;
        }
        server.repl_state = REPL_STATE_RECEIVE_PING_REPLY;
        return;
    /* Receive the PONG command. */
    case REPL_STATE_RECEIVE_PING_REPLY:
        if (syncWithPrimaryHandleReceivePingReplyState(conn) == C_ERR) {
            syncWithPrimaryHandleError(&conn);
            return;
        }
        server.repl_state = REPL_STATE_SEND_HANDSHAKE;
        /* fall through */
    case REPL_STATE_SEND_HANDSHAKE:
        if (syncWithPrimaryHandleSendHandshakeState(conn) == C_ERR) {
            syncWithPrimaryHandleError(&conn);
            return;
        }
        server.repl_state = REPL_STATE_RECEIVE_AUTH_REPLY;
        return;
    /* Receive AUTH reply. */
    case REPL_STATE_RECEIVE_AUTH_REPLY:
        if (syncWithPrimaryHandleReceiveAuthReplyState(conn) == C_ERR) {
            syncWithPrimaryHandleError(&conn);
            return;
        }
        server.repl_state = REPL_STATE_RECEIVE_PORT_REPLY;
        if (server.primary_auth) return;
        /* fall through */
    /* Receive REPLCONF listening-port reply. */
    case REPL_STATE_RECEIVE_PORT_REPLY:
        if (syncWithPrimaryHandleReceivePortReplyState(conn) == C_ERR) {
            syncWithPrimaryHandleError(&conn);
            return;
        }
        server.repl_state = REPL_STATE_RECEIVE_IP_REPLY;
        return;
    /* Receive REPLCONF ip-address reply. */
    case REPL_STATE_RECEIVE_IP_REPLY:
        if (syncWithPrimaryHandleReceiveIPReplyState(conn) == C_ERR) {
            syncWithPrimaryHandleError(&conn);
            return;
        }
        server.repl_state = REPL_STATE_RECEIVE_CAPA_REPLY;
        if (server.replica_announce_ip) return;
        /* fall through */
    /* Receive CAPA reply. */
    case REPL_STATE_RECEIVE_CAPA_REPLY:
        if (syncWithPrimaryHandleReceiveCapaReplyState(conn) == C_ERR) {
            syncWithPrimaryHandleError(&conn);
            return;
        }
        server.repl_state = REPL_STATE_RECEIVE_VERSION_REPLY;
        return;
    /* Receive VERSION reply. */
    case REPL_STATE_RECEIVE_VERSION_REPLY:
        if (syncWithPrimaryHandleReceiveVersionReplyState(conn) == C_ERR) {
            syncWithPrimaryHandleError(&conn);
            return;
        }
        if (server.cluster_enabled) {
            server.repl_state = REPL_STATE_RECEIVE_NODEID_REPLY;
            return;
        } else {
            server.repl_state = REPL_STATE_SEND_PSYNC;
            goto case_send_psync;
        }
    /* Receive REPLCONF SET-CLUSTER-NODE-ID reply. */
    case REPL_STATE_RECEIVE_NODEID_REPLY:
        if (syncWithPrimaryHandleReceiveNodeIDReplyState(conn) == C_ERR) {
            syncWithPrimaryHandleError(&conn);
            return;
        }
        server.repl_state = REPL_STATE_SEND_PSYNC;
        /* fall through */
    /* Try a partial resynchronization. If we don't have a cached primary
     * replicaSendPsyncCommand() will at least try to use PSYNC
     * to start a full resynchronization so that we get the primary replid
     * and the global offset, to try a partial resync at the next
     * reconnection attempt. */
    case REPL_STATE_SEND_PSYNC:
    case_send_psync:
        if (syncWithPrimaryHandleSendPsyncState(conn) == C_ERR) {
            syncWithPrimaryHandleError(&conn);
            return;
        }
        server.repl_state = REPL_STATE_RECEIVE_PSYNC_REPLY;
        return;
    /* If reached this point, we should be in REPL_STATE_RECEIVE_PSYNC_REPLY. */
    default:
        if (server.repl_state != REPL_STATE_RECEIVE_PSYNC_REPLY) {
            serverLog(LL_WARNING,
                      "syncWithPrimary(): state machine error, "
                      "state should be RECEIVE_PSYNC but is %d",
                      server.repl_state);
            syncWithPrimaryHandleError(&conn);
            return;
        }
    }

    psync_result = replicaProcessPsyncReply(conn);
    if (psync_result == PSYNC_WAIT_REPLY) return; /* Try again later... */

    /* Check the status of the planned failover. We expect PSYNC_CONTINUE,
     * but there is nothing technically wrong with a full resync which
     * could happen in edge cases. */
    if (server.failover_state == FAILOVER_IN_PROGRESS) {
        if (psync_result == PSYNC_CONTINUE || psync_result == PSYNC_FULLRESYNC ||
            psync_result == PSYNC_FULLRESYNC_DUAL_CHANNEL) {
            clearFailoverState(true);
        } else {
            abortFailover("Failover target rejected psync request");
            return;
        }
    }

    /* If the primary is in a transient error, we should try to PSYNC
     * from scratch later, so go to the error path. This happens when
     * the server is loading the dataset or is not connected with its
     * primary and so forth. */
    if (psync_result == PSYNC_TRY_LATER) {
        syncWithPrimaryHandleError(&conn);
        return;
    }

    /* Note: if PSYNC does not return WAIT_REPLY, it will take care of
     * uninstalling the read handler from the file descriptor. */

    if (psync_result == PSYNC_CONTINUE) {
        serverLog(LL_NOTICE, "PRIMARY <-> REPLICA sync: Primary accepted a Partial Resynchronization.");
        if (server.supervised_mode == SUPERVISED_SYSTEMD) {
            serverCommunicateSystemd("STATUS=PRIMARY <-> REPLICA sync: Partial Resynchronization accepted. Ready to "
                                     "accept connections in read-write mode.\n");
        }
        replResetStreamReader();
        return;
    }

    /* Mark the beginning of the full sync */
    elapsedStart(&server.repl_full_sync_start_time);

    /* Fall back to SYNC if needed. Otherwise, psync_result == PSYNC_FULLRESYNC
     * and the server.primary_replid and primary_initial_offset are
     * already populated. */
    if (psync_result == PSYNC_NOT_SUPPORTED) {
        serverLog(LL_NOTICE, "Retrying with SYNC...");
        if (connSyncWrite(conn, "SYNC\r\n", 6, server.repl_syncio_timeout * 1000) == -1) {
            serverLog(LL_WARNING, "I/O error writing to PRIMARY: %s", connGetLastError(conn));
            syncWithPrimaryHandleError(&conn);
            return;
        }
    }

    /* Prepare a suitable temp file for bulk transfer */
    if (!useDisklessLoad()) {
        int dfd = -1, maxtries = 5;
        while (maxtries--) {
            snprintf(tmpfile, 256, "temp-%d.%ld.rdb", (int)server.unixtime, (long int)getpid());
            dfd = open(tmpfile, O_CREAT | O_WRONLY | O_EXCL, 0666);
            if (dfd != -1) break;
            /* We save the errno of open to prevent some systems from modifying it after
             * the sleep call. For example, sleep in Mac will change errno to ETIMEDOUT. */
            int saved_errno = errno;
            sleep(1);
            errno = saved_errno;
        }
        if (dfd == -1) {
            serverLog(LL_WARNING, "Opening the temp file needed for PRIMARY <-> REPLICA synchronization: %s",
                      strerror(errno));
            syncWithPrimaryHandleError(&conn);
            return;
        }
        server.repl_transfer_tmpfile = zstrdup(tmpfile);
        server.repl_transfer_fd = dfd;
    }

    /* Using dual-channel-replication, the primary responded +DUALCHANNELSYNC. We need to
     * initialize the RDB channel. */
    if (psync_result == PSYNC_FULLRESYNC_DUAL_CHANNEL) {
        /* Create RDB connection */
        server.repl_rdb_transfer_s = connCreate(connTypeOfReplication());
        /* Tag connection as high-priority before connecting so non-blocking connect and
         * subsequent RDB transfer events are registered with QoS priority. */
        connSetPriority(server.repl_rdb_transfer_s, true);
        if (connConnect(server.repl_rdb_transfer_s, server.primary_host, server.primary_port, server.bind_source_addr,
                        server.repl_mptcp, dualChannelFullSyncWithPrimary) == C_ERR) {
            dualChannelServerLog(LL_WARNING, "Unable to connect to Primary: %s",
                                 connGetLastError(server.repl_rdb_transfer_s));
            connClose(server.repl_rdb_transfer_s);
            server.repl_rdb_transfer_s = NULL;
            syncWithPrimaryHandleError(&conn);
            return;
        }
        if (connSetReadHandler(conn, NULL) == C_ERR) {
            char conninfo[CONN_INFO_LEN];
            dualChannelServerLog(LL_WARNING, "Can't clear main connection handler: %s (%s)", strerror(errno),
                                 connGetInfo(conn, conninfo, sizeof(conninfo)));
            syncWithPrimaryHandleError(&conn);
            return;
        }
        server.repl_rdb_channel_state = REPL_DUAL_CHANNEL_SEND_HANDSHAKE;
        return;
    }

    if (!useDisklessLoad()) {
        /* Only create the Bio thread once the first piece of data is sent by the primary */
        if (connSetReadHandler(conn, receiveRDBinBioThreadSingleChannel) == C_ERR) {
            char conninfo[CONN_INFO_LEN];
            serverLog(LL_WARNING, "Can't create readable event for Bio SYNC: %s (%s)", strerror(errno),
                      connGetInfo(conn, conninfo, sizeof(conninfo)));
            syncWithPrimaryHandleError(&conn);
            return;
        }
    } else {
        /* Set up the non blocking download of the bulk file. */
        if (connSetReadHandler(conn, replicaReceiveRDBFromPrimaryToMemory) == C_ERR) {
            char conninfo[CONN_INFO_LEN];
            serverLog(LL_WARNING, "Can't create readable event for SYNC: %s (%s)", strerror(errno),
                      connGetInfo(conn, conninfo, sizeof(conninfo)));
            syncWithPrimaryHandleError(&conn);
            return;
        }
    }
    server.repl_state = REPL_STATE_TRANSFER;
    server.repl_transfer_size = -1;
    server.repl_transfer_read = 0;
    server.repl_transfer_last_fsync_off = 0;
    server.repl_transfer_lastio = server.unixtime;
    server.bio_repl_transfer_size = -1;
    server.bio_repl_transfer_read = 0;
}

int connectWithPrimary(void) {
    server.repl_compression_advertised = REPL_COMPRESSION_CAPA_UNKNOWN;
    server.repl_transfer_s = connCreate(connTypeOfReplication());
    /* Tag main replication connection as high-priority before connecting so handshake,
     * heartbeat pings, and PSYNC streaming are processed with QoS priority. */
    connSetPriority(server.repl_transfer_s, true);
    if (connConnect(server.repl_transfer_s, server.primary_host, server.primary_port, server.bind_source_addr,
                    server.repl_mptcp, syncWithPrimary) == C_ERR) {
        serverLog(LL_WARNING, "Unable to connect to PRIMARY: %s", connGetLastError(server.repl_transfer_s));
        connClose(server.repl_transfer_s);
        server.repl_transfer_s = NULL;
        return C_ERR;
    }


    server.repl_transfer_lastio = server.unixtime;
    server.repl_state = REPL_STATE_CONNECTING;
    serverLog(LL_NOTICE, "PRIMARY <-> REPLICA sync started");
    return C_OK;
}

void resetBioRDBSaveState(void) {
    server.bio_repl_transfer_size = 0;
    server.bio_repl_transfer_read = 0;
    server.replica_bio_disk_save_state = REPL_BIO_DISK_SAVE_STATE_NONE;
}

/* In disk-based replication, replica will open a temp db file to store the RDB file.
 * Before entering the REPL_STATE_TRANSFER or after entering the REPL_STATE_TRANSFER,
 * if an error occurs, we need to clean up related resources, such as closing the tmp
 * file fd and deleting the temp file.
 *
 * Noted that repl_transfer_fd and repl_transfer_tmpfile should be set/unset together. */
void cleanupTransferResources(void) {
    if (server.repl_transfer_fd == -1) {
        serverAssert(server.repl_transfer_tmpfile == NULL);
        return;
    }

    serverAssert(server.repl_transfer_tmpfile != NULL);
    close(server.repl_transfer_fd);
    bg_unlink(server.repl_transfer_tmpfile);
    zfree(server.repl_transfer_tmpfile);
    server.repl_transfer_tmpfile = NULL;
    server.repl_transfer_fd = -1;
}

/* This function can be called when a non blocking connection is currently
 * in progress to undo it.
 * Never call this function directly, use cancelReplicationHandshake() instead.
 */
void undoConnectWithPrimary(void) {
    if (server.repl_transfer_s == NULL) return;

    connClose(server.repl_transfer_s);
    server.repl_transfer_s = NULL;
    server.repl_full_sync_start_time = 0;
}

/* Abort the async download of the bulk dataset while SYNC-ing with primary.
 * Never call this function directly, use cancelReplicationHandshake() instead.
 */
void replicationAbortSyncTransfer(void) {
    undoConnectWithPrimary();
    cleanupTransferResources();
    server.repl_full_sync_start_time = 0;
}

/* This function aborts a non blocking replication attempt if there is one
 * in progress, by canceling the non-blocking connect attempt or
 * the initial bulk transfer.
 *
 * If there was a replication handshake in progress 1 is returned and
 * the replication state (server.repl_state) set to REPL_STATE_CONNECT.
 *
 * Otherwise, zero is returned and no operation is performed at all. */
int cancelReplicationHandshake(int reconnect) {
    if (bioPendingJobsOfType(BIO_RDB_SAVE)) {
        /* Wait for the disk-saving bio thread to notice the abort flag
         * and exit. If it is blocked in a socket read this stalls the
         * main thread for up to repl_syncio_timeout. */
        server.replica_bio_abort_save = 1;
        bioDrainWorker(BIO_RDB_SAVE);
        server.replica_bio_abort_save = 0;
    }
    resetBioRDBSaveState();
    if (server.repl_rdb_channel_state != REPL_DUAL_CHANNEL_STATE_NONE) {
        replicationAbortDualChannelSyncTransfer();
    }
    if (server.repl_state == REPL_STATE_TRANSFER) {
        replicationAbortSyncTransfer();
        server.repl_state = REPL_STATE_CONNECT;
    } else if (server.repl_state == REPL_STATE_CONNECTING || replicaIsInHandshakeState()) {
        undoConnectWithPrimary();
        server.repl_state = REPL_STATE_CONNECT;
    } else {
        return 0;
    }
    repl_handshake_cancellations++;

    /* Abort the transient replica target before reconnecting. On C_ERR no
     * topology primary is known yet; the reconnect below then retries the
     * replica, and a later abort succeeds once gossip provides a primary. */
    if (server.cluster_syncing_from_replica && server.cluster_enabled) {
        replicationAbortSyncFromReplica();
    }

    if (!reconnect) return 1;

    /* try to re-connect without waiting for replicationCron, this is needed
     * for the "diskless loading short read" test. */
    serverLog(LL_NOTICE, "Reconnecting to PRIMARY %s:%d after failure", server.primary_host, server.primary_port);
    connectWithPrimary();

    return 1;
}

/* Returns true if server.cached_primary already matches our current replication
 * ID and offset. */
static bool cachedPrimaryMatchesMyself(void) {
    return server.cached_primary != NULL && server.cached_primary->repl_data->reploff == server.primary_repl_offset &&
           memcmp(server.cached_primary->repl_data->replid, server.replid, CONFIG_RUN_ID_SIZE) == 0;
}

/* Set replication to the specified primary address and port. */
void replicationSetPrimary(char *ip, int port, int full_sync_required, bool disconnect_blocked) {
    int was_primary = server.primary_host == NULL;
    /* With a partial resync this node keeps the same history and can go on
     * serving a sync-from-replica. A full sync decides again when its RDB is
     * loaded. Replicas in the middle of such a sync named the previous
     * primary, so they are disconnected either way. */
    if (full_sync_required)
        replicationStopServingSyncFromReplica();
    else
        replicationDisconnectSyncFromReplicaClients();

    sdsfree(server.primary_host);
    server.primary_host = NULL;
    if (server.primary) {
        /* When joining 'myself' to a new primary, set the dont_cache_primary flag
         * if a full sync is required. This happens when 'myself' was previously
         * part of a different shard from the new primary. Since 'myself' does not
         * have the replication history of the shard it is joining, clearing the
         * cached primary is necessary to ensure proper replication behavior. */
        server.primary->flag.dont_cache_primary = full_sync_required;
        /* The primary may be the client running this command, which is still
         * in use until the command returns. */
        if (server.primary == server.current_client)
            freeClientAsync(server.primary);
        else
            freeClient(server.primary);
    }

    replyBlockingClearPrimaryState(was_primary);
    /* Setting primary_host only after the call to freeClient since it calls
     * replicationHandlePrimaryDisconnection which can trigger a re-connect
     * directly from within that call. */
    server.primary_host = sdsnew(ip);
    server.primary_port = port;

    /* Clients blocked in primary, now replica.
     * Note that we need to set the new primary first
     * since unblocking clients require redirecting to the new primary */
    if (disconnect_blocked)
        disconnectOrRedirectAllBlockedClients();

    /* Update oom_score_adj */
    setOOMScoreAdj(-1);

    /* Here we don't disconnect with replicas, since they may hopefully be able
     * to partially resync with us. We will disconnect with replicas and force
     * them to resync with us when changing replid on partially resync with new
     * primary, or finishing transferring RDB and preparing loading DB on full
     * sync with new primary. */

    cancelReplicationHandshake(0);

    /* Before destroying our primary state, create a cached primary using
     * our own parameters, to later PSYNC with the new primary. */
    if (full_sync_required) {
        replicationDiscardCachedPrimary();
    } else if (was_primary && !cachedPrimaryMatchesMyself()) {
        /* In cluster mode a restarted replica also gets here, since
         * primary_host isn't set at startup. loadDataFromDisk() may already
         * have restored a cached primary with our replid and offset, in the
         * DB of the replication stream. Keep it: a PSYNC continues the stream
         * without a SELECT, while a synthesized one would be in DB 0. A cached
         * primary with another replid or offset is from an earlier point of
         * our history, e.g. one cached late after REPLICAOF NO ONE, and must
         * not be used to PSYNC. */
        replicationDiscardCachedPrimary();
        replicationCachePrimaryUsingMyself();
    }

    /* Fire the role change modules event. */
    moduleFireServerEvent(VALKEYMODULE_EVENT_REPLICATION_ROLE_CHANGED, VALKEYMODULE_EVENT_REPLROLECHANGED_NOW_REPLICA,
                          NULL);

    /* Fire the primary link modules event. */
    if (server.repl_state == REPL_STATE_CONNECTED)
        moduleFireServerEvent(VALKEYMODULE_EVENT_PRIMARY_LINK_CHANGE, VALKEYMODULE_SUBEVENT_PRIMARY_LINK_DOWN, NULL);

    server.repl_state = REPL_STATE_CONNECT;
    /* Allow trying dual-channel-replication with the new primary. If new primary doesn't
     * support dual-channel-replication, we will set to 0 afterwards. */
    serverLog(LL_NOTICE, "Connecting to PRIMARY %s:%d", server.primary_host, server.primary_port);
    connectWithPrimary();
}

/* Cancel replication, setting the instance as a primary itself. */
void replicationUnsetPrimary(void) {
    /* A primary has no replication source, so a sync from a replica cannot survive
     * this. Clear it first: the teardown below runs the abort paths, which
     * must not see a sync from a replica without a cluster primary to fall back to
     * (CLUSTER RESET removes the primary node before promoting myself). */
    replicationDiscardSyncFromReplica();
    if (server.primary_host == NULL) return; /* Nothing to do. */

    /* Fire the primary link modules event. */
    if (server.repl_state == REPL_STATE_CONNECTED)
        moduleFireServerEvent(VALKEYMODULE_EVENT_PRIMARY_LINK_CHANGE, VALKEYMODULE_SUBEVENT_PRIMARY_LINK_DOWN, NULL);

    /* Clear primary_host first, since the freeClient calls
     * replicationHandlePrimaryDisconnection which can attempt to re-connect. */
    sdsfree(server.primary_host);
    server.primary_host = NULL;
    if (server.primary && server.primary == server.current_client) {
        /* The primary is running this command, so it is still in use until the
         * command returns. Free it then instead of caching it. */
        server.primary->flag.dont_cache_primary = 1;
        freeClientAsync(server.primary);
    } else if (server.primary) {
        freeClient(server.primary);
    }
    replicationDiscardCachedPrimary();
    cancelReplicationHandshake(0);
    /* When a replica is turned into a primary, the current replication ID
     * (that was inherited from the primary at synchronization time) is
     * used as secondary ID up to the current offset, and a new replication
     * ID is created to continue with a new replication history. */
    shiftReplicationId();
    /* Disconnecting all the replicas is required: we need to inform replicas
     * of the replication ID change (see shiftReplicationId() call). However
     * the replicas will be able to partially resync with us, so it will be
     * a very fast reconnection. */
    disconnectReplicas();
    replFreeStreamReader();
    server.repl_state = REPL_STATE_NONE;

    /* Serve nothing as a primary that is not on disk yet. */
    replyBlockingOnPromotion();

    /* We need to make sure the new primary will start the replication stream
     * with a SELECT statement. This is forced after a full resync, but
     * with PSYNC version 2, there is no need for full resync after a
     * primary switch. */
    server.replicas_eldb = -1;

    /* Update oom_score_adj */
    setOOMScoreAdj(-1);

    /* Once we turn from replica to primary, we consider the starting time without
     * replicas (that is used to count the replication backlog time to live) as
     * starting from now. Otherwise, the backlog will be freed after a
     * failover if replicas do not connect immediately. */
    server.repl_no_replicas_since = server.unixtime;

    /* Reset down time so it'll be ready for when we turn into replica again. */
    server.repl_down_since = 0;

    /* Reset full sync complete duration since we are no longer a replica */
    server.repl_full_sync_complete_duration_ms = -1;

    /* Fire the role change modules event. */
    moduleFireServerEvent(VALKEYMODULE_EVENT_REPLICATION_ROLE_CHANGED, VALKEYMODULE_EVENT_REPLROLECHANGED_NOW_PRIMARY,
                          NULL);

    /* Restart the AOF subsystem in case we shut it down during a sync when
     * we were still a replica. */
    if (server.aof_enabled && server.aof_state == AOF_OFF) restartAOFAfterSYNC();

    /* Cancel any ongoing atomic slot migrations */
    clusterCleanSlotImportsOnPromotion();
}

/* This function is called when the replica lose the connection with the
 * primary into an unexpected way. */
void replicationHandlePrimaryDisconnection(void) {
    /* If the transient connection to the replica drops after RDB load, reconnect to
     * the real primary immediately instead of retrying the replica. If no
     * topology primary is known yet, the replica stays the target and the
     * reconnect loop retries it until gossip provides a primary.
     *
     * Only a link that reached REPL_STATE_CONNECTED is the link to that replica. In
     * any other state this is the deferred free of an earlier primary client
     * (see below), which must not abort the handshake with the replica. */
    if (server.cluster_syncing_from_replica && server.cluster_enabled && server.repl_state == REPL_STATE_CONNECTED) {
        replicationAbortSyncFromReplica();
    }

    /* Fire the primary link modules event. */
    if (server.repl_state == REPL_STATE_CONNECTED)
        moduleFireServerEvent(VALKEYMODULE_EVENT_PRIMARY_LINK_CHANGE, VALKEYMODULE_SUBEVENT_PRIMARY_LINK_DOWN, NULL);

    server.primary = NULL;

    /* If the primary link is lost while a dual-channel sync is streaming its
     * local buffer, abort the transfer so streaming stops cleanly. */
    if (server.repl_state == REPL_STATE_CONNECTED && server.repl_rdb_channel_state != REPL_DUAL_CHANNEL_STATE_NONE) {
        replicationAbortDualChannelSyncTransfer();
    }

    /* freeClient(primary) can be deferred via freeClientAsync when the client
     * has pending IO. By the time we run in that deferred context,
     * replicationUnsetPrimary()/replicationSetPrimary() may have already
     * finalized replication state. Only transition to REPL_STATE_CONNECT if
     * we were genuinely connected (REPL_STATE_CONNECTED) and primary_host is
     * still set. Otherwise, this is a stale deferred free and we must not
     * clobber the current state. */
    if (server.repl_state == REPL_STATE_CONNECTED && server.primary_host) {
        server.repl_state = REPL_STATE_CONNECT;
        server.repl_down_since = server.unixtime;
    } else if (server.repl_state == REPL_STATE_CONNECTED) {
        /* primary_host is NULL: deliberate unset in progress. */
        server.repl_state = REPL_STATE_NONE;
        server.repl_down_since = server.unixtime;
    }
    /* Any other repl_state means the state machine already moved on
     * (e.g. REPL_STATE_CONNECT, CONNECTING, NONE) — leave it untouched. */

    /* Tear down the replication stream reader so a later (possibly
     * uncompressed) primary stream isn't fed into stale frame state.
     * Idempotent when no reader exists. */
    replFreeStreamReader();

    /* We lost connection with our primary, don't disconnect replicas yet,
     * maybe we'll be able to PSYNC with our primary later. We'll disconnect
     * the replicas only if we'll have to do a full resync with our primary. */

    /* Try to re-connect immediately rather than wait for replicationCron
     * waiting 1 second may risk backlog being recycled. */
    if (server.repl_state == REPL_STATE_CONNECT && server.primary_host) {
        serverLog(LL_NOTICE, "Reconnecting to PRIMARY %s:%d", server.primary_host, server.primary_port);
        connectWithPrimary();
    }
}

void replicaofCommand(client *c) {
    /* REPLICAOF is not allowed in cluster mode as replication is automatically
     * configured using the current address of the primary node. */
    if (server.cluster_enabled) {
        addReplyError(c, "REPLICAOF not allowed in cluster mode.");
        return;
    }

    if (server.failover_state != NO_FAILOVER) {
        addReplyError(c, "REPLICAOF not allowed while failing over.");
        return;
    }

    /* The special host/port combination "NO" "ONE" turns the instance
     * into a primary. Otherwise, the new primary address is set. */
    if (!strcasecmp(objectGetVal(c->argv[1]), "no") && !strcasecmp(objectGetVal(c->argv[2]), "one")) {
        if (server.primary_host) {
            replicationUnsetPrimary();
            sds client = catClientInfoShortString(sdsempty(), c, server.hide_user_data_from_log);
            serverLog(LL_NOTICE, "PRIMARY MODE enabled (user request from '%s')", client);
            sdsfree(client);
        }
    } else {
        long port;

        if (c->flag.replica_or_monitor) {
            /* If a client is already a replica they cannot run this command,
             * because it involves flushing all replicas (including this
             * client) */
            addReplyError(c, "Command is not valid when client is a replica.");
            return;
        }

        if (getRangeLongFromObjectOrReply(c, c->argv[2], 0, 65535, &port, "Invalid master port") != C_OK) return;

        /* Check if we are already attached to the specified primary */
        if (server.primary_host && !strcasecmp(server.primary_host, objectGetVal(c->argv[1])) && server.primary_port == port) {
            serverLog(LL_NOTICE, "REPLICAOF would result into synchronization "
                                 "with the primary we are already connected "
                                 "with. No operation performed.");
            addReplySds(c, sdsnew("+OK Already connected to specified "
                                  "master\r\n"));
            return;
        }
        /* There was no previous primary or the user specified a different one,
         * we can continue. */
        replicationSetPrimary(objectGetVal(c->argv[1]), port, 0, true);
        sds client = catClientInfoShortString(sdsempty(), c, server.hide_user_data_from_log);
        serverLog(LL_NOTICE, "REPLICAOF %s:%d enabled (user request from '%s')", server.primary_host,
                  server.primary_port, client);
        sdsfree(client);
    }
    addReply(c, shared.ok);
}

/* ROLE command: provide information about the role of the instance
 * (primary or replica) and additional information related to replication
 * in an easy to process format. */
void roleCommand(client *c) {
    if (server.sentinel_mode) {
        sentinelRoleCommand(c);
        return;
    }

    if (server.primary_host == NULL) {
        listIter li;
        listNode *ln;
        void *mbcount;
        int replicas = 0;

        addReplyArrayLen(c, 3);
        addReplyBulkCBuffer(c, "master", 6);
        addReplyLongLong(c, server.primary_repl_offset);
        mbcount = addReplyDeferredLen(c);
        listRewind(server.replicas, &li);
        while ((ln = listNext(&li))) {
            client *replica = ln->value;
            char ip[NET_IP_STR_LEN], *replica_addr = replica->repl_data->replica_addr;

            if (!replica_addr) {
                if (connAddrPeerName(replica->conn, ip, sizeof(ip), NULL) == -1) continue;
                replica_addr = ip;
            }
            if (replica->repl_data->repl_state != REPLICA_STATE_ONLINE) continue;
            addReplyArrayLen(c, 3);
            addReplyBulkCString(c, replica_addr);
            addReplyBulkLongLong(c, replica->repl_data->replica_listening_port);
            addReplyBulkLongLong(c, replica->repl_data->repl_ack_off);
            replicas++;
        }
        setDeferredArrayLen(c, mbcount, replicas);
    } else {
        char *replica_state = NULL;

        addReplyArrayLen(c, 5);
        addReplyBulkCBuffer(c, "slave", 5);
        addReplyBulkCString(c, server.primary_host);
        addReplyLongLong(c, server.primary_port);
        if (replicaIsInHandshakeState()) {
            replica_state = "handshake";
        } else {
            switch (server.repl_state) {
            case REPL_STATE_NONE: replica_state = "none"; break;
            case REPL_STATE_CONNECT: replica_state = "connect"; break;
            case REPL_STATE_CONNECTING: replica_state = "connecting"; break;
            case REPL_STATE_TRANSFER: replica_state = "sync"; break;
            case REPL_STATE_CONNECTED: replica_state = "connected"; break;
            default: replica_state = "unknown"; break;
            }
        }
        addReplyBulkCString(c, replica_state);
        addReplyLongLong(c, server.primary ? server.primary->repl_data->reploff : -1);
    }
}

/* Send a REPLCONF ACK command to the primary to inform it about the current
 * processed offset. If we are not connected with a primary, the command has
 * no effects. */
void replicationSendAck(void) {
    client *c = server.primary;

    if (c != NULL) {
        int send_fack = server.fsynced_reploff != -1;
        c->flag.primary_force_reply = 1;
        addReplyArrayLen(c, send_fack ? 5 : 3);
        addReplyBulkCString(c, "REPLCONF");
        addReplyBulkCString(c, "ACK");
        addReplyBulkLongLong(c, c->repl_data->reploff);
        if (send_fack) {
            addReplyBulkCString(c, "FACK");
            addReplyBulkLongLong(c, server.fsynced_reploff);
        }
        c->flag.primary_force_reply = 0;

        /* Accumulation from above replies must be reset back to 0 manually,
         * as this subroutine does not invoke resetClient(). */
        c->net_output_bytes_curr_cmd = 0;
    }
}

/* ---------------------- PRIMARY CACHING FOR PSYNC -------------------------- */

/* In order to implement partial synchronization we need to be able to cache
 * our primary's client structure after a transient disconnection.
 * It is cached into server.cached_primary and flushed away using the following
 * functions. */

/* This function is called by freeClient() in order to cache the primary
 * client structure instead of destroying it. freeClient() will return
 * ASAP after this function returns, so every action needed to avoid problems
 * with a client that is really "suspended" has to be done by this function.
 *
 * The other functions that will deal with the cached primary are:
 *
 * replicationDiscardCachedPrimary() that will make sure to kill the client
 * as for some reason we don't want to use it in the future.
 *
 * replicationResurrectCachedPrimary() that is used after a successful PSYNC
 * handshake in order to reactivate the cached primary.
 */
void replicationCachePrimary(client *c) {
    serverAssert(server.primary != NULL && server.cached_primary == NULL);
    serverLog(LL_NOTICE, "Caching the disconnected primary state.");

    /* Unlink the client from the server structures. */
    unlinkClient(c);

    /* Reset the primary client so that's ready to accept new commands:
     * we want to discard the non processed query buffers and non processed
     * offsets, including pending transactions, already populated arguments,
     * pending outputs to the primary. */
    sdsclear(server.primary->querybuf);
    server.primary->qb_pos = 0;
    server.primary->qb_applied = 0;
    server.primary->repl_data->repl_applied = 0;
    server.primary->repl_data->read_reploff = server.primary->repl_data->reploff;
    if (c->flag.multi) discardTransaction(c);
    releaseReplyReferences(c);
    resetLastWrittenBuf(c);
    listEmpty(c->reply);
    c->reply_bytes = 0;
    c->bufpos = 0;
    resetClient(c);
    resetClientIOState(c);
    c->reqtype = 0;
    c->multibulklen = 0;
    c->bulklen = -1;
    discardCommandQueue(c);

    /* Save the primary. Server.primary will be set to null later by
     * replicationHandlePrimaryDisconnection(). */
    server.cached_primary = server.primary;

    /* Invalidate the Peer ID cache. */
    if (c->peerid) {
        sdsfree(c->peerid);
        c->peerid = NULL;
    }
    /* Invalidate the Sock Name cache. */
    if (c->sockname) {
        sdsfree(c->sockname);
        c->sockname = NULL;
    }

    /* Caching the primary happens instead of the actual freeClient() call,
     * so make sure to adjust the replication state. This function will
     * also set server.primary to NULL. */
    replicationHandlePrimaryDisconnection();
}

/* This function is called when a primary is turned into a replica, in order to
 * create from scratch a cached primary for the new client, that will allow
 * to PSYNC with the replica that was promoted as the new primary after a
 * failover.
 *
 * Assuming this instance was previously the primary instance of the new primary,
 * the new primary will accept its replication ID, and potential also the
 * current offset if no data was lost during the failover. So we use our
 * current replication ID and offset in order to synthesize a cached primary. */
void replicationCachePrimaryUsingMyself(void) {
    serverLog(LL_NOTICE, "Before turning into a replica, using my own primary parameters "
                         "to synthesize a cached primary: I may be able to synchronize with "
                         "the new primary with just a partial transfer.");

    /* This will be used to populate the field server.primary->repl_data->reploff
     * by replicationCreatePrimaryClient(). We'll later set the created
     * primary as server.cached_primary, so the replica will use such
     * offset for PSYNC. */
    server.primary_initial_offset = server.primary_repl_offset;

    /* The primary client we create can be set to any DBID when we turn into
     * a replica, because the new primary will start its replication stream
     * with SELECT. A caller that continues a stream without a SELECT, like a
     * replica restored from an RDB file, selects the DB of the stream. */
    replicationCreatePrimaryClient(NULL, -1);

    /* Use our own ID / offset. */
    memcpy(server.primary->repl_data->replid, server.replid, sizeof(server.replid));

    /* Set as cached primary. */
    unlinkClient(server.primary);
    server.cached_primary = server.primary;
    server.primary = NULL;
}

/* Free a cached primary, called when there are no longer the conditions for
 * a partial resync on reconnection. */
void replicationDiscardCachedPrimary(void) {
    if (server.cached_primary == NULL) return;

    serverLog(LL_NOTICE, "Discarding previously cached primary state.");
    server.cached_primary->flag.primary = 0;
    freeClient(server.cached_primary);
    server.cached_primary = NULL;
}

/* Replication: Replica side.
 * This method performs the necessary steps to establish a connection with the primary server.
 * It sets private data, updates flags, and fires an event to notify modules about the primary link change. */
void establishPrimaryConnection(void) {
    connSetPrivateData(server.primary->conn, server.primary);
    server.primary->flag.close_after_reply = 0;
    server.primary->flag.close_asap = 0;
    clientSetUser(server.primary, NULL, 1);
    server.primary->last_interaction = server.unixtime;
    server.repl_state = REPL_STATE_CONNECTED;
    server.repl_down_since = 0;

    /* Fire the primary link modules event. */
    moduleFireServerEvent(VALKEYMODULE_EVENT_PRIMARY_LINK_CHANGE, VALKEYMODULE_SUBEVENT_PRIMARY_LINK_UP, NULL);
}

/* Replication: Replica side.
 * Turn the cached primary into the current primary, using the file descriptor
 * passed as argument as the socket for the new primary.
 *
 * This function is called when successfully setting up a partial resynchronization
 * so the stream of data that we'll receive will start from where this
 * primary left. */
void replicationResurrectCachedPrimary(connection *conn) {
    server.primary = server.cached_primary;
    server.cached_primary = NULL;
    server.primary->conn = conn;

    /* The PSYNC succeeded, so the writes this node tracked as not yet durable
     * are part of the new primary's history. */
    replyBlockingClearDatasetState();

    establishPrimaryConnection();
    /* Re-add to the list of clients. */
    linkClient(server.primary);
    replicationSteadyStateInit();
}

/* Replication: Replica side.
 * Prepare replica to steady state.
 * prerequisite: server.primary is already initialized and linked in client list. */
void replicationSteadyStateInit(void) {
    if (connSetReadHandler(server.primary->conn, readQueryFromClient)) {
        serverLog(LL_WARNING, "Error resurrecting the cached primary, impossible to add the readable handler: %s",
                  strerror(errno));
        freeClientAsync(server.primary); /* Close ASAP. */
    }

    /* We may also need to install the write handler as well if there is
     * pending data in the write buffers. */
    if (clientHasPendingReplies(server.primary)) {
        if (connSetWriteHandler(server.primary->conn, sendReplyToClient)) {
            serverLog(LL_WARNING, "Error resurrecting the cached primary, impossible to add the writable handler: %s",
                      strerror(errno));
            freeClientAsync(server.primary); /* Close ASAP. */
        }
    }
}

/* Replication: Replica side.
 * Turn the provisional primary into the current primary.
 * This function is called after dual channel sync is finished successfully. */
void replicationResurrectProvisionalPrimary(void) {
    /* Create a primary client, but do not initialize the read handler yet, as this replica still has a local buffer to
     * drain. */
    replicationCreatePrimaryClientWithHandler(server.repl_transfer_s, server.repl_provisional_primary.dbid, NULL);
    memcpy(server.primary->repl_data->replid, server.repl_provisional_primary.replid, sizeof(server.repl_provisional_primary.replid));
    server.primary->repl_data->reploff = server.repl_provisional_primary.reploff;
    server.primary->repl_data->read_reploff = server.repl_provisional_primary.read_reploff;
    server.primary_repl_offset = server.primary->repl_data->reploff;
    memcpy(server.replid, server.primary->repl_data->replid, sizeof(server.primary->repl_data->replid));
    establishPrimaryConnection();
}

/* ------------------------- MIN-REPLICAS-TO-WRITE  --------------------------- */

/* This function counts the number of replicas with lag <= min-replicas-max-lag.
 * If the option is active, the server will prevent writes if there are not
 * enough connected replicas with the specified lag (or less). */
void refreshGoodReplicasCount(void) {
    listIter li;
    listNode *ln;
    int good = 0;

    if (!server.repl_min_replicas_to_write || !server.repl_min_replicas_max_lag) return;

    listRewind(server.replicas, &li);
    while ((ln = listNext(&li))) {
        client *replica = ln->value;
        time_t lag = server.unixtime - replica->repl_data->repl_ack_time;

        if (replica->repl_data->repl_state == REPLICA_STATE_ONLINE && lag <= server.repl_min_replicas_max_lag) good++;
    }
    server.repl_good_replicas_count = good;
}

/* return true if status of good replicas is OK. otherwise, false */
int checkGoodReplicasStatus(void) {
    return server.primary_host ||                                                /* not a primary status should be OK */
           !server.repl_min_replicas_max_lag ||                                  /* Min replica max lag not configured */
           !server.repl_min_replicas_to_write ||                                 /* Min replica to write not configured */
           server.repl_good_replicas_count >= server.repl_min_replicas_to_write; /* check if we have enough replicas */
}

/* ----------------------- SYNCHRONOUS REPLICATION --------------------------
 * Synchronous replication design can be summarized in points:
 *
 * - Primary have a global replication offset, used by PSYNC.
 * - Primary increment the offset every time new commands are sent to replicas.
 * - Replicas ping back primary with the offset processed so far.
 *
 * So synchronous replication adds a new WAIT command in the form:
 *
 *   WAIT <num_replicas> <milliseconds_timeout>
 *
 * That returns the number of replicas that processed the query when
 * we finally have at least num_replicas, or when the timeout was
 * reached.
 *
 * The command is implemented in this way:
 *
 * - Every time a client processes a command, we remember the replication
 *   offset after sending that command to the replicas.
 * - When WAIT is called, we ask replicas to send an acknowledgement ASAP.
 *   The client is blocked at the same time (see blocked.c).
 * - Once we receive enough ACKs for a given offset or when the timeout
 *   is reached, the WAIT command is unblocked and the reply sent to the
 *   client.
 */

/* This just set a flag so that we broadcast a REPLCONF GETACK command
 * to all the replicas in the beforeSleep() function. Note that this way
 * we "group" all the clients that want to wait for synchronous replication
 * in a given event loop iteration, and send a single GETACK for them all. */
void replicationRequestAckFromReplicas(void) {
    server.get_ack_from_replicas = 1;
}

/* This function return client woff. If the script is currently running,
 * returns the actual client woff */
long long getClientWriteOffset(client *c) {
    if (scriptIsRunning()) {
        c = scriptGetCaller();
    }
    return c->woff;
}

/* Return the number of replicas that already acknowledged the specified
 * replication offset. */
int replicationCountAcksByOffset(long long offset) {
    listIter li;
    listNode *ln;
    int count = 0;

    listRewind(server.replicas, &li);
    while ((ln = listNext(&li))) {
        client *replica = ln->value;

        if (replica->repl_data->repl_state != REPLICA_STATE_ONLINE) continue;
        if (replica->repl_data->repl_ack_off >= offset) count++;
    }
    return count;
}

/* Return the number of replicas that already acknowledged the specified
 * replication offset being AOF fsynced. */
int replicationCountAOFAcksByOffset(long long offset) {
    listIter li;
    listNode *ln;
    int count = 0;

    listRewind(server.replicas, &li);
    while ((ln = listNext(&li))) {
        client *replica = ln->value;

        if (replica->repl_data->repl_state != REPLICA_STATE_ONLINE) continue;
        if (replica->repl_data->repl_aof_off >= offset) count++;
    }
    return count;
}

/* WAIT for N replicas to acknowledge the processing of our latest
 * write command (and all the previous commands). */
void waitCommand(client *c) {
    mstime_t timeout;
    long numreplicas, ackreplicas;
    long long offset = getClientWriteOffset(c);

    if (server.primary_host) {
        addReplyError(
            c, "WAIT cannot be used with replica instances. Please also note that if a replica is configured to be "
               "writable (which is not the default) writes to replicas are just local and are not propagated.");
        return;
    }

    /* Argument parsing. */
    if (getRangeLongFromObjectOrReply(c, c->argv[1], 0, INT_MAX, &numreplicas, NULL) != C_OK) return;
    if (getTimeoutFromObjectOrReply(c, c->argv[2], &timeout, UNIT_MILLISECONDS) != C_OK) return;

    /* First try without blocking at all. */
    ackreplicas = replicationCountAcksByOffset(offset);
    if (ackreplicas >= numreplicas || c->flag.deny_blocking) {
        addReplyLongLong(c, ackreplicas);
        return;
    }

    /* Otherwise, block the client and put it into our list of clients
     * waiting for ack from replicas. WAIT handles its own reply in
     * processClientsWaitingReplicas, so clear pending_command to avoid
     * being mistaken for a command that needs re-execution. */
    c->flag.pending_command = 0;
    blockClientForReplicaAck(c, timeout, offset, numreplicas, 0);

    /* Make sure that the server will send an ACK request to all the replicas
     * before returning to the event loop. */
    replicationRequestAckFromReplicas();
}

/* WAIT for N replicas and / or local primary to acknowledge our latest
 * write command got synced to the disk. */
void waitaofCommand(client *c) {
    mstime_t timeout;
    long numreplicas, numlocal, ackreplicas, acklocal;

    /* Argument parsing. */
    if (getRangeLongFromObjectOrReply(c, c->argv[1], 0, 1, &numlocal, NULL) != C_OK) return;
    if (getRangeLongFromObjectOrReply(c, c->argv[2], 0, INT_MAX, &numreplicas, NULL) != C_OK) return;
    if (getTimeoutFromObjectOrReply(c, c->argv[3], &timeout, UNIT_MILLISECONDS) != C_OK) return;

    if (server.primary_host) {
        addReplyError(c, "WAITAOF cannot be used with replica instances. Please also note that writes to replicas are "
                         "just local and are not propagated.");
        return;
    }
    if (numlocal && !server.aof_enabled) {
        addReplyError(c, "WAITAOF cannot be used when numlocal is set but appendonly is disabled.");
        return;
    }

    long long offset = getClientWriteOffset(c);

    /* First try without blocking at all. */
    ackreplicas = replicationCountAOFAcksByOffset(offset);
    acklocal = server.fsynced_reploff >= offset;
    if ((ackreplicas >= numreplicas && acklocal >= numlocal) || c->flag.deny_blocking) {
        addReplyArrayLen(c, 2);
        addReplyLongLong(c, acklocal);
        addReplyLongLong(c, ackreplicas);
        return;
    }

    /* Otherwise, block the client and put it into our list of clients
     * waiting for ack from replicas. WAITAOF handles its own reply in
     * processClientsWaitingReplicas, so clear pending_command to avoid
     * being mistaken for a command that needs re-execution. */
    c->flag.pending_command = 0;
    blockClientForReplicaAck(c, timeout, offset, numreplicas, numlocal);

    /* Make sure that the server will send an ACK request to all the replicas
     * before returning to the event loop. */
    replicationRequestAckFromReplicas();
}

/* This is called by unblockClient() to perform the blocking op type
 * specific cleanup. We just remove the client from the list of clients
 * waiting for replica acks. Never call it directly, call unblockClient()
 * instead. */
void unblockClientWaitingReplicas(client *c) {
    serverAssert(c->bstate->client_waiting_acks_list_node);
    listDelNode(server.clients_waiting_acks, c->bstate->client_waiting_acks_list_node);
    c->bstate->client_waiting_acks_list_node = NULL;
    updateStatsOnUnblock(c, 0, 0, 0);
}

/* Check if there are clients blocked in WAIT, WAITAOF, or WAIT_PREREPL
 * that can be unblocked since we received enough ACKs from replicas. */
void processClientsWaitingReplicas(void) {
    long long last_offset = 0;
    long long last_aof_offset = 0;
    int last_numreplicas = 0;
    int last_aof_numreplicas = 0;

    listIter li;
    listNode *ln;

    listRewind(server.clients_waiting_acks, &li);
    while ((ln = listNext(&li))) {
        int numlocal = 0;
        int numreplicas = 0;

        client *c = ln->value;
        int is_wait_aof = c->cmd->proc == waitaofCommand;

        if (is_wait_aof && c->bstate->numlocal && !server.aof_enabled) {
            addReplyError(c, "WAITAOF cannot be used when numlocal is set but appendonly is disabled.");
            unblockClient(c, 1);
            continue;
        }

        /* Every time we find a client that is satisfied for a given
         * offset and number of replicas, we remember it so the next client
         * may be unblocked without calling replicationCountAcksByOffset()
         * or calling replicationCountAOFAcksByOffset()
         * if the requested offset / replicas were equal or less. */
        if (!is_wait_aof && last_offset && last_offset >= c->bstate->reploffset &&
            last_numreplicas >= c->bstate->numreplicas) {
            numreplicas = last_numreplicas;
        } else if (is_wait_aof && last_aof_offset && last_aof_offset >= c->bstate->reploffset &&
                   last_aof_numreplicas >= c->bstate->numreplicas) {
            numreplicas = last_aof_numreplicas;
        } else {
            numreplicas = is_wait_aof ? replicationCountAOFAcksByOffset(c->bstate->reploffset)
                                      : replicationCountAcksByOffset(c->bstate->reploffset);

            /* Check if the number of replicas is satisfied. */
            if (numreplicas < c->bstate->numreplicas) continue;

            if (is_wait_aof) {
                last_aof_offset = c->bstate->reploffset;
                last_aof_numreplicas = numreplicas;
            } else {
                last_offset = c->bstate->reploffset;
                last_numreplicas = numreplicas;
            }
        }

        /* Check if the local constraint of WAITAOF is served */
        if (is_wait_aof) {
            numlocal = server.fsynced_reploff >= c->bstate->reploffset;
            if (numlocal < c->bstate->numlocal) continue;
        }

        /* Reply before unblocking, because unblock client calls reqresAppendResponse */
        if (is_wait_aof) {
            /* WAITAOF has an array reply */
            addReplyArrayLen(c, 2);
            addReplyLongLong(c, numlocal);
            addReplyLongLong(c, numreplicas);
        } else if (c->flag.pending_command) {
            c->flag.replication_done = 1;
        } else {
            addReplyLongLong(c, numreplicas);
        }

        unblockClient(c, 1);
    }
}

/* Return the replica replication offset for this instance, that is
 * the offset for which we already processed the primary replication stream. */
long long replicationGetReplicaOffset(void) {
    long long offset = 0;

    if (server.primary_host != NULL) {
        if (server.primary) {
            offset = server.primary->repl_data->reploff;
        } else if (server.cached_primary) {
            offset = server.cached_primary->repl_data->reploff;
        }
    }
    /* offset may be -1 when the primary does not support it at all, however
     * this function is designed to return an offset that can express the
     * amount of data processed by the primary, so we return a positive
     * integer. */
    if (offset < 0) offset = 0;
    return offset;
}

void handleBioThreadFinishedRDBDownload(void) {
    int bio_save_state = atomic_load_explicit(&server.replica_bio_disk_save_state, memory_order_acquire);

    /* Either no Bio sync started, or it's still in progress */
    if (bio_save_state == REPL_BIO_DISK_SAVE_STATE_NONE || bio_save_state == REPL_BIO_DISK_SAVE_STATE_IN_PROGRESS) {
        return;
    }

    /* Error during transfer */
    if (bio_save_state == REPL_BIO_DISK_SAVE_STATE_FAIL) {
        serverLog(LL_WARNING, "Replica main thread detected RDB download failure in Bio thread");
        cancelReplicationHandshake(1);
        return;
    }

    debugServerAssert(bio_save_state == REPL_BIO_DISK_SAVE_STATE_FINISHED);

    /* Bio termination detected - we can get rid of the state vars */
    off_t bio_repl_transfer_size = server.bio_repl_transfer_size;
    off_t bio_repl_transfer_read = server.bio_repl_transfer_read;
    resetBioRDBSaveState();

    serverLog(LL_NOTICE, "Replica main thread detected RDB download completion in Bio thread");

    /* Handle Bio sync success */
    serverLog(LL_NOTICE, "Loading the RDB and finalizing primary-replica sync...");
    rdbSaveInfo rsi = RDB_SAVE_INFO_INIT;
    connection *conn;
    if (server.repl_rdb_channel_state != REPL_DUAL_CHANNEL_STATE_NONE) {
        conn = server.repl_rdb_transfer_s;
    } else {
        conn = server.repl_transfer_s;
    }

    /* If the connection was cleared then the bio_save_state should've also been cleared, so we shouldn't have
     * gotten here in the first place */
    debugServerAssert(conn);

    replicaBeforeLoadPrimaryRDB(conn, 0);
    if (replicaLoadPrimaryRDBFromDisk(&rsi) == C_ERR || replicaCheckFullSyncOffsetFromRdb(&rsi) == C_ERR) {
        serverLog(LL_WARNING, "Failed to load RDB");
        cancelReplicationHandshake(1);
        return;
    }
    server.repl_transfer_size = bio_repl_transfer_size;
    server.repl_transfer_read = bio_repl_transfer_read;
    replicaAfterLoadPrimaryRDB(conn, &rsi, 1);
}

/* --------------------------- REPLICATION CRON  ---------------------------- */

/* Replication cron function, called 1 time per second. */
void replicationCron(void) {
    static long long replication_cron_loops = 0;

    /* Converge replication transports to the current repl-compression
     * setting (see the reconcile functions for the model). Paused during
     * failover so a transport change never disconnects the failover target. */
    if (server.failover_state == NO_FAILOVER) {
        reconcileUpstreamCompression();
        reconcileReplicaCompression();
    }

    /* Check failover status to see if we need to start handling the
     * failover. */
    updateFailoverStatus();

    /* Non blocking connection timeout? */
    if (server.primary_host && (server.repl_state == REPL_STATE_CONNECTING || replicaIsInHandshakeState()) &&
        (time(NULL) - server.repl_transfer_lastio) > server.repl_timeout) {
        serverLog(LL_WARNING, "Timeout connecting to the PRIMARY...");
        cancelReplicationHandshake(1);
    }

    /* Bulk transfer I/O timeout? */
    if (server.primary_host && server.repl_state == REPL_STATE_TRANSFER &&
        (time(NULL) - server.repl_transfer_lastio) > server.repl_timeout) {
        serverLog(LL_WARNING, "Timeout receiving bulk data from PRIMARY... If the problem persists try to set the "
                              "'repl-timeout' parameter in valkey.conf to a larger value.");
        cancelReplicationHandshake(1);
    }

    /* Timed out primary when we are an already connected replica? */
    if (server.primary_host && server.repl_state == REPL_STATE_CONNECTED &&
        (time(NULL) - server.primary->last_interaction) > server.repl_timeout) {
        serverLog(LL_WARNING, "PRIMARY timeout: no data nor PING received...");
        freeClient(server.primary);
    }

    /* Check if we should connect to a PRIMARY */
    if (server.repl_state == REPL_STATE_CONNECT) {
        serverLog(LL_NOTICE, "Connecting to PRIMARY %s:%d", server.primary_host, server.primary_port);
        connectWithPrimary();
    }

    /* Send ACK to primary from time to time.
     * Note that we do not send periodic acks to primary that don't
     * support PSYNC and replication offsets. */
    if (server.primary_host && server.primary && !(server.primary->flag.pre_psync)) replicationSendAck();
    replicationMaybeSwitchToPrimaryAfterSyncFromReplica();

    /* If we have attached replicas, PING them from time to time.
     * So replicas can implement an explicit timeout to primaries, and will
     * be able to detect a link disconnection even if the TCP connection
     * will not actually go down. */
    listIter li;
    listNode *ln;
    robj *ping_argv[1];

    /* First, send PING according to ping_replica_period. */
    if ((replication_cron_loops % server.repl_ping_replica_period) == 0 && listLength(server.replicas)) {
        /* Note that we don't send the PING if the clients are paused during
         * a Cluster manual failover: the PING we send will otherwise
         * alter the replication offsets of primary and replica, and will no longer
         * match the one stored into 'mf_primary_offset' state. */
        int manual_failover_in_progress =
            ((server.cluster_enabled && clusterManualFailoverTimeLimit()) || server.failover_end_time) &&
            isPausedActionsWithUpdate(PAUSE_ACTION_REPLICA);

        if (!manual_failover_in_progress) {
            ping_argv[0] = shared.ping;
            replicationFeedReplicas(-1, ping_argv, 1);
        }
    }

    /* Second, send a newline to all the replicas in pre-synchronization
     * stage, that is, replicas waiting for the primary to create the RDB file.
     *
     * Also send a newline to all the chained replicas we have, if we lost
     * connection from our primary, to keep the replicas aware that their
     * primary is online. This is needed since sub-replicas only receive proxied
     * data from top-level primaries, so there is no explicit pinging in order
     * to avoid altering the replication offsets. This special out of band
     * pings (newlines) can be sent, they will have no effect in the offset.
     *
     * The newline will be ignored by the replica but will refresh the
     * last interaction timer preventing a timeout. In this case we ignore the
     * ping period and refresh the connection once per second since certain
     * timeouts are set at a few seconds (example: PSYNC response). */
    listRewind(server.replicas, &li);
    while ((ln = listNext(&li))) {
        client *replica = ln->value;

        int is_presync =
            (replica->repl_data->repl_state == REPLICA_STATE_WAIT_BGSAVE_START ||
             (replica->repl_data->repl_state == REPLICA_STATE_WAIT_BGSAVE_END && server.rdb_write_target != RDB_WRITE_TARGET_SOCKET));

        if (is_presync) {
            connWrite(replica->conn, "\n", 1);
        }
    }

    /* Disconnect timed out replicas. */
    if (listLength(server.replicas)) {
        listIter li;
        listNode *ln;

        listRewind(server.replicas, &li);
        while ((ln = listNext(&li))) {
            client *replica = ln->value;

            if (replica->repl_data->repl_state == REPLICA_STATE_ONLINE) {
                if (replica->flag.pre_psync) continue;
                if ((server.unixtime - replica->repl_data->repl_ack_time) > server.repl_timeout) {
                    serverLog(LL_WARNING, "Disconnecting timedout replica (streaming sync): %s",
                              replicationGetReplicaName(replica));
                    freeClient(replica);
                    continue;
                }
            }
            /* We consider disconnecting only diskless replicas because disk-based replicas aren't fed
             * by the fork child so if a disk-based replica is stuck it doesn't prevent the fork child
             * from terminating. */
            if (replica->repl_data->repl_state == REPLICA_STATE_WAIT_BGSAVE_END &&
                server.rdb_write_target == RDB_WRITE_TARGET_SOCKET) {
                if (replica->repl_data->repl_last_partial_write != 0 &&
                    (server.unixtime - replica->repl_data->repl_last_partial_write) > server.repl_timeout) {
                    serverLog(LL_WARNING, "Disconnecting timedout replica (full sync): %s",
                              replicationGetReplicaName(replica));
                    freeClient(replica);
                    continue;
                }
            }
        }
    }

    /* If this is a primary without attached replicas and there is a replication
     * backlog active, in order to reclaim memory we can free it after some
     * (configured) time. Note that this cannot be done for replicas: replicas
     * without sub-replicas attached should still accumulate data into the
     * backlog, in order to reply to PSYNC queries if they are turned into
     * primaries after a failover. */
    if (listLength(server.replicas) == 0 && server.repl_backlog_time_limit && server.repl_backlog &&
        server.primary_host == NULL) {
        time_t idle = server.unixtime - server.repl_no_replicas_since;

        if (idle > server.repl_backlog_time_limit) {
            /* When we free the backlog, we always use a new
             * replication ID and clear the ID2. This is needed
             * because when there is no backlog, the primary_repl_offset
             * is not updated, but we would still retain our replication
             * ID, leading to the following problem:
             *
             * 1. We are a primary instance.
             * 2. Our replica is promoted to primary. It's repl-id-2 will
             *    be the same as our repl-id.
             * 3. We, yet as primary, receive some updates, that will not
             *    increment the primary_repl_offset.
             * 4. Later we are turned into a replica, connect to the new
             *    primary that will accept our PSYNC request by second
             *    replication ID, but there will be data inconsistency
             *    because we received writes. */
            changeReplicationId();
            clearReplicationId2();
            freeReplicationBacklog();
            serverLog(LL_NOTICE,
                      "Replication backlog freed after %d seconds "
                      "without connected replicas.",
                      (int)server.repl_backlog_time_limit);
        }
    }

    replicationStartPendingFork();

    /* Handle completion of RDB downloaded that was offloaded to a Bio thread */
    handleBioThreadFinishedRDBDownload();

    /* Remove the RDB file used for replication if the server is not running
     * with any persistence. */
    removeRDBUsedToSyncReplicas();

    /* Sanity check replication buffer, the first block of replication buffer blocks
     * must be referenced by someone, since it will be freed when not referenced,
     * otherwise, server will OOM. also, its refcount must not be more than
     * replicas number + 1(replication backlog). */
    if (listLength(server.repl_buffer_blocks) > 0) {
        replBufBlock *o = listNodeValue(listFirst(server.repl_buffer_blocks));
        serverAssert(o->refcount > 0 &&
                     o->refcount <= (int)listLength(server.replicas) + 1 + (int)raxSize(server.replicas_waiting_psync));
    }

    /* Refresh the number of replicas with lag <= min-replicas-max-lag. */
    refreshGoodReplicasCount();
    replication_cron_loops++; /* Incremented with frequency 1 HZ. */
}

/* A replica sync must not start while reply blocking waits for the initial
 * AOF rewrite to be scheduled: the sync would wait for writes to become
 * durable, which they cannot until the rewrite runs, and the rewrite cannot
 * start while the sync runs. serverCron() starts the rewrite first. */
int replicationWaitsForAofRewrite(void) {
    return isReplyBlockingEnabled() && server.aof_state == AOF_WAIT_REWRITE && server.aof_rewrite_scheduled;
}

int shouldStartChildReplication(int *mincapa_out, replCohortKey *cohort_key_out) {
    /* We should start a BGSAVE good for replication if we have replicas in
     * WAIT_BGSAVE_START state.
     *
     * In case of diskless replication, we make sure to wait the specified
     * number of seconds (according to configuration) so that other replicas
     * have the time to arrive before we start streaming. */
    if (!hasActiveSaveOrChild() && !replicationWaitsForAofRewrite()) {
        time_t idle, max_idle = 0;
        int replicas_waiting = 0;
        int mincapa = 0;
        replCohortKey cohort_key = {0};
        int first = 1;
        listNode *ln;
        listIter li;

        listRewind(server.replicas, &li);
        while ((ln = listNext(&li))) {
            client *replica = ln->value;
            if (replica->repl_data->repl_state == REPLICA_STATE_WAIT_BGSAVE_START) {
                if (first) {
                    /* Get first replica's requirements */
                    cohort_key = replicaCohortKey(replica);
                } else if (!isReplicaInCohort(replica, &cohort_key)) {
                    /* Skip replicas that don't match */
                    continue;
                }
                idle = server.unixtime - replica->last_interaction;
                if (idle > max_idle) max_idle = idle;
                replicas_waiting++;
                mincapa = first ? replica->repl_data->replica_capa : (mincapa & replica->repl_data->replica_capa);
                first = 0;
            }
        }

        if (replicas_waiting && (!server.repl_diskless_sync ||
                                 (server.repl_diskless_sync_max_replicas > 0 &&
                                  replicas_waiting >= server.repl_diskless_sync_max_replicas) ||
                                 max_idle >= server.repl_diskless_sync_delay)) {
            if (mincapa_out) *mincapa_out = mincapa;
            if (cohort_key_out) *cohort_key_out = cohort_key;
            return 1;
        }
    }

    return 0;
}

void replicationStartPendingFork(void) {
    int mincapa = -1;
    replCohortKey cohort_key;

    if (shouldStartChildReplication(&mincapa, &cohort_key)) {
        /* Start the BGSAVE. The called function may start a
         * BGSAVE with socket target or disk target depending on the
         * configuration and replicas capabilities and requirements. */
        startBgsaveForReplication(mincapa, &cohort_key);
    }
}

/* Find replica at IP:PORT from replica list */
static client *findReplica(char *host, int port) {
    listIter li;
    listNode *ln;
    client *replica;

    listRewind(server.replicas, &li);
    while ((ln = listNext(&li))) {
        replica = ln->value;
        char ip[NET_IP_STR_LEN], *replicaip = replica->repl_data->replica_addr;

        if (!replicaip) {
            if (connAddrPeerName(replica->conn, ip, sizeof(ip), NULL) == -1) continue;
            replicaip = ip;
        }

        if (!strcasecmp(host, replicaip) && (port == replica->repl_data->replica_listening_port)) return replica;
    }

    return NULL;
}

const char *getFailoverStateString(void) {
    switch (server.failover_state) {
    case NO_FAILOVER: return "no-failover";
    case FAILOVER_IN_PROGRESS: return "failover-in-progress";
    case FAILOVER_WAIT_FOR_SYNC: return "waiting-for-sync";
    default: return "unknown";
    }
}

/* Resets the internal failover configuration, this needs
 * to be called after a failover either succeeds or fails
 * as it includes the client unpause. */
void clearFailoverState(bool success) {
    server.failover_end_time = 0;
    server.force_failover = 0;
    zfree(server.target_replica_host);
    server.target_replica_host = NULL;
    server.target_replica_port = 0;
    server.failover_state = NO_FAILOVER;
    if (success) disconnectOrRedirectAllBlockedClients();
    unpauseActions(PAUSE_DURING_FAILOVER);
}

/* Abort an ongoing failover if one is going on. */
void abortFailover(const char *err) {
    if (server.failover_state == NO_FAILOVER) return;

    if (server.target_replica_host) {
        serverLog(LL_NOTICE, "FAILOVER to %s:%d aborted: %s", server.target_replica_host, server.target_replica_port,
                  err);
    } else {
        serverLog(LL_NOTICE, "FAILOVER to any replica aborted: %s", err);
    }
    if (server.failover_state == FAILOVER_IN_PROGRESS) {
        replicationUnsetPrimary();
    }
    clearFailoverState(false);
}

/*
 * FAILOVER [TO <HOST> <PORT> [FORCE]] [ABORT] [TIMEOUT <timeout>]
 *
 * This command will coordinate a failover between the primary and one
 * of its replicas. The happy path contains the following steps:
 * 1) The primary will initiate a client pause write, to stop replication
 * traffic.
 * 2) The primary will periodically check if any of its replicas has
 * consumed the entire replication stream through acks.
 * 3) Once any replica has caught up, the primary will itself become a replica.
 * 4) The primary will send a PSYNC FAILOVER request to the target replica, which
 * if accepted will cause the replica to become the new primary and start a sync.
 *
 * FAILOVER ABORT is the only way to abort a failover command, as replicaof
 * will be disabled. This may be needed if the failover is unable to progress.
 *
 * The optional arguments [TO <HOST> <IP>] allows designating a specific replica
 * to be failed over to.
 *
 * FORCE flag indicates that even if the target replica is not caught up,
 * failover to it anyway. This must be specified with a timeout and a target
 * HOST and IP.
 *
 * TIMEOUT <timeout> indicates how long should the primary wait for
 * a replica to sync up before aborting. If not specified, the failover
 * will attempt forever and must be manually aborted.
 */
void failoverCommand(client *c) {
    if (!clusterAllowFailoverCmd(c)) {
        return;
    }

    /* Handle special case for abort */
    if ((c->argc == 2) && !strcasecmp(objectGetVal(c->argv[1]), "abort")) {
        if (server.failover_state == NO_FAILOVER) {
            addReplyError(c, "No failover in progress.");
            return;
        }

        abortFailover("Failover manually aborted");
        addReply(c, shared.ok);
        return;
    }

    long timeout_in_ms = 0;
    int force_flag = 0;
    long port = 0;
    char *host = NULL;

    /* Parse the command for syntax and arguments. */
    for (int j = 1; j < c->argc; j++) {
        if (!strcasecmp(objectGetVal(c->argv[j]), "timeout") && (j + 1 < c->argc) && timeout_in_ms == 0) {
            if (getLongFromObjectOrReply(c, c->argv[j + 1], &timeout_in_ms, NULL) != C_OK) return;
            if (timeout_in_ms <= 0) {
                addReplyError(c, "FAILOVER timeout must be greater than 0");
                return;
            }
            j++;
        } else if (!strcasecmp(objectGetVal(c->argv[j]), "to") && (j + 2 < c->argc) && !host) {
            if (getLongFromObjectOrReply(c, c->argv[j + 2], &port, NULL) != C_OK) return;
            host = objectGetVal(c->argv[j + 1]);
            j += 2;
        } else if (!strcasecmp(objectGetVal(c->argv[j]), "force") && !force_flag) {
            force_flag = 1;
        } else {
            addReplyErrorObject(c, shared.syntaxerr);
            return;
        }
    }

    if (server.failover_state != NO_FAILOVER) {
        addReplyError(c, "FAILOVER already in progress.");
        return;
    }

    if (server.primary_host) {
        addReplyError(c, "FAILOVER is not valid when server is a replica.");
        return;
    }

    if (listLength(server.replicas) == 0) {
        addReplyError(c, "FAILOVER requires connected replicas.");
        return;
    }

    if (force_flag && (!timeout_in_ms || !host)) {
        addReplyError(c, "FAILOVER with force option requires both a timeout "
                         "and target HOST and IP.");
        return;
    }

    /* If a replica address was provided, validate that it is connected. */
    if (host) {
        client *replica = findReplica(host, port);

        if (replica == NULL) {
            addReplyError(c, "FAILOVER target HOST and PORT is not "
                             "a replica.");
            return;
        }

        /* Check if requested replica is online */
        if (replica->repl_data->repl_state != REPLICA_STATE_ONLINE) {
            addReplyError(c, "FAILOVER target replica is not online.");
            return;
        }

        server.target_replica_host = zstrdup(host);
        server.target_replica_port = port;
        serverLog(LL_NOTICE, "FAILOVER requested to %s:%ld.", host, port);
    } else {
        serverLog(LL_NOTICE, "FAILOVER requested to any replica.");
    }

    mstime_t now = commandTimeSnapshot();
    if (timeout_in_ms) {
        server.failover_end_time = now + timeout_in_ms;
    }

    server.force_failover = force_flag;
    server.failover_state = FAILOVER_WAIT_FOR_SYNC;
    /* Cluster failover will unpause eventually */
    pauseActions(PAUSE_DURING_FAILOVER, LLONG_MAX, PAUSE_ACTIONS_CLIENT_WRITE_SET);
    addReply(c, shared.ok);
}

/* Failover cron function, checks coordinated failover state.
 *
 * Implementation note: The current implementation calls replicationSetPrimary()
 * to start the failover request, but blocked clients are no longer processed during
 * failover. Instead, their handling is deferred and performed later in clearFailoverState().
 */
void updateFailoverStatus(void) {
    if (server.failover_state != FAILOVER_WAIT_FOR_SYNC) return;
    mstime_t now = server.mstime;

    /* Check if failover operation has timed out */
    if (server.failover_end_time && server.failover_end_time <= now) {
        if (server.force_failover) {
            serverLog(LL_NOTICE, "FAILOVER to %s:%d time out exceeded, failing over.", server.target_replica_host,
                      server.target_replica_port);
            server.failover_state = FAILOVER_IN_PROGRESS;
            /* If timeout has expired force a failover if requested. */
            replicationSetPrimary(server.target_replica_host, server.target_replica_port, 0, false);
            return;
        } else {
            /* Force was not requested, so timeout. */
            abortFailover("Replica never caught up before timeout");
            return;
        }
    }

    /* Check to see if the replica has caught up so failover can start */
    client *replica = NULL;
    if (server.target_replica_host) {
        replica = findReplica(server.target_replica_host, server.target_replica_port);
    } else {
        listIter li;
        listNode *ln;

        listRewind(server.replicas, &li);
        /* Find any replica that has matched our repl_offset */
        while ((ln = listNext(&li))) {
            replica = ln->value;
            if (replica->repl_data->repl_ack_off == server.primary_repl_offset) {
                char ip[NET_IP_STR_LEN], *replicaaddr = replica->repl_data->replica_addr;

                if (!replicaaddr) {
                    if (connAddrPeerName(replica->conn, ip, sizeof(ip), NULL) == -1) continue;
                    replicaaddr = ip;
                }

                /* We are now failing over to this specific node */
                server.target_replica_host = zstrdup(replicaaddr);
                server.target_replica_port = replica->repl_data->replica_listening_port;
                break;
            }
        }
    }

    /* We've found a replica that is caught up */
    if (replica && (replica->repl_data->repl_ack_off == server.primary_repl_offset)) {
        server.failover_state = FAILOVER_IN_PROGRESS;
        serverLog(LL_NOTICE, "Failover target %s:%d is synced, failing over.", server.target_replica_host,
                  server.target_replica_port);
        /* Designated replica is caught up, failover to it. */
        replicationSetPrimary(server.target_replica_host, server.target_replica_port, 0, false);
    }
}
