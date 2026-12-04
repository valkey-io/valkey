/* Feature B-Tree: a cache-optimized B+tree for sorted binary strings.
 * This is a general-purpose data structure - zset-specific logic is in ordered_index.c
 *
 * Items are embedded in the leaves (see fbtree_internal.h and
 * fbtree_item.h). An item handle is an interior pointer into its leaf. Any
 * operation that moves a record reports (old, new) through the moved callback
 * before the tree changes anything else, so a companion table that stores
 * handles (the zset hashtable) can follow. Inner node anchors are handles of
 * the last record of each child, so every record move that changes a leaf's
 * last handle re-publishes the anchor along the descent path. */

#include <stddef.h>
#include <stdarg.h>
#include <stdbool.h>
#include <string.h>
#include <inttypes.h>
#include <stdio.h>
#include "serverassert.h"
#include "config.h"
#include "fbtree.h"
#include "fbtree_internal.h"
#include "zmalloc.h"
#include "sds.h"

static_assert(FBTREE_ITEM_BUF_SIZE >= FBTREE_ITEM_MAX_RECORD && FBTREE_ITEM_BUF_SIZE >= FBTREE_ITEM_ESC_RECORD,
              "pop buffer must hold the largest record");

/* A key about to be inserted. esc != NULL iff the key is long (escaped): then
 * k.p == esc and the record takes ownership of esc. */
typedef struct {
    fbKey k;
    sds esc;
    size_t recsz;                         /* size of the encoded record in rec */
    char rec[FBTREE_ITEM_MAX_RECORD]; /* the record to store */
} newKey;

static inline fbKey sdsKey(const_sds s) {
    fbKey k = {s, sdslen(s)};
    return k;
}

typedef enum {
    ITER_AT_POSITION,  /* Positioned at a valid element */
    ITER_BEFORE_START, /* Positioned before first element (fbtreePrev returns NULL, fbtreeNext works) */
    ITER_PAST_END,     /* Positioned past last element (fbtreeNext returns NULL, fbtreePrev works) */
} IterState;

/* may_alias is required: fbtreeIterator is declared as uint64_t[3] and
 * iteratorFromOpaque() accesses it through this struct type. Without the
 * attribute that access violates strict aliasing, and gcc 15 with LTO
 * miscompiles fbtreeSeekToRank on musl toolchains (seek stores elided,
 * iterator behaves as never seeked). Do not remove. */
typedef struct __attribute__((may_alias)) {
    fbtreeIndex *fbt;
    leafNode *current_leaf;
    uint8_t current_index;
    uint8_t leaf_count;
    IterState state;
} iter;

static_assert(sizeof(fbtreeIterator) >= sizeof(iter), "Opaque iterator size check");
static_assert(LEAF_MAX_ITEMS <= 255, "iterator indexes are 8 bit");

typedef struct {
    rec_t updated_anchor;  /* New high key of the child if it changed (or its handle moved) */
    node *new_node;        /* Pointer to new child node to insert (node split happened) */
    rec_t new_node_anchor; /* Pointer to new node's anchor (node split happened) */
    rec_t inserted_item;   /* Handle of the newly inserted item */
    node *replaced;        /* Non-NULL when the child node was replaced by another node (an inner node
                            * moved to a bigger class, or a leaf prepend put a new leaf in front): the
                            * caller must store it in the parent's children[] slot (or fbt->root) */
} insertResult;

/* Hint for optimized tree traversal - allows skipping inner node searches */
typedef enum {
    HINT_NONE,     /* No hint - use normal search */
    HINT_LEFTMOST, /* Traverse to leftmost child at each level */
    HINT_RIGHTMOST /* Traverse to rightmost child at each level */
} TraversalHint;

typedef struct {
    rec_t updated_anchor; /* New high key if it changed (or its handle moved) */
    bool delete_executed; /* True if key was found and deleted, False if not found no-op */
    node *replaced;       /* Non-NULL when the leaf was rebuilt into another block (shrink): the caller
                           * stores it in the parent's children[] slot (or fbt->root) */
} deleteResult;

/* Conversion from user-facing opaque iterator type to internal struct */
static inline iter *iteratorFromOpaque(fbtreeIterator *iterator) {
    return (iter *)(void *)iterator;
}


node **fbtreeInnerChildren(innerNode *inner) {
    return innerChildren(inner);
}
size_t *fbtreeInnerSizes(innerNode *inner) {
    return innerSizes(inner);
}

static void innerNodeFreePrefix(innerNode *inner) {
    if (innerNodeHasLongPrefix(inner)) {
        char **ptr = (char **)(void *)&innerPrefixBuf(inner)[LONG_PREFIX_PTR_OFFSET];
        zfree(*ptr);
    }
}

static void innerNodeSetPrefix(innerNode *inner, const char *data, size_t len) {
    innerNodeFreePrefix(inner);
    inner->prefix_len = len;
    if (len > innerEmbed(inner)) {
        char **ptr = (char **)(void *)&innerPrefixBuf(inner)[LONG_PREFIX_PTR_OFFSET];
        *ptr = zmalloc(len);
        memcpy(*ptr, data, len);
    } else if (len > 0) {
        memcpy(innerPrefixBuf(inner), data, len);
    }
}

static innerNode *innerNodeCreate(int cls) {
    assert(cls >= 0 && cls < INNER_NUM_CLASSES);
    /* zcalloc zeroes all fields: is_leaf defaults to false (0), prefix_len 0. */
    innerNode *inner = zcalloc(inner_classes[cls].bytes);
    inner->header.cls = (uint8_t)cls;
    return inner;
}

/* ---- Leaf records ---- */

/* Leaf shrink and leaf compaction run only when allowed (see
 * fbtreeSetCompactionAllowed). */
static bool compaction_allowed = true;

long long fbtree_moves[FBTREE_MOVE_REASONS];
int fbtree_move_reason = FBTREE_MOVE_OTHER;

/* Report the moves of all records of a rebuilt leaf (old block still
 * allocated), one per-record hook call each. */
void fbtNotifyMovedBatch(fbtreeIndex *fbt, rec_t *olds, rec_t *news, int n) {
    fbtree_moves[fbtree_move_reason] += n;
    if (fbt->tracked) {
        for (int i = 0; i < n; i++) {
            if (olds[i] == fbt->tracked) {
                fbt->tracked = news[i];
                break;
            }
        }
    }
    if (fbt->moved) {
        for (int i = 0; i < n; i++) fbt->moved(olds[i], news[i], fbt->moved_ctx);
    }
}


/* Leaves are plain blocks of a natural size class (zmalloc of exactly the
 * class size), no alignment needed: the tree never derives a leaf from a
 * handle. */
static leafNode *leafNodeCreate(fbtreeIndex *fbt, int cls) {
    assert(cls >= 0 && cls < LEAF_NUM_CLASSES);
    size_t cap = leaf_class_bytes[cls];
    leafNode *leaf = zmalloc(cap);
    /* Leaf classes are multiples of 16 and blocks are at least 8-aligned, so a
     * block copy or relocation keeps the 8-alignment of escape pointers (needed
     * in a sanitizer build, see FBTREE_ESC_ALIGNED). */
    assert(((uintptr_t)leaf & 7) == 0);
    memset(leaf, 0, LEAF_HDR);
    leaf->header.is_leaf = true;
    leaf->header.cls = (uint8_t)cls;
    leaf->top = (uint16_t)cap;
    fbt->num_leaves++;
    fbt->leaf_bytes += cap;
    return leaf;
}

static inline size_t newKeyRecSize(const newKey *nk) {
    return nk->recsz;
}
/* Bytes a record of size `rec` costs in a leaf (record + offset slot). */
static inline size_t slotCost(size_t rec) {
    return rec + 2;
}
static inline bool leafCanFit(const leafNode *l, size_t rec) {
    return l->header.num_items < LEAF_MAX_ITEMS && leafFreeTotal(l) >= slotCost(rec);
}

/* A freed record at heap offset `start` (header included) of `sz` bytes. */
static inline void leafPushHole(leafNode *leaf, size_t start, size_t sz) {
    char *h = (char *)leaf + start;
    put16(h, (uint16_t)sz);
    put16(h + 2, leaf->holes);
    leaf->holes = (uint16_t)start;
}

/* First hole of exactly `sz` bytes or at least sz + 4 (the rest stays a
 * hole), unlinked from the list; NULL if none. */
static char *leafTakeHole(leafNode *leaf, size_t sz) {
    uint16_t *prevp = &leaf->holes;
    char *prevfield = NULL;
    uint16_t cur = leaf->holes;
    while (cur) {
        char *h = (char *)leaf + cur;
        uint16_t hs = get16(h), hn = get16(h + 2);
        if (hs == sz || hs >= sz + 4) {
            uint16_t nxt = hn;
            if (hs != sz) {
                uint16_t rest = (uint16_t)(cur + sz);
                put16((char *)leaf + rest, (uint16_t)(hs - sz));
                put16((char *)leaf + rest + 2, hn);
                nxt = rest;
            }
            if (prevfield)
                put16(prevfield, nxt);
            else
                *prevp = nxt;
            return h;
        }
        prevfield = h + 2;
        cur = hn;
    }
    return NULL;
}

/* Slide every record to the end of the block, closing holes. Records move in
 * DECREASING address order: each new address is >= the old one, so a record
 * moved earlier in the pass never lands on the old address of one moved
 * later. That is the order the moved callback needs (it matches table entries
 * by old address). Returns true if any record moved. */
static bool leafCompactHeap(fbtreeIndex *fbt, leafNode *leaf) {
    int n = leaf->header.num_items;
    uint8_t order[LEAF_MAX_ITEMS];
    for (int i = 0; i < n; i++) {
        uint8_t v = (uint8_t)i;
        int j = i - 1;
        while (j >= 0 && leaf->offs[order[j]] < leaf->offs[v]) {
            order[j + 1] = order[j];
            j--;
        }
        order[j + 1] = v;
    }
    size_t dst = leafCap(leaf);
    bool moved = false;
    rec_t olds[LEAF_MAX_ITEMS], news[LEAF_MAX_ITEMS];
    int nm = 0;
    for (int x = 0; x < n; x++) {
        int i = order[x];
        rec_t h = leafItemAt(leaf, i);
        size_t hdr = fbtreeItemHdr(h);
        size_t sz = fbtreeItemRecordSize(h);
        size_t start = leaf->offs[i] - hdr;
        size_t nstart = dst - sz;
        if (nstart != start) {
            fbtreeItemCopyRecord((char *)leaf + nstart, h, hdr, sz);
            leaf->offs[i] = (uint16_t)(nstart + hdr);
            olds[nm] = h;
            news[nm] = (char *)leaf + nstart + hdr;
            nm++;
            moved = true;
        }
        dst = nstart;
    }
    leaf->top = (uint16_t)dst;
    leaf->holes = 0;
    /* One batch in move order: a later old address is never an earlier new one. */
    if (nm) WITH_REASON(FBTREE_MOVE_HEAP, fbtNotifyMovedBatch(fbt, olds, news, nm));
    return moved;
}

/* Reserve `sz` heap bytes (the caller checked leafCanFit). Compacts the heap
 * first if the free gap is too small; sets *moved when records moved. */
static char *leafReserve(fbtreeIndex *fbt, leafNode *leaf, size_t sz, bool *moved) {
    if (leafFreeContig(leaf) < slotCost(sz)) {
        /* Reuse a hole (only the 2 B offset slot must fit the gap), else compact. */
        if (leaf->holes && leafFreeContig(leaf) >= 2) {
            char *h = leafTakeHole(leaf, sz);
            if (h) {
                leaf->live += (uint16_t)sz;
                return h;
            }
        }
        if (leafCompactHeap(fbt, leaf)) *moved = true;
    }
    assert(leafFreeContig(leaf) >= slotCost(sz));
    leaf->top -= (uint16_t)sz;
    leaf->live += (uint16_t)sz;
    return (char *)leaf + leaf->top;
}

static void leafInsertOff(leafNode *leaf, int idx, rec_t h) {
    int n = leaf->header.num_items;
    memmove(&leaf->offs[idx + 1], &leaf->offs[idx], (size_t)(n - idx) * sizeof(uint16_t));
    leaf->offs[idx] = (uint16_t)(h - (const char *)leaf);
    leaf->header.num_items++;
}

/* Write a new key at position idx. The new record is not reported as moved. */
static rec_t leafPutKey(fbtreeIndex *fbt, leafNode *leaf, int idx, const newKey *nk, bool *moved) {
    char *dst = leafReserve(fbt, leaf, newKeyRecSize(nk), moved);
    size_t hdr = nk->k.len > FBTREE_EMBED_MAX_KEY ? 2 : fbtreeItemHdrForKey(nk->k.len);
    fbtreeItemCopyRecord(dst, nk->rec + hdr, hdr, nk->recsz);
    rec_t h = dst + hdr;
    leafInsertOff(leaf, idx, h);
    return h;
}

/* Remove slots [i, j). Records become holes; with free_records an escaped
 * key is freed too (otherwise its ownership went with a copy). */
static void leafDropRange(leafNode *leaf, int i, int j, bool free_records) {
    int n = leaf->header.num_items;
    assert(0 <= i && i <= j && j <= n);
    for (int x = i; x < j; x++) {
        rec_t h = leafItemAt(leaf, x);
        size_t sz = fbtreeItemRecordSize(h);
        if (free_records && fbtreeItemIsEscape(h)) sdsfree(fbtreeItemEscapeSds(h));
        leaf->live -= (uint16_t)sz;
        size_t start = (size_t)leaf->offs[x] - fbtreeItemHdr(h);
        if (start == leaf->top)
            leaf->top += (uint16_t)sz;
        else if (sz >= 4)
            leafPushHole(leaf, start, sz); /* records under 4 B (test keys only; zset keys are >= 8 B) stay unlisted until a compaction */
    }
    memmove(&leaf->offs[i], &leaf->offs[j], (size_t)(n - j) * sizeof(uint16_t));
    leaf->header.num_items = (uint8_t)(n - (j - i));
    if (leaf->header.num_items == 0) {
        leaf->top = (uint16_t)leafCap(leaf);
        leaf->live = 0;
        leaf->holes = 0;
    }
}

static void leafFreeRecords(leafNode *leaf) {
    for (int i = 0; i < leaf->header.num_items; i++) {
        rec_t h = leafItemAt(leaf, i);
        if (fbtreeItemIsEscape(h)) sdsfree(fbtreeItemEscapeSds(h));
    }
}

fbtreeIndex *fbtreeCreate(void) {
    fbtreeIndex *fbt = zmalloc(sizeof(*fbt));
    fbt->root = NULL;
    fbt->leftmost_leaf = NULL;
    fbt->rightmost_leaf = NULL;
    fbt->num_leaves = 0;
    fbt->leaf_bytes = 0;
    fbt->moved = NULL;
    fbt->moved_ctx = NULL;
    fbt->tracked = NULL;
    return fbt;
}

void fbtreeSetMovedCallback(fbtreeIndex *fbt, void (*moved)(const char *old_item, const char *new_item, void *ctx), void *ctx) {
    fbt->moved = moved;
    fbt->moved_ctx = ctx;
}

/* Internal callback type for items being deleted (fbtreeDeleteFn takes the
 * opaque handle). */
typedef fbtreeDeleteFn fbtreeItemCallback;

/* Free a single, already-detached node, maintaining the leaf counter. */
static void freeNode(fbtreeIndex *fbt, node *n) {
    if (n->is_leaf) {
        fbt->num_leaves--;
        fbt->leaf_bytes -= leafCap((leafNode *)n);
    }
    zfree(n);
}

