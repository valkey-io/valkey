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
void addReplyPubsubPatMessage(client *c, robj *pat, robj *channel, robj *msg);

/* Conflated Pub/Sub helpers defined later in this file. */
int pubsubUnsubscribeChannel(client *c, robj *channel, int notify, pubsubtype type);
int pubsubUnsubscribePattern(client *c, robj *pattern, int notify);
int pubsubUnsubscribeAllConflatedChannels(client *c, int notify);
int pubsubUnsubscribeAllConflatedPatterns(client *c, int notify);
int pubsubUnsubscribeAllConflatedShardChannels(client *c, int notify);
int pubsubUnsubscribeConflatedChannel(client *c, robj *channel, int notify);
int pubsubUnsubscribeConflatedPattern(client *c, robj *pattern, int notify);
int pubsubUnsubscribeConflatedShardChannel(client *c, robj *channel, int notify);
int pubsubPublishConflatedChannel(robj *channel, robj *message);
int pubsubPublishConflatedPatterns(robj *channel, robj *message);
int pubsubPublishConflatedShardedChannel(robj *channel, robj *message, int slot);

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

/* State of one CSUBSCRIBE subscription. `payload` is the latest value not yet
 * delivered; it is a refcounted shared object, so replacing it costs one
 * incref/decref and no byte copy. Each subscription is also a node in up to
 * two FIFO queues: the client's pending or parked queue (used to evict the
 * oldest value of that client) and the server's pending queue (used by the
 * timer to visit only values whose due time has passed). A backpressured
 * value leaves the server due order but stays on the client's parked list, so
 * it is still the first eviction victim and the timer does not spin on it.
 * The queues are ordered by `due`, which is monotonic for new values; clock
 * adjustment and interval rescheduling are handled by inserting in order. */
#define CONFLATED_QUEUE_NONE 0
#define CONFLATED_QUEUE_PENDING 1      /* in the owning client's pending queue */
#define CONFLATED_QUEUE_NULL 2         /* delivered pattern entry, recyclable */
#define CONFLATED_QUEUE_GLOBAL 4       /* in the server's pending queue */
#define CONFLATED_QUEUE_BACKPRESSURE 8 /* parked outside the due order */

#define CONFLATED_KIND_EXACT 1
#define CONFLATED_KIND_PATTERN 2
#define CONFLATED_KIND_SHARD 3

struct conflatedSub {
    int32_t interval_ms;                /* Delivery interval in milliseconds (<= INT_MAX). */
    unsigned char kind;                 /* CONFLATED_KIND_* */
    unsigned char queue;                /* CONFLATED_QUEUE_* bits */
    uint16_t local_bucket;              /* index in the client's interval index */
    mstime_t due;                       /* Monotonic ms when the payload is due; 0 = nothing pending. */
    robj *payload;                      /* Latest payload not yet delivered, or NULL. */
    robj *channel;                      /* Concrete channel key (borrowed). */
    robj *pattern;                      /* Pattern key for pattern slots. */
    void *owner_or_ps;                  /* client* or conflatedPatternSub*, selected by kind. */
    struct conflatedInterval *gbi;      /* Server interval bucket while GLOBAL is set. */
    struct conflatedSub *prev, *next;   /* Client pending or null queue. */
    struct conflatedSub *gprev, *gnext; /* Server pending queue. */
};

typedef struct conflatedSub conflatedSub;

typedef struct conflatedInterval {
    int32_t interval_ms;
    uint16_t index;             /* slot in the owning client's interval index; UINT16_MAX = unindexed */
    unsigned char pattern_only; /* 1 for the pattern-entry queue */
    conflatedSub *head, *tail;
    struct conflatedInterval *prev, *next;
    size_t heap_idx; /* position in the server min-heap; SIZE_MAX = absent */
} conflatedInterval;

static client *conflatedSubClient(conflatedSub *sub);

/* Conflated delivery deadlines use the monotonic clock: a wall-clock jump
 * must not postpone an interval or a parked retry. */
mstime_t pubsubConflatedNow(void) {
    return (mstime_t)(getMonotonicUs() / 1000);
}

/* Account allocation overhead (structs, names, nested tables) in the client's
 * pubsub memory. Pending payload bytes have their own gauge. */
static void conflatedAccountMemory(client *c, size_t bytes, int add) {
    if (add) {
        c->pubsub_data->conflated_overhead_mem += bytes;
        return;
    }
    serverAssert(c->pubsub_data->conflated_overhead_mem >= bytes);
    c->pubsub_data->conflated_overhead_mem -= bytes;
}

static void conflatedGlobalQueueInsert(conflatedSub *sub);
static void conflatedGlobalQueueUnlink(conflatedSub *sub);
static void conflatedLocalQueueInsertDue(conflatedSub *sub);
static void conflatedLocalQueuePushTail(conflatedSub *sub, int queue);
static void conflatedLocalQueueUnlink(conflatedSub *sub);
static void conflatedBackpressureUnlink(conflatedSub *sub);
static void conflatedRearmTimer(void);

static void conflatedAccountPayload(client *c, size_t bytes, int add);
static void conflatedAccountPatternEntry(client *c, int add);
static size_t conflatedPayloadBytes(robj *payload);
static void conflatedParkedIntervalAdd(ClientPubSubData *pd, int32_t interval, int add);
static void conflatedRefreshParkedMin(ClientPubSubData *pd);

static void conflatedSubDestructor(void *value) {
    conflatedSub *sub = value;
    client *c = conflatedSubClient(sub);
    serverAssert(c != NULL && c->pubsub_data != NULL);
    conflatedBackpressureUnlink(sub);
    conflatedGlobalQueueUnlink(sub);
    conflatedLocalQueueUnlink(sub);
    if (sub->payload) {
        size_t bytes = conflatedPayloadBytes(sub->payload);
        decrRefCount(sub->payload);
        conflatedAccountPayload(c, bytes, 0);
    }
    if (sub->kind == CONFLATED_KIND_PATTERN) conflatedAccountPatternEntry(c, 0);
    conflatedAccountMemory(c, zmalloc_size(sub), 0);
    zfree(sub);
}

/* Object key -> conflatedSub value. */
static void conflatedSubDictEntryDestructor(void *entry) {
    dictEntry *de = entry;
    robj *key = dictGetKey(de);
    conflatedSub *sub = dictGetVal(de);
    client *c = conflatedSubClient(sub);
    serverAssert(c != NULL && c->pubsub_data != NULL);
    conflatedAccountMemory(c, getStringObjectMemory(key), 0);
    conflatedSubDestructor(sub);
    decrRefCount(key);
    zfree(de);
}

static dictType conflatedSubDictType = {
    .entryGetKey = dictEntryGetKey,
    .hashFunction = dictObjHash,
    .keyCompare = dictObjKeyCompare,
    .entryDestructor = conflatedSubDictEntryDestructor,
};

/* One CPSUBSCRIBE pattern: its delivery interval plus the per-concrete-channel
 * pending slots. The interval is captured at subscribe time and reused for
 * every new channel matched later. */
typedef struct conflatedPatternSub {
    long long interval_ms;
    client *owner;
    dict *channels;
    size_t channels_mem; /* accounted hashtable memory for channels */
} conflatedPatternSub;

static client *conflatedSubClient(conflatedSub *sub) {
    if (sub->kind == CONFLATED_KIND_PATTERN) {
        conflatedPatternSub *ps = sub->owner_or_ps;
        return ps->owner;
    }
    return sub->owner_or_ps;
}

static conflatedPatternSub *conflatedSubPatternOwner(conflatedSub *sub) {
    serverAssert(sub->kind == CONFLATED_KIND_PATTERN);
    return sub->owner_or_ps;
}

static void conflatedPatternTableSync(client *c, conflatedPatternSub *ps, size_t current);

static void conflatedPatternSubDestructor(void *value) {
    conflatedPatternSub *ps = value;
    client *c = ps->owner;
    serverAssert(c != NULL && c->pubsub_data != NULL);
    conflatedPatternTableSync(c, ps, dictMemUsage(ps->channels));
    conflatedAccountMemory(c, ps->channels_mem, 0);
    conflatedAccountMemory(c, zmalloc_size(ps), 0);
    dictRelease(ps->channels);
    zfree(ps);
}

static void conflatedPatternSubDictEntryDestructor(void *entry) {
    dictEntry *de = entry;
    robj *key = dictGetKey(de);
    conflatedPatternSub *ps = dictGetVal(de);
    client *c = ps->owner;
    serverAssert(c != NULL && c->pubsub_data != NULL);
    conflatedAccountMemory(c, getStringObjectMemory(key), 0);
    conflatedPatternSubDestructor(ps);
    decrRefCount(key);
    zfree(de);
}

static dictType conflatedPatternSubDictType = {
    .entryGetKey = dictEntryGetKey,
    .hashFunction = dictObjHash,
    .keyCompare = dictObjKeyCompare,
    .entryDestructor = conflatedPatternSubDictEntryDestructor,
};

/* Create an empty exact/shard/pattern slot and account its struct. The caller
 * accounts the channel/pattern name and the nested table growth. */
static conflatedSub *conflatedSubCreate(client *c, long long interval_ms, int kind) {
    conflatedSub *sub = zmalloc(sizeof(*sub));
    sub->interval_ms = (int32_t)interval_ms;
    sub->due = 0;
    sub->payload = NULL;
    sub->owner_or_ps = c;
    sub->prev = sub->next = NULL;
    sub->gprev = sub->gnext = NULL;
    sub->pattern = NULL;
    sub->channel = NULL;
    sub->gbi = NULL;
    sub->kind = kind;
    sub->queue = CONFLATED_QUEUE_NONE;
    sub->local_bucket = UINT16_MAX;
    conflatedAccountMemory(c, zmalloc_size(sub), 1);
    return sub;
}

static conflatedPatternSub *conflatedPatternSubCreate(client *c, long long interval_ms) {
    conflatedPatternSub *ps = zmalloc(sizeof(*ps));
    ps->interval_ms = interval_ms;
    ps->owner = c;
    ps->channels = dictCreate(&conflatedSubDictType);
    ps->channels_mem = dictMemUsage(ps->channels);
    conflatedAccountMemory(c, zmalloc_size(ps), 1);
    conflatedAccountMemory(c, ps->channels_mem, 1);
    return ps;
}

/* Keep the accounted nested-table bytes equal to the measured table usage.
 * Hash rehashing can relocate buckets outside the instant of an add/delete, so
 * each operation reconciles the previous estimate before applying its delta. */
static void conflatedPatternTableSync(client *c, conflatedPatternSub *ps, size_t current) {
    if (current >= ps->channels_mem) {
        conflatedAccountMemory(c, current - ps->channels_mem, 1);
    } else {
        conflatedAccountMemory(c, ps->channels_mem - current, 0);
    }
    ps->channels_mem = current;
}

/* Pending accounting. These gauges are the only memory bound for conflated
 * delivery, so every path that stores, replaces, delivers or evicts a payload
 * must go through them. */
static size_t conflatedPayloadBytes(robj *payload) {
    if (payload == NULL) return 0;
    if (payload->encoding == OBJ_ENCODING_INT) return sizeof(long);
    return sdslen(objectGetVal(payload));
}

static void conflatedAccountPayload(client *c, size_t bytes, int add) {
    if (add) {
        c->pubsub_data->conflated_pending_bytes += bytes;
        c->pubsub_data->conflated_pending_slots++;
        server.pubsub_conflated_pending++;
        server.pubsub_conflated_pending_bytes += bytes;
        return;
    }
    serverAssert(c->pubsub_data->conflated_pending_bytes >= bytes);
    serverAssert(c->pubsub_data->conflated_pending_slots > 0);
    serverAssert(server.pubsub_conflated_pending > 0);
    serverAssert(server.pubsub_conflated_pending_bytes >= bytes);
    c->pubsub_data->conflated_pending_bytes -= bytes;
    c->pubsub_data->conflated_pending_slots--;
    server.pubsub_conflated_pending--;
    server.pubsub_conflated_pending_bytes -= bytes;
}

static void conflatedAccountPatternEntry(client *c, int add) {
    if (add) {
        c->pubsub_data->conflated_pattern_entries++;
        server.pubsub_conflated_pattern_entries++;
        return;
    }
    serverAssert(c->pubsub_data->conflated_pattern_entries > 0);
    serverAssert(server.pubsub_conflated_pattern_entries > 0);
    c->pubsub_data->conflated_pattern_entries--;
    server.pubsub_conflated_pattern_entries--;
}

/* Per-client interval bucket helpers. The server queue already has one bucket
 * per captured interval; mirroring it per client makes an insertion O(1) in the
 * common case and O(K) in the worst case, where K is the number of distinct
 * intervals used by that client, instead of O(number of pending values). */
/* Allocate a stable slot for a bucket. Slots are reused after an empty bucket
 * is freed; no subscription can reference a freed bucket, so reuse is safe.
 * Returns -1 when the 16-bit index is exhausted; the bucket can still live in
 * the linked list and be found by interval, so the server never aborts. */
static int conflatedLocalIndexAlloc(client *c, conflatedInterval *bi) {
    ClientPubSubData *pd = c->pubsub_data;
    for (uint16_t i = 0; i < pd->conflated_interval_count; i++) {
        if (pd->conflated_interval_index[i] == NULL) {
            pd->conflated_interval_index[i] = bi;
            return i;
        }
    }
    if (pd->conflated_interval_count >= UINT16_MAX) return -1;
    if (pd->conflated_interval_count == pd->conflated_interval_cap) {
        uint16_t newcap = pd->conflated_interval_cap ? (uint16_t)(pd->conflated_interval_cap * 2) : 4;
        if (newcap < pd->conflated_interval_cap || newcap == 0) newcap = UINT16_MAX;
        size_t old_size = pd->conflated_interval_cap
                              ? zmalloc_size(pd->conflated_interval_index)
                              : 0;
        pd->conflated_interval_index = zrealloc(pd->conflated_interval_index,
                                                sizeof(*pd->conflated_interval_index) * newcap);
        size_t new_size = zmalloc_size(pd->conflated_interval_index);
        if (new_size >= old_size)
            conflatedAccountMemory(c, new_size - old_size, 1);
        else
            conflatedAccountMemory(c, old_size - new_size, 0);
        pd->conflated_interval_cap = newcap;
    }
    uint16_t slot = pd->conflated_interval_count++;
    pd->conflated_interval_index[slot] = bi;
    return slot;
}

static conflatedInterval *conflatedLocalIntervalFind(client *c, int32_t interval, int pattern_only, int create) {
    ClientPubSubData *pd = c->pubsub_data;
    conflatedInterval *cache = pattern_only ? pd->conflated_last_pattern_interval
                                            : pd->conflated_last_interval;
    conflatedInterval *bi = cache;
    if (bi == NULL || bi->interval_ms != interval || bi->pattern_only != pattern_only) {
        bi = pd->conflated_intervals;
        while (bi && (bi->interval_ms != interval || bi->pattern_only != pattern_only)) bi = bi->next;
    }
    if (bi || !create) {
        if (bi) {
            if (pattern_only)
                pd->conflated_last_pattern_interval = bi;
            else
                pd->conflated_last_interval = bi;
        }
        return bi;
    }

    bi = zmalloc(sizeof(*bi));
    bi->interval_ms = interval;
    bi->pattern_only = pattern_only ? 1 : 0;
    bi->head = bi->tail = NULL;
    bi->prev = NULL;
    bi->next = pd->conflated_intervals;
    bi->heap_idx = SIZE_MAX;
    if (bi->next) bi->next->prev = bi;
    pd->conflated_intervals = bi;
    int slot = conflatedLocalIndexAlloc(c, bi);
    bi->index = slot < 0 ? UINT16_MAX : (uint16_t)slot;
    if (pattern_only)
        pd->conflated_last_pattern_interval = bi;
    else
        pd->conflated_last_interval = bi;
    conflatedAccountMemory(c, zmalloc_size(bi), 1);
    return bi;
}

static void conflatedLocalIntervalFree(client *c, conflatedInterval *bi) {
    ClientPubSubData *pd = c->pubsub_data;
    serverAssert(bi->head == NULL);
    if (bi->prev)
        bi->prev->next = bi->next;
    else
        pd->conflated_intervals = bi->next;
    if (bi->next) bi->next->prev = bi->prev;
    if (bi->index != UINT16_MAX) {
        serverAssert(bi->index < pd->conflated_interval_count);
        serverAssert(pd->conflated_interval_index[bi->index] == bi);
        pd->conflated_interval_index[bi->index] = NULL;
    }
    if (pd->conflated_last_interval == bi) pd->conflated_last_interval = NULL;
    if (pd->conflated_last_pattern_interval == bi) pd->conflated_last_pattern_interval = NULL;
    conflatedAccountMemory(c, zmalloc_size(bi), 0);
    zfree(bi);
}

/* Find the bucket that owns a pending subscription. The common path is the
 * 16-bit index; the list walk is only a fallback after index exhaustion. */
