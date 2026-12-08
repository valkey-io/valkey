/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <pthread.h>
#include <sys/uio.h>
#include <unistd.h>

extern "C" {
#include "crc64.h"
#include "server.h"
#include "zmalloc.h"
}

#ifndef IOV_MAX
#define IOV_MAX 1024
#endif

static int parseHeader(const char *line, aofHeader *hdr) {
    const char *err = NULL;
    int ret = aofParseHeader(line, strlen(line), hdr, &err);
    if (ret == C_ERR) {
        EXPECT_NE(err, nullptr) << line;
    } else {
        EXPECT_EQ(err, nullptr) << line;
    }
    return ret;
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
    ASSERT_FALSE(hdr.has_startoff);
    ASSERT_FALSE(hdr.has_reploff);
}

TEST(AofHeaderTest, ParsesReplicationFields) {
    aofHeader hdr;
    ASSERT_EQ(parseHeader("#HDR:v1;len:45;replid:" TEST_REPLID ";startoff:100455;reploff:100500;checksum:9;\r\n", &hdr),
              C_OK);
    ASSERT_TRUE(hdr.has_replid);
    ASSERT_STREQ(hdr.replid, TEST_REPLID);
    ASSERT_TRUE(hdr.has_startoff);
    ASSERT_EQ(hdr.startoff, 100455);
    ASSERT_TRUE(hdr.has_reploff);
    ASSERT_EQ(hdr.reploff, 100500);
    ASSERT_EQ(hdr.checksum, 9u);

    /* The replication ID and startoff are only recorded when needed. */
    ASSERT_EQ(parseHeader("#HDR:v1;len:0;reploff:0;\r\n", &hdr), C_OK);
    ASSERT_FALSE(hdr.has_replid);
    ASSERT_FALSE(hdr.has_startoff);
    ASSERT_TRUE(hdr.has_reploff);
    ASSERT_EQ(hdr.reploff, 0);

    /* Zero-width sync block (startoff == reploff). */
    ASSERT_EQ(parseHeader("#HDR:v1;len:22;startoff:500;reploff:500;\r\n", &hdr), C_OK);
    ASSERT_TRUE(hdr.has_startoff);
    ASSERT_EQ(hdr.startoff, 500);
    ASSERT_TRUE(hdr.has_reploff);
    ASSERT_EQ(hdr.reploff, 500);

    /* A replication ID without an offset. */
    ASSERT_EQ(parseHeader("#HDR:v1;len:0;replid:" TEST_REPLID ";\r\n", &hdr), C_OK);
    ASSERT_TRUE(hdr.has_replid);
    ASSERT_STREQ(hdr.replid, TEST_REPLID);
    ASSERT_FALSE(hdr.has_startoff);
    ASSERT_FALSE(hdr.has_reploff);

    /* startoff without reploff is permitted by the field grammar. */
    ASSERT_EQ(parseHeader("#HDR:v1;len:0;startoff:0;\r\n", &hdr), C_OK);
    ASSERT_TRUE(hdr.has_startoff);
    ASSERT_EQ(hdr.startoff, 0);
    ASSERT_FALSE(hdr.has_reploff);

    /* Boundary startoff/reploff values. */
    ASSERT_EQ(parseHeader("#HDR:v1;len:0;startoff:0;reploff:0;\r\n", &hdr), C_OK);
    ASSERT_TRUE(hdr.has_startoff);
    ASSERT_EQ(hdr.startoff, 0);
    ASSERT_TRUE(hdr.has_reploff);
    ASSERT_EQ(hdr.reploff, 0);

    ASSERT_EQ(parseHeader("#HDR:v1;len:1;startoff:9223372036854775806;reploff:9223372036854775807;\r\n", &hdr), C_OK);
    ASSERT_EQ(hdr.startoff, 9223372036854775806LL);
    ASSERT_EQ(hdr.reploff, 9223372036854775807LL);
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
    ASSERT_EQ(parseHeader("#HDR:v1;reploff:9223372036854775807;checksum:9;startoff:9223372036854775807;replid:" TEST_REPLID ";len:0;\r\n", &hdr),
              C_OK);
    ASSERT_EQ(hdr.len, 0);
    ASSERT_EQ(hdr.checksum, 9u);
    ASSERT_STREQ(hdr.replid, TEST_REPLID);
    ASSERT_TRUE(hdr.has_startoff);
    ASSERT_EQ(hdr.startoff, 9223372036854775807LL);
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
        "#HDR:v1;len:45;startoff:-1;reploff:1;\r\n",                                    /* Negative startoff. */
        "#HDR:v1;len:45;startoff:-0;reploff:1;\r\n",                                    /* Negative zero startoff. */
        "#HDR:v1;len:45;startoff:00;reploff:1;\r\n",                                    /* Leading zero on zero. */
        "#HDR:v1;len:45;startoff:07;reploff:10;\r\n",                                   /* Leading zero startoff. */
        "#HDR:v1;len:45;startoff:+1;reploff:10;\r\n",                                   /* Signed startoff. */
        "#HDR:v1;len:45;startoff:1x;reploff:10;\r\n",                                   /* Trailing garbage. */
        "#HDR:v1;len:45;startoff:;reploff:10;\r\n",                                     /* Empty startoff. */
        "#HDR:v1;len:45;startoff:9223372036854775808;\r\n",                             /* Overflow startoff. */
        "#HDR:v1;len:45;startoff:1;startoff:2;reploff:10;\r\n",                         /* Duplicate startoff. */
        "#HDR:v1;len:45;startoff:11;reploff:10;\r\n",                                   /* startoff > reploff. */
        "#HDR:v1;len:45;reploff:10;startoff:11;\r\n",                                   /* startoff > reploff reversed. */
        "#HDR:v1;len:45;startoff:1;reploff:0;\r\n",                                     /* startoff > zero reploff. */
        "#HDR:v1;len:45;startoff:9223372036854775807;reploff:9223372036854775806;\r\n", /* LLONG_MAX > LLONG_MAX - 1. */
        "#HDR:v1;len:45;startoff:1:2;reploff:10;\r\n",                                  /* Extra colon in value. */
        "#HDR:v1;len:45;startoff: 1;reploff:10;\r\n",                                   /* Leading space in value. */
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

    /* Same with replication fields (including startoff) before checksum. */
    char repl_prefix[160], repl_line[224];
    snprintf(repl_prefix, sizeof(repl_prefix), "#HDR:v1;len:%zu;replid:%s;startoff:100471;reploff:100500;checksum:",
             strlen(payload), TEST_REPLID);
    uint64_t repl_checksum = crc64(seed, (unsigned char *)repl_prefix, strlen(repl_prefix));
    repl_checksum = crc64(repl_checksum, (unsigned char *)";\r\n", 3);
    repl_checksum = crc64(repl_checksum, (unsigned char *)payload, strlen(payload));
    snprintf(repl_line, sizeof(repl_line), "%s%llu;\r\n", repl_prefix, (unsigned long long)repl_checksum);

    ASSERT_EQ(parseHeader(repl_line, &hdr), C_OK);
    ASSERT_TRUE(hdr.has_replid);
    ASSERT_STREQ(hdr.replid, TEST_REPLID);
    ASSERT_TRUE(hdr.has_startoff);
    ASSERT_EQ(hdr.startoff, 100471);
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
    EXPECT_GT(n, 0);
    EXPECT_LT((size_t)n, len);
    zfree(buf);
    close(fds[0]);
    close(fds[1]);
}

