/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

extern "C" {
#include "kvstore.h"
#include "monotonic.h"
}

uint64_t hashTestCallback(const void *key) {
    return hashtableGenHashFunction((const char *)key, strlen((const char *)key));
}

uint64_t hashConflictTestCallback(const void *key) {
    UNUSED(key);
    return 0;
}

int cmpTestCallback(const void *k1, const void *k2) {
    return strcmp((const char *)k1, (const char *)k2) == 0;
}

void freeTestCallback(void *val) {
    zfree(val);
}

/* Hashtable types used for tests - initialized in SetUpTestSuite */
static hashtableType KvstoreHashtableTestType;
static hashtableType KvstoreConflictHashtableTestType;

char *stringFromInt(int value) {
    char buf[32];
    int len;
    char *s;

    len = snprintf(buf, sizeof(buf), "%d", value);
    s = (char *)zmalloc(len + 1);
    memcpy(s, buf, len);
    s[len] = '\0';
    return s;
}

class KvstoreTest : public ::testing::Test {
  protected:
    static void SetUpTestSuite() {
        monotonicInit();

        /* Initialize KvstoreHashtableTestType explicitly by field name to avoid
         * dependency on field order (designated initializers require C++20). */
        memset(&KvstoreHashtableTestType, 0, sizeof(KvstoreHashtableTestType));
        KvstoreHashtableTestType.hashFunction = hashTestCallback;
        KvstoreHashtableTestType.keyCompare = cmpTestCallback;
        KvstoreHashtableTestType.entryDestructor = freeTestCallback;
        KvstoreHashtableTestType.rehashingStarted = kvstoreHashtableRehashingStarted;
        KvstoreHashtableTestType.rehashingCompleted = kvstoreHashtableRehashingCompleted;
        KvstoreHashtableTestType.trackMemUsage = kvstoreHashtableTrackMemUsage;
        KvstoreHashtableTestType.getMetadataSize = kvstoreHashtableMetadataSize;

        /* Initialize KvstoreConflictHashtableTestType */
        memset(&KvstoreConflictHashtableTestType, 0, sizeof(KvstoreConflictHashtableTestType));
        KvstoreConflictHashtableTestType.hashFunction = hashConflictTestCallback;
        KvstoreConflictHashtableTestType.keyCompare = cmpTestCallback;
        KvstoreConflictHashtableTestType.entryDestructor = freeTestCallback;
        KvstoreConflictHashtableTestType.rehashingStarted = kvstoreHashtableRehashingStarted;
        KvstoreConflictHashtableTestType.rehashingCompleted = kvstoreHashtableRehashingCompleted;
        KvstoreConflictHashtableTestType.trackMemUsage = kvstoreHashtableTrackMemUsage;
        KvstoreConflictHashtableTestType.getMetadataSize = kvstoreHashtableMetadataSize;
    }
};

TEST_F(KvstoreTest, kvstoreAdd16Keys) {
    int i;

    int didx = 0;
    kvstore *kvs0 = kvstoreCreate(&KvstoreHashtableTestType, 0, 0);
    kvstore *kvs1 = kvstoreCreate(&KvstoreHashtableTestType, 0, KVSTORE_ALLOCATE_HASHTABLES_ON_DEMAND);
    kvstore *kvs2 = kvstoreCreate(&KvstoreHashtableTestType, 0, KVSTORE_ALLOCATE_HASHTABLES_ON_DEMAND | KVSTORE_FREE_EMPTY_HASHTABLES);

    for (i = 0; i < 16; i++) {
        ASSERT_TRUE(kvstoreHashtableAdd(kvs0, didx, stringFromInt(i)));
        ASSERT_TRUE(kvstoreHashtableAdd(kvs1, didx, stringFromInt(i)));
        ASSERT_TRUE(kvstoreHashtableAdd(kvs2, didx, stringFromInt(i)));
    }
    ASSERT_EQ(kvstoreHashtableSize(kvs0, didx), 16u);
    ASSERT_EQ(kvstoreSize(kvs0), 16u);
    ASSERT_EQ(kvstoreHashtableSize(kvs1, didx), 16u);
    ASSERT_EQ(kvstoreSize(kvs1), 16u);
    ASSERT_EQ(kvstoreHashtableSize(kvs2, didx), 16u);
    ASSERT_EQ(kvstoreSize(kvs2), 16u);

    kvstoreRelease(kvs0);
    kvstoreRelease(kvs1);
    kvstoreRelease(kvs2);
}

