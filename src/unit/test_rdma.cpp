/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

#include "fake_connection.hpp"

#include <sys/mman.h>
#include <unistd.h>

extern "C" {
#include "connhelpers.h"
#include "io_threads.h"
#include "server.h"

void parseInputBuffer(client *c);
}

typedef struct rdmaCursorPage {
    uint32_t rx_pos;
    uint64_t rx_epoch;
} rdmaCursorPage;

typedef struct rdmaDrainTestState {
    int postpone_mask;
    uint32_t *rx_pos;
    uint32_t rx_offset;
    uint64_t *rx_epoch;
    uint32_t consume_per_call;
    int defer;
    int set_postpone_read;
    int protect_rx_page;
    int mprotect_rc;
    void *rx_page;
    size_t rx_page_size;
    int wrap_once;
    int close_on_call;
    int calls;
} rdmaDrainTestState;

static void rdmaDrainTestHandler(connection *conn) {
    rdmaDrainTestState *st = (rdmaDrainTestState *)connGetPrivateData(conn);
    st->calls++;

    if (st->close_on_call) {
        /* Mirror connRdmaClose() when connHasRefs(conn) is non-zero: schedule
         * close so callHandler() invokes connClose() and returns 0. */
        conn->flags |= CONN_FLAG_CLOSE_SCHEDULED;
        if (st->protect_rx_page) {
            st->mprotect_rc = mprotect(st->rx_page, st->rx_page_size, PROT_NONE);
        }
        return;
    }

    if (st->set_postpone_read) {
        st->postpone_mask |= CONN_POSTPONE_READ;
        if (st->protect_rx_page) {
            /* Any subsequent load of rx_pos/rx_epoch by the drain loop will fault. */
            st->mprotect_rc = mprotect(st->rx_page, st->rx_page_size, PROT_NONE);
        }
        return;
    }

    if (st->defer) {
        return;
    }

    if (st->wrap_once) {
        /* Simulate a nested RX buffer re-registration where rx_pos wraps back
         * to 0 (matching prev_pos) while rx_epoch advances and new data arrives. */
        st->wrap_once = 0;
        *st->rx_pos = 0;
        st->rx_offset = 32;
        (*st->rx_epoch)++;
        return;
    }

    uint32_t avail = st->rx_offset - *st->rx_pos;
    uint32_t take = (st->consume_per_call < avail) ? st->consume_per_call : avail;
    *st->rx_pos += take;
}

#define MAX_POSTPONE_HISTORY 8
static int postpone_history[MAX_POSTPONE_HISTORY];
static int postpone_history_len;

static void resetPostponeHistory(void) {
    postpone_history_len = 0;
    for (int i = 0; i < MAX_POSTPONE_HISTORY; i++) {
        postpone_history[i] = -1;
    }
}

static void recordingPostponeUpdateState(connection *conn, int val) {
    if (postpone_history_len < MAX_POSTPONE_HISTORY) {
        postpone_history[postpone_history_len] = val;
    }
    postpone_history_len++;
    fakeConnPostponeUpdateState(conn, val);
}

class RdmaDrainTest : public ::testing::Test {};

TEST_F(RdmaDrainTest, ExitsOnNoProgressAndResumesLater) {
    fakeConnection *fc = connCreateFake();
    fc->conn.state = CONN_STATE_CONNECTED;

    uint32_t rx_pos = 0;
    uint64_t rx_epoch = 1;
    rdmaDrainTestState st = {};
    st.postpone_mask = CONN_POSTPONE_WRITE;
    st.rx_pos = &rx_pos;
    st.rx_offset = 64;
    st.rx_epoch = &rx_epoch;
    st.consume_per_call = 16;
    st.defer = 1;

    connSetPrivateData(&fc->conn, &st);
    connSetReadHandler(&fc->conn, rdmaDrainTestHandler);

    /* Handler makes no progress (e.g. IO write still pending/completed): must
     * invoke the handler once and exit without spinning. */
    int alive = connRdmaDrainRx(&fc->conn, &st.postpone_mask, &rx_pos, &st.rx_offset, &rx_epoch);
    EXPECT_EQ(alive, 1);
    EXPECT_EQ(st.calls, 1);
    EXPECT_EQ(rx_pos, 0u);

    /* Once reading can proceed (e.g. processClientIOWriteDone -> connUpdateState),
     * the buffered RX data must be completely drained. */
    st.defer = 0;
    st.postpone_mask = 0;
    st.calls = 0;
    alive = connRdmaDrainRx(&fc->conn, &st.postpone_mask, &rx_pos, &st.rx_offset, &rx_epoch);
    EXPECT_EQ(alive, 1);
    EXPECT_EQ(st.calls, 4);
    EXPECT_EQ(rx_pos, 64u);

    connFreeFake(fc);
}

