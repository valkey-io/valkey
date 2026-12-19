/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

#include "fake_connection.hpp"

#include <climits>
#include <cstdio>
#include <cstring>

extern "C" {
#include "server.h"

/* Internal types from networking.c */
typedef enum {
    PLAIN_REPLY,
    BULK_STR_REF,
} payloadType;

typedef struct bulkStrRef {
    robj *obj;
    sds str;
} bulkStrRef;

typedef struct __attribute__((__packed__)) payloadHeader {
    size_t payload_len;
    uint64_t reply_len;
    uint16_t slot_and_flags;
    uint8_t payload_type : 1;
    uint8_t track_bytes : 1;
    uint8_t reserved : 6;
} payloadHeader;

typedef struct bufWriteMetadata {
    char *buf;
    size_t bufpos;
    uint64_t data_len;
    int complete;
} bufWriteMetadata;

#define BULK_STR_LEN_PREFIX_MAX_SIZE 24

typedef struct replyIOV {
    int iovcnt;
    int iovsize;
    struct iovec *iov;
    ssize_t iov_len_total;
    size_t last_written_len;
    int limit_reached;
    int prfxcnt;
    char (*prefixes)[BULK_STR_LEN_PREFIX_MAX_SIZE];
    char *crlf;
} replyIOV;

/* Forward declarations for helper functions from networking.c */
void _addReplyToBufferOrList(client *c, const char *s, size_t len);
int inMainThread(void);
int clusterSlotStatsEnabled(int slot);

/* Wrapper functions for static functions in networking.c */
void testOnlyPostWriteToReplica(client *c);
void testOnlyWriteToReplica(client *c);
void testOnlyBackupAndUpdateClientArgv(client *c, int new_argc, robj **new_argv);
size_t testOnlyUpsertPayloadHeader(char *buf, size_t *bufpos, payloadHeader **last_header, uint8_t type, size_t len, int slot, size_t available);
int testOnlyIsCopyAvoidPreferred(client *c, robj *obj);
size_t testOnlyAddReplyPayloadToBuffer(client *c, const void *payload, size_t len, uint8_t payload_type);
size_t testOnlyAddBulkStrRefToBuffer(client *c, const void *payload, size_t len);
void testOnlyAddReplyPayloadToList(client *c, list *reply_list, const char *payload, size_t len, uint8_t payload_type);
void testOnlyAddBulkStrRefToToList(client *c, const void *payload, size_t len);
void testOnlyAddBulkStrRefToBufferOrList(client *c, robj *obj);
void testOnlyInitReplyIOV(client *c, int iovsize, struct iovec *iov_arr, char (*prefixes)[BULK_STR_LEN_PREFIX_MAX_SIZE], char *crlf, replyIOV *reply);
void testOnlyAddPlainBufferToReplyIOV(char *buf, size_t buf_len, replyIOV *reply, bufWriteMetadata *metadata);
void testOnlyAddBulkStringToReplyIOV(char *buf, size_t buf_len, replyIOV *reply, bufWriteMetadata *metadata);
void testOnlyAddEncodedBufferToReplyIOV(char *buf, size_t bufpos, replyIOV *reply, bufWriteMetadata *metadata);
void testOnlyAddBufferToReplyIOV(int encoded, char *buf, size_t bufpos, replyIOV *reply, bufWriteMetadata *metadata);
void testOnlySaveLastWrittenBuf(client *c, bufWriteMetadata *metadata, int bufcnt, size_t totlen, size_t totwritten);
void testOnlyTrimReplyUnusedTailSpace(client *c);
void testOnlyPostWriteToClient(client *c);
/* Non-static engine function exercised directly by the deferred-reply tests. */
void setDeferredReply(client *c, void *node, const char *s, size_t length);
}

/* Test fixture for networking tests.
 * The fake connection itself lives in fake_connection.hpp, shared with the
 * other unit tests that need one. */
class NetworkingTest : public ::testing::Test {
  protected:
    user *saved_default_user;

    void SetUp() override {
        saved_default_user = DefaultUser;
        /* Initialize server fields that are accessed by networking functions */
        server.commandlog[COMMANDLOG_TYPE_LARGE_REPLY].threshold = -1; /* Disable tracking */
        server.debug_client_enforce_reply_list = 0;
        /* Freeing a replica client removes it from the psync-wait rax, which the
         * server creates in initServer(). The fake clients here never go through
         * that path, so create it here. */
        server.replicas_waiting_psync = raxNew();
    }

    void TearDown() override {
        raxFree(server.replicas_waiting_psync);
        server.replicas_waiting_psync = NULL;
        DefaultUser = saved_default_user;
    }
};

TEST_F(NetworkingTest, TestWriteToReplica) {
    client *c = (client *)(zcalloc(sizeof(client)));
    initClientReplicationData(c);
    server.repl_buffer_blocks = listCreate();
    /* Ensure replicas list exists before creating backlog */
    if (!server.replicas) {
        server.replicas = listCreate();
    }
    createReplicationBacklog();
    c->reply = listCreate();
    /* Test 1: Single block write */
    {
        fakeConnection *fake_conn = connCreateFake(1024);
        c->conn = (connection *)fake_conn;

        /* Create replication buffer block */
        replBufBlock *block = (replBufBlock *)(zmalloc(sizeof(replBufBlock) + 128));
        block->size = 128;
        block->used = 64;
        block->refcount = 1; /* Initialize refcount - client will reference it */
        memset(block->buf, 'A', 64);

        /* Setup client state */
        listAddNodeTail(server.repl_buffer_blocks, block);
        c->repl_data->ref_repl_buf_node = listFirst(server.repl_buffer_blocks);
        c->repl_data->ref_block_pos = 0;
        c->bufpos = 0;

        testOnlyWriteToReplica(c);

        ASSERT_EQ(c->nwritten, 64);
        ASSERT_EQ(fake_conn->written, 64u);
        ASSERT_EQ(memcmp(fake_conn->buffer, block->buf, 64), 0);
        ASSERT_EQ((c->write_flags & WRITE_FLAGS_WRITE_ERROR), 0);

        /* Cleanup */
        connFreeFake(fake_conn);
        zfree(block);
        listEmpty(server.repl_buffer_blocks);
    }

    /* Test 2: Multiple blocks write */
    {
        fakeConnection *fake_conn = connCreateFake(1024);
        c->conn = (connection *)fake_conn;

        /* Create multiple replication buffer blocks */
        replBufBlock *block1 = (replBufBlock *)(zmalloc(sizeof(replBufBlock) + 128));
        replBufBlock *block2 = (replBufBlock *)(zmalloc(sizeof(replBufBlock) + 128));
        block1->size = 128;
        block1->used = 64;
        block1->refcount = 1; /* Initialize refcount */
        block2->size = 128;
        block2->used = 32;
        block2->refcount = 0; /* Not referenced by client initially */
        memset(block1->buf, 'A', 64);
        memset(block2->buf, 'B', 32);

        /* Setup client state */
        listAddNodeTail(server.repl_buffer_blocks, block1);
        listAddNodeTail(server.repl_buffer_blocks, block2);
        c->repl_data->ref_repl_buf_node = listFirst(server.repl_buffer_blocks);
        c->repl_data->ref_block_pos = 0;
        c->bufpos = 0;

        testOnlyWriteToReplica(c);

        ASSERT_EQ(c->nwritten, 96); /* 64 + 32 */
        ASSERT_EQ(fake_conn->written, 96u);
        ASSERT_EQ(memcmp(fake_conn->buffer, block1->buf, 64), 0);
        ASSERT_EQ(memcmp(fake_conn->buffer + 64, block2->buf, 32), 0);
        ASSERT_EQ((c->write_flags & WRITE_FLAGS_WRITE_ERROR), 0);

        /* Cleanup */
        connFreeFake(fake_conn);
        zfree(block1);
        zfree(block2);
        listEmpty(server.repl_buffer_blocks);
    }

    /* Test 3: Write error */
    {
        fakeConnection *fake_conn = connCreateFake(1024);
        fake_conn->error = 1; /* Simulate write error */
        c->conn = (connection *)fake_conn;

        /* Create replication buffer block */
        replBufBlock *block = (replBufBlock *)(zmalloc(sizeof(replBufBlock) + 128));
        block->size = 128;
        block->used = 64;
        memset(block->buf, 'A', 64);

        /* Setup client state */
        listAddNodeTail(server.repl_buffer_blocks, block);
        block->refcount = 1;
        c->repl_data->ref_repl_buf_node = listFirst(server.repl_buffer_blocks);
        c->repl_data->ref_block_pos = 0;
        c->bufpos = 0;

        testOnlyWriteToReplica(c);

        ASSERT_LE(c->nwritten, 0);
        ASSERT_NE((c->write_flags & WRITE_FLAGS_WRITE_ERROR), 0);

        /* Cleanup */
        listEmpty(server.repl_buffer_blocks);
        connFreeFake(fake_conn);
        zfree(block);
        c->repl_data->ref_repl_buf_node = nullptr;
    }

    /* Cleanup */
    listRelease(server.repl_buffer_blocks);
    listRelease(c->reply);
    freeClientReplicationData(c);
    zfree(c);

    /* Clean up replication backlog */
    if (server.repl_backlog) {
        if (server.repl_backlog->ref_repl_buf_node) {
            server.repl_backlog->ref_repl_buf_node = NULL;
        }
        raxFree(server.repl_backlog->blocks_index);
        zfree(server.repl_backlog);
        server.repl_backlog = NULL;
    }
}

