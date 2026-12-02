/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

/* Backend-neutral checks of the ae file-event contract: what the server
 * relies on from epoll, kqueue, evport, select or any new multiplexer.
 * Only the public ae API is used, so the same tests run on every platform. */

#include "generated_wrappers.hpp"

#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include <vector>

extern "C" {
#include "ae.h"
}

struct Fired {
    int fd;
    int mask;
};

static std::vector<Fired> fired;

static void recordProc(struct aeEventLoop *eventLoop, int fd, void *clientData, int mask) {
    (void)eventLoop;
    (void)clientData;
    fired.push_back({fd, mask});
}

static long long stopTimer(struct aeEventLoop *eventLoop, long long id, void *clientData) {
    (void)eventLoop;
    (void)id;
    *static_cast<int *>(clientData) = 1;
    return AE_NOMORE;
}

static int countFired(int fd, int mask) {
    int n = 0;
    for (const Fired &f : fired)
        if (f.fd == fd && (f.mask & mask)) n++;
    return n;
}

class AeFileEventsTest : public ::testing::Test {
  protected:
    aeEventLoop *loop = nullptr;
    std::vector<int> fds;

    void SetUp() override {
        loop = aeCreateEventLoop(4096);
        ASSERT_NE(loop, nullptr);
        fired.clear();
    }

    void TearDown() override {
        for (int fd : fds) {
            aeDeleteFileEvent(loop, fd, AE_READABLE | AE_WRITABLE);
            close(fd);
        }
        aeDeleteEventLoop(loop);
    }

    void socketPair(int sv[2]) {
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
        fds.push_back(sv[0]);
        fds.push_back(sv[1]);
    }

    /* Run one non-blocking pass. */
    void pollNow() {
        fired.clear();
        aeProcessEvents(loop, AE_FILE_EVENTS | AE_DONT_WAIT);
    }

    /* Block until a file event or until ms pass. */
    void waitUpTo(long long ms) {
        fired.clear();
        int done = 0;
        long long id = aeCreateTimeEvent(loop, ms, stopTimer, &done, nullptr);
        aeProcessEvents(loop, AE_ALL_EVENTS);
        if (!done) aeDeleteTimeEvent(loop, id);
    }
};

TEST_F(AeFileEventsTest, IdleSocketReportsNothing) {
    int sv[2];
    socketPair(sv);
    ASSERT_EQ(aeCreateFileEvent(loop, sv[0], AE_READABLE, recordProc, nullptr), AE_OK);
    pollNow();
    EXPECT_TRUE(fired.empty());
}

TEST_F(AeFileEventsTest, ReadableIsLevelTriggered) {
    int sv[2];
    socketPair(sv);
    ASSERT_EQ(aeCreateFileEvent(loop, sv[0], AE_READABLE, recordProc, nullptr), AE_OK);
    ASSERT_EQ(write(sv[1], "x", 1), 1);
    waitUpTo(1000);
    EXPECT_EQ(countFired(sv[0], AE_READABLE), 1);
    /* The byte was not read, so the next pass reports it again. */
    waitUpTo(1000);
    EXPECT_EQ(countFired(sv[0], AE_READABLE), 1);
}

TEST_F(AeFileEventsTest, DeletedEventStaysQuiet) {
    int sv[2];
    socketPair(sv);
    ASSERT_EQ(aeCreateFileEvent(loop, sv[0], AE_READABLE, recordProc, nullptr), AE_OK);
    pollNow();
    aeDeleteFileEvent(loop, sv[0], AE_READABLE);
    ASSERT_EQ(write(sv[1], "x", 1), 1);
    pollNow();
    EXPECT_TRUE(fired.empty());
}

TEST_F(AeFileEventsTest, WritableFiresAtOnce) {
    int sv[2];
    socketPair(sv);
    ASSERT_EQ(aeCreateFileEvent(loop, sv[0], AE_WRITABLE, recordProc, nullptr), AE_OK);
    waitUpTo(1000);
    EXPECT_EQ(countFired(sv[0], AE_WRITABLE), 1);
}

TEST_F(AeFileEventsTest, PeerCloseWakesReader) {
    int sv[2];
    socketPair(sv);
    ASSERT_EQ(aeCreateFileEvent(loop, sv[0], AE_READABLE, recordProc, nullptr), AE_OK);
    pollNow();
    close(sv[1]);
    fds.pop_back();
    waitUpTo(1000);
    EXPECT_EQ(countFired(sv[0], AE_READABLE), 1);
}

TEST_F(AeFileEventsTest, PipeWriterCloseWakesReader) {
    int p[2];
    ASSERT_EQ(pipe(p), 0);
    fds.push_back(p[0]);
    ASSERT_EQ(aeCreateFileEvent(loop, p[0], AE_READABLE, recordProc, nullptr), AE_OK);
    pollNow();
    close(p[1]);
    waitUpTo(1000);
    EXPECT_EQ(countFired(p[0], AE_READABLE), 1);
}

TEST_F(AeFileEventsTest, OneActiveAmongManyIdle) {
    /* 300 pairs is past the 256 that some kernels allow per process for
     * notification resources, so backends that share them are exercised. */
    const int pairs = 300;
    struct rlimit rl;
    ASSERT_EQ(getrlimit(RLIMIT_NOFILE, &rl), 0);
    if (rl.rlim_cur < (rlim_t)(pairs * 2 + 64)) GTEST_SKIP() << "RLIMIT_NOFILE too low";
    std::vector<int> readers, writers;
    int sv[2];
    for (int i = 0; i < pairs; i++) {
        socketPair(sv);
        readers.push_back(sv[0]);
        writers.push_back(sv[1]);
        ASSERT_EQ(aeCreateFileEvent(loop, sv[0], AE_READABLE, recordProc, nullptr), AE_OK);
    }
    pollNow();
    EXPECT_TRUE(fired.empty());
    ASSERT_EQ(write(writers[pairs / 2], "x", 1), 1);
    waitUpTo(1000);
    EXPECT_EQ(fired.size(), 1u);
    EXPECT_EQ(countFired(readers[pairs / 2], AE_READABLE), 1);
}

TEST_F(AeFileEventsTest, ResizeKeepsEventsWorking) {
    int sv[2];
    socketPair(sv);
    ASSERT_EQ(aeCreateFileEvent(loop, sv[0], AE_READABLE, recordProc, nullptr), AE_OK);
    ASSERT_EQ(aeResizeSetSize(loop, 8192), AE_OK);
    ASSERT_EQ(write(sv[1], "x", 1), 1);
    waitUpTo(1000);
    EXPECT_EQ(countFired(sv[0], AE_READABLE), 1);
}
