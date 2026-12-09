/*
 * Copyright Valkey Contributors.
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
int aofEnsureDir(void);
int loadSingleAppendOnlyFile(char *filename, aof_file_type type, int integrity, int last_file);
int rewriteAppendOnlyFileRio(rio *aof);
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
    int ret = loadSingleAppendOnlyFile(aof_name, type, integrity, last_file);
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

static char last_fsync_dir_path[PATH_MAX + 1];

static int recordAndRealFsyncFileDir(const char *filename) {
    snprintf(last_fsync_dir_path, sizeof(last_fsync_dir_path), "%s", filename);
    return __real_fsyncFileDir(filename);
}

static int failFsyncFileDirWithEio(const char *filename) {
    UNUSED(filename);
    errno = EIO;
    return -1;
}

static void runAofEnsureDirFailingFsyncEio(void) {
    MockValkey mock;
    Mock::AllowLeak(&mock);
    EXPECT_CALL(mock, fsyncFileDir(_)).Times(1).WillOnce(Invoke(failFsyncFileDirWithEio));
    aofEnsureDir();
}

static void runRestartAofWithSyncRdbFailingFsyncEio(void) {
    MockValkey mock;
    Mock::AllowLeak(&mock);
    EXPECT_CALL(mock, fsyncFileDir(_)).Times(1).WillOnce(Invoke(failFsyncFileDirWithEio));
    restartAOFWithSyncRdb();
}

static void runRewriteAofBackgroundFailingFsyncEio(void) {
    MockValkey mock;
    Mock::AllowLeak(&mock);
    EXPECT_CALL(mock, fsyncFileDir(_)).Times(1).WillOnce(Invoke(failFsyncFileDirWithEio));
    rewriteAppendOnlyFileBackground();
}

/* Creating a missing AOF directory must fsync its parent directory. */
TEST(AofDirTest, ensureDirCreatesAndFsyncsParent) {
    setupAofLoadEnv();

    char tmpdir[] = "/tmp/valkey-aof-dir-XXXXXX";
    ASSERT_NE(mkdtemp(tmpdir), (char *)NULL);

    char aofdir[128];
    snprintf(aofdir, sizeof(aofdir), "%s/appendonlydir", tmpdir);
    last_fsync_dir_path[0] = '\0';

    char *old_dirname = server.aof_dirname;
    server.aof_dirname = aofdir;

    {
        MockValkey mock;
        EXPECT_CALL(mock, fsyncFileDir(_)).Times(1).WillOnce(Invoke(recordAndRealFsyncFileDir));

        EXPECT_EQ(aofEnsureDir(), C_OK);
    }

    server.aof_dirname = old_dirname;

    struct stat st;
    EXPECT_EQ(stat(aofdir, &st), 0);
    EXPECT_TRUE(S_ISDIR(st.st_mode));
    EXPECT_STREQ(last_fsync_dir_path, aofdir);

    rmdir(aofdir);
    rmdir(tmpdir);
}

/* Even when the AOF directory already exists (EEXIST), aofEnsureDir() must
 * still unconditionally fsync its parent directory so an unsynced directory
 * left behind by a prior crash or external script cannot stay non-durable. */
TEST(AofDirTest, ensureDirExistingStillFsyncsParent) {
    setupAofLoadEnv();

    char tmpdir[] = "/tmp/valkey-aof-dir-XXXXXX";
    ASSERT_NE(mkdtemp(tmpdir), (char *)NULL);

    char aofdir[128];
    snprintf(aofdir, sizeof(aofdir), "%s/appendonlydir", tmpdir);
    ASSERT_EQ(mkdir(aofdir, 0755), 0);
    last_fsync_dir_path[0] = '\0';

    char *old_dirname = server.aof_dirname;
    server.aof_dirname = aofdir;

    {
        MockValkey mock;
        EXPECT_CALL(mock, fsyncFileDir(_)).Times(1).WillOnce(Invoke(recordAndRealFsyncFileDir));

        EXPECT_EQ(aofEnsureDir(), C_OK);
    }

    server.aof_dirname = old_dirname;

    EXPECT_STREQ(last_fsync_dir_path, aofdir);

    rmdir(aofdir);
    rmdir(tmpdir);
}

/* Pre-fsync directory creation/stat errors (such as ENOTDIR when a regular
 * file occupies server.aof_dirname) must return C_ERR without calling
 * fsyncFileDir() or terminating the server. */
