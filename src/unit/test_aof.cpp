/*
 * Copyright Valkey Contributors.
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

extern "C" {
#include "allocator_defrag.h"
#include "crc64.h"
#include "functions.h"
#include "scripting_engine.h"
#include "server.h"
#include "zmalloc.h"

void createSharedObjects(void);
void initServerConfig(void);
void moduleInitModulesSystem(void);
int loadSingleAppendOnlyFile(char *filename, aof_file_type type, int integrity, int last_file, void *repl);
int rewriteAppendOnlyFileRio(rio *aof);
aofManifest *aofManifestCreate(void);
sds getAofManifestFileName(void);
int openNewIncrAofForAppend(void);
aofInfo *aofInfoCreate(void);
}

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

static void addStringKey(serverDb *db, const char *key, const char *val) {
    sds keysds = sdsnew(key);
    robj *o = createStringObjectWithKeyAndExpire(val, strlen(val), keysds, -1);
    sdsfree(keysds);
    ASSERT_TRUE(kvstoreHashtableAdd(db->keys, 0, o));
}

/* Two created databases with only a keys kvstore. Unit tests run one per
 * process, so the global state set here is not restored. */
static void setupTwoDbs(void) {
    functionsInit();
    server.child_info_pipe[1] = -1;
    server.dbnum = 2;
    server.db = (serverDb **)zcalloc(sizeof(serverDb *) * server.dbnum);
    server.created_db_ids = (int *)zcalloc(sizeof(int) * server.dbnum);
    server.created_db_count = server.dbnum;
    server.created_db_capacity = server.dbnum;
    for (int j = 0; j < server.dbnum; j++) {
        server.db[j] = (serverDb *)zcalloc(sizeof(serverDb));
        server.db[j]->id = j;
        server.created_db_ids[j] = j;
        server.db[j]->keys = kvstoreCreate(&kvstoreKeysHashtableType, 0, 0);
    }
}

/* The SELECT for the second non-empty db fails after the iterator of the
 * first db was released. The error path must not release it again. */
TEST(AofRewriteTest, selectWriteErrorOnSecondDbReleasesIteratorOnce) {
    setupTwoDbs();
    addStringKey(server.db[0], "k0", "v0");
    addStringKey(server.db[1], "k1", "v1");

    size_t used_before = zmalloc_used_memory();
    rio r;
    rioInitWithBuffer(&r, sdsempty());
    buffer_write = r.write;
    r.write = failOnSelectWrite;
    select_writes = 0;
    fail_on_select = 2;

    EXPECT_EQ(rewriteAppendOnlyFileRio(&r), C_ERR);
    EXPECT_EQ(select_writes, 2);

    sdsfree(r.io.buffer.ptr);
    /* A second zfree of the db 0 iterator also subtracts its size twice. */
    EXPECT_EQ(zmalloc_used_memory(), used_before);
}

static int aof_load_env_initialized = 0;

static void setupAofLoadEnv(void) {
    if (!aof_load_env_initialized) {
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
        server.aof_buf = sdsempty();
        server.aof_retry_buf = sdsempty();
        aof_load_env_initialized = 1;
    }

    if (server.db == NULL || server.db[0] == NULL || server.db[0]->expires == NULL) {
        server.dbnum = 1;
        server.db = (serverDb **)zcalloc(sizeof(serverDb *) * server.dbnum);
        server.created_db_ids = NULL;
        server.created_db_count = 0;
        server.created_db_capacity = 0;
        createDatabaseIfNeeded(0);
    }

    kvstoreEmpty(server.db[0]->keys, NULL);
    server.aof_fd = -1;
    server.aof_state = AOF_ON;
    server.aof_load_truncated = 1;
    server.aof_integrity_check = 0;
    server.aof_running_checksum = 0;
}

static int writeAllToFile(const char *path, const char *data, size_t len) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd == -1) return -1;
    size_t written = 0;
    while (written < len) {
        ssize_t n = write(fd, data + written, len - written);
        if (n <= 0) {
            close(fd);
            return -1;
        }
        written += (size_t)n;
    }
    return close(fd);
}

static ssize_t readAllFromFile(const char *path, char *buf, size_t cap) {
    int fd = open(path, O_RDONLY);
    if (fd == -1) return -1;
    size_t total = 0;
    while (total < cap) {
        ssize_t n = read(fd, buf + total, cap - total);
        if (n < 0) {
            close(fd);
            return -1;
        }
        if (n == 0) break;
        total += (size_t)n;
    }
    close(fd);
    return (ssize_t)total;
}

static struct stat expected_aof_stat;
static off_t expected_fsync_size;
static int fsync_check_passed;
static int last_fsync_fd;

static int verifyTruncatedFsync(int fd) {
    last_fsync_fd = fd;
    struct stat st;
    int flags = fcntl(fd, F_GETFL);
    if (flags != -1 && (flags & O_ACCMODE) != O_RDONLY && fstat(fd, &st) == 0 &&
        st.st_dev == expected_aof_stat.st_dev && st.st_ino == expected_aof_stat.st_ino &&
        st.st_size == expected_fsync_size) {
        fsync_check_passed = 1;
    }
    return __real_fsyncFile(fd);
}

static int failFsyncWithEio(int fd) {
    last_fsync_fd = fd;
    errno = EIO;
    return -1;
}

static int failFsyncWithEintr(int fd) {
    last_fsync_fd = fd;
    errno = EINTR;
    return -1;
}

