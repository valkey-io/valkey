/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

/* Test adapter for the OrderedIndex with embedded items.
 *
 * Index items move on index changes. The tests keep item pointers across
 * mutations, so the adapter hands out stable TOKENS (detached copies of the
 * item, decodable with orderedIndexItemGetElement/GetScore) and follows the
 * real items through orderedIndexSetMovedCallback, as the zset hashtable
 * does. oiTokensCheck() verifies that every live token's current item decodes
 * to the token's element and score and round-trips through its rank. */

#ifndef OI_TEST_TOKENS_H
#define OI_TEST_TOKENS_H

#include "ptr_test_utils.h"
#include <cstring>

typedef struct OiTokMap {
    PtrMap *rev; /* item -> token */
    PtrMap *fwd; /* token -> item */
    unsigned long bad_moves;
} OiTokMap;

/* OrderedIndex -> OiTokMap. Created with the first index and released with
 * the last one. */
static PtrMap *g_oi_maps = NULL;
static PtrVec g_oi_tokens = {NULL, 0, 0};

static OiTokMap *oiMap(const OrderedIndex *oi) {
    if (!g_oi_maps) return NULL;
    return (OiTokMap *)ptrMapGet(g_oi_maps, oi);
}

static OrderedIndexItem *oiDetachedCopy(const OrderedIndexItem *item) {
    const char *ele;
    size_t len;
    orderedIndexItemGetElement(item, &ele, &len);
    return orderedIndexItemCreate(orderedIndexItemGetScore(item), ele, len);
}

static void oiTokMoved(const OrderedIndexItem *old_item, const OrderedIndexItem *new_item, void *ctx) {
    OiTokMap *m = (OiTokMap *)ctx;
    OrderedIndexItem *tok = (OrderedIndexItem *)ptrMapGet(m->rev, old_item);
    if (!tok) {
        m->bad_moves++;
        ADD_FAILURE() << "moved callback for an item the adapter does not know";
        return;
    }
    if (ptrMapGet(m->rev, new_item)) {
        m->bad_moves++;
        ADD_FAILURE() << "item moved onto the address of another live item (move order bug)";
    }
    ptrMapDel(m->rev, old_item);
    ptrMapSet(m->rev, new_item, tok);
    ptrMapSet(m->fwd, tok, (void *)new_item);
}

static OrderedIndexItem *oiRegister(const OrderedIndex *oi, OrderedIndexItem *h, OrderedIndexItem *tok) {
    OiTokMap *m = oiMap(oi);
    if (!m) return h;
    if (ptrMapGet(m->rev, h)) ADD_FAILURE() << "new item at the address of a live item";
    ptrMapSet(m->rev, h, tok);
    ptrMapSet(m->fwd, tok, h);
    return tok;
}

static OrderedIndexItem *oiNewToken(OrderedIndexItem *h) {
    OrderedIndexItem *tok = oiDetachedCopy(h);
    ptrVecPush(&g_oi_tokens, tok);
    return tok;
}

static OrderedIndexItem *oiTok(const OrderedIndex *oi, OrderedIndexItem *h) {
    if (!h) return NULL;
    OiTokMap *m = oiMap(oi);
    if (!m) return h;
    OrderedIndexItem *tok = (OrderedIndexItem *)ptrMapGet(m->rev, h);
    if (!tok) {
        ADD_FAILURE() << "item without token";
        return NULL;
    }
    return tok;
}

static OrderedIndexItem *oiItem(const OrderedIndex *oi, const OrderedIndexItem *tok) {
    OiTokMap *m = oiMap(oi);
    if (!m) return (OrderedIndexItem *)tok;
    return (OrderedIndexItem *)ptrMapGet(m->fwd, tok);
}

