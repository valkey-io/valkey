/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

extern "C" {
#include "pqsort.h"
#include "zmalloc.h"
}

/* Covers swaptype == 1 (aligned multiple of sizeof(long), != sizeof(long)). */
typedef struct {
    long key;
    long aux;
} LongPair;

/* Covers swaptype == 2 (size not a multiple of sizeof(long) on 32- and 64-bit). */
typedef struct {
    uint8_t bytes[5];
} ByteElem;

typedef struct {
    size_t l;
    size_t r;
} IndexRange;

static uint32_t byteElemKey(const ByteElem *e) {
    return ((uint32_t)e->bytes[0] << 24) |
           ((uint32_t)e->bytes[1] << 16) |
           ((uint32_t)e->bytes[2] << 8) |
           (uint32_t)e->bytes[3];
}

static ByteElem byteElemFromKey(uint32_t k, uint8_t payload) {
    ByteElem e;
    e.bytes[0] = (uint8_t)((k >> 24) & 0xff);
    e.bytes[1] = (uint8_t)((k >> 16) & 0xff);
    e.bytes[2] = (uint8_t)((k >> 8) & 0xff);
    e.bytes[3] = (uint8_t)(k & 0xff);
    e.bytes[4] = payload;
    return e;
}

static size_t g_cmp_count = 0;

static int cmpInt(const void *a, const void *b) {
    g_cmp_count++;
    int va = *(const int *)a;
    int vb = *(const int *)b;
    return (va > vb) - (va < vb);
}

static int cmpLong(const void *a, const void *b) {
    g_cmp_count++;
    long va = *(const long *)a;
    long vb = *(const long *)b;
    return (va > vb) - (va < vb);
}

static int cmpLongPair(const void *a, const void *b) {
    g_cmp_count++;
    long va = ((const LongPair *)a)->key;
    long vb = ((const LongPair *)b)->key;
    return (va > vb) - (va < vb);
}

static int cmpLongPairFull(const void *a, const void *b) {
    const LongPair *pa = (const LongPair *)a;
    const LongPair *pb = (const LongPair *)b;
    if (pa->key != pb->key) return (pa->key > pb->key) - (pa->key < pb->key);
    return (pa->aux > pb->aux) - (pa->aux < pb->aux);
}

static int cmpByteElem(const void *a, const void *b) {
    g_cmp_count++;
    uint32_t va = byteElemKey((const ByteElem *)a);
    uint32_t vb = byteElemKey((const ByteElem *)b);
    return (va > vb) - (va < vb);
}

static int cmpByteElemFull(const void *a, const void *b) {
    return memcmp(a, b, sizeof(ByteElem));
}

static void checkMatchesQsort(const void *input,
                              size_t n,
                              size_t es,
                              int (*cmp)(const void *, const void *),
                              int (*full_cmp)(const void *, const void *),
                              size_t lrange,
                              size_t rrange) {
    size_t total_bytes = n * es;
    unsigned char *got = (unsigned char *)zmalloc(total_bytes > 0 ? total_bytes : 1);
    unsigned char *expected = (unsigned char *)zmalloc(total_bytes > 0 ? total_bytes : 1);
    if (total_bytes > 0) {
        memcpy(got, input, total_bytes);
        memcpy(expected, input, total_bytes);
    }

    pqsort(got, n, es, cmp, lrange, rrange);

    if (n <= 1 || es == 0 || lrange > rrange || lrange >= n) {
        if (total_bytes > 0) {
            EXPECT_EQ(memcmp(got, input, total_bytes), 0);
        }
        zfree(got);
        zfree(expected);
        return;
    }

    qsort(expected, n, es, cmp);

    size_t clamped_r = rrange >= n ? n - 1 : rrange;
    for (size_t i = lrange; i <= clamped_r; i++) {
        EXPECT_EQ(cmp(got + i * es, expected + i * es), 0)
            << "mismatch at index " << i << " for n=" << n
            << " lrange=" << lrange << " rrange=" << rrange;
    }

    /* Verify whole-array record multiset preservation (including payload bytes),
     * without requiring stable ordering among equal keys. */
    qsort(got, n, es, full_cmp);
    qsort(expected, n, es, full_cmp);
    EXPECT_EQ(memcmp(got, expected, total_bytes), 0)
        << "record multiset corrupted for n=" << n << " es=" << es
        << " lrange=" << lrange << " rrange=" << rrange;

    zfree(got);
    zfree(expected);
}

