/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <string.h>
#include <sys/select.h>
#include <unistd.h>

extern "C" {
#include "ae.h"
}

static long long aeTestTimerProc(struct aeEventLoop *eventLoop, long long id, void *clientData) {
    (void)eventLoop;
    (void)id;
    (void)clientData;
    return AE_NOMORE;
}

static void aeTestFileProc(struct aeEventLoop *eventLoop, int fd, void *clientData, int mask) {
    (void)eventLoop;
    (void)fd;
    (void)clientData;
    (void)mask;
}

static void aeCountFileProc(struct aeEventLoop *eventLoop, int fd, void *clientData, int mask) {
    (void)eventLoop;
    (void)fd;
    (void)mask;
    (*(int *)clientData)++;
}

class AeTest : public ::testing::Test {
  protected:
    aeEventLoop *loop = nullptr;
    int pipefds[2] = {-1, -1};
    int highfd = -1;

    void SetUp() override {
        loop = aeCreateEventLoop(64);
        ASSERT_NE(loop, nullptr);
        /* A file event that is always ready lets aeProcessEvents() return
         * immediately from aeApiPoll when we exercise the !AE_DONT_WAIT path
         * (which is the path that calls usUntilEarliestTimer internally). */
        ASSERT_EQ(pipe(pipefds), 0);
        ASSERT_EQ(write(pipefds[1], "x", 1), 1);
        ASSERT_EQ(aeCreateFileEvent(loop, pipefds[0], AE_READABLE, aeTestFileProc, NULL), AE_OK);
    }
    void TearDown() override {
        aeDeleteEventLoop(loop);
        if (highfd >= 0) close(highfd);
        if (pipefds[0] >= 0) close(pipefds[0]);
        if (pipefds[1] >= 0) close(pipefds[1]);
    }
    void checkGrowth(int mask) {
        int oldsize = aeGetSetSize(loop);
        int low_calls = 0, high_calls = 0;
        /* Force a valid descriptor at or above the capacity, independently
         * of the number of open descriptors in the test runner. */
        highfd = fcntl(pipefds[0], F_DUPFD, oldsize);
        ASSERT_GE(highfd, oldsize);
        ASSERT_EQ(aeCreateFileEvent(loop, pipefds[0], AE_READABLE, aeCountFileProc, &low_calls), AE_OK);

        /* Registration must not recursively lock the poll mutex. */
        aeSetPollProtect(loop, 1);
        int ret = aeCreateFileEvent(loop, highfd, mask, aeCountFileProc, &high_calls);
        aeSetPollProtect(loop, 0);
        ASSERT_EQ(ret, AE_OK);
        ASSERT_GT(aeGetSetSize(loop), highfd);
        EXPECT_EQ(aeGetFileEvents(loop, highfd), mask);
        EXPECT_EQ(aeGetFileClientData(loop, highfd), &high_calls);

        /* Both existing and new events must remain pollable after growth. */
        aeProcessEvents(loop, AE_FILE_EVENTS | AE_DONT_WAIT);
        EXPECT_EQ(low_calls, 1);
        EXPECT_EQ(high_calls, 1);
        aeDeleteFileEvent(loop, highfd, AE_READABLE);
        EXPECT_EQ(aeGetFileEvents(loop, highfd), AE_NONE);
        aeProcessEvents(loop, AE_FILE_EVENTS | AE_DONT_WAIT);
        EXPECT_EQ(low_calls, 2);
        EXPECT_EQ(high_calls, 1);
    }
};

TEST_F(AeTest, GrowForHighDescriptor) {
    checkGrowth(AE_READABLE);
}

TEST_F(AeTest, GrowForHighPriorityDescriptor) {
    if (aeActuateQoSEventLoopIfSupported(loop, 0, NULL) == AE_ERR) GTEST_SKIP();
    checkGrowth(AE_READABLE | AE_HIGH_PRIORITY);
}

