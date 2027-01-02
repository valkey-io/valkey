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
#include "bio.h"
#include "functions.h"
#include "scripting_engine.h"
#include "server.h"
#include "zmalloc.h"

void createSharedObjects(void);
void initServerConfig(void);
void moduleInitModulesSystem(void);
typedef struct aofReplTracker aofReplTracker;
int loadSingleAppendOnlyFile(char *filename, aof_file_type type, int integrity, int last_file, aofReplTracker *repl);
int rewriteAppendOnlyFileRio(rio *aof);
aofManifest *aofManifestCreate(void);
sds getAofManifestFileName(void);
int openNewIncrAofForAppend(void);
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

using ::testing::Return;

class AofFsyncOffsetTest : public ::testing::Test {
  protected:
    MockValkey mock;

    void SetUp() override {
        memset(&server, 0, sizeof(valkeyServer));
        server.verbosity = LL_NOTHING;
        server.aof_state = AOF_ON;
        server.aof_fsync = AOF_FSYNC_EVERYSEC;
        server.aof_buf = sdsempty();
        server.aof_retry_buf = sdsempty();
        server.aof_fd = -1;
        server.aof_last_write_status = C_OK;
        server.aof_bio_fsync_status = C_OK;
        server.aof_last_incr_size = 200;
        server.aof_last_incr_fsync_offset = 200;
        server.aof_last_fsync = 1000;
        server.mstime = 1500;
        server.primary_repl_offset = 200;
        server.fsynced_reploff = 100;
        server.fsynced_reploff_pending = 100;
    }

    void TearDown() override {
        if (server.aof_buf != NULL) {
            sdsfree(server.aof_buf);
            server.aof_buf = NULL;
        }
        if (server.aof_retry_buf != NULL) {
            sdsfree(server.aof_retry_buf);
            server.aof_retry_buf = NULL;
        }
    }
};

TEST_F(AofFsyncOffsetTest, DoesNotAdvanceAfterBioFsyncError) {
    server.aof_bio_fsync_status = C_ERR;
    server.aof_bio_fsync_errno = EIO;

    EXPECT_CALL(mock, bioPendingJobsOfType(BIO_AOF_FSYNC)).WillRepeatedly(Return(0UL));
    EXPECT_CALL(mock, bioPendingJobsOfType(BIO_CLOSE_AOF)).WillRepeatedly(Return(0UL));

    flushAppendOnlyFile(0);

    EXPECT_EQ(server.fsynced_reploff_pending, 100);
    EXPECT_EQ(server.fsynced_reploff, 100);
}

TEST_F(AofFsyncOffsetTest, DoesNotAdvanceWhileBioFsyncInProgress) {
    server.aof_bio_fsync_status = C_OK;

    EXPECT_CALL(mock, bioPendingJobsOfType(BIO_AOF_FSYNC)).WillRepeatedly(Return(1UL));
    EXPECT_CALL(mock, bioPendingJobsOfType(BIO_CLOSE_AOF)).WillRepeatedly(Return(0UL));

    flushAppendOnlyFile(0);

    EXPECT_EQ(server.fsynced_reploff_pending, 100);
}

TEST_F(AofFsyncOffsetTest, DoesNotAdvanceDuringRotationBioCloseAof) {
    server.aof_last_incr_size = 0;
    server.aof_last_incr_fsync_offset = 0;
    server.aof_bio_fsync_status = C_OK;

    EXPECT_CALL(mock, bioPendingJobsOfType(BIO_AOF_FSYNC)).WillRepeatedly(Return(0UL));
    EXPECT_CALL(mock, bioPendingJobsOfType(BIO_CLOSE_AOF)).WillRepeatedly(Return(1UL));

    flushAppendOnlyFile(0);

    EXPECT_EQ(server.fsynced_reploff_pending, 100);
}

TEST_F(AofFsyncOffsetTest, DoesNotAdvanceBeforeEverysecFsyncRequested) {
    server.aof_last_incr_fsync_offset = 100;
    server.aof_last_incr_size = 200;
    server.mstime = 1200;

    EXPECT_CALL(mock, bioPendingJobsOfType(BIO_AOF_FSYNC)).WillRepeatedly(Return(0UL));
    EXPECT_CALL(mock, bioPendingJobsOfType(BIO_CLOSE_AOF)).WillRepeatedly(Return(0UL));

    flushAppendOnlyFile(0);

    EXPECT_EQ(server.fsynced_reploff_pending, 100);
}

TEST_F(AofFsyncOffsetTest, DoesNotAdvanceAfterWriteError) {
    server.aof_last_write_status = C_ERR;

    EXPECT_CALL(mock, bioPendingJobsOfType(BIO_AOF_FSYNC)).WillRepeatedly(Return(0UL));
    EXPECT_CALL(mock, bioPendingJobsOfType(BIO_CLOSE_AOF)).WillRepeatedly(Return(0UL));

    flushAppendOnlyFile(0);

    EXPECT_EQ(server.fsynced_reploff_pending, 100);
}

TEST_F(AofFsyncOffsetTest, AdvancesForNoAofOffsetWhenHealthy) {
    server.aof_bio_fsync_status = C_OK;
    server.fsynced_reploff_pending = 200;
    server.primary_repl_offset = 250;

    EXPECT_CALL(mock, bioPendingJobsOfType(BIO_AOF_FSYNC)).WillRepeatedly(Return(0UL));
    EXPECT_CALL(mock, bioPendingJobsOfType(BIO_CLOSE_AOF)).WillRepeatedly(Return(0UL));

    flushAppendOnlyFile(0);
    EXPECT_EQ(server.fsynced_reploff_pending, 250);
}

TEST_F(AofFsyncOffsetTest, DoesNotAdvanceWhenAppendfsyncNo) {
    server.aof_fsync = AOF_FSYNC_NO;

    EXPECT_CALL(mock, bioPendingJobsOfType(BIO_AOF_FSYNC)).WillRepeatedly(Return(0UL));
    EXPECT_CALL(mock, bioPendingJobsOfType(BIO_CLOSE_AOF)).WillRepeatedly(Return(0UL));

    flushAppendOnlyFile(0);

    EXPECT_EQ(server.fsynced_reploff_pending, 100);
}

