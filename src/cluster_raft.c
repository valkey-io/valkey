/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

/* cluster_raft.c — Raft-based cluster bus implementation.
 *
 * All cluster metadata changes (node membership, slot ownership, replication
 * topology) are replicated through a Raft consensus log. The Raft leader is
 * independent of the data primary/replica role.
 *
 * Invariants:
 * - server.cluster->size counts committed voting members. It is initialized
 *   to 0, incremented by NODE_JOIN/ADD_VOTER apply, and decremented by
 *   NODE_FORGET/DEL_VOTER apply when the affected node is a voter. (This is
 *   used for computing the quorum.)
 * - The first log entry referencing any node is its NODE_JOIN. Other
 *   entry types (SLOT_CHANGE, SET_REPLICA_OF, etc.) are only proposed
 *   after the node's NODE_JOIN is in the log.
 * - CLUSTER_NODE_JOINING means "not yet in the raft log" — set on all
 *   nodes (including myself) at creation, cleared on NODE_JOIN apply. It's
 *   never persisted in nodes.conf or sent in snapshots.
 *
 * Constraints:
 * - AE, PRE_VOTE_REQ, and VOTE_REQ are never sent to nodes with CLUSTER_NODE_JOINING.
 *   This prevents AE from arriving before MEET on the same link. Learners receive
 *   AE but are excluded from PRE_VOTE_REQ, VOTE_REQ, and quorum accounting.
 * - Configuration (quorum) takes effect on apply, not on append.
 *   This allows multiple NODE_JOINs in flight simultaneously.
 * - A singleton leader keeps its log empty until it proposes its first
 *   real entry (inviting another node). This prevents log conflicts
 *   when two singletons at the same term merge via MEET.
 *
 * See design-docs/cluster-raft.md for wire protocol and message details.
 */

#include "server.h"
#include "hotkeys.h"
#include "cluster.h"
#include "cluster_migrateslots.h"
#include "cluster_bus.h"
#include "cluster_state.h"
#include "cluster_link.h"
#include "cluster_nodes.h"

#include <arpa/inet.h>
#include <stdbool.h>

/* Result codes for proposal pre-validation and apply-time validation.
 * Used for control flow instead of comparing human-readable error strings. */
typedef enum {
    RAFT_RESULT_OK = 0,          /* Proposal is valid / applied successfully. */
    RAFT_RESULT_STALE_EPOCH,     /* Rejected due to stale shard epoch (retryable). */
    RAFT_RESULT_REJECTED,        /* Rejected for other reasons (terminal). */
    RAFT_RESULT_LEADER_TRANSFER, /* Retry after the leader has changed. */
    RAFT_RESULT_UNCHANGED,       /* Valid, but applying it wouldn't change anything. */
    RAFT_RESULT_RETRY_AFTER,     /* Retry once the index in REJECT is applied, e.g. after an in-flight voter change. */
} RaftProposalResult;

/* Filled in when validating a proposal before appending it. Apply passes NULL. */
typedef struct {
    uint64_t retry_after; /* On STALE_EPOCH or RETRY_AFTER, apply this index before retrying. */
} raftPreValidationInfo;

/* Human-readable error messages returned to clients via callbacks. */
#define GENERIC_PROPOSAL_REJECTION_MSG "proposal rejected by raft leader"
#define STALE_SHARD_EPOCH_REJECTION_MSG "proposal rejected due to stale shard epoch"

/* Wire-protocol tokens used in REJECT proposal between leader -> follower. */
#define REJECT_WIRE_CONFLICT "conflict"       /* Stale shard epoch. Retry after applying the reported index. */
#define REJECT_WIRE_REJECTED "rejected"       /* for any other validation fail. */
#define REJECT_WIRE_TRANSFER "transfer"       /* the leader is handing off leadership first. */
#define REJECT_WIRE_RETRY_AFTER "retry-after" /* retry once the specified index is applied. */

/* Map a RaftProposalResult to a human-readable error string for client replies.
 * Returns NULL for RAFT_RESULT_OK (no error). */
static inline const char *raftProposalResultMsg(RaftProposalResult result) {
    switch (result) {
    case RAFT_RESULT_OK: return NULL;
    case RAFT_RESULT_UNCHANGED: return NULL;
    case RAFT_RESULT_STALE_EPOCH: return STALE_SHARD_EPOCH_REJECTION_MSG;
    case RAFT_RESULT_REJECTED: return GENERIC_PROPOSAL_REJECTION_MSG;
    case RAFT_RESULT_LEADER_TRANSFER: return GENERIC_PROPOSAL_REJECTION_MSG;
    case RAFT_RESULT_RETRY_AFTER: return GENERIC_PROPOSAL_REJECTION_MSG;
    }
    return GENERIC_PROPOSAL_REJECTION_MSG;
}

/* Map a RaftProposalResult to a wire-protocol token for REJECT messages. */
static inline const char *raftProposalResultWireReason(RaftProposalResult result) {
    if (result == RAFT_RESULT_LEADER_TRANSFER) return REJECT_WIRE_TRANSFER;
    if (result == RAFT_RESULT_STALE_EPOCH) return REJECT_WIRE_CONFLICT;
    if (result == RAFT_RESULT_RETRY_AFTER) return REJECT_WIRE_RETRY_AFTER;
    return REJECT_WIRE_REJECTED;
}

/* Parse a wire-protocol REJECT reason token back to a RaftProposalResult. */
static inline RaftProposalResult raftProposalResultFromWire(const char *reason) {
    if (!strcasecmp(reason, REJECT_WIRE_CONFLICT)) return RAFT_RESULT_STALE_EPOCH;
    if (!strcasecmp(reason, REJECT_WIRE_TRANSFER)) return RAFT_RESULT_LEADER_TRANSFER;
    if (!strcasecmp(reason, REJECT_WIRE_RETRY_AFTER)) return RAFT_RESULT_RETRY_AFTER;
    return RAFT_RESULT_REJECTED;
}

/* From module.c */
void moduleCallClusterReceivers(const char *sender_id, uint64_t module_id, uint8_t type, const unsigned char *payload, uint32_t len);

/* Shard epoch dict type, mapping shard_id to epoch. */
static dictType raftShardEpochDictType = {
    .entryGetKey = dictEntryGetKey,
    .hashFunction = dictSdsHash,
    .keyCompare = dictSdsKeyCompare,
    .entryDestructor = dictEntryDestructorSdsKey,
};

/* --------------------------------------------------------------------------
 * Raft log entry types — what gets replicated
 * -------------------------------------------------------------------------- */

enum raftEntryType {
    RAFT_ENTRY_NODE_JOIN = 1,      /* Add a node */
    RAFT_ENTRY_NODE_FORGET = 2,    /* Remove a node */
    RAFT_ENTRY_SLOT_CHANGE = 3,    /* Slot ownership */
    RAFT_ENTRY_SET_REPLICA_OF = 4, /* Replication topology */
    RAFT_ENTRY_FAILOVER = 5,       /* Failover (manual or automatic) */
    RAFT_ENTRY_NODE_INFO = 6,      /* IP, port, hostname, etc. */
    RAFT_ENTRY_NODE_FAIL = 7,      /* Node failure detected */
    RAFT_ENTRY_NODE_RECOVER = 8,   /* Node recovery detected */
    RAFT_ENTRY_ADD_VOTER = 9,      /* Promote learner to voting member */
    RAFT_ENTRY_DEL_VOTER = 10,     /* Demote voting member to learner */
    RAFT_ENTRY_NOOP = 11,          /* No-op (leader term establishment) */
};

typedef struct {
    uint64_t term;
    uint64_t index;
    uint8_t type; /* enum raftEntryType */
    sds data;     /* Space-separated command arguments */
} raftLogEntry;

/* --------------------------------------------------------------------------
 * Raft roles
 * -------------------------------------------------------------------------- */

enum raftRole {
    RAFT_ROLE_JOINER = 0, /* Stepped down singleton waiting to be added to a cluster */
    RAFT_ROLE_LEARNER = 1,
    RAFT_ROLE_FOLLOWER = 2,
    RAFT_ROLE_PRE_CANDIDATE = 3,
    RAFT_ROLE_CANDIDATE = 4,
    RAFT_ROLE_LEADER = 5,
};

/* --------------------------------------------------------------------------
 * Helper types for pending operations
 * -------------------------------------------------------------------------- */

/* A pending proposal tracks a client waiting for a Raft entry to be
 * committed. Stored on the node that originated the proposal. */
typedef struct {
    uint8_t type; /* Expected entry type */
    sds data;     /* Expected entry data (for matching) */
    void *ctx;    /* Client context */
    void (*callback)(void *ctx, const char *error);
    mstime_t ctime;        /* Creation time, for the overall expiry cap */
    mstime_t propose_time; /* Last time it was sent to the leader, for expiry */
    int retries;           /* Remaining retries for stale shard epochs. */
    bool stale_epoch;      /* The retry_after wait is for a shard epoch conflict. */
    uint64_t wait_index;   /* Got UNCHANGED: complete once applied up to this */
    uint64_t min_index;    /* Lowest index our entry can have, see clusterRaftCompleteProposalsOnApply() */
    uint64_t retry_after;  /* Retry once last_applied reaches this index. Zero means no index to wait for. */
    bool invite;           /* NODE_JOIN of a node we invited, see clusterRaftInvitePeer() */

    /* Original arguments for conflict retries. Never retain a clusterNode
     * pointer across an apply, or borrow ranges from the command. */
    char target[CLUSTER_NAMELEN];
    union {
        struct {
            clusterSlotChangeRecheck recheck;
            slotRange *ranges;
            int numranges;
            bool own_slots;
        } slots;
        clusterSetReplicaOfRecheck recheck_replica;
        clusterForgetNodeRecheck recheck_forget;
        struct {
            char shard[CLUSTER_NAMELEN];
            mstime_t deadline;
            long long offset;
        } failover;
    };
} raftPendingProposal;

/* Leader: a proposal that pre-validation found unchanged, waiting until a
 * quorum has acked an AE sent after it arrived (ReadIndex, Raft thesis 6.4),
 * so that no newer leader can have committed anything else. */
typedef struct {
    uint64_t round;                 /* AE round that a quorum must ack */
    uint64_t term;                  /* Our term when it arrived */
    uint8_t type;                   /* Entry type and data, as proposed */
    sds data;                       /* (see above) */
    char proposer[CLUSTER_NAMELEN]; /* Node that forwarded it, all zeros for our own */
} raftPendingRead;

/* A CLUSTER MEET client waiting until the node answers the MEET, has joined
 * or is dropped. */
typedef struct {
    clusterNode *node; /* The handshake node, until HI tells which node it is */
    void *ctx;
    void (*callback)(void *ctx, const char *error);
} raftPendingMeet;

/* CLUSTER RESET handing over our slots, then waiting for our NODE_FORGET. */
typedef struct {
    int hard;
    bool was_replica;
    bool paused;           /* We paused writes for the handover. */
    bool next;             /* Take the next step in beforeSleep. */
    mstime_t failover_end; /* Waiting for a replica to catch up, or 0. */
    bool left;             /* Reset in beforeSleep. */
    bool got_leadership;   /* The other voter handed leadership to us meanwhile. */
    long long repl_offset; /* A replica that has acked this has all our writes. */
    void *ctx;
    void (*callback)(void *ctx, const char *error);
} raftPendingReset;

/* --------------------------------------------------------------------------
 * Protocol-specific state (stored in clusterState.protocol_data)
 * -------------------------------------------------------------------------- */

typedef struct {
    /* Persistent Raft state */
    uint64_t current_term;
    uint64_t last_applied;
    uint64_t snapshot_term;          /* Term of the entry at last_applied */
    char voted_for[CLUSTER_NAMELEN]; /* All zeros = none */
    uint64_t cluster_id;             /* Random ID of the cluster we are in, sent in HELLO and HI. 0 = none */

    /* Volatile Raft state */
    enum raftRole role;
    uint64_t commit_index;
    uint64_t ae_ack_term;         /* Term of the leader we have verified our log against */
    uint64_t ae_ack_index;        /* Last verified log index, for sending in AE_ACK */
    uint64_t ae_round;            /* Leader: AE broadcasts sent, echoed in AE_ACK for ReadIndex */
    uint64_t leader_round;        /* Follower: last AE round received from the leader */
    uint64_t max_unchanged_index; /* Highest index in an UNCHANGED reply we got */

    /* Log */
    raftLogEntry **log;
    uint64_t log_count;
    uint64_t log_alloc;
    uint64_t log_trim_index; /* Index of the last entry trimmed from the log, 0 = none */
    uint64_t log_trim_term;  /* Term of that entry */

    /* Pending proposals waiting for commit. */
    list *pending_proposals; /* list of raftPendingProposal */
    list *pending_reads;     /* Leader: list of raftPendingRead */

    /* Pending MEET callbacks waiting for NODE_JOIN commit. */
    list *pending_meets;  /* CLUSTER MEET commands waiting for OK reply */
    list *deferred_meets; /* MEETs we answer once we're in a multi-member cluster, "<node-id> fresh|cluster" (sds) */

    clusterLink *processing_link; /* Link whose message is being processed, or NULL */

    raftPendingReset *pending_reset; /* CLUSTER RESET leaving the cluster, or NULL */

    /* Deferred work for beforeSleep. */
    unsigned int todo_update_slot_coverage : 1;
    unsigned int todo_connect_nodes : 1;
    unsigned int todo_broadcast_ae : 1;
    unsigned int todo_send_needed_offsets : 1;
    unsigned int todo_retry_proposals : 1;
    unsigned int todo_retry_after : 1; /* A pending proposal has reached its retry_after index. */
    unsigned int todo_schedule_failover : 1;
    unsigned int todo_update_replication : 1;
    unsigned int todo_check_replication_address : 1;
    unsigned int todo_lost_last_slot : 1; /* Our shard lost its last slot, see below */
    unsigned int todo_full_sync : 1;      /* Myself moved to another shard: don't reuse our data. */
    unsigned int todo_persist_log : 1;
    unsigned int todo_save_config : 1;
    unsigned int todo_send_ae_ack : 1;
    unsigned int fresh_cluster : 1; /* In the cluster we created, which no other node has been in. Persisted. */
    unsigned int todo_send_vote_response : 1;
    unsigned int todo_broadcast_vote_request : 1;
    unsigned int slot_change_pending : 1;
    unsigned int in_minority : 1;  /* Stay down until we catch up with the leader. */
    uint64_t persist_log_from;     /* First index to persist in next batch */
    uint64_t last_rewrite_applied; /* last_applied at last full rewrite */

    /* The node that got our shard's last slot, for todo_lost_last_slot. */
    char lost_last_slot_target[CLUSTER_NAMELEN];

    /* NODE_INFO divergence detection. */
    sds my_last_committed_info;
    mstime_t last_node_info_check;

    /* Election */
    int votes_received;
    int pre_votes_received;
    int election_random;                  /* Random draw for the current election timeout */
    mstime_t election_timer_start;        /* Follower or candidate */
    mstime_t last_heartbeat_sent;         /* Leader: last AE broadcast */
    mstime_t last_leader_contact;         /* Last AE or snapshot, or last quorum ACK on step-down */
    mstime_t pre_vote_started;            /* Last time we started a pre-vote round */
    mstime_t last_repl_offsets_broadcast; /* Last REPL_OFFSETS broadcast */

    /* Joiner: we stepped down to join another cluster */
    mstime_t joiner_since;             /* When we became a joiner (for timeout) */
    char waiting_for[CLUSTER_NAMELEN]; /* The node that we expect to add us */
    uint64_t waiting_for_cluster;      /* Its cluster ID */

    /* Leader identity */
    char leader[CLUSTER_NAMELEN]; /* All zeros = unknown */

    /* Leadership transfer in progress, valid while leader in transfer_term */
    char transfer_target[CLUSTER_NAMELEN];
    uint64_t transfer_term;
    mstime_t transfer_deadline; /* 0 = no transfer in progress */
    int transfer_sent;          /* TIMEOUT_NOW was sent, wait for the election */

    /* Manual failover state (on the replica side) */
    mstime_t mf_end;             /* Timeout for manual failover, 0 = not in progress */
    long long mf_primary_offset; /* Primary's offset after pausing, -1 = not received yet */
    void *mf_ctx;                /* blockedAsyncHandle for the CLUSTER FAILOVER client */
    void (*mf_callback)(void *ctx, const char *error);

    /* Automatic failover state (on the replica side) */
    mstime_t failover_time; /* When to propose FAILOVER based on rank, 0 = inactive */

    /* Message stats for CLUSTER INFO */
    long long stats_module_messages_sent;
    long long stats_module_messages_received;
    long long stats_publish_messages_sent;
    long long stats_publish_messages_received;
    uint64_t stats_messages_sent;
    uint64_t stats_messages_received;
    uint64_t stats_bytes_sent;
    uint64_t stats_bytes_received;
    uint64_t stats_pubsub_bytes_sent;
    uint64_t stats_pubsub_bytes_received;
    uint64_t stats_module_bytes_sent;
    uint64_t stats_module_bytes_received;

    /* Shard epoch tracking (per-shard monotonic counter for stale proposal detection). */
    dict *shard_epochs;
} clusterRaftState;

#define RAFT_STATE() ((clusterRaftState *)server.cluster->protocol_data)

/* --------------------------------------------------------------------------
 * Per-node protocol data (stored in clusterNode.protocol_data)
 * -------------------------------------------------------------------------- */

typedef struct {
    uint64_t next_index;                  /* Probing: resend from here. Replicating: first unsent entry */
    uint64_t match_index;                 /* Last entry known to match the follower's log */
    mstime_t last_ack_time;               /* Last time we received AE_ACK from this peer */
    mstime_t last_snapshot_time;          /* Last time we sent INSTALL_SNAPSHOT to this peer */
    uint64_t last_snapshot_index;         /* Last index of that snapshot */
    uint64_t acked_round;                 /* Highest AE round this peer acked, for ReadIndex */
    uint64_t cluster_id;                  /* Its cluster ID, from its HELLO, HI or JOINED */
    unsigned int pending_fail_change : 1; /* NODE_FAIL or NODE_RECOVER in flight */
    unsigned int hi_received : 1;         /* Received HI on the current outbound link */
    unsigned int replicating : 1;         /* Acked an AE: pipeline the next ones */
    unsigned int needs_offsets : 1;       /* Leader: send it the known offsets in beforeSleep */
    unsigned int use_hint : 1;            /* Connect to the hint, not to the committed address */
    int hint_cport;                       /* Cluster port from its HELLO, 0 = no hint */
    char hint_ip[NET_IP_STR_LEN];         /* IP from its HELLO */
} clusterNodeRaftData;

#define RAFT_NODE(n) ((clusterNodeRaftData *)(n)->protocol_data)

static bool nodeIsLearner(clusterNode *n) {
    return n->flags & CLUSTER_NODE_LEARNER;
}
static bool nodeIsVoter(clusterNode *n) {
    return !(n->flags & (CLUSTER_NODE_JOINING | CLUSTER_NODE_LEARNER));
}

/* Set our cluster ID, when we create a cluster or join one. */
static void clusterRaftSetClusterId(uint64_t cluster_id) {
    clusterRaftState *rs = RAFT_STATE();
    if (rs->cluster_id == cluster_id) return;
    rs->cluster_id = cluster_id;
    rs->todo_save_config = 1;
    serverLog(LL_NOTICE, "Cluster ID set to %016llx.", (unsigned long long)cluster_id);
}

/* Set a new random cluster ID, of the fresh cluster we create: on the first
 * start and on CLUSTER RESET. Zero means none, so it is never picked. */
static void clusterRaftNewClusterId(void) {
    uint64_t cluster_id;
    do {
        getRandomBytes((unsigned char *)&cluster_id, sizeof(cluster_id));
    } while (cluster_id == 0);
    RAFT_STATE()->fresh_cluster = 1;
    clusterRaftSetClusterId(cluster_id);
}

/* --------------------------------------------------------------------------
 * Wire format helpers
 * -------------------------------------------------------------------------- */

#define RAFT_HDR_SIZE 8
#define REPL_OFFSETS_BROADCAST_PERIOD_MS 10000
#define RAFT_LOG_REWRITE_THRESHOLD 100
#define PROPOSAL_MAX_RETRIES 10
#define RAFT_TARGET_VOTERS 5
#define RAFT_MAX_VOTER_ZONES 64

/* Monotonic millisecond clock for timeouts and failure detection.
 * Unlike gettimeofday(), this is not affected by system clock adjustments. */
static mstime_t monotonicMs(void) {
    return (mstime_t)(getMonotonicUs() / 1000);
}

/* Start building a message. Reserves space for the binary header and
 * appends the message type as the first text field. */
static sds wireNewMsg(const char *type) {
    sds buf = sdsnewlen(NULL, RAFT_HDR_SIZE);
    memcpy(buf, "RAFT", 4);
    /* totlen patched by wireFinishMsg */
    return sdscatfmt(buf, "%s", type);
}

/* Patch the totlen in the header after the message is fully built. */
static sds wireFinishMsg(sds buf) {
    uint32_t totlen = htonl(sdslen(buf));
    memcpy(buf + 4, &totlen, 4);
    return buf;
}

/* Count messages and bytes for each link, even when a block is shared across peers. */
static void clusterRaftSendBlock(clusterLink *link, clusterMsgSendBlock *block) {
    clusterLinkSendBlock(link, block);
    RAFT_STATE()->stats_messages_sent++;
    RAFT_STATE()->stats_bytes_sent += block->len;
}

/* Send an sds message on a link. Frees the sds. */
static void clusterRaftSendMsg(clusterLink *link, sds msg) {
    if (!link || !link->conn) {
        sdsfree(msg);
        return;
    }
    size_t len = sdslen(msg);
    clusterMsgSendBlock *block = clusterAllocMsgSendBlock(len);
    memcpy(block->data, msg, len);
    sdsfree(msg);
    clusterRaftSendBlock(link, block);
    clusterMsgSendBlockDecrRefCount(block);
}

/* Broadcast to all connected peers, or to our shard's connected peers. */
static int clusterRaftBroadcast(sds msg, bool sharded) {
    size_t msg_len = sdslen(msg);
    clusterMsgSendBlock *block = clusterAllocMsgSendBlock(msg_len);
    memcpy(block->data, msg, msg_len);
    ClusterNodeIterator iter;
    if (sharded) {
        clusterNodeIterInitMyShard(&iter);
    } else {
        clusterNodeIterInitAllNodes(&iter);
    }

    int sent = 0;
    clusterNode *node;
    while ((node = clusterNodeIterNext(&iter)) != NULL) {
        if (node == myself || !node->link) continue;
        clusterRaftSendBlock(node->link, block);
        sent++;
    }
    clusterNodeIterReset(&iter);
    clusterMsgSendBlockDecrRefCount(block);
    return sent;
}

/* Broadcast a single node's replication offset to all connected peers. */
static void clusterRaftBroadcastNodeOffset(clusterNode *node, long long offset) {
    sds msg = wireNewMsg("REPL_OFFSETS");
    msg = sdscatlen(msg, " ", 1);
    msg = sdscatlen(msg, node->name, CLUSTER_NAMELEN);
    msg = sdscatfmt(msg, " %I", offset);
    msg = wireFinishMsg(msg);
    clusterRaftBroadcast(msg, false);
    sdsfree(msg);
}

/* Our replication offset as we report it to other nodes. While a replication
 * update is pending, the replication state may still have the old shard's
 * offset, so use myself->repl_offset, which a move to another shard resets. */
static long long clusterRaftMyReplicationOffset(void) {
    if (RAFT_STATE()->todo_update_replication) return myself->repl_offset;
    return getNodeReplicationOffset(myself);
}

/* Build a REPL_OFFSETS message containing the offsets of all nodes. Leave out
 * the nodes that haven't acked an AE since we became leader: we don't know
 * their offsets yet, and the receiver would overwrite its own.
 * Returns a refcounted send block, or NULL if there's nothing to send.
 * Caller must call clusterMsgSendBlockDecrRefCount when done. */
static clusterMsgSendBlock *clusterRaftBuildAllOffsetsMsg(void) {
    sds msg = wireNewMsg("REPL_OFFSETS");
    int count = 0;
    dictIterator *di = dictGetSafeIterator(server.cluster->nodes);
    dictEntry *de;
    while ((de = dictNext(di)) != NULL) {
        clusterNode *n = dictGetVal(de);
        if (n->flags & CLUSTER_NODE_JOINING) continue;
        if (n != myself && RAFT_NODE(n)->acked_round == 0) continue;
        long long off = (n == myself) ? clusterRaftMyReplicationOffset() : n->repl_offset;
        msg = sdscatlen(msg, " ", 1);
        msg = sdscatlen(msg, n->name, CLUSTER_NAMELEN);
        msg = sdscatfmt(msg, " %I", off);
        count++;
    }
    dictReleaseIterator(di);
    if (count == 0) {
        sdsfree(msg);
        return NULL;
    }
    msg = wireFinishMsg(msg);
    size_t msg_len = sdslen(msg);
    clusterMsgSendBlock *block = clusterAllocMsgSendBlock(msg_len);
    memcpy(block->data, msg, msg_len);
    sdsfree(msg);
    return block;
}

/* Send the known offsets to the nodes that started replicating our log. A
 * restarted or new node knows no offsets, and CLUSTER SLOTS hides replicas
 * with offset 0, so don't let it wait for the periodic broadcast. */
static void clusterRaftSendNeededOffsets(void) {
    clusterMsgSendBlock *block = clusterRaftBuildAllOffsetsMsg();
    if (!block) return;
    dictIterator *di = dictGetSafeIterator(server.cluster->nodes);
    dictEntry *de;
    while ((de = dictNext(di)) != NULL) {
        clusterNode *n = dictGetVal(de);
        clusterNodeRaftData *rd = RAFT_NODE(n);
        if (n == myself || !rd->needs_offsets) continue;
        /* The ACK came on its link to us while ours is down. Keep the flag and
         * send on a later ACK: if it restarts before we reconnect, replicating
         * stays set and nothing else would send them. */
        if (!n->link) continue;
        rd->needs_offsets = 0;
        clusterRaftSendBlock(n->link, block);
    }
    dictReleaseIterator(di);
    clusterMsgSendBlockDecrRefCount(block);
}

/* --------------------------------------------------------------------------
 * Helpers
 * -------------------------------------------------------------------------- */

/* Identity of a quorum-changing transition is (entry type, full payload).
 * SAME uses sdscmp so it matches clusterRaftCompleteProposalsOnApply. */
typedef enum {
    RAFT_QC_NONE = 0, /* No quorum-changing entry in flight. */
    RAFT_QC_SAME,     /* The same transition is already in flight. */
    RAFT_QC_CONFLICT, /* A different transition is in flight. */
} raftQuorumChangeStatus;

static uint64_t clusterGetShardEpoch(const char *shard_id);
static sds raftRebuildProposal(raftPendingProposal *pp, sds *error);
static raftPendingProposal *clusterRaftPropose(sds entry, void *ctx, void (*callback)(void *ctx, const char *error));
static void clusterRaftProposeNodeFail(clusterNode *node);
static void clusterRaftDeferPendingProposals(void);
static void clusterRaftCompleteProposalOnReply(int type, sds data, RaftProposalResult result, uint64_t retry_after);
static void clusterRaftCompleteUnchangedProposals(void);
static bool clusterRaftLeaderStateIsCurrent(void);
static void clusterRaftAddPendingRead(int type, sds data, clusterNode *proposer);
static void clusterRaftProcessPendingReads(void);
static void raftPendingReadFree(void *ptr);
static RaftProposalResult clusterRaftPreValidate(int type, sds data, raftPreValidationInfo *prevalidation);
static void clusterRaftAutoFailoverCallback(void *ctx, const char *error);
static void clusterRaftCancelManualFailover(void);
static void clusterRaftUpdateMyself(int old_flags);
static sds clusterRaftBuildMyNodeInfo(void);
static void clusterRaftBroadcastAppendEntries(void);
static void clusterRaftSendAppendEntries(clusterLink *link, clusterNode *node);
static void clusterRaftSendPreVoteRequest(clusterLink *link, uint64_t term);
static void clusterRaftUnblockMeets(clusterNode *node, const char *error);
static RaftProposalResult clusterRaftApplySlotChange(sds data, raftPreValidationInfo *prevalidation);
static void clusterRaftProcessDeferredMeets(void);
static void clusterRaftUpdateLocalSlotState(int slot, clusterNode *old_owner, clusterNode *new_owner);
static RaftProposalResult clusterRaftApplySetReplica(sds data, raftPreValidationInfo *prevalidation);
static RaftProposalResult clusterRaftApplyFailover(sds data, raftPreValidationInfo *prevalidation);
static RaftProposalResult clusterRaftApplyNodeForget(sds data, raftPreValidationInfo *prevalidation);
static RaftProposalResult clusterRaftApplyAddVoter(sds data, int validate_only);
static RaftProposalResult clusterRaftApplyDelVoter(sds data, int validate_only);
static void raftLogApply(raftLogEntry *e);
static raftLogEntry *raftLogCreate(uint64_t term, uint64_t index, uint8_t type, sds data);
static void raftLogAppend(raftLogEntry *e);
static raftLogEntry *raftLogGet(uint64_t index);
static uint64_t raftLogLastIndex(void);
static uint64_t raftLogTermAt(uint64_t index);
static void raftLogTruncateFrom(uint64_t index);
static void clusterRaftClampMinIndex(uint64_t index);
static int clusterRaftPersistNewLogEntries(uint64_t from);
static uint64_t raftLogLastTerm(void);
static int clusterRaftCanGrantVote(clusterRaftState *rs, uint64_t candidate_last_index, uint64_t candidate_last_term);
static void clusterRaftStartElection(void);
static int clusterRaftRequestLeaderTransfer(void);
static void clusterRaftFinishReset(void);
static void clusterRaftMaybeSendTimeoutNow(void);
static void raftSetVerifiedIndex(uint64_t msg_term, uint64_t verified_index, bool force);
static int clusterRaftLeaderHasFreshQuorum(mstime_t now);
static mstime_t clusterRaftQuorumAckTime(void);
static bool raftEntryAffectsQuorum(int type, sds data);
static raftQuorumChangeStatus clusterRaftQuorumChangeStatus(int type, sds data, uint64_t *same_index);
static uint64_t raftQuorumChangeRetryIndex(void);
static void clusterRaftScheduleRetryAfter(void);
static void clusterRaftReconcileVoters(mstime_t now);

static mstime_t clusterRaftNodeTimeout(void) {
    return max(server.cluster_node_timeout, 1000);
}

/* cluster-node-timeout accepts values up to LLONG_MAX. */
static mstime_t clusterRaftScaledTimeout(mstime_t node_timeout, int factor) {
    return node_timeout > LLONG_MAX / factor ? LLONG_MAX : node_timeout * factor;
}

/* A joiner waits this long to be added before it reverts to singleton
 * leader. It outlasts the proposal cap (5T) so a retried NODE_JOIN can
 * still reach it. */
static mstime_t clusterRaftJoinerTimeout(void) {
    return clusterRaftScaledTimeout(clusterRaftNodeTimeout(), 6);
}

/* Round down to whole cron ticks to fit four heartbeats in the minimum election timeout. */
static mstime_t clusterRaftHeartbeatInterval(mstime_t node_timeout) {
    mstime_t ticks = node_timeout / 8 / CLUSTER_CRON_PERIOD_MS;
    return max(ticks, 1) * CLUSTER_CRON_PERIOD_MS;
}

static void clusterRaftRandomizeElectionTimeout(void) {
    RAFT_STATE()->election_random = rand();
}

static int clusterRaftQuorum(void) {
    return server.cluster->size / 2 + 1;
}

static bool clusterRaftIsSlotChangePending(void) {
    clusterRaftState *rs = RAFT_STATE();
    if (!rs->slot_change_pending && clusterIsAnySlotExportFailoverGranted())
        rs->slot_change_pending = 1;
    return rs->slot_change_pending;
}

static int clusterRaftLogFullyApplied(void) {
    clusterRaftState *rs = RAFT_STATE();
    return rs->last_applied >= raftLogLastIndex();
}

/* Track the protocol hold; the migration code owns the actual write pause.
 * Export timeout or cancellation must not clear an unresolved handoff.
 * Arm only at FAILOVER-GRANTED: earlier pauses cannot be followed by a
 * proposal, and a sibling still snapshotting is not a granted handoff. */
static void clusterRaftSyncSlotChangePending(void) {
    clusterRaftState *rs = RAFT_STATE();
    if (!rs->slot_change_pending && !getPausedActionsWithPurpose(PAUSE_DURING_SLOT_MIGRATION)) return;
    if (!rs->slot_change_pending && clusterIsAnySlotExportFailoverGranted()) rs->slot_change_pending = 1;
    if (!rs->slot_change_pending) return;
    if (!clusterIsAnySlotExportFailoverGranted() && rs->role == RAFT_ROLE_LEADER && clusterRaftLogFullyApplied() &&
        clusterRaftLeaderHasFreshQuorum(monotonicMs())) {
        rs->slot_change_pending = 0;
    }
}

static void clusterRaftOnSlotOwnershipApplied(void) {
    clusterUpdateSlotExportsOnOwnershipChange();
    clusterUpdateSlotImportsOnOwnershipChange();
    if (RAFT_STATE()->slot_change_pending && !clusterIsAnySlotExportFailoverGranted() && clusterRaftLogFullyApplied())
        RAFT_STATE()->slot_change_pending = 0;
}

static void clusterRaftReleaseSlotChangePendingIfCaughtUp(void) {
    clusterRaftState *rs = RAFT_STATE();
    if (!rs->slot_change_pending || clusterIsAnySlotExportFailoverGranted()) return;
    if (!clusterRaftLogFullyApplied()) return;
    rs->slot_change_pending = 0;
}

/* True if there are any nodes other than myself without the JOINING flag. */
static bool clusterRaftHasPeerMembers(void) {
    dictIterator *di = dictGetSafeIterator(server.cluster->nodes);
    dictEntry *de;
    while ((de = dictNext(di)) != NULL) {
        clusterNode *node = dictGetVal(de);
        if (node != myself && !(node->flags & CLUSTER_NODE_JOINING)) {
            dictReleaseIterator(di);
            return true;
        }
    }
    dictReleaseIterator(di);
    return false;
}

static bool clusterRaftIsSingleton(void) {
    return server.cluster->size <= 1 && !clusterRaftHasPeerMembers();
}

/* Removed from our cluster with NODE_FORGET. We still have its cluster ID and
 * log, so we can't join a cluster before CLUSTER RESET: we would never take
 * its cluster ID, since only a node in a fresh cluster does. */
static bool clusterRaftIsForgotten(void) {
    return RAFT_STATE()->role == RAFT_ROLE_LEARNER && clusterRaftIsSingleton();
}

/* True between sending TIMEOUT_NOW and stepping down or giving up. The
 * leader must not append then, or the target may lose the election. */
static bool clusterRaftTransferSent(void) {
    clusterRaftState *rs = RAFT_STATE();
    return rs->transfer_deadline && rs->transfer_sent &&
           rs->role == RAFT_ROLE_LEADER && rs->transfer_term == rs->current_term;
}

/* Step down on higher term / lost quorum.
 * Voters become followers; learners and joiners keep their role. */
static void clusterRaftStepDown(mstime_t now, const char *reason) {
    clusterRaftState *rs = RAFT_STATE();
    enum raftRole old_role = rs->role;
    /* Preserve the last quorum contact across step-down and election retries. */
    if (old_role == RAFT_ROLE_LEADER) rs->last_leader_contact = clusterRaftQuorumAckTime();
    clusterRaftDeferPendingProposals();
    if (rs->role != RAFT_ROLE_LEARNER && rs->role != RAFT_ROLE_JOINER)
        rs->role = RAFT_ROLE_FOLLOWER;
    rs->votes_received = 0;
    memset(rs->leader, 0, CLUSTER_NAMELEN);
    clusterRaftRandomizeElectionTimeout();
    rs->election_timer_start = now;
    rs->todo_save_config = 1;
    if (rs->role != old_role)
        serverLog(LL_NOTICE, "Stepping down: %s.", reason);
}

/* Return non-zero if the leader still has a recently responsive voting
 * quorum based on follower AE_ACK timing. */
static int clusterRaftLeaderHasFreshQuorum(mstime_t now) {
    clusterRaftState *rs = RAFT_STATE();
    if (rs->role != RAFT_ROLE_LEADER || server.cluster->size <= 1) return 1;

    /* Leave one heartbeat interval for ACK latency before the earliest election. */
    mstime_t node_timeout = clusterRaftNodeTimeout();
    mstime_t quorum_timeout = node_timeout / 2 - clusterRaftHeartbeatInterval(node_timeout);
    mstime_t last_ack = clusterRaftQuorumAckTime();
    return last_ack > 0 && now - last_ack < quorum_timeout;
}

/* Clear our log to join another cluster. Its leader's log is authoritative, and
 * indexes in our old log say nothing about it. */
static void clusterRaftResetLog(void) {
    clusterRaftState *rs = RAFT_STATE();
    raftLogTruncateFrom(1);
    rs->last_applied = 0;
    rs->commit_index = 0;
    raftSetVerifiedIndex(rs->current_term, rs->last_applied, true);
    rs->max_unchanged_index = 0;
}

/* Leader steps down to joiner to join another cluster. The caller checks that
 * we're in a fresh cluster, see clusterRaftMaybeTakeClusterId(). */
static void clusterRaftStepDownToJoin(clusterNode *inviter) {
    clusterRaftState *rs = RAFT_STATE();
    memcpy(rs->waiting_for, inviter->name, CLUSTER_NAMELEN);
    rs->waiting_for_cluster = RAFT_NODE(inviter)->cluster_id;
    clusterRaftDeferPendingProposals();
    rs->role = RAFT_ROLE_JOINER;
    rs->joiner_since = monotonicMs();
    memset(rs->leader, 0, CLUSTER_NAMELEN);
    memset(rs->voted_for, 0, CLUSTER_NAMELEN);
    clusterRaftRandomizeElectionTimeout();
    rs->election_timer_start = monotonicMs();
    clusterRaftResetLog();
    /* Like a new node: we're a member again once our NODE_JOIN applies. */
    myself->flags |= CLUSTER_NODE_JOINING;
    server.cluster->size = 0;
}

/* Joiner: true if we expect this node, or another node in its cluster, to add us. */
static bool clusterRaftWaitsFor(clusterNode *node) {
    clusterRaftState *rs = RAFT_STATE();
    /* Once we've taken a cluster ID, no other cluster can add us. */
    if (rs->role != RAFT_ROLE_JOINER || !rs->fresh_cluster) return false;
    return memcmp(rs->waiting_for, node->name, CLUSTER_NAMELEN) == 0 ||
           rs->waiting_for_cluster == RAFT_NODE(node)->cluster_id;
}

/* Set a peer's cluster ID, from its HELLO, HI or JOINED. */
static void clusterRaftSetPeerClusterId(clusterNode *node, const char *id) {
    clusterRaftState *rs = RAFT_STATE();
    RAFT_NODE(node)->cluster_id = strtoull(id, NULL, 16);
    if (memcmp(rs->waiting_for, node->name, CLUSTER_NAMELEN) == 0)
        rs->waiting_for_cluster = RAFT_NODE(node)->cluster_id;
}

/* Propose NODE_JOIN for ourselves. Called once, before the leader appends its
 * first real entry. Ensures the leader's NODE_JOIN is first in the log so
 * followers can look up the leader on apply. */
