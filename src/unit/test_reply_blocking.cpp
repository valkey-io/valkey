/* Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause */
#include "generated_wrappers.hpp"

#include <atomic>
#include <climits>
#include <cstdio>
#include <cstring>
#include <pthread.h>
#include <sys/wait.h>
#include <unistd.h>

extern "C" {
#include "bio.h"
#include "module.h"
#include "monotonic.h"
#include "reply_blocking.h"
#include "server.h"
#include "uncommitted_keys.h"

/* Forward declarations used by tests */
int updateAppendFsync(const char **err); /* config.c */
}

/* ========================= Test Helpers ========================= */

/* Mark a key dirty the way a write does: signalModifiedKey() tracks it with a
 * placeholder, and the end of the execution unit stamps the current offset. */
static void markKeyDirty(robj *key, serverDb *db) {
    trackModifiedKey(db, key);
    stampPendingUncommittedData(server.primary_repl_offset);
}

static void initTestEnv(void) {
    static char test_logfile[] = "";
    if (server.logfile == nullptr) {
        server.logfile = test_logfile;
    }
    server.bio_aof_offload_enabled = 1;
    monotonicInit();
}

/* Minimal reply-blocking initialization for tests. */
static void initReplyBlockingForTest(void) {
    uncommittedKeysInitPending();
    initTaskTypes();
    server.reply_blocking.previous_acked_offset = -1;
    server.reply_blocking.clients_waiting_ack = listCreate();
    postCommitTaskInitLists();
    server.reply_blocking.clients_blocked = 0;
    server.reply_blocking.clients_unblocked = 0;
    server.reply_blocking.clients_disconnected_before_unblocking = 0;
    server.reply_blocking.read_responses_blocked = 0;
    server.reply_blocking.write_responses_blocked = 0;
    server.reply_blocking.other_responses_blocked = 0;
    server.reply_blocking.read_responses_unblocked = 0;
    server.reply_blocking.write_responses_unblocked = 0;
    server.reply_blocking.other_responses_unblocked = 0;
    server.reply_blocking.read_responses_blocked_cumulative_time_us = 0;
    server.reply_blocking.write_responses_blocked_cumulative_time_us = 0;
    server.reply_blocking.other_responses_blocked_cumulative_time_us = 0;
    server.reply_blocking.aof_paused = false;
    server.reply_blocking.aof_paused_offset = 0;
}

static void cleanupReplyBlockingForTest(void) {
    if (server.reply_blocking.clients_waiting_ack) {
        listRelease(server.reply_blocking.clients_waiting_ack);
        server.reply_blocking.clients_waiting_ack = nullptr;
    }
    uncommittedKeysCleanupPending();
    postCommitTaskCleanupLists();
}

/* ========================= Test Fixtures ========================= */

class SyncReplicationTest : public ::testing::Test {
  protected:
    void SetUp() override {
        initTestEnv();
    }
};

class AofReplyBlockingTest : public ::testing::Test {
  protected:
    /* Saved state */
    int old_aof_state;
    int old_aof_fsync;
    long long old_fsynced_reploff;
    list *old_replicas;
    list *old_clients_pending_write;
    char *old_primary_host;
    reply_blocking_t old_reply_blocking;

    void SetUp() override {
        initTestEnv();
        old_aof_state = server.aof_state;
        old_aof_fsync = server.aof_fsync;
        old_fsynced_reploff = server.fsynced_reploff;
        old_replicas = server.replicas;
        old_clients_pending_write = server.clients_pending_write;
        old_primary_host = server.primary_host;
        old_reply_blocking = server.reply_blocking;

        server.primary_host = nullptr;
        server.clients_pending_write = listCreate();
        server.replicas = listCreate();
    }

    void TearDown() override {
        listRelease(server.clients_pending_write);
        listRelease(server.replicas);

        server.aof_state = old_aof_state;
        server.aof_fsync = old_aof_fsync;
        server.fsynced_reploff = old_fsynced_reploff;
        server.replicas = old_replicas;
        server.clients_pending_write = old_clients_pending_write;
        server.primary_host = old_primary_host;
        server.reply_blocking = old_reply_blocking;
    }
};

class UncommittedKeysTest : public ::testing::Test {
  protected:
    serverDb **old_db;
    int old_dbnum;
    char *old_primary_host;
    int old_cluster_enabled;
    long long old_previous_acked_offset;
    long long old_primary_repl_offset;

    void SetUp() override {
        initTestEnv();
        old_db = server.db;
        old_dbnum = server.dbnum;
        old_primary_host = server.primary_host;
        old_cluster_enabled = server.cluster_enabled;
        old_previous_acked_offset = server.reply_blocking.previous_acked_offset;
        old_primary_repl_offset = server.primary_repl_offset;

        server.cluster_enabled = 0;
        server.primary_host = nullptr;
        server.dbnum = 1;
        server.db = (serverDb **)zcalloc(sizeof(serverDb *));
        server.db[0] = (serverDb *)zcalloc(sizeof(serverDb));
        replyBlockingInitDatabase(server.db[0]);
        uncommittedKeysInitPending();
    }

    void TearDown() override {
        uncommittedKeysCleanupPending();
        hashtableRelease(server.db[0]->uncommitted_keys);
        zfree(server.db[0]);
        zfree(server.db);

        server.db = old_db;
        server.dbnum = old_dbnum;
        server.primary_host = old_primary_host;
        server.cluster_enabled = old_cluster_enabled;
        server.reply_blocking.previous_acked_offset = old_previous_acked_offset;
        server.primary_repl_offset = old_primary_repl_offset;
    }
};

/* ========================= Reply-Blocking Tests ========================= */

TEST_F(AofReplyBlockingTest, IsReplyBlockingEnabled) {
    initReplyBlockingForTest();

    /* Reply-blocking requires bio-aof-offload-enabled (set by initTestEnv())
     * and isAofReplyBlockingEnabled() (AOF on and appendfsync set to always). */
    server.aof_state = AOF_OFF;
    server.aof_fsync = AOF_FSYNC_EVERYSEC;
    ASSERT_EQ(isReplyBlockingEnabled(), 0);

    server.aof_state = AOF_ON;
    server.aof_fsync = AOF_FSYNC_EVERYSEC;
    ASSERT_EQ(isReplyBlockingEnabled(), 0);

    server.aof_state = AOF_ON;
    server.aof_fsync = AOF_FSYNC_ALWAYS;
    ASSERT_EQ(isReplyBlockingEnabled(), 1);

    server.aof_state = AOF_OFF;
    server.aof_fsync = AOF_FSYNC_ALWAYS;
    ASSERT_EQ(isReplyBlockingEnabled(), 0);

    cleanupReplyBlockingForTest();
}

TEST_F(SyncReplicationTest, IsPrimaryReplyBlockingEnabled) {
    initReplyBlockingForTest();
    server.aof_state = AOF_ON;
    server.aof_fsync = AOF_FSYNC_ALWAYS;

    /* Primary (not a replica) */
    server.primary_host = nullptr;
    ASSERT_EQ(isPrimaryReplyBlockingEnabled(), 1);

    /* Replica */
    server.primary_host = sdsnew("127.0.0.1");
    ASSERT_EQ(isPrimaryReplyBlockingEnabled(), 0);
    sdsfree(server.primary_host);

    /* Disabled (appendfsync != always) + primary */
    server.aof_fsync = AOF_FSYNC_EVERYSEC;
    server.primary_host = nullptr;
    ASSERT_EQ(isPrimaryReplyBlockingEnabled(), 0);

    cleanupReplyBlockingForTest();
}

TEST_F(SyncReplicationTest, ClientInitAndReset) {
    initReplyBlockingForTest();
    client *c = (client *)zcalloc(sizeof(client));
    c->reply_blocking_state.blocked_responses = nullptr;
    c->reply_blocking_state.waiting_ack_node = nullptr;
    c->reply_blocking_state.current_command_repl_offset = 0;

    /* Disabled — should be a no-op */
    server.aof_state = AOF_OFF;
    server.aof_fsync = AOF_FSYNC_EVERYSEC;
    replyBlockingClientInit(c);
    ASSERT_EQ(c->reply_blocking_state.blocked_responses, nullptr);

    /* Enabled — should initialize */
    server.aof_state = AOF_ON;
    server.aof_fsync = AOF_FSYNC_ALWAYS;
    replyBlockingClientInit(c);
    ASSERT_NE(c->reply_blocking_state.blocked_responses, nullptr);
    ASSERT_EQ(listLength(c->reply_blocking_state.blocked_responses), 0u);
    ASSERT_FALSE(c->reply_blocking_state.offset.recorded);
    ASSERT_EQ(c->reply_blocking_state.offset.reply_block, nullptr);
    ASSERT_EQ(c->reply_blocking_state.offset.byte_offset, 0u);
    ASSERT_EQ(c->reply_blocking_state.current_command_repl_offset, -1);

    /* Reset — should free */
    replyBlockingClientReset(c);
    ASSERT_EQ(c->reply_blocking_state.blocked_responses, nullptr);
    ASSERT_FALSE(c->reply_blocking_state.offset.recorded);
    ASSERT_EQ(c->reply_blocking_state.current_command_repl_offset, -1);

    server.aof_state = AOF_OFF;
    server.aof_fsync = AOF_FSYNC_EVERYSEC;
    zfree(c);
    cleanupReplyBlockingForTest();
}

TEST_F(SyncReplicationTest, IsClientReplyBufferLimited) {
    client *c = (client *)zcalloc(sizeof(client));

    /* No blocked_responses list */
    c->reply_blocking_state.blocked_responses = nullptr;
    ASSERT_FALSE(isClientReplyBufferLimited(c));

    /* Empty blocked_responses list */
    c->reply_blocking_state.blocked_responses = listCreate();
    ASSERT_FALSE(isClientReplyBufferLimited(c));

    /* Non-empty blocked_responses list */
    blockedResponse *br = (blockedResponse *)zcalloc(sizeof(blockedResponse));
    br->primary_repl_offset = 100;
    br->disallowed_byte_offset = 0;
    br->disallowed_reply_block = nullptr;
    listAddNodeTail(c->reply_blocking_state.blocked_responses, br);
    ASSERT_TRUE(isClientReplyBufferLimited(c));

    listSetFreeMethod(c->reply_blocking_state.blocked_responses, zfree);
    listRelease(c->reply_blocking_state.blocked_responses);
    zfree(c);
}

/* Verify that clientHasPendingReplies uses bufpos (not data_len) when
 * comparing against the blocked response's disallowed_byte_offset.
 *
 * With copy avoidance, encoded reply buffers contain payload headers +
 * bulk-string references.  The io_last_written.data_len tracks the total
 * *decoded* data written to the socket (i.e. RESP bytes on the wire)
 * which can be larger than the encoded buffer position (bufpos).
 * Using data_len for the comparison would cause the response to appear
 * "fully written" prematurely, releasing the blocked reply before the
 * reply-blocking provider acknowledges the write. */
TEST_F(SyncReplicationTest, ClientHasPendingRepliesUsesBufposNotDataLen) {
    client *c = (client *)zcalloc(sizeof(client));
    c->reply = listCreate();
    c->repl_data = nullptr;
    c->slot_migration_job = nullptr;
    c->raw_flag1 = 0;
    c->raw_flag2 = 0;

    /* Set up a blocked response at offset 100 in c->buf (no reply block) */
    c->reply_blocking_state.blocked_responses = listCreate();
    listSetFreeMethod(c->reply_blocking_state.blocked_responses, zfree);

    blockedResponse *br = (blockedResponse *)zcalloc(sizeof(blockedResponse));
    br->primary_repl_offset = 500;
    br->disallowed_byte_offset = 100;
    br->disallowed_reply_block = nullptr;
    listAddNodeTail(c->reply_blocking_state.blocked_responses, br);

    /* Simulate: 200 bytes in the static buffer, no reply list entries */
    c->bufpos = 200;

    /* Case 1: bufpos < disallowed_byte_offset  =>  has pending replies
     * (the write hasn't reached the blocked boundary yet) */
    c->io_last_written.buf = nullptr;
    c->io_last_written.bufpos = 50;
    c->io_last_written.data_len = 50;
    ASSERT_TRUE(clientHasPendingReplies(c));

    /* Case 2: bufpos == disallowed_byte_offset  =>  no pending replies
     * (the write has exactly reached the blocked boundary) */
    c->io_last_written.bufpos = 100;
    c->io_last_written.data_len = 100;
    ASSERT_FALSE(clientHasPendingReplies(c));

    /* Case 3: copy-avoidance scenario. bufpos is still below the boundary
     * (e.g. 80, because the encoded buffer is compact), while data_len is above
     * it (e.g. 120, because the decoded RESP on the wire is larger).
     * Comparing against bufpos keeps the reply pending instead of releasing it
     * early. */
    c->io_last_written.bufpos = 80;
    c->io_last_written.data_len = 120;
    ASSERT_TRUE(clientHasPendingReplies(c));

    listRelease(c->reply_blocking_state.blocked_responses);
    listRelease(c->reply);
    zfree(c);
}

/* ========================= AOF Reply-Blocking Tests ========================= */

TEST_F(AofReplyBlockingTest, AofReplyBlockingDisabledWhenAofOff) {
    initReplyBlockingForTest();

    server.aof_state = AOF_OFF;
    server.aof_fsync = AOF_FSYNC_EVERYSEC;
    ASSERT_FALSE(isAofReplyBlockingEnabled());

    cleanupReplyBlockingForTest();
}