/* McIlroy's online anti-quicksort adversary ("A Killer Adversary for Quicksort",
 * 1999). Lazily assigns values to indices on comparison so median-of-3 /
 * pseudomedian pivot selection always yields O(1)-size partitions, driving
 * pure quicksort to O(n^2) comparisons and forcing introsort's depth_limit == 0
 * heapsort fallback. */
typedef struct {
    int *val;
    size_t n;
    int nsolid;
    int candidate;
    size_t comparisons;
} McIlroyAdversary;

static McIlroyAdversary *g_adversary = NULL;

static void adversaryInit(McIlroyAdversary *adv, size_t n) {
    adv->val = (int *)zmalloc(n * sizeof(int));
    for (size_t i = 0; i < n; i++) adv->val[i] = INT_MAX;
    adv->n = n;
    adv->nsolid = 0;
    adv->candidate = 0;
    adv->comparisons = 0;
}

static void adversaryFree(McIlroyAdversary *adv) {
    zfree(adv->val);
    adv->val = NULL;
}

static void adversaryFinalizeGas(McIlroyAdversary *adv) {
    for (size_t i = 0; i < adv->n; i++) {
        if (adv->val[i] == INT_MAX) adv->val[i] = adv->nsolid++;
    }
}

static int cmpAdversary(const void *a, const void *b) {
    int x = *(const int *)a;
    int y = *(const int *)b;
    McIlroyAdversary *adv = g_adversary;
    adv->comparisons++;
    if (adv->val[x] == INT_MAX && adv->val[y] == INT_MAX) {
        if (x == adv->candidate)
            adv->val[x] = adv->nsolid++;
        else
            adv->val[y] = adv->nsolid++;
    }
    if (adv->val[x] == INT_MAX)
        adv->candidate = x;
    else if (adv->val[y] == INT_MAX)
        adv->candidate = y;
    return (adv->val[x] > adv->val[y]) - (adv->val[x] < adv->val[y]);
}

static size_t ceilLog2(size_t n) {
    size_t l = 0;
    size_t p = 1;
    while (p < n) {
        p <<= 1;
        l++;
    }
    return l;
}

static uint64_t nextRand(uint64_t *state) {
    uint64_t x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}

class PqsortTest : public ::testing::Test {};

TEST_F(PqsortTest, EntryGuardsAndEdgeCases) {
    /* n == 0 with NULL pointer and various ranges must be a safe no-op. */
    pqsort(NULL, 0, sizeof(int), cmpInt, 0, 0);
    pqsort(NULL, 0, sizeof(int), cmpInt, 0, (size_t)-1);
    pqsort(NULL, 0, sizeof(int), cmpInt, 5, 2);
    pqsort(NULL, 0, sizeof(int), cmpInt, 10, 20);

    /* es == 0 must be a safe no-op. */
    int arr[10] = {5, 1, 4, 2, 3, 9, 7, 8, 6, 0};
    pqsort(arr, 10, 0, cmpInt, 0, 9);

    /* n == 1 must leave the element untouched for any range. */
    int one[1] = {42};
    checkMatchesQsort(one, 1, sizeof(int), cmpInt, cmpInt, 0, 0);
    checkMatchesQsort(one, 1, sizeof(int), cmpInt, cmpInt, 0, 5);
    checkMatchesQsort(one, 1, sizeof(int), cmpInt, cmpInt, 0, (size_t)-1);
    checkMatchesQsort(one, 1, sizeof(int), cmpInt, cmpInt, 1, 1);
    checkMatchesQsort(one, 1, sizeof(int), cmpInt, cmpInt, 3, 1);

    /* Empty / out-of-bounds ranges must leave the input untouched. */
    checkMatchesQsort(arr, 10, sizeof(int), cmpInt, cmpInt, 5, 4);
    checkMatchesQsort(arr, 10, sizeof(int), cmpInt, cmpInt, 10, 10);
    checkMatchesQsort(arr, 10, sizeof(int), cmpInt, cmpInt, 13, 20);
    checkMatchesQsort(arr, 10, sizeof(int), cmpInt, cmpInt, (size_t)-1, 0);

    /* rrange >= n (including SIZE_MAX) must clamp to n - 1 without UB. */
    checkMatchesQsort(arr, 10, sizeof(int), cmpInt, cmpInt, 0, 10);
    checkMatchesQsort(arr, 10, sizeof(int), cmpInt, cmpInt, 3, 60);
    checkMatchesQsort(arr, 10, sizeof(int), cmpInt, cmpInt, 0, (size_t)-1);
    checkMatchesQsort(arr, 10, sizeof(int), cmpInt, cmpInt, 4, (size_t)-1);
}

