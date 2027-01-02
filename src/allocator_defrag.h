#ifndef __ALLOCATOR_DEFRAG_H
#define __ALLOCATOR_DEFRAG_H

#include <stdint.h>

#if defined(USE_JEMALLOC)
#include <jemalloc/jemalloc.h>
/* We can enable the server defrag capabilities only if we are using Jemalloc
 * and the version that has the experimental.utilization namespace in mallctl . */
#if (defined(VALKEY_VENDORED_JEMALLOC) && defined(JEMALLOC_VERSION_MAJOR) &&                            \
     (JEMALLOC_VERSION_MAJOR > 5 ||                                                                     \
      (JEMALLOC_VERSION_MAJOR == 5 && JEMALLOC_VERSION_MINOR > 2) ||                                    \
      (JEMALLOC_VERSION_MAJOR == 5 && JEMALLOC_VERSION_MINOR == 2 && JEMALLOC_VERSION_BUGFIX >= 1))) || \
    defined(DEBUG_FORCE_DEFRAG)
#define HAVE_DEFRAG
#endif
#endif

/* Represents detailed information about a jemalloc bin.
 *
 * This struct provides metadata about a jemalloc bin, including the size of
 * its regions and the number of regions per slab.
 */
typedef struct jeBinInfo {
    size_t reg_size; /* Size of each region in the bin. */
    uint32_t nregs;  /* Number of regions per slab. */
} jeBinInfo;

int allocatorDefragInit(void);
void allocatorDefragFree(void *ptr, size_t size);
__attribute__((malloc)) void *allocatorDefragAlloc(size_t size);
void allocatorDefragUpdateBinUsage(void);
const jeBinInfo *allocatorDefragGetBinInfo(unsigned *nbins);
int allocatorShouldDefrag(void *ptr);
float getAllocatorFragmentation(size_t *out_frag_bytes);

#endif /* __ALLOCATOR_DEFRAG_H */
