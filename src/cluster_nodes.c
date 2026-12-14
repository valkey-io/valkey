/*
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

/*
 * cluster_nodes.c — Cluster node serialization and persistence.
 *
 * This file handles the nodes.conf file format: loading, saving, and locking.
 * It also contains the CLUSTER NODES text representation (used by both the
 * command and the config file), aux field handlers for node property
 * serialization, and slot info pair generation.
 */

#include "server.h"
#include "bio.h"
#include "cluster.h"
#include "cluster_bus.h"
#include "cluster_nodes.h"
#include "cluster_state.h"
#include "cluster_slot_stats.h"

#include <arpa/inet.h>
#include <sys/file.h>
#include <sys/stat.h>

/* -----------------------------------------------------------------------------
 * Nodes to string representation functions.
 * -------------------------------------------------------------------------- */

/* Aux fields were introduced in Redis OSS 7.2 to support the persistence
 * of various important node properties, such as shard id, in nodes.conf.
 * Aux fields take an explicit format of name=value pairs and have no
 * intrinsic order among them. Aux fields are always grouped together
 * at the end of the second column of each row after the node's IP
 * address/port/cluster_port and the optional hostname. Aux fields
 * are separated by ','. */

typedef int(aux_value_setter)(clusterNode *n, void *value, size_t length);
typedef sds(aux_value_getter)(clusterNode *n, sds s);
typedef int(aux_value_present)(clusterNode *n);

typedef struct {
    char *field;
    aux_value_setter *setter;
    aux_value_getter *getter;
    aux_value_present *isPresent;
} auxFieldHandler;

typedef enum {
    af_shard_id,
    af_human_nodename,
    af_tcp_port,
    af_tls_port,
    af_announce_client_ipv4,
    af_announce_client_ipv6,
    af_announce_client_tcp_port,
    af_announce_client_tls_port,
    af_availability_zone,
    af_replica_priority,
    af_voter,
    af_count, /* must be the last field */
} auxFieldIndex;

static int auxShardIdSetter(clusterNode *n, void *value, size_t length) {
    if (verifyClusterNodeId(value, length) == C_ERR) {
        return C_ERR;
    }
    if (memcmp(n->shard_id, value, CLUSTER_NAMELEN) == 0) {
        return C_OK;
    }
    clusterRemoveNodeFromShard(n);
    memcpy(n->shard_id, value, CLUSTER_NAMELEN);
    clusterAddNodeToShard(n->shard_id, n);
    /* If n has replicas, make sure they follow the new shard id. */
    for (int i = 0; i < n->num_replicas; i++) {
        if (memcmp(n->replicas[i]->shard_id, n->shard_id, CLUSTER_NAMELEN) != 0) {
            serverLog(LL_NOTICE,
                      "Node %.40s has a different shard id (%.40s) than its primary's shard id %.40s (%.40s). "
                      "Updating replica's shard id to match primary's shard id.",
                      n->replicas[i]->name, n->replicas[i]->shard_id, n->name, n->shard_id);
            clusterRemoveNodeFromShard(n->replicas[i]);
            memcpy(n->replicas[i]->shard_id, n->shard_id, CLUSTER_NAMELEN);
            clusterAddNodeToShard(n->shard_id, n->replicas[i]);
        }
    }
    return C_OK;
}

static sds auxShardIdGetter(clusterNode *n, sds s) {
    return sdscatlen(s, n->shard_id, CLUSTER_NAMELEN);
}

static int auxShardIdPresent(clusterNode *n) {
    return strlen(n->shard_id);
}

static int auxHumanNodenameSetter(clusterNode *n, void *value, size_t length) {
    if (sdslen(n->human_nodename) == length && !strncmp(value, n->human_nodename, length)) {
        return C_OK;
    }
    n->human_nodename = sdscpylen(n->human_nodename, value, length);
    return C_OK;
}

static sds auxHumanNodenameGetter(clusterNode *n, sds s) {
    return sdscat(s, n->human_nodename);
}

static int auxHumanNodenamePresent(clusterNode *n) {
    return sdslen(n->human_nodename);
}

static int auxAvailabilityZoneSetter(clusterNode *n, void *value, size_t length) {
    if (sdslen(n->availability_zone) == length && !strncmp(value, n->availability_zone, length)) {
        return C_OK;
    }
    n->availability_zone = sdscpylen(n->availability_zone, value, length);
    return C_OK;
}

static sds auxAvailabilityZoneGetter(clusterNode *n, sds s) {
    return sdscat(s, n->availability_zone);
}

static int auxAvailabilityZonePresent(clusterNode *n) {
    return sdslen(n->availability_zone);
}

static int auxAnnounceClientIpV4Setter(clusterNode *n, void *value, size_t length) {
    if (sdslen(n->announce_client_ipv4) == length && !strncmp(value, n->announce_client_ipv4, length)) {
        return C_OK;
    }
    if (length != 0) {
        struct sockaddr_in sa;
        if (inet_pton(AF_INET, (const char *)value, &(sa.sin_addr)) == 0) {
            return C_ERR;
        }
    }
    n->announce_client_ipv4 = sdscpylen(n->announce_client_ipv4, value, length);
    return C_OK;
}

static sds auxAnnounceClientIpV4Getter(clusterNode *n, sds s) {
    return sdscat(s, n->announce_client_ipv4);
}

static int auxAnnounceClientIpV4Present(clusterNode *n) {
    return sdslen(n->announce_client_ipv4) != 0;
}

static int auxAnnounceClientIpV6Setter(clusterNode *n, void *value, size_t length) {
    if (sdslen(n->announce_client_ipv6) == length && !strncmp(value, n->announce_client_ipv6, length)) {
        return C_OK;
    }
    if (length != 0) {
        struct sockaddr_in6 sa;
        if (inet_pton(AF_INET6, (const char *)value, &(sa.sin6_addr)) == 0) {
            return C_ERR;
        }
    }
    n->announce_client_ipv6 = sdscpylen(n->announce_client_ipv6, value, length);
    return C_OK;
}

static sds auxAnnounceClientIpV6Getter(clusterNode *n, sds s) {
    return sdscat(s, n->announce_client_ipv6);
}

static int auxAnnounceClientIpV6Present(clusterNode *n) {
    return sdslen(n->announce_client_ipv6) != 0;
}

static int auxTcpPortSetter(clusterNode *n, void *value, size_t length) {
    if (length > 5 || length < 1) return C_ERR;
    char buf[length + 1];
    memcpy(buf, (char *)value, length);
    buf[length] = '\0';
    n->tcp_port = atoi(buf);
    return (n->tcp_port < 0 || n->tcp_port >= 65536) ? C_ERR : C_OK;
}

static sds auxTcpPortGetter(clusterNode *n, sds s) {
    return sdscatfmt(s, "%i", n->tcp_port);
}

