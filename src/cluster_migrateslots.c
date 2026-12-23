/*
 * Copyright Valkey Contributors.
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "cluster_migrateslots.h"
#include "bio.h"
#include "io_threads.h"
#include "module.h"
#include "functions.h"
#include "forkless.h"
#include "sds.h"
#include "server.h"

#include <sys/wait.h>
#include <fcntl.h>

typedef enum slotMigrationJobState {
    /* Importing states */
    SLOT_IMPORT_WAIT_ACK,
    SLOT_IMPORT_RECEIVE_SNAPSHOT,
    SLOT_IMPORT_WAITING_FOR_PAUSED,
    SLOT_IMPORT_FAILOVER_REQUESTED,
    SLOT_IMPORT_PREPARED,
    SLOT_IMPORT_RECOVERING_PREPARED,
    SLOT_IMPORT_ABORTING,
    SLOT_IMPORT_FAILOVER_GRANTED,
    SLOT_IMPORT_COMMITTING,
    SLOT_IMPORT_FINISHED_CLEANING_UP,
    SLOT_IMPORT_OCCURRING_ON_PRIMARY,
    SLOT_IMPORT_PREPARED_ON_PRIMARY,

    /* Exporting states */
    SLOT_EXPORT_CONNECTING,
    SLOT_EXPORT_SEND_AUTH,
    SLOT_EXPORT_READ_AUTH_RESPONSE,
    SLOT_EXPORT_SEND_ESTABLISH,
    SLOT_EXPORT_READ_ESTABLISH_RESPONSE,
    SLOT_EXPORT_WAITING_TO_SNAPSHOT,
    SLOT_EXPORT_SNAPSHOTTING,
    SLOT_EXPORT_STREAMING,
    SLOT_EXPORT_WAITING_TO_PAUSE,
    SLOT_EXPORT_FAILOVER_PAUSED,
    SLOT_EXPORT_PREPARED,
    SLOT_EXPORT_COMMITTING,
    SLOT_EXPORT_FAILOVER_GRANTED,
    SLOT_EXPORT_PREPARED_ON_PRIMARY,

    /* Terminal states */
    SLOT_MIGRATION_JOB_FAILED,
    SLOT_MIGRATION_JOB_CANCELLED,
    SLOT_MIGRATION_JOB_SUCCESS,
} slotMigrationJobState;

typedef enum slotMigrationJobType {
    SLOT_MIGRATION_EXPORT,
    SLOT_MIGRATION_IMPORT,
} slotMigrationJobType;

/* A slotMigrationJob represents an export or import of a slot to/from another
 * node for an ongoing slot migration. A job is created on either end of a
 * migration during the duration of a CLUSTER MIGRATESLOTS operation. */
typedef struct slotMigrationJob {
    slotMigrationJobType type;                /* Type of the migration job
                                               * (either for import or
                                               * export) */
    time_t ctime;                             /* Migration job creation time. */
    time_t last_update;                       /* Migration job last update
                                               * time. */
    time_t last_ack;                          /* Migration job last ack time. */
    char target_node_name[CLUSTER_NAMELEN];   /* Name of the slot import target
                                               * node, hex string, sha1-size. */
    char source_node_name[CLUSTER_NAMELEN];   /* Name of the slot import source
                                               * node, hex string, sha1-size. */
    char name[CLUSTER_NAMELEN];               /* Unique name for the job, hex
                                               * string, sha1-size. */
    client *client;                           /* Client to other node. */
    slotMigrationJobState state;              /* State of the slot migration
                                               * job. */
    sds status_msg;                           /* Human readable status message
                                               * with more details. */
    list *slot_ranges;                        /* List of the slot ranges we want
                                               * to import. */
    sds slot_ranges_str;                      /* Precomputed string of the slot
                                               * ranges, for logging and
                                               * info. */
    mstime_t mf_end;                          /* End time for the manual
                                               * failover, after this we will
                                               * unpause. */
    slotMigrationJobState post_cleanup_state; /* Target state, after pending
                                               * cleanup is done. */
    sds description;                          /* Description, used for
                                               * logging. */
    size_t stat_cow_bytes;                    /* Copy on write bytes during slot migration fork. */
    bool is_tracking_only;                    /* True, if this job is only for the purpose of
                                               * tracking a slot migration occurring somewhere else
                                               * (e.g. primary, or previous snapshot). */

    /* State needed during client establishment */
    connection *conn; /* Connection to slot import source node. */
    sds response_buf;
    sds auth_user;     /* User used for AUTH of the export job. */
    sds auth_password; /* Password used for AUTH of the export job */

    /* Durable handover state */
    bool durable_handover;                           /* True if durable handover protocol is active for this job. */
    char source_shard_id[CLUSTER_NAMELEN];           /* Shard ID of source primary. */
    char target_shard_id[CLUSTER_NAMELEN];           /* Shard ID of target primary. */
    mstime_t postpone_deadline;                      /* Client postpone deadline on S before returning -TRYAGAIN. */
    time_t prepared_since;                           /* Unix time when handover entered Target/Source PREPARE. */
    mstime_t last_resolve_sent;                      /* Timestamp of last SLOT_MIGRATION_RESOLVE sent. */
    unsigned long long resolve_attempts;             /* Count of RESOLVE messages sent. */
    bool target_prepare_pending;                     /* True on T after PAUSED until Target PREPARE is fsynced. */
    bool request_failover_pending;                   /* True on T if held after Target PREPARE before REQUEST-FAILOVER. */
    bool durable_prepare_pending;                    /* True on S after REQUEST-FAILOVER until Source PREPARE is fsynced. */
    bool finish_propagated;                          /* True once FINISH was fsynced in COMMITTING / IMPORT_ABORTING. */
    bool nodes_conf_synced;                          /* True once nodes.conf synced in COMMITTING. */
    bool deferred_replica_migration;                 /* True on S if full-shard drain deferred clusterSetPrimary(). */
    char deferred_migration_target[CLUSTER_NAMELEN]; /* Target primary ID for deferred replica migration. */
    bool started_event_fired;                        /* True once module STARTED event fired for this job. */
    unsigned char slots_bitmap[CLUSTER_SLOTS / 8];   /* Precomputed bitmap of moving slots. */
} slotMigrationJob;

static bool isSlotMigrationJobFinished(slotMigrationJob *job);
static bool isSlotMigrationJobInProgress(slotMigrationJob *job);
static slotMigrationJob *createSlotImportJob(client *c,
                                             clusterNode *source_node,
                                             char *name,
                                             list *slot_ranges,
                                             serverDb **dbarray);
static int connectSlotExportJob(slotMigrationJob *job);
static const char *slotMigrationJobStateToString(slotMigrationJobState state);
static void updateSlotMigrationJobState(slotMigrationJob *job,
                                        slotMigrationJobState state);
static void sendSyncSlotsMessage(slotMigrationJob *job, const char *subcommand);
static void proceedWithSlotMigration(slotMigrationJob *job);
static slotMigrationJob *createSlotExportJob(clusterNode *target_node,
                                             list *slot_ranges,
                                             sds auth_user,
                                             sds auth_password);
static bool isSlotExportPauseTimedOut(slotMigrationJob *job);
static void freeSlotMigrationJobAuth(slotMigrationJob *job);
static void resetSlotMigrationJob(slotMigrationJob *job);
static void finishSlotMigrationJob(slotMigrationJob *job,
                                   slotMigrationJobState state,
                                   char *message);
static void finishDurableSlotMigrationJob(slotMigrationJob *job,
                                          slotMigrationJobState state,
                                          char *message,
                                          bool propagate_finish);
static void freeSlotMigrationJob(void *o);
static sds generateSlotMigrationJobDescription(slotMigrationJob *job, clusterNode *other_node);
static void slotExportTryUnpause(void);
static slotMigrationJob *clusterLookupMigrationJobById(const char *name);
static sds generateSyncSlotsEstablishCommand(slotMigrationJob *job);
static void clusterCleanupSlotMigrationLog(size_t max_len);
static void populateJobSlotsBitmap(slotMigrationJob *job);
static bool isDurableHandoverOpenState(slotMigrationJob *job);
static bool isDurableExportHiddenState(slotMigrationJob *job);
static bool isSlotPreservedByOtherMigration(int slot, const slotMigrationJob *exclude);
static bool isSlotImportedByOtherJob(int slot, const slotMigrationJob *exclude);
static void propagateSyncSlotsPrepare(slotMigrationJob *job);
static void propagateSyncSlotsFinishWithState(slotMigrationJob *job, slotMigrationJobState final_state);
static void performDurableSlotImportTakeover(slotMigrationJob *job);
static void enterSourceCommitting(slotMigrationJob *job, bool already_synced);
static bool durableExportSlotsMovedToOtherShard(slotMigrationJob *job);
static void enterTargetImportAborting(slotMigrationJob *job, const char *reason);
static bool slotMigrationCheckFault(const char *point);
static bool validateDurableHandoverPreconditions(sds *err_out);

/* Index of the slot migration jobs that have not reached a terminal state.
 *
 * server.cluster->slot_migration_jobs also keeps finished jobs, as a log of up
 * to cluster-slot-migration-log-max-len entries. Some lookups on it run for
 * every write: propagateNow() asks whether any slot is being exported. Walking
 * the whole job list makes writes pay for finished migrations still in the log.
 * The index answers the four import/export state lookups in O(1) and
 * lets clusterFeedSlotExportJobs() visit only the exports in progress.
 *
 * The index is rebuilt from the job list on the first lookup after a job is
 * added, freed, or moves between finished and unfinished states. A job's type
 * and slot ranges never change after it is created, so no other event can
 * change the index. */
static struct {
    bool clean;
    /* Number of non-terminal export and import jobs. */
    int num_exports;
    int num_imports;
    /* Non-terminal export jobs, in job list order. The jobs are not owned. */
    list *exports;
    /* Slots covered by a non-terminal export or import job. */
    bool slot_exporting[CLUSTER_SLOTS];
    bool slot_importing[CLUSTER_SLOTS];
} slot_migration_index;

/* Must be called after adding a job to server.cluster->slot_migration_jobs,
 * freeing a job, or moving a job between finished and unfinished states. */
static void markSlotMigrationIndexDirty(void) {
    slot_migration_index.clean = false;
}

/* Keep job list insertion and index invalidation together. */
static void slotMigrationJobListAdd(slotMigrationJob *job, bool at_head) {
    if (at_head) {
        listAddNodeHead(server.cluster->slot_migration_jobs, job);
    } else {
        listAddNodeTail(server.cluster->slot_migration_jobs, job);
    }
    markSlotMigrationIndexDirty();
}

/* Independently derive the expected index from the job list for debug checks.
 * Do not refresh the cache here: a missed invalidation must remain visible.
 * Compare export pointers without dereferencing potentially stale jobs. */
static bool verifySlotMigrationIndex(void) {
    serverAssert(slot_migration_index.clean);
    int num_exports = 0, num_imports = 0;
    bool slot_exporting[CLUSTER_SLOTS] = {0};
    bool slot_importing[CLUSTER_SLOTS] = {0};
    listNode *export_node = slot_migration_index.exports ? listFirst(slot_migration_index.exports) : NULL;

    if (server.cluster && server.cluster->slot_migration_jobs) {
        listIter li;
        listNode *ln;
        listRewind(server.cluster->slot_migration_jobs, &li);
        while ((ln = listNext(&li)) != NULL) {
            slotMigrationJob *job = ln->value;
            if (isSlotMigrationJobFinished(job)) continue;

            bool *slots;
            if (job->type == SLOT_MIGRATION_EXPORT) {
                if (!export_node || export_node->value != job) return false;
                export_node = listNextNode(export_node);
                num_exports++;
                slots = slot_exporting;
            } else {
                num_imports++;
                slots = slot_importing;
            }

            listIter ri;
            listNode *rn;
            listRewind(job->slot_ranges, &ri);
            while ((rn = listNext(&ri)) != NULL) {
                slotRange *range = rn->value;
                for (int slot = range->start_slot; slot <= range->end_slot; slot++) {
                    slots[slot] = true;
                }
            }
        }
    }

    return export_node == NULL &&
           num_exports == slot_migration_index.num_exports &&
           num_imports == slot_migration_index.num_imports &&
           memcmp(slot_exporting, slot_migration_index.slot_exporting, sizeof(slot_exporting)) == 0 &&
           memcmp(slot_importing, slot_migration_index.slot_importing, sizeof(slot_importing)) == 0;
}

/* Rebuilds the index from server.cluster->slot_migration_jobs if a job was
 * added, freed, or moved between finished and unfinished states since the last
 * rebuild. Every lookup that reads the index calls this first.
 *
 * With debug assertions enabled, also check a clean index to catch a missed
 * invalidation. Do this at most once per event loop iteration: lookups run on
 * every write and once per slot in clusterUpdateSlotsConfigWith(), and each
 * check zero-fills and compares two 16 KiB arrays. With a check on every
 * lookup, one slot claim blocked the node for about a second on musl and
 * valgrind. A missed invalidation leaves the index stale until the next
 * rebuild, so the first lookup in a later iteration still catches it. */
static void refreshSlotMigrationIndex(void) {
    if (slot_migration_index.clean) {
        static monotime last_verified_el_start = 0;
        if (server.enable_debug_assert && server.el_start != last_verified_el_start) {
            last_verified_el_start = server.el_start;
            serverAssert(verifySlotMigrationIndex());
        }
        return;
    }
    slot_migration_index.clean = true;

    memset(slot_migration_index.slot_exporting, 0, sizeof(slot_migration_index.slot_exporting));
    memset(slot_migration_index.slot_importing, 0, sizeof(slot_migration_index.slot_importing));
    slot_migration_index.num_exports = 0;
    slot_migration_index.num_imports = 0;
    if (slot_migration_index.exports) {
        listEmpty(slot_migration_index.exports);
    } else {
        slot_migration_index.exports = listCreate();
    }
    if (!server.cluster || !server.cluster->slot_migration_jobs) {
        debugServerAssert(verifySlotMigrationIndex());
        return;
    }

    listIter li;
    listNode *ln;
    listRewind(server.cluster->slot_migration_jobs, &li);
    while ((ln = listNext(&li)) != NULL) {
        slotMigrationJob *job = ln->value;
        if (isSlotMigrationJobFinished(job)) continue;

        bool *slots;
        if (job->type == SLOT_MIGRATION_EXPORT) {
            slot_migration_index.num_exports++;
            listAddNodeTail(slot_migration_index.exports, job);
            slots = slot_migration_index.slot_exporting;
        } else {
            slot_migration_index.num_imports++;
            slots = slot_migration_index.slot_importing;
        }

        listIter ri;
        listNode *rn;
        listRewind(job->slot_ranges, &ri);
        while ((rn = listNext(&ri)) != NULL) {
            slotRange *range = rn->value;
            for (int j = range->start_slot; j <= range->end_slot; j++) {
                slots[j] = true;
            }
        }
    }
    debugServerAssert(verifySlotMigrationIndex());
}

/* Create an empty list of slot ranges. */
list *createSlotRangeList(void) {
    list *slot_ranges = listCreate();
    listSetFreeMethod(slot_ranges, zfree);
    return slot_ranges;
}

/* Represent the provided slot range list as a string. */
sds representSlotRangeList(list *slot_ranges) {
    sds res = sdsempty();
    listNode *ln;
    listIter li;
    int first = 1;
    listRewind(slot_ranges, &li);
    while ((ln = listNext(&li)) != NULL) {
        slotRange *range = ln->value;
        if (first) {
            res = sdscatfmt(res, "%u-%u", range->start_slot, range->end_slot);
            first = 0;
        } else {
            res = sdscatfmt(res, " %u-%u", range->start_slot, range->end_slot);
        }
    }
    return res;
}

/* Return the node that owns the provided slot ranges, or NULL if there is no
 * such node. */
clusterNode *getClusterNodeBySlotRanges(list *slot_ranges, int *cross_node) {
    clusterNode *n = NULL;
    listNode *ln;
    listIter li;
    listRewind(slot_ranges, &li);
    while ((ln = listNext(&li)) != NULL) {
        slotRange *range = ln->value;
        for (int i = range->start_slot; i <= range->end_slot; i++) {
            if (server.cluster->slots[i] == NULL) {
                return NULL;
            }
            if (!n) {
                n = server.cluster->slots[i];
            }
            if (n != server.cluster->slots[i]) {
                if (cross_node) *cross_node = 1;
                return NULL;
            }
        }
    }
    return n;
}

/* Return whether or not a given slot is in the list of slot ranges. */
bool isSlotInSlotRanges(int slot, list *slot_ranges) {
    /* Loop to check if the slot in any slot range. */
    listNode *ln;
    listIter li;
    listRewind(slot_ranges, &li);
    while ((ln = listNext(&li)) != NULL) {
        slotRange *range = ln->value;
        if (slot >= range->start_slot && slot <= range->end_slot) {
            return true;
        }
    }
    return false;
}

/* Return whether or not the two slot ranges overlap or are distinct. */
bool doSlotRangesOverlap(slotRange *range1, slotRange *range2) {
    return range1->end_slot >= range2->start_slot &&
           range1->start_slot <= range2->end_slot;
}

/* Return whether or not the two lists of slot ranges overlap or are
 * distinct. */
bool doSlotRangeListsOverlap(list *ranges1, list *ranges2) {
    /* Since they aren't guaranteed to be sorted, just use a nested loop. */
    listIter li1, li2;
    listNode *ln1, *ln2;
    listRewind(ranges1, &li1);
    while ((ln1 = listNext(&li1)) != NULL) {
        slotRange *range1 = ln1->value;
        listRewind(ranges2, &li2);
        while ((ln2 = listNext(&li2)) != NULL) {
            slotRange *range2 = ln2->value;
            if (doSlotRangesOverlap(range1, range2)) {
                return true;
            }
        }
    }
    return false;
}

/* Remove all the keys in the hash slots that are in the given job's slot range
 * list, not owned by myself now, and not preserved by another open durable
 * migration. */
static void delKeysNotOwnedByMyself(const slotMigrationJob *job) {
    listNode *ln;
    listIter li;
    listRewind(job->slot_ranges, &li);

    while ((ln = listNext(&li)) != NULL) {
        slotRange *range = ln->value;
        for (int i = range->start_slot; i <= range->end_slot; i++) {
            if (server.cluster->slots[i] != server.cluster->myself &&
                !isSlotPreservedByOtherMigration(i, job)) {
                delKeysInSlot(i, 1, true, false);
            }
        }
    }
}

void setSlotImportingStateInDb(serverDb *db,
                               list *slot_ranges,
                               int is_importing) {
    if (db == NULL) return;
    listNode *ln;
    listIter li;
    listRewind(slot_ranges, &li);
    while ((ln = listNext(&li)) != NULL) {
        slotRange *range = ln->value;
        for (int slot = range->start_slot; slot <= range->end_slot; slot++) {
            kvstoreSetIsImporting(db->keys, slot, is_importing);
            kvstoreSetIsImporting(db->expires, slot, is_importing);
            kvstoreSetIsImporting(db->keys_with_volatile_items, slot,
                                  is_importing);
        }
    }
}

void setSlotImportingStateInAllDbs(list *slot_ranges, int is_importing) {
    serverDb *db;
    forEachCreatedDb(db) {
        setSlotImportingStateInDb(db, slot_ranges, is_importing);
    }
}

/* Clear the kvstore importing flag for a finishing/aborting import job,
 * skipping any slot still covered by another unfinished import job. */
static void clearSlotImportingStateInAllDbs(const slotMigrationJob *job) {
    serverDb *db;
    forEachCreatedDb(db) {
        listNode *ln;
        listIter li;
        listRewind(job->slot_ranges, &li);
        while ((ln = listNext(&li)) != NULL) {
            slotRange *range = ln->value;
            for (int slot = range->start_slot; slot <= range->end_slot; slot++) {
                if (isSlotImportedByOtherJob(slot, job)) continue;
                kvstoreSetIsImporting(db->keys, slot, 0);
                kvstoreSetIsImporting(db->expires, slot, 0);
                kvstoreSetIsImporting(db->keys_with_volatile_items, slot, 0);
            }
        }
    }
}

/* Parse as many slot ranges starting from start_index, returning a list of
 * parsed slot ranges, or NULL if there is an error (in which case err_out will
 * be set). If parsing completes successfully, end_index_out will be set to the
 * index of the next argument needed to be parsed in c->argv.
 *
 * If node_out is non-NULL, verifies that all slots in the slot ranges belong
 * to a sole node in the cluster topology and sets *node_out to that node.
 * Passing a NULL node_out skips the ownership check. */
list *parseSlotRangesOrReply(client *c,
                             int start_index,
                             int *end_index_out,
                             clusterNode **node_out) {
    list *slot_ranges = createSlotRangeList();
    if (node_out) *node_out = NULL;
    *end_index_out = c->argc;
    for (int i = start_index; i < c->argc; i += 2) {
        if (getLongLongFromObject(c->argv[i], NULL) != C_OK) {
            /* If we encounter a non-integer parameter, we assume that this is
             * the next argument. */
            *end_index_out = i;
            break;
        }
        int startslot, endslot;
        /* Get the current slot range. */
        if ((startslot = getSlotOrReply(c, c->argv[i])) == -1) {
            goto cleanup;
        }
        if (i + 1 >= c->argc) {
            addReplyError(c, "No end slot for final slot range");
            goto cleanup;
        }
        if ((endslot = getSlotOrReply(c, c->argv[i + 1])) == -1) {
            goto cleanup;
        }
        if (startslot > endslot) {
            addReplyErrorFormat(c,
                                "Start slot number %d is greater than end slot "
                                "number %d.",
                                startslot, endslot);
            goto cleanup;
        }
        if (node_out) {
            /* Check if the current slot range is ready to do the migration. */
            for (int j = startslot; j <= endslot; j++) {
                if (server.cluster->slots[j] == NULL) {
                    addReplyErrorFormat(c, "Slot %d has no node served.", j);
                    goto cleanup;
                }
                if (!*node_out) {
                    *node_out = server.cluster->slots[j];
                } else if (*node_out != server.cluster->slots[j]) {
                    addReplyError(c, "Requested slots span multiple shards");
                    goto cleanup;
                }
            }
        }

        slotRange *new_range = zmalloc(sizeof(slotRange));
        new_range->start_slot = startslot;
        new_range->end_slot = endslot;

        /* Check for overlap of slot ranges */
        listNode *ln;
        listIter li;
        listRewind(slot_ranges, &li);
        while ((ln = listNext(&li)) != NULL) {
            slotRange *prev_range = ln->value;
            if (doSlotRangesOverlap(new_range, prev_range)) {
                addReplyErrorFormat(c,
                                    "Slot range %d-%d overlaps with previous "
                                    "range %d-%d.",
                                    startslot,
                                    endslot,
                                    prev_range->start_slot,
                                    prev_range->end_slot);
                zfree(new_range);
                goto cleanup;
            }
        }

        /* Add the current slot range to the range list. */
        listAddNodeTail(slot_ranges, new_range);
    }
    if (slot_ranges->len == 0) {
        addReplyError(c, "No slot ranges specified");
        goto cleanup;
    }
    return slot_ranges;

cleanup:
    listRelease(slot_ranges);
    return NULL;
}

/* ------------------ DURABLE HANDOVER HELPERS & HOOKS --------------------- */

static inline int areInSameShard(clusterNode *node1, clusterNode *node2) {
    return memcmp(node1->shard_id, node2->shard_id, CLUSTER_NAMELEN) == 0;
}

static void populateJobSlotsBitmap(slotMigrationJob *job) {
    memset(job->slots_bitmap, 0, sizeof(job->slots_bitmap));
    if (!job->slot_ranges) return;
    listIter li;
    listNode *ln;
    listRewind(job->slot_ranges, &li);
    while ((ln = listNext(&li)) != NULL) {
        slotRange *r = ln->value;
        for (int s = r->start_slot; s <= r->end_slot; s++) {
            bitmapSetBit(job->slots_bitmap, s);
        }
    }
}

static bool slotMigrationCheckFault(const char *point) {
    if (server.debug_slot_migration_crash_at &&
        !strcasecmp(server.debug_slot_migration_crash_at, point)) {
        serverLog(LL_WARNING, "DEBUG SLOTMIGRATION CRASH-AT %s triggered", point);
        _exit(1);
    }
    if (server.debug_slot_migration_hold_at &&
        !strcasecmp(server.debug_slot_migration_hold_at, point)) {
        return true;
    }
    return false;
}

static bool isDurableHandoverOpenState(slotMigrationJob *job) {
    if (!job->durable_handover) return false;
    switch (job->state) {
    case SLOT_IMPORT_PREPARED:
    case SLOT_IMPORT_RECOVERING_PREPARED:
    case SLOT_IMPORT_ABORTING:
    case SLOT_IMPORT_FAILOVER_GRANTED:
    case SLOT_IMPORT_COMMITTING:
    case SLOT_IMPORT_PREPARED_ON_PRIMARY:
    case SLOT_EXPORT_PREPARED:
    case SLOT_EXPORT_COMMITTING:
    case SLOT_EXPORT_PREPARED_ON_PRIMARY:
        return true;
    default:
        return false;
    }
}

static bool isDurableExportHiddenState(slotMigrationJob *job) {
    if (!job->durable_handover || job->type != SLOT_MIGRATION_EXPORT) return false;
    return job->state == SLOT_EXPORT_PREPARED || job->state == SLOT_EXPORT_COMMITTING;
}

bool clusterIsSlotImportControlCommand(client *c) {
    if (!c || !c->slot_migration_job || !isImportSlotMigrationJob(c->slot_migration_job)) return false;
    if (!c->slot_migration_job->durable_handover) return false;
    if (c->argc < 3) return false;
    if (strcasecmp(objectGetVal(c->argv[0]), "cluster") != 0 ||
        strcasecmp(objectGetVal(c->argv[1]), "syncslots") != 0) {
        return false;
    }
    const char *sub = objectGetVal(c->argv[2]);
    return !strcasecmp(sub, "paused") ||
           !strcasecmp(sub, "failover-granted") ||
           !strcasecmp(sub, "failover-rejected");
}

static bool validateDurableHandoverPreconditions(sds *err_out) {
    if (!server.cluster_slot_migration_durable_handover) {
        if (err_out) *err_out = sdsnew("Durable handover is disabled");
        return false;
    }
    if (server.aof_state != AOF_ON) {
        if (err_out) *err_out = sdsnew("Durable handover requires appendonly yes (AOF_ON)");
        return false;
    }
    if (server.aof_fsync != AOF_FSYNC_ALWAYS) {
        if (err_out) *err_out = sdsnew("Durable handover requires appendfsync always");
        return false;
    }
    if (server.aof_no_fsync_on_rewrite) {
        if (err_out) *err_out = sdsnew("Durable handover requires no-appendfsync-on-rewrite no");
        return false;
    }
    if (server.cluster->state != CLUSTER_OK) {
        if (err_out) *err_out = sdsnew("Durable handover requires cluster state OK");
        return false;
    }

    /* Check all attached non-RDB-only replicas recognize replicated PREPARE/FINISH. */
    listIter li;
    listNode *ln;
    listRewind(server.replicas, &li);
    while ((ln = listNext(&li)) != NULL) {
        client *r = ln->value;
        if (!r->repl_data || r->flag.repl_rdbonly) continue;
        if (!(r->repl_data->replica_capa & REPLICA_CAPA_DURABLE_HANDOVER)) {
            if (err_out) *err_out = sdsnew("Attached replica does not support durable slot migration handover");
            return false;
        }
    }

    return true;
}

