/*
 * Copyright (c) 2009-2012, Redis Ltd.
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 *   * Redistributions of source code must retain the above copyright notice,
 *     this list of conditions and the following disclaimer.
 *   * Redistributions in binary form must reproduce the above copyright
 *     notice, this list of conditions and the following disclaimer in the
 *     documentation and/or other materials provided with the distribution.
 *   * Neither the name of Redis nor the names of its contributors may be used
 *     to endorse or promote products derived from this software without
 *     specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

#include "entry.h"
#include "expire.h"
#include "listpack.h"
#include "sds.h"
#include "server.h"
#include "forkless.h"
#include "ordered_index.h"
#include "bio.h"
#include "rio.h"
#include "functions.h"
#include "module.h"
#include "util.h"
#include "crc64.h"
#include "cluster_migrateslots.h"

#include <signal.h>
#include <ctype.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/time.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <sys/param.h>

off_t getAppendOnlyFileSize(sds filename, int *status);
off_t getBaseAndIncrAppendOnlyFilesSize(aofManifest *am, int *status);
int getBaseAndIncrAppendOnlyFilesNum(aofManifest *am);
int rewriteAppendOnlyFile(char *filename);
aofManifest *aofLoadManifestFromFile(sds am_filepath, int *checksum_mismatch);
void aofManifestFreeAndUpdate(aofManifest *am);
void aof_background_fsync_and_close(int fd);
static void aofResetRetryBuf(void);

static void processAofBioFlushResult(void);
static int tryOffloadAofFlushToBio(void);
sds genAofTimestampAnnotationIfNeeded(int force);
static bool aofShouldUseReplAlignment(void);
static void aofSuspendReplAlignment(const char *reason);
static void aofConsumeBioFsyncFailure(void);
int aofFsyncInProgress(void);
/* Set when reply blocking turns on: the next flush is synchronous, see
 * aofSyncNextFlush(). */
static int aof_sync_next_flush = 0;

/* ----------------------------------------------------------------------------
 * AOF Manifest file implementation.
 *
 * The following code implements the read/write logic of AOF manifest file, which
 * is used to track and manage all AOF files.
 *
 * Append-only files consist of three types:
 *
 * BASE: Represents a server snapshot from the time of last AOF rewrite. The manifest
 * file contains at most a single BASE file, which will always be the first file in the
 * list.
 *
 * INCR: Represents all write commands executed by the server following the last successful
 * AOF rewrite. In some cases it is possible to have several ordered INCR files. For
 * example:
 *   - During an on-going AOF rewrite
 *   - After an AOF rewrite was aborted/failed, and before the next one succeeded.
 *
 * HISTORY: After a successful rewrite, the previous BASE and INCR become HISTORY files.
 * They will be automatically removed unless garbage collection is disabled.
 *
 * The following is a possible AOF manifest file content:
 *
 * file appendonly.aof.2.base.rdb seq 2 type b
 * file appendonly.aof.1.incr.aof seq 1 type h
 * file appendonly.aof.2.incr.aof seq 2 type h
 * file appendonly.aof.3.incr.aof seq 3 type h
 * file appendonly.aof.4.incr.aof seq 4 type i
 * file appendonly.aof.5.incr.aof seq 5 type i
 * ------------------------------------------------------------------------- */

/* Naming rules. */
#define BASE_FILE_SUFFIX ".base"
#define INCR_FILE_SUFFIX ".incr"
#define RDB_FORMAT_SUFFIX ".rdb"
#define AOF_FORMAT_SUFFIX ".aof"
#define MANIFEST_NAME_SUFFIX ".manifest"
#define TEMP_FILE_NAME_PREFIX "temp-"

/* AOF manifest key. */
#define AOF_MANIFEST_KEY_FILE_NAME "file"
#define AOF_MANIFEST_KEY_FILE_SEQ "seq"
#define AOF_MANIFEST_KEY_FILE_TYPE "type"
#define AOF_MANIFEST_KEY_FILE_CHECKSUM "checksum"
#define AOF_MANIFEST_KEY_FILE_INTEGRITY "integrity"
#define AOF_MANIFEST_KEY_FILE_REPL_ALIGNED "repl-aligned"
#define AOF_MANIFEST_KEY_FILE_REPL_ID "repl-id"
#define AOF_MANIFEST_KEY_FILE_REPL_OFFSET "repl-offset"
#define AOF_MANIFEST_KEY_FILE_REPL_STREAM_DB "repl-stream-db"
#define AOF_MANIFEST_KEY_CHECKSUM "manifest-checksum"

/* Create an empty aofInfo. */
aofInfo *aofInfoCreate(void) {
    return zcalloc(sizeof(aofInfo));
}

/* Free the aofInfo structure (pointed to by ai) and its embedded file_name. */
void aofInfoFree(aofInfo *ai) {
    serverAssert(ai != NULL);
    if (ai->file_name) sdsfree(ai->file_name);
    zfree(ai);
}

/* Deep copy an aofInfo. */
aofInfo *aofInfoDup(aofInfo *orig) {
    serverAssert(orig != NULL);
    aofInfo *ai = aofInfoCreate();
    ai->file_name = sdsdup(orig->file_name);
    ai->file_seq = orig->file_seq;
    ai->file_type = orig->file_type;
    ai->integrity = orig->integrity;
    ai->has_checksum = orig->has_checksum;
    ai->last_checksum = orig->last_checksum;
    ai->repl_aligned = orig->repl_aligned;
    ai->repl_stream_db = orig->repl_stream_db;
    ai->has_repl = orig->has_repl;
    memcpy(ai->repl_id, orig->repl_id, sizeof(ai->repl_id));
    ai->repl_offset = orig->repl_offset;
    return ai;
}

static void aofInfoClearRepl(aofInfo *ai) {
    ai->has_repl = 0;
    ai->repl_id[0] = '\0';
    ai->repl_offset = 0;
}

static void aofInfoSetRepl(aofInfo *ai, const char *repl_id, long long offset, int db) {
    ai->has_repl = 1;
    memcpy(ai->repl_id, repl_id, CONFIG_RUN_ID_SIZE + 1);
    ai->repl_offset = offset;
    ai->repl_stream_db = db;
}

/* Format aofInfo as a string and it will be a line in the manifest.
 *
 * When update this format, make sure to update valkey-check-aof as well. */
sds aofInfoFormat(sds buf, aofInfo *ai) {
    sds filename_repr = NULL;

    if (sdsneedsrepr(ai->file_name)) filename_repr = sdscatrepr(sdsempty(), ai->file_name, sdslen(ai->file_name));

    sds ret = sdscatprintf(buf, "%s %s %s %lld %s %c", AOF_MANIFEST_KEY_FILE_NAME,
                           filename_repr ? filename_repr : ai->file_name, AOF_MANIFEST_KEY_FILE_SEQ, ai->file_seq,
                           AOF_MANIFEST_KEY_FILE_TYPE, ai->file_type);

    if (ai->integrity) ret = sdscatprintf(ret, " %s 1", AOF_MANIFEST_KEY_FILE_INTEGRITY);
    if (ai->has_checksum) {
        ret = sdscatprintf(ret, " %s %llu", AOF_MANIFEST_KEY_FILE_CHECKSUM, (unsigned long long)ai->last_checksum);
    }
    if (ai->repl_aligned) ret = sdscatprintf(ret, " %s 1", AOF_MANIFEST_KEY_FILE_REPL_ALIGNED);
    if (ai->has_repl) {
        ret = sdscatprintf(ret, " %s %s %s %lld", AOF_MANIFEST_KEY_FILE_REPL_ID, ai->repl_id,
                           AOF_MANIFEST_KEY_FILE_REPL_OFFSET, ai->repl_offset);
    }
    if (ai->repl_aligned || ai->has_repl) {
        ret = sdscatprintf(ret, " %s %d", AOF_MANIFEST_KEY_FILE_REPL_STREAM_DB, ai->repl_stream_db);
    }

    ret = sdscatlen(ret, "\n", 1);

    sdsfree(filename_repr);

    return ret;
}

/* Method to free AOF list elements. */
void aofListFree(void *item) {
    aofInfo *ai = (aofInfo *)item;
    aofInfoFree(ai);
}

/* Method to duplicate AOF list elements. */
void *aofListDup(void *item) {
    return aofInfoDup(item);
}

/* Create an empty aofManifest, which will be called in `aofLoadManifestFromDisk`. */
aofManifest *aofManifestCreate(void) {
    aofManifest *am = zcalloc(sizeof(aofManifest));
    am->incr_aof_list = listCreate();
    am->history_aof_list = listCreate();
    listSetFreeMethod(am->incr_aof_list, aofListFree);
    listSetDupMethod(am->incr_aof_list, aofListDup);
    listSetFreeMethod(am->history_aof_list, aofListFree);
    listSetDupMethod(am->history_aof_list, aofListDup);
    return am;
}

/* Free the aofManifest structure (pointed to by am) and its embedded members. */
void aofManifestFree(aofManifest *am) {
    if (am->base_aof_info) aofInfoFree(am->base_aof_info);
    if (am->incr_aof_list) listRelease(am->incr_aof_list);
    if (am->history_aof_list) listRelease(am->history_aof_list);
    zfree(am);
}

sds getAofManifestFileName(void) {
    return sdscatprintf(sdsempty(), "%s%s", server.aof_filename, MANIFEST_NAME_SUFFIX);
}

sds getTempAofManifestFileName(void) {
    return sdscatprintf(sdsempty(), "%s%s%s", TEMP_FILE_NAME_PREFIX, server.aof_filename, MANIFEST_NAME_SUFFIX);
}

/* Returns the string representation of aofManifest pointed to by am.
 *
 * The string is multiple lines separated by '\n', and each line represents
 * an AOF file.
 *
 * Each line is space delimited and contains at least 6 fields, as follows:
 * "file" [filename] "seq" [sequence] "type" [type] ["integrity" 1] ["checksum" [checksum]]
 *   ["repl-aligned" 1] ["repl-id" [id] "repl-offset" [offset]] ["repl-stream-db" [db]]
 *
 * Where "file", "seq" and "type" are keywords that describe the next value,
 * [filename] and [sequence] describe file name and order, and [type] is one
 * of 'b' (base), 'h' (history) or 'i' (incr). "integrity" marks a file written
 * with integrity headers. A base can have a [checksum]: the running checksum when
 * the rewrite that created it started, which the first INCR file continues from.
 * "repl-aligned" marks an INCR file containing replication-stream bytes starting
 * in "repl-stream-db"; "repl-id" and "repl-offset" record the replication start
 * position of an aligned INCR file. BASE files carry their own snapshot position.
 *
 * The base file, if exists, will always be first, followed by history files,
 * and incremental files. If any file uses integrity, a last line holds the
 * checksum of the lines before it.
 */
sds getAofManifestAsString(aofManifest *am) {
    serverAssert(am != NULL);

    sds buf = sdsempty();
    listNode *ln;
    listIter li;
    int integrity = 0;

    /* 1. Add BASE File information, it is always at the beginning
     * of the manifest file. */
    if (am->base_aof_info) {
        buf = aofInfoFormat(buf, am->base_aof_info);
        integrity |= am->base_aof_info->integrity || am->base_aof_info->has_checksum;
    }

    /* 2. Add HISTORY type AOF information. */
    listRewind(am->history_aof_list, &li);
    while ((ln = listNext(&li)) != NULL) {
        aofInfo *ai = (aofInfo *)ln->value;
        buf = aofInfoFormat(buf, ai);
        integrity |= ai->integrity || ai->has_checksum;
    }

    /* 3. Add INCR type AOF information. */
    listRewind(am->incr_aof_list, &li);
    while ((ln = listNext(&li)) != NULL) {
        aofInfo *ai = (aofInfo *)ln->value;
        buf = aofInfoFormat(buf, ai);
        integrity |= ai->integrity || ai->has_checksum;
    }

    if (integrity) {
        uint64_t checksum = crc64(0, (unsigned char *)buf, sdslen(buf));
        buf = sdscatprintf(buf, "# %s: %llu\n", AOF_MANIFEST_KEY_CHECKSUM, (unsigned long long)checksum);
    }

    return buf;
}

/* Check whether `path` exists as a directory (`expect_dir != 0`) or regular
 * file (`expect_dir == 0`).
 * Returns:
 *   1 if `path` exists and matches the expected type,
 *   0 if `path` does not exist (ENOENT) or has a different type (setting
 *     `*is_wrong_type = 1` when non-NULL),
 *  -1 on any stat() error other than ENOENT (errno is preserved). */
static int aofCheckPathExists(const char *path, int expect_dir, int *is_wrong_type) {
    struct valkey_stat sb;
    if (is_wrong_type) *is_wrong_type = 0;
    if (valkey_stat(path, &sb) == -1) {
        if (errno == ENOENT) return 0;
        return -1;
    }
    int match = expect_dir ? S_ISDIR(sb.st_mode) : S_ISREG(sb.st_mode);
    if (!match && is_wrong_type) *is_wrong_type = 1;
    return match ? 1 : 0;
}

/* Load the manifest information from the disk to `server.aof_manifest`
 * when the server starts.
 *
 * During loading, this function does strict error checking and will abort
 * the entire server process on error (I/O error, invalid format, etc.)
 *
 * If the AOF directory or manifest file do not exist, this will be ignored
 * in order to support seamless upgrades from previous versions which did not
 * use them.
 */
void aofLoadManifestFromDisk(void) {
    server.aof_manifest = aofManifestCreate();
    int dir_res = aofCheckPathExists(server.aof_dirname, 1, NULL);
    if (dir_res == -1) {
        if (server.aof_state == AOF_ON) {
            serverLog(LL_WARNING, "Fatal error: can't stat the AOF directory %s: %s", server.aof_dirname,
                      strerror(errno));
            exit(1);
        }
        serverLog(LL_WARNING, "Can't stat the AOF directory %s: %s", server.aof_dirname, strerror(errno));
        return;
    }
    if (dir_res == 0) {
        serverLog(LL_DEBUG, "The AOF directory %s doesn't exist", server.aof_dirname);
        return;
    }

    sds am_name = getAofManifestFileName();
    sds am_filepath = makePath(server.aof_dirname, am_name);
    int wrong_type = 0;
    int file_res = aofCheckPathExists(am_filepath, 0, &wrong_type);
    if (file_res == -1) {
        if (server.aof_state == AOF_ON) {
            serverLog(LL_WARNING, "Fatal error: can't stat the AOF manifest file %s: %s", am_filepath, strerror(errno));
            sdsfree(am_name);
            sdsfree(am_filepath);
            exit(1);
        }
        serverLog(LL_WARNING, "Can't stat the AOF manifest file %s: %s", am_filepath, strerror(errno));
        sdsfree(am_name);
        sdsfree(am_filepath);
        return;
    }
    if (wrong_type) {
        if (server.aof_state == AOF_ON) {
            serverLog(LL_WARNING, "Fatal error: the AOF manifest file %s is not a regular file", am_filepath);
            sdsfree(am_name);
            sdsfree(am_filepath);
            exit(1);
        }
        serverLog(LL_WARNING, "The AOF manifest file %s is not a regular file", am_filepath);
        sdsfree(am_name);
        sdsfree(am_filepath);
        return;
    }
    if (file_res == 0) {
        serverLog(LL_DEBUG, "The AOF manifest file %s doesn't exist", am_name);
        sdsfree(am_name);
        sdsfree(am_filepath);
        return;
    }

    aofManifest *am = aofLoadManifestFromFile(am_filepath, NULL);
    if (am) aofManifestFreeAndUpdate(am);
    sdsfree(am_name);
    sdsfree(am_filepath);
}

/* Parses exactly len decimal digits into a uint64_t. Returns 1 on success, or 0 if
 * the string is empty, has other characters, or overflows. */
int aofParseUint64(const char *s, size_t len, uint64_t *out) {
    uint64_t v = 0;
    if (len == 0) return 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') return 0;
        unsigned d = s[i] - '0';
        if (v > (UINT64_MAX - d) / 10) return 0;
        v = v * 10 + d;
    }
    *out = v;
    return 1;
}

/* Parses the manifest checksum line, allowing whitespace around the key and the
 * value. Returns 0 if the line isn't one, 1 if it is and sets *checksum, or -1
 * if it is but the value is malformed. */
static int aofParseManifestChecksumLine(const char *line, uint64_t *checksum) {
    size_t keylen = strlen(AOF_MANIFEST_KEY_CHECKSUM);
    const char *p = line;
    if (*p++ != '#') return 0;
    p += strspn(p, " \t");
    if (strncasecmp(p, AOF_MANIFEST_KEY_CHECKSUM, keylen)) return 0;
    p += keylen;
    p += strspn(p, " \t");
    if (*p++ != ':') return 0;
    p += strspn(p, " \t");
    size_t len = strspn(p, "0123456789");
    if (p[len + strspn(p + len, " \t\r\n")] != '\0') return -1;
    return aofParseUint64(p, len, checksum) ? 1 : -1;
}

static int aofNameHasSuffix(sds name, const char *suffix) {
    size_t name_len = sdslen(name);
    size_t suffix_len = strlen(suffix);
    return name_len >= suffix_len && memcmp(name + name_len - suffix_len, suffix, suffix_len) == 0;
}

/* Generic manifest loading function, used in `aofLoadManifestFromDisk` and valkey-check-aof tool.
 *
 * If checksum_mismatch is not NULL, a manifest checksum that doesn't match the
 * manifest, or is missing, sets *checksum_mismatch instead of failing. */
#define MANIFEST_MAX_LINE 1024
aofManifest *aofLoadManifestFromFile(sds am_filepath, int *checksum_mismatch) {
    const char *err = NULL;
    long long maxseq = 0;

    aofManifest *am = aofManifestCreate();
    FILE *fp = fopen(am_filepath, "r");
    if (fp == NULL) {
        serverLog(LL_WARNING,
                  "Fatal error: can't open the AOF manifest "
                  "file %s for reading: %s",
                  am_filepath, strerror(errno));
        aofManifestFree(am);
        exit(1);
    }

    char buf[MANIFEST_MAX_LINE + 1];
    sds *argv = NULL;
    int argc;
    aofInfo *ai = NULL;

    sds line = NULL;
    int linenum = 0;
    uint64_t calculated_checksum = 0;
    int saw_integrity = 0;
    int saw_manifest_checksum = 0;
    if (checksum_mismatch) *checksum_mismatch = 0;

    while (1) {
        if (fgets(buf, MANIFEST_MAX_LINE + 1, fp) == NULL) {
            if (feof(fp)) {
                if (linenum == 0) {
                    err = "Found an empty AOF manifest";
                    goto loaderr;
                } else {
                    break;
                }
            } else {
                err = "Read AOF manifest failed";
                goto loaderr;
            }
        }

        linenum++;

        uint64_t file_checksum;
        int checksum_line = 0;
        if (server.aof_integrity_check && !saw_manifest_checksum) {
            checksum_line = aofParseManifestChecksumLine(buf, &file_checksum);
        }
        if (checksum_line) {
            saw_manifest_checksum = 1;
            if (checksum_line == -1 || calculated_checksum != file_checksum) {
                if (checksum_mismatch) {
                    *checksum_mismatch = 1;
                    continue;
                }
                line = sdstrim(sdsnew(buf), " \t\r\n");
                if (checksum_line == -1) {
                    err = "Invalid AOF manifest checksum";
                } else {
                    serverLog(LL_WARNING, "AOF manifest checksum calculated %llu, expected %llu",
                              (unsigned long long)calculated_checksum, (unsigned long long)file_checksum);
                    err = "AOF manifest checksum mismatch. If the manifest was edited on purpose, "
                          "use valkey-check-aof --fix to update its checksum";
                }
                goto loaderr;
            }
            continue;
        }
        if (saw_manifest_checksum) {
            /* The checksum doesn't cover anything after it. */
            if (buf[strspn(buf, " \t\r\n")] != '\0') {
                line = sdstrim(sdsnew(buf), " \t\r\n");
                err = "Unexpected content after the AOF manifest checksum";
                goto loaderr;
            }
            continue;
        }

        if (server.aof_integrity_check) {
            calculated_checksum = crc64(calculated_checksum, (unsigned char *)buf, strlen(buf));
        }

        /* Skip comments lines */
        if (buf[0] == '#') continue;

        if (strchr(buf, '\n') == NULL) {
            err = "The AOF manifest file contains too long line";
            goto loaderr;
        }

        line = sdstrim(sdsnew(buf), " \t\r\n");
        if (!sdslen(line)) {
            err = "Invalid AOF manifest file format";
            goto loaderr;
        }

        argv = sdssplitargs(line, &argc);
        /* 'argc < 6' was done for forward compatibility. */
        if (argv == NULL || argc < 6 || (argc % 2)) {
            err = "Invalid AOF manifest file format";
            goto loaderr;
        }

        ai = aofInfoCreate();
        int seen_repl_aligned = 0, seen_repl_id = 0, seen_repl_offset = 0, seen_repl_stream_db = 0;
        for (int i = 0; i < argc; i += 2) {
            if (!strcasecmp(argv[i], AOF_MANIFEST_KEY_FILE_NAME)) {
                if (ai->file_name) {
                    err = "Duplicate file key in AOF manifest";
                    goto loaderr;
                }
                ai->file_name = sdsnew(argv[i + 1]);
                if (!pathIsBaseName(ai->file_name)) {
                    err = "File can't be a path, just a filename";
                    goto loaderr;
                }
            } else if (!strcasecmp(argv[i], AOF_MANIFEST_KEY_FILE_SEQ)) {
                ai->file_seq = atoll(argv[i + 1]);
            } else if (!strcasecmp(argv[i], AOF_MANIFEST_KEY_FILE_TYPE)) {
                ai->file_type = (argv[i + 1])[0];
            } else if (!strcasecmp(argv[i], AOF_MANIFEST_KEY_FILE_INTEGRITY)) {
                if (strcmp(argv[i + 1], "0") && strcmp(argv[i + 1], "1")) {
                    err = "Invalid integrity value in AOF manifest";
                    goto loaderr;
                }
                ai->integrity = argv[i + 1][0] == '1';
                saw_integrity |= ai->integrity;
            } else if (!strcasecmp(argv[i], AOF_MANIFEST_KEY_FILE_CHECKSUM)) {
                if (!aofParseUint64(argv[i + 1], sdslen(argv[i + 1]), &ai->last_checksum)) {
                    err = "Invalid checksum in AOF manifest";
                    goto loaderr;
                }
                ai->has_checksum = 1;
                saw_integrity = 1;
            } else if (!strcasecmp(argv[i], AOF_MANIFEST_KEY_FILE_REPL_ALIGNED)) {
                if (seen_repl_aligned) {
                    err = "Duplicate repl-aligned in AOF manifest";
                    goto loaderr;
                }
                if (strcmp(argv[i + 1], "0") && strcmp(argv[i + 1], "1")) {
                    err = "Invalid repl-aligned value in AOF manifest";
                    goto loaderr;
                }
                ai->repl_aligned = argv[i + 1][0] == '1';
                seen_repl_aligned = 1;
            } else if (!strcasecmp(argv[i], AOF_MANIFEST_KEY_FILE_REPL_ID)) {
                if (seen_repl_id) {
                    err = "Duplicate repl-id in AOF manifest";
                    goto loaderr;
                }
                if (sdslen(argv[i + 1]) != CONFIG_RUN_ID_SIZE) {
                    err = "Invalid repl-id in AOF manifest";
                    goto loaderr;
                }
                for (size_t k = 0; k < CONFIG_RUN_ID_SIZE; k++) {
                    if (!isxdigit((unsigned char)argv[i + 1][k])) {
                        err = "Invalid repl-id in AOF manifest";
                        goto loaderr;
                    }
                }
                memcpy(ai->repl_id, argv[i + 1], CONFIG_RUN_ID_SIZE);
                ai->repl_id[CONFIG_RUN_ID_SIZE] = '\0';
                seen_repl_id = 1;
            } else if (!strcasecmp(argv[i], AOF_MANIFEST_KEY_FILE_REPL_OFFSET)) {
                if (seen_repl_offset) {
                    err = "Duplicate repl-offset in AOF manifest";
                    goto loaderr;
                }
                if (!string2ll(argv[i + 1], sdslen(argv[i + 1]), &ai->repl_offset) || ai->repl_offset < 0) {
                    err = "Invalid repl-offset in AOF manifest";
                    goto loaderr;
                }
                seen_repl_offset = 1;
            } else if (!strcasecmp(argv[i], AOF_MANIFEST_KEY_FILE_REPL_STREAM_DB)) {
                if (seen_repl_stream_db) {
                    err = "Duplicate repl-stream-db in AOF manifest";
                    goto loaderr;
                }
                long long db = -1;
                if (!string2ll(argv[i + 1], sdslen(argv[i + 1]), &db) || db < 0 || db > INT_MAX) {
                    err = "Invalid repl-stream-db in AOF manifest";
                    goto loaderr;
                }
                ai->repl_stream_db = (int)db;
                seen_repl_stream_db = 1;
            }
            /* else if (!strcasecmp(argv[i], AOF_MANIFEST_KEY_OTHER)) {} */
        }

        /* We have to make sure we load all the information. */
        if (!ai->file_name || !ai->file_seq || !ai->file_type) {
            err = "Invalid AOF manifest file format";
            goto loaderr;
        }
        if (seen_repl_id != seen_repl_offset) {
            err = "Incomplete replication metadata in AOF manifest";
            goto loaderr;
        }
        ai->has_repl = seen_repl_id;
        if (ai->repl_aligned && !seen_repl_stream_db) {
            err = "Missing repl-stream-db for repl-aligned AOF manifest entry";
            goto loaderr;
        }
        if (!ai->repl_aligned && ai->has_repl != seen_repl_stream_db) {
            err = "Incomplete replication metadata in AOF manifest";
            goto loaderr;
        }

        sdsfreesplitres(argv, argc);
        argv = NULL;

        if (ai->file_type == AOF_FILE_TYPE_BASE) {
            if (ai->repl_aligned) {
                err = "repl-aligned is not valid on a base AOF manifest entry";
                goto loaderr;
            }
            if (ai->has_repl) {
                err = "Replication metadata is not valid on a base AOF manifest entry";
                goto loaderr;
            }
            if (am->base_aof_info) {
                err = "Found duplicate base file information";
                goto loaderr;
            }
            am->base_aof_info = ai;
            if (ai->file_seq > am->curr_base_file_seq) am->curr_base_file_seq = ai->file_seq;
        } else if (ai->file_type == AOF_FILE_TYPE_HIST) {
            listAddNodeTail(am->history_aof_list, ai);
            /* Advance sequence counters past history entries so newly allocated
             * files on startup cannot collide with history files that
             * aofDelHistoryFiles() is about to unlink. */
            if (aofNameHasSuffix(ai->file_name, INCR_FILE_SUFFIX AOF_FORMAT_SUFFIX)) {
                if (ai->file_seq > am->curr_incr_file_seq) am->curr_incr_file_seq = ai->file_seq;
            } else if (aofNameHasSuffix(ai->file_name, BASE_FILE_SUFFIX AOF_FORMAT_SUFFIX) ||
                       aofNameHasSuffix(ai->file_name, BASE_FILE_SUFFIX RDB_FORMAT_SUFFIX)) {
                if (ai->file_seq > am->curr_base_file_seq) am->curr_base_file_seq = ai->file_seq;
            }
        } else if (ai->file_type == AOF_FILE_TYPE_INCR) {
            if (!ai->repl_aligned && ai->has_repl) {
                err = "Replication metadata requires repl-aligned 1 on INCR AOF manifest entry";
                goto loaderr;
            }
            if (ai->file_seq <= maxseq) {
                err = "Found a non-monotonic sequence number";
                goto loaderr;
            }
            listAddNodeTail(am->incr_aof_list, ai);
            if (ai->file_seq > am->curr_incr_file_seq) am->curr_incr_file_seq = ai->file_seq;
            maxseq = ai->file_seq;
        } else {
            err = "Unknown AOF file type";
            goto loaderr;
        }

        sdsfree(line);
        line = NULL;
        ai = NULL;
    }

    if (server.aof_integrity_check && saw_integrity && !saw_manifest_checksum) {
        if (checksum_mismatch) {
            *checksum_mismatch = 1;
        } else {
            err = "Missing AOF manifest checksum. If the manifest was edited on purpose, "
                  "use valkey-check-aof --fix to update its checksum";
            goto loaderr;
        }
    }

    fclose(fp);
    return am;

loaderr:
    /* Sanitizer suppression: may report a false positive if we goto loaderr
     * and exit(1) without freeing these allocations. */
    if (argv) sdsfreesplitres(argv, argc);
    if (ai) aofInfoFree(ai);

    serverLog(LL_WARNING, "\n*** FATAL AOF MANIFEST FILE ERROR ***\n");
    if (line) {
        serverLog(LL_WARNING, "Reading the manifest file, at line %d\n", linenum);
        serverLog(LL_WARNING, ">>> '%s'\n", line);
        sdsfree(line);
    }
    serverLog(LL_WARNING, "%s\n", err);
    if (am) aofManifestFree(am);
    if (fp) fclose(fp);
    exit(1);
}