/* Fail all resize allocations once the requested number of successful
 * allocations has occurred, including any minimum-size retry. */
static int aeResizeAllocationsBeforeFailure;
static void *aeFailResizeAllocation(void *ptr, size_t size) {
    if (aeResizeAllocationsBeforeFailure == 0) return NULL;
    aeResizeAllocationsBeforeFailure--;
    return __real_ztryrealloc(ptr, size);
}

TEST_F(AeTest, GrowthAllocationFailurePreservesExistingEvents) {
    /* Exercise normal growth plus failures after partial growth, including
     * both polling backends on systems supporting QoS. */
    bool qos = aeActuateQoSEventLoopIfSupported(loop, 0, NULL) == AE_OK;
    int oldsize = aeGetSetSize(loop);
    int low_calls = 0, high_calls = 0, priority_calls = 0;
    if (qos) {
        ASSERT_EQ(aeCreateFileEvent(loop, pipefds[1], AE_WRITABLE | AE_HIGH_PRIORITY, aeCountFileProc,
                                    &priority_calls),
                  AE_OK);
    }
    highfd = fcntl(pipefds[0], F_DUPFD, oldsize);
    ASSERT_GE(highfd, oldsize);
    ASSERT_EQ(aeCreateFileEvent(loop, pipefds[0], AE_READABLE, aeCountFileProc, &low_calls), AE_OK);
    MockValkey mock;
    EXPECT_CALL(mock, ztryrealloc(_, _)).WillRepeatedly(Invoke(aeFailResizeAllocation));
    int failures = 0;
    for (int i = 0; i < 16; i++) {
        aeResizeAllocationsBeforeFailure = i;
        int ret = aeCreateFileEvent(loop, highfd, AE_READABLE, aeCountFileProc, &high_calls);
        if (ret == AE_OK) break;
        failures++;
        EXPECT_EQ(errno, ENOMEM);
        EXPECT_EQ(aeGetSetSize(loop), oldsize);
        EXPECT_EQ(aeGetFileEvents(loop, highfd), AE_NONE);
        aeProcessEvents(loop, AE_FILE_EVENTS | AE_DONT_WAIT);
        EXPECT_EQ(low_calls, failures);
        EXPECT_EQ(high_calls, 0);
        if (qos) {
            EXPECT_EQ(priority_calls, failures);
        }
    }
    EXPECT_GE(failures, 2);
    ASSERT_GT(aeGetSetSize(loop), highfd);
    aeProcessEvents(loop, AE_FILE_EVENTS | AE_DONT_WAIT);
    EXPECT_EQ(low_calls, failures + 1);
    EXPECT_EQ(high_calls, 1);
    if (qos) {
        EXPECT_EQ(priority_calls, failures + 1);
    }
}

TEST_F(AeTest, OversizedResizePreservesExistingEvents) {
    /* Exceed the allocator limit on 32-bit systems or the epoll/select
     * backend limits on 64-bit systems, without allocating huge buffers. */
    size_t allocator_limit = (SIZE_MAX / 2 - 1) / sizeof(aeFileEvent);
    if (allocator_limit >= INT_MAX && strcmp(aeGetApiName(), "epoll") != 0 && strcmp(aeGetApiName(), "select") != 0) {
        GTEST_SKIP();
    }
    int oversized = allocator_limit < INT_MAX ? (int)allocator_limit + 1 : INT_MAX;

    int oldsize = aeGetSetSize(loop);
    int calls = 0;
    ASSERT_EQ(aeCreateFileEvent(loop, pipefds[0], AE_READABLE, aeCountFileProc, &calls), AE_OK);
    MockValkey mock;
    ON_CALL(mock, ztryrealloc(_, _)).WillByDefault(Return(nullptr));
    EXPECT_CALL(mock, ztryrealloc(_, _)).Times(0);
    EXPECT_EQ(aeResizeSetSize(loop, oversized), AE_ERR);
    EXPECT_EQ(aeGetSetSize(loop), oldsize);
    aeProcessEvents(loop, AE_FILE_EVENTS | AE_DONT_WAIT);
    EXPECT_EQ(calls, 1);
}

