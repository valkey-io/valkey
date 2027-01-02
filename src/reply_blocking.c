#include "server.h"
#include "zmalloc.h"
#include "script.h"
#include "forkless.h"
#include <stdatomic.h>

/* Forward declaration from module.h to avoid pulling in full module internals. */
int moduleClientIsBlockedOnKeys(client *c);

/* Set while processEventsWhileBlocked() runs the event loop (networking.c). */
extern int ProcessingEventsWhileBlocked;

/*============================ Internal prototypes ========================= */
static void resetPreExecutionOffset(struct client *c);
static void resetPosition(preExecutionOffsetPosition *pos);
static void recordReplyPosition(struct client *c, preExecutionOffsetPosition *pos);
static void blockClientAtPosition(client *c, const preExecutionOffsetPosition *pos, const long long blockingReplOffset);
static void trackCommandPreExecutionPosition(struct client *c);
static int unblockClientWaitingAck(struct client *c);
static bool clientEligibleForResponseTracking(client *c);
static void unblockFirstResponse(const struct client *c);
static inline int isCommandReplicatedToMonitors(void);
static void finalizeMonitors(client *c, long long blockingReplOffset);
static int isBlockingNeededForOffset(const struct client *c, long long offset);
static long long getSingleCommandBlockingOffsetForReplicatingCommand(client *c);
static long long getSingleCommandBlockingOffsetForNonReplicatingCommand(client *c);
static long long getSingleCommandBlockingOffsetForConsistentWrites(client *c);
static void replyBlockingResetPrimaryState(bool is_free_clients_needed);

/* The client whose command recorded the MONITOR positions, or NULL. Commands
 * that run while it yields (busy script, module yield) leave them alone. */
static client *monitor_snapshot_owner = NULL;

/* Set at demotion when writes this node made as a primary are still not
 * durable; cleared when the resync replaces the dataset (or a PSYNC adopts it)
 * and on promotion. See replyBlockingDeniesStaleReads(). */
static bool demoted_with_undurable_writes = false;

/* Set when a placeholder was stamped at an offset that is already durable, so
 * no later ack would release it. See notifyReplyBlockingProgress(). */
static bool placeholder_stamped_durable = false;

static bool anyDatabaseDirty(void) {
    for (int i = 0; i < server.dbnum; i++) {
        if (server.db[i] != NULL && server.db[i]->dirty_repl_offset != -1) return true;
    }
    return false;
}


/*================================= Utility functions ======================== */

/* Returns the replication offset acknowledged by the AOF fsync subsystem,
 * i.e. the most recent offset whose data has been persisted to disk.
 *
 * Uses fsynced_reploff_pending directly instead of fsynced_reploff so that
 * when async AOF flushing is used (BIO threads), the latest fsync progress
 * is observed immediately rather than waiting for the next beforeSleep()
 * iteration to copy it into fsynced_reploff. Falls back to fsynced_reploff
 * if pending is still 0 but a non-zero fsynced_reploff has been recorded
 * (e.g. after server load). */
static long long aofAckedOffset(void) {
    long long fsynced_offset = atomic_load_explicit(&server.fsynced_reploff_pending, memory_order_relaxed);
    if (fsynced_offset == 0 && server.fsynced_reploff > 0) {
        fsynced_offset = server.fsynced_reploff;
    }
    return fsynced_offset;
}

/* Utility function to determine whether AOF is configured for synchronous
 * reply-blocking — i.e. AOF is enabled and appendfsync is set to always. */
int isAofReplyBlockingEnabled(void) {
    return server.aof_state != AOF_OFF && server.aof_fsync == AOF_FSYNC_ALWAYS;
}

/* Returns the replication offset that is durable in the local AOF: the
 * fsynced offset, or the value frozen by DEBUG reply-blocking-pause. Returns
 * primary_repl_offset when AOF reply blocking is not in effect. */
long long getAofDurableOffset(void) {
    if (!isAofReplyBlockingEnabled()) {
        return server.primary_repl_offset;
    }
    /* While the initial rewrite after CONFIG SET appendonly yes runs, fsyncs go
     * to an INCR file the manifest does not reference yet, so nothing new is
     * durable until the rewrite completes. Hold at what was already released,
     * like beforeSleep() holds fsynced_reploff for WAITAOF. */
    if (server.aof_state == AOF_WAIT_REWRITE) {
        return server.reply_blocking.previous_acked_offset;
    }
    if (server.reply_blocking.aof_paused) {
        /* Paused: durable up to the frozen offset (raised by DEBUG
         * reply-blocking-ack), but never past what is really fsynced. */
        long long fsynced = aofAckedOffset();
        return fsynced < server.reply_blocking.aof_paused_offset ? fsynced : server.reply_blocking.aof_paused_offset;
    }
    return aofAckedOffset();
}

/* Returns the consensus offset that client replies are held against. The
 * only provider is the local AOF. */
long long getDurablyCommittedOffset(void) {
    return getAofDurableOffset();
}

/* Durable data-write offset for reply-blocking and Pub/Sub dependency tracking.
 * Tracks only real data writes (PROPAGATE_AOF ops and ASM slot imports),
 * excluding ephemeral replication-only commands (PUBLISH, SPUBLISH, PING,
 * REPLCONF GETACK, CLUSTER SETSLOT) so non-durable replication traffic never
 * stalls client replies or Pub/Sub pushes behind later AOF fsyncs. */
long long replyBlockingCurrentWriteOffset(void) {
    return server.reply_blocking.last_data_write_repl_offset;
}

void replyBlockingRecordDataWrite(void) {
    server.reply_blocking.last_data_write_repl_offset = server.primary_repl_offset;
}

/* Pause AOF reply-blocking progress (via DEBUG command).
 * The current AOF-acked offset is captured and frozen — any writes after
 * the pause point will block until reply-blocking is resumed and catches up. */
void pauseAofReplyBlocking(void) {
    /* Snapshot the current acked offset before pausing so that writes
     * already acknowledged remain unblocked. */
    server.reply_blocking.aof_paused_offset = aofAckedOffset();
    server.reply_blocking.aof_paused = true;
    serverLog(LL_NOTICE, "Paused AOF reply-blocking (frozen at offset %lld)",
              server.reply_blocking.aof_paused_offset);
}

/* While paused, acknowledge up to offset, so tests can release one write and
 * keep a later one held. getAofDurableOffset() still caps it at what is
 * really fsynced, so a write not yet on disk is released once it is. */
int ackPausedAofReplyBlocking(long long offset) {
    if (!server.reply_blocking.aof_paused) return C_ERR;
    if (offset > server.reply_blocking.aof_paused_offset) server.reply_blocking.aof_paused_offset = offset;
    notifyReplyBlockingProgress();
    return C_OK;
}

/* Resume AOF reply-blocking progress (via DEBUG command).
 * After resuming, triggers a reply-blocking progress check to unblock any
 * clients that can now proceed. */
void resumeAofReplyBlocking(void) {
    server.reply_blocking.aof_paused = false;
    notifyReplyBlockingProgress();
    serverLog(LL_NOTICE, "Resumed AOF reply-blocking");
}

/* Utility function to determine whether reply-blocking is enabled.
 * Reply-blocking is enabled when the BIO AOF offload path is active and the
 * AOF subsystem is configured for synchronous reply-blocking (appendonly +
 * appendfsync always). */
int isReplyBlockingEnabled(void) {
    return server.bio_aof_offload_enabled && isAofReplyBlockingEnabled();
}

int isPrimaryReplyBlockingEnabled(void) {
    return isReplyBlockingEnabled() && iAmPrimary();
}

/*================================= Client management ======================== */

static void resetPosition(preExecutionOffsetPosition *pos) {
    pos->recorded = false;
    pos->reply_block = NULL;
    pos->byte_offset = 0;
}

static void resetPreExecutionOffset(struct client *c) {
    resetPosition(&c->reply_blocking_state.offset);
}


