/*
 * Copyright Valkey Contributors.
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

#include <errno.h>
#include <fcntl.h>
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
int loadSingleAppendOnlyFile(char *filename, aof_file_type type, int integrity, int last_file);
int rewriteAppendOnlyFileRio(rio *aof);
int checkSingleAof(char *aof_filename, char *aof_filepath, int last_file, int fix, int preamble, time_t to_timestamp);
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

#define CHECK_AOF_TEST_DIR_ENV "VALKEY_CHECK_AOF_TEST_DIR"

typedef struct {
    char tmpdir[64];
    char aof_name[32];
    char filepath[256];
} checkAofFixture;

static void initCheckAofFixture(checkAofFixture *f, const char *prefix, size_t prefix_len, const char *suffix, size_t suffix_len) {
    /* In threadsafe death-test mode (used under --valgrind), GoogleTest
     * re-executes the test body from the top in the child. Reuse the parent's
     * fixture directory so the child truncates the same file instead of
     * creating and leaking a second temp directory. */
    const char *existing_dir = getenv(CHECK_AOF_TEST_DIR_ENV);
    memcpy(f->aof_name, "appendonly.aof.1.incr.aof", sizeof("appendonly.aof.1.incr.aof"));
    if (existing_dir != NULL && existing_dir[0] != '\0') {
        size_t dir_len = strlen(existing_dir);
        ASSERT_LT(dir_len, sizeof(f->tmpdir));
        memcpy(f->tmpdir, existing_dir, dir_len + 1);
        snprintf(f->filepath, sizeof(f->filepath), "%s/%s", f->tmpdir, f->aof_name);
    } else {
        memcpy(f->tmpdir, "/tmp/valkey-check-aof-XXXXXX", sizeof("/tmp/valkey-check-aof-XXXXXX"));
        ASSERT_NE(mkdtemp(f->tmpdir), (char *)NULL);
        snprintf(f->filepath, sizeof(f->filepath), "%s/%s", f->tmpdir, f->aof_name);

        char combined[256];
        ASSERT_LE(prefix_len + suffix_len, sizeof(combined));
        if (prefix_len > 0) memcpy(combined, prefix, prefix_len);
        if (suffix_len > 0) memcpy(combined + prefix_len, suffix, suffix_len);
        ASSERT_EQ(writeAllToFile(f->filepath, combined, prefix_len + suffix_len), 0);
    }
    ASSERT_EQ(stat(f->filepath, &expected_aof_stat), 0);
    expected_fsync_size = (off_t)prefix_len;
    fsync_check_passed = 0;
}

static void cleanupCheckAofFixture(checkAofFixture *f) {
    unlink(f->filepath);
    rmdir(f->tmpdir);
}

static int runCheckSingleAofWithConfirm(char *aof_name, char *filepath, int last_file, int fix, int preamble, time_t to_timestamp) {
    int saved_stdin = dup(STDIN_FILENO);
    if (saved_stdin == -1) return -1;
    int pipefd[2];
    if (pipe(pipefd) == -1) {
        close(saved_stdin);
        return -1;
    }
    ssize_t nw = write(pipefd[1], "y\n", 2);
    close(pipefd[1]);
    if (nw != 2 || dup2(pipefd[0], STDIN_FILENO) == -1) {
        close(pipefd[0]);
        close(saved_stdin);
        return -1;
    }
    close(pipefd[0]);
    clearerr(stdin);

    int ret = checkSingleAof(aof_name, filepath, last_file, fix, preamble, to_timestamp);

    dup2(saved_stdin, STDIN_FILENO);
    close(saved_stdin);
    clearerr(stdin);
    return ret;
}

/* valkey-check-aof --fix must fsync the truncated AOF file before returning. */
TEST(CheckAofTest, fixTruncatesAndFsyncs) {
    const char valid_cmd[] = "*3\r\n$3\r\nSET\r\n$2\r\nk1\r\n$2\r\nv1\r\n";
    const char torn_tail[] = "*3\r\n$3\r\nSET\r\n$2\r\nk2\r\n$2\r\nv";
    size_t valid_len = sizeof(valid_cmd) - 1;
    checkAofFixture f;
    ASSERT_NO_FATAL_FAILURE(initCheckAofFixture(&f, valid_cmd, valid_len, torn_tail, sizeof(torn_tail) - 1));

    {
        MockValkey mock;
        EXPECT_CALL(mock, fsyncFile(_))
            .WillOnce(Invoke(failFsyncWithEintr))
            .WillOnce(Invoke(verifyTruncatedFsync));

        int ret = runCheckSingleAofWithConfirm(f.aof_name, f.filepath, 1, 1, 0, 0);
        EXPECT_EQ(ret, 2); /* AOF_CHECK_TRUNCATED */
    }

    EXPECT_EQ(fsync_check_passed, 1);

    char after_buf[128];
    ssize_t after_len = readAllFromFile(f.filepath, after_buf, sizeof(after_buf));
    EXPECT_EQ(after_len, (ssize_t)valid_len);
    if (after_len == (ssize_t)valid_len) {
        EXPECT_EQ(memcmp(after_buf, valid_cmd, valid_len), 0);
    }

    cleanupCheckAofFixture(&f);
}