/* aofWritev() chunks calls exceeding IOV_MAX, skips zero-length entries, and
 * leaves the caller's iovec array untouched on both full and partial writes. */
TEST(AofHeaderTest, WritevHandlesLargeIovAndPartialWrite) {
    const size_t n = (size_t)IOV_MAX + 100;
    char *data = (char *)zmalloc(n);
    struct iovec *iov = (struct iovec *)zmalloc(n * sizeof(*iov));
    struct iovec *orig = (struct iovec *)zmalloc(n * sizeof(*orig));
    size_t expected = 0;

    for (size_t i = 0; i < n; i++) {
        data[i] = (char)('a' + (i % 26));
        iov[i].iov_base = &data[i];
        iov[i].iov_len = (i % 10 == 0 || i == n - 1) ? 0 : 1;
        orig[i] = iov[i];
        expected += iov[i].iov_len;
    }

    FILE *fp = tmpfile();
    if (fp != NULL) {
        ssize_t written = aofWritev(fileno(fp), iov, n);
        EXPECT_EQ(written, (ssize_t)expected);
        EXPECT_EQ(memcmp(iov, orig, n * sizeof(*iov)), 0);

        rewind(fp);
        char *got = (char *)zmalloc(expected);
        EXPECT_EQ(fread(got, 1, expected, fp), expected);
        size_t pos = 0;
        for (size_t i = 0; i < n; i++) {
            if (orig[i].iov_len) {
                EXPECT_EQ(got[pos++], data[i]);
            }
        }
        zfree(got);

        /* Empty / all-zero iovecs return 0; invalid fd returns -1 with EBADF. */
        EXPECT_EQ(aofWritev(fileno(fp), iov, 0), 0);
        struct iovec zero_iov[2] = {{data, 0}, {data + 1, 0}};
        EXPECT_EQ(aofWritev(fileno(fp), zero_iov, 2), 0);
        errno = 0;
        EXPECT_EQ(aofWritev(-1, iov, 2), -1);
        EXPECT_EQ(errno, EBADF);
        fclose(fp);
    } else {
        ADD_FAILURE() << "tmpfile() failed";
    }
    zfree(data);
    zfree(iov);
    zfree(orig);

    /* Partial write on a non-blocking pipe returns the exact partial count
     * without mutating iov and writes accurate prefix bytes regardless of
     * platform pipe capacity (including 4 KiB soft-limited pipes). */
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);
    if (fcntl(fds[1], F_SETFL, O_NONBLOCK) != 0) {
        ADD_FAILURE() << "fcntl(O_NONBLOCK) failed";
        close(fds[0]);
        close(fds[1]);
        return;
    }
    const size_t chunk_len = 5000;
    const size_t pcnt = 1024;
    char *bufs[3];
    for (int k = 0; k < 3; k++) {
        bufs[k] = (char *)zmalloc(chunk_len);
        memset(bufs[k], 'A' + k, chunk_len);
    }
    struct iovec *piov = (struct iovec *)zmalloc(pcnt * sizeof(*piov));
    struct iovec *porig = (struct iovec *)zmalloc(pcnt * sizeof(*porig));
    for (size_t i = 0; i < pcnt; i++) {
        piov[i].iov_base = bufs[i % 3];
        piov[i].iov_len = chunk_len;
        porig[i] = piov[i];
    }
    ssize_t partial_written = aofWritev(fds[1], piov, pcnt);
    /* Close write end immediately so draining never blocks if count is wrong. */
    close(fds[1]);

    EXPECT_GT(partial_written, 0);
    EXPECT_LT((size_t)partial_written, chunk_len * pcnt);
    EXPECT_EQ(memcmp(piov, porig, pcnt * sizeof(*piov)), 0);

    if (partial_written > 0) {
        char *drained = (char *)zmalloc((size_t)partial_written);
        ssize_t got_bytes = 0;
        while (got_bytes < partial_written) {
            ssize_t r = read(fds[0], drained + got_bytes, (size_t)(partial_written - got_bytes));
            EXPECT_GT(r, 0);
            if (r <= 0) break;
            got_bytes += r;
        }
        EXPECT_EQ(got_bytes, partial_written);
        for (ssize_t i = 0; i < got_bytes; i++) {
            char want = (char)('A' + (((size_t)i / chunk_len) % 3));
            EXPECT_EQ(drained[i], want);
            if (drained[i] != want) break;
        }
        zfree(drained);
    }
    zfree(piov);
    zfree(porig);
    for (int k = 0; k < 3; k++) zfree(bufs[k]);
    close(fds[0]);
}

