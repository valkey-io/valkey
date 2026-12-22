/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

/* Small C-style helpers for the test adapters (oi_test_tokens.h and
 * fbtree_test_tokens.h): a map from pointer to pointer on top of the
 * hashtable, and a growing array of pointers. Both use zmalloc, so a test can
 * check that it frees everything. A stored value must not be NULL: a lookup
 * returns NULL for a missing key. */

#ifndef PTR_TEST_UTILS_H
#define PTR_TEST_UTILS_H

#include <stddef.h>

extern "C" {
#include "hashtable.h"
#include "zmalloc.h"
}

typedef struct PtrMapEntry {
    const void *key;
    void *val;
} PtrMapEntry;

static const void *ptrMapEntryKey(const void *entry) {
    return ((const PtrMapEntry *)entry)->key;
}

static void ptrMapEntryFree(void *entry) {
    zfree(entry);
}

/* No hash or compare callback: the key is the pointer and the hashtable hashes
 * and compares the pointer bits. */
static hashtableType ptrMapType = {ptrMapEntryKey, NULL, NULL, NULL, ptrMapEntryFree};

typedef hashtable PtrMap;

static PtrMap *ptrMapCreate(void) {
    return hashtableCreate(&ptrMapType);
}

static void ptrMapRelease(PtrMap *m) {
    hashtableRelease(m);
}

static size_t ptrMapSize(PtrMap *m) {
    return hashtableSize(m);
}

/* The value of key, or NULL. */
static void *ptrMapGet(PtrMap *m, const void *key) {
    void *entry;
    if (!hashtableFind(m, key, &entry)) return NULL;
    return ((PtrMapEntry *)entry)->val;
}

/* Add the key or replace its value. */
static void ptrMapSet(PtrMap *m, const void *key, void *val) {
    void *entry;
    if (hashtableFind(m, key, &entry)) {
        ((PtrMapEntry *)entry)->val = val;
        return;
    }
    PtrMapEntry *e = (PtrMapEntry *)zmalloc(sizeof(PtrMapEntry));
    e->key = key;
    e->val = val;
    bool added = hashtableAdd(m, e);
    if (!added) zfree(e);
}

/* Remove the key. Returns false if it was not there. */
static bool ptrMapDel(PtrMap *m, const void *key) {
    return hashtableDelete(m, key);
}

/* Loop over the entries:
 *   hashtableIterator it; PtrMapEntry *e;
 *   ptrMapIterInit(&it, m);
 *   while ((e = ptrMapIterNext(&it)) != NULL) { ... e->key, e->val ... }
 *   ptrMapIterCleanup(&it);
 * The map must not change during the loop. */
static void ptrMapIterInit(hashtableIterator *it, PtrMap *m) {
    hashtableInitIterator(it, m, 0);
}

static PtrMapEntry *ptrMapIterNext(hashtableIterator *it) {
    void *entry;
    if (!hashtableNext(it, &entry)) return NULL;
    return (PtrMapEntry *)entry;
}

static void ptrMapIterCleanup(hashtableIterator *it) {
    hashtableCleanupIterator(it);
}

/* A growing array of pointers. Start with {NULL, 0, 0}. */
typedef struct PtrVec {
    void **items;
    size_t len;
    size_t cap;
} PtrVec;

static void ptrVecPush(PtrVec *v, void *p) {
    if (v->len == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 64;
        v->items = (void **)zrealloc(v->items, v->cap * sizeof(void *));
    }
    v->items[v->len++] = p;
}

/* Free the array (not the pointers in it) and reset it. */
static void ptrVecClear(PtrVec *v) {
    zfree(v->items);
    v->items = NULL;
    v->len = 0;
    v->cap = 0;
}

#endif /* PTR_TEST_UTILS_H */