static int runLoadSingleAof(char *aof_name, aof_file_type type, int integrity, int last_file, size_t size) {
    startLoading(size, RDBFLAGS_AOF_PREAMBLE, 0);
    int ret = loadSingleAppendOnlyFile(aof_name, type, integrity, last_file, NULL);
    stopLoading(ret == AOF_OK || ret == AOF_TRUNCATED);
    return ret;
}

/* Truncating a torn tail on the last AOF file must durably fsync the
 * truncated file via a writable fd after ftruncate() before returning. */
TEST(AofLoadTest, truncatedLastFileFsyncsBeforeReturning) {
    setupAofLoadEnv();

    char tmpdir[] = "/tmp/valkey-aof-load-XXXXXX";
    ASSERT_NE(mkdtemp(tmpdir), (char *)NULL);

    char aof_name[] = "appendonly.aof.1.incr.aof";
    char filepath[256];
    snprintf(filepath, sizeof(filepath), "%s/%s", tmpdir, aof_name);

    const char valid_cmd[] = "*3\r\n$3\r\nSET\r\n$2\r\nk1\r\n$2\r\nv1\r\n";
    const char torn_tail[] = "*3\r\n$3\r\nSET\r\n$2\r\nk2\r\n$2\r\nv";
    char combined[128];
    size_t valid_len = sizeof(valid_cmd) - 1;
    size_t torn_len = sizeof(torn_tail) - 1;
    memcpy(combined, valid_cmd, valid_len);
    memcpy(combined + valid_len, torn_tail, torn_len);

    ASSERT_EQ(writeAllToFile(filepath, combined, valid_len + torn_len), 0);
    ASSERT_EQ(stat(filepath, &expected_aof_stat), 0);
    expected_fsync_size = (off_t)valid_len;
    fsync_check_passed = 0;
    last_fsync_fd = -1;

    char *old_dirname = server.aof_dirname;
    server.aof_dirname = tmpdir;

    {
        MockValkey mock;
        EXPECT_CALL(mock, fsyncFile(_))
            .WillOnce(Invoke(failFsyncWithEintr))
            .WillOnce(Invoke(verifyTruncatedFsync));

        int ret = runLoadSingleAof(aof_name, AOF_FILE_TYPE_INCR, 0, 1, valid_len + torn_len);
        EXPECT_EQ(ret, AOF_TRUNCATED);
    }

    server.aof_dirname = old_dirname;

    EXPECT_EQ(fsync_check_passed, 1);
    EXPECT_GE(last_fsync_fd, 0);
    EXPECT_EQ(fcntl(last_fsync_fd, F_GETFD), -1);
    EXPECT_EQ(errno, EBADF);

    char after_buf[128];
    ssize_t after_len = readAllFromFile(filepath, after_buf, sizeof(after_buf));
    EXPECT_EQ(after_len, (ssize_t)valid_len);
    if (after_len == (ssize_t)valid_len) {
        EXPECT_EQ(memcmp(after_buf, valid_cmd, valid_len), 0);
    }

    robj *k1 = createStringObject("k1", 2);
    robj *v1 = lookupKeyRead(server.db[0], k1);
    EXPECT_NE(v1, (robj *)NULL);
    if (v1 != NULL) {
        EXPECT_STREQ((char *)objectGetVal(v1), "v1");
    }
    decrRefCount(k1);

    robj *k2 = createStringObject("k2", 2);
    EXPECT_EQ(lookupKeyRead(server.db[0], k2), (robj *)NULL);
    decrRefCount(k2);

    unlink(filepath);
    rmdir(tmpdir);
}

/* If fsyncing the truncated last AOF file fails, loading must fail and close
 * the temporary fd instead of reporting AOF_TRUNCATED. */
TEST(AofLoadTest, truncatedLastFileFailsWhenFsyncErrors) {
    setupAofLoadEnv();

    char tmpdir[] = "/tmp/valkey-aof-load-XXXXXX";
    ASSERT_NE(mkdtemp(tmpdir), (char *)NULL);

    char aof_name[] = "appendonly.aof.1.incr.aof";
    char filepath[256];
    snprintf(filepath, sizeof(filepath), "%s/%s", tmpdir, aof_name);

    const char valid_cmd[] = "*3\r\n$3\r\nSET\r\n$2\r\nk1\r\n$2\r\nv1\r\n";
    const char torn_tail[] = "*3\r\n$3\r\nSET\r\n$2\r\nk2\r\n$2\r\nv";
    char combined[128];
    size_t valid_len = sizeof(valid_cmd) - 1;
    size_t torn_len = sizeof(torn_tail) - 1;
    memcpy(combined, valid_cmd, valid_len);
    memcpy(combined + valid_len, torn_tail, torn_len);

    ASSERT_EQ(writeAllToFile(filepath, combined, valid_len + torn_len), 0);
    /* The running writer is open on this very file and knows its size, as it is
     * when DEBUG LOADAOF reloads a file whose tail is torn. */
    server.aof_fd = open(filepath, O_WRONLY);
    ASSERT_NE(server.aof_fd, -1);
    ASSERT_EQ(lseek(server.aof_fd, 0, SEEK_END), (off_t)(valid_len + torn_len));
    server.aof_last_incr_size = (off_t)(valid_len + torn_len);
    last_fsync_fd = -1;

    char *old_dirname = server.aof_dirname;
    server.aof_dirname = tmpdir;

    {
        MockValkey mock;
        EXPECT_CALL(mock, fsyncFile(_)).Times(1).WillOnce(Invoke(failFsyncWithEio));

        int ret = runLoadSingleAof(aof_name, AOF_FILE_TYPE_INCR, 0, 1, valid_len + torn_len);
        EXPECT_EQ(ret, AOF_FAILED);
    }

    server.aof_dirname = old_dirname;

    EXPECT_GE(last_fsync_fd, 0);
    EXPECT_EQ(fcntl(last_fsync_fd, F_GETFD), -1);
    EXPECT_EQ(errno, EBADF);

    /* The failed load shortened the file before the fsync error. */
    struct stat after_st;
    EXPECT_EQ(stat(filepath, &after_st), 0);
    EXPECT_EQ(after_st.st_size, (off_t)valid_len);
    /* The writer must not be left running over a file shorter than the size it
     * recorded: rolling a later short write back to that size re-extends the
     * file past its real end. Either the failed load leaves the writer off, or
     * it refreshes the size it kept. */
    EXPECT_EQ(server.aof_last_incr_size, after_st.st_size);

    close(server.aof_fd);
    server.aof_fd = -1;
    server.aof_last_incr_size = 0;
    unlink(filepath);
    rmdir(tmpdir);
}

