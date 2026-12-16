/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <numeric>
#include <set>
#include <vector>

extern "C" {
#include "fbtree.h"
#include "fbtree_internal.h"
#include "sds.h"
#include "zmalloc.h"
}

#include "fbtree_test_tokens.h"

/* Every tree node is its own zmalloc block (zmalloc keeps at least 8 B
 * alignment, innerNode and leafNode need 8), so a node pointer read from the
 * tree is aligned for both. The cast goes through void * for -Wcast-align;
 * the asserts check the alignment and the node kind. */
static inline innerNode *asInner(node *n) {
    assert(!n->is_leaf);
    assert((uintptr_t)n % alignof(innerNode) == 0);
    return (innerNode *)(void *)n;
}
static inline leafNode *asLeaf(node *n) {
    assert(n->is_leaf);
    assert((uintptr_t)n % alignof(leafNode) == 0);
    return (leafNode *)(void *)n;
}

/* Leaves hold records by bytes (2 KB leaf): the number of items of
 * key length `keylen` (including the trailing NUL the helpers add) that fill
 * one leaf. */
/* Leaves are variable; shape tests use the largest leaf. */
#define LEAF_BYTES LEAF_MAX_BYTES
#define LEAF_PAYLOAD LEAF_MAX_PAYLOAD
/* Nominal record size of a key with a raw score field, plus its 2 B offset slot. */
static size_t recordSlotForKey(size_t keylen) {
    if (keylen > FBTREE_EMBED_MAX_KEY) return FBTREE_ITEM_ESC_RECORD + 2;
    return fbtreeItemHdrForKey(keylen) + keylen + 2;
}
static int leafCapFor(size_t keylen) {
    size_t by_bytes = LEAF_PAYLOAD / recordSlotForKey(keylen);
    return (int)(by_bytes < LEAF_MAX_ITEMS ? by_bytes : LEAF_MAX_ITEMS);
}

/* Derived constants for test readability */
#define TEST_TWO_LEVEL_ITEMS (NODE_SIZE * NODE_SIZE)
#define TEST_THREE_LEVEL_ITEMS (TEST_TWO_LEVEL_ITEMS + 200)

/* ========== Test Helpers ========== */

/* Create a null-terminated sds from a C string. */
static sds createString(const char *str) {
    size_t len = strlen(str) + 1;
    return sdsnewlen(str, len);
}

/* Create a string like "prefix" + base-26 encoded value + "suffix".
 * E.g., value=0 -> "AAA", value=1 -> "AAB", value=26 -> "ABA". */
static sds createBase26TestString(const char *prefix, const char *suffix, size_t value, size_t value_width) {
    size_t prefix_len = strlen(prefix);
    size_t suffix_len = strlen(suffix);
    size_t len = prefix_len + suffix_len + value_width + 1;
    sds s = sdsnewlen(NULL, len);
    memcpy(s, prefix, prefix_len);

    for (size_t i = 0; i < value_width; i++) {
        char c = (char)('A' + (value % 26));
        s[prefix_len + value_width - 1 - i] = c;
        value /= 26;
    }

    memcpy(s + prefix_len + value_width, suffix, suffix_len);
    s[len - 1] = '\0';
    return s;
}

static sds createPrefixString(const char *prefix_char, size_t prefix_len, const char *suffix) {
    size_t suffix_len = strlen(suffix) + 1; /* include null terminator */
    sds s = sdsnewlen(NULL, prefix_len + suffix_len);
    memset(s, prefix_char[0], prefix_len);
    memcpy(s + prefix_len, suffix, suffix_len);
    return s;
}

/* ========== RAII Fixture ========== */

/* Base fixture that handles tree lifecycle and memory-leak detection. */
class FbtreeTest : public ::testing::Test {
  protected:
    fbtreeIndex *fbt = nullptr;
    size_t mem_before = 0;

    void SetUp() override {
        mem_before = zmalloc_used_memory();
        fbt = fbtreeCreate();
    }

    void TearDown() override {
        if (fbt) {
            char err[256];
            EXPECT_TRUE(fbtreeDebugValidate(fbt, false, err, sizeof(err))) << "Tree invariant violation at tear down: " << err;
            EXPECT_TRUE(fbtreeTokensCheck(fbt)) << "handle/record mismatch at tear down";
            fbtreeFree(fbt);
        }
        fbtTokensReleaseAll();
        EXPECT_EQ(zmalloc_used_memory(), mem_before) << "Memory leak detected";
    }

    /* Validate tree invariants, and that every live handle decodes to its own
     * record (the hashtable-entry check). */
    void expectValid() {
        char err[256];
        ASSERT_TRUE(fbtreeDebugValidate(fbt, false, err, sizeof(err))) << "Tree invariant violation: " << err;
        ASSERT_TRUE(fbtreeTokensCheck(fbt));
    }

    /* Insert a null-terminated C string, return the stored pointer. */
    sds insert(const char *str) {
        return fbtreeInsert(fbt, createString(str));
    }

    /* Collect all elements via forward iteration into a vector. */
    std::vector<std::string> collectForward() {
        std::vector<std::string> result;
        fbtreeIterator it;
        fbtreeInitIterator(&it, fbt);
        const_sds pos;
        while ((pos = fbtreeNext(&it)) != nullptr) {
            result.emplace_back(pos, sdslen(pos));
        }
        return result;
    }

    /* Collect all elements via backward iteration into a vector. */
    std::vector<std::string> collectBackward() {
        std::vector<std::string> result;
        fbtreeIterator it;
        fbtreeInitIterator(&it, fbt);
        const_sds pos;
        while ((pos = fbtreePrev(&it)) != nullptr) {
            result.emplace_back(pos, sdslen(pos));
        }
        return result;
    }

    /* Insert 'count' members sharing a prefix long enough to spill, so the
     * tree gains an inner level whose root prefix is heap allocated. */
    std::vector<sds> buildLongPrefixTree(int count, size_t prefix_len) {
        char suffix[16]; /* "e" plus any int, so the format cannot truncate */

        std::vector<sds> inserted;
        for (int i = 0; i < count; i++) {
            snprintf(suffix, sizeof(suffix), "e%03d", i);
            sds ele = fbtreeInsert(fbt, createPrefixString("E", prefix_len, suffix));
            inserted.emplace_back(ele);
        }
        expectValid();
        EXPECT_FALSE(fbt->root->is_leaf);
        innerNode *root = (innerNode *)(void *)fbt->root;
        EXPECT_GT(root->prefix_len, (size_t)EMBED_PREFIX_LEN);
        return inserted;
    }

    /* The tree holds no elements and its root is released. */
    void expectEmpty() {
        EXPECT_EQ(fbtreeLength(fbt), 0UL);
        EXPECT_EQ(fbt->root, nullptr);
        expectValid();
    }
};

/* ========== Basic Lifecycle Tests ========== */

TEST_F(FbtreeTest, CreateAndFree) {
    ASSERT_NE(fbt, nullptr);
    expectValid();
    /* TearDown verifies no leak */
}

/* Verify node sizes fit expected jemalloc size classes.
 * innerNode should fit in 2048-byte class, leafNode in 512-byte class.
 * This catches accidental struct bloat that wastes memory. */
TEST_F(FbtreeTest, NodeAllocationSizes) {
#ifndef USE_JEMALLOC
    GTEST_SKIP() << "Node size-class check is jemalloc-specific";
#endif
    void *inner_test = zmalloc(2048);      /* sizeof(innerNode) rounds up to 2048 */
    void *leaf_test = zmalloc(LEAF_BYTES); /* the largest leaf block */

    EXPECT_EQ(zmalloc_usable_size(inner_test), 2048u);
    EXPECT_EQ(zmalloc_usable_size(leaf_test), (size_t)LEAF_BYTES);

    zfree(inner_test);
    zfree(leaf_test);
}

/* ========== Insert & Lookup Tests ========== */

TEST_F(FbtreeTest, InsertAndLookup) {
    sds inserted = insert("hello");
    expectValid();

    EXPECT_GE(fbtreeGetIndexOfItem(fbt, inserted), 0);

    sds missing = createString("world");
    EXPECT_LT(fbtreeGetIndexOfItem(fbt, missing), 0);
    sdsfree(missing);
}

TEST_F(FbtreeTest, InsertMultiple) {
    const char *strings[] = {"apple", "banana", "cherry", "date", "elderberry", "elder"};
    sds inserted[6];
    for (int i = 0; i < 6; i++) {
        inserted[i] = insert(strings[i]);
    }
    expectValid();

    for (int i = 0; i < 6; i++) {
        EXPECT_GE(fbtreeGetIndexOfItem(fbt, inserted[i]), 0);
    }

    sds missing = createString("fig");
    EXPECT_LT(fbtreeGetIndexOfItem(fbt, missing), 0);
    sdsfree(missing);
}

TEST_F(FbtreeTest, LookupEmptyTree) {
    expectValid();
    sds s = createString("anything");
    EXPECT_LT(fbtreeGetIndexOfItem(fbt, s), 0);
    sdsfree(s);
}

TEST_F(FbtreeTest, LengthIncrements) {
    EXPECT_EQ(fbtreeLength(fbt), 0u);
    insert("first");
    EXPECT_EQ(fbtreeLength(fbt), 1u);
    insert("second");
    EXPECT_EQ(fbtreeLength(fbt), 2u);
    insert("third");
    EXPECT_EQ(fbtreeLength(fbt), 3u);
    expectValid();
}

TEST_F(FbtreeTest, DuplicateInsert) {
    sds ins1 = insert("key");
    EXPECT_EQ(fbtreeLength(fbt), 1u);

    sds ins2 = insert("key");
    EXPECT_EQ(fbtreeLength(fbt), 2u);
    expectValid();

    EXPECT_GE(fbtreeGetIndexOfItem(fbt, ins1), 0);
    EXPECT_GE(fbtreeGetIndexOfItem(fbt, ins2), 0);
}

/* Duplicates that overflow one leaf make adjacent leaves share a boundary key:
 * the high key of one leaf equals the low key of the next. The validator's
 * leaf-chain check must accept that (only a decreasing link is corruption). */
TEST_F(FbtreeTest, DuplicateInsertAcrossLeaves) {
    const size_t count = NODE_SIZE * 4;
    sds items[NODE_SIZE * 4];
    for (size_t i = 0; i < count; i++) items[i] = insert("key");
    EXPECT_EQ(fbtreeLength(fbt), count);
    EXPECT_GT(fbtreeNumLeaves(fbt), 1u);
    expectValid();

    /* Deleting some of the duplicates keeps the shared-boundary shape valid too. */
    for (size_t i = 0; i < NODE_SIZE; i++) EXPECT_TRUE(fbtreeDelete(fbt, items[i * 3]));
    EXPECT_EQ(fbtreeLength(fbt), count - NODE_SIZE);
    expectValid();
}

TEST_F(FbtreeTest, EmptyString) {
    sds inserted = insert("");
    expectValid();
    EXPECT_GE(fbtreeGetIndexOfItem(fbt, inserted), 0);
}

TEST_F(FbtreeTest, LongStrings) {
    char long_str[256];
    memset(long_str, 'a', 255);
    long_str[255] = '\0';

    sds inserted = insert(long_str);
    expectValid();
    EXPECT_GE(fbtreeGetIndexOfItem(fbt, inserted), 0);
}

/* Binary data with embedded null bytes - sds handles this, tree should too. */
TEST_F(FbtreeTest, BinaryDataWithNullBytes) {
    /* Create sds with embedded nulls: "ab\0cd\0ef" */
    char data1[] = {'a', 'b', '\0', 'c', 'd', '\0', 'e', 'f'};
    char data2[] = {'a', 'b', '\0', 'c', 'e', '\0', 'e', 'f'}; /* differs at byte 4 */
    char data3[] = {'a', 'b', '\0', 'c', 'd', '\0', 'e', 'g'}; /* differs at byte 7 */

    sds s1 = fbtreeInsert(fbt, sdsnewlen(data1, sizeof(data1)));
    sds s2 = fbtreeInsert(fbt, sdsnewlen(data2, sizeof(data2)));
    sds s3 = fbtreeInsert(fbt, sdsnewlen(data3, sizeof(data3)));
    expectValid();

    EXPECT_EQ(fbtreeLength(fbt), 3u);
    EXPECT_GE(fbtreeGetIndexOfItem(fbt, s1), 0);
    EXPECT_GE(fbtreeGetIndexOfItem(fbt, s2), 0);
    EXPECT_GE(fbtreeGetIndexOfItem(fbt, s3), 0);

    /* Verify sorted order via iteration */
    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    const_sds prev = nullptr;
    int count = 0;
    while ((pos = fbtreeNext(&it)) != nullptr) {
        if (prev) {
            EXPECT_LT(sdscmp(prev, pos), 0);
        }
        prev = pos;
        count++;
    }
    EXPECT_EQ(count, 3);
}

/* ========== Forward Iterator Tests ========== */

TEST_F(FbtreeTest, IteratorSmall) {
    const char *strings[] = {"dog", "cat", "ant", "bat"};
    for (auto s : strings) insert(s);
    expectValid();

    auto items = collectForward();
    ASSERT_EQ(items.size(), 4u);
    EXPECT_EQ(items[0], std::string("ant\0", 4));
    EXPECT_EQ(items[1], std::string("bat\0", 4));
    EXPECT_EQ(items[2], std::string("cat\0", 4));
    EXPECT_EQ(items[3], std::string("dog\0", 4));
}

TEST_F(FbtreeTest, IteratorFullLeaf) {
    const int count = NODE_SIZE + 1;
    char buf[8];
    for (int i = 0; i < count; i++) {
        snprintf(buf, sizeof(buf), "k%02d", i);
        insert(buf);
    }
    expectValid();

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    for (int i = 0; i < count; i++) {
        snprintf(buf, sizeof(buf), "k%02d", i);
        ASSERT_NE(pos = fbtreeNext(&it), nullptr);
        EXPECT_EQ(sdslen(pos), 4u);
        EXPECT_EQ(memcmp(pos, buf, 4), 0);
    }
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);
}

TEST_F(FbtreeTest, IteratorReverseInsert) {
    const int count = NODE_SIZE + 1;
    char buf[8];
    for (int i = count - 1; i >= 0; i--) {
        snprintf(buf, sizeof(buf), "k%02d", i);
        insert(buf);
    }
    expectValid();

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    for (int i = 0; i < count; i++) {
        snprintf(buf, sizeof(buf), "k%02d", i);
        ASSERT_NE(pos = fbtreeNext(&it), nullptr);
        EXPECT_EQ(memcmp(pos, buf, 4), 0);
    }
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);
}

TEST_F(FbtreeTest, IteratorEmpty) {
    expectValid();
    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);
}

TEST_F(FbtreeTest, IteratorResetInvalidates) {
    for (auto s : {"a", "b", "c"}) insert(s);
    expectValid();

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);

    fbtreeResetIterator(&it);
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);
}

/* ========== Ordering Tests ========== */

TEST_F(FbtreeTest, MultilevelReverseInsert) {
    char buf[8];
    for (int i = 95; i >= 0; i--) {
        snprintf(buf, sizeof(buf), "k%03d", i);
        insert(buf);
    }
    expectValid();

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    for (int i = 0; i <= 95; i++) {
        snprintf(buf, sizeof(buf), "k%03d", i);
        ASSERT_NE(pos = fbtreeNext(&it), nullptr);
        EXPECT_EQ(memcmp(pos, buf, 5), 0);
    }
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);

    fbtreeInitIterator(&it, fbt);
    for (int i = 95; i >= 0; i--) {
        snprintf(buf, sizeof(buf), "k%03d", i);
        ASSERT_NE(pos = fbtreePrev(&it), nullptr);
        EXPECT_EQ(memcmp(pos, buf, 5), 0);
    }
    EXPECT_EQ(pos = fbtreePrev(&it), nullptr);
}

TEST_F(FbtreeTest, PrefixOrdering) {
    const char *strings[] = {"elderberry", "elder", "e", "elderly"};
    for (auto s : strings) insert(s);
    expectValid();

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "e", 2), 0);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "elder", 6), 0);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "elderberry", 11), 0);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "elderly", 8), 0);
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);
}

TEST_F(FbtreeTest, SameLengthOrdering) {
    const char *strings[] = {"zoo", "abc", "xyz", "def"};
    for (auto s : strings) insert(s);
    expectValid();

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "abc", 4), 0);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "def", 4), 0);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "xyz", 4), 0);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "zoo", 4), 0);
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);
}

TEST_F(FbtreeTest, CommonPrefixOrdering) {
    const char *keys[] = {"prefix_aaa", "prefix_aab", "prefix_aac", "prefix_aad",
                          "prefix_baa", "prefix_bab", "prefix_bac", "prefix_bad",
                          "prefix_caa", "prefix_cab", "prefix_cac", "prefix_cad"};
    sds inserted[12];
    for (int i = 0; i < 12; i++) {
        inserted[i] = insert(keys[i]);
    }
    expectValid();

    for (int i = 0; i < 12; i++) {
        EXPECT_GE(fbtreeGetIndexOfItem(fbt, inserted[i]), 0);
    }

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    for (int i = 0; i < 12; i++) {
        ASSERT_NE(pos = fbtreeNext(&it), nullptr);
        size_t len = strlen(keys[i]) + 1;
        EXPECT_EQ(memcmp(pos, keys[i], len), 0);
    }
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);
}

TEST_F(FbtreeTest, InsertBatchesSorted) {
    for (auto s : {"dog", "cat", "ant"}) insert(s);

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "ant", 4), 0);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "cat", 4), 0);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "dog", 4), 0);
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);

    for (auto s : {"bat", "elk"}) insert(s);
    expectValid();

    fbtreeInitIterator(&it, fbt);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "ant", 4), 0);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "bat", 4), 0);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "cat", 4), 0);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "dog", 4), 0);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "elk", 4), 0);
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);
}

TEST_F(FbtreeTest, InsertAtBoundaries) {
    insert("m");
    for (auto s : {"a", "z", "n"}) insert(s);
    expectValid();

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "a", 2), 0);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "m", 2), 0);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "n", 2), 0);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "z", 2), 0);
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);
}

/* ========== Backward Iterator (Prev) Tests ========== */

TEST_F(FbtreeTest, PrevSmall) {
    const char *strings[] = {"dog", "cat", "ant", "bat"};
    for (auto s : strings) insert(s);
    expectValid();

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "dog", 4), 0);
    ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "cat", 4), 0);
    ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "bat", 4), 0);
    ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "ant", 4), 0);
    EXPECT_EQ(pos = fbtreePrev(&it), nullptr);
}

TEST_F(FbtreeTest, PrevFullLeaf) {
    const int count = NODE_SIZE + 1;
    char buf[8];
    for (int i = 0; i < count; i++) {
        snprintf(buf, sizeof(buf), "k%02d", i);
        insert(buf);
    }
    expectValid();

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    for (int i = count - 1; i >= 0; i--) {
        snprintf(buf, sizeof(buf), "k%02d", i);
        ASSERT_NE(pos = fbtreePrev(&it), nullptr);
        EXPECT_EQ(memcmp(pos, buf, 4), 0);
    }
    EXPECT_EQ(pos = fbtreePrev(&it), nullptr);
}

TEST_F(FbtreeTest, PrevEmpty) {
    expectValid();
    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    EXPECT_EQ(pos = fbtreePrev(&it), nullptr);
}

TEST_F(FbtreeTest, PrevNextMixed) {
    for (auto s : {"a", "b", "c", "d", "e"}) insert(s);
    expectValid();

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;

    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "a", 2), 0);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "b", 2), 0);
    ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "b", 2), 0);
    ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "a", 2), 0);

    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "a", 2), 0);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "b", 2), 0);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "c", 2), 0);
    ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "c", 2), 0);
    ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "b", 2), 0);
}

TEST_F(FbtreeTest, PrevSingle) {
    insert("only");
    expectValid();

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "only", 5), 0);
    EXPECT_EQ(pos = fbtreePrev(&it), nullptr);
}

TEST_F(FbtreeTest, PeekEmpty) {
    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    EXPECT_EQ(fbtreePeekNext(&it), nullptr);
    EXPECT_EQ(fbtreePeekPrev(&it), nullptr);
}

TEST_F(FbtreeTest, PeekDoesNotMoveIterator) {
    const int total = NODE_SIZE * 7 / 2;
    char first[8], last[8], buf[8];
    for (int i = 0; i < total; i++) {
        snprintf(buf, sizeof(buf), "k%03d", i);
        insert(buf);
    }
    snprintf(first, sizeof(first), "k%03d", 0);
    snprintf(last, sizeof(last), "k%03d", total - 1);
    expectValid();

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;

    /* A fresh iterator sees both ends. */
    ASSERT_NE(pos = fbtreePeekNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, first, 5), 0);
    ASSERT_NE(pos = fbtreePeekPrev(&it), nullptr);
    EXPECT_EQ(memcmp(pos, last, 5), 0);

    /* Forward across every leaf: a repeated peek is stable and the step that
     * follows returns the peeked element. */
    int count = 0;
    while ((pos = fbtreePeekNext(&it)) != nullptr) {
        EXPECT_EQ(fbtreePeekNext(&it), pos);
        EXPECT_EQ(fbtreeNext(&it), pos);
        count++;
    }
    EXPECT_EQ(count, total);
    EXPECT_EQ(fbtreeNext(&it), nullptr);
    EXPECT_EQ(fbtreePeekNext(&it), nullptr);
    ASSERT_NE(pos = fbtreePeekPrev(&it), nullptr);
    EXPECT_EQ(memcmp(pos, last, 5), 0);

    /* And backward. */
    count = 0;
    while ((pos = fbtreePeekPrev(&it)) != nullptr) {
        EXPECT_EQ(fbtreePrev(&it), pos);
        count++;
    }
    EXPECT_EQ(count, total);
    EXPECT_EQ(fbtreePeekPrev(&it), nullptr);
    ASSERT_NE(pos = fbtreePeekNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, first, 5), 0);

    /* After a seek the peeks are the cursor's two neighbours. */
    const int rank = NODE_SIZE + 3;
    char before[8], at[8];
    snprintf(before, sizeof(before), "k%03d", rank - 1);
    snprintf(at, sizeof(at), "k%03d", rank);
    fbtreeSeekToRank(&it, rank);
    ASSERT_NE(pos = fbtreePeekPrev(&it), nullptr);
    EXPECT_EQ(memcmp(pos, before, 5), 0);
    ASSERT_NE(pos = fbtreePeekNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, at, 5), 0);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, at, 5), 0);

    fbtreeSeekToRank(&it, 0);
    EXPECT_EQ(fbtreePeekPrev(&it), nullptr);
    ASSERT_NE(pos = fbtreePeekNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, first, 5), 0);

    fbtreeSeekToRank(&it, total);
    EXPECT_EQ(fbtreePeekNext(&it), nullptr);
    ASSERT_NE(pos = fbtreePeekPrev(&it), nullptr);
    EXPECT_EQ(memcmp(pos, last, 5), 0);

    fbtreeResetIterator(&it);
    EXPECT_EQ(fbtreePeekNext(&it), nullptr);
    EXPECT_EQ(fbtreePeekPrev(&it), nullptr);
}

TEST_F(FbtreeTest, IteratorExhaustedStaysInvalid) {
    insert("x");
    expectValid();

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;

    /* Exhaust forward - repeated calls stay false */
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);
    /* Can reverse from exhausted-forward state */
    EXPECT_NE(pos = fbtreePrev(&it), nullptr);
    EXPECT_STREQ(pos, "x");

    /* Exhaust backward - repeated calls stay false */
    fbtreeInitIterator(&it, fbt);
    ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    EXPECT_EQ(pos = fbtreePrev(&it), nullptr);
    EXPECT_EQ(pos = fbtreePrev(&it), nullptr);
    /* Can reverse from exhausted-backward state */
    EXPECT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_STREQ(pos, "x");

    /* Can reverse from last item */
    fbtreeInitIterator(&it, fbt);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);
    /* Reverse still works after exhaustion */
    EXPECT_NE(pos = fbtreePrev(&it), nullptr);
    EXPECT_STREQ(pos, "x");

    /* Same for first item */
    fbtreeInitIterator(&it, fbt);
    ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    EXPECT_EQ(pos = fbtreePrev(&it), nullptr);
    /* Reverse still works after exhaustion */
    EXPECT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_STREQ(pos, "x");
}

/* ========== Multi-Level Tree Tests ========== */

TEST_F(FbtreeTest, MultilevelLookup) {
    const int count = NODE_SIZE + 1;
    char buf[8];
    sds *inserted = (sds *)zmalloc(count * sizeof(sds));
    for (int i = 0; i < count; i++) {
        snprintf(buf, sizeof(buf), "k%02d", i);
        inserted[i] = insert(buf);
    }
    expectValid();

    for (int i = 0; i < count; i++) {
        EXPECT_GE(fbtreeGetIndexOfItem(fbt, inserted[i]), 0);
    }
    zfree(inserted);

    sds s1 = createString("k99");
    EXPECT_LT(fbtreeGetIndexOfItem(fbt, s1), 0);
    sdsfree(s1);
    sds s2 = createString("x00");
    EXPECT_LT(fbtreeGetIndexOfItem(fbt, s2), 0);
    sdsfree(s2);
}

TEST_F(FbtreeTest, MultilevelForwardIteration) {
    const int count = NODE_SIZE * 7 / 2;
    char buf[8];
    for (int i = 0; i < count; i++) {
        snprintf(buf, sizeof(buf), "k%03d", i);
        insert(buf);
    }
    expectValid();

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    for (int i = 0; i < count; i++) {
        snprintf(buf, sizeof(buf), "k%03d", i);
        ASSERT_NE(pos = fbtreeNext(&it), nullptr);
        EXPECT_EQ(memcmp(pos, buf, 5), 0);
    }
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);
}

TEST_F(FbtreeTest, MultilevelBackwardIteration) {
    const int count = NODE_SIZE * 7 / 2;
    char buf[8];
    for (int i = 0; i < count; i++) {
        snprintf(buf, sizeof(buf), "k%03d", i);
        insert(buf);
    }
    expectValid();

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    for (int i = count - 1; i >= 0; i--) {
        snprintf(buf, sizeof(buf), "k%03d", i);
        ASSERT_NE(pos = fbtreePrev(&it), nullptr);
        EXPECT_EQ(memcmp(pos, buf, 5), 0);
    }
    EXPECT_EQ(pos = fbtreePrev(&it), nullptr);
}

TEST_F(FbtreeTest, MultilevelMixedIteration) {
    const int total = NODE_SIZE * 7 / 2;
    char buf[8];
    for (int i = 0; i < total; i++) {
        snprintf(buf, sizeof(buf), "k%03d", i);
        insert(buf);
    }
    expectValid();
    EXPECT_EQ(fbtreeLength(fbt), (size_t)total);

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;

    for (int i = 0; i < 10; i++) {
        ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    }
    EXPECT_EQ(memcmp(pos, "k009", 5), 0);

    for (int i = 0; i < 5; i++) {
        ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    }
    EXPECT_EQ(memcmp(pos, "k005", 5), 0);

    int count = 1;
    const_sds last = pos;
    while ((pos = fbtreeNext(&it)) != nullptr) {
        last = pos;
        count++;
    }
    EXPECT_EQ(count, total - 5 + 1);
    snprintf(buf, sizeof(buf), "k%03d", total - 1);
    EXPECT_EQ(memcmp(last, buf, 5), 0);

    fbtreeResetIterator(&it);
}

TEST_F(FbtreeTest, MultilevelCrossLeafIteration) {
    char buf[8];
    for (int i = 0; i < 200; i++) {
        snprintf(buf, sizeof(buf), "k%03d", i);
        insert(buf);
    }
    expectValid();

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;

    const int boundary = NODE_SIZE;
    for (int i = 0; i < boundary - 5; i++) {
        ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    }

    for (int i = boundary - 5; i < boundary + 5; i++) {
        snprintf(buf, sizeof(buf), "k%03d", i);
        ASSERT_NE(pos = fbtreeNext(&it), nullptr);
        EXPECT_EQ(memcmp(pos, buf, 5), 0);
    }
}

/* ========== Inner Node Split Tests (3+ Level Trees) ========== */

TEST_F(FbtreeTest, InnerSplitSequential) {
    const int count = TEST_THREE_LEVEL_ITEMS;
    sds *inserted = (sds *)zmalloc(count * sizeof(sds));
    for (int i = 0; i < count; i++) {
        sds str = createBase26TestString("key_", "", i, 3);
        inserted[i] = fbtreeInsert(fbt, str);
    }
    expectValid();
    EXPECT_EQ(fbtreeLength(fbt), (size_t)count);

    for (int i = 0; i < count; i++) {
        EXPECT_GE(fbtreeGetIndexOfItem(fbt, inserted[i]), 0);
    }
    zfree(inserted);

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    for (int i = 0; i < count; i++) {
        sds expected = createBase26TestString("key_", "", i, 3);
        ASSERT_NE(pos = fbtreeNext(&it), nullptr);
        EXPECT_EQ(sdscmp(pos, expected), 0);
        sdsfree(expected);
    }
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);
}

TEST_F(FbtreeTest, InnerSplitReverse) {
    const int count = TEST_THREE_LEVEL_ITEMS;
    char buf[16];
    for (int i = count - 1; i >= 0; i--) {
        snprintf(buf, sizeof(buf), "key_%05d", i);
        insert(buf);
    }
    expectValid();
    EXPECT_EQ(fbtreeLength(fbt), (size_t)count);

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    for (int i = 0; i < count; i++) {
        snprintf(buf, sizeof(buf), "key_%05d", i);
        ASSERT_NE(pos = fbtreeNext(&it), nullptr);
        EXPECT_EQ(memcmp(pos, buf, strlen(buf) + 1), 0);
    }
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);

    fbtreeInitIterator(&it, fbt);
    for (int i = count - 1; i >= 0; i--) {
        snprintf(buf, sizeof(buf), "key_%05d", i);
        ASSERT_NE(pos = fbtreePrev(&it), nullptr);
        EXPECT_EQ(memcmp(pos, buf, strlen(buf) + 1), 0);
    }
    EXPECT_EQ(pos = fbtreePrev(&it), nullptr);
}

TEST_F(FbtreeTest, InnerSplitShuffled) {
    int *indices = (int *)zmalloc(5000 * sizeof(int));
    for (int i = 0; i < 5000; i++) indices[i] = i;
    for (int i = 4999; i > 0; i--) {
        int j = i % 1000;
        int temp = indices[i];
        indices[i] = indices[j];
        indices[j] = temp;
    }

    char buf[16];
    for (int i = 0; i < 5000; i++) {
        snprintf(buf, sizeof(buf), "rnd_%05d", indices[i]);
        insert(buf);
    }
    expectValid();
    EXPECT_EQ(fbtreeLength(fbt), 5000u);

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    for (int i = 0; i < 5000; i++) {
        snprintf(buf, sizeof(buf), "rnd_%05d", i);
        ASSERT_NE(pos = fbtreeNext(&it), nullptr);
        EXPECT_EQ(memcmp(pos, buf, strlen(buf) + 1), 0);
    }
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);

    zfree(indices);
}

/* ========== Deep Tree Tests (4+ Levels) ========== */

TEST_F(FbtreeTest, DeepTree4Levels) {
    const int count = NODE_SIZE * NODE_SIZE * NODE_SIZE + 10000;
    char buf[16];
    sds first_item = NULL, middle_item = NULL, last_item = NULL;
    for (int i = 0; i < count; i++) {
        snprintf(buf, sizeof(buf), "deep_%06d", i);
        sds inserted = insert(buf);
        if (i == 0)
            first_item = inserted;
        else if (i == count / 2)
            middle_item = inserted;
        else if (i == count - 1)
            last_item = inserted;
    }
    expectValid();
    EXPECT_EQ(fbtreeLength(fbt), (size_t)count);

    EXPECT_GE(fbtreeGetIndexOfItem(fbt, first_item), 0);
    EXPECT_GE(fbtreeGetIndexOfItem(fbt, middle_item), 0);
    EXPECT_GE(fbtreeGetIndexOfItem(fbt, last_item), 0);

    sds search_str = createString("deep_300000");
    EXPECT_LT(fbtreeGetIndexOfItem(fbt, search_str), 0);
    sdsfree(search_str);

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    for (int i = 0; i < count / 2; i++) {
        ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    }
    for (int i = count / 2; i < count / 2 + 100; i++) {
        snprintf(buf, sizeof(buf), "deep_%06d", i);
        ASSERT_NE(pos = fbtreeNext(&it), nullptr);
        EXPECT_EQ(memcmp(pos, buf, strlen(buf) + 1), 0);
    }
}

TEST_F(FbtreeTest, DeepTreeMixedInsertPatterns) {
    char buf[16];

    for (int i = 0; i < 10000; i++) {
        snprintf(buf, sizeof(buf), "mix_%06d", i * 3);
        insert(buf);
    }
    for (int i = 9999; i >= 0; i--) {
        snprintf(buf, sizeof(buf), "mix_%06d", i * 3 + 1);
        insert(buf);
    }

    int *indices = (int *)zmalloc(10000 * sizeof(int));
    for (int i = 0; i < 10000; i++) indices[i] = i * 3 + 2;
    for (int i = 9999; i > 0; i--) {
        int j = (i * 17) % (i + 1);
        int temp = indices[i];
        indices[i] = indices[j];
        indices[j] = temp;
    }
    for (int i = 0; i < 10000; i++) {
        snprintf(buf, sizeof(buf), "mix_%06d", indices[i]);
        insert(buf);
    }
    zfree(indices);
    expectValid();
    EXPECT_EQ(fbtreeLength(fbt), 30000u);

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    for (int i = 0; i < 30000; i++) {
        snprintf(buf, sizeof(buf), "mix_%06d", i);
        ASSERT_NE(pos = fbtreeNext(&it), nullptr);
        EXPECT_EQ(memcmp(pos, buf, strlen(buf) + 1), 0);
    }
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);

    fbtreeInitIterator(&it, fbt);
    for (int i = 0; i < 1000; i++) {
        ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    }
    for (int i = 0; i < 500; i++) {
        ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    }
    snprintf(buf, sizeof(buf), "mix_%06d", 500);
    EXPECT_EQ(memcmp(pos, buf, strlen(buf) + 1), 0);
}

/* ========== String Pattern Tests ========== */

TEST_F(FbtreeTest, VariedStringPatterns) {
    char buf[32];
    sds *inserted = (sds *)zmalloc(4000 * sizeof(sds));
    int idx = 0;

    for (int i = 0; i < 1000; i++) {
        snprintf(buf, sizeof(buf), "common_prefix_%04d_suffix", i);
        inserted[idx++] = insert(buf);
    }
    for (int i = 0; i < 1000; i++) {
        snprintf(buf, sizeof(buf), "prefix_%04d_common_suffix", i);
        inserted[idx++] = insert(buf);
    }
    for (int i = 0; i < 1000; i++) {
        snprintf(buf, sizeof(buf), "pal_%04d_%04d_lap", i, i);
        inserted[idx++] = insert(buf);
    }
    for (int i = 0; i < 1000; i++) {
        char c = 'a' + (i % 26);
        snprintf(buf, sizeof(buf), "repeat_%c%c%c%c_%04d", c, c, c, c, i);
        inserted[idx++] = insert(buf);
    }
    expectValid();
    EXPECT_EQ(fbtreeLength(fbt), 4000u);

    for (int i = 0; i < 4000; i++) {
        EXPECT_GE(fbtreeGetIndexOfItem(fbt, inserted[i]), 0);
    }
    zfree(inserted);

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    const_sds prev_pos = NULL;
    int count = 0;
    while ((pos = fbtreeNext(&it)) != nullptr) {
        if (prev_pos) {
            EXPECT_LE(sdscmp(prev_pos, pos), 0);
        }
        prev_pos = pos;
        count++;
    }
    EXPECT_EQ(count, 4000);
}

/* ========== Split Boundary Tests ========== */

