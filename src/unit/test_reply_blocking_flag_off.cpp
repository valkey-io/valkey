/* Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause */
/* With bio-aof-offload-enabled no (the default), CONFIG SET appendfsync must
 * behave as in stock Valkey: the apply callback only drains the BIO fsync
 * worker when switching to always. It must not write the AOF buffer or fsync
 * the AOF on the main thread. */
#include "generated_wrappers.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>
#include <unistd.h>

extern "C" {
#include "reply_blocking.h"
#include "server.h"
#include "uncommitted_keys.h"

/* Apply callback of the "appendfsync" config (src/config.c), not in a header. */
int updateAppendFsync(const char **err);
}

class ReplyBlockingFlagOffTest : public ::testing::Test {
  protected:
    int old_aof_state;
    int old_aof_fsync;
    int old_aof_fd;
    int old_bio_offload;
    int old_aof_flush_sleep;
    mstime_t old_mstime;
    mstime_t old_aof_last_fsync;
    long long old_aof_current_size;
    long long old_aof_last_incr_size;
    long long old_aof_last_incr_fsync_offset;
    sds old_aof_buf;
    list *old_replicas;
    list *old_clients_pending_write;
    char *old_primary_host;
    serverDb **old_db;
    int old_dbnum;
    reply_blocking_t old_reply_blocking;
    char path[256];
    int fd;

    void SetUp() override {
        static char test_logfile[] = "";
        if (server.logfile == nullptr) server.logfile = test_logfile;

        old_aof_state = server.aof_state;
        old_aof_fsync = server.aof_fsync;
        old_aof_fd = server.aof_fd;
        old_bio_offload = server.bio_aof_offload_enabled;
        old_aof_flush_sleep = server.aof_flush_sleep;
        old_mstime = server.mstime;
        old_aof_last_fsync = server.aof_last_fsync;
        old_aof_current_size = server.aof_current_size;
        old_aof_last_incr_size = server.aof_last_incr_size;
        old_aof_last_incr_fsync_offset = server.aof_last_incr_fsync_offset;
        old_aof_buf = server.aof_buf;
        old_replicas = server.replicas;
        old_clients_pending_write = server.clients_pending_write;
        old_primary_host = server.primary_host;
        old_db = server.db;
        old_dbnum = server.dbnum;
        old_reply_blocking = server.reply_blocking;

        /* Stock Valkey: feature flag off (the default). */
        server.bio_aof_offload_enabled = 0;
        /* A primary with appendonly yes and a real open INCR AOF fd. */
        server.primary_host = nullptr;
        server.replicas = listCreate();
        server.clients_pending_write = listCreate();
        server.dbnum = 1;
        server.db = (serverDb **)zcalloc(sizeof(serverDb *));
        server.db[0] = (serverDb *)zcalloc(sizeof(serverDb));
        replyBlockingInitDatabase(server.db[0]);

        uncommittedKeysInitPending();
        initTaskTypes();
        server.reply_blocking.previous_acked_offset = -1;
        /* As replyBlockingInit() does: nothing tracked. */
        server.reply_blocking.func_store_blocking_offset = -1;
        server.reply_blocking.has_placeholder_responses = false;
        server.reply_blocking.clients_waiting_ack = listCreate();
        server.reply_blocking.clients_with_placeholder = listCreate();
        postCommitTaskInitLists();

        const char *tmpdir = getenv("TMPDIR");
        if (tmpdir == nullptr) tmpdir = "/tmp";
        snprintf(path, sizeof(path), "%s/dwl5-aof-XXXXXX", tmpdir);
        fd = mkstemp(path);
        ASSERT_NE(fd, -1);

        server.aof_state = AOF_ON;
        server.aof_fd = fd;
        server.aof_flush_sleep = 0;
        server.aof_current_size = 0;
        server.aof_last_incr_size = 0;
        server.aof_last_incr_fsync_offset = 0;
        /* A background fsync is not due (avoids touching the bio threads). */
        server.mstime = 1000000;
        server.aof_last_fsync = server.mstime;
        /* Commands since the last beforeSleep: still in the in-memory buffer. */
        server.aof_buf = sdsnew("*1\r\n$4\r\nPING\r\n");
    }

