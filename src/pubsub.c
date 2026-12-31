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

#include "server.h"
#include "cluster.h"
#include "cluster_slot_stats.h"

/* Structure to hold the pubsub related metadata. Currently used
 * for pubsub and pubsubshard feature. */
typedef struct pubsubtype {
    int shard;
    hashtable *(*clientPubSubChannels)(client *);
    int (*subscriptionCount)(client *);
    kvstore **serverPubSubChannels;
    robj **subscribeMsg;
    robj **unsubscribeMsg;
    robj **messageBulk;
} pubsubtype;

extern int ProcessingEventsWhileBlocked; /* See networking.c */

int pubsubUnsubscribeChannel(client *c, robj *channel, int notify, pubsubtype type);
int pubsubUnsubscribePattern(client *c, robj *pattern, int notify);

/*
 * Get client's global Pub/Sub channels subscription count.
 */
int clientSubscriptionsCount(client *c);

/*
 * Get client's shard level Pub/Sub channels subscription count.
 */
int clientShardSubscriptionsCount(client *c);

/*
 * Get client's global Pub/Sub channels dict.
 */
hashtable *getClientPubSubChannels(client *c);

/*
 * Get client's shard level Pub/Sub channels dict.
 */
hashtable *getClientPubSubShardChannels(client *c);

/*
 * Get list of channels client is subscribed to.
 * If a pattern is provided, the subset of channels is returned
 * matching the pattern.
 */
void channelList(client *c, sds pat, kvstore *pubsub_channels);

/*
 * Pub/Sub type for global channels.
 */
pubsubtype pubSubType = {
    .shard = 0,
    .clientPubSubChannels = getClientPubSubChannels,
    .subscriptionCount = clientSubscriptionsCount,
    .serverPubSubChannels = &server.pubsub_channels,
    .subscribeMsg = &shared.subscribebulk,
    .unsubscribeMsg = &shared.unsubscribebulk,
    .messageBulk = &shared.messagebulk,
};

/*
 * Pub/Sub type for shard level channels bounded to a slot.
 */
pubsubtype pubSubShardType = {
    .shard = 1,
    .clientPubSubChannels = getClientPubSubShardChannels,
    .subscriptionCount = clientShardSubscriptionsCount,
    .serverPubSubChannels = &server.pubsubshard_channels,
    .subscribeMsg = &shared.ssubscribebulk,
    .unsubscribeMsg = &shared.sunsubscribebulk,
    .messageBulk = &shared.smessagebulk,
};

/*-----------------------------------------------------------------------------
 * Pubsub client replies API
 *----------------------------------------------------------------------------*/

/* Send a pubsub message of type "message" to the client.
 * Normally 'msg' is an Object containing the string to send as
 * message. However if the caller sets 'msg' as NULL, it will be able
 * to send a special message (for instance an Array type) by using the
 * addReply*() API family. */
void addReplyPubsubMessage(client *c, robj *channel, robj *msg, robj *message_bulk) {
    struct ClientFlags old_flags = c->flag;
    c->flag.pushing = 1;
    if (c->resp == 2)
        addReply(c, shared.mbulkhdr[3]);
    else
        addReplyPushLen(c, 3);
    addReply(c, message_bulk);
    addReplyBulk(c, channel);
    if (msg) addReplyBulk(c, msg);
    if (!old_flags.pushing) c->flag.pushing = 0;
}

/* Send a pubsub message of type "pmessage" to the client. The difference
 * with the "message" type delivered by addReplyPubsubMessage() is that
 * this message format also includes the pattern that matched the message. */
void addReplyPubsubPatMessage(client *c, robj *pat, robj *channel, robj *msg) {
    struct ClientFlags old_flags = c->flag;
    c->flag.pushing = 1;
    if (c->resp == 2)
        addReply(c, shared.mbulkhdr[4]);
    else
        addReplyPushLen(c, 4);
    addReply(c, shared.pmessagebulk);
    addReplyBulk(c, pat);
    addReplyBulk(c, channel);
    addReplyBulk(c, msg);
    if (!old_flags.pushing) c->flag.pushing = 0;
}

/* Send the pubsub subscription notification to the client. */
void addReplyPubsubSubscribed(client *c, robj *channel, pubsubtype type) {
    struct ClientFlags old_flags = c->flag;
    c->flag.pushing = 1;
    if (c->resp == 2)
        addReply(c, shared.mbulkhdr[3]);
    else
        addReplyPushLen(c, 3);
    addReply(c, *type.subscribeMsg);
    addReplyBulk(c, channel);
    addReplyLongLong(c, type.subscriptionCount(c));
    if (!old_flags.pushing) c->flag.pushing = 0;
}

/* Send the pubsub unsubscription notification to the client.
 * Channel can be NULL: this is useful when the client sends a mass
 * unsubscribe command but there are no channels to unsubscribe from: we
 * still send a notification. */
static void addReplyPubsubUnsubscribedWithCount(client *c, robj *channel, pubsubtype type, int count) {
    struct ClientFlags old_flags = c->flag;
    c->flag.pushing = 1;
    if (c->resp == 2)
        addReply(c, shared.mbulkhdr[3]);
    else
        addReplyPushLen(c, 3);
    addReply(c, *type.unsubscribeMsg);
    if (channel)
        addReplyBulk(c, channel);
    else
        addReplyNull(c);
    addReplyLongLong(c, count);
    if (!old_flags.pushing) c->flag.pushing = 0;
}

void addReplyPubsubUnsubscribed(client *c, robj *channel, pubsubtype type) {
    addReplyPubsubUnsubscribedWithCount(c, channel, type, type.subscriptionCount(c));
}