bool clusterHasOpenDurableHandover(void) {
    if (!server.cluster_enabled || !server.cluster || !server.cluster->slot_migration_jobs) return false;
    refreshSlotMigrationIndex();
    if (slot_migration_index.num_imports == 0 && slot_migration_index.num_exports == 0) {
        return false;
    }

    listIter li;
    listNode *ln;
    listRewind(server.cluster->slot_migration_jobs, &li);
    while ((ln = listNext(&li)) != NULL) {
        slotMigrationJob *job = ln->value;
        if (isDurableHandoverOpenState(job)) return true;
    }
    return false;
}

bool clusterSlotMigrationBlocksDisablingAof(void) {
    if (!server.cluster_enabled || !server.cluster || !server.cluster->slot_migration_jobs) return false;
    return nodeIsPrimary(server.cluster->myself) && clusterHasOpenDurableHandover();
}

bool clusterSlotMigrationBlocksManualFailover(void) {
    if (!server.cluster_enabled || !server.cluster || !server.cluster->slot_migration_jobs) return false;
    refreshSlotMigrationIndex();
    if (slot_migration_index.num_imports == 0 && slot_migration_index.num_exports == 0) {
        return false;
    }

    listIter li;
    listNode *ln;
    listRewind(server.cluster->slot_migration_jobs, &li);
    while ((ln = listNext(&li)) != NULL) {
        slotMigrationJob *job = ln->value;
        if (!job->durable_handover) continue;
        switch (job->state) {
        case SLOT_IMPORT_RECOVERING_PREPARED:
        case SLOT_IMPORT_ABORTING:
        case SLOT_IMPORT_FAILOVER_GRANTED:
        case SLOT_IMPORT_COMMITTING:
        case SLOT_EXPORT_COMMITTING:
            return true;
        default:
            /* Stably PREPARED S/T allow manual failover. */
            break;
        }
    }
    return false;
}

bool clusterSlotMigrationOverlapsSlot(int slot) {
    if (slot < 0 || slot >= CLUSTER_SLOTS) return false;
    if (!server.cluster_enabled || !server.cluster || !server.cluster->slot_migration_jobs) return false;
    refreshSlotMigrationIndex();
    if (slot_migration_index.num_imports == 0 && slot_migration_index.num_exports == 0) {
        return false;
    }

    listIter li;
    listNode *ln;
    listRewind(server.cluster->slot_migration_jobs, &li);
    while ((ln = listNext(&li)) != NULL) {
        slotMigrationJob *job = ln->value;
        if (!isDurableHandoverOpenState(job)) continue;
        if (bitmapTestBit(job->slots_bitmap, slot)) return true;
    }
    return false;
}

static bool isSlotPreservedByOtherMigration(int slot, const slotMigrationJob *exclude) {
    if (slot < 0 || slot >= CLUSTER_SLOTS) return false;
    if (!server.cluster_enabled || !server.cluster || !server.cluster->slot_migration_jobs) return false;
    refreshSlotMigrationIndex();
    if (slot_migration_index.num_imports == 0 && slot_migration_index.num_exports == 0) return false;

    listIter li;
    listNode *ln;
    listRewind(server.cluster->slot_migration_jobs, &li);
    while ((ln = listNext(&li)) != NULL) {
        slotMigrationJob *job = ln->value;
        if (job == exclude) continue;
        if (!job->durable_handover) continue;
        if (job->state == SLOT_IMPORT_PREPARED ||
            job->state == SLOT_IMPORT_RECOVERING_PREPARED ||
            job->state == SLOT_IMPORT_ABORTING ||
            job->state == SLOT_IMPORT_FAILOVER_GRANTED ||
            job->state == SLOT_IMPORT_COMMITTING ||
            job->state == SLOT_IMPORT_PREPARED_ON_PRIMARY ||
            job->state == SLOT_EXPORT_COMMITTING) {
            if (bitmapTestBit(job->slots_bitmap, slot)) return true;
        }
    }
    return false;
}

static bool isSlotImportedByOtherJob(int slot, const slotMigrationJob *exclude) {
    if (slot < 0 || slot >= CLUSTER_SLOTS) return false;
    if (!server.cluster_enabled || !server.cluster || !server.cluster->slot_migration_jobs) return false;
    refreshSlotMigrationIndex();
    if (slot_migration_index.num_imports == 0 || !slot_migration_index.slot_importing[slot]) return false;

    listIter li;
    listNode *ln;
    listRewind(server.cluster->slot_migration_jobs, &li);
    while ((ln = listNext(&li)) != NULL) {
        slotMigrationJob *job = ln->value;
        if (job == exclude) continue;
        if (job->type != SLOT_MIGRATION_IMPORT || isSlotMigrationJobFinished(job)) continue;
        if (bitmapTestBit(job->slots_bitmap, slot)) return true;
    }
    return false;
}

bool clusterIsSlotPreservedByMigration(int slot) {
    return isSlotPreservedByOtherMigration(slot, NULL);
}

bool clusterIsSlotDurableExporting(int slot) {
    if (slot < 0 || slot >= CLUSTER_SLOTS) return false;
    if (!server.cluster_enabled || !server.cluster || !server.cluster->slot_migration_jobs) return false;
    refreshSlotMigrationIndex();
    if (slot_migration_index.num_exports == 0) return false;

    listIter li;
    listNode *ln;
    listRewind(slot_migration_index.exports, &li);
    while ((ln = listNext(&li)) != NULL) {
        slotMigrationJob *job = ln->value;
        if (!job->durable_handover) continue;
        if (isDurableHandoverOpenState(job) && bitmapTestBit(job->slots_bitmap, slot)) {
            return true;
        }
    }
    return false;
}

bool clusterShouldDeferFullShardReplicaMigration(clusterNode *new_primary) {
    if (!server.cluster_enabled || !server.cluster || !server.cluster->slot_migration_jobs) return false;
    if (!new_primary) return false;
    refreshSlotMigrationIndex();
    if (slot_migration_index.num_exports == 0) return false;

    listIter li;
    listNode *ln;
    listRewind(slot_migration_index.exports, &li);
    while ((ln = listNext(&li)) != NULL) {
        slotMigrationJob *job = ln->value;
        if (!job->durable_handover) continue;
        if (job->state == SLOT_EXPORT_PREPARED ||
            job->state == SLOT_EXPORT_COMMITTING) {
            job->deferred_replica_migration = true;
            memcpy(job->deferred_migration_target, new_primary->name, CLUSTER_NAMELEN);
            return true;
        }
    }
    return false;
}

void clusterMaskOmittedSlots(unsigned char *bitmap, bool is_failover_auth_req) {
    if (!server.cluster_enabled || !server.cluster || !server.cluster->slot_migration_jobs) return;
    refreshSlotMigrationIndex();
    if (slot_migration_index.num_exports == 0) return;

    listIter li;
    listNode *ln;
    listRewind(slot_migration_index.exports, &li);
    while ((ln = listNext(&li)) != NULL) {
        slotMigrationJob *job = ln->value;
        if (!job->durable_handover) continue;
        bool should_mask = is_failover_auth_req ? (job->state == SLOT_EXPORT_PREPARED_ON_PRIMARY)
                                                : isDurableExportHiddenState(job);
        if (should_mask) {
            for (size_t i = 0; i < sizeof(job->slots_bitmap); i++) {
                bitmap[i] &= ~job->slots_bitmap[i];
            }
        }
    }
}

/* Returns 0 (allow), 1 (postpone client), or 2 (return -TRYAGAIN). */
int clusterGetSlotHandoverClientAction(int slot) {
    if (slot < 0 || slot >= CLUSTER_SLOTS) return 0;
    if (!server.cluster_enabled || !server.cluster || !server.cluster->slot_migration_jobs) return 0;
    if (!nodeIsPrimary(server.cluster->myself)) return 0;
    refreshSlotMigrationIndex();
    if (slot_migration_index.num_exports == 0) return 0;

    mstime_t now = mstime();
    listIter li;
    listNode *ln;
    listRewind(slot_migration_index.exports, &li);
    while ((ln = listNext(&li)) != NULL) {
        slotMigrationJob *job = ln->value;
        if (!job->durable_handover) continue;
        if (!bitmapTestBit(job->slots_bitmap, slot)) continue;
        if (job->state == SLOT_EXPORT_PREPARED || job->state == SLOT_EXPORT_COMMITTING) {
            if (job->postpone_deadline > 0 && now < job->postpone_deadline) {
                return 1; /* Postpone cleanly -> wakes with -MOVED on healthy handoff */
            }
            return 2; /* Past postpone_deadline or after restart -> -TRYAGAIN */
        }
    }
    return 0;
}

void clusterGetDurableHandoverStats(long long *source_prepared_out, long long *target_prepared_out) {
    long long source_prepared = 0, target_prepared = 0;
    if (server.cluster_enabled && server.cluster && server.cluster->slot_migration_jobs) {
        listIter li;
        listNode *ln;
        listRewind(server.cluster->slot_migration_jobs, &li);
        while ((ln = listNext(&li)) != NULL) {
            slotMigrationJob *job = ln->value;
            if (!job->durable_handover) continue;
            if (job->state == SLOT_EXPORT_PREPARED ||
                job->state == SLOT_EXPORT_COMMITTING ||
                job->state == SLOT_EXPORT_PREPARED_ON_PRIMARY) {
                source_prepared++;
            } else if (job->state == SLOT_IMPORT_PREPARED ||
                       job->state == SLOT_IMPORT_RECOVERING_PREPARED ||
                       job->state == SLOT_IMPORT_ABORTING ||
                       job->state == SLOT_IMPORT_FAILOVER_GRANTED ||
                       job->state == SLOT_IMPORT_COMMITTING ||
                       job->state == SLOT_IMPORT_PREPARED_ON_PRIMARY) {
                target_prepared++;
            }
        }
    }
    if (source_prepared_out) *source_prepared_out = source_prepared;
    if (target_prepared_out) *target_prepared_out = target_prepared;
}

void clusterResetSlotMigrationsOnClusterReset(int hard) {
    if (!server.cluster_enabled || !server.cluster || !server.cluster->slot_migration_jobs) return;
    if (!hard) return;
    bool had_open = false;
    listIter li;
    listNode *ln;
    listRewind(server.cluster->slot_migration_jobs, &li);
    while ((ln = listNext(&li)) != NULL) {
        slotMigrationJob *job = ln->value;
        if (isDurableHandoverOpenState(job)) {
            had_open = true;
            if (job->type == SLOT_MIGRATION_IMPORT) {
                setSlotImportingStateInAllDbs(job->slot_ranges, 0);
            }
            updateSlotMigrationJobState(job, SLOT_MIGRATION_JOB_FAILED);
            resetSlotMigrationJob(job);
        }
    }
    if (had_open) {
        serverLog(LL_WARNING, "Cleared open durable slot migration handover state due to CLUSTER RESET HARD.");
        unblockPostponedClients();
    }
    clusterCleanupSlotMigrationLog(0);
}

void fireModuleSlotMigrationEvent(slotMigrationJob *job, int subevent) {
    ValkeyModuleAtomicSlotMigrationInfo info = VALKEYMODULE_ATOMICSLOTMIGRATIONINFO_INITIALIZER_V1;
    info.num_slot_ranges = job->slot_ranges->len;
    info.slot_ranges = zmalloc(sizeof(ValkeyModuleSlotRange) * info.num_slot_ranges);
    for (uint32_t i = 0; i < info.num_slot_ranges; i++) {
        listNode *ln = listIndex(job->slot_ranges, i);
        slotRange *range = (slotRange *)ln->value;
        info.slot_ranges[i].start = range->start_slot;
        info.slot_ranges[i].end = range->end_slot;
    }
    memcpy(info.job_name, job->name, CLUSTER_NAMELEN);
    moduleFireServerEvent(VALKEYMODULE_EVENT_ATOMIC_SLOT_MIGRATION, subevent, &info);
    zfree(info.slot_ranges);
}

/* Save active slot imports and open durable handover PREPARE receipts to the
 * AOF file (for pure-RESP AOF rewrites when aof-use-rdb-preamble is no). */
int clusterAOFSaveSlotImports(rio *aof) {
    if (!server.cluster_enabled) return C_OK;
    if (listLength(server.cluster->slot_migration_jobs) == 0) return C_OK;
    listNode *ln;
    listIter li;
    listNode *ln2;
    listIter li2;
    listRewind(server.cluster->slot_migration_jobs, &li);
    while ((ln = listNext(&li)) != NULL) {
        slotMigrationJob *job = ln->value;
        if (isSlotMigrationJobFinished(job)) continue;

        if (isDurableHandoverOpenState(job)) {
            /* CLUSTER SYNCSLOTS PREPARE ROLE <TARGET|SOURCE> NAME <name>
             *   SOURCE <S> SOURCESHARD <SS> TARGET <T> TARGETSHARD <TS>
             *   SLOTSRANGE <start> <end> ... */
            const char *role = (job->type == SLOT_MIGRATION_EXPORT) ? "SOURCE" : "TARGET";
            long argc = 16 + (long)listLength(job->slot_ranges) * 2;
            if (rioWriteBulkCount(aof, '*', argc) == 0) return C_ERR;
            if (rioWriteBulkString(aof, "CLUSTER", 7) == 0) return C_ERR;
            if (rioWriteBulkString(aof, "SYNCSLOTS", 9) == 0) return C_ERR;
            if (rioWriteBulkString(aof, "PREPARE", 7) == 0) return C_ERR;
            if (rioWriteBulkString(aof, "ROLE", 4) == 0) return C_ERR;
            if (rioWriteBulkString(aof, role, 6) == 0) return C_ERR;
            if (rioWriteBulkString(aof, "NAME", 4) == 0) return C_ERR;
            if (rioWriteBulkString(aof, job->name, CLUSTER_NAMELEN) == 0) return C_ERR;
            if (rioWriteBulkString(aof, "SOURCE", 6) == 0) return C_ERR;
            if (rioWriteBulkString(aof, job->source_node_name, CLUSTER_NAMELEN) == 0) return C_ERR;
            if (rioWriteBulkString(aof, "SOURCESHARD", 11) == 0) return C_ERR;
            if (rioWriteBulkString(aof, job->source_shard_id, CLUSTER_NAMELEN) == 0) return C_ERR;
            if (rioWriteBulkString(aof, "TARGET", 6) == 0) return C_ERR;
            if (rioWriteBulkString(aof, job->target_node_name, CLUSTER_NAMELEN) == 0) return C_ERR;
            if (rioWriteBulkString(aof, "TARGETSHARD", 11) == 0) return C_ERR;
            if (rioWriteBulkString(aof, job->target_shard_id, CLUSTER_NAMELEN) == 0) return C_ERR;
            if (rioWriteBulkString(aof, "SLOTSRANGE", 10) == 0) return C_ERR;
            listRewind(job->slot_ranges, &li2);
            while ((ln2 = listNext(&li2)) != NULL) {
                slotRange *range = ln2->value;
                if (rioWriteBulkLongLong(aof, range->start_slot) == 0) return C_ERR;
                if (rioWriteBulkLongLong(aof, range->end_slot) == 0) return C_ERR;
            }
            continue;
        }

        if (job->type == SLOT_MIGRATION_EXPORT) continue;

        /* CLUSTER SYNCSLOTS ESTABLISH NAME <name> SLOTSRANGE <start> <end> ... */
        long argc = 6 + (long)listLength(job->slot_ranges) * 2;
        if (rioWriteBulkCount(aof, '*', argc) == 0) return C_ERR;
        if (rioWriteBulkString(aof, "CLUSTER", 7) == 0) return C_ERR;
        if (rioWriteBulkString(aof, "SYNCSLOTS", 9) == 0) return C_ERR;
        if (rioWriteBulkString(aof, "ESTABLISH", 9) == 0) return C_ERR;
        if (rioWriteBulkString(aof, "NAME", 4) == 0) return C_ERR;
        if (rioWriteBulkString(aof, job->name, CLUSTER_NAMELEN) == 0) return C_ERR;
        if (rioWriteBulkString(aof, "SLOTSRANGE", 10) == 0) return C_ERR;
        listRewind(job->slot_ranges, &li2);
        while ((ln2 = listNext(&li2)) != NULL) {
            slotRange *range = ln2->value;
            if (rioWriteBulkLongLong(aof, range->start_slot) == 0) return C_ERR;
            if (rioWriteBulkLongLong(aof, range->end_slot) == 0) return C_ERR;
        }
    }
    return C_OK;
}

/* Save the active slot imports and durable handover receipts to the RDB file. */
int clusterRDBSaveSlotImports(rio *rdb, int rdbver) {
    if (!server.cluster_enabled) return C_OK;
    if (listLength(server.cluster->slot_migration_jobs) == 0) return C_OK;
    listNode *ln;
    listIter li;
    listNode *ln2;
    listIter li2;
    listRewind(server.cluster->slot_migration_jobs, &li);
    while ((ln = listNext(&li)) != NULL) {
        slotMigrationJob *job = ln->value;
        if (isSlotMigrationJobFinished(job)) continue;

        if (job->type == SLOT_MIGRATION_IMPORT && isDurableHandoverOpenState(job)) {
            if (rdbver < 82) {
                serverLog(LL_WARNING, "Can't store durable slot import PREPARE state in RDB version %d", rdbver);
                return C_ERR;
            }
            if (rdbSaveType(rdb, RDB_OPCODE_SLOT_IMPORT_PREPARE) < 0) return C_ERR;
            if (rdbSaveRawString(rdb, (unsigned char *)job->name, CLUSTER_NAMELEN) < 0) return C_ERR;
            if (rdbSaveRawString(rdb, (unsigned char *)job->source_node_name, CLUSTER_NAMELEN) < 0) return C_ERR;
            if (rdbSaveRawString(rdb, (unsigned char *)job->source_shard_id, CLUSTER_NAMELEN) < 0) return C_ERR;
            if (rdbSaveRawString(rdb, (unsigned char *)job->target_node_name, CLUSTER_NAMELEN) < 0) return C_ERR;
            if (rdbSaveRawString(rdb, (unsigned char *)job->target_shard_id, CLUSTER_NAMELEN) < 0) return C_ERR;
            if (rdbSaveLen(rdb, listLength(job->slot_ranges)) < 0) return C_ERR;
            listRewind(job->slot_ranges, &li2);
            while ((ln2 = listNext(&li2)) != NULL) {
                slotRange *range = ln2->value;
                if (rdbSaveLen(rdb, range->start_slot) < 0) return C_ERR;
                if (rdbSaveLen(rdb, range->end_slot) < 0) return C_ERR;
            }
            continue;
        }

        if (job->type == SLOT_MIGRATION_EXPORT) {
            if (!isDurableHandoverOpenState(job)) continue;
            if (rdbver < 82) {
                serverLog(LL_WARNING, "Can't store durable slot export PREPARE state in RDB version %d", rdbver);
                return C_ERR;
            }
            if (rdbSaveType(rdb, RDB_OPCODE_SLOT_EXPORT_PREPARE) < 0) return C_ERR;
            if (rdbSaveRawString(rdb, (unsigned char *)job->name, CLUSTER_NAMELEN) < 0) return C_ERR;
            if (rdbSaveRawString(rdb, (unsigned char *)job->source_node_name, CLUSTER_NAMELEN) < 0) return C_ERR;
            if (rdbSaveRawString(rdb, (unsigned char *)job->source_shard_id, CLUSTER_NAMELEN) < 0) return C_ERR;
            if (rdbSaveRawString(rdb, (unsigned char *)job->target_node_name, CLUSTER_NAMELEN) < 0) return C_ERR;
            if (rdbSaveRawString(rdb, (unsigned char *)job->target_shard_id, CLUSTER_NAMELEN) < 0) return C_ERR;
            if (rdbSaveLen(rdb, listLength(job->slot_ranges)) < 0) return C_ERR;
            listRewind(job->slot_ranges, &li2);
            while ((ln2 = listNext(&li2)) != NULL) {
                slotRange *range = ln2->value;
                if (rdbSaveLen(rdb, range->start_slot) < 0) return C_ERR;
                if (rdbSaveLen(rdb, range->end_slot) < 0) return C_ERR;
            }
            continue;
        }

        if (rdbver < 80) {
            serverLog(LL_WARNING, "Can't store slot migrations in RDB version %d", rdbver);
            return C_ERR;
        }
        if (rdbSaveType(rdb, RDB_OPCODE_SLOT_IMPORT) < 0) return C_ERR;
        if (rdbSaveRawString(rdb, (unsigned char *)job->name, CLUSTER_NAMELEN) < 0) return C_ERR;
        if (rdbSaveLen(rdb, listLength(job->slot_ranges)) < 0) return C_ERR;
        listRewind(job->slot_ranges, &li2);
        while ((ln2 = listNext(&li2)) != NULL) {
            slotRange *range = ln2->value;
            if (rdbSaveLen(rdb, range->start_slot) < 0) return C_ERR;
            if (rdbSaveLen(rdb, range->end_slot) < 0) return C_ERR;
        }
    }
    return C_OK;
}

/* Load a single slot import from the RDB into dbarray. */
int clusterRDBLoadSlotImport(rio *rdb, serverDb **dbarray) {
    robj *job_name = NULL;
    list *slot_ranges = createSlotRangeList();
    uint64_t num_slot_ranges;
    if ((job_name = rdbLoadStringObject(rdb)) == NULL) goto err;
    if (sdslen(objectGetVal(job_name)) != CLUSTER_NAMELEN) {
        serverLog(LL_WARNING, "Invalid slot import job name length in RDB");
        goto err;
    }
    if ((num_slot_ranges = rdbLoadLen(rdb, NULL)) == RDB_LENERR) goto err;
    for (uint64_t i = 0; i < num_slot_ranges; i++) {
        uint64_t start_slot;
        uint64_t end_slot;
        if ((start_slot = rdbLoadLen(rdb, NULL)) == RDB_LENERR) goto err;
        if ((end_slot = rdbLoadLen(rdb, NULL)) == RDB_LENERR) goto err;
        if (start_slot >= CLUSTER_SLOTS || end_slot >= CLUSTER_SLOTS || start_slot > end_slot) {
            serverLog(LL_WARNING, "Invalid slot import range in RDB: start=%llu end=%llu",
                      (unsigned long long)start_slot, (unsigned long long)end_slot);
            goto err;
        }

        slotRange *slot_range = zmalloc(sizeof(slotRange));
        slot_range->start_slot = start_slot;
        slot_range->end_slot = end_slot;
        listAddNodeTail(slot_ranges, slot_range);
    }
    slotMigrationJob *new_import = createSlotImportJob(NULL, NULL, objectGetVal(job_name), slot_ranges, dbarray);
    slotMigrationJobListAdd(new_import, false);
    decrRefCount(job_name);
    return C_OK;

err:
    if (job_name) decrRefCount(job_name);
    if (slot_ranges) listRelease(slot_ranges);
    return C_ERR;
}

/* Load a durable slot import PREPARE record (RDB_OPCODE_SLOT_IMPORT_PREPARE, v82). */
int clusterRDBLoadSlotImportPrepare(rio *rdb, serverDb **dbarray) {
    robj *job_name = NULL, *source_id = NULL, *source_shard = NULL;
    robj *target_id = NULL, *target_shard = NULL;
    list *slot_ranges = createSlotRangeList();
    uint64_t num_slot_ranges;

    if ((job_name = rdbLoadStringObject(rdb)) == NULL) goto err;
    if ((source_id = rdbLoadStringObject(rdb)) == NULL) goto err;
    if ((source_shard = rdbLoadStringObject(rdb)) == NULL) goto err;
    if ((target_id = rdbLoadStringObject(rdb)) == NULL) goto err;
    if ((target_shard = rdbLoadStringObject(rdb)) == NULL) goto err;

    if (sdslen(objectGetVal(job_name)) != CLUSTER_NAMELEN ||
        sdslen(objectGetVal(source_id)) != CLUSTER_NAMELEN ||
        sdslen(objectGetVal(source_shard)) != CLUSTER_NAMELEN ||
        sdslen(objectGetVal(target_id)) != CLUSTER_NAMELEN ||
        sdslen(objectGetVal(target_shard)) != CLUSTER_NAMELEN) {
        serverLog(LL_WARNING, "Invalid slot import PREPARE identifier length in RDB");
        goto err;
    }

    if ((num_slot_ranges = rdbLoadLen(rdb, NULL)) == RDB_LENERR) goto err;
    for (uint64_t i = 0; i < num_slot_ranges; i++) {
        uint64_t start_slot, end_slot;
        if ((start_slot = rdbLoadLen(rdb, NULL)) == RDB_LENERR) goto err;
        if ((end_slot = rdbLoadLen(rdb, NULL)) == RDB_LENERR) goto err;
        if (start_slot >= CLUSTER_SLOTS || end_slot >= CLUSTER_SLOTS || start_slot > end_slot) {
            serverLog(LL_WARNING, "Invalid slot import PREPARE range in RDB: start=%llu end=%llu",
                      (unsigned long long)start_slot, (unsigned long long)end_slot);
            goto err;
        }
        slotRange *slot_range = zmalloc(sizeof(slotRange));
        slot_range->start_slot = start_slot;
        slot_range->end_slot = end_slot;
        listAddNodeTail(slot_ranges, slot_range);
    }

    /* Ignore records belonging to a different shard. */
    if (!server.cluster_enabled || !server.cluster || !server.cluster->myself ||
        (server.cluster->myself->shard_id[0] != '\0' &&
         memcmp(objectGetVal(target_shard), server.cluster->myself->shard_id, CLUSTER_NAMELEN) != 0)) {
        listRelease(slot_ranges);
        goto done;
    }

    slotMigrationJob *job = createSlotImportJob(NULL, NULL, objectGetVal(job_name), slot_ranges, dbarray);
    job->durable_handover = true;
    memcpy(job->source_node_name, objectGetVal(source_id), CLUSTER_NAMELEN);
    memcpy(job->source_shard_id, objectGetVal(source_shard), CLUSTER_NAMELEN);
    memcpy(job->target_node_name, objectGetVal(target_id), CLUSTER_NAMELEN);
    memcpy(job->target_shard_id, objectGetVal(target_shard), CLUSTER_NAMELEN);
    job->state = SLOT_IMPORT_PREPARED_ON_PRIMARY;
    slotMigrationJobListAdd(job, false);

done:
    decrRefCount(job_name);
    decrRefCount(source_id);
    decrRefCount(source_shard);
    decrRefCount(target_id);
    decrRefCount(target_shard);
    return C_OK;

err:
    if (job_name) decrRefCount(job_name);
    if (source_id) decrRefCount(source_id);
    if (source_shard) decrRefCount(source_shard);
    if (target_id) decrRefCount(target_id);
    if (target_shard) decrRefCount(target_shard);
    if (slot_ranges) listRelease(slot_ranges);
    return C_ERR;
}

