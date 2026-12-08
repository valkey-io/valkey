#include "server.h"
#include "cluster.h"
#include "zmalloc.h"
#include <stdarg.h>

/* Forward declarations from module.h to avoid pulling in full module internals
 * which has header dependency issues when included before server.h */
void moduleNotifyKeyspaceEvent(int type, const char *event, robj *key, int dbid);

/*================================= Internal Data structures ======================== */

/* Internal structure used to track replication offset and arguments needed in
 * executing task when offset has been acked by required number of replicas. */
typedef struct taskWaitingAck {
    int type; /* Task type */
    int64_t offset;
    void **argv;
} taskWaitingAck;

// Internal structure used to define all handlers for a task type
typedef struct taskWaitingAckType {
    taskWaitingAck *(*create_task)(va_list);
    void (*destroy_task)(void *);
    void (*execute_task)(const taskWaitingAck *);
} taskWaitingAckType;

static taskWaitingAckType taskTypes[POST_COMMIT_TASK_TYPE_MAX];

/*================================= Keyspace Notify Task ===================== */

// Create the keyspace notify task.
static taskWaitingAck *createKeyspaceNotifyTask(va_list ap) {
    int argc = 4; /* 4 arguments for notify function: type, event, key, dbid */
    taskWaitingAck *task = zcalloc(sizeof(taskWaitingAck));
    task->argv = zmalloc(argc * sizeof(void *));
    for (int i = 0; i < argc; i++) {
        task->argv[i] = va_arg(ap, void *);
    }

    /* Copy the event string (argv[1]) because the caller (especially modules)
     * may free the original string after this function returns. */
    char *event = (char *)task->argv[1];
    if (event) {
        task->argv[1] = zstrdup(event);
    }

    // Increase reference count to avoid the key from being deleted
    robj *key = (robj *)task->argv[2];
    if (key) {
        incrRefCount(key);
    }
    return task;
}

// Destroy the keyspace notify task.
static void destroyKeyspaceNotifyTask(void *ptr) {
    taskWaitingAck *task = (taskWaitingAck *)ptr;
    // Free the copied event string (argv[1])
    if (task->argv[1]) {
        zfree(task->argv[1]);
    }
    if (task->argv[2]) {
        robj *key = (robj *)task->argv[2];
        decrRefCount(key);
    }
    zfree(task->argv);
    zfree(task);
}

// Execute the keyspace notify task.
static void executeKeyspaceNotifyTask(const taskWaitingAck *task) {
    notifyKeyspaceEvent((int)(intptr_t)task->argv[0],
                        (char *)task->argv[1],
                        (robj *)task->argv[2],
                        (int)(intptr_t)task->argv[3]);
}

/*================================= Publish Task ============================= */

/* The forward of a PUBLISH/SPUBLISH message to the other cluster nodes, sent
 * once the writes before it are durable. The local subscribers got the message
 * at publish time, held in their output (see pubsubAddMessage()). */
static taskWaitingAck *createPublishTask(va_list ap) {
    /* Arguments: channel, message, sharded. */
    taskWaitingAck *task = zcalloc(sizeof(taskWaitingAck));
    task->argv = zmalloc(3 * sizeof(void *));
    for (int i = 0; i < 3; i++) task->argv[i] = va_arg(ap, void *);
    incrRefCount((robj *)task->argv[0]);
    incrRefCount((robj *)task->argv[1]);
    return task;
}

static void destroyPublishTask(void *ptr) {
    taskWaitingAck *task = (taskWaitingAck *)ptr;
    decrRefCount((robj *)task->argv[0]);
    decrRefCount((robj *)task->argv[1]);
    zfree(task->argv);
    zfree(task);
}

static void executePublishTask(const taskWaitingAck *task) {
    clusterPropagatePublish((robj *)task->argv[0], (robj *)task->argv[1], (int)(intptr_t)task->argv[2]);
}

/*================================= Task Type Registry ======================= */

void initTaskTypes(void) {
    taskTypes[POST_COMMIT_KEYSPACE_NOTIFY_TASK] = (taskWaitingAckType){
        createKeyspaceNotifyTask,
        destroyKeyspaceNotifyTask,
        executeKeyspaceNotifyTask};
    taskTypes[POST_COMMIT_PUBLISH_TASK] = (taskWaitingAckType){
        createPublishTask,
        destroyPublishTask,
        executePublishTask};
}

/* The list a task of this type is queued on. Publish tasks share the keyspace
 * notify list, so pub/sub messages keep their order. */