TEST_F(NetworkingTest, TestPostWriteToReplica) {
    client *c = (client *)(zcalloc(sizeof(client)));
    initClientReplicationData(c);
    server.repl_buffer_blocks = listCreate();
    /* Ensure replicas list exists before creating backlog */
    if (!server.replicas) {
        server.replicas = listCreate();
    }
    createReplicationBacklog();
    c->reply = listCreate();
    /* Test 1: No write case */
    {
        c->nwritten = 0;
        server.stat_net_repl_output_bytes = 0;

        testOnlyPostWriteToReplica(c);

        ASSERT_EQ(server.stat_net_repl_output_bytes, 0);
    }

    /* Test 2: Single block partial write */
    {
        replBufBlock *block = (replBufBlock *)(zmalloc(sizeof(replBufBlock) + 128));
        block->size = 128;
        block->used = 100;
        block->refcount = 1;

        listAddNodeTail(server.repl_buffer_blocks, block);
        c->repl_data->ref_repl_buf_node = listFirst(server.repl_buffer_blocks);
        c->repl_data->ref_block_pos = 20;
        c->nwritten = 30;

        server.stat_net_repl_output_bytes = 0;

        testOnlyPostWriteToReplica(c);

        ASSERT_EQ(server.stat_net_repl_output_bytes, 30);
        ASSERT_EQ(c->repl_data->ref_block_pos, 50u); /* 20 + 30 */
        ASSERT_EQ(c->repl_data->ref_repl_buf_node, listFirst(server.repl_buffer_blocks));
        ASSERT_EQ(block->refcount, 1);

        /* Cleanup */
        zfree(block);
        listEmpty(server.repl_buffer_blocks);
    }

    /* Test 3: Multiple blocks write */
    {
        replBufBlock *block1 = (replBufBlock *)(zmalloc(sizeof(replBufBlock) + 128));
        replBufBlock *block2 = (replBufBlock *)(zmalloc(sizeof(replBufBlock) + 128));
        block1->size = 128;
        block1->used = 64;
        block1->refcount = 1;
        block2->size = 128;
        block2->used = 100;
        block2->refcount = 0;

        listAddNodeTail(server.repl_buffer_blocks, block1);
        listAddNodeTail(server.repl_buffer_blocks, block2);
        c->repl_data->ref_repl_buf_node = listFirst(server.repl_buffer_blocks);
        c->repl_data->ref_block_pos = 30;
        c->nwritten = 50;

        server.stat_net_repl_output_bytes = 0;

        testOnlyPostWriteToReplica(c);

        ASSERT_EQ(server.stat_net_repl_output_bytes, 50);
        ASSERT_EQ(c->repl_data->ref_block_pos, 16u); /* (30 + 50) - 64 */
        ASSERT_EQ(c->repl_data->ref_repl_buf_node, listLast(server.repl_buffer_blocks));
        ASSERT_EQ(block1->refcount, 0);
        ASSERT_EQ(block2->refcount, 1);

        /* Cleanup */
        zfree(block1);
        zfree(block2);
        listEmpty(server.repl_buffer_blocks);
    }

    /* Test 4: Write exactly to block boundary */
    {
        replBufBlock *block = (replBufBlock *)(zmalloc(sizeof(replBufBlock) + 128));
        block->size = 128;
        block->used = 64;
        block->refcount = 1;

        /* Setup client state */
        listAddNodeTail(server.repl_buffer_blocks, block);
        c->repl_data->ref_repl_buf_node = listFirst(server.repl_buffer_blocks);
        c->repl_data->ref_block_pos = 30;
        c->nwritten = 34; /* Should reach exactly the end of block */

        server.stat_net_repl_output_bytes = 0;

        testOnlyPostWriteToReplica(c);

        ASSERT_EQ(server.stat_net_repl_output_bytes, 34);
        ASSERT_EQ(c->repl_data->ref_block_pos, 64u);
        ASSERT_EQ(c->repl_data->ref_repl_buf_node, listFirst(server.repl_buffer_blocks));
        ASSERT_EQ(block->refcount, 1); /* we don't free the last block even if it's fully written */

        /* Cleanup */
        zfree(block);
        c->repl_data->ref_repl_buf_node = nullptr;
        listEmpty(server.repl_buffer_blocks);
    }

    /* Cleanup */
    freeClientReplicationData(c);
    raxFree(server.repl_backlog->blocks_index);
    zfree(server.repl_backlog);
    listRelease(server.repl_buffer_blocks);
    listRelease(c->reply);
    zfree(c);
}

TEST_F(NetworkingTest, TestReplicaCompressionStateIoGates) {
    client *c = (client *)(zcalloc(sizeof(client)));
    initClientReplicationData(c);
    c->flag.replica = 1;
    c->reply = listCreate();
    /* No backlog cursor, so the compression branch alone decides the result. */
    replicaCompressionState *compression = (replicaCompressionState *)zcalloc(sizeof(*compression));
    compression->out_buf = sdsnewlen("compressed", 10);
    compression->out_buf_pos = 4;
    c->repl_data->repl_compression = compression;
    size_t staging =
        zmalloc_size(compression) + sdsAllocSize(compression->out_buf) + compression->compressor.ctx_memory;

    const int states[] = {CLIENT_PENDING_IO, CLIENT_COMPLETED_IO, CLIENT_IDLE};
    size_t mem[3];
    for (int s = 0; s < 3; s++) {
        c->io_write_state = states[s];
        ASSERT_EQ(clientHasPendingReplies(c), states[s] == CLIENT_IDLE) << "state " << states[s];
        mem[s] = getClientMemoryUsage(c, NULL);
    }
    ASSERT_EQ(mem[1], mem[0] + staging);
    ASSERT_EQ(mem[2], mem[1]);

    c->repl_data->repl_compression = NULL;
    sdsfree(compression->out_buf);
    zfree(compression);
    c->flag.replica = 0;
    freeClientReplicationData(c);
    listRelease(c->reply);
    zfree(c);
}

TEST_F(NetworkingTest, TestBackupAndUpdateClientArgv) {
    client *c = (client *)(zmalloc(sizeof(client)));
    /* Test 1: Initial backup of arguments */
    c->argc = 2;
    robj **initial_argv = (robj **)(zmalloc(sizeof(robj *) * 2));
    c->argv = initial_argv;
    c->argv[0] = createObject(OBJ_STRING, sdscatfmt(sdsempty(), "test"));
    c->argv[1] = createObject(OBJ_STRING, sdscatfmt(sdsempty(), "test2"));
    c->original_argv = nullptr;

    testOnlyBackupAndUpdateClientArgv(c, 3, nullptr);

    ASSERT_NE(c->argv, initial_argv);
    ASSERT_EQ(c->original_argv, initial_argv);
    ASSERT_EQ(c->original_argc, 2);
    ASSERT_EQ(c->argc, 3);
    ASSERT_EQ(c->argv_len, 3);
    ASSERT_EQ(c->argv[0]->refcount, 2u);
    ASSERT_EQ(c->argv[1]->refcount, 2u);
    ASSERT_EQ(c->argv[2], nullptr);

    /* Test 2: Direct argv replacement */
    robj **new_argv = (robj **)(zmalloc(sizeof(robj *) * 2));
    new_argv[0] = createObject(OBJ_STRING, sdscatfmt(sdsempty(), "test"));
    new_argv[1] = createObject(OBJ_STRING, sdscatfmt(sdsempty(), "test2"));

    testOnlyBackupAndUpdateClientArgv(c, 2, new_argv);

    ASSERT_EQ(c->argv, new_argv);
    ASSERT_EQ(c->argc, 2);
    ASSERT_EQ(c->argv_len, 2);
    ASSERT_NE(c->original_argv, c->argv);
    ASSERT_EQ(c->original_argv, initial_argv);
    ASSERT_EQ(c->original_argc, 2);
    ASSERT_EQ(c->original_argv[0]->refcount, 1u);
    ASSERT_EQ(c->original_argv[1]->refcount, 1u);

    /* Test 3: Expanding argc */
    testOnlyBackupAndUpdateClientArgv(c, 4, nullptr);

    ASSERT_EQ(c->argc, 4);
    ASSERT_EQ(c->argv_len, 4);
    ASSERT_NE(c->argv[0], nullptr);
    ASSERT_NE(c->argv[1], nullptr);
    ASSERT_EQ(c->argv[2], nullptr);
    ASSERT_EQ(c->argv[3], nullptr);
    ASSERT_EQ(c->original_argv, initial_argv);

    /* Cleanup */
    for (int i = 0; i < c->original_argc; i++) {
        decrRefCount(c->original_argv[i]);
    }
    zfree(c->original_argv);

    for (int i = 0; i < c->argc; i++) {
        if (c->argv[i]) decrRefCount(c->argv[i]);
    }
    zfree(c->argv);
    zfree(c);
}

