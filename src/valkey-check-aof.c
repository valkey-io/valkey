/*
 * Copyright (c) 2009-2012, Pieter Noordhuis <pcnoordhuis at gmail dot com>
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

#include "server.h"
#include "crc64.h"

#include <sys/stat.h>
#include <sys/types.h>
#include <regex.h>
#include <libgen.h>
#include <stdint.h>
#define AOF_CHECK_OK 0
#define AOF_CHECK_EMPTY 1
#define AOF_CHECK_TRUNCATED 2
#define AOF_CHECK_TIMESTAMP_TRUNCATED 3

typedef enum {
    AOF_RESP,
    AOF_RDB_PREAMBLE,
    AOF_MULTI_PART,
} input_file_type;

aofManifest *aofManifestCreate(void);
void aofManifestFree(aofManifest *am);
aofManifest *aofLoadManifestFromFile(sds am_filepath, int *checksum_mismatch);
sds getAofManifestAsString(aofManifest *am);

#define ERROR(...)                                                              \
    {                                                                           \
        char __buf[1024];                                                       \
        snprintf(__buf, sizeof(__buf), __VA_ARGS__);                            \
        snprintf(error, sizeof(error), "0x%16llx: %s", (long long)epos, __buf); \
    }

static char error[1044];
static off_t epos;
static long long line = 1;
static time_t to_timestamp = 0;
static uint64_t expected_running_checksum = 0;
static int integrity_chain_active = 0;
static int rdb_tail_allowed = 1;
extern int rdbCheckRequireChecksum;
static int protected_resp_base = 0;
/* The last integrity block of the file (see processAnnotations()). */
static off_t block_start = 0;
static off_t block_payload_start = 0;
static off_t block_end = 0;

typedef struct {
    char *dirpath;
    char *manifest_filepath;
    aofManifest *am;
    listNode *next_incr;
    list *files_to_unlink;
    int resp_base;
    off_t footer_start;
    off_t footer_end;
    bool footer_has_crc;
} aofCheckCtx;

static int trailingIncrsAreEmpty(char *dirpath, listNode *start_node);
static void detachTrailingIncrs(aofCheckCtx *ctx);

/* Computes the CRC64 of the first 'len' bytes of 'fp'. */
static uint64_t computeBaseCrc(FILE *fp, char *filename, off_t len) {
    uint64_t crc = 0;
    unsigned char buf[16 * 1024];
    rewind(fp);
    while (len > 0) {
        size_t to_read = len > (off_t)sizeof(buf) ? sizeof(buf) : (size_t)len;
        if (fread(buf, to_read, 1, fp) != 1) {
            printf("Failed to read BASE AOF %s, aborting...\n", filename);
            exit(1);
        }
        crc = crc64(crc, buf, to_read);
        len -= to_read;
    }
    return crc;
}

/* Appends a fresh #CRC line at 'pos' after truncating a protected RESP base. */
static void writeBaseCrc(FILE *fp, char *filename, off_t pos) {
    char crc_line[64];
    int len = snprintf(crc_line, sizeof(crc_line), "%s%llu\r\n", AOF_CRC,
                       (unsigned long long)computeBaseCrc(fp, filename, pos));
    if (fseeko(fp, pos, SEEK_SET) == -1 || fwrite(crc_line, len, 1, fp) != 1 || fflush(fp)) {
        printf("Failed to write checksum to BASE AOF %s\n", filename);
        exit(1);
    }
}

int consumeNewline(char *buf) {
    if (buf[0] != '\r' || buf[1] != '\n') {
        ERROR("Expected \\r\\n, got: %02x%02x", buf[0], buf[1]);
        return 0;
    }
    line += 1;
    return 1;
}

int readLong(FILE *fp, char prefix, long *target) {
    char buf[128], *eptr;
    epos = ftello(fp);
    if (fgets(buf, sizeof(buf), fp) == NULL) {
        return 0;
    }
    if (buf[0] != prefix) {
        ERROR("Expected prefix '%c', got: '%c'", prefix, buf[0]);
        return 0;
    }
    *target = strtol(buf + 1, &eptr, 10);
    return consumeNewline(eptr);
}

