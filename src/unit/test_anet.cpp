/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

#include <arpa/inet.h>
#include <cstring>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

extern "C" {
#include "anet.h"
}

class AnetConnectTest : public ::testing::Test {};

static int createLoopbackListener(int *port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd == -1) return -1;

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;

    socklen_t addrlen = sizeof(addr);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == -1 || listen(fd, 1) == -1 ||
        getsockname(fd, (struct sockaddr *)&addr, &addrlen) == -1) {
        close(fd);
        return -1;
    }

    *port = ntohs(addr.sin_port);
    return fd;
}

static void expectTcpNoDelayEnabled(int fd) {
    ASSERT_NE(fd, -1);
    int nodelay = 0;
    socklen_t optlen = sizeof(nodelay);
    ASSERT_EQ(getsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, &optlen), 0);
    /* Enabled is 1 on Linux but a nonzero flag mask (4) on macOS. */
    EXPECT_NE(nodelay, 0);
    close(fd);
}

TEST_F(AnetConnectTest, NonBlockConnectEnablesTcpNoDelay) {
    int port;
    int listener = createLoopbackListener(&port);
    ASSERT_NE(listener, -1);

    expectTcpNoDelayEnabled(anetTcpNonBlockConnect(NULL, "127.0.0.1", port));
    close(listener);
}

TEST_F(AnetConnectTest, NonBlockBestEffortBindConnectEnablesTcpNoDelay) {
    int port;
    int listener = createLoopbackListener(&port);
    ASSERT_NE(listener, -1);

    expectTcpNoDelayEnabled(anetTcpNonBlockBestEffortBindConnect(NULL, "127.0.0.1", port, "127.0.0.1", 0));
    close(listener);
}