TEST_F(PqsortTest, RandomAndStructuredInputsMatchQsort) {
    uint64_t rng = 0x56414c4b4559ULL;

    const size_t sizes[] = {2, 3, 6, 7, 8, 15, 40, 41, 128, 513, 2048};
    const size_t num_sizes = sizeof(sizes) / sizeof(sizes[0]);

    for (size_t si = 0; si < num_sizes; si++) {
        size_t n = sizes[si];
        int *patterns[4];
        for (int p = 0; p < 4; p++) {
            patterns[p] = (int *)zmalloc(n * sizeof(int));
        }

        /* 0. Uniform random, 1. Reversed, 2. Heavy duplicates, 3. All equal. */
        for (size_t i = 0; i < n; i++) {
            patterns[0][i] = (int)nextRand(&rng);
            patterns[1][i] = (int)(n - i);
            patterns[2][i] = (int)(nextRand(&rng) % 5);
            patterns[3][i] = 77;
        }

        long *lvec = (long *)zmalloc(n * sizeof(long));
        LongPair *pvec = (LongPair *)zmalloc(n * sizeof(LongPair));
        ByteElem *bvec = (ByteElem *)zmalloc(n * sizeof(ByteElem));

        const IndexRange ranges[] = {
            {0, 0},
            {n - 1, n - 1},
            {0, n - 1},
            {0, n + 7},
            {n / 2, (size_t)-1},
            {n > 10 ? (size_t)5 : (size_t)0, n > 10 ? (size_t)9 : n - 1},
        };
        const size_t num_ranges = sizeof(ranges) / sizeof(ranges[0]);

        for (int p = 0; p < 4; p++) {
            const int *pat = patterns[p];
            for (size_t ri = 0; ri < num_ranges; ri++) {
                checkMatchesQsort(pat, n, sizeof(int), cmpInt, cmpInt, ranges[ri].l, ranges[ri].r);
            }

            /* Random ranges across all swaptype element sizes. */
            for (int trial = 0; trial < 5; trial++) {
                size_t l = nextRand(&rng) % (n + 2);
                size_t r = nextRand(&rng) % (n + 5);
                checkMatchesQsort(pat, n, sizeof(int), cmpInt, cmpInt, l, r);

                for (size_t i = 0; i < n; i++) {
                    lvec[i] = (long)pat[i];
                    pvec[i].key = (long)pat[i];
                    pvec[i].aux = (long)i;
                    bvec[i] = byteElemFromKey((uint32_t)pat[i], (uint8_t)(i & 0xff));
                }
                checkMatchesQsort(lvec, n, sizeof(long), cmpLong, cmpLong, l, r);
                checkMatchesQsort(pvec, n, sizeof(LongPair), cmpLongPair, cmpLongPairFull, l, r);
                checkMatchesQsort(bvec, n, sizeof(ByteElem), cmpByteElem, cmpByteElemFull, l, r);
            }
        }

        zfree(lvec);
        zfree(pvec);
        zfree(bvec);
        for (int p = 0; p < 4; p++) zfree(patterns[p]);
    }
}

