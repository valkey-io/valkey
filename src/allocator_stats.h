#ifndef __ALLOCATOR_STATS_H
#define __ALLOCATOR_STATS_H

/* A periodic sample of jemalloc's memory stats.
 *
 * A dedicated thread takes a sample every 100 ms, and callers get a copy of the latest one.
 * A sample holds:
 * - when it was taken
 * - the memory totals, such as the allocated, active and resident bytes
 * - the slab and region counts of each small bin, in builds with active defrag
 *
 * With other allocators there is no thread, and the stats are zero.
 */

#include <stddef.h>
#include "monotonic.h"

/* One sample of the allocator stats, without the bin usage. */
typedef struct {
    monotime start;              /* When the sample's refresh began. */
    size_t allocated;            /* Bytes allocated by the process (jemalloc stats.allocated). */
    size_t active;               /* Bytes in pages that hold allocations (jemalloc stats.active). */
    size_t resident;             /* Bytes in resident pages mapped by jemalloc (jemalloc stats.resident). */
    size_t muzzy;                /* Bytes in pages freed with MADV_FREE, still in RSS until the OS reuses them. */
    size_t frag_smallbins_bytes; /* Bytes in unused regions of small bin slabs (external fragmentation). */
} allocatorStats;

/* Represents the latest usage statistics for a jemalloc bin.
 *
 * This struct tracks the current usage of a bin, including the number of slabs
 * and regions, and calculates the number of full slabs from other fields.
 */
typedef struct jemallocBinUsageData {
    size_t curr_slabs;         /* Current number of slabs in the bin. */
    size_t curr_nonfull_slabs; /* Current number of non-full slabs in the bin. */
    size_t curr_regs;          /* Current number of regions in the bin. */
} jemallocBinUsageData;

/* Start the stats thread. Call once at start-up, after allocatorDefragInit(). */
void allocatorStatsStart(void);

/* Stop the stats thread. Only for killThreads(), before the crash report's memory test. */
void allocatorStatsStopThread(void);

/* Copy the latest sample: the totals into 'stats', and the usage of each small bin into
 * 'bin_usage', an array with one entry per small bin (jemalloc's arenas.nbins). Either can be
 * NULL. Both are copied from the same sample. Callers hold the GIL. */
void allocatorStatsGet(allocatorStats *stats, jemallocBinUsageData *bin_usage);

#endif /* __ALLOCATOR_STATS_H */
