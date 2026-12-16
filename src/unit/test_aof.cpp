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
aofManifest *aofLoadManifestFromFile(sds am_filepath, int *checksum_mismatch);
sds getAofManifestAsString(aofManifest *am);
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

/* Unified stream active predicate follows aof_unified_active, suspension,
 * primary role, and AOF state; divergence clears aof_unified_active and resets
 * aof_selected_db so subsequent non-unified writes emit SELECT. */
TEST(AofLoadTest, unifiedStreamActiveAndDivergence) {
    setupAofLoadEnv();
    int old_align = server.aof_replication_alignment;
    int old_active = server.aof_unified_active;
    bool old_susp = server.aof_repl_offsets_suspended;
    bool old_div = server.aof_repl_diverged_during_rewrite;
    char *old_host = server.primary_host;
    int old_state = server.aof_state;
    int old_db = server.aof_selected_db;
    long long old_flushed = server.aof_flushed_reploff;
    int old_repl_allowed = server.replication_allowed;
    int old_loading = server.loading;
    char old_replid[CONFIG_RUN_ID_SIZE + 1];
    char old_replid2[CONFIG_RUN_ID_SIZE + 1];
    long long old_second_off = server.second_replid_offset;
    memcpy(old_replid, server.replid, sizeof(old_replid));
    memcpy(old_replid2, server.replid2, sizeof(old_replid2));

    server.aof_replication_alignment = AOF_REPL_ALIGN_UNIFIED;
    server.aof_unified_active = 0;
    server.aof_repl_offsets_suspended = false;
    server.primary_host = NULL;
    server.aof_state = AOF_ON;
    server.replication_allowed = 1;
    server.loading = 0;
    EXPECT_FALSE(aofUnifiedStreamActive());

    server.aof_unified_active = 1;
    EXPECT_TRUE(aofUnifiedStreamActive());

    server.aof_state = AOF_WAIT_REWRITE;
    EXPECT_TRUE(aofUnifiedStreamActive());

    server.aof_state = AOF_OFF;
    EXPECT_FALSE(aofUnifiedStreamActive());

    server.aof_state = AOF_ON;
    server.aof_selected_db = 3;
    server.aof_flushed_reploff = 500;
    aofMarkReplOffsetDiverged();
    EXPECT_FALSE(aofUnifiedStreamActive());
    EXPECT_EQ(server.aof_unified_active, 0);
    EXPECT_TRUE(server.aof_repl_offsets_suspended);
    EXPECT_EQ(server.aof_selected_db, -1);
    EXPECT_EQ(server.aof_flushed_reploff, -1);

    /* Even while already suspended during a recovery rewrite, an AOF-only write
     * must still set aof_repl_diverged_during_rewrite when unified is configured. */
    server.aof_repl_diverged_during_rewrite = false;
    aofMarkAofOnlyWriteDiverged();
    EXPECT_TRUE(server.aof_repl_diverged_during_rewrite);

    server.aof_replication_alignment = old_align;
    server.aof_unified_active = old_active;
    server.aof_repl_offsets_suspended = old_susp;
    server.aof_repl_diverged_during_rewrite = old_div;
    server.primary_host = old_host;
    server.aof_state = old_state;
    server.aof_selected_db = old_db;
    server.aof_flushed_reploff = old_flushed;
    server.replication_allowed = old_repl_allowed;
    server.loading = old_loading;
    memcpy(server.replid, old_replid, sizeof(old_replid));
    memcpy(server.replid2, old_replid2, sizeof(old_replid2));
    server.second_replid_offset = old_second_off;
}

/* Unified INCR AOF containing PING (even when PING is disabled/removed from
 * server.commands), PUBLISH, SPUBLISH, REPLCONF GETACK, and MULTI/EXEC
 * wrapping PUBLISH must replay cleanly with inline ts: in #HDR:v1. */