typedef struct {
    int fd;
    char *buf;
    size_t cap;
    size_t got;
    size_t chunk_size;
    int err;
} PipeReaderCtx;

static void *pipeOddChunkReader(void *arg) {
    PipeReaderCtx *ctx = (PipeReaderCtx *)arg;
    while (ctx->got < ctx->cap) {
        size_t want = ctx->cap - ctx->got;
        if (want > ctx->chunk_size) want = ctx->chunk_size;
        ssize_t r = read(ctx->fd, ctx->buf + ctx->got, want);
        if (r < 0) {
            if (errno == EINTR) continue;
            ctx->err = errno;
            break;
        }
        if (r == 0) break;
        ctx->got += (size_t)r;
    }
    return NULL;
}

/* Exercises aofWritev()'s skip > 0 continuation path (consecutive short writes
 * within one iovec, finishing a split iovec, skipping interleaved zero-length
 * entries, and resuming batched writev across IOV_MAX). */
TEST(AofHeaderTest, WritevResumesMidIovecAcrossChunks) {
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);

    const size_t n = (size_t)IOV_MAX + 60;
    const size_t big_chunk = 2500;
    const size_t small_chunk = 7;
    struct iovec *iov = (struct iovec *)zmalloc(n * sizeof(*iov));
    struct iovec *orig = (struct iovec *)zmalloc(n * sizeof(*orig));

    size_t total_len = 0;
    for (size_t i = 0; i < n; i++) {
        size_t len;
        if (i % 9 == 0 || i == n - 1) {
            len = 0;
        } else if (i % 5 == 0) {
            len = big_chunk;
        } else {
            len = small_chunk;
        }
        total_len += len;
    }

    char *expected = (char *)zmalloc(total_len);
    for (size_t i = 0; i < total_len; i++) {
        expected[i] = (char)('!' + (i % 90));
    }
    size_t off = 0;
    for (size_t i = 0; i < n; i++) {
        size_t len;
        if (i % 9 == 0 || i == n - 1) {
            len = 0;
        } else if (i % 5 == 0) {
            len = big_chunk;
        } else {
            len = small_chunk;
        }
        iov[i].iov_base = expected + off;
        iov[i].iov_len = len;
        orig[i] = iov[i];
        off += len;
    }

    PipeReaderCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.fd = fds[0];
    ctx.buf = (char *)zmalloc(total_len);
    ctx.cap = total_len;
    ctx.chunk_size = 137; /* Odd chunk size to force mid-iovec resumes. */

    pthread_t reader_thread;
    int created = pthread_create(&reader_thread, NULL, pipeOddChunkReader, &ctx);
    EXPECT_EQ(created, 0);
    if (created == 0) {
        ssize_t written = aofWritev(fds[1], iov, n);
        close(fds[1]);
        pthread_join(reader_thread, NULL);

        EXPECT_EQ(written, (ssize_t)total_len);
        EXPECT_EQ(ctx.err, 0);
        EXPECT_EQ(ctx.got, total_len);
        EXPECT_EQ(memcmp(ctx.buf, expected, total_len), 0);
        EXPECT_EQ(memcmp(iov, orig, n * sizeof(*iov)), 0);
    } else {
        close(fds[1]);
    }

    close(fds[0]);
    zfree(ctx.buf);
    zfree(expected);
    zfree(iov);
    zfree(orig);
}