/* valkey-check-aof --fix must fail with exit(1) when fsync fails, and retrying
 * on the already-shortened file must still call fsyncFile(). */
TEST(CheckAofTest, fixExitsWhenFsyncFailsAndRetrySyncs) {
    const char valid_cmd[] = "*3\r\n$3\r\nSET\r\n$2\r\nk1\r\n$2\r\nv1\r\n";
    const char torn_tail[] = "*3\r\n$3\r\nSET\r\n$2\r\nk2\r\n$2\r\nv";
    checkAofFixture f;
    ASSERT_NO_FATAL_FAILURE(
        initCheckAofFixture(&f, valid_cmd, sizeof(valid_cmd) - 1, torn_tail, sizeof(torn_tail) - 1));
    if (setenv(CHECK_AOF_TEST_DIR_ENV, f.tmpdir, 1) != 0) {
        cleanupCheckAofFixture(&f);
        FAIL();
    }
    fflush(stdout);

    EXPECT_EXIT(
        {
            dup2(STDERR_FILENO, STDOUT_FILENO);
            MockValkey mock;
            EXPECT_CALL(mock, fsyncFile(_)).Times(1).WillOnce(Invoke(failFsyncWithEio));
            runCheckSingleAofWithConfirm(f.aof_name, f.filepath, 1, 1, 0, 0);
        },
        ::testing::ExitedWithCode(1), "Failed to fsync AOF");
    unsetenv(CHECK_AOF_TEST_DIR_ENV);

    struct stat st;
    int stat_res = stat(f.filepath, &st);
    EXPECT_EQ(stat_res, 0);
    if (stat_res == 0) {
        EXPECT_EQ(st.st_size, expected_fsync_size);
        if (st.st_size == expected_fsync_size) {
            MockValkey mock;
            EXPECT_CALL(mock, fsyncFile(_)).Times(1).WillOnce(Invoke(verifyTruncatedFsync));

            int ret = checkSingleAof(f.aof_name, f.filepath, 1, 1, 0, 0);
            EXPECT_EQ(ret, 0); /* AOF_CHECK_OK */
        }
    }

    EXPECT_EQ(fsync_check_passed, 1);

    cleanupCheckAofFixture(&f);
}

/* Retrying --fix after a failed fsync that truncated the file to 0 bytes must
 * still call fsyncFile() before returning AOF_CHECK_EMPTY. */
TEST(CheckAofTest, fixRetrySyncsEmptyFile) {
    const char torn_only[] = "*3\r\n$3\r\nSET\r\n$2\r\nk1\r\n$2\r\nv";
    checkAofFixture f;
    ASSERT_NO_FATAL_FAILURE(initCheckAofFixture(&f, NULL, 0, torn_only, sizeof(torn_only) - 1));
    if (setenv(CHECK_AOF_TEST_DIR_ENV, f.tmpdir, 1) != 0) {
        cleanupCheckAofFixture(&f);
        FAIL();
    }
    fflush(stdout);

    EXPECT_EXIT(
        {
            dup2(STDERR_FILENO, STDOUT_FILENO);
            MockValkey mock;
            EXPECT_CALL(mock, fsyncFile(_)).Times(1).WillOnce(Invoke(failFsyncWithEio));
            runCheckSingleAofWithConfirm(f.aof_name, f.filepath, 1, 1, 0, 0);
        },
        ::testing::ExitedWithCode(1), "Failed to fsync AOF");
    unsetenv(CHECK_AOF_TEST_DIR_ENV);

    struct stat st;
    int stat_res = stat(f.filepath, &st);
    EXPECT_EQ(stat_res, 0);
    if (stat_res == 0) {
        EXPECT_EQ(st.st_size, expected_fsync_size);
        if (st.st_size == expected_fsync_size) {
            MockValkey mock;
            EXPECT_CALL(mock, fsyncFile(_)).Times(1).WillOnce(Invoke(verifyTruncatedFsync));

            int ret = checkSingleAof(f.aof_name, f.filepath, 1, 1, 0, 0);
            EXPECT_EQ(ret, 1); /* AOF_CHECK_EMPTY */
        }
    }

    EXPECT_EQ(fsync_check_passed, 1);

    cleanupCheckAofFixture(&f);
}