TEST_F(AofReplyBlockingTest, AofReplyBlockingEnabledOnlyWhenAlwaysFsync) {
    initReplyBlockingForTest();

    /* AOF reply-blocking is only enabled when AOF is on AND appendfsync is always */
    server.aof_state = AOF_ON;
    server.aof_fsync = AOF_FSYNC_ALWAYS;
    ASSERT_TRUE(isAofReplyBlockingEnabled());

    /* Not enabled with other fsync policies */
    server.aof_fsync = AOF_FSYNC_EVERYSEC;
    ASSERT_FALSE(isAofReplyBlockingEnabled());

    server.aof_fsync = AOF_FSYNC_NO;
    ASSERT_FALSE(isAofReplyBlockingEnabled());

    cleanupReplyBlockingForTest();
}

TEST_F(AofReplyBlockingTest, DurablyCommittedOffsetTracksPrimaryWhenAofDisabled) {
    initReplyBlockingForTest();

    /* When fsync != always, AOF reply-blocking is disabled so the durably
     * committed offset just tracks primary_repl_offset (no gating). */
    server.aof_state = AOF_ON;
    server.aof_fsync = AOF_FSYNC_EVERYSEC;
    server.primary_repl_offset = 500;
    ASSERT_EQ(getDurablyCommittedOffset(), 500);

    server.aof_fsync = AOF_FSYNC_NO;
    server.primary_repl_offset = 700;
    ASSERT_EQ(getDurablyCommittedOffset(), 700);

    cleanupReplyBlockingForTest();
}

TEST_F(AofReplyBlockingTest, AofReplyBlockingPauseAndResume) {
    initReplyBlockingForTest();

    server.aof_state = AOF_ON;
    server.aof_fsync = AOF_FSYNC_ALWAYS;
    server.primary_repl_offset = 300;
    __atomic_store_n(&server.fsynced_reploff_pending, (long long)300, __ATOMIC_RELAXED);
    server.fsynced_reploff = 300;

    /* Before pause: durably committed offset = 300 (fsynced) */
    ASSERT_EQ(getDurablyCommittedOffset(), 300);

    /* Pause: durably committed offset should be frozen at 300 (the offset
     * at pause time). New writes that advance primary_repl_offset past 300
     * will block, but already-acknowledged data remains unblocked. */
    pauseAofReplyBlocking();
    ASSERT_TRUE(server.reply_blocking.aof_paused);
    ASSERT_EQ(getDurablyCommittedOffset(), 300);

    /* Advance primary_repl_offset and fsynced_reploff_pending — durably
     * committed offset stays frozen at the pause-time snapshot regardless. */
    server.primary_repl_offset = 500;
    __atomic_store_n(&server.fsynced_reploff_pending, (long long)450, __ATOMIC_RELAXED);
    ASSERT_EQ(getDurablyCommittedOffset(), 300);

    /* Resume: durably committed offset should now reflect the live
     * fsynced_reploff_pending value, demonstrating that the live offset is
     * consulted again post-resume. */
    server.reply_blocking.previous_acked_offset = -1;
    resumeAofReplyBlocking();
    ASSERT_FALSE(server.reply_blocking.aof_paused);
    ASSERT_EQ(getDurablyCommittedOffset(), 450);

    cleanupReplyBlockingForTest();
}


/* ========================= UncommittedKeys Tests ========================= */

TEST_F(UncommittedKeysTest, HandleAndPurgeUncommittedKey) {
    robj *key_obj = createStringObject("key", 3);
    sds key = (sds)objectGetVal(key_obj);
    long long offset = 10;
    server.primary_repl_offset = offset;
    markKeyDirty(key_obj, server.db[0]);

    /* Key should be in uncommitted set */
    ASSERT_EQ(hashtableSize(server.db[0]->uncommitted_keys), 1u);

    /* Not yet acked — should return the offset */
    server.reply_blocking.previous_acked_offset = 5;
    ASSERT_EQ(getUncommittedKeyOffset(key, server.db[0], server.reply_blocking.previous_acked_offset), offset);
    ASSERT_EQ(hashtableSize(server.db[0]->uncommitted_keys), 1u);

    /* Acked — should return -1 (key is committed) */
    server.reply_blocking.previous_acked_offset = 10;
    ASSERT_EQ(getUncommittedKeyOffset(key, server.db[0], server.reply_blocking.previous_acked_offset), -1);
    /* Key still in hashtable — drainCommittedKeys handles cleanup */
    ASSERT_EQ(hashtableSize(server.db[0]->uncommitted_keys), 1u);

    /* drainCommittedKeys removes it */
    drainCommittedKeys(10);
    ASSERT_EQ(hashtableSize(server.db[0]->uncommitted_keys), 0u);

    decrRefCount(key_obj);
}

TEST_F(UncommittedKeysTest, MultipleKeysTracked) {
    robj *k1 = createStringObject("key1", 4);
    robj *k2 = createStringObject("key2", 4);

    server.primary_repl_offset = 10;
    markKeyDirty(k1, server.db[0]);
    server.primary_repl_offset = 20;
    markKeyDirty(k2, server.db[0]);

    ASSERT_EQ(hashtableSize(server.db[0]->uncommitted_keys), 2u);

    /* Ack up to 10 — key1 is committed, key2 is not */
    server.reply_blocking.previous_acked_offset = 10;
    ASSERT_EQ(getUncommittedKeyOffset((sds)objectGetVal(k1), server.db[0], server.reply_blocking.previous_acked_offset), -1);
    ASSERT_EQ(getUncommittedKeyOffset((sds)objectGetVal(k2), server.db[0], server.reply_blocking.previous_acked_offset), 20);

    /* drainCommittedKeys removes key1 */
    drainCommittedKeys(10);
    ASSERT_EQ(hashtableSize(server.db[0]->uncommitted_keys), 1u);

    /* Ack up to 20 — key2 also committed */
    server.reply_blocking.previous_acked_offset = 20;
    ASSERT_EQ(getUncommittedKeyOffset((sds)objectGetVal(k2), server.db[0], server.reply_blocking.previous_acked_offset), -1);
    drainCommittedKeys(20);
    ASSERT_EQ(hashtableSize(server.db[0]->uncommitted_keys), 0u);

    decrRefCount(k1);
    decrRefCount(k2);
}

TEST_F(UncommittedKeysTest, KeyOffsetUpdatedOnRewrite) {
    robj *key_obj = createStringObject("key", 3);

    server.primary_repl_offset = 10;
    markKeyDirty(key_obj, server.db[0]);
    ASSERT_EQ(hashtableSize(server.db[0]->uncommitted_keys), 1u);

    /* Rewrite same key at higher offset */
    server.primary_repl_offset = 50;
    markKeyDirty(key_obj, server.db[0]);
    ASSERT_EQ(hashtableSize(server.db[0]->uncommitted_keys), 1u);

    /* Old offset acked but new offset not */
    server.reply_blocking.previous_acked_offset = 10;
    ASSERT_EQ(getUncommittedKeyOffset((sds)objectGetVal(key_obj), server.db[0], server.reply_blocking.previous_acked_offset), 50);

    decrRefCount(key_obj);
}

TEST_F(UncommittedKeysTest, NonexistentKeyReturnsNegativeOne) {
    sds missing = sdsnew("nonexistent");
    server.reply_blocking.previous_acked_offset = 0;
    ASSERT_EQ(getUncommittedKeyOffset(missing, server.db[0], server.reply_blocking.previous_acked_offset), -1);
    sdsfree(missing);
}

TEST_F(UncommittedKeysTest, HasUncommittedKeysAcrossDBs) {
    /* No uncommitted keys initially */
    ASSERT_EQ(hasUncommittedKeys(), 0);

    robj *key_obj = createStringObject("key", 3);
    server.primary_repl_offset = 10;
    markKeyDirty(key_obj, server.db[0]);
    ASSERT_EQ(hasUncommittedKeys(), 1);

    /* Purge it */
    server.reply_blocking.previous_acked_offset = 10;
    drainCommittedKeys(10);
    ASSERT_EQ(hasUncommittedKeys(), 0);

    decrRefCount(key_obj);
}

TEST_F(UncommittedKeysTest, GetNumberOfUncommittedKeys) {
    ASSERT_EQ(getNumberOfUncommittedKeys(), 0u);

    robj *k1 = createStringObject("a", 1);
    robj *k2 = createStringObject("b", 1);
    robj *k3 = createStringObject("c", 1);

    server.primary_repl_offset = 10;
    markKeyDirty(k1, server.db[0]);
    markKeyDirty(k2, server.db[0]);
    markKeyDirty(k3, server.db[0]);

    ASSERT_EQ(getNumberOfUncommittedKeys(), 3u);

    decrRefCount(k1);
    decrRefCount(k2);
    decrRefCount(k3);
}

TEST_F(UncommittedKeysTest, DrainCommittedKeysRemovesCommitted) {
    robj *k1 = createStringObject("key1", 4);
    robj *k2 = createStringObject("key2", 4);
    robj *k3 = createStringObject("key3", 4);

    server.primary_repl_offset = 10;
    markKeyDirty(k1, server.db[0]);
    server.primary_repl_offset = 20;
    markKeyDirty(k2, server.db[0]);
    server.primary_repl_offset = 30;
    markKeyDirty(k3, server.db[0]);

    ASSERT_EQ(hashtableSize(server.db[0]->uncommitted_keys), 3u);

    /* Drain up to offset 20 — key1 and key2 should be removed */
    drainCommittedKeys(20);
    ASSERT_EQ(hashtableSize(server.db[0]->uncommitted_keys), 1u);

    /* key3 should still be present */
    void *found = nullptr;
    ASSERT_TRUE(hashtableFind(server.db[0]->uncommitted_keys,
                              (sds)objectGetVal(k3), &found));

    /* Drain up to 30 — key3 removed */
    drainCommittedKeys(30);
    ASSERT_EQ(hashtableSize(server.db[0]->uncommitted_keys), 0u);

    decrRefCount(k1);
    decrRefCount(k2);
    decrRefCount(k3);
}

TEST_F(UncommittedKeysTest, DrainPreservesReDirtiedKey) {
    robj *key_obj = createStringObject("hotkey", 6);

    /* Write at offset 10 */
    server.primary_repl_offset = 10;
    markKeyDirty(key_obj, server.db[0]);

    /* Re-dirty at offset 50 */
    server.primary_repl_offset = 50;
    markKeyDirty(key_obj, server.db[0]);

    ASSERT_EQ(hashtableSize(server.db[0]->uncommitted_keys), 1u);

    /* Drain up to 10 — key should NOT be removed because it was re-dirtied at 50 */
    drainCommittedKeys(10);
    ASSERT_EQ(hashtableSize(server.db[0]->uncommitted_keys), 1u);

    /* Drain up to 50 — now it should be removed */
    drainCommittedKeys(50);
    ASSERT_EQ(hashtableSize(server.db[0]->uncommitted_keys), 0u);

    decrRefCount(key_obj);
}

TEST_F(UncommittedKeysTest, DrainClearsDirtyDbOffset) {
    server.db[0]->dirty_repl_offset = 100;

    /* Drain below the DB offset — should not clear */
    drainCommittedKeys(50);
    ASSERT_EQ(server.db[0]->dirty_repl_offset, 100);

    /* Drain at the DB offset — should clear */
    drainCommittedKeys(100);
    ASSERT_EQ(server.db[0]->dirty_repl_offset, -1);
}

TEST_F(UncommittedKeysTest, DrainEmptyHashtableIsNoop) {
    ASSERT_EQ(hashtableSize(server.db[0]->uncommitted_keys), 0u);
    drainCommittedKeys(1000); /* Should not crash */
    ASSERT_EQ(hashtableSize(server.db[0]->uncommitted_keys), 0u);
}


/* ========================= Function Store Tests ========================= */

TEST_F(SyncReplicationTest, FunctionStoreUncommittedTracking) {
    server.reply_blocking.previous_acked_offset = 0;

    /* Not uncommitted initially */
    ASSERT_FALSE(isUncommittedFunctionStore());

    /* Mark uncommitted */
    server.execution_nesting = 0;
    server.primary_repl_offset = 100;
    handleUncommittedFunctionStore();
    ASSERT_TRUE(isUncommittedFunctionStore());
    ASSERT_EQ(getFuncStoreBlockingOffset(), 100);

    /* After acking, it should no longer be uncommitted */
    server.reply_blocking.previous_acked_offset = 100;
    ASSERT_FALSE(isUncommittedFunctionStore());
}

/* ========================= INFO String Test ========================= */

TEST_F(SyncReplicationTest, GenInfoStringDisabled) {
    server.aof_state = AOF_OFF;
    server.aof_fsync = AOF_FSYNC_EVERYSEC;
    sds info = sdsempty();
    info = genReplyBlockingInfoString(info);
    ASSERT_NE(strstr(info, "reply_blocking_enabled:0"), nullptr);
    sdsfree(info);
}

