#ifndef FBTREE_H
#define FBTREE_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
/* Forward declare sds types to avoid C++ issues with sds.h macros.
 * C code will have sds.h included elsewhere; C++ benchmarks get the typedef here. */
typedef char *sds;
typedef const char *const_sds;

typedef struct fbtreeIndex fbtreeIndex;

/* An item handle: points at the key bytes of a record embedded in a leaf (or a
 * detached record). It is NOT an sds; decode it with fbtreeItemGetKey(). The
 * type is opaque so that sds functions cannot be applied to it by mistake. A
 * handle stays valid until the next mutation of the tree; moves are reported
 * through the moved callback (fbtreeSetMovedCallback). */
typedef struct fbtreeRec fbtreeRec;
typedef const fbtreeRec *fbtreeItem;

/* Opaque iterator type that can be stack allocated */
typedef uint64_t fbtreeIterator[3];

/* Bytes a caller buffer needs for fbtreePopMinInto / fbtreePopMaxInto. */
#define FBTREE_ITEM_BUF_SIZE 144

/* Key bytes and length of an item (also for detached items). */
const char *fbtreeItemGetKey(fbtreeItem item, size_t *len);
/* Key as a new sds (caller frees). */
sds fbtreeItemDupKey(fbtreeItem item);
/* Compare an item's key with a plain sds key, like sdscmp. */
int fbtreeItemCmpSds(fbtreeItem item, const_sds key);
/* Heap bytes held by the item outside its leaf (an escaped long key), else 0. */
size_t fbtreeItemExtraAllocSize(fbtreeItem item);
/* Detached items: a record in its own allocation, or one in a caller buffer. */
fbtreeItem fbtreeItemCreateDetached(const char *key, size_t len);
void fbtreeItemFreeDetached(fbtreeItem item);  /* for fbtreeItemCreateDetached */
void fbtreeItemReleaseBuffer(fbtreeItem item); /* for fbtreePopMinInto/MaxInto */

/* Internal API for testing */
fbtreeIndex *fbtreeCreate(void);
/* Called after every record move with the old and the new handle, before any
 * other tree change and before the old bytes are reused. Not called for the
 * record being inserted. Pass NULL to clear. */
void fbtreeSetMovedCallback(fbtreeIndex *fbt, void (*moved)(const char *old_item, const char *new_item, void *ctx), void *ctx);
/* Record moves reported through the moved hooks, by reason (process wide). */
enum {
    FBTREE_MOVE_OTHER = 0,
    FBTREE_MOVE_HEAP,        /* in-leaf heap compaction */
    FBTREE_MOVE_GROW,        /* leaf rebuilt into a larger class */
    FBTREE_MOVE_SHRINK,      /* leaf rebuilt into a smaller class after a delete */
    FBTREE_MOVE_SPLIT,       /* both halves of a split */
    FBTREE_MOVE_LEAFCOMPACT, /* bottom-node re-pack (both phases) */
    FBTREE_MOVE_DEFRAG,      /* defrag relocation */
    FBTREE_MOVE_FIT,         /* shrink-to-fit after a bulk load */
    FBTREE_MOVE_REPLACE,     /* score update: entry follows to the new record */
    FBTREE_MOVE_REASONS
};
extern long long fbtree_moves[FBTREE_MOVE_REASONS];
/* Rebuild every leaf whose records fit a smaller size class (for the end of a
 * bulk load, which fills edge leaves of the largest class). Moves are
 * reported like any other. */
void fbtreeShrinkToFit(fbtreeIndex *fbt);
/* Insert: the tree copies the key and frees `string` (or keeps it as the
 * escaped storage of a long key). Returns the handle of the new item. */
fbtreeItem fbtreeInsert(fbtreeIndex *fbt, sds string);
fbtreeItem fbtreeInsertKey(fbtreeIndex *fbt, const char *key, size_t len);
/* Insert key and then delete `old` (in that order, so `old` stays valid
 * while the insert moves records). Returns the new handle. */
fbtreeItem fbtreeReplaceKey(fbtreeIndex *fbt, fbtreeItem old, const char *key, size_t len);
bool fbtreeDelete(fbtreeIndex *fbt, fbtreeItem item);
/* Pop and return the key as a new sds (caller frees). */
sds fbtreePopMin(fbtreeIndex *fbt);
sds fbtreePopMax(fbtreeIndex *fbt);
/* Pop and copy the record into buf (FBTREE_ITEM_BUF_SIZE bytes); returns the
 * handle inside buf, released with fbtreeItemReleaseBuffer. NULL if empty. */
fbtreeItem fbtreePopMinInto(fbtreeIndex *fbt, void *buf);
fbtreeItem fbtreePopMaxInto(fbtreeIndex *fbt, void *buf);
fbtreeItem fbtreePeekMin(fbtreeIndex *fbt);
fbtreeItem fbtreePeekMax(fbtreeIndex *fbt);
void fbtreeEmpty(fbtreeIndex *fbt);
void fbtreeFree(fbtreeIndex *fbt);
unsigned long fbtreeLength(fbtreeIndex *fbt);
size_t fbtreeEstimateStructureMemory(fbtreeIndex *fbt);
unsigned long fbtreeHeight(const fbtreeIndex *fbt);
/* Number of leaf nodes currently allocated. */
unsigned long fbtreeNumLeaves(const fbtreeIndex *fbt);
/* Deletes re-pack sparse leaves inline (see "Leaf compaction" in fbtree.c).
 * Pass false to park that while a fork child shares this process's pages, as
 * hashtableSetResizePolicy() does for rehashing; true to resume. Applies to
 * all trees. Defaults to allowed. */
