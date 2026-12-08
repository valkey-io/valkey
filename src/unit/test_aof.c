#include "../functions.c"
#include "../server.h"
#include "../zmalloc.h"
#include "test_help.h"

#include <string.h>

int rewriteAppendOnlyFileRio(rio *aof);

/* A buffer rio whose write fails on the Nth SELECT command header. */
static const char select_header[] = "*2\r\n$6\r\nSELECT\r\n";
static size_t (*buffer_write)(rio *, const void *, size_t);
static int select_writes;
static int fail_on_select;

static size_t failOnSelectWrite(rio *r, const void *buf, size_t len) {
    if (len == sizeof(select_header) - 1 && memcmp(buf, select_header, len) == 0 &&
        ++select_writes == fail_on_select) {
        return 0;
    }
    return buffer_write(r, buf, len);
}

static int addStringKey(serverDb *db, const char *key, const char *val) {
    /* The key is copied into the dict entry. */
    sds keysds = sdsnew(key);
    dictEntry *de = kvstoreDictAddRaw(db->keys, 0, keysds, NULL);
    sdsfree(keysds);
    if (de == NULL) return 0;
    kvstoreDictSetVal(db->keys, 0, de, createStringObject(val, strlen(val)));
    return 1;
}

/* The SELECT for the second non-empty db fails after the iterator of the
 * first db was released. The error path must not release it again. */
int test_aofRewriteSelectWriteErrorReleasesIteratorOnce(int argc, char **argv, int flags) {
    UNUSED(argc);
    UNUSED(argv);
    UNUSED(flags);

    /* An empty set of engines is enough for the functions part of the rewrite. */
    engines = dictCreate(&engineDictType);
    curr_functions_lib_ctx = functionsLibCtxCreate();
    server.child_info_pipe[1] = -1;
    server.dbnum = 2;
    server.db = zcalloc(sizeof(serverDb) * server.dbnum);
    for (int j = 0; j < server.dbnum; j++) {
        server.db[j].id = j;
        server.db[j].keys = kvstoreCreate(&kvstoreKeysDictType, 0, 0);
        server.db[j].expires = kvstoreCreate(&kvstoreExpiresDictType, 0, 0);
    }
    TEST_ASSERT(addStringKey(&server.db[0], "k0", "v0"));
    TEST_ASSERT(addStringKey(&server.db[1], "k1", "v1"));

    size_t used_before = zmalloc_used_memory();
    rio r;
    rioInitWithBuffer(&r, sdsempty());
    buffer_write = r.write;
    r.write = failOnSelectWrite;
    select_writes = 0;
    fail_on_select = 2;

    TEST_ASSERT(rewriteAppendOnlyFileRio(&r) == C_ERR);
    TEST_ASSERT(select_writes == 2);

    sdsfree(r.io.buffer.ptr);
    /* A second zfree of the db 0 iterator also subtracts its size twice. */
    int leaked = zmalloc_used_memory() != used_before;

    for (int j = 0; j < server.dbnum; j++) {
        kvstoreRelease(server.db[j].keys);
        kvstoreRelease(server.db[j].expires);
    }
    zfree(server.db);
    functionsLibCtxFree(curr_functions_lib_ctx, NULL);
    dictRelease(engines);
    TEST_ASSERT(!leaked);
    return 0;
}