static int auxTcpPortPresent(clusterNode *n) {
    return n->tcp_port >= 0 && n->tcp_port < 65536;
}

static int auxTlsPortSetter(clusterNode *n, void *value, size_t length) {
    if (length > 5 || length < 1) return C_ERR;
    char buf[length + 1];
    memcpy(buf, (char *)value, length);
    buf[length] = '\0';
    n->tls_port = atoi(buf);
    return (n->tls_port < 0 || n->tls_port >= 65536) ? C_ERR : C_OK;
}

static sds auxTlsPortGetter(clusterNode *n, sds s) {
    return sdscatfmt(s, "%i", n->tls_port);
}

static int auxTlsPortPresent(clusterNode *n) {
    return n->tls_port >= 0 && n->tls_port < 65536;
}

static int auxAnnounceClientTcpPortSetter(clusterNode *n, void *value, size_t length) {
    if (length > 5 || length < 1) return C_ERR;
    char buf[length + 1];
    memcpy(buf, (char *)value, length);
    buf[length] = '\0';
    n->announce_client_tcp_port = atoi(buf);
    return (n->announce_client_tcp_port < 0 || n->announce_client_tcp_port >= 65536) ? C_ERR : C_OK;
}

static sds auxAnnounceClientTcpPortGetter(clusterNode *n, sds s) {
    return sdscatfmt(s, "%i", n->announce_client_tcp_port);
}

static int auxAnnounceClientTcpPortPresent(clusterNode *n) {
    return n->announce_client_tcp_port > 0 && n->announce_client_tcp_port < 65536;
}

static int auxAnnounceClientTlsPortSetter(clusterNode *n, void *value, size_t length) {
    if (length > 5 || length < 1) return C_ERR;
    char buf[length + 1];
    memcpy(buf, (char *)value, length);
    buf[length] = '\0';
    n->announce_client_tls_port = atoi(buf);
    return (n->announce_client_tls_port < 0 || n->announce_client_tls_port >= 65536) ? C_ERR : C_OK;
}

static sds auxAnnounceClientTlsPortGetter(clusterNode *n, sds s) {
    return sdscatfmt(s, "%i", n->announce_client_tls_port);
}

static int auxAnnounceClientTlsPortPresent(clusterNode *n) {
    return n->announce_client_tls_port > 0 && n->announce_client_tls_port < 65536;
}

int auxReplicaPrioritySetter(clusterNode *n, void *value, size_t length) {
    if (length < 1) return C_ERR;

    unsigned long long replica_priority;
    if (!string2ull((char *)value, length, &replica_priority)) return C_ERR;
    if (replica_priority > UINT_MAX) return C_ERR;

    n->replica_priority = (unsigned int)replica_priority;
    return C_OK;
}

sds auxReplicaPriorityGetter(clusterNode *n, sds s) {
    return sdscatfmt(s, "%u", n->replica_priority);
}

int auxReplicaPriorityPresent(clusterNode *n) {
    /* Only persist a non-zero priority. A node that doesn't advertise a
     * priority (old version or unset) is consistently treated as priority 0,
     * which is the default and the highest failover rank, so there's no need
     * to store the absent default. */
    return n->replica_priority != 0;
}

/* cluster-voter wish. auto is the default and is not stored. */
static int auxVoterSetter(clusterNode *n, void *value, size_t length) {
    if (length == 3 && !memcmp(value, "yes", 3)) {
        n->voter_policy = CLUSTER_VOTER_YES;
    } else if (length == 2 && !memcmp(value, "no", 2)) {
        n->voter_policy = CLUSTER_VOTER_NO;
    } else {
        return C_ERR;
    }
    return C_OK;
}

static sds auxVoterGetter(clusterNode *n, sds s) {
    return sdscat(s, n->voter_policy == CLUSTER_VOTER_YES ? "yes" : "no");
}

static int auxVoterPresent(clusterNode *n) {
    return n->voter_policy != CLUSTER_VOTER_AUTO;
}

/* Note that
 * 1. the order of the elements below must match that of their
 *    indices as defined in auxFieldIndex
 * 2. aux name can contain characters that pass the isValidAuxChar check only */
/* Address validation uses a temporary node. New setters that read
 * node fields or change cluster state must be handled there as well. */
auxFieldHandler auxFieldHandlers[] = {
    {"shard-id", auxShardIdSetter, auxShardIdGetter, auxShardIdPresent},
    {"nodename", auxHumanNodenameSetter, auxHumanNodenameGetter, auxHumanNodenamePresent},
    {"tcp-port", auxTcpPortSetter, auxTcpPortGetter, auxTcpPortPresent},
    {"tls-port", auxTlsPortSetter, auxTlsPortGetter, auxTlsPortPresent},
    {"client-ipv4", auxAnnounceClientIpV4Setter, auxAnnounceClientIpV4Getter, auxAnnounceClientIpV4Present},
    {"client-ipv6", auxAnnounceClientIpV6Setter, auxAnnounceClientIpV6Getter, auxAnnounceClientIpV6Present},
    {"client-tcp-port", auxAnnounceClientTcpPortSetter, auxAnnounceClientTcpPortGetter, auxAnnounceClientTcpPortPresent},
    {"client-tls-port", auxAnnounceClientTlsPortSetter, auxAnnounceClientTlsPortGetter, auxAnnounceClientTlsPortPresent},
    {"availability-zone", auxAvailabilityZoneSetter, auxAvailabilityZoneGetter, auxAvailabilityZonePresent},
    {"replica-priority", auxReplicaPrioritySetter, auxReplicaPriorityGetter, auxReplicaPriorityPresent},
    {"voter", auxVoterSetter, auxVoterGetter, auxVoterPresent},
};

struct clusterNodeFlags {
    int flag;
    char *name;
};

static struct clusterNodeFlags clusterNodeFlagsTable[] = {
    {CLUSTER_NODE_MYSELF, "myself,"},
    {CLUSTER_NODE_PRIMARY, "master,"},
    {CLUSTER_NODE_REPLICA, "slave,"},
    {CLUSTER_NODE_PFAIL, "fail?,"},
    {CLUSTER_NODE_FAIL, "fail,"},
    {CLUSTER_NODE_HANDSHAKE, "handshake,"},
    {CLUSTER_NODE_NOADDR, "noaddr,"},
    {CLUSTER_NODE_NOFAILOVER, "nofailover,"},
    {CLUSTER_NODE_LEARNER, "learner,"}};

/* Concatenate the comma separated list of node flags to the given SDS
 * string 'ci'. */