/* A manifest with a single INCR file that already sits in server.aof_dirname. */
static aofManifest *singleIncrManifest(const char *aof_name) {
    aofManifest *am = aofManifestCreate();
    aofInfo *ai = aofInfoCreate();
    ai->file_name = sdsnew(aof_name);
    ai->file_seq = 1;
    ai->file_type = AOF_FILE_TYPE_INCR;
    listAddNodeTail(am->incr_aof_list, ai);
    am->curr_incr_file_seq = 1;
    return am;
}

/* When truncating a torn last INCR file succeeds but the fsync after it fails,
 * loadAppendOnlyFiles() returns AOF_FAILED without reaching the
 * `server.aof_current_size = total_size` refresh at its end. The total AOF size
 * the still running writer keeps, which INFO persistence reports and the
 * auto-rewrite growth check reads, must then still match the shortened file. */
TEST(AofLoadTest, failedTruncatingLoadRefreshesTotalSize) {
    setupAofLoadEnv();

    char tmpdir[] = "/tmp/valkey-aof-load-XXXXXX";
    ASSERT_NE(mkdtemp(tmpdir), (char *)NULL);

    char aof_name[] = "appendonly.aof.1.incr.aof";
    char filepath[256];
    snprintf(filepath, sizeof(filepath), "%s/%s", tmpdir, aof_name);

    const char valid_cmd[] = "*3\r\n$3\r\nSET\r\n$2\r\nk1\r\n$2\r\nv1\r\n";
    const char torn_tail[] = "*3\r\n$3\r\nSET\r\n$2\r\nk2\r\n$2\r\nv";
    char combined[128];
    size_t valid_len = sizeof(valid_cmd) - 1;
    size_t torn_len = sizeof(torn_tail) - 1;
    memcpy(combined, valid_cmd, valid_len);
    memcpy(combined + valid_len, torn_tail, torn_len);

    ASSERT_EQ(writeAllToFile(filepath, combined, valid_len + torn_len), 0);

    /* The running writer's view when DEBUG LOADAOF reloads: it is open on this very
     * file, and the whole AOF is this one INCR file, whose tail is torn. */
    server.aof_fd = open(filepath, O_WRONLY);
    ASSERT_NE(server.aof_fd, -1);
    ASSERT_EQ(lseek(server.aof_fd, 0, SEEK_END), (off_t)(valid_len + torn_len));
    server.aof_last_incr_size = (off_t)(valid_len + torn_len);
    server.aof_current_size = (off_t)(valid_len + torn_len);
    /* The torn tail was never fsynced. */
    server.aof_last_incr_fsync_offset = (off_t)valid_len;
    last_fsync_fd = -1;

    char no_old_aof[] = "aof-load-test-no-such-old-appendonly.aof";
    char *old_dirname = server.aof_dirname;
    char *old_filename = server.aof_filename;
    server.aof_dirname = tmpdir;
    server.aof_filename = no_old_aof;

    aofManifest *am = singleIncrManifest(aof_name);
    int ret;
    {
        MockValkey mock;
        EXPECT_CALL(mock, fsyncFile(_)).Times(1).WillOnce(Invoke(failFsyncWithEio));

        ret = loadAppendOnlyFiles(am, NULL);
    }
    aofManifestFree(am);

    server.aof_dirname = old_dirname;
    server.aof_filename = old_filename;

    /* The injected fsync failure was seen and sent the load down the failure
     * path, so the refresh at the end of loadAppendOnlyFiles() never ran. */
    EXPECT_EQ(ret, AOF_FAILED);
    EXPECT_GE(last_fsync_fd, 0);

    /* The file really was shortened before the fsync failed, so there are
     * removed bytes for the recorded size to account for. */
    struct stat after_st;
    ASSERT_EQ(stat(filepath, &after_st), 0);
    ASSERT_EQ(after_st.st_size, (off_t)valid_len);

    /* On this path the truncation is the only writer of the total size. */
    EXPECT_EQ(server.aof_current_size, after_st.st_size);

    /* The fsync never happened, so the file must not be left looking synced: WAITAOF
     * would then answer for data the truncation removed. */
    EXPECT_LT(server.aof_last_incr_fsync_offset, server.aof_last_incr_size);

    close(server.aof_fd);
    server.aof_fd = -1;
    server.aof_last_incr_size = 0;
    server.aof_current_size = 0;
    server.aof_last_incr_fsync_offset = 0;
    unlink(filepath);
    rmdir(tmpdir);
}