/* Load a durable slot export PREPARE record (RDB_OPCODE_SLOT_EXPORT_PREPARE, v82). */
int clusterRDBLoadSlotExportPrepare(rio *rdb) {
    robj *job_name = NULL, *source_id = NULL, *source_shard = NULL;
    robj *target_id = NULL, *target_shard = NULL;
    list *slot_ranges = createSlotRangeList();
    uint64_t num_slot_ranges;

    if ((job_name = rdbLoadStringObject(rdb)) == NULL) goto err;
    if ((source_id = rdbLoadStringObject(rdb)) == NULL) goto err;
    if ((source_shard = rdbLoadStringObject(rdb)) == NULL) goto err;
    if ((target_id = rdbLoadStringObject(rdb)) == NULL) goto err;
    if ((target_shard = rdbLoadStringObject(rdb)) == NULL) goto err;

    if (sdslen(objectGetVal(job_name)) != CLUSTER_NAMELEN ||
        sdslen(objectGetVal(source_id)) != CLUSTER_NAMELEN ||
        sdslen(objectGetVal(source_shard)) != CLUSTER_NAMELEN ||
        sdslen(objectGetVal(target_id)) != CLUSTER_NAMELEN ||
        sdslen(objectGetVal(target_shard)) != CLUSTER_NAMELEN) {
        serverLog(LL_WARNING, "Invalid slot export PREPARE identifier length in RDB");
        goto err;
    }

    if ((num_slot_ranges = rdbLoadLen(rdb, NULL)) == RDB_LENERR) goto err;
    for (uint64_t i = 0; i < num_slot_ranges; i++) {
        uint64_t start_slot, end_slot;
        if ((start_slot = rdbLoadLen(rdb, NULL)) == RDB_LENERR) goto err;
        if ((end_slot = rdbLoadLen(rdb, NULL)) == RDB_LENERR) goto err;
        if (start_slot >= CLUSTER_SLOTS || end_slot >= CLUSTER_SLOTS || start_slot > end_slot) {
            serverLog(LL_WARNING, "Invalid slot export PREPARE range in RDB: start=%llu end=%llu",
                      (unsigned long long)start_slot, (unsigned long long)end_slot);
            goto err;
        }
        slotRange *slot_range = zmalloc(sizeof(slotRange));
        slot_range->start_slot = start_slot;
        slot_range->end_slot = end_slot;
        listAddNodeTail(slot_ranges, slot_range);
    }

    /* Ignore records belonging to a different shard. */
    if (!server.cluster_enabled || !server.cluster || !server.cluster->myself ||
        (server.cluster->myself->shard_id[0] != '\0' &&
         memcmp(objectGetVal(source_shard), server.cluster->myself->shard_id, CLUSTER_NAMELEN) != 0)) {
        listRelease(slot_ranges);
        goto done;
    }

    slotMigrationJob *job = zcalloc(sizeof(slotMigrationJob));
    job->ctime = server.unixtime;
    job->last_update = job->ctime;
    job->last_ack = job->ctime;
    job->type = SLOT_MIGRATION_EXPORT;
    job->is_tracking_only = true;
    job->durable_handover = true;
    memcpy(job->name, objectGetVal(job_name), CLUSTER_NAMELEN);
    memcpy(job->source_node_name, objectGetVal(source_id), CLUSTER_NAMELEN);
    memcpy(job->source_shard_id, objectGetVal(source_shard), CLUSTER_NAMELEN);
    memcpy(job->target_node_name, objectGetVal(target_id), CLUSTER_NAMELEN);
    memcpy(job->target_shard_id, objectGetVal(target_shard), CLUSTER_NAMELEN);
    job->slot_ranges = slot_ranges;
    job->slot_ranges_str = representSlotRangeList(slot_ranges);
    populateJobSlotsBitmap(job);
    job->description = generateSlotMigrationJobDescription(job, NULL);
    job->state = SLOT_EXPORT_PREPARED_ON_PRIMARY;
    slotMigrationJobListAdd(job, false);

done:
    decrRefCount(job_name);
    decrRefCount(source_id);
    decrRefCount(source_shard);
    decrRefCount(target_id);
    decrRefCount(target_shard);
    return C_OK;

err:
    if (job_name) decrRefCount(job_name);
    if (source_id) decrRefCount(source_id);
    if (source_shard) decrRefCount(source_shard);
    if (target_id) decrRefCount(target_id);
    if (target_shard) decrRefCount(target_shard);
    if (slot_ranges) listRelease(slot_ranges);
    return C_ERR;
}

/* -------------------------------- TARGET -------------------------------------
 *
 * During a slot migration, the target is informed of a migration by the source
 * through the CLUSTER SYNCSLOTS ESTABLISH command. From here, the target tracks
 * the migration via its own slotMigrationJob.
 *
 * If we encounter an error, the import will be marked as failed and the
 * connection to the source will be closed. From here, the operator will need to
 * restart the migration from the source side.
 *
 * State Machine:
 *        SYNCSLOTS ESTABLISH│
 *                ┌──────────▼─────────┐
 *                │SLOT_IMPORT_WAIT_ACK┼──────┐
 *                └──────────┬─────────┘      │
 *              SYNCSLOTS ACK│                │
 *            ┌──────────────▼─────────────┐  │
 *            │SLOT_IMPORT_RECEIVE_SNAPSHOT┼──┤
 *            └──────────────┬─────────────┘  │
 *     SYNCSLOTS SNAPSHOT-EOF│                │
 *           ┌───────────────▼──────────────┐ │
 *           │SLOT_IMPORT_WAITING_FOR_PAUSED┼─┤
 *           └───────────────┬──────────────┘ │
 *           SYNCSLOTS PAUSED│                │
 *           ┌───────────────▼──────────────┐ │ Error Conditions:
 *           │SLOT_IMPORT_FAILOVER_REQUESTED┼─┤  1. OOM
 *           └───────────────┬──────────────┘ │  2. Slot Ownership Change
 * SYNCSLOTS FAILOVER-GRANTED│                │  3. FLUSHDB
 *            ┌──────────────▼─────────────┐  │  4. Connection Lost
 *            │SLOT_IMPORT_FAILOVER_GRANTED┼──┤  5. No ACK from source (timeout)
 *            └──────────────┬─────────────┘  │  6. Demoted to replica
 *         Takeover Performed│                │
 *            ┌──────────────▼───────────┐    │
 *            │SLOT_MIGRATION_JOB_SUCCESS┼────┼─────────────────┐
 *            └──────────────────────────┘    │                 │
 *                                            │Still primary?   │Demoted to replica?
 *             ┌──────────────────────────────▼─┐               │
 *             │SLOT_IMPORT_FINISHED_CLEANING_UP│               │
 *             └─────────────┬──────────────────┘               │
 *   Unowned Slots Cleaned Up│                                  │
 *             ┌─────────────▼───────────┐                      │
 *             │SLOT_MIGRATION_JOB_FAILED│                      │
 *             └─────────────────────────┘                      │
 *                                                              │
 *        ┌────────────────────────────────┐                    │
 *        │SLOT_IMPORT_OCCURRING_ON_PRIMARY◄────────────────────┘
 *        └────────────────────────────────┘
 *                     (see below)
 *
 * State Machine (Replica):
 *
 *    SYNCSLOTS ESTABLISH or │
 *    RDB Aux field load or  |
 *    demotion during import |
 *    ┌──────────────────────▼─────────┐
 *    │SLOT_IMPORT_OCCURRING_ON_PRIMARY┼──────┐
 *    └──────────────────────┬─────────┘      │ Error Conditions:
 * SYNCSLOTS FINISH (SUCCESS)│                │  1. SYNCSLOTS FINISH (FAILURE)
 *             ┌─────────────▼────────────┐   │  2. Full sync with any primary
 *             │SLOT_MIGRATION_JOB_SUCCESS│   │  3. Promoted to primary
 *             └──────────────────────────┘   │
 *                                            │
 *                      Promoted to primary?  │
 *                           ┌────────────────┤
 *          ┌────────────────▼───────────────┐│
 *          │SLOT_IMPORT_FINISHED_CLEANING_UP││
 *          └────────────────┬───────────────┘│
 *   Unowned Slots Cleaned Up│                │ Still replica?
 *             ┌─────────────▼───────────┐    │
 *             │SLOT_MIGRATION_JOB_FAILED◄────┘
 *             └─────────────────────────┘
 *
 */

bool clusterIsSlotImporting(int slot) {
    if (slot < 0 || slot >= CLUSTER_SLOTS) return false;
    refreshSlotMigrationIndex();
    return slot_migration_index.slot_importing[slot];
}

int validateSlotMigrationCanStartOrReply(client *c) {
    if (moduleVerifyAllAllowAtomicSlotMigrationOrReply(c) == C_ERR) {
        return C_ERR;
    }
    if (!nodeIsPrimary(server.cluster->myself)) {
        addReplyError(c, "Slot migration can only be used on primary nodes.");
        return C_ERR;
    }

    if (isAnySlotInManualImportingState()) {
        addReplyError(c, "Slots are being manually imported");
        return C_ERR;
    }
    if (isAnySlotInManualMigratingState()) {
        addReplyError(c, "Slots are being manually migrated");
        return C_ERR;
    }
    return C_OK;
}

/* Sent by the source to the target to initiate the AOF formatted snapshot.
 * Note that if there is an error in the request, we send a fail message in
 * order to prevent infinite retry in the case of incompatibility.
 *
 * CLUSTER SYNCSLOTS ESTABLISH is the only CLUSTER SYNCSLOTS subcommand that
 * will return a reply. Errors are written from the perspective of the end user
 * to help with debugging migrations. */
void clusterCommandSyncSlotsEstablish(client *c) {
    char *name = NULL;
    clusterNode *source_node = NULL;
    clusterNode *owning_node = NULL;
    char *source_node_name = NULL;
    char *source_shard_arg = NULL;
    bool durable_requested = false;
    list *slot_ranges = NULL;

    if (c->slot_migration_job) {
        addReplyError(c, "CLUSTER SYNCSLOTS ESTABLISH is not allowed on a "
                         "client that is already a slot migration client");
        return;
    }

    if (!mustObeyClient(c) && validateSlotMigrationCanStartOrReply(c) == C_ERR) {
        return;
    }

    /* Order agnostic. */
    bool is_tracking_only = c->flag.primary || c->id == CLIENT_ID_AOF;
    int i = 3;
    while (i < c->argc) {
        if (!strcasecmp(objectGetVal(c->argv[i]), "source")) {
            if (source_node || source_node_name || i + 1 >= c->argc ||
                sdslen(objectGetVal(c->argv[i + 1])) != CLUSTER_NAMELEN) {
                addReplyErrorObject(c, shared.syntaxerr);
                goto cleanup;
            }
            source_node_name = objectGetVal(c->argv[i + 1]);
            if (is_tracking_only) {
                /* If this is a primary or AOF client, we don't require looking up
                 * the source node in cluster topology (cluster config may differ). */
                i += 2;
                continue;
            }
            source_node = clusterLookupNode(source_node_name, CLUSTER_NAMELEN);
            i += 2;

            if (!source_node) {
                addReplyError(c, "Target node does not know the source node");
                goto cleanup;
            }
            if (source_node == server.cluster->myself) {
                addReplyError(c, "Source node is target node itself");
                goto cleanup;
            }
            continue;
        }
        if (!strcasecmp(objectGetVal(c->argv[i]), "name")) {
            if (name || i + 1 >= c->argc ||
                sdslen(objectGetVal(c->argv[i + 1])) != CLUSTER_NAMELEN) {
                addReplyErrorObject(c, shared.syntaxerr);
                goto cleanup;
            }
            name = objectGetVal(c->argv[i + 1]);
            i += 2;
            continue;
        }
        if (!strcasecmp(objectGetVal(c->argv[i]), "durable-handover")) {
            if (durable_requested) {
                addReplyErrorObject(c, shared.syntaxerr);
                goto cleanup;
            }
            durable_requested = true;
            i += 1;
            continue;
        }
        if (!strcasecmp(objectGetVal(c->argv[i]), "sourceshard")) {
            if (source_shard_arg || i + 1 >= c->argc ||
                sdslen(objectGetVal(c->argv[i + 1])) != CLUSTER_NAMELEN) {
                addReplyErrorObject(c, shared.syntaxerr);
                goto cleanup;
            }
            source_shard_arg = objectGetVal(c->argv[i + 1]);
            i += 2;
            continue;
        }
        if (!strcasecmp(objectGetVal(c->argv[i]), "slotsrange")) {
            if (slot_ranges) {
                addReplyErrorObject(c, shared.syntaxerr);
                goto cleanup;
            }
            /* parseSlotRanges will set i for the next iteration */
            slot_ranges = parseSlotRangesOrReply(c, i + 1, &i, is_tracking_only ? NULL : &owning_node);
            if (slot_ranges == NULL) {
                goto cleanup;
            }

            if (!is_tracking_only) {
                listIter li;
                listNode *ln;
                listRewind(slot_ranges, &li);
                while ((ln = listNext(&li)) != NULL) {
                    slotRange *range = ln->value;
                    for (int s = range->start_slot; s <= range->end_slot; s++) {
                        if (clusterIsSlotImporting(s) || clusterSlotMigrationOverlapsSlot(s)) {
                            addReplyError(c, "Slot is already being imported on "
                                             "the target by a different migration");
                            goto cleanup;
                        }
                    }
                }
            }

            continue;
        }
        addReplyErrorObject(c, shared.syntaxerr);
        goto cleanup;
    }
    bool all_fields_found = name != NULL && slot_ranges != NULL;
    if (!is_tracking_only) {
        all_fields_found = all_fields_found && source_node != NULL;
    }
    if (!all_fields_found) {
        addReplyErrorObject(c, shared.syntaxerr);
        goto cleanup;
    }
    if (source_node && source_node != owning_node) {
        addReplyError(c, "Target node does not agree about current slot ownership");
        goto cleanup;
    }

    bool durable_enabled = false;
    if (!is_tracking_only) {
        durable_enabled = server.cluster_slot_migration_durable_handover;
        if (durable_requested && !durable_enabled) {
            addReplyError(c, "Source requested durable handover, but cluster-slot-migration-durable-handover is disabled on target");
            goto cleanup;
        }
        if (!durable_requested && durable_enabled) {
            addReplyError(c, "Target has cluster-slot-migration-durable-handover enabled, but source did not request durable handover");
            goto cleanup;
        }
        if (durable_requested) {
            if (!source_shard_arg) {
                addReplyError(c, "DURABLE-HANDOVER requires SOURCESHARD");
                goto cleanup;
            }
            if (source_node->shard_id[0] != '\0' &&
                memcmp(source_shard_arg, source_node->shard_id, CLUSTER_NAMELEN) != 0) {
                addReplyError(c, "Source shard ID mismatch");
                goto cleanup;
            }
            if (source_node->data_received > 0 && !nodeSupportsDurableHandover(source_node)) {
                addReplyError(c, "Source node does not support durable slot migration handover");
                goto cleanup;
            }
            sds err = NULL;
            if (!validateDurableHandoverPreconditions(&err)) {
                addReplyError(c, err);
                sdsfree(err);
                goto cleanup;
            }
        }
    }

    slotMigrationJob *job = createSlotImportJob(c, source_node, name, slot_ranges, server.db);
    if (durable_requested) {
        job->durable_handover = true;
        if (source_shard_arg) memcpy(job->source_shard_id, source_shard_arg, CLUSTER_NAMELEN);
        if (source_node_name) memcpy(job->source_node_name, source_node_name, CLUSTER_NAMELEN);
        if (server.cluster->myself->shard_id[0] != '\0') {
            memcpy(job->target_shard_id, server.cluster->myself->shard_id, CLUSTER_NAMELEN);
        }
    }
    if (!is_tracking_only) {
        job->started_event_fired = true;
        fireModuleSlotMigrationEvent(job, VALKEYMODULE_SUBEVENT_ATOMIC_SLOT_MIGRATION_IMPORT_STARTED);
    } else if (!server.loading) {
        job->started_event_fired = true;
        fireModuleSlotMigrationEvent(job, VALKEYMODULE_SUBEVENT_ATOMIC_SLOT_MIGRATION_IMPORT_STARTED);
    }
    slotMigrationJobListAdd(job, true);
    /* A forkless sync that is still scanning would drop the migration's
     * SYNCSLOTS commands, so stop it. The replicas retry with a fork. */
    if (forklessIteratorOwnsIncomingReplication()) forklessSaveCancel();

    clusterDoBeforeSleep(CLUSTER_TODO_HANDLE_SLOT_MIGRATION);
    forceCommandPropagation(c, PROPAGATE_REPL | PROPAGATE_AOF);
    addReply(c, shared.ok);
    if (job->client) job->client->flag.reply_off = 1;
    return;

cleanup:
    if (slot_ranges) {
        listRelease(slot_ranges);
    }
    return;
}

/* Sent by the source to the target after dumping the snapshot in AOF format. */
void clusterCommandSyncSlotsSnapshotEof(client *c) {
    if (!c->slot_migration_job) {
        addReplyError(c, "CLUSTER SYNCSLOTS SNAPSHOT-EOF should only be used "
                         "by slot migration clients");
        return;
    }
    slotMigrationJob *job = c->slot_migration_job;
    serverAssert(isSlotMigrationJobInProgress(job));
    if (job->state != SLOT_IMPORT_RECEIVE_SNAPSHOT) {
        serverLog(LL_WARNING,
                  "Received CLUSTER SYNCSLOTS SNAPSHOT-EOF from slot migration "
                  "%s, but not currently loading an AOF snapshot. Failing "
                  "migration.",
                  job->description);
        finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED,
                               "Unexpected state machine transition");
        return;
    }
    serverLog(LL_NOTICE,
              "Slot migration %s successfully received slot snapshot. "
              "Beginning incremental stream...",
              job->description);

    /* Under appendfsync always, snapshot keys are fsynced as they arrive, and
     * any buffered tail keys are flushed together with Target PREPARE. */
    sendSyncSlotsMessage(job, "REQUEST-PAUSE");
    updateSlotMigrationJobState(job, SLOT_IMPORT_WAITING_FOR_PAUSED);
}

/* Sent by the source to the target as a marker of when the pause
 * began (therefore, target is caught up once read). */
void clusterCommandSyncSlotsPaused(client *c) {
    if (!c->slot_migration_job) {
        addReplyError(c, "CLUSTER SYNCSLOTS PAUSED should only be used by slot "
                         "migration clients");
        return;
    }
    slotMigrationJob *job = c->slot_migration_job;
    serverAssert(isSlotMigrationJobInProgress(job));
    if (job->state != SLOT_IMPORT_WAITING_FOR_PAUSED) {
        serverLog(LL_WARNING,
                  "Received unexpected CLUSTER SYNCSLOTS PAUSED from slot "
                  "migration %s, . Failing migration.",
                  job->description);
        finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED,
                               "Unexpected state machine transition");
        return;
    }
    if (job->durable_handover) {
        /* Defer Target PREPARE propagation + synchronous fsync to beforeSleep
         * (execution_nesting == 0) so AOF propagation runs immediately before
         * flushAppendOnlyFile(1) and REQUEST-FAILOVER. */
        job->target_prepare_pending = true;
        clusterDoBeforeSleep(CLUSTER_TODO_HANDLE_SLOT_MIGRATION);
        return;
    }
    /* Mode "no": pure legacy ASM flow. */
    sendSyncSlotsMessage(job, "REQUEST-FAILOVER");
    updateSlotMigrationJobState(job, SLOT_IMPORT_FAILOVER_REQUESTED);
}

/* Sent by the source to the target to grant final authorization for
 * failover. */
void clusterCommandSyncSlotsFailoverGranted(client *c) {
    if (!c->slot_migration_job) {
        addReplyError(c, "CLUSTER SYNCSLOTS FAILOVER-GRANTED should only be "
                         "used by slot migration clients");
        return;
    }
    slotMigrationJob *job = c->slot_migration_job;
    serverAssert(isSlotMigrationJobInProgress(job));
    if (job->state == SLOT_IMPORT_ABORTING) {
        /* Reject late grants once target abort has begun. */
        serverLog(LL_NOTICE,
                  "Ignoring late FAILOVER-GRANTED for aborting durable slot migration %s",
                  job->description);
        return;
    }
    if (job->durable_handover) {
        if (job->state != SLOT_IMPORT_PREPARED) {
            serverLog(LL_WARNING,
                      "Received unexpected CLUSTER SYNCSLOTS FAILOVER-GRANTED for durable slot migration %s in state %s",
                      job->description, slotMigrationJobStateToString(job->state));
            return;
        }
        job->request_failover_pending = false;
        updateSlotMigrationJobState(job, SLOT_IMPORT_FAILOVER_GRANTED);
        clusterDoBeforeSleep(CLUSTER_TODO_HANDLE_SLOT_MIGRATION);
        return;
    }

    if (job->state != SLOT_IMPORT_FAILOVER_REQUESTED) {
        serverLog(LL_WARNING,
                  "Received CLUSTER SYNCSLOTS FAILOVER-GRANTED from slot "
                  "migration %s, but we never sent a failover request. Failing "
                  "migration.",
                  job->description);
        finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED,
                               "Unexpected state machine transition");
        return;
    }
    updateSlotMigrationJobState(job, SLOT_IMPORT_FAILOVER_GRANTED);
    clusterDoBeforeSleep(CLUSTER_TODO_HANDLE_SLOT_MIGRATION);
}

/* Sent by the source to the target when rejecting REQUEST-FAILOVER before
 * Source PREPARE is persisted. */
void clusterCommandSyncSlotsFailoverRejected(client *c) {
    if (!c->slot_migration_job) {
        addReplyError(c, "CLUSTER SYNCSLOTS FAILOVER-REJECTED should only be "
                         "used by slot migration clients");
        return;
    }
    slotMigrationJob *job = c->slot_migration_job;
    if (!isSlotMigrationJobInProgress(job)) return;
    if (job->durable_handover) {
        if (job->state == SLOT_IMPORT_PREPARED) {
            enterTargetImportAborting(job, "Failover rejected by source");
            return;
        }
        if (job->state == SLOT_IMPORT_ABORTING) return;
    }
    finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED, "Failover rejected by source");
}

static void recordDurableHandoverReplOffset(client *c) {
    if (c && c->flag.primary && c->repl_data) {
        long long cmd_end_off =
            c->repl_data->read_reploff - (long long)sdslen(c->querybuf) + (long long)c->qb_pos;
        if (cmd_end_off > server.last_durable_handover_repl_offset) {
            server.last_durable_handover_repl_offset = cmd_end_off;
        }
    }
    if (server.primary_repl_offset > server.last_durable_handover_repl_offset) {
        server.last_durable_handover_repl_offset = server.primary_repl_offset;
    }
}

static void sendFailoverRejectedAndCloseAfterReply(slotMigrationJob *job) {
    if (!job->client) return;
    client *c = job->client;
    sendSyncSlotsMessage(job, "FAILOVER-REJECTED");
    c->slot_migration_job = NULL;
    c->flag.close_after_reply = 1;
    job->client = NULL;
}

/* Replicated / AOF-replayed unified Target or Source PREPARE receipt:
 * CLUSTER SYNCSLOTS PREPARE ROLE <TARGET|SOURCE> NAME <job>
 *   SOURCE <S-id> SOURCESHARD <S-shard-id>
 *   TARGET <T-id> TARGETSHARD <T-shard-id> SLOTSRANGE <s1 e1 ...> */
void clusterCommandSyncSlotsPrepare(client *c) {
    if (!mustObeyClient(c)) {
        addReplyError(c, "CLUSTER SYNCSLOTS PREPARE should only be used by replication or AOF");
        return;
    }

    char *role = NULL;
    char *name = NULL, *source_id = NULL, *source_shard = NULL;
    char *target_id = NULL, *target_shard = NULL;
    list *slot_ranges = NULL;

    int i = 3;
    while (i < c->argc) {
        if (!strcasecmp(objectGetVal(c->argv[i]), "role") && i + 1 < c->argc) {
            role = objectGetVal(c->argv[i + 1]);
            i += 2;
        } else if (!strcasecmp(objectGetVal(c->argv[i]), "name") && i + 1 < c->argc &&
                   sdslen(objectGetVal(c->argv[i + 1])) == CLUSTER_NAMELEN) {
            name = objectGetVal(c->argv[i + 1]);
            i += 2;
        } else if (!strcasecmp(objectGetVal(c->argv[i]), "source") && i + 1 < c->argc &&
                   sdslen(objectGetVal(c->argv[i + 1])) == CLUSTER_NAMELEN) {
            source_id = objectGetVal(c->argv[i + 1]);
            i += 2;
        } else if (!strcasecmp(objectGetVal(c->argv[i]), "sourceshard") && i + 1 < c->argc &&
                   sdslen(objectGetVal(c->argv[i + 1])) == CLUSTER_NAMELEN) {
            source_shard = objectGetVal(c->argv[i + 1]);
            i += 2;
        } else if (!strcasecmp(objectGetVal(c->argv[i]), "target") && i + 1 < c->argc &&
                   sdslen(objectGetVal(c->argv[i + 1])) == CLUSTER_NAMELEN) {
            target_id = objectGetVal(c->argv[i + 1]);
            i += 2;
        } else if (!strcasecmp(objectGetVal(c->argv[i]), "targetshard") && i + 1 < c->argc &&
                   sdslen(objectGetVal(c->argv[i + 1])) == CLUSTER_NAMELEN) {
            target_shard = objectGetVal(c->argv[i + 1]);
            i += 2;
        } else if (!strcasecmp(objectGetVal(c->argv[i]), "slotsrange")) {
            if (slot_ranges) {
                addReplyErrorObject(c, shared.syntaxerr);
                goto cleanup;
            }
            slot_ranges = parseSlotRangesOrReply(c, i + 1, &i, NULL);
            if (!slot_ranges) goto cleanup;
        } else {
            addReplyErrorObject(c, shared.syntaxerr);
            goto cleanup;
        }
    }

    if (!role || !name || !source_id || !source_shard || !target_id || !target_shard || !slot_ranges) {
        addReplyErrorObject(c, shared.syntaxerr);
        goto cleanup;
    }

    bool is_target = !strcasecmp(role, "target");
    bool is_source = !strcasecmp(role, "source");
    if (!is_target && !is_source) {
        addReplyErrorObject(c, shared.syntaxerr);
        goto cleanup;
    }

    if (c->flag.primary) {
        recordDurableHandoverReplOffset(c);
    }

    const char *expected_shard = is_target ? target_shard : source_shard;
    if (!server.cluster_enabled || !server.cluster || !server.cluster->myself ||
        (server.cluster->myself->shard_id[0] != '\0' &&
         memcmp(expected_shard, server.cluster->myself->shard_id, CLUSTER_NAMELEN) != 0)) {
        listRelease(slot_ranges);
        addReply(c, shared.ok);
        return;
    }

    if (is_target) {
        slotMigrationJob *job = clusterLookupMigrationJobById(name);
        if (job && job->type == SLOT_MIGRATION_IMPORT && !isSlotMigrationJobFinished(job)) {
            listRelease(slot_ranges);
            slot_ranges = NULL;
            job->durable_handover = true;
            job->is_tracking_only = true;
            memcpy(job->target_node_name, target_id, CLUSTER_NAMELEN);
            memcpy(job->target_shard_id, target_shard, CLUSTER_NAMELEN);
            memcpy(job->source_node_name, source_id, CLUSTER_NAMELEN);
            memcpy(job->source_shard_id, source_shard, CLUSTER_NAMELEN);
            updateSlotMigrationJobState(job, SLOT_IMPORT_PREPARED_ON_PRIMARY);
        } else {
            job = createSlotImportJob(c, NULL, name, slot_ranges, server.db);
            slot_ranges = NULL;
            job->durable_handover = true;
            job->is_tracking_only = true;
            memcpy(job->target_node_name, target_id, CLUSTER_NAMELEN);
            memcpy(job->target_shard_id, target_shard, CLUSTER_NAMELEN);
            memcpy(job->source_node_name, source_id, CLUSTER_NAMELEN);
            memcpy(job->source_shard_id, source_shard, CLUSTER_NAMELEN);
            job->state = SLOT_IMPORT_PREPARED_ON_PRIMARY;
            slotMigrationJobListAdd(job, true);
        }
    } else {
        slotMigrationJob *job = clusterLookupMigrationJobById(name);
        if (job && job->type == SLOT_MIGRATION_EXPORT && !isSlotMigrationJobFinished(job)) {
            listRelease(slot_ranges);
            slot_ranges = NULL;
            job->is_tracking_only = true;
            job->durable_handover = true;
            memcpy(job->source_node_name, source_id, CLUSTER_NAMELEN);
            memcpy(job->source_shard_id, source_shard, CLUSTER_NAMELEN);
            memcpy(job->target_node_name, target_id, CLUSTER_NAMELEN);
            memcpy(job->target_shard_id, target_shard, CLUSTER_NAMELEN);
            updateSlotMigrationJobState(job, SLOT_EXPORT_PREPARED_ON_PRIMARY);
        } else {
            job = zcalloc(sizeof(slotMigrationJob));
            job->ctime = server.unixtime;
            job->last_update = job->ctime;
            job->last_ack = job->ctime;
            job->type = SLOT_MIGRATION_EXPORT;
            job->is_tracking_only = true;
            job->durable_handover = true;
            memcpy(job->name, name, CLUSTER_NAMELEN);
            memcpy(job->source_node_name, source_id, CLUSTER_NAMELEN);
            memcpy(job->source_shard_id, source_shard, CLUSTER_NAMELEN);
            memcpy(job->target_node_name, target_id, CLUSTER_NAMELEN);
            memcpy(job->target_shard_id, target_shard, CLUSTER_NAMELEN);
            job->slot_ranges = slot_ranges;
            slot_ranges = NULL;
            job->slot_ranges_str = representSlotRangeList(job->slot_ranges);
            populateJobSlotsBitmap(job);
            job->description = generateSlotMigrationJobDescription(job, NULL);
            job->state = SLOT_EXPORT_PREPARED_ON_PRIMARY;
            slotMigrationJobListAdd(job, true);
        }
    }

    forceCommandPropagation(c, PROPAGATE_REPL | PROPAGATE_AOF);
    addReply(c, shared.ok);
    return;

cleanup:
    if (slot_ranges) listRelease(slot_ranges);
}

