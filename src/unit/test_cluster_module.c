/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "../server.h"
#include "../cluster.h"
#include "../cluster_legacy.h"
#include "test_help.h"

#include <stddef.h>
#include <stdint.h>

/* Mirrors clusterMsgSendBlock, which is private to cluster_legacy.c. */
typedef struct {
    size_t totlen;
    int refcount;
    union {
        clusterMsg msg;
        clusterMsgLight msg_light;
    } data[];
} testClusterMsgSendBlock;

/* Returns the largest payload length that clusterModuleMessageLengthValid()
 * accepts for a normal cluster header. The limit keeps the full send-block
 * allocation within UINT32_MAX. */
static uint32_t maxModulePayloadLen(void) {
    size_t overhead = offsetof(testClusterMsgSendBlock, data) + CLUSTERMSG_MIN_LEN + offsetof(clusterMsgModule, bulk_data);
    return (uint32_t)((size_t)UINT32_MAX - overhead);
}

int test_clusterModuleMessageValidatesFullAllocationLength(int argc, char **argv, int flags) {
    UNUSED(argc);
    UNUSED(argv);
    UNUSED(flags);

    uint32_t max_payload_len = maxModulePayloadLen();

    TEST_ASSERT(clusterModuleMessageLengthValid(0) == 1);
    TEST_ASSERT(clusterModuleMessageLengthValid(3) == 1);
    TEST_ASSERT(clusterModuleMessageLengthValid(max_payload_len) == 1);
    TEST_ASSERT(clusterModuleMessageLengthValid(max_payload_len + 1) == 0);
    TEST_ASSERT(clusterModuleMessageLengthValid(UINT32_MAX) == 0);
    return 0;
}

int test_clusterModuleMessageNormalHeaderLimitAlsoProtectsLightHeaders(int argc, char **argv, int flags) {
    UNUSED(argc);
    UNUSED(argv);
    UNUSED(flags);

    size_t normal_overhead = offsetof(testClusterMsgSendBlock, data) + CLUSTERMSG_MIN_LEN + offsetof(clusterMsgModule, bulk_data);
    size_t light_overhead = offsetof(testClusterMsgSendBlock, data) + CLUSTERMSG_LIGHT_MIN_LEN + offsetof(clusterMsgModule, bulk_data);
    uint32_t max_payload_len = maxModulePayloadLen();

    TEST_ASSERT(normal_overhead > light_overhead);
    TEST_ASSERT((size_t)max_payload_len + normal_overhead == (size_t)UINT32_MAX);
    TEST_ASSERT((size_t)max_payload_len + light_overhead <= (size_t)UINT32_MAX);
    return 0;
}

/* Reject oversized messages at the actual cluster-module send boundary.
 * The tiny payload must never be accessed for an invalid length. */
int test_clusterModuleMessageRejectsOversizedMessageBeforeSending(int argc, char **argv, int flags) {
    UNUSED(argc);
    UNUSED(argv);
    UNUSED(flags);

    const char payload[] = "x";
    uint32_t first_invalid = maxModulePayloadLen() + 1;

    TEST_ASSERT(clusterSendModuleMessageToTarget(NULL, 0, 1, payload, first_invalid) == C_ERR);
    TEST_ASSERT(clusterSendModuleMessageToTarget(NULL, 0, 1, payload, UINT32_MAX) == C_ERR);
    return 0;
}
