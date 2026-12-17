/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>

extern "C" {
#include "config.h"
#include "crc64.h"
#include "fmacros.h"

extern uint64_t _crc64(uint_fast64_t crc, const void *in_data, const uint64_t len);
}

#if HAVE_PMULL
#include <sys/auxv.h>
#ifndef HWCAP_PMULL
#define HWCAP_PMULL (1 << 4)
#endif
#endif

class Crc64Test : public ::testing::Test {
  protected:
    void SetUp() override {
        crc64_init();
    }
};

TEST_F(Crc64Test, TestCrc64) {
    unsigned char numbers[] = "123456789";
    ASSERT_EQ((uint64_t)_crc64(0, numbers, 9), 16845390139448941002ull) << "[calcula]: CRC64 '123456789'";
    ASSERT_EQ((uint64_t)crc64(0, numbers, 9), 16845390139448941002ull) << "[calcula]: CRC64 '123456789'";

    unsigned char li[] = "Lorem ipsum dolor sit amet, consectetur adipiscing elit, sed "
                         "do eiusmod tempor incididunt ut labore et dolore magna "
                         "aliqua. Ut enim ad minim veniam, quis nostrud exercitation "
                         "ullamco laboris nisi ut aliquip ex ea commodo consequat. Duis "
                         "aute irure dolor in reprehenderit in voluptate velit esse "
                         "cillum dolore eu fugiat nulla pariatur. Excepteur sint "
                         "occaecat cupidatat non proident, sunt in culpa qui officia "
                         "deserunt mollit anim id est laborum.";
    ASSERT_EQ((uint64_t)_crc64(0, li, sizeof(li)), 14373597793578550195ull) << "[calcula]: CRC64 TEXT'";
    ASSERT_EQ((uint64_t)crc64(0, li, sizeof(li)), 14373597793578550195ull) << "[calcula]: CRC64 TEXT";
}

/* Cross-validate the dispatched implementation (PMULL on aarch64 with the
 * crypto extension; table otherwise) against the table implementation over
 * a range of lengths, alignments and seed values, including chained
 * continuations across the dispatch cutoff. */
TEST_F(Crc64Test, TestCrc64DispatchCrossValidation) {
#if HAVE_PMULL
    /* Otherwise a failed init self-check would compare the table with itself. */
    if (getauxval(AT_HWCAP) & HWCAP_PMULL) {
        ASSERT_TRUE(crc64_clmul_available());
    }
#endif
    static unsigned char cross[4200];
    uint64_t state = 0x0123456789abcdefull;
    for (size_t i = 0; i < sizeof(cross); i++) {
        state = state * 6364136223846793005ull + 1442695040888963407ull;
        cross[i] = (unsigned char)(state >> 56);
    }

    uint64_t seed = 0;
    for (uint64_t len = 0; len <= 4096; len += (len < 96 ? 1 : 37)) {
        for (int off = 0; off < 3; off++) {
            crc64_clmul_enable(0);
            uint64_t expected = crc64(seed, cross + off, len);
            crc64_clmul_enable(1);
            uint64_t got = crc64(seed, cross + off, len);
            ASSERT_EQ(got, expected) << "len=" << len << " off=" << off;
            seed = expected * 31 + 1;
        }
    }

    /* All-zero and all-one inputs, classic carry-less multiply corner cases. */
    static unsigned char fill[512];
    static const int fills[] = {0x00, 0xff};
    for (size_t f = 0; f < sizeof(fills) / sizeof(fills[0]); f++) {
        int v = fills[f];
        memset(fill, v, sizeof(fill));
        for (uint64_t len = 0; len <= sizeof(fill); len++) {
            crc64_clmul_enable(0);
            uint64_t expected = crc64(seed, fill, len);
            crc64_clmul_enable(1);
            ASSERT_EQ(crc64(seed, fill, len), expected) << "fill=" << v << " len=" << len;
        }
    }

    /* A CRC seeded from one dispatch path (table, below the cutoff) must
     * continue correctly through the other (PMULL, at/above the cutoff). */
    crc64_clmul_enable(1);
    for (uint64_t n1 = 0; n1 <= 128; n1++) {
        for (uint64_t n2 = 1; n2 <= 128; n2 += 7) {
            uint64_t whole = crc64(0, cross, n1 + n2);
            uint64_t part = crc64(0, cross, n1);
            part = crc64(part, cross + n1, n2);
            ASSERT_EQ(part, whole) << "n1=" << n1 << " n2=" << n2;
        }
    }
}
