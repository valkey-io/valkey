/* tracking.c - Client side caching: keys tracking and invalidation
 *
 * Copyright (c) 2019, Redis Ltd.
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

/* The tracking table is constituted by a radix tree of keys, each pointing
 * to a radix tree of client IDs, used to track the clients that may have
 * certain keys in their local, client side, cache.
 *
 * When a client enables tracking with "CLIENT TRACKING on", each key served to
 * the client is remembered in the table mapping the keys to the client IDs.
 * Later, when a key is modified, all the clients that may have local copy
 * of such key will receive an invalidation message.
 *
 * Clients will normally take frequently requested objects in memory, removing
 * them when invalidation messages are received. */
rax *TrackingTable = NULL;
rax *PrefixTable = NULL;
rax *PrefixesToBroadcast = NULL;      /* Prefixes with keys modified in the current
                                         event loop cycle. */
uint64_t TrackingTableTotalItems = 0; /* Total number of IDs stored across
                                         the whole tracking table. This gives
                                         a hint about the total memory we
                                         are using server side for CSC. */
robj *TrackingChannelName;

/* This is the structure that we have as value of the PrefixTable, and
 * represents the list of keys modified, and the list of clients that need
 * to be notified, for a given prefix. */
typedef struct bcastState {
    rax *keys;    /* Keys modified in the current event loop cycle. */
    rax *clients; /* Clients subscribed to the notification events for this
                     prefix. */
} bcastState;

/* Remove the tracking state from the client 'c'. Note that there is not much
 * to do for us here, if not to decrement the counter of the clients in
 * tracking mode, because we just store the ID of the client in the tracking
 * table, so we'll remove the ID reference in a lazy way. Otherwise, when a
 * client with many entries in the table is removed, it would cost a lot of
 * time to do the cleanup. */
void disableTracking(client *c) {
    /* If this client is in broadcasting mode, we need to unsubscribe it
     * from all the prefixes it is registered to. */
    if (c->flag.tracking_bcast) {
        raxIterator ri;
        raxStart(&ri, c->pubsub_data->client_tracking_prefixes);
        raxSeek(&ri, "^", NULL, 0);
        while (raxNext(&ri)) {
            void *result;
            int found = raxFind(PrefixTable, ri.key, ri.key_len, &result);
            serverAssert(found);
            bcastState *bs = result;
            raxRemove(bs->clients, (unsigned char *)&c, sizeof(c), NULL);
            /* Was it the last client? Remove the prefix from the
             * table. */
            if (raxSize(bs->clients) == 0) {
                raxFree(bs->clients);
                raxFree(bs->keys);
                zfree(bs);
                raxRemove(PrefixTable, ri.key, ri.key_len, NULL);
            }
        }
        raxStop(&ri);
        raxFree(c->pubsub_data->client_tracking_prefixes);
        c->pubsub_data->client_tracking_prefixes = NULL;
    }

    /* Clear flags and adjust the count. */
    if (c->flag.tracking) {
        server.tracking_clients--;
        c->flag.tracking = 0;
        c->flag.tracking_broken_redir = 0;
        c->flag.tracking_bcast = 0;
        c->flag.tracking_optin = 0;
        c->flag.tracking_optout = 0;
        c->flag.tracking_caching = 0;
        c->flag.tracking_noloop = 0;
    }
}

static int stringCheckPrefix(unsigned char *s1, size_t s1_len, unsigned char *s2, size_t s2_len) {
    size_t min_length = s1_len < s2_len ? s1_len : s2_len;
    return memcmp(s1, s2, min_length) == 0;
}

/* Check if any of the provided prefixes collide with one another or
 * with an existing prefix for the client. A collision is defined as two
 * prefixes that will emit an invalidation for the same key. If no prefix
 * collision is found, 1 is return; otherwise, 0 is returned and the client
 * has an error emitted describing the error. */
int checkPrefixCollisionsOrReply(client *c, robj **prefixes, size_t numprefix) {
    for (size_t i = 0; i < numprefix; i++) {
        /* Check input list has no overlap with existing prefixes. */
        if (c->pubsub_data->client_tracking_prefixes) {
            raxIterator ri;
            raxStart(&ri, c->pubsub_data->client_tracking_prefixes);
            raxSeek(&ri, "^", NULL, 0);
            while (raxNext(&ri)) {
                if (stringCheckPrefix(ri.key, ri.key_len, objectGetVal(prefixes[i]), sdslen(objectGetVal(prefixes[i])))) {
                    sds collision = sdsnewlen(ri.key, ri.key_len);
                    addReplyErrorFormat(c,
                                        "Prefix '%s' overlaps with an existing prefix '%s'. "
                                        "Prefixes for a single client must not overlap.",
                                        (unsigned char *)objectGetVal(prefixes[i]), (unsigned char *)collision);
                    sdsfree(collision);
                    raxStop(&ri);
                    return 0;
                }
            }
            raxStop(&ri);
        }
        /* Check input has no overlap with itself. */
        for (size_t j = i + 1; j < numprefix; j++) {
            if (stringCheckPrefix(objectGetVal(prefixes[i]), sdslen(objectGetVal(prefixes[i])), objectGetVal(prefixes[j]),
                                  sdslen(objectGetVal(prefixes[j])))) {
                addReplyErrorFormat(c,
                                    "Prefix '%s' overlaps with another provided prefix '%s'. "
                                    "Prefixes for a single client must not overlap.",
                                    (unsigned char *)objectGetVal(prefixes[i]), (unsigned char *)objectGetVal(prefixes[j]));
                return 0;
            }
        }
    }
    return 1;
}

/* Set the client 'c' to track the prefix 'prefix'. If the client 'c' is
 * already registered for the specified prefix, no operation is performed. */