sds representClusterNodeFlags(sds ci, int flags) {
    size_t orig_len = sdslen(ci);
    int i, size = sizeof(clusterNodeFlagsTable) / sizeof(struct clusterNodeFlags);
    for (i = 0; i < size; i++) {
        struct clusterNodeFlags *nodeflag = clusterNodeFlagsTable + i;
        if (flags & nodeflag->flag) ci = sdscat(ci, nodeflag->name);
    }
    /* If no flag was added, add the "noflags" special flag. */
    if (sdslen(ci) == orig_len) ci = sdscat(ci, "noflags,");
    sdsIncrLen(ci, -1); /* Remove trailing comma. */
    return ci;
}

/* Concatenate the slot ownership information to the given SDS string 'ci'.
 * If the slot ownership is in a contiguous block, it's represented as start-end pair,
 * else each slot is added separately. */
static sds representSlotInfo(sds ci, uint16_t *slot_info_pairs, int slot_info_pairs_count) {
    for (int i = 0; i < slot_info_pairs_count; i += 2) {
        unsigned int start = slot_info_pairs[i];
        unsigned int end = slot_info_pairs[i + 1];
        if (start == end) {
            ci = sdscatfmt(ci, " %u", start);
        } else {
            ci = sdscatfmt(ci, " %u-%u", start, end);
        }
    }
    return ci;
}

/* Append the address+aux string for a node to an sds: ip:port@cport[,hostname][,aux=val]*
 * This is the same format used in the second column of nodes.conf.
 * skip_aux is a bitmask of auxFieldIndex values to omit. */
static sds clusterNodeAppendAddressStringSkip(sds s, clusterNode *node, int tls_primary, unsigned int skip_aux) {
    int port = tls_primary ? node->tls_port : node->tcp_port;
    s = sdscatfmt(s, "%s:%i@%i", node->ip, port, node->cport);
    if (sdslen(node->hostname) != 0) {
        s = sdscatfmt(s, ",%s", node->hostname);
    } else {
        s = sdscatlen(s, ",", 1);
    }
    for (int i = af_count - 1; i >= 0; i--) {
        if (skip_aux & (1u << i)) continue;
        if ((tls_primary && i == af_tls_port) || (!tls_primary && i == af_tcp_port)) continue;
        if (auxFieldHandlers[i].isPresent(node)) {
            s = sdscatfmt(s, ",%s=", auxFieldHandlers[i].field);
            s = auxFieldHandlers[i].getter(node, s);
        }
    }
    return s;
}

sds clusterNodeAppendAddressString(sds s, clusterNode *node, int tls_primary) {
    return clusterNodeAppendAddressStringSkip(s, node, tls_primary, 0);
}

/* Like clusterNodeAppendAddressString but omits shard-id, which is managed
 * by dedicated raft log entries (NODE_JOIN, SET_REPLICA_OF). */
sds clusterNodeAppendAddressStringNoShardId(sds s, clusterNode *node, int tls_primary) {
    return clusterNodeAppendAddressStringSkip(s, node, tls_primary, 1u << af_shard_id);
}

/* Parse an address+aux string onto a node. The string format is:
 * ip:port@cport[,hostname][,aux=val]*
 * Returns C_OK on success, C_ERR on parse error. The input string is modified. */
static int clusterNodeParseAddressStringInternal(clusterNode *n, char *str, int validate_only) {
    int aux_argc;
    sds *aux_argv = sdssplitlen(str, strlen(str), ",", 1, &aux_argc);
    if (aux_argv == NULL) return C_ERR;

    char *p = strrchr(aux_argv[0], ':');
    if (!p) goto err;
    size_t iplen = p - aux_argv[0];
    if (iplen >= sizeof(n->ip)) goto err;

    /* Hostname */
    if (aux_argc > 1 && sdslen(aux_argv[1]) > 0) {
        n->hostname = sdscpy(n->hostname, aux_argv[1]);
    } else if (sdslen(n->hostname) != 0) {
        sdsclear(n->hostname);
    }

    /* Aux fields */
    int aux_tcp_port = 0, aux_tls_port = 0;
    for (int i = 2; i < aux_argc; i++) {
        int field_argc;
        sds *field_argv = sdssplitlen(aux_argv[i], sdslen(aux_argv[i]), "=", 1, &field_argc);
        if (field_argv == NULL || field_argc != 2) {
            if (field_argv) sdsfreesplitres(field_argv, field_argc);
            goto err;
        }
        if (!isValidAuxString(field_argv[0], sdslen(field_argv[0])) ||
            !isValidAuxString(field_argv[1], sdslen(field_argv[1]))) {
            sdsfreesplitres(field_argv, field_argc);
            goto err;
        }
        int found = 0;
        for (unsigned j = 0; j < af_count; j++) {
            if (sdslen(field_argv[0]) != strlen(auxFieldHandlers[j].field) ||
                memcmp(field_argv[0], auxFieldHandlers[j].field, sdslen(field_argv[0])) != 0)
                continue;
            found = 1;
            aux_tcp_port |= j == af_tcp_port;
            aux_tls_port |= j == af_tls_port;
            /* A temporary node must not be added to the cluster's shards. */
            int valid = validate_only && j == af_shard_id
                            ? verifyClusterNodeId(field_argv[1], sdslen(field_argv[1]))
                            : auxFieldHandlers[j].setter(n, field_argv[1], sdslen(field_argv[1]));
            if (valid != C_OK) {
                sdsfreesplitres(field_argv, field_argc);
                goto err;
            }
        }
        sdsfreesplitres(field_argv, field_argc);
        if (!found) goto err;
    }

    /* ip:port@cport */
    *p = '\0';
    memcpy(n->ip, aux_argv[0], iplen + 1);
    char *port = p + 1;
    char *busp = strchr(port, '@');
    if (busp) {
        *busp = '\0';
        busp++;
    }
    if (!aux_tcp_port && !aux_tls_port) {
        if (server.tls_cluster)
            n->tls_port = atoi(port);
        else
            n->tcp_port = atoi(port);
    } else if (!aux_tcp_port) {
        n->tcp_port = atoi(port);
    } else if (!aux_tls_port) {
        n->tls_port = atoi(port);
    }
    n->cport = busp ? atoi(busp) : (getNodeDefaultClientPort(n) + CLUSTER_PORT_INCR);

    sdsfreesplitres(aux_argv, aux_argc);
    return C_OK;

err:
    sdsfreesplitres(aux_argv, aux_argc);
    return C_ERR;
}

/* Validate a node address with the same parser used when loading it,
 * without changing a member or the cluster's shard lists. */
static int clusterValidateNodeAddressString(char *str) {
    clusterNode node = {0};
    node.hostname = sdsempty();
    node.human_nodename = sdsempty();
    node.availability_zone = sdsempty();
    node.announce_client_ipv4 = sdsempty();
    node.announce_client_ipv6 = sdsempty();

    int valid = clusterNodeParseAddressStringInternal(&node, str, 1);
    sdsfree(node.hostname);
    sdsfree(node.human_nodename);
    sdsfree(node.availability_zone);
    sdsfree(node.announce_client_ipv4);
    sdsfree(node.announce_client_ipv6);
    return valid;
}