TEST_F(NetworkingTest, TestRewriteClientCommandArgument) {
    client *c = (client *)(zmalloc(sizeof(client)));
    c->argc = 3;
    robj **initial_argv = (robj **)(zmalloc(sizeof(robj *) * 3));
    c->argv = initial_argv;
    c->original_argv = nullptr;
    c->argv_len_sum = 0;

    /* Initialize client with command "SET key value" */
    c->argv[0] = createStringObject("SET", 3);
    robj *original_key = createStringObject("key", 3);
    c->argv[1] = original_key;
    c->argv[2] = createStringObject("value", 5);
    c->argv_len_sum = 11; // 3 + 3 + 5

    /* Test 1: Rewrite existing argument */
    robj *newval = createStringObject("newkey", 6);
    rewriteClientCommandArgument(c, 1, newval);

    ASSERT_EQ(c->argv[1], newval);
    ASSERT_EQ(c->argv[1]->refcount, 2u);
    ASSERT_EQ(c->argv_len_sum, 14u); // 3 + 6 + 5
    ASSERT_EQ(c->original_argv, initial_argv);
    ASSERT_EQ(c->original_argv[1], original_key);
    ASSERT_EQ(c->original_argv[1]->refcount, 1u);

    /* Test 2: Extend argument vector */
    robj *extraval = createStringObject("extra", 5);
    rewriteClientCommandArgument(c, 3, extraval);

    ASSERT_EQ(c->argc, 4);
    ASSERT_EQ(c->argv[3], extraval);
    ASSERT_EQ(c->argv_len_sum, 19u); // 3 + 6 + 5 + 5
    ASSERT_EQ(c->original_argv, initial_argv);

    /* Cleanup */
    for (int i = 0; i < c->argc; i++) {
        if (c->argv[i]) decrRefCount(c->argv[i]);
    }
    zfree(c->argv);

    for (int i = 0; i < c->original_argc; i++) {
        if (c->original_argv[i]) decrRefCount(c->original_argv[i]);
    }
    zfree(c->original_argv);

    decrRefCount(newval);
    decrRefCount(extraval);

    zfree(c);
}

/* Helper function to create test client */
static client *createTestClient(void) {
    client *c = (client *)(zcalloc(sizeof(client)));

    c->buf = (char *)zmalloc_usable(PROTO_REPLY_CHUNK_BYTES, &c->buf_usable_size);
    c->reply = listCreate();
    listSetFreeMethod(c->reply, freeClientReplyValue);
    listSetDupMethod(c->reply, dupClientReplyValue);
    /* dummy connection to bypass assert in closeClientOnOutputBufferLimitReached */
    c->conn = (connection *)c;
    c->deferred_reply_bytes = ULLONG_MAX;

    return c;
}

static void freeReplyOffloadClient(client *c) {
    listRelease(c->reply);
    zfree(c->buf);
    zfree(c);
}

/* Each bulk offload puts 2 pointers to a reply buffer */
#define PTRS_LEN (sizeof(void *) * 2)

TEST_F(NetworkingTest, TestAddRepliesWithOffloadsToBuffer) {
    client *c = createTestClient();
    /* Test 1: Add bulk offloads to the buffer */
    robj *obj = createObject(OBJ_STRING, sdscatfmt(sdsempty(), "test"));
    testOnlyAddBulkStrRefToBufferOrList(c, obj);

    ASSERT_EQ(obj->refcount, 2u);
    ASSERT_EQ(c->bufpos, sizeof(payloadHeader) + PTRS_LEN);

    payloadHeader *header1 = c->last_header;
    ASSERT_EQ(header1->payload_type, BULK_STR_REF);
    ASSERT_EQ(header1->payload_len, PTRS_LEN);

    robj *ptr;
    memcpy(&ptr, c->buf + sizeof(payloadHeader), sizeof(ptr));
    ASSERT_EQ(obj, ptr);

    robj *obj2 = createObject(OBJ_STRING, sdscatfmt(sdsempty(), "test2"));
    testOnlyAddBulkStrRefToBufferOrList(c, obj2);

    /* 2 offloads expected in c->buf */
    ASSERT_EQ(c->bufpos, sizeof(payloadHeader) + 2 * PTRS_LEN);
    ASSERT_EQ(header1->payload_type, BULK_STR_REF);
    ASSERT_EQ(header1->payload_len, 2 * PTRS_LEN);

    memcpy(&ptr, c->buf + sizeof(payloadHeader) + PTRS_LEN, sizeof(ptr));
    ASSERT_EQ(obj2, ptr);

    /* Test 2: Add plain reply to the buffer */
    const char *plain = "+OK\r\n";
    size_t plain_len = strlen(plain);
    _addReplyToBufferOrList(c, plain, plain_len);

    /* 2 offloads and plain reply expected in c->buf. So 2 headers expected as well */
    ASSERT_EQ(c->bufpos, 2 * sizeof(payloadHeader) + 2 * PTRS_LEN + plain_len);
    ASSERT_EQ(header1->payload_type, BULK_STR_REF);
    ASSERT_EQ(header1->payload_len, 2 * PTRS_LEN);
    payloadHeader *header2 = c->last_header;
    ASSERT_EQ(header2->payload_type, PLAIN_REPLY);
    ASSERT_EQ(header2->payload_len, plain_len);

    /* Add more plain replies. Check same plain reply header updated properly */
    for (int i = 0; i < 9; ++i) _addReplyToBufferOrList(c, plain, plain_len);
    ASSERT_EQ(c->bufpos, 2 * sizeof(payloadHeader) + 2 * PTRS_LEN + 10 * plain_len);
    ASSERT_EQ(header2->payload_type, PLAIN_REPLY);
    ASSERT_EQ(header2->payload_len, plain_len * 10);

    /* Test 3: Add one more bulk offload to the buffer */
    testOnlyAddBulkStrRefToBufferOrList(c, obj);
    ASSERT_EQ(obj->refcount, 3u);
    ASSERT_EQ(c->bufpos, 3 * sizeof(payloadHeader) + 3 * PTRS_LEN + 10 * plain_len);
    payloadHeader *header3 = c->last_header;
    ASSERT_EQ(header3->payload_type, BULK_STR_REF);

    memcpy(&ptr, (char *)c->last_header + sizeof(payloadHeader), sizeof(ptr));
    ASSERT_EQ(obj, ptr);

    releaseReplyReferences(c);
    decrRefCount(obj);
    decrRefCount(obj2);

    freeReplyOffloadClient(c);
}

TEST_F(NetworkingTest, TestAddRepliesWithOffloadsToList) {
    /* Required for isCopyAvoidPreferred / isCopyAvoidIndicatedByIOThreads */
    int io_threads_num = server.io_threads_num;
    int min_io_threads_for_copy_avoid = server.min_io_threads_copy_avoid;
    server.io_threads_num = 1;
    server.min_io_threads_copy_avoid = 1;

    client *c = createTestClient();

    // Mock ACL
    user u;
    DefaultUser = &u;
    DefaultUser->flags = USER_FLAG_NOPASS;
    /* Test 1: Add bulk offloads to the reply list */
    /* Select reply length so that there is place for 2 headers and 4 bytes only
     * 4 bytes is not enough for object pointer(s)
     * This will force bulk offload to be added to reply list
     */
    size_t reply_len = c->buf_usable_size - 2 * sizeof(payloadHeader) - 4;
    char *reply = (char *)zmalloc(reply_len);
    memset(reply, 'a', reply_len);
    _addReplyToBufferOrList(c, reply, reply_len);
    ASSERT_TRUE(c->flag.buf_encoded);
    ASSERT_EQ(c->bufpos, sizeof(payloadHeader) + reply_len);
    ASSERT_EQ(listLength(c->reply), 0u);

    /* As bulk offload header+pointer can't be accommodated in c->buf
     * then one block is expected in c->reply */
    robj *obj = createObject(OBJ_STRING, sdscatfmt(sdsempty(), "test"));
    testOnlyAddBulkStrRefToBufferOrList(c, obj);
    ASSERT_EQ(obj->refcount, 2u);
    ASSERT_EQ(c->bufpos, sizeof(payloadHeader) + reply_len);
    ASSERT_EQ(listLength(c->reply), 1u);

    /* Check bulk offload header+pointer inside c->reply */
    listIter iter;
    listRewind(c->reply, &iter);
    listNode *next = listNext(&iter);
    clientReplyBlock *blk = (clientReplyBlock *)(listNodeValue(next));

    ASSERT_EQ(blk->used, sizeof(payloadHeader) + PTRS_LEN);
    payloadHeader *header1 = blk->last_header;
    ASSERT_EQ(header1->payload_type, BULK_STR_REF);
    ASSERT_EQ(header1->payload_len, PTRS_LEN);

    robj *ptr;
    memcpy(&ptr, blk->buf + sizeof(payloadHeader), sizeof(ptr));
    ASSERT_EQ(obj, ptr);

    /* Test 2: Add one more bulk offload to the reply list */
    testOnlyAddBulkStrRefToBufferOrList(c, obj);
    ASSERT_EQ(obj->refcount, 3u);
    ASSERT_EQ(listLength(c->reply), 1u);
    ASSERT_EQ(blk->used, sizeof(payloadHeader) + 2 * PTRS_LEN);
    ASSERT_EQ(header1->payload_type, BULK_STR_REF);
    ASSERT_EQ(header1->payload_len, 2 * PTRS_LEN);

    /* Test 3: Add plain replies to cause reply list grow */
    while (reply_len < blk->size - blk->used) _addReplyToBufferOrList(c, reply, reply_len);
    _addReplyToBufferOrList(c, reply, reply_len);

    ASSERT_EQ(listLength(c->reply), 2u);
    /* last header in 1st block */
    payloadHeader *header2 = blk->last_header;
    listRewind(c->reply, &iter);
    listNext(&iter);
    next = listNext(&iter);
    clientReplyBlock *blk2 = (clientReplyBlock *)(listNodeValue(next));
    /* last header in 2nd block */
    payloadHeader *header3 = blk2->last_header;
    ASSERT_EQ(header2->payload_type, PLAIN_REPLY);
    ASSERT_EQ(header3->payload_type, PLAIN_REPLY);
    ASSERT_EQ((header2->payload_len + header3->payload_len) % reply_len, 0u);

    zfree(reply);
    decrRefCount(obj);

    releaseReplyReferences(c);
    freeReplyOffloadClient(c);

    /* Restore modified values */
    server.io_threads_num = io_threads_num;
    server.min_io_threads_copy_avoid = min_io_threads_for_copy_avoid;
}

