/* Internal header for fbtree - struct layouts and constants.
 * Include this ONLY in fbtree.c and its unit tests.
 * Production code outside the fbtree module should use the opaque public
 * API in fbtree.h. */

#ifndef FBTREE_INTERNAL_H
#define FBTREE_INTERNAL_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "fbtree.h"
#include "fbtree_item.h"
#include "sds.h"

/* Fanout of a full node (leaf capacity and maximum inner fanout). */
#define NODE_SIZE 61

/* Inner nodes come in capacity classes so that a small tree does not pay for
 * 61 child slots. A node starts in the smallest class and moves to the next
 * one (alloc + copy, see innerNodeResize) when it is full. Only a node with
 * NODE_SIZE slots can split. Each class is one allocation of INNER_CLASS_n_BYTES
 * (a jemalloc size class on 64-bit); the inline prefix buffer takes whatever
 * the arrays leave over (see inner_classes[] in fbtree.c). */
#define INNER_NUM_CLASSES 4
#define INNER_CLASS_0_BYTES 384
#define INNER_CLASS_1_BYTES 640
#define INNER_CLASS_2_BYTES 1280
#define INNER_CLASS_3_BYTES 2048

#define FEATURE_SIZE 4
#define FEATURE_ROW_SIZE 64 /* size of cache line: feature row stride of the largest class */
/* SIMD comparison instructions (e.g., _mm256_cmpgt_epi8) operate on signed
 * bytes, but our feature bytes are unsigned [0,255]. XOR with 0x80 maps
 * unsigned order to signed order: 0->-128, 127->-1, 128->0, 255->127.
 * Features are stored pre-biased; search targets are biased at lookup time. */
#define FEATURE_BIAS 0x80
#define MAX_TREE_DEPTH 16 /* NODE_SIZE=61, so depth 6 handles >61^6 = ~51 billion elements */

/* Common header for all node types */
typedef struct {
    bool is_leaf;
    uint8_t num_items;
    uint8_t cls; /* inner nodes only: capacity class, index into inner_classes[] */
} node;

/* Variable-size inner node: a 16 byte header followed by one block laid out as
 * (offsets in inner_classes[header.cls], measured from the node start):
 *   prefix buffer (embed bytes)   short prefix inline; a long prefix stores char* at its start
 *   features[4][stride]           4 feature bytes per child for SIMD search
 *   sds anchors[cap]              high keys of children (rightmost value in each child's subtree)
 *   node *children[cap]
 *   size_t child_sizes[cap]       subtree element counts for rank queries
 *   uint8_t child_num_items[cap]  direct item count of each child
 * Always use the innerXxx() accessors in fbtree.c, never fixed offsets. */
typedef struct {
    node header;
    uint32_t compact_recheck_at; /* skip the exact compaction check while the subtree holds more items
                                  * than this (0 = check; see maybeCompactLeaves) */
    size_t prefix_len; /* Common prefix length of this node's anchor values (NOT all subtree keys).
                        * Features are the 4 bytes at offset prefix_len in each anchor, so the
                        * prefix skips identical leading bytes to keep features discriminating.
                        * Note: this can exceed a child's prefix_len - see updateCommonPrefix. */
    char data[];
} innerNode;

#define INNER_HDR 16
static_assert(offsetof(innerNode, data) <= INNER_HDR, "innerNode header must fit INNER_HDR");

typedef struct {
    uint16_t cap;      /* child slots */
    uint16_t stride;   /* bytes per feature row: a multiple of 16, >= cap */
    uint16_t embed;    /* bytes of inline prefix buffer */
    uint16_t off_feat; /* offsets from the node start */
    uint16_t off_anch;
    uint16_t off_child;
    uint16_t off_sizes;
    uint16_t off_cni;
    uint16_t bytes; /* allocation size */
} innerClass;

/* Largest inline prefix any class holds (the full-size class). */
#define EMBED_PREFIX_LEN 240