void enableBcastTrackingForPrefix(client *c, char *prefix, size_t plen) {
    void *result;
    bcastState *bs;
    /* If this is the first client subscribing to such prefix, create
     * the prefix in the table. */
    if (!raxFind(PrefixTable, (unsigned char *)prefix, plen, &result)) {
        bs = zmalloc(sizeof(*bs));
        bs->keys = raxNew();
        bs->clients = raxNew();
        raxInsert(PrefixTable, (unsigned char *)prefix, plen, bs, NULL);
    } else {
        bs = result;
    }
    if (raxTryInsert(bs->clients, (unsigned char *)&c, sizeof(c), NULL, NULL)) {
        if (c->pubsub_data->client_tracking_prefixes == NULL) c->pubsub_data->client_tracking_prefixes = raxNew();
        raxInsert(c->pubsub_data->client_tracking_prefixes, (unsigned char *)prefix, plen, NULL, NULL);
    }
}

/* Enable the tracking state for the client 'c', and as a side effect allocates
 * the tracking table if needed. If the 'redirect_to' argument is non zero, the
 * invalidation messages for this client will be sent to the client ID
 * specified by the 'redirect_to' argument. Note that if such client will
 * eventually get freed, we'll send a message to the original client to
 * inform it of the condition. Multiple clients can redirect the invalidation
 * messages to the same client ID. */
void enableTracking(client *c, uint64_t redirect_to, struct ClientFlags options, robj **prefix, size_t numprefix) {
    if (!c->flag.tracking) server.tracking_clients++;
    c->flag.tracking = 1;
    c->flag.tracking_broken_redir = 0;
    c->flag.tracking_bcast = 0;
    c->flag.tracking_optin = 0;
    c->flag.tracking_optout = 0;
    c->flag.tracking_noloop = 0;
    initClientPubSubData(c);
    c->pubsub_data->client_tracking_redirection = redirect_to;

    /* This may be the first client we ever enable. Create the tracking
     * table if it does not exist. */
    if (TrackingTable == NULL) {
        TrackingTable = raxNew();
        PrefixTable = raxNew();
        PrefixesToBroadcast = raxNew();
        TrackingChannelName = createStringObject("__redis__:invalidate", 20);
    }

    /* For broadcasting, set the list of prefixes in the client. */
    if (options.tracking_bcast) {
        c->flag.tracking_bcast = 1;
        if (numprefix == 0) enableBcastTrackingForPrefix(c, "", 0);
        for (size_t j = 0; j < numprefix; j++) {
            sds sdsprefix = objectGetVal(prefix[j]);
            enableBcastTrackingForPrefix(c, sdsprefix, sdslen(sdsprefix));
        }
    }

    /* Set the remaining flags that don't need any special handling. */
    c->flag.tracking_optin = options.tracking_optin;
    c->flag.tracking_optout = options.tracking_optout;
    c->flag.tracking_noloop = options.tracking_noloop;
}

/* This function is called after the execution of a readonly command in the
 * case the client 'c' has keys tracking enabled and the tracking is not
 * in BCAST mode. It will populate the tracking invalidation table according
 * to the keys the user fetched, so that the server will know what are the clients
 * that should receive an invalidation message with certain groups of keys
 * are modified. */
void trackingRememberKeys(client *tracking, client *executing) {
    /* Return if we are in optin/out mode and the right CACHING command
     * was/wasn't given in order to modify the default behavior. */
    uint64_t optin = tracking->flag.tracking_optin;
    uint64_t optout = tracking->flag.tracking_optout;
    uint64_t caching_given = tracking->flag.tracking_caching;
    if ((optin && !caching_given) || (optout && caching_given)) return;

    /* Shard channels are treated as special keys for client
     * library to rely on `COMMAND` command to discover the node
     * to connect to. These channels doesn't need to be tracked. */
    if (executing->cmd->flags & CMD_PUBSUB) return;

    getKeysResult result;
    initGetKeysResult(&result);
    int numkeys = getKeysFromCommandWithSpecs(executing->cmd, executing->argv, executing->argc, GET_KEYSPEC_DEFAULT, &result);
    if (!numkeys) {
        getKeysFreeResult(&result);
        return;
    }

    keyReference *keys = result.keys;

    for (int j = 0; j < numkeys; j++) {
        int idx = keys[j].pos;
        sds sdskey = objectGetVal(executing->argv[idx]);
        void *result;
        rax *ids;
        if (!raxFind(TrackingTable, (unsigned char *)sdskey, sdslen(sdskey), &result)) {
            ids = raxNew();
            int inserted = raxTryInsert(TrackingTable, (unsigned char *)sdskey, sdslen(sdskey), ids, NULL);
            serverAssert(inserted == 1);
        } else {
            ids = result;
        }
        if (raxTryInsert(ids, (unsigned char *)&tracking->id, sizeof(tracking->id), NULL, NULL))
            TrackingTableTotalItems++;
    }
    getKeysFreeResult(&result);
}

/* Under reply blocking, the replication offset of the write the messages
 * sent now are about (LLONG_MAX: the current execution unit, not stamped
 * yet), else -1. The message is held at it in the receiving client's output
 * like a reply, see replyBlockingHoldPush(). */
static long long tracking_push_hold_offset = -1;

/* Given a key name, this function sends an invalidation message in the
 * proper channel (depending on RESP version: PubSub or Push message) and
 * to the proper client (in case of redirection), in the context of the
 * client 'c' with tracking enabled.
 *
 * In case the 'proto' argument is non zero, the function will assume that
 * 'keyname' points to a buffer of 'keylen' bytes already expressed in the
 * form of RESP protocol. This is used for:
 * - In BCAST mode, to send an array of invalidated keys to all
 *   applicable clients
 * - Following a flush command, to send a single RESP NULL to indicate
 *   that all keys are now invalid. */