/* With integrity, a failed load keeps the checksum the writer had, because the file it
 * appends to still ends where it did. Once the load has cut a torn block off that very
 * file, the checksum of the block before it is the one the next block chains from. */
TEST(AofLoadTest, failedTruncatingLoadKeepsTheRebuiltChecksum) {
    setupAofLoadEnv();
    crc64_init(); /* Without its table every checksum is zero. */

    char tmpdir[] = "/tmp/valkey-aof-load-XXXXXX";
    ASSERT_NE(mkdtemp(tmpdir), (char *)NULL);

    char *old_dirname = server.aof_dirname;
    server.aof_dirname = tmpdir;
    int old_fsync = server.aof_fsync;
    server.aof_fsync = AOF_FSYNC_NO;
    server.aof_integrity_check = 1;
    server.aof_manifest = aofManifestCreate();
    ASSERT_EQ(openNewIncrAofForAppend(), C_OK);
    ASSERT_NE(server.aof_fd, -1);
    ASSERT_EQ(server.aof_integrity_active, 1);

    aofInfo *ai = (aofInfo *)listNodeValue(listLast(server.aof_manifest->incr_aof_list));
    ASSERT_EQ(ai->integrity, 1);
    char filepath[256];
    snprintf(filepath, sizeof(filepath), "%s/%s", tmpdir, ai->file_name);

    /* Two blocks written by the writer itself, so their headers and chain are real. */
    const char cmd1[] = "*3\r\n$3\r\nSET\r\n$2\r\nk1\r\n$2\r\nv1\r\n";
    const char cmd2[] = "*3\r\n$3\r\nSET\r\n$2\r\nk2\r\n$2\r\nv2\r\n";
    server.aof_buf = sdscatlen(server.aof_buf, cmd1, sizeof(cmd1) - 1);
    flushAppendOnlyFile(1);
    off_t after_block1 = server.aof_last_incr_size;
    uint64_t checksum_block1 = server.aof_running_checksum;
    server.aof_buf = sdscatlen(server.aof_buf, cmd2, sizeof(cmd2) - 1);
    flushAppendOnlyFile(1);
    uint64_t checksum_block2 = server.aof_running_checksum;
    ASSERT_GT(server.aof_last_incr_size, after_block1);
    ASSERT_NE(checksum_block1, checksum_block2);

    /* Tear the end off the second block. The load then truncates back to the end of the
     * first one, the only boundary it verified. */
    int tfd = open(filepath, O_WRONLY);
    ASSERT_NE(tfd, -1);
    ASSERT_EQ(ftruncate(tfd, after_block1 + 8), 0);
    ASSERT_EQ(close(tfd), 0);
    server.aof_last_incr_size = after_block1 + 8;
    server.aof_current_size = after_block1 + 8;

    int ret;
    {
        MockValkey mock;
        EXPECT_CALL(mock, fsyncFile(_)).Times(1).WillOnce(Invoke(failFsyncWithEio));

        ret = loadAppendOnlyFiles(server.aof_manifest, NULL);
    }

    /* The fsync failure after the truncation is what makes the load report failure. */
    EXPECT_EQ(ret, AOF_FAILED);
    struct stat after_st;
    ASSERT_EQ(stat(filepath, &after_st), 0);
    ASSERT_EQ(after_st.st_size, after_block1);

    /* Restoring the checksum the writer had would chain the next block from the torn
     * block that is no longer in the file. */
    EXPECT_EQ(server.aof_running_checksum, checksum_block1);

    close(server.aof_fd);
    server.aof_fd = -1;
    server.aof_last_incr_size = 0;
    server.aof_current_size = 0;
    server.aof_integrity_check = 0;
    server.aof_integrity_active = 0;
    server.aof_fsync = old_fsync;
    unlink(filepath);
    sds am_name = getAofManifestFileName();
    snprintf(filepath, sizeof(filepath), "%s/%s", tmpdir, am_name);
    sdsfree(am_name);
    unlink(filepath);
    rmdir(tmpdir);
    aofManifestFree(server.aof_manifest);
    server.aof_manifest = NULL;
    server.aof_dirname = old_dirname;
}

/* A repaired torn tail is a successful load, which ends by setting the total AOF size
 * from the sizes measured before the load. That size no longer describes the file the
 * truncation shortened, so it has to be measured again. */
