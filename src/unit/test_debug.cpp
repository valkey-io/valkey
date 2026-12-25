/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

#include <climits>
#include <cstring>

extern "C" {
#include "server.h"
}

static void checkDmitryReply(const char *value, size_t value_len, const char *extra, const char *expected, size_t expected_len) {
    /* Bulk replies use length headers normally initialized at server startup. */
    robj *saved_headers[OBJ_SHARED_BULKHDR_LEN];
    for (int len = 0; len < OBJ_SHARED_BULKHDR_LEN; len++) {
        saved_headers[len] = shared.bulkhdr[len];
        shared.bulkhdr[len] = createObject(OBJ_STRING, sdscatprintf(sdsempty(), "$%d\r\n", len));
    }

    robj *argv[] = {createStringObject("DEBUG", 5), createStringObject("DmItRy", 6), NULL, NULL};
    char reply[128] = {0};
    /* Zero-initialize a local client and count DEBUG and DMITRY first.
     * NULL omits the value, while "" adds a zero-length argument. */
    client c = {0};
    c.argc = 2;
    if (value) argv[c.argc++] = createStringObject(value, value_len);
    if (extra) argv[c.argc++] = createStringObject(extra, strlen(extra));
    c.argv = argv;
    /* A fake client gets plain bytes instead of object references. The module
     * flag allows replies without a socket and keeps error tracking local. */
    c.flag.fake = 1;
    c.flag.module = 1;
    /* These replies fit in the local buffer. The list handles overflow,
     * and ULLONG_MAX disables deferred replies. */
    c.buf = reply;
    c.buf_usable_size = sizeof(reply);
    c.reply = listCreate();
    c.deferred_reply_bytes = ULLONG_MAX;

    /* Pass the client's address so the handler reads its argv, writes the
     * RESP reply into c.buf and updates c.bufpos on the same client. */
    debugCommand(&c);

    /* Check the full length and every byte, including any embedded NULs
     * that would stop a C string comparison. */
    EXPECT_EQ(expected_len, c.bufpos);
    EXPECT_EQ(0, memcmp(expected, reply, expected_len));

    listRelease(c.reply);
    if (c.deferred_reply_errors) listRelease(c.deferred_reply_errors);
    for (int i = 0; i < c.argc; i++) decrRefCount(argv[i]);
    for (int len = 0; len < OBJ_SHARED_BULKHDR_LEN; len++) {
        decrRefCount(shared.bulkhdr[len]);
        shared.bulkhdr[len] = saved_headers[len];
    }
}

TEST(DebugTest, DmitryReturnsBulkString) {
    const char expected[] = "$6\r\ndmitry\r\n";
    checkDmitryReply(NULL, 0, NULL, expected, sizeof(expected) - 1);
}

TEST(DebugTest, DmitryEchoesBinaryValue) {
    const char value[] = "A\0b\r\n";
    const char expected[] = "$5\r\nA\0b\r\n\r\n";
    checkDmitryReply(value, sizeof(value) - 1, NULL, expected, sizeof(expected) - 1);
}

TEST(DebugTest, DmitryEchoesEmptyValue) {
    const char expected[] = "$0\r\n\r\n";
    checkDmitryReply("", 0, NULL, expected, sizeof(expected) - 1);
}

TEST(DebugTest, DmitryRejectsExtraArguments) {
    const char expected[] = "-ERR unknown subcommand or wrong number of arguments for 'DmItRy'. Try DEBUG HELP.\r\n";
    checkDmitryReply("extra", 5, "arg", expected, sizeof(expected) - 1);
}
