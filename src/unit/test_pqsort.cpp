/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

#include <algorithm>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

extern "C" {
#include "pqsort.h"
}

namespace {

/* Covers swaptype == 1 (aligned multiple of sizeof(long), != sizeof(long)). */
struct LongPair {
    long key;
    long aux;

    bool operator==(const LongPair &other) const {
        return key == other.key;
    }
};

/* Covers swaptype == 2 (size not a multiple of sizeof(long) on 32- and 64-bit). */
struct ByteElem {
    uint8_t bytes[5];

    uint32_t key() const {
        return (static_cast<uint32_t>(bytes[0]) << 24) |
               (static_cast<uint32_t>(bytes[1]) << 16) |
               (static_cast<uint32_t>(bytes[2]) << 8) |
               static_cast<uint32_t>(bytes[3]);
    }

    static ByteElem fromKey(uint32_t k) {
        ByteElem e;
        e.bytes[0] = static_cast<uint8_t>((k >> 24) & 0xff);
        e.bytes[1] = static_cast<uint8_t>((k >> 16) & 0xff);
        e.bytes[2] = static_cast<uint8_t>((k >> 8) & 0xff);
        e.bytes[3] = static_cast<uint8_t>(k & 0xff);
        e.bytes[4] = static_cast<uint8_t>(k & 0xff);
        return e;
    }

    bool operator==(const ByteElem &other) const {
        return key() == other.key();
    }
};

static size_t g_cmp_count = 0;

static int cmpInt(const void *a, const void *b) {
    g_cmp_count++;
    int va = *static_cast<const int *>(a);
    int vb = *static_cast<const int *>(b);
    return (va > vb) - (va < vb);
}

static int cmpLong(const void *a, const void *b) {
    g_cmp_count++;
    long va = *static_cast<const long *>(a);
    long vb = *static_cast<const long *>(b);
    return (va > vb) - (va < vb);
}

static int cmpLongPair(const void *a, const void *b) {
    g_cmp_count++;
    long va = static_cast<const LongPair *>(a)->key;
    long vb = static_cast<const LongPair *>(b)->key;
    return (va > vb) - (va < vb);
}

static int cmpByteElem(const void *a, const void *b) {
    g_cmp_count++;
    uint32_t va = static_cast<const ByteElem *>(a)->key();
    uint32_t vb = static_cast<const ByteElem *>(b)->key();
    return (va > vb) - (va < vb);
}

template <typename T>
static void checkMatchesQsort(const std::vector<T> &input,
                              size_t lrange,
                              size_t rrange,
                              int (*cmp)(const void *, const void *)) {
    std::vector<T> got = input;
    std::vector<T> expected = input;

    pqsort(got.data(), got.size(), sizeof(T), cmp, lrange, rrange);

    if (input.size() <= 1 || lrange > rrange || lrange >= input.size()) {
        ASSERT_EQ(got, input);
        return;
    }

    qsort(expected.data(), expected.size(), sizeof(T), cmp);

    size_t clamped_r = rrange >= input.size() ? input.size() - 1 : rrange;
    for (size_t i = lrange; i <= clamped_r; i++) {
        ASSERT_EQ(got[i], expected[i])
            << "mismatch at index " << i << " for n=" << input.size()
            << " lrange=" << lrange << " rrange=" << rrange;
    }
}

/* McIlroy's online anti-quicksort adversary ("A Killer Adversary for Quicksort",
 * 1999). Lazily assigns values to indices on comparison so median-of-3 /
 * pseudomedian pivot selection always yields O(1)-size partitions, driving
 * pure quicksort to O(n^2) comparisons and forcing introsort's depth_limit == 0
 * heapsort fallback. */
struct McIlroyAdversary {
    static constexpr int kGas = INT_MAX;
    std::vector<int> val;
    int nsolid;
    int candidate;
    size_t comparisons;

    explicit McIlroyAdversary(size_t n) : val(n, kGas), nsolid(0), candidate(0), comparisons(0) {
    }

    int compare(int x, int y) {
        comparisons++;
        if (val[x] == kGas && val[y] == kGas) {
            if (x == candidate)
                val[x] = nsolid++;
            else
                val[y] = nsolid++;
        }
        if (val[x] == kGas)
            candidate = x;
        else if (val[y] == kGas)
            candidate = y;
        return (val[x] > val[y]) - (val[x] < val[y]);
    }