int clusterNodeParseAddressString(clusterNode *n, char *str) {
    if (clusterValidateNodeAddressString(str) == C_ERR) return C_ERR;
    return clusterNodeParseAddressStringInternal(n, str, 0);
}

/* Generate a csv-alike representation of the specified cluster node.
 * See clusterGenNodesDescription() top comment for more information.
 *
 * If a client is provided, we're creating a reply to the CLUSTER NODES command.
 * If client is NULL, we are creating the content of nodes.conf.
 *
 * The function returns the string representation as an SDS string. */
sds clusterGenNodeDescription(client *c, clusterNode *node, int tls_primary) {
    int j, start;
    sds ci;

    /* Node coordinates */
    ci = sdscatlen(sdsempty(), node->name, CLUSTER_NAMELEN);
    ci = sdscatlen(ci, " ", 1);
    if (c == NULL) {
        /* nodes.conf: use the canonical address+aux format */
        ci = clusterNodeAppendAddressString(ci, node, tls_primary);
    } else {
        /* CLUSTER NODES reply: use client-facing IP/port, no aux fields */
        int port = clusterNodeClientPort(node, tls_primary, c);
        char *ip = clusterNodeIp(node, c);
        ci = sdscatfmt(ci, "%s:%i@%i", ip, port, node->cport);
        if (sdslen(node->hostname) != 0) {
            ci = sdscatfmt(ci, ",%s", node->hostname);
        }
    }

    /* Flags */
    ci = sdscatlen(ci, " ", 1);
    ci = representClusterNodeFlags(ci, node->flags);

    /* Replica of... or just "-" */
    ci = sdscatlen(ci, " ", 1);
    if (node->replicaof)
        ci = sdscatlen(ci, node->replicaof->name, CLUSTER_NAMELEN);
    else
        ci = sdscatlen(ci, "-", 1);

    /* Latency from the POV of this node, config epoch, link status.
     * Protocol implementations provide these via getNodePingPongEpoch.
     * If the callback is NULL, all three are reported as 0. */
    long long ping_sent = 0, pong_received = 0;
    uint64_t config_epoch = 0;
    if (clusterCurrentBus->getNodePingPongEpoch)
        clusterCurrentBus->getNodePingPongEpoch(node, &ping_sent, &pong_received, &config_epoch);
    ci = sdscatfmt(ci, " %I %I %U %s", ping_sent, pong_received, config_epoch,
                   (node->link || node->flags & CLUSTER_NODE_MYSELF) ? "connected" : "disconnected");

    /* Slots served by this instance. If we already have slots info,
     * append it directly; otherwise, generate slots only if it has. */
    if (node->slot_info_pairs) {
        ci = representSlotInfo(ci, node->slot_info_pairs, node->slot_info_pairs_count);
    } else if (node->numslots > 0) {
        start = -1;
        for (j = 0; j < CLUSTER_SLOTS; j++) {
            int bit;

            if ((bit = clusterNodeCoversSlot(node, j)) != 0) {
                if (start == -1) start = j;
            }
            if (start != -1 && (!bit || j == CLUSTER_SLOTS - 1)) {
                if (bit && j == CLUSTER_SLOTS - 1) j++;

                if (start == j - 1) {
                    ci = sdscatfmt(ci, " %i", start);
                } else {
                    ci = sdscatfmt(ci, " %i-%i", start, j - 1);
                }
                start = -1;
            }
        }
    }

    /* Just for MYSELF node we also dump info about slots that
     * we are migrating to other instances or importing from other
     * instances. */
    if (node->flags & CLUSTER_NODE_MYSELF) {
        for (j = 0; j < CLUSTER_SLOTS; j++) {
            clusterNode *mn = getMigratingSlotDest(j);
            clusterNode *in = getImportingSlotSource(j);
            if (mn) {
                ci = sdscatfmt(ci, " [%i->-", j);
                ci = sdscatlen(ci, mn->name, CLUSTER_NAMELEN);
                ci = sdscat(ci, "]");
            } else if (in) {
                ci = sdscatfmt(ci, " [%i-<-", j);
                ci = sdscatlen(ci, in->name, CLUSTER_NAMELEN);
                ci = sdscat(ci, "]");
            }
        }
    }
    return ci;
}

/* Generate a csv-alike representation of the nodes we are aware of,
 * including the "myself" node, and return an SDS string containing the
 * representation (it is up to the caller to free it).
 *
 * All the nodes matching at least one of the node flags specified in
 * "filter" are excluded from the output, so using zero as a filter will
 * include all the known nodes in the representation, including nodes in
 * the HANDSHAKE state.
 *
 * Setting tls_primary to 1 to put TLS port in the main <ip>:<port>
 * field and put TCP port in aux field, instead of the opposite way.
 *
 * The representation obtained using this function is used for the output
 * of the CLUSTER NODES function, and as format for the cluster
 * configuration file (nodes.conf) for a given node. */
sds clusterGenNodesDescription(client *c, int filter, int tls_primary) {
    sds ci = sdsempty(), ni;
    dictIterator *di;
    dictEntry *de;

    /* Generate all nodes slots info firstly. */
    clusterGenNodesSlotsInfo(filter);

    di = dictGetSafeIterator(server.cluster->nodes);
    while ((de = dictNext(di)) != NULL) {
        clusterNode *node = dictGetVal(de);

        if (node != myself && (node->flags & filter)) continue;
        ni = clusterGenNodeDescription(c, node, tls_primary);
        ci = sdscatsds(ci, ni);
        sdsfree(ni);
        ci = sdscatlen(ci, "\n", 1);

        /* Release slots info. */
        clusterFreeNodesSlotsInfo(node);
    }
    dictReleaseIterator(di);
    return ci;
}

/* Generate the slot topology for all nodes and store the slot range information
 * in the slot_info_pairs array on the node. This is used to improve the efficiency
 * of clusterGenNodesDescription() because it removes looping of the slot space
 * for generating the slot info for each node individually. */
void clusterGenNodesSlotsInfo(int filter) {
    clusterNode *n = NULL;
    int start = -1;

    for (int i = 0; i <= CLUSTER_SLOTS; i++) {
        /* Find start node and slot id. */
        if (n == NULL) {
            if (i == CLUSTER_SLOTS) break;
            n = server.cluster->slots[i];
            start = i;
            continue;
        }

        /* Generate slots info when occur different node with start
         * or end of slot. */
        if (i == CLUSTER_SLOTS || n != server.cluster->slots[i]) {
            if (!(n->flags & filter)) {
                if (!n->slot_info_pairs) {
                    n->slot_info_pairs = zmalloc(2 * n->numslots * sizeof(uint16_t));
                }
                serverAssert((n->slot_info_pairs_count + 1) < (2 * n->numslots));
                n->slot_info_pairs[n->slot_info_pairs_count++] = start;
                n->slot_info_pairs[n->slot_info_pairs_count++] = i - 1;
            }
            if (i == CLUSTER_SLOTS) break;
            n = server.cluster->slots[i];
            start = i;
        }
    }
}