void fbtreeSetCompactionAllowed(bool allowed);
void fbtreeInitIterator(fbtreeIterator *iterator, fbtreeIndex *fbt);
void fbtreeResetIterator(fbtreeIterator *iterator);
fbtreeIndex *fbtreeIteratorGetIndex(fbtreeIterator *iterator);
/* Advance/retreat the iterator one position, returning the element at the new
 * position, or NULL when there are no more elements in that direction. */
fbtreeItem fbtreeNext(fbtreeIterator *iterator);
fbtreeItem fbtreePrev(fbtreeIterator *iterator);
/* Same as fbtreeNext/fbtreePrev, without moving the iterator. */
fbtreeItem fbtreePeekNext(fbtreeIterator *iterator);
fbtreeItem fbtreePeekPrev(fbtreeIterator *iterator);

void fbtreeSeekToRank(fbtreeIterator *iterator, unsigned long rank);
fbtreeItem fbtreeGetAtRank(fbtreeIndex *fbt, unsigned long rank);
long fbtreeGetIndexOfItem(fbtreeIndex *fbt, fbtreeItem item);

/* Score seek - positions iterator at first element with score >= given score.
 * Always positions the iterator (even if no exact match). Use fbtreeNext to get elements.
 * If all elements have score < given score, iterator is positioned past end.
 * Returns the rank (0-indexed) of the position. If positioned past end,
 * returns the tree length (one past the last valid rank). Returns 0 for
 * an empty tree. */
long fbtreeSeekToScore(const char *score, fbtreeIterator *iterator);

/* Value seek - positions iterator at first element with value >= given value.
 * Uses full key comparison (not just score prefix). value is a plain sds key.
 * Always positions the iterator (even if no exact match). Use fbtreeNext to get elements.
 * If all elements have value < given value, iterator is positioned past end.
 * Returns the rank (0-indexed) of the position. If positioned past end,
 * returns the tree length (one past the last valid rank). Returns 0 for
 * an empty tree. */
long fbtreeSeekToValue(const_sds value, fbtreeIterator *iterator);

/* Range deletion. The callback (may be NULL) is invoked for each item being
 * deleted, while the item is still valid and before any record moves. */
typedef void (*fbtreeDeleteFn)(fbtreeItem item, void *ctx);
unsigned long fbtreeDeleteRangeByRank(fbtreeIndex *fbt, unsigned long start_rank, unsigned long end_rank, fbtreeDeleteFn callback, void *callback_ctx);
unsigned long fbtreeDeleteRangeByScore(fbtreeIndex *fbt, const char *min_score, const char *max_score, int min_ex, int max_ex, fbtreeDeleteFn callback, void *callback_ctx);
unsigned long fbtreeDeleteRangeByValue(fbtreeIndex *fbt, const_sds min_val, const_sds max_val, int min_ex, int max_ex, fbtreeDeleteFn callback, void *callback_ctx);
unsigned long fbtreeCountRangeByScore(fbtreeIndex *fbt, const char *min_score, const char *max_score, int min_ex, int max_ex);
unsigned long fbtreeCountRangeByValue(fbtreeIndex *fbt, const_sds min_val, const_sds max_val, int min_ex, int max_ex);

/* Debug */
/* Validate tree invariants. Returns true when consistent. On failure, when
 * errmsg is non-NULL, a message describing the first failed check is
 * written into it (truncated to errmsg_len). */
bool fbtreeDebugValidate(fbtreeIndex *fbt, bool verbose, char *errmsg, size_t errmsg_len);

/* Incremental defrag scan over the tree's rank order. cursor=0 to start,
 * returns the next cursor (0 when the sweep is done). Relocates one leaf per
 * call (all its records move with it), patching parent links, the leaf
 * chain, caches, and ancestor anchors, and relocates escaped long keys.
 * Inner nodes are relocated by the call that visits their leftmost
 * descendant leaf. For every record that moved, item_callback is invoked
 * with the old and new handles. With item_callback NULL the moves go to the
 * tree's moved hook instead.
 * The old block is already freed: callbacks get old handles as values only. */
unsigned long fbtreeDefragScan(fbtreeIndex *fbt, unsigned long cursor, void (*item_callback)(const char *old_item, const char *new_item, void *ctx), void *ctx, void *(*defragfn)(void *));

/* Hint to the OS (madvise DONTNEED) that the tree's memory can be reclaimed:
 * walks every leaf with its escaped keys and every inner node with any spilled
 * prefix block. Call only when this process will not read the tree again --
 * reclaimed anonymous pages are zero-filled on any later access. */
void fbtreeDismissMemory(fbtreeIndex *fbt);

#endif /* FBTREE_H */
