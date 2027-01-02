/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

extern "C" {
#include "crc64.h"
#include "server.h"
}

static int parseHeader(const char *line, aofHeader *hdr) {
    const char *err = NULL;
    return aofParseHeader(line, strlen(line), hdr, &err);
}

TEST(AofHeaderTest, ParsesHeader) {
    aofHeader hdr;
    ASSERT_EQ(parseHeader("#HDR:v1;len:45;checksum:1234;\r\n", &hdr), C_OK);
    ASSERT_EQ(hdr.len, 45);
    ASSERT_EQ(hdr.checksum, 1234u);
    ASSERT_TRUE(hdr.has_checksum);
    ASSERT_EQ(hdr.checksum_start, strlen("#HDR:v1;len:45;checksum:"));
    ASSERT_EQ(hdr.checksum_end, strlen("#HDR:v1;len:45;checksum:1234"));
    ASSERT_FALSE(hdr.has_ts);
}

TEST(AofHeaderTest, ParsesTsField) {
    aofHeader hdr;
    ASSERT_EQ(parseHeader("#HDR:v1;len:45;ts:1700000000;checksum:9;\r\n", &hdr), C_OK);
    ASSERT_TRUE(hdr.has_ts);
    ASSERT_EQ(hdr.ts, 1700000000LL);
    ASSERT_EQ(hdr.checksum, 9u);

    ASSERT_EQ(parseHeader("#HDR:v1;len:0;ts:0;\r\n", &hdr), C_OK);
    ASSERT_TRUE(hdr.has_ts);
    ASSERT_EQ(hdr.ts, 0LL);
    ASSERT_FALSE(hdr.has_checksum);
}

TEST(AofHeaderTest, ParsesFullRangeChecksum) {
    aofHeader hdr;
    ASSERT_EQ(parseHeader("#HDR:v1;len:0;checksum:18446744073709551615;\r\n", &hdr), C_OK);
    ASSERT_EQ(hdr.len, 0);
    ASSERT_EQ(hdr.checksum, UINT64_MAX);
}

TEST(AofHeaderTest, IgnoresUnknownFields) {
    aofHeader hdr;
    ASSERT_EQ(parseHeader("#HDR:v1;len:45;foo:abc;bar:7;maxlen:5;checksum:9;\r\n", &hdr), C_OK);
    ASSERT_EQ(hdr.len, 45);
    ASSERT_EQ(hdr.checksum, 9u);
}

TEST(AofHeaderTest, ParsesFieldsInAnyOrder) {
    aofHeader hdr;
    ASSERT_EQ(parseHeader("#HDR:v1;foo:1;checksum:9;bar:2;len:45;\r\n", &hdr), C_OK);
    ASSERT_EQ(hdr.len, 45);
    ASSERT_EQ(hdr.checksum, 9u);
}

TEST(AofHeaderTest, ParsesTsFieldInAnyOrder) {
    aofHeader hdr;
    ASSERT_EQ(parseHeader("#HDR:v1;ts:9223372036854775807;checksum:9;len:0;\r\n", &hdr), C_OK);
    ASSERT_EQ(hdr.len, 0);
    ASSERT_EQ(hdr.checksum, 9u);
    ASSERT_TRUE(hdr.has_ts);
    ASSERT_EQ(hdr.ts, 9223372036854775807LL);
}

TEST(AofHeaderTest, ChecksumsHeaderWithoutItsValue) {
    crc64_init();
    const char *line = "#HDR:v1;len:45;checksum:9;foo:1;\r\n";
    const char *without_value = "#HDR:v1;len:45;checksum:;foo:1;\r\n";
    aofHeader hdr;
    ASSERT_EQ(parseHeader(line, &hdr), C_OK);
    ASSERT_EQ(aofChecksumHeader(7, line, strlen(line), &hdr),
              crc64(7, (const unsigned char *)without_value, strlen(without_value)));
}

TEST(AofHeaderTest, ChecksumIsOptional) {
    aofHeader hdr;
    ASSERT_EQ(parseHeader("#HDR:v1;len:45;ts:7;\r\n", &hdr), C_OK);
    ASSERT_EQ(hdr.len, 45);
    ASSERT_TRUE(hdr.has_ts);
    ASSERT_EQ(hdr.ts, 7LL);
    ASSERT_FALSE(hdr.has_checksum);
}