/* Record the current end of c's output in *pos. */
static void recordReplyPosition(struct client *c, preExecutionOffsetPosition *pos) {
    /* A recorded position means the reply may be held, which needs the
     * per-client lists. A client created while reply blocking was off (e.g.
     * while a replica's AOF was stopped to load the primary's RDB) has none,
     * and an AOF restart turns the feature on without visiting every client. */
    replyBlockingClientInit(c);
    pos->reply_block = NULL;
    pos->byte_offset = 0;
    list *reply = c->reply;
    int bufpos = c->bufpos;

    if (reply != NULL && listLength(reply) > 0) {
        listNode *last_reply_block = listLast(reply);
        clientReplyBlock *tail = listNodeValue(last_reply_block);
        pos->reply_block = last_reply_block;
        pos->byte_offset = tail->used;
        /* In an encoded buffer the next reply could extend the current payload
         * header across the boundary; a write capped at the boundary would then
         * stop in the middle of it. Start a new header instead. */
        tail->last_header = NULL;
    } else if (bufpos > 0) {
        pos->byte_offset = bufpos;
    }
    c->last_header = NULL;
    pos->recorded = true;
}

static void trackCommandPreExecutionPosition(struct client *c) {
    recordReplyPosition(c, &c->reply_blocking_state.offset);
}

/* A completed write is about to free a reply block of c that it sent in full
 * (or reset the static buffer, when reply_block is NULL). A position recorded
 * there marks the end of that block, and nothing has been appended after it,
 * so the same boundary is now the start of whatever follows. */
static void movePositionPastFreedOutput(preExecutionOffsetPosition *pos, listNode *reply_block) {
    if (!pos->recorded || pos->reply_block != reply_block) return;
    pos->reply_block = reply_block ? reply_block->next : NULL;
    pos->byte_offset = 0;
}

void replyBlockingBeforeWrittenOutputFreed(client *c, listNode *reply_block) {
    movePositionPastFreedOutput(&c->reply_blocking_state.offset, reply_block);
    movePositionPastFreedOutput(&c->reply_blocking_state.monitor_hold, reply_block);
}

/* If the client is on clients_waiting_ack, remove it and clear waiting_ack_node. */
static int unblockClientWaitingAck(struct client *c) {
    if (c->reply_blocking_state.waiting_ack_node == NULL) return 0;
    listDelNode(server.reply_blocking.clients_waiting_ack, c->reply_blocking_state.waiting_ack_node);
    c->reply_blocking_state.waiting_ack_node = NULL;
    return 1;
}

/* Lazily initialize a client's reply-blocking state (idempotent). */
void replyBlockingClientInit(client *c) {
    if (!isReplyBlockingEnabled()) {
        return;
    }
    if (c->reply_blocking_state.blocked_responses == NULL) {
        c->reply_blocking_state.blocked_responses = listCreate();
        listSetFreeMethod(c->reply_blocking_state.blocked_responses, zfree);
        resetPreExecutionOffset(c);
        c->reply_blocking_state.current_command_repl_offset = -1;
        c->reply_blocking_state.deferred_block_offset = -1;
    }
}

void replyBlockingClientReset(client *c) {
    /* waiting_ack_node is set iff the client is on clients_waiting_ack. */
    debugServerAssert(c->reply_blocking_state.waiting_ack_node == NULL ||
                      listNodeValue(c->reply_blocking_state.waiting_ack_node) == c);
    if (unblockClientWaitingAck(c)) {
        server.reply_blocking.clients_disconnected_before_unblocking++;
    }

    if (c->reply_blocking_state.blocked_responses != NULL) {
        listRelease(c->reply_blocking_state.blocked_responses);
        c->reply_blocking_state.blocked_responses = NULL;
    }

    if (monitor_snapshot_owner == c) finalizeMonitors(c, -1);
    resetPreExecutionOffset(c);
    c->reply_blocking_state.current_command_repl_offset = -1;
}

static bool isClientDoingTransaction(client *c) {
    return c->cmd->proc == execCommand || IS_SCRIPT_CALL_CMD(c->cmd);
}

static bool clientEligibleForResponseTracking(client *c) {
    serverAssert(iAmPrimary());

    if (c->cmd == NULL) return false;

    /* A fake client (a module's VM_Call temp client, a script client) has no
     * connection to hold a reply on, and may be pooled and reused while it
     * would still be on clients_waiting_ack. */
    if (c->flag.fake) return false;

    bool is_keyspace_global_cmd = IS_KEYSPACE_GLOBAL(c->cmd);

    /* A module command may read or write keys whatever flags it declares
     * (many declare neither "write" nor "readonly", some are "admin"), and
     * stock appendfsync always fsyncs before any of its replies, so it is
     * always tracked. */
    if (c->cmd->module_cmd != NULL) return true;

    if ((c->cmd->flags & CMD_ADMIN) && !(c->cmd->flags & CMD_WRITE) && !is_keyspace_global_cmd) {
        return false;
    }

    return ((c->cmd->flags & (CMD_WRITE | CMD_READONLY)) || isClientDoingTransaction(c) || is_keyspace_global_cmd ||
            isFunctionStoreRWCommand(c));
}

/* True for a MONITOR client while a command it is recording is still running.
 * Its output for that command has no boundary until finalize, and finalize
 * needs the recorded position to still exist, so nothing is written to it in
 * the meantime (e.g. from processEventsWhileBlocked() during a busy script). */
bool isMonitorOutputHeld(const client *c) {
    return c->flag.monitor && c->reply_blocking_state.monitor_hold.recorded;
}

/* Record each MONITOR's COB position for client c's command. */
static void snapshotMonitors(client *c) {
    if (monitor_snapshot_owner != NULL || !isCommandReplicatedToMonitors()) return;
    monitor_snapshot_owner = c;
    listNode *ln;
    listIter li;
    listRewind(server.monitors, &li);
    while ((ln = listNext(&li))) {
        client *monitor = ln->value;
        /* A monitor running the command is held by its own position. */
        if (monitor == c) continue;
        /* An in-flight IO write may still complete and free the block the
         * position points at; replyBlockingBeforeWrittenOutputFreed() then
         * moves the position. While held, the monitor is not written at all
         * (see clientHasPendingReplies() and writeToClient()). */
        recordReplyPosition(monitor, &monitor->reply_blocking_state.monitor_hold);
    }
}

/* Apply the boundary for client c's command to every MONITOR (offset -1: no
 * hold) and let them write again. A no-op unless c recorded the positions. */
static void finalizeMonitors(client *c, long long blockingReplOffset) {
    if (monitor_snapshot_owner != c) return;
    monitor_snapshot_owner = NULL;
    listNode *ln;
    listIter li;
    listRewind(server.monitors, &li);
    while ((ln = listNext(&li))) {
        client *monitor = ln->value;
        preExecutionOffsetPosition *hold = &monitor->reply_blocking_state.monitor_hold;
        if (!hold->recorded) continue;
        if (blockingReplOffset != -1 && isPrimaryReplyBlockingEnabled()) {
            blockClientAtPosition(monitor, hold, blockingReplOffset);
        }
        resetPosition(hold);
        /* Writes skipped while held dropped it from the pending-write queue. */
        if (clientHasPendingReplies(monitor)) putClientInPendingWriteQueue(monitor);
    }
}

/* Check if we only allow client to receive up to a certain
 * position in the client reply buffer. */
inline bool isClientReplyBufferLimited(client *c) {
    return c->reply_blocking_state.blocked_responses != NULL &&
           listLength(c->reply_blocking_state.blocked_responses) > 0;
}

/*================================= Response blocking ======================= */

/* Record metrics when blocking a response. */
static inline void initCmdMetrics(const client *c, struct blockedResponse *br) {
    if (!c->cmd) {
        /* If client command is NULL, eg Monitor clients, we do not start the timer
         * because we do not emit metrics for this response. */
        br->blocked_command_timer = 0;
        return;
    }

    elapsedStart(&br->blocked_command_timer);

    if (c->reply_blocking_state.reply_blocking_flags & REPLY_BLOCKING_CLIENT_LAST_CMD_WRITE) {
        server.reply_blocking.write_responses_blocked++;
        br->cmd_type = REPLY_BLOCKED_CMD_WRITE;
    } else if (c->reply_blocking_state.reply_blocking_flags & REPLY_BLOCKING_CLIENT_LAST_CMD_READONLY) {
        server.reply_blocking.read_responses_blocked++;
        br->cmd_type = REPLY_BLOCKED_CMD_READ;
    } else {
        server.reply_blocking.other_responses_blocked++;
        br->cmd_type = REPLY_BLOCKED_CMD_OTHER;
    }
}