/* Send the pubsub pattern subscription notification to the client. */
void addReplyPubsubPatSubscribed(client *c, robj *pattern) {
    struct ClientFlags old_flags = c->flag;
    c->flag.pushing = 1;
    if (c->resp == 2)
        addReply(c, shared.mbulkhdr[3]);
    else
        addReplyPushLen(c, 3);
    addReply(c, shared.psubscribebulk);
    addReplyBulk(c, pattern);
    addReplyLongLong(c, clientSubscriptionsCount(c));
    if (!old_flags.pushing) c->flag.pushing = 0;
}

/* Send the pubsub pattern unsubscription notification to the client.
 * Pattern can be NULL: this is useful when the client sends a mass
 * punsubscribe command but there are no pattern to unsubscribe from: we
 * still send a notification. */
static void addReplyPubsubPatUnsubscribedWithCount(client *c, robj *pattern, int count) {
    struct ClientFlags old_flags = c->flag;
    c->flag.pushing = 1;
    if (c->resp == 2)
        addReply(c, shared.mbulkhdr[3]);
    else
        addReplyPushLen(c, 3);
    addReply(c, shared.punsubscribebulk);
    if (pattern)
        addReplyBulk(c, pattern);
    else
        addReplyNull(c);
    addReplyLongLong(c, count);
    if (!old_flags.pushing) c->flag.pushing = 0;
}

void addReplyPubsubPatUnsubscribed(client *c, robj *pattern) {
    addReplyPubsubPatUnsubscribedWithCount(c, pattern, clientSubscriptionsCount(c));
}

/*-----------------------------------------------------------------------------
 * Pubsub low level API
 *----------------------------------------------------------------------------*/

/* Return the number of pubsub channels + patterns is handled. */
int serverPubsubSubscriptionCount(void) {
    return kvstoreSize(server.pubsub_channels) + dictSize(server.pubsub_patterns);
}

/* Return the number of pubsub shard level channels is handled. */
int serverPubsubShardSubscriptionCount(void) {
    return kvstoreSize(server.pubsubshard_channels);
}

/* Return the number of channels + patterns a client is subscribed to. */
int clientSubscriptionsCount(client *c) {
    return hashtableSize(c->pubsub_data->pubsub_channels) + hashtableSize(c->pubsub_data->pubsub_patterns);
}

/* Return the number of shard level channels a client is subscribed to. */
int clientShardSubscriptionsCount(client *c) {
    return hashtableSize(c->pubsub_data->pubsubshard_channels);
}

hashtable *getClientPubSubChannels(client *c) {
    return c->pubsub_data->pubsub_channels;
}

hashtable *getClientPubSubShardChannels(client *c) {
    return c->pubsub_data->pubsubshard_channels;
}

/* Return the number of pubsub + pubsub shard level channels
 * a client is subscribed to. */
int clientTotalPubSubSubscriptionCount(client *c) {
    return clientSubscriptionsCount(c) + clientShardSubscriptionsCount(c);
}

void markClientAsPubSub(client *c) {
    if (!c->flag.pubsub) {
        c->flag.pubsub = 1;
        server.pubsub_clients++;
    }
}

void unmarkClientAsPubSub(client *c) {
    if (c->flag.pubsub) {
        c->flag.pubsub = 0;
        server.pubsub_clients--;
    }
}

enum {
    PENDING_AUTH_UNSUB_CHANNEL,
    PENDING_AUTH_UNSUB_PATTERN,
    PENDING_AUTH_UNSUB_SHARD,
};

static hashtable *pendingAuthUnsubscribes(client *c, int kind) {
    if (!c->flag.multi || !c->mstate) return NULL;
    return c->mstate->pending_pubsub_auth_unsub[kind];
}

static void rememberAuthUnsubscribe(client *c, robj *name, int kind) {
    hashtable **pending = &c->mstate->pending_pubsub_auth_unsub[kind];
    if (!*pending) *pending = hashtableCreate(&objectHashtableType);
    if (hashtableAdd(*pending, name)) {
        incrRefCount(name);
        c->mstate->pending_pubsub_auth_unsub_mem += getStringObjectMemory(name);
    }
}

static void forgetAuthUnsubscribe(client *c, robj *name, int kind) {
    hashtable *pending = pendingAuthUnsubscribes(c, kind);
    void *popped;
    if (pending && hashtablePop(pending, name, &popped)) {
        c->mstate->pending_pubsub_auth_unsub_mem -= getStringObjectMemory(popped);
        decrRefCount(popped);
    }
}

static hashtable *activeAuthSubscriptions(client *c, int kind) {
    if (kind == PENDING_AUTH_UNSUB_PATTERN) return c->pubsub_data->pubsub_patterns;
    if (kind == PENDING_AUTH_UNSUB_SHARD) return c->pubsub_data->pubsubshard_channels;
    return c->pubsub_data->pubsub_channels;
}

/* Pushes to the current client are normally queued in pending_push_messages
 * and follow the command reply. While another client's command blocks the
 * server, for example a busy script, that queue belongs to the other client.
 * Its execution unit is still open, so this command runs nested in the event
 * loop. Write the notices to this client's own output then. */
static void setAuthUnsubscribePushTarget(client *c) {
    if (ProcessingEventsWhileBlocked && server.execution_nesting > 1 && c == server.current_client)
        c->flag.push_undeferred = 1;
}

/* Membership is removed at AUTH time, including inside EXEC. The notification
 * or RESP2 close decision waits until the final protocol and state are known.
 * Later commands in the transaction cannot publish to a revoked subscription. */