static int g_gated_fd = -1;
static int g_gated_fsync_calls = 0;
static int g_entered_pipe[2] = {-1, -1};
static int g_release_pipe[2] = {-1, -1};

static void closePipeFd(int *fd) {
    if (*fd != -1) {
        close(*fd);
        *fd = -1;
    }
}

static void cleanupBioFsyncGate(void) {
    closePipeFd(&g_release_pipe[1]);
    if (g_gated_fd != -1) {
        bioDrainWorker(BIO_CLOSE_AOF);
        g_gated_fd = -1;
    }
    closePipeFd(&g_release_pipe[0]);
    closePipeFd(&g_entered_pipe[0]);
    closePipeFd(&g_entered_pipe[1]);
}

static int gatedEioAofFsync(int fd) {
    g_gated_fsync_calls++;
    if (fd == g_gated_fd) {
        char b = 1;
        ssize_t n;
        do {
            n = write(g_entered_pipe[1], &b, 1);
        } while (n == -1 && errno == EINTR);
        do {
            n = read(g_release_pipe[0], &b, 1);
        } while (n == -1 && errno == EINTR);
        errno = EIO;
        return -1;
    }
    return valkey_fsync(fd);
}

class AofBioRecoveryTest : public ::testing::Test {
  protected:
    char tmpdir[128];
    char orig_cwd[PATH_MAX];
    bool has_tmpdir = false;
    bool chdir_ok = false;

    static void SetUpTestSuite() {
        memset(&server, 0, sizeof(valkeyServer));
        server.verbosity = LL_NOTHING;
        bioInit();
    }

    static void TearDownTestSuite() {
        bioDrainWorker(BIO_AOF_FSYNC);
        bioDrainWorker(BIO_CLOSE_AOF);
        bioDrainWorker(BIO_CLOSE_FILE);
        bioKillThreads();
    }

    int open_fds[8];
    int num_open_fds = 0;

    int trackFd(int fd) {
        if (fd >= 0 && num_open_fds < 8) {
            open_fds[num_open_fds++] = fd;
        }
        return fd;
    }

    int releaseTrackedFd(int fd) {
        for (int i = 0; i < num_open_fds; i++) {
            if (open_fds[i] == fd) {
                open_fds[i] = open_fds[--num_open_fds];
                break;
            }
        }
        return fd;
    }

    void SetUp() override {
        num_open_fds = 0;
        orig_cwd[0] = 0;
        ASSERT_NE(getcwd(orig_cwd, sizeof(orig_cwd)), nullptr);
        snprintf(tmpdir, sizeof(tmpdir), "/tmp/valkey_aof_unit_XXXXXX");
        ASSERT_NE(mkdtemp(tmpdir), nullptr);
        has_tmpdir = true;
        ASSERT_EQ(chdir(tmpdir), 0);
        chdir_ok = true;

        server.verbosity = LL_NOTHING;
        server.logfile = (char *)"";
        server.aof_state = AOF_ON;
        server.aof_fsync = AOF_FSYNC_EVERYSEC;
        server.aof_use_rdb_preamble = 1;
        server.aof_rewrite_use_rdb_preamble = 1;
        server.aof_dirname = sdsnew("appendonlydir");
        server.aof_filename = sdsnew("appendonly.aof");
        server.aof_buf = sdsempty();
        server.aof_retry_buf = sdsempty();
        server.aof_fd = -1;
        server.aof_pipe[0] = -1;
        server.aof_pipe[1] = -1;
        server.bio_aof_offload_enabled = 0;
        server.aof_bio_flush_state = AOF_BIO_FLUSH_IDLE;
        server.aof_bio_flush_errno = 0;
        server.aof_bio_flush_size = 0;
        server.aof_bio_flush_buf_alloc = 0;
        server.aof_bio_flush_timed_out = 0;
        server.aof_last_write_status = C_OK;
        server.aof_last_write_errno = 0;
        server.aof_bio_fsync_status = C_OK;
        server.aof_bio_fsync_errno = 0;
        server.aof_fd_gen = 0;
        server.aof_bio_fsync_error_gen = 0;
        server.aof_rewrite_base_fd_gen = 0;
        server.aof_committed_base_fd_gen = 0;
        server.aof_last_incr_size = 0;
        server.aof_last_incr_fsync_offset = 0;
        server.aof_current_size = 0;
        server.aof_rewrite_base_size = 0;
        server.aof_lastbgrewrite_status = C_OK;
        server.stat_aofrw_consecutive_failures = 0;
        aofRewriteLimited();
        server.aof_rewrite_scheduled = 0;
        server.child_type = CHILD_TYPE_NONE;
        server.child_pid = -1;
        server.aof_last_fsync = 1000;
        server.mstime = 1500;
        server.primary_repl_offset = 200;
        server.fsynced_reploff = 100;
        server.fsynced_reploff_pending = 100;
    }

    void TearDown() override {
        cleanupBioFsyncGate();
        server.stat_aofrw_consecutive_failures = 0;
        aofRewriteLimited();
        bioDrainWorker(BIO_AOF_FSYNC);
        bioDrainWorker(BIO_CLOSE_AOF);
        bioDrainWorker(BIO_CLOSE_FILE);
        for (int i = 0; i < num_open_fds; i++) {
            close(open_fds[i]);
        }
        num_open_fds = 0;
        server.bio_aof_offload_enabled = 0;
        server.aof_pipe[0] = -1;
        server.aof_pipe[1] = -1;
        server.aof_bio_flush_state = AOF_BIO_FLUSH_IDLE;
        server.aof_bio_flush_errno = 0;
        server.aof_bio_flush_size = 0;
        server.aof_bio_flush_buf_alloc = 0;
        server.aof_bio_flush_timed_out = 0;
        if (server.aof_fd != -1) {
            close(server.aof_fd);
            server.aof_fd = -1;
        }
        if (server.aof_manifest != NULL) {
            aofManifestFree(server.aof_manifest);
            server.aof_manifest = NULL;
        }
        if (server.aof_buf != NULL) {
            sdsfree(server.aof_buf);
            server.aof_buf = NULL;
        }
        if (server.aof_retry_buf != NULL) {
            sdsfree(server.aof_retry_buf);
            server.aof_retry_buf = NULL;
        }
        if (server.aof_dirname != NULL) {
            sdsfree(server.aof_dirname);
            server.aof_dirname = NULL;
        }
        if (server.aof_filename != NULL) {
            sdsfree(server.aof_filename);
            server.aof_filename = NULL;
        }
        if (chdir_ok) {
            ASSERT_EQ(chdir(orig_cwd), 0);
        }
        if (has_tmpdir) {
            char cmd[256];
            snprintf(cmd, sizeof(cmd), "rm -rf %s", tmpdir);
            int rc = system(cmd);
            (void)rc;
        }
    }