/* Block the last response if it exists in the client output buffer.
 * Returns true if a response was added after *pos and is now held. */
static bool blockLastResponseIfExist(const client *c, const preExecutionOffsetPosition *pos, const long long blocked_offset) {
    serverAssert(pos->recorded);

    bool has_new_response = false;
    listNode *disallowed_reply_block = pos->reply_block;
    size_t disallowed_byte_offset = pos->byte_offset;

    if (disallowed_reply_block == NULL) {
        if ((size_t)c->bufpos > disallowed_byte_offset) {
            has_new_response = true;
        } else if (listLength(c->reply) > 0) {
            has_new_response = true;
            disallowed_byte_offset = 0;
            disallowed_reply_block = listFirst(c->reply);
        }
    } else {
        const clientReplyBlock *last_reply_block = listNodeValue(disallowed_reply_block);
        if (last_reply_block->used > disallowed_byte_offset) {
            has_new_response = true;
        } else if (disallowed_reply_block->next != NULL) {
            has_new_response = true;
            disallowed_byte_offset = 0;
            disallowed_reply_block = disallowed_reply_block->next;
        }
    }

    if (has_new_response) {
        blockedResponse *new_block = zcalloc(sizeof(blockedResponse));
        new_block->primary_repl_offset = blocked_offset;
        new_block->disallowed_byte_offset = disallowed_byte_offset;
        new_block->disallowed_reply_block = disallowed_reply_block;
        initCmdMetrics(c, new_block);
        listAddNodeTail(c->reply_blocking_state.blocked_responses, new_block);
    }
    return has_new_response;
}


/* Update blocked-response count and wait-time metrics when unblocking br. */
static inline void processCmdMetrics(struct blockedResponse *br) {
    if (br->blocked_command_timer == 0) return; /* Do not count the response if timer is not started */

    unsigned long long duration = elapsedUs(br->blocked_command_timer);

    if (br->cmd_type == REPLY_BLOCKED_CMD_WRITE) {
        server.reply_blocking.write_responses_blocked_cumulative_time_us += duration;
        server.reply_blocking.write_responses_unblocked++;
    } else if (br->cmd_type == REPLY_BLOCKED_CMD_READ) {
        server.reply_blocking.read_responses_blocked_cumulative_time_us += duration;
        server.reply_blocking.read_responses_unblocked++;
    } else {
        server.reply_blocking.other_responses_blocked_cumulative_time_us += duration;
        server.reply_blocking.other_responses_unblocked++;
    }
}
static void unblockFirstResponse(const client *c) {
    serverAssert(c->reply_blocking_state.blocked_responses != NULL);
    if (listLength(c->reply_blocking_state.blocked_responses) > 0) {
        listNode *first = listFirst(c->reply_blocking_state.blocked_responses);
        processCmdMetrics(listNodeValue(first));
        listDelNode(c->reply_blocking_state.blocked_responses, first);
    }
}

static int isBlockingNeededForOffset(const client *c, const long long offset) {
    /* An offset at or below the last acknowledged one is already durable.
     * Holding at it would wait for the next ack to advance past it, i.e. for
     * an unrelated write (e.g. a module write that propagated nothing). */
    if (offset == -1 || offset <= server.reply_blocking.previous_acked_offset || isAofReplyBlockingEnabled() == 0) {
        return 0;
    }

    if (listLength(c->reply_blocking_state.blocked_responses) == 0)
        return 1;

    listNode *last_response = listLast(c->reply_blocking_state.blocked_responses);
    long long previous_offset = ((blockedResponse *)listNodeValue(last_response))->primary_repl_offset;
    return previous_offset < offset;
}

/* Hold c's output after *pos until blockingReplOffset is acknowledged.
 *
 * A client scheduled for async close is freed at the next beforeSleep and is
 * refused all writes until then, so there is no reply to hold. Without a
 * recorded start position (the command began before reply blocking was turned
 * on, e.g. CONFIG SET appendfsync always) there is no boundary to hold at. */
static void blockClientAtPosition(client *c, const preExecutionOffsetPosition *pos, const long long blockingReplOffset) {
    serverAssert(isPrimaryReplyBlockingEnabled());
    if (c->flag.close_asap || !pos->recorded || !isBlockingNeededForOffset(c, blockingReplOffset)) return;
    /* A MONITOR client held on another client's write has no command. */
    serverLog(LL_DEBUG, "client should be blocked at offset %lld, cmd=%s, is_write=%d", blockingReplOffset,
              c->cmd ? c->cmd->declared_name : "(none)", (c->cmd && (c->cmd->flags & CMD_WRITE)) ? 1 : 0);
    /* No new reply (CLIENT REPLY OFF/SKIP): nothing to hold. */
    if (!blockLastResponseIfExist(c, pos, blockingReplOffset)) return;
    if (c->reply_blocking_state.waiting_ack_node == NULL) {
        listAddNodeTail(server.reply_blocking.clients_waiting_ack, c);
        c->reply_blocking_state.waiting_ack_node = listLast(server.reply_blocking.clients_waiting_ack);
        server.reply_blocking.clients_blocked++;
    }
}

/* Hold c's output after its recorded pre-execution position, then clear it. */
void blockClientOnReplOffset(client *c, const long long blockingReplOffset) {
    blockClientAtPosition(c, &c->reply_blocking_state.offset, blockingReplOffset);
    resetPreExecutionOffset(c);
}

static inline int isCommandReplicatedToMonitors(void) {
    return listLength(server.monitors) && !server.loading;
}

/* Give the keys, databases, held replies and deferred tasks of the execution
 * unit that just ended their final offset, once it has propagated. */
void replyBlockingStampExecutionUnit(void) {
    long long offset = replyBlockingCurrentWriteOffset();
    stampPendingUncommittedData(offset);
    replyBlockingStampPlaceholderResponses(offset);
    /* A function write in a nested unit (VM_Call from a module timer or
     * thread) has no client command to finalize it. */
    updateFuncStoreBlockingOffsetForWrite(offset);
    certifyPendingDeferredTasks();
}

/* True while a command of a slot import client runs. Its writes reach the AOF
 * but not the replication stream: commandProcessed() proxies the import
 * stream afterwards, and only then does primary_repl_offset cover them. So
 * the unit is stamped there, after the stream is fed, not at the
 * end of the command, when the offset would still be the pre-import one. */
bool replyBlockingIsSlotImportRunning(void) {
    client *c = server.current_client;
    return c != NULL && c->slot_migration_job != NULL && isImportSlotMigrationJob(c->slot_migration_job);
}

/* Set from the end of a slot import command's unit until commandProcessed()
 * stamps it. A unit of another client can end in between (a client blocked on
 * an imported key is served by handleClientsBlockedOnKeys()); stamping then
 * would give the imported keys the pre-import offset, which may already be
 * acked. That unit's own keys and tasks wait for the import stamp instead,
 * whose offset is higher, so they are held at least as long. */
static bool slot_import_stamp_pending = false;
static bool slot_import_aof_write_pending = false;

void replyBlockingMarkSlotImportAofWrite(void) {
    slot_import_aof_write_pending = true;
}

bool replyBlockingConsumeSlotImportAofWrite(void) {
    bool pending = slot_import_aof_write_pending;
    slot_import_aof_write_pending = false;
    return pending;
}

void replyBlockingStampOrDeferExecutionUnit(void) {
    if (replyBlockingIsSlotImportRunning()) {
        slot_import_stamp_pending = true;
        return;
    }
    if (slot_import_stamp_pending) return;
    replyBlockingStampExecutionUnit();
}

void replyBlockingStampSlotImport(void) {
    slot_import_aof_write_pending = false;
    if (!slot_import_stamp_pending) return;
    slot_import_stamp_pending = false;
    replyBlockingStampExecutionUnit();
}