static int taskListIndex(int type) {
    return type == POST_COMMIT_PUBLISH_TASK ? POST_COMMIT_KEYSPACE_NOTIFY_TASK : type;
}

/* A list may hold tasks of more than one type: free by the task's own type. */
static void destroyTask(void *ptr) {
    taskWaitingAck *task = (taskWaitingAck *)ptr;
    taskTypes[task->type].destroy_task(task);
}

/*================================= Task Registration ======================== */

/* Create task based on the given task type and arguments, and append the new
 * task to the end of the linkedlist of the pending tasks of that task type.
 *
 * The replication offset the task depends on is not known yet: the write that
 * triggered it (a client command, or expiry and eviction, which notify before
 * they propagate the DEL) is propagated at the end of the execution unit. So
 * the task waits on a pending list, and certifyPendingDeferredTasks() sets the
 * offset and moves it to the official list once the unit has propagated. */
bool replyBlockingRegisterPostCommitTask(int type, ...) {
    // Check reply-blocking is active and the type is valid
    if (!isPrimaryReplyBlockingEnabled() || type < 0 || type >= POST_COMMIT_TASK_TYPE_MAX) {
        return false;
    }

    va_list ap;
    bool return_code = false;
    va_start(ap, type);
    taskWaitingAck *task = taskTypes[type].create_task(ap);
    if (task) {
        task->type = type;
        listAddNodeTail(server.reply_blocking.pending_tasks_waiting_ack[taskListIndex(type)], task);
        return_code = true;
    }
    va_end(ap);
    return return_code;
}

/*================================= Signal Handlers ========================== */

bool replyBlockingSignalModifiedKey(struct client *c, struct serverDb *db, struct serverObject *key) {
    if (!isPrimaryReplyBlockingEnabled()) return false;

    /* Track every modified key here, whoever the writer is: client commands,
     * MULTI/EXEC, scripts, module calls, timers and the key API, expiry and
     * eviction. Deriving keys from argv keyspecs misses keys a command does not
     * declare and writes that have no command at all. */
    trackModifiedKey(db, key);

    /* Write the invalidation messages now, as stock does, but hold them in
     * each receiving client's output at this write's offset, like a reply. */
    trackingInvalidateKeyHeld(c, key);
    return true;
}

bool replyBlockingSignalFlushedDb(int async) {
    if (!isPrimaryReplyBlockingEnabled()) return false;
    /* As for a key: the messages are written now and held at the flush's
     * offset in each receiving client's output. */
    trackingInvalidateKeysOnFlushHeld(async);
    return true;
}

/* The offset a message published now must wait for before its subscribers
 * see it, or -1 when everything before it is durable: LLONG_MAX (the
 * placeholder) while the current execution unit has writes that are not
 * stamped yet, else the current offset while it is not acknowledged (a
 * script may publish a value it read). */
long long replyBlockingPublishHoldOffset(void) {
    if (!isPrimaryReplyBlockingEnabled() || server.reply_blocking.in_post_commit_task_execution) return -1;
    if (server.also_propagate.numops > 0 || hasPendingUncommittedData()) return LLONG_MAX;
    if (server.reply_blocking.previous_acked_offset < server.primary_repl_offset) return server.primary_repl_offset;
    return -1;
}

/* Queue the cluster forward of a message held at hold (see above), or of any
 * message while earlier forwards still wait, to keep their order. Returns
 * false when the caller must forward it now. */
bool replyBlockingDeferClusterPublish(robj *channel, robj *message, int sharded, long long hold) {
    if (!isPrimaryReplyBlockingEnabled() || server.reply_blocking.in_post_commit_task_execution) return false;
    const int ks = POST_COMMIT_KEYSPACE_NOTIFY_TASK;
    if (hold == -1 && listLength(server.reply_blocking.pending_tasks_waiting_ack[ks]) == 0 &&
        listLength(server.reply_blocking.tasks_waiting_ack[ks]) == 0)
        return false;
    return replyBlockingRegisterPostCommitTask(POST_COMMIT_PUBLISH_TASK, (void *)channel, (void *)message,
                                               (void *)(intptr_t)sharded);
}

/*================================= Task Execution =========================== */

