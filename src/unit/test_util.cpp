/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

#include <climits>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>

extern "C" {
#include "config.h"
#include "fmacros.h"
#include "util.h"

extern bool valgrind;
}

#if defined(__linux__)
#include <linux/magic.h>
#include <sys/statfs.h>
#endif

class UtilTest : public ::testing::Test {};

TEST_F(UtilTest, TestString2ll) {
    char buf[32];
    long long v;

    /* May not start with +. */
    valkey_strlcpy(buf, "+1", sizeof(buf));
    ASSERT_EQ(string2ll(buf, strlen(buf), &v), 0);

    /* Leading space. */
    valkey_strlcpy(buf, " 1", sizeof(buf));
    ASSERT_EQ(string2ll(buf, strlen(buf), &v), 0);

    /* Trailing space. */
    valkey_strlcpy(buf, "1 ", sizeof(buf));
    ASSERT_EQ(string2ll(buf, strlen(buf), &v), 0);

    /* May not start with 0. */
    valkey_strlcpy(buf, "01", sizeof(buf));
    ASSERT_EQ(string2ll(buf, strlen(buf), &v), 0);

    valkey_strlcpy(buf, "-1", sizeof(buf));
    ASSERT_EQ(string2ll(buf, strlen(buf), &v), 1);
    ASSERT_EQ(v, -1);

    valkey_strlcpy(buf, "0", sizeof(buf));
    ASSERT_EQ(string2ll(buf, strlen(buf), &v), 1);
    ASSERT_EQ(v, 0);

    valkey_strlcpy(buf, "1", sizeof(buf));
    ASSERT_EQ(string2ll(buf, strlen(buf), &v), 1);
    ASSERT_EQ(v, 1);

    valkey_strlcpy(buf, "99", sizeof(buf));
    ASSERT_EQ(string2ll(buf, strlen(buf), &v), 1);
    ASSERT_EQ(v, 99);

    valkey_strlcpy(buf, "-99", sizeof(buf));
    ASSERT_EQ(string2ll(buf, strlen(buf), &v), 1);
    ASSERT_EQ(v, -99);

    valkey_strlcpy(buf, "-9223372036854775808", sizeof(buf));
    ASSERT_EQ(string2ll(buf, strlen(buf), &v), 1);
    ASSERT_EQ(v, LLONG_MIN);

    valkey_strlcpy(buf, "-9223372036854775809", sizeof(buf)); /* overflow */
    ASSERT_EQ(string2ll(buf, strlen(buf), &v), 0);

    valkey_strlcpy(buf, "9223372036854775807", sizeof(buf));
    ASSERT_EQ(string2ll(buf, strlen(buf), &v), 1);
    ASSERT_EQ(v, LLONG_MAX);

    valkey_strlcpy(buf, "9223372036854775808", sizeof(buf)); /* overflow */
    ASSERT_EQ(string2ll(buf, strlen(buf), &v), 0);

    valkey_strlcpy(buf, "18446744073709551615", sizeof(buf)); /* overflow */
    ASSERT_EQ(string2ll(buf, strlen(buf), &v), 0);
}

TEST_F(UtilTest, TestString2l) {
    char buf[32];
    long v;

    /* May not start with +. */
    valkey_strlcpy(buf, "+1", sizeof(buf));
    ASSERT_EQ(string2l(buf, strlen(buf), &v), 0);

    /* May not start with 0. */
    valkey_strlcpy(buf, "01", sizeof(buf));
    ASSERT_EQ(string2l(buf, strlen(buf), &v), 0);

    valkey_strlcpy(buf, "-1", sizeof(buf));
    ASSERT_EQ(string2l(buf, strlen(buf), &v), 1);
    ASSERT_EQ(v, -1);

    valkey_strlcpy(buf, "0", sizeof(buf));
    ASSERT_EQ(string2l(buf, strlen(buf), &v), 1);
    ASSERT_EQ(v, 0);

    valkey_strlcpy(buf, "1", sizeof(buf));
    ASSERT_EQ(string2l(buf, strlen(buf), &v), 1);
    ASSERT_EQ(v, 1);

    valkey_strlcpy(buf, "99", sizeof(buf));
    ASSERT_EQ(string2l(buf, strlen(buf), &v), 1);
    ASSERT_EQ(v, 99);

    valkey_strlcpy(buf, "-99", sizeof(buf));
    ASSERT_EQ(string2l(buf, strlen(buf), &v), 1);
    ASSERT_EQ(v, -99);

#if LONG_MAX != LLONG_MAX
    valkey_strlcpy(buf, "-2147483648", sizeof(buf));
    ASSERT_EQ(string2l(buf, strlen(buf), &v), 1);
    ASSERT_EQ(v, LONG_MIN);

    valkey_strlcpy(buf, "-2147483649", sizeof(buf)); /* overflow */
    ASSERT_EQ(string2l(buf, strlen(buf), &v), 0);

    valkey_strlcpy(buf, "2147483647", sizeof(buf));
    ASSERT_EQ(string2l(buf, strlen(buf), &v), 1);
    ASSERT_EQ(v, LONG_MAX);

    valkey_strlcpy(buf, "2147483648", sizeof(buf)); /* overflow */
    ASSERT_EQ(string2l(buf, strlen(buf), &v), 0);
#endif
}