static const char *findCrlf(const char *s, size_t len) {
    for (size_t i = 0; i + 1 < len; i++) {
        if (s[i] == '\r' && s[i + 1] == '\n') return s + i;
    }
    return NULL;
}

static void initAofTestServer(struct valkeyServer *saved, replBacklog *dummy_backlog) {
    *saved = server;
    memset(dummy_backlog, 0, sizeof(*dummy_backlog));
    crc64_init();
    server.child_pid = -1;
    server.child_type = CHILD_TYPE_NONE;
    server.aof_state = AOF_ON;
    server.aof_fsync = AOF_FSYNC_NO;
    server.aof_repl_offsets = 1;
    server.aof_integrity_active = 1;
    server.aof_running_checksum = 0;
    server.aof_buf = sdsempty();
    server.aof_retry_buf = sdsempty();
    server.aof_blocks = server.aof_blocks_inline;
    server.aof_blocks_count = 0;
    server.aof_blocks_capacity = AOF_PENDING_BLOCKS_INLINE;
    server.aof_buf_ts_bytes = 0;
    server.aof_buf_epoch = 1;
    memset(&server.aof_repl_unit, 0, sizeof(server.aof_repl_unit));
    server.aof_repl_unit_client = NULL;
    server.aof_repl_unit_aborted_client = NULL;
    server.aof_selected_db = 0;
    server.aof_last_replid[0] = '\0';
    server.aof_last_reploff = -1;
    server.aof_stream_db_changed = 0;
    server.aof_last_write_status = C_OK;
    server.aof_last_write_errno = 0;
    server.aof_current_size = 0;
    server.aof_last_incr_size = 0;
    server.aof_flush_sleep = 0;
    server.aof_no_fsync_on_rewrite = 0;
    server.primary_host = NULL;
    server.primary = NULL;
    server.cached_primary = NULL;
    server.repl_backlog = dummy_backlog;
    server.replicas_eldb = 0;
    memcpy(server.replid, TEST_REPLID, CONFIG_RUN_ID_SIZE + 1);
    server.primary_repl_offset = 1000;
    server.unixtime = 10000;
    server.mstime = 10000000;
    server.verbosity = LL_NOTHING;
    server.latency_monitor_threshold = 0;
}

static void restoreAofTestServer(const struct valkeyServer *saved) {
    if (server.aof_blocks && server.aof_blocks != server.aof_blocks_inline) {
        zfree(server.aof_blocks);
    }
    sdsfree(server.aof_buf);
    sdsfree(server.aof_retry_buf);
    server = *saved;
}

/* Exercises multi-block flushAppendOnlyFile() partial-write recovery into
 * aof_retry_buf (when ftruncate fails), subsequent retry and CRC64 chain
 * continuity, and rollback preservation of aof_blocks when write fails. */