TEST(AofLoadTest, truncatedLoadRefreshesTotalSizeOnSuccess) {
    setupAofLoadEnv();

    char tmpdir[] = "/tmp/valkey-aof-load-XXXXXX";
    ASSERT_NE(mkdtemp(tmpdir), (char *)NULL);

    char aof_name[] = "appendonly.aof.1.incr.aof";
    char filepath[256];
    snprintf(filepath, sizeof(filepath), "%s/%s", tmpdir, aof_name);

    const char valid_cmd[] = "*3\r\n$3\r\nSET\r\n$2\r\nk1\r\n$2\r\nv1\r\n";
    const char torn_tail[] = "*3\r\n$3\r\nSET\r\n$2\r\nk2\r\n$2\r\nv";
    char combined[128];
    size_t valid_len = sizeof(valid_cmd) - 1;
    size_t torn_len = sizeof(torn_tail) - 1;
    memcpy(combined, valid_cmd, valid_len);
    memcpy(combined + valid_len, torn_tail, torn_len);

    ASSERT_EQ(writeAllToFile(filepath, combined, valid_len + torn_len), 0);

    /* The running writer is open on this very file, and the whole AOF is this one
     * INCR file, as it is when DEBUG LOADAOF repairs a torn tail. */
    server.aof_fd = open(filepath, O_WRONLY);
    ASSERT_NE(server.aof_fd, -1);
    ASSERT_EQ(lseek(server.aof_fd, 0, SEEK_END), (off_t)(valid_len + torn_len));
    server.aof_last_incr_size = (off_t)(valid_len + torn_len);
    server.aof_current_size = (off_t)(valid_len + torn_len);

    char no_old_aof[] = "aof-load-test-no-such-old-appendonly.aof";
    char *old_dirname = server.aof_dirname;
    char *old_filename = server.aof_filename;
    server.aof_dirname = tmpdir;
    server.aof_filename = no_old_aof;

    aofManifest *am = singleIncrManifest(aof_name);
    int ret = loadAppendOnlyFiles(am, NULL);
    aofManifestFree(am);

    server.aof_dirname = old_dirname;
    server.aof_filename = old_filename;

    EXPECT_EQ(ret, AOF_TRUNCATED);
    struct stat after_st;
    ASSERT_EQ(stat(filepath, &after_st), 0);
    ASSERT_EQ(after_st.st_size, (off_t)valid_len);

    /* Both the size INFO persistence reports and the one the growth check reads. */
    EXPECT_EQ(server.aof_current_size, after_st.st_size);
    EXPECT_EQ(server.aof_last_incr_size, after_st.st_size);

    close(server.aof_fd);
    server.aof_fd = -1;
    server.aof_last_incr_size = 0;
    server.aof_current_size = 0;
    unlink(filepath);
    rmdir(tmpdir);
}

/* The writer's offsets describe the file the writer has open. When the load truncates
 * a different file - a rewrite moved the writer to a temporary INCR file - none of them
 * may move, or a later short-write rollback cuts live bytes out of the writer's file. */
TEST(AofLoadTest, truncatedLastFileLeavesAnotherWritersSizesAlone) {
    setupAofLoadEnv();

    char tmpdir[] = "/tmp/valkey-aof-load-XXXXXX";
    ASSERT_NE(mkdtemp(tmpdir), (char *)NULL);

    char aof_name[] = "appendonly.aof.1.incr.aof";
    char filepath[256];
    snprintf(filepath, sizeof(filepath), "%s/%s", tmpdir, aof_name);

    const char valid_cmd[] = "*3\r\n$3\r\nSET\r\n$2\r\nk1\r\n$2\r\nv1\r\n";
    const char torn_tail[] = "*3\r\n$3\r\nSET\r\n$2\r\nk2\r\n$2\r\nv";
    char combined[128];
    size_t valid_len = sizeof(valid_cmd) - 1;
    size_t torn_len = sizeof(torn_tail) - 1;
    memcpy(combined, valid_cmd, valid_len);
    memcpy(combined + valid_len, torn_tail, torn_len);

    ASSERT_EQ(writeAllToFile(filepath, combined, valid_len + torn_len), 0);
    ASSERT_EQ(stat(filepath, &expected_aof_stat), 0);
    expected_fsync_size = (off_t)valid_len;
    fsync_check_passed = 0;
    last_fsync_fd = -1;

    /* The writer appends to the temporary INCR file of a rewrite, not to the file the
     * load is about to truncate. */
    char other_path[256];
    snprintf(other_path, sizeof(other_path), "%s/temp-appendonly.aof.incr", tmpdir);
    const char writer_content[] = "*3\r\n$3\r\nSET\r\n$2\r\nk3\r\n$2\r\nv3\r\n";
    size_t writer_len = sizeof(writer_content) - 1;
    ASSERT_EQ(writeAllToFile(other_path, writer_content, writer_len), 0);
    server.aof_fd = open(other_path, O_WRONLY);
    ASSERT_NE(server.aof_fd, -1);
    ASSERT_EQ(lseek(server.aof_fd, 0, SEEK_END), (off_t)writer_len);
    server.aof_last_incr_size = (off_t)writer_len;
    server.aof_current_size = (off_t)writer_len;
    server.aof_last_incr_fsync_offset = (off_t)writer_len;

    char *old_dirname = server.aof_dirname;
    server.aof_dirname = tmpdir;

    {
        MockValkey mock;
        EXPECT_CALL(mock, fsyncFile(_)).Times(1).WillOnce(Invoke(verifyTruncatedFsync));

        int ret = runLoadSingleAof(aof_name, AOF_FILE_TYPE_INCR, 0, 1, valid_len + torn_len);
        EXPECT_EQ(ret, AOF_TRUNCATED);
    }

    server.aof_dirname = old_dirname;

    /* The load's own file was truncated, and the writer's file and offsets are untouched. */
    EXPECT_EQ(fsync_check_passed, 1);
    struct stat st;
    EXPECT_EQ(stat(filepath, &st), 0);
    EXPECT_EQ(st.st_size, (off_t)valid_len);
    EXPECT_EQ(stat(other_path, &st), 0);
    EXPECT_EQ(st.st_size, (off_t)writer_len);
    EXPECT_EQ(lseek(server.aof_fd, 0, SEEK_CUR), (off_t)writer_len);
    EXPECT_EQ(server.aof_last_incr_size, (off_t)writer_len);
    EXPECT_EQ(server.aof_current_size, (off_t)writer_len);
    EXPECT_EQ(server.aof_last_incr_fsync_offset, (off_t)writer_len);

    close(server.aof_fd);
    server.aof_fd = -1;
    server.aof_last_incr_size = 0;
    server.aof_current_size = 0;
    server.aof_last_incr_fsync_offset = 0;
    unlink(other_path);
    unlink(filepath);
    rmdir(tmpdir);
}