TEST_F(FbtreeTest, SplitAtExactBoundary) {
    char buf[16];
    const int count = TEST_TWO_LEVEL_ITEMS;

    for (int i = 0; i < count; i++) {
        snprintf(buf, sizeof(buf), "bound_%05d", i);
        insert(buf);
    }

    snprintf(buf, sizeof(buf), "bound_%05d", count);
    sds boundary_item = insert(buf);
    expectValid();
    EXPECT_EQ(fbtreeLength(fbt), (size_t)(count + 1));
    EXPECT_GE(fbtreeGetIndexOfItem(fbt, boundary_item), 0);

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    for (int i = 0; i < count - 6; i++) {
        ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    }
    for (int i = count - 6; i <= count; i++) {
        snprintf(buf, sizeof(buf), "bound_%05d", i);
        ASSERT_NE(pos = fbtreeNext(&it), nullptr);
        EXPECT_EQ(memcmp(pos, buf, strlen(buf) + 1), 0);
    }
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);
}

TEST_F(FbtreeTest, AlternatingMinMaxInsert) {
    const int count = TEST_TWO_LEVEL_ITEMS;
    char buf[16];
    int min_val = 0, max_val = count - 1;
    sds *inserted = (sds *)zmalloc(count * sizeof(sds));

    while (min_val <= max_val) {
        snprintf(buf, sizeof(buf), "mid_%06d", min_val);
        inserted[min_val] = insert(buf);
        min_val++;
        if (min_val > max_val) break;
        snprintf(buf, sizeof(buf), "mid_%06d", max_val);
        inserted[max_val] = insert(buf);
        max_val--;
    }
    expectValid();
    EXPECT_EQ(fbtreeLength(fbt), (size_t)count);

    for (int i = 0; i < count; i++) {
        EXPECT_GE(fbtreeGetIndexOfItem(fbt, inserted[i]), 0);
    }
    zfree(inserted);

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    for (int i = 0; i < count; i++) {
        ASSERT_NE(pos = fbtreeNext(&it), nullptr);
        snprintf(buf, sizeof(buf), "mid_%06d", i);
        EXPECT_EQ(memcmp(pos, buf, strlen(buf) + 1), 0);
    }
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);

    fbtreeInitIterator(&it, fbt);
    for (int i = count - 1; i >= 0; i--) {
        ASSERT_NE(pos = fbtreePrev(&it), nullptr);
        snprintf(buf, sizeof(buf), "mid_%06d", i);
        EXPECT_EQ(memcmp(pos, buf, strlen(buf) + 1), 0);
    }
    EXPECT_EQ(pos = fbtreePrev(&it), nullptr);
}

TEST_F(FbtreeTest, SequentialMiddleInsert) {
    char buf[16];

    for (int i = 0; i < 1000; i++) {
        snprintf(buf, sizeof(buf), "seq_%06d", i);
        fbtreeInsert(fbt, createString(buf));
    }
    for (int i = 3000; i < 4000; i++) {
        snprintf(buf, sizeof(buf), "seq_%06d", i);
        fbtreeInsert(fbt, createString(buf));
    }
    expectValid();
    EXPECT_EQ(fbtreeLength(fbt), 2000u);

    for (int i = 1000; i < 2000; i++) {
        snprintf(buf, sizeof(buf), "seq_%06d", i);
        fbtreeInsert(fbt, createString(buf));
    }
    expectValid();

    for (int i = 2999; i >= 2000; i--) {
        snprintf(buf, sizeof(buf), "seq_%06d", i);
        fbtreeInsert(fbt, createString(buf));
    }
    expectValid();
    EXPECT_EQ(fbtreeLength(fbt), 4000u);

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    for (int i = 0; i < 4000; i++) {
        ASSERT_NE(pos = fbtreeNext(&it), nullptr);
        snprintf(buf, sizeof(buf), "seq_%06d", i);
        EXPECT_EQ(memcmp(pos, buf, strlen(buf) + 1), 0);
    }
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);
}

/* ========== Delete Tests ========== */

TEST_F(FbtreeTest, DeleteSingleItem) {
    sds inserted = insert("test");
    EXPECT_EQ(fbtreeLength(fbt), 1u);

    EXPECT_TRUE(fbtreeDelete(fbt, inserted));
    EXPECT_EQ(fbtreeLength(fbt), 0u);
    expectValid();
}

TEST_F(FbtreeTest, DeleteNonexistent) {
    sds inserted = insert("exists");

    sds other = createString("missing");
    EXPECT_FALSE(fbtreeDelete(fbt, other));
    sdsfree(other);

    EXPECT_GE(fbtreeGetIndexOfItem(fbt, inserted), 0);
}

TEST_F(FbtreeTest, DeleteFromEmpty) {
    sds dummy = createString("anything");
    EXPECT_FALSE(fbtreeDelete(fbt, dummy));
    sdsfree(dummy);
}

TEST_F(FbtreeTest, DeleteAllItems) {
    char buf[8];
    sds inserted[10];
    for (int i = 0; i < 10; i++) {
        snprintf(buf, sizeof(buf), "k%02d", i);
        inserted[i] = insert(buf);
    }
    EXPECT_EQ(fbtreeLength(fbt), 10u);

    for (int i = 0; i < 10; i++) {
        EXPECT_TRUE(fbtreeDelete(fbt, inserted[i]));
        EXPECT_EQ(fbtreeLength(fbt), 10u - i - 1u);
    }
    EXPECT_EQ(fbtreeLength(fbt), 0u);
    expectValid();

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);
    fbtreeInitIterator(&it, fbt);
    EXPECT_EQ(pos = fbtreePrev(&it), nullptr);
}

TEST_F(FbtreeTest, DeleteMiddleItem) {
    char buf[8];
    sds inserted[50];
    for (int i = 0; i < 50; i++) {
        snprintf(buf, sizeof(buf), "k%02d", i);
        inserted[i] = insert(buf);
    }

    EXPECT_TRUE(fbtreeDelete(fbt, inserted[25]));
    EXPECT_EQ(fbtreeLength(fbt), 49u);
    EXPECT_GE(fbtreeGetIndexOfItem(fbt, inserted[24]), 0);
    EXPECT_GE(fbtreeGetIndexOfItem(fbt, inserted[26]), 0);

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    int count = 0;
    while ((pos = fbtreeNext(&it)) != nullptr) count++;
    EXPECT_EQ(count, 49);
    expectValid();
}

TEST_F(FbtreeTest, DeleteMaxUpdatesAnchor) {
    char buf[16];
    sds inserted[200];
    for (int i = 0; i < 200; i++) {
        snprintf(buf, sizeof(buf), "key_%03d", i);
        inserted[i] = insert(buf);
    }
    expectValid();

    EXPECT_TRUE(fbtreeDelete(fbt, inserted[199]));
    EXPECT_EQ(fbtreeLength(fbt), 199u);
    expectValid();
    EXPECT_GE(fbtreeGetIndexOfItem(fbt, inserted[198]), 0);

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    int count = 0;
    while ((pos = fbtreePrev(&it)) != nullptr) count++;
    EXPECT_EQ(count, 199);
}

TEST_F(FbtreeTest, DeleteAllMultilevel) {
    char buf[16];
    const int count = NODE_SIZE * 3;
    sds *inserted = (sds *)zmalloc(count * sizeof(sds));
    for (int i = 0; i < count; i++) {
        snprintf(buf, sizeof(buf), "key_%03d", i);
        inserted[i] = fbtreeInsert(fbt, createString(buf));
    }
    expectValid();

    for (int i = 0; i < count; i++) {
        EXPECT_TRUE(fbtreeDelete(fbt, inserted[i]));
        expectValid();
    }
    EXPECT_EQ(fbtreeLength(fbt), 0u);

    zfree(inserted);
}

TEST_F(FbtreeTest, DeleteRootCollapse) {
    char buf[16];
    const int overflow = 10;
    const int count = NODE_SIZE + overflow;
    sds *inserted = (sds *)zmalloc(count * sizeof(sds));
    for (int i = 0; i < count; i++) {
        snprintf(buf, sizeof(buf), "key_%03d", i);
        inserted[i] = fbtreeInsert(fbt, createString(buf));
    }
    expectValid();

    for (int i = 0; i < NODE_SIZE; i++) {
        EXPECT_TRUE(fbtreeDelete(fbt, inserted[i]));
    }
    expectValid();
    EXPECT_EQ(fbtreeLength(fbt), (size_t)overflow);

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    int remaining = 0;
    while ((pos = fbtreeNext(&it)) != nullptr) remaining++;
    EXPECT_EQ(remaining, overflow);

    zfree(inserted);
}

TEST_F(FbtreeTest, DeleteLeftmostLeafUpdatesCache) {
    char buf[16];
    const int count = NODE_SIZE * 3;
    sds *inserted = (sds *)zmalloc(count * sizeof(sds));
    for (int i = 0; i < count; i++) {
        snprintf(buf, sizeof(buf), "key_%03d", i);
        inserted[i] = fbtreeInsert(fbt, createString(buf));
    }

    for (int i = 0; i < NODE_SIZE; i++) {
        EXPECT_TRUE(fbtreeDelete(fbt, inserted[i]));
    }
    expectValid();

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    snprintf(buf, sizeof(buf), "key_%03d", NODE_SIZE);
    EXPECT_EQ(memcmp(pos, buf, strlen(buf) + 1), 0);

    zfree(inserted);
}

TEST_F(FbtreeTest, DeleteRightmostLeafUpdatesCache) {
    char buf[16];
    const int count = NODE_SIZE * 3;
    sds *inserted = (sds *)zmalloc(count * sizeof(sds));
    for (int i = 0; i < count; i++) {
        snprintf(buf, sizeof(buf), "key_%03d", i);
        inserted[i] = fbtreeInsert(fbt, createString(buf));
    }

    for (int i = count - 1; i >= count - NODE_SIZE; i--) {
        EXPECT_TRUE(fbtreeDelete(fbt, inserted[i]));
    }
    expectValid();

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    snprintf(buf, sizeof(buf), "key_%03d", count - NODE_SIZE - 1);
    EXPECT_EQ(memcmp(pos, buf, strlen(buf) + 1), 0);

    zfree(inserted);
}

/* Delete in reverse order - stresses different anchor-update paths than forward delete. */
TEST_F(FbtreeTest, DeleteReverseOrder) {
    char buf[16];
    const int count = NODE_SIZE * 3;
    sds *inserted = (sds *)zmalloc(count * sizeof(sds));
    for (int i = 0; i < count; i++) {
        snprintf(buf, sizeof(buf), "key_%03d", i);
        inserted[i] = fbtreeInsert(fbt, createString(buf));
    }
    expectValid();

    /* Delete from highest to lowest */
    for (int i = count - 1; i >= 0; i--) {
        EXPECT_TRUE(fbtreeDelete(fbt, inserted[i]));
        expectValid();
    }
    EXPECT_EQ(fbtreeLength(fbt), 0u);

    zfree(inserted);
}

/* Interleaved insert and delete - exercises tree after structural changes from deletion. */
TEST_F(FbtreeTest, InterleavedInsertDelete) {
    char buf[16];
    const int batch = 100;
    sds *inserted = (sds *)zmalloc(batch * sizeof(sds));

    /* Insert first batch */
    for (int i = 0; i < batch; i++) {
        snprintf(buf, sizeof(buf), "key_%03d", i);
        inserted[i] = fbtreeInsert(fbt, createString(buf));
    }
    expectValid();

    /* Delete even-indexed items */
    for (int i = 0; i < batch; i += 2) {
        EXPECT_TRUE(fbtreeDelete(fbt, inserted[i]));
    }
    EXPECT_EQ(fbtreeLength(fbt), 50u);
    expectValid();

    /* Insert new items into the gaps */
    sds *new_inserted = (sds *)zmalloc(batch * sizeof(sds));
    for (int i = 0; i < batch; i++) {
        snprintf(buf, sizeof(buf), "new_%03d", i);
        new_inserted[i] = fbtreeInsert(fbt, createString(buf));
    }
    EXPECT_EQ(fbtreeLength(fbt), 150u);
    expectValid();

    /* Verify all remaining items are findable */
    for (int i = 1; i < batch; i += 2) {
        EXPECT_GE(fbtreeGetIndexOfItem(fbt, inserted[i]), 0);
    }
    for (int i = 0; i < batch; i++) {
        EXPECT_GE(fbtreeGetIndexOfItem(fbt, new_inserted[i]), 0);
    }

    /* Verify sorted iteration */
    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    const_sds prev_pos = nullptr;
    int count = 0;
    while ((pos = fbtreeNext(&it)) != nullptr) {
        if (prev_pos) {
            EXPECT_LT(sdscmp(prev_pos, pos), 0);
        }
        prev_pos = pos;
        count++;
    }
    EXPECT_EQ(count, 150);

    zfree(inserted);
    zfree(new_inserted);
}

/* ========== Rank Tests ========== */

TEST_F(FbtreeTest, RankSingleLeaf) {
    const char *items[] = {"cherry", "apple", "banana", "date"};
    for (auto s : items) insert(s);

    /* Sorted order: apple(0), banana(1), cherry(2), date(3) */
    const_sds result = fbtreeGetAtRank(fbt, 0);
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(memcmp(result, "apple", 6), 0);

    result = fbtreeGetAtRank(fbt, 1);
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(memcmp(result, "banana", 7), 0);

    result = fbtreeGetAtRank(fbt, 2);
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(memcmp(result, "cherry", 7), 0);

    result = fbtreeGetAtRank(fbt, 3);
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(memcmp(result, "date", 5), 0);

    EXPECT_EQ(fbtreeGetAtRank(fbt, 4), nullptr);
}

TEST_F(FbtreeTest, RankMultilevel) {
    char buf[16];
    for (int i = 0; i < 200; i++) {
        snprintf(buf, sizeof(buf), "key_%03d", i);
        insert(buf);
    }
    expectValid();

    EXPECT_EQ(memcmp(fbtreeGetAtRank(fbt, 0), "key_000", 8), 0);
    EXPECT_EQ(memcmp(fbtreeGetAtRank(fbt, 50), "key_050", 8), 0);
    EXPECT_EQ(memcmp(fbtreeGetAtRank(fbt, 100), "key_100", 8), 0);
    EXPECT_EQ(memcmp(fbtreeGetAtRank(fbt, 199), "key_199", 8), 0);
    EXPECT_EQ(fbtreeGetAtRank(fbt, 200), nullptr);
}

TEST_F(FbtreeTest, RankAfterDelete) {
    char buf[16];
    sds inserted[100];
    for (int i = 0; i < 100; i++) {
        snprintf(buf, sizeof(buf), "key_%03d", i);
        inserted[i] = insert(buf);
    }

    EXPECT_TRUE(fbtreeDelete(fbt, inserted[50]));

    const_sds result = fbtreeGetAtRank(fbt, 50);
    EXPECT_EQ(memcmp(result, "key_051", 8), 0);
    result = fbtreeGetAtRank(fbt, 49);
    EXPECT_EQ(memcmp(result, "key_049", 8), 0);
}

TEST_F(FbtreeTest, GetRankOfItem) {
    char buf[16];
    sds inserted[100];
    for (int i = 0; i < 100; i++) {
        snprintf(buf, sizeof(buf), "key_%03d", i);
        inserted[i] = insert(buf);
    }

    EXPECT_EQ(fbtreeGetIndexOfItem(fbt, inserted[0]), 0);
    EXPECT_EQ(fbtreeGetIndexOfItem(fbt, inserted[50]), 50);
    EXPECT_EQ(fbtreeGetIndexOfItem(fbt, inserted[99]), 99);

    sds search = createString("key_100");
    EXPECT_EQ(fbtreeGetIndexOfItem(fbt, search), -1);
    sdsfree(search);
}

TEST_F(FbtreeTest, GetAtRankEmptyTree) {
    EXPECT_EQ(fbtreeGetAtRank(fbt, 0), nullptr);
    EXPECT_EQ(fbtreeGetAtRank(fbt, 1), nullptr);
}

TEST_F(FbtreeTest, SeekToRank) {
    char buf[16];
    for (int i = 0; i < 100; i++) {
        snprintf(buf, sizeof(buf), "key_%03d", i);
        insert(buf);
    }

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;

    fbtreeSeekToRank(&it, 50);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "key_050", 8), 0);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "key_051", 8), 0);

    fbtreeSeekToRank(&it, 0);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "key_000", 8), 0);

    fbtreeSeekToRank(&it, 99);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "key_099", 8), 0);
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);
}

/* SeekToRank then iterate backward. */
TEST_F(FbtreeTest, SeekToRankThenPrev) {
    char buf[16];
    for (int i = 0; i < 200; i++) {
        snprintf(buf, sizeof(buf), "key_%03d", i);
        insert(buf);
    }

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;

    /* Seek to rank 100, then iterate backward */
    fbtreeSeekToRank(&it, 100);
    ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "key_099", 8), 0);
    ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "key_098", 8), 0);

    /* Seek to rank 0, prev should fail (nothing before first element) */
    fbtreeSeekToRank(&it, 0);
    /* Next returns rank 0 */
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "key_000", 8), 0);
}

/* SeekToRank out of bounds. */
TEST_F(FbtreeTest, SeekToRankOutOfBounds) {
    char buf[16];
    for (int i = 0; i < 10; i++) {
        snprintf(buf, sizeof(buf), "key_%03d", i);
        insert(buf);
    }

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;

    /* Seek past end */
    fbtreeSeekToRank(&it, 100);
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);

    /* Prev recovers from past-end (single-leaf tree) */
    fbtreeSeekToRank(&it, 100);
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);
    ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "key_009", 8), 0);

    /* Seek to exact length (one past last valid rank) */
    fbtreeSeekToRank(&it, 10);
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);
    ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "key_009", 8), 0);

    /* Seek to last valid rank */
    fbtreeSeekToRank(&it, 9);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "key_009", 8), 0);
}

TEST_F(FbtreeTest, SeekToRankOutOfBoundsMultilevel) {
    const int count = NODE_SIZE * 3;
    char buf[16];
    for (int i = 0; i < count; i++) {
        snprintf(buf, sizeof(buf), "key_%05d", i);
        insert(buf);
    }

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;

    /* Seek past end */
    fbtreeSeekToRank(&it, count + 100);
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);

    /* Prev recovers from past-end */
    ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    snprintf(buf, sizeof(buf), "key_%05d", count - 1);
    EXPECT_EQ(memcmp(pos, buf, strlen(buf)), 0);

    /* Seek to exact length */
    fbtreeSeekToRank(&it, count);
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);
}

TEST_F(FbtreeTest, SeekToRankEmptyTree) {
    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;

    fbtreeSeekToRank(&it, 0);
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);
}

TEST_F(FbtreeTest, RankDeepTree) {
    const int count = TEST_THREE_LEVEL_ITEMS;
    char buf[16];
    sds *inserted = (sds *)zmalloc(count * sizeof(sds));
    for (int i = 0; i < count; i++) {
        snprintf(buf, sizeof(buf), "key_%05d", i);
        inserted[i] = insert(buf);
    }
    expectValid();

    EXPECT_EQ(memcmp(fbtreeGetAtRank(fbt, 0), "key_00000", 10), 0);

    snprintf(buf, sizeof(buf), "key_%05d", count - 1);
    EXPECT_EQ(memcmp(fbtreeGetAtRank(fbt, count - 1), buf, 10), 0);

    for (int i = 0; i < count; i += count / 10) {
        EXPECT_EQ(fbtreeGetAtRank(fbt, i), inserted[i]);
    }
    for (int i = 0; i < count; i += count / 10) {
        EXPECT_EQ(fbtreeGetIndexOfItem(fbt, inserted[i]), i);
    }
    zfree(inserted);
}

/* ========== fbtreeSeekToScore Tests ========== */

TEST_F(FbtreeTest, SeekToScoreExact) {
    fbtreeInsert(fbt, createString("AAAAAAAAelem_0"));
    fbtreeInsert(fbt, createString("BBBBBBBBelem_1"));
    fbtreeInsert(fbt, createString("CCCCCCCCelem_2"));

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    fbtreeSeekToScore("BBBBBBBB", &it);

    const_sds pos;
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "BBBBBBBB", 8), 0);
}

TEST_F(FbtreeTest, SeekToScoreBetween) {
    fbtreeInsert(fbt, createString("AAAAAAAAelem_0"));
    fbtreeInsert(fbt, createString("CCCCCCCCelem_1"));

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    fbtreeSeekToScore("BBBBBBBB", &it);

    const_sds pos;
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "CCCCCCCC", 8), 0);
}

TEST_F(FbtreeTest, SeekToScorePastEnd) {
    fbtreeInsert(fbt, createString("AAAAAAAAelem"));

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    fbtreeSeekToScore("ZZZZZZZZ", &it);

    const_sds pos;
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);
}

TEST_F(FbtreeTest, SeekToScorePastEndThenPrev) {
    fbtreeInsert(fbt, createString("AAAAAAAAelem_0"));
    fbtreeInsert(fbt, createString("BBBBBBBBelem_1"));
    fbtreeInsert(fbt, createString("CCCCCCCCelem_2"));

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    fbtreeSeekToScore("ZZZZZZZZ", &it);

    const_sds pos;
    ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "CCCCCCCC", 8), 0);
    ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "BBBBBBBB", 8), 0);
    ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "AAAAAAAA", 8), 0);
    EXPECT_EQ(pos = fbtreePrev(&it), nullptr);

    /* Forward from past-end — Next fails, but Prev can be used */
    fbtreeInitIterator(&it, fbt);
    fbtreeSeekToScore("ZZZZZZZZ", &it);
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);
    ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "CCCCCCCC", 8), 0);
}

TEST_F(FbtreeTest, SeekToScoreBeforeStartThenNext) {
    fbtreeInsert(fbt, createString("MMMMMMMMelem_0"));
    fbtreeInsert(fbt, createString("NNNNNNNNelem_1"));
    fbtreeInsert(fbt, createString("OOOOOOOOelem_2"));

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    fbtreeSeekToScore("AAAAAAAA", &it);

    const_sds pos;
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "MMMMMMMM", 8), 0);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "NNNNNNNN", 8), 0);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "OOOOOOOO", 8), 0);
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);

    /* Backward from before-start — Prev fails, but Next can be used */
    fbtreeInitIterator(&it, fbt);
    fbtreeSeekToScore("AAAAAAAA", &it);
    EXPECT_EQ(pos = fbtreePrev(&it), nullptr);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "MMMMMMMM", 8), 0);
}

TEST_F(FbtreeTest, SeekToScoreBeforeStart) {
    fbtreeInsert(fbt, createString("MMMMMMMMelem"));

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    fbtreeSeekToScore("AAAAAAAA", &it);

    const_sds pos;
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "MMMMMMMM", 8), 0);
}

TEST_F(FbtreeTest, SeekToScoreEmpty) {
    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    fbtreeSeekToScore("AAAAAAAA", &it);

    const_sds pos;
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);
}

/* ========== Seek-then-reverse boundary state transitions ==========
 * A seek that lands on the first element leaves the iterator in BEFORE_START;
 * fbtreeNext() must clear that state so a following fbtreePrev() returns the
 * element rather than early-returning NULL. Symmetric for PAST_END with
 * Prev-then-Next. These cover the ZREVRANGEBYLEX-of-the-smallest-element bug. */

TEST_F(FbtreeTest, SeekToScoreRank0NextThenPrev) {
    fbtreeInsert(fbt, createString("AAAAAAAAelem_0"));
    fbtreeInsert(fbt, createString("BBBBBBBBelem_1"));
    fbtreeInsert(fbt, createString("CCCCCCCCelem_2"));

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    fbtreeSeekToScore("AAAAAAAA", &it); /* exact rank-0 element -> BEFORE_START */

    const_sds pos;
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "AAAAAAAA", 8), 0);
    /* Next consumed rank 0; Prev must return it, not NULL. */
    ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "AAAAAAAA", 8), 0);
    /* Now genuinely before the start. */
    EXPECT_EQ(pos = fbtreePrev(&it), nullptr);
}

TEST_F(FbtreeTest, SeekToScoreBelowAllNextThenPrev) {
    fbtreeInsert(fbt, createString("MMMMMMMMelem_0"));
    fbtreeInsert(fbt, createString("NNNNNNNNelem_1"));

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    fbtreeSeekToScore("AAAAAAAA", &it); /* below all -> rank 0 / BEFORE_START */

    const_sds pos;
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "MMMMMMMM", 8), 0);
    ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "MMMMMMMM", 8), 0);
    EXPECT_EQ(pos = fbtreePrev(&it), nullptr);
}

TEST_F(FbtreeTest, SeekToScoreSingleElementRank0Reverse) {
    fbtreeInsert(fbt, createString("KKKKKKKKonly"));

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    fbtreeSeekToScore("KKKKKKKK", &it); /* sole element, rank 0 */

    const_sds pos;
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "KKKKKKKK", 8), 0);
    /* The reported ZREVRANGEBYLEX-of-smallest bug: Prev must return it. */
    ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "KKKKKKKK", 8), 0);
    EXPECT_EQ(pos = fbtreePrev(&it), nullptr);
}

TEST_F(FbtreeTest, SeekToScorePastEndPrevThenNext) {
    fbtreeInsert(fbt, createString("AAAAAAAAelem_0"));
    fbtreeInsert(fbt, createString("BBBBBBBBelem_1"));
    fbtreeInsert(fbt, createString("CCCCCCCCelem_2"));

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    fbtreeSeekToScore("ZZZZZZZZ", &it); /* past end -> PAST_END */

    const_sds pos;
    ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "CCCCCCCC", 8), 0);
    /* Prev consumed the last element; Next must return it, not NULL. */
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "CCCCCCCC", 8), 0);
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);
}

TEST_F(FbtreeTest, SeekToValueRank0NextThenPrev) {
    /* Value-level analog of the ZREVRANGEBYLEX rank-0 bug (same score prefix,
     * distinct elements; seek to the exact smallest packed value). */
    sds a = createString("AAAAAAAAaaa");
    fbtreeInsert(fbt, a);
    fbtreeInsert(fbt, createString("AAAAAAAAbbb"));

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    fbtreeSeekToValue(a, &it); /* exact rank-0 value */

    const_sds pos;
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(sdscmp(pos, a), 0);
    ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    EXPECT_EQ(sdscmp(pos, a), 0);
    EXPECT_EQ(pos = fbtreePrev(&it), nullptr);
}

/* Seek to exact score match then prev - verifies prev returns element before the match. */
TEST_F(FbtreeTest, SeekToScoreExactThenPrev) {
    fbtreeInsert(fbt, createString("AAAAAAAAelem_0"));
    fbtreeInsert(fbt, createString("BBBBBBBBelem_1"));
    fbtreeInsert(fbt, createString("CCCCCCCCelem_2"));

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    fbtreeSeekToScore("BBBBBBBB", &it);

    const_sds pos;
    ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "AAAAAAAA", 8), 0);
}

/* Seek to score on single-element tree. */
TEST_F(FbtreeTest, SeekToScoreSingleElement) {
    fbtreeInsert(fbt, createString("MMMMMMMMonly"));

    fbtreeIterator it;
    const_sds pos;

    /* Exact match */
    fbtreeInitIterator(&it, fbt);
    fbtreeSeekToScore("MMMMMMMM", &it);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "MMMMMMMM", 8), 0);

    /* Before */
    fbtreeInitIterator(&it, fbt);
    fbtreeSeekToScore("AAAAAAAA", &it);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "MMMMMMMM", 8), 0);

    /* After */
    fbtreeInitIterator(&it, fbt);
    fbtreeSeekToScore("ZZZZZZZZ", &it);
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);
}

TEST_F(FbtreeTest, SeekToScoreDeepTree) {
    const int count = TEST_THREE_LEVEL_ITEMS;
    char buf[24];
    for (int i = 0; i < count; i++) {
        snprintf(buf, sizeof(buf), "%08d_elem_%05d", i, i);
        fbtreeInsert(fbt, createString(buf));
    }
    expectValid();

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;

    snprintf(buf, sizeof(buf), "%08d", count / 2);
    fbtreeSeekToScore(buf, &it);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, buf, 8), 0);

    snprintf(buf, sizeof(buf), "%08d", count - 10);
    fbtreeSeekToScore(buf, &it);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, buf, 8), 0);
}

TEST_F(FbtreeTest, SeekToScoreIterate) {
    fbtreeInsert(fbt, createString("AAAAAAAAelem_0"));
    fbtreeInsert(fbt, createString("BBBBBBBBelem_0"));
    fbtreeInsert(fbt, createString("BBBBBBBBelem_1"));
    fbtreeInsert(fbt, createString("BBBBBBBBelem_2"));
    fbtreeInsert(fbt, createString("BBBBBBBBelem_3"));
    fbtreeInsert(fbt, createString("BBBBBBBBelem_4"));
    fbtreeInsert(fbt, createString("CCCCCCCCelem_0"));

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    fbtreeSeekToScore("BBBBBBBB", &it);

    const_sds pos;
    int count = 0;
    while (((pos = fbtreeNext(&it)) != nullptr) && memcmp(pos, "BBBBBBBB", 8) == 0) {
        count++;
    }
    EXPECT_EQ(count, 5);
}

/* Seek to score with duplicate scores - verify boundary positioning. */
TEST_F(FbtreeTest, SeekToScoreDuplicateScores) {
    /* Insert multiple elements with same 8-byte score prefix */
    fbtreeInsert(fbt, createString("AAAAAAAAfirst"));
    fbtreeInsert(fbt, createString("BBBBBBBBa_elem"));
    fbtreeInsert(fbt, createString("BBBBBBBBb_elem"));
    fbtreeInsert(fbt, createString("BBBBBBBBc_elem"));
    fbtreeInsert(fbt, createString("CCCCCCCClast"));

    fbtreeIterator it;
    const_sds pos;

    /* Seek to "BBBBBBBB" - should land at first B element */
    fbtreeInitIterator(&it, fbt);
    fbtreeSeekToScore("BBBBBBBB", &it);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "BBBBBBBBa_elem", 15), 0);

    /* Prev from that position should return the A element */
    fbtreeInitIterator(&it, fbt);
    fbtreeSeekToScore("BBBBBBBB", &it);
    ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "AAAAAAAA", 8), 0);
}

/* ========== Inner Node Binary Search Tests ========== */

TEST_F(FbtreeTest, InnerBsearchIdenticalFeatureBytes) {
    sds outlier = fbtreeInsert(fbt, createString("A_outlier"));

    const int count = NODE_SIZE + 10;
    sds *inserted = (sds *)zmalloc(count * sizeof(sds));
    char buf[16];
    for (int i = 0; i < count; i++) {
        snprintf(buf, sizeof(buf), "XXXX_%05d", i);
        inserted[i] = fbtreeInsert(fbt, createString(buf));
    }
    expectValid();
    EXPECT_EQ(fbtreeLength(fbt), (size_t)(count + 1));

    for (int i = 0; i < count; i++) {
        EXPECT_EQ(fbtreeGetIndexOfItem(fbt, inserted[i]), i + 1);
    }
    EXPECT_EQ(fbtreeGetIndexOfItem(fbt, outlier), 0);

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "A_outlier", 10), 0);
    for (int i = 0; i < count; i++) {
        snprintf(buf, sizeof(buf), "XXXX_%05d", i);
        ASSERT_NE(pos = fbtreeNext(&it), nullptr);
        EXPECT_EQ(memcmp(pos, buf, strlen(buf) + 1), 0);
    }
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);

    zfree(inserted);
}

/* ========== Long Prefix Tests ========== */

TEST_F(FbtreeTest, LongPrefixBasic) {
    const size_t prefix_len = EMBED_PREFIX_LEN + 6;
    const int count = TEST_TWO_LEVEL_ITEMS;
    sds *inserted = (sds *)zmalloc(count * sizeof(sds));
    char suffix[8];

    for (int i = 0; i < count; i++) {
        snprintf(suffix, sizeof(suffix), "s%05d", i);
        inserted[i] = fbtreeInsert(fbt, createPrefixString("X", prefix_len, suffix));
    }
    EXPECT_EQ(fbtreeLength(fbt), (size_t)count);
    expectValid();

    for (int i = 0; i < count; i++) {
        EXPECT_EQ(fbtreeGetIndexOfItem(fbt, inserted[i]), i);
    }

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    for (int i = 0; i < count; i++) {
        snprintf(suffix, sizeof(suffix), "s%05d", i);
        ASSERT_NE(pos = fbtreeNext(&it), nullptr);
        EXPECT_EQ(memcmp(pos + prefix_len, suffix, 6), 0);
    }
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);

    zfree(inserted);
}

TEST_F(FbtreeTest, VeryLongPrefix) {
    const size_t prefix_len = EMBED_PREFIX_LEN * 10;
    const int count = NODE_SIZE + 10;
    sds *inserted = (sds *)zmalloc(count * sizeof(sds));
    char suffix[8];

    for (int i = 0; i < count; i++) {
        snprintf(suffix, sizeof(suffix), "s%03d", i);
        inserted[i] = fbtreeInsert(fbt, createPrefixString("P", prefix_len, suffix));
    }
    EXPECT_EQ(fbtreeLength(fbt), (size_t)count);
    expectValid();

    for (int i = 0; i < count; i++) {
        EXPECT_EQ(fbtreeGetIndexOfItem(fbt, inserted[i]), i);
    }

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    for (int i = 0; i < count; i++) {
        snprintf(suffix, sizeof(suffix), "s%03d", i);
        ASSERT_NE(pos = fbtreeNext(&it), nullptr);
        EXPECT_EQ(memcmp(pos + prefix_len, suffix, 5), 0);
    }
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);

    zfree(inserted);
}

TEST_F(FbtreeTest, LongPrefixMultilevel) {
    const size_t prefix_len = EMBED_PREFIX_LEN + 14;
    const int count = TEST_THREE_LEVEL_ITEMS;
    char suffix[16];

    for (int i = 0; i < count; i++) {
        snprintf(suffix, sizeof(suffix), "item_%05d", i);
        fbtreeInsert(fbt, createPrefixString("L", prefix_len, suffix));
    }
    EXPECT_EQ(fbtreeLength(fbt), (size_t)count);
    expectValid();

    const_sds first = fbtreeGetAtRank(fbt, 0);
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(memcmp(first + prefix_len, "item_00000", 11), 0);

    const_sds last = fbtreeGetAtRank(fbt, count - 1);
    snprintf(suffix, sizeof(suffix), "item_%05d", count - 1);
    ASSERT_NE(last, nullptr);
    EXPECT_EQ(memcmp(last + prefix_len, suffix, 11), 0);
}

TEST_F(FbtreeTest, LongPrefixDelete) {
    const size_t prefix_len = EMBED_PREFIX_LEN + 4;
    const int count = NODE_SIZE * 2;
    sds *inserted = (sds *)zmalloc(count * sizeof(sds));
    char suffix[8];

    for (int i = 0; i < count; i++) {
        snprintf(suffix, sizeof(suffix), "d%03d", i);
        inserted[i] = fbtreeInsert(fbt, createPrefixString("D", prefix_len, suffix));
    }
    expectValid();

    for (int i = 0; i < count; i += 2) {
        EXPECT_TRUE(fbtreeDelete(fbt, inserted[i]));
    }
    EXPECT_EQ(fbtreeLength(fbt), (size_t)(count / 2));
    expectValid();

    for (int i = 1; i < count; i += 2) {
        EXPECT_GE(fbtreeGetIndexOfItem(fbt, inserted[i]), 0);
    }

    zfree(inserted);
}

/* Empty a multilevel tree with a spilled root prefix, each way a tree can be
 * emptied, under the fixture's memory check. None of them reaches the
 * emptied-inner-root branch of fbtreePostDeleteCleanup. */
TEST_F(FbtreeTest, LongPrefixDeleteAll) {
    const size_t prefix_len = EMBED_PREFIX_LEN + 8;
    const int count = NODE_SIZE * 3;

    /* Single deletes in both directions: the root collapses onto its
     * surviving child before it can empty. */
    std::vector<sds> inserted = buildLongPrefixTree(count, prefix_len);
    for (int i = 0; i < count; i++) EXPECT_TRUE(fbtreeDelete(fbt, inserted[i]));
    expectEmpty();

    inserted = buildLongPrefixTree(count, prefix_len);
    for (int i = count - 1; i >= 0; i--) EXPECT_TRUE(fbtreeDelete(fbt, inserted[i]));
    expectEmpty();

    /* A range covering everything takes the delete-all path. */
    inserted = buildLongPrefixTree(count, prefix_len);
    EXPECT_EQ(fbtreeDeleteRangeByRank(fbt, 0, count - 1, NULL, NULL), (unsigned long)count);
    expectEmpty();
}

