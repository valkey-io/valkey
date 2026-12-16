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
int openNewIncrAofForAppend(const char *reason);
aofManifest *aofLoadManifestFromFile(sds am_filepath, int *checksum_mismatch);
sds getAofManifestAsString(aofManifest *am);
sds getNewIncrAofName(aofManifest *am);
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
    ASSERT_EQ(openNewIncrAofForAppend("for a test"), C_OK);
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

/* Returns the result of loading a last INCR file with this content. */
static int loadIncrFile(const char *content) {
    char tmpdir[] = "/tmp/valkey-aof-load-XXXXXX";
    if (mkdtemp(tmpdir) == NULL) return AOF_OPEN_ERR;
    char aof_name[] = "appendonly.aof.1.incr.aof";
    char filepath[256];
    snprintf(filepath, sizeof(filepath), "%s/%s", tmpdir, aof_name);

    int ret = AOF_OPEN_ERR;
    char *old_dirname = server.aof_dirname;
    server.aof_dirname = tmpdir;
    if (writeAllToFile(filepath, content, strlen(content)) == 0) {
        ret = runLoadSingleAof(aof_name, AOF_FILE_TYPE_INCR, 0, 1, strlen(content));
    }
    server.aof_dirname = old_dirname;
    unlink(filepath);
    rmdir(tmpdir);
    return ret;
}

/* In unified mode the AOF has commands that are only meant for the replicas. They don't
 * keep the AOF from loading when they are disabled, e.g. with rename-command PING "". */
TEST(AofLoadTest, skipsDisabledReplicaOnlyCommands) {
    setupAofLoadEnv();
    const char *names[] = {"ping", "publish", "spublish", "replconf", "cluster"};
    struct serverCommand *cmds[5];
    for (int i = 0; i < 5; i++) {
        sds name = sdsnew(names[i]);
        cmds[i] = lookupCommandBySds(name);
        ASSERT_NE(cmds[i], (struct serverCommand *)NULL);
        ASSERT_TRUE(hashtableDelete(server.commands, name));
        sdsfree(name);
    }

    EXPECT_EQ(loadIncrFile("*1\r\n$4\r\nPING\r\n"
                           "*1\r\n$5\r\nMULTI\r\n"
                           "*3\r\n$7\r\nPUBLISH\r\n$2\r\nch\r\n$1\r\nm\r\n"
                           "*3\r\n$3\r\nSET\r\n$2\r\nk1\r\n$2\r\nv1\r\n"
                           "*1\r\n$4\r\nEXEC\r\n"
                           "*3\r\n$8\r\nSPUBLISH\r\n$2\r\nch\r\n$1\r\nm\r\n"
                           "*3\r\n$8\r\nREPLCONF\r\n$6\r\nGETACK\r\n$1\r\n*\r\n"
                           "*4\r\n$7\r\nCLUSTER\r\n$7\r\nSETSLOT\r\n$1\r\n5\r\n$6\r\nSTABLE\r\n"
                           "*3\r\n$7\r\nCLUSTER\r\n$8\r\nFAILOVER\r\n$5\r\nFORCE\r\n"),
              AOF_OK);
    robj *key = createStringObject("k1", 2);
    EXPECT_NE(lookupKeyRead(server.db[0], key), (robj *)NULL);
    decrRefCount(key);

    /* Other disabled commands aren't skipped. */
    EXPECT_EQ(loadIncrFile("*3\r\n$8\r\nREPLCONF\r\n$3\r\nACK\r\n$1\r\n1\r\n"), AOF_FAILED);
    EXPECT_EQ(loadIncrFile("*2\r\n$7\r\nCLUSTER\r\n$5\r\nRESET\r\n"), AOF_FAILED);

    for (int i = 0; i < 5; i++) hashtableAdd(server.commands, cmds[i]);
}

/* The manifest marks the INCR files that were written in unified mode. */
TEST(AofManifestTest, marksIncrFilesOfUnifiedMode) {
    setupAofLoadEnv();
    const char manifest[] = "file appendonly.aof.1.base.rdb seq 1 type b\n"
                            "file appendonly.aof.2.incr.aof seq 2 type i\n"
                            "file appendonly.aof.3.incr.aof seq 3 type i repl-aligned 1\n";
    char path[] = "/tmp/valkey-aof-manifest-XXXXXX";
    int fd = mkstemp(path);
    ASSERT_NE(fd, -1);
    close(fd);
    ASSERT_EQ(writeAllToFile(path, manifest, sizeof(manifest) - 1), 0);

    sds am_filepath = sdsnew(path);
    aofManifest *am = aofLoadManifestFromFile(am_filepath, NULL);
    sdsfree(am_filepath);
    unlink(path);

    EXPECT_EQ(((aofInfo *)listNodeValue(listFirst(am->incr_aof_list)))->repl_aligned, 0);
    EXPECT_EQ(((aofInfo *)listNodeValue(listLast(am->incr_aof_list)))->repl_aligned, 1);
    EXPECT_TRUE(aofManifestHasReplAligned(am));
    sds str = getAofManifestAsString(am);
    EXPECT_STREQ(str, manifest);
    sdsfree(str);
    aofManifestFree(am);
}