/* Copy all records of `leaf` into a new block of class `cls` (packed, no
 * holes), report every move in one batch while the old block is still
 * readable, relink the chain neighbours and the leaf caches, and free the old
 * block. The caller repoints the parent slot (or fbt->root) to the returned
 * leaf and re-publishes its high key (all handles changed). */
leafNode *fbtLeafRebuild(fbtreeIndex *fbt, leafNode *leaf, int cls) {
    int n = leaf->header.num_items;
    leafNode *nl = leafNodeCreate(fbt, cls);
    assert(LEAF_HDR + leafUsed(leaf) <= leafCap(nl));
    nl->prev = leaf->prev;
    nl->next = leaf->next;
    if (nl->prev) nl->prev->next = nl;
    if (nl->next) nl->next->prev = nl;
    if (fbt->leftmost_leaf == leaf) fbt->leftmost_leaf = nl;
    if (fbt->rightmost_leaf == leaf) fbt->rightmost_leaf = nl;
    rec_t olds[LEAF_MAX_ITEMS], news[LEAF_MAX_ITEMS];
    size_t dst = leafCap(nl);
    if (leaf->live == leafCap(leaf) - leaf->top) {
        /* No dead bytes (live + holes == cap - top, so no holes either): the
         * heap is one run. Copy it with one memcpy and shift every offset by
         * the same amount; the record order is kept. */
        dst -= leaf->live;
        memcpy((char *)nl + dst, (const char *)leaf + leaf->top, leaf->live);
        int delta = (int)dst - (int)leaf->top;
        for (int i = 0; i < n; i++) {
            nl->offs[i] = (uint16_t)(leaf->offs[i] + delta);
            olds[i] = (const char *)leaf + leaf->offs[i];
            news[i] = (const char *)nl + nl->offs[i];
        }
    } else {
        for (int i = n - 1; i >= 0; i--) {
            rec_t h = leafItemAt(leaf, i);
            size_t hdr = fbtreeItemHdr(h), sz = fbtreeItemRecordSize(h);
            dst -= sz;
            fbtreeItemCopyRecord((char *)nl + dst, h, hdr, sz);
            nl->offs[i] = (uint16_t)(dst + hdr);
            olds[i] = h;
            news[i] = (char *)nl + dst + hdr;
        }
    }
    nl->header.num_items = (uint8_t)n;
    nl->top = (uint16_t)dst;
    nl->live = (uint16_t)(leafCap(nl) - dst);
    assert(nl->live == leaf->live);
    fbtNotifyMovedBatch(fbt, olds, news, n);
    freeNode(fbt, (node *)leaf);
    return nl;
}

static void freeNodeRecursive(fbtreeIndex *fbt, node *n, fbtreeItemCallback callback, void *ctx) {
    if (!n) return;

    if (n->is_leaf) {
        leafNode *leaf = (leafNode *)n;
        if (callback) {
            for (int i = 0; i < leaf->header.num_items; i++) callback(ITEM(leafItemAt(leaf, i)), ctx);
        }
        leafFreeRecords(leaf);
        freeNode(fbt, n);
    } else {
        innerNode *inner = (innerNode *)n;
        innerNodeFreePrefix(inner);
        for (int i = 0; i < inner->header.num_items; i++) {
            if (innerChildren(inner)[i] != NULL) {
                freeNodeRecursive(fbt, innerChildren(inner)[i], callback, ctx);
            }
        }
        freeNode(fbt, n);
    }
}

/* Free all nodes and reset to empty. If callback is non-NULL, it is invoked
 * for each item before freeing. */
static void fbtreeDeleteAll(fbtreeIndex *fbt, fbtreeItemCallback callback, void *callback_ctx) {
    freeNodeRecursive(fbt, fbt->root, callback, callback_ctx);
    fbt->root = NULL;
    fbt->leftmost_leaf = NULL;
    fbt->rightmost_leaf = NULL;
    fbt->num_leaves = 0;
    fbt->leaf_bytes = 0;
}

void fbtreeEmpty(fbtreeIndex *fbt) {
    fbtreeDeleteAll(fbt, NULL, NULL);
}

void fbtreeFree(fbtreeIndex *fbt) {
    fbtreeEmpty(fbt);
    zfree(fbt);
}

static void recomputeFeatures(innerNode *inner) {
    for (int i = 0; i < inner->header.num_items; i++) {
        fbKey a = recKey(innerAnchors(inner)[i]);
        assert(a.len >= inner->prefix_len);
        for (int j = 0; j < FEATURE_SIZE; j++)
            innerFeatRow(inner, j)[i] = getFeatureByte(a, inner->prefix_len, j);
    }
}

/* Copy count children (anchors, child pointers, child_sizes, child_num_items,
 * features) from src starting at src_idx to dst starting at dst_idx.
 * Regions must not overlap - use innerNodeMoveChildren for overlapping shifts. */
static inline void innerNodeCopyChildren(innerNode *dst, int dst_idx, innerNode *src, int src_idx, int count) {
    for (int j = 0; j < FEATURE_SIZE; j++)
        memcpy(&innerFeatRow(dst, j)[dst_idx], &innerFeatRow(src, j)[src_idx], count);
    memcpy(&innerAnchors(dst)[dst_idx], &innerAnchors(src)[src_idx], count * sizeof(innerAnchors(dst)[0]));
    memcpy(&innerChildren(dst)[dst_idx], &innerChildren(src)[src_idx], count * sizeof(innerChildren(dst)[0]));
    memcpy(&innerSizes(dst)[dst_idx], &innerSizes(src)[src_idx], count * sizeof(innerSizes(dst)[0]));
    memcpy(&innerCni(dst)[dst_idx], &innerCni(src)[src_idx], count * sizeof(innerCni(dst)[0]));
}

/* Move count children within the same node from src_idx to dst_idx.
 * Handles overlapping regions (for insert/remove shifts). */
static inline void innerNodeMoveChildren(innerNode *node, int dst_idx, int src_idx, int count) {
    for (int j = 0; j < FEATURE_SIZE; j++)
        memmove(&innerFeatRow(node, j)[dst_idx], &innerFeatRow(node, j)[src_idx], count);
    memmove(&innerAnchors(node)[dst_idx], &innerAnchors(node)[src_idx], count * sizeof(innerAnchors(node)[0]));
    memmove(&innerChildren(node)[dst_idx], &innerChildren(node)[src_idx], count * sizeof(innerChildren(node)[0]));
    memmove(&innerSizes(node)[dst_idx], &innerSizes(node)[src_idx], count * sizeof(innerSizes(node)[0]));
    memmove(&innerCni(node)[dst_idx], &innerCni(node)[src_idx], count * sizeof(innerCni(node)[0]));
}

static bool updateCommonPrefix(innerNode *inner) {
    if (inner->header.num_items < 2) {
        /* A node reduced to one child can still hold the prefix it derived
         * when it had >= 2 anchors; drop compression (see the base design). */
        if (inner->prefix_len != 0) {
            innerNodeSetPrefix(inner, "", 0);
            recomputeFeatures(inner);
            return true;
        }
        return false;
    }

    /* Common prefix of this node's first and last anchors (anchor values, not
     * all subtree keys; findChildIndex handles keys below the prefix). */
    fbKey first_anchor = recKey(innerAnchors(inner)[0]);
    fbKey last_anchor = recKey(innerAnchors(inner)[inner->header.num_items - 1]);
    size_t max_len = first_anchor.len < last_anchor.len ? first_anchor.len : last_anchor.len;
    size_t len = 0;
    while (len < max_len && first_anchor.p[len] == last_anchor.p[len]) len++;

    bool prefix_changed = (len != inner->prefix_len) ||
                          (len > 0 && memcmp(innerNodeGetPrefix(inner), first_anchor.p, len) != 0);
    if (prefix_changed) {
        innerNodeSetPrefix(inner, first_anchor.p, len);
        recomputeFeatures(inner);
        return true;
    }
    return false;
}


/* Insert a child into an inner node in sorted order. Returns true if parent's anchor/feature needs to be updated */
static bool innerNodeInsert(innerNode *parent, const node *child, rec_t child_anchor, size_t insert_index) {
    assert(parent->header.num_items < innerCap(parent)); /* caller grows a full node first */

    size_t num_to_move = parent->header.num_items - insert_index;
    if (num_to_move > 0) {
        innerNodeMoveChildren(parent, insert_index + 1, insert_index, num_to_move);
    }

    fbKey ak = recKey(child_anchor);
    for (int j = 0; j < FEATURE_SIZE; j++)
        innerFeatRow(parent, j)[insert_index] = getFeatureByte(ak, parent->prefix_len, j);
    innerAnchors(parent)[insert_index] = child_anchor;
    innerChildren(parent)[insert_index] = (node *)child;
    innerSizes(parent)[insert_index] = getSubtreeSize((node *)child);
    innerCni(parent)[insert_index] = ((node *)child)->num_items;
    parent->header.num_items++;

    if (insert_index == 0 || insert_index + 1 == parent->header.num_items) {
        updateCommonPrefix(parent);
    }

    bool anchor_changed = (num_to_move == 0);
    return anchor_changed;
}

/* Remove child at given index from inner node. Caller must free the child. */
static void innerNodeRemoveChild(innerNode *parent, int index) {
    assert(index < parent->header.num_items);
    int num_to_move = parent->header.num_items - index - 1;
    if (num_to_move > 0) {
        innerNodeMoveChildren(parent, index, index + 1, num_to_move);
    }
    parent->header.num_items--;
    if (index == 0 || index == parent->header.num_items) {
        updateCommonPrefix(parent);
    }
}

/* Remove children at indices [start_idx, end_idx] inclusive from inner node.
 * Caller must free the removed children. Does NOT update prefix/features. */
static void innerNodeRemoveChildrenRange(innerNode *parent, int start_idx, int end_idx) {
    assert(start_idx >= 0 && end_idx < parent->header.num_items && start_idx <= end_idx);
    int remove_count = end_idx - start_idx + 1;
    int num_to_move = parent->header.num_items - end_idx - 1;
    if (num_to_move > 0) {
        innerNodeMoveChildren(parent, start_idx, end_idx + 1, num_to_move);
    }
    parent->header.num_items -= remove_count;
}

static inline void innerNodeSetFeatures(innerNode *parent, int index) {
    fbKey ak = recKey(innerAnchors(parent)[index]);
    for (int j = 0; j < FEATURE_SIZE; j++)
        innerFeatRow(parent, j)[index] = getFeatureByte(ak, parent->prefix_len, j);
}

/* Refresh a child's cached metadata in the parent: child_sizes, anchor,
 * features, child_num_items. Does NOT update common prefix. */
static void innerNodeRefreshChildMeta(innerNode *parent, int index) {
    innerSizes(parent)[index] = getSubtreeSize(innerChildren(parent)[index]);
    innerCni(parent)[index] = innerChildren(parent)[index]->num_items;
    innerAnchors(parent)[index] = nodeHighKey(innerChildren(parent)[index]);
    innerNodeSetFeatures(parent, index);
}

/* Move `old` into a node of capacity class `cls` (allocate, copy, free old).
 * Returns the NEW node; the caller stores it in the parent slot. */
static innerNode *innerNodeResize(innerNode *old, int cls) {
    int n = old->header.num_items;
    assert(cls >= 0 && cls < INNER_NUM_CLASSES);
    assert(n <= inner_classes[cls].cap);
    innerNode *nn = innerNodeCreate(cls);
    nn->header.num_items = n;
    innerNodeCopyChildren(nn, 0, old, 0, n);
    if (old->prefix_len > 0) innerNodeSetPrefix(nn, innerNodeGetPrefix(old), old->prefix_len);
    innerNodeFreePrefix(old);
    zfree(old);
    return nn;
}

static innerNode *innerNodeSplit(innerNode *left_node) {
    assert(left_node->header.num_items == NODE_SIZE);
    innerNode *right_node = innerNodeCreate(INNER_TOP_CLASS);

    const size_t num_left_keys = NODE_SIZE / 2;
    const size_t num_right_keys = NODE_SIZE - num_left_keys;

    innerNodeCopyChildren(right_node, 0, left_node, num_left_keys, num_right_keys);

    right_node->header.num_items = num_right_keys;
    left_node->header.num_items = num_left_keys;

    innerNodeSetPrefix(right_node, innerNodeGetPrefix(left_node), left_node->prefix_len);
    updateCommonPrefix(right_node);
    updateCommonPrefix(left_node);
    return right_node;
}

static int leafNodeBinarySearch(leafNode *leaf, fbKey k) {
    int left = 0, right = leaf->header.num_items;
    while (left < right) {
        int mid = (left + right) / 2;
        if (recCmpKey(leafItemAt(leaf, mid), k) < 0) {
            left = mid + 1;
        } else {
            right = mid;
        }
    }
    return left;
}

/* Insert into a leaf that has room (leafCanFit). updated_anchor is set when
 * the high key changed or any record handle moved (heap compaction). */
static insertResult leafNodeInsert(fbtreeIndex *fbt, leafNode *leaf, const newKey *nk) {
    int insert_index = leafNodeBinarySearch(leaf, nk->k);
    int count = leaf->header.num_items;
    bool moved = false;
    rec_t h = leafPutKey(fbt, leaf, insert_index, nk, &moved);
    return (insertResult){
        .inserted_item = h,
        .updated_anchor = (insert_index == count || moved) ? leafNodeHighKey(leaf) : NULL};
}

/* Helper to link a new right leaf after an existing left leaf */
static void linkLeafRight(leafNode *left, leafNode *right) {
    right->prev = left;
    right->next = left->next;
    left->next = right;
    if (right->next) right->next->prev = right;
}

/* Helper to link a new left leaf before an existing leaf */
static void linkLeafLeft(leafNode *right, leafNode *left) {
    left->next = right;
    left->prev = right->prev;
    right->prev = left;
    if (left->prev) left->prev->next = left;
}

/* Unlink a leaf from the doubly-linked list */
static void unlinkLeaf(leafNode *leaf) {
    if (leaf->prev) leaf->prev->next = leaf->next;
    if (leaf->next) leaf->next->prev = leaf->prev;
}

/* Free a detached, emptied node already removed from the leaf chain. */
static void freeEmptyNodeAlreadyUnlinked(fbtreeIndex *fbt, node *n) {
    if (!n->is_leaf) innerNodeFreePrefix((innerNode *)n);
    freeNode(fbt, n);
}

/* Free an emptied node that is still in the leaf chain. */
static void freeEmptyNode(fbtreeIndex *fbt, node *n) {
    if (n->is_leaf)
        unlinkLeaf((leafNode *)n);
    else
        innerNodeFreePrefix((innerNode *)n);
    freeNode(fbt, n);
}