/* RESP size of a bulk string reply: $<len>\r\n<data>\r\n */
static size_t bulkReplyLogicalLen(size_t str_len) {
    return digits10(str_len) + 3 + str_len + 2;
}

static sds makeSStr(char c, size_t len) {
    sds s = sdsnewlen(NULL, len);
    memset(s, c, len);
    return s;
}

TEST_F(NetworkingTest, TestCopyAvoidedReplyLenAccountedAtEnqueue) {
    client *c = createTestClient();
    /* Mock ACL: the fixture restores DefaultUser after fatal assertions too. */
    user u = {};
    u.flags = USER_FLAG_NOPASS;
    DefaultUser = &u;

    /* Bulk offload in the static buffer: accounted immediately. */
    robj *obj = createObject(OBJ_STRING, sdscatfmt(sdsempty(), "test"));
    size_t expected = bulkReplyLogicalLen(4);
    testOnlyAddBulkStrRefToBufferOrList(c, obj);
    EXPECT_EQ(c->io_tracked_reply_len, expected);
    ASSERT_NE(c->last_header, nullptr);
    EXPECT_EQ(c->last_header->reply_len, expected);

    /* Extending the same header accumulates the logical length. */
    robj *obj2 = createObject(OBJ_STRING, makeSStr('x', 100));
    expected += bulkReplyLogicalLen(100);
    testOnlyAddBulkStrRefToBufferOrList(c, obj2);
    payloadHeader *bulk_header = c->last_header;
    EXPECT_EQ(c->io_tracked_reply_len, expected);
    EXPECT_EQ(bulk_header->reply_len, expected);

    /* Plain replies are not part of the logical tracking. */
    _addReplyToBufferOrList(c, "+OK\r\n", 5);
    EXPECT_EQ(c->io_tracked_reply_len, expected);

    /* Fill the static buffer so the next offload must spill to the list. */
    size_t fill_len = c->buf_usable_size - c->bufpos - 8;
    char *fill = (char *)zmalloc(fill_len);
    memset(fill, 'f', fill_len);
    _addReplyToBufferOrList(c, fill, fill_len);
    zfree(fill);
    EXPECT_EQ(c->bufpos, c->buf_usable_size - 8);

    robj *big = createObject(OBJ_STRING, makeSStr('y', 16 * 1024));
    expected += bulkReplyLogicalLen(16 * 1024);
    testOnlyAddBulkStrRefToBufferOrList(c, big);
    EXPECT_EQ(listLength(c->reply), 1u);
    EXPECT_EQ(c->io_tracked_reply_len, expected);

    /* Releasing everything brings the tracked length back to zero. */
    releaseReplyReferences(c);
    EXPECT_EQ(c->io_tracked_reply_len, 0u);

    decrRefCount(obj);
    decrRefCount(obj2);
    decrRefCount(big);
    freeReplyOffloadClient(c);
}

TEST_F(NetworkingTest, TestDemandBulkReplyLenTransitions) {
    client *c = createTestClient();
    c->flag.ever_authenticated = 1;
    clientBufferLimitsConfig saved_limits = server.client_obuf_limits[CLIENT_TYPE_NORMAL];
    memset(&server.client_obuf_limits[CLIENT_TYPE_NORMAL], 0, sizeof(saved_limits));
    robj *obj = createObject(OBJ_STRING, makeSStr('x', 128));
    size_t logical = bulkReplyLogicalLen(128);
    size_t output_usage;

    testOnlyAddBulkStrRefToBufferOrList(c, obj);
    EXPECT_EQ(c->io_tracked_reply_len, 0u);
    getClientMemoryUsage(c, &output_usage);
    EXPECT_GE(output_usage, logical);
    EXPECT_EQ(c->io_tracked_reply_len, logical);
    EXPECT_EQ(c->pending_bulk_header, nullptr);

    /* An observed header and all future appends stay exact. */
    testOnlyAddBulkStrRefToBufferOrList(c, obj);
    EXPECT_EQ(c->io_tracked_reply_len, 2 * logical);
    _addReplyToBufferOrList(c, "+OK\r\n", 5);
    testOnlyAddBulkStrRefToBufferOrList(c, obj);
    payloadHeader *header = c->last_header;
    EXPECT_EQ(c->io_tracked_reply_len, 2 * logical);

    /* Limits change without changing track_bytes: finalize the pending
     * header before the immediately accounted append reuses it. */
    server.client_obuf_limits[CLIENT_TYPE_NORMAL].hard_limit_bytes = 1ULL << 30;
    testOnlyAddBulkStrRefToBufferOrList(c, obj);
    EXPECT_EQ(c->last_header, header);
    EXPECT_EQ(c->pending_bulk_header, nullptr);
    getClientMemoryUsage(c, &output_usage);
    EXPECT_EQ(c->io_tracked_reply_len, 4 * logical);
    EXPECT_EQ(header->reply_len, 2 * logical);
    server.client_obuf_limits[CLIENT_TYPE_NORMAL].hard_limit_bytes = 0;
    testOnlyAddBulkStrRefToBufferOrList(c, obj);
    EXPECT_EQ(c->io_tracked_reply_len, 5 * logical);

    _addReplyToBufferOrList(c, "+OK\r\n", 5);
    testOnlyAddBulkStrRefToBufferOrList(c, obj);
    unsigned long long net_before = c->net_output_bytes_curr_cmd;
    server.commandlog[COMMANDLOG_TYPE_LARGE_REPLY].threshold = 1048576;
    testOnlyAddBulkStrRefToBufferOrList(c, obj);
    EXPECT_EQ(c->io_tracked_reply_len, 7 * logical);
    EXPECT_EQ(c->net_output_bytes_curr_cmd, net_before + logical);

    server.commandlog[COMMANDLOG_TYPE_LARGE_REPLY].threshold = -1;
    testOnlyAddBulkStrRefToBufferOrList(c, obj);
    c->obuf_soft_limit_reached_time = 1;
    testOnlyAddBulkStrRefToBufferOrList(c, obj);
    EXPECT_EQ(c->pending_bulk_header, nullptr);
    EXPECT_EQ(c->io_tracked_reply_len, 9 * logical);
    c->obuf_soft_limit_reached_time = 0;

    /* A fresh unobserved header can be released without computing its size. */
    _addReplyToBufferOrList(c, "+OK\r\n", 5);
    testOnlyAddBulkStrRefToBufferOrList(c, obj);
    header = c->last_header;
    EXPECT_EQ(header->reply_len, 0u);
    releaseReplyReferences(c);
    EXPECT_EQ(header->reply_len, 0u);
    EXPECT_EQ(c->io_tracked_reply_len, 0u);
    EXPECT_EQ(c->pending_bulk_header, nullptr);
    EXPECT_EQ(c->pending_bulk_node, nullptr);
    decrRefCount(obj);
    freeReplyOffloadClient(c);
    server.client_obuf_limits[CLIENT_TYPE_NORMAL] = saved_limits;
}