    void TearDown() override {
        if (server.reply_blocking.clients_waiting_ack) listRelease(server.reply_blocking.clients_waiting_ack);
        if (server.reply_blocking.clients_with_placeholder) listRelease(server.reply_blocking.clients_with_placeholder);
        uncommittedKeysCleanupPending();
        postCommitTaskCleanupLists();
        hashtableRelease(server.db[0]->uncommitted_keys);
        zfree(server.db[0]);
        zfree(server.db);
        listRelease(server.replicas);
        listRelease(server.clients_pending_write);
        sdsfree(server.aof_buf);
        close(fd);
        unlink(path);

        server.aof_state = old_aof_state;
        server.aof_fsync = old_aof_fsync;
        server.aof_fd = old_aof_fd;
        server.bio_aof_offload_enabled = old_bio_offload;
        server.aof_flush_sleep = old_aof_flush_sleep;
        server.mstime = old_mstime;
        server.aof_last_fsync = old_aof_last_fsync;
        server.aof_current_size = old_aof_current_size;
        server.aof_last_incr_size = old_aof_last_incr_size;
        server.aof_last_incr_fsync_offset = old_aof_last_incr_fsync_offset;
        server.aof_buf = old_aof_buf;
        server.replicas = old_replicas;
        server.clients_pending_write = old_clients_pending_write;
        server.primary_host = old_primary_host;
        server.db = old_db;
        server.dbnum = old_dbnum;
        server.reply_blocking = old_reply_blocking;
    }

    long long aofFileSize(void) {
        struct stat st;
        if (fstat(fd, &st) == -1) return -1;
        return (long long)st.st_size;
    }
};

/* CONFIG SET appendfsync everysec (from always) with the flag off. In stock
 * Valkey the apply callback does nothing for everysec; the buffer is written
 * by the next beforeSleep flush, which honours the everysec postpone logic. */
TEST_F(ReplyBlockingFlagOffTest, ConfigSetAppendfsyncEverysecDoesNotForceAofWrite) {
    size_t buffered = sdslen(server.aof_buf);
    ASSERT_EQ(isReplyBlockingEnabled(), 0);

    server.aof_fsync = AOF_FSYNC_EVERYSEC; /* the new value CONFIG SET stored */
    const char *err = nullptr;
    ASSERT_EQ(updateAppendFsync(&err), 1);

    /* Stock behavior: nothing written by the config apply callback. */
    EXPECT_EQ(aofFileSize(), 0) << "CONFIG SET appendfsync everysec with bio-aof-offload-enabled no "
                                   "performed a forced AOF write (flushAppendOnlyFile(1)) on the main thread";
    EXPECT_EQ(sdslen(server.aof_buf), buffered) << "the AOF buffer was drained by the config apply callback";
    EXPECT_EQ(server.aof_current_size, 0) << "aof_current_size advanced inside CONFIG SET";
}

/* Same with appendfsync no: stock Valkey never fsyncs here, and leaves the
 * write to beforeSleep. */
TEST_F(ReplyBlockingFlagOffTest, ConfigSetAppendfsyncNoDoesNotForceAofWrite) {
    size_t buffered = sdslen(server.aof_buf);
    ASSERT_EQ(isReplyBlockingEnabled(), 0);

    server.aof_fsync = AOF_FSYNC_NO;
    const char *err = nullptr;
    ASSERT_EQ(updateAppendFsync(&err), 1);

    EXPECT_EQ(aofFileSize(), 0) << "CONFIG SET appendfsync no with bio-aof-offload-enabled no "
                                   "performed a forced AOF write (flushAppendOnlyFile(1)) on the main thread";
    EXPECT_EQ(sdslen(server.aof_buf), buffered) << "the AOF buffer was drained by the config apply callback";
}
