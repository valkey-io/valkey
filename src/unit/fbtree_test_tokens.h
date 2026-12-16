/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

/* Test adapter for the embedded-item fbtree.
 *
 * Item handles are interior pointers into leaves and MOVE on splits,
 * grow, shrink, heap compaction, leaf compaction and defrag. The fbtree
 * tests were written for stable sds item pointers, so this adapter gives each
 * inserted item a stable TOKEN (an sds copy of its key) and keeps
 * token <-> current handle maps per tree through the tree's moved callback,
 * the same way the zset hashtable follows its entries. The wrapped API takes
 * and returns tokens, so the tests keep comparing pointers and reading keys.
 *
 * The moved callback also checks the ordering rule the hashtable needs: a
 * record must never move onto the address of a handle that is still live
 * (an entry matched by old address would then be ambiguous).
 *
 * fbtreeTokensCheck() verifies every live token: its handle decodes to the
 * token's key, the handle is found in the tree, and the rank lookup returns
 * the same handle. It is the "every hashtable entry decodes to its item"
 * check, run from expectValid() and at tear down. */

#ifndef FBTREE_TEST_TOKENS_H
#define FBTREE_TEST_TOKENS_H

#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

extern "C" {
#include "fbtree.h"
#include "sds.h"
#include "zmalloc.h"
}

struct FbtTokMap {
    std::unordered_map<const void *, sds> rev;        /* handle -> token */
    std::unordered_map<const void *, fbtreeItem> fwd; /* token -> handle */
    unsigned long moves = 0;
    unsigned long bad_moves = 0;
    std::unordered_set<sds> tokens; /* owned, freed with the tree */
};

static std::unordered_map<fbtreeIndex *, FbtTokMap *> g_fbt_maps;
static std::vector<sds> g_fbt_tokens;

static FbtTokMap *fbtMap(fbtreeIndex *fbt) {
    auto it = g_fbt_maps.find(fbt);
    return it == g_fbt_maps.end() ? nullptr : it->second;
}

static void fbtTokMoved(const char *old_item, const char *new_item, void *ctx) {
    FbtTokMap *m = (FbtTokMap *)ctx;
    m->moves++;
    auto it = m->rev.find(old_item);
    if (it == m->rev.end()) {
        m->bad_moves++;
        ADD_FAILURE() << "moved callback for a handle the adapter does not know";
        return;
    }
    if (m->rev.count(new_item)) {
        m->bad_moves++;
        ADD_FAILURE() << "record moved onto the address of another live handle (move order bug)";
    }
    sds tok = it->second;
    m->rev.erase(it);
    m->rev[new_item] = tok;
    m->fwd[tok] = (fbtreeItem)(const void *)new_item;
}

static fbtreeIndex *tw_fbtreeCreate(void) {
    fbtreeIndex *fbt = fbtreeCreate();
    FbtTokMap *m = new FbtTokMap();
    g_fbt_maps[fbt] = m;
    fbtreeSetMovedCallback(fbt, fbtTokMoved, m);
    return fbt;
}

static void fbtTokForgetAll(fbtreeIndex *fbt) {
    FbtTokMap *m = fbtMap(fbt);
    if (m) {
        m->rev.clear();
        m->fwd.clear();
    }
}

static void tw_fbtreeEmpty(fbtreeIndex *fbt) {
    fbtreeEmpty(fbt);
    fbtTokForgetAll(fbt);
}

static void tw_fbtreeFree(fbtreeIndex *fbt) {
    fbtreeFree(fbt);
    auto it = g_fbt_maps.find(fbt);
    if (it != g_fbt_maps.end()) {
        for (sds t : it->second->tokens) sdsfree(t);
        delete it->second;
        g_fbt_maps.erase(it);
    }
}

/* Free all tokens (call after the trees are freed, before a leak check). */
static void fbtTokensReleaseAll(void) {
    for (sds t : g_fbt_tokens) sdsfree(t);
    g_fbt_tokens.clear();
}

static sds fbtTok(fbtreeIndex *fbt, fbtreeItem h) {
    if (!h) return nullptr;
    FbtTokMap *m = fbtMap(fbt);
    if (!m) {
        ADD_FAILURE() << "tree without token map";
        return nullptr;
    }
    auto it = m->rev.find(h);
    if (it == m->rev.end()) {
        ADD_FAILURE() << "handle without token";
        return nullptr;
    }
    return it->second;
}

static fbtreeItem fbtHandle(fbtreeIndex *fbt, const char *tok) {
    FbtTokMap *m = fbtMap(fbt);
    if (!m || !tok) return nullptr;
    auto it = m->fwd.find(tok);
    return it == m->fwd.end() ? nullptr : it->second;
}