TEST_F(SyncReplicationTest, GenInfoStringEnabled) {
    initReplyBlockingForTest();
    server.aof_state = AOF_ON;
    server.aof_fsync = AOF_FSYNC_ALWAYS;
    server.reply_blocking.read_responses_blocked = 5;
    server.reply_blocking.write_responses_blocked = 3;
    server.reply_blocking.previous_acked_offset = 42;
    server.primary_repl_offset = 100;

    sds info = sdsempty();
    info = genReplyBlockingInfoString(info);
    ASSERT_NE(strstr(info, "reply_blocking_enabled:1"), nullptr);
    ASSERT_NE(strstr(info, "reply_blocking_read_blocked_count:5"), nullptr);
    ASSERT_NE(strstr(info, "reply_blocking_write_blocked_count:3"), nullptr);
    ASSERT_NE(strstr(info, "reply_blocking_previous_acked_offset:42"), nullptr);
    ASSERT_NE(strstr(info, "reply_blocking_primary_repl_offset:100"), nullptr);

    sdsfree(info);
    server.aof_state = AOF_OFF;
    server.aof_fsync = AOF_FSYNC_EVERYSEC;
    cleanupReplyBlockingForTest();
}

/* ========================= Command Hook Tests ========================= */

/* Fixture for tests that need full reply-blocking init (replyBlockingInit)
 * plus database and client setup. */
class FullReplyBlockingTest : public ::testing::Test {
  protected:
    serverDb **old_db;
    int old_dbnum;
    char *old_primary_host;
    int old_cluster_enabled;
    long long old_primary_repl_offset;
    int old_get_ack;
    list *old_replicas;
    list *old_clients_pending_write;
    int old_aof_state;
    int old_aof_fsync;
    long long old_fsynced_reploff;
    reply_blocking_t old_reply_blocking;
    list *old_monitors;

    void SetUp() override {
        initTestEnv();
        old_db = server.db;
        old_dbnum = server.dbnum;
        old_primary_host = server.primary_host;
        old_cluster_enabled = server.cluster_enabled;
        old_primary_repl_offset = server.primary_repl_offset;
        old_get_ack = server.get_ack_from_replicas;
        old_replicas = server.replicas;
        old_clients_pending_write = server.clients_pending_write;
        old_aof_state = server.aof_state;
        old_aof_fsync = server.aof_fsync;
        old_fsynced_reploff = server.fsynced_reploff;
        old_reply_blocking = server.reply_blocking;
        old_monitors = server.monitors;

        server.cluster_enabled = 0;
        server.primary_host = nullptr;
        server.clients_pending_write = listCreate();
        server.monitors = listCreate();
        server.dbnum = 1;
        server.db = (serverDb **)zcalloc(sizeof(serverDb *));
        server.db[0] = (serverDb *)zcalloc(sizeof(serverDb));
        replyBlockingInitDatabase(server.db[0]);

        server.aof_state = AOF_ON;
        server.aof_fsync = AOF_FSYNC_ALWAYS;
        replyBlockingInit();
    }

    void TearDown() override {
        replyBlockingCleanup();
        listRelease(server.clients_pending_write);
        listRelease(server.monitors);
        hashtableRelease(server.db[0]->uncommitted_keys);
        zfree(server.db[0]);
        zfree(server.db);

        server.db = old_db;
        server.dbnum = old_dbnum;
        server.primary_host = old_primary_host;
        server.cluster_enabled = old_cluster_enabled;
        server.primary_repl_offset = old_primary_repl_offset;
        server.get_ack_from_replicas = old_get_ack;
        server.replicas = old_replicas;
        server.clients_pending_write = old_clients_pending_write;
        server.aof_state = old_aof_state;
        server.aof_fsync = old_aof_fsync;
        server.fsynced_reploff = old_fsynced_reploff;
        server.reply_blocking = old_reply_blocking;
        server.monitors = old_monitors;
    }
};

TEST_F(SyncReplicationTest, SyncReplicationInitSetsDefaults) {
    /* initReplyBlockingForTest() approximates replyBlockingInit(); verify fields */
    initReplyBlockingForTest();

    ASSERT_NE(server.reply_blocking.clients_waiting_ack, nullptr);
    ASSERT_EQ(listLength(server.reply_blocking.clients_waiting_ack), 0u);
    ASSERT_EQ(server.reply_blocking.previous_acked_offset, -1);
    ASSERT_EQ(server.reply_blocking.clients_blocked, 0u);
    ASSERT_EQ(server.reply_blocking.clients_unblocked, 0u);
    ASSERT_EQ(server.reply_blocking.clients_disconnected_before_unblocking, 0u);
    ASSERT_EQ(server.reply_blocking.read_responses_blocked, 0u);
    ASSERT_EQ(server.reply_blocking.write_responses_blocked, 0u);
    ASSERT_EQ(server.reply_blocking.other_responses_blocked, 0u);

    cleanupReplyBlockingForTest();
}

TEST_F(FullReplyBlockingTest, BeforeCommandTrackReplOffset) {
    client *c = (client *)zcalloc(sizeof(client));
    replyBlockingClientInit(c);

    struct serverCommand readonly_cmd;
    memset(&readonly_cmd, 0, sizeof(readonly_cmd));
    readonly_cmd.declared_name = "get";
    readonly_cmd.flags = CMD_READONLY;
    c->cmd = &readonly_cmd;

    server.primary_repl_offset = 500;
    recordReplOffsetBaseline(c);

    /* pre_call_replication_offset should be snapshotted */
    ASSERT_EQ(server.reply_blocking.pre_call_replication_offset, 500);

    replyBlockingClientReset(c);
    zfree(c);
}

TEST_F(SyncReplicationTest, PreCommandExecReplyBlockingDisabled) {
    struct serverCommand readonly_cmd;
    memset(&readonly_cmd, 0, sizeof(readonly_cmd));
    readonly_cmd.declared_name = "get";
    readonly_cmd.flags = CMD_READONLY;

    list *old_monitors = server.monitors;
    server.monitors = listCreate();

    client *c = (client *)zcalloc(sizeof(client));
    c->cmd = &readonly_cmd;
    c->reply_blocking_state.current_command_repl_offset = 123;
    server.aof_state = AOF_OFF;
    server.aof_fsync = AOF_FSYNC_EVERYSEC;
    server.primary_repl_offset = 555;

    beginCommandReplyBlocking(c);
    /* beginCommandReplyBlocking always resets current_command_repl_offset to -1 */
    ASSERT_EQ(c->reply_blocking_state.current_command_repl_offset, -1);
    /* pre_command_replication_offset is always snapshotted */
    ASSERT_EQ(server.reply_blocking.pre_command_replication_offset, 555);

    zfree(c);
    listRelease(server.monitors);
    server.monitors = old_monitors;
}

TEST_F(FullReplyBlockingTest, PreCommandExecReplyBlockingEnabledOnPrimary) {
    struct serverCommand readonly_cmd;
    memset(&readonly_cmd, 0, sizeof(readonly_cmd));
    readonly_cmd.declared_name = "get";
    readonly_cmd.flags = CMD_READONLY;

    client *c = (client *)zcalloc(sizeof(client));
    replyBlockingClientInit(c);
    c->cmd = &readonly_cmd;
    c->bufpos = 7;
    c->reply_blocking_state.current_command_repl_offset = 88;
    server.primary_repl_offset = 1234;

    beginCommandReplyBlocking(c);
    /* current_command_repl_offset should be reset to -1 */
    ASSERT_EQ(c->reply_blocking_state.current_command_repl_offset, -1);
    /* Pre-execution position should be tracked */
    ASSERT_TRUE(c->reply_blocking_state.offset.recorded);
    ASSERT_EQ(c->reply_blocking_state.offset.reply_block, nullptr);
    ASSERT_EQ(c->reply_blocking_state.offset.byte_offset, 7u);
    ASSERT_EQ(server.reply_blocking.pre_command_replication_offset, 1234);

    replyBlockingClientReset(c);
    zfree(c);
}

/* A modified key carries the LLONG_MAX placeholder until its execution unit
 * ends, so a read can never see it as committed; the stamp sets the offset. */
TEST_F(FullReplyBlockingTest, ModifiedKeyCarriesPlaceholderUntilStamped) {
    robj *key_obj = createStringObject("multi-key", 9);
    server.reply_blocking.previous_acked_offset = 0;

    trackModifiedKey(server.db[0], key_obj);
    ASSERT_TRUE(hasPendingUncommittedData());
    ASSERT_EQ(hashtableSize(server.db[0]->uncommitted_keys), 1u);
    ASSERT_EQ(getUncommittedKeyOffset((sds)objectGetVal(key_obj), server.db[0], server.reply_blocking.previous_acked_offset), LLONG_MAX);

    /* Modifying it again in the same unit adds no second pending record. */
    trackModifiedKey(server.db[0], key_obj);

    stampPendingUncommittedData(100);
    ASSERT_FALSE(hasPendingUncommittedData());
    ASSERT_EQ(hashtableSize(server.db[0]->uncommitted_keys), 1u);
    ASSERT_EQ(getUncommittedKeyOffset((sds)objectGetVal(key_obj), server.db[0], server.reply_blocking.previous_acked_offset), 100);

    decrRefCount(key_obj);
}

/* A key looked up by the running command raises the reply offset of
 * server.current_client to the key's or its database's uncommitted offset,
 * but only for a tracked command and only while the offset is not durable. */
TEST_F(FullReplyBlockingTest, KeyReadRaisesCurrentClientOffset) {
    client *old_current_client = server.current_client;
    client *c = (client *)zcalloc(sizeof(client));
    replyBlockingClientInit(c);
    robj *dirty = createStringObject("dirty", 5);
    robj *clean = createStringObject("clean", 5);
    server.reply_blocking.previous_acked_offset = 50;
    server.primary_repl_offset = 100;
    markKeyDirty(dirty, server.db[0]);

    /* No client command running: nothing to attribute the read to. */
    server.current_client = nullptr;
    replyBlockingTrackKeyRead(server.db[0], dirty);

    /* Not tracked for reply blocking (no recorded start position). */
    server.current_client = c;
    replyBlockingTrackKeyRead(server.db[0], dirty);
    ASSERT_EQ(c->reply_blocking_state.current_command_repl_offset, -1);

    c->reply_blocking_state.offset.recorded = true;
    replyBlockingTrackKeyRead(server.db[0], clean);
    ASSERT_EQ(c->reply_blocking_state.current_command_repl_offset, -1);
    replyBlockingTrackKeyRead(server.db[0], dirty);
    ASSERT_EQ(c->reply_blocking_state.current_command_repl_offset, 100);

    /* A dirty database (FLUSHDB, SWAPDB) holds reads of any key in it. */
    server.db[0]->dirty_repl_offset = 120;
    replyBlockingTrackKeyRead(server.db[0], clean);
    ASSERT_EQ(c->reply_blocking_state.current_command_repl_offset, 120);

    /* Reads never lower the offset, and durable offsets don't raise it. */
    replyBlockingTrackKeyRead(server.db[0], dirty);
    ASSERT_EQ(c->reply_blocking_state.current_command_repl_offset, 120);
    c->reply_blocking_state.current_command_repl_offset = -1;
    server.reply_blocking.previous_acked_offset = 120;
    replyBlockingTrackKeyRead(server.db[0], dirty);
    replyBlockingTrackKeyRead(server.db[0], clean);
    ASSERT_EQ(c->reply_blocking_state.current_command_repl_offset, -1);

    server.current_client = old_current_client;
    replyBlockingClientReset(c);
    zfree(c);
    decrRefCount(dirty);
    decrRefCount(clean);
}

/* A command that is not tracked for reply blocking (an admin command such as
 * REPLCONF) is never held, even when the offset moved while it ran. */
TEST_F(FullReplyBlockingTest, UntrackedCommandIsNeverHeld) {
    struct serverCommand admin_cmd = {};
    admin_cmd.declared_name = (char *)"replconf";
    admin_cmd.flags = CMD_ADMIN;
    client *c = (client *)zcalloc(sizeof(client));
    replyBlockingClientInit(c);
    c->cmd = &admin_cmd;

    server.reply_blocking.previous_acked_offset = 50;
    server.primary_repl_offset = 100;
    beginCommandReplyBlocking(c);
    ASSERT_FALSE(c->reply_blocking_state.offset.recorded);
    server.primary_repl_offset = 110;
    c->reply_blocking_state.current_command_repl_offset = 110;
    finalizeCommandReplyBlocking(c);
    ASSERT_EQ(listLength(server.reply_blocking.clients_waiting_ack), 0u);
    ASSERT_EQ(listLength(c->reply_blocking_state.blocked_responses), 0u);

    replyBlockingClientReset(c);
    zfree(c);
}

/* The end-to-end blocking and unblocking flow needs putClientInPendingWriteQueue,
 * which needs a client registered with the event loop, so it is not a unit test.
 * The blocking path is covered by the MultiExecDefersDirtyKeys test above and
 * the full flow by tests/unit/reply-blocking.tcl. */

/* ========================= Additional Coverage Tests ========================= */

TEST_F(SyncReplicationTest, UpdateFuncStoreBlockingOffsetForWrite) {
    server.reply_blocking.func_store_blocking_offset = -1;
    server.reply_blocking.processed_func_write_in_transaction = false;

    /* Should not update when no func write was processed in transaction */
    updateFuncStoreBlockingOffsetForWrite(200);
    ASSERT_EQ(server.reply_blocking.func_store_blocking_offset, -1);

    /* Should update when processed_func_write_in_transaction is set */
    server.reply_blocking.processed_func_write_in_transaction = true;
    updateFuncStoreBlockingOffsetForWrite(200);
    ASSERT_EQ(server.reply_blocking.func_store_blocking_offset, 200);
    ASSERT_FALSE(server.reply_blocking.processed_func_write_in_transaction);
}

