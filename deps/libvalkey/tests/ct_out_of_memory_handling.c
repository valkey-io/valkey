/* Testcases that simulates allocation failures during libvalkeycluster API calls
 * which verifies the handling of out of memory scenarios (OOM).
 *
 * These testcases overrides the default allocators by injecting own functions
 * which can be configured to fail after a given number of successful allocations.
 * A testcase can use a prepare function like `prepare_allocation_test()` to
 * set the number of successful allocations that follows. The allocator will then
 * count the number of calls before it start to return OOM failures, like
 * malloc() returning NULL.
 *
 * Tests will call a libvalkeycluster API-function while iterating on a number,
 * the number of successful allocations during the call before it hits an OOM.
 * The result and the error code is then checked to show "Out of memory".
 * The required number of allocations for a successful call is discovered at
 * runtime rather than hardcoded, making the tests resilient to changes in
 * internal allocation patterns.
 */
#define _XOPEN_SOURCE 600 /* For strdup() */
#include "adapters/libevent.h"
#include "cluster.h"
#include "test_utils.h"

#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CLUSTER_NODE "127.0.0.1:7000"

int successfulAllocations = 0;
bool assertWhenAllocFail = false; // Enable for troubleshooting

// A configurable OOM failing malloc()
static void *vk_malloc_fail(size_t size) {
    if (successfulAllocations > 0) {
        --successfulAllocations;
        return malloc(size);
    }
    assert(assertWhenAllocFail == false);
    return NULL;
}

// A  configurable OOM failing calloc()
static void *vk_calloc_fail(size_t nmemb, size_t size) {
    if (successfulAllocations > 0) {
        --successfulAllocations;
        return calloc(nmemb, size);
    }
    assert(assertWhenAllocFail == false);
    return NULL;
}

// A  configurable OOM failing realloc()
static void *vk_realloc_fail(void *ptr, size_t size) {
    if (successfulAllocations > 0) {
        --successfulAllocations;
        return realloc(ptr, size);
    }
    assert(assertWhenAllocFail == false);
    return NULL;
}

/* Prepare the test fixture.
 * Configures the allocator functions with the number of allocations
 * that will succeed before simulating an out of memory scenario.
 * Additionally it resets errors in the cluster context. */
void prepare_allocation_test(valkeyClusterContext *cc,
                             int _successfulAllocations) {
    successfulAllocations = _successfulAllocations;
    cc->err = 0;
    memset(cc->errstr, '\0', strlen(cc->errstr));
}

void prepare_allocation_test_async(valkeyClusterAsyncContext *acc,
                                   int _successfulAllocations) {
    successfulAllocations = _successfulAllocations;
    acc->err = 0;
    memset(acc->errstr, '\0', strlen(acc->errstr));
}

/* Helper */
valkeyClusterNode *getNodeByPort(valkeyClusterContext *cc, int port) {
    valkeyClusterNodeIterator ni;
    valkeyClusterInitNodeIterator(&ni, cc);
    valkeyClusterNode *node;
    while ((node = valkeyClusterNodeNext(&ni)) != NULL) {
        if (node->port == port)
            return node;
    }
    assert(0);
    return NULL;
}