TEST_F(NetworkingTest, TestDemandBulkReplyLenAdvancesAfterStaticWrite) {
    client *c = createTestClient();
    c->flag.ever_authenticated = 1;
    clientBufferLimitsConfig saved_limits = server.client_obuf_limits[CLIENT_TYPE_NORMAL];
    memset(&server.client_obuf_limits[CLIENT_TYPE_NORMAL], 0, sizeof(saved_limits));
    robj *obj = createObject(OBJ_STRING, makeSStr('x', 128));
    size_t logical = bulkReplyLogicalLen(128);
    size_t count = c->buf_usable_size / sizeof(bulkStrRef) + 5;
    for (size_t i = 0; i < count; i++) testOnlyAddBulkStrRefToBufferOrList(c, obj);
    EXPECT_EQ(c->pending_bulk_node, nullptr);
    EXPECT_EQ(c->io_tracked_reply_len, 0u);
    clientReplyBlock *tail = (clientReplyBlock *)listNodeValue(listLast(c->reply));
    size_t tail_count = tail->last_header->payload_len / sizeof(bulkStrRef);

    /* The static buffer finishes, while the list tail is partially written. */
    c->nwritten = 1;
    c->io_last_written.buf = tail->buf;
    c->io_last_written.bufpos = 0;
    testOnlyPostWriteToClient(c);
    EXPECT_EQ(c->bufpos, 0u);
    EXPECT_EQ(c->pending_bulk_node, listFirst(c->reply));
    EXPECT_EQ(c->io_tracked_reply_len, 0u);
    size_t output_usage;
    getClientMemoryUsage(c, &output_usage);
    EXPECT_EQ(c->io_tracked_reply_len, tail_count * logical);
    EXPECT_EQ(c->pending_bulk_header, nullptr);

    testOnlyAddBulkStrRefToBufferOrList(c, obj);
    EXPECT_EQ(c->io_tracked_reply_len, (tail_count + 1) * logical);
    c->io_last_written.bufpos = tail->used;
    testOnlyPostWriteToClient(c);
    EXPECT_EQ(c->io_tracked_reply_len, 0u);
    EXPECT_EQ(listLength(c->reply), 0u);
    decrRefCount(obj);
    freeReplyOffloadClient(c);
    server.client_obuf_limits[CLIENT_TYPE_NORMAL] = saved_limits;
}

TEST_F(NetworkingTest, TestDemandBulkReplyLenAdvancesThroughListWrites) {
    client *c = createTestClient();
    c->flag.ever_authenticated = 1;
    clientBufferLimitsConfig saved_limits = server.client_obuf_limits[CLIENT_TYPE_NORMAL];
    memset(&server.client_obuf_limits[CLIENT_TYPE_NORMAL], 0, sizeof(saved_limits));
    server.debug_client_enforce_reply_list = 1;
    robj *obj = createObject(OBJ_STRING, makeSStr('x', 128));
    size_t logical = bulkReplyLogicalLen(128);
    size_t count = 3 * c->buf_usable_size / sizeof(bulkStrRef) + 5;
    for (size_t i = 0; i < count; i++) testOnlyAddBulkStrRefToBufferOrList(c, obj);
    clientReplyBlock *tail = (clientReplyBlock *)listNodeValue(listLast(c->reply));
    c->nwritten = 1;
    c->io_last_written.buf = tail->buf;
    c->io_last_written.bufpos = 0;
    testOnlyPostWriteToClient(c);
    EXPECT_EQ(listLength(c->reply), 1u);
    EXPECT_EQ(c->pending_bulk_node, listFirst(c->reply));
    EXPECT_EQ(c->io_tracked_reply_len, 0u);

    size_t output_usage;
    getClientMemoryUsage(c, &output_usage);
    EXPECT_EQ(c->io_tracked_reply_len, tail->last_header->payload_len / sizeof(bulkStrRef) * logical);
    /* The observed tail stays exact until full; the next node is unobserved. */
    count = tail->size / sizeof(bulkStrRef) + 5;
    for (size_t i = 0; i < count; i++) testOnlyAddBulkStrRefToBufferOrList(c, obj);
    tail = (clientReplyBlock *)listNodeValue(listLast(c->reply));
    listNode *pending = c->pending_bulk_node;
    c->io_last_written.buf = tail->buf;
    c->io_last_written.bufpos = 0;
    testOnlyPostWriteToClient(c);
    EXPECT_EQ(listLength(c->reply), 1u);
    EXPECT_EQ(c->pending_bulk_node, pending);
    EXPECT_EQ(c->io_tracked_reply_len, 0u);
    c->io_last_written.bufpos = tail->used;
    testOnlyPostWriteToClient(c);
    EXPECT_EQ(c->io_tracked_reply_len, 0u);
    EXPECT_EQ(c->pending_bulk_header, nullptr);
    EXPECT_EQ(c->pending_bulk_node, nullptr);
    EXPECT_EQ(listLength(c->reply), 0u);
    decrRefCount(obj);
    freeReplyOffloadClient(c);
    server.client_obuf_limits[CLIENT_TYPE_NORMAL] = saved_limits;
    server.debug_client_enforce_reply_list = 0;
}

TEST_F(NetworkingTest, TestPreparedBulkAdmission) {
    client *c = createTestClient();
    c->flag.ever_authenticated = 1;
    clientBufferLimitsConfig saved_limits = server.client_obuf_limits[CLIENT_TYPE_NORMAL];
    memset(&server.client_obuf_limits[CLIENT_TYPE_NORMAL], 0, sizeof(saved_limits));
    int saved_io_threads = server.io_threads_num;
    int saved_copy_threads = server.min_io_threads_copy_avoid;
    server.io_threads_num = 1;
    server.min_io_threads_copy_avoid = 1;
    robj *obj = createObject(OBJ_STRING, makeSStr('x', 128));
    /* A pending reply avoids requiring the event-loop queue in this fixture. */
    testOnlyAddBulkStrRefToBufferOrList(c, obj);
    int exempt = 0;
    writePreparedClient *wpc = prepareClientForBulk(c, &exempt);
    EXPECT_NE(wpc, nullptr);
    EXPECT_EQ(exempt, 1);
    if (wpc) addWritePreparedBulkExempt(wpc, obj);
    EXPECT_EQ(c->last_header->payload_len, 2 * sizeof(bulkStrRef));
    size_t output_usage;
    getClientMemoryUsage(c, &output_usage);
    EXPECT_EQ(c->io_tracked_reply_len, 2 * bulkReplyLogicalLen(128));
    server.commandlog[COMMANDLOG_TYPE_LARGE_REPLY].threshold = 1048576;
    wpc = prepareClientForBulk(c, &exempt);
    EXPECT_NE(wpc, nullptr);
    EXPECT_EQ(exempt, 1);
    unsigned long long logged_bytes = c->net_output_bytes_curr_cmd;
    if (wpc) addWritePreparedBulkExempt(wpc, obj);
    /* An observer during the command must finalize logged bytes too. */
    getClientMemoryUsage(c, &output_usage);
    EXPECT_EQ(c->net_output_bytes_curr_cmd, logged_bytes + bulkReplyLogicalLen(128));
    if (wpc) finishWritePreparedBulk(wpc);
    EXPECT_EQ(c->net_output_bytes_curr_cmd, logged_bytes + bulkReplyLogicalLen(128));
    /* Start a new bulk header and let command completion be its first observer. */
    addReplyNull(c);
    logged_bytes = c->net_output_bytes_curr_cmd;
    if (wpc) addWritePreparedBulkExempt(wpc, obj);
    EXPECT_EQ(c->net_output_bytes_curr_cmd, logged_bytes);
    if (wpc) finishWritePreparedBulk(wpc);
    EXPECT_EQ(c->net_output_bytes_curr_cmd, logged_bytes + bulkReplyLogicalLen(128));
    server.commandlog[COMMANDLOG_TYPE_LARGE_REPLY].threshold = -1;
    server.client_obuf_limits[CLIENT_TYPE_NORMAL].hard_limit_bytes = 1ULL << 30;
    wpc = prepareClientForBulk(c, &exempt);
    EXPECT_NE(wpc, nullptr);
    EXPECT_EQ(exempt, 0);
    if (wpc) addWritePreparedBulk(wpc, obj);
    EXPECT_EQ(c->io_tracked_reply_len, 5 * bulkReplyLogicalLen(128));
    releaseReplyReferences(c);
    decrRefCount(obj);
    freeReplyOffloadClient(c);
    server.client_obuf_limits[CLIENT_TYPE_NORMAL] = saved_limits;
    server.io_threads_num = saved_io_threads;
    server.min_io_threads_copy_avoid = saved_copy_threads;
}

TEST_F(NetworkingTest, TestDemandBulkReplyLenResolvesSlotAtRelease) {
    client *c = createTestClient();
    c->flag.ever_authenticated = 1;
    clientBufferLimitsConfig saved_limits = server.client_obuf_limits[CLIENT_TYPE_NORMAL];
    memset(&server.client_obuf_limits[CLIENT_TYPE_NORMAL], 0, sizeof(saved_limits));
    robj *obj = createObject(OBJ_STRING, makeSStr('x', 128));
    testOnlyAddBulkStrRefToBufferOrList(c, obj);
    payloadHeader *header = c->last_header;
    /* Slot zero is encoded as one, with the accounted marker still clear. */
    header->slot_and_flags = 1;
    releaseReplyReferences(c);
    EXPECT_EQ(header->reply_len, bulkReplyLogicalLen(128));
    EXPECT_EQ(c->io_tracked_reply_len, 0u);
    EXPECT_EQ(c->pending_bulk_header, nullptr);
    decrRefCount(obj);
    freeReplyOffloadClient(c);
    server.client_obuf_limits[CLIENT_TYPE_NORMAL] = saved_limits;
}