    int createTempFile(const char *name) {
        int fd = open(name, O_RDWR | O_CREAT | O_TRUNC, 0644);
        if (fd == -1) return -1;
        const char data[] = "*1\r\n$4\r\nPING\r\n";
        size_t remaining = sizeof(data) - 1;
        const char *p = data;
        while (remaining > 0) {
            ssize_t n = write(fd, p, remaining);
            if (n < 0) {
                if (errno == EINTR) continue;
                close(fd);
                return -1;
            }
            if (n == 0) {
                close(fd);
                return -1;
            }
            p += n;
            remaining -= (size_t)n;
        }
        return fd;
    }

    void initAofDirAndOpen() {
        ASSERT_EQ(mkdir("appendonlydir", 0755), 0);
        int bfd = trackFd(createTempFile("appendonlydir/appendonly.aof.1.base.rdb"));
        ASSERT_GE(bfd, 0);
        close(releaseTrackedFd(bfd));
        int ifd = trackFd(createTempFile("appendonlydir/appendonly.aof.1.incr.aof"));
        ASSERT_GE(ifd, 0);
        close(releaseTrackedFd(ifd));
        int mfd = trackFd(open("appendonlydir/appendonly.aof.manifest", O_WRONLY | O_CREAT | O_TRUNC, 0644));
        ASSERT_GE(mfd, 0);
        const char manifest[] =
            "file appendonly.aof.1.base.rdb seq 1 type b\n"
            "file appendonly.aof.1.incr.aof seq 1 type i\n";
        ASSERT_EQ(write(mfd, manifest, sizeof(manifest) - 1), (ssize_t)(sizeof(manifest) - 1));
        close(releaseTrackedFd(mfd));
        aofLoadManifestFromDisk();
        aofOpenIfNeededOnServerStart();
        ASSERT_GE(server.aof_fd, 0);
    }

    void createRewriteBaseTempFile(pid_t pid) {
        char tmpbase[128];
        snprintf(tmpbase, sizeof(tmpbase), "temp-rewriteaof-bg-%d.aof", (int)pid);
        int bfd = trackFd(createTempFile(tmpbase));
        ASSERT_GE(bfd, 0);
        ASSERT_EQ(fsync(bfd), 0);
        close(releaseTrackedFd(bfd));
    }
};

TEST_F(AofBioRecoveryTest, BioCloseAofDoesNotClearErrorOrAdvanceOffset) {
    int fd = createTempFile("old_failed.incr.aof");
    ASSERT_GE(fd, 0);

    server.aof_bio_fsync_status = C_ERR;
    server.aof_bio_fsync_errno = EIO;
    server.aof_last_incr_size = 0;
    server.aof_last_incr_fsync_offset = 0;
    server.fsynced_reploff = 100;
    server.fsynced_reploff_pending = 100;
    server.primary_repl_offset = 200;

    bioCreateCloseAofJob(fd, 200, 0);
    bioDrainWorker(BIO_CLOSE_AOF);

    EXPECT_EQ(fcntl(fd, F_GETFD), -1);
    EXPECT_EQ(errno, EBADF);
    EXPECT_EQ(server.aof_bio_fsync_status, C_ERR);
    EXPECT_EQ(server.fsynced_reploff_pending, 100);

    flushAppendOnlyFile(0);
    EXPECT_EQ(server.fsynced_reploff_pending, 100);
}

TEST_F(AofBioRecoveryTest, BioAofFsyncDoesNotClearErrorOrAdvanceOffset) {
    int fd = createTempFile("newer_incr.aof");
    ASSERT_GE(fd, 0);
    server.aof_fd = fd;

    server.aof_bio_fsync_status = C_ERR;
    server.aof_bio_fsync_errno = EIO;
    server.fsynced_reploff = 100;
    server.fsynced_reploff_pending = 100;
    server.primary_repl_offset = 250;

    bioCreateFsyncJob(fd, 250, 0);
    bioDrainWorker(BIO_AOF_FSYNC);

    EXPECT_EQ(server.aof_bio_fsync_status, C_ERR);
    EXPECT_EQ(server.fsynced_reploff_pending, 100);
}

TEST_F(AofBioRecoveryTest, FailedRewritePreservesErrorAndDurablePrefix) {
    initAofDirAndOpen();

    server.aof_bio_fsync_status = C_ERR;
    server.aof_bio_fsync_errno = EIO;
    server.aof_bio_fsync_error_gen = server.aof_fd_gen;
    server.fsynced_reploff = 100;
    server.fsynced_reploff_pending = 100;
    server.primary_repl_offset = 200;

    ASSERT_EQ(openNewIncrAofForAppend(), C_OK);
    bioDrainWorker(BIO_CLOSE_AOF);

    /* Child rewrite exits with failure; latched C_ERR and durable prefix must remain intact. */
    server.child_pid = 42424;
    backgroundRewriteDoneHandler(1, 0);

    EXPECT_EQ(server.aof_lastbgrewrite_status, C_ERR);
    EXPECT_EQ(server.aof_bio_fsync_status, C_ERR);
    EXPECT_EQ(server.fsynced_reploff_pending, 100);
    EXPECT_EQ(server.fsynced_reploff, 100);

    flushAppendOnlyFile(0);
    EXPECT_EQ(server.fsynced_reploff_pending, 100);
}

