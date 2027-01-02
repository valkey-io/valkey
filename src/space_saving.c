/*
 * Copyright Valkey Contributors.
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * Space-Saving top-K over fixed time windows. See space_saving.h for the
 * algorithm, the ownership model, and usage.
 *
 * Storage uses a flat preallocated Stream-Summary (Metwally et al., 2005):
 *   - `slots[0..size-1]` stays dense for O(1) indexed reads via
 *     spaceSavingManagerAt().
 *   - `buckets[0..capacity-1]` forms a doubly-linked list of count buckets in
 *     strictly ascending count order (`head_bucket` = min, `tail_bucket` = max),
 *     so both incrementing a hit and evicting a minimum-count item run in O(1).
 *   - `ht` is a power-of-two open-addressed index table (<= 50% load factor,
 *     backward-shift deletion) keyed by seeded SipHash over (key, dbid), giving
 *     O(1) membership lookup without HashDoS vulnerability.
 */

#include "zmalloc.h" /* zmalloc / zcalloc / zrealloc / zfree */
#include "hashtable.h"
#include "util.h"
#include "space_saving.h"
#include <stdint.h>
#include <string.h>

/* ===========================================================================
 * spaceSavingWindow — a single summary
 * ==========================================================================*/

typedef struct {
    sds key;        /* Owned copy of the key name, or NULL if the slot is free */
    int dbid;       /* Database the key was accessed in */
    int32_t bucket; /* Index of owning bucket in w->buckets */
    int32_t prev;   /* Previous slot in same bucket (-1 if head) */
    int32_t next;   /* Next slot in same bucket (-1 if tail) */
    uint64_t hash;  /* Cached seeded 64-bit hash of (key, dbid) */
    uint64_t count; /* Estimated count (upper bound on the true count) */
    uint64_t error; /* Maximum overestimate vs. the true count */
} spaceSavingSlot;

typedef struct {
    uint64_t count; /* Count shared by all slots in this bucket */
    int32_t prev;   /* Previous bucket (smaller count), or -1 if head */
    int32_t next;   /* Next bucket (larger count), or free-list next when unused */
    int32_t head;   /* First slot in this bucket (-1 if unused) */
} spaceSavingBucket;

/* A single Space-Saving summary. Internal to this file; callers use the
 * spaceSavingManager (frozen-window) API in space_saving.h. */
typedef struct spaceSavingWindow spaceSavingWindow;

struct spaceSavingWindow {
    spaceSavingSlot *slots;     /* capacity-sized dense array */
    spaceSavingBucket *buckets; /* capacity-sized bucket pool */
    int32_t *ht;                /* open-addressed index table (-1 = empty) */
    size_t ht_mask;             /* ht_cap - 1 (power of 2 >= max(4, 2*capacity)) */
    int32_t head_bucket;        /* minimum-count bucket (-1 if empty) */
    int32_t tail_bucket;        /* maximum-count bucket (-1 if empty) */
    int32_t free_bucket;        /* singly-linked bucket free list (-1 if full) */
    int capacity;               /* K */
    int size;                   /* number of occupied slots (0..capacity) */
    uint64_t total;             /* total observations recorded in this window (N) */
    uint64_t start_us;          /* when this window started accepting observations */
    uint64_t end_us;            /* when it was frozen (0 while still live) */
    int sampling_percentage;    /* Sampling % these counts were gathered under (0 if unset) */
};

/* Seeded SipHash over the binary-safe key name, mixed with dbid via wangHash64
 * so identical names in different databases distribute independently and
 * adversarial key streams cannot force hash collisions. */
static inline uint64_t spaceSavingHashItem(const sds key, int dbid) {
    return hashtableGenHashFunction(key, sdslen(key)) ^ wangHash64((uint64_t)(uint32_t)dbid);
}

static size_t spaceSavingHtCapacity(int k) {
    size_t min_cap = (size_t)k * 2;
    if (min_cap < 4) min_cap = 4;
    size_t cap = 4;
    while (cap < min_cap) cap <<= 1;
    return cap;
}

