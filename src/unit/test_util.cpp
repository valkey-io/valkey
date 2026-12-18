/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

#include <climits>
#include <cstdarg>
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

/* Formats with both snprintf() and snprintf_async_signal_safe() and checks they agree. */
#define ASSERT_ASYNC_FORMAT_MATCHES(...)                                                  \
    do {                                                                                  \
        char expected[256];                                                               \
        char actual[256];                                                                 \
        int expected_len = snprintf(expected, sizeof(expected), __VA_ARGS__);             \
        int actual_len = snprintf_async_signal_safe(actual, sizeof(actual), __VA_ARGS__); \
        ASSERT_STREQ(expected, actual);                                                   \
        ASSERT_EQ(expected_len, actual_len);                                              \
    } while (0)

/* Calls the formatter without compile-time format checks, to test formats the
 * compiler would reject. */
static int formatUnchecked(char *buf, size_t len, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int ret = vsnprintf_async_signal_safe(buf, len, fmt, ap);
    va_end(ap);
    return ret;
}

TEST_F(UtilTest, TestSnprintfAsyncSignalSafe) {
    int x;

    ASSERT_ASYNC_FORMAT_MATCHES("%d %d %d %d %d", 0, 42, -42, INT_MAX, INT_MIN);
    ASSERT_ASYNC_FORMAT_MATCHES("%u %u", 0u, UINT_MAX);
    ASSERT_ASYNC_FORMAT_MATCHES("%ld %ld %lu", LONG_MAX, LONG_MIN, ULONG_MAX);
    ASSERT_ASYNC_FORMAT_MATCHES("%lld %lld %llu", LLONG_MAX, LLONG_MIN, ULLONG_MAX);
    ASSERT_ASYNC_FORMAT_MATCHES("%zu %zu", (size_t)0, SIZE_MAX);
    ASSERT_ASYNC_FORMAT_MATCHES("%x %x %lx %llx", 0xdeadbeefu, UINT_MAX, ULONG_MAX, ULLONG_MAX);
    /* Zero-padded and space-padded widths, as used for registers and stack content. */
    ASSERT_ASYNC_FORMAT_MATCHES("[%016lx] [%08lx] [%04lx]", 0xabcUL, 0x12345678UL, 0xdeadbeefUL);
    ASSERT_ASYNC_FORMAT_MATCHES("[%04ld] [%04ld] [%5d] [%03u]", 7L, -7L, 42, 5u);
    ASSERT_ASYNC_FORMAT_MATCHES("%p %p", (void *)&x, (void *)0x1);
    ASSERT_ASYNC_FORMAT_MATCHES("[%s] [%s]", "abc", "");
}

TEST_F(UtilTest, TestSnprintfAsyncSignalSafeUnsupported) {
    char buf[64];

    /* Unsupported conversions are copied verbatim, with no further arguments read. */
    ASSERT_EQ(formatUnchecked(buf, sizeof(buf), "%d %f %s %d", 1, 2.5, "unread", 3), 10);
    ASSERT_STREQ(buf, "1 %f %s %d");
    formatUnchecked(buf, sizeof(buf), "%d %c", 1, 'c');
    ASSERT_STREQ(buf, "1 %c");
    formatUnchecked(buf, sizeof(buf), "%d %ls", 1, (wchar_t *)NULL);
    ASSERT_STREQ(buf, "1 %ls");
    formatUnchecked(buf, sizeof(buf), "%d %10s", 1, "unread");
    ASSERT_STREQ(buf, "1 %10s");
    formatUnchecked(buf, sizeof(buf), "trailing %");
    ASSERT_STREQ(buf, "trailing %");

    formatUnchecked(buf, sizeof(buf), "%s %p", (char *)NULL, (void *)NULL);
    ASSERT_STREQ(buf, "(null) 0x0");
}

TEST_F(UtilTest, TestSnprintfAsyncSignalSafeTruncation) {
    char buf[8];

    memset(buf, 'x', sizeof(buf));
    ASSERT_EQ(snprintf_async_signal_safe(buf, 5, "hello world"), 4);
    ASSERT_STREQ(buf, "hell");
    ASSERT_EQ(buf[5], 'x');

    ASSERT_EQ(snprintf_async_signal_safe(buf, sizeof(buf), "%d", INT_MIN), 7);
    ASSERT_STREQ(buf, "-214748");

    /* A huge width stops at the end of the buffer. */
    ASSERT_EQ(snprintf_async_signal_safe(buf, sizeof(buf), "%0999999999d", 1), 7);
    ASSERT_STREQ(buf, "0000000");

    buf[0] = 'x';
    ASSERT_EQ(snprintf_async_signal_safe(buf, 0, "hello"), 0);
    ASSERT_EQ(buf[0], 'x');
    ASSERT_EQ(snprintf_async_signal_safe(buf, 1, "hello"), 0);
    ASSERT_STREQ(buf, "");
}