TEST_F(RdmaDrainTest, ExitsWhenReadHandlerNullAndResumesWhenRestored) {
    fakeConnection *fc = connCreateFake();
    fc->conn.state = CONN_STATE_CONNECTED;

    uint32_t rx_pos = 0;
    uint64_t rx_epoch = 1;
    rdmaDrainTestState st = {};
    st.postpone_mask = 0;
    st.rx_pos = &rx_pos;
    st.rx_offset = 48;
    st.rx_epoch = &rx_epoch;
    st.consume_per_call = 16;

    connSetPrivateData(&fc->conn, &st);
    connSetReadHandler(&fc->conn, NULL);

    int alive = connRdmaDrainRx(&fc->conn, &st.postpone_mask, &rx_pos, &st.rx_offset, &rx_epoch);
    EXPECT_EQ(alive, 1);
    EXPECT_EQ(st.calls, 0);
    EXPECT_EQ(rx_pos, 0u);

    connSetReadHandler(&fc->conn, rdmaDrainTestHandler);
    alive = connRdmaDrainRx(&fc->conn, &st.postpone_mask, &rx_pos, &st.rx_offset, &rx_epoch);
    EXPECT_EQ(alive, 1);
    EXPECT_EQ(st.calls, 3);
    EXPECT_EQ(rx_pos, 48u);

    connFreeFake(fc);
}

