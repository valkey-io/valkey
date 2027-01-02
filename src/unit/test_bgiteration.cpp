/*
 * Copyright Valkey Contributors.
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"
#include <stdio.h>
#include <unistd.h>
#include <vector>

using namespace ::testing;

extern "C" {
#include "bgiteration.h"
#include "module.h"
#include "server.h"
#include "stdlib.h"
extern hashtableType commandSetType;
extern dictType keylistDictType;
void bgIteration_feedIterators(void);
void createSharedObjects(void);
void hashtableDump(hashtable *ht);
void bgIteration_unitTestDisableCloning(void);
void bgIteration_unitTestEnableCloning(int item_bytes, int pool_bytes);
size_t bgIteration_unitTestEarlyEntryCount(bgIterator *it);
static size_t mockHashtableScan(hashtable *ht, size_t cursor, hashtableScanFunction fn, void *privdata);
size_t objectComputeSize(robj *key, robj *o, size_t sample_size, int dbid);
}


// The private data is a pointer to arbitrary data.  This value is used just to
//  test that the correct value is passed through.
#define PRIVDATA reinterpret_cast<void *>(12345)

typedef int64_t bgIterationEntryMetadata; // opaque 8 bytes
static_assert(sizeof(bgIterationEntryMetadata) == BGITERATION_ENTRY_METADATA_SIZE);

// A bgIteration cleanup function used for testing.
static int cleanupCount;
static bool cleanupTerminated;
static void iteratorCleanupFn(bool terminated, void *privdata) {
    EXPECT_EQ(privdata, PRIVDATA);
    cleanupCount++;
    cleanupTerminated = terminated;
}

// A bgIteration repldone function used for testing.
static int replDoneConfirmed;
static bool iteratorRepldoneFn(void *privdata) {
    EXPECT_EQ(privdata, PRIVDATA);
    replDoneConfirmed++;
    return true;
}

// A more complicated repldone function that can delay the replcation done condition.
static int replDoneRejected;
static bool iteratorRepldoneFnNotBeingReadyInitially(void *privdata) {
    EXPECT_EQ(privdata, PRIVDATA);
    // This is to test the behavior when Repl Done function is not ready to be executed.
    if (replDoneRejected == 0) {
        replDoneRejected++;
        return false;
    }
    replDoneConfirmed++;
    return true;
}


/* This mock for hashtableScan will return the items in lexical order.  It assumes that the entries
 * are robjs containing an sds string for the key.  The key is expected to begin with a capital
 * letter [A-Z].  The caller passes 0 as the cursor to start the iteration.  The returned cursor
 * value will indicate the prior letter returned (1=A, ...).  After entries starting with 'Z' have
 * been returned, the cursor of 0 will indicate that the scan is complete.  Note that all entries
 * starting with the same letter will be returned in a single call. */
static size_t mockHashtableScan(hashtable *ht, size_t cursor, hashtableScanFunction fn, void *privdata) {
    // Just in case, if it's not one of our hashtables, use the unmocked function
    bool our_ht = (server.db[0]->keys && ht == kvstoreGetHashtable(server.db[0]->keys, 0)) ||
                  (server.db[1]->keys && ht == kvstoreGetHashtable(server.db[1]->keys, 0));
    if (!our_ht) return __real_hashtableScan(ht, cursor, fn, privdata);

    // Collect all entries from the hashtable
    std::vector<dbEntry *> entries;
    hashtableIterator *iter = hashtableCreateIterator(ht, 0);
    dbEntry *entry;
    while (hashtableNext(iter, (void **)&entry)) {
        char first = objectGetKey(entry)[0];
        assert(first >= 'A' && first <= 'Z');
        entries.push_back(entry);
    }
    hashtableReleaseIterator(iter);

    // Sort by key lexicographically
    std::sort(entries.begin(), entries.end(), [](dbEntry *a, dbEntry *b) {
        return strcmp(objectGetKey(a), objectGetKey(b)) < 0;
    });

    // cursor 0 means start at 'A', otherwise start after the cursor letter
    char startLetter = (char)('A' + cursor);

    // Find the first letter to emit
    char emitLetter = 0;
    for (dbEntry *e : entries) {
        char first = objectGetKey(e)[0];
        if (first >= startLetter) {
            emitLetter = first;
            break;
        }
    }

    if (emitLetter == 0) return 0;

    // Call fn for all entries starting with emitLetter
    for (dbEntry *e : entries) {
        char first = objectGetKey(e)[0];
        if (first == emitLetter) fn(privdata, (void *)e);
    }

    size_t nextCursor = (size_t)(emitLetter - 'A' + 1);
    return (nextCursor > 25) ? 0 : nextCursor;
}


static bool mockHashtableScanHasPassedKey(hashtable *ht, const void *key, size_t cursor) {
    // If it's one of our tables, use the mock logic
    bool itsOurs = false;
    if (server.db[0]->keys && ht == kvstoreGetHashtable(server.db[0]->keys, 0)) itsOurs = true;
    if (server.db[1]->keys && ht == kvstoreGetHashtable(server.db[1]->keys, 0)) itsOurs = true;

    // Mock logic uses a lexicographic cursor
    if (itsOurs) return ((const char *)key)[0] < (char)('A' + cursor);

    // Otherwise, use the real logic for other hashtables
    return __real_hashtableScanHasPassedKey(ht, key, cursor);
}


static const char *logfile = "";

/* Most of the bgIteration unit tests are based on a CMD instance with 2 DBs.  There are 8 keys in
 * each DB.  The hashtableScan function is mocked to return the keys in a predictable order.
 *
 * There are a number of helper functions to simulate certain key modification actions within our
 * test configuration.  Note that this is isolated from the actual call to processCommand.
 *
 * Because most of bgIteration is based on an ordered processing of keys, it doesn't matter if we
 * are simulating CMD or CME, full scan, or slot-based.  The majority of tests are independent of
 * these concerns.
 *
 * However, there are some tests which are are unique to these configurations and use a specialized
 * derived class to handle the differences.  We do not want to duplicate all of the tests for
 * the different configurations, but we do want to ensure that each configuration works properly.
 *   - bgIterationTestCluster - handles tests unique to full scan in cluster mode
 *   - bgIterationTestClusterSlots - handles tests unique to cluster slot-based iteration */
class BgIterationTest : public ::testing::Test {
  protected:
    static const int DB_COUNT = 2;
    static const int ITEMS_PER_DB = 8;

  private:
    /* With the mock hashtableScan, we get keys in a predictable order.  DB0 works with buckets
     * containing groups of keys (which hashtableScan returns in a single call).  DB1 returns
     * each key individually, as more separate buckets.  Convention (for test readability) is
     * that keys beginning [A-M] would be in DB0 and keys beginning [N-Z] in DB1.  Letters are
     * intentionally skipped to allow for possible insertions. */
    const char *keys[DB_COUNT][ITEMS_PER_DB] = {{"B0", "B1", "B2", "E0", "E1", "H0", "H1", "H2"},
                                                {"N0", "O0", "Q0", "R0", "T0", "U0", "W0", "Y0"}};

  protected:
    static const int TOTAL_ITEMS = DB_COUNT * ITEMS_PER_DB;
    static const int LAST_ITEM = TOTAL_ITEMS - 1;

    MockValkey mock;
    RealValkey real;
    client *c = nullptr;        // for general use in the tests (with common cleanup)
    robj **orig_argv = nullptr; // Used when simulating multi
    int orig_argc = 0;          // Used when simulating multi


    struct serverCommand dummy_cmd = {0};

    // Helper functions for accessing the keys.  We can access by db(0..1) and seq(0..7)
    //  or by item number (0..15).
    // NOTE: These virtual functions can be overridden in subclasses which may have different item layout.
    virtual const char *getKeyAtDbSeq(int db, int seq) {
        assert(db < DB_COUNT);
        assert(seq < ITEMS_PER_DB);
        return keys[db][seq];
    }

    virtual int getDbFromItemNum(int itemNum) {
        assert(itemNum < DB_COUNT * ITEMS_PER_DB);
        return itemNum / ITEMS_PER_DB;
    }

    virtual int getSeqFromItemNum(int itemNum) {
        assert(itemNum < DB_COUNT * ITEMS_PER_DB);
        return itemNum % ITEMS_PER_DB;
    }

    const char *keyStr(int itemNum) {
        return getKeyAtDbSeq(getDbFromItemNum(itemNum), getSeqFromItemNum(itemNum));
    }

    int itemNumFromKey(const char *key) {
        for (int itemNum = 0; itemNum < DB_COUNT * ITEMS_PER_DB; itemNum++) {
            if (strcmp(key, keyStr(itemNum)) == 0) return itemNum;
        }
        return -1;
    }


    // Do some general initialization before starting the suite.  Normally, the tests are run in
    //  isolation - and this isn't much different than SetUp().  But if running the
    //  entire test suite together (just manually running the test executable), this gets called
    //  only once.
    static void SetUpTestSuite() {
        monotonicInit();

        bzero(&server, sizeof(server));
        server.hz = 100;
        server.logfile = const_cast<char *>(logfile);
        createSharedObjects();

        moduleInitModulesSystem();

        server.commands = hashtableCreate(&commandSetType);
        server.orig_commands = hashtableCreate(&commandSetType);
        populateCommandTable();
    }


    static void TearDownTestSuite() {
        hashtableRelease(server.commands);
        hashtableRelease(server.orig_commands);
    }


    void initializeServerDb(int dbid, int slot_count_bits = 0) {
        server.db[dbid] = static_cast<serverDb *>(zcalloc(sizeof(serverDb)));
        server.db[dbid]->id = dbid;
        server.db[dbid]->keys = kvstoreCreate(&kvstoreKeysHashtableType, slot_count_bits, 0);
        server.db[dbid]->expires = kvstoreCreate(&kvstoreExpiresHashtableType, slot_count_bits, 0);
        server.db[dbid]->watched_keys = dictCreate(&keylistDictType);
    }


    robj *createStringObjectFromCString(const char *s) {
        return createStringObject(s, strlen(s));
    }


    void addKeyToDb(int dbid, const char *key, const char *val) {
        robj *key_obj = createStringObjectFromCString(key);
        robj *val_obj = createStringObjectFromCString(val);
        dbAdd(server.db[dbid], key_obj, &val_obj);
        decrRefCount(key_obj);
    }


    virtual void setupDatabase() {
        /* For these unit tests, a standard database is constructed.  But we will use our own
         * mocked scan function to ensure a consistent iteration order */

        server.dbnum = DB_COUNT;
        server.cluster_enabled = false;
        server.db = static_cast<serverDb **>(zcalloc(sizeof(serverDb *) * server.dbnum));

        for (int dbid = 0; dbid < server.dbnum; dbid++) {
            initializeServerDb(dbid);
            for (int keynum = 0; keynum < ITEMS_PER_DB; keynum++) {
                addKeyToDb(dbid, keys[dbid][keynum], keys[dbid][keynum]);
            }
        }

        EXPECT_CALL(mock, hashtableScan(_, _, _, _))
            .WillRepeatedly(Invoke(mockHashtableScan));
        EXPECT_CALL(mock, hashtableScanHasPassedKey(_, _, _))
            .WillRepeatedly(Invoke(mockHashtableScanHasPassedKey));

        if (0) debugPrintBucketInfo();
    }


    void SetUp() override {
        server.main_thread_id = pthread_self();
        server.forkless_infrastructure_enabled = 1;
        objectSetMetadataSize(BGITERATION_ENTRY_METADATA_SIZE);

        bgIteration_unitTestDisableCloning();

        setupDatabase();

        EXPECT_CALL(mock, aeCreateTimeEvent(_, _, _, _, _)).WillRepeatedly(Return(0));
        bgIteration_init();

        cleanupCount = 0;
        replDoneConfirmed = 0;
        replDoneRejected = 0;

        // By default, do nothing for these
        EXPECT_CALL(mock, blockClientInUseOnKeys(_, _, _)).WillRepeatedly(Return());
        EXPECT_CALL(mock, unblockClientsInUseOnKey(_)).WillRepeatedly(Return());

        // By default, expect no permission issues
        EXPECT_CALL(mock, ACLCheckAllUserCommandPerm(_, _, _, _, _, _))
            .WillRepeatedly(Return(ACL_OK));
    }


    void TearDown() override {
        bgIteration_feedIterators(); // process returning stuff before deleting DB
        bgIteration_feedIterators(); // in case an iterator was closed there might be more
        for (int i = 0; i < server.dbnum; i++) {
            if (server.db[i]->keys) kvstoreRelease(server.db[i]->keys);
            if (server.db[i]->expires) kvstoreRelease(server.db[i]->expires);
            dictRelease(server.db[i]->watched_keys);
            zfree(server.db[i]);
        }
        zfree(server.db);

        if (c != NULL) freeTestClient(c);
        EXPECT_EQ(server.in_call, 0); // make sure tests are handling this properly
    }


    // Deletes an item from the DB (often at the start of a test) - but does NOT notify
    //  bgIteration.  bgIteration_keyDelete() should be explicitly called where needed.
    void simpleDelItem(int itemNum) {
        int db = getDbFromItemNum(itemNum);

        sds delKey = sdsnew(keyStr(itemNum));
        int rc = kvstoreHashtableDelete(server.db[db]->keys, 0, delKey);
        ASSERT_EQ(rc, 1);
        sdsfree(delKey);
    }


    // Find the actual dbEntry object by itemNum
    dbEntry *getItem(int itemNum) {
        int db = getDbFromItemNum(itemNum);
        sds key = sdsnew(keyStr(itemNum));
        dbEntry *de = dbFind(server.db[db], key);
        sdsfree(key);
        return de;
    }


    // The test expects that the next item read will be BGITERATOR_ITEM_COMPLETE
    void expectReadComplete(bgIterator *iter) {
        bgIteration_feedIterators();
        bgIteratorItem *item = bgIteratorRead(iter);
        EXPECT_EQ(item->type, BGITERATOR_ITEM_COMPLETE);
        bgIteratorClose(iter);

        int oldCleanupCount = cleanupCount;
        bgIteration_feedIterators();
        EXPECT_EQ(cleanupCount, oldCleanupCount + 1);
    }


    // The test is cleaning up and isn't validating the remaining cleanup
    void expectAnythingCleanup(bgIterator *iter) {
        while (true) {
            bgIteration_feedIterators();
            bgIteratorItem *item = bgIteratorRead(iter);
            if ((item->type == BGITERATOR_ITEM_COMPLETE ||
                 item->type == BGITERATOR_ITEM_TERMINATED)) {
                bgIteratorClose(iter);
                break;
            }
        }
        bgIteration_feedIterators(); // Recognize the closed iterator
        EXPECT_EQ(cleanupCount, 1);
    }


    void expectDictEntryMetadataMatch(dbEntry *de1, dbEntry *de2) {
        bgIterationEntryMetadata *dm1 = static_cast<bgIterationEntryMetadata *>(objectGetMetadata(de1));
        bgIterationEntryMetadata *dm2 = static_cast<bgIterationEntryMetadata *>(objectGetMetadata(de2));

        EXPECT_NE(dm1, nullptr);
        EXPECT_NE(dm2, nullptr);
        EXPECT_EQ(*dm1, *dm2);
    }


    // Useful when debugging new tests.  It reads/prints all remaining items then crashes.
    void cleanupIteratorDebugPrint(bgIterator *iter) {
        bool done = false;
        printf("[DEBUG] Printing bgIterator '%s' items:\n", bgIteratorName(iter));
        while (!done) {
            bgIteration_feedIterators();
            bgIteratorItem *item = bgIteratorRead(iter);
            switch (item->type) {
            case BGITERATOR_ITEM_DBENTRY: {
                auto obj = item->u.dbe.de;
                const char *keyStr = objectGetKey(obj);
                printf("Entry: %s -> %s [itemNum: %i]\n",
                       keyStr,
                       static_cast<char *>(objectGetVal(obj)),
                       itemNumFromKey(keyStr));
                break;
            }
            case BGITERATOR_ITEM_REPLICATION:
                printf("Repl: DB=%d : ", item->dbid);
                for (int i = 0; i < item->u.repl.argc; i++)
                    printf("%s ", static_cast<char *>(objectGetVal(item->u.repl.argv[i])));
                printf("\n");
                break;
            case BGITERATOR_ITEM_COMPLETE:
            case BGITERATOR_ITEM_TERMINATED:
                bgIteratorClose(iter);
                done = true;
                break;
            default:
                printf("unhandled: %d\n", item->type);
            }
        }
        bgIteration_feedIterators(); // Recognize the closed iterator
        ASSERT_TRUE(false);          // Halt the test here
    }


    // Make a copy of the metadata
    void *cloneMetadata(dbEntry *de) {
        int size = objectGetMetadataSize(de);
        void *metadata = zmalloc(size);
        memcpy(metadata, objectGetMetadata(de), size);
        return metadata;
    }


    // Compare a previous metadata copy to an existing entry
    void compareAndFreeClonedMetadata(dbEntry *de, void *metadata) {
        EXPECT_EQ(memcmp(objectGetMetadata(de), metadata, objectGetMetadataSize(de)), 0);
        zfree(metadata);
    }


    // The test expects the next item will be a specific key
    //  The item value is verified against the default unless provided as a parameter.
    void expectReadKey(bgIterator *iter, int itemNum, const char *value = nullptr) {
        int db = getDbFromItemNum(itemNum);

        bgIteration_feedIterators();
        bgIteratorItem *item = bgIteratorRead(iter);
        bgIteration_feedIterators();

        ASSERT_EQ(item->type, BGITERATOR_ITEM_DBENTRY);
        EXPECT_EQ(item->dbid, db);
        EXPECT_FALSE(item->u.dbe.is_cloned);
        EXPECT_STREQ(objectGetKey(item->u.dbe.de), keyStr(itemNum));
        if (value) {
            EXPECT_THAT(item->u.dbe.de, robjEqualsStr(value));
        } else {
            EXPECT_THAT(item->u.dbe.de, robjEqualsStr(keyStr(itemNum)));
        }
    }


    // The test expects the next item will be a specific key amd that the item is cloned.
    //  Metadata is tested (to make sure the clone includes the proper metadata).
    //  The item value is verified against the default unless provided as a parameter.
    void expectReadClonedKey(bgIterator *iter, int itemNum, void *metadata, const char *value = nullptr) {
        int db = getDbFromItemNum(itemNum);

        bgIteration_feedIterators();
        bgIteratorItem *item = bgIteratorRead(iter);
        bgIteration_feedIterators();

        ASSERT_EQ(item->type, BGITERATOR_ITEM_DBENTRY);
        EXPECT_EQ(item->dbid, db);
        EXPECT_TRUE(item->u.dbe.is_cloned);
        compareAndFreeClonedMetadata(item->u.dbe.de, metadata);
        EXPECT_STREQ(objectGetKey(item->u.dbe.de), keyStr(itemNum));
        if (value) {
            EXPECT_THAT(item->u.dbe.de, robjEqualsStr(value));
        } else {
            EXPECT_THAT(item->u.dbe.de, robjEqualsStr(keyStr(itemNum)));
        }
    }


    // Test expects the next key, but specified by key name, not itemNum.
    void expectReadDbKeyValue(bgIterator *iter, int db, const char *key, const char *value) {
        bgIteration_feedIterators();
        bgIteratorItem *item = bgIteratorRead(iter);
        bgIteration_feedIterators();

        ASSERT_EQ(item->type, BGITERATOR_ITEM_DBENTRY);
        EXPECT_EQ(item->dbid, db);
        EXPECT_STREQ(objectGetKey(item->u.dbe.de), key);
        EXPECT_THAT(item->u.dbe.de, robjEqualsStr(value));
    }


    // Test expect to read a sequence of key items
    void expectReadKeySequence(bgIterator *iter, int startItem, int endItem) {
        for (int i = startItem; i <= endItem; i++) expectReadKey(iter, i);
    }


    // Just like expectReadKey, but also tests that a previous item is becoming unblocked.
    void expectReadKeyWithUnblock(bgIterator *iter, int itemNum, int unblockItem, const char *value = nullptr) {
        bool blocked = true;
        EXPECT_CALL(mock, unblockClientsInUseOnKey(robjEqualsStr(keyStr(unblockItem))))
            .WillOnce(Assign(&blocked, false));
        expectReadKey(iter, itemNum, value);
        EXPECT_FALSE(blocked);
    }


    // Test expects to read a replication item matching the command help by client 'c'
    void expectReadReplication(bgIterator *iter, client *c) {
        bgIteration_feedIterators();
        bgIteratorItem *item = bgIteratorRead(iter);
        bgIteration_feedIterators();

        ASSERT_EQ(item->type, BGITERATOR_ITEM_REPLICATION);
        EXPECT_EQ(item->dbid, c->db->id);
        EXPECT_EQ(item->u.repl.cmd, c->cmd);
        EXPECT_EQ(item->u.repl.argc, c->argc);
        for (int i = 0; i < c->argc; i++) {
            EXPECT_STREQ(static_cast<char *>(objectGetVal(item->u.repl.argv[i])),
                         static_cast<char *>(objectGetVal(c->argv[i])));
        }
    }


    // Test expects a SET replication item whose EX/PX option at optionIndex was rewritten to the
    // primary's absolute PXAT deadline.  The original command arguments must remain untouched.
    void expectReadSetReplicationWithDeadline(bgIterator *iter,
                                              client *c,
                                              int optionIndex,
                                              long long expectedDeadline) {
        bgIteration_feedIterators();
        bgIteratorItem *item = bgIteratorRead(iter);
        bgIteration_feedIterators();

        ASSERT_EQ(item->type, BGITERATOR_ITEM_REPLICATION);
        EXPECT_EQ(item->dbid, c->db->id);
        EXPECT_EQ(item->u.repl.cmd, c->cmd);
        ASSERT_EQ(item->u.repl.argc, c->argc);
        for (int i = 0; i < c->argc; i++) {
            if (i == optionIndex) {
                EXPECT_THAT(item->u.repl.argv[i], robjEqualsStr("PXAT"));
            } else if (i == optionIndex + 1) {
                long long deadline = 0;
                ASSERT_EQ(getLongLongFromObject(item->u.repl.argv[i], &deadline), C_OK);
                EXPECT_EQ(deadline, expectedDeadline);
            } else {
                EXPECT_STREQ(static_cast<char *>(objectGetVal(item->u.repl.argv[i])),
                             static_cast<char *>(objectGetVal(c->argv[i])));
            }
        }
    }


    // Test expects a normalized SET replication item whose arguments match expectedArgs, with the
    // absolute PXAT deadline at deadlineIndex.  The original command arguments must remain
    // untouched.
    void expectReadSetReplicationNormalizedDeadline(bgIterator *iter,
                                                    client *c,
                                                    const char **expectedArgs,
                                                    int expectedArgc,
                                                    int deadlineIndex,
                                                    long long expectedDeadline) {
        bgIteration_feedIterators();
        bgIteratorItem *item = bgIteratorRead(iter);
        bgIteration_feedIterators();

        ASSERT_EQ(item->type, BGITERATOR_ITEM_REPLICATION);
        EXPECT_EQ(item->dbid, c->db->id);
        EXPECT_EQ(item->u.repl.cmd, c->cmd);
        ASSERT_EQ(item->u.repl.argc, expectedArgc);
        for (int i = 0; i < expectedArgc; i++) {
            if (i == deadlineIndex) {
                long long deadline = 0;
                ASSERT_EQ(getLongLongFromObject(item->u.repl.argv[i], &deadline), C_OK);
                EXPECT_EQ(deadline, expectedDeadline);
            } else {
                EXPECT_STREQ((char *)objectGetVal(item->u.repl.argv[i]), expectedArgs[i]);
            }
        }
    }


    // Test expects a normalized SETEX/PSETEX replication item rewritten to SET with PXAT at
    // argv[3] and the primary's absolute deadline at argv[4].
    void expectReadSetexReplicationWithDeadline(bgIterator *iter,
                                                client *c,
                                                const char *value,
                                                long long expectedDeadline) {
        bgIteration_feedIterators();
        bgIteratorItem *item = bgIteratorRead(iter);
        bgIteration_feedIterators();

        ASSERT_EQ(item->type, BGITERATOR_ITEM_REPLICATION);
        EXPECT_EQ(item->dbid, c->db->id);
        EXPECT_EQ(item->u.repl.cmd, lookupCommandByCString("set"));
        ASSERT_EQ(item->u.repl.argc, 5);
        EXPECT_STREQ((char *)objectGetVal(item->u.repl.argv[0]), "SET");
        EXPECT_STREQ((char *)objectGetVal(item->u.repl.argv[1]),
                     (char *)objectGetVal(c->argv[1]));
        EXPECT_STREQ((char *)objectGetVal(item->u.repl.argv[2]), value);
        EXPECT_STREQ((char *)objectGetVal(item->u.repl.argv[3]), "PXAT");
        long long deadline = 0;
        ASSERT_EQ(getLongLongFromObject(item->u.repl.argv[4], &deadline), C_OK);
        EXPECT_EQ(deadline, expectedDeadline);
    }


    // Test expects a relative EXPIRE/PEXPIRE replication item rewritten to PEXPIREAT with
    // expectedDeadline at argv[2] and preserved trailing options.  The original command arguments
    // must remain untouched.
    void expectReadExpireReplicationWithDeadline(bgIterator *iter,
                                                 client *c,
                                                 long long expectedDeadline,
                                                 int expectedOptionCount,
                                                 const char **expectedOptions) {
        bgIteration_feedIterators();
        bgIteratorItem *item = bgIteratorRead(iter);
        bgIteration_feedIterators();

        ASSERT_EQ(item->type, BGITERATOR_ITEM_REPLICATION);
        EXPECT_EQ(item->dbid, c->db->id);
        EXPECT_EQ(item->u.repl.cmd, c->cmd);
        ASSERT_EQ(item->u.repl.argc, 3 + expectedOptionCount);
        EXPECT_STREQ((char *)objectGetVal(item->u.repl.argv[0]), "PEXPIREAT");
        EXPECT_STREQ((char *)objectGetVal(item->u.repl.argv[1]),
                     (char *)objectGetVal(c->argv[1]));
        long long deadline = 0;
        ASSERT_EQ(getLongLongFromObject(item->u.repl.argv[2], &deadline), C_OK);
        EXPECT_EQ(deadline, expectedDeadline);
        for (int i = 0; i < expectedOptionCount; i++) {
            EXPECT_STREQ((char *)objectGetVal(item->u.repl.argv[3 + i]), expectedOptions[i]);
        }
    }


    // We expect to read a MULTI command which should have been inserted.
    void expectReadMultiReplication(bgIterator *iter) {
        bgIteration_feedIterators();
        bgIteratorItem *item = bgIteratorRead(iter);
        bgIteration_feedIterators();

        ASSERT_EQ(item->type, BGITERATOR_ITEM_REPLICATION);
        EXPECT_EQ(item->u.repl.cmd, lookupCommandByCString("multi"));
    }


    // We expect to read an EXEC command which should have been inserted.
    void expectReadExecReplication(bgIterator *iter) {
        bgIteration_feedIterators();
        bgIteratorItem *item = bgIteratorRead(iter);
        bgIteration_feedIterators();

        ASSERT_EQ(item->type, BGITERATOR_ITEM_REPLICATION);
        EXPECT_EQ(item->u.repl.cmd, lookupCommandByCString("exec"));
    }


    // Expecting that a DEL command should have been replicated.
    void expectReadReplicationDel(bgIterator *iter, int itemNum) {
        int db = getDbFromItemNum(itemNum);

        bgIteration_feedIterators();
        bgIteratorItem *item = bgIteratorRead(iter);
        bgIteration_feedIterators();

        ASSERT_EQ(item->type, BGITERATOR_ITEM_REPLICATION);
        EXPECT_EQ(item->dbid, db);
        EXPECT_EQ(item->u.repl.cmd, lookupCommandByCString("DEL"));
        EXPECT_EQ(item->u.repl.argc, 2);
        EXPECT_THAT(item->u.repl.argv[0], robjEqualsStr("DEL"));
        EXPECT_THAT(item->u.repl.argv[1], robjEqualsStr(keyStr(itemNum)));
    }


    // Expecting that a special SWAPDB item has been inserted.
    void expectReadSwapDB(bgIterator *iter, int db1, int db2) {
        bgIteration_feedIterators();
        bgIteratorItem *item = bgIteratorRead(iter);
        bgIteration_feedIterators();

        ASSERT_EQ(item->type, BGITERATOR_ITEM_SWAPDB);
        EXPECT_EQ(item->dbid, db1);
        EXPECT_EQ(item->u.dbid2, db2);
    }


    // Expecting that a special FLUSHDB item has been inserted.
    void expectReadFlushDB(bgIterator *iter, int db, bool withReplication = false) {
        bgIteration_feedIterators();
        bgIteratorItem *item = bgIteratorRead(iter);
        bgIteration_feedIterators();

        ASSERT_EQ(item->type, BGITERATOR_ITEM_FLUSHDB);
        EXPECT_EQ(item->dbid, db);

        if (withReplication) {
            item = bgIteratorRead(iter);
            bgIteration_feedIterators();
            ASSERT_EQ(item->type, BGITERATOR_ITEM_REPLICATION);
            EXPECT_EQ(item->dbid, db);
            EXPECT_EQ(item->u.repl.cmd, lookupCommandByCString("FLUSHDB"));
            EXPECT_EQ(item->u.repl.argc, 1);
            EXPECT_THAT(item->u.repl.argv[0], robjEqualsStr("flushdb"));
        }
    }


    static void debugPrintBucketInfoCb(void *privdata, void *entry) {
        UNUSED(privdata);
        dbEntry *de = (dbEntry *)entry;
        printf("--- %s\n", objectGetKey(de));
    }

    void debugPrintBucketInfo() {
        printf("*******DEBUG*******\n");
        for (int db = 0; db < server.dbnum; db++) {
            int num_ht = kvstoreNumHashtables(server.db[db]->keys);
            for (int slot = 0; slot < num_ht; slot++) {
                hashtable *ht = kvstoreGetHashtable(server.db[db]->keys, slot);
                if (!ht) continue;

                printf("DB: %d, slot: %d\n", db, slot);
                size_t cursor = 0;
                do {
                    cursor = hashtableScan(ht, cursor, debugPrintBucketInfoCb, NULL);
                    printf("-----------\n");
                } while (cursor != 0);
            }
        }
        ASSERT_TRUE(false);
    }