void pubsubFlushAuthUnsubscribeNotifications(client *c) {
    if (!c->mstate || !c->pubsub_data) return;

    /* RESP2 has no distinct push frame. A notice after EXEC could be read as
     * the reply to the next command, so finish EXEC and close instead. */
    if (c->resp == 2) {
        for (int kind = 0; kind < 3; kind++) {
            hashtable *pending = c->mstate->pending_pubsub_auth_unsub[kind];
            if (!pending) continue;

            hashtable *active = activeAuthSubscriptions(c, kind);
            hashtableIterator iter;
            void *name;
            hashtableInitIterator(&iter, pending, 0);
            while (hashtableNext(&iter, &name)) {
                if (hashtableFind(active, name, NULL)) continue;
                c->flag.pubsub_resp2_auth_close = 1;
                c->flag.close_after_command = 1;
                break;
            }
            hashtableCleanupIterator(&iter);
            if (c->flag.pubsub_resp2_auth_close) break;
        }
        return;
    }

    int global_count = clientSubscriptionsCount(c);
    int shard_count = clientShardSubscriptionsCount(c);
    bool has_notices = false;

    /* Count notices still owed to the client. Each notice then steps down to
     * the real final count, including when several names were removed. */
    for (int kind = 0; kind < 3; kind++) {
        hashtable *pending = c->mstate->pending_pubsub_auth_unsub[kind];
        if (!pending) continue;

        hashtable *active = activeAuthSubscriptions(c, kind);

        hashtableIterator iter;
        void *name;
        hashtableInitIterator(&iter, pending, 0);
        while (hashtableNext(&iter, &name)) {
            if (hashtableFind(active, name, NULL)) continue;
            has_notices = true;
            if (kind == PENDING_AUTH_UNSUB_SHARD)
                shard_count++;
            else
                global_count++;
        }
        hashtableCleanupIterator(&iter);
    }

    /* The last revoked membership has already cleared Pub/Sub mode. Keep its
     * output buffer limit while queuing the deferred unsubscribe notices. */
    bool temporarily_pubsub = has_notices && !c->flag.pubsub;
    if (temporarily_pubsub) markClientAsPubSub(c);
    setAuthUnsubscribePushTarget(c);

    for (int kind = 0; kind < 3; kind++) {
        hashtable *pending = c->mstate->pending_pubsub_auth_unsub[kind];
        if (!pending) continue;

        hashtable *active = activeAuthSubscriptions(c, kind);
        hashtableIterator iter;
        void *name;
        hashtableInitIterator(&iter, pending, 0);
        while (hashtableNext(&iter, &name)) {
            if (hashtableFind(active, name, NULL)) continue;
            if (kind == PENDING_AUTH_UNSUB_PATTERN)
                addReplyPubsubPatUnsubscribedWithCount(c, name, --global_count);
            else if (kind == PENDING_AUTH_UNSUB_SHARD)
                addReplyPubsubUnsubscribedWithCount(c, name, pubSubShardType, --shard_count);
            else
                addReplyPubsubUnsubscribedWithCount(c, name, pubSubType, --global_count);
        }
        hashtableCleanupIterator(&iter);
    }

    c->flag.push_undeferred = 0;
    if (temporarily_pubsub) unmarkClientAsPubSub(c);
}

/* A subscription survives a user change only if the newly authenticated user
 * may access its channel or pattern. */
void pubsubRemoveUnauthorizedSubscriptions(client *c) {
    if (!c->pubsub_data) return;

    /* Queued commands run only from this client's own EXEC. server.in_exec can
     * also be set by another client whose script is busy inside EXEC. */
    int defer = c->flag.multi && c == server.current_client && c->mstate;
    int notify = !defer && c->resp == 3;
    int removed = 0;

    hashtableIterator iter;
    void *name;

    if (notify) setAuthUnsubscribePushTarget(c);

    hashtableInitIterator(&iter, c->pubsub_data->pubsub_channels, HASHTABLE_ITER_SAFE);
    while (hashtableNext(&iter, &name)) {
        robj *channel = name;
        if (ACLUserCheckChannelPerm(c->user, objectGetVal(channel), 0) == ACL_DENIED_CHANNEL) {
            if (defer) rememberAuthUnsubscribe(c, channel, PENDING_AUTH_UNSUB_CHANNEL);
            pubsubUnsubscribeChannel(c, channel, notify, pubSubType);
            removed++;
        }
    }
    hashtableCleanupIterator(&iter);

    hashtableInitIterator(&iter, c->pubsub_data->pubsub_patterns, HASHTABLE_ITER_SAFE);
    while (hashtableNext(&iter, &name)) {
        robj *pattern = name;
        if (ACLUserCheckChannelPerm(c->user, objectGetVal(pattern), 1) == ACL_DENIED_CHANNEL) {
            if (defer) rememberAuthUnsubscribe(c, pattern, PENDING_AUTH_UNSUB_PATTERN);
            pubsubUnsubscribePattern(c, pattern, notify);
            removed++;
        }
    }
    hashtableCleanupIterator(&iter);

    hashtableInitIterator(&iter, c->pubsub_data->pubsubshard_channels, HASHTABLE_ITER_SAFE);
    while (hashtableNext(&iter, &name)) {
        robj *channel = name;
        if (ACLUserCheckChannelPerm(c->user, objectGetVal(channel), 0) == ACL_DENIED_CHANNEL) {
            if (defer) rememberAuthUnsubscribe(c, channel, PENDING_AUTH_UNSUB_SHARD);
            pubsubUnsubscribeChannel(c, channel, notify, pubSubShardType);
            removed++;
        }
    }
    hashtableCleanupIterator(&iter);

    c->flag.push_undeferred = 0;
    if (clientTotalPubSubSubscriptionCount(c) == 0) unmarkClientAsPubSub(c);

    if (removed && !defer && c->resp == 2) {
        c->flag.pubsub_resp2_auth_close = 1;
        if (c == server.current_client) {
            c->flag.close_after_command = 1;
        } else {
            /* A module may authenticate another client outside its command. */
            c->flag.close_after_reply = 1;
            if (!clientHasUnsentOutput(c)) freeClientAsync(c);
        }
    }
}

