/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

#include <cstdint>
#include <cstdio>

extern "C" {
#include "crc64.h"
#include "crcspeed.h"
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

/* crc64() may dispatch to a SIMD implementation for larger inputs. Check it
 * against the portable table implementation for every alignment and length
 * around the SIMD block sizes, with incremental (split) updates as well. */
TEST_F(Crc64Test, TestCrc64MatchesTable) {
    static uint64_t table[8][256];
    static unsigned char buf[1100 + 64 + 70000];
    static const size_t large_lens[] = {4096ul, 4099ul, 65536ul, 65599ul};
    static const size_t splits[] = {1ul, 17ul, 255ul, 256ul, 1000ul};
    crcspeed64native_init(_crc64, table);

    const size_t maxlen = 1100;
    uint64_t x = 0x9e3779b97f4a7c15ull;
    for (size_t i = 0; i < sizeof(buf); i++) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        buf[i] = (unsigned char)x;
    }

    for (size_t align = 0; align < 64; align++) {
        for (size_t len = 0; len <= maxlen; len++) {
            unsigned char *p = buf + align;
            uint64_t seed = len * 0x100000001b3ull;
            ASSERT_EQ(crc64(seed, p, len), crcspeed64native(table, seed, p, len))
                << "align " << align << " len " << len;
        }
    }

    for (size_t i = 0; i < sizeof(large_lens) / sizeof(large_lens[0]); i++) {
        size_t len = large_lens[i];
        unsigned char *p = buf + 3;
        uint64_t whole = crcspeed64native(table, 0, p, len);
        ASSERT_EQ(crc64(0, p, len), whole) << "len " << len;
        for (size_t j = 0; j < sizeof(splits) / sizeof(splits[0]); j++) {
            size_t split = splits[j];
            uint64_t c = crc64(0, p, split);
            ASSERT_EQ(crc64(c, p + split, len - split), whole) << "len " << len << " split " << split;
        }
    }
}