static void clusterRaftSelfJoin(void) {
    clusterRaftState *rs = RAFT_STATE();
    serverAssert(rs->role == RAFT_ROLE_LEADER && raftLogLastIndex() == 0);

    sds entry = sdsnew("NODE_JOIN ");
    entry = sdscatlen(entry, myself->name, CLUSTER_NAMELEN);
    entry = sdscat(entry, " ");
    entry = clusterNodeAppendAddressString(entry, myself, server.tls_cluster);
    entry = sdscat(entry, " voter");
    clusterRaftPropose(entry, NULL, NULL);
    sdsfree(entry);
}

static sds raftBuildOwnSlots(void) {
    sds slots = sdsempty();
    for (int j = 0; j < CLUSTER_SLOTS; j++) {
        if (server.cluster->slots[j] != myself) continue;
        int start = j;
        while (j + 1 < CLUSTER_SLOTS && server.cluster->slots[j + 1] == myself) j++;
        if (j == start)
            slots = sdscatfmt(slots, " %i", start);
        else
            slots = sdscatfmt(slots, " %i-%i", start, j);
    }
    sds entry = NULL;
    if (sdslen(slots) > 0) {
        entry = sdsnew("SLOT_CHANGE - 0 ");
        entry = sdscatlen(entry, myself->name, CLUSTER_NAMELEN);
        entry = sdscatfmt(entry, " %U%S", (unsigned long long)clusterGetShardEpoch(myself->shard_id), slots);
    }
    sdsfree(slots);
    return entry;
}

/* Propose SLOT_CHANGE for the slots we were assigned when we were a singleton.
 * Called after NODE_JOIN applies, ensuring we are a member when validation
 * runs on the leader. */
static void clusterRaftProposeOwnSlots(void) {
    sds entry = raftBuildOwnSlots();
    if (!entry) return;
    raftPendingProposal *pp = clusterRaftPropose(entry, NULL, NULL);
    if (pp) pp->slots.own_slots = true;
    sdsfree(entry);
}

/* Propose NODE_JOIN if sender is new to the cluster and I'm not new. */
static void clusterRaftInvitePeer(clusterNode *node) {
    clusterRaftState *rs = RAFT_STATE();

    /* Avoid proposing NODE_JOIN for a node that isn't JOINING.
     * Prevents putting a reset node back in the shard it left. */
    if (!(node->flags & CLUSTER_NODE_JOINING)) return;

    /* Avoid duplicate NODE_JOIN in the log. */
    for (uint64_t i = 0; i < rs->log_count; i++) {
        if (rs->log[i]->type == RAFT_ENTRY_NODE_JOIN &&
            sdslen(rs->log[i]->data) >= CLUSTER_NAMELEN &&
            memcmp(rs->log[i]->data, node->name, CLUSTER_NAMELEN) == 0) {
            return;
        }
    }

    sds entry = sdsnew("NODE_JOIN ");
    entry = sdscatlen(entry, node->name, CLUSTER_NAMELEN);
    entry = sdscatlen(entry, " ", 1);
    entry = clusterNodeAppendAddressString(entry, node, server.tls_cluster);
    entry = sdscat(entry, " learner");

    raftPendingProposal *pp = clusterRaftPropose(entry, NULL, NULL);
    if (pp) pp->invite = true;
    sdsfree(entry);
}

/* --------------------------------------------------------------------------
 * HELLO message: HELLO <node-id> <address-string> <cluster-id>
 *
 * The address string uses the nodes.conf format:
 *   ip:port@cport[,hostname][,aux=val]*
 * The cluster ID is 16 hex digits.
 * -------------------------------------------------------------------------- */

/* --------------------------------------------------------------------------
 * Cluster bus greeting messages
 *
 * HELLO <node-id> <address> <cluster-id>
 *   First message on every new outbound connection. Identifies the sender
 *   so the receiver can bind the inbound link, and tells it the sender's
 *   cluster ID. HI, the reply, has the same fields. On MEET-initiated
 *   connections, HELLO is immediately followed by MEET.
 *
 * MEET fresh|cluster
 *   Sent after HELLO on MEET-initiated connections. Declares the sender's
 *   cluster status: fresh for a fresh cluster, which can join another
 *   cluster, see clusterRaftMaybeTakeClusterId(). The receiver decides based
 *   on its own status, see clusterRaftProcessMeet():
 *   - Receiver is in a fresh cluster: steps down, replies ADD_ME.
 *   - Receiver isn't, sender is: replies WELCOME and invites the sender
 *     (proposes NODE_JOIN).
 *   - Neither is: replies MEET_REJECTED.
 *   A joiner replies ADD_ME again to the node or cluster it waits for. It
 *   answers others once it has joined, see clusterRaftProcessDeferredMeets().
 *
 * ADD_ME
 *   Reply to MEET: "I stepped down, please add me to your cluster."
 *   The MEET sender invites the peer.
 *
 * WELCOME
 *   Reply to MEET: "I'll add you to my cluster." The MEET sender steps down
 *   if it's in a fresh cluster. Unblocks the CLUSTER MEET client.
 *
 * JOINED <cluster-id>
 *   Sent on all links when a node takes the cluster ID of the cluster that
 *   added it, since the peers got its old one in HELLO or HI.
 * -------------------------------------------------------------------------- */

/* Send a greeting (HELLO or HI): verb + node-id + address + cluster ID. */
static void clusterRaftSendGreeting(clusterLink *link, const char *verb) {
    sds msg = wireNewMsg(verb);
    msg = sdscatlen(msg, " ", 1);
    msg = sdscatlen(msg, myself->name, CLUSTER_NAMELEN);
    msg = sdscatlen(msg, " ", 1);
    msg = clusterNodeAppendAddressString(msg, myself, server.tls_cluster);
    msg = sdscatprintf(msg, " %016llx", (unsigned long long)RAFT_STATE()->cluster_id);
    msg = wireFinishMsg(msg);
    clusterRaftSendMsg(link, msg);
}

/* Send MEET with fresh|cluster flag. */
static void clusterRaftSendMeet(clusterLink *link) {
    const char *flag = RAFT_STATE()->fresh_cluster ? "fresh" : "cluster";
    sds msg = wireNewMsg("MEET");
    msg = sdscatfmt(msg, " %s", flag);
    msg = wireFinishMsg(msg);
    clusterRaftSendMsg(link, msg);
}

/* Send a bare message (no payload): ADD_ME, WELCOME or MEET_REJECTED. */
static void clusterRaftSendBare(clusterLink *link, const char *verb) {
    sds msg = wireNewMsg(verb);
    msg = wireFinishMsg(msg);
    serverLog(LL_NOTICE, "Sending %s on %s link (conn=%p).", verb,
              link->inbound ? "inbound" : "outbound", (void *)link->conn);
    clusterRaftSendMsg(link, msg);
}

static bool clusterRaftReplicationTargetChanged(const char *ip, int port) {
    return !server.primary_host || strcmp(server.primary_host, ip) != 0 || server.primary_port != port;
}

/* The address in a member's HELLO can be newer than the committed one, or
 * outdated, so we try them in turn until the node answers. */
static void clusterRaftGetNodeConnectAddress(clusterNode *node, char *ip, int *cport) {
    clusterNodeRaftData *rd = RAFT_NODE(node);
    memcpy(ip, rd->use_hint ? rd->hint_ip : node->ip, NET_IP_STR_LEN);
    *cport = rd->use_hint ? rd->hint_cport : node->cport;
}

/* Set the hint from the address string in a HELLO, "ip:port@cport[,...]". */
static int clusterRaftSetAddressHint(clusterNode *node, const char *addr) {
    clusterNodeRaftData *rd = RAFT_NODE(node);
    const char *at = memchr(addr, '@', strcspn(addr, ","));
    if (!at) return C_ERR;
    const char *colon = at;
    while (colon > addr && *colon != ':') colon--;
    size_t iplen = colon - addr;
    long cport;
    if (*colon != ':' || iplen >= sizeof(rd->hint_ip)) return C_ERR;
    if (!string2l(at + 1, strcspn(at + 1, ","), &cport) || cport <= 0 || cport > 65535) return C_ERR;
    memcpy(rd->hint_ip, addr, iplen);
    rd->hint_ip[iplen] = '\0';
    rd->hint_cport = cport;
    rd->use_hint = 1;
    return C_OK;
}

/* Free a node's outbound link if the address we connect to changed, so we
 * reconnect to the new address, like gossip. Then a node's link is always to
 * its current address, and a HI from another node on it means that another
 * node has that address. The link of the message being processed is kept. */
static void clusterRaftNodeAddressUpdated(clusterNode *node, const char *old_ip, int old_cport) {
    clusterNodeRaftData *rd = RAFT_NODE(node);
    char ip[NET_IP_STR_LEN];
    int cport;

    /* The replication port can change independently of the cluster port. */
    if (nodeIsReplica(myself) && myself->replicaof == node) {
        RAFT_STATE()->todo_check_replication_address = 1;
    }

    /* The hint is the committed address now. */
    if (rd->hint_cport == node->cport && strcmp(rd->hint_ip, node->ip) == 0) {
        rd->hint_cport = 0;
        rd->use_hint = 0;
    }

    clusterRaftGetNodeConnectAddress(node, ip, &cport);
    if (!node->link || node->link == RAFT_STATE()->processing_link) return;
    if (cport == old_cport && strcmp(ip, old_ip) == 0) return;
    serverLog(LL_NOTICE, "Address of node %.40s changed to %s:%d, dropping the link.", node->name, ip, cport);
    int use_hint = rd->use_hint;
    freeClusterLink(node->link);
    rd->use_hint = use_hint; /* This wasn't a failed attempt. */
}

static void clusterRaftUpdateNodeAddress(clusterNode *node, char *addr) {
    char old_ip[NET_IP_STR_LEN];
    int old_cport;
    clusterRaftGetNodeConnectAddress(node, old_ip, &old_cport);
    if (clusterNodeParseAddressString(node, addr) == C_OK) clusterRaftNodeAddressUpdated(node, old_ip, old_cport);
}

/* HELLO handler: received on an inbound link. Binds the link to the sender. */
static int clusterRaftProcessHello(clusterLink *link, int argc, sds *argv) {
    if (argc < 4 || sdslen(argv[1]) != CLUSTER_NAMELEN) return 1;
    char *sender_name = argv[1];

    serverLog(LL_DEBUG, "Received HELLO from %.40s.", sender_name);

    /* We connected to ourselves, at an address another node had, e.g. one
     * that we replaced. Don't treat our own link as a peer's. */
    if (memcmp(sender_name, myself->name, CLUSTER_NAMELEN) == 0) {
        serverLog(LL_VERBOSE, "Received HELLO from myself, dropping the link.");
        freeClusterLink(link);
        return 0;
    }

    clusterNode *sender = clusterLookupNode(sender_name, CLUSTER_NAMELEN);
    if (!sender) {
        sender = createClusterNode(sender_name, CLUSTER_NODE_JOINING | CLUSTER_NODE_PRIMARY);
        clusterAddNode(sender);
    }

    /* A member's address, shard etc. come from the log. Its HELLO is only a
     * hint for where to connect. For a node that isn't a member yet, NODE_JOIN
     * is built from its HELLO. */
    char old_ip[NET_IP_STR_LEN];
    int old_cport;
    clusterRaftGetNodeConnectAddress(sender, old_ip, &old_cport);
    char *sender_ip;
    int parsed;
    if (sender->flags & CLUSTER_NODE_JOINING) {
        parsed = clusterNodeParseAddressString(sender, argv[2]);
        sender_ip = sender->ip;
    } else {
        parsed = clusterRaftSetAddressHint(sender, argv[2]);
        sender_ip = RAFT_NODE(sender)->hint_ip;
    }
    if (parsed == C_ERR) {
        serverLog(LL_WARNING, "Bad address in HELLO from %.40s", sender_name);
        return 1;
    }
    if (sender_ip[0] == '\0') {
        connAddrPeerName(link->conn, sender_ip, NET_IP_STR_LEN, NULL);
    }
    clusterRaftNodeAddressUpdated(sender, old_ip, old_cport);

    /* Learn our own IP from the inbound connection if not yet known. */
    if (myself->ip[0] == '\0' && server.cluster_announce_ip == NULL) {
        char ip[NET_IP_STR_LEN];
        if (connAddrSockName(link->conn, ip, sizeof(ip), NULL) != -1 && strcmp(ip, myself->ip)) {
            memcpy(myself->ip, ip, NET_IP_STR_LEN);
            serverLog(LL_NOTICE, "IP address for this node updated to %s", myself->ip);
        }
    }

    /* Associate inbound link with sender. */
    if (sender->inbound_link && sender->inbound_link != link) {
        freeClusterLink(sender->inbound_link);
    }
    if (!link->node) {
        setClusterNodeToInboundClusterLink(sender, link);
    }
    clusterRaftSetPeerClusterId(sender, argv[3]);

    clusterRaftSendGreeting(link, "HI");
    return 1;
}

/* HI handler: received on an outbound link as reply to HELLO.
 * Completes the handshake (renames handshake node to real ID). */
static int clusterRaftProcessHi(clusterLink *link, int argc, sds *argv) {
    if (argc < 4 || sdslen(argv[1]) != CLUSTER_NAMELEN) return 1;
    if (!link->node || link->node->link != link) return 1;
    char *sender_name = argv[1];

    clusterNode *sender = clusterLookupNode(sender_name, CLUSTER_NAMELEN);
    if (nodeInHandshake(link->node)) {
        if (!sender) {
            clusterRenameNode(link->node, sender_name);
            link->node->flags &= ~CLUSTER_NODE_HANDSHAKE;
            clusterNodeParseAddressString(link->node, argv[2]);
            sender = link->node;
        } else if (sender != link->node) {
            clusterNode *handshake = link->node;
            link->node = sender;
            if (sender->link) freeClusterLink(sender->link);
            sender->link = link;
            if ((sender->flags & CLUSTER_NODE_JOINING) && (handshake->flags & CLUSTER_NODE_MEET)) {
                /* The node is reaped by age, which must count from this MEET. */
                sender->flags |= CLUSTER_NODE_MEET;
                sender->ctime = handshake->ctime;
            }
            handshake->link = NULL;
            /* The CLUSTER MEET clients now wait for the node we already knew. */
            listIter li;
            listNode *ln;
            listRewind(RAFT_STATE()->pending_meets, &li);
            while ((ln = listNext(&li)) != NULL) {
                raftPendingMeet *pm = listNodeValue(ln);
                if (pm->node == handshake) pm->node = sender;
            }
            clusterDelNode(handshake);
        }
        serverLog(LL_NOTICE, "Handshake with node %.40s completed.", sender_name);
    } else if (memcmp(link->node->name, sender_name, CLUSTER_NAMELEN) != 0) {
        /* Another node answers at this node's address, e.g. a replacement
         * that reuses its IP without its nodes.conf. Its messages must not
         * count as the old node's, such as its ACKs and votes. The leader
         * fails the old node, unless it has another address to try. */
        clusterNode *node = link->node;
        serverLog(LL_VERBOSE, "Node %.40s answered on the link to %.40s, dropping the link.", sender_name,
                  node->name);
        if (RAFT_STATE()->role == RAFT_ROLE_LEADER && !(node->flags & CLUSTER_NODE_JOINING) && !nodeFailed(node) &&
            !RAFT_NODE(node)->pending_fail_change && !RAFT_NODE(node)->hint_cport) {
            serverLog(LL_NOTICE, "Node %.40s answers at the address of %.40s, proposing NODE_FAIL.", sender_name,
                      node->name);
            clusterRaftProposeNodeFail(node);
        }
        freeClusterLink(link);
        return 0;
    } else if (!RAFT_NODE(link->node)->use_hint) {
        /* It answers at its committed address, so the hint was outdated. */
        RAFT_NODE(link->node)->hint_cport = 0;
    }

    RAFT_NODE(link->node)->hi_received = 1;
    clusterRaftSetPeerClusterId(link->node, argv[3]);
    clusterRaftState *rs = RAFT_STATE();

    /* If we just established a link to the leader and have deferred
     * proposals, trigger retry in the next beforeSleep. */
    if ((rs->role == RAFT_ROLE_FOLLOWER || rs->role == RAFT_ROLE_LEARNER) &&
        listLength(rs->pending_proposals) > 0 &&
        memcmp(link->node->name, rs->leader, CLUSTER_NAMELEN) == 0) {
        rs->todo_retry_proposals = 1;
    }

    /* If we're the leader, send AE immediately to minimize commit latency
     * after a reconnection (especially in 2-node clusters). */
    if (rs->role == RAFT_ROLE_LEADER && !(link->node->flags & CLUSTER_NODE_JOINING)) {
        clusterRaftSendAppendEntries(link, link->node);
    }

    return 1;
}

/* MEET handler: received after HELLO on a MEET-initiated connection.
 * The link is already bound to the sender by the HELLO handler. */
static int clusterRaftProcessMeet(clusterLink *link, int argc, sds *argv) {
    if (argc < 2) return 1;
    if (!link->node) return 1; /* HELLO must come first. */

    clusterNode *sender = link->node;
    const char *flag = argv[1];
    int sender_is_fresh = !strcasecmp(flag, "fresh");

    serverLog(LL_NOTICE, "Received MEET %s from %.40s.", flag, sender->name);

    clusterRaftState *rs = RAFT_STATE();

    if (clusterRaftIsForgotten()) {
        serverLog(LL_WARNING, "Rejecting MEET from %.40s: we were removed from our cluster, CLUSTER RESET first.",
                  sender->name);
        clusterRaftSendBare(link, "MEET_REJECTED forgotten");
    } else if (clusterRaftWaitsFor(sender)) {
        /* It didn't get our answer, or its NODE_JOIN for us expired. Don't
         * extend the joiner timeout, since it may be a joiner that waits for us. */
        serverLog(LL_NOTICE, "Answering repeated MEET from %.40s.", sender->name);
        clusterRaftSendBare(link, "ADD_ME");
    } else if (rs->role == RAFT_ROLE_JOINER) {
        /* Already a joiner (stepped down for another node). Defer until
         * we join a cluster, see clusterRaftProcessDeferredMeets(). */
        sds meet = sdsnewlen(sender->name, CLUSTER_NAMELEN);
        listAddNodeTail(rs->deferred_meets, sdscatfmt(meet, " %s", sender_is_fresh ? "fresh" : "cluster"));
        serverLog(LL_NOTICE, "Deferring MEET from %.40s (waiting to join cluster).", sender->name);
    } else if (!rs->fresh_cluster && !sender_is_fresh && RAFT_NODE(sender)->cluster_id == rs->cluster_id) {
        /* Already in the same cluster, e.g. when CLUSTER MEET is repeated. */
        clusterRaftSendBare(link, "WELCOME");
    } else if (!rs->fresh_cluster && !sender_is_fresh) {
        /* Neither side is in a fresh cluster — reject. Merging clusters is
         * not supported. */
        serverLog(LL_WARNING, "Rejecting MEET from %.40s: both sides are in a cluster.", sender->name);
        clusterRaftSendBare(link, "MEET_REJECTED");
    } else if (!rs->fresh_cluster) {
        /* I'm in a cluster, sender is in a fresh one — reply WELCOME and
         * invite the sender. WELCOME tells the sender to step down. Also
         * if our cluster shrank to just us, since only a fresh cluster
         * joins another cluster, see clusterRaftMaybeTakeClusterId(). */
        clusterRaftSendBare(link, "WELCOME");
        clusterRaftInvitePeer(sender);
    } else {
        /* I'm in a fresh cluster — step down, reply ADD_ME. */
        clusterRaftStepDownToJoin(sender);
        serverLog(LL_NOTICE, "Singleton stepping down on MEET from %.40s.", sender->name);
        clusterRaftSendBare(link, "ADD_ME");
        /* Unblock any pending CLUSTER MEET client — we've stepped down to
         * joiner, so we can't form a competing cluster. */
        clusterRaftUnblockMeets(sender, NULL);
    }

    return 1;
}

/* Answer the MEETs we deferred while we were a joiner, now that we're in a
 * cluster. A node that has disconnected or been removed since is skipped. */
static void clusterRaftProcessDeferredMeets(void) {
    clusterRaftState *rs = RAFT_STATE();
    if (listLength(rs->deferred_meets) == 0 || !clusterRaftHasPeerMembers()) return;
    listIter li;
    listNode *ln;
    listRewind(rs->deferred_meets, &li);
    while ((ln = listNext(&li)) != NULL) {
        sds meet = listNodeValue(ln);
        clusterNode *node = clusterLookupNode(meet, CLUSTER_NAMELEN);
        if (!node || !node->inbound_link) continue;
        if (RAFT_NODE(node)->cluster_id == rs->cluster_id) {
            /* Already in the cluster we joined, e.g. another member that
             * MEETs us too. */
            clusterRaftSendBare(node->inbound_link, "WELCOME");
        } else if (strcmp(meet + CLUSTER_NAMELEN + 1, "fresh")) {
            /* In another cluster, now that we're in one, see
             * clusterRaftProcessMeet(). It doesn't join ours on WELCOME. */
            serverLog(LL_WARNING, "Rejecting deferred MEET from %.40s: both sides are in a cluster.", node->name);
            clusterRaftSendBare(node->inbound_link, "MEET_REJECTED");
        } else {
            clusterRaftSendBare(node->inbound_link, "WELCOME");
            clusterRaftInvitePeer(node);
        }
    }
    listEmpty(rs->deferred_meets);
}

/* ADDME handler: the peer stepped down and wants us to add them. */
static int clusterRaftProcessAddme(clusterLink *link, int argc, sds *argv) {
    UNUSED(argc);
    UNUSED(argv);
    if (!link->node) return 1;

    clusterNode *sender = link->node;
    serverLog(LL_NOTICE, "Received ADDME from %.40s.", sender->name);
    sender->flags &= ~CLUSTER_NODE_MEET;

    /* Unblock CLUSTER MEET client — the peer has stepped down to joiner,
     * so it can't form a competing cluster. */
    clusterRaftUnblockMeets(sender, NULL);

    clusterRaftInvitePeer(sender);
    return 1;
}

/* WELCOME: reply to MEET from a cluster member.
 * The sender will add us — step down to joiner and unblock CLUSTER MEET. */
static int clusterRaftProcessWelcome(clusterLink *link, int argc, sds *argv) {
    UNUSED(argc);
    UNUSED(argv);
    if (!link->node) return 1;

    clusterNode *sender = link->node;
    serverLog(LL_NOTICE, "Received WELCOME from %.40s, stepping down.", sender->name);

    clusterRaftState *rs = RAFT_STATE();
    sender->flags &= ~CLUSTER_NODE_MEET;
    /* Only a fresh cluster joins another cluster, see clusterRaftMaybeTakeClusterId(). */
    if (rs->role == RAFT_ROLE_LEADER && rs->fresh_cluster) {
        clusterRaftStepDownToJoin(sender);
    }

    clusterRaftUnblockMeets(sender, NULL);

    return 1;
}

/* Tell our peers that we took another cluster ID, since they got our old one
 * in our HELLO or HI. Sent before we answer the AE or INSTALL_SNAPSHOT that
 * made us, since AE_ACK is sent in beforeSleep. A link that isn't connected
 * yet sends HELLO with the new ID. */
static void clusterRaftSendJoined(void) {
    dictIterator *di = dictGetSafeIterator(server.cluster->nodes);
    dictEntry *de;
    while ((de = dictNext(di)) != NULL) {
        clusterNode *node = dictGetVal(de);
        if (node == myself) continue;
        clusterLink *links[2] = {node->link, node->inbound_link};
        for (int i = 0; i < 2; i++) {
            if (!links[i] || !links[i]->conn || connGetState(links[i]->conn) != CONN_STATE_CONNECTED) continue;
            sds msg = wireNewMsg("JOINED");
            msg = sdscatprintf(msg, " %016llx", (unsigned long long)RAFT_STATE()->cluster_id);
            clusterRaftSendMsg(links[i], wireFinishMsg(msg));
        }
    }
    dictReleaseIterator(di);
}

/* A node in a fresh cluster, the singleton cluster it created, which no
 * other node has been in, joins the cluster whose leader sends it AE or
 * INSTALL_SNAPSHOT. That cluster has added it: the leader only sends them to the nodes in its
 * log, after HI has confirmed the node ID, and a node only gets into the log
 * through a MEET handshake with it. The node takes the cluster ID from the
 * leader's HELLO or HI and, since terms are counted per cluster, the leader's
 * term, also if ours is higher. A leader steps down first, e.g. when its
 * WELCOME was lost. In any role, the node clears its log, since the cluster's
 * log replaces it.
 *
 * A node that has been in a cluster with other nodes doesn't, so that a
 * cluster that still has it can't take it, e.g. after its own cluster shrank
 * to just itself. It needs CLUSTER RESET first. */
static void clusterRaftMaybeTakeClusterId(clusterLink *link, int argc, sds *argv) {
    clusterRaftState *rs = RAFT_STATE();
    int min_argc;
    if (!strcasecmp(argv[0], "AE")) {
        min_argc = 8;
    } else if (!strcasecmp(argv[0], "INSTALL_SNAPSHOT")) {
        min_argc = 5;
    } else {
        return;
    }
    if (!rs->fresh_cluster || !link->node || argc < min_argc || sdslen(argv[1]) != CLUSTER_NAMELEN) return;
    uint64_t cluster_id = RAFT_NODE(link->node)->cluster_id;
    if (cluster_id == 0 || cluster_id == rs->cluster_id) return;

    serverLog(LL_NOTICE, "Joining the cluster of %.40s, which added us.", argv[1]);
    if (rs->role == RAFT_ROLE_LEADER) {
        clusterRaftStepDownToJoin(link->node);
    } else {
        clusterRaftResetLog();
    }
    rs->fresh_cluster = 0;
    clusterRaftSetClusterId(cluster_id);
    rs->current_term = strtoull(argv[2], NULL, 10);
    memset(rs->voted_for, 0, CLUSTER_NAMELEN);
    rs->snapshot_term = 0; /* We have applied nothing in this cluster. */
    raftSetVerifiedIndex(rs->current_term, 0, true);
    clusterRaftSendJoined();
}

/* JOINED <cluster-id>: the peer took another cluster ID, see clusterRaftSendJoined(). */
static int clusterRaftProcessJoined(clusterLink *link, int argc, sds *argv) {
    if (argc < 2 || !link->node) return 1;
    clusterRaftSetPeerClusterId(link->node, argv[1]);
    return 1;
}

/* MEET_REJECTED [forgotten]: the peer refused to join us, because both sides
 * are already in a cluster, or because it was removed from its cluster.
 * Unblock CLUSTER MEET with an error. */
static int clusterRaftProcessMeetRejected(clusterLink *link, int argc, sds *argv) {
    if (!link->node) return 1;

    clusterNode *sender = link->node;
    const char *error;
    if (argc >= 2 && !strcasecmp(argv[1], "forgotten")) {
        serverLog(LL_WARNING, "MEET rejected by %.40s: it was removed from its cluster.", sender->name);
        error = "The node was removed from its cluster, use CLUSTER RESET on it first";
    } else {
        serverLog(LL_WARNING, "MEET rejected by %.40s: cannot merge two clusters.", sender->name);
        error = "Cannot merge two existing clusters";
    }
    sender->flags &= ~CLUSTER_NODE_MEET;

    clusterRaftUnblockMeets(sender, error);
    return 1;
}


/* --------------------------------------------------------------------------
 * PROPOSE message: PROPOSE <entry-type-name> <data...>
 *
 * Sent by a follower to the leader to propose a log entry.
 * The leader appends it to the Raft log and replicates via AE.
 * The payload after PROPOSE is the same as an AE entry line without
 * the term prefix: "<type-name> <data...>"
 *
 * Examples:
 *   PROPOSE NODE_JOIN <node-id> <address> <learner|voter>
 *   PROPOSE SLOT_CHANGE <source-id-or-dash> <source-epoch> <target-id-or-dash> <target-epoch> <range> [<range> ...]
 * -------------------------------------------------------------------------- */
static int raftEntryTypeByName(const char *name) {
    if (!strcasecmp(name, "NODE_JOIN")) return RAFT_ENTRY_NODE_JOIN;
    if (!strcasecmp(name, "NODE_FORGET")) return RAFT_ENTRY_NODE_FORGET;
    if (!strcasecmp(name, "SLOT_CHANGE")) return RAFT_ENTRY_SLOT_CHANGE;
    if (!strcasecmp(name, "SET_REPLICA_OF")) return RAFT_ENTRY_SET_REPLICA_OF;
    if (!strcasecmp(name, "FAILOVER")) return RAFT_ENTRY_FAILOVER;
    if (!strcasecmp(name, "NODE_INFO")) return RAFT_ENTRY_NODE_INFO;
    if (!strcasecmp(name, "NODE_FAIL")) return RAFT_ENTRY_NODE_FAIL;
    if (!strcasecmp(name, "NODE_RECOVER")) return RAFT_ENTRY_NODE_RECOVER;
    if (!strcasecmp(name, "ADD_VOTER")) return RAFT_ENTRY_ADD_VOTER;
    if (!strcasecmp(name, "DEL_VOTER")) return RAFT_ENTRY_DEL_VOTER;
    if (!strcasecmp(name, "NOOP")) return RAFT_ENTRY_NOOP;
    return -1;
}

static const char *raftEntryTypeName(uint8_t type) {
    switch (type) {
    case RAFT_ENTRY_NODE_JOIN: return "NODE_JOIN";
    case RAFT_ENTRY_NODE_FORGET: return "NODE_FORGET";
    case RAFT_ENTRY_SLOT_CHANGE: return "SLOT_CHANGE";
    case RAFT_ENTRY_SET_REPLICA_OF: return "SET_REPLICA_OF";
    case RAFT_ENTRY_FAILOVER: return "FAILOVER";
    case RAFT_ENTRY_NODE_INFO: return "NODE_INFO";
    case RAFT_ENTRY_NODE_FAIL: return "NODE_FAIL";
    case RAFT_ENTRY_NODE_RECOVER: return "NODE_RECOVER";
    case RAFT_ENTRY_ADD_VOTER: return "ADD_VOTER";
    case RAFT_ENTRY_DEL_VOTER: return "DEL_VOTER";
    case RAFT_ENTRY_NOOP: return "NOOP";
    default: return "UNKNOWN";
    }
}

/* Leader: append a proposal to our log and return its index. Takes ownership
 * of data. If we're a singleton leader with an empty log, our own NODE_JOIN is
 * added first. */
static uint64_t clusterRaftAppendProposal(int type, sds data) {
    if (raftLogLastIndex() == 0 &&
        !(type == RAFT_ENTRY_NODE_JOIN &&
          sdslen(data) >= CLUSTER_NAMELEN &&
          memcmp(data, myself->name, CLUSTER_NAMELEN) == 0)) {
        clusterRaftSelfJoin();
    }
    uint64_t idx = raftLogLastIndex() + 1;
    raftLogAppend(raftLogCreate(RAFT_STATE()->current_term, idx, type, data));
    return idx;
}

/* Propose a log entry. The entry is an sds containing the type name
 * followed by the data, e.g. "NODE_JOIN <id> <addr>" or
 * "SLOT_CHANGE <src-id> <src-epoch> <target-id> <target-epoch> 0-5460". On the leader, it's appended directly
 * to the log. On followers, it's forwarded to the leader. Returns the pending
 * proposal so the caller can attach its arguments, or NULL on rejection. */
static raftPendingProposal *clusterRaftPropose(sds entry, void *ctx, void (*callback)(void *ctx, const char *error)) {
    clusterRaftState *rs = RAFT_STATE();

    /* Parse type from the entry. */
    char *sp = strchr(entry, ' ');
    sds type_str = sp ? sdsnewlen(entry, sp - entry) : sdsdup(entry);
    int type = raftEntryTypeByName(type_str);
    sdsfree(type_str);
    if (type < 0) {
        if (callback) callback(ctx, "invalid entry type");
        return NULL;
    }

    sds data = sp ? sdsnew(sp + 1) : sdsempty();

    uint64_t same_index = 0;
    raftPreValidationInfo prevalidation = {0};
    RaftProposalResult pre_result = RAFT_RESULT_OK;
    if (rs->role == RAFT_ROLE_LEADER && clusterRaftQuorumChangeStatus(type, data, &same_index) != RAFT_QC_SAME) {
        /* Pre-validate on the leader to reject obviously stale/invalid proposals. */
        pre_result = clusterRaftPreValidate(type, data, &prevalidation);
        if (pre_result == RAFT_RESULT_LEADER_TRANSFER && clusterRaftRequestLeaderTransfer()) {
            /* Kept pending, and sent to the new leader. */
        } else if (!prevalidation.retry_after && pre_result != RAFT_RESULT_OK && pre_result != RAFT_RESULT_UNCHANGED) {
            if (callback) callback(ctx, raftProposalResultMsg(pre_result));
            sdsfree(data);
            return NULL;
        }
    }

    /* Track pending proposal for retry on leader change. */
    raftPendingProposal *pp = zcalloc(sizeof(*pp));
    {
        pp->type = type;
        pp->data = sdsdup(data);
        pp->ctx = ctx;
        pp->callback = callback;
        pp->ctime = monotonicMs();
        pp->propose_time = pp->ctime;
        pp->retry_after = prevalidation.retry_after;
        pp->stale_epoch = pre_result == RAFT_RESULT_STALE_EPOCH;
        pp->retries = PROPOSAL_MAX_RETRIES;
        /* The leader can reuse an in-flight quorum change. New entries follow
         * its whole log. On followers they follow everything known to be
         * committed or reported as unchanged. */
        if (rs->role == RAFT_ROLE_LEADER) {
            pp->min_index = same_index ? same_index : raftLogLastIndex() + 1;
        } else {
            pp->min_index = max(rs->commit_index, rs->max_unchanged_index) + 1;
        }
        listAddNodeTail(rs->pending_proposals, pp);
        if (pp->retry_after) clusterRaftScheduleRetryAfter();
    }

    if (rs->role == RAFT_ROLE_LEADER && (clusterRaftTransferSent() || pre_result == RAFT_RESULT_LEADER_TRANSFER)) {
        /* Kept pending, and retried after the transfer. */
        sdsfree(data);
    } else if (pre_result == RAFT_RESULT_UNCHANGED) {
        /* Completed without an entry, once a quorum confirms our leadership. */
        clusterRaftAddPendingRead(type, data, NULL);
        sdsfree(data);
    } else if (rs->role == RAFT_ROLE_LEADER) {
        if (same_index || prevalidation.retry_after) {
            sdsfree(data);
        } else {
            uint64_t idx = clusterRaftAppendProposal(type, data);
            serverLog(LL_NOTICE, "Leader appended %s (index %llu).",
                      raftEntryTypeName(type), (unsigned long long)idx);

            /* Multi-node: replicate to followers. Single-node: commit is
             * deferred to beforeSleep after persistence. */
            if (clusterRaftHasPeerMembers()) {
                rs->todo_broadcast_ae = 1;
            }
        }
    } else {
        sdsfree(data);
        clusterNode *leader = clusterLookupNode(rs->leader, CLUSTER_NAMELEN);
        if (!leader || !leader->link) {
            /* Can't reach leader yet — defer for retry in beforeSleep. */
            rs->todo_retry_proposals = 1;
            rs->todo_connect_nodes = 1;
            serverLog(LL_NOTICE, "PROPOSE deferred: no outbound link to leader.");
            return pp;
        }
        sds msg = wireNewMsg("PROPOSE");
        msg = sdscatlen(msg, " ", 1);
        msg = sdscatlen(msg, entry, sdslen(entry));
        msg = wireFinishMsg(msg);
        clusterRaftSendMsg(leader->link, msg);
    }
    return pp;
}

/* --------------------------------------------------------------------------
 * Shard epoch helpers
 * -------------------------------------------------------------------------- */

static uint64_t clusterGetShardEpoch(const char *shard_id) {
    clusterRaftState *rs = RAFT_STATE();
    sds s = sdsnewlen(shard_id, CLUSTER_NAMELEN);
    dictEntry *de = dictFind(rs->shard_epochs, s);
    sdsfree(s);
    return de ? dictGetUnsignedIntegerVal(de) : 0;
}

static void clusterSetShardEpoch(const char *shard_id, uint64_t epoch) {
    clusterRaftState *rs = RAFT_STATE();
    sds s = sdsnewlen(shard_id, CLUSTER_NAMELEN);
    dictEntry *de = dictAddOrFind(rs->shard_epochs, s);
    if (dictGetKey(de) != s) {
        sdsfree(s);
    }
    dictSetUnsignedIntegerVal(de, epoch);
}

/* Predict this entry's effect on one shard, assuming it passes apply-time validation. */
static uint64_t raftEntryBumpEpochForShard(raftLogEntry *e, const char *shard_id, uint64_t current) {
    if (e->type != RAFT_ENTRY_FAILOVER && e->type != RAFT_ENTRY_SET_REPLICA_OF && e->type != RAFT_ENTRY_NODE_FORGET)
        return current;

    int argc;
    sds *argv = sdssplitlen(e->data, sdslen(e->data), " ", 1, &argc);
    if (!argv) return current;

    sds epoch = NULL;
    switch (e->type) {
    case RAFT_ENTRY_FAILOVER:
        /* <replica> <primary> <shard> <shard-epoch> */
        if (argc == 4 && sdslen(argv[2]) == CLUSTER_NAMELEN && !memcmp(argv[2], shard_id, CLUSTER_NAMELEN))
            epoch = argv[3];
        break;
    case RAFT_ENTRY_SET_REPLICA_OF:
        /* <replica> <source-shard> <source-shard-epoch> <primary> <target-shard> <target-shard-epoch> */
        if (argc == 6) {
            if (sdslen(argv[1]) == CLUSTER_NAMELEN && !memcmp(argv[1], shard_id, CLUSTER_NAMELEN)) epoch = argv[2];
            if (sdslen(argv[4]) == CLUSTER_NAMELEN && !memcmp(argv[4], shard_id, CLUSTER_NAMELEN)) epoch = argv[5];
        }
        break;
    case RAFT_ENTRY_NODE_FORGET:
        /* <node> <shard-epoch> */
        if (argc >= 2) {
            clusterNode *node = clusterLookupNode(argv[0], sdslen(argv[0]));
            if (node && !memcmp(node->shard_id, shard_id, CLUSTER_NAMELEN)) epoch = argv[1];
        }
        break;
    }

    if (epoch) {
        uint64_t carried = strtoull(epoch, NULL, 10);
        if (!current || current == carried) {
            /* FORGET increments the stored shard epoch, including for a new shard. */
            current = (e->type == RAFT_ENTRY_NODE_FORGET ? current : carried) + 1;
        }
    }
    sdsfreesplitres(argv, argc);
    return current;
}

/* On apply, validate only against applied state. On pre-validation, also
 * account for unapplied bumps and report the index that supplied the shard epoch. */
static bool clusterValidateShardEpoch(const char *shard_id, uint64_t epoch, raftPreValidationInfo *prevalidation) {
    if (!shard_id) return true;
    clusterRaftState *rs = RAFT_STATE();
    uint64_t current = clusterGetShardEpoch(shard_id);
    uint64_t index = rs->last_applied;
    if (prevalidation) {
        uint64_t last = raftLogLastIndex();
        for (uint64_t i = rs->last_applied + 1; i <= last; i++) {
            raftLogEntry *e = raftLogGet(i);
            if (!e) continue;
            uint64_t next = raftEntryBumpEpochForShard(e, shard_id, current);
            if (next != current) {
                current = next;
                index = i;
            }
        }
    }
    if (!current || current == epoch) return true;
    if (prevalidation) prevalidation->retry_after = index;
    return false;
}

