/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

#include <cstdlib>
#include <cstring>
#include <pthread.h>

extern "C" {
#include "lzf.h"
}

#define INPUT_MAX_LEN 20000

class LzfTest : public ::testing::Test {
  protected:
    unsigned char in[INPUT_MAX_LEN], comp[INPUT_MAX_LEN * 2], out[INPUT_MAX_LEN];

    /* Fill 'in' with 'len' bytes using 'symbols' different byte values. */
    void fillInput(size_t len, int symbols) {
        for (size_t i = 0; i < len; i++) in[i] = 'a' + rand() % symbols;
    }

    /* Compress 'len' bytes and check that they decompress to the same bytes. */
    size_t roundTrip(size_t len) {
        size_t comp_len = lzf_compress(in, len, comp, sizeof(comp));
        EXPECT_GT(comp_len, 0u) << "input length " << len;
        EXPECT_EQ(lzf_decompress(comp, comp_len, out, sizeof(out)), len);
        EXPECT_EQ(memcmp(in, out, len), 0) << "input length " << len;
        return comp_len;
    }
};

/* The hash table size depends on the input length and changes at powers of two. */
TEST_F(LzfTest, RoundTripAroundTableSizes) {
    for (int symbols = 1; symbols <= 256; symbols *= 4) {
        for (size_t len = 2; len <= 300; len++) {
            fillInput(len, symbols);
            roundTrip(len);
        }
        for (size_t size = 512; size <= 16384; size *= 2) {
            for (size_t len = size - 2; len <= size + 2; len++) {
                fillInput(len, symbols);
                roundTrip(len);
            }
        }
    }
}

/* A value whose second half repeats the first must shrink with every table size. */
TEST_F(LzfTest, FindsRepeatsWithEveryTableSize) {
    for (size_t len = 64; len <= 8192; len *= 2) {
        fillInput(len / 2, 256);
        memcpy(in + len / 2, in, len / 2);
        EXPECT_LT(roundTrip(len), len * 3 / 4) << "input length " << len;
    }
}

static void *compressSmallValues(void *arg) {
    unsigned char in[1000], comp[1000];
    size_t *compressed = (size_t *)arg;
    /* One length for each of the smaller tables. The random half uses slots all
     * over the table, the half that repeats it makes the value compressible. */
    const size_t lens[] = {40, 200, 400, 1000};
    for (size_t n = 0; n < sizeof(lens) / sizeof(lens[0]); n++) {
        size_t len = lens[n];
        for (size_t i = 0; i < len; i++) in[i] = i < len / 2 ? rand() : in[i - len / 2];
        size_t comp_len = lzf_compress(in, len, comp, len - 4);
        if (comp_len > 0 && comp_len < len) (*compressed)++;
    }
    return nullptr;
}

/* Values under 1 KB must not need the full hash table. This stack can't hold it. */
TEST_F(LzfTest, SmallValuesNeedLessStack) {
    pthread_attr_t attr;
    pthread_t thread;
    size_t compressed = 0;
    ASSERT_EQ(pthread_attr_init(&attr), 0);
    ASSERT_EQ(pthread_attr_setstacksize(&attr, 384 * 1024), 0);
    ASSERT_EQ(pthread_create(&thread, &attr, compressSmallValues, &compressed), 0);
    ASSERT_EQ(pthread_join(thread, nullptr), 0);
    pthread_attr_destroy(&attr);
    EXPECT_EQ(compressed, 4u);
}