TEST(AofDirTest, ensureDirReturnsErrBeforeFsyncWhenPathIsFile) {
    setupAofLoadEnv();

    char tmpdir[] = "/tmp/valkey-aof-dir-XXXXXX";
    ASSERT_NE(mkdtemp(tmpdir), (char *)NULL);

    char aofpath[128];
    snprintf(aofpath, sizeof(aofpath), "%s/appendonlydir", tmpdir);
    ASSERT_EQ(writeAllToFile(aofpath, "x", 1), 0);

    char *old_dirname = server.aof_dirname;
    server.aof_dirname = aofpath;

    {
        MockValkey mock;
        EXPECT_CALL(mock, fsyncFileDir(_)).Times(0);

        EXPECT_EQ(aofEnsureDir(), C_ERR);
    }

    server.aof_dirname = old_dirname;

    unlink(aofpath);
    rmdir(tmpdir);
}

#define AOF_DEATH_TEST_DIR_ENV "VALKEY_AOF_DEATH_TEST_DIR"

static int aofDeathTestGetOrCreateDir(char *tmpdir, size_t cap, int *is_child) {
    const char *env_dir = getenv(AOF_DEATH_TEST_DIR_ENV);
    if (env_dir != NULL && env_dir[0] != '\0') {
        snprintf(tmpdir, cap, "%s", env_dir);
        *is_child = 1;
        return 0;
    }
    snprintf(tmpdir, cap, "/tmp/valkey-aof-dir-XXXXXX");
    if (mkdtemp(tmpdir) == NULL) return -1;
    *is_child = 0;
    return 0;
}

static void verifyAofDirFsyncFatalLog(const char *logpath, const char *expected_dir, int expected_errno) {
    char logbuf[1024];
    ssize_t loglen = readAllFromFile(logpath, logbuf, sizeof(logbuf) - 1);
    EXPECT_GT(loglen, (ssize_t)0);
    if (loglen > 0) {
        logbuf[loglen] = '\0';
        EXPECT_NE(strstr(logbuf, "Can't persist AOF directory "), (char *)NULL);
        EXPECT_NE(strstr(logbuf, expected_dir), (char *)NULL);
        EXPECT_NE(strstr(logbuf, "due to parent directory fsync error"), (char *)NULL);
        EXPECT_NE(strstr(logbuf, strerror(expected_errno)), (char *)NULL);
        EXPECT_NE(strstr(logbuf, "Exiting..."), (char *)NULL);
    }
}

/* Failing to fsync the parent directory after creating the AOF directory must
 * log a fatal warning and exit(1) immediately without removing the directory. */
TEST(AofDirDeathTest, ensureDirExitsOnFsyncErrorWhenCreating) {
    setupAofLoadEnv();

    char tmpdir[128];
    int is_child = 0;
    ASSERT_EQ(aofDeathTestGetOrCreateDir(tmpdir, sizeof(tmpdir), &is_child), 0);

    char aofdir[256];
    char logpath[256];
    snprintf(aofdir, sizeof(aofdir), "%s/appendonlydir", tmpdir);
    snprintf(logpath, sizeof(logpath), "%s/server.log", tmpdir);

    char *old_dirname = server.aof_dirname;
    char *old_logfile = server.logfile;
    int old_verbosity = server.verbosity;
    server.aof_dirname = aofdir;
    server.logfile = logpath;
    server.verbosity = LL_WARNING;

    if (!is_child) setenv(AOF_DEATH_TEST_DIR_ENV, tmpdir, 1);
    EXPECT_EXIT(runAofEnsureDirFailingFsyncEio(), ::testing::ExitedWithCode(1), "");
    unsetenv(AOF_DEATH_TEST_DIR_ENV);

    server.aof_dirname = old_dirname;
    server.logfile = old_logfile;
    server.verbosity = old_verbosity;

    struct stat st;
    EXPECT_EQ(stat(aofdir, &st), 0);
    EXPECT_TRUE(S_ISDIR(st.st_mode));
    verifyAofDirFsyncFatalLog(logpath, aofdir, EIO);

    unlink(logpath);
    rmdir(aofdir);
    rmdir(tmpdir);
}

/* Failing to fsync the parent directory for an already-existing AOF directory
 * (EEXIST) must still log a fatal warning and exit(1) immediately. */
TEST(AofDirDeathTest, ensureDirExitsOnFsyncErrorWhenExisting) {
    setupAofLoadEnv();

    char tmpdir[128];
    int is_child = 0;
    ASSERT_EQ(aofDeathTestGetOrCreateDir(tmpdir, sizeof(tmpdir), &is_child), 0);

    char aofdir[256];
    char logpath[256];
    snprintf(aofdir, sizeof(aofdir), "%s/appendonlydir", tmpdir);
    snprintf(logpath, sizeof(logpath), "%s/server.log", tmpdir);
    if (!is_child) {
        ASSERT_EQ(mkdir(aofdir, 0755), 0);
    }

    char *old_dirname = server.aof_dirname;
    char *old_logfile = server.logfile;
    int old_verbosity = server.verbosity;
    server.aof_dirname = aofdir;
    server.logfile = logpath;
    server.verbosity = LL_WARNING;

    if (!is_child) setenv(AOF_DEATH_TEST_DIR_ENV, tmpdir, 1);
    EXPECT_EXIT(runAofEnsureDirFailingFsyncEio(), ::testing::ExitedWithCode(1), "");
    unsetenv(AOF_DEATH_TEST_DIR_ENV);

    server.aof_dirname = old_dirname;
    server.logfile = old_logfile;
    server.verbosity = old_verbosity;

    verifyAofDirFsyncFatalLog(logpath, aofdir, EIO);

    unlink(logpath);
    rmdir(aofdir);
    rmdir(tmpdir);
}

