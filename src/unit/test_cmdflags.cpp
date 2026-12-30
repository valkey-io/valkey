/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

extern "C" {
#include "server.h"
}
extern hashtableType commandSetType;
extern hashtableType originalCommandSetType;


class CmdFlagsTest : public ::testing::Test {
  protected:
    void SetUp() override {
        server.commands = hashtableCreate(&commandSetType);
        server.orig_commands = hashtableCreate(&originalCommandSetType);
        populateCommandTable();
    }
};


TEST_F(CmdFlagsTest, TestWriteFirstkeyOnly) {
    /* Each command with this flag is explicitly listed here to ensure:
     *   - new commands are not mistakenly detected as write firstkey only
     *   - commands which should be write firstkey only are detected. */
    const char *const writeFirstkeyCommands[] = {
        "bitop", "geosearchstore", "pfmerge", "sdiffstore", "sinterstore",
        "sunionstore", "zdiffstore", "zinterstore", "zrangestore", "zunionstore"};
    int expectedCount = sizeof(writeFirstkeyCommands) / sizeof(char *);

    int count = 0;

    hashtableIterator iter;
    hashtableInitIterator(&iter, server.commands, 0);
    struct serverCommand *c;
    while (hashtableNext(&iter, (void **)&c)) {
        if (c->flags & CMD_WRITE_FIRSTKEY_ONLY) {
            count++;
            bool found = false;
            for (int i = 0; i < expectedCount; i++) {
                if (strcmp(c->declared_name, writeFirstkeyCommands[i]) == 0) {
                    found = true;
                    break;
                }
            }
            EXPECT_TRUE(found);
        }
    }
    hashtableCleanupIterator(&iter);

    EXPECT_EQ(count, expectedCount);
}

/* Counts the names made of "xread", a NUL byte and four hex digits that are
 * looked up as a command in 'commands'. */
static int countNamesWithNulByteFound(hashtable *commands) {
    int found = 0;
    for (unsigned int i = 0; i <= 0xffff; i++) {
        sds name = sdscatprintf(sdsnewlen("xread\0", 6), "%04x", i);
        if (lookupCommandBySdsLogic(commands, name) != NULL) found++;
        sdsfree(name);
    }
    return found;
}

TEST(CommandLookupTest, TestNameWithEmbeddedNulByte) {
    struct serverCommand xread;
    memset(&xread, 0, sizeof(xread));
    xread.declared_name = "xread";
    xread.fullname = sdsnew("xread");
    xread.current_name = xread.fullname;

    /* A table holding one command has one bucket, so a lookup compares its
     * name with the command's name whenever the hash byte kept in the bucket
     * matches, which is the case for one name in 256. */
    hashtable *commands = hashtableCreate(&commandSetType);
    hashtable *orig_commands = hashtableCreate(&originalCommandSetType);
    EXPECT_TRUE(hashtableAdd(commands, &xread));
    EXPECT_TRUE(hashtableAdd(orig_commands, &xread));

    /* The name alone is found, whatever its case. */
    sds name = sdsnew("XREAD");
    EXPECT_EQ(lookupCommandBySdsLogic(commands, name), &xread);
    EXPECT_EQ(lookupCommandBySdsLogic(orig_commands, name), &xread);
    sdsfree(name);

    /* A name that continues after a NUL byte is another name. */
    EXPECT_EQ(countNamesWithNulByteFound(commands), 0);
    EXPECT_EQ(countNamesWithNulByteFound(orig_commands), 0);

    hashtableRelease(commands);
    hashtableRelease(orig_commands);
    sdsfree(xread.fullname);
}

TEST(CommandLookupTest, TestRenamedToNameWithEmbeddedNulByte) {
    struct serverCommand xread;
    memset(&xread, 0, sizeof(xread));
    xread.declared_name = "xread";
    xread.fullname = sdsnew("xread");
    xread.current_name = sdscatprintf(sdsnewlen("xread\0", 6), "%04x", 0xbeefU);

    hashtable *commands = hashtableCreate(&commandSetType);
    EXPECT_TRUE(hashtableAdd(commands, &xread));

    /* Of the names that differ only after the NUL byte, the one the command
     * was renamed to is the only one found. */
    EXPECT_EQ(lookupCommandBySdsLogic(commands, xread.current_name), &xread);
    EXPECT_EQ(countNamesWithNulByteFound(commands), 1);

    hashtableRelease(commands);
    sdsfree(xread.current_name);
    sdsfree(xread.fullname);
}
