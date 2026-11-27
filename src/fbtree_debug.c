/* Feature B-Tree: validation, printing, defrag, shrink-to-fit, dismiss and
 * the structure memory estimate. Cold paths; the tree operations are in
 * fbtree.c and the shared node and record helpers in fbtree_internal.h. */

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
            WITH_REASON(FBTREE_MOVE_DEFRAG, fbtNotifyMovedBatch(fbt, olds, news, n));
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
        WITH_REASON(FBTREE_MOVE_FIT, nl = fbtLeafRebuild(fbt, leaf, c));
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

