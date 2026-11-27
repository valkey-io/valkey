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

typedef struct leafNode {
    node header;
    struct leafNode *prev;
    struct leafNode *next;
    sds values[NODE_SIZE];
} leafNode;

struct fbtreeIndex {
    node *root;
    leafNode *leftmost_leaf;  /* Cache for fast-path prepend */
    leafNode *rightmost_leaf; /* Cache for fast-path append */
    size_t num_leaves;        /* Leaf nodes currently allocated, maintained at every leaf birth and death */
};

#if SIZE_MAX == UINT64_MAX /* 64-bit */
static_assert(sizeof(leafNode) == 512, "64-bit leafNode should fit perfectly in jemalloc size class");
#elif SIZE_MAX == UINT32_MAX /* 32-bit */
static_assert(sizeof(leafNode) <= 512, "32-bit leafNode must fit in 512-byte jemalloc size class");
#endif
static_assert(NODE_SIZE <= FEATURE_ROW_SIZE, "NODE_SIZE must fit in feature row");

/* Long prefix: when prefix_len > the class's embed size, a char* to a heap
 * block is stored at the start of the (8-byte aligned) prefix buffer. */
#define LONG_PREFIX_PTR_OFFSET 0

/* Array accessors for tests (inner nodes have class-dependent layouts). */
node **fbtreeInnerChildren(innerNode *inner);
size_t *fbtreeInnerSizes(innerNode *inner);

/* Debug functions - test-only, not part of the public API. */
/* Validate tree invariants. Returns true when consistent. On failure, when
 * errmsg is non-NULL, a message describing the first failed check is
 * written into it (truncated to errmsg_len). */
bool fbtreeDebugValidate(fbtreeIndex *fbt, bool verbose, char *errmsg, size_t errmsg_len);

#endif /* FBTREE_INTERNAL_H */