static conflatedInterval *conflatedLocalBucketForSub(conflatedSub *sub) {
    client *c = conflatedSubClient(sub);
    ClientPubSubData *pd = c->pubsub_data;
    int pattern_only = sub->kind == CONFLATED_KIND_PATTERN;
    if (sub->local_bucket != UINT16_MAX) {
        conflatedInterval *bi = pd->conflated_interval_index[sub->local_bucket];
        if (bi && bi->interval_ms == sub->interval_ms && bi->pattern_only == pattern_only) return bi;
    }
    return conflatedLocalIntervalFind(c, sub->interval_ms, pattern_only, 0);
}

/* The oldest pending value across the client's parked list and buckets,
 * optionally skipping `except` (the slot being updated, which cannot free
 * bytes for itself). Parked values are the oldest by construction: they were
 * dequeued after their due time had already passed and only wait for the
 * output buffer to drain, while every bucket value still carries a due time
 * in the future (or an overdue one that has not been visited yet). */
static conflatedSub *conflatedLocalOldest(ClientPubSubData *pd, conflatedSub *except) {
    conflatedSub *oldest = pd->conflated_parked_head;
    if (oldest && oldest == except) oldest = oldest->next;
    if (oldest) return oldest;
    for (conflatedInterval *bi = pd->conflated_intervals; bi; bi = bi->next) {
        conflatedSub *v = bi->head;
        if (v == except) v = v->next;
        if (v && (oldest == NULL || v->due < oldest->due)) oldest = v;
    }
    return oldest;
}

/* Insert a pending subscription in its client's interval bucket, ordered by
 * due. Within one interval the due times are monotonic in the normal case, so
 * the tail append is O(1); the backward walk only runs for a backwards clock or
 * a reschedule. */
static void conflatedLocalQueueInsertDue(conflatedSub *sub) {
    client *c = conflatedSubClient(sub);
    serverAssert((sub->queue & (CONFLATED_QUEUE_PENDING | CONFLATED_QUEUE_NULL)) == 0);

    conflatedInterval *bi = conflatedLocalIntervalFind(c, sub->interval_ms,
                                                       sub->kind == CONFLATED_KIND_PATTERN, 1);
    serverAssert(bi != NULL);
    sub->local_bucket = bi->index;
    conflatedSub *pos = bi->tail;
    if (bi->head && sub->due < bi->head->due) {
        pos = NULL; /* New earliest in this bucket: insert at head, O(1). */
    } else {
        while (pos && pos->due > sub->due) pos = pos->prev;
    }

    sub->prev = pos;
    sub->next = pos ? pos->next : bi->head;
    if (sub->next)
        sub->next->prev = sub;
    else
        bi->tail = sub;
    if (pos)
        pos->next = sub;
    else
        bi->head = sub;
    sub->queue |= CONFLATED_QUEUE_PENDING;
}

/* Append a delivered pattern entry to the recyclable null queue. */
static void conflatedLocalQueuePushTail(conflatedSub *sub, int queue) {
    client *c = conflatedSubClient(sub);
    ClientPubSubData *pd = c->pubsub_data;
    serverAssert(queue == CONFLATED_QUEUE_NULL);
    serverAssert((sub->queue & (CONFLATED_QUEUE_PENDING | CONFLATED_QUEUE_NULL)) == 0);

    sub->prev = pd->conflated_null_tail;
    sub->next = NULL;
    if (pd->conflated_null_tail)
        pd->conflated_null_tail->next = sub;
    else
        pd->conflated_null_head = sub;
    pd->conflated_null_tail = sub;
    sub->queue |= queue;
}

static void conflatedLocalQueueUnlink(conflatedSub *sub) {
    if (!(sub->queue & (CONFLATED_QUEUE_PENDING | CONFLATED_QUEUE_NULL))) {
        /* prev/next may belong to the client parked list. */
        if (!(sub->queue & CONFLATED_QUEUE_BACKPRESSURE)) sub->prev = sub->next = NULL;
        return;
    }
    serverAssert(!((sub->queue & CONFLATED_QUEUE_PENDING) && (sub->queue & CONFLATED_QUEUE_NULL)));
    client *c = conflatedSubClient(sub);
    ClientPubSubData *pd = c->pubsub_data;
    int pending = sub->queue & CONFLATED_QUEUE_PENDING;
    conflatedInterval *bi = NULL;
    conflatedSub **head;
    conflatedSub **tail;
    if (pending) {
        bi = conflatedLocalBucketForSub(sub);
        serverAssert(bi != NULL);
        head = &bi->head;
        tail = &bi->tail;
    } else {
        head = &pd->conflated_null_head;
        tail = &pd->conflated_null_tail;
    }

    if (sub->prev)
        sub->prev->next = sub->next;
    else
        *head = sub->next;
    if (sub->next)
        sub->next->prev = sub->prev;
    else
        *tail = sub->prev;
    sub->queue &= ~(CONFLATED_QUEUE_PENDING | CONFLATED_QUEUE_NULL);
    sub->prev = sub->next = NULL;
    if (pending && bi->head == NULL) conflatedLocalIntervalFree(c, bi);
}

static conflatedInterval *conflatedIntervalFind(int32_t interval, int create) {
    unsigned char key[sizeof(interval)];
    memcpy(key, &interval, sizeof(key));
    void *value = NULL;
    if (raxFind(server.pubsub_conflated_intervals_by_ms, key, sizeof(key), &value)) return value;
    if (!create) return NULL;
    conflatedInterval *bi = zmalloc(sizeof(*bi));
    bi->interval_ms = interval;
    bi->index = 0;
    bi->pattern_only = 0;
    bi->head = bi->tail = NULL;
    bi->prev = NULL;
    bi->next = server.pubsub_conflated_intervals;
    bi->heap_idx = SIZE_MAX;
    if (bi->next) bi->next->prev = bi;
    server.pubsub_conflated_intervals = bi;
    raxInsert(server.pubsub_conflated_intervals_by_ms, key, sizeof(key), bi, NULL);
    return bi;
}

/* Server interval-bucket min-heap, keyed by the bucket head's due time. */
static int conflatedHeapLess(conflatedInterval *a, conflatedInterval *b) {
    return a->head->due < b->head->due;
}

static void conflatedHeapSwap(size_t i, size_t j) {
    conflatedInterval *tmp = server.pubsub_conflated_heap[i];
    server.pubsub_conflated_heap[i] = server.pubsub_conflated_heap[j];
    server.pubsub_conflated_heap[j] = tmp;
    server.pubsub_conflated_heap[i]->heap_idx = i;
    server.pubsub_conflated_heap[j]->heap_idx = j;
}

static void conflatedHeapSiftUp(size_t i) {
    while (i > 0) {
        size_t parent = (i - 1) / 2;
        if (!conflatedHeapLess(server.pubsub_conflated_heap[i], server.pubsub_conflated_heap[parent])) break;
        conflatedHeapSwap(i, parent);
        i = parent;
    }
}

static void conflatedHeapSiftDown(size_t i) {
    size_t len = server.pubsub_conflated_heap_len;
    while (1) {
        size_t left = i * 2 + 1;
        size_t right = left + 1;
        size_t smallest = i;
        if (left < len && conflatedHeapLess(server.pubsub_conflated_heap[left],
                                            server.pubsub_conflated_heap[smallest]))
            smallest = left;
        if (right < len && conflatedHeapLess(server.pubsub_conflated_heap[right],
                                             server.pubsub_conflated_heap[smallest]))
            smallest = right;
        if (smallest == i) break;
        conflatedHeapSwap(i, smallest);
        i = smallest;
    }
}

static void conflatedHeapAdd(conflatedInterval *bi) {
    serverAssert(bi->head != NULL && bi->heap_idx == SIZE_MAX);
    if (server.pubsub_conflated_heap_len == server.pubsub_conflated_heap_cap) {
        server.pubsub_conflated_heap_cap = server.pubsub_conflated_heap_cap
                                               ? server.pubsub_conflated_heap_cap * 2
                                               : 8;
        server.pubsub_conflated_heap =
            zrealloc(server.pubsub_conflated_heap,
                     sizeof(*server.pubsub_conflated_heap) * server.pubsub_conflated_heap_cap);
    }
    size_t i = server.pubsub_conflated_heap_len++;
    server.pubsub_conflated_heap[i] = bi;
    bi->heap_idx = i;
    conflatedHeapSiftUp(i);
}

static void conflatedHeapRemove(conflatedInterval *bi) {
    size_t i = bi->heap_idx;
    if (i == SIZE_MAX || i >= server.pubsub_conflated_heap_len ||
        server.pubsub_conflated_heap[i] != bi)
        return;
    size_t last = --server.pubsub_conflated_heap_len;
    if (i != last) {
        server.pubsub_conflated_heap[i] = server.pubsub_conflated_heap[last];
        server.pubsub_conflated_heap[i]->heap_idx = i;
        conflatedHeapSiftUp(i);
        conflatedHeapSiftDown(i);
    }
    bi->heap_idx = SIZE_MAX;
}

static void conflatedHeapUpdate(conflatedInterval *bi) {
    if (bi->head == NULL) {
        conflatedHeapRemove(bi);
        return;
    }
    if (bi->heap_idx == SIZE_MAX) {
        conflatedHeapAdd(bi);
        return;
    }
    conflatedHeapSiftUp(bi->heap_idx);
    conflatedHeapSiftDown(bi->heap_idx);
}

static void conflatedHeapRebuild(void) {
    server.pubsub_conflated_heap_len = 0;
    for (conflatedInterval *bi = server.pubsub_conflated_intervals; bi; bi = bi->next) {
        bi->heap_idx = SIZE_MAX;
        if (bi->head) conflatedHeapAdd(bi);
    }
}

static void conflatedGlobalRefreshNextDue(void) {
    server.pubsub_conflated_next_due = server.pubsub_conflated_heap_len
                                           ? server.pubsub_conflated_heap[0]->head->due
                                           : LLONG_MAX;
}

/* Insert a pending value in the bucket for its captured interval. Values with
 * the same interval are due in arrival order; the head/tail check keeps the
 * common append and a backwards clock at O(1). */
static void conflatedGlobalQueueInsert(conflatedSub *sub) {
    serverAssert(!(sub->queue & CONFLATED_QUEUE_GLOBAL));
    serverAssert(sub->gbi == NULL);
    conflatedInterval *bi = conflatedIntervalFind((int32_t)sub->interval_ms, 1);
    sub->gbi = bi;
    int new_head = bi->head == NULL || sub->due < bi->head->due;

    conflatedSub *pos = bi->tail;
    if (bi->head && sub->due < bi->head->due) {
        pos = NULL;
    } else {
        while (pos && pos->due > sub->due) pos = pos->gprev;
    }

    sub->gprev = pos;
    sub->gnext = pos ? pos->gnext : bi->head;
    if (sub->gnext)
        sub->gnext->gprev = sub;
    else
        bi->tail = sub;
    if (pos)
        pos->gnext = sub;
    else
        bi->head = sub;
    sub->queue |= CONFLATED_QUEUE_GLOBAL;
    if (new_head) conflatedHeapUpdate(bi);
    if (sub->due < server.pubsub_conflated_next_due) server.pubsub_conflated_next_due = sub->due;
}

static void conflatedGlobalQueueUnlink(conflatedSub *sub) {
    if (!(sub->queue & CONFLATED_QUEUE_GLOBAL)) return;
    conflatedInterval *bi = sub->gbi;
    serverAssert(bi != NULL && bi->interval_ms == (int32_t)sub->interval_ms);
    int was_head = bi->head == sub;
    if (sub->gprev)
        sub->gprev->gnext = sub->gnext;
    else
        bi->head = sub->gnext;
    if (sub->gnext)
        sub->gnext->gprev = sub->gprev;
    else
        bi->tail = sub->gprev;
    sub->queue &= ~CONFLATED_QUEUE_GLOBAL;
    sub->gprev = sub->gnext = NULL;
    sub->gbi = NULL;
    if (bi->head == NULL) {
        conflatedHeapRemove(bi);
        if (bi->prev)
            bi->prev->next = bi->next;
        else
            server.pubsub_conflated_intervals = bi->next;
        if (bi->next) bi->next->prev = bi->prev;
        unsigned char key[sizeof(bi->interval_ms)];
        memcpy(key, &bi->interval_ms, sizeof(key));
        raxRemove(server.pubsub_conflated_intervals_by_ms, key, sizeof(key), NULL);
        zfree(bi);
    } else if (was_head) {
        conflatedHeapUpdate(bi);
    }
    conflatedGlobalRefreshNextDue();
}

/* Retry delay for a parked value: its captured interval, capped at one second
 * so CONFIG changes and a drained client become visible even for long
 * intervals. */
static mstime_t conflatedBackpressureRetry(int32_t interval) {
    if (interval <= 0) interval = server.pubsub_conflated_interval_ms;
    if (interval <= 0) interval = 1000;
    return interval > 1000 ? 1000 : interval;
}

/* Min-heap of parked clients by next retry time. A client appears once, no
 * matter how many slots it has parked; the timer checks one client's buffer at
 * a time and reschedules it without touching the due order. */
static int conflatedParkedLess(ClientPubSubData *a, ClientPubSubData *b) {
    if (a->conflated_parked_when != b->conflated_parked_when)
        return a->conflated_parked_when < b->conflated_parked_when;
    return (size_t)a < (size_t)b;
}

static void conflatedParkedSwap(size_t i, size_t j) {
    ClientPubSubData *tmp = server.pubsub_conflated_parked_heap[i];
    server.pubsub_conflated_parked_heap[i] = server.pubsub_conflated_parked_heap[j];
    server.pubsub_conflated_parked_heap[j] = tmp;
    server.pubsub_conflated_parked_heap[i]->conflated_parked_heap_idx = i;
    server.pubsub_conflated_parked_heap[j]->conflated_parked_heap_idx = j;
}

static void conflatedParkedSiftUp(size_t i) {
    while (i > 0) {
        size_t parent = (i - 1) / 2;
        if (!conflatedParkedLess(server.pubsub_conflated_parked_heap[i],
                                 server.pubsub_conflated_parked_heap[parent]))
            break;
        conflatedParkedSwap(i, parent);
        i = parent;
    }
}

static void conflatedParkedSiftDown(size_t i) {
    size_t len = server.pubsub_conflated_parked_heap_len;
    while (1) {
        size_t left = i * 2 + 1;
        size_t right = left + 1;
        size_t smallest = i;
        if (left < len && conflatedParkedLess(server.pubsub_conflated_parked_heap[left],
                                              server.pubsub_conflated_parked_heap[smallest]))
            smallest = left;
        if (right < len && conflatedParkedLess(server.pubsub_conflated_parked_heap[right],
                                               server.pubsub_conflated_parked_heap[smallest]))
            smallest = right;
        if (smallest == i) break;
        conflatedParkedSwap(i, smallest);
        i = smallest;
    }
}

static void conflatedParkedHeapAdd(ClientPubSubData *pd) {
    serverAssert(pd->conflated_parked_heap_idx == SIZE_MAX);
    if (server.pubsub_conflated_parked_heap_len == server.pubsub_conflated_parked_heap_cap) {
        server.pubsub_conflated_parked_heap_cap = server.pubsub_conflated_parked_heap_cap
                                                      ? server.pubsub_conflated_parked_heap_cap * 2
                                                      : 8;
        server.pubsub_conflated_parked_heap =
            zrealloc(server.pubsub_conflated_parked_heap,
                     sizeof(*server.pubsub_conflated_parked_heap) *
                         server.pubsub_conflated_parked_heap_cap);
    }
    size_t i = server.pubsub_conflated_parked_heap_len++;
    server.pubsub_conflated_parked_heap[i] = pd;
    pd->conflated_parked_heap_idx = i;
    conflatedParkedSiftUp(i);
}

static void conflatedParkedHeapRemove(ClientPubSubData *pd) {
    size_t i = pd->conflated_parked_heap_idx;
    if (i == SIZE_MAX) return;
    serverAssert(i < server.pubsub_conflated_parked_heap_len);
    serverAssert(server.pubsub_conflated_parked_heap[i] == pd);
    size_t last = --server.pubsub_conflated_parked_heap_len;
    if (i != last) {
        server.pubsub_conflated_parked_heap[i] = server.pubsub_conflated_parked_heap[last];
        server.pubsub_conflated_parked_heap[i]->conflated_parked_heap_idx = i;
        conflatedParkedSiftUp(i);
        conflatedParkedSiftDown(i);
    }
    pd->conflated_parked_heap_idx = SIZE_MAX;
}

static void conflatedParkedHeapUpdate(ClientPubSubData *pd) {
    if (pd->conflated_parked_heap_idx == SIZE_MAX) {
        conflatedParkedHeapAdd(pd);
    } else {
        conflatedParkedSiftUp(pd->conflated_parked_heap_idx);
        conflatedParkedSiftDown(pd->conflated_parked_heap_idx);
    }
}

static void conflatedParkedHeapRefreshWhen(void) {
    server.pubsub_conflated_backpressure_when =
        server.pubsub_conflated_parked_heap_len
            ? server.pubsub_conflated_parked_heap[0]->conflated_parked_when
            : 0;
}

/* Park a backpressured slot outside the due orders. The slot stays on its
 * client's parked list, so a cap preflight or an eviction still sees it, and
 * the client is scheduled once in the parked-client heap. Delivery is retried
 * per client, not per slot. */