    // Creates a client with a write command (SET) for the given itemNum
    client *getWriteClient(int itemNum, const char *value) {
        int db = getDbFromItemNum(itemNum);

        client *c = static_cast<client *>(zcalloc(sizeof(client)));

        c->cmd = lookupCommandByCString("set");
        c->db = server.db[db];

        c->argc = 3;
        c->argv = static_cast<robj **>(zcalloc(sizeof(robj *) * c->argc));
        c->argv[0] = createStringObjectFromCString(c->cmd->fullname);
        c->argv[1] = createStringObjectFromCString(keyStr(itemNum));
        c->argv[2] = createStringObjectFromCString(value);

        return c;
    }


    // Create a client with a write command that touches multiple keys
    client *getWriteMultiKeysClient(const char *cmdName,
                                    int dstItemNum,
                                    const std::vector<int> &srcItemsNum) {
        assert(!srcItemsNum.empty());

        const int db = getDbFromItemNum(dstItemNum);
        std::for_each(srcItemsNum.cbegin(), srcItemsNum.cend(), [&db, this](int srcItemNum) {
            assert(db == getDbFromItemNum(srcItemNum));
        });

        client *c = static_cast<client *>(zcalloc(sizeof(client)));

        c->cmd = lookupCommandByCString(cmdName);
        assert(c->cmd != nullptr);
        c->db = server.db[db];

        c->argc = 2 + srcItemsNum.size();
        c->argv = static_cast<robj **>(zcalloc(sizeof(robj *) * c->argc));
        c->argv[0] = createStringObjectFromCString(c->cmd->fullname);
        c->argv[1] = createStringObjectFromCString(keyStr(dstItemNum));
        for (unsigned int i = 0; i < srcItemsNum.size(); i++) {
            c->argv[2 + i] = createStringObjectFromCString(keyStr(srcItemsNum[i]));
        }

        return c;
    }


    client *getWrite2KeysClient(const char *cmdName, int dstItemNum, int srcItemNum) {
        return getWriteMultiKeysClient(cmdName, dstItemNum, {srcItemNum});
    }


    client *getWrite3KeysClient(const char *cmdName, int dstItemNum, int src1ItemNum, int src2ItemNum) {
        return getWriteMultiKeysClient(cmdName, dstItemNum, {src1ItemNum, src2ItemNum});
    }


    // Create a client with a MULTI/EXEC block.
    //  This parses a series of commands separated by ';'
    //  Example: getMultiClient("SET A0 xxx; SELECT 1; SET A1 xxx; SET B1 xxx")
    client *getMultiClient(const char *commands, int dbid = 0) {
        char *commandsCopy = zstrdup(commands); // a mutable copy
        char *commandStr, *commandStrSave;
        char *token, *tokenSave;

        client *c = static_cast<client *>(zcalloc(sizeof(client)));
        c->db = server.db[dbid];
        initClientMultiState(c);
        c->flag.multi = 1;
        c->mstate->cmd_flags |= CMD_WRITE;

        commandStr = strtok_r(commandsCopy, ";", &commandStrSave);
        while (commandStr != NULL) {
            token = strtok_r(commandStr, " ", &tokenSave);
            c->cmd = lookupCommandByCString(token);

            c->argv = static_cast<robj **>(zcalloc(sizeof(robj *) * 5)); // command + 4 args

            for (int i = 0; token != NULL; i++) {
                c->argv[i] = createStringObjectFromCString(token);
                c->argc = i + 1;
                token = strtok_r(NULL, " ", &tokenSave);
            }

            queueMultiCommand(c, 0);
            freeClientArgv(c);

            commandStr = strtok_r(NULL, ";", &commandStrSave);
        }

        c->cmd = lookupCommandByCString("exec");
        c->argc = 1;
        c->argv = static_cast<robj **>(zcalloc(sizeof(robj *) * c->argc));
        c->argv[0] = createStringObjectFromCString("EXEC");

        zfree(commandsCopy);
        return c;
    }


    // Initially, a MULTI client is set up to execute the EXEC command (which examines the
    //  contents of the multi/exec block).  This function advances the client to begin executing
    //  the individual commands within the multi/exec block.
    void advanceMultiClientToCommand(client *c, int cmdNum) {
        assert(cmdNum >= 0 && cmdNum < c->mstate->count);
        if (cmdNum == 0) {
            // Save off the EXEC
            orig_argc = c->argc;
            orig_argv = c->argv;
        }
        c->argc = c->mstate->commands[cmdNum].argc;
        c->argv = c->mstate->commands[cmdNum].argv;
        c->argv_len = c->mstate->commands[cmdNum].argv_len;
        c->cmd = c->realcmd = c->mstate->commands[cmdNum].cmd;
    }


    // A client with a fictional command:
    //  SETGET <write_key> <value> <read_key>
    //  - writes a value to the first key (making this CMD_WRITE | CMD_WRITE_FIRSTKEY_ONLY)
    //  - reads a second key
    client *getSetGetClient(int itemNum1, const char *value1, int itemNum2) {
        // Fictional command which writes to 1st key and reads the 2nd
        int db = getDbFromItemNum(itemNum1);
        assert(db == getDbFromItemNum(itemNum2)); // (this would be a testcase error)

        client *c = static_cast<client *>(zcalloc(sizeof(client)));
        struct serverCommand *cmd = static_cast<struct serverCommand *>(zcalloc(sizeof(struct serverCommand)));

        cmd->fullname = sdsnew("SETGET");
        cmd->arity = 4;
        cmd->flags = CMD_WRITE | CMD_WRITE_FIRSTKEY_ONLY;

        cmd->legacy_range_key_spec.begin_search_type = KSPEC_BS_INDEX;
        cmd->legacy_range_key_spec.bs.index.pos = 1; // firstkey
        cmd->legacy_range_key_spec.fk.range.lastkey = -1;
        cmd->legacy_range_key_spec.fk.range.keystep = 2;

        c->cmd = cmd;
        c->db = server.db[db];

        c->argc = 4;
        c->argv = static_cast<robj **>(zcalloc(sizeof(robj *) * c->argc));
        c->argv[0] = createStringObjectFromCString(cmd->fullname);
        c->argv[1] = createStringObjectFromCString(keyStr(itemNum1));
        c->argv[2] = createStringObjectFromCString(value1);
        c->argv[3] = createStringObjectFromCString(keyStr(itemNum2));

        return c;
    }


    // Client with a fictional write command with no keys specified
    client *getNoKeysWriteClient() {
        // Fictional command which is marked WRITE, but has no keys.
        client *c = static_cast<client *>(zcalloc(sizeof(client)));
        struct serverCommand *cmd = static_cast<struct serverCommand *>(zcalloc(sizeof(struct serverCommand)));

        cmd->fullname = sdsnew("NOKEYSWRITE");
        cmd->arity = 1;
        cmd->flags = CMD_WRITE;

        cmd->legacy_range_key_spec.begin_search_type = KSPEC_BS_INVALID; // No keys

        c->cmd = cmd;
        c->db = server.db[0];

        c->argc = 1;
        c->argv = static_cast<robj **>(zcalloc(sizeof(robj *) * c->argc));
        c->argv[0] = createStringObjectFromCString(cmd->fullname);

        return c;
    }


    void freeClientArgv(client *c) {
        for (int i = 0; i < c->argc; i++) decrRefCount(c->argv[i]);
        zfree(c->argv);
        c->argv = NULL;
        c->argc = 0;
    }


    // During testing, we create some fake commands.  This checks if the command is real or fake.
    //  A fake command is dynamically allocated and can be freed.  Real commands are static.
    bool isRealValkeyCommand(struct serverCommand *cmd) {
        return lookupCommandByCString(cmd->declared_name) || lookupCommandByCString(cmd->fullname);
    }


    void freeTestClient(client *c) {
        // If the current command references one of the multi commands, set it back to the EXEC
        if (c->mstate != NULL) {
            for (int i = 0; i < c->mstate->count; i++) {
                if (c->argv == c->mstate->commands[i].argv) {
                    c->argc = orig_argc;
                    c->argv = orig_argv;
                    orig_argc = 0;
                    orig_argv = nullptr;
                    break;
                }
            }
        }
        freeClientMultiState(c);
        freeClientArgv(c);

        if (!isRealValkeyCommand(c->cmd)) {
            sdsfree(c->cmd->fullname);
            zfree(c->cmd);
        }

        zfree(c);
    }


    // Simulate what happens when a write command is blocked
    void simulateBlockedWrite(client *c, int expectedNumberBlockedKeys = 1) {
        EXPECT_CALL(mock, blockClientInUseOnKeys(c, expectedNumberBlockedKeys, _)).Times(1);
        bool blocked = bgIteration_blockClientIfRequired(c);
        EXPECT_TRUE(blocked);
    }


    // Simulate what happens when a write command isn't blocked
    void simulateUnblockedWrite_inCall(client *c) {
        EXPECT_CALL(mock, blockClientInUseOnKeys(c, _, _)).Times(0);
        bool blocked = bgIteration_blockClientIfRequired(c);
        EXPECT_FALSE(blocked);
        server.in_call++;
    }


    // Simulates what happens when a write command (SET) actually executes.  This requires a
    //  scenario where we would NOT be blocked on the write.  It actually alters the value of
    //  the key and updates the metadata.
    void simulateUnblockedWriteWithModification(client *c) {
        simulateUnblockedWrite_inCall(c);

        // Fake execution of the command - touch the iterator_epoch counter and swap the value
        // We need to duplicate the value because setKey() can reallocate it.
        robj *value = dupStringObject(c->argv[2]);
        setKey(c, c->db, c->argv[1], &value, SETKEY_ADD_OR_UPDATE);

        // Let's make sure that setKey updated the iteration epoch (as it should have)
        dbEntry *de = dbFind(c->db, static_cast<sds>(objectGetVal(c->argv[1])));
        bgIterationEntryMetadata *md = static_cast<bgIterationEntryMetadata *>(objectGetMetadata(de));
        bgIterationEntryMetadata md_after_setkey = *md;
        // Now update the md again, and it should still match
        bgIteration_dbEntryModified(de);
        EXPECT_EQ(md, objectGetMetadata(de)); // the md location shouldn't have changed
        EXPECT_EQ(md_after_setkey, *md);      // the md value should still be the same

        bgIteration_handleCommandReplication(c->db->id, c->cmd, c->argc, c->argv);
        server.in_call--;
    }


    // Simulate what happens when a write command is NOT blocked, because the key can be cloned
    //  and expedited.  This requires a scenario where we would normally need to block the
    //  client so that bgIteration can process the item.
    void simulateClonedWriteWithModification(bgIterator *it, client *c) {
        bgIteratorStatus status;
        bgIteratorGetStatus(it, &status);
        unsigned long initialClones = status.dbentry_clones_queued;

        // Client should not get blocked
        simulateUnblockedWriteWithModification(c);

        // Ensure that cloning took place
        bgIteratorGetStatus(it, &status);
        EXPECT_EQ(status.dbentry_clones_queued, (initialClones + 1));

        // Ensure that the real item isn't inuse (because we cloned it instead)
        dbEntry *de = dbFind(c->db, static_cast<sds>(objectGetVal(c->argv[1])));
        ASSERT_FALSE(bgIteration_isEntryInuse(de));
    }


    // Simulate the expiration (active expiration) of a key.  This is independent of command execution.
    void simulateExpiration(int itemNum) {
        ASSERT_NE(getItem(itemNum), nullptr); // Should be there before expire

        // Send bgIteration the DEL
        int db = getDbFromItemNum(itemNum);
        robj *argv[2];
        argv[0] = createStringObjectFromCString("DEL");
        argv[1] = createStringObjectFromCString(keyStr(itemNum));
        serverCommand *cmd = lookupCommandByCString("DEL");
        // KeyDelete should be called before the deletion occurs
        bgIteration_keyDelete(db, static_cast<sds>(objectGetVal(argv[1])));

        simpleDelItem(itemNum); // Simulate the actual del

        // Replication happens after the deletion occurs
        ASSERT_EQ(server.in_call, 0); // test sanity check
        bgIteration_handleCommandReplication(db, cmd, 2, argv);
        decrRefCount(argv[0]);
        decrRefCount(argv[1]);

        EXPECT_EQ(getItem(itemNum), nullptr);
    }


    // Simulate active hash field expiry: an HDEL propagated outside of any client command.  The key
    //  still exists after the HDEL (unless it was the last field).
    void simulateFieldExpiry(int itemNum) {
        int db = getDbFromItemNum(itemNum);
        robj *argv[3];
        argv[0] = createStringObjectFromCString("HDEL");
        argv[1] = createStringObjectFromCString(keyStr(itemNum));
        argv[2] = createStringObjectFromCString("f1");
        serverCommand *cmd = lookupCommandByCString("HDEL");

        ASSERT_EQ(server.in_call, 0); // test sanity check
        bgIteration_handleCommandReplication(db, cmd, 3, argv);
        for (int i = 0; i < 3; i++) decrRefCount(argv[i]);
    }


    // Expecting that an HDEL command should have been replicated.
    void expectReadReplicationHdel(bgIterator *iter, int itemNum) {
        bgIteration_feedIterators();
        bgIteratorItem *item = bgIteratorRead(iter);
        bgIteration_feedIterators();

        ASSERT_EQ(item->type, BGITERATOR_ITEM_REPLICATION);
        EXPECT_EQ(item->dbid, getDbFromItemNum(itemNum));
        EXPECT_EQ(item->u.repl.cmd, lookupCommandByCString("HDEL"));
        EXPECT_EQ(item->u.repl.argc, 3);
        EXPECT_THAT(item->u.repl.argv[1], robjEqualsStr(keyStr(itemNum)));
    }


    // Simulates an expiration, but validates behavior for an item inuse by bgIteration.
    void simulateExpirationOfInuse(int itemNum) {
        // An inuse item will have a refcount > 1.  BgIteration should have incremented the
        //  refcount while it is inuse.
        dbEntry *de = getItem(itemNum);
        ASSERT_NE(de, nullptr); // Should be there before expire
        EXPECT_TRUE(bgIteration_isEntryInuse(de));
        EXPECT_EQ(de->refcount, 2u);

        simulateExpiration(itemNum);

        // At this point, the item is removed from the DB, but still exists, and the refcount
        //  has been reduced to 1.  This allows a background thread to continue using the item.
        EXPECT_EQ(de->refcount, 1u);
    }


    // Simulates an expiration, but the item is a future item which will be expedited.
    void simulateExpirationWithExpedite(int itemNum) {
        // An inuse item will have a refcount > 1.  BgIteration should have incremented the
        //  refcount while it is inuse.
        dbEntry *de = getItem(itemNum);
        ASSERT_NE(de, nullptr);                     // Should be there before expire
        EXPECT_FALSE(bgIteration_isEntryInuse(de)); // Not yet inuse
        EXPECT_EQ(de->refcount, 1u);

        simulateExpiration(itemNum);

        // At this point, the item is removed from the DB, but still exists, and the refcount
        //  has been reduced to 1.  This allows a background thread to continue using the item.
        EXPECT_TRUE(bgIteration_isEntryInuse(de)); // It's inuse now
        EXPECT_EQ(getItem(itemNum), nullptr);      // but it's not in the DB anymore
        EXPECT_EQ(de->refcount, 1u);
    }


    // Simulate execution of a SWAPDB command
    void simulateSwapDB(int dbid0, int dbid1) {
        char dbStr[2] = {0};

        client *c = static_cast<client *>(zcalloc(sizeof(client)));

        c->cmd = lookupCommandByCString("swapdb");
        c->db = server.db[0];

        c->argc = 3;
        c->argv = static_cast<robj **>(zcalloc(sizeof(robj *) * c->argc));
        c->argv[0] = createStringObjectFromCString(c->cmd->fullname);
        dbStr[0] = '0' + dbid0;
        c->argv[1] = createStringObjectFromCString(dbStr);
        dbStr[0] = '0' + dbid1;
        c->argv[2] = createStringObjectFromCString(dbStr);

        simulateUnblockedWrite_inCall(c); // SWAPDB should never block

        // The real SWAP does more than this, but this is enough for unit tests
        serverDb *aux = server.db[dbid0];
        server.db[dbid0] = server.db[dbid1];
        server.db[dbid1] = aux;
        bgIteration_swapdb(dbid0, dbid1);

        bgIteration_handleCommandReplication(0, c->cmd, c->argc, c->argv);
        server.in_call--;

        freeTestClient(c);
    }


    // Simulate execution of a FLUSHDB or FLUSHALL command
    void simulateFlushDB(int db, int anInUseItem = -1) {
        client *c = static_cast<client *>(zcalloc(sizeof(client)));

        if (db == -1) {
            c->cmd = lookupCommandByCString("flushall");
            c->db = server.db[0];
        } else {
            c->cmd = lookupCommandByCString("flushdb");
            c->db = server.db[db];
        }

        c->argc = 1;
        c->argv = static_cast<robj **>(zcalloc(sizeof(robj *) * c->argc));
        c->argv[0] = createStringObjectFromCString(c->cmd->fullname);

        dbEntry *de_in_use;
        if (anInUseItem >= 0) {
            de_in_use = getItem(anInUseItem);
            EXPECT_EQ(de_in_use->refcount, 2u);
        }

        simulateUnblockedWrite_inCall(c); // FLUSHDB should never block

        // The real FLUSH does more than this, but this is enough for unit tests

        // Now flush the items
        for (int d = 0; d < server.dbnum; d++) {
            if (db == -1 || db == d) {
                kvstoreRelease(server.db[d]->keys);
                server.db[d]->keys = NULL;
            }
        }

        if (anInUseItem >= 0) {
            EXPECT_EQ(de_in_use->refcount, 1u);
        }

        // and replicate

        bgIteration_handleCommandReplication(0, c->cmd, c->argc, c->argv);
        server.in_call--;

        freeTestClient(c);
    }

    client *getCommandClient(int dbid, const char *cmdName, const char *args[], int numArgs) {
        client *cmdClient = (client *)zcalloc(sizeof(client));
        cmdClient->cmd = lookupCommandByCString(cmdName);
        assert(cmdClient->cmd != nullptr);
        cmdClient->db = server.db[dbid];
        cmdClient->argc = 1 + numArgs;
        cmdClient->argv = (robj **)zcalloc(sizeof(robj *) * cmdClient->argc);
        cmdClient->argv[0] = createStringObjectFromCString(cmdClient->cmd->fullname);
        for (int i = 0; i < numArgs; i++) {
            cmdClient->argv[i + 1] = createStringObjectFromCString(args[i]);
        }
        return cmdClient;
    }


    client *getSubcommandClient(int dbid, const char *cmdName, const char *args[], int numArgs) {
        client *cmdClient = getCommandClient(dbid, cmdName, args, numArgs);
        cmdClient->cmd = lookupCommandOrOriginal(cmdClient->argv, cmdClient->argc);
        assert(cmdClient->cmd != nullptr);
        return cmdClient;
    }


    // Simulate a module propagating a write from a timer/callback outside call().
    void simulateModulePropagation(client *cmdClient) {
        ASSERT_EQ(server.in_call, 0);
        bgIteration_setModulePropagation(true);
        bgIteration_handleCommandReplication(cmdClient->db->id, cmdClient->cmd, cmdClient->argc, cmdClient->argv);
        bgIteration_setModulePropagation(false);
    }


    // Simulate a module replacing a key via the key API (StringSet deletes and re-adds the key,
    // or creates it when it was missing).
    void simulateModuleStringSet(int itemNum, const char *value) {
        int db = getDbFromItemNum(itemNum);
        if (getItem(itemNum) != NULL) {
            robj *key = createStringObjectFromCString(keyStr(itemNum));
            bgIteration_keyDelete(db, (sds)objectGetVal(key));
            simpleDelItem(itemNum);
            decrRefCount(key);
        }
        addKeyToDb(db, keyStr(itemNum), value);
    }


    // Simulate a module modifying an existing key without replacing the dbEntry.
    void simulateModuleInPlaceSet(client *cmdClient) {
        ASSERT_EQ(server.in_call, 0);
        robj *value = dupStringObject(cmdClient->argv[2]);
        setKey(cmdClient, cmdClient->db, cmdClient->argv[1], &value, SETKEY_ADD_OR_UPDATE);
    }


    // Simulate a module deleting a key via the key API.
    void simulateModuleDelete(int itemNum) {
        ASSERT_EQ(server.in_call, 0);
        int db = getDbFromItemNum(itemNum);
        robj *key = createStringObjectFromCString(keyStr(itemNum));
        bgIteration_keyDelete(db, (sds)objectGetVal(key));
        simpleDelItem(itemNum);
        decrRefCount(key);
    }


    void expectReadExpeditedKey(bgIterator *iter, int itemNum, const char *value) {
        bgIteration_feedIterators();
        bgIteratorItem *item = bgIteratorRead(iter);
        bgIteration_feedIterators();

        ASSERT_EQ(item->type, BGITERATOR_ITEM_DBENTRY);
        EXPECT_EQ(item->dbid, getDbFromItemNum(itemNum));
        EXPECT_TRUE(item->u.dbe.is_cloned);
        EXPECT_STREQ(objectGetKey(item->u.dbe.de), keyStr(itemNum));
        EXPECT_THAT(item->u.dbe.de, robjEqualsStr(value));
    }


    // Simulate a key-close notification without changing the key's value.
    void simulateModuleCloseSignal(int itemNum) {
        robj *key = createStringObjectFromCString(keyStr(itemNum));
        signalModifiedKey(NULL, server.db[getDbFromItemNum(itemNum)], key);
        decrRefCount(key);
    }


    void expectTerminated(bgIterator *iter) {
        bgIteratorItem *item = bgIteratorRead(iter);
        EXPECT_EQ(item->type, BGITERATOR_ITEM_TERMINATED);
        int oldCleanupCount = cleanupCount;
        bgIteratorClose(iter);
        bgIteration_feedIterators();
        EXPECT_EQ(cleanupCount, oldCleanupCount + 1);
        EXPECT_TRUE(cleanupTerminated);
    }


    // Expect a replicated command on a missing key to be replayed while the later local create is
    // delivered as a deferred snapshot.
    void expectMissingKeyReplaySnapshotsLocalCreate(client *cmd) {
        bgIteration_unitTestEnableCloning(512, 1024 * 1024);
        simpleDelItem(0); // B0 is missing when the iterator starts.
        bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                      iteratorCleanupFn, PRIVDATA);
        expectReadKey(it, 1); // B bucket passed; key 2 is queued.

        simulateModulePropagation(cmd);
        addKeyToDb(0, keyStr(0), "new");

        bgIteration_flushDeferredModuleWrites();
        expectReadKey(it, 2);
        expectReadReplication(it, cmd);
        expectReadExpeditedKey(it, 0, "new");
        expectReadKeySequence(it, 3, LAST_ITEM);
        expectReadComplete(it);
        freeTestClient(cmd);
    }


    // Expect a command on a missing key with unknown creation behavior to terminate when the
    // module creates the key locally during the same execution unit.
    void expectMissingKeyReplayTerminatesOnCreate(client *cmd) {
        simpleDelItem(0); // B0 is missing when the iterator starts.
        bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                      iteratorCleanupFn, PRIVDATA);
        expectReadKeySequence(it, 1, 5); // H0 is represented; B0 is still missing on the replica.

        simulateModulePropagation(cmd);
        EXPECT_FALSE(bgIteratorIsTerminating(it));
        addKeyToDb(0, keyStr(0), "new");

        expectTerminated(it);
        freeTestClient(cmd);
    }


    // Expect an unconditional creator on a missing key to be replayed directly, representing the
    // later local create without emitting a duplicate image.
    void expectMissingKeyReplayRepresentsCreate(client *cmd) {
        simpleDelItem(0); // B0 is missing when the iterator starts.
        bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                      iteratorCleanupFn, PRIVDATA);
        expectReadKey(it, 1); // B bucket passed; key 2 is queued.

        simulateModulePropagation(cmd);
        EXPECT_FALSE(bgIteratorIsTerminating(it));
        addKeyToDb(0, keyStr(0), "new");
        bgIteration_flushDeferredModuleWrites();

        expectReadKey(it, 2);
        expectReadReplication(it, cmd);
        expectReadKeySequence(it, 3, LAST_ITEM);
        expectReadComplete(it);
        freeTestClient(cmd);
    }


    // Expect a conditional SET on a key created during the iteration to omit the command and
    // deliver the local key image as a deferred snapshot.
    void expectConditionalSetOnCreatedKeyDefersSnapshot(const char *args[],
                                                        int numArgs,
                                                        const char *expectedValue) {
        bgIteration_unitTestEnableCloning(512, 1024 * 1024);
        simpleDelItem(0); // B0 is missing when the iterator starts.
        bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                      iteratorCleanupFn, PRIVDATA);
        expectReadKey(it, 1); // B bucket passed; key 2 is queued.

        addKeyToDb(0, keyStr(0), "old"); // Created during iteration, not represented.
        client *set = getCommandClient(0, "set", args, numArgs);
        if (strcmp(expectedValue, "old") != 0) simulateModuleInPlaceSet(set);
        simulateModulePropagation(set);

        bgIteration_flushDeferredModuleWrites();
        expectReadKey(it, 2);
        expectReadExpeditedKey(it, 0, expectedValue);
        expectReadKeySequence(it, 3, LAST_ITEM);
        expectReadComplete(it);
        freeTestClient(set);
    }


    // Expect a command on an already-represented key to terminate because replaying its raw
    // arguments would be non-deterministic or relative to the replica's clock.
    void expectRepresentedKeyReplayTerminates(client *cmd) {
        bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                      iteratorCleanupFn, PRIVDATA);
        expectReadKey(it, 0);
        expectReadKey(it, 1); // Key 0 is past and represented; key 2 is queued.

        simulateModulePropagation(cmd);
        EXPECT_TRUE(bgIteratorIsTerminating(it));
        expectTerminated(it);
        freeTestClient(cmd);
    }
};


TEST_F(BgIterationTest, dbIsOK) {
    // Just run the setup/teardown code to make sure the DB is OK.
}


/////////////////////////////////////////////////////
// Simple Full-scan iterator tests
/////////////////////////////////////////////////////

// A simple full scan that just checks basic flow.
TEST_F(BgIterationTest, createAndCleanup) {
    bgIterator *it = bgIteratorCreateFullScanIter("simple", BGITERATOR_CONSISTENCY_NONE, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    EXPECT_EQ(bgIteratorFind("simple"), it);
    EXPECT_STREQ(bgIteratorName(it), "simple");

    bgIteratorStatus status;
    bgIteratorGetStatus(it, &status);

    EXPECT_EQ(status.dbentries_queued, 0u);
    EXPECT_EQ(status.dbentries_processed, 0u);
    EXPECT_EQ(status.replication_queued, 0u);
    EXPECT_EQ(status.replication_processed, 0u);
    EXPECT_EQ(status.swapdb_queued, 0u);
    EXPECT_EQ(status.swapdb_processed, 0u);
    EXPECT_EQ(status.flushdb_queued, 0u);
    EXPECT_EQ(status.flushdb_processed, 0u);

    EXPECT_EQ(status.queue_length, 0u);
    EXPECT_GT(status.queue_length_target, 0u);

    EXPECT_LT(status.runtime_ms, 1000u);
    EXPECT_EQ(status.current_item_ms, 0u);

    expectAnythingCleanup(it);

    EXPECT_EQ(bgIteratorFind("simple"), nullptr);
}


// Close client before reading anything
TEST_F(BgIterationTest, testClientCloseBeforeRead) {
    bgIterator *it = bgIteratorCreateFullScanIter("simple", BGITERATOR_CONSISTENCY_NONE, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    bgIteration_feedIterators();

    bgIteratorClose(it); // Immediately close before reading

    bgIteration_feedIterators(); // Recognize the closed iterator

    // Check that the cleanup callback was executed properly
    EXPECT_EQ(cleanupCount, 1);
    EXPECT_TRUE(cleanupTerminated);
}


// Test that the full scan hits each item in the expected sequence.
TEST_F(BgIterationTest, orderedIteration) {
    bgIterator *it = bgIteratorCreateFullScanIter("simple", BGITERATOR_CONSISTENCY_NONE, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKeySequence(it, 0, LAST_ITEM);

    // Quick status check.  At this point, the final item hasn't been returned yet.
    bgIteratorStatus status;
    bgIteratorGetStatus(it, &status);
    EXPECT_EQ(status.dbentries_queued, static_cast<unsigned int>(TOTAL_ITEMS));
    EXPECT_EQ(status.dbentries_processed, static_cast<unsigned int>(TOTAL_ITEMS) - 1);

    expectReadComplete(it); // Returns the final item, and reads the completion item

    // Check that the cleanup callback was executed properly
    EXPECT_EQ(cleanupCount, 1);
    EXPECT_FALSE(cleanupTerminated);
}


// Test that two simultaneous iterations work properly.
TEST_F(BgIterationTest, twoOrderedIterations) {
    bgIterator *it1 = bgIteratorCreateFullScanIter("simple1", BGITERATOR_CONSISTENCY_NONE, NULL,
                                                   iteratorCleanupFn, PRIVDATA);
    bgIterator *it2 = bgIteratorCreateFullScanIter("simple2", BGITERATOR_CONSISTENCY_NONE, NULL,
                                                   iteratorCleanupFn, PRIVDATA);
    EXPECT_EQ(bgIteratorFind("simple1"), it1);
    EXPECT_EQ(bgIteratorFind("simple2"), it2);

    int it1Count = 0;
    int it2Count = 0;
    while (it1Count < TOTAL_ITEMS || it2Count < TOTAL_ITEMS) {
        // Randomly read from either iterator
        if ((rand() % 2) == 0) {
            if (it1Count < TOTAL_ITEMS) expectReadKey(it1, it1Count++);
        } else {
            if (it2Count < TOTAL_ITEMS) expectReadKey(it2, it2Count++);
        }
    }

    // Nothing left but to read the final completions
    expectReadComplete(it1);
    EXPECT_EQ(cleanupCount, 1);
    EXPECT_FALSE(cleanupTerminated);
    expectReadComplete(it2);
    EXPECT_EQ(cleanupCount, 2);
    EXPECT_FALSE(cleanupTerminated);
}


/////////////////////////////////////////////////////
// MODIFY A FUTURE ITEM
// The next tests validate the basic pattern when a key, not yet iterated, is modified.
// Each variation of iteration flags is tested.
// Note that these tests execute without cloning (cloning is tested elsewhere).
/////////////////////////////////////////////////////

// Modify a future item, without replication or consistency.
// Our expectation for this case is that the modification should proceed without blocking, the item
//  shouldn't be expedited, and we will see the modified item once the iterator reaches it.
TEST_F(BgIterationTest, modFutureItem) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_NONE, NULL,
                                                  iteratorCleanupFn, PRIVDATA);

    // Read the 1st key - let's get the party started
    expectReadKey(it, 0);

    // At this point, key 0 is read.  Keys 1 & 2 are queued (they are all in the same bucket).
    // Fake a modification to a later key so that we can see if it gets processed out of order.
    c = getWriteClient(6, "xxx");

    // We DONT expect the client to be blocked - not consistent
    simulateUnblockedWriteWithModification(c);

    // Now continue reading, 1, 2, 3, 4, 5
    expectReadKeySequence(it, 1, 5);

    // Let's validate that key 6 shows the new value
    expectReadKey(it, 6, "xxx");

    // Continue...
    expectReadKeySequence(it, 7, LAST_ITEM);
    expectReadComplete(it);
}


// Modify a future item, without replication but with consistency.  (Like a SAVE operation)
// Our expectation for this case is that the modification SHOULD be blocked, as we have to save the
//  the item in it's state before the modification.  To reduce blocking time, the item should be
//  moved to the head of the queue - there's no replication in this case, so out-of-order processing
//  isn't a concern.
TEST_F(BgIterationTest, modFutureItem_start) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_START, NULL,
                                                  iteratorCleanupFn, PRIVDATA);

    // Read the 1st key - let's get the party started
    expectReadKey(it, 0);

    // At this point, key 0 is read.  Keys 1 & 2 are queued (they are all in the same bucket).
    // Fake a modification to a later key so that we can see if it gets processed out of order.
    c = getWriteClient(6, "xxx");
    // Since this is consistent, we will block the client, disallowing the write.
    simulateBlockedWrite(c);

    // On a consistent iterator, the event is expedited in-front of items already in queue!
    //  Read key 6 out of order.
    expectReadKey(it, 6);

    // Now, when we read key 1, key 6 is released back to Valkey, and the client will be unblocked.
    expectReadKeyWithUnblock(it, 1, 6);
    simulateUnblockedWriteWithModification(c); // Now the write can proceed

    // Continue...
    expectReadKeySequence(it, 2, 5);
    // 6 has already been processed
    expectReadKeySequence(it, 7, LAST_ITEM);
    expectReadComplete(it);
}


