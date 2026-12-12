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
static uint64_t expected_running_checksum = 0;
static int integrity_chain_active = 0;
static int rdb_tail_allowed = 1;
extern int rdbCheckRequireChecksum;
static off_t integrity_block_start = 0;
static off_t integrity_payload_start = 0;
static off_t integrity_validated_until = 0;

/* Truncate 'fp' to 'pos' bytes, retrying on EINTR. Returns C_OK on success,
 * C_ERR on failure. */
static int truncateAof(FILE *fp, off_t pos, const char *filename) {
    int fd = fileno(fp);
    int res;
    do {
        res = ftruncate(fd, pos);
    } while (res == -1 && errno == EINTR);
    if (res == -1) {
        printf("Failed to truncate AOF %s: %s\n", filename, strerror(errno));
        return C_ERR;
    }
    return C_OK;
}

/* Fsync 'fp' so any truncation is durable before valkey-check-aof exits,
 * retrying on EINTR. Returns C_OK on success, C_ERR on failure. */
static int syncAof(FILE *fp, const char *filename) {
    int fd = fileno(fp);
    int res;
    do {
        res = fsyncFile(fd);
    } while (res == -1 && errno == EINTR);
    if (res == -1) {
        printf("Failed to fsync AOF %s: %s\n", filename, strerror(errno));
        return C_ERR;
    }
    return C_OK;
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

/* Used to parse an annotation in the AOF file, the annotation starts with '#'
 * in AOF.
 *
 * The processing rule of time annotation is that once the timestamp is found to
 * be greater than 'to_timestamp', the AOF after the annotation is truncated.
 * Note that in Multi Part AOF, this truncation is only allowed when the last_file
 * parameter is 1.
 *
 * Returns 1 to continue, 0 if the AOF was truncated to the timestamp, or -1 on an
 * error, with 'error' set.
 **/
int processAnnotations(FILE *fp, char *filename, int last_file, time_t to_timestamp) {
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
        integrity_block_start = epos;
        integrity_payload_start = current_pos;
        integrity_validated_until = current_pos + hdr.len;

        expected_running_checksum = computed_checksum;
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
        /* A timestamp inside an integrity block is truncated together with its block. */
        off_t trunc_pos = (integrity_chain_active && epos < integrity_validated_until) ? integrity_block_start : epos;
        if (trunc_pos == 0) {
            printf("AOF %s has nothing before timestamp %jd, "
                   "aborting...\n",
                   filename, (intmax_t)to_timestamp);
            exit(1);
        }
        if (!last_file) {
            printf("Failed to truncate AOF %s to timestamp %jd to offset %lld because it is not the last file.\n",
                   filename, (intmax_t)to_timestamp, (long long)trunc_pos);
            printf(
                "If you insist, please delete all files after this file according to the manifest "
                "file and delete the corresponding records in manifest file manually. Then re-run valkey-check-aof, "
                "with --fix if the manifest has a checksum to update.\n");
            exit(1);
        }
        /* Truncate remaining AOF if exceeding 'to_timestamp' */
        if (truncateAof(fp, trunc_pos, filename) == C_ERR) {
            fclose(fp);
            exit(1);
        }
        if (trunc_pos < epos && epos > integrity_payload_start) {
            printf("The timestamp is inside an integrity block, so the %lld bytes of the block before it "
                   "were truncated too\n",
                   (long long)(epos - integrity_payload_start));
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
int checkSingleAof(char *aof_filename, char *aof_filepath, int last_file, int fix, int preamble, time_t to_timestamp) {
    off_t pos = 0, diff;
    int multi = 0;
    int result = AOF_CHECK_OK;
    int sync_on_success = last_file && (fix || to_timestamp != 0);
    char buf[2];

    error[0] = '\0';
    line = 1;

    /* Block offsets are per file. The caller sets the chain state (integrity_chain_active
     * and the expected running checksum). */
    integrity_validated_until = 0;
    integrity_block_start = 0;
    integrity_payload_start = 0;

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
        result = AOF_CHECK_EMPTY;
        goto done;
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
        /* Inside a verified integrity block, the file can only be truncated at the block start. */
        if (!multi && (!integrity_chain_active || ftello(fp) >= integrity_validated_until)) pos = ftello(fp);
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
            int ret = processAnnotations(fp, aof_filepath, last_file, to_timestamp);
            if (ret == 0) {
                result = AOF_CHECK_TIMESTAMP_TRUNCATED;
                goto done;
            }
            if (ret < 0) break;
        } else if (buf[0] == '*') {
            if (integrity_chain_active && ftello(fp) >= integrity_validated_until) {
                ERROR("AOF command at offset %lld lacks an integrity header", (long long)ftello(fp));
                break;
            }
            if (!processRESP(fp, aof_filepath, &multi)) break;
            if (integrity_chain_active && ftello(fp) > integrity_validated_until) {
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

    diff = size - pos;

    /* In truncate-to-timestamp mode, just exit if there is nothing to truncate. */
    if (diff == 0 && to_timestamp) {
        printf("Truncate nothing in AOF %s to timestamp %jd\n", aof_filename, (intmax_t)to_timestamp);
        goto done;
    }

    printf("AOF analyzed: filename=%s, size=%lld, ok_up_to=%lld, ok_up_to_line=%lld, diff=%lld\n", aof_filename,
           (long long)size, (long long)pos, line, (long long)diff);
    if (diff > 0) {
        if (fix) {
            if (!last_file) {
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
            if (truncateAof(fp, pos, aof_filename) == C_ERR) {
                fclose(fp);
                exit(1);
            }
            result = AOF_CHECK_TRUNCATED;
            goto done;
        } else {
            printf("AOF %s is not valid. Use the --fix option to try fixing it.\n", aof_filename);
            if (integrity_chain_active)
                printf("Alternatively, to load the AOF without integrity verification, set aof-integrity-check to no.\n");
            exit(1);
        }
    }

done:
    if (sync_on_success && syncAof(fp, aof_filename) == C_ERR) {
        fclose(fp);
        exit(1);
    }
    if (fclose(fp) == EOF && sync_on_success) {
        printf("Failed to close AOF %s: %s\n", aof_filename, strerror(errno));
        exit(1);
    }
    return result;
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

void printAofStyle(int ret, char *aofFileName, char *aofType, time_t to_timestamp) {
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
    char tail[64];
    off_t tail_len = sb.st_size < (off_t)sizeof(tail) ? sb.st_size : (off_t)sizeof(tail);
    if (fseeko(fp, sb.st_size - tail_len, SEEK_SET) == -1 || fread(tail, tail_len, 1, fp) != 1) tail_len = 0;
    off_t crc_line = tail_len - 2;
    while (crc_line > 0 && tail[crc_line - 1] != '\n') crc_line--;
    size_t prefix_len = strlen(AOF_CRC);
    uint64_t expected;
    if (tail_len < 2 || tail[tail_len - 2] != '\r' || tail[tail_len - 1] != '\n' ||
        (crc_line == 0 && tail_len < sb.st_size) || tail_len - crc_line < (off_t)prefix_len + 2 ||
        memcmp(tail + crc_line, AOF_CRC, prefix_len) ||
        !aofParseUint64(tail + crc_line + prefix_len, tail_len - 2 - crc_line - prefix_len, &expected)) {
        printf("BASE AOF %s lacks its checksum\n", filename);
        exit(1);
    }

    /* The CRC covers everything before its line. */
    off_t remaining = sb.st_size - tail_len + crc_line;
    uint64_t crc = 0;
    unsigned char buf[16 * 1024];
    rewind(fp);
    while (remaining > 0) {
        size_t to_read = remaining > (off_t)sizeof(buf) ? sizeof(buf) : (size_t)remaining;
        if (fread(buf, to_read, 1, fp) != 1) {
            printf("Failed to read BASE AOF %s, aborting...\n", filename);
            exit(1);
        }
        crc = crc64(crc, buf, to_read);
        remaining -= to_read;
    }
    fclose(fp);
    if (crc != expected) {
        printf("BASE AOF %s checksum mismatch. Calculated %llu, got %llu\n", filename, (unsigned long long)crc,
               (unsigned long long)expected);
        exit(1);
    }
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
    sds content = getAofManifestAsString(am);
    sds tmp_filepath = sdscatfmt(sdsempty(), "%s.tmp", manifest_filepath);
    FILE *fp = fopen(tmp_filepath, "w");
    if (fp == NULL || fwrite(content, sdslen(content), 1, fp) != 1 || fflush(fp) || fsync(fileno(fp)) ||
        fclose(fp) || rename(tmp_filepath, manifest_filepath) == -1) {
        printf("Failed to update the AOF manifest %s: %s\n", manifest_filepath, strerror(errno));
        exit(1);
    }
    printf("Updated the AOF manifest checksum\n");
    sdsfree(tmp_filepath);
    sdsfree(content);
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
 * Note that in Multi Part AOF, we only allow truncation for the last AOF file.
 * */
void checkMultiPartAof(char *dirpath, char *manifest_filepath, int fix, time_t to_timestamp) {
    int total_num = 0, aof_num = 0, last_file;
    int ret;

    printf("Start checking Multi Part AOF\n");
    int checksum_mismatch = 0;
    /* With --fix, a manifest checksum mismatch is reported in checksum_mismatch rather
     * than failing, and the checksum is only updated once the files are checked. */
    aofManifest *am = aofLoadManifestFromFile(manifest_filepath, fix ? &checksum_mismatch : NULL);

    if (am->base_aof_info) total_num++;
    if (am->incr_aof_list) total_num += listLength(am->incr_aof_list);

    if (am->base_aof_info) {
        sds aof_filename = am->base_aof_info->file_name;
        sds aof_filepath = makePath(dirpath, aof_filename);
        last_file = ++aof_num == total_num;
        int aof_preamble = fileIsRDB(aof_filepath);

        printf("Start to check BASE AOF (%s format).\n", aof_preamble ? "RDB" : "RESP");
        if (am->base_aof_info->integrity && !aof_preamble) checkBaseCrc(aof_filename, aof_filepath);
        integrity_chain_active = 0;
        rdb_tail_allowed = !am->base_aof_info->integrity;
        rdbCheckRequireChecksum = am->base_aof_info->integrity;
        ret = checkSingleAof(aof_filename, aof_filepath, last_file, fix, aof_preamble, to_timestamp);
        /* The chain of the first INCR file starts where the base says. */
        if (am->base_aof_info->has_checksum) expected_running_checksum = am->base_aof_info->last_checksum;
        printAofStyle(ret, aof_filename, (char *)"BASE AOF", to_timestamp);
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
            last_file = ++aof_num == total_num;
            integrity_chain_active = ai->integrity;
            ret = checkSingleAof(aof_filename, aof_filepath, last_file, fix, 0, to_timestamp);
            /* The chain restarts after a file without integrity. */
            if (!ai->integrity) expected_running_checksum = 0;
            printAofStyle(ret, aof_filename, (char *)"INCR AOF", to_timestamp);
            sdsfree(aof_filepath);
        }
    }

    if (checksum_mismatch) fixManifestChecksum(manifest_filepath, am);
    aofManifestFree(am);
    printf("All AOF files and manifest are valid\n");
}

/* Check if old style AOF is valid. Internally, it will identify whether
 * the AOF is in RDB-preamble format, and will eventually call `checkSingleAof`
 * to do the check. */
void checkOldStyleAof(char *filepath, int fix, int preamble, time_t to_timestamp) {
    printf("Start checking Old-Style AOF\n");
    int ret = checkSingleAof(filepath, filepath, 1, fix, preamble, to_timestamp);
    printAofStyle(ret, filepath, (char *)"AOF", to_timestamp);
}

int redis_check_aof_main(int argc, char **argv) {
    char *filepath;
    char temp_filepath[PATH_MAX + 1];
    char *dirpath;
    int fix = 0;
    time_t to_timestamp = 0;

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
    case AOF_MULTI_PART: checkMultiPartAof(dirpath, filepath, fix, to_timestamp); break;
    case AOF_RESP: checkOldStyleAof(filepath, fix, 0, to_timestamp); break;
    case AOF_RDB_PREAMBLE: checkOldStyleAof(filepath, fix, 1, to_timestamp); break;
    }

    exit(0);

invalid_args:
    printf("Usage: %s [--fix|--truncate-to-timestamp $timestamp] <file.manifest|file.aof>\n", argv[0]);
    exit(1);
}