TEST_F(UtilTest, TestString2ull) {
    char buf[32];
    unsigned long long v;

    valkey_strlcpy(buf, "0", sizeof(buf));
    ASSERT_EQ(string2ull(buf, strlen(buf), &v), 1);
    ASSERT_EQ(v, 0ULL);

    valkey_strlcpy(buf, "9223372036854775807", sizeof(buf));
    ASSERT_EQ(string2ull(buf, strlen(buf), &v), 1);
    ASSERT_EQ(v, (unsigned long long)LLONG_MAX);

    /* Values above LLONG_MAX are handled by the strtoull() fallback. */
    valkey_strlcpy(buf, "9223372036854775808", sizeof(buf));
    ASSERT_EQ(string2ull(buf, strlen(buf), &v), 1);
    ASSERT_EQ(v, (unsigned long long)LLONG_MAX + 1);

    valkey_strlcpy(buf, "18446744073709551615", sizeof(buf));
    ASSERT_EQ(string2ull(buf, strlen(buf), &v), 1);
    ASSERT_EQ(v, ULLONG_MAX);

    valkey_strlcpy(buf, "18446744073709551616", sizeof(buf)); /* overflow */
    ASSERT_EQ(string2ull(buf, strlen(buf), &v), 0);

    /* Negative values are out of range, including those that string2ll()
     * rejects and strtoull() would silently wrap around. */
    valkey_strlcpy(buf, "-1", sizeof(buf));
    ASSERT_EQ(string2ull(buf, strlen(buf), &v), 0);

    valkey_strlcpy(buf, " -1", sizeof(buf));
    ASSERT_EQ(string2ull(buf, strlen(buf), &v), 0);

    valkey_strlcpy(buf, "-9223372036854775809", sizeof(buf));
    ASSERT_EQ(string2ull(buf, strlen(buf), &v), 0);

    valkey_strlcpy(buf, "-18446744073709551615", sizeof(buf));
    ASSERT_EQ(string2ull(buf, strlen(buf), &v), 0);

    valkey_strlcpy(buf, "-18446744073709551616", sizeof(buf));
    ASSERT_EQ(string2ull(buf, strlen(buf), &v), 0);

    /* Negative values that string2ll() rejects for another reason (leading
     * zero, leading whitespace, too long) and the fallback used to wrap. */
    valkey_strlcpy(buf, "-01", sizeof(buf));
    ASSERT_EQ(string2ull(buf, strlen(buf), &v), 0);

    valkey_strlcpy(buf, "\t-7", sizeof(buf));
    ASSERT_EQ(string2ull(buf, strlen(buf), &v), 0);

    valkey_strlcpy(buf, "-00000000000000000001", sizeof(buf));
    ASSERT_EQ(string2ull(buf, strlen(buf), &v), 0);

    /* The strtoull() fallback keeps accepting a leading '+', leading
     * whitespace and leading zeros. */
    valkey_strlcpy(buf, "+5", sizeof(buf));
    ASSERT_EQ(string2ull(buf, strlen(buf), &v), 1);
    ASSERT_EQ(v, 5ULL);

    valkey_strlcpy(buf, " 5", sizeof(buf));
    ASSERT_EQ(string2ull(buf, strlen(buf), &v), 1);
    ASSERT_EQ(v, 5ULL);

    valkey_strlcpy(buf, "05", sizeof(buf));
    ASSERT_EQ(string2ull(buf, strlen(buf), &v), 1);
    ASSERT_EQ(v, 5ULL);

    /* Bytes after an embedded NUL are part of the input. */
    ASSERT_EQ(string2ull("5\0-", 3, &v), 0);
    ASSERT_EQ(string2ull("05\0", 3, &v), 0);

    /* Upstream (#5492) cases not covered above. */
    valkey_strlcpy(buf, " -18446744073709551615", sizeof(buf));
    ASSERT_EQ(string2ull(buf, strlen(buf), &v), 0);

    valkey_strlcpy(buf, "+18446744073709551615", sizeof(buf));
    ASSERT_EQ(string2ull(buf, strlen(buf), &v), 1);
    ASSERT_EQ(v, ULLONG_MAX);
}