int readBytes(FILE *fp, char *target, long length) {
    long real;
    epos = ftello(fp);
    real = fread(target, 1, length, fp);
    if (real != length) {
        ERROR("Expected to read %ld bytes, got %ld bytes", length, real);
        return 0;
    }
    return 1;
}

int readString(FILE *fp, char **target) {
    long len;
    *target = NULL;
    if (!readLong(fp, '$', &len)) {
        return 0;
    }

    if (len < 0 || len > LONG_MAX - 2) {
        ERROR("Expected to read string of %ld bytes, which is not in the suitable range", len);
        return 0;
    }

    /* Increase length to also consume \r\n */
    len += 2;
    *target = (char *)zmalloc(len);
    if (!readBytes(fp, *target, len)) {
        zfree(*target);
        *target = NULL;
        return 0;
    }
    if (!consumeNewline(*target + len - 2)) {
        zfree(*target);
        *target = NULL;
        return 0;
    }
    (*target)[len - 2] = '\0';
    return 1;
}

int readArgc(FILE *fp, long *target) {
    return readLong(fp, '*', target);
}

/* Used to decode a RESP record in the AOF file to obtain the original
 * server command, and also check whether the command is MULTI/EXEC. If the
 * command is MULTI, the parameter out_multi will be incremented by one, and
 * if the command is EXEC, the parameter out_multi will be decremented
 * by one. The parameter out_multi will be used by the upper caller to determine
 * whether the AOF file contains unclosed transactions.
 **/
int processRESP(FILE *fp, char *filename, int *out_multi) {
    long argc;
    char *str;

    if (!readArgc(fp, &argc)) return 0;

    for (int i = 0; i < argc; i++) {
        if (!readString(fp, &str)) return 0;
        if (i == 0) {
            if (strcasecmp(str, "multi") == 0) {
                if ((*out_multi)++) {
                    ERROR("Unexpected MULTI in AOF %s", filename);
                    zfree(str);
                    return 0;
                }
            } else if (strcasecmp(str, "exec") == 0) {
                if (--(*out_multi)) {
                    ERROR("Unexpected EXEC in AOF %s", filename);
                    zfree(str);
                    return 0;
                }
            }
        }
        zfree(str);
    }

    return 1;
}

/* Never turn a misplaced footer into a valid one by cutting off the bytes
 * after it. If any complete commands follow it, keep them. */
static off_t beforeReplFooter(aofCheckCtx *ctx, off_t pos) {
    return ctx->footer_end && pos == ctx->footer_end ? ctx->footer_start : pos;
}

/* Truncate the AOF file at 'trunc_pos' when a timestamp exceeds 'to_timestamp'.
 * Exits if trunc_pos is 0, if truncation is not allowed on this file, or on
 * ftruncate error. */
static void truncateAofToTimestamp(FILE *fp, char *filename, aofCheckCtx *ctx, off_t trunc_pos) {
    trunc_pos = beforeReplFooter(ctx, trunc_pos);
    if (trunc_pos == 0) {
        printf("AOF %s has nothing before timestamp %jd, "
               "aborting...\n",
               filename, (intmax_t)to_timestamp);
        exit(1);
    }
    if (ctx->next_incr && !trailingIncrsAreEmpty(ctx->dirpath, ctx->next_incr)) {
        printf("Failed to truncate AOF %s to timestamp %jd to offset %lld because it is not the last file.\n",
               filename, (intmax_t)to_timestamp, (long long)trunc_pos);
        printf("If you insist, please delete all files after this file according to the manifest "
               "file and delete the corresponding records in manifest file manually. Then re-run valkey-check-aof, "
               "with --fix if the manifest has a checksum to update.\n");
        exit(1);
    }
    if (ctx->next_incr) detachTrailingIncrs(ctx);
    if (ftruncate(fileno(fp), trunc_pos) == -1) {
        printf("Failed to truncate AOF %s to timestamp %jd\n", filename, (intmax_t)to_timestamp);
        exit(1);
    }
    if (protected_resp_base) writeBaseCrc(fp, filename, trunc_pos);
}

/* Used to parse an annotation in the AOF file, the annotation starts with '#'
 * in AOF.
 *
 * The processing rule of time annotation is that once the timestamp is found to
 * be greater than 'to_timestamp', the AOF after the annotation is truncated.
 * For Multi Part AOF, this is only allowed on the last file or a file
 * followed only by 0-byte INCR files.
 *
 * An integrity header starts a block, which is only truncated as a whole.
 *
 * Returns 1 to continue, 0 if the AOF was truncated to the timestamp, or -1 on an
 * error, with 'error' set.
 **/