    void finalizeGas() {
        for (int &v : val) {
            if (v == kGas) v = nsolid++;
        }
    }
};

static McIlroyAdversary *g_adversary = nullptr;

static int cmpAdversary(const void *a, const void *b) {
    int x = *static_cast<const int *>(a);
    int y = *static_cast<const int *>(b);
    return g_adversary->compare(x, y);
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

} // namespace

class PqsortTest : public ::testing::Test {};

TEST_F(PqsortTest, EntryGuardsAndEdgeCases) {
    /* n == 0 with NULL pointer and various ranges must be a safe no-op. */
    pqsort(nullptr, 0, sizeof(int), cmpInt, 0, 0);
    pqsort(nullptr, 0, sizeof(int), cmpInt, 0, static_cast<size_t>(-1));
    pqsort(nullptr, 0, sizeof(int), cmpInt, 5, 2);
    pqsort(nullptr, 0, sizeof(int), cmpInt, 10, 20);

    /* n == 1 must leave the element untouched for any range. */
    std::vector<int> one = {42};
    checkMatchesQsort(one, 0, 0, cmpInt);
    checkMatchesQsort(one, 0, 5, cmpInt);
    checkMatchesQsort(one, 0, static_cast<size_t>(-1), cmpInt);
    checkMatchesQsort(one, 1, 1, cmpInt);
    checkMatchesQsort(one, 3, 1, cmpInt);

    /* Empty / out-of-bounds ranges must leave the input untouched. */
    std::vector<int> arr = {5, 1, 4, 2, 3, 9, 7, 8, 6, 0};
    checkMatchesQsort(arr, 5, 4, cmpInt);
    checkMatchesQsort(arr, arr.size(), arr.size(), cmpInt);
    checkMatchesQsort(arr, arr.size() + 3, arr.size() + 10, cmpInt);
    checkMatchesQsort(arr, static_cast<size_t>(-1), 0, cmpInt);

    /* rrange >= n (including SIZE_MAX) must clamp to n - 1 without UB. */
    checkMatchesQsort(arr, 0, arr.size(), cmpInt);
    checkMatchesQsort(arr, 3, arr.size() + 50, cmpInt);
    checkMatchesQsort(arr, 0, static_cast<size_t>(-1), cmpInt);
    checkMatchesQsort(arr, 4, static_cast<size_t>(-1), cmpInt);
}

TEST_F(PqsortTest, RandomAndStructuredInputsMatchQsort) {
    uint64_t rng = 0x56414c4b4559ULL;

    const std::vector<size_t> sizes = {2, 3, 6, 7, 8, 15, 40, 41, 128, 513, 2048};

    for (size_t n : sizes) {
        /* 1. Uniform random, 2. Reversed, 3. Heavy duplicates, 4. All equal. */
        std::vector<std::vector<int>> patterns(4, std::vector<int>(n));
        for (size_t i = 0; i < n; i++) {
            patterns[0][i] = static_cast<int>(nextRand(&rng));
            patterns[1][i] = static_cast<int>(n - i);
            patterns[2][i] = static_cast<int>(nextRand(&rng) % 5);
            patterns[3][i] = 77;
        }

        for (const auto &pat : patterns) {
            /* Fixed boundary ranges + out-of-range rrange. */
            const std::vector<std::pair<size_t, size_t>> ranges = {
                {0, 0},
                {n - 1, n - 1},
                {0, n - 1},
                {0, n + 7},
                {n / 2, static_cast<size_t>(-1)},
                {n > 10 ? 5 : 0, n > 10 ? 9 : n - 1},
            };
            for (const auto &rg : ranges) {
                checkMatchesQsort(pat, rg.first, rg.second, cmpInt);
            }

            /* Random ranges across all swaptype element sizes. */
            for (int trial = 0; trial < 5; trial++) {
                size_t l = nextRand(&rng) % (n + 2);
                size_t r = nextRand(&rng) % (n + 5);
                checkMatchesQsort(pat, l, r, cmpInt);

                std::vector<long> lvec(n);
                std::vector<LongPair> pvec(n);
                std::vector<ByteElem> bvec(n);
                for (size_t i = 0; i < n; i++) {
                    lvec[i] = static_cast<long>(pat[i]);
                    pvec[i] = {static_cast<long>(pat[i]), static_cast<long>(i)};
                    bvec[i] = ByteElem::fromKey(static_cast<uint32_t>(pat[i]));
                }
                checkMatchesQsort(lvec, l, r, cmpLong);
                checkMatchesQsort(pvec, l, r, cmpLongPair);
                checkMatchesQsort(bvec, l, r, cmpByteElem);
            }
        }
    }
}

TEST_F(PqsortTest, McIlroyAdversaryTriggersFallbackAndBoundsComparisons) {
    const size_t n = 20000;
    const size_t max_comparisons = 8 * n * ceilLog2(n);

    /* Online adversary against full-range pqsort: without the introsort depth
     * limit this requires ~39M comparisons (>100 * n * log2(n)); with the
     * heapsort fallback it stays near ~1M comparisons. */
    std::vector<int> idx(n);
    for (size_t i = 0; i < n; i++) idx[i] = static_cast<int>(i);

    McIlroyAdversary adv(n);
    g_adversary = &adv;
    pqsort(idx.data(), idx.size(), sizeof(int), cmpAdversary, 0, n - 1);
    g_adversary = nullptr;

    EXPECT_LT(adv.comparisons, max_comparisons);
    adv.finalizeGas();
    for (size_t i = 1; i < n; i++) {
        ASSERT_LE(adv.val[idx[i - 1]], adv.val[idx[i]])
            << "adversary output not sorted at index " << i;
    }

    /* Re-sort the realized killer array with plain comparators across all three
     * swaptype layouts and both full and partial ranges, verifying exact parity
     * with qsort and bounded comparisons. */
    const std::vector<std::pair<size_t, size_t>> ranges = {
        {0, n - 1},
        {0, 19},
        {n / 2 - 25, n / 2 + 25},
        {n - 20, n - 1},
    };
    std::vector<long> killer_long(n);
    std::vector<LongPair> killer_pair(n);
    std::vector<ByteElem> killer_byte(n);
    for (size_t i = 0; i < n; i++) {
        killer_long[i] = static_cast<long>(adv.val[i]);
        killer_pair[i] = {static_cast<long>(adv.val[i]), static_cast<long>(i)};
        killer_byte[i] = ByteElem::fromKey(static_cast<uint32_t>(adv.val[i]));
    }

    for (const auto &rg : ranges) {
        g_cmp_count = 0;
        checkMatchesQsort(adv.val, rg.first, rg.second, cmpInt);
        /* checkMatchesQsort runs both pqsort and qsort; verify pqsort alone
         * stays well under the bound. */
        std::vector<int> copy_int = adv.val;
        g_cmp_count = 0;
        pqsort(copy_int.data(), copy_int.size(), sizeof(int), cmpInt, rg.first, rg.second);
        EXPECT_LT(g_cmp_count, max_comparisons);

        checkMatchesQsort(killer_long, rg.first, rg.second, cmpLong);
        checkMatchesQsort(killer_pair, rg.first, rg.second, cmpLongPair);
        checkMatchesQsort(killer_byte, rg.first, rg.second, cmpByteElem);
    }

    /* Online adversary against a partial-range pqsort as well. */
    for (size_t i = 0; i < n; i++) idx[i] = static_cast<int>(i);
    const size_t pl = n / 2 - 25;
    const size_t pr = n / 2 + 25;
    McIlroyAdversary partial_adv(n);
    g_adversary = &partial_adv;
    pqsort(idx.data(), idx.size(), sizeof(int), cmpAdversary, pl, pr);
    g_adversary = nullptr;

    EXPECT_LT(partial_adv.comparisons, max_comparisons);
    partial_adv.finalizeGas();
    std::vector<int> expected_vals = partial_adv.val;
    std::sort(expected_vals.begin(), expected_vals.end());
    for (size_t i = pl; i <= pr; i++) {
        ASSERT_EQ(partial_adv.val[idx[i]], expected_vals[i])
            << "partial adversary mismatch at index " << i;
    }
}
