/*
 * Copyright Valkey Contributors.
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

#include <errno.h>
#include <stdio.h>
#include <string.h>

extern "C" {
#include "server.h"
#include "zmalloc.h"
}

/* A tiny buffer, so that the tests cross its boundaries all the time. */
#define TEST_BUF_SIZE 16
#define TEST_DATA_SIZE 1000

static unsigned char patternByte(size_t i) {
    return (unsigned char)(i * 7 + 3);
}

static void fillPattern(unsigned char *buf, size_t len) {
    for (size_t i = 0; i < len; i++) buf[i] = patternByte(i);
}

/* Returns a temporary file holding TEST_DATA_SIZE pattern bytes, positioned at
 * its start. */
static FILE *patternFile(void) {
    unsigned char data[TEST_DATA_SIZE];
    fillPattern(data, sizeof(data));
    FILE *fp = tmpfile();
    if (fp == NULL) return NULL;
    if (fwrite(data, sizeof(data), 1, fp) != 1 || fseeko(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return NULL;
    }
    return fp;
}

/* Checks that 'len' bytes read from 'r' match the pattern at offset 'pos'. */
static void expectRead(rio *r, size_t pos, size_t len) {
    unsigned char buf[TEST_DATA_SIZE];
    ASSERT_EQ(rioRead(r, buf, len), 1u);
    for (size_t i = 0; i < len; i++) ASSERT_EQ(buf[i], patternByte(pos + i)) << "offset " << pos + i;
    ASSERT_EQ(rioTell(r), (off_t)(pos + len));
}

/* Writes the pattern in pieces of the given sizes (cycled), checking rioTell()
 * after each one, then checks the file contents. */
static void writePatternInPieces(off_t autosync, const size_t *sizes, int numsizes) {
    unsigned char data[TEST_DATA_SIZE];
    fillPattern(data, sizeof(data));
    FILE *fp = tmpfile();
    ASSERT_NE(fp, nullptr);
    rio r;
    rioInitWithFile(&r, fp);
    rioSetFileBuffer(&r, TEST_BUF_SIZE);
    if (autosync) rioSetAutoSync(&r, autosync);

    size_t pos = 0;
    for (int i = 0; pos < sizeof(data); i++) {
        size_t len = sizes[i % numsizes];
        if (len > sizeof(data) - pos) len = sizeof(data) - pos;
        ASSERT_EQ(rioWrite(&r, data + pos, len), 1u);
        pos += len;
        ASSERT_EQ(rioTell(&r), (off_t)pos);
    }
    ASSERT_EQ(rioReleaseFileBuffer(&r), 1);
    ASSERT_EQ(fflush(fp), 0);

    unsigned char out[TEST_DATA_SIZE + 1];
    ASSERT_EQ(fseeko(fp, 0, SEEK_SET), 0);
    ASSERT_EQ(fread(out, 1, sizeof(out), fp), sizeof(data));
    ASSERT_EQ(memcmp(out, data, sizeof(data)), 0);
    fclose(fp);
}

TEST(RioFileBuffer, WriteSmallAndLargePieces) {
    size_t sizes[] = {1, 3, 15, 16, 17, 2, 100, 5};
    writePatternInPieces(0, sizes, 8);
}

TEST(RioFileBuffer, WriteWithAutoSync) {
    /* Autosync every 64 bytes, which isn't a multiple of the buffer size. */
    size_t sizes[] = {1, 9, 40, 70, 3};
    writePatternInPieces(64, sizes, 5);
}

TEST(RioFileBuffer, FlushWritesBufferedBytes) {
    FILE *fp = tmpfile();
    ASSERT_NE(fp, nullptr);
    rio r;
    rioInitWithFile(&r, fp);
    rioSetFileBuffer(&r, TEST_BUF_SIZE);
    ASSERT_EQ(rioWrite(&r, "abc", 3), 1u);
    ASSERT_EQ(rioFlush(&r), 1);
    /* Visible through the FILE without releasing the buffer. */
    ASSERT_EQ(ftello(fp), (off_t)3);
    ASSERT_EQ(rioWrite(&r, "de", 2), 1u);
    ASSERT_EQ(rioTell(&r), (off_t)5);
    ASSERT_EQ(rioReleaseFileBuffer(&r), 1);
    ASSERT_EQ(ftello(fp), (off_t)5);
    fclose(fp);
}

TEST(RioFileBuffer, ReadSmallAndLargePieces) {
    FILE *fp = patternFile();
    ASSERT_NE(fp, nullptr);
    rio r;
    rioInitWithFile(&r, fp);
    rioSetFileBuffer(&r, TEST_BUF_SIZE);
    size_t sizes[] = {1, 3, 15, 16, 17, 2, 100, 5};
    size_t pos = 0;
    for (int i = 0; pos + sizes[i % 8] <= TEST_DATA_SIZE; i++) {
        expectRead(&r, pos, sizes[i % 8]);
        pos += sizes[i % 8];
    }
    /* Reading past the end fails. */
    unsigned char buf[TEST_DATA_SIZE];
    ASSERT_EQ(rioRead(&r, buf, TEST_DATA_SIZE - pos + 1), 0u);
    rioReleaseFileBuffer(&r);
    fclose(fp);
}

TEST(RioFileBuffer, ReleaseSeeksBackOverReadAhead) {
    FILE *fp = patternFile();
    ASSERT_NE(fp, nullptr);
    rio r;
    rioInitWithFile(&r, fp);
    rioSetFileBuffer(&r, TEST_BUF_SIZE);
    expectRead(&r, 0, 5);
    /* The rio read a whole buffer ahead. */
    ASSERT_EQ(ftello(fp), (off_t)TEST_BUF_SIZE);
    ASSERT_EQ(rioReleaseFileBuffer(&r), 1);
    ASSERT_EQ(ftello(fp), (off_t)5);
    ASSERT_EQ(fgetc(fp), (int)patternByte(5));
    /* Without a buffer, the rio reads the FILE directly again. */
    expectRead(&r, 6, 30);
    fclose(fp);
}

TEST(RioFileBuffer, Rewind) {
    FILE *fp = patternFile();
    ASSERT_NE(fp, nullptr);
    rio r;
    rioInitWithFile(&r, fp);
    rioSetFileBuffer(&r, TEST_BUF_SIZE);
    /* Within the buffer, including back to its start. */
    expectRead(&r, 0, 10);
    ASSERT_EQ(rioFileRewind(&r, 4), 1);
    expectRead(&r, 6, 4);
    ASSERT_EQ(rioFileRewind(&r, 10), 1);
    ASSERT_EQ(rioTell(&r), (off_t)0);
    expectRead(&r, 0, 12);
    /* Further back than the buffer holds. */
    expectRead(&r, 12, 40);
    ASSERT_EQ(rioFileRewind(&r, 30), 1);
    expectRead(&r, 22, 30);
    /* Back to the start, then release: the FILE is where the rio was. */
    ASSERT_EQ(rioFileRewind(&r, 52), 1);
    ASSERT_EQ(rioReleaseFileBuffer(&r), 1);
    ASSERT_EQ(ftello(fp), (off_t)0);
    fclose(fp);
}

TEST(RioFileBuffer, PartialReadsDrainTheBuffer) {
    FILE *fp = patternFile();
    ASSERT_NE(fp, nullptr);
    rio r;
    rioInitWithFile(&r, fp);
    rioSetFileBuffer(&r, TEST_BUF_SIZE);
    expectRead(&r, 0, 4);
    unsigned char buf[TEST_DATA_SIZE];
    /* First what's left in the buffer, then straight from the FILE. */
    ASSERT_EQ(rioReadRawPartial(&r, buf, 100), (ssize_t)(TEST_BUF_SIZE - 4));
    ASSERT_EQ(buf[0], patternByte(4));
    ASSERT_EQ(rioReadRawPartial(&r, buf, 100), (ssize_t)100);
    ASSERT_EQ(buf[0], patternByte(TEST_BUF_SIZE));
    ASSERT_EQ(rioTell(&r), (off_t)(TEST_BUF_SIZE + 100));
    expectRead(&r, TEST_BUF_SIZE + 100, 20);
    rioReleaseFileBuffer(&r);
    fclose(fp);
}

TEST(RioFileBuffer, UnbufferedIsUnchanged) {
    FILE *fp = patternFile();
    ASSERT_NE(fp, nullptr);
    rio r;
    rioInitWithFile(&r, fp);
    expectRead(&r, 0, 7);
    ASSERT_EQ(ftello(fp), (off_t)7);
    ASSERT_EQ(rioFileRewind(&r, 7), 1);
    expectRead(&r, 0, 3);
    ASSERT_EQ(rioReleaseFileBuffer(&r), 1);
    ASSERT_EQ(ftello(fp), (off_t)3);
    fclose(fp);
}

TEST(RioFileBuffer, RewindAfterPartialReadFromFile) {
    FILE *fp = patternFile();
    ASSERT_NE(fp, nullptr);
    rio r;
    rioInitWithFile(&r, fp);
    rioSetFileBuffer(&r, TEST_BUF_SIZE);
    /* Fill the buffer, then consume all of it, so the partial read goes to
     * the FILE. */
    expectRead(&r, 0, 4);
    expectRead(&r, 4, TEST_BUF_SIZE - 4);
    unsigned char buf[TEST_DATA_SIZE];
    ASSERT_EQ(rioReadRawPartial(&r, buf, 10), (ssize_t)10);
    ASSERT_EQ(buf[0], patternByte(TEST_BUF_SIZE));
    /* The rewind must replay the bytes the partial read returned. */
    ASSERT_EQ(rioFileRewind(&r, 5), 1);
    ASSERT_EQ(rioTell(&r), (off_t)(TEST_BUF_SIZE + 5));
    expectRead(&r, TEST_BUF_SIZE + 5, 5);
    rioReleaseFileBuffer(&r);
    fclose(fp);
}

/* Write errors must be reported, both for the pending bytes handed over by
 * rioReleaseFileBuffer() and for a piece too large for the buffer, which goes
 * straight to stdio. /dev/full fails every write(2), but stdio keeps small
 * writes in its own buffer, so each write is larger than stdio's buffer for
 * the error to show at once. */
TEST(RioFileBuffer, WriteFailuresAreReported) {
    static unsigned char data[64 * 1024];
    fillPattern(data, sizeof(data));
    FILE *fp = fopen("/dev/full", "w");
    if (fp == NULL) GTEST_SKIP() << "Test requires /dev/full";
    rio r;
    rioInitWithFile(&r, fp);
    rioSetFileBuffer(&r, sizeof(data));
    ASSERT_EQ(rioWrite(&r, data, sizeof(data) / 2), 1u);
    ASSERT_EQ(rioReleaseFileBuffer(&r), 0);
    clearerr(fp);
    rioSetFileBuffer(&r, TEST_BUF_SIZE);
    ASSERT_EQ(rioWrite(&r, data, sizeof(data)), 0u);
    ASSERT_EQ(rioReleaseFileBuffer(&r), 1);
    fclose(fp);
}

/* Tests for the overflow-safe read accounting in rioConnRead().
 *
 * These tests cover the 64-bit arithmetic only. They cannot reproduce the
 * 32-bit size_t narrowing of a replication bulk length (where 4294967296
 * truncates to 0 and RIO then treats the limit as unlimited), because size_t
 * is 64 bits wide on the hosts these tests run on. What they do verify is that
 * rioInitWithConn() keeps the limit at full 64-bit width and that the guards
 * in rioConnRead() reject requests that would wrap around.
 *
 * All three checks are evaluated before rioConnRead() ever calls connRead(),
 * so a zeroed stub connection is enough and no socket is needed. The
 * requested lengths are kept small so that the buffer preallocated by
 * rioInitWithConn() is never grown. */

static ConnectionType CT_Stub;

class RioConnOverflowTest : public ::testing::Test {
  protected:
    static void SetUpTestSuite() {
        /* A zeroed connection type is sufficient: none of its callbacks are
         * reached by the tests below. */
        memset(&CT_Stub, 0, sizeof(CT_Stub));
    }

    void SetUp() override {
        memset(&conn, 0, sizeof(conn));
        conn.type = &CT_Stub;
        conn.fd = -1;
    }

    connection conn;
};

/* The read limit is stored at full 64-bit width, not narrowed to size_t of a
 * smaller build or truncated to 0. */
TEST_F(RioConnOverflowTest, InitKeepsFullWidthReadLimit) {
    rio r;
    rioInitWithConn(&r, &conn, UINT64_C(4294967296));
    EXPECT_EQ(r.io.conn.read_limit, UINT64_C(4294967296));
    EXPECT_EQ(r.io.conn.read_so_far, UINT64_C(0));
    rioFreeConn(&r, NULL);
}

/* A request that would push the running total past UINT64_MAX is rejected
 * with EOVERFLOW, even when no read limit is set. */
TEST_F(RioConnOverflowTest, ReadRejectsWrapAroundOfReadSoFar) {
    rio r;
    char buf[64];

    rioInitWithConn(&r, &conn, 0);
    r.io.conn.read_so_far = UINT64_MAX - 10;
    errno = 0;
    EXPECT_EQ(rioRead(&r, buf, 64), 0);
    EXPECT_EQ(errno, EOVERFLOW);
    rioFreeConn(&r, NULL);
}

/* A running total that already exceeds the read limit is rejected with
 * EOVERFLOW instead of computing a negative remainder. */
TEST_F(RioConnOverflowTest, ReadRejectsReadSoFarBeyondReadLimit) {
    rio r;
    char buf[8];

    rioInitWithConn(&r, &conn, 100);
    r.io.conn.read_so_far = 200;
    errno = 0;
    EXPECT_EQ(rioRead(&r, buf, 8), 0);
    EXPECT_EQ(errno, EOVERFLOW);
    rioFreeConn(&r, NULL);
}