/* Leaf node: one block sized to a natural allocator size class, at most
 * LEAF_MAX_BYTES (variable, class-fitted leaves).
 *   header (LEAF_HDR bytes)
 *   uint16_t offs[num_items]   offset of each item handle from the leaf start, in key order
 *   free space
 *   record heap [top, cap)     records (see fbtree_item.h), any order, may have holes
 * Holes (freed records below the top) form a list inside the heap: each hole
 * starts with [2 B size][2 B offset of the next hole], the head is `holes`
 * (0 = none). An insert takes a hole of the exact size or one at least 4 B
 * larger (the rest stays a hole) before it compacts the heap, so records
 * move less. Invariant: live + sum of hole sizes == cap - top (records under
 * 4 B, possible only for non-zset test keys, are not listed: then <=).
 * cap = leaf_class_bytes[header.cls]. An item handle is (char *)leaf + offs[i]:
 * an interior pointer. Blocks have no special alignment, so a handle does not
 * name its leaf; the tree finds the leaf by key. Records move on heap
 * compaction, split, leaf rebuild (grow, shrink), leaf compaction and defrag;
 * every move is reported through the tree's moved hook (fbtreeSetMovedCallback).
 * A rebuild copies the records into a NEW block and reports all of them before
 * the old block is freed. */
#define LEAF_MAX_BYTES 2048
#define LEAF_HDR 26
#define LEAF_MAX_ITEMS 128
#define LEAF_MAX_PAYLOAD (LEAF_MAX_BYTES - LEAF_HDR)
#define LEAF_NUM_CLASSES 22
/* Natural jemalloc size classes from 48 B (a header, one slot and the
 * smallest record) to 2048 B. */
static const uint16_t leaf_class_bytes[LEAF_NUM_CLASSES] = {48, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384,
                                                            448, 512, 640, 768, 896, 1024, 1280, 1536, 1792, 2048};

typedef struct leafNode {
    node header; /* header.cls: index into leaf_class_bytes[] */
    uint8_t pad;
    uint16_t live; /* bytes of live records in the heap */
    uint16_t top;  /* lowest heap byte in use; records live in [top, cap) */
    struct leafNode *prev;
    struct leafNode *next;
    uint16_t holes; /* offset of the first hole in the heap, 0 = none */
    uint16_t offs[];
} leafNode;

typedef void (*fbtreeMovedFn)(const char *old_item, const char *new_item, void *ctx);

struct fbtreeIndex {
    node *root;
    leafNode *leftmost_leaf;        /* Cache for fast-path prepend */
    leafNode *rightmost_leaf;       /* Cache for fast-path append */
    size_t num_leaves;              /* Leaf nodes currently allocated, maintained at every leaf birth and death */
    size_t leaf_bytes;              /* Sum of the class sizes of all leaves */
    fbtreeMovedFn moved;            /* Called after a record moved (old handle, new handle); may be NULL */
    void *moved_ctx;
    const char *tracked; /* Handle kept current across moves (see fbtreeTrack) */
};

static_assert(offsetof(leafNode, offs) == LEAF_HDR, "leaf header size");
static_assert(LEAF_HDR + LEAF_MAX_ITEMS * 2 < LEAF_MAX_BYTES, "offset array must fit");
static_assert(LEAF_MAX_BYTES <= 65535, "offsets are 16 bit");
static_assert(NODE_SIZE <= FEATURE_ROW_SIZE, "NODE_SIZE must fit in feature row");

static inline const char *leafItemAt(const leafNode *leaf, int i) {
    return (const char *)leaf + leaf->offs[i];
}
static inline size_t leafCap(const leafNode *leaf) {
    return leaf_class_bytes[leaf->header.cls];
}
/* True if the handle points into this leaf's block. */
static inline bool leafHoldsItem(const leafNode *leaf, const char *item) {
    return item > (const char *)leaf + LEAF_HDR && item < (const char *)leaf + leafCap(leaf);
}

/* Long prefix: when prefix_len > the class's embed size, a char* to a heap
 * block is stored at the start of the (8-byte aligned) prefix buffer. */
#define LONG_PREFIX_PTR_OFFSET 0