TEST(AofHeaderTest, MultiBlockFlushPartialWriteRetryBufAndRollback) {
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);

    struct valkeyServer saved;
    replBacklog dummy_backlog;
    initAofTestServer(&saved, &dummy_backlog);

    if (fcntl(fds[1], F_SETFL, O_NONBLOCK) != 0 || fcntl(fds[0], F_SETFL, O_NONBLOCK) != 0) {
        ADD_FAILURE() << "fcntl(O_NONBLOCK) failed";
        close(fds[0]);
        close(fds[1]);
        restoreAofTestServer(&saved);
        return;
    }
    server.aof_fd = fds[1];

    /* Block 1: small aligned SET. */
    const char *cmd1 = "*3\r\n$3\r\nSET\r\n$2\r\nk1\r\n$2\r\nv1\r\n";
    aofUnitState u;
    aofAlignmentBeginUnit(&u);
    server.aof_buf = sdscat(server.aof_buf, cmd1);
    server.primary_repl_offset += (long long)strlen(cmd1);
    aofAlignmentFinishUnit(&u);

    /* Non-AOF gap (e.g. PUBLISH) forces block 2 to split with startoff. */
    server.primary_repl_offset += 25;

    /* Block 2: large ~200 KiB SET payload to guarantee partial write on pipe. */
    const size_t big_val_len = 200 * 1024;
    sds cmd2 = sdscatprintf(sdsempty(), "*3\r\n$3\r\nSET\r\n$3\r\nbig\r\n$%zu\r\n", big_val_len);
    size_t hdr_prefix_len = sdslen(cmd2);
    cmd2 = sdsMakeRoomFor(cmd2, big_val_len + 2);
    memset(cmd2 + hdr_prefix_len, 'X', big_val_len);
    cmd2[hdr_prefix_len + big_val_len] = '\r';
    cmd2[hdr_prefix_len + big_val_len + 1] = '\n';
    sdsIncrLen(cmd2, big_val_len + 2);

    aofAlignmentBeginUnit(&u);
    server.aof_buf = sdscatlen(server.aof_buf, cmd2, sdslen(cmd2));
    server.primary_repl_offset += (long long)sdslen(cmd2);
    aofAlignmentFinishUnit(&u);
    sdsfree(cmd2);

    /* Another gap + Block 3 + trailing stream DB change requiring SELECT 5 sync block. */
    server.primary_repl_offset += 15;
    const char *cmd3 = "*3\r\n$3\r\nSET\r\n$2\r\nk3\r\n$2\r\nv3\r\n";
    aofAlignmentBeginUnit(&u);
    server.aof_buf = sdscat(server.aof_buf, cmd3);
    server.primary_repl_offset += (long long)strlen(cmd3);
    aofAlignmentFinishUnit(&u);

    server.replicas_eldb = 5;
    server.aof_stream_db_changed = 1;
    server.primary_repl_offset += 30;
    long long expected_sync_off = server.primary_repl_offset;

    EXPECT_EQ(server.aof_blocks_count, 3u);

    /* Flush hits partial write; ftruncate on pipe fails (EINVAL), so unwritten
     * bytes across all remaining iovecs must be saved in aof_retry_buf and
     * committed chain state must advance. */
    flushAppendOnlyFile(1);
    EXPECT_EQ(server.aof_last_write_status, C_ERR);
    EXPECT_GT(sdslen(server.aof_retry_buf), 0u);
    EXPECT_EQ(sdslen(server.aof_buf), 0u);
    EXPECT_EQ(server.aof_blocks_count, 0u);
    EXPECT_EQ(server.aof_last_reploff, expected_sync_off);
    EXPECT_STREQ(server.aof_last_replid, TEST_REPLID);
    EXPECT_EQ(server.aof_selected_db, 5);
    EXPECT_EQ(server.aof_stream_db_changed, 0);
    EXPECT_NE(server.aof_running_checksum, 0u);

    /* Append a post-retry block while retry_buf is still pending. */
    const char *cmd4 = "*3\r\n$3\r\nSET\r\n$2\r\nk4\r\n$2\r\nv4\r\n";
    aofAlignmentBeginUnit(&u);
    server.aof_buf = sdscat(server.aof_buf, cmd4);
    server.primary_repl_offset += (long long)strlen(cmd4);
    aofAlignmentFinishUnit(&u);
    long long final_off = server.primary_repl_offset;

    /* Iteratively drain the pipe and retry flushAppendOnlyFile(1) until complete. */
    sds combined = sdsempty();
    char drain_tmp[8192];
    for (int iter = 0; iter < 128; iter++) {
        for (;;) {
            ssize_t r = read(fds[0], drain_tmp, sizeof(drain_tmp));
            if (r > 0) {
                combined = sdscatlen(combined, drain_tmp, (size_t)r);
            } else {
                break;
            }
        }
        if (sdslen(server.aof_retry_buf) == 0 && sdslen(server.aof_buf) == 0) break;
        flushAppendOnlyFile(1);
    }
    close(fds[1]);
    for (;;) {
        ssize_t r = read(fds[0], drain_tmp, sizeof(drain_tmp));
        if (r > 0) {
            combined = sdscatlen(combined, drain_tmp, (size_t)r);
        } else {
            break;
        }
    }
    close(fds[0]);

    EXPECT_EQ(server.aof_last_write_status, C_OK);
    EXPECT_EQ(sdslen(server.aof_retry_buf), 0u);
    EXPECT_EQ(sdslen(server.aof_buf), 0u);

    /* Parse all 5 blocks in combined output and verify the running CRC64 chain. */
    size_t pos = 0;
    size_t total = sdslen(combined);
    uint64_t crc = 0;
    int block_count = 0;
    long long last_off = -1;
    while (pos < total) {
        const char *line = combined + pos;
        const char *crlf = findCrlf(line, total - pos);
        EXPECT_NE(crlf, nullptr);
        if (!crlf) break;
        size_t linelen = (size_t)(crlf - line) + 2;
        aofHeader hdr;
        const char *err = NULL;
        EXPECT_EQ(aofParseHeader(line, linelen, &hdr, &err), C_OK);
        EXPECT_TRUE(hdr.has_checksum);
        EXPECT_TRUE(hdr.has_reploff);
        crc = aofChecksumHeader(crc, line, linelen, &hdr);
        pos += linelen;
        EXPECT_LE(pos + (size_t)hdr.len, total);
        if (pos + (size_t)hdr.len > total) break;
        crc = crc64(crc, (const unsigned char *)(combined + pos), (size_t)hdr.len);
        EXPECT_EQ(crc, hdr.checksum) << "block " << block_count;
        if (block_count == 0) {
            EXPECT_TRUE(hdr.has_replid);
            EXPECT_TRUE(hdr.has_startoff);
            EXPECT_EQ(hdr.startoff, 1000);
        } else if (block_count == 3) {
            /* Trailing SELECT 5 sync block: startoff == reploff == expected_sync_off. */
            EXPECT_TRUE(hdr.has_startoff);
            EXPECT_EQ(hdr.startoff, expected_sync_off);
            EXPECT_EQ(hdr.reploff, expected_sync_off);
            EXPECT_EQ(hdr.len, (long long)strlen("*2\r\n$6\r\nSELECT\r\n$1\r\n5\r\n"));
        } else if (block_count == 4) {
            /* Post-retry block is contiguous with the sync block so omits startoff. */
            EXPECT_FALSE(hdr.has_startoff);
            EXPECT_EQ(hdr.reploff, final_off);
        }
        last_off = hdr.reploff;
        pos += (size_t)hdr.len;
        block_count++;
    }
    EXPECT_EQ(pos, total);
    EXPECT_EQ(block_count, 5);
    EXPECT_EQ(last_off, final_off);
    EXPECT_EQ(crc, server.aof_running_checksum);
    sdsfree(combined);

    /* Part B: When write fails completely (nwritten == -1), aof_blocks and
     * committed chain state must remain intact and succeed on the next flush. */
    uint64_t saved_crc = server.aof_running_checksum;
    long long saved_off = server.aof_last_reploff;
    server.aof_fd = -1;

    aofAlignmentBeginUnit(&u);
    server.aof_buf = sdscat(server.aof_buf, cmd1);
    server.primary_repl_offset += (long long)strlen(cmd1);
    aofAlignmentFinishUnit(&u);
    server.primary_repl_offset += 10; /* Gap forces 2 pending blocks. */
    aofAlignmentBeginUnit(&u);
    server.aof_buf = sdscat(server.aof_buf, cmd3);
    server.primary_repl_offset += (long long)strlen(cmd3);
    aofAlignmentFinishUnit(&u);
    EXPECT_EQ(server.aof_blocks_count, 2u);

    flushAppendOnlyFile(1);
    EXPECT_EQ(server.aof_last_write_status, C_ERR);
    EXPECT_EQ(sdslen(server.aof_retry_buf), 0u);
    EXPECT_EQ(server.aof_blocks_count, 2u);
    EXPECT_EQ(server.aof_running_checksum, saved_crc);
    EXPECT_EQ(server.aof_last_reploff, saved_off);

    FILE *fp = tmpfile();
    if (fp != NULL) {
        server.aof_fd = fileno(fp);
        flushAppendOnlyFile(1);
        EXPECT_EQ(server.aof_last_write_status, C_OK);
        EXPECT_EQ(server.aof_blocks_count, 0u);
        EXPECT_EQ(sdslen(server.aof_buf), 0u);
        EXPECT_EQ(server.aof_last_reploff, server.primary_repl_offset);

        /* Verify the retried flush continues the CRC64 chain cleanly. */
        rewind(fp);
        char buf[1024];
        size_t nread = fread(buf, 1, sizeof(buf), fp);
        size_t rpos = 0;
        uint64_t rcrc = saved_crc;
        int rblocks = 0;
        while (rpos < nread) {
            const char *line = buf + rpos;
            const char *crlf = findCrlf(line, nread - rpos);
            EXPECT_NE(crlf, nullptr);
            if (!crlf) break;
            size_t linelen = (size_t)(crlf - line) + 2;
            aofHeader hdr;
            const char *err = NULL;
            EXPECT_EQ(aofParseHeader(line, linelen, &hdr, &err), C_OK);
            rcrc = aofChecksumHeader(rcrc, line, linelen, &hdr);
            rpos += linelen;
            rcrc = crc64(rcrc, (const unsigned char *)(buf + rpos), (size_t)hdr.len);
            EXPECT_EQ(rcrc, hdr.checksum);
            rpos += (size_t)hdr.len;
            rblocks++;
        }
        EXPECT_EQ(rpos, nread);
        EXPECT_EQ(rblocks, 2);
        EXPECT_EQ(rcrc, server.aof_running_checksum);
        fclose(fp);
    } else {
        ADD_FAILURE() << "tmpfile() failed";
    }

    restoreAofTestServer(&saved);
}