void initClientPubSubData(client *c) {
    if (c->pubsub_data) return;
    c->pubsub_data = zmalloc(sizeof(ClientPubSubData));
    c->pubsub_data->pubsub_channels = hashtableCreate(&objectHashtableType);
    c->pubsub_data->pubsub_patterns = hashtableCreate(&objectHashtableType);
    c->pubsub_data->pubsubshard_channels = hashtableCreate(&objectHashtableType);
    c->pubsub_data->pubsub_object_mem = 0;
    c->pubsub_data->client_tracking_redirection = 0;
    c->pubsub_data->client_tracking_prefixes = NULL;
}

void freeClientPubSubData(client *c) {
    if (!c->pubsub_data) return;
    /* Unsubscribe from all the pubsub channels */
    pubsubUnsubscribeAllChannels(c, 0);
    pubsubUnsubscribeShardAllChannels(c, 0);
    pubsubUnsubscribeAllPatterns(c, 0);
    unmarkClientAsPubSub(c);
    hashtableRelease(c->pubsub_data->pubsub_channels);
    c->pubsub_data->pubsub_channels = NULL;
    hashtableRelease(c->pubsub_data->pubsub_patterns);
    c->pubsub_data->pubsub_patterns = NULL;
    hashtableRelease(c->pubsub_data->pubsubshard_channels);
    c->pubsub_data->pubsubshard_channels = NULL;
    if (c->pubsub_data->client_tracking_prefixes) {
        disableTracking(c);
    }
    zfree(c->pubsub_data);
    c->pubsub_data = NULL;
}

/* Subscribe a client to a channel. Returns 1 if the operation succeeded, or
 * 0 if the client was already subscribed to that channel. */
int pubsubSubscribeChannel(client *c, robj *channel, pubsubtype type) {
    hashtable *clients = NULL;
    int retval = 0;
    unsigned int slot = 0;

    if (!c->pubsub_data) initClientPubSubData(c);

    /* Add the channel to the client -> channels hash table */
    hashtablePosition position;
    if (hashtableFindPositionForInsert(type.clientPubSubChannels(c), channel, &position, NULL)) {
        /* Not yet subscribed to this channel */
        retval = 1;
        /* Add the client to the channel -> list of clients hash table */
        if (server.cluster_enabled && type.shard) {
            slot = getCachedKeySlot(objectGetVal(channel));
        }

        hashtablePosition pos;
        void *existing;
        if (!kvstoreHashtableFindPositionForInsert(*type.serverPubSubChannels, slot, channel, &pos, &existing)) {
            clients = existing;
            channel = *(robj **)hashtableMetadata(clients);
        } else {
            /* Store pointer to channel name in the dict's metadata. */
            clients = hashtableCreate(&clientHashtableType);
            *(robj **)hashtableMetadata(clients) = channel;
            incrRefCount(channel);
            /* Insert this dict in the kvstore at the position returned above. */
            kvstoreHashtableInsertAtPosition(*type.serverPubSubChannels, slot, clients, &pos);
        }

        serverAssert(hashtableAdd(clients, c));
        hashtableInsertAtPosition(type.clientPubSubChannels(c), channel, &position);
        incrRefCount(channel);
        c->pubsub_data->pubsub_object_mem += getStringObjectMemory(channel);
    }
    /* Notify the client */
    forgetAuthUnsubscribe(c, channel, type.shard ? PENDING_AUTH_UNSUB_SHARD : PENDING_AUTH_UNSUB_CHANNEL);
    addReplyPubsubSubscribed(c, channel, type);
    return retval;
}

/* Unsubscribe a client from a channel. Returns 1 if the operation succeeded, or
 * 0 if the client was not subscribed to the specified channel. */
int pubsubUnsubscribeChannel(client *c, robj *channel, int notify, pubsubtype type) {
    hashtable *clients;
    int retval = 0;
    int slot = 0;

    /* Remove the channel from the client -> channels hash table */
    incrRefCount(channel); /* channel may be just a pointer to the same object
                            we have in the hash tables. Protect it... */
    void *popped = NULL;
    if (hashtablePop(type.clientPubSubChannels(c), channel, &popped)) {
        retval = 1;
        /* Remove the client from the channel -> clients list hash table */
        if (server.cluster_enabled && type.shard) {
            /* Using keyHashSlot directly because we can't rely on the current_client's slot via getCachedKeySlot() here,
             * as it might differ from the channel's slot. */
            slot = keyHashSlot(objectGetVal(channel), sdslen(objectGetVal(channel)));
        }
        void *found = NULL;
        kvstoreHashtableFind(*type.serverPubSubChannels, slot, channel, &found);
        serverAssertWithInfo(c, NULL, found);
        clients = found;
        serverAssertWithInfo(c, NULL, hashtableDelete(clients, c));
        if (hashtableSize(clients) == 0) {
            /* Free the dict and associated hash entry at all if this was
             * the latest client, so that it will be possible to abuse
             * PUBSUB creating millions of channels. */
            kvstoreHashtableDelete(*type.serverPubSubChannels, slot, channel);
        }
        c->pubsub_data->pubsub_object_mem -= getStringObjectMemory(popped);
        decrRefCount(popped);
    }
    /* Notify the client */
    if (notify) {
        forgetAuthUnsubscribe(c, channel, type.shard ? PENDING_AUTH_UNSUB_SHARD : PENDING_AUTH_UNSUB_CHANNEL);
        addReplyPubsubUnsubscribed(c, channel, type);
    }
    decrRefCount(channel); /* it is finally safe to release it */
    return retval;
}