void sendTrackingMessage(client *c, char *keyname, size_t keylen, int proto) {
    struct ClientFlags old_flags = c->flag;
    c->flag.pushing = 1;

    int using_redirection = 0;
    if (c->pubsub_data->client_tracking_redirection) {
        client *redir = lookupClientByID(c->pubsub_data->client_tracking_redirection);
        if (!redir || redir->flag.close_after_reply || redir->flag.close_asap) {
            c->flag.tracking_broken_redir = 1;
            /* We need to signal to the original connection that we
             * are unable to send invalidation messages to the redirected
             * connection, because the client no longer exist. */
            if (c->resp > 2) {
                addReplyPushLen(c, 2);
                addReplyBulkCBuffer(c, "tracking-redir-broken", 21);
                addReplyLongLong(c, c->pubsub_data->client_tracking_redirection);
            }
            if (!old_flags.pushing) c->flag.pushing = 0;
            return;
        }
        if (!old_flags.pushing) c->flag.pushing = 0;
        c = redir;
        using_redirection = 1;
        old_flags = c->flag;
        c->flag.pushing = 1;
    }

    /* Only send such info for clients in RESP version 3 or more. However
     * if redirection is active, and the connection we redirect to is
     * in Pub/Sub mode, we can support the feature with RESP 2 as well,
     * by sending Pub/Sub messages in the __redis__:invalidate channel. */
    preExecutionOffsetPosition hold_pos = {0};
    if (tracking_push_hold_offset != -1) replyBlockingBeforePush(c, &hold_pos);
    if (c->resp > 2) {
        addReplyPushLen(c, 2);
        addReplyBulkCBuffer(c, "invalidate", 10);
    } else if (using_redirection && c->flag.pubsub) {
        /* We use a static object to speedup things, however we assume
         * that addReplyPubsubMessage() will not take a reference. */
        addReplyPubsubMessage(c, TrackingChannelName, NULL, shared.messagebulk);
    } else {
        /* If are here, the client is neither using RESP3, nor is
         * redirecting to another client. We can't send anything to
         * it since RESP2 does not support push messages in the same
         * connection. */
        if (!old_flags.pushing) c->flag.pushing = 0;
        return;
    }

    /* Send the "value" part, which is the array of keys. */
    if (proto) {
        addReplyProto(c, keyname, keylen);
    } else {
        addReplyArrayLen(c, 1);
        addReplyBulkCBuffer(c, keyname, keylen);
    }
    replyBlockingHoldPush(c, &hold_pos, tracking_push_hold_offset);
    updateClientMemUsageAndBucket(c);
    if (!old_flags.pushing) c->flag.pushing = 0;
}

typedef struct rememberKeyContext {
    client *c;
    char *keyname;
    size_t keylen;
} rememberKeyContext;

static int trackingRememberKeyForPrefix(size_t prefix_len, void *data, void *context) {
    rememberKeyContext *ctx = context;
    bcastState *bs = data;
    raxTryInsert(PrefixesToBroadcast, (unsigned char *)ctx->keyname, prefix_len, NULL, NULL);
    /* We insert the client pointer as associated value in the radix
     * tree. This way we know who was the client that did the last
     * change to the key, and can avoid sending the notification in the
     * case the client is in NOLOOP mode. */
    raxInsert(bs->keys, (unsigned char *)ctx->keyname, ctx->keylen, ctx->c, NULL);
    return 1;
}

/* This function is called when a key is modified in the server and in the case
 * we have at least one client with the BCAST mode enabled.
 * Its goal is to set the key in the right broadcast state if the key
 * matches one or more prefixes in the prefix table. Later when we
 * return to the event loop, we'll send invalidation messages to the
 * clients subscribed to each prefix. */
void trackingRememberKeyToBroadcast(client *c, char *keyname, size_t keylen) {
    rememberKeyContext ctx = {c, keyname, keylen};
    raxForEachPrefix(PrefixTable, (unsigned char *)keyname, keylen, trackingRememberKeyForPrefix, &ctx);
}

/* This function is called from signalModifiedKey() or other places in the server
 * when a key changes value. In the context of keys tracking, our task here is
 * to send a notification to every client that may have keys about such caching
 * slot.
 *
 * Note that 'c' may be NULL in case the operation was performed outside the
 * context of a client modifying the database (for instance when we delete a
 * key because of expire).
 *
 * The last argument 'bcast' tells the function if it should also schedule
 * the key for broadcasting to clients in BCAST mode. This is the case when
 * the function is called from the server core once a key is modified, however
 * we also call the function in order to evict keys in the key table in case
 * of memory pressure: in that case the key didn't really change, so we want
 * just to notify the clients that are in the table for this key, that would
 * otherwise miss the fact we are no longer tracking the key for them. */
void trackingInvalidateKey(client *c, robj *keyobj, int bcast) {
    if (TrackingTable == NULL) return;

    unsigned char *key = (unsigned char *)objectGetVal(keyobj);
    size_t keylen = sdslen(objectGetVal(keyobj));

    if (bcast && raxSize(PrefixTable) > 0) trackingRememberKeyToBroadcast(c, (char *)key, keylen);

    void *result;
    if (!raxFind(TrackingTable, key, keylen, &result)) return;
    rax *ids = result;

    raxIterator ri;
    raxStart(&ri, ids);
    raxSeek(&ri, "^", NULL, 0);
    while (raxNext(&ri)) {
        uint64_t id;
        memcpy(&id, ri.key, sizeof(id));
        client *target = lookupClientByID(id);
        /* Note that if the client is in BCAST mode, we don't want to
         * send invalidation messages that were pending in the case
         * previously the client was not in BCAST mode. This can happen if
         * TRACKING is enabled normally, and then the client switches to
         * BCAST mode. */
        if (target == NULL || !(target->flag.tracking) || target->flag.tracking_bcast) {
            continue;
        }

        /* If the client enabled the NOLOOP mode, don't send notifications
         * about keys changed by the client itself. */
        if (target->flag.tracking_noloop && target == server.current_client) {
            continue;
        }

        /* If target is current client and it's executing a command, we need schedule key invalidation.
         * As the invalidation messages may be interleaved with command
         * response and should after command response. */
        if (target == server.current_client && (server.current_client->flag.executing_command)) {
            incrRefCount(keyobj);
            listAddNodeTail(server.tracking_pending_keys, keyobj);
        } else {
            sendTrackingMessage(target, (char *)objectGetVal(keyobj), sdslen(objectGetVal(keyobj)), 0);
        }
    }
    raxStop(&ri);

    /* Free the tracking table: we'll create the radix tree and populate it
     * again if more keys will be modified in this caching slot. */
    TrackingTableTotalItems -= raxSize(ids);
    raxFree(ids);
    raxRemove(TrackingTable, (unsigned char *)key, keylen, NULL);
}