/* Test handleUncommittedFunctionStore inside vs outside a transaction */
TEST_F(SyncReplicationTest, HandleUncommittedFunctionStoreInsideTransaction) {
    server.reply_blocking.processed_func_write_in_transaction = false;
    server.reply_blocking.func_store_blocking_offset = -1;

    /* Inside a transaction (execution_nesting > 0): should only set the flag */
    server.execution_nesting = 1;
    server.primary_repl_offset = 300;
    handleUncommittedFunctionStore();
    ASSERT_TRUE(server.reply_blocking.processed_func_write_in_transaction);
    ASSERT_EQ(server.reply_blocking.func_store_blocking_offset, -1);

    /* Outside a transaction: should set the blocking offset directly */
    server.execution_nesting = 0;
    server.reply_blocking.processed_func_write_in_transaction = false;
    server.primary_repl_offset = 400;
    handleUncommittedFunctionStore();
    ASSERT_FALSE(server.reply_blocking.processed_func_write_in_transaction);
    ASSERT_EQ(server.reply_blocking.func_store_blocking_offset, 400);
}

/* Test notifyReplyBlockingProgress when reply blocking is disabled */
TEST_F(SyncReplicationTest, NotifyReplyBlockingProgressNoOpWhenDisabled) {
    server.aof_state = AOF_OFF;
    server.aof_fsync = AOF_FSYNC_EVERYSEC;
    server.primary_host = nullptr;
    long long old_offset = server.reply_blocking.previous_acked_offset;
    notifyReplyBlockingProgress();
    /* Should be a no-op */
    ASSERT_EQ(server.reply_blocking.previous_acked_offset, old_offset);
}

TEST_F(SyncReplicationTest, NotifyReplyBlockingProgressNoOpWhenReplica) {
    server.aof_state = AOF_ON;
    server.aof_fsync = AOF_FSYNC_ALWAYS;
    server.primary_host = sdsnew("127.0.0.1");
    long long old_offset = server.reply_blocking.previous_acked_offset;
    notifyReplyBlockingProgress();
    ASSERT_EQ(server.reply_blocking.previous_acked_offset, old_offset);
    sdsfree(server.primary_host);
    server.primary_host = nullptr;
    server.aof_state = AOF_OFF;
    server.aof_fsync = AOF_FSYNC_EVERYSEC;
}


/* Test that keyspace notify task copies the event string so it doesn't
 * become a dangling pointer when the caller frees the original. */
TEST_F(FullReplyBlockingTest, KeyspaceNotifyTaskCopiesEventString) {
    /* Create a mutable event string that we'll free after registering the task */
    char *event = (char *)zmalloc(16);
    strcpy(event, "set");

    robj *key_obj = createStringObject("mykey", 5);

    /* Register the task — this should copy the event string */
    server.current_client = nullptr;   /* simulate background task */
    server.executing_client = nullptr; /* ack-time execution has no running command */
    server.primary_repl_offset = 100;
    bool registered = replyBlockingRegisterPostCommitTask(
        POST_COMMIT_KEYSPACE_NOTIFY_TASK,
        (void *)(long long)NOTIFY_GENERIC, /* type */
        (void *)event,                     /* event string — will be freed below */
        (void *)key_obj,                   /* key */
        (void *)(long long)0               /* dbid */
    );
    ASSERT_TRUE(registered);

    /* Free the original event string — this would cause a dangling pointer
     * if the task didn't copy it */
    zfree(event);

    /* The task should still be valid and executable without crash once it is
     * certified and executed at offset 120: its event string is an independent
     * copy. */
    /* A background task (active expiry, eviction) registers before its DEL is
     * propagated, so it must wait for the end of the unit like any other. */
    ASSERT_EQ(listLength(server.reply_blocking.tasks_waiting_ack[POST_COMMIT_KEYSPACE_NOTIFY_TASK]), 0u);
    ASSERT_TRUE(hasPendingDeferredTasks());
    server.primary_repl_offset = 120; /* the DEL propagated */
    certifyPendingDeferredTasks();
    ASSERT_FALSE(hasPendingDeferredTasks());
    ASSERT_EQ(listLength(server.reply_blocking.tasks_waiting_ack[POST_COMMIT_KEYSPACE_NOTIFY_TASK]), 1u);
    executeDeferredTasksForAck(100);
    ASSERT_EQ(listLength(server.reply_blocking.tasks_waiting_ack[POST_COMMIT_KEYSPACE_NOTIFY_TASK]), 1u);
    executeDeferredTasksForAck(120);
    ASSERT_EQ(listLength(server.reply_blocking.tasks_waiting_ack[POST_COMMIT_KEYSPACE_NOTIFY_TASK]), 0u);

    decrRefCount(key_obj);
}

TEST_F(FullReplyBlockingTest, RegisterPostCommitTaskRejectsInvalidType) {
    server.primary_repl_offset = 100;

    ASSERT_FALSE(replyBlockingRegisterPostCommitTask(-1, (void *)0));

    ASSERT_FALSE(replyBlockingRegisterPostCommitTask(POST_COMMIT_TASK_TYPE_MAX, (void *)0));

    ASSERT_FALSE(replyBlockingRegisterPostCommitTask(POST_COMMIT_TASK_TYPE_MAX + 1, (void *)0));
}

TEST_F(SyncReplicationTest, ClientInitIdempotent) {
    initReplyBlockingForTest();
    server.aof_state = AOF_ON;
    server.aof_fsync = AOF_FSYNC_ALWAYS;

    client *c = (client *)zcalloc(sizeof(client));
    c->reply_blocking_state.blocked_responses = nullptr;

    replyBlockingClientInit(c);
    list *first_list = c->reply_blocking_state.blocked_responses;
    ASSERT_NE(first_list, nullptr);

    /* Calling init again should be a no-op — should NOT create a new list */
    replyBlockingClientInit(c);
    ASSERT_EQ(c->reply_blocking_state.blocked_responses, first_list);

    replyBlockingClientReset(c);
    server.aof_state = AOF_OFF;
    server.aof_fsync = AOF_FSYNC_EVERYSEC;
    zfree(c);
    cleanupReplyBlockingForTest();
}

/* ========================= Replica Send Limit Tests ========================= */

/* Build a two-block replication buffer by hand: block A covers offsets
 * [1, a_used], block B covers [a_used+1, a_used+b_used]. Returns the list;
 * caller frees with listRelease (free method set). */
static list *makeTwoBlockReplBuffer(size_t a_used, size_t b_used, replBufBlock **a_out, replBufBlock **b_out) {
    list *blocks = listCreate();
    listSetFreeMethod(blocks, zfree);
    replBufBlock *a = (replBufBlock *)zcalloc(sizeof(replBufBlock) + a_used);
    a->size = a_used;
    a->used = a_used;
    a->repl_offset = 1;
    a->refcount = 1;
    replBufBlock *b = (replBufBlock *)zcalloc(sizeof(replBufBlock) + b_used);
    b->size = b_used;
    b->used = b_used;
    b->repl_offset = (long long)a_used + 1;
    b->refcount = 1;
    listAddNodeTail(blocks, a);
    listAddNodeTail(blocks, b);
    *a_out = a;
    *b_out = b;
    return blocks;
}

class ReplicaSendLimitTest : public ::testing::Test {
  protected:
    list *old_blocks;
    long long old_primary_repl_offset;
    int old_aof_state;
    int old_aof_fsync;
    char *old_primary_host;
    long long old_fsynced_pending;
    bool old_paused;

    void SetUp() override {
        initTestEnv();
        old_blocks = server.repl_buffer_blocks;
        old_primary_repl_offset = server.primary_repl_offset;
        old_aof_state = server.aof_state;
        old_aof_fsync = server.aof_fsync;
        old_primary_host = server.primary_host;
        old_fsynced_pending = __atomic_load_n(&server.fsynced_reploff_pending, __ATOMIC_RELAXED);
        old_paused = server.reply_blocking.aof_paused;

        /* Reply blocking active on a primary. */
        server.aof_state = AOF_ON;
        server.aof_fsync = AOF_FSYNC_ALWAYS;
        server.primary_host = nullptr;
        server.reply_blocking.aof_paused = false;
    }

    void TearDown() override {
        server.repl_buffer_blocks = old_blocks;
        server.primary_repl_offset = old_primary_repl_offset;
        server.aof_state = old_aof_state;
        server.aof_fsync = old_aof_fsync;
        server.primary_host = old_primary_host;
        __atomic_store_n(&server.fsynced_reploff_pending, old_fsynced_pending, __ATOMIC_RELAXED);
        server.reply_blocking.aof_paused = old_paused;
    }

    void setDurable(long long offset) {
        __atomic_store_n(&server.fsynced_reploff_pending, offset, __ATOMIC_RELAXED);
    }
};

/* The limit is a byte position inside the block holding the last durable byte,
 * and collapses to the tail when everything is durable. */
TEST_F(ReplicaSendLimitTest, LimitLandsInsideTheRightBlock) {
    replBufBlock *a, *b;
    list *blocks = makeTwoBlockReplBuffer(100, 50, &a, &b);
    server.repl_buffer_blocks = blocks;
    server.primary_repl_offset = 150;

    listNode *node;
    size_t pos;

    /* Durable in the middle of A. */
    setDurable(40);
    ASSERT_TRUE(getReplicationSendLimit(&node, &pos));
    ASSERT_EQ(listNodeValue(node), a);
    ASSERT_EQ(pos, (size_t)40);

    /* Durable in the middle of B. */
    setDurable(120);
    ASSERT_TRUE(getReplicationSendLimit(&node, &pos));
    ASSERT_EQ(listNodeValue(node), b);
    ASSERT_EQ(pos, (size_t)20);

    /* Everything durable: the tail. */
    setDurable(150);
    ASSERT_TRUE(getReplicationSendLimit(&node, &pos));
    ASSERT_EQ(listNodeValue(node), b);
    ASSERT_EQ(pos, (size_t)50);

    /* Durable before the first retained byte: nothing sendable. */
    a->repl_offset = 1000;
    b->repl_offset = 1100;
    server.primary_repl_offset = 1149;
    setDurable(500);
    ASSERT_FALSE(getReplicationSendLimit(&node, &pos));

    listRelease(blocks);
}

/* A durable offset on the last byte of A is reported as (A, A->used), never as
 * an empty (B, 0): the last block of a send range must not be empty. */
TEST_F(ReplicaSendLimitTest, LimitAtBlockBoundaryIsEndOfPreviousBlock) {
    replBufBlock *a, *b;
    list *blocks = makeTwoBlockReplBuffer(100, 50, &a, &b);
    server.repl_buffer_blocks = blocks;
    server.primary_repl_offset = 150;

    listNode *node;
    size_t pos;
    setDurable(100);
    ASSERT_TRUE(getReplicationSendLimit(&node, &pos));
    ASSERT_EQ(listNodeValue(node), a);
    ASSERT_EQ(pos, (size_t)100);

    listRelease(blocks);
}

/* A cursor at the start of B and a limit at the end of A are the same byte
 * position: the replica has nothing to send. One byte earlier and it does. */
TEST_F(ReplicaSendLimitTest, CursorAtNextBlockStartEqualsLimitAtPreviousBlockEnd) {
    replBufBlock *a, *b;
    list *blocks = makeTwoBlockReplBuffer(100, 50, &a, &b);
    server.repl_buffer_blocks = blocks;
    server.primary_repl_offset = 150;

    client *c = (client *)zcalloc(sizeof(client));
    ClientReplicationData rd;
    memset(&rd, 0, sizeof(rd));
    c->repl_data = &rd;

    listNode *limit_node = listFirst(blocks);
    size_t limit_pos = 100;

    /* Cursor normalized to (B, 0) after sending all of A. */
    rd.ref_repl_buf_node = listLast(blocks);
    rd.ref_block_pos = 0;
    ASSERT_FALSE(replicaCursorBeforeSendLimit(c, limit_node, limit_pos));

    /* Cursor one byte short of the end of A. */
    rd.ref_repl_buf_node = listFirst(blocks);
    rd.ref_block_pos = 99;
    ASSERT_TRUE(replicaCursorBeforeSendLimit(c, limit_node, limit_pos));

    /* Limit behind the cursor (durable offset restarted): nothing to send. */
    rd.ref_repl_buf_node = listLast(blocks);
    rd.ref_block_pos = 10;
    ASSERT_FALSE(replicaCursorBeforeSendLimit(c, limit_node, 50));

    zfree(c);
    listRelease(blocks);
}

/* With reply blocking off the limit is the tail regardless of the durable
 * offset, so stock behaviour is unaffected. */
TEST_F(ReplicaSendLimitTest, LimitIsTailWhenReplyBlockingOff) {
    replBufBlock *a, *b;
    list *blocks = makeTwoBlockReplBuffer(100, 50, &a, &b);
    server.repl_buffer_blocks = blocks;
    server.primary_repl_offset = 150;
    setDurable(10);

    listNode *node;
    size_t pos;

    server.aof_fsync = AOF_FSYNC_EVERYSEC;
    ASSERT_TRUE(getReplicationSendLimit(&node, &pos));
    ASSERT_EQ(listNodeValue(node), b);
    ASSERT_EQ(pos, (size_t)50);

    server.aof_fsync = AOF_FSYNC_ALWAYS;
    server.primary_host = sdsnew("127.0.0.1");
    ASSERT_TRUE(getReplicationSendLimit(&node, &pos));
    ASSERT_EQ(listNodeValue(node), b);
    ASSERT_EQ(pos, (size_t)50);
    sdsfree(server.primary_host);
    server.primary_host = nullptr;

    listRelease(blocks);
}