// Modify a future item, with replication but without consistency.  (Like a Forkless Full Sync operation)
// Our expectation for this case is that the modification should proceed without blocking, as the
//  mode is inconsistent.  We don't expect replication, as we haven't reached the item yet.  We'll
//  see the modified item later.
TEST_F(BgIterationTest, modFutureItem_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);

    // Read the 1st key - let's get the party started
    expectReadKey(it, 0);

    // At this point, key 0 is read.  Keys 1 & 2 are queued (they are all in the same bucket).
    // Fake a modification to a later key so that we can see if it gets processed out of order.
    c = getWriteClient(6, "xxx");

    // We DONT expect the client to be blocked - not consistent
    simulateUnblockedWriteWithModification(c);

    // NOTE:  Since we haven't reached this item yet, and consistency is not required, there's no
    //        need to replicate this command.  So everything should wrap up just fine - we will see
    //        the new value when we get to it.

    // Now continue reading, 1, 2, 3, 4, 5
    expectReadKeySequence(it, 1, 5);

    // Let's validate that key 6 shows the new value
    expectReadKey(it, 6, "xxx");

    // Continue...
    expectReadKeySequence(it, 7, LAST_ITEM);
    expectReadComplete(it);
}


/////////////////////////////////////////////////////
// MODIFY A CURRENT ITEM
// The next tests validate the basic pattern when a key, currently in use, is modified.
// Each variation of iteration flags is tested.
// Note that these tests execute without cloning (cloning is tested elsewhere).
/////////////////////////////////////////////////////

// Modify a current item, without replication or consistency.
// Our expectation for this case is that the modification SHOULD be blocked, the item shouldn't
//  be expedited (it's already in use).
TEST_F(BgIterationTest, modCurrentItem) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_NONE, NULL,
                                                  iteratorCleanupFn, PRIVDATA);

    // Read the 1st key - let's get the party started
    expectReadKey(it, 0);

    // At this point, key 0 is read.  Keys 1 & 2 are queued (they are all in the same bucket).
    c = getWriteClient(2, "xxx");

    // Must be blocked since key is queued
    simulateBlockedWrite(c);

    // Now continue reading
    expectReadKey(it, 1);
    expectReadKey(it, 2);
    expectReadKeyWithUnblock(it, 3, 2);
    simulateUnblockedWriteWithModification(c); // the actual write won't affect anything (past key, no replication)

    // Continue...
    expectReadKeySequence(it, 4, LAST_ITEM);
    expectReadComplete(it);
}


// Modify a current item, without replication but with consistency.  (Like a SAVE operation)
// Our expectation for this case is that the modification SHOULD be blocked, the item shouldn't
//  be expedited (it's already in use).
TEST_F(BgIterationTest, modCurrentItem_start) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_START, NULL,
                                                  iteratorCleanupFn, PRIVDATA);

    // Read the 1st key - let's get the party started
    expectReadKey(it, 0);

    // At this point, key 0 is read.  Keys 1 & 2 are queued (they are all in the same bucket).
    c = getWriteClient(2, "xxx");

    // Must be blocked since key is queued
    simulateBlockedWrite(c);

    // Now continue reading
    expectReadKey(it, 1);
    expectReadKey(it, 2);
    expectReadKeyWithUnblock(it, 3, 2);
    simulateUnblockedWriteWithModification(c); // the actual write won't affect anything (past key, no replication)

    // Continue...
    expectReadKeySequence(it, 4, LAST_ITEM);
    expectReadComplete(it);
}


// Modify a current item, with replication but without consistency.  (Like a Forkless Full Sync operation)
// Our expectation for this case is that the modification SHOULD be blocked.  After the key is processed,
//  the write will proceed, and the replication will be sent.
TEST_F(BgIterationTest, modCurrentItem_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);

    // Read the 1st key - let's get the party started
    expectReadKey(it, 0);

    // At this point, key 0 is read.  Keys 1 & 2 are queued (they are all in the same bucket).
    c = getWriteClient(2, "xxx");

    // Must be blocked since key is queued
    simulateBlockedWrite(c);

    // Now continue reading
    expectReadKey(it, 1);
    expectReadKey(it, 2);
    expectReadKeyWithUnblock(it, 3, 2);
    simulateUnblockedWriteWithModification(c); // the actual write will cause replication

    expectReadKey(it, 4); // 4 got put in queue when 3 was read

    expectReadReplication(it, c);

    // Continue...
    expectReadKeySequence(it, 5, LAST_ITEM);
    expectReadComplete(it);
}


/////////////////////////////////////////////////////
// MODIFY A PAST ITEM
// The next tests validate the basic pattern when a key, not yet iterated on, is modified.
// Each variation of iteration flags is tested.
// Note that these tests execute without cloning (cloning is tested elsewhere).
/////////////////////////////////////////////////////

// Modify a past item, without replication or consistency.
// Our expectation for this case is that the modification should proceed without blocking.
//  No replication is generated and keys are processed similar to no modification.
TEST_F(BgIterationTest, modPastItem) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_NONE, NULL,
                                                  iteratorCleanupFn, PRIVDATA);

    // Read the 1st key - let's get the party started
    expectReadKey(it, 0);

    // This read returns key 0 (making it a past item)
    expectReadKey(it, 1);

    // At this point, key 0 is returned.
    c = getWriteClient(0, "xxx");
    simulateUnblockedWriteWithModification(c);

    // Continue...
    expectReadKeySequence(it, 2, LAST_ITEM);
    expectReadComplete(it);
}


// Modify a past item, without replication but with consistency.  (Like a SAVE operation)
// Our expectation for this case is that the modification should proceed without blocking.
//  No replication is generated and keys are processed similar to no modification.
TEST_F(BgIterationTest, modPastItem_start) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_START, NULL,
                                                  iteratorCleanupFn, PRIVDATA);

    // Read the 1st key - let's get the party started
    expectReadKey(it, 0);

    // This read returns key 0 (making it a past item)
    expectReadKey(it, 1);

    // At this point, key 0 is returned.
    c = getWriteClient(0, "xxx");
    simulateUnblockedWriteWithModification(c);

    // Continue...
    expectReadKeySequence(it, 2, LAST_ITEM);
    expectReadComplete(it);
}


// Modify a past item, with replication but without consistency.  (Like a Forkless Full Sync operation)
// Our expectation for this case is that the modification should proceed without blocking.
//  Replication will be sent.
TEST_F(BgIterationTest, modPastItem_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);

    // Read the 1st key - let's get the party started
    expectReadKey(it, 0);

    // This read returns key 0 (making it a past item)
    expectReadKey(it, 1);

    // At this point, key 0 is returned.
    c = getWriteClient(0, "xxx");
    simulateUnblockedWriteWithModification(c);

    // Key 2 was already in queue (same bucket as key 1).  The replication will follow.
    expectReadKey(it, 2);
    expectReadReplication(it, c);

    // Continue...
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
}


/////////////////////////////////////////////////////
// TESTS FOR ITEM CLONING
/////////////////////////////////////////////////////

// In a consistent iteration, verify that a simple string is properly cloned, and that a write can
//  occur without blocking.  Validate the cloned item and metadata.
TEST_F(BgIterationTest, modFutureItem_start_CloneExpeditedItem) {
    // Initialize cloning configurations.
    bgIteration_unitTestEnableCloning(50, 100);

    bgIteratorStatus status;
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_START, NULL,
                                                  iteratorCleanupFn, PRIVDATA);

    // Read the 1st key - let's get the party started
    expectReadKey(it, 0);

    // At this point, key 0 is read.  Keys 1 & 2 are queued (they are all in the same bucket).
    // Fake a modification to a later key so that we can see if it gets processed out of order.
    c = getWriteClient(6, "xxx");

    // Quick status check.  At this point, no clones exist yet.
    bgIteratorGetStatus(it, &status);
    EXPECT_EQ(status.dbentry_clones_queued, 0u);

    // Since item 6 should be cloned, it will not block the client, allowing the write.
    void *de6_md = cloneMetadata(getItem(6));
    // This doesn't block, queues a cloned item, and modifies the item (touching metadata)
    simulateClonedWriteWithModification(it, c);

    // At this point, one clone is in the queue.
    bgIteratorGetStatus(it, &status);
    EXPECT_EQ(status.dbentry_clones_queued, 1u);

    // On a consistent iterator, the event is expedited in-front of items already in queue!
    //  Read key 6 (which is cloned) out of order.  The value will still match the key.
    expectReadClonedKey(it, 6, de6_md); // Also validates and frees the metadata

    // Quick status check.  At this point, cloned items have not been marked as processed yet.
    bgIteratorGetStatus(it, &status);
    EXPECT_EQ(status.dbentry_clones_processed, 0u);

    // Reading key 1 will release key 6, and the clone will finish processing.
    expectReadKey(it, 1);
    bgIteratorGetStatus(it, &status);
    EXPECT_EQ(status.dbentry_clones_processed, 1u);

    // Now, when we read key 2 should not have an impact on number of processed clones.
    expectReadKey(it, 2);
    bgIteratorGetStatus(it, &status);
    EXPECT_EQ(status.dbentry_clones_processed, 1u);

    // Continue...
    expectReadKeySequence(it, 3, 5);
    // 6 has already been processed
    expectReadKeySequence(it, 7, LAST_ITEM);
    expectReadComplete(it);
}


// Check that cloning for simple strings is respecting the size limits and pool size.  On a
//  consistent iteration, we expect to block or clone on all future keys.  We validate that we can
//  clone if the item is small enough and the cloning pool has more space left.
TEST_F(BgIterationTest, modFutureItem_start_LargeItemOrClonePoolFull) {
    // Initialize cloning configurations to test the clone pool functionality first.
    bgIteration_unitTestEnableCloning(50, 50);

    bgIteratorStatus status;
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_START, NULL,
                                                  iteratorCleanupFn, PRIVDATA);

    // Read the 1st key - let's get the party started
    expectReadKey(it, 0);

    // At this point, key 0 is read.  Keys 1 & 2 are queued (they are all in the same bucket).
    // Fake a modification to a later key so that we can see if it gets processed out of order.
    client *c6 = getWriteClient(6, "xxx");
    client *c7 = getWriteClient(7, "xxx");
    client *c8 = getWriteClient(8, "xxx");

    // Quick status check.  At this point, no clones exist yet.
    bgIteratorGetStatus(it, &status);
    EXPECT_EQ(status.dbentry_clones_queued, 0u);

    // Since item 6 should be cloned, it will not block the client, allowing the write.
    void *de6_md = cloneMetadata(getItem(6));
    // This doesn't block, queues a cloned item, and modifies the item (touching metadata)
    simulateClonedWriteWithModification(it, c6);

    // At this point, one clone is in the queue.
    bgIteratorGetStatus(it, &status);
    EXPECT_EQ(status.dbentry_clones_queued, 1u);

    // Now that cloning pool is full, item 7 will not be cloned and the client will be blocked.
    simulateBlockedWrite(c7);
    ASSERT_TRUE(bgIteration_isEntryInuse(getItem(7)));

    // There is still only one cloned item in the queue.
    bgIteratorGetStatus(it, &status);
    EXPECT_EQ(status.dbentry_clones_queued, 1u);

    // Now change cloning configurations to test that large items will not be cloned. We adjust
    //  the clone pool size to allow two items, but set the maximum item size to be smaller than
    //  the size of item 8. The clone pool size must be larger than the total size of the existing
    //  clones plus the maximum item clone size.
    bgIteration_unitTestEnableCloning(1, 101);

    // This write will pass the clone pool check but fail the item size check, blocking the client.
    simulateBlockedWrite(c8);
    ASSERT_TRUE(bgIteration_isEntryInuse(getItem(8)));

    // On a consistent iterator, the expedited item in-front of items already in queue!
    //  Read key 6 out of order.
    expectReadClonedKey(it, 6, de6_md);

    // Now, when we expect to read key 7, which was expedited, key 6 will be released back to Valkey
    //  and the clone will be deallocated here.
    expectReadKey(it, 7);

    // Now, when we read key 8, which was expedited, key 7 is released back to Valkey, and the client
    // will be unblocked.
    // (actually, unblock is called after every key [just in case] - but functionally we only care
    //  about this one)
    expectReadKeyWithUnblock(it, 8, 7);
    simulateUnblockedWriteWithModification(c7);

    // Now, when we read key 1, key 8 is released back to Valkey, and the client will be unblocked.
    expectReadKeyWithUnblock(it, 1, 8);
    simulateUnblockedWriteWithModification(c8);

    // Since only one item was cloned, there should be one clone processed
    bgIteratorGetStatus(it, &status);
    EXPECT_EQ(status.dbentry_clones_processed, 1u);

    // Continue...
    expectReadKeySequence(it, 2, 5);
    // 6, 7, and 8 have already been processed
    expectReadKeySequence(it, 9, LAST_ITEM);
    expectReadComplete(it);
    freeTestClient(c6);
    freeTestClient(c7);
    freeTestClient(c8);
}


/////////////////////////////////////////////////////
// TESTS RELATED TO MODIFICATION OF TWO ITEMS
// When 2 keys are modified, we need to ensure that both keys have been sent before we can send
//  replication.  This means that if replication is present, we may have to block/expedite for
//  future keys, even in the inconsistent scenario.
/////////////////////////////////////////////////////

// Replication enabled, but NOT consistent.  In this case, if ANY of the keys have been iterated,
//  ALL of the keys must be replicated so that the command can be processed properly on the replica.
TEST_F(BgIterationTest, modPastFutureItem_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);

    // In this test, we need a past and future key IN THE SAME DB (they're used in the same command).
    //  DB1 has lots of buckets.  After reading item 9,
    //    8 will be past, 10 will be in queue, 11-15 will be future.
    expectReadKeySequence(it, 0, 9);

    // We're going to write to key 8 (past) and read from key 12 (future)
    // Even though key 12 is for READ in this command, it must be expedited so that it exists before
    //  the associated replication is sent.
    c = getSetGetClient(8, "xxx", 12);
    simulateBlockedWrite(c);

    // Key 12 will be expedited, to the front, because there are no barrier items in the queue.

    expectReadKey(it, 12); // expedited

    expectReadKeyWithUnblock(it, 10, 12); // reading key 10 (was in queue already) unblocks 12

    simulateUnblockedWriteWithModification(c);

    // Continue...
    expectReadKey(it, 11);
    expectReadReplication(it, c);

    expectReadKeySequence(it, 13, LAST_ITEM);
    expectReadComplete(it);
}

// Replication enabled, but NOT consistent.  In this case, if ANY of the keys have been iterated,
//  ALL of the keys must be replicated so that the command can be processed properly on the replica.
// With a past and future item, the future item will be expedited.  But in this case, we will ensure
//  that there's a barrier item (flushdb) in the queue preventing expedite to front of line.
TEST_F(BgIterationTest, modPastFutureItemBarrier_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);

    // In this test, we need a past and future key IN THE SAME DB (they're used in the same command).
    //  DB1 has lots of buckets.  After reading item 9,
    //    8 will be past, 10 will be in queue, 11-15 will be future.
    expectReadKeySequence(it, 0, 9);

    // Insert a FLUSHDB (barrier item) into the queue.
    simulateFlushDB(0);

    // We're going to write to key 8 (past) and read from key 12 (future)
    // Even though key 12 is for READ in this command, it must be expedited so that it exists before
    //  the associated replication is sent.
    c = getSetGetClient(8, "xxx", 12);
    simulateBlockedWrite(c);

    // Key 12 will be expedited, BUT NOT TO THE FRONT - because the FLUSHDB item is a barrier item

    expectReadKey(it, 10);          // was already in queue
    expectReadFlushDB(it, 0, true); // and now the flush (with replication)
    expectReadKey(it, 12);          // and then the expedited key

    expectReadKeyWithUnblock(it, 11, 12); // reading key 11 unblocks 12

    simulateUnblockedWriteWithModification(c);

    // Continue...
    expectReadKey(it, 13);
    expectReadReplication(it, c);

    expectReadKeySequence(it, 14, LAST_ITEM);
    expectReadComplete(it);
}

// Replication NOT enabled.  A read-only key doesn't need to be expedited, even if other keys have
//  been processed already.  (This should work identically for both consistent/non-consistent.
TEST_F(BgIterationTest, modPastFutureItem_start) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter1", BGITERATOR_CONSISTENCY_START, NULL,
                                                  iteratorCleanupFn, PRIVDATA);

    // In this test, we need a past and future key IN THE SAME DB (they're used in the same command).
    //  DB1 has lots of buckets.  After reading item 9,
    //    8 will be past, 10 will be in queue, 11-15 will be future.
    expectReadKeySequence(it, 0, 9);

    // We're going to write to key 8 (past) and read from key 12 (future)
    // Since there's no replication, we don't have to worry about expediting 12.  The write will
    //  proceed without blocking.
    c = getSetGetClient(8, "xxx", 12);
    simulateUnblockedWriteWithModification(c);

    // Key 12 will not be expedited.  Remaining keys should be received in normal order.
    expectReadKeySequence(it, 10, LAST_ITEM);
    expectReadComplete(it);
}


TEST_F(BgIterationTest, modPastFutureItem) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter2", BGITERATOR_CONSISTENCY_NONE, NULL,
                                                  iteratorCleanupFn, PRIVDATA);

    // In this test, we need a past and future key IN THE SAME DB (they're used in the same command).
    //  DB1 has lots of buckets.  After reading item 9,
    //    8 will be past, 10 will be in queue, 11-15 will be future.
    expectReadKeySequence(it, 0, 9);

    // We're going to write to key 8 (past) and read from key 12 (future)
    // Since there's no replication, we don't have to worry about expediting 12.  The write will
    //  proceed without blocking.
    c = getSetGetClient(8, "xxx", 12);
    simulateUnblockedWriteWithModification(c);

    // Key 9 will not be expedited.  Remaining keys should be received in normal order.
    expectReadKeySequence(it, 10, LAST_ITEM);
    expectReadComplete(it);
}


/////////////////////////////////////////////////////
// TESTS RELATED TO MISSING ITEMS
// Missing items are tricky.  A missing item might be logically located in the past or future, in
//  relation to the current iteration position.  The command may (or may not) create the "missing"
//  key.  Some general considerations:
//    * In a consistent iteration, a missing key didn't exist at the time of consistency, or it was
//      already processed (saved) at the time of the deletion.  If the missing key gets created, we
//      must be sure to skip it if we later iterate over it.
//    * In a non-consistent iteration with replication:
//        * If the key location is already passed, the replication is sent, allowing the key to be
//          created (or not) based on the replication.
//        * If the key location is in the future, we can allow the command to proceed, without
//          replication.  If the key is created, we will process it when the iterator gets to it.
//
// We expect:
//  no-repl, no-consist:  past items are ignored - future items are processed when iterated
//  no-repl, yes-consist:  past items are ignored - future items are ignored
//  yes-repl, no-consist:  past item skipped, but replicated - future items are created by replication and skipped later
//  yes-repl, yes-consist:  past item skipped, but replicated - future items are processed when iterated
/////////////////////////////////////////////////////

// no-repl, no-consist: creation of PAST item has no impact
TEST_F(BgIterationTest, missingPastItem) {
    simpleDelItem(0); // Delete the item before iterator creation
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_NONE, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1);
    expectReadKey(it, 2);

    c = getWriteClient(0, "xxx");
    simulateUnblockedWriteWithModification(c);

    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
}


// no-repl, yes-consist: creation of PAST item has no impact
TEST_F(BgIterationTest, missingPastItem_start) {
    simpleDelItem(0); // Delete the item before iterator creation
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_START, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1);
    expectReadKey(it, 2);

    c = getWriteClient(0, "xxx");
    simulateUnblockedWriteWithModification(c);

    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
}


// yes-repl, no-consist: creation of a PAST item will be replicated
TEST_F(BgIterationTest, missingPastItem_eventual) {
    simpleDelItem(0); // Delete the item before iterator creation
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1);
    expectReadKey(it, 2);
    expectReadKey(it, 3);

    c = getWriteClient(0, "xxx");
    simulateUnblockedWriteWithModification(c); // replication will be added after item 4 (3,4 in same bucket)

    expectReadKey(it, 4);

    expectReadReplication(it, c);

    expectReadKeySequence(it, 5, LAST_ITEM);
    expectReadComplete(it);
}


// no-repl, no-consist: creation of FUTURE item is seen when reached by the iteration.
TEST_F(BgIterationTest, missingFutureItem) {
    // Using DB1 so we have lots of buckets
    simpleDelItem(14); // Delete the item before iterator creation
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_NONE, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);

    const char *newValue = "xxx";
    c = getWriteClient(14, newValue);
    simulateUnblockedWriteWithModification(c);

    expectReadKeySequence(it, 1, 13);

    // We expect to see item 14.
    //  Note that for an inconsistent DB view, it is logically undefined if this value is seen (or not).
    //  But as implemented, we should see it and the test is helpful to understand if/when the
    //  functionality changes.
    expectReadKey(it, 14, newValue);

    expectReadKey(it, LAST_ITEM);
    expectReadComplete(it);
}


// no-repl, yes-consist: creation of FUTURE item is ignored by consistent iteration.
TEST_F(BgIterationTest, missingFutureItem_start) {
    // Using DB1 so we have lots of buckets
    simpleDelItem(14); // Delete the item before iterator creation
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_START, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);

    c = getWriteClient(14, "xxx");
    simulateUnblockedWriteWithModification(c);

    expectReadKeySequence(it, 1, 13);
    // Key 14 is missing - it didn't exist at start of consistent iteration
    expectReadKey(it, LAST_ITEM);
    expectReadComplete(it);
}


// yes-repl, no-consist: creation of FUTURE item is handled by the replication, and then the key is
//  later skipped (treated like an early iteration case).
TEST_F(BgIterationTest, missingFutureItem_eventual) {
    // Using DB1 so we have lots of buckets
    simpleDelItem(14); // Delete the item before iterator creation
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);

    expectReadKey(it, 0); // Items 1 & 2 are in queue (same bucket)

    c = getWriteClient(14, "xxx");
    simulateUnblockedWriteWithModification(c);

    expectReadKeySequence(it, 1, 2);

    expectReadReplication(it, c); // Here's the replication creating item 14

    expectReadKeySequence(it, 3, 13);
    // We expect item 14 to be skipped, because it was created by the earlier replication
    expectReadKey(it, LAST_ITEM);
    expectReadComplete(it);
}


/////////////////////////////////////////////////////
// TESTS RELATED TO EXPIRATION
// Expiration can be tricky.  When pre-evaluating a command with bgIteration_blockClientIfRequired,
//  a key might exist, but be ready for expiration.  Then, as the command executes, the key expires
//  and gets deleted before the write operation.  Consider SET K V.
//  In the unexpired case, this appears to bgIteration as a single SET command (which replaces the value).
//  In the expired case, bgIteration will receive a DEL followed by a SET.
//
// Another case is a READ command.  A read command won't cause the client to be blocked.  However,
//  if the key is expired, this will cause a DEL.  For consistent processing, this key might need to
//  be expedited so that it can be processed before it gets deleted.  In this case, the key is
//  unlinked from the main Valkey dictionary, but the actual deletion is deferred.
/////////////////////////////////////////////////////

TEST_F(BgIterationTest, expireKeys) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_NONE, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    expectReadKey(it, 1);

    // At this point, key 1 is active, key 2 is in queue.

    simulateExpiration(0);        // Past - we no longer care
    simulateExpirationOfInuse(2); // Current - it's inuse
    simulateExpiration(5);        // Future - we don't care (non-consistent)

    expectReadKeySequence(it, 2, 4);
    // key 5 has been deleted
    expectReadKeySequence(it, 6, LAST_ITEM);
    expectReadComplete(it);
}


TEST_F(BgIterationTest, expireKeys_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    expectReadKey(it, 1);

    // At this point, key 1 is active, key 2 is in queue.

    simulateExpiration(0);        // Past - we expect replication
    simulateExpirationOfInuse(2); // Current - it's inuse, but we expect replication
    simulateExpiration(5);        // Future - we don't care (non-consistent)

    expectReadKey(it, 2); // this was already queued

    expectReadReplicationDel(it, 0); // Past item should replicate
    expectReadReplicationDel(it, 2); // Current item should replicate
    // Item 5 is a future item and doesn't need to replicate

    expectReadKeySequence(it, 3, 4);
    // Item 5 has been deleted
    expectReadKeySequence(it, 6, LAST_ITEM);
    expectReadComplete(it);
}


TEST_F(BgIterationTest, expireKeys_start) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_START, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    expectReadKey(it, 1);

    // At this point, key 1 is active, key 2 is in queue.

    simulateExpiration(0);             // Past - we no longer care
    simulateExpirationOfInuse(2);      // Current - we must defer
    simulateExpirationWithExpedite(5); // Future - will become inuse and expedited for consistency

    expectReadKey(it, 5); // Expedited to front

    expectReadKeySequence(it, 2, 4);
    // Item 5 has been deleted
    expectReadKeySequence(it, 6, LAST_ITEM);
    expectReadComplete(it);
}


// Special case during a non-consistent iteration with replication and expiration.
//  1. A future key is created (and processed by its replication) - considered early iterated
//  2. Later the key is expired and deleted during command processing (causes DEL to be sent) - no longer early iterated
//  3. The key is recreated as part of the command processing (and this command was replicated) - again early iterated
//  4. Finally, when we iterate to the key, it shouldn't be sent, because it was replicated in step 3.
TEST_F(BgIterationTest, expireKeys_eventual_FutureKeyCreatedThenExpiredDuringSet) {
    simpleDelItem(8); // Start with a missing future item
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);

    expectReadKey(it, 0); // Get the iterator started

    c = getWriteClient(8, "xxx");
    simulateUnblockedWriteWithModification(c); // Not blocked because this is a future key (but we expect repl)

    // Now do it again, but break out the steps so that we can simulate an expiration
    simulateUnblockedWrite_inCall(c); // Shouldn't be blocked because this is a future key

    // Now, as the SET command tries to execute, simulate that the key is expired.
    //  First, the key should be physically removed and bgIteration_keyDelete called
    bgIteration_keyDelete(getDbFromItemNum(8), static_cast<sds>(objectGetVal(c->argv[1])));
    simpleDelItem(8); // Simulate the actual del (after bgIteration_keyDelete called)
    //  Then the replication for the delete occurs
    robj *argv[2];
    argv[0] = createStringObjectFromCString("DEL");
    argv[1] = c->argv[1];
    serverCommand *cmd = lookupCommandByCString("DEL");
    bgIteration_handleCommandReplication(getDbFromItemNum(8), cmd, 2, argv);
    decrRefCount(argv[0]);

    // Now the SET will run, re-creating the item (which is still a future item)
    // We need to duplicate the value because setKey() can reallocate it.
    robj *value = dupStringObject(c->argv[2]);
    setKey(c, c->db, c->argv[1], &(value), SETKEY_ADD_OR_UPDATE);

    // Finally, replication will be sent because this is creating a new key
    bgIteration_handleCommandReplication(getDbFromItemNum(8), c->cmd, c->argc, c->argv);
    server.in_call--;

    // Test that everything comes as expected
    expectReadKeySequence(it, 1, 2); // All one bucket - queued after key 0 read

    expectReadReplication(it, c);    // Repl from the first SET command
    expectReadReplicationDel(it, 8); // This is the expected replication of the DEL from expire
    expectReadReplication(it, c);    // Repl from the second SET command (recreating deleted key)

    expectReadKeySequence(it, 3, 7); // continue with normal iteration
    // KEY 8 SHOULD BE OMITTED - This was already replicated
    expectReadKeySequence(it, 9, LAST_ITEM);

    expectReadComplete(it);
}


// In this test, a future key is expedited.  Then it is expired by normal expiration processing.
// We expect to see replication of the delete, since it was early iterated.
TEST_F(BgIterationTest, expireKeys_eventual_ExpeditedKeyExpired) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0); // Also queues 1 & 2

    // This will be blocked, and key 7 expedited
    c = getWrite2KeysClient("sunionstore", 0, 7);
    simulateBlockedWrite(c, 2); // blocked on both 0 and 7

    expectReadKeyWithUnblock(it, 7, 0); // 7 expedited to front (unblocks 0)
    expectReadKeyWithUnblock(it, 1, 7); // 1 was already in queue (unblocks 7)

    simulateUnblockedWriteWithModification(c);

    // At this point,
    //  * item 2 is still in the queue
    //  * replication for the sunionstore is queued
    //  * item 7 is in an early iterated state

    // Now expire key 7.  We expect we will see replication (since 7 has been expedited)
    simulateExpiration(7);

    // Check queue...
    expectReadKey(it, 2);
    expectReadReplication(it, c);
    expectReadReplicationDel(it, 7);

    // and the rest
    expectReadKeySequence(it, 3, 6);
    // 7 is missing (expired)
    expectReadKeySequence(it, 8, LAST_ITEM);
    expectReadComplete(it);
}