/* Whether any tracking (client-side-caching) key invalidation is pending
 * flush. A tiny accessor over server.tracking_pending_keys rather than
 * having callers reach into the list themselves, so this file stays the
 * sole owner of how pending invalidations are tracked. */
bool trackingHasPendingKeyInvalidations(void) {
    return listLength(server.tracking_pending_keys) > 0;
}

void trackingHandlePendingKeyInvalidations(void) {
    if (!listLength(server.tracking_pending_keys)) return;

    /* Flush pending invalidation messages only when we are not in nested call.
     * So the messages are not interleaved with transaction response. */
    if (server.execution_nesting) return;

    listNode *ln;
    listIter li;

    listRewind(server.tracking_pending_keys, &li);
    while ((ln = listNext(&li)) != NULL) {
        robj *key = listNodeValue(ln);
        /* current_client maybe freed, so we need to send invalidation
         * message only when current_client is still alive */
        if (server.current_client != NULL) {
            if (key != NULL) {
                sendTrackingMessage(server.current_client, (char *)objectGetVal(key), sdslen(objectGetVal(key)), 0);
            } else {
                sendTrackingMessage(server.current_client, objectGetVal(shared.null[server.current_client->resp]),
                                    sdslen(objectGetVal(shared.null[server.current_client->resp])), 1);
            }
        }
        if (key != NULL) decrRefCount(key);
    }
    listEmpty(server.tracking_pending_keys);
}

/* This function is called when one or all of the databases are
 * flushed. Caching keys are not specific for each DB but are global:
 * currently what we do is send a special notification to clients with
 * tracking enabled, sending a RESP NULL, which means, "all the keys",
 * in order to avoid flooding clients with many invalidation messages
 * for all the keys they may hold.
 */
void freeTrackingRadixTreeCallback(void *rt) {
    raxFree(rt);
}

void freeTrackingRadixTree(rax *rt) {
    raxFreeWithCallback(rt, freeTrackingRadixTreeCallback);
}

/* A RESP NULL is sent to indicate that all keys are invalid */
void trackingInvalidateKeysOnFlush(int async) {
    if (server.tracking_clients) {
        listNode *ln;
        listIter li;
        listRewind(server.clients, &li);
        while ((ln = listNext(&li)) != NULL) {
            client *c = listNodeValue(ln);
            if (c->flag.tracking) {
                if (c == server.current_client) {
                    /* We use a special NULL to indicate that we should send null */
                    listAddNodeTail(server.tracking_pending_keys, NULL);
                } else {
                    sendTrackingMessage(c, objectGetVal(shared.null[c->resp]), sdslen(objectGetVal(shared.null[c->resp])), 1);
                }
            }
        }
    }

    /* In case of FLUSHALL, reclaim all the memory used by tracking. */
    if (TrackingTable) {
        if (async) {
            freeTrackingRadixTreeAsync(TrackingTable);
        } else {
            freeTrackingRadixTree(TrackingTable);
        }
        TrackingTable = raxNew();
        TrackingTableTotalItems = 0;
    }
}

/* Reply blocking: the invalidations of a write that is not durable yet are
 * written now, as stock Valkey does, but held in each receiving client's
 * output at the write's offset, exactly like a reply. A client that reads the
 * key after the write gets the invalidation first and the new value after it,
 * and neither is sent before the write is durable. The offset is not known
 * until the execution unit has propagated, so they are held at the
 * placeholder, which the end of the unit stamps. */
void trackingInvalidateKeyHeld(client *c, robj *keyobj) {
    tracking_push_hold_offset = LLONG_MAX;
    trackingInvalidateKey(c, keyobj, 1);
    tracking_push_hold_offset = -1;
}

void trackingInvalidateKeysOnFlushHeld(int async) {
    tracking_push_hold_offset = LLONG_MAX;
    trackingInvalidateKeysOnFlush(async);
    tracking_push_hold_offset = -1;
}

/* Maximum time in microseconds a single call to trackingLimitUsedSlots()
 * spends invalidating keys. */
#define TRACKING_EVICTION_TIME_LIMIT_US 500

/* Tracking forces the server to remember information about which client may have
 * certain keys. In workloads where there are a lot of reads, but keys are
 * hardly modified, the amount of information we have to remember server side
 * could be a lot, with the number of keys being totally not bound.
 *
 * So the server allows the user to configure a maximum number of keys for the
 * invalidation table. This function makes sure that we don't go over the
 * specified fill rate: if we are over, we can just evict information about
 * a random key, and send invalidation messages to clients like if the key was
 * modified. */
void trackingLimitUsedSlots(void) {
    static unsigned int timeout_counter = 0;
    if (TrackingTable == NULL) return;
    if (server.tracking_table_max_keys == 0) return; /* No limits set. */
    size_t max_keys = server.tracking_table_max_keys;
    if (raxSize(TrackingTable) <= max_keys) {
        timeout_counter = 0;
        return; /* Limit not reached. */
    }

    /* We have to invalidate a few keys to reach the limit again. The effort
     * we do here is proportional to the number of times we entered this
     * function and found that we are still over the limit. */
    int effort = 100 * (timeout_counter + 1);
    monotime timer;
    elapsedStart(&timer);

    /* We just remove one key after another by using a random walk. */
    raxIterator ri;
    raxStart(&ri, TrackingTable);
    while (effort > 0) {
        effort--;
        raxSeek(&ri, "^", NULL, 0);
        raxRandomWalk(&ri, 0);
        if (raxEOF(&ri)) break;
        robj *keyobj = createStringObject((char *)ri.key, ri.key_len);
        trackingInvalidateKey(NULL, keyobj, 0);
        decrRefCount(keyobj);
        if (raxSize(TrackingTable) <= max_keys) {
            timeout_counter = 0;
            raxStop(&ri);
            return; /* Return ASAP: we are again under the limit. */
        }
        /* A key can be tracked by any number of clients, so the number of
         * keys does not bound the work. Stop on time as well, the next calls
         * continue the eviction. */
        if (elapsedUs(timer) > TRACKING_EVICTION_TIME_LIMIT_US) break;
    }

    /* If we reach this point, we were not able to go under the configured
     * limit using the maximum effort we had for this run. */
    raxStop(&ri);
    timeout_counter++;
}

