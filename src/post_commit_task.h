#ifndef POST_COMMIT_TASK_H
#define POST_COMMIT_TASK_H

/* Include feature-test macros early so _FILE_OFFSET_BITS=64 is defined
 * before any system headers, ensuring off_t is 64-bit on 32-bit builds. */
#include "fmacros.h"

#include <stdbool.h>
#include <inttypes.h>

struct client;
struct serverDb;
struct serverObject;
struct list;

/* Define the supported task types for deferred work that executes
 * after the write they depend on has been durably committed. */
typedef enum {
    POST_COMMIT_KEYSPACE_NOTIFY_TASK = 0, /* KEYSPACE NOTIFY task */
    POST_COMMIT_PUBLISH_TASK,             /* PUBLISH/SPUBLISH cluster forward; queued in the keyspace notify list */
    POST_COMMIT_TASK_TYPE_MAX             /* Max task type */
} postCommitTaskType;

/* Initialize the task type registry (create/destroy/execute handlers).
 * Must be called before any task registration. */
void initTaskTypes(void);

/* Register a deferred task for execution after the current replication
 * offset is durably committed. The task is created
 * from the variadic arguments based on the given task type.
 *
 * Returns true if the task was successfully registered, false otherwise. */
bool replyBlockingRegisterPostCommitTask(int type, ...);

// Find and execute all deferred tasks whose offset <= consensus_ack_offset.
void executeDeferredTasksForAck(long long consensus_ack_offset);

void executeAllDeferredTasks(bool include_keyspace_events);
bool hasPendingDeferredTasks(void);

/* Move pending tasks (registered during command execution before the
 * replication offset was known) to the official tasks list, setting
 * their offset to replyBlockingCurrentWriteOffset(). */
void certifyPendingDeferredTasks(void);

/* Custom processing whenever a key gets modified. Invoked from signalModifiedKey().
 *
 * When primary reply blocking is enabled, tracks the dirty key and writes the
 * tracking invalidations into the receiving clients' output, held until the
 * write is durable, and returns true so signalModifiedKey() skips its unheld
 * invalidation. Returns false otherwise. */
bool replyBlockingSignalModifiedKey(struct client *c, struct serverDb *db, struct serverObject *key);

/* Custom processing whenever a FLUSH happens. Invoked from signalFlushedDb().
 *
 * When primary reply blocking is enabled, writes the flush invalidations into
 * the receiving clients' output, held until the write is durable, and returns
 * true so signalFlushedDb() skips its unheld invalidation. Returns false
 * otherwise. */
bool replyBlockingSignalFlushedDb(int async);

/* PUBLISH/SPUBLISH under reply blocking: the offset the subscribers' copies
 * are held at, and the deferred cluster forward. */
long long replyBlockingPublishHoldOffset(void);
bool replyBlockingDeferClusterPublish(struct serverObject *channel,
                                      struct serverObject *message,
                                      int sharded,
                                      long long hold);

/* Initialize the task lists in the reply-blocking structure.
 * Called from replyBlockingInit(). */
void postCommitTaskInitLists(void);

// Release (free) all task lists. Called from replyBlockingCleanup().
void postCommitTaskCleanupLists(void);

// Empty (but don't free) all task lists. Called during primary state reset.
void postCommitTaskEmptyLists(void);

#endif /* POST_COMMIT_TASK_H */