/* When server.aof_fd is already open (e.g. DEBUG LOADAOF), truncating the last
 * file must still fsync it and seek server.aof_fd to the new EOF. */
TEST(AofLoadTest, truncatedLastFileSeeksOpenAofFd) {
    setupAofLoadEnv();

    char tmpdir[] = "/tmp/valkey-aof-load-XXXXXX";
    ASSERT_NE(mkdtemp(tmpdir), (char *)NULL);

    char aof_name[] = "appendonly.aof.1.incr.aof";
    char filepath[256];
    snprintf(filepath, sizeof(filepath), "%s/%s", tmpdir, aof_name);

    const char valid_cmd[] = "*3\r\n$3\r\nSET\r\n$2\r\nk1\r\n$2\r\nv1\r\n";
    const char torn_tail[] = "*3\r\n$3\r\nSET\r\n$2\r\nk2\r\n$2\r\nv";
    char combined[128];
    size_t valid_len = sizeof(valid_cmd) - 1;
    size_t torn_len = sizeof(torn_tail) - 1;
    memcpy(combined, valid_cmd, valid_len);
    memcpy(combined + valid_len, torn_tail, torn_len);

    ASSERT_EQ(writeAllToFile(filepath, combined, valid_len + torn_len), 0);
    ASSERT_EQ(stat(filepath, &expected_aof_stat), 0);
    expected_fsync_size = (off_t)valid_len;
    fsync_check_passed = 0;

    server.aof_fd = open(filepath, O_WRONLY);
    ASSERT_NE(server.aof_fd, -1);
    ASSERT_EQ(lseek(server.aof_fd, 0, SEEK_END), (off_t)(valid_len + torn_len));

    char *old_dirname = server.aof_dirname;
    server.aof_dirname = tmpdir;

    {
        MockValkey mock;
        EXPECT_CALL(mock, fsyncFile(_))
            .WillOnce(Invoke(failFsyncWithEintr))
            .WillOnce(Invoke(verifyTruncatedFsync));

        int ret = runLoadSingleAof(aof_name, AOF_FILE_TYPE_INCR, 0, 1, valid_len + torn_len);
        EXPECT_EQ(ret, AOF_TRUNCATED);
    }

    server.aof_dirname = old_dirname;

    EXPECT_EQ(fsync_check_passed, 1);
    EXPECT_EQ(lseek(server.aof_fd, 0, SEEK_CUR), (off_t)valid_len);

    close(server.aof_fd);
    server.aof_fd = -1;
    unlink(filepath);
    rmdir(tmpdir);
}

/* Truncating a last file whose very first command is torn shrinks it to offset
 * 0 and still fsyncs the truncated file. */
TEST(AofLoadTest, truncatedLastFileAtOffsetZeroFsyncs) {
    setupAofLoadEnv();

    char tmpdir[] = "/tmp/valkey-aof-load-XXXXXX";
    ASSERT_NE(mkdtemp(tmpdir), (char *)NULL);

    char aof_name[] = "appendonly.aof.1.incr.aof";
    char filepath[256];
    snprintf(filepath, sizeof(filepath), "%s/%s", tmpdir, aof_name);

    const char torn_only[] = "*3\r\n$3\r\nSET\r\n$2\r\nk1\r\n$2\r\nv";
    size_t torn_len = sizeof(torn_only) - 1;

    ASSERT_EQ(writeAllToFile(filepath, torn_only, torn_len), 0);
    ASSERT_EQ(stat(filepath, &expected_aof_stat), 0);
    expected_fsync_size = 0;
    fsync_check_passed = 0;
    last_fsync_fd = -1;

    char *old_dirname = server.aof_dirname;
    server.aof_dirname = tmpdir;

    {
        MockValkey mock;
        EXPECT_CALL(mock, fsyncFile(_)).Times(1).WillOnce(Invoke(verifyTruncatedFsync));

        int ret = runLoadSingleAof(aof_name, AOF_FILE_TYPE_INCR, 0, 1, torn_len);
        EXPECT_EQ(ret, AOF_TRUNCATED);
    }

    server.aof_dirname = old_dirname;

    EXPECT_EQ(fsync_check_passed, 1);
    EXPECT_GE(last_fsync_fd, 0);
    EXPECT_EQ(fcntl(last_fsync_fd, F_GETFD), -1);
    EXPECT_EQ(errno, EBADF);

    struct stat st;
    EXPECT_EQ(stat(filepath, &st), 0);
    EXPECT_EQ(st.st_size, (off_t)0);

    unlink(filepath);
    rmdir(tmpdir);
}

/* A live writer whose INCR file holds nothing but the torn command: the load removes
 * every byte the writer had recorded, so both sizes must come back to exactly 0 and
 * not be left at the removed amount. */