TEST_F(KvstoreTest, kvstoreIteratorRemoveAllKeysNoDeleteEmptyHashtable) {
    hashtableType *type[] = {
        &KvstoreHashtableTestType,
        &KvstoreConflictHashtableTestType,
        nullptr,
    };

    for (int t = 0; type[t] != nullptr; t++) {
        hashtableType *testType = type[t];
        printf("Testing %d hashtableType\n", t);

        int i;
        void *key;
        kvstoreIterator *kvs_it;

        int didx = 0;
        int curr_slot = 0;
        kvstore *kvs1 = kvstoreCreate(testType, 0, KVSTORE_ALLOCATE_HASHTABLES_ON_DEMAND);

        for (i = 0; i < 16; i++) {
            ASSERT_TRUE(kvstoreHashtableAdd(kvs1, didx, stringFromInt(i)));
        }

        kvs_it = kvstoreIteratorInit(kvs1, HASHTABLE_ITER_SAFE);
        while (kvstoreIteratorNext(kvs_it, &key)) {
            curr_slot = kvstoreIteratorGetCurrentHashtableIndex(kvs_it);
            ASSERT_TRUE(kvstoreHashtableDelete(kvs1, curr_slot, key));
        }
        kvstoreIteratorRelease(kvs_it);

        hashtable *ht = kvstoreGetHashtable(kvs1, didx);
        ASSERT_NE(ht, nullptr);
        ASSERT_EQ(kvstoreHashtableSize(kvs1, didx), 0u);
        ASSERT_EQ(kvstoreSize(kvs1), 0u);

        kvstoreRelease(kvs1);
    }
}

TEST_F(KvstoreTest, kvstoreIteratorRemoveAllKeysDeleteEmptyHashtable) {
    int i;
    void *key;
    kvstoreIterator *kvs_it;

    int didx = 0;
    int curr_slot = 0;
    kvstore *kvs2 = kvstoreCreate(&KvstoreHashtableTestType, 0, KVSTORE_ALLOCATE_HASHTABLES_ON_DEMAND | KVSTORE_FREE_EMPTY_HASHTABLES);

    for (i = 0; i < 16; i++) {
        ASSERT_TRUE(kvstoreHashtableAdd(kvs2, didx, stringFromInt(i)));
    }

    kvs_it = kvstoreIteratorInit(kvs2, HASHTABLE_ITER_SAFE);
    while (kvstoreIteratorNext(kvs_it, &key)) {
        curr_slot = kvstoreIteratorGetCurrentHashtableIndex(kvs_it);
        ASSERT_TRUE(kvstoreHashtableDelete(kvs2, curr_slot, key));
    }
    kvstoreIteratorRelease(kvs_it);

    /* Make sure the hashtable was removed from the rehashing list. */
    while (kvstoreIncrementallyRehash(kvs2, 1000)) {
    }

    hashtable *ht = kvstoreGetHashtable(kvs2, didx);
    ASSERT_EQ(ht, nullptr);
    ASSERT_EQ(kvstoreHashtableSize(kvs2, didx), 0u);
    ASSERT_EQ(kvstoreSize(kvs2), 0u);

    kvstoreRelease(kvs2);
}

TEST_F(KvstoreTest, kvstoreHashtableIteratorRemoveAllKeysNoDeleteEmptyHashtable) {
    int i;
    void *key;
    kvstoreHashtableIterator *kvs_di;

    int didx = 0;
    kvstore *kvs1 = kvstoreCreate(&KvstoreHashtableTestType, 0, KVSTORE_ALLOCATE_HASHTABLES_ON_DEMAND);

    for (i = 0; i < 16; i++) {
        ASSERT_TRUE(kvstoreHashtableAdd(kvs1, didx, stringFromInt(i)));
    }

    kvs_di = kvstoreGetHashtableIterator(kvs1, didx, HASHTABLE_ITER_SAFE);
    while (kvstoreHashtableIteratorNext(kvs_di, &key)) {
        ASSERT_TRUE(kvstoreHashtableDelete(kvs1, didx, key));
    }
    kvstoreReleaseHashtableIterator(kvs_di);

    hashtable *ht = kvstoreGetHashtable(kvs1, didx);
    ASSERT_NE(ht, nullptr);
    ASSERT_EQ(kvstoreHashtableSize(kvs1, didx), 0u);
    ASSERT_EQ(kvstoreSize(kvs1), 0u);

    kvstoreRelease(kvs1);
}