TEST_F(AofBioRecoveryTest, CoveringRewriteClearsErrorAndAdvancesWhenIncrEmpty) {
    initAofDirAndOpen();

    server.aof_bio_fsync_status = C_ERR;
    server.aof_bio_fsync_errno = EIO;
    server.aof_bio_fsync_error_gen = server.aof_fd_gen;
    server.fsynced_reploff = 100;
    server.fsynced_reploff_pending = 100;
    server.primary_repl_offset = 200;

    /* Rotate and drain BIO_CLOSE_AOF before rewrite commits: C_ERR must remain latched. */
    ASSERT_EQ(openNewIncrAofForAppend(), C_OK);
    bioDrainWorker(BIO_CLOSE_AOF);
    EXPECT_EQ(server.aof_bio_fsync_status, C_ERR);
    EXPECT_EQ(server.fsynced_reploff_pending, 100);

    /* Commit a real replacement base file and manifest. */
    server.child_pid = 42425;
    createRewriteBaseTempFile(server.child_pid);

    backgroundRewriteDoneHandler(0, 0);

    EXPECT_EQ(server.aof_lastbgrewrite_status, C_OK);
    EXPECT_EQ(server.aof_bio_fsync_status, C_OK);

    flushAppendOnlyFile(0);
    EXPECT_EQ(server.fsynced_reploff_pending, 200);
}

TEST_F(AofBioRecoveryTest, CoveringRewriteRequiresDeltaFsyncBeforeAdvancingNewIncr) {
    initAofDirAndOpen();

    server.aof_bio_fsync_status = C_ERR;
    server.aof_bio_fsync_errno = EIO;
    server.aof_bio_fsync_error_gen = server.aof_fd_gen;
    server.fsynced_reploff = 100;
    server.fsynced_reploff_pending = 100;
    server.primary_repl_offset = 200;

    ASSERT_EQ(openNewIncrAofForAppend(), C_OK);
    bioDrainWorker(BIO_CLOSE_AOF);
    EXPECT_EQ(server.aof_bio_fsync_status, C_ERR);
    EXPECT_EQ(server.fsynced_reploff_pending, 100);

    server.child_pid = 42426;
    createRewriteBaseTempFile(server.child_pid);

    /* Simulate writes appended to the new incremental file during rewrite whose
     * BIO_AOF_FSYNC skipped fsync while C_ERR was latched. */
    server.aof_last_incr_size = 64;
    server.aof_last_incr_fsync_offset = 64;
    server.primary_repl_offset = 260;

    backgroundRewriteDoneHandler(0, 0);

    EXPECT_EQ(server.aof_lastbgrewrite_status, C_OK);
    EXPECT_EQ(server.aof_bio_fsync_status, C_OK);
    EXPECT_EQ(server.aof_last_incr_fsync_offset, 0);

    /* Empty-buffer flush must NOT jump to 260 until the new incremental delta is fsynced. */
    flushAppendOnlyFile(0);
    EXPECT_EQ(server.fsynced_reploff_pending, 100);

    /* Once a real BIO_AOF_FSYNC on the new incremental fd succeeds, offset 260 is published. */
    bioCreateFsyncJob(server.aof_fd, 260, 0);
    bioDrainWorker(BIO_AOF_FSYNC);
    server.aof_last_incr_fsync_offset = server.aof_last_incr_size;
    EXPECT_EQ(server.fsynced_reploff_pending, 260);

    /* Subsequent NO_AOF / ping-only offset bump advances cleanly. */
    server.primary_repl_offset = 290;
    flushAppendOnlyFile(0);
    EXPECT_EQ(server.fsynced_reploff_pending, 290);
}

TEST_F(AofBioRecoveryTest, RewriteDoesNotClearErrorOnNewIncrGen) {
    initAofDirAndOpen();

    ASSERT_EQ(openNewIncrAofForAppend(), C_OK);
    bioDrainWorker(BIO_CLOSE_AOF);

    /* Simulate a BIO fsync error that occurred on the post-rotation incremental fd. */
    server.aof_bio_fsync_status = C_ERR;
    server.aof_bio_fsync_errno = EIO;
    server.aof_bio_fsync_error_gen = server.aof_rewrite_base_fd_gen;
    server.fsynced_reploff = 100;
    server.fsynced_reploff_pending = 100;
    server.primary_repl_offset = 260;

    server.child_pid = 42427;
    createRewriteBaseTempFile(server.child_pid);

    backgroundRewriteDoneHandler(0, 0);

    EXPECT_EQ(server.aof_lastbgrewrite_status, C_OK);
    EXPECT_EQ(server.aof_bio_fsync_status, C_ERR);
    EXPECT_EQ(server.aof_bio_fsync_error_gen, server.aof_rewrite_base_fd_gen);
    EXPECT_EQ(server.fsynced_reploff_pending, 100);

    aofClearCoveredFsyncError();
    flushAppendOnlyFile(0);
    EXPECT_EQ(writeCommandsDeniedByDiskError(), DISK_ERROR_TYPE_AOF);
    EXPECT_EQ(server.aof_bio_fsync_status, C_ERR);
    EXPECT_EQ(server.aof_bio_fsync_error_gen, server.aof_rewrite_base_fd_gen);
    EXPECT_EQ(server.fsynced_reploff_pending, 100);
}

