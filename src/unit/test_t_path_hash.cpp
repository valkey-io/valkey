/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

#include <string.h>

extern "C" {
#include "scripting_engine.h"
#include "server.h"

void createSharedObjects(void);
void initServerConfig(void);
void moduleInitModulesSystem(void);
struct client *createAOFClient(void);
}

TEST(PathHashTest, CountPrefixesAcrossCompressedEdgesAndBinaryPaths) {
    robj *o = createPathHashObject();
    pathHashObject *tree = (pathHashObject *)objectGetVal(o);
    unsigned char paths[][4] = {{0}, {'a'}, {'a', 'b'}, {'a', 'b', 'c', 'd'}, {'a', 'b', 'x'}, {0, 255}};
    size_t lengths[] = {0, 1, 2, 4, 3, 2};
    EXPECT_EQ(pathHashTypeCount(o, NULL, 0), 0u);
    for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
        raxInsert(tree->index, paths[i], lengths[i], createHashObject(), NULL);
    }
    EXPECT_EQ(pathHashTypeCount(o, NULL, 0), 6u);
    EXPECT_EQ(pathHashTypeCount(o, (const unsigned char *)"a", 1), 4u);
    EXPECT_EQ(pathHashTypeCount(o, (const unsigned char *)"abc", 3), 1u);
    EXPECT_EQ(pathHashTypeCount(o, (const unsigned char *)"abcd", 4), 1u);
    EXPECT_EQ(pathHashTypeCount(o, (const unsigned char *)"abcde", 5), 0u);
    EXPECT_EQ(pathHashTypeCount(o, paths[5], 1), 1u);
    EXPECT_EQ(pathHashTypeCount(o, paths[5], 2), 1u);
    EXPECT_EQ(pathHashTypeCount(o, (const unsigned char *)"z", 1), 0u);
    void *removed = NULL;
    EXPECT_EQ(raxRemove(tree->index, paths[2], lengths[2], &removed), 1);
    decrRefCount((robj *)removed);
    EXPECT_EQ(pathHashTypeCount(o, (const unsigned char *)"ab", 2), 2u);
    decrRefCount(o);
}

static int path_hash_command_env_initialized = 0;

/* The server state a write command needs to run in a fake client. Unit tests
 * run one per process, so the global state set here is not restored. */
static void setupPathHashCommandEnv(void) {
    if (!path_hash_command_env_initialized) {
        allocatorDefragInit();
        monotonicInit();
        initServerConfig();
        server.verbosity = LL_NOTHING;
        ACLInit();
        createSharedObjects();
        moduleInitModulesSystem();
        scriptingEngineManagerInit();
        server.el = aeCreateEventLoop(128);
        server.clients = listCreate();
        server.clients_to_close = listCreate();
        server.clients_pending_write = listCreate();
        server.replicas = listCreate();
        server.monitors = listCreate();
        server.replicas_waiting_psync = raxNew();
        server.unblocked_clients = listCreate();
        server.ready_keys = listCreate();
        server.tracking_pending_keys = listCreate();
        server.pending_push_messages = listCreate();
        server.clients_waiting_acks = listCreate();
        server.postponed_clients = listCreate();
        server.dbnum = 1;
        server.db = (serverDb **)zcalloc(sizeof(serverDb *) * server.dbnum);
        server.created_db_ids = NULL;
        server.created_db_count = 0;
        server.created_db_capacity = 0;
        createDatabaseIfNeeded(0);
        path_hash_command_env_initialized = 1;
    }
    kvstoreEmpty(server.db[0]->keys, NULL);
}

/* Runs one path hash write command in a fake client, as the AOF loader does. */
static void runPathHashWrite(void (*proc)(client *), const char **args, int argc) {
    client *c = createAOFClient();
    c->argv = (robj **)zmalloc(sizeof(robj *) * argc);
    for (int i = 0; i < argc; i++) c->argv[i] = createStringObject(args[i], strlen(args[i]));
    c->argc = argc;
    c->argv_len = argc;
    proc(c);
    freeClient(c);
}