/* Unsubscribe all shard channels in a slot. */
void pubsubShardUnsubscribeAllChannelsInSlot(unsigned int slot) {
    if (!kvstoreHashtableSize(server.pubsubshard_channels, slot)) return;

    kvstoreHashtableIterator *kvs_di = kvstoreGetHashtableIterator(server.pubsubshard_channels, slot, HASHTABLE_ITER_SAFE);
    void *element;
    while (kvstoreHashtableIteratorNext(kvs_di, &element)) {
        hashtable *clients = element;
        robj *channel = *(robj **)hashtableMetadata(clients);
        /* For each client subscribed to the channel, unsubscribe it. */
        hashtableIterator client_iter;
        hashtableInitIterator(&client_iter, clients, 0);
        void *next_client;
        while (hashtableNext(&client_iter, &next_client)) {
            client *c = next_client;
            int retval = hashtableDelete(c->pubsub_data->pubsubshard_channels, channel);
            serverAssertWithInfo(c, channel, retval);
            forgetAuthUnsubscribe(c, channel, PENDING_AUTH_UNSUB_SHARD);
            addReplyPubsubUnsubscribed(c, channel, pubSubShardType);
            /* If the client has no other pubsub subscription,
             * move out of pubsub mode. */
            if (clientTotalPubSubSubscriptionCount(c) == 0) {
                unmarkClientAsPubSub(c);
            }
            c->pubsub_data->pubsub_object_mem -= getStringObjectMemory(channel);
        }
        hashtableCleanupIterator(&client_iter);
        kvstoreHashtableDelete(server.pubsubshard_channels, slot, channel);
    }
    kvstoreReleaseHashtableIterator(kvs_di);
}

/* Subscribe a client to a pattern. Returns true if the operation succeeded,
 * or false if the client was already subscribed to that pattern. */
bool pubsubSubscribePattern(client *c, robj *pattern) {
    if (!c->pubsub_data) initClientPubSubData(c);

    /* Add the pattern to the client -> patterns hash table */
    hashtablePosition position;
    bool pattern_added = hashtableFindPositionForInsert(c->pubsub_data->pubsub_patterns, pattern, &position, NULL);
    if (pattern_added) {
        /* Add the client to the pattern -> list of clients hash table */
        hashtable *clients;
        dictEntry *de = dictFind(server.pubsub_patterns, pattern);
        if (de == NULL) {
            clients = hashtableCreate(&clientHashtableType);
            dictAdd(server.pubsub_patterns, pattern, clients);
            incrRefCount(pattern);
        } else {
            pattern = dictGetKey(de);
            clients = dictGetVal(de);
        }
        serverAssert(hashtableAdd(clients, c));
        hashtableInsertAtPosition(c->pubsub_data->pubsub_patterns, pattern, &position);
        incrRefCount(pattern);
        c->pubsub_data->pubsub_object_mem += getStringObjectMemory(pattern);
    }
    /* Notify the client */
    forgetAuthUnsubscribe(c, pattern, PENDING_AUTH_UNSUB_PATTERN);
    addReplyPubsubPatSubscribed(c, pattern);
    return pattern_added;
}

/* Unsubscribe a client from a channel. Returns 1 if the operation succeeded, or
 * 0 if the client was not subscribed to the specified channel. */
int pubsubUnsubscribePattern(client *c, robj *pattern, int notify) {
    if (!c->pubsub_data) initClientPubSubData(c);

    incrRefCount(pattern); /* Protect the object. May be the same we remove */
    void *popped = NULL;
    int pattern_deleted = hashtablePop(c->pubsub_data->pubsub_patterns, pattern, &popped);
    if (pattern_deleted) {
        /* Remove the client from the pattern -> clients list hash table */
        dictEntry *de = dictFind(server.pubsub_patterns, pattern);
        serverAssertWithInfo(c, NULL, de != NULL);
        hashtable *clients = dictGetVal(de);
        serverAssertWithInfo(c, NULL, hashtableDelete(clients, c));
        if (hashtableSize(clients) == 0) {
            /* Free the clients hashtable if this was the last client. */
            dictDelete(server.pubsub_patterns, pattern);
        }
        c->pubsub_data->pubsub_object_mem -= getStringObjectMemory(popped);
        decrRefCount(popped);
    }
    /* Notify the client */
    if (notify) {
        forgetAuthUnsubscribe(c, pattern, PENDING_AUTH_UNSUB_PATTERN);
        addReplyPubsubPatUnsubscribed(c, pattern);
    }
    decrRefCount(pattern);
    return pattern_deleted;
}

/* Unsubscribe from all the channels. Return the number of channels the
 * client was subscribed to. */
int pubsubUnsubscribeAllChannelsInternal(client *c, int notify, pubsubtype type) {
    int count = 0;
    if (hashtableSize(type.clientPubSubChannels(c)) > 0) {
        hashtableIterator iter;
        hashtableInitIterator(&iter, type.clientPubSubChannels(c), HASHTABLE_ITER_SAFE);
        void *channel;
        while (hashtableNext(&iter, &channel)) {
            count += pubsubUnsubscribeChannel(c, channel, notify, type);
        }
        hashtableCleanupIterator(&iter);
    }
    /* We were subscribed to nothing? Still reply to the client. */
    if (notify && count == 0) {
        addReplyPubsubUnsubscribed(c, NULL, type);
    }
    return count;
}