/* Parsed fields from a SLOT_CHANGE entry's shard epoch data.
 * Format: "<source-id-or-dash> <source-epoch> <target-id-or-dash> <target-epoch> <ranges...>" */
typedef struct {
    clusterNode *target_node;    /* NULL if dash */
    clusterNode *source_node;    /* NULL if dash */
    const char *source_shard_id; /* source_node->shard_id or NULL. */
    const char *target_shard_id; /* target_node->shard_id or NULL. */
    uint64_t source_epoch;
    uint64_t target_epoch;
    int range_start_arg; /* Index in argv where ranges begin (first range element). */
} slotChangeEpochInfo;

/* Look up a member named in a committed log entry. To avoid divergent state,
 * we should only operate on nodes whose state we have confirmed. A JOINING
 * node is skipped prior to NODE_JOIN being committed, as it does not exist in
 * the nodes it has not connected to. */
static clusterNode *clusterRaftLookupMember(const char *name, int length) {
    clusterNode *node = clusterLookupNode(name, length);
    if (node && (node->flags & CLUSTER_NODE_JOINING)) return NULL;
    return node;
}

/* Parse fields from a SLOT_CHANGE entry's split argv.
 * Format: "<source-id-or-dash> <source-epoch> <target-id-or-dash> <target-epoch> <ranges...>"
 * Caller must have verified argc >= 5.
 * Returns true if parsing succeeded, false otherwise. */
static bool parseSlotChangeEpochs(sds *argv, int argc, slotChangeEpochInfo *info) {
    memset(info, 0, sizeof(*info));

    /* argv[0] = source-id-or-dash */
    info->source_node = (sdslen(argv[0]) == CLUSTER_NAMELEN)
                            ? clusterRaftLookupMember(argv[0], CLUSTER_NAMELEN)
                            : NULL;
    /* argv[1] = source-epoch */
    info->source_epoch = strtoull(argv[1], NULL, 10);
    /* argv[2] = target-id-or-dash */
    info->target_node = (sdslen(argv[2]) == CLUSTER_NAMELEN)
                            ? clusterRaftLookupMember(argv[2], CLUSTER_NAMELEN)
                            : NULL;
    /* argv[3] = target-epoch */
    info->target_epoch = strtoull(argv[3], NULL, 10);
    /* argv[4..argc-1] = ranges */
    info->range_start_arg = 4;

    info->source_shard_id = info->source_node ? info->source_node->shard_id : NULL;
    info->target_shard_id = info->target_node ? info->target_node->shard_id : NULL;
    return (argc > 4);
}

/* True if we're the leader and have applied our whole log, so a proposal that
 * wouldn't change our state can be answered without appending it, once a
 * quorum confirms that we're still the leader, see clusterRaftAddPendingRead(). */
static bool clusterRaftLeaderStateIsCurrent(void) {
    clusterRaftState *rs = RAFT_STATE();
    return rs->role == RAFT_ROLE_LEADER && rs->last_applied == raftLogLastIndex() && !clusterRaftTransferSent();
}

/* Pre-validate a proposal on the leader before appending to the log.
 * Returns RAFT_RESULT_UNCHANGED for SLOT_CHANGE, SET_REPLICA_OF and
 * NODE_FORGET that wouldn't change anything, if our state is current. */
static RaftProposalResult clusterRaftPreValidate(int type, sds data, raftPreValidationInfo *prevalidation) {
    RaftProposalResult result = RAFT_RESULT_OK;
    prevalidation->retry_after = 0;
    /* Enforce at most one quorum-changing transition in flight. A different
     * membership transition already in the log is rejected here so it never
     * consumes log space. */
    if (clusterRaftQuorumChangeStatus(type, data, NULL) == RAFT_QC_CONFLICT) {
        prevalidation->retry_after = raftQuorumChangeRetryIndex();
        return RAFT_RESULT_RETRY_AFTER;
    }
    switch (type) {
    case RAFT_ENTRY_FAILOVER:
        result = clusterRaftApplyFailover(data, prevalidation);
        break;
    case RAFT_ENTRY_SET_REPLICA_OF:
        result = clusterRaftApplySetReplica(data, prevalidation);
        break;
    case RAFT_ENTRY_SLOT_CHANGE:
        result = clusterRaftApplySlotChange(data, prevalidation);
        break;
    case RAFT_ENTRY_NODE_FORGET:
        result = clusterRaftApplyNodeForget(data, prevalidation);
        break;
    case RAFT_ENTRY_ADD_VOTER:
        result = clusterRaftApplyAddVoter(data, 1);
        break;
    case RAFT_ENTRY_DEL_VOTER:
        result = clusterRaftApplyDelVoter(data, 1);
        break;
    case RAFT_ENTRY_NODE_FAIL:
        /* The previous leader may retry its failure proposal after we win the election. */
        if (sdslen(data) == CLUSTER_NAMELEN && !memcmp(data, myself->name, CLUSTER_NAMELEN))
            result = RAFT_RESULT_REJECTED;
        break;
    default:
        break;
    }
    /* Only trusted with our state up to date. Otherwise, e.g. for A-B-A where
     * B is appended but not yet applied, the second A would look unchanged. */
    if (result == RAFT_RESULT_UNCHANGED && !clusterRaftLeaderStateIsCurrent()) result = RAFT_RESULT_OK;
    if (result != RAFT_RESULT_OK && result != RAFT_RESULT_LEADER_TRANSFER && result != RAFT_RESULT_UNCHANGED &&
        result != RAFT_RESULT_RETRY_AFTER) {
        serverLog(LL_NOTICE, "Leader pre-validation: rejecting %s proposal (%s). data: %s",
                  raftEntryTypeName(type), raftProposalResultMsg(result), data);
    }
    return result;
}

static uint64_t clusterRaftRejectIndex(uint64_t retry_after) {
    clusterRaftState *rs = RAFT_STATE();
    if (!retry_after) return rs->last_applied;

    /* Until we've applied our election no-op (snapshot_term is the term of the
     * entry at last_applied), a proposer may have applied an inherited entry
     * that we haven't. Have it wait at least for our no-op so we can catch up. */
    if (rs->snapshot_term != rs->current_term) {
        uint64_t last = raftLogLastIndex();
        for (uint64_t i = retry_after; i <= last; i++) {
            if (raftLogTermAt(i) == rs->current_term) return i;
        }
    }
    return retry_after;
}

static int clusterRaftProcessPropose(clusterLink *link, int argc, sds *argv) {
    clusterRaftState *rs = RAFT_STATE();

    /* argv[0]="PROPOSE", argv[1..] is the entry (type + data). */
    if (argc < 2) return 1;
    if (rs->role != RAFT_ROLE_LEADER) return 1;
    /* The proposer still has it pending, and retries after the leader change. */
    if (clusterRaftTransferSent()) return 1;

    /* Reconstruct the entry and parse the type. */
    sds entry = sdsjoinsds(argv + 1, argc - 1, " ", 1);
    int type = raftEntryTypeByName(argv[1]);
    if (type < 0) {
        sdsfree(entry);
        return 1;
    }

    /* Data is everything after the type name. */
    sds data = (argc >= 3) ? sdsjoinsds(argv + 2, argc - 2, " ", 1) : sdsempty();

    /* The follower already has a pending proposal for this entry. Applying
     * the copy that is in the log completes it; REJECT would fail the client
     * before that apply. */
    if (clusterRaftQuorumChangeStatus(type, data, NULL) == RAFT_QC_SAME) {
        sdsfree(data);
        sdsfree(entry);
        return 1;
    }

    /* Pre-validate on the leader to reject stale/invalid proposals. */
    raftPreValidationInfo prevalidation;
    RaftProposalResult pre_result = clusterRaftPreValidate(type, data, &prevalidation);

    /* Nothing to append, once a quorum confirms our leadership. */
    if (pre_result == RAFT_RESULT_UNCHANGED && link && link->node) {
        clusterRaftAddPendingRead(type, data, link->node);
        sdsfree(data);
        sdsfree(entry);
        return 1;
    }
    if (pre_result == RAFT_RESULT_UNCHANGED) pre_result = RAFT_RESULT_OK;

    if (pre_result == RAFT_RESULT_LEADER_TRANSFER && !clusterRaftRequestLeaderTransfer()) {
        serverLog(LL_NOTICE, "Rejecting NODE_FORGET for myself: no eligible voter for leadership transfer.");
        pre_result = RAFT_RESULT_REJECTED;
    }
    if (pre_result != RAFT_RESULT_OK) {
        /* Include the state against which the leader validated the proposal. */
        if (link) {
            uint64_t reject_index = clusterRaftRejectIndex(prevalidation.retry_after);
            sds msg = wireNewMsg("REJECT");
            msg = sdscatfmt(msg, " %s %U ", raftProposalResultWireReason(pre_result),
                            (unsigned long long)reject_index);
            msg = sdscatlen(msg, entry, sdslen(entry));
            msg = wireFinishMsg(msg);
            clusterRaftSendMsg(link, msg);
        }
        sdsfree(data);
        sdsfree(entry);
        return 1;
    }

    uint64_t idx = raftLogLastIndex() + 1;
    raftLogAppend(raftLogCreate(rs->current_term, idx, type, data));
    serverLog(LL_NOTICE, "Leader appended proposed %s (index %llu).",
              raftEntryTypeName(type), (unsigned long long)idx);

    /* Multi-node: replicate to followers. Single-node: commit is
     * deferred to beforeSleep after persistence. */
    if (clusterRaftHasPeerMembers()) {
        rs->todo_broadcast_ae = 1;
    }

    sdsfree(entry);
    return 1;
}

static void raftPendingReadFree(void *ptr) {
    raftPendingRead *r = ptr;
    sdsfree(r->data);
    zfree(r);
}

/* Answer a proposal that pre-validation found unchanged, once a quorum has
 * acked an AE sent after it arrived. This is ReadIndex (Raft thesis 6.4):
 *
 *   "The leader needs to make sure it hasn't been superseded by a newer
 *   leader of which it is unaware. It issues a new round of heartbeats and
 *   waits for their acknowledgments from a majority of the cluster."
 *
 * The thesis doesn't say how to tell which acknowledgments belong to that
 * round. An AE_ACK doesn't refer to a particular AE, since a follower acks
 * once for everything it has processed, so each AE carries the number of
 * broadcasts the leader has made (ae_round) and AE_ACK echoes the last one
 * the follower got. A read registered with round R is confirmed when a
 * quorum has acked R or later, i.e. an AE sent after the read arrived. All
 * reads registered before the next broadcast share its round. */
static void clusterRaftAddPendingRead(int type, sds data, clusterNode *proposer) {
    clusterRaftState *rs = RAFT_STATE();
    raftPendingRead *r = zcalloc(sizeof(*r));
    r->round = rs->ae_round + 1;
    r->term = rs->current_term;
    r->type = type;
    r->data = sdsdup(data);
    if (proposer) memcpy(r->proposer, proposer->name, CLUSTER_NAMELEN);
    listAddNodeTail(rs->pending_reads, r);
    rs->todo_broadcast_ae = 1; /* Resolved in beforeSleep if we're the only voter. */
}

/* Reply to the node that forwarded a proposal, on the link it came from. */
static void clusterRaftReplyProposer(const char *proposer, sds msg) {
    clusterNode *node = clusterLookupNode(proposer, CLUSTER_NAMELEN);
    clusterLink *link = node ? (node->inbound_link ? node->inbound_link : node->link) : NULL;
    if (link) {
        clusterRaftSendMsg(link, msg);
    } else {
        sdsfree(msg);
    }
}

/* Decide a confirmed read again with our current state, which may have
 * changed since it arrived. */
static void clusterRaftResolvePendingRead(raftPendingRead *r) {
    clusterRaftState *rs = RAFT_STATE();
    bool local = r->proposer[0] == '\0';
    raftPreValidationInfo prevalidation;
    RaftProposalResult result = clusterRaftPreValidate(r->type, r->data, &prevalidation);
    if (result == RAFT_RESULT_OK) {
        /* Changed since, so append it after all. */
        uint64_t idx = raftLogLastIndex() + 1;
        raftLogAppend(raftLogCreate(rs->current_term, idx, r->type, sdsdup(r->data)));
        serverLog(LL_NOTICE, "Leader appended proposed %s (index %llu).", raftEntryTypeName(r->type),
                  (unsigned long long)idx);
        if (clusterRaftHasPeerMembers()) rs->todo_broadcast_ae = 1;
    } else if (local) {
        if (result == RAFT_RESULT_UNCHANGED) result = RAFT_RESULT_OK;
        clusterRaftCompleteProposalOnReply(r->type, r->data, result, prevalidation.retry_after);
    } else if (result == RAFT_RESULT_UNCHANGED) {
        sds msg = wireNewMsg("UNCHANGED");
        msg = sdscatfmt(msg, " %U %s %S", (unsigned long long)rs->last_applied, raftEntryTypeName(r->type), r->data);
        clusterRaftReplyProposer(r->proposer, wireFinishMsg(msg));
    } else {
        uint64_t reject_index = clusterRaftRejectIndex(prevalidation.retry_after);
        sds msg = wireNewMsg("REJECT");
        msg = sdscatfmt(msg, " %s %U %s %S", raftProposalResultWireReason(result),
                        (unsigned long long)reject_index, raftEntryTypeName(r->type), r->data);
        clusterRaftReplyProposer(r->proposer, wireFinishMsg(msg));
    }
}

static int compareU64Desc(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x < y) - (x > y);
}

/* Pick the voter whose ACK completes the quorum. The leader counts first
 * for both rounds and timestamps, so only the other voters need sorting. */
static clusterNode *clusterRaftQuorumVoter(int (*compare)(const void *, const void *)) {
    size_t needed = clusterRaftQuorum() - nodeIsVoter(myself);
    if (needed == 0) return myself;

    clusterNode **voters = zmalloc(dictSize(server.cluster->nodes) * sizeof(*voters));
    size_t count = 0;
    dictIterator di;
    dictInitIterator(&di, server.cluster->nodes);
    dictEntry *de;
    while ((de = dictNext(&di)) != NULL) {
        clusterNode *node = dictGetVal(de);
        if (node != myself && nodeIsVoter(node)) voters[count++] = node;
    }
    dictResetIterator(&di);
    qsort(voters, count, sizeof(*voters), compare);
    clusterNode *voter = count >= needed ? voters[needed - 1] : NULL;
    zfree(voters);
    return voter;
}

static int compareAckedRoundDesc(const void *a, const void *b) {
    uint64_t x = RAFT_NODE(*(clusterNode *const *)a)->acked_round;
    uint64_t y = RAFT_NODE(*(clusterNode *const *)b)->acked_round;
    return (x < y) - (x > y);
}

/* The quorum-th highest voter round confirms every read up to that round. */
static uint64_t clusterRaftConfirmedRound(void) {
    clusterNode *voter = clusterRaftQuorumVoter(compareAckedRoundDesc);
    if (voter == myself) return UINT64_MAX;
    return voter ? RAFT_NODE(voter)->acked_round : 0;
}

static int compareAckTimeDesc(const void *a, const void *b) {
    mstime_t x = RAFT_NODE(*(clusterNode *const *)a)->last_ack_time;
    mstime_t y = RAFT_NODE(*(clusterNode *const *)b)->last_ack_time;
    return (x < y) - (x > y);
}

static mstime_t clusterRaftQuorumAckTime(void) {
    clusterNode *voter = clusterRaftQuorumVoter(compareAckTimeDesc);
    if (voter == myself) return monotonicMs();
    return voter ? RAFT_NODE(voter)->last_ack_time : 0;
}

/* Resolve the reads that a quorum has confirmed. If we're no longer the
 * leader, drop them: the proposers retry with the new leader. During a
 * leadership transfer, wait, since resolving a read may append. */
static void clusterRaftProcessPendingReads(void) {
    clusterRaftState *rs = RAFT_STATE();
    if (listLength(rs->pending_reads) == 0) return;
    if (clusterRaftTransferSent()) return;
    bool have_confirmed_round = false;
    uint64_t confirmed_round = 0;
    listIter li;
    listNode *ln;
    listRewind(rs->pending_reads, &li);
    while ((ln = listNext(&li)) != NULL) {
        raftPendingRead *r = listNodeValue(ln);
        if (rs->role != RAFT_ROLE_LEADER || r->term != rs->current_term) {
            listDelNode(rs->pending_reads, ln);
            continue;
        }
        if (!have_confirmed_round) {
            confirmed_round = clusterRaftConfirmedRound();
            have_confirmed_round = true;
        }
        if (r->round > confirmed_round) break;
        listUnlinkNode(rs->pending_reads, ln);
        clusterRaftResolvePendingRead(r);
        raftPendingReadFree(r);
        zfree(ln);
    }
}

static void raftPendingProposalFree(void *ptr) {
    raftPendingProposal *pp = ptr;
    if (pp->type == RAFT_ENTRY_SLOT_CHANGE) zfree(pp->slots.ranges);
    sdsfree(pp->data);
    zfree(pp);
}

static void clusterRaftFinishPendingProposal(listNode *ln, const char *error) {
    raftPendingProposal *pp = listNodeValue(ln);
    if (pp->callback) pp->callback(pp->ctx, error);
    listDelNode(RAFT_STATE()->pending_proposals, ln);
}

/* Complete the proposals the leader answered with UNCHANGED, once we've applied up
 * to the leader's state at that time, so the caller sees the change. */
static void clusterRaftCompleteUnchangedProposals(void) {
    clusterRaftState *rs = RAFT_STATE();
    listIter li;
    listNode *ln;
    listRewind(rs->pending_proposals, &li);
    while ((ln = listNext(&li)) != NULL) {
        raftPendingProposal *pp = listNodeValue(ln);
        if (!pp->wait_index || pp->wait_index > rs->last_applied) continue;
        clusterRaftFinishPendingProposal(ln, NULL);
    }
}

/* UNCHANGED <leader-last-applied> <type> <data...>: the leader didn't append
 * our proposal, because it wouldn't change anything. */
static int clusterRaftProcessUnchanged(clusterLink *link, int argc, sds *argv) {
    if (argc < 3) return 1;
    clusterRaftState *rs = RAFT_STATE();
    if (!link->node || memcmp(link->node->name, rs->leader, CLUSTER_NAMELEN) != 0) return 1;
    uint64_t index = strtoull(argv[1], NULL, 10);
    int type = raftEntryTypeByName(argv[2]);
    if (type < 0 || index == 0) return 1;
    if (index > rs->max_unchanged_index) rs->max_unchanged_index = index;
    sds data = (argc > 3) ? sdsjoinsds(argv + 3, argc - 3, " ", 1) : sdsempty();
    /* Our own NODE_FORGET: we aren't a member anymore, so there is nothing
     * more for us to apply. */
    if (type == RAFT_ENTRY_NODE_FORGET && sdslen(data) >= CLUSTER_NAMELEN &&
        memcmp(data, myself->name, CLUSTER_NAMELEN) == 0 && rs->last_applied > 0)
        index = rs->last_applied;
    listIter li;
    listNode *ln;
    listRewind(rs->pending_proposals, &li);
    while ((ln = listNext(&li)) != NULL) {
        raftPendingProposal *pp = listNodeValue(ln);
        /* A late reply to an earlier identical proposal describes a state
         * before this one was made, like an older entry on apply. */
        if (index + 1 < pp->min_index) continue;
        if (!pp->wait_index && !pp->retry_after && pp->type == type && !sdscmp(pp->data, data)) {
            pp->wait_index = index;
            break;
        }
    }
    sdsfree(data);
    clusterRaftCompleteUnchangedProposals();
    return 1;
}

/* Handle the leader's REJECT for a forwarded PROPOSE. Match the pending
 * proposals and use the reason to decide whether to retry or return an error.
 * Format: "REJECT <reason> <index> <type> <data...>"
 * <reason> is a single word: "conflict" (stale shard epoch), "rejected" (terminal),
 * "retry-after" (retry after applying <index>), etc. */
static int clusterRaftProcessReject(clusterLink *link, int argc, sds *argv) {
    /* argv[0]="REJECT", argv[1]=reason, argv[2]=index, argv[3]=type, argv[4..]=data */
    if (argc < 4) return 1;
    clusterRaftState *rs = RAFT_STATE();
    if (!link->node || memcmp(link->node->name, rs->leader, CLUSTER_NAMELEN) != 0) return 1;

    const char *reason = argv[1];
    uint64_t index = strtoull(argv[2], NULL, 10);
    int type = raftEntryTypeByName(argv[3]);
    if (type < 0) return 1;

    int data_argc = argc - 4;
    sds data = (data_argc > 0) ? sdsjoinsds(argv + 4, data_argc, " ", 1) : sdsempty();

    RaftProposalResult result = raftProposalResultFromWire(reason);

    clusterRaftCompleteProposalOnReply(type, data, result, index);
    sdsfree(data);
    return 1;
}

/* --------------------------------------------------------------------------
 * Raft election and heartbeat
 * -------------------------------------------------------------------------- */

/* Forward declarations for pre-vote handlers. */
static int clusterRaftProcessPreVoteRequest(clusterLink *link, int argc, sds *argv);
static int clusterRaftProcessPreVoteResponse(clusterLink *link, int argc, sds *argv);
static int clusterRaftProcessInstallSnapshot(clusterLink *link, int argc, sds *argv, sds *config_lines, int config_line_count);
static void clusterRaftStartPreVote(void);

/* Defer pending proposals for retry after a leader change. The proposals
 * are idempotent, so retrying is safe. They will be resent to the new
 * leader (or appended locally if we become leader) in the next cron. */
static void clusterRaftDeferPendingProposals(void) {
    clusterRaftState *rs = RAFT_STATE();
    if (listLength(rs->pending_proposals) > 0) {
        rs->todo_retry_proposals = 1;
        serverLog(LL_NOTICE, "Deferring %lu pending proposals for retry.",
                  listLength(rs->pending_proposals));
    }
    /* Note: pending_meets are NOT flushed here. A MEET remains valid
     * across leader changes — the WELCOME will arrive eventually. */
}

/* Step down to follower if we see a higher term. Returns 1 if stepped down. */
static int clusterRaftMaybeStepDown(uint64_t term) {
    clusterRaftState *rs = RAFT_STATE();
    if (term > rs->current_term) {
        rs->current_term = term;
        /* Only a new term clears our vote: we vote at most once per term. */
        memset(rs->voted_for, 0, CLUSTER_NAMELEN);
        clusterRaftStepDown(monotonicMs(), "observed higher term");
        return 1;
    }
    return 0;
}

static int clusterRaftIsVotedForNone(void) {
    char zero[CLUSTER_NAMELEN] = {0};
    return memcmp(RAFT_STATE()->voted_for, zero, CLUSTER_NAMELEN) == 0;
}

static bool clusterRaftCanTransferTo(clusterNode *node) {
    if (!node || node == myself || !nodeIsVoter(node) || nodeInHandshake(node)) return false;
    if (nodeFailed(node) || node->voter_policy == CLUSTER_VOTER_NO) return false;
    return node->link && RAFT_NODE(node)->hi_received;
}

/* Return the eligible voter with the highest match_index, or NULL. */
static clusterNode *clusterRaftSelectTransferTarget(void) {
    clusterNode *best = NULL;
    uint64_t best_match = 0;
    dictIterator *di = dictGetSafeIterator(server.cluster->nodes);
    dictEntry *de;
    while ((de = dictNext(di)) != NULL) {
        clusterNode *node = dictGetVal(de);
        if (!clusterRaftCanTransferTo(node)) continue;
        uint64_t mi = RAFT_NODE(node)->match_index;
        if (!best || mi > best_match) {
            best = node;
            best_match = mi;
        }
    }
    dictReleaseIterator(di);
    return best;
}

/* Hand off leadership to the best voter. Returns 0 if there is none. */
static int clusterRaftRequestLeaderTransfer(void) {
    clusterRaftState *rs = RAFT_STATE();
    if (rs->transfer_deadline && rs->transfer_term == rs->current_term) return 1;

    clusterNode *best = clusterRaftSelectTransferTarget();
    if (!best) return 0;

    memcpy(rs->transfer_target, best->name, CLUSTER_NAMELEN);
    rs->transfer_term = rs->current_term;
    rs->transfer_deadline = monotonicMs() + server.cluster_node_timeout;
    rs->transfer_sent = 0;
    clusterRaftMaybeSendTimeoutNow();
    if (rs->transfer_deadline && !rs->transfer_sent) {
        serverLog(LL_NOTICE, "Leadership transfer: waiting for %.40s to catch up (match index %llu, last index %llu).",
                  best->name, (unsigned long long)RAFT_NODE(best)->match_index,
                  (unsigned long long)raftLogLastIndex());
        rs->todo_broadcast_ae = 1;
    }
    return 1;
}

/* The target skips pre-vote on TIMEOUT_NOW, so it must have our whole log. */
static void clusterRaftMaybeSendTimeoutNow(void) {
    clusterRaftState *rs = RAFT_STATE();
    if (!rs->transfer_deadline || rs->transfer_sent) return;
    if (rs->role != RAFT_ROLE_LEADER || rs->transfer_term != rs->current_term) {
        rs->transfer_deadline = 0;
        return;
    }

    clusterNode *target = clusterLookupNode(rs->transfer_target, CLUSTER_NAMELEN);
    if (!clusterRaftCanTransferTo(target)) {
        serverLog(LL_NOTICE, "Leadership transfer aborted: target %.40s is no longer eligible.",
                  rs->transfer_target);
        rs->transfer_deadline = 0;
        return;
    }
    if (RAFT_NODE(target)->match_index < raftLogLastIndex()) return;

    /* A newly promoted voter must apply its ADD_VOTER before it receives TIMEOUT_NOW. */
    clusterRaftSendAppendEntries(target->link, target);
    sds msg = wireNewMsg("TIMEOUT_NOW");
    msg = sdscatfmt(msg, " %U", (unsigned long long)rs->current_term);
    msg = wireFinishMsg(msg);
    clusterRaftSendMsg(target->link, msg);
    serverLog(LL_NOTICE, "Leadership transfer: sent TIMEOUT_NOW to %.40s.", target->name);
    rs->transfer_sent = 1;
}

/* --------------------------------------------------------------------------
 * Raft log helpers
 * -------------------------------------------------------------------------- */

static raftLogEntry *raftLogCreate(uint64_t term, uint64_t index, uint8_t type, sds data) {
    raftLogEntry *e = zmalloc(sizeof(*e));
    e->term = term;
    e->index = index;
    e->type = type;
    e->data = data;
    return e;
}

static void raftLogFree(raftLogEntry *e) {
    sdsfree(e->data);
    zfree(e);
}

static void raftLogAppend(raftLogEntry *e) {
    clusterRaftState *rs = RAFT_STATE();
    if (rs->log_count == rs->log_alloc) {
        rs->log_alloc = rs->log_alloc ? rs->log_alloc * 2 : 16;
        rs->log = zrealloc(rs->log, rs->log_alloc * sizeof(raftLogEntry *));
    }
    rs->log[rs->log_count++] = e;
    /* Schedule persistence in next beforeSleep. */
    if (!rs->todo_persist_log) {
        rs->todo_persist_log = 1;
        rs->persist_log_from = e->index;
    }
}

/* O(1) lookup by index. Returns NULL if out of range. Indices start at 1. */
static raftLogEntry *raftLogGet(uint64_t index) {
    clusterRaftState *rs = RAFT_STATE();
    if (rs->log_count == 0 || index == 0 || index > raftLogLastIndex()) return NULL;
    uint64_t base = rs->log[0]->index;
    if (index < base || index - base >= rs->log_count) return NULL;
    raftLogEntry *e = rs->log[index - base];
    return e->index == index ? e : NULL;
}

/* The log has no entries from index on, so a pending proposal's own entry
 * can be appended there, even if its min_index counted entries we had. */
static void clusterRaftClampMinIndex(uint64_t index) {
    clusterRaftState *rs = RAFT_STATE();
    if (!rs->pending_proposals) return;
    listIter li;
    listNode *ln;
    listRewind(rs->pending_proposals, &li);
    while ((ln = listNext(&li)) != NULL) {
        raftPendingProposal *pp = listNodeValue(ln);
        if (pp->min_index > index) pp->min_index = index;
    }
}

/* Truncate the log from the given index onwards (inclusive). */
static void raftLogTruncateFrom(uint64_t index) {
    clusterRaftState *rs = RAFT_STATE();
    while (rs->log_count > 0 && rs->log[rs->log_count - 1]->index >= index) {
        raftLogFree(rs->log[--rs->log_count]);
    }
    clusterRaftClampMinIndex(index);
    /* Truncated entries may already be on disk; a full rewrite is needed
     * to remove them. */
    rs->todo_save_config = 1;
}

/* Trim applied entries from the front of the log. Called after applying
 * entries; trims only when the number of applied entries in the log exceeds
 * twice the keep threshold, so trimming happens in infrequent batches. */
#define RAFT_LOG_TRIM_KEEP 64
static void raftLogTrimApplied(void) {
    clusterRaftState *rs = RAFT_STATE();
    if (rs->log_count == 0) return;
    uint64_t base = rs->log[0]->index;
    if (rs->last_applied < base) return;
    uint64_t applied_in_log = rs->last_applied - base + 1;
    if (applied_in_log <= RAFT_LOG_TRIM_KEEP * 2) return;
    uint64_t trim_count = applied_in_log - RAFT_LOG_TRIM_KEEP;
    rs->log_trim_index = rs->log[trim_count - 1]->index;
    rs->log_trim_term = rs->log[trim_count - 1]->term;
    for (uint64_t i = 0; i < trim_count; i++) {
        raftLogFree(rs->log[i]);
    }
    rs->log_count -= trim_count;
    memmove(rs->log, rs->log + trim_count, rs->log_count * sizeof(raftLogEntry *));
}

static uint64_t raftLogLastIndex(void) {
    clusterRaftState *rs = RAFT_STATE();
    return rs->log_count > 0 ? rs->log[rs->log_count - 1]->index : rs->last_applied;
}

static uint64_t raftLogLastTerm(void) {
    clusterRaftState *rs = RAFT_STATE();
    return rs->log_count > 0 ? rs->log[rs->log_count - 1]->term : rs->snapshot_term;
}

static uint64_t raftLogTermAt(uint64_t index) {
    raftLogEntry *e = raftLogGet(index);
    if (e) return e->term;
    /* Entry not in log — if it's at the snapshot boundary, use snapshot_term. */
    clusterRaftState *rs = RAFT_STATE();
    if (index == rs->last_applied) return rs->snapshot_term;
    if (index == rs->log_trim_index) return rs->log_trim_term;
    return 0;
}

/* Reset the optional fields of a node's address string, so that the ones
 * missing from the next address string we load end up cleared. */
static void clusterRaftClearOptionalNodeInfo(clusterNode *node) {
    node->announce_client_tcp_port = 0;
    node->announce_client_tls_port = 0;
    sdsclear(node->hostname);
    sdsclear(node->human_nodename);
    sdsclear(node->announce_client_ipv4);
    sdsclear(node->announce_client_ipv6);
    sdsclear(node->availability_zone);
    node->replica_priority = 0;
    node->voter_policy = CLUSTER_VOTER_AUTO;
}

/* True if the entry changes the voting set (server.cluster->size). Safe on
 * malformed/too-short data: never reads past the buffer. */
static bool raftEntryAffectsQuorum(int type, sds data) {
    if (sdslen(data) < CLUSTER_NAMELEN) return false;

    switch (type) {
    case RAFT_ENTRY_ADD_VOTER:
    case RAFT_ENTRY_DEL_VOTER:
        return true;
    case RAFT_ENTRY_NODE_JOIN: {
        /* data: "<node-id> <address> <learner|voter>" */
        int argc;
        sds *argv = sdssplitlen(data, sdslen(data), " ", 1, &argc);
        bool changes = (argv && argc >= 3 && !strcasecmp(argv[2], "voter"));
        if (argv) sdsfreesplitres(argv, argc);
        return changes;
    }
    case RAFT_ENTRY_NODE_FORGET: {
        clusterNode *node = clusterLookupNode(data, CLUSTER_NAMELEN);
        return node != NULL && nodeIsVoter(node);
    }
    default:
        return false;
    }
}

/* Classify the in-flight (appended but not yet applied) quorum-changing
 * entries relative to a candidate transition. Scans (last_applied,
 * raftLogLastIndex()] once. Returns:
 *   RAFT_QC_NONE     — no quorum-changing entry in flight.
 *   RAFT_QC_SAME     — the identical type and payload are in flight. If
 *                      supplied, same_index receives the first matching index.
 *   RAFT_QC_CONFLICT — a different transition is in flight. */
static raftQuorumChangeStatus clusterRaftQuorumChangeStatus(int type, sds data, uint64_t *same_index) {
    if (!raftEntryAffectsQuorum(type, data)) return RAFT_QC_NONE;

    clusterRaftState *rs = RAFT_STATE();
    uint64_t match = 0;
    for (uint64_t idx = rs->last_applied + 1; idx <= raftLogLastIndex(); idx++) {
        raftLogEntry *e = raftLogGet(idx);
        if (!e || !raftEntryAffectsQuorum(e->type, e->data)) continue;
        if (e->type != type || sdscmp(e->data, data) != 0) return RAFT_QC_CONFLICT;
        if (!match) match = idx;
    }
    if (!match) return RAFT_QC_NONE;
    if (same_index) *same_index = match;
    return RAFT_QC_SAME;
}

/* Latest unapplied quorum-changing log index, or 0 if none. */
static uint64_t raftInFlightQuorumChangeIndex(void) {
    clusterRaftState *rs = RAFT_STATE();
    uint64_t last = 0;
    for (uint64_t idx = rs->last_applied + 1; idx <= raftLogLastIndex(); idx++) {
        raftLogEntry *e = raftLogGet(idx);
        if (e && raftEntryAffectsQuorum(e->type, e->data)) last = e->index;
    }
    return last;
}

/* Fall back to last_applied, reserving zero for proposals with no retry_after. */
static uint64_t raftQuorumChangeRetryIndex(void) {
    uint64_t index = raftInFlightQuorumChangeIndex();
    if (index) return index;
    clusterRaftState *rs = RAFT_STATE();
    return rs->last_applied ? rs->last_applied : 1;
}

/* Retry proposals whose retry_after is now applied, from beforeSleep. */
static void clusterRaftScheduleRetryAfter(void) {
    clusterRaftState *rs = RAFT_STATE();
    listIter li;
    listNode *ln;
    listRewind(rs->pending_proposals, &li);
    while ((ln = listNext(&li)) != NULL) {
        raftPendingProposal *pp = listNodeValue(ln);
        if (pp->retry_after && rs->last_applied >= pp->retry_after) {
            rs->todo_retry_after = 1;
            return;
        }
    }
}

/* Complete a pending proposal with its result, or make it wait for retry_after. */
static void clusterRaftResolvePendingProposal(listNode *ln, RaftProposalResult result, uint64_t retry_after) {
    clusterRaftState *rs = RAFT_STATE();
    raftPendingProposal *pp = listNodeValue(ln);
    /* Resent to the new leader by the retry on leader change. */
    if (result == RAFT_RESULT_LEADER_TRANSFER) return;
    if (result == RAFT_RESULT_RETRY_AFTER || result == RAFT_RESULT_STALE_EPOCH) {
        pp->retry_after = retry_after ? retry_after : 1;
        pp->stale_epoch = result == RAFT_RESULT_STALE_EPOCH;
        if (pp->retry_after <= rs->last_applied) rs->todo_retry_after = 1;
    } else {
        clusterRaftFinishPendingProposal(ln, raftProposalResultMsg(result));
    }
}

/* An applied entry completes every identical proposal it isn't older than. */
static void clusterRaftCompleteProposalsOnApply(raftLogEntry *e, RaftProposalResult result) {
    clusterRaftState *rs = RAFT_STATE();
    if (listLength(rs->pending_proposals) == 0) return;

    listIter li;
    listNode *ln;
    listRewind(rs->pending_proposals, &li);
    while ((ln = listNext(&li)) != NULL) {
        raftPendingProposal *pp = listNodeValue(ln);
        if (pp->wait_index || e->index < pp->min_index) continue;
        if (pp->type != e->type || sdscmp(pp->data, e->data)) continue;
        clusterRaftResolvePendingProposal(ln, result, e->index);
    }
}

/* A REJECT or a confirmed local read resolves only the first matching proposal. */
static void clusterRaftCompleteProposalOnReply(int type, sds data, RaftProposalResult result, uint64_t retry_after) {
    listIter li;
    listNode *ln;
    listRewind(RAFT_STATE()->pending_proposals, &li);
    while ((ln = listNext(&li)) != NULL) {
        raftPendingProposal *pp = listNodeValue(ln);
        if (pp->wait_index || pp->retry_after) continue;
        if (pp->type != type || sdscmp(pp->data, data)) continue;
        clusterRaftResolvePendingProposal(ln, result, retry_after);
        return;
    }
}

