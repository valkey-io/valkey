/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

#include <cstdint>
#include <cstdio>
#include <pthread.h>

extern "C" {
#include "zmalloc.h"
}

class ZmallocTest : public ::testing::Test {};

TEST_F(ZmallocTest, TestZmallocAllocReallocCallocAndFree) {
    size_t used_memory_before = zmalloc_used_memory();
    void *ptr, *ptr2;

    ptr = zmalloc(123);
    printf("Allocated 123 bytes; used: %lld\n",
           (long long)zmalloc_used_memory() - used_memory_before);

    ptr = zrealloc(ptr, 456);
    printf("Reallocated to 456 bytes; used: %lld\n",
           (long long)zmalloc_used_memory() - used_memory_before);

    ptr2 = zcalloc(123);
    printf("Callocated 123 bytes; used: %lld\n",
           (long long)zmalloc_used_memory() - used_memory_before);

    zfree(ptr);
    zfree(ptr2);
    printf("Freed pointers; used: %lld\n",
           (long long)zmalloc_used_memory() - used_memory_before);

    ASSERT_EQ(zmalloc_used_memory(), used_memory_before);
}

TEST_F(ZmallocTest, TestZmallocAllocZeroByteAndFree) {
    size_t used_memory_before = zmalloc_used_memory();
    void *ptr;

    ptr = zmalloc(0);
    printf("Allocated 0 bytes; used: %zu\n", zmalloc_used_memory());
    zfree(ptr);

    ASSERT_EQ(zmalloc_used_memory(), used_memory_before);
}

TEST_F(ZmallocTest, TestZmallocCacheAlignedAllocAndFree) {
    size_t used_memory_before = zmalloc_used_memory();
    void *ptr = zmalloc_cache_aligned(123);
    uintptr_t alignment;
    size_t usable_size;

    ASSERT_NE(ptr, nullptr);
    alignment = (uintptr_t)ptr % CACHE_LINE_SIZE;
    usable_size = zmalloc_usable_size(ptr);

    zfree(ptr);

    ASSERT_EQ(alignment, 0u);
    ASSERT_GE(usable_size, 123u);
    ASSERT_EQ(zmalloc_used_memory(), used_memory_before);
}

TEST_F(ZmallocTest, TestZmallocExternalUsedMemory) {
    size_t used_memory_before = zmalloc_used_memory();
    size_t external_memory_before = zmalloc_used_external_memory();

    ASSERT_EQ(zmalloc_increase_used_memory_external(123), 0);
    ASSERT_EQ(zmalloc_used_external_memory(), external_memory_before + 123);
    ASSERT_EQ(zmalloc_used_memory(), used_memory_before + 123);

    ASSERT_EQ(zmalloc_decrease_used_memory_external(123), 0);
    ASSERT_EQ(zmalloc_used_external_memory(), external_memory_before);
    ASSERT_EQ(zmalloc_used_memory(), used_memory_before);
}

TEST_F(ZmallocTest, TestZmallocExternalUsedMemoryBounds) {
    size_t external_memory_before = zmalloc_used_external_memory();

    ASSERT_EQ(zmalloc_decrease_used_memory_external(external_memory_before + 1), -1);
    if (external_memory_before == 0) {
        ASSERT_EQ(zmalloc_increase_used_memory_external(1), 0);
        ASSERT_EQ(zmalloc_increase_used_memory_external(SIZE_MAX), -1);
        ASSERT_EQ(zmalloc_decrease_used_memory_external(1), 0);
    } else {
        ASSERT_EQ(zmalloc_increase_used_memory_external(SIZE_MAX - external_memory_before + 1), -1);
    }
    ASSERT_EQ(zmalloc_used_external_memory(), external_memory_before);
}

static void *allocInThread(void *arg) {
    *(void **)arg = zmalloc(1024 * 1024);
    return NULL;
}

static void *freeInThread(void *arg) {
    zfree(*(void **)arg);
    return NULL;
}

static void *checkInThread(void *arg) {
    /* This thread has no snapshot. */
    *(int *)arg = zmalloc_estimated_memory_within(SIZE_MAX);
    return NULL;
}

static void runInThread(void *(*fn)(void *), void *arg) {
    pthread_t thread;
    ASSERT_EQ(pthread_create(&thread, NULL, fn, arg), 0);
    ASSERT_EQ(pthread_join(thread, NULL), 0);
}

TEST_F(ZmallocTest, TestZmallocEstimatedMemoryWithin) {
    void *ptr;
    void *base = zmalloc(4096); /* So that the used memory isn't zero. */
    int within = -1;

    size_t used = zmalloc_refresh_snapshot();
    ASSERT_EQ(used, zmalloc_used_memory());
    ASSERT_EQ(zmalloc_estimated_memory_within(used), 1);
    ASSERT_EQ(zmalloc_estimated_memory_within(used - 1), 0);
    runInThread(checkInThread, &within);
    ASSERT_EQ(within, 0);

    /* Allocations by this thread and external memory are seen at once. */
    ptr = zmalloc(1024 * 1024);
    ASSERT_EQ(zmalloc_estimated_memory_within(used), 0);
    ASSERT_EQ(zmalloc_estimated_memory_within(zmalloc_used_memory()), 1);
    zfree(ptr);
    ASSERT_EQ(zmalloc_increase_used_memory_external(1), 0);
    ASSERT_EQ(zmalloc_estimated_memory_within(used), 0);
    ASSERT_EQ(zmalloc_decrease_used_memory_external(1), 0);
    ASSERT_EQ(zmalloc_estimated_memory_within(used), 1);

    /* Allocations by other threads are seen after a refresh at the latest. They're seen at once
     * if the thread has no counter of its own, so don't check the result before the refresh. */
    runInThread(allocInThread, &ptr);
    zmalloc_refresh_snapshot();
    ASSERT_EQ(zmalloc_estimated_memory_within(used), 0);

    /* So are frees. */
    runInThread(freeInThread, &ptr);
    zmalloc_refresh_snapshot();
    ASSERT_EQ(zmalloc_estimated_memory_within(used), 1);

    /* Free more than what was used at the time of the snapshot. The sum wraps
     * around, which must not look like a low memory usage. */
    size_t count = used / (1024 * 1024) + 1;
    void **ptrs = (void **)zmalloc(count * sizeof(void *));
    zmalloc_refresh_snapshot();
    for (size_t i = 0; i < count; i++) runInThread(allocInThread, &ptrs[i]);
    for (size_t i = 0; i < count; i++) zfree(ptrs[i]);
    ASSERT_EQ(zmalloc_estimated_memory_within(zmalloc_used_memory() - 1), 0);
    zmalloc_refresh_snapshot();
    ASSERT_EQ(zmalloc_estimated_memory_within(zmalloc_used_memory()), 1);
    zfree(ptrs);
    ASSERT_EQ(zmalloc_used_memory(), used);
    zfree(base);
}