void clusterFreeNodesSlotsInfo(clusterNode *n) {
    zfree(n->slot_info_pairs);
    n->slot_info_pairs = NULL;
    n->slot_info_pairs_count = 0;
}

/* -----------------------------------------------------------------------------
 * Cluster config file loading and saving
 * -------------------------------------------------------------------------- */

int clusterLoadConfig(char *filename) {
    FILE *fp = fopen(filename, "r");
    struct stat sb;
    char *line;
    int maxline, j;
    dict *tmp_cluster_nodes;

    if (fp == NULL) {
        if (errno == ENOENT) {
            return C_ERR;
        } else {
            serverLog(LL_WARNING, "Loading the cluster node config from %s: %s", filename, strerror(errno));
            exit(1);
        }
    }

    if (valkey_fstat(fileno(fp), &sb) == -1) {
        serverLog(LL_WARNING, "Unable to obtain the cluster node config file stat %s: %s", filename, strerror(errno));
        exit(1);
    }
    /* Check if the file is zero-length: if so return C_ERR to signal
     * we have to write the config. */
    if (sb.st_size == 0) {
        fclose(fp);
        return C_ERR;
    }

    /* Parse the file. Note that single lines of the cluster config file can
     * be really long as they include all the hash slots of the node.
     * This means in the worst possible case, half of the slots will be
     * present in a single line, possibly in importing or migrating state, so
     * together with the node ID of the sender/receiver.
     *
     * To simplify we allocate 1024+CLUSTER_SLOTS*128 bytes per line. */
    maxline = 1024 + CLUSTER_SLOTS * 128;
    line = zmalloc(maxline);
    tmp_cluster_nodes = dictCreate(&clusterNodesDictType);
    uint64_t running_crc = 0;
    while (fgets(line, maxline, fp) != NULL) {
        int argc;
        sds *argv;

        /* Skip blank lines, they can be created either by users manually
         * editing nodes.conf or by the config writing process if stopped
         * before the truncate() call. */
        if (line[0] == '\n' || line[0] == '\0') continue;

        /* Detect short write: last line without trailing \n that is a
         * truncated prefix of "log ". Safe to discard since AE_ACK is
         * only sent after fsync completes. */
        {
            size_t linelen = strlen(line);
            if (linelen > 0 && line[linelen - 1] != '\n' &&
                linelen <= 4 && strncasecmp(line, "log ", linelen) == 0) {
                serverLog(LL_WARNING, "Discarding incomplete last log line (short write).");
                break;
            }
        }

        /* Handle "crc" line: verify integrity of all preceding lines
         * (including any prior "crc" lines).
         * Invariant: CRC is computed identically on write and read —
         * blank lines are excluded, lines include trailing \n. */
        if (strncasecmp(line, "crc ", 4) == 0) {
            uint64_t expected = strtoull(line + 4, NULL, 16);
            if (expected != 0 && expected != running_crc) {
                serverLog(LL_WARNING, "Corrupt cluster config: snapshot CRC mismatch.");
                goto fmterr;
            }
            running_crc = crc64(running_crc, (unsigned char *)line, strlen(line));
            continue;
        }

        /* Accumulate running CRC. */
        running_crc = crc64(running_crc, (unsigned char *)line, strlen(line));

        /* Split the line into arguments for processing. */
        argv = sdssplitargs(line, &argc);
        if (argv == NULL) goto fmterr;

        /* Handle the special "vars" line. Don't pretend it is the last
         * line even if it actually is when generated by the server. */
        if (strcasecmp(argv[0], "vars") == 0) {
            if (!(argc % 2)) goto fmterr;
            for (j = 1; j < argc; j += 2) {
                if (clusterCurrentBus->parseVarsLine &&
                    clusterCurrentBus->parseVarsLine(argv[j], argv[j + 1])) {
                    continue;
                }
                serverLog(LL_NOTICE, "Skipping unknown cluster config variable '%s'", argv[j]);
            }
            sdsfreesplitres(argv, argc);
            continue;
        }

        /* Handle "log" lines (protocol-specific WAL entries). */
        if (strcasecmp(argv[0], "log") == 0) {
            if (clusterCurrentBus->parseLogLine) {
                size_t linelen = strlen(line);
                int complete = (line[linelen - 1] == '\n');
                int ret = clusterCurrentBus->parseLogLine(argv, argc);
                if (ret == C_ERR && !complete) {
                    /* Last line without trailing \n: short write from a
                     * crash. Safe to discard since AE_ACK is only sent
                     * after fsync completes successfully. */
                    serverLog(LL_WARNING, "Discarding incomplete last log line (short write).");
                    sdsfreesplitres(argv, argc);
                    break;
                } else if (ret == C_ERR) {
                    /* Complete line that failed validation: corruption. */
                    sdsfreesplitres(argv, argc);
                    goto fmterr;
                }
            }
            sdsfreesplitres(argv, argc);
            continue;
        }

        if (clusterLoadNodeLine(argv, argc, tmp_cluster_nodes) == C_ERR) {
            sdsfreesplitres(argv, argc);
            goto fmterr;
        }
        sdsfreesplitres(argv, argc);
    }
    /* Config sanity check */
    if (server.cluster->myself == NULL) goto fmterr;

    zfree(line);
    fclose(fp);
    serverAssert(tmp_cluster_nodes != NULL);
    dictRelease(tmp_cluster_nodes);

    serverLog(LL_NOTICE, "Node configuration loaded, I'm %.40s", server.cluster->myself->name);

    /* Post-load fixups (e.g. ensuring currentEpoch >= max configEpoch). */
    if (clusterCurrentBus->postLoad) clusterCurrentBus->postLoad();
    return C_OK;

fmterr:
    serverPanic("Unrecoverable error: corrupted cluster config file \"%s\".", line);
}

/* Map a flag name in a node line to its flag bits. Returns C_ERR for an
 * unknown name. */