TEST(AofLoadTest, unifiedAofReplaySkipsEphemeralReplicationCommands) {
    setupAofLoadEnv();

    char tmpdir[] = "/tmp/valkey-aof-unified-XXXXXX";
    ASSERT_NE(mkdtemp(tmpdir), (char *)NULL);

    char aof_name[] = "appendonly.aof.1.incr.aof";
    char filepath[256];
    snprintf(filepath, sizeof(filepath), "%s/%s", tmpdir, aof_name);

    const char payload[] =
        "*3\r\n$3\r\nSET\r\n$2\r\nu1\r\n$2\r\nv1\r\n"
        "*1\r\n$4\r\nPING\r\n"
        "*3\r\n$7\r\nPUBLISH\r\n$2\r\nch\r\n$3\r\nmsg\r\n"
        "*3\r\n$8\r\nSPUBLISH\r\n$3\r\nsch\r\n$4\r\nsmsg\r\n"
        "*3\r\n$8\r\nREPLCONF\r\n$6\r\nGETACK\r\n$1\r\n*\r\n"
        "*1\r\n$5\r\nMULTI\r\n"
        "*3\r\n$7\r\nPUBLISH\r\n$2\r\nch\r\n$4\r\nmsg2\r\n"
        "*1\r\n$4\r\nEXEC\r\n"
        "*1\r\n$5\r\nMULTI\r\n"
        "*3\r\n$3\r\nSET\r\n$2\r\nu2\r\n$2\r\nv2\r\n"
        "*3\r\n$7\r\nPUBLISH\r\n$2\r\nch\r\n$4\r\nmsg3\r\n"
        "*1\r\n$4\r\nEXEC\r\n";
    size_t payload_len = sizeof(payload) - 1;
    char file_buf[1024];
    int total_len = snprintf(file_buf, sizeof(file_buf),
                             "#HDR:v1;len:%zu;replid:0123456789abcdef0123456789abcdef01234567;"
                             "reploff:%zu;ts:1700000000;\r\n%s",
                             payload_len, payload_len, payload);
    if (total_len <= 0 || (size_t)total_len >= sizeof(file_buf) ||
        writeAllToFile(filepath, file_buf, (size_t)total_len) != 0) {
        unlink(filepath);
        rmdir(tmpdir);
        FAIL() << "failed to write unified AOF fixture";
    }

    /* Simulate rename-command PING "" by removing ping from server.commands. */
    sds ping_name = sdsnew("ping");
    struct serverCommand *saved_ping = lookupCommandBySds(ping_name);
    if (saved_ping != NULL) hashtableDelete(server.commands, ping_name);

    char *old_dirname = server.aof_dirname;
    server.aof_dirname = tmpdir;
    int ret = runLoadSingleAof(aof_name, AOF_FILE_TYPE_INCR, 0, 1, (size_t)total_len);
    server.aof_dirname = old_dirname;

    if (saved_ping != NULL) hashtableAdd(server.commands, saved_ping);
    sdsfree(ping_name);

    robj *k1 = createStringObject("u1", 2);
    robj *k2 = createStringObject("u2", 2);
    robj *v1 = lookupKeyRead(server.db[0], k1);
    robj *v2 = lookupKeyRead(server.db[0], k2);

    EXPECT_EQ(ret, AOF_OK);
    EXPECT_NE(v1, (robj *)NULL);
    EXPECT_NE(v2, (robj *)NULL);
    if (v1 != NULL) {
        EXPECT_STREQ((char *)objectGetVal(v1), "v1");
    }
    if (v2 != NULL) {
        EXPECT_STREQ((char *)objectGetVal(v2), "v2");
    }

    /* Verify rename-command SET PUBLISH still executes SET (lookup runs first),
     * while a renamed PUBLISH (mypub) is still skipped by proc identity. */
    sds pub_name = sdsnew("publish");
    sds set_name = sdsnew("set");
    struct serverCommand *saved_pub = lookupCommandBySds(pub_name);
    struct serverCommand *saved_set = lookupCommandBySds(set_name);
    if (saved_pub != NULL && saved_set != NULL) {
        sds orig_pub_cname = saved_pub->current_name;
        sds orig_set_cname = saved_set->current_name;
        hashtableDelete(server.commands, pub_name);
        hashtableDelete(server.commands, set_name);
        saved_pub->current_name = sdsnew("mypub");
        saved_set->current_name = sdsnew("publish");
        hashtableAdd(server.commands, saved_pub);
        hashtableAdd(server.commands, saved_set);

        const char renamed_payload[] =
            "*3\r\n$7\r\nPUBLISH\r\n$3\r\nrk1\r\n$3\r\nrv1\r\n"
            "*3\r\n$5\r\nMYPUB\r\n$2\r\nch\r\n$3\r\nmsg\r\n";
        size_t rlen = sizeof(renamed_payload) - 1;
        EXPECT_EQ(writeAllToFile(filepath, renamed_payload, rlen), 0);
        server.aof_dirname = tmpdir;
        int rret = runLoadSingleAof(aof_name, AOF_FILE_TYPE_INCR, 0, 1, rlen);
        server.aof_dirname = old_dirname;
        EXPECT_EQ(rret, AOF_OK);

        robj *rk1 = createStringObject("rk1", 3);
        robj *rv1 = lookupKeyRead(server.db[0], rk1);
        EXPECT_NE(rv1, (robj *)NULL);
        if (rv1 != NULL) {
            EXPECT_STREQ((char *)objectGetVal(rv1), "rv1");
        }
        decrRefCount(rk1);

        hashtableDelete(server.commands, saved_pub->current_name);
        hashtableDelete(server.commands, saved_set->current_name);
        sdsfree(saved_pub->current_name);
        sdsfree(saved_set->current_name);
        saved_pub->current_name = orig_pub_cname;
        saved_set->current_name = orig_set_cname;
        hashtableAdd(server.commands, saved_pub);
        hashtableAdd(server.commands, saved_set);
    }
    sdsfree(pub_name);
    sdsfree(set_name);

    /* Verify rename-command PING "" + rename-command INCRBY PING:
     * 1-arg canonical PING is skipped via arity-mismatch fallback,
     * 3-arg PING counter 7 executes INCRBY, and malformed 2-arg PING fails. */
    sds incrby_name = sdsnew("incrby");
    sds ping_alias_name = sdsnew("ping");
    struct serverCommand *saved_ping2 = lookupCommandBySds(ping_alias_name);
    struct serverCommand *saved_incrby = lookupCommandBySds(incrby_name);
    if (saved_ping2 != NULL && saved_incrby != NULL) {
        sds orig_incrby_cname = saved_incrby->current_name;
        hashtableDelete(server.commands, ping_alias_name);
        hashtableDelete(server.commands, incrby_name);
        saved_incrby->current_name = sdsnew("ping");
        hashtableAdd(server.commands, saved_incrby);

        const char alias_payload[] =
            "*1\r\n$4\r\nPING\r\n"
            "*3\r\n$4\r\nPING\r\n$7\r\ncounter\r\n$1\r\n7\r\n";
        size_t alen = sizeof(alias_payload) - 1;
        EXPECT_EQ(writeAllToFile(filepath, alias_payload, alen), 0);
        server.aof_dirname = tmpdir;
        int aret = runLoadSingleAof(aof_name, AOF_FILE_TYPE_INCR, 0, 1, alen);
        server.aof_dirname = old_dirname;
        EXPECT_EQ(aret, AOF_OK);

        robj *ck = createStringObject("counter", 7);
        robj *cv = lookupKeyRead(server.db[0], ck);
        EXPECT_NE(cv, (robj *)NULL);
        if (cv != NULL) {
            long long cval = 0;
            EXPECT_EQ(getLongLongFromObject(cv, &cval), C_OK);
            EXPECT_EQ(cval, 7);
        }
        decrRefCount(ck);

        const char bad_alias_payload[] = "*2\r\n$4\r\nPING\r\n$7\r\ncounter\r\n";
        size_t blen = sizeof(bad_alias_payload) - 1;
        EXPECT_EQ(writeAllToFile(filepath, bad_alias_payload, blen), 0);
        server.aof_dirname = tmpdir;
        int bret = runLoadSingleAof(aof_name, AOF_FILE_TYPE_INCR, 0, 1, blen);
        server.aof_dirname = old_dirname;
        EXPECT_EQ(bret, AOF_FAILED);

        hashtableDelete(server.commands, saved_incrby->current_name);
        sdsfree(saved_incrby->current_name);
        saved_incrby->current_name = orig_incrby_cname;
        hashtableAdd(server.commands, saved_incrby);
        hashtableAdd(server.commands, saved_ping2);
    }
    sdsfree(incrby_name);
    sdsfree(ping_alias_name);

    decrRefCount(k1);
    decrRefCount(k2);
    unlink(filepath);
    rmdir(tmpdir);
}