/* Test of allocation handling in the blocking API */
void test_alloc_failure_handling(void) {
    int result;
    valkeyAllocFuncs ha = {
        .mallocFn = vk_malloc_fail,
        .callocFn = vk_calloc_fail,
        .reallocFn = vk_realloc_fail,
        .strdupFn = strdup,
        .freeFn = free,
    };
    // Override allocators
    valkeySetAllocators(&ha);

    struct timeval timeout = {0, 500000};

    valkeyClusterOptions options = {0};
    options.initial_nodes = CLUSTER_NODE;
    options.options = VALKEY_OPT_USE_REPLICAS;
    options.connect_timeout = &timeout;
    options.command_timeout = &timeout;

    // Connect
    valkeyClusterContext *cc;
    {
        successfulAllocations = 0;
        cc = valkeyClusterConnectWithOptions(&options);
        assert(cc == NULL);

        for (int i = 1; i < 100; ++i) {
            successfulAllocations = i;
            cc = valkeyClusterConnectWithOptions(&options);
            assert(cc);
            ASSERT_STR_EQ(cc->errstr, "Out of memory");
            valkeyClusterFree(cc);
        }
        // Skip iteration 100 to 159 since sdscatfmt give leak warnings during OOM.

        /* Discover the number of allocations required for a successful connect.
         * Without c-ares this is 160, with c-ares it's ~205. */
        for (int i = 200; i < 1000; ++i) {
            successfulAllocations = i;
            cc = valkeyClusterConnectWithOptions(&options);
            assert(cc);
            if (cc->err == 0)
                break;
            ASSERT_STR_EQ(cc->errstr, "Out of memory");
            valkeyClusterFree(cc);
        }
        assert(cc && cc->err == 0);
    }

    // Command
    {
        valkeyReply *reply;
        const char *cmd = "SET key value";

        /* Discover the number of allocations required for a successful call. */
        int n;
        for (n = 0; n < 1000; n++) {
            prepare_allocation_test(cc, n);
            reply = (valkeyReply *)valkeyClusterCommand(cc, cmd);
            if (reply != NULL)
                break;
            ASSERT_STR_EQ(cc->errstr, "Out of memory");
        }
        assert(n < 1000);
        CHECK_REPLY_OK(cc, reply);
        valkeyFreeReplyObject(reply);
    }

    // Command to node
    {
        valkeyReply *reply;
        const char *cmd = "SET key value";

        valkeyClusterNode *node = valkeyClusterGetNodeByKey(cc, (char *)"key", 3);
        assert(node);

        int n;
        for (n = 0; n < 1000; n++) {
            prepare_allocation_test(cc, n);
            reply = valkeyClusterCommandToNode(cc, node, cmd);
            if (reply != NULL)
                break;
            ASSERT_STR_EQ(cc->errstr, "Out of memory");
        }
        assert(n < 1000);
        CHECK_REPLY_OK(cc, reply);
        valkeyFreeReplyObject(reply);
    }

    // Append command
    {
        valkeyReply *reply;
        const char *cmd = "SET foo one";

        /* Discover allocations needed for a successful append. */
        int na;
        for (na = 0; na < 1000; na++) {
            prepare_allocation_test(cc, na);
            result = valkeyClusterAppendCommand(cc, cmd);
            if (result == VALKEY_OK)
                break;
            ASSERT_STR_EQ(cc->errstr, "Out of memory");
            valkeyClusterReset(cc);
        }
        assert(na < 1000);

        /* Discover allocations needed for a successful GetReply. */
        int ng;
        for (ng = 0; ng < 1000; ng++) {
            /* Appended command lost when receiving error during a GetReply,
             * needs a new append for each test loop. */
            prepare_allocation_test(cc, na);
            result = valkeyClusterAppendCommand(cc, cmd);
            assert(result == VALKEY_OK);

            prepare_allocation_test(cc, ng);
            result = valkeyClusterGetReply(cc, (void *)&reply);
            if (result == VALKEY_OK)
                break;
            ASSERT_STR_EQ(cc->errstr, "Out of memory");
            valkeyClusterReset(cc);
        }
        assert(ng < 1000);
        CHECK_REPLY_OK(cc, reply);
        valkeyFreeReplyObject(reply);
    }

    // Append command to node
    {
        valkeyReply *reply;
        const char *cmd = "SET foo one";

        valkeyClusterNode *node = valkeyClusterGetNodeByKey(cc, (char *)"foo", 3);
        assert(node);

        /* Discover allocations needed for a successful append to node. */
        int na;
        for (na = 0; na < 1000; na++) {
            prepare_allocation_test(cc, na);
            result = valkeyClusterAppendCommandToNode(cc, node, cmd);
            if (result == VALKEY_OK)
                break;
            ASSERT_STR_EQ(cc->errstr, "Out of memory");
            valkeyClusterReset(cc);
        }
        assert(na < 1000);

        /* Discover allocations needed for a successful GetReply. */
        int ng;
        for (ng = 0; ng < 1000; ng++) {
            prepare_allocation_test(cc, na);
            result = valkeyClusterAppendCommandToNode(cc, node, cmd);
            assert(result == VALKEY_OK);

            prepare_allocation_test(cc, ng);
            result = valkeyClusterGetReply(cc, (void *)&reply);
            if (result == VALKEY_OK)
                break;
            ASSERT_STR_EQ(cc->errstr, "Out of memory");
            valkeyClusterReset(cc);
        }
        assert(ng < 1000);
        CHECK_REPLY_OK(cc, reply);
        valkeyFreeReplyObject(reply);
    }

    // Redirects
    {
        /* Skip OOM testing during the prepare steps by allowing a high number of
         * allocations. A specific number of allowed allocations will be used later
         * in the testcase when we run commands that results in redirects. */
        prepare_allocation_test(cc, 1000);

        /* Keep the original slotmap in a second client for the return migration. */
        valkeyClusterContext *stale = valkeyClusterConnectWithOptions(&options);
        assert(stale && !stale->err);

        /* Get the source information for the migration. */
        unsigned int slot = valkeyClusterGetSlotByKey((char *)"foo", 3);
        valkeyClusterNode *srcNode = valkeyClusterGetNodeByKey(cc, (char *)"foo", 3);
        int srcPort = srcNode->port;

        /* Get a destination node to migrate the slot to. */
        valkeyClusterNode *dstNode;
        valkeyClusterNodeIterator ni;
        valkeyClusterInitNodeIterator(&ni, cc);
        while ((dstNode = valkeyClusterNodeNext(&ni)) != NULL) {
            if (dstNode != srcNode)
                break;
        }
        assert(dstNode && dstNode != srcNode);
        int dstPort = dstNode->port;

        valkeyReply *reply, *replySrcId, *replyDstId;

        /* Get node id's */
        replySrcId = valkeyClusterCommandToNode(cc, srcNode, "CLUSTER MYID");
        CHECK_REPLY_TYPE(replySrcId, VALKEY_REPLY_STRING);

        replyDstId = valkeyClusterCommandToNode(cc, dstNode, "CLUSTER MYID");
        CHECK_REPLY_TYPE(replyDstId, VALKEY_REPLY_STRING);

        /* Migrate slot */
        reply = valkeyClusterCommandToNode(cc, srcNode,
                                           "CLUSTER SETSLOT %d MIGRATING %s",
                                           slot, replyDstId->str);
        CHECK_REPLY_OK(cc, reply);
        valkeyFreeReplyObject(reply);
        reply = valkeyClusterCommandToNode(cc, dstNode,
                                           "CLUSTER SETSLOT %d IMPORTING %s",
                                           slot, replySrcId->str);
        CHECK_REPLY_OK(cc, reply);
        valkeyFreeReplyObject(reply);
        reply = valkeyClusterCommandToNode(
            cc, srcNode, "MIGRATE 127.0.0.1 %d foo 0 5000", dstPort);
        CHECK_REPLY_OK(cc, reply);
        valkeyFreeReplyObject(reply);

        /* Test ASK reply handling with OOM */
        {
            int n;
            for (n = 0; n < 1000; n++) {
                prepare_allocation_test(cc, n);
                reply = valkeyClusterCommand(cc, "GET foo");
                if (reply != NULL)
                    break;
                ASSERT_STR_EQ(cc->errstr, "Out of memory");
            }
            assert(n < 1000);
            CHECK_REPLY_STR(cc, reply, "one");
            valkeyFreeReplyObject(reply);
        }

        /* Finalize the migration. Skip OOM testing during these steps by
         * allowing a high number of allocations. */
        prepare_allocation_test(cc, 1000);
        /* Fetch the nodes again, in case the slotmap has been reloaded. */
        srcNode = valkeyClusterGetNodeByKey(cc, (char *)"foo", 3);
        dstNode = getNodeByPort(cc, dstPort);
        reply = valkeyClusterCommandToNode(
            cc, srcNode, "CLUSTER SETSLOT %d NODE %s", slot, replyDstId->str);
        CHECK_REPLY_OK(cc, reply);
        valkeyFreeReplyObject(reply);
        reply = valkeyClusterCommandToNode(
            cc, dstNode, "CLUSTER SETSLOT %d NODE %s", slot, replyDstId->str);
        CHECK_REPLY_OK(cc, reply);
        valkeyFreeReplyObject(reply);

        /* Test MOVED reply handling with OOM */
        {
            int n;
            for (n = 0; n < 1000; n++) {
                prepare_allocation_test(cc, n);
                reply = valkeyClusterCommand(cc, "GET foo");
                if (reply != NULL)
                    break;
                ASSERT_STR_EQ(cc->errstr, "Out of memory");
            }
            assert(n < 1000);
            CHECK_REPLY_STR(cc, reply, "one");
            valkeyFreeReplyObject(reply);
        }

        /* MOVED triggers a slotmap update which currently replaces all cluster_node
         * objects. We can get the new objects by searching for its server ports.
         * This enables us to migrate the slot back to the original node. */
        srcNode = getNodeByPort(cc, srcPort);
        dstNode = getNodeByPort(cc, dstPort);

        /* Migrate back slot, required by the next testcase. Skip OOM testing
         * during these final steps by allowing a high number of allocations. */
        prepare_allocation_test(cc, 1000);
        reply = valkeyClusterCommandToNode(cc, dstNode,
                                           "CLUSTER SETSLOT %d MIGRATING %s",
                                           slot, replySrcId->str);
        CHECK_REPLY_OK(cc, reply);
        valkeyFreeReplyObject(reply);
        reply = valkeyClusterCommandToNode(cc, srcNode,
                                           "CLUSTER SETSLOT %d IMPORTING %s",
                                           slot, replyDstId->str);
        CHECK_REPLY_OK(cc, reply);
        valkeyFreeReplyObject(reply);
        reply = valkeyClusterCommandToNode(
            cc, dstNode, "MIGRATE 127.0.0.1 %d foo 0 5000", srcPort);
        CHECK_REPLY_OK(cc, reply);
        valkeyFreeReplyObject(reply);

        /* MOVED to dstNode, then ASK back to srcNode. Only ASKING returns
         * OK here, since foo already exists. */
        reply = valkeyClusterCommand(stale, "SET foo two NX");
        CHECK_REPLY_NIL(stale, reply);
        valkeyFreeReplyObject(reply);
        valkeyClusterFree(stale);

        reply = valkeyClusterCommandToNode(
            cc, dstNode, "CLUSTER SETSLOT %d NODE %s", slot, replySrcId->str);
        CHECK_REPLY_OK(cc, reply);
        valkeyFreeReplyObject(reply);
        reply = valkeyClusterCommandToNode(
            cc, srcNode, "CLUSTER SETSLOT %d NODE %s", slot, replySrcId->str);
        CHECK_REPLY_OK(cc, reply);
        valkeyFreeReplyObject(reply);

        valkeyFreeReplyObject(replySrcId);
        valkeyFreeReplyObject(replyDstId);
    }

    valkeyClusterFree(cc);
    valkeyResetAllocators();
}

