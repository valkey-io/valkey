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

#define TEST_REPLID "0123456789abcdef0123456789abcdef01234567"

TEST(AofHeaderTest, ParsesHeader) {
    aofHeader hdr;
    ASSERT_EQ(parseHeader("#HDR:v1;len:45;checksum:1234;\r\n", &hdr), C_OK);
    ASSERT_EQ(hdr.len, 45);
    ASSERT_EQ(hdr.checksum, 1234u);
    ASSERT_TRUE(hdr.has_checksum);
    ASSERT_EQ(hdr.checksum_start, strlen("#HDR:v1;len:45;checksum:"));
    ASSERT_EQ(hdr.checksum_end, strlen("#HDR:v1;len:45;checksum:1234"));
    ASSERT_FALSE(hdr.has_replid);
    ASSERT_FALSE(hdr.has_reploff);
}

TEST(AofHeaderTest, ParsesReplicationFields) {
    aofHeader hdr;
    ASSERT_EQ(parseHeader("#HDR:v1;len:45;replid:" TEST_REPLID ";reploff:100500;checksum:9;\r\n", &hdr), C_OK);
    ASSERT_TRUE(hdr.has_replid);
    ASSERT_STREQ(hdr.replid, TEST_REPLID);
    ASSERT_TRUE(hdr.has_reploff);
    ASSERT_EQ(hdr.reploff, 100500);
    ASSERT_EQ(hdr.checksum, 9u);

    /* The replication ID is only recorded when it changes. */
    ASSERT_EQ(parseHeader("#HDR:v1;len:0;reploff:0;\r\n", &hdr), C_OK);
    ASSERT_FALSE(hdr.has_replid);
    ASSERT_TRUE(hdr.has_reploff);
    ASSERT_EQ(hdr.reploff, 0);

    /* A replication ID without an offset. */
    ASSERT_EQ(parseHeader("#HDR:v1;len:0;replid:" TEST_REPLID ";\r\n", &hdr), C_OK);
    ASSERT_TRUE(hdr.has_replid);
    ASSERT_STREQ(hdr.replid, TEST_REPLID);
    ASSERT_FALSE(hdr.has_reploff);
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

TEST(AofHeaderTest, ParsesReplicationFieldsInAnyOrder) {
    aofHeader hdr;
    ASSERT_EQ(parseHeader("#HDR:v1;reploff:9223372036854775807;checksum:9;replid:" TEST_REPLID ";len:0;\r\n", &hdr),
              C_OK);
    ASSERT_EQ(hdr.len, 0);
    ASSERT_EQ(hdr.checksum, 9u);
    ASSERT_STREQ(hdr.replid, TEST_REPLID);
    ASSERT_EQ(hdr.reploff, 9223372036854775807LL);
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
    ASSERT_EQ(parseHeader("#HDR:v1;len:45;reploff:7;\r\n", &hdr), C_OK);
    ASSERT_EQ(hdr.len, 45);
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

TEST(AofHeaderTest, RejectsMalformedReplicationFields) {
    const char *invalid[] = {
        "#HDR:v1;len:45;reploff:-1;\r\n",                                               /* Negative. */
        "#HDR:v1;len:45;reploff:-0;\r\n",                                               /* Negative zero. */
        "#HDR:v1;len:45;reploff:00;\r\n",                                               /* Leading zero on zero. */
        "#HDR:v1;len:45;reploff:07;\r\n",                                               /* Leading zero. */
        "#HDR:v1;len:45;reploff:+1;\r\n",                                               /* Sign. */
        "#HDR:v1;len:45;reploff:1x;\r\n",                                               /* Trailing garbage. */
        "#HDR:v1;len:45;reploff:;\r\n",                                                 /* Empty. */
        "#HDR:v1;len:45;reploff:9223372036854775808;\r\n",                              /* Overflow. */
        "#HDR:v1;len:45;reploff:1;reploff:2;\r\n",                                      /* Duplicate reploff. */
        "#HDR:v1;len:45;replid:abc;reploff:1;\r\n",                                     /* Not 40 characters. */
        "#HDR:v1;len:45;replid:0123456789abcdef0123456789abcdef0123456;reploff:1;\r\n", /* 39 characters. */
        "#HDR:v1;len:45;replid:" TEST_REPLID "8;reploff:1;\r\n",                        /* 41 characters. */
        "#HDR:v1;len:45;replid:;reploff:1;\r\n",                                        /* Empty replid. */
        "#HDR:v1;len:45;replid:" TEST_REPLID ";replid:" TEST_REPLID ";reploff:1;\r\n",  /* Duplicate replid. */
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

    /* Same with replication fields before checksum. */
    char repl_prefix[128], repl_line[192];
    snprintf(repl_prefix, sizeof(repl_prefix), "#HDR:v1;len:%zu;replid:%s;reploff:100500;checksum:",
             strlen(payload), TEST_REPLID);
    uint64_t repl_checksum = crc64(seed, (unsigned char *)repl_prefix, strlen(repl_prefix));
    repl_checksum = crc64(repl_checksum, (unsigned char *)";\r\n", 3);
    repl_checksum = crc64(repl_checksum, (unsigned char *)payload, strlen(payload));
    snprintf(repl_line, sizeof(repl_line), "%s%llu;\r\n", repl_prefix, (unsigned long long)repl_checksum);

    ASSERT_EQ(parseHeader(repl_line, &hdr), C_OK);
    ASSERT_TRUE(hdr.has_replid);
    ASSERT_STREQ(hdr.replid, TEST_REPLID);
    ASSERT_TRUE(hdr.has_reploff);
    ASSERT_EQ(hdr.reploff, 100500);
    ASSERT_EQ(hdr.checksum, repl_checksum);

    rewind(fp);
    computed = aofChecksumHeader(seed, repl_line, strlen(repl_line), &hdr);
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

extern "C" ssize_t aofWrite(int fd, const char *buf, size_t len);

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

TEST(AofHeaderTest, FormatHeaderRawChainsChecksumsAndReplFields) {
    crc64_init();
    const char *p1 = "*3\r\n$3\r\nSET\r\n$2\r\nk1\r\n$2\r\nv1\r\n";
    const char *p2 = "*3\r\n$3\r\nSET\r\n$2\r\nk2\r\n$2\r\nv2\r\n";
    char hdr1[256], hdr2[256];
    uint64_t crc1 = 0, crc2 = 0;

    /* Block 1: integrity + replid + reploff starting from seed 0. */
    int len1 = aofFormatHeaderRaw(hdr1, sizeof(hdr1), p1, strlen(p1), 1, TEST_REPLID, 128, 1, 0, &crc1);
    ASSERT_GT(len1, 0);
    aofHeader parsed1;
    const char *err = NULL;
    ASSERT_EQ(aofParseHeader(hdr1, (size_t)len1, &parsed1, &err), C_OK);
    ASSERT_EQ(parsed1.len, (long long)strlen(p1));
    ASSERT_TRUE(parsed1.has_replid);
    ASSERT_STREQ(parsed1.replid, TEST_REPLID);
    ASSERT_TRUE(parsed1.has_reploff);
    ASSERT_EQ(parsed1.reploff, 128);
    ASSERT_TRUE(parsed1.has_checksum);
    ASSERT_EQ(parsed1.checksum, crc1);

    FILE *fp = tmpfile();
    ASSERT_NE(fp, (FILE *)NULL);
    fputs(p1, fp);
    rewind(fp);
    uint64_t check1 = aofChecksumHeader(0, hdr1, (size_t)len1, &parsed1);
    ASSERT_EQ(aofChecksumBlock(fp, parsed1.len, NULL, &check1), C_OK);
    ASSERT_EQ(check1, crc1);
    fclose(fp);

    /* Block 2: chained from crc1, reploff only (no replid). */
    int len2 = aofFormatHeaderRaw(hdr2, sizeof(hdr2), p2, strlen(p2), 1, NULL, 256, 1, crc1, &crc2);
    ASSERT_GT(len2, 0);
    aofHeader parsed2;
    ASSERT_EQ(aofParseHeader(hdr2, (size_t)len2, &parsed2, &err), C_OK);
    ASSERT_FALSE(parsed2.has_replid);
    ASSERT_TRUE(parsed2.has_reploff);
    ASSERT_EQ(parsed2.reploff, 256);
    ASSERT_TRUE(parsed2.has_checksum);
    ASSERT_EQ(parsed2.checksum, crc2);

    fp = tmpfile();
    ASSERT_NE(fp, (FILE *)NULL);
    fputs(p2, fp);
    rewind(fp);
    uint64_t check2 = aofChecksumHeader(crc1, hdr2, (size_t)len2, &parsed2);
    ASSERT_EQ(aofChecksumBlock(fp, parsed2.len, NULL, &check2), C_OK);
    ASSERT_EQ(check2, crc2);
    fclose(fp);
}