TEST_F(AofBioRecoveryTest, BackgroundRewriteDoneDoesNotBlockAndClearsLateRetiredCloseError) {
    initAofDirAndOpen();

    server.aof_state = AOF_ON;
    server.aof_bio_fsync_status = C_OK;
    server.primary_repl_offset = 200;
    server.fsynced_reploff = 100;
    server.fsynced_reploff_pending = 100;

    ASSERT_EQ(pipe(g_entered_pipe), 0);
    ASSERT_EQ(pipe(g_release_pipe), 0);

    server.child_pid = 42428;
    createRewriteBaseTempFile(server.child_pid);

    {
        MockValkey mock;
        EXPECT_CALL(mock, aofFsync(::testing::_)).WillRepeatedly(::testing::Invoke(gatedEioAofFsync));

        char b = 0;
        ssize_t n;
        g_gated_fd = server.aof_fd;
        if (openNewIncrAofForAppend() != C_OK) {
            ADD_FAILURE() << "openNewIncrAofForAppend failed";
            goto cleanup_gate;
        }

        do {
            n = read(g_entered_pipe[0], &b, 1);
        } while (n == -1 && errno == EINTR);
        if (n != 1) {
            ADD_FAILURE() << "failed waiting for gated aofFsync";
            goto cleanup_gate;
        }

        backgroundRewriteDoneHandler(0, 0);

        EXPECT_EQ(bioPendingJobsOfType(BIO_CLOSE_AOF), 1UL);
        EXPECT_EQ(server.aof_lastbgrewrite_status, C_OK);
        EXPECT_EQ(server.aof_committed_base_fd_gen, server.aof_rewrite_base_fd_gen);
        EXPECT_EQ(server.aof_bio_fsync_status, C_OK);

        server.aof_last_incr_size = 64;
        server.aof_last_incr_fsync_offset = 64;
        server.primary_repl_offset = 260;
        flushAppendOnlyFile(0);
        EXPECT_EQ(server.fsynced_reploff_pending, 100);

        b = 1;
        do {
            n = write(g_release_pipe[1], &b, 1);
        } while (n == -1 && errno == EINTR);
        EXPECT_EQ(n, 1);
        bioDrainWorker(BIO_CLOSE_AOF);

        EXPECT_EQ(server.aof_bio_fsync_status, C_ERR);
        EXPECT_EQ(server.aof_bio_fsync_error_gen, 1ULL);
    cleanup_gate:
        cleanupBioFsyncGate();
    }

    if (HasFailure()) return;

    flushAppendOnlyFile(0);
    EXPECT_EQ(server.aof_bio_fsync_status, C_OK);
    EXPECT_EQ(server.aof_bio_fsync_error_gen, 0ULL);
    EXPECT_EQ(server.aof_last_incr_fsync_offset, 0);
    EXPECT_EQ(server.fsynced_reploff_pending, 100);

    bioCreateFsyncJob(server.aof_fd, 260, 0);
    bioDrainWorker(BIO_AOF_FSYNC);
    EXPECT_EQ(server.fsynced_reploff_pending, 260);
}

TEST_F(AofBioRecoveryTest, DeferredClearKeepsErrorWhenSecondRotationRetiresUncoveredIncr) {
    initAofDirAndOpen();

    server.aof_state = AOF_ON;
    server.aof_fsync = AOF_FSYNC_EVERYSEC;
    server.aof_bio_fsync_status = C_OK;
    server.primary_repl_offset = 200;
    server.fsynced_reploff = 100;
    server.fsynced_reploff_pending = 100;

    ASSERT_EQ(pipe(g_entered_pipe), 0);
    ASSERT_EQ(pipe(g_release_pipe), 0);

    server.child_pid = 42431;
    createRewriteBaseTempFile(server.child_pid);

    g_gated_fsync_calls = 0;
    {
        MockValkey mock;
        EXPECT_CALL(mock, aofFsync(::testing::_)).WillRepeatedly(::testing::Invoke(gatedEioAofFsync));

        char b = 0;
        ssize_t n;
        g_gated_fd = server.aof_fd;
        if (openNewIncrAofForAppend() != C_OK) {
            ADD_FAILURE() << "openNewIncrAofForAppend failed";
            goto cleanup_gate;
        }

        do {
            n = read(g_entered_pipe[0], &b, 1);
        } while (n == -1 && errno == EINTR);
        if (n != 1) {
            ADD_FAILURE() << "failed waiting for gated aofFsync";
            goto cleanup_gate;
        }

        /* Writes land in gen 2 before Rewrite 1 commits its base. */
        server.aof_last_incr_size = 64;
        server.aof_last_incr_fsync_offset = 0;
        server.primary_repl_offset = 300;

        backgroundRewriteDoneHandler(0, 0);
        EXPECT_EQ(server.aof_lastbgrewrite_status, C_OK);
        EXPECT_EQ(server.aof_committed_base_fd_gen, 2ULL);
        EXPECT_EQ(bioPendingJobsOfType(BIO_CLOSE_AOF), 1UL);

        /* Rewrite 2 rotates again while the gen 1 close is still pending. */
        if (openNewIncrAofForAppend() != C_OK) {
            ADD_FAILURE() << "openNewIncrAofForAppend failed";
            goto cleanup_gate;
        }
        EXPECT_EQ(server.aof_fd_gen, 3ULL);
        EXPECT_EQ(bioPendingJobsOfType(BIO_CLOSE_AOF), 2UL);

        b = 1;
        do {
            n = write(g_release_pipe[1], &b, 1);
        } while (n == -1 && errno == EINTR);
        EXPECT_EQ(n, 1);
        bioDrainWorker(BIO_CLOSE_AOF);

        /* Gen 1 close latched EIO; the gen 2 close skipped its fsync under C_ERR. */
        EXPECT_EQ(g_gated_fsync_calls, 1);
        EXPECT_EQ(server.aof_bio_fsync_status, C_ERR);
        EXPECT_EQ(server.aof_bio_fsync_error_gen, 1ULL);
        EXPECT_EQ(bioPendingJobsOfType(BIO_CLOSE_AOF), 0UL);
    cleanup_gate:
        cleanupBioFsyncGate();
    }

    if (HasFailure()) return;

    /* The committed base covers gen 1 only, so the latch must survive the deferred clear. */
    flushAppendOnlyFile(0);
    EXPECT_EQ(server.aof_bio_fsync_status, C_ERR);
    EXPECT_EQ(server.aof_bio_fsync_error_gen, 1ULL);
    EXPECT_EQ(server.fsynced_reploff_pending, 100);
    EXPECT_EQ(writeCommandsDeniedByDiskError(), DISK_ERROR_TYPE_AOF);

    /* A failed Rewrite 2 commits nothing, so the latch stays intact. */
    server.child_pid = 42432;
    backgroundRewriteDoneHandler(1, 0);
    flushAppendOnlyFile(0);
    EXPECT_EQ(server.aof_bio_fsync_status, C_ERR);
    EXPECT_EQ(server.fsynced_reploff_pending, 100);

    /* Rewrite 3 commits a base covering the retired gen 2 and recovers. */
    ASSERT_EQ(openNewIncrAofForAppend(), C_OK);
    bioDrainWorker(BIO_CLOSE_AOF);
    server.child_pid = 42433;
    createRewriteBaseTempFile(server.child_pid);
    backgroundRewriteDoneHandler(0, 0);
    EXPECT_EQ(server.aof_lastbgrewrite_status, C_OK);
    EXPECT_EQ(server.aof_committed_base_fd_gen, 4ULL);
    EXPECT_EQ(server.aof_bio_fsync_status, C_OK);
    EXPECT_EQ(writeCommandsDeniedByDiskError(), DISK_ERROR_TYPE_NONE);
    flushAppendOnlyFile(0);
    EXPECT_EQ(server.fsynced_reploff_pending, 300);
}