/* Deep copy an aofManifest from orig.
 *
 * In `backgroundRewriteDoneHandler` and `openNewIncrAofForAppend`, we will
 * first deep copy a temporary AOF manifest from the `server.aof_manifest` and
 * try to modify it. Once everything is modified, we will atomically make the
 * `server.aof_manifest` point to this temporary aof_manifest.
 */
aofManifest *aofManifestDup(aofManifest *orig) {
    serverAssert(orig != NULL);
    aofManifest *am = zcalloc(sizeof(aofManifest));

    am->curr_base_file_seq = orig->curr_base_file_seq;
    am->curr_incr_file_seq = orig->curr_incr_file_seq;
    am->dirty = orig->dirty;

    if (orig->base_aof_info) {
        am->base_aof_info = aofInfoDup(orig->base_aof_info);
    }

    am->incr_aof_list = listDup(orig->incr_aof_list);
    am->history_aof_list = listDup(orig->history_aof_list);
    serverAssert(am->incr_aof_list != NULL);
    serverAssert(am->history_aof_list != NULL);
    return am;
}

/* Change the `server.aof_manifest` pointer to 'am' and free the previous
 * one if we have. */
void aofManifestFreeAndUpdate(aofManifest *am) {
    serverAssert(am != NULL);
    if (server.aof_manifest) aofManifestFree(server.aof_manifest);
    server.aof_manifest = am;
}

/* Called in `backgroundRewriteDoneHandler` to get a new BASE file
 * name, and mark the previous (if we have) BASE file as HISTORY type.
 *
 * BASE file naming rules: `server.aof_filename`.seq.base.format
 *
 * for example:
 *  appendonly.aof.1.base.aof  (server.aof_use_rdb_preamble is no)
 *  appendonly.aof.1.base.rdb  (server.aof_use_rdb_preamble is yes)
 */
sds getNewBaseFileNameAndMarkPreAsHistory(aofManifest *am, int aof_use_rdb_preamble) {
    serverAssert(am != NULL);
    if (am->base_aof_info) {
        serverAssert(am->base_aof_info->file_type == AOF_FILE_TYPE_BASE);
        am->base_aof_info->file_type = AOF_FILE_TYPE_HIST;
        listAddNodeHead(am->history_aof_list, am->base_aof_info);
    }

    char *format_suffix = aof_use_rdb_preamble ? RDB_FORMAT_SUFFIX : AOF_FORMAT_SUFFIX;

    aofInfo *ai = aofInfoCreate();
    ai->file_name = sdscatprintf(sdsempty(), "%s.%lld%s%s", server.aof_filename, ++am->curr_base_file_seq,
                                 BASE_FILE_SUFFIX, format_suffix);
    ai->file_seq = am->curr_base_file_seq;
    ai->file_type = AOF_FILE_TYPE_BASE;
    am->base_aof_info = ai;
    am->dirty = 1;
    return am->base_aof_info->file_name;
}

/* Get a new INCR type AOF name.
 *
 * INCR AOF naming rules: `server.aof_filename`.seq.incr.aof
 *
 * for example:
 *  appendonly.aof.1.incr.aof
 */
sds getNewIncrAofName(aofManifest *am) {
    aofInfo *ai = aofInfoCreate();
    ai->file_type = AOF_FILE_TYPE_INCR;
    ai->integrity = server.aof_integrity_check;
    ai->file_name = sdscatprintf(sdsempty(), "%s.%lld%s%s", server.aof_filename, ++am->curr_incr_file_seq,
                                 INCR_FILE_SUFFIX, AOF_FORMAT_SUFFIX);
    ai->file_seq = am->curr_incr_file_seq;
    listAddNodeTail(am->incr_aof_list, ai);
    am->dirty = 1;
    return ai->file_name;
}

/* Get temp INCR type AOF name. */
sds getTempIncrAofName(void) {
    return sdscatprintf(sdsempty(), "%s%s%s", TEMP_FILE_NAME_PREFIX, server.aof_filename, INCR_FILE_SUFFIX);
}

/* Get the last INCR AOF name or create a new one. */
sds getLastIncrAofName(aofManifest *am) {
    serverAssert(am != NULL);

    /* If 'incr_aof_list' is empty, just create a new one. */
    if (!listLength(am->incr_aof_list)) {
        return getNewIncrAofName(am);
    }

    /* Or return the last one. */
    listNode *lastnode = listLast(am->incr_aof_list);
    aofInfo *ai = listNodeValue(lastnode);
    return ai->file_name;
}

/* Called in `backgroundRewriteDoneHandler`. when AOFRW success, This
 * function will change the AOF file type in 'incr_aof_list' from
 * AOF_FILE_TYPE_INCR to AOF_FILE_TYPE_HIST, and move them to the
 * 'history_aof_list'.
 */
void markRewrittenIncrAofAsHistory(aofManifest *am) {
    serverAssert(am != NULL);
    if (!listLength(am->incr_aof_list)) {
        return;
    }

    listNode *ln;
    listIter li;

    listRewindTail(am->incr_aof_list, &li);

    /* "server.aof_fd != -1" means AOF enabled, then we must skip the
     * last AOF, because this file is our currently writing. */
    if (server.aof_fd != -1) {
        ln = listNext(&li);
        serverAssert(ln != NULL);
    }

    /* Move aofInfo from 'incr_aof_list' to 'history_aof_list'. */
    while ((ln = listNext(&li)) != NULL) {
        aofInfo *ai = (aofInfo *)ln->value;
        serverAssert(ai->file_type == AOF_FILE_TYPE_INCR);

        aofInfo *hai = aofInfoDup(ai);
        hai->file_type = AOF_FILE_TYPE_HIST;
        listAddNodeHead(am->history_aof_list, hai);
        listDelNode(am->incr_aof_list, ln);
    }

    am->dirty = 1;
}

/* Called in `backgroundRewriteDoneHandler` and `restartAOFWithSyncRdb` before
 * the manifest is persisted. With aof-disable-auto-gc, HISTORY files are kept
 * for an external tool, which deletes them once it has copied them. Drop the
 * HISTORY entries whose file no longer exists, so the manifest doesn't grow
 * with every rewrite.
 * Only a missing file (ENOENT) drops the entry, so a transient stat error
 * never loses track of a file that is still there. */
static void aofPruneMissingHistoryFiles(aofManifest *am) {
    serverAssert(am != NULL);
    listNode *ln;
    listIter li;
    struct valkey_stat sb;

    listRewind(am->history_aof_list, &li);
    while ((ln = listNext(&li)) != NULL) {
        aofInfo *ai = (aofInfo *)ln->value;
        sds aof_filepath = makePath(server.aof_dirname, ai->file_name);
        if (valkey_stat(aof_filepath, &sb) == -1 && errno == ENOENT) {
            serverLog(LL_NOTICE, "Dropping the missing history file %s from the manifest", ai->file_name);
            listDelNode(am->history_aof_list, ln);
            am->dirty = 1;
        }
        sdsfree(aof_filepath);
    }
}

/* Write the formatted manifest string to disk. When 'exit_on_post_rename_err'
 * is true (callers whose active AOF file set changed), a directory fsync
 * failure after rename(2) fail-stops immediately so callers never unlink files
 * now referenced by the published manifest. */
static int writeAofManifestFileInternal(sds buf, bool exit_on_post_rename_err) {
    int ret = C_OK;
    int saved_errno = 0;
    ssize_t nwritten;
    int len;

    sds am_name = getAofManifestFileName();
    sds am_filepath = makePath(server.aof_dirname, am_name);
    sds tmp_am_name = getTempAofManifestFileName();
    sds tmp_am_filepath = makePath(server.aof_dirname, tmp_am_name);

    int fd = open(tmp_am_filepath, O_WRONLY | O_TRUNC | O_CREAT, 0666);
    if (fd == -1) {
        saved_errno = errno;
        serverLog(LL_WARNING, "Can't open the AOF manifest file %s: %s", tmp_am_name, strerror(saved_errno));

        ret = C_ERR;
        goto cleanup;
    }

    len = sdslen(buf);
    while (len) {
        nwritten = write(fd, buf, len);

        if (nwritten < 0) {
            if (errno == EINTR) continue;

            saved_errno = errno;
            serverLog(LL_WARNING, "Error trying to write the temporary AOF manifest file %s: %s", tmp_am_name,
                      strerror(saved_errno));

            ret = C_ERR;
            goto cleanup;
        }

        len -= nwritten;
        buf += nwritten;
    }

    if (valkey_fsync(fd) == -1) {
        saved_errno = errno;
        serverLog(LL_WARNING, "Fail to fsync the temp AOF file %s: %s.", tmp_am_name, strerror(saved_errno));

        ret = C_ERR;
        goto cleanup;
    }

    /* Sync the AOF directory before publishing the new manifest so any newly
     * created or renamed AOF files it references are durable before rename(). */
    if (fsyncFileDir(am_filepath) == -1) {
        saved_errno = errno;
        serverLog(LL_WARNING, "Fail to fsync AOF directory %s before manifest rename: %s.", am_filepath,
                  strerror(saved_errno));

        ret = C_ERR;
        goto cleanup;
    }

    if (rename(tmp_am_filepath, am_filepath) != 0) {
        saved_errno = errno;
        serverLog(LL_WARNING, "Error trying to rename the temporary AOF manifest file %s into %s: %s", tmp_am_name,
                  am_name, strerror(saved_errno));

        ret = C_ERR;
        goto cleanup;
    }

    /* Sync the AOF directory so the renamed manifest entry is durable. */
    if (fsyncFileDir(am_filepath) == -1) {
        saved_errno = errno;
        if (exit_on_post_rename_err) {
            serverLog(LL_WARNING,
                      "Fatal error: failed to fsync AOF directory %s after publishing manifest: %s. "
                      "Exiting to preserve both old and new AOF files on disk.",
                      am_filepath, strerror(saved_errno));
            close(fd);
            sdsfree(am_name);
            sdsfree(am_filepath);
            sdsfree(tmp_am_name);
            sdsfree(tmp_am_filepath);
            exit(1);
        }
        serverLog(LL_WARNING, "Fail to fsync AOF directory %s: %s.", am_filepath, strerror(saved_errno));

        ret = C_ERR;
        goto cleanup;
    }

cleanup:
    if (fd != -1) close(fd);
    sdsfree(am_name);
    sdsfree(am_filepath);
    sdsfree(tmp_am_name);
    sdsfree(tmp_am_filepath);
    if (ret == C_ERR) errno = saved_errno;
    return ret;
}

int writeAofManifestFile(sds buf) {
    return writeAofManifestFileInternal(buf, false);
}

/* Persist the aofManifest information pointed to by am to disk. */
static int persistAofManifestInternal(aofManifest *am, bool exit_on_post_rename_err) {
    if (am->dirty == 0) {
        return C_OK;
    }

    sds amstr = getAofManifestAsString(am);
    int ret = writeAofManifestFileInternal(amstr, exit_on_post_rename_err);
    int saved_errno = errno;
    sdsfree(amstr);
    if (ret == C_OK) {
        am->dirty = 0;
    } else {
        errno = saved_errno;
    }
    return ret;
}

int persistAofManifest(aofManifest *am) {
    return persistAofManifestInternal(am, false);
}

static int aofFsyncFdRetry(int fd) {
    int res;
    do {
        res = fsyncFile(fd);
    } while (res == -1 && errno == EINTR);
    return res;
}

/* Called in `loadAppendOnlyFiles` when we upgrade from an old version of the server.
 *
 * 1) Create AOF directory use 'server.aof_dirname' as the name.
 * 2) Use 'server.aof_filename' to construct a BASE type aofInfo and add it to
 *    aofManifest, then persist the manifest file to AOF directory.
 * 3) Move the old AOF file (server.aof_filename) to AOF directory.
 *
 * If any of the above steps fails or crash occurs, this will not cause any
 * problems, and the server will retry the upgrade process when it restarts.
 */
void aofUpgradePrepare(aofManifest *am) {
    sds migrated_path = makePath(server.aof_dirname, server.aof_filename);
    int migrated_res = aofCheckPathExists(migrated_path, 0, NULL);
    if (migrated_res == -1) {
        serverLog(LL_WARNING, "Fatal error: can't stat the AOF file %s: %s", migrated_path, strerror(errno));
        sdsfree(migrated_path);
        exit(1);
    }
    sdsfree(migrated_path);
    serverAssert(migrated_res == 0);

    /* Create AOF directory use 'server.aof_dirname' as the name. */
    if (dirCreateIfMissing(server.aof_dirname) == -1) {
        serverLog(LL_WARNING, "Can't open or create append-only dir %s: %s", server.aof_dirname, strerror(errno));
        exit(1);
    }

    /* Manually construct a BASE type aofInfo and add it to aofManifest. */
    if (am->base_aof_info) aofInfoFree(am->base_aof_info);
    aofInfo *ai = aofInfoCreate();
    ai->file_name = sdsnew(server.aof_filename);
    ai->file_seq = 1;
    ai->file_type = AOF_FILE_TYPE_BASE;
    am->base_aof_info = ai;
    am->curr_base_file_seq = 1;
    am->dirty = 1;

    /* Persist the manifest file to AOF directory. */
    if (persistAofManifest(am) != C_OK) {
        exit(1);
    }

    /* Move the old AOF file to AOF directory. */
    sds aof_filepath = makePath(server.aof_dirname, server.aof_filename);
    if (rename(server.aof_filename, aof_filepath) == -1) {
        serverLog(LL_WARNING, "Error trying to move the old AOF file %s into dir %s: %s", server.aof_filename,
                  server.aof_dirname, strerror(errno));
        sdsfree(aof_filepath);
        exit(1);
    }
    sdsfree(aof_filepath);

    serverLog(LL_NOTICE, "Successfully migrated an old-style AOF file (%s) into the AOF directory (%s).",
              server.aof_filename, server.aof_dirname);
}

/* When AOFRW success, the previous BASE and INCR AOFs will
 * become HISTORY type and be moved into 'history_aof_list'.
 *
 * The function will traverse the 'history_aof_list' and submit
 * the delete task to the bio thread.
 */
int aofDelHistoryFiles(void) {
    if (server.aof_manifest == NULL || server.aof_disable_auto_gc == 1 ||
        !listLength(server.aof_manifest->history_aof_list)) {
        return C_OK;
    }

    listNode *ln;
    listIter li;

    listRewind(server.aof_manifest->history_aof_list, &li);
    while ((ln = listNext(&li)) != NULL) {
        aofInfo *ai = (aofInfo *)ln->value;
        serverAssert(ai->file_type == AOF_FILE_TYPE_HIST);
        sds aof_filepath = makePath(server.aof_dirname, ai->file_name);
        if (bg_unlink(aof_filepath) == 0) {
            serverLog(LL_NOTICE, "Removing the history file %s in the background", ai->file_name);
        } else if (errno == ENOENT) {
            /* Already removed externally, only drop it from the manifest. */
            serverLog(LL_NOTICE, "Dropping the missing history file %s from the manifest", ai->file_name);
        } else {
            serverLog(LL_WARNING, "Failed to remove the history file %s: %s", ai->file_name, strerror(errno));
        }
        sdsfree(aof_filepath);
        listDelNode(server.aof_manifest->history_aof_list, ln);
    }

    server.aof_manifest->dirty = 1;
    return persistAofManifest(server.aof_manifest);
}

/* Used to clean up temp INCR AOF when AOFRW fails. */
void aofDelTempIncrAofFile(void) {
    sds aof_filename = getTempIncrAofName();
    sds aof_filepath = makePath(server.aof_dirname, aof_filename);
    serverLog(LL_NOTICE, "Removing the temp incr aof file %s in the background", aof_filename);
    bg_unlink(aof_filepath);
    sdsfree(aof_filepath);
    sdsfree(aof_filename);
}

/* Returns whether the base and every INCR file were written with integrity. */
static int aofManifestAllIntegrity(aofManifest *am) {
    if (am->base_aof_info && !am->base_aof_info->integrity) return 0;
    listIter li;
    listNode *ln;
    listRewind(am->incr_aof_list, &li);
    while ((ln = listNext(&li)) != NULL) {
        if (!((aofInfo *)ln->value)->integrity) return 0;
    }
    return 1;
}

/* A downgrade rewrite must remove replica-only commands from active INCRs,
 * even if alignment has since been suspended. */
bool aofManifestHasReplAligned(aofManifest *am) {
    if (!am) return false;
    listIter li;
    listNode *ln;
    listRewind(am->incr_aof_list, &li);
    while ((ln = listNext(&li)) != NULL) {
        aofInfo *ai = (aofInfo *)ln->value;
        if (ai->repl_aligned) return true;
    }
    return false;
}

/* Returns true when the current AOF files on disk need a rewrite to match the
 * active integrity or replication-alignment configuration. */
static bool aofConfigNeedsRewrite(void) {
    if (!server.aof_manifest) return false;
    if (server.aof_integrity_check && !aofManifestAllIntegrity(server.aof_manifest)) return true;
    if (!server.aof_replication_alignment && aofManifestHasReplAligned(server.aof_manifest)) return true;
    return false;
}

/* Called once a manifest persistence supersedes a deferred in-place leave. */
static void aofClearPendingReplAlignmentLeave(void) {
    if (!server.aof_repl_alignment_leave_pending) return;
    server.aof_repl_alignment_leave_pending = false;
    server.aof_repl_alignment_last_retry_ms = 0;
    if (sdslen(server.aof_retry_buf) == 0 && sdslen(server.aof_buf) == 0 && server.aof_last_write_status == C_ERR) {
        serverLog(LL_NOTICE, "AOF write error looks solved. The server can write again.");
        server.aof_last_write_status = C_OK;
    }
}

/* Called after `loadDataFromDisk` when the server starts. If `server.aof_state` is
 * 'AOF_ON', It will do three things:
 * 1. Force create a BASE file when the server starts with an empty dataset
 * 2. Open the last opened INCR type AOF for writing, If not, create a new one
 * 3. Synchronously update the manifest file to the disk
 *
 * If any of the above steps fails, the server process will exit.
 */
void aofOpenIfNeededOnServerStart(void) {
    if (server.aof_state != AOF_ON) {
        return;
    }

    serverAssert(server.aof_manifest != NULL);
    serverAssert(server.aof_fd == -1);

    if (dirCreateIfMissing(server.aof_dirname) == -1) {
        serverLog(LL_WARNING, "Can't open or create append-only dir %s: %s", server.aof_dirname, strerror(errno));
        exit(1);
    }

    /* If we start with an empty dataset, we will force create a BASE file. */
    size_t incr_aof_len = listLength(server.aof_manifest->incr_aof_list);
    bool fresh = !server.aof_manifest->base_aof_info && !incr_aof_len;
    bool eligible = aofShouldUseReplAlignment() && sdslen(server.aof_buf) == 0;
    if (fresh) {
        /* Give even a new primary without a backlog a snapshot position. */
        server.aof_repl_alignment_active = eligible;
        sds base_name = getNewBaseFileNameAndMarkPreAsHistory(server.aof_manifest, server.aof_use_rdb_preamble);
        sds base_filepath = makePath(server.aof_dirname, base_name);
        server.aof_rewrite_integrity = server.aof_integrity_check;
        server.aof_manifest->base_aof_info->integrity = server.aof_integrity_check;
        if (rewriteAppendOnlyFile(base_filepath) != C_OK) {
            exit(1);
        }
        sdsfree(base_filepath);
        serverLog(LL_NOTICE, "Creating AOF base file %s on server start", base_name);
    }

    /* Because we will 'exit(1)' if open AOF or persistent manifest fails, so
     * we don't need atomic modification here. With integrity enabled, writes need an
     * INCR file written with it: if the last one wasn't, start a new one. With
     * integrity disabled, loading already made the last INCR file a non-integrity
     * file, so writes continue in it. */
    listNode *ln = listLast(server.aof_manifest->incr_aof_list);
    aofInfo *last_ai = ln ? listNodeValue(ln) : NULL;
    bool integrity_upgrade = (server.aof_integrity_check && last_ai && !last_ai->integrity);
    if (integrity_upgrade) {
        /* The chain restarts after a file without integrity. */
        server.aof_running_checksum = 0;
    }
    /* Only continue an uninterrupted history. In particular, restarting with
     * alignment enabled must not turn a previously suspended file into an
     * offset source. A clean rewrite will replace that generation. */
    bool restored = iAmPrimary() ? server.second_replid_offset != -1 : server.cached_primary != NULL;
    bool want_aligned = eligible && (fresh || (restored && (!last_ai || last_ai->has_repl)));
    bool reuse = false;
    if (want_aligned && last_ai && !integrity_upgrade && last_ai->repl_offset == server.primary_repl_offset) {
        int status;
        reuse = getAppendOnlyFileSize(last_ai->file_name, &status) == 0 && status == AOF_OK;
    }
    bool creating_new_incr = !last_ai || integrity_upgrade || (want_aligned && !reuse);
    if (last_ai && last_ai->has_repl && (!restored || (!creating_new_incr && !want_aligned))) {
        aofInfoClearRepl(last_ai);
        server.aof_manifest->dirty = 1;
    }

    if (creating_new_incr) {
        getNewIncrAofName(server.aof_manifest);
        last_ai = listNodeValue(listLast(server.aof_manifest->incr_aof_list));
    }

    if (want_aligned) {
        last_ai->repl_aligned = 1;
        aofInfoSetRepl(last_ai, server.replid, server.primary_repl_offset,
                       server.replicas_eldb == -1 ? 0 : server.replicas_eldb);
        server.aof_manifest->dirty = 1;
        server.aof_repl_alignment_active = true;
    }

    /* Schedule a rewrite when files on disk don't match the current integrity
     * or replication-alignment config (e.g. after upgrading or downgrading). */
    if (aofConfigNeedsRewrite()) server.aof_rewrite_scheduled = 1;

    sds aof_name = last_ai->file_name;
    serverAssert(last_ai->integrity == server.aof_integrity_check);
    server.aof_integrity_active = server.aof_integrity_check;

    /* Use O_TRUNC when creating a new INCR file so we never append to a stale
     * unreferenced file left on disk; keep O_APPEND when reopening an existing
     * INCR file from the manifest. */
    sds aof_filepath = makePath(server.aof_dirname, aof_name);
    int open_flags = O_WRONLY | O_APPEND | O_CREAT | (creating_new_incr ? O_TRUNC : 0);
    server.aof_fd = open(aof_filepath, open_flags, 0666);
    sdsfree(aof_filepath);
    if (server.aof_fd == -1) {
        serverLog(LL_WARNING, "Can't open the append-only file %s: %s", aof_name, strerror(errno));
        exit(1);
    }

    /* Persist our changes. */
    int ret = persistAofManifest(server.aof_manifest);
    if (ret != C_OK) {
        exit(1);
    }

    int status;
    server.aof_last_incr_size = getAppendOnlyFileSize(aof_name, &status);
    if (status != AOF_OK) {
        exit(1);
    }
    server.aof_last_incr_fsync_offset = server.aof_last_incr_size;

    if (!creating_new_incr) {
        serverLog(LL_NOTICE, "Opening AOF incr file %s on server start", aof_name);
    } else {
        serverLog(LL_NOTICE, "Creating AOF incr file %s on server start", aof_name);
    }
}

/* Rotate at the rewrite fork. If alignment is starting, capture the stream
 * immediately, but publish only its DB and replay mode in the old manifest.
 * Only the successful replacement of the BASE makes the new offset usable. */