/*
 * Unsubscribe a client from all global channels.
 */
int pubsubUnsubscribeAllChannels(client *c, int notify) {
    int count = pubsubUnsubscribeAllChannelsInternal(c, notify, pubSubType);
    return count;
}

/*
 * Unsubscribe a client from all shard subscribed channels.
 */
int pubsubUnsubscribeShardAllChannels(client *c, int notify) {
    int count = pubsubUnsubscribeAllChannelsInternal(c, notify, pubSubShardType);
    return count;
}

/* Unsubscribe from all the patterns. Return the number of patterns the
 * client was subscribed from. */
int pubsubUnsubscribeAllPatterns(client *c, int notify) {
    int count = 0;
    if (!c->pubsub_data) initClientPubSubData(c);

    if (hashtableSize(c->pubsub_data->pubsub_patterns) > 0) {
        hashtableIterator iter;
        hashtableInitIterator(&iter, c->pubsub_data->pubsub_patterns, HASHTABLE_ITER_SAFE);

        void *pattern;
        while (hashtableNext(&iter, &pattern)) {
            count += pubsubUnsubscribePattern(c, pattern, notify);
        }

        hashtableCleanupIterator(&iter);
    }

    /* We were subscribed to nothing? Still reply to the client. */
    if (notify && count == 0) addReplyPubsubPatUnsubscribed(c, NULL);
    return count;
}

/* Under reply blocking, the replication offset the messages published now
 * must wait for (LLONG_MAX: the current execution unit, not stamped yet), or
 * -1. Each message is written to its subscriber at once, as stock does, and
 * held in that client's output at this offset like a reply, so the receivers
 * are the clients subscribed when the message is published. */
static long long pubsub_hold_offset = -1;

/* Add a message to subscriber c, holding it at pubsub_hold_offset. The client
 * running the command (a RESP3 client may publish to itself, in MULTI or a
 * script too) gets its messages after the command's reply, inside the
 * command's own output: its boundary is raised to the offset instead, as a
 * second boundary in that output could make the command's own one be
 * skipped. */
static void pubsubAddMessage(client *c, robj *pattern, robj *channel, robj *message, robj *message_bulk) {
    preExecutionOffsetPosition pos = {0};
    if (pubsub_hold_offset != -1) {
        if (c == server.current_client)
            replyBlockingHoldCurrentCommandAt(c, pubsub_hold_offset);
        else
            replyBlockingBeforePush(c, &pos);
    }
    if (pattern)
        addReplyPubsubPatMessage(c, pattern, channel, message);
    else
        addReplyPubsubMessage(c, channel, message, message_bulk);
    replyBlockingHoldPush(c, &pos, pubsub_hold_offset);
}

/*
 * Publish a message to all the subscribers.
 */
int pubsubPublishMessageInternal(robj *channel, robj *message, pubsubtype type) {
    int receivers = 0;
    void *element;
    dictEntry *de;
    dictIterator *di;
    int slot = -1;

    /* Send to clients listening for that channel */
    if (server.cluster_enabled && type.shard) {
        slot = keyHashSlot(objectGetVal(channel), sdslen(objectGetVal(channel)));
    }
    if (kvstoreHashtableFind(*type.serverPubSubChannels, (slot == -1) ? 0 : slot, channel, &element)) {
        hashtable *clients = element;
        hashtableIterator iter;
        hashtableInitIterator(&iter, clients, 0);
        void *c;
        while (hashtableNext(&iter, &c)) {
            pubsubAddMessage(c, NULL, channel, message, *type.messageBulk);
            clusterSlotStatsAddNetworkBytesOutForShardedPubSubInternalPropagation(c, slot);
            updateClientMemUsageAndBucket(c);
            receivers++;
        }
        hashtableCleanupIterator(&iter);
    }

    if (type.shard) {
        /* Shard pubsub ignores patterns. */
        return receivers;
    }

    /* Send to clients listening to matching channels */
    di = dictGetIterator(server.pubsub_patterns);
    if (di) {
        channel = getDecodedObject(channel);
        while ((de = dictNext(di)) != NULL) {
            robj *pattern = dictGetKey(de);
            hashtable *clients = dictGetVal(de);
            if (!stringmatchlen((char *)objectGetVal(pattern), sdslen(objectGetVal(pattern)),
                                (char *)objectGetVal(channel), sdslen(objectGetVal(channel)), 0))
                continue;

            hashtableIterator iter;
            hashtableInitIterator(&iter, clients, 0);
            void *c;
            while (hashtableNext(&iter, &c)) {
                pubsubAddMessage(c, pattern, channel, message, NULL);
                updateClientMemUsageAndBucket(c);
                receivers++;
            }
            hashtableCleanupIterator(&iter);
        }
        decrRefCount(channel);
        dictReleaseIterator(di);
    }
    return receivers;
}

/* Publish a message to all the subscribers. */
int pubsubPublishMessage(robj *channel, robj *message, int sharded) {
    return pubsubPublishMessageInternal(channel, message, sharded ? pubSubShardType : pubSubType);
}

/* Publish a message whose subscribers must not see it before offset is durable
 * (-1: no hold), see pubsub_hold_offset. */
int pubsubPublishMessageHeld(robj *channel, robj *message, int sharded, long long offset) {
    pubsub_hold_offset = offset;
    int receivers = pubsubPublishMessage(channel, message, sharded);
    pubsub_hold_offset = -1;
    return receivers;
}