/* Time budget for one scheduled sweep step, the guardrails for the adaptive
 * sweep period (see trackingSweepDeadClients below), and how many liveness
 * checks a step performs between reads of the monotonic clock. */
#define TRACKING_SWEEP_TIME_BUDGET_US 100
#define TRACKING_SWEEP_MIN_PERIOD_MS 100
#define TRACKING_SWEEP_MAX_PERIOD_MS 60000
#define TRACKING_SWEEP_CHECKS_PER_CLOCK 16

/* Resume point of an incremental walk over the tracking table (used by both
 * the dead-ID sweep and the defrag stage): an sds copy of the last visited
 * outer key (NULL = start of a new pass) and, when the walk stopped inside
 * that key's inner radix tree, the last visited client ID within it. Copies
 * rather than iterator pointers: removals may invalidate the iterator and
 * the key memory it points to. */
typedef struct {
    sds key;
    uint64_t id;
    bool in_key;
} tracking_cursor;

static void resetCursor(tracking_cursor *cursor) {
    if (cursor->key != NULL) {
        sdsfree(cursor->key);
        cursor->key = NULL;
    }
    cursor->in_key = false;
}

/* One bounded step of a table-wide sweep reclaiming disconnected clients'
 * IDs. The lazy path (trackingInvalidateKey) only reclaims IDs when their
 * key is modified, so dead IDs on never-modified keys would leak forever;
 * cleaning up on disconnect instead would break that path's O(1) guarantee.
 * The resume cursor is a (key, id) pair so a single heavily-tracked key
 * cannot blow the per-step budget.
 *
 * Stops at the 'endtime' monotonic deadline. An 'endtime' of 0 means no
 * deadline: the step is a complete pass over the table from the beginning,
 * regardless of where a previous bounded step stopped. Sets '*removed' (may
 * be NULL) to this step's removal count on every return path, so callers
 * need not pre-initialize it. Returns 1 when the pass reached the end of the
 * table, 0 when it stopped on the deadline.
 *
 * An ID is removed only if lookupClientByID(id) == NULL; IDs are never
 * reused, so a connected client's ID never is. Keys whose inner radix tree
 * becomes empty are removed silently - nobody tracks them, so no
 * invalidation is owed. */
int trackingSweepStep(monotime endtime, uint64_t *removed) {
    static tracking_cursor sweep_cursor;

    if (removed) *removed = 0;

    if (TrackingTable == NULL) {
        resetCursor(&sweep_cursor);
        return 1;
    }
    if (endtime == 0) resetCursor(&sweep_cursor);

    unsigned int checks_since_clock = 0;
    bool out_of_time = false;

    raxIterator ri;
    raxStart(&ri, TrackingTable);
    if (sweep_cursor.key == NULL) {
        raxSeek(&ri, "^", NULL, 0);
    } else if (sweep_cursor.in_key) {
        /* The previous call stopped inside the cursor key's inner radix tree:
         * revisit the same key to finish it. ">=" also handles the key having
         * been removed since (we then continue from the next key). */
        raxSeek(&ri, ">=", (unsigned char *)sweep_cursor.key, sdslen(sweep_cursor.key));
    } else {
        /* Resume strictly after the last fully-processed key. Using ">" is
         * safe even if that key was removed since the previous invocation. */
        raxSeek(&ri, ">", (unsigned char *)sweep_cursor.key, sdslen(sweep_cursor.key));
    }

    while (!out_of_time && raxNext(&ri)) {
        rax *ids = ri.data;

        /* Resume mid-key only if this is the exact key the previous call
         * stopped in; it may have been removed (and the seek landed on its
         * successor), in which case we start from the first ID. */
        bool resume_mid = sweep_cursor.in_key && sweep_cursor.key != NULL && ri.key_len == sdslen(sweep_cursor.key) &&
                          memcmp(ri.key, sweep_cursor.key, ri.key_len) == 0;
        sweep_cursor.in_key = false;

        raxIterator idi;
        raxStart(&idi, ids);
        if (resume_mid) {
            raxSeek(&idi, ">", (unsigned char *)&sweep_cursor.id, sizeof(sweep_cursor.id));
        } else {
            raxSeek(&idi, "^", NULL, 0);
        }
        while (raxNext(&idi)) {
            uint64_t id;
            memcpy(&id, idi.key, sizeof(id));
            /* Only a NULL lookup means the client is gone; a still-connected
             * client is always preserved. */
            if (lookupClientByID(id) == NULL) {
                raxRemove(ids, (unsigned char *)&id, sizeof(id), NULL);
                TrackingTableTotalItems--;
                if (removed) (*removed)++;
                /* The removal invalidated the iterator: re-seek past the
                 * removed ID, as the stream trimming code does. */
                raxSeek(&idi, ">=", (unsigned char *)&id, sizeof(id));
            }
            /* Check the deadline on a throttled cadence: reading the
             * monotonic clock for every ID would cost more than the liveness
             * check itself. */
            if (endtime != 0 && ++checks_since_clock >= TRACKING_SWEEP_CHECKS_PER_CLOCK) {
                checks_since_clock = 0;
                if (getMonotonicUs() >= endtime) {
                    /* Out of time: save the resume point (the only time the
                     * key is copied). ">" on the saved ID is correct whether
                     * or not we just removed it. */
                    out_of_time = true;
                    sdsfree(sweep_cursor.key);
                    sweep_cursor.key = sdsnewlen(ri.key, ri.key_len);
                    sweep_cursor.id = id;
                    sweep_cursor.in_key = true;
                    break;
                }
            }
        }
        raxStop(&idi);

        /* Inner tree drained: reclaim the key right away, then re-seek the
         * outer iterator past it. ri.key is the iterator's own copy of the
         * key, so it stays valid across the removal (as in streamTrim). If
         * we also just ran out of time inside this key, the saved cursor now
         * names a key that no longer exists: resume after it, not inside. */
        if (raxSize(ids) == 0) {
            raxFree(ids);
            raxRemove(TrackingTable, ri.key, ri.key_len, NULL);
            raxSeek(&ri, ">=", ri.key, ri.key_len);
            sweep_cursor.in_key = false;
        }
    }

    /* raxEOF is true only if the iterator was exhausted (we reached the end of
     * the table), as opposed to stopping on the deadline. */
    bool reached_end = raxEOF(&ri) != 0;
    raxStop(&ri);

    /* Full pass complete: restart from the beginning next time. */
    if (reached_end) resetCursor(&sweep_cursor);
    return reached_end;
}