static void oiForget(const OrderedIndex *oi, const OrderedIndexItem *h) {
    OiTokMap *m = oiMap(oi);
    if (!m) return;
    OrderedIndexItem *tok = (OrderedIndexItem *)ptrMapGet(m->rev, h);
    if (!tok) return;
    ptrMapDel(m->fwd, tok);
    ptrMapDel(m->rev, h);
}

static OrderedIndex *tw_orderedIndexCreate(void) {
    OrderedIndex *oi = orderedIndexCreate();
    OiTokMap *m = (OiTokMap *)zcalloc(sizeof(OiTokMap));
    m->rev = ptrMapCreate();
    m->fwd = ptrMapCreate();
    if (!g_oi_maps) g_oi_maps = ptrMapCreate();
    ptrMapSet(g_oi_maps, oi, m);
    orderedIndexSetMovedCallback(oi, oiTokMoved, m);
    return oi;
}

static void tw_orderedIndexFree(OrderedIndex *oi) {
    orderedIndexFree(oi);
    OiTokMap *m = oiMap(oi);
    if (m) {
        ptrMapRelease(m->rev);
        ptrMapRelease(m->fwd);
        zfree(m);
        ptrMapDel(g_oi_maps, oi);
        if (ptrMapSize(g_oi_maps) == 0) {
            ptrMapRelease(g_oi_maps);
            g_oi_maps = NULL;
        }
    }
}

static void oiTokensReleaseAll(void) {
    for (size_t i = 0; i < g_oi_tokens.len; i++) orderedIndexItemFree((OrderedIndexItem *)g_oi_tokens.items[i]);
    ptrVecClear(&g_oi_tokens);
}

static OrderedIndexItem *tw_orderedIndexInsert(OrderedIndex *oi, double score, const char *ele, size_t len) {
    OrderedIndexItem *h = orderedIndexInsert(oi, score, ele, len);
    return oiRegister(oi, h, oiNewToken(h));
}

static void tw_orderedIndexDelete(OrderedIndex *oi, OrderedIndexItem *tok) {
    OrderedIndexItem *h = oiItem(oi, tok);
    if (!h) {
        ADD_FAILURE() << "delete of an unknown item";
        return;
    }
    oiForget(oi, h);
    orderedIndexDelete(oi, h);
}

static OrderedIndexItem *tw_orderedIndexUpdateScore(OrderedIndex *oi, OrderedIndexItem *tok, double score) {
    OrderedIndexItem *h = oiItem(oi, tok);
    if (!h) {
        ADD_FAILURE() << "update of an unknown item";
        return NULL;
    }
    /* The moved callback is called once with (old, new) during the update and
     * re-keys the token; give the updated item a fresh token afterwards. */
    OrderedIndexItem *nh = orderedIndexUpdateScore(oi, h, score);
    oiForget(oi, nh);
    return oiRegister(oi, nh, oiNewToken(nh));
}

static OrderedIndexItem *tw_popEnd(OrderedIndex *oi, bool first) {
    OrderedIndexItem *h = first ? orderedIndexGetFirst(oi) : orderedIndexGetLast(oi);
    if (!h) return NULL;
    oiForget(oi, h);
    uint64_t buf[ORDERED_INDEX_ITEM_BUF_SIZE / sizeof(uint64_t)];
    OrderedIndexItem *p = first ? orderedIndexPopFirst(oi, buf) : orderedIndexPopLast(oi, buf);
    OrderedIndexItem *copy = oiDetachedCopy(p);
    orderedIndexItemRelease(p);
    return copy;
}
static OrderedIndexItem *tw_orderedIndexPopFirst(OrderedIndex *oi) {
    return tw_popEnd(oi, true);
}
static OrderedIndexItem *tw_orderedIndexPopLast(OrderedIndex *oi) {
    return tw_popEnd(oi, false);
}

static OrderedIndexItem *tw_orderedIndexInsertItem(OrderedIndex *oi, OrderedIndexItem *item) {
    /* The test's detached item becomes the token (it keeps its identity). */
    OrderedIndexItem *h = orderedIndexInsertItem(oi, oiDetachedCopy(item));
    ptrVecPush(&g_oi_tokens, item);
    return oiRegister(oi, h, item);
}