TEST_F(AofBioRecoveryTest, DeferredClearWaitsForPendingBioCloseAndClearsOnceDrained) {
    initAofDirAndOpen();

    server.aof_state = AOF_ON;
    server.aof_bio_fsync_status = C_ERR;
    server.aof_bio_fsync_errno = EIO;
    server.aof_bio_fsync_error_gen = server.aof_fd_gen;

    ASSERT_EQ(openNewIncrAofForAppend(), C_OK);
    bioDrainWorker(BIO_CLOSE_AOF);

    {
        MockValkey mock;
        EXPECT_CALL(mock, bioPendingJobsOfType(BIO_CLOSE_AOF)).WillRepeatedly(Return(1UL));
        EXPECT_CALL(mock, bioPendingJobsOfType(BIO_AOF_FSYNC)).WillRepeatedly(Return(0UL));

        server.child_pid = 42429;
        createRewriteBaseTempFile(server.child_pid);

        backgroundRewriteDoneHandler(0, 0);

        EXPECT_EQ(server.aof_lastbgrewrite_status, C_OK);
        EXPECT_EQ(server.aof_committed_base_fd_gen, server.aof_rewrite_base_fd_gen);
        EXPECT_EQ(server.aof_bio_fsync_status, C_ERR);
        EXPECT_EQ(writeCommandsDeniedByDiskError(), DISK_ERROR_TYPE_AOF);
    }

    EXPECT_EQ(writeCommandsDeniedByDiskError(), DISK_ERROR_TYPE_NONE);
    EXPECT_EQ(server.aof_bio_fsync_status, C_OK);
}

TEST_F(AofBioRecoveryTest, BackgroundRewriteDoneTransitionsWaitRewriteToOn) {
    initAofDirAndOpen();

    close(server.aof_fd);
    server.aof_fd = -1;
    server.aof_state = AOF_WAIT_REWRITE;
    server.fsynced_reploff = 0;
    server.fsynced_reploff_pending = 200;

    ASSERT_EQ(openNewIncrAofForAppend(), C_OK);

    server.child_pid = 42430;
    createRewriteBaseTempFile(server.child_pid);

    backgroundRewriteDoneHandler(0, 0);

    EXPECT_EQ(server.aof_lastbgrewrite_status, C_OK);
    EXPECT_EQ(server.aof_state, AOF_ON);
    EXPECT_EQ(server.fsynced_reploff, 200);
    EXPECT_EQ(server.aof_bio_fsync_status, C_OK);
    EXPECT_EQ(bioPendingJobsOfType(BIO_CLOSE_AOF), 0UL);
}

TEST_F(AofBioRecoveryTest, AppendfsyncAlwaysDoesNotPublishAcrossPendingOrFailedBioClose) {
    initAofDirAndOpen();

    server.fsynced_reploff = 100;
    server.fsynced_reploff_pending = 100;
    server.primary_repl_offset = 200;

    /* Rotate to a new incremental segment as BGREWRITEAOF does, then drain the
     * real close job so we can deterministically control pending BIO_CLOSE_AOF
     * and subsequent EIO latch states on the new incremental descriptor. */
    ASSERT_EQ(openNewIncrAofForAppend(), C_OK);
    bioDrainWorker(BIO_CLOSE_AOF);

    server.fsynced_reploff = 100;
    server.fsynced_reploff_pending = 100;
    server.aof_fsync = AOF_FSYNC_ALWAYS;

    /* Phase 1: Old BIO_CLOSE_AOF is still pending (status still C_OK).
     * Synchronous AOF_FSYNC_ALWAYS flush on the new incremental segment must NOT
     * advance fsynced_reploff_pending across the unresolved old segment. */
    {
        MockValkey mock;
        EXPECT_CALL(mock, bioPendingJobsOfType(BIO_AOF_FSYNC)).WillRepeatedly(Return(0UL));
        EXPECT_CALL(mock, bioPendingJobsOfType(BIO_CLOSE_AOF)).WillRepeatedly(Return(1UL));

        server.aof_buf = sdscat(server.aof_buf, "*1\r\n$4\r\nPING\r\n");
        server.primary_repl_offset = 250;
        flushAppendOnlyFile(0);

        EXPECT_EQ(server.fsynced_reploff_pending, 100);
        EXPECT_EQ(server.fsynced_reploff, 100);
    }

    /* Phase 2: Old BIO_CLOSE_AOF returns EIO (latching C_ERR) while the
     * replacement base is uncommitted. Subsequent AOF_FSYNC_ALWAYS flushes on
     * the new incremental segment must keep fsynced_reploff_pending at 100. */
    server.aof_bio_fsync_status = C_ERR;
    server.aof_bio_fsync_errno = EIO;
    server.aof_buf = sdscat(server.aof_buf, "*1\r\n$4\r\nPING\r\n");
    server.primary_repl_offset = 300;
    flushAppendOnlyFile(0);
    EXPECT_EQ(server.fsynced_reploff_pending, 100);

    flushAppendOnlyFile(0);
    EXPECT_EQ(server.fsynced_reploff_pending, 100);
}

static int g_eio_fsync_calls = 0;

static int failAofFsyncWithEio(int) {
    g_eio_fsync_calls++;
    errno = EIO;
    return -1;
}