static void conflatedPark(conflatedSub *sub) {
    serverAssert(sub->payload != NULL);
    serverAssert(sub->queue == (CONFLATED_QUEUE_GLOBAL | CONFLATED_QUEUE_PENDING));
    conflatedGlobalQueueUnlink(sub);
    conflatedLocalQueueUnlink(sub);
    serverAssert(sub->queue == CONFLATED_QUEUE_NONE);
    serverAssert(sub->prev == NULL && sub->next == NULL);
    serverAssert(sub->gprev == NULL && sub->gnext == NULL);

    client *c = conflatedSubClient(sub);
    ClientPubSubData *pd = c->pubsub_data;
    serverAssert(pd != NULL);
    sub->due = 0;

    /* Client parked list, oldest first (prev/next). */
    sub->prev = pd->conflated_parked_tail;
    if (pd->conflated_parked_tail)
        pd->conflated_parked_tail->next = sub;
    else
        pd->conflated_parked_head = sub;
    pd->conflated_parked_tail = sub;

    if (pd->conflated_parked_min_interval == 0 || sub->interval_ms < pd->conflated_parked_min_interval) {
        pd->conflated_parked_min_interval = sub->interval_ms;
        pd->conflated_parked_min_count = 1;
    } else if (sub->interval_ms == pd->conflated_parked_min_interval) {
        pd->conflated_parked_min_count++;
    }
    conflatedParkedIntervalAdd(pd, sub->interval_ms, 1);

    mstime_t when = pubsubConflatedNow() + conflatedBackpressureRetry(sub->interval_ms);
    if (pd->conflated_parked_heap_idx == SIZE_MAX) {
        pd->conflated_parked_when = when;
        conflatedParkedHeapAdd(pd);
    } else if (when < pd->conflated_parked_when) {
        pd->conflated_parked_when = when;
        conflatedParkedHeapUpdate(pd);
    }

    sub->queue |= CONFLATED_QUEUE_BACKPRESSURE;
    server.pubsub_conflated_parked++;
    conflatedParkedHeapRefreshWhen();
}

/* Unlink a parked slot from the client list. The client leaves the
 * parked-client heap with its last slot. */
static void conflatedBackpressureUnlink(conflatedSub *sub) {
    if (!(sub->queue & CONFLATED_QUEUE_BACKPRESSURE)) return;
    client *c = conflatedSubClient(sub);
    ClientPubSubData *pd = c->pubsub_data;
    serverAssert(pd != NULL);

    if (sub->prev)
        sub->prev->next = sub->next;
    else
        pd->conflated_parked_head = sub->next;
    if (sub->next)
        sub->next->prev = sub->prev;
    else
        pd->conflated_parked_tail = sub->prev;

    sub->queue &= ~CONFLATED_QUEUE_BACKPRESSURE;
    sub->prev = sub->next = NULL;
    serverAssert(server.pubsub_conflated_parked > 0);
    server.pubsub_conflated_parked--;
    conflatedParkedIntervalAdd(pd, sub->interval_ms, 0);

    if (pd->conflated_parked_head == NULL) {
        serverAssert(pd->conflated_parked_heap_idx != SIZE_MAX);
        conflatedParkedHeapRemove(pd);
        pd->conflated_parked_when = 0;
        pd->conflated_parked_min_interval = 0;
        pd->conflated_parked_min_count = 0;
        conflatedParkedHeapRefreshWhen();
    } else {
        serverAssert(pd->conflated_parked_heap_idx != SIZE_MAX);
        if (sub->interval_ms == pd->conflated_parked_min_interval) {
            serverAssert(pd->conflated_parked_min_count > 0);
            pd->conflated_parked_min_count--;
            if (pd->conflated_parked_min_count == 0) conflatedRefreshParkedMin(pd);
        }
    }
}

/* Deliver one slot. `parked` selects the queue to unlink: a parked slot is
 * already overdue, so it is delivered directly instead of being reinserted in
 * the due order. */
static void conflatedDeliverSub(client *c, conflatedSub *sub, int parked) {
    robj *payload = sub->payload;
    size_t bytes = conflatedPayloadBytes(payload);
    robj *channel = sub->channel;
    robj *pattern = sub->pattern;
    int kind = sub->kind;
    serverAssert(c != NULL && c->pubsub_data != NULL);
    serverAssert(payload != NULL);

    sub->payload = NULL;
    sub->due = 0;
    if (parked) {
        conflatedBackpressureUnlink(sub);
    } else {
        conflatedGlobalQueueUnlink(sub);
        conflatedLocalQueueUnlink(sub);
    }
    if (kind == CONFLATED_KIND_PATTERN) conflatedLocalQueuePushTail(sub, CONFLATED_QUEUE_NULL);

    if (kind == CONFLATED_KIND_PATTERN) {
        addReplyPubsubPatMessage(c, pattern, channel, payload);
    } else {
        size_t before = c->net_output_bytes_curr_cmd;
        addReplyPubsubMessage(c, channel, payload,
                              kind == CONFLATED_KIND_SHARD ? shared.smessagebulk : shared.messagebulk);
        if (kind == CONFLATED_KIND_SHARD) {
            unsigned int slot = server.cluster_enabled
                                    ? keyHashSlot(objectGetVal(channel), (int)sdslen(objectGetVal(channel)))
                                    : 0;
            size_t frame = c->net_output_bytes_curr_cmd - before;
            size_t saved = c->net_output_bytes_curr_cmd;
            c->net_output_bytes_curr_cmd = frame;
            clusterSlotStatsAddNetworkBytesOutForShardedPubSubInternalPropagation(c, slot);
            c->net_output_bytes_curr_cmd = saved - frame;
        }
    }
    decrRefCount(payload);
    conflatedAccountPayload(c, bytes, 0);
    updateClientMemUsageAndBucket(c);
    server.pubsub_conflated_delivered++;
}

/* getClientOutputBufferMemoryUsage() only accounts for reply blocks. Include
 * the occupied inline buffer too, so a threshold smaller than c->bufpos is
 * still enforced. */
static size_t conflatedOutputUsage(client *c) {
    return getClientOutputBufferMemoryUsage(c) + c->bufpos;
}

static size_t conflatedSizeAdd(size_t a, size_t b) {
    return b > SIZE_MAX - a ? SIZE_MAX : a + b;
}

/* Also reserve the payload about to be queued: copy-avoid bulk references are
 * not visible to getClientOutputBufferMemoryUsage() until the I/O thread tracks
 * them. */
static int conflatedOutputBlocked(client *c, size_t add_bytes, size_t threshold) {
    if (threshold == 0) return 0;
    size_t usage = conflatedOutputUsage(c);
    /* Always let one frame through an empty buffer: a payload larger than the
     * threshold would otherwise stay parked forever and block the values
     * behind it. */
    if (usage == 0) return 0;
    return usage > threshold || add_bytes > threshold - usage;
}

/* Big-endian keys make the first rax element the smallest interval. */
static void conflatedParkedIntervalKey(int32_t interval, unsigned char key[4]) {
    uint32_t value = (uint32_t)interval;
    key[0] = value >> 24;
    key[1] = value >> 16;
    key[2] = value >> 8;
    key[3] = value;
}

/* Count parked slots per captured interval so the retry minimum is found
 * without walking the parked list. */
static void conflatedParkedIntervalAdd(ClientPubSubData *pd, int32_t interval, int add) {
    size_t key_mem = sizeof(raxNode) + sizeof(uint32_t) + sizeof(void *) * 2;
    if (pd->conflated_parked_intervals == NULL) {
        if (!add) return;
        pd->conflated_parked_intervals = raxNew();
        pd->conflated_parked_index_mem += sizeof(rax);
    }
    unsigned char key[4];
    conflatedParkedIntervalKey(interval, key);
    void *value = NULL;
    unsigned long long count = 0;
    int found = raxFind(pd->conflated_parked_intervals, key, sizeof(key), &value);
    if (found) count = (uintptr_t)value;
    if (add) {
        if (!found) pd->conflated_parked_index_mem += key_mem;
        count++;
    } else {
        serverAssert(found && count > 0);
        count--;
    }
    if (count == 0) {
        raxRemove(pd->conflated_parked_intervals, key, sizeof(key), NULL);
        serverAssert(pd->conflated_parked_index_mem >= key_mem);
        pd->conflated_parked_index_mem -= key_mem;
        if (raxSize(pd->conflated_parked_intervals) == 0) {
            raxFree(pd->conflated_parked_intervals);
            pd->conflated_parked_intervals = NULL;
            serverAssert(pd->conflated_parked_index_mem >= sizeof(rax));
            pd->conflated_parked_index_mem -= sizeof(rax);
        }
    } else {
        raxInsert(pd->conflated_parked_intervals, key, sizeof(key), (void *)(uintptr_t)count, NULL);
    }
}

/* Recompute the smallest parked interval from the interval count index. */
static void conflatedRefreshParkedMin(ClientPubSubData *pd) {
    pd->conflated_parked_min_interval = 0;
    pd->conflated_parked_min_count = 0;
    if (pd->conflated_parked_intervals == NULL || raxSize(pd->conflated_parked_intervals) == 0) return;
    raxIterator iter;
    raxStart(&iter, pd->conflated_parked_intervals);
    serverAssert(raxSeek(&iter, "^", NULL, 0));
    serverAssert(iter.key_len == 4);
    uint32_t value = ((uint32_t)iter.key[0] << 24) | ((uint32_t)iter.key[1] << 16) |
                     ((uint32_t)iter.key[2] << 8) | (uint32_t)iter.key[3];
    pd->conflated_parked_min_interval = (int32_t)value;
    pd->conflated_parked_min_count = (uintptr_t)iter.data;
    raxStop(&iter);
}

/* One cron pass shares the queued-byte estimate per client, so interleaved
 * subscribers cannot each hide a copy-avoid reference from the gate. */
static void conflatedGateReset(ClientPubSubData *pd) {
    if (pd->conflated_gate_tick != server.pubsub_conflated_cron_tick) {
        pd->conflated_gate_tick = server.pubsub_conflated_cron_tick;
        pd->conflated_gate_bytes = 0;
    }
}

/* Check the parked clients whose retry deadline has passed. Per-client
 * deadlines and a bounded number of checks keep one fast interval from
 * forcing a full scan of every slow subscriber on every tick. */
static int conflatedBackpressureCron(mstime_t now, size_t *budget) {
    int delivered = 0;
    if (server.pubsub_conflated_parked_heap_len == 0) return 0;
    if (now < server.pubsub_conflated_backpressure_when) return 0;

    size_t client_budget = (size_t)server.pubsub_conflated_flush_budget;
    if (client_budget == 0) client_budget = 1;
    size_t threshold = server.pubsub_conflated_backpressure_bytes;

    while (server.pubsub_conflated_parked_heap_len > 0 && client_budget > 0) {
        ClientPubSubData *pd = server.pubsub_conflated_parked_heap[0];
        if (pd->conflated_parked_when > now) break;

        client *c = conflatedSubClient(pd->conflated_parked_head);
        conflatedGateReset(pd);
        int blocked = conflatedOutputBlocked(c,
                                             conflatedSizeAdd(pd->conflated_gate_bytes,
                                                              conflatedPayloadBytes(pd->conflated_parked_head->payload)),
                                             threshold);
        while (!blocked && *budget > 0 && pd->conflated_parked_head != NULL) {
            size_t bytes = conflatedPayloadBytes(pd->conflated_parked_head->payload);
            conflatedDeliverSub(c, pd->conflated_parked_head, 1);
            pd->conflated_gate_bytes = conflatedSizeAdd(pd->conflated_gate_bytes, bytes);
            delivered++;
            (*budget)--;
            blocked = pd->conflated_parked_head != NULL &&
                      conflatedOutputBlocked(c,
                                             conflatedSizeAdd(pd->conflated_gate_bytes,
                                                              conflatedPayloadBytes(pd->conflated_parked_head->payload)),
                                             threshold);
        }

        if (pd->conflated_parked_head != NULL) {
            /* A drained client continues on the next tick; a blocked one keeps
             * its captured interval (capped at one second). */
            pd->conflated_parked_when = now + ((!blocked && *budget == 0)
                                                   ? 1
                                                   : conflatedBackpressureRetry(pd->conflated_parked_min_interval));
            conflatedParkedHeapUpdate(pd);
        } else {
            serverAssert(pd->conflated_parked_heap_idx == SIZE_MAX);
        }
        client_budget--;
        if (*budget == 0) break;
    }
    conflatedParkedHeapRefreshWhen();
    return delivered;
}

static void conflatedClearPayload(client *c, conflatedSub *sub) {
    if (sub->payload == NULL) return;
    size_t bytes = conflatedPayloadBytes(sub->payload);
    decrRefCount(sub->payload);
    sub->payload = NULL;
    sub->due = 0;
    conflatedBackpressureUnlink(sub);
    conflatedGlobalQueueUnlink(sub);
    conflatedLocalQueueUnlink(sub);
    conflatedAccountPayload(c, bytes, 0);
    updateClientMemUsageAndBucket(c);
    if (sub->kind == CONFLATED_KIND_PATTERN) conflatedLocalQueuePushTail(sub, CONFLATED_QUEUE_NULL);
}

/* Re-arm the ae timer when a new value is due earlier than the scheduled
 * callback. The timer callback itself updates timer_when from its return
 * value, so this is only needed from the publish/reschedule paths. */
static void conflatedRearmTimer(void) {
    if (server.el == NULL || server.pubsub_conflated_timer_id == -1) return;
    if (server.pubsub_conflated_interval_ms <= 0) return;
    mstime_t next = server.pubsub_conflated_next_due;
    if (next == LLONG_MAX) return;
    mstime_t now = pubsubConflatedNow();
    if (next <= now && server.pubsub_conflated_timer_when != 0 &&
        server.pubsub_conflated_timer_when <= now)
        return; /* the timer is already eligible; do not replace it */
    if (next > now && next >= server.pubsub_conflated_timer_when) return;
    long long delay = next > now ? next - now : 1;
    aeDeleteTimeEvent(server.el, server.pubsub_conflated_timer_id);
    server.pubsub_conflated_timer_id =
        aeCreateTimeEvent(server.el, delay, pubsubConflatedTimer, NULL, NULL);
    if (server.pubsub_conflated_timer_id == AE_ERR) {
        server.pubsub_conflated_timer_id = -1;
        serverLog(LL_WARNING, "Can't recreate conflated Pub/Sub timer.");
        return;
    }
    server.pubsub_conflated_timer_when = now + delay;
}

/* A CONFIG SET may change several parameters in one command. Applying the
 * destructive part of an interval change immediately would discard pending
 * values even if a later parameter fails and the configuration rolls back.
 * The setter only marks the change; CONFIG SET calls the apply hook after all
 * parameters have been accepted. */
static int conflated_reschedule_pending;

void pubsubConflatedConfigChanged(void) {
    conflated_reschedule_pending = 1;
}

void pubsubConflatedApplyConfig(void) {
    if (!conflated_reschedule_pending) return;
    conflated_reschedule_pending = 0;
    pubsubConflatedReschedule();
}

/* A failed CONFIG SET restores the old interval and its already scheduled due
 * times; applying the deferred change would only push those deadlines out. */
void pubsubConflatedConfigRollback(void) {
    conflated_reschedule_pending = 0;
}

/* Re-schedule all pending values after conflated-pubsub-interval-ms changes.
 * Pending values use the smaller of their captured interval and the new global
 * value, so a fast per-rule value is not delayed by a larger global setting
 * while shortening the global value still takes effect immediately. Setting
 * the interval to 0 disables delivery and drops the pending payloads
 * immediately; the subscription indexes and the learned pattern channels stay,
 * so re-enabling the interval resumes delivery without re-subscribing. */
void pubsubConflatedReschedule(void) {
    if (!server.pubsub_conflated_channels || !server.pubsub_conflated_patterns ||
        !server.pubsub_conflated_shard_channels)
        return;
    long long interval = server.pubsub_conflated_interval_ms;
    if (interval <= 0) {
        /* Every clear unlinks from its interval bucket and may free the empty
         * bucket, so re-read the head after each one. Parked values have no
         * due time and are not in the intervals, so they are cleared first;
         * otherwise they would survive with delivery disabled. */
        while (server.pubsub_conflated_parked_heap_len > 0) {
            ClientPubSubData *pd = server.pubsub_conflated_parked_heap[0];
            client *c = conflatedSubClient(pd->conflated_parked_head);
            while (pd->conflated_parked_head) {
                conflatedClearPayload(c, pd->conflated_parked_head);
            }
        }
        while (server.pubsub_conflated_intervals) {
            conflatedInterval *bi = server.pubsub_conflated_intervals;
            serverAssert(bi->head != NULL);
            conflatedSub *sub = bi->head;
            conflatedClearPayload(conflatedSubClient(sub), sub);
        }
        return;
    }

    mstime_t now = pubsubConflatedNow();
    for (conflatedInterval *bi = server.pubsub_conflated_intervals; bi; bi = bi->next) {
        long long captured = bi->interval_ms > 0 ? bi->interval_ms : interval;
        mstime_t due = now + (captured < interval ? captured : interval);
        for (conflatedSub *sub = bi->head; sub; sub = sub->gnext) {
            /* The new deadline is an upper bound: increasing the global value
             * must not postpone a value that is already due sooner. */
            if (sub->due == 0 || due < sub->due) sub->due = due;
        }
    }
    conflatedHeapRebuild();
    conflatedGlobalRefreshNextDue();
    conflatedRearmTimer();
}

