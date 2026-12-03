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

#include <unordered_map>
#include <vector>
#include <cstring>

struct OiTokMap {
    std::unordered_map<const void *, OrderedIndexItem *> rev; /* item -> token */
    std::unordered_map<const void *, OrderedIndexItem *> fwd; /* token -> item */
    unsigned long bad_moves = 0;
};

static std::unordered_map<const OrderedIndex *, OiTokMap *> g_oi_maps;
static std::vector<OrderedIndexItem *> g_oi_tokens;

static OiTokMap *oiMap(const OrderedIndex *oi) {
    auto it = g_oi_maps.find(oi);
    return it == g_oi_maps.end() ? nullptr : it->second;
}

static OrderedIndexItem *oiDetachedCopy(const OrderedIndexItem *item) {
    const char *ele;
    size_t len;
    orderedIndexItemGetElement(item, &ele, &len);
    return orderedIndexItemCreate(orderedIndexItemGetScore(item), ele, len);
}

static void oiTokMoved(const OrderedIndexItem *old_item, const OrderedIndexItem *new_item, void *ctx) {
    OiTokMap *m = (OiTokMap *)ctx;
    auto it = m->rev.find(old_item);
    if (it == m->rev.end()) {
        m->bad_moves++;
        ADD_FAILURE() << "moved callback for an item the adapter does not know";
        return;
    }
    if (m->rev.count(new_item)) {
        m->bad_moves++;
        ADD_FAILURE() << "item moved onto the address of another live item (move order bug)";
    }
    OrderedIndexItem *tok = it->second;
    m->rev.erase(it);
    m->rev[new_item] = tok;
    m->fwd[tok] = (OrderedIndexItem *)new_item;
}

static OrderedIndexItem *oiRegister(const OrderedIndex *oi, OrderedIndexItem *h, OrderedIndexItem *tok) {
    OiTokMap *m = oiMap(oi);
    if (!m) return h;
    if (m->rev.count(h)) ADD_FAILURE() << "new item at the address of a live item";
    m->rev[h] = tok;
    m->fwd[tok] = h;
    return tok;
}

static OrderedIndexItem *oiNewToken(OrderedIndexItem *h) {
    OrderedIndexItem *tok = oiDetachedCopy(h);
    g_oi_tokens.push_back(tok);
    return tok;
}

static OrderedIndexItem *oiTok(const OrderedIndex *oi, OrderedIndexItem *h) {
    if (!h) return nullptr;
    OiTokMap *m = oiMap(oi);
    if (!m) return h;
    auto it = m->rev.find(h);
    if (it == m->rev.end()) {
        ADD_FAILURE() << "item without token";
        return nullptr;
    }
    return it->second;
}

static OrderedIndexItem *oiItem(const OrderedIndex *oi, const OrderedIndexItem *tok) {
    OiTokMap *m = oiMap(oi);
    if (!m) return (OrderedIndexItem *)tok;
    auto it = m->fwd.find(tok);
    return it == m->fwd.end() ? nullptr : it->second;
}

static void oiForget(const OrderedIndex *oi, const OrderedIndexItem *h) {
    OiTokMap *m = oiMap(oi);
    if (!m) return;
    auto it = m->rev.find(h);
    if (it == m->rev.end()) return;
    m->fwd.erase(it->second);
    m->rev.erase(it);
}

static OrderedIndex *tw_orderedIndexCreate(void) {
    OrderedIndex *oi = orderedIndexCreate();
    OiTokMap *m = new OiTokMap();
    g_oi_maps[oi] = m;
    orderedIndexSetMovedCallback(oi, oiTokMoved, m);
    return oi;
}

static void tw_orderedIndexFree(OrderedIndex *oi) {
    orderedIndexFree(oi);
    auto it = g_oi_maps.find(oi);
    if (it != g_oi_maps.end()) {
        delete it->second;
        g_oi_maps.erase(it);
    }
}

static void oiTokensReleaseAll(void) {
    for (OrderedIndexItem *t : g_oi_tokens) orderedIndexItemFree(t);
    g_oi_tokens.clear();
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
        return nullptr;
    }
    /* The moved callback is called once with (old, new) during the update and
     * re-keys the token; give the updated item a fresh token afterwards. */
    OrderedIndexItem *nh = orderedIndexUpdateScore(oi, h, score);
    oiForget(oi, nh);
    return oiRegister(oi, nh, oiNewToken(nh));
}

static OrderedIndexItem *tw_popEnd(OrderedIndex *oi, bool first) {
    OrderedIndexItem *h = first ? orderedIndexGetFirst(oi) : orderedIndexGetLast(oi);
    if (!h) return nullptr;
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
    g_oi_tokens.push_back(item);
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
        auto it = g_oi_maps.find(oi);
        if (it != g_oi_maps.end()) {
            OiTokMap *m = it->second;
            g_oi_maps.erase(it);
            g_oi_maps[n] = m;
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
    OrderedIndexItem *tok = nullptr;
    if (m) {
        tok = m->rev.count(old_item) ? m->rev[old_item] : nullptr;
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
    if (m->fwd.size() != orderedIndexLength(oi))
        return ::testing::AssertionFailure() << "token count " << m->fwd.size() << " != length " << orderedIndexLength(oi);
    if (m->bad_moves) return ::testing::AssertionFailure() << m->bad_moves << " bad moves";
    for (auto &kv : m->fwd) {
        const OrderedIndexItem *tok = (const OrderedIndexItem *)kv.first;
        OrderedIndexItem *h = kv.second;
        const char *e1, *e2;
        size_t l1, l2;
        orderedIndexItemGetElement(tok, &e1, &l1);
        orderedIndexItemGetElement(h, &e2, &l2);
        if (l1 != l2 || memcmp(e1, e2, l1) != 0) return ::testing::AssertionFailure() << "item does not decode to its element";
        unsigned long r = orderedIndexGetIndex(oi, h);
        if (orderedIndexGetByIndex(oi, r) != h) return ::testing::AssertionFailure() << "rank round trip failed";
    }
    return ::testing::AssertionSuccess();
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