// Active hash field expiry sends an HDEL outside of any client command.  The replication decision
// must be based on the key (not on the stale decision from the last client write).  Here the last
// client write was to a future key (so it did not replicate), but the HDEL is for a key which the
// iteration has already passed.  It must be replicated.
TEST_F(BgIterationTest, fieldExpiry_eventual_PassedKeyReplicated) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0); // Key 0 is now passed.  Keys 1 & 2 are queued.

    // A write to a future key does not replicate (leaves the replication decision "false")
    c = getWriteClient(6, "xxx");
    simulateUnblockedWriteWithModification(c);

    simulateFieldExpiry(0);

    expectReadKeySequence(it, 1, 2);
    expectReadReplicationHdel(it, 0);
    expectReadKeySequence(it, 3, 5);
    expectReadKey(it, 6, "xxx"); // The future write is seen by the scan
    expectReadKeySequence(it, 7, LAST_ITEM);
    expectReadComplete(it);
}


// Same as above, but the HDEL is for a key which has not been reached yet.  It must NOT be
// replicated, even though the last client write did replicate.  The iteration will send the key in
// its current state.
TEST_F(BgIterationTest, fieldExpiry_eventual_FutureKeyNotReplicated) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    expectReadKey(it, 1); // Key 0 is now a past key which is no longer in use

    // A write to a past key replicates (leaves the replication decision "true")
    c = getWriteClient(0, "xxx");
    simulateUnblockedWriteWithModification(c);

    simulateFieldExpiry(8);

    expectReadKey(it, 2);
    expectReadReplication(it, c); // Only the SET is replicated
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
}


// An expedited (early iterated) key counts as passed, even though the scan hasn't reached it.
TEST_F(BgIterationTest, fieldExpiry_eventual_ExpeditedKeyReplicated) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0); // Also queues 1 & 2

    c = getWrite2KeysClient("sunionstore", 0, 7);
    simulateBlockedWrite(c, 2); // blocked on both 0 and 7
    expectReadKeyWithUnblock(it, 7, 0);
    expectReadKeyWithUnblock(it, 1, 7);
    simulateUnblockedWriteWithModification(c);

    // A write to a future key leaves the replication decision "false"
    client *c2 = getWriteClient(9, "xxx");
    simulateUnblockedWriteWithModification(c2);
    freeTestClient(c2);

    simulateFieldExpiry(7);

    expectReadKey(it, 2);
    expectReadReplication(it, c);
    expectReadReplicationHdel(it, 7);
    expectReadKeySequence(it, 3, 6);
    expectReadKey(it, 8);        // 7 was already sent
    expectReadKey(it, 9, "xxx"); // The future write is seen by the scan
    expectReadKeySequence(it, 10, LAST_ITEM);
    expectReadComplete(it);
}


// The last client write created a new (missing) future key, which was sent early.  Its missing-key
// list is still set when the field expiry HDEL arrives.  The HDEL is not part of that write, so it
// must not consume that list again (which would try to expedite the new key a second time).
TEST_F(BgIterationTest, fieldExpiry_eventual_AfterNewKeyWrite) {
    simpleDelItem(14); // Delete the item before iterator creation
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0); // Items 1 & 2 are in queue (same bucket)

    // A write creating a missing future key replicates (leaves the replication decision "true")
    c = getWriteClient(14, "xxx");
    simulateUnblockedWriteWithModification(c);

    simulateFieldExpiry(8); // Not reached yet, so the HDEL is not replicated

    expectReadKeySequence(it, 1, 2);
    expectReadReplication(it, c); // Only the SET creating item 14 is replicated
    expectReadKeySequence(it, 3, 13);
    expectReadKey(it, LAST_ITEM); // 14 was created by the earlier replication
    expectReadComplete(it);
}


/////////////////////////////////////////////////////
// THE REMAINING TESTS ARE GENERAL / UNCATEGORIZED
/////////////////////////////////////////////////////

// Iteration can be terminated from the main thread or from the child client.
//  This tests termination driven from the main thread.
TEST_F(BgIterationTest, earlyTerminationFromMain) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_NONE, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);

    // At this point, keys 1 & 2 are in queue.  A termination should release those keys.
    bool blocked1 = true;
    bool blocked2 = true;
    // We expect no general unblocks, we account for each specific unblock below.
    EXPECT_CALL(mock, unblockClientsInUseOnKey(_)).Times(0);
    // We should expect to see unblock called for items 1 & 2, as they are released from the queue.
    EXPECT_CALL(mock, unblockClientsInUseOnKey(robjEqualsStr(keyStr(1))))
        .WillOnce(Assign(&blocked1, false));
    EXPECT_CALL(mock, unblockClientsInUseOnKey(robjEqualsStr(keyStr(2))))
        .WillOnce(Assign(&blocked2, false));
    bgIteratorTerminate(it); // queues the items for release
    EXPECT_TRUE(bgIteratorIsTerminating(it));
    bgIteration_feedIterators(); // actually performs the release
    EXPECT_FALSE(blocked1);
    EXPECT_FALSE(blocked2);

    bool blocked0 = true;
    EXPECT_CALL(mock, unblockClientsInUseOnKey(robjEqualsStr(keyStr(0))))
        .WillOnce(Assign(&blocked0, false));
    bgIteratorItem *item = bgIteratorRead(it);
    EXPECT_FALSE(blocked0);
    EXPECT_EQ(item->type, BGITERATOR_ITEM_TERMINATED);

    bgIteratorClose(it); // background thread completes the termination

    EXPECT_EQ(cleanupCount, 0);
    bgIteration_feedIterators(); // main thread, cleans up iterator and calls cleanup function
    EXPECT_EQ(cleanupCount, 1);
    EXPECT_TRUE(cleanupTerminated);
}


// Iteration can be terminated from the main thread or from the child client.
//  This tests termination driven from the child client (the background thread).
TEST_F(BgIterationTest, earlyTerminationFromChild) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_NONE, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);

    // At this point, keys 1 & 2 are in queue.  A termination should release those keys.
    bgIteratorClose(it); // background thread initiates the termination
    EXPECT_TRUE(bgIteratorIsTerminating(it));

    bool blocked0 = true;
    bool blocked1 = true;
    bool blocked2 = true;
    // Expecting no extra unblocks
    EXPECT_CALL(mock, unblockClientsInUseOnKey(_)).Times(0);
    // We expect item 0 (the in progress item) to be released
    EXPECT_CALL(mock, unblockClientsInUseOnKey(robjEqualsStr(keyStr(0))))
        .WillOnce(Assign(&blocked0, false));
    // We expect items 1-4 (the queued items) to be released
    EXPECT_CALL(mock, unblockClientsInUseOnKey(robjEqualsStr(keyStr(1))))
        .WillOnce(Assign(&blocked1, false));
    EXPECT_CALL(mock, unblockClientsInUseOnKey(robjEqualsStr(keyStr(2))))
        .WillOnce(Assign(&blocked2, false));
    bgIteration_feedIterators();
    EXPECT_FALSE(blocked0);
    EXPECT_FALSE(blocked1);
    EXPECT_FALSE(blocked2);
    EXPECT_EQ(cleanupCount, 1);
    EXPECT_TRUE(cleanupTerminated);
}


// The main thread may terminate an iterator that its client has already closed (e.g. a forkless
//  save cancelled after the background thread has failed).  The items released by the termination
//  are then returned behind ITER_CLOSED.
TEST_F(BgIterationTest, earlyTerminationFromMainAfterChildClose) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_NONE, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    expectReadKey(it, 1);
    simulateFlushDB(0, 1); // queues a FLUSHDB barrier item
    bgIteratorStatus status;
    bgIteratorGetStatus(it, &status);
    EXPECT_EQ(status.flushdb_queued, 1u);

    bgIteratorClose(it);     // background thread initiates the termination
    bgIteratorTerminate(it); // main thread terminates before receiving ITER_CLOSED

    bgIteration_feedIterators();
    EXPECT_EQ(cleanupCount, 1);
    EXPECT_TRUE(cleanupTerminated);
}


// Edge case.  Executing a command (like SUNIONSTORE) which REPLACES the first key and reads the
//  second key.  In this case, bgIteration will get notified of the key deletion during execution of
//  SETUNIONSTORE.  Given that both keys are in the future (not iterated yet), we'll allow the
//  command to execute, unblocked.  We won't replicate as we'll pick up the key when we get to it.
TEST_F(BgIterationTest, writeWith2Keys_eventual_keyDeletedDuringSetReplace) {
    // Using DB1 so we have lots of buckets
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKeySequence(it, 0, 8); // 9 is in queue

    // Write command that has 2 keys. 1 existing key that we write to and 1 dependant future key.
    c = getWrite2KeysClient("sunionstore", 12, 13);

    simulateUnblockedWrite_inCall(c);

    // Now the call to keyDelete happens
    sds sdskey = sdsnew(keyStr(12));
    bgIteration_keyDelete(getDbFromItemNum(12), sdskey);
    sdsfree(sdskey);
    simpleDelItem(12); // So simulate the actual del

    // Now the write will run, re-creating the item (which is still a future item)
    const char *const newValueStr = "new value";
    robj *newValueRobj = createStringObjectFromCString(newValueStr);
    setKey(c, c->db, c->argv[1], &newValueRobj, SETKEY_ADD_OR_UPDATE);

    // Finally, we are letting bgIteration know that the write command was executed
    bgIteration_handleCommandReplication(getDbFromItemNum(12), c->cmd, c->argc, c->argv);
    server.in_call--;

    // Since the write command was not replicated, we expect all the keys to be read in the normal
    //  order from the dictionary.
    expectReadKeySequence(it, 9, 11);
    expectReadKey(it, 12, newValueStr);
    expectReadKeySequence(it, 13, LAST_ITEM);

    expectReadComplete(it);
}


// Edge case.  When we have a new key which is created by a command, AND replication is enabled, we
//  expect that we will replicate the command rather than serializing the key/value later.  As an
//  example, consider SUNIONSTORE A B.  We want to create A by replicating the command.  We don't
//  want to have to process A as a key later on.  But in this case, we can't run the command until
//  B has been sent.  We expect the command to be blocked while we send B.
TEST_F(BgIterationTest, writeWith2Keys_eventual_setNewKey_DependantFuture) {
    // Using DB1 so we have lots of buckets
    simpleDelItem(12); // Deleting key 12 to then create it with a write command
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKeySequence(it, 0, 8); // 9 is in queue

    // Write command that has 2 keys. 1 new key and 1 dependant future key.
    c = getWrite2KeysClient("sunionstore", 12, 13);

    // We are simulating a new key in the dict. This command should block on the dependant key.
    // This adds key 13 in the queue since the command depends on it.
    simulateBlockedWrite(c);

    // Key 13 is processed out of order since the write depends on it.  It was expedited to the
    //  front because there are no barrier events in the queue.
    expectReadKey(it, 13);

    // Key 9 was already in the queue.  Reading key 9 will unblock key 13, allowing us to write.
    expectReadKey(it, 9);

    // Now that key 13 was processed and released by the iterator, the write command can be executed.
    simulateUnblockedWriteWithModification(c);

    // Key 10 was queued when we read key 9
    expectReadKey(it, 10);

    // The replication of the write command was enqueued after key 11
    expectReadReplication(it, c);

    expectReadKey(it, 11);

    // We shouldn't see key 12 - as that was processed via replication.
    // We shouldn't see key 13 - as that was expedited earlier

    // Now resuming processing of dict entries
    expectReadKeySequence(it, 14, LAST_ITEM);

    expectReadComplete(it);
}


// A new key is being created, but is dependent on another key which has already been processed.
//  In this case, the command shouldn't be blocked.
TEST_F(BgIterationTest, writeWith2Keys_eventual_setNewKey_DependantPast) {
    // Using DB1 so we have lots of buckets
    simpleDelItem(12); // Deleting key 12 to then create it with a write command
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);

    expectReadKeySequence(it, 0, 9); // 10 is in queue, done with 8

    // Write command that has 2 keys. 1 new key and 1 dependant past key.
    c = getWrite2KeysClient("sunionstore", 12, 8);

    // We are simulating a new key in the dict.
    // This command should not block since the dependant key has already been processed.
    simulateUnblockedWriteWithModification(c);

    // Key 10 was put in the queue before the write
    expectReadKey(it, 10);

    expectReadReplication(it, c);

    expectReadKey(it, 11);

    // Key 12 should be missing - it was processed by replication

    expectReadKeySequence(it, 13, LAST_ITEM);
    expectReadComplete(it);
}


// A new key is being created, and has dependencies on 2 other keys - one already processed, one not.
//  In this case, the command should be blocked so that the future key can be sent first.
TEST_F(BgIterationTest, writeWith3Keys_eventual_setNewKey_1DependantPast1DependantFuture) {
    // Using DB1 so we have lots of buckets
    simpleDelItem(12); // Deleting key 12 to then create it with a write command
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);

    expectReadKeySequence(it, 0, 9); // 8 has been returned, 9 is active, 10 is in queue

    // Write command that has 1 new key and 2 dependencies (past/future)
    c = getWrite3KeysClient("sunionstore", 12, 8, 13);

    // The write should be blocked, so that item 13 can be processed.
    simulateBlockedWrite(c);

    expectReadKey(it, 13); // 13 was expedited to the front (no barrier events in queue)

    EXPECT_CALL(mock, unblockClientsInUseOnKey(robjEqualsStr(keyStr(13)))).Times(1);
    expectReadKey(it, 10); // 10 was already in queue (releases 13)

    simulateUnblockedWriteWithModification(c);

    expectReadKey(it, 11);

    expectReadReplication(it, c);

    expectReadKeySequence(it, 14, LAST_ITEM);
    expectReadComplete(it);
}


// Test an edge case with the same (future) key being repeated in the command, like:
//  SUNIONSTORE A B B
// In this test, A is a previously handled key, and B is a future key.  We expect the future key B to
//  be expedited (once).
TEST_F(BgIterationTest, writeWith3Keys_eventual_repeatedKey_1DependantPast1RepeatedFuture) {
    // Using DB1 so we have lots of buckets
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);

    expectReadKeySequence(it, 0, 9); // We're done with 8, and 10 is in queue

    // Write command that has 3 keys. 1 past key and 1 repeated key in the future.
    c = getWrite3KeysClient("sunionstore", 8, 12, 12);

    // This command should block because 12 needs to be expedited.
    simulateBlockedWrite(c);

    expectReadKey(it, 12); // expedited to the front (no barrier events)

    expectReadKey(it, 10); // was already in queue, releases 12 (unblocking the command)

    // Now that key 12 was processed and released by the iterator, the write command can be executed.
    simulateUnblockedWriteWithModification(c);

    expectReadKey(it, 11); // was already in queue since reading key 10

    expectReadReplication(it, c);

    // Now resuming processing of dict entries.
    expectReadKeySequence(it, 13, LAST_ITEM);
    expectReadComplete(it);
}


/* Tests the replication of a write command that creates a new key and depends on a
 * future key which is duplicated in the command. */
TEST_F(BgIterationTest, writeWith3Keys_eventual_repeatedKey_1newKey1RepeatedFuture) {
    simpleDelItem(3); // Deleting key 3 to then create it with a write command
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    // At this point, keys 1 & 2 are in queue.

    // Write command that has 3 keys. 1 new key and 1 repeated key in the future.
    c = getWrite3KeysClient("sunionstore", 3, 5, 5);

    // This command should block on key 5.
    // This adds key 5 in the queue because:
    // - the command depends on key 5 which hasn't been processed yet
    // - the command creates a new key (key 3).
    simulateBlockedWrite(c);

    // Key 5 is expedited to the front because there are no barrier events in queue
    expectReadKey(it, 5);

    expectReadKey(it, 1); // was already in queue - releases the expedited key 5

    // Now that key 5 was processed and released by the iterator, the write command can be executed.
    simulateUnblockedWriteWithModification(c);

    expectReadKey(it, 2); // was already in queue

    expectReadReplication(it, c);

    // Now resuming processing of dict entries.
    expectReadKey(it, 4);
    // Key 5 was handled earlier
    expectReadKeySequence(it, 6, LAST_ITEM);
    expectReadComplete(it);
}


/* A command modifying an in-progress key, but dependent on a future (repeated) key. */
TEST_F(BgIterationTest, writeWith3Keys_start_repeatedKey_1DependantPast1RepeatedFuture) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_START, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    // At this point, keys 1 & 2 are in queue.

    // Write command that has 3 keys. 0 is in progress.  4 is still future.
    // How BLPOP works exactly is not relevant to bgIterator, we just chose BLPOP because it's a
    //  multi-key command that (potentially) modifies all of its keys (ie is not CMD_WRITE_FIRSTKEY_ONLY).
    c = getWriteMultiKeysClient("blpop", 0, {4, 4, 0});

    // This command should block on 2 keys (0 and 4), since:
    //  - key 0 is in use by the iterator (still in the queue since it has not been processed by the consumer yet)
    //  - key 4 is in the future
    // This adds key 4 in the queue since the command depends on it and it hasn't been processed yet.
    simulateBlockedWrite(c, 2);

    // Key 4 is processed out of order since the write depends on it.
    // Key 4 is processed before key 1 even though key 1 was already in the queue
    //  because key 4 was enqueued as a priority item with a no-replication iterator.
    // Reading key 4 will release key 0 - releasing that lock on the command
    EXPECT_CALL(mock, unblockClientsInUseOnKey(robjEqualsStr(keyStr(0)))).Times(1);
    expectReadKey(it, 4); // This unblocks key 0

    EXPECT_CALL(mock, unblockClientsInUseOnKey(robjEqualsStr(keyStr(4)))).Times(1);
    expectReadKey(it, 1); // this was already in queue (releases key 4)

    // Now that keys 4 and 0 were processed and released by the iterator, the write command can be executed.
    simulateUnblockedWriteWithModification(c);

    expectReadKeySequence(it, 2, 3);

    // 4 is skipped because it was already expedited

    expectReadKeySequence(it, 5, LAST_ITEM);
    expectReadComplete(it);
}


/* Test that creates a new key, repeating the future key in the command. */
TEST_F(BgIterationTest, writeWith3Keys_repeatedKey_1repeatedNewKey) {
    simpleDelItem(6); // Deleting key 6 to then create it with a write command
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_NONE, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    // Getting started
    expectReadKeySequence(it, 0, 3);
    // Now, 0,1,2 are in the past.  3 is being processed, and 4 is in queue.

    // Write command that has 3 keys. 1 new repeated key and 1 key in the past.
    // How BLPOP works exactly is not relevant to bgIterator, we just chose BLPOP because it's a
    //  multi-key command that (potentially) modifies all of its keys (ie is not CMD_WRITE_FIRSTKEY_ONLY).
    c = getWriteMultiKeysClient("blpop", 6, {0, 6, 0});

    // The write command is not blocked since key 0 & 6 are not in use, and no consistency requirements
    simulateUnblockedWriteWithModification(c);

    // Keys 2, 3 are next in the queue (it was put in the queue at the same time as key 1).
    expectReadKeySequence(it, 4, 5);

    // There are no consistency requirements - so the new key should just be iterated.
    // Key 6 is now in the dict with the value of key 0.
    expectReadKey(it, 6, keyStr(0));

    // Processing the rest of the dict entries.
    expectReadKeySequence(it, 7, LAST_ITEM);
    expectReadComplete(it);
}


/* In this test, the COPY command is copying from one DB to another.  We will create the
 *  same key in both DBs.  We make sure that the proper key is created via replication, and
 *  the proper key is created by iteration. */
TEST_F(BgIterationTest, copyHandlesProperDb_eventual) {
    // NOTE:  Adding H0 to dict 1.  Now there is a H0 in both dict 0 and dict 1.
    addKeyToDb(1, "H0", "H0");

    // The test:
    //  We will simulate (with DB0 selected): COPY B1 H0 DB 1 REPLACE
    //  This will overwrite DB1:H0 that was created above.
    //  Since DB0:B1 is already in queue, we need to expedite the target (DB1:H0) as well
    //  After DB1:H0 is "overwritten", it should be marked early iterate.
    //  We expect DB0:H0 to NOT be marked early iterate, and should get processed normally.

    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0); // B0
    // At this point, keys 1(B1) & 2(B2) are in queue.

    // COPY B1 H0 DB 1 REPLACE
    c = static_cast<client *>(zcalloc(sizeof(client)));
    c->cmd = lookupCommandByCString("copy");
    c->db = server.db[0];
    c->argc = 6;
    c->argv = static_cast<robj **>(zcalloc(sizeof(robj *) * c->argc));
    c->argv[0] = createStringObjectFromCString(c->cmd->fullname);
    c->argv[1] = createStringObjectFromCString("B1");
    c->argv[2] = createStringObjectFromCString("H0");
    c->argv[3] = createStringObjectFromCString("DB");
    c->argv[4] = createStringObjectFromCString("1");
    c->argv[5] = createStringObjectFromCString("REPLACE");

    // This should block on 2 keys.  DB0:B1 is in queue.  DB1:H0 needs to be expedited.
    simulateBlockedWrite(c, 2);

    // With no barrier events in queue, DB1:H0 gets moved to the front
    // Queue is now 0:B0 (in progress), 1:H0 (expedited to front), 0:B1 (was in queue), 0:B2 (was in queue)
    expectReadDbKeyValue(it, 1, "H0", "H0");

    expectReadKey(it, 1); // DB0:B1 (was already in queue)
    expectReadKey(it, 2); // DB0:B2 (was already in queue) - releases B1, unblocking the command (queues key 3 & 4)

    simulateUnblockedWrite_inCall(c); // We shouldn't be blocked this time

    // Now, we'll simulate the actual activity of the COPY.  DB1:H0 will be deleted in order to
    //  be overwritten.
    sds sdskey = sdsnew("H0");
    bgIteration_keyDelete(1, sdskey); // bgIteration would be signaled about the deletion
    sdsfree(sdskey);
    // At this point the key would actually be deleted and recreated by COPY (no need to actually do this)

    // And finally the replication (this should queue replication)
    bgIteration_handleCommandReplication(c->db->id, c->cmd, c->argc, c->argv);
    server.in_call--;

    expectReadKey(it, 3);
    expectReadKey(it, 4); // Queued along with key 3

    expectReadReplication(it, c); // This is the new replication (creating DB1:H0)

    // The rest should be normal.  We shouldn't see DB1:E0 as it was recreated by replication
    expectReadKeySequence(it, 5, LAST_ITEM);
    expectReadComplete(it);
}


// Check that termination with replication in queue works OK.
TEST_F(BgIterationTest, terminateWithReplication) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    expectReadKey(it, 1); // makes sure we are done with key 0 (don't want to block)

    c = getWriteClient(0, "xxx");
    simulateUnblockedWriteWithModification(c); // Should replicate

    bgIteratorTerminate(it);

    bgIteratorItem *item = bgIteratorRead(it);
    ASSERT_EQ(item->type, BGITERATOR_ITEM_TERMINATED);

    bgIteratorClose(it); // background thread completes the termination

    bgIteration_feedIterators(); // main thread, cleans up iterator and calls cleanup function
    EXPECT_EQ(cleanupCount, 1);
    EXPECT_TRUE(cleanupTerminated);
}


// SWAPDB tests - Get ready for the mind-bend...

/* In the non-consistent iterator (without replication), items are identified with the DBID at
 *  the time they are placed into the queue.  The SWAPDB event signals the change to the
 *  iterating process - and this is properly sequenced with the DB info for each item. */
TEST_F(BgIterationTest, swapDB) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_NONE, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    bgIteratorStatus status;

    expectReadKey(it, 0);
    // Keys 1 & 2 are in queue

    simulateSwapDB(0, 1); // The swap event will be queued after item 2
    bgIteratorGetStatus(it, &status);
    EXPECT_EQ(status.swapdb_queued, 1u);
    EXPECT_EQ(status.swapdb_processed, 0u);

    expectReadKey(it, 1); // These were already in queue,
    expectReadKey(it, 2); //  ... and the iteration client hasn't seen the swap yet

    expectReadSwapDB(it, 0, 1);
    bgIteratorGetStatus(it, &status);
    EXPECT_EQ(status.swapdb_queued, 1u);
    EXPECT_EQ(status.swapdb_processed, 0u); // still processing it...

    // Since we've seen the swap event, items now have the new DBID

    expectReadDbKeyValue(it, 1, keyStr(3), keyStr(3)); // item 3 should show in DB1
    bgIteratorGetStatus(it, &status);
    EXPECT_EQ(status.swapdb_queued, 1u);
    EXPECT_EQ(status.swapdb_processed, 1u); // done processing the swapdb

    // Keys 4 is in the queue - let's swap back!
    simulateSwapDB(1, 0); // The swap event will be queued after item 4
    bgIteratorGetStatus(it, &status);
    EXPECT_EQ(status.swapdb_queued, 2u); // 2nd one queued
    EXPECT_EQ(status.swapdb_processed, 1u);

    expectReadDbKeyValue(it, 1, keyStr(4), keyStr(4)); // item 4 should still show in DB1

    expectReadSwapDB(it, 1, 0); // Now the iterator knows about the 2nd swap
    bgIteratorGetStatus(it, &status);
    EXPECT_EQ(status.swapdb_queued, 2u);
    EXPECT_EQ(status.swapdb_processed, 1u); // still processing it...

    // Since we've seen the second swap, items should now show with their original DB

    expectReadKey(it, 5);
    bgIteratorGetStatus(it, &status);
    EXPECT_EQ(status.swapdb_queued, 2u);
    EXPECT_EQ(status.swapdb_processed, 2u); // done processing all swaps

    expectReadKeySequence(it, 6, LAST_ITEM);
    expectReadComplete(it);
}


/* In the consistent iterator (without replication) all items are presented to the iterating
 * process using the DBID at the time of the iterator creation.  No changes are evident.
 * Swap events are not presented to the iteration client. */
TEST_F(BgIterationTest, swapDB_start) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_START, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    // Keys 1 & 2 are in queue

    simulateSwapDB(0, 1); // The swap occurs, but the iterator sees no change

    expectReadKey(it, 1);
    expectReadKey(it, 2);
    expectReadKey(it, 3);

    // Heck, let's go crazy with those swaps...
    for (int itemNum = 4; itemNum <= LAST_ITEM; itemNum++) {
        simulateSwapDB(0, 1);
        expectReadKey(it, itemNum);
    }

    expectReadComplete(it);
}


/* In the non-consistent iterator WITH replication, items are identified with the DBID at the
 *  time they are placed into the queue.  The SWAPDB event signals the change to the iterating
 *  process - and this is properly sequenced with the DB info for each item. */
TEST_F(BgIterationTest, swapDB_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    // Keys 1 & 2 are in queue

    simulateSwapDB(0, 1); // The swap event will be queued after item 2

    expectReadKey(it, 1); // These were already in queue,
    expectReadKey(it, 2); //  ... and the iteration client hasn't seen the swap yet

    expectReadSwapDB(it, 0, 1);                // We should see a SWAPDB event
    bgIteratorItem *item = bgIteratorRead(it); // followed by the associated replication
    ASSERT_EQ(item->type, BGITERATOR_ITEM_REPLICATION);
    bgIteration_feedIterators();

    // Since we've seen the swap event, items now have the new DBID
    expectReadDbKeyValue(it, 1, keyStr(3), keyStr(3)); // item 3 is now in DB1

    // Key 4 is in the queue - let's swap back!
    simulateSwapDB(1, 0); // The swap event will be queued after item 4

    expectReadDbKeyValue(it, 1, keyStr(4), keyStr(4)); // Still appears as DB1

    expectReadSwapDB(it, 1, 0); // Now the iterator knows about the 2nd swap
    item = bgIteratorRead(it);
    ASSERT_EQ(item->type, BGITERATOR_ITEM_REPLICATION);
    bgIteration_feedIterators();

    expectReadKeySequence(it, 5, LAST_ITEM);
    expectReadComplete(it);
}

// There is no test for swapDB_YesReplication_YesConsistent because this configuration is not
//  permitted with multiple DBs (not permitted with swaps).


// FLUSHDB & FLUSHALL Tests

TEST_F(BgIterationTest, flushDB_flushAll) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_NONE, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    expectReadKey(it, 1);

    // key 1 is active in the iterator - this key won't be deallocated because of the refcount.
    // keys 2 is in queue - but will be returned to Valkey before the flush.  It is yanked
    //  back by Valkey and will not be seen by iterator.
    simulateFlushDB(-1, 1);

    bgIteratorItem *item = bgIteratorRead(it);
    ASSERT_EQ(item->type, BGITERATOR_ITEM_TERMINATED);

    bgIteratorClose(it); // background thread completes the termination

    bgIteration_feedIterators(); // main thread, cleans up iterator and calls cleanup function
    EXPECT_EQ(cleanupCount, 1);
    EXPECT_TRUE(cleanupTerminated);
}