static int processAnnotations(FILE *fp, char *filename, aofCheckCtx *ctx) {
    char buf[AOF_ANNOTATION_LINE_MAX_LEN];

    epos = ftello(fp);
    if (fgets(buf, sizeof(buf), fp) == NULL) {
        printf("Failed to read annotations from AOF %s, aborting...\n", filename);
        exit(1);
    }
    /* A line without a newline at the end of the file is a torn annotation. */
    if (feof(fp)) {
        ERROR("Torn annotation at the end of the file");
        return -1;
    }

    /* The footer is optional. A bad one costs a partial resync, not the
     * commands that follow it. Only a final CRC may follow a valid footer. */
    if (!strncmp(buf, AOF_REPL_V1, strlen(AOF_REPL_V1))) {
        if (!ctx->resp_base || ctx->footer_end || aofParseReplFooter(buf, NULL) == C_ERR) {
            printf("Warning: ignoring malformed or misplaced replication footer in AOF %s\n", filename);
        } else {
            ctx->footer_start = epos;
            ctx->footer_end = ftello(fp);
        }
        return 1;
    }
    if (ctx->footer_end && epos == ctx->footer_end && !ctx->footer_has_crc && aofParseBaseCrc(buf, NULL)) {
        ctx->footer_has_crc = true;
        ctx->footer_end = ftello(fp);
    }

    if (integrity_chain_active && !strncmp(buf, AOF_HDR_V1, strlen(AOF_HDR_V1))) {
        aofHeader hdr;
        const char *err;
        if (aofParseHeader(buf, strlen(buf), &hdr, &err) == C_ERR) {
            ERROR("Malformed AOF integrity header: %s", err);
            return -1;
        }
        if (!hdr.has_checksum) {
            ERROR("AOF integrity header lacks a checksum");
            return -1;
        }
        uint64_t computed_checksum = aofChecksumHeader(expected_running_checksum, buf, strlen(buf), &hdr);
        off_t current_pos = ftello(fp);

        if (aofChecksumBlock(fp, hdr.len, NULL, &computed_checksum) == C_ERR) {
            ERROR("AOF short read detected in the block of %lld bytes", hdr.len);
            return -1;
        }

        if (computed_checksum != hdr.checksum) {
            /* The first block continues the chain from the end of the file before it. */
            ERROR("AOF checksum mismatch. Calculated %llu, got %llu%s", (unsigned long long)computed_checksum,
                  (unsigned long long)hdr.checksum,
                  epos == 0 ? ". That's the first block of the file, so the AOF file before it may be missing blocks at its end" : "");
            return -1;
        }
        if (fseek(fp, current_pos, SEEK_SET) == -1) {
            printf("Error seeking in AOF file %s: %s\n", filename, strerror(errno));
            exit(1);
        }
        block_start = epos;
        block_payload_start = current_pos;
        block_end = current_pos + hdr.len;

        expected_running_checksum = computed_checksum;

        if (to_timestamp && hdr.has_ts && hdr.ts > to_timestamp) {
            truncateAofToTimestamp(fp, filename, ctx, block_start);
            return 0;
        }
    } else if (to_timestamp && !strncmp(buf, AOF_HDR_V1, strlen(AOF_HDR_V1))) {
        /* For files downgraded from integrity yes->no, still honor header ts:
         * for --truncate-to-timestamp without doing non-integrity block truncation. */
        aofHeader hdr;
        const char *err;
        if (aofParseHeader(buf, strlen(buf), &hdr, &err) == C_OK && hdr.has_ts && hdr.ts > to_timestamp) {
            truncateAofToTimestamp(fp, filename, ctx, epos);
            return 0;
        }
    }

    if (to_timestamp && strncmp(buf, "#TS:", 4) == 0) {
        char *endptr;
        errno = 0;
        time_t ts = strtol(buf + 4, &endptr, 10);
        if (errno != 0 || *endptr != '\r') {
            printf("Invalid timestamp annotation\n");
            exit(1);
        }
        if (ts <= to_timestamp) return 1;
        /* A timestamp inside a block is truncated together with its block. */
        off_t trunc_pos = epos < block_end ? block_start : epos;
        truncateAofToTimestamp(fp, filename, ctx, trunc_pos);
        if (trunc_pos < epos && epos > block_payload_start) {
            printf("The timestamp is inside a block, so the %lld bytes of the block before it "
                   "were truncated too\n",
                   (long long)(epos - block_payload_start));
        }
        return 0;
    }
    return 1;
}