TEST_F(FbtreeTest, LongPrefixBoundary) {
    const int count = NODE_SIZE + 10;
    char suffix[8];

    /* Case 1: prefix exactly at EMBED_PREFIX_LEN (embedded storage) */
    {
        /* Use a separate tree for this sub-case */
        fbtreeIndex *fbt1 = fbtreeCreate();
        sds *inserted = (sds *)zmalloc(count * sizeof(sds));
        for (int i = 0; i < count; i++) {
            snprintf(suffix, sizeof(suffix), "%c%04d", 'a' + (i % 26), i);
            inserted[i] = fbtreeInsert(fbt1, createPrefixString("X", EMBED_PREFIX_LEN, suffix));
        }
        EXPECT_TRUE(fbtreeDebugValidate(fbt1, false, NULL, 0));
        for (int i = 0; i < count; i++)
            EXPECT_GE(fbtreeGetIndexOfItem(fbt1, inserted[i]), 0);
        zfree(inserted);
        fbtreeFree(fbt1);
    }

    /* Case 2: prefix at EMBED_PREFIX_LEN+1 (long prefix storage) */
    {
        fbtreeIndex *fbt2 = fbtreeCreate();
        sds *inserted = (sds *)zmalloc(count * sizeof(sds));
        for (int i = 0; i < count; i++) {
            snprintf(suffix, sizeof(suffix), "%c%04d", 'a' + (i % 26), i);
            inserted[i] = fbtreeInsert(fbt2, createPrefixString("X", EMBED_PREFIX_LEN + 1, suffix));
        }
        EXPECT_TRUE(fbtreeDebugValidate(fbt2, false, NULL, 0));
        for (int i = 0; i < count; i++)
            EXPECT_GE(fbtreeGetIndexOfItem(fbt2, inserted[i]), 0);
        zfree(inserted);
        fbtreeFree(fbt2);
    }
}

TEST_F(FbtreeTest, LongPrefixShrinkToShort) {
    const size_t long_prefix = EMBED_PREFIX_LEN + 14;
    const int count = NODE_SIZE + 10;
    sds *inserted = (sds *)zmalloc(count * sizeof(sds));
    char suffix[8];

    for (int i = 0; i < count; i++) {
        snprintf(suffix, sizeof(suffix), "s%03d", i);
        inserted[i] = fbtreeInsert(fbt, createPrefixString("A", long_prefix, suffix));
    }
    expectValid();

    sds outlier = fbtreeInsert(fbt, createPrefixString("B", long_prefix, "zzz"));
    expectValid();

    for (int i = 0; i < count; i++) {
        EXPECT_GE(fbtreeGetIndexOfItem(fbt, inserted[i]), 0);
    }
    EXPECT_GE(fbtreeGetIndexOfItem(fbt, outlier), 0);

    EXPECT_TRUE(fbtreeDelete(fbt, outlier));
    expectValid();

    for (int i = 0; i < count; i++) {
        EXPECT_GE(fbtreeGetIndexOfItem(fbt, inserted[i]), 0);
    }

    zfree(inserted);
}

TEST_F(FbtreeTest, LongPrefixRealloc) {
    const size_t long_prefix = EMBED_PREFIX_LEN * 2;
    const int count = NODE_SIZE + 10;
    sds *inserted = (sds *)zmalloc(count * sizeof(sds));
    char suffix[8];

    for (int i = 0; i < count; i++) {
        snprintf(suffix, sizeof(suffix), "s%03d", i);
        inserted[i] = fbtreeInsert(fbt, createPrefixString("X", long_prefix, suffix));
    }
    expectValid();

    const size_t mid_prefix = EMBED_PREFIX_LEN + 4;
    sds s_mid = sdsnewlen(NULL, mid_prefix + 5);
    memset(s_mid, 'X', mid_prefix);
    memcpy(s_mid + mid_prefix, "Ymid", 5);
    sds item_mid = fbtreeInsert(fbt, s_mid);
    expectValid();

    const size_t longer_prefix = EMBED_PREFIX_LEN + 14;
    sds s_longer = sdsnewlen(NULL, longer_prefix + 5);
    memset(s_longer, 'X', longer_prefix);
    memcpy(s_longer + longer_prefix, "Zlng", 5);
    sds item_longer = fbtreeInsert(fbt, s_longer);
    expectValid();

    for (int i = 0; i < count; i++) {
        EXPECT_GE(fbtreeGetIndexOfItem(fbt, inserted[i]), 0);
    }
    EXPECT_GE(fbtreeGetIndexOfItem(fbt, item_mid), 0);
    EXPECT_GE(fbtreeGetIndexOfItem(fbt, item_longer), 0);

    EXPECT_TRUE(fbtreeDelete(fbt, item_mid));
    EXPECT_TRUE(fbtreeDelete(fbt, item_longer));
    expectValid();

    for (int i = 0; i < count; i++) {
        EXPECT_GE(fbtreeGetIndexOfItem(fbt, inserted[i]), 0);
    }

    zfree(inserted);
}

/* ========== Pop Min/Max Tests ========== */

TEST_F(FbtreeTest, PopMinSingle) {
    insert("only");
    EXPECT_EQ(fbtreeLength(fbt), 1u);

    sds popped = fbtreePopMin(fbt);
    ASSERT_NE(popped, nullptr);
    EXPECT_EQ(memcmp(popped, "only", 5), 0);
    EXPECT_EQ(fbtreeLength(fbt), 0u);
    expectValid();
    sdsfree(popped);

    EXPECT_EQ(fbtreePopMin(fbt), nullptr);
}

TEST_F(FbtreeTest, PopMaxSingle) {
    insert("only");
    EXPECT_EQ(fbtreeLength(fbt), 1u);

    sds popped = fbtreePopMax(fbt);
    ASSERT_NE(popped, nullptr);
    EXPECT_EQ(memcmp(popped, "only", 5), 0);
    EXPECT_EQ(fbtreeLength(fbt), 0u);
    expectValid();
    sdsfree(popped);

    EXPECT_EQ(fbtreePopMax(fbt), nullptr);
}

TEST_F(FbtreeTest, PopMinMultiple) {
    const char *items[] = {"cherry", "apple", "banana", "date"};
    for (auto s : items) fbtreeInsert(fbt, createString(s));

    const char *expected[] = {"apple", "banana", "cherry", "date"};
    size_t expected_lens[] = {6, 7, 7, 5};
    for (int i = 0; i < 4; i++) {
        sds popped = fbtreePopMin(fbt);
        ASSERT_NE(popped, nullptr);
        EXPECT_EQ(memcmp(popped, expected[i], expected_lens[i]), 0);
        sdsfree(popped);
        expectValid();
    }
    EXPECT_EQ(fbtreeLength(fbt), 0u);
}

TEST_F(FbtreeTest, PopMaxMultiple) {
    const char *items[] = {"cherry", "apple", "banana", "date"};
    for (auto s : items) fbtreeInsert(fbt, createString(s));

    const char *expected[] = {"date", "cherry", "banana", "apple"};
    size_t expected_lens[] = {5, 7, 7, 6};
    for (int i = 0; i < 4; i++) {
        sds popped = fbtreePopMax(fbt);
        ASSERT_NE(popped, nullptr);
        EXPECT_EQ(memcmp(popped, expected[i], expected_lens[i]), 0);
        sdsfree(popped);
        expectValid();
    }
    EXPECT_EQ(fbtreeLength(fbt), 0u);
}

TEST_F(FbtreeTest, PopMinMultilevel) {
    char buf[16];
    const int count = NODE_SIZE * 3;
    for (int i = 0; i < count; i++) {
        snprintf(buf, sizeof(buf), "key_%03d", i);
        fbtreeInsert(fbt, createString(buf));
    }
    expectValid();

    for (int i = 0; i < count; i++) {
        sds popped = fbtreePopMin(fbt);
        ASSERT_NE(popped, nullptr);
        snprintf(buf, sizeof(buf), "key_%03d", i);
        EXPECT_EQ(memcmp(popped, buf, strlen(buf) + 1), 0);
        sdsfree(popped);
        expectValid();
    }
    EXPECT_EQ(fbtreeLength(fbt), 0u);
}

TEST_F(FbtreeTest, PopMaxMultilevel) {
    char buf[16];
    const int count = NODE_SIZE * 3;
    for (int i = 0; i < count; i++) {
        snprintf(buf, sizeof(buf), "key_%03d", i);
        fbtreeInsert(fbt, createString(buf));
    }
    expectValid();

    for (int i = count - 1; i >= 0; i--) {
        sds popped = fbtreePopMax(fbt);
        ASSERT_NE(popped, nullptr);
        snprintf(buf, sizeof(buf), "key_%03d", i);
        EXPECT_EQ(memcmp(popped, buf, strlen(buf) + 1), 0);
        sdsfree(popped);
        expectValid();
    }
    EXPECT_EQ(fbtreeLength(fbt), 0u);
}

TEST_F(FbtreeTest, PopAlternating) {
    char buf[16];
    const int count = 100;
    for (int i = 0; i < count; i++) {
        snprintf(buf, sizeof(buf), "key_%03d", i);
        fbtreeInsert(fbt, createString(buf));
    }

    int min_idx = 0, max_idx = count - 1;
    for (int i = 0; i < count; i++) {
        sds popped;
        if (i % 2 == 0) {
            popped = fbtreePopMin(fbt);
            snprintf(buf, sizeof(buf), "key_%03d", min_idx++);
        } else {
            popped = fbtreePopMax(fbt);
            snprintf(buf, sizeof(buf), "key_%03d", max_idx--);
        }
        ASSERT_NE(popped, nullptr);
        EXPECT_EQ(memcmp(popped, buf, strlen(buf) + 1), 0);
        sdsfree(popped);
        expectValid();
    }
    EXPECT_EQ(fbtreeLength(fbt), 0u);
}

TEST_F(FbtreeTest, PopEmpty) {
    EXPECT_EQ(fbtreePopMin(fbt), nullptr);
    EXPECT_EQ(fbtreePopMax(fbt), nullptr);
}

/* Pop from deep (3+ level) tree - exercises pop through multiple inner node levels. */
TEST_F(FbtreeTest, PopMinDeepTree) {
    const int count = TEST_THREE_LEVEL_ITEMS;
    char buf[16];
    for (int i = 0; i < count; i++) {
        snprintf(buf, sizeof(buf), "key_%05d", i);
        fbtreeInsert(fbt, createString(buf));
    }
    expectValid();

    /* Pop first 100 items from deep tree */
    for (int i = 0; i < 100; i++) {
        sds popped = fbtreePopMin(fbt);
        ASSERT_NE(popped, nullptr);
        snprintf(buf, sizeof(buf), "key_%05d", i);
        EXPECT_EQ(memcmp(popped, buf, strlen(buf) + 1), 0);
        sdsfree(popped);
    }
    EXPECT_EQ(fbtreeLength(fbt), (size_t)(count - 100));
    expectValid();
}

TEST_F(FbtreeTest, PopMaxDeepTree) {
    const int count = TEST_THREE_LEVEL_ITEMS;
    char buf[16];
    for (int i = 0; i < count; i++) {
        snprintf(buf, sizeof(buf), "key_%05d", i);
        fbtreeInsert(fbt, createString(buf));
    }
    expectValid();

    /* Pop last 100 items from deep tree */
    for (int i = count - 1; i >= count - 100; i--) {
        sds popped = fbtreePopMax(fbt);
        ASSERT_NE(popped, nullptr);
        snprintf(buf, sizeof(buf), "key_%05d", i);
        EXPECT_EQ(memcmp(popped, buf, strlen(buf) + 1), 0);
        sdsfree(popped);
    }
    EXPECT_EQ(fbtreeLength(fbt), (size_t)(count - 100));
    expectValid();
}

TEST_F(FbtreeTest, PopWithIterationAndInsert) {
    char buf[16];
    sds popped;
    const_sds pos;

    /* Insert ascending: k100-k199 */
    for (int i = 100; i < 200; i++) {
        snprintf(buf, sizeof(buf), "k%03d", i);
        fbtreeInsert(fbt, createString(buf));
    }
    EXPECT_EQ(fbtreeLength(fbt), 100u);

    /* Pop min a few times */
    for (int i = 100; i < 110; i++) {
        popped = fbtreePopMin(fbt);
        snprintf(buf, sizeof(buf), "k%03d", i);
        EXPECT_EQ(memcmp(popped, buf, strlen(buf) + 1), 0);
        sdsfree(popped);
        expectValid();
    }
    EXPECT_EQ(fbtreeLength(fbt), 90u);

    /* Insert descending: k099 down to k050 */
    for (int i = 99; i >= 50; i--) {
        snprintf(buf, sizeof(buf), "k%03d", i);
        fbtreeInsert(fbt, createString(buf));
    }
    EXPECT_EQ(fbtreeLength(fbt), 140u);

    /* Pop max a few times */
    for (int i = 199; i >= 190; i--) {
        popped = fbtreePopMax(fbt);
        snprintf(buf, sizeof(buf), "k%03d", i);
        EXPECT_EQ(memcmp(popped, buf, strlen(buf) + 1), 0);
        sdsfree(popped);
        expectValid();
    }
    EXPECT_EQ(fbtreeLength(fbt), 130u);

    /* Iterate forward: k050-k189 (excluding popped k100-k109) */
    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    for (int i = 50; i < 190; i++) {
        if (i >= 100 && i < 110) continue;
        ASSERT_NE(pos = fbtreeNext(&it), nullptr);
        snprintf(buf, sizeof(buf), "k%03d", i);
        EXPECT_EQ(memcmp(pos, buf, strlen(buf) + 1), 0);
    }
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);

    /* Iterate backward */
    fbtreeInitIterator(&it, fbt);
    for (int i = 189; i >= 50; i--) {
        if (i >= 100 && i < 110) continue;
        ASSERT_NE(pos = fbtreePrev(&it), nullptr);
        snprintf(buf, sizeof(buf), "k%03d", i);
        EXPECT_EQ(memcmp(pos, buf, strlen(buf) + 1), 0);
    }
    EXPECT_EQ(pos = fbtreePrev(&it), nullptr);
}

/* ========== fbtreeSeekToValue Tests ========== */

TEST_F(FbtreeTest, SeekToValueExact) {
    insert("apple");
    insert("banana");
    insert("cherry");

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    sds seek_val = createString("banana");
    fbtreeSeekToValue(seek_val, &it);

    const_sds pos;
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "banana", 7), 0);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "cherry", 7), 0);
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);

    sdsfree(seek_val);
}

TEST_F(FbtreeTest, SeekToValueBetween) {
    insert("apple");
    insert("cherry");
    insert("elderberry");

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    sds seek_val = createString("banana");
    fbtreeSeekToValue(seek_val, &it);

    const_sds pos;
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "cherry", 7), 0);

    sdsfree(seek_val);
}

TEST_F(FbtreeTest, SeekToValuePastEnd) {
    insert("apple");
    insert("banana");
    insert("cherry");

    fbtreeIterator it;
    sds seek_val = createString("zzz");
    const_sds pos;

    fbtreeInitIterator(&it, fbt);
    fbtreeSeekToValue(seek_val, &it);
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);

    /* Prev from past-end returns last element */
    fbtreeInitIterator(&it, fbt);
    fbtreeSeekToValue(seek_val, &it);
    ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "cherry", 7), 0);

    /* Forward from past-end — Next fails, but Prev can be used */
    fbtreeInitIterator(&it, fbt);
    fbtreeSeekToValue(seek_val, &it);
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);
    ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "cherry", 7), 0);

    sdsfree(seek_val);
}

TEST_F(FbtreeTest, SeekToValueBeforeStart) {
    insert("banana");
    insert("cherry");
    insert("date");

    fbtreeIterator it;
    sds seek_val = createString("apple");
    const_sds pos;

    fbtreeInitIterator(&it, fbt);
    fbtreeSeekToValue(seek_val, &it);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "banana", 7), 0);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "cherry", 7), 0);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "date", 5), 0);
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);

    /* Backward from before-start — Prev fails, but Next can be used */
    fbtreeInitIterator(&it, fbt);
    fbtreeSeekToValue(seek_val, &it);
    EXPECT_EQ(pos = fbtreePrev(&it), nullptr);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "banana", 7), 0);

    sdsfree(seek_val);
}

TEST_F(FbtreeTest, SeekToValueEmpty) {
    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    sds seek_val = createString("anything");
    fbtreeSeekToValue(seek_val, &it);

    const_sds pos;
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(pos = fbtreePrev(&it), nullptr);

    sdsfree(seek_val);
}

/* Seek to value on single-element tree. */
TEST_F(FbtreeTest, SeekToValueSingleElement) {
    insert("middle");

    fbtreeIterator it;
    const_sds pos;

    /* Exact match */
    fbtreeInitIterator(&it, fbt);
    sds exact = createString("middle");
    fbtreeSeekToValue(exact, &it);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "middle", 7), 0);
    sdsfree(exact);

    /* Before */
    fbtreeInitIterator(&it, fbt);
    sds before = createString("aaa");
    fbtreeSeekToValue(before, &it);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "middle", 7), 0);
    sdsfree(before);

    /* After */
    fbtreeInitIterator(&it, fbt);
    sds after = createString("zzz");
    fbtreeSeekToValue(after, &it);
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);
    sdsfree(after);
}

TEST_F(FbtreeTest, SeekToValueSharedPrefix) {
    fbtreeInsert(fbt, createString("XXXXXXXXalpha"));
    fbtreeInsert(fbt, createString("XXXXXXXXbravo"));
    fbtreeInsert(fbt, createString("XXXXXXXXcharlie"));
    fbtreeInsert(fbt, createString("XXXXXXXXdelta"));
    fbtreeInsert(fbt, createString("XXXXXXXXecho"));

    fbtreeIterator it;
    const_sds pos;

    /* Exact match within shared-prefix group */
    fbtreeInitIterator(&it, fbt);
    sds seek_val = createString("XXXXXXXXcharlie");
    fbtreeSeekToValue(seek_val, &it);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "XXXXXXXXcharlie", 16), 0);
    sdsfree(seek_val);

    /* Between two shared-prefix elements */
    fbtreeInitIterator(&it, fbt);
    seek_val = createString("XXXXXXXXcat");
    fbtreeSeekToValue(seek_val, &it);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "XXXXXXXXcharlie", 16), 0);
    sdsfree(seek_val);

    /* Prev from that position should return bravo */
    fbtreeInitIterator(&it, fbt);
    seek_val = createString("XXXXXXXXcat");
    fbtreeSeekToValue(seek_val, &it);
    ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "XXXXXXXXbravo", 14), 0);
    sdsfree(seek_val);
}

TEST_F(FbtreeTest, SeekToValueDeepTree) {
    const int count = TEST_THREE_LEVEL_ITEMS;
    for (int i = 0; i < count; i++) {
        sds str = createBase26TestString("val_", "", i, 4);
        fbtreeInsert(fbt, str);
    }
    expectValid();

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;

    sds seek_mid = createBase26TestString("val_", "", count / 2, 4);
    fbtreeSeekToValue(seek_mid, &it);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(sdscmp(pos, seek_mid), 0);
    sdsfree(seek_mid);

    sds seek_near_end = createBase26TestString("val_", "", count - 5, 4);
    fbtreeSeekToValue(seek_near_end, &it);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(sdscmp(pos, seek_near_end), 0);
    sdsfree(seek_near_end);

    sds seek_first = createBase26TestString("val_", "", 0, 4);
    fbtreeSeekToValue(seek_first, &it);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(sdscmp(pos, seek_first), 0);
    sdsfree(seek_first);

    sds seek_past = createString("zzz_past_end");
    fbtreeSeekToValue(seek_past, &it);
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);
    sdsfree(seek_past);
}

TEST_F(FbtreeTest, SeekToValueThenIterate) {
    char buf[16];
    const int count = 200;
    for (int i = 0; i < count; i++) {
        snprintf(buf, sizeof(buf), "item_%03d", i);
        fbtreeInsert(fbt, createString(buf));
    }
    expectValid();

    fbtreeIterator it;
    const_sds pos;
    sds seek_val = createString("item_100");

    /* Forward from seek position */
    fbtreeInitIterator(&it, fbt);
    fbtreeSeekToValue(seek_val, &it);
    for (int i = 100; i < count; i++) {
        snprintf(buf, sizeof(buf), "item_%03d", i);
        ASSERT_NE(pos = fbtreeNext(&it), nullptr);
        EXPECT_EQ(memcmp(pos, buf, strlen(buf) + 1), 0);
    }
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);

    /* Backward from seek position */
    fbtreeInitIterator(&it, fbt);
    fbtreeSeekToValue(seek_val, &it);
    for (int i = 99; i >= 0; i--) {
        snprintf(buf, sizeof(buf), "item_%03d", i);
        ASSERT_NE(pos = fbtreePrev(&it), nullptr);
        EXPECT_EQ(memcmp(pos, buf, strlen(buf) + 1), 0);
    }
    EXPECT_EQ(pos = fbtreePrev(&it), nullptr);

    sdsfree(seek_val);
}

/* ========== Property-Based SeekToValue Tests ========== */

/* Seek positions iterator at first element >= value (forward) */
TEST_F(FbtreeTest, SeekToValuePropertyForwardPositioning) {
    /* Use a separate tree per iteration - free the fixture tree first */
    fbtreeFree(fbt);
    fbt = nullptr;

    const int NUM_ITERATIONS = 150;
    unsigned int seed = 42;

    for (int iter = 0; iter < NUM_ITERATIONS; iter++) {
        fbtreeIndex *tree = fbtreeCreate();

        int num_elements;
        if (iter < 50) {
            num_elements = 1 + (rand_r(&seed) % 60);
        } else if (iter < 100) {
            num_elements = NODE_SIZE + 1 + (rand_r(&seed) % 140);
        } else {
            num_elements = 200 + (rand_r(&seed) % 1300);
        }

        std::vector<sds> sorted_values;
        sorted_values.reserve(num_elements);

        for (int i = 0; i < num_elements; i++) {
            size_t val = rand_r(&seed) % 50000;
            const char *prefixes[] = {"aa_", "bb_", "cc_", "dd_", "ee_"};
            const char *prefix = prefixes[rand_r(&seed) % 5];
            sds s = createBase26TestString(prefix, "", val, 4);
            fbtreeInsert(tree, s);
            sorted_values.push_back(sdsnewlen(s, sdslen(s)));
        }

        std::sort(sorted_values.begin(), sorted_values.end(), [](const sds a, const sds b) {
            return sdscmp(a, b) < 0;
        });

        sds seek_val;
        int seek_type = rand_r(&seed) % 5;
        if (seek_type == 0 && num_elements > 0) {
            int idx = rand_r(&seed) % num_elements;
            seek_val = sdsnewlen(sorted_values[idx], sdslen(sorted_values[idx]));
        } else if (seek_type == 1) {
            seek_val = createString("AAAA");
        } else if (seek_type == 2) {
            seek_val = createString("zzzzzzzz");
        } else {
            size_t val = rand_r(&seed) % 50000;
            const char *prefixes[] = {"aa_", "bb_", "cc_", "dd_", "ee_"};
            const char *prefix = prefixes[rand_r(&seed) % 5];
            seek_val = createBase26TestString(prefix, "", val, 4);
        }

        sds expected = NULL;
        for (size_t i = 0; i < sorted_values.size(); i++) {
            if (sdscmp(sorted_values[i], seek_val) >= 0) {
                expected = sorted_values[i];
                break;
            }
        }

        fbtreeIterator it;
        fbtreeInitIterator(&it, tree);
        fbtreeSeekToValue(seek_val, &it);

        const_sds pos;
        bool got_next = ((pos = fbtreeNext(&it)) != nullptr);

        if (expected == NULL) {
            ASSERT_FALSE(got_next) << "Iteration " << iter << ": expected no element >= seek value, but got one"
                                   << " (seek_val=" << seek_val << ", num_elements=" << num_elements << ")";
        } else {
            ASSERT_TRUE(got_next) << "Iteration " << iter << ": expected element >= seek value, but got none"
                                  << " (seek_val=" << seek_val << ", num_elements=" << num_elements << ")";
            ASSERT_EQ(sdscmp(pos, expected), 0)
                << "Iteration " << iter << ": wrong element returned"
                << " (seek_val=" << seek_val << ", got=" << pos << ", expected=" << expected
                << ", num_elements=" << num_elements << ")";
        }

        sdsfree(seek_val);
        for (auto &v : sorted_values) sdsfree(v);
        fbtreeFree(tree);
    }
}

/* Seek positions iterator correctly for reverse iteration */
TEST_F(FbtreeTest, SeekToValuePropertyReversePositioning) {
    fbtreeFree(fbt);
    fbt = nullptr;

    const int NUM_ITERATIONS = 150;
    unsigned int seed = 123;

    for (int iter = 0; iter < NUM_ITERATIONS; iter++) {
        fbtreeIndex *tree = fbtreeCreate();

        int num_elements;
        if (iter < 50) {
            num_elements = 1 + (rand_r(&seed) % 60);
        } else if (iter < 100) {
            num_elements = NODE_SIZE + 1 + (rand_r(&seed) % 140);
        } else {
            num_elements = 200 + (rand_r(&seed) % 1300);
        }

        std::vector<sds> sorted_values;
        sorted_values.reserve(num_elements);

        for (int i = 0; i < num_elements; i++) {
            size_t val = rand_r(&seed) % 50000;
            const char *prefixes[] = {"aa_", "bb_", "cc_", "dd_", "ee_"};
            const char *prefix = prefixes[rand_r(&seed) % 5];
            sds s = createBase26TestString(prefix, "", val, 4);
            fbtreeInsert(tree, s);
            sorted_values.push_back(sdsnewlen(s, sdslen(s)));
        }

        std::sort(sorted_values.begin(), sorted_values.end(), [](const sds a, const sds b) {
            return sdscmp(a, b) < 0;
        });

        sds seek_val;
        int seek_type = rand_r(&seed) % 5;
        if (seek_type == 0 && num_elements > 0) {
            int idx = rand_r(&seed) % num_elements;
            seek_val = sdsnewlen(sorted_values[idx], sdslen(sorted_values[idx]));
        } else if (seek_type == 1) {
            seek_val = createString("AAAA");
        } else if (seek_type == 2) {
            seek_val = createString("zzzzzzzz");
        } else {
            size_t val = rand_r(&seed) % 50000;
            const char *prefixes[] = {"aa_", "bb_", "cc_", "dd_", "ee_"};
            const char *prefix = prefixes[rand_r(&seed) % 5];
            seek_val = createBase26TestString(prefix, "", val, 4);
        }

        sds expected_prev = NULL;
        for (int i = (int)sorted_values.size() - 1; i >= 0; i--) {
            if (sdscmp(sorted_values[i], seek_val) < 0) {
                expected_prev = sorted_values[i];
                break;
            }
        }

        fbtreeIterator it;
        fbtreeInitIterator(&it, tree);
        fbtreeSeekToValue(seek_val, &it);

        const_sds pos;
        bool got_prev = ((pos = fbtreePrev(&it)) != nullptr);

        if (expected_prev == NULL) {
            ASSERT_FALSE(got_prev) << "Iteration " << iter << ": expected no element < seek value, but got one"
                                   << " (seek_val=" << seek_val << ", num_elements=" << num_elements << ")";
        } else {
            ASSERT_TRUE(got_prev) << "Iteration " << iter << ": expected element < seek value, but got none"
                                  << " (seek_val=" << seek_val << ", num_elements=" << num_elements << ")";
            ASSERT_EQ(sdscmp(pos, expected_prev), 0)
                << "Iteration " << iter << ": wrong element returned by fbtreePrev"
                << " (seek_val=" << seek_val << ", got=" << pos << ", expected=" << expected_prev
                << ", num_elements=" << num_elements << ")";
        }

        sdsfree(seek_val);
        for (auto &v : sorted_values) sdsfree(v);
        fbtreeFree(tree);
    }
}

/* Shared-prefix discrimination */
TEST_F(FbtreeTest, SeekToValuePropertySharedPrefixDiscrimination) {
    fbtreeFree(fbt);
    fbt = nullptr;

    const int NUM_ITERATIONS = 150;
    unsigned int seed = 777;

    for (int iter = 0; iter < NUM_ITERATIONS; iter++) {
        fbtreeIndex *tree = fbtreeCreate();

        char prefix[9];
        for (int j = 0; j < 8; j++) {
            prefix[j] = 'A' + (char)(rand_r(&seed) % 26);
        }
        prefix[8] = '\0';

        int num_elements = 10 + (int)(rand_r(&seed) % 491);

        std::vector<sds> sorted_values;
        sorted_values.reserve(num_elements);

        for (int i = 0; i < num_elements; i++) {
            int suffix_len = 1 + (int)(rand_r(&seed) % 12);
            sds s = sdsnewlen(NULL, 8 + suffix_len + 1);
            memcpy(s, prefix, 8);
            for (int k = 0; k < suffix_len; k++) {
                s[8 + k] = 'a' + (char)(rand_r(&seed) % 26);
            }
            s[8 + suffix_len] = '\0';

            fbtreeInsert(tree, s);
            sorted_values.push_back(sdsnewlen(s, sdslen(s)));
        }

        std::sort(sorted_values.begin(), sorted_values.end(), [](const sds a, const sds b) {
            return sdscmp(a, b) < 0;
        });

        int seek_suffix_len = 1 + (int)(rand_r(&seed) % 12);
        sds seek_val = sdsnewlen(NULL, 8 + seek_suffix_len + 1);
        memcpy(seek_val, prefix, 8);
        for (int k = 0; k < seek_suffix_len; k++) {
            seek_val[8 + k] = 'a' + (char)(rand_r(&seed) % 26);
        }
        seek_val[8 + seek_suffix_len] = '\0';

        sds expected = NULL;
        for (size_t i = 0; i < sorted_values.size(); i++) {
            if (sdscmp(sorted_values[i], seek_val) >= 0) {
                expected = sorted_values[i];
                break;
            }
        }

        fbtreeIterator it;
        fbtreeInitIterator(&it, tree);
        fbtreeSeekToValue(seek_val, &it);

        const_sds pos;
        bool got_next = ((pos = fbtreeNext(&it)) != nullptr);

        if (expected == NULL) {
            ASSERT_FALSE(got_next) << "Iteration " << iter << ": expected no element >= seek value, but got one"
                                   << " (prefix=" << prefix << ", num_elements=" << num_elements << ")";
        } else {
            ASSERT_TRUE(got_next) << "Iteration " << iter << ": expected element >= seek value, but got none"
                                  << " (prefix=" << prefix << ", seek_val=" << seek_val
                                  << ", num_elements=" << num_elements << ")";
            ASSERT_EQ(sdscmp(pos, expected), 0)
                << "Iteration " << iter << ": wrong element returned - full value comparison not used"
                << " (prefix=" << prefix << ", seek_val=" << seek_val << ", got=" << pos
                << ", expected=" << expected << ", num_elements=" << num_elements << ")";

            fbtreeInitIterator(&it, tree);
            fbtreeSeekToValue(seek_val, &it);
            const_sds prev_pos;
            bool got_prev = ((prev_pos = fbtreePrev(&it)) != nullptr);
            if (got_prev) {
                ASSERT_LT(sdscmp(prev_pos, seek_val), 0)
                    << "Iteration " << iter << ": element before seek position is not < seek value"
                    << " (prefix=" << prefix << ", prev=" << prev_pos << ", seek_val=" << seek_val << ")";
            }
        }

        sdsfree(seek_val);
        for (auto &v : sorted_values) sdsfree(v);
        fbtreeFree(tree);
    }
}

/* ========== fbtreeDeleteRangeByRank Tests ========== */

TEST_F(FbtreeTest, DeleteRangeByRankEmpty) {
    EXPECT_EQ(fbtreeDeleteRangeByRank(fbt, 0, 0, NULL, NULL), 0u);
    expectValid();
}

TEST_F(FbtreeTest, DeleteRangeByRankSingle) {
    insert("a");
    EXPECT_EQ(fbtreeDeleteRangeByRank(fbt, 0, 0, NULL, NULL), 1u);
    EXPECT_EQ(fbtreeLength(fbt), 0u);
    expectValid();
}

TEST_F(FbtreeTest, DeleteRangeByRankAll) {
    for (int i = 0; i < 10; i++) {
        fbtreeInsert(fbt, createBase26TestString("", "", i, 3));
    }
    EXPECT_EQ(fbtreeDeleteRangeByRank(fbt, 0, 9, NULL, NULL), 10u);
    EXPECT_EQ(fbtreeLength(fbt), 0u);
    expectValid();
}

TEST_F(FbtreeTest, DeleteRangeByRankMiddle) {
    for (int i = 0; i < 10; i++) {
        fbtreeInsert(fbt, createBase26TestString("", "", i, 3));
    }
    /* Delete ranks 3..6 (4 elements: AAD, AAE, AAF, AAG) */
    EXPECT_EQ(fbtreeDeleteRangeByRank(fbt, 3, 6, NULL, NULL), 4u);
    EXPECT_EQ(fbtreeLength(fbt), 6u);
    expectValid();

    auto remaining = collectForward();
    EXPECT_EQ(remaining.size(), 6u);
    /* Element just before deleted range (was rank 2) should survive */
    EXPECT_EQ(remaining[2], std::string("AAC\0", 4));
    /* Element just after deleted range (was rank 7) should now be at rank 3 */
    EXPECT_EQ(remaining[3], std::string("AAH\0", 4));
}

TEST_F(FbtreeTest, DeleteRangeByRankFirst) {
    for (int i = 0; i < 10; i++) {
        fbtreeInsert(fbt, createBase26TestString("", "", i, 3));
    }
    EXPECT_EQ(fbtreeDeleteRangeByRank(fbt, 0, 2, NULL, NULL), 3u);
    EXPECT_EQ(fbtreeLength(fbt), 7u);
    expectValid();

    auto remaining = collectForward();
    EXPECT_EQ(remaining.size(), 7u);
    /* First surviving element should be what was rank 3 (AAD) */
    EXPECT_EQ(remaining[0], std::string("AAD\0", 4));
}

TEST_F(FbtreeTest, DeleteRangeByRankLast) {
    for (int i = 0; i < 10; i++) {
        fbtreeInsert(fbt, createBase26TestString("", "", i, 3));
    }
    EXPECT_EQ(fbtreeDeleteRangeByRank(fbt, 7, 9, NULL, NULL), 3u);
    EXPECT_EQ(fbtreeLength(fbt), 7u);
    expectValid();

    auto remaining = collectForward();
    EXPECT_EQ(remaining.size(), 7u);
    /* Last surviving element should be what was rank 6 (AAG) */
    EXPECT_EQ(remaining[6], std::string("AAG\0", 4));
}

TEST_F(FbtreeTest, DeleteRangeByRankOutOfBounds) {
    for (int i = 0; i < 5; i++) {
        fbtreeInsert(fbt, createBase26TestString("", "", i, 3));
    }
    /* end_rank beyond length - should clamp */
    EXPECT_EQ(fbtreeDeleteRangeByRank(fbt, 3, 100, NULL, NULL), 2u);
    EXPECT_EQ(fbtreeLength(fbt), 3u);
    expectValid();

    auto remaining = collectForward();
    EXPECT_EQ(remaining.size(), 3u);
    /* Last surviving element should be what was rank 2 (AAC) */
    EXPECT_EQ(remaining[2], std::string("AAC\0", 4));
}

/* Single-leaf range deletes on a multilevel tree: at the front (no anchor
 * changes), at the back and across leaf ends (anchor of every level on the
 * right edge changes). The validator checks anchors, features and prefixes. */
