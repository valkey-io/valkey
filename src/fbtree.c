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

#if HAVE_X86_SIMD
#include <immintrin.h>
#elif HAVE_ARM_NEON
#include <arm_neon.h>
#endif

static_assert(FBTREE_ITEM_BUF_SIZE >= FBTREE_ITEM_MAX_RECORD && FBTREE_ITEM_BUF_SIZE >= FBTREE_ITEM_ESC_RECORD,
              "pop buffer must hold the largest record");

/* Item handle inside this file. */
typedef const char *rec_t;
/* A key to compare against: bytes and length. */
typedef struct {
    const char *p;
    size_t len;
} fbKey;
/* A key about to be inserted. esc != NULL iff the key is long (escaped): then
 * k.p == esc and the record takes ownership of esc. */
typedef struct {
    fbKey k;
    sds esc;
    size_t recsz;                         /* size of the encoded record in rec */
    char rec[FBTREE_ITEM_MAX_RECORD]; /* the record to store */
} newKey;

#define ITEM(r) ((fbtreeItem)(const void *)(r))
#define REC(i) ((rec_t)(const void *)(i))

/* Key of a record. */
static inline fbKey recKey(rec_t r) {
    fbKey k;
    k.p = fbtreeItemKey(r, &k.len);
    return k;
}
static inline fbKey sdsKey(const_sds s) {
    fbKey k = {s, sdslen(s)};
    return k;
}
static inline int keyCmp(fbKey a, fbKey b) {
    size_t m = a.len < b.len ? a.len : b.len;
    int c = m ? memcmp(a.p, b.p, m) : 0;
    if (c) return c;
    return a.len < b.len ? -1 : (a.len > b.len ? 1 : 0);
}
/* Compare a record with a key. */
static inline int recCmpKey(rec_t a, fbKey b) {
    return keyCmp(recKey(a), b);
}
static inline int recCmpRec(rec_t a, rec_t b) {
    return keyCmp(recKey(a), recKey(b));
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


/* ---- Inner node capacity classes and accessors ----
 * IC(cap, stride, bytes): block layout for a class with `cap` child slots and
 * feature rows of `stride` bytes, in an allocation of `bytes`. The inline prefix
 * buffer gets the space the arrays leave over, rounded down to 16 so the feature rows (16 B SIMD loads) start 16-byte aligned and the arrays
 * stay aligned. */
#define IC_EMBED(cap_, stride_, bytes_) \
    ((((bytes_) - INNER_HDR - FEATURE_SIZE * (stride_) - (cap_) * (2 * sizeof(void *) + sizeof(size_t)) - (cap_)) / 16) * 16)
#define IC_FEAT(cap_, stride_, bytes_) (INNER_HDR + IC_EMBED(cap_, stride_, bytes_))
#define IC_ANCH(cap_, stride_, bytes_) (IC_FEAT(cap_, stride_, bytes_) + FEATURE_SIZE * (stride_))
#define IC_CHILD(cap_, stride_, bytes_) (IC_ANCH(cap_, stride_, bytes_) + (cap_) * sizeof(void *))
#define IC_SIZES(cap_, stride_, bytes_) (IC_CHILD(cap_, stride_, bytes_) + (cap_) * sizeof(void *))
#define IC_CNI(cap_, stride_, bytes_) (IC_SIZES(cap_, stride_, bytes_) + (cap_) * sizeof(size_t))
#define IC(cap_, stride_, bytes_)                                                               \
    {.cap = (cap_), .stride = (stride_), .embed = IC_EMBED(cap_, stride_, bytes_),              \
     .off_feat = IC_FEAT(cap_, stride_, bytes_), .off_anch = IC_ANCH(cap_, stride_, bytes_),    \
     .off_child = IC_CHILD(cap_, stride_, bytes_), .off_sizes = IC_SIZES(cap_, stride_, bytes_), \
     .off_cni = IC_CNI(cap_, stride_, bytes_), .bytes = (bytes_)}

static const innerClass inner_classes[INNER_NUM_CLASSES] = {
    IC(8, 16, INNER_CLASS_0_BYTES),
    IC(16, 16, INNER_CLASS_1_BYTES),
    IC(32, 32, INNER_CLASS_2_BYTES),
    IC(NODE_SIZE, FEATURE_ROW_SIZE, INNER_CLASS_3_BYTES),
};
#define INNER_TOP_CLASS (INNER_NUM_CLASSES - 1)

static_assert(IC_EMBED(8, 16, INNER_CLASS_0_BYTES) >= sizeof(char *), "class 0 prefix buffer must hold a pointer");
static_assert(IC_EMBED(16, 16, INNER_CLASS_1_BYTES) >= sizeof(char *), "class 1 prefix buffer must hold a pointer");
static_assert(IC_EMBED(32, 32, INNER_CLASS_2_BYTES) >= sizeof(char *), "class 2 prefix buffer must hold a pointer");
static_assert(IC_EMBED(NODE_SIZE, FEATURE_ROW_SIZE, INNER_CLASS_3_BYTES) >= sizeof(char *), "top class prefix buffer must hold a pointer");
static_assert(IC_EMBED(NODE_SIZE, FEATURE_ROW_SIZE, INNER_CLASS_3_BYTES) <= EMBED_PREFIX_LEN,
              "EMBED_PREFIX_LEN is the top class inline prefix size");
static_assert(IC_CNI(8, 16, INNER_CLASS_0_BYTES) + 8 <= INNER_CLASS_0_BYTES, "class 0 overflows");
static_assert(IC_CNI(16, 16, INNER_CLASS_1_BYTES) + 16 <= INNER_CLASS_1_BYTES, "class 1 overflows");
static_assert(IC_CNI(32, 32, INNER_CLASS_2_BYTES) + 32 <= INNER_CLASS_2_BYTES, "class 2 overflows");
static_assert(IC_CNI(NODE_SIZE, FEATURE_ROW_SIZE, INNER_CLASS_3_BYTES) + NODE_SIZE <= INNER_CLASS_3_BYTES, "top class overflows");
static_assert(IC_FEAT(8, 16, INNER_CLASS_0_BYTES) % 16 == 0 && IC_FEAT(16, 16, INNER_CLASS_1_BYTES) % 16 == 0 &&
                  IC_FEAT(32, 32, INNER_CLASS_2_BYTES) % 16 == 0 &&
                  IC_FEAT(NODE_SIZE, FEATURE_ROW_SIZE, INNER_CLASS_3_BYTES) % 16 == 0,
              "feature rows must start 16-byte aligned in every class");
static_assert(NODE_SIZE <= 64 && 8 <= 16 && 16 <= 16 && 32 <= 32, "feature row stride must cover capacity");

static inline const innerClass *innerClassOf(const innerNode *inner) {
    return &inner_classes[inner->header.cls];
}
static inline char *innerBytes(const innerNode *inner, size_t off) {
    return (char *)inner + off;
}

/* Hot path: most inner nodes of a large tree are in the top class. Testing the
 * class with a branch and using compile-time offsets for it (instead of loading
 * the offsets from inner_classes[cls]) lets the CPU speculate past the class
 * byte: the loads of the feature row, anchors, children and sizes can start at
 * once, while a table lookup would make them wait for the class byte and then
 * the table, one more serial step per tree level. The other classes (small
 * roots) take the table. */
#define INNER_IS_TOP(inner) __builtin_expect((inner)->header.cls == INNER_TOP_CLASS, 1)
#define TOP_OFF_FEAT IC_FEAT(NODE_SIZE, FEATURE_ROW_SIZE, INNER_CLASS_3_BYTES)
#define TOP_OFF_ANCH IC_ANCH(NODE_SIZE, FEATURE_ROW_SIZE, INNER_CLASS_3_BYTES)
#define TOP_OFF_CHILD IC_CHILD(NODE_SIZE, FEATURE_ROW_SIZE, INNER_CLASS_3_BYTES)
#define TOP_OFF_SIZES IC_SIZES(NODE_SIZE, FEATURE_ROW_SIZE, INNER_CLASS_3_BYTES)
#define TOP_OFF_CNI IC_CNI(NODE_SIZE, FEATURE_ROW_SIZE, INNER_CLASS_3_BYTES)
#define TOP_EMBED IC_EMBED(NODE_SIZE, FEATURE_ROW_SIZE, INNER_CLASS_3_BYTES)

static inline rec_t *innerAnchors(const innerNode *inner) {
    if (INNER_IS_TOP(inner)) return (rec_t *)(void *)innerBytes(inner, TOP_OFF_ANCH);
    return (rec_t *)(void *)innerBytes(inner, innerClassOf(inner)->off_anch);
}
static inline node **innerChildren(const innerNode *inner) {
    if (INNER_IS_TOP(inner)) return (node **)(void *)innerBytes(inner, TOP_OFF_CHILD);
    return (node **)(void *)innerBytes(inner, innerClassOf(inner)->off_child);
}
static inline size_t *innerSizes(const innerNode *inner) {
    if (INNER_IS_TOP(inner)) return (size_t *)(void *)innerBytes(inner, TOP_OFF_SIZES);
    return (size_t *)(void *)innerBytes(inner, innerClassOf(inner)->off_sizes);
}
static inline uint8_t *innerCni(const innerNode *inner) {
    if (INNER_IS_TOP(inner)) return (uint8_t *)innerBytes(inner, TOP_OFF_CNI);
    return (uint8_t *)innerBytes(inner, innerClassOf(inner)->off_cni);
}
/* Feature row j: `stride` bytes, one byte per child slot. */
static inline char *innerFeatRow(const innerNode *inner, int j) {
    if (INNER_IS_TOP(inner)) return innerBytes(inner, TOP_OFF_FEAT) + (size_t)j * FEATURE_ROW_SIZE;
    const innerClass *c = innerClassOf(inner);
    return innerBytes(inner, c->off_feat) + (size_t)j * c->stride;
}
/* Bytes of the inline prefix buffer. */
static inline size_t innerEmbed(const innerNode *inner) {
    if (INNER_IS_TOP(inner)) return TOP_EMBED;
    return innerClassOf(inner)->embed;
}
static inline char *innerPrefixBuf(const innerNode *inner) {
    return innerBytes(inner, INNER_HDR);
}
static inline int innerCap(const innerNode *inner) {
    return innerClassOf(inner)->cap;
}

/* Get low_key (minimum) from leaf node - leaves are always kept sorted */
static rec_t leafNodeLowKey(leafNode *leaf) {
    return (leaf->header.num_items == 0) ? NULL : leafItemAt(leaf, 0);
}

/* Get high_key pointer from leaf node */
static rec_t leafNodeHighKey(leafNode *leaf) {
    return (leaf->header.num_items == 0) ? NULL : leafItemAt(leaf, leaf->header.num_items - 1);
}

/* Get high_key (maximum anchor) from any node type */
static rec_t nodeHighKey(node *n) {
    if (n->is_leaf) {
        return leafNodeHighKey((leafNode *)n);
    }
    innerNode *inner = (innerNode *)n;
    return (inner->header.num_items == 0) ? NULL : innerAnchors(inner)[inner->header.num_items - 1];
}

/* Get feature byte j from key k, biased for SIMD signed comparison.
 * Returns 0 ^ FEATURE_BIAS if the key is shorter than prefix_len + j. */
static char getFeatureByte(fbKey k, size_t prefix_len, int j) {
    size_t idx = prefix_len + j;
    unsigned char raw = (idx < k.len) ? (unsigned char)k.p[idx] : 0;
    return (char)(raw ^ FEATURE_BIAS);
}

node **fbtreeInnerChildren(innerNode *inner) {
    return innerChildren(inner);
}
size_t *fbtreeInnerSizes(innerNode *inner) {
    return innerSizes(inner);
}

static inline bool innerNodeHasLongPrefix(innerNode *inner) {
    return inner->prefix_len > innerEmbed(inner);
}

static inline const char *innerNodeGetPrefix(innerNode *inner) {
    if (innerNodeHasLongPrefix(inner)) {
        char **ptr = (char **)(void *)&innerPrefixBuf(inner)[LONG_PREFIX_PTR_OFFSET];
        return *ptr;
    }
    return innerPrefixBuf(inner);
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

/* Record moves by reason (INFO stats fbtree_moves_*), process wide. */
long long fbtree_moves[FBTREE_MOVE_REASONS];
static int move_reason = FBTREE_MOVE_OTHER;
#define WITH_REASON(r, ...)           \
    do {                              \
        int saved_reason_ = move_reason; \
        move_reason = (r);            \
        __VA_ARGS__;                  \
        move_reason = saved_reason_;  \
    } while (0)

/* Report the moves of all records of a rebuilt leaf (old block still
 * allocated), one per-record hook call each. */
static void notifyMovedBatch(fbtreeIndex *fbt, rec_t *olds, rec_t *news, int n) {
    fbtree_moves[move_reason] += n;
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

#define LEAF_MAX_CLASS (LEAF_NUM_CLASSES - 1)

/* Smallest leaf class of at least `bytes`, or -1 if none. */
static int leafClassFor(size_t bytes) {
    for (int c = 0; c < LEAF_NUM_CLASSES; c++) {
        if (leaf_class_bytes[c] >= bytes) return c;
    }
    return -1;
}

/* Leaves are plain blocks of a natural size class (zmalloc of exactly the
 * class size), no alignment needed: the tree never derives a leaf from a
 * handle. */
static leafNode *leafNodeCreate(fbtreeIndex *fbt, int cls) {
    assert(cls >= 0 && cls < LEAF_NUM_CLASSES);
    size_t cap = leaf_class_bytes[cls];
    leafNode *leaf = zmalloc(cap);
    /* Leaf classes are multiples of 16 and blocks are at least 8-aligned, so a
     * block copy or relocation keeps the 8-alignment of escape pointers. */
    assert(((uintptr_t)leaf & 7) == 0);
    memset(leaf, 0, LEAF_HDR);
    leaf->header.is_leaf = true;
    leaf->header.cls = (uint8_t)cls;
    leaf->top = (uint16_t)cap;
    fbt->num_leaves++;
    fbt->leaf_bytes += cap;
    return leaf;
}

static inline size_t leafUsed(const leafNode *l) {
    return 2u * l->header.num_items + l->live;
}
static inline size_t leafFreeTotal(const leafNode *l) {
    return leafCap(l) - LEAF_HDR - leafUsed(l);
}
static inline size_t leafFreeContig(const leafNode *l) {
    return (size_t)l->top - (LEAF_HDR + 2u * l->header.num_items);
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

static inline uint16_t get16(const char *p) {
    uint16_t v;
    memcpy(&v, p, 2);
    return v;
}
static inline void put16(char *p, uint16_t v) {
    memcpy(p, &v, 2);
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
    if (nm) WITH_REASON(FBTREE_MOVE_HEAP, notifyMovedBatch(fbt, olds, news, nm));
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
static leafNode *leafRebuild(fbtreeIndex *fbt, leafNode *leaf, int cls) {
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
    notifyMovedBatch(fbt, olds, news, n);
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

static size_t getSubtreeSize(node *n) {
    if (n->is_leaf) {
        return n->num_items;
    } else {
        innerNode *inner = (innerNode *)n;
        size_t total = 0;
        for (int i = 0; i < inner->header.num_items; i++) {
            total += innerSizes(inner)[i];
        }
        return total;
    }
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
        WITH_REASON(FBTREE_MOVE_SPLIT, notifyMovedBatch(fbt, olds, news, n - m));
    }
    leafDropRange(left_leaf, m, n, false);
    linkLeafRight(left_leaf, right_leaf);
    leafNode *new_left = left_leaf;
    int lcls = leafClassFor(LEAF_HDR + leafUsed(left_leaf) + (to_left ? rec : 0));
    assert(lcls >= 0);
    if (lcls < left_leaf->header.cls) WITH_REASON(FBTREE_MOVE_SPLIT, new_left = leafRebuild(fbt, left_leaf, lcls));

    insertResult leaf_result = to_left ? leafNodeInsert(fbt, new_left, nk) : leafNodeInsert(fbt, right_leaf, nk);

    return (insertResult){
        .updated_anchor = leafNodeHighKey(new_left),
        .new_node = (node *)right_leaf,
        .new_node_anchor = leafNodeHighKey(right_leaf),
        .inserted_item = leaf_result.inserted_item,
        .replaced = new_left != left_leaf ? (node *)new_left : NULL};
}

/* Scalar implementation - always available for testing */
static void featureSearchSIMD_scalar(const char *features, int stride,
                                     int num_keys,
                                     const unsigned char target[FEATURE_SIZE],
                                     int *out_left,
                                     int *out_right) {
    int left = 0, right = num_keys;

    for (int i = 0; i < num_keys; i++) {
        int cmp = 0;
        for (int row = 0; row < FEATURE_SIZE && cmp == 0; row++) {
            signed char target_biased = (signed char)(target[row] ^ FEATURE_BIAS);
            cmp = target_biased - (signed char)features[row * stride + i];
        }
        if (cmp <= 0) {
            left = i;
            break;
        }
        left = i + 1;
    }

    right = left;
    for (int i = left; i < num_keys; i++) {
        int cmp = 0;
        for (int row = 0; row < FEATURE_SIZE && cmp == 0; row++) {
            signed char target_biased = (signed char)(target[row] ^ FEATURE_BIAS);
            cmp = target_biased - (signed char)features[row * stride + i];
        }
        if (cmp < 0) break;
        right = i + 1;
    }

    *out_left = left;
    *out_right = right;
}

/* SIMD feature search: finds range [out_left, out_right) of keys matching target.
 * Features are stored pre-biased (XOR'd with 0x80), so we only bias the target.
 * Bitmasks track candidates (ge_mask: target >= key, le_mask: target <= key). */
#define FS_INLINE static inline __attribute__((always_inline))
#define FS_ARGS const char *features, int num_keys, const unsigned char target[FEATURE_SIZE], int *out_left, int *out_right
#define FS_CALL features, num_keys, target, out_left, out_right

#if HAVE_X86_SIMD

/* The stride is a compile-time constant in every caller (the node class is
 * dispatched once in featureSearchSIMD), so the chunk loops unroll fully. */
ATTRIBUTE_TARGET_AVX2
FS_INLINE void featureSearchSIMD_avx2(const char *features, int stride,
                                   int num_keys,
                                   const unsigned char target[FEATURE_SIZE],
                                   int *out_left,
                                   int *out_right) {
    uint64_t valid_mask = (num_keys >= 64) ? ~0ULL : (1ULL << num_keys) - 1;
    uint64_t ge_mask = valid_mask;
    uint64_t le_mask = valid_mask;

    for (int row = 0; row < FEATURE_SIZE && (ge_mask || le_mask); row++) {
        /* Bias target to match pre-biased features */
        __m256i target_biased = _mm256_set1_epi8((char)(target[row] ^ FEATURE_BIAS));
        uint64_t gt_this = 0, lt_this = 0;

        /* Process one feature row (stride is 32 or 64) in 32-byte chunks.
         * Never reads past the row: stride is the row size of this node's class. */
        for (int chunk = 0; chunk < stride / 32; chunk++) {
            __m256i feat = _mm256_loadu_si256((const __m256i *)&features[row * stride + chunk * 32]);
            __m256i gt = _mm256_cmpgt_epi8(target_biased, feat);
            __m256i lt = _mm256_cmpgt_epi8(feat, target_biased);
            gt_this |= (uint64_t)(uint32_t)_mm256_movemask_epi8(gt) << (chunk * 32);
            lt_this |= (uint64_t)(uint32_t)_mm256_movemask_epi8(lt) << (chunk * 32);
        }

        /* Narrow candidate set: eliminate keys where comparison is decided */
        uint64_t undecided = ge_mask & le_mask;
        ge_mask &= ~(lt_this & undecided);
        le_mask &= ~(gt_this & undecided);
    }

    *out_left = le_mask ? __builtin_ctzll(le_mask) : num_keys;
    *out_right = (le_mask & ~ge_mask) ? __builtin_ctzll(le_mask & ~ge_mask) : num_keys;
}

ATTRIBUTE_TARGET_SSE2
FS_INLINE void featureSearchSIMD_sse2(const char *features, int stride,
                                   int num_keys,
                                   const unsigned char target[FEATURE_SIZE],
                                   int *out_left,
                                   int *out_right) {
    uint64_t valid_mask = (num_keys >= 64) ? ~0ULL : (1ULL << num_keys) - 1;
    uint64_t ge_mask = valid_mask;
    uint64_t le_mask = valid_mask;

    for (int row = 0; row < FEATURE_SIZE && (ge_mask || le_mask); row++) {
        /* Bias target to match pre-biased features */
        __m128i target_biased = _mm_set1_epi8((char)(target[row] ^ FEATURE_BIAS));
        uint64_t gt_this = 0, lt_this = 0;

        /* Process one feature row (stride is a multiple of 16) in 16-byte chunks */
        for (int chunk = 0; chunk < stride / 16; chunk++) {
            __m128i feat = _mm_loadu_si128((const __m128i *)&features[row * stride + chunk * 16]);
            __m128i gt = _mm_cmpgt_epi8(target_biased, feat);
            __m128i lt = _mm_cmplt_epi8(target_biased, feat);
            gt_this |= (uint64_t)(uint16_t)_mm_movemask_epi8(gt) << (chunk * 16);
            lt_this |= (uint64_t)(uint16_t)_mm_movemask_epi8(lt) << (chunk * 16);
        }

        uint64_t undecided = ge_mask & le_mask;
        ge_mask &= ~(lt_this & undecided);
        le_mask &= ~(gt_this & undecided);
    }

    *out_left = le_mask ? __builtin_ctzll(le_mask) : num_keys;
    *out_right = (le_mask & ~ge_mask) ? __builtin_ctzll(le_mask & ~ge_mask) : num_keys;
}

ATTRIBUTE_TARGET_AVX2
static void featureSearchSIMD_avx2_s64(FS_ARGS) { featureSearchSIMD_avx2(features, 64, num_keys, target, out_left, out_right); }
ATTRIBUTE_TARGET_AVX2
static void featureSearchSIMD_avx2_s32(FS_ARGS) { featureSearchSIMD_avx2(features, 32, num_keys, target, out_left, out_right); }
ATTRIBUTE_TARGET_SSE2
static void featureSearchSIMD_sse2_s64(FS_ARGS) { featureSearchSIMD_sse2(features, 64, num_keys, target, out_left, out_right); }
ATTRIBUTE_TARGET_SSE2
static void featureSearchSIMD_sse2_s32(FS_ARGS) { featureSearchSIMD_sse2(features, 32, num_keys, target, out_left, out_right); }
ATTRIBUTE_TARGET_SSE2
static void featureSearchSIMD_sse2_s16(FS_ARGS) { featureSearchSIMD_sse2(features, 16, num_keys, target, out_left, out_right); }

/* stride is the feature row size of the node class: 16, 32 or 64. */
static void featureSearchSIMD(const char *features, int stride,
                              int num_keys,
                              const unsigned char target[FEATURE_SIZE],
                              int *out_left,
                              int *out_right) {
    if (stride == 64) {
        if (__builtin_cpu_supports("avx2"))
            featureSearchSIMD_avx2_s64(FS_CALL);
        else
            featureSearchSIMD_sse2_s64(FS_CALL);
    } else if (stride == 32) {
        if (__builtin_cpu_supports("avx2"))
            featureSearchSIMD_avx2_s32(FS_CALL);
        else
            featureSearchSIMD_sse2_s32(FS_CALL);
    } else {
        featureSearchSIMD_sse2_s16(FS_CALL);
    }
}

#elif HAVE_ARM_NEON

/* Pack the 0x00/0xFF lanes of `n` (1, 2 or 4) NEON vectors into one bitmask,
 * one bit per lane (lane i of vector k is bit 16*k+i). Three rounds of
 * pairwise adds sum the per-lane bit values 1,2,4..128 of each 8-lane group
 * into one byte; no horizontal reductions. `n` is a constant after inlining. */
static inline __attribute__((always_inline)) uint64_t neonMask(const uint8x16_t *v, int n) {
    static const uint8x16_t bits = {1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128};
    uint8x16_t s;
    if (n == 4) {
        uint8x16_t s0 = vpaddq_u8(vandq_u8(v[0], bits), vandq_u8(v[1], bits));
        uint8x16_t s1 = vpaddq_u8(vandq_u8(v[2], bits), vandq_u8(v[3], bits));
        s = vpaddq_u8(s0, s1);
    } else if (n == 2) {
        s = vpaddq_u8(vandq_u8(v[0], bits), vandq_u8(v[1], bits));
        s = vpaddq_u8(s, s);
    } else {
        uint8x16_t t = vandq_u8(v[0], bits);
        s = vpaddq_u8(t, t);
        s = vpaddq_u8(s, s);
    }
    s = vpaddq_u8(s, s);
    return vgetq_lane_u64(vreinterpretq_u64_u8(s), 0);
}

static inline __attribute__((always_inline)) void featureSearchNeon(const char *features, const int stride,
                              int num_keys,
                              const unsigned char target[FEATURE_SIZE],
                              int *out_left,
                              int *out_right) {
    /* Index vector for validity mask generation */
    static const uint8x16_t neon_indices = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};

    /* ge[chunk] tracks positions where target >= feature (not yet proven less)
     * le[chunk] tracks positions where target <= feature (not yet proven greater)
     * Initialize both with validity mask (0xFF = valid, 0x00 = invalid) */
    uint8x16_t ge[4], le[4];
    const int nchunks = stride / 16; /* constant after inlining: the loops below unroll and ge/le stay in registers */
    int full_chunks = num_keys / 16;
    for (int chunk = nchunks; chunk < 4; chunk++)
        ge[chunk] = le[chunk] = vdupq_n_u8(0x00);
    for (int chunk = 0; chunk < nchunks && chunk < full_chunks; chunk++)
        ge[chunk] = le[chunk] = vdupq_n_u8(0xFF);
    for (int chunk = full_chunks; chunk < nchunks; chunk++) {
        int remaining = num_keys - chunk * 16;
        if (remaining <= 0)
            ge[chunk] = le[chunk] = vdupq_n_u8(0x00);
        else
            ge[chunk] = le[chunk] = vcltq_u8(neon_indices, vdupq_n_u8((uint8_t)remaining));
    }

    for (int row = 0; row < FEATURE_SIZE; row++) {
        int8x16_t target_biased = vdupq_n_s8((int8_t)(target[row] ^ FEATURE_BIAS));

        for (int chunk = 0; chunk < nchunks; chunk++) {
            int8x16_t feat = vld1q_s8((const int8_t *)&features[row * stride + chunk * 16]);
            uint8x16_t gt = vcgtq_s8(target_biased, feat); /* target > feature */
            uint8x16_t lt = vcltq_s8(target_biased, feat); /* target < feature */

            /* undecided = positions where both ge and le are still set */
            uint8x16_t undecided = vandq_u8(ge[chunk], le[chunk]);

            /* ge &= ~(lt & undecided): if target < feature and was undecided, target is not >= */
            ge[chunk] = vbicq_u8(ge[chunk], vandq_u8(lt, undecided));

            /* le &= ~(gt & undecided): if target > feature and was undecided, target is not <= */
            le[chunk] = vbicq_u8(le[chunk], vandq_u8(gt, undecided));
        }
    }

    /* Extract final bitmasks: le = target <= feature possible, lt_only = le and not ge */
    uint8x16_t lo[4];
    for (int chunk = 0; chunk < nchunks; chunk++)
        lo[chunk] = vbicq_u8(le[chunk], ge[chunk]);
    uint64_t le_mask = neonMask(le, nchunks);
    uint64_t lo_mask = neonMask(lo, nchunks);

    *out_left = le_mask ? __builtin_ctzll(le_mask) : num_keys;
    *out_right = lo_mask ? __builtin_ctzll(lo_mask) : num_keys;
}

static void featureSearchNeon64(FS_ARGS) { featureSearchNeon(features, 64, num_keys, target, out_left, out_right); }
static void featureSearchNeon32(FS_ARGS) { featureSearchNeon(features, 32, num_keys, target, out_left, out_right); }
static void featureSearchNeon16(FS_ARGS) { featureSearchNeon(features, 16, num_keys, target, out_left, out_right); }

/* stride is the feature row size of the node class: 16, 32 or 64. */
static void featureSearchSIMD(const char *features, int stride,
                              int num_keys,
                              const unsigned char target[FEATURE_SIZE],
                              int *out_left,
                              int *out_right) {
    if (stride == 64)
        featureSearchNeon64(FS_CALL);
    else if (stride == 32)
        featureSearchNeon32(FS_CALL);
    else
        featureSearchNeon16(FS_CALL);
}

#else

static void featureSearchSIMD(const char *features, int stride,
                              int num_keys,
                              const unsigned char target[FEATURE_SIZE],
                              int *out_left,
                              int *out_right) {
    featureSearchSIMD_scalar(features, stride, num_keys, target, out_left, out_right);
}
#endif /* HAVE_X86_SIMD */

/* Test wrappers to expose static functions for unit testing */
void featureSearchSIMD_test_wrapper(char features[FEATURE_SIZE][FEATURE_ROW_SIZE],
                                    int num_keys,
                                    const unsigned char target[FEATURE_SIZE],
                                    int *out_left,
                                    int *out_right) {
    featureSearchSIMD(&features[0][0], FEATURE_ROW_SIZE, num_keys, target, out_left, out_right);
}

#if HAVE_X86_SIMD
void featureSearchSIMD_avx2_test_wrapper(char features[FEATURE_SIZE][FEATURE_ROW_SIZE],
                                         int num_keys,
                                         const unsigned char target[FEATURE_SIZE],
                                         int *out_left,
                                         int *out_right) {
    featureSearchSIMD_avx2_s64(&features[0][0], num_keys, target, out_left, out_right);
}

void featureSearchSIMD_sse2_test_wrapper(char features[FEATURE_SIZE][FEATURE_ROW_SIZE],
                                         int num_keys,
                                         const unsigned char target[FEATURE_SIZE],
                                         int *out_left,
                                         int *out_right) {
    featureSearchSIMD_sse2_s64(&features[0][0], num_keys, target, out_left, out_right);
}
#endif

/* Same as the wrappers above but for a node class: rows of `stride` bytes (16, 32 or 64).
 * Runs the dispatching search (use_scalar == 0) or the scalar reference (use_scalar != 0). */
void featureSearchSIMD_stride_test_wrapper(const char *features, int stride, int use_scalar,
                                           int num_keys,
                                           const unsigned char target[FEATURE_SIZE],
                                           int *out_left,
                                           int *out_right) {
    if (use_scalar)
        featureSearchSIMD_scalar(features, stride, num_keys, target, out_left, out_right);
    else
        featureSearchSIMD(features, stride, num_keys, target, out_left, out_right);
}

void featureSearchSIMD_scalar_test_wrapper(char features[FEATURE_SIZE][FEATURE_ROW_SIZE],
                                           int num_keys,
                                           const unsigned char target[FEATURE_SIZE],
                                           int *out_left,
                                           int *out_right) {
    featureSearchSIMD_scalar(&features[0][0], FEATURE_ROW_SIZE, num_keys, target, out_left, out_right);
}

/* Feature search in an inner node. Top class: constant stride and offset. */
static inline void innerFeatureSearch(const innerNode *inner, const unsigned char target[FEATURE_SIZE],
                                      int *out_left, int *out_right) {
    if (INNER_IS_TOP(inner)) {
        featureSearchSIMD(innerBytes(inner, TOP_OFF_FEAT), FEATURE_ROW_SIZE, inner->header.num_items, target, out_left, out_right);
    } else {
        const innerClass *c = innerClassOf(inner);
        featureSearchSIMD(innerBytes(inner, c->off_feat), c->stride, inner->header.num_items, target, out_left, out_right);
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
 * prepend) grows straight to the largest class: more edge inserts follow. */
/* A grow takes exactly the class that fits: any slack shows up 1:1 in the
 * bytes per element after a random load (measured: one extra class cost
 * +2.8 B/elem at 1M x 24 B members). */
static int leafGrowClass(const leafNode *leaf, size_t rec, TraversalHint hint) {
    if (leaf->header.num_items >= LEAF_MAX_ITEMS || leaf->header.cls == LEAF_MAX_CLASS) return -1;
    if (hint != HINT_NONE) return LEAF_MAX_CLASS;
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
            int cls = leafGrowClass(leaf, rec, hint);
            if (cls < 0) return leafNodeSplit(fbt, leaf, nk, hint);
            /* Grow: rebuild into the next fitting class (all handles move). */
            leafNode *nl;
            WITH_REASON(FBTREE_MOVE_GROW, nl = leafRebuild(fbt, leaf, cls));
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
            WITH_REASON(FBTREE_MOVE_SHRINK, nl = leafRebuild(fbt, leaf, c));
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
        notifyMovedBatch(fbt, &tmp[start], news, (int)(ends[j] - start));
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

/* ========== Debug Functions ========== */

typedef struct {
    bool valid;
    size_t size;
    size_t leaves; /* leaf nodes reachable from the root */
    leafNode *leftmost_leaf;
    leafNode *rightmost_leaf;
} validateResult;

static void printBinaryString(rec_t r) {
    fbKey k = recKey(r);
    for (size_t i = 0; i < k.len; i++) {
        char c = k.p[i];
        if (c >= 32 && c < 127) {
            printf("%c", c);
        } else {
            printf("\033[2m%02x\033[0m", (unsigned char)c);
        }
    }
}

static void printIndent(int depth) {
    for (int j = 0; j < depth; j++) printf("│  ");
}

/* First-failure error reporting for validation: validateFail() writes a
 * detailed message into ctx (if provided) for the first failed check only,
 * preserving the deepest/earliest failure as later checks fail in cascade. */
typedef struct {
    char *errmsg;
    size_t errmsg_len;
} validateErrCtx;

static void validateFail(validateErrCtx *err, const char *fmt, ...) {
    if (!err || !err->errmsg || err->errmsg[0] != '\0') return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err->errmsg, err->errmsg_len, fmt, ap);
    va_end(ap);
}

static validateResult validateNode(node *n, int depth, bool verbose, validateErrCtx *err);

static validateResult validateLeaf(leafNode *leaf, int depth, bool verbose, validateErrCtx *err) {
    size_t count = leaf->header.num_items;
    bool valid = (count <= LEAF_MAX_ITEMS);
    if (!valid) validateFail(err, "leaf at depth %d: num_items %zu exceeds LEAF_MAX_ITEMS %d", depth, count, LEAF_MAX_ITEMS);
    if (leaf->header.cls >= LEAF_NUM_CLASSES) {
        valid = false;
        validateFail(err, "leaf at depth %d: class %u out of range", depth, (unsigned)leaf->header.cls);
    }
#if defined(USE_JEMALLOC)
    if (valid && zmalloc_usable_size(leaf) != leafCap(leaf)) {
        valid = false;
        validateFail(err, "leaf at depth %d: block %zu B is not its class %zu B", depth, (size_t)zmalloc_usable_size(leaf), leafCap(leaf));
    }
#endif
    /* Records: every handle decodes inside this leaf's heap, maps back to this
     * leaf by alignment, records do not overlap, the live byte count matches,
     * keys are in order. */
    if (valid) {
        size_t live = 0;
        uint8_t seen[LEAF_MAX_BYTES / 8];
        size_t cap = valid ? leafCap(leaf) : LEAF_MAX_BYTES;
        memset(seen, 0, sizeof(seen));
        if (leaf->top < LEAF_HDR + 2 * count || leaf->top > cap) {
            valid = false;
            validateFail(err, "leaf at depth %d: heap top %u overlaps the offset array (%zu items)", depth, (unsigned)leaf->top, count);
        }
        for (size_t i = 0; valid && i < count; i++) {
            uint16_t off = leaf->offs[i];
            if (off < (size_t)leaf->top + 1 || off >= cap) {
                valid = false;
                validateFail(err, "leaf at depth %d item %zu: offset %u outside heap [%u, %zu)", depth, i, (unsigned)off, (unsigned)leaf->top, cap);
                break;
            }
            rec_t h = leafItemAt(leaf, (int)i);
            size_t hdr = fbtreeItemHdr(h);
            size_t sz = fbtreeItemRecordSize(h);
            size_t start = off - hdr;
            if (start < leaf->top || start + sz > cap) {
                valid = false;
                validateFail(err, "leaf at depth %d item %zu: record [%zu, %zu) outside heap", depth, i, start, start + sz);
                break;
            }
            if (!leafHoldsItem(leaf, h)) {
                valid = false;
                validateFail(err, "leaf at depth %d item %zu: handle is outside its leaf block", depth, i);
                break;
            }
            if (fbtreeItemIsEscape(h)) {
                size_t kl;
                fbtreeItemKey(h, &kl);
                if (kl <= FBTREE_EMBED_MAX_KEY) {
                    valid = false;
                    validateFail(err, "leaf at depth %d item %zu: escaped key of %zu bytes fits inline", depth, i, kl);
                    break;
                }
            }
            for (size_t b = start; b < start + sz; b++) {
                if (seen[b / 8] & (1u << (b % 8))) {
                    valid = false;
                    validateFail(err, "leaf at depth %d item %zu: record overlaps another record", depth, i);
                    break;
                }
                seen[b / 8] |= (uint8_t)(1u << (b % 8));
            }
            live += sz;
            if (valid && i > 0 && recCmpRec(leafItemAt(leaf, (int)i - 1), h) > 0) {
                valid = false;
                validateFail(err, "leaf at depth %d item %zu: keys out of order", depth, i);
            }
        }
        if (valid && live != leaf->live) {
            valid = false;
            validateFail(err, "leaf at depth %d: live bytes %u != sum of records %zu", depth, (unsigned)leaf->live, live);
        }
        /* Holes: inside the heap, not overlapping records or each other, and
         * live + holes <= cap - top (equal unless records under 4 B were freed). */
        size_t hole_bytes = 0;
        int guard = 0;
        for (uint16_t cur = leaf->holes; valid && cur; guard++) {
            if (guard > LEAF_MAX_BYTES / 4 || cur < leaf->top || (size_t)cur + 4 > cap) {
                valid = false;
                validateFail(err, "leaf at depth %d: bad hole list entry %u", depth, (unsigned)cur);
                break;
            }
            uint16_t hs = get16((const char *)leaf + cur), hn = get16((const char *)leaf + cur + 2);
            if (hs < 4 || (size_t)cur + hs > cap) {
                valid = false;
                validateFail(err, "leaf at depth %d: hole at %u has bad size %u", depth, (unsigned)cur, (unsigned)hs);
                break;
            }
            for (size_t b = cur; b < (size_t)cur + hs; b++) {
                if (seen[b / 8] & (1u << (b % 8))) {
                    valid = false;
                    validateFail(err, "leaf at depth %d: hole at %u overlaps a record or a hole", depth, (unsigned)cur);
                    break;
                }
                seen[b / 8] |= (uint8_t)(1u << (b % 8));
            }
            hole_bytes += hs;
            cur = hn;
        }
        if (valid && leaf->live + hole_bytes > cap - leaf->top) {
            valid = false;
            validateFail(err, "leaf at depth %d: live %u + holes %zu != heap %zu", depth, (unsigned)leaf->live, hole_bytes, cap - leaf->top);
        }
    }

    if (verbose) {
        printf(" Leaf (%zu items, %u live bytes)\n", count, (unsigned)leaf->live);
        if (!valid) printf(" \033[31m[invalid leaf]\033[0m");
        printf("\n");

        for (uint32_t i = 0; valid && i < count; i++) {
            if (i % 8 == 0) {
                printIndent(depth);
                printf("├─");
            }
            printBinaryString(leafItemAt(leaf, (int)i));
            printf(" ");
            if (i % 8 == 7) printf("\n");
        }
        if (count > 0 && count % 8 != 0) printf("\n");
    }
    return (validateResult){.valid = valid, .size = count, .leaves = 1, .leftmost_leaf = leaf, .rightmost_leaf = leaf};
}

static validateResult validateInner(innerNode *inner, int depth, bool verbose, validateErrCtx *err) {
    bool valid = true;
    size_t total_size = 0;
    size_t total_leaves = 0;
    leafNode *leftmost = NULL;
    leafNode *rightmost = NULL;

    if (inner->header.cls >= INNER_NUM_CLASSES || inner->header.num_items > innerCap(inner)) {
        validateFail(err, "inner at depth %d: capacity class %u cannot hold %u children", depth,
                     (unsigned)inner->header.cls, (unsigned)inner->header.num_items);
        return (validateResult){.valid = false};
    }

    if (verbose) {
        printf(" Inner (prefix=%zu, keys=%d, class=%u cap=%d)\n", inner->prefix_len, inner->header.num_items,
               (unsigned)inner->header.cls, innerCap(inner));
    }

    for (int i = 0; i < inner->header.num_items; i++) {
        rec_t anchor = innerAnchors(inner)[i];
        node *child = innerChildren(inner)[i];

        /* Validate anchor matches child's high key BY HANDLE: an anchor that
         * still names a record's old address after a move fails here. */
        rec_t expected = nodeHighKey(child);
        bool anchor_ok = (expected == anchor);
        if (!anchor_ok) anchor = expected; /* do not decode a stale handle below */

        /* Validate anchor starts with prefix */
        const char *prefix = innerNodeGetPrefix(inner);
        fbKey ak = anchor ? recKey(anchor) : (fbKey){"", 0};
        bool prefix_ok = ak.len >= inner->prefix_len &&
                         memcmp(ak.p, prefix, inner->prefix_len) == 0;

        /* Validate feature matches anchor */
        bool feature_ok = true;
        for (int j = 0; j < FEATURE_SIZE && feature_ok; j++)
            feature_ok = (innerFeatRow(inner, j)[i] == getFeatureByte(ak, inner->prefix_len, j));

        /* Recursively validate child and get its size */
        if (verbose) {
            printIndent(depth);
            printf("\u251c\u2500[%02d] size=%zu anchor=", i, innerSizes(inner)[i]);
            if (anchor) printBinaryString(anchor);
        }

        validateResult child_result = validateNode(child, depth + 1, verbose, err);

        /* Validate the leaf chain link that crosses from the previous child's
         * subtree into this one: the two boundary leaves must be each other's
         * next/prev. Every pair of in-order adjacent leaves meets at exactly
         * one inner node (their lowest common ancestor), so checking the link
         * here pins the whole chain to the structural leaf order by identity.
         * Key comparisons alone cannot: leaves holding equal keys may be
         * permuted in the chain without any key going backwards. */
        bool link_ok = true;
        if (i > 0 && rightmost && child_result.leftmost_leaf) {
            link_ok = (rightmost->next == child_result.leftmost_leaf &&
                       child_result.leftmost_leaf->prev == rightmost);
        }

        /* Track leftmost/rightmost leaves and the structural leaf count */
        if (i == 0) leftmost = child_result.leftmost_leaf;
        rightmost = child_result.rightmost_leaf;
        total_leaves += child_result.leaves;

        /* Validate stored size matches actual size */
        bool size_ok = (innerSizes(inner)[i] == child_result.size);

        /* Validate child_num_items matches child's actual num_items */
        bool num_items_ok = (innerCni(inner)[i] == innerChildren(inner)[i]->num_items);

        if (!prefix_ok) validateFail(err, "inner at depth %d child %d: anchor missing node prefix (prefix_len %zu)", depth, i, inner->prefix_len);
        if (!anchor_ok) validateFail(err, "inner at depth %d child %d: anchor does not match child high key", depth, i);
        if (!feature_ok) validateFail(err, "inner at depth %d child %d: feature bytes do not match anchor", depth, i);
        if (!size_ok) validateFail(err, "inner at depth %d child %d: stored subtree size %zu != actual %zu", depth, i, innerSizes(inner)[i], child_result.size);
        if (!num_items_ok) validateFail(err, "inner at depth %d child %d: stored child num_items %u != actual %u", depth, i, (unsigned)innerCni(inner)[i], (unsigned)innerChildren(inner)[i]->num_items);
        if (!link_ok) validateFail(err, "inner at depth %d child %d: leaf chain does not link the previous child's rightmost leaf to this child's leftmost leaf", depth, i);

        valid = valid && prefix_ok && anchor_ok && feature_ok && size_ok && num_items_ok && link_ok && child_result.valid;
        total_size += child_result.size;

        if (verbose && (!prefix_ok || !anchor_ok || !feature_ok || !size_ok || !num_items_ok || !link_ok)) {
            printIndent(depth);
            printf("   \033[31m");
            if (!prefix_ok) printf("prefix ");
            if (!anchor_ok) printf("anchor ");
            if (!feature_ok) printf("feature ");
            if (!size_ok) printf("size(%zu!=%zu) ", innerSizes(inner)[i], child_result.size);
            if (!num_items_ok) printf("num_items(%u!=%u) ", innerCni(inner)[i], innerChildren(inner)[i]->num_items);
            if (!link_ok) printf("leaf-link ");
            printf("FAIL\033[0m\n");
        }
    }
    return (validateResult){.valid = valid, .size = total_size, .leaves = total_leaves, .leftmost_leaf = leftmost, .rightmost_leaf = rightmost};
}

static validateResult validateNode(node *n, int depth, bool verbose, validateErrCtx *err) {
    if (!n) return (validateResult){.valid = true, .size = 0};

    if (n->is_leaf) {
        return validateLeaf((leafNode *)n, depth, verbose, err);
    } else {
        return validateInner((innerNode *)n, depth, verbose, err);
    }
}

bool fbtreeDebugValidate(fbtreeIndex *fbt, bool verbose, char *errmsg, size_t errmsg_len) {
    if (errmsg && errmsg_len > 0) errmsg[0] = '\0';
    validateErrCtx err_ctx = {errmsg, errmsg_len};
    validateErrCtx *err = (errmsg && errmsg_len > 0) ? &err_ctx : NULL;

    unsigned long length = fbt->root ? getSubtreeSize(fbt->root) : 0;
    if (verbose) printf("FBTree (length=%lu)\n", length);
    if (!fbt->root) {
        /* Empty tree: caches must be NULL and the leaf counter zero */
        if (fbt->leftmost_leaf || fbt->rightmost_leaf) {
            if (verbose) printf("\033[31mERROR: empty tree has non-NULL leaf cache\033[0m\n");
            validateFail(err, "empty tree has non-NULL leaf cache");
            return false;
        }
        if (fbt->num_leaves != 0) {
            if (verbose) printf("\033[31mERROR: empty tree has num_leaves %zu\033[0m\n", fbt->num_leaves);
            validateFail(err, "empty tree has num_leaves %zu", fbt->num_leaves);
            return false;
        }
        return true;
    }

    validateResult result = validateNode(fbt->root, 0, verbose, err);

    /* Also verify total size matches computed length */
    bool length_ok = (result.size == length);
    if (!length_ok) {
        if (verbose) printf("\033[31mERROR: tree size %zu != computed length %lu\033[0m\n", result.size, length);
        validateFail(err, "recounted tree size %zu != root subtree size %lu", result.size, length);
    }

    /* Verify leaf caches point to actual leftmost/rightmost leaves */
    leafNode *actual_leftmost = result.leftmost_leaf;
    leafNode *actual_rightmost = result.rightmost_leaf;
    bool caches_ok = (fbt->leftmost_leaf == actual_leftmost && fbt->rightmost_leaf == actual_rightmost);
    if (!caches_ok) {
        if (verbose) printf("\033[31mERROR: leaf cache mismatch (leftmost: %p vs %p, rightmost: %p vs %p)\033[0m\n",
                            (void *)fbt->leftmost_leaf, (void *)actual_leftmost,
                            (void *)fbt->rightmost_leaf, (void *)actual_rightmost);
        validateFail(err, "leaf cache mismatch (leftmost %p vs actual %p, rightmost %p vs actual %p)",
                     (void *)fbt->leftmost_leaf, (void *)actual_leftmost,
                     (void *)fbt->rightmost_leaf, (void *)actual_rightmost);
    }

    /* Verify the cached leaf counter against the leaves reachable from the root. */
    bool leaves_ok = (fbt->num_leaves == result.leaves);
    {
        size_t lb = 0;
        for (leafNode *l = actual_leftmost; l; l = l->next) lb += leafCap(l);
        if (lb != fbt->leaf_bytes) {
            leaves_ok = false;
            validateFail(err, "leaf_bytes %zu != %zu summed over the leaf chain", fbt->leaf_bytes, lb);
        }
    }
    if (!leaves_ok) {
        if (verbose) printf("\033[31mERROR: num_leaves %zu != %zu leaves reachable from root\033[0m\n", fbt->num_leaves, result.leaves);
        validateFail(err, "num_leaves %zu != %zu leaves reachable from root", fbt->num_leaves, result.leaves);
    }

    /* Verify the doubly-linked leaf chain: starts at the leftmost leaf with no
     * predecessor, every next/prev pair is mutually consistent, keys never go
     * backwards across a link, and it ends at the rightmost leaf after visiting
     * exactly the leaves the tree owns. Any leaf reachable from the root but
     * absent from the chain (or vice versa) shows up as a count mismatch. The
     * chain's order is pinned to the structural leaf order by identity in
     * validateInner, at the inner node where each adjacent leaf pair meets. */
    bool chain_ok = true;
    if (actual_leftmost && actual_leftmost->prev != NULL) {
        chain_ok = false;
        validateFail(err, "leaf chain: leftmost leaf has non-NULL prev");
    }
    size_t chain_leaves = 0;
    leafNode *leaf = actual_leftmost;
    while (leaf && chain_ok) {
        chain_leaves++;
        if (chain_leaves > result.leaves) {
            chain_ok = false;
            validateFail(err, "leaf chain: more than %zu leaves reachable via next (cycle or stray leaf)", result.leaves);
            break;
        }
        leafNode *next = leaf->next;
        if (next) {
            if (next->prev != leaf) {
                chain_ok = false;
                validateFail(err, "leaf chain: leaf %zu next->prev does not point back", chain_leaves - 1);
            } else if (leaf->header.num_items > 0 && next->header.num_items > 0 &&
                       recCmpRec(leafNodeHighKey(leaf), leafNodeLowKey(next)) > 0) {
                /* Equal keys across a link are legal: duplicates may span leaves. */
                chain_ok = false;
                validateFail(err, "leaf chain: keys decrease across link after leaf %zu", chain_leaves - 1);
            }
        } else if (leaf != actual_rightmost) {
            chain_ok = false;
            validateFail(err, "leaf chain: ends at leaf %zu, which is not the rightmost leaf", chain_leaves - 1);
        }
        leaf = next;
    }
    if (chain_ok && chain_leaves != result.leaves) {
        chain_ok = false;
        validateFail(err, "leaf chain: visits %zu leaves, tree has %zu", chain_leaves, result.leaves);
    }
    if (!chain_ok && verbose) printf("\033[31mERROR: leaf chain inconsistent\033[0m\n");

    return result.valid && length_ok && caches_ok && leaves_ok && chain_ok;
}

/* ========== Defrag / Dismiss ========== */

unsigned long fbtreeDefragScan(fbtreeIndex *fbt, unsigned long cursor, void (*item_callback)(const char *old_item, const char *new_item, void *ctx), void *ctx, void *(*defragfn)(void *)) {
    if (!fbt || !fbt->root || fbtreeLength(fbt) == 0) return 0;
    if (cursor >= fbtreeLength(fbt)) return 0;

    /* Descend to the leaf holding rank 'cursor', recording the path so a
     * relocated leaf can be repointed from its parent and its relocated high
     * key re-published to the ancestor anchors that alias it. */
    node *current = fbt->root;
    unsigned long remaining = cursor;
    innerNode *path[MAX_TREE_DEPTH];
    int path_idx[MAX_TREE_DEPTH];
    int depth = 0;

    while (!current->is_leaf) {
        innerNode *inner = (innerNode *)current;
        int i = 0;
        while (i < inner->header.num_items && remaining >= innerSizes(inner)[i]) {
            remaining -= innerSizes(inner)[i];
            i++;
        }
        if (i >= inner->header.num_items) return 0;
        path[depth] = inner;
        path_idx[depth] = i;
        depth++;
        current = innerChildren(inner)[i];
    }

    leafNode *leaf = (leafNode *)current;

    /* Relocate the inner nodes whose leftmost descendant leaf is this one
     * (bottom-up), as in the base design. */
    for (int d = depth - 1; d >= 0 && path_idx[d] == 0; d--) {
        innerNode *inner = path[d];
        if (innerNodeHasLongPrefix(inner)) {
            char **pptr = (char **)&innerPrefixBuf(inner)[LONG_PREFIX_PTR_OFFSET];
            void *newprefix = defragfn(*pptr);
            if (newprefix) *pptr = (char *)newprefix;
        }
        void *newnode = defragfn(inner);
        if (!newnode) continue;
        path[d] = (innerNode *)newnode;
        if (d > 0)
            innerChildren(path[d - 1])[path_idx[d - 1]] = (node *)newnode;
        else
            fbt->root = (node *)newnode;
    }

    /* Escaped long keys live in their own allocations: relocate them first;
     * the handle (inside the leaf) does not change. */
    for (int i = 0; i < leaf->header.num_items; i++) {
        rec_t h = leafItemAt(leaf, i);
        if (!fbtreeItemIsEscape(h)) continue;
        sds s = fbtreeItemEscapeSds(h);
        void *ptr = sdsAllocPtr(s);
        void *newptr = defragfn(ptr);
        if (newptr) {
            sds ns = (char *)newptr + (s - (char *)ptr);
            fbtreeItemSetEscapeSds((char *)h, ns);
        }
    }

    /* Relocate the leaf block. Every record moves with it, at the same
     * offset; the old block is already freed, so the callback only gets the
     * old address as a value. The parent link, the chain neighbors, the
     * caches and the anchors along the path are patched. The new block has
     * the same size class. */
    void *old_leaf = leaf;
    void *new_leaf = defragfn(old_leaf);
    if (new_leaf) {
        leaf = (leafNode *)new_leaf;
        if (leaf->prev) leaf->prev->next = leaf;
        if (leaf->next) leaf->next->prev = leaf;
        if (depth > 0)
            innerChildren(path[depth - 1])[path_idx[depth - 1]] = (node *)leaf;
        else
            fbt->root = (node *)leaf;
        if (fbt->leftmost_leaf == (leafNode *)old_leaf) fbt->leftmost_leaf = leaf;
        if (fbt->rightmost_leaf == (leafNode *)old_leaf) fbt->rightmost_leaf = leaf;
        int n = leaf->header.num_items;
        if (n > 0 && depth > 0) {
            rec_t new_high = leafItemAt(leaf, n - 1);
            innerAnchors(path[depth - 1])[path_idx[depth - 1]] = new_high;
            for (int d = depth - 2; d >= 0; d--) {
                if (path_idx[d + 1] != path[d + 1]->header.num_items - 1) break;
                innerAnchors(path[d])[path_idx[d]] = new_high;
            }
        }
        if (item_callback) {
            for (int i = 0; i < n; i++) {
                uint16_t off = leaf->offs[i];
                item_callback((const char *)old_leaf + off, (const char *)leaf + off, ctx);
            }
        } else if (n > 0) {
            /* No item callback: report through the tree's moved hooks, the whole
             * leaf in one batch (the old block is already freed). */
            rec_t olds[LEAF_MAX_ITEMS], news[LEAF_MAX_ITEMS];
            for (int i = 0; i < n; i++) {
                uint16_t off = leaf->offs[i];
                olds[i] = (const char *)old_leaf + off;
                news[i] = (const char *)leaf + off;
            }
            WITH_REASON(FBTREE_MOVE_DEFRAG, notifyMovedBatch(fbt, olds, news, n));
        }
    }

    unsigned long processed = (unsigned long)(leaf->header.num_items - (int)remaining);
    unsigned long next_rank = cursor + processed;
    return (next_rank >= fbtreeLength(fbt)) ? 0 : next_rank;
}

/* Rebuild every leaf whose content fits a smaller class. Returns the new high
 * key handle of the node in *slot if it changed. */
static rec_t shrinkToFitNode(fbtreeIndex *fbt, node **slot) {
    node *n = *slot;
    if (n->is_leaf) {
        leafNode *leaf = (leafNode *)n;
        if (leaf->header.num_items == 0) return NULL;
        int c = leafClassFor(LEAF_HDR + leafUsed(leaf));
        if (c < 0 || c >= leaf->header.cls) return NULL;
        leafNode *nl;
        WITH_REASON(FBTREE_MOVE_FIT, nl = leafRebuild(fbt, leaf, c));
        *slot = (node *)nl;
        return leafNodeHighKey(nl);
    }
    innerNode *inner = (innerNode *)n;
    int k = inner->header.num_items;
    bool last_changed = false;
    for (int i = 0; i < k; i++) {
        rec_t h = shrinkToFitNode(fbt, &innerChildren(inner)[i]);
        if (!h) continue;
        /* Same key bytes, new handle: prefix and features stay. */
        innerAnchors(inner)[i] = h;
        if (i == k - 1) last_changed = true;
    }
    return last_changed ? innerAnchors(inner)[k - 1] : NULL;
}

void fbtreeShrinkToFit(fbtreeIndex *fbt) {
    if (!fbt->root) return;
    shrinkToFitNode(fbt, &fbt->root);
}

/* Walk the inner nodes above the leaf level, dismissing each node struct and
 * any spilled long-prefix block. */
static void dismissInnerNodes(node *n) {
    if (n->is_leaf) return;
    innerNode *inner = (innerNode *)n;
    if (innerNodeHasLongPrefix(inner)) {
        char **pptr = (char **)&innerPrefixBuf(inner)[LONG_PREFIX_PTR_OFFSET];
        zmadvise_dontneed(*pptr, inner->prefix_len);
    }
    for (int i = 0; i < inner->header.num_items; i++) {
        dismissInnerNodes(innerChildren(inner)[i]);
    }
    zmadvise_dontneed(inner, 0);
}

void fbtreeDismissMemory(fbtreeIndex *fbt) {
    if (!fbt) return;
    if (fbt->root) dismissInnerNodes(fbt->root);
    leafNode *leaf = fbt->leftmost_leaf;
    while (leaf) {
        leafNode *next = leaf->next;
        for (int i = 0; i < leaf->header.num_items; i++) {
            rec_t h = leafItemAt(leaf, i);
            if (fbtreeItemIsEscape(h)) {
                sds v = fbtreeItemEscapeSds(h);
                zmadvise_dontneed(sdsAllocPtr(v), sdsAllocSize(v));
            }
        }
        zmadvise_dontneed(leaf, leafCap(leaf));
        leaf = next;
    }
}

size_t fbtreeEstimateStructureMemory(fbtreeIndex *fbt) {
    size_t size = sizeof(fbtreeIndex);
    if (fbt->num_leaves == 0) return size;

    /* Leaves hold the records: num_leaves is exact. Escaped long keys are not
     * included (callers sample them, see fbtreeItemExtraAllocSize). */
    size += fbt->leaf_bytes;
    if (fbt->num_leaves == 1) return size;
    if (fbt->num_leaves <= NODE_SIZE) {
        int cls = 0;
        while (inner_classes[cls].cap < fbt->num_leaves) cls++;
        return size + inner_classes[cls].bytes;
    }
    size += (fbt->num_leaves / (NODE_SIZE - 1) + 1) * INNER_CLASS_3_BYTES;
    return size;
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