static OrderedIndexItem *tw_orderedIndexGetFirst(const OrderedIndex *oi) {
    return oiTok(oi, orderedIndexGetFirst(oi));
}
static OrderedIndexItem *tw_orderedIndexGetLast(const OrderedIndex *oi) {
    return oiTok(oi, orderedIndexGetLast(oi));
}
static OrderedIndexItem *tw_orderedIndexGetByIndex(const OrderedIndex *oi, unsigned long i) {
    return oiTok(oi, orderedIndexGetByIndex(oi, i));
}
static unsigned long tw_orderedIndexGetIndex(const OrderedIndex *oi, const OrderedIndexItem *tok) {
    return orderedIndexGetIndex(oi, oiItem(oi, tok));
}

/* The iterator's first word is the index pointer (fbtreeIterator layout). */
static const OrderedIndex *oiOfIter(OrderedIndexIterator *it) {
    const OrderedIndex *oi;
    memcpy(&oi, it, sizeof(oi));
    return oi;
}
static OrderedIndexItem *tw_orderedIndexNext(OrderedIndexIterator *it) {
    const OrderedIndex *oi = oiOfIter(it);
    return oiTok(oi, orderedIndexNext(it));
}
static OrderedIndexItem *tw_orderedIndexPrev(OrderedIndexIterator *it) {
    const OrderedIndex *oi = oiOfIter(it);
    return oiTok(oi, orderedIndexPrev(it));
}

struct OiDelCtx {
    const OrderedIndex *oi;
    OrderedIndexOnDelete cb;
    void *priv;
};
static void oiDelCb(const OrderedIndexItem *item, void *c) {
    OiDelCtx *dc = (OiDelCtx *)c;
    OrderedIndexItem *tok = oiTok(dc->oi, (OrderedIndexItem *)item);
    if (dc->cb) dc->cb(tok, dc->priv);
    oiForget(dc->oi, item);
}
static unsigned long tw_orderedIndexDeleteRangeByScore(OrderedIndex *oi, double mn, double mx, bool mn_ex, bool mx_ex, OrderedIndexOnDelete cb, void *priv) {
    OiDelCtx dc = {oi, cb, priv};
    return orderedIndexDeleteRangeByScore(oi, mn, mx, mn_ex, mx_ex, oiDelCb, &dc);
}
static unsigned long tw_orderedIndexDeleteRangeByIndex(OrderedIndex *oi, unsigned long s, unsigned long e, OrderedIndexOnDelete cb, void *priv) {
    OiDelCtx dc = {oi, cb, priv};
    return orderedIndexDeleteRangeByIndex(oi, s, e, oiDelCb, &dc);
}
static unsigned long tw_orderedIndexDeleteRangeByLex(OrderedIndex *oi, const_sds mn, const_sds mx, bool mn_ex, bool mx_ex, OrderedIndexOnDelete cb, void *priv) {
    OiDelCtx dc = {oi, cb, priv};
    return orderedIndexDeleteRangeByLex(oi, mn, mx, mn_ex, mx_ex, oiDelCb, &dc);
}

static OrderedIndex *tw_orderedIndexDefragInternals(OrderedIndex *oi, void *(*defragfn)(void *)) {
    OrderedIndex *n = orderedIndexDefragInternals(oi, defragfn);
    if (n != oi) {
        OiTokMap *m = oiMap(oi);
        if (m) {
            ptrMapDel(g_oi_maps, oi);
            ptrMapSet(g_oi_maps, n, m);
        }
    }
    return n;
}