/* A primary demoted before its write at offset 100 is durable (only 50 is
 * fsynced) keeps tracking the key, and replicas hold no replies, so it must
 * refuse reads until the resync with the new primary replaces the dataset. */
TEST_F(FullReplyBlockingTest, DemotedPrimaryRefusesReadsOfUndurableWrites) {
    long long old_pending = __atomic_load_n(&server.fsynced_reploff_pending, __ATOMIC_RELAXED);
    list *old_clients = server.clients;
    pthread_t old_main_thread = server.main_thread_id;
    server.main_thread_id = pthread_self();
    server.clients = listCreate();
    server.replicas = listCreate();
    robj *key = createStringObject("dem:k", 5);

    server.primary_repl_offset = 100;
    __atomic_store_n(&server.fsynced_reploff_pending, (long long)50, __ATOMIC_RELAXED);
    server.fsynced_reploff = 50;
    server.reply_blocking.previous_acked_offset = 50;
    markKeyDirty(key, server.db[0]);
    EXPECT_FALSE(replyBlockingDeniesStaleReads()); /* a primary holds instead */

    replyBlockingClearPrimaryState(true);
    server.primary_host = sdsnew("127.0.0.1");
    EXPECT_TRUE(replyBlockingDeniesStaleReads());

    /* The full sync or PSYNC with the new primary ends the window. */
    replyBlockingClearDatasetState();
    EXPECT_FALSE(replyBlockingDeniesStaleReads());

    sdsfree(server.primary_host);
    server.primary_host = nullptr;
    decrRefCount(key);
    listRelease(server.clients);
    listRelease(server.replicas);
    server.clients = old_clients;
    server.main_thread_id = old_main_thread;
    __atomic_store_n(&server.fsynced_reploff_pending, old_pending, __ATOMIC_RELAXED);
}

/* Demoted once everything is fsynced: keys that only wait for the next drain
 * are dropped at demotion, so reads are served as on any replica. */
TEST_F(FullReplyBlockingTest, DemotedPrimaryServesReadsWhenAllDurable) {
    long long old_pending = __atomic_load_n(&server.fsynced_reploff_pending, __ATOMIC_RELAXED);
    list *old_clients = server.clients;
    pthread_t old_main_thread = server.main_thread_id;
    server.main_thread_id = pthread_self();
    server.clients = listCreate();
    server.replicas = listCreate();
    robj *key = createStringObject("dem:k2", 6);

    server.primary_repl_offset = 100;
    server.reply_blocking.previous_acked_offset = 50;
    markKeyDirty(key, server.db[0]);
    __atomic_store_n(&server.fsynced_reploff_pending, (long long)100, __ATOMIC_RELAXED);
    server.fsynced_reploff = 100;

    replyBlockingClearPrimaryState(true);
    server.primary_host = sdsnew("127.0.0.1");
    EXPECT_FALSE(replyBlockingDeniesStaleReads());
    EXPECT_EQ(hashtableSize(server.db[0]->uncommitted_keys), 0u);

    sdsfree(server.primary_host);
    server.primary_host = nullptr;
    decrRefCount(key);
    listRelease(server.clients);
    listRelease(server.replicas);
    server.clients = old_clients;
    server.main_thread_id = old_main_thread;
    __atomic_store_n(&server.fsynced_reploff_pending, old_pending, __ATOMIC_RELAXED);
}

/* ===================================== Offloaded AOF reap race ===================================== */

/* Regression test for a reap race in flushAppendOnlyFile(). It reaps the
 * offloaded job (processAofBioFlushResult()), which can see PENDING and return,
 * and then reads the state a second time (aofIOFlushInProgress()). If the BIO
 * worker publishes ERR between the two loads, the job is not in progress any
 * more but has not been reaped either. Going on from there, with an empty
 * aof_buf, would store fsynced_reploff_pending = primary_repl_offset: the
 * failed job's bytes would count as durable, and beforeSleep() would release
 * the replies and the replica bytes held for them before the ERR is reaped and
 * the server exits. flushAppendOnlyFile() must reap the ERR before continuing.
 *
 * Each attempt runs in a child process, because the ERR reap calls exit(1).
 * The child sets up a PENDING job that covers offsets (50, 100], a helper
 * thread publishes ERR exactly the way bioProcessAofFlushOffload() does, and
 * the main thread calls flushAppendOnlyFile(0) as beforeSleep() does.
 * Outcomes: exit 1 = the reap saw ERR (correct), exit 42 =
 * getAofDurableOffset() reached primary_repl_offset while the job had failed. */
static void *publishAofFlushErrAfterSpin(void *arg) {
    volatile unsigned long spins = (unsigned long)(uintptr_t)arg;
    while (spins > 0) spins--;
    __atomic_store_n(&server.aof_bio_flush_size, (off_t)0, __ATOMIC_RELAXED);
    __atomic_store_n(&server.aof_bio_flush_errno, EIO, __ATOMIC_RELAXED);
    __atomic_store_n(&server.aof_bio_flush_state, AOF_BIO_FLUSH_ERR, __ATOMIC_RELEASE);
    return nullptr;
}

static int runAofReapRaceAttempt(unsigned long spins) {
    pid_t pid = fork();
    if (pid == 0) {
        alarm(10);
        server.verbosity = LL_NOTHING;
        server.bio_aof_offload_enabled = 1;
        server.aof_state = AOF_ON;
        server.aof_fsync = AOF_FSYNC_ALWAYS;
        server.primary_host = nullptr;
        server.cluster_enabled = 0;
        server.reply_blocking.aof_paused = false;
        server.aof_buf = sdsempty();
        server.aof_retry_buf = sdsempty();
        server.aof_last_incr_size = 0;
        server.aof_last_incr_fsync_offset = 0;
        server.aof_no_fsync_on_rewrite = 0;
        server.primary_repl_offset = 100;
        server.fsynced_reploff = 50;
        __atomic_store_n(&server.fsynced_reploff_pending, 50LL, __ATOMIC_RELAXED);
        __atomic_store_n(&server.aof_bio_flush_state, AOF_BIO_FLUSH_PENDING, __ATOMIC_RELEASE);
        pthread_t t;
        if (pthread_create(&t, nullptr, publishAofFlushErrAfterSpin, (void *)(uintptr_t)spins) != 0) _exit(5);
        for (long i = 0; i < 200000000L; i++) {
            flushAppendOnlyFile(0);
            if (getAofDurableOffset() >= server.primary_repl_offset &&
                __atomic_load_n(&server.aof_bio_flush_state, __ATOMIC_ACQUIRE) == AOF_BIO_FLUSH_ERR) {
                _exit(42);
            }
        }
        _exit(3);
    }
    int status = 0;
    if (pid < 0 || waitpid(pid, &status, 0) != pid) return -1;
    if (!WIFEXITED(status)) return -2;
    return WEXITSTATUS(status);
}

TEST(AofOffloadReapRaceTest, FailedOffloadedWriteIsNeverReportedDurable) {
    int reaped_err = 0, raced = 0, other = 0;
    for (int attempt = 0; attempt < 300; attempt++) {
        int rc = runAofReapRaceAttempt((unsigned long)(attempt * 37 % 4000));
        if (rc == 1)
            reaped_err++;
        else if (rc == 42)
            raced++;
        else
            other++;
    }
    printf("[reap race] attempts=300 reaped_err(exit 1)=%d durable_past_failed_job(exit 42)=%d other=%d\n",
           reaped_err, raced, other);
    ASSERT_EQ(other, 0);
    ASSERT_EQ(raced, 0) << "flushAppendOnlyFile() published fsynced_reploff_pending = primary_repl_offset (100) "
                           "while the offloaded write covering (50, 100] had failed and was not reaped yet";
}

/* ======================= Turning reply blocking on ======================= */

/* Replies queued before reply blocking was on carry no boundary: a write that
 * ran with it off, a GET of a key written under everysec, an EXEC that turned
 * it on. The first flush after it turns on must therefore be the stock
 * synchronous write+fsync, which runs before beforeSleep() sends replies, and
 * not an offload to the BIO thread. */
class ReplyBlockingEnableFlushTest : public FullReplyBlockingTest {
  protected:
    int old_aof_fd;
    sds old_aof_buf;
    sds old_aof_retry_buf;
    int old_aof_pipe[2];
    off_t old_last_incr_size;
    off_t old_last_incr_fsync_offset;
    off_t old_current_size;
    long long old_pending;
    list *old_clients;
    list *old_replicas;
    char path[512];
    int fd;
    int pipefds[2];

    void SetUp() override {
        FullReplyBlockingTest::SetUp();
        static bool bio_started = false;
        if (!bio_started) {
            bioInit();
            bio_started = true;
        }
        old_aof_fd = server.aof_fd;
        old_aof_buf = server.aof_buf;
        old_aof_retry_buf = server.aof_retry_buf;
        old_aof_pipe[0] = server.aof_pipe[0];
        old_aof_pipe[1] = server.aof_pipe[1];
        old_last_incr_size = server.aof_last_incr_size;
        old_last_incr_fsync_offset = server.aof_last_incr_fsync_offset;
        old_current_size = server.aof_current_size;
        old_pending = __atomic_load_n(&server.fsynced_reploff_pending, __ATOMIC_RELAXED);
        old_clients = server.clients;
        old_replicas = server.replicas;
        const char *tmpdir = getenv("TMPDIR");
        snprintf(path, sizeof(path), "%s/rb-enable-aof-XXXXXX", tmpdir ? tmpdir : "/tmp");
        fd = mkstemp(path);
        ASSERT_GE(fd, 0);
        ASSERT_EQ(pipe(pipefds), 0);
        server.clients = listCreate();
        server.replicas = listCreate();
        server.aof_fd = fd;
        server.aof_pipe[0] = pipefds[0];
        server.aof_pipe[1] = pipefds[1];
        server.aof_buf = sdsempty();
        server.aof_retry_buf = sdsempty();
        server.aof_last_incr_size = 0;
        server.aof_last_incr_fsync_offset = 0;
        server.aof_current_size = 0;
        server.aof_flush_sleep = 0;
        server.aof_no_fsync_on_rewrite = 0;
        server.aof_last_write_status = C_OK;
        server.aof_state = AOF_ON;
        server.execution_nesting = 0;
        __atomic_store_n(&server.aof_bio_flush_state, AOF_BIO_FLUSH_IDLE, __ATOMIC_RELEASE);
        server.fsynced_reploff = 0;
        __atomic_store_n(&server.fsynced_reploff_pending, 0, __ATOMIC_RELAXED);
        server.primary_repl_offset = 0;
        server.mstime = mstime();
    }

    void TearDown() override {
        bioDrainWorker(BIO_AOF_FSYNC);
        __atomic_store_n(&server.aof_bio_flush_state, AOF_BIO_FLUSH_IDLE, __ATOMIC_RELEASE);
        server.aof_bio_flush_buf_alloc = 0;
        server.aof_flush_sleep = 0;
        sdsfree(server.aof_buf);
        sdsfree(server.aof_retry_buf);
        server.aof_retry_buf = old_aof_retry_buf;
        close(fd);
        unlink(path);
        close(pipefds[0]);
        close(pipefds[1]);
        listRelease(server.clients);
        listRelease(server.replicas);
        server.clients = old_clients;
        server.replicas = old_replicas;
        server.aof_fd = old_aof_fd;
        server.aof_buf = old_aof_buf;
        server.aof_pipe[0] = old_aof_pipe[0];
        server.aof_pipe[1] = old_aof_pipe[1];
        server.aof_last_incr_size = old_last_incr_size;
        server.aof_last_incr_fsync_offset = old_last_incr_fsync_offset;
        server.aof_current_size = old_current_size;
        __atomic_store_n(&server.fsynced_reploff_pending, old_pending, __ATOMIC_RELAXED);
        FullReplyBlockingTest::TearDown();
    }

    /* After beforeSleep()'s flush: everything written is fsynced on the main
     * thread and counted durable, so queued replies may go out. */
    void expectFlushedSynchronously(long long offset) {
        EXPECT_EQ(__atomic_load_n(&server.aof_bio_flush_state, __ATOMIC_ACQUIRE), AOF_BIO_FLUSH_IDLE)
            << "the flush was offloaded, so replies without a boundary go out before the fsync";
        EXPECT_EQ(server.aof_last_incr_fsync_offset, server.aof_last_incr_size);
        EXPECT_GE(getAofDurableOffset(), offset);
    }
};

/* CONFIG SET bio-aof-offload-enabled yes after a SET in the same event-loop
 * iteration (also inside MULTI/EXEC). */
TEST_F(ReplyBlockingEnableFlushTest, EnablingOffloadSyncsTheNextFlush) {
    server.bio_aof_offload_enabled = 0;
    server.aof_fsync = AOF_FSYNC_ALWAYS;
    replyBlockingReset();
    ASSERT_FALSE(isReplyBlockingEnabled());

    server.primary_repl_offset = 100;
    server.aof_buf = sdscat(server.aof_buf, "*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$1\r\nv\r\n");
    server.bio_aof_offload_enabled = 1;
    replyBlockingReset();
    ASSERT_TRUE(isPrimaryReplyBlockingEnabled());

    server.aof_flush_sleep = 500000; /* an offloaded write would still be in flight */
    flushAppendOnlyFile(0);
    expectFlushedSynchronously(100);

    /* Later flushes are offloaded again. */
    server.aof_flush_sleep = 0;
    server.primary_repl_offset = 150;
    server.aof_buf = sdscat(server.aof_buf, "*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$1\r\nw\r\n");
    flushAppendOnlyFile(0);
    bioDrainWorker(BIO_AOF_FSYNC);
    EXPECT_EQ(__atomic_load_n(&server.aof_bio_flush_state, __ATOMIC_ACQUIRE), AOF_BIO_FLUSH_DONE);
}