TEST_F(BgIterationTest, flushDB_flushOne) {
    bgIterator *it1 = bgIteratorCreateFullScanIter("iter1", BGITERATOR_CONSISTENCY_NONE, NULL,
                                                   iteratorCleanupFn, PRIVDATA);
    bgIterator *it2 = bgIteratorCreateFullScanIter("iter2", BGITERATOR_CONSISTENCY_START, NULL,
                                                   iteratorCleanupFn, PRIVDATA);
    bgIteratorStatus status;

    // The test flushes DB0.  This is half the data.  Since <= half, a non-consistent iterator is
    //  allowed to proceed.  But the consistent iterator will be terminated.

    expectReadKey(it1, 0);
    expectReadKey(it2, 0);
    expectReadKey(it1, 1);
    expectReadKey(it2, 1);

    // key 1 is active in the iterator - this key won't be deallocated because of the refcount.
    // keys 2 is in queue - but will be returned to Valkey before the flush.  These are yanked
    //  back by Valkey and will not be seen by iterator.
    simulateFlushDB(0, 1);
    bgIteratorGetStatus(it1, &status);
    EXPECT_EQ(status.flushdb_queued, 1u);
    EXPECT_EQ(status.flushdb_processed, 0u);

    // Testing the non-consistent one continues...
    // Everything already on the iterator queue should be preserved (deleted from the DB).
    //  Keys 2 is already queued (and preserved).
    expectReadKey(it1, 2);

    // Read the flushdb item on iterator 1.
    bgIteratorItem *item = bgIteratorRead(it1);
    ASSERT_EQ(item->type, BGITERATOR_ITEM_FLUSHDB);
    ASSERT_EQ(item->dbid, 0);
    bgIteratorGetStatus(it1, &status);
    EXPECT_EQ(status.flushdb_queued, 1u);
    EXPECT_EQ(status.flushdb_processed, 0u); // still processing it

    // And iterator 1 keeps processing with the 2nd DB
    expectReadKey(it1, ITEMS_PER_DB);
    bgIteratorGetStatus(it1, &status);
    EXPECT_EQ(status.flushdb_queued, 1u);
    EXPECT_EQ(status.flushdb_processed, 1u); // done with all flushdb's

    expectReadKeySequence(it1, ITEMS_PER_DB + 1, LAST_ITEM);
    expectReadComplete(it1);
    EXPECT_EQ(cleanupCount, 1);
    EXPECT_FALSE(cleanupTerminated);

    // But the consistent iterator should be terminated
    item = bgIteratorRead(it2);
    ASSERT_EQ(item->type, BGITERATOR_ITEM_TERMINATED);
    bgIteratorClose(it2);        // background thread completes the termination
    bgIteration_feedIterators(); // main thread, cleans up iterator and calls cleanup function
    EXPECT_EQ(cleanupCount, 2);
    EXPECT_TRUE(cleanupTerminated);
}


/* The client stops reading at COMPLETE, so a limited FLUSHDB must not queue
 * another item behind it. */
TEST_F(BgIterationTest, flushDB_flushOneAfterComplete) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_NONE, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    bgIteratorStatus status;

    expectReadKeySequence(it, 0, LAST_ITEM);
    bgIteration_feedIterators(); // COMPLETE is queued
    bgIteratorItem *item = bgIteratorRead(it);
    EXPECT_EQ(item->type, BGITERATOR_ITEM_COMPLETE);

    simulateFlushDB(0);
    bgIteratorGetStatus(it, &status);
    EXPECT_EQ(status.flushdb_queued, 0u);

    bgIteratorClose(it);
    bgIteration_feedIterators();
    EXPECT_EQ(cleanupCount, 1);
    EXPECT_FALSE(cleanupTerminated);
}

/* FLUSHDB must not queue an item behind COMPLETE before the client reads it. */
TEST_F(BgIterationTest, flushDB_flushOneBeforeCompleteRead) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_NONE, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    bgIteratorStatus status;

    expectReadKeySequence(it, 0, LAST_ITEM);
    bgIteration_feedIterators(); // COMPLETE is queued, but not read yet

    simulateFlushDB(0);
    bgIteratorGetStatus(it, &status);
    EXPECT_EQ(status.flushdb_queued, 0u);

    bgIteratorItem *item = bgIteratorRead(it);
    EXPECT_EQ(item->type, BGITERATOR_ITEM_COMPLETE);
    bgIteratorClose(it);
    bgIteration_feedIterators();
    EXPECT_EQ(cleanupCount, 1);
    EXPECT_FALSE(cleanupTerminated);
}

/* A limited FLUSHDB must not queue an item after the iterator is terminated. */
TEST_F(BgIterationTest, flushDB_flushOneAfterTerminate) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_NONE, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    bgIteratorStatus status;

    expectReadKey(it, 0);
    bgIteratorTerminate(it);
    bgIteratorItem *item = bgIteratorRead(it);
    EXPECT_EQ(item->type, BGITERATOR_ITEM_TERMINATED);

    simulateFlushDB(0);
    bgIteratorGetStatus(it, &status);
    EXPECT_EQ(status.flushdb_queued, 0u);

    bgIteratorClose(it);
    bgIteration_feedIterators();
    EXPECT_EQ(cleanupCount, 1);
    EXPECT_TRUE(cleanupTerminated);
}

/* FLUSHALL must not turn a completed iterator into a terminated one. */
TEST_F(BgIterationTest, flushDB_flushAllBeforeCompleteRead) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_NONE, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    bgIteratorStatus status;

    expectReadKeySequence(it, 0, LAST_ITEM);
    bgIteration_feedIterators(); // COMPLETE is queued, but not read yet

    simulateFlushDB(-1);
    bgIteratorGetStatus(it, &status);
    EXPECT_EQ(status.flushdb_queued, 0u);

    bgIteratorItem *item = bgIteratorRead(it);
    EXPECT_EQ(item->type, BGITERATOR_ITEM_COMPLETE);
    bgIteratorClose(it);
    bgIteration_feedIterators();
    EXPECT_EQ(cleanupCount, 1);
    EXPECT_FALSE(cleanupTerminated);
}


/* A multi with one future and one past key must expedite and replicate. */
TEST_F(BgIterationTest, multiTwoKeysFirstFuture) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);

    expectReadKey(it, 0); // Causes keys 1 & 2 to be queued (same bucket)
    expectReadKey(it, 1); // Causes key 0 to be released

    // Now, B0(0) is in the past.  H0(5) is in the future.  R0(11) [in DB1] is also future.

    /* For a non-consistent iteration, with replication...
     * Normally, H0 (future) wouldn't need to expedite - we'd just modify it in place (without
     * replication and iterate on it later.  But, in this case, since it's wrapped in a multi, with
     * B0 (past) - we need to expedite H0 so that the multi can all be handled in the same way.
     * Key R0(11) [DB1] just makes thing a little trickier. */
    c = getMultiClient("SET B0 xxx; SET H0 xxx; SELECT 1; SET R0 xxx");

    // The EXEC should block on 2 keys, because H0(5) & R0(11) should be expedited
    simulateBlockedWrite(c, 2);

    // Since there were no barrier events in the queue, these 2 get moved to the front.
    // Note - it would be logically OK if these 2 were reversed, but this is how the current algorithm works.
    expectReadKey(it, 5);  // Key 5 (H0) was expedited
    expectReadKey(it, 11); // Key 11 (R0) was expedited

    expectReadKey(it, 2); // (was already in queue)

    // We don't need to actually simulate the multi.  Just checking that the keys were expedited.

    // and clean up the rest...
    expectReadKeySequence(it, 3, 4);
    // Key 5 was already read above (expedited)
    expectReadKeySequence(it, 6, 10);
    // Key 11 was already read above (expedited)
    expectReadKeySequence(it, 12, LAST_ITEM);
    expectReadComplete(it);
}

// Multi blocking on future items.  Consistent.
TEST_F(BgIterationTest, multiBlocksOnFutureKey) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_START, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    // Keys 1 & 2 are in queue

    // Since there's no replication, an expedited key will be moved to the front of the queue.
    // Let's fake a modification to key 6 (H1)
    // Dummy up a MULTI...
    c = getMultiClient("SET H1 xxx");

    // Since this is consistent, we will block the client, disallowing the write.
    simulateBlockedWrite(c);

    // H1 (key 6) will be expedited to the front of the queue (because no replication)
    expectReadKey(it, 6);

    // Now that we've read key 6, key 0 (B0) is passed and should not block
    freeTestClient(c);
    c = getMultiClient("SET B0 xxx");
    simulateUnblockedWrite_inCall(c);
    server.in_call--;

    // and clean up the rest...
    expectReadKeySequence(it, 1, 5);
    expectReadKeySequence(it, 7, LAST_ITEM);
    expectReadComplete(it);
}


// Scenario.  We have a multi that doesn't need to be replicated because all of the keys exist
//  but are all future keys.  Note that missing keys are considered already-iterated, so all
//  must exist for this test.  Then:
//   - we delete a key
//   - we re-create the deleted (future) key - normally this would be replicated
//   - we access another (future) key - we don't expect to get blocked!
TEST_F(BgIterationTest, multiNotReplicatedButDelRecreateAccess) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    // Keys 1 & 2 are in queue

    c = getMultiClient("DEL H1; SET H1 xxx; SET H2 yyy");
    // Now let's process the multi.  Since H1 & H2 are both future (existing) items, we shouldn't
    //  block or replicate.
    simulateUnblockedWrite_inCall(c); // the EXEC

    // Simulate the DEL H1
    server.in_exec = 1; // Simulate actual execution of the MULTI/EXEC

    advanceMultiClientToCommand(c, 0); // DEL H1
    EXPECT_CALL(mock, blockClientInUseOnKeys(c, _, _)).Times(0);
    bool blocked = bgIteration_blockClientIfRequired(c);
    EXPECT_FALSE(blocked);

    sds delKey = sdsnew(keyStr(6));
    bgIteration_keyDelete(0, delKey);
    sdsfree(delKey);
    simpleDelItem(6); // H1

    bgIteration_handleCommandReplication(c->db->id, c->cmd, c->argc, c->argv); // shouldn't replicate

    // Simulate SET H1 - the key doesn't exist, and would normally replicate and mark early iterate,
    //  but this is in a transaction, and we are not replicating this transaction.
    advanceMultiClientToCommand(c, 1); // SET H1 xxx
    simulateUnblockedWriteWithModification(c);

    // Now write to another existing future key - this should work if we weren't confused by the DEL
    advanceMultiClientToCommand(c, 2); // SET H2 yyy
    simulateUnblockedWriteWithModification(c);
    server.in_exec = 0;
    server.in_call--;

    // Now we can continue iterating, and we should pick up keys 1...  (and no replication!)
    expectReadKeySequence(it, 1, 5);
    expectReadKey(it, 6, "xxx");
    expectReadKey(it, 7, "yyy");
    expectReadKeySequence(it, 8, LAST_ITEM);
    expectReadComplete(it);
}


// A replicated MULTI/EXEC that creates a new (future) key.  This mirrors the sequence that
//  server.c produces for "MULTI; SET W0 xxx; EXEC" during an eventual (forkless full sync) iteration:
//   - call(EXEC)   -> bgIteration_blockClientIfRequired(EXEC)
//   - call(SET)    -> bgIteration_blockClientIfRequired(SET), then the SET executes
//   - alsoPropagate(SET) -> propagateToBgIteration() sends MULTI, then SET
//   - afterCommand -> propagatePendingCommands() -> propagateToBgIteration(-1) sends EXEC
//  The new key must be added to early_iterate_entries exactly once.
TEST_F(BgIterationTest, multiCreatesNewKey_eventual) {
    simpleDelItem(14); // W0 (DB1) doesn't exist before iteration
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0); // Items 1 & 2 are in queue (same bucket)

    c = getMultiClient("SET W0 xxx", 1);
    int dbid = c->db->id;
    simulateUnblockedWrite_inCall(c); // the EXEC

    server.in_exec = 1;
    advanceMultiClientToCommand(c, 0); // SET W0 xxx
    EXPECT_CALL(mock, blockClientInUseOnKeys(c, _, _)).Times(0);
    bool blocked = bgIteration_blockClientIfRequired(c);
    EXPECT_FALSE(blocked);
    server.in_call++;
    robj *value = dupStringObject(c->argv[2]);
    setKey(c, c->db, c->argv[1], &value, SETKEY_ADD_OR_UPDATE);

    // alsoPropagate() for the SET: propagateToBgIteration() sends MULTI first, then the SET
    struct serverCommand *cmd_multi = lookupCommandByCString("multi");
    bgIteration_handleCommandReplication(dbid, cmd_multi, 1, &shared.multi);
    bgIteration_handleCommandReplication(dbid, c->cmd, c->argc, c->argv);
    server.in_call--;
    server.in_exec = 0;

    // propagatePendingCommands() closes the transaction with EXEC
    struct serverCommand *cmd_exec = lookupCommandByCString("exec");
    bgIteration_handleCommandReplication(dbid, cmd_exec, 1, &shared.exec);
    server.in_call--;

    expectReadKeySequence(it, 1, 2); // already queued (same bucket as key 0)
    expectReadMultiReplication(it);
    expectReadReplication(it, c); // SET W0 xxx (c is still advanced to the SET)
    expectReadExecReplication(it);
    expectReadKeySequence(it, 3, 13);
    // W0 (item 14) is skipped: it was created by the replicated transaction
    expectReadKey(it, LAST_ITEM);
    expectReadComplete(it);
}


// A replicated MULTI/EXEC that creates a new key, followed by a read that lazily expires a passed
//  key:  "MULTI; SET H2 xxx; GET B0; EXEC".  The GET is nested inside the EXEC, so:
//   - the DEL from the expiry must not re-process the SET's missing keys (adding H2 twice)
//   - the DEL is replicated, since the replica already has B0
//   - the EXEC closing the transaction is still replicated after the (nested) read
TEST_F(BgIterationTest, multiCreatesNewKeyThenReadExpiresKey_eventual) {
    simpleDelItem(7); // H2 doesn't exist before iteration
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKeySequence(it, 0, 2); // B0 is passed (and no longer in use).  3 & 4 are queued.

    c = getMultiClient("set H2 xxx; get B0", 0); // lowercase to match getWriteClient below
    int dbid = c->db->id;
    simulateUnblockedWrite_inCall(c); // the EXEC

    server.in_exec = 1;
    advanceMultiClientToCommand(c, 0); // SET H2 xxx
    EXPECT_CALL(mock, blockClientInUseOnKeys(c, _, _)).Times(0);
    bool blocked = bgIteration_blockClientIfRequired(c);
    EXPECT_FALSE(blocked);
    server.in_call++;
    robj *value = dupStringObject(c->argv[2]);
    setKey(c, c->db, c->argv[1], &value, SETKEY_ADD_OR_UPDATE);
    struct serverCommand *cmd_multi = lookupCommandByCString("multi");
    bgIteration_handleCommandReplication(dbid, cmd_multi, 1, &shared.multi);
    bgIteration_handleCommandReplication(dbid, c->cmd, c->argc, c->argv);
    server.in_call--;

    advanceMultiClientToCommand(c, 1); // GET B0 - B0 is found to be expired
    blocked = bgIteration_blockClientIfRequired(c);
    EXPECT_FALSE(blocked);
    server.in_call++;
    bgIteration_keyDelete(dbid, static_cast<sds>(objectGetVal(c->argv[1])));
    simpleDelItem(0);
    robj *argv[2];
    argv[0] = createStringObjectFromCString("DEL");
    argv[1] = c->argv[1];
    bgIteration_handleCommandReplication(dbid, lookupCommandByCString("DEL"), 2, argv);
    decrRefCount(argv[0]);
    server.in_call--;
    server.in_exec = 0;

    // propagatePendingCommands() closes the transaction with EXEC
    struct serverCommand *cmd_exec = lookupCommandByCString("exec");
    bgIteration_handleCommandReplication(dbid, cmd_exec, 1, &shared.exec);
    server.in_call--;

    expectReadKeySequence(it, 3, 4); // already queued
    expectReadMultiReplication(it);
    client *setClient = getWriteClient(7, "xxx"); // to match the replicated SET H2 xxx
    expectReadReplication(it, setClient);
    freeTestClient(setClient);
    expectReadReplicationDel(it, 0);
    expectReadExecReplication(it);
    expectReadKeySequence(it, 5, 6);
    // H2 (item 7) is skipped: it was created by the replicated transaction
    expectReadKeySequence(it, 8, LAST_ITEM);
    expectReadComplete(it);
}


// For this test, B0 is added into DB1 - so it exists in both DB 0 and 1.  We will process it
//  in DB0, but it will be unprocessed in DB1.  See if we track SELECT properly.
TEST_F(BgIterationTest, multiHandlesSelectProperly) {
    addKeyToDb(1, "B0", "B0");

    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_START, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    // Read the 1st key - B0 in DB0.
    expectReadKey(it, 0);
    // Now, we are done with B0 in DB0, but not in DB1
    expectReadKey(it, 1); // Reads B1, and releases B0 in DB0

    // These cases should NOT block...  (they access B0 in DB0)
    c = getMultiClient("SET B0 xxx");
    simulateUnblockedWrite_inCall(c);
    server.in_call--;
    freeTestClient(c);
    c = getMultiClient("SELECT 0; SET B0 xxx");
    simulateUnblockedWrite_inCall(c);
    server.in_call--;
    freeTestClient(c);
    c = getMultiClient("SET B0 xxx; SELECT 1");
    simulateUnblockedWrite_inCall(c);
    server.in_call--;
    freeTestClient(c);
    c = getMultiClient("SELECT 1; SELECT 0; SET B0 xxx; SELECT 1");
    simulateUnblockedWrite_inCall(c);
    server.in_call--;
    freeTestClient(c);

    // These cases SHOULD block...  (they access B0 in DB1)
    c = getMultiClient("SET B0 xxx");
    c->db = server.db[1];
    simulateBlockedWrite(c);
    freeTestClient(c);
    c = getMultiClient("SELECT 1; SET B0 xxx");
    simulateBlockedWrite(c);
    freeTestClient(c);
    c = getMultiClient("SELECT 1; SET B0 xxx; SELECT 0");
    simulateBlockedWrite(c);
    freeTestClient(c);
    c = getMultiClient("SELECT 0; SELECT 1; SET B0 xxx; SELECT 1");
    simulateBlockedWrite(c);

    expectAnythingCleanup(it);
}

// For this test, B0 is added into DB1 - so it exists in both DB0 and DB1.  We will process it
//  in DB0, but it will be unprocessed in DB1.  See if we track select properly - WHEN WE HAVE NO
//  PERMISSION TO EXECUTE SELECT!
TEST_F(BgIterationTest, multiHandlesSelectNoPermissionProperly) {
    addKeyToDb(1, "B0", "B0");

    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_START, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    // Read the 1st key - B0 in DB0.
    expectReadKey(it, 0);
    // Now, we are done with B0 in DB0, but not in DB1
    expectReadKey(it, 1); // Reads B1, and releases B0 in DB0

    // No permission for any commands (specifically select/swapdb)
    EXPECT_CALL(mock, ACLCheckAllUserCommandPerm(_, _, _, _, _, _))
        .Times(AtLeast(1))
        .WillRepeatedly(Return(ACL_DENIED_CMD));

    // These cases should NOT block...  (they access B0 in DB0)
    //  The SELECTs below are inconsequential - with/without select, same result.
    c = getMultiClient("SET B0 xxx");
    simulateUnblockedWrite_inCall(c);
    server.in_call--;
    freeTestClient(c);
    c = getMultiClient("SELECT 0; SET B0 xxx");
    simulateUnblockedWrite_inCall(c);
    server.in_call--;
    freeTestClient(c);
    c = getMultiClient("SET B0 xxx; SELECT 1");
    simulateUnblockedWrite_inCall(c);
    server.in_call--;
    freeTestClient(c);
    c = getMultiClient("SELECT 1; SELECT 0; SET B0 xxx; SELECT 1");
    simulateUnblockedWrite_inCall(c);
    server.in_call--;
    freeTestClient(c);

    // These cases SHOULD block IF SELECT IS WORKING...  (they access B0 in DB1)
    c = getMultiClient("SET B0 xxx");
    c->db = server.db[1];    // already starting on DB1
    simulateBlockedWrite(c); // will block, no select
    freeTestClient(c);
    c = getMultiClient("SELECT 1; SET B0 xxx");
    simulateUnblockedWrite_inCall(c); // will not block because accessing DB0 (select fails)
    server.in_call--;
    freeTestClient(c);
    c = getMultiClient("SELECT 1; SET B0 xxx; SELECT 0");
    simulateUnblockedWrite_inCall(c); // will not block because accessing DB0 (select fails)
    server.in_call--;
    freeTestClient(c);
    c = getMultiClient("SELECT 0; SELECT 1; SET B0 xxx; SELECT 1");
    simulateUnblockedWrite_inCall(c); // will not block because accessing DB0 (select fails)
    server.in_call--;

    expectAnythingCleanup(it);
}

// For this test, B0 is added into DB1 - so it exists in both DB0 and DB1.  We will process it
//  in DB0, but it will be unprocessed in DB1.  See if we track SWAPDB properly.
TEST_F(BgIterationTest, multiHandlesSwapdbProperly) {
    addKeyToDb(1, "B0", "B0");

    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_START, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    // Read the 1st key - B0 in DB0.
    expectReadKey(it, 0);
    // Now, we are done with B0 in DB0, but not in DB1
    expectReadKey(it, 1); // Reads B1, and releases B0 in DB0

    // These cases should NOT block...  (they access B0 in DB0)
    c = getMultiClient("SET B0 xxx");
    simulateUnblockedWrite_inCall(c);
    server.in_call--;
    freeTestClient(c);
    c = getMultiClient("SET B0 xxx; SWAPDB 0 1");
    simulateUnblockedWrite_inCall(c);
    server.in_call--;
    freeTestClient(c);
    c = getMultiClient("SET B0 xxx; SWAPDB 0 1; SWAPDB 0 1; SET B0 xxx");
    simulateUnblockedWrite_inCall(c);
    server.in_call--;
    freeTestClient(c);
    c = getMultiClient("SWAPDB 0 1; SELECT 1; SET B0 xxx");
    simulateUnblockedWrite_inCall(c);
    server.in_call--;
    freeTestClient(c);

    // These cases SHOULD block...  (they access B0 in DB1)
    c = getMultiClient("SET B0 xxx");
    c->db = server.db[1];
    simulateBlockedWrite(c);
    freeTestClient(c);
    c = getMultiClient("SWAPDB 1 0; SET B0 xxx; SWAPDB 0 1");
    simulateBlockedWrite(c);
    freeTestClient(c);
    c = getMultiClient("SWAPDB 1 0; SELECT 0; SET B0 xxx; SWAPDB 0 1");
    simulateBlockedWrite(c);
    freeTestClient(c);
    c = getMultiClient("SWAPDB 1 0; SWAPDB 1 0; SELECT 1; SET B0 xxx; SELECT 1");
    simulateBlockedWrite(c);

    expectAnythingCleanup(it);
}

// For this test, B0 is added into DB1 - so it exists in both DB0 and DB1.  We will process it
//  in DB0, but it will be unprocessed in DB1.  See if we track select properly - WHEN WE HAVE NO
//  PERMISSION TO EXECUTE SWAPDB!
TEST_F(BgIterationTest, multiHandlesSwapdbNoPermissionProperly) {
    addKeyToDb(1, "B0", "B0");

    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_START, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    // Read the 1st key - B0 in DB0.
    expectReadKey(it, 0);
    // Now, we are done with B0 in DB0, but not in DB1
    expectReadKey(it, 1); // Reads B1, and releases B0 in DB0

    // No permission for any commands (specifically select/swapdb)
    EXPECT_CALL(mock, ACLCheckAllUserCommandPerm(_, _, _, _, _, _))
        .Times(AtLeast(1))
        .WillRepeatedly(Return(ACL_DENIED_CMD));

    // These cases should NOT block...  (they access B0 in DB0)
    //  The SELECTs & SWAPDBs below are inconsequential - with/without select/swapdb, same result.
    c = getMultiClient("SET B0 xxx");
    simulateUnblockedWrite_inCall(c);
    server.in_call--;
    freeTestClient(c);
    c = getMultiClient("SET B0 xxx; SWAPDB 0 1");
    simulateUnblockedWrite_inCall(c);
    server.in_call--;
    freeTestClient(c);
    c = getMultiClient("SET B0 xxx; SWAPDB 0 1; SWAPDB 0 1; SET B0 xxx");
    simulateUnblockedWrite_inCall(c);
    server.in_call--;
    freeTestClient(c);
    c = getMultiClient("SWAPDB 0 1; SELECT 1; SET B0 xxx");
    simulateUnblockedWrite_inCall(c);
    server.in_call--;
    freeTestClient(c);

    // These cases SHOULD block IF SELECT/SWAPDB IS WORKING...  (they access B0 in DB1)
    c = getMultiClient("SET B0 xxx");
    c->db = server.db[1];
    simulateBlockedWrite(c);
    freeTestClient(c);
    c = getMultiClient("SWAPDB 1 0; SET B0 xxx; SWAPDB 0 1");
    simulateUnblockedWrite_inCall(c); // will not block because accessing DB0 (swapdb fails)
    server.in_call--;
    freeTestClient(c);
    c = getMultiClient("SWAPDB 1 0; SELECT 0; SET B0 xxx; SWAPDB 0 1");
    simulateUnblockedWrite_inCall(c); // will not block because accessing DB0 (swapdb/select fails)
    server.in_call--;
    freeTestClient(c);
    c = getMultiClient("SWAPDB 1 0; SWAPDB 1 0; SELECT 1; SET B0 xxx; SELECT 1");
    simulateUnblockedWrite_inCall(c); // will not block because accessing DB0 (swapdb/select fails)
    server.in_call--;

    expectAnythingCleanup(it);
}


static void *pthreadWait200msAndReadTwoKeys(void *arg) {
    bgIterator *it = static_cast<bgIterator *>(arg);

    usleep(200000);
    bgIteratorRead(it);
    bgIteratorRead(it);
    return nullptr;
}

static void asyncWait200msAndReadTwoKeys(bgIterator *it) {
    int rc;
    pthread_attr_t attr;
    pthread_t thread;

    rc = pthread_attr_init(&attr);
    assert(rc == 0);
    rc = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    assert(rc == 0);

    rc = pthread_create(&thread, &attr, pthreadWait200msAndReadTwoKeys, it);
    assert(rc == 0);

    rc = pthread_attr_destroy(&attr);
    assert(rc == 0);
}

TEST_F(BgIterationTest, testLuaWithUndeclaredKey) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_START, NULL,
                                                  iteratorCleanupFn, PRIVDATA);

    // Read the 1st key - let's get the party started
    expectReadKey(it, 0);

    // At this point, key 0 is read.  Keys 1 & 2 are queued (they are all in the same bucket).
    // If we fake a modification to key 3, we won't know if it's handled out of order.
    // So we fake a modification to key 4
    c = getWriteClient(4, "xxx");
    c->flag.script = 1;

    // Now for a LUA script, we have already blocked (on the eval/evalsha) for any declared keys
    //  But here, we're about to modify an undeclared key.  We can't actually block in the middle
    //  of the LUA script.  So this will behave as unblocked, but incur a synchronous wait.

    // Key 4 will get expedited when we simulate the write.  After reading key 4, key 1 will need
    //  to be read to return key 4 to Valkey, unblocking the synchronous wait.
    asyncWait200msAndReadTwoKeys(it);

    monotime blockTimer;
    elapsedStart(&blockTimer);
    simulateUnblockedWrite_inCall(c); // Not blocked, but delays internally
    server.in_call--;
    // Must have delayed at least 150ms (some time may have passed before timer start)
    EXPECT_GT(elapsedMs(blockTimer), 150u);

    // Continue...
    expectReadKeySequence(it, 2, 3);
    // 4 has already been processed
    expectReadKeySequence(it, 5, LAST_ITEM);
    expectReadComplete(it);
}


// Make sure that replication received while processing the last key is sent
TEST_F(BgIterationTest, replicationReceivedWhileProcessingLastKey) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKeySequence(it, 0, LAST_ITEM);

    c = getWriteClient(0, "xxx");
    simulateUnblockedWriteWithModification(c); // Wouldn't be blocked because done with key 0

    expectReadReplication(it, c); // Replication happened while processing the last item, should be here.

    simulateUnblockedWriteWithModification(c); // This won't replicate because we are done processing

    expectReadComplete(it); // We expect to see the completion instead
}

TEST_F(BgIterationTest, repldoneFunctionCalled) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL,
                                                  iteratorRepldoneFn, iteratorCleanupFn, PRIVDATA);
    expectReadKeySequence(it, 0, LAST_ITEM);
    c = getWriteClient(0, "xxx");
    simulateUnblockedWriteWithModification(c); // Wouldn't be blocked because done with key 0

    // Since in testing, we are only feeding one item at a time, and synchronously, we won't call
    //  the repldone function until after we release the last item.
    EXPECT_EQ(replDoneConfirmed, 0);
    expectReadReplication(it, c);    // Replication happened while processing the last item, should be here.
    EXPECT_EQ(replDoneConfirmed, 1); // Last key released, now done feeding replication

    simulateUnblockedWriteWithModification(c); // This won't replicate because we are done processing

    expectReadComplete(it); // We expect to see the completion instead
}

TEST_F(BgIterationTest, repldoneFunctionCalledTwice) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL,
                                                  iteratorRepldoneFnNotBeingReadyInitially, iteratorCleanupFn, PRIVDATA);
    expectReadKeySequence(it, 0, LAST_ITEM);
    c = getWriteClient(0, "xxx");
    simulateUnblockedWriteWithModification(c); // Wouldn't be blocked because done with key 0

    // Won't signal replDone until we've released the final item (which happens when reading the replication)
    EXPECT_EQ(replDoneRejected, 0);
    EXPECT_EQ(replDoneConfirmed, 0);
    expectReadReplication(it, c);   // Releases the final item
    EXPECT_EQ(replDoneRejected, 1); // replDone called once (and rejected by client)
    EXPECT_EQ(replDoneConfirmed, 0);
    simulateUnblockedWriteWithModification(c); // This will replicate (because replDone returned false)

    expectReadReplication(it, c); // ReplDone gets called again (and accepted this time)
    EXPECT_EQ(replDoneConfirmed, 1);

    simulateUnblockedWriteWithModification(c); // This won't replicate because replication is done

    expectReadComplete(it); // We expect to see the completion instead
}

// Check that the memory reported for replication is correct
TEST_F(BgIterationTest, checkReplicationByteCount) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL,
                                                  iteratorRepldoneFn, iteratorCleanupFn, PRIVDATA);
    c = getWriteClient(0, "xxx");
    size_t expectedReplicationSize = sizeof(bgIteratorItem);
    for (int i = 0; i < c->argc; i++) {
        expectedReplicationSize += objectComputeSize(NULL, c->argv[i], 0, 0);
    }

    expectReadKey(it, 0);
    expectReadKey(it, 1); // Releases and unblocks 0
    EXPECT_EQ(bgIteration_memoryInuseForReplication(), 0u);

    simulateUnblockedWriteWithModification(c); // Wouldn't be blocked because done with key 0
    EXPECT_EQ(bgIteration_memoryInuseForReplication(), expectedReplicationSize);
    simulateUnblockedWriteWithModification(c); // and write again (2nd replication)
    EXPECT_EQ(bgIteration_memoryInuseForReplication(), 2 * expectedReplicationSize);

    expectReadKey(it, 2); // Keys 0..2 all in same bucket

    expectReadReplication(it, c);
    // After reading the 1st replication, it hasn't been returned yet (it's the active item)
    EXPECT_EQ(bgIteration_memoryInuseForReplication(), 2 * expectedReplicationSize);
    expectReadReplication(it, c);
    // After reading the 2nd replication, the 1st has been returned
    EXPECT_EQ(bgIteration_memoryInuseForReplication(), expectedReplicationSize);

    expectReadKey(it, 3);
    // Now all replication has been returned/freed
    EXPECT_EQ(bgIteration_memoryInuseForReplication(), 0u);

    expectReadKeySequence(it, 4, LAST_ITEM);
    expectReadComplete(it);
}