TEST(AofHeaderTest, RejectsMalformedHeaders) {
    const char *invalid[] = {
        "#HDR:v1;len:45;checksum:1;",                        /* No CRLF. */
        "#HDR:v1;len:45;checksum:1;\n",                      /* No CR. */
        "#HDR:v1;len:45;checksum:1;X\n",                     /* CR replaced, otherwise well-formed. */
        "#HDR:v1;len:45;checksum:1;\rX",                     /* LF replaced, otherwise well-formed. */
        "#HDR:v2;len:45;checksum:1;\r\n",                    /* Unsupported version. */
        "#HDR:v1;checksum:1;\r\n",                           /* No len. */
        "#HDR:v1;len:45;len:46;checksum:1;\r\n",             /* Duplicate len. */
        "#HDR:v1;len:45;checksum:1;checksum:2;\r\n",         /* Duplicate checksum. */
        "#HDR:v1;len:abc;checksum:1;\r\n",                   /* Not a number. */
        "#HDR:v1;len:-1;checksum:1;\r\n",                    /* Negative. */
        "#HDR:v1;len:;checksum:1;\r\n",                      /* Empty. */
        "#HDR:v1;len:99999999999999999999;checksum:1;\r\n",  /* Overflow. */
        "#HDR:v1;len:045;checksum:1;\r\n",                   /* Leading zero. */
        "#HDR:v1;len:45;foo;checksum:1;\r\n",                /* Field without a value. */
        "#HDR:v1;len:45;:1;checksum:1;\r\n",                 /* Field without a key. */
        "#HDR:v1;len:45;checksum:1\r\n",                     /* Unterminated field. */
        "#HDR:v1;len:45;checksum:5abc;\r\n",                 /* Checksum with trailing garbage. */
        "#HDR:v1;len:45;checksum:+5;\r\n",                   /* Checksum with a sign. */
        "#HDR:v1;len:45;checksum:;\r\n",                     /* Empty checksum. */
        "#HDR:v1;len:45;checksum:18446744073709551616;\r\n", /* Checksum overflow. */
        "#HDR:v1;\r\n",                                      /* No fields. */
        "\r\n",                                              /* Only CRLF. */
        "#HDR:v1;len:45;fo o:1;checksum:1;\r\n",             /* Space in a key. */
        "#HDR:v1;len:45;foo:a\tb;checksum:1;\r\n",           /* Control character in a value. */
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        aofHeader hdr;
        ASSERT_EQ(parseHeader(invalid[i], &hdr), C_ERR) << invalid[i];
    }
}

TEST(AofHeaderTest, RejectsMalformedTsField) {
    const char *invalid[] = {
        "#HDR:v1;len:45;ts:-1;\r\n",                  /* Negative. */
        "#HDR:v1;len:45;ts:-0;\r\n",                  /* Negative zero. */
        "#HDR:v1;len:45;ts:00;\r\n",                  /* Leading zero on zero. */
        "#HDR:v1;len:45;ts:07;\r\n",                  /* Leading zero. */
        "#HDR:v1;len:45;ts:+1;\r\n",                  /* Sign. */
        "#HDR:v1;len:45;ts:1x;\r\n",                  /* Trailing garbage. */
        "#HDR:v1;len:45;ts:;\r\n",                    /* Empty. */
        "#HDR:v1;len:45;ts:9223372036854775808;\r\n", /* Overflow. */
        "#HDR:v1;len:45;ts:1;ts:2;\r\n",              /* Duplicate ts. */
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        aofHeader hdr;
        ASSERT_EQ(parseHeader(invalid[i], &hdr), C_ERR) << invalid[i];
    }
}

TEST(AofHeaderTest, ParsesUint64) {
    uint64_t v;
    ASSERT_EQ(aofParseUint64("0", 1, &v), 1);
    ASSERT_EQ(v, 0u);
    ASSERT_EQ(aofParseUint64("18446744073709551615", 20, &v), 1);
    ASSERT_EQ(v, UINT64_MAX);
    /* Only the given length is parsed. */
    ASSERT_EQ(aofParseUint64("12;", 2, &v), 1);
    ASSERT_EQ(v, 12u);
    ASSERT_EQ(aofParseUint64("", 0, &v), 0);
    ASSERT_EQ(aofParseUint64("18446744073709551616", 20, &v), 0);
    ASSERT_EQ(aofParseUint64("-1", 2, &v), 0);
    ASSERT_EQ(aofParseUint64(" 1", 2, &v), 0);
}