static int clusterParseNodeFlag(const char *name, int *flag) {
    if (!strcasecmp(name, "myself")) {
        *flag = CLUSTER_NODE_MYSELF;
    } else if (!strcasecmp(name, "master") || !strcasecmp(name, "primary")) {
        *flag = CLUSTER_NODE_PRIMARY;
    } else if (!strcasecmp(name, "slave") || !strcasecmp(name, "replica")) {
        *flag = CLUSTER_NODE_REPLICA;
    } else if (!strcasecmp(name, "fail?")) {
        *flag = CLUSTER_NODE_PFAIL;
    } else if (!strcasecmp(name, "fail")) {
        *flag = CLUSTER_NODE_FAIL;
    } else if (!strcasecmp(name, "handshake")) {
        *flag = CLUSTER_NODE_HANDSHAKE;
    } else if (!strcasecmp(name, "noaddr")) {
        *flag = CLUSTER_NODE_NOADDR | CLUSTER_NODE_FAIL;
    } else if (!strcasecmp(name, "nofailover")) {
        *flag = CLUSTER_NODE_NOFAILOVER;
    } else if (!strcasecmp(name, "learner")) {
        *flag = CLUSTER_NODE_LEARNER;
    } else if (!strcasecmp(name, "noflags")) {
        *flag = 0;
    } else {
        return C_ERR;
    }
    return C_OK;
}

/* Parse a slot field of a node line: a slot, a range "start-stop", or a
 * migration "[slot->-<node-id>]" / "[slot-<-<node-id>]". For a migration,
 * *direction is '>' or '<' and *node_id points into field; otherwise
 * *direction is 0. Doesn't modify field. Returns C_OK/C_ERR. */
static int clusterParseSlotField(const char *field, int *start, int *stop, char *direction, const char **node_id) {
    const char *p;
    if (field[0] == '[') {
        p = strchr(field, '-');
        if (p == NULL || (p[1] != '>' && p[1] != '<') || p[2] != '-') return C_ERR;
        *start = *stop = atoi(field + 1);
        *direction = p[1];
        *node_id = p + 3;
        const char *end = strchr(*node_id, ']');
        if (end == NULL || verifyClusterNodeId(*node_id, end - *node_id) == C_ERR) return C_ERR;
    } else {
        *direction = 0;
        *start = atoi(field);
        *stop = (p = strchr(field, '-')) != NULL ? atoi(p + 1) : *start;
    }
    if (*start < 0 || *start >= CLUSTER_SLOTS || *stop < 0 || *stop >= CLUSTER_SLOTS) return C_ERR;
    return C_OK;
}

/* Check a node line without changing any state, so a set of lines can be
 * validated before any of them is loaded. Returns C_OK/C_ERR. */
int clusterValidateNodeLine(sds *argv, int argc) {
    if (argc < 8) return C_ERR;
    if (verifyClusterNodeId(argv[0], sdslen(argv[0])) == C_ERR) return C_ERR;
    if (clusterValidateNodeAddressString(argv[1]) == C_ERR) return C_ERR;
    if (argv[3][0] != '-' && verifyClusterNodeId(argv[3], sdslen(argv[3])) == C_ERR) return C_ERR;
    int count;
    sds *flags = sdssplitlen(argv[2], sdslen(argv[2]), ",", 1, &count);
    if (flags == NULL) return C_ERR;
    for (int i = 0; i < count; i++) {
        int flag;
        if (clusterParseNodeFlag(flags[i], &flag) == C_ERR) {
            sdsfreesplitres(flags, count);
            return C_ERR;
        }
    }
    sdsfreesplitres(flags, count);
    for (int j = 8; j < argc; j++) {
        int start, stop;
        char direction;
        const char *node_id;
        if (clusterParseSlotField(argv[j], &start, &stop, &direction, &node_id) == C_ERR) return C_ERR;
    }
    return C_OK;
}

/* Parse a single node description line (same format as CLUSTER NODES output).
 * Creates or updates the node in the cluster state. argv/argc are the
 * space-split fields of the line. If nodes_seen is non-NULL, checks for
 * duplicate node IDs and records each parsed ID. Returns C_OK/C_ERR. */
int clusterLoadNodeLine(sds *argv, int argc, dict *nodes_seen) {
    clusterNode *n, *primary;
    char *p, *s;
    int j;
    {
        /* Regular config lines have at least eight fields */
        if (argc < 8) {
            goto fmterr;
        }

        /* Create this node if it does not exist */
        if (verifyClusterNodeId(argv[0], sdslen(argv[0])) == C_ERR) {
            goto fmterr;
        }
        n = clusterLookupNode(argv[0], sdslen(argv[0]));
        if (!n) {
            n = createClusterNode(argv[0], 0);
            clusterAddNode(n);
        }
        if (nodes_seen) {
            /* Check if the node (nodeid) has already been loaded. The nodeid is used to
             * identify every node across the entire cluster, we do not expect to find
             * duplicate nodeids in nodes.conf. */
            dictEntry *de = dictFind(nodes_seen, argv[0]);
            if (de != NULL) {
                serverLog(LL_WARNING, "Duplicate nodeid detected: %s", argv[0]);
                goto fmterr;
            }
            dictAdd(nodes_seen, sdsnewlen(argv[0], sdslen(argv[0])), NULL);
        }
        /* Format for the node address and auxiliary argument information:
         * ip:port[@cport][,hostname][,aux=val]*] */
        if (clusterNodeParseAddressString(n, argv[1]) == C_ERR) {
            goto fmterr;
        }

        /* Parse flags */
        p = s = argv[2];
        while (p) {
            int flag;
            p = strchr(s, ',');
            if (p) *p = '\0';
            if (clusterParseNodeFlag(s, &flag) == C_ERR) {
                serverLog(LL_WARNING, "Unknown node flag \"%s\"", s);
                goto fmterr;
            }
            if (flag & CLUSTER_NODE_MYSELF) {
                serverAssert(server.cluster->myself == NULL);
                server.cluster->myself = n;
            }
            n->flags |= flag;
            if ((flag & CLUSTER_NODE_FAIL) && clusterCurrentBus->setNodeFailed) clusterCurrentBus->setNodeFailed(n);
            if (p) s = p + 1;
        }

        /* Get primary if any. Set the primary and populate primary's
         * replica list. */
        if (argv[3][0] != '-') {
            if (verifyClusterNodeId(argv[3], sdslen(argv[3])) == C_ERR) {
                goto fmterr;
            }
            primary = clusterLookupNode(argv[3], sdslen(argv[3]));
            if (!primary) {
                primary = createClusterNode(argv[3], 0);
                clusterAddNode(primary);
            }
            /* shard_id can be absent if we are loading a nodes.conf generated
             * by an older version; we should follow the primary's
             * shard_id in this case */
            if (auxFieldHandlers[af_shard_id].isPresent(n) == 0) {
                memcpy(n->shard_id, primary->shard_id, CLUSTER_NAMELEN);
                clusterAddNodeToShard(primary->shard_id, n);
            } else if (clusterGetNodesInMyShard(primary) != NULL &&
                       memcmp(primary->shard_id, n->shard_id, CLUSTER_NAMELEN) != 0) {
                /* If the primary has been added to a shard and this replica has
                 * a different shard id stored in nodes.conf, update it to match
                 * the primary instead of aborting the startup. */
                serverLog(LL_NOTICE,
                          "Node %.40s has a different shard id (%.40s) than its primary %.40s (%.40s). "
                          "Updating replica's shard id to match primary's shard id.",
                          n->name, n->shard_id, primary->name, primary->shard_id);
                clusterRemoveNodeFromShard(n);
                memcpy(n->shard_id, primary->shard_id, CLUSTER_NAMELEN);
                clusterAddNodeToShard(primary->shard_id, n);
            }
            n->replicaof = primary;
            clusterNodeAddReplica(primary, n);
        } else if (auxFieldHandlers[af_shard_id].isPresent(n) == 0) {
            /* n is a primary but it does not have a persisted shard_id.
             * This happens if we are loading a nodes.conf generated by
             * an older version of the server. We should manually update the
             * shard membership in this case */
            clusterAddNodeToShard(n->shard_id, n);
        }

        /* Set ping sent / pong received timestamps and configEpoch via
         * the protocol implementation. */
        {
            uint64_t config_epoch = (nodeIsReplica(n) && n->replicaof) ? 0 : strtoull(argv[6], NULL, 10);
            if (clusterCurrentBus->setNodePingPongEpoch)
                clusterCurrentBus->setNodePingPongEpoch(n, atoi(argv[4]), atoi(argv[5]), config_epoch);
        }

        /* Populate hash slots served by this instance. */
        for (j = 8; j < argc; j++) {
            int start, stop;
            char direction;
            const char *node_id;
            if (clusterParseSlotField(argv[j], &start, &stop, &direction, &node_id) == C_ERR) goto fmterr;
            if (direction) {
                /* Here we handle migrating / importing slots */
                clusterNode *cn = clusterLookupNode(node_id, CLUSTER_NAMELEN);
                if (!cn) {
                    cn = createClusterNode((char *)node_id, 0);
                    clusterAddNode(cn);
                }
                if (direction == '>') {
                    setMigratingSlotDest(start, cn);
                } else {
                    setImportingSlotSource(start, cn);
                }
                continue;
            }
            /* The return value of clusterAddSlot is ignored here, which is fine
             * because a well-formed nodes.conf has no slot conflicts; any stray
             * ownership from a bad config is eventually corrected by gossip. */
            while (start <= stop) clusterAddSlot(n, start++);
        }
    }
    return C_OK;
fmterr:
    return C_ERR;
}