/* Set the real offset on replies held at the LLONG_MAX placeholder. Called
 * once the execution unit has propagated. Placeholders are always the newest
 * held response of a client, so only the tail of each list is visited. */
void replyBlockingStampPlaceholderResponses(long long offset) {
    if (!server.reply_blocking.has_placeholder_responses) return;
    server.reply_blocking.has_placeholder_responses = false;
    if (offset <= server.reply_blocking.previous_acked_offset) placeholder_stamped_durable = true;
    listIter li;
    listNode *ln;
    listRewind(server.reply_blocking.clients_waiting_ack, &li);
    while ((ln = listNext(&li))) {
        client *c = listNodeValue(ln);
        listNode *rn = listLast(c->reply_blocking_state.blocked_responses);
        while (rn) {
            blockedResponse *br = listNodeValue(rn);
            if (br->primary_repl_offset != LLONG_MAX) break;
            br->primary_repl_offset = offset;
            rn = rn->prev;
        }
    }
}

/* The timeout reply of a command blocked on keys (BLPOP and friends) is added
 * outside any command, when the client times out or gets CLIENT UNBLOCK. It
 * says the keys are empty, so hold it until the writes that left them so are
 * durable: record the position before the reply, then hold it at the highest
 * not-yet-durable offset of the keys and their databases. */
void replyBlockingBeforeTimeoutReply(client *c) {
    if (!isPrimaryReplyBlockingEnabled() || c->flag.fake) return;
    trackCommandPreExecutionPosition(c);
}

void replyBlockingAfterTimeoutReply(client *c) {
    if (!c->reply_blocking_state.offset.recorded) return;
    const long long acked = server.reply_blocking.previous_acked_offset;
    serverDb *db = c->db;
    long long offset = db->dirty_repl_offset > acked ? db->dirty_repl_offset : -1;
    if (hashtableSize(db->uncommitted_keys) > 0) {
        dictIterator *di = dictGetIterator(c->bstate->keys);
        dictEntry *de;
        while ((de = dictNext(di)) != NULL) {
            robj *key = dictGetKey(de);
            long long key_offset = getUncommittedKeyOffset(objectGetVal(key), db, acked);
            if (key_offset > offset) offset = key_offset;
        }
        dictReleaseIterator(di);
    }
    long long write_off = replyBlockingCurrentWriteOffset();
    if (offset > write_off) offset = write_off;
    blockClientOnReplOffset(c, offset);
}

/* Snapshot the COB tail just before a parked deferred reply is committed, so the
 * durability boundary lands on the bytes about to be appended. Snapshotting here
 * (rather than reusing the pre-execution snapshot) keeps the raw reply-list pointer
 * from dangling across the module-blocked window. */
void replyBlockingSnapshotBeforeDeferredReplyCommit(client *c) {
    if (!isPrimaryReplyBlockingEnabled()) return;
    if (c->reply_blocking_state.deferred_block_offset == -1) return;
    trackCommandPreExecutionPosition(c);
}

/* Apply the stashed durability boundary over the deferred reply just committed
 * into the COB (paired with the snapshot above). */
void replyBlockingApplyDeferredReplyBoundary(client *c) {
    if (c->reply_blocking_state.deferred_block_offset == -1) return;
    long long offset = c->reply_blocking_state.deferred_block_offset;
    c->reply_blocking_state.deferred_block_offset = -1;
    /* The placeholder of a re-executed pop: its unit has propagated by now. */
    long long write_off = replyBlockingCurrentWriteOffset();
    if (offset > write_off) offset = write_off;
    if (!isPrimaryReplyBlockingEnabled()) {
        resetPreExecutionOffset(c);
        return;
    }
    /* Already durable (module held the client past the ack): send now, no boundary.
     * Otherwise hold the reply until the ack advances the consensus offset. */
    if (getDurablyCommittedOffset() >= offset) {
        resetPreExecutionOffset(c);
    } else {
        blockClientOnReplOffset(c, offset);
    }
}

/* A VM_Call outside any client command (a module timer, a thread-safe context,
 * a server event) feeds MONITOR from call() with no command hook to record the
 * monitors' positions, so its lines would otherwise go out before the write is
 * durable. Inside a client command the command's own snapshot covers them. */
void replyBlockingBeforeModuleCall(client *c) {
    if (!isPrimaryReplyBlockingEnabled()) return;
    snapshotMonitors(c); /* no-op when a client command already owns it */
}

void replyBlockingAfterModuleCall(client *c) {
    if (monitor_snapshot_owner != c) return;
    long long offset = replyBlockingCurrentWriteOffset();
    if (server.also_propagate.numops > 0) {
        /* Propagated when the module's unit ends, which stamps the placeholder. */
        server.reply_blocking.has_placeholder_responses = true;
        offset = LLONG_MAX;
    } else if (getDurablyCommittedOffset() >= offset) {
        offset = -1;
    }
    finalizeMonitors(c, offset);
}

/* A module writes the reply of a client it blocked (VM_BlockClientOnKeys reply
 * callback, VM_UnblockClient reply, timeout callback or thread-safe context
 * replies) outside processCommand, so no command hook records a boundary for
 * it. moduleTryServeClientBlockedOnKey(), moduleHandleBlockedClients() and
 * moduleBlockedClientTimedOut() glue those replies into the COB between these
 * two calls. Which writes the reply depends on is not known, so, as for WAIT
 * (c->woff), assume all of them: hold it at the current offset. */
void replyBlockingSnapshotBeforeModuleReply(client *c) {
    if (!isPrimaryReplyBlockingEnabled() || c->flag.fake) return;
    trackCommandPreExecutionPosition(c);
}

void replyBlockingHoldModuleReply(client *c) {
    if (!c->reply_blocking_state.offset.recorded) return;
    if (!isPrimaryReplyBlockingEnabled()) {
        resetPreExecutionOffset(c);
        return;
    }
    /* The callback's own writes (the pop of a blocked pop) propagate when the
     * unit ends; the callers end it with postExecutionUnitOperations(), which
     * stamps the placeholder. */
    if (server.also_propagate.numops > 0) {
        server.reply_blocking.has_placeholder_responses = true;
        blockClientOnReplOffset(c, LLONG_MAX);
        return;
    }
    const long long offset = replyBlockingCurrentWriteOffset();
    if (getDurablyCommittedOffset() >= offset) {
        resetPreExecutionOffset(c);
        return;
    }
    blockClientOnReplOffset(c, offset);
}

/* A push message (client-side caching invalidation, see
 * trackingInvalidateKeyHeld(), or a pub/sub message, see pubsubAddMessage())
 * about a write that is not durable yet: record the end of the receiving
 * client's output before the message, then hold what was added at offset,
 * like a reply. LLONG_MAX is the placeholder of the current execution unit. */
void replyBlockingBeforePush(client *c, preExecutionOffsetPosition *pos) {
    if (!isPrimaryReplyBlockingEnabled() || c->flag.fake) return;
    recordReplyPosition(c, pos);
}

void replyBlockingHoldPush(client *c, preExecutionOffsetPosition *pos, long long offset) {
    if (!pos->recorded) return;
    if (offset == LLONG_MAX) server.reply_blocking.has_placeholder_responses = true;
    blockClientAtPosition(c, pos, offset);
    resetPosition(pos);
}

/* A message for the client running the command is added inside the command's
 * own output (after its reply, see shouldDeferPushMessage()), so the
 * command's boundary holds it: raise that boundary to offset. PUBLISH and
 * SPUBLISH are not tracked, so they have no boundary yet; they add nothing to
 * the output before they publish, so their start position is recorded here. */
void replyBlockingHoldCurrentCommandAt(client *c, long long offset) {
    if (!isPrimaryReplyBlockingEnabled() || c->flag.fake) return;
    if (!c->reply_blocking_state.offset.recorded) {
        trackCommandPreExecutionPosition(c);
        c->reply_blocking_state.reply_blocking_flags |= REPLY_BLOCKING_CLIENT_HOLDS_OWN_PUSH;
    }
    if (offset > c->reply_blocking_state.current_command_repl_offset) {
        c->reply_blocking_state.current_command_repl_offset = offset;
    }
}