/* CONFIG SET appendfsync everysec -> always with a key written under everysec
 * and not fsynced yet, and a new write in the same iteration. Also covers the
 * empty-buffer "all fsync'd" branch of everysec, which publishes the offset of
 * data that is not fsynced: after the enable it must not seed the watermark. */
TEST_F(ReplyBlockingEnableFlushTest, EnablingAppendfsyncAlwaysSyncsEverysecData) {
    server.bio_aof_offload_enabled = 1;
    server.aof_fsync = AOF_FSYNC_EVERYSEC;
    replyBlockingReset();
    ASSERT_FALSE(isReplyBlockingEnabled());
    server.aof_last_fsync = server.mstime - 100; /* last background fsync 100 ms ago */

    server.primary_repl_offset = 100;
    server.aof_buf = sdscat(server.aof_buf, "*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$1\r\nv\r\n");
    flushAppendOnlyFile(0); /* written, not fsynced */
    flushAppendOnlyFile(0); /* empty buffer: publishes offset 100 */
    ASSERT_NE(server.aof_last_incr_fsync_offset, server.aof_last_incr_size);

    server.aof_fsync = AOF_FSYNC_ALWAYS;
    ASSERT_EQ(updateAppendFsync(nullptr), 1);
    ASSERT_TRUE(isPrimaryReplyBlockingEnabled());

    server.primary_repl_offset = 200;
    server.aof_buf = sdscat(server.aof_buf, "*3\r\n$3\r\nSET\r\n$2\r\nk2\r\n$1\r\nv\r\n");
    server.aof_flush_sleep = 500000;
    flushAppendOnlyFile(0);
    expectFlushedSynchronously(200);
    notifyReplyBlockingProgress();
    EXPECT_LE(server.reply_blocking.previous_acked_offset, getAofDurableOffset());
}

/* ===================== Offloaded AOF watchdog and buffer lifetime ===================== */

static monotime aof_fake_monotonic_us = 0;

static monotime fakeAofMonotonicUs(void) {
    return aof_fake_monotonic_us;
}

static int countLogSubstring(const char *path, const char *needle) {
    FILE *fp = fopen(path, "r");
    if (fp == nullptr) return 0;
    char buf[16384];
    size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    buf[n] = '\0';

    int count = 0;
    size_t needle_len = strlen(needle);
    const char *p = buf;
    while ((p = strstr(p, needle)) != nullptr) {
        count++;
        p += needle_len;
    }
    return count;
}

/* The offloaded-write watchdog measures monotonic time, not the wall clock:
 * wall-clock jumps or rollbacks must neither trigger a soft timeout early nor
 * skew the elapsed milliseconds, and elapsed time is never negative. */
TEST(AofOffloadWatchdogTest, UsesMonotonicClockAcrossWallClockJumps) {
    monotonicInit();
    monotime (*saved_get_monotonic_us)(void) = getMonotonicUs;
    int old_state = __atomic_load_n(&server.aof_bio_flush_state, __ATOMIC_ACQUIRE);
    monotime old_start = server.aof_bio_flush_start;
    int old_timed_out = server.aof_bio_flush_timed_out;
    long long old_soft = server.aof_offload_soft_timeout;
    long long old_hard = server.aof_offload_hard_timeout;
    long long old_timeouts = server.stat_aof_offload_flush_timeouts;
    mstime_t old_mstime = server.mstime;
    char *old_logfile = server.logfile;
    int old_verbosity = server.verbosity;

    char logpath[512];
    const char *tmpdir = getenv("TMPDIR");
    snprintf(logpath, sizeof(logpath), "%s/rb-aof-watchdog-%d.log", tmpdir ? tmpdir : "/tmp", (int)getpid());
    unlink(logpath);

    server.logfile = logpath;
    server.verbosity = LL_WARNING;
    server.aof_offload_soft_timeout = 100;
    server.aof_offload_hard_timeout = 0; /* hard-timeout exit is covered in its own forked test */
    server.aof_bio_flush_timed_out = 0;
    server.stat_aof_offload_flush_timeouts = 0;
    __atomic_store_n(&server.aof_bio_flush_state, AOF_BIO_FLUSH_IDLE, __ATOMIC_RELEASE);

    aof_fake_monotonic_us = 1000000; /* arbitrary monotonic origin, far from epoch ms */
    getMonotonicUs = fakeAofMonotonicUs;

    EXPECT_EQ(aofOffloadFlushInFlightMs(), 0);

    elapsedStart(&server.aof_bio_flush_start);
    __atomic_store_n(&server.aof_bio_flush_state, AOF_BIO_FLUSH_PENDING, __ATOMIC_RELEASE);
    server.mstime = 1700000000000LL;

    /* Wall clock jumps forward one hour, monotonic advances 50 ms: below soft timeout. */
    aof_fake_monotonic_us += 50000;
    server.mstime += 3600000;
    EXPECT_EQ(aofOffloadFlushInFlightMs(), 50);
    aofOffloadFlushCheckStuck();
    EXPECT_EQ(server.aof_bio_flush_timed_out, 0);
    EXPECT_EQ(server.stat_aof_offload_flush_timeouts, 0);
    EXPECT_EQ(countLogSubstring(logpath, "Offloaded AOF write has been in flight"), 0);

    /* At exactly the soft timeout (100 ms) it has not passed the limit yet, even
     * though the wall clock moved backwards. */
    aof_fake_monotonic_us += 50000;
    server.mstime = 1;
    EXPECT_EQ(aofOffloadFlushInFlightMs(), 100);
    aofOffloadFlushCheckStuck();
    EXPECT_EQ(server.aof_bio_flush_timed_out, 0);
    EXPECT_EQ(server.stat_aof_offload_flush_timeouts, 0);

    /* Past soft timeout on the monotonic clock: logged and counted once with the
     * monotonic elapsed ms, unaffected by wall-clock jumps. */
    aof_fake_monotonic_us += 50000;
    server.mstime = 9999999999999LL;
    EXPECT_EQ(aofOffloadFlushInFlightMs(), 150);
    aofOffloadFlushCheckStuck();
    EXPECT_EQ(server.aof_bio_flush_timed_out, 1);
    EXPECT_EQ(server.stat_aof_offload_flush_timeouts, 1);
    EXPECT_EQ(countLogSubstring(logpath, "Offloaded AOF write has been in flight for 150 ms"), 1);
    EXPECT_EQ(countLogSubstring(logpath, "Offloaded AOF write has been in flight"), 1);

    aof_fake_monotonic_us += 50000;
    server.mstime = 0; /* large wall-clock rollback */
    long long in_flight_ms = aofOffloadFlushInFlightMs();
    EXPECT_GE(in_flight_ms, 0);
    EXPECT_EQ(in_flight_ms, 200);
    aofOffloadFlushCheckStuck();
    EXPECT_EQ(server.stat_aof_offload_flush_timeouts, 1);
    EXPECT_EQ(countLogSubstring(logpath, "Offloaded AOF write has been in flight"), 1);

    /* Once PENDING ends, in-flight time is 0 and nothing more is counted. */
    __atomic_store_n(&server.aof_bio_flush_state, AOF_BIO_FLUSH_DONE, __ATOMIC_RELEASE);
    EXPECT_EQ(aofOffloadFlushInFlightMs(), 0);
    aofOffloadFlushCheckStuck();
    EXPECT_EQ(server.stat_aof_offload_flush_timeouts, 1);

    getMonotonicUs = saved_get_monotonic_us;
    __atomic_store_n(&server.aof_bio_flush_state, old_state, __ATOMIC_RELEASE);
    server.aof_bio_flush_start = old_start;
    server.aof_bio_flush_timed_out = old_timed_out;
    server.aof_offload_soft_timeout = old_soft;
    server.aof_offload_hard_timeout = old_hard;
    server.stat_aof_offload_flush_timeouts = old_timeouts;
    server.mstime = old_mstime;
    server.logfile = old_logfile;
    server.verbosity = old_verbosity;
    unlink(logpath);
}

/* A forced flush (flushAppendOnlyFile(1)) waits for the BIO queue to drain on a
 * main thread that cannot run serverCron(); it must still enforce
 * aof-offload-write-timeout instead of hanging forever on a stuck offload. */
TEST_F(ReplyBlockingEnableFlushTest, ForcedFlushHonorsOffloadHardTimeout) {
    bioDrainWorker(BIO_AOF_FSYNC);
    pid_t pid = fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        /* Backstop so a regression to an unchecked drain fails via SIGALRM instead
         * of hanging the test runner until the harness timeout. */
        alarm(5);
        server.verbosity = LL_NOTHING;
        server.aof_flush_sleep = 10000000; /* 10s simulated slow disk on the offload */
        server.aof_offload_soft_timeout = 10;
        server.aof_offload_hard_timeout = 50;

        /* Clear any pending sync-next-flush flag so the next write offloads. */
        flushAppendOnlyFile(0);

        const char *payload = "*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$1\r\nv\r\n";
        server.aof_buf = sdscat(server.aof_buf, payload);
        flushAppendOnlyFile(0);
        /* In a forked child the BIO worker threads do not run, so the submitted
         * job never completes: an indefinitely hung offload. */
        if (!aofIOFlushInProgress() || bioPendingJobsOfType(BIO_AOF_FSYNC) == 0) _exit(42);

        flushAppendOnlyFile(1);
        _exit(43); /* reached only if the drain returned without hard-timeout exit */
    }

    int status = 0;
    ASSERT_EQ(waitpid(pid, &status, 0), pid);
    ASSERT_TRUE(WIFEXITED(status)) << "child did not exit by itself (status=" << status << ")";
    EXPECT_EQ(WEXITSTATUS(status), 1);
}

/* The BIO worker must free the offloaded sds before publishing AOF_BIO_FLUSH_DONE,
 * so that observing DONE already observes the buffer's memory freed. */
TEST_F(ReplyBlockingEnableFlushTest, OffloadBufferFreedBeforeDoneIsPublished) {
    /* Clear any pending sync-next-flush flag so the write below offloads. */
    flushAppendOnlyFile(0);

    size_t mem_before = zmalloc_used_memory();
    char block[4096];
    memset(block, 'x', sizeof(block));
    for (int i = 0; i < 256; i++) server.aof_buf = sdscatlen(server.aof_buf, block, sizeof(block));
    ASSERT_EQ(sdslen(server.aof_buf), (size_t)(1024 * 1024));
    size_t buf_alloc = sdsAllocSize(server.aof_buf);

    flushAppendOnlyFile(0);
    int submitted_state = __atomic_load_n(&server.aof_bio_flush_state, __ATOMIC_ACQUIRE);
    ASSERT_TRUE(submitted_state == AOF_BIO_FLUSH_PENDING || submitted_state == AOF_BIO_FLUSH_DONE)
        << "the write was not offloaded (state=" << submitted_state << ")";

    /* Spin on DONE without reaping (no processAofBioFlushResult / no event loop). */
    monotime spin_start;
    elapsedStart(&spin_start);
    while (__atomic_load_n(&server.aof_bio_flush_state, __ATOMIC_ACQUIRE) != AOF_BIO_FLUSH_DONE) {
        if (elapsedMs(spin_start) > 5000ULL) break;
    }
    ASSERT_EQ(__atomic_load_n(&server.aof_bio_flush_state, __ATOMIC_ACQUIRE), AOF_BIO_FLUSH_DONE);

    /* The fresh sdsempty() for aof_buf and the not-yet-freed bio job take only a few
     * hundred bytes, far below half of the 1 MiB buffer. */
    size_t mem_at_done = zmalloc_used_memory();
    EXPECT_LT(mem_at_done, mem_before + buf_alloc / 2);

    /* Reap normally: flushAppendOnlyFile() runs processAofBioFlushResult() first. */
    flushAppendOnlyFile(0);
    EXPECT_EQ(__atomic_load_n(&server.aof_bio_flush_state, __ATOMIC_ACQUIRE), AOF_BIO_FLUSH_IDLE);
    EXPECT_EQ(server.aof_bio_flush_buf_alloc, (size_t)0);
}

/* ===================== Function store written by a module unit ===================== */

/* A module timer (or keyspace-notification callback, or a thread-safe context
 * under the GIL) runs VM_Call("FUNCTION", "!...", "LOAD", ...).
 * moduleCreateContext() / moduleGILAfterLock() entered an execution unit, so
 * when the inner call() computes the command's offset execution_nesting is 1
 * and handleUncommittedFunctionStore() only sets the deferred
 * processed_func_write_in_transaction flag. The unit then ends in
 * moduleFreeContext() / moduleGILBeforeUnlock() -> postExecutionUnitOperations():
 * FUNCTION LOAD is propagated (primary_repl_offset grows) and the unit is
 * stamped, and no client command finalizes, so the stamp
 * (replyBlockingStampExecutionUnit()) is what sets func_store_blocking_offset.
 * A FUNCTION LIST (or FCALL) that follows must be held until the library
 * change is durable. */
class FuncStoreModuleUnitTest : public FullReplyBlockingTest {};