/* Apply a committed log entry. */
static void raftLogApply(raftLogEntry *e) {
    clusterRaftState *rs = RAFT_STATE();
    RaftProposalResult entry_result = RAFT_RESULT_OK;
    switch (e->type) {
    case RAFT_ENTRY_NODE_JOIN: {
        /* data: "<node-id> <address> <learner|voter>" */
        int argc;
        sds *argv = sdssplitlen(e->data, sdslen(e->data), " ", 1, &argc);
        if (argv && argc >= 3 && sdslen(argv[0]) == CLUSTER_NAMELEN) {
            bool learner;
            if (!strcasecmp(argv[2], "learner")) {
                learner = true;
            } else if (!strcasecmp(argv[2], "voter")) {
                learner = false;
            } else {
                serverLog(LL_WARNING, "NODE_JOIN rejected: unknown membership mode '%s'.", argv[2]);
                sdsfreesplitres(argv, argc);
                break;
            }
            clusterNode *existing = clusterLookupNode(argv[0], CLUSTER_NAMELEN);
            if (!existing) {
                clusterNode *n = createClusterNode(argv[0], CLUSTER_NODE_PRIMARY);
                if (clusterNodeParseAddressString(n, argv[1]) == C_OK) {
                    clusterAddNode(n);
                } else {
                    freeClusterNode(n);
                    sdsfreesplitres(argv, argc);
                    break;
                }
            } else if (existing != myself) {
                /* Update address for existing node. */
                clusterRaftClearOptionalNodeInfo(existing);
                clusterRaftUpdateNodeAddress(existing, argv[1]);
            }
            /* On first official join, clear JOINING and mark voter/learner. */
            clusterNode *joined = existing ? existing : clusterLookupNode(argv[0], CLUSTER_NAMELEN);
            bool first_join = false;
            if (joined && (!existing || (joined->flags & CLUSTER_NODE_JOINING))) {
                first_join = true;
                joined->flags &= ~(CLUSTER_NODE_JOINING | CLUSTER_NODE_MEET);
                /* A node joins as a primary. A node created by our own MEET
                 * handshake has no role yet. */
                if (!(joined->flags & CLUSTER_NODE_REPLICA)) joined->flags |= CLUSTER_NODE_PRIMARY;
                if (learner) {
                    joined->flags |= CLUSTER_NODE_LEARNER;
                } else {
                    joined->flags &= ~CLUSTER_NODE_LEARNER;
                    server.cluster->size++;
                }
                clusterAddNodeToShard(joined->shard_id, joined);
                rs->todo_save_config = 1;
                /* Another node is in our cluster, see clusterRaftMaybeTakeClusterId(). */
                if (joined != myself) rs->fresh_cluster = 0;

                clusterRaftProcessDeferredMeets();
            }
            clearCachedClusterSlotsResponse();
            rs->todo_connect_nodes = 1;
            serverLog(LL_NOTICE, "Applied NODE_JOIN for %.40s addr=%s mode=%s (voters=%d).",
                      argv[0], argc >= 2 ? argv[1] : "?", learner ? "learner" : "voter", server.cluster->size);

            /* Leader: initialize replication state for the new peer. */
            if (rs->role == RAFT_ROLE_LEADER) {
                clusterNode *peer = clusterLookupNode(argv[0], CLUSTER_NAMELEN);
                if (peer && peer != myself) {
                    RAFT_NODE(peer)->next_index = 1;
                    RAFT_NODE(peer)->match_index = 0;
                    RAFT_NODE(peer)->replicating = 0;
                    RAFT_NODE(peer)->last_ack_time = monotonicMs();
                }
            }

            /* Ourselves: keep rs->role aligned with the membership flag above.
             *
             * learner → LEARNER (even if AE already made us FOLLOWER)
             * voter + JOINER → FOLLOWER
             * voter + LEADER → keep LEADER (singleton self-join) */
            if (memcmp(argv[0], myself->name, CLUSTER_NAMELEN) == 0) {
                /* The advertised address includes the voter policy. If it changed
                 * since NODE_JOIN was proposed, leave the cache empty so cron
                 * publishes our current NODE_INFO. */
                sds my_addr = clusterNodeAppendAddressString(sdsempty(), myself, server.tls_cluster);
                sdsfree(rs->my_last_committed_info);
                rs->my_last_committed_info = sdscmp(my_addr, argv[1]) == 0 ? clusterRaftBuildMyNodeInfo() : sdsempty();
                sdsfree(my_addr);

                int was_joiner = (rs->role == RAFT_ROLE_JOINER);
                if (first_join) {
                    if (learner)
                        rs->role = RAFT_ROLE_LEARNER;
                    else if (was_joiner)
                        rs->role = RAFT_ROLE_FOLLOWER;
                }

                if (was_joiner) serverLog(LL_NOTICE, "Promoted from joiner to %s.", learner ? "learner" : "follower");
                if (was_joiner || (first_join && rs->role == RAFT_ROLE_LEADER)) clusterRaftProposeOwnSlots();
            }

            /* If we have a pending CLUSTER MEET for this node, fire its
             * callback now that the NODE_JOIN is committed. */
            {
                clusterNode *node = clusterLookupNode(argv[0], CLUSTER_NAMELEN);
                if (node) {
                    clusterRaftUnblockMeets(node, NULL);
                }
            }
        }
        if (argv) sdsfreesplitres(argv, argc);
        break;
    }
    case RAFT_ENTRY_SLOT_CHANGE: {
        entry_result = clusterRaftApplySlotChange(e->data, NULL);
        if (entry_result == RAFT_RESULT_OK) {
            rs->todo_update_slot_coverage = 1;
            clearCachedClusterSlotsResponse();
        }
        serverLog(LL_NOTICE, "%s SLOT_CHANGE (index %llu).",
                  entry_result != RAFT_RESULT_OK ? "Skipped" : "Applied", (unsigned long long)e->index);
        break;
    }
    case RAFT_ENTRY_SET_REPLICA_OF: {
        entry_result = clusterRaftApplySetReplica(e->data, NULL);
        if (entry_result == RAFT_RESULT_OK) {
            clearCachedClusterSlotsResponse();
        }
        serverLog(LL_NOTICE, "%s SET_REPLICA_OF (index %llu).",
                  entry_result != RAFT_RESULT_OK ? "Skipped" : "Applied", (unsigned long long)e->index);
        break;
    }
    case RAFT_ENTRY_FAILOVER: {
        entry_result = clusterRaftApplyFailover(e->data, NULL);
        if (entry_result == RAFT_RESULT_OK) {
            rs->todo_update_slot_coverage = 1;
            clearCachedClusterSlotsResponse();
        }
        serverLog(LL_NOTICE, "%s FAILOVER (index %llu).",
                  entry_result != RAFT_RESULT_OK ? "Skipped" : "Applied", (unsigned long long)e->index);
        break;
    }
    case RAFT_ENTRY_NODE_FORGET: {
        entry_result = clusterRaftApplyNodeForget(e->data, NULL);
        serverLog(LL_NOTICE, "%s NODE_FORGET (index %llu).",
                  entry_result != RAFT_RESULT_OK ? "Skipped" : "Applied", (unsigned long long)e->index);
        break;
    }
    case RAFT_ENTRY_ADD_VOTER: {
        entry_result = clusterRaftApplyAddVoter(e->data, 0);
        serverLog(LL_NOTICE, "%s ADD_VOTER (index %llu).",
                  entry_result != RAFT_RESULT_OK ? "Skipped" : "Applied", (unsigned long long)e->index);
        break;
    }
    case RAFT_ENTRY_DEL_VOTER: {
        entry_result = clusterRaftApplyDelVoter(e->data, 0);
        serverLog(LL_NOTICE, "%s DEL_VOTER (index %llu).",
                  entry_result != RAFT_RESULT_OK ? "Skipped" : "Applied", (unsigned long long)e->index);
        break;
    }
    case RAFT_ENTRY_NODE_FAIL: {
        clusterNode *node = clusterLookupNode(e->data, sdslen(e->data));
        if (node) {
            node->flags |= CLUSTER_NODE_FAIL;
            RAFT_NODE(node)->pending_fail_change = 0;
            rs->todo_update_slot_coverage = 1;
            clearCachedClusterSlotsResponse();
        }
        serverLog(LL_NOTICE, "Applied NODE_FAIL %.40s (index %llu).",
                  e->data, (unsigned long long)e->index);

        /* If the failed node is my primary, defer failover scheduling
         * to beforeSleep. This avoids acting on stale NODE_FAIL entries
         * when catching up on old log entries — a subsequent NODE_RECOVER
         * in the same batch will clear the flag. */
        if (node && nodeIsReplica(myself) && myself->replicaof == node) {
            rs->todo_schedule_failover = 1;
            rs->failover_time = 0; /* beforeSleep schedules it again with a fresh rank. */
        }
        break;
    }
    case RAFT_ENTRY_NODE_RECOVER: {
        clusterNode *node = clusterLookupNode(e->data, sdslen(e->data));
        if (node) {
            node->flags &= ~CLUSTER_NODE_FAIL;
            RAFT_NODE(node)->pending_fail_change = 0;
            rs->todo_update_slot_coverage = 1;
            clearCachedClusterSlotsResponse();
            /* Cancel deferred failover if the recovered node is my primary. */
            if (nodeIsReplica(myself) && myself->replicaof == node) {
                rs->todo_schedule_failover = 0;
                rs->failover_time = 0;
            }
        }
        serverLog(LL_NOTICE, "Applied NODE_RECOVER %.40s (index %llu).",
                  e->data, (unsigned long long)e->index);
        break;
    }
    case RAFT_ENTRY_NODE_INFO: {
        /* Format: "<node-id> <address-string> <flags>"
         * Propagates address/hostname/port changes. Shard-id is intentionally
         * excluded from the address string because it is authoritatively
         * managed by NODE_JOIN and SET_REPLICA_OF entries. */
        int argc;
        sds *argv = sdssplitlen(e->data, sdslen(e->data), " ", 1, &argc);
        if (argv && argc >= 2 && sdslen(argv[0]) == CLUSTER_NAMELEN) {
            clusterNode *node = clusterLookupNode(argv[0], CLUSTER_NAMELEN);

            if (node && node != myself) {
                clusterRaftClearOptionalNodeInfo(node);
                clusterRaftUpdateNodeAddress(node, argv[1]);
                /* Apply self-set flags. TODO: split on comma and compare
                 * each part individually when more flags are added. */
                if (argc >= 3) {
                    node->flags &= ~CLUSTER_NODE_NOFAILOVER;
                    if (strstr(argv[2], "nofailover")) {
                        node->flags |= CLUSTER_NODE_NOFAILOVER;
                    }
                }
            }
            if (node == myself) {
                sdsfree(rs->my_last_committed_info);
                rs->my_last_committed_info = sdsdup(e->data);
            }
        }
        if (argv) sdsfreesplitres(argv, argc);
        /* Invalidate immediately — address changes make the cached
         * CLUSTER SLOTS response invalid and the verify assert fires
         * if a client queries before beforeSleep runs. */
        clearCachedClusterSlotsResponse();
        serverLog(LL_NOTICE, "Applied NODE_INFO (index %llu).", (unsigned long long)e->index);
        break;
    }
    case RAFT_ENTRY_NOOP:
        /* No-op: nothing to apply. */
        break;
    default:
        serverLog(LL_NOTICE, "Applied log entry type %d (index %llu).", e->type,
                  (unsigned long long)e->index);
        break;
    }

    if (entry_result != RAFT_RESULT_OK) {
        serverLog(LL_DEBUG, "Proposal rejected at apply: %s (type %s, index %llu).",
                  raftProposalResultMsg(entry_result), raftEntryTypeName(e->type), (unsigned long long)e->index);
    }

    clusterRaftCompleteProposalsOnApply(e, entry_result);

    /* Applying this entry may have reached a proposal's retry_after index. */
    if (listLength(rs->pending_proposals) > 0) clusterRaftScheduleRetryAfter();

    if (e->type == RAFT_ENTRY_SLOT_CHANGE && entry_result == RAFT_RESULT_OK) {
        /* Complete our import callback before revalidating ownership. */
        clusterRaftOnSlotOwnershipApplied();
    }
}

/* Apply all committed but unapplied log entries. */
static void raftApplyCommitted(void) {
    clusterRaftState *rs = RAFT_STATE();
    while (rs->last_applied < rs->commit_index) {
        raftLogEntry *e = raftLogGet(rs->last_applied + 1);
        if (!e) {
            serverLog(LL_WARNING, "Committed entry %llu is missing from the log.",
                      (unsigned long long)(rs->last_applied + 1));
            break;
        }
        rs->last_applied++;
        rs->snapshot_term = e->term;
        raftLogApply(e);
    }
    clusterRaftCompleteUnchangedProposals();
}

/* --------------------------------------------------------------------------
 * AE (AppendEntries) message
 *
 * Header line: AE <leader-id> <term> <prev-log-idx> <prev-log-term> <commit> <round> <count>
 * Entry lines: <term> <type> <data>
 * -------------------------------------------------------------------------- */

/* Send a snapshot to a follower whose next_index is behind the trimmed log.
 * Format: INSTALL_SNAPSHOT <leader-id> <term> <last-index> <last-term>\n<config> */
static void clusterRaftSendInstallSnapshot(clusterLink *link, clusterNode *node) {
    clusterRaftState *rs = RAFT_STATE();
    /* Strip MYSELF flag so the receiver doesn't adopt our identity.
     * Filter JOINING nodes (NODE_JOIN not yet committed). */
    myself->flags &= ~CLUSTER_NODE_MYSELF;
    sds config = clusterGenNodesDescription(NULL, CLUSTER_NODE_JOINING | CLUSTER_NODE_HANDSHAKE, 0);
    myself->flags |= CLUSTER_NODE_MYSELF;
    sds msg = wireNewMsg("INSTALL_SNAPSHOT");
    msg = sdscatlen(msg, " ", 1);
    msg = sdscatlen(msg, myself->name, CLUSTER_NAMELEN);
    msg = sdscatfmt(msg, " %U %U %U\n",
                    (unsigned long long)rs->current_term,
                    (unsigned long long)rs->last_applied,
                    (unsigned long long)rs->snapshot_term);
    msg = sdscatsds(msg, config);
    sdsfree(config);
    msg = wireFinishMsg(msg);
    clusterRaftSendMsg(link, msg);
    serverLog(LL_NOTICE, "Sent INSTALL_SNAPSHOT to %.40s (last_applied=%llu, term=%llu).",
              node->name, (unsigned long long)rs->last_applied,
              (unsigned long long)rs->snapshot_term);
    /* next_index is updated by the AE_ACK sent after installing it. */
    RAFT_NODE(node)->last_snapshot_time = monotonicMs();
    RAFT_NODE(node)->last_snapshot_index = rs->last_applied;
}

/* Send AE, or INSTALL_SNAPSHOT if the follower needs trimmed entries. The
 * link is normally the node's outbound link, where we wait for HI so we know
 * who answers. NODE_FORGET may use the inbound link instead, which the
 * peer's HELLO already identified. */
static void clusterRaftSendAppendEntries(clusterLink *link, clusterNode *node) {
    clusterRaftState *rs = RAFT_STATE();
    clusterNodeRaftData *rd = RAFT_NODE(node);

    if (!link || !link->conn) return;
    /* On an outbound link, wait for HI to confirm who we're talking to. An
     * inbound link is already identified by the peer's HELLO. */
    if (!link->inbound && !rd->hi_received) return;

    uint64_t next = rd->next_index;

    /* If the follower needs entries we've already trimmed, send a snapshot. */
    uint64_t first_available = rs->log_count > 0 ? rs->log[0]->index : rs->last_applied + 1;
    if (next < first_available) {
        /* Don't resend it on every heartbeat while the follower installs it,
         * but resend it if it's lost. */
        if (monotonicMs() - rd->last_snapshot_time > server.cluster_node_timeout / 2)
            clusterRaftSendInstallSnapshot(link, node);
        return;
    }

    uint64_t prev_index = next > 0 ? next - 1 : 0;
    uint64_t prev_term = raftLogTermAt(prev_index);

    /* Collect entries to send starting from next_index. */
    int count = 0;
    sds entries = sdsempty();
    for (uint64_t idx = next; idx <= raftLogLastIndex(); idx++) {
        raftLogEntry *e = raftLogGet(idx);
        if (!e) break;
        entries = sdscatfmt(entries, "\n%U %s %S",
                            (unsigned long long)e->term, raftEntryTypeName(e->type), e->data);
        count++;
    }

    sds msg = wireNewMsg("AE");
    msg = sdscatlen(msg, " ", 1);
    msg = sdscatlen(msg, myself->name, CLUSTER_NAMELEN);
    msg = sdscatfmt(msg, " %U %U %U %U %U %i",
                    (unsigned long long)rs->current_term,
                    (unsigned long long)prev_index,
                    (unsigned long long)prev_term,
                    (unsigned long long)rs->commit_index,
                    (unsigned long long)rs->ae_round,
                    count);
    msg = sdscatsds(msg, entries);
    sdsfree(entries);
    msg = wireFinishMsg(msg);
    serverLog(LL_DEBUG, "Sending AE to %.40s: next=%llu prev=%llu commit=%llu count=%d",
              node->name, (unsigned long long)next, (unsigned long long)prev_index,
              (unsigned long long)rs->commit_index, count);
    clusterRaftSendMsg(link, msg);
    if (rd->replicating) rd->next_index = next + count;
}

static void clusterRaftBroadcastAppendEntries(void) {
    RAFT_STATE()->ae_round++;
    dictIterator *di = dictGetSafeIterator(server.cluster->nodes);
    dictEntry *de;
    while ((de = dictNext(di)) != NULL) {
        clusterNode *node = dictGetVal(de);
        if (node == myself) continue;
        if (node->flags & CLUSTER_NODE_JOINING) continue;
        if (!node->link) continue;
        clusterRaftSendAppendEntries(node->link, node);
    }
    dictReleaseIterator(di);
}

/* Send an AppendEntries response to the leader. Because we do not pair up AE
 * calls and replies, we need to send additional info so the leader tracks
 * progress accurately, namely the index that we have safely verified. This is
 * not necessarily the last log entry, because it may be from a stale tail.
 * Format: AE_ACK <term> <success> <verified-log-index> <round> <repl-offset> */
static void clusterRaftSendAppendEntriesResponse(clusterLink *link, uint64_t term, uint64_t verified_index, int success) {
    long long offset = nodeIsReplica(myself) ? replicationGetReplicaOffset() : server.primary_repl_offset;
    sds msg = wireNewMsg("AE_ACK");
    msg = sdscatfmt(msg, " %U %i %U %U %I", (unsigned long long)term, success,
                    (unsigned long long)verified_index, (unsigned long long)RAFT_STATE()->leader_round,
                    (long long)offset);
    msg = wireFinishMsg(msg);
    clusterRaftSendMsg(link, msg);
}

/* Stop writes at 3T/4, before failure detection at T. Returns true if we
 * just entered the minority state. Then the caller must drop the leader's
 * link, so a delayed heartbeat can't resume writes. */
static bool clusterRaftEnterMinorityIfNeeded(mstime_t now) {
    clusterRaftState *rs = RAFT_STATE();
    if (rs->in_minority || rs->role == RAFT_ROLE_LEADER || server.cluster->size == 0) return false;
    mstime_t timeout = clusterRaftNodeTimeout();
    if (now - rs->last_leader_contact < timeout - timeout / 4) return false;
    rs->in_minority = 1;
    return true;
}

/* Record contact with the leader from an AE or snapshot received on 'link'.
 * Returns false if we just entered the minority state. The message may be a
 * delayed one, so it's discarded and 'link' is freed. */
static bool clusterRaftRecordLeaderContact(clusterLink *link, const char *leader_id) {
    clusterRaftState *rs = RAFT_STATE();
    mstime_t now = monotonicMs();
    /* After a stall, an AE or snapshot can arrive before cron notices the timeout. */
    if (clusterRaftEnterMinorityIfNeeded(now)) {
        freeClusterLink(link);
        return false;
    }
    if (rs->role != RAFT_ROLE_JOINER && rs->role != RAFT_ROLE_LEARNER) rs->role = RAFT_ROLE_FOLLOWER;
    rs->election_timer_start = now;
    rs->last_leader_contact = now;

    /* On a leader change, resend proposals the previous leader may have dropped. */
    if (memcmp(rs->leader, leader_id, CLUSTER_NAMELEN) == 0) return true;
    memcpy(rs->leader, leader_id, CLUSTER_NAMELEN);
    rs->leader_round = 0; /* Rounds are per leader. */
    if (listLength(rs->pending_proposals) > 0) rs->todo_retry_proposals = 1;
    return true;
}

/* Store the maximum log index that we have verified, and no more, for sending
 * with AE_ACK. This may be called repeatedly before clusterRaftBeforeSleep()
 * is called. It is the caller's responsibility to correctly provide the
 * verified index. Ordinarily, this should only progress forward, however we
 * may need to force the value e.g. during NODE_FORGET */
static void raftSetVerifiedIndex(uint64_t msg_term, uint64_t verified_index, bool force) {
    clusterRaftState *rs = RAFT_STATE();
    if ((rs->ae_ack_term < msg_term) || force) {
        rs->ae_ack_term = msg_term;
        rs->ae_ack_index = 0;
    }
    if ((rs->ae_ack_index < verified_index) || force) {
        rs->ae_ack_index = verified_index;
    }
}

static int clusterRaftProcessAppendEntries(clusterLink *link, int argc, sds *argv, sds *entry_lines, int entry_line_count) {
    /* argv: AE <leader-id> <term> <prev-log-idx> <prev-log-term> <commit> <round> <count> */
    if (argc < 8) return 1;
    if (sdslen(argv[1]) != CLUSTER_NAMELEN) return 1;
    serverLog(LL_DEBUG, "Received AE from %.40s: term=%s prev=%s commit=%s round=%s count=%s",
              argv[1], argv[2], argv[3], argv[5], argv[6], argv[7]);

    clusterRaftState *rs = RAFT_STATE();
    uint64_t msg_term = strtoull(argv[2], NULL, 10);
    uint64_t prev_log_index = strtoull(argv[3], NULL, 10);
    uint64_t prev_log_term = strtoull(argv[4], NULL, 10);
    uint64_t leader_commit = strtoull(argv[5], NULL, 10);
    uint64_t round = strtoull(argv[6], NULL, 10);
    int entry_count = atoi(argv[7]);

    if (msg_term < rs->current_term) {
        clusterRaftSendAppendEntriesResponse(link, rs->current_term, raftLogLastIndex(), 0);
        return 1;
    }

    clusterRaftMaybeStepDown(msg_term);
    if (!clusterRaftRecordLeaderContact(link, argv[1])) return 0;
    rs->leader_round = round;

    /* Log consistency check: verify prev_log_index/term match. Entries have
     * term >= 1, so 0 means we don't know the entry and never matches. */
    uint64_t local_prev_term = raftLogTermAt(prev_log_index);
    if (prev_log_index > 0 && (local_prev_term == 0 || local_prev_term != prev_log_term)) {
        clusterRaftSendAppendEntriesResponse(link, rs->current_term, raftLogLastIndex(), 0);
        return 1;
    }

    /* Append new entries, handling conflicts. */
    uint64_t new_index = prev_log_index + 1;
    for (int i = 0; i < entry_count && i < entry_line_count; i++, new_index++) {
        int eargc;
        sds *eargv = sdssplitlen(entry_lines[i], sdslen(entry_lines[i]), " ", 1, &eargc);
        if (!eargv || eargc < 3) {
            if (eargv) sdsfreesplitres(eargv, eargc);
            break;
        }
        uint64_t e_term = strtoull(eargv[0], NULL, 10);
        int e_type_int = raftEntryTypeByName(eargv[1]);
        if (e_term == 0 || e_type_int < 0) {
            sdsfreesplitres(eargv, eargc);
            break;
        }
        uint8_t e_type = e_type_int;
        sds e_data = sdsjoinsds(eargv + 2, eargc - 2, " ", 1);
        sdsfreesplitres(eargv, eargc);

        raftLogEntry *existing = raftLogGet(new_index);
        if (existing && existing->term != e_term) {
            /* Conflict: truncate from here and append. */
            raftLogTruncateFrom(new_index);
            existing = NULL;
        }
        if (existing || new_index <= rs->last_applied) {
            sdsfree(e_data); /* Already have this entry, or applied and trimmed. */
            continue;
        }
        if (new_index != raftLogLastIndex() + 1) {
            /* Not contiguous with our log; don't leave a hole. */
            serverLog(LL_WARNING, "AE entry %llu doesn't follow our last log index %llu.",
                      (unsigned long long)new_index, (unsigned long long)raftLogLastIndex());
            sdsfree(e_data);
            break;
        }
        raftLogAppend(raftLogCreate(e_term, new_index, e_type, e_data));
    }

    /* Update commit index, limited to what we verified in this message
     * new_index starts at prev_log_index + 1, plus however many we verified
     * We ensure we don't move the commit index backwards */
    uint64_t to_commit = new_index - 1;
    if (to_commit > leader_commit) to_commit = leader_commit;
    if (to_commit > rs->commit_index) rs->commit_index = to_commit;

    raftApplyCommitted();
    /* A new leader may advertise a commit index that predates a failover
     * until its election NOOP commits. Single-voter leaders skip the NOOP. */
    if (rs->last_applied >= leader_commit &&
        (rs->snapshot_term == rs->current_term || server.cluster->size <= 1))
        rs->in_minority = 0;
    clusterRaftReleaseSlotChangePendingIfCaughtUp();

    /* Forgotten: this link is unbound. Do not ACK. */
    if (!link->node) {
        freeClusterLink(link);
        return 0;
    }

    /* Defer AE_ACK until after persistence in beforeSleep. This ensures
     * entries are on stable storage before the leader counts our ACK. We
     * verified up to new_index - 1, which is equal to prev_log_index when
     * we processed no entries */
    raftSetVerifiedIndex(msg_term, new_index - 1, false);
    rs->todo_send_ae_ack = 1;
    return 1;
}

/* Commit the highest index that a quorum of voters has, if it's from the
 * current term (Raft paper §5.4.2). Terms never decrease along the log, so if
 * it isn't, no lower index is either. */
static void clusterRaftAdvanceCommitIndex(void) {
    clusterRaftState *rs = RAFT_STATE();
    uint64_t last_index = raftLogLastIndex();
    int quorum = clusterRaftQuorum();
    uint64_t *match = zmalloc(sizeof(uint64_t) * dictSize(server.cluster->nodes));
    int count = 0;

    match[count++] = last_index; /* Myself, the leader, always a voter */
    dictIterator *di = dictGetIterator(server.cluster->nodes);
    dictEntry *de;
    while ((de = dictNext(di)) != NULL) {
        clusterNode *peer = dictGetVal(de);
        if (peer == myself) continue;
        if (!nodeIsVoter(peer)) continue;
        /* Never count past our own log. */
        uint64_t m = RAFT_NODE(peer)->match_index;
        match[count++] = m < last_index ? m : last_index;
    }
    dictReleaseIterator(di);

    if (count >= quorum) {
        qsort(match, count, sizeof(uint64_t), compareU64Desc);
        uint64_t candidate = match[quorum - 1];
        if (candidate > rs->commit_index && raftLogTermAt(candidate) == rs->current_term)
            rs->commit_index = candidate;
    }
    zfree(match);
}

static int clusterRaftProcessAppendEntriesResponse(clusterLink *link, int argc, sds *argv) {
    /* argv: AE_ACK <term> <success> <verified-log-index> <round> <repl-offset> */
    if (argc < 6) return 1;
    serverLog(LL_DEBUG, "Received AE_ACK: term=%s success=%s last_index=%s from %.40s",
              argv[1], argv[2], argv[3], link->node ? link->node->name : "?");

    clusterRaftState *rs = RAFT_STATE();
    uint64_t msg_term = strtoull(argv[1], NULL, 10);
    int success = atoi(argv[2]);
    uint64_t follower_last_index = strtoull(argv[3], NULL, 10);
    uint64_t round = strtoull(argv[4], NULL, 10);
    long long follower_repl_offset = strtoll(argv[5], NULL, 10);

    clusterRaftMaybeStepDown(msg_term);
    if (rs->role != RAFT_ROLE_LEADER) return 1;
    if (msg_term < rs->current_term) return 1;

    clusterNode *node = link->node;
    if (!node) return 1;
    clusterNodeRaftData *rd = RAFT_NODE(node);
    rd->last_ack_time = monotonicMs();
    /* The peer accepted us as leader when it processed this AE round. */
    if (round > rd->acked_round) {
        rd->acked_round = round;
        clusterRaftProcessPendingReads();
    }
    /* Keep node->repl_offset in sync for CLUSTER SLOTS/SHARDS on the leader. */
    long long prev_offset = node->repl_offset;
    node->repl_offset = follower_repl_offset;

    /* Broadcast this node's offset to all peers when it transitions
     * between 0 and non-zero (replica finishes sync or starts resync). */
    if (prev_offset != follower_repl_offset &&
        (prev_offset == 0 || follower_repl_offset == 0) &&
        !(node->flags & CLUSTER_NODE_JOINING)) {
        clusterRaftBroadcastNodeOffset(node, follower_repl_offset);
    }

    /* Propose NODE_RECOVER if the node is back. */
    if (nodeFailed(node) && !rd->pending_fail_change) {
        rd->pending_fail_change = 1;
        sds entry = sdsnew("NODE_RECOVER ");
        entry = sdscatlen(entry, node->name, CLUSTER_NAMELEN);
        clusterRaftPropose(entry, NULL, NULL);
        sdsfree(entry);
        serverLog(LL_NOTICE, "Node %.40s is back, proposing NODE_RECOVER.", node->name);
    }

    if (success) {
        /* Follower accepted — update matchIndex/nextIndex. */
        uint64_t prev_match = rd->match_index;
        rd->match_index = follower_last_index;
        if (!rd->replicating || rd->next_index < follower_last_index + 1)
            rd->next_index = follower_last_index + 1;
        /* It may have restarted or joined, and then it knows no offsets. It has
         * our log now, so it knows the nodes, except ones it hasn't applied
         * yet: those get theirs in the periodic broadcast. */
        if (!rd->replicating) rd->needs_offsets = 1;
        if (rd->needs_offsets) rs->todo_send_needed_offsets = 1;
        rd->replicating = 1;
        /* Installed: a newer snapshot needn't wait for the resend timeout. */
        if (follower_last_index >= rd->last_snapshot_index) rd->last_snapshot_time = 0;

        /* Only a voter's ACK past commitIndex can advance it. */
        if (nodeIsVoter(node) && follower_last_index > rs->commit_index) clusterRaftAdvanceCommitIndex();

        /* Apply newly committed entries. */
        uint64_t prev_commit = rs->last_applied;
        raftApplyCommitted();
        /* Forgotten: keep the link while a commit AE is still queued. */
        if (!link->node) {
            if (listLength(link->send_msg_queue) > 0) return 1;
            freeClusterLink(link);
            return 0;
        }
        /* This ACK may have committed the target's new voter policy. A change
         * to the leader's own policy does not cancel a transfer in progress. */
        if (rs->transfer_deadline && memcmp(node->name, rs->transfer_target, CLUSTER_NAMELEN) == 0) {
            clusterRaftMaybeSendTimeoutNow();
        }
        /* If commit advanced, broadcast so followers learn the new commit. */
        if (rs->last_applied > prev_commit) {
            rs->todo_broadcast_ae = 1;
        }
        /* This ACK made progress and the peer is still behind: don't wait for a heartbeat. */
        if (rs->role == RAFT_ROLE_LEADER && !rs->todo_broadcast_ae &&
            !(node->flags & CLUSTER_NODE_JOINING) &&
            follower_last_index > prev_match &&
            rd->next_index <= raftLogLastIndex()) {
            clusterRaftSendAppendEntries(node->link, node);
        }
    } else {
        /* Follower rejected — back off nextIndex, at most to just past its last entry. */
        rd->replicating = 0;
        if (rd->next_index > 1) rd->next_index--;
        if (rd->next_index > 1 && follower_last_index < rd->next_index - 1) {
            rd->next_index = follower_last_index + 1;
        }
        clusterRaftSendAppendEntries(node->link, node);
    }
    return 1;
}

/* True for a node that we know of but isn't in the log yet, and so isn't in
 * the snapshot with these node IDs. */
static bool clusterRaftIsLocalOnlyNode(clusterNode *node, dict *snapshot_ids) {
    if (!(node->flags & (CLUSTER_NODE_JOINING | CLUSTER_NODE_HANDSHAKE))) return false;
    sds name = sdsnewlen(node->name, CLUSTER_NAMELEN);
    bool in_snapshot = dictFind(snapshot_ids, name) != NULL;
    sdsfree(name);
    return !in_snapshot;
}

/* Every node in a shard that lost its last slot reconfigures itself, like
 * gossip nodes do when they learn about it. Proposing from apply isn't
 * safe, so it's done in beforeSleep. */
static void clusterRaftCheckLostLastSlot(bool my_shard_had_slots, clusterNode *target) {
    clusterNode *my_primary = clusterNodeGetPrimary(myself);
    if (my_shard_had_slots && my_primary->numslots == 0 && target && target != my_primary) {
        RAFT_STATE()->todo_lost_last_slot = 1;
        memcpy(RAFT_STATE()->lost_last_slot_target, target->name, CLUSTER_NAMELEN);
    }
}

/* INSTALL_SNAPSHOT <leader-id> <term> <last-index> <last-term>\n<node lines> */
static int clusterRaftProcessInstallSnapshot(clusterLink *link, int argc, sds *argv, sds *config_lines, int config_line_count) {
    if (argc < 5) return 1;
    if (sdslen(argv[1]) != CLUSTER_NAMELEN) return 1;

    clusterRaftState *rs = RAFT_STATE();
    uint64_t msg_term = strtoull(argv[2], NULL, 10);
    uint64_t snap_index = strtoull(argv[3], NULL, 10);
    uint64_t snap_term = strtoull(argv[4], NULL, 10);

    if (msg_term < rs->current_term) return 1;
    /* A leader's snapshot ends at an entry from its term or an earlier one,
     * and terms start at 1. Reject anything else before acting on it. */
    if (snap_index == 0 || snap_term == 0 || snap_term > msg_term) {
        serverLog(LL_WARNING, "Rejecting INSTALL_SNAPSHOT from %.40s: invalid index %llu or term %llu.",
                  argv[1], (unsigned long long)snap_index, (unsigned long long)snap_term);
        return 1;
    }
    clusterRaftMaybeStepDown(msg_term);
    if (!clusterRaftRecordLeaderContact(link, argv[1])) return 0;
    /* The snapshot may move myself to another shard, see todo_full_sync. */
    char old_shard_id[CLUSTER_NAMELEN];
    memcpy(old_shard_id, myself->shard_id, CLUSTER_NAMELEN);

    /* If we're already past the snapshot, ignore.
     * We can ack up to our commit index as far as this function knows */
    if (snap_index <= rs->last_applied) {
        raftSetVerifiedIndex(msg_term, rs->commit_index, false);
        rs->todo_send_ae_ack = 1;
        return 1;
    }

    /* If our log has the snapshot's last entry, keep the entries after it,
     * which we may have acknowledged, and just commit up to the snapshot
     * (Raft paper, section 7). We can ack up to our commit index as far as
     * this function knows */
    if (raftLogTermAt(snap_index) == snap_term) {
        if (snap_index > rs->commit_index) rs->commit_index = snap_index;
        raftApplyCommitted();
        raftSetVerifiedIndex(msg_term, rs->commit_index, false);
        rs->todo_send_ae_ack = 1;
        return 1;
    }

    /* Check all node lines before changing any state. If one is invalid, a
     * node appears twice, or the sender isn't included, reject the snapshot.
     * The leader sends it again later. The leader strips its myself flag, so
     * a line with it is invalid too. */
    bool sender_included = false;
    dict *seen = dictCreate(&clusterNodesDictType);
    for (int i = 0; i < config_line_count; i++) {
        if (sdslen(config_lines[i]) == 0) continue;
        int largc;
        sds *largv = sdssplitargs(config_lines[i], &largc);
        bool valid = largv && clusterValidateNodeLine(largv, largc) == C_OK &&
                     !strcasestr(largv[2], "myself") && dictFind(seen, largv[0]) == NULL;
        if (valid) {
            dictAdd(seen, sdsdup(largv[0]), NULL);
            if (!memcmp(largv[0], argv[1], CLUSTER_NAMELEN)) sender_included = true;
        }
        if (largv) sdsfreesplitres(largv, largc);
        if (!valid) {
            serverLog(LL_WARNING, "Rejecting INSTALL_SNAPSHOT from %.40s: invalid node line: %s",
                      argv[1], config_lines[i]);
            dictRelease(seen);
            clusterRaftSendAppendEntriesResponse(link, rs->current_term, raftLogLastIndex(), 0);
            return 1;
        }
    }
    if (!sender_included) {
        serverLog(LL_WARNING, "Rejecting INSTALL_SNAPSHOT from %.40s: the sender isn't included", argv[1]);
        dictRelease(seen);
        clusterRaftSendAppendEntriesResponse(link, rs->current_term, raftLogLastIndex(), 0);
        return 1;
    }

    /* Clear slots — the snapshot will re-assign them. Remember the old owners
     * to update the local slot state afterwards, and keep the sharded pubsub
     * subscriptions until we know which slots changed owner. Shard membership
     * is kept: loading a node line moves a node whose shard id changed, and
     * removed nodes leave their shard. */
    clusterNode **old_owners = zmalloc(sizeof(server.cluster->slots));
    memcpy(old_owners, server.cluster->slots, sizeof(server.cluster->slots));
    clusterNode *old_primary = clusterNodeGetPrimary(myself);
    bool my_shard_had_slots = old_primary->numslots > 0;
    for (int j = 0; j < CLUSTER_SLOTS; j++) clusterDelSlotKeepChannels(j);

    /* Clear raft log. */
    for (uint64_t i = 0; i < rs->log_count; i++) raftLogFree(rs->log[i]);
    rs->log_count = 0;
    rs->log_trim_index = 0;
    rs->log_trim_term = 0;
    clusterRaftClampMinIndex(snap_index + 1);

    /* clusterLoadNodeLine() only adds flags and replica links to a node that
     * already exists. Reset them first so that the snapshot fully defines the
     * new state. MIGRATE_TO isn't part of the node lines, but loading them
     * sets it again, as when loading nodes.conf. A joiner keeps JOINING until it
     * finds itself in the snapshot. Nodes that we know of but that aren't in
     * the log yet (JOINING or HANDSHAKE) are left out of snapshots, so if the
     * snapshot doesn't include them, they are kept as they are. The old
     * addresses are kept, to drop the links of nodes whose address changes. */
    struct {
        clusterNode *node;
        char ip[NET_IP_STR_LEN];
        int cport;
    } *old_addrs = zmalloc(sizeof(*old_addrs) * dictSize(server.cluster->nodes));
    int num_old_addrs = 0;
    {
        dictIterator *di = dictGetSafeIterator(server.cluster->nodes);
        dictEntry *de;
        while ((de = dictNext(di)) != NULL) {
            clusterNode *node = dictGetVal(de);
            if (node != myself && clusterRaftIsLocalOnlyNode(node, seen)) continue;
            if (node != myself) {
                old_addrs[num_old_addrs].node = node;
                clusterRaftGetNodeConnectAddress(node, old_addrs[num_old_addrs].ip, &old_addrs[num_old_addrs].cport);
                num_old_addrs++;
            }
            int keep = CLUSTER_NODE_MYSELF;
            if (node == myself && rs->role == RAFT_ROLE_JOINER) keep |= CLUSTER_NODE_JOINING;
            node->flags &= keep;
            if (node != myself) clusterRaftClearOptionalNodeInfo(node);
            node->replicaof = NULL;
            zfree(node->replicas);
            node->replicas = NULL;
            node->num_replicas = 0;
        }
        dictReleaseIterator(di);
    }

    /* Our own address and nofailover come from our local config, and
     * applying NODE_INFO skips myself for the same reason. Remember the
     * address, without the shard id, which the snapshot decides, so it can
     * be restored after loading our node line. */
    sds my_addr = clusterNodeAppendAddressStringNoShardId(sdsempty(), myself, server.tls_cluster);

    /* Load the validated node lines — updates existing nodes, creates new
     * ones. Only an invalid address can still fail here, and the state is
     * already partly replaced. */
    dict *snapshot_nodes = dictCreate(&clusterNodesDictType);
    for (int i = 0; i < config_line_count; i++) {
        if (sdslen(config_lines[i]) == 0) continue;
        int largc;
        sds *largv = sdssplitargs(config_lines[i], &largc);
        if (clusterLoadNodeLine(largv, largc, snapshot_nodes) == C_ERR) {
            serverPanic("Corrupt INSTALL_SNAPSHOT: failed to load node line: %s", config_lines[i]);
        }
        sdsfreesplitres(largv, largc);
    }
    for (int i = 0; i < num_old_addrs; i++) {
        clusterRaftNodeAddressUpdated(old_addrs[i].node, old_addrs[i].ip, old_addrs[i].cport);
    }
    zfree(old_addrs);
    clusterRaftClearOptionalNodeInfo(myself);
    if (clusterNodeParseAddressString(myself, my_addr) == C_ERR) {
        serverPanic("INSTALL_SNAPSHOT: failed to restore our address: %s", my_addr);
    }
    sdsfree(my_addr);
    myself->flags &= ~(CLUSTER_NODE_NOFAILOVER | CLUSTER_NODE_PFAIL);
    if (server.cluster_replica_no_failover == CLUSTER_REPLICA_NO_FAILOVER_YES) myself->flags |= CLUSTER_NODE_NOFAILOVER;
    /* Local config wins over the wish saved in the snapshot address. */
    myself->voter_policy = server.cluster_voter;

    /* Do what applying the skipped slot changes would have done locally. The
     * old owners are still valid, since nodes are only deleted below. */
    clusterNode *new_owner_of_ours = NULL;
    for (int j = 0; j < CLUSTER_SLOTS; j++) {
        if (old_owners[j] != server.cluster->slots[j]) {
            removeChannelsInSlot(j);
            hotkeysPurgeSlot(j);
            clusterRaftUpdateLocalSlotState(j, old_owners[j], server.cluster->slots[j]);
            if (old_owners[j] == old_primary && server.cluster->slots[j]) new_owner_of_ours = server.cluster->slots[j];
        }
    }
    zfree(old_owners);
    clusterRaftCheckLostLastSlot(my_shard_had_slots, new_owner_of_ours);

    /* Remove nodes not present in the snapshot. */
    {
        dictIterator *di = dictGetSafeIterator(server.cluster->nodes);
        dictEntry *de;
        while ((de = dictNext(di)) != NULL) {
            clusterNode *node = dictGetVal(de);
            if (node == myself) continue;
            sds name = sdsnewlen(node->name, CLUSTER_NAMELEN);
            int in_snapshot = dictFind(snapshot_nodes, name) != NULL;
            sdsfree(name);
            if (in_snapshot || clusterRaftIsLocalOnlyNode(node, seen)) continue;
            clusterDelNode(node);
        }
        dictReleaseIterator(di);
    }
    dictRelease(seen);
    /* If we were a joiner and the snapshot includes us (our NODE_JOIN was
     * committed), promote to learner or follower, same as
     * raftLogApply(NODE_JOIN). Otherwise sync the role with our voter or
     * learner status in the snapshot, as ADD_VOTER and DEL_VOTER do. */
    if (rs->role == RAFT_ROLE_JOINER) {
        sds mykey = sdsnewlen(myself->name, CLUSTER_NAMELEN);
        int found = dictFind(snapshot_nodes, mykey) != NULL;
        sdsfree(mykey);
        if (found) {
            myself->flags &= ~CLUSTER_NODE_JOINING;
            rs->role = nodeIsLearner(myself) ? RAFT_ROLE_LEARNER : RAFT_ROLE_FOLLOWER;
            serverLog(LL_NOTICE, "Promoted from joiner to %s (via snapshot).",
                      nodeIsLearner(myself) ? "learner" : "follower");
            /* As when applying their NODE_JOIN, a MEET of a node in the
             * cluster is done. Not of one we only know from our own MEET. */
            dictIterator *di = dictGetSafeIterator(server.cluster->nodes);
            dictEntry *de;
            while ((de = dictNext(di)) != NULL) {
                clusterNode *node = dictGetVal(de);
                sds name = sdsnewlen(node->name, CLUSTER_NAMELEN);
                if (node != myself && dictFind(snapshot_nodes, name)) clusterRaftUnblockMeets(node, NULL);
                sdsfree(name);
            }
            dictReleaseIterator(di);
        }
    } else {
        rs->role = nodeIsLearner(myself) ? RAFT_ROLE_LEARNER : RAFT_ROLE_FOLLOWER;
    }
    dictRelease(snapshot_nodes);

    /* Update raft state to the snapshot point. */
    rs->last_applied = snap_index;
    rs->commit_index = snap_index;
    rs->snapshot_term = snap_term;
    clusterRaftCompleteUnchangedProposals();
    clusterRaftScheduleRetryAfter();

    serverLog(LL_NOTICE, "Installed snapshot from %.40s (index=%llu, term=%llu).",
              argv[1], (unsigned long long)snap_index, (unsigned long long)snap_term);

    /* Recompute cluster size (number of voters) from the loaded snapshot. */
    server.cluster->size = 0;
    {
        dictIterator *di = dictGetSafeIterator(server.cluster->nodes);
        dictEntry *de;
        while ((de = dictNext(di)) != NULL) {
            clusterNode *node = dictGetVal(de);
            if (nodeIsVoter(node)) server.cluster->size++;
        }
        dictReleaseIterator(di);
    }

    rs->todo_save_config = 1;
    rs->todo_connect_nodes = 1;
    if (memcmp(old_shard_id, myself->shard_id, CLUSTER_NAMELEN) != 0) {
        rs->todo_full_sync = 1;
        myself->repl_offset = 0; /* As when applying SET_REPLICA_OF. */
    }
    /* We can ack up to our commit index as far as this function knows */
    raftSetVerifiedIndex(msg_term, rs->commit_index, false);
    rs->todo_send_ae_ack = 1;
    rs->todo_update_replication = 1;
    rs->todo_update_slot_coverage = 1;
    clearCachedClusterSlotsResponse();
    clusterRaftOnSlotOwnershipApplied();
    /* If our primary is failed, schedule a failover, as applying its
     * NODE_FAIL would have done. A pending one may be for an old primary. */
    rs->failover_time = 0;
    if (nodeIsReplica(myself) && myself->replicaof && nodeFailed(myself->replicaof)) {
        rs->todo_schedule_failover = 1;
    }
    /* Answer MEETs deferred while we were a joiner, as when our own
     * NODE_JOIN is applied. */
    clusterRaftProcessDeferredMeets();
    return 1;
}