TEST(AofLoadTest, truncatedLastFileAtOffsetZeroRefreshesWriterSizes) {
    setupAofLoadEnv();

    char tmpdir[] = "/tmp/valkey-aof-load-XXXXXX";
    ASSERT_NE(mkdtemp(tmpdir), (char *)NULL);

    char aof_name[] = "appendonly.aof.1.incr.aof";
    char filepath[256];
    snprintf(filepath, sizeof(filepath), "%s/%s", tmpdir, aof_name);

    const char torn_only[] = "*3\r\n$3\r\nSET\r\n$2\r\nk1\r\n$2\r\nv";
    size_t torn_len = sizeof(torn_only) - 1;

    ASSERT_EQ(writeAllToFile(filepath, torn_only, torn_len), 0);
    ASSERT_EQ(stat(filepath, &expected_aof_stat), 0);
    expected_fsync_size = 0;
    fsync_check_passed = 0;
    last_fsync_fd = -1;

    /* The writer is open on this very file and has recorded exactly its content. */
    server.aof_fd = open(filepath, O_WRONLY);
    ASSERT_NE(server.aof_fd, -1);
    ASSERT_EQ(lseek(server.aof_fd, 0, SEEK_END), (off_t)torn_len);
    server.aof_last_incr_size = (off_t)torn_len;
    server.aof_current_size = (off_t)torn_len;

    char *old_dirname = server.aof_dirname;
    server.aof_dirname = tmpdir;

    {
        MockValkey mock;
        EXPECT_CALL(mock, fsyncFile(_)).Times(1).WillOnce(Invoke(verifyTruncatedFsync));

        int ret = runLoadSingleAof(aof_name, AOF_FILE_TYPE_INCR, 0, 1, torn_len);
        EXPECT_EQ(ret, AOF_TRUNCATED);
    }

    server.aof_dirname = old_dirname;

    /* Everything the writer had recorded really went away. */
    EXPECT_EQ(fsync_check_passed, 1);
    struct stat st;
    EXPECT_EQ(stat(filepath, &st), 0);
    EXPECT_EQ(st.st_size, (off_t)0);
    EXPECT_EQ(lseek(server.aof_fd, 0, SEEK_CUR), (off_t)0);

    EXPECT_EQ(server.aof_last_incr_size, (off_t)0);
    EXPECT_EQ(server.aof_current_size, (off_t)0);

    close(server.aof_fd);
    server.aof_fd = -1;
    server.aof_last_incr_size = 0;
    server.aof_current_size = 0;
    unlink(filepath);
    rmdir(tmpdir);
}

/* The same zero-length repair, with the fsync failing. Nothing of the file reached the
 * disk, so the writer must not be left with a synced-looking file: with both sizes at 0,
 * the next flush would report the AOF as synced and WAITAOF would answer for data the
 * repair removed. */
TEST(AofLoadTest, failedTruncatingLoadAtOffsetZeroLeavesTheFileUnsynced) {
    setupAofLoadEnv();

    char tmpdir[] = "/tmp/valkey-aof-load-XXXXXX";
    ASSERT_NE(mkdtemp(tmpdir), (char *)NULL);

    char aof_name[] = "appendonly.aof.1.incr.aof";
    char filepath[256];
    snprintf(filepath, sizeof(filepath), "%s/%s", tmpdir, aof_name);

    const char torn_only[] = "*3\r\n$3\r\nSET\r\n$2\r\nk1\r\n$2\r\nv";
    size_t torn_len = sizeof(torn_only) - 1;
    ASSERT_EQ(writeAllToFile(filepath, torn_only, torn_len), 0);
    last_fsync_fd = -1;

    server.aof_fd = open(filepath, O_WRONLY);
    ASSERT_NE(server.aof_fd, -1);
    ASSERT_EQ(lseek(server.aof_fd, 0, SEEK_END), (off_t)torn_len);
    server.aof_last_incr_size = (off_t)torn_len;
    server.aof_current_size = (off_t)torn_len;
    server.aof_last_incr_fsync_offset = 0;

    char *old_dirname = server.aof_dirname;
    server.aof_dirname = tmpdir;

    {
        MockValkey mock;
        EXPECT_CALL(mock, fsyncFile(_)).Times(1).WillOnce(Invoke(failFsyncWithEio));

        int ret = runLoadSingleAof(aof_name, AOF_FILE_TYPE_INCR, 0, 1, torn_len);
        EXPECT_EQ(ret, AOF_FAILED);
    }

    server.aof_dirname = old_dirname;

    /* The whole file went away, and the fsync of that never happened. */
    EXPECT_GE(last_fsync_fd, 0);
    struct stat st;
    ASSERT_EQ(stat(filepath, &st), 0);
    ASSERT_EQ(st.st_size, (off_t)0);
    EXPECT_EQ(server.aof_last_incr_size, (off_t)0);
    EXPECT_NE(server.aof_last_incr_fsync_offset, server.aof_last_incr_size);

    close(server.aof_fd);
    server.aof_fd = -1;
    server.aof_last_incr_size = 0;
    server.aof_current_size = 0;
    server.aof_last_incr_fsync_offset = 0;
    unlink(filepath);
    rmdir(tmpdir);
}

/* A truncated non-final AOF file must fail to load without mutating the file
 * on disk, even when aof-integrity-check is off and aof-load-truncated is on. */