/* Used to check the validity of a single AOF file. The AOF file can be:
 * 1. Old-style AOF
 * 2. Old-style RDB-preamble AOF
 * 3. BASE or INCR in Multi Part AOF
 * */
static int checkSingleAof(char *aof_filename, char *aof_filepath, aofCheckCtx *ctx, int fix, int preamble) {
    off_t pos = 0, diff;
    int multi = 0;
    char buf[2];

    /* Block offsets are per file. The caller sets the chain state (integrity_chain_active
     * and the expected running checksum). */
    block_end = 0;
    block_start = 0;
    block_payload_start = 0;
    ctx->footer_end = 0;
    ctx->footer_has_crc = false;

    FILE *fp = fopen(aof_filepath, "r+");
    if (fp == NULL) {
        printf("Cannot open file %s: %s, aborting...\n", aof_filepath, strerror(errno));
        exit(1);
    }

    struct valkey_stat sb;
    if (valkey_fstat(fileno(fp), &sb) == -1) {
        printf("Cannot stat file: %s, aborting...\n", aof_filename);
        fclose(fp);
        exit(1);
    }

    off_t size = sb.st_size;
    if (size == 0) {
        fclose(fp);
        return AOF_CHECK_EMPTY;
    }

    if (preamble) {
        char *argv[2] = {NULL, aof_filepath};
        if (redis_check_rdb_main(2, argv, fp) == C_ERR) {
            printf("RDB preamble of AOF file is not sane, aborting.\n");
            exit(1);
        } else {
            printf("RDB preamble is OK, proceeding with AOF tail...\n");
        }
        /* An RDB base written with integrity has no AOF tail, which its checksum
         * wouldn't cover. */
        if (!rdb_tail_allowed && getc(fp) != EOF) {
            printf("BASE AOF %s has data after its RDB\n", aof_filename);
            exit(1);
        }
    }

    while (1) {
        /* Inside a block, the file can only be truncated at the block start. */
        if (!multi && ftello(fp) >= block_end) pos = ftello(fp);
        if (fgets(buf, sizeof(buf), fp) == NULL) {
            if (feof(fp)) {
                break;
            }
            printf("Failed to read from AOF %s, aborting...\n", aof_filename);
            exit(1);
        }

        if (fseek(fp, -1, SEEK_CUR) == -1) {
            printf("Failed to fseek in AOF %s: %s", aof_filename, strerror(errno));
            exit(1);
        }

        if (buf[0] == '#') {
            int ret = processAnnotations(fp, aof_filepath, ctx);
            if (ret == 0) {
                fclose(fp);
                return AOF_CHECK_TIMESTAMP_TRUNCATED;
            }
            if (ret < 0) break;
        } else if (buf[0] == '*') {
            if (integrity_chain_active && ftello(fp) >= block_end) {
                ERROR("AOF command at offset %lld lacks an integrity header", (long long)ftello(fp));
                break;
            }
            if (!processRESP(fp, aof_filepath, &multi)) break;
            if (integrity_chain_active && ftello(fp) > block_end) {
                ERROR("AOF command extends past the end of its integrity block");
                break;
            }
        } else {
            printf("AOF %s format error\n", aof_filename);
            break;
        }
    }

    if (feof(fp) && multi && strlen(error) == 0) {
        ERROR("Reached EOF before reading EXEC for MULTI");
    }

    if (strlen(error) > 0) {
        printf("%s\n", error);
    }

    if (ctx->footer_end && ctx->footer_end != size) {
        printf("Warning: ignoring non-terminal replication footer in AOF %s\n", aof_filename);
    }
    if (pos < size) pos = beforeReplFooter(ctx, pos);
    diff = size - pos;

    /* In truncate-to-timestamp mode, just exit if there is nothing to truncate. */
    if (diff == 0 && to_timestamp) {
        printf("Truncate nothing in AOF %s to timestamp %jd\n", aof_filename, (intmax_t)to_timestamp);
        fclose(fp);
        return AOF_CHECK_OK;
    }

    printf("AOF analyzed: filename=%s, size=%lld, ok_up_to=%lld, ok_up_to_line=%lld, diff=%lld\n", aof_filename,
           (long long)size, (long long)pos, line, (long long)diff);
    if (diff > 0) {
        if (fix) {
            if (ctx->next_incr) {
                printf("Failed to truncate AOF %s because it is not the last file\n", aof_filename);
                exit(1);
            }

            char buf[64];
            printf("This will shrink the AOF %s from %lld bytes, with %lld bytes, to %lld bytes\n", aof_filename,
                   (long long)size, (long long)diff, (long long)pos);
            if (integrity_chain_active)
                printf("Alternatively, to load the AOF without integrity verification, set aof-integrity-check to no.\n");
            printf("Continue? [y/N]: ");
            if (fgets(buf, sizeof(buf), stdin) == NULL || strncasecmp(buf, "y", 1) != 0) {
                printf("Aborting...\n");
                exit(1);
            }
            if (ftruncate(fileno(fp), pos) == -1) {
                printf("Failed to truncate AOF %s\n", aof_filename);
                exit(1);
            } else {
                if (protected_resp_base) writeBaseCrc(fp, aof_filepath, pos);
                fclose(fp);
                return AOF_CHECK_TRUNCATED;
            }
        } else {
            printf("AOF %s is not valid. Use the --fix option to try fixing it.\n", aof_filename);
            if (integrity_chain_active)
                printf("Alternatively, to load the AOF without integrity verification, set aof-integrity-check to no.\n");
            exit(1);
        }
    }
    fclose(fp);
    return AOF_CHECK_OK;
}