/* PRE_VOTE_REQ <candidate-id> <term> <last-log-index> <last-log-term> */
static void clusterRaftSendPreVoteRequest(clusterLink *link, uint64_t term) {
    sds msg = wireNewMsg("PRE_VOTE_REQ");
    msg = sdscatlen(msg, " ", 1);
    msg = sdscatlen(msg, myself->name, CLUSTER_NAMELEN);
    msg = sdscatfmt(msg, " %U %U %U", (unsigned long long)term,
                    (unsigned long long)raftLogLastIndex(),
                    (unsigned long long)raftLogLastTerm());
    msg = wireFinishMsg(msg);
    clusterRaftSendMsg(link, msg);
}

static void clusterRaftSendRequestVote(clusterLink *link) {
    sds msg = wireNewMsg("VOTE_REQ");
    msg = sdscatlen(msg, " ", 1);
    msg = sdscatlen(msg, myself->name, CLUSTER_NAMELEN);
    msg = sdscatfmt(msg, " %U %U %U", (unsigned long long)RAFT_STATE()->current_term,
                    (unsigned long long)raftLogLastIndex(),
                    (unsigned long long)raftLogLastTerm());
    msg = wireFinishMsg(msg);
    clusterRaftSendMsg(link, msg);
}

/* VOTE <term> <granted> */
static void clusterRaftSendVoteResponse(clusterLink *link, uint64_t term, int granted) {
    sds msg = wireNewMsg("VOTE");
    msg = sdscatfmt(msg, " %U %i", (unsigned long long)term, granted);
    msg = wireFinishMsg(msg);
    clusterRaftSendMsg(link, msg);
}

static void clusterRaftSendPreVoteResponse(clusterLink *link, uint64_t term, int granted) {
    sds msg = wireNewMsg("PRE_VOTE");
    msg = sdscatfmt(msg, " %U %i", (unsigned long long)term, granted);
    msg = wireFinishMsg(msg);
    clusterRaftSendMsg(link, msg);
}

static int clusterRaftCanGrantVote(clusterRaftState *rs, uint64_t candidate_last_index, uint64_t candidate_last_term) {
    /* Learners vote too. A candidate only counts its own voters.
     * The candidate may have a different view of who is a voter. */
    if (rs->role == RAFT_ROLE_JOINER) return 0;

    /* Deny vote if we are the leader or recently heard from it (leader
     * lease, Raft thesis 4.2.3). Only contact with the leader counts, not
     * our own election timer, which also restarts on startup and after a
     * pre-vote round. Match the minimum election timeout so the lease
     * can expire in time for the first pre-vote. */
    if (rs->role == RAFT_ROLE_LEADER) return 0;
    mstime_t now = monotonicMs();
    mstime_t lease = clusterRaftNodeTimeout() / 2;
    if (rs->leader[0] != '\0' && rs->last_leader_contact != 0 &&
        now - rs->last_leader_contact < lease) {
        return 0;
    }

    /* Candidate log must be at least as up-to-date as ours. */
    uint64_t my_last_term = raftLogLastTerm();
    if (candidate_last_term != my_last_term) {
        return candidate_last_term > my_last_term;
    }
    return candidate_last_index >= raftLogLastIndex();
}

static int clusterRaftProcessPreVoteRequest(clusterLink *link, int argc, sds *argv) {
    /* argv: PRE_VOTE_REQ <candidate-id> <term> <last-log-index> <last-log-term> */
    if (argc < 5) return 1;
    if (sdslen(argv[1]) != CLUSTER_NAMELEN) return 1;

    clusterRaftState *rs = RAFT_STATE();
    uint64_t msg_term = strtoull(argv[2], NULL, 10);
    uint64_t candidate_last_index = strtoull(argv[3], NULL, 10);
    uint64_t candidate_last_term = strtoull(argv[4], NULL, 10);
    int granted = 0;

    clusterNode *candidate = clusterLookupNode(argv[1], CLUSTER_NAMELEN);
    if (candidate && nodeIsLearner(candidate)) {
        granted = 0;
    } else if (msg_term > rs->current_term &&
               clusterRaftCanGrantVote(rs, candidate_last_index, candidate_last_term)) {
        granted = 1;
    }

    clusterRaftSendPreVoteResponse(link, granted ? msg_term : rs->current_term, granted);
    return 1;
}

static int clusterRaftProcessPreVoteResponse(clusterLink *link, int argc, sds *argv) {
    /* argv: PRE_VOTE <term> <granted> */
    if (argc < 3) return 1;

    clusterRaftState *rs = RAFT_STATE();
    /* Vote replies help backdate the old leader, but cannot refresh our quorum. */
    if (link->node && rs->role != RAFT_ROLE_LEADER) RAFT_NODE(link->node)->last_ack_time = monotonicMs();

    uint64_t msg_term = strtoull(argv[1], NULL, 10);
    int granted = atoi(argv[2]);

    /* PRE_VOTE uses a future term (current_term+1). A granted PRE_VOTE must
     * not cause local term changes; only denied responses may carry a real
     * higher term worth stepping down for. */
    if (!granted && msg_term > rs->current_term) {
        clusterRaftMaybeStepDown(msg_term);
    }

    if (rs->role != RAFT_ROLE_PRE_CANDIDATE) return 1;
    if (msg_term != rs->current_term + 1) return 1;

    if (granted && link->node && nodeIsVoter(link->node)) {
        rs->pre_votes_received++;
        int quorum = clusterRaftQuorum();
        if (rs->pre_votes_received >= quorum) {
            clusterRaftStartElection();
        }
    }
    return 1;
}

static int clusterRaftProcessRequestVote(clusterLink *link, int argc, sds *argv) {
    /* argv: VOTE_REQ <candidate-id> <term> <last-log-index> <last-log-term> */
    if (argc < 5) return 1;
    if (sdslen(argv[1]) != CLUSTER_NAMELEN) return 1;

    clusterRaftState *rs = RAFT_STATE();
    uint64_t msg_term = strtoull(argv[2], NULL, 10);
    uint64_t candidate_last_index = strtoull(argv[3], NULL, 10);
    uint64_t candidate_last_term = strtoull(argv[4], NULL, 10);
    int granted = 0;

    clusterRaftMaybeStepDown(msg_term);

    if (msg_term < rs->current_term) {
        /* Stale term. */
    } else {
        clusterNode *candidate = clusterLookupNode(argv[1], CLUSTER_NAMELEN);
        if (candidate && nodeIsLearner(candidate)) {
            /* Learners are replicated to but cannot become Raft leaders. */
        } else if ((clusterRaftIsVotedForNone() || memcmp(rs->voted_for, argv[1], CLUSTER_NAMELEN) == 0) &&
                   clusterRaftCanGrantVote(rs, candidate_last_index, candidate_last_term)) {
            granted = 1;
            memcpy(rs->voted_for, argv[1], CLUSTER_NAMELEN);
            rs->election_timer_start = monotonicMs(); /* Reset election timer */
            rs->todo_save_config = 1;
            serverLog(LL_NOTICE, "Voted for %.40s in term %llu.", argv[1], (unsigned long long)msg_term);
        }
    }

    if (granted) {
        /* Defer response until votedFor is persisted. todo_save_config triggers
         * a full rewrite in beforeSleep; the response is sent after that. */
        rs->todo_send_vote_response = 1;
    } else {
        clusterRaftSendVoteResponse(link, rs->current_term, 0);
    }
    return 1;
}

/* A leader never receives its own AE_ACK. Include our recovery in the
 * first broadcast, accounting for any health changes we haven't applied. */
static void clusterRaftRecoverSelf(uint64_t last) {
    clusterRaftState *rs = RAFT_STATE();
    bool failed = nodeFailed(myself);
    for (uint64_t i = last; i > rs->last_applied; i--) {
        raftLogEntry *e = raftLogGet(i);
        if (!e || (e->type != RAFT_ENTRY_NODE_FAIL && e->type != RAFT_ENTRY_NODE_RECOVER)) continue;
        if (sdslen(e->data) != CLUSTER_NAMELEN || memcmp(e->data, myself->name, CLUSTER_NAMELEN) != 0) continue;
        failed = e->type == RAFT_ENTRY_NODE_FAIL;
        break;
    }
    if (failed) {
        sds id = sdsnewlen(myself->name, CLUSTER_NAMELEN);
        raftLogAppend(raftLogCreate(rs->current_term, last + 1, RAFT_ENTRY_NODE_RECOVER, id));
    }
}

/* Promote to leader after winning an election (quorum reached). */
static void clusterRaftBecomeLeader(void) {
    clusterRaftState *rs = RAFT_STATE();
    char old_leader[CLUSTER_NAMELEN];
    memcpy(old_leader, rs->leader, CLUSTER_NAMELEN);
    rs->role = RAFT_ROLE_LEADER;
    memcpy(rs->leader, myself->name, CLUSTER_NAMELEN);
    serverLog(LL_NOTICE, "Elected as Raft leader (term %llu, %d votes).",
              (unsigned long long)rs->current_term, rs->votes_received);

    if (listLength(rs->pending_proposals) > 0)
        rs->todo_retry_proposals = 1;

    uint64_t last = raftLogLastIndex();
    clusterRaftRecoverSelf(last);
    if (server.cluster->size <= 1) return;

    /* Initialize nextIndex for each peer (Raft paper §5.3). */
    mstime_t now = monotonicMs();
    dictIterator *di = dictGetSafeIterator(server.cluster->nodes);
    dictEntry *de;
    while ((de = dictNext(di)) != NULL) {
        clusterNode *peer = dictGetVal(de);
        if (peer == myself) continue;
        RAFT_NODE(peer)->next_index = last + 1;
        RAFT_NODE(peer)->match_index = 0;
        RAFT_NODE(peer)->replicating = 0;
        RAFT_NODE(peer)->acked_round = 0;
        RAFT_NODE(peer)->pending_fail_change = 0;
        /* Count vote replies as contact with the old leader. Limit backdating
         * to T/2 because it may have kept its quorum after we lost contact. */
        if (memcmp(peer->name, old_leader, CLUSTER_NAMELEN) == 0) {
            mstime_t contact = rs->last_leader_contact;
            if (RAFT_NODE(peer)->last_ack_time > contact) contact = RAFT_NODE(peer)->last_ack_time;
            mstime_t earliest = now - clusterRaftNodeTimeout() / 2;
            if (contact && contact < earliest) contact = earliest;
            RAFT_NODE(peer)->last_ack_time = contact ? contact : now;
        } else {
            RAFT_NODE(peer)->last_ack_time = now;
        }
    }
    dictReleaseIterator(di);
    /* Append a no-op entry to commit prior-term entries (§5.4.2)
     * and establish the new term in the log. */
    uint64_t noop_idx = raftLogLastIndex() + 1;
    raftLogAppend(raftLogCreate(rs->current_term, noop_idx, RAFT_ENTRY_NOOP, sdsempty()));
    /* Immediate heartbeat to assert leadership. */
    rs->last_heartbeat_sent = monotonicMs();
    clusterRaftBroadcastAppendEntries();
}

static int clusterRaftProcessRequestVoteResponse(clusterLink *link, int argc, sds *argv) {
    /* argv: VOTE <term> <granted> */
    if (argc < 3) return 1;

    clusterRaftState *rs = RAFT_STATE();
    /* Vote replies help backdate the old leader, but cannot refresh our quorum. */
    if (link->node && rs->role != RAFT_ROLE_LEADER) RAFT_NODE(link->node)->last_ack_time = monotonicMs();

    uint64_t msg_term = strtoull(argv[1], NULL, 10);
    int granted = atoi(argv[2]);

    clusterRaftMaybeStepDown(msg_term);

    if (rs->role != RAFT_ROLE_CANDIDATE) return 1;
    if (msg_term != rs->current_term) return 1;

    if (granted && link->node && nodeIsVoter(link->node)) {
        rs->votes_received++;
        int quorum = clusterRaftQuorum();
        if (rs->votes_received >= quorum) {
            clusterRaftBecomeLeader();
        }
    }
    return 1;
}

static void clusterRaftStartPreVote(void) {
    clusterRaftState *rs = RAFT_STATE();
    if (!nodeIsVoter(myself)) return;
    rs->role = RAFT_ROLE_PRE_CANDIDATE;
    rs->pre_votes_received = 1; /* Self pre-vote */
    rs->pre_vote_started = monotonicMs();
    clusterRaftRandomizeElectionTimeout();

    uint64_t candidate_term = rs->current_term + 1;
    serverLog(LL_NOTICE, "Starting Raft pre-vote (candidate term %llu).", (unsigned long long)candidate_term);

    dictIterator *di = dictGetSafeIterator(server.cluster->nodes);
    dictEntry *de;
    while ((de = dictNext(di)) != NULL) {
        clusterNode *node = dictGetVal(de);
        if (node == myself || !node->link) continue;
        if (!nodeIsVoter(node)) continue;
        clusterRaftSendPreVoteRequest(node->link, candidate_term);
    }
    dictReleaseIterator(di);

    int quorum = clusterRaftQuorum();
    if (rs->pre_votes_received >= quorum) {
        clusterRaftStartElection();
    }
}

static void clusterRaftStartElection(void) {
    clusterRaftState *rs = RAFT_STATE();
    if (!nodeIsVoter(myself)) return;
    rs->current_term++;
    rs->role = RAFT_ROLE_CANDIDATE;
    memcpy(rs->voted_for, myself->name, CLUSTER_NAMELEN);
    rs->votes_received = 1; /* Vote for self */
    clusterRaftRandomizeElectionTimeout();
    rs->election_timer_start = monotonicMs();
    rs->todo_save_config = 1;
    /* Defer sending RequestVote until after the term bump and self-vote
     * are persisted. Otherwise a crash could allow double-voting. */
    rs->todo_broadcast_vote_request = 1;

    serverLog(LL_NOTICE, "Starting Raft election (term %llu).", (unsigned long long)rs->current_term);

    /* Single-node: already have quorum. */
    int quorum = clusterRaftQuorum();
    if (rs->votes_received >= quorum) {
        clusterRaftBecomeLeader();
    }
}

/* --------------------------------------------------------------------------
 * Lifecycle
 * -------------------------------------------------------------------------- */

static void clusterRaftInit(void) {
    clusterRaftState *rs = zcalloc(sizeof(*rs));
    server.cluster->protocol_data = rs;
    rs->role = RAFT_ROLE_FOLLOWER;
    clusterRaftRandomizeElectionTimeout();
    rs->election_timer_start = monotonicMs();
    rs->pending_proposals = listCreate();
    listSetFreeMethod(rs->pending_proposals, raftPendingProposalFree);
    rs->pending_meets = listCreate();
    rs->pending_reads = listCreate();
    listSetFreeMethod(rs->pending_reads, raftPendingReadFree);
    rs->deferred_meets = listCreate();
    listSetFreeMethod(rs->deferred_meets, sdsfreeVoid);
    rs->my_last_committed_info = sdsempty();
    rs->last_node_info_check = monotonicMs();
    rs->last_repl_offsets_broadcast = monotonicMs();
    rs->todo_update_slot_coverage = 1;
    rs->shard_epochs = dictCreate(&raftShardEpochDictType);
    server.cluster->size = 0; /* Incremented by NODE_JOIN apply */
}

static void clusterRaftInitLast(void) {
    clusterListenerInit();

    /* A singleton (no peers) that has never been in a raft log is marked
     * JOINING, to prevent it from committing entries before joining a
     * cluster. Cleared when our own NODE_JOIN is applied (in a multi-node
     * cluster). A singleton that has been in a log, e.g. after the other
     * nodes were forgotten, keeps its state and elects itself, since the
     * election timeout only runs when there are other nodes. */
    clusterRaftState *rs = RAFT_STATE();
    if (rs->cluster_id == 0) {
        /* A node with state but no cluster ID doesn't know its cluster. A new
         * ID would make it drop the messages of its peers. */
        if (rs->last_applied > 0) {
            serverLog(LL_WARNING, "No cluster ID in the cluster config file. "
                                  "Upgrading a Raft cluster from a version without cluster IDs is not supported.");
            exit(1);
        }
        clusterRaftNewClusterId(); /* A new node. A restart keeps the ID, also as a singleton. */
    }
    if (dictSize(server.cluster->nodes) <= 1 && rs->last_applied == 0) {
        myself->flags |= CLUSTER_NODE_JOINING;
        server.cluster->size = 0;
    } else if (dictSize(server.cluster->nodes) == 1 && nodeIsVoter(myself)) {
        clusterRaftStartElection();
    }

    /* Fresh single-node cluster: become leader immediately. A node that
     * already applied log entries, such as after NODE_FORGET of ourselves,
     * is not a fresh singleton and stays a learner. */
    if (dictSize(server.cluster->nodes) == 1 && server.cluster->size == 0 &&
        rs->last_applied == 0) {
        myself->flags &= ~CLUSTER_NODE_LEARNER;
        rs->role = RAFT_ROLE_LEADER;
        if (rs->current_term == 0) rs->current_term = 1;
        memcpy(rs->leader, myself->name, CLUSTER_NAMELEN);
        serverLog(LL_NOTICE, "Single-node cluster: becoming Raft leader (term %llu).",
                  (unsigned long long)rs->current_term);
    }
    /* A restarted primary may have been failed over while it was offline. */
    rs->in_minority = rs->role != RAFT_ROLE_LEADER && server.cluster->size > 0;
}

/* Leader: propose NODE_FAIL for a node. If it's a primary with replicas,
 * first send REPL_OFFSETS to each replica with all sibling offsets so they
 * can rank themselves for automatic failover. */
static void clusterRaftProposeNodeFail(clusterNode *node) {
    if (!nodeIsReplica(node) && clusterNodeNumReplicas(node) > 0) {
        int num_replicas = clusterNodeNumReplicas(node);
        sds hint = wireNewMsg("REPL_OFFSETS");
        for (int r = 0; r < num_replicas; r++) {
            clusterNode *replica = clusterNodeGetReplica(node, r);
            long long roff = (replica == myself) ? clusterRaftMyReplicationOffset() : replica->repl_offset;
            hint = sdscatlen(hint, " ", 1);
            hint = sdscatlen(hint, replica->name, CLUSTER_NAMELEN);
            hint = sdscatfmt(hint, " %I", roff);
        }
        hint = wireFinishMsg(hint);

        /* Build a send block and send to remote replicas. */
        size_t hint_len = sdslen(hint);
        clusterMsgSendBlock *block = clusterAllocMsgSendBlock(hint_len);
        memcpy(block->data, hint, hint_len);
        sdsfree(hint);
        for (int r = 0; r < num_replicas; r++) {
            clusterNode *replica = clusterNodeGetReplica(node, r);
            if (replica == myself) continue;
            clusterLink *link = replica->link;
            if (link) {
                clusterRaftSendBlock(link, block);
            } else {
                serverLog(LL_WARNING, "No outbound link to replica %.40s for REPL_OFFSETS.",
                          replica->name);
            }
        }
        clusterMsgSendBlockDecrRefCount(block);
    }

    sds entry = sdsnew("NODE_FAIL ");
    entry = sdscatlen(entry, node->name, CLUSTER_NAMELEN);
    clusterRaftPropose(entry, NULL, NULL);
    sdsfree(entry);
    RAFT_NODE(node)->pending_fail_change = 1;
}

/* Leader: detect node failures and propose NODE_FAIL. */
static void clusterRaftDetectFailures(mstime_t now) {
    mstime_t node_timeout = clusterRaftNodeTimeout();

    /* Check individual nodes. */
    dictIterator *di = dictGetSafeIterator(server.cluster->nodes);
    dictEntry *de;
    while ((de = dictNext(di)) != NULL) {
        clusterNode *node = dictGetVal(de);
        if (node == myself) continue;

        /* Cron already drops stale links. Retrying a link must not count as an ACK. */
        if (nodeFailed(node)) continue;
        clusterNodeRaftData *rd = RAFT_NODE(node);
        if (rd->pending_fail_change) continue;
        if (rd->last_ack_time > 0 &&
            now - rd->last_ack_time > node_timeout) {
            serverLog(LL_NOTICE, "Node %.40s not responding, proposing NODE_FAIL.", node->name);

            clusterRaftProposeNodeFail(node);
        }
    }
    dictReleaseIterator(di);
}

/* Forward a pending proposal to the leader or append locally if we are
 * the leader. Caller must ensure leader link is available for followers. */
static void clusterRaftSendProposal(raftPendingProposal *pp, clusterLink *leader_link) {
    clusterRaftState *rs = RAFT_STATE();

    if (clusterRaftTransferSent()) return;
    pp->propose_time = monotonicMs();
    if (rs->role == RAFT_ROLE_LEADER) {
        uint64_t idx = clusterRaftAppendProposal(pp->type, sdsdup(pp->data));
        pp->min_index = idx;
        serverLog(LL_NOTICE, "Leader appended retried %s (index %llu).",
                  raftEntryTypeName(pp->type), (unsigned long long)idx);
        rs->todo_broadcast_ae = 1;
    } else {
        sds entry = sdscatfmt(sdsempty(), "%s %S",
                              raftEntryTypeName(pp->type), pp->data);
        sds msg = wireNewMsg("PROPOSE");
        msg = sdscatlen(msg, " ", 1);
        msg = sdscatlen(msg, entry, sdslen(entry));
        msg = wireFinishMsg(msg);
        clusterRaftSendMsg(leader_link, msg);
        sdsfree(entry);
    }
}

/* Retry proposals whose index has been applied. On leader change or
 * reconnect, resend all outstanding proposals since the old log may be gone. */
static void clusterRaftRetryProposals(int include_pending, bool blocked) {
    clusterRaftState *rs = RAFT_STATE();
    if (listLength(rs->pending_proposals) == 0) return;

    /* For followers/learners, check leader link once — it's the same for all entries. */
    clusterLink *leader_link = NULL;
    if (rs->role == RAFT_ROLE_FOLLOWER || rs->role == RAFT_ROLE_LEARNER) {
        clusterNode *leader = clusterLookupNode(rs->leader, CLUSTER_NAMELEN);
        if (!leader || !leader->link) {
            rs->todo_retry_proposals = 1;
            return;
        }
        leader_link = leader->link;
    }

    listIter li;
    listNode *ln;
    listRewind(rs->pending_proposals, &li);
    while ((ln = listNext(&li)) != NULL) {
        raftPendingProposal *pp = listNodeValue(ln);

        /* Already answered UNCHANGED, waiting for us to catch up. */
        if (pp->wait_index) continue;

        /* A reconnect before retry_after is applied resends the original proposal
         * without consuming a shard epoch retry. */
        bool retry_after_reached = pp->retry_after && rs->last_applied >= pp->retry_after;
        if (!retry_after_reached && !include_pending) continue;

        /* Don't retry an automatic failover against a newly elected primary.
         * Reschedule if it's still failed, in case it loses leadership again. */
        if (pp->callback == clusterRaftAutoFailoverCallback &&
            (!myself->replicaof || !nodeFailed(myself->replicaof) ||
             (leader_link && leader_link->node == myself->replicaof))) {
            clusterRaftFinishPendingProposal(ln, NULL);
            rs->todo_schedule_failover = 1;
            continue;
        }

        if (retry_after_reached && pp->stale_epoch) {
            /* Rechecks may inspect the dataset. Wait for the normal event loop. */
            if (blocked) {
                rs->todo_retry_after = 1;
                continue;
            }
            if (pp->retries == 0) {
                clusterRaftFinishPendingProposal(ln, STALE_SHARD_EPOCH_REJECTION_MSG);
                continue;
            }
            pp->retries--;
            /* No entry means error (error != NULL) or that there is no work
             * left (error == NULL). */
            sds error = NULL;
            sds entry = raftRebuildProposal(pp, &error);
            if (!entry) {
                clusterRaftFinishPendingProposal(ln, error);
                sdsfree(error);
                continue;
            }
            /* A reply predating the recheck can't confirm a different payload. */
            sdsrange(entry, strlen(raftEntryTypeName(pp->type)) + 1, -1);
            if (sdscmp(entry, pp->data)) {
                uint64_t next = max(rs->commit_index, rs->max_unchanged_index) + 1;
                pp->min_index = max(pp->min_index, next);
            }
            sdsfree(pp->data);
            pp->data = entry;
        }
        pp->retry_after = 0;

        if (rs->role == RAFT_ROLE_LEADER) {
            uint64_t same_index;
            /* The identical transition is already in the log; it will
             * complete the pending proposal when applied. */
            if (clusterRaftQuorumChangeStatus(pp->type, pp->data, &same_index) == RAFT_QC_SAME) {
                pp->min_index = same_index;
                continue;
            }

            /* Revalidate against the current log before appending. */
            raftPreValidationInfo prevalidation;
            RaftProposalResult pre_result = clusterRaftPreValidate(pp->type, pp->data, &prevalidation);
            pp->retry_after = prevalidation.retry_after;
            if (pre_result == RAFT_RESULT_UNCHANGED) {
                clusterRaftAddPendingRead(pp->type, pp->data, NULL);
                continue;
            }
            if (pre_result != RAFT_RESULT_OK) {
                if (pp->retry_after) {
                    pp->stale_epoch = pre_result == RAFT_RESULT_STALE_EPOCH;
                    clusterRaftScheduleRetryAfter();
                    continue;
                }
                if (pre_result == RAFT_RESULT_LEADER_TRANSFER && clusterRaftRequestLeaderTransfer()) continue;
                clusterRaftFinishPendingProposal(ln, raftProposalResultMsg(pre_result));
                continue;
            }
        }

        clusterRaftSendProposal(pp, leader_link);
    }
}

/* myself: RAFT_ROLE_LEARNER <=> CLUSTER_NODE_LEARNER. */
static void clusterRaftAssertLearnerRole(void) {
    clusterRaftState *rs = RAFT_STATE();
    serverAssert((rs->role == RAFT_ROLE_LEARNER) == nodeIsLearner(myself));
}

/* Drop JOINING nodes that never got NODE_JOIN and have no live link.
 * clusterConnectNodes() only connects to them until our MEET is answered.
 * If such a node also has an inbound link, drop the outbound once it is old
 * enough for the node to go idle. A node still waiting on MEET or NODE_JOIN
 * keeps a young link. MEET after HI only has outbound. A node that hasn't
 * answered our MEET is kept as long as a joiner may defer it, so that we
 * reconnect if the link drops. This assumes that the joiner has the same
 * node timeout as we do. */
static void clusterRaftReapJoiningStubs(void) {
    mstime_t now = mstime();
    mstime_t timeout = clusterRaftNodeTimeout();
    mstime_t joiner_timeout = clusterRaftJoinerTimeout();
    dictIterator *di = dictGetSafeIterator(server.cluster->nodes);
    dictEntry *de;
    while ((de = dictNext(di)) != NULL) {
        clusterNode *node = dictGetVal(de);
        if (node == myself || !(node->flags & CLUSTER_NODE_JOINING)) continue;
        if (node->inbound_link && node->link && now - node->link->ctime > timeout)
            freeClusterLink(node->link);
        if (node->link || node->inbound_link) continue;
        mstime_t max_age = (node->flags & CLUSTER_NODE_MEET) ? joiner_timeout : timeout;
        if (now - node->ctime > max_age) clusterDelNode(node);
    }
    dictReleaseIterator(di);
}

/* Append one ADD_VOTER or DEL_VOTER; not retried after a leader change. */
static void clusterRaftAppendMembershipChange(int type, clusterNode *node) {
    clusterRaftState *rs = RAFT_STATE();
    if (rs->role != RAFT_ROLE_LEADER || clusterRaftTransferSent()) return;

    sds data = sdsnewlen(node->name, CLUSTER_NAMELEN);
    raftPreValidationInfo prevalidation;
    if (clusterRaftPreValidate(type, data, &prevalidation) != RAFT_RESULT_OK) {
        sdsfree(data);
        return;
    }

    uint64_t idx = raftLogLastIndex() + 1;
    raftLogAppend(raftLogCreate(rs->current_term, idx, type, data));
    serverLog(LL_NOTICE, "Leader appended %s (index %llu).",
              raftEntryTypeName(type), (unsigned long long)idx);
    if (clusterRaftHasPeerMembers()) rs->todo_broadcast_ae = 1;
}

typedef struct {
    sds name;
    int voters;
    clusterNode *learner, *demote, *unresponsive;
    bool learner_catching_up;
} raftVoterZone;

static raftVoterZone *clusterRaftTrackVoterZone(raftVoterZone *zones, int *count, sds name) {
    if (*count < 0) return NULL;
    for (int i = 0; i < *count; i++) {
        if (!sdscmp(zones[i].name, name)) return &zones[i];
    }
    if (*count == RAFT_MAX_VOTER_ZONES) {
        *count = -1; /* Skip zone balancing for this pass. */
        return NULL;
    }
    raftVoterZone *zone = &zones[(*count)++];
    *zone = (raftVoterZone){.name = name};
    return zone;
}

/* Recompute the next voting change from the applied membership on each pass. */
static void clusterRaftReconcileVoters(mstime_t now) {
    clusterRaftState *rs = RAFT_STATE();
    if (rs->role != RAFT_ROLE_LEADER || clusterRaftTransferSent()) return;

    /* A new leader may inherit unapplied health changes without pending_fail_change set. */
    uint64_t last = raftLogLastIndex();
    for (uint64_t idx = rs->last_applied + 1; idx <= last; idx++) {
        raftLogEntry *e = raftLogGet(idx);
        if (!e) continue;
        if (e->type == RAFT_ENTRY_NODE_FAIL || e->type == RAFT_ENTRY_NODE_RECOVER) return;
        if (raftEntryAffectsQuorum(e->type, e->data)) return;
    }

    int eligible = myself->voter_policy != CLUSTER_VOTER_NO;
    int healthy_voters = eligible, responsive_voters = 1; /* The leader has its own vote. */
    bool learner_catching_up = false;
    raftVoterZone zones[RAFT_MAX_VOTER_ZONES], unzoned = {0};
    int zone_count = 0;
    clusterNode *learner = NULL, *failed_voter = NULL;
    clusterNode *demote = NULL, *unresponsive_candidate = NULL;
    dictIterator di;
    dictInitSafeIterator(&di, server.cluster->nodes);
    dictEntry *de;
    while ((de = dictNext(&di)) != NULL) {
        clusterNode *n = dictGetVal(de);
        if (n->flags & CLUSTER_NODE_JOINING) continue;
        bool willing = n->voter_policy != CLUSTER_VOTER_NO;
        raftVoterZone *zone = NULL;
        if (willing && !nodeFailed(n)) {
            zone = sdslen(n->availability_zone)
                       ? clusterRaftTrackVoterZone(zones, &zone_count, n->availability_zone)
                       : &unzoned;
            if (zone && nodeIsVoter(n)) zone->voters++;
        }
        if (n == myself) continue;
        if (willing) eligible++;
        if (nodeIsLearner(n)) {
            /* Wait for MEET to finish and the learner to catch up over a live link. */
            if (!willing || nodeFailed(n) || (n->flags & CLUSTER_NODE_MEET) ||
                !n->link || !RAFT_NODE(n)->hi_received) continue;
            if (RAFT_NODE(n)->match_index < last) {
                learner_catching_up = true;
                if (zone) zone->learner_catching_up = true;
            } else {
                if (!learner || n->voter_policy == CLUSTER_VOTER_YES) learner = n;
                if (zone && !zone->learner) zone->learner = n;
            }
            continue;
        }

        if (nodeFailed(n)) {
            failed_voter = n;
        } else if (willing) {
            healthy_voters++;
        }
        /* Election initializes last_ack_time even for silent peers. Require an
         * actual replication ACK on the current link before counting the voter as responsive. */
        clusterNodeRaftData *rd = RAFT_NODE(n);
        bool responsive = !nodeFailed(n) && n->link && rd->replicating &&
                          now - rd->last_ack_time <= server.cluster_node_timeout;
        if (responsive) responsive_voters++;

        if (n->voter_policy == CLUSTER_VOTER_YES) continue;
        if (!demote || n->voter_policy == CLUSTER_VOTER_NO) demote = n;
        if (!responsive && (!unresponsive_candidate || n->voter_policy == CLUSTER_VOTER_NO)) unresponsive_candidate = n;
        if (zone) {
            if (!zone->demote) zone->demote = n;
            if (!responsive && !zone->unresponsive) zone->unresponsive = n;
        }
    }
    dictResetIterator(&di);

    /* Count failed members toward the odd target. Keep the last voter if all members opt out. */
    int target = max(1, min(eligible, RAFT_TARGET_VOTERS));
    if (target % 2 == 0) target--;
    bool surplus = server.cluster->size > target;
    int new_quorum = (server.cluster->size - 1) / 2 + 1;
    bool balance_zones = zone_count >= 3;
    /* Preserve a responsive quorum. When shrinking across zones, prefer an
     * unresponsive auto voter before considering zone counts: demoting a
     * healthy voter while an unresponsive one keeps its vote, e.g. a voter
     * that was just promoted for balancing and disconnected before acking,
     * leaves fewer live voters than before the promotion. Balancing is tried
     * again once all voters are healthy. */
    bool only_unresponsive = responsive_voters == new_quorum ||
                             (surplus && balance_zones && unresponsive_candidate &&
                              demote->voter_policy == CLUSTER_VOTER_AUTO);
    if (only_unresponsive) demote = unresponsive_candidate;
    int source_voters = -1, destination_voters = -1, catching_up_voters = -1;
    for (int i = 0; balance_zones && i < zone_count; i++) {
        raftVoterZone *zone = &zones[i];
        if (zone->learner && learner->voter_policy == CLUSTER_VOTER_AUTO &&
            (destination_voters < 0 || zone->voters < destination_voters)) {
            learner = zone->learner;
            destination_voters = zone->voters;
        }
        if (zone->learner_catching_up && !zone->learner &&
            (catching_up_voters < 0 || zone->voters < catching_up_voters)) {
            catching_up_voters = zone->voters;
        }
        clusterNode *candidate = only_unresponsive ? zone->unresponsive : zone->demote;
        if (candidate && demote->voter_policy == CLUSTER_VOTER_AUTO && zone->voters > source_voters) {
            demote = candidate;
            source_voters = zone->voters;
        }
    }
    /* A swap must reduce the majority zone's size without moving the same
     * majority to the learner's zone. Reevaluate the demotion after ADD_VOTER applies. */
    bool rebalance = server.cluster->size == target && healthy_voters == target && responsive_voters == target &&
                     source_voters > target / 2 && destination_voters >= 0 && source_voters - destination_voters >= 2;
    bool urgent = healthy_voters < target || (learner && learner->voter_policy == CLUSTER_VOTER_YES);
    if (surplus && failed_voter) {
        /* Demote a surplus failed voter before promoting another learner. */
        demote = failed_voter;
    } else if (learner && (urgent || rebalance)) {
        /* Rebalancing can wait for a learner in a zone with fewer voters to catch up. */
        if (!urgent && catching_up_voters >= 0 && catching_up_voters < destination_voters) return;
        clusterRaftAppendMembershipChange(RAFT_ENTRY_ADD_VOTER, learner);
        return;
    } else {
        /* Prefer an unzoned auto voter unless demotion would shrink a majority zone. */
        if (demote && demote->voter_policy == CLUSTER_VOTER_AUTO) {
            clusterNode *unzoned_voter = only_unresponsive ? unzoned.unresponsive : unzoned.demote;
            if (!surplus)
                demote = NULL;
            else if (unzoned_voter && source_voters >= 0 && source_voters <= target / 2)
                demote = unzoned_voter;
        }
        /* Give a replacement time to catch up before demoting a voter that opted out. */
        if (demote && demote->voter_policy == CLUSTER_VOTER_NO && learner_catching_up) demote = NULL;
    }

    /* Let the next leader reconcile our own demotion. */
    if (myself->voter_policy == CLUSTER_VOTER_NO && clusterRaftRequestLeaderTransfer()) return;
    if (demote && responsive_voters >= new_quorum) clusterRaftAppendMembershipChange(RAFT_ENTRY_DEL_VOTER, demote);
}