TEST_F(NetworkingTest, TestAddBufferToReplyIOV) {
    client *c = createTestClient();
    const char *expected_reply = "$5\r\nhello\r\n";
    ssize_t total_len = (ssize_t)(strlen(expected_reply));
    const int iovmax = 16;
    char crlf[2];
    crlf[0] = '\r';
    crlf[1] = '\n';

    robj *obj = createObject(OBJ_STRING, sdscatfmt(sdsempty(), "hello"));
    testOnlyAddBulkStrRefToBufferOrList(c, obj);

    /* Test 1: 1st writevToclient invocation */
    struct iovec iov_arr[iovmax];
    char prefixes[iovmax / 3 + 1][LONG_STR_SIZE + 3];
    bufWriteMetadata metadata[1];

    replyIOV reply;
    testOnlyInitReplyIOV(c, iovmax, iov_arr, prefixes, crlf, &reply);
    testOnlyAddBufferToReplyIOV(c->flag.buf_encoded, c->buf, c->bufpos, &reply, &metadata[0]);

    ASSERT_EQ(reply.iov_len_total, (ssize_t)total_len);
    ASSERT_EQ(reply.iovcnt, 3);
    const char *ptr = expected_reply;
    for (int i = 0; i < reply.iovcnt; ++i) {
        ASSERT_EQ(memcmp(ptr, reply.iov[i].iov_base, reply.iov[i].iov_len), 0);
        ptr += reply.iov[i].iov_len;
    }

    /* Test 2: Last written buf/pos/data_len after 1st invocation */
    testOnlySaveLastWrittenBuf(c, metadata, 1, reply.iov_len_total, 1); /* only 1 byte has been written */
    ASSERT_EQ(c->io_last_written.buf, c->buf);
    ASSERT_EQ(c->io_last_written.bufpos, 0u); /* incomplete write */
    ASSERT_EQ(c->io_last_written.data_len, 1u);

    /* Test 3: 2nd writevToclient invocation */
    struct iovec iov_arr2[iovmax];
    char prefixes2[iovmax / 3 + 1][LONG_STR_SIZE + 3];
    bufWriteMetadata metadata2[1];

    replyIOV reply2;
    testOnlyInitReplyIOV(c, iovmax, iov_arr2, prefixes2, crlf, &reply2);
    testOnlyAddBufferToReplyIOV(c->flag.buf_encoded, c->buf, c->bufpos, &reply2, &metadata2[0]);
    ASSERT_EQ(reply2.iov_len_total, (ssize_t)(total_len - 1));
    ASSERT_EQ(*(char *)reply2.iov[0].iov_base, '5');

    /* Test 4: Last written buf/pos/data_len after 2nd invocation */
    testOnlySaveLastWrittenBuf(c, metadata2, 1, reply2.iov_len_total, 4); /* 4 more bytes has been written */
    ASSERT_EQ(c->io_last_written.buf, c->buf);
    ASSERT_EQ(c->io_last_written.bufpos, 0u);   /* incomplete write */
    ASSERT_EQ(c->io_last_written.data_len, 5u); /* 1 + 4 */

    /* Test 5: 3rd writevToclient invocation */
    struct iovec iov_arr3[iovmax];
    char prefixes3[iovmax / 3 + 1][LONG_STR_SIZE + 3];
    bufWriteMetadata metadata3[1];

    replyIOV reply3;
    testOnlyInitReplyIOV(c, iovmax, iov_arr3, prefixes3, crlf, &reply3);
    testOnlyAddBufferToReplyIOV(c->flag.buf_encoded, c->buf, c->bufpos, &reply3, &metadata3[0]);
    ASSERT_EQ(reply3.iov_len_total, (ssize_t)(total_len - 5));
    ASSERT_EQ(*(char *)reply3.iov[0].iov_base, 'e');

    /* Test 6: Last written buf/pos/data_len after 3rd invocation */
    testOnlySaveLastWrittenBuf(c, metadata3, 1, reply3.iov_len_total, reply3.iov_len_total); /* everything has been written */
    ASSERT_EQ(c->io_last_written.buf, c->buf);
    ASSERT_EQ(c->io_last_written.bufpos, c->bufpos);
    ASSERT_EQ(c->io_last_written.data_len, (size_t)total_len);

    decrRefCount(obj);

    releaseReplyReferences(c);
    freeReplyOffloadClient(c);
}

/* Helper: allocate a plain reply block with the given used/size and fill its
 * used bytes with `fill`. Caller adds it to a reply list owned by a client
 * created via createTestClient (freed by freeReplyOffloadClient). */
static clientReplyBlock *makePlainReplyBlock(size_t size, size_t used, char fill) {
    clientReplyBlock *blk = (clientReplyBlock *)zmalloc(sizeof(clientReplyBlock) + size);
    blk->size = size;
    blk->used = used;
    blk->flag.buf_encoded = 0;
    blk->last_header = NULL;
    memset(blk->buf, fill, used);
    return blk;
}

/* trimReplyUnusedTailSpace must not realloc the tail when the write bookmark
 * (io_last_written.buf) points at it, since freeing/moving it desyncs the
 * bookmark, and allows it when the bookmark points elsewhere. The cases run in
 * CLIENT_IDLE; any other state refuses, see TestTrimReplyRefusedWhileCompletedIO.
 * See https://github.com/valkey-io/valkey/pull/4060 */
TEST_F(NetworkingTest, TestTrimReplyGuardsIoLastWritten) {
    size_t alloc_size = PROTO_REPLY_CHUNK_BYTES * 2; /* waste > size/4, used small */

    /* --- Case 1: bookmark mid-block on the tail (replies appended after the write), CLIENT_IDLE -> refuse --- */
    {
        client *c = createTestClient();
        clientReplyBlock *blk = makePlainReplyBlock(alloc_size, 32, 'X');
        listAddNodeTail(c->reply, blk);
        c->reply_bytes = alloc_size;
        c->io_last_written.buf = blk->buf; /* bookmark on the tail */
        c->io_last_written.bufpos = 16;
        c->io_last_written.data_len = 16;
        c->io_write_state = CLIENT_IDLE;

        testOnlyTrimReplyUnusedTailSpace(c);

        clientReplyBlock *after = (clientReplyBlock *)listNodeValue(listLast(c->reply));
        ASSERT_EQ(after->size, alloc_size);            /* not reallocated */
        ASSERT_EQ(c->io_last_written.buf, after->buf); /* bookmark still valid */
        freeReplyOffloadClient(c);
    }

    /* --- Case 2: tail IS the bookmarked block, CLIENT_IDLE -> still refuse ---
     * A partial main-thread write leaves the bookmark live (bufpos = 0 sentinel)
     * while the state is IDLE; the pointer guard must still protect the block. */
    {
        client *c = createTestClient();
        clientReplyBlock *blk = makePlainReplyBlock(alloc_size, 32, 'X');
        listAddNodeTail(c->reply, blk);
        c->reply_bytes = alloc_size;
        c->io_last_written.buf = blk->buf; /* bookmark on the tail */
        c->io_last_written.bufpos = 0;     /* partial-write sentinel */
        c->io_last_written.data_len = 16;
        c->io_write_state = CLIENT_IDLE;

        testOnlyTrimReplyUnusedTailSpace(c);

        clientReplyBlock *after = (clientReplyBlock *)listNodeValue(listLast(c->reply));
        ASSERT_EQ(after->size, alloc_size); /* not reallocated */
        freeReplyOffloadClient(c);
    }

    /* --- Case 3: bookmark points at a DIFFERENT block, CLIENT_IDLE -> proceed --- */
    {
        client *c = createTestClient();
        clientReplyBlock *head = makePlainReplyBlock(64, 20, 'H'); /* bookmarked */
        clientReplyBlock *tail = makePlainReplyBlock(alloc_size, 32, 'T');
        listAddNodeTail(c->reply, head);
        listAddNodeTail(c->reply, tail);
        c->reply_bytes = head->size + tail->size;
        c->io_last_written.buf = head->buf; /* bookmark on the head, not the tail */
        c->io_last_written.bufpos = head->used;
        c->io_last_written.data_len = head->used;
        c->io_write_state = CLIENT_IDLE;

        testOnlyTrimReplyUnusedTailSpace(c);

        clientReplyBlock *after = (clientReplyBlock *)listNodeValue(listLast(c->reply));
        ASSERT_LT(after->size, alloc_size); /* tail was trimmed */
        ASSERT_EQ(after->used, 32u);
        for (size_t i = 0; i < 32; i++) ASSERT_EQ(after->buf[i], 'T'); /* content preserved */
        freeReplyOffloadClient(c);
    }

    /* --- Case 4: no bookmark, CLIENT_IDLE -> proceed --- */
    {
        client *c = createTestClient();
        clientReplyBlock *blk = makePlainReplyBlock(alloc_size, 32, 'X');
        listAddNodeTail(c->reply, blk);
        c->reply_bytes = alloc_size;
        c->io_write_state = CLIENT_IDLE;
        resetLastWrittenBuf(c);

        testOnlyTrimReplyUnusedTailSpace(c);

        clientReplyBlock *after = (clientReplyBlock *)listNodeValue(listLast(c->reply));
        ASSERT_LT(after->size, alloc_size); /* trimmed */
        ASSERT_EQ(after->used, 32u);
        freeReplyOffloadClient(c);
    }
}

/* Even when the tail is not the bookmarked block, the trim must be refused while
 * CLIENT_PENDING_IO, because an IO thread is concurrently walking the reply list
 * and reallocating any block would race with it. */
