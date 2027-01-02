/*
 * Copyright Valkey Contributors.
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

extern "C" {
#include "cluster.h"
#include "cluster_legacy.h"
#include "server.h"

extern clusterNode *myself;
extern dictType clusterNodesDictType;
}

TEST(ClusterEpochTest, SlotHandoffOutranksSourceEpoch) {
    clusterState *saved_cluster = server.cluster;
    clusterNode *saved_myself = myself;
    int saved_verbosity = server.verbosity;
    clusterNode target = {};
    clusterNode source = {};

    server.cluster = (clusterState *)zcalloc(sizeof(clusterState));
    server.cluster->nodes = dictCreate(&clusterNodesDictType);
    myself = server.cluster->myself = &target;
    server.verbosity = LL_WARNING;

    target.flags = CLUSTER_NODE_MYSELF | CLUSTER_NODE_PRIMARY;
    target.configEpoch = server.cluster->currentEpoch = 7;
    source.configEpoch = 5;
    dictAdd(server.cluster->nodes, sdsnew("target"), &target);
    dictAdd(server.cluster->nodes, sdsnew("source"), &source);

    // Gossip still shows epoch 5 for the source, but its grant reports 10.
    EXPECT_EQ(clusterBumpConfigEpochWithoutConsensus(10), C_OK);
    EXPECT_EQ(target.configEpoch, 11u);
    EXPECT_EQ(server.cluster->currentEpoch, 11u);
    int todo = CLUSTER_TODO_SAVE_CONFIG | CLUSTER_TODO_FSYNC_CONFIG | CLUSTER_TODO_BROADCAST_ALL;
    EXPECT_EQ(server.cluster->todo_before_sleep & todo, todo);

    // An equal grant epoch still requires a bump.
    EXPECT_EQ(clusterBumpConfigEpochWithoutConsensus(11), C_OK);
    EXPECT_EQ(target.configEpoch, 12u);
    EXPECT_EQ(server.cluster->currentEpoch, 12u);

    // A later grant below our current epoch needs no configuration change.
    server.cluster->todo_before_sleep = 0;
    EXPECT_EQ(clusterBumpConfigEpochWithoutConsensus(9), C_ERR);
    EXPECT_EQ(target.configEpoch, 12u);
    EXPECT_EQ(server.cluster->currentEpoch, 12u);
    EXPECT_EQ(server.cluster->todo_before_sleep, 0);

    dictRelease(server.cluster->nodes);
    zfree(server.cluster);
    server.cluster = saved_cluster;
    myself = saved_myself;
    server.verbosity = saved_verbosity;
}