/* Split a leaf that cannot take nk. */
static insertResult leafNodeSplit(fbtreeIndex *fbt, leafNode *left_leaf, const newKey *nk, TraversalHint hint) {
    int n = left_leaf->header.num_items;
    int insert_index = leafNodeBinarySearch(left_leaf, nk->k);
    bool moved = false;

    if (insert_index == n && hint == HINT_RIGHTMOST) {
        /* Append at tree edge: new leaf with just the new item, left unchanged.
         * It gets the largest class: appends continue there. */
        leafNode *right_leaf = leafNodeCreate(fbt, LEAF_MAX_CLASS);
        rec_t h = leafPutKey(fbt, right_leaf, 0, nk, &moved);
        linkLeafRight(left_leaf, right_leaf);
        return (insertResult){.new_node = (node *)right_leaf, .new_node_anchor = h, .inserted_item = h};
    }

    if (insert_index == 0 && hint == HINT_LEFTMOST) {
        /* Prepend at tree edge: a new leaf with the new item goes IN FRONT of
         * the full leaf, which becomes the right node unchanged. No record
         * moves. The parent slot takes the new leaf (result.replaced). */
        leafNode *new_left = leafNodeCreate(fbt, LEAF_MAX_CLASS);
        rec_t h = leafPutKey(fbt, new_left, 0, nk, &moved);
        linkLeafLeft(left_leaf, new_left);
        return (insertResult){
            .replaced = (node *)new_left,
            .updated_anchor = h,
            .new_node = (node *)left_leaf,
            .new_node_anchor = leafNodeHighKey(left_leaf),
            .inserted_item = h};
    }

    /* Middle insert, split point by bytes. Among the split points whose left
     * part holds 30%..70% of the bytes, take the one with the smallest sum of
     * the two leaf class sizes (the new record counted on its side); ties go to
     * the point nearest the byte midpoint. A plain midpoint of a full 2 KB leaf
     * gives two halves just above 1024 B, both in the 1280 B class. When no
     * point is in the band (one record holds over 40% of the bytes), the point
     * nearest the midpoint is used. */
    assert(n >= 2);
    int m;
    {
        size_t rec_cost = slotCost(newKeyRecSize(nk));
        size_t total = leafUsed(left_leaf), lo = total * 3 / 10, hi = total * 7 / 10;
        size_t best_cost = SIZE_MAX, best_dist = SIZE_MAX, mid_dist = SIZE_MAX;
        int best = -1, mid = 1;
        size_t left = 0;
        for (int c = 1; c < n; c++) {
            left += slotCost(fbtreeItemRecordSize(leafItemAt(left_leaf, c - 1)));
            size_t dist = left > total / 2 ? left - total / 2 : total / 2 - left;
            if (dist < mid_dist) {
                mid_dist = dist;
                mid = c;
            }
            if (left < lo || left > hi) continue;
            bool tl = insert_index <= c;
            int lc = leafClassFor(LEAF_HDR + left + (tl ? rec_cost : 0));
            int rc = leafClassFor(LEAF_HDR + (total - left) + (tl ? 0 : rec_cost));
            if (lc < 0 || rc < 0) continue;
            size_t cost = (size_t)leaf_class_bytes[lc] + leaf_class_bytes[rc];
            if (cost < best_cost || (cost == best_cost && dist < best_dist)) {
                best_cost = cost;
                best_dist = dist;
                best = c;
            }
        }
        m = best >= 0 ? best : mid;
    }

    /* Both halves are fitted to their content (and the new record on its side):
     * the upper part goes to a new leaf of its class, the lower part is
     * rebuilt into a smaller block when one fits. */
    bool to_left = insert_index <= m;
    size_t rec = slotCost(newKeyRecSize(nk));
    size_t right_bytes = 0;
    for (int i = m; i < n; i++) right_bytes += slotCost(fbtreeItemRecordSize(leafItemAt(left_leaf, i)));
    int rcls = leafClassFor(LEAF_HDR + right_bytes + (to_left ? 0 : rec));
    assert(rcls >= 0);
    leafNode *right_leaf = leafNodeCreate(fbt, rcls);
    /* Copy the upper part into the new (fitted, empty) leaf, then report all
     * its moves in one batch while the sources are still in the left leaf. The
     * new leaf never compacts here. */
    {
        rec_t olds[LEAF_MAX_ITEMS], news[LEAF_MAX_ITEMS];
        for (int i = m; i < n; i++) {
            rec_t src = leafItemAt(left_leaf, i);
            size_t hdr = fbtreeItemHdr(src), sz = fbtreeItemRecordSize(src);
            char *d = leafReserve(fbt, right_leaf, sz, &moved);
            fbtreeItemCopyRecord(d, src, hdr, sz);
            leafInsertOff(right_leaf, i - m, d + hdr);
            olds[i - m] = src;
            news[i - m] = d + hdr;
        }
        assert(!moved);
        WITH_REASON(FBTREE_MOVE_SPLIT, fbtNotifyMovedBatch(fbt, olds, news, n - m));
    }
    leafDropRange(left_leaf, m, n, false);
    linkLeafRight(left_leaf, right_leaf);
    leafNode *new_left = left_leaf;
    int lcls = leafClassFor(LEAF_HDR + leafUsed(left_leaf) + (to_left ? rec : 0));
    assert(lcls >= 0);
    if (lcls < left_leaf->header.cls) WITH_REASON(FBTREE_MOVE_SPLIT, new_left = fbtLeafRebuild(fbt, left_leaf, lcls));

    insertResult leaf_result = to_left ? leafNodeInsert(fbt, new_left, nk) : leafNodeInsert(fbt, right_leaf, nk);

    return (insertResult){
        .updated_anchor = leafNodeHighKey(new_left),
        .new_node = (node *)right_leaf,
        .new_node_anchor = leafNodeHighKey(right_leaf),
        .inserted_item = leaf_result.inserted_item,
        .replaced = new_left != left_leaf ? (node *)new_left : NULL};
}

/* Feature search in an inner node. Top class: constant stride and offset. */
static inline void innerFeatureSearch(const innerNode *inner, const unsigned char target[FEATURE_SIZE],
                                      int *out_left, int *out_right) {
    if (INNER_IS_TOP(inner)) {
        fbtFeatureSearch(innerBytes(inner, TOP_OFF_FEAT), FEATURE_ROW_SIZE, inner->header.num_items, target, out_left, out_right);
    } else {
        const innerClass *c = innerClassOf(inner);
        fbtFeatureSearch(innerBytes(inner, c->off_feat), c->stride, inner->header.num_items, target, out_left, out_right);
    }
}

/* Find child index for insertion using feature vectors and anchors.
 * Two-pass approach:
 * 1. SIMD pass: narrow candidates using feature comparison
 * 2. Anchor pass: binary search on anchors within narrowed range (only if needed)
 *
 * Compares the full prefix at each node. If the key falls outside the prefix
 * range (less than all anchors or greater than all anchors), short-circuits
 * to child 0 or num_items without proceeding to features/anchors. */
static int findChildIndex(innerNode *inner, fbKey k) {
    if (inner->prefix_len > 0) {
        const char *prefix = innerNodeGetPrefix(inner);
        size_t cmp_len = inner->prefix_len < k.len ? inner->prefix_len : k.len;
        int cmp = cmp_len ? memcmp(k.p, prefix, cmp_len) : 0;
        if (cmp == 0 && k.len < inner->prefix_len) cmp = -1; /* key shorter than prefix */
        if (cmp < 0) return 0;
        if (cmp > 0) return inner->header.num_items;
    }

    unsigned char target[FEATURE_SIZE];
    for (int j = 0; j < FEATURE_SIZE; j++) {
        size_t idx = inner->prefix_len + j;
        target[j] = (idx < k.len) ? (unsigned char)k.p[idx] : 0;
    }

    int left, right;
    innerFeatureSearch(inner, target, &left, &right);

    while (left < right) {
        int mid = (left + right) / 2;
        int cmp = -recCmpKey(innerAnchors(inner)[mid], k);
        if (cmp <= 0) {
            right = mid;
        } else {
            left = mid + 1;
        }
    }
    return left;
}

static insertResult innerNodeHandleChildSplit(innerNode *parent, node *new_child, rec_t new_child_anchor, size_t new_child_idx) {
    if (parent->header.num_items == NODE_SIZE) {
        innerNode *new_right_parent = innerNodeSplit(parent);

        innerNode *insert_node = parent;
        bool insert_in_right_parent = new_child_idx > parent->header.num_items;
        if (insert_in_right_parent) {
            insert_node = new_right_parent;
            new_child_idx -= parent->header.num_items;
        }

        innerNodeInsert(insert_node, new_child, new_child_anchor, new_child_idx);
        insertResult result = {
            .updated_anchor = innerAnchors(parent)[parent->header.num_items - 1],
            .new_node = (node *)new_right_parent,
            .new_node_anchor = innerAnchors(new_right_parent)[new_right_parent->header.num_items - 1]};
        return result;
    } else {
        node *replaced = NULL;
        if (parent->header.num_items == innerCap(parent)) {
            parent = innerNodeResize(parent, parent->header.cls + 1);
            replaced = (node *)parent;
        }
        bool anchor_changed = innerNodeInsert(parent, new_child, new_child_anchor, new_child_idx);
        insertResult result = {
            .updated_anchor = anchor_changed ? new_child_anchor : NULL,
            .replaced = replaced,
        };
        return result;
    }
}

/* Class a full leaf grows to for one more record, or -1 if it must split
 * (largest class, or the item cap). An insert at a tree edge (append or
 * prepend) grows straight to the largest class when the tree has more than
 * one leaf: more edge inserts follow. A single-leaf tree is a small set and
 * grows to the fitting class, so a set of 2 to 10 members stays small. */
/* A grow takes exactly the class that fits: any slack shows up 1:1 in the
 * bytes per element after a random load (measured: one extra class cost
 * +2.8 B/elem at 1M x 24 B members). */
static int leafGrowClass(const fbtreeIndex *fbt, const leafNode *leaf, size_t rec, TraversalHint hint) {
    if (leaf->header.num_items >= LEAF_MAX_ITEMS || leaf->header.cls == LEAF_MAX_CLASS) return -1;
    if (hint != HINT_NONE && fbt->root != (const node *)leaf) return LEAF_MAX_CLASS;
    return leafClassFor(LEAF_HDR + leafUsed(leaf) + slotCost(rec));
}

/* Shrink rule: rebuild into the fitting class when it is at most 3/4 of the
 * current one (hysteresis, so a delete and an insert at a class boundary do
 * not rebuild every time). */
static inline bool leafShrinkFits(const leafNode *leaf, int c) {
    return (size_t)leaf_class_bytes[c] * 4 <= leafCap(leaf) * 3;
}

static insertResult subtreeInsert(fbtreeIndex *fbt, node *n, const newKey *nk, TraversalHint hint) {
    assert(n);
    if (n->is_leaf) {
        leafNode *leaf = (leafNode *)n;
        size_t rec = newKeyRecSize(nk);
        if (!leafCanFit(leaf, rec)) {
            int cls = leafGrowClass(fbt, leaf, rec, hint);
            if (cls < 0) return leafNodeSplit(fbt, leaf, nk, hint);
            /* Grow: rebuild into the next fitting class (all handles move). */
            leafNode *nl;
            WITH_REASON(FBTREE_MOVE_GROW, nl = fbtLeafRebuild(fbt, leaf, cls));
            insertResult r = leafNodeInsert(fbt, nl, nk);
            r.replaced = (node *)nl;
            r.updated_anchor = leafNodeHighKey(nl);
            return r;
        } else {
            return leafNodeInsert(fbt, leaf, nk);
        }
    } else {
        innerNode *parent = (innerNode *)n;
        assert(parent->header.num_items > 0);

        int child_idx;
        if (hint == HINT_RIGHTMOST) {
            child_idx = parent->header.num_items - 1;
        } else if (hint == HINT_LEFTMOST) {
            child_idx = 0;
        } else {
            child_idx = findChildIndex(parent, nk->k);
            if (child_idx == parent->header.num_items) child_idx--;
        }

        node *child = innerChildren(parent)[child_idx];
        insertResult child_insert_result = subtreeInsert(fbt, child, nk, hint);
        /* The child was replaced by another node: repoint before anything reads the slot. */
        if (child_insert_result.replaced) innerChildren(parent)[child_idx] = child_insert_result.replaced;

        if (child_insert_result.updated_anchor) {
            innerAnchors(parent)[child_idx] = child_insert_result.updated_anchor;
            if (child_idx == 0 || child_idx == parent->header.num_items - 1) {
                updateCommonPrefix(parent);
            }
            innerNodeSetFeatures(parent, child_idx);
        }

        if (child_insert_result.new_node) {
            innerSizes(parent)[child_idx] = getSubtreeSize(innerChildren(parent)[child_idx]);
            innerCni(parent)[child_idx] = innerChildren(parent)[child_idx]->num_items;
            insertResult result = innerNodeHandleChildSplit(parent, child_insert_result.new_node, child_insert_result.new_node_anchor, child_idx + 1);
            result.inserted_item = child_insert_result.inserted_item;
            return result;
        } else {
            innerSizes(parent)[child_idx]++;
            innerCni(parent)[child_idx] = innerChildren(parent)[child_idx]->num_items;
            bool parent_anchor_changed = (child_idx == parent->header.num_items - 1);
            insertResult result = {
                .updated_anchor = parent_anchor_changed ? innerAnchors(parent)[child_idx] : NULL,
                .inserted_item = child_insert_result.inserted_item,
            };
            return result;
        }
    }
}

static rec_t treeInsert(fbtreeIndex *fbt, const newKey *nk) {
    if (fbt->root == NULL) {
        leafNode *leaf = leafNodeCreate(fbt, leafClassFor(LEAF_HDR + slotCost(newKeyRecSize(nk))));
        bool moved = false;
        rec_t h = leafPutKey(fbt, leaf, 0, nk, &moved);
        fbt->root = (node *)leaf;
        fbt->leftmost_leaf = leaf;
        fbt->rightmost_leaf = leaf;
        return h;
    }

    TraversalHint hint = HINT_NONE;
    leafNode *rightmost = fbt->rightmost_leaf;
    leafNode *leftmost = fbt->leftmost_leaf;

    if (rightmost && recCmpKey(leafNodeHighKey(rightmost), nk->k) < 0) {
        hint = HINT_RIGHTMOST;
    } else if (leftmost && recCmpKey(leafNodeLowKey(leftmost), nk->k) > 0) {
        hint = HINT_LEFTMOST;
    }

    insertResult result = subtreeInsert(fbt, fbt->root, nk, hint);
    if (result.replaced) fbt->root = result.replaced;

    if (result.new_node) {
        innerNode *new_root = innerNodeCreate(0);
        rec_t left_anchor = result.updated_anchor;
        if (!left_anchor) {
            left_anchor = nodeHighKey(fbt->root);
        }
        innerNodeInsert(new_root, fbt->root, left_anchor, 0);
        innerNodeInsert(new_root, result.new_node, result.new_node_anchor, 1);
        fbt->root = (node *)new_root;
    }

    /* Re-read the caches: a rebuild may have replaced the cached leaves. */
    leftmost = fbt->leftmost_leaf;
    rightmost = fbt->rightmost_leaf;
    if (leftmost && leftmost->prev) {
        fbt->leftmost_leaf = leftmost->prev;
    }
    if (rightmost && rightmost->next) {
        fbt->rightmost_leaf = rightmost->next;
    }
    return result.inserted_item;
}

fbtreeItem fbtreeInsert(fbtreeIndex *fbt, sds string) {
    newKey nk;
    nk.k = (fbKey){string, sdslen(string)};
    nk.esc = NULL;
    if (nk.k.len > FBTREE_EMBED_MAX_KEY) {
        nk.esc = string; /* the record keeps the sds as its key storage */
        nk.recsz = fbtreeItemEncodeRec(nk.rec, string, nk.k.len, string);
        return ITEM(treeInsert(fbt, &nk));
    }
    nk.recsz = fbtreeItemEncodeRec(nk.rec, string, nk.k.len, NULL);
    rec_t h = treeInsert(fbt, &nk);
    sdsfree(string);
    return ITEM(h);
}