int openNewIncrAofForAppend(const char *reason) {
    serverAssert(server.aof_manifest != NULL);
    int newfd = -1;
    int closing_integrity = 0;
    int old_fd_synced = 0;
    aofManifest *temp_am = NULL;
    sds new_aof_name = NULL;
    sds new_aof_filepath = NULL;

    /* Only open new INCR AOF when AOF enabled. */
    if (server.aof_state == AOF_OFF) return C_OK;

    serverAssert(sdslen(server.aof_buf) == 0 && sdslen(server.aof_retry_buf) == 0);
    /* Never rotate behind an unpersisted in-place alignment leave. */
    if (server.aof_repl_alignment_leave_pending) return C_ERR;

    /* The caller forced a flush before rotating, so no offloaded write may
     * still refer to the old descriptor. */
    serverAssert(!aofIOFlushInProgress());
    if (server.aof_fd != -1 && server.aof_fsync == AOF_FSYNC_ALWAYS && aofShouldUseReplAlignment()) {
        bioDrainWorker(BIO_AOF_FSYNC);
        bioDrainWorker(BIO_CLOSE_AOF);
    }
    aofConsumeBioFsyncFailure();
    if (atomic_load_explicit(&server.aof_bio_fsync_status, memory_order_acquire) != C_OK)
        aofSuspendReplAlignment("A background AOF fsync failed");
    bool aligned = aofShouldUseReplAlignment();
    if (!aligned) aofLeaveReplAlignment();
    bool entering = aligned && !aofReplAlignmentActive();
    bool need_new_replid = entering && !server.repl_backlog;
    int repl_db = need_new_replid || server.replicas_eldb == -1 ? 0 : server.replicas_eldb;

    /* Open new AOF. */
    if (server.aof_state == AOF_WAIT_REWRITE) {
        /* Use a temporary INCR AOF file to accumulate data during AOF_WAIT_REWRITE. */
        new_aof_name = getTempIncrAofName();
    } else {
        /* Dup a temp aof_manifest to modify. */
        temp_am = aofManifestDup(server.aof_manifest);

        listNode *last = listLast(temp_am->incr_aof_list);
        if (last) closing_integrity = ((aofInfo *)listNodeValue(last))->integrity;
        new_aof_name = sdsdup(getNewIncrAofName(temp_am));
        if (aligned) {
            aofInfo *ai = listNodeValue(listLast(temp_am->incr_aof_list));
            ai->repl_aligned = 1;
            ai->repl_stream_db = repl_db;
            if (!entering) aofInfoSetRepl(ai, server.replid, server.primary_repl_offset, repl_db);
        }
    }

    new_aof_filepath = makePath(server.aof_dirname, new_aof_name);
    newfd = open(new_aof_filepath, O_WRONLY | O_APPEND | O_TRUNC | O_CREAT, 0666);
    if (newfd == -1) {
        serverLog(LL_WARNING, "Can't open the append-only file %s: %s", new_aof_name, strerror(errno));
        goto cleanup;
    }

    if (temp_am) {
        if (aligned && server.aof_fd != -1 && server.aof_fsync == AOF_FSYNC_ALWAYS) {
            if (aofFsyncFdRetry(server.aof_fd) == -1) {
                serverLog(LL_WARNING, "Can't fsync the previous AOF file before rotation: %s", strerror(errno));
                aofSuspendReplAlignment("Failed to fsync the previous AOF file before rotation");
                goto cleanup;
            }
            old_fd_synced = 1;
        }

        /* Persist AOF Manifest (fail-stop on post-rename dir fsync error). */
        if (persistAofManifestInternal(temp_am, true) == C_ERR) {
            goto cleanup;
        }
    }

    serverLog(LL_NOTICE, "Creating AOF incr file %s on %s", new_aof_name, reason);
    sdsfree(new_aof_name);
    sdsfree(new_aof_filepath);

    /* If reaches here, we can safely modify the `server.aof_manifest`
     * and `server.aof_fd`. */
    if (server.aof_fd != -1) {
        if (old_fd_synced) {
            close(server.aof_fd);
        } else {
            aof_background_fsync_and_close(server.aof_fd);
        }
        server.aof_last_fsync = server.mstime;
    }
    server.aof_fd = newfd;

    /* The new file uses the integrity setting at the time it's opened. As in the
     * loader, its chain restarts after a file without integrity. */
    if (server.aof_integrity_check != server.aof_integrity_active) {
        serverLog(LL_NOTICE, "AOF integrity check %s for new writes", server.aof_integrity_check ? "enabled" : "disabled");
        server.aof_integrity_active = server.aof_integrity_check;
    }
    if (server.aof_integrity_active && !closing_integrity) server.aof_running_checksum = 0;

    /* Reset the aof_last_incr_size. */
    server.aof_last_incr_size = 0;
    /* Reset the aof_last_incr_fsync_offset. */
    server.aof_last_incr_fsync_offset = 0;

    if (need_new_replid) {
        changeReplicationId();
        clearReplicationId2();
    }
    /* A temporary INCR has no manifest yet. Force its first DB-dependent
     * command to select a DB so it can always be replayed starting in DB 0. */
    if (need_new_replid || (aligned && server.aof_state == AOF_WAIT_REWRITE)) server.replicas_eldb = -1;
    server.aof_rewrite_repl_offset = entering ? server.primary_repl_offset : -1;
    server.aof_repl_alignment_active = aligned;

    /* Update `server.aof_manifest`. Any leave triggered inside this call above
     * has been persisted atomically with temp_am. */
    if (temp_am) {
        aofManifestFreeAndUpdate(temp_am);
        aofClearPendingReplAlignmentLeave();
    }
    return C_OK;

cleanup:
    if (newfd != -1) {
        close(newfd);
        if (new_aof_filepath) unlink(new_aof_filepath);
    }
    if (new_aof_name) sdsfree(new_aof_name);
    if (new_aof_filepath) sdsfree(new_aof_filepath);
    if (temp_am) aofManifestFree(temp_am);
    return C_ERR;
}

/* Whether to limit the execution of Background AOF rewrite.
 *
 * At present, if AOFRW fails, the server will automatically retry. If it continues
 * to fail, we may get a lot of very small INCR files. so we need an AOFRW
 * limiting measure.
 *
 * We can't directly use `server.aof_current_size` and `server.aof_last_incr_size`,
 * because there may be no new writes after AOFRW fails.
 *
 * So, we use time delay to achieve our goal. When AOFRW fails, we delay the execution
 * of the next AOFRW by 1 minute. If the next AOFRW also fails, it will be delayed by 2
 * minutes. The next is 4, 8, 16, the maximum delay is 60 minutes (1 hour).
 *
 * During the limit period, we can still use the 'bgrewriteaof' command to execute AOFRW
 * immediately.
 *
 * Return 1 means that AOFRW is limited and cannot be executed. 0 means that we can execute
 * AOFRW, which may be that we have reached the 'next_rewrite_time' or the number of INCR
 * AOFs has not reached the limit threshold.
 * */
#define AOF_REWRITE_LIMIT_THRESHOLD 3
#define AOF_REWRITE_LIMIT_MAX_MINUTES 60 /* 1 hour */
int aofRewriteLimited(void) {
    static int next_delay_minutes = 0;
    static time_t next_rewrite_time = 0;

    if (server.stat_aofrw_consecutive_failures < AOF_REWRITE_LIMIT_THRESHOLD) {
        /* We may be recovering from limited state, so reset all states. */
        next_delay_minutes = 0;
        next_rewrite_time = 0;
        return 0;
    }

    /* if it is in the limiting state, then check if the next_rewrite_time is reached */
    if (next_rewrite_time != 0) {
        if (server.unixtime < next_rewrite_time) {
            return 1;
        } else {
            next_rewrite_time = 0;
            return 0;
        }
    }

    next_delay_minutes = (next_delay_minutes == 0) ? 1 : (next_delay_minutes * 2);
    if (next_delay_minutes > AOF_REWRITE_LIMIT_MAX_MINUTES) {
        next_delay_minutes = AOF_REWRITE_LIMIT_MAX_MINUTES;
    }

    next_rewrite_time = server.unixtime + next_delay_minutes * 60;
    serverLog(LL_WARNING,
              "Background AOF rewrite has repeatedly failed and triggered the limit, will retry in %d minutes",
              next_delay_minutes);
    return 1;
}

/* ----------------------------------------------------------------------------
 * AOF file implementation
 * ------------------------------------------------------------------------- */

/* Return true if an AOf fsync is currently already in progress in a
 * BIO thread. */
int aofFsyncInProgress(void) {
    /* Note that we don't care about aof_background_fsync_and_close because
     * server.aof_fd has been replaced by the new INCR AOF file fd,
     * see openNewIncrAofForAppend. */
    return bioPendingJobsOfType(BIO_AOF_FSYNC) != 0;
}

/* Starts a background task that performs fsync() against the specified
 * file descriptor (the one of the AOF file) in another thread. */
void aof_background_fsync(int fd) {
    bioCreateFsyncJob(fd, server.primary_repl_offset, 1);
}

/* Close the fd on the basis of aof_background_fsync. */
void aof_background_fsync_and_close(int fd) {
    bioCreateCloseAofJob(fd, server.primary_repl_offset, 1);
}

/* A failed or cancelled rewrite must not enable alignment on the old BASE.
 * A rotation within an already aligned history needs no rollback. */
static void aofAbortReplAlignment(void) {
    if (server.aof_rewrite_repl_offset == -1) return;
    server.aof_rewrite_repl_offset = -1;
    aofLeaveReplAlignment();
}

/* Kills an AOFRW child process if exists */
void killAppendOnlyChild(void) {
    int statloc;
    /* No AOFRW child? return. */
    if (server.child_type != CHILD_TYPE_AOF) return;
    /* Kill AOFRW child, wait for child exit. */
    serverLog(LL_NOTICE, "Killing running AOF rewrite child: %ld", (long)server.child_pid);
    if (kill(server.child_pid, SIGUSR1) != -1) {
        while (waitpid(server.child_pid, &statloc, 0) != server.child_pid);
    }
    aofRemoveTempFile(server.child_pid, 0);
    resetChildState();
    server.aof_rewrite_time_start = -1;
    aofAbortReplAlignment();
}

/* Called when the user switches from "appendonly yes" to "appendonly no"
 * at runtime using the CONFIG command. */
void stopAppendOnly(void) {
    serverAssert(server.aof_state != AOF_OFF);
    aof_sync_next_flush = 0;
    if (server.aof_fd != -1) {
        flushAppendOnlyFile(1);
        if (valkey_fsync(server.aof_fd) == -1) {
            serverLog(LL_WARNING, "Fail to fsync the AOF file: %s", strerror(errno));
        } else {
            server.aof_last_fsync = server.mstime;
        }
        close(server.aof_fd);
    }

    server.aof_fd = -1;
    server.aof_selected_db = -1;
    server.aof_state = AOF_OFF;
    aofLeaveReplAlignment();
    if (server.aof_rewrite_scheduled) {
        server.aof_rewrite_scheduled = 0;
        serverLog(LL_NOTICE, "AOF was disabled but there is a scheduled AOF background, cancel it.");
    }
    server.aof_last_incr_size = 0;
    server.aof_last_incr_fsync_offset = 0;
    server.fsynced_reploff = -1;
    atomic_store_explicit(&server.aof_bio_flush_state, AOF_BIO_FLUSH_IDLE, memory_order_relaxed);
    atomic_store_explicit(&server.aof_bio_flush_errno, 0, memory_order_relaxed);
    atomic_store_explicit(&server.aof_bio_flush_size, 0, memory_order_relaxed);
    atomic_store_explicit(&server.fsynced_reploff_pending, 0, memory_order_relaxed);
    atomic_store_explicit(&server.aof_bio_fsync_failed, false, memory_order_relaxed);
    killAppendOnlyChild();
    sdsfree(server.aof_buf);
    server.aof_buf = sdsempty();
    /* Drop the rest of a partially written block. Writing it to a later AOF file
     * would corrupt that file. */
    aofResetRetryBuf();
    server.aof_integrity_active = 0;
    server.aof_repl_alignment_leave_pending = false;
    server.aof_repl_alignment_last_retry_ms = 0;
    server.aof_rewrite_repl_offset = -1;
}

/* Called when the user switches from "appendonly no" to "appendonly yes"
 * at runtime using the CONFIG command. */
int startAppendOnly(void) {
    serverAssert(server.aof_state == AOF_OFF);

    atomic_store_explicit(&server.aof_bio_fsync_failed, false, memory_order_relaxed);
    server.aof_state = AOF_WAIT_REWRITE;
    /* Under reply blocking nothing becomes durable until the initial rewrite
     * runs, and a forkless replica sync waits for its writes to be durable
     * before it ends, while the rewrite cannot start until it ends. Cancel
     * the sync: the replicas retry once the rewrite has started (see
     * replicationWaitsForAofRewrite()). */
    if (isReplyBlockingEnabled() && isForklessSaveInProgress()) forklessSaveCancelReplicaSync();
    if (hasActiveSaveOrChild() && server.child_type != CHILD_TYPE_AOF) {
        server.aof_rewrite_scheduled = 1;
        serverLog(LL_NOTICE, "AOF was enabled but there is already another background operation. An AOF background was "
                             "scheduled to start when possible.");
    } else if (server.in_exec) {
        server.aof_rewrite_scheduled = 1;
        serverLog(LL_NOTICE,
                  "AOF was enabled during a transaction. An AOF background was scheduled to start when possible.");
    } else {
        /* If there is a pending AOF rewrite, we need to switch it off and
         * start a new one: the old one cannot be reused because it is not
         * accumulating the AOF buffer. */
        if (server.child_type == CHILD_TYPE_AOF) {
            serverLog(LL_NOTICE, "AOF was enabled but there is already an AOF rewriting in background. Stopping "
                                 "background AOF and starting a rewrite now.");
            killAppendOnlyChild();
        }

        if (rewriteAppendOnlyFileBackground() == C_ERR) {
            server.aof_state = AOF_OFF;
            server.aof_integrity_active = 0;
            serverLog(LL_WARNING, "The server needs to enable the AOF but can't trigger a background AOF rewrite "
                                  "operation. Check the above logs for more info about the error.");
            return C_ERR;
        }
    }
    server.aof_last_fsync = server.mstime;
    /* If AOF fsync error in bio job, we just ignore it and log the event. */
    int aof_bio_fsync_status = atomic_load_explicit(&server.aof_bio_fsync_status, memory_order_relaxed);
    if (aof_bio_fsync_status == C_ERR) {
        serverLog(LL_WARNING, "AOF reopen, just ignore the AOF fsync error in bio job");
        atomic_store_explicit(&server.aof_bio_fsync_status, C_OK, memory_order_relaxed);
    }

    /* If AOF was in error state, we just ignore it and log the event. */
    if (server.aof_last_write_status == C_ERR) {
        serverLog(LL_WARNING, "AOF reopen, just ignore the last error.");
        server.aof_last_write_status = C_OK;
    }
    atomic_store_explicit(&server.aof_bio_flush_state, AOF_BIO_FLUSH_IDLE, memory_order_relaxed);
    atomic_store_explicit(&server.aof_bio_flush_errno, 0, memory_order_relaxed);
    atomic_store_explicit(&server.aof_bio_flush_size, 0, memory_order_relaxed);
    return C_OK;
}

/* Returns 1 if the file is a plain RDB file, not a streaming-compressed one, saved with
 * a checksum: its CRC64 trailer isn't zero. */
static int rdbFileHasChecksum(const char *path) {
    FILE *fp = fopen(path, "r");
    if (fp == NULL) return 0;
    char sig[6];
    uint64_t cksum = 0;
    int ok = fread(sig, sizeof(sig), 1, fp) == 1 && (!memcmp(sig, "REDIS0", 6) || !memcmp(sig, "VALKEY", 6)) &&
             fseeko(fp, -(off_t)sizeof(cksum), SEEK_END) == 0 && fread(&cksum, sizeof(cksum), 1, fp) == 1;
    fclose(fp);
    return ok && cksum != 0;
}

/* Try to restart AOF after replica full sync by adopting `server.rdb_filename`
 * as the new BASE file (RDB preamble mode), avoiding a redundant AOFRW.
 * Returns C_OK on success; on C_ERR caller should fallback to
 * restartAOFAfterSYNC(). */
int restartAOFWithSyncRdb(void) {
    serverAssert(server.aof_state == AOF_OFF);

    int ret = C_ERR;
    int newfd = -1, rdbfile_renamed = 0;
    sds new_base_filename = NULL;
    sds new_base_filepath = NULL;
    sds new_incr_filename = NULL;
    sds new_incr_filepath = NULL;
    aofManifest *temp_am = NULL;

    if (dirCreateIfMissing(server.aof_dirname) == -1) {
        serverLog(LL_WARNING, "Can't open or create append-only dir %s: %s", server.aof_dirname, strerror(errno));
        goto cleanup;
    }

    serverAssert(server.aof_manifest != NULL);
    temp_am = aofManifestDup(server.aof_manifest);

    new_base_filename = getNewBaseFileNameAndMarkPreAsHistory(temp_am, server.aof_use_rdb_preamble);
    serverAssert(new_base_filename != NULL);
    new_base_filepath = makePath(server.aof_dirname, new_base_filename);

    if (rename(server.rdb_filename, new_base_filepath) == -1) {
        serverLog(LL_WARNING, "Error trying to rename the RDB file %s into %s: %s", server.rdb_filename,
                  new_base_filepath, strerror(errno));
        goto cleanup;
    }
    rdbfile_renamed = 1;

    /* With integrity, the RDB checksum protects the base, if it has one. A streaming-
     * compressed RDB is left unmarked, since it relies on codec checksums instead. */
    if (server.aof_integrity_check && rdbFileHasChecksum(new_base_filepath)) {
        temp_am->base_aof_info->integrity = 1;
        /* The new INCR file below starts a new chain. */
        temp_am->base_aof_info->has_checksum = 1;
        temp_am->base_aof_info->last_checksum = 0;
    }

    /* Mark existing incr AOF files as history BEFORE creating the new one,
     * so the new incr entry is not inadvertently moved to history. */
    markRewrittenIncrAofAsHistory(temp_am);

    new_incr_filename = getNewIncrAofName(temp_am);
    new_incr_filepath = makePath(server.aof_dirname, new_incr_filename);
    newfd = open(new_incr_filepath, O_WRONLY | O_APPEND | O_TRUNC | O_CREAT, 0666);
    if (newfd == -1) {
        serverLog(LL_WARNING, "Can't open the append-only file %s: %s", new_incr_filename, strerror(errno));
        goto cleanup;
    }

    /* Drop HISTORY entries whose file was removed externally. */
    if (server.aof_disable_auto_gc) aofPruneMissingHistoryFiles(temp_am);

    if (persistAofManifestInternal(temp_am, true) == C_ERR) {
        goto cleanup;
    }

    aofManifestFreeAndUpdate(temp_am);
    temp_am = NULL;

    aofDelHistoryFiles();

    sdsfree(new_base_filepath);
    new_base_filepath = NULL;
    sdsfree(new_incr_filepath);
    new_incr_filepath = NULL;

    /* Drain pending fsync/close jobs from the previous AOF before publishing
     * the new fsynced offset and clearing sticky alignment fsync failure. */
    bioDrainWorker(BIO_AOF_FSYNC);
    bioDrainWorker(BIO_CLOSE_AOF);
    atomic_store_explicit(&server.fsynced_reploff_pending, server.primary_repl_offset, memory_order_relaxed);
    server.fsynced_reploff =
        atomic_load_explicit(&server.fsynced_reploff_pending, memory_order_relaxed);

    int aof_bio_fsync_status = atomic_load_explicit(&server.aof_bio_fsync_status, memory_order_relaxed);
    if (aof_bio_fsync_status == C_ERR) {
        serverLog(LL_WARNING, "AOF reopen, just ignore the AOF fsync error in bio job");
        atomic_store_explicit(&server.aof_bio_fsync_status, C_OK, memory_order_relaxed);
    }
    atomic_store_explicit(&server.aof_bio_fsync_failed, false, memory_order_relaxed);

    if (server.aof_last_write_status == C_ERR) {
        serverLog(LL_WARNING, "AOF reopen, just ignore the last error.");
        server.aof_last_write_status = C_OK;
    }

    server.aof_lastbgrewrite_status = C_OK;
    server.stat_aofrw_consecutive_failures = 0;

    server.aof_last_fsync = server.mstime;
    server.aof_last_incr_size = 0;
    server.aof_last_incr_fsync_offset = 0;
    server.aof_rewrite_base_size = getAppendOnlyFileSize(new_base_filename, NULL);
    server.aof_current_size = server.aof_rewrite_base_size;

    server.aof_fd = newfd;
    /* The new INCR file starts a new chain after the new base. */
    server.aof_running_checksum = 0;
    server.aof_integrity_active = server.aof_integrity_check;
    server.aof_repl_alignment_active = false;
    server.aof_repl_alignment_leave_pending = false;
    server.aof_state = AOF_ON;

    serverLog(LL_NOTICE, "Reused RDB file from primary sync as AOF base file: %s", new_base_filename);
    ret = C_OK;
    return ret;

cleanup:
    if (rdbfile_renamed) {
        if (rename(new_base_filepath, server.rdb_filename) == -1) {
            serverLog(LL_WARNING,
                      "Failed to rename AOF base back to RDB file %s: %s. "
                      "Orphan file may remain at %s",
                      server.rdb_filename, strerror(errno), new_base_filepath);
        } else {
            rdbfile_renamed = 0;
        }
    }
    if (server.rdb_del_sync_files && allPersistenceDisabled()) {
        serverLog(LL_NOTICE, "Removing the RDB file obtained from "
                             "the primary. This replica has persistence "
                             "disabled");
        if (rdbfile_renamed) {
            bg_unlink(new_base_filepath);
        } else {
            bg_unlink(server.rdb_filename);
        }
    }
    if (newfd != -1) close(newfd);
    if (new_incr_filepath) {
        bg_unlink(new_incr_filepath);
        sdsfree(new_incr_filepath);
    }
    if (temp_am) aofManifestFree(temp_am);
    if (new_base_filepath) sdsfree(new_base_filepath);
    return ret;
}

/*
 * Write the given iovec array to the AOF file descriptor.
 * Handles short writes by advancing the iovec array and retrying,
 * and handles EINTR by retrying the write.
 *
 * Returns the total number of bytes written, or -1 on error.
 */
ssize_t aofWritev(int fd, struct iovec *iov, int iovcnt) {
    ssize_t nwritten = 0, totwritten = 0;

    while (iovcnt > 0) {
        nwritten = writev(fd, iov, iovcnt);

        if (nwritten < 0) {
            if (errno == EINTR) continue;
            return totwritten ? totwritten : -1;
        }

        totwritten += nwritten;

        /* Advance the iovec array to account for written bytes */
        while (iovcnt > 0 && nwritten >= (ssize_t)iov[0].iov_len) {
            nwritten -= iov[0].iov_len;
            iov++;
            iovcnt--;
        }

        /* If a short write happened in the middle of an iovec, adjust it */
        if (nwritten > 0) {
            iov[0].iov_base = (char *)iov[0].iov_base + nwritten;
            iov[0].iov_len -= nwritten;
        }
    }

    return totwritten;
}

/* This is a wrapper to the write syscall in order to retry on short writes
 * or if the syscall gets interrupted. It could look strange that we retry
 * on short writes given that we are writing to a block device: normally if
 * the first call is short, there is a end-of-space condition, so the next
 * is likely to fail. However apparently in modern systems this is no longer
 * true, and in general it looks just more resilient to retry the write. If
 * there is an actual error condition we'll get it at the next try. */
ssize_t aofWrite(int fd, const char *buf, size_t len) {
    struct iovec iov = {.iov_base = (void *)buf, .iov_len = len};
    return aofWritev(fd, &iov, 1);
}

/* Drops any unwritten part of a block, and releases the buffer's memory. */
static void aofResetRetryBuf(void) {
    sdsfree(server.aof_retry_buf);
    server.aof_retry_buf = sdsempty();
}

#define AOF_WRITE_LOG_ERROR_RATE 30 /* Seconds between errors logging. */

/* Writes the remainder of a partially written AOF block, which must be completed
 * before anything else is written. Returns C_OK once the block is complete, or
 * C_ERR if part of it is still pending. */
static int aofWriteRetryBuf(void) {
    ssize_t nwritten = aofWrite(server.aof_fd, server.aof_retry_buf, sdslen(server.aof_retry_buf));
    if (nwritten > 0) {
        server.aof_current_size += nwritten;
        server.aof_last_incr_size += nwritten;
        sdsrange(server.aof_retry_buf, nwritten, -1);
    }
    if (sdslen(server.aof_retry_buf) > 0) {
        static time_t last_log = 0;
        if (nwritten == -1) server.aof_last_write_errno = errno;
        if (server.unixtime - last_log > AOF_WRITE_LOG_ERROR_RATE) {
            serverLog(LL_WARNING, "Error writing the rest of a partially written block to the AOF file: %s",
                      nwritten == -1 ? strerror(errno) : "short write");
            last_log = server.unixtime;
        }
        return C_ERR;
    }
    aofResetRetryBuf();

    /* With nothing else to write, the main write path won't run and clear the write
     * error, so clear it here to accept writes again. */
    if (sdslen(server.aof_buf) == 0 && server.aof_last_write_status == C_ERR) {
        serverLog(LL_NOTICE, "AOF write error looks solved. The server can write again.");
        server.aof_last_write_status = C_OK;
    }
    return C_OK;
}

/* Appends a SELECT to the AOF buffer if the AOF has another DB selected. */
static void aofSelectDb(int dbid) {
    if (dbid == -1 || dbid == server.aof_selected_db) return;
    char seldb[64];
    snprintf(seldb, sizeof(seldb), "%d", dbid);
    server.aof_buf =
        sdscatprintf(server.aof_buf, "*2\r\n$6\r\nSELECT\r\n$%lu\r\n%s\r\n", (unsigned long)strlen(seldb), seldb);
    server.aof_selected_db = dbid;
}

/* Populates rsi when the server has a valid replication ID and offset to record
 * in an RDB or RESP AOF base file. */
static rdbSaveInfo *aofPopulateBaseReplSaveInfo(rdbSaveInfo *rsi) {
    if (!rdbPopulateSaveInfo(rsi)) return NULL;
    if ((server.primary && server.primary->flag.pre_psync) ||
        (server.cached_primary && server.cached_primary->flag.pre_psync))
        return NULL;
    if (server.primary_repl_offset < 0 || strlen(server.replid) != CONFIG_RUN_ID_SIZE) return NULL;
    return rsi;
}

bool aofReplAlignmentActive(void) {
    return server.aof_repl_alignment_active;
}

const char *aofReplicationAlignmentState(void) {
    if (!server.aof_replication_alignment) return "no";
    return aofReplAlignmentActive() && server.aof_rewrite_repl_offset == -1 ? "active" : "suspended";
}

/* Returns true if the server is eligible for primary replication alignment. */
static bool aofShouldUseReplAlignment(void) {
    return server.aof_state != AOF_OFF && server.aof_replication_alignment && iAmPrimary() &&
           server.primary_repl_offset >= 0 && !clusterIsAnySlotImporting();
}