TEST_F(AeTest, SelectGrowthAtCapacity) {
    if (strcmp(aeGetApiName(), "select") != 0) GTEST_SKIP();
    highfd = fcntl(pipefds[0], F_DUPFD, FD_SETSIZE - 1);
    if (highfd != FD_SETSIZE - 1) GTEST_SKIP();

    int calls = 0;
    /* Doubling would exceed FD_SETSIZE, so registration must fall back to
     * the exact capacity needed by the last supported descriptor. */
    ASSERT_EQ(aeResizeSetSize(loop, FD_SETSIZE - 2), AE_OK);
    ASSERT_EQ(aeCreateFileEvent(loop, highfd, AE_READABLE, aeCountFileProc, &calls), AE_OK);
    EXPECT_EQ(aeGetSetSize(loop), FD_SETSIZE);
    EXPECT_EQ(aeResizeSetSize(loop, FD_SETSIZE + 1), AE_ERR);
    EXPECT_EQ(aeGetSetSize(loop), FD_SETSIZE);
    aeProcessEvents(loop, AE_FILE_EVENTS | AE_DONT_WAIT);
    EXPECT_EQ(calls, 1);
}

TEST_F(AeTest, InvalidHighDescriptorDoesNotGrow) {
    int oldsize = aeGetSetSize(loop);
    EXPECT_EQ(aeCreateFileEvent(loop, INT_MAX, AE_READABLE, aeTestFileProc, NULL), AE_ERR);
    EXPECT_EQ(aeGetSetSize(loop), oldsize);
    highfd = fcntl(pipefds[0], F_DUPFD, oldsize);
    ASSERT_GE(highfd, oldsize);
    int closedfd = highfd;
    ASSERT_EQ(close(highfd), 0);
    highfd = -1;
    EXPECT_EQ(aeCreateFileEvent(loop, closedfd, AE_READABLE, aeTestFileProc, NULL), AE_ERR);
    EXPECT_EQ(errno, EBADF);
    EXPECT_EQ(aeGetSetSize(loop), oldsize);
}

TEST_F(AeTest, GrowWhileInitializingPriorityLoop) {
    /* Make the wakeup descriptor opened by the priority backend exceed
     * the initial event loop capacity. */
    if (aeActuateQoSEventLoopIfSupported(loop, 0, NULL) == AE_ERR) GTEST_SKIP();
    aeDeleteEventLoop(loop);
    loop = aeCreateEventLoop(1);
    ASSERT_NE(loop, nullptr);
    ASSERT_EQ(aeActuateQoSEventLoopIfSupported(loop, 0, NULL), AE_OK);
    ASSERT_GT(aeGetSetSize(loop), loop->priority_fd);
    /* Both descriptors were opened before the priority wakeup fd, so
     * registration must fit without another resize. Both must fire in one
     * poll, even though the priority backend was created with capacity 1. */
    int size = aeGetSetSize(loop);
    int read_calls = 0, write_calls = 0;
    ASSERT_EQ(aeCreateFileEvent(loop, pipefds[0], AE_READABLE | AE_HIGH_PRIORITY, aeCountFileProc, &read_calls), AE_OK);
    ASSERT_EQ(aeCreateFileEvent(loop, pipefds[1], AE_WRITABLE | AE_HIGH_PRIORITY, aeCountFileProc, &write_calls), AE_OK);
    EXPECT_EQ(aeGetSetSize(loop), size);
    aeProcessEvents(loop, AE_FILE_EVENTS | AE_DONT_WAIT);
    EXPECT_EQ(read_calls, 1);
    EXPECT_EQ(write_calls, 1);
}