// Test that for an arbitrary write command having no keys, replication should occur.
TEST_F(BgIterationTest, checkNoKeysWriteIsReplicated) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);

    c = getNoKeysWriteClient();
    simulateUnblockedWrite_inCall(c);
    bgIteration_handleCommandReplication(c->db->id, c->cmd, c->argc, c->argv);
    server.in_call--;

    expectReadKeySequence(it, 1, 2); // These were already in queue

    expectReadReplication(it, c);

    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
}


/////////////////////////////////////////////////////
// MODULE PROPAGATION OUTSIDE CALL
/////////////////////////////////////////////////////

// A module overwrites a key the iteration already sent.  The replacement dbEntry is marked
// represented and the replicated command is sent; the scan must not emit it a second time.
TEST_F(BgIterationTest, modulePropagationOverwritePassedKey_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    expectReadKey(it, 1); // Key 0 is past; key 2 is queued.

    const char *set0Args[] = {keyStr(0), "xxx"};
    c = getCommandClient(0, "set", set0Args, 2);
    simulateModuleStringSet(0, "xxx");
    simulateModulePropagation(c);

    expectReadKey(it, 2);
    expectReadReplication(it, c);
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
}


// A module overwrites a future key with SET.  The replica does not have the key yet, but SET is
// idempotent, so the command is replicated directly and the scan skips the entry.
TEST_F(BgIterationTest, modulePropagationOverwriteFutureKey_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0); // Keys 1 & 2 are queued.  Key 6 is still in the future.

    const char *set6Args[] = {keyStr(6), "xxx"};
    c = getCommandClient(0, "set", set6Args, 2);
    simulateModuleStringSet(6, "xxx");
    simulateModulePropagation(c);

    // SET is idempotent: the command is replicated directly and the new entry is marked as
    // represented by that command, rather than serialized as a separate RDB entry.
    expectReadKeySequence(it, 1, 2);
    expectReadReplication(it, c);
    expectReadKeySequence(it, 3, 5);
    expectReadKeySequence(it, 7, LAST_ITEM); // Key 6 was already represented by the replicated SET.
    expectReadComplete(it);
}


// A module writes a future key and propagates a non-idempotent command (INCR).  The old value is
// already gone on the primary, so the command is not replayed; the snapshot is deferred and the
// scan delivers the final value instead of replaying INCR on a replica that has no value.  This
// must also work when the final value is not what INCR on an empty key would produce.
TEST_F(BgIterationTest, modulePropagationNonIdempotentFutureKey_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);

    const char *incr6Args[] = {keyStr(6)};
    c = getCommandClient(0, "incr", incr6Args, 1);
    simulateModuleStringSet(6, "6");
    simulateModulePropagation(c);

    bgIteration_flushDeferredModuleWrites();
    expectReadKeySequence(it, 1, 5);
    expectReadKey(it, 6, "6");
    expectReadKeySequence(it, 7, LAST_ITEM);
    expectReadComplete(it);
}


// An in-place module write to a future key leaves the dbEntry in place, so the scan will deliver
// its new value.  Neither an early copy nor a replication item is needed.
TEST_F(BgIterationTest, modulePropagationInPlaceFutureKey_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);

    c = getWriteClient(6, "xxx");
    simulateModuleInPlaceSet(c);
    simulateModulePropagation(c);

    expectReadKeySequence(it, 1, 5);
    expectReadKey(it, 6, "xxx");
    expectReadKeySequence(it, 7, LAST_ITEM);
    expectReadComplete(it);
}


// A module write that names no keys is always replicated.
TEST_F(BgIterationTest, modulePropagationNoKeysReplicated) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);

    c = getNoKeysWriteClient();
    simulateModulePropagation(c);

    expectReadKeySequence(it, 1, 2);
    expectReadReplication(it, c);
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
}


// Deleting a passed key from a module timer must be replicated.
TEST_F(BgIterationTest, modulePropagationDeletePassedKey_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    expectReadKey(it, 1);

    simulateModuleDelete(0);
    const char *del0Args[] = {keyStr(0)};
    c = getCommandClient(0, "del", del0Args, 1);
    simulateModulePropagation(c);

    expectReadKey(it, 2);
    expectReadReplication(it, c);
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
}


// Deleting multiple keys, some passed and some not reached, replicates the delete command.  A
// missing key on the replica makes DEL a no-op, and the scan will not emit the deleted future key.
TEST_F(BgIterationTest, modulePropagationDeleteMixedKeys_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    expectReadKey(it, 1);

    simulateModuleDelete(0);
    simulateModuleDelete(5);
    const char *del05Args[] = {keyStr(0), keyStr(5)};
    c = getCommandClient(0, "del", del05Args, 2);
    simulateModulePropagation(c);

    expectReadKey(it, 2);
    expectReadReplication(it, c);
    expectReadKeySequence(it, 3, 4);
    expectReadKeySequence(it, 6, LAST_ITEM);
    expectReadComplete(it);
}


// A module timer rewriting a key that was sent early must keep the re-created entry marked early.
// Otherwise the scan sends it a second time and the replica panics on a duplicate key.
TEST_F(BgIterationTest, modulePropagationRewriteEarlyKey_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0); // Also queues 1 & 2.

    c = getWrite2KeysClient("sunionstore", 0, 7);
    simulateBlockedWrite(c, 2); // Blocked on 0 and 7; 7 is expedited.
    expectReadKeyWithUnblock(it, 7, 0);
    expectReadKeyWithUnblock(it, 1, 7);
    simulateUnblockedWriteWithModification(c);

    const char *set7Args[] = {keyStr(7), "new"};
    client *c2 = getCommandClient(0, "set", set7Args, 2);
    simulateModuleStringSet(7, "new");
    simulateModulePropagation(c2);

    expectReadKey(it, 2);
    expectReadReplication(it, c);
    expectReadReplication(it, c2);
    expectReadKeySequence(it, 3, 6);
    expectReadKeySequence(it, 8, LAST_ITEM); // Key 7 was already sent.
    freeTestClient(c2);
    expectReadComplete(it);
}


// A multi-key command whose keys span the scan position cannot be reconstructed after the module
// already modified the keys.  Terminate this iterator's sync so the replica retries.
TEST_F(BgIterationTest, modulePropagationMixedKeysTerminates_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    expectReadKey(it, 1); // Key 0 is past, key 2 is queued, key 5 is future.

    c = getWrite2KeysClient("sunionstore", 0, 5);
    simulateModulePropagation(c);

    EXPECT_TRUE(bgIteratorIsTerminating(it));
    expectTerminated(it);
}


// MSET is idempotent, so a mixed past/future MSET can mark the future keys early and still
// replicate the command directly.
TEST_F(BgIterationTest, modulePropagationMsetMixed_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    expectReadKey(it, 1); // Key 0 is past, key 2 is queued, key 6 is future.

    const char *msetArgs[] = {keyStr(0), "xxx", keyStr(6), "xxx"};
    c = getCommandClient(0, "mset", msetArgs, 4);
    simulateModuleStringSet(0, "xxx");
    simulateModuleStringSet(6, "xxx");
    simulateModulePropagation(c);

    expectReadKey(it, 2);
    expectReadReplication(it, c); // MSET is replicated directly; no separate early RDB entry.
    expectReadKeySequence(it, 3, 5);
    expectReadKeySequence(it, 7, LAST_ITEM);
    expectReadComplete(it);
}


// A global command propagated outside call() cannot be safely merged into the stream after the
// local change.  Terminate the iterator instead of risking divergence.
TEST_F(BgIterationTest, modulePropagationFlushDbTerminates_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);

    c = getCommandClient(0, "flushdb", NULL, 0);
    simulateModulePropagation(c);

    EXPECT_TRUE(bgIteratorIsTerminating(it));
    expectTerminated(it);
}

// A client command can create a key whose scan position was already passed.  The replicated client
// command creates it on the replica, so a later module overwrite must be classified as represented
// and replicated, not serialized again as an early RDB entry.
TEST_F(BgIterationTest, modulePropagationOverwriteClientCreatedPassedKey_eventual) {
    simpleDelItem(0); // B0 is missing when the iterator starts.
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1); // The B bucket is passed, so B0 is now behind the cursor.  Key 2 is queued.

    client *create = getWriteClient(0, "v1");
    simulateUnblockedWriteWithModification(create); // Replicated command creates B0 on the replica.

    expectReadKey(it, 2);
    expectReadReplication(it, create);

    simulateModuleStringSet(0, "v2");
    const char *rewriteArgs[] = {keyStr(0), "v2"};
    client *rewrite = getCommandClient(0, "set", rewriteArgs, 2);
    simulateModulePropagation(rewrite);

    expectReadKeySequence(it, 3, 4);
    expectReadReplication(it, rewrite);
    expectReadKeySequence(it, 5, LAST_ITEM);
    expectReadComplete(it);
    freeTestClient(create);
    freeTestClient(rewrite);
}


// Same setup as above, but the module timer deletes the key created by the replicated client write.
// The DEL must be replicated since the replica has the key.
TEST_F(BgIterationTest, modulePropagationDeleteClientCreatedPassedKey_eventual) {
    simpleDelItem(0);
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1);

    client *create = getWriteClient(0, "v1");
    simulateUnblockedWriteWithModification(create);

    expectReadKey(it, 2);
    expectReadReplication(it, create);

    simulateModuleDelete(0);
    const char *delArgs[] = {keyStr(0)};
    client *del = getCommandClient(0, "del", delArgs, 1);
    simulateModulePropagation(del);

    expectReadKeySequence(it, 3, 4);
    expectReadReplication(it, del);
    expectReadKeySequence(it, 5, LAST_ITEM);
    expectReadComplete(it);
    freeTestClient(create);
    freeTestClient(del);
}


// A module may call Replicate() before applying the local write.  The missing key must be
// remembered as present on the replica so that the later local create is represented by the
// already-queued command and is not sent a second time by the scan.
TEST_F(BgIterationTest, modulePropagationReplicateBeforeLocalWrite_eventual) {
    simpleDelItem(0); // B0 is missing when the iterator starts.
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1); // B bucket passed; key 2 is queued.

    const char *setArgs[] = {keyStr(0), "new"};
    client *c = getCommandClient(0, "set", setArgs, 2);
    simulateModulePropagation(c);    // Replicate before the local write.
    addKeyToDb(0, keyStr(0), "new"); // Local write afterwards must not cause a duplicate.

    expectReadKey(it, 2);
    expectReadReplication(it, c);
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
    freeTestClient(c);
}


// Replicate-before-write is also safe when the key was created earlier in the same module
// execution unit but has not been represented on the replica.  SET is replayed directly, then
// the local key replacement must not emit a stale DBENTRY or duplicate the key.
TEST_F(BgIterationTest, modulePropagationReplicateBeforeSetOnCreatedKey_eventual) {
    simpleDelItem(0); // B0 is missing when the iterator starts.
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1); // B bucket passed; key 2 is queued.

    addKeyToDb(0, keyStr(0), "before-replicate"); // Created during iteration, not represented.
    const char *setArgs[] = {keyStr(0), "new"};
    client *set = getCommandClient(0, "set", setArgs, 2);
    simulateModulePropagation(set);    // The command must carry the value to the replica.
    simulateModuleStringSet(0, "new"); // The local write follows propagation.

    expectReadKey(it, 2);
    expectReadReplication(it, set);
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
    freeTestClient(set);
}


// LPUSHX and RPUSHX are no-ops on a missing key despite their INSERT key spec flag.  If the module
// creates the key locally after propagating one, deliver a final image instead of marking the
// missing key represented.
TEST_F(BgIterationTest, modulePropagationReplicateBeforeLpushxOnMissingKey_eventual) {
    bgIteration_unitTestEnableCloning(512, 1024 * 1024);
    simpleDelItem(0); // B0 is missing when the iterator starts.
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1); // B bucket passed; key 2 is queued.

    const char *lpushxArgs[] = {keyStr(0), "elem"};
    client *lpushx = getCommandClient(0, "lpushx", lpushxArgs, 2);
    simulateModulePropagation(lpushx); // LPUSHX does nothing while the replica key is missing.
    addKeyToDb(0, keyStr(0), "new");   // Local create afterwards must be delivered.

    bgIteration_flushDeferredModuleWrites();
    expectReadKey(it, 2);
    expectReadReplication(it, lpushx);
    expectReadExpeditedKey(it, 0, "new");
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
    freeTestClient(lpushx);
}


TEST_F(BgIterationTest, modulePropagationReplicateBeforeRpushxOnMissingKey_eventual) {
    bgIteration_unitTestEnableCloning(512, 1024 * 1024);
    simpleDelItem(0); // B0 is missing when the iterator starts.
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1); // B bucket passed; key 2 is queued.

    const char *rpushxArgs[] = {keyStr(0), "elem"};
    client *rpushx = getCommandClient(0, "rpushx", rpushxArgs, 2);
    simulateModulePropagation(rpushx); // RPUSHX does nothing while the replica key is missing.
    addKeyToDb(0, keyStr(0), "new");   // Local create afterwards must be delivered.

    bgIteration_flushDeferredModuleWrites();
    expectReadKey(it, 2);
    expectReadReplication(it, rpushx);
    expectReadExpeditedKey(it, 0, "new");
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
    freeTestClient(rpushx);
}


// A conditional SET XX cannot create a missing key on the replica.  If the module creates the key
// locally after propagating the command, deliver a final image instead of marking it represented.
TEST_F(BgIterationTest, modulePropagationReplicateBeforeConditionalSetOnMissingKey_eventual) {
    bgIteration_unitTestEnableCloning(512, 1024 * 1024);
    simpleDelItem(0); // B0 is missing when the iterator starts.
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1); // B bucket passed; key 2 is queued.

    const char *setArgs[] = {keyStr(0), "new", "XX"};
    client *set = getCommandClient(0, "set", setArgs, 3);
    simulateModulePropagation(set);    // SET XX is a no-op while the replica key is missing.
    simulateModuleStringSet(0, "new"); // The primary creates the key afterwards.

    bgIteration_flushDeferredModuleWrites();
    expectReadKey(it, 2);
    expectReadReplication(it, set);
    expectReadExpeditedKey(it, 0, "new");
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
    freeTestClient(set);
}


// When the primary already has an unrepresented created key, SET XX cannot be replayed against
// the replica's missing key.  Defer the final image and omit the conditional command.
TEST_F(BgIterationTest, modulePropagationConditionalSetXXDefersCreatedKey_eventual) {
    bgIteration_unitTestEnableCloning(512, 1024 * 1024);
    simpleDelItem(0); // B0 is missing when the iterator starts.
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1); // B bucket passed; key 2 is queued.

    addKeyToDb(0, keyStr(0), "old"); // Created during iteration, not represented.
    const char *setArgs[] = {keyStr(0), "new", "XX"};
    client *set = getCommandClient(0, "set", setArgs, 3);
    simulateModulePropagation(set);
    simulateModuleStringSet(0, "new");

    bgIteration_flushDeferredModuleWrites();
    expectReadKey(it, 2);
    expectReadExpeditedKey(it, 0, "new");
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
    freeTestClient(set);
}


// IFNE consumes the following argument as a comparison value.  A value that spells XX is not the
// SET XX option, and IFNE succeeds when the replica key is missing, so the command represents the
// local creation without a second image.
TEST_F(BgIterationTest, modulePropagationSetIfneComparisonValueXXCreatesKey_eventual) {
    simpleDelItem(0); // B0 is missing when the iterator starts.
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1); // B bucket passed; key 2 is queued.

    const char *setArgs[] = {keyStr(0), "new", "IFNE", "XX"};
    client *set = getCommandClient(0, "set", setArgs, 4);
    simulateModulePropagation(set);
    addKeyToDb(0, keyStr(0), "new");
    bgIteration_flushDeferredModuleWrites();

    expectReadKey(it, 2);
    expectReadReplication(it, set);
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
    freeTestClient(set);
}


// SET KEEPTTL creates the right value on a missing replica key but cannot recreate its expiration.
// Defer a cloned final image so the value and deadline are both delivered.
TEST_F(BgIterationTest, modulePropagationSetKeepTtlDefersCreatedKey_eventual) {
    bgIteration_unitTestEnableCloning(512, 1024 * 1024);
    simpleDelItem(0); // B0 is missing when the iterator starts.
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1); // B bucket passed; key 2 is queued.

    addKeyToDb(0, keyStr(0), "old");
    long long expireAt = mstime() + 60000;
    robj *key = createStringObjectFromCString(keyStr(0));
    setExpire(NULL, server.db[0], key, expireAt);
    decrRefCount(key);

    const char *setArgs[] = {keyStr(0), "new", "KEEPTTL"};
    client *set = getCommandClient(0, "set", setArgs, 3);
    simulateModulePropagation(set); // The replica is missing the key and has no TTL to keep.
    robj *value = createStringObjectFromCString("new");
    setKey(set, set->db, set->argv[1], &value, SETKEY_ADD_OR_UPDATE | SETKEY_KEEPTTL);

    bgIteration_flushDeferredModuleWrites();
    expectReadKey(it, 2);
    bgIteration_feedIterators();
    bgIteratorItem *item = bgIteratorRead(it);
    bgIteration_feedIterators();
    ASSERT_EQ(item->type, BGITERATOR_ITEM_DBENTRY);
    EXPECT_TRUE(item->u.dbe.is_cloned);
    EXPECT_STREQ(objectGetKey(item->u.dbe.de), keyStr(0));
    EXPECT_THAT(item->u.dbe.de, robjEqualsStr("new"));
    EXPECT_EQ(objectGetExpire(item->u.dbe.de), expireAt);
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
    freeTestClient(set);
}


// Relative SET expiration must be serialized as an absolute primary-side deadline.  Replaying EX
// on the replica after a long full sync would otherwise extend the key's lifetime.
TEST_F(BgIterationTest, modulePropagationSetRelativeExpireDefersCreatedKey_eventual) {
    bgIteration_unitTestEnableCloning(512, 1024 * 1024);
    simpleDelItem(0); // B0 is missing when the iterator starts.
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1); // B bucket passed; key 2 is queued.

    addKeyToDb(0, keyStr(0), "old");
    const char *setArgs[] = {keyStr(0), "new", "EX", "60"};
    client *set = getCommandClient(0, "set", setArgs, 4);
    simulateModulePropagation(set);
    robj *value = createStringObjectFromCString("new");
    setKey(set, set->db, set->argv[1], &value, SETKEY_ADD_OR_UPDATE | SETKEY_KEEPTTL);
    long long expireAt = mstime() + 60000;
    setExpire(set, set->db, set->argv[1], expireAt);

    bgIteration_flushDeferredModuleWrites();
    expectReadKey(it, 2);
    bgIteration_feedIterators();
    bgIteratorItem *item = bgIteratorRead(it);
    bgIteration_feedIterators();
    ASSERT_EQ(item->type, BGITERATOR_ITEM_DBENTRY);
    EXPECT_TRUE(item->u.dbe.is_cloned);
    EXPECT_STREQ(objectGetKey(item->u.dbe.de), keyStr(0));
    EXPECT_THAT(item->u.dbe.de, robjEqualsStr("new"));
    EXPECT_EQ(objectGetExpire(item->u.dbe.de), expireAt);
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
    freeTestClient(set);
}


// A represented key is updated by replaying the SET directly, so its relative expiration must
// also be converted to the primary's absolute deadline.  PX conversion uses milliseconds.
TEST_F(BgIterationTest, modulePropagationSetRelativeExpireRepresentedKey_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    expectReadKey(it, 1); // Key 0 is past and represented; key 2 is queued.

    mstime_t previousSnapshot = server.cmd_time_snapshot;
    server.cmd_time_snapshot = mstime();

    const char *setExArgs[] = {keyStr(0), "new", "EX", "60"};
    client *setEx = getCommandClient(0, "set", setExArgs, 4);
    simulateModulePropagation(setEx);

    const char *setPxArgs[] = {keyStr(0), "newer", "PX", "1500"};
    client *setPx = getCommandClient(0, "set", setPxArgs, 4);
    simulateModulePropagation(setPx);

    const char *setOptionOrderArgs[] = {keyStr(0), "newest", "XX", "EX", "120"};
    client *setOptionOrder = getCommandClient(0, "set", setOptionOrderArgs, 5);
    simulateModulePropagation(setOptionOrder);

    expectReadKey(it, 2);
    expectReadSetReplicationWithDeadline(it, setEx, 3, server.cmd_time_snapshot + 60000);
    expectReadSetReplicationWithDeadline(it, setPx, 3, server.cmd_time_snapshot + 1500);
    expectReadSetReplicationWithDeadline(it, setOptionOrder, 4, server.cmd_time_snapshot + 120000);
    EXPECT_THAT(setEx->argv[3], robjEqualsStr("EX"));
    EXPECT_THAT(setEx->argv[4], robjEqualsStr("60"));
    EXPECT_THAT(setPx->argv[3], robjEqualsStr("PX"));
    EXPECT_THAT(setPx->argv[4], robjEqualsStr("1500"));
    EXPECT_THAT(setOptionOrder->argv[4], robjEqualsStr("EX"));
    EXPECT_THAT(setOptionOrder->argv[5], robjEqualsStr("120"));
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
    server.cmd_time_snapshot = previousSnapshot;
    freeTestClient(setEx);
    freeTestClient(setPx);
    freeTestClient(setOptionOrder);
}


// Repeated relative expiration options are valid and the last one wins.  The replayed SET must
// remain valid and use the effective absolute deadline, including when a comparison value looks
// like an expiration option.
TEST_F(BgIterationTest, modulePropagationRepeatedSetRelativeExpireRepresentedKey_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    expectReadKey(it, 1); // Key 0 is past and represented; key 2 is queued.

    mstime_t previousSnapshot = server.cmd_time_snapshot;
    server.cmd_time_snapshot = mstime();

    const char *setExArgs[] = {keyStr(0), "new", "EX", "60", "EX", "120"};
    client *setEx = getCommandClient(0, "set", setExArgs, 6);
    simulateModulePropagation(setEx);

    const char *setPxArgs[] = {keyStr(0), "newer", "PX", "100", "PX", "2500"};
    client *setPx = getCommandClient(0, "set", setPxArgs, 6);
    simulateModulePropagation(setPx);

    const char *setIfeqArgs[] = {keyStr(0), "newest", "IFEQ", "EX", "EX", "30", "EX", "40"};
    client *setIfeq = getCommandClient(0, "set", setIfeqArgs, 8);
    simulateModulePropagation(setIfeq);

    expectReadKey(it, 2);
    const char *expectedEx[] = {"set", keyStr(0), "new", "PXAT", nullptr};
    expectReadSetReplicationNormalizedDeadline(it, setEx, expectedEx, 5, 4,
                                               server.cmd_time_snapshot + 120000);
    const char *expectedPx[] = {"set", keyStr(0), "newer", "PXAT", nullptr};
    expectReadSetReplicationNormalizedDeadline(it, setPx, expectedPx, 5, 4,
                                               server.cmd_time_snapshot + 2500);
    const char *expectedIfeq[] = {"set", keyStr(0), "newest", "IFEQ", "EX", "PXAT", nullptr};
    expectReadSetReplicationNormalizedDeadline(it, setIfeq, expectedIfeq, 7, 6,
                                               server.cmd_time_snapshot + 40000);
    EXPECT_STREQ((char *)objectGetVal(setEx->argv[3]), "EX");
    EXPECT_STREQ((char *)objectGetVal(setEx->argv[5]), "EX");
    EXPECT_STREQ((char *)objectGetVal(setPx->argv[3]), "PX");
    EXPECT_STREQ((char *)objectGetVal(setPx->argv[5]), "PX");
    EXPECT_STREQ((char *)objectGetVal(setIfeq->argv[7]), "EX");
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
    server.cmd_time_snapshot = previousSnapshot;
    freeTestClient(setEx);
    freeTestClient(setPx);
    freeTestClient(setIfeq);
}


// If a relative expiration on a represented key cannot be converted safely, terminate the sync
// instead of replaying the relative expiration against the replica's later clock.
TEST_F(BgIterationTest, modulePropagationSetUnconvertibleRelativeExpireTerminates_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    expectReadKey(it, 1); // Key 0 is past and represented; key 2 is queued.

    const char *setArgs[] = {keyStr(0), "new", "EX", "not-a-number"};
    client *set = getCommandClient(0, "set", setArgs, 4);
    simulateModulePropagation(set);

    EXPECT_TRUE(bgIteratorIsTerminating(it));
    expectTerminated(it);
    freeTestClient(set);
}


// SETEX and PSETEX carry relative expiration deadlines.  Replaying them unchanged after a long
// forkless sync would extend the key's lifetime, so normalize them to SET with PXAT and the
// primary's absolute deadline while leaving the original arguments untouched.
TEST_F(BgIterationTest, modulePropagationSetexRelativeRepresentedKey_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    expectReadKey(it, 1); // Key 0 is past and represented; key 2 is queued.

    mstime_t previousSnapshot = server.cmd_time_snapshot;
    server.cmd_time_snapshot = mstime();

    const char *setexArgs[] = {keyStr(0), "60", "new"};
    client *setex = getCommandClient(0, "setex", setexArgs, 3);
    simulateModulePropagation(setex);

    const char *psetexArgs[] = {keyStr(0), "1500", "newer"};
    client *psetex = getCommandClient(0, "psetex", psetexArgs, 3);
    simulateModulePropagation(psetex);

    expectReadKey(it, 2);
    expectReadSetexReplicationWithDeadline(it, setex, "new", server.cmd_time_snapshot + 60000);
    expectReadSetexReplicationWithDeadline(it, psetex, "newer", server.cmd_time_snapshot + 1500);
    EXPECT_STREQ((char *)objectGetVal(setex->argv[2]), "60");
    EXPECT_STREQ((char *)objectGetVal(psetex->argv[2]), "1500");
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
    server.cmd_time_snapshot = previousSnapshot;
    freeTestClient(setex);
    freeTestClient(psetex);
}


TEST_F(BgIterationTest, modulePropagationSetexRelativeOverflowTerminates_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    expectReadKey(it, 1); // Key 0 is past and represented; key 2 is queued.

    mstime_t previousSnapshot = server.cmd_time_snapshot;
    server.cmd_time_snapshot = mstime();
    const char *setexArgs[] = {keyStr(0), "9223372036854775", "new"};
    client *setex = getCommandClient(0, "setex", setexArgs, 3);
    simulateModulePropagation(setex);

    EXPECT_TRUE(bgIteratorIsTerminating(it));
    server.cmd_time_snapshot = previousSnapshot;
    expectTerminated(it);
    freeTestClient(setex);
}


TEST_F(BgIterationTest, modulePropagationPsetexUnconvertibleRelativeExpireTerminates_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    expectReadKey(it, 1); // Key 0 is past and represented; key 2 is queued.

    const char *psetexArgs[] = {keyStr(0), "not-a-number", "new"};
    client *psetex = getCommandClient(0, "psetex", psetexArgs, 3);
    simulateModulePropagation(psetex);

    EXPECT_TRUE(bgIteratorIsTerminating(it));
    expectTerminated(it);
    freeTestClient(psetex);
}


// EXPIRE/PEXPIRE propagated for a represented key must be rewritten to PEXPIREAT using the
// primary's absolute deadline, preserving options and leaving the original arguments untouched.
TEST_F(BgIterationTest, modulePropagationExpireRelativeRepresentedKey_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    expectReadKey(it, 1); // Key 0 is past and represented; key 2 is queued.

    mstime_t previousSnapshot = server.cmd_time_snapshot;
    server.cmd_time_snapshot = mstime();

    const char *expireArgs[] = {keyStr(0), "60"};
    client *expire = getCommandClient(0, "expire", expireArgs, 2);
    simulateModulePropagation(expire);

    const char *pexpireArgs[] = {keyStr(0), "1500", "XX", "GT"};
    client *pexpire = getCommandClient(0, "pexpire", pexpireArgs, 4);
    simulateModulePropagation(pexpire);

    const char *expireNxArgs[] = {keyStr(0), "30", "NX"};
    client *expireNx = getCommandClient(0, "expire", expireNxArgs, 3);
    simulateModulePropagation(expireNx);

    char pexpireatDeadline[32];
    snprintf(pexpireatDeadline, sizeof(pexpireatDeadline), "%lld",
             (long long)(server.cmd_time_snapshot + 123456789));
    const char *pexpireatArgs[] = {keyStr(0), pexpireatDeadline};
    client *pexpireat = getCommandClient(0, "pexpireat", pexpireatArgs, 2);
    simulateModulePropagation(pexpireat);

    expectReadKey(it, 2);
    expectReadExpireReplicationWithDeadline(it, expire, server.cmd_time_snapshot + 60000, 0,
                                            nullptr);
    const char *pexpireOptions[] = {"XX", "GT"};
    expectReadExpireReplicationWithDeadline(it, pexpire, server.cmd_time_snapshot + 1500, 2,
                                            pexpireOptions);
    const char *nxOptions[] = {"NX"};
    expectReadExpireReplicationWithDeadline(it, expireNx, server.cmd_time_snapshot + 30000, 1,
                                            nxOptions);
    expectReadReplication(it, pexpireat);
    EXPECT_STREQ((char *)objectGetVal(expire->argv[2]), "60");
    EXPECT_STREQ((char *)objectGetVal(pexpire->argv[2]), "1500");
    EXPECT_STREQ((char *)objectGetVal(pexpire->argv[3]), "XX");
    EXPECT_STREQ((char *)objectGetVal(pexpire->argv[4]), "GT");
    EXPECT_STREQ((char *)objectGetVal(expireNx->argv[2]), "30");
    EXPECT_STREQ((char *)objectGetVal(expireNx->argv[3]), "NX");
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
    server.cmd_time_snapshot = previousSnapshot;
    freeTestClient(expire);
    freeTestClient(pexpire);
    freeTestClient(expireNx);
    freeTestClient(pexpireat);
}