/* Used to determine whether the file is an RDB file. These two possibilities:
 * 1. The file is an old style RDB-preamble AOF
 * 2. The file is a BASE AOF in Multi Part AOF
 * */
int fileIsRDB(char *filepath) {
    FILE *fp = fopen(filepath, "r");
    if (fp == NULL) {
        printf("Cannot open file %s: %s\n", filepath, strerror(errno));
        exit(1);
    }

    struct valkey_stat sb;
    if (valkey_fstat(fileno(fp), &sb) == -1) {
        printf("Cannot stat file: %s\n", filepath);
        fclose(fp);
        exit(1);
    }

    off_t size = sb.st_size;
    if (size == 0) {
        fclose(fp);
        return 0;
    }

    char sig[6];
    size_t siglen = fread(sig, 1, sizeof(sig), fp);
    if (rdbHasFileSignature(sig, siglen)) {
        fclose(fp);
        return 1;
    }

    fclose(fp);
    return 0;
}

/* Used to determine whether the file is a manifest file. */
#define MANIFEST_MAX_LINE 1024
int fileIsManifest(char *filepath) {
    int is_manifest = 0;
    FILE *fp = fopen(filepath, "r");
    if (fp == NULL) {
        printf("Cannot open file %s: %s\n", filepath, strerror(errno));
        exit(1);
    }

    struct valkey_stat sb;
    if (valkey_fstat(fileno(fp), &sb) == -1) {
        printf("Cannot stat file: %s\n", filepath);
        fclose(fp);
        exit(1);
    }

    off_t size = sb.st_size;
    if (size == 0) {
        fclose(fp);
        return 0;
    }

    char buf[MANIFEST_MAX_LINE + 1];
    while (1) {
        if (fgets(buf, MANIFEST_MAX_LINE + 1, fp) == NULL) {
            if (feof(fp)) {
                break;
            } else {
                printf("Cannot read file: %s\n", filepath);
                fclose(fp);
                exit(1);
            }
        }

        /* We will skip comments lines.
         * At present, the manifest format is fixed, see aofInfoFormat.
         * We will break directly as long as it encounters other items. */
        if (buf[0] == '#') {
            continue;
        } else if (!memcmp(buf, "file", strlen("file"))) {
            is_manifest = 1;
        } else {
            break;
        }
    }

    fclose(fp);
    return is_manifest;
}