/* Cluster node configuration is exactly the same as CLUSTER NODES output.
 *
 * This function writes the node config and returns C_OK, on error C_ERR
 * is returned.
 *
 * Note: we need to write the file in an atomic way from the point of view
 * of the POSIX filesystem semantics, so that if the server is stopped
 * or crashes during the write, we'll end with either the old file or the
 * new one. We get that by writing the whole payload to a temp file and
 * publishing it with rename(), so every save installs a new inode under the
 * configured name. Nothing here may hold a descriptor on either file across
 * the rename: the lock guarding the config lives on a separate file for that
 * reason, see clusterLockConfig().
 *
 * This function will be called by either the main thread or a bio thread.
 * When called from a bio thread, latency is not recorded because it is not
 * thread-safe.
 *
 * This function take ownership of the 'content' SDS string and will free it. */
static int clusterSaveConfigImpl(sds content, bool from_bio, bool do_fsync) {
    sds tmpfilename;
    size_t content_size, offset = 0;
    ssize_t written_bytes;
    int fd = -1;
    int close_errno = 0;
    int retval = C_ERR;
    mstime_t latency;
    content_size = sdslen(content);

    /* Create a temp file with the new content. */
    tmpfilename = sdscatfmt(sdsempty(), "%s.tmp-%i-%I", server.cluster_configfile, (int)getpid(), mstime());
    latencyStartMonitor(latency);
    if ((fd = open(tmpfilename, O_WRONLY | O_CREAT, 0644)) == -1) {
        serverLog(LL_WARNING, "Could not open temp cluster config file: %s", strerror(errno));
        goto cleanup;
    }
    latencyEndMonitor(latency);
    if (!from_bio) latencyAddSampleIfNeeded("cluster-config-open", latency);
    if (!from_bio) latencyTraceIfNeeded(cluster, cluster_config_open, latency);
    latencyStartMonitor(latency);
    while (offset < content_size) {
        written_bytes = write(fd, content + offset, content_size - offset);
        if (written_bytes <= 0) {
            if (errno == EINTR) continue;
            serverLog(LL_WARNING, "Failed after writing (%zd) bytes to tmp cluster config file: %s", offset,
                      strerror(errno));
            goto cleanup;
        }
        offset += written_bytes;
    }
    latencyEndMonitor(latency);
    if (!from_bio) latencyAddSampleIfNeeded("cluster-config-write", latency);
    if (!from_bio) latencyTraceIfNeeded(cluster, cluster_config_write, latency);
    if (do_fsync) {
        latencyStartMonitor(latency);
        if (valkey_fsync(fd) == -1) {
            serverLog(LL_WARNING, "Could not sync tmp cluster config file: %s", strerror(errno));
            goto cleanup;
        }
        latencyEndMonitor(latency);
        if (!from_bio) latencyAddSampleIfNeeded("cluster-config-fsync", latency);
        if (!from_bio) latencyTraceIfNeeded(cluster, cluster_config_fsync, latency);
    }

    /* Close the temp file before publishing it with rename(). A write error the
     * kernel deferred is reported by close() and by nothing before it, so a
     * truncated temp file would otherwise be renamed over a good nodes.conf,
     * and clusterLoadConfig() panics on a corrupt file at the next start.
     * ACLSaveToFile() closes before renaming for the same reason. */
    latencyStartMonitor(latency);
    close_errno = close(fd) == -1 ? errno : 0;
    fd = -1;
    latencyEndMonitor(latency);
    if (!from_bio) latencyAddSampleIfNeeded("cluster-config-close", latency);
    if (!from_bio) latencyTraceIfNeeded(cluster, cluster_config_close, latency);
    if (close_errno) {
        serverLog(LL_WARNING, "Could not close tmp cluster config file %s: %s", tmpfilename, strerror(close_errno));
        goto cleanup;
    }

    latencyStartMonitor(latency);
    if (rename(tmpfilename, server.cluster_configfile) == -1) {
        serverLog(LL_WARNING, "Could not rename tmp cluster config file: %s", strerror(errno));
        goto cleanup;
    }
    latencyEndMonitor(latency);
    if (!from_bio) latencyAddSampleIfNeeded("cluster-config-rename", latency);
    if (!from_bio) latencyTraceIfNeeded(cluster, cluster_config_rename, latency);
    if (do_fsync) {
        latencyStartMonitor(latency);
        if (fsyncFileDir(server.cluster_configfile) == -1) {
            serverLog(LL_WARNING, "Could not sync cluster config file dir: %s", strerror(errno));
            goto cleanup;
        }
        latencyEndMonitor(latency);
        if (!from_bio) latencyAddSampleIfNeeded("cluster-config-dir-fsync", latency);
        if (!from_bio) latencyTraceIfNeeded(cluster, cluster_config_dir_fsync, latency);
    }
    retval = C_OK; /* If we reached this point, everything is fine. */

cleanup:
    if (fd != -1) {
        latencyStartMonitor(latency);
        close(fd);
        latencyEndMonitor(latency);
        if (!from_bio) latencyAddSampleIfNeeded("cluster-config-close", latency);
        if (!from_bio) latencyTraceIfNeeded(cluster, cluster_config_close, latency);
    }
    if (retval == C_ERR) {
        latencyStartMonitor(latency);
        unlink(tmpfilename);
        latencyEndMonitor(latency);
        if (!from_bio) latencyAddSampleIfNeeded("cluster-config-unlink", latency);
        if (!from_bio) latencyTraceIfNeeded(cluster, cluster_config_unlink, latency);
    }
    sdsfree(tmpfilename);
    sdsfree(content);
    return retval;
}