TEST_F(UtilTest, TestString2ullBase16AsyncSignalSafe) {
    char buf[32];
    unsigned long long value;

    valkey_strlcpy(buf, "0000010000000000", sizeof(buf));
    ASSERT_EQ(string2ull_base16_async_signal_safe(buf, strlen(buf), &value), 1);
    ASSERT_EQ(value, 1ULL << 40);

    valkey_strlcpy(buf, "ffffffffffffffff", sizeof(buf));
    ASSERT_EQ(string2ull_base16_async_signal_safe(buf, strlen(buf), &value), 1);
    ASSERT_EQ(value, ULLONG_MAX);

    valkey_strlcpy(buf, "10000000000000000", sizeof(buf));
    ASSERT_EQ(string2ull_base16_async_signal_safe(buf, strlen(buf), &value), -1);
}

TEST_F(UtilTest, TestLl2string) {
    char buf[32];
    long long v;
    int sz;

    v = 0;
    sz = ll2string(buf, sizeof buf, v);
    ASSERT_EQ(sz, 1);
    ASSERT_TRUE(!strcmp(buf, "0"));

    v = -1;
    sz = ll2string(buf, sizeof buf, v);
    ASSERT_EQ(sz, 2);
    ASSERT_TRUE(!strcmp(buf, "-1"));

    v = 99;
    sz = ll2string(buf, sizeof buf, v);
    ASSERT_EQ(sz, 2);
    ASSERT_TRUE(!strcmp(buf, "99"));

    v = -99;
    sz = ll2string(buf, sizeof buf, v);
    ASSERT_EQ(sz, 3);
    ASSERT_TRUE(!strcmp(buf, "-99"));

    v = -2147483648;
    sz = ll2string(buf, sizeof buf, v);
    ASSERT_EQ(sz, 11);
    ASSERT_TRUE(!strcmp(buf, "-2147483648"));

    v = LLONG_MIN;
    sz = ll2string(buf, sizeof buf, v);
    ASSERT_EQ(sz, 20);
    ASSERT_TRUE(!strcmp(buf, "-9223372036854775808"));

    v = LLONG_MAX;
    sz = ll2string(buf, sizeof buf, v);
    ASSERT_EQ(sz, 19);
    ASSERT_TRUE(!strcmp(buf, "9223372036854775807"));
}

TEST_F(UtilTest, TestLd2string) {
    char buf[32];
    long double v;
    int sz;

    v = 0.0L / 0.0L;
    sz = ld2string(buf, sizeof(buf), v, LD_STR_AUTO);
    ASSERT_EQ(sz, 3);
    ASSERT_TRUE(!strcmp(buf, "nan"));
}