TEST_F(FuncStoreModuleUnitTest, ModuleFunctionLoadHoldsNextFunctionRead) {
    client *old_current_client = server.current_client;
    int old_nesting = server.execution_nesting;
    list *old_clients = server.clients;
    pthread_t old_main_thread = server.main_thread_id;
    server.clients = listCreate();
    server.main_thread_id = pthread_self();

    struct serverCommand function_parent = {};
    function_parent.declared_name = (char *)"function";
    struct serverCommand load_cmd = {};
    load_cmd.declared_name = (char *)"load";
    load_cmd.parent = &function_parent;
    load_cmd.proc = functionLoadCommand;
    load_cmd.flags = CMD_WRITE | CMD_NOSCRIPT;
    struct serverCommand list_cmd = {};
    list_cmd.declared_name = (char *)"list";
    list_cmd.parent = &function_parent;
    list_cmd.proc = functionListCommand;
    list_cmd.flags = CMD_NOSCRIPT;

    /* Everything up to offset 100 is durable. */
    server.primary_repl_offset = 100;
    server.reply_blocking.previous_acked_offset = 100;
    server.reply_blocking.func_store_blocking_offset = -1;
    server.reply_blocking.processed_func_write_in_transaction = false;
    ASSERT_FALSE(isUncommittedFunctionStore());

    /* 1. Module timer callback: moduleCreateContext() -> enterExecutionUnit(). */
    server.current_client = nullptr;
    server.execution_nesting = 1;

    /* VM_Call("FUNCTION", "!...", "LOAD", code) on the module's fake client:
     * call() records the baseline, runs the command (which queues FUNCTION LOAD
     * in also_propagate), leaves its own unit and computes the offset. */
    client *mc = (client *)zcalloc(sizeof(client));
    replyBlockingClientInit(mc);
    mc->flag.fake = 1;
    mc->db = server.db[0];
    mc->cmd = &load_cmd;
    recordReplOffsetBaseline(mc);
    server.also_propagate.numops = 1; /* alsoPropagate(FUNCTION LOAD) */
    computeCommandBlockingOffset(mc);
    ASSERT_TRUE(server.reply_blocking.processed_func_write_in_transaction);

    /* 2. moduleFreeContext() -> exitExecutionUnit() -> postExecutionUnitOperations():
     * propagatePendingCommands() feeds FUNCTION LOAD to the AOF/backlog, then
     * replyBlockingStampExecutionUnit(). No client command finalizes here. */
    server.execution_nesting = 0;
    server.also_propagate.numops = 0;
    server.primary_repl_offset = 200;
    replyBlockingStampExecutionUnit();

    /* The library change is at offset 200, which is not durable (acked 100). */
    EXPECT_TRUE(isUncommittedFunctionStore())
        << "func_store_blocking_offset=" << getFuncStoreBlockingOffset()
        << " previous_acked_offset=" << server.reply_blocking.previous_acked_offset
        << " primary_repl_offset=" << server.primary_repl_offset
        << " processed_func_write_in_transaction=" << server.reply_blocking.processed_func_write_in_transaction;

    /* 3. A client sends FUNCTION LIST: processCommand -> beginCommandReplyBlocking,
     * call() -> recordReplOffsetBaseline, proc adds the reply,
     * computeCommandBlockingOffset, then finalizeCommandReplyBlocking. */
    client *c = (client *)zcalloc(sizeof(client));
    replyBlockingClientInit(c);
    c->reply = listCreate();
    c->db = server.db[0];
    c->cmd = &list_cmd;
    server.current_client = c;
    beginCommandReplyBlocking(c);
    ASSERT_TRUE(c->reply_blocking_state.offset.recorded);
    recordReplOffsetBaseline(c);
    c->bufpos += 16; /* the reply listing the not-yet-durable library */
    computeCommandBlockingOffset(c);
    long long computed = c->reply_blocking_state.current_command_repl_offset;
    finalizeCommandReplyBlocking(c);

    EXPECT_EQ(computed, 200) << "FUNCTION LIST reply offset computed in call()";
    EXPECT_EQ(listLength(server.reply_blocking.clients_waiting_ack), 1u)
        << "FUNCTION LIST reply was not held although the library it lists is only at offset 200 (acked 100)";
    EXPECT_EQ(listLength(c->reply_blocking_state.blocked_responses), 1u);
    EXPECT_FALSE(server.reply_blocking.processed_func_write_in_transaction);

    server.current_client = old_current_client;
    server.execution_nesting = old_nesting;
    replyBlockingClientReset(c);
    listRelease(c->reply);
    zfree(c);
    replyBlockingClientReset(mc);
    zfree(mc);
    listRelease(server.clients);
    server.clients = old_clients;
    server.main_thread_id = old_main_thread;
}

/* ===================== Re-executed pop blocked by a module KSN ===================== */

/* A blocked BLMPOP/BLPOP is re-executed by unblockClientOnKey() inside an
 * execution unit of its own: the pop reply is written while
 * execution_nesting > 0 and the LPOP is still only in server.also_propagate.
 * A module subscribed to the list event blocks the client from its KSN callback
 * (RM_BlockClient, module.c), so listPopRangeAndReplyWithKey() leaves the reply
 * in c->deferred_reply. The reply contains the popped
 * element, so it must not reach the client before the LPOP's offset is durable. */
class CobDeferredReplyBoundaryTest : public FullReplyBlockingTest {};

static void appendDeferredReplyBlock(client *c, const char *s) {
    size_t len = strlen(s);
    clientReplyBlock *blk = (clientReplyBlock *)zcalloc(sizeof(clientReplyBlock) + 64);
    blk->size = 64;
    memcpy(blk->buf, s, len);
    blk->used = len;
    listAddNodeTail(c->deferred_reply, blk);
    c->deferred_reply_bytes += 64;
}

/* Drive the real hooks in the order the server runs them for the re-executed
 * pop. ready_key_offset is the offset at which the write that made the key
 * ready was stamped, or -1 when that write propagated nothing.
 * Returns the client; the caller checks and frees it. */
static client *runReexecutedPop(struct serverCommand *cmd, robj *key, long long ready_key_offset, long long pop_offset, bool ksn_block) {
    client *c = (client *)zcalloc(sizeof(client));
    replyBlockingClientInit(c);
    c->reply = listCreate();
    listSetFreeMethod(c->reply, freeClientReplyValue);
    c->deferred_reply = listCreate();
    listSetFreeMethod(c->deferred_reply, freeClientReplyValue);
    c->deferred_reply_bytes = ULLONG_MAX; /* deferred buffer off, as for any client */
    c->db = server.db[0];
    c->cmd = cmd;

    /* unblockClientOnKey(): reexecuting_command = 1, current_client = c,
     * enterExecutionUnit(1, 0), then processCommandAndResetClient(). */
    c->flag.reexecuting_command = 1;
    server.current_client = c;
    server.execution_nesting = 1;
    server.also_propagate.numops = 0;

    /* processCommand() */
    beginCommandReplyBlocking(c);
    EXPECT_TRUE(c->reply_blocking_state.offset.recorded);
    /* call() */
    recordReplOffsetBaseline(c);

    /* blmpopCommand -> listPopRangeAndReplyWithKey(): lookupKey of the ready key
     * (replyBlockingTrackKeyRead), initDeferredReplyBuffer(), reply into the
     * deferred buffer, LPOP queued in also_propagate, KSN "lpop" -> the module
     * calls RM_BlockClient() (c->flag.blocked, deferred buffer kept). */
    if (ready_key_offset != -1) replyBlockingTrackKeyRead(c->db, key);
    c->deferred_reply_bytes = 0;
    appendDeferredReplyBlock(c, "*2\r\n$1\r\nk\r\n*1\r\n$5\r\nvalue\r\n");
    server.also_propagate.numops = 1;
    if (!ksn_block) {
        /* Control: no module blocks the client, the reply lands in the COB
         * before finalize (commitDeferredReplyBuffer(c, 1)). */
        listJoin(c->reply, c->deferred_reply);
        c->deferred_reply_bytes = ULLONG_MAX;
    }
    /* call() runs computeCommandBlockingOffset(). Run it here before the blocked
     * flag is set, which only skips its isClientBlockedByModule() gate (needs a
     * module handle); with execution_nesting > 0 a replicating command
     * contributes -1 either way. */
    computeCommandBlockingOffset(c);
    if (ksn_block) {
        c->flag.blocked = 1;
        commitDeferredReplyBuffer(c, 1); /* skipped: the client is blocked */
        EXPECT_EQ(listLength(c->reply), 0u);
    }

    /* processCommand() */
    finalizeCommandReplyBlocking(c);

    /* unblockClientOnKey(): exitExecutionUnit(); afterCommand() ->
     * postExecutionUnitOperations(): propagate the LPOP, stamp the unit. */
    server.execution_nesting = 0;
    server.also_propagate.numops = 0;
    server.primary_repl_offset = pop_offset;
    replyBlockingStampExecutionUnit();
    c->flag.reexecuting_command = 0;
    server.current_client = nullptr;
    if (!ksn_block) return c;

    /* The module's worker calls RM_UnblockClient(); moduleHandleBlockedClients()
     * -> commitDeferredReplyBuffer(c, 0). Its body up to
     * prepareClientToWrite(), which needs a connection. */
    c->flag.blocked = 0;
    replyBlockingSnapshotBeforeDeferredReplyCommit(c);
    listJoin(c->reply, c->deferred_reply);
    c->reply_bytes += c->deferred_reply_bytes;
    c->deferred_reply_bytes = ULLONG_MAX;
    replyBlockingApplyDeferredReplyBoundary(c);
    return c;
}

static void freeReexecClient(client *c) {
    replyBlockingClientReset(c);
    listRelease(c->reply);
    listRelease(c->deferred_reply);
    zfree(c);
}

/* When the key was made ready by a write that propagated nothing (or is
 * already durable), nothing raises the command offset during call(); the LPOP
 * of the re-execution propagates at 150 and is not durable (fsynced at 100),
 * so the deferred pop reply must be held at 150. */
TEST_F(CobDeferredReplyBoundaryTest, ReexecutedPopReplyHeldUntilPopIsDurable) {
    struct serverCommand blmpop_cmd = {};
    blmpop_cmd.declared_name = (char *)"blmpop";
    blmpop_cmd.flags = CMD_WRITE | CMD_BLOCKING;
    blmpop_cmd.proc = blmpopCommand;
    robj *key = createStringObject("k", 1);

    server.primary_repl_offset = 100;
    server.fsynced_reploff = 100;
    server.reply_blocking.previous_acked_offset = 100;

    client *c = runReexecutedPop(&blmpop_cmd, key, -1, 150, true);

    /* The popped element is now in the COB and the LPOP at 150 is not durable. */
    ASSERT_EQ(listLength(c->reply), 1u);
    ASSERT_LT(getDurablyCommittedOffset(), 150);
    EXPECT_EQ(listLength(c->reply_blocking_state.blocked_responses), 1u)
        << "pop reply committed to the COB with no held boundary: it is sent while the LPOP (offset 150) "
           "is not durable (durable offset "
        << getDurablyCommittedOffset() << ")";
    if (listLength(c->reply_blocking_state.blocked_responses) > 0) {
        blockedResponse *br = (blockedResponse *)listNodeValue(listLast(c->reply_blocking_state.blocked_responses));
        EXPECT_EQ(br->primary_repl_offset, 150);
    }
    EXPECT_EQ(listLength(server.reply_blocking.clients_waiting_ack), 1u);

    freeReexecClient(c);
    decrRefCount(key);
}

/* Same path with the usual trigger, a replicated LPUSH at 120 that is not yet
 * durable: the read raises the command offset to 120, but the reply must still
 * be held at the LPOP's offset 150, so an fsync covering only 120 cannot
 * release it. */
TEST_F(CobDeferredReplyBoundaryTest, ReexecutedPopReplyNotReleasedByReadyKeyAck) {
    struct serverCommand blmpop_cmd = {};
    blmpop_cmd.declared_name = (char *)"blmpop";
    blmpop_cmd.flags = CMD_WRITE | CMD_BLOCKING;
    blmpop_cmd.proc = blmpopCommand;
    robj *key = createStringObject("k", 1);

    server.fsynced_reploff = 100;
    server.reply_blocking.previous_acked_offset = 100;
    server.primary_repl_offset = 120;
    markKeyDirty(key, server.db[0]); /* LPUSH k stamped at 120 */

    client *c = runReexecutedPop(&blmpop_cmd, key, 120, 150, true);

    ASSERT_EQ(listLength(c->reply), 1u);
    ASSERT_EQ(listLength(c->reply_blocking_state.blocked_responses), 1u);
    blockedResponse *br = (blockedResponse *)listNodeValue(listLast(c->reply_blocking_state.blocked_responses));
    EXPECT_EQ(br->primary_repl_offset, 150)
        << "pop reply held at the ready key's offset, not at the LPOP's offset 150: an ack of "
        << br->primary_repl_offset << " releases the popped element while the LPOP is not durable";

    freeReexecClient(c);
    decrRefCount(key);
}

/* Without a module KSN block, the same re-execution is held at the LLONG_MAX
 * placeholder and stamped with the LPOP's offset 150 when the unit propagates. */
