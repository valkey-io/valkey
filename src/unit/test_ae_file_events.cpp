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

extern "C" {
#include "ae.h"
}

/* 300 pairs is past the 256 that some kernels allow per process for
 * notification resources, so backends that share them are exercised. */
#define MANY_PAIRS 300
#define MAX_TRACKED_FDS (MANY_PAIRS * 2 + 8)
#define MAX_FIRED 64

typedef struct Fired {
    int fd;
    int mask;
} Fired;

static Fired fired[MAX_FIRED];
static int fired_count = 0;

static void recordProc(struct aeEventLoop *eventLoop, int fd, void *clientData, int mask) {
    (void)eventLoop;
    (void)clientData;
    if (fired_count == MAX_FIRED) return;
    fired[fired_count].fd = fd;
    fired[fired_count].mask = mask;
    fired_count++;
}

static long long stopTimer(struct aeEventLoop *eventLoop, long long id, void *clientData) {
    (void)eventLoop;
    (void)id;
    *(int *)clientData = 1;
    return AE_NOMORE;
}

static int countFired(int fd, int mask) {
    int n = 0;
    for (int i = 0; i < fired_count; i++)
        if (fired[i].fd == fd && (fired[i].mask & mask)) n++;
    return n;
}

class AeFileEventsTest : public ::testing::Test {
  protected:
    aeEventLoop *loop = nullptr;
    int fds[MAX_TRACKED_FDS];
    int nfds = 0;

    void SetUp() override {
        loop = aeCreateEventLoop(64);
        ASSERT_NE(loop, nullptr);
        fired_count = 0;
    }

    void TearDown() override {
        for (int i = 0; i < nfds; i++) {
            if (loop) aeDeleteFileEvent(loop, fds[i], AE_READABLE | AE_WRITABLE);
            close(fds[i]);
        }
        if (loop) aeDeleteEventLoop(loop);
    }

    /* Returns 0 on success, -1 if the pair could not be created. */
    int socketPair(int sv[2]) {
        if (nfds + 2 > MAX_TRACKED_FDS) return -1;
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return -1;
        fds[nfds++] = sv[0];
        fds[nfds++] = sv[1];
        return 0;
    }

    /* Close fd now and stop tracking it, so TearDown does not close it again. */
    void closeTracked(int fd) {
        for (int i = 0; i < nfds; i++) {
            if (fds[i] == fd) {
                fds[i] = fds[--nfds];
                break;
            }
        }
        close(fd);
    }

    /* Run one non-blocking pass. */
    void pollNow() {
        fired_count = 0;
        aeProcessEvents(loop, AE_FILE_EVENTS | AE_DONT_WAIT);
    }

    /* Block until a file event or until ms pass. */
    void waitUpTo(long long ms) {
        fired_count = 0;
        int done = 0;
        long long id = aeCreateTimeEvent(loop, ms, stopTimer, &done, NULL);
        aeProcessEvents(loop, AE_ALL_EVENTS);
        if (!done) aeDeleteTimeEvent(loop, id);
    }
};

TEST_F(AeFileEventsTest, IdleSocketReportsNothing) {
    int sv[2];
    ASSERT_EQ(socketPair(sv), 0);
    ASSERT_EQ(aeCreateFileEvent(loop, sv[0], AE_READABLE, recordProc, NULL), AE_OK);
    pollNow();
    EXPECT_EQ(fired_count, 0);
}

TEST_F(AeFileEventsTest, ReadableIsLevelTriggered) {
    int sv[2];
    ASSERT_EQ(socketPair(sv), 0);
    ASSERT_EQ(aeCreateFileEvent(loop, sv[0], AE_READABLE, recordProc, NULL), AE_OK);
    ASSERT_EQ(write(sv[1], "x", 1), 1);
    waitUpTo(1000);
    EXPECT_EQ(countFired(sv[0], AE_READABLE), 1);
    /* The byte was not read, so the next pass reports it again. */
    waitUpTo(1000);
    EXPECT_EQ(countFired(sv[0], AE_READABLE), 1);
}

TEST_F(AeFileEventsTest, DeletedEventStaysQuiet) {
    int sv[2];
    ASSERT_EQ(socketPair(sv), 0);
    ASSERT_EQ(aeCreateFileEvent(loop, sv[0], AE_READABLE, recordProc, NULL), AE_OK);
    pollNow();
    aeDeleteFileEvent(loop, sv[0], AE_READABLE);
    ASSERT_EQ(write(sv[1], "x", 1), 1);
    pollNow();
    EXPECT_EQ(fired_count, 0);
}

TEST_F(AeFileEventsTest, WritableFiresAtOnce) {
    int sv[2];
    ASSERT_EQ(socketPair(sv), 0);
    ASSERT_EQ(aeCreateFileEvent(loop, sv[0], AE_WRITABLE, recordProc, NULL), AE_OK);
    waitUpTo(1000);
    EXPECT_EQ(countFired(sv[0], AE_WRITABLE), 1);
}

TEST_F(AeFileEventsTest, PeerCloseWakesReader) {
    int sv[2];
    ASSERT_EQ(socketPair(sv), 0);
    ASSERT_EQ(aeCreateFileEvent(loop, sv[0], AE_READABLE, recordProc, NULL), AE_OK);
    pollNow();
    closeTracked(sv[1]);
    waitUpTo(1000);
    EXPECT_EQ(countFired(sv[0], AE_READABLE), 1);
}

TEST_F(AeFileEventsTest, OneActiveAmongManyIdle) {
    struct rlimit rl;
    ASSERT_EQ(getrlimit(RLIMIT_NOFILE, &rl), 0);
    if (rl.rlim_cur < (rlim_t)(MANY_PAIRS * 2 + 64)) GTEST_SKIP() << "RLIMIT_NOFILE too low";
    /* Stays under the usual FD_SETSIZE of 1024, so select can run it too. */
    if (aeResizeSetSize(loop, 1000) != AE_OK) GTEST_SKIP() << "backend cannot hold 1000 fds";
    int readers[MANY_PAIRS], writers[MANY_PAIRS];
    int sv[2];
    for (int i = 0; i < MANY_PAIRS; i++) {
        ASSERT_EQ(socketPair(sv), 0);
        readers[i] = sv[0];
        writers[i] = sv[1];
        ASSERT_EQ(aeCreateFileEvent(loop, sv[0], AE_READABLE, recordProc, NULL), AE_OK);
    }
    pollNow();
    EXPECT_EQ(fired_count, 0);
    ASSERT_EQ(write(writers[MANY_PAIRS / 2], "x", 1), 1);
    waitUpTo(1000);
    EXPECT_EQ(fired_count, 1);
    EXPECT_EQ(countFired(readers[MANY_PAIRS / 2], AE_READABLE), 1);
}

TEST_F(AeFileEventsTest, ResizeKeepsEventsWorking) {
    int sv[2];
    ASSERT_EQ(socketPair(sv), 0);
    ASSERT_EQ(aeCreateFileEvent(loop, sv[0], AE_READABLE, recordProc, NULL), AE_OK);
    ASSERT_EQ(aeResizeSetSize(loop, 128), AE_OK);
    ASSERT_EQ(write(sv[1], "x", 1), 1);
    waitUpTo(1000);
    EXPECT_EQ(countFired(sv[0], AE_READABLE), 1);
}