TEST_F(AofBioRecoveryTest, BioAofFsyncEioLatchesGenerationAndSuppressesSubsequentFsyncs) {
    int fd = trackFd(createTempFile("eio_fsync.incr.aof"));
    ASSERT_GE(fd, 0);
    int close_fd = trackFd(dup(fd));
    ASSERT_GE(close_fd, 0);

    server.aof_bio_fsync_status = C_OK;
    server.aof_bio_fsync_errno = 0;
    server.aof_bio_fsync_error_gen = 0;
    server.aof_fd_gen = 7;
    server.fsynced_reploff = 200;
    server.fsynced_reploff_pending = 200;
    g_eio_fsync_calls = 0;

    {
        MockValkey mock;
        EXPECT_CALL(mock, aofFsync(::testing::_)).WillRepeatedly(::testing::Invoke(failAofFsyncWithEio));

        bioCreateFsyncJob(fd, 500, 0);
        bioDrainWorker(BIO_AOF_FSYNC);

        EXPECT_EQ(server.aof_bio_fsync_status, C_ERR);
        EXPECT_EQ(server.aof_bio_fsync_errno, EIO);
        EXPECT_EQ(server.aof_bio_fsync_error_gen, 7ULL);
        EXPECT_EQ(server.fsynced_reploff_pending, 200);
        EXPECT_EQ(g_eio_fsync_calls, 1);

        bioCreateFsyncJob(fd, 600, 0);
        bioCreateCloseAofJob(releaseTrackedFd(close_fd), 650, 0);
        bioDrainWorker(BIO_AOF_FSYNC);
        bioDrainWorker(BIO_CLOSE_AOF);

        EXPECT_EQ(g_eio_fsync_calls, 1);
        EXPECT_EQ(server.aof_bio_fsync_status, C_ERR);
        EXPECT_EQ(server.aof_bio_fsync_error_gen, 7ULL);
        EXPECT_EQ(server.fsynced_reploff_pending, 200);
    }
}

TEST_F(AofBioRecoveryTest, BioCloseAofEioLatchesGenerationAndSuppressesSubsequentFsyncs) {
    int close_fd = trackFd(createTempFile("eio_close.incr.aof"));
    ASSERT_GE(close_fd, 0);
    int next_fd = trackFd(createTempFile("eio_next.incr.aof"));
    ASSERT_GE(next_fd, 0);

    server.aof_bio_fsync_status = C_OK;
    server.aof_bio_fsync_errno = 0;
    server.aof_bio_fsync_error_gen = 0;
    server.aof_fd_gen = 9;
    server.fsynced_reploff = 300;
    server.fsynced_reploff_pending = 300;
    g_eio_fsync_calls = 0;

    {
        MockValkey mock;
        EXPECT_CALL(mock, aofFsync(::testing::_)).WillRepeatedly(::testing::Invoke(failAofFsyncWithEio));

        bioCreateCloseAofJob(releaseTrackedFd(close_fd), 800, 0);
        bioDrainWorker(BIO_CLOSE_AOF);

        EXPECT_EQ(server.aof_bio_fsync_status, C_ERR);
        EXPECT_EQ(server.aof_bio_fsync_errno, EIO);
        EXPECT_EQ(server.aof_bio_fsync_error_gen, 9ULL);
        EXPECT_EQ(server.fsynced_reploff_pending, 300);
        EXPECT_EQ(g_eio_fsync_calls, 1);

        server.aof_fd_gen = 10;
        bioCreateFsyncJob(next_fd, 900, 0);
        bioDrainWorker(BIO_AOF_FSYNC);

        EXPECT_EQ(g_eio_fsync_calls, 1);
        EXPECT_EQ(server.aof_bio_fsync_status, C_ERR);
        EXPECT_EQ(server.aof_bio_fsync_error_gen, 9ULL);
        EXPECT_EQ(server.fsynced_reploff_pending, 300);
    }
}

TEST_F(AofBioRecoveryTest, FsyncErrorRecoverySchedulesRewriteWhenAutoRewriteDisabled) {
    server.aof_state = AOF_ON;
    server.aof_rewrite_perc = 0;
    server.aof_rewrite_scheduled = 0;
    server.aof_fd_gen = 3;
    server.aof_bio_fsync_status = C_ERR;
    server.aof_bio_fsync_errno = EIO;
    server.aof_bio_fsync_error_gen = 3;

    aofScheduleFsyncErrorRecovery();
    EXPECT_EQ(server.aof_rewrite_scheduled, 1);

    server.aof_rewrite_scheduled = 0;
    server.aof_state = AOF_OFF;
    aofScheduleFsyncErrorRecovery();
    EXPECT_EQ(server.aof_rewrite_scheduled, 0);

    server.aof_state = AOF_ON;
    server.aof_bio_fsync_status = C_OK;
    aofScheduleFsyncErrorRecovery();
    EXPECT_EQ(server.aof_rewrite_scheduled, 0);
}

TEST_F(AofBioRecoveryTest, FsyncErrorRecoverySkipsWhenCommittedBaseAwaitsBioClose) {
    server.aof_state = AOF_ON;
    server.aof_rewrite_scheduled = 0;
    server.aof_fd_gen = 4;
    server.aof_committed_base_fd_gen = 4;
    server.aof_bio_fsync_status = C_ERR;
    server.aof_bio_fsync_errno = EIO;
    server.aof_bio_fsync_error_gen = 3;

    {
        MockValkey mock;
        EXPECT_CALL(mock, bioPendingJobsOfType(BIO_CLOSE_AOF)).WillOnce(Return(1UL));
        aofScheduleFsyncErrorRecovery();
    }
    EXPECT_EQ(server.aof_bio_fsync_status, C_ERR);
    EXPECT_EQ(server.aof_rewrite_scheduled, 0);

    {
        MockValkey mock;
        EXPECT_CALL(mock, bioPendingJobsOfType(BIO_CLOSE_AOF)).WillOnce(Return(0UL));
        aofScheduleFsyncErrorRecovery();
    }
    EXPECT_EQ(server.aof_bio_fsync_status, C_OK);
    EXPECT_EQ(server.aof_rewrite_scheduled, 0);
}