TEST_F(KvstoreTest, kvstoreHashtableIteratorRemoveAllKeysDeleteEmptyHashtable) {
    int i;
    void *key;
    kvstoreHashtableIterator *kvs_di;

    int didx = 0;
    kvstore *kvs2 = kvstoreCreate(&KvstoreHashtableTestType, 0, KVSTORE_ALLOCATE_HASHTABLES_ON_DEMAND | KVSTORE_FREE_EMPTY_HASHTABLES);

    for (i = 0; i < 16; i++) {
        ASSERT_TRUE(kvstoreHashtableAdd(kvs2, didx, stringFromInt(i)));
    }

    kvs_di = kvstoreGetHashtableIterator(kvs2, didx, HASHTABLE_ITER_SAFE);
    while (kvstoreHashtableIteratorNext(kvs_di, &key)) {
        ASSERT_TRUE(kvstoreHashtableDelete(kvs2, didx, key));
    }
    kvstoreReleaseHashtableIterator(kvs_di);

    hashtable *ht = kvstoreGetHashtable(kvs2, didx);
    ASSERT_EQ(ht, nullptr);
    ASSERT_EQ(kvstoreHashtableSize(kvs2, didx), 0u);
    ASSERT_EQ(kvstoreSize(kvs2), 0u);

    kvstoreRelease(kvs2);
}

/* Starts rehashing in the hash table at 'didx' by adding some keys and then
 * expanding it. */
static void startRehashing(kvstore *kvs, int didx, int first_key) {
    for (int i = first_key; i < first_key + 100; i++) {
        ASSERT_TRUE(kvstoreHashtableAdd(kvs, didx, stringFromInt(i)));
    }
    /* Adding the keys may have started an automatic resize that is not done
     * yet (this depends on the bucket size, e.g. on 32-bit builds). Complete
     * it, because a new resize can't start while rehashing. */
    hashtable *ht = kvstoreGetHashtable(kvs, didx);
    while (hashtableIsRehashing(ht)) hashtableRehashMicroseconds(ht, 1000);
    ASSERT_TRUE(kvstoreHashtableExpand(kvs, didx, 10000));
    ASSERT_TRUE(hashtableIsRehashing(kvstoreGetHashtable(kvs, didx)));
}

TEST_F(KvstoreTest, kvstoreIncrementallyRehashSkipsPausedHashtable) {
    kvstore *kvs = kvstoreCreate(&KvstoreHashtableTestType, 1, 0);

    /* Hash table 0 is first in the rehashing list. */
    startRehashing(kvs, 0, 0);
    startRehashing(kvs, 1, 100);
    ASSERT_EQ(kvstoreHashtableRehashingCount(kvs), 2u);

    hashtable *ht0 = kvstoreGetHashtable(kvs, 0);
    hashtable *ht1 = kvstoreGetHashtable(kvs, 1);
    hashtablePauseRehashing(ht0);
    ssize_t idx0 = hashtableGetRehashingIndex(ht0);
    ssize_t idx1 = hashtableGetRehashingIndex(ht1);

    /* The paused hash table must not block the hash table after it in the
     * list. The time budget is large, so the loop can't run out of time
     * before it reaches hash table 1. */
    kvstoreIncrementallyRehash(kvs, 1000000);
    ASSERT_EQ(hashtableGetRehashingIndex(ht0), idx0);
    ASSERT_TRUE(!hashtableIsRehashing(ht1) || hashtableGetRehashingIndex(ht1) > idx1);

    hashtableResumeRehashing(ht0);
    kvstoreRelease(kvs);
}

TEST_F(KvstoreTest, kvstoreHashtableExpand) {
    kvstore *kvs = kvstoreCreate(&KvstoreHashtableTestType, 0, KVSTORE_ALLOCATE_HASHTABLES_ON_DEMAND | KVSTORE_FREE_EMPTY_HASHTABLES);

    ASSERT_EQ(kvstoreGetHashtable(kvs, 0), nullptr);
    ASSERT_TRUE(kvstoreHashtableExpand(kvs, 0, 10000));
    ASSERT_NE(kvstoreGetHashtable(kvs, 0), nullptr);
    ASSERT_GT(kvstoreBuckets(kvs), 0u);
    ASSERT_EQ(kvstoreBuckets(kvs), kvstoreHashtableBuckets(kvs, 0));

    kvstoreRelease(kvs);
}

/* Sum of the buckets of every hashtable that is currently in the kvstore. */
static unsigned long sumHashtableBuckets(kvstore *kvs) {
    unsigned long buckets = 0;
    for (int didx = 0; didx < kvstoreNumHashtables(kvs); didx++) {
        if (kvstoreGetHashtable(kvs, didx)) buckets += kvstoreHashtableBuckets(kvs, didx);
    }
    return buckets;
}