TEST_F(RdmaDrainTest, DoesNotReadRxCursorAfterPostponeReadSet) {
    fakeConnection *fc = connCreateFake();
    fc->conn.state = CONN_STATE_CONNECTED;

    size_t page_size = (size_t)sysconf(_SC_PAGESIZE);
    void *page = mmap(NULL, page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    ASSERT_NE(page, MAP_FAILED);

    rdmaCursorPage *cursor = (rdmaCursorPage *)page;
    cursor->rx_pos = 0;
    cursor->rx_epoch = 1;

    rdmaDrainTestState st = {};
    st.postpone_mask = 0;
    st.rx_pos = &cursor->rx_pos;
    st.rx_offset = 64;
    st.rx_epoch = &cursor->rx_epoch;
    st.set_postpone_read = 1;
    st.protect_rx_page = 1;
    st.mprotect_rc = -1;
    st.rx_page = page;
    st.rx_page_size = page_size;

    connSetPrivateData(&fc->conn, &st);
    connSetReadHandler(&fc->conn, rdmaDrainTestHandler);

    /* Handler sets CONN_POSTPONE_READ (simulating IO-thread handoff) and revokes
     * access to the RX cursor page. Returning cleanly proves the main thread does
     * not touch rx_pos or rx_epoch after handing RX ownership to an IO thread. */
    int alive = connRdmaDrainRx(&fc->conn, &st.postpone_mask, &cursor->rx_pos, &st.rx_offset, &cursor->rx_epoch);
    EXPECT_EQ(st.mprotect_rc, 0);
    EXPECT_EQ(alive, 1);
    EXPECT_EQ(st.calls, 1);
    EXPECT_TRUE(st.postpone_mask & CONN_POSTPONE_READ);

    EXPECT_EQ(munmap(page, page_size), 0);
    connFreeFake(fc);
}

TEST_F(RdmaDrainTest, ContinuesAfterRxEpochWrapAround) {
    fakeConnection *fc = connCreateFake();
    fc->conn.state = CONN_STATE_CONNECTED;

    uint32_t rx_pos = 0;
    uint64_t rx_epoch = 1;
    rdmaDrainTestState st = {};
    st.postpone_mask = 0;
    st.rx_pos = &rx_pos;
    st.rx_offset = 64;
    st.rx_epoch = &rx_epoch;
    st.consume_per_call = 32;
    st.wrap_once = 1;

    connSetPrivateData(&fc->conn, &st);
    connSetReadHandler(&fc->conn, rdmaDrainTestHandler);

    int alive = connRdmaDrainRx(&fc->conn, &st.postpone_mask, &rx_pos, &st.rx_offset, &rx_epoch);
    EXPECT_EQ(alive, 1);
    EXPECT_EQ(st.calls, 2);
    EXPECT_EQ(rx_epoch, 2u);
    EXPECT_EQ(rx_pos, 32u);

    connFreeFake(fc);
}

TEST_F(RdmaDrainTest, ReturnsZeroWhenConnectionClosedInHandler) {
    fakeConnection *fc = connCreateFake();
    fc->conn.state = CONN_STATE_CONNECTED;

    size_t page_size = (size_t)sysconf(_SC_PAGESIZE);
    void *page = mmap(NULL, page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    ASSERT_NE(page, MAP_FAILED);

    rdmaCursorPage *cursor = (rdmaCursorPage *)page;
    cursor->rx_pos = 0;
    cursor->rx_epoch = 1;

    rdmaDrainTestState st = {};
    st.postpone_mask = 0;
    st.rx_pos = &cursor->rx_pos;
    st.rx_offset = 64;
    st.rx_epoch = &cursor->rx_epoch;
    st.close_on_call = 1;
    st.protect_rx_page = 1;
    st.mprotect_rc = -1;
    st.rx_page = page;
    st.rx_page_size = page_size;

    connSetPrivateData(&fc->conn, &st);
    connSetReadHandler(&fc->conn, rdmaDrainTestHandler);

    int alive = connRdmaDrainRx(&fc->conn, &st.postpone_mask, &cursor->rx_pos, &st.rx_offset, &cursor->rx_epoch);
    EXPECT_EQ(st.mprotect_rc, 0);
    EXPECT_EQ(alive, 0);
    EXPECT_EQ(st.calls, 1);
    EXPECT_EQ(fc->close_calls, 1);

    EXPECT_EQ(munmap(page, page_size), 0);
    connFreeFake(fc);
}

TEST_F(RdmaDrainTest, ParseInputBufferSkipsPostponeUpdatesOffMainThread) {
    ConnectionType recording_ct = *fakeConnType();
    recording_ct.postpone_update_state = recordingPostponeUpdateState;

    fakeConnection *fc = connCreateFake();
    fc->conn.type = &recording_ct;
    fc->conn.state = CONN_STATE_CONNECTED;

    client *c = (client *)zcalloc(sizeof(client));
    c->conn = &fc->conn;
    c->querybuf = sdsnew("PING");
    c->io_read_state = CLIENT_PENDING_IO;
    connSetPostponeUpdateState(c->conn, CONN_POSTPONE_READ);

    /* Off the main thread (I/O worker), parseInputBuffer() must not write
     * postpone_mask/conn->flags because the main thread owns postpone state. */
    {
        MockValkey mock;
        EXPECT_CALL(mock, inMainThread()).WillOnce(Return(0));
        resetPostponeHistory();
        parseInputBuffer(c);
    }

    EXPECT_EQ(postpone_history_len, 0);
    EXPECT_EQ(fc->postpone_state, CONN_POSTPONE_READ);

    /* On the main thread, parseInputBuffer() still sets CONN_POSTPONE_READ
     * around parsing and restores the IO-state postpone mask afterward. */
    c->io_read_state = CLIENT_IDLE;
    connSetPostponeUpdateState(c->conn, 0);
    resetPostponeHistory();
    parseInputBuffer(c);

    EXPECT_EQ(postpone_history_len, 2);
    EXPECT_EQ(postpone_history[0], CONN_POSTPONE_READ);
    EXPECT_EQ(postpone_history[1], 0);
    EXPECT_EQ(fc->postpone_state, 0);

    sdsfree(c->querybuf);
    zfree(c);
    connFreeFake(fc);
}

TEST_F(RdmaDrainTest, TrySendReadRollbackPreservesWritePostpone) {
    ConnectionType recording_ct = *fakeConnType();
    recording_ct.postpone_update_state = recordingPostponeUpdateState;

    fakeConnection *fc = connCreateFake();
    fc->conn.type = &recording_ct;
    fc->conn.state = CONN_STATE_CONNECTED;

    user dummy_user = {};
    dummy_user.flags = USER_FLAG_NOPASS;
    user *prev_default_user = DefaultUser;
    DefaultUser = &dummy_user;

    client *c = (client *)zcalloc(sizeof(client));
    c->conn = &fc->conn;
    c->io_read_state = CLIENT_IDLE;
    c->io_write_state = CLIENT_COMPLETED_IO;
    connSetPostponeUpdateState(c->conn, CONN_POSTPONE_WRITE);

    int prev_active = server.active_io_threads_num;
    server.active_io_threads_num = 2;
    testOnlyInitIOThreadQueues();
    testOnlyFillIOThreadInbox();

    /* Verify trySendReadToIOThreads() actually transitions postpone_mask to
     * READ|WRITE before enqueueing and rolls it back to WRITE on inbox full
     * (rather than returning C_ERR early before reaching spmcEnqueue()). */
    resetPostponeHistory();
    EXPECT_EQ(trySendReadToIOThreads(c), C_ERR);
    EXPECT_EQ(postpone_history_len, 2);
    EXPECT_EQ(postpone_history[0], CONN_POSTPONE_READ | CONN_POSTPONE_WRITE);
    EXPECT_EQ(postpone_history[1], CONN_POSTPONE_WRITE);
    EXPECT_EQ(c->io_read_state, CLIENT_IDLE);
    EXPECT_EQ(fc->postpone_state, CONN_POSTPONE_WRITE);
    EXPECT_TRUE(c->conn->flags & CONN_FLAG_POSTPONE_UPDATE_STATE);

    testOnlyFreeIOThreadQueues();
    server.active_io_threads_num = prev_active;
    DefaultUser = prev_default_user;
    zfree(c);
    connFreeFake(fc);
}
