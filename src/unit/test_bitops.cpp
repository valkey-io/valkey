/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <time.h>

extern "C" {
#include "config.h"
#include "fmacros.h"
#include "zmalloc.h"

extern long long popcountScalar(void *s, long count);
extern long long bitposScalar(void *s, unsigned long count, int bit);
extern long long serverBitpos(void *s, unsigned long count, int bit);
#if HAVE_X86_SIMD
extern long long popcountAVX2(void *s, long count);
extern long long bitposSSE2(void *s, unsigned long count, int bit);
extern long long bitposAVX2(void *s, unsigned long count, int bit);
#endif
#if HAVE_ARM_NEON
extern long long popcountNEON(void *s, long count);
extern long long bitposNEON(void *s, unsigned long count, int bit);
#endif
}

static long long bitcount(void *s, long count) {
    long long bits = 0;
    uint8_t *p = (uint8_t *)s;
    for (int x = 0; x < count; x += 1) {
        uint8_t val = *(x + p);
        while (val) {
            bits += val & 1;
            val >>= 1;
        }
    }
    return bits;
}

static void test_case(const char *msg, int size) {
    size_t bufsize = size > 0 ? size : 1;
    uint8_t *buf = (uint8_t *)malloc(bufsize);
    ASSERT_NE(buf, nullptr) << msg;

    int fuzzing = 1000;
    for (int y = 0; y < fuzzing; y += 1) {
        for (int z = 0; z < size; z += 1) {
            buf[z] = random() % 256;
        }

        long long expect = bitcount(buf, size);
        long long ret_scalar = popcountScalar(buf, size);
        ASSERT_EQ(expect, ret_scalar) << msg;
#if HAVE_X86_SIMD
        long long ret_avx2 = popcountAVX2(buf, size);
        ASSERT_EQ(expect, ret_avx2) << msg;
#endif
#if HAVE_ARM_NEON
        long long ret_neon = popcountNEON(buf, size);
        ASSERT_EQ(expect, ret_neon) << msg;
#endif
    }

    free(buf);
}

/* Minimal test fixture */
class BitopsTest : public ::testing::Test {
};

TEST_F(BitopsTest, TestPopcount) {
    /* The AVX2 version divides the array into the following 3 parts.
     *        Part A         Part B       Part C
     * +-----------------+--------------+---------+
     * | 8 * 32bytes * X |  32bytes * Y | Z bytes |
     * +-----------------+--------------+---------+
     */
    /* So we test the following cases */
    test_case("Popcount(Part A)", 8 * 32 * 2);
    test_case("Popcount(Part B)", 32 * 2);
    test_case("Popcount(Part C)", 2);
    test_case("Popcount(Part A + Part B)", 8 * 32 * 7 + 32 * 2);
    test_case("Popcount(Part A + Part C)", 8 * 32 * 11 + 7);
    test_case("Popcount(Part A + Part B + Part C)", 8 * 32 * 3 + 3 * 32 + 5);
    test_case("Popcount(Corner case)", 0);
}

static long long bitpos_ref(const uint8_t *s, unsigned long count, int bit) {
    for (unsigned long i = 0; i < count; i++) {
        uint8_t b = s[i];
        for (int k = 0; k < 8; k++) {
            if (((b >> (7 - k)) & 1) == bit) {
                return (long long)i * 8 + k;
            }
        }
    }
    return bit ? -1 : (long long)count * 8;
}

static void assert_bitpos_match(uint8_t *buf, unsigned long len, int bit, const char *ctx) {
    long long expect = bitpos_ref(buf, len, bit);
    ASSERT_EQ(expect, bitposScalar(buf, len, bit)) << ctx;
    ASSERT_EQ(expect, serverBitpos(buf, len, bit)) << ctx;
#if HAVE_X86_SIMD
    ASSERT_EQ(expect, bitposSSE2(buf, len, bit)) << ctx;
    if (__builtin_cpu_supports("avx2")) {
        ASSERT_EQ(expect, bitposAVX2(buf, len, bit)) << ctx;
    }
#endif
#if HAVE_ARM_NEON
    ASSERT_EQ(expect, bitposNEON(buf, len, bit)) << ctx;
#endif
}

TEST_F(BitopsTest, TestBitposExhaustiveAndAlignment) {
    uint8_t *storage = (uint8_t *)malloc(512 + 128);
    ASSERT_NE(storage, nullptr);

    const unsigned long offsets[] = {1, 7, 15, 16, 31, 32, 33, 63, 64, 127, 128, 129, 255, 256};
    const size_t num_offsets = sizeof(offsets) / sizeof(offsets[0]);

    for (unsigned long len = 0; len <= 512; len++) {
        for (unsigned long align = 0; align < 32; align++) {
            uint8_t *buf = storage + 32 + align;
            memset(buf - 32, 0x55, 32);
            memset(buf + len, 0xAA, 32);

            for (int bit = 0; bit <= 1; bit++) {
                uint8_t fill = bit ? 0x00 : 0xFF;
                uint8_t msb_match = bit ? 0x80 : 0x7F;
                uint8_t lsb_match = bit ? 0x01 : 0xFE;

                memset(buf, fill, len);
                assert_bitpos_match(buf, len, bit, "not-found");

                if (len > 0) {
                    buf[0] = msb_match;
                    assert_bitpos_match(buf, len, bit, "first-msb");
                    buf[0] = fill;

                    buf[len - 1] = lsb_match;
                    assert_bitpos_match(buf, len, bit, "last-lsb");
                    buf[len - 1] = fill;

                    unsigned long mid = len / 2;
                    buf[mid] = (uint8_t)(fill ^ (1u << (mid & 7)));
                    assert_bitpos_match(buf, len, bit, "mid");
                    buf[mid] = fill;

                    for (size_t oi = 0; oi < num_offsets; oi++) {
                        unsigned long idx = offsets[oi];
                        if (idx < len) {
                            buf[idx] = (uint8_t)(fill ^ (1u << (idx & 7)));
                            assert_bitpos_match(buf, len, bit, "boundary");
                            buf[idx] = fill;
                        }
                    }
                }
            }
        }
    }

    free(storage);
}

TEST_F(BitopsTest, TestBitposRandomized) {
    uint8_t *storage = (uint8_t *)malloc(4096 + 64);
    ASSERT_NE(storage, nullptr);

    for (int trial = 0; trial < 2000; trial++) {
        unsigned long len = (unsigned long)(random() % 4097);
        unsigned long align = (unsigned long)(random() % 32);
        uint8_t *buf = storage + align;
        for (unsigned long i = 0; i < len; i++) {
            buf[i] = (uint8_t)(random() & 0xFF);
        }
        assert_bitpos_match(buf, len, 0, "random-0");
        assert_bitpos_match(buf, len, 1, "random-1");
    }

    free(storage);
}