TEST_F(NetworkingTest, TestTrimReplyRefusedWhilePendingIO) {
    client *c = createTestClient();
    size_t alloc_size = PROTO_REPLY_CHUNK_BYTES * 2;
    clientReplyBlock *blk = makePlainReplyBlock(alloc_size, 32, 'X');
    listAddNodeTail(c->reply, blk);
    c->reply_bytes = alloc_size;

    resetLastWrittenBuf(c);                /* no bookmark on the tail */
    c->io_write_state = CLIENT_PENDING_IO; /* IO thread actively writing */

    testOnlyTrimReplyUnusedTailSpace(c);

    clientReplyBlock *after = (clientReplyBlock *)listNodeValue(listLast(c->reply));
    ASSERT_EQ(after->size, alloc_size); /* not reallocated */
    freeReplyOffloadClient(c);
}

/* setDeferredReply's prev-merge (appending the length header into the node
 * *before* the placeholder) must be skipped when io_last_written points at that
 * prev node, and proceed when it points elsewhere. The cases run in CLIENT_IDLE;
 * any other state refuses, see TestSetDeferredReplyPrevMergeRefusedUnlessIdle. */
TEST_F(NetworkingTest, TestSetDeferredReplyPrevMergeGuardsIoLastWritten) {
    const char *hdr = "*2\r\n";
    const size_t hdr_len = 4;

    /* --- Case 1: prev IS the bookmarked block -> merge must be skipped --- */
    {
        client *c = createTestClient();
        /* prev block is bookmarked and has room to append the header. */
        clientReplyBlock *prev = makePlainReplyBlock(64, 10, 'P');
        listAddNodeTail(c->reply, prev);
        listAddNodeTail(c->reply, NULL); /* placeholder is the tail (no next) */
        c->reply_bytes = prev->size;
        listNode *placeholder = listLast(c->reply);

        c->io_last_written.buf = prev->buf; /* bookmark on prev */
        c->io_last_written.bufpos = prev->used;
        c->io_last_written.data_len = prev->used;
        c->io_write_state = CLIENT_IDLE;

        setDeferredReply(c, placeholder, hdr, hdr_len);

        /* prev must be untouched: merge was refused, header went to a new node
         * filling the placeholder instead. */
        clientReplyBlock *prev_after = (clientReplyBlock *)listNodeValue(listFirst(c->reply));
        ASSERT_EQ(prev_after, prev);
        ASSERT_EQ(prev_after->used, 10u);
        ASSERT_EQ(listLength(c->reply), 2u); /* placeholder filled, not deleted */
        clientReplyBlock *filled = (clientReplyBlock *)listNodeValue(listLast(c->reply));
        ASSERT_EQ(filled->used, hdr_len);
        ASSERT_EQ(memcmp(filled->buf, hdr, hdr_len), 0);

        freeReplyOffloadClient(c);
    }

    /* --- Case 2: bookmark points elsewhere (none) -> prev-merge proceeds --- */
    {
        client *c = createTestClient();
        clientReplyBlock *prev = makePlainReplyBlock(64, 10, 'P');
        listAddNodeTail(c->reply, prev);
        listAddNodeTail(c->reply, NULL);
        c->reply_bytes = prev->size;
        listNode *placeholder = listLast(c->reply);

        c->io_write_state = CLIENT_IDLE; /* bookmark not on prev */
        resetLastWrittenBuf(c);

        setDeferredReply(c, placeholder, hdr, hdr_len);

        /* Header appended into prev; placeholder removed. */
        clientReplyBlock *prev_after = (clientReplyBlock *)listNodeValue(listFirst(c->reply));
        ASSERT_EQ(prev_after, prev);
        ASSERT_EQ(prev_after->used, 10u + hdr_len);
        ASSERT_EQ(memcmp(prev_after->buf + 10, hdr, hdr_len), 0);
        ASSERT_EQ(listLength(c->reply), 1u);

        freeReplyOffloadClient(c);
    }
}

/* setDeferredReply's next-merge (memmove-ing the node *after* the placeholder to
 * prepend the length header) must be skipped when io_last_written points at that
 * next node, and proceed when it points elsewhere. The cases run in CLIENT_IDLE;
 * any other state refuses, see TestSetDeferredReplyNextMergeRefusedUnlessIdle. */
TEST_F(NetworkingTest, TestSetDeferredReplyNextMergeGuardsIoLastWritten) {
    const char *hdr = "*2\r\n";
    const size_t hdr_len = 4;

    /* --- Case 1: next IS the bookmarked block -> next-merge must be skipped --- */
    {
        client *c = createTestClient();
        listAddNodeTail(c->reply, NULL); /* placeholder is the head (no prev) */
        listNode *placeholder = listFirst(c->reply);
        clientReplyBlock *next = makePlainReplyBlock(64, 10, 'Y');
        listAddNodeTail(c->reply, next);
        c->reply_bytes = next->size;

        c->io_last_written.buf = next->buf; /* bookmark on next */
        c->io_last_written.bufpos = next->used;
        c->io_last_written.data_len = next->used;
        c->io_write_state = CLIENT_IDLE;

        setDeferredReply(c, placeholder, hdr, hdr_len);

        /* next must be untouched (no memmove): header went to a new node filling
         * the placeholder. */
        clientReplyBlock *next_after = (clientReplyBlock *)listNodeValue(listLast(c->reply));
        ASSERT_EQ(next_after, next);
        ASSERT_EQ(next_after->used, 10u);
        for (size_t i = 0; i < 10; i++) ASSERT_EQ(next_after->buf[i], 'Y');
        ASSERT_EQ(listLength(c->reply), 2u); /* placeholder filled, not deleted */
        clientReplyBlock *filled = (clientReplyBlock *)listNodeValue(listFirst(c->reply));
        ASSERT_EQ(filled->used, hdr_len);
        ASSERT_EQ(memcmp(filled->buf, hdr, hdr_len), 0);

        freeReplyOffloadClient(c);
    }

    /* --- Case 2: bookmark points elsewhere (none) -> next-merge proceeds --- */
    {
        client *c = createTestClient();
        listAddNodeTail(c->reply, NULL);
        listNode *placeholder = listFirst(c->reply);
        clientReplyBlock *next = makePlainReplyBlock(64, 10, 'Y');
        listAddNodeTail(c->reply, next);
        c->reply_bytes = next->size;

        c->io_write_state = CLIENT_IDLE; /* bookmark not on next */
        resetLastWrittenBuf(c);

        setDeferredReply(c, placeholder, hdr, hdr_len);

        /* Header prepended into next (existing content shifted right); placeholder
         * removed. */
        clientReplyBlock *next_after = (clientReplyBlock *)listNodeValue(listFirst(c->reply));
        ASSERT_EQ(next_after, next);
        ASSERT_EQ(next_after->used, 10u + hdr_len);
        ASSERT_EQ(memcmp(next_after->buf, hdr, hdr_len), 0);
        for (size_t i = 0; i < 10; i++) ASSERT_EQ(next_after->buf[hdr_len + i], 'Y');
        ASSERT_EQ(listLength(c->reply), 1u);

        freeReplyOffloadClient(c);
    }
}

/* CLIENT_COMPLETED_IO with the bookmark not yet visible (NULL, or still on the previous block). */
TEST_F(NetworkingTest, TestTrimReplyRefusedWhileCompletedIO) {
    size_t alloc_size = PROTO_REPLY_CHUNK_BYTES * 2;

    {
        client *c = createTestClient();
        clientReplyBlock *blk = makePlainReplyBlock(alloc_size, 32, 'X');
        listAddNodeTail(c->reply, blk);
        c->reply_bytes = alloc_size;
        resetLastWrittenBuf(c);
        c->io_write_state = CLIENT_COMPLETED_IO;

        testOnlyTrimReplyUnusedTailSpace(c);

        clientReplyBlock *after = (clientReplyBlock *)listNodeValue(listLast(c->reply));
        ASSERT_EQ(after, blk);
        ASSERT_EQ(after->size, alloc_size);
        freeReplyOffloadClient(c);
    }

    {
        client *c = createTestClient();
        clientReplyBlock *head = makePlainReplyBlock(64, 20, 'H');
        clientReplyBlock *tail = makePlainReplyBlock(alloc_size, 32, 'T');
        listAddNodeTail(c->reply, head);
        listAddNodeTail(c->reply, tail);
        c->reply_bytes = head->size + tail->size;
        c->io_last_written.buf = head->buf;
        c->io_last_written.bufpos = head->used;
        c->io_last_written.data_len = head->used;
        c->io_write_state = CLIENT_COMPLETED_IO;

        testOnlyTrimReplyUnusedTailSpace(c);

        clientReplyBlock *after = (clientReplyBlock *)listNodeValue(listLast(c->reply));
        ASSERT_EQ(after, tail);
        ASSERT_EQ(after->size, alloc_size);
        freeReplyOffloadClient(c);
    }
}