/* restartAOFWithSyncRdb() must fail fast with exit(1) when the parent
 * directory fsync fails rather than returning C_ERR for restartAOFAfterSYNC()
 * to retry. */
TEST(AofDirDeathTest, restartAofWithSyncRdbExitsFastOnFsyncError) {
    setupAofLoadEnv();

    char tmpdir[128];
    int is_child = 0;
    ASSERT_EQ(aofDeathTestGetOrCreateDir(tmpdir, sizeof(tmpdir), &is_child), 0);

    char aofdir[256];
    char logpath[256];
    snprintf(aofdir, sizeof(aofdir), "%s/appendonlydir", tmpdir);
    snprintf(logpath, sizeof(logpath), "%s/server.log", tmpdir);

    char *old_dirname = server.aof_dirname;
    char *old_logfile = server.logfile;
    int old_verbosity = server.verbosity;
    int old_aof_state = server.aof_state;
    server.aof_dirname = aofdir;
    server.logfile = logpath;
    server.verbosity = LL_WARNING;
    server.aof_state = AOF_OFF;

    if (!is_child) setenv(AOF_DEATH_TEST_DIR_ENV, tmpdir, 1);
    EXPECT_EXIT(runRestartAofWithSyncRdbFailingFsyncEio(), ::testing::ExitedWithCode(1), "");
    unsetenv(AOF_DEATH_TEST_DIR_ENV);

    server.aof_dirname = old_dirname;
    server.logfile = old_logfile;
    server.verbosity = old_verbosity;
    server.aof_state = old_aof_state;

    struct stat st;
    EXPECT_EQ(stat(aofdir, &st), 0);
    EXPECT_TRUE(S_ISDIR(st.st_mode));
    verifyAofDirFsyncFatalLog(logpath, aofdir, EIO);

    unlink(logpath);
    rmdir(aofdir);
    rmdir(tmpdir);
}

/* rewriteAppendOnlyFileBackground() must fail fast with exit(1) on parent
 * directory fsync error even when the AOF directory already exists (EEXIST),
 * rather than returning C_ERR for serverCron() to retry. */
TEST(AofDirDeathTest, rewriteAofBackgroundExitsFastOnFsyncError) {
    setupAofLoadEnv();

    char tmpdir[128];
    int is_child = 0;
    ASSERT_EQ(aofDeathTestGetOrCreateDir(tmpdir, sizeof(tmpdir), &is_child), 0);

    char aofdir[256];
    char logpath[256];
    snprintf(aofdir, sizeof(aofdir), "%s/appendonlydir", tmpdir);
    snprintf(logpath, sizeof(logpath), "%s/server.log", tmpdir);
    if (!is_child) {
        ASSERT_EQ(mkdir(aofdir, 0755), 0);
    }

    char *old_dirname = server.aof_dirname;
    char *old_logfile = server.logfile;
    int old_verbosity = server.verbosity;
    pid_t old_child_pid = server.child_pid;
    int old_child_type = server.child_type;
    rdbBgsaveType old_bgsave_type = server.cur_bgsave_type;
    server.aof_dirname = aofdir;
    server.logfile = logpath;
    server.verbosity = LL_WARNING;
    server.child_pid = -1;
    server.child_type = CHILD_TYPE_NONE;
    server.cur_bgsave_type = RDB_BGSAVE_TYPE_NONE;

    if (!is_child) setenv(AOF_DEATH_TEST_DIR_ENV, tmpdir, 1);
    EXPECT_EXIT(runRewriteAofBackgroundFailingFsyncEio(), ::testing::ExitedWithCode(1), "");
    unsetenv(AOF_DEATH_TEST_DIR_ENV);

    server.aof_dirname = old_dirname;
    server.logfile = old_logfile;
    server.verbosity = old_verbosity;
    server.child_pid = old_child_pid;
    server.child_type = old_child_type;
    server.cur_bgsave_type = old_bgsave_type;

    verifyAofDirFsyncFatalLog(logpath, aofdir, EIO);

    unlink(logpath);
    rmdir(aofdir);
    rmdir(tmpdir);
}