fbtreeItem fbtreeInsertKey(fbtreeIndex *fbt, const char *key, size_t len) {
    newKey nk;
    nk.k = (fbKey){key, len};
    nk.esc = NULL;
    if (len > FBTREE_EMBED_MAX_KEY) {
        nk.esc = sdsnewlen(key, len);
        nk.k.p = nk.esc;
    }
    nk.recsz = fbtreeItemEncodeRec(nk.rec, nk.k.p, len, nk.esc);
    return ITEM(treeInsert(fbt, &nk));
}

/* Remove the item at delete_index of a leaf and free it. */
static void leafNodeRemoveAt(leafNode *leaf, int delete_index, bool free_record) {
    assert(delete_index >= 0 && delete_index < leaf->header.num_items);
    leafDropRange(leaf, delete_index, delete_index + 1, free_record);
}

/* Index of a handle in its leaf (by offset), or -1. */
static int leafIndexOfItem(leafNode *leaf, rec_t item) {
    if (!leafHoldsItem(leaf, item)) return -1;
    uint16_t off = (uint16_t)(item - (const char *)leaf);
    for (int i = 0; i < leaf->header.num_items; i++) {
        if (leaf->offs[i] == off) return i;
    }
    return -1;
}

static deleteResult leafNodeDelete(fbtreeIndex *fbt, leafNode *leaf, rec_t item) {
    assert(leaf->header.num_items > 0);
    int delete_index = leafIndexOfItem(leaf, item);
    if (delete_index < 0) return (deleteResult){0};

    if (leaf->header.num_items == 1) {
        if (leaf == fbt->leftmost_leaf) fbt->leftmost_leaf = leaf->next;
        if (leaf == fbt->rightmost_leaf) fbt->rightmost_leaf = leaf->prev;
    }

    leafNodeRemoveAt(leaf, delete_index, true);

    deleteResult r = {
        .delete_executed = true,
        .updated_anchor = (delete_index == leaf->header.num_items) ? leafNodeHighKey(leaf) : NULL};
    /* Shrink: rebuild into the class that fits the content (leafShrinkFits). */
    if (leaf->header.num_items > 0 && compaction_allowed) {
        int c = leafClassFor(LEAF_HDR + leafUsed(leaf));
        if (c >= 0 && leafShrinkFits(leaf, c)) {
            leafNode *nl;
            WITH_REASON(FBTREE_MOVE_SHRINK, nl = fbtLeafRebuild(fbt, leaf, c));
            r.replaced = (node *)nl;
            r.updated_anchor = leafNodeHighKey(nl);
        }
    }
    return r;
}

/* ============================================================
 * Leaf compaction
 *
 * Deletes never merge leaves: a leaf is freed only when its last item goes.
 * Compaction reclaims slack on the delete path, one bottom inner node `p` (an
 * inner node whose children are all leaves) at a time: when p's leaves are
 * below COMPACT_TRIGGER_PCT of their byte capacity, p's records are re-packed
 * into the fewest leaves that hold them at COMPACT_TARGET_PCT.
 *
 * WHAT MOVES. Records are embedded, so re-packing moves records and changes
 * their handles. Every move is reported through the moved callback. The new
 * leaves are new blocks and the old leaves stay allocated until every move is
 * reported, so no reported new address can equal an address another record
 * held before (the callback matches table entries by old address). Each new
 * leaf reports its records in one batch.
 *
 * WEIGHT. A record costs its bytes plus its 2 byte offset slot, and at least
 * LEAF_MAX_PAYLOAD / LEAF_MAX_ITEMS so a full-weight leaf never exceeds the item
 * cap.
 *
 * PROPAGATION. p's subtree size is unchanged, but its high key now has a new
 * handle, so callers re-publish p's anchor (they treat a compaction as an
 * anchor change). children[0] always survives, so the leftmost_leaf cache is
 * never affected.
 *
 * HYSTERESIS: trigger at 40% of the largest leaf's payload on average, target
 * 85%. Leaves are class-fitted (they shrink on delete), so a sparse bottom node
 * costs leaf headers and inner slots, not empty record space; the re-pack only
 * has to merge small leaves. With fixed 2 KB leaves 70/90 was needed (an empty
 * slot then cost a whole record); 40/85 measured equal or better on the
 * delete-heavy cells with class-fitted leaves.
 * COST, FLOOR and FORK: at most NODE_SIZE leaves per event; bottom inner nodes
 * are not merged; fbtreeSetCompactionAllowed(false) parks it while a fork
 * child shares pages.
 * ============================================================ */

#define COMPACT_TRIGGER_PCT 40
#define COMPACT_TARGET_PCT 85
#define REC_MIN_WEIGHT (LEAF_MAX_PAYLOAD / LEAF_MAX_ITEMS)

void fbtreeSetCompactionAllowed(bool allowed) {
    compaction_allowed = allowed;
}

static inline size_t recWeight(rec_t h) {
    size_t s = slotCost(fbtreeItemRecordSize(h));
    return s < REC_MIN_WEIGHT ? REC_MIN_WEIGHT : s;
}

static size_t leafWeight(const leafNode *leaf) {
    size_t w = 0;
    for (int i = 0; i < leaf->header.num_items; i++) w += recWeight(leafItemAt(leaf, i));
    return w;
}

/* Re-pack the records under bottom inner node p into `needed` new leaves,
 * each of the class that fits its share. total_w is the summed weight, total
 * the item count. */
static void compactBottomInnerLeaves(fbtreeIndex *fbt, innerNode *p, size_t needed, size_t total, size_t total_w) {
    int k = p->header.num_items;
    assert(needed >= 1 && needed < (size_t)k);
    leafNode *first = (leafNode *)innerChildren(p)[0];
    leafNode *last = (leafNode *)innerChildren(p)[k - 1];
    leafNode *before = first->prev, *after = last->next;
    bool was_leftmost = (fbt->leftmost_leaf == first);
    bool was_rightmost = (fbt->rightmost_leaf == last);

    /* The new leaves are new blocks, so the records go straight from the old
     * leaves to the new ones; the old leaves stay allocated until every move
     * is reported, so no new address can equal an old one. One move per
     * record, reported per new leaf in one batch. */
    node *old_leaves[NODE_SIZE];
    for (int i = 0; i < k; i++) old_leaves[i] = innerChildren(p)[i];

    /* Phase 1: list every record in order. */
    rec_t *tmp = zmalloc(total * sizeof(rec_t));
    size_t t = 0;
    for (int i = 0; i < k; i++) {
        leafNode *leaf = (leafNode *)innerChildren(p)[i];
        for (int x = 0; x < leaf->header.num_items; x++) tmp[t++] = leafItemAt(leaf, x);
    }
    assert(t == total);

    /* Phase 2: plan the new leaves by weight. Leaf j stops when the next record
     * would pass (j + 1) * total_w / needed, so every leaf ends within one
     * record of its share. */
    size_t ends[NODE_SIZE], lbytes[NODE_SIZE];
    t = 0;
    size_t cum = 0;
    for (size_t j = 0; j < needed; j++) {
        size_t limit = (j + 1) * total_w / needed;
        size_t remaining_leaves = needed - 1 - j;
        size_t cnt = 0, b = 0;
        while (t < total && total - t > remaining_leaves) {
            size_t w = recWeight(tmp[t]);
            size_t sc = slotCost(fbtreeItemRecordSize(tmp[t]));
            if (j + 1 < needed && cnt > 0 && cum + w > limit) break;
            assert(cnt < LEAF_MAX_ITEMS && LEAF_HDR + b + sc <= LEAF_MAX_BYTES);
            b += sc;
            cum += w;
            cnt++;
            t++;
        }
        ends[j] = t;
        lbytes[j] = b;
    }
    assert(t == total);

    /* Phase 3: fill the new leaves and link them in place of the old ones. */
    bool moved = false;
    leafNode *prevl = before;
    size_t start = 0;
    for (size_t j = 0; j < needed; j++) {
        int cls = leafClassFor(LEAF_HDR + lbytes[j]);
        assert(cls >= 0);
        leafNode *leaf = leafNodeCreate(fbt, cls);
        rec_t news[LEAF_MAX_ITEMS];
        for (size_t x = start; x < ends[j]; x++) {
            size_t hdr = fbtreeItemHdr(tmp[x]), sz = fbtreeItemRecordSize(tmp[x]);
            char *d = leafReserve(fbt, leaf, sz, &moved);
            fbtreeItemCopyRecord(d, tmp[x], hdr, sz);
            leafInsertOff(leaf, (int)(x - start), d + hdr);
            news[x - start] = d + hdr;
        }
        fbtNotifyMovedBatch(fbt, &tmp[start], news, (int)(ends[j] - start));
        leaf->prev = prevl;
        if (prevl) prevl->next = leaf;
        prevl = leaf;
        innerChildren(p)[j] = (node *)leaf;
        start = ends[j];
    }
    prevl->next = after;
    if (after) after->prev = prevl;
    if (was_leftmost) fbt->leftmost_leaf = (leafNode *)innerChildren(p)[0];
    if (was_rightmost) fbt->rightmost_leaf = prevl;
    /* The old leaves hold nothing any more (escaped keys belong to the copies). */
    for (int i = 0; i < k; i++) freeNode(fbt, old_leaves[i]);
    zfree(tmp);

    innerNodeRemoveChildrenRange(p, (int)needed, k - 1);
    for (size_t j = 0; j < needed; j++) {
        innerNodeRefreshChildMeta(p, (int)j);
    }
    updateCommonPrefix(p);
}

/* Delete-path hook: if `inner` is a bottom inner node whose leaves have fallen
 * below the compaction trigger, re-pack them. Returns true if it did (the
 * handle of inner's high key then changed). A cheap estimate from the first
 * leaf's average record size filters before the exact per-record sum. */
static bool maybeCompactLeaves(fbtreeIndex *fbt, innerNode *inner) {
    if (!compaction_allowed) return false;
    int k = inner->header.num_items;
    if (k < 2 || !innerChildren(inner)[0]->is_leaf) return false;
    size_t total = getSubtreeSize((node *)inner);
    leafNode *l0 = (leafNode *)innerChildren(inner)[0];
    size_t bpi = l0->header.num_items ? leafUsed(l0) / l0->header.num_items : REC_MIN_WEIGHT;
    if (bpi < REC_MIN_WEIGHT) bpi = REC_MIN_WEIGHT;
    size_t est_cap = LEAF_MAX_PAYLOAD / bpi;
    if (total * 100 >= (size_t)k * est_cap * COMPACT_TRIGGER_PCT) return false;

    /* After a failed exact check (it reads every record of the node), do not
     * check again until 5% more of the node's items are gone. */
    if (inner->compact_recheck_at && total > inner->compact_recheck_at) return false;
    size_t total_w = 0;
    for (int i = 0; i < k; i++) total_w += leafWeight((leafNode *)innerChildren(inner)[i]);
    size_t target = (size_t)LEAF_MAX_PAYLOAD * COMPACT_TARGET_PCT / 100;
    size_t needed = (total_w + target - 1) / target;
    if (needed == 0) needed = 1;
    if (total_w * 100 >= (size_t)k * LEAF_MAX_PAYLOAD * COMPACT_TRIGGER_PCT || needed >= (size_t)k) {
        inner->compact_recheck_at = (uint32_t)(total * 95 / 100);
        return false;
    }
    inner->compact_recheck_at = 0;
    WITH_REASON(FBTREE_MOVE_LEAFCOMPACT, compactBottomInnerLeaves(fbt, inner, needed, total, total_w));
    return true;
}

static deleteResult subtreeDeleteItem(fbtreeIndex *fbt, node *n, rec_t item, fbKey key) {
    if (n->is_leaf)
        return leafNodeDelete(fbt, (leafNode *)n, item);

    innerNode *inner = (innerNode *)n;
    int index = findChildIndex(inner, key);
    if (index == inner->header.num_items) return (deleteResult){0};

    deleteResult child_result = subtreeDeleteItem(fbt, innerChildren(inner)[index], item, key);
    /* Duplicate values may span sibling children after splits: while this
     * child's high key still equals the item value, keep descending rightward. */
    while (!child_result.delete_executed) {
        if (recCmpKey(innerAnchors(inner)[index], key) != 0) return child_result;
        index++;
        if (index == inner->header.num_items) return (deleteResult){0};
        child_result = subtreeDeleteItem(fbt, innerChildren(inner)[index], item, key);
    }
    if (child_result.replaced) innerChildren(inner)[index] = child_result.replaced;

    innerSizes(inner)[index]--;

    if (child_result.updated_anchor) {
        innerAnchors(inner)[index] = child_result.updated_anchor;
        if (index == 0 || index == inner->header.num_items - 1) {
            updateCommonPrefix(inner);
        }
        innerNodeSetFeatures(inner, index);
    }

    if (innerSizes(inner)[index] == 0) {
        freeEmptyNode(fbt, innerChildren(inner)[index]);
        innerNodeRemoveChild(inner, index);
        bool last_removed = inner->header.num_items > 0 && index == inner->header.num_items;
        bool compacted = maybeCompactLeaves(fbt, inner);
        rec_t new_anchor = ((last_removed || compacted) && inner->header.num_items > 0)
                               ? innerAnchors(inner)[inner->header.num_items - 1]
                               : NULL;
        return (deleteResult){
            .updated_anchor = new_anchor,
            .delete_executed = true};
    }

    innerCni(inner)[index] = innerChildren(inner)[index]->num_items;

    bool compacted = maybeCompactLeaves(fbt, inner);
    rec_t updated_anchor = NULL;
    if (child_result.updated_anchor || compacted || index >= inner->header.num_items) {
        updated_anchor = innerAnchors(inner)[inner->header.num_items - 1];
    }

    return (deleteResult){
        .updated_anchor = updated_anchor,
        .delete_executed = true};
}

/* Helper to handle root cleanup after delete */
static void fbtreePostDeleteCleanup(fbtreeIndex *fbt) {
    if (getSubtreeSize(fbt->root) == 0) {
        freeEmptyNodeAlreadyUnlinked(fbt, fbt->root);
        fbt->root = NULL;
        fbt->leftmost_leaf = NULL;
        fbt->rightmost_leaf = NULL;
    } else if (!fbt->root->is_leaf && fbt->root->num_items == 1) {
        node *old_root = fbt->root;
        fbt->root = innerChildren(((innerNode *)old_root))[0];
        freeEmptyNodeAlreadyUnlinked(fbt, old_root);
    }
}

bool fbtreeDelete(fbtreeIndex *fbt, fbtreeItem item_) {
    rec_t item = REC(item_);
    if (fbt->root == NULL) return false;

    /* The key stays readable until the record is removed; the descent does not
     * read it after a successful removal. */
    deleteResult result = subtreeDeleteItem(fbt, fbt->root, item, recKey(item));
    if (!result.delete_executed) return false;
    if (result.replaced) fbt->root = result.replaced;

    fbtreePostDeleteCleanup(fbt);
    return true;
}

fbtreeItem fbtreeReplaceKey(fbtreeIndex *fbt, fbtreeItem old, const char *key, size_t len) {
    /* Insert first while `old` stays valid (tracked across moves), point the
     * companion entry at the new record (same member, so same hash), then
     * delete old while tracking the new record. No table entry is stale at
     * any moved-callback call. */
    fbt->tracked = REC(old);
    rec_t h = REC(fbtreeInsertKey(fbt, key, len));
    rec_t oldcur = fbt->tracked;
    fbt->tracked = NULL;
    fbtree_moves[FBTREE_MOVE_REPLACE]++;
    if (fbt->moved) fbt->moved(oldcur, h, fbt->moved_ctx);
    fbt->tracked = h;
    bool ok = fbtreeDelete(fbt, ITEM(oldcur));
    assert(ok);
    h = fbt->tracked;
    fbt->tracked = NULL;
    return ITEM(h);
}