/* Builds a block the way flushAppendOnlyFile() does, then parses and verifies it. */
TEST(AofHeaderTest, VerifiesABlockBuiltLikeTheWriter) {
    crc64_init();
    const char *payload = "*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$1\r\nv\r\n";
    uint64_t seed = 12345;
    char prefix[64], line[128];
    snprintf(prefix, sizeof(prefix), "#HDR:v1;len:%zu;checksum:", strlen(payload));
    uint64_t checksum = crc64(seed, (unsigned char *)prefix, strlen(prefix));
    checksum = crc64(checksum, (unsigned char *)";\r\n", 3);
    checksum = crc64(checksum, (unsigned char *)payload, strlen(payload));
    snprintf(line, sizeof(line), "%s%llu;\r\n", prefix, (unsigned long long)checksum);

    aofHeader hdr;
    ASSERT_EQ(parseHeader(line, &hdr), C_OK);
    ASSERT_EQ(hdr.len, (long long)strlen(payload));
    ASSERT_EQ(hdr.checksum, checksum);

    FILE *fp = tmpfile();
    ASSERT_NE(fp, nullptr);
    fputs(payload, fp);
    rewind(fp);
    uint64_t computed = aofChecksumHeader(seed, line, strlen(line), &hdr);
    ASSERT_EQ(aofChecksumBlock(fp, hdr.len, NULL, &computed), C_OK);
    ASSERT_EQ(computed, hdr.checksum);

    /* Same with ts field before checksum. */
    char ts_prefix[128], ts_line[192];
    snprintf(ts_prefix, sizeof(ts_prefix), "#HDR:v1;len:%zu;ts:1700000000;checksum:", strlen(payload));
    uint64_t ts_checksum = crc64(seed, (unsigned char *)ts_prefix, strlen(ts_prefix));
    ts_checksum = crc64(ts_checksum, (unsigned char *)";\r\n", 3);
    ts_checksum = crc64(ts_checksum, (unsigned char *)payload, strlen(payload));
    snprintf(ts_line, sizeof(ts_line), "%s%llu;\r\n", ts_prefix, (unsigned long long)ts_checksum);

    ASSERT_EQ(parseHeader(ts_line, &hdr), C_OK);
    ASSERT_TRUE(hdr.has_ts);
    ASSERT_EQ(hdr.ts, 1700000000LL);
    ASSERT_EQ(hdr.checksum, ts_checksum);

    rewind(fp);
    computed = aofChecksumHeader(seed, ts_line, strlen(ts_line), &hdr);
    ASSERT_EQ(aofChecksumBlock(fp, hdr.len, NULL, &computed), C_OK);
    ASSERT_EQ(computed, hdr.checksum);
    fclose(fp);
}

TEST(AofHeaderTest, ChecksumBlock) {
    crc64_init();
    FILE *fp = tmpfile();
    ASSERT_NE(fp, nullptr);
    fputs("abcdef", fp);

    /* An empty block leaves the checksum unchanged. */
    rewind(fp);
    uint64_t crc = 7;
    ASSERT_EQ(aofChecksumBlock(fp, 0, NULL, &crc), C_OK);
    ASSERT_EQ(crc, 7u);
    char empty[1];
    ASSERT_EQ(aofChecksumBlock(fp, 0, empty, &crc), C_OK);
    ASSERT_EQ(crc, 7u);

    /* Reading in chunks and into a buffer give the same checksum. */
    char buf[16];
    uint64_t crc_chunks = 0, crc_buf = 0;
    rewind(fp);
    ASSERT_EQ(aofChecksumBlock(fp, 6, NULL, &crc_chunks), C_OK);
    rewind(fp);
    ASSERT_EQ(aofChecksumBlock(fp, 6, buf, &crc_buf), C_OK);
    ASSERT_EQ(crc_chunks, crc_buf);
    ASSERT_EQ(crc_chunks, crc64(0, (unsigned char *)"abcdef", 6));
    ASSERT_EQ(memcmp(buf, "abcdef", 6), 0);

    /* A block longer than the rest of the file is a short read. */
    rewind(fp);
    crc = 0;
    ASSERT_EQ(aofChecksumBlock(fp, 7, NULL, &crc), C_ERR);
    rewind(fp);
    ASSERT_EQ(aofChecksumBlock(fp, 7, buf, &crc), C_ERR);
    fclose(fp);
}

/* A write that stops early, e.g. on a full disk, returns how much was written, so
 * that flushAppendOnlyFile() can deal with the partial block. */