/*================================= Unblocking ============================== */

/* Run the deferred tasks (pub/sub messages, keyspace events) covered by ack. */
static void runDeferredTasksForAck(long long ack) {
    executeDeferredTasksForAck(ack);
}

void unblockResponsesWithAckOffset(const reply_blocking_t *rb_state, const long long consensus_ack_offset) {
    serverLog(LL_DEBUG, "unblocking clients for consensus offset %lld,", consensus_ack_offset);
    listIter li, li_response;
    listNode *ln, *ln_response;
    listRewind(rb_state->clients_waiting_ack, &li);
    blockedResponse *br = NULL;
    while ((ln = listNext(&li))) {
        client *c = ln->value;

        serverAssert(c->reply_blocking_state.blocked_responses != NULL);
        listRewind(c->reply_blocking_state.blocked_responses, &li_response);
        bool unblocked_responses = false;

        while ((ln_response = listNext(&li_response))) {
            br = listNodeValue(ln_response);
            if (br->primary_repl_offset <= consensus_ack_offset) {
                unblockFirstResponse(c);
                if (unblocked_responses == false) {
                    unblocked_responses = true;
                }
            } else {
                break;
            }
        }
        if (listLength(c->reply_blocking_state.blocked_responses) == 0) {
            if (unblockClientWaitingAck(c)) {
                server.reply_blocking.clients_unblocked++;
            }
        }
        if (unblocked_responses) {
            putClientInPendingWriteQueue(c);
        }
    }

    runDeferredTasksForAck(consensus_ack_offset);
}

/*================================= Post-ack handlers ======================= */

/* The durably committed offset as last seen on the main thread, for threads
 * that must not send data past it (the forkless sync thread). LLONG_MAX when
 * reply blocking is not in effect, so nothing waits. */
static _Atomic long long durable_offset_for_threads = LLONG_MAX;

void replyBlockingPublishDurableOffset(void) {
    long long offset = isPrimaryReplyBlockingEnabled() ? getDurablyCommittedOffset() : LLONG_MAX;
    atomic_store_explicit(&durable_offset_for_threads, offset, memory_order_release);
}

/* Read the offset published by replyBlockingPublishDurableOffset(). Safe to
 * call from any thread. */
long long replyBlockingDurableOffsetForThreads(void) {
    return atomic_load_explicit(&durable_offset_for_threads, memory_order_acquire);
}

void notifyReplyBlockingProgress(void) {
    replyBlockingPublishDurableOffset();
    /* Safety net: commandProcessed() settles a deferred slot import stamp, but
     * if the import client was freed or its command aborted first, settle it
     * here, or no later unit would ever be stamped. */
    if (!ProcessingEventsWhileBlocked && !server.execution_nesting) replyBlockingStampSlotImport();
    if (!isPrimaryReplyBlockingEnabled()) {
        return;
    }

    reply_blocking_t *rb_state = &server.reply_blocking;

    /* Re-arm parked replicas on every call, independent of the consensus
     * check below: the send cap follows the AOF offset, not the consensus, and
     * a "did the offset advance" guard would fail after a demotion and
     * re-promotion, where the replication offset drops below any watermark
     * kept from the previous history. The wake is a no-op unless a replica has
     * sendable bytes and no write handler. */
    wakeReplicasForDurableProgress();

    /* Don't release held output (replies, invalidation pushes, pub/sub
     * messages) or run deferred tasks (keyspace events, cluster pub/sub
     * forwards) while a busy script or a yielding module command is in the
     * middle of its execution: other clients would observe effects
     * interleaved with it. The next regular beforeSleep catches up. */
    if (ProcessingEventsWhileBlocked || server.execution_nesting) return;

    /* Every writer ends its execution unit with postExecutionUnitOperations(),
     * which stamps the keys and tasks it registered. Anything still pending
     * here means a writer skipped it: its keys would hold reads forever. */
    debugServerAssert(server.also_propagate.numops || (!hasPendingUncommittedData() && !hasPendingDeferredTasks()));

    const long long consensus_ack_offset = getDurablyCommittedOffset();
    if (consensus_ack_offset <= rb_state->previous_acked_offset) {
        /* A task certified at an offset that is already durable (a module
         * keyspace event that follows no write) waits for no ack: run it now
         * instead of at the next write's ack, which may never come. */
        runDeferredTasksForAck(rb_state->previous_acked_offset);
        /* Likewise a placeholder stamped at an offset that is already durable
         * (an invalidation for a write that propagated nothing). */
        if (placeholder_stamped_durable) {
            placeholder_stamped_durable = false;
            unblockResponsesWithAckOffset(rb_state, rb_state->previous_acked_offset);
        }
        return;
    }

    rb_state->previous_acked_offset = consensus_ack_offset;
    drainCommittedKeys(consensus_ack_offset);
    unblockResponsesWithAckOffset(rb_state, consensus_ack_offset);
}

/*================================= Function Store Tracking ================== */

/* A FUNCTION subcommand other than HELP. Most commands have no parent, so
 * this costs one pointer check for them. */
bool isFunctionRWCommand(client *c) {
    return c->cmd->parent != NULL && c->cmd->proc != functionHelpCommand &&
           !strcmp(c->cmd->parent->declared_name, "function");
}

bool isFunctionStoreRWCommand(client *c) {
    return isFunctionRWCommand(c) || c->cmd->proc == fcallCommand || c->cmd->proc == fcallroCommand;
}

bool isUncommittedFunctionStore(void) {
    return server.reply_blocking.func_store_blocking_offset > server.reply_blocking.previous_acked_offset;
}

void handleUncommittedFunctionStore(void) {
    if (server.execution_nesting) {
        server.reply_blocking.processed_func_write_in_transaction = true;
    } else {
        server.reply_blocking.func_store_blocking_offset = replyBlockingCurrentWriteOffset();
    }
}

long long getFuncStoreBlockingOffset(void) {
    return server.reply_blocking.func_store_blocking_offset;
}

void updateFuncStoreBlockingOffsetForWrite(long long blocking_repl_offset) {
    if (server.reply_blocking.processed_func_write_in_transaction) {
        server.reply_blocking.func_store_blocking_offset = blocking_repl_offset;
        server.reply_blocking.processed_func_write_in_transaction = false;
    }
}

/*========================== Read dependency tracking ======================= */

/* Raise the reply-blocking offset of the client command being executed when it
 * looks up a key that is not durable yet. Called from lookupKey(), so it sees
 * keys the command reads that are not in its key specs: SORT BY/GET patterns,
 * keys opened by modules through the low-level key API, and the destination of
 * COPY and MOVE in another database. Reads are attributed to
 * server.current_client, the client whose command runs, also for nested
 * script and module calls. Only commands tracked for reply blocking (with a
 * recorded start position) are affected. */
void replyBlockingTrackKeyRead(serverDb *db, robj *key) {
    client *c = server.current_client;
    if (c == NULL || !c->reply_blocking_state.offset.recorded || !isPrimaryReplyBlockingEnabled()) return;

    const long long acked = server.reply_blocking.previous_acked_offset;
    long long offset = db->dirty_repl_offset > acked ? db->dirty_repl_offset : -1;
    if (hashtableSize(db->uncommitted_keys) > 0) {
        long long key_offset = getUncommittedKeyOffset(objectGetVal(key), db, acked);
        if (key_offset > offset) offset = key_offset;
    }
    if (offset > c->reply_blocking_state.current_command_repl_offset) {
        c->reply_blocking_state.current_command_repl_offset = offset;
    }
}

/*========================== Command offset calculation ===================== */

/* Process a single command that propagated something. The keys it modified are
 * tracked by signalModifiedKey(), so all that is left is the reply: hold it at
 * the post-propagation offset. That covers everything the command read too,
 * since the log is ordered. This applies to reads that propagate as well, such
 * as a lazy expiry DEL during MGET, which must not skip the check of the other
 * dirty keys they return. */