static sds raftBuildFailover(clusterNode *primary) {
    uint64_t epoch = clusterGetShardEpoch(primary->shard_id);
    sds entry = sdsnew("FAILOVER ");
    entry = sdscatlen(entry, myself->name, CLUSTER_NAMELEN);
    entry = sdscatlen(entry, " ", 1);
    entry = sdscatlen(entry, primary->name, CLUSTER_NAMELEN);
    entry = sdscatlen(entry, " ", 1);
    entry = sdscatlen(entry, primary->shard_id, CLUSTER_NAMELEN);
    entry = sdscatfmt(entry, " %U", (unsigned long long)epoch);
    return entry;
}

static void raftProposeManualFailover(clusterNode *primary, mstime_t deadline, long long offset, void *ctx, void (*callback)(void *, const char *)) {
    sds entry = raftBuildFailover(primary);
    raftPendingProposal *pp = clusterRaftPropose(entry, ctx, callback);
    if (pp) {
        memcpy(pp->target, primary->name, CLUSTER_NAMELEN);
        memcpy(pp->failover.shard, primary->shard_id, CLUSTER_NAMELEN);
        pp->failover.deadline = deadline;
        pp->failover.offset = offset;
    }
    sdsfree(entry);
}

static void clusterRaftCron(void) {
    clusterRaftState *rs = RAFT_STATE();
    mstime_t now = monotonicMs();
    mstime_t node_timeout = clusterRaftNodeTimeout();

    clusterRaftAssertLearnerRole();
    /* Synchronize the handoff hold after slot-migration timeout handling. */
    clusterRaftSyncSlotChangePending();

    clusterRaftReapJoiningStubs();

    /* Disconnect dead outbound links after node_timeout/2. data_received tracks
     * the last time we got data on our outbound link (HI, AE_ACK, votes).
     * - All roles: no data received on the current connection (HI never
     *   arrived). The peer's kernel accepted our SYN but the process is frozen.
     * - Leader: no AE_ACK. last_ack_time is reset on election, giving peers
     *   time to respond to the first AE. A new link also gets node_timeout/2
     *   to get an AE_ACK through, so it isn't freed again on every cron tick
     *   while last_ack_time is still stale. */
    {
        mstime_t stale = node_timeout / 2;
        dictIterator *di = dictGetSafeIterator(server.cluster->nodes);
        dictEntry *de;
        while ((de = dictNext(di)) != NULL) {
            clusterNode *node = dictGetVal(de);
            if (node == myself || !node->link) continue;
            if (node->flags & CLUSTER_NODE_JOINING) continue;
            /* link->ctime and data_received are wall-clock (mstime) times. */
            mstime_t link_age = mstime() - node->link->ctime;
            if ((node->data_received < node->link->ctime && link_age > stale) ||
                (rs->role == RAFT_ROLE_LEADER && now - RAFT_NODE(node)->last_ack_time > stale &&
                 link_age > stale)) {
                freeClusterLink(node->link);
            }
        }
        dictReleaseIterator(di);
    }

    if (!server.debug_cluster_disable_reconnection) clusterConnectNodes();

    /* Joiner timeout: if we stepped down to join a cluster but never
     * received AE, revert to singleton leader so the admin can retry. */
    if (rs->role == RAFT_ROLE_JOINER && now - rs->joiner_since > clusterRaftJoinerTimeout()) {
        serverLog(LL_NOTICE, "Joiner timed out waiting to be added, reverting to singleton leader.");
        rs->role = RAFT_ROLE_LEADER;
        rs->current_term++;
        memcpy(rs->voted_for, myself->name, CLUSTER_NAMELEN);
        memcpy(rs->leader, myself->name, CLUSTER_NAMELEN);
    }

    if (dictSize(server.cluster->nodes) > 1) {
        /* Keep the random draw stable but follow CONFIG SET just like the heartbeat interval. */
        mstime_t election_timeout = node_timeout / 2 + rs->election_random % (node_timeout / 4);
        if (nodeIsVoter(myself) &&
            (rs->role == RAFT_ROLE_FOLLOWER || rs->role == RAFT_ROLE_CANDIDATE) &&
            now - rs->election_timer_start > election_timeout) {
            clusterRaftStartPreVote();
        }

        if (rs->role == RAFT_ROLE_PRE_CANDIDATE &&
            now - rs->pre_vote_started > election_timeout) {
            rs->role = RAFT_ROLE_FOLLOWER;
            clusterRaftRandomizeElectionTimeout();
            rs->election_timer_start = now;
        }

        if (rs->role == RAFT_ROLE_LEADER &&
            !clusterRaftLeaderHasFreshQuorum(now)) {
            clusterRaftStepDown(now, "lost quorum freshness");
        }

        if (clusterRaftEnterMinorityIfNeeded(now)) {
            clusterNode *leader = clusterLookupNode(rs->leader, CLUSTER_NAMELEN);
            if (leader && leader->inbound_link) freeClusterLink(leader->inbound_link);
        }

        /* Give up and stay leader. The proposer retries or times out. */
        if (rs->transfer_deadline && now > rs->transfer_deadline) {
            if (rs->role == RAFT_ROLE_LEADER && rs->transfer_term == rs->current_term && !rs->transfer_sent) {
                serverLog(LL_NOTICE, "Leadership transfer aborted: %.40s did not catch up in time.",
                          rs->transfer_target);
            }
            /* Append what was held back while TIMEOUT_NOW was pending. */
            if (rs->transfer_sent) rs->todo_retry_proposals = 1;
            rs->transfer_deadline = 0;
        }

        /* Expire stale pending proposals to prevent unbounded buildup
         * during prolonged partitions. The timeout covers failure detection
         * and allows time for the election and commit after the last
         * time the proposal was sent; a resend to a new leader restarts it.
         * The cap bounds the total time if the leader keeps changing.
         *
         * NODE_JOIN for a node we invited only has the cap. The node already
         * got our WELCOME or ADD_ME, so nobody asks again if it's dropped,
         * and an election may take longer than the timeout, e.g. when the
         * leader is the node that was reset. A joiner that gives up waiting
         * before then still joins, see clusterRaftMaybeTakeClusterId(). */
        if (listLength(rs->pending_proposals) > 0) {
            mstime_t timeout = clusterRaftScaledTimeout(node_timeout, 2);
            mstime_t cap = clusterRaftScaledTimeout(node_timeout, 5);
            listIter ei;
            listNode *eln;
            listRewind(rs->pending_proposals, &ei);
            while ((eln = listNext(&ei)) != NULL) {
                raftPendingProposal *pp = listNodeValue(eln);
                if ((!pp->invite && now - pp->propose_time > timeout) || now - pp->ctime > cap) {
                    serverLog(LL_NOTICE, "Expiring stale proposal %s after %lldms.",
                              raftEntryTypeName(pp->type), (long long)(now - pp->ctime));
                    clusterRaftFinishPendingProposal(eln, "-TIMEOUT Cluster consensus not reached in time");
                }
            }
        }

        /* Periodically check if our NODE_INFO diverged from what was last
         * committed (e.g. a CONFIG SET succeeded but the proposal timed
         * out). Re-propose if needed. Check every 10 seconds. */
        if (now - rs->last_node_info_check > 10000) {
            rs->last_node_info_check = now;
            sds current = clusterRaftBuildMyNodeInfo();
            if (sdscmp(current, rs->my_last_committed_info) != 0) {
                serverLog(LL_NOTICE, "NODE_INFO diverged from last commit. Re-proposing.");
                serverLog(LL_NOTICE, "Old committed and new proposed node-info: %s -> %s",
                          rs->my_last_committed_info, current);
                clusterRaftUpdateMyself(0);
            }
            sdsfree(current);
        }

        /* Leader */
        if (rs->role == RAFT_ROLE_LEADER) {
            if (now - rs->last_heartbeat_sent >= clusterRaftHeartbeatInterval(node_timeout)) {
                rs->last_heartbeat_sent = now;
                clusterRaftBroadcastAppendEntries();
            }

            /* Broadcast all replication offsets every 10s so
             * followers have accurate data for CLUSTER SLOTS/SHARDS. */
            long long my_offset = clusterRaftMyReplicationOffset();
            if (now - rs->last_repl_offsets_broadcast > REPL_OFFSETS_BROADCAST_PERIOD_MS) {
                rs->last_repl_offsets_broadcast = now;
                clusterMsgSendBlock *block = clusterRaftBuildAllOffsetsMsg();
                if (block) {
                    dictIterator *di = dictGetSafeIterator(server.cluster->nodes);
                    dictEntry *de;
                    while ((de = dictNext(di)) != NULL) {
                        clusterNode *n = dictGetVal(de);
                        if (n == myself || !n->link) continue;
                        clusterRaftSendBlock(n->link, block);
                    }
                    dictReleaseIterator(di);
                    clusterMsgSendBlockDecrRefCount(block);
                }
            } else {
                /* Broadcast leader's own offset on 0 -> non-zero transition. */
                if (myself->repl_offset == 0 && my_offset > 0) {
                    clusterRaftBroadcastNodeOffset(myself, my_offset);
                }
            }
            myself->repl_offset = my_offset;
            clusterRaftDetectFailures(now);
            clusterRaftReconcileVoters(now);
        }
    }

    /* Coordinated manual failover: check if replication caught up. */
    if (rs->mf_end) {
        if (now > rs->mf_end) {
            /* Timeout. */
            serverLog(LL_NOTICE, "Manual failover timed out.");
            if (rs->mf_callback) rs->mf_callback(rs->mf_ctx, "manual failover timed out");
            rs->mf_end = 0;
            rs->mf_ctx = NULL;
            rs->mf_callback = NULL;
            /* On the primary, writes were paused. */
            unpauseActions(PAUSE_DURING_FAILOVER);
        } else if (nodeIsReplica(myself) && myself->replicaof && server.repl_state == REPL_STATE_CONNECTED &&
                   rs->mf_primary_offset != -1 && replicationGetReplicaOffset() == rs->mf_primary_offset) {
            raftProposeManualFailover(myself->replicaof, rs->mf_end, rs->mf_primary_offset, rs->mf_ctx, rs->mf_callback);
            rs->mf_end = 0;
            rs->mf_ctx = NULL;
            rs->mf_callback = NULL;
            serverLog(LL_NOTICE, "Replication caught up, proposing FAILOVER.");
        }
    }

    /* Automatic failover: propose FAILOVER when our scheduled time arrives. */
    if (rs->failover_time && now >= rs->failover_time) {
        if (!nodeIsReplica(myself) || !myself->replicaof || !nodeFailed(myself->replicaof)) {
            /* The primary recovered or we are no longer its replica. */
            rs->failover_time = 0;
        } else if (server.cluster_replica_no_failover == CLUSTER_REPLICA_NO_FAILOVER_IF_EMPTY &&
                   clusterRaftMyReplicationOffset() == 0) {
            /* Promoting an empty replica would lose all the data of the
             * shard. Stay pending and check again on the next cron. */
            static mstime_t last_log_time = 0;
            if (now - last_log_time >= 1000) {
                last_log_time = now;
                serverLog(LL_NOTICE, "Currently unable to failover: Replication offset is 0 and no data has "
                                     "been received from the primary. Please check the "
                                     "'cluster-replica-no-failover' configuration option.");
            }
        } else if (!nodeCantFailover(myself) && clusterReplicaDataTooOld()) {
            /* Stay pending and check again on the next cron, since the factor
             * can be changed at runtime. */
            static mstime_t last_log_time = 0;
            if (now - last_log_time >= 10000) {
                last_log_time = now;
                serverLog(LL_NOTICE, "Currently unable to failover: Disconnected from primary for longer than "
                                     "allowed. Please check the 'cluster-replica-validity-factor' "
                                     "configuration option.");
            }
        } else if (!nodeCantFailover(myself) &&
                   memcmp(myself->replicaof->name, rs->leader, CLUSTER_NAMELEN) != 0) {
            /* Stay pending while failover is disabled or our primary is the
             * leader waiting for its own NODE_RECOVER to commit. */
            rs->failover_time = 0;
            clusterNode *primary = myself->replicaof;
            serverLog(LL_NOTICE, "Automatic failover: proposing FAILOVER for primary %.40s.",
                      primary->name);
            sds entry = raftBuildFailover(primary);
            clusterRaftPropose(entry, NULL, clusterRaftAutoFailoverCallback);
            sdsfree(entry);
        }
    }
}

static void clusterRaftUpdateState(void) {
    clusterRaftState *rs = RAFT_STATE();
    /* A rejoining leader learns about prior failovers when its election NOOP commits. */
    if (rs->role == RAFT_ROLE_LEADER && (server.cluster->size <= 1 || rs->snapshot_term == rs->current_term))
        rs->in_minority = 0;

    bool was_minority = server.cluster->fail_reason == CLUSTER_FAIL_MINORITY_PARTITION;
    if (!rs->todo_update_slot_coverage && rs->in_minority == was_minority) return;
    rs->todo_update_slot_coverage = 0;

    int reason = CLUSTER_FAIL_NONE;
    if (rs->in_minority) {
        reason = CLUSTER_FAIL_MINORITY_PARTITION;
    } else if (nodeFailed(myself) && myself->numslots > 0) {
        reason = CLUSTER_FAIL_SELF;
    } else if (server.cluster_require_full_coverage) {
        for (int j = 0; j < CLUSTER_SLOTS; j++) {
            if (server.cluster->slots[j] == NULL ||
                nodeFailed(server.cluster->slots[j])) {
                reason = CLUSTER_FAIL_NOT_FULL_COVERAGE;
                break;
            }
        }
    }
    if (was_minority && !rs->in_minority) {
        serverLog(LL_NOTICE, "No longer part of a minority partition.");
        rs->last_node_info_check = 0; /* Our NODE_INFO proposal may have expired. Check in the next cron. */
    }
    if (reason != server.cluster->fail_reason) clusterLogFailReason(reason);
    server.cluster->fail_reason = reason;
    server.cluster->state = reason == CLUSTER_FAIL_NONE ? CLUSTER_OK : CLUSTER_FAIL;
}

static void clusterRaftBeforeSleep(bool blocked) {
    clusterRaftState *rs = RAFT_STATE();
    /* The reset frees what a busy script or module is using. */
    if (!blocked) clusterRaftFinishReset();
    clusterRaftSyncSlotChangePending();

    if (rs->todo_connect_nodes) {
        rs->todo_connect_nodes = 0;
        clusterConnectNodes();
    }

    if (rs->todo_save_config ||
        (rs->todo_persist_log &&
         rs->last_applied - rs->last_rewrite_applied >= RAFT_LOG_REWRITE_THRESHOLD)) {
        rs->todo_save_config = 0;
        rs->todo_persist_log = 0;
        clusterSaveConfigOrDie(1);
        rs->last_rewrite_applied = rs->last_applied;
    } else if (rs->todo_persist_log) {
        /* A failed append may have left a torn tail. Replace the file
         * before sending AE_ACK. */
        if (clusterRaftPersistNewLogEntries(rs->persist_log_from) == C_ERR) {
            clusterSaveConfigOrDie(1);
            rs->last_rewrite_applied = rs->last_applied;
        }
        rs->todo_persist_log = 0;
    }
    /* Only trim once new entries are persisted. An incremental append only
     * writes the entries still in the log. */
    raftLogTrimApplied();

    /* Singleton leader: commit after persistence (quorum = 1). */
    if (rs->role == RAFT_ROLE_LEADER && server.cluster->size <= 1 &&
        raftLogLastIndex() > rs->commit_index) {
        rs->commit_index = raftLogLastIndex();
        raftApplyCommitted();
        /* If we have any peer member (voter or learner), replicate the new commit index. */
        if (clusterRaftHasPeerMembers()) rs->todo_broadcast_ae = 1;
    }

    /* Reconfigure replication before acking, so that the ack and the
     * failover ranking below see our offset after a SET_REPLICA_OF, e.g. 0
     * after moving to another shard, not the offset from before it. */
    if (rs->todo_update_replication) {
        rs->todo_update_replication = 0;
        rs->todo_check_replication_address = 0;
        /* Set when SET_REPLICA_OF or a snapshot moved myself to another
         * shard. myself is already in the new shard by now. */
        int full_sync = rs->todo_full_sync;
        rs->todo_full_sync = 0;
        if (nodeIsReplica(myself) && myself->replicaof) {
            clusterNode *primary = myself->replicaof;
            /* Only call clusterSetPrimary if the target's address changed, or
             * if we moved to another shard at the same address, e.g. another
             * node took over that address. */
            if (full_sync || clusterRaftReplicationTargetChanged(primary->ip, getNodeDefaultReplicationPort(primary))) {
                if (memcmp(myself->shard_id, primary->shard_id, CLUSTER_NAMELEN) != 0) full_sync = 1;
                clusterSetPrimary(primary, full_sync, full_sync);
            }
        } else if (nodeIsPrimary(myself) && server.primary_host) {
            replicationUnsetPrimary();
        }
    } else if (!blocked && rs->todo_check_replication_address) {
        rs->todo_check_replication_address = 0;
        clusterNode *primary = myself->replicaof;
        if (nodeIsReplica(myself) && primary) {
            int port = getNodeDefaultReplicationPort(primary);
            if (primary->ip[0] && port > 0 && port <= UINT16_MAX &&
                clusterRaftReplicationTargetChanged(primary->ip, port)) {
                clusterRaftCancelManualFailover();
                replicationSetPrimary(primary->ip, port, 0, false);
            }
        }
    }

    /* Keep myself->repl_offset up to date for CLUSTER SLOTS/SHARDS. */
    if (nodeIsReplica(myself)) {
        myself->repl_offset = replicationGetReplicaOffset();
    }

    /* We need to send only a verified response
     * If our term has been bumped, we should not send a verified ack from a past term */
    if (rs->todo_send_ae_ack) {
        rs->todo_send_ae_ack = 0;
        clusterNode *leader = clusterLookupNode(rs->leader, CLUSTER_NAMELEN);
        /* AE arrives on the inbound link (leader connects to us). */
        clusterLink *link = leader ? (leader->inbound_link ? leader->inbound_link : leader->link) : NULL;
        if (link && rs->ae_ack_term == rs->current_term) {
            clusterRaftSendAppendEntriesResponse(link, rs->ae_ack_term, rs->ae_ack_index, 1);
        }
    }

    if (rs->todo_send_vote_response) {
        rs->todo_send_vote_response = 0;
        /* Send granted vote response to the candidate we voted for. */
        clusterNode *candidate = clusterLookupNode(rs->voted_for, CLUSTER_NAMELEN);
        clusterLink *link = candidate ? (candidate->inbound_link ? candidate->inbound_link : candidate->link) : NULL;
        if (link) {
            clusterRaftSendVoteResponse(link, rs->current_term, 1);
        }
    }

    if (rs->todo_broadcast_vote_request) {
        rs->todo_broadcast_vote_request = 0;
        dictIterator *di = dictGetSafeIterator(server.cluster->nodes);
        dictEntry *de;
        while ((de = dictNext(di)) != NULL) {
            clusterNode *node = dictGetVal(de);
            if (node == myself || !node->link) continue;
            if (!nodeIsVoter(node)) continue;
            clusterRaftSendRequestVote(node->link);
        }
        dictReleaseIterator(di);
    }

    if (rs->todo_broadcast_ae) {
        rs->todo_broadcast_ae = 0;
        if (rs->role == RAFT_ROLE_LEADER) clusterRaftBroadcastAppendEntries();
    }
    if (rs->todo_send_needed_offsets) {
        rs->todo_send_needed_offsets = 0;
        if (rs->role == RAFT_ROLE_LEADER) clusterRaftSendNeededOffsets();
    }
    clusterRaftProcessPendingReads();

    if (rs->todo_retry_proposals || rs->todo_retry_after) {
        int include_pending = rs->todo_retry_proposals;
        rs->todo_retry_proposals = 0;
        rs->todo_retry_after = 0;
        clusterRaftRetryProposals(include_pending, blocked);
    }

    clusterRaftUpdateState();

    if (rs->todo_lost_last_slot) {
        rs->todo_lost_last_slot = 0;
        clusterNode *target = clusterLookupNode(rs->lost_last_slot_target, CLUSTER_NAMELEN);
        /* Follow the slots if the target failed over since. */
        if (target) target = clusterNodeGetPrimary(target);
        clusterNode *my_primary = clusterNodeGetPrimary(myself);
        /* Skip if a later entry already changed it, e.g. we got slots back. */
        if (target && my_primary && my_primary->numslots == 0 && target != my_primary && target->numslots > 0) {
            clusterHandleLostLastSlot(target);
        }
    }

    if (rs->todo_schedule_failover) {
        rs->todo_schedule_failover = 0;
        /* Schedule automatic failover if my primary is still failed. */
        if (nodeIsReplica(myself) && myself->replicaof && nodeFailed(myself->replicaof)) {
            long long my_offset = replicationGetReplicaOffset();
            int rank = 0;
            for (int r = 0; r < clusterNodeNumReplicas(myself->replicaof); r++) {
                clusterNode *sibling = clusterNodeGetReplica(myself->replicaof, r);
                if (sibling == myself || nodeCantFailover(sibling)) continue;
                if (sibling->repl_offset > my_offset) rank++;
                if (sibling->repl_offset != my_offset) continue;
                /* Replication offset is the same. Check replica priority. */
                if (sibling->replica_priority < myself->replica_priority) rank++;
                if (sibling->replica_priority != myself->replica_priority) continue;
                /* Replica priority is the same. Lexicographically compare node id. */
                if (memcmp(sibling->name, myself->name, CLUSTER_NAMELEN) < 0) rank++;
            }
            mstime_t delay = rank * 1000;
            if (server.debug_cluster_failover_delay >= 0) delay += server.debug_cluster_failover_delay;
            rs->failover_time = monotonicMs() + delay;
            /* The parenthesized part matches the gossip election log, so tests
             * can check the rank and offset the same way for both. */
            serverLog(LL_NOTICE,
                      "Primary %.40s failed, scheduling failover in %lld milliseconds "
                      "(rank #%d, offset %lld, replica priority %u).",
                      myself->replicaof->name, (long long)delay, rank, my_offset, myself->replica_priority);
        }
    }
}

static void clusterRaftPrepareShutdown(void) {
    clusterRaftState *rs = RAFT_STATE();
    if (rs->role != RAFT_ROLE_LEADER || server.cluster->size <= 1) return;

    clusterNode *best = clusterRaftSelectTransferTarget();
    if (best) {
        sds msg = wireNewMsg("TIMEOUT_NOW");
        msg = sdscatfmt(msg, " %U", (unsigned long long)rs->current_term);
        msg = wireFinishMsg(msg);
        clusterRaftSendMsg(best->link, msg);
        /* Flush immediately so the message reaches the target even if
         * the server exits right after (SHUTDOWN NOW). */
        clusterWriteHandler(best->link->conn);
        serverLog(LL_NOTICE, "Leadership transfer: sent TIMEOUT_NOW to %.40s.", best->name);
    }
}

static void clusterRaftHandleServerShutdown(void) {
    /* Compact the log on disk so restart is fast. */
    clusterSaveConfigOrDie(1);

    clusterRaftState *rs = RAFT_STATE();
    /* Free pending proposals. */
    listIter li;
    listNode *ln;
    listRelease(rs->pending_proposals);
    /* Free pending meets. */
    listRewind(rs->pending_meets, &li);
    while ((ln = listNext(&li)) != NULL) {
        raftPendingMeet *pm = listNodeValue(ln);
        zfree(pm);
    }
    listRelease(rs->pending_meets);
    listRelease(rs->deferred_meets);
    zfree(rs->pending_reset);
    listRelease(rs->pending_reads);
    /* Free raft log. */
    for (uint64_t i = 0; i < rs->log_count; i++) {
        sdsfree(rs->log[i]->data);
        zfree(rs->log[i]);
    }
    zfree(rs->log);
    sdsfree(rs->my_last_committed_info);
    dictRelease(rs->shard_epochs);
    zfree(rs);
    server.cluster->protocol_data = NULL;
}

/* --------------------------------------------------------------------------
 * Message handling
 * -------------------------------------------------------------------------- */

static uint32_t clusterRaftValidateMessageHeader(char *header) {
    if (memcmp(header, "RAFT", 4) != 0) return 0;
    uint32_t totlen;
    memcpy(&totlen, header + 4, 4);
    totlen = ntohl(totlen);
    if (totlen < RAFT_HDR_SIZE) return 0;
    return totlen;
}

static int clusterRaftProcessMessage(struct clusterLink *link) {
    RAFT_STATE()->stats_messages_received++;
    RAFT_STATE()->stats_bytes_received += link->rcvbuf_len;

    /* Track data received on outbound links only. Each node manages its own
     * outbound link; if it goes silent we must detect and reconnect. The
     * inbound link is the peer's responsibility. */
    if (link->node && !link->inbound) link->node->data_received = mstime();

    /* Parse the text payload after the binary header.
     * Split by \n first (AE messages have entry lines), then split
     * the first line by space for the header fields. */
    size_t payload_len = link->rcvbuf_len - RAFT_HDR_SIZE;
    sds payload = sdsnewlen(link->rcvbuf + RAFT_HDR_SIZE, payload_len);
    int line_count;
    sds *lines = sdssplitlen(payload, sdslen(payload), "\n", 1, &line_count);
    sdsfree(payload);

    int ret = 1;
    if (lines == NULL || line_count < 1) goto done;

    int argc;
    sds *argv = sdssplitlen(lines[0], sdslen(lines[0]), " ", 1, &argc);
    if (argv == NULL || argc < 1) {
        if (argv) sdsfreesplitres(argv, argc);
        goto done;
    }

    RAFT_STATE()->processing_link = link;
    clusterRaftMaybeTakeClusterId(link, argc, argv);
    if (!strcasecmp(argv[0], "HELLO")) {
        ret = clusterRaftProcessHello(link, argc, argv);
    } else if (!strcasecmp(argv[0], "HI")) {
        ret = clusterRaftProcessHi(link, argc, argv);
    } else if (!strcasecmp(argv[0], "MEET")) {
        ret = clusterRaftProcessMeet(link, argc, argv);
    } else if (!strcasecmp(argv[0], "ADD_ME")) {
        ret = clusterRaftProcessAddme(link, argc, argv);
    } else if (!strcasecmp(argv[0], "WELCOME")) {
        ret = clusterRaftProcessWelcome(link, argc, argv);
    } else if (!strcasecmp(argv[0], "MEET_REJECTED")) {
        ret = clusterRaftProcessMeetRejected(link, argc, argv);
    } else if (!strcasecmp(argv[0], "JOINED")) {
        ret = clusterRaftProcessJoined(link, argc, argv);
    } else if (!link->node || RAFT_NODE(link->node)->cluster_id != RAFT_STATE()->cluster_id) {
        /* From another cluster, by the cluster ID in the sender's HELLO, HI
         * or JOINED, such as one we left with CLUSTER RESET, or one that we
         * haven't joined yet. Only the join handshake above is accepted, and
         * AE or INSTALL_SNAPSHOT that makes us join, see
         * clusterRaftMaybeTakeClusterId(). */
        serverLog(LL_DEBUG, "Ignoring %s from another cluster.", argv[0]);
    } else if (!strcasecmp(argv[0], "PROPOSE")) {
        ret = clusterRaftProcessPropose(link, argc, argv);
    } else if (!strcasecmp(argv[0], "REJECT")) {
        ret = clusterRaftProcessReject(link, argc, argv);
    } else if (!strcasecmp(argv[0], "UNCHANGED")) {
        ret = clusterRaftProcessUnchanged(link, argc, argv);
    } else if (!strcasecmp(argv[0], "AE")) {
        ret = clusterRaftProcessAppendEntries(link, argc, argv, lines + 1, line_count - 1);
    } else if (!strcasecmp(argv[0], "INSTALL_SNAPSHOT")) {
        ret = clusterRaftProcessInstallSnapshot(link, argc, argv, lines + 1, line_count - 1);
    } else if (!strcasecmp(argv[0], "AE_ACK")) {
        ret = clusterRaftProcessAppendEntriesResponse(link, argc, argv);
    } else if (!strcasecmp(argv[0], "PRE_VOTE_REQ")) {
        ret = clusterRaftProcessPreVoteRequest(link, argc, argv);
    } else if (!strcasecmp(argv[0], "PRE_VOTE")) {
        ret = clusterRaftProcessPreVoteResponse(link, argc, argv);
    } else if (!strcasecmp(argv[0], "VOTE_REQ")) {
        ret = clusterRaftProcessRequestVote(link, argc, argv);
    } else if (!strcasecmp(argv[0], "VOTE")) {
        ret = clusterRaftProcessRequestVoteResponse(link, argc, argv);
    } else if (!strcasecmp(argv[0], "TIMEOUT_NOW") && argc >= 2) {
        /* Leader transfer: immediately start an election. */
        uint64_t term = strtoull(argv[1], NULL, 10);
        clusterRaftState *rs = RAFT_STATE();
        if (nodeIsVoter(myself) && term >= rs->current_term && rs->role == RAFT_ROLE_FOLLOWER) {
            serverLog(LL_NOTICE, "Received TIMEOUT_NOW (term %llu), starting election.",
                      (unsigned long long)term);
            clusterRaftStartElection();
            if (rs->pending_reset) rs->pending_reset->got_leadership = true;
        }
    } else if (!strcasecmp(argv[0], "FAILOVER_PREPARE")) {
        /* Primary side: pause writes for coordinated failover. */
        if (link->node && nodeIsReplica(link->node) && link->node->replicaof == myself &&
            !RAFT_STATE()->pending_reset) {
            clusterRaftState *rs = RAFT_STATE();
            rs->mf_end = monotonicMs() + server.cluster_mf_timeout;
            /* The pause end is compared with server.mstime, not the monotonic clock. */
            pauseActions(PAUSE_DURING_FAILOVER,
                         server.mstime + (server.cluster_mf_timeout * CLUSTER_MF_PAUSE_MULT),
                         PAUSE_ACTIONS_CLIENT_WRITE_SET);
            serverLog(LL_NOTICE, "Manual failover requested by replica %.40s, pausing writes.",
                      link->node->name);
            /* Tell the replica the offset at which writes were paused, so it
             * knows when it has received all of the primary's writes. */
            sds msg = wireNewMsg("FAILOVER_PAUSED");
            msg = sdscatfmt(msg, " %I", server.primary_repl_offset);
            msg = wireFinishMsg(msg);
            clusterRaftSendMsg(link, msg);
        }
    } else if (!strcasecmp(argv[0], "FAILOVER_PAUSED") && argc >= 2) {
        /* Replica side: the primary paused writes at this offset. */
        clusterRaftState *rs = RAFT_STATE();
        if (rs->mf_end && nodeIsReplica(myself) && link->node && link->node == myself->replicaof) {
            rs->mf_primary_offset = strtoll(argv[1], NULL, 10);
            serverLog(LL_NOTICE, "Primary paused writes at offset %lld for manual failover.", rs->mf_primary_offset);
        }
    } else if (!strcasecmp(argv[0], "REPL_OFFSETS") && argc >= 3) {
        /* Leader broadcasts replication offsets for a set of nodes.
         * argv: REPL_OFFSETS <node-id> <offset> ...
         * Update node->repl_offset for CLUSTER SLOTS/SHARDS health.
         * If my primary is failed, compute failover rank from sibling offsets. */

        /* Update repl_offset for all mentioned nodes. */
        for (int i = 1; i + 1 < argc; i += 2) {
            clusterNode *node = clusterLookupNode(argv[i], sdslen(argv[i]));
            if (node && node != myself) {
                node->repl_offset = strtoll(argv[i + 1], NULL, 10);
            }
        }
    } else if (!strcasecmp(argv[0], "PUBLISH") && argc >= 4) {
        /* PUBLISH <sharded> <chan_len> <msg_len>
         * Followed by raw binary payload (channel + message) after the
         * newline. We read directly from the receive buffer to handle
         * binary-safe data containing spaces, newlines, or nulls. */
        int sharded = atoi(argv[1]);
        RAFT_STATE()->stats_publish_messages_received++;
        RAFT_STATE()->stats_pubsub_bytes_received += link->rcvbuf_len;
        size_t chan_len = strtoull(argv[2], NULL, 10);
        size_t msg_len = strtoull(argv[3], NULL, 10);
        /* Payload starts after the first \n in the raw buffer. */
        char *buf = link->rcvbuf + RAFT_HDR_SIZE;
        size_t buf_len = link->rcvbuf_len - RAFT_HDR_SIZE;
        char *nl = memchr(buf, '\n', buf_len);
        if (nl && chan_len + msg_len >= chan_len &&
            (size_t)(buf + buf_len - nl - 1) >= chan_len + msg_len) {
            char *payload = nl + 1;
            robj *chan = createStringObject(payload, chan_len);
            robj *pmsg = createStringObject(payload + chan_len, msg_len);
            pubsubPublishMessage(chan, pmsg, sharded);
            decrRefCount(chan);
            decrRefCount(pmsg);
        }
    } else if (!strcasecmp(argv[0], "MODULE") && argc >= 4) {
        /* MODULE <module_id> <type> <len>\n<payload> */
        uint64_t module_id = strtoull(argv[1], NULL, 10);
        uint8_t type = atoi(argv[2]);
        uint32_t len = strtoull(argv[3], NULL, 10);
        char *buf = link->rcvbuf + RAFT_HDR_SIZE;
        size_t buf_len = link->rcvbuf_len - RAFT_HDR_SIZE;
        char *nl = memchr(buf, '\n', buf_len);
        if (nl && (size_t)(buf + buf_len - nl - 1) >= len) {
            moduleCallClusterReceivers(link->node ? link->node->name : "",
                                       module_id, type, (const unsigned char *)(nl + 1), len);
            RAFT_STATE()->stats_module_messages_received++;
            RAFT_STATE()->stats_module_bytes_received += link->rcvbuf_len;
        }
    } else {
        serverLog(LL_WARNING, "Unknown Raft message: %s", argv[0]);
    }

    sdsfreesplitres(argv, argc);
done:
    RAFT_STATE()->processing_link = NULL;
    if (lines) sdsfreesplitres(lines, line_count);
    return ret;
}

/* Unblock all CLUSTER MEET clients that wait for this node. Before HI they
 * wait for a handshake node, so also match its address, but not for an error,
 * which may be for another node that had the address before. */
static void clusterRaftUnblockMeets(clusterNode *node, const char *error) {
    list *meets = RAFT_STATE()->pending_meets;
    listIter li;
    listNode *ln;
    listRewind(meets, &li);
    while ((ln = listNext(&li)) != NULL) {
        raftPendingMeet *pm = listNodeValue(ln);
        bool same_addr = nodeInHandshake(pm->node) && !strcmp(pm->node->ip, node->ip) && pm->node->cport == node->cport;
        if (pm->node != node && (error || !same_addr)) continue;
        listDelNode(meets, ln);
        pm->callback(pm->ctx, error);
        zfree(pm);
    }
}

/* The AEs and INSTALL_SNAPSHOTs sent to a follower on its outbound link are
 * lost with it, so resend from its last acknowledged entry. Done when the link
 * is freed, since a new link may take long to connect, e.g. a TLS handshake
 * with a paused process. */
static void clusterRaftOnLinkFree(struct clusterLink *link) {
    if (link->node->link != link) return;
    clusterNodeRaftData *rd = RAFT_NODE(link->node);
    /* It didn't answer, so try its other address next. */
    if (!rd->hi_received && rd->hint_cport) rd->use_hint = !rd->use_hint;
    rd->hi_received = 0;
    rd->last_snapshot_time = 0;
    if (rd->replicating) {
        rd->replicating = 0;
        rd->next_index = rd->match_index + 1;
    }
}

static void clusterRaftPostConnect(struct clusterLink *link) {
    if (myself->ip[0] == '\0' && server.cluster_announce_ip == NULL) {
        connAddrSockName(link->conn, myself->ip, sizeof(myself->ip), NULL);
        serverLog(LL_NOTICE, "IP address for this node updated to %s", myself->ip);
    }
    clusterRaftSendGreeting(link, "HELLO");
    /* HELLO goes first, since the peer drops other messages until it knows
     * who we are. Some may have been queued while connecting, e.g. a proposal
     * to the leader. Nothing has been written yet. */
    listRotateTailToHead(link->send_msg_queue);
    /* Also after a reconnect, since the answer may have been lost with the link. */
    if (link->node && (link->node->flags & CLUSTER_NODE_MEET)) {
        clusterRaftSendMeet(link);
    }
}

/* --------------------------------------------------------------------------
 * Config updates — broadcast metadata changes through Raft log
 * -------------------------------------------------------------------------- */

/* Build the NODE_INFO data string for myself: "<node-id> <address> <flags>".
 * Caller must sdsfree() the result. */
static sds clusterRaftBuildMyNodeInfo(void) {
    sds s = sdscatlen(sdsempty(), myself->name, CLUSTER_NAMELEN);
    s = sdscatlen(s, " ", 1);
    s = clusterNodeAppendAddressStringNoShardId(s, myself, server.tls_cluster);
    s = sdscatlen(s, " ", 1);
    s = sdscat(s, (myself->flags & CLUSTER_NODE_NOFAILOVER) ? "nofailover" : "noflags");
    return s;
}

static void clusterRaftUpdateMyself(int old_flags) {
    UNUSED(old_flags);
    /* Clear cached CLUSTER SLOTS immediately — our address/hostname
     * has already changed in the config layer. */
    clearCachedClusterSlotsResponse();
    /* Don't propose NODE_INFO before our own NODE_JOIN is in the log,
     * or if our IP is not yet known. At startup, the config is applied before
     * a new node is marked JOINING, so check last_applied too. */
    if (RAFT_STATE()->last_applied == 0 || (myself->flags & CLUSTER_NODE_JOINING) || myself->ip[0] == '\0') return;
    /* Propose NODE_INFO to propagate the change to other nodes. */
    sds data = clusterRaftBuildMyNodeInfo();
    sds entry = sdsnew("NODE_INFO ");
    entry = sdscatsds(entry, data);
    sdsfree(data);
    clusterRaftPropose(entry, NULL, NULL);
    sdsfree(entry);
}

