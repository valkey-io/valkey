/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

#include <limits.h>
#include <string.h>

extern "C" {
#include "listpack.h"
#include "quicklist.h"
#include "server.h"
}

class ListObjectTest : public ::testing::Test {
  protected:
    int old_fill;
    int old_compress;

    void SetUp() override {
        old_fill = server.list_max_listpack_size;
        old_compress = server.list_compress_depth;
        server.list_max_listpack_size = 3;
        server.list_compress_depth = 0;
    }

    void TearDown() override {
        server.list_max_listpack_size = old_fill;
        server.list_compress_depth = old_compress;
    }
};

static void pushTail(robj *list, const char *value) {
    robj *element = createStringObject(value, strlen(value));
    listTypePush(list, element, LIST_TAIL);
    decrRefCount(element);
}

static int replaceAt(robj *list, long index, const char *value) {
    robj *element = createStringObject(value, strlen(value));
    int replaced = listTypeReplaceAtIndex(list, index, element);
    decrRefCount(element);
    return replaced;
}

static void expectValues(robj *list, const char **expected, size_t count) {
    ASSERT_EQ(listTypeLength(list), count);
    listTypeIterator *iter = listTypeInitIterator(list, 0, LIST_TAIL);
    listTypeEntry entry;
    size_t i = 0;
    while (i < count && listTypeNext(iter, &entry)) {
        robj *value = createStringObject(expected[i], strlen(expected[i]));
        EXPECT_TRUE(listTypeEqual(&entry, value));
        decrRefCount(value);
        i++;
    }
    EXPECT_EQ(i, count);
    listTypeReleaseIterator(iter);
}

TEST_F(ListObjectTest, SmallReplacementAtCountLimitStaysListpack) {
    robj *list = createListListpackObject();
    pushTail(list, "a");
    pushTail(list, "b");
    pushTail(list, "c");

    ASSERT_EQ(objectGetEncoding(list), OBJ_ENCODING_LISTPACK);
    ASSERT_TRUE(replaceAt(list, -1, "x"));
    EXPECT_EQ(objectGetEncoding(list), OBJ_ENCODING_LISTPACK);
    const char *expected[] = {"a", "b", "x"};
    expectValues(list, expected, 3);

    decrRefCount(list);
}

TEST_F(ListObjectTest, LargeReplacementUsesPlainNode) {
    robj *list = createListListpackObject();
    pushTail(list, "a");
    char large[9001] = {0};
    memset(large, 'x', sizeof(large) - 1);

    ASSERT_TRUE(replaceAt(list, 0, large));
    ASSERT_EQ(objectGetEncoding(list), OBJ_ENCODING_QUICKLIST);
    quicklist *ql = (quicklist *)objectGetVal(list);
    ASSERT_EQ(ql->count, 1u);
    ASSERT_EQ(ql->len, 1u);
    ASSERT_NE(ql->head, nullptr);
    ASSERT_TRUE(QL_NODE_IS_PLAIN(ql->head));
    ASSERT_EQ(ql->head->sz, sizeof(large) - 1);
    EXPECT_EQ(memcmp(ql->head->entry, large, sizeof(large) - 1), 0);

    decrRefCount(list);
}

TEST_F(ListObjectTest, LargeMiddleReplacementPreservesLayoutAndOrder) {
    robj *list = createListListpackObject();
    pushTail(list, "left");
    pushTail(list, "middle");
    pushTail(list, "right");
    char large[9001] = {0};
    memset(large, 'x', sizeof(large) - 1);

    ASSERT_TRUE(replaceAt(list, 1, large));
    ASSERT_EQ(objectGetEncoding(list), OBJ_ENCODING_QUICKLIST);
    quicklist *ql = (quicklist *)objectGetVal(list);
    ASSERT_EQ(ql->count, 3u);
    ASSERT_EQ(ql->len, 3u);
    ASSERT_NE(ql->head, nullptr);
    ASSERT_NE(ql->head->next, nullptr);
    ASSERT_NE(ql->tail, nullptr);
    EXPECT_EQ(ql->head->container, (unsigned int)QUICKLIST_NODE_CONTAINER_PACKED);
    EXPECT_TRUE(QL_NODE_IS_PLAIN(ql->head->next));
    EXPECT_EQ(ql->tail->container, (unsigned int)QUICKLIST_NODE_CONTAINER_PACKED);
    EXPECT_EQ(ql->head->count, 1u);
    EXPECT_EQ(ql->head->next->count, 1u);
    EXPECT_EQ(ql->tail->count, 1u);
    const char *expected[] = {"left", large, "right"};
    expectValues(list, expected, 3);

    decrRefCount(list);
}

TEST_F(ListObjectTest, InvalidIndexesPreserveListpackStorage) {
    robj *list = createListListpackObject();
    pushTail(list, "a");
    pushTail(list, "b");
    pushTail(list, "c");
    unsigned char *before = (unsigned char *)objectGetVal(list);
    size_t before_size = lpBytes(before);
    unsigned char *snapshot = lpDup(before);

    const long indexes[] = {
        3,
        -4,
#if LONG_MAX > INT_MAX
        4294967296L,
        -4294967296L,
#endif
    };
    for (size_t i = 0; i < sizeof(indexes) / sizeof(indexes[0]); i++) {
        EXPECT_FALSE(replaceAt(list, indexes[i], "x"));
        ASSERT_EQ(objectGetEncoding(list), OBJ_ENCODING_LISTPACK);
        ASSERT_EQ(objectGetVal(list), before);
        ASSERT_EQ(lpBytes(before), before_size);
        EXPECT_EQ(memcmp(before, snapshot, before_size), 0);
    }

    lpFree(snapshot);
    decrRefCount(list);
}

TEST_F(ListObjectTest, SmallReplacementAllowsQuicklistToListpackShrink) {
    robj *list = createQuicklistObject(server.list_max_listpack_size, server.list_compress_depth);
    char large[9001] = {0};
    memset(large, 'x', sizeof(large) - 1);
    pushTail(list, large);
    ASSERT_EQ(objectGetEncoding(list), OBJ_ENCODING_QUICKLIST);

    ASSERT_TRUE(replaceAt(list, 0, "small"));
    ASSERT_EQ(objectGetEncoding(list), OBJ_ENCODING_QUICKLIST);
    listTypeTryConversion(list, LIST_CONV_SHRINKING, nullptr, nullptr);
    EXPECT_EQ(objectGetEncoding(list), OBJ_ENCODING_LISTPACK);
    const char *expected[] = {"small"};
    expectValues(list, expected, 1);

    decrRefCount(list);
}