/* Leave replication alignment in-place without opening a new INCR file: strips
 * only mutable has_repl (repl-id + repl-offset) from the current INCR manifest
 * entry while preserving immutable repl-aligned and repl-stream-db, and defers
 * the manifest write to the next flushAppendOnlyFile() before any new bytes hit
 * disk. Performs zero syscalls so it is safe from any command/propagation path. */
void aofLeaveReplAlignment(void) {
    if (!aofReplAlignmentActive()) return;
    server.aof_repl_alignment_active = false;
    server.aof_selected_db = -1;

    /* Preserve timestamp coverage for buffered writes that arrived while in
     * replication alignment (where timestamps are emitted at flush time rather
     * than in feedAppendOnlyFile()). */
    if (server.aof_timestamp_enabled && sdslen(server.aof_buf) > 0) {
        sds ts = genAofTimestampAnnotationIfNeeded(0);
        if (ts != NULL) {
            ts = sdscatsds(ts, server.aof_buf);
            sdsfree(server.aof_buf);
            server.aof_buf = ts;
        }
    }

    if (iAmPrimary() && server.repl_backlog == NULL) {
        changeReplicationId();
        clearReplicationId2();
    }

    if (server.aof_state == AOF_ON && server.aof_manifest) {
        listNode *ln = listLast(server.aof_manifest->incr_aof_list);
        if (ln) {
            aofInfo *last_ai = listNodeValue(ln);
            if (last_ai->has_repl) {
                aofInfoClearRepl(last_ai);
                server.aof_manifest->dirty = 1;
                server.aof_repl_alignment_leave_pending = true;
                aofSyncNextFlush();
            }
        }
    }
}

static void aofSuspendReplAlignment(const char *reason) {
    if (!aofReplAlignmentActive() || server.loading) return;
    serverLog(LL_WARNING, "%s; suspending AOF replication alignment until the next AOF rewrite completes.", reason);
    aofLeaveReplAlignment();
}

/* A later successful job can hide an earlier fsync failure. Only a new
 * snapshot can re-establish a trusted replication position. */
static void aofConsumeBioFsyncFailure(void) {
    if (server.aof_state == AOF_OFF || server.loading) return;
    if (atomic_load_explicit(&server.aof_bio_fsync_failed, memory_order_acquire) &&
        atomic_exchange_explicit(&server.aof_bio_fsync_failed, false, memory_order_acq_rel)) {
        aofSuspendReplAlignment("A background AOF fsync failed");
    }
}

/* Called when a write is propagated to replicas without the AOF (e.g. via Lua
 * server.set_repl(REPL_REPLICA), module flag A, or DEBUG REPLICATE). */
void aofMarkReplOnlyWriteDiverged(void) {
    aofSuspendReplAlignment("A write was propagated to replicas without the AOF");
}

/* Called when a write is propagated to the AOF without replicas (e.g. via Lua
 * server.set_repl(REPL_AOF) or module flag R). */
void aofMarkAofOnlyWriteDiverged(void) {
    aofSuspendReplAlignment("A write was propagated to the AOF without replicas");
}

/* Formats the per-block prefix into 'buf' (which must have room for
 * AOF_HDR_BUF_SIZE bytes) according to 'hdr':
 * - If hdr->has_checksum is set: formats a #HDR:v1 integrity header (with
 *   optional ts: when hdr->has_ts is set); hdr->checksum is the running
 *   checksum before the block and is updated to the checksum after it.
 * - Otherwise, if hdr->has_ts is set: formats a #TS:<ts>\r\n annotation line.
 * - Otherwise: returns 0 (no prefix needed).
 * Also called by the BIO thread, so it can't use 'server'. */
int aofFormatHeader(char *buf, size_t buf_size, const char *payload, size_t payload_len, aofHeader *hdr) {
    if (!hdr->has_checksum) {
        if (!hdr->has_ts) return 0;
        serverAssert(buf_size >= AOF_HDR_BUF_SIZE);
        return snprintf(buf, buf_size, "#TS:%lld\r\n", hdr->ts);
    }
    serverAssert(buf_size >= AOF_HDR_BUF_SIZE);
    char *p = buf;
    memcpy(p, "#HDR:v1;len:", 12);
    p += 12;
    p += ull2string(p, buf_size - (p - buf), (unsigned long long)payload_len);
    *p++ = ';';
    if (hdr->has_ts) {
        memcpy(p, "ts:", 3);
        p += 3;
        p += ll2string(p, buf_size - (p - buf), hdr->ts);
        *p++ = ';';
    }
    memcpy(p, "checksum:", 9);
    p += 9;
    /* The checksum covers the whole block except its own value. The running
     * checksum is only updated once the block is on disk. */
    uint64_t checksum = crc64(hdr->checksum, (unsigned char *)buf, p - buf);
    checksum = crc64(checksum, (unsigned char *)";\r\n", 3);
    checksum = crc64(checksum, (unsigned char *)payload, payload_len);
    p += ull2string(p, buf_size - (p - buf), (unsigned long long)checksum);
    *p++ = ';';
    hdr->checksum = checksum;
    memcpy(p, "\r\n", 2);
    p += 2;
    return p - buf;
}

/* Sets the header fields that the next block of the AOF needs. */
static void aofPopulateHeader(aofHeader *hdr, int record_ts, int integrity) {
    memset(hdr, 0, sizeof(*hdr));
    if (integrity) {
        hdr->has_checksum = 1;
        hdr->checksum = server.aof_running_checksum;
    }
    if (record_ts) {
        hdr->has_ts = 1;
        hdr->ts = server.unixtime;
    }
}

/* Called once the block with this header is in the AOF file, or part of it is and
 * the rest will follow: the next block continues from its checksum, and records
 * the timestamp if one was written in the header. */
static void aofHeaderWritten(const aofHeader *hdr) {
    if (hdr->has_checksum) server.aof_running_checksum = hdr->checksum;
    if (hdr->has_ts && hdr->ts > server.aof_cur_timestamp) server.aof_cur_timestamp = hdr->ts;
}
int aofIOFlushInProgress(void) {
    return atomic_load_explicit(&server.aof_bio_flush_state, memory_order_acquire) == AOF_BIO_FLUSH_PENDING;
}

/* How long the in-flight offloaded AOF write has taken, in ms, or 0. */
long long aofOffloadFlushInFlightMs(void) {
    return aofIOFlushInProgress() ? (long long)(mstime() - server.aof_bio_flush_start) : 0;
}

/* Called from serverCron(). The node keeps answering while an offloaded write
 * hangs, so a write that does not complete is treated as a disk error:
 * - past the soft timeout of aof-offload-write-timeout, log it once (and count it);
 * - past the hard timeout (15 seconds by default, to match
 *   cluster-node-timeout; below that a stock node would only stall and recover
 *   without a failover), exit, like the error path of an offloaded
 *   'appendfsync always' write. */
void aofOffloadFlushCheckStuck(void) {
    long long ms = aofOffloadFlushInFlightMs();
    if (ms == 0) return;
    if (!server.aof_bio_flush_timed_out && server.aof_offload_soft_timeout > 0 &&
        ms > server.aof_offload_soft_timeout) {
        server.aof_bio_flush_timed_out = 1;
        server.stat_aof_offload_flush_timeouts++;
        serverLog(LL_WARNING, "Offloaded AOF write has been in flight for %lld ms (disk is busy?).", ms);
    }
    long long hard_timeout = server.aof_offload_hard_timeout;
    if (hard_timeout > 0 && ms > hard_timeout) {
        serverLog(LL_WARNING,
                  "Can't persist AOF for fsync policy 'always': the offloaded write has been hung for %lld ms "
                  "(aof-offload-write-timeout hard limit is %lld ms). Exiting...",
                  ms, hard_timeout);
        exit(1);
    }
}

/* Make the next flushAppendOnlyFile() write and fsync on the main thread, as
 * stock appendfsync always does, so replies queued before reply blocking was
 * on (which carry no boundary) are not sent before their data is on disk. */
void aofSyncNextFlush(void) {
    aof_sync_next_flush = 1;
}

static void processAofBioFlushResult(void) {
    int state = atomic_load_explicit(&server.aof_bio_flush_state, memory_order_acquire);
    if ((state == AOF_BIO_FLUSH_DONE || state == AOF_BIO_FLUSH_ERR) && server.aof_bio_flush_timed_out) {
        serverLog(LL_WARNING, "Offloaded AOF write completed after %lld ms.",
                  (long long)(mstime() - server.aof_bio_flush_start));
        server.aof_bio_flush_timed_out = 0;
    }
    if (state == AOF_BIO_FLUSH_DONE || state == AOF_BIO_FLUSH_ERR) server.aof_bio_flush_buf_alloc = 0;
    switch (state) {
    case AOF_BIO_FLUSH_IDLE:
    case AOF_BIO_FLUSH_PENDING:
        /* Nothing to reap: no offloaded flush has completed yet. */
        return;

    case AOF_BIO_FLUSH_DONE: {
        off_t nwritten = atomic_load_explicit(&server.aof_bio_flush_size, memory_order_relaxed);
        server.aof_current_size += nwritten;
        server.aof_last_incr_size += nwritten;
        server.aof_last_incr_fsync_offset = server.aof_last_incr_size;
        server.aof_last_fsync = server.mstime;
        server.aof_bio_flush_hdr.checksum = atomic_load_explicit(&server.aof_bio_flush_checksum, memory_order_relaxed);
        aofHeaderWritten(&server.aof_bio_flush_hdr);
        /* Like the synchronous path: a write that succeeds clears an earlier
         * write error, so writes stop failing with MISCONF. */
        if (server.aof_last_write_status == C_ERR) {
            serverLog(LL_NOTICE, "AOF write error looks solved. The server can write again.");
            server.aof_last_write_status = C_OK;
        }
        atomic_store_explicit(&server.aof_bio_flush_state, AOF_BIO_FLUSH_IDLE, memory_order_release);
        notifyReplyBlockingProgress();
        return;
    }

    case AOF_BIO_FLUSH_ERR: {
        int err = atomic_load_explicit(&server.aof_bio_flush_errno, memory_order_relaxed);
        off_t partial = atomic_load_explicit(&server.aof_bio_flush_size, memory_order_relaxed);
        server.aof_last_write_errno = err;
        atomic_store_explicit(&server.aof_bio_flush_state, AOF_BIO_FLUSH_IDLE, memory_order_release);

        /* Like the synchronous path: remove a partial block left by a short
         * write, so the AOF still loads with aof-load-truncated no. */
        if (partial > 0) {
            serverLog(LL_WARNING, "Short write while writing to the AOF file: (nwritten=%lld)", (long long)partial);
            if (ftruncate(server.aof_fd, server.aof_last_incr_size) == -1) {
                serverLog(LL_WARNING,
                          "Could not remove short write from the append-only file. The server may refuse "
                          "to load the AOF the next time it starts.  ftruncate: %s",
                          strerror(errno));
            }
        }

        serverLog(LL_WARNING, "Can't persist AOF for fsync policy 'always': %s. Exiting...", strerror(err));
        exit(1);
    }

    default: serverPanic("Unknown AOF bio flush state: %d", state);
    }
}

void aofPipeReadable(aeEventLoop *el, int fd, void *privdata, int mask) {
    UNUSED(el);
    UNUSED(privdata);
    UNUSED(mask);
    char buf[64];
    while (read(fd, buf, sizeof(buf)) == (ssize_t)sizeof(buf));
    processAofBioFlushResult();
}

static int tryOffloadAofFlushToBio(void) {
    if (server.aof_fsync != AOF_FSYNC_ALWAYS || sdslen(server.aof_buf) == 0 || aofIOFlushInProgress()) {
        return C_ERR;
    }

    if (atomic_load_explicit(&server.aof_bio_flush_state, memory_order_acquire) != AOF_BIO_FLUSH_IDLE) {
        return C_ERR;
    }

    /* The BIO thread adds the block prefix (#HDR:v1 with optional ts: when
     * integrity is active, or #TS:<unixtime>\r\n with replication alignment
     * active and aof-timestamp-enabled when integrity is off), see
     * bioProcessAofFlushOffload(). Hand server.aof_buf directly to the BIO
     * thread (zero-copy). */
    sds buf = server.aof_buf;
    int record_ts =
        aofReplAlignmentActive() && server.aof_timestamp_enabled && server.aof_cur_timestamp < server.unixtime;
    aofPopulateHeader(&server.aof_bio_flush_hdr, record_ts, server.aof_integrity_active);

    atomic_store_explicit(&server.aof_bio_flush_errno, 0, memory_order_relaxed);
    atomic_store_explicit(&server.aof_bio_flush_size, 0, memory_order_relaxed);
    atomic_store_explicit(&server.aof_bio_flush_state, AOF_BIO_FLUSH_PENDING, memory_order_release);
    server.aof_bio_flush_start = mstime();
    server.aof_bio_flush_timed_out = 0;

    /* The buffer still uses memory until the write completes; like aof_buf,
     * it is not counted against maxmemory (freeMemoryGetNotCountedMemory()). */
    server.aof_bio_flush_buf_alloc = sdsAllocSize(buf);
    bioCreateAofFsyncNotifyJob(server.aof_fd, buf, server.primary_repl_offset, &server.aof_bio_flush_hdr);
    server.aof_buf = sdsempty();
    server.aof_flush_postponed_start = 0;
    return C_OK;
}

/* Write the append only file buffer on disk.
 *
 * Since we are required to write the AOF before replying to the client,
 * and the only way the client socket can get a write is entering when
 * the event loop, we accumulate all the AOF writes in a memory
 * buffer and write it on disk using this function just before entering
 * the event loop again.
 *
 * About the 'force' argument:
 *
 * When the fsync policy is set to 'everysec' we may delay the flush if there
 * is still an fsync() going on in the background thread, since for instance
 * on Linux write(2) will be blocked by the background fsync anyway.
 * When this happens we remember that there is some aof buffer to be
 * flushed ASAP, and will try to do that in the serverCron() function.
 *
 * However if force is set to 1 we'll write regardless of the background
 * fsync. */
void flushAppendOnlyFile(int force) {
    ssize_t nwritten;
    int sync_in_progress = 0;
    mstime_t latency;

    processAofBioFlushResult();
    if (aofIOFlushInProgress()) {
        /* If not forced, return now. The next beforeSleep iteration will flush
         * the accumulated in-memory buffer once this offloaded flush completes. */
        if (!force) return;

        /* Forced callers (shutdown, CONFIG appendonly no, AOF rewrite) need the
         * data on disk now, so drain the bio worker synchronously. */
        bioDrainWorker(BIO_AOF_FSYNC);
        processAofBioFlushResult();
    }
    /* The worker may have finished (DONE or ERR) after the reap above saw
     * PENDING and before aofIOFlushInProgress() saw it done. Reap it now:
     * the code below would otherwise treat a failed job as flushed and
     * publish its offset as fsynced. Only the main thread moves the state
     * out of IDLE, so it is IDLE after this. */
    processAofBioFlushResult();
    aofConsumeBioFsyncFailure();

    /* Persist any pending in-place manifest leave (stripped has_repl) before
     * writing any further bytes to the current INCR file, so a crash can never
     * leave non-aligned bytes inside a file whose manifest entry still claims
     * repl-id / repl-offset. */
    if (server.aof_repl_alignment_leave_pending) {
        if (server.aof_state == AOF_ON && server.aof_manifest) {
            if (!force && server.aof_last_write_status == C_ERR && server.aof_repl_alignment_last_retry_ms != 0 &&
                server.mstime - server.aof_repl_alignment_last_retry_ms < 1000) {
                return;
            }
            if (persistAofManifest(server.aof_manifest) == C_ERR) {
                server.aof_last_write_errno = errno;
                if (server.aof_fsync == AOF_FSYNC_ALWAYS) {
                    serverLog(LL_WARNING,
                              "Can't persist AOF manifest when leaving replication alignment for fsync policy "
                              "'always': %s. Exiting...",
                              strerror(errno));
                    exit(1);
                }
                server.aof_last_write_status = C_ERR;
                server.aof_repl_alignment_last_retry_ms = server.mstime;
                return;
            }
        }
        aofClearPendingReplAlignmentLeave();
    }

    /* A partially written block must be completed before anything else is written. */
    if (sdslen(server.aof_retry_buf) > 0 && aofWriteRetryBuf() == C_ERR) return;

    if (sdslen(server.aof_buf) == 0) {
        /* Nothing to write: the paths below fsync on the main thread if
         * anything written is not fsynced, so the request is satisfied. */
        aof_sync_next_flush = 0;
        /* Check if we need to do fsync even the aof buffer is empty,
         * because previously in AOF_FSYNC_EVERYSEC mode, fsync is
         * called only when aof buffer is not empty, so if users
         * stop write commands before fsync called in one second,
         * the data in page cache cannot be flushed in time. */
        if (server.aof_fsync == AOF_FSYNC_EVERYSEC && server.aof_last_incr_fsync_offset != server.aof_last_incr_size &&
            server.mstime - server.aof_last_fsync >= 1000 && !(sync_in_progress = aofFsyncInProgress())) {
            goto try_fsync;

            /* Check if we need to do fsync even the aof buffer is empty,
             * the reason is described in the previous AOF_FSYNC_EVERYSEC block,
             * and AOF_FSYNC_ALWAYS is also checked here to handle a case where
             * aof_fsync is changed from everysec to always. */
        } else if (server.aof_fsync == AOF_FSYNC_ALWAYS &&
                   server.aof_last_incr_fsync_offset != server.aof_last_incr_size) {
            goto try_fsync;
        } else {
            /* All data is fsync'd already: Update fsynced_reploff_pending just in case.
             * This is needed to avoid a WAITAOF hang in case a module used RM_Call with the NO_AOF flag,
             * in which case primary_repl_offset will increase but fsynced_reploff_pending won't be updated
             * (because there's no reason, from the AOF POV, to call fsync) and then WAITAOF may wait on
             * the higher offset (which contains data that was only propagated to replicas, and not to AOF) */
            if (!sync_in_progress && server.aof_fsync != AOF_FSYNC_NO)
                atomic_store_explicit(&server.fsynced_reploff_pending, server.primary_repl_offset,
                                      memory_order_relaxed);
            return;
        }
    }

    if (server.aof_fsync == AOF_FSYNC_EVERYSEC) sync_in_progress = aofFsyncInProgress();

    if (server.aof_fsync == AOF_FSYNC_EVERYSEC && !force) {
        /* With this append fsync policy we do background fsyncing.
         * If the fsync is still in progress we can try to delay
         * the write for a couple of seconds. */
        if (sync_in_progress) {
            if (server.aof_flush_postponed_start == 0) {
                /* No previous write postponing, remember that we are
                 * postponing the flush and return. */
                server.aof_flush_postponed_start = server.mstime;
                return;
            } else if (server.mstime - server.aof_flush_postponed_start < 2000) {
                /* We were already waiting for fsync to finish, but for less
                 * than two seconds this is still ok. Postpone again. */
                return;
            }
            /* Otherwise, fall through, and go write since we can't wait
             * over two seconds. */
            server.aof_delayed_fsync++;
            serverLog(LL_NOTICE, "Asynchronous AOF fsync is taking too long (disk is busy?). Writing the AOF buffer "
                                 "without waiting for fsync to complete, this may slow down the server.");
        }
    }

    if (aof_sync_next_flush) {
        aof_sync_next_flush = 0;
    } else if (server.bio_aof_offload_enabled && server.aof_fsync == AOF_FSYNC_ALWAYS && !force &&
               /* Replicas write synchronously: offloading is not supported on replicas, which have no
                * dirty key tracking. A pending offloaded write is always
                * completed above before the synchronous path runs, so a role change loses nothing. */
               iAmPrimary() &&
               tryOffloadAofFlushToBio() == C_OK) {
        /* The offloaded job always fsyncs, even with no-appendfsync-on-rewrite
         * yes and a child running: replies are held until the fsync, so
         * skipping it would hold them for the whole rewrite. This is
         * deliberate, unlike the try_fsync path below. */
        return;
    }

    /* We want to perform a single write. This should be guaranteed atomic
     * at least if the filesystem we are writing is a real physical one.
     * While this will save us against the server being killed I don't think
     * there is much to do about the whole server stopping for power problems
     * or alike */

    if (server.aof_flush_sleep && sdslen(server.aof_buf)) {
        usleep(server.aof_flush_sleep);
    }

    size_t expected_len = sdslen(server.aof_buf);
    char hdr_buf[AOF_HDR_BUF_SIZE];
    aofHeader hdr;
    int record_ts =
        aofReplAlignmentActive() && server.aof_timestamp_enabled && server.aof_cur_timestamp < server.unixtime;
    aofPopulateHeader(&hdr, record_ts, server.aof_integrity_active);
    int hdr_len = aofFormatHeader(hdr_buf, sizeof(hdr_buf), server.aof_buf, sdslen(server.aof_buf), &hdr);
    struct iovec iov[2];
    int iovcnt = 0;

    if (hdr_len > 0) {
        expected_len += hdr_len;
        iov[iovcnt].iov_base = hdr_buf;
        iov[iovcnt].iov_len = hdr_len;
        iovcnt++;
    }
    iov[iovcnt].iov_base = server.aof_buf;
    iov[iovcnt].iov_len = sdslen(server.aof_buf);
    iovcnt++;

    latencyStartMonitor(latency);
    nwritten = aofWritev(server.aof_fd, iov, iovcnt);
    latencyEndMonitor(latency);
    /* We want to capture different events for delayed writes:
     * when the delay happens with a pending fsync, or with a saving child
     * active, and when the above two conditions are missing.
     * We also use an additional event name to save all samples which is
     * useful for graphing / monitoring purposes. */
    if (sync_in_progress) {
        latencyAddSampleIfNeeded("aof-write-pending-fsync", latency);
        latencyTraceIfNeeded(aof, aof_write_pending_fsync, latency);
    } else if (hasActiveChildProcess()) {
        latencyAddSampleIfNeeded("aof-write-active-child", latency);
        latencyTraceIfNeeded(aof, aof_write_active_child, latency);
    } else {
        latencyAddSampleIfNeeded("aof-write-alone", latency);
        latencyTraceIfNeeded(aof, aof_write_alone, latency);
    }
    latencyAddSampleIfNeeded("aof-write", latency);
    latencyTraceIfNeeded(aof, aof_write, latency);

    /* We performed the write so reset the postponed flush sentinel to zero. */
    server.aof_flush_postponed_start = 0;

    if (nwritten != (ssize_t)expected_len) {
        static time_t last_write_error_log = 0;
        int can_log = 0;

        /* Limit logging rate to 1 line per AOF_WRITE_LOG_ERROR_RATE seconds. */
        if ((server.unixtime - last_write_error_log) > AOF_WRITE_LOG_ERROR_RATE) {
            can_log = 1;
            last_write_error_log = server.unixtime;
        }

        /* Log the AOF write error and record the error code. */
        if (nwritten == -1) {
            if (can_log) {
                serverLog(LL_WARNING, "Error writing to the AOF file: %s", strerror(errno));
            }
            server.aof_last_write_errno = errno;
        } else {
            if (can_log) {
                serverLog(LL_WARNING,
                          "Short write while writing to "
                          "the AOF file: (nwritten=%lld, "
                          "expected=%lld)",
                          (long long)nwritten, (long long)expected_len);
            }

            if (ftruncate(server.aof_fd, server.aof_last_incr_size) == -1) {
                if (can_log) {
                    serverLog(LL_WARNING,
                              "Could not remove short write "
                              "from the append-only file. The server may refuse "
                              "to load the AOF the next time it starts.  "
                              "ftruncate: %s",
                              strerror(errno));
                }
            } else {
                /* If the ftruncate() succeeded we can set nwritten to
                 * -1 since there is no longer partial data into the AOF.
                 * ftruncate() doesn't move the file offset, so the retry
                 * relies on aof_fd being opened with O_APPEND. */
                nwritten = -1;
            }
            server.aof_last_write_errno = ENOSPC;
        }

        /* Handle the AOF write error. */
        if (server.aof_fsync == AOF_FSYNC_ALWAYS) {
            /* We can't recover when the fsync policy is ALWAYS since the reply
             * for the client is already in the output buffers (both writes and
             * reads), and the changes to the db can't be rolled back. Since we
             * have a contract with the user that on acknowledged or observed
             * writes are is synced on disk, we must exit. */
            serverLog(LL_WARNING,
                      "Can't recover from AOF write error when the AOF fsync policy is 'always'. Exiting...");
            exit(1);
        } else {
            /* Recover from failed write leaving data into the buffer. However
             * set an error to stop accepting writes as long as the error
             * condition is not cleared. */
            server.aof_last_write_status = C_ERR;

            /* Trim the sds buffer if there was a partial write, and there
             * was no way to undo it with ftruncate(2). */
            if (nwritten > 0) {
                server.aof_current_size += nwritten;
                server.aof_last_incr_size += nwritten;

                /* Part of the block is on disk: keep the rest so that it's completed
                 * before anything else, which may get a header, and chain the next
                 * block from this one. */
                if ((size_t)nwritten < (size_t)hdr_len) {
                    /* Failed during header write. Save remaining header and all data. */
                    server.aof_retry_buf = sdscatlen(server.aof_retry_buf, hdr_buf + nwritten, hdr_len - nwritten);
                    server.aof_retry_buf = sdscatlen(server.aof_retry_buf, server.aof_buf, sdslen(server.aof_buf));
                } else {
                    /* Header fully written, failed during data write. */
                    size_t data_written = nwritten - hdr_len;
                    server.aof_retry_buf = sdscatlen(server.aof_retry_buf, server.aof_buf + data_written, sdslen(server.aof_buf) - data_written);
                }
                sdsclear(server.aof_buf);
                aofHeaderWritten(&hdr);
            }
            /* Leave replication alignment on write error so replica-only traffic
             * such as PUBLISH or PING cannot grow aof_buf unboundedly while disk
             * writes fail. */
            aofLeaveReplAlignment();
            return; /* We'll try again on the next call... */
        }
    } else {
        /* Successful write(2). If AOF was in error state, restore the
         * OK state and log the event. */
        if (server.aof_last_write_status == C_ERR) {
            serverLog(LL_NOTICE, "AOF write error looks solved. The server can write again.");
            server.aof_last_write_status = C_OK;
        }
        aofHeaderWritten(&hdr);
    }
    server.aof_current_size += nwritten;
    server.aof_last_incr_size += nwritten;

    /* Re-use AOF buffer when it is small enough. The maximum comes from the
     * arena size of 4k minus some overhead (but is otherwise arbitrary). */
    if ((sdslen(server.aof_buf) + sdsavail(server.aof_buf)) < 4000) {
        sdsclear(server.aof_buf);
    } else {
        sdsfree(server.aof_buf);
        server.aof_buf = sdsempty();
    }

try_fsync:
    /* Don't fsync if no-appendfsync-on-rewrite is set to yes and there are
     * children doing I/O in the background. */
    if (server.aof_no_fsync_on_rewrite && hasActiveChildProcess()) return;

    /* Perform the fsync if needed. */
    if (server.aof_fsync == AOF_FSYNC_ALWAYS) {
        /* valkey_fsync is defined as fdatasync() for Linux in order to avoid
         * flushing metadata. */
        latencyStartMonitor(latency);
        /* Let's try to get this data on the disk. To guarantee data safe when
         * the AOF fsync policy is 'always', we should exit if failed to fsync
         * AOF (see comment next to the exit(1) after write error above). */
        if (valkey_fsync(server.aof_fd) == -1) {
            serverLog(LL_WARNING,
                      "Can't persist AOF for fsync error when the "
                      "AOF fsync policy is 'always': %s. Exiting...",
                      strerror(errno));
            exit(1);
        }
        latencyEndMonitor(latency);
        latencyAddSampleIfNeeded("aof-fsync-always", latency);
        latencyTraceIfNeeded(aof, aof_fsync_always, latency);

        server.aof_last_incr_fsync_offset = server.aof_last_incr_size;
        server.aof_last_fsync = server.mstime;
        atomic_store_explicit(&server.fsynced_reploff_pending, server.primary_repl_offset, memory_order_relaxed);
    } else if (server.aof_fsync == AOF_FSYNC_EVERYSEC && server.mstime - server.aof_last_fsync >= 1000) {
        if (!sync_in_progress) {
            aof_background_fsync(server.aof_fd);
            server.aof_last_incr_fsync_offset = server.aof_last_incr_size;
        }
        server.aof_last_fsync = server.mstime;
    }
}