/* Sent by a primary to replicas / AOF to record slot migration completion. */
void clusterCommandSyncSlotsFinish(client *c) {
    /* FINISH is sent within the replication / AOF stream, so it must
     * originate from a primary or AOF client. */
    if (!mustObeyClient(c)) {
        addReplyError(c, "CLUSTER SYNCSLOTS FINISH should only be used "
                         "by slot migration clients");
        return;
    }

    char *name = NULL;
    char *state = NULL;
    char *message = NULL;
    int i = 3;
    while (i < c->argc) {
        if (!strcasecmp(objectGetVal(c->argv[i]), "state")) {
            if (state || i + 1 >= c->argc) {
                addReplyErrorObject(c, shared.syntaxerr);
                return;
            }
            state = objectGetVal(c->argv[i + 1]);
            i += 2;
            continue;
        }
        if (!strcasecmp(objectGetVal(c->argv[i]), "name")) {
            if (name || i + 1 >= c->argc ||
                sdslen(objectGetVal(c->argv[i + 1])) != CLUSTER_NAMELEN) {
                addReplyErrorObject(c, shared.syntaxerr);
                return;
            }
            name = objectGetVal(c->argv[i + 1]);
            i += 2;
            continue;
        }
        if (!strcasecmp(objectGetVal(c->argv[i]), "message")) {
            if (message || i + 1 >= c->argc) {
                addReplyErrorObject(c, shared.syntaxerr);
                return;
            }
            message = objectGetVal(c->argv[i + 1]);
            i += 2;
            continue;
        }
        addReplyErrorObject(c, shared.syntaxerr);
        return;
    }

    /* Message is optional, state and name are required. */
    if (!state || !name) {
        addReplyErrorObject(c, shared.syntaxerr);
        return;
    }

    slotMigrationJobState target_state;
    if (!strcasecmp(state, "success")) {
        target_state = SLOT_MIGRATION_JOB_SUCCESS;
    } else if (!strcasecmp(state, "failed")) {
        target_state = SLOT_MIGRATION_JOB_FAILED;
    } else {
        addReplyErrorObject(c, shared.syntaxerr);
        return;
    }

    slotMigrationJob *job = clusterLookupMigrationJobById(name);
    if (!job) {
        /* Idempotent during AOF load / replication (e.g. mismatched shard or pruned job). */
        if (server.loading || c->id == CLIENT_ID_AOF || c->flag.primary) {
            if (c->flag.primary) recordDurableHandoverReplOffset(c);
            addReply(c, shared.ok);
            forceCommandPropagation(c, PROPAGATE_REPL | PROPAGATE_AOF);
            return;
        }
        addReplyError(c, "No such slot migration job");
        return;
    }

    if (c->flag.primary && job->durable_handover) {
        recordDurableHandoverReplOffset(c);
    }
    addReply(c, shared.ok);
    forceCommandPropagation(c, PROPAGATE_REPL | PROPAGATE_AOF);

    if (job->state == target_state) return;

    /* Replaying a successful durable export or failed durable import from the
     * AOF:
     * - Successful durable export: the shard gave these slots away at this
     *   point of the log, so keys loaded for them so far are not ours (still
     *   in the AOF only if the process died between the FINISH fsync and
     *   flushing the deletions).
     * - Failed durable import: the import aborted and any hidden keys loaded
     *   for it are stale (still in the AOF only if the process died between
     *   FINISH failed fsync and deleting those keys). Without this, if the
     *   slot has no owner in nodes.conf on restart, startup verification would
     *   adopt the leftover keys.
     * Nothing is propagated while loading. */
    if (job->durable_handover && c->id == CLIENT_ID_AOF &&
        ((target_state == SLOT_MIGRATION_JOB_SUCCESS && job->type == SLOT_MIGRATION_EXPORT) ||
         (target_state == SLOT_MIGRATION_JOB_FAILED && job->type == SLOT_MIGRATION_IMPORT))) {
        listIter li;
        listNode *ln;
        listRewind(job->slot_ranges, &li);
        while ((ln = listNext(&li)) != NULL) {
            slotRange *range = ln->value;
            for (int i = range->start_slot; i <= range->end_slot; i++) {
                if (!isSlotPreservedByOtherMigration(i, job)) delKeysInSlot(i, 0, false, false);
            }
        }
    }

    finishSlotMigrationJob(job, target_state, message);
}

slotMigrationJob *createSlotImportJob(client *c,
                                      clusterNode *source_node,
                                      char *name,
                                      list *slot_ranges,
                                      serverDb **dbarray) {
    slotMigrationJob *job = zcalloc(sizeof(slotMigrationJob));
    memcpy(job->name, name, CLUSTER_NAMELEN);
    job->ctime = server.unixtime;
    job->last_update = job->ctime;
    job->last_ack = job->ctime;
    job->type = SLOT_MIGRATION_IMPORT;
    job->slot_ranges = slot_ranges;
    job->slot_ranges_str = representSlotRangeList(slot_ranges);
    populateJobSlotsBitmap(job);
    job->description = generateSlotMigrationJobDescription(job, source_node);

    /* Mark all the slots as importing in the kvstore. During a swapdb load,
     * dbarray is the temporary db, not server.db, which still holds the old
     * dataset. */
    for (int i = 0; i < server.dbnum; i++) setSlotImportingStateInDb(dbarray[i], slot_ranges, 1);

    serverLog(LL_NOTICE, "New slot import job created: %s.", job->description);

    job->is_tracking_only = !c || c->flag.primary || c->id == CLIENT_ID_AOF;
    if (job->is_tracking_only) {
        /* If the client is a primary, we enter a special tracking state that
         * will only be used to hide the dirty keys during the import.
         *
         * If there is no client (RDB load) or the client is the AOF - we create
         * a tracking entry in case we use this snapshot to partial sync with
         * our primary node. If we full sync the entry will be removed. If we
         * are still a primary, or we end up being promoted, we still need this
         * tracking entry to know to broadcast FINISH to our replicas. */
        /* The job is not in the job list yet, so no index invalidation is needed. */
        job->state = SLOT_IMPORT_OCCURRING_ON_PRIMARY;
        return job;
    }

    serverAssert(source_node != NULL);
    memcpy(job->source_node_name, source_node->name, CLUSTER_NAMELEN);
    memcpy(job->target_node_name, server.cluster->myself->name, CLUSTER_NAMELEN);

    /* The job is not in the job list yet, so no index invalidation is needed. */
    job->state = SLOT_IMPORT_WAIT_ACK;
    job->client = c;
    job->client->slot_migration_job = job;
    if (c && c->conn) {
        /* Upgrade connection to high priority */
        if (connSetPriority(c->conn, true) == C_ERR) {
            serverLog(LL_WARNING, "Failed to upgrade priority for slot migration connection %d", c->conn->fd);
        }
    }

    /* We treat slot imports like primaries. Primaries are expected to have a
     * dedicated query buffer and allocated replication data.
     *
     * We also backfill this job's establish command (which would have been
     * lost, as we did not have a dedicated query buffer before this point). */
    initClientReplicationData(job->client);
    if (!job->client->querybuf) {
        job->client->querybuf = generateSyncSlotsEstablishCommand(job);
        job->client->qb_pos = sdslen(job->client->querybuf);
        /* The backfilled ESTABLISH command is already applied, so qb_applied
         * must match qb_pos for commandProcessed() to advance reploff. */
        job->client->qb_applied = job->client->qb_pos;
    }
    job->client->repl_data->read_reploff = sdslen(job->client->querybuf);
    job->client->repl_data->repl_applied_dbid = job->client->db->id;

    return job;
}

/* This function implements the final part of manual slot failovers,
 * where the target takes over all the slot migration job's hash slots, and
 * propagates the new configuration. */
void performSlotImportJobFailover(slotMigrationJob *job) {
    serverAssert(job->type == SLOT_MIGRATION_IMPORT);
    /* 1) Force bump the epoch to facilitate propagation. */
    clusterBumpConfigEpochWithoutConsensus();

    /* 2) Claim all the slots in the slot migration job to myself. */
    listNode *ln;
    listIter li;
    listRewind(job->slot_ranges, &li);
    while ((ln = listNext(&li)) != NULL) {
        slotRange *range = ln->value;
        for (int i = range->start_slot; i <= range->end_slot; i++) {
            clusterDelSlot(i);
            clusterAddSlot(server.cluster->myself, i);
        }
    }

    /* 3) Update state and save config. */
    clearCachedClusterSlotsResponse();
    clusterUpdateState();
    clusterDoBeforeSleep(CLUSTER_TODO_SAVE_CONFIG | CLUSTER_TODO_FSYNC_CONFIG);

    /* 4) Pong all the other nodes so that they can update the state accordingly
     *    and detect that we have taken over the slots. */
    clusterDoBeforeSleep(CLUSTER_TODO_BROADCAST_ALL);
}

/* Durable handover Target Takeover:
 *   1. Bump configEpoch, claim slots, and sync nodes.conf (skipped if already owned)
 *   2. Fsync FINISH success
 *   3. Unhide keys, mark job SUCCESS, and broadcast PONG */
static void performDurableSlotImportTakeover(slotMigrationJob *job) {
    serverAssert(job->type == SLOT_MIGRATION_IMPORT && job->durable_handover);
    clusterNode *myself = server.cluster->myself;

    /* 1) Claim all moving slots onto myself and sync nodes.conf (unless already owned). */
    if (!job->nodes_conf_synced) {
        if (getClusterNodeBySlotRanges(job->slot_ranges, NULL) != myself) {
            clusterBumpConfigEpochWithoutConsensus();

            listNode *ln;
            listIter li;
            listRewind(job->slot_ranges, &li);
            while ((ln = listNext(&li)) != NULL) {
                slotRange *range = ln->value;
                for (int s = range->start_slot; s <= range->end_slot; s++) {
                    clusterDelSlot(s);
                    clusterAddSlot(myself, s);
                    bitmapClearBit(server.cluster->owner_not_claiming_slot, s);
                }
            }

            clearCachedClusterSlotsResponse();
            clusterUpdateState();
            bioDrainWorker(BIO_CLUSTER_SAVE);
            clusterSaveConfigOrDie(true);
        }
        job->nodes_conf_synced = true;
        if (job->state != SLOT_IMPORT_COMMITTING) {
            updateSlotMigrationJobState(job, SLOT_IMPORT_COMMITTING);
        }
        if (slotMigrationCheckFault("AFTER_NODES_CONF_BEFORE_FINISH")) return;
    }

    /* 2) Persist and fsync FINISH success before unhiding keys and serving. */
    if (!job->finish_propagated) {
        if (server.execution_nesting > 0 || isPausedActions(PAUSE_ACTION_REPLICA)) {
            clusterDoBeforeSleep(CLUSTER_TODO_HANDLE_SLOT_MIGRATION);
            return;
        }
        propagateSyncSlotsFinishWithState(job, SLOT_MIGRATION_JOB_SUCCESS);
        job->finish_propagated = true;
    }

    /* 3) Unhide keys and mark job SUCCESS. */
    setSlotImportingStateInAllDbs(job->slot_ranges, 0);
    finishDurableSlotMigrationJob(job, SLOT_MIGRATION_JOB_SUCCESS, NULL, false);

    /* Fault-injection hook for simulating a crash after FINISH success is fsynced
     * and before PONG leaves the cluster bus. */
    if (slotMigrationCheckFault("AFTER_FINISH_FSYNC_BEFORE_PONG")) return;

    /* 4) Broadcast PONG to the cluster. */
    clusterDoBeforeSleep(CLUSTER_TODO_BROADCAST_ALL);
}

bool clusterIsAnySlotImporting(void) {
    if (!server.cluster_enabled || !server.cluster) return false;
    refreshSlotMigrationIndex();
    return slot_migration_index.num_imports > 0;
}

void clusterMarkImportingSlotsInDb(serverDb *db) {
    listNode *ln;
    listIter li;
    listRewind(server.cluster->slot_migration_jobs, &li);
    while ((ln = listNext(&li)) != NULL) {
        slotMigrationJob *job = ln->value;
        if (job->type != SLOT_MIGRATION_IMPORT) continue;
        if (isSlotMigrationJobFinished(job)) continue;
        setSlotImportingStateInDb(db, job->slot_ranges, 1);
    }
}

/* Called within topology updates to update any slot imports immediately
 * when the ownership changes. */
void clusterUpdateSlotImportsOnOwnershipChange(void) {
    clusterNode *myself = server.cluster->myself;
    listNode *ln;
    listIter li;
    listRewind(server.cluster->slot_migration_jobs, &li);
    while ((ln = listNext(&li))) {
        slotMigrationJob *job = (slotMigrationJob *)ln->value;
        if (job->type != SLOT_MIGRATION_IMPORT) continue;
        if (!isSlotMigrationJobInProgress(job)) continue;
        if (!nodeIsPrimary(myself)) {
            if (job->durable_handover && isDurableHandoverOpenState(job)) {
                if (job->state == SLOT_IMPORT_ABORTING && job->finish_propagated) {
                    setSlotImportingStateInAllDbs(job->slot_ranges, 0);
                    finishDurableSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED,
                                                  "Target primary demoted after writing abort FINISH failed", false);
                    continue;
                }
                if (job->state == SLOT_IMPORT_COMMITTING && job->finish_propagated) {
                    setSlotImportingStateInAllDbs(job->slot_ranges, 0);
                    finishDurableSlotMigrationJob(job, SLOT_MIGRATION_JOB_SUCCESS, NULL, false);
                    continue;
                }
                if (job->state != SLOT_IMPORT_PREPARED_ON_PRIMARY) {
                    updateSlotMigrationJobState(job, SLOT_IMPORT_PREPARED_ON_PRIMARY);
                }
                job->is_tracking_only = true;
                if (job->client) job->client->slot_migration_job = NULL;
                resetSlotMigrationJob(job);
                continue;
            }
            if (job->state != SLOT_IMPORT_OCCURRING_ON_PRIMARY) {
                updateSlotMigrationJobState(job, SLOT_IMPORT_OCCURRING_ON_PRIMARY);
                job->is_tracking_only = true;
                if (job->client) job->client->slot_migration_job = NULL;
                resetSlotMigrationJob(job);
            }
            continue;
        }

        /* Primary side: durable Target PREPARE states do NOT auto-fail on source
         * failover or hidden slots — they confirm via RESOLVE or finish committing. */
        if (job->durable_handover && isDurableHandoverOpenState(job)) {
            if (job->state == SLOT_IMPORT_COMMITTING) continue;
            clusterNode *n = getClusterNodeBySlotRanges(job->slot_ranges, NULL);
            if (n == myself) {
                /* Already owned by myself! Complete FINISH success & unhide via COMMITTING. */
                job->is_tracking_only = false;
                job->nodes_conf_synced = true;
                job->finish_propagated = false;
                updateSlotMigrationJobState(job, SLOT_IMPORT_COMMITTING);
                clusterDoBeforeSleep(CLUSTER_TODO_HANDLE_SLOT_MIGRATION);
                continue;
            }
            /* If a 3rd shard (neither source_shard_id nor target_shard_id) took all slots, clean up. */
            if (n != NULL && !areInSameShard(n, myself) &&
                memcmp(n->shard_id, job->source_shard_id, CLUSTER_NAMELEN) != 0 &&
                job->state != SLOT_IMPORT_ABORTING) {
                enterTargetImportAborting(job, "Slots claimed by a third shard");
            }
            continue;
        }

        if (strlen(job->source_node_name) == 0) continue;
        clusterNode *n = getClusterNodeBySlotRanges(job->slot_ranges, NULL);
        if (n && !memcmp(n->name, job->source_node_name, CLUSTER_NAMELEN)) continue;
        if (n == myself) {
            finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED,
                                   "Slots were unexpectedly assigned to myself "
                                   "during import");
        } else {
            finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED,
                                   "Slots are no longer owned by source node");
        }
    }
}

/* Callback triggered whenever flush happens and there is an active slot
 * migration. We handle this by failing the ongoing migration. */
void clusterHandleFlushDuringSlotMigration(void) {
    listNode *ln;
    listIter li;
    listRewind(server.cluster->slot_migration_jobs, &li);
    while ((ln = listNext(&li))) {
        slotMigrationJob *job = (slotMigrationJob *)ln->value;
        if (!isSlotMigrationJobInProgress(job)) continue;
        /* Live user FLUSHALL/FLUSHDB is rejected while a durable handover is open;
         * only internal emptyData() (e.g. replica full sync / DEBUG LOADAOF) can
         * reach here while durable handover is open. */
        if (isDurableHandoverOpenState(job)) {
            if (job->type == SLOT_MIGRATION_IMPORT) {
                setSlotImportingStateInAllDbs(job->slot_ranges, 0);
            }
            finishDurableSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED, "Data was flushed", false);
            continue;
        }
        finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED, "Data was flushed");
    }
}

static void propagateDurableCommand(robj **argv, int argc, bool allow_during_pause) {
    if (allow_during_pause) server.server_del_keys_in_slot = 1;
    enterExecutionUnit(1, 0);
    alsoPropagate(-1, argv, argc, PROPAGATE_REPL | PROPAGATE_AOF, -1);
    exitExecutionUnit();
    postExecutionUnitOperations();
    if (allow_during_pause) server.server_del_keys_in_slot = 0;
}

static void propagateAndFsyncDurableCommand(robj **argv, int argc, bool allow_during_pause) {
    serverAssert(server.execution_nesting == 0);
    propagateDurableCommand(argv, argc, allow_during_pause);
    if (server.aof_state != AOF_OFF) flushAppendOnlyFile(1);
}

static void propagateSyncSlotsPrepare(slotMigrationJob *job) {
    /* CLUSTER SYNCSLOTS PREPARE ROLE <TARGET|SOURCE> NAME <job>
     *   SOURCE <S> SOURCESHARD <SS> TARGET <T> TARGETSHARD <TS>
     *   SLOTSRANGE <s1 e1 ...> */
    bool is_source = (job->type == SLOT_MIGRATION_EXPORT);
    int num_ranges = listLength(job->slot_ranges);
    int argc = 16 + num_ranges * 2;
    robj **argv = zmalloc(sizeof(robj *) * argc);
    int idx = 0;

    argv[idx++] = shared.cluster;
    argv[idx++] = shared.syncslots;
    argv[idx++] = shared.prepare;
    argv[idx++] = shared.role;
    argv[idx++] = is_source ? shared.source : shared.target;
    argv[idx++] = shared.name;
    robj *name_obj = createStringObject(job->name, CLUSTER_NAMELEN);
    argv[idx++] = name_obj;
    argv[idx++] = shared.source;
    robj *source_obj = createStringObject(job->source_node_name, CLUSTER_NAMELEN);
    argv[idx++] = source_obj;
    argv[idx++] = shared.sourceshard;
    robj *sshard_obj = createStringObject(job->source_shard_id, CLUSTER_NAMELEN);
    argv[idx++] = sshard_obj;
    argv[idx++] = shared.target;
    robj *target_obj = createStringObject(job->target_node_name, CLUSTER_NAMELEN);
    argv[idx++] = target_obj;
    argv[idx++] = shared.targetshard;
    robj *tshard_obj = createStringObject(job->target_shard_id, CLUSTER_NAMELEN);
    argv[idx++] = tshard_obj;
    argv[idx++] = shared.slotsrange;

    int first_slot_idx = idx;
    listIter li;
    listNode *ln;
    listRewind(job->slot_ranges, &li);
    while ((ln = listNext(&li)) != NULL) {
        slotRange *r = ln->value;
        argv[idx++] = createStringObjectFromLongLong(r->start_slot);
        argv[idx++] = createStringObjectFromLongLong(r->end_slot);
    }

    propagateAndFsyncDurableCommand(argv, argc, false);
    recordDurableHandoverReplOffset(NULL);

    decrRefCount(name_obj);
    decrRefCount(source_obj);
    decrRefCount(sshard_obj);
    decrRefCount(target_obj);
    decrRefCount(tshard_obj);
    for (int j = first_slot_idx; j < argc; j++) decrRefCount(argv[j]);
    zfree(argv);
}

static void propagateSyncSlotsFinishWithState(slotMigrationJob *job, slotMigrationJobState final_state) {
    /* CLUSTER SYNCSLOTS FINISH STATE <state> NAME <name> [MESSAGE <message>] */
    robj *name_obj = NULL, *message_obj = NULL;
    int argc = job->status_msg ? 9 : 7;
    robj *argv[argc];
    argv[0] = shared.cluster;
    argv[1] = shared.syncslots;
    argv[2] = shared.finish;
    argv[3] = shared.state;
    if (final_state == SLOT_MIGRATION_JOB_SUCCESS) {
        argv[4] = shared.success;
    } else {
        argv[4] = shared.failed;
    }
    argv[5] = shared.name;
    name_obj = createStringObject(job->name, CLUSTER_NAMELEN);
    argv[6] = name_obj;
    if (job->status_msg) {
        argv[7] = shared.message;
        message_obj = createStringObject(job->status_msg, sdslen(job->status_msg));
        argv[8] = message_obj;
    }

    if (job->durable_handover) {
        propagateAndFsyncDurableCommand(argv, argc, false);
        recordDurableHandoverReplOffset(NULL);
    } else {
        propagateDurableCommand(argv, argc, true);
    }

    if (name_obj) decrRefCount(name_obj);
    if (message_obj) decrRefCount(message_obj);
}

void propagateSyncSlotsFinish(slotMigrationJob *job) {
    propagateSyncSlotsFinishWithState(job, job->state);
}

void cleanupSlotImportsWithReason(char *reason) {
    if (!server.cluster_enabled || !server.cluster) return;
    listIter li;
    listNode *ln = NULL;
    listRewind(server.cluster->slot_migration_jobs, &li);
    while ((ln = listNext(&li)) != NULL) {
        slotMigrationJob *job = (slotMigrationJob *)ln->value;
        if (job->type != SLOT_MIGRATION_IMPORT) continue;
        if (!isSlotMigrationJobInProgress(job)) continue;
        if (job->durable_handover && isDurableHandoverOpenState(job)) continue;
        finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED, reason);
    }
}

/* Cleanup non-durable slot imports on becoming primary. Durable PREPARE /
 * ABORTING tracking jobs are preserved for clusterCleanSlotImportsAfterLoad(),
 * which runs right after myself claims old_primary->slots in
 * clusterFailoverReplaceYourPrimary(). */
void clusterCleanSlotImportsOnPromotion(void) {
    cleanupSlotImportsWithReason("A failover occurred during slot import");
}

/* Remove all slot migrations in anticipation for a full RDB/AOF load. */
void clusterCleanSlotImportsBeforeLoad(void) {
    if (!server.cluster_enabled || !server.cluster || !server.cluster->slot_migration_jobs) return;
    listIter li;
    listNode *ln;
    listRewind(server.cluster->slot_migration_jobs, &li);
    while ((ln = listNext(&li)) != NULL) {
        slotMigrationJob *job = ln->value;
        if (!isSlotMigrationJobFinished(job)) {
            if (job->type == SLOT_MIGRATION_IMPORT) {
                setSlotImportingStateInAllDbs(job->slot_ranges, 0);
            }
            updateSlotMigrationJobState(job, SLOT_MIGRATION_JOB_FAILED);
            resetSlotMigrationJob(job);
        }
    }
    serverLog(LL_NOTICE, "Cleaning slot migration log in anticipation of a load operation.");
    clusterCleanupSlotMigrationLog(0);
}