// If a module-propagated relative expiration command cannot be converted safely, terminate the
// sync instead of replaying the relative expiration against the replica's later clock.
TEST_F(BgIterationTest, modulePropagationExpireRelativeUnconvertibleTerminates_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    expectReadKey(it, 1); // Key 0 is past and represented; key 2 is queued.

    const char *expireArgs[] = {keyStr(0), "not-a-number"};
    client *expire = getCommandClient(0, "expire", expireArgs, 2);
    simulateModulePropagation(expire);

    EXPECT_TRUE(bgIteratorIsTerminating(it));
    expectTerminated(it);
    freeTestClient(expire);
}


TEST_F(BgIterationTest, modulePropagationPexpireRelativeOverflowTerminates_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    expectReadKey(it, 1); // Key 0 is past and represented; key 2 is queued.

    mstime_t previousSnapshot = server.cmd_time_snapshot;
    server.cmd_time_snapshot = mstime();
    const char *pexpireArgs[] = {keyStr(0), "9223372036854775807"};
    client *pexpire = getCommandClient(0, "pexpire", pexpireArgs, 2);
    simulateModulePropagation(pexpire);

    EXPECT_TRUE(bgIteratorIsTerminating(it));
    server.cmd_time_snapshot = previousSnapshot;
    expectTerminated(it);
    freeTestClient(pexpire);
}


// Replicate-before-create has the same requirement: SET KEEPTTL would make an unexpired replica
// key, so suppress it and deliver the local key's final value and expiration as a snapshot.
TEST_F(BgIterationTest, modulePropagationReplicateBeforeSetKeepTtlDefersCreatedKey_eventual) {
    bgIteration_unitTestEnableCloning(512, 1024 * 1024);
    simpleDelItem(0); // B0 is missing when the iterator starts.
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1); // B bucket passed; key 2 is queued.

    const char *setArgs[] = {keyStr(0), "new", "KEEPTTL"};
    client *set = getCommandClient(0, "set", setArgs, 3);
    simulateModulePropagation(set); // Do not create an incomplete replica key.
    addKeyToDb(0, keyStr(0), "new");
    long long expireAt = mstime() + 60000;
    robj *key = createStringObjectFromCString(keyStr(0));
    setExpire(NULL, server.db[0], key, expireAt);
    decrRefCount(key);

    bgIteration_flushDeferredModuleWrites();
    expectReadKey(it, 2);
    bgIteration_feedIterators();
    bgIteratorItem *item = bgIteratorRead(it);
    bgIteration_feedIterators();
    ASSERT_EQ(item->type, BGITERATOR_ITEM_DBENTRY);
    EXPECT_TRUE(item->u.dbe.is_cloned);
    EXPECT_STREQ(objectGetKey(item->u.dbe.de), keyStr(0));
    EXPECT_THAT(item->u.dbe.de, robjEqualsStr("new"));
    EXPECT_EQ(objectGetExpire(item->u.dbe.de), expireAt);
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
    freeTestClient(set);
}


// A non-creating command cannot erase uncertainty left by an earlier command whose create behavior
// is unknown.  Terminate if the module later creates the key, rather than queueing a potentially
// duplicate image to a replica that may already have the key.
TEST_F(BgIterationTest, modulePropagationConditionalSetKeepsUnknownCreationState_eventual) {
    simpleDelItem(0); // B0 is missing when the iterator starts.
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1); // B bucket passed; key 2 is queued.

    const char *getsetArgs[] = {keyStr(0), "from-getset"};
    client *getset = getCommandClient(0, "getset", getsetArgs, 2);
    simulateModulePropagation(getset); // GETSET is conservatively classified as unknown.

    const char *setArgs[] = {keyStr(0), "new", "XX"};
    client *set = getCommandClient(0, "set", setArgs, 3);
    simulateModulePropagation(set); // SET XX must not clear the earlier uncertainty.
    addKeyToDb(0, keyStr(0), "new");

    expectTerminated(it);
    freeTestClient(set);
    freeTestClient(getset);
}


// Conditional SET forms are not unconditional overwrites.  When the key was created during the
// iteration, omit the command and deliver the local image rather than replaying it on a missing
// replica key where the condition could succeed.
TEST_F(BgIterationTest, modulePropagationConditionalSetOnCreatedKeyDefersSnapshot_eventual) {
    const char *setNxArgs[] = {keyStr(0), "new", "NX"};
    expectConditionalSetOnCreatedKeyDefersSnapshot(setNxArgs, 3, "old");

    const char *setIfneArgs[] = {keyStr(0), "new", "IFNE", "old"};
    expectConditionalSetOnCreatedKeyDefersSnapshot(setIfneArgs, 4, "old");

    const char *setGetArgs[] = {keyStr(0), "new", "GET"};
    expectConditionalSetOnCreatedKeyDefersSnapshot(setGetArgs, 3, "new");
}


// A creating command for a missing key must not erase creation uncertainty left by an earlier
// command that may have created a different value type on the replica.
TEST_F(BgIterationTest, modulePropagationUnknownCreateThenCreatorTerminatesOnLocalCreate_eventual) {
    simpleDelItem(0); // B0 is missing when the iterator starts.
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1); // B bucket passed; key 2 is queued.

    const char *getsetArgs[] = {keyStr(0), "from-getset"};
    client *getset = getCommandClient(0, "getset", getsetArgs, 2);
    simulateModulePropagation(getset);

    const char *lpushArgs[] = {keyStr(0), "elem"};
    client *lpush = getCommandClient(0, "lpush", lpushArgs, 2);
    simulateModulePropagation(lpush); // Must preserve the earlier unknown create state.

    addKeyToDb(0, keyStr(0), "new");
    expectTerminated(it);
    freeTestClient(lpush);
    freeTestClient(getset);
}


// An OW-only command is not guaranteed to create its destination; for example, SINTERSTORE can
// delete the destination when the intersection is empty.  A local create after propagating one
// must terminate the sync instead of being treated as already represented.
TEST_F(BgIterationTest, modulePropagationOverwriteOnlyMissingKeyTerminatesOnCreate_eventual) {
    simpleDelItem(0); // Destination B0 is missing when the iterator starts.
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKeySequence(it, 1, 5); // H0 is represented; B0 is still missing on the replica.

    const char *sinterstoreArgs[] = {keyStr(0), keyStr(5)};
    client *sinterstore = getCommandClient(0, "sinterstore", sinterstoreArgs, 2);
    simulateModulePropagation(sinterstore);
    EXPECT_FALSE(bgIteratorIsTerminating(it));
    addKeyToDb(0, keyStr(0), "new"); // Must not be skipped as already represented.

    expectTerminated(it);
    freeTestClient(sinterstore);
}


// The unknown-create termination warning must not expose key names when user data is hidden.
TEST_F(BgIterationTest, modulePropagationUnknownCreateRedactsKeyInLog_eventual) {
    char logpath[256];
    const char *tmpdir = getenv("TMPDIR");
    snprintf(logpath, sizeof(logpath), "%s/bgiteration-log-XXXXXX", tmpdir ? tmpdir : "/tmp");
    int fd = mkstemp(logpath);
    ASSERT_GE(fd, 0);
    close(fd);

    char *previousLogfile = server.logfile;
    int previousHide = server.hide_user_data_from_log;
    server.logfile = logpath;
    server.hide_user_data_from_log = 1;

    simpleDelItem(0); // B0 is missing when the iterator starts.
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1); // B bucket passed; key 2 is queued.

    const char *getsetArgs[] = {keyStr(0), "from-getset"};
    client *getset = getCommandClient(0, "getset", getsetArgs, 2);
    simulateModulePropagation(getset);
    addKeyToDb(0, keyStr(0), "new");

    expectTerminated(it);
    freeTestClient(getset);

    FILE *fp = fopen(logpath, "r");
    char logbuf[2048] = {0};
    if (fp != NULL) {
        size_t bytesRead = fread(logbuf, 1, sizeof(logbuf) - 1, fp);
        (void)bytesRead;
        fclose(fp);
    }
    unlink(logpath);
    server.logfile = previousLogfile;
    server.hide_user_data_from_log = previousHide;

    ASSERT_NE(fp, NULL);
    EXPECT_NE(strstr(logbuf, "module created key"), NULL);
    EXPECT_EQ(strstr(logbuf, keyStr(0)), NULL);
    EXPECT_NE(strstr(logbuf, "*redacted*"), NULL);
}


// SET with an absolute deadline can already be expired and does not guarantee creation of a
// missing key.  Defer its final image instead of marking the replica key represented.
TEST_F(BgIterationTest, modulePropagationSetAbsoluteExpireMissingKeySnapshotsCreate_eventual) {
    bgIteration_unitTestEnableCloning(512, 1024 * 1024);
    simpleDelItem(0); // B0 is missing when the iterator starts.
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1); // B bucket passed; key 2 is queued.

    const char *setArgs[] = {keyStr(0), "new", "PXAT", "123456"};
    client *set = getCommandClient(0, "set", setArgs, 4);
    simulateModulePropagation(set);
    addKeyToDb(0, keyStr(0), "new");

    bgIteration_flushDeferredModuleWrites();
    expectReadKey(it, 2);
    expectReadExpeditedKey(it, 0, "new");
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
    freeTestClient(set);
}


// LINSERT carries INSERT but leaves a missing key absent.  Replay it, then deliver the local
// create as a deferred snapshot.
TEST_F(BgIterationTest, modulePropagationLinsertMissingKeySnapshotsLocalCreate_eventual) {
    const char *linsertArgs[] = {keyStr(0), "BEFORE", "pivot", "elem"};
    expectMissingKeyReplaySnapshotsLocalCreate(
        getCommandClient(0, "linsert", linsertArgs, 4));
}


// PFMERGE only creates its destination.  A missing source remains absent on the replica, so a
// later local create of that source must be snapshotted.
TEST_F(BgIterationTest, modulePropagationPfmergeSourceMissingKeySnapshotsLocalCreate_eventual) {
    bgIteration_unitTestEnableCloning(512, 1024 * 1024);
    simpleDelItem(1); // Source B1 is missing when the iterator starts; destination B0 exists.
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    expectReadKey(it, 2); // B bucket passed; B1 is missing.

    const char *pfmergeArgs[] = {keyStr(0), keyStr(1)};
    client *pfmerge = getCommandClient(0, "pfmerge", pfmergeArgs, 2);
    simulateModulePropagation(pfmerge);
    addKeyToDb(0, keyStr(1), "new");

    bgIteration_flushDeferredModuleWrites();
    expectReadKey(it, 3);
    expectReadKey(it, 4);
    expectReadReplication(it, pfmerge);
    expectReadExpeditedKey(it, 1, "new");
    expectReadKeySequence(it, 5, LAST_ITEM);
    expectReadComplete(it);
    freeTestClient(pfmerge);
}


// XGROUP CREATE without MKSTREAM errors when the stream is missing and does not create the key,
// so the local create must be snapshotted.
TEST_F(BgIterationTest, modulePropagationXgroupCreateWithoutMkstreamSnapshotsLocalCreate_eventual) {
    const char *xgroupArgs[] = {"CREATE", keyStr(0), "g", "$"};
    expectMissingKeyReplaySnapshotsLocalCreate(
        getSubcommandClient(0, "xgroup", xgroupArgs, 4));
}


// XGROUP CREATECONSUMER records the current execution time and must not be replayed raw.
TEST_F(BgIterationTest, modulePropagationXgroupCreateconsumerTerminates_eventual) {
    const char *xgroupArgs[] = {"CREATECONSUMER", keyStr(0), "g", "consumer"};
    expectRepresentedKeyReplayTerminates(
        getSubcommandClient(0, "xgroup", xgroupArgs, 4));
}


// Conditional INSERT commands can leave a missing destination absent.  A local create after
// propagating one must terminate rather than skip its image.
TEST_F(BgIterationTest, modulePropagationConditionalInsertMissingKeyTerminatesOnCreate_eventual) {
    const char *smoveArgs[] = {keyStr(5), keyStr(0), "member"};
    expectMissingKeyReplayTerminatesOnCreate(getCommandClient(0, "smove", smoveArgs, 3));

    const char *lmoveArgs[] = {keyStr(5), keyStr(0), "LEFT", "RIGHT"};
    expectMissingKeyReplayTerminatesOnCreate(getCommandClient(0, "lmove", lmoveArgs, 4));

    const char *rpoplpushArgs[] = {keyStr(5), keyStr(0)};
    expectMissingKeyReplayTerminatesOnCreate(
        getCommandClient(0, "rpoplpush", rpoplpushArgs, 2));

    const char *msetnxArgs[] = {keyStr(0), "new"};
    expectMissingKeyReplayTerminatesOnCreate(getCommandClient(0, "msetnx", msetnxArgs, 2));

    const char *renamenxArgs[] = {keyStr(5), keyStr(0)};
    expectMissingKeyReplayTerminatesOnCreate(
        getCommandClient(0, "renamenx", renamenxArgs, 2));

    const char *xgroupBadIdArgs[] = {"CREATE", keyStr(0), "g", "not-an-id", "MKSTREAM"};
    expectMissingKeyReplayTerminatesOnCreate(
        getSubcommandClient(0, "xgroup", xgroupBadIdArgs, 5));

    const char *xgroupBadOptionArgs[] = {"CREATE", keyStr(0), "g", "$", "MKSTREAM", "BOGUS"};
    expectMissingKeyReplayTerminatesOnCreate(
        getSubcommandClient(0, "xgroup", xgroupBadOptionArgs, 6));
}


// Explicit unconditional creators still represent a missing key directly.
TEST_F(BgIterationTest, modulePropagationUnconditionalCreatorsRepresentMissingKey_eventual) {
    const char *hsetArgs[] = {keyStr(0), "f", "v"};
    expectMissingKeyReplayRepresentsCreate(getCommandClient(0, "hset", hsetArgs, 3));

    const char *saddArgs[] = {keyStr(0), "m"};
    expectMissingKeyReplayRepresentsCreate(getCommandClient(0, "sadd", saddArgs, 2));

    const char *lpushArgs[] = {keyStr(0), "e"};
    expectMissingKeyReplayRepresentsCreate(getCommandClient(0, "lpush", lpushArgs, 2));

    const char *setnxArgs[] = {keyStr(0), "v"};
    expectMissingKeyReplayRepresentsCreate(getCommandClient(0, "setnx", setnxArgs, 2));

    const char *xgroupArgs[] = {"CREATE", keyStr(0), "g", "$", "MKSTREAM"};
    expectMissingKeyReplayRepresentsCreate(getSubcommandClient(0, "xgroup", xgroupArgs, 5));

    const char *xgroupEntriesArgs[] = {"CREATE", keyStr(0), "g", "$",
                                       "ENTRIESREAD", "5", "MKSTREAM"};
    expectMissingKeyReplayRepresentsCreate(
        getSubcommandClient(0, "xgroup", xgroupEntriesArgs, 7));
}


// Blocking commands cannot be replayed inline by the RDB loader.
TEST_F(BgIterationTest, modulePropagationBlockingCommandTerminates_eventual) {
    const char *blmoveArgs[] = {keyStr(0), keyStr(1), "LEFT", "RIGHT", "0"};
    expectRepresentedKeyReplayTerminates(getCommandClient(0, "blmove", blmoveArgs, 5));
}


// MIGRATE performs network operations and is rewritten to DEL on normal propagation.
TEST_F(BgIterationTest, modulePropagationMigrateTerminates_eventual) {
    const char *migrateArgs[] = {"127.0.0.1", "6379", keyStr(0), "0", "1000"};
    expectRepresentedKeyReplayTerminates(getCommandClient(0, "migrate", migrateArgs, 5));
}


// Raw replay of commands whose normal propagation rewrites relative time, generated IDs, random
// choices, float text, or blocking behavior cannot be reproduced on the replica.
TEST_F(BgIterationTest, modulePropagationUnsafeReplayTerminates_eventual) {
    const char *getexArgs[] = {keyStr(0), "EX", "10"};
    expectRepresentedKeyReplayTerminates(getCommandClient(0, "getex", getexArgs, 3));

    const char *hgetexArgs[] = {keyStr(0), "EX", "10", "FIELDS", "1", "f"};
    expectRepresentedKeyReplayTerminates(getCommandClient(0, "hgetex", hgetexArgs, 6));

    const char *hgetexPersistArgs[] = {keyStr(0), "PERSIST", "FIELDS", "1", "f"};
    expectRepresentedKeyReplayTerminates(
        getCommandClient(0, "hgetex", hgetexPersistArgs, 5));

    const char *hsetexArgs[] = {keyStr(0), "EX", "10", "FIELDS", "1", "f", "v"};
    expectRepresentedKeyReplayTerminates(getCommandClient(0, "hsetex", hsetexArgs, 7));

    const char *hsetexAbsoluteArgs[] = {keyStr(0), "PXAT", "123456", "FIELDS", "1", "f", "v"};
    expectRepresentedKeyReplayTerminates(
        getCommandClient(0, "hsetex", hsetexAbsoluteArgs, 7));

    const char *hdelArgs[] = {keyStr(0), "f"};
    expectRepresentedKeyReplayTerminates(getCommandClient(0, "hdel", hdelArgs, 2));

    const char *hgetdelArgs[] = {keyStr(0), "FIELDS", "1", "f"};
    expectRepresentedKeyReplayTerminates(getCommandClient(0, "hgetdel", hgetdelArgs, 4));

    const char *hpersistArgs[] = {keyStr(0), "FIELDS", "1", "f"};
    expectRepresentedKeyReplayTerminates(getCommandClient(0, "hpersist", hpersistArgs, 4));

    const char *hincrbyArgs[] = {keyStr(0), "f", "1"};
    expectRepresentedKeyReplayTerminates(getCommandClient(0, "hincrby", hincrbyArgs, 3));

    const char *hincrbyfloatArgs[] = {keyStr(0), "f", "1.5"};
    expectRepresentedKeyReplayTerminates(
        getCommandClient(0, "hincrbyfloat", hincrbyfloatArgs, 3));

    const char *hsetnxArgs[] = {keyStr(0), "f", "v"};
    expectRepresentedKeyReplayTerminates(getCommandClient(0, "hsetnx", hsetnxArgs, 3));

    const char *hexpireatArgs[] = {keyStr(0), "123456", "FIELDS", "1", "f"};
    expectRepresentedKeyReplayTerminates(getCommandClient(0, "hexpireat", hexpireatArgs, 5));

    const char *hpexpireatArgs[] = {keyStr(0), "123456", "FIELDS", "1", "f"};
    expectRepresentedKeyReplayTerminates(getCommandClient(0, "hpexpireat", hpexpireatArgs, 5));

    const char *msetexArgs[] = {"1", keyStr(0), "v", "EX", "10"};
    expectRepresentedKeyReplayTerminates(getCommandClient(0, "msetex", msetexArgs, 5));

    const char *increxArgs[] = {keyStr(0), "EX", "10"};
    expectRepresentedKeyReplayTerminates(getCommandClient(0, "increx", increxArgs, 3));

    const char *restoreArgs[] = {keyStr(0), "60", "payload"};
    expectRepresentedKeyReplayTerminates(getCommandClient(0, "restore", restoreArgs, 3));

    const char *xaddArgs[] = {keyStr(0), "*", "f", "v"};
    expectRepresentedKeyReplayTerminates(getCommandClient(0, "xadd", xaddArgs, 4));

    const char *xaddLimitArgs[] = {keyStr(0), "MAXLEN", "10", "LIMIT", "5", "1-0", "f", "v"};
    expectRepresentedKeyReplayTerminates(getCommandClient(0, "xadd", xaddLimitArgs, 8));

    const char *xtrimArgs[] = {keyStr(0), "MAXLEN", "~", "0"};
    expectRepresentedKeyReplayTerminates(getCommandClient(0, "xtrim", xtrimArgs, 4));

    const char *xclaimArgs[] = {keyStr(0), "g", "c", "0", "1-0"};
    expectRepresentedKeyReplayTerminates(getCommandClient(0, "xclaim", xclaimArgs, 5));

    const char *xautoclaimArgs[] = {keyStr(0), "g", "c", "0", "0-0"};
    expectRepresentedKeyReplayTerminates(
        getCommandClient(0, "xautoclaim", xautoclaimArgs, 5));

    const char *sortArgs[] = {keyStr(0), "STORE", keyStr(1)};
    expectRepresentedKeyReplayTerminates(getCommandClient(0, "sort", sortArgs, 3));

    const char *sortroArgs[] = {keyStr(0)};
    expectRepresentedKeyReplayTerminates(getCommandClient(0, "sort_ro", sortroArgs, 1));

    const char *incrbyfloatArgs[] = {keyStr(0), "1.5"};
    expectRepresentedKeyReplayTerminates(
        getCommandClient(0, "incrbyfloat", incrbyfloatArgs, 2));

    const char *spopArgs[] = {keyStr(0)};
    expectRepresentedKeyReplayTerminates(getCommandClient(0, "spop", spopArgs, 1));

    const char *hexpireArgs[] = {keyStr(0), "10", "FIELDS", "1", "f"};
    expectRepresentedKeyReplayTerminates(getCommandClient(0, "hexpire", hexpireArgs, 5));

    const char *hpexpireArgs[] = {keyStr(0), "10", "FIELDS", "1", "f"};
    expectRepresentedKeyReplayTerminates(getCommandClient(0, "hpexpire", hpexpireArgs, 5));
}


// Exact stream trimming and explicit XADD IDs remain deterministic and replayable.
TEST_F(BgIterationTest, modulePropagationDeterministicStreamReplayAllowed_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    expectReadKey(it, 1); // Key 0 is past and represented; key 2 is queued.

    const char *xaddArgs[] = {keyStr(0), "MAXLEN", "=", "10", "1-0", "f", "v"};
    client *xadd = getCommandClient(0, "xadd", xaddArgs, 7);
    simulateModulePropagation(xadd);

    const char *xtrimArgs[] = {keyStr(0), "MAXLEN", "=", "0"};
    client *xtrim = getCommandClient(0, "xtrim", xtrimArgs, 4);
    simulateModulePropagation(xtrim);

    expectReadKey(it, 2);
    expectReadReplication(it, xadd);
    expectReadReplication(it, xtrim);
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
    freeTestClient(xadd);
    freeTestClient(xtrim);
}


// Past absolute deadlines would delete/avoid the key on a primary, but loading-time replay ignores
// expiration and would retain it on the replica.  All such forms must terminate instead.
TEST_F(BgIterationTest, modulePropagationPastAbsoluteExpireReplayTerminates_eventual) {
    mstime_t previousSnapshot = server.cmd_time_snapshot;
    server.cmd_time_snapshot = mstime();

    const char *setPastArgs[] = {keyStr(0), "v", "PXAT", "1"};
    expectRepresentedKeyReplayTerminates(getCommandClient(0, "set", setPastArgs, 4));

    const char *getexPastArgs[] = {keyStr(0), "PXAT", "1"};
    expectRepresentedKeyReplayTerminates(getCommandClient(0, "getex", getexPastArgs, 3));

    const char *expireatArgs[] = {keyStr(0), "1"};
    expectRepresentedKeyReplayTerminates(getCommandClient(0, "expireat", expireatArgs, 2));

    const char *pexpireatArgs[] = {keyStr(0), "1"};
    expectRepresentedKeyReplayTerminates(getCommandClient(0, "pexpireat", pexpireatArgs, 2));

    const char *restorePastArgs[] = {keyStr(0), "1", "payload", "ABSTTL"};
    expectRepresentedKeyReplayTerminates(getCommandClient(0, "restore", restorePastArgs, 4));

    const char *expireZeroArgs[] = {keyStr(0), "0"};
    expectRepresentedKeyReplayTerminates(getCommandClient(0, "expire", expireZeroArgs, 2));

    const char *pexpireNegativeArgs[] = {keyStr(0), "-5"};
    expectRepresentedKeyReplayTerminates(
        getCommandClient(0, "pexpire", pexpireNegativeArgs, 2));

    const char *msetexPastArgs[] = {"1", keyStr(0), "v", "PXAT", "1"};
    expectRepresentedKeyReplayTerminates(getCommandClient(0, "msetex", msetexPastArgs, 5));

    server.cmd_time_snapshot = previousSnapshot;
}


// Absolute expiration forms and PERSIST remain safe to replay for represented keys.
TEST_F(BgIterationTest, modulePropagationAbsoluteExpireReplayAllowed_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    expectReadKey(it, 1); // Key 0 is past and represented; key 2 is queued.

    mstime_t previousSnapshot = server.cmd_time_snapshot;
    server.cmd_time_snapshot = mstime();
    char deadline[32];
    snprintf(deadline, sizeof(deadline), "%lld", (long long)(server.cmd_time_snapshot + 123456789));

    const char *getexArgs[] = {keyStr(0), "PERSIST"};
    client *getex = getCommandClient(0, "getex", getexArgs, 2);
    simulateModulePropagation(getex);

    const char *msetexArgs[] = {"1", keyStr(0), "v", "PXAT", deadline};
    client *msetex = getCommandClient(0, "msetex", msetexArgs, 5);
    simulateModulePropagation(msetex);

    const char *restoreArgs[] = {keyStr(0), deadline, "payload", "ABSTTL"};
    client *restore = getCommandClient(0, "restore", restoreArgs, 4);
    simulateModulePropagation(restore);

    expectReadKey(it, 2);
    expectReadReplication(it, getex);
    expectReadReplication(it, msetex);
    expectReadReplication(it, restore);
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
    server.cmd_time_snapshot = previousSnapshot;
    freeTestClient(getex);
    freeTestClient(msetex);
    freeTestClient(restore);
}


// A normal command invoked later in the same module callback must not overtake the image deferred
// by an earlier propagation.  Since the image cannot be serialized before the callback ends,
// terminate the sync rather than sending APPEND before a DBENTRY for the same key.
TEST_F(BgIterationTest, moduleCallCommandOnDeferredKeyTerminates_eventual) {
    simpleDelItem(0); // B0 is missing when the iterator starts.
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1); // B bucket passed; key 2 is queued.

    addKeyToDb(0, keyStr(0), "1");
    const char *incrArgs[] = {keyStr(0)};
    client *incr = getCommandClient(0, "incr", incrArgs, 1);
    simulateModulePropagation(incr); // The missing replica key needs a deferred final image.

    const char *appendArgs[] = {keyStr(0), "x"};
    client *append = getCommandClient(0, "append", appendArgs, 2);
    simulateUnblockedWrite_inCall(append);
    robj *value = createStringObjectFromCString("1x");
    setKey(append, append->db, append->argv[1], &value, SETKEY_ADD_OR_UPDATE);
    bgIteration_handleCommandReplication(append->db->id, append->cmd, append->argc, append->argv);
    server.in_call--;

    expectTerminated(it);
    freeTestClient(append);
    freeTestClient(incr);
}


// A later module propagation on a key already deferred to a final image must not be replayed on
// its own.  The final image includes the local effect of both SET and INCR.
TEST_F(BgIterationTest, modulePropagationOnDeferredKeyUsesFinalImage_eventual) {
    bgIteration_unitTestEnableCloning(512, 1024 * 1024);
    simpleDelItem(0); // B0 is missing when the iterator starts.
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1); // B bucket passed; key 2 is queued.

    const char *setArgs[] = {keyStr(0), "10", "KEEPTTL"};
    client *set = getCommandClient(0, "set", setArgs, 3);
    simulateModulePropagation(set); // Defer the complete image of this newly created key.

    const char *incrArgs[] = {keyStr(0)};
    client *incr = getCommandClient(0, "incr", incrArgs, 1);
    simulateModulePropagation(incr); // Its local effect is included in the deferred image.
    addKeyToDb(0, keyStr(0), "11");

    bgIteration_flushDeferredModuleWrites();
    expectReadKey(it, 2);
    expectReadExpeditedKey(it, 0, "11");
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
    freeTestClient(incr);
    freeTestClient(set);
}


// An unsupported module command must still terminate when its key has a deferred snapshot.
// MOVE names only its source key, so skipping it would leave the destination database stale.
TEST_F(BgIterationTest, modulePropagationMoveWithDeferredKeyTerminates_eventual) {
    simpleDelItem(0);
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1); // The source key's bucket has passed.

    const char *setArgs[] = {keyStr(0), "10", "KEEPTTL"};
    client *set = getCommandClient(0, "set", setArgs, 3);
    simulateModulePropagation(set);

    const char *moveArgs[] = {keyStr(0), "1"};
    client *move = getCommandClient(0, "move", moveArgs, 2);
    simulateModulePropagation(move);
    EXPECT_TRUE(bgIteratorIsTerminating(it));

    expectTerminated(it);
    freeTestClient(move);
    freeTestClient(set);
}


// A later module command that mixes a deferred key with a represented key cannot be suppressed
// safely for only one key.  Terminate so the next full sync reconstructs both final values.
TEST_F(BgIterationTest, modulePropagationMixedDeferredKeysTerminates_eventual) {
    bgIteration_unitTestEnableCloning(512, 1024 * 1024);
    simpleDelItem(0); // B0 is missing when the iterator starts.
    simpleDelItem(6); // H1 is also missing, but still ahead of the scan.
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1); // B bucket passed; key 2 is queued.

    const char *setBArgs[] = {keyStr(0), "10", "KEEPTTL"};
    client *setB = getCommandClient(0, "set", setBArgs, 3);
    simulateModulePropagation(setB); // B0 is assigned a deferred final image.

    const char *setHArgs[] = {keyStr(6), "5"};
    client *setH = getCommandClient(0, "set", setHArgs, 2);
    simulateModulePropagation(setH); // H1 is represented by this direct SET.
    addKeyToDb(0, keyStr(6), "5");

    const char *msetArgs[] = {keyStr(0), "11", keyStr(6), "6"};
    client *mset = getCommandClient(0, "mset", msetArgs, 4);
    simulateModulePropagation(mset); // Cannot suppress only B0 while replaying H1.
    EXPECT_TRUE(bgIteratorIsTerminating(it));
    bgIteration_flushDeferredModuleWrites();

    expectTerminated(it);
    freeTestClient(mset);
    freeTestClient(setH);
    freeTestClient(setB);
}


// Same ordering for a future key: the replicated SET creates the key on the replica, so the
// scan must skip the locally created entry instead of emitting a duplicate key.
TEST_F(BgIterationTest, modulePropagationReplicateBeforeLocalWriteFuture_eventual) {
    simpleDelItem(6); // H1 is missing and still in the future when the iterator starts.
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0); // Keys 1 & 2 are queued.

    const char *setArgs[] = {keyStr(6), "new"};
    client *c = getCommandClient(0, "set", setArgs, 2);
    simulateModulePropagation(c);    // Replicate before the local write.
    addKeyToDb(0, keyStr(6), "new"); // Local write afterwards must not cause a duplicate.

    expectReadKeySequence(it, 1, 2);
    expectReadReplication(it, c);
    expectReadKeySequence(it, 3, 5);
    expectReadKeySequence(it, 7, LAST_ITEM);
    expectReadComplete(it);
    freeTestClient(c);
}