sds catAppendOnlyGenericCommand(sds dst, int argc, robj **argv) {
    char buf[32];
    char llstr[LONG_STR_SIZE];
    int len, j;

    buf[0] = '*';
    len = 1 + ll2string(buf + 1, sizeof(buf) - 1, argc);
    buf[len++] = '\r';
    buf[len++] = '\n';
    dst = sdscatlen(dst, buf, len);

    for (j = 0; j < argc; j++) {
        robj *o = argv[j];
        char *p;
        size_t plen;
        if (sdsEncodedObject(o)) {
            p = objectGetVal(o);
            plen = sdslen(objectGetVal(o));
        } else {
            p = llstr;
            plen = ll2string(llstr, sizeof(llstr), (long)objectGetVal(o));
        }
        buf[0] = '$';
        len = 1 + ll2string(buf + 1, sizeof(buf) - 1, plen);
        buf[len++] = '\r';
        buf[len++] = '\n';
        dst = sdscatlen(dst, buf, len);
        dst = sdscatlen(dst, p, plen);
        dst = sdscatlen(dst, "\r\n", 2);
    }
    return dst;
}

/* Generate a piece of timestamp annotation for AOF if current record timestamp
 * in AOF is not equal server unix time. If we specify 'force' argument to 1,
 * we would generate one without check, currently, it is useful in AOF rewriting
 * child process which always needs to record one timestamp at the beginning of
 * rewriting AOF.
 *
 * Timestamp annotation format is "#TS:${timestamp}\r\n". "TS" is short of
 * timestamp and this method could save extra bytes in AOF. */
sds genAofTimestampAnnotationIfNeeded(int force) {
    sds ts = NULL;

    if (force || server.aof_cur_timestamp < server.unixtime) {
        server.aof_cur_timestamp = force ? time(NULL) : server.unixtime;
        ts = sdscatfmt(sdsempty(), "#TS:%I\r\n", (long long)server.aof_cur_timestamp);
        serverAssert(sdslen(ts) <= AOF_ANNOTATION_LINE_MAX_LEN);
    }
    return ts;
}

/* Write the given command to the aof file.
 * dictid - dictionary id the command should be applied to,
 *          this is used in order to decide if a `select` command
 *          should also be written to the aof. Value of -1 means
 *          to avoid writing `select` command in any case.
 * argv   - The command to write to the aof.
 * argc   - Number of values in argv
 *
 * If AOF is not actively writing (i.e. not AOF_ON, and not in an active
 * rewrite), this function returns immediately without side effects.
 */
void feedAppendOnlyFile(int dictid, robj **argv, int argc) {
    serverAssert(dictid == -1 || (dictid >= 0 && dictid < server.dbnum));

    /* The caller (propagateNow) only checks AOF_OFF. We additionally skip
     * AOF_WAIT_REWRITE without an active rewrite child, since aof_buf
     * data has nowhere to be merged from in that transient state. */
    if (!(server.aof_state == AOF_ON ||
          (server.aof_state == AOF_WAIT_REWRITE && server.child_type == CHILD_TYPE_AOF))) {
        return;
    }

    /* Feed timestamp if needed */
    if (server.aof_timestamp_enabled) {
        sds ts = genAofTimestampAnnotationIfNeeded(0);
        if (ts != NULL) {
            server.aof_buf = sdscatsds(server.aof_buf, ts);
            sdsfree(ts);
        }
    }

    /* The DB this command was targeting is not the same as the last command
     * we appended. To issue a SELECT command is needed. */
    aofSelectDb(dictid);

    /* All commands should be propagated the same way in AOF as in replication.
     * No need for AOF-specific translation. */
    server.aof_buf = catAppendOnlyGenericCommand(server.aof_buf, argc, argv);
}

/* ----------------------------------------------------------------------------
 * AOF loading
 * ------------------------------------------------------------------------- */

/* Commands are always executed in the context of a client, so in
 * order to load the append only file we need to create a fake client. */
struct client *createAOFClient(void) {
    struct client *c = createClient(NULL);

    c->id = CLIENT_ID_AOF; /* So modules can identify it's the AOF client. */

    /* The AOF client is not subject to ACL checks because all commands present
     * in the AOF file must be replayed. */
    c->user = NULL;

    /*
     * The AOF client should never be blocked (unlike primary
     * replication connection).
     * This is because blocking the AOF client might cause
     * deadlock (because potentially no one will unblock it).
     * Also, if the AOF client will be blocked just for
     * background processing there is a chance that the
     * command execution order will be violated.
     */
    c->raw_flag1 = 0;
    c->raw_flag2 = 0;
    c->flag.deny_blocking = 1;
    c->flag.fake = 1;

    /* We set the fake client as a replica waiting for the synchronization
     * so that the server will not try to send replies to this client. */
    initClientReplicationData(c);
    c->repl_data->repl_state = REPLICA_STATE_WAIT_BGSAVE_START;
    return c;
}

/* A verified integrity block up to this size is read from the file only once:
 * it's checked in memory and then read from there, as a read cache in front of
 * the file. Larger blocks are read again from the file after the check. The limit
 * bounds the memory used while loading. A block normally holds the writes of one
 * event loop iteration, which is far smaller, and for a larger block the second,
 * sequential read costs little compared to the block itself. */
#define AOF_LOAD_BLOCK_BUF_MAX (1024 * 1024)

typedef struct {
    FILE *fp;
    int verify_crc;
    uint64_t crc;
    char *block; /* Rest of a verified block, read before fp. NULL when used up. */
    size_t block_len, block_pos;
    off_t block_offset; /* File offset of the block's first byte. */
} aofReadCtx;

/* File offset of the next byte to read. */
static off_t aofReadOffset(aofReadCtx *rctx) {
    return rctx->block ? rctx->block_offset + (off_t)rctx->block_pos : ftello(rctx->fp);
}

/* Takes up to len bytes from the block in memory, and returns how many. */
static size_t aofBlockRead(aofReadCtx *rctx, void *buf, size_t len, int line) {
    if (!rctx->block) return 0;
    const char *p = rctx->block + rctx->block_pos;
    size_t n = rctx->block_len - rctx->block_pos;
    if (len < n) n = len;
    if (line) {
        const char *nl = memchr(p, '\n', n);
        if (nl) n = nl - p + 1;
    }
    memcpy(buf, p, n);
    rctx->block_pos += n;
    if (rctx->block_pos == rctx->block_len) rctx->block = NULL;
    return n;
}

/* Like fgets, but reads the block in memory first. */
static char *aofReadLine(aofReadCtx *rctx, char *buf, int size) {
    size_t n = aofBlockRead(rctx, buf, size - 1, 1);
    if (n == 0) return fgets(buf, size, rctx->fp);
    buf[n] = '\0';
    /* A line that goes on past the block continues in the file. */
    if (buf[n - 1] != '\n' && n < (size_t)size - 1) {
        if (fgets(buf + n, size - (int)n, rctx->fp) == NULL && ferror(rctx->fp)) return NULL;
    }
    return buf;
}

/* Adapts fread to the read_fn signature used by parseRespCommandFromReader. */
static size_t aofFileReader(void *ctx, void *buf, size_t len) {
    return fread(buf, len, 1, (FILE *)ctx) == 1 ? len : 0;
}

/* Adapts fgets to the readline_fn signature used by parseRespCommandFromReader. */
static char *aofFileReadLine(void *ctx, char *buf, int size) {
    return fgets(buf, size, (FILE *)ctx);
}

/* Like aofFileReader, for a file with integrity: reads the verified block in
 * memory first, and updates the CRC of a RESP base. */
static size_t aofIntegrityReader(void *ctx, void *buf, size_t len) {
    aofReadCtx *rctx = ctx;
    size_t n = aofBlockRead(rctx, buf, len, 0);
    if (n < len && fread((char *)buf + n, len - n, 1, rctx->fp) != 1) return 0;
    if (rctx->verify_crc) rctx->crc = crc64(rctx->crc, buf, len);
    return len;
}

/* Like aofFileReadLine, for a file with integrity. */
static char *aofIntegrityReadLine(void *ctx, char *buf, int size) {
    aofReadCtx *rctx = ctx;
    if (aofReadLine(rctx, buf, size) == NULL) return NULL;
    if (rctx->verify_crc) rctx->crc = crc64(rctx->crc, (unsigned char *)buf, strlen(buf));
    return buf;
}

/* Read a "<prefix><number>\r\n" line through readline_fn and parse the number
 * into *out. Returns RESP_PARSE_OK, RESP_PARSE_EOF, or RESP_PARSE_FMTERR. */
static respParseResult readRespNumberLine(char *(*readline_fn)(void *ctx, char *buf, int size),
                                          void *ctx,
                                          char prefix,
                                          long *out) {
    char buf[LONG_STR_SIZE + 3];

    if (readline_fn(ctx, buf, sizeof(buf)) == NULL) return RESP_PARSE_EOF;
    if (buf[0] != prefix) return RESP_PARSE_FMTERR;
    char *newline = strchr(buf, '\n');
    /* An over-long line is malformed and would desync the stream. */
    if (!newline) return strlen(buf) == sizeof(buf) - 1 ? RESP_PARSE_FMTERR : RESP_PARSE_EOF;
    if (newline[-1] != '\r') return RESP_PARSE_FMTERR;
    if (!string2l(buf + 1, newline - buf - 2, out)) return RESP_PARSE_FMTERR;
    return RESP_PARSE_OK;
}

/* Read one RESP command (*<argc>\r\n followed by argc $<len>\r\n<data>\r\n
 * arguments) through read_fn into a freshly allocated argv. On RESP_PARSE_OK
 * the caller owns argv and its objects.
 *
 * read_fn must read exactly len bytes into buf and return len on success or 0
 * on failure. readline_fn reads the *<argc> and $<len> lines like fgets. ctx is
 * passed back untouched so the source (rio, FILE, ...) is opaque to this parser.
 *
 * Returns RESP_PARSE_OK, RESP_PARSE_EOF if the bytes could not be read,
 * RESP_PARSE_FMTERR if the input is malformed, or RESP_PARSE_OOM if it is too
 * large to allocate. On error any partial allocation is freed and the outputs
 * are left untouched. */
respParseResult parseRespCommandFromReader(size_t (*read_fn)(void *ctx, void *buf, size_t len),
                                           char *(*readline_fn)(void *ctx, char *buf, int size),
                                           void *ctx,
                                           int *argc_out,
                                           robj ***argv_out) {
    long argc;
    int j;
    respParseResult result = readRespNumberLine(readline_fn, ctx, '*', &argc);
    if (result != RESP_PARSE_OK) return result;
    if (argc < 1 || argc > INT_MAX || (size_t)argc > SIZE_MAX / sizeof(robj *)) return RESP_PARSE_FMTERR;

    robj **argv = ztrymalloc(sizeof(robj *) * argc);
    if (argv == NULL) return RESP_PARSE_OOM;
    for (j = 0; j < argc; j++) {
        long len;
        result = readRespNumberLine(readline_fn, ctx, '$', &len);
        if (result != RESP_PARSE_OK) goto err;
        /* A negative len would become a huge size_t. */
        if (len < 0) {
            result = RESP_PARSE_FMTERR;
            goto err;
        }

        sds argsds = sdstrynewlen(SDS_NOINIT, len);
        if (argsds == NULL) {
            result = RESP_PARSE_OOM;
            goto err;
        }
        if (len && read_fn(ctx, argsds, len) == 0) {
            sdsfree(argsds);
            result = RESP_PARSE_EOF;
            goto err;
        }
        argv[j] = createObject(OBJ_STRING, argsds);

        /* Discard the trailing \r\n, validating it is exactly \r\n. */
        char crlf[2];
        if (read_fn(ctx, crlf, 2) == 0) {
            j++; /* argv[j] was assigned above; free it too. */
            result = RESP_PARSE_EOF;
            goto err;
        }
        if (crlf[0] != '\r' || crlf[1] != '\n') {
            j++; /* argv[j] was assigned above; free it too. */
            result = RESP_PARSE_FMTERR;
            goto err;
        }
    }

    *argc_out = (int)argc;
    *argv_out = argv;
    return RESP_PARSE_OK;

err:
    for (int k = 0; k < j; k++) decrRefCount(argv[k]);
    zfree(argv);
    return result;
}

/* Run one command that has already been parsed into argv/argc, using a fake
 * client. This is used when we replay commands while loading data. The fake
 * client sends no reply and is never allowed to block.
 *
 * The fake client takes over argv. When this function returns, argv has
 * already been freed (running the command can change argv, so we free the
 * client's own argv, not the pointer that was passed in).
 *
 * Returns LOAD_CMD_OK if the command ran, or LOAD_CMD_MULTI_START if it ran and
 * was a MULTI. Returns LOAD_CMD_ERR_UNKNOWN if the command name is not known, or
 * LOAD_CMD_ERR if the number of arguments is wrong. In the error cases *err is
 * set to a short message that the caller must free.
 *
 * With LOAD_CMD_SOURCE_INLINE_REPL the caller is replaying individual
 * replicated commands, so MULTI/EXEC are skipped rather than queued into a
 * transaction, and only commands a primary replicates are allowed. */
loadCommandResult loadCommandFromArgv(client *fakeClient, robj **argv, int argc, loadCommandSource source, sds *err) {
    struct serverCommand *cmd;

    fakeClient->argc = argc;
    fakeClient->argv = argv;
    fakeClient->argv_len = argc;

    fakeClient->cmd = fakeClient->lastcmd = cmd = lookupCommand(argv, argc);
    if ((!cmd && !commandCheckExistence(fakeClient, err)) || (cmd && !commandCheckArity(cmd, argc, err))) {
        /* An unknown command's error text can echo user data; an arity error
         * cannot. Report them distinctly so the caller can redact. */
        loadCommandResult res = (cmd == NULL) ? LOAD_CMD_ERR_UNKNOWN : LOAD_CMD_ERR;
        freeClientArgv(fakeClient);
        return res;
    }

    /* A caller replaying individual commands skips MULTI/EXEC framing so each
     * command applies immediately instead of being queued into a transaction. */
    if (source == LOAD_CMD_SOURCE_INLINE_REPL && (cmd->proc == multiCommand || cmd->proc == execCommand)) {
        serverLog(LL_DEBUG, "Skipping %s command while replaying individual commands", cmd->fullname);
        freeClientArgv(fakeClient);
        return LOAD_CMD_OK;
    }

    /* Inline replication only runs commands a primary replicates. Otherwise a
     * crafted RDB could run any command through the fake client, which bypasses
     * ACL checks. */
    if (source == LOAD_CMD_SOURCE_INLINE_REPL && !(cmd->flags & (CMD_WRITE | CMD_MAY_REPLICATE))) {
        *err = sdscatfmt(sdsempty(), "command '%s' is not a replicable write", cmd->fullname);
        freeClientArgv(fakeClient);
        return LOAD_CMD_ERR;
    }

    /* Note whether this command is a MULTI before running it, so the caller
     * replaying an AOF can track transaction boundaries. */
    loadCommandResult res = (cmd->proc == multiCommand) ? LOAD_CMD_MULTI_START : LOAD_CMD_OK;

    /* Run the command in the context of a fake client */
    if (fakeClient->flag.multi && fakeClient->cmd->proc != execCommand) {
        /* Note: we don't have to attempt calling evalGetCommandFlags,
         * since this is a replay, the checks in processCommand are not made
         * anyway.*/
        queueMultiCommand(fakeClient, cmd->flags);
    } else {
        cmd->proc(fakeClient);
    }

    /* The fake client should not have a reply */
    serverAssert(fakeClient->bufpos == 0 && listLength(fakeClient->reply) == 0);

    /* The fake client should never get blocked */
    serverAssert(fakeClient->flag.blocked == 0);

    /* Clean up. Command code may have changed argv/argc so we use the
     * argv/argc of the client instead of the local variables. */
    freeClientArgv(fakeClient);
    return res;
}

/* Chains a header line into crc, without its checksum value. */
uint64_t aofChecksumHeader(uint64_t crc, const char *line, size_t linelen, const aofHeader *hdr) {
    crc = crc64(crc, (const unsigned char *)line, hdr->checksum_start);
    return crc64(crc, (const unsigned char *)line + hdr->checksum_end, linelen - hdr->checksum_end);
}

/* Reads the len bytes of an integrity block from fp and chains them into *crc,
 * which already covers the block's header. If buf isn't NULL, the bytes are also
 * stored there, and it must hold len bytes. Returns C_ERR on a short read. */
int aofChecksumBlock(FILE *fp, long long len, char *buf, uint64_t *crc) {
    if (buf) {
        if (len && fread(buf, len, 1, fp) != 1) return C_ERR;
        *crc = crc64(*crc, (unsigned char *)buf, len);
        return C_OK;
    }
    unsigned char chunk[16 * 1024];
    while (len > 0) {
        size_t n = len > (long long)sizeof(chunk) ? sizeof(chunk) : (size_t)len;
        if (fread(chunk, n, 1, fp) != 1) return C_ERR;
        *crc = crc64(*crc, chunk, n);
        len -= n;
    }
    return C_OK;
}

/* Returns true if the command is only ever for replicas and must be skipped
 * when loading a repl-aligned AOF file (its wire bytes still count toward the
 * replication offset). Matches by command handler (respecting rename-command)
 * with a name fallback when a command is disabled. */
bool aofIsReplicaOnlyCommand(struct serverCommand *cmd, robj **argv, int argc) {
    if (argc < 1 || !sdsEncodedObject(argv[0])) return false;
    const char *name = objectGetVal(argv[0]);
    const char *arg = (argc > 1 && sdsEncodedObject(argv[1])) ? objectGetVal(argv[1]) : "";

    if (cmd ? cmd->proc == pingCommand : !strcasecmp(name, "ping")) return true;
    if (cmd ? cmd->proc == publishCommand : !strcasecmp(name, "publish")) return true;
    if (cmd ? cmd->proc == spublishCommand : !strcasecmp(name, "spublish")) return true;
    if (cmd ? cmd->proc == replconfCommand : !strcasecmp(name, "replconf")) return !strcasecmp(arg, "getack");
    if (cmd ? cmd->proc == clusterCommand : !strcasecmp(name, "cluster"))
        return !strcasecmp(arg, "setslot") || !strcasecmp(arg, "failover");
    return false;
}

/* Parses an AOF header line, including its CRLF, as specified in
 * design-docs/aof-header-spec.md. Unknown fields are ignored. Returns C_OK and
 * fills *hdr, or C_ERR with *err describing the problem. */
int aofParseHeader(const char *line, size_t linelen, aofHeader *hdr, const char **err) {
    const char *p = line, *end = line + linelen;

    memset(hdr, 0, sizeof(*hdr));
    if (linelen < 7 || memcmp(p, "#HDR:", 5) || end[-2] != '\r' || end[-1] != '\n') {
        *err = "malformed header line";
        return C_ERR;
    }
    end -= 2;
    p += 5;
    if (end - p < 3 || memcmp(p, "v1;", 3)) {
        *err = "unsupported header version";
        return C_ERR;
    }
    p += 3;

    /* Keys and values are printable characters, without ':' in keys and ';' in either. */
    int seen_len = 0;
    while (p < end) {
        const char *key = p;
        while (p < end && *p != ':' && *p != ';' && isgraph((unsigned char)*p)) p++;
        if (p == end || *p != ':' || p == key) {
            *err = "malformed field";
            return C_ERR;
        }
        size_t keylen = p - key;
        const char *val = ++p;
        while (p < end && *p != ';' && isgraph((unsigned char)*p)) p++;
        if (p == end || *p != ';') {
            *err = "malformed field";
            return C_ERR;
        }
        size_t vallen = p++ - val;

        if (keylen == 3 && !memcmp(key, "len", 3)) {
            if (seen_len) {
                *err = "duplicate len field";
                return C_ERR;
            }
            if (!string2ll(val, vallen, &hdr->len) || hdr->len < 0) {
                *err = "invalid len";
                return C_ERR;
            }
            seen_len = 1;
        } else if (keylen == 8 && !memcmp(key, "checksum", 8)) {
            if (hdr->has_checksum) {
                *err = "duplicate checksum field";
                return C_ERR;
            }
            if (!aofParseUint64(val, vallen, &hdr->checksum)) {
                *err = "invalid checksum";
                return C_ERR;
            }
            hdr->has_checksum = 1;
            hdr->checksum_start = val - line;
            hdr->checksum_end = hdr->checksum_start + vallen;
        } else if (keylen == 2 && !memcmp(key, "ts", 2)) {
            if (hdr->has_ts) {
                *err = "duplicate ts field";
                return C_ERR;
            }
            if (!string2ll(val, vallen, &hdr->ts) || hdr->ts < 0) {
                *err = "invalid ts";
                return C_ERR;
            }
            hdr->has_ts = 1;
        }
    }
    if (!seen_len) {
        *err = "missing len field";
        return C_ERR;
    }
    return C_OK;
}

/* Parse the complete, terminal CRC annotation of a RESP base. */
bool aofParseBaseCrc(const char *line, uint64_t *crc) {
    size_t len = strlen(line), prefix = strlen(AOF_CRC);
    uint64_t value;
    if (len <= prefix + 2 || memcmp(line, AOF_CRC, prefix) || strcmp(line + len - 2, "\r\n") ||
        !aofParseUint64(line + prefix, len - prefix - 2, &value)) return false;
    if (crc) *crc = value;
    return true;
}

/* RESP snapshot position, immediately before the optional #CRC line.
 * Parse the fixed field order strictly: a partial or malformed footer must
 * never qualify a snapshot for partial resynchronization. */
int aofParseReplFooter(const char *line, rdbSaveInfo *rsi) {
    const char prefix[] = AOF_REPL_V1 "id:";
    if (strncmp(line, prefix, sizeof(prefix) - 1)) return C_ERR;
    const char *id = line + sizeof(prefix) - 1;
    if (strlen(id) < CONFIG_RUN_ID_SIZE || strncmp(id + CONFIG_RUN_ID_SIZE, ";offset:", 8)) return C_ERR;
    for (int i = 0; i < CONFIG_RUN_ID_SIZE; i++) {
        if (!isxdigit((unsigned char)id[i])) return C_ERR;
    }
    const char *off = id + CONFIG_RUN_ID_SIZE + 8;
    const char *sep = strchr(off, ';');
    long long offset, db;
    if (!sep || strncmp(sep, ";db:", 4) || !string2ll(off, sep - off, &offset) || offset < 0) return C_ERR;
    const char *dbstr = sep + 4;
    const char *end = strchr(dbstr, ';');
    if (!end || strcmp(end, ";\r\n") || !string2ll(dbstr, end - dbstr, &db) || db < 0 || db > INT_MAX) return C_ERR;
    if (rsi) {
        memcpy(rsi->repl_id, id, CONFIG_RUN_ID_SIZE);
        rsi->repl_id[CONFIG_RUN_ID_SIZE] = '\0';
        rsi->repl_id_is_set = 1;
        rsi->repl_offset = offset;
        rsi->repl_stream_db = (int)db;
    }
    return C_OK;
}

/* Truncate 'aof_filepath' to 'valid_up_to' bytes and fsync it so the new file
 * size is durable before any later manifest update marks the file non-final.
 * Returns C_OK on success, C_ERR on failure (logging the cause). */
static int aofTruncateAndFsync(const char *aof_filepath, const char *filename, off_t valid_up_to) {
    int fd;
    do {
        fd = open(aof_filepath, O_WRONLY);
    } while (fd == -1 && errno == EINTR);
    if (fd == -1) {
        serverLog(LL_WARNING, "Error opening the AOF file %s for truncation: %s", filename, strerror(errno));
        return C_ERR;
    }

    int res;
    do {
        res = ftruncate(fd, valid_up_to);
    } while (res == -1 && errno == EINTR);
    if (res == -1) {
        serverLog(LL_WARNING, "Error truncating the AOF file %s: %s", filename, strerror(errno));
        close(fd);
        return C_ERR;
    }

    if (aofFsyncFdRetry(fd) == -1) {
        serverLog(LL_WARNING, "Error fsyncing the truncated AOF file %s: %s", filename, strerror(errno));
        close(fd);
        return C_ERR;
    }

    if (close(fd) == -1) {
        serverLog(LL_WARNING, "Error closing the truncated AOF file %s: %s", filename, strerror(errno));
        return C_ERR;
    }

    return C_OK;
}

/* Replay an append log file described by 'ai'. On success AOF_OK or AOF_TRUNCATED
 * is returned, otherwise one of AOF_OPEN_ERR, AOF_NOT_EXIST, AOF_EMPTY, AOF_FAILED.
 *
 * 'ai->integrity' tells whether the file was written with integrity: an INCR file
 * then has integrity headers, and a RESP base file ends with its CRC. They are
 * verified only when aof-integrity-check is enabled. 'ai->repl_aligned' and
 * 'ai->repl_stream_db' select the starting DB and skip replica-only commands
 * unconditionally (even when 'repl' is NULL, e.g. DEBUG LOADAOF). 'last_file'
 * tells whether it's the last file of the AOF; only the last file may be truncated
 * on an unexpected EOF. If 'repl' isn't NULL, it tracks the replication ID,
 * offset, and stream DB across files. */