static void clusterRaftScheduleUpdateState(void) {
    RAFT_STATE()->todo_update_slot_coverage = 1;
}

/* --------------------------------------------------------------------------
 * Node serialization (nodes.conf)
 * -------------------------------------------------------------------------- */

static void clusterRaftInitNodeData(clusterNode *node) {
    node->protocol_data = zcalloc(sizeof(clusterNodeRaftData));
}

static void clusterRaftFreeNodeData(clusterNode *node) {
    /* Nobody is left to answer our MEET, e.g. the handshake timed out. */
    clusterRaftUnblockMeets(node, "No answer from the node");
    zfree(node->protocol_data);
}

/* For raft, the config_epoch field in nodes.conf stores the shard epoch.
 * ping_sent and pong_received have no meaning in raft (no gossip). */
static void clusterRaftGetNodePingPongEpoch(clusterNode *node, long long *ping_sent, long long *pong_received, uint64_t *config_epoch) {
    *ping_sent = 0;
    *pong_received = 0;
    *config_epoch = clusterGetShardEpoch(node->shard_id);
}

/* On load, the config_epoch field is the shard epoch for this node's shard.
 * We use it to restore the shard_epochs dict. ping/pong are ignored. */
static void clusterRaftSetNodePingPongEpoch(clusterNode *node, int ping_active, int pong_active, uint64_t shard_epoch) {
    UNUSED(ping_active);
    UNUSED(pong_active);
    uint64_t current = clusterGetShardEpoch(node->shard_id);
    if (shard_epoch > current) {
        clusterSetShardEpoch(node->shard_id, shard_epoch);
    }
}

static sds clusterRaftAppendVarsLine(sds config) {
    clusterRaftState *rs = RAFT_STATE();
    config = sdscatprintf(config, "vars currentTerm %llu lastApplied %llu snapshotTerm %llu",
                          (unsigned long long)rs->current_term,
                          (unsigned long long)rs->last_applied,
                          (unsigned long long)rs->snapshot_term);
    if (rs->voted_for[0]) {
        config = sdscat(config, " votedFor ");
        config = sdscatlen(config, rs->voted_for, CLUSTER_NAMELEN);
    }
    if (rs->leader[0]) {
        config = sdscat(config, " raftLeader ");
        config = sdscatlen(config, rs->leader, CLUSTER_NAMELEN);
    }
    if (rs->cluster_id) config = sdscatprintf(config, " clusterId %016llx", (unsigned long long)rs->cluster_id);
    if (rs->fresh_cluster) config = sdscat(config, " freshCluster 1");
    config = sdscatlen(config, "\n", 1);
    return config;
}

static int clusterRaftParseVarsLine(const char *name, const char *value) {
    clusterRaftState *rs = RAFT_STATE();
    if (!strcasecmp(name, "currentTerm")) {
        rs->current_term = strtoull(value, NULL, 10);
        return 1;
    } else if (!strcasecmp(name, "lastApplied")) {
        rs->last_applied = strtoull(value, NULL, 10);
        rs->commit_index = rs->last_applied;
        return 1;
    } else if (!strcasecmp(name, "snapshotTerm")) {
        rs->snapshot_term = strtoull(value, NULL, 10);
        return 1;
    } else if (!strcasecmp(name, "votedFor")) {
        memcpy(rs->voted_for, value, CLUSTER_NAMELEN);
        return 1;
    } else if (!strcasecmp(name, "raftLeader")) {
        memcpy(rs->leader, value, CLUSTER_NAMELEN);
        return 1;
    } else if (!strcasecmp(name, "clusterId")) {
        rs->cluster_id = strtoull(value, NULL, 16);
        return 1;
    } else if (!strcasecmp(name, "freshCluster")) {
        rs->fresh_cluster = atoi(value) != 0;
        return 1;
    }
    return 0;
}

/* Format a single log line with CRC64 checksum. */
static sds raftLogFormatLine(sds buf, raftLogEntry *e) {
    sds payload = sdscatprintf(sdsempty(), "%llu %llu %s",
                               (unsigned long long)e->index,
                               (unsigned long long)e->term,
                               raftEntryTypeName(e->type));
    if (sdslen(e->data) > 0) {
        payload = sdscatlen(payload, " ", 1);
        payload = sdscatsds(payload, e->data);
    }
    uint64_t crc = crc64(0, (unsigned char *)payload, sdslen(payload));
    buf = sdscatprintf(buf, "log %016llx %s\n",
                       (unsigned long long)crc, payload);
    sdsfree(payload);
    return buf;
}

/* Append uncommitted log entries (index > last_applied) as "log" lines
 * at the end of nodes.conf during a full rewrite. */
static sds clusterRaftAppendLogLines(sds config) {
    clusterRaftState *rs = RAFT_STATE();
    for (uint64_t i = 0; i < rs->log_count; i++) {
        raftLogEntry *e = rs->log[i];
        if (e->index <= rs->last_applied) continue;
        config = raftLogFormatLine(config, e);
    }
    return config;
}

/* Append all log entries from index 'from' onwards to nodes.conf. Called
 * from beforeSleep to batch multiple entries into a single write+fsync.
 * Returns C_OK when every byte has been written and fsynced. Returns C_ERR
 * if the append did not complete; a short write may already be on the file,
 * and the caller replaces it with a full rewrite before sending AE_ACK. */
static int clusterRaftPersistNewLogEntries(uint64_t from) {
    clusterRaftState *rs = RAFT_STATE();
    if (rs->log_count == 0) return C_OK;
    uint64_t base = rs->log[0]->index;
    uint64_t start = from > base ? from - base : 0;
    if (start >= rs->log_count) return C_OK;

    sds buf = sdsempty();
    size_t offset = 0, len;
    int fd;
    mstime_t latency;
    for (uint64_t i = start; i < rs->log_count; i++) {
        buf = raftLogFormatLine(buf, rs->log[i]);
    }
    len = sdslen(buf);
    /* Same latency events as a full rewrite in clusterSaveConfigImpl(). */
    latencyStartMonitor(latency);
    fd = open(server.cluster_configfile, O_WRONLY | O_APPEND);
    if (fd == -1) {
        serverLog(LL_WARNING, "Could not open cluster config for log append: %s", strerror(errno));
        sdsfree(buf);
        return C_ERR;
    }
    latencyEndMonitor(latency);
    latencyAddSampleIfNeeded("cluster-config-open", latency);
    latencyTraceIfNeeded(cluster, cluster_config_open, latency);
    latencyStartMonitor(latency);
    while (offset < len) {
        ssize_t written = write(fd, buf + offset, len - offset);
        if (written <= 0) {
            if (written < 0 && errno == EINTR) continue;
            serverLog(LL_WARNING, "Could not append log entries to cluster config: %s", strerror(errno));
            close(fd);
            sdsfree(buf);
            return C_ERR;
        }
        offset += written;
    }
    latencyEndMonitor(latency);
    latencyAddSampleIfNeeded("cluster-config-write", latency);
    latencyTraceIfNeeded(cluster, cluster_config_write, latency);
    latencyStartMonitor(latency);
    if (valkey_fsync(fd) == -1) {
        serverLog(LL_WARNING, "Could not sync cluster config log append: %s", strerror(errno));
        close(fd);
        sdsfree(buf);
        return C_ERR;
    }
    latencyEndMonitor(latency);
    latencyAddSampleIfNeeded("cluster-config-fsync", latency);
    latencyTraceIfNeeded(cluster, cluster_config_fsync, latency);
    latencyStartMonitor(latency);
    close(fd);
    latencyEndMonitor(latency);
    latencyAddSampleIfNeeded("cluster-config-close", latency);
    latencyTraceIfNeeded(cluster, cluster_config_close, latency);
    sdsfree(buf);
    return C_OK;
}


static int clusterRaftParseLogLine(sds *argv, int argc) {
    /* Format: log <crc64hex> <index> <term> <type> [<data...>] */
    if (argc < 5) {
        serverLog(LL_WARNING, "Corrupt raft log line: too few fields (%d).", argc);
        return C_ERR;
    }

    /* Verify CRC over everything after the checksum field. */
    uint64_t expected_crc = strtoull(argv[1], NULL, 16);
    sds payload = sdsjoinsds(argv + 2, argc - 2, " ", 1);
    uint64_t actual_crc = crc64(0, (unsigned char *)payload, sdslen(payload));
    sdsfree(payload);
    if (expected_crc != 0 && expected_crc != actual_crc) {
        serverLog(LL_WARNING, "Corrupt raft log line: CRC mismatch.");
        return C_ERR;
    }

    uint64_t index = strtoull(argv[2], NULL, 10);
    /* Verify indices are consecutive (catches missing log lines). */
    clusterRaftState *rs = RAFT_STATE();
    uint64_t expected_index = raftLogLastIndex() > 0 ? raftLogLastIndex() + 1 : rs->last_applied + 1;
    if (index != expected_index) {
        serverLog(LL_WARNING, "Corrupt raft log: index gap (expected %llu, got %llu).",
                  (unsigned long long)expected_index, (unsigned long long)index);
        return C_ERR;
    }
    uint64_t term = strtoull(argv[3], NULL, 10);
    if (term == 0) {
        serverLog(LL_WARNING, "Corrupt raft log line at index %llu: term 0.", (unsigned long long)index);
        return C_ERR;
    }
    int type = raftEntryTypeByName(argv[4]);
    if (type < 0) {
        serverLog(LL_WARNING, "Corrupt raft log line at index %llu: unknown type '%s'.",
                  (unsigned long long)index, argv[4]);
        return C_ERR;
    }

    /* Reconstruct data from remaining args (space-separated). */
    sds data = sdsempty();
    for (int i = 5; i < argc; i++) {
        if (i > 5) data = sdscatlen(data, " ", 1);
        data = sdscatsds(data, argv[i]);
    }

    raftLogEntry *e = raftLogCreate(term, index, type, data);
    raftLogAppend(e);
    return C_OK;
}

static void clusterRaftPostLoad(void) {
    clusterRaftState *rs = RAFT_STATE();
    /* commit_index was set to last_applied in parseVarsLine. On startup,
     * the leader will update it via AE. For now, ensure it's consistent. */
    if (rs->commit_index < rs->last_applied)
        rs->commit_index = rs->last_applied;
    /* The log consistency check relies on knowing the term at last_applied. */
    if (rs->last_applied > 0 && rs->snapshot_term == 0) {
        serverPanic("Corrupt cluster config: lastApplied %llu without snapshotTerm.",
                    (unsigned long long)rs->last_applied);
    }
    /* We can't have applied an entry from a later term than our current one. */
    if (rs->current_term < rs->snapshot_term) {
        serverPanic("Corrupt cluster config: currentTerm %llu is lower than snapshotTerm %llu.",
                    (unsigned long long)rs->current_term, (unsigned long long)rs->snapshot_term);
    }
    /* Schedule a full rewrite to produce a clean file (removes any
     * incomplete trailing line from a short write). */
    rs->todo_save_config = 1;
    /* Restore cluster size from loaded nodes (NODE_JOIN already applied). */
    dictIterator *di = dictGetSafeIterator(server.cluster->nodes);
    dictEntry *de;
    while ((de = dictNext(di)) != NULL) {
        clusterNode *node = dictGetVal(de);
        if (nodeIsVoter(node)) server.cluster->size++;
    }
    dictReleaseIterator(di);
    /* Sync Raft role with the persisted LEARNER flag for myself.
     * Note: global `myself` is not set yet when postLoad runs. */
    if (server.cluster->myself && nodeIsLearner(server.cluster->myself))
        rs->role = RAFT_ROLE_LEARNER;
    /* If we're a replica, start replication. */
    if (server.cluster->myself &&
        nodeIsReplica(server.cluster->myself) &&
        server.cluster->myself->replicaof) {
        rs->todo_update_replication = 1;
    }
}

/* --------------------------------------------------------------------------
 * Message propagation
 * -------------------------------------------------------------------------- */

/* A PUBLISH message is the header, the "PUBLISH <sharded> <chanlen> <msglen>\n"
 * line and the payload, and its total length must fit the uint32_t totlen. */
static int clusterRaftPublishMessageLengthValid(robj *channel, robj *message) {
    size_t channel_len = stringObjectLen(channel);
    size_t message_len = stringObjectLen(message);
    size_t max_line_len = strlen("PUBLISH 1  \n") + 2 * 20; /* Two 64-bit decimal lengths. */
    size_t max_payload_len = (size_t)UINT32_MAX - RAFT_HDR_SIZE - max_line_len;

    return channel_len <= max_payload_len && message_len <= max_payload_len - channel_len;
}

static void clusterRaftPropagatePublish(robj *channel, robj *message, int sharded) {
    sds chan = objectGetVal(channel);
    sds data = objectGetVal(message);
    sds msg = wireNewMsg("PUBLISH");
    msg = sdscatfmt(msg, " %i %U %U\n", sharded,
                    (unsigned long long)sdslen(chan),
                    (unsigned long long)sdslen(data));
    msg = sdscatlen(msg, chan, sdslen(chan));
    msg = sdscatlen(msg, data, sdslen(data));
    msg = wireFinishMsg(msg);

    int sent = clusterRaftBroadcast(msg, sharded);
    RAFT_STATE()->stats_publish_messages_sent += sent;
    RAFT_STATE()->stats_pubsub_bytes_sent += sdslen(msg) * sent;
    sdsfree(msg);
}

static int clusterRaftSendModuleMessage(const char *target, uint64_t module_id, uint8_t type, const char *payload, uint32_t len) {
    sds msg = wireNewMsg("MODULE");
    msg = sdscatfmt(msg, " %U %i %U\n", (unsigned long long)module_id, (int)type, (unsigned long long)len);
    msg = sdscatlen(msg, payload, len);
    msg = wireFinishMsg(msg);
    size_t msg_len = sdslen(msg);

    if (target) {
        clusterNode *node = clusterLookupNode(target, strlen(target));
        if (!node || !node->link) {
            sdsfree(msg);
            return C_ERR;
        }
        clusterRaftSendMsg(node->link, msg);
        RAFT_STATE()->stats_module_messages_sent++;
        RAFT_STATE()->stats_module_bytes_sent += msg_len;
    } else {
        int sent = clusterRaftBroadcast(msg, false);
        sdsfree(msg);
        RAFT_STATE()->stats_module_messages_sent += sent;
        RAFT_STATE()->stats_module_bytes_sent += msg_len * sent;
    }
    return C_OK;
}

/* --------------------------------------------------------------------------
 * Info and stats
 * -------------------------------------------------------------------------- */

static unsigned long clusterRaftGetConnectionsCount(void) {
    return dictSize(server.cluster->nodes) - 1;
}

static void clusterRaftResetStats(void) {
    clusterRaftState *rs = RAFT_STATE();
    rs->stats_module_messages_sent = 0;
    rs->stats_module_messages_received = 0;
    rs->stats_publish_messages_sent = 0;
    rs->stats_publish_messages_received = 0;
    rs->stats_messages_sent = 0;
    rs->stats_messages_received = 0;
    rs->stats_bytes_sent = 0;
    rs->stats_bytes_received = 0;
    rs->stats_pubsub_bytes_sent = 0;
    rs->stats_pubsub_bytes_received = 0;
    rs->stats_module_bytes_sent = 0;
    rs->stats_module_bytes_received = 0;
}

static sds clusterRaftAppendInfoFields(sds info) {
    clusterRaftState *rs = RAFT_STATE();

    /* Common cluster state fields. */
    int slots_assigned = 0, slots_ok = 0, slots_pfail = 0, slots_fail = 0;
    dictIterator *di = dictGetIterator(server.cluster->nodes);
    dictEntry *de;
    while ((de = dictNext(di)) != NULL) {
        clusterNode *node = dictGetVal(de);
        if (node->numslots) {
            slots_assigned += node->numslots;
            if (nodeFailed(node)) {
                slots_fail += node->numslots;
            } else if (nodeTimedOut(node)) {
                slots_pfail += node->numslots;
            } else {
                slots_ok += node->numslots;
            }
        }
    }
    dictReleaseIterator(di);

    const char *statestr = (server.cluster->state == CLUSTER_OK) ? "ok" : "fail";
    info = sdscatfmt(info,
                     "cluster_state:%s\r\n"
                     "cluster_slots_assigned:%i\r\n"
                     "cluster_slots_ok:%i\r\n"
                     "cluster_slots_pfail:%i\r\n"
                     "cluster_slots_fail:%i\r\n"
                     "cluster_known_nodes:%U\r\n"
                     "cluster_size:%i\r\n"
                     "cluster_config_save_status:%s\r\n"
                     "cluster_config_last_save_time:%I\r\n",
                     statestr, slots_assigned, slots_ok, slots_pfail, slots_fail,
                     (unsigned long long)dictSize(server.cluster->nodes),
                     server.cluster->size,
                     (atomic_load_explicit(&server.cluster_config_save_status, memory_order_relaxed) == C_OK) ? "ok" : "err",
                     (long long)atomic_load_explicit(&server.cluster_config_last_save_time, memory_order_relaxed));

    /* Raft-specific fields. */
    const char *role_str = rs->role == RAFT_ROLE_LEADER          ? "leader"
                           : rs->role == RAFT_ROLE_CANDIDATE     ? "candidate"
                           : rs->role == RAFT_ROLE_PRE_CANDIDATE ? "pre-candidate"
                           : rs->role == RAFT_ROLE_LEARNER       ? "learner"
                           : rs->role == RAFT_ROLE_JOINER        ? "joiner"
                                                                 : "follower";
    info = sdscatprintf(info,
                        "cluster_raft_role:%s\r\n"
                        "cluster_raft_current_term:%llu\r\n"
                        "cluster_raft_commit_index:%llu\r\n"
                        "cluster_raft_last_applied:%llu\r\n"
                        "cluster_raft_log_entries:%llu\r\n"
                        "cluster_raft_leader:%.40s\r\n"
                        "cluster_raft_cluster_id:%016llx\r\n"
                        "cluster_stats_messages_module_sent:%lld\r\n"
                        "cluster_stats_messages_module_received:%lld\r\n"
                        "cluster_stats_messages_publish_sent:%lld\r\n"
                        "cluster_stats_messages_publish_received:%lld\r\n"
                        "cluster_stats_messages_sent:%llu\r\n"
                        "cluster_stats_messages_received:%llu\r\n"
                        "cluster_stats_bytes_sent:%llu\r\n"
                        "cluster_stats_bytes_received:%llu\r\n"
                        "cluster_stats_pubsub_bytes_sent:%llu\r\n"
                        "cluster_stats_pubsub_bytes_received:%llu\r\n"
                        "cluster_stats_module_bytes_sent:%llu\r\n"
                        "cluster_stats_module_bytes_received:%llu\r\n"
                        "total_cluster_links_buffer_limit_exceeded:%llu\r\n"
                        "total_cluster_links_established_inbound:%llu\r\n"
                        "total_cluster_links_established_outbound:%llu\r\n"
                        "cluster_io_threaded_reads_processed:%lld\r\n"
                        "cluster_io_threaded_writes_processed:%lld\r\n"
                        "cluster_io_threaded_accepts_processed:%lld\r\n"
                        "cluster_io_main_thread_fallbacks:%lld\r\n",
                        role_str, (unsigned long long)rs->current_term,
                        (unsigned long long)rs->commit_index, (unsigned long long)rs->last_applied,
                        (unsigned long long)rs->log_count, rs->leader,
                        (unsigned long long)rs->cluster_id,
                        rs->stats_module_messages_sent, rs->stats_module_messages_received,
                        rs->stats_publish_messages_sent, rs->stats_publish_messages_received,
                        (unsigned long long)rs->stats_messages_sent,
                        (unsigned long long)rs->stats_messages_received,
                        (unsigned long long)rs->stats_bytes_sent,
                        (unsigned long long)rs->stats_bytes_received,
                        (unsigned long long)rs->stats_pubsub_bytes_sent,
                        (unsigned long long)rs->stats_pubsub_bytes_received,
                        (unsigned long long)rs->stats_module_bytes_sent,
                        (unsigned long long)rs->stats_module_bytes_received,
                        (unsigned long long)server.cluster->stat_cluster_links_buffer_limit_exceeded,
                        (unsigned long long)server.cluster->stat_cluster_links_established_inbound,
                        (unsigned long long)server.cluster->stat_cluster_links_established_outbound,
                        (long long)server.stat_cluster_threaded_reads_processed,
                        (long long)server.stat_cluster_threaded_writes_processed,
                        (long long)server.stat_cluster_threaded_accepts_processed,
                        (long long)server.stat_cluster_io_main_thread_fallbacks);
    return info;
}

static int clusterRaftGetFailureReportsCount(clusterNode *node) {
    UNUSED(node);
    return 0; /* Raft doesn't use gossip failure reports */
}

/* --------------------------------------------------------------------------
 * Failover
 * -------------------------------------------------------------------------- */

static void clusterRaftCancelManualFailover(void) {
    clusterRaftState *rs = RAFT_STATE();
    if (rs->mf_end) {
        if (rs->mf_callback) rs->mf_callback(rs->mf_ctx, "manual failover aborted");
        rs->mf_end = 0;
        rs->mf_ctx = NULL;
        rs->mf_callback = NULL;
        /* On the primary, writes were paused. Unpause regardless of the outcome. */
        unpauseActions(PAUSE_DURING_FAILOVER);
    }
}

static void clusterRaftCancelAutomaticFailover(void) {
    /* TODO */
}

/* --------------------------------------------------------------------------
 * Node management — propose changes to Raft log
 * -------------------------------------------------------------------------- */

/* Compact `in` to slots owned by this node. Does not free `in`.
 * *out is newly allocated, or NULL if none remain. */
static int raftOwnedDelSlotRanges(slotRange *in, int numranges, slotRange **out) {
    clusterNode *me = getMyClusterNode();
    int owned = 0, n = 0;
    for (int i = 0; i < numranges; i++) {
        for (int s = in[i].start_slot; s <= in[i].end_slot; s++) {
            if (getNodeBySlot(s) == me) owned++;
        }
    }
    if (owned == 0) {
        *out = NULL;
        return 0;
    }

    slotRange *ranges = zmalloc(sizeof(*ranges) * owned);
    for (int i = 0; i < numranges; i++) {
        for (int s = in[i].start_slot; s <= in[i].end_slot; s++) {
            if (getNodeBySlot(s) != me) continue;
            if (n && s == ranges[n - 1].end_slot + 1)
                ranges[n - 1].end_slot = s;
            else {
                ranges[n].start_slot = s;
                ranges[n].end_slot = s;
                n++;
            }
        }
    }
    *out = ranges;
    return n;
}

/* The same request can have a different source or a different set of
 * locally owned slots after a conflict. Always filter the original ranges. */
static sds raftBuildSlotChange(slotRange *ranges, int numranges, clusterNode *target) {
    slotRange *filtered = NULL;
    if (!target) {
        numranges = raftOwnedDelSlotRanges(ranges, numranges, &filtered);
        if (!numranges) return NULL;
        ranges = filtered;
    }

    /* Build entry: "SLOT_CHANGE <source-id-or-dash> <source-epoch> <target-id-or-dash> <target-epoch> <ranges...>" */
    clusterNode *source_owner = server.cluster->slots[ranges[0].start_slot];
    serverAssert(source_owner || target); /* At least one side must be set. */
    uint64_t source_epoch = (source_owner) ? clusterGetShardEpoch(source_owner->shard_id) : 0;
    uint64_t target_epoch = target ? clusterGetShardEpoch(target->shard_id) : 0;

    sds entry = sdsnew("SLOT_CHANGE ");
    entry = sdscatlen(entry, source_owner ? source_owner->name : "-", source_owner ? CLUSTER_NAMELEN : 1);
    entry = sdscatfmt(entry, " %U ", (unsigned long long)source_epoch);
    entry = sdscatlen(entry, target ? target->name : "-", target ? CLUSTER_NAMELEN : 1);
    entry = sdscatfmt(entry, " %U", (unsigned long long)target_epoch);
    for (int i = 0; i < numranges; i++) {
        if (ranges[i].start_slot == ranges[i].end_slot)
            entry = sdscatfmt(entry, " %i", ranges[i].start_slot);
        else
            entry = sdscatfmt(entry, " %i-%i", ranges[i].start_slot, ranges[i].end_slot);
    }

    zfree(filtered);
    return entry;
}

/* Invoked for slot assignments and slot migrations (ADDSLOTS, SETSLOT, etc.) */
static void clusterRaftSlotChange(slotRange *ranges, int numranges, clusterNode *target, clusterSlotChangeRecheck recheck, void *ctx, void (*callback)(void *ctx, const char *error)) {
    clusterRaftState *rs = RAFT_STATE();

    /* Singleton with empty log: apply locally without proposing.
     * The entries will be proposed when the first node joins. Until then
     * nodes.conf is the only copy, so save it before replying. */
    if (rs->role == RAFT_ROLE_LEADER && server.cluster->size <= 1 &&
        raftLogLastIndex() == 0) {
        for (int i = 0; i < numranges; i++) {
            for (int j = ranges[i].start_slot; j <= ranges[i].end_slot; j++) {
                if (target) {
                    if (server.cluster->slots[j]) clusterDelSlot(j);
                    clusterAddSlot(target, j);
                } else if (getNodeBySlot(j) == myself) {
                    clusterDelSlot(j);
                }
            }
        }
        rs->todo_update_slot_coverage = 1;
        rs->todo_save_config = 1;
        clearCachedClusterSlotsResponse();
        if (callback) callback(ctx, NULL);
        return;
    }

    sds entry = raftBuildSlotChange(ranges, numranges, target);
    if (!entry) {
        if (callback) callback(ctx, NULL);
        return;
    }
    raftPendingProposal *pp = clusterRaftPropose(entry, ctx, callback);
    if (pp && recheck) {
        pp->slots.recheck = recheck;
        pp->slots.numranges = numranges;
        pp->slots.ranges = zmalloc(sizeof(*ranges) * numranges);
        memcpy(pp->slots.ranges, ranges, sizeof(*ranges) * numranges);
        if (target) memcpy(pp->target, target->name, CLUSTER_NAMELEN);
    }
    sdsfree(entry);
}

/* Update the local state of a slot that moves from old_owner to new_owner
 * (either may be NULL): delete the keys in a slot that has left our shard,
 * and clear the migrating and importing markers that the move completes. The
 * markers are local to the shard and not part of the snapshot, so this is
 * done both when applying a slot change and when installing a snapshot. */
static void clusterRaftUpdateLocalSlotState(int slot, clusterNode *old_owner, clusterNode *new_owner) {
    clusterNode *my_primary = clusterNodeGetPrimary(myself);
    if (old_owner == myself || new_owner == myself) RAFT_STATE()->todo_save_config = 1;
    /* DELSLOTS keeps the keys and markers, like gossip. */
    if (!new_owner) return;

    /* Only while still bound, like gossip. A slot that moves to another node
     * in our shard, e.g. our replica that took over, keeps its keys. */
    if (old_owner == myself && memcmp(new_owner->shard_id, myself->shard_id, CLUSTER_NAMELEN) != 0) {
        serverLog(LL_NOTICE, "Deleting keys in dirty slot %d on node %.40s", slot, myself->name);
        delKeysInSlot(slot, server.lazyfree_lazy_server_del, true, false);
    }

    /* Target is this shard, not necessarily myself. */
    if (new_owner == my_primary && getImportingSlotSource(slot)) {
        setImportingSlotSource(slot, NULL);
        RAFT_STATE()->todo_save_config = 1;
    }

    /* Clear migrating only if the slot left our shard. */
    if (getMigratingSlotDest(slot) && old_owner &&
        !memcmp(old_owner->shard_id, my_primary->shard_id, CLUSTER_NAMELEN) &&
        memcmp(new_owner->shard_id, my_primary->shard_id, CLUSTER_NAMELEN) != 0) {
        setMigratingSlotDest(slot, NULL);
        RAFT_STATE()->todo_save_config = 1;
    }
}

/* Apply (or validate) a SLOT_CHANGE entry.
 * Format: "<source-id-or-dash> <source-epoch> <target-id-or-dash> <target-epoch> <ranges...>"
 * Ranges use the same format as nodes.conf: "0-5460" or "5461".
 * Returns RAFT_RESULT_OK on success, or RAFT_RESULT_STALE_EPOCH /
 * RAFT_RESULT_REJECTED describing the failure. */
static RaftProposalResult clusterRaftApplySlotChange(sds data, raftPreValidationInfo *prevalidation) {
    RaftProposalResult result = RAFT_RESULT_OK;
    int argc;
    sds *argv = sdssplitlen(data, sdslen(data), " ", 1, &argc);
    /* Need at least: source + source_epoch + target + target_epoch + one_range = 5 */
    if (!argv || argc < 5) goto reject;

    slotChangeEpochInfo info;
    if (!parseSlotChangeEpochs(argv, argc, &info)) goto reject;

    /* Validate the source and target shard epochs. */
    if (!clusterValidateShardEpoch(info.source_shard_id, info.source_epoch, prevalidation) ||
        !clusterValidateShardEpoch(info.target_shard_id, info.target_epoch, prevalidation)) {
        result = RAFT_RESULT_STALE_EPOCH;
        goto reject;
    }

    /* Replica validation, a replica cannot own slots */
    if (info.target_node && nodeIsReplica(info.target_node)) goto reject;

    /* Avoid assigning slots to a forgotten node, designated by a "-" */
    if (strcmp(argv[2], "-") != 0 && !info.target_node) goto reject;

    /* Range fields are argv[range_start_arg] through argv[argc-1]: "0-5460"
     * or "5461". Check them all before changing anything, also when applying,
     * so that every node rejects a malformed entry. */
    for (int i = info.range_start_arg; i < argc; i++) {
        char *p = strchr(argv[i], '-');
        int start = atoi(argv[i]);
        int end = p ? atoi(p + 1) : start;
        if (start < 0 || end >= CLUSTER_SLOTS || start > end) goto reject;
    }

    if (prevalidation) {
        /* Unchanged if every slot already has the target as owner, e.g. when
         * valkey-cli sends CLUSTER SETSLOT NODE to every node. */
        bool unchanged = info.target_node || !strcmp(argv[2], "-");
        for (int i = info.range_start_arg; i < argc && unchanged; i++) {
            char *p = strchr(argv[i], '-');
            int start = atoi(argv[i]);
            int end = p ? atoi(p + 1) : start;
            for (int j = start; j <= end && unchanged; j++) {
                if (server.cluster->slots[j] != info.target_node) unchanged = false;
            }
        }
        if (unchanged) result = RAFT_RESULT_UNCHANGED;
        goto done;
    }

    bool my_shard_had_slots = clusterNodeGetPrimary(myself)->numslots > 0;

    for (int i = info.range_start_arg; i < argc; i++) {
        char *p = strchr(argv[i], '-');
        int start = atoi(argv[i]);
        int end = p ? atoi(p + 1) : start;
        for (int j = start; j <= end; j++) {
            clusterNode *old_owner = server.cluster->slots[j];
            if (old_owner == info.target_node) continue;
            if (old_owner) clusterDelSlot(j);
            if (info.target_node) clusterAddSlot(info.target_node, j);
            /* Publish ownership before cleanup so its DELs are not exported. */
            clusterRaftUpdateLocalSlotState(j, old_owner, info.target_node);
        }
    }

    clusterRaftCheckLostLastSlot(my_shard_had_slots, info.target_node);
    goto done;

reject:
    /* Keep the specific rejection reason if shard epoch validation failed. */
    if (result == RAFT_RESULT_OK) result = RAFT_RESULT_REJECTED;
done:
    if (argv) sdsfreesplitres(argv, argc);
    return result;
}

/* Make node a replica of primary, in primary's shard. */
static void clusterRaftSetNodePrimary(clusterNode *node, clusterNode *primary) {
    clusterRaftState *rs = RAFT_STATE();
    if (memcmp(node->shard_id, primary->shard_id, CLUSTER_NAMELEN) != 0) {
        /* A replica that moves to another shard has none of the new shard's
         * data, so its offset no longer counts. Every node applies this, so
         * all nodes see the zero offset at once, e.g. for failover ranking. */
        node->repl_offset = 0;
        /* Our data belongs to the shard we leave, so the new primary must
         * not treat it as a partial copy of its own. */
        if (node == myself) rs->todo_full_sync = 1;
    }
    if (node->replicaof) clusterNodeRemoveReplica(node->replicaof, node);
    node->flags &= ~CLUSTER_NODE_PRIMARY;
    node->flags |= CLUSTER_NODE_REPLICA;
    node->replicaof = primary;
    clusterNodeAddReplica(primary, node);
    clusterRemoveNodeFromShard(node);
    memcpy(node->shard_id, primary->shard_id, CLUSTER_NAMELEN);
    clusterAddNodeToShard(primary->shard_id, node);
    if (node == myself) {
        rs->todo_save_config = 1;
        rs->todo_update_replication = 1;
        /* A pending failover was for the old primary. beforeSleep schedules
         * a new one, after updating replication, if the new primary is failed. */
        rs->failover_time = 0;
        rs->todo_schedule_failover = 1;
    }
}

/* Apply (or validate) a SET_REPLICA_OF entry.
 * Format: "<replica-id> <source-shard> <source-epoch> <primary-id-or-dash> <target-shard> <target-epoch>"
 * Returns RAFT_RESULT_OK on success, or RAFT_RESULT_STALE_EPOCH /
 * RAFT_RESULT_REJECTED describing the failure. */
static RaftProposalResult clusterRaftApplySetReplica(sds data, raftPreValidationInfo *prevalidation) {
    clusterRaftState *rs = RAFT_STATE();
    RaftProposalResult result = RAFT_RESULT_OK;
    int argc;
    sds *argv = sdssplitlen(data, sdslen(data), " ", 1, &argc);
    if (!argv || argc != 6) goto reject;
    if (verifyClusterNodeId(argv[1], sdslen(argv[1])) != C_OK ||
        verifyClusterNodeId(argv[4], sdslen(argv[4])) != C_OK) {
        goto reject;
    }

    clusterNode *replica = clusterRaftLookupMember(argv[0], sdslen(argv[0]));
    if (!replica) goto reject;

    char *source_shard = argv[1];
    uint64_t source_epoch = strtoull(argv[2], NULL, 10);
    char *target_shard = argv[4];
    uint64_t target_epoch = strtoull(argv[5], NULL, 10);

    /* Validate both shard epochs without bumping. */
    if (!clusterValidateShardEpoch(source_shard, source_epoch, prevalidation) ||
        !clusterValidateShardEpoch(target_shard, target_epoch, prevalidation)) {
        result = RAFT_RESULT_STALE_EPOCH;
        goto reject;
    }

    /* The primary, or "-" to promote. If it has become a replica since this
     * was proposed, follow it to its primary, so that a replica's primary is
     * always a primary. Both must be in the target shard, so a node doesn't
     * implicitly switch to another shard. We also avoid creating a replica
     * with slots, which will crash the node. */
    clusterNode *primary = NULL;
    if (sdslen(argv[3]) != 1 || argv[3][0] != '-') {
        clusterNode *requested = clusterRaftLookupMember(argv[3], sdslen(argv[3]));
        if (!requested) goto reject;
        if (memcmp(requested->shard_id, target_shard, CLUSTER_NAMELEN) != 0) goto reject;
        primary = clusterNodeGetPrimary(requested);
        if (primary == replica) goto reject;
        if (replica->numslots > 0) goto reject;
        if (!prevalidation && primary != requested && replica == myself) {
            serverLog(LL_NOTICE, "Node %.40s (%s) became a replica. Replicating its primary %.40s (%s) instead.",
                      requested->name, humanNodename(requested), primary->name, humanNodename(primary));
        }
    }

    /* Only a replica can be promoted. We never promote a primary so that we
     * never move a primary out of the same shard as its replicas. We reject
     * this change, because reporting success would result in a data flush. */
    if (!primary && !nodeIsReplica(replica)) goto reject;
    if (prevalidation) {
        if (primary && nodeIsReplica(replica) && replica->replicaof == primary) result = RAFT_RESULT_UNCHANGED;
        goto done;
    }

    if (replica == myself) rs->todo_save_config = 1;

    if (!primary) {
        /* Promote to primary with the target-shard from the entry. */
        if (replica->replicaof) clusterNodeRemoveReplica(replica->replicaof, replica);
        replica->flags &= ~CLUSTER_NODE_REPLICA;
        replica->flags |= CLUSTER_NODE_PRIMARY;
        replica->replicaof = NULL;
        if (replica == myself) rs->todo_update_replication = 1;

        clusterRemoveNodeFromShard(replica);
        memcpy(replica->shard_id, target_shard, CLUSTER_NAMELEN);
        clusterAddNodeToShard(target_shard, replica);
    } else {
        /* A primary that becomes a replica takes its replicas along, like a
         * FAILOVER does, so they never replicate a replica. */
        while (clusterNodeNumReplicas(replica) > 0) {
            clusterNode *r = clusterNodeGetReplica(replica, 0);
            clusterRaftSetNodePrimary(r, primary);
            if (r == myself) {
                serverLog(LL_NOTICE,
                          "My primary %.40s (%s) became a replica. "
                          "Reconfiguring myself as a replica of %.40s (%s) in shard %.40s",
                          replica->name, humanNodename(replica), primary->name, humanNodename(primary),
                          primary->shard_id);
            }
        }
        clusterRaftSetNodePrimary(replica, primary);
    }

    /* Bump both shard epochs after successful apply. */
    clusterSetShardEpoch(source_shard, source_epoch + 1);
    clusterSetShardEpoch(target_shard, target_epoch + 1);
    goto done;

reject:
    /* Keep the specific rejection reason if shard epoch validation failed. */
    if (result == RAFT_RESULT_OK) result = RAFT_RESULT_REJECTED;
done:
    if (argv) sdsfreesplitres(argv, argc);
    return result;
}

/* Apply (or validate) a FAILOVER entry.
 * Format: "<replica-id> <primary-id> <shard-id> <shard-epoch>"
 * The replica takes over the primary's slots and becomes primary.
 * The old primary becomes a replica of the new primary.
 * Returns RAFT_RESULT_OK on success, or RAFT_RESULT_STALE_EPOCH /
 * RAFT_RESULT_REJECTED describing the failure. */