TEST_F(UtilTest, TestFixedpointD2string) {
    char buf[32];
    double v;
    int sz;

    v = 0.0;
    sz = fixedpoint_d2string(buf, sizeof buf, v, 4);
    ASSERT_EQ(sz, 6);
    ASSERT_TRUE(!strcmp(buf, "0.0000"));

    sz = fixedpoint_d2string(buf, sizeof buf, v, 1);
    ASSERT_EQ(sz, 3);
    ASSERT_TRUE(!strcmp(buf, "0.0"));

    /* set junk in buffer */
    memset(buf, 'A', 32);
    v = 0.0001;
    sz = fixedpoint_d2string(buf, sizeof buf, v, 4);
    ASSERT_EQ(sz, 6);
    ASSERT_EQ(buf[sz], '\0');
    ASSERT_TRUE(!strcmp(buf, "0.0001"));

    /* set junk in buffer */
    memset(buf, 'A', 32);
    v = 6.0642951598391699e-05;
    sz = fixedpoint_d2string(buf, sizeof buf, v, 4);
    ASSERT_EQ(sz, 6);
    ASSERT_EQ(buf[sz], '\0');
    ASSERT_TRUE(!strcmp(buf, "0.0001"));

    v = 0.01;
    sz = fixedpoint_d2string(buf, sizeof buf, v, 4);
    ASSERT_EQ(sz, 6);
    ASSERT_TRUE(!strcmp(buf, "0.0100"));

    sz = fixedpoint_d2string(buf, sizeof buf, v, 1);
    ASSERT_EQ(sz, 3);
    ASSERT_TRUE(!strcmp(buf, "0.0"));

    v = -0.01;
    sz = fixedpoint_d2string(buf, sizeof buf, v, 4);
    ASSERT_EQ(sz, 7);
    ASSERT_TRUE(!strcmp(buf, "-0.0100"));

    v = -0.1;
    sz = fixedpoint_d2string(buf, sizeof buf, v, 1);
    ASSERT_EQ(sz, 4);
    ASSERT_TRUE(!strcmp(buf, "-0.1"));

    v = 0.1;
    sz = fixedpoint_d2string(buf, sizeof buf, v, 1);
    ASSERT_EQ(sz, 3);
    ASSERT_TRUE(!strcmp(buf, "0.1"));

    v = 0.01;
    sz = fixedpoint_d2string(buf, sizeof buf, v, 17);
    ASSERT_EQ(sz, 19);
    ASSERT_TRUE(!strcmp(buf, "0.01000000000000000"));

    v = 10.01;
    sz = fixedpoint_d2string(buf, sizeof buf, v, 4);
    ASSERT_EQ(sz, 7);
    ASSERT_TRUE(!strcmp(buf, "10.0100"));

    /* negative tests */
    sz = fixedpoint_d2string(buf, sizeof buf, v, 18);
    ASSERT_EQ(sz, 0);

    sz = fixedpoint_d2string(buf, sizeof buf, v, 0);
    ASSERT_EQ(sz, 0);

    sz = fixedpoint_d2string(buf, 1, v, 1);
    ASSERT_EQ(sz, 0);
}

TEST_F(UtilTest, TestVersion2num) {
    ASSERT_EQ(version2num("7.2.5"), 0x070205);
    ASSERT_EQ(version2num("255.255.255"), 0xffffff);
    ASSERT_EQ(version2num("7.2.256"), -1);
    ASSERT_EQ(version2num("7.2"), -1);
    ASSERT_EQ(version2num("7.2.1.0"), -1);
    ASSERT_EQ(version2num("1.-2.-3"), -1);
    ASSERT_EQ(version2num("1.2.3-rc4"), -1);
    ASSERT_EQ(version2num(""), -1);
}

#if defined(__linux__)
/* Since fadvise and mincore is only supported in specific platforms like
 * Linux, we only verify the fadvise mechanism works in Linux */
static int cache_exist(int fd) {
    unsigned char flag;
    void *m = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) return -1;
    if (mincore(m, 4096, &flag) != 0) {
        munmap(m, 4096);
        return -1;
    }
    munmap(m, 4096);
    /* the least significant bit of the byte will be set if the corresponding
     * page is currently resident in memory */
    return flag & 1;
}
#endif

TEST_F(UtilTest, TestReclaimFilePageCache) {
    /* The test is incompatible with valgrind, skip it. */
    if (valgrind) GTEST_SKIP() << "Skipping test due to incompatibility with valgrind";

#if defined(__linux__)
    struct statfs stats;

    /* fadvise(FADV_DONTNEED) has no effect on memory-backed filesystems */
    if (statfs("/tmp", &stats) == 0) {
        if (stats.f_type == TMPFS_MAGIC) {
            GTEST_SKIP() << "Skipping test because /tmp is tmpfs";
        }
    }

    const char *tmpfile = "/tmp/redis-reclaim-cache-test";
    int fd = open(tmpfile, O_RDWR | O_CREAT, 0644);
    ASSERT_GE(fd, 0);

    /* test write file */
    char buf[4] = "foo";
    ASSERT_GT(write(fd, buf, sizeof(buf)), 0);
    ASSERT_TRUE(cache_exist(fd));
    ASSERT_EQ(valkey_fsync(fd), 0);
    ASSERT_EQ(reclaimFilePageCache(fd, 0, 0), 0);
    ASSERT_TRUE(!cache_exist(fd));

    /* test read file */
    ASSERT_GT(pread(fd, buf, sizeof(buf), 0), 0);
    ASSERT_TRUE(cache_exist(fd));
    ASSERT_EQ(reclaimFilePageCache(fd, 0, 0), 0);
    ASSERT_TRUE(!cache_exist(fd));

    close(fd);
    unlink(tmpfile);
#else
    GTEST_SKIP() << "Test only supported on Linux";
#endif
}