TEST_F(FbtreeTest, DeleteRangeByRankRepeatedFrontBackMultilevel) {
    const int n = 40000;
    for (int i = 0; i < n; i++) {
        fbtreeInsert(fbt, createBase26TestString("", "", i, 6));
    }
    unsigned long len = n;
    for (int i = 0; i < 3000; i++) {
        EXPECT_EQ(fbtreeDeleteRangeByRank(fbt, 0, 0, NULL, NULL), 1u);
        EXPECT_EQ(fbtreeDeleteRangeByRank(fbt, len - 2, len - 2, NULL, NULL), 1u);
        len -= 2;
        if (i % 500 == 0) expectValid();
    }
    expectValid();
    /* 3 records from the front and 3 from the back of the leaf that holds rank 300 */
    for (int i = 0; i < 400; i++) {
        unsigned long r = 300 + (i * 37) % 2000;
        EXPECT_EQ(fbtreeDeleteRangeByRank(fbt, r, r + 2, NULL, NULL), 3u);
        len -= 3;
    }
    expectValid();
    /* single deletes at random ranks down to 10% of the tree: leaf ends, and
     * sparse bottom nodes whose leaves get compacted (records move, so the
     * anchor handles above them must be re-read) */
    unsigned long long x = 103;
    auto rng = [&]() {
        x = x * 6364136223846793005ULL + 1442695040888963407ULL;
        return x >> 33;
    };
    for (int i = 0; len > (unsigned long)n / 10; i++) {
        unsigned long r = rng() % len;
        EXPECT_EQ(fbtreeDeleteRangeByRank(fbt, r, r, NULL, NULL), 1u);
        len -= 1;
        if (i % 1000 == 0) expectValid();
    }
    expectValid();
    EXPECT_EQ(fbtreeLength(fbt), len);
    auto remaining = collectForward();
    EXPECT_EQ(remaining.size(), len);
    for (size_t i = 1; i < remaining.size(); i++) EXPECT_LT(remaining[i - 1], remaining[i]);
}

TEST_F(FbtreeTest, DeleteRangeByRankStartBeyondLength) {
    for (int i = 0; i < 5; i++) {
        fbtreeInsert(fbt, createBase26TestString("", "", i, 3));
    }
    EXPECT_EQ(fbtreeDeleteRangeByRank(fbt, 10, 20, NULL, NULL), 0u);
    EXPECT_EQ(fbtreeLength(fbt), 5u);
    expectValid();
}

TEST_F(FbtreeTest, DeleteRangeByRankInvertedRange) {
    for (int i = 0; i < 5; i++) {
        fbtreeInsert(fbt, createBase26TestString("", "", i, 3));
    }
    /* start > end should delete nothing */
    EXPECT_EQ(fbtreeDeleteRangeByRank(fbt, 3, 1, NULL, NULL), 0u);
    EXPECT_EQ(fbtreeLength(fbt), 5u);
    expectValid();
}

TEST_F(FbtreeTest, DeleteRangeByRankMultilevel) {
    /* Build a tree with enough elements to have multiple inner node levels */
    const int N = NODE_SIZE * 4;
    for (int i = 0; i < N; i++) {
        fbtreeInsert(fbt, createBase26TestString("key_", "", i, 5));
    }
    expectValid();

    /* Delete a range spanning multiple leaves */
    unsigned long start = NODE_SIZE / 2;
    unsigned long end = NODE_SIZE * 2 + NODE_SIZE / 2;
    unsigned long expected = end - start + 1;
    EXPECT_EQ(fbtreeDeleteRangeByRank(fbt, start, end, NULL, NULL), expected);
    EXPECT_EQ(fbtreeLength(fbt), (unsigned long)(N - expected));
    expectValid();

    /* Verify iteration still works */
    auto remaining = collectForward();
    EXPECT_EQ(remaining.size(), (size_t)(N - expected));
    auto backward = collectBackward();
    EXPECT_EQ(backward.size(), remaining.size());

    /* Verify boundary elements survived */
    sds expected_before = createBase26TestString("key_", "", start - 1, 5);
    sds expected_after = createBase26TestString("key_", "", end + 1, 5);
    EXPECT_EQ(remaining[start - 1], std::string(expected_before, sdslen(expected_before)));
    EXPECT_EQ(remaining[start], std::string(expected_after, sdslen(expected_after)));
    sdsfree(expected_before);
    sdsfree(expected_after);
}

TEST_F(FbtreeTest, DeleteRangeByRankThenInsert) {
    for (int i = 0; i < 20; i++) {
        fbtreeInsert(fbt, createBase26TestString("", "", i, 3));
    }
    EXPECT_EQ(fbtreeDeleteRangeByRank(fbt, 5, 14, NULL, NULL), 10u);
    EXPECT_EQ(fbtreeLength(fbt), 10u);
    expectValid();

    /* Insert new elements after range delete */
    for (int i = 100; i < 110; i++) {
        fbtreeInsert(fbt, createBase26TestString("", "", i, 3));
    }
    EXPECT_EQ(fbtreeLength(fbt), 20u);
    expectValid();

    auto all = collectForward();
    EXPECT_EQ(all.size(), 20u);
}

/* A range delete that strips every sibling from an inner node leaves that node
 * with a single child. If updateCommonPrefix() skips the recompute for such a
 * node, it retains the prefix derived when the node still had >= 2 anchors,
 * while innerNodeRefreshChildMeta() has just rewritten the surviving child-0
 * anchor. Child 0's key range extends BELOW its own high key, so the refreshed
 * anchor can fall below the retained prefix, breaking the "every anchor starts
 * with the node prefix" invariant. This test guards that path.
 *
 * Needs a >= 3-level tree, and the delete must (a) start inside child 0 of a
 * depth-1 inner node, (b) extend past the end of that node's subtree, and
 * (c) stop short of the last root child so the node is not collapsed away.
 * Keys are equal length, so the tree shape depends only on the element count:
 * the first pass learns the shape, the second builds the triggering content. */
TEST_F(FbtreeTest, RangeDeleteLeavingSingleChildKeepsPrefixValid) {
    const int N = TEST_THREE_LEVEL_ITEMS * 3; /* comfortably 3 levels */

    /* Pass 1: uniform keys, purely to locate a suitable depth-1 inner node. */
    for (int i = 0; i < N; i++) {
        char buf[32];
        snprintf(buf, sizeof(buf), "b%08d", i);
        fbtreeInsert(fbt, createString(buf));
    }
    ASSERT_FALSE(fbt->root->is_leaf);
    ASSERT_GT(fbtreeHeight(fbt), 2UL) << "test needs a >= 3-level tree";

    int flip = -1, del_start = -1, del_end = -1;
    {
        innerNode *root = (innerNode *)(void *)fbt->root;
        size_t rank = 0;
        for (int i = 0; i < root->header.num_items; i++) {
            node *child = fbtreeInnerChildren(root)[i];
            size_t subtree = fbtreeInnerSizes(root)[i];
            /* Skip root child 0: its child 0 has no lower neighbour to dip into. */
            if (i >= 1 && !child->is_leaf && flip < 0) {
                innerNode *d = (innerNode *)(void *)child;
                if (d->header.num_items >= 2) {
                    size_t c0 = fbtreeInnerSizes(d)[0];
                    flip = (int)(rank + c0 / 2);     /* inside child 0 of this node */
                    del_start = (int)(rank + 1);     /* keep >= 1 survivor in child 0 */
                    del_end = (int)(rank + subtree); /* one past this subtree */
                }
            }
            rank += subtree;
        }
    }
    ASSERT_GE(flip, 0) << "no suitable depth-1 inner node found";

    /* Pass 2: rebuild so the key prefix flips 'a' -> 'b' at `flip`. Ordering is
     * still by index, so the shape is identical to pass 1. */
    fbtreeFree(fbt);
    fbt = fbtreeCreate();
    for (int i = 0; i < N; i++) {
        char buf[32];
        snprintf(buf, sizeof(buf), "%c%08d", i < flip ? 'a' : 'b', i);
        fbtreeInsert(fbt, createString(buf));
    }
    expectValid();

    unsigned long deleted = fbtreeDeleteRangeByRank(fbt, del_start, del_end, NULL, NULL);
    EXPECT_EQ(deleted, (unsigned long)(del_end - del_start + 1));

    char errmsg[256];
    ASSERT_TRUE(fbtreeDebugValidate(fbt, false, errmsg, sizeof(errmsg))) << errmsg;

    /* The surviving elements must still be exactly the expected set, in order. */
    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    for (int i = 0; i < N; i++) {
        if (i >= del_start && i <= del_end) continue;
        char buf[32];
        snprintf(buf, sizeof(buf), "%c%08d", i < flip ? 'a' : 'b', i);
        sds expected = createString(buf);
        ASSERT_NE(pos = fbtreeNext(&it), nullptr) << "tree exhausted at index " << i;
        EXPECT_EQ(sdscmp(pos, expected), 0);
        sdsfree(expected);
    }
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);
}

TEST_F(FbtreeTest, DeleteRangeByRankDeepTree) {
    /* Build a 3+ level tree */
    const int N = TEST_THREE_LEVEL_ITEMS;
    for (int i = 0; i < N; i++) {
        fbtreeInsert(fbt, createBase26TestString("deep_", "", i, 6));
    }
    expectValid();

    /* Delete a large chunk from the middle */
    unsigned long mid = N / 3;
    unsigned long end = 2 * N / 3;
    unsigned long expected = end - mid + 1;
    EXPECT_EQ(fbtreeDeleteRangeByRank(fbt, mid, end, NULL, NULL), expected);
    EXPECT_EQ(fbtreeLength(fbt), (unsigned long)(N - expected));
    expectValid();
}

/* ========== fbtreeDeleteRangeByScore Tests ========== */

TEST_F(FbtreeTest, DeleteRangeByScoreEmpty) {
    EXPECT_EQ(fbtreeDeleteRangeByScore(fbt, "AAAAAAAA", "ZZZZZZZZ", 0, 0, NULL, NULL), 0u);
    expectValid();
}

TEST_F(FbtreeTest, DeleteRangeByScoreAll) {
    fbtreeInsert(fbt, createString("AAAAAAAAelem_0"));
    fbtreeInsert(fbt, createString("BBBBBBBBelem_1"));
    fbtreeInsert(fbt, createString("CCCCCCCCelem_2"));

    /* Range covers all scores */
    EXPECT_EQ(fbtreeDeleteRangeByScore(fbt, "AAAAAAAA", "CCCCCCCC", 0, 0, NULL, NULL), 3u);
    EXPECT_EQ(fbtreeLength(fbt), 0u);
    expectValid();
}

TEST_F(FbtreeTest, DeleteRangeByScoreMiddle) {
    fbtreeInsert(fbt, createString("AAAAAAAAelem_0"));
    fbtreeInsert(fbt, createString("BBBBBBBBelem_1"));
    fbtreeInsert(fbt, createString("CCCCCCCCelem_2"));
    fbtreeInsert(fbt, createString("DDDDDDDDelem_3"));
    fbtreeInsert(fbt, createString("EEEEEEEEelem_4"));

    /* Delete B and C scores */
    EXPECT_EQ(fbtreeDeleteRangeByScore(fbt, "BBBBBBBB", "CCCCCCCC", 0, 0, NULL, NULL), 2u);
    EXPECT_EQ(fbtreeLength(fbt), 3u);
    expectValid();

    auto remaining = collectForward();
    EXPECT_EQ(remaining.size(), 3u);
    EXPECT_EQ(memcmp(remaining[0].data(), "AAAAAAAA", 8), 0);
    EXPECT_EQ(memcmp(remaining[1].data(), "DDDDDDDD", 8), 0);
    EXPECT_EQ(memcmp(remaining[2].data(), "EEEEEEEE", 8), 0);
}

TEST_F(FbtreeTest, DeleteRangeByScoreExclusiveMin) {
    fbtreeInsert(fbt, createString("AAAAAAAAelem_0"));
    fbtreeInsert(fbt, createString("BBBBBBBBelem_1"));
    fbtreeInsert(fbt, createString("CCCCCCCCelem_2"));

    /* Exclusive min: should skip B, only delete C */
    EXPECT_EQ(fbtreeDeleteRangeByScore(fbt, "BBBBBBBB", "CCCCCCCC", 1, 0, NULL, NULL), 1u);
    EXPECT_EQ(fbtreeLength(fbt), 2u);
    expectValid();

    auto remaining = collectForward();
    EXPECT_EQ(memcmp(remaining[0].data(), "AAAAAAAA", 8), 0);
    EXPECT_EQ(memcmp(remaining[1].data(), "BBBBBBBB", 8), 0);
}

TEST_F(FbtreeTest, DeleteRangeByScoreExclusiveMax) {
    fbtreeInsert(fbt, createString("AAAAAAAAelem_0"));
    fbtreeInsert(fbt, createString("BBBBBBBBelem_1"));
    fbtreeInsert(fbt, createString("CCCCCCCCelem_2"));

    /* Exclusive max: should skip C, only delete B */
    EXPECT_EQ(fbtreeDeleteRangeByScore(fbt, "BBBBBBBB", "CCCCCCCC", 0, 1, NULL, NULL), 1u);
    EXPECT_EQ(fbtreeLength(fbt), 2u);
    expectValid();

    auto remaining = collectForward();
    EXPECT_EQ(memcmp(remaining[0].data(), "AAAAAAAA", 8), 0);
    EXPECT_EQ(memcmp(remaining[1].data(), "CCCCCCCC", 8), 0);
}

TEST_F(FbtreeTest, DeleteRangeByScoreBothExclusive) {
    fbtreeInsert(fbt, createString("AAAAAAAAelem_0"));
    fbtreeInsert(fbt, createString("BBBBBBBBelem_1"));
    fbtreeInsert(fbt, createString("CCCCCCCCelem_2"));
    fbtreeInsert(fbt, createString("DDDDDDDDelem_3"));

    /* Both exclusive on B..D: should only delete C */
    EXPECT_EQ(fbtreeDeleteRangeByScore(fbt, "BBBBBBBB", "DDDDDDDD", 1, 1, NULL, NULL), 1u);
    EXPECT_EQ(fbtreeLength(fbt), 3u);
    expectValid();

    auto remaining = collectForward();
    EXPECT_EQ(remaining.size(), 3u);
    EXPECT_EQ(memcmp(remaining[0].data(), "AAAAAAAA", 8), 0);
    EXPECT_EQ(memcmp(remaining[1].data(), "BBBBBBBB", 8), 0);
    EXPECT_EQ(memcmp(remaining[2].data(), "DDDDDDDD", 8), 0);
}

TEST_F(FbtreeTest, DeleteRangeByScoreNoMatch) {
    fbtreeInsert(fbt, createString("AAAAAAAAelem_0"));
    fbtreeInsert(fbt, createString("DDDDDDDDelem_1"));

    /* Range between existing scores - nothing to delete */
    EXPECT_EQ(fbtreeDeleteRangeByScore(fbt, "BBBBBBBB", "CCCCCCCC", 0, 0, NULL, NULL), 0u);
    EXPECT_EQ(fbtreeLength(fbt), 2u);
    expectValid();
}

TEST_F(FbtreeTest, DeleteRangeByScorePastEnd) {
    fbtreeInsert(fbt, createString("AAAAAAAAelem_0"));
    fbtreeInsert(fbt, createString("BBBBBBBBelem_1"));

    /* Range entirely beyond all elements */
    EXPECT_EQ(fbtreeDeleteRangeByScore(fbt, "YYYYYYYY", "ZZZZZZZZ", 0, 0, NULL, NULL), 0u);
    EXPECT_EQ(fbtreeLength(fbt), 2u);
    expectValid();
}

TEST_F(FbtreeTest, DeleteRangeByScoreBeforeStart) {
    fbtreeInsert(fbt, createString("MMMMMMMMelem_0"));
    fbtreeInsert(fbt, createString("NNNNNNNNelem_1"));

    /* Range entirely before all elements */
    EXPECT_EQ(fbtreeDeleteRangeByScore(fbt, "AAAAAAAA", "BBBBBBBB", 0, 0, NULL, NULL), 0u);
    EXPECT_EQ(fbtreeLength(fbt), 2u);
    expectValid();
}

TEST_F(FbtreeTest, DeleteRangeByScoreDuplicateScores) {
    /* Multiple elements with same score prefix but different suffixes */
    fbtreeInsert(fbt, createString("BBBBBBBBaaa"));
    fbtreeInsert(fbt, createString("BBBBBBBBbbb"));
    fbtreeInsert(fbt, createString("BBBBBBBBccc"));
    fbtreeInsert(fbt, createString("CCCCCCCCddd"));

    EXPECT_EQ(fbtreeDeleteRangeByScore(fbt, "BBBBBBBB", "BBBBBBBB", 0, 0, NULL, NULL), 3u);
    EXPECT_EQ(fbtreeLength(fbt), 1u);
    expectValid();

    auto remaining = collectForward();
    EXPECT_EQ(memcmp(remaining[0].data(), "CCCCCCCC", 8), 0);
}

TEST_F(FbtreeTest, DeleteRangeByScoreMultilevel) {
    /* Build a multilevel tree with score-prefixed elements */
    const int N = NODE_SIZE * 4;
    for (int i = 0; i < N; i++) {
        /* Create 8-byte score prefix from index, then element suffix */
        char score[9];
        snprintf(score, sizeof(score), "%08d", i);
        sds s = sdsnewlen(NULL, 8 + 6 + 1);
        memcpy(s, score, 8);
        snprintf(s + 8, 7, "elem%c", '\0');
        s[8 + 6] = '\0';
        fbtreeInsert(fbt, s);
    }
    expectValid();

    /* Delete a range in the middle */
    char min_score[9], max_score[9];
    snprintf(min_score, sizeof(min_score), "%08d", N / 4);
    snprintf(max_score, sizeof(max_score), "%08d", 3 * N / 4);

    unsigned long before = fbtreeLength(fbt);
    unsigned long deleted = fbtreeDeleteRangeByScore(fbt, min_score, max_score, 0, 0, NULL, NULL);
    EXPECT_GT(deleted, 0u);
    EXPECT_EQ(fbtreeLength(fbt), before - deleted);
    expectValid();

    /* Verify iteration still works correctly */
    auto remaining = collectForward();
    EXPECT_EQ(remaining.size(), (size_t)(before - deleted));
}

TEST_F(FbtreeTest, DeleteRangeByScoreThenInsert) {
    fbtreeInsert(fbt, createString("AAAAAAAAelem_0"));
    fbtreeInsert(fbt, createString("BBBBBBBBelem_1"));
    fbtreeInsert(fbt, createString("CCCCCCCCelem_2"));
    fbtreeInsert(fbt, createString("DDDDDDDDelem_3"));

    EXPECT_EQ(fbtreeDeleteRangeByScore(fbt, "BBBBBBBB", "CCCCCCCC", 0, 0, NULL, NULL), 2u);
    expectValid();

    /* Insert into the gap */
    fbtreeInsert(fbt, createString("BBBBBBBBnew_elem"));
    EXPECT_EQ(fbtreeLength(fbt), 3u);
    expectValid();

    auto all = collectForward();
    EXPECT_EQ(all.size(), 3u);
    EXPECT_EQ(memcmp(all[0].data(), "AAAAAAAA", 8), 0);
    EXPECT_EQ(memcmp(all[1].data(), "BBBBBBBB", 8), 0);
    EXPECT_EQ(memcmp(all[2].data(), "DDDDDDDD", 8), 0);
}

/* ========== fbtreeDeleteRangeByValue Tests ========== */

TEST_F(FbtreeTest, DeleteRangeByValueEmpty) {
    sds min_val = createString("aaa");
    sds max_val = createString("zzz");
    EXPECT_EQ(fbtreeDeleteRangeByValue(fbt, min_val, max_val, 0, 0, NULL, NULL), 0u);
    sdsfree(min_val);
    sdsfree(max_val);
    expectValid();
}

TEST_F(FbtreeTest, DeleteRangeByValueAll) {
    insert("bbb");
    insert("ccc");
    insert("ddd");

    sds min_val = createString("aaa");
    sds max_val = createString("eee");
    EXPECT_EQ(fbtreeDeleteRangeByValue(fbt, min_val, max_val, 0, 0, NULL, NULL), 3u);
    EXPECT_EQ(fbtreeLength(fbt), 0u);
    sdsfree(min_val);
    sdsfree(max_val);
    expectValid();
}

TEST_F(FbtreeTest, DeleteRangeByValueMiddle) {
    insert("aaa");
    insert("bbb");
    insert("ccc");
    insert("ddd");
    insert("eee");

    sds min_val = createString("bbb");
    sds max_val = createString("ddd");
    EXPECT_EQ(fbtreeDeleteRangeByValue(fbt, min_val, max_val, 0, 0, NULL, NULL), 3u);
    EXPECT_EQ(fbtreeLength(fbt), 2u);
    sdsfree(min_val);
    sdsfree(max_val);
    expectValid();

    auto remaining = collectForward();
    EXPECT_EQ(remaining.size(), 2u);
    EXPECT_EQ(remaining[0], std::string("aaa\0", 4));
    EXPECT_EQ(remaining[1], std::string("eee\0", 4));
}

TEST_F(FbtreeTest, DeleteRangeByValueExclusiveMin) {
    insert("aaa");
    insert("bbb");
    insert("ccc");

    sds min_val = createString("aaa");
    sds max_val = createString("ccc");
    EXPECT_EQ(fbtreeDeleteRangeByValue(fbt, min_val, max_val, 1, 0, NULL, NULL), 2u);
    EXPECT_EQ(fbtreeLength(fbt), 1u);
    sdsfree(min_val);
    sdsfree(max_val);
    expectValid();

    auto remaining = collectForward();
    EXPECT_EQ(remaining.size(), 1u);
    EXPECT_EQ(remaining[0], std::string("aaa\0", 4));
}

TEST_F(FbtreeTest, DeleteRangeByValueExclusiveMax) {
    insert("aaa");
    insert("bbb");
    insert("ccc");

    sds min_val = createString("aaa");
    sds max_val = createString("ccc");
    EXPECT_EQ(fbtreeDeleteRangeByValue(fbt, min_val, max_val, 0, 1, NULL, NULL), 2u);
    EXPECT_EQ(fbtreeLength(fbt), 1u);
    sdsfree(min_val);
    sdsfree(max_val);
    expectValid();

    auto remaining = collectForward();
    EXPECT_EQ(remaining.size(), 1u);
    EXPECT_EQ(remaining[0], std::string("ccc\0", 4));
}

TEST_F(FbtreeTest, DeleteRangeByValueBothExclusive) {
    insert("aaa");
    insert("bbb");
    insert("ccc");
    insert("ddd");

    sds min_val = createString("aaa");
    sds max_val = createString("ddd");
    EXPECT_EQ(fbtreeDeleteRangeByValue(fbt, min_val, max_val, 1, 1, NULL, NULL), 2u);
    EXPECT_EQ(fbtreeLength(fbt), 2u);
    sdsfree(min_val);
    sdsfree(max_val);
    expectValid();

    auto remaining = collectForward();
    EXPECT_EQ(remaining.size(), 2u);
    EXPECT_EQ(remaining[0], std::string("aaa\0", 4));
    EXPECT_EQ(remaining[1], std::string("ddd\0", 4));
}

TEST_F(FbtreeTest, DeleteRangeByValueNoMatch) {
    insert("aaa");
    insert("ddd");

    sds min_val = createString("bbb");
    sds max_val = createString("ccc");
    EXPECT_EQ(fbtreeDeleteRangeByValue(fbt, min_val, max_val, 0, 0, NULL, NULL), 0u);
    EXPECT_EQ(fbtreeLength(fbt), 2u);
    sdsfree(min_val);
    sdsfree(max_val);
    expectValid();
}

/* Regression test for a false-empty short-circuit in deleteRangeCore.
 *
 * The tree spans multiple leaves (NODE_SIZE=61 forces this with 300+
 * elements). After trimming the first leaf down to a single low member, a
 * later range delete has BOTH boundaries land in leaves with no locally
 * matching elements ("leaf-untouched") while the split node still has one
 * or more middle children strictly between the boundary subtrees, wholly
 * inside the deleted range and non-empty. The buggy guard only checked
 * leaf-local untouched-ness and returned 0 (deleted nothing) even though
 * those middle leaves' elements were still in range. */
TEST_F(FbtreeTest, DeleteRangeByValueSkipsNoMiddleLeafFalseEmpty) {
    /* Seed enough elements to force several leaves/levels: an empty-string
     * low sentinel plus 300 zero-padded members "m0001".."m0300". */
    insert("");
    char buf[16];
    for (int i = 1; i <= 300; i++) {
        snprintf(buf, sizeof(buf), "m%04d", i);
        insert(buf);
    }
    EXPECT_EQ(fbtreeLength(fbt), 301u);

    /* Trim the first leaf down to just the empty-string member: removes
     * [m0001, m0060] inclusive, leaving the low leaf with a single element
     * and no members in the immediately following range. */
    sds trim_min = createString("m0001");
    sds trim_max = createString("m0060");
    EXPECT_EQ(fbtreeDeleteRangeByValue(fbt, trim_min, trim_max, 0, 0, NULL, NULL), 60u);
    sdsfree(trim_min);
    sdsfree(trim_max);
    expectValid();
    EXPECT_EQ(fbtreeLength(fbt), 241u);

    /* Exclusive lower bound just past the trimmed leaf's remaining element,
     * and an upper bound landing in the gap just after "m0121" (no stored
     * element equals "m0121x"). Both boundary leaves are leaf-locally
     * untouched, but middle leaves fully inside the range still exist. */
    sds range_min = createString("");
    sds range_max = createString("m0121x");
    unsigned long expected = fbtreeCountRangeByValue(fbt, range_min, range_max, 1, 0);
    ASSERT_GT(expected, 0u) << "range must be non-empty for this regression to be meaningful";

    unsigned long removed = fbtreeDeleteRangeByValue(fbt, range_min, range_max, 1, 0, NULL, NULL);
    sdsfree(range_min);
    sdsfree(range_max);
    expectValid();

    EXPECT_EQ(removed, expected) << "deleteRangeCore must not short-circuit to 0 when non-empty middle leaves lie between untouched boundary leaves";
}

/* Regression test for a DEEPER false-empty short-circuit in deleteRangeCore
 * than the one covered above. The prior fix's guard (no_middle_child) only
 * checks adjacency of the SPLIT NODE's own boundary children (shared_left_idx
 * / shared_right_idx at split_depth). It says nothing about levels below the
 * split: when the split happens at the root and the root has exactly two
 * children (a common shape once a two-level tree overflows into a third
 * level), those two children are trivially "adjacent" (li=0, ri=1) even
 * though each child is itself a whole inner-node subtree with many leaves.
 * If the min boundary's descent path picks a non-rightmost child at some
 * level under fbtreeInnerChildren(root)[li], the right-siblings at that level are
 * middle subtrees fully inside the deleted range that the split-node-only
 * guard cannot see (symmetric on the right side under fbtreeInnerChildren(root)[ri]).
 *
 * 5000 zero-padded members force height 3: NODE_SIZE=61 fans out to at most
 * 61 leaves per level-2 inner node (61*61=3721 items per full level-2
 * subtree), so 5000 items split across exactly two such level-2 subtrees
 * under the root -- the shape this test needs.
 *
 * The chosen bounds land both boundaries in an untouched state at the LEAF
 * level (exclusive bound resolves past/before the boundary leaf's members),
 * which is exactly what makes the split-node guard's no_middle_child==true
 * wrongly conclude the whole range is empty -- while leaves strictly between
 * the min's leaf and the max's leaf, one level below the root, still hold
 * thousands of in-range elements. */
TEST_F(FbtreeTest, DeleteRangeByValueSkipsDeeperMiddleLeafFalseEmpty) {
    /* 8000 zero-padded 37-byte members, so leaves hold 50 and the tree has
     * height 3 (leaves are byte sized). The bounds are derived from
     * the shape: min excludes the last member of the leftmost leaf, max
     * excludes the first member of the leftmost leaf under the root's second
     * child, so both boundary leaves are untouched. */
    char buf[64];
    for (int i = 1; i <= 8000; i++) {
        snprintf(buf, sizeof(buf), "m%05dxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx", i);
        insert(buf);
    }
    EXPECT_EQ(fbtreeLength(fbt), 8000u);
    ASSERT_EQ(fbtreeHeight(fbt), 3u);
    leafNode *l0 = fbt->leftmost_leaf;
    node *c1 = fbtreeInnerChildren(asInner(fbt->root))[1];
    while (!c1->is_leaf) c1 = fbtreeInnerChildren(asInner(c1))[0];
    size_t kl;
    const char *kp = fbtreeItemGetKey((fbtreeItem)(const void *)leafItemAt(l0, l0->header.num_items - 1), &kl);
    sds range_min = sdsnewlen(kp, kl);
    kp = fbtreeItemGetKey((fbtreeItem)(const void *)leafItemAt(asLeaf(c1), 0), &kl);
    sds range_max = sdsnewlen(kp, kl);
    unsigned long expected = fbtreeCountRangeByValue(fbt, range_min, range_max, 1, 1);
    ASSERT_GT(expected, 1000u) << "the range must span leaves below the split node";
    {
        /* Exclusive bounds discovered by direct probing of this exact 5000-item
         * tree shape: min excludes "m00061" (the last member of the leftmost
         * leaf, landing start_idx just past that leaf -- leaf-untouched), max
         * excludes "m02868" (the first member of some leaf under the root's
         * second child, landing end_idx just before that leaf -- also
         * leaf-untouched). Both boundary leaves are untouched, root's two
         * children are (trivially) adjacent, yet 2806 elements strictly between
         * them are in range. */
    }

    unsigned long removed = fbtreeDeleteRangeByValue(fbt, range_min, range_max, 1, 1, NULL, NULL);
    sdsfree(range_min);
    sdsfree(range_max);
    expectValid();

    EXPECT_EQ(removed, expected) << "deleteRangeCore must not short-circuit to 0 when non-empty middle "
                                    "leaves lie one or more levels below the split node between "
                                    "leaf-untouched boundaries";
}

/* Exclusive range bounds that land exactly on a real member sitting at a
 * leaf's fill edge (the last member of the leaf below the bound, or the
 * first member of the leaf above it) have repeatedly disagreed between
 * fbtreeCountRangeByValue and fbtreeDeleteRangeByValue: excluding the
 * actual last item of a leaf pushes the descent index past that leaf's
 * item count, which upstream code has mistaken for "this side is out of
 * range" even when whole leaves and subtrees strictly between the two
 * boundaries remain in range. Synthetic between-member values do not
 * reach this state -- they land at the next leaf's insertion point without
 * ever aligning with a real fill edge -- so this sweep only uses bounds
 * equal to real inserted members, concentrated at multiples of NODE_SIZE
 * (61) where a leaf actually fills, plus a coarser stride for background
 * coverage away from those edges. The score-comparison path is not swept
 * here: probing it directly showed no equivalent alignment sensitivity,
 * so it is omitted to keep the property scoped to the code path that is
 * actually affected. */
TEST_F(FbtreeTest, DeleteRangeMatchesCountAcrossExclusiveBounds) {
    /* --- Tree A: 300 members, height 2. --- */
    {
        const int kTotalA = 300;
        const int leaf_edges_a[] = {61, 122, 183, 244};
        const int num_leaf_edges_a = 4;
        const int stride_a = 23;
        const int j_stride_a = 31;
        const int j_extra_a[] = {122, 183, 244};
        const int num_j_extra_a = 3;

        int min_indexes[64];
        int num_mins = 0;
        for (int k = 0; k < num_leaf_edges_a; k++) min_indexes[num_mins++] = leaf_edges_a[k];
        for (int i = stride_a; i < kTotalA; i += stride_a) {
            int dup = 0;
            for (int k = 0; k < num_mins; k++) {
                if (min_indexes[k] == i) dup = 1;
            }
            if (!dup) min_indexes[num_mins++] = i;
        }

        int max_indexes[64];
        int num_maxs = 0;
        for (int j = j_stride_a; j < kTotalA; j += j_stride_a) max_indexes[num_maxs++] = j;
        for (int k = 0; k < num_j_extra_a; k++) {
            int dup = 0;
            for (int m = 0; m < num_maxs; m++) {
                if (max_indexes[m] == j_extra_a[k]) dup = 1;
            }
            if (!dup) max_indexes[num_maxs++] = j_extra_a[k];
        }

        int num_pairs_a = 0;
        char buf[16];
        for (int mi = 0; mi < num_mins; mi++) {
            for (int mj = 0; mj < num_maxs; mj++) {
                int i = min_indexes[mi];
                int j = max_indexes[mj];
                if (i >= j) continue;
                if (num_pairs_a >= 120) continue;
                num_pairs_a++;

                fbtreeIndex *sweep_fbt = fbtreeCreate();
                for (int n = 1; n <= kTotalA; n++) {
                    snprintf(buf, sizeof(buf), "m%04d", n);
                    fbtreeInsert(sweep_fbt, createString(buf));
                }

                snprintf(buf, sizeof(buf), "m%04d", i);
                sds range_min = createString(buf);
                snprintf(buf, sizeof(buf), "m%04d", j);
                sds range_max = createString(buf);

                unsigned long expected = fbtreeCountRangeByValue(sweep_fbt, range_min, range_max, 1, 1);
                unsigned long removed = fbtreeDeleteRangeByValue(sweep_fbt, range_min, range_max, 1, 1, NULL, NULL);
                EXPECT_EQ(removed, expected) << "tree A pair (i=" << i << ", j=" << j << ") disagreed";
                ASSERT_TRUE(fbtreeDebugValidate(sweep_fbt, false, NULL, 0)) << "tree A pair (i=" << i << ", j=" << j
                                                                            << ") left an invalid tree";

                sdsfree(range_min);
                sdsfree(range_max);
                fbtreeFree(sweep_fbt);
            }
        }
        ASSERT_GT(num_pairs_a, 0) << "tree A sweep must exercise at least one pair";
    }

    /* --- Tree B: 5000 members, height 3. Must include the known failing
     * pair (61, 2868). --- */
    {
        const int leaf_edges_b[] = {61, 610, 1220, 2440, 3721};
        const int num_leaf_edges_b = 5;
        const int stride_b = 173;
        const int known_max_b = 2868;

        int min_indexes[64];
        int num_mins = 0;
        for (int k = 0; k < num_leaf_edges_b; k++) min_indexes[num_mins++] = leaf_edges_b[k];

        int max_indexes[64];
        int num_maxs = 0;
        max_indexes[num_maxs++] = known_max_b;
        for (int j = stride_b; j < 5000; j += stride_b) {
            if (j == known_max_b) continue;
            max_indexes[num_maxs++] = j;
        }

        int num_pairs_b = 0;
        char buf[16];
        int saw_known_pair = 0;
        for (int mi = 0; mi < num_mins; mi++) {
            for (int mj = 0; mj < num_maxs; mj++) {
                int i = min_indexes[mi];
                int j = max_indexes[mj];
                if (i >= j) continue;
                if (num_pairs_b >= 30) continue;
                num_pairs_b++;
                if (i == 61 && j == known_max_b) saw_known_pair = 1;

                fbtreeIndex *sweep_fbt = fbtreeCreate();
                for (int n = 1; n <= 5000; n++) {
                    snprintf(buf, sizeof(buf), "m%05d", n);
                    fbtreeInsert(sweep_fbt, createString(buf));
                }

                snprintf(buf, sizeof(buf), "m%05d", i);
                sds range_min = createString(buf);
                snprintf(buf, sizeof(buf), "m%05d", j);
                sds range_max = createString(buf);

                unsigned long expected = fbtreeCountRangeByValue(sweep_fbt, range_min, range_max, 1, 1);
                unsigned long removed = fbtreeDeleteRangeByValue(sweep_fbt, range_min, range_max, 1, 1, NULL, NULL);
                EXPECT_EQ(removed, expected) << "tree B pair (i=" << i << ", j=" << j << ") disagreed";
                ASSERT_TRUE(fbtreeDebugValidate(sweep_fbt, false, NULL, 0)) << "tree B pair (i=" << i << ", j=" << j
                                                                            << ") left an invalid tree";

                sdsfree(range_min);
                sdsfree(range_max);
                fbtreeFree(sweep_fbt);
            }
        }
        ASSERT_GT(num_pairs_b, 0) << "tree B sweep must exercise at least one pair";
        ASSERT_TRUE(saw_known_pair) << "tree B sweep must include the known failing pair (61, 2868)";
    }
}