/* Synchronously sweep the whole table. Driven by DEBUG SWEEP-TRACKING-TABLE;
 * unbounded by design, debug only. */
void trackingSweepFull(void) {
    trackingSweepStep(0, NULL);
}

/* Scheduled entry point, called on every serverCron tick. Runs one
 * TRACKING_SWEEP_TIME_BUDGET_US step on an adaptive period: halved when a
 * step reclaims something, doubled when it finds nothing, clamped to
 * [TRACKING_SWEEP_MIN_PERIOD_MS, TRACKING_SWEEP_MAX_PERIOD_MS] and starting
 * at the slow end - a quiet server pays one 100us scan per minute, a burst
 * of disconnects quickly ramps reclamation up.
 *
 * Deliberately not gated on server.tracking_clients: the leak's typical
 * shape is a table full of dead IDs after every tracking client has
 * disconnected. It does bail out while the table itself doesn't exist
 * (tracking never enabled, or torn down), since there is nothing to sweep. */
void trackingSweepDeadClients(void) {
    /* When the next step is due, and the current adaptive period. */
    static monotime next_run = 0;
    static int period_ms = TRACKING_SWEEP_MAX_PERIOD_MS;

    if (TrackingTable == NULL) {
        /* Nothing to sweep; start from the slow end again if a table appears. */
        next_run = 0;
        period_ms = TRACKING_SWEEP_MAX_PERIOD_MS;
        return;
    }

    monotime now = getMonotonicUs();
    if (now < next_run) return;

    uint64_t removed;
    trackingSweepStep(now + TRACKING_SWEEP_TIME_BUDGET_US, &removed);

    if (removed > 0) {
        period_ms /= 2;
        if (period_ms < TRACKING_SWEEP_MIN_PERIOD_MS) period_ms = TRACKING_SWEEP_MIN_PERIOD_MS;
    } else {
        period_ms *= 2;
        if (period_ms > TRACKING_SWEEP_MAX_PERIOD_MS) period_ms = TRACKING_SWEEP_MAX_PERIOD_MS;
    }
    next_run = now + period_ms * 1000;
}

/* Generate RESP for an array containing all the key names
 * in the 'keys' radix tree. If the client is not NULL, the list will not
 * include keys that were modified the last time by this client, in order
 * to implement the NOLOOP option.
 *
 * If the resulting array would be empty, NULL is returned instead. */
sds trackingBuildBroadcastReply(client *c, rax *keys) {
    raxIterator ri;
    uint64_t count;

    if (c == NULL) {
        count = raxSize(keys);
    } else {
        count = 0;
        raxStart(&ri, keys);
        raxSeek(&ri, "^", NULL, 0);
        while (raxNext(&ri)) {
            if (ri.data != c) count++;
        }
        raxStop(&ri);

        if (count == 0) return NULL;
    }

    /* Create the array reply with the list of keys once, then send
     * it to all the clients subscribed to this prefix. */
    char buf[32];
    size_t len = ll2string(buf, sizeof(buf), count);
    sds proto = sdsempty();
    proto = sdsMakeRoomFor(proto, count * 15);
    proto = sdscatlen(proto, "*", 1);
    proto = sdscatlen(proto, buf, len);
    proto = sdscatlen(proto, "\r\n", 2);
    raxStart(&ri, keys);
    raxSeek(&ri, "^", NULL, 0);
    while (raxNext(&ri)) {
        if (c && ri.data == c) continue;
        len = ll2string(buf, sizeof(buf), ri.key_len);
        proto = sdscatlen(proto, "$", 1);
        proto = sdscatlen(proto, buf, len);
        proto = sdscatlen(proto, "\r\n", 2);
        proto = sdscatlen(proto, ri.key, ri.key_len);
        proto = sdscatlen(proto, "\r\n", 2);
    }
    raxStop(&ri);
    return proto;
}

/* Build the shared RESP array reply for all keys in 'keys' while collecting
 * opaque non-NULL writer client pointers in the same single pass.
 *
 * IMPORTANT: ri.data holds the server.current_client pointer captured when the
 * key was modified, which may have disconnected before beforeSleep(). Never
 * dereference writer pointers — compare them strictly as opaque addresses.
 *
 * On return:
 *  - *writers_out is non-NULL iff >= 2 distinct non-NULL writers were seen.
 *  - Otherwise *single_writer_out holds the sole non-NULL writer (or NULL if
 *    all keys were invalidated with NULL, e.g. eviction/expiration), and
 *    *all_by_single_out is 1 iff every key in 'keys' was modified by that sole
 *    writer (no NULL writers). */