/* Get the nodes description and concatenate protocol-specific vars.
 * Filter HANDSHAKE (unidentified) and JOINING (raft: not yet committed)
 * nodes — both represent incomplete join attempts that should not
 * persist across restarts. */
static sds clusterGenNodesConfContent(void) {
    sds content = clusterGenNodesDescription(NULL, CLUSTER_NODE_HANDSHAKE | CLUSTER_NODE_JOINING, 0);
    if (clusterCurrentBus->appendVarsLine) content = clusterCurrentBus->appendVarsLine(content);
    /* CRC over snapshot (node lines + vars), before log lines. */
    if (clusterCurrentBus->appendLogLines) {
        uint64_t crc = crc64(0, (unsigned char *)content, sdslen(content));
        content = sdscatprintf(content, "crc %016llx\n", (unsigned long long)crc);
    }
    if (clusterCurrentBus->appendLogLines) content = clusterCurrentBus->appendLogLines(content);
    return content;
}

/* Save cluster config file.
 *
 * This function writes the node config and returns C_OK, on error C_ERR
 * is returned. It is possible to use bio, which can move I/O latency into
 * the bio thread. If bio is used, it always returns C_OK. */
int clusterSaveConfig(bool use_bio, bool do_fsync) {
    /* The subsequent function will take ownership of the string and be responsible for freeing it. */
    sds content = clusterGenNodesConfContent();
    if (use_bio) {
        /* We can actually always fsync the file in bio, but anyway lets follow the old code. */
        bioCreateClusterConfigSaveJob(content, do_fsync);
        return C_OK;
    } else {
        int res = clusterSaveConfigImpl(content, false, do_fsync);
        if (res == C_OK) {
            atomic_store_explicit(&server.cluster_config_save_status, C_OK, memory_order_relaxed);
            atomic_store_explicit(&server.cluster_config_last_save_time, time(NULL), memory_order_relaxed);
        } else {
            atomic_store_explicit(&server.cluster_config_save_status, C_ERR, memory_order_relaxed);
        }
        return res;
    }
}

/* Save the cluster file, it is called from the bio thread. */
int clusterSaveConfigFromBio(sds content, bool do_fsync) {
    return clusterSaveConfigImpl(content, true, do_fsync);
}

/* Save the cluster configuration file. If the save fails, exit the process. */
void clusterSaveConfigOrDie(bool do_fsync) {
    if (clusterSaveConfig(false, do_fsync) == C_ERR) {
        serverLog(LL_WARNING, "Fatal: can't update cluster config file.");
        exit(1);
    }
}

/* Save the cluster configuration file in bio thread. */
void clusterSaveConfigBackground(bool do_fsync) {
    int res = clusterSaveConfig(true, do_fsync);
    serverAssert(res == C_OK);
}

/* Lock the cluster config using flock(), and retain the file descriptor used to
 * acquire the lock so that the file will be locked as long as the process is up.
 *
 * The lock is taken on a sibling file, nodes.conf.lock, rather than on nodes.conf
 * itself. flock() applies to the inode and not to the name, and
 * clusterSaveConfig() publishes every new version with rename(), so a lock held
 * on nodes.conf stops protecting it the moment the first save installs a
 * different inode under the name. The lock file is only ever created, never
 * replaced, so its inode is stable for as long as the directory lives.
 *
 * Keeping the lock off nodes.conf also leaves no descriptor open on the rename
 * destination, which filesystems with Windows semantics, such as SMB, refuse to
 * replace.
 *
 * On success C_OK is returned; otherwise, an error is logged and
 * the function returns C_ERR to signal a lock was not acquired. */
int clusterLockConfig(char *filename) {
/* flock() does not exist on Solaris
 * and a fcntl-based solution won't help, as we constantly re-open that file,
 * which will release _all_ locks anyway
 */
#if !defined(__sun)
    /* To lock it, we need to open the file in a way it is created if
     * it does not exist; otherwise, there is a race condition with other
     * processes. */
    sds lockfile = sdscatfmt(sdsempty(), "%s.lock", filename);
    int fd = open(lockfile, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
    if (fd == -1) {
        serverLog(LL_WARNING, "Can't open %s in order to acquire a lock: %s", lockfile, strerror(errno));
        sdsfree(lockfile);
        return C_ERR;
    }

    if (flock(fd, LOCK_EX | LOCK_NB) == -1) {
        if (errno == EWOULDBLOCK) {
            serverLog(LL_WARNING,
                      "Sorry, the cluster configuration file %s is already used "
                      "by a different Cluster node. Please make sure that "
                      "different nodes use different cluster configuration "
                      "files.",
                      filename);
        } else {
            serverLog(LL_WARNING, "Impossible to lock %s: %s", lockfile, strerror(errno));
        }
        close(fd);
        sdsfree(lockfile);
        return C_ERR;
    }
    sdsfree(lockfile);

    /* Lock acquired: leak the 'fd' by not closing it until shutdown time, so that
     * we'll retain the lock to the file as long as the process exists.
     *
     * After fork, the child process will get the fd opened by the parent process,
     * we need save `fd` to `cluster_config_file_lock_fd`, so that in serverFork(),
     * it will be closed in the child process.
     * If it is not closed, when the main process is killed -9, but the child process
     * (valkey-aof-rewrite) is still alive, the fd(lock) will still be held by the
     * child process, and the main process will fail to get lock, means fail to start. */
    server.cluster_config_file_lock_fd = fd;
#else
    UNUSED(filename);
#endif /* __sun */

    return C_OK;
}