TEST_F(FbtreeTest, DeleteRangeByValueExactMatch) {
    insert("aaa");
    insert("bbb");
    insert("ccc");

    /* min == max, inclusive: delete exactly one element */
    sds val = createString("bbb");
    sds val2 = createString("bbb");
    EXPECT_EQ(fbtreeDeleteRangeByValue(fbt, val, val2, 0, 0, NULL, NULL), 1u);
    EXPECT_EQ(fbtreeLength(fbt), 2u);
    sdsfree(val);
    sdsfree(val2);
    expectValid();

    auto remaining = collectForward();
    EXPECT_EQ(remaining.size(), 2u);
    EXPECT_EQ(remaining[0], std::string("aaa\0", 4));
    EXPECT_EQ(remaining[1], std::string("ccc\0", 4));
}

TEST_F(FbtreeTest, DeleteRangeByValueExactMatchExclusive) {
    insert("aaa");
    insert("bbb");
    insert("ccc");

    /* min == max, both exclusive: delete nothing */
    sds val = createString("bbb");
    sds val2 = createString("bbb");
    EXPECT_EQ(fbtreeDeleteRangeByValue(fbt, val, val2, 1, 1, NULL, NULL), 0u);
    EXPECT_EQ(fbtreeLength(fbt), 3u);
    sdsfree(val);
    sdsfree(val2);
    expectValid();

    auto remaining = collectForward();
    EXPECT_EQ(remaining.size(), 3u);
    EXPECT_EQ(remaining[0], std::string("aaa\0", 4));
    EXPECT_EQ(remaining[1], std::string("bbb\0", 4));
    EXPECT_EQ(remaining[2], std::string("ccc\0", 4));
}

TEST_F(FbtreeTest, DeleteRangeByValueMultilevel) {
    const int N = NODE_SIZE * 4;
    for (int i = 0; i < N; i++) {
        fbtreeInsert(fbt, createBase26TestString("val_", "", i, 5));
    }
    expectValid();

    /* Delete a range in the middle using value comparison */
    sds min_val = createBase26TestString("val_", "", N / 4, 5);
    sds max_val = createBase26TestString("val_", "", 3 * N / 4, 5);

    unsigned long before = fbtreeLength(fbt);
    unsigned long deleted = fbtreeDeleteRangeByValue(fbt, min_val, max_val, 0, 0, NULL, NULL);
    EXPECT_GT(deleted, 0u);
    EXPECT_EQ(fbtreeLength(fbt), before - deleted);
    sdsfree(min_val);
    sdsfree(max_val);
    expectValid();

    auto remaining = collectForward();
    EXPECT_EQ(remaining.size(), (size_t)(before - deleted));
}

TEST_F(FbtreeTest, DeleteRangeByValueWithScorePrefix) {
    /* Simulate the adapter pattern: [8-byte score][element] */
    fbtreeInsert(fbt, createString("SCOREAAAbbb"));
    fbtreeInsert(fbt, createString("SCOREAAAccc"));
    fbtreeInsert(fbt, createString("SCOREAAAddd"));
    fbtreeInsert(fbt, createString("SCOREAAAeee"));
    fbtreeInsert(fbt, createString("SCOREAAAfff"));

    /* Delete lex range [ccc, eee] within the same score prefix */
    sds min_val = createString("SCOREAAAccc");
    sds max_val = createString("SCOREAAAeee");
    EXPECT_EQ(fbtreeDeleteRangeByValue(fbt, min_val, max_val, 0, 0, NULL, NULL), 3u);
    EXPECT_EQ(fbtreeLength(fbt), 2u);
    sdsfree(min_val);
    sdsfree(max_val);
    expectValid();

    auto remaining = collectForward();
    EXPECT_EQ(remaining.size(), 2u);
    EXPECT_EQ(remaining[0], std::string("SCOREAAAbbb\0", 12));
    EXPECT_EQ(remaining[1], std::string("SCOREAAAfff\0", 12));
}

TEST_F(FbtreeTest, DeleteRangeByValueThenInsert) {
    insert("aaa");
    insert("bbb");
    insert("ccc");
    insert("ddd");

    sds min_val = createString("bbb");
    sds max_val = createString("ccc");
    EXPECT_EQ(fbtreeDeleteRangeByValue(fbt, min_val, max_val, 0, 0, NULL, NULL), 2u);
    sdsfree(min_val);
    sdsfree(max_val);
    expectValid();

    insert("bbb");
    EXPECT_EQ(fbtreeLength(fbt), 3u);
    expectValid();

    auto all = collectForward();
    EXPECT_EQ(all.size(), 3u);
    EXPECT_EQ(all[0], std::string("aaa\0", 4));
    EXPECT_EQ(all[1], std::string("bbb\0", 4));
    EXPECT_EQ(all[2], std::string("ddd\0", 4));
}


TEST_F(FbtreeTest, DeleteRangeByRankSingleMiddle) {
    for (int i = 0; i < 5; i++) {
        fbtreeInsert(fbt, createBase26TestString("", "", i, 3));
    }
    /* Delete exactly one element at rank 2 */
    EXPECT_EQ(fbtreeDeleteRangeByRank(fbt, 2, 2, NULL, NULL), 1u);
    EXPECT_EQ(fbtreeLength(fbt), 4u);
    expectValid();

    auto remaining = collectForward();
    EXPECT_EQ(remaining.size(), 4u);
    EXPECT_EQ(remaining[0], std::string("AAA\0", 4));
    EXPECT_EQ(remaining[1], std::string("AAB\0", 4));
    EXPECT_EQ(remaining[2], std::string("AAD\0", 4));
    EXPECT_EQ(remaining[3], std::string("AAE\0", 4));
}

TEST_F(FbtreeTest, DeleteRangeByScoreAdjacentExclusive) {
    fbtreeInsert(fbt, createString("AAAAAAAAelem_0"));
    fbtreeInsert(fbt, createString("BBBBBBBBelem_1"));
    fbtreeInsert(fbt, createString("CCCCCCCCelem_2"));

    /* Both exclusive on adjacent scores B..C: nothing between them */
    EXPECT_EQ(fbtreeDeleteRangeByScore(fbt, "BBBBBBBB", "CCCCCCCC", 1, 1, NULL, NULL), 0u);
    EXPECT_EQ(fbtreeLength(fbt), 3u);
    expectValid();
}

TEST_F(FbtreeTest, DeleteRangeByValueAdjacentExclusive) {
    insert("aaa");
    insert("bbb");
    insert("ccc");

    /* Both exclusive on adjacent values: nothing between bbb and ccc */
    sds min_val = createString("bbb");
    sds max_val = createString("ccc");
    EXPECT_EQ(fbtreeDeleteRangeByValue(fbt, min_val, max_val, 1, 1, NULL, NULL), 0u);
    EXPECT_EQ(fbtreeLength(fbt), 3u);
    sdsfree(min_val);
    sdsfree(max_val);
    expectValid();

    auto remaining = collectForward();
    EXPECT_EQ(remaining.size(), 3u);
    EXPECT_EQ(remaining[0], std::string("aaa\0", 4));
    EXPECT_EQ(remaining[1], std::string("bbb\0", 4));
    EXPECT_EQ(remaining[2], std::string("ccc\0", 4));
}


TEST_F(FbtreeTest, DeleteRangeByRankSweep) {
    /* Sweep many start/end combinations on a multilevel tree to exercise
     * every possible split point in the optimized range deletion. */
    const int N = NODE_SIZE * 4;
    unsigned long step = NODE_SIZE / 2;

    /* Build reference set once */
    std::vector<std::string> all_elements;
    for (int i = 0; i < N; i++) {
        sds s = createBase26TestString("k_", "", i, 5);
        all_elements.emplace_back(s, sdslen(s));
        sdsfree(s);
    }

    for (unsigned long start = 0; start < (unsigned long)N; start += step) {
        for (unsigned long end = start; end < (unsigned long)N; end += step) {
            fbtreeIndex *tree = fbtreeCreate();
            for (int i = 0; i < N; i++) {
                fbtreeInsert(tree, createBase26TestString("k_", "", i, 5));
            }

            unsigned long clamped_end = end >= (unsigned long)N ? (unsigned long)(N - 1) : end;
            unsigned long expected = clamped_end - start + 1;

            unsigned long deleted = fbtreeDeleteRangeByRank(tree, start, end, NULL, NULL);
            unsigned long remaining = fbtreeLength(tree);

            EXPECT_EQ(deleted, expected)
                << "start=" << start << " end=" << end;
            EXPECT_EQ(remaining, (unsigned long)N - deleted)
                << "start=" << start << " end=" << end;
            EXPECT_TRUE(fbtreeDebugValidate(tree, false, NULL, 0))
                << "Validation failed: start=" << start << " end=" << end;

            /* Verify surviving elements match expected */
            fbtreeIterator it;
            fbtreeInitIterator(&it, tree);
            const_sds pos;
            size_t idx = 0;
            while ((pos = fbtreeNext(&it)) != nullptr) {
                /* Find the next expected surviving element */
                while (idx >= start && idx <= clamped_end) idx++;
                ASSERT_LT(idx, (size_t)N)
                    << "Too many elements after delete: start=" << start << " end=" << end;
                EXPECT_EQ(std::string(pos, sdslen(pos)), all_elements[idx])
                    << "Wrong element at position: start=" << start << " end=" << end << " idx=" << idx;
                idx++;
            }

            fbtreeFree(tree);
        }
    }
}

/* ========== Edge Range Deletion Tests (start/end of tree, multilevel) ========== */

/* Delete a large range from the start of a multilevel tree. Ensures inner
 * nodes are removed, leftmost_leaf cache is updated, and merge enforcement
 * holds after deleting from the left edge. */


TEST_F(FbtreeTest, DeleteRangeCallbackNull) {
    for (int i = 0; i < 20; i++) {
        fbtreeInsert(fbt, createBase26TestString("", "", i, 3));
    }
    expectValid();

    unsigned long deleted = fbtreeDeleteRangeByRank(fbt, 5, 14, NULL, NULL);
    EXPECT_EQ(deleted, 10u);
    EXPECT_EQ(fbtreeLength(fbt), 10u);
    expectValid();
}

/* ========== Node Merge Unit Tests ========== */

/* Insert enough items to create 2 leaves, then delete from one leaf until
 * underflow triggers a merge back to a single leaf. */


/* Build a 3-level tree, delete enough items to cause inner node underflow
 * and merge. */
TEST_F(FbtreeTest, NodeMergeInner) {
    /* Build a 3-level tree */
    const int count = TEST_THREE_LEVEL_ITEMS;
    char buf[16];
    sds *inserted = (sds *)zmalloc(count * sizeof(sds));
    for (int i = 0; i < count; i++) {
        snprintf(buf, sizeof(buf), "key_%05d", i);
        inserted[i] = fbtreeInsert(fbt, createString(buf));
    }
    expectValid();
    EXPECT_EQ(fbtreeLength(fbt), (size_t)count);

    /* Delete a large portion of items from the beginning. This will cause
     * multiple leaf merges, which in turn remove children from inner nodes,
     * eventually causing inner node underflow and merge. */
    int to_delete = count * 3 / 4;
    for (int i = 0; i < to_delete; i++) {
        EXPECT_TRUE(fbtreeDelete(fbt, inserted[i]));
    }
    int remaining = count - to_delete;
    EXPECT_EQ(fbtreeLength(fbt), (size_t)remaining);
    expectValid();

    /* Verify iteration produces correct sorted order */
    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    for (int i = to_delete; i < count; i++) {
        snprintf(buf, sizeof(buf), "key_%05d", i);
        ASSERT_NE(pos = fbtreeNext(&it), nullptr);
        EXPECT_EQ(memcmp(pos, buf, strlen(buf) + 1), 0);
    }
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);

    zfree(inserted);
}

/* Build a tree where deletes trigger merges at multiple levels as the
 * recursion unwinds. */
TEST_F(FbtreeTest, NodeMergeCascading) {
    /* Build a 3-level tree */
    const int count = TEST_THREE_LEVEL_ITEMS;
    char buf[16];
    sds *inserted = (sds *)zmalloc(count * sizeof(sds));
    for (int i = 0; i < count; i++) {
        snprintf(buf, sizeof(buf), "cas_%05d", i);
        inserted[i] = fbtreeInsert(fbt, createString(buf));
    }
    expectValid();

    /* Delete most items, leaving very few. This forces cascading merges:
     * leaf merges → inner node child removal → inner node underflow → inner merge.
     * Delete all but ~20 items spread across the range. */
    for (int i = 0; i < count; i++) {
        /* Keep every (count/20)th item */
        if (i % (count / 20) == 0) continue;
        EXPECT_TRUE(fbtreeDelete(fbt, inserted[i]));
    }
    expectValid();

    /* Verify remaining items are correct */
    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    const_sds prev_pos = nullptr;
    int iter_count = 0;
    while ((pos = fbtreeNext(&it)) != nullptr) {
        if (prev_pos) {
            EXPECT_LT(sdscmp(prev_pos, pos), 0) << "Sorted order violated after cascading merge";
        }
        prev_pos = pos;
        iter_count++;
    }
    EXPECT_EQ((size_t)iter_count, fbtreeLength(fbt));

    zfree(inserted);
}

/* Build a tree where the underflowed node's sibling has NODE_SIZE items,
 * so merge is impossible. */


/* Verify that after merging the leftmost or rightmost leaf, the cache
 * pointers are correct. */
TEST_F(FbtreeTest, NodeMergeLeafCacheUpdate) {
    const int count = NODE_SIZE * 3;
    char buf[16];
    sds *inserted = (sds *)zmalloc(count * sizeof(sds));
    for (int i = 0; i < count; i++) {
        snprintf(buf, sizeof(buf), "cache_%04d", i);
        inserted[i] = fbtreeInsert(fbt, createString(buf));
    }
    expectValid();

    /* Part 1: Delete from leftmost leaf until merge, verify leftmost_leaf cache
     * is correct via forward iteration. */
    for (int i = 0; i < NODE_SIZE; i++) {
        EXPECT_TRUE(fbtreeDelete(fbt, inserted[i]));
    }
    expectValid();

    /* Forward iteration should start from the correct leftmost leaf */
    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    snprintf(buf, sizeof(buf), "cache_%04d", NODE_SIZE);
    EXPECT_EQ(memcmp(pos, buf, strlen(buf) + 1), 0)
        << "leftmost_leaf cache incorrect after merge";

    /* Part 2: Delete from rightmost leaf until merge, verify rightmost_leaf cache
     * is correct via backward iteration. */
    for (int i = count - 1; i >= count - NODE_SIZE; i--) {
        EXPECT_TRUE(fbtreeDelete(fbt, inserted[i]));
    }
    expectValid();

    /* Backward iteration should start from the correct rightmost leaf */
    fbtreeInitIterator(&it, fbt);
    ASSERT_NE(pos = fbtreePrev(&it), nullptr);
    snprintf(buf, sizeof(buf), "cache_%04d", count - NODE_SIZE - 1);
    EXPECT_EQ(memcmp(pos, buf, strlen(buf) + 1), 0)
        << "rightmost_leaf cache incorrect after merge";

    zfree(inserted);
}

/* Validation failures report which check failed and where. Corrupt an inner
 * node's stored subtree size, expect a detailed message, then restore. */
TEST_F(FbtreeTest, DebugValidateReportsFailureDetail) {
    char buf[16];
    const int count = leafCapFor(8) * 2;
    for (int i = 0; i < count; i++) {
        snprintf(buf, sizeof(buf), "key_%03d", i);
        fbtreeInsert(fbt, createString(buf));
    }
    ASSERT_FALSE(fbt->root->is_leaf);

    char errmsg[256];
    ASSERT_TRUE(fbtreeDebugValidate(fbt, false, errmsg, sizeof(errmsg)));
    EXPECT_STREQ(errmsg, "");

    innerNode *root = (innerNode *)(void *)fbt->root;
    fbtreeInnerSizes(root)[0] += 1;
    ASSERT_FALSE(fbtreeDebugValidate(fbt, false, errmsg, sizeof(errmsg)));
    EXPECT_NE(strstr(errmsg, "stored subtree size"), nullptr) << "errmsg: " << errmsg;

    fbtreeInnerSizes(root)[0] -= 1;
    ASSERT_TRUE(fbtreeDebugValidate(fbt, false, errmsg, sizeof(errmsg)));
    EXPECT_STREQ(errmsg, "");
}

/* Range delete that leaves boundary nodes underflowed, verify merges
 * happen via fbtreeDebugValidate. */
TEST_F(FbtreeTest, NodeMergeRangeDelete) {
    const int count = NODE_SIZE * 4;
    for (int i = 0; i < count; i++) {
        fbtreeInsert(fbt, createBase26TestString("rng_", "", i, 5));
    }
    expectValid();

    /* Delete a range from the middle that spans multiple leaves.
     * The boundary leaves (partially deleted) may underflow and trigger merges. */
    unsigned long start = NODE_SIZE + 5;
    unsigned long end = NODE_SIZE * 3 - 5;
    unsigned long expected_deleted = end - start + 1;
    EXPECT_EQ(fbtreeDeleteRangeByRank(fbt, start, end, NULL, NULL), expected_deleted);
    EXPECT_EQ(fbtreeLength(fbt), (unsigned long)(count - expected_deleted));
    expectValid();

    /* Verify sorted iteration still works */
    auto remaining = collectForward();
    EXPECT_EQ(remaining.size(), (size_t)(count - expected_deleted));

    /* Verify backward iteration matches */
    auto backward = collectBackward();
    EXPECT_EQ(backward.size(), remaining.size());
}

/* Merge reduces root to single child, verify root collapses correctly. */
TEST_F(FbtreeTest, NodeMergeRootCollapse) {
    /* Insert just enough to create a 2-level tree (root inner + 2 leaves).
     * Then delete until one leaf is empty/merged, leaving root with 1 child.
     * Root should collapse to that single child (a leaf). */
    const int count = NODE_SIZE + 1;
    char buf[16];
    sds *inserted = (sds *)zmalloc(count * sizeof(sds));
    for (int i = 0; i < count; i++) {
        snprintf(buf, sizeof(buf), "root_%03d", i);
        inserted[i] = fbtreeInsert(fbt, createString(buf));
    }
    expectValid();

    /* Delete all but a handful of items. After merges, the root should collapse
     * from an inner node to a leaf node. */
    int keep = 5;
    for (int i = 0; i < count - keep; i++) {
        EXPECT_TRUE(fbtreeDelete(fbt, inserted[i]));
    }
    EXPECT_EQ(fbtreeLength(fbt), (size_t)keep);
    expectValid();

    /* Verify the remaining items are correct */
    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    for (int i = count - keep; i < count; i++) {
        snprintf(buf, sizeof(buf), "root_%03d", i);
        ASSERT_NE(pos = fbtreeNext(&it), nullptr);
        EXPECT_EQ(memcmp(pos, buf, strlen(buf) + 1), 0);
    }
    EXPECT_EQ(pos = fbtreeNext(&it), nullptr);

    zfree(inserted);
}

/* Pop operations that trigger leaf merges, verify tree invariants. */


/* ========== Property-Based Tests for Node Merging ========== */

/* Helper: generate a unique key using a monotonic counter for deterministic uniqueness. */
static sds generateUniqueKey(const char *prefix, int counter, unsigned int *seed) {
    char buf[32];
    (void)seed; /* seed available for future use */
    snprintf(buf, sizeof(buf), "%s%08d", prefix, counter);
    return createString(buf);
}

/* child_num_items consistency: for any FBTree built by any sequence of inserts
 * and deletes, and for any inner node in that tree,
 * child_num_items[i] == children[i]->num_items. */
TEST_F(FbtreeTest, PropertyChildNumItemsConsistency) {
    fbtreeFree(fbt);
    fbt = nullptr;

    const int NUM_ITERATIONS = 150;
    unsigned int seed = 100;
    int key_counter = 0;

    for (int iter = 0; iter < NUM_ITERATIONS; iter++) {
        fbtreeIndex *tree = fbtreeCreate();

        /* Vary tree size: single-leaf, 2-level, 3-level */
        int target_size;
        if (iter < 50) {
            target_size = 1 + (rand_r(&seed) % NODE_SIZE);
        } else if (iter < 100) {
            target_size = NODE_SIZE + 1 + (rand_r(&seed) % 300);
        } else {
            target_size = 400 + (rand_r(&seed) % 1600);
        }

        /* Insert phase */
        for (int i = 0; i < target_size; i++) {
            sds s = generateUniqueKey("c1_", key_counter++, &seed);
            fbtreeInsert(tree, s);
        }

        /* Delete phase: delete a random subset using rank-based lookup */
        int num_deletes = (int)(rand_r(&seed) % (target_size + 1));
        for (int d = 0; d < num_deletes && fbtreeLength(tree) > 0; d++) {
            unsigned long len = fbtreeLength(tree);
            unsigned long rank = rand_r(&seed) % len;
            const_sds item = fbtreeGetAtRank(tree, rank);
            ASSERT_NE(item, nullptr);
            fbtreeDelete(tree, item);
        }

        /* Validate child_num_items consistency after all operations */
        if (fbtreeLength(tree) > 0) {
            ASSERT_TRUE(fbtreeDebugValidate(tree, false, NULL, 0))
                << "Validation failed after deletes, iter=" << iter;
        }

        fbtreeFree(tree);
    }
}

/* Sorted order preserved after merges: for any FBTree and any sequence of
 * insert and delete operations, iterating forward produces non-decreasing
 * order, backward produces non-increasing order. */
TEST_F(FbtreeTest, PropertySortedOrderAfterMerges) {
    fbtreeFree(fbt);
    fbt = nullptr;

    const int NUM_ITERATIONS = 150;
    unsigned int seed = 200;
    int key_counter = 0;

    for (int iter = 0; iter < NUM_ITERATIONS; iter++) {
        fbtreeIndex *tree = fbtreeCreate();

        /* Vary tree size to trigger merges */
        int target_size;
        if (iter < 50) {
            target_size = 10 + (rand_r(&seed) % 60);
        } else if (iter < 100) {
            target_size = NODE_SIZE + 1 + (rand_r(&seed) % 300);
        } else {
            target_size = 400 + (rand_r(&seed) % 4600);
        }

        /* Insert phase */
        for (int i = 0; i < target_size; i++) {
            sds s = generateUniqueKey("c2_", key_counter++, &seed);
            fbtreeInsert(tree, s);
        }

        /* Delete enough to trigger merges using rank-based lookup */
        int num_deletes = target_size / 2 + (rand_r(&seed) % (target_size / 2 + 1));
        for (int d = 0; d < num_deletes && fbtreeLength(tree) > 0; d++) {
            unsigned long len = fbtreeLength(tree);
            unsigned long rank = rand_r(&seed) % len;
            const_sds item = fbtreeGetAtRank(tree, rank);
            if (item) fbtreeDelete(tree, item);
        }

        /* Verify forward iteration is non-decreasing */
        {
            fbtreeIterator it;
            fbtreeInitIterator(&it, tree);
            const_sds pos;
            const_sds prev = nullptr;
            int count = 0;
            while ((pos = fbtreeNext(&it)) != nullptr) {
                if (prev) {
                    ASSERT_LE(sdscmp(prev, pos), 0)
                        << "Forward order violated at iter=" << iter << " count=" << count;
                }
                prev = pos;
                count++;
            }
            ASSERT_EQ((size_t)count, fbtreeLength(tree))
                << "Forward count mismatch at iter=" << iter;
        }

        /* Verify backward iteration is non-increasing */
        {
            fbtreeIterator it;
            fbtreeInitIterator(&it, tree);
            const_sds pos;
            const_sds prev = nullptr;
            int count = 0;
            while ((pos = fbtreePrev(&it)) != nullptr) {
                if (prev) {
                    ASSERT_GE(sdscmp(prev, pos), 0)
                        << "Backward order violated at iter=" << iter << " count=" << count;
                }
                prev = pos;
                count++;
            }
            ASSERT_EQ((size_t)count, fbtreeLength(tree))
                << "Backward count mismatch at iter=" << iter;
        }

        fbtreeFree(tree);
    }
}

/* Tree invariants hold after any operation: for any FBTree and any sequence
 * of operations (single delete, pop min/max, range delete),
 * fbtreeDebugValidate returns true. */
TEST_F(FbtreeTest, PropertyTreeInvariantsAfterAnyOperation) {
    fbtreeFree(fbt);
    fbt = nullptr;

    const int NUM_ITERATIONS = 150;
    unsigned int seed = 300;
    int key_counter = 0;

    for (int iter = 0; iter < NUM_ITERATIONS; iter++) {
        fbtreeIndex *tree = fbtreeCreate();

        /* Vary tree size */
        int target_size;
        if (iter < 50) {
            target_size = 5 + (rand_r(&seed) % 60);
        } else if (iter < 100) {
            target_size = NODE_SIZE + 1 + (rand_r(&seed) % 300);
        } else {
            target_size = 400 + (rand_r(&seed) % 1600);
        }

        /* Insert phase */
        for (int i = 0; i < target_size; i++) {
            sds s = generateUniqueKey("c3_", key_counter++, &seed);
            fbtreeInsert(tree, s);
        }
        ASSERT_TRUE(fbtreeDebugValidate(tree, false, NULL, 0))
            << "Validation failed after inserts, iter=" << iter;

        /* Mixed operation phase: use rank-based operations to avoid pointer tracking */
        int num_ops = target_size / 2 + (rand_r(&seed) % (target_size / 2 + 1));
        for (int op = 0; op < num_ops && fbtreeLength(tree) > 0; op++) {
            int op_type = rand_r(&seed) % 4;
            unsigned long len = fbtreeLength(tree);

            if (op_type == 0 && len > 0) {
                /* Delete by rank: get item at random rank, then delete it */
                unsigned long rank = rand_r(&seed) % len;
                const_sds item = fbtreeGetAtRank(tree, rank);
                if (item) fbtreeDelete(tree, item);
            } else if (op_type == 1 && len > 0) {
                /* Pop min */
                sds popped = fbtreePopMin(tree);
                if (popped) sdsfree(popped);
            } else if (op_type == 2 && len > 0) {
                /* Pop max */
                sds popped = fbtreePopMax(tree);
                if (popped) sdsfree(popped);
            } else if (len >= 2) {
                /* Range delete by rank */
                unsigned long start = rand_r(&seed) % len;
                unsigned long end = start + (rand_r(&seed) % (len - start));
                if (end >= len) end = len - 1;
                fbtreeDeleteRangeByRank(tree, start, end, NULL, NULL);
            }

            ASSERT_TRUE(fbtreeDebugValidate(tree, false, NULL, 0))
                << "Validation failed after op " << op << " type=" << op_type
                << " iter=" << iter;
        }

        fbtreeFree(tree);
    }
}

/* Insert-then-delete-all round trip: for any set of N randomly generated
 * strings, inserting all N then deleting all N results in an empty tree
 * with zero memory leaks. */
TEST_F(FbtreeTest, PropertyInsertDeleteAllRoundTrip) {
    fbtreeFree(fbt);
    fbt = nullptr;

    const int NUM_ITERATIONS = 150;
    unsigned int seed = 400;
    int key_counter = 0;

    for (int iter = 0; iter < NUM_ITERATIONS; iter++) {
        size_t mem_before_iter = zmalloc_used_memory();

        int n;
        if (iter < 50) {
            n = 1 + (rand_r(&seed) % 60);
        } else if (iter < 100) {
            n = NODE_SIZE + 1 + (rand_r(&seed) % 300);
        } else {
            n = 400 + (rand_r(&seed) % 4600);
        }

        /* Choose deletion strategy: 0=random delete, 1=pop-min, 2=pop-max */
        int strategy = iter % 3;

        fbtreeIndex *tree = fbtreeCreate();
        std::vector<sds> inserted_items;

        for (int i = 0; i < n; i++) {
            sds s = generateUniqueKey("c4_", key_counter++, &seed);
            sds ins = fbtreeInsert(tree, s);
            inserted_items.push_back(ins);
        }

        if (strategy == 0) {
            /* Delete all in random order by pointer */
            while (!inserted_items.empty()) {
                int idx = rand_r(&seed) % inserted_items.size();
                ASSERT_TRUE(fbtreeDelete(tree, inserted_items[idx]))
                    << "Delete failed at iter=" << iter;
                inserted_items.erase(inserted_items.begin() + idx);
            }
        } else if (strategy == 1) {
            /* Pop min all */
            inserted_items.clear();
            while (fbtreeLength(tree) > 0) {
                sds popped = fbtreePopMin(tree);
                ASSERT_NE(popped, nullptr) << "PopMin returned null, iter=" << iter;
                sdsfree(popped);
            }
        } else {
            /* Pop max all */
            inserted_items.clear();
            while (fbtreeLength(tree) > 0) {
                sds popped = fbtreePopMax(tree);
                ASSERT_NE(popped, nullptr) << "PopMax returned null, iter=" << iter;
                sdsfree(popped);
            }
        }

        ASSERT_EQ(fbtreeLength(tree), 0u) << "Tree not empty after delete-all, iter=" << iter;
        fbtreeFree(tree);
        ASSERT_EQ(zmalloc_used_memory(), mem_before_iter)
            << "Memory leak detected at iter=" << iter << " strategy=" << strategy;
    }
}

/* Merge enforcement — no unnecessarily sparse nodes: for any FBTree after any
 * sequence of inserts and deletes, no non-root node has num_items < MIN_FILL
 * unless all siblings have num_items + node.num_items > NODE_SIZE. */
TEST_F(FbtreeTest, LookupWithParentPrefixExceedingChildPrefix) {
    /* Insert a small number of "59" items, then fill the tree with "60" items.
     * This creates a root whose anchors all share "60" as a prefix, but the
     * leftmost child contains "59" items with a shorter common prefix. */
    char buf[24];

    /* Insert a few items with prefix "59" */
    for (int i = 0; i < 5; i++) {
        snprintf(buf, sizeof(buf), "59_%06d", i);
        fbtreeInsert(fbt, createString(buf));
    }

    /* Insert many items with prefix "60" to force splits and create a
     * multi-level tree where most anchors start with "60" */
    for (int i = 0; i < NODE_SIZE * 4; i++) {
        snprintf(buf, sizeof(buf), "60_%06d", i);
        fbtreeInsert(fbt, createString(buf));
    }
    expectValid();

    /* Verify all "59" items are findable via GetRankOfItem (uses validated_len) */
    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds pos;
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "59_", 3), 0);

    /* Seek to a "59" value — must route to the correct child despite
     * the parent's prefix being "60" (longer than child's prefix) */
    sds seek_val = createString("59_000000");
    fbtreeInitIterator(&it, fbt);
    fbtreeSeekToValue(seek_val, &it);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "59_000000", 10), 0);
    sdsfree(seek_val);

    /* Seek to something between "59" and "60" */
    seek_val = createString("59_zzzzzz");
    fbtreeInitIterator(&it, fbt);
    fbtreeSeekToValue(seek_val, &it);
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "60_", 3), 0);
    sdsfree(seek_val);

    /* Verify full iteration order */
    fbtreeInitIterator(&it, fbt);
    const_sds prev = nullptr;
    int count = 0;
    while ((pos = fbtreeNext(&it)) != nullptr) {
        if (prev) {
            EXPECT_LT(sdscmp(prev, pos), 0) << "Order violated at " << count;
        }
        prev = pos;
        count++;
    }
    EXPECT_EQ((size_t)count, fbtreeLength(fbt));
}

/* After bulk deletion, a parent's prefix can exceed a child's prefix.
 * This test constructs that scenario and verifies lookups still work:
 * - Build a tree where all anchors share a long prefix (e.g., "prefix_06...")
 * - But the leftmost child contains items with a shorter common prefix
 *   (e.g., "prefix_05..." through "prefix_06...")
 * - After deleting middle children, the parent's prefix grows
 * - Lookups for keys below the prefix (e.g., "prefix_05...") must still
 *   route to the correct leftmost child via the prefix < comparison */
TEST_F(FbtreeTest, LookupAfterPrefixGrowthFromBulkDelete) {
    /* Build a tree with items spanning prefix_050000 through prefix_069999.
     * The root's children will have anchors like prefix_05XXXX and prefix_06XXXX,
     * giving the root a short prefix ("prefix_0"). After deleting the middle
     * range, the remaining children may all start with "prefix_06", growing
     * the root's prefix to "prefix_06" while the leftmost child still has
     * items starting with "prefix_05". */
    const int N = NODE_SIZE * 6;
    char buf[24];
    sds *inserted = (sds *)zmalloc(N * sizeof(sds));

    for (int i = 0; i < N; i++) {
        snprintf(buf, sizeof(buf), "prefix_%06d", 50000 + i);
        inserted[i] = fbtreeInsert(fbt, createString(buf));
    }
    expectValid();

    /* Delete a range from the middle that removes all "prefix_05XXXX" items
     * except those in the leftmost child. This should cause the parent's
     * prefix to grow past the leftmost child's prefix. */
    unsigned long start = NODE_SIZE;
    unsigned long end = N / 2;
    fbtreeDeleteRangeByRank(fbt, start, end, NULL, NULL);
    expectValid();

    /* Now look up items that are still in the tree — especially the early
     * ones whose prefix diverges from the parent's grown prefix */
    for (unsigned long i = 0; i < start; i++) {
        long rank = fbtreeGetIndexOfItem(fbt, inserted[i]);
        EXPECT_GE(rank, 0) << "Failed to find item at original index " << i;
    }

    /* Look up via SeekToValue for a key below the parent's prefix */
    sds seek_val = createString("prefix_050000");
    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    fbtreeSeekToValue(seek_val, &it);
    const_sds pos;
    ASSERT_NE(pos = fbtreeNext(&it), nullptr);
    EXPECT_EQ(memcmp(pos, "prefix_050000", 14), 0);
    sdsfree(seek_val);

    /* Verify forward iteration produces all remaining elements in order */
    fbtreeInitIterator(&it, fbt);
    const_sds prev = nullptr;
    int count = 0;
    while ((pos = fbtreeNext(&it)) != nullptr) {
        if (prev) {
            EXPECT_LT(sdscmp(prev, pos), 0) << "Sorted order violated at position " << count;
        }
        prev = pos;
        count++;
    }
    EXPECT_EQ((size_t)count, fbtreeLength(fbt));

    zfree(inserted);
}

/* After any range delete, all remaining items must be findable
 * via fbtreeGetIndexOfItem. This catches lookup routing bugs. */
TEST_F(FbtreeTest, PropertyAllItemsFindableAfterRangeDelete) {
    fbtreeFree(fbt);
    fbt = nullptr;

    const int NUM_ITERATIONS = 100;
    unsigned int seed = 9999;
    int key_counter = 0;

    for (int iter = 0; iter < NUM_ITERATIONS; iter++) {
        int N;
        if (iter < 30) {
            N = 10 + (rand_r(&seed) % 50);
        } else if (iter < 70) {
            N = NODE_SIZE + 1 + (rand_r(&seed) % 300);
        } else {
            N = 500 + (rand_r(&seed) % 4500);
        }

        fbtreeIndex *tree = fbtreeCreate();
        std::vector<sds> items;
        items.reserve(N);

        for (int i = 0; i < N; i++) {
            char buf[24];
            snprintf(buf, sizeof(buf), "fi_%08d", key_counter++);
            sds ins = fbtreeInsert(tree, createString(buf));
            items.push_back(ins);
        }

        /* Delete a random range */
        unsigned long start_rank = rand_r(&seed) % N;
        unsigned long end_rank = start_rank + (rand_r(&seed) % (N - start_rank));
        fbtreeDeleteRangeByRank(tree, start_rank, end_rank, NULL, NULL);

        /* Every surviving item must be findable */
        unsigned long remaining = fbtreeLength(tree);
        for (unsigned long r = 0; r < remaining; r++) {
            const_sds at_rank = fbtreeGetAtRank(tree, r);
            ASSERT_NE(at_rank, nullptr) << "iter=" << iter << " rank=" << r;
            long found_rank = fbtreeGetIndexOfItem(tree, at_rank);
            ASSERT_EQ(found_rank, (long)r)
                << "iter=" << iter << " rank=" << r
                << " item found at wrong rank " << found_rank;
        }

        fbtreeFree(tree);
    }
}