// Find and execute deferred tasks when 'consensus_ack_offset' is acked.
void executeDeferredTasksForAck(const long long consensus_ack_offset) {
    listIter li;
    listNode *ln;
    struct reply_blocking_t *rb_state = &server.reply_blocking;

    /* Mark that we are re-firing deferred tasks. A keyspace-notify task
     * re-enters notifyKeyspaceEvent(), which checks this flag to skip the
     * first-pass work (inline module notify + re-registration) and go straight
     * to publishing the client pub/sub message. Save/restore rather than a bare
     * false so a future re-entrant task type can't clear it prematurely. */
    bool prev_in_post_commit_task_execution = rb_state->in_post_commit_task_execution;
    rb_state->in_post_commit_task_execution = true;

    for (int i = 0; i < POST_COMMIT_TASK_TYPE_MAX; i++) {
        listRewind(rb_state->tasks_waiting_ack[i], &li);
        while ((ln = listNext(&li))) {
            taskWaitingAck *task = listNodeValue(ln);
            if (task->offset <= consensus_ack_offset) {
                taskTypes[task->type].execute_task(task);
                listDelNode(rb_state->tasks_waiting_ack[i], ln);
            } else {
                break;
            }
        }
    }

    rb_state->in_post_commit_task_execution = prev_in_post_commit_task_execution;
}

/* Run every deferred task now, pending ones included, then drop the rest.
 * Used when reply blocking stops tracking durability for this node, so no ack
 * would ever run them. Keyspace events are only published when
 * include_keyspace_events is set: on demotion the writes may not survive. */
void executeAllDeferredTasks(bool include_keyspace_events) {
    certifyPendingDeferredTasks();
    if (!include_keyspace_events) listEmpty(server.reply_blocking.tasks_waiting_ack[POST_COMMIT_KEYSPACE_NOTIFY_TASK]);
    executeDeferredTasksForAck(LLONG_MAX);
    postCommitTaskEmptyLists();
}

// True when tasks registered in the current execution unit wait for an offset.
bool hasPendingDeferredTasks(void) {
    for (int i = 0; i < POST_COMMIT_TASK_TYPE_MAX; i++) {
        list *pending = server.reply_blocking.pending_tasks_waiting_ack[i];
        if (pending != NULL && listLength(pending) != 0) return true;
    }
    return false;
}

// Move pending deferred tasks to the official list with the current replication offset.
void certifyPendingDeferredTasks(void) {
    listIter li;
    listNode *ln;
    for (int i = 0; i < POST_COMMIT_TASK_TYPE_MAX; i++) {
        /* Splice pending tasks into a local list so module callbacks that
         * register new deferred tasks don't corrupt our iteration. */
        list *pending = server.reply_blocking.pending_tasks_waiting_ack[i];
        if (listLength(pending) == 0) continue;
        list local;
        memset(&local, 0, sizeof(local));
        listJoin(&local, pending);
        listRewind(&local, &li);
        while ((ln = listNext(&li))) {
            taskWaitingAck *task = listNodeValue(ln);
            serverAssert(task->offset == 0);
            task->offset = server.primary_repl_offset;
        }
        listJoin(server.reply_blocking.tasks_waiting_ack[i], &local);
    }
}

/*================================= Init / Cleanup =========================== */

/* Initialize the task lists in the reply-blocking structure.
 * Called from replyBlockingInit(). */
void postCommitTaskInitLists(void) {
    for (int i = 0; i < POST_COMMIT_TASK_TYPE_MAX; i++) {
        server.reply_blocking.tasks_waiting_ack[i] = listCreate();
        server.reply_blocking.pending_tasks_waiting_ack[i] = listCreate();
        listSetFreeMethod(server.reply_blocking.tasks_waiting_ack[i], destroyTask);
        listSetFreeMethod(server.reply_blocking.pending_tasks_waiting_ack[i], destroyTask);
    }
}

// Release (free) all task lists. Called from replyBlockingCleanup().
void postCommitTaskCleanupLists(void) {
    for (int i = 0; i < POST_COMMIT_TASK_TYPE_MAX; i++) {
        listRelease(server.reply_blocking.tasks_waiting_ack[i]);
        server.reply_blocking.tasks_waiting_ack[i] = NULL;
        listRelease(server.reply_blocking.pending_tasks_waiting_ack[i]);
        server.reply_blocking.pending_tasks_waiting_ack[i] = NULL;
    }
}

// Empty (but don't free) all task lists. Called during primary state reset.
void postCommitTaskEmptyLists(void) {
    for (int i = 0; i < POST_COMMIT_TASK_TYPE_MAX; i++) {
        listEmpty(server.reply_blocking.tasks_waiting_ack[i]);
        listEmpty(server.reply_blocking.pending_tasks_waiting_ack[i]);
    }
}