/* Get the format of the file to be checked. It can be:
 * AOF_RESP: Old-style AOF
 * AOF_RDB_PREAMBLE: Old-style RDB-preamble AOF
 * AOF_MULTI_PART: manifest in Multi Part AOF
 *
 * valkey-check-aof tool will automatically perform different
 * verification logic according to different file formats.
 * */
input_file_type getInputFileType(char *filepath) {
    if (fileIsManifest(filepath)) {
        return AOF_MULTI_PART;
    } else if (fileIsRDB(filepath)) {
        return AOF_RDB_PREAMBLE;
    } else {
        return AOF_RESP;
    }
}

void printAofStyle(int ret, char *aofFileName, char *aofType) {
    if (ret == AOF_CHECK_OK) {
        printf("%s %s is valid\n", aofType, aofFileName);
    } else if (ret == AOF_CHECK_EMPTY) {
        printf("%s %s is empty\n", aofType, aofFileName);
    } else if (ret == AOF_CHECK_TIMESTAMP_TRUNCATED) {
        printf("Successfully truncated AOF %s to timestamp %jd\n", aofFileName, (intmax_t)to_timestamp);
    } else if (ret == AOF_CHECK_TRUNCATED) {
        printf("Successfully truncated AOF %s\n", aofFileName);
    }
}

/* Checks the CRC that ends a RESP base file written with integrity. */
void checkBaseCrc(char *filename, char *filepath) {
    FILE *fp = fopen(filepath, "r");
    struct valkey_stat sb;
    if (fp == NULL || valkey_fstat(fileno(fp), &sb) == -1) {
        printf("Cannot open file %s: %s, aborting...\n", filepath, strerror(errno));
        exit(1);
    }

    /* Find the last line, which must hold the CRC. */
    char tail[64 + 1];
    off_t tail_len = min(sb.st_size, (off_t)sizeof(tail) - 1);
    if (fseeko(fp, sb.st_size - tail_len, SEEK_SET) == -1 || fread(tail, tail_len, 1, fp) != 1) tail_len = 0;
    tail[tail_len] = '\0';
    off_t crc_line = tail_len - 2;
    while (crc_line > 0 && tail[crc_line - 1] != '\n') crc_line--;
    uint64_t expected;
    if (tail_len < 2 || (crc_line == 0 && tail_len < sb.st_size) ||
        memchr(tail + crc_line, '\0', tail_len - crc_line) || !aofParseBaseCrc(tail + crc_line, &expected)) {
        printf("BASE AOF %s lacks its checksum\n", filename);
        exit(1);
    }

    /* The CRC covers everything before its line. */
    uint64_t crc = computeBaseCrc(fp, filename, sb.st_size - tail_len + crc_line);
    fclose(fp);
    if (crc != expected) {
        printf("BASE AOF %s checksum mismatch. Calculated %llu, got %llu\n", filename, (unsigned long long)crc,
               (unsigned long long)expected);
        exit(1);
    }
}

/* Persists the manifest file atomically without prompting. */
static void persistManifestFile(char *manifest_filepath, aofManifest *am) {
    sds content = getAofManifestAsString(am);
    sds tmp_filepath = sdscatfmt(sdsempty(), "%s.tmp", manifest_filepath);
    FILE *fp = fopen(tmp_filepath, "w");
    if (fp == NULL || fwrite(content, sdslen(content), 1, fp) != 1 || fflush(fp) || fsync(fileno(fp)) ||
        fclose(fp) || rename(tmp_filepath, manifest_filepath) == -1 || fsyncFileDir(manifest_filepath) == -1) {
        printf("Failed to update the AOF manifest %s: %s\n", manifest_filepath, strerror(errno));
        exit(1);
    }
    sdsfree(tmp_filepath);
    sdsfree(content);
}

/* Rewrites the manifest with a checksum that matches its content, after a manual
 * edit. Asks for confirmation first. */
static void fixManifestChecksum(char *manifest_filepath, aofManifest *am) {
    char buf[64];
    printf("The AOF manifest checksum doesn't match its content, e.g. after a manual edit.\n");
    printf("Update the checksum? [y/N]: ");
    if (fgets(buf, sizeof(buf), stdin) == NULL || strncasecmp(buf, "y", 1) != 0) {
        printf("Aborting...\n");
        exit(1);
    }
    persistManifestFile(manifest_filepath, am);
    printf("Updated the AOF manifest checksum\n");
}