int loadSingleAppendOnlyFile(const aofInfo *ai, int last_file, rdbSaveInfo *repl) {
    char *filename = ai->file_name;
    aof_file_type type = ai->file_type;
    int integrity = ai->integrity;
    struct client *fakeClient;
    struct valkey_stat sb;
    int old_aof_state = server.aof_state;
    int verify = integrity && server.aof_integrity_check && type == AOF_FILE_TYPE_INCR;
    int verify_crc = integrity && server.aof_integrity_check && type == AOF_FILE_TYPE_BASE;
    int crc_seen = 0;
    int is_rdb = 0;
    off_t footer_end = 0;
    char *block_buf = NULL; /* Holds verified blocks up to AOF_LOAD_BLOCK_BUF_MAX. */
    size_t block_buf_size = 0;
    long loops = 0;
    off_t valid_up_to = 0;        /* Offset of latest well-formed command loaded. */
    off_t valid_before_multi = 0; /* Offset before MULTI command loaded. */
    long long cur_off = ai->has_repl ? ai->repl_offset : 0;
    long long off_before_multi = cur_off;
    off_t last_progress_report_size = 0;
    int ret = AOF_OK;

    /* End of the last verified integrity block. Every command in an integrity file
     * must lie entirely before it. */
    off_t integrity_validated_until = 0;

    if (ai->repl_aligned && (ai->repl_stream_db < 0 || ai->repl_stream_db >= server.dbnum)) {
        serverLog(LL_WARNING, "AOF file %s specifies invalid repl-stream-db %d (databases=%d)", filename,
                  ai->repl_stream_db, server.dbnum);
        return AOF_FAILED;
    }

    sds aof_filepath = makePath(server.aof_dirname, filename);
    FILE *fp = fopen(aof_filepath, "r");
    if (fp == NULL) {
        int en = errno;
        if (valkey_stat(aof_filepath, &sb) == 0 || errno != ENOENT) {
            serverLog(LL_WARNING, "Fatal error: can't open the append log file %s for reading: %s", filename,
                      strerror(en));
            sdsfree(aof_filepath);
            return AOF_OPEN_ERR;
        } else {
            serverLog(LL_WARNING, "The append log file %s doesn't exist: %s", filename, strerror(errno));
            sdsfree(aof_filepath);
            return AOF_NOT_EXIST;
        }
    }

    if (valkey_fstat(fileno(fp), &sb) == -1) {
        serverLog(LL_WARNING, "Fatal error: can't fstat the append log file %s: %s", filename, strerror(errno));
        fclose(fp);
        sdsfree(aof_filepath);
        return AOF_OPEN_ERR;
    }
    off_t file_size = sb.st_size;
    /* Once the chain is broken, a later INCR cannot establish a new position.
     * A final empty ordinary INCR after a snapshot has no effects to replay. */
    if (type == AOF_FILE_TYPE_INCR && repl && repl->repl_id_is_set) {
        if (!ai->has_repl) {
            if (file_size || ai->repl_aligned || !last_file) repl->repl_id_is_set = 0;
        } else if (repl->repl_offset != ai->repl_offset) {
            serverLog(LL_WARNING,
                      "Replication offset gap between AOF files (previous ended at %lld, %s starts at %lld); "
                      "ignoring AOF replication offset",
                      repl->repl_offset, filename, ai->repl_offset);
            repl->repl_id_is_set = 0;
        } else {
            /* Even an empty file can establish a new replication ID. */
            memcpy(repl->repl_id, ai->repl_id, sizeof(repl->repl_id));
            repl->repl_stream_db = ai->repl_stream_db;
        }
    }
    if (file_size == 0) {
        fclose(fp);
        sdsfree(aof_filepath);
        return AOF_EMPTY;
    }

    /* Temporarily disable AOF, to prevent EXEC from feeding a MULTI
     * to the same file we're about to read. */
    server.aof_state = AOF_OFF;

    client *old_cur_client = server.current_client;
    client *old_exec_client = server.executing_client;
    fakeClient = createAOFClient();
    server.current_client = server.executing_client = fakeClient;
    if (ai->repl_aligned) selectDb(fakeClient, ai->repl_stream_db);

    /* Check if the AOF starts with a plain or streaming-compressed RDB (it may
     * be an RDB-encoded base AOF or old-style RDB-preamble AOF). In that case,
     * load the RDB and then continue with any old-style AOF tail. */
    char sig[6]; /* "REDIS0", "VALKEY", or the three-byte "VCS" prefix. */
    size_t siglen = fread(sig, 1, sizeof(sig), fp);
    if (!rdbHasFileSignature(sig, siglen)) {
        /* Not in RDB format, seek back at 0 offset. */
        if (fseek(fp, 0, SEEK_SET) == -1) goto readerr;
    } else {
        /* Only the snapshot can establish a position from RDB AUX fields. */
        if (type != AOF_FILE_TYPE_BASE) goto fmterr;
        is_rdb = 1;
        rio rdb;
        int old_style = !strcmp(filename, server.aof_filename);
        if (old_style)
            serverLog(LL_NOTICE, "Reading RDB preamble from AOF file...");
        else
            serverLog(LL_NOTICE, "Reading RDB base file on AOF loading...");

        if (fseek(fp, 0, SEEK_SET) == -1) goto readerr;
        rioInitWithFile(&rdb, fp);
        rioSetFileBuffer(&rdb, RIO_FILE_BUFFER_SIZE);
        rdbSaveInfo rsi = RDB_SAVE_INFO_INIT;
        int rdb_ret = rdbLoadRio(&rdb, RDBFLAGS_AOF_PREAMBLE | (verify_crc ? RDBFLAGS_AOF_INTEGRITY : 0),
                                 repl ? &rsi : NULL, aof_filepath);
        /* Seek fp back over the bytes the rio read ahead. Its read-ahead may
         * have set the EOF indicator of fp, so readerr can't tell a failed seek
         * from a truncated file. */
        if (!rioReleaseFileBuffer(&rdb) && rdb_ret == RDB_OK) {
            serverLog(LL_WARNING, "Error seeking in the append only file %s: %s", filename, strerror(errno));
            ret = AOF_FAILED;
            goto cleanup;
        }
        if (rdb_ret != RDB_OK) {
            if (old_style)
                serverLog(LL_WARNING, "Error reading the RDB preamble of the AOF file %s, AOF loading aborted",
                          filename);
            else
                serverLog(LL_WARNING, "Error reading the RDB base file %s, AOF loading aborted", filename);

            ret = AOF_FAILED;
            goto cleanup;
        } else {
            /* rdbLoadRio() leaves fp at the first byte after the RDB, where an
             * old-style AOF tail starts. A base written with integrity has none,
             * since its RDB checksum wouldn't cover it. */
            if (verify_crc && getc(fp) != EOF) {
                serverLog(LL_WARNING, "AOF base file %s has data after its RDB", filename);
                goto fmterr;
            }
            verify_crc = 0; /* The RDB has its own checksum. */
            /* An RDB base records the replication offset in AUX fields. */
            if (repl && rsi.repl_id_is_set && rsi.repl_offset >= 0 && rsi.repl_stream_db >= 0 &&
                rsi.repl_stream_db < server.dbnum)
                *repl = rsi;
            valid_up_to = ftello(fp);
            loadingAbsProgress(valid_up_to);
            last_progress_report_size = valid_up_to;
            if (old_style) serverLog(LL_NOTICE, "Reading the remaining AOF tail...");
        }
    }

    aofReadCtx rctx = {.fp = fp, .verify_crc = verify_crc};

    /* Read the actual AOF file, in REPL format, command by command. */
    while (1) {
        int argc = 0;
        robj **argv = NULL;
        char buf[AOF_ANNOTATION_LINE_MAX_LEN];

        /* Serve the clients from time to time */
        if (!(loops++ % 1024)) {
            off_t progress_delta = ftello(fp) - last_progress_report_size;
            loadingIncrProgress(progress_delta);
            last_progress_report_size += progress_delta;
            processEventsWhileBlocked();
            processModuleLoadingProgressEvent(1);
        }
        int ch;
        if (rctx.block) {
            ch = (unsigned char)rctx.block[rctx.block_pos];
        } else {
            ch = getc(fp);
            if (ch == EOF) {
                if (feof(fp)) {
                    break;
                } else {
                    goto readerr;
                }
            }
            ungetc(ch, fp);
        }
        if (ch == '#') {
            /* A line without a newline at the end of the file is a torn annotation.
             * Treat it as a short read. Otherwise the next write would be appended
             * to the torn line, and the next load would fail. */
            if (aofReadLine(&rctx, buf, sizeof(buf)) == NULL || feof(fp)) goto readerr;
            if (repl && type == AOF_FILE_TYPE_BASE && !is_rdb) {
                if (!strncmp(buf, AOF_REPL_V1, strlen(AOF_REPL_V1))) {
                    off_t end = ftello(fp);
                    if (footer_end || aofParseReplFooter(buf, repl) != C_OK || repl->repl_stream_db >= server.dbnum ||
                        (integrity && end == file_size))
                        repl->repl_id_is_set = 0;
                    footer_end = end;
                } else if (footer_end && integrity && ftello(fp) == file_size &&
                           file_size - (off_t)strlen(buf) == footer_end && aofParseBaseCrc(buf, NULL)) {
                    /* Even with verification disabled, allow just one terminal CRC. */
                    footer_end = file_size;
                }
            }
            if (verify_crc && !strncmp(buf, AOF_CRC, strlen(AOF_CRC))) {
                uint64_t expected;
                if (!aofParseBaseCrc(buf, &expected) || expected != rctx.crc) {
                    serverLog(LL_WARNING, "AOF base file %s checksum mismatch", filename);
                    goto fmterr;
                }
                /* Nothing may follow it, as it wouldn't be covered. */
                if (fgetc(fp) != EOF) {
                    serverLog(LL_WARNING, "Unexpected data after the checksum of AOF base file %s", filename);
                    goto fmterr;
                }
                crc_seen = 1;
                break;
            }
            if (verify_crc) rctx.crc = crc64(rctx.crc, (unsigned char *)buf, strlen(buf));
            if (verify && !strncmp(buf, AOF_HDR_V1, strlen(AOF_HDR_V1))) {
                /* The server never writes a header inside a block. If there is one, drop
                 * the rest of the buffered block and continue from the file, since the
                 * block below is read from the file. */
                if (rctx.block) {
                    off_t pos = aofReadOffset(&rctx);
                    rctx.block = NULL;
                    if (fseek(fp, pos, SEEK_SET) == -1) goto readerr;
                }
                off_t current_pos = ftello(fp);
                off_t hdr_offset = current_pos - (off_t)strlen(buf);
                aofHeader hdr;
                const char *err;
                if (aofParseHeader(buf, strlen(buf), &hdr, &err) == C_ERR) {
                    serverLog(LL_WARNING, "Malformed AOF integrity header in %s at offset %lld: %s", filename,
                              (long long)hdr_offset, err);
                    goto fmterr;
                }
                if (!hdr.has_checksum) {
                    serverLog(LL_WARNING, "AOF integrity header in %s at offset %lld lacks a checksum", filename,
                              (long long)hdr_offset);
                    goto fmterr;
                }
                if (file_size != -1 && hdr.len > file_size - current_pos) {
                    serverLog(LL_WARNING, "AOF integrity block in %s at offset %lld extends past the end of the file",
                              filename, (long long)hdr_offset);
                    goto uxeof;
                }

                uint64_t computed_checksum = aofChecksumHeader(server.aof_running_checksum, buf, strlen(buf), &hdr);
                int buffered = hdr.len <= AOF_LOAD_BLOCK_BUF_MAX;
                if (buffered && (size_t)hdr.len > block_buf_size) {
                    block_buf = zrealloc(block_buf, hdr.len);
                    block_buf_size = hdr.len;
                }
                /* A block that fits the buffer is read only once: checked here, then read from memory. */
                if (aofChecksumBlock(fp, hdr.len, buffered ? block_buf : NULL, &computed_checksum) == C_ERR) {
                    serverLog(LL_WARNING, "AOF short read in %s in the block at offset %lld", filename,
                              (long long)hdr_offset);
                    goto readerr;
                }

                if (computed_checksum != hdr.checksum) {
                    serverLog(LL_WARNING, "AOF checksum mismatch in %s in the block at offset %lld. Calculated %llu, got %llu",
                              filename, (long long)hdr_offset, (unsigned long long)computed_checksum,
                              (unsigned long long)hdr.checksum);
                    /* The first block continues the chain from the end of the file before it. */
                    if (hdr_offset == 0)
                        serverLog(LL_WARNING, "That's the first block of %s, so the AOF file before it may be missing blocks at its end",
                                  filename);
                    goto fmterr;
                }
                if (buffered) {
                    if (hdr.len) {
                        rctx.block = block_buf;
                        rctx.block_len = hdr.len;
                        rctx.block_pos = 0;
                        rctx.block_offset = current_pos;
                    }
                } else if (fseek(fp, current_pos, SEEK_SET) == -1) {
                    serverLog(LL_WARNING, "Error seeking in AOF file %s to offset %lld: %s", filename,
                              (long long)current_pos, strerror(errno));
                    goto readerr;
                }
                integrity_validated_until = current_pos + hdr.len;
                if (hdr.len == 0 && server.aof_load_truncated && !fakeClient->flag.multi)
                    valid_up_to = current_pos;
                server.aof_running_checksum = computed_checksum;
            }
            continue;
        }
        if (ch != '*') {
            serverLog(LL_WARNING, "AOF file %s has an unexpected byte at offset %lld", filename,
                      (long long)aofReadOffset(&rctx));
            goto fmterr;
        }
        off_t cmd_start = aofReadOffset(&rctx);
        if (verify && cmd_start >= integrity_validated_until) {
            serverLog(LL_WARNING, "AOF command in %s at offset %lld lacks an integrity header.", filename,
                      (long long)cmd_start);
            goto fmterr;
        }

        /* Read the next command into the fake client's argv. A file without
         * integrity is read straight from the file, as the block cache and the CRC
         * aren't used. */
        respParseResult pr =
            (verify || verify_crc)
                ? parseRespCommandFromReader(aofIntegrityReader, aofIntegrityReadLine, &rctx, &argc, &argv)
                : parseRespCommandFromReader(aofFileReader, aofFileReadLine, fp, &argc, &argv);
        if (pr == RESP_PARSE_EOF) goto readerr;
        if (pr == RESP_PARSE_FMTERR) goto fmterr;
        if (pr == RESP_PARSE_OOM) goto oomerr;

        off_t cmd_end = aofReadOffset(&rctx);

        /* The whole command must be inside its verified block, not just its first line. */
        if (verify && cmd_end > integrity_validated_until) {
            serverLog(LL_WARNING, "AOF command in %s extends past the end of its integrity block at offset %lld",
                      filename, (long long)integrity_validated_until);
            for (int j = 0; j < argc; j++) decrRefCount(argv[j]);
            zfree(argv);
            goto fmterr;
        }

        /* Skip replica-only commands present in a repl-aligned INCR file, while
         * still counting their wire bytes toward cur_off below. */
        loadCommandResult lr;
        if (ai->repl_aligned && argc > 0 && aofIsReplicaOnlyCommand(lookupCommand(argv, argc), argv, argc)) {
            for (int j = 0; j < argc; j++) decrRefCount(argv[j]);
            zfree(argv);
            lr = LOAD_CMD_OK;
        } else {
            /* Command lookup, validation and execution. Keep MULTI framing (0) so
             * AOF transactions replay as transactions. */
            sds err = NULL;
            lr = loadCommandFromArgv(fakeClient, argv, argc, LOAD_CMD_SOURCE_AOF, &err);
            if (lr == LOAD_CMD_ERR_UNKNOWN || lr == LOAD_CMD_ERR) {
                serverLog(LL_WARNING, "Error reading the append only file %s, error: %s", filename,
                          (server.hide_user_data_from_log && lr == LOAD_CMD_ERR_UNKNOWN) ? "*redacted*" : err);
                sdsfree(err);
                ret = AOF_FAILED;
                goto cleanup;
            }
        }
        if (lr == LOAD_CMD_MULTI_START) {
            valid_before_multi = valid_up_to;
            off_before_multi = cur_off;
        }

        if (server.aof_load_truncated) valid_up_to = cmd_end;
        if (type == AOF_FILE_TYPE_INCR && repl && repl->repl_id_is_set && ai->has_repl) {
            off_t cmd_bytes = cmd_end - cmd_start;
            if (cmd_bytes < 0 || cur_off > LLONG_MAX - cmd_bytes)
                repl->repl_id_is_set = 0;
            else
                cur_off += cmd_bytes;
        } else if (type == AOF_FILE_TYPE_BASE && is_rdb && repl) {
            /* An old-style RDB preamble followed by RESP commands is not a snapshot at EOF. */
            repl->repl_id_is_set = 0;
        }
        if (server.key_load_delay) debugDelay(server.key_load_delay);
    }

    /* This point can only be reached when EOF is reached without errors.
     * If the client is in the middle of a MULTI/EXEC, handle it as it was
     * a short read, even if technically the protocol is correct: we want
     * to remove the unprocessed tail and continue. */
    if (verify_crc && !crc_seen) {
        serverLog(LL_WARNING, "AOF base file %s lacks its checksum", filename);
        goto fmterr;
    }
    if (fakeClient->flag.multi) goto uxeof;

loaded_ok: /* DB loaded, cleanup and return success (AOF_OK or AOF_TRUNCATED). */
    loadingIncrProgress(ftello(fp) - last_progress_report_size);
    if (repl && type == AOF_FILE_TYPE_INCR && ai->has_repl && repl->repl_id_is_set) {
        repl->repl_offset = cur_off;
        repl->repl_stream_db = fakeClient->db->id;
    } else if (repl && type == AOF_FILE_TYPE_BASE && !is_rdb && (ret != AOF_OK || footer_end != file_size)) {
        repl->repl_id_is_set = 0;
    }
    goto cleanup;

readerr: /* Read error. If feof(fp) is true, fall through to unexpected EOF. */
    if (!feof(fp)) {
        serverLog(LL_WARNING, "Unrecoverable error reading the append only file %s: %s", filename, strerror(errno));
        ret = AOF_FAILED;
        goto cleanup;
    }

uxeof: /* Unexpected AOF end of file. */
    /* A base file is written atomically, so it can't be torn. */
    if (verify_crc) {
        serverLog(LL_WARNING, "AOF base file %s is incomplete", filename);
        goto fmterr;
    }
    /* Only the last file may be truncated. Leave any earlier file untouched
     * so a failed load does not mutate it on disk. */
    if (!last_file) {
        if (verify) {
            serverLog(LL_WARNING,
                      "AOF file %s ends unexpectedly, but it isn't the last AOF file. To load the AOF "
                      "without integrity verification, set aof-integrity-check to no",
                      filename);
        } else {
            serverLog(LL_WARNING, "AOF file %s ends unexpectedly, but it isn't the last AOF file", filename);
        }
        ret = AOF_FAILED;
        goto cleanup;
    }
    if (fakeClient->flag.multi) {
        serverLog(LL_WARNING, "Revert incomplete MULTI/EXEC transaction in AOF file %s", filename);
        valid_up_to = valid_before_multi;
        cur_off = off_before_multi;
    }
    if (server.aof_load_truncated) {
        /* A torn integrity block fails its length check before any of its commands
         * run, so with integrity the file can only be truncated at the end of a
         * verified block. */
        if (verify && valid_up_to != integrity_validated_until) {
            serverLog(LL_WARNING, "Incomplete data inside a verified integrity block in AOF file %s, block ends at offset %lld",
                      filename, (long long)integrity_validated_until);
            goto fmterr;
        }
        serverLog(LL_WARNING, "!!! Warning: short read while loading the AOF file %s!!!", filename);
        serverLog(LL_WARNING, "!!! Truncating the AOF %s at offset %llu !!!", filename,
                  (unsigned long long)valid_up_to);
        if (valid_up_to < 0) {
            serverLog(LL_WARNING, "Last valid command offset is invalid");
        } else {
            if (aofTruncateAndFsync(aof_filepath, filename, valid_up_to) == C_OK) {
                /* Make sure the AOF file descriptor points to the end of the
                 * file after the truncate call. */
                if (server.aof_fd != -1 && lseek(server.aof_fd, 0, SEEK_END) == -1) {
                    serverLog(LL_WARNING, "Can't seek the end of the AOF file %s: %s", filename, strerror(errno));
                } else {
                    serverLog(LL_WARNING, "AOF %s loaded anyway because aof-load-truncated is enabled", filename);
                    ret = AOF_TRUNCATED;
                    goto loaded_ok;
                }
            }
        }
    }
    serverLog(
        LL_WARNING,
        "Unexpected end of file reading the append only file %s. You can: "
        "1) Make a backup of your AOF file, then use ./valkey-check-aof --fix <filename.manifest>. "
        "2) Alternatively you can set the 'aof-load-truncated' configuration option to yes and restart the server.",
        filename);
    ret = AOF_FAILED;
    goto cleanup;

fmterr: /* Format error. */
    serverLog(LL_WARNING,
              "Bad file format reading the append only file %s: "
              "make a backup of your AOF file, then use ./valkey-check-aof --fix <filename.manifest>",
              filename);
    if (verify || verify_crc)
        serverLog(LL_WARNING, "Alternatively, to load the AOF without integrity verification, "
                              "set aof-integrity-check to no");
    ret = AOF_FAILED;
    goto cleanup;

oomerr: /* An argument too large to allocate. */
    serverLog(LL_WARNING, "Out of memory reading the append only file %s", filename);
    ret = AOF_FAILED;
    /* fall through to cleanup. */

cleanup:
    if (fakeClient) freeClient(fakeClient);
    zfree(block_buf);
    server.aof_state = old_aof_state;
    server.current_client = old_cur_client;
    server.executing_client = old_exec_client;
    fclose(fp);
    sdsfree(aof_filepath);
    return ret;
}

/* Load the AOF files according the aofManifest pointed by am. If rsi isn't NULL,
 * it gets the replication ID / offset recorded in the AOF, if the loaded data ends
 * where they were recorded. */
int loadAppendOnlyFiles(aofManifest *am, rdbSaveInfo *rsi) {
    serverAssert(am != NULL);
    int status, ret = AOF_OK;
    long long start;
    off_t total_size = 0, base_size = 0;
    sds aof_name;
    int total_num, aof_num = 0, last_file;
    rdbSaveInfo position = RDB_SAVE_INFO_INIT;
    rdbSaveInfo *repl = rsi ? &position : NULL;

    /* If the 'server.aof_filename' file exists in dir, we may be starting
     * from an old server version. We will use enter upgrade mode in three situations.
     *
     * 1. If the 'server.aof_dirname' directory not exist
     * 2. If the 'server.aof_dirname' directory exists but the manifest file is missing
     * 3. If the 'server.aof_dirname' directory exists and the manifest file it contains
     *    has only one base AOF record, and the file name of this base AOF is 'server.aof_filename',
     *    and the 'server.aof_filename' file not exist in 'server.aof_dirname' directory
     * */
    int old_aof_res = aofCheckPathExists(server.aof_filename, 0, NULL);
    if (old_aof_res == -1) {
        serverLog(LL_WARNING, "Fatal error: can't stat the AOF file %s: %s", server.aof_filename, strerror(errno));
        return AOF_OPEN_ERR;
    }
    if (old_aof_res == 1) {
        int dir_res = aofCheckPathExists(server.aof_dirname, 1, NULL);
        if (dir_res == -1) {
            serverLog(LL_WARNING, "Fatal error: can't stat the AOF directory %s: %s", server.aof_dirname,
                      strerror(errno));
            return AOF_OPEN_ERR;
        }
        int need_upgrade = !dir_res || (am->base_aof_info == NULL && listLength(am->incr_aof_list) == 0);
        if (!need_upgrade && am->base_aof_info != NULL && listLength(am->incr_aof_list) == 0 &&
            !strcmp(am->base_aof_info->file_name, server.aof_filename)) {
            sds migrated_path = makePath(server.aof_dirname, server.aof_filename);
            int migrated_res = aofCheckPathExists(migrated_path, 0, NULL);
            if (migrated_res == -1) {
                serverLog(LL_WARNING, "Fatal error: can't stat the AOF file %s: %s", migrated_path, strerror(errno));
                sdsfree(migrated_path);
                return AOF_OPEN_ERR;
            }
            sdsfree(migrated_path);
            if (migrated_res == 0) need_upgrade = 1;
        }
        if (need_upgrade) {
            aofUpgradePrepare(am);
        }
    }

    if (am->base_aof_info == NULL && listLength(am->incr_aof_list) == 0) {
        return AOF_NOT_EXIST;
    }

    /* Without verification, the end of the last INCR file can't be vouched for. */
    listNode *last_node = listLast(am->incr_aof_list);
    aofInfo *last_ai = last_node ? listNodeValue(last_node) : NULL;
    if (!server.aof_integrity_check && last_ai && last_ai->integrity) {
        serverLog(LL_NOTICE, "AOF integrity check is disabled, AOF file %s is no longer treated as an integrity file",
                  last_ai->file_name);
        last_ai->integrity = 0;
        am->dirty = 1;
    }

    total_num = getBaseAndIncrAppendOnlyFilesNum(am);
    serverAssert(total_num > 0);

    /* Here we calculate the total size of all BASE and INCR files in
     * advance, it will be set to `server.loading_total_bytes`. */
    total_size = getBaseAndIncrAppendOnlyFilesSize(am, &status);
    if (status != AOF_OK) {
        /* If an AOF exists in the manifest but not on the disk, we consider this to be a fatal error. */
        if (status == AOF_NOT_EXIST) status = AOF_FAILED;

        return status;
    }
    /* A base written with integrity is never empty: a RESP base ends with its CRC,
     * and an RDB base has a header. */
    if (server.aof_integrity_check && am->base_aof_info && am->base_aof_info->integrity) {
        off_t integrity_base_size = getAppendOnlyFileSize(am->base_aof_info->file_name, &status);
        if (status != AOF_OK) {
            return status == AOF_NOT_EXIST ? AOF_FAILED : status;
        }
        if (integrity_base_size == 0) {
            serverLog(LL_WARNING, "AOF base file %s is empty, but it was written with integrity",
                      am->base_aof_info->file_name);
            return AOF_FAILED;
        }
    }
    if (total_size > 0) startLoading(total_size, RDBFLAGS_AOF_PREAMBLE, 0);
    /* The running checksum is only rebuilt when verifying. Otherwise the writer's value
     * is kept: after a runtime change of aof-integrity-check, the current INCR file
     * keeps its headers until a rewrite opens a new one. */
    if (server.aof_integrity_check) server.aof_running_checksum = 0;

    /* Load BASE AOF if needed. */
    if (am->base_aof_info) {
        serverAssert(am->base_aof_info->file_type == AOF_FILE_TYPE_BASE);
        aof_name = (char *)am->base_aof_info->file_name;
        if (total_size > 0) updateLoadingFileName(aof_name);
        base_size = getAppendOnlyFileSize(aof_name, &status);
        if (status != AOF_OK) {
            ret = status == AOF_NOT_EXIST ? AOF_FAILED : status;
            goto cleanup;
        }
        last_file = ++aof_num == total_num;
        start = ustime();
        ret = loadSingleAppendOnlyFile(am->base_aof_info, last_file, repl);
        serverAssert(ret != AOF_TRUNCATED || last_file);
        if (ret == AOF_OK || ret == AOF_TRUNCATED) {
            /* The chain of the first INCR file starts where the base says. */
            if (server.aof_integrity_check && am->base_aof_info->has_checksum)
                server.aof_running_checksum = am->base_aof_info->last_checksum;
            serverLog(LL_NOTICE, "DB loaded from base file %s: %.3f seconds", aof_name,
                      (float)(ustime() - start) / 1000000);
        }

        if (ret == AOF_OPEN_ERR || ret == AOF_FAILED) {
            goto cleanup;
        }
    }

    /* Load INCR AOFs if needed. */
    if (listLength(am->incr_aof_list)) {
        listNode *ln;
        listIter li;

        listRewind(am->incr_aof_list, &li);
        while ((ln = listNext(&li)) != NULL) {
            aofInfo *ai = (aofInfo *)ln->value;
            serverAssert(ai->file_type == AOF_FILE_TYPE_INCR);
            aof_name = (char *)ai->file_name;
            if (total_size > 0) updateLoadingFileName(aof_name);
            last_file = ++aof_num == total_num;
            start = ustime();
            /* A manifest can consist solely of INCRs. Only the very first
             * file can seed the position in the absence of a BASE. */
            if (repl && aof_num == 1 && ai->has_repl) {
                repl->repl_id_is_set = 1;
                repl->repl_offset = ai->repl_offset;
            }
            ret = loadSingleAppendOnlyFile(ai, last_file, repl);
            serverAssert(ret != AOF_TRUNCATED || last_file);
            if (ret == AOF_OK || ret == AOF_TRUNCATED) {
                serverLog(LL_NOTICE, "DB loaded from incr file %s: %.3f seconds", aof_name,
                          (float)(ustime() - start) / 1000000);
            }

            /* We know that (at least) one of the AOF files has data (total_size > 0),
             * so empty incr AOF file doesn't count as a AOF_EMPTY result */
            if (total_size > 0 && ret == AOF_EMPTY) ret = AOF_OK;

            if (ret == AOF_OPEN_ERR || ret == AOF_FAILED) {
                goto cleanup;
            }

            /* The chain restarts after a file without integrity. */
            if (server.aof_integrity_check && !ai->integrity) server.aof_running_checksum = 0;
        }
    }

    server.aof_current_size = total_size;
    /* Ideally, the aof_rewrite_base_size variable should hold the size of the
     * AOF when the last rewrite ended, this should include the size of the
     * incremental file that was created during the rewrite since otherwise we
     * risk the next automatic rewrite to happen too soon (or immediately if
     * auto-aof-rewrite-percentage is low). However, since we do not persist
     * aof_rewrite_base_size information anywhere, we initialize it on restart
     * to the size of BASE AOF file. This might cause the first AOFRW to be
     * executed early, but that shouldn't be a problem since everything will be
     * fine after the first AOFRW. */
    server.aof_rewrite_base_size = base_size;
    if (repl && repl->repl_id_is_set) *rsi = *repl;
    if (total_size == 0) ret = AOF_EMPTY;

cleanup:
    if (total_size > 0) stopLoading(ret == AOF_OK || ret == AOF_TRUNCATED);
    return ret;
}