TEST(AofLoadTest, truncatedNonFinalFileIsNotMutated) {
    setupAofLoadEnv();

    char tmpdir[] = "/tmp/valkey-aof-load-XXXXXX";
    ASSERT_NE(mkdtemp(tmpdir), (char *)NULL);

    char aof_name[] = "appendonly.aof.1.incr.aof";
    char filepath[256];
    snprintf(filepath, sizeof(filepath), "%s/%s", tmpdir, aof_name);

    const char valid_cmd[] = "*3\r\n$3\r\nSET\r\n$2\r\nk1\r\n$2\r\nv1\r\n";
    const char torn_tail[] = "*3\r\n$3\r\nSET\r\n$2\r\nk2\r\n$2\r\nv";
    char combined[128];
    size_t valid_len = sizeof(valid_cmd) - 1;
    size_t torn_len = sizeof(torn_tail) - 1;
    size_t total_len = valid_len + torn_len;
    memcpy(combined, valid_cmd, valid_len);
    memcpy(combined + valid_len, torn_tail, torn_len);

    ASSERT_EQ(writeAllToFile(filepath, combined, total_len), 0);

    char *old_dirname = server.aof_dirname;
    server.aof_dirname = tmpdir;

    {
        MockValkey mock;
        EXPECT_CALL(mock, fsyncFile(_)).Times(0);

        int ret = runLoadSingleAof(aof_name, AOF_FILE_TYPE_INCR, 0, 0, total_len);
        EXPECT_EQ(ret, AOF_FAILED);
    }

    server.aof_dirname = old_dirname;

    char after_buf[128];
    ssize_t after_len = readAllFromFile(filepath, after_buf, sizeof(after_buf));
    EXPECT_EQ(after_len, (ssize_t)total_len);
    if (after_len == (ssize_t)total_len) {
        EXPECT_EQ(memcmp(after_buf, combined, total_len), 0);
    }

    unlink(filepath);
    rmdir(tmpdir);
}

/* A short write is truncated away and its data is retried later. ftruncate()
 * doesn't move the file offset, so the INCR file opened on rewrite must use
 * O_APPEND for the retry to land at the new end of the file. Otherwise it
 * lands past it and leaves a zero-filled hole that breaks loading the AOF. */
TEST(AofFlushTest, shortWriteRetryOnNewIncrFileLeavesNoHole) {
    setupAofLoadEnv();

    char tmpdir[] = "/tmp/valkey-aof-flush-XXXXXX";
    ASSERT_NE(mkdtemp(tmpdir), (char *)NULL);

    char *old_dirname = server.aof_dirname;
    server.aof_dirname = tmpdir;
    int old_fsync = server.aof_fsync;
    server.aof_fsync = AOF_FSYNC_NO;
    server.aof_manifest = aofManifestCreate();
    ASSERT_EQ(openNewIncrAofForAppend(), C_OK);
    ASSERT_NE(server.aof_fd, -1);

    aofInfo *ai = (aofInfo *)listNodeValue(listLast(server.aof_manifest->incr_aof_list));
    char filepath[256];
    snprintf(filepath, sizeof(filepath), "%s/%s", tmpdir, ai->file_name);

    const char cmd1[] = "*3\r\n$3\r\nSET\r\n$2\r\nk1\r\n$2\r\nv1\r\n";
    const char cmd2[] = "*3\r\n$3\r\nSET\r\n$2\r\nk2\r\n$2\r\nv2\r\n";
    size_t len1 = sizeof(cmd1) - 1;
    size_t len2 = sizeof(cmd2) - 1;

    server.aof_buf = sdscatlen(server.aof_buf, cmd1, len1);
    flushAppendOnlyFile(1);
    ASSERT_EQ(server.aof_last_incr_size, (off_t)len1);

    /* Cap the file size with SIGXFSZ ignored, so the next write is partial
     * and then fails with EFBIG. */
    struct rlimit old_rl;
    ASSERT_EQ(getrlimit(RLIMIT_FSIZE, &old_rl), 0);
    struct rlimit rl = old_rl;
    rl.rlim_cur = len1 + len2 / 2;
    void (*old_handler)(int) = signal(SIGXFSZ, SIG_IGN);
    ASSERT_EQ(setrlimit(RLIMIT_FSIZE, &rl), 0);
    server.aof_buf = sdscatlen(server.aof_buf, cmd2, len2);
    flushAppendOnlyFile(1);
    ASSERT_EQ(setrlimit(RLIMIT_FSIZE, &old_rl), 0);
    signal(SIGXFSZ, old_handler);

    /* The partial data was truncated away and the buffer is kept for a retry. */
    EXPECT_EQ(server.aof_last_write_status, C_ERR);
    EXPECT_EQ(server.aof_last_incr_size, (off_t)len1);
    EXPECT_EQ(sdslen(server.aof_buf), len2);

    flushAppendOnlyFile(1);
    EXPECT_EQ(server.aof_last_write_status, C_OK);
    EXPECT_EQ(server.aof_last_incr_size, (off_t)(len1 + len2));

    char expected[128];
    memcpy(expected, cmd1, len1);
    memcpy(expected + len1, cmd2, len2);
    char after_buf[128];
    ssize_t after_len = readAllFromFile(filepath, after_buf, sizeof(after_buf));
    EXPECT_EQ(after_len, (ssize_t)(len1 + len2));
    if (after_len == (ssize_t)(len1 + len2)) {
        EXPECT_EQ(memcmp(after_buf, expected, len1 + len2), 0);
    }

    close(server.aof_fd);
    server.aof_fd = -1;
    unlink(filepath);
    sds am_name = getAofManifestFileName();
    snprintf(filepath, sizeof(filepath), "%s/%s", tmpdir, am_name);
    sdsfree(am_name);
    unlink(filepath);
    rmdir(tmpdir);
    aofManifestFree(server.aof_manifest);
    server.aof_manifest = NULL;
    server.aof_dirname = old_dirname;
    server.aof_fsync = old_fsync;
}