static void fbtForget(FbtTokMap *m, fbtreeItem h) {
    auto it = m->rev.find(h);
    if (it == m->rev.end()) return;
    m->fwd.erase(it->second);
    m->rev.erase(it);
}

static sds tw_fbtreeInsert(fbtreeIndex *fbt, sds s) {
    FbtTokMap *m = fbtMap(fbt);
    /* The caller's sds becomes the token (the old API kept it as the item),
     * and the tree gets a copy. */
    sds tok = s;
    if (m)
        m->tokens.insert(tok);
    else
        g_fbt_tokens.push_back(tok);
    fbtreeItem h = fbtreeInsert(fbt, sdsnewlen(s, sdslen(s)));
    if (m) {
        if (m->rev.count(h)) ADD_FAILURE() << "insert returned a handle that is still live";
        m->rev[h] = tok;
        m->fwd[tok] = h;
    }
    return tok;
}

static bool tw_fbtreeDelete(fbtreeIndex *fbt, const char *tok) {
    fbtreeItem h = fbtHandle(fbt, tok);
    if (!h) return false;
    FbtTokMap *m = fbtMap(fbt);
    /* Forget first: the delete may move other records (compaction), and the
     * deleted record's address may be reused by a moved one. */
    fbtForget(m, h);
    bool ok = fbtreeDelete(fbt, h);
    if (!ok) ADD_FAILURE() << "delete of a live handle failed";
    return ok;
}

static sds tw_popEnd(fbtreeIndex *fbt, bool min) {
    /* The popped item's token goes to the caller (the old API returned the
     * item sds itself, which the caller frees). */
    fbtreeItem h = min ? fbtreePeekMin(fbt) : fbtreePeekMax(fbt);
    FbtTokMap *m = fbtMap(fbt);
    if (!h || !m) return min ? fbtreePopMin(fbt) : fbtreePopMax(fbt);
    sds tok = m->rev.count(h) ? m->rev[h] : nullptr;
    fbtForget(m, h);
    sds key = min ? fbtreePopMin(fbt) : fbtreePopMax(fbt);
    if (tok && m->tokens.erase(tok)) {
        sdsfree(key);
        return tok;
    }
    return key;
}
static sds tw_fbtreePopMin(fbtreeIndex *fbt) {
    return tw_popEnd(fbt, true);
}
static sds tw_fbtreePopMax(fbtreeIndex *fbt) {
    return tw_popEnd(fbt, false);
}
static const_sds tw_fbtreeGetAtRank(fbtreeIndex *fbt, unsigned long rank) {
    return fbtTok(fbt, fbtreeGetAtRank(fbt, rank));
}
static long tw_fbtreeGetIndexOfItem(fbtreeIndex *fbt, const char *tok) {
    fbtreeItem h = fbtHandle(fbt, tok);
    if (!h) return -1;
    return fbtreeGetIndexOfItem(fbt, h);
}
static const_sds tw_fbtreeNext(fbtreeIterator *it) {
    fbtreeIndex *fbt = fbtreeIteratorGetIndex(it);
    return fbtTok(fbt, fbtreeNext(it));
}
static const_sds tw_fbtreePrev(fbtreeIterator *it) {
    fbtreeIndex *fbt = fbtreeIteratorGetIndex(it);
    return fbtTok(fbt, fbtreePrev(it));
}
static const_sds tw_fbtreePeekNext(fbtreeIterator *it) {
    fbtreeIndex *fbt = fbtreeIteratorGetIndex(it);
    return fbtTok(fbt, fbtreePeekNext(it));
}
static const_sds tw_fbtreePeekPrev(fbtreeIterator *it) {
    fbtreeIndex *fbt = fbtreeIteratorGetIndex(it);
    return fbtTok(fbt, fbtreePeekPrev(it));
}

struct FbtRangeCtx {
    fbtreeIndex *fbt;
    void (*cb)(sds item, void *ctx);
    void *ctx;
};
static void fbtRangeCb(fbtreeItem h, void *c) {
    FbtRangeCtx *rc = (FbtRangeCtx *)c;
    FbtTokMap *m = fbtMap(rc->fbt);
    sds tok = fbtTok(rc->fbt, h);
    if (m) fbtForget(m, h);
    if (rc->cb) rc->cb(tok, rc->ctx);
}
static unsigned long tw_fbtreeDeleteRangeByRank(fbtreeIndex *fbt, unsigned long s, unsigned long e, void (*cb)(sds, void *), void *ctx) {
    FbtRangeCtx rc = {fbt, cb, ctx};
    return fbtreeDeleteRangeByRank(fbt, s, e, fbtRangeCb, &rc);
}
static unsigned long tw_fbtreeDeleteRangeByScore(fbtreeIndex *fbt, const char *mn, const char *mx, int mn_ex, int mx_ex, void (*cb)(sds, void *), void *ctx) {
    FbtRangeCtx rc = {fbt, cb, ctx};
    return fbtreeDeleteRangeByScore(fbt, mn, mx, mn_ex, mx_ex, fbtRangeCb, &rc);
}
static unsigned long tw_fbtreeDeleteRangeByValue(fbtreeIndex *fbt, const_sds mn, const_sds mx, int mn_ex, int mx_ex, void (*cb)(sds, void *), void *ctx) {
    FbtRangeCtx rc = {fbt, cb, ctx};
    return fbtreeDeleteRangeByValue(fbt, mn, mx, mn_ex, mx_ex, fbtRangeCb, &rc);
}

