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
int loadSingleAppendOnlyFile(const aofInfo *ai, int last_file, rdbSaveInfo *repl);
int rewriteAppendOnlyFileRio(rio *aof);
aofInfo *aofInfoCreate(void);
aofManifest *aofManifestCreate(void);
aofManifest *aofLoadManifestFromFile(sds am_filepath, int *checksum_mismatch);
sds getAofManifestAsString(aofManifest *am);
sds getAofManifestFileName(void);
int writeAofManifestFile(sds buf);
int persistAofManifest(aofManifest *am);
int openNewIncrAofForAppend(const char *reason);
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
        crc64_init();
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

    for (int i = 0; i < server.dbnum; i++) {
        if (server.db[i] && server.db[i]->keys) kvstoreEmpty(server.db[i]->keys, NULL);
    }
    if (server.aof_manifest) {
        aofManifestFree(server.aof_manifest);
        server.aof_manifest = NULL;
    }
    server.aof_fd = -1;
    server.aof_state = AOF_ON;
    server.aof_fsync = AOF_FSYNC_EVERYSEC;
    server.aof_no_fsync_on_rewrite = 0;
    server.aof_disable_auto_gc = 0;
    server.aof_load_truncated = 1;
    server.aof_integrity_check = 0;
    server.aof_integrity_active = 0;
    server.aof_rewrite_integrity = 0;
    server.aof_rewrite_use_rdb_preamble = 0;
    server.aof_running_checksum = 0;
    server.aof_replication_alignment = 0;
    server.aof_repl_alignment_active = false;
    server.aof_rewrite_repl_offset = -1;
    server.aof_repl_alignment_leave_pending = false;
    server.aof_repl_alignment_last_retry_ms = 0;
    server.aof_rewrite_scheduled = 0;
    server.aof_last_write_status = C_OK;
    server.aof_last_write_errno = 0;
    server.aof_bio_fsync_status = C_OK;
    server.aof_bio_fsync_errno = 0;
    server.aof_bio_fsync_failed = false;
    server.aof_current_size = 0;
    server.aof_last_incr_size = 0;
    server.aof_last_incr_fsync_offset = 0;
    server.aof_timestamp_enabled = 0;
    server.aof_cur_timestamp = 0;
    server.child_pid = -1;
    server.child_type = CHILD_TYPE_NONE;
    server.primary_host = NULL;
    server.repl_backlog = NULL;
    server.replication_allowed = 1;
    server.primary_repl_offset = 0;
    server.second_replid_offset = -1;
    memset(server.replid, '0', CONFIG_RUN_ID_SIZE);
    server.replid[CONFIG_RUN_ID_SIZE] = '\0';
    memset(server.replid2, '0', CONFIG_RUN_ID_SIZE);
    server.replid2[CONFIG_RUN_ID_SIZE] = '\0';
    server.replicas_eldb = -1;
    server.unixtime = time(NULL);
    server.mstime = mstime();
    server.aof_last_fsync = server.mstime;
    sdsclear(server.aof_buf);
    sdsclear(server.aof_retry_buf);
}