static inline int32_t spaceSavingHtFind(const spaceSavingWindow *w, const sds key, int dbid, uint64_t h) {
    size_t mask = w->ht_mask;
    size_t pos = (size_t)h & mask;
    for (;;) {
        int32_t idx = w->ht[pos];
        if (idx < 0) return -1;
        const spaceSavingSlot *e = &w->slots[idx];
        if (e->hash == h && e->dbid == dbid && sdscmp(e->key, key) == 0) return idx;
        pos = (pos + 1) & mask;
    }
}

static inline void spaceSavingHtInsert(spaceSavingWindow *w, int32_t idx) {
    size_t mask = w->ht_mask;
    size_t pos = (size_t)w->slots[idx].hash & mask;
    while (w->ht[pos] >= 0) pos = (pos + 1) & mask;
    w->ht[pos] = idx;
}

/* Backward-shift deletion avoids tombstones so probe chains never degrade
 * under sustained eviction churn. */
static inline void spaceSavingHtDelete(spaceSavingWindow *w, int32_t idx) {
    size_t mask = w->ht_mask;
    size_t pos = (size_t)w->slots[idx].hash & mask;
    while (w->ht[pos] != idx) pos = (pos + 1) & mask;

    size_t hole = pos;
    for (;;) {
        pos = (pos + 1) & mask;
        int32_t cur = w->ht[pos];
        if (cur < 0) break;
        size_t ideal = (size_t)w->slots[cur].hash & mask;
        if (((hole - ideal) & mask) < ((pos - ideal) & mask)) {
            w->ht[hole] = cur;
            hole = pos;
        }
    }
    w->ht[hole] = -1;
}

static inline void spaceSavingBucketPushSlot(spaceSavingWindow *w, int32_t b, int32_t idx) {
    int32_t old_head = w->buckets[b].head;
    w->slots[idx].bucket = b;
    w->slots[idx].prev = -1;
    w->slots[idx].next = old_head;
    if (old_head != -1) w->slots[old_head].prev = idx;
    w->buckets[b].head = idx;
}

static inline void spaceSavingBucketUnlinkSlot(spaceSavingWindow *w, int32_t b, int32_t idx) {
    int32_t prev = w->slots[idx].prev;
    int32_t next = w->slots[idx].next;
    if (prev != -1) {
        w->slots[prev].next = next;
    } else {
        w->buckets[b].head = next;
    }
    if (next != -1) {
        w->slots[next].prev = prev;
    }
}

static inline int32_t spaceSavingBucketAlloc(spaceSavingWindow *w) {
    int32_t b = w->free_bucket;
    w->free_bucket = w->buckets[b].next;
    return b;
}

static inline void spaceSavingBucketFree(spaceSavingWindow *w, int32_t b) {
    int32_t prev = w->buckets[b].prev;
    int32_t next = w->buckets[b].next;
    if (prev != -1) {
        w->buckets[prev].next = next;
    } else {
        w->head_bucket = next;
    }
    if (next != -1) {
        w->buckets[next].prev = prev;
    } else {
        w->tail_bucket = prev;
    }
    w->buckets[b].head = -1;
    w->buckets[b].next = w->free_bucket;
    w->free_bucket = b;
}

/* Reuse the evicted slot's sds buffer when its allocation is bounded, avoiding
 * per-miss sdsfree/sdsdup churn without letting a single huge key pin memory. */
static inline sds spaceSavingReplaceKey(sds cur, sds key) {
    size_t klen = sdslen(key);
    size_t max_keep = klen <= SIZE_MAX / 2 ? klen * 2 : SIZE_MAX;
    if (max_keep < 256) max_keep = 256;
    if (cur == NULL) return sdsdup(key);
    if (sdsalloc(cur) > max_keep) {
        sdsfree(cur);
        return sdsdup(key);
    }
    if (sdsType(cur) == SDS_TYPE_5 && klen == sdslen(cur)) {
        memcpy(cur, key, klen);
        return cur;
    }
    return sdscpylen(cur, key, klen);
}

/* Rebuild the Stream-Summary bucket list, free list, and hash table in O(capacity)
 * assuming slots[0..size-1] are already ordered by non-decreasing count. */