/*-----------------------------------------------------------------------------
 * Pubsub commands implementation
 *----------------------------------------------------------------------------*/

/* SUBSCRIBE channel [channel ...] */
void subscribeCommand(client *c) {
    int j;
    if (c->flag.deny_blocking && !c->flag.multi) {
        /**
         * A client that has CLIENT_DENY_BLOCKING flag on
         * expect a reply per command and so cannot execute subscribe.
         *
         * Notice that we have a special treatment for multi because of
         * backward compatibility
         */
        addReplyError(c, "SUBSCRIBE isn't allowed for a DENY BLOCKING client");
        return;
    }
    for (j = 1; j < c->argc; j++) pubsubSubscribeChannel(c, c->argv[j], pubSubType);
    markClientAsPubSub(c);
}

/* UNSUBSCRIBE [channel ...] */
void unsubscribeCommand(client *c) {
    if (!c->pubsub_data) initClientPubSubData(c);

    if (c->argc == 1) {
        pubsubUnsubscribeAllChannels(c, 1);
    } else {
        int j;

        for (j = 1; j < c->argc; j++) pubsubUnsubscribeChannel(c, c->argv[j], 1, pubSubType);
    }
    if (clientTotalPubSubSubscriptionCount(c) == 0) {
        unmarkClientAsPubSub(c);
    }
}

/* PSUBSCRIBE pattern [pattern ...] */
void psubscribeCommand(client *c) {
    int j;
    if (c->flag.deny_blocking && !c->flag.multi) {
        /**
         * A client that has CLIENT_DENY_BLOCKING flag on
         * expect a reply per command and so cannot execute subscribe.
         *
         * Notice that we have a special treatment for multi because of
         * backward compatibility
         */
        addReplyError(c, "PSUBSCRIBE isn't allowed for a DENY BLOCKING client");
        return;
    }

    for (j = 1; j < c->argc; j++) pubsubSubscribePattern(c, c->argv[j]);
    markClientAsPubSub(c);
}

/* PUNSUBSCRIBE [pattern [pattern ...]] */
void punsubscribeCommand(client *c) {
    if (c->argc == 1) {
        pubsubUnsubscribeAllPatterns(c, 1);
    } else {
        int j;

        for (j = 1; j < c->argc; j++) pubsubUnsubscribePattern(c, c->argv[j], 1);
    }
    if (clientTotalPubSubSubscriptionCount(c) == 0) {
        unmarkClientAsPubSub(c);
    }
}

/* This function wraps pubsubPublishMessage and also propagates the message to cluster.
 * Used by the commands PUBLISH/SPUBLISH and their respective module APIs.
 * Returns zero without publishing if the message exceeds the supported cluster
 * bus publish size. */
int pubsubPublishMessageAndPropagateToCluster(robj *channel, robj *message, int sharded) {
    if (server.cluster_enabled && !clusterPublishMessageLengthValid(channel, message)) return 0;

    /* Under reply blocking a message waits until the writes before it are
     * durable, as replies do: a subscriber must not see a message about a
     * write (or carrying a value) a crash could still lose. It is written to
     * the subscribers now and held in their output; the forward to the other
     * cluster nodes waits in the deferred task queue. */
    long long hold = replyBlockingPublishHoldOffset();
    int receivers = pubsubPublishMessageHeld(channel, message, sharded, hold);
    if (server.cluster_enabled) {
        if (!replyBlockingDeferClusterPublish(channel, message, sharded, hold))
            clusterPropagatePublish(channel, message, sharded);
    }
    return receivers;
}

/* PUBLISH <channel> <message> */
void publishCommand(client *c) {
    if (server.sentinel_mode) {
        sentinelPublishCommand(c);
        return;
    }

    if (server.cluster_enabled && !clusterPublishMessageLengthValid(c->argv[1], c->argv[2])) {
        addReplyError(c, "Publish message is too large for the cluster bus");
        return;
    }
    int receivers = pubsubPublishMessageAndPropagateToCluster(c->argv[1], c->argv[2], 0);
    if (!server.cluster_enabled) forceCommandPropagation(c, PROPAGATE_REPL);
    addReplyLongLong(c, receivers);
}