/* SeekToValue must find the correct element after range
 * deletion creates parent->prefix_len > child->prefix_len scenarios. */
TEST_F(FbtreeTest, PropertySeekCorrectAfterRangeDelete) {
    fbtreeFree(fbt);
    fbt = nullptr;

    const int NUM_ITERATIONS = 100;
    unsigned int seed = 7777;
    int key_counter = 0;

    for (int iter = 0; iter < NUM_ITERATIONS; iter++) {
        int N;
        if (iter < 30) {
            N = 10 + (rand_r(&seed) % 50);
        } else if (iter < 70) {
            N = NODE_SIZE + 1 + (rand_r(&seed) % 300);
        } else {
            N = 500 + (rand_r(&seed) % 4500);
        }

        fbtreeIndex *tree = fbtreeCreate();
        for (int i = 0; i < N; i++) {
            char buf[24];
            snprintf(buf, sizeof(buf), "sk_%08d", key_counter++);
            fbtreeInsert(tree, createString(buf));
        }

        /* Delete a random range */
        unsigned long start_rank = rand_r(&seed) % N;
        unsigned long end_rank = start_rank + (rand_r(&seed) % (N - start_rank));
        fbtreeDeleteRangeByRank(tree, start_rank, end_rank, NULL, NULL);

        /* Collect remaining elements */
        std::vector<std::string> remaining;
        {
            fbtreeIterator it;
            fbtreeInitIterator(&it, tree);
            const_sds pos;
            while ((pos = fbtreeNext(&it)) != nullptr) {
                remaining.emplace_back(pos, sdslen(pos));
            }
        }

        if (remaining.empty()) {
            fbtreeFree(tree);
            continue;
        }

        /* Seek to each remaining element and verify correct positioning */
        for (size_t i = 0; i < remaining.size(); i += (remaining.size() / 20 > 0 ? remaining.size() / 20 : 1)) {
            sds seek_val = sdsnewlen(remaining[i].data(), remaining[i].size());
            fbtreeIterator it;
            fbtreeInitIterator(&it, tree);
            fbtreeSeekToValue(seek_val, &it);
            const_sds pos;
            ASSERT_NE(pos = fbtreeNext(&it), nullptr)
                << "iter=" << iter << " seek failed for element " << i;
            ASSERT_EQ(sdscmp(pos, seek_val), 0)
                << "iter=" << iter << " seek returned wrong element at " << i;
            sdsfree(seek_val);
        }

        /* Also seek for a value before the first element */
        sds before = createString("A_before_everything");
        {
            fbtreeIterator it;
            fbtreeInitIterator(&it, tree);
            fbtreeSeekToValue(before, &it);
            const_sds pos;
            ASSERT_NE(pos = fbtreeNext(&it), nullptr)
                << "iter=" << iter << " seek before first element failed";
            /* Should return the first remaining element */
            ASSERT_EQ(std::string(pos, sdslen(pos)), remaining[0])
                << "iter=" << iter << " seek before first returned wrong element";
        }
        sdsfree(before);

        fbtreeFree(tree);
    }
}

TEST_F(FbtreeTest, Height) {
    char buf[16];

    /* Empty tree has no root: height 0. */
    EXPECT_EQ(fbtreeHeight(fbt), 0u);

    /* Single element lives in a single leaf root: height 1. */
    insert("k00000");
    EXPECT_EQ(fbtreeHeight(fbt), 1u);

    /* Fill that leaf to capacity: still a single leaf. */
    const int cap = leafCapFor(7);
    for (int i = 1; i < cap; i++) {
        snprintf(buf, sizeof(buf), "k%05d", i);
        insert(buf);
    }
    EXPECT_EQ(fbtreeHeight(fbt), 1u);

    /* One more item overflows the leaf and forces an inner root: height 2. */
    snprintf(buf, sizeof(buf), "k%05d", cap);
    insert(buf);
    EXPECT_EQ(fbtreeHeight(fbt), 2u);

    /* Enough items to fill a two-level tree and force a third level. */
    for (int i = cap + 1; i <= NODE_SIZE * cap + 1; i++) {
        snprintf(buf, sizeof(buf), "k%05d", i);
        insert(buf);
    }
    EXPECT_GT(fbtreeHeight(fbt), 2u);
}

/* ==========================================================================
 * Active-defrag scan tests. A defragfn that unconditionally relocates every
 * allocation (copy to a fresh block, free the original) lets LeakSanitizer and
 * AddressSanitizer catch stale references the real jemalloc-hinted path would
 * only expose under fragmentation.
 * ========================================================================== */

/* Relocate every allocation: copy to a new block and free the original, so any
 * surviving reference to the old block is a use-after-free ASAN will flag. */
static void *fbtreeDefragForceRelocate(void *ptr) {
    size_t sz = zmalloc_usable_size(ptr);
    void *newptr = zmalloc(sz);
    memcpy(newptr, ptr, sz);
    zfree(ptr);
    return newptr;
}

static void fbtreeDefragNoopItemCallback(sds old_item, sds new_item, void *ctx) {
    (void)old_item;
    (void)new_item;
    (void)ctx;
}

/* Counts item relocations reported to the scan. */
static void fbtreeDefragCountingItemCallback(sds old_item, sds new_item, void *ctx) {
    (void)old_item;
    (void)new_item;
    (*(int *)ctx)++;
}

/* Relocate only every Nth allocation (the rest stay put), to exercise the
 * partial-relocation paths a realistic jemalloc-hinted defragfn takes. */
static int g_fbtreeDefragCounter = 0;
static int g_fbtreeDefragEveryN = 1;
static void *fbtreeDefragEveryN(void *ptr) {
    if ((g_fbtreeDefragCounter++ % g_fbtreeDefragEveryN) != 0) return NULL;
    size_t sz = zmalloc_usable_size(ptr);
    void *newptr = zmalloc(sz);
    memcpy(newptr, ptr, sz);
    zfree(ptr);
    return newptr;
}

/* A defragfn that never relocates: the sweep must still traverse and terminate. */
static void *fbtreeDefragNoop(void *ptr) {
    (void)ptr;
    return NULL;
}

/* Force-relocate variant that counts invocations, for exactly-once accounting
 * across a full sweep. */
static int g_fbtreeDefragRelocations = 0;
static void *fbtreeDefragCountingForceRelocate(void *ptr) {
    g_fbtreeDefragRelocations++;
    return fbtreeDefragForceRelocate(ptr);
}

/* Count the inner nodes and leaves of a tree by structural walk, so tests can
 * assert how many allocations a sweep must visit. */
static void countTreeNodes(node *n, int *inner_count, int *leaf_count) {
    if (n->is_leaf) {
        (*leaf_count)++;
        return;
    }
    (*inner_count)++;
    innerNode *inner = (innerNode *)(void *)n;
    for (int i = 0; i < inner->header.num_items; i++) {
        countTreeNodes(fbtreeInnerChildren(inner)[i], inner_count, leaf_count);
    }
}

/* Count inner nodes whose shared prefix spilled to a separate heap block
 * (prefix_len > EMBED_PREFIX_LEN); each is one extra allocation a sweep must
 * relocate. */
static int countSpilledPrefixNodes(node *n) {
    if (n->is_leaf) return 0;
    innerNode *inner = (innerNode *)(void *)n;
    int count = (inner->prefix_len > EMBED_PREFIX_LEN) ? 1 : 0;
    for (int i = 0; i < inner->header.num_items; i++) {
        count += countSpilledPrefixNodes(fbtreeInnerChildren(inner)[i]);
    }
    return count;
}

/* Verify forward iteration yields exactly n keys formatted "key_%08d" for i in
 * [0, n), each stored with its trailing NUL (as insert()/createString do). */
static void verifyForwardKeys(fbtreeIndex *tree, int n) {
    char buf[32];
    fbtreeIterator it;
    fbtreeInitIterator(&it, tree);
    for (int i = 0; i < n; i++) {
        const_sds pos = fbtreeNext(&it);
        ASSERT_NE(pos, nullptr) << "missing element at index " << i;
        int len = snprintf(buf, sizeof(buf), "key_%08d", i) + 1;
        ASSERT_EQ((int)sdslen(pos), len) << "wrong length at index " << i;
        ASSERT_EQ(memcmp(pos, buf, len), 0) << "content changed at index " << i;
    }
    ASSERT_EQ(fbtreeNext(&it), nullptr) << "extra elements past index " << (n - 1);
}

/* Same as verifyForwardKeys but walking backward from the tail. */
static void verifyBackwardKeys(fbtreeIndex *tree, int n) {
    char buf[32];
    fbtreeIterator it;
    fbtreeInitIterator(&it, tree);
    for (int i = n - 1; i >= 0; i--) {
        const_sds pos = fbtreePrev(&it);
        ASSERT_NE(pos, nullptr) << "missing element at index " << i;
        int len = snprintf(buf, sizeof(buf), "key_%08d", i) + 1;
        ASSERT_EQ((int)sdslen(pos), len) << "wrong length at index " << i;
        ASSERT_EQ(memcmp(pos, buf, len), 0) << "content changed at index " << i;
    }
    ASSERT_EQ(fbtreePrev(&it), nullptr) << "extra elements before index 0";
}

/* Relocating a leaf's high-key item must update every ancestor anchor that
 * aliases it. The rightmost item of the whole tree is the high key at every
 * level, so a full sweep that relocates it exercises multi-level propagation.
 * fbtreeDebugValidate compares each anchor against its child's high key by
 * pointer and reads the anchor bytes, so a stale anchor fails it (and trips
 * ASAN on the freed block). */
TEST_F(FbtreeTest, DefragScanFixesAncestorAnchors) {
    enum { N = 5000 };
    char buf[32];
    for (int i = 0; i < N; i++) {
        snprintf(buf, sizeof(buf), "key_%08d", i);
        insert(buf);
    }
    ASSERT_FALSE(fbt->root->is_leaf) << "test needs a multi-level tree";

    unsigned long cursor = 0;
    int guard = 0;
    do {
        cursor = fbtreeDefragScan(fbt, cursor, fbtreeDefragNoopItemCallback, NULL, fbtreeDefragForceRelocate);
        ASSERT_LT(++guard, N + 100) << "sweep did not terminate";
    } while (cursor != 0);

    char err[256];
    ASSERT_TRUE(fbtreeDebugValidate(fbt, false, err, sizeof(err))) << err;

    verifyForwardKeys(fbt, N);
}

/* Relocating every leaf struct must repoint the parent child links, the
 * leaf-chain neighbors, and the leftmost/rightmost caches. A full sweep with a
 * force-relocate defragfn moves every leaf; the tree must stay valid and
 * iterate identically both directions, and rank seeks must still land right.
 * fbtreeDebugValidate cross-checks the caches against the real end leaves. */
TEST_F(FbtreeTest, DefragScanRelocatesLeafStructs) {
    enum { N = 5000 };
    char buf[32];
    for (int i = 0; i < N; i++) {
        snprintf(buf, sizeof(buf), "key_%08d", i);
        insert(buf);
    }
    ASSERT_FALSE(fbt->root->is_leaf) << "test needs a multi-level tree";

    unsigned long cursor = 0;
    int guard = 0;
    do {
        cursor = fbtreeDefragScan(fbt, cursor, fbtreeDefragNoopItemCallback, NULL, fbtreeDefragForceRelocate);
        ASSERT_LT(++guard, N + 100) << "sweep did not terminate";
    } while (cursor != 0);

    char err[256];
    ASSERT_TRUE(fbtreeDebugValidate(fbt, false, err, sizeof(err))) << err;

    verifyForwardKeys(fbt, N);
    verifyBackwardKeys(fbt, N);

    /* Rank seeks must still land on the right elements after relocation. */
    unsigned long ranks[] = {0, 1, N / 2, N - 1};
    for (size_t k = 0; k < sizeof(ranks) / sizeof(ranks[0]); k++) {
        unsigned long r = ranks[k];
        fbtreeIterator it;
        fbtreeInitIterator(&it, fbt);
        fbtreeSeekToRank(&it, r);
        const_sds pos = fbtreeNext(&it);
        ASSERT_NE(pos, nullptr) << "seek to rank " << r << " found nothing";
        int len = snprintf(buf, sizeof(buf), "key_%08lu", r) + 1;
        ASSERT_EQ(memcmp(pos, buf, len), 0) << "wrong element at rank " << r;
    }
}

/* The scan must relocate every inner node and repoint parent child
 * links (and the root), across a single-leaf tree (no inner nodes: a no-op),
 * a two-level tree (inner root over leaves), and a three-level tree (inner
 * root over inner nodes). The scan relocates each inner node in the call that
 * visits its leftmost descendant leaf, so a full force-relocate sweep must
 * touch every allocation exactly once: every inner node, every leaf, and
 * every item. The tree must then validate and iterate identically. */
TEST_F(FbtreeTest, DefragScanRelocatesInnerNodes) {
    int shapes[] = {5, 100, 5000};
    for (size_t s = 0; s < sizeof(shapes) / sizeof(shapes[0]); s++) {
        int n = shapes[s];
        fbtreeIndex *tree = fbtreeCreate();
        char buf[32];
        for (int i = 0; i < n; i++) {
            snprintf(buf, sizeof(buf), "key_%08d", i);
            fbtreeInsert(tree, createString(buf));
        }

        int inner_count = 0, leaf_count = 0;
        countTreeNodes(tree->root, &inner_count, &leaf_count);

        g_fbtreeDefragRelocations = 0;
        unsigned long cursor = 0;
        int guard = 0;
        do {
            cursor = fbtreeDefragScan(tree, cursor, fbtreeDefragNoopItemCallback, NULL, fbtreeDefragCountingForceRelocate);
            ASSERT_LT(++guard, n + 100) << "n=" << n << ": sweep did not terminate";
        } while (cursor != 0);

        EXPECT_EQ(g_fbtreeDefragRelocations, inner_count + leaf_count)
            << "n=" << n << ": every inner node (" << inner_count << "), leaf ("
            << leaf_count << "), and item should relocate exactly once";

        char err[256];
        ASSERT_TRUE(fbtreeDebugValidate(tree, false, err, sizeof(err))) << "n=" << n << ": " << err;
        ASSERT_EQ(fbtreeLength(tree), (unsigned long)n) << "n=" << n;
        verifyForwardKeys(tree, n);

        fbtreeFree(tree);
    }
}

/* An inner node whose shared prefix exceeds the embedded capacity stores the
 * prefix in a separate heap block. The sweep must relocate that block along
 * with its owning node and re-store the pointer: with a force-relocate
 * defragfn the old block is freed, so a stale pointer inside the node copy
 * is a use-after-free on the next prefix-guided descent (ASAN verifies). */
TEST_F(FbtreeTest, DefragScanRelocatesSpilledPrefixBlocks) {
    const size_t prefix_len = EMBED_PREFIX_LEN + 46;
    enum { N = 5000 };
    char suffix[8];
    for (int i = 0; i < N; i++) {
        snprintf(suffix, sizeof(suffix), "s%05d", i);
        fbtreeInsert(fbt, createPrefixString("P", prefix_len, suffix));
    }

    int inner_count = 0, leaf_count = 0;
    countTreeNodes(fbt->root, &inner_count, &leaf_count);
    int spilled = countSpilledPrefixNodes(fbt->root);
    ASSERT_GT(spilled, 0) << "construction must produce spilled-prefix inner nodes";

    g_fbtreeDefragRelocations = 0;
    unsigned long cursor = 0;
    int guard = 0;
    do {
        cursor = fbtreeDefragScan(fbt, cursor, fbtreeDefragNoopItemCallback, NULL, fbtreeDefragCountingForceRelocate);
        ASSERT_LT(++guard, N + 100) << "sweep did not terminate";
    } while (cursor != 0);

    EXPECT_EQ(g_fbtreeDefragRelocations, inner_count + spilled + leaf_count + N)
        << "every inner node, spilled prefix block, leaf, and item should relocate exactly once";

    char err[256];
    ASSERT_TRUE(fbtreeDebugValidate(fbt, false, err, sizeof(err))) << err;
    ASSERT_EQ(fbtreeLength(fbt), (unsigned long)N);

    /* Prefix-guided descents read the relocated prefix blocks: seek every
     * 61st member by value and check its rank. */
    for (int i = 0; i < N; i += 61) {
        snprintf(suffix, sizeof(suffix), "s%05d", i);
        sds probe = createPrefixString("P", prefix_len, suffix);
        fbtreeIterator it;
        fbtreeInitIterator(&it, fbt);
        ASSERT_EQ(fbtreeSeekToValue(probe, &it), (long)i) << "seek for member " << i;
        const_sds pos = fbtreeNext(&it);
        ASSERT_NE(pos, nullptr);
        ASSERT_EQ(memcmp(pos, probe, sdslen(probe)), 0) << "wrong member at rank " << i;
        sdsfree(probe);
    }
}

/* A sweep must visit every item exactly once and then terminate. With a
 * force-relocate defragfn, item_callback fires once per item, so the total
 * count equals the length and the cursor returns to 0. */
TEST_F(FbtreeTest, DefragScanSweepVisitsEachItemOnce) {
    enum { N = 5000 };
    char buf[32];
    for (int i = 0; i < N; i++) {
        snprintf(buf, sizeof(buf), "key_%08d", i);
        insert(buf);
    }
    int relocated = 0;
    unsigned long cursor = 0;
    int calls = 0;
    do {
        cursor = fbtreeDefragScan(fbt, cursor, fbtreeDefragCountingItemCallback, &relocated, fbtreeDefragForceRelocate);
        ASSERT_LT(++calls, N + 100) << "sweep did not terminate";
    } while (cursor != 0);
    EXPECT_EQ(relocated, N) << "each item should be relocated exactly once";
    char err[256];
    ASSERT_TRUE(fbtreeDebugValidate(fbt, false, err, sizeof(err))) << err;
    ASSERT_EQ(fbtreeLength(fbt), (unsigned long)N);
}

/* Partial relocation: only some allocations move. The scan must patch the ones
 * that move and leave the rest, keeping the tree valid and content intact. */
TEST_F(FbtreeTest, DefragScanPartialRelocation) {
    enum { N = 5000 };
    char buf[32];
    for (int i = 0; i < N; i++) {
        snprintf(buf, sizeof(buf), "key_%08d", i);
        insert(buf);
    }
    g_fbtreeDefragCounter = 0;
    g_fbtreeDefragEveryN = 3;
    unsigned long cursor = 0;
    int guard = 0;
    do {
        cursor = fbtreeDefragScan(fbt, cursor, fbtreeDefragNoopItemCallback, NULL, fbtreeDefragEveryN);
        ASSERT_LT(++guard, N + 100) << "sweep did not terminate";
    } while (cursor != 0);
    char err[256];
    ASSERT_TRUE(fbtreeDebugValidate(fbt, false, err, sizeof(err))) << err;
    verifyForwardKeys(fbt, N);
}

/* A no-op defragfn relocates nothing: the sweep must still terminate and leave
 * the tree byte-for-byte unchanged. */
TEST_F(FbtreeTest, DefragScanNoRelocation) {
    enum { N = 5000 };
    char buf[32];
    for (int i = 0; i < N; i++) {
        snprintf(buf, sizeof(buf), "key_%08d", i);
        insert(buf);
    }
    node *root_before = fbt->root;
    unsigned long cursor = 0;
    int guard = 0;
    do {
        cursor = fbtreeDefragScan(fbt, cursor, fbtreeDefragNoopItemCallback, NULL, fbtreeDefragNoop);
        ASSERT_LT(++guard, N + 100) << "sweep did not terminate";
    } while (cursor != 0);
    EXPECT_EQ(fbt->root, root_before) << "no-op defrag must not move the root";
    verifyForwardKeys(fbt, N);
}

/* A single-leaf tree is its own root: relocating that leaf in the scan must
 * repoint fbt->root (the depth==0 path). */
TEST_F(FbtreeTest, DefragScanRelocatesRootLeaf) {
    enum { N = 5 };
    char buf[32];
    for (int i = 0; i < N; i++) {
        snprintf(buf, sizeof(buf), "k%04d", i);
        insert(buf);
    }
    ASSERT_TRUE(fbt->root->is_leaf) << "test needs a single-leaf tree";

    unsigned long cursor = fbtreeDefragScan(fbt, 0, fbtreeDefragNoopItemCallback, NULL, fbtreeDefragForceRelocate);
    EXPECT_EQ(cursor, 0UL) << "single leaf is one sweep step";
    EXPECT_TRUE(fbt->root->is_leaf);
    char err[256];
    ASSERT_TRUE(fbtreeDebugValidate(fbt, false, err, sizeof(err))) << err;

    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    for (int i = 0; i < N; i++) {
        const_sds pos = fbtreeNext(&it);
        ASSERT_NE(pos, nullptr) << "missing element at index " << i;
        int len = snprintf(buf, sizeof(buf), "k%04d", i) + 1;
        ASSERT_EQ(memcmp(pos, buf, len), 0) << "content changed at index " << i;
    }
    ASSERT_EQ(fbtreeNext(&it), nullptr);
}

/* End-to-end: run a full sweep force-relocating everything — inner nodes,
 * leaves, and items — and confirm the tree validates and answers forward,
 * backward, and rank queries identically. */
TEST_F(FbtreeTest, DefragScanFullSweepEndToEnd) {
    enum { N = 5000 };
    char buf[32];
    for (int i = 0; i < N; i++) {
        snprintf(buf, sizeof(buf), "key_%08d", i);
        insert(buf);
    }

    unsigned long cursor = 0;
    int guard = 0;
    do {
        cursor = fbtreeDefragScan(fbt, cursor, fbtreeDefragNoopItemCallback, NULL, fbtreeDefragForceRelocate);
        ASSERT_LT(++guard, N + 100) << "sweep did not terminate";
    } while (cursor != 0);

    char err[256];
    ASSERT_TRUE(fbtreeDebugValidate(fbt, false, err, sizeof(err))) << err;
    verifyForwardKeys(fbt, N);
    verifyBackwardKeys(fbt, N);

    unsigned long ranks[] = {0, 1, N / 2, N - 1};
    for (size_t k = 0; k < sizeof(ranks) / sizeof(ranks[0]); k++) {
        unsigned long r = ranks[k];
        fbtreeIterator it;
        fbtreeInitIterator(&it, fbt);
        fbtreeSeekToRank(&it, r);
        const_sds pos = fbtreeNext(&it);
        ASSERT_NE(pos, nullptr) << "seek to rank " << r;
        int len = snprintf(buf, sizeof(buf), "key_%08lu", r) + 1;
        ASSERT_EQ(memcmp(pos, buf, len), 0) << "wrong element at rank " << r;
    }
}

/* Dismissal hints memory to the OS (madvise DONTNEED) for contents this
 * process will not read again -- the fork child after serializing a value.
 * The observable unit contract is therefore not content preservation but
 * coverage: every allocation the tree owns is hinted exactly once. The
 * zmadvise_dontneed wrapper counts calls: one per item, per leaf struct,
 * and per inner node. */
TEST_F(FbtreeTest, DismissMemoryHintsEveryAllocationOnce) {
    enum { N = 3000 };
    char buf[32];
    for (int i = 0; i < N; i++) {
        snprintf(buf, sizeof(buf), "key_%08d", i);
        insert(buf);
    }
    int inner_count = 0, leaf_count = 0;
    countTreeNodes(fbt->root, &inner_count, &leaf_count);
    ASSERT_EQ(countSpilledPrefixNodes(fbt->root), 0);

    MockValkey mock;
    /* Items are embedded in leaves: one hint per leaf and inner node. */
    EXPECT_CALL(mock, zmadvise_dontneed(_, _)).Times(leaf_count + inner_count);
    fbtreeDismissMemory(fbt);
}

/* Same coverage contract on a tree whose inner nodes carry spilled
 * long-prefix heap blocks: each spilled block is one additional allocation
 * the walk must hint. */
TEST_F(FbtreeTest, DismissMemoryWalksInnerNodesAndSpilledPrefixes) {
    const size_t prefix_len = EMBED_PREFIX_LEN + 46;
    enum { N = 5000 };
    char suffix[8];
    for (int i = 0; i < N; i++) {
        snprintf(suffix, sizeof(suffix), "s%05d", i);
        fbtreeInsert(fbt, createPrefixString("P", prefix_len, suffix));
    }
    int inner_count = 0, leaf_count = 0;
    countTreeNodes(fbt->root, &inner_count, &leaf_count);
    int spilled = countSpilledPrefixNodes(fbt->root);
    ASSERT_GT(spilled, 0) << "construction must produce spilled-prefix inner nodes";

    MockValkey mock;
    EXPECT_CALL(mock, zmadvise_dontneed(_, _)).Times(N + leaf_count + inner_count + spilled);
    fbtreeDismissMemory(fbt);
}

/* ==========================================================================
 * featureSearchSIMD tests - exercise the scalar, SSE2, AVX2, and NEON
 * implementations through test wrappers. FEATURE_SIZE, FEATURE_ROW_SIZE,
 * and FEATURE_BIAS come from fbtree_internal.h.
 * ========================================================================== */

#define TEST_ASSERT(x) ASSERT_TRUE(x)
#define TEST_ASSERT_MESSAGE(msg, x) ASSERT_TRUE(x) << msg

#define BIASED(x) ((char)((unsigned char)(x) ^ FEATURE_BIAS))

#define TEST_SETUP()                               \
    char features[FEATURE_SIZE][FEATURE_ROW_SIZE]; \
    initFeatures(features)

static void initFeatures(char features[FEATURE_SIZE][FEATURE_ROW_SIZE]) {
    for (int j = 0; j < FEATURE_SIZE; j++)
        for (int i = 0; i < FEATURE_ROW_SIZE; i++)
            features[j][i] = BIASED(0);
}

/* Declare test wrappers - these call the actual implementations in fbtree.c. */
extern "C" {
void featureSearchSIMD_test_wrapper(char features[FEATURE_SIZE][FEATURE_ROW_SIZE],
                                    int num_keys,
                                    const unsigned char target[FEATURE_SIZE],
                                    int *out_left,
                                    int *out_right);

#if HAVE_X86_SIMD
void featureSearchSIMD_avx2_test_wrapper(char features[FEATURE_SIZE][FEATURE_ROW_SIZE],
                                         int num_keys,
                                         const unsigned char target[FEATURE_SIZE],
                                         int *out_left,
                                         int *out_right);

void featureSearchSIMD_sse2_test_wrapper(char features[FEATURE_SIZE][FEATURE_ROW_SIZE],
                                         int num_keys,
                                         const unsigned char target[FEATURE_SIZE],
                                         int *out_left,
                                         int *out_right);
#endif

void featureSearchSIMD_scalar_test_wrapper(char features[FEATURE_SIZE][FEATURE_ROW_SIZE],
                                           int num_keys,
                                           const unsigned char target[FEATURE_SIZE],
                                           int *out_left,
                                           int *out_right);
}

typedef void (*FeatureSearchFn)(char features[FEATURE_SIZE][FEATURE_ROW_SIZE],
                                int num_keys,
                                const unsigned char target[FEATURE_SIZE],
                                int *out_left,
                                int *out_right);

/* Test all available implementations produce identical results against scalar (truth) */
static void testAllImpls(char features[FEATURE_SIZE][FEATURE_ROW_SIZE],
                         int num_keys,
                         const unsigned char target[FEATURE_SIZE]) {
    int scalar_left, scalar_right;
    featureSearchSIMD_scalar_test_wrapper(features, num_keys, target, &scalar_left, &scalar_right);

    int def_left, def_right;
    featureSearchSIMD_test_wrapper(features, num_keys, target, &def_left, &def_right);
    TEST_ASSERT_MESSAGE("default mismatch", def_left == scalar_left && def_right == scalar_right);

#if HAVE_X86_SIMD
    int sse_left, sse_right;
    featureSearchSIMD_sse2_test_wrapper(features, num_keys, target, &sse_left, &sse_right);
    TEST_ASSERT_MESSAGE("sse2 mismatch", sse_left == scalar_left && sse_right == scalar_right);

    if (__builtin_cpu_supports("avx2")) {
        int avx_left, avx_right;
        featureSearchSIMD_avx2_test_wrapper(features, num_keys, target, &avx_left, &avx_right);
        TEST_ASSERT_MESSAGE("avx2 mismatch", avx_left == scalar_left && avx_right == scalar_right);
    }
#endif
}

extern "C" void featureSearchSIMD_stride_test_wrapper(const char *features, int stride, int use_scalar, int num_keys, const unsigned char target[FEATURE_SIZE], int *out_left, int *out_right);

/* The search is specialised per feature row stride (node class 0/1 = 16, 2 = 32, 3 = 64):
 * every stride must agree with the scalar reference for every key count, on sorted
 * features with many ties in the first rows. */
TEST(FeatureSearchTest, strides_match_scalar) {
    srand(12345);
    for (int stride : {16, 32, 64}) {
        for (int round = 0; round < 40; round++) {
            std::vector<std::array<unsigned char, FEATURE_SIZE>> keys(stride);
            int spread = (round % 4 == 0) ? 256 : (round % 4 == 1) ? 3
                                              : (round % 4 == 2)   ? 2
                                                                   : 40;
            for (auto &k : keys)
                for (int j = 0; j < FEATURE_SIZE; j++) k[j] = (unsigned char)(rand() % (j < 2 ? spread : 256));
            std::sort(keys.begin(), keys.end());
            std::vector<char> rows(FEATURE_SIZE * stride);
            for (int i = 0; i < stride; i++)
                for (int j = 0; j < FEATURE_SIZE; j++) rows[j * stride + i] = BIASED(keys[i][j]);
            for (int num_keys = 0; num_keys <= stride; num_keys++) {
                for (int probe = 0; probe < 8; probe++) {
                    unsigned char target[FEATURE_SIZE];
                    if (num_keys > 0 && probe < 5) {
                        auto &k = keys[rand() % num_keys]; /* an existing key (ties) */
                        for (int j = 0; j < FEATURE_SIZE; j++) target[j] = k[j];
                        if (probe == 4) target[FEATURE_SIZE - 1] = (unsigned char)(target[FEATURE_SIZE - 1] + 1);
                    } else {
                        for (int j = 0; j < FEATURE_SIZE; j++) target[j] = (unsigned char)(rand() % 256);
                    }
                    int sl, sr, dl, dr;
                    featureSearchSIMD_stride_test_wrapper(rows.data(), stride, 1, num_keys, target, &sl, &sr);
                    featureSearchSIMD_stride_test_wrapper(rows.data(), stride, 0, num_keys, target, &dl, &dr);
                    ASSERT_TRUE(sl == dl && sr == dr) << "stride " << stride << " n " << num_keys << " scalar " << sl << "," << sr << " simd " << dl << "," << dr;
                }
            }
        }
    }
}

/* ==========================================================================
 * Expected values test - demonstrates the semantics of featureSearchSIMD.
 * Range [left, right) = candidate children that might contain target.
 * ========================================================================== */

TEST(FeatureSearchTest, expected_values) {
    TEST_SETUP();
    features[0][0] = BIASED(0x20);
    features[0][1] = BIASED(0x40);
    features[0][2] = BIASED(0x40);
    features[0][3] = BIASED(0x40);
    features[0][4] = BIASED(0x60);
    features[0][5] = BIASED(0x80);
    int left, right;

    /* Case 1: Target before all - empty range (no candidates) */
    unsigned char t1[FEATURE_SIZE] = {0x10, 0, 0, 0};
    featureSearchSIMD_scalar_test_wrapper(features, 6, t1, &left, &right);
    TEST_ASSERT_MESSAGE("before all: left", left == 0);
    TEST_ASSERT_MESSAGE("before all: right", right == 0);
    testAllImpls(features, 6, t1);

    /* Case 2: Target after all - empty range (no candidates) */
    unsigned char t2[FEATURE_SIZE] = {0x90, 0, 0, 0};
    featureSearchSIMD_scalar_test_wrapper(features, 6, t2, &left, &right);
    TEST_ASSERT_MESSAGE("after all: left", left == 6);
    TEST_ASSERT_MESSAGE("after all: right", right == 6);
    testAllImpls(features, 6, t2);

    /* Case 3: Exact match on unique value - 1 candidate */
    unsigned char t3[FEATURE_SIZE] = {0x20, 0, 0, 0};
    featureSearchSIMD_scalar_test_wrapper(features, 6, t3, &left, &right);
    TEST_ASSERT_MESSAGE("unique match: left", left == 0);
    TEST_ASSERT_MESSAGE("unique match: right", right == 1);
    testAllImpls(features, 6, t3);

    /* Case 4: Match on duplicates - few candidates (3 matches) */
    unsigned char t4[FEATURE_SIZE] = {0x40, 0, 0, 0};
    featureSearchSIMD_scalar_test_wrapper(features, 6, t4, &left, &right);
    TEST_ASSERT_MESSAGE("duplicates: left", left == 1);
    TEST_ASSERT_MESSAGE("duplicates: right", right == 4);
    testAllImpls(features, 6, t4);

    /* Case 5: All same features - all candidates (nothing narrowed) */
    for (int i = 0; i < 5; i++) features[0][i] = BIASED(0x50);
    unsigned char t5[FEATURE_SIZE] = {0x50, 0, 0, 0};
    featureSearchSIMD_scalar_test_wrapper(features, 5, t5, &left, &right);
    TEST_ASSERT_MESSAGE("all same: left", left == 0);
    TEST_ASSERT_MESSAGE("all same: right", right == 5);
    testAllImpls(features, 5, t5);

    /* Case 6: Between values - empty range (target 0x50 between 0x40 and 0x60) */
    features[0][0] = BIASED(0x20);
    features[0][1] = BIASED(0x40);
    features[0][2] = BIASED(0x60);
    features[0][3] = BIASED(0x80);
    unsigned char t6[FEATURE_SIZE] = {0x50, 0, 0, 0};
    featureSearchSIMD_scalar_test_wrapper(features, 4, t6, &left, &right);
    TEST_ASSERT_MESSAGE("between: left", left == 2);
    TEST_ASSERT_MESSAGE("between: right", right == 2);
    testAllImpls(features, 4, t6);
}

/* ==========================================================================
 * Edge cases - empty, single element, two elements
 * ========================================================================== */

TEST(FeatureSearchTest, empty) {
    TEST_SETUP();
    unsigned char target[FEATURE_SIZE] = {0x50, 0, 0, 0};
    testAllImpls(features, 0, target);
}

TEST(FeatureSearchTest, single_match) {
    TEST_SETUP();
    features[0][0] = BIASED(0x50);
    unsigned char target[FEATURE_SIZE] = {0x50, 0, 0, 0};
    testAllImpls(features, 1, target);
}

TEST(FeatureSearchTest, single_less) {
    TEST_SETUP();
    features[0][0] = BIASED(0x50);
    unsigned char target[FEATURE_SIZE] = {0x40, 0, 0, 0};
    testAllImpls(features, 1, target);
}

TEST(FeatureSearchTest, single_greater) {
    TEST_SETUP();
    features[0][0] = BIASED(0x50);
    unsigned char target[FEATURE_SIZE] = {0x60, 0, 0, 0};
    testAllImpls(features, 1, target);
}

TEST(FeatureSearchTest, two_elements) {
    TEST_SETUP();
    features[0][0] = BIASED(0x30);
    features[0][1] = BIASED(0x70);
    unsigned char targets[][FEATURE_SIZE] = {
        {0x20, 0, 0, 0}, {0x30, 0, 0, 0}, {0x50, 0, 0, 0}, {0x70, 0, 0, 0}, {0x80, 0, 0, 0}};
    for (int i = 0; i < 5; i++) {
        testAllImpls(features, 2, targets[i]);
    }
}

/* ==========================================================================
 * Basic scenarios - small arrays, before/after all, not found
 * ========================================================================== */