static void spaceSavingWindowRebuildSorted(spaceSavingWindow *w) {
    w->head_bucket = -1;
    w->tail_bucket = -1;
    memset(w->ht, 0xff, (w->ht_mask + 1) * sizeof(int32_t));

    int32_t next_b = 0;
    for (int32_t i = 0; i < w->size; i++) {
        spaceSavingSlot *e = &w->slots[i];
        int32_t b;
        if (w->tail_bucket != -1 && w->buckets[w->tail_bucket].count == e->count) {
            b = w->tail_bucket;
        } else {
            b = next_b++;
            w->buckets[b].count = e->count;
            w->buckets[b].prev = w->tail_bucket;
            w->buckets[b].next = -1;
            w->buckets[b].head = -1;
            if (w->tail_bucket != -1) {
                w->buckets[w->tail_bucket].next = b;
            } else {
                w->head_bucket = b;
            }
            w->tail_bucket = b;
        }
        spaceSavingBucketPushSlot(w, b, i);
        spaceSavingHtInsert(w, i);
    }

    if (next_b < w->capacity) {
        w->free_bucket = next_b;
        for (int32_t b = next_b; b < w->capacity; b++) {
            w->buckets[b].next = (b + 1 < w->capacity) ? b + 1 : -1;
        }
    } else {
        w->free_bucket = -1;
    }
}

static void spaceSavingWindowIncrementSlot(spaceSavingWindow *w, int32_t idx) {
    spaceSavingSlot *e = &w->slots[idx];
    int32_t b = e->bucket;
    uint64_t new_count = e->count + 1;
    e->count = new_count;

    int32_t nb = w->buckets[b].next;
    if (e->prev == -1 && e->next == -1) {
        if (nb == -1 || w->buckets[nb].count > new_count) {
            w->buckets[b].count = new_count;
            return;
        }
        spaceSavingBucketFree(w, b);
        spaceSavingBucketPushSlot(w, nb, idx);
        return;
    }

    spaceSavingBucketUnlinkSlot(w, b, idx);
    if (nb != -1 && w->buckets[nb].count == new_count) {
        spaceSavingBucketPushSlot(w, nb, idx);
    } else {
        int32_t new_b = spaceSavingBucketAlloc(w);
        w->buckets[new_b].count = new_count;
        w->buckets[new_b].prev = b;
        w->buckets[new_b].next = nb;
        w->buckets[new_b].head = idx;
        w->buckets[b].next = new_b;
        if (nb != -1) {
            w->buckets[nb].prev = new_b;
        } else {
            w->tail_bucket = new_b;
        }
        e->bucket = new_b;
        e->prev = -1;
        e->next = -1;
    }
}

static spaceSavingWindow *spaceSavingWindowCreate(int k) {
    if (k <= 0) return NULL;
    spaceSavingWindow *w = zcalloc(sizeof(*w));
    size_t ht_cap = spaceSavingHtCapacity(k);
    w->slots = zcalloc((size_t)k * sizeof(spaceSavingSlot));
    w->buckets = zmalloc((size_t)k * sizeof(spaceSavingBucket));
    w->ht = zmalloc(ht_cap * sizeof(int32_t));
    w->ht_mask = ht_cap - 1;
    w->capacity = k;
    w->size = 0;
    w->total = 0;
    w->start_us = 0;
    w->end_us = 0;
    w->sampling_percentage = 0;
    spaceSavingWindowRebuildSorted(w);
    return w;
}

static void spaceSavingWindowReset(spaceSavingWindow *w) {
    if (!w) return;
    for (int i = 0; i < w->size; i++) {
        sdsfree(w->slots[i].key);
        w->slots[i].key = NULL;
    }
    w->size = 0;
    w->total = 0;
    w->start_us = 0;
    w->end_us = 0;
    w->sampling_percentage = 0;
    spaceSavingWindowRebuildSorted(w);
}

static void spaceSavingWindowRelease(spaceSavingWindow *w) {
    if (!w) return;
    for (int i = 0; i < w->size; i++) {
        sdsfree(w->slots[i].key);
    }
    zfree(w->slots);
    zfree(w->buckets);
    zfree(w->ht);
    zfree(w);
}