struct FbtDefragCtx {
    fbtreeIndex *fbt;
    void (*cb)(sds old_item, sds new_item, void *ctx);
    void *ctx;
};
static void fbtDefragCb(const char *old_item, const char *new_item, void *c) {
    FbtDefragCtx *dc = (FbtDefragCtx *)c;
    FbtTokMap *m = fbtMap(dc->fbt);
    sds tok = nullptr;
    if (m) {
        tok = m->rev.count(old_item) ? m->rev[old_item] : nullptr;
        fbtTokMoved(old_item, new_item, m);
    }
    if (dc->cb) dc->cb(tok, tok, dc->ctx);
}
static unsigned long tw_fbtreeDefragScan(fbtreeIndex *fbt, unsigned long cursor, void (*cb)(sds, sds, void *), void *ctx, void *(*defragfn)(void *)) {
    FbtDefragCtx dc = {fbt, cb, ctx};
    return fbtreeDefragScan(fbt, cursor, fbtDefragCb, &dc, defragfn);
}

/* Every live token decodes, is found, and round-trips through its rank. */
static ::testing::AssertionResult fbtreeTokensCheck(fbtreeIndex *fbt) {
    FbtTokMap *m = fbtMap(fbt);
    if (!m) return ::testing::AssertionSuccess();
    if (m->fwd.size() != fbtreeLength(fbt))
        return ::testing::AssertionFailure() << "token count " << m->fwd.size() << " != tree length " << fbtreeLength(fbt);
    if (m->bad_moves) return ::testing::AssertionFailure() << m->bad_moves << " bad moves";
    for (auto &kv : m->fwd) {
        sds tok = (sds)kv.first;
        fbtreeItem h = kv.second;
        size_t len;
        const char *k = fbtreeItemGetKey(h, &len);
        if (len != sdslen(tok) || memcmp(k, tok, len) != 0)
            return ::testing::AssertionFailure() << "handle does not decode to its key";
        long r = fbtreeGetIndexOfItem(fbt, h);
        if (r < 0) return ::testing::AssertionFailure() << "handle not found in the tree";
        if (fbtreeGetAtRank(fbt, (unsigned long)r) != h) return ::testing::AssertionFailure() << "rank lookup returns another handle";
    }
    return ::testing::AssertionSuccess();
}

/* Real-API access for the adapter-aware tests. */
static inline fbtreeItem fbtreeRealHandle(fbtreeIndex *fbt, const char *tok) {
    return fbtHandle(fbt, tok);
}

/* Unwrapped access to the real handle API, for tests that drive it directly. */
static inline fbtreeItem real_fbtreeGetAtRank(fbtreeIndex *fbt, unsigned long r) {
    return fbtreeGetAtRank(fbt, r);
}
static inline long real_fbtreeGetIndexOfItem(fbtreeIndex *fbt, fbtreeItem h) {
    return fbtreeGetIndexOfItem(fbt, h);
}

#define fbtreeCreate tw_fbtreeCreate
#define fbtreeEmpty tw_fbtreeEmpty
#define fbtreeFree tw_fbtreeFree
#define fbtreeInsert tw_fbtreeInsert
#define fbtreeDelete tw_fbtreeDelete
#define fbtreePopMin tw_fbtreePopMin
#define fbtreePopMax tw_fbtreePopMax
#define fbtreeGetAtRank tw_fbtreeGetAtRank
#define fbtreeGetIndexOfItem tw_fbtreeGetIndexOfItem
#define fbtreeNext tw_fbtreeNext
#define fbtreePrev tw_fbtreePrev
#define fbtreePeekNext tw_fbtreePeekNext
#define fbtreePeekPrev tw_fbtreePeekPrev
#define fbtreeDeleteRangeByRank tw_fbtreeDeleteRangeByRank
#define fbtreeDeleteRangeByScore tw_fbtreeDeleteRangeByScore
#define fbtreeDeleteRangeByValue tw_fbtreeDeleteRangeByValue
#define fbtreeDefragScan tw_fbtreeDefragScan

#endif /* FBTREE_TEST_TOKENS_H */