TEST(FeatureSearchTest, three_elements) {
    TEST_SETUP();
    features[0][0] = BIASED(0x30);
    features[0][1] = BIASED(0x50);
    features[0][2] = BIASED(0x70);
    unsigned char target[FEATURE_SIZE] = {0x50, 0, 0, 0};
    testAllImpls(features, 3, target);
}

TEST(FeatureSearchTest, before_all) {
    TEST_SETUP();
    features[0][0] = BIASED(0x30);
    features[0][1] = BIASED(0x50);
    features[0][2] = BIASED(0x70);
    unsigned char target[FEATURE_SIZE] = {0x20, 0, 0, 0};
    testAllImpls(features, 3, target);
}

TEST(FeatureSearchTest, after_all) {
    TEST_SETUP();
    features[0][0] = BIASED(0x30);
    features[0][1] = BIASED(0x50);
    features[0][2] = BIASED(0x70);
    unsigned char target[FEATURE_SIZE] = {0x80, 0, 0, 0};
    testAllImpls(features, 3, target);
}

TEST(FeatureSearchTest, not_found) {
    TEST_SETUP();
    features[0][0] = BIASED(0x30);
    features[0][1] = BIASED(0x50);
    features[0][2] = BIASED(0x70);
    unsigned char target[FEATURE_SIZE] = {0x45, 0, 0, 0}; /* Between 0x30 and 0x50 */
    testAllImpls(features, 3, target);
}

/* ==========================================================================
 * Duplicates - multiple matching features
 * ========================================================================== */

TEST(FeatureSearchTest, duplicates) {
    TEST_SETUP();
    features[0][0] = BIASED(0x30);
    features[0][1] = BIASED(0x50);
    features[0][2] = BIASED(0x50);
    features[0][3] = BIASED(0x50);
    features[0][4] = BIASED(0x70);
    unsigned char target[FEATURE_SIZE] = {0x50, 0, 0, 0};
    testAllImpls(features, 5, target);
}

TEST(FeatureSearchTest, all_same) {
    TEST_SETUP();
    for (int i = 0; i < 10; i++)
        features[0][i] = BIASED(0x50);
    unsigned char target[FEATURE_SIZE] = {0x50, 0, 0, 0};
    testAllImpls(features, 10, target);
}

/* ==========================================================================
 * Multi-byte features - tests all 4 feature bytes
 * ========================================================================== */

TEST(FeatureSearchTest, multibyte) {
    TEST_SETUP();
    features[0][0] = BIASED(0x50);
    features[1][0] = BIASED(0x10);
    features[0][1] = BIASED(0x50);
    features[1][1] = BIASED(0x30);
    features[0][2] = BIASED(0x50);
    features[1][2] = BIASED(0x50);
    unsigned char target[FEATURE_SIZE] = {0x50, 0x30, 0, 0};
    testAllImpls(features, 3, target);
}

TEST(FeatureSearchTest, multibyte_tiebreak) {
    TEST_SETUP();
    for (int i = 0; i < 5; i++) {
        features[0][i] = BIASED(0x50);
        features[1][i] = BIASED(i * 0x20);
    }
    unsigned char target[FEATURE_SIZE] = {0x50, 0x40, 0, 0};
    testAllImpls(features, 5, target);
}

TEST(FeatureSearchTest, all_bytes_matter) {
    TEST_SETUP();
    for (int i = 0; i < 4; i++) {
        features[0][i] = BIASED(0x50);
        features[1][i] = BIASED(0x50);
        features[2][i] = BIASED(0x50);
        features[3][i] = BIASED(i * 0x30);
    }
    unsigned char target[FEATURE_SIZE] = {0x50, 0x50, 0x50, 0x60};
    testAllImpls(features, 4, target);
}

/* Test that each byte position can be the deciding factor.
 * 4 children with features: all bytes equal except one differs.
 * Child 0: {0x50, 0x50, 0x50, 0x50} - all match
 * Child 1: differs only on byte being tested */
TEST(FeatureSearchTest, deciding_byte) {
    TEST_SETUP();

    /* Test each byte position (1, 2, 3) as the deciding factor.
     * Byte 0 is already well-tested by single-byte tests. */
    for (int deciding_byte = 1; deciding_byte < FEATURE_SIZE; deciding_byte++) {
        initFeatures(features);

        /* Set up 4 children, all with 0x50 in all bytes */
        for (int child = 0; child < 4; child++)
            for (int byte = 0; byte < FEATURE_SIZE; byte++)
                features[byte][child] = BIASED(0x50);

        /* Make children differ only on the deciding byte */
        features[deciding_byte][0] = BIASED(0x20);
        features[deciding_byte][1] = BIASED(0x40);
        features[deciding_byte][2] = BIASED(0x60);
        features[deciding_byte][3] = BIASED(0x80);

        /* Target matches child 1 exactly */
        unsigned char target[FEATURE_SIZE] = {0x50, 0x50, 0x50, 0x50};
        target[deciding_byte] = 0x40;
        testAllImpls(features, 4, target);

        /* Target between child 1 and 2 - should find empty range */
        target[deciding_byte] = 0x50;
        testAllImpls(features, 4, target);

        /* Target less than all on deciding byte */
        target[deciding_byte] = 0x10;
        testAllImpls(features, 4, target);

        /* Target greater than all on deciding byte */
        target[deciding_byte] = 0x90;
        testAllImpls(features, 4, target);
    }
}

/* ==========================================================================
 * Value boundaries - signed/unsigned edge cases
 * ========================================================================== */

TEST(FeatureSearchTest, high_values) {
    TEST_SETUP();
    features[0][0] = BIASED(0x7F);
    features[0][1] = BIASED(0x80);
    features[0][2] = BIASED(0xFF);
    unsigned char target[FEATURE_SIZE] = {0x80, 0, 0, 0};
    testAllImpls(features, 3, target);
}

TEST(FeatureSearchTest, boundary_values) {
    TEST_SETUP();
    features[0][0] = BIASED(0x00);
    features[0][1] = BIASED(0x7F);
    features[0][2] = BIASED(0x80);
    features[0][3] = BIASED(0xFF);
    unsigned char targets[][FEATURE_SIZE] = {
        {0x00, 0, 0, 0}, {0x7F, 0, 0, 0}, {0x80, 0, 0, 0}, {0xFF, 0, 0, 0}};
    for (int i = 0; i < 4; i++) {
        testAllImpls(features, 4, targets[i]);
    }
}

/* ==========================================================================
 * SIMD-specific - chunk boundaries, validity masks
 * ========================================================================== */

TEST(FeatureSearchTest, cross_chunk_boundary) {
    TEST_SETUP();
    int boundaries[] = {16, 32}; /* SSE and AVX boundaries */
    int sizes[] = {20, 40};
    unsigned char target[FEATURE_SIZE] = {0x50, 0, 0, 0};

    for (int b = 0; b < 2; b++) {
        for (int i = 0; i < sizes[b]; i++)
            features[0][i] = BIASED(i < boundaries[b] ? 0x30 : 0x70);
        testAllImpls(features, sizes[b], target);
    }
}

TEST(FeatureSearchTest, chunk_boundaries) {
    TEST_SETUP();
    int sizes[] = {16, 32, 48};
    for (int s = 0; s < 3; s++) {
        for (int i = 0; i < sizes[s]; i++)
            features[0][i] = BIASED(i * 4);
        unsigned char target[FEATURE_SIZE] = {(unsigned char)(sizes[s] / 2 * 4), 0, 0, 0};
        testAllImpls(features, sizes[s], target);
    }
}

TEST(FeatureSearchTest, last_in_chunk) {
    TEST_SETUP();
    unsigned char target[FEATURE_SIZE] = {0x50, 0, 0, 0};
    int positions[] = {15, 31, 47, 63};
    int sizes[] = {20, 40, 55, 64};

    for (int t = 0; t < 4; t++) {
        for (int i = 0; i < sizes[t]; i++)
            features[0][i] = BIASED(i == positions[t] ? 0x50 : 0x30);
        testAllImpls(features, sizes[t], target);
    }
}

TEST(FeatureSearchTest, first_in_chunk) {
    TEST_SETUP();
    unsigned char target[FEATURE_SIZE] = {0x50, 0, 0, 0};
    int positions[] = {16, 32, 48};
    int sizes[] = {20, 40, 55};

    for (int t = 0; t < 3; t++) {
        for (int i = 0; i < sizes[t]; i++)
            features[0][i] = BIASED(i == positions[t] ? 0x50 : 0x70);
        testAllImpls(features, sizes[t], target);
    }
}

TEST(FeatureSearchTest, no_false_positives) {
    TEST_SETUP();

    /* Set up: valid keys are all 0x30, but invalid positions have 0x50 */
    for (int i = 0; i < 64; i++)
        features[0][i] = BIASED(i < 20 ? 0x30 : 0x50);

    /* Search for 0x50 - should NOT find it since it's beyond num_keys=20 */
    unsigned char target[FEATURE_SIZE] = {0x50, 0, 0, 0};
    testAllImpls(features, 20, target);
}

TEST(FeatureSearchTest, duplicates_cross_chunk) {
    TEST_SETUP();

    /* Duplicates from position 14 to 18 (crosses chunk 0/1 boundary) */
    for (int i = 0; i < 30; i++)
        features[0][i] = BIASED(i < 14 ? 0x30 : (i < 19 ? 0x50 : 0x70));

    unsigned char target[FEATURE_SIZE] = {0x50, 0, 0, 0};
    testAllImpls(features, 30, target);
}

/* ==========================================================================
 * Realistic sizes - full row, typical node size
 * ========================================================================== */

TEST(FeatureSearchTest, full_row) {
    TEST_SETUP();
    for (int i = 0; i < 64; i++)
        features[0][i] = BIASED(i * 3);
    unsigned char target[FEATURE_SIZE] = {96, 0, 0, 0};
    testAllImpls(features, 64, target);
}

TEST(FeatureSearchTest, typical_node_size) {
    TEST_SETUP();
    for (int i = 0; i < 61; i++)
        features[0][i] = BIASED(i * 4);
    unsigned char targets[][FEATURE_SIZE] = {
        {0, 0, 0, 0},
        {60, 0, 0, 0},
        {64, 0, 0, 0},
        {124, 0, 0, 0},
        {128, 0, 0, 0},
        {188, 0, 0, 0},
        {192, 0, 0, 0},
        {240, 0, 0, 0},
    };
    for (int i = 0; i < 8; i++) {
        testAllImpls(features, 61, targets[i]);
    }
}

/* ========== Leaf-Count Tracking Tests ========== */

/* Ground-truth leaf count: walk the doubly-linked leaf list from the head.
 * Used to cross-check the cached fbt->num_leaves counter. */
static size_t walkLeafCount(fbtreeIndex *fbt) {
    size_t n = 0;
    for (leafNode *leaf = fbt->leftmost_leaf; leaf != nullptr; leaf = leaf->next) n++;
    return n;
}

TEST_F(FbtreeTest, NumLeavesEmptyTree) {
    EXPECT_EQ(fbtreeNumLeaves(fbt), 0u);
    EXPECT_EQ(walkLeafCount(fbt), 0u);
}

TEST_F(FbtreeTest, NumLeavesSingleLeaf) {
    insert("a");
    insert("b");
    insert("c");
    EXPECT_EQ(fbtreeNumLeaves(fbt), 1u);
    EXPECT_EQ(walkLeafCount(fbt), 1u);
    expectValid();
}

TEST_F(FbtreeTest, NumLeavesMatchesWalkAfterSplits) {
    /* Enough to force multiple leaf splits across more than one level. */
    for (size_t i = 0; i < (size_t)TEST_TWO_LEVEL_ITEMS + 100; i++) {
        fbtreeInsert(fbt, createBase26TestString("k", "", i, 5));
    }
    expectValid();
    EXPECT_GT(fbtreeNumLeaves(fbt), 1u);
    EXPECT_EQ(fbtreeNumLeaves(fbt), walkLeafCount(fbt));
}

TEST_F(FbtreeTest, NumLeavesAfterSingleDeletes) {
    size_t total = (size_t)TEST_TWO_LEVEL_ITEMS + 100;
    sds *items = (sds *)zmalloc(total * sizeof(sds));
    for (size_t i = 0; i < total; i++) {
        items[i] = fbtreeInsert(fbt, createBase26TestString("k", "", i, 5));
    }
    /* Delete every other item; some leaves empty out and get reclaimed. */
    for (size_t i = 0; i < total; i += 2) {
        fbtreeDelete(fbt, items[i]);
    }
    zfree(items);
    expectValid();
    EXPECT_EQ(fbtreeNumLeaves(fbt), walkLeafCount(fbt));
}

TEST_F(FbtreeTest, NumLeavesAfterRangeDelete) {
    size_t total = (size_t)TEST_TWO_LEVEL_ITEMS + 200;
    for (size_t i = 0; i < total; i++) {
        fbtreeInsert(fbt, createBase26TestString("k", "", i, 5));
    }
    size_t before = fbtreeNumLeaves(fbt);
    /* Delete a large middle rank range, removing many whole leaves. */
    fbtreeDeleteRangeByRank(fbt, total / 4, (3 * total) / 4, nullptr, nullptr);
    expectValid();
    EXPECT_EQ(fbtreeNumLeaves(fbt), walkLeafCount(fbt));
    EXPECT_LT(fbtreeNumLeaves(fbt), before);
}

TEST_F(FbtreeTest, NumLeavesAfterDeleteAllItems) {
    size_t total = (size_t)NODE_SIZE * 3;
    sds *items = (sds *)zmalloc(total * sizeof(sds));
    for (size_t i = 0; i < total; i++) {
        items[i] = fbtreeInsert(fbt, createBase26TestString("k", "", i, 4));
    }
    for (size_t i = 0; i < total; i++) fbtreeDelete(fbt, items[i]);
    zfree(items);
    /* All items gone -> tree empty -> zero leaves. */
    EXPECT_EQ(fbtreeNumLeaves(fbt), 0u);
    EXPECT_EQ(walkLeafCount(fbt), 0u);
    expectValid();
}

TEST_F(FbtreeTest, NumLeavesResetOnEmpty) {
    for (size_t i = 0; i < (size_t)leafCapFor(6) * 2; i++) {
        fbtreeInsert(fbt, createBase26TestString("k", "", i, 4));
    }
    EXPECT_GT(fbtreeNumLeaves(fbt), 1u);
    fbtreeEmpty(fbt);
    EXPECT_EQ(fbtreeNumLeaves(fbt), 0u);
    EXPECT_EQ(walkLeafCount(fbt), 0u);
    /* Reuse after empty must rebuild the counter from zero. */
    fbtreeInsert(fbt, createString("x"));
    EXPECT_EQ(fbtreeNumLeaves(fbt), 1u);
    expectValid();
}

TEST_F(FbtreeTest, NumLeavesPopMinMax) {
    for (size_t i = 0; i < (size_t)NODE_SIZE * 3; i++) {
        fbtreeInsert(fbt, createBase26TestString("k", "", i, 4));
    }
    /* Pop from both ends until empty; leaves should be reclaimed to zero. */
    while (fbtreeLength(fbt) > 0) {
        sds mn = fbtreePopMin(fbt);
        if (mn) sdsfree(mn);
        if (fbtreeLength(fbt) == 0) break;
        sds mx = fbtreePopMax(fbt);
        if (mx) sdsfree(mx);
    }
    EXPECT_EQ(fbtreeNumLeaves(fbt), 0u);
    EXPECT_EQ(fbtreeNumLeaves(fbt), walkLeafCount(fbt));
    expectValid();
}

/* Sum of the block sizes of all leaves (variable, class-fitted leaves). */
static size_t leafBlockBytes(fbtreeIndex *fbt) {
    size_t b = 0;
    for (leafNode *l = fbt->leftmost_leaf; l; l = l->next) b += leafCap(l);
    return b;
}

/* The structure estimate counts the leaf level from the exact leaf byte
 * counter. A sampled estimate (fill of the first few leaves, extrapolated)
 * misjudges any tree whose slack is unevenly placed: full leading leaves hide
 * a sparse tail and vice versa. The leaf level must never be undercounted and
 * must equal the summed leaf blocks (leaves differ in size, so two
 * trees with the same leaf count can differ). */
TEST_F(FbtreeTest, EstimateStructureMemoryCountsLeavesExactly) {
    const size_t total = (size_t)TEST_TWO_LEVEL_ITEMS * 2;
    sds *items = (sds *)zmalloc(total * sizeof(sds));
    for (size_t i = 0; i < total; i++) items[i] = fbtreeInsert(fbt, createBase26TestString("k", "", i, 5));

    /* Full leading leaves, every other item removed from the trailing half. */
    for (size_t i = total / 2; i < total; i += 2) fbtreeDelete(fbt, items[i]);
    expectValid();
    size_t leaves_tail_sparse = fbtreeNumLeaves(fbt);
    size_t est_tail_sparse = fbtreeEstimateStructureMemory(fbt);
    EXPECT_GE(est_tail_sparse, leafBlockBytes(fbt));
    EXPECT_EQ(est_tail_sparse - leafBlockBytes(fbt), fbtreeEstimateStructureMemory(fbt) - fbt->leaf_bytes);
    (void)leaves_tail_sparse;

    /* Mirror image: sparse leading half, full trailing half. */
    fbtreeEmpty(fbt);
    for (size_t i = 0; i < total; i++) items[i] = fbtreeInsert(fbt, createBase26TestString("k", "", i, 5));
    for (size_t i = 0; i < total / 2; i += 2) fbtreeDelete(fbt, items[i]);
    zfree(items);
    expectValid();
    EXPECT_GE(fbtreeEstimateStructureMemory(fbt), leafBlockBytes(fbt));
    EXPECT_EQ(fbt->leaf_bytes, leafBlockBytes(fbt));
}

/* ========== Validator coverage: leaf counter and leaf chain ==========
 *
 * The leaf-chain splice and the leaf counter are the two structures that the
 * node walk in fbtreeDebugValidate cannot see on its own. These tests prove the
 * validator catches each failure mode, so every property test in this file
 * guards them from here on. */

/* Walk the leaf chain from the leftmost leaf, returning leaf `index`. */
static leafNode *leafAt(fbtreeIndex *fbt, size_t index) {
    leafNode *leaf = fbt->leftmost_leaf;
    for (size_t i = 0; i < index && leaf; i++) leaf = leaf->next;
    return leaf;
}

TEST_F(FbtreeTest, DebugValidateDetectsLeafCounterDrift) {
    char errmsg[256];

    /* Empty tree: a non-zero counter is a leak of the accounting. */
    fbt->num_leaves = 1;
    ASSERT_FALSE(fbtreeDebugValidate(fbt, false, errmsg, sizeof(errmsg)));
    EXPECT_NE(strstr(errmsg, "empty tree has num_leaves"), nullptr) << "errmsg: " << errmsg;
    fbt->num_leaves = 0;
    ASSERT_TRUE(fbtreeDebugValidate(fbt, false, errmsg, sizeof(errmsg)));

    /* Populated tree: the counter must equal the leaves reachable from the root. */
    for (int i = 0; i < NODE_SIZE * 3; i++) fbtreeInsert(fbt, createBase26TestString("lc", "", i, 5));
    ASSERT_GT(fbtreeNumLeaves(fbt), 1u);
    ASSERT_TRUE(fbtreeDebugValidate(fbt, false, errmsg, sizeof(errmsg)));

    fbt->num_leaves += 1;
    ASSERT_FALSE(fbtreeDebugValidate(fbt, false, errmsg, sizeof(errmsg)));
    EXPECT_NE(strstr(errmsg, "num_leaves"), nullptr) << "errmsg: " << errmsg;
    fbt->num_leaves -= 1;

    fbt->num_leaves -= 1;
    ASSERT_FALSE(fbtreeDebugValidate(fbt, false, errmsg, sizeof(errmsg)));
    fbt->num_leaves += 1;
    ASSERT_TRUE(fbtreeDebugValidate(fbt, false, errmsg, sizeof(errmsg)));
}

TEST_F(FbtreeTest, DebugValidateDetectsBrokenLeafChain) {
    char errmsg[256];
    for (int i = 0; i < leafCapFor(8) * 4 + 10; i++) fbtreeInsert(fbt, createBase26TestString("ch", "", i, 5));
    ASSERT_GE(fbtreeNumLeaves(fbt), 5u);
    ASSERT_TRUE(fbtreeDebugValidate(fbt, false, errmsg, sizeof(errmsg)));

    leafNode *l0 = leafAt(fbt, 0), *l1 = leafAt(fbt, 1), *l2 = leafAt(fbt, 2), *l3 = leafAt(fbt, 3);
    ASSERT_NE(l3, nullptr);

    /* A back-pointer that does not return to its predecessor. */
    l2->prev = l0;
    ASSERT_FALSE(fbtreeDebugValidate(fbt, false, errmsg, sizeof(errmsg)));
    EXPECT_NE(strstr(errmsg, "leaf chain"), nullptr) << "errmsg: " << errmsg;
    l2->prev = l1;
    ASSERT_TRUE(fbtreeDebugValidate(fbt, false, errmsg, sizeof(errmsg)));

    /* A leaf skipped by the chain (still reachable from the root). */
    l0->next = l2;
    l2->prev = l0;
    ASSERT_FALSE(fbtreeDebugValidate(fbt, false, errmsg, sizeof(errmsg)));
    EXPECT_NE(strstr(errmsg, "leaf chain"), nullptr) << "errmsg: " << errmsg;
    l0->next = l1;
    l2->prev = l1;
    ASSERT_TRUE(fbtreeDebugValidate(fbt, false, errmsg, sizeof(errmsg)));

    /* Two adjacent leaves swapped: count and back-pointers stay consistent,
     * so only the chain's order against the structural leaf order can see it. */
    l0->next = l2;
    l2->prev = l0;
    l2->next = l1;
    l1->prev = l2;
    l1->next = l3;
    l3->prev = l1;
    ASSERT_FALSE(fbtreeDebugValidate(fbt, false, errmsg, sizeof(errmsg)));
    EXPECT_NE(strstr(errmsg, "leaf chain"), nullptr) << "errmsg: " << errmsg;
    l0->next = l1;
    l1->prev = l0;
    l1->next = l2;
    l2->prev = l1;
    l2->next = l3;
    l3->prev = l2;
    ASSERT_TRUE(fbtreeDebugValidate(fbt, false, errmsg, sizeof(errmsg)));

    /* A chain truncated before the rightmost leaf. */
    leafNode *saved_next = l2->next;
    l2->next = NULL;
    ASSERT_FALSE(fbtreeDebugValidate(fbt, false, errmsg, sizeof(errmsg)));
    EXPECT_NE(strstr(errmsg, "leaf chain"), nullptr) << "errmsg: " << errmsg;
    l2->next = saved_next;
    ASSERT_TRUE(fbtreeDebugValidate(fbt, false, errmsg, sizeof(errmsg)));

    /* A leftmost leaf that claims a predecessor. */
    l0->prev = l3;
    ASSERT_FALSE(fbtreeDebugValidate(fbt, false, errmsg, sizeof(errmsg)));
    EXPECT_NE(strstr(errmsg, "leftmost leaf has non-NULL prev"), nullptr) << "errmsg: " << errmsg;
    l0->prev = NULL;
    ASSERT_TRUE(fbtreeDebugValidate(fbt, false, errmsg, sizeof(errmsg)));
}

/* When every leaf holds the same key, a chain that visits the leaves out of
 * structural order (l0 -> l2 -> l1 -> l3) has the right count, consistent
 * back-pointers and no key decreasing across any link. Only comparing the chain
 * against the in-order leaf walk by identity can reject it. Left undetected,
 * fbtreeSeekToRank() would land on one leaf while fbtreeNext() continues into a
 * different one, so iteration and rank would disagree on which item is next. */
TEST_F(FbtreeTest, DebugValidateDetectsPermutedEqualKeyLeafChain) {
    char errmsg[256];
    for (int i = 0; i < leafCapFor(4) * 4 + 10; i++) insert("key");
    ASSERT_GE(fbtreeNumLeaves(fbt), 5u);
    ASSERT_TRUE(fbtreeDebugValidate(fbt, false, errmsg, sizeof(errmsg)));

    leafNode *l0 = leafAt(fbt, 0), *l1 = leafAt(fbt, 1), *l2 = leafAt(fbt, 2), *l3 = leafAt(fbt, 3);
    ASSERT_NE(l3, nullptr);
    {
        size_t l0n, l3n;
        const char *k0 = fbtreeItemGetKey((fbtreeItem)(const void *)leafItemAt(l0, l0->header.num_items - 1), &l0n);
        const char *k3 = fbtreeItemGetKey((fbtreeItem)(const void *)leafItemAt(l3, 0), &l3n);
        ASSERT_TRUE(l0n == l3n && memcmp(k0, k3, l0n) == 0) << "test needs equal keys across the permuted leaves";
    }

    l0->next = l2;
    l2->prev = l0;
    l2->next = l1;
    l1->prev = l2;
    l1->next = l3;
    l3->prev = l1;
    ASSERT_FALSE(fbtreeDebugValidate(fbt, false, errmsg, sizeof(errmsg)));
    EXPECT_NE(strstr(errmsg, "leaf chain does not link"), nullptr) << "errmsg: " << errmsg;
    l0->next = l1;
    l1->prev = l0;
    l1->next = l2;
    l2->prev = l1;
    l2->next = l3;
    l3->prev = l2;
    ASSERT_TRUE(fbtreeDebugValidate(fbt, false, errmsg, sizeof(errmsg)));
}

/* ========== Inline Leaf Compaction Tests ==========
 *
 * Deletes re-pack the leaves under a bottom inner node once it falls below the
 * compaction trigger. The tests compare against the same workload with
 * compaction parked (fbtreeSetCompactionAllowed(false)), which is the fork-time
 * mode and also the only way to build a sparse tree for the resume tests. Every
 * test that parks compaction re-enables it before it returns, because the
 * setting is process-wide. */

/* xorshift32: the same sequence on every platform. The tests below compare
 * leaf counts and fills against fixed bounds, so the workload must not depend
 * on the libc rand_r() implementation. The seed must be non-zero. */
static uint32_t testRandNext(uint32_t *state) {
    *state ^= *state << 13;
    *state ^= *state >> 17;
    *state ^= *state << 5;
    return *state;
}

/* Scatter inserts across 26 key regions so they land in random leaves rather
 * than always appending at the right edge. */
static sds scatteredKey(uint32_t *seed, int *counter) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%c%08d", 'a' + (testRandNext(seed) % 26), (*counter)++);
    return createString(buf);
}

/* Leaf fill by weight: sum of record weights (bytes + 2 B offset slot, at
 * least LEAF_PAYLOAD / LEAF_MAX_ITEMS each) / (leaves * LEAF_PAYLOAD). This
 * is the measure compaction keeps bounded. */
static double loadFactor(fbtreeIndex *fbt) {
    unsigned long leaves = fbtreeNumLeaves(fbt);
    if (leaves == 0) return 1.0;
    size_t w = 0;
    for (leafNode *l = fbt->leftmost_leaf; l; l = l->next) {
        for (int i = 0; i < l->header.num_items; i++) {
            size_t r = fbtreeItemRecordSize(leafItemAt(l, i)) + 2;
            w += r < (size_t)(LEAF_PAYLOAD / LEAF_MAX_ITEMS) ? (size_t)(LEAF_PAYLOAD / LEAF_MAX_ITEMS) : r;
        }
    }
    return (double)w / ((double)leaves * LEAF_PAYLOAD);
}

/* Forward iteration must visit items in non-decreasing order. */
static bool iterationSorted(fbtreeIndex *fbt) {
    fbtreeIterator it;
    fbtreeInitIterator(&it, fbt);
    const_sds prev = NULL, cur;
    while ((cur = fbtreeNext(&it)) != NULL) {
        if (prev && sdscmp(prev, cur) > 0) return false;
        prev = cur;
    }
    return true;
}

/* Delete every item whose index satisfies index % stride == phase, clearing
 * its slot so the caller can tell survivors from deleted items. */
static void deleteStrided(fbtreeIndex *fbt, sds *items, size_t n, size_t stride, size_t phase) {
    for (size_t i = phase; i < n; i += stride) {
        ASSERT_TRUE(fbtreeDelete(fbt, items[i]));
        items[i] = NULL;
    }
}

TEST_F(FbtreeTest, CompactOnScatteredDeletesKeepsLeavesPacked) {
    const size_t n = 20000;
    uint32_t seed = 4526;
    int counter = 0;
    sds *items = (sds *)zmalloc(n * sizeof(sds));
    for (size_t i = 0; i < n; i++) items[i] = fbtreeInsert(fbt, scatteredKey(&seed, &counter));
    ASSERT_GE(fbtreeHeight(fbt), 3u) << "need several bottom inner nodes";

    /* Same workload with compaction parked gives the uncompacted baseline. */
    fbtreeIndex *parked = fbtreeCreate();
    seed = 4526;
    counter = 0;
    sds *parked_items = (sds *)zmalloc(n * sizeof(sds));
    for (size_t i = 0; i < n; i++) parked_items[i] = fbtreeInsert(parked, scatteredKey(&seed, &counter));
    fbtreeSetCompactionAllowed(false);
    deleteStrided(parked, parked_items, n, 5, 0);
    deleteStrided(parked, parked_items, n, 5, 2);
    deleteStrided(parked, parked_items, n, 5, 4);
    fbtreeSetCompactionAllowed(true);
    double parked_lf = loadFactor(parked);
    size_t parked_leaves = fbtreeNumLeaves(parked);
    EXPECT_TRUE(fbtreeDebugValidate(parked, false, NULL, 0));
    fbtreeFree(parked);
    zfree(parked_items);

    deleteStrided(fbt, items, n, 5, 0);
    deleteStrided(fbt, items, n, 5, 2);
    deleteStrided(fbt, items, n, 5, 4);
    zfree(items);
    expectValid();

    /* 60% of the items are gone. Without compaction the leaves stay at ~40%
     * fill; with it every bottom inner node has been re-packed at least once. */
    EXPECT_LT(parked_lf, 0.45);
    /* The fill is measured against the LARGEST leaf; leaves shrink to
     * their class on delete, and the re-pack trigger is 40% of the largest leaf
     * (0.486 measured), so only check that compaction ran. */
    EXPECT_GT(loadFactor(fbt), 0.45);
    EXPECT_LT(fbtreeNumLeaves(fbt) * 3, parked_leaves * 2);
}

TEST_F(FbtreeTest, CompactPreservesItemPointersAndOrder) {
    const size_t n = 12000;
    uint32_t seed = 7;
    int counter = 0;
    sds *items = (sds *)zmalloc(n * sizeof(sds));
    for (size_t i = 0; i < n; i++) items[i] = fbtreeInsert(fbt, scatteredKey(&seed, &counter));
    size_t leaves_before = fbtreeNumLeaves(fbt);

    deleteStrided(fbt, items, n, 3, 1);
    deleteStrided(fbt, items, n, 3, 2);
    expectValid();
    ASSERT_LT(fbtreeNumLeaves(fbt), leaves_before / 2) << "compaction did not run";

    /* Items moved between leaves, but the sds allocations themselves did not
     * move: every survivor is still found by pointer identity, at a rank that
     * agrees with its position in iteration order. */
    EXPECT_TRUE(iterationSorted(fbt));
    unsigned long rank = 0;
    for (size_t i = 0; i < n; i++) {
        if (items[i] == NULL) continue;
        long idx = fbtreeGetIndexOfItem(fbt, items[i]);
        ASSERT_GE(idx, 0) << "survivor " << i << " lost";
        ASSERT_EQ(fbtreeGetAtRank(fbt, (unsigned long)idx), items[i]);
        rank++;
    }
    EXPECT_EQ(fbtreeLength(fbt), rank);
    zfree(items);
}

/* Pop paths run the same hook. Build a two-level tree (the root is the only
 * bottom inner node), park compaction while thinning it to ~40% fill, then let
 * one pop at each end trigger the re-pack. */
TEST_F(FbtreeTest, CompactOnPopMinAndPopMax) {
    for (int end = 0; end < 2; end++) {
        fbtreeEmpty(fbt);
        const size_t n = 1500; /* scattered inserts leave leaves ~2/3 full: ~36 leaves, one bottom node */
        uint32_t seed = 11;
        int counter = 0;
        sds *items = (sds *)zmalloc(n * sizeof(sds));
        for (size_t i = 0; i < n; i++) items[i] = fbtreeInsert(fbt, scatteredKey(&seed, &counter));
        ASSERT_EQ(fbtreeHeight(fbt), 2u);

        fbtreeSetCompactionAllowed(false);
        deleteStrided(fbt, items, n, 5, 0);
        deleteStrided(fbt, items, n, 5, 1);
        deleteStrided(fbt, items, n, 5, 3);
        fbtreeSetCompactionAllowed(true);
        zfree(items);
        expectValid();
        size_t sparse_leaves = fbtreeNumLeaves(fbt);
        ASSERT_LT(loadFactor(fbt), 0.45);

        sds popped = end == 0 ? fbtreePopMin(fbt) : fbtreePopMax(fbt);
        ASSERT_NE(popped, nullptr);
        sdsfree(popped);
        expectValid();
        EXPECT_LT(fbtreeNumLeaves(fbt) * 3, sparse_leaves * 2) << "end=" << end;
        EXPECT_GT(loadFactor(fbt), 0.65) << "end=" << end;
        EXPECT_TRUE(iterationSorted(fbt));

        /* Draining the rest from that end keeps the structure valid throughout. */
        while (fbtreeLength(fbt) > 0) {
            popped = end == 0 ? fbtreePopMin(fbt) : fbtreePopMax(fbt);
            ASSERT_NE(popped, nullptr);
            sdsfree(popped);
            if (fbtreeLength(fbt) % 97 == 0) expectValid();
        }
        expectValid();
    }
}

/* Range deletes thin the two boundary bottom inner nodes (and the shared
 * node when both boundary leaves hang off it). Alternate narrow in-leaf ranges
 * with wide ranges that cross leaves and bottom inner nodes. */
TEST_F(FbtreeTest, CompactOnRangeDelete) {
    const size_t n = 20000;
    uint32_t seed = 23;
    int counter = 0;
    for (size_t i = 0; i < n; i++) fbtreeInsert(fbt, scatteredKey(&seed, &counter));
    ASSERT_GE(fbtreeHeight(fbt), 3u);

    fbtreeIndex *parked = fbtreeCreate();
    seed = 23;
    counter = 0;
    for (size_t i = 0; i < n; i++) fbtreeInsert(parked, scatteredKey(&seed, &counter));

    /* Same sequence of rank ranges on both trees. Lengths stay equal, so the
     * ranks address the same items in each. */
    uint32_t rseed = 99;
    for (int round = 0; round < 400 && fbtreeLength(fbt) > 500; round++) {
        unsigned long len = fbtreeLength(fbt);
        unsigned long start = testRandNext(&rseed) % len;
        unsigned long span = (round % 4 == 0) ? 1 + testRandNext(&rseed) % 5 : 1 + testRandNext(&rseed) % 200;
        unsigned long end = start + span - 1;
        if (end >= len) end = len - 1;
        unsigned long a = fbtreeDeleteRangeByRank(fbt, start, end, NULL, NULL);
        fbtreeSetCompactionAllowed(false);
        unsigned long b = fbtreeDeleteRangeByRank(parked, start, end, NULL, NULL);
        fbtreeSetCompactionAllowed(true);
        ASSERT_EQ(a, b);
        ASSERT_EQ(fbtreeLength(fbt), fbtreeLength(parked));
        if (round % 20 == 0) {
            ASSERT_TRUE(fbtreeDebugValidate(fbt, false, NULL, 0)) << "round " << round;
            ASSERT_TRUE(fbtreeDebugValidate(parked, false, NULL, 0)) << "round " << round;
        }
    }
    expectValid();
    EXPECT_TRUE(iterationSorted(fbt));
    /* Whole-tree fill has no fixed floor: bottom nodes are never merged, so a
     * node thinned to a few items keeps one leaf whatever its fill. Compare
     * against the parked twin instead: the compacting tree must have shed a
     * large share of the leaves the parked one kept. */
    EXPECT_LT(loadFactor(parked), loadFactor(fbt));
    EXPECT_LT(fbtreeNumLeaves(fbt) * 3, fbtreeNumLeaves(parked) * 2);
    fbtreeFree(parked);
}