/* Remove one nested pattern->channel entry and account the table shrink. The
 * entry destructor subtracts the struct, the channel name and the pattern
 * entry gauge, and unlinks the slot from the queues. */
static void conflatedPatternEntryDelete(client *c, conflatedSub *sub) {
    conflatedPatternSub *ps = conflatedSubPatternOwner(sub);
    dict *channels = ps->channels;
    robj *channel = sub->channel;
    serverAssert(c != NULL && c == ps->owner);
    size_t before = dictMemUsage(channels);
    conflatedPatternTableSync(c, ps, before);
    incrRefCount(channel); /* dictDelete drops the last reference to the key. */
    int deleted = dictDelete(channels, channel);
    decrRefCount(channel);
    serverAssert(deleted == DICT_OK);
    size_t after = dictMemUsage(channels);
    conflatedPatternTableSync(c, ps, after);
    updateClientMemUsageAndBucket(c);
}

/* Maintain the small index the defrag stage walks: only clients with at least
 * one conflated subscription, not every connected client. */
static void conflatedClientTrack(client *c) {
    ClientPubSubData *pd = c->pubsub_data;
    if (pd->conflated_clients_node != NULL) return;
    if (hashtableSize(pd->conflated_channels) == 0 &&
        hashtableSize(pd->conflated_patterns) == 0 &&
        hashtableSize(pd->conflated_shard_channels) == 0)
        return;
    listAddNodeTail(server.pubsub_conflated_clients, c);
    pd->conflated_clients_node = listLast(server.pubsub_conflated_clients);
    server.pubsub_conflated_clients_generation++;
}

static void conflatedClientUntrack(client *c) {
    ClientPubSubData *pd = c->pubsub_data;
    if (pd->conflated_clients_node == NULL) return;
    if (hashtableSize(pd->conflated_channels) != 0 ||
        hashtableSize(pd->conflated_patterns) != 0 ||
        hashtableSize(pd->conflated_shard_channels) != 0)
        return;
    listDelNode(server.pubsub_conflated_clients, pd->conflated_clients_node);
    pd->conflated_clients_node = NULL;
    server.pubsub_conflated_clients_generation++;
}

/* Recycle a pattern channel entry that was already delivered. It costs no
 * payload bytes and is the cheapest way to make room for a new channel. */
static int conflatedEvictNullPatternEntry(client *c) {
    conflatedSub *sub = c->pubsub_data->conflated_null_head;
    if (sub == NULL) return 0;
    serverAssert(sub->kind == CONFLATED_KIND_PATTERN && sub->payload == NULL);
    conflatedPatternEntryDelete(c, sub);
    return 1;
}

/* Evict the oldest pending value of this client. Exact and shard subscriptions
 * stay (only their pending value is cleared); pattern channel entries are
 * removed entirely. `protect` is the entry being updated by the caller and is
 * never chosen as a victim. Parked values are older than any bucket value, so
 * they are the first victims. */
static int conflatedEvictOldest(client *c, int protect_pattern, conflatedSub *protect) {
    conflatedSub *victim = conflatedLocalOldest(c->pubsub_data, protect);
    if (victim == NULL) return 0;

    int kind = victim->kind;
    conflatedClearPayload(c, victim);
    if (kind == CONFLATED_KIND_PATTERN && !(protect_pattern && victim == protect)) {
        conflatedPatternEntryDelete(c, victim);
    }
    server.pubsub_conflated_evicted++;
    return 1;
}

/* Evict only a pending pattern entry. A per-client pattern-entry cap cannot be
 * satisfied by clearing an exact/shard value, so the key-cap path must not
 * destroy those values before giving up. Parked pattern entries are older than
 * any bucket value and are visited first. */
static int conflatedEvictOldestPattern(client *c, int protect_pattern, conflatedSub *protect) {
    conflatedSub *victim = NULL;
    for (conflatedSub *v = c->pubsub_data->conflated_parked_head; v; v = v->next) {
        if (v == protect || v->kind != CONFLATED_KIND_PATTERN) continue;
        victim = v;
        break;
    }
    if (victim == NULL) {
        for (conflatedInterval *bi = c->pubsub_data->conflated_intervals; bi; bi = bi->next) {
            if (!bi->pattern_only) continue;
            conflatedSub *v = bi->head;
            if (v == protect) v = v->next;
            if (v && (victim == NULL || v->due < victim->due)) victim = v;
        }
    }
    if (victim == NULL) return 0;

    conflatedClearPayload(c, victim);
    if (!(protect_pattern && victim == protect)) conflatedPatternEntryDelete(c, victim);
    server.pubsub_conflated_evicted++;
    return 1;
}

static int conflatedPatternKeyCapExceeded(client *c, int new_entry) {
    unsigned long long key_cap = (unsigned long long)server.pubsub_conflated_max_pending_keys;
    return key_cap != 0 &&
           c->pubsub_data->conflated_pattern_entries + (unsigned)new_entry > key_cap;
}

/* Whether storing `new_bytes` in place of `old_bytes` breaks a configured cap.
 * A replacement frees the old payload in the same operation, so it is excluded
 * from the current usage. Counting it after a CONFIG SET lowered a cap below
 * the live usage would drop a replacement that does not increase the bytes
 * held, keeping the larger old value instead. */
static int conflatedCapsExceeded(client *c, size_t new_bytes, size_t old_bytes, int new_slot, int new_entry) {
    size_t client_cap = (size_t)server.pubsub_conflated_max_pending_bytes;
    size_t total_cap = (size_t)server.pubsub_conflated_max_total_pending_bytes;
    serverAssert(c->pubsub_data->conflated_pending_bytes >= old_bytes);
    serverAssert(server.pubsub_conflated_pending_bytes >= old_bytes);
    size_t client_bytes = c->pubsub_data->conflated_pending_bytes - old_bytes;
    size_t total_bytes = server.pubsub_conflated_pending_bytes - old_bytes;

    if (client_cap != 0 && (client_bytes > client_cap || new_bytes > client_cap - client_bytes)) return 1;
    if (total_cap != 0 && (total_bytes > total_cap || new_bytes > total_cap - total_bytes)) return 1;

    unsigned long long key_cap = (unsigned long long)server.pubsub_conflated_max_pending_keys;
    if (new_entry && key_cap != 0 &&
        c->pubsub_data->conflated_pattern_entries + (unsigned)new_entry > key_cap)
        return 1;

    unsigned long long total_key_cap = (unsigned long long)server.pubsub_conflated_max_total_pending_keys;
    if (total_key_cap != 0 && server.pubsub_conflated_pending + (unsigned)new_slot > total_key_cap)
        return 1;
    return 0;
}

/* Bytes that must be freed before `new_bytes` can replace `old_bytes`. The
 * payload itself is checked separately; this is about the pending values that
 * are already counted. */
static size_t conflatedByteCapDeficit(client *c, size_t new_bytes, size_t old_bytes) {
    size_t deficit = 0;
    size_t client_cap = (size_t)server.pubsub_conflated_max_pending_bytes;
    size_t total_cap = (size_t)server.pubsub_conflated_max_total_pending_bytes;
    serverAssert(c->pubsub_data->conflated_pending_bytes >= old_bytes);
    serverAssert(server.pubsub_conflated_pending_bytes >= old_bytes);
    size_t client_bytes = c->pubsub_data->conflated_pending_bytes - old_bytes;
    size_t total_bytes = server.pubsub_conflated_pending_bytes - old_bytes;

    if (client_cap != 0 && client_bytes + new_bytes > client_cap) deficit = client_bytes + new_bytes - client_cap;
    if (total_cap != 0 && total_bytes + new_bytes > total_cap) {
        size_t d = total_bytes + new_bytes - total_cap;
        if (d > deficit) deficit = d;
    }
    return deficit;
}

static int conflatedPayloadExceedsCaps(size_t new_bytes) {
    size_t client_cap = (size_t)server.pubsub_conflated_max_pending_bytes;
    size_t total_cap = (size_t)server.pubsub_conflated_max_total_pending_bytes;
    if (client_cap != 0 && new_bytes > client_cap) return 1;
    if (total_cap != 0 && new_bytes > total_cap) return 1;
    return 0;
}

/* Pending key units that must be freed for the global key cap to hold again.
 * Delivered pattern entries have no payload and are bounded by the per-client
 * pattern cap; they are not pending keys and must not block other publishes. */
static size_t conflatedTotalKeyDeficit(int new_slot) {
    size_t cap = (size_t)server.pubsub_conflated_max_total_pending_keys;
    if (cap == 0) return 0;
    size_t used = (size_t)server.pubsub_conflated_pending + (size_t)new_slot;
    return used > cap ? used - cap : 0;
}

static int conflatedSubExcluded(conflatedSub *sub, conflatedSub **exclude, size_t exclude_count) {
    for (size_t i = 0; i < exclude_count; i++)
        if (exclude[i] == sub) return 1;
    return 0;
}

/* Sum what the first `limit` evictions can free: the client's parked values
 * (the oldest, outside the buckets) followed by the bucket heads in due order,
 * skipping `self` and the pattern victims already planned. Stored payload
 * bytes and pending slots; a pattern victim also frees its learned entry but
 * the global cap counts the pending slot once. */
static void conflatedOldestWindow(client *c, conflatedSub *self, conflatedSub **exclude, size_t exclude_count, size_t limit, size_t *bytes, size_t *slots) {
    ClientPubSubData *pd = c->pubsub_data;
    size_t seen = 0;
    *bytes = *slots = 0;

    for (conflatedSub *v = pd->conflated_parked_head; v && seen < limit; v = v->next) {
        if (v == self || conflatedSubExcluded(v, exclude, exclude_count)) continue;
        *bytes += conflatedPayloadBytes(v->payload);
        (*slots)++;
        seen++;
    }
    if (seen == limit) return;

    int buckets = 0;
    for (conflatedInterval *bi = pd->conflated_intervals; bi; bi = bi->next) buckets++;
    if (buckets == 0) return;
    conflatedSub **cur = zmalloc(sizeof(*cur) * buckets);
    int i = 0;
    for (conflatedInterval *bi = pd->conflated_intervals; bi; bi = bi->next) cur[i++] = bi->head;
    while (seen < limit) {
        int best = -1;
        for (i = 0; i < buckets; i++) {
            if (cur[i] && (best < 0 || cur[i]->due < cur[best]->due)) best = i;
        }
        if (best < 0) break;
        conflatedSub *v = cur[best];
        cur[best] = v->next;
        if (v == self || conflatedSubExcluded(v, exclude, exclude_count)) continue;
        *bytes += conflatedPayloadBytes(v->payload);
        (*slots)++;
        seen++;
    }
    zfree(cur);
}

/* Plan the pattern-cap victims and the remaining byte/key victims against the
 * same 16-eviction budget. Pattern entries have no payload in the null queue,
 * so they cannot fix a byte deficit; the caller must reject before deleting
 * anything when the combined plan cannot fit. */
static int conflatedPlanPatternEvictions(client *c, size_t new_bytes, size_t old_bytes, int new_slot, int new_entry) {
    size_t key_cap = (size_t)server.pubsub_conflated_max_pending_keys;
    if (key_cap == 0) return 1;
    size_t entries = c->pubsub_data->conflated_pattern_entries + (size_t)new_entry;
    if (entries <= key_cap) return 1;
    size_t pattern_need = entries - key_cap;
    if (pattern_need > 16) return 0;

    ClientPubSubData *pd = c->pubsub_data;
    conflatedSub *exclude[16];
    size_t excluded = 0;

    for (conflatedSub *v = pd->conflated_null_head; v && excluded < pattern_need; v = v->next)
        exclude[excluded++] = v;

    while (excluded < pattern_need) {
        conflatedSub *best = NULL;
        for (conflatedSub *v = pd->conflated_parked_head; v; v = v->next) {
            if (v->kind == CONFLATED_KIND_PATTERN && !conflatedSubExcluded(v, exclude, excluded)) {
                best = v;
                break;
            }
        }
        if (best == NULL) {
            for (conflatedInterval *bi = pd->conflated_intervals; bi; bi = bi->next) {
                if (!bi->pattern_only) continue;
                for (conflatedSub *v = bi->head; v; v = v->next) {
                    if (conflatedSubExcluded(v, exclude, excluded)) continue;
                    if (best == NULL || v->due < best->due) best = v;
                    break;
                }
            }
        }
        if (best == NULL) return 0;
        exclude[excluded++] = best;
    }

    size_t freed_bytes = 0;
    size_t freed_slots = 0;
    for (size_t i = 0; i < excluded; i++) {
        if (exclude[i]->payload == NULL) continue;
        freed_bytes += conflatedPayloadBytes(exclude[i]->payload);
        freed_slots++;
    }
    serverAssert(c->pubsub_data->conflated_pending_bytes >= old_bytes + freed_bytes);
    serverAssert(server.pubsub_conflated_pending_bytes >= old_bytes + freed_bytes);
    serverAssert(server.pubsub_conflated_pending >= freed_slots);

    size_t client_bytes = c->pubsub_data->conflated_pending_bytes - old_bytes - freed_bytes;
    size_t total_bytes = server.pubsub_conflated_pending_bytes - old_bytes - freed_bytes;
    size_t pending = server.pubsub_conflated_pending - freed_slots;

    size_t client_cap = (size_t)server.pubsub_conflated_max_pending_bytes;
    size_t total_cap = (size_t)server.pubsub_conflated_max_total_pending_bytes;
    size_t total_key_cap = (size_t)server.pubsub_conflated_max_total_pending_keys;
    size_t key_need = 0;
    if (total_key_cap != 0 && pending + (size_t)new_slot > total_key_cap)
        key_need = pending + (size_t)new_slot - total_key_cap;

    size_t byte_need = 0;
    if (client_cap != 0 && client_bytes + new_bytes > client_cap)
        byte_need = client_bytes + new_bytes - client_cap;
    if (total_cap != 0 && total_bytes + new_bytes > total_cap) {
        size_t d = total_bytes + new_bytes - total_cap;
        if (d > byte_need) byte_need = d;
    }
    if (byte_need != 0 || key_need != 0) {
        size_t bytes, slots;
        conflatedOldestWindow(c, NULL, exclude, excluded, 16 - excluded, &bytes, &slots);
        if (bytes < byte_need || slots < key_need) return 0;
    }
    return 1;
}

/* Whether the evictions drop_oldest is allowed to perform can satisfy the byte
 * caps and the global key cap at the same time. Both are repaired by the same
 * victims, so checking each axis over the same window before the first
 * eviction keeps an impossible admission from destroying live values and then
 * being dropped anyway. The per-client pattern cap is repaired on its own
 * pattern victims and is not part of this window. */
static int conflatedWindowCanFit(client *c, size_t new_bytes, size_t old_bytes, int new_slot, conflatedSub *self) {
    size_t byte_need = conflatedByteCapDeficit(c, new_bytes, old_bytes);
    size_t key_need = conflatedTotalKeyDeficit(new_slot);
    size_t bytes, slots;
    conflatedOldestWindow(c, self, NULL, 0, 16, &bytes, &slots);
    if (bytes < byte_need) return 0;
    if (slots < key_need) return 0;
    return 1;
}

/* Reserve capacity before storing a value. `new_bytes` is the complete new
 * payload; the old payload of `self` is recomputed on every attempt because a
 * drop_oldest eviction may clear the very slot being updated. `self` is NULL
 * for a brand-new pattern entry. */