TEST_F(AeTest, EarliestTimerTracksSoonerCreate) {
    long long id1 = aeCreateTimeEvent(loop, 10000, aeTestTimerProc, NULL, NULL);
    long long id2 = aeCreateTimeEvent(loop, 5000, aeTestTimerProc, NULL, NULL);
    long long id3 = aeCreateTimeEvent(loop, 20000, aeTestTimerProc, NULL, NULL);
    /* Creates on an unknown (NULL) cache don't fill it: the wait computation
     * inside aeProcessEvents rescans and finds the true earliest. */
    aeProcessEvents(loop, AE_ALL_EVENTS);
    ASSERT_NE(loop->earliestTimer, nullptr);
    ASSERT_EQ(loop->earliestTimer->id, id2);
    (void)id1;
    (void)id3;
}

TEST_F(AeTest, ValidCacheTracksOnlySoonerCreate) {
    long long id1 = aeCreateTimeEvent(loop, 60000, aeTestTimerProc, NULL, NULL);
    aeProcessEvents(loop, AE_ALL_EVENTS); /* rescan fills a valid cache */
    ASSERT_NE(loop->earliestTimer, nullptr);
    ASSERT_EQ(loop->earliestTimer->id, id1);
    /* Later create keeps the valid cache... */
    long long id2 = aeCreateTimeEvent(loop, 120000, aeTestTimerProc, NULL, NULL);
    ASSERT_EQ(loop->earliestTimer->id, id1);
    /* ...and a sooner create replaces it immediately, no rescan needed. */
    long long id3 = aeCreateTimeEvent(loop, 5000, aeTestTimerProc, NULL, NULL);
    ASSERT_EQ(loop->earliestTimer->id, id3);
    (void)id2;
}

TEST_F(AeTest, CreateWhileCacheInvalidKeepsTrueEarliest) {
    /* Regression: a timer created while the cache is invalidated must NOT be
     * adopted as earliest if an existing live timer fires sooner — otherwise
     * the next wait overshoots the real deadline. */
    long long id1 = aeCreateTimeEvent(loop, 5000, aeTestTimerProc, NULL, NULL);
    long long id2 = aeCreateTimeEvent(loop, 60000, aeTestTimerProc, NULL, NULL);
    aeProcessEvents(loop, AE_ALL_EVENTS); /* cache := id1 */
    ASSERT_EQ(loop->earliestTimer->id, id1);
    aeDeleteTimeEvent(loop, id1); /* cache invalidated */
    ASSERT_EQ(loop->earliestTimer, nullptr);
    /* Create a timer much later than the still-live id2: it must NOT be
     * adopted; the next lookup rescans and keeps id2 (60s), not id3 (120s). */
    long long id3 = aeCreateTimeEvent(loop, 120000, aeTestTimerProc, NULL, NULL);
    aeProcessEvents(loop, AE_ALL_EVENTS);
    ASSERT_NE(loop->earliestTimer, nullptr);
    ASSERT_EQ(loop->earliestTimer->id, id2);
    (void)id3;
}

TEST_F(AeTest, EarliestTimerInvalidatedOnDeleteThenRescanned) {
    long long id1 = aeCreateTimeEvent(loop, 5000, aeTestTimerProc, NULL, NULL);
    long long id2 = aeCreateTimeEvent(loop, 9000, aeTestTimerProc, NULL, NULL);
    /* Creates don't fill an unknown cache; the wait computation rescans. */
    aeProcessEvents(loop, AE_ALL_EVENTS);
    ASSERT_NE(loop->earliestTimer, nullptr);
    ASSERT_EQ(loop->earliestTimer->id, id1);
    aeDeleteTimeEvent(loop, id1);
    ASSERT_EQ(loop->earliestTimer, nullptr);
    aeProcessEvents(loop, AE_ALL_EVENTS);
    ASSERT_NE(loop->earliestTimer, nullptr);
    ASSERT_EQ(loop->earliestTimer->id, id2);
}