static void freeSdsListNode(void *ptr) {
    sdsfree((sds)ptr);
}

/* Returns 1 if every INCR entry starting at 'start_node' exists on disk as a
 * 0-byte regular file. Returns 0 if 'start_node' is NULL or any file is
 * missing or non-empty. */
static int trailingIncrsAreEmpty(char *dirpath, listNode *start_node) {
    if (!start_node) return 0;
    for (listNode *node = start_node; node != NULL; node = listNextNode(node)) {
        aofInfo *ai = (aofInfo *)listNodeValue(node);
        sds path = makePath(dirpath, ai->file_name);
        struct valkey_stat sb;
        int empty = (valkey_stat(path, &sb) == 0 && S_ISREG(sb.st_mode) && sb.st_size == 0);
        sdsfree(path);
        if (!empty) return 0;
    }
    return 1;
}

/* Detach empty INCRs durably before truncation, but only unlink their files
 * once the truncation has succeeded. */
static void detachTrailingIncrs(aofCheckCtx *ctx) {
    ctx->files_to_unlink = listCreate();
    listSetFreeMethod(ctx->files_to_unlink, freeSdsListNode);
    while (ctx->next_incr) {
        listNode *node = ctx->next_incr;
        ctx->next_incr = listNextNode(node);
        aofInfo *ai = listNodeValue(node);
        listAddNodeTail(ctx->files_to_unlink, makePath(ctx->dirpath, ai->file_name));
        listDelNode(ctx->am->incr_aof_list, node);
    }
    persistManifestFile(ctx->manifest_filepath, ctx->am);
}

/* Check if Multi Part AOF is valid. It will check the BASE file and INCR files
 * at once according to the manifest instructions (this is somewhat similar to
 * the server's AOF loading).
 *
 * When the verification is successful, we can guarantee:
 * 1. The manifest file format is valid
 * 2. Both BASE AOF and INCR AOFs format are valid
 * 3. No BASE or INCR AOFs files are missing
 *
 * Note that in Multi Part AOF, we only allow truncation for the last AOF file
 * (or, for --truncate-to-timestamp, a file followed solely by 0-byte INCR
 * files, which are removed from the manifest and unlinked).
 * */
void checkMultiPartAof(char *dirpath, char *manifest_filepath, int fix) {
    int ret;

    printf("Start checking Multi Part AOF\n");
    int checksum_mismatch = 0;
    /* With --fix, a manifest checksum mismatch is reported in checksum_mismatch rather
     * than failing, and the checksum is only updated once the files are checked. */
    aofManifest *am = aofLoadManifestFromFile(manifest_filepath, fix ? &checksum_mismatch : NULL);

    aofCheckCtx ctx = {
        .dirpath = dirpath,
        .manifest_filepath = manifest_filepath,
        .am = am,
    };

    if (am->base_aof_info) {
        sds aof_filename = am->base_aof_info->file_name;
        sds aof_filepath = makePath(dirpath, aof_filename);
        int aof_preamble = fileIsRDB(aof_filepath);

        printf("Start to check BASE AOF (%s format).\n", aof_preamble ? "RDB" : "RESP");
        protected_resp_base = am->base_aof_info->integrity && !aof_preamble;
        if (protected_resp_base) checkBaseCrc(aof_filename, aof_filepath);
        integrity_chain_active = 0;
        rdb_tail_allowed = !am->base_aof_info->integrity;
        rdbCheckRequireChecksum = am->base_aof_info->integrity;
        ctx.resp_base = !aof_preamble;
        ctx.next_incr = listFirst(am->incr_aof_list);
        ret = checkSingleAof(aof_filename, aof_filepath, &ctx, fix, aof_preamble);
        protected_resp_base = 0;
        /* The chain of the first INCR file starts where the base says. */
        if (am->base_aof_info->has_checksum) expected_running_checksum = am->base_aof_info->last_checksum;
        printAofStyle(ret, aof_filename, (char *)"BASE AOF");
        sdsfree(aof_filepath);
    }

    if (listLength(am->incr_aof_list)) {
        listNode *ln;
        listIter li;

        printf("Start to check INCR files.\n");
        listRewind(am->incr_aof_list, &li);
        while ((ln = listNext(&li)) != NULL) {
            aofInfo *ai = (aofInfo *)ln->value;
            sds aof_filename = (char *)ai->file_name;
            sds aof_filepath = makePath(dirpath, aof_filename);
            integrity_chain_active = ai->integrity;
            ctx.resp_base = 0;
            ctx.next_incr = listNextNode(ln);
            ret = checkSingleAof(aof_filename, aof_filepath, &ctx, fix, 0);
            /* The chain restarts after a file without integrity. */
            if (!ai->integrity) expected_running_checksum = 0;
            printAofStyle(ret, aof_filename, (char *)"INCR AOF");
            sdsfree(aof_filepath);
            if (ret == AOF_CHECK_TIMESTAMP_TRUNCATED) break;
        }
    }

    if (ctx.files_to_unlink) {
        listIter li;
        listNode *ln;
        listRewind(ctx.files_to_unlink, &li);
        while ((ln = listNext(&li)) != NULL) {
            sds path = (sds)listNodeValue(ln);
            if (unlink(path) == -1 && errno != ENOENT) {
                printf("Warning: failed to remove trailing empty AOF file %s: %s\n", path, strerror(errno));
            }
        }
        listRelease(ctx.files_to_unlink);
    }
    if (checksum_mismatch) {
        fixManifestChecksum(manifest_filepath, am);
    }
    aofManifestFree(am);
    printf("All AOF files and manifest are valid\n");
}

