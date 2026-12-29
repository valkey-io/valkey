/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <pthread.h>

extern "C" {
#include "crc64.h"
#include "fmacros.h"

extern uint64_t _crc64(uint_fast64_t crc, const void *in_data, const uint64_t len);
}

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

#define RACE_LEN (256 * 1024)
static unsigned char race_buf[RACE_LEN];

static void *crcThread(void *arg) {
    *(uint64_t *)arg = crc64(0, race_buf, RACE_LEN);
    return nullptr;
}

/* A large buffer is checksummed in parts, which are combined with a table. Threads
 * that need it for the first time at the same time must all get the right result. */
TEST_F(Crc64Test, FirstUseInSeveralThreads) {
    crc64_clmul_enable(0); /* Exercise the table split and combine path on every CPU. */
    uint64_t expected = 0;
    for (int i = 0; i < RACE_LEN; i++) race_buf[i] = (unsigned char)(i * 31 + (i >> 8));
    for (int i = 0; i < RACE_LEN; i += 1024) expected = crc64(expected, race_buf + i, 1024);

    pthread_t threads[4];
    uint64_t results[4];
    for (int i = 0; i < 4; i++) ASSERT_EQ(pthread_create(&threads[i], nullptr, crcThread, &results[i]), 0);
    for (int i = 0; i < 4; i++) {
        pthread_join(threads[i], nullptr);
        EXPECT_EQ(results[i], expected);
    }
    crc64_clmul_enable(1);
}

TEST_F(Crc64Test, VpclmulWidth) {
    /* AVX2, VPCLMULQDQ, AVX-512F, AVX-512VL, XCR0. */
    EXPECT_EQ(crc64_select_vpclmul_width(true, true, true, true, 0x06), 256);
    EXPECT_EQ(crc64_select_vpclmul_width(true, true, true, true, 0x66), 256);
    EXPECT_EQ(crc64_select_vpclmul_width(true, true, true, true, 0xe6), 512);
    EXPECT_EQ(crc64_select_vpclmul_width(true, true, true, true, 0xe7), 512);
    EXPECT_EQ(crc64_select_vpclmul_width(true, true, true, true, 0x02), 0);
    EXPECT_EQ(crc64_select_vpclmul_width(true, true, true, true, 0x04), 0);

    EXPECT_EQ(crc64_select_vpclmul_width(false, true, true, true, 0xe6), 0);
    EXPECT_EQ(crc64_select_vpclmul_width(true, false, true, true, 0xe6), 0);
    EXPECT_EQ(crc64_select_vpclmul_width(true, true, false, true, 0xe6), 256);
    EXPECT_EQ(crc64_select_vpclmul_width(true, true, true, false, 0xe6), 256);
}

/* Cross-validate the dispatched carry-less multiply implementation (and each
 * individual x86-64 tier supported by the host CPU) against the table path
 * across lengths, alignments, seeds, edge patterns, and incremental splits. */
TEST_F(Crc64Test, TestCrc64DispatchCrossValidation) {
    const crc64ClmulTiers tiers = crc64_clmul_tiers();
    EXPECT_EQ(crc64_clmul_available(), tiers.pclmul != nullptr);

    static unsigned char buf[4096 + 32];
    static unsigned char zeros[512];
    static unsigned char ones[512];
    for (size_t i = 0; i < sizeof(buf); i++) buf[i] = (unsigned char)(i * 251 + (i >> 5) + 7);
    memset(zeros, 0, sizeof(zeros));
    memset(ones, 0xff, sizeof(ones));

    static const uint64_t seeds[] = {0, UINT64_C(0x0123456789abcdef), UINT64_C(0xffffffffffffffff)};
    static const size_t aligns[] = {0, 1, 3, 7, 15};

    /* Every length 0..280, plus larger boundary sizes up to 4096. */
    for (size_t len = 0; len <= 4096; len += (len < 280 ? 1 : 37)) {
        for (size_t ai = 0; ai < sizeof(aligns) / sizeof(aligns[0]); ai++) {
            const unsigned char *p = buf + aligns[ai];
            for (size_t si = 0; si < sizeof(seeds) / sizeof(seeds[0]); si++) {
                uint64_t seed = seeds[si];
                crc64_clmul_enable(0);
                uint64_t expected = crc64(seed, p, len);
                crc64_clmul_enable(1);
                uint64_t got = crc64(seed, p, len);
                ASSERT_EQ(got, expected) << "dispatch mismatch len=" << len << " align=" << aligns[ai];
                if (tiers.pclmul) {
                    ASSERT_EQ(tiers.pclmul(seed, p, len), expected) << "pclmul len=" << len;
                }
                if (tiers.vpclmul256) {
                    ASSERT_EQ(tiers.vpclmul256(seed, p, len), expected) << "vpclmul256 len=" << len;
                }
                if (tiers.vpclmul512) {
                    ASSERT_EQ(tiers.vpclmul512(seed, p, len), expected) << "vpclmul512 len=" << len;
                }
            }
        }
    }

    /* All-zero and all-0xff inputs across every boundary 0..512. */
    for (size_t len = 0; len <= 512; len++) {
        crc64_clmul_enable(0);
        uint64_t ez = crc64(0, zeros, len);
        uint64_t eo = crc64(seeds[1], ones, len);
        crc64_clmul_enable(1);
        ASSERT_EQ(crc64(0, zeros, len), ez) << "zeros len=" << len;
        ASSERT_EQ(crc64(seeds[1], ones, len), eo) << "ones len=" << len;
    }

    /* Incremental split/continuation across every cutoff (16, 64, 128, 256). */
    const size_t total = 600;
    crc64_clmul_enable(0);
    uint64_t full = crc64(seeds[1], buf + 3, total);
    crc64_clmul_enable(1);
    for (size_t split = 0; split <= 300; split++) {
        uint64_t c1 = crc64(seeds[1], buf + 3, split);
        uint64_t c2 = crc64(c1, buf + 3 + split, total - split);
        ASSERT_EQ(c2, full) << "split=" << split;
    }
}