static long long getSingleCommandBlockingOffsetForReplicatingCommand(client *c) {
    if (isFunctionRWCommand(c)) {
        handleUncommittedFunctionStore();
    }

    if (!server.execution_nesting) {
        return replyBlockingCurrentWriteOffset();
    }

    return -1;
}

static long long getSingleCommandBlockingOffsetForNonReplicatingCommand(client *c) {
    long long blocking_repl_offset = -1;

    if (isFunctionStoreRWCommand(c)) {
        blocking_repl_offset = getFuncStoreBlockingOffset();
    } else if (IS_SCRIPT_CALL_READONLY_CMD(c->cmd)) {
        return -1;
    } else if (c->cmd->flags & (CMD_READONLY | CMD_WRITE)) {
        blocking_repl_offset = c->db->dirty_repl_offset;
        /* Not only a safety net: some commands depend on a key without
         * lookupKey() (DEL and UNLINK delete directly, MEMORY USAGE uses
         * dbFind()), so replyBlockingTrackKeyRead() never sees them. With no
         * uncommitted key in the db there is nothing to find, so skip the
         * key extraction, as replyBlockingTrackKeyRead() does. Commands with
         * incomplete key specs (SORT ... STORE, MIGRATE) get their keys from
         * the getkeys callback. */
        if (hashtableSize(c->db->uncommitted_keys) > 0) {
            getKeysResult result;
            initGetKeysResult(&result);
            int numkeys = getKeysFromCommandWithSpecs(c->cmd, c->argv, c->argc, GET_KEYSPEC_DEFAULT, &result);
            keyReference *keys = result.keys;

            for (int i = 0; i < numkeys; i++) {
                sds keystr = objectGetVal(c->argv[keys[i].pos]);
                long long offset = getUncommittedKeyOffset(keystr, c->db, server.reply_blocking.previous_acked_offset);
                if (offset > blocking_repl_offset) {
                    blocking_repl_offset = offset;
                }
            }

            getKeysFreeResult(&result);
        }
    }

    return blocking_repl_offset;
}

static long long getSingleCommandBlockingOffsetForConsistentWrites(struct client *c) {
    serverAssert(isPrimaryReplyBlockingEnabled());

    if (!isAofReplyBlockingEnabled())
        return -1;

    long long blocking_repl_offset = -1;
    long long write_off = replyBlockingCurrentWriteOffset();

    // Whole-keyspace commands have no key argument, so their result depends on
    // any uncommitted write anywhere. Block them on the newest offset whenever
    // any data is dirty.
    if (IS_KEYSPACE_GLOBAL(c->cmd) &&
        (listLength(server.reply_blocking.clients_waiting_ack) > 0 || hasUncommittedKeys() ||
         isUncommittedFunctionStore() || c->db->dirty_repl_offset > server.reply_blocking.previous_acked_offset)) {
        blocking_repl_offset = write_off;
    } else if ((write_off > server.reply_blocking.pre_call_replication_offset) || (server.also_propagate.numops > server.reply_blocking.pre_call_num_ops_pending_propagation)) {
        blocking_repl_offset = getSingleCommandBlockingOffsetForReplicatingCommand(c);
    } else {
        blocking_repl_offset = getSingleCommandBlockingOffsetForNonReplicatingCommand(c);
    }

    if (blocking_repl_offset <= server.reply_blocking.previous_acked_offset) {
        blocking_repl_offset = -1;
    }

    return blocking_repl_offset;
}

static void replyBlockingSetClientCmdFlags(client *c) {
    /* Transaction wrapper commands, e.g., eval, exec, fcall, should not interfere with the
     * final classification of the transaction itself as read or write. Rather the commands
     * executed inside the transaction will define if it is read or write or none. */
    if (isClientDoingTransaction(c)) return;
    if (c->cmd->flags & CMD_WRITE)
        c->reply_blocking_state.reply_blocking_flags |= REPLY_BLOCKING_CLIENT_LAST_CMD_WRITE;
    else if (c->cmd->flags & CMD_READONLY)
        c->reply_blocking_state.reply_blocking_flags |= REPLY_BLOCKING_CLIENT_LAST_CMD_READONLY;
}

/*=========================== Command hook functions ======================= */

void recordReplOffsetBaseline(struct client *c) {
    if (!isPrimaryReplyBlockingEnabled()) return;

    replyBlockingSetClientCmdFlags(c);


    server.reply_blocking.pre_call_replication_offset = replyBlockingCurrentWriteOffset();
    server.reply_blocking.pre_call_num_ops_pending_propagation = server.also_propagate.numops;
}

static bool isClientBlockedByModule(struct client *c) {
    return c->flag.blocked &&
           c->bstate &&
           c->bstate->btype == BLOCKED_MODULE &&
           !moduleClientIsBlockedOnKeys(c);
}

/* After processing a command, track the replication offset and update
 * the blocking offset for the command block. */
void computeCommandBlockingOffset(client *c) {
    serverLog(LL_DEBUG, "computeCommandBlockingOffset entered for command '%s'", c->cmd->declared_name);
    if (!isPrimaryReplyBlockingEnabled() || (c->flag.blocked && !isClientBlockedByModule(c)))
        return;

    long long current_cmd_blocking_offset = getSingleCommandBlockingOffsetForConsistentWrites(c);

    client *tracking_client = server.current_client ? server.current_client : c;

    if (current_cmd_blocking_offset > tracking_client->reply_blocking_state.current_command_repl_offset) {
        tracking_client->reply_blocking_state.current_command_repl_offset = current_cmd_blocking_offset;
    }

    /* Only a command that propagated changed a database: FLUSHALL with a
     * syntax error must not hold reads in every database. */
    if (replyBlockingCurrentWriteOffset() > server.reply_blocking.pre_call_replication_offset ||
        server.also_propagate.numops > server.reply_blocking.pre_call_num_ops_pending_propagation) {
        handleDatabaseModification(c);
    }
}

void beginCommandReplyBlocking(client *c) {
    c->reply_blocking_state.reply_blocking_flags = 0;
    c->reply_blocking_state.current_command_repl_offset = -1;
    c->reply_blocking_state.deferred_block_offset = -1;
    /* A position left from an earlier command (e.g. one that demoted the
     * server mid-transaction) may point at a freed reply block. */
    resetPreExecutionOffset(c);

    if (isPrimaryReplyBlockingEnabled() && clientEligibleForResponseTracking(c)) {
        trackCommandPreExecutionPosition(c);

        snapshotMonitors(c);
    }

    server.reply_blocking.pre_command_replication_offset = replyBlockingCurrentWriteOffset();
    server.reply_blocking.aof_only_write_in_command = false;
}