static void recordSpaceSavingWindowSample(spaceSavingWindow *w, sds key, int dbid) {
    if (!w || !key) return;
    w->total++;
    uint64_t h = spaceSavingHashItem(key, dbid);

    int32_t idx = spaceSavingHtFind(w, key, dbid, h);
    if (idx >= 0) {
        spaceSavingWindowIncrementSlot(w, idx);
        return;
    }

    /* Room available: insert with count = 1, error = 0. Prepend a count=1
     * bucket at head_bucket if the smallest existing count exceeds 1 (possible
     * after spaceSavingWindowRemoveIf()). */
    if (w->size < w->capacity) {
        idx = w->size++;
        spaceSavingSlot *e = &w->slots[idx];
        e->key = sdsdup(key);
        e->dbid = dbid;
        e->hash = h;
        e->count = 1;
        e->error = 0;

        if (w->head_bucket != -1 && w->buckets[w->head_bucket].count == 1) {
            spaceSavingBucketPushSlot(w, w->head_bucket, idx);
        } else {
            int32_t b = spaceSavingBucketAlloc(w);
            w->buckets[b].count = 1;
            w->buckets[b].prev = -1;
            w->buckets[b].next = w->head_bucket;
            w->buckets[b].head = idx;
            if (w->head_bucket != -1) {
                w->buckets[w->head_bucket].prev = b;
            } else {
                w->tail_bucket = b;
            }
            w->head_bucket = b;
            e->bucket = b;
            e->prev = -1;
            e->next = -1;
        }
        spaceSavingHtInsert(w, idx);
        return;
    }

    /* Full: evict a minimum-count slot from head_bucket. The new item inherits
     * count = min_count + 1; error records the maximum possible overestimate. */
    int32_t min_b = w->head_bucket;
    idx = w->buckets[min_b].head;
    spaceSavingSlot *e = &w->slots[idx];
    uint64_t min_count = e->count;

    spaceSavingHtDelete(w, idx);
    e->key = spaceSavingReplaceKey(e->key, key);
    e->dbid = dbid;
    e->hash = h;
    e->error = min_count;
    spaceSavingHtInsert(w, idx);
    spaceSavingWindowIncrementSlot(w, idx);
}

static void spaceSavingWindowRemoveIf(spaceSavingWindow *w, int (*pred)(sds key, int dbid, void *arg), void *arg) {
    if (!w || !pred || w->size == 0) return;

    /* Walk buckets in ascending count order so surviving slots remain sorted
     * and the Stream-Summary + hash table can be rebuilt in O(size). */
    spaceSavingSlot *kept = zmalloc((size_t)w->size * sizeof(spaceSavingSlot));
    int out = 0;
    int removed = 0;
    for (int32_t b = w->head_bucket; b != -1; b = w->buckets[b].next) {
        for (int32_t idx = w->buckets[b].head; idx != -1; idx = w->slots[idx].next) {
            if (pred(w->slots[idx].key, w->slots[idx].dbid, arg)) {
                sdsfree(w->slots[idx].key);
                removed = 1;
            } else {
                kept[out++] = w->slots[idx];
            }
        }
    }
    if (removed) {
        if (out > 0) memcpy(w->slots, kept, (size_t)out * sizeof(spaceSavingSlot));
        for (int i = out; i < w->size; i++) w->slots[i].key = NULL;
        w->size = out;
        spaceSavingWindowRebuildSorted(w);
    }
    zfree(kept);
}

/* Resize a window to `new_k` capacity, keeping the highest-count entries.
 * Grow: preserve all entries; shrink: keep the top `new_k` by count in O(K)
 * by walking buckets backwards from tail_bucket. */