TEST_F(AofBioRecoveryTest, FsyncErrorRecoverySkipsWhenInFlightRewriteCoversError) {
    server.aof_state = AOF_ON;
    server.aof_rewrite_scheduled = 0;
    server.aof_fd_gen = 5;
    server.child_type = CHILD_TYPE_AOF;
    server.aof_rewrite_base_fd_gen = 5;
    server.aof_bio_fsync_status = C_ERR;
    server.aof_bio_fsync_errno = EIO;
    server.aof_bio_fsync_error_gen = 4;

    aofScheduleFsyncErrorRecovery();
    EXPECT_EQ(server.aof_rewrite_scheduled, 0);

    /* An error on the new incremental file opened for the in-flight rewrite is
     * not covered by its base and must schedule another rewrite. */
    server.aof_bio_fsync_error_gen = 5;
    aofScheduleFsyncErrorRecovery();
    EXPECT_EQ(server.aof_rewrite_scheduled, 1);

    /* If the covering in-flight rewrite exits without committing, the next cron
     * tick must schedule recovery. */
    server.aof_rewrite_scheduled = 0;
    server.aof_bio_fsync_error_gen = 4;
    server.child_type = CHILD_TYPE_NONE;
    aofScheduleFsyncErrorRecovery();
    EXPECT_EQ(server.aof_rewrite_scheduled, 1);
}

static int failServerForkWithEnomem(int purpose) {
    (void)purpose;
    errno = ENOMEM;
    return -1;
}

TEST_F(AofBioRecoveryTest, RewriteStartupFailuresCountAndEngageBackoff) {
    server.unixtime = 1000;

    /* 1. dirCreateIfMissing failure increments consecutive failures. */
    int blocker = createTempFile("dir_blocker");
    ASSERT_GE(blocker, 0);
    close(blocker);
    sdsfree(server.aof_dirname);
    server.aof_dirname = sdsnew("dir_blocker/sub");

    EXPECT_EQ(rewriteAppendOnlyFileBackground(), C_ERR);
    EXPECT_EQ(server.stat_aofrw_consecutive_failures, 1);
    EXPECT_EQ(aofRewriteLimited(), 0);

    /* 2. openNewIncrAofForAppend failure increments consecutive failures. */
    sdsfree(server.aof_dirname);
    server.aof_dirname = sdsnew("appendonlydir");
    initAofDirAndOpen();
    sdsfree(server.aof_filename);
    server.aof_filename = sdsnew("missing_subdir/appendonly.aof");

    EXPECT_EQ(rewriteAppendOnlyFileBackground(), C_ERR);
    EXPECT_EQ(server.stat_aofrw_consecutive_failures, 2);
    EXPECT_EQ(aofRewriteLimited(), 0);

    /* 3. serverFork failure increments consecutive failures and triggers backoff. */
    sdsfree(server.aof_filename);
    server.aof_filename = sdsnew("appendonly.aof");
    {
        MockValkey mock;
        EXPECT_CALL(mock, serverFork(CHILD_TYPE_AOF)).WillOnce(::testing::Invoke(failServerForkWithEnomem));
        EXPECT_EQ(rewriteAppendOnlyFileBackground(), C_ERR);
        bioDrainWorker(BIO_CLOSE_AOF);
    }
    EXPECT_EQ(server.stat_aofrw_consecutive_failures, 3);

    EXPECT_EQ(aofRewriteLimited(), 1);
    server.unixtime = 1059;
    EXPECT_EQ(aofRewriteLimited(), 1);
    server.unixtime = 1060;
    EXPECT_EQ(aofRewriteLimited(), 0);

    /* Next failure doubles the backoff window from 1 minute to 2 minutes. */
    EXPECT_EQ(aofRewriteLimited(), 1);
    server.unixtime = 1179;
    EXPECT_EQ(aofRewriteLimited(), 1);
    server.unixtime = 1180;
    EXPECT_EQ(aofRewriteLimited(), 0);
}

TEST_F(AofBioRecoveryTest, BioAofOffloadDoesNotAdvanceOffsetWhileFsyncErrorLatched) {
    initAofDirAndOpen();
    ASSERT_EQ(pipe(server.aof_pipe), 0);
    trackFd(server.aof_pipe[0]);
    trackFd(server.aof_pipe[1]);
    server.replicas = listCreate();
    replyBlockingInit();

    server.aof_state = AOF_ON;
    server.aof_fsync = AOF_FSYNC_ALWAYS;
    server.bio_aof_offload_enabled = 1;
    server.aof_bio_fsync_status = C_ERR;
    server.aof_bio_fsync_errno = EIO;
    server.aof_bio_fsync_error_gen = server.aof_fd_gen;
    server.fsynced_reploff = 100;
    server.fsynced_reploff_pending = 100;
    server.primary_repl_offset = 300;
    server.aof_buf = sdscat(server.aof_buf, "*1\r\n$4\r\nPING\r\n");

    flushAppendOnlyFile(0);
    bioDrainWorker(BIO_AOF_FSYNC);
    EXPECT_EQ(server.aof_bio_flush_state, AOF_BIO_FLUSH_DONE);
    EXPECT_EQ(server.fsynced_reploff_pending, 100);
    EXPECT_EQ(server.aof_bio_fsync_status, C_ERR);
    EXPECT_EQ(getDurablyCommittedOffset(), 100);

    /* Reaping the completed offload job must not advance fsynced_reploff_pending
     * or durable reply-blocking progress while C_ERR remains latched. */
    flushAppendOnlyFile(0);
    EXPECT_EQ(server.aof_bio_flush_state, AOF_BIO_FLUSH_IDLE);
    EXPECT_EQ(server.fsynced_reploff_pending, 100);
    EXPECT_EQ(getDurablyCommittedOffset(), 100);

    /* Once the latched error is cleared, subsequent offloaded flushes advance normally. */
    server.aof_bio_fsync_status = C_OK;
    server.aof_bio_fsync_errno = 0;
    server.aof_bio_fsync_error_gen = 0;
    server.primary_repl_offset = 350;
    server.aof_buf = sdscat(server.aof_buf, "*1\r\n$4\r\nPING\r\n");

    flushAppendOnlyFile(0);
    bioDrainWorker(BIO_AOF_FSYNC);
    EXPECT_EQ(server.aof_bio_flush_state, AOF_BIO_FLUSH_DONE);
    EXPECT_EQ(server.fsynced_reploff_pending, 350);
    EXPECT_EQ(getDurablyCommittedOffset(), 350);

    flushAppendOnlyFile(0);
    EXPECT_EQ(server.aof_bio_flush_state, AOF_BIO_FLUSH_IDLE);

    server.bio_aof_offload_enabled = 0;
    replyBlockingPublishDurableOffset();
    replyBlockingCleanup();
    listRelease(server.replicas);
    server.replicas = NULL;
}