static void ensureDbCount(int count) {
    if (server.dbnum < count) {
        server.db = (serverDb **)zrealloc(server.db, sizeof(serverDb *) * count);
        for (int i = server.dbnum; i < count; i++) server.db[i] = NULL;
        server.dbnum = count;
    }
    for (int i = 0; i < count; i++) {
        createDatabaseIfNeeded(i);
        kvstoreEmpty(server.db[i]->keys, NULL);
    }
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
    aofInfo ai;
    memset(&ai, 0, sizeof(ai));
    ai.file_name = sdsnew(aof_name);
    ai.file_seq = 1;
    ai.file_type = type;
    ai.integrity = integrity;
    startLoading(size, RDBFLAGS_AOF_PREAMBLE, 0);
    int ret = loadSingleAppendOnlyFile(&ai, last_file, NULL);
    stopLoading(ret == AOF_OK || ret == AOF_TRUNCATED);
    sdsfree(ai.file_name);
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
    ASSERT_EQ(openNewIncrAofForAppend("test"), C_OK);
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

TEST(AofManifestWriteTest, WriteAofManifestFilePreservesErrno) {
    setupAofLoadEnv();
    char *old_dirname = server.aof_dirname;
    char missing_dir[] = "/tmp/valkey-nonexistent-aof-dir-XXXXXX";
    server.aof_dirname = missing_dir;

    sds buf = sdsnew("file appendonly.aof.1.incr.aof seq 1 type i\n");
    errno = 0;
    int ret = writeAofManifestFile(buf);
    int err = errno;
    sdsfree(buf);

    EXPECT_EQ(ret, C_ERR);
    EXPECT_EQ(err, ENOENT);

    server.aof_dirname = old_dirname;
}

#define TEST_MANIFEST_REPLID_1 "0123456789abcdef0123456789abcdef01234567"
#define TEST_MANIFEST_REPLID_2 "fedcba9876543210fedcba9876543210fedcba98"
#define TEST_REPL_FOOTER "#REPL:v1;id:" TEST_MANIFEST_REPLID_1 ";offset:100;db:0;\r\n"

static aofInfo *makeTestAofInfo(const char *name, long long seq, aof_file_type type, int integrity, int repl_aligned, const char *repl_id, long long repl_offset, int repl_stream_db) {
    aofInfo *ai = aofInfoCreate();
    ai->file_name = sdsnew(name);
    ai->file_seq = seq;
    ai->file_type = type;
    ai->integrity = integrity;
    ai->repl_aligned = repl_aligned;
    if (repl_id != NULL) {
        ai->has_repl = 1;
        memcpy(ai->repl_id, repl_id, CONFIG_RUN_ID_SIZE + 1);
        ai->repl_offset = repl_offset;
    }
    ai->repl_stream_db = repl_stream_db;
    return ai;
}

/* Only call with a directory freshly created by mkdtemp(). */
static void cleanupTestAofManifestDir(char *tmpdir, aofManifest *am) {
    if (am != NULL) aofManifestFree(am);
    EXPECT_EQ(dirRemove(tmpdir), 0);
}

typedef struct testAofDir {
    char path[64];
    char *old_dirname;
} testAofDir;

static int startTestAofDir(testAofDir *dir) {
    setupAofLoadEnv();
    strcpy(dir->path, "/tmp/valkey-aof-test-XXXXXX");
    if (mkdtemp(dir->path) == NULL) return C_ERR;
    dir->old_dirname = server.aof_dirname;
    server.aof_dirname = dir->path;
    return C_OK;
}

static void finishTestAofDir(testAofDir *dir) {
    if (server.aof_fd != -1) {
        close(server.aof_fd);
        server.aof_fd = -1;
    }
    cleanupTestAofManifestDir(dir->path, server.aof_manifest);
    server.aof_manifest = NULL;
    server.aof_dirname = dir->old_dirname;
}

static aofManifest *reloadTestManifest(void) {
    sds name = getAofManifestFileName();
    sds path = sdscatprintf(sdsempty(), "%s/%s", server.aof_dirname, name);
    aofManifest *am = aofLoadManifestFromFile(path, NULL);
    sdsfree(path);
    sdsfree(name);
    return am;
}

/* BASE stores its own replication position. Only INCR entries need
 * replication metadata, including the starting DB after leaving alignment. */
TEST(AofManifestReplTest, FormatAndParseRoundTrip) {
    setupAofLoadEnv();
    server.aof_integrity_check = 1;

    aofManifest *am = aofManifestCreate();

    aofInfo *base = makeTestAofInfo("appendonly.aof.2.base.aof", 2, AOF_FILE_TYPE_BASE, 1, 0, NULL, 0, 0);
    base->has_checksum = 1;
    base->last_checksum = 42;
    am->base_aof_info = base;

    listAddNodeTail(am->history_aof_list,
                    makeTestAofInfo("appendonly.aof.1.base.aof", 1, AOF_FILE_TYPE_HIST, 0, 0, NULL, 0, 0));
    listAddNodeTail(am->history_aof_list,
                    makeTestAofInfo("appendonly.aof.1.incr.aof", 1, AOF_FILE_TYPE_HIST, 0, 1, NULL, 0, 2));
    /* Simulates in-place leave: repl-aligned + repl-stream-db without has_repl. */
    listAddNodeTail(am->incr_aof_list,
                    makeTestAofInfo("appendonly.aof.2.incr.aof", 2, AOF_FILE_TYPE_INCR, 1, 1, NULL, 0, 3));
    listAddNodeTail(
        am->incr_aof_list,
        makeTestAofInfo("appendonly.aof.3.incr.aof", 3, AOF_FILE_TYPE_INCR, 1, 1, TEST_MANIFEST_REPLID_2, 1234, 5));

    sds content = getAofManifestAsString(am);
    EXPECT_TRUE(aofManifestHasReplAligned(am));

    char tmpdir[] = "/tmp/valkey-aof-manifest-XXXXXX";
    ASSERT_NE(mkdtemp(tmpdir), (char *)NULL);
    char mpath[256];
    snprintf(mpath, sizeof(mpath), "%s/appendonly.aof.manifest", tmpdir);
    ASSERT_EQ(writeAllToFile(mpath, content, sdslen(content)), 0);

    int mismatch = 1;
    sds mpath_sds = sdsnew(mpath);
    aofManifest *loaded = aofLoadManifestFromFile(mpath_sds, &mismatch);
    sdsfree(mpath_sds);
    ASSERT_NE(loaded, (aofManifest *)NULL);
    EXPECT_EQ(mismatch, 0);
    ASSERT_NE(loaded->base_aof_info, (aofInfo *)NULL);
    EXPECT_EQ(loaded->base_aof_info->repl_aligned, 0);
    EXPECT_EQ(loaded->base_aof_info->has_repl, 0);
    EXPECT_EQ(loaded->base_aof_info->last_checksum, 42UL);

    ASSERT_EQ(listLength(loaded->history_aof_list), 2UL);
    aofInfo *l_hist_base = (aofInfo *)listNodeValue(listFirst(loaded->history_aof_list));
    EXPECT_EQ(l_hist_base->file_type, AOF_FILE_TYPE_HIST);
    EXPECT_EQ(l_hist_base->repl_aligned, 0);
    EXPECT_EQ(l_hist_base->has_repl, 0);

    aofInfo *l_hist_incr = (aofInfo *)listNodeValue(listLast(loaded->history_aof_list));
    EXPECT_EQ(l_hist_incr->file_type, AOF_FILE_TYPE_HIST);
    EXPECT_EQ(l_hist_incr->repl_aligned, 1);
    EXPECT_EQ(l_hist_incr->has_repl, 0);
    EXPECT_EQ(l_hist_incr->repl_stream_db, 2);

    ASSERT_EQ(listLength(loaded->incr_aof_list), 2UL);
    aofInfo *l_incr1 = (aofInfo *)listNodeValue(listFirst(loaded->incr_aof_list));
    EXPECT_EQ(l_incr1->repl_aligned, 1);
    EXPECT_EQ(l_incr1->has_repl, 0);
    EXPECT_EQ(l_incr1->repl_stream_db, 3);

    aofInfo *l_incr2 = (aofInfo *)listNodeValue(listLast(loaded->incr_aof_list));
    EXPECT_EQ(l_incr2->repl_aligned, 1);
    EXPECT_EQ(l_incr2->has_repl, 1);
    EXPECT_STREQ(l_incr2->repl_id, TEST_MANIFEST_REPLID_2);
    EXPECT_EQ(l_incr2->repl_offset, 1234LL);
    EXPECT_EQ(l_incr2->repl_stream_db, 5);

    aofManifestFree(loaded);
    aofManifestFree(am);
    sdsfree(content);
    unlink(mpath);
    rmdir(tmpdir);
}

TEST(AofLoadTest, replFooterRequiresACompleteValidLine) {
    rdbSaveInfo rsi = RDB_SAVE_INFO_INIT;
    const char valid[] = "#REPL:v1;id:" TEST_MANIFEST_REPLID_1 ";offset:9223372036854775807;db:3;\r\n";
    ASSERT_EQ(aofParseReplFooter(valid, &rsi), C_OK);
    EXPECT_EQ(rsi.repl_id_is_set, 1);
    EXPECT_STREQ(rsi.repl_id, TEST_MANIFEST_REPLID_1);
    EXPECT_EQ(rsi.repl_offset, LLONG_MAX);
    EXPECT_EQ(rsi.repl_stream_db, 3);
    EXPECT_EQ(aofParseReplFooter(TEST_REPL_FOOTER, NULL), C_OK);

    const char *invalid[] = {
        "#REPL:v2;id:" TEST_MANIFEST_REPLID_1 ";offset:100;db:0;\r\n",
        "#REPL:v1;id:012345;offset:100;db:0;\r\n",
        "#REPL:v1;id:0123456789abcdef0123456789abcdef0123456z;offset:100;db:0;\r\n",
        "#REPL:v1;id:" TEST_MANIFEST_REPLID_1 ";offset:-1;db:0;\r\n",
        "#REPL:v1;id:" TEST_MANIFEST_REPLID_1 ";offset:9223372036854775808;db:0;\r\n",
        "#REPL:v1;id:" TEST_MANIFEST_REPLID_1 ";offset:100;db:-1;\r\n",
        "#REPL:v1;id:" TEST_MANIFEST_REPLID_1 ";offset:100;db:2147483648;\r\n",
        "#REPL:v1;id:" TEST_MANIFEST_REPLID_1 ";offset:100;db:0;",
        TEST_REPL_FOOTER "trailing data",
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        EXPECT_EQ(aofParseReplFooter(invalid[i], NULL), C_ERR) << invalid[i];
    }
}

TEST(AofLoadTest, replAlignedSelectsDbSkipsReplicaOnlyAndValidatesDb) {
    testAofDir dir;
    ASSERT_EQ(startTestAofDir(&dir), C_OK);
    ensureDbCount(2);

    char aof_name[] = "appendonly.aof.1.incr.aof";
    char filepath[256];
    snprintf(filepath, sizeof(filepath), "%s/%s", dir.path, aof_name);

    const char data[] =
        "*1\r\n$4\r\nPING\r\n"
        "*3\r\n$7\r\nPUBLISH\r\n$2\r\nch\r\n$3\r\nmsg\r\n"
        "*3\r\n$8\r\nREPLCONF\r\n$6\r\nGETACK\r\n$1\r\n*\r\n"
        "*3\r\n$3\r\nSET\r\n$2\r\nk1\r\n$2\r\nv1\r\n";
    size_t len = sizeof(data) - 1;
    ASSERT_EQ(writeAllToFile(filepath, data, len), 0);

    /* 1. repl == NULL (DEBUG LOADAOF path) still selects DB 1 and skips replica-only cmds. */
    aofInfo ai;
    memset(&ai, 0, sizeof(ai));
    ai.file_name = sdsnew(aof_name);
    ai.file_seq = 1;
    ai.file_type = AOF_FILE_TYPE_INCR;
    ai.repl_aligned = 1;
    ai.repl_stream_db = 1;

    startLoading(len, RDBFLAGS_AOF_PREAMBLE, 0);
    int ret = loadSingleAppendOnlyFile(&ai, 1, NULL);
    stopLoading(ret == AOF_OK);
    EXPECT_EQ(ret, AOF_OK);

    robj *k1 = createStringObject("k1", 2);
    EXPECT_EQ(lookupKeyRead(server.db[0], k1), (robj *)NULL);
    robj *v1 = lookupKeyRead(server.db[1], k1);
    ASSERT_NE(v1, (robj *)NULL);
    EXPECT_STREQ((char *)objectGetVal(v1), "v1");
    decrRefCount(k1);

    /* 2. Out-of-range repl-stream-db fails even when repl == NULL. */
    ai.repl_stream_db = server.dbnum;
    EXPECT_EQ(loadSingleAppendOnlyFile(&ai, 1, NULL), AOF_FAILED);

    /* 3. With has_repl = 1 via loadAppendOnlyFiles(), offset includes replica-only bytes. */
    kvstoreEmpty(server.db[1]->keys, NULL);
    aofManifest *am = aofManifestCreate();
    listAddNodeTail(am->incr_aof_list,
                    makeTestAofInfo(aof_name, 1, AOF_FILE_TYPE_INCR, 0, 1, TEST_MANIFEST_REPLID_1, 100, 1));

    const rdbSaveInfo rsi_init = RDB_SAVE_INFO_INIT;
    rdbSaveInfo rsi = rsi_init;
    EXPECT_EQ(loadAppendOnlyFiles(am, &rsi), AOF_OK);
    EXPECT_EQ(rsi.repl_id_is_set, 1);
    EXPECT_STREQ(rsi.repl_id, TEST_MANIFEST_REPLID_1);
    EXPECT_EQ(rsi.repl_offset, 100LL + (long long)len);
    EXPECT_EQ(rsi.repl_stream_db, 1);

    /* The first INCR can anchor a lone stream, but offset arithmetic must not wrap. */
    aofInfo *first = (aofInfo *)listNodeValue(listFirst(am->incr_aof_list));
    first->repl_offset = LLONG_MAX - 5;
    rsi = rsi_init;
    EXPECT_EQ(loadAppendOnlyFiles(am, &rsi), AOF_OK);
    EXPECT_EQ(rsi.repl_id_is_set, 0);

    sdsfree(ai.file_name);
    aofManifestFree(am);
    finishTestAofDir(&dir);
}

/* A later aligned INCR cannot supply a missing or stale snapshot position. */
TEST(AofLoadTest, respBaseRequiresTerminalReplFooter) {
    testAofDir dir;
    ASSERT_EQ(startTestAofDir(&dir), C_OK);
    aofManifest *am = aofManifestCreate();
    am->base_aof_info = makeTestAofInfo("base.aof", 1, AOF_FILE_TYPE_BASE, 0, 0, NULL, 0, 0);
    listAddNodeTail(am->incr_aof_list,
                    makeTestAofInfo("incr.aof", 1, AOF_FILE_TYPE_INCR, 0, 1, TEST_MANIFEST_REPLID_1, 100, 0));
    char base[256], incr[256];
    snprintf(base, sizeof(base), "%s/base.aof", dir.path);
    snprintf(incr, sizeof(incr), "%s/incr.aof", dir.path);
    const char ping[] = "*1\r\n$4\r\nPING\r\n";
    ASSERT_EQ(writeAllToFile(incr, ping, sizeof(ping) - 1), 0);

    const struct {
        const char *data;
        int integrity;
    } unanchored[] = {
        {"", 0},
        {"#REPL:v1;id:" TEST_MANIFEST_REPLID_1 ";offset:100;db:0;extra;\r\n", 0},
        {TEST_REPL_FOOTER TEST_REPL_FOOTER, 0},
        {TEST_REPL_FOOTER "#TS:1700000000\r\n", 0},
        {TEST_REPL_FOOTER "*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$1\r\nv\r\n", 0},
        /* Malformed or repeated CRCs invalidate the footer even without verification. */
        {TEST_REPL_FOOTER "#CRC:bad\r\n", 1},
        {TEST_REPL_FOOTER "#CRC:1\r\n#CRC:2\r\n", 1},
    };
    for (size_t i = 0; i < sizeof(unanchored) / sizeof(unanchored[0]); i++) {
        const char *data = unanchored[i].data;
        am->base_aof_info->integrity = unanchored[i].integrity;
        ASSERT_EQ(writeAllToFile(base, data, strlen(data)), 0);
        rdbSaveInfo rsi = RDB_SAVE_INFO_INIT;
        EXPECT_EQ(loadAppendOnlyFiles(am, &rsi), AOF_OK) << data;
        EXPECT_EQ(rsi.repl_id_is_set, 0) << data;
    }

    /* The CRC covers the footer and is the only line allowed to follow it. */
    am->base_aof_info->integrity = 1;
    uint64_t crc = crc64(0, (const unsigned char *)TEST_REPL_FOOTER, sizeof(TEST_REPL_FOOTER) - 1);
    sds protected_base = sdscatprintf(sdsempty(), TEST_REPL_FOOTER "#CRC:%llu\r\n", (unsigned long long)crc);
    ASSERT_EQ(writeAllToFile(base, protected_base, sdslen(protected_base)), 0);
    sdsfree(protected_base);
    for (int verify = 0; verify <= 1; verify++) {
        server.aof_integrity_check = verify;
        rdbSaveInfo rsi = RDB_SAVE_INFO_INIT;
        EXPECT_EQ(loadAppendOnlyFiles(am, &rsi), AOF_OK) << verify;
        EXPECT_EQ(rsi.repl_id_is_set, 1) << verify;
        EXPECT_EQ(rsi.repl_offset, 114LL) << verify; /* 100 + 14 bytes of PING. */
    }

    aofManifestFree(am);
    finishTestAofDir(&dir);
}

TEST(AofLoadTest, onlyContiguousIncrsExtendTheSnapshotOffset) {
    testAofDir dir;
    ASSERT_EQ(startTestAofDir(&dir), C_OK);
    char base[256], path1[256], path2[256];
    snprintf(base, sizeof(base), "%s/base.aof", dir.path);
    snprintf(path1, sizeof(path1), "%s/1.incr.aof", dir.path);
    snprintf(path2, sizeof(path2), "%s/2.incr.aof", dir.path);
    ASSERT_EQ(writeAllToFile(base, TEST_REPL_FOOTER, sizeof(TEST_REPL_FOOTER) - 1), 0);
    ASSERT_EQ(writeAllToFile(path1, "", 0), 0);
    aofManifest *am = aofManifestCreate();
    am->base_aof_info = makeTestAofInfo("base.aof", 1, AOF_FILE_TYPE_BASE, 0, 0, NULL, 0, 0);
    aofInfo *first = makeTestAofInfo("1.incr.aof", 1, AOF_FILE_TYPE_INCR, 0, 0, NULL, 0, 0);
    listAddNodeTail(am->incr_aof_list, first);

    /* An ordinary empty final INCR preserves the snapshot, but a suspended one cannot. */
    const rdbSaveInfo empty = RDB_SAVE_INFO_INIT;
    rdbSaveInfo rsi = empty;
    EXPECT_EQ(loadAppendOnlyFiles(am, &rsi), AOF_OK);
    EXPECT_EQ(rsi.repl_id_is_set, 1);
    EXPECT_STREQ(rsi.repl_id, TEST_MANIFEST_REPLID_1);
    EXPECT_EQ(rsi.repl_offset, 100LL);
    first->repl_aligned = 1;
    rsi = empty;
    EXPECT_EQ(loadAppendOnlyFiles(am, &rsi), AOF_OK);
    EXPECT_EQ(rsi.repl_id_is_set, 0);

    /* Even an empty ordinary INCR breaks the chain if another file follows. */
    first->repl_aligned = 0;
    const char ping[] = "*1\r\n$4\r\nPING\r\n";
    ASSERT_EQ(writeAllToFile(path2, ping, sizeof(ping) - 1), 0);
    aofInfo *second = makeTestAofInfo("2.incr.aof", 2, AOF_FILE_TYPE_INCR, 0, 1, TEST_MANIFEST_REPLID_2, 100, 0);
    listAddNodeTail(am->incr_aof_list, second);
    rsi = empty;
    EXPECT_EQ(loadAppendOnlyFiles(am, &rsi), AOF_OK);
    EXPECT_EQ(rsi.repl_id_is_set, 0);

    /* The second INCR continues the first, but the first doesn't continue the BASE. */
    ASSERT_EQ(writeAllToFile(path1, ping, sizeof(ping) - 1), 0);
    listDelNode(am->incr_aof_list, listFirst(am->incr_aof_list));
    first = makeTestAofInfo("1.incr.aof", 1, AOF_FILE_TYPE_INCR, 0, 1, TEST_MANIFEST_REPLID_1, 101, 0);
    listAddNodeHead(am->incr_aof_list, first);
    second->repl_offset = 115;
    rsi = empty;
    EXPECT_EQ(loadAppendOnlyFiles(am, &rsi), AOF_OK);
    EXPECT_EQ(rsi.repl_id_is_set, 0);

    first->repl_offset = 100;
    rsi = empty;
    EXPECT_EQ(loadAppendOnlyFiles(am, &rsi), AOF_OK);
    EXPECT_EQ(rsi.repl_id_is_set, 0); /* Now the gap is between the two INCRs. */

    second->repl_offset = 114;
    rsi = empty;
    EXPECT_EQ(loadAppendOnlyFiles(am, &rsi), AOF_OK);
    EXPECT_EQ(rsi.repl_id_is_set, 1);
    EXPECT_STREQ(rsi.repl_id, TEST_MANIFEST_REPLID_2);
    EXPECT_EQ(rsi.repl_offset, 128LL);

    aofManifestFree(am);
    finishTestAofDir(&dir);
}

/* Verify aofIsReplicaOnlyCommand() covers all replica-only commands (both with
 * NULL cmd disabled-name fallback and with non-NULL serverCommand handlers,
 * including renamed commands) and keeps non-replica-only commands replayed. */
TEST(AofReplAlignmentTest, isReplicaOnlyCommandFilter) {
    setupAofLoadEnv();

    /* NULL handler exercises the disabled-command name fallback; non-NULL checks
     * handler identity (including renamed commands). */
    const struct {
        const char *handler;
        const char *args[3];
        bool skip;
    } cases[] = {
        {NULL, {"PING", NULL, NULL}, true},
        {"set", {"PING", NULL, NULL}, false},
        {NULL, {"PUBLISH", "c", "m"}, true},
        {"publish", {"MYPUB", "c", "m"}, true},
        {NULL, {"SPUBLISH", "c", "m"}, true},
        {NULL, {"REPLCONF", "GETACK", "*"}, true},
        {NULL, {"REPLCONF", "ACK", "0"}, false},
        {NULL, {"CLUSTER", "SETSLOT", "0"}, true},
        {"cluster|setslot", {"MYCL", "SETSLOT", "0"}, true},
        {NULL, {"CLUSTER", "FAILOVER", NULL}, true},
        {"cluster|failover", {"MYCL", "FAILOVER", NULL}, true},
        {NULL, {"CLUSTER", "SYNCSLOTS", "ESTABLISH"}, false},
        {"cluster|syncslots", {"CLUSTER", "SYNCSLOTS", "ESTABLISH"}, false},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        struct serverCommand *cmd = NULL;
        if (cases[i].handler != NULL) {
            cmd = lookupCommandByCString(cases[i].handler);
            ASSERT_NE(cmd, (struct serverCommand *)NULL) << cases[i].handler;
        }
        robj *argv[3];
        int argc = 0;
        for (; argc < 3 && cases[i].args[argc] != NULL; argc++) {
            argv[argc] = createStringObject(cases[i].args[argc], strlen(cases[i].args[argc]));
        }
        EXPECT_EQ(aofIsReplicaOnlyCommand(cmd, argv, argc), cases[i].skip) << i;
        for (int j = 0; j < argc; j++) decrRefCount(argv[j]);
    }

    robj *int_argv[1] = {createStringObjectFromLongLong(42)};
    EXPECT_FALSE(aofIsReplicaOnlyCommand(NULL, int_argv, 1));
    decrRefCount(int_argv[0]);
}

/* Start a rotation in an already committed stream, not a provisional rewrite. */
static int openTestAlignedIncr(void) {
    server.aof_replication_alignment = 1;
    server.aof_repl_alignment_active = true;
    memcpy(server.replid, TEST_MANIFEST_REPLID_1, CONFIG_RUN_ID_SIZE + 1);
    server.aof_manifest = aofManifestCreate();
    return openNewIncrAofForAppend("test");
}

TEST(AofReplAlignmentTest, inPlaceLeavePersistsOnEmptyFlush) {
    testAofDir dir;
    ASSERT_EQ(startTestAofDir(&dir), C_OK);
    ensureDbCount(2);
    server.replicas_eldb = 1;
    ASSERT_EQ(openTestAlignedIncr(), C_OK);
    int fd = server.aof_fd;

    aofLeaveReplAlignment();
    EXPECT_FALSE(aofReplAlignmentActive());
    EXPECT_TRUE(server.aof_repl_alignment_leave_pending);
    EXPECT_EQ(openNewIncrAofForAppend("test"), C_ERR);
    flushAppendOnlyFile(1);
    EXPECT_FALSE(server.aof_repl_alignment_leave_pending);
    EXPECT_EQ(server.aof_fd, fd);
    EXPECT_STREQ(aofReplicationAlignmentState(), "suspended");

    aofManifest *reloaded = reloadTestManifest();
    ASSERT_NE(reloaded, (aofManifest *)NULL);
    ASSERT_EQ(listLength(reloaded->incr_aof_list), 1UL);
    aofInfo *ai = (aofInfo *)listNodeValue(listLast(reloaded->incr_aof_list));
    EXPECT_EQ(ai->repl_aligned, 1);
    EXPECT_EQ(ai->has_repl, 0);
    EXPECT_EQ(ai->repl_stream_db, 1);

    /* A restart must not turn the stripped INCR back into a stream anchor.
     * Simulate a restored offset so startup must rely on the cleared has_repl flag. */
    close(server.aof_fd);
    server.aof_fd = -1;
    aofManifestFree(server.aof_manifest);
    server.aof_manifest = reloaded;
    server.second_replid_offset = server.primary_repl_offset + 1;
    aofOpenIfNeededOnServerStart();
    EXPECT_FALSE(aofReplAlignmentActive());
    EXPECT_EQ(listLength(server.aof_manifest->incr_aof_list), 1UL);

    finishTestAofDir(&dir);
}

TEST(AofReplAlignmentTest, leaveBlocksBufferedWritesUntilManifestIsDurable) {
    testAofDir dir;
    ASSERT_EQ(startTestAofDir(&dir), C_OK);
    server.aof_timestamp_enabled = 1;
    server.unixtime = 1700000000;
    ASSERT_EQ(openTestAlignedIncr(), C_OK);
    ASSERT_EQ(listLength(server.aof_manifest->incr_aof_list), 1UL);
    aofInfo *ai = (aofInfo *)listNodeValue(listLast(server.aof_manifest->incr_aof_list));
    sds incr_path = sdscatprintf(sdsempty(), "%s/%s", dir.path, ai->file_name);

    server.aof_buf = sdscat(server.aof_buf, "*3\r\n$3\r\nSET\r\n$9\r\npre_leave\r\n$1\r\n1\r\n");
    aofLeaveReplAlignment();
    const char expected[] = "#TS:1700000000\r\n*3\r\n$3\r\nSET\r\n$9\r\npre_leave\r\n$1\r\n1\r\n";
    EXPECT_STREQ(server.aof_buf, expected);

    char missing_dir[] = "/tmp/valkey-nonexistent-leave-dir-XXXXXX";
    server.aof_dirname = missing_dir;
    flushAppendOnlyFile(1);
    EXPECT_TRUE(server.aof_repl_alignment_leave_pending);
    EXPECT_EQ(server.aof_last_write_status, C_ERR);
    EXPECT_EQ(server.aof_last_write_errno, ENOENT);
    char disk_buf[128];
    EXPECT_EQ(readAllFromFile(incr_path, disk_buf, sizeof(disk_buf)), 0);

    server.aof_dirname = dir.path;
    server.aof_fsync = AOF_FSYNC_NO;
    flushAppendOnlyFile(1);
    EXPECT_FALSE(server.aof_repl_alignment_leave_pending);
    EXPECT_EQ(server.aof_last_write_status, C_OK);
    ASSERT_EQ(readAllFromFile(incr_path, disk_buf, sizeof(disk_buf)), (ssize_t)(sizeof(expected) - 1));
    EXPECT_EQ(memcmp(disk_buf, expected, sizeof(expected) - 1), 0);

    sdsfree(incr_path);
    finishTestAofDir(&dir);
}

/* On server start, aofOpenIfNeededOnServerStart() must eagerly rotate past a
 * non-empty aligned INCR file (preserving its repl-id/repl-offset and the
 * running integrity checksum), and reuse a 0-byte aligned INCR file in place
 * on subsequent idle restarts. */
TEST(AofReplAlignmentTest, serverStartEagerRotationAndEmptyReusePreservesChecksum) {
    testAofDir dir;
    ASSERT_EQ(startTestAofDir(&dir), C_OK);
    long long old_second_off = server.second_replid_offset;

    const char incr1_name[] = "appendonly.aof.1.incr.aof";
    const char cmd[] = "*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$1\r\nv\r\n";
    size_t cmd_len = sizeof(cmd) - 1;
    char incr1_path[256];
    snprintf(incr1_path, sizeof(incr1_path), "%s/%s", dir.path, incr1_name);
    ASSERT_EQ(writeAllToFile(incr1_path, cmd, cmd_len), 0);

    aofManifest *am = aofManifestCreate();
    listAddNodeTail(am->incr_aof_list,
                    makeTestAofInfo(incr1_name, 1, AOF_FILE_TYPE_INCR, 1, 1, TEST_MANIFEST_REPLID_1, 0, 0));
    am->curr_incr_file_seq = 1;
    server.aof_manifest = am;

    const uint64_t expected_crc = 0x123456789abcdef0ULL;
    server.aof_integrity_check = 1;
    server.aof_running_checksum = expected_crc;
    server.aof_replication_alignment = 1;
    server.replication_allowed = 1;
    server.primary_repl_offset = (long long)cmd_len;
    server.second_replid_offset = (long long)cmd_len + 1;
    memcpy(server.replid, TEST_MANIFEST_REPLID_2, CONFIG_RUN_ID_SIZE + 1);

    /* 1. Non-empty INCR #1: preserves INCR #1's has_repl/repl-id, creates INCR #2
     * stamped with TEST_MANIFEST_REPLID_2, and preserves aof_running_checksum. */
    aofOpenIfNeededOnServerStart();
    EXPECT_TRUE(aofReplAlignmentActive());
    EXPECT_EQ(server.aof_running_checksum, expected_crc);
    ASSERT_EQ(listLength(server.aof_manifest->incr_aof_list), 2UL);

    aofInfo *first_ai = (aofInfo *)listNodeValue(listFirst(server.aof_manifest->incr_aof_list));
    EXPECT_EQ(first_ai->has_repl, 1);
    EXPECT_STREQ(first_ai->repl_id, TEST_MANIFEST_REPLID_1);
    EXPECT_EQ(first_ai->repl_offset, 0LL);

    aofInfo *second_ai = (aofInfo *)listNodeValue(listLast(server.aof_manifest->incr_aof_list));
    EXPECT_EQ(second_ai->integrity, 1);
    EXPECT_EQ(second_ai->repl_aligned, 1);
    EXPECT_EQ(second_ai->has_repl, 1);
    EXPECT_STREQ(second_ai->repl_id, TEST_MANIFEST_REPLID_2);
    EXPECT_EQ(second_ai->repl_offset, (long long)cmd_len);
    EXPECT_EQ(server.aof_last_incr_size, (off_t)0);
    sds second_name = sdsdup(second_ai->file_name);

    /* 2. Simulate an idle restart with 0-byte INCR #2 and a new server.replid:
     * must reuse INCR #2 in place and still preserve aof_running_checksum. */
    close(server.aof_fd);
    server.aof_fd = -1;
    server.aof_repl_alignment_active = false;
    memcpy(server.replid, TEST_MANIFEST_REPLID_1, CONFIG_RUN_ID_SIZE + 1);
    aofOpenIfNeededOnServerStart();
    EXPECT_TRUE(aofReplAlignmentActive());
    EXPECT_EQ(server.aof_running_checksum, expected_crc);
    ASSERT_EQ(listLength(server.aof_manifest->incr_aof_list), 2UL);

    aofInfo *reused_ai = (aofInfo *)listNodeValue(listLast(server.aof_manifest->incr_aof_list));
    EXPECT_STREQ(reused_ai->file_name, second_name);
    EXPECT_STREQ(reused_ai->repl_id, TEST_MANIFEST_REPLID_1);
    EXPECT_EQ(reused_ai->repl_offset, (long long)cmd_len);

    aofManifest *reloaded = reloadTestManifest();
    ASSERT_NE(reloaded, (aofManifest *)NULL);
    ASSERT_EQ(listLength(reloaded->incr_aof_list), 2UL);
    aofInfo *disk_last = (aofInfo *)listNodeValue(listLast(reloaded->incr_aof_list));
    EXPECT_STREQ(disk_last->file_name, second_name);
    EXPECT_STREQ(disk_last->repl_id, TEST_MANIFEST_REPLID_1);
    aofManifestFree(reloaded);

    sdsfree(second_name);
    finishTestAofDir(&dir);
    server.aof_replication_alignment = 0;
    server.aof_integrity_check = 0;
    server.aof_running_checksum = 0;
    server.second_replid_offset = old_second_off;
}

/* On server start, aofOpenIfNeededOnServerStart() must NOT enter replication
 * alignment (or stamp a new aligned INCR file) while server.aof_buf is non-empty
 * (e.g. module writes during OnLoad / LOADING_ENDED), and when upgrading
 * integrity 0->1 after a load gap (second_replid_offset == -1) it must strip
 * stale has_repl from the previous non-integrity INCR entry. */
TEST(AofReplAlignmentTest, serverStartStaysSuspendedWithBufferedWritesOrLoadGap) {
    testAofDir dir;
    ASSERT_EQ(startTestAofDir(&dir), C_OK);
    long long old_second_off = server.second_replid_offset;

    const char incr1_name[] = "appendonly.aof.1.incr.aof";
    const char cmd[] = "*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$1\r\nv\r\n";
    size_t cmd_len = sizeof(cmd) - 1;
    char incr1_path[256];
    snprintf(incr1_path, sizeof(incr1_path), "%s/%s", dir.path, incr1_name);
    ASSERT_EQ(writeAllToFile(incr1_path, cmd, cmd_len), 0);

    /* 1. Non-empty server.aof_buf on startup: must not enter alignment, must
     * strip has_repl from last_ai, and must not create an aligned INCR file. */
    aofManifest *am = aofManifestCreate();
    listAddNodeTail(am->incr_aof_list,
                    makeTestAofInfo(incr1_name, 1, AOF_FILE_TYPE_INCR, 0, 1, TEST_MANIFEST_REPLID_1, 0, 0));
    am->curr_incr_file_seq = 1;
    server.aof_manifest = am;

    server.aof_replication_alignment = 1;
    server.replication_allowed = 1;
    server.primary_repl_offset = (long long)cmd_len;
    server.second_replid_offset = (long long)cmd_len + 1;
    memcpy(server.replid, TEST_MANIFEST_REPLID_2, CONFIG_RUN_ID_SIZE + 1);
    server.aof_buf = sdscatlen(server.aof_buf, cmd, cmd_len);

    aofOpenIfNeededOnServerStart();
    EXPECT_FALSE(aofReplAlignmentActive());
    ASSERT_EQ(listLength(server.aof_manifest->incr_aof_list), 1UL);
    aofInfo *after_buf = (aofInfo *)listNodeValue(listLast(server.aof_manifest->incr_aof_list));
    EXPECT_EQ(after_buf->repl_aligned, 1);
    EXPECT_EQ(after_buf->has_repl, 0);
    EXPECT_EQ(after_buf->repl_stream_db, 0);

    close(server.aof_fd);
    server.aof_fd = -1;
    sdsclear(server.aof_buf);
    aofManifestFree(server.aof_manifest);

    /* 2. Integrity 0->1 upgrade with a prior load gap (second_replid_offset == -1):
     * must strip stale has_repl from the non-integrity INCR #1 while creating a
     * fresh, unaligned integrity INCR #2. */
    am = aofManifestCreate();
    listAddNodeTail(am->incr_aof_list,
                    makeTestAofInfo(incr1_name, 1, AOF_FILE_TYPE_INCR, 0, 1, TEST_MANIFEST_REPLID_1, 100, 0));
    am->curr_incr_file_seq = 1;
    server.aof_manifest = am;

    server.aof_integrity_check = 1;
    server.aof_replication_alignment = 1;
    server.primary_repl_offset = 0;
    server.second_replid_offset = -1;
    memcpy(server.replid, TEST_MANIFEST_REPLID_2, CONFIG_RUN_ID_SIZE + 1);

    aofOpenIfNeededOnServerStart();
    EXPECT_FALSE(aofReplAlignmentActive());
    EXPECT_STREQ(aofReplicationAlignmentState(), "suspended");
    ASSERT_EQ(listLength(server.aof_manifest->incr_aof_list), 2UL);

    aofInfo *old_ai = (aofInfo *)listNodeValue(listFirst(server.aof_manifest->incr_aof_list));
    EXPECT_EQ(old_ai->integrity, 0);
    EXPECT_EQ(old_ai->repl_aligned, 1);
    EXPECT_EQ(old_ai->has_repl, 0);

    aofInfo *new_ai = (aofInfo *)listNodeValue(listLast(server.aof_manifest->incr_aof_list));
    EXPECT_EQ(new_ai->integrity, 1);
    EXPECT_EQ(new_ai->repl_aligned, 0);
    EXPECT_EQ(new_ai->has_repl, 0);

    finishTestAofDir(&dir);
    server.aof_replication_alignment = 0;
    server.aof_integrity_check = 0;
    server.second_replid_offset = old_second_off;
}

/* Sample the manifest visible at the synchronous fsync or BIO handoff. */
static unsigned long rotation_incr_count;

static void recordRotationManifest(void) {
    aofManifest *am = reloadTestManifest();
    rotation_incr_count = am ? listLength(am->incr_aof_list) : 0;
    if (am) aofManifestFree(am);
}

static int verifyFsyncBeforeManifestPersist(int fd) {
    recordRotationManifest();
    return __real_fsyncFile(fd);
}

static void recordBioCloseAofJob(int fd, long long offset, int need_reclaim_cache) {
    UNUSED(offset);
    UNUSED(need_reclaim_cache);
    recordRotationManifest();
    close(fd);
}

/* Verify pre-rotation fsync ordering under always vs everysec/no. */
TEST(AofReplAlignmentTest, preRotationFsyncOrdering) {
    testAofDir dir;
    ASSERT_EQ(startTestAofDir(&dir), C_OK);
    int old_fsync = server.aof_fsync;

    /* Under always, sync the old fd before publishing its successor. */
    server.aof_fsync = AOF_FSYNC_ALWAYS;
    ASSERT_EQ(openTestAlignedIncr(), C_OK);
    int fd1 = server.aof_fd;
    const char cmd1[] = "*3\r\n$3\r\nSET\r\n$2\r\nk1\r\n$2\r\nv1\r\n";
    size_t len1 = sizeof(cmd1) - 1;
    server.aof_buf = sdscatlen(server.aof_buf, cmd1, len1);
    server.primary_repl_offset = (long long)len1;
    flushAppendOnlyFile(1);

    rotation_incr_count = 0;
    {
        MockValkey mock;
        EXPECT_CALL(mock, fsyncFile(fd1)).Times(1).WillOnce(Invoke(verifyFsyncBeforeManifestPersist));
        EXPECT_CALL(mock, bioCreateCloseAofJob(_, _, _)).Times(0);
        ASSERT_EQ(openNewIncrAofForAppend("test"), C_OK);
    }
    EXPECT_EQ(rotation_incr_count, 1UL);
    EXPECT_EQ(listLength(server.aof_manifest->incr_aof_list), 2UL);
    EXPECT_NE(server.aof_fd, fd1);

    /* Under everysec/no, hand the old fd to BIO after publishing the manifest. */
    server.aof_fsync = AOF_FSYNC_EVERYSEC;
    server.aof_buf = sdscatlen(server.aof_buf, cmd1, len1);
    server.primary_repl_offset = (long long)(2 * len1);
    flushAppendOnlyFile(1);
    int fd2 = server.aof_fd;

    memcpy(server.replid, TEST_MANIFEST_REPLID_2, CONFIG_RUN_ID_SIZE + 1);
    rotation_incr_count = 0;
    {
        MockValkey mock;
        EXPECT_CALL(mock, fsyncFile(_)).Times(0);
        EXPECT_CALL(mock, bioCreateCloseAofJob(fd2, (long long)(2 * len1), 1))
            .Times(1)
            .WillOnce(Invoke(recordBioCloseAofJob));
        ASSERT_EQ(openNewIncrAofForAppend("test"), C_OK);
    }
    EXPECT_TRUE(aofReplAlignmentActive());
    EXPECT_EQ(rotation_incr_count, 3UL);
    EXPECT_EQ(listLength(server.aof_manifest->incr_aof_list), 3UL);

    server.aof_fsync = AOF_FSYNC_NO;
    int fd3 = server.aof_fd;
    rotation_incr_count = 0;
    {
        MockValkey mock;
        EXPECT_CALL(mock, fsyncFile(_)).Times(0);
        EXPECT_CALL(mock, bioCreateCloseAofJob(fd3, server.primary_repl_offset, 1))
            .Times(1)
            .WillOnce(Invoke(recordBioCloseAofJob));
        ASSERT_EQ(openNewIncrAofForAppend("test"), C_OK);
    }
    EXPECT_EQ(rotation_incr_count, 4UL);
    EXPECT_EQ(listLength(server.aof_manifest->incr_aof_list), 4UL);

    /* A synchronous fsync error leaves the current file in place and suspends alignment. */
    server.aof_fsync = AOF_FSYNC_ALWAYS;
    int fd4 = server.aof_fd;
    {
        MockValkey mock;
        EXPECT_CALL(mock, fsyncFile(fd4)).WillOnce(Invoke(failFsyncWithEio));
        EXPECT_CALL(mock, bioCreateCloseAofJob(_, _, _)).Times(0);
        EXPECT_EQ(openNewIncrAofForAppend("test"), C_ERR);
    }
    EXPECT_EQ(server.aof_fd, fd4);
    EXPECT_EQ(listLength(server.aof_manifest->incr_aof_list), 4UL);
    EXPECT_FALSE(aofReplAlignmentActive());
    EXPECT_TRUE(server.aof_repl_alignment_leave_pending);

    finishTestAofDir(&dir);
    server.aof_replication_alignment = 0;
    server.aof_fsync = old_fsync;
}

static int failFsyncDirWithEio(const char *filename) {
    UNUSED(filename);
    errno = EIO;
    return -1;
}

static void closeBioAofFd(int fd, long long offset, int need_reclaim_cache) {
    UNUSED(offset);
    UNUSED(need_reclaim_cache);
    close(fd);
}

static int reloadLastIncrHasRepl(unsigned long *out_len) {
    aofManifest *reloaded = reloadTestManifest();
    if (!reloaded) return -1;
    unsigned long len = listLength(reloaded->incr_aof_list);
    if (out_len) *out_len = len;
    int has_repl = len ? ((aofInfo *)listNodeValue(listLast(reloaded->incr_aof_list)))->has_repl : -1;
    aofManifestFree(reloaded);
    return has_repl;
}

/* A NULL base simulates a child that exited with an error. */
static int runTestBgRewriteDone(const char *tmpdir, pid_t fake_pid, const char *base) {
    char orig_cwd[512];
    if (!getcwd(orig_cwd, sizeof(orig_cwd))) return -1;
    char tmp_rw[256];
    snprintf(tmp_rw, sizeof(tmp_rw), "%s/temp-rewriteaof-bg-%d.aof", tmpdir, (int)fake_pid);
    if (base && writeAllToFile(tmp_rw, base, strlen(base)) != 0) return -1;
    if (chdir(tmpdir) != 0) return -1;
    server.child_pid = fake_pid;
    server.aof_rewrite_time_start = time(NULL);
    backgroundRewriteDoneHandler(base ? 0 : 1, 0);
    server.child_pid = -1;
    return chdir(orig_cwd);
}

/* A primary promoted after legacy SYNC may have no replication offset yet.
 * Its -1 offset cannot double as a provisional rewrite position. */
TEST(AofReplAlignmentTest, rewriteWithUnknownOffsetDoesNotStartCapture) {
    testAofDir dir;
    ASSERT_EQ(startTestAofDir(&dir), C_OK);
    server.aof_replication_alignment = 1;
    server.aof_manifest = aofManifestCreate();
    server.primary_repl_offset = -1;

    ASSERT_EQ(openNewIncrAofForAppend("background rewrite"), C_OK);
    EXPECT_FALSE(aofReplAlignmentActive());
    EXPECT_STREQ(aofReplicationAlignmentState(), "suspended");
    ASSERT_EQ(listLength(server.aof_manifest->incr_aof_list), 1UL);
    aofInfo *ai = (aofInfo *)listNodeValue(listLast(server.aof_manifest->incr_aof_list));
    EXPECT_EQ(ai->repl_aligned, 0);
    EXPECT_EQ(ai->has_repl, 0);

    finishTestAofDir(&dir);
}

TEST(AofReplAlignmentTest, rewritePublishesOnlyTheSuccessfulForkOffset) {
    testAofDir dir;
    ASSERT_EQ(startTestAofDir(&dir), C_OK);
    server.aof_fsync = AOF_FSYNC_NO;
    server.aof_replication_alignment = 1;
    server.aof_disable_auto_gc = 1;
    server.aof_manifest = aofManifestCreate();
    /* Use distinct offsets for failed fork (50), retry fork (100), and live (114). */
    server.primary_repl_offset = 50;

    /* Start a new history without a backlog: the previous DB must not leak into it. */
    ensureDbCount(2);
    server.replicas_eldb = 1;
    ASSERT_EQ(openNewIncrAofForAppend("background rewrite"), C_OK);
    EXPECT_TRUE(aofReplAlignmentActive());
    EXPECT_STREQ(aofReplicationAlignmentState(), "suspended");
    ASSERT_EQ(listLength(server.aof_manifest->incr_aof_list), 1UL);
    aofInfo *ai = (aofInfo *)listNodeValue(listLast(server.aof_manifest->incr_aof_list));
    EXPECT_EQ(ai->repl_aligned, 1);
    EXPECT_EQ(ai->repl_stream_db, 0);
    EXPECT_EQ(reloadLastIncrHasRepl(NULL), 0);

    /* A failed rewrite must abandon capture without publishing the offset. */
    ASSERT_EQ(runTestBgRewriteDone(dir.path, 99999, NULL), 0);
    EXPECT_FALSE(aofReplAlignmentActive());
    EXPECT_STREQ(aofReplicationAlignmentState(), "suspended");
    EXPECT_EQ(reloadLastIncrHasRepl(NULL), 0);

    /* A retry can replace the unanchored history without fsyncing it. */
    server.primary_repl_offset = 100;
    {
        MockValkey mock;
        EXPECT_CALL(mock, fsyncFile(_)).Times(0);
        EXPECT_CALL(mock, bioCreateCloseAofJob(server.aof_fd, _, _)).WillOnce(Invoke(closeBioAofFd));
        ASSERT_EQ(openNewIncrAofForAppend("background rewrite"), C_OK);
    }
    ASSERT_TRUE(aofReplAlignmentActive());
    sds base = sdscatprintf(sdsempty(), "#REPL:v1;id:%s;offset:100;db:0;\r\n", server.replid);
    server.aof_buf = sdscat(server.aof_buf, "*1\r\n$4\r\nPING\r\n");
    server.primary_repl_offset = 114;
    flushAppendOnlyFile(1);
    EXPECT_EQ(reloadLastIncrHasRepl(NULL), 0);
    ASSERT_EQ(runTestBgRewriteDone(dir.path, 99998, base), 0);
    sdsfree(base);
    EXPECT_STREQ(aofReplicationAlignmentState(), "active");

    aofManifest *reloaded = reloadTestManifest();
    ASSERT_NE(reloaded, (aofManifest *)NULL);
    ASSERT_NE(reloaded->base_aof_info, (aofInfo *)NULL);
    EXPECT_FALSE(reloaded->base_aof_info->has_repl);
    ASSERT_EQ(listLength(reloaded->incr_aof_list), 1UL);
    ai = (aofInfo *)listNodeValue(listLast(reloaded->incr_aof_list));
    EXPECT_TRUE(ai->has_repl);
    EXPECT_STREQ(ai->repl_id, server.replid);
    EXPECT_EQ(ai->repl_offset, 100LL);
    rdbSaveInfo rsi = RDB_SAVE_INFO_INIT;
    EXPECT_EQ(loadAppendOnlyFiles(reloaded, &rsi), AOF_OK);
    EXPECT_EQ(rsi.repl_offset, 114LL);
    aofManifestFree(reloaded);

    finishTestAofDir(&dir);
}

TEST(AofReplAlignmentTest, stickyBioFailureSurvivesLaterSuccessfulFsync) {
    testAofDir dir;
    ASSERT_EQ(startTestAofDir(&dir), C_OK);
    server.aof_fsync = AOF_FSYNC_NO;
    ASSERT_EQ(openTestAlignedIncr(), C_OK);
    ASSERT_EQ(reloadLastIncrHasRepl(NULL), 1);

    /* One flush must both consume the masked error and persist the leave. */
    server.aof_bio_fsync_status = C_OK;
    server.aof_bio_fsync_failed = true;
    flushAppendOnlyFile(1);
    EXPECT_FALSE(server.aof_bio_fsync_failed);
    EXPECT_FALSE(aofReplAlignmentActive());
    EXPECT_FALSE(server.aof_repl_alignment_leave_pending);
    unsigned long count = 0;
    EXPECT_EQ(reloadLastIncrHasRepl(&count), 0);
    EXPECT_EQ(count, 1UL);

    /* Stop without an open fd so stopAppendOnly()'s flush cannot mask its reset. */
    close(server.aof_fd);
    server.aof_fd = -1;
    server.aof_state = AOF_WAIT_REWRITE;
    server.aof_bio_fsync_failed = true;
    stopAppendOnly();
    EXPECT_FALSE(server.aof_bio_fsync_failed);
    EXPECT_EQ(server.aof_state, AOF_OFF);
    server.aof_bio_fsync_failed = true;
    server.in_exec = 1;
    ASSERT_EQ(startAppendOnly(), C_OK);
    server.in_exec = 0;
    EXPECT_FALSE(server.aof_bio_fsync_failed);

    finishTestAofDir(&dir);
    server.aof_state = AOF_ON;
}

/* A pre-fork fsync failure invalidates the old history, but a rewrite
 * can start capturing a new one without advertising it yet. */
TEST(AofReplAlignmentTest, knownBioFailureStartsProvisionalCapture) {
    testAofDir dir;
    ASSERT_EQ(startTestAofDir(&dir), C_OK);
    ASSERT_EQ(openTestAlignedIncr(), C_OK);
    memcpy(server.replid2, TEST_MANIFEST_REPLID_2, CONFIG_RUN_ID_SIZE + 1);
    server.second_replid_offset = 42;
    server.aof_bio_fsync_status = C_ERR;

    {
        MockValkey mock;
        EXPECT_CALL(mock, bioCreateCloseAofJob(server.aof_fd, _, _)).WillOnce(Invoke(closeBioAofFd));
        ASSERT_EQ(openNewIncrAofForAppend("background rewrite"), C_OK);
    }
    EXPECT_TRUE(aofReplAlignmentActive());
    EXPECT_STREQ(aofReplicationAlignmentState(), "suspended");
    EXPECT_FALSE(server.aof_repl_alignment_leave_pending);
    EXPECT_STRNE(server.replid, TEST_MANIFEST_REPLID_1);
    EXPECT_EQ(server.second_replid_offset, -1LL);
    aofManifest *reloaded = reloadTestManifest();
    ASSERT_NE(reloaded, (aofManifest *)NULL);
    ASSERT_EQ(listLength(reloaded->incr_aof_list), 2UL);
    aofInfo *old_incr = (aofInfo *)listNodeValue(listFirst(reloaded->incr_aof_list));
    aofInfo *new_incr = (aofInfo *)listNodeValue(listLast(reloaded->incr_aof_list));
    EXPECT_EQ(old_incr->has_repl, 0);
    EXPECT_EQ(new_incr->repl_aligned, 1);
    EXPECT_EQ(new_incr->has_repl, 0);
    aofManifestFree(reloaded);

    finishTestAofDir(&dir);
}

TEST(AofReplAlignmentTest, stickyBioFailureDuringRewritePreventsPublication) {
    testAofDir dir;
    ASSERT_EQ(startTestAofDir(&dir), C_OK);
    server.aof_fsync = AOF_FSYNC_NO;
    server.aof_replication_alignment = 1;
    server.aof_manifest = aofManifestCreate();
    server.primary_repl_offset = 100;
    ASSERT_EQ(openNewIncrAofForAppend("background rewrite"), C_OK);
    ASSERT_TRUE(aofReplAlignmentActive());
    sds base = sdscatprintf(sdsempty(), "#REPL:v1;id:%s;offset:100;db:0;\r\n", server.replid);

    server.aof_bio_fsync_status = C_OK;
    server.aof_bio_fsync_failed = true;
    ASSERT_EQ(runTestBgRewriteDone(dir.path, 99999, base), 0);
    sdsfree(base);
    EXPECT_EQ(server.aof_lastbgrewrite_status, C_OK);
    ASSERT_NE(server.aof_manifest->base_aof_info, (aofInfo *)NULL);
    EXPECT_FALSE(server.aof_bio_fsync_failed);
    EXPECT_FALSE(aofReplAlignmentActive());
    EXPECT_FALSE(server.aof_repl_alignment_leave_pending);
    EXPECT_STREQ(aofReplicationAlignmentState(), "suspended");
    EXPECT_EQ(reloadLastIncrHasRepl(NULL), 0);

    finishTestAofDir(&dir);
}

/* Pre-rename fsyncFileDir failure in openNewIncrAofForAppend() must roll back
 * cleanly (unlinking the candidate INCR and keeping the old fd/manifest), while
 * post-rename fsyncFileDir failure on an in-place leave under everysec must
 * stay retryable rather than exiting. */
TEST(AofManifestWriteTest, PreRenameFaultRollsBackAndInPlaceLeaveRetries) {
    testAofDir dir;
    ASSERT_EQ(startTestAofDir(&dir), C_OK);
    int old_fsync = server.aof_fsync;
    server.aof_fsync = AOF_FSYNC_EVERYSEC;
    ASSERT_EQ(openTestAlignedIncr(), C_OK);
    ASSERT_TRUE(aofReplAlignmentActive());
    int fd1 = server.aof_fd;
    unsigned long disk_incr_len = 0;

    /* 1. Pre-rename fsyncFileDir EIO in openNewIncrAofForAppend(): rolls back
     * and unlinks candidate INCR #2, leaving INCR #1 active on disk and in memory. */
    {
        MockValkey mock;
        EXPECT_CALL(mock, fsyncFileDir(_)).Times(1).WillOnce(Invoke(failFsyncDirWithEio));
        EXPECT_CALL(mock, bioCreateCloseAofJob(_, _, _)).Times(0);
        EXPECT_EQ(openNewIncrAofForAppend("test"), C_ERR);
    }
    EXPECT_EQ(server.aof_fd, fd1);
    EXPECT_EQ(listLength(server.aof_manifest->incr_aof_list), 1UL);
    char cand_path[256];
    snprintf(cand_path, sizeof(cand_path), "%s/appendonly.aof.2.incr.aof", dir.path);
    EXPECT_EQ(access(cand_path, F_OK), -1);
    EXPECT_EQ(errno, ENOENT);
    EXPECT_EQ(reloadLastIncrHasRepl(&disk_incr_len), 1);
    EXPECT_EQ(disk_incr_len, 1UL);

    /* 2. Post-rename fsyncFileDir EIO during in-place leave under everysec:
     * does NOT exit, marks write status C_ERR, keeps leave_pending = true, and
     * succeeds on retry. */
    aofLeaveReplAlignment();
    ASSERT_TRUE(server.aof_repl_alignment_leave_pending);
    {
        MockValkey mock;
        EXPECT_CALL(mock, fsyncFileDir(_))
            .WillOnce(Invoke(__real_fsyncFileDir))
            .WillOnce(Invoke(failFsyncDirWithEio));
        flushAppendOnlyFile(1);
    }
    EXPECT_TRUE(server.aof_repl_alignment_leave_pending);
    EXPECT_EQ(server.aof_last_write_status, C_ERR);
    EXPECT_EQ(server.aof_last_write_errno, EIO);

    flushAppendOnlyFile(1);
    EXPECT_FALSE(server.aof_repl_alignment_leave_pending);
    EXPECT_EQ(server.aof_last_write_status, C_OK);
    EXPECT_EQ(reloadLastIncrHasRepl(&disk_incr_len), 0);
    EXPECT_EQ(disk_incr_len, 1UL);

    finishTestAofDir(&dir);
    server.aof_replication_alignment = 0;
    server.aof_fsync = old_fsync;
}

TEST(AofReplAlignmentTest, rewriteCompletionClearsFailedPendingLeaveStatus) {
    testAofDir dir;
    ASSERT_EQ(startTestAofDir(&dir), C_OK);
    server.aof_fsync = AOF_FSYNC_NO;
    server.aof_disable_auto_gc = 1;
    ASSERT_EQ(openTestAlignedIncr(), C_OK);
    {
        MockValkey mock;
        EXPECT_CALL(mock, bioCreateCloseAofJob(server.aof_fd, _, _)).WillOnce(Invoke(closeBioAofFd));
        ASSERT_EQ(openNewIncrAofForAppend("background rewrite"), C_OK);
    }
    aofLeaveReplAlignment();
    char missing_dir[] = "/tmp/valkey-nonexistent-leave-rw-XXXXXX";
    server.aof_dirname = missing_dir;
    flushAppendOnlyFile(1);
    ASSERT_TRUE(server.aof_repl_alignment_leave_pending);
    ASSERT_EQ(server.aof_last_write_status, C_ERR);
    ASSERT_NE(server.aof_repl_alignment_last_retry_ms, 0LL);

    server.aof_dirname = dir.path;
    ASSERT_EQ(runTestBgRewriteDone(dir.path, 99999, ""), 0);
    EXPECT_FALSE(server.aof_repl_alignment_leave_pending);
    EXPECT_EQ(server.aof_repl_alignment_last_retry_ms, 0LL);
    EXPECT_EQ(server.aof_last_write_status, C_OK);
    finishTestAofDir(&dir);
}

#define DEATH_TMPDIR_ENV "VALKEY_AOF_DEATH_TMPDIR"
#define DEATH_TMPDIR_PREFIX "/tmp/valkey-aof-"

/* Provides a unique parent-owned temp directory that survives threadsafe
 * death-test re-exec (e.g. under --valgrind). Non-child runs never trust any
 * incoming environment value and always create a fresh mkdtemp() directory. */
static int acquireDeathTestDir(const char *tmpl, char *out, size_t out_cap) {
    if (::testing::internal::InDeathTestChild()) {
        const char *env_dir = getenv(DEATH_TMPDIR_ENV);
        if (env_dir && strncmp(env_dir, DEATH_TMPDIR_PREFIX, sizeof(DEATH_TMPDIR_PREFIX) - 1) == 0 &&
            strlen(env_dir) < out_cap) {
            strcpy(out, env_dir);
            return 0;
        }
        return -1;
    }
    if (strlen(tmpl) >= out_cap) return -1;
    strcpy(out, tmpl);
    if (mkdtemp(out) == NULL) return -1;
    if (setenv(DEATH_TMPDIR_ENV, out, 1) != 0) return -1;
    return 0;
}

/* Verify that aofLoadManifestFromFile() rejects every malformed or
 * contradictory replication-alignment key combination. */
TEST(AofManifestReplDeathTest, RejectsInvalidManifestEntries) {
    char *old_logfile = server.logfile;
    int old_verbosity = server.verbosity;
    int old_integrity = server.aof_integrity_check;
    char empty_logfile[] = "";
    if (!server.logfile) server.logfile = empty_logfile;
    server.verbosity = LL_WARNING;
    server.aof_integrity_check = 0;

    struct InvalidManifestCase {
        const char *content;
        const char *expected_err;
    };

    static const struct InvalidManifestCase invalid_manifests[] = {
        /* Duplicate file key */
        {"file a.incr.aof file b.incr.aof seq 1 type i\n", "Duplicate file key in AOF manifest"},
        /* Duplicate repl-aligned */
        {"file a.incr.aof seq 1 type i repl-aligned 1 repl-aligned 1 repl-stream-db 0\n",
         "Duplicate repl-aligned in AOF manifest"},
        /* Invalid repl-aligned value */
        {"file a.incr.aof seq 1 type i repl-aligned 2 repl-stream-db 0\n",
         "Invalid repl-aligned value in AOF manifest"},
        /* Duplicate repl-id */
        {"file a.incr.aof seq 1 type i repl-aligned 1 repl-id " TEST_MANIFEST_REPLID_1
         " repl-id " TEST_MANIFEST_REPLID_2 " repl-offset 0 repl-stream-db 0\n",
         "Duplicate repl-id in AOF manifest"},
        /* Wrong repl-id length */
        {"file a.incr.aof seq 1 type i repl-aligned 1 repl-id 012345 repl-offset 0 repl-stream-db 0\n",
         "Invalid repl-id in AOF manifest"},
        /* Non-hex char in repl-id */
        {"file a.incr.aof seq 1 type i repl-aligned 1 repl-id zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz repl-offset 0 "
         "repl-stream-db 0\n",
         "Invalid repl-id in AOF manifest"},
        /* Duplicate repl-offset */
        {"file a.incr.aof seq 1 type i repl-aligned 1 repl-id " TEST_MANIFEST_REPLID_1
         " repl-offset 0 repl-offset 1 repl-stream-db 0\n",
         "Duplicate repl-offset in AOF manifest"},
        /* Negative repl-offset */
        {"file a.incr.aof seq 1 type i repl-aligned 1 repl-id " TEST_MANIFEST_REPLID_1
         " repl-offset -1 repl-stream-db 0\n",
         "Invalid repl-offset in AOF manifest"},
        /* Non-numeric repl-offset */
        {"file a.incr.aof seq 1 type i repl-aligned 1 repl-id " TEST_MANIFEST_REPLID_1
         " repl-offset abc repl-stream-db 0\n",
         "Invalid repl-offset in AOF manifest"},
        /* Duplicate repl-stream-db */
        {"file a.incr.aof seq 1 type i repl-aligned 1 repl-stream-db 0 repl-stream-db 1\n",
         "Duplicate repl-stream-db in AOF manifest"},
        /* Negative repl-stream-db */
        {"file a.incr.aof seq 1 type i repl-aligned 1 repl-stream-db -1\n", "Invalid repl-stream-db in AOF manifest"},
        /* Overflow repl-stream-db (> INT_MAX) */
        {"file a.incr.aof seq 1 type i repl-aligned 1 repl-stream-db 2147483648\n",
         "Invalid repl-stream-db in AOF manifest"},
        /* repl-id without repl-offset */
        {"file a.incr.aof seq 1 type i repl-aligned 1 repl-id " TEST_MANIFEST_REPLID_1 " repl-stream-db 0\n",
         "Incomplete replication metadata in AOF manifest"},
        /* repl-offset without repl-id */
        {"file a.incr.aof seq 1 type i repl-aligned 1 repl-offset 10 repl-stream-db 0\n",
         "Incomplete replication metadata in AOF manifest"},
        /* repl-aligned 1 without repl-stream-db */
        {"file a.incr.aof seq 1 type i repl-aligned 1 repl-id " TEST_MANIFEST_REPLID_1 " repl-offset 10\n",
         "Missing repl-stream-db for repl-aligned AOF manifest entry"},
        /* repl-aligned 1 on type b */
        {"file a.base.aof seq 1 type b repl-aligned 1 repl-id " TEST_MANIFEST_REPLID_1
         " repl-offset 10 repl-stream-db 0\n",
         "repl-aligned is not valid on a base AOF manifest entry"},
        /* Neither RESP nor RDB bases use manifest replication metadata. */
        {"file a.base.aof seq 1 type b repl-id " TEST_MANIFEST_REPLID_1 " repl-offset 10 repl-stream-db 0\n",
         "Replication metadata is not valid on a base AOF manifest entry"},
        {"file a.base.rdb seq 1 type b repl-id " TEST_MANIFEST_REPLID_1 " repl-offset 10 repl-stream-db 0\n",
         "Replication metadata is not valid on a base AOF manifest entry"},
        /* has_repl without repl-aligned 1 on type i */
        {"file a.incr.aof seq 1 type i repl-id " TEST_MANIFEST_REPLID_1 " repl-offset 10 repl-stream-db 0\n",
         "Replication metadata requires repl-aligned 1 on INCR AOF manifest entry"},
        /* repl-stream-db without repl-id/repl-offset on type b */
        {"file a.base.aof seq 1 type b repl-stream-db 0\n", "Incomplete replication metadata in AOF manifest"},
        /* RESP base with repl-id and repl-offset missing repl-stream-db */
        {"file a.base.aof seq 1 type b repl-id " TEST_MANIFEST_REPLID_1 " repl-offset 10\n",
         "Incomplete replication metadata in AOF manifest"},
        /* RESP base with repl-offset without repl-id */
        {"file a.base.aof seq 1 type b repl-offset 10 repl-stream-db 0\n",
         "Incomplete replication metadata in AOF manifest"},
    };

    char tmpdir[256];
    ASSERT_EQ(acquireDeathTestDir("/tmp/valkey-aof-invalid-XXXXXX", tmpdir, sizeof(tmpdir)), 0);
    char path[320];
    snprintf(path, sizeof(path), "%s/appendonly.aof.manifest", tmpdir);

    size_t count = sizeof(invalid_manifests) / sizeof(invalid_manifests[0]);
    for (size_t i = 0; i < count; i++) {
        ASSERT_EQ(writeAllToFile(path, invalid_manifests[i].content, strlen(invalid_manifests[i].content)), 0);
        EXPECT_EXIT(
            {
                dup2(STDERR_FILENO, STDOUT_FILENO);
                aofLoadManifestFromFile(path, NULL);
            },
            ::testing::ExitedWithCode(1), invalid_manifests[i].expected_err)
            << "Case " << i << ": " << invalid_manifests[i].content;
    }

    unsetenv(DEATH_TMPDIR_ENV);
    unlink(path);
    rmdir(tmpdir);
    server.logfile = old_logfile;
    server.verbosity = old_verbosity;
    server.aof_integrity_check = old_integrity;
}

/* Post-rename fsyncFileDir failure in openNewIncrAofForAppend() must fail-stop
 * with exit(1) while preserving both INCR #1 and INCR #2 on disk. */
TEST(AofManifestReplDeathTest, PostRenameFsyncDirFailStopOnRotation) {
    setupAofLoadEnv();
    char *old_logfile = server.logfile;
    int old_verbosity = server.verbosity;
    char *old_dirname = server.aof_dirname;
    int old_fsync = server.aof_fsync;
    char empty_logfile[] = "";
    server.logfile = empty_logfile;
    server.verbosity = LL_WARNING;

    char tmpdir[256];
    ASSERT_EQ(acquireDeathTestDir("/tmp/valkey-aof-deathrot-XXXXXX", tmpdir, sizeof(tmpdir)), 0);
    server.aof_dirname = tmpdir;
    server.aof_fsync = AOF_FSYNC_NO;
    ASSERT_EQ(openTestAlignedIncr(), C_OK);
    ASSERT_TRUE(aofReplAlignmentActive());

    EXPECT_EXIT(
        {
            dup2(STDERR_FILENO, STDOUT_FILENO);
            MockValkey mock;
            ::testing::Mock::AllowLeak(&mock);
            EXPECT_CALL(mock, fsyncFileDir(_))
                .WillOnce(Invoke(__real_fsyncFileDir))
                .WillOnce(Invoke(failFsyncDirWithEio));
            openNewIncrAofForAppend("test");
        },
        ::testing::ExitedWithCode(1),
        "Fatal error: failed to fsync AOF directory .* after publishing manifest");

    unsetenv(DEATH_TMPDIR_ENV);
    char p1[320], p2[320];
    snprintf(p1, sizeof(p1), "%s/appendonly.aof.1.incr.aof", tmpdir);
    snprintf(p2, sizeof(p2), "%s/appendonly.aof.2.incr.aof", tmpdir);
    EXPECT_EQ(access(p1, F_OK), 0);
    EXPECT_EQ(access(p2, F_OK), 0);
    unsigned long disk_incr_len = 0;
    EXPECT_EQ(reloadLastIncrHasRepl(&disk_incr_len), 1);
    EXPECT_EQ(disk_incr_len, 2UL);
    close(server.aof_fd);
    server.aof_fd = -1;
    cleanupTestAofManifestDir(tmpdir, server.aof_manifest);
    server.aof_manifest = NULL;
    server.aof_replication_alignment = 0;
    server.aof_dirname = old_dirname;
    server.aof_fsync = old_fsync;
    server.logfile = old_logfile;
    server.verbosity = old_verbosity;
}

/* Post-rename fsyncFileDir failure in backgroundRewriteDoneHandler() must
 * fail-stop with exit(1) while preserving old BASE/INCR and new BASE/INCR on disk. */
TEST(AofManifestReplDeathTest, PostRenameFsyncDirFailStopOnRewrite) {
    setupAofLoadEnv();
    char *old_logfile = server.logfile;
    int old_verbosity = server.verbosity;
    char *old_dirname = server.aof_dirname;
    char empty_logfile[] = "";
    server.logfile = empty_logfile;
    server.verbosity = LL_WARNING;

    char tmpdir[256];
    ASSERT_EQ(acquireDeathTestDir("/tmp/valkey-aof-deathrw-XXXXXX", tmpdir, sizeof(tmpdir)), 0);
    server.aof_dirname = tmpdir;
    server.aof_disable_auto_gc = 1;
    server.aof_rewrite_use_rdb_preamble = 0;
    server.aof_rewrite_integrity = 0;

    char old_base[320], old_incr[320], new_incr[320], new_base[320], tmp_rw[320];
    snprintf(old_base, sizeof(old_base), "%s/appendonly.aof.1.base.aof", tmpdir);
    snprintf(old_incr, sizeof(old_incr), "%s/appendonly.aof.1.incr.aof", tmpdir);
    snprintf(new_incr, sizeof(new_incr), "%s/appendonly.aof.2.incr.aof", tmpdir);
    snprintf(new_base, sizeof(new_base), "%s/appendonly.aof.2.base.aof", tmpdir);
    snprintf(tmp_rw, sizeof(tmp_rw), "%s/temp-rewriteaof-bg-99997.aof", tmpdir);
    ASSERT_EQ(writeAllToFile(old_base, "", 0), 0);
    ASSERT_EQ(writeAllToFile(old_incr, "", 0), 0);
    ASSERT_EQ(writeAllToFile(new_incr, "", 0), 0);

    aofManifest *am2 = aofManifestCreate();
    listAddNodeTail(am2->incr_aof_list,
                    makeTestAofInfo("appendonly.aof.1.incr.aof", 1, AOF_FILE_TYPE_INCR, 0, 0, NULL, 0, 0));
    listAddNodeTail(am2->incr_aof_list,
                    makeTestAofInfo("appendonly.aof.2.incr.aof", 2, AOF_FILE_TYPE_INCR, 0, 0, NULL, 0, 0));
    am2->curr_incr_file_seq = 2;
    am2->base_aof_info = makeTestAofInfo("appendonly.aof.1.base.aof", 1, AOF_FILE_TYPE_BASE, 0, 0, NULL, 0, 0);
    am2->curr_base_file_seq = 1;
    am2->dirty = 1;
    ASSERT_EQ(persistAofManifest(am2), C_OK);
    server.aof_manifest = am2;
    server.aof_fd = open(new_incr, O_WRONLY | O_APPEND);
    ASSERT_NE(server.aof_fd, -1);

    EXPECT_EXIT(
        {
            dup2(STDERR_FILENO, STDOUT_FILENO);
            MockValkey mock;
            ::testing::Mock::AllowLeak(&mock);
            EXPECT_CALL(mock, fsyncFileDir(_))
                .WillOnce(Invoke(__real_fsyncFileDir))
                .WillOnce(Invoke(failFsyncDirWithEio));
            runTestBgRewriteDone(tmpdir, 99997, "");
        },
        ::testing::ExitedWithCode(1),
        "Fatal error: failed to fsync AOF directory .* after publishing manifest");

    unsetenv(DEATH_TMPDIR_ENV);
    close(server.aof_fd);
    server.aof_fd = -1;
    EXPECT_EQ(access(old_base, F_OK), 0);
    EXPECT_EQ(access(old_incr, F_OK), 0);
    EXPECT_EQ(access(new_incr, F_OK), 0);
    EXPECT_EQ(access(new_base, F_OK), 0);
    aofManifest *reloaded = reloadTestManifest();
    ASSERT_NE(reloaded, (aofManifest *)NULL);
    ASSERT_NE(reloaded->base_aof_info, (aofInfo *)NULL);
    EXPECT_STREQ(reloaded->base_aof_info->file_name, "appendonly.aof.2.base.aof");
    EXPECT_EQ(listLength(reloaded->incr_aof_list), 1UL);
    EXPECT_EQ(listLength(reloaded->history_aof_list), 2UL);
    aofManifestFree(reloaded);
    cleanupTestAofManifestDir(tmpdir, server.aof_manifest);
    server.aof_manifest = NULL;
    server.aof_disable_auto_gc = 0;
    server.aof_dirname = old_dirname;
    server.logfile = old_logfile;
    server.verbosity = old_verbosity;
}