static int conflatedReserve(client *c, size_t new_bytes, int new_entry, int protect_pattern, conflatedSub *self) {
    /* The benchmark and many deployments run without caps; skip all accounting
     * branches when there is no limit to enforce. */
    if (server.pubsub_conflated_max_pending_bytes == 0 &&
        server.pubsub_conflated_max_total_pending_bytes == 0 &&
        server.pubsub_conflated_max_pending_keys == 0 &&
        server.pubsub_conflated_max_total_pending_keys == 0)
        return 1;
    if (conflatedPayloadExceedsCaps(new_bytes)) return 0;

    if (new_entry && conflatedPatternKeyCapExceeded(c, new_entry) &&
        server.pubsub_conflated_overflow_policy == PUBSUB_CONFLATED_DROP_OLDEST) {
        size_t old_bytes = self ? conflatedPayloadBytes(self->payload) : 0;
        int new_slot = self ? (self->payload == NULL) : 1;
        if (!conflatedPlanPatternEvictions(c, new_bytes, old_bytes, new_slot, new_entry))
            return 0;
    }

    for (int attempt = 0;; attempt++) {
        size_t old_bytes = self ? conflatedPayloadBytes(self->payload) : 0;
        int new_slot = self ? (self->payload == NULL) : 1;
        if (!conflatedCapsExceeded(c, new_bytes, old_bytes, new_slot, new_entry)) return 1;
        /* Sixteen evictions are the hard limit. Check capacity once more after
         * the sixteenth before refusing the reservation. */
        if (attempt >= 16) return 0;

        /* Repair the per-client pattern cap before the byte branch. A byte
         * eviction may destroy exact/shard values without reducing the pattern
         * entry count, and could use the whole attempt budget before the cap
         * is retried. Evicting a pattern entry first also frees its payload,
         * so it can satisfy part of the byte deficit. */
        if (new_entry && conflatedPatternKeyCapExceeded(c, new_entry) &&
            conflatedEvictNullPatternEntry(c))
            continue;
        if (new_entry && conflatedPatternKeyCapExceeded(c, new_entry)) {
            if (server.pubsub_conflated_overflow_policy == PUBSUB_CONFLATED_DROP_NEWEST) return 0;
            if (!conflatedEvictOldestPattern(c, protect_pattern, self)) return 0;
            continue;
        }

        size_t byte_deficit = conflatedByteCapDeficit(c, new_bytes, old_bytes);
        if (byte_deficit != 0) {
            if (server.pubsub_conflated_overflow_policy == PUBSUB_CONFLATED_DROP_NEWEST) return 0;
            /* Before destroying anything, verify that the eviction window can
             * free the needed bytes and still satisfy the global key cap. */
            if (!conflatedWindowCanFit(c, new_bytes, old_bytes, new_slot, self)) return 0;
            if (!conflatedEvictOldest(c, protect_pattern, self)) return 0;
            continue;
        }

        /* Global pending key cap. A per-client pattern-entry cap was already
         * repaired above, so the remaining victims are interchangeable. */
        if (server.pubsub_conflated_overflow_policy == PUBSUB_CONFLATED_DROP_NEWEST) return 0;
        if (!conflatedWindowCanFit(c, new_bytes, old_bytes, new_slot, self)) return 0;
        if (!conflatedEvictOldest(c, protect_pattern, self)) return 0;
    }
    return 0;
}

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
void addReplyPubsubUnsubscribed(client *c, robj *channel, pubsubtype type) {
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
    addReplyLongLong(c, type.subscriptionCount(c));
    if (!old_flags.pushing) c->flag.pushing = 0;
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
void addReplyPubsubPatUnsubscribed(client *c, robj *pattern) {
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
    addReplyLongLong(c, clientSubscriptionsCount(c));
    if (!old_flags.pushing) c->flag.pushing = 0;
}

/*-----------------------------------------------------------------------------
 * Pubsub low level API
 *----------------------------------------------------------------------------*/

/* Return the number of pubsub channels + patterns is handled. */
int serverPubsubSubscriptionCount(void) {
    return kvstoreSize(server.pubsub_channels) + dictSize(server.pubsub_patterns) +
           dictSize(server.pubsub_conflated_channels) + dictSize(server.pubsub_conflated_patterns);
}

/* Return the number of pubsub shard level channels is handled. */
int serverPubsubShardSubscriptionCount(void) {
    return kvstoreSize(server.pubsubshard_channels) + kvstoreSize(server.pubsub_conflated_shard_channels);
}

/* Return the number of channels + patterns a client is subscribed to. */
int clientSubscriptionsCount(client *c) {
    return hashtableSize(c->pubsub_data->pubsub_channels) + hashtableSize(c->pubsub_data->pubsub_patterns) +
           hashtableSize(c->pubsub_data->conflated_channels) + hashtableSize(c->pubsub_data->conflated_patterns);
}

/* Return the number of shard level channels a client is subscribed to. */
int clientShardSubscriptionsCount(client *c) {
    return hashtableSize(c->pubsub_data->pubsubshard_channels) +
           hashtableSize(c->pubsub_data->conflated_shard_channels);
}

hashtable *getClientPubSubChannels(client *c) {
    return c->pubsub_data->pubsub_channels;
}

hashtable *getClientPubSubShardChannels(client *c) {
    return c->pubsub_data->pubsubshard_channels;
}

/* State for the resumable conflated defrag walk. The client list is snapshotted
 * by ID so a disconnect between stage calls cannot leave a dangling pointer. */
typedef struct {
    int initialized;
    int phase; /* 0 server exact, 1 server patterns, 2 clients, 3 done */
    size_t cursor;
    uint64_t *client_ids;
    size_t client_count;
    size_t client_pos;
    int client_phase; /* 0 exact, 1 shard, 2 patterns */
    size_t client_cursor;
    int client_started;
    /* Snapshot construction is resumable. The node cursor is only used while
     * the list generation is unchanged. */
    int snapshot_done;
    int snapshot_restarts;
    size_t snapshot_index;
    uint64_t snapshot_generation;
    listIter snapshot_iter;
} conflatedDefragState;

static conflatedDefragState conflated_defrag;

void pubsubDefragConflatedReset(void) {
    if (conflated_defrag.client_ids) zfree(conflated_defrag.client_ids);
    memset(&conflated_defrag, 0, sizeof(conflated_defrag));
}

/* Copy client IDs within the remaining time slice. A list mutation invalidates
 * the saved node cursor, so restart from the new generation. IDs keep the later
 * phases safe from clients that disconnect between slices. */
static void conflatedDefragSnapshotComplete(void) {
    conflated_defrag.client_count = conflated_defrag.snapshot_index;
    conflated_defrag.snapshot_done = 1;
    conflated_defrag.phase = 0;
    conflated_defrag.cursor = 0;
    conflated_defrag.client_pos = 0;
    conflated_defrag.client_phase = 0;
    conflated_defrag.client_cursor = 0;
    conflated_defrag.client_started = 0;
}

static int conflatedDefragSnapshotStep(monotime endtime) {
    uint64_t generation = server.pubsub_conflated_clients_generation;
    if (conflated_defrag.client_ids != NULL && conflated_defrag.snapshot_generation != generation) {
        if (++conflated_defrag.snapshot_restarts > 3) {
            /* Churn is restarting the scan on every slice. Keep the IDs
             * collected so far and leave the rest for a later defrag cycle,
             * so this stage (and the ones after it) still makes progress. */
            conflatedDefragSnapshotComplete();
            return 1;
        }
        zfree(conflated_defrag.client_ids);
        conflated_defrag.client_ids = NULL;
    }
    if (conflated_defrag.client_ids == NULL) {
        size_t count = listLength(server.pubsub_conflated_clients);
        conflated_defrag.client_ids = count ? zmalloc(sizeof(uint64_t) * count) : NULL;
        conflated_defrag.client_count = count;
        conflated_defrag.snapshot_index = 0;
        conflated_defrag.snapshot_generation = generation;
        conflated_defrag.initialized = 1;
        listRewind(server.pubsub_conflated_clients, &conflated_defrag.snapshot_iter);
    }
    while (conflated_defrag.snapshot_index < conflated_defrag.client_count &&
           getMonotonicUs() < endtime) {
        listNode *ln = listNext(&conflated_defrag.snapshot_iter);
        if (ln == NULL) {
            /* The list shrank without a generation change; rebuild next call. */
            if (conflated_defrag.client_ids) zfree(conflated_defrag.client_ids);
            conflated_defrag.client_ids = NULL;
            conflated_defrag.client_count = 0;
            conflated_defrag.snapshot_index = 0;
            return 0;
        }
        conflated_defrag.client_ids[conflated_defrag.snapshot_index++] = ((client *)listNodeValue(ln))->id;
    }
    if (conflated_defrag.snapshot_index == conflated_defrag.client_count) {
        conflatedDefragSnapshotComplete();
        return 1;
    }
    return 0;
}

/* Relocating a table copies its bucket array in one allocation. Skip large
 * tables so a single callback cannot overrun the defrag time slice; they get
 * another chance in a later cycle. */
#define CONFLATED_DEFRAG_MAX_TABLE_BUCKETS 4096
static hashtable *conflatedDefragTables(hashtable *ht) {
    if (ht == NULL || hashtableBuckets(ht) > CONFLATED_DEFRAG_MAX_TABLE_BUCKETS) return NULL;
    return hashtableDefragTables(ht, activeDefragAlloc);
}

/* Server-index callbacks. The dict entry stays in place; only the key SDS and
 * the nested client table are relocated. */
static void conflatedDefragServerExactCb(void *privdata, void *entry) {
    UNUSED(privdata);
    dictEntry *de = entry;
    defragStringObjectSds(dictGetKey(de));
    hashtable *new_ht = conflatedDefragTables(dictGetVal(de));
    if (new_ht) dictSetVal(server.pubsub_conflated_channels, de, new_ht);
    server.stat_active_defrag_scanned++;
}

static void conflatedDefragServerPatternCb(void *privdata, void *entry) {
    UNUSED(privdata);
    dictEntry *de = entry;
    defragStringObjectSds(dictGetKey(de));
    hashtable *new_ht = conflatedDefragTables(dictGetVal(de));
    if (new_ht) dictSetVal(server.pubsub_conflated_patterns, de, new_ht);
    server.stat_active_defrag_scanned++;
}

/* Update the queue links after active defrag moved a subscription struct. The
 * copy already carries the same prev/next pointers and queue bits; this
 * function only points the neighbours and the queue heads at the new address. */
static void conflatedRelinkSub(conflatedSub *sub) {
    client *c = conflatedSubClient(sub);
    serverAssert(c != NULL && c->pubsub_data != NULL);
    ClientPubSubData *pd = c->pubsub_data;

    if (sub->queue & CONFLATED_QUEUE_PENDING) {
        conflatedInterval *bi = conflatedLocalBucketForSub(sub);
        serverAssert(bi != NULL);
        if (sub->prev)
            sub->prev->next = sub;
        else
            bi->head = sub;
        if (sub->next)
            sub->next->prev = sub;
        else
            bi->tail = sub;
    } else if (sub->queue & CONFLATED_QUEUE_NULL) {
        if (sub->prev)
            sub->prev->next = sub;
        else
            pd->conflated_null_head = sub;
        if (sub->next)
            sub->next->prev = sub;
        else
            pd->conflated_null_tail = sub;
    } else if (sub->queue & CONFLATED_QUEUE_BACKPRESSURE) {
        /* Parked slots are in the client parked list (prev/next). The client
         * itself is on the server's parked-client list; that pointer is stable
         * because only slots move during defrag. */
        if (sub->prev)
            sub->prev->next = sub;
        else
            pd->conflated_parked_head = sub;
        if (sub->next)
            sub->next->prev = sub;
        else
            pd->conflated_parked_tail = sub;
    }
    if (sub->queue & CONFLATED_QUEUE_GLOBAL) {
        conflatedInterval *bi = sub->gbi;
        serverAssert(bi != NULL && bi->interval_ms == (int32_t)sub->interval_ms);
        if (sub->gprev)
            sub->gprev->gnext = sub;
        else
            bi->head = sub;
        if (sub->gnext)
            sub->gnext->gprev = sub;
        else
            bi->tail = sub;
    }
}

/* Client-table callbacks. Pattern nested channel entries are intentionally not
 * walked here; the pattern table buckets and pattern structs are compacted, but
 * a million nested channels must not create an unbounded pause. */
static void conflatedDefragClientExactCb(void *privdata, void *entry) {
    client *c = privdata;
    dictEntry *de = entry;
    defragStringObjectSds(dictGetKey(de));
    conflatedSub *sub = dictGetVal(de);
    defragStringObjectSds(sub->payload);
    conflatedSub *new_sub = activeDefragAlloc(sub);
    if (new_sub) {
        dictSetVal(c->pubsub_data->conflated_channels, de, new_sub);
        sub = new_sub;
        conflatedRelinkSub(sub);
    }
    sub->channel = dictGetKey(de);
    server.stat_active_defrag_scanned++;
}

static void conflatedDefragClientShardCb(void *privdata, void *entry) {
    client *c = privdata;
    dictEntry *de = entry;
    defragStringObjectSds(dictGetKey(de));
    conflatedSub *sub = dictGetVal(de);
    defragStringObjectSds(sub->payload);
    conflatedSub *new_sub = activeDefragAlloc(sub);
    if (new_sub) {
        dictSetVal(c->pubsub_data->conflated_shard_channels, de, new_sub);
        sub = new_sub;
        conflatedRelinkSub(sub);
    }
    sub->channel = dictGetKey(de);
    server.stat_active_defrag_scanned++;
}

static void conflatedDefragClientPatternCb(void *privdata, void *entry) {
    UNUSED(privdata);
    dictEntry *de = entry;
    defragStringObjectSds(dictGetKey(de));
    /* The nested conflatedSub entries hold a back-pointer to ps. Since their
     * entries are not walked here, ps itself must not move. */
    conflatedPatternSub *ps = dictGetVal(de);
    hashtable *new_ht = conflatedDefragTables(ps->channels);
    if (new_ht) ps->channels = new_ht;
    server.stat_active_defrag_scanned++;
}

/* One bounded step of the conflated defrag walk. Returns 1 when the whole
 * snapshot has been visited, 0 when the time budget expired. */
int pubsubDefragConflatedStep(monotime endtime) {
    /* No conflated subscription exists: every client index is a mirror of one
     * of these three, so there is nothing to walk and the O(clients) snapshot
     * must not be taken (a server with 100k plain clients pays nothing here).
     * A previous walk may have stopped mid-snapshot if every subscription
     * disappeared, so release it before completing. */
    if (dictSize(server.pubsub_conflated_channels) == 0 &&
        dictSize(server.pubsub_conflated_patterns) == 0 &&
        kvstoreSize(server.pubsub_conflated_shard_channels) == 0) {
        if (conflated_defrag.initialized) pubsubDefragConflatedReset();
        return 1;
    }
    if (getMonotonicUs() >= endtime) return 0;
    if (!conflated_defrag.snapshot_done && !conflatedDefragSnapshotStep(endtime)) return 0;

    while (getMonotonicUs() < endtime) {
        if (conflated_defrag.phase == 0) {
            if (conflated_defrag.cursor == 0) {
                hashtable *new_ht = conflatedDefragTables(server.pubsub_conflated_channels);
                if (new_ht) server.pubsub_conflated_channels = new_ht;
            }
            conflated_defrag.cursor = hashtableScanDefrag(server.pubsub_conflated_channels,
                                                          conflated_defrag.cursor,
                                                          conflatedDefragServerExactCb,
                                                          NULL, activeDefragAlloc, 0);
            if (conflated_defrag.cursor == 0) conflated_defrag.phase = 1;
            continue;
        }
        if (conflated_defrag.phase == 1) {
            if (conflated_defrag.cursor == 0) {
                hashtable *new_ht = conflatedDefragTables(server.pubsub_conflated_patterns);
                if (new_ht) server.pubsub_conflated_patterns = new_ht;
            }
            conflated_defrag.cursor = hashtableScanDefrag(server.pubsub_conflated_patterns,
                                                          conflated_defrag.cursor,
                                                          conflatedDefragServerPatternCb,
                                                          NULL, activeDefragAlloc, 0);
            if (conflated_defrag.cursor == 0) conflated_defrag.phase = 2;
            continue;
        }
        if (conflated_defrag.phase == 2) {
            if (conflated_defrag.client_pos >= conflated_defrag.client_count) {
                conflated_defrag.phase = 3;
                server.pubsub_conflated_defrag_runs++;
                return 1;
            }
            uint64_t id = conflated_defrag.client_ids[conflated_defrag.client_pos];
            client *c = lookupClientByID(id);
            if (c == NULL || c->pubsub_data == NULL) {
                conflated_defrag.client_pos++;
                conflated_defrag.client_phase = 0;
                conflated_defrag.client_cursor = 0;
                conflated_defrag.client_started = 0;
                continue;
            }
            if (!conflated_defrag.client_started) {
                conflated_defrag.client_started = 1;
                server.pubsub_conflated_defrag_scanned++;
            }
            if (conflated_defrag.client_phase == 0) {
                if (conflated_defrag.client_cursor == 0) {
                    hashtable *new_ht = conflatedDefragTables(c->pubsub_data->conflated_channels);
                    if (new_ht) c->pubsub_data->conflated_channels = new_ht;
                }
                conflated_defrag.client_cursor = hashtableScanDefrag(c->pubsub_data->conflated_channels,
                                                                     conflated_defrag.client_cursor,
                                                                     conflatedDefragClientExactCb, c,
                                                                     activeDefragAlloc, 0);
                if (conflated_defrag.client_cursor == 0) conflated_defrag.client_phase = 1;
                continue;
            }
            if (conflated_defrag.client_phase == 1) {
                if (conflated_defrag.client_cursor == 0) {
                    hashtable *new_ht = conflatedDefragTables(c->pubsub_data->conflated_shard_channels);
                    if (new_ht) c->pubsub_data->conflated_shard_channels = new_ht;
                }
                conflated_defrag.client_cursor = hashtableScanDefrag(c->pubsub_data->conflated_shard_channels,
                                                                     conflated_defrag.client_cursor,
                                                                     conflatedDefragClientShardCb, c,
                                                                     activeDefragAlloc, 0);
                if (conflated_defrag.client_cursor == 0) conflated_defrag.client_phase = 2;
                continue;
            }
            if (conflated_defrag.client_phase == 2) {
                if (conflated_defrag.client_cursor == 0) {
                    hashtable *new_ht = conflatedDefragTables(c->pubsub_data->conflated_patterns);
                    if (new_ht) c->pubsub_data->conflated_patterns = new_ht;
                }
                conflated_defrag.client_cursor = hashtableScanDefrag(c->pubsub_data->conflated_patterns,
                                                                     conflated_defrag.client_cursor,
                                                                     conflatedDefragClientPatternCb, c,
                                                                     activeDefragAlloc, 0);
                if (conflated_defrag.client_cursor == 0) {
                    conflated_defrag.client_pos++;
                    conflated_defrag.client_phase = 0;
                    conflated_defrag.client_cursor = 0;
                    conflated_defrag.client_started = 0;
                }
                continue;
            }
        }
        return 1;
    }
    return 0;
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

void initClientPubSubData(client *c) {
    if (c->pubsub_data) return;
    c->pubsub_data = zmalloc(sizeof(ClientPubSubData));
    c->pubsub_data->pubsub_channels = hashtableCreate(&objectHashtableType);
    c->pubsub_data->pubsub_patterns = hashtableCreate(&objectHashtableType);
    c->pubsub_data->pubsubshard_channels = hashtableCreate(&objectHashtableType);
    c->pubsub_data->conflated_channels = hashtableCreate(&conflatedSubDictType);
    c->pubsub_data->conflated_patterns = dictCreate(&conflatedPatternSubDictType);
    c->pubsub_data->conflated_shard_channels = hashtableCreate(&conflatedSubDictType);
    c->pubsub_data->conflated_pending_bytes = 0;
    c->pubsub_data->conflated_pending_slots = 0;
    c->pubsub_data->conflated_pattern_entries = 0;
    c->pubsub_data->conflated_overhead_mem = 0;
    c->pubsub_data->conflated_intervals = NULL;
    c->pubsub_data->conflated_last_interval = NULL;
    c->pubsub_data->conflated_last_pattern_interval = NULL;
    c->pubsub_data->conflated_interval_index = NULL;
    c->pubsub_data->conflated_interval_count = 0;
    c->pubsub_data->conflated_interval_cap = 0;
    c->pubsub_data->conflated_null_head = NULL;
    c->pubsub_data->conflated_null_tail = NULL;
    c->pubsub_data->conflated_parked_head = NULL;
    c->pubsub_data->conflated_parked_tail = NULL;
    c->pubsub_data->conflated_parked_heap_idx = SIZE_MAX;
    c->pubsub_data->conflated_parked_when = 0;
    c->pubsub_data->conflated_parked_min_interval = 0;
    c->pubsub_data->conflated_parked_min_count = 0;
    c->pubsub_data->conflated_parked_intervals = NULL;
    c->pubsub_data->conflated_parked_index_mem = 0;
    c->pubsub_data->conflated_gate_bytes = 0;
    c->pubsub_data->conflated_gate_tick = 0;
    c->pubsub_data->conflated_clients_node = NULL;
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
    pubsubUnsubscribeAllConflatedChannels(c, 0);
    pubsubUnsubscribeAllConflatedPatterns(c, 0);
    pubsubUnsubscribeAllConflatedShardChannels(c, 0);
    unmarkClientAsPubSub(c);
    if (c->pubsub_data->conflated_interval_index) {
        conflatedAccountMemory(c, zmalloc_size(c->pubsub_data->conflated_interval_index), 0);
        zfree(c->pubsub_data->conflated_interval_index);
        c->pubsub_data->conflated_interval_index = NULL;
    }
    serverAssert(c->pubsub_data->conflated_pending_bytes == 0);
    serverAssert(c->pubsub_data->conflated_pending_slots == 0);
    serverAssert(c->pubsub_data->conflated_pattern_entries == 0);
    serverAssert(c->pubsub_data->conflated_overhead_mem == 0);
    serverAssert(c->pubsub_data->conflated_intervals == NULL);
    serverAssert(c->pubsub_data->conflated_last_interval == NULL);
    serverAssert(c->pubsub_data->conflated_last_pattern_interval == NULL);
    serverAssert(c->pubsub_data->conflated_null_head == NULL);
    serverAssert(c->pubsub_data->conflated_null_tail == NULL);
    serverAssert(c->pubsub_data->conflated_parked_head == NULL);
    serverAssert(c->pubsub_data->conflated_parked_tail == NULL);
    serverAssert(c->pubsub_data->conflated_parked_heap_idx == SIZE_MAX);
    serverAssert(c->pubsub_data->conflated_parked_when == 0);
    serverAssert(c->pubsub_data->conflated_parked_min_interval == 0);
    serverAssert(c->pubsub_data->conflated_parked_min_count == 0);
    if (c->pubsub_data->conflated_parked_intervals) {
        serverAssert(raxSize(c->pubsub_data->conflated_parked_intervals) == 0);
        raxFree(c->pubsub_data->conflated_parked_intervals);
        c->pubsub_data->conflated_parked_intervals = NULL;
    }
    serverAssert(c->pubsub_data->conflated_clients_node == NULL);
    hashtableRelease(c->pubsub_data->pubsub_channels);
    c->pubsub_data->pubsub_channels = NULL;
    hashtableRelease(c->pubsub_data->pubsub_patterns);
    c->pubsub_data->pubsub_patterns = NULL;
    hashtableRelease(c->pubsub_data->pubsubshard_channels);
    c->pubsub_data->pubsubshard_channels = NULL;
    hashtableRelease(c->pubsub_data->conflated_channels);
    c->pubsub_data->conflated_channels = NULL;
    hashtableRelease(c->pubsub_data->conflated_patterns);
    c->pubsub_data->conflated_patterns = NULL;
    hashtableRelease(c->pubsub_data->conflated_shard_channels);
    c->pubsub_data->conflated_shard_channels = NULL;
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

    /* A channel lives in one subscription index. Switching between the stock
     * and conflated forms (for example after a conflated-pubsub-auto change
     * followed by re-SUBSCRIBE) must not leave both, or PUBLISH would deliver
     * the same value twice. */
    if (type.shard) {
        if (dictFind(c->pubsub_data->conflated_shard_channels, channel)) {
            pubsubUnsubscribeConflatedShardChannel(c, channel, 0);
        }
    } else if (dictFind(c->pubsub_data->conflated_channels, channel)) {
        pubsubUnsubscribeConflatedChannel(c, channel, 0);
    }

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
            slot = keyHashSlot(objectGetVal(channel), (int)sdslen(objectGetVal(channel)));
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

/* Remove all conflated shard subscriptions in a slot. Mirrors the stock
 * pubsubShardUnsubscribeAllChannelsInSlot, but for the conflated index. */
void pubsubConflatedShardUnsubscribeAllChannelsInSlot(unsigned int slot) {
    if (!kvstoreHashtableSize(server.pubsub_conflated_shard_channels, slot)) return;

    kvstoreHashtableIterator *kvs_di =
        kvstoreGetHashtableIterator(server.pubsub_conflated_shard_channels, slot, HASHTABLE_ITER_SAFE);
    void *element;
    while (kvstoreHashtableIteratorNext(kvs_di, &element)) {
        hashtable *clients = element;
        robj *channel = *(robj **)hashtableMetadata(clients);
        hashtableIterator client_iter;
        hashtableInitIterator(&client_iter, clients, 0);
        void *next_client;
        while (hashtableNext(&client_iter, &next_client)) {
            client *c = next_client;
            conflatedSub *sub = dictFetchValue(c->pubsub_data->conflated_shard_channels, channel);
            if (sub != NULL) conflatedClearPayload(c, sub);
            if (dictDelete(c->pubsub_data->conflated_shard_channels, channel) == DICT_OK) {
                server.pubsub_conflated_shard_subscriptions--;
                addReplyPubsubUnsubscribed(c, channel, pubSubShardType);
                if (clientTotalPubSubSubscriptionCount(c) == 0) unmarkClientAsPubSub(c);
            }
            conflatedClientUntrack(c);
        }
        hashtableCleanupIterator(&client_iter);
        kvstoreHashtableDelete(server.pubsub_conflated_shard_channels, slot, channel);
    }
    kvstoreReleaseHashtableIterator(kvs_di);
}

/* Subscribe a client to a pattern. Returns true if the operation succeeded,
 * or false if the client was already subscribed to that pattern. */
bool pubsubSubscribePattern(client *c, robj *pattern) {
    if (!c->pubsub_data) initClientPubSubData(c);

    /* Keep one index per pattern; see pubsubSubscribeChannel. */
    if (dictFind(c->pubsub_data->conflated_patterns, pattern)) {
        pubsubUnsubscribeConflatedPattern(c, pattern, 0);
    }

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
    if (notify) addReplyPubsubPatUnsubscribed(c, pattern);
    decrRefCount(pattern);
    return pattern_deleted;
}

/* Subscribe a client to a channel with conflation. The subscription lives in
 * the same client-side index shape as a plain one; only delivery differs. */
int pubsubSubscribeConflatedChannel(client *c, robj *channel, long long interval_ms) {
    if (interval_ms <= 0) {
        addReplyError(c, "CSUBSCRIBE is disabled: set conflated-pubsub-interval-ms to a positive value");
        return 0;
    }
    if (!c->pubsub_data) initClientPubSubData(c);

    /* The explicit conflated command also wins over an existing stock
     * subscription; otherwise both indexes would deliver the same value. */
    void *found = NULL;
    if (hashtableFind(c->pubsub_data->pubsub_channels, channel, &found)) {
        pubsubUnsubscribeChannel(c, channel, 0, pubSubType);
    }

    int added = 0;
    conflatedSub *sub = dictFetchValue(c->pubsub_data->conflated_channels, channel);
    if (sub == NULL) {
        sub = conflatedSubCreate(c, interval_ms, CONFLATED_KIND_EXACT);
        sub->channel = channel;
        conflatedAccountMemory(c, getStringObjectMemory(channel), 1);
        serverAssert(dictAdd(c->pubsub_data->conflated_channels, channel, sub) == DICT_OK);
        incrRefCount(channel);

        dictEntry *de = dictFind(server.pubsub_conflated_channels, channel);
        hashtable *clients;
        if (de == NULL) {
            clients = hashtableCreate(&clientHashtableType);
            serverAssert(dictAdd(server.pubsub_conflated_channels, channel, clients) == DICT_OK);
            incrRefCount(channel);
        } else {
            clients = dictGetVal(de);
        }
        serverAssert(hashtableAdd(clients, c));
        server.pubsub_conflated_subscriptions++;
        added = 1;
    }
    conflatedClientTrack(c);
    /* A regular "subscribe" frame: existing Pub/Sub decoders keep working. */
    addReplyPubsubSubscribed(c, channel, pubSubType);
    return added;
}

/* Unsubscribe a client from a conflated channel. Returns 1 when the
 * subscription existed, 0 otherwise. Mirrors pubsubUnsubscribeChannel. */
int pubsubUnsubscribeConflatedChannel(client *c, robj *channel, int notify) {
    if (!c->pubsub_data) initClientPubSubData(c);

    int deleted = 0;
    conflatedSub *sub = dictFetchValue(c->pubsub_data->conflated_channels, channel);
    if (sub != NULL) conflatedClearPayload(c, sub);
    incrRefCount(channel); /* dictDelete may drop the last ref to the key. */
    if (dictDelete(c->pubsub_data->conflated_channels, channel) == DICT_OK) {
        deleted = 1;
        dictEntry *de = dictFind(server.pubsub_conflated_channels, channel);
        serverAssert(de != NULL);
        hashtable *clients = dictGetVal(de);
        serverAssert(hashtableDelete(clients, c));
        if (hashtableSize(clients) == 0) dictDelete(server.pubsub_conflated_channels, channel);
        server.pubsub_conflated_subscriptions--;
    }
    conflatedClientUntrack(c);
    if (notify) addReplyPubsubUnsubscribed(c, channel, pubSubType);
    decrRefCount(channel);
    return deleted;
}

/* Unsubscribe from all conflated channels. Returns the number removed. */
int pubsubUnsubscribeAllConflatedChannels(client *c, int notify) {
    if (!c->pubsub_data) {
        if (notify) {
            initClientPubSubData(c);
            addReplyPubsubUnsubscribed(c, NULL, pubSubType);
        }
        return 0;
    }

    int count = 0;
    dictIterator *di = dictGetSafeIterator(c->pubsub_data->conflated_channels);
    dictEntry *de;
    while ((de = dictNext(di)) != NULL) {
        count += pubsubUnsubscribeConflatedChannel(c, dictGetKey(de), notify);
    }
    dictReleaseIterator(di);

    if (notify && count == 0) addReplyPubsubUnsubscribed(c, NULL, pubSubType);
    return count;
}

/* Subscribe a client to a pattern with conflation. Each matching concrete
 * channel gets its own latest-value slot, so `feed:*` delivers the last value
 * of every feed channel independently. */
int pubsubSubscribeConflatedPattern(client *c, robj *pattern, long long interval_ms) {
    if (interval_ms <= 0) {
        addReplyError(c, "CPSUBSCRIBE is disabled: set conflated-pubsub-interval-ms to a positive value");
        return 0;
    }
    if (!c->pubsub_data) initClientPubSubData(c);

    /* Keep one index per pattern; see pubsubSubscribeChannel. */
    void *found = NULL;
    if (hashtableFind(c->pubsub_data->pubsub_patterns, pattern, &found)) {
        pubsubUnsubscribePattern(c, pattern, 0);
    }

    int added = 0;
    conflatedPatternSub *ps = dictFetchValue(c->pubsub_data->conflated_patterns, pattern);
    if (ps == NULL) {
        ps = conflatedPatternSubCreate(c, interval_ms);
        conflatedAccountMemory(c, getStringObjectMemory(pattern), 1);
        serverAssert(dictAdd(c->pubsub_data->conflated_patterns, pattern, ps) == DICT_OK);
        incrRefCount(pattern);

        dictEntry *de = dictFind(server.pubsub_conflated_patterns, pattern);
        hashtable *clients;
        if (de == NULL) {
            clients = hashtableCreate(&clientHashtableType);
            serverAssert(dictAdd(server.pubsub_conflated_patterns, pattern, clients) == DICT_OK);
            incrRefCount(pattern);
        } else {
            clients = dictGetVal(de);
        }
        serverAssert(hashtableAdd(clients, c));
        server.pubsub_conflated_subscriptions++;
        added = 1;
    }
    conflatedClientTrack(c);
    addReplyPubsubPatSubscribed(c, pattern);
    return added;
}

/* Unsubscribe a client from a conflated pattern. Returns 1 when the
 * subscription existed, 0 otherwise. */
int pubsubUnsubscribeConflatedPattern(client *c, robj *pattern, int notify) {
    if (!c->pubsub_data) initClientPubSubData(c);

    int deleted = 0;
    incrRefCount(pattern); /* dictDelete may drop the last ref to the key. */
    if (dictDelete(c->pubsub_data->conflated_patterns, pattern) == DICT_OK) {
        deleted = 1;
        dictEntry *de = dictFind(server.pubsub_conflated_patterns, pattern);
        serverAssert(de != NULL);
        hashtable *clients = dictGetVal(de);
        serverAssert(hashtableDelete(clients, c));
        if (hashtableSize(clients) == 0) dictDelete(server.pubsub_conflated_patterns, pattern);
        server.pubsub_conflated_subscriptions--;
    }
    conflatedClientUntrack(c);
    if (notify) addReplyPubsubPatUnsubscribed(c, pattern);
    decrRefCount(pattern);
    return deleted;
}

/* Unsubscribe from all conflated patterns. Returns the number removed. */
int pubsubUnsubscribeAllConflatedPatterns(client *c, int notify) {
    if (!c->pubsub_data) {
        if (notify) {
            initClientPubSubData(c);
            addReplyPubsubPatUnsubscribed(c, NULL);
        }
        return 0;
    }

    int count = 0;
    dictIterator *di = dictGetSafeIterator(c->pubsub_data->conflated_patterns);
    dictEntry *de;
    while ((de = dictNext(di)) != NULL) {
        count += pubsubUnsubscribeConflatedPattern(c, dictGetKey(de), notify);
    }
    dictReleaseIterator(di);

    if (notify && count == 0) addReplyPubsubPatUnsubscribed(c, NULL);
    return count;
}

/* Subscribe a client to a sharded channel with conflation. The server index is
 * slot-aware, like the stock sharded index, so cluster routing and slot
 * cleanup keep working. */
int pubsubSubscribeConflatedShardChannel(client *c, robj *channel, long long interval_ms) {
    if (interval_ms <= 0) {
        addReplyError(c, "CSSUBSCRIBE is disabled: set conflated-pubsub-interval-ms to a positive value");
        return 0;
    }
    if (!c->pubsub_data) initClientPubSubData(c);

    /* Keep one index per shard channel; see pubsubSubscribeChannel. */
    void *found_stock = NULL;
    if (hashtableFind(c->pubsub_data->pubsubshard_channels, channel, &found_stock)) {
        pubsubUnsubscribeChannel(c, channel, 0, pubSubShardType);
    }

    int added = 0;
    conflatedSub *sub = dictFetchValue(c->pubsub_data->conflated_shard_channels, channel);
    if (sub == NULL) {
        unsigned int slot = 0;
        if (server.cluster_enabled) slot = getCachedKeySlot(objectGetVal(channel));

        hashtablePosition pos;
        void *existing = NULL;
        hashtable *clients;
        if (!kvstoreHashtableFindPositionForInsert(server.pubsub_conflated_shard_channels, slot, channel, &pos,
                                                   &existing)) {
            clients = existing;
            channel = *(robj **)hashtableMetadata(clients);
        } else {
            clients = hashtableCreate(&clientHashtableType);
            *(robj **)hashtableMetadata(clients) = channel;
            incrRefCount(channel);
            kvstoreHashtableInsertAtPosition(server.pubsub_conflated_shard_channels, slot, clients, &pos);
        }

        sub = conflatedSubCreate(c, interval_ms, CONFLATED_KIND_SHARD);
        sub->channel = channel;
        conflatedAccountMemory(c, getStringObjectMemory(channel), 1);
        serverAssert(dictAdd(c->pubsub_data->conflated_shard_channels, channel, sub) == DICT_OK);
        incrRefCount(channel);
        serverAssert(hashtableAdd(clients, c));
        server.pubsub_conflated_shard_subscriptions++;
        added = 1;
    }
    conflatedClientTrack(c);
    addReplyPubsubSubscribed(c, channel, pubSubShardType);
    return added;
}

/* Unsubscribe a client from a conflated shard channel. */
int pubsubUnsubscribeConflatedShardChannel(client *c, robj *channel, int notify) {
    if (!c->pubsub_data) initClientPubSubData(c);

    int deleted = 0;
    conflatedSub *sub = dictFetchValue(c->pubsub_data->conflated_shard_channels, channel);
    if (sub != NULL) conflatedClearPayload(c, sub);
    incrRefCount(channel); /* dictDelete may drop the last ref to the key. */
    if (dictDelete(c->pubsub_data->conflated_shard_channels, channel) == DICT_OK) {
        deleted = 1;
        unsigned int slot = 0;
        if (server.cluster_enabled) slot = keyHashSlot(objectGetVal(channel), (int)sdslen(objectGetVal(channel)));
        void *found = NULL;
        kvstoreHashtableFind(server.pubsub_conflated_shard_channels, slot, channel, &found);
        serverAssert(found != NULL);
        hashtable *clients = found;
        serverAssert(hashtableDelete(clients, c));
        if (hashtableSize(clients) == 0) {
            kvstoreHashtableDelete(server.pubsub_conflated_shard_channels, slot, channel);
        }
        server.pubsub_conflated_shard_subscriptions--;
    }
    conflatedClientUntrack(c);
    if (notify) addReplyPubsubUnsubscribed(c, channel, pubSubShardType);
    decrRefCount(channel);
    return deleted;
}

/* Unsubscribe from all conflated shard channels. Returns the number removed. */
int pubsubUnsubscribeAllConflatedShardChannels(client *c, int notify) {
    if (!c->pubsub_data) {
        if (notify) {
            initClientPubSubData(c);
            addReplyPubsubUnsubscribed(c, NULL, pubSubShardType);
        }
        return 0;
    }

    int count = 0;
    dictIterator *di = dictGetSafeIterator(c->pubsub_data->conflated_shard_channels);
    dictEntry *de;
    while ((de = dictNext(di)) != NULL) {
        count += pubsubUnsubscribeConflatedShardChannel(c, dictGetKey(de), notify);
    }
    dictReleaseIterator(di);

    if (notify && count == 0) addReplyPubsubUnsubscribed(c, NULL, pubSubShardType);
    return count;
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
        /* Shard pubsub ignores patterns, but conflated shard subscribers still
         * accept the value and count as receivers. */
        if (kvstoreSize(server.pubsub_conflated_shard_channels) > 0) {
            receivers += pubsubPublishConflatedShardedChannel(channel, message, slot);
            conflatedRearmTimer();
        }
        return receivers;
    }

    /* A matching conflated subscriber accepted the value into its latest-value
     * slot, so it counts as a PUBLISH receiver even though delivery is
     * deferred. The size checks keep the no-conflation path to two compares. */
    if (dictSize(server.pubsub_conflated_channels) > 0) {
        receivers += pubsubPublishConflatedChannel(channel, message);
    }
    if (dictSize(server.pubsub_conflated_patterns) > 0) {
        robj *decoded = getDecodedObject(channel);
        receivers += pubsubPublishConflatedPatterns(decoded, message);
        decrRefCount(decoded);
    }
    conflatedRearmTimer();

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

/* Store `message` as the latest pending value of every conflated subscriber of
 * `channel`. Replacements keep the original due time, so the cadence is
 * periodic and does not slide with the arrival rate. */
int pubsubPublishConflatedChannel(robj *channel, robj *message) {
    if (server.pubsub_conflated_interval_ms <= 0) return 0;
    dictEntry *de = dictFind(server.pubsub_conflated_channels, channel);
    if (de == NULL) return 0;

    hashtable *clients = dictGetVal(de);
    int receivers = 0;
    mstime_t now = pubsubConflatedNow();
    hashtableIterator iter;
    hashtableInitIterator(&iter, clients, 0);
    void *entry;
    while (hashtableNext(&iter, &entry)) {
        client *c = entry;
        if (c->pubsub_data == NULL) continue;
        conflatedSub *sub = dictFetchValue(c->pubsub_data->conflated_channels, channel);
        if (sub == NULL) continue;
        size_t new_bytes = conflatedPayloadBytes(message);
        if (!conflatedReserve(c, new_bytes, 0, 0, sub)) {
            server.pubsub_conflated_dropped++;
            continue;
        }
        /* Reserve may have cleared this subscription's old payload. */
        int had_payload = sub->payload != NULL;
        size_t old_bytes = conflatedPayloadBytes(sub->payload);
        if (had_payload) {
            decrRefCount(sub->payload);
            conflatedAccountPayload(c, old_bytes, 0);
            server.pubsub_conflated_replaced++;
        } else {
            serverAssert(!(sub->queue & (CONFLATED_QUEUE_PENDING | CONFLATED_QUEUE_NULL)));
            sub->due = now + sub->interval_ms;
            conflatedLocalQueueInsertDue(sub);
            conflatedGlobalQueueInsert(sub);
        }
        sub->payload = message;
        incrRefCount(message);
        conflatedAccountPayload(c, new_bytes, 1);
        updateClientMemUsageAndBucket(c);
        receivers++;
    }
    hashtableCleanupIterator(&iter);
    return receivers;
}

/* Store `message` as the latest pending value of every conflated shard
 * subscriber of `channel`. `slot` is the channel's cluster slot, or -1 when
 * the cluster is disabled. */
int pubsubPublishConflatedShardedChannel(robj *channel, robj *message, int slot) {
    if (server.pubsub_conflated_interval_ms <= 0) return 0;
    void *found = NULL;
    if (!kvstoreHashtableFind(server.pubsub_conflated_shard_channels, slot < 0 ? 0 : slot, channel, &found)) return 0;

    hashtable *clients = found;
    int receivers = 0;
    mstime_t now = pubsubConflatedNow();
    hashtableIterator iter;
    hashtableInitIterator(&iter, clients, 0);
    void *entry;
    while (hashtableNext(&iter, &entry)) {
        client *c = entry;
        if (c->pubsub_data == NULL) continue;
        conflatedSub *sub = dictFetchValue(c->pubsub_data->conflated_shard_channels, channel);
        if (sub == NULL) continue;
        size_t new_bytes = conflatedPayloadBytes(message);
        if (!conflatedReserve(c, new_bytes, 0, 0, sub)) {
            server.pubsub_conflated_dropped++;
            continue;
        }
        int had_payload = sub->payload != NULL;
        size_t old_bytes = conflatedPayloadBytes(sub->payload);
        if (had_payload) {
            decrRefCount(sub->payload);
            conflatedAccountPayload(c, old_bytes, 0);
            server.pubsub_conflated_replaced++;
        } else {
            serverAssert(!(sub->queue & (CONFLATED_QUEUE_PENDING | CONFLATED_QUEUE_NULL)));
            sub->due = now + sub->interval_ms;
            conflatedLocalQueueInsertDue(sub);
            conflatedGlobalQueueInsert(sub);
        }
        sub->payload = message;
        incrRefCount(message);
        conflatedAccountPayload(c, new_bytes, 1);
        updateClientMemUsageAndBucket(c);
        receivers++;
    }
    hashtableCleanupIterator(&iter);
    return receivers;
}

/* Store `message` as the latest pending value of every conflated pattern
 * subscription matching `channel`. The pending slot is per (pattern, concrete
 * channel), since one pattern matches many channels. */
int pubsubPublishConflatedPatterns(robj *channel, robj *message) {
    if (server.pubsub_conflated_interval_ms <= 0) return 0;
    dictIterator *di = dictGetIterator(server.pubsub_conflated_patterns);
    dictEntry *de;
    mstime_t now = pubsubConflatedNow();
    int receivers = 0;
    while ((de = dictNext(di)) != NULL) {
        robj *pattern = dictGetKey(de);
        if (!stringmatchlen((char *)objectGetVal(pattern), sdslen(objectGetVal(pattern)), (char *)objectGetVal(channel),
                            sdslen(objectGetVal(channel)), 0))
            continue;

        hashtable *clients = dictGetVal(de);
        hashtableIterator iter;
        hashtableInitIterator(&iter, clients, 0);
        void *entry;
        while (hashtableNext(&iter, &entry)) {
            client *c = entry;
            if (c->pubsub_data == NULL) continue;
            conflatedPatternSub *ps = dictFetchValue(c->pubsub_data->conflated_patterns, pattern);
            if (ps == NULL) continue;
            dict *channels = ps->channels;

            conflatedSub *sub = dictFetchValue(channels, channel);
            int new_entry = sub == NULL;
            size_t new_bytes = conflatedPayloadBytes(message);
            if (!conflatedReserve(c, new_bytes, new_entry, new_entry ? 0 : 1, sub)) {
                server.pubsub_conflated_dropped++;
                continue;
            }
            if (new_entry) {
                sub = conflatedSubCreate(c, ps->interval_ms, CONFLATED_KIND_PATTERN);
                sub->pattern = pattern;
                sub->channel = channel;
                sub->owner_or_ps = ps;
                size_t before = dictMemUsage(channels);
                conflatedPatternTableSync(c, ps, before);
                serverAssert(dictAdd(channels, channel, sub) == DICT_OK);
                size_t after = dictMemUsage(channels);
                conflatedPatternTableSync(c, ps, after);
                conflatedAccountMemory(c, getStringObjectMemory(channel), 1);
                incrRefCount(channel);
                conflatedAccountPatternEntry(c, 1);
            }
            int had_payload = sub->payload != NULL;
            size_t old_bytes = conflatedPayloadBytes(sub->payload);
            if (had_payload) {
                decrRefCount(sub->payload);
                conflatedAccountPayload(c, old_bytes, 0);
                server.pubsub_conflated_replaced++;
            } else {
                /* A delivered pattern entry waits in the null queue; a new
                 * one is not queued yet. */
                conflatedLocalQueueUnlink(sub);
                sub->due = now + sub->interval_ms;
                conflatedLocalQueueInsertDue(sub);
                conflatedGlobalQueueInsert(sub);
            }
            sub->payload = message;
            incrRefCount(message);
            conflatedAccountPayload(c, new_bytes, 1);
            updateClientMemUsageAndBucket(c);
            receivers++;
        }
        hashtableCleanupIterator(&iter);
    }
    dictReleaseIterator(di);
    return receivers;
}

/* Deliver the pending values whose due time has passed, up to the configured
 * budget. The server queue is ordered by due, so the timer visits only values
 * that are actually due; an idle tick is O(1) even with millions of pending
 * values. */
void pubsubConflatedCron(void) {
    if (server.pubsub_conflated_interval_ms <= 0) return;
    size_t budget = (size_t)server.pubsub_conflated_flush_budget;
    if (budget == 0) budget = 1;
    mstime_t now = pubsubConflatedNow();
    server.pubsub_conflated_cron_tick++;

    conflatedBackpressureCron(now, &budget);
    size_t threshold = server.pubsub_conflated_backpressure_bytes;
    if (now >= server.pubsub_conflated_next_due) {
        while (budget > 0) {
            conflatedInterval *bi_min = server.pubsub_conflated_heap_len
                                            ? server.pubsub_conflated_heap[0]
                                            : NULL;
            if (bi_min == NULL || bi_min->head->due > now) break;
            conflatedSub *sub = bi_min->head;
            client *c = conflatedSubClient(sub);
            ClientPubSubData *pd = c->pubsub_data;
            serverAssert(pd != NULL);
            conflatedGateReset(pd);
            size_t bytes = conflatedPayloadBytes(sub->payload);

            /* A slow subscriber must not turn a due burst into an unbounded
             * output buffer. Keep the latest value and retry on the next
             * interval check. The gate is disabled when the configured
             * threshold is 0. Include the payload about to be queued because
             * copy-avoid references are not visible in the output buffer yet. */
            if (conflatedOutputBlocked(c, conflatedSizeAdd(pd->conflated_gate_bytes, bytes), threshold)) {
                server.pubsub_conflated_backpressure++;
                conflatedPark(sub);
                budget--;
                continue;
            }

            conflatedDeliverSub(c, sub, 0);
            pd->conflated_gate_bytes = conflatedSizeAdd(pd->conflated_gate_bytes, bytes);
            budget--;
        }
    }
    conflatedGlobalRefreshNextDue();
    if (budget == 0 && server.pubsub_conflated_next_due != LLONG_MAX &&
        server.pubsub_conflated_next_due <= now)
        server.pubsub_conflated_flush_truncated++;
}

/* Dedicated delivery timer. Re-arm at the earliest pending due, capped at 1 s
 * so idle ticks stay cheap and CONFIG SET changes become visible quickly. When
 * the budget is exhausted while values are still due, the 1 ms re-arm lets the
 * next tick continue the burst without waiting for interval/4. Parked values
 * are outside next_due, so a stalled subscriber only wakes this timer at the
 * per-client retry deadline. */
long long pubsubConflatedTimer(struct aeEventLoop *eventLoop, long long id, void *clientData) {
    UNUSED(eventLoop);
    UNUSED(id);
    UNUSED(clientData);
    pubsubConflatedCron();
    mstime_t now = pubsubConflatedNow();
    mstime_t wake = server.pubsub_conflated_next_due;
    /* A dormant parked-clients list has no due time of its own; wake at its
     * retry deadline so the throttled check keeps firing. */
    if (server.pubsub_conflated_parked_heap_len > 0 &&
        server.pubsub_conflated_backpressure_when != 0 &&
        server.pubsub_conflated_backpressure_when < wake)
        wake = server.pubsub_conflated_backpressure_when;
    long long delay;
    if (server.pubsub_conflated_interval_ms <= 0 || wake == LLONG_MAX) {
        delay = 1000;
    } else {
        delay = wake - now;
        if (delay < 1) delay = 1;
        if (delay > 1000) delay = 1000;
    }
    server.pubsub_conflated_timer_when = now + delay;
    return delay;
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

/* Resolve the transparent delivery interval. Returns 0 when the subscription
 * is not auto-conflated. The ordered rule table is the only configuration
 * form: first matching rule wins, and interval 0 is an explicit exemption. */
static long long pubsubAutoConflateInterval(client *c, robj *expression) {
    if (server.pubsub_conflated_interval_ms <= 0) return 0;
    if (listLength(server.pubsub_conflated_auto_rules) == 0) return 0;

    const char *name = (c->user && c->user->name) ? c->user->name : "";
    robj *decoded = getDecodedObject(expression);
    listIter li;
    listNode *ln;
    listRewind(server.pubsub_conflated_auto_rules, &li);
    while ((ln = listNext(&li)) != NULL) {
        conflatedAutoRule *rule = listNodeValue(ln);
        int any_user = sdslen(rule->user) == 1 && rule->user[0] == '*';
        size_t name_len = strlen(name);
        if (!any_user &&
            (sdslen(rule->user) != name_len || memcmp(rule->user, name, name_len) != 0))
            continue;
        if (stringmatchlen(rule->pattern, sdslen(rule->pattern), objectGetVal(decoded),
                           sdslen(objectGetVal(decoded)), 0)) {
            long long interval = rule->interval_ms;
            decrRefCount(decoded);
            return interval;
        }
    }
    decrRefCount(decoded);
    return 0;
}

/* Remove a channel from both the plain and the conflated subscription sets,
 * emitting a single ack. Used by the normal UNSUBSCRIBE command so a client
 * that entered transparent mode can leave it with the stock command. */
static int pubsubUnsubscribeAutoChannel(client *c, robj *channel, int notify) {
    int removed = 0;
    if (!c->pubsub_data) initClientPubSubData(c);
    incrRefCount(channel); /* the subscription indexes borrow the key */
    if (dictFind(c->pubsub_data->conflated_channels, channel)) {
        removed += pubsubUnsubscribeConflatedChannel(c, channel, 0);
    }
    void *found = NULL;
    if (hashtableFind(c->pubsub_data->pubsub_channels, channel, &found)) {
        removed += pubsubUnsubscribeChannel(c, channel, 0, pubSubType);
    }
    if (notify) addReplyPubsubUnsubscribed(c, channel, pubSubType);
    decrRefCount(channel);
    return removed;
}

/* Shard counterpart of pubsubUnsubscribeAutoChannel. */
static int pubsubUnsubscribeAutoShardChannel(client *c, robj *channel, int notify) {
    int removed = 0;
    if (!c->pubsub_data) initClientPubSubData(c);
    incrRefCount(channel); /* the subscription indexes borrow the key */
    if (dictFind(c->pubsub_data->conflated_shard_channels, channel)) {
        removed += pubsubUnsubscribeConflatedShardChannel(c, channel, 0);
    }
    void *found = NULL;
    if (hashtableFind(c->pubsub_data->pubsubshard_channels, channel, &found)) {
        removed += pubsubUnsubscribeChannel(c, channel, 0, pubSubShardType);
    }
    if (notify) addReplyPubsubUnsubscribed(c, channel, pubSubShardType);
    decrRefCount(channel);
    return removed;
}

/* Pattern counterpart of pubsubUnsubscribeAutoChannel. */
static int pubsubUnsubscribeAutoPattern(client *c, robj *pattern, int notify) {
    int removed = 0;
    if (!c->pubsub_data) initClientPubSubData(c);
    incrRefCount(pattern); /* the subscription indexes borrow the key */
    if (dictFind(c->pubsub_data->conflated_patterns, pattern)) {
        removed += pubsubUnsubscribeConflatedPattern(c, pattern, 0);
    }
    void *found = NULL;
    if (hashtableFind(c->pubsub_data->pubsub_patterns, pattern, &found)) {
        removed += pubsubUnsubscribePattern(c, pattern, 0);
    }
    if (notify) addReplyPubsubPatUnsubscribed(c, pattern);
    decrRefCount(pattern);
    return removed;
}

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
    for (j = 1; j < c->argc; j++) {
        long long interval = pubsubAutoConflateInterval(c, c->argv[j]);
        if (interval > 0) {
            pubsubSubscribeConflatedChannel(c, c->argv[j], interval);
        } else {
            pubsubSubscribeChannel(c, c->argv[j], pubSubType);
        }
    }
    markClientAsPubSub(c);
}

/* UNSUBSCRIBE [channel ...] */
void unsubscribeCommand(client *c) {
    if (!c->pubsub_data) initClientPubSubData(c);

    if (c->argc == 1) {
        int removed = 0;
        dictIterator *di = dictGetSafeIterator(c->pubsub_data->conflated_channels);
        dictEntry *de;
        while ((de = dictNext(di)) != NULL) {
            removed += pubsubUnsubscribeAutoChannel(c, dictGetKey(de), 1);
        }
        dictReleaseIterator(di);

        hashtableIterator iter;
        hashtableInitIterator(&iter, c->pubsub_data->pubsub_channels, HASHTABLE_ITER_SAFE);
        void *channel;
        while (hashtableNext(&iter, &channel)) {
            removed += pubsubUnsubscribeAutoChannel(c, channel, 1);
        }
        hashtableCleanupIterator(&iter);

        if (removed == 0) addReplyPubsubUnsubscribed(c, NULL, pubSubType);
    } else {
        int j;

        for (j = 1; j < c->argc; j++) pubsubUnsubscribeAutoChannel(c, c->argv[j], 1);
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

    for (j = 1; j < c->argc; j++) {
        long long interval = pubsubAutoConflateInterval(c, c->argv[j]);
        if (interval > 0) {
            pubsubSubscribeConflatedPattern(c, c->argv[j], interval);
        } else {
            pubsubSubscribePattern(c, c->argv[j]);
        }
    }
    markClientAsPubSub(c);
}

/* PUNSUBSCRIBE [pattern [pattern ...]] */
void punsubscribeCommand(client *c) {
    if (!c->pubsub_data) initClientPubSubData(c);

    if (c->argc == 1) {
        int removed = 0;
        dictIterator *di = dictGetSafeIterator(c->pubsub_data->conflated_patterns);
        dictEntry *de;
        while ((de = dictNext(di)) != NULL) {
            removed += pubsubUnsubscribeAutoPattern(c, dictGetKey(de), 1);
        }
        dictReleaseIterator(di);

        hashtableIterator iter;
        hashtableInitIterator(&iter, c->pubsub_data->pubsub_patterns, HASHTABLE_ITER_SAFE);
        void *pattern;
        while (hashtableNext(&iter, &pattern)) {
            removed += pubsubUnsubscribeAutoPattern(c, pattern, 1);
        }
        hashtableCleanupIterator(&iter);

        if (removed == 0) addReplyPubsubPatUnsubscribed(c, NULL);
    } else {
        int j;

        for (j = 1; j < c->argc; j++) pubsubUnsubscribeAutoPattern(c, c->argv[j], 1);
    }
    if (clientTotalPubSubSubscriptionCount(c) == 0) {
        unmarkClientAsPubSub(c);
    }
}

/* CSUBSCRIBE channel [channel ...] */
void csubscribeCommand(client *c) {
    if (c->flag.deny_blocking && !c->flag.multi) {
        addReplyError(c, "CSUBSCRIBE isn't allowed for a DENY BLOCKING client");
        return;
    }
    if (server.pubsub_conflated_interval_ms <= 0) {
        addReplyError(c, "CSUBSCRIBE is disabled: set conflated-pubsub-interval-ms to a positive value");
        return;
    }
    for (int j = 1; j < c->argc; j++)
        pubsubSubscribeConflatedChannel(c, c->argv[j], server.pubsub_conflated_interval_ms);
    if (c->pubsub_data && clientTotalPubSubSubscriptionCount(c) > 0) markClientAsPubSub(c);
}

/* CUNSUBSCRIBE [channel ...] */
void cunsubscribeCommand(client *c) {
    if (!c->pubsub_data) initClientPubSubData(c);

    if (c->argc == 1) {
        pubsubUnsubscribeAllConflatedChannels(c, 1);
    } else {
        for (int j = 1; j < c->argc; j++) pubsubUnsubscribeConflatedChannel(c, c->argv[j], 1);
    }
    if (clientTotalPubSubSubscriptionCount(c) == 0) unmarkClientAsPubSub(c);
}

/* CSSUBSCRIBE shardchannel [shardchannel ...] */
void cssubscribeCommand(client *c) {
    if (c->flag.deny_blocking && !c->flag.multi) {
        addReplyError(c, "CSSUBSCRIBE isn't allowed for a DENY BLOCKING client");
        return;
    }
    if (server.pubsub_conflated_interval_ms <= 0) {
        addReplyError(c, "CSSUBSCRIBE is disabled: set conflated-pubsub-interval-ms to a positive value");
        return;
    }
    for (int j = 1; j < c->argc; j++)
        pubsubSubscribeConflatedShardChannel(c, c->argv[j], server.pubsub_conflated_interval_ms);
    if (c->pubsub_data && clientTotalPubSubSubscriptionCount(c) > 0) markClientAsPubSub(c);
}

/* CSUNSUBSCRIBE [shardchannel ...] */
void csunsubscribeCommand(client *c) {
    if (!c->pubsub_data) initClientPubSubData(c);

    if (c->argc == 1) {
        pubsubUnsubscribeAllConflatedShardChannels(c, 1);
    } else {
        for (int j = 1; j < c->argc; j++) pubsubUnsubscribeConflatedShardChannel(c, c->argv[j], 1);
    }
    if (clientTotalPubSubSubscriptionCount(c) == 0) unmarkClientAsPubSub(c);
}

/* CPSUBSCRIBE pattern [pattern ...] */
void cpsubscribeCommand(client *c) {
    if (c->flag.deny_blocking && !c->flag.multi) {
        addReplyError(c, "CPSUBSCRIBE isn't allowed for a DENY BLOCKING client");
        return;
    }
    if (server.pubsub_conflated_interval_ms <= 0) {
        addReplyError(c, "CPSUBSCRIBE is disabled: set conflated-pubsub-interval-ms to a positive value");
        return;
    }
    for (int j = 1; j < c->argc; j++)
        pubsubSubscribeConflatedPattern(c, c->argv[j], server.pubsub_conflated_interval_ms);
    if (c->pubsub_data && clientTotalPubSubSubscriptionCount(c) > 0) markClientAsPubSub(c);
}

/* CPUNSUBSCRIBE [pattern ...] */
void cpunsubscribeCommand(client *c) {
    if (!c->pubsub_data) initClientPubSubData(c);

    if (c->argc == 1) {
        pubsubUnsubscribeAllConflatedPatterns(c, 1);
    } else {
        for (int j = 1; j < c->argc; j++) pubsubUnsubscribeConflatedPattern(c, c->argv[j], 1);
    }
    if (clientTotalPubSubSubscriptionCount(c) == 0) unmarkClientAsPubSub(c);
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
            "CONFLATED",
            "    Return conflated Pub/Sub counters and memory gauges.",
            "CNUMSUB [<channel> ...]",
            "    Return conflated subscriber counts for the specified channels.",
            "CNUMPAT",
            "    Return the number of conflated pattern subscriptions.",
            "CCHANNELS [<pattern>]",
            "    Return channels with at least one conflated subscriber.",
            "CSHARDCHANNELS [<pattern>]",
            "    Return shard channels with at least one conflated subscriber.",
            "CSHARDNUMSUB [<shardchannel> ...]",
            "    Return conflated subscriber counts for the specified shard channels.",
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
            unsigned int slot = server.cluster_enabled ? keyHashSlot(key, (int)sdslen(key)) : 0;
            void *found = NULL;
            kvstoreHashtableFind(server.pubsubshard_channels, slot, c->argv[j], &found);
            hashtable *clients = found;
            addReplyBulk(c, c->argv[j]);
            addReplyLongLong(c, clients ? hashtableSize(clients) : 0);
        }
    } else if (!strcasecmp(objectGetVal(c->argv[1]), "conflated") && c->argc == 2) {
        /* PUBSUB CONFLATED */
        addReplyArrayLen(c, 34);
        addReplyBulkCString(c, "channels");
        addReplyLongLong(c, dictSize(server.pubsub_conflated_channels));
        addReplyBulkCString(c, "patterns");
        addReplyLongLong(c, dictSize(server.pubsub_conflated_patterns));
        addReplyBulkCString(c, "shard_channels");
        addReplyLongLong(c, kvstoreSize(server.pubsub_conflated_shard_channels));
        addReplyBulkCString(c, "subscriptions");
        addReplyLongLong(c, server.pubsub_conflated_subscriptions);
        addReplyBulkCString(c, "shard_subscriptions");
        addReplyLongLong(c, server.pubsub_conflated_shard_subscriptions);
        addReplyBulkCString(c, "pending");
        addReplyLongLong(c, server.pubsub_conflated_pending);
        addReplyBulkCString(c, "parked");
        addReplyLongLong(c, server.pubsub_conflated_parked);
        addReplyBulkCString(c, "pending_bytes");
        addReplyLongLong(c, server.pubsub_conflated_pending_bytes);
        addReplyBulkCString(c, "pattern_entries");
        addReplyLongLong(c, server.pubsub_conflated_pattern_entries);
        addReplyBulkCString(c, "delivered");
        addReplyLongLong(c, server.pubsub_conflated_delivered);
        addReplyBulkCString(c, "replaced");
        addReplyLongLong(c, server.pubsub_conflated_replaced);
        addReplyBulkCString(c, "dropped");
        addReplyLongLong(c, server.pubsub_conflated_dropped);
        addReplyBulkCString(c, "evicted");
        addReplyLongLong(c, server.pubsub_conflated_evicted);
        addReplyBulkCString(c, "flush_truncated");
        addReplyLongLong(c, server.pubsub_conflated_flush_truncated);
        addReplyBulkCString(c, "backpressure");
        addReplyLongLong(c, server.pubsub_conflated_backpressure);
        addReplyBulkCString(c, "defrag_scanned");
        addReplyLongLong(c, server.pubsub_conflated_defrag_scanned);
        addReplyBulkCString(c, "defrag_runs");
        addReplyLongLong(c, server.pubsub_conflated_defrag_runs);
    } else if (!strcasecmp(objectGetVal(c->argv[1]), "cnumsub") && c->argc >= 2) {
        /* PUBSUB CNUMSUB [<channel> ...] */
        int j;
        addReplyArrayLen(c, (c->argc - 2) * 2);
        for (j = 2; j < c->argc; j++) {
            dictEntry *de = dictFind(server.pubsub_conflated_channels, c->argv[j]);
            hashtable *clients = de ? dictGetVal(de) : NULL;
            addReplyBulk(c, c->argv[j]);
            addReplyLongLong(c, clients ? hashtableSize(clients) : 0);
        }
    } else if (!strcasecmp(objectGetVal(c->argv[1]), "cnumpat") && c->argc == 2) {
        /* PUBSUB CNUMPAT: sum of pattern subscriptions, not distinct patterns. */
        unsigned long long total = 0;
        dictIterator *di = dictGetIterator(server.pubsub_conflated_patterns);
        dictEntry *de;
        while ((de = dictNext(di)) != NULL) total += hashtableSize(dictGetVal(de));
        dictReleaseIterator(di);
        addReplyLongLong(c, total);
    } else if (!strcasecmp(objectGetVal(c->argv[1]), "cchannels") && (c->argc == 2 || c->argc == 3)) {
        /* PUBSUB CCHANNELS [<pattern>] */
        sds pat = (c->argc == 2) ? NULL : objectGetVal(c->argv[2]);
        void *replylen = addReplyDeferredLen(c);
        long count = 0;
        dictIterator *di = dictGetIterator(server.pubsub_conflated_channels);
        dictEntry *de;
        while ((de = dictNext(di)) != NULL) {
            robj *channel = dictGetKey(de);
            if (!pat || stringmatchlen(pat, sdslen(pat), objectGetVal(channel), sdslen(objectGetVal(channel)), 0)) {
                addReplyBulk(c, channel);
                count++;
            }
        }
        dictReleaseIterator(di);
        setDeferredArrayLen(c, replylen, count);
    } else if (!strcasecmp(objectGetVal(c->argv[1]), "cshardchannels") && (c->argc == 2 || c->argc == 3)) {
        /* PUBSUB CSHARDCHANNELS [<pattern>] */
        sds pat = (c->argc == 2) ? NULL : objectGetVal(c->argv[2]);
        channelList(c, pat, server.pubsub_conflated_shard_channels);
    } else if (!strcasecmp(objectGetVal(c->argv[1]), "cshardnumsub") && c->argc >= 2) {
        /* PUBSUB CSHARDNUMSUB [<shardchannel> ...] */
        int j;
        addReplyArrayLen(c, (c->argc - 2) * 2);
        for (j = 2; j < c->argc; j++) {
            sds key = objectGetVal(c->argv[j]);
            unsigned int slot = server.cluster_enabled ? keyHashSlot(key, (int)sdslen(key)) : 0;
            void *found = NULL;
            kvstoreHashtableFind(server.pubsub_conflated_shard_channels, slot, c->argv[j], &found);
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
        long long interval = pubsubAutoConflateInterval(c, c->argv[j]);
        if (interval > 0) {
            pubsubSubscribeConflatedShardChannel(c, c->argv[j], interval);
        } else {
            pubsubSubscribeChannel(c, c->argv[j], pubSubShardType);
        }
    }
    markClientAsPubSub(c);
}

/* SUNSUBSCRIBE [shardchannel [shardchannel ...]] */
void sunsubscribeCommand(client *c) {
    if (!c->pubsub_data) initClientPubSubData(c);

    if (c->argc == 1) {
        int removed = 0;
        hashtableIterator iter;
        hashtableInitIterator(&iter, c->pubsub_data->pubsubshard_channels, HASHTABLE_ITER_SAFE);
        void *channel;
        while (hashtableNext(&iter, &channel)) {
            removed += pubsubUnsubscribeAutoShardChannel(c, channel, 1);
        }
        hashtableCleanupIterator(&iter);

        dictIterator *di = dictGetSafeIterator(c->pubsub_data->conflated_shard_channels);
        dictEntry *de;
        while ((de = dictNext(di)) != NULL) {
            removed += pubsubUnsubscribeAutoShardChannel(c, dictGetKey(de), 1);
        }
        dictReleaseIterator(di);
        if (removed == 0) addReplyPubsubUnsubscribed(c, NULL, pubSubShardType);
    } else {
        for (int j = 1; j < c->argc; j++) {
            pubsubUnsubscribeAutoShardChannel(c, c->argv[j], 1);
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
    /* Conflated channels/patterns, including sharded subscriptions. */
    mem += dictMemUsage(c->pubsub_data->conflated_channels);
    mem += dictMemUsage(c->pubsub_data->conflated_patterns);
    mem += dictMemUsage(c->pubsub_data->conflated_shard_channels);
    /* Pending payload bytes are client memory and must count for
     * maxmemory-clients / CLIENT LIST tot-mem. */
    mem += c->pubsub_data->conflated_pending_bytes;
    /* Conflated subscription structs, channel/pattern names and nested pattern
     * tables. */
    mem += c->pubsub_data->conflated_overhead_mem;
    /* Estimated radix-tree allocation for parked interval counts. */
    mem += c->pubsub_data->conflated_parked_index_mem;
    /* Account for channel/pattern name objects. A channel name robj
     * is shared (via refcount) by all its subscribers, but we attribute
     * it to each subscribing client so it stays visible to CLIENT INFO
     * and maxmemory-clients. */
    mem += c->pubsub_data->pubsub_object_mem;
    return mem;
}

int pubsubTotalSubscriptions(void) {
    return dictSize(server.pubsub_patterns) + kvstoreSize(server.pubsub_channels) +
           kvstoreSize(server.pubsubshard_channels) + dictSize(server.pubsub_conflated_channels) +
           dictSize(server.pubsub_conflated_patterns) + kvstoreSize(server.pubsub_conflated_shard_channels);
}