TEST_F(KvstoreTest, kvstoreDetachHashtable) {
    int flags[] = {0, KVSTORE_ALLOCATE_HASHTABLES_ON_DEMAND | KVSTORE_FREE_EMPTY_HASHTABLES};

    for (int f = 0; f < 2; f++) {
        /* 4 hashtables. */
        kvstore *kvs = kvstoreCreate(&KvstoreHashtableTestType, 2, flags[f]);
        bool on_demand = flags[f] & KVSTORE_ALLOCATE_HASHTABLES_ON_DEMAND;

        for (int i = 0; i < 16; i++) ASSERT_TRUE(kvstoreHashtableAdd(kvs, 0, stringFromInt(i)));
        for (int i = 0; i < 8; i++) ASSERT_TRUE(kvstoreHashtableAdd(kvs, 1, stringFromInt(i)));
        ASSERT_EQ(kvstoreSize(kvs), 24u);
        ASSERT_EQ(kvstoreNumNonEmptyHashtables(kvs), 2);
        int allocated_before = kvstoreNumAllocatedHashtables(kvs);

        /* Nothing to detach: out of range, or (on demand) a table that was never created. */
        ASSERT_EQ(kvstoreDetachHashtable(kvs, -1), nullptr);
        ASSERT_EQ(kvstoreDetachHashtable(kvs, 4), nullptr);
        if (on_demand) {
            ASSERT_EQ(kvstoreDetachHashtable(kvs, 3), nullptr);
        }

        hashtable *detached = kvstoreDetachHashtable(kvs, 0);
        ASSERT_NE(detached, nullptr);

        /* The detached table still owns its entries. */
        ASSERT_EQ(hashtableSize(detached), 16u);

        /* The kvstore no longer accounts for it. */
        ASSERT_EQ(kvstoreSize(kvs), 8u);
        ASSERT_EQ(kvstoreHashtableSize(kvs, 0), 0u);
        ASSERT_EQ(kvstoreNumNonEmptyHashtables(kvs), 1);
        ASSERT_EQ(kvstoreGetFirstNonEmptyHashtableIndex(kvs), 1);
        ASSERT_EQ(kvstoreBuckets(kvs), sumHashtableBuckets(kvs));
        /* The key index only knows about the 8 keys of table 1. */
        ASSERT_EQ(kvstoreFindHashtableIndexByKeyIndex(kvs, 1), 1);
        ASSERT_EQ(kvstoreFindHashtableIndexByKeyIndex(kvs, 8), 1);

        /* Its place is taken by a fresh table, or left empty when tables are
         * created on demand. */
        if (on_demand) {
            ASSERT_EQ(kvstoreGetHashtable(kvs, 0), nullptr);
            ASSERT_EQ(kvstoreNumAllocatedHashtables(kvs), allocated_before - 1);
        } else {
            ASSERT_NE(kvstoreGetHashtable(kvs, 0), nullptr);
            ASSERT_NE(kvstoreGetHashtable(kvs, 0), detached);
            ASSERT_EQ(kvstoreNumAllocatedHashtables(kvs), allocated_before);
        }

        /* New entries for that index go to the kvstore, not to the detached table. */
        ASSERT_TRUE(kvstoreHashtableAdd(kvs, 0, stringFromInt(100)));
        ASSERT_EQ(kvstoreHashtableSize(kvs, 0), 1u);
        ASSERT_EQ(kvstoreSize(kvs), 9u);
        ASSERT_EQ(kvstoreNumNonEmptyHashtables(kvs), 2);
        ASSERT_EQ(hashtableSize(detached), 16u);
        ASSERT_EQ(kvstoreBuckets(kvs), sumHashtableBuckets(kvs));

        /* Releasing the detached table must not touch the kvstore. */
        size_t lut_before = kvstoreOverheadHashtableLut(kvs);
        hashtableRelease(detached);
        ASSERT_EQ(kvstoreSize(kvs), 9u);
        ASSERT_EQ(kvstoreBuckets(kvs), sumHashtableBuckets(kvs));
        ASSERT_EQ(kvstoreOverheadHashtableLut(kvs), lut_before);

        kvstoreRelease(kvs);
    }
}