/* ----------------------------------------------------------------------------
 * AOF rewrite
 * ------------------------------------------------------------------------- */

/* Delegate writing an object to writing a bulk string or bulk long long.
 * This is not placed in rio.c since that adds the server.h dependency. */
int rioWriteBulkObject(rio *r, robj *obj) {
    /* Avoid using getDecodedObject to help copy-on-write (we are often
     * in a child process when this function is called). */
    if (obj->encoding == OBJ_ENCODING_INT) {
        return rioWriteBulkLongLong(r, (long)objectGetVal(obj));
    } else if (sdsEncodedObject(obj)) {
        return rioWriteBulkString(r, objectGetVal(obj), sdslen(objectGetVal(obj)));
    } else {
        serverPanic("Unknown string encoding");
    }
}

/* Emit the commands needed to rebuild a list object.
 * The function returns 0 on error, 1 on success. */
int rewriteListObject(rio *r, robj *key, robj *o) {
    long long count = 0, items = listTypeLength(o);

    listTypeIterator *li = listTypeInitIterator(o, 0, LIST_TAIL);
    listTypeEntry entry;
    while (listTypeNext(li, &entry)) {
        if (count == 0) {
            int cmd_items = (items > AOF_REWRITE_ITEMS_PER_CMD) ? AOF_REWRITE_ITEMS_PER_CMD : items;
            if (!rioWriteBulkCount(r, '*', 2 + cmd_items) || !rioWriteBulkString(r, "RPUSH", 5) ||
                !rioWriteBulkObject(r, key)) {
                listTypeReleaseIterator(li);
                return 0;
            }
        }

        unsigned char *vstr;
        size_t vlen;
        long long lval;
        vstr = listTypeGetValue(&entry, &vlen, &lval);
        if (vstr) {
            if (!rioWriteBulkString(r, (char *)vstr, vlen)) {
                listTypeReleaseIterator(li);
                return 0;
            }
        } else {
            if (!rioWriteBulkLongLong(r, lval)) {
                listTypeReleaseIterator(li);
                return 0;
            }
        }
        if (++count == AOF_REWRITE_ITEMS_PER_CMD) count = 0;
        items--;
    }
    listTypeReleaseIterator(li);
    return 1;
}

/* Emit the commands needed to rebuild a set object.
 * The function returns 0 on error, 1 on success. */
int rewriteSetObject(rio *r, robj *key, robj *o) {
    long long count = 0, items = setTypeSize(o);
    setTypeIterator *si = setTypeInitIterator(o);
    char *str;
    size_t len;
    int64_t llval;
    while (setTypeNext(si, &str, &len, &llval) != -1) {
        if (count == 0) {
            int cmd_items = (items > AOF_REWRITE_ITEMS_PER_CMD) ? AOF_REWRITE_ITEMS_PER_CMD : items;
            if (!rioWriteBulkCount(r, '*', 2 + cmd_items) || !rioWriteBulkString(r, "SADD", 4) ||
                !rioWriteBulkObject(r, key)) {
                setTypeReleaseIterator(si);
                return 0;
            }
        }
        size_t written = str ? rioWriteBulkString(r, str, len) : rioWriteBulkLongLong(r, llval);
        if (!written) {
            setTypeReleaseIterator(si);
            return 0;
        }
        if (++count == AOF_REWRITE_ITEMS_PER_CMD) count = 0;
        items--;
    }
    setTypeReleaseIterator(si);
    return 1;
}

/* Emit the commands needed to rebuild a sorted set object.
 * The function returns 0 on error, 1 on success. */
int rewriteSortedSetObject(rio *r, robj *key, robj *o) {
    long long count = 0, items = zsetLength(o);

    if (objectGetEncoding(o) == OBJ_ENCODING_LISTPACK) {
        unsigned char *zl = objectGetVal(o);
        unsigned char *eptr, *sptr;
        unsigned char *vstr;
        unsigned int vlen;
        long long vll;
        double score;

        eptr = lpSeek(zl, 0);
        serverAssert(eptr != NULL);
        sptr = lpNext(zl, eptr);
        serverAssert(sptr != NULL);

        while (eptr != NULL) {
            vstr = lpGetValue(eptr, &vlen, &vll);
            score = zzlGetScore(sptr);

            if (count == 0) {
                int cmd_items = (items > AOF_REWRITE_ITEMS_PER_CMD) ? AOF_REWRITE_ITEMS_PER_CMD : items;

                if (!rioWriteBulkCount(r, '*', 2 + cmd_items * 2) || !rioWriteBulkString(r, "ZADD", 4) ||
                    !rioWriteBulkObject(r, key)) {
                    return 0;
                }
            }
            if (!rioWriteBulkDouble(r, score)) return 0;
            if (vstr != NULL) {
                if (!rioWriteBulkString(r, (char *)vstr, vlen)) return 0;
            } else {
                if (!rioWriteBulkLongLong(r, vll)) return 0;
            }
            zzlNext(zl, &eptr, &sptr);
            if (++count == AOF_REWRITE_ITEMS_PER_CMD) count = 0;
            items--;
        }
    } else if (objectGetEncoding(o) == OBJ_ENCODING_BTREE) {
        zset *zs = objectGetVal(o);
        hashtableIterator iter;
        hashtableInitIterator(&iter, zs->ht, 0);
        void *next;
        while (hashtableNext(&iter, &next)) {
            OrderedIndexItem *node = next;
            if (count == 0) {
                int cmd_items = (items > AOF_REWRITE_ITEMS_PER_CMD) ? AOF_REWRITE_ITEMS_PER_CMD : items;

                if (!rioWriteBulkCount(r, '*', 2 + cmd_items * 2) || !rioWriteBulkString(r, "ZADD", 4) ||
                    !rioWriteBulkObject(r, key)) {
                    hashtableCleanupIterator(&iter);
                    return 0;
                }
            }
            const char *ele;
            size_t ele_len;
            orderedIndexItemGetElement(node, &ele, &ele_len);
            if (!rioWriteBulkDouble(r, orderedIndexItemGetScore(node)) || !rioWriteBulkString(r, ele, ele_len)) {
                hashtableCleanupIterator(&iter);
                return 0;
            }
            if (++count == AOF_REWRITE_ITEMS_PER_CMD) count = 0;
            items--;
        }
        hashtableCleanupIterator(&iter);
    } else {
        serverPanic("Unknown sorted zset encoding");
    }
    return 1;
}

/* Write either the key or the value of the currently selected item of a hash.
 * The 'hi' argument passes a valid hash iterator.
 * The 'what' filed specifies if to write a key or a value and can be
 * either OBJ_HASH_FIELD or OBJ_HASH_VALUE.
 *
 * The function returns 0 on error, non-zero on success. */
static int rioWriteHashIteratorCursor(rio *r, hashTypeIterator *hi, int what) {
    if (hi->encoding == OBJ_ENCODING_LISTPACK) {
        unsigned char *vstr = NULL;
        unsigned int vlen = UINT_MAX;
        long long vll = LLONG_MAX;

        hashTypeCurrentFromListpack(hi, what, &vstr, &vlen, &vll);
        if (vstr)
            return rioWriteBulkString(r, (char *)vstr, vlen);
        else
            return rioWriteBulkLongLong(r, vll);
    } else if (hi->encoding == OBJ_ENCODING_HASHTABLE) {
        size_t len;
        char *value = hashTypeCurrentFromHashTable(hi, what, &len);
        return rioWriteBulkString(r, value, len);
    }

    serverPanic("Unknown hash encoding");
    return 0;
}

/* Emit the commands needed to rebuild a hash object.
 * The function returns 0 on error, 1 on success. */
int rewriteHashObject(rio *r, robj *key, robj *o) {
    hashTypeIterator hi;
    long long count = 0, non_volatile_items;
    sds field, value;

    /* First serialize volatile items if exist. Replicas and servers in import
     * mode must preserve expired-but-unreaped fields so they stay consistent
     * with their primary/import source until an explicit HDEL/DEL arrives. */
    if (hashTypeHasVolatileFields(o)) {
        bool preserve_expired = !iAmPrimary() || server.import_mode;
        hashTypeInitVolatileIterator(o, &hi, preserve_expired);
        while (hashTypeNext(&hi) != C_ERR) {
            long long expiry = hashTypeCurrentExpiry(o, &hi);
            if (!preserve_expired && expiry <= commandTimeSnapshot()) continue;
            field = hashTypeCurrentObjectNewSds(&hi, OBJ_HASH_FIELD);
            value = hashTypeCurrentObjectNewSds(&hi, OBJ_HASH_VALUE);
            if (rioWriteBulkCount(r, '*', 8) == 0) goto werr;
            if (rioWriteBulkString(r, "HSETEX", 6) == 0) goto werr;
            if (rioWriteBulkObject(r, key) == 0) goto werr;
            if (rioWriteBulkString(r, "PXAT", 4) == 0) goto werr;
            if (rioWriteBulkLongLong(r, expiry) == 0) goto werr;
            if (rioWriteBulkString(r, "FIELDS", 6) == 0) goto werr;
            if (rioWriteBulkLongLong(r, 1) == 0) goto werr;
            if (rioWriteBulkString(r, field, sdslen(field)) == 0) goto werr;
            if (rioWriteBulkString(r, value, sdslen(value)) == 0) goto werr;
            sdsfree(field);
            sdsfree(value);
        }
        hashTypeResetIterator(&hi);
    }

    /* Write the persistent (no-TTL) fields as HMSET batches. The batch
     * header needs the count of fields the persistent iterator will emit:
     * total fields minus ALL volatile ones (expired-unreaped included,
     * since the iterator skips those too). */
    non_volatile_items = hashTypeLength(o) - hashTypeVolatileCount(o);

    hashTypeInitPersistentIterator(o, &hi);
    while (hashTypeNext(&hi) != C_ERR) {
        /* If new vector write the HMSET command first */
        if (count == 0) {
            int cmd_items = (non_volatile_items > AOF_REWRITE_ITEMS_PER_CMD) ? AOF_REWRITE_ITEMS_PER_CMD : non_volatile_items;
            if (!rioWriteBulkCount(r, '*', 2 + cmd_items * 2) || !rioWriteBulkString(r, "HMSET", 5) ||
                !rioWriteBulkObject(r, key)) {
                hashTypeResetIterator(&hi);
                return 0;
            }
        }

        /* Iterate till we reach the batch size */
        if (!rioWriteHashIteratorCursor(r, &hi, OBJ_HASH_FIELD) || !rioWriteHashIteratorCursor(r, &hi, OBJ_HASH_VALUE)) {
            hashTypeResetIterator(&hi);
            return 0;
        }
        if (++count == AOF_REWRITE_ITEMS_PER_CMD) count = 0;
        non_volatile_items--;
    }
    hashTypeResetIterator(&hi);
    return 1;

werr:
    sdsfree(field);
    sdsfree(value);
    hashTypeResetIterator(&hi);
    return 0;
}

/* Helper for rewriteStreamObject() that generates a bulk string into the
 * AOF representing the ID 'id'. */
int rioWriteBulkStreamID(rio *r, streamID *id) {
    int retval;

    sds replyid = sdscatfmt(sdsempty(), "%U-%U", id->ms, id->seq);
    retval = rioWriteBulkString(r, replyid, sdslen(replyid));
    sdsfree(replyid);
    return retval;
}

/* Helper for rewriteStreamObject(): emit the XCLAIM needed in order to
 * add the message described by 'nack' having the id 'rawid', into the pending
 * list of the specified consumer. All this in the context of the specified
 * key and group. */
int rioWriteStreamPendingEntry(rio *r,
                               robj *key,
                               const char *groupname,
                               size_t groupname_len,
                               streamConsumer *consumer,
                               unsigned char *rawid,
                               streamNACK *nack) {
    /* XCLAIM <key> <group> <consumer> 0 <id> TIME <milliseconds-unix-time>
              RETRYCOUNT <count> JUSTID FORCE. */
    streamID id;
    streamDecodeID(rawid, &id);
    if (rioWriteBulkCount(r, '*', 12) == 0) return 0;
    if (rioWriteBulkString(r, "XCLAIM", 6) == 0) return 0;
    if (rioWriteBulkObject(r, key) == 0) return 0;
    if (rioWriteBulkString(r, groupname, groupname_len) == 0) return 0;
    if (rioWriteBulkString(r, consumer->name, sdslen(consumer->name)) == 0) return 0;
    if (rioWriteBulkString(r, "0", 1) == 0) return 0;
    if (rioWriteBulkStreamID(r, &id) == 0) return 0;
    if (rioWriteBulkString(r, "TIME", 4) == 0) return 0;
    if (rioWriteBulkLongLong(r, nack->delivery_time) == 0) return 0;
    if (rioWriteBulkString(r, "RETRYCOUNT", 10) == 0) return 0;
    if (rioWriteBulkLongLong(r, nack->delivery_count) == 0) return 0;
    if (rioWriteBulkString(r, "JUSTID", 6) == 0) return 0;
    if (rioWriteBulkString(r, "FORCE", 5) == 0) return 0;
    return 1;
}

/* Helper for rewriteStreamObject(): emit the XGROUP CREATECONSUMER is
 * needed in order to create consumers that do not have any pending entries.
 * All this in the context of the specified key and group. */
int rioWriteStreamEmptyConsumer(rio *r,
                                robj *key,
                                const char *groupname,
                                size_t groupname_len,
                                streamConsumer *consumer) {
    /* XGROUP CREATECONSUMER <key> <group> <consumer> */
    if (rioWriteBulkCount(r, '*', 5) == 0) return 0;
    if (rioWriteBulkString(r, "XGROUP", 6) == 0) return 0;
    if (rioWriteBulkString(r, "CREATECONSUMER", 14) == 0) return 0;
    if (rioWriteBulkObject(r, key) == 0) return 0;
    if (rioWriteBulkString(r, groupname, groupname_len) == 0) return 0;
    if (rioWriteBulkString(r, consumer->name, sdslen(consumer->name)) == 0) return 0;
    return 1;
}

/* Emit the commands needed to rebuild a stream object.
 * The function returns 0 on error, 1 on success. */
int rewriteStreamObject(rio *r, robj *key, robj *o) {
    stream *s = objectGetVal(o);
    streamIterator si;
    streamIteratorStart(&si, s, NULL, NULL, 0);
    streamID id;
    int64_t numfields;

    if (s->length) {
        /* Reconstruct the stream data using XADD commands. */
        while (streamIteratorGetID(&si, &id, &numfields)) {
            /* Emit a two elements array for each item. The first is
             * the ID, the second is an array of field-value pairs. */

            /* Emit the XADD <key> <id> ...fields... command. */
            if (!rioWriteBulkCount(r, '*', 3 + numfields * 2) || !rioWriteBulkString(r, "XADD", 4) ||
                !rioWriteBulkObject(r, key) || !rioWriteBulkStreamID(r, &id)) {
                streamIteratorStop(&si);
                return 0;
            }
            while (numfields--) {
                unsigned char *field, *value;
                int64_t field_len, value_len;
                streamIteratorGetField(&si, &field, &value, &field_len, &value_len);
                if (!rioWriteBulkString(r, (char *)field, field_len) ||
                    !rioWriteBulkString(r, (char *)value, value_len)) {
                    streamIteratorStop(&si);
                    return 0;
                }
            }
        }
    } else {
        /* Use the XADD MAXLEN 0 trick to generate an empty stream if
         * the key we are serializing is an empty string, which is possible
         * for the Stream type. */
        id.ms = 0;
        id.seq = 1;
        if (!rioWriteBulkCount(r, '*', 7) || !rioWriteBulkString(r, "XADD", 4) || !rioWriteBulkObject(r, key) ||
            !rioWriteBulkString(r, "MAXLEN", 6) || !rioWriteBulkString(r, "0", 1) || !rioWriteBulkStreamID(r, &id) ||
            !rioWriteBulkString(r, "x", 1) || !rioWriteBulkString(r, "y", 1)) {
            streamIteratorStop(&si);
            return 0;
        }
    }

    /* Append XSETID after XADD, make sure lastid is correct,
     * in case of XDEL lastid. */
    if (!rioWriteBulkCount(r, '*', 7) || !rioWriteBulkString(r, "XSETID", 6) || !rioWriteBulkObject(r, key) ||
        !rioWriteBulkStreamID(r, &s->last_id) || !rioWriteBulkString(r, "ENTRIESADDED", 12) ||
        !rioWriteBulkLongLong(r, s->entries_added) || !rioWriteBulkString(r, "MAXDELETEDID", 12) ||
        !rioWriteBulkStreamID(r, &s->max_deleted_entry_id)) {
        streamIteratorStop(&si);
        return 0;
    }


    /* Create all the stream consumer groups. */
    if (s->cgroups) {
        raxIterator ri;
        raxStart(&ri, s->cgroups);
        raxSeek(&ri, "^", NULL, 0);
        while (raxNext(&ri)) {
            streamCG *group = ri.data;
            /* Emit the XGROUP CREATE in order to create the group. */
            if (!rioWriteBulkCount(r, '*', 7) || !rioWriteBulkString(r, "XGROUP", 6) ||
                !rioWriteBulkString(r, "CREATE", 6) || !rioWriteBulkObject(r, key) ||
                !rioWriteBulkString(r, (char *)ri.key, ri.key_len) || !rioWriteBulkStreamID(r, &group->last_id) ||
                !rioWriteBulkString(r, "ENTRIESREAD", 11) || !rioWriteBulkLongLong(r, group->entries_read)) {
                raxStop(&ri);
                streamIteratorStop(&si);
                return 0;
            }

            /* Generate XCLAIMs for each consumer that happens to
             * have pending entries. Empty consumers would be generated with
             * XGROUP CREATECONSUMER. */
            raxIterator ri_cons;
            raxStart(&ri_cons, group->consumers);
            raxSeek(&ri_cons, "^", NULL, 0);
            while (raxNext(&ri_cons)) {
                streamConsumer *consumer = ri_cons.data;
                /* If there are no pending entries, just emit XGROUP CREATECONSUMER */
                if (raxSize(consumer->pel) == 0) {
                    if (rioWriteStreamEmptyConsumer(r, key, (char *)ri.key, ri.key_len, consumer) == 0) {
                        raxStop(&ri_cons);
                        raxStop(&ri);
                        streamIteratorStop(&si);
                        return 0;
                    }
                    continue;
                }
                /* For the current consumer, iterate all the PEL entries
                 * to emit the XCLAIM protocol. */
                raxIterator ri_pel;
                raxStart(&ri_pel, consumer->pel);
                raxSeek(&ri_pel, "^", NULL, 0);
                while (raxNext(&ri_pel)) {
                    streamNACK *nack = ri_pel.data;
                    if (rioWriteStreamPendingEntry(r, key, (char *)ri.key, ri.key_len, consumer, ri_pel.key, nack) ==
                        0) {
                        raxStop(&ri_pel);
                        raxStop(&ri_cons);
                        raxStop(&ri);
                        streamIteratorStop(&si);
                        return 0;
                    }
                }
                raxStop(&ri_pel);
            }
            raxStop(&ri_cons);
        }
        raxStop(&ri);
    }

    streamIteratorStop(&si);
    return 1;
}

/* Call the module type callback in order to rewrite a data type
 * that is exported by a module and is not handled by the server itself.
 * The function returns 0 on error, 1 on success. */
int rewriteModuleObject(rio *r, robj *key, robj *o, int dbid) {
    ValkeyModuleIO io;
    moduleValue *mv = objectGetVal(o);
    moduleType *mt = mv->type;
    moduleInitIOContext(&io, mt, r, key, dbid);
    mt->aof_rewrite(&io, key, mv->value);
    if (io.ctx) {
        moduleFreeContext(io.ctx);
        zfree(io.ctx);
    }
    return io.error ? 0 : 1;
}

static int rewriteFunctions(rio *aof) {
    dict *functions = functionsLibGet();
    dictIterator *iter = dictGetIterator(functions);
    dictEntry *entry = NULL;
    while ((entry = dictNext(iter))) {
        functionLibInfo *li = dictGetVal(entry);
        if (rioWrite(aof, "*3\r\n", 4) == 0) goto werr;
        char function_load[] = "$8\r\nFUNCTION\r\n$4\r\nLOAD\r\n";
        if (rioWrite(aof, function_load, sizeof(function_load) - 1) == 0) goto werr;
        if (rioWriteBulkString(aof, li->code, sdslen(li->code)) == 0) goto werr;
    }
    dictReleaseIterator(iter);
    return 1;

werr:
    dictReleaseIterator(iter);
    return 0;
}

int rewriteSelectDbRio(rio *aof, int db_num) {
    char selectcmd[] = "*2\r\n$6\r\nSELECT\r\n";
    if (rioWrite(aof, selectcmd, sizeof(selectcmd) - 1) == 0) return C_ERR;
    if (rioWriteBulkLongLong(aof, db_num) == 0) return C_ERR;
    return C_OK;
}

int rewriteObjectRio(rio *aof, robj *o, int db_num) {
    size_t aof_bytes_before_key = aof->processed_bytes;
    sds keystr;
    robj key;
    long long expiretime;

    keystr = objectGetKey(o);
    initStaticStringObject(key, keystr);

    expiretime = objectGetExpire(o);

    /* Save the key and associated value */
    if (objectGetType(o) == OBJ_STRING) {
        /* Emit a SET command */
        char cmd[] = "*3\r\n$3\r\nSET\r\n";
        if (rioWrite(aof, cmd, sizeof(cmd) - 1) == 0) return C_ERR;
        /* Key and value */
        if (rioWriteBulkObject(aof, &key) == 0) return C_ERR;
        if (rioWriteBulkObject(aof, o) == 0) return C_ERR;
    } else if (objectGetType(o) == OBJ_LIST) {
        if (rewriteListObject(aof, &key, o) == 0) return C_ERR;
    } else if (objectGetType(o) == OBJ_SET) {
        if (rewriteSetObject(aof, &key, o) == 0) return C_ERR;
    } else if (objectGetType(o) == OBJ_ZSET) {
        if (rewriteSortedSetObject(aof, &key, o) == 0) return C_ERR;
    } else if (objectGetType(o) == OBJ_HASH) {
        if (rewriteHashObject(aof, &key, o) == 0) return C_ERR;
    } else if (objectGetType(o) == OBJ_STREAM) {
        if (rewriteStreamObject(aof, &key, o) == 0) return C_ERR;
    } else if (objectGetType(o) == OBJ_PATH_HASH) {
        if (rewritePathHashObject(aof, &key, o) == 0) return C_ERR;
    } else if (objectGetType(o) == OBJ_MODULE) {
        if (rewriteModuleObject(aof, &key, o, db_num) == 0) return C_ERR;
    } else {
        serverPanic("Unknown object type");
    }

    /* In fork child process, we can try to release memory back to the
     * OS and possibly avoid or decrease COW. We give the dismiss
     * mechanism a hint about an estimated size of the object we stored. */
    size_t dump_size = aof->processed_bytes - aof_bytes_before_key;
    if (server.in_fork_child) dismissObject(o, dump_size);

    /* Save the expire time */
    if (expiretime != -1) {
        char cmd[] = "*3\r\n$9\r\nPEXPIREAT\r\n";
        if (rioWrite(aof, cmd, sizeof(cmd) - 1) == 0) return C_ERR;
        if (rioWriteBulkObject(aof, &key) == 0) return C_ERR;
        if (rioWriteBulkLongLong(aof, expiretime) == 0) return C_ERR;
    }

    /* Delay before next key if required (for testing) */
    if (server.rdb_key_save_delay) debugDelay(server.rdb_key_save_delay);

    return C_OK;
}