void finalizeCommandReplyBlocking(client *c) {
    if (!isPrimaryReplyBlockingEnabled() || c->cmd == NULL || c->flag.multi) {
        server.reply_blocking.aof_only_write_in_command = false;
        resetPreExecutionOffset(c);
        finalizeMonitors(c, -1);
        return;
    }

    /* A command that is not tracked is never held, even if the offset moved
     * while it ran (a REPLCONF ACK can finish a diskless sync). */
    const bool tracked = clientEligibleForResponseTracking(c) ||
                         (c->reply_blocking_state.reply_blocking_flags & REPLY_BLOCKING_CLIENT_HOLDS_OWN_PUSH);
    long long blocking_repl_offset = tracked ? c->reply_blocking_state.current_command_repl_offset : -1;
    long long write_off = replyBlockingCurrentWriteOffset();
    bool aof_only_write = server.reply_blocking.aof_only_write_in_command;
    server.reply_blocking.aof_only_write_in_command = false;

    /* A tracked command that propagated is held at the post-propagation offset,
     * not only CMD_WRITE ones: a read can propagate a lazy expiry DEL. Built-in
     * admin commands that are neither writes nor keyspace-global are not
     * tracked, so they are not held. */
    if ((write_off > server.reply_blocking.pre_command_replication_offset || aof_only_write) && tracked &&
        c->cmd->proc != syncCommand && c->cmd->proc != clusterCommand && c->cmd->proc != shutdownCommand) {
        blocking_repl_offset = write_off;
    }

    /* A key read in the same unit that modified it still carries the LLONG_MAX
     * placeholder when the read is checked. The unit has ended by now, so the
     * key's final offset is the current one. */
    if (blocking_repl_offset > write_off) {
        blocking_repl_offset = write_off;
    }

    /* A blocked command re-executed when its key became ready (BLMOVE, BLPOP)
     * runs in an execution unit of its own, which propagates only after this
     * returns. Its offset is not known yet, so hold it at the placeholder;
     * postExecutionUnitOperations() sets the real offset once the unit has
     * propagated. */
    const bool placeholder = tracked && c->flag.reexecuting_command && server.also_propagate.numops > 0;

    updateFuncStoreBlockingOffsetForWrite(write_off);

    if (c->flag.blocked && isDeferredReplyEnabled(c) && listLength(c->deferred_reply) > 0) {
        /* A module blocked the client on its KSN callback, so the reply is parked in the
         * deferred buffer, not the COB. Stash the offset and apply the boundary when the
         * reply is committed (commitDeferredReplyBuffer); block monitors now (not deferred). */
        resetPreExecutionOffset(c);
        /* A re-executed pop has not propagated yet (see above), so its own
         * offset is not known: stash the placeholder, which the commit caps at
         * the offset reached by then. */
        c->reply_blocking_state.deferred_block_offset = placeholder ? LLONG_MAX : blocking_repl_offset;
        if (placeholder) {
            /* Monitors are held now, so at the placeholder, stamped when the
             * pop's unit has propagated. */
            server.reply_blocking.has_placeholder_responses = true;
            blocking_repl_offset = LLONG_MAX;
        }
    } else if (placeholder) {
        server.reply_blocking.has_placeholder_responses = true;
        blockClientOnReplOffset(c, LLONG_MAX);
        blocking_repl_offset = LLONG_MAX;
    } else {
        blockClientOnReplOffset(c, blocking_repl_offset);
    }
    finalizeMonitors(c, blocking_repl_offset);
    /* Deferred tasks are certified by postExecutionUnitOperations(), once the
     * outermost execution unit has propagated. Certifying here would give a
     * busy script's tasks the pre-script offset when an allow-busy command
     * finishes during the yield. */
}

/*================================= Lifecycle =============================== */

void replyBlockingInit(void) {
    serverLog(LL_DEBUG, "Initializing reply-blocking subsystem");

    uncommittedKeysInitPending();

    // Have to init the handlers before using them.
    initTaskTypes();
    server.reply_blocking.previous_acked_offset = -1;
    server.reply_blocking.last_data_write_repl_offset = 0;
    server.reply_blocking.aof_only_write_in_command = false;
    slot_import_aof_write_pending = false;
    aofClearSyncNextFlush();
    server.reply_blocking.clients_waiting_ack = listCreate();
    postCommitTaskInitLists();
    server.reply_blocking.clients_blocked = 0;
    server.reply_blocking.clients_unblocked = 0;
    server.reply_blocking.clients_disconnected_before_unblocking = 0;
    server.reply_blocking.read_responses_blocked = 0;
    server.reply_blocking.write_responses_blocked = 0;
    server.reply_blocking.other_responses_blocked = 0;
    server.reply_blocking.read_responses_unblocked = 0;
    server.reply_blocking.write_responses_unblocked = 0;
    server.reply_blocking.other_responses_unblocked = 0;
    server.reply_blocking.read_responses_blocked_cumulative_time_us = 0;
    server.reply_blocking.write_responses_blocked_cumulative_time_us = 0;
    server.reply_blocking.other_responses_blocked_cumulative_time_us = 0;

    server.reply_blocking.func_store_blocking_offset = -1;
    server.reply_blocking.processed_func_write_in_transaction = false;

    server.reply_blocking.aof_paused = false;
    server.reply_blocking.aof_paused_offset = 0;

    server.reply_blocking.in_post_commit_task_execution = false;
}

void replyBlockingCleanup(void) {
    if (server.reply_blocking.clients_waiting_ack != NULL) {
        listRelease(server.reply_blocking.clients_waiting_ack);
        server.reply_blocking.clients_waiting_ack = NULL;
    }

    uncommittedKeysCleanupPending();

    postCommitTaskCleanupLists();

    clearAllUncommittedKeys();
}

/* Disconnect clients waiting for reply-blocking ack. Async: the client that
 * issued the role change can be on this list and is still executing. */
static void freeClientsWaitingAck(reply_blocking_t *rb_state) {
    listIter li;
    listNode *ln;
    listRewind(rb_state->clients_waiting_ack, &li);
    while ((ln = listNext(&li))) {
        client *c = listNodeValue(ln);
        c->reply_blocking_state.waiting_ack_node = NULL;
        rb_state->clients_disconnected_before_unblocking++;
        freeClientAsync(c);
    }
    listEmpty(rb_state->clients_waiting_ack);
}

/* Make everything written so far durable before it is released. A forced
 * flush waits for an in-flight BIO write+fsync and writes the rest of the AOF
 * buffer; the fsync covers modes that would otherwise defer it (everysec).
 * With AOF off, stopAppendOnly() has already flushed and fsynced. */
static void syncAofBeforeRelease(void) {
    if (server.aof_state == AOF_OFF || server.aof_fd == -1) return;
    flushAppendOnlyFile(1);
    if (valkey_fsync(server.aof_fd) == -1) {
        serverLog(LL_WARNING, "Failed to fsync the AOF before releasing held replies: %s", strerror(errno));
    }
}

/* During the initial AOF rewrite (CONFIG SET appendonly yes, or an AOF restart
 * after a full sync that could not adopt the RDB) fsyncs go to a temp INCR file
 * that no manifest references, so nothing of the dataset is durable until the
 * rewrite completes. Mark every database dirty so its reads wait for it. */
static void holdReadsUntilInitialRewriteDone(void) {
    if (server.aof_state != AOF_WAIT_REWRITE) return;
    long long write_off = replyBlockingCurrentWriteOffset();
    for (int i = 0; i < server.dbnum; i++) {
        if (server.db[i] != NULL) server.db[i]->dirty_repl_offset = write_off;
    }
}

/* A replica writes its AOF synchronously and tracks no dirty keys, so once it
 * is promoted its reads are served right away. Write and fsync what it
 * received from its primary first, so nothing it serves as a primary is
 * still in aof_buf. A write offloaded before a demotion can still be in
 * flight, and this waits for it too. */
void replyBlockingOnPromotion(void) {
    demoted_with_undurable_writes = false; /* a primary holds such reads again */
    server.reply_blocking.last_data_write_repl_offset = server.primary_repl_offset;
    if (!isReplyBlockingEnabled()) {
        /* Tracking kept across a disable on the demoted node (see
         * replyBlockingReset()) has no use on a primary with the feature off. */
        replyBlockingClearDatasetState();
        return;
    }
    syncAofBeforeRelease();
    holdReadsUntilInitialRewriteDone();
}

/* Stop tracking durability on this primary. Turning the feature off releases
 * held replies and runs every deferred task once the AOF is synced. On
 * demotion the held writes may not survive: every client with something held
 * for them (a reply, a tracking invalidation, a pub/sub message or a MONITOR
 * line) is disconnected, and the keyspace events still waiting are dropped. A
 * client-side cache drops its keys when its connection is lost, so a
 * disconnected tracking client is not left stale. */
static void replyBlockingResetPrimaryState(bool is_free_clients_needed) {
    if (is_free_clients_needed) {
        executeAllDeferredTasks(false);
        freeClientsWaitingAck(&server.reply_blocking);
    } else {
        syncAofBeforeRelease();
        unblockResponsesWithAckOffset(&server.reply_blocking, LLONG_MAX);
        executeAllDeferredTasks(true);
    }
    serverAssert(listLength(server.reply_blocking.clients_waiting_ack) == 0);
}

/* Drop the tracking of not-yet-durable writes: uncommitted keys, dirty
 * databases and the function store offset. They describe a history this node
 * may not keep, so they are not cleared at demotion (the replica cap kept those
 * writes from any replica, so whether they survive is not known yet). Instead
 * they are cleared once it is: when a full sync replaces the dataset, and when
 * a PSYNC succeeds, which makes them part of the new primary's history. Left
 * in place, they would hold reads after a re-promotion until the new history
 * passed the old offsets. */