static sds trackingBuildBroadcastReplyAndWriters(rax *keys,
                                                 client **single_writer_out,
                                                 int *all_by_single_out,
                                                 rax **writers_out) {
    uint64_t count = raxSize(keys);
    client *single_writer = NULL;
    int all_by_single = 1;
    rax *writers = NULL;

    char buf[32];
    size_t len = ll2string(buf, sizeof(buf), count);
    sds proto = sdsempty();
    proto = sdsMakeRoomFor(proto, count * 15);
    proto = sdscatlen(proto, "*", 1);
    proto = sdscatlen(proto, buf, len);
    proto = sdscatlen(proto, "\r\n", 2);

    raxIterator ri;
    raxStart(&ri, keys);
    raxSeek(&ri, "^", NULL, 0);
    while (raxNext(&ri)) {
        client *w = ri.data; /* Opaque pointer: NEVER dereference. */
        if (w == NULL) {
            all_by_single = 0;
        } else if (writers != NULL) {
            raxInsert(writers, (unsigned char *)&w, sizeof(w), NULL, NULL);
        } else if (single_writer == NULL) {
            single_writer = w;
        } else if (w != single_writer) {
            all_by_single = 0;
            writers = raxNew();
            raxInsert(writers, (unsigned char *)&single_writer, sizeof(single_writer), NULL, NULL);
            raxInsert(writers, (unsigned char *)&w, sizeof(w), NULL, NULL);
        }

        len = ll2string(buf, sizeof(buf), ri.key_len);
        proto = sdscatlen(proto, "$", 1);
        proto = sdscatlen(proto, buf, len);
        proto = sdscatlen(proto, "\r\n", 2);
        proto = sdscatlen(proto, ri.key, ri.key_len);
        proto = sdscatlen(proto, "\r\n", 2);
    }
    raxStop(&ri);

    if (single_writer == NULL) all_by_single = 0;
    *single_writer_out = single_writer;
    *all_by_single_out = all_by_single;
    *writers_out = writers;
    return proto;
}

/* This function will run the prefixes of clients in BCAST mode and
 * keys that were modified about each prefix, and will send the
 * notifications to each client in each prefix. */
void trackingBroadcastInvalidationMessages(void) {
    raxIterator ri, ri2;

    /* Return ASAP if there is nothing to do here. */
    if (TrackingTable == NULL || raxSize(PrefixesToBroadcast) == 0) return;

    /* Under reply blocking the keys were changed by writes that may not be
     * durable yet. They all propagated before we got here (beforeSleep), so
     * hold the messages at the current offset, as a reply would be. */
    if (isPrimaryReplyBlockingEnabled()) tracking_push_hold_offset = server.primary_repl_offset;

    raxStart(&ri, PrefixesToBroadcast);
    raxSeek(&ri, "^", NULL, 0);

    /* For each prefix... */
    while (raxNext(&ri)) {
        void *result;
        /* The prefix is gone if its last client stopped tracking it. */
        if (!raxFind(PrefixTable, ri.key, ri.key_len, &result)) continue;
        bcastState *bs = result;

        if (raxSize(bs->keys)) {
            /* Generate the common protocol and collect opaque non-NULL writer
             * pointers in a single pass so NOLOOP clients that did not write
             * any key in bs->keys can reuse 'proto' in O(1). */
            client *single_writer = NULL;
            int all_by_single = 0;
            rax *writers = NULL;
            sds proto = trackingBuildBroadcastReplyAndWriters(bs->keys, &single_writer, &all_by_single, &writers);

            /* Send this array of keys to every client in the list. */
            raxStart(&ri2, bs->clients);
            raxSeek(&ri2, "^", NULL, 0);
            while (raxNext(&ri2)) {
                client *c;
                memcpy(&c, ri2.key, sizeof(c));
                if (c->flag.tracking_noloop) {
                    int is_writer = writers != NULL
                                        ? raxFind(writers, (unsigned char *)&c, sizeof(c), NULL)
                                        : (single_writer != NULL && c == single_writer);
                    if (!is_writer) {
                        sendTrackingMessage(c, proto, sdslen(proto), 1);
                    } else if (writers == NULL && all_by_single) {
                        /* All keys in bs->keys were written by c; NOLOOP excludes all of them. */
                        continue;
                    } else {
                        /* This client may have certain keys excluded. */
                        sds adhoc = trackingBuildBroadcastReply(c, bs->keys);
                        if (adhoc) {
                            sendTrackingMessage(c, adhoc, sdslen(adhoc), 1);
                            sdsfree(adhoc);
                        }
                    }
                } else {
                    sendTrackingMessage(c, proto, sdslen(proto), 1);
                }
            }
            raxStop(&ri2);

            /* Clean up: we can remove everything from this state, because we
             * want to only track the new keys that will be accumulated starting
             * from now. */
            if (writers) raxFree(writers);
            sdsfree(proto);
        }
        raxFree(bs->keys);
        bs->keys = raxNew();
    }
    raxStop(&ri);
    raxFree(PrefixesToBroadcast);
    PrefixesToBroadcast = raxNew();
    tracking_push_hold_offset = -1;
}

/* This is just used in order to access the amount of used slots in the
 * tracking table. */
uint64_t trackingGetTotalItems(void) {
    return TrackingTableTotalItems;
}

uint64_t trackingGetTotalKeys(void) {
    if (TrackingTable == NULL) return 0;
    return raxSize(TrackingTable);
}

/* Defrag callback for radix tree iterator, called for each node,
 * used in order to defrag the nodes allocations. */
static int defragRaxNode(raxNode **noderef) {
    raxNode *newnode = activeDefragAlloc(*noderef);
    if (newnode) {
        *noderef = newnode;
        return 1;
    }
    return 0;
}

/* Incrementally defragment the client-side-caching tracking table; driven
 * by the tracking-table stage in defrag.c.
 *
 * The table can hold up to tracking-table-max-keys entries, each owning an
 * inner radix tree, and a single never-modified key can accumulate an
 * unbounded number of (dead) client IDs, so a synchronous pass over either
 * dimension could stall the event loop. Like the kvstore defrag stages, the
 * walk is cursor-based, but the cursor is a (key, client-ID) pair so it can
 * stop and resume inside one key's inner tree. Inner radix trees hold
 * client IDs as keys with no data values, so only their struct and nodes
 * need relocation.
 *
 * Returns 0 to be resumed from the exact ID it stopped at, 1 when the pass
 * over the table is complete (or there is nothing to defrag). Called with
 * endtime == 0 to reset the resume state at the start of a defrag cycle. */