static RaftProposalResult clusterRaftApplyFailover(sds data, raftPreValidationInfo *prevalidation) {
    clusterRaftState *rs = RAFT_STATE();
    RaftProposalResult result = RAFT_RESULT_OK;
    int argc;
    sds *argv = sdssplitlen(data, sdslen(data), " ", 1, &argc);
    if (!argv || argc != 4) goto reject;
    if (verifyClusterNodeId(argv[2], sdslen(argv[2])) != C_OK) goto reject;

    clusterNode *replica = clusterLookupNode(argv[0], sdslen(argv[0]));
    clusterNode *primary = clusterLookupNode(argv[1], sdslen(argv[1]));
    if (!replica || !primary) goto reject;

    /* Validate that the primary still belongs to the shard claimed in the entry. */
    if (memcmp(primary->shard_id, argv[2], CLUSTER_NAMELEN) != 0) {
        serverLog(LL_WARNING, "FAILOVER rejected: primary %.40s shard mismatch (expected %.40s, got %.40s).",
                  primary->name, argv[2], primary->shard_id);
        goto reject;
    }

    /* Validate the shard epoch for the shard ID in the entry without bumping it. */
    uint64_t shard_epoch = strtoull(argv[3], NULL, 10);
    if (!clusterValidateShardEpoch(argv[2], shard_epoch, prevalidation)) {
        result = RAFT_RESULT_STALE_EPOCH;
        goto reject;
    }

    if (!nodeIsReplica(replica) || nodeIsReplica(primary) || replica->replicaof != primary) goto reject;

    if (prevalidation) goto done;

    /* Transfer slots, and migrating/importing markers that point at the old
     * primary, to the new primary. */
    for (int j = 0; j < CLUSTER_SLOTS; j++) {
        if (server.cluster->slots[j] == primary) {
            clusterDelSlot(j);
            clusterAddSlot(replica, j);
        }
        if (getImportingSlotSource(j) == primary) {
            setImportingSlotSource(j, replica);
            rs->todo_save_config = 1;
        }
        if (getMigratingSlotDest(j) == primary) {
            setMigratingSlotDest(j, replica);
            rs->todo_save_config = 1;
        }
    }

    /* Promote replica to primary. */
    clusterNodeRemoveReplica(primary, replica);
    replica->flags &= ~CLUSTER_NODE_REPLICA;
    replica->flags |= CLUSTER_NODE_PRIMARY;
    replica->replicaof = NULL;

    /* Reassign all remaining replicas of the old primary to the new primary. */
    while (clusterNodeNumReplicas(primary) > 0) {
        clusterNode *r = clusterNodeGetReplica(primary, 0);
        clusterNodeRemoveReplica(primary, r);
        r->replicaof = replica;
        clusterNodeAddReplica(replica, r);
        if (r == myself) rs->todo_update_replication = 1;
    }

    /* Demote old primary to replica of new primary. */
    primary->flags &= ~CLUSTER_NODE_PRIMARY;
    primary->flags |= CLUSTER_NODE_REPLICA;
    primary->replicaof = replica;
    clusterNodeAddReplica(replica, primary);

    /* Move old primary to new primary's shard. */
    clusterRemoveNodeFromShard(primary);
    memcpy(primary->shard_id, replica->shard_id, CLUSTER_NAMELEN);
    clusterAddNodeToShard(replica->shard_id, primary);

    /* If I'm the replica being promoted, start acting as primary. */
    if (replica == myself) {
        rs->todo_update_replication = 1;
        rs->todo_save_config = 1;
    }
    /* If I'm the old primary being demoted, start replicating. */
    if (primary == myself) {
        rs->todo_update_replication = 1;
        rs->todo_save_config = 1;
    }

    /* Bump shard epoch after successful apply. */
    clusterSetShardEpoch(argv[2], shard_epoch + 1);
    goto done;

reject:
    /* Keep the specific rejection reason if shard epoch validation failed. */
    if (result == RAFT_RESULT_OK) result = RAFT_RESULT_REJECTED;
done:
    if (argv) sdsfreesplitres(argv, argc);
    return result;
}

/* Apply (or validate) an ADD_VOTER entry. Format: "<node-id>" */
static RaftProposalResult clusterRaftApplyAddVoter(sds data, int validate_only) {
    clusterRaftState *rs = RAFT_STATE();
    int argc;
    sds *argv = sdssplitlen(data, sdslen(data), " ", 1, &argc);
    if (!argv || argc < 1 || sdslen(argv[0]) != CLUSTER_NAMELEN) {
        if (argv) sdsfreesplitres(argv, argc);
        return RAFT_RESULT_REJECTED;
    }

    clusterNode *node = clusterRaftLookupMember(argv[0], CLUSTER_NAMELEN);
    if (!node || !nodeIsLearner(node)) {
        sdsfreesplitres(argv, argc);
        return RAFT_RESULT_REJECTED;
    }

    if (validate_only) {
        clusterNodeRaftData *rd = RAFT_NODE(node);
        if (node != myself && (!node->link || rd->match_index < raftLogLastIndex())) {
            sdsfreesplitres(argv, argc);
            return RAFT_RESULT_REJECTED;
        }
        sdsfreesplitres(argv, argc);
        return RAFT_RESULT_OK;
    }

    node->flags &= ~CLUSTER_NODE_LEARNER;
    if (node == myself) rs->role = RAFT_ROLE_FOLLOWER;
    server.cluster->size++;
    rs->todo_save_config = 1;
    sdsfreesplitres(argv, argc);
    return RAFT_RESULT_OK;
}

/* Apply (or validate) a DEL_VOTER entry. Format: "<node-id>" */
static RaftProposalResult clusterRaftApplyDelVoter(sds data, int validate_only) {
    clusterRaftState *rs = RAFT_STATE();
    int argc;
    sds *argv = sdssplitlen(data, sdslen(data), " ", 1, &argc);
    if (!argv || argc < 1 || sdslen(argv[0]) != CLUSTER_NAMELEN) {
        if (argv) sdsfreesplitres(argv, argc);
        return RAFT_RESULT_REJECTED;
    }

    clusterNode *node = clusterRaftLookupMember(argv[0], CLUSTER_NAMELEN);
    if (!node || nodeIsLearner(node) ||
        server.cluster->size <= 1) {
        sdsfreesplitres(argv, argc);
        return RAFT_RESULT_REJECTED;
    }

    if (validate_only) {
        /* Not checked on apply, where nodes may know different leaders. */
        bool is_leader = memcmp(node->name, rs->leader, CLUSTER_NAMELEN) == 0;
        sdsfreesplitres(argv, argc);
        return is_leader ? RAFT_RESULT_REJECTED : RAFT_RESULT_OK;
    }

    if (node == myself) {
        /* Elected before applying it: send the commit, then step down. */
        if (rs->role == RAFT_ROLE_LEADER) {
            clusterRaftBroadcastAppendEntries();
            clusterRaftStepDown(monotonicMs(), "removed from the voters");
        }
        rs->role = RAFT_ROLE_LEARNER;
    }
    /* Step down first so we still count as a voter when computing the last quorum ACK time. */
    node->flags |= CLUSTER_NODE_LEARNER;
    server.cluster->size--;
    rs->todo_save_config = 1;
    sdsfreesplitres(argv, argc);
    return RAFT_RESULT_OK;
}

/* Queue a commit AE to a node that we delete next. Flush it unless this is
 * processing_link: WriteHandler may free that link while the packet handler
 * still holds it. */
static void clusterRaftSendCommitBeforeDelete(clusterNode *node) {
    clusterRaftState *rs = RAFT_STATE();
    clusterLink *out = node->link && RAFT_NODE(node)->hi_received ? node->link : node->inbound_link;
    if (!out || !out->conn) return;
    /* Deleted next: also resend the entries in flight. */
    if (RAFT_NODE(node)->replicating) RAFT_NODE(node)->next_index = RAFT_NODE(node)->match_index + 1;
    clusterRaftSendAppendEntries(out, node);
    if (out != rs->processing_link) clusterWriteHandler(out->conn);
}

/* Become a learner and drop all peers so we do not campaign or HELLO back. */
static void clusterRaftForgetMyself(void) {
    clusterRaftState *rs = RAFT_STATE();

    /* A leader leaves once its removal is committed (Raft thesis 4.2.2). Tell
     * the others, so they elect a new leader without it. */
    if (rs->role == RAFT_ROLE_LEADER) {
        dictIterator *di = dictGetSafeIterator(server.cluster->nodes);
        dictEntry *de;
        while ((de = dictNext(di)) != NULL) {
            clusterNode *node = dictGetVal(de);
            if (node != myself && !(node->flags & CLUSTER_NODE_JOINING)) clusterRaftSendCommitBeforeDelete(node);
        }
        dictReleaseIterator(di);
    }

    myself->flags |= CLUSTER_NODE_LEARNER;
    myself->flags &= ~CLUSTER_NODE_FAIL;
    rs->role = RAFT_ROLE_LEARNER;
    memset(rs->leader, 0, CLUSTER_NAMELEN);
    memset(rs->voted_for, 0, CLUSTER_NAMELEN);
    server.cluster->size = 0;

    /* A MEET sent before we were removed can't join us to any cluster now. */
    listIter li;
    listNode *ln;
    listRewind(rs->pending_meets, &li);
    while ((ln = listNext(&li)) != NULL) {
        raftPendingMeet *pm = listNodeValue(ln);
        listDelNode(rs->pending_meets, ln);
        pm->callback(pm->ctx, "This node was removed from its cluster, use CLUSTER RESET first");
        zfree(pm);
    }
    listEmpty(rs->deferred_meets);

    dictIterator *di = dictGetSafeIterator(server.cluster->nodes);
    dictEntry *de;
    while ((de = dictNext(di)) != NULL) {
        clusterNode *node = dictGetVal(de);
        if (node == myself) continue;
        clusterLink *link = rs->processing_link;
        if (link && link->node == node) {
            if (node->link == link) node->link = NULL;
            if (node->inbound_link == link) node->inbound_link = NULL;
            link->node = NULL;
        }
        clusterDelNode(node);
    }
    dictReleaseIterator(di);
    if (nodeIsReplica(myself)) {
        myself->flags &= ~CLUSTER_NODE_REPLICA;
        myself->flags |= CLUSTER_NODE_PRIMARY;
        myself->replicaof = NULL;
        rs->todo_update_replication = 1;
    }
    rs->todo_update_slot_coverage = 1;
    clearCachedClusterSlotsResponse();
    /* Entries committed after our own NODE_FORGET describe a cluster we
     * have left. Drop them so a restart cannot apply them as a singleton. */
    rs->commit_index = rs->last_applied;
    raftLogTruncateFrom(rs->last_applied + 1);
    raftSetVerifiedIndex(rs->current_term, rs->last_applied, true);
    rs->todo_save_config = 1;
}

/* Apply (or validate) a NODE_FORGET entry. Format: "<node-id> <shard-epoch>"
 * Returns RAFT_RESULT_OK on success, or RAFT_RESULT_STALE_EPOCH /
 * RAFT_RESULT_REJECTED describing the failure. */
static RaftProposalResult clusterRaftApplyNodeForget(sds data, raftPreValidationInfo *prevalidation) {
    clusterRaftState *rs = RAFT_STATE();
    RaftProposalResult result = RAFT_RESULT_OK;
    int argc;
    sds *argv = sdssplitlen(data, sdslen(data), " ", 1, &argc);
    if (!argv || argc < 2) goto reject;

    clusterNode *node = clusterRaftLookupMember(argv[0], sdslen(argv[0]));
    /* Already forgotten or not joined yet: success (idempotent; may be a
     * no-op log entry). */
    if (!node) {
        if (prevalidation) result = RAFT_RESULT_UNCHANGED;
        goto done;
    }

    uint64_t epoch = strtoull(argv[1], NULL, 10);
    if (!clusterValidateShardEpoch(node->shard_id, epoch, prevalidation)) {
        result = RAFT_RESULT_STALE_EPOCH;
        goto reject;
    }

    if (nodeIsPrimary(node) && (node->num_replicas > 0 || node->numslots > 0)) {
        serverLog(LL_WARNING, "NODE_FORGET rejected: can't forget a primary with replicas or assigned slots.");
        goto reject;
    }

    if (prevalidation && node == myself) {
        if (rs->pending_reset && (server.cluster->size > 2 || !clusterRaftHasPeerMembers())) {
            /* Our own CLUSTER RESET: commit it, then step down. */
        } else if (rs->pending_reset && server.cluster->size == 2 && rs->pending_reset->got_leadership) {
            /* The other voter handed leadership to us while we were leaving,
             * so it is leaving too. Handing it back would go on forever. Wait
             * for its removal. */
            prevalidation->retry_after = rs->last_applied + 1;
            result = RAFT_RESULT_RETRY_AFTER;
        } else {
            /* With one other voter, it would need the commit of our removal
             * to win an election, so hand off leadership first. */
            result = RAFT_RESULT_LEADER_TRANSFER;
        }
    }
    if (prevalidation) goto done;

    if (node == myself) {
        clusterRaftForgetMyself();
        goto done;
    }

    /* Save shard_id before deleting the node. */
    char shard_id[CLUSTER_NAMELEN];
    memcpy(shard_id, node->shard_id, CLUSTER_NAMELEN);
    bool was_voter = nodeIsVoter(node);

    if (rs->role == RAFT_ROLE_LEADER) clusterRaftSendCommitBeforeDelete(node);

    /* clusterDelNode() frees the node's links. If we're processing a message
     * from one of them, detach it instead, so the message handler can detect
     * that the node it was talking to is gone and free the link. */
    clusterLink *link = rs->processing_link;
    if (link && link->node == node) {
        if (node->link == link) node->link = NULL;
        if (node->inbound_link == link) node->inbound_link = NULL;
        link->node = NULL;
    }
    clusterDelNode(node);
    if (was_voter && server.cluster->size > 0) server.cluster->size--;
    /* A leadership transfer to it ends here. Retry what waited for it. */
    if (rs->transfer_deadline && !memcmp(argv[0], rs->transfer_target, CLUSTER_NAMELEN)) {
        rs->transfer_deadline = 0;
        rs->todo_retry_proposals = 1;
    }
    rs->todo_update_slot_coverage = 1;
    clearCachedClusterSlotsResponse();
    rs->todo_save_config = 1;

    /* Bump shard epoch after successful delete. */
    uint64_t current = clusterGetShardEpoch(shard_id);
    clusterSetShardEpoch(shard_id, current == 0 ? 1 : current + 1);
    goto done;

reject:
    /* Keep the specific rejection reason if shard epoch validation failed. */
    if (result == RAFT_RESULT_OK) result = RAFT_RESULT_REJECTED;
done:
    if (argv) sdsfreesplitres(argv, argc);
    return result;
}


/* Callback for automatic failover proposals. On rejection (stale shard epoch or any
 * reason), re-schedule the failover if the primary is still failed. The next
 * attempt will rebuild the proposal with a fresh shard epoch. */
static void clusterRaftAutoFailoverCallback(void *ctx, const char *error) {
    UNUSED(ctx);
    if (!error) return; /* Success — nothing to do. */

    clusterNode *myself = getMyClusterNode();
    if (nodeIsReplica(myself) && myself->replicaof && nodeFailed(myself->replicaof)) {
        RAFT_STATE()->todo_schedule_failover = 1;
        serverLog(LL_NOTICE, "Automatic failover proposal rejected (%s), re-scheduling.", error);
    }
}

/* Returns the NODE_FORGET entry for node. Otherwise there's nothing to
 * propose: with *error if the node can't be forgotten now, or successfully
 * (*error set to NULL) if it's already forgotten. */
static sds raftBuildForgetNode(clusterNode *node, sds *error) {
    if (!node) return NULL; /* Already forgotten. */
    /* The leader would need another voter to hand off to. */
    if (!memcmp(node->name, RAFT_STATE()->leader, CLUSTER_NAMELEN) && !nodeFailed(node) && server.cluster->size <= 1) {
        *error = sdsnew("no eligible voting member available for leadership transfer");
        return NULL;
    }
    if (node->flags & CLUSTER_NODE_JOINING) {
        *error = sdsnew("node is not a cluster member yet");
        return NULL;
    }
    sds entry = sdsnew("NODE_FORGET ");
    entry = sdscatlen(entry, node->name, CLUSTER_NAMELEN);
    return sdscatfmt(entry, " %U", (unsigned long long)clusterGetShardEpoch(node->shard_id));
}

static void clusterRaftForgetNode(const char *node_id, size_t id_len, clusterForgetNodeRecheck recheck, void *ctx, void (*callback)(void *ctx, const char *error)) {
    clusterNode *node = clusterLookupNode(node_id, id_len < CLUSTER_NAMELEN ? id_len : CLUSTER_NAMELEN);
    sds error = NULL;
    sds entry = raftBuildForgetNode(node, &error);
    if (!entry) {
        if (callback) callback(ctx, error);
        sdsfree(error);
        return;
    }
    raftPendingProposal *pp = clusterRaftPropose(entry, ctx, callback);
    if (pp) {
        pp->recheck_forget = recheck;
        memcpy(pp->target, node->name, CLUSTER_NAMELEN);
    }
    sdsfree(entry);
}

static sds raftBuildSetReplicaOf(clusterNode *primary) {
    /* Propose SET_REPLICA_OF:
     * "<replica-id> <source-shard> <source-epoch> <primary-id-or-dash> <target-shard> <target-epoch>"
     * Source is myself's current shard. Target is the primary's shard (for assignment)
     * or a new random shard (for promotion to primary). */
    uint64_t source_epoch = clusterGetShardEpoch(myself->shard_id);
    char target_shard[CLUSTER_NAMELEN];
    uint64_t target_epoch;
    if (primary) {
        memcpy(target_shard, primary->shard_id, CLUSTER_NAMELEN);
        target_epoch = clusterGetShardEpoch(primary->shard_id);
    } else {
        getRandomHexChars(target_shard, CLUSTER_NAMELEN);
        target_epoch = 0;
    }

    sds entry = sdsnew("SET_REPLICA_OF ");
    entry = sdscatlen(entry, myself->name, CLUSTER_NAMELEN);
    entry = sdscatlen(entry, " ", 1);
    entry = sdscatlen(entry, myself->shard_id, CLUSTER_NAMELEN);
    entry = sdscatfmt(entry, " %U ", (unsigned long long)source_epoch);
    entry = sdscatlen(entry, primary ? primary->name : "-", primary ? CLUSTER_NAMELEN : 1);
    entry = sdscatlen(entry, " ", 1);
    entry = sdscatlen(entry, target_shard, CLUSTER_NAMELEN);
    entry = sdscatfmt(entry, " %U", (unsigned long long)target_epoch);
    return entry;
}

static void clusterRaftSetReplicaOf(clusterNode *primary,
                                    clusterSetReplicaOfRecheck recheck,
                                    void *ctx,
                                    void (*callback)(void *ctx, const char *error)) {
    sds entry = raftBuildSetReplicaOf(primary);
    raftPendingProposal *pp = clusterRaftPropose(entry, ctx, callback);
    if (pp && recheck) {
        pp->recheck_replica = recheck;
        if (primary) memcpy(pp->target, primary->name, CLUSTER_NAMELEN);
    }
    sdsfree(entry);
}

/* Recheck a request and rebuild its entry after applying the conflicting
 * index. Returns the entry to propose. If NULL is returned and *error
 * is set to non-NULL, the request is no longer valid. If NULL is returned
 * and *error is set to NULL, it's successful and there's no work left. */
static sds raftRebuildProposal(raftPendingProposal *pp, sds *error) {
    clusterNode *target = NULL;
    if (pp->target[0]) {
        target = clusterLookupNode(pp->target, CLUSTER_NAMELEN);
        if (!target && pp->type == RAFT_ENTRY_NODE_FORGET) return NULL;
        if (!target || (target->flags & CLUSTER_NODE_JOINING && pp->type != RAFT_ENTRY_NODE_FORGET)) {
            *error = sdscatprintf(sdsempty(), "Unknown node %.40s", pp->target);
            return NULL;
        }
    }

    switch (pp->type) {
    case RAFT_ENTRY_SLOT_CHANGE:
        if (pp->slots.own_slots) return raftBuildOwnSlots();
        if (!pp->slots.recheck) break;
        *error = pp->slots.recheck(pp->slots.ranges, pp->slots.numranges, target);
        if (*error) return NULL;
        return raftBuildSlotChange(pp->slots.ranges, pp->slots.numranges, target);
    case RAFT_ENTRY_SET_REPLICA_OF:
        if (!pp->recheck_replica) break;
        *error = pp->recheck_replica(target);
        if (*error) return NULL;
        /* A last-slot migration follows the new primary after failover.
         * An explicit REPLICATE has already rejected a demoted target. */
        return raftBuildSetReplicaOf(target ? clusterNodeGetPrimary(target) : NULL);
    case RAFT_ENTRY_NODE_FORGET:
        if (!pp->recheck_forget) break;
        *error = pp->recheck_forget(target);
        if (*error) return NULL;
        return raftBuildForgetNode(target, error);
    case RAFT_ENTRY_FAILOVER:
        if (!target) break; /* Automatic failover is rescheduled by cron. */
        if (!nodeIsReplica(myself) || myself->replicaof != target ||
            memcmp(target->shard_id, pp->failover.shard, CLUSTER_NAMELEN)) {
            *error = sdsnew("Primary changed during failover");
            return NULL;
        }
        /* A coordinated failover must still be covered by the original pause. */
        if (pp->failover.deadline &&
            (monotonicMs() >= pp->failover.deadline || nodeFailed(target) || !target->link ||
             server.repl_state != REPL_STATE_CONNECTED || replicationGetReplicaOffset() != pp->failover.offset)) {
            *error = sdsnew("Manual failover no longer coordinated");
            return NULL;
        }
        return raftBuildFailover(target);
    }
    *error = sdsnew(STALE_SHARD_EPOCH_REJECTION_MSG);
    return NULL;
}

static void clusterRaftFailover(int force, int takeover, void *ctx, void (*callback)(void *ctx, const char *error)) {
    UNUSED(takeover);
    clusterNode *primary = myself->replicaof;
    if (!primary) {
        if (callback) callback(ctx, "no primary to fail over");
        return;
    }

    if (force) {
        /* FORCE/TAKEOVER: propose immediately without coordination. */
        raftProposeManualFailover(primary, 0, 0, ctx, callback);
    } else {
        /* Coordinated failover: ask primary to pause writes, then wait
         * for replication to catch up before proposing. */
        clusterRaftState *rs = RAFT_STATE();
        if (rs->mf_end) {
            if (callback) callback(ctx, "manual failover already in progress");
            return;
        }
        if (!primary->link) {
            if (callback) callback(ctx, "no link to primary");
            return;
        }
        rs->mf_end = monotonicMs() + server.cluster_mf_timeout;
        rs->mf_primary_offset = -1;
        rs->mf_ctx = ctx;
        rs->mf_callback = callback;

        /* Send FAILOVER_PREPARE to the primary. */
        sds msg = wireNewMsg("FAILOVER_PREPARE");
        msg = wireFinishMsg(msg);
        clusterRaftSendMsg(primary->link, msg);
    }
}

static void clusterRaftMeet(const char *ip, int port, int cport, void *ctx, void (*callback)(void *ctx, const char *error)) {
    char norm_ip[NET_IP_STR_LEN];
    struct sockaddr_storage sa;

    if (clusterRaftIsForgotten()) {
        if (callback) callback(ctx, "This node was removed from its cluster, use CLUSTER RESET first");
        return;
    }

    /* IP validation and normalization. */
    if (inet_pton(AF_INET, ip, &(((struct sockaddr_in *)&sa)->sin_addr))) {
        sa.ss_family = AF_INET;
    } else if (inet_pton(AF_INET6, ip, &(((struct sockaddr_in6 *)&sa)->sin6_addr))) {
        sa.ss_family = AF_INET6;
    } else {
        if (callback) callback(ctx, "Invalid node address specified");
        return;
    }

    memset(norm_ip, 0, NET_IP_STR_LEN);
    if (sa.ss_family == AF_INET)
        inet_ntop(AF_INET, &(((struct sockaddr_in *)&sa)->sin_addr), norm_ip, NET_IP_STR_LEN);
    else
        inet_ntop(AF_INET6, &(((struct sockaddr_in6 *)&sa)->sin6_addr), norm_ip, NET_IP_STR_LEN);

    /* Check if we already have a handshake in progress for this address. */
    dictIterator *di = dictGetSafeIterator(server.cluster->nodes);
    dictEntry *de;
    clusterNode *handshake = NULL;
    while ((de = dictNext(di)) != NULL) {
        clusterNode *n = dictGetVal(de);
        if (!nodeInHandshake(n)) continue;
        if (!strcasecmp(n->ip, norm_ip) && getNodeDefaultClientPort(n) == port && n->cport == cport) {
            handshake = n;
            break;
        }
    }
    dictReleaseIterator(di);

    if (!handshake) {
        /* CLUSTER_NODE_MEET stays set until the MEET is answered, so that we
         * reconnect if the link drops before then. */
        clusterNode *n = createClusterNode(NULL, CLUSTER_NODE_JOINING | CLUSTER_NODE_HANDSHAKE | CLUSTER_NODE_MEET);
        memcpy(n->ip, norm_ip, sizeof(n->ip));
        if (server.tls_cluster) {
            n->tls_port = port;
        } else {
            n->tcp_port = port;
        }
        n->cport = cport;
        clusterAddNode(n);
        handshake = n;
    }

    /* Store callback — it fires when the nodes are joined in the cluster. */
    if (callback) {
        clusterRaftState *rs = RAFT_STATE();
        raftPendingMeet *pm = zmalloc(sizeof(*pm));
        pm->node = handshake;
        pm->ctx = ctx;
        pm->callback = callback;
        listAddNodeTail(rs->pending_meets, pm);
    }

    /* Connect to the new node in beforeSleep, not waiting for cron. */
    RAFT_STATE()->todo_connect_nodes = 1;
}

/* Reset the cluster to a clean state. Much of this is similar to
 * clusterLegacyReset and could be de-duplicated into common code. */
static void clusterRaftResetLocal(int hard, bool was_replica) {
    clusterRaftState *rs = RAFT_STATE();

    /* Unassign all slots. */
    for (int j = 0; j < CLUSTER_SLOTS; j++) clusterDelSlot(j);

    /* Recreate shards dict. */
    dictEmpty(server.cluster->shards, NULL);
    dictEmpty(rs->shard_epochs, NULL);

    /* Forget all nodes except myself. */
    dictIterator *di = dictGetSafeIterator(server.cluster->nodes);
    dictEntry *de;
    while ((de = dictNext(di)) != NULL) {
        clusterNode *node = dictGetVal(de);
        if (node == myself) continue;
        clusterRaftUnblockMeets(node, "cluster reset");
        clusterDelNode(node);
    }
    dictReleaseIterator(di);

    /* Reset raft state. */
    for (uint64_t i = 0; i < rs->log_count; i++) {
        sdsfree(rs->log[i]->data);
        zfree(rs->log[i]);
    }
    rs->log_count = 0;
    /* Clear pending proposals. */
    listIter li;
    listNode *ln;
    listRewind(rs->pending_proposals, &li);
    while ((ln = listNext(&li)) != NULL) {
        clusterRaftFinishPendingProposal(ln, "cluster reset");
    }
    listEmpty(rs->deferred_meets);
    listEmpty(rs->pending_reads);
    rs->max_unchanged_index = 0;
    rs->current_term = 1;
    rs->transfer_deadline = 0;
    rs->ae_ack_index = 0;
    rs->ae_ack_term = 0;
    memset(rs->leader, 0, CLUSTER_NAMELEN);
    memset(rs->voted_for, 0, CLUSTER_NAMELEN);
    rs->commit_index = 0;
    rs->last_applied = 0;
    rs->snapshot_term = 0;
    rs->log_count = 0;
    rs->log_trim_index = 0;
    rs->log_trim_term = 0;
    rs->role = RAFT_ROLE_LEADER;
    rs->failover_time = 0;
    clusterRaftCancelManualFailover();
    server.cluster->size = 0;
    myself->flags |= CLUSTER_NODE_JOINING;
    myself->flags &= ~(CLUSTER_NODE_LEARNER | CLUSTER_NODE_FAIL);

    /* Change node ID, also for a soft reset. The node is new, so the old
     * cluster can't take it for its old member, e.g. count it as a voter. */
    sds oldname = sdsnewlen(myself->name, CLUSTER_NAMELEN);
    dictDelete(server.cluster->nodes, oldname);
    sdsfree(oldname);
    getRandomHexChars(myself->name, CLUSTER_NAMELEN);
    clusterAddNode(myself);

    /* New shard-id. */
    clusterRemoveNodeFromShard(myself);
    getRandomHexChars(myself->shard_id, CLUSTER_NAMELEN);
    clusterAddNodeToShard(myself->shard_id, myself);

    /* If replica, promote to primary and flush data. */
    if (was_replica || nodeIsReplica(myself)) {
        myself->flags &= ~CLUSTER_NODE_REPLICA;
        myself->flags |= CLUSTER_NODE_PRIMARY;
        myself->replicaof = NULL;
        replicationUnsetPrimary();
        flushAllDataAndResetRDB(server.lazyfree_lazy_user_flush ? EMPTYDB_ASYNC : EMPTYDB_NO_FLAGS);
    }

    /* A new node is a new cluster. */
    clusterRaftNewClusterId();

    rs->todo_update_slot_coverage = 1;
    clearCachedClusterSlotsResponse();
    rs->todo_save_config = 1;
    serverLog(LL_NOTICE, "Cluster %s reset, now I'm %.40s",
              hard ? "hard" : "soft", myself->name);
}

#define RAFT_RESET_NO_QUORUM_MSG "-TIMEOUT Cluster consensus not reached in time, use CLUSTER RESET HARD to reset anyway"

static void clusterRaftEndReset(raftPendingReset *pr, const char *error) {
    RAFT_STATE()->pending_reset = NULL;
    if (pr->paused) unpauseActions(PAUSE_DURING_FAILOVER);
    pr->callback(pr->ctx, error);
    zfree(pr);
}

/* Our FAILOVER or SLOT_CHANGE for CLUSTER RESET was committed or failed. */
static void clusterRaftResetHandedOver(void *ctx, const char *error) {
    raftPendingReset *pr = ctx;
    if (!error) {
        pr->next = true;
    } else if (strncmp(error, "-TIMEOUT", 8)) {
        clusterRaftEndReset(pr, error);
    } else if (pr->hard) {
        /* As when leaving without a quorum. */
        serverLog(LL_WARNING, "CLUSTER RESET: couldn't hand over the slots (%s). Resetting anyway.", error);
        pr->left = true;
    } else {
        clusterRaftEndReset(pr, RAFT_RESET_NO_QUORUM_MSG);
    }
}

/* A replica that has acked up to this offset, or NULL. */
static clusterNode *clusterRaftCaughtUpReplica(long long offset) {
    listIter li;
    listNode *ln;
    listRewind(server.replicas, &li);
    while ((ln = listNext(&li)) != NULL) {
        client *r = listNodeValue(ln);
        if (r->repl_data->repl_state != REPLICA_STATE_ONLINE ||
            r->repl_data->repl_ack_off < offset || !r->repl_data->replica_nodeid) continue;
        clusterNode *n = clusterLookupNode(r->repl_data->replica_nodeid, sdslen(r->repl_data->replica_nodeid));
        if (n && n->replicaof == myself) return n;
    }
    return NULL;
}

/* Our NODE_FORGET for CLUSTER RESET was committed or failed. The reset runs
 * in beforeSleep, since this runs while the log and the pending proposals
 * are in use. */
static void clusterRaftResetLeft(void *ctx, const char *error) {
    raftPendingReset *pr = ctx;
    /* A timeout doesn't tell us that the cluster has lost its quorum for
     * good. If we reset anyway, the cluster keeps our old ID as a member that
     * never comes back, and without that voter it may never get a quorum
     * again. So only a hard reset goes ahead. A node that has become a primary
     * with slots or replicas meanwhile stays. */
    bool timeout = error && !strncmp(error, "-TIMEOUT", 8);
    bool primary = nodeIsPrimary(myself) && (myself->numslots > 0 || myself->num_replicas > 0);
    if (error && !(timeout && pr->hard && !primary)) {
        clusterRaftEndReset(pr, timeout && !pr->hard ? RAFT_RESET_NO_QUORUM_MSG : error);
        return;
    }
    if (error) serverLog(LL_WARNING, "CLUSTER RESET: couldn't leave the cluster (%s). Resetting anyway.", error);
    pr->left = true;
}

/* As with gossip, a primary ends up without slots and replicas: a replica
 * that has all our writes takes over, or without replicas, our slots are
 * unassigned. Then we leave the cluster. */
static void clusterRaftResetNextStep(raftPendingReset *pr) {
    /* Also a primary that handed over to its replica: it may have data of the
     * new primary by the time it leaves. */
    if (nodeIsReplica(myself)) pr->was_replica = true;
    if (nodeIsPrimary(myself) && myself->num_replicas > 0) {
        pr->failover_end = monotonicMs() + server.cluster_mf_timeout;
    } else if (nodeIsPrimary(myself) && myself->numslots > 0) {
        slotRange all = {0, CLUSTER_SLOTS - 1};
        clusterRaftSlotChange(&all, 1, NULL, pr, clusterRaftResetHandedOver);
    } else {
        clusterRaftForgetNode(myself->name, CLUSTER_NAMELEN, pr, clusterRaftResetLeft);
    }
}

static void clusterRaftFinishReset(void) {
    clusterRaftState *rs = RAFT_STATE();
    raftPendingReset *pr = rs->pending_reset;
    if (!pr) return;
    if (pr->failover_end && !nodeIsPrimary(myself)) {
        /* A replica took over meanwhile. */
        pr->failover_end = 0;
        pr->next = true;
    } else if (pr->failover_end) {
        clusterNode *replica = clusterRaftCaughtUpReplica(pr->repl_offset);
        if (replica) {
            pr->failover_end = 0;
            sds entry = sdsnew("FAILOVER ");
            entry = sdscatlen(entry, replica->name, CLUSTER_NAMELEN);
            entry = sdscatlen(entry, " ", 1);
            entry = sdscatlen(entry, myself->name, CLUSTER_NAMELEN);
            entry = sdscatlen(entry, " ", 1);
            entry = sdscatlen(entry, myself->shard_id, CLUSTER_NAMELEN);
            entry = sdscatfmt(entry, " %U", (unsigned long long)clusterGetShardEpoch(myself->shard_id));
            clusterRaftPropose(entry, pr, clusterRaftResetHandedOver);
            sdsfree(entry);
        } else if (monotonicMs() > pr->failover_end && pr->hard) {
            /* As when leaving without a quorum. */
            serverLog(LL_WARNING, "CLUSTER RESET: no replica caught up in time to take over. Resetting anyway.");
            pr->failover_end = 0;
            pr->left = true;
        } else if (monotonicMs() > pr->failover_end) {
            clusterRaftEndReset(pr, "No replica caught up in time to take over");
        }
    } else if (pr->next) {
        pr->next = false;
        clusterRaftResetNextStep(pr);
    } else if (pr->left) {
        clusterRaftResetLocal(pr->hard, pr->was_replica);
        clusterRaftEndReset(pr, NULL);
    }
}

/* CLUSTER RESET. A member leaves the cluster first. Otherwise the leader
 * keeps sending it the log, which adds it back with its old role. */
static void clusterRaftResetCluster(int hard, void *ctx, void (*callback)(void *ctx, const char *error)) {
    clusterRaftState *rs = RAFT_STATE();
    if (rs->pending_reset) {
        callback(ctx, "CLUSTER RESET is already in progress");
        return;
    }
    /* Not a member. */
    if (!clusterRaftHasPeerMembers() || (myself->flags & CLUSTER_NODE_JOINING)) {
        clusterRaftResetLocal(hard, false);
        callback(ctx, NULL);
        return;
    }
    if (nodeIsVoter(myself) && server.cluster->size <= 1) {
        callback(ctx, "CLUSTER RESET can't remove the only voter of the cluster");
        return;
    }
    raftPendingReset *pr = zcalloc(sizeof(*pr));
    pr->hard = hard;
    pr->ctx = ctx;
    pr->callback = callback;
    rs->pending_reset = pr;

    /* As with gossip, cancel a manual failover and slot exports. Pause
     * writes, so that no key is written to a slot we hand over. Ask the
     * replicas to ack before the pause, which holds the request back. An ack
     * doesn't count the GETACK it answers, so ask twice: the second ack
     * covers all our writes, and shows that the replica is alive now. */
    clusterRaftCancelManualFailover();
    clusterCloseAllSlots();
    clusterFailAllSlotExportsWithMessage("cluster reset");
    if (nodeIsPrimary(myself) && (myself->num_replicas > 0 || myself->numslots > 0)) {
        if (!isPausedActions(PAUSE_ACTION_REPLICA)) sendGetackToReplicas();
        pr->repl_offset = server.primary_repl_offset;
        if (!isPausedActions(PAUSE_ACTION_REPLICA)) sendGetackToReplicas();
        pauseActions(PAUSE_DURING_FAILOVER, LLONG_MAX, PAUSE_ACTIONS_CLIENT_WRITE_SET);
        pr->paused = true;
    }
    clusterRaftResetNextStep(pr);
}

static int clusterRaftSpecialCommand(client *c) {
    /* Accept SET-CONFIG-EPOCH and BUMPEPOCH as no-ops for compatibility
     * with cluster setup tools. Raft uses terms instead of epochs. */
    if (!strcasecmp(objectGetVal(c->argv[1]), "set-config-epoch") && c->argc == 3) {
        addReply(c, shared.ok);
        return 1;
    } else if (!strcasecmp(objectGetVal(c->argv[1]), "bumpepoch") && c->argc == 2) {
        /* No config epochs in Raft. Reply like gossip for tools and tests. */
        addReplyStatusFormat(c, "BUMPED %llu", (unsigned long long)clusterGetShardEpoch(myself->shard_id));
        return 1;
    }
    return 0;
}

/* --------------------------------------------------------------------------
 * vtable
 * -------------------------------------------------------------------------- */

clusterBusType clusterRaftBus = {
    .init = clusterRaftInit,
    .initLast = clusterRaftInitLast,
    .cron = clusterRaftCron,
    .beforeSleep = clusterRaftBeforeSleep,
    .prepareShutdown = clusterRaftPrepareShutdown,
    .handleServerShutdown = clusterRaftHandleServerShutdown,
    .validateMessageHeader = clusterRaftValidateMessageHeader,
    .processMessage = clusterRaftProcessMessage,
    .getNodeConnectAddress = clusterRaftGetNodeConnectAddress,
    .postConnect = clusterRaftPostConnect,
    .onLinkFree = clusterRaftOnLinkFree,
    .publishMessageLengthValid = clusterRaftPublishMessageLengthValid,
    .propagatePublish = clusterRaftPropagatePublish,
    .sendModuleMessage = clusterRaftSendModuleMessage,
    .onMyselfUpdated = clusterRaftUpdateMyself,
    .scheduleUpdateState = clusterRaftScheduleUpdateState,
    .getConnectionsCount = clusterRaftGetConnectionsCount,
    .resetStats = clusterRaftResetStats,
    .appendInfoFields = clusterRaftAppendInfoFields,
    .getFailureReportsCount = clusterRaftGetFailureReportsCount,
    .getNodePingPongEpoch = clusterRaftGetNodePingPongEpoch,
    .setNodePingPongEpoch = clusterRaftSetNodePingPongEpoch,
    .setNodeFailed = NULL,
    .appendVarsLine = clusterRaftAppendVarsLine,
    .parseVarsLine = clusterRaftParseVarsLine,
    .parseLogLine = clusterRaftParseLogLine,
    .appendLogLines = clusterRaftAppendLogLines,
    .postLoad = clusterRaftPostLoad,
    .initNodeData = clusterRaftInitNodeData,
    .freeNodeData = clusterRaftFreeNodeData,
    .slotChange = clusterRaftSlotChange,
    .isSlotChangePending = clusterRaftIsSlotChangePending,
    .cancelManualFailover = clusterRaftCancelManualFailover,
    .cancelAutomaticFailover = clusterRaftCancelAutomaticFailover,
    .forgetNode = clusterRaftForgetNode,
    .setReplicaOf = clusterRaftSetReplicaOf,
    .failover = clusterRaftFailover,
    .meet = clusterRaftMeet,
    .resetCluster = clusterRaftResetCluster,
    .protocolSubcommand = clusterRaftSpecialCommand,
};