static void spaceSavingWindowResize(spaceSavingWindow *w, int new_k) {
    if (!w || new_k <= 0 || new_k == w->capacity) return;

    spaceSavingSlot *new_slots = zcalloc((size_t)new_k * sizeof(spaceSavingSlot));
    int new_size = w->size < new_k ? w->size : new_k;

    if (w->size > new_k) {
        int out = new_k;
        for (int32_t b = w->tail_bucket; b != -1; b = w->buckets[b].prev) {
            for (int32_t idx = w->buckets[b].head; idx != -1; idx = w->slots[idx].next) {
                if (out > 0) {
                    new_slots[--out] = w->slots[idx];
                } else {
                    sdsfree(w->slots[idx].key);
                }
            }
        }
    } else if (w->size > 0) {
        int out = 0;
        for (int32_t b = w->head_bucket; b != -1; b = w->buckets[b].next) {
            for (int32_t idx = w->buckets[b].head; idx != -1; idx = w->slots[idx].next) {
                new_slots[out++] = w->slots[idx];
            }
        }
    }

    size_t new_ht_cap = spaceSavingHtCapacity(new_k);
    zfree(w->slots);
    zfree(w->buckets);
    zfree(w->ht);
    w->slots = new_slots;
    w->buckets = zmalloc((size_t)new_k * sizeof(spaceSavingBucket));
    w->ht = zmalloc(new_ht_cap * sizeof(int32_t));
    w->ht_mask = new_ht_cap - 1;
    w->capacity = new_k;
    w->size = new_size;
    spaceSavingWindowRebuildSorted(w);
}

/* ===========================================================================
 * spaceSavingManager — frozen-window top-K over fixed time windows.
 * See space_saving.h for the model and usage.
 * ==========================================================================*/

struct spaceSavingManager {
    spaceSavingWindow *live;        /* Current (open) window */
    spaceSavingWindow *frozen;      /* Last completed window (read path) */
    uint64_t live_window_length_us; /* Configured length of a window, in microseconds */
};

spaceSavingManager *spaceSavingManagerCreate(int k, uint64_t window_us, uint64_t now_us) {
    spaceSavingManager *m = zcalloc(sizeof(*m));
    m->live = spaceSavingWindowCreate(k);
    m->frozen = spaceSavingWindowCreate(k);
    m->live_window_length_us = window_us;
    if (!m->live || !m->frozen) {
        spaceSavingManagerRelease(m);
        return NULL;
    }
    m->live->start_us = now_us;
    return m;
}

void spaceSavingManagerRelease(spaceSavingManager *m) {
    if (!m) return;
    spaceSavingWindowRelease(m->live);
    spaceSavingWindowRelease(m->frozen);
    zfree(m);
}

void spaceSavingManagerReset(spaceSavingManager *m, uint64_t now_us) {
    if (!m) return;
    /* The sampling percentage is configuration, not measurement: it describes
     * how the NEXT observations will be gathered, so it outlives the data being
     * dropped. Preserving it here is what makes this safe to call from the
     * rotate path — clearing it would leave the live window at 0 and every
     * subsequent estimate would come back as zero until a config change. */
    int live_pct = m->live->sampling_percentage;
    spaceSavingWindowReset(m->live);
    spaceSavingWindowReset(m->frozen);
    m->live->sampling_percentage = live_pct;
    m->live->start_us = now_us;
}

/* Freeze the live window: the previous snapshot is discarded, the live window
 * becomes the new frozen snapshot, and a fresh empty live window starts.
 * A pointer swap + reset, so it is O(K) with no reallocation and transfers key
 * ownership without copying.
 *
 * `now_us` is stamped as the outgoing window's real end and the incoming
 * window's real start. Rotation is driven by a timer, so a window is closed at
 * or after its nominal boundary, never before: recording the actual interval
 * lets the reader divide by the traffic's real duration rather than the
 * configured length, which would otherwise over-report by the rotation lag. */
static void spaceSavingManagerFreeze(spaceSavingManager *m, uint64_t now_us) {
    m->live->end_us = now_us;
    spaceSavingWindow *tmp = m->frozen;
    m->frozen = m->live;
    m->live = tmp;
    spaceSavingWindowReset(m->live);
    m->live->start_us = now_us;
    /* The frozen window (old live) carries the sampling percentage it ran under
     * — it travels with the window on the swap. Carry it forward into the new
     * live window so subsequent samples keep the current setting until the
     * caller records a new one. */
    m->live->sampling_percentage = m->frozen->sampling_percentage;
}