/* This function is currently used in slot migration to rewrite the corresponding
 * slot hashtable to rio. */
int rewriteSlotToAppendOnlyFileRio(rio *aof, int db_num, int hashslot, size_t *key_count) {
    long long updated_time = 0;

    if (dbHasNoKeys(db_num)) return C_OK;

    serverDb *db = server.db[db_num];
    if (kvstoreHashtableSize(db->keys, hashslot) == 0) return C_OK;

    /* SELECT the DB */
    if (rewriteSelectDbRio(aof, db_num) == C_ERR) return C_ERR;

    kvstoreHashtableIterator *iter = kvstoreGetHashtableIterator(db->keys, hashslot, HASHTABLE_ITER_SAFE | HASHTABLE_ITER_PREFETCH_VALUES);
    void *next;
    while (kvstoreHashtableIteratorNext(iter, &next)) {
        robj *o = next;

        /* Update info every 1 second (approximately).
         * in order to avoid calling mstime() on each iteration, we will
         * check the diff every 1024 keys */
        if (key_count && ((*key_count)++ & 1023) == 0) {
            long long now = mstime();
            if (now - updated_time >= 1000) {
                sendChildInfo(CHILD_INFO_TYPE_CURRENT_INFO, *key_count, "Slot migration");
                updated_time = now;
            }
        }

        if (rewriteObjectRio(aof, o, db_num) == C_ERR) return C_ERR;
    }

    kvstoreReleaseHashtableIterator(iter);
    return C_OK;
}

int rewriteAppendOnlyFileRio(rio *aof) {
    int j;
    long key_count = 0;
    long long updated_time = 0;
    kvstoreIterator *kvs_it = NULL;

    /* Record timestamp at the beginning of rewriting AOF. */
    if (server.aof_timestamp_enabled) {
        sds ts = genAofTimestampAnnotationIfNeeded(1);
        if (rioWrite(aof, ts, sdslen(ts)) == 0) {
            sdsfree(ts);
            goto werr;
        }
        sdsfree(ts);
    }

    if (rewriteFunctions(aof) == C_ERR) goto werr;

    if (clusterAOFSaveSlotImports(aof) == C_ERR) goto werr;

    serverDb *db;
    forEachCreatedDb(db) {
        if (kvstoreSize(db->keys) + kvstoreImportingSize(db->keys) == 0) continue;
        j = db->id;

        /* SELECT the new DB */
        if (rewriteSelectDbRio(aof, j) == C_ERR) goto werr;

        kvs_it = kvstoreIteratorInit(db->keys, HASHTABLE_ITER_SAFE | HASHTABLE_ITER_PREFETCH_VALUES | HASHTABLE_ITER_INCLUDE_IMPORTING);
        /* Iterate this DB writing every entry */
        void *next;
        while (kvstoreIteratorNext(kvs_it, &next)) {
            robj *o = next;

            /* Update info every 1 second (approximately).
             * in order to avoid calling mstime() on each iteration, we will
             * check the diff every 1024 keys */
            if ((key_count++ & 1023) == 0) {
                long long now = mstime();
                if (now - updated_time >= 1000) {
                    sendChildInfo(CHILD_INFO_TYPE_CURRENT_INFO, key_count, "AOF rewrite");
                    updated_time = now;
                }
            }

            if (rewriteObjectRio(aof, o, j) == C_ERR) goto werr;
        }
        kvstoreIteratorRelease(kvs_it);
        kvs_it = NULL;
    }
    return C_OK;

werr:
    if (kvs_it) kvstoreIteratorRelease(kvs_it);
    return C_ERR;
}

/* Write a sequence of commands able to fully rebuild the dataset into
 * "filename". Used both by REWRITEAOF and BGREWRITEAOF.
 *
 * In order to minimize the number of commands needed in the rewritten
 * log, the server uses variadic commands when possible, such as RPUSH, SADD
 * and ZADD. However at max AOF_REWRITE_ITEMS_PER_CMD items per time
 * are inserted using a single command. */
int rewriteAppendOnlyFile(char *filename) {
    rio aof;
    FILE *fp = NULL;
    char tmpfile[256];
    rdbSaveInfo rsi;
    rdbSaveInfo *rsiptr = (server.aof_use_rdb_preamble || server.aof_replication_alignment)
                              ? aofPopulateBaseReplSaveInfo(&rsi)
                              : NULL;

    /* Note that we have to use a different temp name here compared to the
     * one used by rewriteAppendOnlyFileBackground() function. */
    snprintf(tmpfile, 256, "temp-rewriteaof-%d.aof", (int)getpid());
    fp = fopen(tmpfile, "w");
    if (!fp) {
        serverLog(LL_WARNING, "Opening the temp file for AOF rewrite in rewriteAppendOnlyFile(): %s", strerror(errno));
        return C_ERR;
    }

    rioInitWithFile(&aof, fp);
    rioSetFileBuffer(&aof, RIO_FILE_BUFFER_SIZE);

    if (server.aof_rewrite_incremental_fsync) {
        rioSetAutoSync(&aof, REDIS_AUTOSYNC_BYTES);
        rioSetReclaimCache(&aof, 1);
    }

    startSaving(RDBFLAGS_AOF_PREAMBLE);

    if (server.aof_use_rdb_preamble) {
        int error;
        compressionAlgo compression_algo = rdbCompressionAlgorithm(server.rdb_compression);
        if (rdbSaveRio(compression_algo, REPLICA_REQ_NONE, RDB_VERSION, &aof, &error,
                       RDBFLAGS_AOF_PREAMBLE, rsiptr) == C_ERR) {
            errno = error;
            goto werr;
        }
    } else {
        if (server.aof_rewrite_integrity) aof.update_cksum = rioGenericUpdateChecksum;
        if (rewriteAppendOnlyFileRio(&aof) == C_ERR) goto werr;
        /* Like RDB AUX, this describes the dataset at fork, not the bytes
         * used to encode it. Truncating the snapshot drops its position. */
        if (rsiptr) {
            char footer[128];
            int len = snprintf(footer, sizeof(footer), AOF_REPL_V1 "id:%s;offset:%lld;db:%d;\r\n",
                               server.replid, server.primary_repl_offset, rsiptr->repl_stream_db);
            if (!rioWrite(&aof, footer, len)) goto werr;
        }
        if (server.aof_rewrite_integrity) {
            char crc[64];
            int len = snprintf(crc, sizeof(crc), "%s%llu\r\n", AOF_CRC, (unsigned long long)aof.cksum);
            if (rioWrite(&aof, crc, len) == 0) goto werr;
        }
    }

    /* Make sure data will not remain on the OS's output buffers */
    if (!rioReleaseFileBuffer(&aof)) goto werr;
    if (fflush(fp)) goto werr;
    if (fsync(fileno(fp))) goto werr;
    if (reclaimFilePageCache(fileno(fp), 0, 0) == -1) {
        /* A minor error. Just log to know what happens */
        serverLog(LL_NOTICE, "Unable to reclaim page cache: %s", strerror(errno));
    }
    if (fclose(fp)) {
        fp = NULL;
        goto werr;
    }
    fp = NULL;

    /* Use RENAME to make sure the DB file is changed atomically only
     * if the generate DB file is ok. */
    if (rename(tmpfile, filename) == -1) {
        serverLog(LL_WARNING, "Error moving temp append only file on the final destination: %s", strerror(errno));
        unlink(tmpfile);
        stopSaving(0);
        return C_ERR;
    }
    stopSaving(1);

    return C_OK;

werr:
    serverLog(LL_WARNING, "Write error writing append only file on disk: %s", strerror(errno));
    rioReleaseFileBuffer(&aof);
    if (fp) fclose(fp);
    unlink(tmpfile);
    stopSaving(0);
    return C_ERR;
}
/* ----------------------------------------------------------------------------
 * AOF background rewrite
 * ------------------------------------------------------------------------- */

/* This is how rewriting of the append only file in background works:
 *
 * 1) The user calls BGREWRITEAOF
 * 2) The server calls this function, that forks():
 *    2a) the child rewrite the append only file in a temp file.
 *    2b) the parent open a new INCR AOF file to continue writing.
 * 3) When the child finished '2a' exists.
 * 4) The parent will trap the exit code, if it's OK, it will:
 *    4a) get a new BASE file name and mark the previous (if we have) as the HISTORY type
 *    4b) rename(2) the temp file in new BASE file name
 *    4c) mark the rewritten INCR AOFs as history type
 *    4d) persist AOF manifest file
 *    4e) Delete the history files use bio
 */
int rewriteAppendOnlyFileBackground(void) {
    pid_t childpid;

    if (hasActiveSaveOrChild()) return C_ERR;

    if (dirCreateIfMissing(server.aof_dirname) == -1) {
        serverLog(LL_WARNING, "Can't open or create append-only dir %s: %s", server.aof_dirname, strerror(errno));
        server.aof_lastbgrewrite_status = C_ERR;
        return C_ERR;
    }

    flushAppendOnlyFile(1);
    /* We set aof_selected_db to -1 in order to force the next call to the
     * feedAppendOnlyFile() to issue a SELECT command. This is done after the
     * flush, which can still SELECT a DB in the current INCR file. */
    server.aof_selected_db = -1;
    if (sdslen(server.aof_retry_buf) > 0 || sdslen(server.aof_buf) > 0 || server.aof_repl_alignment_leave_pending) {
        serverLog(LL_WARNING, "Can't start AOF rewrite while pending AOF data could not be flushed");
        server.aof_lastbgrewrite_status = C_ERR;
        server.stat_aofrw_consecutive_failures++;
        return C_ERR;
    }
    if (openNewIncrAofForAppend("background rewrite") != C_OK) {
        server.aof_lastbgrewrite_status = C_ERR;
        return C_ERR;
    }

    if (server.aof_state == AOF_WAIT_REWRITE) {
        /* Wait for all bio jobs related to AOF to drain. This prevents a race
         * between updates to `fsynced_reploff_pending` of the worker thread, belonging
         * to the previous AOF, and the new one. This concern is specific for a full
         * sync scenario where we don't wanna risk the ACKed replication offset
         * jumping backwards or forward when switching to a different primary. */
        bioDrainWorker(BIO_AOF_FSYNC);

        /* Set the initial repl_offset, which will be applied to fsynced_reploff
         * when AOFRW finishes (after possibly being updated by a bio thread) */
        atomic_store_explicit(&server.fsynced_reploff_pending, server.primary_repl_offset, memory_order_relaxed);
        server.fsynced_reploff = 0;
    }

    server.stat_aof_rewrites++;

    /* The new base records where the chain of the INCR file opened above starts. */
    server.aof_rewrite_integrity = server.aof_integrity_active;
    server.aof_rewrite_base_checksum = server.aof_running_checksum;

    if ((childpid = serverFork(CHILD_TYPE_AOF)) == 0) {
        char tmpfile[256];

        /* Child */
        if (strstr(server.exec_argv[0], "redis-server") != NULL) {
            serverSetProcTitle("redis-aof-rewrite");
        } else {
            serverSetProcTitle("valkey-aof-rewrite");
        }
        serverSetCpuAffinity(server.aof_rewrite_cpulist);
        snprintf(tmpfile, 256, "temp-rewriteaof-bg-%d.aof", (int)getpid());
        if (rewriteAppendOnlyFile(tmpfile) == C_OK) {
            serverLog(LL_NOTICE, "Successfully created the temporary AOF base file %s", tmpfile);
            sendChildCowInfo(CHILD_INFO_TYPE_AOF_COW_SIZE, "AOF rewrite");
            exitFromChild(0);
        } else {
            exitFromChild(1);
        }
    } else {
        /* Parent */
        if (childpid == -1) {
            server.aof_lastbgrewrite_status = C_ERR;
            serverLog(LL_WARNING, "Can't rewrite append only file in background: fork: %s", strerror(errno));
            aofAbortReplAlignment();
            if (server.aof_state == AOF_WAIT_REWRITE) {
                close(server.aof_fd);
                server.aof_fd = -1;
                aofDelTempIncrAofFile();
            }
            return C_ERR;
        }
        serverLog(LL_NOTICE, "Background append only file rewriting started by pid %ld", (long)childpid);
        server.aof_rewrite_scheduled = 0;
        server.aof_rewrite_time_start = time(NULL);
        server.aof_rewrite_use_rdb_preamble = server.aof_use_rdb_preamble;
        return C_OK;
    }
    return C_OK; /* unreached */
}

void bgrewriteaofCommand(client *c) {
    if (server.child_type == CHILD_TYPE_AOF) {
        addReplyError(c, "Background append only file rewriting already in progress");
    } else if (hasActiveSaveOrChild() || server.in_exec) {
        server.aof_rewrite_scheduled = 1;
        /* When manually triggering AOFRW we reset the count
         * so that it can be executed immediately. */
        server.stat_aofrw_consecutive_failures = 0;
        serverLog(LL_NOTICE, "Background append only file rewriting scheduled.");
        addReplyStatus(c, "Background append only file rewriting scheduled");
    } else if (rewriteAppendOnlyFileBackground() == C_OK) {
        addReplyStatus(c, "Background append only file rewriting started");
    } else {
        addReplyError(c, "Can't execute an AOF background rewriting. "
                         "Please check the server logs for more information.");
    }
}

/* Note that we may call this function in signal handler 'sigShutdownHandler',
 * so we need guarantee all functions we call are async-signal-safe.
 * If we call this function from signal handle, we won't call bg_unlink that
 * is not async-signal-safe. */
void aofRemoveTempFile(pid_t childpid, int from_signal) {
    char tmpfile[256];
    char tmpfile2[256];
    char pid[32];

    /* Generate temp aof file name using async-signal safe functions. */
    ll2string(pid, sizeof(pid), childpid);
    valkey_strlcpy(tmpfile, "temp-rewriteaof-bg-", sizeof(tmpfile));
    valkey_strlcat(tmpfile, pid, sizeof(tmpfile));
    valkey_strlcat(tmpfile, ".aof", sizeof(tmpfile));
    valkey_strlcpy(tmpfile2, "temp-rewriteaof-", sizeof(tmpfile2));
    valkey_strlcat(tmpfile2, pid, sizeof(tmpfile2));
    valkey_strlcat(tmpfile2, ".aof", sizeof(tmpfile2));

    if (from_signal) {
        /* bg_unlink is not async-signal-safe, but in this case we don't really
         * need to close the fd, it'll be released when the process exists. */
        int fd = open(tmpfile, O_RDONLY | O_NONBLOCK);
        int fd2 = open(tmpfile2, O_RDONLY | O_NONBLOCK);
        UNUSED(fd);
        UNUSED(fd2);
        unlink(tmpfile);
        unlink(tmpfile2);
    } else {
        bg_unlink(tmpfile);
        bg_unlink(tmpfile2);
    }
}

/* Get size of an AOF file.
 * The status argument is an optional output argument to be filled with
 * one of the AOF_ status values. */
off_t getAppendOnlyFileSize(sds filename, int *status) {
    struct valkey_stat sb;
    off_t size;
    mstime_t latency;

    sds aof_filepath = makePath(server.aof_dirname, filename);
    latencyStartMonitor(latency);
    if (valkey_stat(aof_filepath, &sb) == -1) {
        if (status) *status = errno == ENOENT ? AOF_NOT_EXIST : AOF_OPEN_ERR;
        serverLog(LL_WARNING, "Unable to obtain the AOF file %s length. stat: %s", filename, strerror(errno));
        size = 0;
    } else {
        if (status) *status = AOF_OK;
        size = sb.st_size;
    }
    latencyEndMonitor(latency);
    latencyAddSampleIfNeeded("aof-fstat", latency);
    latencyTraceIfNeeded(aof, aof_fstat, latency);
    sdsfree(aof_filepath);
    return size;
}

/* Get size of all AOF files referred by the manifest (excluding history).
 * The status argument is an output argument to be filled with
 * one of the AOF_ status values. */
off_t getBaseAndIncrAppendOnlyFilesSize(aofManifest *am, int *status) {
    off_t size = 0;
    listNode *ln;
    listIter li;

    if (am->base_aof_info) {
        serverAssert(am->base_aof_info->file_type == AOF_FILE_TYPE_BASE);

        size += getAppendOnlyFileSize(am->base_aof_info->file_name, status);
        if (*status != AOF_OK) return 0;
    }

    listRewind(am->incr_aof_list, &li);
    while ((ln = listNext(&li)) != NULL) {
        aofInfo *ai = (aofInfo *)ln->value;
        serverAssert(ai->file_type == AOF_FILE_TYPE_INCR);
        size += getAppendOnlyFileSize(ai->file_name, status);
        if (*status != AOF_OK) return 0;
    }

    return size;
}

int getBaseAndIncrAppendOnlyFilesNum(aofManifest *am) {
    int num = 0;
    if (am->base_aof_info) num++;
    if (am->incr_aof_list) num += listLength(am->incr_aof_list);
    return num;
}

/* A background append only file rewriting (BGREWRITEAOF) terminated its work.
 * Handle this. */
void backgroundRewriteDoneHandler(int exitcode, int bysignal) {
    if (!bysignal && exitcode == 0) {
        char tmpfile[256];
        long long now = ustime();
        sds new_base_filepath = NULL;
        sds new_incr_filepath = NULL;
        aofManifest *temp_am;
        mstime_t latency;

        serverLog(LL_NOTICE, "Background AOF rewrite terminated with success");

        snprintf(tmpfile, 256, "temp-rewriteaof-bg-%d.aof", (int)server.child_pid);

        serverAssert(server.aof_manifest != NULL);

        /* Do not publish a position after a failed post-fork fsync. */
        aofConsumeBioFsyncFailure();

        /* Dup a temporary aof_manifest for subsequent modifications. */
        temp_am = aofManifestDup(server.aof_manifest);

        /* Get a new BASE file name and mark the previous (if we have)
         * as the HISTORY type. */
        sds new_base_filename = getNewBaseFileNameAndMarkPreAsHistory(temp_am, server.aof_rewrite_use_rdb_preamble);
        serverAssert(new_base_filename != NULL);
        new_base_filepath = makePath(server.aof_dirname, new_base_filename);

        /* Rename the temporary aof file to 'new_base_filename'. */
        latencyStartMonitor(latency);
        if (rename(tmpfile, new_base_filepath) == -1) {
            serverLog(LL_WARNING, "Error trying to rename the temporary AOF base file %s into %s: %s", tmpfile,
                      new_base_filepath, strerror(errno));
            aofManifestFree(temp_am);
            sdsfree(new_base_filepath);
            server.aof_lastbgrewrite_status = C_ERR;
            server.stat_aofrw_consecutive_failures++;
            goto cleanup;
        }
        latencyEndMonitor(latency);
        latencyAddSampleIfNeeded("aof-rename", latency);
        latencyTraceIfNeeded(aof, aof_rename, latency);
        serverLog(LL_NOTICE, "Successfully renamed the temporary AOF base file %s into %s", tmpfile, new_base_filename);

        /* Rename the temporary incr aof file to 'new_incr_filename'. */
        if (server.aof_state == AOF_WAIT_REWRITE) {
            /* Get temporary incr aof name. */
            sds temp_incr_aof_name = getTempIncrAofName();
            sds temp_incr_filepath = makePath(server.aof_dirname, temp_incr_aof_name);
            /* Get next new incr aof name. */
            sds new_incr_filename = getNewIncrAofName(temp_am);
            /* Keep the integrity setting the temporary file was written with. */
            ((aofInfo *)listNodeValue(listLast(temp_am->incr_aof_list)))->integrity = server.aof_integrity_active;
            new_incr_filepath = makePath(server.aof_dirname, new_incr_filename);
            latencyStartMonitor(latency);
            if (rename(temp_incr_filepath, new_incr_filepath) == -1) {
                serverLog(LL_WARNING, "Error trying to rename the temporary AOF incr file %s into %s: %s",
                          temp_incr_filepath, new_incr_filepath, strerror(errno));
                bg_unlink(new_base_filepath);
                sdsfree(new_base_filepath);
                aofManifestFree(temp_am);
                sdsfree(temp_incr_filepath);
                sdsfree(new_incr_filepath);
                sdsfree(temp_incr_aof_name);
                server.aof_lastbgrewrite_status = C_ERR;
                server.stat_aofrw_consecutive_failures++;
                goto cleanup;
            }
            latencyEndMonitor(latency);
            latencyAddSampleIfNeeded("aof-rename", latency);
            latencyTraceIfNeeded(aof, aof_rename, latency);
            serverLog(LL_NOTICE, "Successfully renamed the temporary AOF incr file %s into %s", temp_incr_aof_name,
                      new_incr_filename);
            sdsfree(temp_incr_filepath);
            sdsfree(temp_incr_aof_name);
        }

        /* Change the AOF file type in 'incr_aof_list' from AOF_FILE_TYPE_INCR
         * to AOF_FILE_TYPE_HIST, and move them to the 'history_aof_list'. */
        markRewrittenIncrAofAsHistory(temp_am);

        if (server.aof_rewrite_integrity) {
            temp_am->base_aof_info->integrity = 1;
            temp_am->base_aof_info->last_checksum = server.aof_rewrite_base_checksum;
            temp_am->base_aof_info->has_checksum = 1;
        }
        if (server.aof_rewrite_repl_offset >= 0) {
            /* Until now the post-fork stream had no usable offset. Publish it
             * with its BASE only if we captured every byte since the fork.
             * Even on suspension, preserve replay mode for the aligned prefix. */
            aofInfo *ai = listNodeValue(listLast(temp_am->incr_aof_list));
            ai->repl_aligned = 1;
            if (aofReplAlignmentActive()) {
                aofInfoSetRepl(ai, server.replid, server.aof_rewrite_repl_offset, ai->repl_stream_db);
            }
        }

        /* Drop HISTORY entries whose file was removed externally. With auto-GC,
         * aofDelHistoryFiles clears them all below anyway. */
        if (server.aof_disable_auto_gc) aofPruneMissingHistoryFiles(temp_am);

        /* Persist our modifications (fail-stop on post-rename dir fsync error). */
        if (persistAofManifestInternal(temp_am, true) == C_ERR) {
            bg_unlink(new_base_filepath);
            aofManifestFree(temp_am);
            sdsfree(new_base_filepath);
            if (new_incr_filepath) {
                bg_unlink(new_incr_filepath);
                sdsfree(new_incr_filepath);
            }
            server.aof_lastbgrewrite_status = C_ERR;
            server.stat_aofrw_consecutive_failures++;
            goto cleanup;
        }
        sdsfree(new_base_filepath);
        if (new_incr_filepath) sdsfree(new_incr_filepath);

        /* We can safely let `server.aof_manifest` point to 'temp_am' and free the previous one. */
        aofManifestFreeAndUpdate(temp_am);
        aofClearPendingReplAlignmentLeave();

        if (server.aof_state != AOF_OFF) {
            /* AOF enabled. */
            server.aof_current_size = getAppendOnlyFileSize(new_base_filename, NULL) + server.aof_last_incr_size;
            server.aof_rewrite_base_size = server.aof_current_size;
        }

        /* We don't care about the return value of `aofDelHistoryFiles`, because the history
         * deletion failure will not cause any problems. */
        aofDelHistoryFiles();

        server.aof_lastbgrewrite_status = C_OK;
        server.stat_aofrw_consecutive_failures = 0;

        serverLog(LL_NOTICE, "Background AOF rewrite finished successfully");
        /* Change state from WAIT_REWRITE to ON if needed */
        if (server.aof_state == AOF_WAIT_REWRITE) {
            server.aof_state = AOF_ON;

            /* Update the fsynced replication offset that just now become valid.
             * This could either be the one we took in startAppendOnly, or a
             * newer one set by the bio thread. */
            long long fsynced_reploff_pending =
                atomic_load_explicit(&server.fsynced_reploff_pending, memory_order_relaxed);
            server.fsynced_reploff = fsynced_reploff_pending;
        }

        bool resuming = server.aof_rewrite_repl_offset >= 0;
        server.aof_rewrite_repl_offset = -1;
        aofConsumeBioFsyncFailure();
        if (resuming && aofReplAlignmentActive()) {
            serverLog(LL_NOTICE, "Resuming AOF replication alignment after AOF rewrite completed.");
        }
        serverLog(LL_VERBOSE, "Background AOF rewrite signal handler took %lldus", ustime() - now);
    } else if (!bysignal && exitcode != 0) {
        server.aof_lastbgrewrite_status = C_ERR;
        server.stat_aofrw_consecutive_failures++;

        serverLog(LL_WARNING, "Background AOF rewrite terminated with error");
    } else {
        /* SIGUSR1 is whitelisted, so we have a way to kill a child without
         * triggering an error condition. */
        if (bysignal != SIGUSR1) {
            server.aof_lastbgrewrite_status = C_ERR;
            server.stat_aofrw_consecutive_failures++;
        }

        serverLog(LL_WARNING, "Background AOF rewrite terminated by signal %d", bysignal);
    }

cleanup:
    aofRemoveTempFile(server.child_pid, 0);
    /* Clear AOF buffer and delete temp incr aof for next rewrite. */
    if (server.aof_state == AOF_WAIT_REWRITE) {
        sdsfree(server.aof_buf);
        server.aof_buf = sdsempty();
        aofResetRetryBuf();
        aofDelTempIncrAofFile();
    }
    server.aof_rewrite_time_last = time(NULL) - server.aof_rewrite_time_start;
    server.aof_rewrite_time_start = -1;
    aofAbortReplAlignment();
    /* Schedule a new rewrite if we are waiting for it to switch the AOF ON, or while
     * files on disk don't match the current integrity or replication-alignment config. */
    if (server.aof_state == AOF_WAIT_REWRITE || (server.aof_state == AOF_ON && aofConfigNeedsRewrite()))
        server.aof_rewrite_scheduled = 1;
}