void replyBlockingClearDatasetState(void) {
    clearAllUncommittedKeys();
    demoted_with_undurable_writes = false;
    server.reply_blocking.func_store_blocking_offset = -1;
    server.reply_blocking.processed_func_write_in_transaction = false;
}

/* On demotion, nothing past the durable offset may reach anyone: the new
 * primary does not have it, and a crash would lose it. Held replies are
 * dropped with their clients (replyBlockingResetPrimaryState()). The rest is
 * handled here: replicas were held at the durable offset, but as a replica we
 * no longer cap what they are sent, so disconnect them, and cancel a forkless
 * sync that waits for the durable offset before its EOF. They resync once we
 * are connected to the new primary. A client a module blocked on a keyspace
 * event holds its reply in the deferred buffer, not on clients_waiting_ack,
 * so it is dropped here too. */
static void dropUndurableTailOnDemotion(void) {
    long long durable = getDurablyCommittedOffset();
    long long write_off = replyBlockingCurrentWriteOffset();
    if (durable >= write_off) return;
    serverLog(LL_NOTICE,
              "Demoted with writes not durable yet (durable offset %lld, data-write offset %lld): "
              "disconnecting replicas",
              durable, write_off);
    forklessSaveCancelReplicaSync();
    disconnectReplicas();

    listIter li;
    listNode *ln;
    listRewind(server.clients, &li);
    while ((ln = listNext(&li))) {
        client *c = listNodeValue(ln);
        if (c->reply_blocking_state.deferred_block_offset > durable) {
            c->reply_blocking_state.deferred_block_offset = -1;
            server.reply_blocking.clients_disconnected_before_unblocking++;
            freeClientAsync(c);
        }
    }
}

/* Clear the primary-only reply-blocking state when this node becomes a
 * replica. was_primary is true when it was a primary just before. */
void replyBlockingClearPrimaryState(bool was_primary) {
    slot_import_aof_write_pending = false;
    server.reply_blocking.aof_only_write_in_command = false;
    if (!isReplyBlockingEnabled()) {
        server.reply_blocking.last_data_write_repl_offset = 0;
        return;
    }
    if (was_primary) {
        /* Drain already-durable tracking so demoted_with_undurable_writes is
         * only set when undurable writes remain. */
        long long durable = getDurablyCommittedOffset();
        drainCommittedKeys(durable);
        if (server.reply_blocking.func_store_blocking_offset <= durable) server.reply_blocking.func_store_blocking_offset = -1;
        demoted_with_undurable_writes =
            hasUncommittedKeys() || anyDatabaseDirty() || server.reply_blocking.func_store_blocking_offset != -1;
        dropUndurableTailOnDemotion();
    }
    server.reply_blocking.last_data_write_repl_offset = 0;
    replyBlockingResetPrimaryState(true);
    /* Our offset now follows the new primary and may drop below the acked
     * watermark, which would then never be exceeded after a re-promotion. */
    server.reply_blocking.previous_acked_offset = -1;
}

/* True on a node that is not a primary but still tracks writes it made as a
 * primary that are not durable (it was demoted before they were fsynced).
 * Replicas hold no replies, so such a node would serve values that a crash, or
 * the resync with the new primary, discards. Reads are refused instead, as with
 * replica-serve-stale-data no, until replyBlockingClearDatasetState() runs (full
 * sync or PSYNC) or a re-promotion makes the node hold them again. The check is
 * coarse: any not-yet-durable key refuses every read, since the window ends
 * with the resync. */
bool replyBlockingDeniesStaleReads(void) {
    return demoted_with_undurable_writes && !iAmPrimary();
}

sds genReplyBlockingInfoString(sds info) {
    if (!isReplyBlockingEnabled()) {
        info = sdscatprintf(info, "reply_blocking_enabled:0\r\n");
        return info;
    }

    info = sdscatprintf(info,
                        "reply_blocking_enabled:1\r\n"
                        "reply_blocking_read_blocked_count:%llu\r\n"
                        "reply_blocking_write_blocked_count:%llu\r\n"
                        "reply_blocking_clients_waiting_ack:%lu\r\n"
                        "reply_blocking_clients_disconnected_before_unblocking:%llu\r\n"
                        "reply_blocking_uncommitted_keys:%llu\r\n"
                        "reply_blocking_previous_acked_offset:%lld\r\n"
                        "reply_blocking_primary_repl_offset:%lld\r\n"
                        "reply_blocking_last_data_write_repl_offset:%lld\r\n",
                        server.reply_blocking.read_responses_blocked,
                        server.reply_blocking.write_responses_blocked,
                        listLength(server.reply_blocking.clients_waiting_ack),
                        server.reply_blocking.clients_disconnected_before_unblocking,
                        getNumberOfUncommittedKeys(),
                        server.reply_blocking.previous_acked_offset,
                        server.primary_repl_offset,
                        server.reply_blocking.last_data_write_repl_offset);

    return info;
}

// Reset related resources when enabling/disabling reply-blocking.
void replyBlockingReset(void) {
    /* The durable offset restarts from 0 on an appendonly toggle; re-seed the
     * acked watermark from the next progress notification. */
    server.reply_blocking.previous_acked_offset = -1;
    server.reply_blocking.last_data_write_repl_offset = server.primary_repl_offset;
    server.reply_blocking.aof_only_write_in_command = false;
    slot_import_aof_write_pending = false;
    if (isReplyBlockingEnabled()) {
        /* Nothing written before the feature was on is tracked: replies already
         * queued (the write that ran with it off, a GET of a key written under
         * everysec, an EXEC that turned it on) carry no boundary. Make the next
         * flush the stock synchronous write+fsync, which runs before replies
         * are sent, so all of it is on disk first. */
        aofSyncNextFlush();
        /* A replica holds no replies and never drains this state. */
        if (iAmPrimary()) {
            holdReadsUntilInitialRewriteDone();
            uncommittedKeysMarkAllDbsDirtyInCurrentUnit();
        }
        server.reply_blocking.pre_command_replication_offset = replyBlockingCurrentWriteOffset();
        listIter li;
        listNode *ln;
        listRewind(server.clients, &li);
        while ((ln = listNext(&li)) != NULL) {
            client *c = listNodeValue(ln);
            replyBlockingClientInit(c);
        }
    } else {
        /* Stock Valkey (flag off, nothing ever tracked) must not pay a forced
         * AOF write and fsync on every CONFIG SET appendfsync/appendonly. Any
         * state left from when it was on, including a write with no reply
         * (a module timer) that is still in an offloaded flush, is released
         * only once the AOF is synced. */
        bool holds_anything = listLength(server.reply_blocking.clients_waiting_ack) > 0 ||
                              hasPendingDeferredTasks() || hasPendingUncommittedData() || hasUncommittedKeys() ||
                              anyDatabaseDirty() || server.reply_blocking.func_store_blocking_offset != -1 ||
                              server.reply_blocking.has_placeholder_responses || aofIOFlushInProgress();
        for (int i = 0; i < POST_COMMIT_TASK_TYPE_MAX && !holds_anything; i++) {
            if (listLength(server.reply_blocking.tasks_waiting_ack[i]) > 0) holds_anything = true;
        }
        if (iAmPrimary()) {
            if (server.bio_aof_offload_enabled || holds_anything) replyBlockingResetPrimaryState(false);
            if (server.aof_fd == -1) aofClearSyncNextFlush();
            /* Everything held was released, placeholders included. */
            server.reply_blocking.has_placeholder_responses = false;
            /* The replica send limit is the buffer tail again; queue replicas
             * that were parked at the durable offset (a no-op if none are). */
            wakeReplicasForDurableProgress();
        }
        /* A demoted node keeps refusing reads of its undurable writes until the
         * resync, whatever the config says. */
        if (!demoted_with_undurable_writes || iAmPrimary()) replyBlockingClearDatasetState();
    }
}