/* Check if old style AOF is valid. Internally, it will identify whether
 * the AOF is in RDB-preamble format, and will eventually call `checkSingleAof`
 * to do the check. */
void checkOldStyleAof(char *filepath, int fix, int preamble) {
    printf("Start checking Old-Style AOF\n");
    /* A RESP base can also be checked directly, without its manifest. */
    aofCheckCtx ctx = {.resp_base = !preamble};
    int ret = checkSingleAof(filepath, filepath, &ctx, fix, preamble);
    printAofStyle(ret, filepath, (char *)"AOF");
}

int redis_check_aof_main(int argc, char **argv) {
    char *filepath;
    char temp_filepath[PATH_MAX + 1];
    char *dirpath;
    int fix = 0;

    /* Verify integrity metadata whatever the server configuration. */
    server.aof_integrity_check = 1;

    if (argc < 2) {
        goto invalid_args;
    } else if (argc == 2) {
        if (!strcmp(argv[1], "-v") || !strcmp(argv[1], "--version")) {
            sds version = getVersion();
            printf("valkey-check-aof %s\n", version);
            sdsfree(version);
            exit(0);
        }

        filepath = argv[1];
    } else if (argc == 3) {
        if (!strcmp(argv[1], "--fix")) {
            filepath = argv[2];
            fix = 1;
        } else {
            goto invalid_args;
        }
    } else if (argc == 4) {
        if (!strcmp(argv[1], "--truncate-to-timestamp")) {
            char *endptr;
            errno = 0;
            to_timestamp = strtol(argv[2], &endptr, 10);
            if (errno != 0 || *endptr != '\0') {
                printf("Invalid timestamp, aborting...\n");
                exit(1);
            }
            filepath = argv[3];
        } else {
            goto invalid_args;
        }
    } else {
        goto invalid_args;
    }

    /* Check if filepath is longer than PATH_MAX */
    if (strnlen(filepath, PATH_MAX + 1) > PATH_MAX) {
        printf("Error: filepath is too long (exceeds PATH_MAX)\n");
        goto invalid_args;
    }

    /* In the glibc implementation dirname may modify their argument. */
    memcpy(temp_filepath, filepath, strlen(filepath) + 1);
    dirpath = dirname(temp_filepath);

    /* Select the corresponding verification method according to the input file type. */
    input_file_type type = getInputFileType(filepath);
    switch (type) {
    case AOF_MULTI_PART: checkMultiPartAof(dirpath, filepath, fix); break;
    case AOF_RESP: checkOldStyleAof(filepath, fix, 0); break;
    case AOF_RDB_PREAMBLE: checkOldStyleAof(filepath, fix, 1); break;
    }

    exit(0);

invalid_args:
    printf("Usage: %s [--fix|--truncate-to-timestamp $timestamp] <file.manifest|file.aof>\n", argv[0]);
    exit(1);
}