/* PENDING_IO or COMPLETED_IO, prev has room, no bookmark visible. */
TEST_F(NetworkingTest, TestSetDeferredReplyPrevMergeRefusedUnlessIdle) {
    const char *hdr = "*2\r\n";
    const size_t hdr_len = 4;
    const int states[2] = {CLIENT_PENDING_IO, CLIENT_COMPLETED_IO};
    for (int s = 0; s < 2; s++) {
        client *c = createTestClient();
        clientReplyBlock *prev = makePlainReplyBlock(64, 10, 'P');
        listAddNodeTail(c->reply, prev);
        listAddNodeTail(c->reply, NULL);
        c->reply_bytes = prev->size;
        listNode *placeholder = listLast(c->reply);
        resetLastWrittenBuf(c);
        c->io_write_state = states[s];

        setDeferredReply(c, placeholder, hdr, hdr_len);

        clientReplyBlock *prev_after = (clientReplyBlock *)listNodeValue(listFirst(c->reply));
        ASSERT_EQ(prev_after, prev) << "state " << states[s];
        ASSERT_EQ(prev_after->used, 10u) << "state " << states[s];
        ASSERT_EQ(listLength(c->reply), 2u) << "state " << states[s];
        clientReplyBlock *filled = (clientReplyBlock *)listNodeValue(listLast(c->reply));
        ASSERT_EQ(filled->used, hdr_len) << "state " << states[s];
        ASSERT_EQ(memcmp(filled->buf, hdr, hdr_len), 0) << "state " << states[s];
        ASSERT_EQ(c->reply_bytes, prev->size + filled->size) << "state " << states[s];
        freeReplyOffloadClient(c);
    }
}

/* PENDING_IO or COMPLETED_IO, next has room, no bookmark visible. */
TEST_F(NetworkingTest, TestSetDeferredReplyNextMergeRefusedUnlessIdle) {
    const char *hdr = "*2\r\n";
    const size_t hdr_len = 4;
    const int states[2] = {CLIENT_PENDING_IO, CLIENT_COMPLETED_IO};
    for (int s = 0; s < 2; s++) {
        client *c = createTestClient();
        listAddNodeTail(c->reply, NULL);
        listNode *placeholder = listFirst(c->reply);
        clientReplyBlock *next = makePlainReplyBlock(64, 10, 'Y');
        listAddNodeTail(c->reply, next);
        c->reply_bytes = next->size;
        resetLastWrittenBuf(c);
        c->io_write_state = states[s];

        setDeferredReply(c, placeholder, hdr, hdr_len);

        clientReplyBlock *next_after = (clientReplyBlock *)listNodeValue(listLast(c->reply));
        ASSERT_EQ(next_after, next) << "state " << states[s];
        ASSERT_EQ(next_after->used, 10u) << "state " << states[s];
        for (size_t i = 0; i < 10; i++) ASSERT_EQ(next_after->buf[i], 'Y') << "state " << states[s];
        ASSERT_EQ(listLength(c->reply), 2u) << "state " << states[s];
        clientReplyBlock *filled = (clientReplyBlock *)listNodeValue(listFirst(c->reply));
        ASSERT_EQ(filled->used, hdr_len) << "state " << states[s];
        ASSERT_EQ(memcmp(filled->buf, hdr, hdr_len), 0) << "state " << states[s];
        ASSERT_EQ(c->reply_bytes, next->size + filled->size) << "state " << states[s];
        freeReplyOffloadClient(c);
    }
}

/* A reordered completion must not let the main thread mutate the block the IO
 * thread has just written.
 *
 * ioThreadWriteToClient() stores io_last_written and then publishes
 * CLIENT_COMPLETED_IO behind a release fence. The main thread reads
 * io_write_state with a plain load and takes an acquire only when it dequeues
 * the completion, so before that dequeue a weakly ordered CPU can still show it
 * CLIENT_COMPLETED_IO together with the *previous* io_last_written. If
 * reply-block mutation is permitted in that window it passes the stale pointer
 * check and frees or moves the block that is about to become the resume point.
 * _postWriteToClient() then matches no block, releases the whole reply list as
 * if fully written, and leaves data_len set, so the next write skips into an
 * unrelated buffer -- whole replies are dropped while the stream stays valid
 * RESP.
 *
 * This drives that exact interleaving deterministically: no threads, no timing,
 * no weakly ordered CPU required. It passes only while reply-block mutation is
 * restricted to CLIENT_IDLE. Relax canMutateReplyBlocks() back to
 * io_write_state != CLIENT_PENDING_IO and it fails. */
TEST_F(NetworkingTest, TestStaleBookmarkSurvivesReorderedCompletion) {
    client *c = createTestClient();

    /* [a, b]: a was fully written by an earlier write; b is the block the IO
     * thread has just partially written. b keeps enough slack that
     * trimReplyUnusedTailSpace() would want to realloc it, so the refusal below
     * is the only thing stopping it. */
    clientReplyBlock *a = makePlainReplyBlock(64, 20, 'A');
    clientReplyBlock *b = makePlainReplyBlock(PROTO_REPLY_CHUNK_BYTES * 2, 32, 'B');
    listAddNodeTail(c->reply, a);
    listAddNodeTail(c->reply, b);
    c->reply_bytes = a->size + b->size;

    char *b_buf = b->buf;
    size_t b_used = b->used;
    size_t b_size = b->size; /* an in-place shrink keeps buf; only size moves */

    /* The bookmark still visible to the main thread: the earlier partial write
     * of a. */
    c->io_last_written.buf = a->buf;
    c->io_last_written.bufpos = 0;
    c->io_last_written.data_len = 8;

    /* The IO thread has published its state, but its bookmark stores for b are
     * not visible here yet. */
    c->io_write_state = CLIENT_COMPLETED_IO;

    /* The main thread runs a deferred-length command for this client from a read
     * it has dequeued, while the write completion is not dequeued yet. It must
     * refuse to touch b. */
    testOnlyTrimReplyUnusedTailSpace(c);

    /* Re-read through the list: a realloc replaces the node value, so the saved
     * pointer would be dangling. */
    clientReplyBlock *tail = (clientReplyBlock *)listNodeValue(listLast(c->reply));
    ASSERT_EQ(tail->buf, b_buf) << "tail was reallocated while CLIENT_COMPLETED_IO";
    ASSERT_EQ(tail->size, b_size) << "tail was trimmed while CLIENT_COMPLETED_IO";
    ASSERT_EQ(tail->used, b_used);

    /* The IO thread's bookmark becomes visible and the completion is processed. */
    c->io_last_written.buf = b_buf;
    c->io_last_written.bufpos = 0; /* partial write */
    c->io_last_written.data_len = 16;
    c->io_write_state = CLIENT_IDLE;
    /* Only needs to be > 0 to pass the nwritten <= 0 early return in _postWriteToClient(). */
    c->nwritten = a->used - 8 + 16;

    testOnlyPostWriteToClient(c);

    /* a is released; b survives as the resume point with its bookmark intact. */
    ASSERT_EQ(listLength(c->reply), 1u) << "stale bookmark released the whole reply list";
    clientReplyBlock *head = (clientReplyBlock *)listNodeValue(listFirst(c->reply));
    ASSERT_EQ(head->buf, b_buf);
    ASSERT_EQ(head->size, b_size);
    ASSERT_EQ(head->used, b_used);
    ASSERT_EQ(c->io_last_written.buf, b_buf) << "resume point lost";
    ASSERT_EQ(c->io_last_written.data_len, 16u) << "resume offset lost";

    freeReplyOffloadClient(c);
}

/* An IO thread can still be writing to a client whose read has completed but
 * not yet been processed. Finishing the read must keep the connection's update
 * state postponed for the write, otherwise TLS lets the IO thread's SSL_write
 * path modify the main thread's event loop. */
TEST_F(NetworkingTest, TestReadDoneKeepsPostponeWhileWritePending) {
    fakeConnection *fc = connCreateFake();
    fc->conn.state = CONN_STATE_CONNECTED;
    client *c = (client *)zcalloc(sizeof(client));
    c->conn = &fc->conn;
    c->io_read_state = CLIENT_COMPLETED_IO;
    c->io_write_state = CLIENT_PENDING_IO;
    c->nread = -1; /* EAGAIN on a connected socket: stop after handleReadResult */
    connSetPostponeUpdateState(c->conn, CONN_POSTPONE_READ | CONN_POSTPONE_WRITE);

    processClientIOReadsDone(c);

    ASSERT_EQ(c->io_read_state, CLIENT_IDLE);
    ASSERT_EQ(fc->postpone_state, CONN_POSTPONE_WRITE);
    ASSERT_TRUE(c->conn->flags & CONN_FLAG_POSTPONE_UPDATE_STATE);

    zfree(c);
    connFreeFake(fc);
}

/* A close_asap client must lose its write handler and its write postpone after an IO write; fails if the check moves above connSetPostponeUpdateState(). */
TEST_F(NetworkingTest, TestWriteDoneStopsWritesToCloseAsapClient) {
    fakeConnection *fc = connCreateFake();
    fc->conn.state = CONN_STATE_CONNECTED;
    client *c = (client *)zcalloc(sizeof(client));
    c->conn = &fc->conn;
    c->flag.close_asap = 1;
    c->io_write_state = CLIENT_COMPLETED_IO;
    connSetWriteHandler(c->conn, sendReplyToClient);
    connSetPostponeUpdateState(c->conn, CONN_POSTPONE_WRITE);

    processClientIOWriteDone(c);

    EXPECT_EQ(c->io_write_state, CLIENT_IDLE);
    EXPECT_EQ(c->conn->write_handler, nullptr);
    EXPECT_EQ(fc->postpone_state, 0);
    EXPECT_FALSE(c->conn->flags & CONN_FLAG_POSTPONE_UPDATE_STATE);

    zfree(c);
    connFreeFake(fc);
}