/* fbtree_search.c: the range [out_left, out_right) of the num_keys children
 * whose 4 feature bytes (rows of `stride` bytes at `features`) equal target,
 * the children before it being smaller and the ones after it larger. */
void fbtFeatureSearch(const char *features, int stride, int num_keys, const unsigned char target[FEATURE_SIZE], int *out_left, int *out_right);

/* ---- Helpers shared by fbtree.c, fbtree_search.c and fbtree_debug.c ---- */

/* Item handle inside the fbtree files. */
typedef const char *rec_t;
/* A key to compare against: bytes and length. */
typedef struct {
    const char *p;
    size_t len;
} fbKey;

#define ITEM(r) ((fbtreeItem)(const void *)(r))
#define REC(i) ((rec_t)(const void *)(i))

/* Key of a record. */
static inline fbKey recKey(rec_t r) {
    fbKey k;
    k.p = fbtreeItemKey(r, &k.len);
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
static inline rec_t leafNodeLowKey(leafNode *leaf) {
    return (leaf->header.num_items == 0) ? NULL : leafItemAt(leaf, 0);
}

/* Get high_key pointer from leaf node */
static inline rec_t leafNodeHighKey(leafNode *leaf) {
    return (leaf->header.num_items == 0) ? NULL : leafItemAt(leaf, leaf->header.num_items - 1);
}

/* Get high_key (maximum anchor) from any node type */
static inline rec_t nodeHighKey(node *n) {
    if (n->is_leaf) {
        return leafNodeHighKey((leafNode *)n);
    }
    innerNode *inner = (innerNode *)n;
    return (inner->header.num_items == 0) ? NULL : innerAnchors(inner)[inner->header.num_items - 1];
}

/* Get feature byte j from key k, biased for SIMD signed comparison.
 * Returns 0 ^ FEATURE_BIAS if the key is shorter than prefix_len + j. */
static inline char getFeatureByte(fbKey k, size_t prefix_len, int j) {
    size_t idx = prefix_len + j;
    unsigned char raw = (idx < k.len) ? (unsigned char)k.p[idx] : 0;
    return (char)(raw ^ FEATURE_BIAS);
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


/* Record moves by reason (INFO stats fbtree_moves_*), process wide. */
extern int fbtree_move_reason; /* reason of the moves reported right now (WITH_REASON) */
#define WITH_REASON(r, ...)           \
    do {                              \
        int saved_reason_ = fbtree_move_reason; \
        fbtree_move_reason = (r);            \
        __VA_ARGS__;                  \
        fbtree_move_reason = saved_reason_;  \
    } while (0)


#define LEAF_MAX_CLASS (LEAF_NUM_CLASSES - 1)

/* Smallest leaf class of at least `bytes`, or -1 if none. */
static inline int leafClassFor(size_t bytes) {
    for (int c = 0; c < LEAF_NUM_CLASSES; c++) {
        if (leaf_class_bytes[c] >= bytes) return c;
    }
    return -1;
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

static inline uint16_t get16(const char *p) {
    uint16_t v;
    memcpy(&v, p, 2);
    return v;
}
static inline void put16(char *p, uint16_t v) {
    memcpy(p, &v, 2);
}


static inline size_t getSubtreeSize(node *n) {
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

/* fbtree.c functions the other fbtree files call. */
leafNode *fbtLeafRebuild(fbtreeIndex *fbt, leafNode *leaf, int cls);
void fbtNotifyMovedBatch(fbtreeIndex *fbt, rec_t *olds, rec_t *news, int n);

/* Array accessors for tests (inner nodes have class-dependent layouts). */
node **fbtreeInnerChildren(innerNode *inner);
size_t *fbtreeInnerSizes(innerNode *inner);

/* Debug functions - test-only, not part of the public API. */
/* Validate tree invariants. Returns true when consistent. On failure, when
 * errmsg is non-NULL, a message describing the first failed check is
 * written into it (truncated to errmsg_len). */
bool fbtreeDebugValidate(fbtreeIndex *fbt, bool verbose, char *errmsg, size_t errmsg_len);

#endif /* FBTREE_INTERNAL_H */