TEST_F(KvstoreTest, kvstoreDetachHashtableWhileRehashing) {
    monotonicInit(); /* kvstoreIncrementallyRehash() needs the monotonic clock. */
    kvstore *kvs = kvstoreCreate(&KvstoreHashtableTestType, 2, KVSTORE_ALLOCATE_HASHTABLES_ON_DEMAND);

    /* A second table that stays in the kvstore. Let it finish its own rehash
     * first, so that the only rehash in progress below is the one of table 0. */
    for (int i = 0; i < 8; i++) ASSERT_TRUE(kvstoreHashtableAdd(kvs, 1, stringFromInt(i)));
    for (int i = 0; i < 1000 && kvstoreHashtableRehashingCount(kvs) > 0; i++) kvstoreIncrementallyRehash(kvs, 1000);
    ASSERT_EQ(kvstoreHashtableRehashingCount(kvs), 0u);

    /* Add to table 0 until it is in the middle of a rehash. */
    int added = 0;
    while (kvstoreHashtableRehashingCount(kvs) == 0 && added < 100000) {
        ASSERT_TRUE(kvstoreHashtableAdd(kvs, 0, stringFromInt(added)));
        added++;
    }
    ASSERT_EQ(kvstoreHashtableRehashingCount(kvs), 1u);
    ASSERT_TRUE(hashtableIsRehashing(kvstoreGetHashtable(kvs, 0)));
    ASSERT_GT(kvstoreOverheadHashtableRehashing(kvs), 0u);
    ASSERT_EQ(kvstoreSize(kvs), (unsigned long long)added + 8);

    hashtable *detached = kvstoreDetachHashtable(kvs, 0);
    ASSERT_NE(detached, nullptr);
    ASSERT_EQ(hashtableSize(detached), (size_t)added);

    /* The kvstore forgot about the table and about its rehash. */
    ASSERT_EQ(kvstoreSize(kvs), 8u);
    ASSERT_EQ(kvstoreNumNonEmptyHashtables(kvs), 1);
    ASSERT_EQ(kvstoreHashtableRehashingCount(kvs), 0u);
    ASSERT_EQ(kvstoreOverheadHashtableRehashing(kvs), 0u);
    ASSERT_EQ(kvstoreBuckets(kvs), sumHashtableBuckets(kvs));

    /* Rehashing the kvstore must not reach the detached table. */
    kvstoreIncrementallyRehash(kvs, 1000);
    ASSERT_EQ(hashtableSize(detached), (size_t)added);

    /* Releasing the detached table, still mid-rehash, must not touch the kvstore. */
    hashtableRelease(detached);
    ASSERT_EQ(kvstoreSize(kvs), 8u);
    ASSERT_EQ(kvstoreHashtableRehashingCount(kvs), 0u);
    ASSERT_EQ(kvstoreOverheadHashtableRehashing(kvs), 0u);
    ASSERT_EQ(kvstoreBuckets(kvs), sumHashtableBuckets(kvs));

    kvstoreRelease(kvs);
}

TEST_F(KvstoreTest, kvstoreDetachImportingHashtable) {
    kvstore *kvs = kvstoreCreate(&KvstoreHashtableTestType, 2, KVSTORE_ALLOCATE_HASHTABLES_ON_DEMAND);

    /* Table 1 is importing: its keys are counted apart until the import is done. */
    kvstoreSetIsImporting(kvs, 1, 1);
    for (int i = 0; i < 5; i++) ASSERT_TRUE(kvstoreHashtableAdd(kvs, 0, stringFromInt(i)));
    for (int i = 0; i < 10; i++) ASSERT_TRUE(kvstoreHashtableAdd(kvs, 1, stringFromInt(i)));
    ASSERT_EQ(kvstoreSize(kvs), 5u);
    ASSERT_EQ(kvstoreImportingSize(kvs), 10u);
    ASSERT_EQ(kvstoreNumNonEmptyHashtables(kvs), 1);

    hashtable *detached = kvstoreDetachHashtable(kvs, 1);
    ASSERT_NE(detached, nullptr);
    ASSERT_EQ(hashtableSize(detached), 10u);

    /* Only the importing count changes. */
    ASSERT_EQ(kvstoreImportingSize(kvs), 0u);
    ASSERT_EQ(kvstoreSize(kvs), 5u);
    ASSERT_EQ(kvstoreNumNonEmptyHashtables(kvs), 1);
    ASSERT_EQ(kvstoreBuckets(kvs), sumHashtableBuckets(kvs));
    hashtableRelease(detached);

    /* The index is still marked as importing, so new keys are counted apart
     * and are accounted for normally once the import is done. */
    for (int i = 0; i < 3; i++) ASSERT_TRUE(kvstoreHashtableAdd(kvs, 1, stringFromInt(i)));
    ASSERT_EQ(kvstoreImportingSize(kvs), 3u);
    ASSERT_EQ(kvstoreSize(kvs), 5u);
    kvstoreSetIsImporting(kvs, 1, 0);
    ASSERT_EQ(kvstoreImportingSize(kvs), 0u);
    ASSERT_EQ(kvstoreSize(kvs), 8u);
    ASSERT_EQ(kvstoreNumNonEmptyHashtables(kvs), 2);

    kvstoreRelease(kvs);
}