/* Exercises aofBufferMemUsage() heap spill/reset, aofAlignmentFinishUnit()
 * buf_epoch guard, and suppression of stale reploff across multiple units
 * started after a replicated unit is aborted before commandProcessed(). */
TEST(AofHeaderTest, BufferMemUsageHeapSpillEpochAndAbortedReplUnit) {
    struct valkeyServer saved;
    replBacklog dummy_backlog;
    initAofTestServer(&saved, &dummy_backlog);

    const char *cmd = "*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$1\r\nv\r\n";
    aofUnitState u;

    /* Fill inline pending block array to capacity: no heap allocation yet. */
    for (size_t i = 0; i < AOF_PENDING_BLOCKS_INLINE; i++) {
        server.primary_repl_offset += 5; /* Force separate block per unit. */
        aofAlignmentBeginUnit(&u);
        server.aof_buf = sdscat(server.aof_buf, cmd);
        server.primary_repl_offset += (long long)strlen(cmd);
        aofAlignmentFinishUnit(&u);
    }
    EXPECT_EQ(server.aof_blocks, server.aof_blocks_inline);
    EXPECT_EQ(server.aof_blocks_count, (size_t)AOF_PENDING_BLOCKS_INLINE);
    EXPECT_EQ(aofBufferMemUsage(), sdsAllocSize(server.aof_buf) + sdsAllocSize(server.aof_retry_buf));

    /* One more block spills server.aof_blocks to the heap and adds to mem usage. */
    server.primary_repl_offset += 5;
    aofAlignmentBeginUnit(&u);
    server.aof_buf = sdscat(server.aof_buf, cmd);
    server.primary_repl_offset += (long long)strlen(cmd);
    aofAlignmentFinishUnit(&u);
    EXPECT_NE(server.aof_blocks, server.aof_blocks_inline);
    EXPECT_EQ(server.aof_blocks_count, (size_t)AOF_PENDING_BLOCKS_INLINE + 1);
    EXPECT_EQ(aofBufferMemUsage(),
              sdsAllocSize(server.aof_buf) + sdsAllocSize(server.aof_retry_buf) + zmalloc_size(server.aof_blocks));

    FILE *fp = tmpfile();
    if (fp != NULL) {
        server.aof_fd = fileno(fp);
        flushAppendOnlyFile(1);
        EXPECT_EQ(server.aof_blocks, server.aof_blocks_inline);
        EXPECT_EQ(server.aof_blocks_count, 0u);
        EXPECT_EQ(aofBufferMemUsage(), sdsAllocSize(server.aof_buf) + sdsAllocSize(server.aof_retry_buf));
        fclose(fp);
    } else {
        ADD_FAILURE() << "tmpfile() failed";
    }

    /* buf_epoch mismatch guard: if aof_buf is reset mid-unit, FinishUnit is a no-op. */
    aofAlignmentBeginUnit(&u);
    EXPECT_EQ(u.active, 1);
    server.aof_buf = sdscat(server.aof_buf, cmd);
    server.aof_buf_epoch++;
    aofAlignmentFinishUnit(&u);
    EXPECT_EQ(u.active, 0);
    EXPECT_EQ(server.aof_blocks_count, 0u);
    sdsclear(server.aof_buf);

    /* Replicated unit aborted by woken blocked clients before commandProcessed():
     * neither the first nor a second woken client may stamp the stale pre-LPUSH
     * offset; only after commandProcessed() finishes/aborts the replicated client
     * may subsequent units record replication offsets again. */
    client fake_primary;
    client fake_other;
    memset(&fake_primary, 0, sizeof(fake_primary));
    memset(&fake_other, 0, sizeof(fake_other));

    server.primary_repl_offset = 5000;
    aofAlignmentBeginReplicatedUnit(&fake_primary);
    EXPECT_EQ(aofAlignmentInReplicatedUnit(&fake_primary), 1);
    /* Re-entering for the same client is a no-op. */
    aofAlignmentBeginReplicatedUnit(&fake_primary);
    EXPECT_EQ(server.aof_repl_unit_client, &fake_primary);
    server.aof_buf = sdscat(server.aof_buf, "*4\r\n$5\r\nLPUSH\r\n$1\r\nl\r\n$1\r\na\r\n$1\r\nb\r\n");

    /* Woken client #1 starts its unit before commandProcessed(&fake_primary). */
    aofUnitState w1;
    aofAlignmentBeginUnit(&w1);
    EXPECT_EQ(server.aof_repl_unit.active, 0);
    EXPECT_EQ(server.aof_repl_unit_aborted_client, &fake_primary);
    EXPECT_EQ(w1.has_repl, 0);
    server.aof_buf = sdscat(server.aof_buf, "*2\r\n$4\r\nLPOP\r\n$1\r\nl\r\n");
    aofAlignmentFinishUnit(&w1);

    /* Woken client #2 also starts before commandProcessed(&fake_primary). */
    aofUnitState w2;
    aofAlignmentBeginUnit(&w2);
    EXPECT_EQ(w2.has_repl, 0);
    server.aof_buf = sdscat(server.aof_buf, "*2\r\n$4\r\nLPOP\r\n$1\r\nl\r\n");
    aofAlignmentFinishUnit(&w2);

    /* All three writes must be un-offset (no stale 5000 stamped). */
    EXPECT_EQ(server.aof_blocks_count, 1u);
    EXPECT_EQ(server.aof_blocks[0].has_repl, 0u);

    /* Unrelated client finishing does not clear the suppression. */
    aofAlignmentFinishReplicatedUnit(&fake_other);
    EXPECT_EQ(server.aof_repl_unit_aborted_client, &fake_primary);

    /* commandProcessed(&fake_primary) advances offset and clears suppression. */
    server.primary_repl_offset = 5040;
    aofAlignmentFinishReplicatedUnit(&fake_primary);
    EXPECT_EQ(server.aof_repl_unit_aborted_client, nullptr);

    /* Next unit resumes offset tracking at 5040. */
    aofAlignmentBeginUnit(&u);
    EXPECT_EQ(u.has_repl, 1);
    EXPECT_EQ(u.repl_before, 5040);
    server.aof_buf = sdscat(server.aof_buf, cmd);
    server.primary_repl_offset += (long long)strlen(cmd);
    aofAlignmentFinishUnit(&u);
    EXPECT_EQ(server.aof_blocks_count, 2u);
    EXPECT_EQ(server.aof_blocks[1].has_repl, 1u);
    EXPECT_EQ(server.aof_blocks[1].startoff, 5040);
    EXPECT_EQ(server.aof_blocks[1].endoff, 5040 + (long long)strlen(cmd));

    /* Defensive mismatch check: starting a replicated unit for another client
     * while one is active aborts the previous owner. */
    aofAlignmentBeginReplicatedUnit(&fake_primary);
    aofAlignmentBeginReplicatedUnit(&fake_other);
    EXPECT_EQ(server.aof_repl_unit_client, &fake_other);
    aofAlignmentAbortReplicatedUnit(&fake_other);
    EXPECT_EQ(server.aof_repl_unit.active, 0);
    EXPECT_EQ(server.aof_repl_unit_aborted_client, nullptr);

    restoreAofTestServer(&saved);
}