/* valkey-check-aof --truncate-to-timestamp must fsync the truncated AOF file. */
TEST(CheckAofTest, truncateToTimestampFsyncs) {
    const char prefix[] = "#TS:100\r\n*3\r\n$3\r\nSET\r\n$2\r\nk1\r\n$2\r\nv1\r\n";
    const char suffix[] = "#TS:200\r\n*3\r\n$3\r\nSET\r\n$2\r\nk2\r\n$2\r\nv2\r\n";
    size_t prefix_len = sizeof(prefix) - 1;
    checkAofFixture f;
    ASSERT_NO_FATAL_FAILURE(initCheckAofFixture(&f, prefix, prefix_len, suffix, sizeof(suffix) - 1));

    {
        MockValkey mock;
        EXPECT_CALL(mock, fsyncFile(_))
            .WillOnce(Invoke(failFsyncWithEintr))
            .WillOnce(Invoke(verifyTruncatedFsync));

        int ret = checkSingleAof(f.aof_name, f.filepath, 1, 0, 0, 150);
        EXPECT_EQ(ret, 3); /* AOF_CHECK_TIMESTAMP_TRUNCATED */
    }

    EXPECT_EQ(fsync_check_passed, 1);

    char after_buf[256];
    ssize_t after_len = readAllFromFile(f.filepath, after_buf, sizeof(after_buf));
    EXPECT_EQ(after_len, (ssize_t)prefix_len);
    if (after_len == (ssize_t)prefix_len) {
        EXPECT_EQ(memcmp(after_buf, prefix, prefix_len), 0);
    }

    cleanupCheckAofFixture(&f);
}

/* valkey-check-aof --truncate-to-timestamp must fail with exit(1) when fsync
 * fails, and retrying against the already-truncated file must still fsync. */
TEST(CheckAofTest, truncateToTimestampExitsWhenFsyncFailsAndRetrySyncs) {
    const char prefix[] = "#TS:100\r\n*3\r\n$3\r\nSET\r\n$2\r\nk1\r\n$2\r\nv1\r\n";
    const char suffix[] = "#TS:200\r\n*3\r\n$3\r\nSET\r\n$2\r\nk2\r\n$2\r\nv2\r\n";
    checkAofFixture f;
    ASSERT_NO_FATAL_FAILURE(initCheckAofFixture(&f, prefix, sizeof(prefix) - 1, suffix, sizeof(suffix) - 1));
    if (setenv(CHECK_AOF_TEST_DIR_ENV, f.tmpdir, 1) != 0) {
        cleanupCheckAofFixture(&f);
        FAIL();
    }
    fflush(stdout);

    EXPECT_EXIT(
        {
            dup2(STDERR_FILENO, STDOUT_FILENO);
            MockValkey mock;
            EXPECT_CALL(mock, fsyncFile(_)).Times(1).WillOnce(Invoke(failFsyncWithEio));
            checkSingleAof(f.aof_name, f.filepath, 1, 0, 0, 150);
        },
        ::testing::ExitedWithCode(1), "Failed to fsync AOF");
    unsetenv(CHECK_AOF_TEST_DIR_ENV);

    struct stat st;
    int stat_res = stat(f.filepath, &st);
    EXPECT_EQ(stat_res, 0);
    if (stat_res == 0) {
        EXPECT_EQ(st.st_size, expected_fsync_size);
        if (st.st_size == expected_fsync_size) {
            MockValkey mock;
            EXPECT_CALL(mock, fsyncFile(_)).Times(1).WillOnce(Invoke(verifyTruncatedFsync));

            int ret = checkSingleAof(f.aof_name, f.filepath, 1, 0, 0, 150);
            EXPECT_EQ(ret, 0); /* AOF_CHECK_OK */
        }
    }

    EXPECT_EQ(fsync_check_passed, 1);

    cleanupCheckAofFixture(&f);
}

/* Read-only checks and non-final files must not call fsyncFile(). */
TEST(CheckAofTest, readOnlyAndNonFinalDoNotFsync) {
    const char valid_cmd[] = "*3\r\n$3\r\nSET\r\n$2\r\nk1\r\n$2\r\nv1\r\n";
    checkAofFixture f;
    ASSERT_NO_FATAL_FAILURE(initCheckAofFixture(&f, valid_cmd, sizeof(valid_cmd) - 1, NULL, 0));

    {
        MockValkey mock;
        EXPECT_CALL(mock, fsyncFile(_)).Times(0);

        EXPECT_EQ(checkSingleAof(f.aof_name, f.filepath, 1, 0, 0, 0), 0); /* read-only last file */
        EXPECT_EQ(checkSingleAof(f.aof_name, f.filepath, 0, 1, 0, 0), 0); /* --fix non-final file */
    }

    cleanupCheckAofFixture(&f);
}