/* Reconcile loaded / promoted slot migrations against nodes.conf (myself->slots). */
void clusterCleanSlotImportsAfterLoad(void) {
    /* Only primaries reconcile after load or promotion. Replicas keep tracking
     * jobs open for PSYNC and future failover. */
    clusterNode *myself = server.cluster->myself;
    if (!clusterNodeIsPrimary(myself)) return;

    listIter li;
    listNode *ln;
    listRewind(server.cluster->slot_migration_jobs, &li);
    while ((ln = listNext(&li)) != NULL) {
        slotMigrationJob *job = ln->value;
        if (!isSlotMigrationJobInProgress(job)) continue;

        if (!job->durable_handover || job->state == SLOT_IMPORT_OCCURRING_ON_PRIMARY) {
            if (job->type == SLOT_MIGRATION_IMPORT) {
                finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED, "Process restarted");
            }
            continue;
        }

        if (job->type == SLOT_MIGRATION_EXPORT) {
            /* The export is done only if another shard owns all moving slots
             * in our view, the same test the live path uses. Otherwise take
             * every moving slot that is unassigned or bound to a node of our
             * shard, so the export stays PREPARED and T decides the outcome.
             *
             * A moving slot can be unassigned here because S stops announcing
             * it after Source PREPARE: a node that joined the shard later, or
             * that lost its record of the owner, never learned it. Treating
             * such a slot as moved would delete its keys and answer T's
             * RESOLVE with UNKNOWN, making T drop its copy as well. */
            bool moved = durableExportSlotsMovedToOtherShard(job);
            if (!moved) {
                int taken = 0;
                listIter ri;
                listNode *rn;
                listRewind(job->slot_ranges, &ri);
                while ((rn = listNext(&ri)) != NULL) {
                    slotRange *r = rn->value;
                    for (int s = r->start_slot; s <= r->end_slot; s++) {
                        clusterNode *owner = server.cluster->slots[s];
                        if (owner == myself) continue;
                        if (owner != NULL && !areInSameShard(owner, myself)) continue;
                        if (owner != NULL) clusterDelSlot(s);
                        clusterAddSlot(myself, s);
                        taken++;
                    }
                }
                if (taken) {
                    serverLog(LL_NOTICE,
                              "Durable slot migration %s: took %d moving slot(s) that no other shard owns, "
                              "keeping Source PREPARE open.",
                              job->description, taken);
                    clusterDoBeforeSleep(CLUSTER_TODO_SAVE_CONFIG | CLUSTER_TODO_FSYNC_CONFIG |
                                         CLUSTER_TODO_UPDATE_STATE);
                }
            }

            job->is_tracking_only = false;
            job->postpone_deadline = 0;
            job->prepared_since = server.unixtime;
            memcpy(job->source_node_name, myself->name, CLUSTER_NAMELEN);
            if (moved) {
                /* Open Source PREPARE, slots already moved -> finish cleanup. */
                enterSourceCommitting(job, true);
                if (server.execution_nesting == 0) proceedWithSlotMigration(job);
            } else {
                /* Open Source PREPARE, owns slots -> PREPARED (fence & omit slots, poll T). */
                updateSlotMigrationJobState(job, SLOT_EXPORT_PREPARED);
                clusterDoBeforeSleep(CLUSTER_TODO_HANDLE_SLOT_MIGRATION | CLUSTER_TODO_BROADCAST_ALL);
            }
            continue;
        }

        if (job->type == SLOT_MIGRATION_IMPORT && job->state == SLOT_IMPORT_PREPARED_ON_PRIMARY) {
            bool all_mine = (getClusterNodeBySlotRanges(job->slot_ranges, NULL) == myself);
            job->is_tracking_only = false;
            job->prepared_since = server.unixtime;
            memcpy(job->target_node_name, myself->name, CLUSTER_NAMELEN);
            if (all_mine) {
                /* Open Target PREPARE, already owns all moving slots -> fsync FINISH success & unhide. */
                job->nodes_conf_synced = true;
                job->finish_propagated = false;
                updateSlotMigrationJobState(job, SLOT_IMPORT_COMMITTING);
                performDurableSlotImportTakeover(job);
            } else {
                /* Open Target PREPARE, does not own slots -> keep hidden keys and probe S via RESOLVE. */
                updateSlotMigrationJobState(job, SLOT_IMPORT_RECOVERING_PREPARED);
                clusterDoBeforeSleep(CLUSTER_TODO_HANDLE_SLOT_MIGRATION);
            }
        }
    }
}

/* ---------------------------------- SOURCE -----------------------------------
 *
 * During a slot import, the source node tracks ongoing export operations as
 * slotMigrationJobs. A slotMigrationJob is initially created when the operator
 * issues CLUSTER MIGRATESLOTS. After this, we ensure that all data in the
 * requested slots are sent to the target node.
 *
 * If at any time we detect an error, the connection will be closed, causing the
 * slot migration to fail.
 *
 * State Machine:
 *
 *                ┌──────────────────────┐
 *                │SLOT_EXPORT_CONNECTING├─────────┐
 *                └───────────┬──────────┘         │
 *                   Connected│                    │
 *                ┌───────────▼─────────┐          │
 *                │SLOT_EXPORT_SEND_AUTH┼──────────┤
 *                └───────────┬─────────┘          │
 *        AUTH command written│                    │
 *              ┌─────────────▼────────────────┐   │
 *              │SLOT_EXPORT_READ_AUTH_RESPONSE┼───┤
 *              └─────────────┬────────────────┘   │
 *               Authenticated│                    │
 *              ┌─────────────▼────────────┐       │
 *              │SLOT_EXPORT_SEND_ESTABLISH┼───────┤
 *              └─────────────┬────────────┘       │
 *   ESTABLISH command written│                    │
 *         ┌──────────────────▼────────────────┐   │
 *         │SLOT_EXPORT_READ_ESTABLISH_RESPONSE┼───┤
 *         └──────────────────┬────────────────┘   │
 *    Full response read (+OK)│                    │
 *           ┌────────────────▼──────────────┐     │ Error Conditions:
 *           │SLOT_EXPORT_WAITING_TO_SNAPSHOT┼─────┤  1. User sends CANCELSLOTMIGRATIONS
 *           └────────────────┬──────────────┘     │  2. Slot ownership change
 *      No other child process│                    │  3. Demotion to replica
 *               ┌────────────▼───────────┐        │  4. FLUSHDB
 *               │SLOT_EXPORT_SNAPSHOTTING┼────────┤  5. Connection Lost
 *               └────────────┬───────────┘        │  6. AUTH failed
 *               Snapshot done│                    │  7. ERR from ESTABLISH command
 *                ┌───────────▼─────────┐          │  8. Unpaused before failover completed
 *                │SLOT_EXPORT_STREAMING┼──────────┤  9. Snapshot failed (e.g. Child OOM)
 *                └───────────┬─────────┘          │  10. No ack from target (timeout)
 *               REQUEST-PAUSE│                    │  11. Client output buffer overrun
 *             ┌──────────────▼─────────────┐      │
 *             │SLOT_EXPORT_WAITING_TO_PAUSE┼──────┤
 *             └──────────────┬─────────────┘      │
 *              Buffer drained│                    │
 *             ┌──────────────▼────────────┐       │
 *             │SLOT_EXPORT_FAILOVER_PAUSED┼───────┤
 *             └──────────────┬────────────┘       │
 *    Failover request granted│                    │
 *            ┌───────────────▼────────────┐       │
 *            │SLOT_EXPORT_FAILOVER_GRANTED┼───────┤
 *            └───────────────┬────────────┘       │
 *       New topology received│                    │
 *             ┌──────────────▼───────────┐        │
 *             │SLOT_MIGRATION_JOB_SUCCESS│        │
 *             └──────────────────────────┘        │
 *                                                 │
 *             ┌─────────────────────────┐         │
 *             │SLOT_MIGRATION_JOB_FAILED│◄────────┤
 *             └─────────────────────────┘         │
 *                                                 │
 *            ┌────────────────────────────┐       │
 *            │SLOT_MIGRATION_JOB_CANCELLED│◄──────┘
 *            └────────────────────────────┘
 *
 */

/* Returns 1 if the given slot is being exported, 0 otherwise. */
bool clusterIsSlotExporting(int slot) {
    if (slot < 0 || slot >= CLUSTER_SLOTS) return false;
    refreshSlotMigrationIndex();
    return slot_migration_index.slot_exporting[slot];
}

/* Returns true if the given slot is being exported to the given node (or to
 * target_shard_id for a prepared durable export) and failover has been granted. */
bool clusterSlotFailoverGranted(int slot, clusterNode *sender) {
    listNode *ln;
    listIter li;
    listRewind(server.cluster->slot_migration_jobs, &li);
    while ((ln = listNext(&li)) != NULL) {
        slotMigrationJob *job = ln->value;
        if (job->type != SLOT_MIGRATION_EXPORT) continue;
        if (!isSlotMigrationJobInProgress(job)) continue;
        if (!bitmapTestBit(job->slots_bitmap, slot)) continue;
        if (job->durable_handover) {
            return job->state == SLOT_EXPORT_PREPARED &&
                   job->target_shard_id[0] != '\0' &&
                   memcmp(sender->shard_id, job->target_shard_id, CLUSTER_NAMELEN) == 0;
        }
        return job->state == SLOT_EXPORT_FAILOVER_GRANTED &&
               !memcmp(sender->name, job->target_node_name, CLUSTER_NAMELEN);
    }
    return false;
}

/* Sent by an operator to the current owner of one or more slot ranges. The
 * source will attempt to migrate the slot ranges to the specified target
 * node. */
void clusterCommandMigrateSlots(client *c) {
    /* Redact credentials before validation so errors cannot expose them
     * in the command log. */
    for (int i = 2; i < c->argc; i++) {
        if (!strcasecmp(objectGetVal(c->argv[i]), "auth")) {
            if (i + 1 < c->argc) redactClientCommandArgument(c, i + 1);
            if (i + 2 < c->argc) redactClientCommandArgument(c, i + 2);
            i += 2;
        }
    }

    if (validateSlotMigrationCanStartOrReply(c) == C_ERR) return;

    bool durable_enabled = server.cluster_slot_migration_durable_handover;
    if (durable_enabled) {
        sds err = NULL;
        if (!validateDurableHandoverPreconditions(&err)) {
            addReplyError(c, err);
            sdsfree(err);
            return;
        }
    }

    int curr_index = 2;
    list *new_slot_migrations = listCreate();
    listSetFreeMethod(new_slot_migrations, freeSlotMigrationJob);
    list *slot_ranges = NULL;
    sds auth_user = NULL;
    sds auth_pass = NULL;

    while (curr_index < c->argc) {
        if (strcasecmp(objectGetVal(c->argv[curr_index]), "slotsrange")) {
            addReplyErrorObject(c, shared.syntaxerr);
            goto cleanup;
        }
        curr_index++;

        clusterNode *source_node = NULL;
        slot_ranges = parseSlotRangesOrReply(c, curr_index, &curr_index,
                                             &source_node);
        if (slot_ranges == NULL) {
            goto cleanup;
        }
        if (source_node != server.cluster->myself) {
            addReplyError(c, "Slots are not served by this node.");
            goto cleanup;
        }

        listIter li;
        listNode *ln;
        listRewind(slot_ranges, &li);
        while ((ln = listNext(&li))) {
            slotRange *range = (slotRange *)ln->value;
            for (int j = range->start_slot; j <= range->end_slot; j++) {
                if (clusterIsSlotExporting(j) || clusterSlotMigrationOverlapsSlot(j)) {
                    addReplyErrorFormat(c,
                                        "I am already migrating slot %d.", j);
                    goto cleanup;
                }
            }
        }

        listRewind(new_slot_migrations, &li);
        while ((ln = listNext(&li))) {
            slotMigrationJob *job = (slotMigrationJob *)ln->value;
            if (doSlotRangeListsOverlap(job->slot_ranges, slot_ranges)) {
                addReplyError(c, "Slot ranges in migrations overlap");
                goto cleanup;
            }
        }

        if (curr_index + 1 >= c->argc ||
            strcasecmp(objectGetVal(c->argv[curr_index]), "node")) {
            addReplyErrorObject(c, shared.syntaxerr);
            goto cleanup;
        }
        curr_index++;
        if (sdslen(objectGetVal(c->argv[curr_index])) != CLUSTER_NAMELEN) {
            addReplyErrorFormat(c, "Invalid node name: %s",
                                (sds)objectGetVal(c->argv[curr_index]));
            goto cleanup;
        }
        clusterNode *target_node = clusterLookupNode(objectGetVal(c->argv[curr_index]),
                                                     CLUSTER_NAMELEN);
        if (!target_node) {
            addReplyErrorFormat(c, "Unknown node name: %s",
                                (sds)objectGetVal(c->argv[curr_index]));
            goto cleanup;
        }
        if (target_node == server.cluster->myself) {
            addReplyError(c, "Target node can not be this node.");
            goto cleanup;
        }
        if (durable_enabled) {
            if (!nodeIsPrimary(target_node)) {
                addReplyError(c, "Target node must be a primary for durable handover.");
                goto cleanup;
            }
            if (areInSameShard(target_node, server.cluster->myself)) {
                addReplyError(c, "Target node cannot be in the same shard.");
                goto cleanup;
            }
            if (target_node->data_received > 0 && !nodeSupportsDurableHandover(target_node)) {
                addReplyError(c, "Target node does not support durable slot migration handover.");
                goto cleanup;
            }
        }
        curr_index++;

        if (curr_index < c->argc) {
            sds token = objectGetVal(c->argv[curr_index]);
            if (!strcasecmp(token, "auth")) {
                if (curr_index + 2 >= c->argc) {
                    addReplyErrorObject(c, shared.syntaxerr);
                    goto cleanup;
                }
                auth_user = sdsdup(objectGetVal(c->argv[curr_index + 1]));
                auth_pass = sdsdup(objectGetVal(c->argv[curr_index + 2]));
                curr_index += 3;
            }
        }

        slotMigrationJob *job = createSlotExportJob(target_node, slot_ranges, auth_user, auth_pass);
        listAddNodeHead(new_slot_migrations, job);
        slot_ranges = NULL;
        auth_user = NULL;
        auth_pass = NULL;
    }

    /* If we reach here, we have successfully parsed all arguments */
    listIter li;
    listRewind(new_slot_migrations, &li);
    listNode *ln;
    sds client_info = catClientInfoShortString(sdsempty(), c,
                                               server.hide_user_data_from_log);
    while ((ln = listNext(&li))) {
        slotMigrationJob *job = ln->value;
        slotMigrationJobListAdd(job, true);
        serverLog(LL_NOTICE,
                  "Slot migration initiated through CLUSTER MIGRATESLOTS "
                  "command: %s (user request from '%s')",
                  job->description, client_info);
        job->started_event_fired = true;
        fireModuleSlotMigrationEvent(job, VALKEYMODULE_SUBEVENT_ATOMIC_SLOT_MIGRATION_EXPORT_STARTED);
        proceedWithSlotMigration(job);
    }
    listSetFreeMethod(new_slot_migrations, NULL);
    listRelease(new_slot_migrations);
    sdsfree(client_info);
    addReply(c, shared.ok);
    return;

cleanup:
    if (slot_ranges) listRelease(slot_ranges);
    listRelease(new_slot_migrations);
    sdsfree(auth_user);
    if (auth_pass) {
        memset(auth_pass, 0, sdslen(auth_pass));
        sdsfree(auth_pass);
    }
}

static slotMigrationJob *clusterLookupMigrationJobById(const char *name) {
    listNode *ln;
    listIter li;
    if (!server.cluster || !server.cluster->slot_migration_jobs) return NULL;
    listRewind(server.cluster->slot_migration_jobs, &li);
    while ((ln = listNext(&li)) != NULL) {
        slotMigrationJob *job = ln->value;
        if (!memcmp(name, job->name, CLUSTER_NAMELEN)) return job;
    }
    return NULL;
}

/* Cancels ongoing non-handover migrations. Open durable handovers are left
 * untouched. */
void clusterCommandCancelSlotMigrations(client *c) {
    listNode *ln;
    listIter li;

    if (!clusterIsAnySlotExporting() && !clusterHasOpenDurableHandover()) {
        addReplyError(c, "No migrations ongoing");
        return;
    }

    int cancelled = 0;
    int skipped_durable = 0;
    listRewind(server.cluster->slot_migration_jobs, &li);
    while ((ln = listNext(&li)) != NULL) {
        slotMigrationJob *job = ln->value;
        if (!isSlotMigrationJobInProgress(job)) continue;
        if (isDurableHandoverOpenState(job)) {
            skipped_durable++;
            continue;
        }
        if (job->type == SLOT_MIGRATION_IMPORT) continue;
        finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_CANCELLED, NULL);
        cancelled++;
    }

    if (skipped_durable > 0) {
        addReplyErrorFormat(c,
                            "Cannot cancel %d open durable handover migration(s) with CANCELSLOTMIGRATIONS "
                            "(cancelled %d non-handover export(s))",
                            skipped_durable, cancelled);
        return;
    }
    if (cancelled == 0) {
        addReplyError(c, "No migrations ongoing");
        return;
    }

    sds client_info = catClientInfoShortString(sdsempty(), c,
                                               server.hide_user_data_from_log);
    serverLog(LL_NOTICE,
              "Canceled all in progress slot migrations (user request from "
              "'%s')",
              client_info);
    sdsfree(client_info);
    addReply(c, shared.ok);
    return;
}

/* Handler for connect callbacks during slot migration job connection. */
void slotExportConnectHandler(connection *conn) {
    slotMigrationJob *job = (slotMigrationJob *)connGetPrivateData(conn);
    proceedWithSlotMigration(job);
}

/* Connect the given job to the target node. The created connection will have
 * the job as private data. */
int connectSlotExportJob(slotMigrationJob *job) {
    clusterNode *n = clusterLookupNode(job->target_node_name, CLUSTER_NAMELEN);
    if (n == NULL) {
        serverLog(LL_WARNING,
                  "Slot migration %s: target node %.40s not found in cluster, "
                  "aborting connection attempt.",
                  job->description, job->target_node_name);
        return C_ERR;
    }
    int port = getNodeDefaultReplicationPort(n);
    serverLog(LL_NOTICE, "Connecting slot migration %s (ip: %s, port %d)",
              job->description,
              n->ip,
              port);

    job->conn = connCreate(connTypeOfReplication());
    /* Set connection to high priority */
    connSetPriority(job->conn, true);
    if (connConnect(job->conn, n->ip, port, server.bind_source_addr,
                    0, slotExportConnectHandler) == C_ERR) {
        return C_ERR;
    }

    /* Store the slot migration job in connection private data, until we have a
     * client to store it in. */
    connSetPrivateData(job->conn, job);
    return C_OK;
}

/* Proceed with a previously started connection. If no problems have occurred,
 * C_OK is returned and completed is set. C_ERR will be returned if an issue was
 * encountered. */
int proceedWithSlotExportJobConnecting(slotMigrationJob *job, bool *completed) {
    serverAssert(job->type == SLOT_MIGRATION_EXPORT && job->conn);
    *completed = false;

    switch (connGetState(job->conn)) {
    case CONN_STATE_CONNECTED:
        *completed = true;
        return C_OK;
    case CONN_STATE_CONNECTING: return C_OK;
    default:
        return C_ERR;
    }
}

/* Read a response to the AUTH command, moving to the next stage of the migration
 * if the response is a success. If there is an error, fail the migration with the
 * error message. */
void slotMigrationJobReadAuthResponse(connection *conn) {
    slotMigrationJob *job = (slotMigrationJob *)connGetPrivateData(conn);

    sds err = receiveSynchronousResponse(job->conn);
    if (err == NULL) {
        finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED, "Target node did not respond to AUTH command");
        return;
    }
    if (err[0] == '-') {
        sds status_msg = sdscatfmt(sdsempty(), "Failed to AUTH to target node: %s", err);
        finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED, status_msg);
        sdsfree(err);
        sdsfree(status_msg);
        return;
    }

    sdsfree(err);
    serverLog(LL_NOTICE, "Successfully authenticated slot migration %s", job->description);
    updateSlotMigrationJobState(job, SLOT_EXPORT_SEND_ESTABLISH);
    proceedWithSlotMigration(job);
}

/* Perform the authentication steps needed to authenticate a slot migration
 * job's connection. */
void slotMigrationJobSendAuth(slotMigrationJob *job) {
    serverAssert(job->type == SLOT_MIGRATION_EXPORT);
    serverAssert((job->auth_user == NULL) == (job->auth_password == NULL));
    const char *user = NULL;
    size_t user_len = 0;
    sds pass;
    if (job->auth_user) {
        user = job->auth_user;
        user_len = sdslen(job->auth_user);
        pass = job->auth_password;
    } else {
        user = server.primary_user;
        user_len = user ? strlen(server.primary_user) : 0;
        pass = server.primary_auth;
    }
    serverAssert(pass);

    sds err = replicationSendAuth(job->conn, user, user_len, pass, sdslen(pass));
    /* AUTH is never retried, so the job no longer needs its credentials. */
    freeSlotMigrationJobAuth(job);
    if (err) {
        sds status_msg = sdscatfmt(sdsempty(), "Failed to send AUTH command to target node: %s", err);
        finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED, status_msg);
        sdsfree(err);
        sdsfree(status_msg);
        return;
    }

    connSetReadHandler(job->conn, slotMigrationJobReadAuthResponse);
    updateSlotMigrationJobState(job, SLOT_EXPORT_READ_AUTH_RESPONSE);
}

/* Initialize the client for the slot migration job, which should already be
 * connected, authenticated, and established. */
void initSlotExportJobClient(slotMigrationJob *job) {
    serverAssert(job->type == SLOT_MIGRATION_EXPORT);
    job->client = createClient(job->conn);
    job->conn = NULL;
    clientSetUser(job->client, NULL, 1);
    job->client->slot_migration_job = job;
    initClientReplicationData(job->client);
}

/* Generate and store the SYNCSLOTS ESTABLISH command to send to the target for
 * the job. */
sds generateSyncSlotsEstablishCommand(slotMigrationJob *job) {
    serverAssert(strlen(job->source_node_name) > 0);
    long extra_args = job->durable_handover ? 3 : 0;
    sds result = sdscatprintf(sdsempty(),
                              "*%ld\r\n$7\r\nCLUSTER\r\n$9\r\nSYNCSLOTS\r\n"
                              "$9\r\nESTABLISH\r\n$6\r\nSOURCE\r\n$40\r\n"
                              "%.40s\r\n$4\r\nNAME\r\n$40\r\n%.40s\r\n"
                              "$10\r\nSLOTSRANGE\r\n",
                              8 + extra_args + (long)listLength(job->slot_ranges) * 2,
                              job->source_node_name,
                              job->name);
    listIter li;
    listNode *ln;
    listRewind(job->slot_ranges, &li);
    while ((ln = listNext(&li))) {
        slotRange *range = (slotRange *)ln->value;
        result = sdscatfmt(result, "$%i\r\n%i\r\n$%i\r\n%i\r\n",
                           digits10(range->start_slot), range->start_slot,
                           digits10(range->end_slot), range->end_slot);
    }
    if (job->durable_handover) {
        result = sdscatprintf(result,
                              "$16\r\nDURABLE-HANDOVER\r\n"
                              "$11\r\nSOURCESHARD\r\n$40\r\n%.40s\r\n",
                              job->source_shard_id);
    }
    return result;
}

/* There are two potential triggers for streaming (whichever happens first):
 *   1. SYNCSLOTS REQUEST-PAUSE command
 *   2. BGSAVE child process completes
 */
void slotExportBeginStreaming(slotMigrationJob *job) {
    serverAssert(job->type == SLOT_MIGRATION_EXPORT);
    updateSlotMigrationJobState(job, SLOT_EXPORT_STREAMING);

    /* When the slot export is not ready, it will skip adding the client to the
     * pending write queue (creating a backlog of pending commands). If any
     * data is pending there, we need to manually put it in the write queue to
     * flush it. */
    putClientInPendingWriteQueue(job->client);

    serverLog(LL_NOTICE,
              "Slot migration %s snapshot finished, starting streaming.",
              job->description);
}

/* Attempt to pause the provided slot export job. If we can pause, the state
 * will be updated to SLOT_EXPORT_FAILOVER_PAUSED and the PAUSED subcommand is
 * sent to the target. Otherwise, there is no effect. */
int slotExportTryDoPause(slotMigrationJob *job) {
    serverAssert(job->type == SLOT_MIGRATION_EXPORT);

    if (server.debug_slot_migration_prevent_pause ||
        (server.slot_migration_max_failover_repl_bytes >= 0 &&
         job->client->reply_bytes > (size_t)server.slot_migration_max_failover_repl_bytes)) {
        return C_ERR;
    }
    serverLog(LL_NOTICE,
              "Pausing writes (remaining_repl_size is %lld) to allow slot migration %s to finalize failover.",
              job->client->reply_bytes, job->description);
    job->mf_end = mstime() + server.cluster_mf_timeout * CLUSTER_MF_PAUSE_MULT;
    pauseActions(PAUSE_DURING_SLOT_MIGRATION, job->mf_end,
                 job->durable_handover ? PAUSE_ACTIONS_SLOT_MIGRATION : PAUSE_ACTIONS_CLIENT_WRITE_SET);
    sendSyncSlotsMessage(job, "PAUSED");
    return C_OK;
}

/* Sent by the target to the source to pause writes to the slot for slot
 * failover. */
void clusterCommandSyncSlotsRequestPause(client *c) {
    if (!c->slot_migration_job) {
        addReplyError(c, "CLUSTER SYNCSLOTS REQUEST-PAUSE should only be used "
                         "by slot migration clients");
        return;
    }
    serverAssert(isSlotMigrationJobInProgress(c->slot_migration_job));
    /* Child process may not have closed yet, so SNAPSHOTTING is okay here */
    if (c->slot_migration_job->state != SLOT_EXPORT_STREAMING &&
        c->slot_migration_job->state != SLOT_EXPORT_SNAPSHOTTING) {
        serverLog(LL_WARNING,
                  "Received CLUSTER SYNCSLOTS REQUEST-PAUSE for slot migration "
                  "%s, but the client was not streaming incremental updates. "
                  "Failing migration.",
                  c->slot_migration_job->description);
        finishSlotMigrationJob(c->slot_migration_job, SLOT_MIGRATION_JOB_FAILED,
                               "Unexpected state machine transition");
        return;
    }
    if (c->slot_migration_job->state != SLOT_EXPORT_STREAMING) {
        slotExportBeginStreaming(c->slot_migration_job);
    }

    if (slotExportTryDoPause(c->slot_migration_job) == C_ERR) {
        updateSlotMigrationJobState(c->slot_migration_job,
                                    SLOT_EXPORT_WAITING_TO_PAUSE);
        return;
    }
    updateSlotMigrationJobState(c->slot_migration_job,
                                SLOT_EXPORT_FAILOVER_PAUSED);
}

static void targetTryStartDurablePrepare(slotMigrationJob *job) {
    if (slotMigrationCheckFault("BEFORE_TARGET_PREPARE")) return;
    if (isPausedActions(PAUSE_ACTION_REPLICA)) return;
    if (!job->client) {
        job->target_prepare_pending = false;
        finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED, "Connection lost before Target PREPARE");
        return;
    }
    sds pre_err = NULL;
    if (!validateDurableHandoverPreconditions(&pre_err)) {
        job->target_prepare_pending = false;
        finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED, pre_err);
        sdsfree(pre_err);
        return;
    }

    job->target_prepare_pending = false;
    job->prepared_since = server.unixtime;

    /* Propagate and synchronously fsync Target PREPARE (covering any buffered
     * tail keys + Target PREPARE in one flushAppendOnlyFile(1) call). */
    propagateSyncSlotsPrepare(job);
    if (forklessIteratorOwnsIncomingReplication()) forklessSaveCancel();

    updateSlotMigrationJobState(job, SLOT_IMPORT_PREPARED);
    if (slotMigrationCheckFault("AFTER_TARGET_PREPARE_BEFORE_REQUEST_FAILOVER")) {
        job->request_failover_pending = true;
        return;
    }
    sendSyncSlotsMessage(job, "REQUEST-FAILOVER");
}

static void rejectFailoverPrePrepare(slotMigrationJob *job, char *reason) {
    sendFailoverRejectedAndCloseAfterReply(job);
    job->durable_prepare_pending = false;
    job->mf_end = 0;
    slotExportTryUnpause();
    finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED, reason);
}