TEST_F(CobDeferredReplyBoundaryTest, ControlReexecutedPopWithoutKsnBlockHeldAtPopOffset) {
    struct serverCommand blmpop_cmd = {};
    blmpop_cmd.declared_name = (char *)"blmpop";
    blmpop_cmd.flags = CMD_WRITE | CMD_BLOCKING;
    blmpop_cmd.proc = blmpopCommand;
    robj *key = createStringObject("k", 1);

    server.primary_repl_offset = 100;
    server.fsynced_reploff = 100;
    server.reply_blocking.previous_acked_offset = 100;

    client *c = runReexecutedPop(&blmpop_cmd, key, -1, 150, false);

    ASSERT_EQ(listLength(c->reply), 1u);
    ASSERT_EQ(listLength(c->reply_blocking_state.blocked_responses), 1u);
    blockedResponse *br = (blockedResponse *)listNodeValue(listLast(c->reply_blocking_state.blocked_responses));
    EXPECT_EQ(br->primary_repl_offset, 150);

    freeReexecClient(c);
    decrRefCount(key);
}

/* ===== Slot import stamped by an intervening unit =====
 *
 * A slot import client's write is tracked at the LLONG_MAX placeholder, and
 * postExecutionUnitOperations() skips the stamp while the import client is
 * server.current_client, so that commandProcessed() stamps it after the import
 * stream has been fed and primary_repl_offset covers the write.
 *
 * Between call() and commandProcessed(), processCommand() runs
 * handleClientsBlockedOnKeys(). unblockClientOnKey() and
 * moduleUnblockClientOnKey() set server.current_client to the unblocked client
 * and call afterCommand() -> postExecutionUnitOperations() at nesting 0. The
 * slot-import gate is false then, so the import client's pending key must not
 * be stamped at the pre-import offset, which is already acknowledged. The test
 * drives that sequence of engine calls. */

static void ensureModuleSystemForPostExecUnit(void) {
    /* postExecutionUnitOperations() reads the module post-exec job list,
     * created by moduleInitModulesSystem(). Release the GIL it takes so a later
     * suite (test_bgiteration) can initialise the module system again. */
    static bool initialised = false;
    if (initialised || server.loadmodule_queue != nullptr) return;
    moduleInitModulesSystem();
    moduleReleaseGIL();
    initialised = true;
}

/* slotMigrationJob is opaque outside cluster_migrateslots.c and its
 * constructor is static. isImportSlotMigrationJob() only reads the first field
 * (slotMigrationJobType type; SLOT_MIGRATION_IMPORT == 1), so a zeroed block
 * with type = 1 is what a real import job looks like to the code under test. */
static slotMigrationJob *createFakeImportJob(void) {
    int *job = (int *)zcalloc(4096);
    job[0] = 1; /* SLOT_MIGRATION_IMPORT */
    return (slotMigrationJob *)job;
}

TEST_F(FullReplyBlockingTest, SlotImportKeyNotStampedByInterveningUnit) {
    ensureModuleSystemForPostExecUnit();
    client *old_current_client = server.current_client;
    int old_nesting = server.execution_nesting;
    server.execution_nesting = 0;
    ASSERT_EQ(server.also_propagate.numops, 0);

    slotMigrationJob *job = createFakeImportJob();
    client *import_client = (client *)zcalloc(sizeof(client));
    replyBlockingClientInit(import_client);
    import_client->slot_migration_job = job;
    client *unblocked_client = (client *)zcalloc(sizeof(client));
    replyBlockingClientInit(unblocked_client);
    client *reader = (client *)zcalloc(sizeof(client));
    replyBlockingClientInit(reader);
    robj *key_a = createStringObject("imported-a", 10);
    robj *key_b = createStringObject("imported-b", 10);

    /* Control: without an intervening unit the import write gets the
     * post-import offset, as designed. */
    server.primary_repl_offset = 100;
    server.reply_blocking.previous_acked_offset = 100;
    server.current_client = import_client;
    ASSERT_TRUE(replyBlockingIsSlotImportRunning());
    trackModifiedKey(server.db[0], key_a); /* signalModifiedKey in call() */
    postExecutionUnitOperations();         /* afterCommand: skipped */
    ASSERT_EQ(getUncommittedKeyOffset((sds)objectGetVal(key_a), server.db[0],
                                      server.reply_blocking.previous_acked_offset),
              LLONG_MAX);
    server.primary_repl_offset = 150; /* replicationFeedStreamFromSlotImport */
    replyBlockingStampSlotImport();   /* commandProcessed() */
    ASSERT_EQ(getUncommittedKeyOffset((sds)objectGetVal(key_a), server.db[0],
                                      server.reply_blocking.previous_acked_offset),
              150);

    /* 1. Everything up to P = 150 is acknowledged (AOF fsynced). */
    server.reply_blocking.previous_acked_offset = 150;

    /* 2. The import client writes key_b; its afterCommand skips the stamp. */
    server.current_client = import_client;
    trackModifiedKey(server.db[0], key_b);
    postExecutionUnitOperations();
    ASSERT_EQ(getUncommittedKeyOffset((sds)objectGetVal(key_b), server.db[0],
                                      server.reply_blocking.previous_acked_offset),
              LLONG_MAX);

    /* 3. processCommand -> handleClientsBlockedOnKeys -> unblockClientOnKey:
     * current_client is the unblocked client, its re-executed command
     * propagates nothing, then afterCommand -> postExecutionUnitOperations. */
    server.current_client = unblocked_client;
    ASSERT_FALSE(replyBlockingIsSlotImportRunning());
    postExecutionUnitOperations();
    server.current_client = import_client;

    /* 4. commandProcessed: the import stream is fed (P' = 200), stamp. */
    server.primary_repl_offset = 200;
    replyBlockingStampSlotImport();
    server.current_client = old_current_client;

    /* The imported write to key_b is covered only by offset 200, which is not
     * acknowledged yet, so key_b must still be uncommitted. */
    long long key_b_offset = getUncommittedKeyOffset((sds)objectGetVal(key_b), server.db[0],
                                                     server.reply_blocking.previous_acked_offset);
    EXPECT_EQ(key_b_offset, 200);

    /* 5. A GET key_b must be held until offset 200 is durable. */
    server.current_client = reader;
    reader->reply_blocking_state.offset.recorded = true;
    reader->reply_blocking_state.current_command_repl_offset = -1;
    replyBlockingTrackKeyRead(server.db[0], key_b);
    EXPECT_EQ(reader->reply_blocking_state.current_command_repl_offset, 200);

    server.current_client = old_current_client;
    server.execution_nesting = old_nesting;
    reader->reply_blocking_state.offset.recorded = false;
    replyBlockingClientReset(reader);
    replyBlockingClientReset(unblocked_client);
    import_client->slot_migration_job = nullptr;
    replyBlockingClientReset(import_client);
    zfree(reader);
    zfree(unblocked_client);
    zfree(import_client);
    zfree(job);
    decrRefCount(key_a);
    decrRefCount(key_b);
}

/* Turning the offload off while a write with no reply (a module timer) is
 * tracked but not on disk must sync the AOF before the tracking is dropped:
 * a read queued in the same iteration carries no boundary any more. */
TEST_F(ReplyBlockingEnableFlushTest, DisablingWithTrackedWriteSyncsFirst) {
    server.bio_aof_offload_enabled = 1;
    server.aof_fsync = AOF_FSYNC_ALWAYS;
    replyBlockingReset();
    ASSERT_TRUE(isPrimaryReplyBlockingEnabled());
    flushAppendOnlyFile(0); /* consume the synchronous first flush */

    robj *key = createStringObject("timer:k", 7);
    server.primary_repl_offset = 100;
    markKeyDirty(key, server.db[0]);
    server.aof_buf = sdscat(server.aof_buf, "*3\r\n$3\r\nSET\r\n$7\r\ntimer:k\r\n$1\r\nv\r\n");
    ASSERT_EQ(listLength(server.reply_blocking.clients_waiting_ack), 0u);

    /* CONFIG SET bio-aof-offload-enabled no: the callback sees the new value. */
    server.bio_aof_offload_enabled = 0;
    replyBlockingReset();
    EXPECT_EQ(sdslen(server.aof_buf), 0u) << "tracking dropped while the write was only in aof_buf";
    EXPECT_GT(server.aof_last_incr_size, 0);
    EXPECT_EQ(server.aof_last_incr_fsync_offset, server.aof_last_incr_size);
    EXPECT_EQ(hashtableSize(server.db[0]->uncommitted_keys), 0u);
    decrRefCount(key);
}

/* Turning the feature on while the AOF is idle and fully fsynced must not leave
 * the synchronous-flush request set for some later, unrelated write. */
TEST_F(ReplyBlockingEnableFlushTest, IdleEnableDoesNotSyncALaterFlush) {
    server.bio_aof_offload_enabled = 0;
    server.aof_fsync = AOF_FSYNC_ALWAYS;
    replyBlockingReset();
    server.bio_aof_offload_enabled = 1;
    replyBlockingReset();
    ASSERT_TRUE(isPrimaryReplyBlockingEnabled());
    flushAppendOnlyFile(0); /* idle: empty buffer, nothing to fsync */

    server.primary_repl_offset = 100;
    server.aof_buf = sdscat(server.aof_buf, "*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$1\r\nv\r\n");
    flushAppendOnlyFile(0);
    bioDrainWorker(BIO_AOF_FSYNC);
    EXPECT_EQ(__atomic_load_n(&server.aof_bio_flush_state, __ATOMIC_ACQUIRE), AOF_BIO_FLUSH_DONE)
        << "the first write after an idle enable was flushed on the main thread";
}

/* A slot import client whose unit deferred its stamp may be freed (or its
 * command aborted) before commandProcessed() settles it. The next
 * beforeSleep() progress notification must settle it, or no later execution
 * unit would ever be stamped and its keys would stay at the placeholder. */
TEST_F(FullReplyBlockingTest, AbandonedSlotImportStampIsSettledBeforeSleep) {
    ensureModuleSystemForPostExecUnit();
    client *old_current_client = server.current_client;
    int old_nesting = server.execution_nesting;
    list *old_clients = server.clients;
    pthread_t old_main_thread = server.main_thread_id;
    server.clients = listCreate();
    server.replicas = listCreate();
    server.main_thread_id = pthread_self();
    server.execution_nesting = 0;
    ASSERT_EQ(server.also_propagate.numops, 0);

    slotMigrationJob *job = createFakeImportJob();
    client *import_client = (client *)zcalloc(sizeof(client));
    replyBlockingClientInit(import_client);
    import_client->slot_migration_job = job;
    client *other = (client *)zcalloc(sizeof(client));
    replyBlockingClientInit(other);
    robj *imported = createStringObject("abandoned-import", 16);
    robj *later = createStringObject("later-write", 11);

    server.primary_repl_offset = 100;
    server.reply_blocking.previous_acked_offset = 100;
    server.current_client = import_client;
    trackModifiedKey(server.db[0], imported);
    postExecutionUnitOperations(); /* the stamp is deferred to commandProcessed() */

    /* The import client goes away: commandProcessed() never runs for it. */
    import_client->slot_migration_job = nullptr;
    server.current_client = nullptr;
    notifyReplyBlockingProgress();

    /* A later unit of another client is stamped at its own offset. */
    server.primary_repl_offset = 150;
    server.current_client = other;
    trackModifiedKey(server.db[0], later);
    postExecutionUnitOperations();
    EXPECT_EQ(getUncommittedKeyOffset((sds)objectGetVal(later), server.db[0],
                                      server.reply_blocking.previous_acked_offset),
              150)
        << "the later unit was never stamped: the slot import stamp stayed pending";

    server.current_client = old_current_client;
    server.execution_nesting = old_nesting;
    replyBlockingClientReset(other);
    replyBlockingClientReset(import_client);
    zfree(other);
    zfree(import_client);
    zfree(job);
    decrRefCount(imported);
    decrRefCount(later);
    listRelease(server.clients);
    listRelease(server.replicas);
    server.clients = old_clients;
    server.main_thread_id = old_main_thread;
}

/* A demoted node keeps its undurable tracking across a disable (it still
 * refuses reads), and drops it once promoted with the feature off. */
TEST_F(FullReplyBlockingTest, PromotionWithFeatureOffDropsKeptTracking) {
    long long old_pending = __atomic_load_n(&server.fsynced_reploff_pending, __ATOMIC_RELAXED);
    list *old_clients = server.clients;
    pthread_t old_main_thread = server.main_thread_id;
    server.clients = listCreate();
    server.replicas = listCreate();
    server.main_thread_id = pthread_self();
    robj *key = createStringObject("dem:off", 7);

    server.primary_repl_offset = 100;
    __atomic_store_n(&server.fsynced_reploff_pending, (long long)50, __ATOMIC_RELAXED);
    server.fsynced_reploff = 50;
    server.reply_blocking.previous_acked_offset = 50;
    markKeyDirty(key, server.db[0]);

    replyBlockingClearPrimaryState(true);
    server.primary_host = sdsnew("127.0.0.1");
    server.aof_fsync = AOF_FSYNC_EVERYSEC; /* CONFIG SET appendfsync everysec */
    replyBlockingReset();
    EXPECT_TRUE(replyBlockingDeniesStaleReads());
    EXPECT_EQ(hashtableSize(server.db[0]->uncommitted_keys), 1u);

    sdsfree(server.primary_host); /* REPLICAOF NO ONE */
    server.primary_host = nullptr;
    replyBlockingOnPromotion();
    EXPECT_FALSE(replyBlockingDeniesStaleReads());
    EXPECT_EQ(hashtableSize(server.db[0]->uncommitted_keys), 0u);

    decrRefCount(key);
    listRelease(server.clients);
    listRelease(server.replicas);
    server.clients = old_clients;
    server.main_thread_id = old_main_thread;
    __atomic_store_n(&server.fsynced_reploff_pending, old_pending, __ATOMIC_RELAXED);
}