/* While compaction is parked, deletes only free emptied leaves. The first
 * delete after it is allowed again re-packs the node it lands in. */
TEST_F(FbtreeTest, CompactParkedThenResumesOnNextDelete) {
    const size_t n = 1500; /* one bottom inner node, see CompactOnPopMinAndPopMax */
    uint32_t seed = 31;
    int counter = 0;
    sds *items = (sds *)zmalloc(n * sizeof(sds));
    for (size_t i = 0; i < n; i++) items[i] = fbtreeInsert(fbt, scatteredKey(&seed, &counter));
    ASSERT_EQ(fbtreeHeight(fbt), 2u);
    size_t full_leaves = fbtreeNumLeaves(fbt);

    fbtreeSetCompactionAllowed(false);
    deleteStrided(fbt, items, n, 2, 0);
    EXPECT_TRUE(fbtreeDebugValidate(fbt, false, NULL, 0));
    EXPECT_EQ(fbtreeNumLeaves(fbt), full_leaves) << "parked compaction must not free non-empty leaves";
    EXPECT_LT(loadFactor(fbt), 0.55);
    fbtreeSetCompactionAllowed(true);

    size_t i = 1;
    while (items[i] == NULL) i++;
    ASSERT_TRUE(fbtreeDelete(fbt, items[i]));
    expectValid();
    EXPECT_LT(fbtreeNumLeaves(fbt) * 3, full_leaves * 2);
    EXPECT_GT(loadFactor(fbt), 0.65);
    zfree(items);
}

/* A tree deep enough that a bottom inner node's parent is itself an inner
 * node rather than the root: the parent's cached child count for the compacted
 * node is refreshed on the way back up, and the validator checks it. */
TEST_F(FbtreeTest, CompactDeepTreeParentNotRoot) {
    /* Sequential append fills leaves to NODE_SIZE and bottom inners to ~half,
     * so exceeding NODE_SIZE bottom inners needs roughly NODE_SIZE^3 / 2 items. */
    const size_t n = (size_t)NODE_SIZE * NODE_SIZE * leafCapFor(7) * 6 / 10;
    sds *items = (sds *)zmalloc(n * sizeof(sds));
    for (size_t i = 0; i < n; i++) items[i] = fbtreeInsert(fbt, createBase26TestString("d", "", i, 5));
    ASSERT_GE(fbtreeHeight(fbt), 4u) << "tree not deep enough: root, inner, bottom inner, leaf";
    size_t leaves_before = fbtreeNumLeaves(fbt);

    /* Every leaf loses 60% of its items, so every bottom inner node crosses the
     * trigger, including the ones whose parent is not the root. Each node is
     * re-packed as it crosses 50% and then keeps shrinking toward 40% without
     * a second re-pack, so the leaf count drops by roughly a third. */
    deleteStrided(fbt, items, n, 5, 0);
    deleteStrided(fbt, items, n, 5, 2);
    deleteStrided(fbt, items, n, 5, 4);
    expectValid();
    EXPECT_LT(fbtreeNumLeaves(fbt) * 4, leaves_before * 3);
    EXPECT_GT(loadFactor(fbt), 0.55);
    EXPECT_GE(fbtreeHeight(fbt), 4u); /* compaction never collapses inner levels */
    EXPECT_TRUE(iterationSorted(fbt));

    /* Rank lookups still agree with pointer identity for the survivors. */
    unsigned long rank = 0;
    for (size_t i = 0; i < n; i++) {
        if (items[i] == NULL) continue;
        ASSERT_EQ(fbtreeGetAtRank(fbt, rank), items[i]) << "rank " << rank;
        rank++;
    }
    zfree(items);
}

/* Dense runs of keys sharing an 8-byte prefix, as packed zset items do for
 * equal scores. Leaf boundaries fall inside the runs, so compaction rewrites
 * exactly the boundaries where shared-prefix handling and anchors matter.
 * After scattered deletes every survivor must still be found at its own rank
 * and each prefix group must still answer a value-range count correctly. */
TEST_F(FbtreeTest, CompactWithDenseSharedPrefixRuns) {
    const int groups = 4;
    const int per_group = 4000;
    const int n = groups * per_group;
    sds *items = (sds *)zmalloc(n * sizeof(sds));
    bool *alive = (bool *)zmalloc(n * sizeof(bool));

    /* Insert in a scattered order within each group so items do not simply
     * append at the right edge. 7919 is prime and larger than per_group, so
     * (i * 7919) % per_group is a permutation. */
    for (int g = 0; g < groups; g++) {
        for (int i = 0; i < per_group; i++) {
            char buf[32];
            snprintf(buf, sizeof(buf), "PFX%05d%06d", g, (i * 7919) % per_group);
            items[g * per_group + i] = fbtreeInsert(fbt, createString(buf));
            alive[g * per_group + i] = true;
        }
    }
    ASSERT_EQ(fbtreeLength(fbt), (unsigned long)n);
    ASSERT_GE(fbtreeHeight(fbt), 3u);
    unsigned long leaves_before = fbtreeNumLeaves(fbt);

    /* Delete two of every three items in insertion order, which is scattered
     * in key order, so every leaf thins without emptying. */
    for (int i = 0; i < n; i++) {
        if (i % 3 == 0) continue;
        ASSERT_TRUE(fbtreeDelete(fbt, items[i]));
        alive[i] = false;
    }
    ASSERT_LT(fbtreeNumLeaves(fbt) * 2, leaves_before) << "compaction did not run";
    EXPECT_TRUE(fbtreeDebugValidate(fbt, false, NULL, 0));
    EXPECT_TRUE(iterationSorted(fbt));

    unsigned long survivors = 0;
    for (int i = 0; i < n; i++) {
        if (!alive[i]) continue;
        survivors++;
        long rank = fbtreeGetIndexOfItem(fbt, items[i]);
        ASSERT_GE(rank, 0) << "survivor " << i << " lost";
        ASSERT_EQ(fbtreeGetAtRank(fbt, (unsigned long)rank), items[i]) << "survivor " << i;
    }
    EXPECT_EQ(fbtreeLength(fbt), survivors);

    /* Each prefix group must still be addressable as a value range. */
    for (int g = 0; g < groups; g++) {
        char lo[16], hi[16];
        snprintf(lo, sizeof(lo), "PFX%05d", g);
        snprintf(hi, sizeof(hi), "PFX%05d~", g);
        sds min_val = createString(lo);
        sds max_val = createString(hi);
        unsigned long expected = 0;
        for (int i = g * per_group; i < (g + 1) * per_group; i++) expected += alive[i];
        EXPECT_EQ(fbtreeCountRangeByValue(fbt, min_val, max_val, 0, 0), expected) << "group " << g;
        sdsfree(min_val);
        sdsfree(max_val);
    }

    zfree(alive);
    zfree(items);
}

/* Reference set for the property test: the stored sds pointers the tree must
 * hold, in no particular order. Pointer identity is enough because the tree
 * stores the sds it is given and hands that same pointer back from lookups,
 * pops and the range-delete callback. */
#define LIVE_SET_CAPACITY 8192
typedef struct {
    sds items[LIVE_SET_CAPACITY];
    int n;
} liveSet;

static void liveSetAdd(liveSet *s, sds item) {
    ASSERT_LT(s->n, LIVE_SET_CAPACITY);
    s->items[s->n++] = item;
}

static void liveSetRemove(liveSet *s, const_sds item) {
    for (int i = 0; i < s->n; i++) {
        if (s->items[i] == item) {
            s->items[i] = s->items[--s->n];
            return;
        }
    }
    FAIL() << "removed an item the reference set did not hold";
}

static void liveSetRemoveCallback(sds item, void *ctx) {
    liveSetRemove((liveSet *)ctx, item);
}

/* The tree holds exactly the reference set: the same count, and every
 * reference item is found at a rank that hands back that same pointer. With
 * equal counts, n items each at its own rank leaves no room for a stray or
 * duplicated item, so this is a full content check. */
static bool treeMatchesLiveSet(fbtreeIndex *fbt, const liveSet *s) {
    if (fbtreeLength(fbt) != (unsigned long)s->n) return false;
    for (int i = 0; i < s->n; i++) {
        long rank = fbtreeGetIndexOfItem(fbt, s->items[i]);
        if (rank < 0 || fbtreeGetAtRank(fbt, (unsigned long)rank) != s->items[i]) return false;
    }
    return true;
}

/* Random mix of inserts, deletes, pops and range deletes on trees of varied
 * size and shape. Every operation must leave the structure valid, the items
 * in order, and the content equal to a reference set maintained alongside. */
TEST_F(FbtreeTest, PropertyMutationsWithInlineCompaction) {
    const int NUM_ITERATIONS = 120;
    uint32_t seed = 4526;
    int key_counter = 0;
    liveSet live;

    for (int iter = 0; iter < NUM_ITERATIONS; iter++) {
        fbtreeEmpty(fbt);
        live.n = 0;

        int target_size;
        if (iter < 40) {
            target_size = 1 + (testRandNext(&seed) % 80);
        } else if (iter < 80) {
            target_size = NODE_SIZE + 1 + (testRandNext(&seed) % 400);
        } else {
            target_size = 1000 + (testRandNext(&seed) % 3000);
        }
        for (int i = 0; i < target_size; i++) liveSetAdd(&live, fbtreeInsert(fbt, scatteredKey(&seed, &key_counter)));
        ASSERT_TRUE(fbtreeDebugValidate(fbt, false, NULL, 0)) << "iter=" << iter;

        int num_ops = 20 + (testRandNext(&seed) % 60);
        for (int op = 0; op < num_ops; op++) {
            int op_type = testRandNext(&seed) % 6;
            unsigned long len = fbtreeLength(fbt);

            if (op_type == 0) {
                int k = 1 + (int)(testRandNext(&seed) % 40);
                for (int j = 0; j < k; j++) liveSetAdd(&live, fbtreeInsert(fbt, scatteredKey(&seed, &key_counter)));
            } else if (op_type == 1 && len > 0) {
                const_sds victim = fbtreeGetAtRank(fbt, testRandNext(&seed) % len);
                liveSetRemove(&live, victim);
                ASSERT_TRUE(fbtreeDelete(fbt, victim));
            } else if (op_type == 2 && len > 0) {
                sds popped = (testRandNext(&seed) % 2) ? fbtreePopMin(fbt) : fbtreePopMax(fbt);
                ASSERT_NE(popped, nullptr);
                liveSetRemove(&live, popped);
                sdsfree(popped);
            } else if (op_type == 3 && len >= 2) {
                unsigned long start = testRandNext(&seed) % len;
                unsigned long end = start + (testRandNext(&seed) % (len - start));
                if (end >= len) end = len - 1;
                unsigned long deleted = fbtreeDeleteRangeByRank(fbt, start, end, liveSetRemoveCallback, &live);
                ASSERT_EQ(deleted, end - start + 1) << "op " << op << " iter=" << iter;
            } else if (len > 0) {
                /* Burst delete: many single deletes clustered in one region, the
                 * shape that leaves near-empty leaves next to full ones. */
                unsigned long base = testRandNext(&seed) % len;
                for (int k = 0; k < 30 && fbtreeLength(fbt) > 0; k++) {
                    unsigned long r = base < fbtreeLength(fbt) ? base : fbtreeLength(fbt) - 1;
                    const_sds victim = fbtreeGetAtRank(fbt, r);
                    liveSetRemove(&live, victim);
                    ASSERT_TRUE(fbtreeDelete(fbt, victim));
                }
            }

            ASSERT_TRUE(fbtreeDebugValidate(fbt, false, NULL, 0))
                << "Validation failed after op " << op << " type=" << op_type << " iter=" << iter;
            ASSERT_TRUE(iterationSorted(fbt)) << "op " << op << " type=" << op_type << " iter=" << iter;
            ASSERT_TRUE(treeMatchesLiveSet(fbt, &live))
                << "Content differs from the reference set after op " << op << " type=" << op_type << " iter=" << iter;
        }
    }
}

/* ========== Inner node capacity classes ========== */

static const unsigned kInnerClassCap[INNER_NUM_CLASSES] = {8, 16, 32, NODE_SIZE};

/* Deterministic Fisher-Yates shuffle (<random> clashes with server macros). */
template <typename T>
static void lcgShuffle(std::vector<T> &v, uint64_t seed) {
    for (size_t i = v.size(); i > 1; i--) {
        seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
        std::swap(v[i - 1], v[(seed >> 33) % i]);
    }
}

/* Grow a tree through every inner capacity class, with inline and spilled
 * prefixes, in three insert orders. After each insert the tree must validate
 * (class/capacity, features, anchors, sizes). For sorted input the root class
 * must be the smallest one that holds its children. Then delete everything,
 * validating along the way. */
TEST_F(FbtreeTest, InnerNodeClassGrowthAndPrefix) {
    const size_t prefix_lens[] = {0, 40, 120, 200, 300};
    for (size_t plen : prefix_lens) {
        for (int order = 0; order < 3; order++) {
            const int N = 1400; /* about 23..46 leaves under one root: classes 0..2 */
            std::vector<int> ids(N);
            std::iota(ids.begin(), ids.end(), 0);
            if (order == 1) std::reverse(ids.begin(), ids.end());
            if (order == 2) lcgShuffle(ids, 12345 + (unsigned)plen);
            std::vector<sds> items;
            bool seen_class[INNER_NUM_CLASSES] = {false};
            for (int i = 0; i < N; i++) {
                char suffix[16];
                snprintf(suffix, sizeof(suffix), "%05d", ids[i]);
                items.push_back(fbtreeInsert(fbt, createPrefixString("P", plen, suffix)));
                ASSERT_TRUE(fbtreeDebugValidate(fbt, false, NULL, 0)) << "plen=" << plen << " order=" << order << " i=" << i;
                if (!fbt->root->is_leaf) {
                    innerNode *root = (innerNode *)(void *)fbt->root;
                    ASSERT_LT(root->header.cls, INNER_NUM_CLASSES);
                    seen_class[root->header.cls] = true;
                    ASSERT_LE(root->header.num_items, kInnerClassCap[root->header.cls]);
                    if (order != 2 && root->header.cls > 0) {
                        ASSERT_GT(root->header.num_items, kInnerClassCap[root->header.cls - 1]);
                    }
                }
            }
            EXPECT_TRUE(seen_class[0] && seen_class[1]) << "plen=" << plen << " order=" << order;
            EXPECT_EQ(fbtreeLength(fbt), (unsigned long)N);
            auto all = collectForward();
            ASSERT_EQ(all.size(), (size_t)N);
            EXPECT_TRUE(std::is_sorted(all.begin(), all.end()));
            for (unsigned long r = 0; r < (unsigned long)N; r += 37) {
                const_sds at = fbtreeGetAtRank(fbt, r);
                ASSERT_NE(at, nullptr);
                ASSERT_EQ(fbtreeGetIndexOfItem(fbt, at), (long)r);
            }
            std::vector<sds> shuffled = items;
            lcgShuffle(shuffled, 777);
            for (size_t i = 0; i < shuffled.size(); i++) {
                ASSERT_TRUE(fbtreeDelete(fbt, shuffled[i]));
                if (i % 50 == 0) {
                    ASSERT_TRUE(fbtreeDebugValidate(fbt, false, NULL, 0)) << "delete " << i;
                }
            }
            expectEmpty();
        }
    }
}

/* A tree just above the listpack limit keeps a small root. */
TEST_F(FbtreeTest, InnerNodeSmallRootMemory) {
    for (int i = 0; i < 129; i++) {
        char buf[16];
        snprintf(buf, sizeof(buf), "m%05d", (i * 7919) % 100000);
        fbtreeInsert(fbt, createString(buf));
    }
    expectValid();
    ASSERT_FALSE(fbt->root->is_leaf);
    innerNode *root = (innerNode *)(void *)fbt->root;
    EXPECT_EQ(root->header.cls, 0);
    EXPECT_LE(fbtreeEstimateStructureMemory(fbt),
              sizeof(fbtreeIndex) + fbtreeNumLeaves(fbt) * LEAF_BYTES + INNER_CLASS_0_BYTES);
}

/* ========== Leaf fill and churn with class-fitted leaves ========== */

/* Small deterministic generator (splitmix64); <random> clashes with server macros. */
struct RedistRng {
    unsigned long long x;
    explicit RedistRng(unsigned long long seed) :
        x(seed) {
    }
    unsigned long long operator()() {
        unsigned long long z = (x += 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31);
    }
};

/* Random-order inserts of 17 B keys: the leaves are class-fitted, so the live
 * record bytes must fill clearly more than half of the leaf bytes (a 50/50 split
 * alone gives about 69%; grow-to-fit keeps every leaf at its class). */
TEST_F(FbtreeTest, RandomInsertsFillClassFittedLeaves) {
    RedistRng rng(42);
    const int N = 60000;
    for (int i = 0; i < N; i++) {
        char buf[32];
        snprintf(buf, sizeof(buf), "%016llx", (unsigned long long)rng());
        fbtreeInsert(fbt, createString(buf));
    }
    expectValid();
    size_t live = 0;
    for (leafNode *l = fbt->leftmost_leaf; l; l = l->next) live += l->live + 2u * l->header.num_items;
    double fill = (double)live / (double)fbt->leaf_bytes;
    EXPECT_GT(fill, 0.78) << "fill " << fill;
}

/* Ascending and descending inserts keep full leaves (hint paths). */
TEST_F(FbtreeTest, SequentialInsertsKeepLeavesFull) {
    for (int i = 0; i < 20000; i++) {
        char buf[32];
        snprintf(buf, sizeof(buf), "k%08d", i);
        fbtreeInsert(fbt, createString(buf));
    }
    expectValid();
    EXPECT_LE(fbt->num_leaves, (20000UL + LEAF_MAX_ITEMS - 1) / LEAF_MAX_ITEMS + 1);
    fbtreeFree(fbt);
    fbt = fbtreeCreate();
    for (int i = 20000; i > 0; i--) {
        char buf[32];
        snprintf(buf, sizeof(buf), "k%08d", i);
        fbtreeInsert(fbt, createString(buf));
    }
    expectValid();
    EXPECT_LE(fbt->num_leaves, (20000UL + LEAF_MAX_ITEMS - 1) / LEAF_MAX_ITEMS + 1);
}

/* Differential churn against std::set: inserts and deletes with several key shapes
 * (shared long prefix, short/long varied lengths, binary). Validates the tree,
 * the ordering and the rank/index of items. */
TEST_F(FbtreeTest, MixedShapeChurnMatchesStdSet) {
    for (int shape = 0; shape < 4; shape++) {
        RedistRng rng(1000 + shape);
        std::set<std::string> ref;
        std::map<std::string, sds> ptrs; /* fbtreeDelete matches by item pointer */
        auto makeKey = [&](unsigned long long v) {
            char buf[400];
            int len;
            switch (shape) {
            case 0: len = snprintf(buf, sizeof(buf), "%016llx", v % 5000); break;
            case 1: len = snprintf(buf, sizeof(buf), "prefix_common_to_all_keys_%08llu", v % 4000); break;
            case 2: len = snprintf(buf, sizeof(buf), "%0*llu", (int)(1 + v % 40), v % 3000); break;
            default: {
                std::string s((size_t)(1 + v % 9), '\0');
                unsigned long long x = v * 0x9E3779B97F4A7C15ULL;
                for (auto &c : s) {
                    c = (char)(x & 0xff);
                    x >>= 7;
                }
                return s;
            }
            }
            return std::string(buf, len);
        };
        for (int op = 0; op < 60000; op++) {
            std::string k = makeKey(rng());
            bool del = (op > 6000) && (rng() % 100 < 45);
            if (del) {
                auto it = ref.lower_bound(k);
                if (it == ref.end()) continue;
                k = *it;
                ASSERT_TRUE(fbtreeDelete(fbt, ptrs[k])) << "shape " << shape;
                ptrs.erase(k);
                ref.erase(it);
            } else if (!ref.count(k)) {
                ptrs[k] = fbtreeInsert(fbt, sdsnewlen(k.data(), k.size()));
                ref.insert(k);
            }
            if (op % 3000 == 0) {
                char err[256];
                ASSERT_TRUE(fbtreeDebugValidate(fbt, false, err, sizeof(err))) << "shape " << shape << " op " << op << " " << err;
            }
        }
        expectValid();
        ASSERT_EQ(fbtreeLength(fbt), ref.size());
        size_t idx = 0;
        for (const auto &k : ref) {
            const_sds it = fbtreeGetAtRank(fbt, idx);
            ASSERT_NE(it, nullptr);
            ASSERT_EQ(std::string(it, sdslen(it)), k) << "shape " << shape << " rank " << idx;
            ASSERT_EQ(fbtreeGetIndexOfItem(fbt, it), (long)idx);
            idx++;
        }
        auto fwd = collectForward();
        ASSERT_EQ(fwd.size(), ref.size());
        ASSERT_TRUE(std::equal(fwd.begin(), fwd.end(), ref.begin()));
        fbtreeFree(fbt);
        fbt = fbtreeCreate();
    }
}

/* Churn with small (class 0-2) inner nodes and long shared prefixes. The
 * prefix lengths 120, 150 and 200 straddle the inline prefix capacity of the
 * small classes, so an anchor change at the first or last child of a bottom
 * node re-installs a prefix that is inline in one class and spilled to the
 * heap in another. Random inserts then mixed deletes, with the tree validated
 * every few operations and compared with std::set at the end. */
TEST_F(FbtreeTest, ChurnWithSmallInnerClassesAndLongPrefixes) {
    const size_t prefix_lens[] = {120, 150, 200};
    bool class_seen[INNER_NUM_CLASSES] = {false};
    for (size_t pl : prefix_lens) {
        for (int groups = 1; groups <= 2; groups++) {
            RedistRng rng(7000 + pl + groups);
            std::set<std::string> ref;
            std::map<std::string, sds> ptrs;
            auto makeKey = [&](unsigned long long v) {
                char suffix[40];
                int sl = snprintf(suffix, sizeof(suffix), "%08llx", v % 3000);
                char g = (groups == 2 && (v >> 40) % 2) ? 'B' : 'A';
                return std::string(pl, g) + std::string(suffix, sl);
            };
            for (int op = 0; op < 20000; op++) {
                std::string k = makeKey(rng());
                /* Phase 1 grows, phase 2 mixes deletes, phase 3 shrinks and regrows. */
                int del_pct = op < 4000 ? 0 : (op < 14000 ? 40 : 70);
                bool del = (int)(rng() % 100) < del_pct;
                if (del) {
                    auto it = ref.lower_bound(k);
                    if (it == ref.end()) continue;
                    k = *it;
                    ASSERT_TRUE(fbtreeDelete(fbt, ptrs[k])) << "prefix " << pl;
                    ptrs.erase(k);
                    ref.erase(it);
                } else if (!ref.count(k)) {
                    ptrs[k] = fbtreeInsert(fbt, sdsnewlen(k.data(), k.size()));
                    ref.insert(k);
                }
                if (fbt->root && !fbt->root->is_leaf) class_seen[fbt->root->cls] = true;
                if (op % 7 == 0) {
                    char err[256];
                    ASSERT_TRUE(fbtreeDebugValidate(fbt, false, err, sizeof(err)))
                        << "prefix " << pl << " groups " << groups << " op " << op << " " << err;
                }
            }
            expectValid();
            ASSERT_EQ(fbtreeLength(fbt), ref.size());
            size_t idx = 0;
            for (const auto &k : ref) {
                const_sds it = fbtreeGetAtRank(fbt, idx);
                ASSERT_NE(it, nullptr);
                ASSERT_EQ(std::string(it, sdslen(it)), k) << "prefix " << pl << " rank " << idx;
                ASSERT_EQ(fbtreeGetIndexOfItem(fbt, it), (long)idx);
                idx++;
            }
            fbtreeFree(fbt);
            fbt = fbtreeCreate();
        }
    }
    EXPECT_TRUE(class_seen[0] && class_seen[1] && class_seen[2]) << "root classes seen: " << class_seen[0] << class_seen[1]
                                                                 << class_seen[2] << class_seen[3];
}

/* ==========================================================================
 * Design D (embedded records) tests. The token adapter checks, on every
 * record move, that no record lands on the address of a live handle, and
 * expectValid() checks that every live handle decodes to its own record
 * (the zset hashtable-entry invariant) and the anchors are the current
 * handles of each child's last record.
 * ========================================================================== */

/* Random key of length len (1..max) with a NUL-free body; unique by counter. */
static sds mixedKey(uint32_t *seed, int *counter, size_t minlen, size_t maxlen) {
    size_t len = minlen + testRandNext(seed) % (maxlen - minlen + 1);
    char buf[16];
    int n = snprintf(buf, sizeof(buf), "%08d", (*counter)++);
    sds s = sdsnewlen(NULL, len < (size_t)n ? (size_t)n : len);
    /* Random first byte so inserts scatter; counter keeps keys unique. */
    s[0] = (char)('a' + testRandNext(seed) % 26);
    memcpy(s + 1, buf, n);
    for (size_t i = n + 1; i < sdslen(s); i++) s[i] = (char)('A' + (testRandNext(seed) % 26));
    return s;
}

static unsigned long tokMoves(fbtreeIndex *fbt) {
    FbtTokMap *m = fbtMap(fbt);
    return m ? m->moves : 0;
}

/* Holes in one leaf, then inserts that only fit after the heap is
 * compacted: records slide inside the leaf and every handle must follow. */
TEST_F(FbtreeTest, HeapCompactionAfterRandomHolesKeepsHandles) {
    uint32_t seed = 99;
    int counter = 0;
    std::vector<sds> live;
    for (int round = 0; round < 40; round++) {
        /* Fill the root leaf close to full with 20..60 byte keys. */
        while (fbt->root == nullptr || (fbt->root->is_leaf && asLeaf(fbt->root)->live < LEAF_PAYLOAD - 400)) {
            live.push_back(fbtreeInsert(fbt, mixedKey(&seed, &counter, 20, 60)));
            expectValid();
        }
        if (!fbt->root->is_leaf) break;
        /* Random holes. */
        for (int k = 0; k < 8 && !live.empty(); k++) {
            size_t idx = testRandNext(&seed) % live.size();
            ASSERT_TRUE(fbtreeDelete(fbt, live[idx]));
            live.erase(live.begin() + idx);
            expectValid();
        }
    }
    EXPECT_GT(tokMoves(fbt), 0u) << "the test must reach heap compaction";
    fbtreeEmpty(fbt);
}

/* Random mixed-length churn (inline 8..72 B keys and escaped long keys) with
 * every structural path: split, grow, shrink, heap and leaf compaction,
 * pops and range deletes. Validates after every operation. */
TEST_F(FbtreeTest, MixedLengthChurnValidAfterEveryOp) {
    uint32_t seed = 31337;
    int counter = 0;
    std::vector<sds> live;
    for (int i = 0; i < 1500; i++) live.push_back(fbtreeInsert(fbt, mixedKey(&seed, &counter, 1, 120)));
    expectValid();
    for (int op = 0; op < 2500; op++) {
        int t = testRandNext(&seed) % 10;
        if (t < 4 || live.empty()) {
            live.push_back(fbtreeInsert(fbt, mixedKey(&seed, &counter, 1, 120)));
        } else if (t < 7) {
            size_t idx = testRandNext(&seed) % live.size();
            ASSERT_TRUE(fbtreeDelete(fbt, live[idx]));
            live[idx] = live.back();
            live.pop_back();
        } else if (t == 7) {
            sds p = (testRandNext(&seed) % 2) ? fbtreePopMin(fbt) : fbtreePopMax(fbt);
            for (size_t i = 0; i < live.size(); i++)
                if (live[i] == p) {
                    live[i] = live.back();
                    live.pop_back();
                    break;
                }
            sdsfree(p);
        } else if (t == 8) {
            /* Burst of deletes in one region: drives leaf compaction. */
            unsigned long len = fbtreeLength(fbt);
            unsigned long base = testRandNext(&seed) % len;
            for (int k = 0; k < 40 && fbtreeLength(fbt) > 1; k++) {
                unsigned long r = base < fbtreeLength(fbt) ? base : fbtreeLength(fbt) - 1;
                const_sds v = fbtreeGetAtRank(fbt, r);
                for (size_t i = 0; i < live.size(); i++)
                    if (live[i] == v) {
                        live[i] = live.back();
                        live.pop_back();
                        break;
                    }
                ASSERT_TRUE(fbtreeDelete(fbt, v));
            }
        } else {
            unsigned long len = fbtreeLength(fbt);
            if (len < 10) continue;
            unsigned long s = testRandNext(&seed) % len;
            unsigned long e = s + testRandNext(&seed) % 30;
            if (e >= len) e = len - 1;
            std::vector<sds> gone;
            for (unsigned long r = s; r <= e; r++) gone.push_back((sds)fbtreeGetAtRank(fbt, r));
            ASSERT_EQ(fbtreeDeleteRangeByRank(fbt, s, e, NULL, NULL), e - s + 1);
            for (sds g : gone)
                for (size_t i = 0; i < live.size(); i++)
                    if (live[i] == g) {
                        live[i] = live.back();
                        live.pop_back();
                        break;
                    }
        }
        ASSERT_NO_FATAL_FAILURE(expectValid()) << "op " << op << " type " << t;
        ASSERT_EQ(fbtreeLength(fbt), live.size());
    }
    EXPECT_GT(tokMoves(fbt), 1000u);
}

/* Defrag relocates whole leaves (all records move) and escaped long keys:
 * every handle and every anchor must follow, with full and partial
 * relocation. */
TEST_F(FbtreeTest, DefragRelocatesLeavesWithMixedKeys) {
    uint32_t seed = 7;
    int counter = 0;
    for (int i = 0; i < 6000; i++) fbtreeInsert(fbt, mixedKey(&seed, &counter, 1, 150));
    expectValid();
    for (int pass = 0; pass < 3; pass++) {
        g_fbtreeDefragCounter = 0;
        g_fbtreeDefragEveryN = pass + 1;
        unsigned long cursor = 0;
        int calls = 0;
        do {
            cursor = fbtreeDefragScan(fbt, cursor, fbtreeDefragNoopItemCallback, NULL, fbtreeDefragEveryN);
            calls++;
        } while (cursor != 0 && calls < 100000);
        ASSERT_EQ(cursor, 0u);
        ASSERT_NO_FATAL_FAILURE(expectValid()) << "pass " << pass;
        /* Mutations after defrag still work. */
        for (int i = 0; i < 300; i++) fbtreeInsert(fbt, mixedKey(&seed, &counter, 1, 150));
        ASSERT_NO_FATAL_FAILURE(expectValid());
    }
}

/* Escaped keys (above FBTREE_EMBED_MAX_KEY, member 128 to 300 B with the
 * 8 B score): the leaf holds only the escape record. Insert, delete, pop,
 * split, grow, shrink and defrag move that record to any address, so the
 * pointer must follow it and the keys must stay readable and in order. Under
 * the address sanitizer the pointer is 8-aligned and the record is 17 B;
 * otherwise it sits at the handle and the record is 10 B. */
TEST_F(FbtreeTest, EscapedKeys136To308ChurnDefragKeepsKeysAndOrder) {
#ifdef FBTREE_ESC_ALIGNED
    EXPECT_EQ(FBTREE_ITEM_ESC_RECORD, 17);
#else
    EXPECT_EQ(FBTREE_ITEM_ESC_RECORD, 10);
#endif
    uint32_t seed = 4242;
    int counter = 0;
    std::vector<sds> live;
    auto checkOrder = [&]() {
        std::vector<std::string> ref;
        for (sds s : live) ref.emplace_back(s, sdslen(s));
        std::sort(ref.begin(), ref.end());
        ASSERT_EQ(fbtreeLength(fbt), ref.size());
        for (size_t r = 0; r < ref.size(); r += 7) {
            const_sds v = fbtreeGetAtRank(fbt, r);
            ASSERT_EQ(std::string(v, sdslen(v)), ref[r]) << "rank " << r;
        }
    };
    for (int i = 0; i < 3000; i++) live.push_back(fbtreeInsert(fbt, mixedKey(&seed, &counter, 136, 308)));
    expectValid();
    ASSERT_NO_FATAL_FAILURE(checkOrder());
    for (int op = 0; op < 3000; op++) {
        int t = testRandNext(&seed) % 10;
        if (t < 5 || live.size() < 50) {
            live.push_back(fbtreeInsert(fbt, mixedKey(&seed, &counter, 136, 308)));
        } else if (t < 8) {
            size_t idx = testRandNext(&seed) % live.size();
            ASSERT_TRUE(fbtreeDelete(fbt, live[idx]));
            live[idx] = live.back();
            live.pop_back();
        } else {
            sds p = (testRandNext(&seed) % 2) ? fbtreePopMin(fbt) : fbtreePopMax(fbt);
            for (size_t i = 0; i < live.size(); i++)
                if (live[i] == p) {
                    live[i] = live.back();
                    live.pop_back();
                    break;
                }
            sdsfree(p);
        }
        if (op % 100 == 0) {
            ASSERT_NO_FATAL_FAILURE(expectValid()) << "op " << op;
            ASSERT_NO_FATAL_FAILURE(checkOrder()) << "op " << op;
        }
    }
    for (int pass = 0; pass < 3; pass++) {
        g_fbtreeDefragCounter = 0;
        g_fbtreeDefragEveryN = pass + 1;
        unsigned long cursor = 0;
        int calls = 0;
        do {
            cursor = fbtreeDefragScan(fbt, cursor, fbtreeDefragNoopItemCallback, NULL, fbtreeDefragEveryN);
            calls++;
        } while (cursor != 0 && calls < 100000);
        ASSERT_EQ(cursor, 0u);
        ASSERT_NO_FATAL_FAILURE(expectValid()) << "pass " << pass;
        ASSERT_NO_FATAL_FAILURE(checkOrder()) << "pass " << pass;
    }
}

/* ReplaceKey (the UpdateScore path) inserts first, reports (old, new) once,
 * then deletes old; the returned handle must survive the delete's moves. */
static int g_replace_moves = 0;
static const char *g_replace_old = nullptr;
static const char *g_replace_new = nullptr;
static void replaceMovedHook(const char *old_item, const char *new_item, void *ctx) {
    (void)ctx;
    g_replace_moves++;
    if (old_item == g_replace_old) g_replace_old = new_item; /* follows `old` */
    if (old_item == g_replace_new) g_replace_new = new_item;
}

TEST_F(FbtreeTest, ReplaceKeyReportsOldToNew) {
    fbtreeIndex *t = fbtreeCreate(); /* adapter tree; we override its hook */
    uint32_t seed = 5;
    int counter = 0;
    for (int i = 0; i < 3000; i++) fbtreeInsert(t, mixedKey(&seed, &counter, 10, 40));
    fbtreeSetMovedCallback(t, replaceMovedHook, nullptr);
    for (int r = 0; r < 500; r++) {
        fbtreeItem old = (fbtreeItem)(const void *)leafItemAt(t->leftmost_leaf, 0);
        if (r % 3 == 1) old = real_fbtreeGetAtRank(t, testRandNext(&seed) % fbtreeLength(t));
        size_t len;
        const char *k = fbtreeItemGetKey(old, &len);
        std::string nk(k, len);
        nk[0] = (char)('a' + testRandNext(&seed) % 26); /* new position */
        g_replace_old = (const char *)old;
        fbtreeItem h = fbtreeReplaceKey(t, old, nk.data(), nk.size());
        size_t hl;
        const char *hk = fbtreeItemGetKey(h, &hl);
        ASSERT_EQ(std::string(hk, hl), nk);
        ASSERT_GE(real_fbtreeGetIndexOfItem(t, h), 0);
        ASSERT_TRUE(fbtreeDebugValidate(t, false, NULL, 0));
    }
    ASSERT_EQ(fbtreeLength(t), 3000u);
    EXPECT_GT(g_replace_moves, 500);
    fbtreeSetMovedCallback(t, fbtTokMoved, fbtMap(t));
    fbtTokForgetAll(t);
    fbtreeFree(t);
}