static void slotExportTryStartDurablePrepare(slotMigrationJob *job) {
    if (isSlotExportPauseTimedOut(job)) {
        rejectFailoverPrePrepare(job, "Unpaused before failover completed");
        return;
    }

    /* Defer while an external PAUSE_ACTION_REPLICA pause is active. */
    if (isPausedActions(PAUSE_ACTION_REPLICA)) return;

    /* Re-verify preconditions, slot ownership, and that T is still the unique
     * healthy highest-configEpoch primary of target_shard_id. */
    sds pre_err = NULL;
    if (!validateDurableHandoverPreconditions(&pre_err)) {
        rejectFailoverPrePrepare(job, pre_err);
        sdsfree(pre_err);
        return;
    }
    if (getClusterNodeBySlotRanges(job->slot_ranges, NULL) != server.cluster->myself) {
        rejectFailoverPrePrepare(job, "Source no longer owns all moving slots before PREPARE");
        return;
    }
    bool amb = false;
    clusterNode *uniq_target = clusterFindUniqueHighestEpochPrimaryInShard(job->target_shard_id, true, &amb);
    if (!uniq_target || memcmp(uniq_target->name, job->target_node_name, CLUSTER_NAMELEN) != 0) {
        rejectFailoverPrePrepare(job, "Target node is no longer the unique healthy primary of its shard");
        return;
    }

    if (slotMigrationCheckFault("BEFORE_SOURCE_PREPARE")) return;
    job->durable_prepare_pending = false;

    /* Lift node-wide write pause so unrelated slots continue serving; moving
     * slots are now fenced via clusterGetSlotHandoverClientAction(). */
    job->mf_end = 0;
    slotExportTryUnpause();

    mstime_t postpone_ms = min((mstime_t)server.cluster_mf_timeout,
                               max((mstime_t)server.cluster_node_timeout, (mstime_t)1000));
    job->postpone_deadline = mstime() + postpone_ms;
    job->prepared_since = server.unixtime;

    /* Point of No Return: propagate and synchronously fsync Source PREPARE. */
    propagateSyncSlotsPrepare(job);
    if (forklessIteratorOwnsIncomingReplication()) forklessSaveCancel();

    updateSlotMigrationJobState(job, SLOT_EXPORT_PREPARED);
    clusterDoBeforeSleep(CLUSTER_TODO_BROADCAST_ALL);
    if (slotMigrationCheckFault("AFTER_PREPARE_BEFORE_GRANT")) return;
    if (job->client) {
        sendSyncSlotsMessage(job, "FAILOVER-GRANTED");
    }
}

/* Sent by the target to the source to request final authorization for
 * failover. Authorization could be denied if the source has unpaused itself by
 * now, or (in durable mode) if preconditions fail before PREPARE. */
void clusterCommandSyncSlotsRequestFailover(client *c) {
    if (!c->slot_migration_job) {
        addReplyError(c,
                      "CLUSTER SYNCSLOTS REQUEST-FAILOVER should only be used "
                      "by slot migration clients");
        return;
    }
    slotMigrationJob *job = c->slot_migration_job;
    serverAssert(isSlotMigrationJobInProgress(job));
    if (job->state != SLOT_EXPORT_FAILOVER_PAUSED) {
        serverLog(LL_WARNING,
                  "Received CLUSTER SYNCSLOTS REQUEST-FAILOVER for slot "
                  "migration %s, but the client was not in the paused state. "
                  "Failing migration.",
                  job->description);
        if (job->durable_handover) {
            rejectFailoverPrePrepare(job, "Unexpected state machine transition");
        } else {
            finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED,
                                   "Unexpected state machine transition");
        }
        return;
    }

    /* Do one last check, since we could have unpaused in the background. */
    if (isSlotExportPauseTimedOut(job)) {
        serverLog(LL_WARNING,
                  "Received CLUSTER SYNCSLOTS REQUEST-FAILOVER on slot "
                  "migration %s, but we are not paused. Denying failover.",
                  job->description);
        if (job->durable_handover) {
            rejectFailoverPrePrepare(job, "Unpaused before failover completed");
        } else {
            finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED,
                                   "Unpaused before failover completed");
        }
        return;
    }

    if (!job->durable_handover) {
        /* Legacy non-durable path. */
        mstime_t prop_deadline = mstime() + CLUSTER_OPERATION_TIMEOUT;
        if (job->mf_end < prop_deadline) {
            job->mf_end = prop_deadline;
            pauseActions(PAUSE_DURING_SLOT_MIGRATION, prop_deadline,
                         PAUSE_ACTIONS_CLIENT_WRITE_SET);
        }

        sendSyncSlotsMessage(job, "FAILOVER-GRANTED");
        updateSlotMigrationJobState(job, SLOT_EXPORT_FAILOVER_GRANTED);
        return;
    }

    /* Defer Source PREPARE propagation + synchronous fsync to beforeSleep
     * (execution_nesting == 0) so AOF propagation runs immediately before
     * flushAppendOnlyFile(1) and FAILOVER-GRANTED. */
    job->durable_prepare_pending = true;
    clusterDoBeforeSleep(CLUSTER_TODO_HANDLE_SLOT_MIGRATION);
}

/* Predicate function supplied to rewriteAppendOnlyFileRio to filter to only
 * slots in this migration. */
bool shouldRewriteHashtableIndex(int didx, hashtable *ht, void *privdata) {
    UNUSED(ht);
    return isSlotInSlotRanges(didx, (list *)privdata);
}

/* Contains the logic run on the child process during the snapshot phase. */
int childSnapshotForSyncSlot(rio *aof, slotMigrationJob *job) {
    list *slot_ranges = job->slot_ranges;
    size_t key_count = 0;
    serverDb *db;
    forEachCreatedDb(db) {
        int db_num = db->id;
        listIter li;
        listNode *ln;
        listRewind(slot_ranges, &li);
        while ((ln = listNext(&li))) {
            slotRange *r = (slotRange *)ln->value;
            for (int slot = r->start_slot; slot <= r->end_slot; slot++) {
                if (rewriteSlotToAppendOnlyFileRio(
                        aof, db_num, slot, &key_count) == C_ERR) return C_ERR;
            }
        }
    }
    /* Restore the db the parent assumes, since it doesn't see the SELECTs above. */
    if (rewriteSelectDbRio(aof, job->client->db->id) == C_ERR) return C_ERR;
    rioWrite(aof, "*3\r\n", 4);
    rioWriteBulkString(aof, "CLUSTER", 7);
    rioWriteBulkString(aof, "SYNCSLOTS", 9);
    rioWriteBulkString(aof, "SNAPSHOT-EOF", 12);
    return C_OK;
}

/* Kill the slot migration child using SIGUSR1 (so that the parent will know
 * the child did not exit for an error, but because we wanted), and performs
 * the cleanup needed. */
void killSlotMigrationChild(void) {
    /* No slot migration child? return. */
    if (server.child_type != CHILD_TYPE_SLOT_MIGRATION) return;

    /* If we already closed the exit pipe, the child is already exiting.
     * Sending SIGUSR1 now might cause a race condition/deadlock in the child,
     * especially when compiled with coverage. */
    if (server.slot_migration_child_exit_pipe == -1) {
        serverLog(LL_NOTICE, "Slot migration child %ld is already exiting, not killing.", (long)server.child_pid);
        return;
    }

    serverLog(LL_NOTICE, "Killing running slot migration child: %ld", (long)server.child_pid);

    /* Because we are not using here waitpid (like we have in killAppendOnlyChild
     * and TerminateModuleForkChild), all the cleanup operations is done by
     * checkChildrenDone, that later will find that the process killed. */
    kill(server.child_pid, SIGUSR1);
}

/* Begin the snapshot for the provided job in a child process. */
int slotExportJobBeginSnapshotToTargetSocket(slotMigrationJob *job) {
    if (hasActiveChildProcess()) return C_ERR;

    pid_t childpid;
    int pipefds[2], slot_migration_pipe_write = -1, safe_to_exit_pipe = -1;
    serverAssert(server.slot_migration_pipe_read == -1 && server.slot_migration_child_exit_pipe == -1);

    /* Before to fork, create a pipe that is used to transfer the slot data bytes to
     * the parent, we can't let it write directly to the sockets, since in case
     * of TLS we must let the parent handle a continuous TLS state when the
     * child terminates and parent takes over. */
    if (anetPipe(pipefds, O_NONBLOCK, 0) == -1) return C_ERR;
    server.slot_migration_pipe_read = pipefds[0]; /* read end */
    slot_migration_pipe_write = pipefds[1];       /* write end */

    /* create another pipe that is used by the parent to signal to the child
     * that it can exit. */
    if (anetPipe(pipefds, 0, 0) == -1) {
        close(slot_migration_pipe_write);
        close(server.slot_migration_pipe_read);
        server.slot_migration_pipe_read = -1;
        return C_ERR;
    }
    safe_to_exit_pipe = pipefds[0];                     /* read end */
    server.slot_migration_child_exit_pipe = pipefds[1]; /* write end */

    server.slot_migration_pipe_conn = job->client->conn;

    if ((childpid = serverFork(CHILD_TYPE_SLOT_MIGRATION)) == 0) {
        /* Child */
        rio aof;
        rioInitWithFd(&aof, slot_migration_pipe_write);
        /* Close the reading part, so that if the parent crashes, the child will
         * get a write error and exit. */
        close(server.slot_migration_pipe_read);

        serverSetProcTitle("valkey-slot-migration-to-target");
        serverSetCpuAffinity(server.bgsave_cpulist);

        int retval = childSnapshotForSyncSlot(&aof, job);
        if (retval == C_OK && rioFlush(&aof) == 0) retval = C_ERR;
        if (retval == C_OK) {
            sendChildCowInfo(CHILD_INFO_TYPE_SLOT_MIGRATION_COW_SIZE, "Slot migration");
        }
        rioFreeFd(&aof);
        /* wake up the reader, tell it we're done. */
        close(slot_migration_pipe_write);
        close(server.slot_migration_child_exit_pipe); /* close write end so that we can detect the close on the parent. */
        ssize_t dummy = read(safe_to_exit_pipe, pipefds, 1);
        UNUSED(dummy);
        exitFromChild((retval == C_OK) ? 0 : 1);
    } else {
        /* Parent */
        if (childpid == -1) {
            serverLog(LL_WARNING, "Can't begin slot migration snapshot in background: fork: %s", strerror(errno));
            close(slot_migration_pipe_write);
            close(server.slot_migration_pipe_read);
            close(server.slot_migration_child_exit_pipe);
            close(safe_to_exit_pipe);
            server.slot_migration_pipe_read = -1;
            server.slot_migration_child_exit_pipe = -1;
            server.slot_migration_pipe_conn = NULL;
            return C_ERR;
        }

        serverLog(LL_NOTICE, "Started child process %ld for slot migration %s", (long)childpid, job->description);
        close(slot_migration_pipe_write); /* close write in parent so that it can detect the close on the child. */
        if (aeCreateFileEvent(server.el, server.slot_migration_pipe_read, AE_READABLE, slotMigrationPipeReadHandler, NULL) == AE_ERR) {
            serverPanic("Unrecoverable error creating server.slot_migration_pipe_read file event.");
        }
        close(safe_to_exit_pipe);
        if (server.debug_pause_after_fork) debugPauseProcess();
        return C_OK;
    }
    return C_OK; /* Unreached. */
}

/* When a background slot migration terminates, call the right handler. */
void backgroundSlotMigrationDoneHandler(int exitcode, int bysignal) {
    if (!bysignal && exitcode == 0) {
        serverLog(LL_NOTICE, "Background SLOT MIGRATION transfer terminated with success");
    } else if (!bysignal && exitcode != 0) {
        serverLog(LL_WARNING, "Background SLOT MIGRATION transfer error");
    } else {
        serverLog(LL_WARNING, "Background SLOT MIGRATION transfer terminated by signal %d", bysignal);
    }
    if (server.slot_migration_child_exit_pipe != -1) close(server.slot_migration_child_exit_pipe);
    if (server.slot_migration_pipe_read > 0) {
        aeDeleteFileEvent(server.el, server.slot_migration_pipe_read, AE_READABLE);
        close(server.slot_migration_pipe_read);
    }
    server.slot_migration_child_exit_pipe = -1;
    server.slot_migration_pipe_read = -1;
    server.slot_migration_pipe_conn = NULL;
    zfree(server.slot_migration_pipe_buff);
    server.slot_migration_pipe_buff = NULL;
    server.slot_migration_pipe_bufflen = 0;

    listIter li;
    listNode *ln;
    listRewind(server.cluster->slot_migration_jobs, &li);
    while ((ln = listNext(&li))) {
        slotMigrationJob *job = (slotMigrationJob *)ln->value;
        if (job->type != SLOT_MIGRATION_EXPORT) continue;
        if (job->state != SLOT_EXPORT_SNAPSHOTTING) {
            continue;
        }
        if (!bysignal && exitcode == 0) {
            slotExportBeginStreaming(job);
            job->stat_cow_bytes = server.stat_slot_migration_cow_bytes;
        } else {
            serverLog(LL_WARNING,
                      "Child process failed to snapshot slot migration %s",
                      job->description);
            finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED,
                                   "Failed to perform snapshot");
        }
    }
}

/* Returns 1 if the attached slot migration job for the client is ready to flush
 * the data from the output buffer. Returns 0 otherwise. While this returns 0,
 * replicated data for this slot migration will accumulate in the client output
 * buffer. */
bool clusterSlotMigrationShouldInstallWriteHandler(client *c) {
    slotMigrationJob *job = c->slot_migration_job;
    if (!job || job->type != SLOT_MIGRATION_EXPORT) {
        return true;
    }
    return job->state != SLOT_EXPORT_SNAPSHOTTING;
}

/* Feed the slot export jobs with the given argv and argc from the replication
 * log. Slot is pre-populated using the original command that was run. */
void clusterFeedSlotExportJobs(int dbid, robj **argv, int argc, int slot) {
    /* Keyless commands, including MULTI/EXEC, have no slot to forward.
     * The slot migration itself is atomically visible. */
    if (!clusterIsSlotExporting(slot)) return;

    /* Nothing in this loop changes the job list or refreshes the index. */
    listIter li;
    listNode *ln;
    listRewind(slot_migration_index.exports, &li);

    /* Select cmd will be generated only if at least one client needs it. */
    robj *selectcmd = NULL;
    while ((ln = listNext(&li))) {
        slotMigrationJob *job = (slotMigrationJob *)ln->value;
        serverAssert(job->type == SLOT_MIGRATION_EXPORT);
        if (!job->client) continue;
        if (job->state != SLOT_EXPORT_SNAPSHOTTING &&
            job->state != SLOT_EXPORT_STREAMING &&
            job->state != SLOT_EXPORT_WAITING_TO_PAUSE &&
            job->state != SLOT_EXPORT_FAILOVER_PAUSED) continue;
        if (!bitmapTestBit(job->slots_bitmap, slot)) continue;

        if (dbid != job->client->db->id) {
            serverAssert(selectDb(job->client, dbid) == C_OK);
            if (!selectcmd) {
                selectcmd = generateSelectCommand(dbid);
            }
            addReply(job->client, selectcmd);
        }

        addReplyArrayLen(job->client, argc);
        for (int i = 0; i < argc; i++) {
            addReplyBulk(job->client, argv[i]);
        }
    }
    serverAssert(slot_migration_index.clean);
    if (selectcmd) {
        decrRefCount(selectcmd);
    }
}

bool isSlotExportPauseTimedOut(slotMigrationJob *job) {
    return job->mf_end < mstime() ||
           !getPausedActionsWithPurpose(PAUSE_DURING_SLOT_MIGRATION);
}

/* Revalidate that the migration's slots are still owned by ourselves, or fail
 * the migration otherwise. */
int checkSlotExportOwnership(slotMigrationJob *job, bool *migration_done) {
    serverAssert(job->type == SLOT_MIGRATION_EXPORT);
    *migration_done = false;
    if (!isSlotMigrationJobInProgress(job)) {
        return C_OK;
    }
    clusterNode *n = getClusterNodeBySlotRanges(job->slot_ranges, NULL);
    if (n) {
        if (n == server.cluster->myself) {
            return C_OK;
        } else if (!memcmp(n->name, job->target_node_name, CLUSTER_NAMELEN)) {
            *migration_done = true;
            serverLog(LL_NOTICE,
                      "Slot migration %s slots are now owned by target node.",
                      job->description);
            return C_OK;
        }
    }

    serverLog(LL_WARNING,
              "Slot migration %s contains slots that are no longer all owned "
              "by myself",
              job->description);
    return C_ERR;
}

/* Helper: returns true when ALL moving slots in job are owned by a shard
 * outside myself's shard (target_shard_id or a 3rd shard). */
static bool durableExportSlotsMovedToOtherShard(slotMigrationJob *job) {
    clusterNode *myself = server.cluster->myself;
    listIter li;
    listNode *ln;
    listRewind(job->slot_ranges, &li);
    while ((ln = listNext(&li)) != NULL) {
        slotRange *r = ln->value;
        for (int s = r->start_slot; s <= r->end_slot; s++) {
            clusterNode *owner = server.cluster->slots[s];
            if (!owner || owner == myself || areInSameShard(owner, myself)) {
                return false;
            }
        }
    }
    return true;
}

/* Called within topology updates to update any slot exports immediately
 * when the ownership changes. Will unpause if all paused slot migration jobs
 * are now done. */
void clusterUpdateSlotExportsOnOwnershipChange(void) {
    clusterNode *myself = server.cluster->myself;
    listNode *ln;
    listIter li;
    int paused = 0;
    listRewind(server.cluster->slot_migration_jobs, &li);
    while ((ln = listNext(&li))) {
        slotMigrationJob *job = (slotMigrationJob *)ln->value;
        if (job->type != SLOT_MIGRATION_EXPORT) continue;
        if (!isSlotMigrationJobInProgress(job)) continue;

        if (job->durable_handover && isDurableHandoverOpenState(job)) {
            if (!nodeIsPrimary(myself)) {
                if (job->state == SLOT_EXPORT_PREPARED_ON_PRIMARY) {
                    /* Replica tracking stays open until replicated FINISH or full sync. */
                } else if (job->state == SLOT_EXPORT_COMMITTING && job->finish_propagated) {
                    finishDurableSlotMigrationJob(job, SLOT_MIGRATION_JOB_SUCCESS, NULL, false);
                    unblockPostponedClients();
                } else if (myself->replicaof && areInSameShard(myself, myself->replicaof)) {
                    /* Same-shard demotion: preserve open Source PREPARE as replica tracking. */
                    job->mf_end = 0;
                    slotExportTryUnpause();
                    job->is_tracking_only = true;
                    job->postpone_deadline = 0;
                    resetSlotMigrationJob(job);
                    updateSlotMigrationJobState(job, SLOT_EXPORT_PREPARED_ON_PRIMARY);
                    unblockPostponedClients();
                } else {
                    finishDurableSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED,
                                                  "Source primary demoted to replica", false);
                    unblockPostponedClients();
                }
                continue;
            }

            /* Primary S with open durable handover: if T (or another shard) now
             * owns all moving slots -> enter source cleanup (COMMITTING). */
            if (job->state == SLOT_EXPORT_PREPARED) {
                if (durableExportSlotsMovedToOtherShard(job)) {
                    enterSourceCommitting(job, false);
                }
            }
            continue;
        }

        bool migration_done;
        if (checkSlotExportOwnership(job, &migration_done) == C_ERR) {
            finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED,
                                   "Slots are no longer owned by myself");
        } else if (migration_done) {
            finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_SUCCESS, NULL);
        }
        if (job->mf_end) {
            paused++;
        }
    }
    if (!paused && getPausedActionsWithPurpose(PAUSE_DURING_SLOT_MIGRATION)) {
        unpauseActions(PAUSE_DURING_SLOT_MIGRATION);
    }
}

bool clusterIsAnySlotExporting(void) {
    if (!server.cluster_enabled || !server.cluster) return false;
    refreshSlotMigrationIndex();
    return slot_migration_index.num_exports > 0;
}

void clusterFailAllSlotExportsWithMessage(char *message) {
    listNode *ln;
    listIter li;
    listRewind(server.cluster->slot_migration_jobs, &li);
    while ((ln = listNext(&li)) != NULL) {
        slotMigrationJob *job = ln->value;
        if (job->type != SLOT_MIGRATION_EXPORT) continue;
        if (!isSlotMigrationJobInProgress(job)) continue;
        if (job->durable_handover && isDurableHandoverOpenState(job)) {
            finishDurableSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED, message, false);
            unblockPostponedClients();
            continue;
        }
        finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED, message);
    }
}

/* Finished jobs have no client buffers. Sum over the non-terminal exports
 * in the index so memory accounting does not scan the finished job history. */
size_t clusterGetTotalSlotExportBufferMemory(void) {
    refreshSlotMigrationIndex();
    listNode *ln;
    listIter li;
    listRewind(slot_migration_index.exports, &li);
    size_t result = 0;
    while ((ln = listNext(&li)) != NULL) {
        slotMigrationJob *job = ln->value;
        serverAssert(job->type == SLOT_MIGRATION_EXPORT);
        if (job->client == NULL) continue;
        result += getClientOutputBufferMemoryUsage(job->client);
    }
    return result;
}

/* Create a slot export job with the given target and slot ranges. */
slotMigrationJob *createSlotExportJob(clusterNode *target_node,
                                      list *slot_ranges,
                                      sds auth_user,
                                      sds auth_password) {
    slotMigrationJob *job = zcalloc(sizeof(slotMigrationJob));

    job->ctime = server.unixtime;
    job->last_update = job->ctime;
    job->last_ack = job->ctime;
    job->type = SLOT_MIGRATION_EXPORT;
    /* The job is not in the job list yet, so no index invalidation is needed. */
    job->state = SLOT_EXPORT_CONNECTING;
    job->slot_ranges = slot_ranges;
    job->slot_ranges_str = representSlotRangeList(slot_ranges);
    populateJobSlotsBitmap(job);
    getRandomHexChars(job->name, sizeof(job->name));
    memcpy(job->target_node_name, target_node->name, CLUSTER_NAMELEN);
    memcpy(job->source_node_name, server.cluster->myself->name, CLUSTER_NAMELEN);
    job->durable_handover = server.cluster_slot_migration_durable_handover;
    if (server.cluster->myself->shard_id[0] != '\0') {
        memcpy(job->source_shard_id, server.cluster->myself->shard_id, CLUSTER_NAMELEN);
    }
    if (target_node->shard_id[0] != '\0') {
        memcpy(job->target_shard_id, target_node->shard_id, CLUSTER_NAMELEN);
    }
    job->description = generateSlotMigrationJobDescription(job, target_node);
    job->auth_user = auth_user;
    job->auth_password = auth_password;
    return job;
}

/* Read a response to the SYNCSLOTS ESTABLISH response, accumulating it in a
 * buffer, and moving to the next stage of the migration if the response is a
 * success. If there is an error, fail the migration with the error message. */
void slotMigrationJobReadEstablishResponse(connection *conn) {
    client *c = (client *)connGetPrivateData(conn);

    /* Don't read while an IO thread may be concurrently writing on this
     * connection (e.g. flushing the ESTABLISH command). Concurrent read and
     * write on the same connection is not safe with TLS. Events are
     * level-triggered, so this handler will fire again once the write is
     * done. Matches the guard in readQueryFromClient(). */
    if (clientHasPendingIO(c)) return;

    slotMigrationJob *job = c->slot_migration_job;
    if (c->flag.close_asap || !isSlotMigrationJobInProgress(job)) {
        return;
    }
    if (!job->response_buf) {
        job->response_buf = sdsempty();
        job->response_buf = sdsMakeRoomForNonGreedy(job->response_buf,
                                                    PROTO_IOBUF_LEN);
    }

    int result;
    result = connRead(conn,
                      ((char *)job->response_buf) + sdslen(job->response_buf),
                      sdsavail(job->response_buf));
    if (result > 0) {
        sdsIncrLen(job->response_buf, result);
    }
    if (conn->state != CONN_STATE_CONNECTED) {
        freeClientAsync(c);
        return;
    }
    if (sdslen(job->response_buf) < 2 ||
        job->response_buf[sdslen(job->response_buf) - 2] != '\r' ||
        job->response_buf[sdslen(job->response_buf) - 1] != '\n') {
        if (sdsavail(job->response_buf) == 0) {
            /* We filled up the buffer, and we still have no response. Only
             * choice is to stop the migration. */
            finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED,
                                   "Response to establish job is larger than "
                                   "buffer limit");
            return;
        }
        connSetReadHandler(conn, slotMigrationJobReadEstablishResponse);
        return;
    }
    if (job->response_buf[0] == '-') {
        sds err_msg = sdscatfmt(sdsempty(), "Received error during handshake "
                                            "to target: %S",
                                job->response_buf);
        finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED, err_msg);
        sdsfree(err_msg);
        return;
    }

    updateSlotMigrationJobState(job, SLOT_EXPORT_WAITING_TO_SNAPSHOT);
    connSetReadHandler(conn, readQueryFromClient);
    clusterDoBeforeSleep(CLUSTER_TODO_HANDLE_SLOT_MIGRATION);

    /* We need to send an ACK to take the import out of WAIT_ACK state. This
     * will kickstart the health checks, effectively taking the job online. */
    sendSyncSlotsMessage(job, "ACK");

    sdsfree(job->response_buf);
    job->response_buf = NULL;
}

/* ----------------------------- TARGET & SOURCE ---------------------------- */

/* Updates the associated status message for the job, which will be seen in
 * CLUSTER GETSLOTMIGRATIONS. */
void updateSlotMigrationJobStatusMessage(slotMigrationJob *job, char *message) {
    sds old_status = job->status_msg;
    job->status_msg = sdsnew(message);
    if (old_status) sdsfree(old_status);
}

static mstime_t getResolveRetryIntervalMs(void) {
    mstime_t half_timeout = server.cluster_node_timeout / 2;
    if (half_timeout < 200) half_timeout = 200;
    return min((mstime_t)1000, half_timeout);
}

static void enterSourceCommitting(slotMigrationJob *job, bool already_synced) {
    job->mf_end = 0;
    slotExportTryUnpause();
    job->nodes_conf_synced = already_synced;
    job->finish_propagated = false;
    updateSlotMigrationJobState(job, SLOT_EXPORT_COMMITTING);
    clusterDoBeforeSleep(CLUSTER_TODO_HANDLE_SLOT_MIGRATION);
}

static void enterTargetImportAborting(slotMigrationJob *job, const char *reason) {
    if (reason) updateSlotMigrationJobStatusMessage(job, (char *)reason);
    job->finish_propagated = false;
    updateSlotMigrationJobState(job, SLOT_IMPORT_ABORTING);
    /* Close migration socket now so late messages cannot arrive. */
    resetSlotMigrationJob(job);
    clusterDoBeforeSleep(CLUSTER_TODO_HANDLE_SLOT_MIGRATION);
}