static deleteResult subtreePop(fbtreeIndex *fbt, node *n, TraversalHint hint, bool free_item) {
    assert(hint != HINT_NONE);
    if (n->is_leaf) {
        leafNode *leaf = (leafNode *)n;
        int idx = (hint == HINT_LEFTMOST) ? 0 : leaf->header.num_items - 1;
        leafNodeRemoveAt(leaf, idx, free_item);
        return (deleteResult){
            .delete_executed = true,
            .updated_anchor = (hint == HINT_RIGHTMOST) ? leafNodeHighKey(leaf) : NULL};
    }

    innerNode *inner = (innerNode *)n;
    int index = (hint == HINT_LEFTMOST) ? 0 : inner->header.num_items - 1;

    deleteResult child_result = subtreePop(fbt, innerChildren(inner)[index], hint, free_item);
    if (!child_result.delete_executed) return child_result;

    innerSizes(inner)[index]--;

    if (child_result.updated_anchor) {
        innerAnchors(inner)[index] = child_result.updated_anchor;
        if (index == 0 || index == inner->header.num_items - 1) {
            updateCommonPrefix(inner);
        }
        innerNodeSetFeatures(inner, index);
    }

    if (innerSizes(inner)[index] == 0) {
        freeEmptyNode(fbt, innerChildren(inner)[index]);
        innerNodeRemoveChild(inner, index);
        bool last_removed = inner->header.num_items > 0 && index == inner->header.num_items;
        bool compacted = maybeCompactLeaves(fbt, inner);
        rec_t new_anchor = ((last_removed || compacted) && inner->header.num_items > 0)
                               ? innerAnchors(inner)[inner->header.num_items - 1]
                               : NULL;
        return (deleteResult){
            .updated_anchor = new_anchor,
            .delete_executed = true};
    }

    innerCni(inner)[index] = innerChildren(inner)[index]->num_items;

    bool compacted = maybeCompactLeaves(fbt, inner);
    rec_t updated_anchor = NULL;
    if (child_result.updated_anchor || compacted || index >= inner->header.num_items) {
        updated_anchor = innerAnchors(inner)[inner->header.num_items - 1];
    }

    return (deleteResult){
        .updated_anchor = updated_anchor,
        .delete_executed = true};
}

/* Pop one end. With buf, the record is copied there first (ownership of an
 * escaped key goes with it) and the handle in buf is returned; without, the
 * key is returned as a new sds. */
static rec_t popEnd(fbtreeIndex *fbt, TraversalHint hint, void *buf, sds *out) {
    leafNode *leaf = (hint == HINT_LEFTMOST) ? fbt->leftmost_leaf : fbt->rightmost_leaf;
    if (!fbt->root || !leaf) return NULL;
    rec_t item = (hint == HINT_LEFTMOST) ? leafItemAt(leaf, 0) : leafItemAt(leaf, leaf->header.num_items - 1);
    rec_t ret = NULL;
    if (buf) {
        size_t hdr = fbtreeItemHdr(item), sz = fbtreeItemRecordSize(item);
        fbtreeItemCopyRecord(buf, item, hdr, sz);
        ret = (const char *)buf + hdr;
    } else {
        size_t len;
        const char *kp = fbtreeItemKey(item, &len);
        *out = sdsnewlen(kp, len);
    }

    if (leaf->header.num_items == 1) {
        if (hint == HINT_LEFTMOST)
            fbt->leftmost_leaf = leaf->next;
        else
            fbt->rightmost_leaf = leaf->prev;
    }

    subtreePop(fbt, fbt->root, hint, buf == NULL);
    fbtreePostDeleteCleanup(fbt);
    return ret;
}

sds fbtreePopMin(fbtreeIndex *fbt) {
    sds out = NULL;
    popEnd(fbt, HINT_LEFTMOST, NULL, &out);
    return out;
}

sds fbtreePopMax(fbtreeIndex *fbt) {
    sds out = NULL;
    popEnd(fbt, HINT_RIGHTMOST, NULL, &out);
    return out;
}

fbtreeItem fbtreePopMinInto(fbtreeIndex *fbt, void *buf) {
    return ITEM(popEnd(fbt, HINT_LEFTMOST, buf, NULL));
}

fbtreeItem fbtreePopMaxInto(fbtreeIndex *fbt, void *buf) {
    return ITEM(popEnd(fbt, HINT_RIGHTMOST, buf, NULL));
}

fbtreeItem fbtreePeekMin(fbtreeIndex *fbt) {
    if (!fbt->leftmost_leaf || fbt->leftmost_leaf->header.num_items == 0) return NULL;
    return ITEM(leafItemAt(fbt->leftmost_leaf, 0));
}

fbtreeItem fbtreePeekMax(fbtreeIndex *fbt) {
    if (!fbt->rightmost_leaf || fbt->rightmost_leaf->header.num_items == 0) return NULL;
    return ITEM(leafItemAt(fbt->rightmost_leaf, fbt->rightmost_leaf->header.num_items - 1));
}

/* Get element at given rank (0-indexed). Returns NULL if rank >= length */
fbtreeItem fbtreeGetAtRank(fbtreeIndex *fbt, unsigned long rank) {
    if (!fbt->root) return NULL;

    node *current = fbt->root;
    unsigned long remaining = rank;

    while (!current->is_leaf) {
        innerNode *inner = (innerNode *)current;
        int i = 0;
        while (i < inner->header.num_items && remaining >= innerSizes(inner)[i]) {
            remaining -= innerSizes(inner)[i];
            i++;
        }
        if (i >= inner->header.num_items) return NULL;
        current = innerChildren(inner)[i];
    }

    leafNode *leaf = (leafNode *)current;
    if (remaining >= leaf->header.num_items) return NULL;
    return ITEM(leafItemAt(leaf, (int)remaining));
}

/* Rank of the item within subtree n, or -1 if absent. */
static long subtreeGetIndexOfItem(node *n, rec_t item, fbKey key) {
    if (n->is_leaf) {
        return leafIndexOfItem((leafNode *)n, item);
    }

    innerNode *inner = (innerNode *)n;
    int index = findChildIndex(inner, key);
    if (index == inner->header.num_items) return -1;

    long rank_base = 0;
    for (int i = 0; i < index; i++) rank_base += innerSizes(inner)[i];

    /* Duplicate values may span sibling children after splits: while this
     * child's high key still equals the item value, keep searching rightward. */
    while (index < inner->header.num_items) {
        long sub = subtreeGetIndexOfItem(innerChildren(inner)[index], item, key);
        if (sub >= 0) return rank_base + sub;
        if (recCmpKey(innerAnchors(inner)[index], key) != 0) return -1;
        rank_base += innerSizes(inner)[index];
        index++;
    }
    return -1;
}

/* Get rank of an item given its handle (from a hashtable lookup). */
long fbtreeGetIndexOfItem(fbtreeIndex *fbt, fbtreeItem item) {
    if (!fbt->root || !item) return -1;
    return subtreeGetIndexOfItem(fbt->root, REC(item), recKey(REC(item)));
}

unsigned long fbtreeLength(fbtreeIndex *fbt) {
    return fbt->root ? getSubtreeSize(fbt->root) : 0;
}

unsigned long fbtreeHeight(const fbtreeIndex *fbt) {
    if (!fbt || !fbt->root) return 0;
    unsigned long height = 1;
    const node *n = fbt->root;
    while (!n->is_leaf) {
        n = innerChildren(((const innerNode *)n))[0];
        height++;
    }
    return height;
}

unsigned long fbtreeNumLeaves(const fbtreeIndex *fbt) {
    return fbt->num_leaves;
}

void fbtreeResetIterator(fbtreeIterator *iterator) {
    iter *it = iteratorFromOpaque(iterator);
    it->fbt = NULL;
    it->current_leaf = NULL;
    it->current_index = 0;
    it->leaf_count = 0;
    it->state = ITER_AT_POSITION;
}

void fbtreeInitIterator(fbtreeIterator *iterator, fbtreeIndex *fbt) {
    iter *it = iteratorFromOpaque(iterator);
    it->fbt = fbt->root ? fbt : NULL;
    it->current_leaf = NULL;
    it->current_index = 0;
    it->leaf_count = 0;
    it->state = ITER_AT_POSITION;
}

fbtreeIndex *fbtreeIteratorGetIndex(fbtreeIterator *iterator) {
    return iteratorFromOpaque(iterator)->fbt;
}

fbtreeItem fbtreeNext(fbtreeIterator *iterator) {
    iter *it = iteratorFromOpaque(iterator);
    if (!it->fbt) return NULL;
    if (it->state == ITER_PAST_END) return NULL;

    if (!it->current_leaf) {
        it->current_leaf = it->fbt->leftmost_leaf;
        it->current_index = 0;
        it->leaf_count = it->current_leaf ? it->current_leaf->header.num_items : 0;
        it->state = ITER_AT_POSITION;
    }

    while (it->current_leaf) {
        if (it->current_index < it->leaf_count) {
            it->state = ITER_AT_POSITION;
            return ITEM(leafItemAt(it->current_leaf, it->current_index++));
        }
        it->current_leaf = it->current_leaf->next;
        it->current_index = 0;
        it->leaf_count = it->current_leaf ? it->current_leaf->header.num_items : 0;
    }
    it->state = ITER_PAST_END;
    return NULL;
}

fbtreeItem fbtreePrev(fbtreeIterator *iterator) {
    iter *it = iteratorFromOpaque(iterator);
    if (!it->fbt) return NULL;
    if (it->state == ITER_BEFORE_START) return NULL;

    if (!it->current_leaf) {
        it->current_leaf = it->fbt->rightmost_leaf;
        it->leaf_count = it->current_leaf ? it->current_leaf->header.num_items : 0;
        it->current_index = it->leaf_count;
        it->state = ITER_AT_POSITION;
    }

    while (it->current_leaf) {
        if (it->current_index > 0) {
            it->state = ITER_AT_POSITION;
            return ITEM(leafItemAt(it->current_leaf, --it->current_index));
        }
        it->current_leaf = it->current_leaf->prev;
        it->leaf_count = it->current_leaf ? it->current_leaf->header.num_items : 0;
        it->current_index = it->leaf_count;
    }
    it->state = ITER_BEFORE_START;
    return NULL;
}

fbtreeItem fbtreePeekNext(fbtreeIterator *iterator) {
    iter *it = iteratorFromOpaque(iterator);
    if (!it->fbt || it->state == ITER_PAST_END) return NULL;

    leafNode *leaf = it->current_leaf ? it->current_leaf : it->fbt->leftmost_leaf;
    int index = it->current_leaf ? it->current_index : 0;
    while (leaf) {
        if (index < leaf->header.num_items) return ITEM(leafItemAt(leaf, index));
        leaf = leaf->next;
        index = 0;
    }
    return NULL;
}

fbtreeItem fbtreePeekPrev(fbtreeIterator *iterator) {
    iter *it = iteratorFromOpaque(iterator);
    if (!it->fbt || it->state == ITER_BEFORE_START) return NULL;

    leafNode *leaf = it->current_leaf ? it->current_leaf : it->fbt->rightmost_leaf;
    int index = it->current_leaf ? it->current_index : (leaf ? leaf->header.num_items : 0);
    while (leaf) {
        if (index > 0) return ITEM(leafItemAt(leaf, index - 1));
        leaf = leaf->prev;
        index = leaf ? leaf->header.num_items : 0;
    }
    return NULL;
}

void fbtreeSeekToRank(fbtreeIterator *iterator, unsigned long rank) {
    iter *it = iteratorFromOpaque(iterator);
    if (!it->fbt || !it->fbt->root) {
        it->current_leaf = NULL;
        return;
    }

    node *current = it->fbt->root;
    unsigned long remaining = rank;

    while (!current->is_leaf) {
        innerNode *inner = (innerNode *)current;
        int i = 0;
        while (i < inner->header.num_items && remaining >= innerSizes(inner)[i]) {
            remaining -= innerSizes(inner)[i];
            i++;
        }
        if (i >= inner->header.num_items) {
            it->current_leaf = NULL;
            it->state = ITER_PAST_END;
            return;
        }
        current = innerChildren(inner)[i];
    }

    leafNode *leaf = (leafNode *)current;
    if (remaining >= leaf->header.num_items) {
        it->current_leaf = NULL;
        it->state = ITER_PAST_END;
        return;
    }
    it->current_leaf = leaf;
    it->leaf_count = leaf->header.num_items;
    it->current_index = (uint8_t)remaining;
    it->state = (rank == 0) ? ITER_BEFORE_START : ITER_AT_POSITION;
}

#define SCORE_SIZE sizeof(double) /* Normalized score prefix size */

/* The 8-byte score prefix of a record. Every key is at least SCORE_SIZE long
 * in the zset use; shorter keys (tests) compare as zero-padded. */
static inline int recCmpScore(rec_t r, const char *score) {
    fbKey k = recKey(r);
    if (k.len >= SCORE_SIZE) return memcmp(k.p, score, SCORE_SIZE);
    char pad[SCORE_SIZE] = {0};
    memcpy(pad, k.p, k.len);
    return memcmp(pad, score, SCORE_SIZE);
}

/* Find child index for score lookup (8-byte prefix). */
static int findChildIndexByScore(innerNode *inner, const char *score) {
    if (inner->prefix_len > 0) {
        size_t cmp_len = inner->prefix_len < SCORE_SIZE ? inner->prefix_len : SCORE_SIZE;
        const char *prefix = innerNodeGetPrefix(inner);
        int cmp = memcmp(score, prefix, cmp_len);
        if (cmp < 0) return 0;
        if (cmp > 0) return inner->header.num_items;
    }

    if (inner->prefix_len >= SCORE_SIZE) return 0;

    unsigned char target[FEATURE_SIZE];
    for (int j = 0; j < FEATURE_SIZE; j++) {
        size_t idx = inner->prefix_len + j;
        target[j] = idx < SCORE_SIZE ? (unsigned char)score[idx] : 0;
    }

    int left, right;
    innerFeatureSearch(inner, target, &left, &right);

    while (left < right) {
        int mid = (left + right) / 2;
        if (recCmpScore(innerAnchors(inner)[mid], score) < 0)
            left = mid + 1;
        else
            right = mid;
    }
    return left;
}

/* Binary search in leaf for first element with score >= given score */
static int leafNodeBinarySearchByScore(leafNode *leaf, const char *score) {
    int left = 0, right = leaf->header.num_items;
    while (left < right) {
        int mid = (left + right) / 2;
        if (recCmpScore(leafItemAt(leaf, mid), score) < 0)
            left = mid + 1;
        else
            right = mid;
    }
    return left;
}

long fbtreeSeekToScore(const char *score, fbtreeIterator *iterator) {
    iter *it = iteratorFromOpaque(iterator);
    fbtreeIndex *fbt = it->fbt;
    it->current_leaf = NULL;
    it->current_index = 0;
    it->leaf_count = 0;
    it->state = ITER_AT_POSITION;

    if (!fbt || !fbt->root) {
        it->fbt = NULL;
        return 0;
    }

    node *current = fbt->root;
    long rank = 0;

    while (!current->is_leaf) {
        innerNode *inner = (innerNode *)current;
        int child_idx = findChildIndexByScore(inner, score);
        if (child_idx >= inner->header.num_items)
            child_idx = inner->header.num_items - 1;
        for (int i = 0; i < child_idx; i++)
            rank += innerSizes(inner)[i];
        current = innerChildren(inner)[child_idx];
    }

    leafNode *leaf = (leafNode *)current;
    int pos = leafNodeBinarySearchByScore(leaf, score);
    rank += pos;

    it->fbt = fbt;
    it->current_leaf = leaf;
    it->leaf_count = leaf->header.num_items;
    it->current_index = pos;

    if (pos >= leaf->header.num_items) {
        it->current_leaf = NULL;
        it->leaf_count = 0;
        it->current_index = 0;
        it->state = ITER_PAST_END;
    } else if (pos == 0 && leaf == fbt->leftmost_leaf) {
        it->state = ITER_BEFORE_START;
    }
    return rank;
}