/* Real-filesystem verification without mocks: a 0300 parent directory allows
 * mkdir() of appendonlydir but fails open(parent, O_RDONLY) with EACCES in
 * fsyncFileDir(), causing exit(1) without removing the directory. */
TEST(AofDirDeathTest, ensureDirExitsOnUnreadableParentDirWhenCreating) {
#ifdef _AIX
    GTEST_SKIP() << "AIX does not support directory fsync";
#else
    if (geteuid() == 0) {
        GTEST_SKIP() << "Skipping permission test when running as root";
    }

    setupAofLoadEnv();

    char tmpdir[128];
    int is_child = 0;
    ASSERT_EQ(aofDeathTestGetOrCreateDir(tmpdir, sizeof(tmpdir), &is_child), 0);

    char datadir[256];
    char aofdir[512];
    char logpath[256];
    snprintf(datadir, sizeof(datadir), "%s/data", tmpdir);
    snprintf(aofdir, sizeof(aofdir), "%s/appendonlydir", datadir);
    snprintf(logpath, sizeof(logpath), "%s/server.log", tmpdir);

    int chmod_ok = 1;
    if (!is_child) {
        ASSERT_EQ(mkdir(datadir, 0755), 0);
        chmod_ok = (chmod(datadir, 0300) == 0);
    }

    char *old_dirname = server.aof_dirname;
    char *old_logfile = server.logfile;
    int old_verbosity = server.verbosity;
    server.aof_dirname = aofdir;
    server.logfile = logpath;
    server.verbosity = LL_WARNING;

    if (is_child || chmod_ok) {
        if (!is_child) setenv(AOF_DEATH_TEST_DIR_ENV, tmpdir, 1);
        EXPECT_EXIT(aofEnsureDir(), ::testing::ExitedWithCode(1), "");
        unsetenv(AOF_DEATH_TEST_DIR_ENV);

        struct stat st;
        EXPECT_EQ(stat(aofdir, &st), 0);
        EXPECT_TRUE(S_ISDIR(st.st_mode));
        verifyAofDirFsyncFatalLog(logpath, aofdir, EACCES);
    } else {
        ADD_FAILURE() << "Failed to chmod parent directory to 0300";
    }

    server.aof_dirname = old_dirname;
    server.logfile = old_logfile;
    server.verbosity = old_verbosity;

    EXPECT_EQ(chmod(datadir, 0755), 0);
    unlink(logpath);
    rmdir(aofdir);
    rmdir(datadir);
    rmdir(tmpdir);
#endif
}

/* Real-filesystem verification without mocks for the EEXIST case: even when
 * appendonlydir already exists, a 0300 parent directory fails fsyncFileDir()
 * with EACCES and causes exit(1). */
TEST(AofDirDeathTest, ensureDirExitsOnUnreadableParentDirWhenExisting) {
#ifdef _AIX
    GTEST_SKIP() << "AIX does not support directory fsync";
#else
    if (geteuid() == 0) {
        GTEST_SKIP() << "Skipping permission test when running as root";
    }

    setupAofLoadEnv();

    char tmpdir[128];
    int is_child = 0;
    ASSERT_EQ(aofDeathTestGetOrCreateDir(tmpdir, sizeof(tmpdir), &is_child), 0);

    char datadir[256];
    char aofdir[512];
    char logpath[256];
    snprintf(datadir, sizeof(datadir), "%s/data", tmpdir);
    snprintf(aofdir, sizeof(aofdir), "%s/appendonlydir", datadir);
    snprintf(logpath, sizeof(logpath), "%s/server.log", tmpdir);

    int chmod_ok = 1;
    if (!is_child) {
        ASSERT_EQ(mkdir(datadir, 0755), 0);
        ASSERT_EQ(mkdir(aofdir, 0755), 0);
        chmod_ok = (chmod(datadir, 0300) == 0);
    }

    char *old_dirname = server.aof_dirname;
    char *old_logfile = server.logfile;
    int old_verbosity = server.verbosity;
    server.aof_dirname = aofdir;
    server.logfile = logpath;
    server.verbosity = LL_WARNING;

    if (is_child || chmod_ok) {
        if (!is_child) setenv(AOF_DEATH_TEST_DIR_ENV, tmpdir, 1);
        EXPECT_EXIT(aofEnsureDir(), ::testing::ExitedWithCode(1), "");
        unsetenv(AOF_DEATH_TEST_DIR_ENV);

        verifyAofDirFsyncFatalLog(logpath, aofdir, EACCES);
    } else {
        ADD_FAILURE() << "Failed to chmod parent directory to 0300";
    }

    server.aof_dirname = old_dirname;
    server.logfile = old_logfile;
    server.verbosity = old_verbosity;

    EXPECT_EQ(chmod(datadir, 0755), 0);
    unlink(logpath);
    rmdir(aofdir);
    rmdir(datadir);
    rmdir(tmpdir);
#endif
}