TEST_F(UtilTest, TestWritePointerWithPadding) {
    unsigned char buf[8];
    static int dummy;
    void *ptr = &dummy;
    size_t ptr_size = sizeof(ptr);

    /* Write the pointer and pad to 8 bytes */
    writePointerWithPadding(buf, ptr);

    /* The first ptr_size bytes must match the raw pointer bytes */
    unsigned char expected[sizeof(ptr)];
    memcpy(expected, &ptr, ptr_size);
    ASSERT_EQ(memcmp(buf, expected, ptr_size), 0);

    /* The remaining bytes (if any) must be zero */
    for (size_t i = ptr_size; i < sizeof(buf); i++) {
        ASSERT_EQ(buf[i], 0u);
    }
}

/* getSecureRandomHexChars() must emit only [0-9a-f] and must not write past
 * len. The charset is the documented contract, so it is an oracle independent
 * of whichever generator backs the call. */
TEST_F(UtilTest, TestSecureRandomHexCharsCharset) {
    char buf[128];
    const size_t len = sizeof(buf) - 1;

    buf[len] = '#'; /* Canary. */
    ASSERT_EQ(getSecureRandomHexChars(buf, len), 1);

    for (size_t i = 0; i < len; i++) {
        ASSERT_TRUE((buf[i] >= '0' && buf[i] <= '9') || (buf[i] >= 'a' && buf[i] <= 'f'))
            << "byte " << i << " outside the documented charset";
    }
    ASSERT_EQ(buf[len], '#') << "wrote past len";
}

/* Every byte position must actually be written. Prefill with a canary and draw
 * repeatedly: a position left untouched keeps the canary in every draw, which
 * catches a partial fill or a chunking loop that stops short. A working CSPRNG
 * leaves a given position equal to the canary in all 24 draws with probability
 * 2^-192, so a false failure is not a practical concern.
 *
 * A plain memcmp against the canary buffer would not catch this: memcmp stops
 * at the first difference, so a half-filled buffer still compares unequal. */
TEST_F(UtilTest, TestSecureRandomBytesFillsEveryPosition) {
    const size_t kLen = 64;
    const unsigned char kCanary = 0xA5;
    const int kDraws = 24;
    unsigned char probe[kLen + 1];
    bool differed[kLen] = {false};

    for (int draw = 0; draw < kDraws; draw++) {
        memset(probe, kCanary, sizeof(probe));
        ASSERT_EQ(getSecureRandomBytes(probe, kLen), 1);
        ASSERT_EQ(probe[kLen], kCanary) << "wrote past len";
        for (size_t i = 0; i < kLen; i++) {
            if (probe[i] != kCanary) differed[i] = true;
        }
    }

    for (size_t i = 0; i < kLen; i++) {
        ASSERT_TRUE(differed[i]) << "byte " << i << " was never written in " << kDraws << " draws";
    }
}