long fbtreeSeekToValue(const_sds value, fbtreeIterator *iterator) {
    iter *it = iteratorFromOpaque(iterator);
    fbtreeIndex *fbt = it->fbt;
    it->current_leaf = NULL;
    it->current_index = 0;
    it->leaf_count = 0;
    it->state = ITER_AT_POSITION;

    if (!fbt || !fbt->root) {
        it->fbt = NULL;
        return 0;
    }

    fbKey vk = sdsKey(value);
    node *current = fbt->root;
    long rank = 0;

    while (!current->is_leaf) {
        innerNode *inner = (innerNode *)current;
        int child_idx = findChildIndex(inner, vk);
        if (child_idx >= inner->header.num_items) child_idx = inner->header.num_items - 1;
        for (int i = 0; i < child_idx; i++)
            rank += innerSizes(inner)[i];
        current = innerChildren(inner)[child_idx];
    }

    leafNode *leaf = (leafNode *)current;
    int pos = leafNodeBinarySearch(leaf, vk);
    rank += pos;

    it->fbt = fbt;
    it->current_leaf = leaf;
    it->leaf_count = leaf->header.num_items;
    it->current_index = pos;

    if (pos >= leaf->header.num_items) {
        it->current_leaf = NULL;
        it->leaf_count = 0;
        it->current_index = 0;
        it->state = ITER_PAST_END;
    } else if (pos == 0 && leaf == fbt->leftmost_leaf) {
        it->state = ITER_BEFORE_START;
    }
    return rank;
}

/* ========== Range Deletion ========== */

/* Boundary paths captured by path builders for use by deleteRangeCore and
 * deleteRangeSameLeaf. Stack-allocated; all arrays bounded by MAX_TREE_DEPTH. */
typedef struct {
    /* Shared path from root to split point */
    node *shared_path[MAX_TREE_DEPTH];
    int shared_left_idx[MAX_TREE_DEPTH];  /* left boundary child index at each level */
    int shared_right_idx[MAX_TREE_DEPTH]; /* right boundary child index at each level */
    int shared_depth;                     /* number of levels in shared path */

    /* Left sub-path from split point's left child down to start leaf */
    node *left_sub_path[MAX_TREE_DEPTH];
    int left_sub_idx[MAX_TREE_DEPTH]; /* child index at each level */
    int left_sub_depth;

    /* Right sub-path from split point's right child down to end leaf */
    node *right_sub_path[MAX_TREE_DEPTH];
    int right_sub_idx[MAX_TREE_DEPTH]; /* child index at each level */
    int right_sub_depth;

    /* Leaf-level boundary indices */
    leafNode *start_leaf;
    int start_idx; /* first index to delete in start_leaf */
    leafNode *end_leaf;
    int end_idx; /* last index to delete in end_leaf */

} BoundaryPaths;

/* Descend from an inner node to a leaf, recording the path. At each inner
 * node level, findChild is called to determine which child to descend into.
 * Returns the leaf node reached.
 *
 * When called with a compile-time-constant function pointer (e.g.,
 * findChildByValueWrapper), the compiler can inline both this helper and the
 * callback at -O2, producing specialized code with no indirect calls. */
typedef int (*findChildFn)(innerNode *inner, const void *key);

static leafNode *descendSubPath(node *start,
                                findChildFn findChild,
                                const void *key,
                                node *path[],
                                int path_idx[],
                                int *path_depth) {
    node *current = start;
    while (!current->is_leaf) {
        innerNode *inner = (innerNode *)current;
        path[*path_depth] = current;
        int ci = findChild(inner, key);
        if (ci >= inner->header.num_items) ci = inner->header.num_items - 1;
        path_idx[*path_depth] = ci;
        (*path_depth)++;
        current = innerChildren(inner)[ci];
    }
    return (leafNode *)current;
}

/* Wrappers to match the findChildFn signature */
static int findChildByScoreWrapper(innerNode *inner, const void *key) {
    return findChildIndexByScore(inner, (const char *)key);
}

static int findChildByValueWrapper(innerNode *inner, const void *key) {
    return findChildIndex(inner, sdsKey((const_sds)key));
}

/* Comparison function for leaf-level index resolution.
 * Returns <0, 0, or >0 like memcmp/sdscmp. */
typedef int (*leafCmpFn)(rec_t element, const void *key);

static int leafCmpByValue(rec_t element, const void *key) {
    return recCmpKey(element, sdsKey((const_sds)key));
}

/* Resolve the start index (first element to delete) in a leaf.
 * Binary search for first element >= key, then advance past equals
 * if the bound is exclusive. */