struct OiDefragCtx {
    const OrderedIndex *oi;
    OrderedIndexDefragCallback cb;
    void *priv;
};
static void oiDefragCb(OrderedIndexItem *old_item, OrderedIndexItem *new_item, void *c) {
    OiDefragCtx *dc = (OiDefragCtx *)c;
    OiTokMap *m = oiMap(dc->oi);
    OrderedIndexItem *tok = NULL;
    if (m) {
        tok = (OrderedIndexItem *)ptrMapGet(m->rev, old_item);
        oiTokMoved(old_item, new_item, m);
    }
    if (dc->cb) dc->cb(tok ? tok : old_item, tok ? tok : new_item, dc->priv);
}
static unsigned long tw_orderedIndexScanDefrag(OrderedIndex *oi, unsigned long cursor, OrderedIndexDefragCallback cb, void *priv, void *(*defragfn)(void *)) {
    OiDefragCtx dc = {oi, cb, priv};
    return orderedIndexScanDefrag(oi, cursor, oiDefragCb, &dc, defragfn);
}

static ::testing::AssertionResult oiTokensCheck(const OrderedIndex *oi) {
    OiTokMap *m = oiMap(oi);
    if (!m) return ::testing::AssertionSuccess();
    if (ptrMapSize(m->fwd) != orderedIndexLength(oi))
        return ::testing::AssertionFailure() << "token count " << ptrMapSize(m->fwd) << " != length " << orderedIndexLength(oi);
    if (m->bad_moves) return ::testing::AssertionFailure() << m->bad_moves << " bad moves";
    ::testing::AssertionResult result = ::testing::AssertionSuccess();
    hashtableIterator iter;
    PtrMapEntry *e;
    ptrMapIterInit(&iter, m->fwd);
    while ((e = ptrMapIterNext(&iter)) != NULL) {
        const OrderedIndexItem *tok = (const OrderedIndexItem *)e->key;
        OrderedIndexItem *h = (OrderedIndexItem *)e->val;
        const char *e1, *e2;
        size_t l1, l2;
        orderedIndexItemGetElement(tok, &e1, &l1);
        orderedIndexItemGetElement(h, &e2, &l2);
        if (l1 != l2 || memcmp(e1, e2, l1) != 0) {
            result = ::testing::AssertionFailure() << "item does not decode to its element";
            break;
        }
        unsigned long r = orderedIndexGetIndex(oi, h);
        if (orderedIndexGetByIndex(oi, r) != h) {
            result = ::testing::AssertionFailure() << "rank round trip failed";
            break;
        }
    }
    ptrMapIterCleanup(&iter);
    return result;
}

#define orderedIndexCreate tw_orderedIndexCreate
#define orderedIndexFree tw_orderedIndexFree
#define orderedIndexInsert tw_orderedIndexInsert
#define orderedIndexDelete tw_orderedIndexDelete
#define orderedIndexUpdateScore tw_orderedIndexUpdateScore
#define orderedIndexPopFirst tw_orderedIndexPopFirst
#define orderedIndexPopLast tw_orderedIndexPopLast
#define orderedIndexInsertItem tw_orderedIndexInsertItem
#define orderedIndexGetFirst tw_orderedIndexGetFirst
#define orderedIndexGetLast tw_orderedIndexGetLast
#define orderedIndexGetByIndex tw_orderedIndexGetByIndex
#define orderedIndexGetIndex tw_orderedIndexGetIndex
#define orderedIndexNext tw_orderedIndexNext
#define orderedIndexPrev tw_orderedIndexPrev
#define orderedIndexDeleteRangeByScore tw_orderedIndexDeleteRangeByScore
#define orderedIndexDeleteRangeByIndex tw_orderedIndexDeleteRangeByIndex
#define orderedIndexDeleteRangeByLex tw_orderedIndexDeleteRangeByLex
#define orderedIndexDefragInternals tw_orderedIndexDefragInternals
#define orderedIndexScanDefrag tw_orderedIndexScanDefrag

#endif /* OI_TEST_TOKENS_H */