/* Sets up unified mode with an empty INCR file in a new directory. The AOF isn't opened yet. */
static void setupUnifiedAof(char *tmpdir) {
    setupAofLoadEnv();
    ASSERT_NE(mkdtemp(tmpdir), (char *)NULL);
    server.aof_dirname = tmpdir;
    server.aof_fsync = AOF_FSYNC_NO;
    server.aof_fd = -1;
    server.aof_state = AOF_ON;
    server.aof_replication_alignment = AOF_REPL_ALIGN_UNIFIED;
    server.aof_manifest = aofManifestCreate();
    getNewIncrAofName(server.aof_manifest);
}

static void teardownUnifiedAof(char *tmpdir) {
    char path[256];
    snprintf(path, sizeof(path), "%s/appendonly.aof.1.incr.aof", tmpdir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/appendonly.aof.manifest", tmpdir);
    unlink(path);
    rmdir(tmpdir);
    close(server.aof_fd);
    server.aof_fd = -1;
    server.aof_state = AOF_OFF;
    server.aof_unified = AOF_UNIFIED_OFF;
    server.aof_replication_alignment = AOF_REPL_ALIGN_NO;
    server.aof_last_write_status = C_OK;
    sdsclear(server.aof_buf);
    aofManifestFree(server.aof_manifest);
    server.aof_manifest = NULL;
}

/* What a module writes before the AOF is opened isn't part of the replication stream. */
TEST(AofUnifiedTest, waitsForWritesFromBeforeTheAofWasOpened) {
    char tmpdir[] = "/tmp/valkey-aof-unified-XXXXXX";
    setupUnifiedAof(tmpdir);
    server.aof_buf = sdscat(server.aof_buf, "*2\r\n$4\r\nINCR\r\n$1\r\nk\r\n");
    aofOpenIfNeededOnServerStart();
    EXPECT_FALSE(aofUnifiedStreamActive());
    EXPECT_STREQ(aofReplicationAlignmentState(), "suspended");
    teardownUnifiedAof(tmpdir);
}

/* The stream in an INCR file only continues after a restart if its end was restored. */
TEST(AofUnifiedTest, continuesTheStreamFromItsEnd) {
    const char ping[] = "*1\r\n$4\r\nPING\r\n";
    for (int restored = 0; restored <= 1; restored++) {
        char tmpdir[] = "/tmp/valkey-aof-unified-XXXXXX";
        char path[256];
        setupUnifiedAof(tmpdir);
        snprintf(path, sizeof(path), "%s/appendonly.aof.1.incr.aof", tmpdir);
        ASSERT_EQ(writeAllToFile(path, ping, sizeof(ping) - 1), 0);
        server.second_replid_offset = restored ? 100 : -1;
        aofOpenIfNeededOnServerStart();
        EXPECT_EQ(aofUnifiedStreamActive(), restored == 1);
        teardownUnifiedAof(tmpdir);
    }
}

/* A failed write ends unified mode: PUBLISH etc. go on and would fill the AOF buffer. */
TEST(AofUnifiedTest, endsWhenAWriteFails) {
    char tmpdir[] = "/tmp/valkey-aof-unified-XXXXXX";
    char ping[] = "*1\r\n$4\r\nPING\r\n";
    size_t len = sizeof(ping) - 1;
    setupUnifiedAof(tmpdir);
    aofOpenIfNeededOnServerStart();
    ASSERT_TRUE(aofUnifiedStreamActive());

    feedReplicationBuffer(ping, len);
    EXPECT_STREQ(server.aof_buf, ping);

    /* Writes fail with EFBIG if SIGXFSZ is ignored. */
    struct rlimit old_rl;
    ASSERT_EQ(getrlimit(RLIMIT_FSIZE, &old_rl), 0);
    struct rlimit rl = old_rl;
    rl.rlim_cur = 0;
    void (*old_handler)(int) = signal(SIGXFSZ, SIG_IGN);
    ASSERT_EQ(setrlimit(RLIMIT_FSIZE, &rl), 0);
    flushAppendOnlyFile(1);
    ASSERT_EQ(setrlimit(RLIMIT_FSIZE, &old_rl), 0);
    signal(SIGXFSZ, old_handler);

    EXPECT_EQ(server.aof_last_write_status, C_ERR);
    EXPECT_FALSE(aofUnifiedStreamActive());
    feedReplicationBuffer(ping, len);
    EXPECT_STREQ(server.aof_buf, ping);
    teardownUnifiedAof(tmpdir);
}