static void finishDurableSlotMigrationJob(slotMigrationJob *job,
                                          slotMigrationJobState state,
                                          char *message,
                                          bool propagate_finish) {
    if (message) updateSlotMigrationJobStatusMessage(job, message);
    if (job->type == SLOT_MIGRATION_EXPORT) {
        job->mf_end = 0;
        slotExportTryUnpause();
    }
    updateSlotMigrationJobState(job, state);
    resetSlotMigrationJob(job);

    serverLog(state == SLOT_MIGRATION_JOB_FAILED ? LL_WARNING : LL_NOTICE,
              "Durable slot migration %s finished. State: %s, Message: %s",
              job->description,
              slotMigrationJobStateToString(state),
              job->status_msg ? job->status_msg : "none");

    if (propagate_finish && nodeIsPrimary(server.cluster->myself)) {
        propagateSyncSlotsFinishWithState(job, state);
    }

    if (job->type == SLOT_MIGRATION_EXPORT) {
        if (state == SLOT_MIGRATION_JOB_SUCCESS) {
            fireModuleSlotMigrationEvent(job, VALKEYMODULE_SUBEVENT_ATOMIC_SLOT_MIGRATION_EXPORT_COMPLETED);
        } else {
            fireModuleSlotMigrationEvent(job, VALKEYMODULE_SUBEVENT_ATOMIC_SLOT_MIGRATION_EXPORT_ABORTED);
        }
    } else {
        if (state == SLOT_MIGRATION_JOB_SUCCESS) {
            fireModuleSlotMigrationEvent(job, VALKEYMODULE_SUBEVENT_ATOMIC_SLOT_MIGRATION_IMPORT_COMPLETED);
        } else {
            fireModuleSlotMigrationEvent(job, VALKEYMODULE_SUBEVENT_ATOMIC_SLOT_MIGRATION_IMPORT_ABORTED);
        }
    }
}

/* proceedWithSlotMigration contains the main logic for driving the slot
 * migration state machine. */
void proceedWithSlotMigration(slotMigrationJob *job) {
    /* Continue within the state machine until we have no more work. */
    while (1) {
        switch (job->state) {
        /* Importing states */
        case SLOT_IMPORT_WAIT_ACK:
            /* Waiting for ACK */
            return;
        case SLOT_IMPORT_RECEIVE_SNAPSHOT:
            /* Waiting for SNAPSHOT-EOF marker */
            return;
        case SLOT_IMPORT_WAITING_FOR_PAUSED:
            if (job->durable_handover && job->target_prepare_pending) {
                targetTryStartDurablePrepare(job);
            }
            return;
        case SLOT_IMPORT_FAILOVER_REQUESTED:
            /* Waiting for FAILOVER-GRANTED response */
            return;
        case SLOT_IMPORT_PREPARED: {
            if (job->request_failover_pending) {
                if (!job->client) {
                    job->request_failover_pending = false;
                } else if (slotMigrationCheckFault("AFTER_TARGET_PREPARE_BEFORE_REQUEST_FAILOVER")) {
                    return;
                } else {
                    job->request_failover_pending = false;
                    sendSyncSlotsMessage(job, "REQUEST-FAILOVER");
                    return;
                }
            }
            /* Live T waiting for FAILOVER-GRANTED over migration socket; if the
             * socket closed (e.g. S crashed), probe source shard via RESOLVE. */
            if (!job->client) {
                mstime_t now = mstime();
                if (now - job->last_resolve_sent >= getResolveRetryIntervalMs()) {
                    bool amb = false;
                    clusterNode *src = clusterFindUniqueHighestEpochPrimaryInShard(job->source_shard_id, false, &amb);
                    if (src && src->link && !amb && nodeSupportsDurableHandover(src)) {
                        clusterSendSlotMigrationResolve(src, job->name, job->slots_bitmap,
                                                        CLUSTERMSG_SLOT_MIGRATION_ROLE_TARGET);
                        job->last_resolve_sent = now;
                        job->resolve_attempts++;
                    }
                }
            }
            return;
        }
        case SLOT_IMPORT_RECOVERING_PREPARED: {
            /* Restarted/promoted T with open Target PREPARE (slots not owned):
             * probe source shard via RESOLVE. */
            mstime_t now = mstime();
            if (now - job->last_resolve_sent >= getResolveRetryIntervalMs()) {
                bool amb = false;
                clusterNode *src = clusterFindUniqueHighestEpochPrimaryInShard(job->source_shard_id, false, &amb);
                if (src && src->link && !amb && nodeSupportsDurableHandover(src)) {
                    clusterSendSlotMigrationResolve(src, job->name, job->slots_bitmap,
                                                    CLUSTERMSG_SLOT_MIGRATION_ROLE_TARGET);
                    job->last_resolve_sent = now;
                    job->resolve_attempts++;
                }
            }
            return;
        }
        case SLOT_IMPORT_ABORTING: {
            /* Persist and fsync FINISH failed BEFORE deleting hidden keys so a
             * crash mid-abort can never leave T able to claim a partially deleted
             * copy; if T crashes between FINISH failed and deletes, startup or
             * promotion verifyClusterConfigWithData() removes leftover unowned keys. */
            if (!job->finish_propagated) {
                if (isPausedActions(PAUSE_ACTION_REPLICA)) return;
                propagateSyncSlotsFinishWithState(job, SLOT_MIGRATION_JOB_FAILED);
                job->finish_propagated = true;
            }
            if (slotMigrationCheckFault("AFTER_TARGET_ABORT_FINISH_BEFORE_DELETE")) return;

            delKeysNotOwnedByMyself(job);
            clearSlotImportingStateInAllDbs(job);
            finishDurableSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED, NULL, false);
            return;
        }
        case SLOT_IMPORT_FAILOVER_GRANTED:
            if (server.debug_slot_migration_prevent_failover) return;
            if (job->durable_handover) {
                if (slotMigrationCheckFault("AFTER_TARGET_PREPARE_BEFORE_TAKEOVER")) return;
                if (isPausedActions(PAUSE_ACTION_REPLICA) || server.cluster->mf_end) return;
                clusterNode *owner = getClusterNodeBySlotRanges(job->slot_ranges, NULL);
                if (owner && !areInSameShard(owner, server.cluster->myself) &&
                    memcmp(owner->shard_id, job->source_shard_id, CLUSTER_NAMELEN) != 0) {
                    enterTargetImportAborting(job, "Slots claimed by third shard before takeover");
                    continue;
                }
                performDurableSlotImportTakeover(job);
                if (job->state == SLOT_MIGRATION_JOB_SUCCESS) {
                    serverLog(LL_NOTICE,
                              "Durable slot migration %s completed successfully. "
                              "This node is now the owner of the slots",
                              job->description);
                }
                return;
            }
            performSlotImportJobFailover(job);
            serverLog(LL_NOTICE,
                      "Slot migration %s completed successfully. "
                      "This node is now the owner of the slots",
                      job->description);
            finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_SUCCESS, NULL);
            return;
        case SLOT_IMPORT_COMMITTING:
            if (job->nodes_conf_synced && isPausedActions(PAUSE_ACTION_REPLICA)) return;
            if (job->nodes_conf_synced && !job->finish_propagated &&
                slotMigrationCheckFault("AFTER_NODES_CONF_BEFORE_FINISH")) return;
            performDurableSlotImportTakeover(job);
            if (job->state == SLOT_MIGRATION_JOB_SUCCESS) {
                serverLog(LL_NOTICE,
                          "Durable slot migration %s completed successfully. "
                          "This node is now the owner of the slots",
                          job->description);
            }
            return;
        case SLOT_IMPORT_FINISHED_CLEANING_UP:
            serverLog(LL_NOTICE, "Cleaning up slot migration %s after %s", job->description,
                      slotMigrationJobStateToString(job->post_cleanup_state));
            delKeysNotOwnedByMyself(job);
            finishSlotMigrationJob(job, job->post_cleanup_state, job->status_msg);
            return;
        case SLOT_IMPORT_OCCURRING_ON_PRIMARY:
        case SLOT_IMPORT_PREPARED_ON_PRIMARY:
            /* Waiting for the primary to inform us of the result */
            return;

        /* Exporting states */
        case SLOT_EXPORT_CONNECTING: {
            int status = C_OK;
            bool completed = false;
            if (!job->conn) {
                status = connectSlotExportJob(job);
            } else {
                status = proceedWithSlotExportJobConnecting(job, &completed);
            }
            if (status == C_ERR) {
                const char *conn_err = job->conn ? connGetLastError(job->conn) : "target node not found";
                sds status_msg =
                    sdscatfmt(sdsempty(),
                              "Unable to connect to target node: %s",
                              conn_err);
                finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED,
                                       status_msg);
                sdsfree(status_msg);
                return;
            }
            if (!completed) return;
            serverLog(LL_NOTICE, "Slot migration %s connection established.",
                      job->description);
            if (job->auth_password || server.primary_auth) {
                updateSlotMigrationJobState(job, SLOT_EXPORT_SEND_AUTH);
            } else {
                updateSlotMigrationJobState(job, SLOT_EXPORT_SEND_ESTABLISH);
            }
            continue;
        }
        case SLOT_EXPORT_SEND_AUTH:
            slotMigrationJobSendAuth(job);
            continue;
        case SLOT_EXPORT_READ_AUTH_RESPONSE:
            /* We are still reading back the response, nothing to do in cron */
            return;
        case SLOT_EXPORT_SEND_ESTABLISH:
            initSlotExportJobClient(job);
            addReplySds(job->client, generateSyncSlotsEstablishCommand(job));
            connSetReadHandler(job->client->conn,
                               slotMigrationJobReadEstablishResponse);
            updateSlotMigrationJobState(job,
                                        SLOT_EXPORT_READ_ESTABLISH_RESPONSE);
            return;
        case SLOT_EXPORT_READ_ESTABLISH_RESPONSE:
            /* We are still reading back the response, nothing to do in cron */
            return;
        case SLOT_EXPORT_WAITING_TO_SNAPSHOT:
            if (hasActiveChildProcess() || job->client->flag.pending_write ||
                job->client->io_write_state != CLIENT_IDLE ||
                job->client->io_read_state != CLIENT_IDLE) {
                run_with_period(5000) {
                    serverLog(LL_NOTICE,
                              "Slot migration %s waiting before snapshotting "
                              "due to %s.",
                              job->description,
                              hasActiveChildProcess()
                                  ? "active child process"
                                  : (job->client->flag.pending_write
                                         ? "pending writes in output buffer"
                                         : "pending IO operations"));
                }
                return;
            }
            serverLog(LL_NOTICE,
                      "Beginning snapshot of slot migration %s.",
                      job->description);
            if (slotExportJobBeginSnapshotToTargetSocket(job) == C_ERR) {
                serverLog(LL_WARNING,
                          "Slot migration %s failed to start slot snapshot",
                          job->description);
                finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED,
                                       "Failed to start snapshot");
                return;
            }
            updateSlotMigrationJobState(job, SLOT_EXPORT_SNAPSHOTTING);
            return;
        case SLOT_EXPORT_SNAPSHOTTING:
            /* Waiting for child process to finish */
            return;
        case SLOT_EXPORT_STREAMING:
            /* Waiting for PAUSE command to come in */
            return;
        case SLOT_EXPORT_WAITING_TO_PAUSE:
            if (slotExportTryDoPause(job) == C_OK) {
                updateSlotMigrationJobState(job, SLOT_EXPORT_FAILOVER_PAUSED);
            }
            return;
        case SLOT_EXPORT_FAILOVER_PAUSED:
            if (isSlotExportPauseTimedOut(job)) {
                serverLog(LL_WARNING, "Slot migration %s timed out during slot "
                                      "failover.",
                          job->description);
                job->durable_prepare_pending = false;
                job->mf_end = 0;
                updatePausedActions();
                finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED,
                                       "Timed out before streaming completed");
                return;
            }
            if (job->durable_handover && job->durable_prepare_pending) {
                slotExportTryStartDurablePrepare(job);
            }
            return;
        case SLOT_EXPORT_PREPARED: {
            if (job->postpone_deadline > 0 && mstime() >= job->postpone_deadline) {
                job->postpone_deadline = 0;
                unblockPostponedClients();
            }
            if (durableExportSlotsMovedToOtherShard(job)) {
                enterSourceCommitting(job, false);
                continue;
            }
            if (server.debug_slot_migration_hold_at &&
                !strcasecmp(server.debug_slot_migration_hold_at, "AFTER_PREPARE_BEFORE_GRANT")) {
                return;
            }
            /* Periodically probe target shard via RESOLVE when migration socket
             * is closed or handover has stayed prepared past retry interval. */
            mstime_t now = mstime();
            if (now - job->last_resolve_sent >= getResolveRetryIntervalMs()) {
                bool amb = false;
                clusterNode *target = clusterFindUniqueHighestEpochPrimaryInShard(job->target_shard_id, false, &amb);
                if (target && target->link && !amb && nodeSupportsDurableHandover(target)) {
                    clusterSendSlotMigrationResolve(target, job->name, job->slots_bitmap,
                                                    CLUSTERMSG_SLOT_MIGRATION_ROLE_SOURCE);
                    job->last_resolve_sent = now;
                    job->resolve_attempts++;
                }
            }
            return;
        }
        case SLOT_EXPORT_COMMITTING: {
            if (job->postpone_deadline > 0 && mstime() >= job->postpone_deadline) {
                job->postpone_deadline = 0;
                unblockPostponedClients();
            }
            clusterNode *myself = server.cluster->myself;
            /* 1) Sync nodes.conf FIRST (with moving slots removed from myself). */
            if (!job->nodes_conf_synced) {
                listIter ri;
                listNode *rn;
                listRewind(job->slot_ranges, &ri);
                while ((rn = listNext(&ri)) != NULL) {
                    slotRange *r = rn->value;
                    for (int s = r->start_slot; s <= r->end_slot; s++) {
                        if (server.cluster->slots[s] == myself) {
                            clusterDelSlot(s);
                        }
                    }
                }
                clearCachedClusterSlotsResponse();
                clusterUpdateState();
                bioDrainWorker(BIO_CLUSTER_SAVE);
                clusterSaveConfigOrDie(true);
                job->nodes_conf_synced = true;
            }
            if (slotMigrationCheckFault("AFTER_NODES_CONF_BEFORE_FINISH")) return;

            /* 2) Fsync SYNCSLOTS FINISH STATE success SECOND. */
            if (!job->finish_propagated) {
                if (isPausedActions(PAUSE_ACTION_REPLICA)) return;
                propagateSyncSlotsFinishWithState(job, SLOT_MIGRATION_JOB_SUCCESS);
                job->finish_propagated = true;
            }
            if (slotMigrationCheckFault("AFTER_SOURCE_FINISH_BEFORE_DELETE")) return;

            /* 3) Delete old keys THIRD, lift block (-MOVED), and execute any
             *    deferred full-shard replica migration. */
            delKeysNotOwnedByMyself(job);
            bool do_deferred_mig = job->deferred_replica_migration;
            char deferred_target[CLUSTER_NAMELEN];
            if (do_deferred_mig) {
                memcpy(deferred_target, job->deferred_migration_target, CLUSTER_NAMELEN);
            }
            finishDurableSlotMigrationJob(job, SLOT_MIGRATION_JOB_SUCCESS, NULL, false);
            unblockPostponedClients();

            if (do_deferred_mig && nodeIsPrimary(myself) && myself->numslots == 0 &&
                server.cluster_allow_replica_migration) {
                clusterNode *target = clusterLookupNode(deferred_target, CLUSTER_NAMELEN);
                if (target && target != myself && nodeIsPrimary(target) && !areInSameShard(target, myself)) {
                    serverLog(LL_NOTICE,
                              "Completing deferred replica migration to %.40s after durable slot migration cleanup.",
                              target->name);
                    clusterSetPrimary(target, 1, 1);
                    clusterDoBeforeSleep(CLUSTER_TODO_SAVE_CONFIG | CLUSTER_TODO_UPDATE_STATE |
                                         CLUSTER_TODO_FSYNC_CONFIG | CLUSTER_TODO_BROADCAST_ALL);
                }
            }
            return;
        }
        case SLOT_EXPORT_PREPARED_ON_PRIMARY:
            return;
        case SLOT_EXPORT_FAILOVER_GRANTED:
            if (isSlotExportPauseTimedOut(job)) {
                serverLog(LL_WARNING, "Write loss risk! During slot migration "
                                      "%s, new owner did not broadcast "
                                      "ownership before we unpaused ourselves. "
                                      "Any writes we have recorded since "
                                      "unpausing may be lost!",
                          job->description);

                finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED,
                                       "Unpaused before migration completed "
                                       "(migration may have succeeded with "
                                       "lost writes)");
                return;
            }
            bool migration_done;
            if (checkSlotExportOwnership(job, &migration_done) == C_ERR) {
                finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED,
                                       "Slots are no longer owned by myself");
                return;
            }
            if (migration_done) {
                finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_SUCCESS, NULL);
            }
            return;

        /* Terminal states */
        case SLOT_MIGRATION_JOB_SUCCESS:
        case SLOT_MIGRATION_JOB_CANCELLED:
        case SLOT_MIGRATION_JOB_FAILED:
            return;
        }
    }
}

/* --------------------- CLUSTER-BUS RESOLVE PROTOCOL ---------------------- */

/* Check if moving slots in 'slots_bitmap' indicate COMMITTED ownership on this
 * node's slots[] map. Returns true and fills owner_out / epoch_out if so. */
static bool checkSlotsBitmapCommitted(const unsigned char *slots_bitmap,
                                      const char *source_shard_id,
                                      bool is_target_side,
                                      clusterNode **owner_out,
                                      uint64_t *epoch_out) {
    clusterNode *myself = server.cluster->myself;
    int total = 0;
    int outside_source = 0;
    clusterNode *best_other = NULL;

    for (int s = 0; s < CLUSTER_SLOTS; s++) {
        if (!bitmapTestBit((unsigned char *)slots_bitmap, s)) continue;
        total++;
        clusterNode *owner = server.cluster->slots[s];
        if (!owner) continue;

        if (is_target_side && areInSameShard(owner, myself)) {
            /* On T: target_shard_id owning ANY moving slot answers COMMITTED
             * (covers partial/split ownership). */
            if (owner_out) *owner_out = owner;
            if (epoch_out) *epoch_out = owner->configEpoch;
            return true;
        }
        bool in_source = (source_shard_id && source_shard_id[0] != '\0' &&
                          memcmp(owner->shard_id, source_shard_id, CLUSTER_NAMELEN) == 0);
        if (!in_source) {
            outside_source++;
            if (!best_other || owner->configEpoch > best_other->configEpoch) {
                best_other = owner;
            }
        }
    }

    if (total > 0 && outside_source == total && best_other != NULL) {
        if (owner_out) *owner_out = best_other;
        if (epoch_out) *epoch_out = best_other->configEpoch;
        return true;
    }
    return false;
}

void clusterHandleSlotMigrationResolve(clusterNode *sender,
                                       const clusterMsgDataSlotMigrationResolve *req) {
    clusterNode *myself = server.cluster->myself;
    if (!sender || nodeInHandshake(sender) || !nodeIsPrimary(sender)) return;

    /* Loading or demoted primary always replies PENDING. */
    if (server.loading || !nodeIsPrimary(myself)) {
        clusterSendSlotMigrationResolveReply(sender, req->job_name, myself->name,
                                             myself->configEpoch,
                                             CLUSTERMSG_SLOT_MIGRATION_STATUS_PENDING);
        return;
    }

    slotMigrationJob *job = clusterLookupMigrationJobById(req->job_name);
    if (job != NULL) {
        if (job->type == SLOT_MIGRATION_EXPORT) {
            bool from_target_shard = (job->target_shard_id[0] != '\0' &&
                                      memcmp(sender->shard_id, job->target_shard_id, CLUSTER_NAMELEN) == 0);
            /* Always check slots[] first for COMMITTED. */
            clusterNode *owner = NULL;
            uint64_t owner_epoch = 0;
            if (checkSlotsBitmapCommitted(job->slots_bitmap, myself->shard_id, false, &owner, &owner_epoch)) {
                clusterSendSlotMigrationResolveReply(sender, job->name, owner->name,
                                                     owner_epoch,
                                                     CLUSTERMSG_SLOT_MIGRATION_STATUS_COMMITTED);
                return;
            }
            if (!from_target_shard) {
                /* Non-target-shard primary: never disclose PREPARED; reply PENDING. */
                clusterSendSlotMigrationResolveReply(sender, job->name, myself->name,
                                                     myself->configEpoch,
                                                     CLUSTERMSG_SLOT_MIGRATION_STATUS_PENDING);
                return;
            }
            if (job->state == SLOT_EXPORT_PREPARED) {
                if (server.debug_slot_migration_hold_at &&
                    !strcasecmp(server.debug_slot_migration_hold_at, "AFTER_PREPARE_BEFORE_GRANT")) {
                    clusterSendSlotMigrationResolveReply(sender, job->name, myself->name,
                                                         myself->configEpoch,
                                                         CLUSTERMSG_SLOT_MIGRATION_STATUS_PENDING);
                    return;
                }
                /* Disclose PREPARED only to the unique healthy highest-epoch primary
                 * of target_shard_id. */
                bool amb = false;
                clusterNode *uniq_t = clusterFindUniqueHighestEpochPrimaryInShard(job->target_shard_id, true, &amb);
                if (uniq_t == sender) {
                    clusterSendSlotMigrationResolveReply(sender, job->name, myself->name,
                                                         myself->configEpoch,
                                                         CLUSTERMSG_SLOT_MIGRATION_STATUS_PREPARED);
                } else {
                    clusterSendSlotMigrationResolveReply(sender, job->name, myself->name,
                                                         myself->configEpoch,
                                                         CLUSTERMSG_SLOT_MIGRATION_STATUS_PENDING);
                }
                return;
            }
            if (job->state == SLOT_MIGRATION_JOB_FAILED || job->state == SLOT_MIGRATION_JOB_CANCELLED) {
                clusterSendSlotMigrationResolveReply(sender, job->name, myself->name,
                                                     myself->configEpoch,
                                                     CLUSTERMSG_SLOT_MIGRATION_STATUS_ABORTED);
                return;
            }
            if (job->state == SLOT_MIGRATION_JOB_SUCCESS) {
                clusterSendSlotMigrationResolveReply(sender, job->name, myself->name,
                                                     myself->configEpoch,
                                                     CLUSTERMSG_SLOT_MIGRATION_STATUS_UNKNOWN);
                return;
            }
            /* Pre-PREPARE states reply PENDING. */
            clusterSendSlotMigrationResolveReply(sender, job->name, myself->name,
                                                 myself->configEpoch,
                                                 CLUSTERMSG_SLOT_MIGRATION_STATUS_PENDING);
            return;
        }

        /* job->type == SLOT_MIGRATION_IMPORT (T receiving RESOLVE). */
        bool from_source_shard = (job->source_shard_id[0] != '\0' &&
                                  memcmp(sender->shard_id, job->source_shard_id, CLUSTER_NAMELEN) == 0);
        clusterNode *owner = NULL;
        uint64_t owner_epoch = 0;
        if (checkSlotsBitmapCommitted(job->slots_bitmap, job->source_shard_id, true, &owner, &owner_epoch)) {
            clusterSendSlotMigrationResolveReply(sender, job->name, owner->name,
                                                 owner_epoch,
                                                 CLUSTERMSG_SLOT_MIGRATION_STATUS_COMMITTED);
            return;
        }

        if (job->state == SLOT_MIGRATION_JOB_FAILED || job->state == SLOT_MIGRATION_JOB_CANCELLED) {
            clusterSendSlotMigrationResolveReply(sender, job->name, myself->name,
                                                 myself->configEpoch,
                                                 CLUSTERMSG_SLOT_MIGRATION_STATUS_ABORTED);
            return;
        }

        if (job->state == SLOT_MIGRATION_JOB_SUCCESS) {
            /* slots[] did not show target_shard_id owning moving slots -> never
             * send COMMITTED from history alone. */
            clusterSendSlotMigrationResolveReply(sender, job->name, myself->name,
                                                 myself->configEpoch,
                                                 CLUSTERMSG_SLOT_MIGRATION_STATUS_PENDING);
            return;
        }

        /* Pre-PREPARE open import -> ABORTED. */
        if (!isDurableHandoverOpenState(job)) {
            clusterSendSlotMigrationResolveReply(sender, job->name, myself->name,
                                                 myself->configEpoch,
                                                 CLUSTERMSG_SLOT_MIGRATION_STATUS_ABORTED);
            return;
        }

        /* Open durable Target PREPARE states reply PENDING; live T also probes S back. */
        clusterSendSlotMigrationResolveReply(sender, job->name, myself->name,
                                             myself->configEpoch,
                                             CLUSTERMSG_SLOT_MIGRATION_STATUS_PENDING);
        if (job->state == SLOT_IMPORT_PREPARED && from_source_shard && sender->link) {
            clusterSendSlotMigrationResolve(sender, job->name, job->slots_bitmap,
                                            CLUSTERMSG_SLOT_MIGRATION_ROLE_TARGET);
            job->last_resolve_sent = mstime();
            job->resolve_attempts++;
        }
        return;
    }

    /* Job unknown on this primary: check req->slots strictly according to caller_role. */
    bool caller_is_target = (req->caller_role == CLUSTERMSG_SLOT_MIGRATION_ROLE_TARGET);
    bool caller_is_source = (req->caller_role == CLUSTERMSG_SLOT_MIGRATION_ROLE_SOURCE);
    if (!caller_is_target && !caller_is_source) {
        clusterSendSlotMigrationResolveReply(sender, req->job_name, myself->name,
                                             myself->configEpoch,
                                             CLUSTERMSG_SLOT_MIGRATION_STATUS_PENDING);
        return;
    }

    clusterNode *owner = NULL;
    uint64_t owner_epoch = 0;
    const char *src_shard = caller_is_target ? myself->shard_id : sender->shard_id;
    bool is_target_side = caller_is_source;
    if (checkSlotsBitmapCommitted(req->slots, src_shard, is_target_side, &owner, &owner_epoch)) {
        clusterSendSlotMigrationResolveReply(sender, req->job_name, owner->name,
                                             owner_epoch,
                                             CLUSTERMSG_SLOT_MIGRATION_STATUS_COMMITTED);
        return;
    }

    clusterSendSlotMigrationResolveReply(sender, req->job_name, myself->name,
                                         myself->configEpoch,
                                         CLUSTERMSG_SLOT_MIGRATION_STATUS_UNKNOWN);
}