//------------------------------------------------------------------------------
// Async API
//------------------------------------------------------------------------------

typedef struct ExpectedResult {
    int type;
    const char *str;
    bool disconnect;
} ExpectedResult;

// Callback for Valkey connects and disconnects
void connectCallback(valkeyAsyncContext *ac, int status) {
    UNUSED(ac);
    assert(status == VALKEY_OK);
}
void disconnectCallback(const valkeyAsyncContext *ac, int status) {
    UNUSED(ac);
    assert(status == VALKEY_OK);
}

// Callback for async commands, verifies the valkeyReply
void commandCallback(valkeyClusterAsyncContext *cc, void *r, void *privdata) {
    valkeyReply *reply = (valkeyReply *)r;
    ExpectedResult *expect = (ExpectedResult *)privdata;
    assert(reply != NULL);
    assert(reply->type == expect->type);
    assert(strcmp(reply->str, expect->str) == 0);

    if (expect->disconnect) {
        valkeyClusterAsyncDisconnect(cc);
    }
}

// Test of allocation handling in async context
void test_alloc_failure_handling_async(void) {
    int result;
    valkeyAllocFuncs ha = {
        .mallocFn = vk_malloc_fail,
        .callocFn = vk_calloc_fail,
        .reallocFn = vk_realloc_fail,
        .strdupFn = strdup,
        .freeFn = free,
    };
    // Override allocators
    valkeySetAllocators(&ha);

    struct event_base *base = event_base_new();
    assert(base);

    valkeyClusterOptions options = {0};
    options.initial_nodes = CLUSTER_NODE;
    options.options = VALKEY_OPT_USE_REPLICAS |
                      VALKEY_OPT_BLOCKING_INITIAL_UPDATE;
    options.async_connect_callback = connectCallback;
    options.async_disconnect_callback = disconnectCallback;
    valkeyClusterOptionsUseLibevent(&options, base);

    // Connect
    valkeyClusterAsyncContext *acc;
    {
        successfulAllocations = 0;
        acc = valkeyClusterAsyncConnectWithOptions(&options);
        assert(acc == NULL);

        for (int i = 1; i < 100; ++i) {
            successfulAllocations = i;
            acc = valkeyClusterAsyncConnectWithOptions(&options);
            assert(acc != NULL);
            ASSERT_STR_EQ(acc->errstr, "Out of memory");
            valkeyClusterAsyncFree(acc);
        }
        // Skip iteration 100 to 156 since sdscatfmt give leak warnings during OOM.

        /* Discover the number of allocations required for a successful async connect.
         * Without c-ares this is 157, with c-ares it's ~205. */
        for (int i = 200; i < 1000; ++i) {
            successfulAllocations = i;
            acc = valkeyClusterAsyncConnectWithOptions(&options);
            assert(acc != NULL);
            if (acc->err == 0)
                break;
            ASSERT_STR_EQ(acc->errstr, "Out of memory");
            valkeyClusterAsyncFree(acc);
        }
        assert(acc && acc->err == 0);
    }

    // Async command 1
    ExpectedResult r1 = {.type = VALKEY_REPLY_STATUS, .str = "OK"};
    {
        const char *cmd1 = "SET foo one";

        for (int n = 0; n < 1000; ++n) {
            prepare_allocation_test_async(acc, n);
            result = valkeyClusterAsyncCommand(acc, commandCallback, &r1, cmd1);
            if (result == VALKEY_OK)
                break;
            assert(result == VALKEY_ERR);
            assert(strcmp(acc->errstr, "Out of memory") == 0 ||
                   strcmp(acc->errstr, "Failed to attach event adapter") == 0);
        }
        ASSERT_MSG(result == VALKEY_OK, acc->errstr);
    }

    // Async command 2
    ExpectedResult r2 = {
        .type = VALKEY_REPLY_STRING, .str = "one", .disconnect = true};
    {
        const char *cmd2 = "GET foo";

        for (int n = 0; n < 1000; ++n) {
            /* Skip iteration 12, errstr not set by libvalkey when
             * valkeyFormatSdsCommandArgv() fails. */
            if (n == 12)
                continue;
            prepare_allocation_test_async(acc, n);
            result = valkeyClusterAsyncCommand(acc, commandCallback, &r2, cmd2);
            if (result == VALKEY_OK)
                break;
            assert(result == VALKEY_ERR);
            ASSERT_STR_EQ(acc->errstr, "Out of memory");
        }
        ASSERT_MSG(result == VALKEY_OK, acc->errstr);
    }

    prepare_allocation_test_async(acc, 7);
    event_base_dispatch(base);
    valkeyClusterAsyncFree(acc);
    event_base_free(base);
}

int main(void) {

    test_alloc_failure_handling();
    test_alloc_failure_handling_async();

    return 0;
}