TEST(AofHeaderTest, WriteReturnsThePartialCountBeforeAnError) {
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);
    ASSERT_EQ(fcntl(fds[1], F_SETFL, O_NONBLOCK), 0);
    size_t len = 4 * 1024 * 1024; /* More than the pipe holds. */
    char *buf = (char *)zcalloc(len);
    ssize_t n = aofWrite(fds[1], buf, len);
    ASSERT_GT(n, 0);
    ASSERT_LT((size_t)n, len);
    zfree(buf);
    close(fds[0]);
    close(fds[1]);
}

TEST(AofHeaderTest, WritevReturnsTheCountAcrossIovecs) {
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);
    ASSERT_EQ(fcntl(fds[1], F_SETFL, O_NONBLOCK), 0);

    const char *hdr = "#HDR:v1;len:5;checksum:123;\r\n";
    const char *payload = "hello";
    struct iovec iov[2];
    iov[0].iov_base = (void *)hdr;
    iov[0].iov_len = strlen(hdr);
    iov[1].iov_base = (void *)payload;
    iov[1].iov_len = strlen(payload);
    size_t expected = strlen(hdr) + strlen(payload);
    ssize_t n = aofWritev(fds[1], iov, 2);
    EXPECT_EQ(n, (ssize_t)expected);

    char readbuf[64];
    ssize_t r = read(fds[0], readbuf, expected);
    EXPECT_EQ(r, (ssize_t)expected);
    EXPECT_EQ(memcmp(readbuf, hdr, strlen(hdr)), 0);
    EXPECT_EQ(memcmp(readbuf + strlen(hdr), payload, strlen(payload)), 0);

    /* Partial write spanning across iov[0] into a 4 MiB iov[1]. */
    size_t big_len = 4 * 1024 * 1024;
    char *big = (char *)zcalloc(big_len);
    iov[0].iov_base = (void *)hdr;
    iov[0].iov_len = strlen(hdr);
    iov[1].iov_base = big;
    iov[1].iov_len = big_len;
    ssize_t partial = aofWritev(fds[1], iov, 2);
    EXPECT_GT(partial, (ssize_t)strlen(hdr));
    EXPECT_LT((size_t)partial, strlen(hdr) + big_len);

    zfree(big);
    close(fds[0]);
    close(fds[1]);
}