/* Manifest files round-trip the per-file `repl-aligned 1` flag alongside
 * `integrity 1` and verify manifest checksum validation (both match and
 * deliberate mismatch). */
TEST(AofLoadTest, unifiedManifestRoundTrip) {
    setupAofLoadEnv();
    crc64_init();
    int old_integrity = server.aof_integrity_check;
    server.aof_integrity_check = 1;

    char tmpdir[] = "/tmp/valkey-aof-manifest-XXXXXX";
    if (mkdtemp(tmpdir) == NULL) {
        server.aof_integrity_check = old_integrity;
        FAIL() << "mkdtemp failed";
    }
    char mpath[256];
    snprintf(mpath, sizeof(mpath), "%s/appendonly.aof.manifest", tmpdir);

    const char body[] =
        "file appendonly.aof.1.base.rdb seq 1 type b integrity 1 checksum 0\n"
        "file appendonly.aof.1.incr.aof seq 1 type i integrity 1 repl-aligned 1\n"
        "file appendonly.aof.2.incr.aof seq 2 type i integrity 1\n";
    uint64_t crc = crc64(0, (const unsigned char *)body, sizeof(body) - 1);
    EXPECT_NE(crc, 0u);

    char manifest_buf[512];
    int mlen = snprintf(manifest_buf, sizeof(manifest_buf), "%s# manifest-checksum: %llu\n", body,
                        (unsigned long long)crc);
    aofManifest *am = NULL;
    aofManifest *bad_am = NULL;
    if (mlen > 0 && writeAllToFile(mpath, manifest_buf, (size_t)mlen) == 0) {
        sds mpath_sds = sdsnew(mpath);
        int mismatch = 0;
        am = aofLoadManifestFromFile(mpath_sds, &mismatch);
        EXPECT_NE(am, (aofManifest *)NULL);
        EXPECT_EQ(mismatch, 0);
        if (am != NULL && listLength(am->incr_aof_list) == 2u) {
            aofInfo *ai1 = (aofInfo *)listNodeValue(listFirst(am->incr_aof_list));
            aofInfo *ai2 = (aofInfo *)listNodeValue(listLast(am->incr_aof_list));
            EXPECT_EQ(ai1->repl_aligned, 1);
            EXPECT_EQ(ai1->integrity, 1);
            EXPECT_EQ(ai2->repl_aligned, 0);
            EXPECT_EQ(ai2->integrity, 1);
            EXPECT_EQ(aofManifestHasReplAligned(am), 1);

            /* Serialize back via getAofManifestAsString() and re-parse to verify round-trip. */
            sds serialized = getAofManifestAsString(am);
            EXPECT_NE(strstr(serialized, "repl-aligned 1"), (char *)NULL);
            EXPECT_EQ(writeAllToFile(mpath, serialized, sdslen(serialized)), 0);
            int rt_mismatch = 0;
            aofManifest *rt_am = aofLoadManifestFromFile(mpath_sds, &rt_mismatch);
            EXPECT_NE(rt_am, (aofManifest *)NULL);
            EXPECT_EQ(rt_mismatch, 0);
            if (rt_am != NULL) {
                EXPECT_EQ(aofManifestHasReplAligned(rt_am), 1);
                aofManifestFree(rt_am);
            }
            sdsfree(serialized);
        } else {
            ADD_FAILURE() << "expected 2 INCR entries in manifest";
        }

        /* Corrupt a byte in the body and confirm checksum mismatch is caught. */
        manifest_buf[sizeof(body) - 3] = '0';
        EXPECT_EQ(writeAllToFile(mpath, manifest_buf, (size_t)mlen), 0);
        int bad_mismatch = 0;
        bad_am = aofLoadManifestFromFile(mpath_sds, &bad_mismatch);
        EXPECT_EQ(bad_mismatch, 1);
        sdsfree(mpath_sds);
    } else {
        ADD_FAILURE() << "failed to write manifest fixture";
    }

    if (am != NULL) aofManifestFree(am);
    if (bad_am != NULL) aofManifestFree(bad_am);
    server.aof_integrity_check = old_integrity;
    unlink(mpath);
    rmdir(tmpdir);
}