TEST_F(UtilTest, TestGlobPatternMatch) {
    struct {
        const char *pat;
        const char *str;
        int match;
    } cases[] = {
        /* Literal. */
        {"", "", 1},
        {"", "a", 0},
        {"abc", "abc", 1},
        {"abc", "abcd", 0},
        {"abc", "ab", 0},
        /* Stars never match the empty string. */
        {"*", "", 0},
        {"***", "", 0},
        {"***", "a", 1},
        /* Prefix. */
        {"user:*", "user:", 1},
        {"user:*", "user:1000", 1},
        {"user:*", "users:1000", 0},
        {"user:*", "use", 0},
        /* Suffix. */
        {"*:name", ":name", 1},
        {"*:name", "user:1000:name", 1},
        {"*:name", "user:1000:email", 0},
        /* Prefix and suffix must not overlap. */
        {"ab*bc", "abc", 0},
        {"ab*bc", "abbc", 1},
        {"ab*bc", "abXYZbc", 1},
        /* Literals between stars. */
        {"user:*:name:*", "user::name:", 1},
        {"user:*:name:*", "user:name:", 0},
        {"user:*:name:*", "user:1000:name:first", 1},
        {"*aba*bab*", "ababa", 0},
        {"*aba*bab*", "ababab", 1},
        {"*ab*ab", "abab", 1},
        {"*ab*ab", "aab", 0},
        {"a*b*c*d*e*f*g*h*i*j*k", "abcdefghijk", 1},
        {"a*b*c*d*e*f*g*h*i*j*k", "abcdefghijk?", 0},
        /* A partial occurrence must not hide a later full one. */
        {"*aab*", "aaab", 1},
        /* Other special chars after a literal prefix. */
        {"key:1??", "key:123", 1},
        {"key:1??", "key:12", 0},
        {"key:[0-9]*", "key:5", 1},
        {"key:[0-9]*", "key:x", 0},
        {"key:[0-9]*", "key:", 0},
        {"a\\*b*", "a*bc", 1},
        {"a\\*b*", "aXbc", 0},
        {"trailing\\", "trailing\\", 1},
    };
    globPattern g;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const char *pat = cases[i].pat;
        const char *str = cases[i].str;
        globPatternInit(&g, pat, strlen(pat));
        EXPECT_EQ(globPatternMatch(&g, str, strlen(str)), cases[i].match)
            << "pattern '" << pat << "' string '" << str << "'";
    }

    /* Binary safe. */
    globPatternInit(&g, "a\0b", 3);
    EXPECT_EQ(globPatternMatch(&g, "a\0b", 3), 1);
    EXPECT_EQ(globPatternMatch(&g, "a\0c", 3), 0);
    EXPECT_EQ(globPatternMatch(&g, "a", 1), 0);
    globPatternInit(&g, "a*\0b*c", 6);
    EXPECT_EQ(globPatternMatch(&g, "ax\0byc", 6), 1);
    EXPECT_EQ(globPatternMatch(&g, "ax\0zyc", 6), 0);
}

/* globPatternMatch() must agree with stringmatchlen() on every input,
 * including its quirks with unclosed brackets and trailing escapes. */
TEST_F(UtilTest, TestGlobPatternMatchesStringmatchlen) {
    /* Repeat literals and stars to make matches common. */
    const char pat_chars[] = "aabb***?[]^-\\";
    const char str_chars[] = "aaaabbbb*?[]^-\\";
    char pat[25];
    char str[33];
    for (int iter = 0; iter < 50000; iter++) {
        size_t plen = rand() % sizeof(pat);
        for (size_t j = 0; j < plen; j++) pat[j] = pat_chars[rand() % strlen(pat_chars)];
        pat[plen] = '\0';
        globPattern g;
        globPatternInit(&g, pat, plen);
        for (int s = 0; s < 4; s++) {
            size_t slen = rand() % sizeof(str);
            for (size_t j = 0; j < slen; j++) str[j] = str_chars[rand() % strlen(str_chars)];
            str[slen] = '\0';
            ASSERT_EQ(globPatternMatch(&g, str, slen), stringmatchlen(pat, plen, str, slen, 0))
                << "pattern '" << pat << "' string '" << str << "'";
        }
    }

    /* stringmatchlen() stops matching past 1000 nested stars. */
    char stars[2 * 1001];
    char as[1001];
    for (int i = 0; i < 1001; i++) {
        stars[2 * i] = '*';
        stars[2 * i + 1] = 'a';
        as[i] = 'a';
    }
    globPattern g;
    globPatternInit(&g, stars, 2 * 1000);
    EXPECT_EQ(globPatternMatch(&g, as, 1000), 1);
    EXPECT_EQ(stringmatchlen(stars, 2 * 1000, as, 1000, 0), 1);
    globPatternInit(&g, stars, 2 * 1001);
    EXPECT_EQ(globPatternMatch(&g, as, 1001), 0);
    EXPECT_EQ(stringmatchlen(stars, 2 * 1001, as, 1001, 0), 0);

    /* A literal followed by more than 1000 stars matches the literal itself. */
    char lit_stars[1 + 1001 + 1];
    memset(lit_stars, '*', sizeof(lit_stars));
    lit_stars[0] = 'a';
    lit_stars[sizeof(lit_stars) - 1] = '\0';
    globPatternInit(&g, lit_stars, 1 + 1001);
    EXPECT_EQ(globPatternMatch(&g, "a", 1), 1);
    EXPECT_EQ(stringmatchlen(lit_stars, 1 + 1001, "a", 1, 0), 1);
}
