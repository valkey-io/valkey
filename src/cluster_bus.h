#ifndef CLUSTER_BUS_H
#define CLUSTER_BUS_H

#include <stdbool.h>
#include <stdint.h>

typedef char *sds;
struct serverObject;
struct client;
struct clusterLink;
typedef struct clusterNode clusterNode;

/* Bit flags for the onMyselfUpdated callback */
#define CLUSTER_UPDATED_NOFAILOVER (1 << 0)
#define CLUSTER_UPDATED_REPLICAPRIORITY (1 << 1)
#define CLUSTER_UPDATED_VOTER (1 << 2)

/* Interface for cluster bus protocol implementations.
 * Only includes operations that code outside the protocol
 * implementation needs to call. Internal functions (e.g.
 * message building, gossip processing) stay private to
 * the implementation. */
typedef struct clusterBusType {
    /* Lifecycle — called from server.c */
    void (*init)(void);
    void (*initLast)(void);
    void (*cron)(void);
    void (*beforeSleep)(bool blocked);
    void (*prepareShutdown)(void); /* Called early in shutdown to allow graceful handoff. */
    void (*handleServerShutdown)(void);

    /* Cluster link message handling — called from cluster_link.c */

    /* Validate the message header (first RCVBUF_MIN_READ_LEN bytes)
     * and return the total message length. Returns 0 if invalid. */
    uint32_t (*validateMessageHeader)(char *header);

    /* Process a complete message in link->rcvbuf. Returns 1 on success,
     * 0 if the link is no longer valid (freed). */
    int (*processMessage)(struct clusterLink *link);

    /* Get the address to open an outbound link to. ip has room for
     * NET_IP_STR_LEN bytes. If NULL, the node's ip and cport are used. */
    void (*getNodeConnectAddress)(clusterNode *node, char *ip, int *cport);

    /* Called after an outbound link connection is established. The
     * implementation typically sends an initial message (e.g. PING). */
    void (*postConnect)(struct clusterLink *link);

    /* Called when a link that belongs to a node is freed, for whatever reason
     * and whichever side closed it, while link->node is still set. Messages
     * queued on it or in flight are lost. Optional. */
    void (*onLinkFree)(struct clusterLink *link);

    /* Called after a config change updates myself's metadata (IP, ports,
     * hostname, flags, etc.). The protocol implementation should arrange for
     * the change to be persisted and propagated. The `updated` argument is a
     * bitwise-or of the CLUSTER_UPDATED_* macros. Only some updates require a
     * bit flag, for which some implementation require additional action. */
    void (*onMyselfUpdated)(int updated);

    /* Schedule a cluster state recalculation (OK/FAIL) in the next
     * beforeSleep cycle. Called from config.c when local policy (e.g.
     * cluster-require-full-coverage) changes. */
    void (*scheduleUpdateState)(void);

    /* Message propagation — called from pubsub.c, module.c */
    int (*publishMessageLengthValid)(struct serverObject *channel, struct serverObject *message);
    void (*propagatePublish)(struct serverObject *channel, struct serverObject *message, int sharded);
    int (*sendModuleMessage)(const char *target, uint64_t module_id, uint8_t type, const char *payload, uint32_t len);

    /* Info and stats — called from server.c, networking.c, config.c */
    unsigned long (*getConnectionsCount)(void);
    void (*resetStats)(void);
    sds (*appendInfoFields)(sds info);
    int (*getFailureReportsCount)(clusterNode *node);

    /* Optionally refresh remote offsets for subsequent CLUSTER SHARDS calls. */
    void (*refreshReplicationOffsets)(void);

    /* Return protocol-specific per-node ping_sent, pong_received and
     * config_epoch for CLUSTER NODES output and nodes.conf serialization.
     * If NULL, all three are reported as 0. */
    void (*getNodePingPongEpoch)(clusterNode *node, long long *ping_sent, long long *pong_received, uint64_t *config_epoch);

    /* Set protocol-specific per-node fields when loading nodes.conf.
     * ping_sent and pong_received are booleans (non-zero means active).
     * config_epoch is the node's configuration epoch.
     * If NULL, these fields are ignored. */
    void (*setNodePingPongEpoch)(clusterNode *node, int ping_active, int pong_active, uint64_t config_epoch);

    /* Called when a node is marked as failed during nodes.conf loading.
     * If NULL, no protocol-specific action is taken. */
    void (*setNodeFailed)(clusterNode *node);

    /* Append protocol-specific variables to the nodes.conf content.
     * If NULL, no vars line is appended. */
    sds (*appendVarsLine)(sds config);

    /* Parse a protocol-specific variable from the nodes.conf "vars" line.
     * Returns 1 if the variable was handled, 0 otherwise. */
    int (*parseVarsLine)(const char *name, const char *value);

    /* Parse a "log" line from nodes.conf. argv/argc are the split line
     * (argv[0] is "log"). Returns C_OK, or C_ERR if the line is corrupt. */
    int (*parseLogLine)(sds *argv, int argc);

    /* Append "log" lines during a full config rewrite. */
    sds (*appendLogLines)(sds config);

    /* Called after nodes.conf is fully loaded, for post-load fixups
     * (e.g. ensuring currentEpoch >= max configEpoch). If NULL, skipped. */
    void (*postLoad)(void);

    /* Allocate and initialize protocol-specific data for a new node.
     * Sets node->protocol_data. If NULL, protocol_data is left as NULL. */
    void (*initNodeData)(clusterNode *node);

    /* Free protocol-specific per-node data allocated by initNodeData.
     * If NULL, protocol_data is not freed. */
    void (*freeNodeData)(clusterNode *node);

    /* Clean up any protocol-specific data associated with a node before it is deleted.
     * If NULL, no protocol-specific cleanup is performed. */
    void (*cleanupNode)(clusterNode *node);

    /* Slot ownership changes — called from cluster commands and slot migration.
     * Assigns or unassigns slots specified by an array of slot ranges. If
     * target is non-NULL, slots are assigned to target. If target is NULL,
     * slots are unassigned. If the target is myself and the slots were being
     * imported, the implementation handles finalization (e.g. epoch bump and
     * broadcast in the legacy protocol). The ctx pointer is passed through
     * to the callback, which is called when the change is applied.
     * For operations taking a recheck, NULL disables retries on conflict. */
    void (*slotChange)(slotRange *ranges, int numranges, clusterNode *target, clusterSlotChangeRecheck recheck, void *ctx, void (*callback)(void *ctx, const char *error));

    /* True while a slot change affecting our slots may still be applied, e.g.
     * after granting a slot handover whose outcome isn't decided yet. Callers
     * that must not act on the current slot ownership until then, like the
     * slot migration pause, wait while it's true. NULL means never. */
    bool (*isSlotChangePending)(void);

    /* Clean up any protocol-specific manual failover state. Called when the
     * node's role changes and any in-progress manual failover state is no
     * longer relevant. */
    void (*cancelManualFailover)(void);

    /* Reset automatic failover election state. Called when the node switches
     * to a new primary, since any previous election state is stale. */
    void (*cancelAutomaticFailover)(void);

    /* Node management — called from cluster commands.
     * Each callback performs the protocol-specific action and calls the
     * completion callback when done. The legacy implementation calls it
     * synchronously. A consensus-based implementation may call it after the
     * change is committed. The ctx pointer is passed through to the completion
     * callback. On success, error is NULL. On failure, error points to an error
     * message string. */
    void (*forgetNode)(const char *node_id, size_t id_len, clusterForgetNodeRecheck recheck, void *ctx, void (*callback)(void *ctx, const char *error));
    void (*setReplicaOf)(clusterNode *primary,
                         clusterSetReplicaOfRecheck recheck,
                         void *ctx,
                         void (*callback)(void *ctx, const char *error));
    void (*failover)(int force, int takeover, void *ctx, void (*callback)(void *ctx, const char *error));
    void (*meet)(const char *ip, int port, int cport, void *ctx, void (*callback)(void *ctx, const char *error));
    void (*resetCluster)(int hard);

    /* Handle protocol-specific CLUSTER subcommands (e.g. BUMPEPOCH,
     * SET-CONFIG-EPOCH). Returns 1 if handled, 0 if not recognized. */
    int (*protocolSubcommand)(client *c);
} clusterBusType;

extern clusterBusType *clusterCurrentBus;

#endif /* CLUSTER_BUS_H */