TEST_F(AeTest, CacheNotStaleAfterEarliestFires) {
    long long id1 = aeCreateTimeEvent(loop, 0, aeTestTimerProc, NULL, NULL);
    long long id2 = aeCreateTimeEvent(loop, 60000, aeTestTimerProc, NULL, NULL);
    /* First processing: the rescan caches id1, then id1 fires (due,
     * AE_NOMORE) and invalidates it. Second: the rescan must find id2 —
     * the stale id1 must never be served again. */
    aeProcessEvents(loop, AE_ALL_EVENTS);
    aeProcessEvents(loop, AE_ALL_EVENTS);
    ASSERT_NE(loop->earliestTimer, nullptr);
    ASSERT_EQ(loop->earliestTimer->id, id2);
    (void)id1;
}

static monotime fakeNow;
static monotime fakeMonotonicUs(void) {
    return fakeNow;
}

static int fired;
static long long aeTestPeriodicTimerProc(struct aeEventLoop *eventLoop, long long id, void *clientData) {
    (void)eventLoop;
    (void)id;
    (void)clientData;
    fired++;
    return 1000;
}

class AeFakeClockTest : public AeTest {
  protected:
    monotime (*realMonotonicUs)(void) = nullptr;

    void SetUp() override {
        monotonicInit();
        realMonotonicUs = getMonotonicUs;
        getMonotonicUs = fakeMonotonicUs;
        fakeNow = 1000000000000ULL;
        fired = 0;
        AeTest::SetUp();
    }
    void TearDown() override {
        AeTest::TearDown();
        getMonotonicUs = realMonotonicUs;
    }
};

TEST_F(AeFakeClockTest, TimersFireAfterClockJumpsBackwards) {
    aeCreateTimeEvent(loop, 1000, aeTestPeriodicTimerProc, NULL, NULL);
    aeProcessEvents(loop, AE_ALL_EVENTS); /* not due yet */
    ASSERT_EQ(fired, 0);

    /* The processor clock goes backwards, e.g. after a checkpoint/restore
     * onto a host with a shorter uptime. The timer must not wait for the
     * old clock to be reached again. */
    fakeNow -= 42ULL * 3600 * 1000000;
    aeProcessEvents(loop, AE_ALL_EVENTS);
    ASSERT_EQ(fired, 1);

    /* Rescheduled relative to the new clock. */
    aeProcessEvents(loop, AE_ALL_EVENTS);
    ASSERT_EQ(fired, 1);
    fakeNow += 1000 * 1000;
    aeProcessEvents(loop, AE_ALL_EVENTS);
    ASSERT_EQ(fired, 2);
}

static void aeTestJumpBackBeforeSleep(struct aeEventLoop *eventLoop) {
    (void)eventLoop;
    fakeNow -= 1000 * 1000;
}

TEST_F(AeFakeClockTest, NoOversleepWhenClockJumpsBackwardsBeforePoll) {
    /* No ready file event, so the poll sleeps for the computed timeout. */
    aeDeleteFileEvent(loop, pipefds[0], AE_READABLE);
    aeCreateTimeEvent(loop, 1000, aeTestPeriodicTimerProc, NULL, NULL);
    aeProcessEvents(loop, AE_ALL_EVENTS | AE_DONT_WAIT); /* not due yet */
    ASSERT_EQ(fired, 0);

    /* The clock goes backwards after processTimeEvents() but before the
     * poll timeout is computed. The poll must not sleep until the old
     * deadline is reached again (2s here, unbounded for larger jumps). */
    aeSetBeforeSleepProc(loop, aeTestJumpBackBeforeSleep);
    monotime start = realMonotonicUs();
    aeProcessEvents(loop, AE_ALL_EVENTS | AE_CALL_BEFORE_SLEEP);
    ASSERT_LT(realMonotonicUs() - start, 500 * 1000ULL);
    ASSERT_EQ(fired, 1);
}