/* Close the live window once its configured length has fully elapsed. Rotation
 * is timer-driven, so a window is closed at or after its nominal boundary and
 * the snapshot carries the real interval it accumulated over.
 *
 * If the timer ran so late that the live window covers more than twice the
 * configured length, its counts span too coarse an interval to publish as "the
 * last window", so they are dropped rather than reported. That does discard
 * whatever traffic arrived during the stall, which is the accepted cost of
 * bounding how stale a report can be: a frozen window always spans
 * [length, 2 * length), so HOTKEYS GET can never quietly return a long-run
 * average under a one-window label.
 *
 * Boundaries are measured from when the live window really started, not from a
 * nominal grid. A window is therefore never SHORTER than the configured length
 * (it is length + however late this call ran), and a late rotation cannot
 * shorten the following window — at the cost of the boundaries drifting against
 * the wall clock, so a long run sees slightly fewer windows than
 * elapsed / length. For a sampled estimator that reports its own measured span,
 * never-shorter-than-configured is the more useful guarantee: it keeps N per
 * window from collapsing after a hiccup. */
void spaceSavingManagerRotate(spaceSavingManager *m, uint64_t now_us) {
    if (!m || m->live_window_length_us == 0) return;
    uint64_t len = m->live_window_length_us;
    uint64_t start_us = m->live->start_us;
    if (now_us < start_us + len) return; /* current window still open */
    if (now_us >= start_us + 2 * len)
        spaceSavingManagerReset(m, now_us); /* too coarse to report: drop it */
    else
        spaceSavingManagerFreeze(m, now_us);
}

void recordSpaceSavingManagerSample(spaceSavingManager *m, sds key, int dbid) {
    if (!m) return;
    recordSpaceSavingWindowSample(m->live, key, dbid);
}

int spaceSavingManagerCount(spaceSavingManager *m) {
    return m ? m->frozen->size : 0;
}

void spaceSavingManagerAt(spaceSavingManager *m, int i, sds *key, int *dbid, uint64_t *count, uint64_t *error) {
    if (!m || i < 0 || i >= m->frozen->size) return;
    spaceSavingSlot *e = &m->frozen->slots[i];
    if (key) *key = e->key;
    if (dbid) *dbid = e->dbid;
    if (count) *count = e->count;
    if (error) *error = e->error;
}

void spaceSavingManagerRemoveIf(spaceSavingManager *m, int (*pred)(sds key, int dbid, void *arg), void *arg) {
    if (!m) return;
    spaceSavingWindowRemoveIf(m->live, pred, arg);
    spaceSavingWindowRemoveIf(m->frozen, pred, arg);
}

uint64_t spaceSavingManagerFrozenTotal(spaceSavingManager *m) {
    return m ? m->frozen->total : 0;
}

void spaceSavingManagerSetLiveSamplingPercentage(spaceSavingManager *m, int sampling_percentage) {
    if (m) m->live->sampling_percentage = sampling_percentage;
}

int spaceSavingManagerFrozenSamplingPercentage(spaceSavingManager *m) {
    return m ? m->frozen->sampling_percentage : 0;
}

/* Real time the last completed window spent accumulating, in microseconds. This
 * is the correct denominator for a rate: it is the window's actual span, which
 * is its configured length plus however late the rotation ran. 0 when there is
 * no completed window yet. */
uint64_t spaceSavingManagerFrozenDurationUs(spaceSavingManager *m) {
    if (!m || m->frozen->end_us <= m->frozen->start_us) return 0;
    return m->frozen->end_us - m->frozen->start_us;
}

/* Reconfigure the manager: reset only the live window (its counts were gathered
 * under the previous config and are no longer comparable) and start a fresh
 * window at `now_us` with the new capacity and window length, while KEEPING the
 * last completed (frozen) window and its sampling config intact so an in-flight
 * query still sees it. Use this instead of releasing/recreating on a config
 * change. */
void spaceSavingManagerReconfigure(spaceSavingManager *m, int new_k, uint64_t new_window_us, uint64_t now_us) {
    if (!m) return;
    int live_pct = m->live->sampling_percentage; /* configuration outlives the data */
    spaceSavingWindowReset(m->live);
    m->live->sampling_percentage = live_pct;
    if (new_k > 0 && new_k != m->live->capacity) {
        spaceSavingWindowResize(m->live, new_k);
        spaceSavingWindowResize(m->frozen, new_k);
    }
    m->live_window_length_us = new_window_us;
    m->live->start_us = now_us;
}