// Replicate-before-local-write also applies to non-idempotent commands on a missing key.  The
// missing key has no local value yet, so replaying INCR creates the same value on the replica.
// The KEEP record ensures the later local create is marked represented instead of being emitted
// again by the scan.
TEST_F(BgIterationTest, modulePropagationReplicateBeforeLocalWriteIncr_eventual) {
    simpleDelItem(6); // H1 is missing and still in the future when the iterator starts.
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0); // Keys 1 & 2 are queued.

    const char *incrArgs[] = {keyStr(6)};
    client *c = getCommandClient(0, "incr", incrArgs, 1);
    simulateModulePropagation(c);  // Missing key: replicate INCR immediately.
    addKeyToDb(0, keyStr(6), "1"); // Local create must not be emitted a second time.

    expectReadKeySequence(it, 1, 2);
    expectReadReplication(it, c);
    expectReadKeySequence(it, 3, 5);
    expectReadKeySequence(it, 7, LAST_ITEM);
    expectReadComplete(it);
    freeTestClient(c);
}


// Replicate-before-create must also work after the missing key's scan position has passed.  INCR
// creates the key on the replica, and the later local create must not be lost or emitted twice.
TEST_F(BgIterationTest, modulePropagationReplicateBeforeLocalWriteIncrPastCursor_eventual) {
    simpleDelItem(0); // B0 is missing when the iterator starts.
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1); // B bucket passed; key 2 is queued.

    const char *incrArgs[] = {keyStr(0)};
    client *c = getCommandClient(0, "incr", incrArgs, 1);
    simulateModulePropagation(c);  // The missing key is recorded as present on the replica.
    addKeyToDb(0, keyStr(0), "1"); // Local create follows propagation and is represented already.

    expectReadKey(it, 2);
    expectReadReplication(it, c);
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
    freeTestClient(c);
}


// A non-idempotent command on a created-but-unrepresented key cannot be replayed before the
// module's local write.  Defer one cloned final image until the execution unit ends.
TEST_F(BgIterationTest, modulePropagationReplicateBeforeWriteOnCreatedKey_eventual) {
    bgIteration_unitTestEnableCloning(512, 1024 * 1024);
    simpleDelItem(0); // B0 is missing when the iterator starts.
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1); // B bucket passed; key 2 is queued.

    addKeyToDb(0, keyStr(0), "1"); // Created during iteration, but not represented.
    const char *incrArgs[] = {keyStr(0)};
    client *c = getCommandClient(0, "incr", incrArgs, 1);
    simulateModulePropagation(c); // Do not replay against the missing replica key.
    robj *value = createStringObjectFromCString("2");
    setKey(c, c->db, c->argv[1], &value, SETKEY_ADD_OR_UPDATE); // Local write follows.

    bgIteration_flushDeferredModuleWrites();
    expectReadKey(it, 2);
    expectReadExpeditedKey(it, 0, "2");
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
    freeTestClient(c);
}


// A SET propagated for a missing key that was deleted earlier in the iteration (but never sent
// to the replica, since its bucket is still in the future) is still replicated directly.  The
// later local create is represented by that SET and must not be emitted again by the scan.
TEST_F(BgIterationTest, modulePropagationSetAfterDeletedFutureKey_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0); // Keys 1 & 2 are queued; key 6 is still in the future.

    simulateModuleDelete(6); // Deleted before its bucket is reached: not on the replica.
    const char *setArgs[] = {keyStr(6), "new"};
    client *c = getCommandClient(0, "set", setArgs, 2);
    simulateModulePropagation(c);    // Replicate before the local write.
    addKeyToDb(0, keyStr(6), "new"); // Local create must not cause a duplicate.

    expectReadKeySequence(it, 1, 2);
    expectReadReplication(it, c);
    expectReadKeySequence(it, 3, 5);
    expectReadKeySequence(it, 7, LAST_ITEM);
    expectReadComplete(it);
    freeTestClient(c);
}


// Same missing-key state for a non-idempotent command: replicating INCR before the local create
// recreates the same value on the replica, so the scan must skip the locally created entry.
TEST_F(BgIterationTest, modulePropagationIncrAfterDeletedFutureKey_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0); // Keys 1 & 2 are queued; key 6 is still in the future.

    simulateModuleDelete(6); // Deleted before its bucket is reached: not on the replica.
    const char *incrArgs[] = {keyStr(6)};
    client *c = getCommandClient(0, "incr", incrArgs, 1);
    simulateModulePropagation(c);  // Replicate before the local write.
    addKeyToDb(0, keyStr(6), "1"); // Local create must not be emitted a second time.

    expectReadKeySequence(it, 1, 2);
    expectReadReplication(it, c);
    expectReadKeySequence(it, 3, 5);
    expectReadKeySequence(it, 7, LAST_ITEM);
    expectReadComplete(it);
    freeTestClient(c);
}


// Replacing a dbEntry pointer must preserve its bgIteration metadata.  Here a key created during
// the iteration is modified in place in a passed scan position.  Its created_epoch must survive
// the dbEntry replacement so the module propagation replicates its value for the replica.
TEST_F(BgIterationTest, modulePropagationInPlaceCreatedPassedKey_eventual) {
    simpleDelItem(0);
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1); // B bucket passed; key 2 is queued.

    addKeyToDb(0, keyStr(0), "old"); // Created during iteration, not represented on the replica.
    const char *set6NewArgs[] = {keyStr(0), "6"};
    c = getCommandClient(0, "set", set6NewArgs, 2);
    simulateModuleInPlaceSet(c);
    simulateModulePropagation(c);

    expectReadKey(it, 2);
    expectReadReplication(it, c);
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
}


// Replacing a dbEntry pointer must preserve the represented record, not just the metadata.  After
// the key is marked represented by a replicated SET, an in-place update reallocates the dbEntry.
// A later module delete must still see the key as represented and replicate the DEL.
TEST_F(BgIterationTest, modulePropagationRepresentedSurvivesDbEntryReallocation_eventual) {
    simpleDelItem(0);
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1); // B bucket passed; key 2 is queued.

    addKeyToDb(0, keyStr(0), "old"); // Created during iteration, not represented yet.
    const char *setOldArgs[] = {keyStr(0), "old"};
    client *rep = getCommandClient(0, "set", setOldArgs, 2);
    simulateModulePropagation(rep); // Marks the entry represented and queues the SET.

    dbEntry *oldDe = getItem(0);
    const char *setNewArgs[] = {keyStr(0), "new"};
    client *inPlace = getCommandClient(0, "set", setNewArgs, 2);
    simulateModuleInPlaceSet(inPlace); // Replaces the dbEntry pointer.
    EXPECT_NE(oldDe, getItem(0));

    simulateModuleDelete(0);
    const char *delArgs[] = {keyStr(0)};
    client *del = getCommandClient(0, "del", delArgs, 1);
    simulateModulePropagation(del); // DEL must replay since the replica had the SET.

    expectReadKey(it, 2);
    expectReadReplication(it, rep);
    expectReadReplication(it, del);
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
    freeTestClient(inPlace);
    freeTestClient(rep);
    freeTestClient(del);
}


// Two iterators at different scan positions must make independent decisions for the same module
// write: the one that passed the key has it represented, while for the other one the replicated
// SET marks the future key represented so the scan does not emit it.
TEST_F(BgIterationTest, modulePropagationTwoIterators_eventual) {
    bgIterator *it1 = bgIteratorCreateFullScanIter("iter1", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                   iteratorCleanupFn, PRIVDATA);
    expectReadKey(it1, 0);
    expectReadKey(it1, 1); // Key 0 is past, key 2 is queued for iter1.

    bgIterator *it2 = bgIteratorCreateFullScanIter("iter2", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                   iteratorCleanupFn, PRIVDATA);
    // iter2 has not started scanning; key 0 is still in its future.

    const char *twoIterArgs[] = {keyStr(0), "new"};
    c = getCommandClient(0, "set", twoIterArgs, 2);
    simulateModuleStringSet(0, "new");
    simulateModulePropagation(c);

    // iter1: key 0 was passed, so replicate the SET.
    expectReadKey(it1, 2);
    expectReadReplication(it1, c);
    expectReadKeySequence(it1, 3, LAST_ITEM);
    expectReadComplete(it1);

    // iter2: key 0 was future, so replicate the SET and mark it represented by the command.
    expectReadReplication(it2, c);
    expectReadKeySequence(it2, 1, LAST_ITEM);
    expectReadComplete(it2);
}


// A non-terminating FLUSHDB must clear early_iterate_entries for the flushed DB across all scan
// slices, so stale dbEntry pointers are not retained after the DB entries are freed.
TEST_F(BgIterationTest, modulePropagationFlushDbClearsEarlyEntries_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0); // B bucket passed; keys 1 and 2 are queued.

    // Serialize two future keys from different DB0 scan buckets early.
    const char *c1Args[] = {keyStr(3), "x"};
    client *c1 = getCommandClient(0, "set", c1Args, 2);
    simulateModuleStringSet(3, "x");
    simulateModulePropagation(c1);
    const char *c2Args[] = {keyStr(6), "x"};
    client *c2 = getCommandClient(0, "set", c2Args, 2);
    simulateModuleStringSet(6, "x");
    simulateModulePropagation(c2);
    const char *c3Args[] = {keyStr(8), "x"};
    client *c3 = getCommandClient(1, "set", c3Args, 2);
    simulateModuleStringSet(8, "x");
    simulateModulePropagation(c3);
    EXPECT_EQ(bgIteration_unitTestEarlyEntryCount(it), 3u);

    // Flushing half the data (DB0) does not terminate this iterator, so it must clear only DB0's
    // early entries instead of keeping pointers to entries the flush frees.
    simulateFlushDB(0);
    EXPECT_EQ(bgIteration_unitTestEarlyEntryCount(it), 1u);

    freeTestClient(c1);
    freeTestClient(c2);
    freeTestClient(c3);
    bgIteratorTerminate(it);
    bgIteratorItem *item = bgIteratorRead(it);
    ASSERT_EQ(item->type, BGITERATOR_ITEM_TERMINATED);
    bgIteratorClose(it);
    bgIteration_feedIterators();
    EXPECT_EQ(cleanupCount, 1);
    EXPECT_TRUE(cleanupTerminated);
}


// A key re-created after its DEL was queued must be represented behind that DEL.  Replicating the
// new SET ahead of the DEL would make the replica see a second copy of the key while it still
// holds the old value, and the DEL would then remove the new value.
TEST_F(BgIterationTest, modulePropagationRecreatedKeyAfterQueuedDel_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    expectReadKey(it, 1); // Key 0 is past; key 2 is queued.

    simulateModuleDelete(0);
    const char *delArgs[] = {keyStr(0)};
    client *del = getCommandClient(0, "del", delArgs, 1);
    simulateModulePropagation(del);          // DEL is queued in the iterator's replication stream.
    bgIteration_flushDeferredModuleWrites(); // End the delete callback before the next callback.

    addKeyToDb(0, keyStr(0), "new"); // Re-create the key before the DEL is processed.
    const char *setArgs[] = {keyStr(0), "new"};
    client *set = getCommandClient(0, "set", setArgs, 2);
    simulateModulePropagation(set); // SET is replicated directly, behind the queued DEL.

    expectReadKey(it, 2);
    expectReadReplication(it, del);
    expectReadReplication(it, set);
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
    freeTestClient(del);
    freeTestClient(set);
}


// A full-overwrite replicated command for a missing key whose old value may still be on the
// replica creates the key there.  The later local recreate must stay represented so a subsequent
// delete is still replicated instead of leaving stale data on the replica.
TEST_F(BgIterationTest, modulePropagationDeleteThenSetExpireBeforeCreate_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    expectReadKey(it, 1); // Key 0 is past and represented; key 2 is queued.

    mstime_t previousSnapshot = server.cmd_time_snapshot;
    server.cmd_time_snapshot = mstime();

    simulateModuleDelete(0); // Deleted locally, but the replica still has the old key.

    const char *setArgs[] = {keyStr(0), "new", "EX", "60"};
    client *set = getCommandClient(0, "set", setArgs, 4);
    simulateModulePropagation(set);
    EXPECT_FALSE(bgIteratorIsTerminating(it));

    addKeyToDb(0, keyStr(0), "new"); // Local recreate is represented by the SET.
    bgIteration_flushDeferredModuleWrites();

    simulateModuleDelete(0); // A later delete must still be replicated to that replica.
    const char *delArgs[] = {keyStr(0)};
    client *del = getCommandClient(0, "del", delArgs, 1);
    simulateModulePropagation(del);

    expectReadKey(it, 2);
    expectReadSetReplicationWithDeadline(it, set, 3, server.cmd_time_snapshot + 60000);
    expectReadReplication(it, del);
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
    server.cmd_time_snapshot = previousSnapshot;
    freeTestClient(set);
    freeTestClient(del);
}


// Commands that depend on the old value of a missing key cannot be replayed while its previous
// value may still be on the replica.
TEST_F(BgIterationTest, modulePropagationConditionalSetAfterDeleteTerminates_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    expectReadKey(it, 1);

    simulateModuleDelete(0);
    const char *setArgs[] = {keyStr(0), "new", "NX"};
    client *set = getCommandClient(0, "set", setArgs, 3);
    simulateModulePropagation(set);

    EXPECT_TRUE(bgIteratorIsTerminating(it));
    expectTerminated(it);
    freeTestClient(set);
}


TEST_F(BgIterationTest, modulePropagationIncrementAfterDeleteTerminates_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    expectReadKey(it, 1);

    simulateModuleDelete(0);
    const char *incrArgs[] = {keyStr(0)};
    client *incr = getCommandClient(0, "incr", incrArgs, 1);
    simulateModulePropagation(incr);

    EXPECT_TRUE(bgIteratorIsTerminating(it));
    expectTerminated(it);
    freeTestClient(incr);
}


// When the module deletes and recreates a represented key locally before propagating a dependent
// command, the replica still has the old value.  A non-overwrite command must terminate.
TEST_F(BgIterationTest, modulePropagationDeleteRecreateThenIncrementTerminates_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    expectReadKey(it, 1);

    simulateModuleDelete(0);
    addKeyToDb(0, keyStr(0), "1"); // Local recreate while the replica still has the old value.

    const char *incrArgs[] = {keyStr(0)};
    client *incr = getCommandClient(0, "incr", incrArgs, 1);
    simulateModulePropagation(incr);

    EXPECT_TRUE(bgIteratorIsTerminating(it));
    expectTerminated(it);
    freeTestClient(incr);
}


// A delete following an unknown-create command must be replicated because the earlier command
// may have created the key on the replica.
TEST_F(BgIterationTest, modulePropagationReplicateDelAfterUnknownCreate_eventual) {
    simpleDelItem(0); // B0 is missing when the iterator starts.
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1); // B bucket passed; key 2 is queued.

    const char *getsetArgs[] = {keyStr(0), "from-getset"};
    client *getset = getCommandClient(0, "getset", getsetArgs, 2);
    simulateModulePropagation(getset);

    const char *delArgs[] = {keyStr(0)};
    client *del = getCommandClient(0, "del", delArgs, 1);
    simulateModulePropagation(del);
    EXPECT_FALSE(bgIteratorIsTerminating(it));
    bgIteration_flushDeferredModuleWrites();

    expectReadKey(it, 2);
    expectReadReplication(it, getset);
    expectReadReplication(it, del);
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
    freeTestClient(del);
    freeTestClient(getset);
}


// An unknown create followed by a replicated delete and a later local create must deliver the
// local image as a deferred snapshot behind the delete.
TEST_F(BgIterationTest, modulePropagationUnknownCreateThenDeleteSnapshotsLocalCreate_eventual) {
    bgIteration_unitTestEnableCloning(512, 1024 * 1024);
    simpleDelItem(0); // B0 is missing when the iterator starts.
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1); // B bucket passed; key 2 is queued.

    const char *getsetArgs[] = {keyStr(0), "from-getset"};
    client *getset = getCommandClient(0, "getset", getsetArgs, 2);
    simulateModulePropagation(getset);

    const char *delArgs[] = {keyStr(0)};
    client *del = getCommandClient(0, "del", delArgs, 1);
    simulateModulePropagation(del);
    EXPECT_FALSE(bgIteratorIsTerminating(it));

    addKeyToDb(0, keyStr(0), "new");
    bgIteration_flushDeferredModuleWrites();
    expectReadKey(it, 2);
    expectReadReplication(it, getset);
    expectReadReplication(it, del);
    expectReadExpeditedKey(it, 0, "new");
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
    freeTestClient(del);
    freeTestClient(getset);
}


// A module may propagate DEL while a represented key still exists, then delete and recreate it
// locally and propagate a dependent command.  Because the DEL is already queued, the recreated
// key can be delivered by a deferred snapshot without terminating the sync.
TEST_F(BgIterationTest, modulePropagationReplicateDelThenDeleteRecreateIncrement_eventual) {
    bgIteration_unitTestEnableCloning(512, 1024 * 1024);
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    expectReadKey(it, 1); // Key 0 is past and represented; key 2 is queued.

    const char *delArgs[] = {keyStr(0)};
    client *del = getCommandClient(0, "del", delArgs, 1);
    simulateModulePropagation(del);

    simulateModuleDelete(0);
    addKeyToDb(0, keyStr(0), "1");

    const char *incrArgs[] = {keyStr(0)};
    client *incr = getCommandClient(0, "incr", incrArgs, 1);
    simulateModulePropagation(incr);
    EXPECT_FALSE(bgIteratorIsTerminating(it));

    bgIteration_flushDeferredModuleWrites();
    expectReadKey(it, 2);
    expectReadReplication(it, del);
    expectReadExpeditedKey(it, 0, "1");
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
    freeTestClient(incr);
    freeTestClient(del);
}


// Same ordering when the represented key was created during the iteration and tracked in
// represented_entries rather than by scan position.
TEST_F(BgIterationTest, modulePropagationReplicateDelThenDeleteRecreateTracked_eventual) {
    bgIteration_unitTestEnableCloning(512, 1024 * 1024);
    simpleDelItem(0);
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1); // B bucket passed; key 2 is queued.

    addKeyToDb(0, keyStr(0), "old");
    const char *setArgs[] = {keyStr(0), "old"};
    client *set = getCommandClient(0, "set", setArgs, 2);
    simulateModulePropagation(set); // Marks the created key represented and queues SET.

    const char *delArgs[] = {keyStr(0)};
    client *del = getCommandClient(0, "del", delArgs, 1);
    simulateModulePropagation(del);

    simulateModuleDelete(0);
    addKeyToDb(0, keyStr(0), "1");

    const char *incrArgs[] = {keyStr(0)};
    client *incr = getCommandClient(0, "incr", incrArgs, 1);
    simulateModulePropagation(incr);
    EXPECT_FALSE(bgIteratorIsTerminating(it));

    bgIteration_flushDeferredModuleWrites();
    expectReadKey(it, 2);
    expectReadReplication(it, set);
    expectReadReplication(it, del);
    expectReadExpeditedKey(it, 0, "1");
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
    freeTestClient(incr);
    freeTestClient(del);
    freeTestClient(set);
}


// The MULTI framing injected around a read-only script must not terminate the sync when the
// script's lazy-expire DEL is decided outside the replication flags.  MULTI is simply not
// replicated, as before, and the DEL is decided by scan position.
TEST_F(BgIterationTest, nonModuleMultiFramingDoesNotTerminate_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    expectReadKey(it, 1); // Key 0 is past; key 2 is queued.

    const char *getArgs[] = {keyStr(6)};
    client *read = getCommandClient(0, "get", getArgs, 1);
    EXPECT_FALSE(bgIteration_blockClientIfRequired(read)); // Read: replication flags not updated.
    server.in_call++;
    struct serverCommand *cmd_multi = lookupCommandByCString("multi");
    bgIteration_handleCommandReplication(0, cmd_multi, 1, &shared.multi);
    server.in_call--;
    EXPECT_FALSE(bgIteratorIsTerminating(it));
    freeTestClient(read);

    simulateExpiration(0); // Lazy-expire DEL for the passed key: still replicated by scan position.

    expectReadKey(it, 2);
    expectReadReplicationDel(it, 0);
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
}


// A callback that makes all its writes to a key first and propagates non-idempotent commands
// afterwards must not replay those commands or snapshot the live entry mid-callback.  The snapshot
// is deferred to the end of the execution unit, where a single final image covers every write.
TEST_F(BgIterationTest, modulePropagationBatchedFutureWrites_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0); // Keys 1 & 2 are queued.  Key 6 is still in the future.

    simulateModuleStringSet(6, "10");
    simulateModuleStringSet(6, "11"); // Both writes happen before any propagation.
    const char *incrArgs[] = {keyStr(6)};
    client *c1 = getCommandClient(0, "incr", incrArgs, 1);
    simulateModulePropagation(c1); // Defer the snapshot of the created key.

    client *c2 = getCommandClient(0, "incr", incrArgs, 1);
    simulateModulePropagation(c2); // Still deferred: all writes in this callback are covered once.
    EXPECT_FALSE(bgIteratorIsTerminating(it));

    // The key is in a future scan bucket, so no early snapshot is needed: the scan delivers the
    // final value (11) instead of replaying INCR twice on the replica.
    bgIteration_flushDeferredModuleWrites();
    expectReadKeySequence(it, 1, 5);
    expectReadKey(it, 6, "11");
    expectReadKeySequence(it, 7, LAST_ITEM);
    expectReadComplete(it);
    freeTestClient(c1);
    freeTestClient(c2);
}


// Closing a key handle without changing the value must not invalidate the deferred snapshot.  The
// close notification is not a write, so it does not cause an effect to be replayed twice.
TEST_F(BgIterationTest, modulePropagationCloseSignalDoesNotDoubleApply_eventual) {
    bgIteration_unitTestEnableCloning(512, 1024 * 1024);
    simpleDelItem(0); // B0 is missing when the iterator starts.
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1); // The B bucket is passed, so a deferred snapshot is needed for B0.

    simulateModuleStringSet(0, "11");
    const char *incrArgs[] = {keyStr(0)};
    client *c1 = getCommandClient(0, "incr", incrArgs, 1);
    simulateModulePropagation(c1); // Defer the image of B0=11.
    simulateModuleCloseSignal(0);  // No value change: must not be treated as another write.
    client *c2 = getCommandClient(0, "incr", incrArgs, 1);
    simulateModulePropagation(c2); // Still deferred: only the final image is delivered.

    bgIteration_flushDeferredModuleWrites();
    expectReadKey(it, 2);
    expectReadExpeditedKey(it, 0, "11"); // A cloned snapshot of 11, with no second INCR replay.
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
    freeTestClient(c1);
    freeTestClient(c2);
}


// When a deferred key cannot be cloned, terminate the iterator rather than queueing a live entry
// that a module callback can still mutate.
TEST_F(BgIterationTest, modulePropagationUncloneableDeferredEntryTerminates_eventual) {
    simpleDelItem(0); // B0 is missing when the iterator starts.
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1); // B bucket passed.  Cloning is disabled in this fixture.

    addKeyToDb(0, keyStr(0), "11");
    const char *incrArgs[] = {keyStr(0)};
    client *c = getCommandClient(0, "incr", incrArgs, 1);
    simulateModulePropagation(c);

    bgIteration_flushDeferredModuleWrites();
    EXPECT_TRUE(bgIteratorIsTerminating(it));
    expectTerminated(it);
    freeTestClient(c);
}


// The interleaved form of the same workload is safe and must not terminate.  SET is idempotent, so
// each write is propagated directly and replayed in order.
TEST_F(BgIterationTest, modulePropagationInterleavedWrites_eventual) {
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0); // Keys 1 & 2 are queued.  Key 6 is still in the future.

    simulateModuleStringSet(6, "xxx");
    const char *setXxxArgs[] = {keyStr(6), "xxx"};
    client *c1 = getCommandClient(0, "set", setXxxArgs, 2);
    simulateModulePropagation(c1); // Replicated directly; the new entry is marked represented.

    simulateModuleStringSet(6, "yyy"); // Intervening write to the same key.
    const char *setYyyArgs[] = {keyStr(6), "yyy"};
    client *c2 = getCommandClient(0, "set", setYyyArgs, 2);
    simulateModulePropagation(c2); // Replicated behind the first SET.
    EXPECT_FALSE(bgIteratorIsTerminating(it));

    expectReadKeySequence(it, 1, 2);
    expectReadReplication(it, c1);
    expectReadReplication(it, c2);
    expectReadKeySequence(it, 3, 5);
    expectReadKeySequence(it, 7, LAST_ITEM); // Key 6 was already represented by the SETs.
    expectReadComplete(it);
    freeTestClient(c1);
    freeTestClient(c2);
}


// A delete-flag command on a missing key does not create the key on the replica.  A local create
// after the propagation must therefore be delivered by a deferred snapshot, not suppressed as
// already represented.
TEST_F(BgIterationTest, modulePropagationDeleteFlagMissingKeySnapshotsLocalCreate_eventual) {
    bgIteration_unitTestEnableCloning(512, 1024 * 1024);
    simpleDelItem(0); // B0 is missing when the iterator starts.
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1); // B bucket passed; key 2 is queued.

    const char *hdelArgs[] = {keyStr(0), "field"};
    client *hdel = getCommandClient(0, "hdel", hdelArgs, 2);
    simulateModulePropagation(hdel); // HDEL on a missing key is a no-op on the replica.
    addKeyToDb(0, keyStr(0), "11");  // Local create afterwards must be snapshotted.

    bgIteration_flushDeferredModuleWrites();
    expectReadKey(it, 2);
    expectReadExpeditedKey(it, 0, "11");
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
    freeTestClient(hdel);
}


// SETRANGE with an empty value does not create a missing key, so its propagation must not record
// the key as present on the replica.  A later local create still needs its deferred snapshot.
TEST_F(BgIterationTest, modulePropagationEmptySetrangeMissingKeySnapshotsLocalCreate_eventual) {
    bgIteration_unitTestEnableCloning(512, 1024 * 1024);
    simpleDelItem(0); // B0 is missing when the iterator starts.
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1); // B bucket passed; key 2 is queued.

    const char *setrangeArgs[] = {keyStr(0), "0", ""};
    client *setrange = getCommandClient(0, "setrange", setrangeArgs, 3);
    simulateModulePropagation(setrange); // Empty SETRANGE is a no-op on the missing replica key.
    addKeyToDb(0, keyStr(0), "11");      // Local create afterwards must be snapshotted.

    bgIteration_flushDeferredModuleWrites();
    expectReadKey(it, 2);
    expectReadReplication(it, setrange);
    expectReadExpeditedKey(it, 0, "11");
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
    freeTestClient(setrange);
}


// A non-empty SETRANGE creates the missing key on the replica, so the local create is represented
// by the replicated command and must not be emitted as a second image.
TEST_F(BgIterationTest, modulePropagationSetrangeCreatesMissingKey_eventual) {
    simpleDelItem(0); // B0 is missing when the iterator starts.
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 1); // B bucket passed; key 2 is queued.

    const char *setrangeArgs[] = {keyStr(0), "0", "x"};
    client *setrange = getCommandClient(0, "setrange", setrangeArgs, 3);
    simulateModulePropagation(setrange); // Non-empty SETRANGE creates the missing key.
    addKeyToDb(0, keyStr(0), "x");       // Local create is represented by the command.

    bgIteration_flushDeferredModuleWrites();
    expectReadKey(it, 2);
    expectReadReplication(it, setrange);
    expectReadKeySequence(it, 3, LAST_ITEM);
    expectReadComplete(it);
    freeTestClient(setrange);
}


// A missing read-only source must not be marked as represented on the replica: the command still
// replicates for the represented destination, while the source is delivered later by the scan after
// it is created locally.
TEST_F(BgIterationTest, modulePropagationReadOnlyMissingSource_eventual) {
    simpleDelItem(5); // H0 is missing before the iterator starts.
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_EVENTUAL, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    expectReadKey(it, 0);
    expectReadKey(it, 1); // B0 is represented (passed), B2 is queued, H0 is still missing.

    c = getWrite2KeysClient("sinterstore", 0, 5);
    simulateModulePropagation(c);  // SINTERSTORE B0 H0: replicate, but defer missing read-only H0.
    addKeyToDb(0, keyStr(5), "s"); // Create H0 after the propagation, in the same execution unit.

    bgIteration_flushDeferredModuleWrites();
    expectReadKey(it, 2);
    expectReadReplication(it, c);
    expectReadKey(it, 3);
    expectReadKey(it, 4);
    expectReadKey(it, 5, "s"); // H0 is delivered by the scan, not suppressed as already represented.
    expectReadKeySequence(it, 6, LAST_ITEM);
    expectReadComplete(it);
}


// During a save, a write to an unsaved key queues that key ahead of the scan.  Expedited keys
//  waiting at a feed must not stop the queue target from growing.
TEST_F(BgIterationTest, queueTargetGrowsWithExpeditedKeysWaiting) {
    // Start a consistent save, as BGSAVE does.  Capture its feed timer so the test runs the feed.
    aeTimeProc *feed = NULL;
    EXPECT_CALL(mock, aeCreateTimeEvent(_, _, _, _, _)).WillOnce(DoAll(SaveArg<2>(&feed), Return(0)));
    bgIterator *it = bgIteratorCreateFullScanIter("iter", BGITERATOR_CONSISTENCY_START, NULL,
                                                  iteratorCleanupFn, PRIVDATA);
    ASSERT_NE(feed, nullptr);

    // Before anything is fed, write 3 keys.  All are expedited into the queue.
    for (int item = 0; item < 3; item++) {
        client *writer = getWriteClient(item, "xxx");
        simulateBlockedWrite(writer);
        freeTestClient(writer);
    }

    // The client reads one of them.  (The first read doesn't run a feed.)
    bgIteratorRead(it);

    bgIteratorStatus status;
    bgIteratorGetStatus(it, &status);
    ASSERT_EQ(status.queue_length, 2u);
    unsigned long target = status.queue_length_target;

    // Run one feed.  Everything in the queue was added since the last feed, so the target must grow.
    feed(NULL, 0, NULL);
    bgIteratorGetStatus(it, &status);
    EXPECT_GT(status.queue_length_target, target);

    expectAnythingCleanup(it);
}