int defragTrackingTable(monotime endtime) {
    static tracking_cursor defrag_cursor;
    /* Whether the outer rax struct and head node have been relocated in the
     * current pass. */
    static bool initialized = false;

    if (endtime == 0) {
        /* Required initialization at the start of each defrag cycle. */
        resetCursor(&defrag_cursor);
        initialized = false;
        return 0;
    }

    /* Tracking may never have been enabled, or may have been torn down (e.g.
     * by a flush) mid-cycle; either way there is nothing left to defrag. */
    if (TrackingTable == NULL) {
        resetCursor(&defrag_cursor);
        initialized = false;
        return 1;
    }

    /* Relocate the outer rax struct and its head node once per pass. If the
     * table is freed AND recreated between invocations (flush followed by new
     * tracking activity), 'initialized' stays set, so the new outer struct is
     * not relocated until the next pass; its keys are still walked and their
     * inner radix trees still defragged below. That one-pass gap is accepted
     * to keep the resume logic simple. */
    rax *rt = TrackingTable;
    if (!initialized) {
        rax *newrt = activeDefragAlloc(rt);
        if (newrt) {
            TrackingTable = newrt;
            rt = newrt;
        }
        defragRaxNode(&rt->head);
        initialized = true;
    }

    raxIterator ri;
    raxStart(&ri, rt);
    if (defrag_cursor.key == NULL) {
        /* Fresh pass: assign the node callback before the seek so the nodes
         * walked before the first key are covered too. */
        ri.node_cb = defragRaxNode;
        raxSeek(&ri, "^", NULL, 0);
    } else {
        /* Resume at the cursor key itself when the deadline hit inside its
         * inner radix tree, or strictly after it otherwise. Assign the node
         * callback after the seek so nodes on the path to the cursor key (already
         * defragged on the invocation that walked them) aren't re-walked.
         * Both seeks are safe even if the cursor key was removed since. */
        raxSeek(&ri, defrag_cursor.in_key ? ">=" : ">", (unsigned char *)defrag_cursor.key, sdslen(defrag_cursor.key));
        ri.node_cb = defragRaxNode;
    }

    unsigned int iterations = 0;
    long long prev_defragged = server.stat_active_defrag_hits;
    unsigned long long prev_scanned = server.stat_active_defrag_scanned;

    while (raxNext(&ri)) {
        rax *ids = ri.data;

        /* Resume mid-key only if this is the exact key the deadline hit in;
         * it may have been removed (and the seek landed on its successor), in
         * which case we treat the landed-on key as freshly started. */
        bool resume_mid =
            defrag_cursor.in_key && defrag_cursor.key != NULL && ri.key_len == sdslen(defrag_cursor.key) && memcmp(ri.key, defrag_cursor.key, ri.key_len) == 0;
        defrag_cursor.in_key = false;

        /* Starting this key (not resuming): relocate the inner rax struct and
         * its head node, writing the possibly-moved pointer back to the outer
         * entry. Node relocations during the walk below never move the rax
         * struct itself. */
        if (!resume_mid) {
            rax *newids = activeDefragAlloc(ids);
            if (newids) raxSetData(ri.node, ri.data = ids = newids);
            defragRaxNode(&ids->head);
        }

        raxIterator idi;
        raxStart(&idi, ids);
        if (resume_mid) {
            raxSeek(&idi, ">", (unsigned char *)&defrag_cursor.id, sizeof(defrag_cursor.id));
            idi.node_cb = defragRaxNode;
        } else {
            idi.node_cb = defragRaxNode;
            raxSeek(&idi, "^", NULL, 0);
        }
        while (raxNext(&idi)) {
            server.stat_active_defrag_scanned++;
            /* Deadline check inside the inner tree: one tracked key can hold
             * an unbounded number of (dead) client IDs, so within-key
             * progress must be interruptible too. */
            if (++iterations > 16 || server.stat_active_defrag_hits > prev_defragged ||
                server.stat_active_defrag_scanned - prev_scanned > 64) {
                if (getMonotonicUs() >= endtime) {
                    /* Save the resume point (the only time the key is copied). */
                    sdsfree(defrag_cursor.key);
                    defrag_cursor.key = sdsnewlen(ri.key, ri.key_len);
                    memcpy(&defrag_cursor.id, idi.key, sizeof(defrag_cursor.id));
                    defrag_cursor.in_key = true;
                    raxStop(&idi);
                    raxStop(&ri);
                    return 0;
                }
                iterations = 0;
                prev_defragged = server.stat_active_defrag_hits;
                prev_scanned = server.stat_active_defrag_scanned;
            }
        }
        raxStop(&idi);

        /* Between-keys deadline check, mirroring the other stages. */
        if (++iterations > 16 || server.stat_active_defrag_hits > prev_defragged ||
            server.stat_active_defrag_scanned - prev_scanned > 64) {
            if (getMonotonicUs() >= endtime) {
                /* Resume strictly after this fully-processed key. */
                sdsfree(defrag_cursor.key);
                defrag_cursor.key = sdsnewlen(ri.key, ri.key_len);
                defrag_cursor.in_key = false;
                raxStop(&ri);
                return 0;
            }
            iterations = 0;
            prev_defragged = server.stat_active_defrag_hits;
            prev_scanned = server.stat_active_defrag_scanned;
        }
    }
    raxStop(&ri);

    /* Completed a full pass over the table; reset for the next cycle. */
    resetCursor(&defrag_cursor);
    initialized = false;
    return 1;
}

/* Unit-test-only accessor (not declared in server.h; the test file forward
 * declares it): returns the address of the module-private tracking table so
 * tests can install and inspect a table without a full server. White-box by
 * nature - tests using it are coupled to tracking.c internals. */
rax **unitTestOnly_getTrackingTable(void) {
    return &TrackingTable;
}

/* Unit-test-only: the number of liveness checks a sweep step performs between
 * clock reads, so tests can place IDs on a step boundary without duplicating
 * the constant. */
int unitTestOnly_trackingSweepChecksPerClock(void) {
    return TRACKING_SWEEP_CHECKS_PER_CLOCK;
}

uint64_t trackingGetTotalPrefixes(void) {
    if (PrefixTable == NULL) return 0;
    return raxSize(PrefixTable);
}