TEST_F(PqsortTest, McIlroyAdversaryTriggersFallbackAndBoundsComparisons) {
    const size_t n = 20000;
    const size_t max_comparisons = 8 * n * ceilLog2(n);

    /* Online adversary against full-range pqsort: without the introsort depth
     * limit this requires ~39M comparisons (>100 * n * log2(n)); with the
     * heapsort fallback it stays near ~1M comparisons. */
    int *idx = (int *)zmalloc(n * sizeof(int));
    for (size_t i = 0; i < n; i++) idx[i] = (int)i;

    McIlroyAdversary adv;
    adversaryInit(&adv, n);
    g_adversary = &adv;
    pqsort(idx, n, sizeof(int), cmpAdversary, 0, n - 1);
    g_adversary = NULL;

    EXPECT_LT(adv.comparisons, max_comparisons);
    adversaryFinalizeGas(&adv);
    for (size_t i = 1; i < n; i++) {
        EXPECT_LE(adv.val[idx[i - 1]], adv.val[idx[i]])
            << "adversary output not sorted at index " << i;
    }

    /* Re-sort the realized killer array with plain comparators across all three
     * swaptype layouts and both full and partial ranges, verifying exact parity
     * with qsort, payload preservation, and bounded comparisons. */
    const IndexRange ranges[] = {
        {0, n - 1},
        {0, 19},
        {n / 2 - 25, n / 2 + 25},
        {n - 20, n - 1},
    };
    const size_t num_ranges = sizeof(ranges) / sizeof(ranges[0]);

    int *copy_int = (int *)zmalloc(n * sizeof(int));
    long *killer_long = (long *)zmalloc(n * sizeof(long));
    LongPair *killer_pair = (LongPair *)zmalloc(n * sizeof(LongPair));
    ByteElem *killer_byte = (ByteElem *)zmalloc(n * sizeof(ByteElem));
    for (size_t i = 0; i < n; i++) {
        killer_long[i] = (long)adv.val[i];
        killer_pair[i].key = (long)adv.val[i];
        killer_pair[i].aux = (long)i;
        killer_byte[i] = byteElemFromKey((uint32_t)adv.val[i], (uint8_t)(i & 0xff));
    }

    for (size_t ri = 0; ri < num_ranges; ri++) {
        size_t l = ranges[ri].l;
        size_t r = ranges[ri].r;

        checkMatchesQsort(adv.val, n, sizeof(int), cmpInt, cmpInt, l, r);

        /* Verify pqsort alone stays well under the comparison bound. */
        memcpy(copy_int, adv.val, n * sizeof(int));
        g_cmp_count = 0;
        pqsort(copy_int, n, sizeof(int), cmpInt, l, r);
        EXPECT_LT(g_cmp_count, max_comparisons);

        checkMatchesQsort(killer_long, n, sizeof(long), cmpLong, cmpLong, l, r);
        checkMatchesQsort(killer_pair, n, sizeof(LongPair), cmpLongPair, cmpLongPairFull, l, r);
        checkMatchesQsort(killer_byte, n, sizeof(ByteElem), cmpByteElem, cmpByteElemFull, l, r);
    }

    zfree(copy_int);
    zfree(killer_long);
    zfree(killer_pair);
    zfree(killer_byte);
    adversaryFree(&adv);

    /* Online adversary against a partial-range pqsort as well. */
    for (size_t i = 0; i < n; i++) idx[i] = (int)i;
    const size_t pl = n / 2 - 25;
    const size_t pr = n / 2 + 25;
    McIlroyAdversary partial_adv;
    adversaryInit(&partial_adv, n);
    g_adversary = &partial_adv;
    pqsort(idx, n, sizeof(int), cmpAdversary, pl, pr);
    g_adversary = NULL;

    EXPECT_LT(partial_adv.comparisons, max_comparisons);
    adversaryFinalizeGas(&partial_adv);

    int *expected_vals = (int *)zmalloc(n * sizeof(int));
    memcpy(expected_vals, partial_adv.val, n * sizeof(int));
    qsort(expected_vals, n, sizeof(int), cmpInt);
    for (size_t i = pl; i <= pr; i++) {
        EXPECT_EQ(partial_adv.val[idx[i]], expected_vals[i])
            << "partial adversary mismatch at index " << i;
    }

    zfree(expected_vals);
    adversaryFree(&partial_adv);
    zfree(idx);
}