/* Returns the payload stored at path "p" of 'key', or NULL when there is none. */
static robj *lookupPathHashPayload(const char *key) {
    robj *keyobj = createStringObject(key, strlen(key));
    robj *o = lookupKeyRead(server.db[0], keyobj);
    decrRefCount(keyobj);
    if (o == NULL) return NULL;
    pathHashObject *tree = (pathHashObject *)objectGetVal(o);
    unsigned char path[] = {'p'};
    void *payload = NULL;
    if (!raxFind(tree->index, path, sizeof(path), &payload)) return NULL;
    return (robj *)payload;
}

/* lpSafeToAdd() refuses what would take a listpack past its size limit. The
 * mock refuses every addition, so the limit is reached without the memory. */
TEST(PathHashTest, PhsetAndPhmsetConvertPayloadWhenListpackIsNotSafeToAdd) {
    setupPathHashCommandEnv();
    MockValkey mock;
    EXPECT_CALL(mock, lpSafeToAdd(_, _)).WillRepeatedly(Return(0));

    const char *phset[] = {"PHSET", "phset-tree", "p", "FIELDS", "1", "f", "v"};
    const char *phmset[] = {"PHMSET", "phmset-tree", "p", "FIELDS", "1", "f", "v"};
    runPathHashWrite(phsetCommand, phset, 7);
    runPathHashWrite(phmsetCommand, phmset, 7);

    const char *keys[] = {"phset-tree", "phmset-tree"};
    for (int i = 0; i < 2; i++) {
        robj *payload = lookupPathHashPayload(keys[i]);
        ASSERT_NE(payload, (robj *)NULL) << keys[i];
        EXPECT_EQ(objectGetEncoding(payload), OBJ_ENCODING_HASHTABLE) << keys[i];
        sds field = sdsnew("f");
        robj *value = hashTypeGetValueObject(payload, field);
        sdsfree(field);
        ASSERT_NE(value, (robj *)NULL) << keys[i];
        EXPECT_STREQ((char *)objectGetVal(value), "v") << keys[i];
        decrRefCount(value);
    }
}

/* A payload is saved field by field, so one that PHSET moved out of its
 * listpack is rebuilt from nothing on load, as after a restart, on a replica
 * or by RESTORE. The load has to move it out as well. Same mock as above. */
TEST(PathHashTest, RdbLoadConvertsPayloadWhenListpackIsNotSafeToAdd) {
    setupPathHashCommandEnv();
    MockValkey mock;
    EXPECT_CALL(mock, lpSafeToAdd(_, _)).WillRepeatedly(Return(0));

    const char *phset[] = {"PHSET", "saved-tree", "p", "FIELDS", "1", "f", "v"};
    runPathHashWrite(phsetCommand, phset, 7);
    robj *key = createStringObject("saved-tree", 10);
    robj *saved = lookupKeyRead(server.db[0], key);
    ASSERT_NE(saved, (robj *)NULL);

    rio rdb;
    rioInitWithBuffer(&rdb, sdsempty());
    ASSERT_GT(rdbSaveObject(&rdb, saved, key, 0, RDB_TYPE_PATH_HASH), 0);
    sds dump = rdb.io.buffer.ptr;
    rioInitWithBuffer(&rdb, dump);
    robj *loaded = rdbLoadObject(RDB_TYPE_PATH_HASH, &rdb, (sds)objectGetVal(key), 0, NULL, RDBFLAGS_NONE, 0);
    sdsfree(dump);
    decrRefCount(key);
    ASSERT_NE(loaded, (robj *)NULL);

    pathHashObject *tree = (pathHashObject *)objectGetVal(loaded);
    unsigned char path[] = {'p'};
    void *payload = NULL;
    ASSERT_NE(raxFind(tree->index, path, sizeof(path), &payload), 0);
    EXPECT_EQ(objectGetEncoding((robj *)payload), OBJ_ENCODING_HASHTABLE);
    sds field = sdsnew("f");
    robj *value = hashTypeGetValueObject((robj *)payload, field);
    sdsfree(field);
    ASSERT_NE(value, (robj *)NULL);
    EXPECT_STREQ((char *)objectGetVal(value), "v");
    decrRefCount(value);
    decrRefCount(loaded);
}