static int resolveStartIdx(const leafNode *leaf, const void *key, int exclusive, leafCmpFn cmp) {
    int lo = 0, hi = leaf->header.num_items;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (cmp(leafItemAt(leaf, mid), key) < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (exclusive) {
        while (lo < leaf->header.num_items && cmp(leafItemAt(leaf, lo), key) == 0) lo++;
    }
    return lo;
}

/* Resolve the end index (last element to delete) in a leaf.
 * Binary search for first element >= key, then:
 * - inclusive: advance past equals, subtract 1 (last element <= key)
 * - exclusive: subtract 1 (last element < key) */
static int resolveEndIdx(const leafNode *leaf, const void *key, int exclusive, leafCmpFn cmp) {
    int lo = 0, hi = leaf->header.num_items;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (cmp(leafItemAt(leaf, mid), key) < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (exclusive) {
        return lo - 1;
    }
    while (lo < leaf->header.num_items && cmp(leafItemAt(leaf, lo), key) == 0) lo++;
    return lo - 1;
}

/* Resolve the start index in start_leaf and the end index in end_leaf when the
 * two boundaries fall in DIFFERENT leaves, software-pipelining the two binary
 * searches so both leaves' cache misses are outstanding at once (memory-level
 * parallelism). Each `values[mid]` is a pointer to a separately-allocated sds,
 * so every probe is a cache miss; interleaving the two independent searches and
 * prefetching both probe payloads per step lets the out-of-order core overlap
 * them instead of serializing ~2x log2(leaf) misses. Semantics match
 * resolveStartIdx (start) and resolveEndIdx (end). Same-leaf callers should use
 * those helpers directly -- there is only one leaf to search, so there is no
 * independent second stream to overlap. */
static void resolveBothIdxPrefetch(const leafNode *start_leaf, const void *min_key, int min_ex, const leafNode *end_leaf, const void *max_key, int max_ex, leafCmpFn cmp, int *out_start_idx, int *out_end_idx) {
    /* Two independent lower-bound searches (first element >= key) stepped in
     * lockstep. Prefetch both probe payloads before either compare so the misses
     * overlap in the load/fill buffers. */
    int slo = 0, shi = start_leaf->header.num_items;
    int elo = 0, ehi = end_leaf->header.num_items;
    while (slo < shi || elo < ehi) {
        int smid = (slo + shi) / 2;
        int emid = (elo + ehi) / 2;
        if (slo < shi) __builtin_prefetch(leafItemAt(start_leaf, smid));
        if (elo < ehi) __builtin_prefetch(leafItemAt(end_leaf, emid));
        if (slo < shi) {
            if (cmp(leafItemAt(start_leaf, smid), min_key) < 0)
                slo = smid + 1;
            else
                shi = smid;
        }
        if (elo < ehi) {
            if (cmp(leafItemAt(end_leaf, emid), max_key) < 0)
                elo = emid + 1;
            else
                ehi = emid;
        }
    }

    /* start_idx: first element >= min; skip equals when the bound is exclusive. */
    int start_idx = slo;
    if (min_ex) {
        while (start_idx < start_leaf->header.num_items && cmp(leafItemAt(start_leaf, start_idx), min_key) == 0) start_idx++;
    }

    /* end_idx: last element <= max (inclusive) or < max (exclusive). */
    int end_idx = elo;
    if (!max_ex) {
        while (end_idx < end_leaf->header.num_items && cmp(leafItemAt(end_leaf, end_idx), max_key) == 0) end_idx++;
    }
    end_idx -= 1;

    *out_start_idx = start_idx;
    *out_end_idx = end_idx;
}


/* Descend the tree once for a [min_key, max_key] range, recording the shared
 * root->split path and the two sub-paths down to the start/end leaves in `bp`.
 * `findChild` selects score-prefix vs full-value comparison, so this is shared
 * by range-delete and range-count. This only LOCATES the boundary leaves and
 * records the paths; the caller resolves the leaf-local start_idx/end_idx (which
 * lets range-count fuse the two leaf searches). Returns true if both boundaries
 * land in the same leaf (no split), false if the paths diverge at a split node.
 * Callers must first handle the empty-tree, whole-tree, and empty-range
 * short-circuits. */
static bool buildBoundaryPaths(fbtreeIndex *fbt,
                               BoundaryPaths *bp,
                               const void *min_key,
                               const void *max_key,
                               findChildFn findChild) {
    memset(bp, 0, sizeof(*bp));

    node *current = fbt->root;
    int depth = 0;

    while (!current->is_leaf) {
        innerNode *inner = (innerNode *)current;
        bp->shared_path[depth] = current;

        int li = findChild(inner, min_key);
        if (li >= inner->header.num_items) li = inner->header.num_items - 1;
        int ri = findChild(inner, max_key);
        if (ri >= inner->header.num_items) ri = inner->header.num_items - 1;

        bp->shared_left_idx[depth] = li;
        bp->shared_right_idx[depth] = ri;
        depth++;

        if (li == ri) {
            current = innerChildren(inner)[li];
        } else {
            bp->shared_depth = depth;

            /* Descend left sub-path */
            bp->start_leaf = descendSubPath(
                innerChildren(inner)[li], findChild, min_key,
                bp->left_sub_path, bp->left_sub_idx, &bp->left_sub_depth);

            /* Descend right sub-path */
            bp->end_leaf = descendSubPath(
                innerChildren(inner)[ri], findChild, max_key,
                bp->right_sub_path, bp->right_sub_idx, &bp->right_sub_depth);

            return false; /* split */
        }
    }

    /* Both boundaries in the same leaf */
    bp->shared_depth = depth;
    bp->start_leaf = (leafNode *)current;
    bp->end_leaf = (leafNode *)current;
    return true; /* same leaf */
}

/* Compute the global 0-indexed rank of a boundary position recorded in `bp`.
 * `use_right` selects the right (max) boundary indices and sub-path; otherwise
 * the left (min) boundary. `leaf_idx` is the leaf-local offset to add (the
 * boundary's index within its leaf). Rank is the count of elements strictly
 * before the position: sum of child_sizes left of the chosen child index at
 * every level of the shared path and the sub-path, plus leaf_idx. */
static unsigned long rankFromBoundaryPath(const BoundaryPaths *bp, bool use_right, int leaf_idx) {
    unsigned long rank = 0;

    for (int d = 0; d < bp->shared_depth; d++) {
        const innerNode *inner = (const innerNode *)bp->shared_path[d];
        int ci = use_right ? bp->shared_right_idx[d] : bp->shared_left_idx[d];
        for (int i = 0; i < ci; i++) rank += innerSizes(inner)[i];
    }

    int sub_depth = use_right ? bp->right_sub_depth : bp->left_sub_depth;
    for (int d = 0; d < sub_depth; d++) {
        const innerNode *inner = use_right ? (const innerNode *)bp->right_sub_path[d]
                                           : (const innerNode *)bp->left_sub_path[d];
        int ci = use_right ? bp->right_sub_idx[d] : bp->left_sub_idx[d];
        for (int i = 0; i < ci; i++) rank += innerSizes(inner)[i];
    }

    return rank + (unsigned long)leaf_idx;
}

/* Delete a range within a single leaf. The shared_path records the path from
 * root to the leaf's parent for inner node fixup after removal.
 * Returns the number of elements deleted. */
static unsigned long deleteRangeSameLeaf(fbtreeIndex *fbt,
                                         BoundaryPaths *bp,
                                         fbtreeItemCallback callback,
                                         void *callback_ctx) {
    /* Empty range check for score/value paths where resolved indices
     * may indicate no matching elements. Rank paths never hit this. */
    if (bp->start_idx > bp->end_idx || bp->start_idx >= bp->start_leaf->header.num_items || bp->end_idx < 0) return 0;

    leafNode *leaf = bp->start_leaf;
    int start_idx = bp->start_idx;
    int end_idx = bp->end_idx;
    unsigned long deleted = (unsigned long)(end_idx - start_idx + 1);

    /* Update leftmost/rightmost caches if this leaf will become empty */
    if (start_idx == 0 && end_idx == leaf->header.num_items - 1) {
        if (leaf == fbt->leftmost_leaf) fbt->leftmost_leaf = leaf->next;
        if (leaf == fbt->rightmost_leaf) fbt->rightmost_leaf = leaf->prev;
    }

    /* Invoke callback for items being removed */
    if (callback) {
        for (int i = start_idx; i <= end_idx; i++) {
            callback(ITEM(leafItemAt(leaf, i)), callback_ctx);
        }
    }

    /* An anchor is the high key of its child, so it only changes when the
     * child's last record goes. A delete at the front of a leaf (ZPOPMIN,
     * ZREMRANGEBYRANK 0 0) changes no anchor: skip the anchor, feature and
     * prefix refresh then (the refresh decodes the key, so it is not free). */
    bool high_changed = (end_idx == leaf->header.num_items - 1);
    leafDropRange(leaf, start_idx, end_idx + 1, true);

    /* Walk back up shared path: fix sizes and anchors. Each level's child
     * refresh sees the level below after its compaction, if any. */
    for (int d = bp->shared_depth - 1; d >= 0; d--) {
        innerNode *inner = (innerNode *)bp->shared_path[d];
        int ci = bp->shared_left_idx[d];
        innerSizes(inner)[ci] -= deleted;

        if (innerSizes(inner)[ci] == 0) {
            freeEmptyNode(fbt, innerChildren(inner)[ci]);
            innerNodeRemoveChild(inner, ci);
            /* The node's own high key changes only when its last child went.
             * The prefix stays a common prefix of the remaining anchors. */
            high_changed = (ci == inner->header.num_items);
        } else {
            innerCni(inner)[ci] = innerChildren(inner)[ci]->num_items;
            if (high_changed) {
                innerAnchors(inner)[ci] = nodeHighKey(innerChildren(inner)[ci]);
                innerNodeSetFeatures(inner, ci);
                if (ci == 0 || ci == inner->header.num_items - 1) updateCommonPrefix(inner);
                high_changed = (ci == inner->header.num_items - 1);
            }
        }
        /* A leaf compaction moves records, so the handle of this node's high
         * key may have moved even though the key did not (as in
         * subtreeDeleteItem): the parent must re-read it. */
        if (maybeCompactLeaves(fbt, inner)) high_changed = true;
    }


    fbtreePostDeleteCleanup(fbt);
    return deleted;
}

/* Core range deletion engine for the diverged-path case (boundaries in
 * different leaves). Splices the leaf chain, trims boundary leaves, fixes
 * up inner nodes bottom-to-top, and removes empty nodes.
 * If callback is non-NULL, it is invoked for each deleted item before sdsfree.
 * Returns the number of elements deleted. */
static unsigned long deleteRangeCore(fbtreeIndex *fbt, BoundaryPaths *bp, fbtreeItemCallback callback, void *callback_ctx) {
    /* No whole-range empty short-circuit is needed here for the
     * leaf-untouched-on-both-sides case: unlike deleteRangeSameLeaf (where
     * an out-of-range boundary index unambiguously means nothing to delete
     * within that single leaf), a diverged-path range can still be
     * non-empty even when both boundary leaves are untouched, because
     * whole subtrees strictly between the two descent paths -- at the split
     * node's own children, or at any level below either boundary's descent
     * path -- may lie wholly inside [min_key, max_key]. Checking only the
     * split node's immediate children (as an adjacency test) misses middle
     * subtrees that appear one or more levels further down, so no local
     * check here can be both cheap and correct. The splice and fixup below
     * handle the truly-empty case naturally: when there is really nothing
     * in range, every per-level loop below finds no boundary-untouched
     * work and no middle children to free, and the function falls through
     * having deleted (and returned) zero elements. */
    int split_depth = bp->shared_depth - 1;
    if (bp->end_idx < 0 && bp->start_leaf == bp->end_leaf) return 0;

    /* --- Phase 1: Boundaries diverged. Process the split. --- */
    innerNode *split_node = (innerNode *)bp->shared_path[split_depth];
    int li = bp->shared_left_idx[split_depth];
    int ri = bp->shared_right_idx[split_depth];

    leafNode *start_leaf = bp->start_leaf;
    int start_idx = bp->start_idx;
    leafNode *end_leaf = bp->end_leaf;
    int end_idx = bp->end_idx;

    /* --- Phase 2: Splice leaf chain and trim boundary leaves --- */

    /* For score/value-based paths, the boundary indices might be out of range:
     * - start_idx >= start_leaf->num_items: no matching elements in start leaf
     * - end_idx < 0: no matching elements in end leaf
     * In these cases, the boundary leaf is not trimmed at all. */
    bool start_leaf_untouched = (start_idx >= start_leaf->header.num_items);
    bool end_leaf_untouched = (end_idx < 0);

    /* Determine the surviving boundary leaves after trimming */
    bool start_leaf_dies = !start_leaf_untouched && (start_idx == 0);
    bool end_leaf_dies = !end_leaf_untouched && (end_idx == end_leaf->header.num_items - 1);

    /* The last surviving leaf on the left side */
    leafNode *left_survivor = start_leaf_dies ? start_leaf->prev : start_leaf;
    /* The first surviving leaf on the right side */
    leafNode *right_survivor = end_leaf_dies ? end_leaf->next : end_leaf;

    /* Update leftmost/rightmost caches */
    if (fbt->leftmost_leaf == start_leaf && start_leaf_dies) {
        fbt->leftmost_leaf = right_survivor;
    }
    if (fbt->rightmost_leaf == end_leaf && end_leaf_dies) {
        fbt->rightmost_leaf = left_survivor;
    }

    /* Splice the linked list: connect left_survivor <-> right_survivor.
     * All leaves between them become unreachable from the list. */
    if (left_survivor)
        left_survivor->next = right_survivor;
    if (right_survivor)
        right_survivor->prev = left_survivor;

    /* Count deleted elements during splice */
    unsigned long deleted = 0;

    /* Trim boundary leaves (free deleted sds values but keep the leaf node alive).
     * Even for leaves that will be fully freed via freeNodeRecursive, we must
     * zero their num_items so getSubtreeSize returns correct counts during fixup.
     * Skip trimming entirely for untouched boundary leaves (score/value edge case). */
    if (start_leaf_untouched) {
        /* No elements to delete in start leaf — leave it completely untouched */
    } else {
        int from = start_leaf_dies ? 0 : start_idx;
        int to = start_leaf->header.num_items;
        if (callback)
            for (int i = from; i < to; i++) callback(ITEM(leafItemAt(start_leaf, i)), callback_ctx);
        deleted += (unsigned long)(to - from);
        leafDropRange(start_leaf, from, to, true);
    }
    if (end_leaf_untouched) {
        /* No elements to delete in end leaf - leave it completely untouched */
    } else {
        int to = end_leaf_dies ? end_leaf->header.num_items : end_idx + 1;
        if (callback)
            for (int i = 0; i < to; i++) callback(ITEM(leafItemAt(end_leaf, i)), callback_ctx);
        deleted += (unsigned long)to;
        leafDropRange(end_leaf, 0, to, true);
    }

    /* --- Phase 3: Fix up inner nodes bottom-to-top --- */

    /* Fix left subtree: remove children to the right of the left boundary child.
     * These subtrees are fully within the deleted range. Their leaves are already
     * disconnected from the linked list, so freeNodeRecursive is safe. */
    for (int d = bp->left_sub_depth - 1; d >= 0; d--) {
        innerNode *inner = (innerNode *)bp->left_sub_path[d];
        int ci = bp->left_sub_idx[d];

        for (int i = ci + 1; i < inner->header.num_items; i++) {
            deleted += getSubtreeSize(innerChildren(inner)[i]);
            freeNodeRecursive(fbt, innerChildren(inner)[i], callback, callback_ctx);
        }
        inner->header.num_items = ci + 1;

        /* Update or remove the boundary child */
        if (getSubtreeSize(innerChildren(inner)[ci]) == 0) {
            freeEmptyNodeAlreadyUnlinked(fbt, innerChildren(inner)[ci]);
            inner->header.num_items = ci;
        } else {
            innerNodeRefreshChildMeta(inner, ci);
        }
        updateCommonPrefix(inner);
        /* The boundary leaf under a bottom node may now be sparse; its parent
         * (next level up, or the split node) refreshes child_num_items after. */
        maybeCompactLeaves(fbt, inner);
    }

    /* Fix right subtree: remove children to the left of the right boundary child */
    for (int d = bp->right_sub_depth - 1; d >= 0; d--) {
        innerNode *inner = (innerNode *)bp->right_sub_path[d];
        int ci = bp->right_sub_idx[d];

        for (int i = 0; i < ci; i++) {
            deleted += getSubtreeSize(innerChildren(inner)[i]);
            freeNodeRecursive(fbt, innerChildren(inner)[i], callback, callback_ctx);
        }
        if (ci > 0) {
            innerNodeRemoveChildrenRange(inner, 0, ci - 1);
        }

        /* Boundary child is now at index 0 (if we removed left children).
         * Update the recorded index after removal. */
        bp->right_sub_idx[d] = 0;
        int new_ci = 0;
        if (getSubtreeSize(innerChildren(inner)[new_ci]) == 0) {
            freeEmptyNodeAlreadyUnlinked(fbt, innerChildren(inner)[new_ci]);
            innerNodeRemoveChildrenRange(inner, 0, 0);
        } else {
            innerNodeRefreshChildMeta(inner, new_ci);
        }
        updateCommonPrefix(inner);
        maybeCompactLeaves(fbt, inner);
    }

    /* Fix the split node: remove fully-deleted middle children, update boundary children */
    {
        /* Free middle children subtrees (fully inside the range) */
        for (int i = li + 1; i < ri; i++) {
            deleted += getSubtreeSize(innerChildren(split_node)[i]);
            freeNodeRecursive(fbt, innerChildren(split_node)[i], callback, callback_ctx);
        }

        /* Check if boundary subtrees are now empty */
        size_t left_size = getSubtreeSize(innerChildren(split_node)[li]);
        size_t right_size = getSubtreeSize(innerChildren(split_node)[ri]);

        int remove_start = li + 1;
        int remove_end = ri - 1;

        if (left_size == 0) {
            freeNodeRecursive(fbt, innerChildren(split_node)[li], callback, callback_ctx);
            remove_start = li;
        }
        if (right_size == 0) {
            freeNodeRecursive(fbt, innerChildren(split_node)[ri], callback, callback_ctx);
            remove_end = ri;
        }

        if (remove_start <= remove_end) {
            innerNodeRemoveChildrenRange(split_node, remove_start, remove_end);
        }

        /* Refresh metadata for surviving boundary children. After removal,
         * they occupy consecutive indices starting at li. */
        ri = li + (left_size > 0) + (right_size > 0) - 1;
        for (int i = li; i <= ri; i++) {
            innerNodeRefreshChildMeta(split_node, i);
        }
        updateCommonPrefix(split_node);
        /* When both boundary leaves hang off the split node itself, it is the
         * bottom node that just lost items. */
        maybeCompactLeaves(fbt, split_node);
    }

    /* Fix ancestors above the split node */
    for (int d = split_depth - 1; d >= 0; d--) {
        innerNode *inner = (innerNode *)bp->shared_path[d];
        int ci = bp->shared_left_idx[d];

        if (getSubtreeSize(innerChildren(inner)[ci]) == 0) {
            freeEmptyNodeAlreadyUnlinked(fbt, innerChildren(inner)[ci]);
            innerNodeRemoveChild(inner, ci);
        } else {
            innerNodeRefreshChildMeta(inner, ci);
            if (ci == 0 || ci == inner->header.num_items - 1) updateCommonPrefix(inner);
        }
    }


    fbtreePostDeleteCleanup(fbt);

    return deleted;
}

/* Delete elements at ranks [start_rank, end_rank] (0-indexed, inclusive).
 * If callback is non-NULL, it is invoked for each deleted item before sdsfree.
 * Returns the number of elements deleted. */
unsigned long fbtreeDeleteRangeByRank(fbtreeIndex *fbt,
                                      unsigned long start_rank,
                                      unsigned long end_rank,
                                      fbtreeDeleteFn callback,
                                      void *callback_ctx) {
    if (!fbt->root) return 0;

    unsigned long length = fbtreeLength(fbt);
    if (start_rank >= length) return 0;
    if (end_rank >= length) end_rank = length - 1;
    if (start_rank > end_rank) return 0;
    if (start_rank == 0 && end_rank == length - 1) {
        fbtreeDeleteAll(fbt, callback, callback_ctx);
        return length;
    }

    /* Build boundary paths by descending the tree using child_sizes accumulation */
    BoundaryPaths bp;
    memset(&bp, 0, sizeof(bp));

    node *current = fbt->root;
    unsigned long left_remaining = start_rank;
    unsigned long right_remaining = end_rank;
    int depth = 0;

    while (!current->is_leaf) {
        innerNode *inner = (innerNode *)current;
        bp.shared_path[depth] = current;

        int li = 0;
        unsigned long left_acc = 0;
        while (li < inner->header.num_items && left_acc + innerSizes(inner)[li] <= left_remaining) {
            left_acc += innerSizes(inner)[li];
            li++;
        }
        bp.shared_left_idx[depth] = li;
        left_remaining -= left_acc;

        int ri = 0;
        unsigned long right_acc = 0;
        while (ri < inner->header.num_items && right_acc + innerSizes(inner)[ri] <= right_remaining) {
            right_acc += innerSizes(inner)[ri];
            ri++;
        }
        bp.shared_right_idx[depth] = ri;
        right_remaining -= right_acc;

        depth++;

        if (li == ri) {
            current = innerChildren(inner)[li];
        } else {
            bp.shared_depth = depth;

            /* Descend left sub-path */
            node *left_current = innerChildren(inner)[li];
            while (!left_current->is_leaf) {
                innerNode *left_inner = (innerNode *)left_current;
                bp.left_sub_path[bp.left_sub_depth] = left_current;
                int ci = 0;
                unsigned long acc = 0;
                while (ci < left_inner->header.num_items && acc + innerSizes(left_inner)[ci] <= left_remaining) {
                    acc += innerSizes(left_inner)[ci];
                    ci++;
                }
                bp.left_sub_idx[bp.left_sub_depth] = ci;
                left_remaining -= acc;
                bp.left_sub_depth++;
                left_current = innerChildren(left_inner)[ci];
            }
            bp.start_leaf = (leafNode *)left_current;
            bp.start_idx = (int)left_remaining;

            /* Descend right sub-path */
            node *right_current = innerChildren(inner)[ri];
            while (!right_current->is_leaf) {
                innerNode *right_inner = (innerNode *)right_current;
                bp.right_sub_path[bp.right_sub_depth] = right_current;
                int ci = 0;
                unsigned long acc = 0;
                while (ci < right_inner->header.num_items && acc + innerSizes(right_inner)[ci] <= right_remaining) {
                    acc += innerSizes(right_inner)[ci];
                    ci++;
                }
                bp.right_sub_idx[bp.right_sub_depth] = ci;
                right_remaining -= acc;
                bp.right_sub_depth++;
                right_current = innerChildren(right_inner)[ci];
            }
            bp.end_leaf = (leafNode *)right_current;
            bp.end_idx = (int)right_remaining;

            return deleteRangeCore(fbt, &bp, callback, callback_ctx);
        }
    }

    /* Both boundaries in the same leaf */
    bp.shared_depth = depth;
    bp.start_leaf = (leafNode *)current;
    bp.end_leaf = (leafNode *)current;
    bp.start_idx = (int)left_remaining;
    bp.end_idx = (int)right_remaining;
    return deleteRangeSameLeaf(fbt, &bp, callback, callback_ctx);
}

/* Lexicographically next 8-byte score prefix. Returns false when `in` is all
 * 0xFF, i.e. no score prefix sorts above it. Incrementing the big-endian
 * 8-byte value yields the next possible prefix in memcmp order, so an
 * exclusive score bound can be rewritten as an inclusive bound on the next
 * prefix. This is pure byte-string reasoning; it does not assume anything
 * about how scores are normalized. */
static bool scorePrefixNext(const char in[static SCORE_SIZE], char out[static SCORE_SIZE]) {
    memcpy(out, in, SCORE_SIZE);
    for (int i = SCORE_SIZE - 1; i >= 0; i--) {
        unsigned char c = (unsigned char)out[i];
        if (c != 0xFF) {
            out[i] = (char)(c + 1);
            return true;
        }
        out[i] = 0;
    }
    return false;
}

/* Rank of the first element whose score prefix is >= `score`, or the tree
 * length when no such element exists. This is a whole-tree lower bound: it
 * stays correct when a run of elements sharing `score` spans several leaves.
 * Used for the rare unbounded-upper edge (the upper bound reaches past the
 * largest representable score prefix) where a shared two-boundary descent has
 * no finite hi key. */
static unsigned long lowerBoundRankByScore(fbtreeIndex *fbt, const char *score) {
    fbtreeIterator iterator;
    fbtreeInitIterator(&iterator, fbt);
    long rank = fbtreeSeekToScore(score, &iterator);
    /* fbtreeSeekToScore returns the count of elements before the position, so
     * it is never negative (0 for an empty tree). */
    assert(rank >= 0);
    return (unsigned long)rank;
}

/* Turn a score range with inclusive/exclusive bounds into the half-open
 * score-prefix window [lo, hi): every element with lo <= score(e) < hi is in
 * range. Returns false when the window is provably empty. When the upper edge
 * would exceed the largest representable prefix, *hi_unbounded is set (the
 * window runs to the tree end) and hi is left unset.
 *
 * Both edges are expressed as lower-bound prefixes (the first prefix at or
 * above a value), which is what makes the range duplicate-safe: a run of
 * elements sharing a score is included or excluded as a unit even when it spans
 * several leaves. */
static bool scoreRangeBounds(const char *min_score,
                             const char *max_score,
                             int min_ex,
                             int max_ex,
                             char lo[SCORE_SIZE],
                             char hi[SCORE_SIZE],
                             bool *hi_unbounded) {
    *hi_unbounded = false;

    if (min_ex) {
        if (!scorePrefixNext(min_score, lo)) return false; /* nothing sorts above min */
    } else {
        memcpy(lo, min_score, SCORE_SIZE);
    }

    if (max_ex) {
        memcpy(hi, max_score, SCORE_SIZE);
    } else if (!scorePrefixNext(max_score, hi)) {
        *hi_unbounded = true; /* max is the largest possible prefix: no upper cut */
    }

    if (!*hi_unbounded && memcmp(lo, hi, SCORE_SIZE) >= 0) return false;
    return true;
}

/* Two independent lower-bound searches (first element with score prefix >= key)
 * over two DIFFERENT leaves, stepped in lockstep so both leaves' pointer-chase
 * cache misses are outstanding at once (memory-level parallelism). Each
 * values[mid] is a separately allocated sds, so every probe is a miss;
 * interleaving the two searches and prefetching both payloads per step lets the
 * out-of-order core overlap them instead of serializing 2*log2(leaf) misses.
 * Mirrors resolveBothIdxPrefetch but resolves pure lower bounds (both edges are
 * "first >= key"), which is the half-open form the score range needs. */
static void lowerBoundBothByScore(const leafNode *lo_leaf, const char *lo, const leafNode *hi_leaf, const char *hi, int *out_lo_idx, int *out_hi_idx) {
    int llo = 0, lhi = lo_leaf->header.num_items;
    int hlo = 0, hhi = hi_leaf->header.num_items;
    while (llo < lhi || hlo < hhi) {
        int lmid = (llo + lhi) / 2;
        int hmid = (hlo + hhi) / 2;
        if (llo < lhi) __builtin_prefetch(leafItemAt(lo_leaf, lmid));
        if (hlo < hhi) __builtin_prefetch(leafItemAt(hi_leaf, hmid));
        if (llo < lhi) {
            if (recCmpScore(leafItemAt(lo_leaf, lmid), lo) < 0)
                llo = lmid + 1;
            else
                lhi = lmid;
        }
        if (hlo < hhi) {
            if (recCmpScore(leafItemAt(hi_leaf, hmid), hi) < 0)
                hlo = hmid + 1;
            else
                hhi = hmid;
        }
    }
    *out_lo_idx = llo;
    *out_hi_idx = hlo;
}

/* Resolve a finite half-open score window [lo, hi) with ONE shared tree descent
 * (see buildBoundaryPaths). Fills `bp` with both boundary leaves and their
 * sub-paths, records the lower-bound leaf indices (bp->start_idx = first element
 * >= lo; the hi lower bound is returned via *out_hi_idx), and reports the global
 * ranks of both edges. Returns whether both edges fall in the same leaf.
 *
 * Both leaf-local edges use lower-bound ("first element with score prefix >=
 * key") resolution; the child_sizes accumulation in rankFromBoundaryPath turns
 * each leaf-local index into a global rank, all from a single root->leaf
 * descent. Because both edges are lower bounds the window is duplicate-score
 * safe: hi marks the first element excluded from the range, so an equal-score
 * run is kept or dropped as a unit even when it continues into the next leaf. */
static bool scoreRangeSharedDescent(fbtreeIndex *fbt, const char *lo, const char *hi, BoundaryPaths *bp, int *out_hi_idx, unsigned long *out_start_rank, unsigned long *out_end_rank) {
    bool same_leaf = buildBoundaryPaths(fbt, bp, lo, hi, findChildByScoreWrapper);

    int lo_idx, hi_idx;
    if (same_leaf) {
        /* One leaf: nothing independent to overlap, resolve directly. */
        lo_idx = leafNodeBinarySearchByScore(bp->start_leaf, lo);
        hi_idx = leafNodeBinarySearchByScore(bp->end_leaf, hi);
    } else {
        /* Two leaves: software-pipeline the searches so the misses overlap. */
        lowerBoundBothByScore(bp->start_leaf, lo, bp->end_leaf, hi, &lo_idx, &hi_idx);
    }

    bp->start_idx = lo_idx;
    *out_hi_idx = hi_idx;
    *out_start_rank = rankFromBoundaryPath(bp, false, lo_idx);
    *out_end_rank = rankFromBoundaryPath(bp, true, hi_idx);
    return same_leaf;
}

/* Delete elements with score prefix in [min_score, max_score].
 * min_ex/max_ex: if true, the corresponding bound is exclusive.
 * Score is an 8-byte big-endian normalized prefix (as stored in the tree).
 * If callback is non-NULL, it is invoked for each deleted item before sdsfree.
 * Returns the number of elements deleted. */
unsigned long fbtreeDeleteRangeByScore(fbtreeIndex *fbt,
                                       const char *min_score,
                                       const char *max_score,
                                       int min_ex,
                                       int max_ex,
                                       fbtreeDeleteFn callback,
                                       void *callback_ctx) {
    if (!fbt->root) return 0;

    /* Delete-all short-circuit: when both bounds fall outside the stored score
     * range every element qualifies, so free the whole tree in one pass rather
     * than descending for boundaries. */
    rec_t first = leafNodeLowKey(fbt->leftmost_leaf);
    rec_t last = leafNodeHighKey(fbt->rightmost_leaf);
    int min_covers = min_ex ? (-recCmpScore(first, min_score)) < 0 : (-recCmpScore(first, min_score)) <= 0;
    int max_covers = max_ex ? (-recCmpScore(last, max_score)) > 0 : (-recCmpScore(last, max_score)) >= 0;
    if (min_covers && max_covers) {
        unsigned long count = fbtreeLength(fbt);
        fbtreeDeleteAll(fbt, callback, callback_ctx);
        return count;
    }

    char lo[SCORE_SIZE], hi[SCORE_SIZE];
    bool hi_unbounded;
    if (!scoreRangeBounds(min_score, max_score, min_ex, max_ex, lo, hi, &hi_unbounded)) return 0;

    if (hi_unbounded) {
        /* Range runs to the tree end: the upper bound reaches past the largest
         * representable score prefix, so there is no finite hi key to anchor the
         * right boundary of a shared descent. min is finite here (the fully
         * covered range was handled by the delete-all short-circuit above). One
         * lower-bound seek plus the rank-based delete. */
        unsigned long start = lowerBoundRankByScore(fbt, lo);
        unsigned long length = fbtreeLength(fbt);
        if (length <= start) return 0;
        return fbtreeDeleteRangeByRank(fbt, start, length - 1, callback, callback_ctx);
    }

    /* Single shared descent locates both boundary leaves and records the paths
     * that deleteRangeCore / deleteRangeSameLeaf consume. The hi lower bound is
     * the first element NOT in range, so the last element to delete sits one
     * position before it (end_idx = hi_idx - 1). When hi_idx == 0 the end leaf
     * holds no in-range element and end_idx becomes -1, the "end leaf untouched"
     * case the delete engine handles for the value path as well. */
    BoundaryPaths bp;
    int hi_idx;
    unsigned long start_rank, end_rank;
    bool same_leaf = scoreRangeSharedDescent(fbt, lo, hi, &bp, &hi_idx, &start_rank, &end_rank);
    if (end_rank <= start_rank) return 0; /* empty range */
    bp.end_idx = hi_idx - 1;
    return same_leaf ? deleteRangeSameLeaf(fbt, &bp, callback, callback_ctx)
                     : deleteRangeCore(fbt, &bp, callback, callback_ctx);
}

/* Delete elements with value in [min_val, max_val] using full sds comparison.
 * min_ex/max_ex: if true, the corresponding bound is exclusive.
 * If callback is non-NULL, it is invoked for each deleted item before sdsfree.
 * Returns the number of elements deleted. */
unsigned long fbtreeDeleteRangeByValue(fbtreeIndex *fbt,
                                       const_sds min_val,
                                       const_sds max_val,
                                       int min_ex,
                                       int max_ex,
                                       fbtreeDeleteFn callback,
                                       void *callback_ctx) {
    if (!fbt->root) return 0;

    /* Delete-all short-circuit */
    rec_t first = leafNodeLowKey(fbt->leftmost_leaf);
    rec_t last = leafNodeHighKey(fbt->rightmost_leaf);
    int min_covers = min_ex ? (-recCmpKey(first, sdsKey(min_val))) < 0 : (-recCmpKey(first, sdsKey(min_val))) <= 0;
    int max_covers = max_ex ? (-recCmpKey(last, sdsKey(max_val))) > 0 : (-recCmpKey(last, sdsKey(max_val))) >= 0;
    if (min_covers && max_covers) {
        unsigned long count = fbtreeLength(fbt);
        fbtreeDeleteAll(fbt, callback, callback_ctx);
        return count;
    }

    /* Quick check: empty range */
    int range_cmp = sdscmp(min_val, max_val);
    if (range_cmp > 0 || (range_cmp == 0 && (min_ex || max_ex))) return 0;

    /* Descend once to build the boundary paths, then delete. */
    BoundaryPaths bp;
    bool same_leaf = buildBoundaryPaths(fbt, &bp, min_val, max_val, findChildByValueWrapper);
    bp.start_idx = resolveStartIdx(bp.start_leaf, min_val, min_ex, leafCmpByValue);
    bp.end_idx = resolveEndIdx(bp.end_leaf, max_val, max_ex, leafCmpByValue);
    return same_leaf ? deleteRangeSameLeaf(fbt, &bp, callback, callback_ctx)
                     : deleteRangeCore(fbt, &bp, callback, callback_ctx);
}

/* Count elements with score prefix in [min_score, max_score] via a single
 * shared descent (see buildBoundaryPaths), then rank arithmetic:
 * count = end_rank - start_rank. min_ex/max_ex mark the corresponding bound
 * exclusive. Score is an 8-byte big-endian normalized prefix (as stored). */
unsigned long fbtreeCountRangeByScore(fbtreeIndex *fbt,
                                      const char *min_score,
                                      const char *max_score,
                                      int min_ex,
                                      int max_ex) {
    if (!fbt->root) return 0;

    /* Whole-tree short-circuit: when both bounds fall outside the stored score
     * range every element qualifies, so answer with the tree length rather than
     * paying for the two boundary descents. `ZCOUNT key -inf +inf` is the common
     * case this serves. */
    rec_t first = leafNodeLowKey(fbt->leftmost_leaf);
    rec_t last = leafNodeHighKey(fbt->rightmost_leaf);
    int min_covers = min_ex ? (-recCmpScore(first, min_score)) < 0 : (-recCmpScore(first, min_score)) <= 0;
    int max_covers = max_ex ? (-recCmpScore(last, max_score)) > 0 : (-recCmpScore(last, max_score)) >= 0;
    if (min_covers && max_covers) return fbtreeLength(fbt);

    char lo[SCORE_SIZE], hi[SCORE_SIZE];
    bool hi_unbounded;
    if (!scoreRangeBounds(min_score, max_score, min_ex, max_ex, lo, hi, &hi_unbounded)) return 0;

    /* Unbounded upper edge (upper bound reaches past the largest representable
     * score prefix): one lower-bound seek; the rest of the tree is in range. */
    if (hi_unbounded) return fbtreeLength(fbt) - lowerBoundRankByScore(fbt, lo);

    /* Finite window: one shared descent yields both boundary ranks. */
    BoundaryPaths bp;
    int hi_idx;
    unsigned long start_rank, end_rank;
    scoreRangeSharedDescent(fbt, lo, hi, &bp, &hi_idx, &start_rank, &end_rank);
    return end_rank > start_rank ? end_rank - start_rank : 0;
}

/* Count elements with packed value in [min_val, max_val] via a single shared
 * descent (see buildBoundaryPaths), then rank arithmetic. min_ex/max_ex mark the
 * corresponding bound exclusive. Values are full packed [score][element] sds. */
unsigned long fbtreeCountRangeByValue(fbtreeIndex *fbt,
                                      const_sds min_val,
                                      const_sds max_val,
                                      int min_ex,
                                      int max_ex) {
    if (!fbt->root) return 0;

    /* Whole-tree short-circuit */
    rec_t first = leafNodeLowKey(fbt->leftmost_leaf);
    rec_t last = leafNodeHighKey(fbt->rightmost_leaf);
    int min_covers = min_ex ? (-recCmpKey(first, sdsKey(min_val))) < 0 : (-recCmpKey(first, sdsKey(min_val))) <= 0;
    int max_covers = max_ex ? (-recCmpKey(last, sdsKey(max_val))) > 0 : (-recCmpKey(last, sdsKey(max_val))) >= 0;
    if (min_covers && max_covers) return fbtreeLength(fbt);

    /* Empty range */
    int range_cmp = sdscmp(min_val, max_val);
    if (range_cmp > 0 || (range_cmp == 0 && (min_ex || max_ex))) return 0;

    BoundaryPaths bp;
    bool same_leaf = buildBoundaryPaths(fbt, &bp, min_val, max_val, findChildByValueWrapper);
    if (same_leaf) {
        /* One leaf: nothing to overlap, resolve directly. */
        bp.start_idx = resolveStartIdx(bp.start_leaf, min_val, min_ex, leafCmpByValue);
        bp.end_idx = resolveEndIdx(bp.end_leaf, max_val, max_ex, leafCmpByValue);
    } else {
        /* Two leaves: software-pipeline the searches so both misses overlap. */
        resolveBothIdxPrefetch(bp.start_leaf, min_val, min_ex, bp.end_leaf, max_val, max_ex,
                               leafCmpByValue, &bp.start_idx, &bp.end_idx);
    }

    unsigned long start_rank = rankFromBoundaryPath(&bp, false, bp.start_idx);
    unsigned long end_rank = rankFromBoundaryPath(&bp, true, bp.end_idx + 1);
    return end_rank > start_rank ? end_rank - start_rank : 0;
}

/* ========== Item API ========== */

const char *fbtreeItemGetKey(fbtreeItem item, size_t *len) {
    return fbtreeItemKey(REC(item), len);
}

sds fbtreeItemDupKey(fbtreeItem item) {
    fbKey k = recKey(REC(item));
    return sdsnewlen(k.p, k.len);
}

int fbtreeItemCmpSds(fbtreeItem item, const_sds key) {
    return recCmpKey(REC(item), sdsKey(key));
}

size_t fbtreeItemExtraAllocSize(fbtreeItem item) {
    rec_t h = REC(item);
    return fbtreeItemIsEscape(h) ? sdsAllocSize(fbtreeItemEscapeSds(h)) : 0;
}

fbtreeItem fbtreeItemCreateDetached(const char *key, size_t len) {
    sds esc = NULL;
    if (len > FBTREE_EMBED_MAX_KEY) {
        esc = sdsnewlen(key, len);
        key = esc;
    }
    char rb[FBTREE_ITEM_MAX_RECORD];
    size_t rs = fbtreeItemEncodeRec(rb, key, len, esc);
    size_t hdr = len > FBTREE_EMBED_MAX_KEY ? 2 : fbtreeItemHdrForKey(len);
    char *b = zmalloc(rs);
    fbtreeItemCopyRecord(b, rb + hdr, hdr, rs);
    return ITEM(b + hdr);
}

void fbtreeItemFreeDetached(fbtreeItem item) {
    rec_t h = REC(item);
    if (fbtreeItemIsEscape(h)) sdsfree(fbtreeItemEscapeSds(h));
    zfree((void *)fbtreeItemRecordStart(h));
}

void fbtreeItemReleaseBuffer(fbtreeItem item) {
    rec_t h = REC(item);
    if (fbtreeItemIsEscape(h)) sdsfree(fbtreeItemEscapeSds(h));
}