/* PUBSUB command for Pub/Sub introspection. */
void pubsubCommand(client *c) {
    if (c->argc == 2 && !strcasecmp(objectGetVal(c->argv[1]), "help")) {
        const char *help[] = {
            "CHANNELS [<pattern>]",
            "    Return the currently active channels matching a <pattern> (default: '*').",
            "NUMPAT",
            "    Return number of subscriptions to patterns.",
            "NUMSUB [<channel> ...]",
            "    Return the number of subscribers for the specified channels, excluding",
            "    pattern subscriptions(default: no channels).",
            "SHARDCHANNELS [<pattern>]",
            "    Return the currently active shard level channels matching a <pattern> (default: '*').",
            "SHARDNUMSUB [<shardchannel> ...]",
            "    Return the number of subscribers for the specified shard level channel(s)",
            NULL};
        addReplyHelp(c, help);
    } else if (!strcasecmp(objectGetVal(c->argv[1]), "channels") && (c->argc == 2 || c->argc == 3)) {
        /* PUBSUB CHANNELS [<pattern>] */
        sds pat = (c->argc == 2) ? NULL : objectGetVal(c->argv[2]);
        channelList(c, pat, server.pubsub_channels);
    } else if (!strcasecmp(objectGetVal(c->argv[1]), "numsub") && c->argc >= 2) {
        /* PUBSUB NUMSUB [Channel_1 ... Channel_N] */
        int j;

        addReplyArrayLen(c, (c->argc - 2) * 2);
        for (j = 2; j < c->argc; j++) {
            void *found = NULL;
            kvstoreHashtableFind(server.pubsub_channels, 0, c->argv[j], &found);
            dict *d = found;
            addReplyBulk(c, c->argv[j]);
            addReplyLongLong(c, d ? dictSize(d) : 0);
        }
    } else if (!strcasecmp(objectGetVal(c->argv[1]), "numpat") && c->argc == 2) {
        /* PUBSUB NUMPAT */
        addReplyLongLong(c, dictSize(server.pubsub_patterns));
    } else if (!strcasecmp(objectGetVal(c->argv[1]), "shardchannels") && (c->argc == 2 || c->argc == 3)) {
        /* PUBSUB SHARDCHANNELS */
        sds pat = (c->argc == 2) ? NULL : objectGetVal(c->argv[2]);
        channelList(c, pat, server.pubsubshard_channels);
    } else if (!strcasecmp(objectGetVal(c->argv[1]), "shardnumsub") && c->argc >= 2) {
        /* PUBSUB SHARDNUMSUB [ShardChannel_1 ... ShardChannel_N] */
        int j;
        addReplyArrayLen(c, (c->argc - 2) * 2);
        for (j = 2; j < c->argc; j++) {
            sds key = objectGetVal(c->argv[j]);
            unsigned int slot = server.cluster_enabled ? keyHashSlot(key, sdslen(key)) : 0;
            void *found = NULL;
            kvstoreHashtableFind(server.pubsubshard_channels, slot, c->argv[j], &found);
            hashtable *clients = found;
            addReplyBulk(c, c->argv[j]);
            addReplyLongLong(c, clients ? hashtableSize(clients) : 0);
        }
    } else {
        addReplySubcommandSyntaxError(c);
    }
}

void channelList(client *c, sds pat, kvstore *pubsub_channels) {
    long mblen = 0;
    void *replylen;
    unsigned int slot_cnt = kvstoreNumHashtables(pubsub_channels);

    replylen = addReplyDeferredLen(c);
    for (unsigned int i = 0; i < slot_cnt; i++) {
        if (!kvstoreHashtableSize(pubsub_channels, i)) continue;
        kvstoreHashtableIterator *kvs_di = kvstoreGetHashtableIterator(pubsub_channels, i, 0);
        void *next;
        while (kvstoreHashtableIteratorNext(kvs_di, &next)) {
            hashtable *clients = next;
            robj *cobj = *(robj **)hashtableMetadata(clients);
            sds channel = objectGetVal(cobj);

            if (!pat || stringmatchlen(pat, sdslen(pat), channel, sdslen(channel), 0)) {
                addReplyBulk(c, cobj);
                mblen++;
            }
        }
        kvstoreReleaseHashtableIterator(kvs_di);
    }
    setDeferredArrayLen(c, replylen, mblen);
}

/* SPUBLISH <shardchannel> <message> */
void spublishCommand(client *c) {
    if (server.cluster_enabled && !clusterPublishMessageLengthValid(c->argv[1], c->argv[2])) {
        addReplyError(c, "Publish message is too large for the cluster bus");
        return;
    }
    int receivers = pubsubPublishMessageAndPropagateToCluster(c->argv[1], c->argv[2], 1);
    if (!server.cluster_enabled) forceCommandPropagation(c, PROPAGATE_REPL);
    addReplyLongLong(c, receivers);
}

/* SSUBSCRIBE shardchannel [shardchannel ...] */
void ssubscribeCommand(client *c) {
    if (c->flag.deny_blocking) {
        /* A client that has CLIENT_DENY_BLOCKING flag on
         * expect a reply per command and so cannot execute subscribe. */
        addReplyError(c, "SSUBSCRIBE isn't allowed for a DENY BLOCKING client");
        return;
    }

    for (int j = 1; j < c->argc; j++) {
        pubsubSubscribeChannel(c, c->argv[j], pubSubShardType);
    }
    markClientAsPubSub(c);
}

/* SUNSUBSCRIBE [shardchannel [shardchannel ...]] */
void sunsubscribeCommand(client *c) {
    if (!c->pubsub_data) initClientPubSubData(c);

    if (c->argc == 1) {
        pubsubUnsubscribeShardAllChannels(c, 1);
    } else {
        for (int j = 1; j < c->argc; j++) {
            pubsubUnsubscribeChannel(c, c->argv[j], 1, pubSubShardType);
        }
    }
    if (clientTotalPubSubSubscriptionCount(c) == 0) {
        unmarkClientAsPubSub(c);
    }
}

size_t pubsubMemOverhead(client *c) {
    if (!c->pubsub_data) return 0;
    /* PubSub patterns */
    size_t mem = hashtableMemUsage(c->pubsub_data->pubsub_patterns);
    /* Global PubSub channels */
    mem += hashtableMemUsage(c->pubsub_data->pubsub_channels);
    /* Sharded PubSub channels */
    mem += hashtableMemUsage(c->pubsub_data->pubsubshard_channels);
    /* Account for channel/pattern name objects. A channel name robj
     * is shared (via refcount) by all its subscribers, but we attribute
     * it to each subscribing client so it stays visible to CLIENT INFO
     * and maxmemory-clients. */
    mem += c->pubsub_data->pubsub_object_mem;
    return mem;
}

int pubsubTotalSubscriptions(void) {
    return dictSize(server.pubsub_patterns) + kvstoreSize(server.pubsub_channels) +
           kvstoreSize(server.pubsubshard_channels);
}