TEST(AofHeaderTest, FormatHeaderChainsChecksumsAndTimestamp) {
    crc64_init();
    const char *p1 = "*3\r\n$3\r\nSET\r\n$2\r\nk1\r\n$2\r\nv1\r\n";
    const char *p2 = "*3\r\n$3\r\nSET\r\n$2\r\nk2\r\n$2\r\nv2\r\n";
    char hdr1[AOF_HDR_BUF_SIZE], hdr2[AOF_HDR_BUF_SIZE];

    /* Neither checksum nor ts: no prefix. */
    aofHeader empty_spec = {};
    EXPECT_EQ(aofFormatHeader(hdr1, sizeof(hdr1), p1, strlen(p1), &empty_spec), 0);

    /* Timestamp only (without checksum): emits #TS:<unixtime>\r\n. */
    aofHeader ts_only_spec = {};
    ts_only_spec.has_ts = 1;
    ts_only_spec.ts = 1700000000;
    int ts_len = aofFormatHeader(hdr1, sizeof(hdr1), p1, strlen(p1), &ts_only_spec);
    ASSERT_EQ(ts_len, (int)strlen("#TS:1700000000\r\n"));
    EXPECT_EQ(memcmp(hdr1, "#TS:1700000000\r\n", (size_t)ts_len), 0);

    /* Block 1: integrity + ts starting from seed 0. */
    aofHeader spec1 = {};
    spec1.has_ts = 1;
    spec1.ts = 1700000000;
    spec1.has_checksum = 1;
    spec1.checksum = 0;
    int len1 = aofFormatHeader(hdr1, sizeof(hdr1), p1, strlen(p1), &spec1);
    ASSERT_GT(len1, 0);
    aofHeader parsed1;
    const char *err = nullptr;
    ASSERT_EQ(aofParseHeader(hdr1, (size_t)len1, &parsed1, &err), C_OK);
    ASSERT_EQ(parsed1.len, (long long)strlen(p1));
    ASSERT_TRUE(parsed1.has_ts);
    ASSERT_EQ(parsed1.ts, 1700000000LL);
    ASSERT_TRUE(parsed1.has_checksum);
    ASSERT_EQ(parsed1.checksum, spec1.checksum);

    FILE *fp = tmpfile();
    ASSERT_NE(fp, nullptr);
    fputs(p1, fp);
    rewind(fp);
    uint64_t check1 = aofChecksumHeader(0, hdr1, (size_t)len1, &parsed1);
    EXPECT_EQ(aofChecksumBlock(fp, parsed1.len, nullptr, &check1), C_OK);
    EXPECT_EQ(check1, spec1.checksum);
    fclose(fp);

    /* Block 2: chained from spec1.checksum, checksum only (no ts). */
    aofHeader spec2 = {};
    spec2.has_checksum = 1;
    spec2.checksum = spec1.checksum;
    int len2 = aofFormatHeader(hdr2, sizeof(hdr2), p2, strlen(p2), &spec2);
    ASSERT_GT(len2, 0);
    aofHeader parsed2;
    ASSERT_EQ(aofParseHeader(hdr2, (size_t)len2, &parsed2, &err), C_OK);
    ASSERT_FALSE(parsed2.has_ts);
    ASSERT_TRUE(parsed2.has_checksum);
    ASSERT_EQ(parsed2.checksum, spec2.checksum);

    fp = tmpfile();
    ASSERT_NE(fp, nullptr);
    fputs(p2, fp);
    rewind(fp);
    uint64_t check2 = aofChecksumHeader(spec1.checksum, hdr2, (size_t)len2, &parsed2);
    EXPECT_EQ(aofChecksumBlock(fp, parsed2.len, nullptr, &check2), C_OK);
    EXPECT_EQ(check2, spec2.checksum);
    fclose(fp);

    /* Integrity-only with a 0-byte payload. */
    char hdr3[AOF_HDR_BUF_SIZE];
    aofHeader spec3 = {};
    spec3.has_checksum = 1;
    spec3.checksum = spec2.checksum;
    int len3 = aofFormatHeader(hdr3, sizeof(hdr3), "", 0, &spec3);
    ASSERT_GT(len3, 0);
    aofHeader parsed3;
    ASSERT_EQ(aofParseHeader(hdr3, (size_t)len3, &parsed3, &err), C_OK);
    ASSERT_EQ(parsed3.len, 0);
    ASSERT_FALSE(parsed3.has_ts);
    ASSERT_TRUE(parsed3.has_checksum);
    ASSERT_EQ(parsed3.checksum, spec3.checksum);
    ASSERT_EQ(aofChecksumHeader(spec2.checksum, hdr3, (size_t)len3, &parsed3), spec3.checksum);

    /* A payload that is large enough for crc64() to split it and combine the parts. */
    size_t big_len = 128 * 1024;
    char *big = (char *)zmalloc(big_len);
    for (size_t i = 0; i < big_len; i++) big[i] = (char)('a' + (i % 26));
    char hdr4[AOF_HDR_BUF_SIZE];
    aofHeader spec4 = {};
    spec4.has_ts = 1;
    spec4.ts = 1700000001;
    spec4.has_checksum = 1;
    spec4.checksum = spec3.checksum;
    int len4 = aofFormatHeader(hdr4, sizeof(hdr4), big, big_len, &spec4);
    EXPECT_GT(len4, 0);
    aofHeader parsed4;
    if (len4 > 0 && aofParseHeader(hdr4, (size_t)len4, &parsed4, &err) == C_OK) {
        EXPECT_EQ(parsed4.len, (long long)big_len);
        EXPECT_TRUE(parsed4.has_ts);
        EXPECT_EQ(parsed4.ts, 1700000001LL);
        EXPECT_TRUE(parsed4.has_checksum);
        EXPECT_EQ(parsed4.checksum, spec4.checksum);

        fp = tmpfile();
        EXPECT_NE(fp, nullptr);
        if (fp != nullptr) {
            EXPECT_EQ(fwrite(big, 1, big_len, fp), big_len);
            rewind(fp);
            uint64_t check4 = aofChecksumHeader(spec3.checksum, hdr4, (size_t)len4, &parsed4);
            EXPECT_EQ(aofChecksumBlock(fp, parsed4.len, nullptr, &check4), C_OK);
            EXPECT_EQ(check4, spec4.checksum);
            fclose(fp);
        }
    } else {
        ADD_FAILURE() << "failed to format or parse large payload header";
    }
    zfree(big);
}