void clusterHandleSlotMigrationResolveReply(clusterNode *sender,
                                            const clusterMsgDataSlotMigrationResolveReply *reply) {
    clusterNode *myself = server.cluster->myself;
    if (!sender || nodeInHandshake(sender) || !nodeIsPrimary(sender)) return;
    if (!nodeIsPrimary(myself)) return;

    uint64_t rep_epoch = ntohu64(reply->epoch);
    slotMigrationJob *job = clusterLookupMigrationJobById(reply->job_name);
    if (!job || isSlotMigrationJobFinished(job) || !job->durable_handover) return;

    if (job->type == SLOT_MIGRATION_IMPORT) {
        if (job->source_shard_id[0] != '\0' &&
            memcmp(sender->shard_id, job->source_shard_id, CLUSTER_NAMELEN) != 0) {
            return;
        }
        if (job->state != SLOT_IMPORT_PREPARED && job->state != SLOT_IMPORT_RECOVERING_PREPARED) return;

        switch (reply->status) {
        case CLUSTERMSG_SLOT_MIGRATION_STATUS_PENDING:
            return;
        case CLUSTERMSG_SLOT_MIGRATION_STATUS_PREPARED:
            memcpy(job->source_node_name, sender->name, CLUSTER_NAMELEN);
            updateSlotMigrationJobState(job, SLOT_IMPORT_FAILOVER_GRANTED);
            clusterDoBeforeSleep(CLUSTER_TODO_HANDLE_SLOT_MIGRATION);
            return;
        case CLUSTERMSG_SLOT_MIGRATION_STATUS_COMMITTED: {
            clusterNode *owner = clusterLookupNode(reply->owner_id, CLUSTER_NAMELEN);
            if (!owner) return;
            if (areInSameShard(owner, myself)) {
                updateSlotMigrationJobState(job, SLOT_IMPORT_FAILOVER_GRANTED);
                clusterDoBeforeSleep(CLUSTER_TODO_HANDLE_SLOT_MIGRATION);
            } else if (job->source_shard_id[0] != '\0' &&
                       memcmp(owner->shard_id, job->source_shard_id, CLUSTER_NAMELEN) == 0) {
                /* Defensive guard: source shard owning the slots is never a 3rd-shard takeover. */
                return;
            } else {
                enterTargetImportAborting(job, "Slots claimed by third shard (RESOLVE COMMITTED)");
            }
            return;
        }
        case CLUSTERMSG_SLOT_MIGRATION_STATUS_ABORTED:
            enterTargetImportAborting(job, "Source confirmed migration aborted (RESOLVE ABORTED)");
            return;
        case CLUSTERMSG_SLOT_MIGRATION_STATUS_UNKNOWN:
            if (job->client == NULL) {
                enterTargetImportAborting(job, "Source has no PREPARE record for migration (RESOLVE UNKNOWN)");
            }
            return;
        default:
            return;
        }
    }

    /* job->type == SLOT_MIGRATION_EXPORT (S receiving RESOLVE_REPLY):
     * Forward-only after Source PREPARE; only accept COMMITTED from target_shard_id. */
    if (job->target_shard_id[0] != '\0' &&
        memcmp(sender->shard_id, job->target_shard_id, CLUSTER_NAMELEN) != 0) {
        return;
    }

    if (reply->status == CLUSTERMSG_SLOT_MIGRATION_STATUS_COMMITTED) {
        if (job->state != SLOT_EXPORT_PREPARED) return;
        clusterNode *owner = clusterLookupNode(reply->owner_id, CLUSTER_NAMELEN);
        if (!owner || !nodeIsPrimary(owner) || owner == myself || areInSameShard(owner, myself)) return;
        if (job->target_shard_id[0] != '\0' &&
            memcmp(owner->shard_id, job->target_shard_id, CLUSTER_NAMELEN) != 0) {
            return;
        }

        /* Apply ownership update locally before entering source cleanup. */
        if (owner->configEpoch < rep_epoch) owner->configEpoch = rep_epoch;
        if (server.cluster->currentEpoch < rep_epoch) server.cluster->currentEpoch = rep_epoch;
        listIter ri;
        listNode *rn;
        listRewind(job->slot_ranges, &ri);
        while ((rn = listNext(&ri)) != NULL) {
            slotRange *r = rn->value;
            for (int s = r->start_slot; s <= r->end_slot; s++) {
                clusterDelSlot(s);
                clusterAddSlot(owner, s);
                bitmapClearBit(server.cluster->owner_not_claiming_slot, s);
            }
        }
        if (myself->numslots == 0 && server.cluster_allow_replica_migration &&
            clusterShouldDeferFullShardReplicaMigration(owner)) {
            serverLog(LL_NOTICE,
                      "Deferring replica migration to %.40s until durable slot migration cleanup completes.",
                      owner->name);
        }
        enterSourceCommitting(job, false);
    }
}

/* Release job-owned credentials without retaining the password in migration history. */
static void freeSlotMigrationJobAuth(slotMigrationJob *job) {
    sdsfree(job->auth_user);
    job->auth_user = NULL;
    if (job->auth_password) {
        memset(job->auth_password, 0, sdslen(job->auth_password));
        sdsfree(job->auth_password);
        job->auth_password = NULL;
    }
}

/* Reset the client, connection and authentication information associated with the job, leaving
 * the migration related metadata. */
void resetSlotMigrationJob(slotMigrationJob *job) {
    /* Only one of client or conn should be set. */
    serverAssert(!job->client || !job->conn);
    if (job->client) {
        job->client->slot_migration_job = NULL;
        freeClientAsync(job->client);
        job->client = NULL;
    } else if (job->conn) {
        connClose(job->conn);
        job->conn = NULL;
    }

    sdsfree(job->response_buf);
    job->response_buf = NULL;
    freeSlotMigrationJobAuth(job);
}

void freeSlotMigrationJob(void *o) {
    slotMigrationJob *job = o;
    markSlotMigrationIndexDirty();
    resetSlotMigrationJob(job);
    listRelease(job->slot_ranges);
    sdsfree(job->slot_ranges_str);
    sdsfree(job->status_msg);
    sdsfree(job->response_buf);
    sdsfree(job->description);
    zfree(o);
}

void initClusterSlotMigrationJobList(void) {
    server.cluster->slot_migration_jobs = listCreate();
    listSetFreeMethod(server.cluster->slot_migration_jobs,
                      freeSlotMigrationJob);
    markSlotMigrationIndexDirty();
}

/* Convert a slotMigrationJobState enum to a user presentable string. */
const char *slotMigrationJobStateToString(slotMigrationJobState state) {
    switch (state) {
    case SLOT_IMPORT_WAIT_ACK: return "waiting-for-ack";
    case SLOT_IMPORT_RECEIVE_SNAPSHOT: return "receiving-snapshot";
    case SLOT_IMPORT_WAITING_FOR_PAUSED: return "waiting-for-paused";
    case SLOT_IMPORT_FAILOVER_REQUESTED: return "failover-requested";
    case SLOT_IMPORT_PREPARED: return "prepared";
    case SLOT_IMPORT_RECOVERING_PREPARED: return "recovering-prepared";
    case SLOT_IMPORT_ABORTING: return "aborting";
    case SLOT_IMPORT_FAILOVER_GRANTED: return "failover-granted";
    case SLOT_IMPORT_COMMITTING: return "committing";
    case SLOT_IMPORT_FINISHED_CLEANING_UP: return "cleaning-up";
    case SLOT_IMPORT_OCCURRING_ON_PRIMARY: return "occurring-on-primary";
    case SLOT_IMPORT_PREPARED_ON_PRIMARY: return "prepared-on-primary";

    case SLOT_EXPORT_CONNECTING: return "connecting";
    case SLOT_EXPORT_SEND_AUTH: return "sending-auth-command";
    case SLOT_EXPORT_READ_AUTH_RESPONSE: return "reading-auth-response";
    case SLOT_EXPORT_SEND_ESTABLISH: return "sending-establish-command";
    case SLOT_EXPORT_READ_ESTABLISH_RESPONSE:
        return "reading-establish-response";
    case SLOT_EXPORT_WAITING_TO_SNAPSHOT: return "waiting-to-snapshot";
    case SLOT_EXPORT_SNAPSHOTTING: return "snapshotting";
    case SLOT_EXPORT_STREAMING: return "replicating";
    case SLOT_EXPORT_WAITING_TO_PAUSE: return "waiting-to-pause";
    case SLOT_EXPORT_FAILOVER_PAUSED: return "failover-paused";
    case SLOT_EXPORT_PREPARED: return "prepared";
    case SLOT_EXPORT_COMMITTING: return "committing";
    case SLOT_EXPORT_FAILOVER_GRANTED: return "failover-granted";
    case SLOT_EXPORT_PREPARED_ON_PRIMARY: return "prepared-on-primary";

    case SLOT_MIGRATION_JOB_SUCCESS: return "success";
    case SLOT_MIGRATION_JOB_CANCELLED: return "cancelled";
    case SLOT_MIGRATION_JOB_FAILED: return "failed";
    }
    return "unknown";
}

sds generateSlotMigrationJobDescription(slotMigrationJob *job, clusterNode *other_node) {
    char *other_node_name;
    char *other_node_human_name = NULL;
    if (other_node) {
        other_node_name = other_node->name;
        if (other_node->human_nodename && sdslen(other_node->human_nodename) > 0) {
            other_node_human_name = other_node->human_nodename;
        }
    } else {
        other_node_name = "unknown";
    }
    char *job_type_str = job->type == SLOT_MIGRATION_EXPORT ? "export" : "import";
    char *other_node_desc = job->type == SLOT_MIGRATION_EXPORT ? "target_node" : "source_node";
    if (other_node_human_name) {
        return sdscatprintf(sdsempty(),
                            "{name: %.40s, operation: %s, %s_id: %.40s, %s_human_name: %s, slots: %s}",
                            job->name,
                            job_type_str,
                            other_node_desc, other_node_name, other_node_desc,
                            other_node_human_name, job->slot_ranges_str);
    } else {
        return sdscatprintf(sdsempty(),
                            "{name: %.40s, operation: %s, %s_id: %.40s, slots: %s}",
                            job->name,
                            job_type_str,
                            other_node_desc, other_node_name,
                            job->slot_ranges_str);
    }
}

/* Update the provided job to the given state. */
void updateSlotMigrationJobState(slotMigrationJob *job,
                                 slotMigrationJobState state) {
    serverLog(LL_NOTICE,
              "Slot migration %s state transition: %s -> %s",
              job->description,
              slotMigrationJobStateToString(job->state),
              slotMigrationJobStateToString(state));
    job->last_update = server.unixtime;
    bool was_finished = isSlotMigrationJobFinished(job);
    job->state = state;
    if (was_finished != isSlotMigrationJobFinished(job)) {
        markSlotMigrationIndexDirty();
    }
}

void clusterHandleSlotMigrationErrorResponse(slotMigrationJob *job) {
    if (!job || !isSlotMigrationJobInProgress(job) || isDurableHandoverOpenState(job)) {
        return;
    }
    finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED,
                           "Failed to process command during slot migration. "
                           "Check logs for more information");
}

/* Callback triggered when a client with a slot migration client is closed. */
void clusterHandleSlotMigrationClientClose(slotMigrationJob *job) {
    job->client = NULL;
    if (!isSlotMigrationJobInProgress(job) || job->is_tracking_only) {
        return;
    }
    serverLog(LL_NOTICE, "Slot migration %s connection lost", job->description);

    /* Once a durable handover has reached Target or Source PREPARE, ignore
     * socket closure and recover via cluster-bus RESOLVE. */
    if (isDurableHandoverOpenState(job)) {
        job->last_resolve_sent = 0; /* Trigger immediate RESOLVE probe. */
        clusterDoBeforeSleep(CLUSTER_TODO_HANDLE_SLOT_MIGRATION);
        return;
    }

    /* If we have granted failover, the failover may have happened, but we don't
     * know. We keep the slot export around so that we remain paused until we
     * find out about the takeover (or until the pause times out).
     *
     * Otherwise, we can mark it failed. */
    if (job->state != SLOT_EXPORT_FAILOVER_GRANTED) {
        if (job->type == SLOT_MIGRATION_EXPORT) {
            finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED,
                                   "Connection lost to target. Check CLUSTER "
                                   "GETSLOTMIGRATIONS on the target node for "
                                   "more information.");
        } else {
            finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED,
                                   "Connection lost to source. Check CLUSTER "
                                   "GETSLOTMIGRATIONS on the source node for "
                                   "more information.");
        }
    }
    clusterDoBeforeSleep(CLUSTER_TODO_HANDLE_SLOT_MIGRATION);
}

/* Callback triggered when a slot migration client is unable to apply a mutation
 * due to OOM. */
void clusterHandleSlotMigrationClientOOM(slotMigrationJob *job) {
    if (job->type != SLOT_MIGRATION_IMPORT) return;
    if (!isSlotMigrationJobInProgress(job)) {
        return;
    }
    serverLog(LL_WARNING,
              "Slot migration %s failed due to OOM", job->description);
    finishSlotMigrationJob(job, SLOT_MIGRATION_JOB_FAILED,
                           "Ran out of memory (OOM) during slot import");
}

/* Move the given job to the provided terminal state. Any associated connections
 * or clients will be closed, and this function will trigger cleanup if this is
 * an import operation. */
void finishSlotMigrationJob(slotMigrationJob *job,
                            slotMigrationJobState state,
                            char *message) {
    updateSlotMigrationJobStatusMessage(job, message);
    if (job->type == SLOT_MIGRATION_EXPORT) {
        /* If we finish the export, we should not remain paused */
        job->mf_end = 0;
        slotExportTryUnpause();
    }

    /* Imports that are not successful on primaries need to be cleaned up (if
     * they haven't already). The only exception is if we finish a migration
     * during our loading job (e.g. during AOF load): legacy SYNCSLOTS FINISH
     * in the AOF follows key cleanup, while durable SLOT_IMPORT_ABORTING writes
     * FINISH failed before deleting hidden keys and relies on startup/promotion
     * verifyClusterConfigWithData() to purge any leftover keys in unowned slots. */
    bool cleanup_needed = job->type == SLOT_MIGRATION_IMPORT &&
                          nodeIsPrimary(server.cluster->myself) &&
                          job->state != SLOT_IMPORT_FINISHED_CLEANING_UP &&
                          !server.loading &&
                          state != SLOT_MIGRATION_JOB_SUCCESS;
    if (cleanup_needed) {
        /* Defer cleanup until beforeSleep. */
        job->post_cleanup_state = state;
        state = SLOT_IMPORT_FINISHED_CLEANING_UP;
        clusterDoBeforeSleep(CLUSTER_TODO_HANDLE_SLOT_MIGRATION);
    }
    updateSlotMigrationJobState(job, state);
    resetSlotMigrationJob(job);

    if (cleanup_needed) return; /* Wait to do the rest until after cleanup. */

    serverLog(state == SLOT_MIGRATION_JOB_FAILED ? LL_WARNING : LL_NOTICE,
              "Slot migration %s finished. State: %s, Message: %s",
              job->description,
              slotMigrationJobStateToString(state),
              job->status_msg ? job->status_msg : "none");

    if (job->type == SLOT_MIGRATION_IMPORT) {
        clearSlotImportingStateInAllDbs(job);
        if (nodeIsPrimary(server.cluster->myself) && !server.loading) propagateSyncSlotsFinish(job);
    }

    if (job->type == SLOT_MIGRATION_EXPORT) {
        if (state == SLOT_MIGRATION_JOB_SUCCESS) {
            fireModuleSlotMigrationEvent(job, VALKEYMODULE_SUBEVENT_ATOMIC_SLOT_MIGRATION_EXPORT_COMPLETED);
        } else {
            fireModuleSlotMigrationEvent(job, VALKEYMODULE_SUBEVENT_ATOMIC_SLOT_MIGRATION_EXPORT_ABORTED);
        }
    } else {
        if (state == SLOT_MIGRATION_JOB_SUCCESS) {
            fireModuleSlotMigrationEvent(job, VALKEYMODULE_SUBEVENT_ATOMIC_SLOT_MIGRATION_IMPORT_COMPLETED);
        } else {
            fireModuleSlotMigrationEvent(job, VALKEYMODULE_SUBEVENT_ATOMIC_SLOT_MIGRATION_IMPORT_ABORTED);
        }
    }
}

/* Finished means we are completely done with all work and this entry is just
 * a log for tracking purposes. */
bool isSlotMigrationJobFinished(slotMigrationJob *job) {
    return job->state == SLOT_MIGRATION_JOB_SUCCESS ||
           job->state == SLOT_MIGRATION_JOB_CANCELLED ||
           job->state == SLOT_MIGRATION_JOB_FAILED;
}

/* In progress means we are still trying to perform the migration. It is
 * possible that we are not trying to perform the migration, but we are not
 * finished yet, e.g. if we are still pending cleanup. */
bool isSlotMigrationJobInProgress(slotMigrationJob *job) {
    return job->state != SLOT_IMPORT_FINISHED_CLEANING_UP &&
           !isSlotMigrationJobFinished(job);
}

/* Since slotMigrationJob is stored as void* in the client object, this allows
 * other files to determine if a migration is an import or export without
 * knowing the details of the migration job struct. */
bool isImportSlotMigrationJob(slotMigrationJob *job) {
    return job->type == SLOT_MIGRATION_IMPORT;
}

/* Synthesizes a view of ongoing and recently completed imports for an
 * operator. */
void clusterCommandGetSlotMigrations(client *c) {
    listNode *ln;
    listIter li;
    addReplyArrayLen(c, listLength(server.cluster->slot_migration_jobs));
    listRewind(server.cluster->slot_migration_jobs, &li);
    while ((ln = listNext(&li)) != NULL) {
        slotMigrationJob *job = ln->value;
        addReplyMapLen(c, job->is_tracking_only ? 13 : 15);
        addReplyBulkCString(c, "name");
        addReplyBulkCBuffer(c, job->name, CLUSTER_NAMELEN);
        addReplyBulkCString(c, "operation");
        addReplyBulkCString(c, job->type == SLOT_MIGRATION_IMPORT
                                   ? "IMPORT"
                                   : "EXPORT");
        addReplyBulkCString(c, "slot_ranges");
        addReplyBulkCString(c, job->slot_ranges_str);
        if (!job->is_tracking_only) {
            addReplyBulkCString(c, "target_node");
            addReplyBulkCBuffer(c, job->target_node_name, CLUSTER_NAMELEN);
            addReplyBulkCString(c, "source_node");
            addReplyBulkCBuffer(c, job->source_node_name, CLUSTER_NAMELEN);
        }
        addReplyBulkCString(c, "create_time");
        addReplyLongLong(c, job->ctime);
        addReplyBulkCString(c, "last_update_time");
        addReplyLongLong(c, job->last_update);
        addReplyBulkCString(c, "last_ack_time");
        addReplyLongLong(c, job->last_ack);
        addReplyBulkCString(c, "state");
        addReplyBulkCString(c, slotMigrationJobStateToString(job->state));
        addReplyBulkCString(c, "message");
        addReplyBulkCString(c, job->status_msg ? job->status_msg : "");
        addReplyBulkCString(c, "cow_size");
        addReplyLongLong(c, (long long)job->stat_cow_bytes);
        addReplyBulkCString(c, "remaining_repl_size");
        if (job->type == SLOT_MIGRATION_EXPORT && job->client) {
            addReplyLongLong(c, (long long)job->client->reply_bytes);
        } else {
            addReplyLongLong(c, 0);
        }
        addReplyBulkCString(c, "durable_handover");
        addReplyBulkCString(c, job->durable_handover ? "yes" : "no");
        addReplyBulkCString(c, "prepared_since");
        addReplyLongLong(c, job->prepared_since);
        addReplyBulkCString(c, "resolve_attempts");
        addReplyLongLong(c, (long long)job->resolve_attempts);
    }
}


/* Helper function to send a SYNCSLOTS subcommand for the provided job. */
void sendSyncSlotsMessage(slotMigrationJob *job, const char *subcommand) {
    serverAssert(job->client);
    ClientFlags old_flags = job->client->flag;
    if (job->type == SLOT_MIGRATION_IMPORT) {
        /* Since the slot migration import has replies off, we use the pushing
         * flag to bypass this. */
        job->client->flag.pushing = 1;
    }
    addReplyArrayLen(job->client, 3);
    addReplyBulkCString(job->client, "CLUSTER");
    addReplyBulkCString(job->client, "SYNCSLOTS");
    addReplyBulkCString(job->client, subcommand);
    if (!old_flags.pushing) job->client->flag.pushing = 0;
}

/* Cleanup any finished slot migrations when we are over the max log length. */
void clusterCleanupSlotMigrationLog(size_t max_len) {
    if (!server.cluster_enabled || !server.cluster) return;
    listNode *ln;
    listIter li;
    listRewindTail(server.cluster->slot_migration_jobs, &li);
    while (server.cluster->slot_migration_jobs->len > max_len &&
           (ln = listNext(&li)) != NULL) {
        slotMigrationJob *job = ln->value;
        if (isSlotMigrationJobFinished(job)) {
            listDelNode(server.cluster->slot_migration_jobs, ln);
        }
    }
}

/* Returns true if the slot migration is okay to periodically send ACKs, or
 * false otherwise. */
bool canSlotMigrationJobSendAck(slotMigrationJob *job) {
    if (!job->client || isDurableHandoverOpenState(job)) return false;
    return job->state != SLOT_EXPORT_SNAPSHOTTING &&
           job->state != SLOT_IMPORT_WAIT_ACK &&
           job->state != SLOT_EXPORT_CONNECTING &&
           job->state != SLOT_EXPORT_SEND_AUTH &&
           job->state != SLOT_EXPORT_READ_AUTH_RESPONSE &&
           job->state != SLOT_EXPORT_SEND_ESTABLISH &&
           job->state != SLOT_EXPORT_READ_ESTABLISH_RESPONSE &&
           job->state != SLOT_IMPORT_OCCURRING_ON_PRIMARY;
}

/* Cron related tasks run in clusterCron to drive slot migrations. */
void clusterSlotMigrationCron(void) {
    slotMigrationJob *job;
    listNode *ln;
    listIter li;
    listRewind(server.cluster->slot_migration_jobs, &li);
    while ((ln = listNext(&li)) != NULL) {
        job = ln->value;

        /* Note that after granting failover (or entering an open durable
         * handover state), we no longer apply the migration-socket repl_timeout. */
        if (isSlotMigrationJobInProgress(job) &&
            !isDurableHandoverOpenState(job) &&
            job->state != SLOT_EXPORT_FAILOVER_GRANTED &&
            job->state != SLOT_IMPORT_OCCURRING_ON_PRIMARY) {
            serverAssert(job->type == SLOT_MIGRATION_EXPORT || job->client);
            time_t last_interaction = job->type == SLOT_MIGRATION_EXPORT
                                          ? job->last_ack
                                          : job->client->last_interaction;

            if (last_interaction &&
                (server.unixtime - last_interaction > server.repl_timeout)) {
                serverLog(LL_WARNING,
                          "Timing out slot migration %s "
                          "after not receiving ack for too long",
                          job->description);
                finishSlotMigrationJob(
                    job, SLOT_MIGRATION_JOB_FAILED,
                    "Timed out after too long with no interaction");
                continue;
            }
        }

        proceedWithSlotMigration(job);

        if (isSlotMigrationJobInProgress(job) &&
            job->state != SLOT_EXPORT_FAILOVER_GRANTED &&
            canSlotMigrationJobSendAck(job)) {
            bool timer_already_refreshed = (job->type != SLOT_MIGRATION_IMPORT && job->client->flag.pending_write);
            if (!timer_already_refreshed) {
                run_with_period(1000) sendSyncSlotsMessage(job, "ACK");
            }
        }
    }

    clusterCleanupSlotMigrationLog(server.cluster_slot_migration_log_max_len);
    slotExportTryUnpause();
}

void slotExportTryUnpause(void) {
    if (getPausedActionsWithPurpose(PAUSE_DURING_SLOT_MIGRATION) == 0) return;
    listNode *ln;
    listIter li;
    listRewind(server.cluster->slot_migration_jobs, &li);
    while ((ln = listNext(&li)) != NULL) {
        slotMigrationJob *job = ln->value;
        if (job->mf_end) {
            return;
        }
    }
    unpauseActions(PAUSE_DURING_SLOT_MIGRATION);
}

/* Sent by either the target or the source as a liveness check. */
void clusterCommandSyncSlotsAck(client *c) {
    if (!c->slot_migration_job) {
        addReplyError(c,
                      "CLUSTER SYNCSLOTS ACK should only be used by slot "
                      "migration clients");
        return;
    }
    c->slot_migration_job->last_ack = server.unixtime;
    if (c->slot_migration_job->state == SLOT_IMPORT_WAIT_ACK) {
        updateSlotMigrationJobState(c->slot_migration_job,
                                    SLOT_IMPORT_RECEIVE_SNAPSHOT);
    }
}

void clusterCommandSyncSlotsCapa(client *c) {
    UNUSED(c);
    /* As of now there are no supported capa fields. We ignore unknown CAPA
     * fields. */
    return;
}

/* Sent by either the target or the source as a control message for progressing
 * with slot import. */
void clusterCommandSyncSlots(client *c) {
    /* Commands used by primary, replica, and AOF replay */
    if (!strcasecmp(objectGetVal(c->argv[2]), "establish")) {
        /* CLUSTER SYNCSLOTS ESTABLISH <args> */
        clusterCommandSyncSlotsEstablish(c);
        return;
    }
    if (!strcasecmp(objectGetVal(c->argv[2]), "prepare")) {
        /* CLUSTER SYNCSLOTS PREPARE <args> */
        clusterCommandSyncSlotsPrepare(c);
        return;
    }
    if (!strcasecmp(objectGetVal(c->argv[2]), "finish")) {
        /* CLUSTER SYNCSLOTS FINISH <args> */
        clusterCommandSyncSlotsFinish(c);
        return;
    }

    /* Commands only used by primary (ignored on replica) */
    if (c->flag.primary) return;
    if (!strcasecmp(objectGetVal(c->argv[2]), "snapshot-eof")) {
        /* CLUSTER SYNCSLOTS SNAPSHOT-EOF */
        clusterCommandSyncSlotsSnapshotEof(c);
        return;
    }
    if (!strcasecmp(objectGetVal(c->argv[2]), "request-pause")) {
        /* CLUSTER SYNCSLOTS REQUEST-PAUSE */
        clusterCommandSyncSlotsRequestPause(c);
        return;
    }
    if (!strcasecmp(objectGetVal(c->argv[2]), "paused")) {
        /* CLUSTER SYNCSLOTS PAUSED */
        clusterCommandSyncSlotsPaused(c);
        return;
    }
    if (!strcasecmp(objectGetVal(c->argv[2]), "request-failover")) {
        /* CLUSTER SYNCSLOTS REQUEST-FAILOVER */
        clusterCommandSyncSlotsRequestFailover(c);
        return;
    }
    if (!strcasecmp(objectGetVal(c->argv[2]), "failover-granted")) {
        /* CLUSTER SYNCSLOTS FAILOVER-GRANTED */
        clusterCommandSyncSlotsFailoverGranted(c);
        return;
    }
    if (!strcasecmp(objectGetVal(c->argv[2]), "failover-rejected")) {
        /* CLUSTER SYNCSLOTS FAILOVER-REJECTED */
        clusterCommandSyncSlotsFailoverRejected(c);
        return;
    }
    if (!strcasecmp(objectGetVal(c->argv[2]), "ack")) {
        /* CLUSTER SYNCSLOTS ACK */
        clusterCommandSyncSlotsAck(c);
        return;
    }
    if (!strcasecmp(objectGetVal(c->argv[2]), "capa")) {
        /* CLUSTER SYNCSLOTS CAPA <field> [<field>...] */
        clusterCommandSyncSlotsCapa(c);
        return;
    }
    if (c->slot_migration_job &&
        isSlotMigrationJobInProgress(c->slot_migration_job)) {
        serverLog(LL_WARNING, "Received unknown SYNCSLOTS subcommand from "
                              "slot migration %s. Failing the migration.",
                  c->slot_migration_job->description);
        finishSlotMigrationJob(c->slot_migration_job,
                               SLOT_MIGRATION_JOB_FAILED,
                               "Unknown SYNCSLOTS subcommand used");
        return;
    }
    addReplyErrorObject(c, shared.syntaxerr);
}
