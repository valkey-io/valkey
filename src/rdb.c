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
/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "hashtable.h"
#include "server.h"
#include "ordered_index.h"
#include "lzf.h" /* LZF compression library */
#include "zipmap.h"
#include "endianconv.h"
#include "fpconv_dtoa.h"
#include "stream.h"
#include "functions.h"
#include "intset.h" /* Compact integer set structure */
#include "bio.h"
#include "zmalloc.h"
#include "module.h"
#include "cluster.h"
#include "cluster_migrateslots.h"
#include "compression.h"
#include "compression_stream.h"
#include "forkless.h"

#include <math.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <sys/types.h>
#include <sys/time.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <arpa/inet.h>
#include <sys/stat.h>
#include <sys/param.h>

/* Minimum size of the rdbcompression output buffer. Short-lived temporaries are
 * over-allocated to a fixed size so they come from a single jemalloc bin; sizing
 * them exactly spreads allocations across bins and inflates copy-on-write in
 * fork children. */
#define LZF_MIN_BUFFER_SIZE (8 * 1024)

/* This macro is called when the internal RDB structure is corrupt */
#define rdbReportCorruptRDB(...) rdbReportError(1, __LINE__, __VA_ARGS__)
/* This macro is called when RDB read failed (possibly a short read) */
#define rdbReportReadError(...) rdbReportError(0, __LINE__, __VA_ARGS__)

/* This macro tells if we are in the context of a RESTORE command, and not loading an RDB or AOF. */
#define isRestoreContext() ((server.current_client == NULL || server.current_client->id == CLIENT_ID_AOF) ? 0 : 1)

static unsigned long long rdb_stream_idmp_discarded_count;
static unsigned long long rdb_stream_nack_reassigned_count;

char *rdbFileBeingLoaded = NULL; /* used for rdb checking on read error */
extern int rdbCheckMode;
void rdbCheckError(const char *fmt, ...);
void rdbCheckSetError(const char *fmt, ...);
static int rdbLoadRioInternal(rio *rdb, int rdbflags, rdbSaveInfo *rsi, rdbLoadingCtx *rdb_loading_ctx);
void replicationEmptyDbCallback(hashtable *ht);

/* Resolve the configured policy to an algorithm. The `yes` policy follows the
 * default algorithm, while explicit algorithm names remain pinned. */
compressionAlgo rdbCompressionAlgorithm(rdb_compression_mode mode) {
    switch (mode) {
    case RDB_COMPRESSION_NO:
        return ALGO_NONE;
    case RDB_COMPRESSION_YES:
        return ALGO_LZF;
    case RDB_COMPRESSION_LZF:
        return ALGO_LZF;
    case RDB_COMPRESSION_LZ4:
        return ALGO_LZ4;
    case RDB_COMPRESSION_ZSTD:
        return ALGO_ZSTD;
    default:
        serverPanic("Unknown RDB compression mode: %d", mode);
    }
}

bool rdbHasFileSignature(const char *buf, size_t len) {
    return (len >= 6 &&
            (memcmp(buf, "REDIS0", 6) == 0 ||
             memcmp(buf, "VALKEY", 6) == 0)) ||
           (len >= VCS_MAGIC_SIZE && memcmp(buf, "VCS", VCS_MAGIC_SIZE) == 0);
}

/* Returns true if the RDB version is valid and accepted, false otherwise. This
 * function takes configuration into account. The parameter `is_valkey_magic`
 * indicates that an RDB file with the VALKEY magic string was parsed.
 * `is_redis_magic` indicates a legacy RDB file with the REDIS magic string.
 * When there is no magic string such as in DUMP/RESTORE, set both to false. */
bool rdbIsVersionAccepted(int rdbver, bool is_valkey_magic, bool is_redis_magic) {
    if (rdbver < 1) return false;
    if (is_valkey_magic && rdbver <= RDB_FOREIGN_VERSION_MAX) return false;
    if (is_redis_magic && rdbver > RDB_FOREIGN_VERSION_MAX) return false;
    if (server.rdb_version_check == RDB_VERSION_CHECK_STRICT) {
        if (rdbver > RDB_VERSION) return false; /* future version */
        if (rdbIsForeignVersion(rdbver)) return false;
    }
    return true;
}

#ifdef __GNUC__
void rdbReportError(int corruption_error, int linenum, char *reason, ...) __attribute__((format(printf, 3, 4)));
#endif
void rdbReportError(int corruption_error, int linenum, char *reason, ...) {
    va_list ap;
    char msg[1024];
    int len;

    len = snprintf(msg, sizeof(msg), "Internal error in RDB reading offset %llu, function at rdb.c:%d -> ",
                   (unsigned long long)server.loading_loaded_bytes, linenum);
    va_start(ap, reason);
    vsnprintf(msg + len, sizeof(msg) - len, reason, ap);
    va_end(ap);

    if (server.loading_rio && rioGetAsyncCloseError(server.loading_rio)) {
        /* The load was cancelled on purpose (rioCloseASAP): the read failed
         * because of that, the input is not truncated or corrupt. */
        serverLog(LL_WARNING, "%s. RDB load aborted because the replication link was lost.", msg);
        return;
    }
    if (isRestoreContext()) {
        /* If we're in the context of a RESTORE command, just propagate the error. */
        /* log in VERBOSE, and return (don't exit). */
        serverLog(LL_VERBOSE, "%s", msg);
        return;
    } else if (rdbCheckMode) {
        /* If we're inside the rdb checker, let it handle the error. */
        rdbCheckError("%s", msg);
    } else if (rdbFileBeingLoaded) {
        /* If we're loading an rdb file form disk, run rdb check (and exit) */
        serverLog(LL_WARNING, "%s", msg);
        char *argv[2] = {"", rdbFileBeingLoaded};
        if (anetIsFifo(argv[1])) {
            /* Cannot check RDB FIFO because we cannot reopen the FIFO and check already streamed data. */
            rdbCheckError("Cannot check RDB that is a FIFO: %s", argv[1]);
            return;
        }
        redis_check_rdb_main(2, argv, NULL);
    } else if (corruption_error) {
        /* In diskless loading, in case of corrupt file, log and exit. */
        serverLog(LL_WARNING, "%s. Failure loading rdb format", msg);
    } else {
        /* In diskless loading, in case of a short read (not a corrupt
         * file), log and proceed (don't exit). */
        serverLog(LL_WARNING,
                  "%s. Failure loading rdb format from socket, assuming connection error, resuming operation.", msg);
        return;
    }
    serverLog(LL_WARNING, "Terminating server after rdb file reading failure.");
    exit(1);
}

/* Route a corrupt compressed frame through the parser's fatal path, so a bad
 * stream logs and terminates instead of driving a full-sync retry loop. */
void rdbReportCorruptCompressedStream(const char *source) {
    serverLog(LL_WARNING, "Corrupt streaming-compressed RDB input. Unrecoverable error, aborting now.");
    rdbReportCorruptRDB("Corrupt compressed RDB stream from %s", source);
}

typedef struct {
    rdbAuxFieldEncoder encoder;
    rdbAuxFieldDecoder decoder;
} rdbAuxFieldCodec;

static void dictEntryDestructorSdsKeyHeapValue(void *entry) {
    dictEntry *de = entry;
    dictSdsDestructor(dictGetKey(de));
    dictVanillaFree(dictGetVal(de));
    zfree(de);
}

dictType rdbAuxFieldDictType = {
    .entryGetKey = dictEntryGetKey,
    .hashFunction = dictSdsCaseHash,
    .keyCompare = dictSdsKeyCaseCompare,
    .entryDestructor = dictEntryDestructorSdsKeyHeapValue,
};

dict *rdbAuxFields = NULL;

int rdbRegisterAuxField(char *auxfield, rdbAuxFieldEncoder encoder, rdbAuxFieldDecoder decoder) {
    if (rdbAuxFields == NULL) rdbAuxFields = dictCreate(&rdbAuxFieldDictType);
    rdbAuxFieldCodec *codec = zmalloc(sizeof(rdbAuxFieldCodec));
    codec->encoder = encoder;
    codec->decoder = decoder;
    return dictAdd(rdbAuxFields, sdsnew(auxfield), (void *)codec) == DICT_OK ? C_OK : C_ERR;
}

ssize_t rdbWriteRaw(rio *rdb, void *p, size_t len) {
    if (rdb && rioWrite(rdb, p, len) == 0) return -1;
    return len;
}

int rdbSaveType(rio *rdb, unsigned char type) {
    return rdbWriteRaw(rdb, &type, 1);
}

/* Load a "type" in RDB format, that is a one byte unsigned integer.
 * This function is not only used to load object types, but also special
 * "types" like the end-of-file type, the EXPIRE type, and so forth. */
int rdbLoadType(rio *rdb) {
    unsigned char type;
    if (rioRead(rdb, &type, 1) == 0) return -1;
    return type;
}

/* This is only used to load old databases stored with the RDB_OPCODE_EXPIRETIME
 * opcode. New versions of the server store using the RDB_OPCODE_EXPIRETIME_MS
 * opcode. On error -1 is returned, however this could be a valid time, so
 * to check for loading errors the caller should call rioGetReadError() after
 * calling this function. */
time_t rdbLoadTime(rio *rdb) {
    int32_t t32;
    if (rioRead(rdb, &t32, 4) == 0) return -1;
    return (time_t)t32;
}

ssize_t rdbSaveMillisecondTime(rio *rdb, long long t) {
    int64_t t64 = (int64_t)t;
    memrev64ifbe(&t64); /* Store in little endian. */
    return rdbWriteRaw(rdb, &t64, 8);
}

/* This function loads a time from the RDB file. It gets the version of the
 * RDB because, unfortunately, before Redis OSS 5 (RDB version 9), the function
 * failed to convert data to/from little endian, so RDB files with keys having
 * expires could not be shared between big endian and little endian systems
 * (because the expire time will be totally wrong). The fix for this is just
 * to call memrev64ifbe(), however if we fix this for all the RDB versions,
 * this call will introduce an incompatibility for big endian systems:
 * after upgrading to Redis OSS version 5 they will no longer be able to load their
 * own old RDB files. Because of that, we instead fix the function only for new
 * RDB versions, and load older RDB versions as we used to do in the past,
 * allowing big endian systems to load their own old RDB files.
 *
 * On I/O error the function returns LLONG_MAX, however if this is also a
 * valid stored value, the caller should use rioGetReadError() to check for
 * errors after calling this function. */
long long rdbLoadMillisecondTime(rio *rdb, int rdbver) {
    int64_t t64;
    if (rioRead(rdb, &t64, 8) == 0) return LLONG_MAX;
    if (rdbver >= 9)        /* Check the top comment of this function. */
        memrev64ifbe(&t64); /* Convert in big endian if the system is BE. */
    return (long long)t64;
}

/* Saves an encoded length. The first two bits in the first byte are used to
 * hold the encoding type. See the RDB_* definitions for more information
 * on the types of encoding. */
int rdbSaveLen(rio *rdb, uint64_t len) {
    unsigned char buf[2];
    size_t nwritten;

    if (len < (1 << 6)) {
        /* Save a 6 bit len */
        buf[0] = (len & 0xFF) | (RDB_6BITLEN << 6);
        if (rdbWriteRaw(rdb, buf, 1) == -1) return -1;
        nwritten = 1;
    } else if (len < (1 << 14)) {
        /* Save a 14 bit len */
        buf[0] = ((len >> 8) & 0xFF) | (RDB_14BITLEN << 6);
        buf[1] = len & 0xFF;
        if (rdbWriteRaw(rdb, buf, 2) == -1) return -1;
        nwritten = 2;
    } else if (len <= UINT32_MAX) {
        /* Save a 32 bit len */
        buf[0] = RDB_32BITLEN;
        if (rdbWriteRaw(rdb, buf, 1) == -1) return -1;
        uint32_t len32 = htonl(len);
        if (rdbWriteRaw(rdb, &len32, 4) == -1) return -1;
        nwritten = 1 + 4;
    } else {
        /* Save a 64 bit len */
        buf[0] = RDB_64BITLEN;
        if (rdbWriteRaw(rdb, buf, 1) == -1) return -1;
        len = htonu64(len);
        if (rdbWriteRaw(rdb, &len, 8) == -1) return -1;
        nwritten = 1 + 8;
    }
    return nwritten;
}


/* Load an encoded length. If the loaded length is a normal length as stored
 * with rdbSaveLen(), the read length is set to '*lenptr'. If instead the
 * loaded length describes a special encoding that follows, then '*isencoded'
 * is set to 1 and the encoding format is stored at '*lenptr'.
 *
 * See the RDB_ENC_* definitions in rdb.h for more information on special
 * encodings.
 *
 * The function returns -1 on error, 0 on success. */
int rdbLoadLenByRef(rio *rdb, int *isencoded, uint64_t *lenptr) {
    unsigned char buf[2];
    int type;

    if (isencoded) *isencoded = 0;
    if (rioRead(rdb, buf, 1) == 0) return -1;
    type = (buf[0] & 0xC0) >> 6;
    if (type == RDB_ENCVAL) {
        /* Read a 6 bit encoding type. */
        if (isencoded) *isencoded = 1;
        *lenptr = buf[0] & 0x3F;
    } else if (type == RDB_6BITLEN) {
        /* Read a 6 bit len. */
        *lenptr = buf[0] & 0x3F;
    } else if (type == RDB_14BITLEN) {
        /* Read a 14 bit len. */
        if (rioRead(rdb, buf + 1, 1) == 0) return -1;
        *lenptr = ((buf[0] & 0x3F) << 8) | buf[1];
    } else if (buf[0] == RDB_32BITLEN) {
        /* Read a 32 bit len. */
        uint32_t len;
        if (rioRead(rdb, &len, 4) == 0) return -1;
        *lenptr = ntohl(len);
    } else if (buf[0] == RDB_64BITLEN) {
        /* Read a 64 bit len. */
        uint64_t len;
        if (rioRead(rdb, &len, 8) == 0) return -1;
        *lenptr = ntohu64(len);
    } else {
        rdbReportCorruptRDB("Unknown length encoding %d in rdbLoadLen()", type);
        return -1; /* Never reached. */
    }
    return 0;
}

/* This is like rdbLoadLenByRef() but directly returns the value read
 * from the RDB stream, signaling an error by returning RDB_LENERR
 * (since it is a too large count to be applicable in any server data
 * structure). */
uint64_t rdbLoadLen(rio *rdb, int *isencoded) {
    uint64_t len;

    if (rdbLoadLenByRef(rdb, isencoded, &len) == -1) return RDB_LENERR;
    return len;
}

/* Encodes the "value" argument as integer when it fits in the supported ranges
 * for encoded types. If the function successfully encodes the integer, the
 * representation is stored in the buffer pointer to by "enc" and the string
 * length is returned. Otherwise, 0 is returned. */
int rdbEncodeInteger(long long value, unsigned char *enc) {
    if (value >= -(1 << 7) && value <= (1 << 7) - 1) {
        enc[0] = (RDB_ENCVAL << 6) | RDB_ENC_INT8;
        enc[1] = value & 0xFF;
        return 2;
    } else if (value >= -(1 << 15) && value <= (1 << 15) - 1) {
        enc[0] = (RDB_ENCVAL << 6) | RDB_ENC_INT16;
        enc[1] = value & 0xFF;
        enc[2] = (value >> 8) & 0xFF;
        return 3;
    } else if (value >= -((long long)1 << 31) && value <= ((long long)1 << 31) - 1) {
        enc[0] = (RDB_ENCVAL << 6) | RDB_ENC_INT32;
        enc[1] = value & 0xFF;
        enc[2] = (value >> 8) & 0xFF;
        enc[3] = (value >> 16) & 0xFF;
        enc[4] = (value >> 24) & 0xFF;
        return 5;
    } else {
        return 0;
    }
}

/* Loads an integer-encoded object with the specified encoding type "enctype".
 * The returned value changes according to the flags, see
 * rdbGenericLoadStringObject() for more info. */
void *rdbLoadIntegerObject(rio *rdb, int enctype, int flags, size_t *lenptr) {
    int plain = flags & RDB_LOAD_PLAIN;
    int sds = flags & RDB_LOAD_SDS;
    int encode = flags & RDB_LOAD_ENC;
    unsigned char enc[4];
    long long val;

    if (enctype == RDB_ENC_INT8) {
        if (rioRead(rdb, enc, 1) == 0) return NULL;
        val = (signed char)enc[0];
    } else if (enctype == RDB_ENC_INT16) {
        uint16_t v;
        if (rioRead(rdb, enc, 2) == 0) return NULL;
        v = ((uint32_t)enc[0]) | ((uint32_t)enc[1] << 8);
        val = (int16_t)v;
    } else if (enctype == RDB_ENC_INT32) {
        uint32_t v;
        if (rioRead(rdb, enc, 4) == 0) return NULL;
        v = ((uint32_t)enc[0]) | ((uint32_t)enc[1] << 8) | ((uint32_t)enc[2] << 16) | ((uint32_t)enc[3] << 24);
        val = (int32_t)v;
    } else {
        rdbReportCorruptRDB("Unknown RDB integer encoding type %d", enctype);
        return NULL; /* Never reached. */
    }
    if (plain || sds) {
        char buf[LONG_STR_SIZE], *p;
        int len = ll2string(buf, sizeof(buf), val);
        if (lenptr) *lenptr = len;
        p = plain ? zmalloc(len) : sdsnewlen(SDS_NOINIT, len);
        memcpy(p, buf, len);
        return p;
    } else if (encode) {
        return createStringObjectFromLongLongForValue(val);
    } else {
        return createStringObjectFromLongLongWithSds(val);
    }
}

/* String objects in the form "2391" "-100" without any space and with a
 * range of values that can fit in an 8, 16 or 32 bit signed value can be
 * encoded as integers to save space */
int rdbTryIntegerEncoding(char *s, size_t len, unsigned char *enc) {
    long long value;
    if (string2ll(s, len, &value)) {
        return rdbEncodeInteger(value, enc);
    } else {
        return 0;
    }
}

ssize_t rdbSaveLzfBlob(rio *rdb, void *data, size_t compress_len, size_t original_len) {
    unsigned char byte;
    ssize_t n, nwritten = 0;

    /* Data compressed! Let's save it on disk */
    byte = (RDB_ENCVAL << 6) | RDB_ENC_LZF;
    if ((n = rdbWriteRaw(rdb, &byte, 1)) == -1) goto writeerr;
    nwritten += n;

    if ((n = rdbSaveLen(rdb, compress_len)) == -1) goto writeerr;
    nwritten += n;

    if ((n = rdbSaveLen(rdb, original_len)) == -1) goto writeerr;
    nwritten += n;

    if ((n = rdbWriteRaw(rdb, data, compress_len)) == -1) goto writeerr;
    nwritten += n;

    return nwritten;

writeerr:
    return -1;
}

ssize_t rdbSaveLzfStringObject(rio *rdb, unsigned char *s, size_t len) {
    size_t comprlen, outlen;
    void *out;

    /* We require at least four bytes compression for this to be worth it */
    if (len <= 4) return 0;
    outlen = len - 4;
    /* Over-allocate to a fixed minimum so every allocation is served from the
     * same jemalloc bin. Exact-sized allocations spread across many bins, and in
     * a fork child that reuses pages still shared with the parent, driving
     * copy-on-write up to roughly the size of the dataset. */
    out = zmalloc(outlen + 1 > LZF_MIN_BUFFER_SIZE ? outlen + 1 : LZF_MIN_BUFFER_SIZE);
    comprlen = lzf_compress(s, len, out, outlen);
    ssize_t nwritten = comprlen ? rdbSaveLzfBlob(rdb, out, comprlen, len) : 0;
    zfree(out);
    return nwritten;
}

/* Load an LZF compressed string in RDB format. The returned value
 * changes according to 'flags'. For more info check the
 * rdbGenericLoadStringObject() function. */
void *rdbLoadLzfStringObject(rio *rdb, int flags, size_t *lenptr) {
    int plain = flags & RDB_LOAD_PLAIN;
    int sds = flags & RDB_LOAD_SDS;
    uint64_t len, clen;
    unsigned char *c = NULL;
    char *val = NULL;

    if ((clen = rdbLoadLen(rdb, NULL)) == RDB_LENERR) return NULL;
    if ((len = rdbLoadLen(rdb, NULL)) == RDB_LENERR) return NULL;
    if ((c = ztrymalloc(clen)) == NULL) {
        serverLog(isRestoreContext() ? LL_VERBOSE : LL_WARNING, "rdbLoadLzfStringObject failed allocating %llu bytes",
                  (unsigned long long)clen);
        goto err;
    }

    /* Allocate our target according to the uncompressed size. */
    if (plain) {
        val = ztrymalloc(len);
    } else {
        val = sdstrynewlen(SDS_NOINIT, len);
    }
    if (!val) {
        serverLog(isRestoreContext() ? LL_VERBOSE : LL_WARNING, "rdbLoadLzfStringObject failed allocating %llu bytes",
                  (unsigned long long)len);
        goto err;
    }

    if (lenptr) *lenptr = len;

    /* Load the compressed representation and uncompress it to target. */
    if (rioRead(rdb, c, clen) == 0) goto err;
    if (lzf_decompress(c, clen, val, len) != len) {
        rdbReportCorruptRDB("Invalid LZF compressed string");
        goto err;
    }
    zfree(c);

    if (plain || sds) {
        return val;
    } else {
        return createObject(OBJ_STRING, val);
    }
err:
    zfree(c);
    if (plain)
        zfree(val);
    else
        sdsfree(val);
    return NULL;
}

/* Save a string object as [len][data] on disk. If the object is a string
 * representation of an integer value we try to save it in a special form */
ssize_t rdbSaveRawString(rio *rdb, unsigned char *s, size_t len) {
    int enclen;
    ssize_t n, nwritten = 0;

    /* Try integer encoding */
    if (len <= 11) {
        unsigned char buf[5];
        if ((enclen = rdbTryIntegerEncoding((char *)s, len, buf)) > 0) {
            if (rdbWriteRaw(rdb, buf, enclen) == -1) return -1;
            return enclen;
        }
    }

    /* Try LZF compression. Values under 20 bytes don't compress, skip those.
     * Skip per-string LZF when the rio has whole-stream compression so we
     * don't compress twice; standalone rios (DUMP, AOF rewrite, diskless)
     * still hit this path. rdb may be NULL when rdbSavedObjectLen() calculates
     * the encoded length without writing the object. */
    if (server.rdb_compression != RDB_COMPRESSION_NO && len > 20 && !(rdb && rdb->stream_writer)) {
        n = rdbSaveLzfStringObject(rdb, s, len);
        if (n == -1) return -1;
        if (n > 0) return n;
        /* 0 means data can't be compressed; fall through and store verbatim. */
    }

    /* Store verbatim */
    if ((n = rdbSaveLen(rdb, len)) == -1) return -1;
    nwritten += n;
    if (len > 0) {
        if (rdbWriteRaw(rdb, s, len) == -1) return -1;
        nwritten += len;
    }
    return nwritten;
}

/* Save a long long value as either an encoded string or a string. */
ssize_t rdbSaveLongLongAsStringObject(rio *rdb, long long value) {
    unsigned char buf[32];
    ssize_t n, nwritten = 0;
    int enclen = rdbEncodeInteger(value, buf);
    if (enclen > 0) {
        return rdbWriteRaw(rdb, buf, enclen);
    } else {
        /* Encode as string */
        enclen = ll2string((char *)buf, 32, value);
        serverAssert(enclen < 32);
        if ((n = rdbSaveLen(rdb, enclen)) == -1) return -1;
        nwritten += n;
        if ((n = rdbWriteRaw(rdb, buf, enclen)) == -1) return -1;
        nwritten += n;
    }
    return nwritten;
}

/* Like rdbSaveRawString() gets an Object instead. */
ssize_t rdbSaveStringObject(rio *rdb, robj *obj) {
    /* Avoid to decode the object, then encode it again, if the
     * object is already integer encoded. */
    if (obj->encoding == OBJ_ENCODING_INT) {
        return rdbSaveLongLongAsStringObject(rdb, (long)objectGetVal(obj));
    } else {
        serverAssertWithInfo(NULL, obj, sdsEncodedObject(obj));
        return rdbSaveRawString(rdb, objectGetVal(obj), sdslen(objectGetVal(obj)));
    }
}

/* Load a string object from an RDB file according to flags:
 *
 * RDB_LOAD_NONE (no flags): load an RDB object, unencoded.
 * RDB_LOAD_ENC: If the returned type is an Object, try to
 *               encode it in a special way to be more memory
 *               efficient. When this flag is passed the function
 *               no longer guarantees that obj->ptr is an SDS string.
 * RDB_LOAD_PLAIN: Return a plain string allocated with zmalloc()
 *                 instead of an Object with an sds in it.
 * RDB_LOAD_SDS: Return an SDS string instead of an Object.
 *
 * On I/O error NULL is returned.
 */
void *rdbGenericLoadStringObject(rio *rdb, int flags, size_t *lenptr) {
    int plain = flags & RDB_LOAD_PLAIN;
    int sds = flags & RDB_LOAD_SDS;
    int isencoded;
    unsigned long long len;

    len = rdbLoadLen(rdb, &isencoded);
    if (len == RDB_LENERR) return NULL;

    if (isencoded) {
        switch (len) {
        case RDB_ENC_INT8:
        case RDB_ENC_INT16:
        case RDB_ENC_INT32: return rdbLoadIntegerObject(rdb, len, flags, lenptr);
        case RDB_ENC_LZF: return rdbLoadLzfStringObject(rdb, flags, lenptr);
        default: rdbReportCorruptRDB("Unknown RDB string encoding type %llu", len); return NULL;
        }
    }

    if (plain || sds) {
        void *buf = plain ? ztrymalloc(len) : sdstrynewlen(SDS_NOINIT, len);
        if (!buf) {
            serverLog(isRestoreContext() ? LL_VERBOSE : LL_WARNING,
                      "rdbGenericLoadStringObject failed allocating %llu bytes", len);
            return NULL;
        }
        if (lenptr) *lenptr = len;
        if (len && rioRead(rdb, buf, len) == 0) {
            if (plain)
                zfree(buf);
            else
                sdsfree(buf);
            return NULL;
        }
        return buf;
    } else {
        robj *o = tryCreateStringObject(SDS_NOINIT, len);
        if (!o) {
            serverLog(isRestoreContext() ? LL_VERBOSE : LL_WARNING,
                      "rdbGenericLoadStringObject failed allocating %llu bytes", len);
            return NULL;
        }
        if (len && rioRead(rdb, objectGetVal(o), len) == 0) {
            decrRefCount(o);
            return NULL;
        }
        return o;
    }
}

robj *rdbLoadStringObject(rio *rdb) {
    return rdbGenericLoadStringObject(rdb, RDB_LOAD_NONE, NULL);
}

robj *rdbLoadEncodedStringObject(rio *rdb) {
    return rdbGenericLoadStringObject(rdb, RDB_LOAD_ENC, NULL);
}

/* Save a double value. Doubles are saved as strings prefixed by an unsigned
 * 8 bit integer specifying the length of the representation.
 * This 8 bit integer has special values in order to specify the following
 * conditions:
 * 253: not a number
 * 254: + inf
 * 255: - inf
 */
ssize_t rdbSaveDoubleValue(rio *rdb, double val) {
    unsigned char buf[128];
    int len;

    if (isnan(val)) {
        buf[0] = 253;
        len = 1;
    } else if (!isfinite(val)) {
        len = 1;
        buf[0] = (val < 0) ? 255 : 254;
    } else {
        long long lvalue;
        /* Integer printing function is much faster, check if we can safely use it. */
        if (double2ll(val, &lvalue))
            ll2string((char *)buf + 1, sizeof(buf) - 1, lvalue);
        else {
            const int dlen = fpconv_dtoa(val, (char *)buf + 1);
            buf[dlen + 1] = '\0';
        }
        buf[0] = strlen((char *)buf + 1);
        len = buf[0] + 1;
    }
    return rdbWriteRaw(rdb, buf, len);
}

/* For information about double serialization check rdbSaveDoubleValue() */
int rdbLoadDoubleValue(rio *rdb, double *val) {
    char buf[256];
    unsigned char len;

    if (rioRead(rdb, &len, 1) == 0) return -1;
    switch (len) {
    case 255: *val = R_NegInf; return 0;
    case 254: *val = R_PosInf; return 0;
    case 253: *val = R_Nan; return 0;
    default:
        if (rioRead(rdb, buf, len) == 0) return -1;
        buf[len] = '\0';
        if (sscanf(buf, "%lg", val) != 1) return -1;
        return 0;
    }
}

/* Saves a double for RDB 8 or greater, where IE754 binary64 format is assumed.
 * We just make sure the integer is always stored in little endian; otherwise,
 * the value is copied verbatim from memory to disk.
 *
 * Return -1 on error, the size of the serialized value on success. */
int rdbSaveBinaryDoubleValue(rio *rdb, double val) {
    memrev64ifbe(&val);
    return rdbWriteRaw(rdb, &val, sizeof(val));
}

/* Loads a double from RDB 8 or greater. See rdbSaveBinaryDoubleValue() for
 * more info. On error -1 is returned; otherwise, 0. */
int rdbLoadBinaryDoubleValue(rio *rdb, double *val) {
    if (rioRead(rdb, val, sizeof(*val)) == 0) return -1;
    memrev64ifbe(val);
    return 0;
}

/* Like rdbSaveBinaryDoubleValue() but single precision. */
int rdbSaveBinaryFloatValue(rio *rdb, float val) {
    memrev32ifbe(&val);
    return rdbWriteRaw(rdb, &val, sizeof(val));
}

/* Like rdbLoadBinaryDoubleValue() but single precision. */
int rdbLoadBinaryFloatValue(rio *rdb, float *val) {
    if (rioRead(rdb, val, sizeof(*val)) == 0) return -1;
    memrev32ifbe(val);
    return 0;
}

/* Return the RDB object type to use for saving object "o", or -1 if the object
 * can't be represented in the given RDB version (only for older RDB). */
int rdbGetObjectType(robj *o, int rdbver) {
    switch (objectGetType(o)) {
    case OBJ_STRING: return RDB_TYPE_STRING;
    case OBJ_LIST:
        if (objectGetEncoding(o) == OBJ_ENCODING_QUICKLIST || objectGetEncoding(o) == OBJ_ENCODING_LISTPACK)
            return RDB_TYPE_LIST_QUICKLIST_2;
        else
            serverPanic("Unknown list encoding");
    case OBJ_SET:
        if (objectGetEncoding(o) == OBJ_ENCODING_INTSET)
            return RDB_TYPE_SET_INTSET;
        else if (objectGetEncoding(o) == OBJ_ENCODING_HASHTABLE)
            return RDB_TYPE_SET;
        else if (objectGetEncoding(o) == OBJ_ENCODING_LISTPACK)
            return RDB_TYPE_SET_LISTPACK;
        else
            serverPanic("Unknown set encoding");
    case OBJ_ZSET:
        if (objectGetEncoding(o) == OBJ_ENCODING_LISTPACK)
            return RDB_TYPE_ZSET_LISTPACK;
        else if (objectGetEncoding(o) == OBJ_ENCODING_BTREE)
            return RDB_TYPE_ZSET_2;
        else
            serverPanic("Unknown sorted set encoding");
    case OBJ_HASH:
        if (hashTypeHasVolatileFields(o)) {
            /* Field TTLs need a TTL-capable RDB type: HASH_2 triplets for
             * RDB 80 (9.0) and newer targets, regardless of the in-memory
             * encoding; older targets can't store them. */
            if (rdbver >= 80) return RDB_TYPE_HASH_2;
            return -1; /* can't be stored in old RDB */
        }
        if (objectGetEncoding(o) == OBJ_ENCODING_LISTPACK) return RDB_TYPE_HASH_LISTPACK;
        if (objectGetEncoding(o) == OBJ_ENCODING_HASHTABLE) return RDB_TYPE_HASH;
        serverPanic("Unknown hash encoding");
    case OBJ_STREAM: return RDB_TYPE_STREAM_LISTPACKS_3;
    case OBJ_PATH_HASH:
        if (rdbver >= 81)
            return RDB_TYPE_PATH_HASH;
        else
            return -1; /* can't be stored in old RDB */
    case OBJ_MODULE: return RDB_TYPE_MODULE_2;
    default: serverPanic("Unknown object type");
    }
    return -1; /* avoid warning */
}

/* Use rdbLoadType() to load an object type, accepting foreign types only in
 * their own version namespace. Return -1 for an unsupported object type. */
int rdbLoadObjectType(rio *rdb, int rdbver) {
    int type;
    if ((type = rdbLoadType(rdb)) == -1) return -1;
    if (!rdbIsObjectType(type) && !rdbIsSupportedForeignType(rdbver, type)) return -1;
    return type;
}

/* This helper function serializes a consumer group Pending Entries List (PEL)
 * into the RDB file. The 'nacks' argument tells the function if also persist
 * the information about the not acknowledged message, or if to persist
 * just the IDs: this is useful because for the global consumer group PEL
 * we serialized the NACKs as well, but when serializing the local consumer
 * PELs we just add the ID, that will be resolved inside the global PEL to
 * put a reference to the same structure. */
ssize_t rdbSaveStreamPEL(rio *rdb, rax *pel, int nacks) {
    ssize_t n, nwritten = 0;

    /* Number of entries in the PEL. */
    if ((n = rdbSaveLen(rdb, raxSize(pel))) == -1) return -1;
    nwritten += n;

    /* Save each entry. */
    raxIterator ri;
    raxStart(&ri, pel);
    raxSeek(&ri, "^", NULL, 0);
    while (raxNext(&ri)) {
        /* We store IDs in raw form as 128 bit big endian numbers, like
         * they are inside the radix tree key. */
        if ((n = rdbWriteRaw(rdb, ri.key, sizeof(streamID))) == -1) {
            raxStop(&ri);
            return -1;
        }
        nwritten += n;

        if (nacks) {
            streamNACK *nack = ri.data;
            if ((n = rdbSaveMillisecondTime(rdb, nack->delivery_time)) == -1) {
                raxStop(&ri);
                return -1;
            }
            nwritten += n;
            if ((n = rdbSaveLen(rdb, nack->delivery_count)) == -1) {
                raxStop(&ri);
                return -1;
            }
            nwritten += n;
            /* We don't save the consumer name: we'll save the pending IDs
             * for each consumer in the consumer PEL, and resolve the consumer
             * at loading time. */
        }
    }
    raxStop(&ri);
    return nwritten;
}

/* Serialize the consumers of a stream consumer group into the RDB. Helper
 * function for the stream data type serialization. What we do here is to
 * persist the consumer metadata, and it's PEL, for each consumer. */
ssize_t rdbSaveStreamConsumers(rio *rdb, streamCG *cg) {
    ssize_t n, nwritten = 0;

    /* Number of consumers in this consumer group. */
    if ((n = rdbSaveLen(rdb, raxSize(cg->consumers))) == -1) return -1;
    nwritten += n;

    /* Save each consumer. */
    raxIterator ri;
    raxStart(&ri, cg->consumers);
    raxSeek(&ri, "^", NULL, 0);
    while (raxNext(&ri)) {
        streamConsumer *consumer = ri.data;

        /* Consumer name. */
        if ((n = rdbSaveRawString(rdb, ri.key, ri.key_len)) == -1) {
            raxStop(&ri);
            return -1;
        }
        nwritten += n;

        /* Seen time. */
        if ((n = rdbSaveMillisecondTime(rdb, consumer->seen_time)) == -1) {
            raxStop(&ri);
            return -1;
        }
        nwritten += n;

        /* Active time. */
        if ((n = rdbSaveMillisecondTime(rdb, consumer->active_time)) == -1) {
            raxStop(&ri);
            return -1;
        }
        nwritten += n;

        /* Consumer PEL, without the ACKs (see last parameter of the function
         * passed with value of 0), at loading time we'll lookup the ID
         * in the consumer group global PEL and will put a reference in the
         * consumer local PEL. */
        if ((n = rdbSaveStreamPEL(rdb, consumer->pel, 0)) == -1) {
            raxStop(&ri);
            return -1;
        }
        nwritten += n;
    }
    raxStop(&ri);
    return nwritten;
}

/* Save an Object.
 * Returns -1 on error, number of bytes written on success. */
ssize_t rdbSaveObject(rio *rdb, robj *o, robj *key, int dbid, unsigned char rdbtype) {
    ssize_t n = 0, nwritten = 0;
    if (objectGetType(o) == OBJ_STRING) {
        /* Save a string value */
        if ((n = rdbSaveStringObject(rdb, o)) == -1) return -1;
        nwritten += n;
    } else if (objectGetType(o) == OBJ_LIST) {
        /* Save a list value */
        if (objectGetEncoding(o) == OBJ_ENCODING_QUICKLIST) {
            quicklist *ql = objectGetVal(o);
            quicklistNode *node = ql->head;

            if ((n = rdbSaveLen(rdb, ql->len)) == -1) return -1;
            nwritten += n;

            while (node) {
                if ((n = rdbSaveLen(rdb, node->container)) == -1) return -1;
                nwritten += n;

                if (quicklistNodeIsCompressed(node)) {
                    void *data;
                    size_t compress_len = quicklistGetLzf(node, &data);
                    if ((n = rdbSaveLzfBlob(rdb, data, compress_len, node->sz)) == -1) return -1;
                    nwritten += n;
                } else {
                    if ((n = rdbSaveRawString(rdb, node->entry, node->sz)) == -1) return -1;
                    nwritten += n;
                }
                node = node->next;
            }
        } else if (objectGetEncoding(o) == OBJ_ENCODING_LISTPACK) {
            unsigned char *lp = objectGetVal(o);

            /* Save list listpack as a fake quicklist that only has a single node. */
            if ((n = rdbSaveLen(rdb, 1)) == -1) return -1;
            nwritten += n;
            if ((n = rdbSaveLen(rdb, QUICKLIST_NODE_CONTAINER_PACKED)) == -1) return -1;
            nwritten += n;
            if ((n = rdbSaveRawString(rdb, lp, lpBytes(lp))) == -1) return -1;
            nwritten += n;
        } else {
            serverPanic("Unknown list encoding");
        }
    } else if (objectGetType(o) == OBJ_SET) {
        /* Save a set value */
        if (objectGetEncoding(o) == OBJ_ENCODING_HASHTABLE) {
            hashtable *set = objectGetVal(o);

            if ((n = rdbSaveLen(rdb, hashtableSize(set))) == -1) {
                return -1;
            }
            nwritten += n;

            hashtableIterator iterator;
            hashtableInitIterator(&iterator, set, 0);
            void *next;
            while (hashtableNext(&iterator, &next)) {
                sds ele = next;
                if ((n = rdbSaveRawString(rdb, (unsigned char *)ele, sdslen(ele))) == -1) {
                    hashtableCleanupIterator(&iterator);
                    return -1;
                }
                nwritten += n;
            }
            hashtableCleanupIterator(&iterator);
        } else if (objectGetEncoding(o) == OBJ_ENCODING_INTSET) {
            size_t l = intsetBlobLen((intset *)objectGetVal(o));

            if ((n = rdbSaveRawString(rdb, objectGetVal(o), l)) == -1) return -1;
            nwritten += n;
        } else if (objectGetEncoding(o) == OBJ_ENCODING_LISTPACK) {
            size_t l = lpBytes((unsigned char *)objectGetVal(o));
            if ((n = rdbSaveRawString(rdb, objectGetVal(o), l)) == -1) return -1;
            nwritten += n;
        } else {
            serverPanic("Unknown set encoding");
        }
    } else if (objectGetType(o) == OBJ_ZSET) {
        /* Save a sorted set value */
        if (objectGetEncoding(o) == OBJ_ENCODING_LISTPACK) {
            size_t l = lpBytes((unsigned char *)objectGetVal(o));

            if ((n = rdbSaveRawString(rdb, objectGetVal(o), l)) == -1) return -1;
            nwritten += n;
        } else if (objectGetEncoding(o) == OBJ_ENCODING_BTREE) {
            zset *zs = objectGetVal(o);

            if ((n = rdbSaveLen(rdb, orderedIndexLength(zs->oi))) == -1) return -1;
            nwritten += n;

            /* We save the elements from the greatest to the smallest
             * (that's trivial since the elements are already ordered in
             * the ordered index): this improves the load process, since
             * the next loaded element will always be the smaller, so
             * adding to the ordered index will always immediately stop
             * at the head, making the insertion O(1) instead of O(log(N)). */
            OrderedIndexIterator iter;
            orderedIndexInitIterator(&iter, zs->oi);
            OrderedIndexItem *item;
            while ((item = orderedIndexPrev(&iter)) != NULL) {
                const char *ele;
                size_t ele_len;
                orderedIndexItemGetElement(item, &ele, &ele_len);
                if ((n = rdbSaveRawString(rdb, (unsigned char *)ele, ele_len)) == -1) {
                    return -1;
                }
                nwritten += n;
                if ((n = rdbSaveBinaryDoubleValue(rdb, orderedIndexItemGetScore(item))) == -1) return -1;
                nwritten += n;
            }
        } else {
            serverPanic("Unknown sorted set encoding");
        }
    } else if (objectGetType(o) == OBJ_HASH) {
        /* Save a hash value */
        if (objectGetEncoding(o) == OBJ_ENCODING_LISTPACK && rdbtype == RDB_TYPE_HASH_2) {
            /* A listpack hash with field TTLs: write the field/value/expiry
             * triplet format without converting the in-memory object. */
            unsigned char *zl = objectGetVal(o);
            unsigned char field_intbuf[LP_INTBUF_SIZE], value_intbuf[LP_INTBUF_SIZE];

            if ((n = rdbSaveLen(rdb, hashTypeLength(o))) == -1) return -1;
            nwritten += n;

            unsigned char *p = lpFirst(zl);
            while (p) {
                int64_t flen, vlen;
                unsigned char *field = lpGet(p, &flen, field_intbuf);
                unsigned char *vptr = lpNext(zl, p);
                serverAssert(vptr != NULL);
                unsigned char *value = lpGet(vptr, &vlen, value_intbuf);
                long long expiry = hashTypeListpackGetExpiry(zl, vptr);

                if ((n = rdbSaveRawString(rdb, field, flen)) == -1) return -1;
                nwritten += n;
                if ((n = rdbSaveRawString(rdb, value, vlen)) == -1) return -1;
                nwritten += n;
                if ((n = rdbSaveMillisecondTime(rdb, expiry)) == -1) return -1;
                nwritten += n;

                p = lpNext(zl, vptr);
            }
        } else if (objectGetEncoding(o) == OBJ_ENCODING_LISTPACK) {
            size_t l = lpBytes((unsigned char *)objectGetVal(o));

            if ((n = rdbSaveRawString(rdb, objectGetVal(o), l)) == -1) return -1;
            nwritten += n;
        } else if (objectGetEncoding(o) == OBJ_ENCODING_HASHTABLE) {
            serverAssert(rdbtype == RDB_TYPE_HASH || rdbtype == RDB_TYPE_HASH_2);
            hashtable *ht = objectGetVal(o);

            if ((n = rdbSaveLen(rdb, hashtableSize(ht))) == -1) {
                return -1;
            }
            nwritten += n;
            /* check if need to add expired time for the hash fields */
            bool add_expiry = (rdbtype == RDB_TYPE_HASH_2);
            hashtableIterator iter;
            hashtableInitIterator(&iter, ht, HASHTABLE_ITER_SKIP_VALIDATION);
            void *next;
            while (hashtableNext(&iter, &next)) {
                sds field = entryGetField(next);
                size_t value_len;
                unsigned char *value = (unsigned char *)entryGetValue(next, &value_len);

                if ((n = rdbSaveRawString(rdb, (unsigned char *)field, sdslen(field))) == -1) {
                    hashtableCleanupIterator(&iter);
                    return -1;
                }
                nwritten += n;
                if ((n = rdbSaveRawString(rdb, value, value_len)) == -1) {
                    hashtableCleanupIterator(&iter);
                    return -1;
                }
                nwritten += n;
                if (add_expiry) {
                    long long expiry = entryGetExpiry(next);
                    if ((n = rdbSaveMillisecondTime(rdb, expiry)) == -1) {
                        hashtableCleanupIterator(&iter);
                        return -1;
                    }
                    nwritten += n;
                }
            }
            hashtableCleanupIterator(&iter);

        } else {
            serverPanic("Unknown hash encoding");
        }
    } else if (objectGetType(o) == OBJ_STREAM) {
        /* Store how many listpacks we have inside the radix tree. */
        stream *s = objectGetVal(o);
        rax *rax = s->rax;
        if ((n = rdbSaveLen(rdb, raxSize(rax))) == -1) return -1;
        nwritten += n;

        /* Serialize all the listpacks inside the radix tree as they are,
         * when loading back, we'll use the first entry of each listpack
         * to insert it back into the radix tree. */
        raxIterator ri;
        raxStart(&ri, rax);
        raxSeek(&ri, "^", NULL, 0);
        while (raxNext(&ri)) {
            unsigned char *lp = ri.data;
            size_t lp_bytes = lpBytes(lp);
            if ((n = rdbSaveRawString(rdb, ri.key, ri.key_len)) == -1) {
                raxStop(&ri);
                return -1;
            }
            nwritten += n;
            if ((n = rdbSaveRawString(rdb, lp, lp_bytes)) == -1) {
                raxStop(&ri);
                return -1;
            }
            nwritten += n;
        }
        raxStop(&ri);

        /* Save the number of elements inside the stream. We cannot obtain
         * this easily later, since our macro nodes should be checked for
         * number of items: not a great CPU / space tradeoff. */
        if ((n = rdbSaveLen(rdb, s->length)) == -1) return -1;
        nwritten += n;
        /* Save the last entry ID. */
        if ((n = rdbSaveLen(rdb, s->last_id.ms)) == -1) return -1;
        nwritten += n;
        if ((n = rdbSaveLen(rdb, s->last_id.seq)) == -1) return -1;
        nwritten += n;
        /* Save the first entry ID. */
        if ((n = rdbSaveLen(rdb, s->first_id.ms)) == -1) return -1;
        nwritten += n;
        if ((n = rdbSaveLen(rdb, s->first_id.seq)) == -1) return -1;
        nwritten += n;
        /* Save the maximal tombstone ID. */
        if ((n = rdbSaveLen(rdb, s->max_deleted_entry_id.ms)) == -1) return -1;
        nwritten += n;
        if ((n = rdbSaveLen(rdb, s->max_deleted_entry_id.seq)) == -1) return -1;
        nwritten += n;
        /* Save the offset. */
        if ((n = rdbSaveLen(rdb, s->entries_added)) == -1) return -1;
        nwritten += n;

        /* The consumer groups and their clients are part of the stream
         * type, so serialize every consumer group. */

        /* Save the number of groups. */
        size_t num_cgroups = s->cgroups ? raxSize(s->cgroups) : 0;
        if ((n = rdbSaveLen(rdb, num_cgroups)) == -1) return -1;
        nwritten += n;

        if (num_cgroups) {
            /* Serialize each consumer group. */
            raxStart(&ri, s->cgroups);
            raxSeek(&ri, "^", NULL, 0);
            while (raxNext(&ri)) {
                streamCG *cg = ri.data;

                /* Save the group name. */
                if ((n = rdbSaveRawString(rdb, ri.key, ri.key_len)) == -1) {
                    raxStop(&ri);
                    return -1;
                }
                nwritten += n;

                /* Last ID. */
                if ((n = rdbSaveLen(rdb, cg->last_id.ms)) == -1) {
                    raxStop(&ri);
                    return -1;
                }
                nwritten += n;
                if ((n = rdbSaveLen(rdb, cg->last_id.seq)) == -1) {
                    raxStop(&ri);
                    return -1;
                }
                nwritten += n;

                /* Save the group's logical reads counter. */
                if ((n = rdbSaveLen(rdb, cg->entries_read)) == -1) {
                    raxStop(&ri);
                    return -1;
                }
                nwritten += n;

                /* Save the global PEL. */
                if ((n = rdbSaveStreamPEL(rdb, cg->pel, 1)) == -1) {
                    raxStop(&ri);
                    return -1;
                }
                nwritten += n;

                /* Save the consumers of this group. */
                if ((n = rdbSaveStreamConsumers(rdb, cg)) == -1) {
                    raxStop(&ri);
                    return -1;
                }
                nwritten += n;
            }
            raxStop(&ri);
        }
    } else if (objectGetType(o) == OBJ_PATH_HASH) {
        pathHashObject *path_hash = objectGetVal(o);
        if ((n = rdbSaveLen(rdb, raxSize(path_hash->index))) == -1) return -1;
        nwritten += n;

        raxIterator paths;
        raxStart(&paths, path_hash->index);
        raxSeek(&paths, "^", NULL, 0);
        while (raxNext(&paths)) {
            robj *payload = paths.data;
            if ((n = rdbSaveRawString(rdb, paths.key, paths.key_len)) == -1) {
                raxStop(&paths);
                return -1;
            }
            nwritten += n;
            if ((n = rdbSaveLen(rdb, hashTypeLength(payload))) == -1) {
                raxStop(&paths);
                return -1;
            }
            nwritten += n;

            hashTypeIterator fields;
            hashTypeInitIterator(payload, &fields);
            while (hashTypeNext(&fields) != C_ERR) {
                sds field = hashTypeCurrentObjectNewSds(&fields, OBJ_HASH_FIELD);
                sds value = hashTypeCurrentObjectNewSds(&fields, OBJ_HASH_VALUE);
                ssize_t field_bytes = rdbSaveRawString(rdb, (unsigned char *)field, sdslen(field));
                if (field_bytes == -1) {
                    sdsfree(field);
                    sdsfree(value);
                    hashTypeResetIterator(&fields);
                    raxStop(&paths);
                    return -1;
                }
                ssize_t value_bytes = rdbSaveRawString(rdb, (unsigned char *)value, sdslen(value));
                sdsfree(field);
                sdsfree(value);
                if (value_bytes == -1) {
                    hashTypeResetIterator(&fields);
                    raxStop(&paths);
                    return -1;
                }
                nwritten += field_bytes + value_bytes;
            }
            hashTypeResetIterator(&fields);
        }
        raxStop(&paths);
    } else if (objectGetType(o) == OBJ_MODULE) {
        /* Save a module-specific value. */
        ValkeyModuleIO io;
        moduleValue *mv = objectGetVal(o);
        moduleType *mt = mv->type;

        /* Write the "module" identifier as prefix, so that we'll be able
         * to call the right module during loading. */
        int retval = rdbSaveLen(rdb, mt->id);
        if (retval == -1) return -1;
        moduleInitIOContext(&io, mt, rdb, key, dbid);
        io.bytes += retval;

        /* Then write the module-specific representation + EOF marker. */
        mt->rdb_save(&io, mv->value);
        retval = rdbSaveLen(rdb, RDB_MODULE_OPCODE_EOF);
        if (retval == -1)
            io.error = 1;
        else
            io.bytes += retval;

        if (io.ctx) {
            moduleFreeContext(io.ctx);
            zfree(io.ctx);
        }
        return io.error ? -1 : (ssize_t)io.bytes;
    } else {
        serverPanic("Unknown object type");
    }
    return nwritten;
}

/* Return the length the object will have on disk if saved with
 * the rdbSaveObject() function. Currently we use a trick to get
 * this length with very little changes to the code. In the future
 * we could switch to a faster solution. */
size_t rdbSavedObjectLen(robj *o, robj *key, int dbid) {
    int rdbtype = rdbGetObjectType(o, RDB_VERSION);
    serverAssert(rdbtype != -1);
    ssize_t len = rdbSaveObject(NULL, o, key, dbid, rdbtype);
    serverAssertWithInfo(NULL, o, len != -1);
    return len;
}

/* Save a key-value pair, with expire time, type, key, value.
 * On error -1 is returned.
 * On success if the key was actually saved 1 is returned. */
int rdbSaveKeyValuePair(rio *rdb, robj *key, robj *val, long long expiretime, int dbid, int rdbver) {
    int savelru = server.maxmemory_policy & MAXMEMORY_FLAG_LRU;
    int savelfu = server.maxmemory_policy & MAXMEMORY_FLAG_LFU;

    /* Save the expire time */
    if (expiretime != -1) {
        if (rdbSaveType(rdb, RDB_OPCODE_EXPIRETIME_MS) == -1) return -1;
        if (rdbSaveMillisecondTime(rdb, expiretime) == -1) return -1;
    }

    /* Save the LRU info. */
    if (savelru) {
        uint64_t idletime = objectGetLRUIdleSecs(val);
        if (rdbSaveType(rdb, RDB_OPCODE_IDLE) == -1) return -1;
        if (rdbSaveLen(rdb, idletime) == -1) return -1;
    }

    /* Save the LFU info. */
    if (savelfu) {
        /* Read without maintaining the LFU value.  A forkless save runs this on
         * a background thread, and for a forked save, modification would create
         * additional CoW pressure. */
        uint8_t freq = objectGetLFUFrequencyReadOnly(val);
        /* We can encode this in exactly two bytes: the opcode and an 8
         * bit counter, since the frequency is logarithmic with a 0-255 range.
         * Note that we do not store the halving time because to reset it
         * a single time when loading does not affect the frequency much. */
        if (rdbSaveType(rdb, RDB_OPCODE_FREQ) == -1) return -1;
        if (rdbWriteRaw(rdb, &freq, 1) == -1) return -1;
    }

    /* Save type, key, value */
    int rdbtype = rdbGetObjectType(val, rdbver);
    if (rdbtype == -1) {
        if (server.hide_user_data_from_log) {
            serverLog(LL_WARNING, "Can't store key (db %d) in RDB version %d", dbid, rdbver);
        } else {
            serverLog(LL_WARNING, "Can't store key '%s' (db %d) in RDB version %d",
                      (char *)objectGetVal(key), dbid, rdbver);
        }
        return -1;
    }
    if (rdbSaveType(rdb, rdbtype) == -1) return -1;
    if (rdbSaveStringObject(rdb, key) == -1) return -1;
    if (rdbSaveObject(rdb, val, key, dbid, rdbtype) == -1) return -1;

    /* Delay return if required (for testing) */
    if (server.rdb_key_save_delay) debugDelay(server.rdb_key_save_delay);

    return 1;
}

/* Save an AUX field. */
ssize_t rdbSaveAuxField(rio *rdb, void *key, size_t keylen, void *val, size_t vallen) {
    ssize_t ret, len = 0;
    if ((ret = rdbSaveType(rdb, RDB_OPCODE_AUX)) == -1) return -1;
    len += ret;
    if ((ret = rdbSaveRawString(rdb, key, keylen)) == -1) return -1;
    len += ret;
    if ((ret = rdbSaveRawString(rdb, val, vallen)) == -1) return -1;
    len += ret;
    return len;
}

/* Wrapper for rdbSaveAuxField() used when key/val length can be obtained
 * with strlen(). */
ssize_t rdbSaveAuxFieldStrStr(rio *rdb, char *key, char *val) {
    return rdbSaveAuxField(rdb, key, strlen(key), val, strlen(val));
}

/* Wrapper for strlen(key) + integer type (up to long long range). */
ssize_t rdbSaveAuxFieldStrInt(rio *rdb, char *key, long long val) {
    char buf[LONG_STR_SIZE];
    int vlen = ll2string(buf, sizeof(buf), val);
    return rdbSaveAuxField(rdb, key, strlen(key), buf, vlen);
}

/* Save the replication AUX fields (stream db, replication ID and offset). */
int rdbSaveInfoReplAuxFields(rio *rdb, rdbSaveInfo *rsi) {
    serverAssert(rsi != NULL);
    if (rdbSaveAuxFieldStrInt(rdb, "repl-stream-db", rsi->repl_stream_db) == -1) return -1;
    if (rdbSaveAuxFieldStrStr(rdb, "repl-id", server.replid) == -1) return -1;
    if (rdbSaveAuxFieldStrInt(rdb, "repl-offset", server.primary_repl_offset) == -1) return -1;
    return 1;
}

/* Save a few default AUX fields with information about the RDB generated. */
int rdbSaveInfoAuxFields(rio *rdb, int rdbflags, rdbSaveInfo *rsi) {
    int redis_bits = (sizeof(void *) == 8) ? 64 : 32;
    int aof_base = (rdbflags & RDBFLAGS_AOF_PREAMBLE) != 0;

    /* Add a few fields about the state when the RDB was created. */
    if (rdbSaveAuxFieldStrStr(rdb, "valkey-ver", VALKEY_VERSION) == -1) return -1;
    if (rdbSaveAuxFieldStrInt(rdb, "redis-bits", redis_bits) == -1) return -1;
    if (rdbSaveAuxFieldStrInt(rdb, "ctime", time(NULL)) == -1) return -1;
    if (rdbSaveAuxFieldStrInt(rdb, "used-mem", zmalloc_used_memory()) == -1) return -1;

    /* Handle saving options that generate aux fields. */
    if (rsi && rdbSaveInfoReplAuxFields(rdb, rsi) == -1) return -1;
    if (rdbSaveAuxFieldStrInt(rdb, "aof-base", aof_base) == -1) return -1;

    /* Handle additional dynamic aux fields */
    if (rdbAuxFields != NULL) {
        dictIterator di;
        dictInitIterator(&di, rdbAuxFields);
        dictEntry *de;
        while ((de = dictNext(&di)) != NULL) {
            rdbAuxFieldCodec *codec = (rdbAuxFieldCodec *)dictGetVal(de);
            sds s = codec->encoder(rdbflags);
            if (s == NULL) continue;
            if (rdbSaveAuxFieldStrStr(rdb, dictGetKey(de), s) == -1) {
                sdsfree(s);
                return -1;
            }
            sdsfree(s);
        }
    }

    return 1;
}

ssize_t rdbSaveSingleModuleAux(rio *rdb, int when, moduleType *mt) {
    /* Save a module-specific aux value. */
    ValkeyModuleIO io;
    int retval = 0;
    moduleInitIOContext(&io, mt, rdb, NULL, -1);

    /* We save the AUX field header in a temporary buffer so we can support aux_save2 API.
     * If aux_save2 is used the buffer will be flushed at the first time the module will perform
     * a write operation to the RDB and will be ignored is case there was no writes. */
    rio aux_save_headers_rio;
    rioInitWithBuffer(&aux_save_headers_rio, sdsempty());

    if (rdbSaveType(&aux_save_headers_rio, RDB_OPCODE_MODULE_AUX) == -1) goto error;

    /* Write the "module" identifier as prefix, so that we'll be able
     * to call the right module during loading. */
    if (rdbSaveLen(&aux_save_headers_rio, mt->id) == -1) goto error;

    /* write the 'when' so that we can provide it on loading. add a UINT opcode
     * for backwards compatibility, everything after the MT needs to be prefixed
     * by an opcode. */
    if (rdbSaveLen(&aux_save_headers_rio, RDB_MODULE_OPCODE_UINT) == -1) goto error;
    if (rdbSaveLen(&aux_save_headers_rio, when) == -1) goto error;

    /* Then write the module-specific representation + EOF marker. */
    if (mt->aux_save2) {
        io.pre_flush_buffer = aux_save_headers_rio.io.buffer.ptr;
        mt->aux_save2(&io, when);
        if (io.pre_flush_buffer) {
            /* aux_save did not save any data to the RDB.
             * We will avoid saving any data related to this aux type
             * to allow loading this RDB if the module is not present. */
            sdsfree(io.pre_flush_buffer);
            io.pre_flush_buffer = NULL;
            if (io.ctx) {
                moduleFreeContext(io.ctx);
                zfree(io.ctx);
            }
            return 0;
        }
    } else {
        /* Write headers now, aux_save does not do lazy saving of the headers. */
        retval = rdbWriteRaw(rdb, aux_save_headers_rio.io.buffer.ptr, sdslen(aux_save_headers_rio.io.buffer.ptr));
        if (retval == -1) goto error;
        io.bytes += retval;
        sdsfree(aux_save_headers_rio.io.buffer.ptr);
        mt->aux_save(&io, when);
    }
    retval = rdbSaveLen(rdb, RDB_MODULE_OPCODE_EOF);
    serverAssert(!io.pre_flush_buffer);
    if (retval == -1)
        io.error = 1;
    else
        io.bytes += retval;

    if (io.ctx) {
        moduleFreeContext(io.ctx);
        zfree(io.ctx);
    }
    if (io.error) return -1;
    return io.bytes;
error:
    sdsfree(aux_save_headers_rio.io.buffer.ptr);
    return -1;
}

ssize_t rdbSaveFunctions(rio *rdb) {
    dict *functions = functionsLibGet();
    dictIterator *iter = dictGetIterator(functions);
    dictEntry *entry = NULL;
    ssize_t written = 0;
    ssize_t ret;
    while ((entry = dictNext(iter))) {
        if ((ret = rdbSaveType(rdb, RDB_OPCODE_FUNCTION2)) < 0) goto werr;
        written += ret;
        functionLibInfo *li = dictGetVal(entry);
        if ((ret = rdbSaveRawString(rdb, (unsigned char *)li->code, sdslen(li->code))) < 0) goto werr;
        written += ret;
    }
    dictReleaseIterator(iter);
    return written;

werr:
    dictReleaseIterator(iter);
    return -1;
}

ssize_t rdbSaveDb(rio *rdb, int dbid, int rdbflags, int rdbver, long *key_counter) {
    ssize_t written = 0;
    ssize_t res;
    kvstoreIterator *kvs_it = NULL;
    static long long info_updated_time = 0;
    char *pname = (rdbflags & RDBFLAGS_AOF_PREAMBLE) ? "AOF rewrite" : "RDB";

    serverDb *db = server.db[dbid];
    if (db == NULL) return 0;
    unsigned long long int db_size = kvstoreSize(db->keys) + kvstoreImportingSize(db->keys);
    if (db_size == 0) return 0;

    /* Write the SELECT DB opcode */
    if ((res = rdbSaveType(rdb, RDB_OPCODE_SELECTDB)) < 0) goto werr;
    written += res;
    if ((res = rdbSaveLen(rdb, dbid)) < 0) goto werr;
    written += res;

    /* Write the RESIZE DB opcode and slot-info hints. */
    if ((res = rdbSaveDbSizeHints(rdb, db, 1)) < 0) goto werr;
    written += res;

    kvs_it = kvstoreIteratorInit(db->keys, HASHTABLE_ITER_SAFE | HASHTABLE_ITER_PREFETCH_VALUES | HASHTABLE_ITER_INCLUDE_IMPORTING);
    /* Iterate this DB writing every entry */
    void *next;
    while (kvstoreIteratorNext(kvs_it, &next)) {
        robj *o = next;
        sds keystr = objectGetKey(o);
        robj key;
        long long expire;
        size_t rdb_bytes_before_key = rdb->processed_bytes;

        initStaticStringObject(key, keystr);
        expire = objectGetExpire(o);
        if ((res = rdbSaveKeyValuePair(rdb, &key, o, expire, dbid, rdbver)) < 0) goto werr;
        written += res;

        /* In fork child process, we can try to release memory back to the
         * OS and possibly avoid or decrease COW. We give the dismiss
         * mechanism a hint about an estimated size of the object we stored. */
        size_t dump_size = rdb->processed_bytes - rdb_bytes_before_key;
        if (server.in_fork_child) dismissObject(o, dump_size);

        /* Update child info every 1 second (approximately).
         * in order to avoid calling mstime() on each iteration, we will
         * check the diff every 1024 keys */
        if (((*key_counter)++ & 1023) == 0) {
            long long now = mstime();
            if (now - info_updated_time >= 1000) {
                sendChildInfo(CHILD_INFO_TYPE_CURRENT_INFO, *key_counter, pname);
                info_updated_time = now;
            }
        }
    }
    kvstoreIteratorRelease(kvs_it);
    return written;

werr:
    if (kvs_it) kvstoreIteratorRelease(kvs_it);
    return -1;
}

/* Produces a dump of the database in RDB format sending it to the specified
 * I/O channel. On success C_OK is returned; otherwise, C_ERR
 * is returned and part of the output, or all the output, can be
 * missing because of I/O errors.
 *
 * When the function returns C_ERR and if 'error' is not NULL, the
 * integer pointed by 'error' is set to the value of errno just after the I/O
 * error. */
static int rdbSaveRioInternal(int req, int rdbver, rio *rdb, int *error, int rdbflags, rdbSaveInfo *rsi) {
    long key_counter = 0;

    if (rdbWriteHeader(rdb, req, rdbver, rdbflags, rsi) == C_ERR) goto werr;

    /* save all databases, skip this if we're in functions-only mode */
    if (!(req & REPLICA_REQ_RDB_EXCLUDE_DATA)) {
        /* RDB slot import info is encoded in a required opcode since exposing
         * importing slots is a consistency problem. */
        if (clusterRDBSaveSlotImports(rdb, rdbver) == C_ERR) goto werr;
        serverDb *db;
        forEachCreatedDb(db) {
            if (rdbSaveDb(rdb, db->id, rdbflags, rdbver, &key_counter) == -1) goto werr;
        }
    }

    if (rdbWriteFooter(rdb, req) == C_ERR) goto werr;
    return C_OK;

werr:
    if (error) *error = errno;
    return C_ERR;
}

static int rdbCompressionInit(rio *rdb, streamWriter *writer, compressionAlgo algo, bool codec_checksum);
static void rdbCompressionFree(rio *rdb, streamWriter *writer);

/* This helper function is only used for diskless replication. It wraps
 * rdbSaveRio() with a prefix and suffix around the generated RDB dump. The
 * prefix is:
 *
 * $EOF:<40 bytes unguessable hex string>\r\n
 *
 * While the suffix is the 40 bytes hex string we announced in the prefix.
 * This way processes receiving the payload can understand when it ends
 * without doing any processing of the content. */

/* Generate a fresh diskless-replication EOF mark into eofmark (which must be
 * RDB_EOF_MARK_SIZE bytes) and write the "$EOF:<mark>\r\n" prefix that precedes
 * the RDB payload. The caller keeps eofmark to pass to rdbWriteEofMarkEnd. */
int rdbWriteEofMarkStart(rio *rdb, char *eofmark) {
    getRandomHexChars(eofmark, RDB_EOF_MARK_SIZE);
    if (rioWrite(rdb, "$EOF:", 5) == 0) return C_ERR;
    if (rioWrite(rdb, eofmark, RDB_EOF_MARK_SIZE) == 0) return C_ERR;
    if (rioWrite(rdb, "\r\n", 2) == 0) return C_ERR;
    return C_OK;
}

/* Write the diskless-replication EOF-mark that follows the RDB payload; it
 * repeats the mark announced by rdbWriteEofMarkStart. */
int rdbWriteEofMarkEnd(rio *rdb, const char *eofmark) {
    if (rioWrite(rdb, eofmark, RDB_EOF_MARK_SIZE) == 0) return C_ERR;
    return C_OK;
}

static int rdbSaveRioWithEOFMark(int req, int rdbver, rio *rdb, int *error, rdbSaveInfo *rsi, compressionAlgo compression_algo) {
    char eofmark[RDB_EOF_MARK_SIZE];

    startSaving(RDBFLAGS_REPLICATION);
    if (error) *error = 0;
    if (rdbWriteEofMarkStart(rdb, eofmark) == C_ERR) goto werr;

    /* Compress only the RDB body; the $EOF prefix/suffix stay plaintext. */
    if (rdbSaveRio(compression_algo, req, rdbver, rdb, error,
                   RDBFLAGS_REPLICATION, rsi) == C_ERR)
        goto werr;

    if (rdbWriteEofMarkEnd(rdb, eofmark) == C_ERR) goto werr;
    stopSaving(1);
    return C_OK;

werr: /* Write error. */
    /* Set 'error' only if not already set by rdbSaveRio(). */
    if (error && *error == 0) *error = errno;
    stopSaving(0);
    return C_ERR;
}

static int rdbCompressionWrite(void *ctx, const uint8_t *data, size_t len) {
    return rioWriteRaw((rio *)ctx, data, len) ? C_OK : C_ERR;
}

static int rdbCompressionInit(rio *rdb,
                              streamWriter *writer,
                              compressionAlgo algo,
                              bool codec_checksum) {
    if (streamWriterInit(writer, algo, codec_checksum, rdbCompressionWrite, rdb) == C_ERR) return C_ERR;
    rioAttachStreamWriter(rdb, writer);
    return C_OK;
}

static void rdbCompressionFree(rio *rdb, streamWriter *writer) {
    rioDetachStreamWriter(rdb);
    streamWriterFree(writer);
}

/* Save logical RDB bytes, applying whole-stream compression when requested.
 * ALGO_NONE and ALGO_LZF write a plain RDB; per-string LZF remains controlled
 * by rdbcompression in rdbSaveRawString() and is disabled while a stream writer
 * is attached.
 *
 * With streaming compression, rdbSaveRioInternal() writes logical bytes
 * through the attached streamWriter, which emits encoded bytes directly to the
 * rio backend:
 *
 *   rdbSaveRioInternal -> streamWriter -> rioWriteRaw -> rio backend
 *
 * rioWriteRaw() bypasses the attached writer so its output is not compressed
 * recursively. The CRC64 trailer is zero whenever the stream is compressed or
 * rdbchecksum is disabled; the codec checksum is written only when rdbchecksum
 * is enabled. */
int rdbSaveRio(compressionAlgo compression_algo, int req, int rdbver, rio *rdb, int *error, int rdbflags, rdbSaveInfo *rsi) {
    streamWriter compression_writer;
    bool use_streaming_compression = compression_algo != ALGO_NONE && compression_algo != ALGO_LZF;

    /* AOF integrity check relies on the RDB preamble checksum even if rdbchecksum is disabled. */
    int checksum_enabled = server.rdb_checksum || (server.aof_integrity_check && (rdbflags & RDBFLAGS_AOF_PREAMBLE));
    if (use_streaming_compression) {
        if (rdbCompressionInit(rdb, &compression_writer, compression_algo, checksum_enabled) == C_ERR) {
            if (error) *error = EIO;
            return C_ERR;
        }
    }

    if (use_streaming_compression || !checksum_enabled) {
        rdb->flags |= RIO_FLAG_SKIP_RDB_CHECKSUM;
        rdb->update_cksum = NULL;
        rdb->cksum = 0;
    }

    int retval = rdbSaveRioInternal(req, rdbver, rdb, error, rdbflags, rsi);
    if (retval == C_OK && use_streaming_compression && streamWriterFinish(&compression_writer) == C_ERR) {
        rdb->flags |= RIO_FLAG_WRITE_ERROR;
        if (error) *error = EIO;
        retval = C_ERR;
    }

    if (use_streaming_compression) rdbCompressionFree(rdb, &compression_writer);
    return retval;
}

static int rdbSaveInternal(int req, const char *filename, rdbSaveInfo *rsi, int rdbflags) {
    char cwd[MAXPATHLEN]; /* Current working dir path for error messages. */
    rio rdb;
    int error = 0;
    int saved_errno;
    char *err_op; /* For a detailed log */
    compressionAlgo compression_algo = rdbCompressionAlgorithm(server.rdb_compression);
    /* Replication full sync uses the codec selected before the child was forked. */
    if (rdbflags & RDBFLAGS_REPLICATION) {
        compression_algo = server.rdb_child_sync_algo;
    }

    FILE *fp = fopen(filename, "w");
    if (!fp) {
        saved_errno = errno;
        char *str_err = strerror(errno);
        char *cwdp = getcwd(cwd, MAXPATHLEN);
        serverLog(LL_WARNING,
                  "Failed opening the temp RDB file %s (in server root dir %s) "
                  "for saving: %s",
                  filename, cwdp ? cwdp : "unknown", str_err);
        errno = saved_errno;
        return C_ERR;
    }

    rioInitWithFile(&rdb, fp);
    rioSetFileBuffer(&rdb, RIO_FILE_BUFFER_SIZE);

    if (server.rdb_save_incremental_fsync) {
        rioSetAutoSync(&rdb, REDIS_AUTOSYNC_BYTES);
        if (!(rdbflags & RDBFLAGS_KEEP_CACHE)) rioSetReclaimCache(&rdb, 1);
    }

    if (rdbSaveRio(compression_algo, req, RDB_VERSION, &rdb, &error, rdbflags, rsi) == C_ERR) {
        errno = error;
        err_op = "rdbSaveRio";
        goto werr;
    }

    if (!rioReleaseFileBuffer(&rdb)) {
        err_op = "fwrite";
        goto werr;
    }
    /* Make sure data will not remain on the OS's output buffers */
    if (fflush(fp)) {
        err_op = "fflush";
        goto werr;
    }
    if (fsync(fileno(fp))) {
        err_op = "fsync";
        goto werr;
    }
    if (!(rdbflags & RDBFLAGS_KEEP_CACHE) && reclaimFilePageCache(fileno(fp), 0, 0) == -1) {
        serverLog(LL_NOTICE, "Unable to reclaim cache after saving RDB: %s", strerror(errno));
    }
    if (fclose(fp)) {
        fp = NULL;
        err_op = "fclose";
        goto werr;
    }

    return C_OK;

werr:
    saved_errno = errno;
    serverLog(LL_WARNING, "Write error while saving DB to the disk(%s): %s", err_op, strerror(errno));
    rioReleaseFileBuffer(&rdb);
    if (fp) fclose(fp);
    unlink(filename);
    errno = saved_errno;
    return C_ERR;
}

/* Save DB to the file. Similar to rdbSave() but this function won't use a
 * temporary file and won't update the metrics. */
int rdbSaveToFile(const char *filename) {
    startSaving(RDBFLAGS_NONE);

    if (rdbSaveInternal(REPLICA_REQ_NONE, filename, NULL, RDBFLAGS_NONE) != C_OK) {
        int saved_errno = errno;
        stopSaving(0);
        errno = saved_errno;
        return C_ERR;
    }

    stopSaving(1);
    return C_OK;
}

/* Save the DB on disk. Return C_ERR on error, C_OK on success. */
int rdbSave(int req, char *filename, rdbSaveInfo *rsi, int rdbflags) {
    char tmpfile[256];
    char cwd[MAXPATHLEN]; /* Current working dir path for error messages. */

    startSaving(rdbflags);
    snprintf(tmpfile, 256, "temp-%d.rdb", (int)getpid());

    if (rdbSaveInternal(req, tmpfile, rsi, rdbflags) != C_OK) {
        stopSaving(0);
        return C_ERR;
    }

    /* Use RENAME to make sure the DB file is changed atomically only
     * if the generate DB file is ok. */
    if (rename(tmpfile, filename) == -1) {
        char *str_err = strerror(errno);
        char *cwdp = getcwd(cwd, MAXPATHLEN);
        serverLog(LL_WARNING,
                  "Error moving temp DB file %s on the final "
                  "destination %s (in server root dir %s): %s",
                  tmpfile, filename, cwdp ? cwdp : "unknown", str_err);
        unlink(tmpfile);
        stopSaving(0);
        return C_ERR;
    }
    if (fsyncFileDir(filename) != 0) {
        serverLog(LL_WARNING, "Failed to fsync directory while saving DB: %s", strerror(errno));
        stopSaving(0);
        return C_ERR;
    }

    serverLog(LL_NOTICE, "DB saved on disk");
    server.dirty = 0;
    server.lastsave = time(NULL);
    server.lastbgsave_status = C_OK;
    stopSaving(1);
    return C_OK;
}

int isForkBgsaveInProgress(void) {
    return server.child_type == CHILD_TYPE_RDB;
}

int isSaveInProgress(void) {
    return isForkBgsaveInProgress() || isForklessSaveInProgress();
}

/* Choose the background save method. Returns forkless when it is configured and
 * forklessSaveFallbackReason() finds nothing that prevents it. Otherwise falls
 * back to a fork-based save and logs and counts why, so the fallback is not
 * silent. */
int resolveBgsaveType(void) {
    if (server.forkless_policy != FORKLESS_POLICY_PREFER_FORKLESS) return RDB_BGSAVE_TYPE_FORK;

    /* forkless-policy can only be set to prefer-forkless when the infrastructure
     * is enabled (enforced by config validation), so it must be enabled here. */
    serverAssert(server.forkless_infrastructure_enabled);

    switch (forklessSaveFallbackReason()) {
    case FORKLESS_FALLBACK_MODULE:
        server.stat_forkless_fallbacks_module++;
        serverLog(LL_WARNING, "Falling back to fork-based save: forkless is configured but a loaded "
                              "module has not declared VALKEYMODULE_OPTIONS_HANDLE_FORKLESS");
        return RDB_BGSAVE_TYPE_FORK;
    case FORKLESS_FALLBACK_SLOT_IMPORT:
        server.stat_forkless_fallbacks_slot_import++;
        serverLog(LL_NOTICE, "Falling back to fork-based save: a slot import is in progress");
        return RDB_BGSAVE_TYPE_FORK;
    default:
        return RDB_BGSAVE_TYPE_FORKLESS;
    }
}

/* Start a background save, choosing fork or forkless based on bgsave_type. */
int rdbStartBgsave(int bgsave_type) {
    if (bgsave_type == RDB_BGSAVE_TYPE_FORKLESS) {
        return forklessSaveToDisk(server.rdb_filename);
    } else {
        rdbSaveInfo rsi, *rsiptr;
        rsiptr = rdbPopulateSaveInfo(&rsi);
        return rdbSaveBackground(REPLICA_REQ_NONE, server.rdb_filename, rsiptr, RDBFLAGS_NONE);
    }
}

int rdbSaveBackground(int req, char *filename, rdbSaveInfo *rsi, int rdbflags) {
    pid_t childpid;

    if (hasActiveChildProcess()) return C_ERR;
    server.stat_rdb_saves++;

    if ((childpid = serverFork(CHILD_TYPE_RDB)) == 0) {
        int retval;

        /* Child */
        if (strstr(server.exec_argv[0], "redis-server") != NULL) {
            serverSetProcTitle("redis-rdb-bgsave");
        } else {
            serverSetProcTitle("valkey-rdb-bgsave");
        }
        serverSetCpuAffinity(server.bgsave_cpulist);
        retval = rdbSave(req, filename, rsi, rdbflags);
        if (retval == C_OK) {
            sendChildCowInfo(CHILD_INFO_TYPE_RDB_COW_SIZE, "RDB");
        }
        exitFromChild((retval == C_OK) ? 0 : 1);
    } else {
        /* Parent */
        if (childpid == -1) {
            server.rdb_child_sync_algo = ALGO_NONE; /* Roll back the caller's sync-algo assignment. */
            server.lastbgsave_status = C_ERR;
            server.lastbgsave_try = time(NULL);
            serverLog(LL_WARNING, "Can't save in background: fork: %s", strerror(errno));
            return C_ERR;
        }
        serverLog(LL_NOTICE, "Background saving started by pid %ld", (long)childpid);
        rdbRecordStartMetrics(RDB_BGSAVE_TYPE_FORK, RDB_WRITE_TARGET_DISK);
        return C_OK;
    }
    return C_OK; /* unreached */
}

/* Note that we may call this function in signal handle 'sigShutdownHandler',
 * so we need guarantee all functions we call are async-signal-safe.
 * If we call this function from signal handle, we won't call bg_unlink that
 * is not async-signal-safe. */
void rdbRemoveTempFile(pid_t childpid, int from_signal) {
    char tmpfile[256];
    char pid[32];

    /* Generate temp rdb file name using async-signal safe functions. */
    ll2string(pid, sizeof(pid), childpid);
    valkey_strlcpy(tmpfile, "temp-", sizeof(tmpfile));
    valkey_strlcat(tmpfile, pid, sizeof(tmpfile));
    valkey_strlcat(tmpfile, ".rdb", sizeof(tmpfile));

    if (from_signal) {
        /* bg_unlink is not async-signal-safe, but in this case we don't really
         * need to close the fd, it'll be released when the process exists. */
        int fd = open(tmpfile, O_RDONLY | O_NONBLOCK);
        UNUSED(fd);
        unlink(tmpfile);
    } else {
        bg_unlink(tmpfile);
    }
}

/* Read an unencoded integer, including the full uint64_t range used by stream IDs. */
static int rdbLoadRedisStreamIdmpLen(rio *rdb, uint64_t *value) {
    int encoded;
    if (rdbLoadLenByRef(rdb, &encoded, value) == -1) {
        rdbReportReadError("Redis stream IDMP metadata loading failed");
        return C_ERR;
    }
    /* Redis writes these lengths unencoded. An encoded marker is a complete but
     * malformed value -- corruption, not a short read -- so a diskless replica
     * rejects it instead of retrying the same bad snapshot. */
    if (encoded) {
        rdbReportCorruptRDB("Invalid Redis stream IDMP metadata");
        return C_ERR;
    }
    return C_OK;
}

/* Warn that a Redis stream's IDMP state was discarded on import. */
void rdbLogDiscardedRedisStreamIdmp(sds key) {
    if (server.hide_user_data_from_log) {
        serverLog(LL_WARNING,
                  "Discarding Redis stream IDMP state: Valkey does not support "
                  "idempotent message producers");
    } else {
        serverLog(LL_WARNING,
                  "Discarding Redis stream IDMP state for key '%s': Valkey does not "
                  "support idempotent message producers",
                  key);
    }
}

/* Redis stream type 27 keeps a per-group "NACK zone" of pending entries that
 * were returned to the group with no consumer owner. Valkey has no unowned
 * pending state (every PEL entry belongs to a consumer), so on import these
 * entries are assigned to a placeholder consumer, RDB_REDIS_NACK_ZONE_CONSUMER
 * (with a numeric suffix if a loaded consumer already has that name).
 * They stay pending, with their delivery count and time, and can be taken over
 * with XCLAIM or XAUTOCLAIM. Dropping them instead would acknowledge messages a
 * consumer had returned for redelivery. Report how many entries were reassigned. */
void rdbLogReassignedRedisStreamNackZone(sds key, unsigned long long entries) {
    if (server.hide_user_data_from_log) {
        serverLog(LL_WARNING,
                  "Assigned %llu unowned pending entries from a Redis stream to placeholder "
                  "consumer '" RDB_REDIS_NACK_ZONE_CONSUMER "' (numbered if the name is "
                  "taken): Valkey does not track pending entries without a consumer owner",
                  entries);
    } else {
        serverLog(LL_WARNING,
                  "Assigned %llu unowned pending entries from Redis stream key '%s' to "
                  "placeholder consumer '" RDB_REDIS_NACK_ZONE_CONSUMER "' (numbered if "
                  "the name is taken): Valkey does not track pending entries without a "
                  "consumer owner",
                  entries, key);
    }
}

/* Load and discard one IDMP string (a producer ID or an IID). A NULL result is
 * reported as a read error, exactly like every other string load in the stream
 * branch; this also covers an allocation failure, which must not reach the
 * corruption path (that path exits the process during a socket load). */
static int rdbLoadRedisStreamIdmpString(rio *rdb) {
    sds value = rdbGenericLoadStringObject(rdb, RDB_LOAD_SDS, NULL);
    if (value == NULL) {
        rdbReportReadError("Redis stream IDMP metadata loading failed");
        return C_ERR;
    }
    sdsfree(value);
    return C_OK;
}

/* Redis stream type 26 appends IDMP configuration, producer/IID mappings and
 * two counters to the type 21 payload. Valkey has no IDMP implementation.
 * Consume the trailer and report whether any state is discarded. No allocation
 * is based on the untrusted producer or entry counts. */
static int rdbLoadRedisStreamIdmp(rio *rdb, bool *discarded) {
    uint64_t duration, max_entries, producers, added, duplicates;
    *discarded = false;
    if (rdbLoadRedisStreamIdmpLen(rdb, &duration) != C_OK ||
        rdbLoadRedisStreamIdmpLen(rdb, &max_entries) != C_OK ||
        rdbLoadRedisStreamIdmpLen(rdb, &producers) != C_OK)
        return C_ERR;
    /* Redis 8.6's wire-format limits for IDMP duration and maximum entries. An
     * out-of-range value is corruption, not a short read. */
    if (duration < 1 || duration > 86400 || max_entries < 1 || max_entries > 10000) {
        rdbReportCorruptRDB("Invalid Redis stream IDMP metadata");
        return C_ERR;
    }

    bool has_discarded_state = producers != 0 || duration != 100 || max_entries != 100;
    while (producers--) {
        if (rdbLoadRedisStreamIdmpString(rdb) != C_OK) return C_ERR;

        uint64_t entries;
        if (rdbLoadRedisStreamIdmpLen(rdb, &entries) != C_OK) return C_ERR;
        while (entries--) {
            if (rdbLoadRedisStreamIdmpString(rdb) != C_OK) return C_ERR;

            uint64_t ms, seq;
            if (rdbLoadRedisStreamIdmpLen(rdb, &ms) != C_OK ||
                rdbLoadRedisStreamIdmpLen(rdb, &seq) != C_OK)
                return C_ERR;
        }
    }

    if (rdbLoadRedisStreamIdmpLen(rdb, &added) != C_OK ||
        rdbLoadRedisStreamIdmpLen(rdb, &duplicates) != C_OK)
        return C_ERR;
    *discarded = has_discarded_state || added || duplicates;
    return C_OK;
}

/* This function is called by rdbLoadObject() when the code is in RDB-check
 * mode and we find a module value of type 2 that can be parsed without
 * the need of the actual module. The value is parsed for errors, finally
 * a dummy Object is returned just to conform to the API. */
robj *rdbLoadCheckModuleValue(rio *rdb, char *modulename) {
    uint64_t opcode;
    while ((opcode = rdbLoadLen(rdb, NULL)) != RDB_MODULE_OPCODE_EOF) {
        if (opcode == RDB_MODULE_OPCODE_SINT || opcode == RDB_MODULE_OPCODE_UINT) {
            uint64_t len;
            if (rdbLoadLenByRef(rdb, NULL, &len) == -1) {
                rdbReportCorruptRDB("Error reading integer from module %s value", modulename);
            }
        } else if (opcode == RDB_MODULE_OPCODE_STRING) {
            robj *o = rdbGenericLoadStringObject(rdb, RDB_LOAD_NONE, NULL);
            if (o == NULL) {
                rdbReportCorruptRDB("Error reading string from module %s value", modulename);
            }
            decrRefCount(o);
        } else if (opcode == RDB_MODULE_OPCODE_FLOAT) {
            float val;
            if (rdbLoadBinaryFloatValue(rdb, &val) == -1) {
                rdbReportCorruptRDB("Error reading float from module %s value", modulename);
            }
        } else if (opcode == RDB_MODULE_OPCODE_DOUBLE) {
            double val;
            if (rdbLoadBinaryDoubleValue(rdb, &val) == -1) {
                rdbReportCorruptRDB("Error reading double from module %s value", modulename);
            }
        } else if (opcode == RDB_LENERR) {
            /* Without this, a file that ends where the next opcode should be
             * makes the loop read RDB_LENERR forever. */
            rdbReportReadError("Short read in module %s value", modulename);
            break;
        } else {
            rdbReportCorruptRDB("Unknown opcode %llu in module %s value", (unsigned long long)opcode, modulename);
            break;
        }
    }
    return createStringObject("module-dummy-value", 18);
}

/* callback for hashZiplistConvertAndValidateIntegrity.
 * Check that the ziplist doesn't have duplicate hash field names.
 * The ziplist element pointed by 'p' will be converted and stored into listpack. */
static int _ziplistPairsEntryConvertAndValidate(unsigned char *p, unsigned int head_count, void *userdata) {
    unsigned char *str;
    unsigned int slen;
    long long vll;

    struct {
        long count;
        hashtable *fields;
        unsigned char **lp;
    } *data = userdata;

    if (data->fields == NULL) {
        data->fields = hashtableCreate(&setHashtableType);
        hashtableExpand(data->fields, head_count / 2);
    }

    if (!ziplistGet(p, &str, &slen, &vll)) return 0;

    /* Even records are field names, add to hashtable and check that's not a dup */
    if (((data->count) & 1) == 0) {
        sds field = str ? sdsnewlen(str, slen) : sdsfromlonglong(vll);
        if (!hashtableAdd(data->fields, field)) {
            /* Duplicate, return an error */
            sdsfree(field);
            return 0;
        }
    }

    if (str) {
        *(data->lp) = lpAppend(*(data->lp), (unsigned char *)str, slen);
    } else {
        *(data->lp) = lpAppendInteger(*(data->lp), vll);
    }

    (data->count)++;
    return 1;
}

/* Validate the integrity of the data structure while converting it to
 * listpack and storing it at 'lp'.
 * The function is safe to call on non-validated ziplists, it returns 0
 * when encounter an integrity validation issue. */
int ziplistPairsConvertAndValidateIntegrity(unsigned char *zl, size_t size, unsigned char **lp) {
    /* Keep track of the field names to locate duplicate ones */
    struct {
        long count;
        hashtable *fields; /* Initialisation at the first callback. */
        unsigned char **lp;
    } data = {0, NULL, lp};

    int ret = ziplistValidateIntegrity(zl, size, 1, _ziplistPairsEntryConvertAndValidate, &data);

    /* make sure we have an even number of records. */
    if (data.count & 1) ret = 0;

    if (data.fields) hashtableRelease(data.fields);
    return ret;
}

/* callback for ziplistValidateIntegrity.
 * The ziplist element pointed by 'p' will be converted and stored into listpack. */
static int _ziplistEntryConvertAndValidate(unsigned char *p, unsigned int head_count, void *userdata) {
    UNUSED(head_count);
    unsigned char *str;
    unsigned int slen;
    long long vll;
    unsigned char **lp = (unsigned char **)userdata;

    if (!ziplistGet(p, &str, &slen, &vll)) return 0;

    if (str)
        *lp = lpAppend(*lp, (unsigned char *)str, slen);
    else
        *lp = lpAppendInteger(*lp, vll);

    return 1;
}

/* callback for ziplistValidateIntegrity.
 * The ziplist element pointed by 'p' will be converted and stored into quicklist. */
static int _listZiplistEntryConvertAndValidate(unsigned char *p, unsigned int head_count, void *userdata) {
    UNUSED(head_count);
    unsigned char *str;
    unsigned int slen;
    long long vll;
    char longstr[32] = {0};
    quicklist *ql = (quicklist *)userdata;

    if (!ziplistGet(p, &str, &slen, &vll)) return 0;
    if (!str) {
        /* Write the longval as a string so we can re-add it */
        slen = ll2string(longstr, sizeof(longstr), vll);
        str = (unsigned char *)longstr;
    }
    quicklistPushTail(ql, str, slen);
    return 1;
}

/* State shared between lpValidateIntegrityAndDups and its per-entry
 * callback _lpEntryValidation. */
typedef struct lpValidationData {
    int pairs;
    int allow_metadata;
    long count;
    long entries_seen;
    long long expected_volatile; /* -1: no aggregate header present. */
    long long seen_volatile;
    hashtable *fields; /* Initialisation at the first callback. */
} lpValidationData;

/* callback to check the listpack doesn't have duplicate records */
static int _lpEntryValidation(unsigned char *p, unsigned int head_count, void *userdata) {
    lpValidationData *data = userdata;

    /* Metadata (tagged) entries are only legal in hash listpacks. When allowed,
     * skip them (they're not real field/value records); otherwise reject the
     * listpack, since their presence in a set/zset payload indicates corruption.
     * A tagged entry in the leading position is the aggregate header carrying
     * the volatile-field count; every other one is a per-field expiry, tallied
     * so the caller can cross-check the header. */
    if (lpIsMetadata(p)) {
        if (!data->allow_metadata) return 0;
        if (data->entries_seen == 0)
            data->expected_volatile = lpGetMetadataValue(p);
        else
            data->seen_volatile++;
        data->entries_seen++;
        return 1;
    }
    data->entries_seen++;

    if (data->fields == NULL) {
        data->fields = hashtableCreate(&setHashtableType);
        hashtableExpand(data->fields, data->pairs ? head_count / 2 : head_count);
    }

    /* If we're checking pairs, then even records are field names. Otherwise
     * we're checking all elements. Add to hashtable and check that's not a dup */
    if (!data->pairs || ((data->count) & 1) == 0) {
        unsigned char *str;
        int64_t slen;
        unsigned char buf[LP_INTBUF_SIZE];

        str = lpGet(p, &slen, buf);
        sds field = sdsnewlen(str, slen);
        if (!hashtableAdd(data->fields, field)) {
            /* Duplicate, return an error */
            sdsfree(field);
            return 0;
        }
    }

    (data->count)++;
    return 1;
}

/* Validate the integrity of the listpack structure and check for duplicates.
 * when `pairs` is 0, all elements need to be unique (it's a set)
 * when `pairs` is 1, odd elements need to be unique (it's a key-value map)
 * `allow_metadata` must only be set for hash listpacks, which may carry tagged
 * metadata (field expiration) entries; for sets/zsets it stays 0 so that such
 * entries are treated as corruption. */
int lpValidateIntegrityAndDups(unsigned char *lp, size_t size, int pairs, int allow_metadata) {
    /* Keep track of the field names to locate duplicate ones */
    lpValidationData data = {pairs, allow_metadata, 0, 0, -1, 0, NULL};

    int ret = lpValidateIntegrity(lp, size, _lpEntryValidation, &data, allow_metadata);

    /* make sure we have an even number of records. */
    if (pairs && data.count & 1) ret = 0;

    /* Cross-check the aggregate volatile-count header against the per-field
     * expiry entries actually present: a mismatch (or per-field entries with
     * no header at all) indicates corruption. */
    if (ret && allow_metadata) {
        long long expected = (data.expected_volatile == -1) ? 0 : data.expected_volatile;
        if (expected != data.seen_volatile) ret = 0;
    }

    if (data.fields) hashtableRelease(data.fields);
    return ret;
}

/* Duplicates in a set of up to this many elements that is loaded as a listpack
 * are searched with lpFind(), which is cheaper than building a hash table. */
#define RDB_SET_LISTPACK_DUP_SCAN_MAX 16

/* Load an Object of the specified type from the specified file.
 * On success a newly allocated object is returned; otherwise, NULL.
 * When the function returns NULL and if 'error' is not NULL, the
 * integer pointed by 'error' is set to the type of error that occurred.
 * Pass the source version in 'foreign_rdbver' for Redis input, or zero to
 * interpret type numbers in Valkey's namespace. */
robj *rdbLoadObject(int rdbtype,
                    int foreign_rdbver,
                    rio *rdb,
                    sds key,
                    int dbid,
                    int *error,
                    int rdbflags,
                    mstime_t now,
                    bool *idmp_discarded,
                    unsigned long long *nack_reassigned) {
    robj *o = NULL, *ele, *dec;
    uint64_t len;
    unsigned int i;
    /* A supported foreign stream is Redis type 26 (v4) or type 27 (v5). Both
     * carry the IDMP trailer; only v5 also carries the per-group NACK zone. */
    bool redis_foreign_stream = rdbIsSupportedForeignType(foreign_rdbver, rdbtype);
    bool redis_stream_v5 = redis_foreign_stream && rdbtype == RDB_TYPE_REDIS_STREAM_LISTPACKS_5;
    unsigned long long nack_reassigned_entries = 0;

    /* Set default error of load object, it will be set to 0 on success. */
    if (error) *error = RDB_LOAD_ERR_OTHER;
    if (idmp_discarded) *idmp_discarded = false;
    if (nack_reassigned) *nack_reassigned = 0;

    if (rdbtype == RDB_TYPE_STRING) {
        /* Read string value */
        if ((o = rdbLoadEncodedStringObject(rdb)) == NULL) return NULL;
        o = tryObjectEncodingEx(o, 0);
    } else if (rdbtype == RDB_TYPE_LIST) {
        /* Read list value */
        if ((len = rdbLoadLen(rdb, NULL)) == RDB_LENERR) return NULL;
        if (len == 0) goto emptykey;

        o = createQuicklistObject(server.list_max_listpack_size, server.list_compress_depth);

        /* Load every single element of the list */
        while (len--) {
            if ((ele = rdbLoadEncodedStringObject(rdb)) == NULL) {
                decrRefCount(o);
                return NULL;
            }
            dec = getDecodedObject(ele);
            quicklistPushTail(objectGetVal(o), objectGetVal(dec), sdslen(objectGetVal(dec)));
            decrRefCount(dec);
            decrRefCount(ele);
        }

        listTypeTryConversion(o, LIST_CONV_AUTO, NULL, NULL);
    } else if (rdbtype == RDB_TYPE_SET) {
        /* Read Set value */
        if ((len = rdbLoadLen(rdb, NULL)) == RDB_LENERR) return NULL;
        if (len == 0) goto emptykey;

        /* Use a regular set when there are too many entries. */
        size_t max_entries = server.set_max_intset_entries;
        if (max_entries >= 1 << 30) max_entries = 1 << 30;
        if (len > max_entries) {
            o = createSetObject();
            /* It's faster to expand the dict to the right size asap in order
             * to avoid rehashing */
            if (!hashtableTryExpand(objectGetVal(o), len)) {
                rdbReportCorruptRDB("OOM in hashtableTryExpand %llu", (unsigned long long)len);
                decrRefCount(o);
                return NULL;
            }
        } else {
            o = createIntsetObject();
        }

        /* Load every single element of the set */
        size_t maxelelen = 0, sumelelen = 0;
        /* In a set with more than RDB_SET_LISTPACK_DUP_SCAN_MAX elements that
         * is loaded as a listpack, duplicates are searched in this hash table
         * rather than with lpFind(), which would make loading O(N^2). It owns
         * its elements and is released when the set is converted to a hash
         * table. */
        hashtable *dupSearchHashtable = NULL;
        for (i = 0; i < len; i++) {
            long long llval;
            sds sdsele;

            if ((sdsele = rdbGenericLoadStringObject(rdb, RDB_LOAD_SDS, NULL)) == NULL) {
                if (dupSearchHashtable) hashtableRelease(dupSearchHashtable);
                decrRefCount(o);
                return NULL;
            }
            size_t elelen = sdslen(sdsele);
            sumelelen += elelen;
            if (elelen > maxelelen) maxelelen = elelen;

            if (objectGetEncoding(o) == OBJ_ENCODING_INTSET) {
                /* Fetch integer value from element. */
                if (isSdsRepresentableAsLongLong(sdsele, &llval) == C_OK) {
                    uint8_t success;
                    objectSetVal(o, intsetAdd(objectGetVal(o), llval, &success));
                    if (!success) {
                        rdbReportCorruptRDB("Duplicate set members detected");
                        decrRefCount(o);
                        sdsfree(sdsele);
                        return NULL;
                    }
                } else if (len <= server.set_max_listpack_entries && maxelelen <= server.set_max_listpack_value &&
                           lpSafeToAdd(NULL, sumelelen)) {
                    /* We checked if it's safe to add one large element instead
                     * of many small ones. It's OK since lpSafeToAdd doesn't
                     * care about individual elements, only the total size.
                     * A set with more than set-max-listpack-entries elements
                     * goes straight to a hash table below, since it would be
                     * converted to one before the end anyway. */
                    if (len > RDB_SET_LISTPACK_DUP_SCAN_MAX) {
                        dupSearchHashtable = hashtableCreate(&setHashtableType);
                        if (!hashtableTryExpand(dupSearchHashtable, len)) {
                            rdbReportCorruptRDB("OOM in hashtableTryExpand %llu", (unsigned long long)len);
                            hashtableRelease(dupSearchHashtable);
                            sdsfree(sdsele);
                            decrRefCount(o);
                            return NULL;
                        }
                        /* The integers loaded so far take part in the dup search. */
                        setTypeIterator *si = setTypeInitIterator(o);
                        sds ele;
                        while ((ele = setTypeNextObject(si)) != NULL) hashtableAdd(dupSearchHashtable, ele);
                        setTypeReleaseIterator(si);
                    }
                    setTypeConvert(o, OBJ_ENCODING_LISTPACK);
                } else if (setTypeConvertAndExpand(o, OBJ_ENCODING_HASHTABLE, len, 0) != C_OK) {
                    rdbReportCorruptRDB("OOM in hashtableTryExpand %llu", (unsigned long long)len);
                    sdsfree(sdsele);
                    decrRefCount(o);
                    return NULL;
                }
            }

            /* This will also be called when the set was just converted
             * to a listpack encoded set. */
            if (objectGetEncoding(o) == OBJ_ENCODING_LISTPACK) {
                if (setTypeSize(o) < server.set_max_listpack_entries && elelen <= server.set_max_listpack_value &&
                    lpSafeToAdd(objectGetVal(o), elelen)) {
                    int dup;
                    if (dupSearchHashtable) {
                        dup = !hashtableAdd(dupSearchHashtable, sdsele);
                    } else {
                        unsigned char *p = lpFirst(objectGetVal(o));
                        dup = p && lpFind(objectGetVal(o), p, (unsigned char *)sdsele, elelen, 0);
                    }
                    if (dup) {
                        rdbReportCorruptRDB("Duplicate set members detected");
                        if (dupSearchHashtable) hashtableRelease(dupSearchHashtable);
                        decrRefCount(o);
                        sdsfree(sdsele);
                        return NULL;
                    }
                    objectSetVal(o, lpAppend(objectGetVal(o), (unsigned char *)sdsele, elelen));
                    if (dupSearchHashtable) sdsele = NULL; /* Owned by dupSearchHashtable. */
                } else {
                    if (dupSearchHashtable) hashtableRelease(dupSearchHashtable);
                    dupSearchHashtable = NULL;
                    if (setTypeConvertAndExpand(o, OBJ_ENCODING_HASHTABLE, len, 0) != C_OK) {
                        rdbReportCorruptRDB("OOM in hashtableTryExpand %llu", (unsigned long long)len);
                        sdsfree(sdsele);
                        decrRefCount(o);
                        return NULL;
                    }
                }
            }

            /* This will also be called when the set was just converted
             * to a regular hash table encoded set. */
            if (objectGetEncoding(o) == OBJ_ENCODING_HASHTABLE) {
                if (!hashtableAdd((hashtable *)objectGetVal(o), sdsele)) {
                    rdbReportCorruptRDB("Duplicate set members detected");
                    decrRefCount(o);
                    sdsfree(sdsele);
                    return NULL;
                }
            } else {
                sdsfree(sdsele);
            }
        }
        if (dupSearchHashtable) hashtableRelease(dupSearchHashtable);
    } else if (rdbtype == RDB_TYPE_ZSET_2 || rdbtype == RDB_TYPE_ZSET) {
        /* Read sorted set value. */
        uint64_t zsetlen;
        size_t maxelelen = 0, totelelen = 0;
        zset *zs;

        if ((zsetlen = rdbLoadLen(rdb, NULL)) == RDB_LENERR) return NULL;
        if (zsetlen == 0) goto emptykey;

        o = createZsetObject();
        zs = objectGetVal(o);

        if (!hashtableTryExpand(zs->ht, zsetlen)) {
            rdbReportCorruptRDB("OOM in hashtableTryExpand %llu", (unsigned long long)zsetlen);
            decrRefCount(o);
            return NULL;
        }

        /* Load every single element of the sorted set. */
        while (zsetlen--) {
            sds sdsele;
            double score;
            OrderedIndexItem *znode;

            if ((sdsele = rdbGenericLoadStringObject(rdb, RDB_LOAD_SDS, NULL)) == NULL) {
                decrRefCount(o);
                return NULL;
            }

            if (rdbtype == RDB_TYPE_ZSET_2) {
                if (rdbLoadBinaryDoubleValue(rdb, &score) == -1) {
                    decrRefCount(o);
                    sdsfree(sdsele);
                    return NULL;
                }
            } else {
                if (rdbLoadDoubleValue(rdb, &score) == -1) {
                    decrRefCount(o);
                    sdsfree(sdsele);
                    return NULL;
                }
            }

            if (isnan(score)) {
                rdbReportCorruptRDB("Zset with NAN score detected");
                decrRefCount(o);
                sdsfree(sdsele);
                return NULL;
            }

            /* Don't care about integer-encoded strings. */
            if (sdslen(sdsele) > maxelelen) maxelelen = sdslen(sdsele);
            totelelen += sdslen(sdsele);

            znode = orderedIndexInsert(zs->oi, score, sdsele, sdslen(sdsele));
            sdsfree(sdsele);
            if (!hashtableAdd(zs->ht, znode)) {
                rdbReportCorruptRDB("Duplicate zset fields detected");
                decrRefCount(o);
                /* no need to free 'sdsele', will be released with 'o' */
                return NULL;
            }
        }

        /* Convert *after* loading, since sorted sets are not stored ordered. */
        if (zsetLength(o) <= server.zset_max_listpack_entries && maxelelen <= server.zset_max_listpack_value &&
            lpSafeToAdd(NULL, totelelen)) {
            zsetConvert(o, OBJ_ENCODING_LISTPACK);
        }
    } else if (rdbtype == RDB_TYPE_HASH || rdbtype == RDB_TYPE_HASH_2) {
        uint64_t len;
        sds field, value;
        hashtable *dupSearchHashtable = NULL;

        len = rdbLoadLen(rdb, NULL);
        if (len == RDB_LENERR) return NULL;
        if (len == 0) goto emptykey;

        o = createHashObject();

        /* Too many entries? Use a hash table right from the start. A HASH_2
         * hash (field TTLs) that is small enough is loaded as a listpack with
         * tagged metadata entries: the triplet format already carries the
         * expiry, so no dedicated RDB type is needed to preserve the listpack
         * encoding across a save/load cycle. */
        if (len > server.hash_max_listpack_entries)
            hashTypeConvert(o, OBJ_ENCODING_HASHTABLE);
        else {
            /* Guarantee that the server won't crash later when the listpack
             * is converted to a hashtable.
             * Create a set (hashtable with no values) for a dup search.
             * We can dismiss it as soon as we convert the listpack to a hash. */
            dupSearchHashtable = hashtableCreate(&setHashtableType);
        }


        /* Load every field and value into the ziplist */
        long long volatile_fields = 0; /* fields loaded into the listpack carrying a TTL */
        while (objectGetEncoding(o) == OBJ_ENCODING_LISTPACK && len > 0) {
            len--;
            /* Load raw strings */
            if ((field = rdbGenericLoadStringObject(rdb, RDB_LOAD_SDS, NULL)) == NULL) {
                decrRefCount(o);
                if (dupSearchHashtable) hashtableRelease(dupSearchHashtable);
                return NULL;
            }
            if ((value = rdbGenericLoadStringObject(rdb, RDB_LOAD_SDS, NULL)) == NULL) {
                sdsfree(field);
                decrRefCount(o);
                if (dupSearchHashtable) hashtableRelease(dupSearchHashtable);
                return NULL;
            }

            /* Also load the entry expiry */
            long long itemexpiry = EXPIRY_NONE;
            if (rdbtype == RDB_TYPE_HASH_2) {
                itemexpiry = rdbLoadMillisecondTime(rdb, RDB_VERSION);
                if (itemexpiry < EXPIRY_NONE || rioGetReadError(rdb)) {
                    sdsfree(field);
                    sdsfree(value);
                    decrRefCount(o);
                    if (dupSearchHashtable) hashtableRelease(dupSearchHashtable);
                    return NULL;
                }
            }

            if (dupSearchHashtable) {
                sds field_dup = sdsdup(field);
                if (!hashtableAdd(dupSearchHashtable, field_dup)) {
                    rdbReportCorruptRDB("Hash with dup elements");
                    hashtableRelease(dupSearchHashtable);
                    decrRefCount(o);
                    sdsfree(field_dup);
                    sdsfree(field);
                    sdsfree(value);
                    return NULL;
                }
            }

            /* If this is a non-preamble RDB being loaded on the primary, and this
             * field is already expired relative to 'now', skip it */
            if (iAmPrimary() && !(rdbflags & RDBFLAGS_AOF_PREAMBLE) && now != 0 &&
                itemexpiry != EXPIRY_NONE && itemexpiry < now) {
                /* Emit HDEL to replicas. */
                if ((rdbflags & RDBFLAGS_FEED_REPL) && server.repl_backlog) {
                    robj keyobj, fieldobj;
                    initStaticStringObject(keyobj, key);
                    initStaticStringObject(fieldobj, field);
                    robj *argv[3];
                    argv[0] = shared.hdel;
                    argv[1] = &keyobj;
                    argv[2] = &fieldobj;
                    replicationFeedReplicas(dbid, argv, 3);
                }
                sdsfree(field);
                sdsfree(value);
                continue;
            }

            /* Convert to hash table if size threshold is exceeded. A field
             * carrying a TTL also adds a tagged metadata entry, which
             * lpSafeToAdd knows nothing about, so account for its worst case
             * here. */
            size_t add_bytes = sdslen(field) + sdslen(value);
            if (itemexpiry != EXPIRY_NONE) add_bytes += LP_METADATA_MAX_ENTRY_BYTES;
            if (objectGetEncoding(o) != OBJ_ENCODING_HASHTABLE &&
                (sdslen(field) > server.hash_max_listpack_value || sdslen(value) > server.hash_max_listpack_value ||
                 !lpSafeToAdd(objectGetVal(o), add_bytes))) {
                /* hashTypeConvert carries the TTLs of the pairs already in the
                 * listpack into the volatile set; no header is needed for that. */
                hashTypeConvert(o, OBJ_ENCODING_HASHTABLE);
                entry *entry = entryCreate(field, value, itemexpiry);
                sdsfree(field);
                if (!hashtableAdd((hashtable *)objectGetVal(o), entry)) {
                    rdbReportCorruptRDB("Duplicate hash fields detected");
                    if (dupSearchHashtable) hashtableRelease(dupSearchHashtable);
                    entryFree(entry);
                    decrRefCount(o);
                    return NULL;
                }
                if (itemexpiry != EXPIRY_NONE) hashTypeTrackEntry(o, entry);
                break;
            }


            /* Add pair to listpack, with a trailing tagged metadata entry
             * when the field carries a TTL. */
            objectSetVal(o, lpAppend(objectGetVal(o), (unsigned char *)field, sdslen(field)));
            objectSetVal(o, lpAppend(objectGetVal(o), (unsigned char *)value, sdslen(value)));
            if (itemexpiry != EXPIRY_NONE) {
                unsigned char intenc[LP_MAX_INT_ENCODING_LEN];
                uint64_t enclen;
                lpEncodeIntegerGetType(itemexpiry, intenc, &enclen);
                unsigned char *zl = objectGetVal(o);
                unsigned char *eofptr = zl + lpGetTotalBytes(zl) - 1;
                objectSetVal(o, lpInsertMetadata(zl, intenc, enclen, eofptr, LP_BEFORE, NULL));
                volatile_fields++;
            }

            sdsfree(field);
            sdsfree(value);
        }

        if (dupSearchHashtable) {
            /* We no longer need this, from now on the entries are added
             * to a dict so the check is performed implicitly. */
            hashtableRelease(dupSearchHashtable);
            dupSearchHashtable = NULL;
        }

        /* Install the aggregate volatile-count header in one pass (per-pair
         * updates would rewrite it on every insert). This must happen before
         * any load-time reaping, which gates on the O(1) header peek in
         * hashTypeHasVolatileFields(). */
        if (objectGetEncoding(o) == OBJ_ENCODING_LISTPACK) {
            if (volatile_fields > 0) hashTypeUpdateVolatileCount(o, volatile_fields);
            /* Normalize the allocation to the exact listpack size, like the
             * blob-loading path does; the incremental build can leave a
             * larger-than-needed chunk (visible via MEMORY USAGE with libc
             * malloc). */
            objectSetVal(o, lpShrinkToFit(objectGetVal(o)));
        }

        if (objectGetEncoding(o) == OBJ_ENCODING_HASHTABLE) {
            if (!hashtableTryExpand(objectGetVal(o), len)) {
                rdbReportCorruptRDB("OOM in hashtableTryExpand %llu", (unsigned long long)len);
                decrRefCount(o);
                return NULL;
            }
        }

        /* Load remaining fields and values into the hash table */
        while (objectGetEncoding(o) == OBJ_ENCODING_HASHTABLE && len > 0) {
            len--;
            /* Load encoded strings */
            if ((field = rdbGenericLoadStringObject(rdb, RDB_LOAD_SDS, NULL)) == NULL) {
                decrRefCount(o);
                return NULL;
            }
            if ((value = rdbGenericLoadStringObject(rdb, RDB_LOAD_SDS, NULL)) == NULL) {
                sdsfree(field);
                decrRefCount(o);
                return NULL;
            }

            /* Also load the entry expiry */
            long long itemexpiry = EXPIRY_NONE;
            if (rdbtype == RDB_TYPE_HASH_2) {
                itemexpiry = rdbLoadMillisecondTime(rdb, RDB_VERSION);
                if (itemexpiry < EXPIRY_NONE || rioGetReadError(rdb)) {
                    sdsfree(field);
                    sdsfree(value);
                    decrRefCount(o);
                    return NULL;
                }
            }

            /* If this is a non-preamble RDB being loaded on the primary, and this
             * field is already expired relative to 'now', skip it. */
            if (iAmPrimary() && !(rdbflags & RDBFLAGS_AOF_PREAMBLE) && now != 0 &&
                itemexpiry != EXPIRY_NONE && itemexpiry < now) {
                /* Emit HDEL to replicas. */
                if ((rdbflags & RDBFLAGS_FEED_REPL) && server.repl_backlog) {
                    robj keyobj, fieldobj;
                    initStaticStringObject(keyobj, key);
                    initStaticStringObject(fieldobj, field);
                    robj *argv[3];
                    argv[0] = shared.hdel;
                    argv[1] = &keyobj;
                    argv[2] = &fieldobj;
                    replicationFeedReplicas(dbid, argv, 3);
                }
                sdsfree(field);
                sdsfree(value);
                continue;
            }

            /* Add pair to hash table. RESTORE keeps expired fields, which
             * lookups on a hash with volatile fields treat as absent, so check
             * for a duplicate with TTLs ignored. */
            entry *entry = entryCreate(field, value, itemexpiry);
            sdsfree(field);
            hashtable *ht = objectGetVal(o);
            hashtableType *type = hashtableSetType(ht, &hashHashtableType);
            bool added = hashtableAdd(ht, entry);
            hashtableSetType(ht, type);
            if (!added) {
                rdbReportCorruptRDB("Duplicate hash fields detected");
                entryFree(entry);
                decrRefCount(o);
                return NULL;
            }

            if (rdbtype == RDB_TYPE_HASH_2 && itemexpiry != EXPIRY_NONE) {
                hashTypeTrackEntry(o, entry);
            }
        }

        /* All pairs should be read by now */
        serverAssert(len == 0);

        /* Check if hash became empty after skipping all expired fields */
        if (hashTypeLength(o) == 0) {
            decrRefCount(o);
            if (error) *error = RDB_LOAD_ERR_ALL_ITEMS_EXPIRED;
            return NULL;
        }
    } else if (rdbtype == RDB_TYPE_PATH_HASH) {
        uint64_t path_count = rdbLoadLen(rdb, NULL);
        if (path_count == RDB_LENERR) return NULL;
        if (path_count == 0) goto emptykey;
        o = createPathHashObject();
        pathHashObject *path_hash = objectGetVal(o);

        while (path_count--) {
            sds path = rdbGenericLoadStringObject(rdb, RDB_LOAD_SDS, NULL);
            if (path == NULL) {
                decrRefCount(o);
                return NULL;
            }
            uint64_t field_count = rdbLoadLen(rdb, NULL);
            if (field_count == RDB_LENERR || field_count == 0) {
                sdsfree(path);
                decrRefCount(o);
                if (field_count == 0) rdbReportCorruptRDB("Path hash path with empty payload");
                return NULL;
            }
            robj *payload = createHashObject();
            if (!raxTryInsert(path_hash->index, (unsigned char *)path, sdslen(path), payload, NULL)) {
                rdbReportCorruptRDB("Duplicate pathhash path");
                sdsfree(path);
                decrRefCount(payload);
                decrRefCount(o);
                return NULL;
            }
            sdsfree(path);

            while (field_count--) {
                sds field = rdbGenericLoadStringObject(rdb, RDB_LOAD_SDS, NULL);
                if (field == NULL) {
                    decrRefCount(o);
                    return NULL;
                }
                sds value = rdbGenericLoadStringObject(rdb, RDB_LOAD_SDS, NULL);
                if (value == NULL) {
                    sdsfree(field);
                    decrRefCount(o);
                    return NULL;
                }
                /* hashTypeSet() reports whether it updated an existing field, which
                 * detects duplicates without a second lookup. It takes ownership of
                 * both strings, so there is nothing left to free here. */
                bool expired_overwritten = false;
                int updated = hashTypeSet(payload,
                                          field,
                                          value,
                                          EXPIRY_NONE,
                                          HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE,
                                          &expired_overwritten);
                serverAssert(!expired_overwritten);
                if (updated) {
                    rdbReportCorruptRDB("Duplicate pathhash payload field");
                    decrRefCount(o);
                    return NULL;
                }
                path_hash->num_fields++;
            }
        }
    } else if (rdbtype == RDB_TYPE_LIST_QUICKLIST || rdbtype == RDB_TYPE_LIST_QUICKLIST_2) {
        if ((len = rdbLoadLen(rdb, NULL)) == RDB_LENERR) return NULL;
        if (len == 0) goto emptykey;

        o = createQuicklistObject(server.list_max_listpack_size, server.list_compress_depth);
        uint64_t container = QUICKLIST_NODE_CONTAINER_PACKED;
        while (len--) {
            unsigned char *lp;
            size_t encoded_len;

            if (rdbtype == RDB_TYPE_LIST_QUICKLIST_2) {
                if ((container = rdbLoadLen(rdb, NULL)) == RDB_LENERR) {
                    decrRefCount(o);
                    return NULL;
                }

                if (container != QUICKLIST_NODE_CONTAINER_PACKED && container != QUICKLIST_NODE_CONTAINER_PLAIN) {
                    rdbReportCorruptRDB("Quicklist integrity check failed.");
                    decrRefCount(o);
                    return NULL;
                }
            }

            unsigned char *data = rdbGenericLoadStringObject(rdb, RDB_LOAD_PLAIN, &encoded_len);
            if (data == NULL || (encoded_len == 0)) {
                zfree(data);
                decrRefCount(o);
                return NULL;
            }

            if (container == QUICKLIST_NODE_CONTAINER_PLAIN) {
                quicklistAppendPlainNode(objectGetVal(o), data, encoded_len);
                continue;
            }

            if (rdbtype == RDB_TYPE_LIST_QUICKLIST_2) {
                lp = data;
                server.stat_dump_payload_sanitizations++;
                if (!lpValidateIntegrity(lp, encoded_len, NULL, NULL, 0)) {
                    rdbReportCorruptRDB("Listpack integrity check failed.");
                    decrRefCount(o);
                    zfree(lp);
                    return NULL;
                }
            } else {
                lp = lpNew(encoded_len);
                if (!ziplistValidateIntegrity(data, encoded_len, 1, _ziplistEntryConvertAndValidate, &lp)) {
                    rdbReportCorruptRDB("Ziplist integrity check failed.");
                    decrRefCount(o);
                    zfree(data);
                    zfree(lp);
                    return NULL;
                }
                zfree(data);
                lp = lpShrinkToFit(lp);
            }

            /* Silently skip empty ziplists, if we'll end up with empty quicklist we'll fail later. */
            if (lpLength(lp) == 0) {
                zfree(lp);
                continue;
            } else {
                quicklistAppendListpack(objectGetVal(o), lp);
            }
        }

        if (quicklistCount(objectGetVal(o)) == 0) {
            decrRefCount(o);
            goto emptykey;
        }

        listTypeTryConversion(o, LIST_CONV_AUTO, NULL, NULL);
    } else if (rdbtype == RDB_TYPE_HASH_ZIPMAP || rdbtype == RDB_TYPE_LIST_ZIPLIST || rdbtype == RDB_TYPE_SET_INTSET ||
               rdbtype == RDB_TYPE_SET_LISTPACK || rdbtype == RDB_TYPE_ZSET_ZIPLIST ||
               rdbtype == RDB_TYPE_ZSET_LISTPACK || rdbtype == RDB_TYPE_HASH_ZIPLIST ||
               rdbtype == RDB_TYPE_HASH_LISTPACK) {
        size_t encoded_len;
        unsigned char *encoded = rdbGenericLoadStringObject(rdb, RDB_LOAD_PLAIN, &encoded_len);
        if (encoded == NULL) return NULL;

        o = createObject(OBJ_STRING, encoded); /* Obj type fixed below. */

        /* Fix the object encoding, and make sure to convert the encoded
         * data type into the base type if accordingly to the current
         * configuration there are too many elements in the encoded data
         * type. Note that we only check the length and not max element
         * size as this is an O(N) scan. Eventually everything will get
         * converted. */
        switch (rdbtype) {
        case RDB_TYPE_HASH_ZIPMAP:
            /* Since we don't keep zipmaps anymore, the rdb loading for these
             * is O(n) anyway, use `deep` validation. */
            if (!zipmapValidateIntegrity(encoded, encoded_len, 1)) {
                rdbReportCorruptRDB("Zipmap integrity check failed.");
                zfree(encoded);
                objectSetVal(o, NULL);
                decrRefCount(o);
                return NULL;
            }
            /* Convert to ziplist encoded hash. This must be deprecated
             * when loading dumps created by Redis OSS 2.4 gets deprecated. */
            {
                unsigned char *lp = lpNew(0);
                unsigned char *zi = zipmapRewind(objectGetVal(o));
                unsigned char *fstr, *vstr;
                unsigned int flen, vlen;
                unsigned int maxlen = 0;
                hashtable *dupSearchHashtable = hashtableCreate(&setHashtableType);

                while ((zi = zipmapNext(zi, &fstr, &flen, &vstr, &vlen)) != NULL) {
                    if (flen > maxlen) maxlen = flen;
                    if (vlen > maxlen) maxlen = vlen;

                    /* search for duplicate records */
                    sds field = sdstrynewlen(fstr, flen);
                    int field_added = field && hashtableAdd(dupSearchHashtable, field);
                    if (!field_added || !lpSafeToAdd(lp, (size_t)flen + vlen)) {
                        rdbReportCorruptRDB("Hash zipmap with dup elements, or big length (%u)", flen);
                        hashtableRelease(dupSearchHashtable);
                        if (!field_added) sdsfree(field);
                        zfree(encoded);
                        zfree(lp);
                        objectSetVal(o, NULL);
                        decrRefCount(o);
                        return NULL;
                    }

                    lp = lpAppend(lp, fstr, flen);
                    lp = lpAppend(lp, vstr, vlen);
                }

                hashtableRelease(dupSearchHashtable);
                zfree(objectGetVal(o));
                objectSetVal(o, lp);
                objectSetType(o, OBJ_HASH);
                objectSetEncoding(o, OBJ_ENCODING_LISTPACK);

                if (hashTypeLength(o) > server.hash_max_listpack_entries || maxlen > server.hash_max_listpack_value) {
                    hashTypeConvert(o, OBJ_ENCODING_HASHTABLE);
                }
            }
            break;
        case RDB_TYPE_LIST_ZIPLIST: {
            quicklist *ql = quicklistNew(server.list_max_listpack_size, server.list_compress_depth);

            if (!ziplistValidateIntegrity(encoded, encoded_len, 1, _listZiplistEntryConvertAndValidate, ql)) {
                rdbReportCorruptRDB("List ziplist integrity check failed.");
                zfree(encoded);
                objectSetVal(o, NULL);
                decrRefCount(o);
                quicklistRelease(ql);
                return NULL;
            }

            if (ql->len == 0) {
                zfree(encoded);
                objectSetVal(o, NULL);
                decrRefCount(o);
                quicklistRelease(ql);
                goto emptykey;
            }

            zfree(encoded);
            objectSetType(o, OBJ_LIST);
            objectSetVal(o, ql);
            objectSetEncoding(o, OBJ_ENCODING_QUICKLIST);
            break;
        }
        case RDB_TYPE_SET_INTSET:
            server.stat_dump_payload_sanitizations++;
            if (!intsetValidateIntegrity(encoded, encoded_len, 1)) {
                rdbReportCorruptRDB("Intset integrity check failed.");
                zfree(encoded);
                objectSetVal(o, NULL);
                decrRefCount(o);
                return NULL;
            }
            objectSetType(o, OBJ_SET);
            objectSetEncoding(o, OBJ_ENCODING_INTSET);
            if (intsetLen(objectGetVal(o)) > server.set_max_intset_entries) setTypeConvert(o, OBJ_ENCODING_HASHTABLE);
            break;
        case RDB_TYPE_SET_LISTPACK:
            server.stat_dump_payload_sanitizations++;
            if (!lpValidateIntegrityAndDups(encoded, encoded_len, 0, 0)) {
                rdbReportCorruptRDB("Set listpack integrity check failed.");
                zfree(encoded);
                objectSetVal(o, NULL);
                decrRefCount(o);
                return NULL;
            }
            objectSetType(o, OBJ_SET);
            objectSetEncoding(o, OBJ_ENCODING_LISTPACK);

            if (setTypeSize(o) == 0) {
                zfree(encoded);
                objectSetVal(o, NULL);
                decrRefCount(o);
                goto emptykey;
            }
            if (setTypeSize(o) > server.set_max_listpack_entries) setTypeConvert(o, OBJ_ENCODING_HASHTABLE);
            break;
        case RDB_TYPE_ZSET_ZIPLIST: {
            unsigned char *lp = lpNew(encoded_len);
            if (!ziplistPairsConvertAndValidateIntegrity(encoded, encoded_len, &lp)) {
                rdbReportCorruptRDB("Zset ziplist integrity check failed.");
                zfree(lp);
                zfree(encoded);
                objectSetVal(o, NULL);
                decrRefCount(o);
                return NULL;
            }
            /* See the RDB_TYPE_ZSET_LISTPACK case: a NAN score would crash
             * the server when the zset is converted to the ordered index
             * encoding. The legacy ziplist format is converted to a listpack
             * above, so apply the same NAN check on the resulting listpack. */
            if (!zzlValidateScores(lp)) {
                rdbReportCorruptRDB("Zset ziplist with NAN score detected");
                zfree(lp);
                zfree(encoded);
                objectSetVal(o, NULL);
                decrRefCount(o);
                return NULL;
            }

            zfree(objectGetVal(o));
            objectSetType(o, OBJ_ZSET);
            objectSetVal(o, lp);
            objectSetEncoding(o, OBJ_ENCODING_LISTPACK);
            if (zsetLength(o) == 0) {
                decrRefCount(o);
                goto emptykey;
            }

            if (zsetLength(o) > server.zset_max_listpack_entries)
                zsetConvert(o, OBJ_ENCODING_BTREE);
            else
                objectSetVal(o, lpShrinkToFit(objectGetVal(o)));
            break;
        }
        case RDB_TYPE_ZSET_LISTPACK:
            server.stat_dump_payload_sanitizations++;
            if (!lpValidateIntegrityAndDups(encoded, encoded_len, 1, 0)) {
                rdbReportCorruptRDB("Zset listpack integrity check failed.");
                zfree(encoded);
                objectSetVal(o, NULL);
                decrRefCount(o);
                return NULL;
            }
            /* A NAN score would crash the server when the zset is converted
             * to the ordered index encoding: the index packs each score
             * into a sortable 8-byte key and asserts the score is not NAN.
             * The ordered index RDB format rejects NAN scores at load time;
             * do the same for the listpack format. */
            if (!zzlValidateScores(encoded)) {
                rdbReportCorruptRDB("Zset listpack with NAN score detected");
                zfree(encoded);
                objectSetVal(o, NULL);
                decrRefCount(o);
                return NULL;
            }
            objectSetType(o, OBJ_ZSET);
            objectSetEncoding(o, OBJ_ENCODING_LISTPACK);
            if (zsetLength(o) == 0) {
                decrRefCount(o);
                goto emptykey;
            }

            if (zsetLength(o) > server.zset_max_listpack_entries) zsetConvert(o, OBJ_ENCODING_BTREE);
            break;
        case RDB_TYPE_HASH_ZIPLIST: {
            unsigned char *lp = lpNew(encoded_len);
            if (!ziplistPairsConvertAndValidateIntegrity(encoded, encoded_len, &lp)) {
                rdbReportCorruptRDB("Hash ziplist integrity check failed.");
                zfree(lp);
                zfree(encoded);
                objectSetVal(o, NULL);
                decrRefCount(o);
                return NULL;
            }

            zfree(objectGetVal(o));
            objectSetVal(o, lp);
            objectSetType(o, OBJ_HASH);
            objectSetEncoding(o, OBJ_ENCODING_LISTPACK);
            if (hashTypeLength(o) == 0) {
                decrRefCount(o);
                goto emptykey;
            }

            if (hashTypeLength(o) > server.hash_max_listpack_entries)
                hashTypeConvert(o, OBJ_ENCODING_HASHTABLE);
            else
                objectSetVal(o, lpShrinkToFit(objectGetVal(o)));
            break;
        }
        case RDB_TYPE_HASH_LISTPACK: {
            /* Tagged metadata (field TTLs) never appears in this type;
             * it indicates corruption. */
            server.stat_dump_payload_sanitizations++;
            if (!lpValidateIntegrityAndDups(encoded, encoded_len, 1, 0)) {
                rdbReportCorruptRDB("Hash listpack integrity check failed.");
                zfree(encoded);
                objectSetVal(o, NULL);
                decrRefCount(o);
                return NULL;
            }
            objectSetType(o, OBJ_HASH);
            objectSetEncoding(o, OBJ_ENCODING_LISTPACK);

            /* A hash that is already empty on load (e.g. an empty or corrupt
             * dump) is skipped as an empty key, preserving historic behavior. */
            if (hashTypeLength(o) == 0) {
                decrRefCount(o);
                goto emptykey;
            }

            if (hashTypeLength(o) > server.hash_max_listpack_entries) hashTypeConvert(o, OBJ_ENCODING_HASHTABLE);
            break;
        }
        default:
            /* totally unreachable */
            rdbReportCorruptRDB("Unknown RDB encoding type %d", rdbtype);
            break;
        }
    } else if (rdbtype == RDB_TYPE_STREAM_LISTPACKS || rdbtype == RDB_TYPE_STREAM_LISTPACKS_2 ||
               rdbtype == RDB_TYPE_STREAM_LISTPACKS_3 || redis_foreign_stream) {
        o = createStreamObject();
        stream *s = objectGetVal(o);
        uint64_t listpacks = rdbLoadLen(rdb, NULL);
        if (listpacks == RDB_LENERR) {
            rdbReportReadError("Stream listpacks len loading failed.");
            decrRefCount(o);
            return NULL;
        }

        /* Sum of non-deleted entries across all listpacks, used below to
         * validate the stream length loaded from the payload. */
        uint64_t valid_entries = 0;

        while (listpacks--) {
            /* Get the primary ID, the one we'll use as key of the radix tree
             * node: the entries inside the listpack itself are delta-encoded
             * relatively to this ID. */
            sds nodekey = rdbGenericLoadStringObject(rdb, RDB_LOAD_SDS, NULL);
            if (nodekey == NULL) {
                rdbReportReadError("Stream primary ID loading failed: invalid encoding or I/O error.");
                decrRefCount(o);
                return NULL;
            }
            if (sdslen(nodekey) != sizeof(streamID)) {
                rdbReportCorruptRDB("Stream node key entry is not the "
                                    "size of a stream ID");
                sdsfree(nodekey);
                decrRefCount(o);
                return NULL;
            }

            /* Load the listpack. */
            size_t lp_size;
            unsigned char *lp = rdbGenericLoadStringObject(rdb, RDB_LOAD_PLAIN, &lp_size);
            if (lp == NULL) {
                rdbReportReadError("Stream listpacks loading failed.");
                sdsfree(nodekey);
                decrRefCount(o);
                return NULL;
            }
            server.stat_dump_payload_sanitizations++;
            if (!streamValidateListpackIntegrity(lp, lp_size, &valid_entries)) {
                rdbReportCorruptRDB("Stream listpack integrity check failed.");
                sdsfree(nodekey);
                decrRefCount(o);
                zfree(lp);
                return NULL;
            }

            unsigned char *first = lpFirst(lp);
            if (first == NULL) {
                /* Serialized listpacks should never be empty, since on
                 * deletion we should remove the radix tree key if the
                 * resulting listpack is empty. */
                rdbReportCorruptRDB("Empty listpack inside stream");
                sdsfree(nodekey);
                decrRefCount(o);
                zfree(lp);
                return NULL;
            }

            /* Insert the key in the radix tree. */
            int retval = raxTryInsert(s->rax, (unsigned char *)nodekey, sizeof(streamID), lp, NULL);
            sdsfree(nodekey);
            if (!retval) {
                rdbReportCorruptRDB("Listpack re-added with existing key");
                decrRefCount(o);
                zfree(lp);
                return NULL;
            }
        }
        /* Load total number of items inside the stream. */
        s->length = rdbLoadLen(rdb, NULL);

        /* Load the last entry ID. */
        s->last_id.ms = rdbLoadLen(rdb, NULL);
        s->last_id.seq = rdbLoadLen(rdb, NULL);

        if (rdbtype >= RDB_TYPE_STREAM_LISTPACKS_2) {
            /* Load the first entry ID. */
            s->first_id.ms = rdbLoadLen(rdb, NULL);
            s->first_id.seq = rdbLoadLen(rdb, NULL);

            /* Load the maximal deleted entry ID. */
            s->max_deleted_entry_id.ms = rdbLoadLen(rdb, NULL);
            s->max_deleted_entry_id.seq = rdbLoadLen(rdb, NULL);

            /* Load the offset. */
            s->entries_added = rdbLoadLen(rdb, NULL);
        } else {
            /* During migration the offset can be initialized to the stream's
             * length. At this point, we also don't care about tombstones
             * because CG offsets will be later initialized as well. */
            s->max_deleted_entry_id.ms = 0;
            s->max_deleted_entry_id.seq = 0;
            s->entries_added = s->length;

            /* Since the rax is already loaded, we can find the first entry's
             * ID. */
            streamGetEdgeID(s, 1, 1, &s->first_id);
        }

        if (rioGetReadError(rdb)) {
            rdbReportReadError("Stream object metadata loading failed.");
            decrRefCount(o);
            return NULL;
        }

        if (s->length && !raxSize(s->rax)) {
            rdbReportCorruptRDB("Stream length inconsistent with rax entries");
            decrRefCount(o);
            return NULL;
        }

        /* Validate that the loaded length matches the number of non-deleted
         * entries actually present in the listpacks. 's->length' comes straight
         * from the payload; a crafted payload can claim a positive length while
         * every listpack entry is a tombstone, which later makes
         * streamLastValidID() panic ("length is N, but no max id") when a
         * command such as XSETID, XADD or XREADGROUP looks up the last valid
         * ID. valid_entries was accumulated during listpack validation above. */
        if (s->length != valid_entries) {
            rdbReportCorruptRDB("Stream length inconsistent with the number of valid entries");
            decrRefCount(o);
            return NULL;
        }

        /* Consumer groups loading */
        uint64_t cgroups_count = rdbLoadLen(rdb, NULL);
        if (cgroups_count == RDB_LENERR) {
            rdbReportReadError("Stream cgroup count loading failed.");
            decrRefCount(o);
            return NULL;
        }
        while (cgroups_count--) {
            /* Get the consumer group name and ID. We can then create the
             * consumer group ASAP and populate its structure as
             * we read more data. */
            streamID cg_id;
            sds cgname = rdbGenericLoadStringObject(rdb, RDB_LOAD_SDS, NULL);
            if (cgname == NULL) {
                rdbReportReadError("Error reading the consumer group name from Stream");
                decrRefCount(o);
                return NULL;
            }

            cg_id.ms = rdbLoadLen(rdb, NULL);
            cg_id.seq = rdbLoadLen(rdb, NULL);
            if (rioGetReadError(rdb)) {
                rdbReportReadError("Stream cgroup ID loading failed.");
                sdsfree(cgname);
                decrRefCount(o);
                return NULL;
            }

            /* Load group offset. */
            uint64_t cg_offset;
            if (rdbtype >= RDB_TYPE_STREAM_LISTPACKS_2) {
                cg_offset = rdbLoadLen(rdb, NULL);
                if (rioGetReadError(rdb)) {
                    rdbReportReadError("Stream cgroup offset loading failed.");
                    sdsfree(cgname);
                    decrRefCount(o);
                    return NULL;
                }
            } else {
                cg_offset = streamEstimateDistanceFromFirstEverEntry(s, &cg_id);
            }

            streamCG *cgroup = streamCreateCG(s, cgname, sdslen(cgname), &cg_id, cg_offset);
            if (cgroup == NULL) {
                if (server.hide_user_data_from_log) {
                    rdbReportCorruptRDB("Duplicated consumer group name");
                } else {
                    rdbReportCorruptRDB("Duplicated consumer group name %s", cgname);
                }
                decrRefCount(o);
                sdsfree(cgname);
                return NULL;
            }
            sdsfree(cgname);

            /* Load the global PEL for this consumer group, however we'll
             * not yet populate the NACK structures with the message
             * owner, since consumers for this group and their messages will
             * be read as a next step. So for now leave them not resolved
             * and later populate it. */
            uint64_t pel_size = rdbLoadLen(rdb, NULL);
            if (pel_size == RDB_LENERR) {
                rdbReportReadError("Stream PEL size loading failed.");
                decrRefCount(o);
                return NULL;
            }
            while (pel_size--) {
                unsigned char rawid[sizeof(streamID)];
                if (rioRead(rdb, rawid, sizeof(rawid)) == 0) {
                    rdbReportReadError("Stream PEL ID loading failed.");
                    decrRefCount(o);
                    return NULL;
                }
                streamNACK *nack = streamCreateNACK(NULL);
                nack->delivery_time = rdbLoadMillisecondTime(rdb, RDB_VERSION);
                nack->delivery_count = rdbLoadLen(rdb, NULL);
                if (rioGetReadError(rdb)) {
                    rdbReportReadError("Stream PEL NACK loading failed.");
                    decrRefCount(o);
                    streamFreeNACK(nack);
                    return NULL;
                }
                if (!raxTryInsert(cgroup->pel, rawid, sizeof(rawid), nack, NULL)) {
                    rdbReportCorruptRDB("Duplicated global PEL entry "
                                        "loading stream consumer group");
                    decrRefCount(o);
                    streamFreeNACK(nack);
                    return NULL;
                }
            }

            /* Now that we loaded our global PEL, we need to load the
             * consumers and their local PELs. */
            uint64_t consumers_num = rdbLoadLen(rdb, NULL);
            if (consumers_num == RDB_LENERR) {
                rdbReportReadError("Stream consumers num loading failed.");
                decrRefCount(o);
                return NULL;
            }
            while (consumers_num--) {
                sds cname = rdbGenericLoadStringObject(rdb, RDB_LOAD_SDS, NULL);
                if (cname == NULL) {
                    rdbReportReadError("Error reading the consumer name from Stream group.");
                    decrRefCount(o);
                    return NULL;
                }
                streamConsumer *consumer = streamCreateConsumer(cgroup, cname, NULL, 0, SCC_NO_NOTIFY | SCC_NO_DIRTIFY);
                sdsfree(cname);
                if (!consumer) {
                    rdbReportCorruptRDB("Duplicate stream consumer detected.");
                    decrRefCount(o);
                    return NULL;
                }

                consumer->seen_time = rdbLoadMillisecondTime(rdb, RDB_VERSION);
                if (rioGetReadError(rdb)) {
                    rdbReportReadError("Stream short read reading seen time.");
                    decrRefCount(o);
                    return NULL;
                }

                if (rdbtype >= RDB_TYPE_STREAM_LISTPACKS_3) {
                    consumer->active_time = rdbLoadMillisecondTime(rdb, RDB_VERSION);
                    if (rioGetReadError(rdb)) {
                        rdbReportReadError("Stream short read reading active time.");
                        decrRefCount(o);
                        return NULL;
                    }
                } else {
                    /* That's the best estimate we got */
                    consumer->active_time = consumer->seen_time;
                }

                /* Load the PEL about entries owned by this specific
                 * consumer. */
                pel_size = rdbLoadLen(rdb, NULL);
                if (pel_size == RDB_LENERR) {
                    rdbReportReadError("Stream consumer PEL num loading failed.");
                    decrRefCount(o);
                    return NULL;
                }
                while (pel_size--) {
                    unsigned char rawid[sizeof(streamID)];
                    if (rioRead(rdb, rawid, sizeof(rawid)) == 0) {
                        rdbReportReadError("Stream short read reading PEL streamID.");
                        decrRefCount(o);
                        return NULL;
                    }
                    void *result;
                    if (!raxFind(cgroup->pel, rawid, sizeof(rawid), &result)) {
                        rdbReportCorruptRDB("Consumer entry not found in "
                                            "group global PEL");
                        decrRefCount(o);
                        return NULL;
                    }
                    streamNACK *nack = result;

                    /* Set the NACK consumer, that was left to NULL when
                     * loading the global PEL. Then set the same shared
                     * NACK structure also in the consumer-specific PEL. */
                    if (nack->consumer && nack->consumer != consumer) {
                        rdbReportCorruptRDB("NACK already assigned to a different consumer, "
                                            "shared NACKs across consumers are not valid");
                        decrRefCount(o);
                        return NULL;
                    }
                    nack->consumer = consumer;
                    if (!raxTryInsert(consumer->pel, rawid, sizeof(rawid), nack, NULL)) {
                        rdbReportCorruptRDB("Duplicated consumer PEL entry "
                                            " loading a stream consumer "
                                            "group");
                        decrRefCount(o);
                        return NULL;
                    }
                }
            }

            /* Redis type 27 (v5) appends a per-group NACK zone here: a count,
             * then that many 16-byte stream IDs. Each names a global-PEL entry
             * that has no consumer owner. Valkey cannot represent an unowned
             * pending entry, so assign each one to the placeholder consumer
             * (see rdbLogReassignedRedisStreamNackZone) before the
             * owner-assigned check below. The count is not used to size any
             * allocation. */
            if (redis_stream_v5) {
                /* Redis writes this count as an unencoded length. Reject an
                 * encoded marker so it cannot be misread as a small count that
                 * silently skips the zone. */
                int nacked_encoded;
                uint64_t nacked_count;
                if (rdbLoadLenByRef(rdb, &nacked_encoded, &nacked_count) == -1) {
                    rdbReportReadError("Redis stream NACK zone count loading failed.");
                    decrRefCount(o);
                    return NULL;
                }
                if (nacked_encoded) {
                    rdbReportCorruptRDB("Invalid Redis stream NACK zone count");
                    decrRefCount(o);
                    return NULL;
                }
                streamConsumer *nack_owner = NULL;
                while (nacked_count--) {
                    unsigned char rawid[sizeof(streamID)];
                    if (rioRead(rdb, rawid, sizeof(rawid)) == 0) {
                        rdbReportReadError("Redis stream NACK zone entry ID loading failed.");
                        decrRefCount(o);
                        return NULL;
                    }
                    void *result;
                    if (!raxFind(cgroup->pel, rawid, sizeof(rawid), &result)) {
                        rdbReportCorruptRDB("Redis stream NACK zone entry not found "
                                            "in group global PEL");
                        decrRefCount(o);
                        return NULL;
                    }
                    streamNACK *nack = result;
                    if (nack->consumer != NULL) {
                        rdbReportCorruptRDB("Redis stream NACK zone entry already "
                                            "has a consumer");
                        decrRefCount(o);
                        return NULL;
                    }
                    if (nack_owner == NULL) {
                        /* Created only for a non-empty NACK zone. Never reuse
                         * a consumer loaded from the RDB: its owner could
                         * receive these entries as its own history, and
                         * deleting it would drop them. If the name is taken,
                         * append the first free numeric suffix. */
                        sds owner_name = sdsnew(RDB_REDIS_NACK_ZONE_CONSUMER);
                        for (unsigned long suffix = 1; streamLookupConsumer(cgroup, owner_name); suffix++) {
                            sdsclear(owner_name);
                            owner_name = sdscatprintf(owner_name, RDB_REDIS_NACK_ZONE_CONSUMER "-%lu", suffix);
                        }
                        nack_owner = streamCreateConsumer(cgroup, owner_name, NULL, 0,
                                                          SCC_NO_NOTIFY | SCC_NO_DIRTIFY);
                        sdsfree(owner_name);
                    }
                    /* A repeated ID is caught above: its consumer is now set. */
                    nack->consumer = nack_owner;
                    raxInsert(nack_owner->pel, rawid, sizeof(rawid), nack, NULL);
                    nack_reassigned_entries++;
                }
            }

            /* Verify that each PEL eventually got a consumer assigned to it. */
            raxIterator ri_cg_pel;
            raxStart(&ri_cg_pel, cgroup->pel);
            raxSeek(&ri_cg_pel, "^", NULL, 0);
            while (raxNext(&ri_cg_pel)) {
                streamNACK *nack = ri_cg_pel.data;
                if (!nack->consumer) {
                    raxStop(&ri_cg_pel);
                    rdbReportCorruptRDB("Stream CG PEL entry without consumer");
                    decrRefCount(o);
                    return NULL;
                }
            }
            raxStop(&ri_cg_pel);
        }
        if (redis_foreign_stream) {
            bool discarded;
            /* The parser reports a read error or corruption at the point of
             * failure, matching the rest of the stream loader. */
            if (rdbLoadRedisStreamIdmp(rdb, &discarded) != C_OK) {
                decrRefCount(o);
                return NULL;
            }
            if (discarded) {
                if (idmp_discarded) {
                    *idmp_discarded = true;
                } else {
                    if (rdbCheckMode || rdb_stream_idmp_discarded_count < 10) {
                        rdbLogDiscardedRedisStreamIdmp(key);
                    }
                    if (!rdbCheckMode) rdb_stream_idmp_discarded_count++;
                }
            }
        }
        if (redis_stream_v5 && nack_reassigned_entries) {
            if (nack_reassigned) {
                *nack_reassigned = nack_reassigned_entries;
            } else {
                if (rdbCheckMode || rdb_stream_nack_reassigned_count < 10) {
                    rdbLogReassignedRedisStreamNackZone(key, nack_reassigned_entries);
                }
                if (!rdbCheckMode) rdb_stream_nack_reassigned_count++;
            }
        }
    } else if (rdbtype == RDB_TYPE_MODULE_PRE_GA) {
        rdbReportCorruptRDB("Pre-release module format not supported");
        return NULL;
    } else if (rdbtype == RDB_TYPE_MODULE_2) {
        uint64_t moduleid = rdbLoadLen(rdb, NULL);
        if (rioGetReadError(rdb)) {
            rdbReportReadError("Short read module id");
            return NULL;
        }
        moduleType *mt = moduleTypeLookupModuleByID(moduleid);

        if (rdbCheckMode) {
            char name[10];
            moduleTypeNameByID(name, moduleid);
            return rdbLoadCheckModuleValue(rdb, name);
        }

        if (mt == NULL) {
            char name[10];
            moduleTypeNameByID(name, moduleid);
            rdbReportCorruptRDB("The RDB file contains module data I can't load: no matching module type '%s'", name);
            return NULL;
        }
        ValkeyModuleIO io;
        robj keyobj;
        initStaticStringObject(keyobj, key);
        moduleInitIOContext(&io, mt, rdb, &keyobj, dbid);
        /* Call the rdb_load method of the module providing the 10 bit
         * encoding version in the lower 10 bits of the module ID. */
        void *ptr = mt->rdb_load(&io, moduleid & 1023);
        if (io.ctx) {
            moduleFreeContext(io.ctx);
            zfree(io.ctx);
        }

        /* Module v2 serialization has an EOF mark at the end. */
        uint64_t eof = rdbLoadLen(rdb, NULL);
        if (eof == RDB_LENERR) {
            if (ptr) {
                o = createModuleObject(mt, ptr); /* creating just in order to easily destroy */
                decrRefCount(o);
            }
            return NULL;
        }
        if (eof != RDB_MODULE_OPCODE_EOF) {
            rdbReportCorruptRDB("The RDB file contains module data for the module '%s' that is not terminated by "
                                "the proper module value EOF marker",
                                moduleTypeModuleName(mt));
            if (ptr) {
                o = createModuleObject(mt, ptr); /* creating just in order to easily destroy */
                decrRefCount(o);
            }
            return NULL;
        }

        if (ptr == NULL) {
            rdbReportCorruptRDB("The RDB file contains module data for the module type '%s', that the responsible "
                                "module is not able to load. Check for modules log above for additional clues.",
                                moduleTypeModuleName(mt));
            return NULL;
        }
        o = createModuleObject(mt, ptr);
    } else if (server.rdb_version_check == RDB_VERSION_CHECK_RELAXED) {
        /* Future or foreign type. Don't report it as an internal error. */
        if (error) *error = RDB_LOAD_ERR_UNKNOWN_TYPE;
        return NULL;
    } else {
        rdbReportReadError("Unknown RDB encoding type %d", rdbtype);
        return NULL;
    }
    if (error) *error = 0;
    return o;

emptykey:
    if (error) *error = RDB_LOAD_ERR_EMPTY_KEY;
    return NULL;
}

/* Mark that we are loading in the global state and set up the fields
 * needed to provide loading stats. */
void startLoading(size_t size, int rdbflags, int async) {
    /* Load the DB */
    server.loading = 1;
    if (async == 1) server.async_loading = 1;
    server.loading_start_time = time(NULL);
    server.loading_loaded_bytes = 0;
    server.loading_total_bytes = size;
    server.loading_rdb_used_mem = 0;
    server.rdb_last_load_keys_expired = 0;
    server.rdb_last_load_keys_loaded = 0;
    blockingOperationStarts();

    /* Cleanup slot migrations (we need a clean state for the incoming load) */
    clusterCleanSlotImportsBeforeLoad();

    /* Fire the loading modules start event. */
    int subevent;
    if (rdbflags & RDBFLAGS_AOF_PREAMBLE)
        subevent = VALKEYMODULE_SUBEVENT_LOADING_AOF_START;
    else if (rdbflags & RDBFLAGS_REPLICATION)
        subevent = VALKEYMODULE_SUBEVENT_LOADING_REPL_START;
    else
        subevent = VALKEYMODULE_SUBEVENT_LOADING_RDB_START;
    moduleFireServerEvent(VALKEYMODULE_EVENT_LOADING, subevent, NULL);
}

/* Mark that we are loading in the global state and set up the fields
 * needed to provide loading stats.
 * 'filename' is optional and used for rdb-check on error */
void startLoadingFile(size_t size, char *filename, int rdbflags) {
    rdbFileBeingLoaded = filename;
    startLoading(size, rdbflags, 0);
}

/* Refresh the absolute loading progress info */
void loadingAbsProgress(off_t pos) {
    server.loading_loaded_bytes = pos;
    if (server.stat_peak_memory < zmalloc_used_memory()) server.stat_peak_memory = zmalloc_used_memory();
}

/* Refresh the incremental loading progress info */
void loadingIncrProgress(off_t size) {
    server.loading_loaded_bytes += size;
    if (server.stat_peak_memory < zmalloc_used_memory()) server.stat_peak_memory = zmalloc_used_memory();
}

/* Update the file name currently being loaded */
void updateLoadingFileName(char *filename) {
    rdbFileBeingLoaded = filename;
}

/* Loading finished */
void stopLoading(int success) {
    server.loading = 0;
    server.async_loading = 0;
    blockingOperationEnds();
    rdbFileBeingLoaded = NULL;

    /* Fire the loading modules end event. */
    moduleFireServerEvent(VALKEYMODULE_EVENT_LOADING,
                          success ? VALKEYMODULE_SUBEVENT_LOADING_ENDED : VALKEYMODULE_SUBEVENT_LOADING_FAILED, NULL);
}

void startSaving(int rdbflags) {
    /* Fire the persistence modules start event. */
    int subevent;
    if (rdbflags & RDBFLAGS_AOF_PREAMBLE) {
        if (getpid() != server.pid) {
            subevent = VALKEYMODULE_SUBEVENT_PERSISTENCE_AOF_START;
        } else {
            subevent = VALKEYMODULE_SUBEVENT_PERSISTENCE_SYNC_AOF_START;
        }
    } else {
        if (getpid() != server.pid || (rdbflags & RDBFLAGS_FORKLESS_SAVE)) {
            subevent = VALKEYMODULE_SUBEVENT_PERSISTENCE_RDB_START;
        } else {
            subevent = VALKEYMODULE_SUBEVENT_PERSISTENCE_SYNC_RDB_START;
        }
    }
    moduleFireServerEvent(VALKEYMODULE_EVENT_PERSISTENCE, subevent, NULL);
}

void stopSaving(int success) {
    /* Fire the persistence modules end event. */
    moduleFireServerEvent(VALKEYMODULE_EVENT_PERSISTENCE,
                          success ? VALKEYMODULE_SUBEVENT_PERSISTENCE_ENDED : VALKEYMODULE_SUBEVENT_PERSISTENCE_FAILED,
                          NULL);
}

/* Track loading progress in order to serve client's from time to time
   and if needed calculate rdb checksum  */
void rdbLoadProgressCallback(rio *r, const void *buf, size_t len) {
    if ((server.rdb_checksum || (r->flags & RIO_FLAG_AOF_INTEGRITY)) && !(r->flags & RIO_FLAG_SKIP_RDB_CHECKSUM))
        rioGenericUpdateChecksum(r, buf, len);

    /* Event scheduling uses decoded (logical) bytes so that
     * processEventsWhileBlocked() fires based on actual parsing work, even
     * when the stream reader is draining its internal decompressed buffer
     * without advancing the transport position. */
    off_t decoded_pos = (off_t)(r->processed_bytes + len);

    if (server.loading_process_events_interval_bytes &&
        decoded_pos / server.loading_process_events_interval_bytes >
            (off_t)r->processed_bytes / server.loading_process_events_interval_bytes) {
        /* Progress reporting uses transport bytes for decompression paths so the
         * loading percentage stays consistent with the file size passed to
         * startLoadingFile(); plain paths report decoded bytes. */
        off_t report_pos = r->stream_reader ? rioTell(r) : decoded_pos;
        if (server.primary_host && server.repl_state == REPL_STATE_TRANSFER) replicationSendNewlineToPrimary();
        loadingAbsProgress(report_pos);
        processEventsWhileBlocked();
        processModuleLoadingProgressEvent(0);
    }
    /* Dual-channel loads on the rdb channel before REPL_STATE_TRANSFER, so count those bytes too. */
    if ((server.repl_state == REPL_STATE_TRANSFER || server.repl_rdb_channel_state == REPL_DUAL_CHANNEL_RDB_LOAD) &&
        rioCheckType(r) == RIO_TYPE_CONN) {
        /* The stream reader accounts encoded bytes in rdbStreamReadRaw(). */
        if (!r->stream_reader) {
            server.stat_net_repl_input_bytes += len;
        }
    }
}

bool rdbRioHasCorruptCompressedInput(rio *rdb) {
    /* rdbLoadRio also accepts raw rios, for example AOF preamble loads. */
    if (!rdb->stream_reader) return false;
    return rdb->stream_reader->error_kind == STREAM_READER_ERROR_CORRUPT;
}

bool rdbRioHasInternalStreamReaderError(rio *rdb) {
    if (!rdb->stream_reader) return false;
    return rdb->stream_reader->error_kind == STREAM_READER_ERROR_INTERNAL;
}

static ssize_t rdbStreamReadRaw(void *ctx, void *buf, size_t len) {
    rio *rdb = ctx;
    ssize_t nread = rioReadRawPartial(rdb, buf, len);
    if (nread > 0 && rioCheckType(rdb) == RIO_TYPE_CONN &&
        (server.repl_state == REPL_STATE_TRANSFER ||
         server.repl_rdb_channel_state == REPL_DUAL_CHANNEL_RDB_LOAD)) {
        server.stat_net_repl_input_bytes += nread;
    }
    return nread;
}

rdbStreamReaderInitResult rdbInitStreamReader(rio *rdb,
                                              streamReader *reader,
                                              bool skip_codec_checksum_validation,
                                              compressionAlgo *algo) {
    streamReaderConfig cfg = {
        .allow_passthrough = true,
        .skip_codec_checksum_validation = skip_codec_checksum_validation,
        .buffer_size = STREAM_READER_BUFFER_SIZE_DEFAULT,
        /* A file is fully present, so a short frame there is corruption. */
        .eof_mid_frame_is_truncation = (rioCheckType(rdb) == RIO_TYPE_CONN),
    };
    compressionAlgo detected_algo = ALGO_NONE;

    if (algo) *algo = ALGO_NONE;
    if (streamReaderInit(reader, &cfg, rdbStreamReadRaw, rdb, &detected_algo) == C_ERR) {
        streamReaderErrorKind error_kind = reader->error_kind;
        streamReaderFree(reader);
        return error_kind == STREAM_READER_ERROR_INCOMPATIBLE
                   ? RDB_STREAM_READER_INIT_INCOMPATIBLE
                   : RDB_STREAM_READER_INIT_ERROR;
    }

    if (detected_algo == ALGO_NONE && rioCheckType(rdb) == RIO_TYPE_FILE) {
        size_t probe_len = reader->probe.header_len;
        off_t rewind_len = (off_t)probe_len;

        /* File-backed RDB loads can replay the probe through the native rio
         * path. This keeps plain RDBs out of the stream-reader passthrough
         * path while retaining it for sources that cannot be rewound. */
        if ((size_t)rewind_len == probe_len &&
            probe_len <= rdb->stream_processed_bytes &&
            rioFileRewind(rdb, rewind_len)) {
            rdb->stream_processed_bytes -= probe_len;
        } else {
            rioAttachStreamReader(rdb, reader);
        }
    } else {
        rioAttachStreamReader(rdb, reader);
    }

    if (detected_algo != ALGO_NONE) {
        rdb->flags |= RIO_FLAG_STREAMING_COMPRESSION | RIO_FLAG_SKIP_RDB_CHECKSUM;
        if (algo) *algo = detected_algo;
    }
    return RDB_STREAM_READER_INIT_OK;
}

void rdbFreeStreamReader(rio *rdb, streamReader *reader) {
    rioDetachStreamReader(rdb);
    rdb->flags &= ~RIO_FLAG_STREAMING_COMPRESSION;
    streamReaderFree(reader);
}

/* Load a plain or VCS-wrapped RDB from 'rdb'. For file-backed input, the stream
 * must be positioned at the RDB start. The initial probe is rewound for plain
 * files so they use the native rio path; non-rewindable plain input continues
 * through the stream-reader passthrough path, while compressed input is decoded
 * through the attached stream reader.
 *
 * On success, file-backed input is left exactly after the complete RDB. The
 * compressed reader limits source reads to the codec's input_hint so it does
 * not consume trailing data, allowing callers to continue with content such as
 * an old-style AOF tail. */
int rdbLoadRioWithLoadingCtx(rio *rdb,
                             int rdbflags,
                             rdbSaveInfo *rsi,
                             rdbLoadingCtx *rdb_loading_ctx,
                             const char *filename) {
    streamReader stream_reader;
    compressionAlgo compression_algo = ALGO_NONE;
    int retval;

    /* AOF integrity relies on the checksum of the preamble, even if rdbchecksum is disabled. */
    if (server.aof_integrity_check && (rdbflags & RDBFLAGS_AOF_PREAMBLE)) rdb->flags |= RIO_FLAG_AOF_INTEGRITY;
    bool skip_codec_checksum_validation =
        (rdb->flags & RIO_FLAG_SKIP_RDB_CHECKSUM) ||
        !(server.rdb_checksum || (rdb->flags & RIO_FLAG_AOF_INTEGRITY)) ||
        server.skip_checksum_validation;
    rdbStreamReaderInitResult init_rc =
        rdbInitStreamReader(rdb, &stream_reader, skip_codec_checksum_validation, &compression_algo);
    if (init_rc == RDB_STREAM_READER_INIT_INCOMPATIBLE) {
        serverLog(LL_WARNING,
                  "Invalid or unsupported RDB stream envelope from %s. "
                  "The input may require a Valkey version with streaming RDB "
                  "compression support.",
                  filename);
        return RDB_INCOMPATIBLE;
    }
    if (init_rc == RDB_STREAM_READER_INIT_ERROR) {
        serverLog(LL_WARNING, "Failed to initialize RDB stream reader for %s", filename);
        return RDB_FAILED;
    }

    if (rdb->flags & RIO_FLAG_STREAMING_COMPRESSION) {
        serverLog(LL_NOTICE, "Loading compressed RDB (algo=%s) from %s",
                  compressionAlgoName(compression_algo), filename);
    }

    rio *prev_rio = server.loading_rio;
    server.loading_rio = rdb;
    rdb_stream_idmp_discarded_count = 0;
    rdb_stream_nack_reassigned_count = 0;
    retval = rdbLoadRioInternal(rdb, rdbflags, rsi, rdb_loading_ctx);
    server.loading_rio = prev_rio;
    if (retval == RDB_OK && streamReaderFinish(&stream_reader) == C_ERR) {
        if (stream_reader.error_kind == STREAM_READER_ERROR_TRUNCATED) {
            serverLog(LL_WARNING, "Compressed RDB stream from %s was truncated", filename);
        } else if (stream_reader.error_kind == STREAM_READER_ERROR_CORRUPT) {
            /* Treat a corrupt frame end like mid-parse corruption via the fatal path. */
            rdbReportCorruptCompressedStream(filename);
        } else {
            serverLog(LL_WARNING, "Compressed RDB stream from %s did not end cleanly", filename);
        }
        retval = RDB_FAILED;
    }
    if (retval == RDB_OK &&
        compression_algo != ALGO_NONE &&
        rioCheckType(rdb) == RIO_TYPE_CONN &&
        rdb->io.conn.read_limit != 0 &&
        rdb->io.conn.read_so_far != rdb->io.conn.read_limit) {
        serverLog(LL_WARNING,
                  "Compressed RDB stream from %s ended before the announced "
                  "transfer size; got %llu of %llu bytes",
                  filename,
                  (unsigned long long)rdb->io.conn.read_so_far,
                  (unsigned long long)rdb->io.conn.read_limit);
        retval = RDB_FAILED;
    }

    rdbFreeStreamReader(rdb, &stream_reader);
    return retval;
}

/* Load a plain or VCS-wrapped RDB, auto-detecting whole-stream compression.
 * The filename is used only for diagnostic messages. */
int rdbLoadRio(rio *rdb, int rdbflags, rdbSaveInfo *rsi, const char *filename) {
    functionsLibCtx *functions_lib_ctx = functionsLibCtxGetCurrent();
    rdbLoadingCtx loading_ctx = {.dbarray = server.db, .functions_lib_ctx = functions_lib_ctx};
    return rdbLoadRioWithLoadingCtx(rdb, rdbflags, rsi, &loading_ctx, filename);
}

/* Save the given functions_ctx to the rdb.
 * The err output parameter is optional and will be set with relevant error
 * message on failure, it is the caller responsibility to free the error
 * message on failure.
 *
 * The lib_ctx argument is also optional. If NULL is given, only verify rdb
 * structure without performing the actual functions loading.
 *
 * The timeout is in milliseconds, 0 means no limit. */
int rdbFunctionLoad(rio *rdb, int ver, functionsLibCtx *lib_ctx, int rdbflags, size_t timeout, sds *err) {
    UNUSED(ver);
    sds error = NULL;
    sds final_payload = NULL;
    int res = C_ERR;
    if (!(final_payload = rdbGenericLoadStringObject(rdb, RDB_LOAD_SDS, NULL))) {
        error = sdsnew("Failed loading library payload");
        goto done;
    }

    if (lib_ctx) {
        sds library_name = NULL;
        if (!(library_name =
                  functionsCreateWithLibraryCtx(final_payload, rdbflags & RDBFLAGS_ALLOW_DUP, &error, lib_ctx, timeout))) {
            if (!error) {
                error = sdsnew("Failed creating the library");
            }
            goto done;
        }
        sdsfree(library_name);
    }

    res = C_OK;

done:
    if (final_payload) sdsfree(final_payload);
    if (error) {
        if (err) {
            *err = error;
        } else {
            serverLog(LL_WARNING, "Failed creating function, %s", error);
            sdsfree(error);
        }
    }
    return res;
}

/* Adapts rioRead to the read_fn signature used by parseRespCommandFromReader. */
size_t rdbRioReader(void *ctx, void *buf, size_t len) {
    return rioRead((rio *)ctx, buf, len);
}

/* Adapts rioRead to the readline_fn signature used by parseRespCommandFromReader:
 * like fgets, reads up to and including '\n', one byte at a time. */
char *rdbRioReadLine(void *ctx, char *buf, int size) {
    int pos = 0;
    while (pos < size - 1) {
        if (rioRead((rio *)ctx, buf + pos, 1) == 0) break;
        if (buf[pos++] == '\n') break;
    }
    if (pos == 0) return NULL;
    buf[pos] = '\0';
    return buf;
}

/* Load an RDB file from the rio stream 'rdb'. We return one of the following:
 * - RDB_OK On success
 * - RDB_INCOMPATIBLE If the RDB has an invalid signature or version
 * - RDB_FAILED in all other failure cases
 * The rdb_loading_ctx argument holds objects to which the rdb will be loaded to,
 * currently it only allow to set db object and functionLibCtx to which the data
 * will be loaded (in the future it might contains more such objects). */
static int rdbLoadRioInternal(rio *rdb, int rdbflags, rdbSaveInfo *rsi, rdbLoadingCtx *rdb_loading_ctx) {
    uint64_t dbid = 0;
    int type, rdbver;
    uint64_t db_size = 0, expires_size = 0;
    int should_expand_db = 0;
    char buf[1024];
    int error;
    long long empty_keys_skipped = 0;
    long long rdb_last_load_all_fields_expired = 0;
    bool is_valkey_magic = false, is_redis_magic = false;
    int ret; /* set by each exit path, returned at the shared cleanup label */

    rdb->update_cksum = rdbLoadProgressCallback;
    rdb->max_processing_chunk = server.loading_process_events_interval_bytes;
    if (rioRead(rdb, buf, 9) == 0) goto eoferr;
    buf[9] = '\0';
    if (memcmp(buf, "REDIS0", 6) == 0) {
        is_redis_magic = true;
    } else if (memcmp(buf, "VALKEY", 6) == 0) {
        is_valkey_magic = true;
    } else {
        serverLog(LL_WARNING, "Wrong signature trying to load DB from file: %.9s", buf);
        /* Signal to terminate the rdbLoad without clearing existing data */
        return RDB_INCOMPATIBLE;
    }
    rdbver = atoi(buf + 6);
    if (!rdbIsVersionAccepted(rdbver, is_valkey_magic, is_redis_magic)) {
        serverLog(LL_WARNING, "Can't handle RDB format version %d", rdbver);
        return RDB_INCOMPATIBLE;
    }

    /* Only empty data if RDBFLAGS_EMPTY_DATA is set */
    if (rdbflags & RDBFLAGS_EMPTY_DATA) {
        int empty_db_flags = server.repl_replica_lazy_flush ? EMPTYDB_ASYNC : EMPTYDB_NO_FLAGS;
        serverLog(LL_NOTICE, "RDB signature and version check passed. Flushing old data");
        emptyData(-1, empty_db_flags, replicationEmptyDbCallback);

        /* functionsLibCtx is cleared when we call emptyData, reinitialize here. */
        rdb_loading_ctx->functions_lib_ctx = functionsLibCtxGetCurrent();
    }

    serverDb *db = createDatabaseInArrayIfNeeded(rdb_loading_ctx->dbarray, 0);

    /* Key-specific attributes, set by opcodes before the key type. */
    long long lru_idle = -1, lfu_freq = -1, expiretime = -1, now = mstime();

    while (1) {
        sds key;
        robj *val;

        /* Read type. */
        if ((type = rdbLoadType(rdb)) == -1) goto eoferr;

        /* Safeguard for unknown foreign opcode interpretations. */
        if (is_redis_magic && type >= RDB_FOREIGN_TYPE_MIN && type <= RDB_FOREIGN_TYPE_MAX &&
            !rdbIsSupportedForeignType(rdbver, type)) {
            serverLog(LL_WARNING, "Can't handle foreign type or opcode %d in RDB with version %d",
                      type, rdbver);
            goto loaderr;
        }

        /* Inline replication commands run on load. The opcode is honored on any
         * RDB 81 or newer load, but loadCommandFromArgv only runs the embedded command if it is
         * a write command or one that may replicate (e.g. PUBLISH, EVAL). This
         * prevents a crafted RDB from invoking arbitrary commands through the
         * fake client, which bypasses ACL checks. */
        if (type == RDB_OPCODE_UPDATE) {
            if (rdbver < 81) {
                serverLog(LL_WARNING, "Opcode %d requires RDB version 81 or newer", type);
                goto loaderr;
            }
            if (rdb_loading_ctx->dbarray != server.db) {
                serverLog(LL_WARNING, "Inline RDB commands are not supported with swapdb loading");
                goto loaderr;
            }
            robj **argv = NULL;
            int argc = 0;
            respParseResult pr = parseRespCommandFromReader(rdbRioReader, rdbRioReadLine, rdb, &argc, &argv);
            if (pr == RESP_PARSE_EOF) goto eoferr;
            if (pr == RESP_PARSE_FMTERR) goto inlinefmterr;
            if (pr == RESP_PARSE_OOM) goto inlineoomerr;

            /* Create the fake client the first time we see an inline command,
             * then reuse it. Most loads have no inline commands, so we avoid
             * making one until it is actually needed. */
            if (rdb_loading_ctx->update_client == NULL) {
                rdb_loading_ctx->update_client = createAOFClient();
            }
            client *fakeClient = rdb_loading_ctx->update_client;

            fakeClient->db = db;
            sds err = NULL;
            int load_cmd_ret = loadCommandFromArgv(fakeClient, argv, argc, LOAD_CMD_SOURCE_INLINE_REPL, &err);
            /* FUNCTION FLUSH and FUNCTION RESTORE FLUSH replace the current ctx. */
            rdb_loading_ctx->functions_lib_ctx = functionsLibCtxGetCurrent();
            /* On an unknown or invalid command, stop the load. Skipping it
             * would leave this replica with different data than the primary. */
            if (load_cmd_ret != LOAD_CMD_OK) {
                serverLog(LL_WARNING, "Error applying inline command from RDB stream: %s", err);
                sdsfree(err);
                /* loadCommandFromArgv already freed argv via the fake client. */
                goto loaderr;
            }
            fakeClient->cmd = NULL;
            /* argv was freed by loadCommandFromArgv (through the fake client). */
            continue;
        }

        /* Handle special types. */
        if (type == RDB_OPCODE_EXPIRETIME) {
            /* EXPIRETIME: load an expire associated with the next key
             * to load. Note that after loading an expire we need to
             * load the actual type, and continue. */
            expiretime = rdbLoadTime(rdb);
            expiretime *= 1000;
            if (rioGetReadError(rdb)) goto eoferr;
            continue; /* Read next opcode. */
        } else if (type == RDB_OPCODE_EXPIRETIME_MS) {
            /* EXPIRETIME_MS: milliseconds precision expire times introduced
             * with RDB v3. Like EXPIRETIME but no with more precision. */
            expiretime = rdbLoadMillisecondTime(rdb, rdbver);
            if (rioGetReadError(rdb)) goto eoferr;
            continue; /* Read next opcode. */
        } else if (type == RDB_OPCODE_FREQ) {
            /* FREQ: LFU frequency. */
            uint8_t byte;
            if (rioRead(rdb, &byte, 1) == 0) goto eoferr;
            lfu_freq = byte;
            continue; /* Read next opcode. */
        } else if (type == RDB_OPCODE_IDLE) {
            /* IDLE: LRU idle time. */
            uint64_t qword;
            if ((qword = rdbLoadLen(rdb, NULL)) == RDB_LENERR) goto eoferr;
            lru_idle = qword;
            continue; /* Read next opcode. */
        } else if (type == RDB_OPCODE_EOF) {
            /* EOF: End of file, exit the main loop. */
            break;
        } else if (type == RDB_OPCODE_SELECTDB) {
            /* SELECTDB: Select the specified database. */
            if ((dbid = rdbLoadLen(rdb, NULL)) == RDB_LENERR) goto eoferr;
            if (dbid >= (unsigned)server.dbnum) {
                serverLog(LL_WARNING,
                          "FATAL: Data file was created with a %s server configured to handle "
                          "more than %d databases. Exiting\n",
                          SERVER_TITLE, server.dbnum);
                exit(1);
            }
            db = createDatabaseInArrayIfNeeded(rdb_loading_ctx->dbarray, dbid);
            continue; /* Read next opcode. */
        } else if (type == RDB_OPCODE_RESIZEDB) {
            /* RESIZEDB: Hint about the size of the keys in the currently
             * selected data base, in order to avoid useless rehashing. */
            if ((db_size = rdbLoadLen(rdb, NULL)) == RDB_LENERR) goto eoferr;
            if ((expires_size = rdbLoadLen(rdb, NULL)) == RDB_LENERR) goto eoferr;
            should_expand_db = 1;
            continue; /* Read next opcode. */
        } else if (type == RDB_OPCODE_SLOT_INFO) {
            /* RDB slot info size annotations used in pre-8.0 and foreign RDB.
             * See the aux field "slot-info". */
            uint64_t slot_id, slot_size, expires_slot_size;
            if ((slot_id = rdbLoadLen(rdb, NULL)) == RDB_LENERR) goto eoferr;
            if ((slot_size = rdbLoadLen(rdb, NULL)) == RDB_LENERR) goto eoferr;
            if ((expires_slot_size = rdbLoadLen(rdb, NULL)) == RDB_LENERR) goto eoferr;
            if (server.cluster_enabled && slot_id < CLUSTER_SLOTS) {
                if (slot_size) kvstoreHashtableExpand(db->keys, slot_id, slot_size);
                if (expires_slot_size) kvstoreHashtableExpand(db->expires, slot_id, expires_slot_size);
                should_expand_db = 0;
            }
            continue; /* Read next opcode. */
        } else if (type == RDB_OPCODE_SLOT_IMPORT) {
            if (clusterRDBLoadSlotImport(rdb, rdb_loading_ctx->dbarray) == C_ERR) goto eoferr;
            continue; /* Read next opcode. */
        } else if (type == RDB_OPCODE_AUX) {
            /* AUX: generic string-string fields. Use to add state to RDB
             * which is backward compatible. Implementations of RDB loading
             * are required to skip AUX fields they don't understand.
             *
             * An AUX field is composed of two strings: key and value. */
            robj *auxkey, *auxval;
            if ((auxkey = rdbLoadStringObject(rdb)) == NULL) goto eoferr;
            if ((auxval = rdbLoadStringObject(rdb)) == NULL) {
                decrRefCount(auxkey);
                goto eoferr;
            }

            if (((char *)objectGetVal(auxkey))[0] == '%') {
                /* All the fields with a name staring with '%' are considered
                 * information fields and are logged at startup with a log
                 * level of NOTICE. */
                serverLog(LL_NOTICE, "RDB '%s': %s", (char *)objectGetVal(auxkey), (char *)objectGetVal(auxval));
            } else if (!strcasecmp(objectGetVal(auxkey), "repl-stream-db")) {
                if (rsi) rsi->repl_stream_db = atoi(objectGetVal(auxval));
            } else if (!strcasecmp(objectGetVal(auxkey), "repl-id")) {
                if (rsi && sdslen(objectGetVal(auxval)) == CONFIG_RUN_ID_SIZE) {
                    memcpy(rsi->repl_id, objectGetVal(auxval), CONFIG_RUN_ID_SIZE + 1);
                    rsi->repl_id_is_set = 1;
                }
            } else if (!strcasecmp(objectGetVal(auxkey), "repl-offset")) {
                if (rsi) rsi->repl_offset = strtoll(objectGetVal(auxval), NULL, 10);
            } else if (!strcasecmp(objectGetVal(auxkey), "lua")) {
                /* Won't load the script back in memory anymore. */
            } else if (!strcasecmp(objectGetVal(auxkey), "redis-ver")) {
                serverLog(LL_NOTICE, "Loading RDB produced by Redis version %s", (char *)objectGetVal(auxval));
            } else if (!strcasecmp(objectGetVal(auxkey), "valkey-ver")) {
                serverLog(LL_NOTICE, "Loading RDB produced by Valkey version %s", (char *)objectGetVal(auxval));
            } else if (!strcasecmp(objectGetVal(auxkey), "ctime")) {
                time_t age = time(NULL) - strtol(objectGetVal(auxval), NULL, 10);
                if (age < 0) age = 0;
                serverLog(LL_NOTICE, "RDB age %ld seconds", (unsigned long)age);
            } else if (!strcasecmp(objectGetVal(auxkey), "used-mem")) {
                long long usedmem = strtoll(objectGetVal(auxval), NULL, 10);
                serverLog(LL_NOTICE, "RDB memory usage when created %.2f Mb", (double)usedmem / (1024 * 1024));
                server.loading_rdb_used_mem = usedmem;
            } else if (!strcasecmp(objectGetVal(auxkey), "aof-preamble")) {
                long long haspreamble = strtoll(objectGetVal(auxval), NULL, 10);
                if (haspreamble) serverLog(LL_NOTICE, "RDB has an AOF tail");
            } else if (!strcasecmp(objectGetVal(auxkey), "aof-base")) {
                long long isbase = strtoll(objectGetVal(auxval), NULL, 10);
                if (isbase) serverLog(LL_NOTICE, "RDB is base AOF");
            } else if (!strcasecmp(objectGetVal(auxkey), "redis-bits")) {
                /* Just ignored. */
            } else if (!strcasecmp(objectGetVal(auxkey), "slot-info")) {
                int slot_id;
                unsigned long slot_size = 0, expires_slot_size = 0, keys_with_volatile_items_slot_size = 0;
                /* Try to parse the slot information. In case the number of parsed arguments is smaller than expected
                 * we'll fail the RDB load. The use of sscanf was originally introduced in 8.0 to allow extending
                 * the optional saved slot information in future versions without having to bump the rdb version.
                 * This implementation should work in both upgrade and downgrade scenarios.
                 * In case of upgrade, missing data will just be ignored an untouched by sscanf.
                 * In case of relaxed rdb downgrade, trailing unknown data will simply be ignored.
                 * The verification only verifies we read the fields known to exist when we first introduced the slot-info AUX field,
                 * which are the slot number, number of keys in slot and the number of volatile keys. */
                if (sscanf(objectGetVal(auxval), "%i,%lu,%lu,%lu",
                           &slot_id, &slot_size, &expires_slot_size,
                           &keys_with_volatile_items_slot_size) < 3) {
                    decrRefCount(auxkey);
                    decrRefCount(auxval);
                    goto eoferr;
                }

                if (server.cluster_enabled && slot_id >= 0 && slot_id < CLUSTER_SLOTS) {
                    /* In cluster mode we resize individual slot specific dictionaries based on the number of keys that
                     * slot holds. */
                    if (slot_size) kvstoreHashtableExpand(db->keys, slot_id, slot_size);
                    if (expires_slot_size) kvstoreHashtableExpand(db->expires, slot_id, expires_slot_size);
                    if (keys_with_volatile_items_slot_size) {
                        kvstoreHashtableExpand(db->keys_with_volatile_items,
                                               slot_id,
                                               keys_with_volatile_items_slot_size);
                    }
                    should_expand_db = 0;
                }
            } else {
                /* Check if this is a dynamic aux field */
                int handled = 0;
                if (rdbAuxFields != NULL) {
                    dictEntry *de = dictFind(rdbAuxFields, objectGetVal(auxkey));
                    if (de != NULL) {
                        handled = 1;
                        rdbAuxFieldCodec *codec = (rdbAuxFieldCodec *)dictGetVal(de);
                        if (codec->decoder(rdbflags, objectGetVal(auxval)) == C_ERR) {
                            decrRefCount(auxkey);
                            decrRefCount(auxval);
                            goto eoferr;
                        }
                    }
                }

                if (!handled) {
                    /* We ignore fields we don't understand, as by AUX field
                     * contract. */
                    serverLog(LL_DEBUG, "Unrecognized RDB AUX field: '%s'", (char *)objectGetVal(auxkey));
                }
            }

            decrRefCount(auxkey);
            decrRefCount(auxval);
            continue; /* Read type again. */
        } else if (type == RDB_OPCODE_MODULE_AUX) {
            /* Load module data that is not related to the server key space.
             * Such data can be potentially be stored both before and after the
             * RDB keys-values section. */
            uint64_t moduleid = rdbLoadLen(rdb, NULL);
            int when_opcode = rdbLoadLen(rdb, NULL);
            int when = rdbLoadLen(rdb, NULL);
            if (rioGetReadError(rdb)) goto eoferr;
            if (when_opcode != RDB_MODULE_OPCODE_UINT) {
                rdbReportReadError("bad when_opcode");
                goto eoferr;
            }
            moduleType *mt = moduleTypeLookupModuleByID(moduleid);
            char name[10];
            moduleTypeNameByID(name, moduleid);

            if (!rdbCheckMode && mt == NULL) {
                /* Unknown module. */
                serverLog(LL_WARNING, "The RDB file contains AUX module data I can't load: no matching module '%s'",
                          name);
                exit(1);
            } else if (!rdbCheckMode && mt != NULL) {
                if (!mt->aux_load) {
                    /* Module doesn't support AUX. */
                    serverLog(LL_WARNING,
                              "The RDB file contains module AUX data, but the module '%s' doesn't seem to support it.",
                              name);
                    exit(1);
                }

                ValkeyModuleIO io;
                moduleInitIOContext(&io, mt, rdb, NULL, -1);
                /* Call the rdb_load method of the module providing the 10 bit
                 * encoding version in the lower 10 bits of the module ID. */
                int rc = mt->aux_load(&io, moduleid & 1023, when);
                if (io.ctx) {
                    moduleFreeContext(io.ctx);
                    zfree(io.ctx);
                }
                if (rc != VALKEYMODULE_OK || io.error) {
                    moduleTypeNameByID(name, moduleid);
                    serverLog(LL_WARNING,
                              "The RDB file contains module AUX data for the module type '%s', that the responsible "
                              "module is not able to load. Check for modules log above for additional clues.",
                              name);
                    goto eoferr;
                }
                uint64_t eof = rdbLoadLen(rdb, NULL);
                if (eof != RDB_MODULE_OPCODE_EOF) {
                    serverLog(LL_WARNING,
                              "The RDB file contains module AUX data for the module '%s' that is not terminated by the "
                              "proper module value EOF marker",
                              name);
                    goto eoferr;
                }
                continue;
            } else {
                /* RDB check mode. */
                robj *aux = rdbLoadCheckModuleValue(rdb, name);
                decrRefCount(aux);
                continue; /* Read next opcode. */
            }
        } else if (type == RDB_OPCODE_FUNCTION_PRE_GA) {
            rdbReportCorruptRDB("Pre-release function format not supported.");
            exit(1);
        } else if (type == RDB_OPCODE_FUNCTION2) {
            sds err = NULL;
            if (rdbFunctionLoad(rdb, rdbver, rdb_loading_ctx->functions_lib_ctx, rdbflags, 0, &err) != C_OK) {
                serverLog(LL_WARNING, "Failed loading library, %s", err);
                sdsfree(err);
                goto eoferr;
            }
            continue;
        }

        /* If there is no slot info, it means that it's either not cluster mode or we are trying to load legacy RDB
         * file. In this case we want to estimate number of keys per slot and resize accordingly. */
        if (should_expand_db) {
            dbExpand(db, db_size, 0);
            dbExpandExpires(db, expires_size, 0);
            should_expand_db = 0;
        }

        /* Read key */
        if ((key = rdbGenericLoadStringObject(rdb, RDB_LOAD_SDS, NULL)) == NULL) goto eoferr;
        /* Read value */
        val = rdbLoadObject(type, is_redis_magic ? rdbver : 0, rdb, key, db->id, &error, rdbflags, now, NULL, NULL);

        /* Check if the key already expired. This function is used when loading
         * an RDB file from disk, either at startup, or when an RDB was
         * received from the primary. In the latter case, the primary is
         * responsible for key expiry. If we would expire keys here, the
         * snapshot taken by the primary may not be reflected on the replica.
         * Similarly, if the base AOF is RDB format, we want to load all
         * the keys they are, since the log of operations in the incr AOF
         * is assumed to work in the exact keyspace state. */
        if (val == NULL) {
            /* Since we used to have bug that could lead to empty keys
             * (See #8453), we rather not fail when empty key is encountered
             * in an RDB file, instead we will silently discard it and
             * continue loading. */
            if (error == RDB_LOAD_ERR_EMPTY_KEY) {
                if (empty_keys_skipped++ < 10) {
                    if (server.hide_user_data_from_log) {
                        serverLog(LL_NOTICE, "rdbLoadObject skipping empty key");
                    } else {
                        serverLog(LL_NOTICE, "rdbLoadObject skipping empty key: %s", key);
                    }
                }
                sdsfree(key);
            } else if (error == RDB_LOAD_ERR_UNKNOWN_TYPE) {
                sdsfree(key);
                serverLog(LL_WARNING, "Unknown type or opcode when loading DB. Unrecoverable error, aborting now.");
                goto loaderr;
            } else if (error == RDB_LOAD_ERR_ALL_ITEMS_EXPIRED) {
                rdb_last_load_all_fields_expired++;
                sdsfree(key);
            } else {
                sdsfree(key);
                goto eoferr;
            }
        } else if (expiretime < -1 ||
                   (iAmPrimary() && !(rdbflags & RDBFLAGS_AOF_PREAMBLE) && expiretime != -1 && expiretime < now)) {
            /* A negative expire is dropped on every node, not just a primary,
             * since active expire asserts that expire times are non-negative. */
            if (rdbflags & RDBFLAGS_FEED_REPL) {
                /* Caller should have created replication backlog,
                 * and now this path only works when rebooting,
                 * so we don't have replicas yet. */
                serverAssert(server.repl_backlog != NULL && listLength(server.replicas) == 0);
                robj keyobj;
                initStaticStringObject(keyobj, key);
                robj *argv[2];
                argv[0] = server.lazyfree_lazy_expire ? shared.unlink : shared.del;
                argv[1] = &keyobj;
                replicationFeedReplicas(dbid, argv, 2);
            }
            sdsfree(key);
            decrRefCount(val);
            server.rdb_last_load_keys_expired++;
        } else {
            robj keyobj;
            initStaticStringObject(keyobj, key);

            /* Add the new object in the hash table */
            int added = dbAddRDBLoad(db, key, &val);
            server.rdb_last_load_keys_loaded++;
            if (!added) {
                if (rdbflags & RDBFLAGS_ALLOW_DUP) {
                    /* This flag is useful for DEBUG RELOAD special modes.
                     * When it's set we allow new keys to replace the current
                     * keys with the same name. */
                    dbSyncDelete(db, &keyobj);
                    added = dbAddRDBLoad(db, key, &val);
                    serverAssert(added);
                } else {
                    if (server.hide_user_data_from_log) {
                        serverLog(LL_WARNING, "RDB has duplicated key in DB %d", db->id);
                    } else {
                        serverLog(LL_WARNING, "RDB has duplicated key '%s' in DB %d", key, db->id);
                    }
                    serverPanic("Duplicated key found in RDB file");
                }
            }

            /* Set the expire time if needed */
            if (expiretime != -1) {
                val = setExpire(NULL, db, &keyobj, expiretime);
            }

            /* Set usage information (for eviction). */
            objectSetLRUOrLFU(val, lfu_freq, lru_idle);

            /* call key space notification on key loaded for modules only */
            moduleNotifyKeyspaceEvent(NOTIFY_LOADED, "loaded", &keyobj, db->id);

            /* Release key (sds), dictEntry stores a copy of it in embedded data */
            sdsfree(key);
        }

        /* Loading the database more slowly is useful in order to test
         * certain edge cases. */
        if (server.key_load_delay) debugDelay(server.key_load_delay);

        /* Reset the state that is key-specified and is populated by
         * opcodes before the key, so that we start from scratch again. */
        expiretime = -1;
        lfu_freq = -1;
        lru_idle = -1;
    }
    /* Verify the checksum if RDB version is >= 5 */
    if (rdbver >= 5) {
        uint64_t cksum, expected = rdb->cksum;

        if (rioRead(rdb, &cksum, 8) == 0) goto eoferr;
        if (rdb->flags & RIO_FLAG_STREAMING_COMPRESSION) {
            serverLog(LL_NOTICE, "Logical RDB CRC64 skipped for streaming-compressed input.");
        } else if ((server.rdb_checksum || (rdb->flags & RIO_FLAG_AOF_INTEGRITY)) && !server.skip_checksum_validation) {
            memrev64ifbe(&cksum);
            if (rdb->flags & RIO_FLAG_SKIP_RDB_CHECKSUM) {
                serverLog(LL_NOTICE, "RDB file was saved with checksum disabled: skipped checksum for this transfer");
            } else if (cksum == 0 && !(rdbflags & RDBFLAGS_AOF_INTEGRITY)) {
                serverLog(LL_NOTICE, "RDB file was saved with checksum disabled: no check performed.");
            } else if (cksum != expected) {
                serverLog(LL_WARNING,
                          "Wrong RDB checksum expected: (%llx) but "
                          "got (%llx). Aborting now.",
                          (unsigned long long)expected, (unsigned long long)cksum);
                rdbReportCorruptRDB("RDB CRC error");
                goto loaderr;
            }
        }
    }

    /* The progress callback runs after each read, so a cancel can land on the
     * last read of the load, which then succeeds. The load is still cancelled. */
    if (rioGetAsyncCloseError(rdb)) goto eoferr;

    if (empty_keys_skipped) {
        serverLog(LL_NOTICE, "Done loading RDB, keys loaded: %lld, keys expired: %lld, empty keys skipped: %lld, all fields expired hashes: %lld.",
                  server.rdb_last_load_keys_loaded, server.rdb_last_load_keys_expired, empty_keys_skipped, rdb_last_load_all_fields_expired);
    } else {
        serverLog(LL_NOTICE, "Done loading RDB, keys loaded: %lld, keys expired: %lld, all fields expired hashes: %lld.",
                  server.rdb_last_load_keys_loaded, server.rdb_last_load_keys_expired, rdb_last_load_all_fields_expired);
    }
    if (rdb_stream_idmp_discarded_count) {
        serverLog(LL_NOTICE,
                  "Done loading RDB, discarded %llu Redis stream IDMP states.",
                  rdb_stream_idmp_discarded_count);
    }
    if (rdb_stream_nack_reassigned_count) {
        serverLog(LL_NOTICE,
                  "Done loading RDB, assigned unowned pending entries to placeholder "
                  "consumer '" RDB_REDIS_NACK_ZONE_CONSUMER "' in %llu Redis streams.",
                  rdb_stream_nack_reassigned_count);
    }
    ret = RDB_OK;
    goto cleanup;

    /* Common failure exit for direct failure paths, so none of them leak the
     * inline-command fake client. Falls through to the shared cleanup below. */
loaderr:
    ret = RDB_FAILED;
    goto cleanup;

inlinefmterr:
    serverLog(LL_WARNING, "Malformed inline replication command in RDB");
    goto loaderr;

inlineoomerr:
    serverLog(LL_WARNING, "Out of memory reading inline replication command in RDB");
    goto loaderr;

    /* Unexpected end of file is handled here calling rdbReportReadError():
     * this will in turn either abort the server in most cases, or if we are loading
     * the RDB file from a socket during initial SYNC (diskless replica mode),
     * we'll report the error to the caller, so that we can retry. */
eoferr:
    ret = RDB_FAILED;
    if (rioGetAsyncCloseError(rdb)) {
        /* The load was cancelled on purpose (rioCloseASAP), for example because
         * the replication link was lost. The input is not truncated or corrupt,
         * so return the failure to the caller without reporting it. */
        serverLog(LL_WARNING, "RDB load aborted because the replication link was lost.");
        goto cleanup;
    }
    if (rdbRioHasInternalStreamReaderError(rdb)) {
        serverLog(LL_WARNING, "Internal error while decoding streaming-compressed RDB input. Aborting now.");
        rdbReportReadError("Internal error decoding compressed RDB stream");
        goto cleanup;
    }
    if (rdbRioHasCorruptCompressedInput(rdb)) {
        serverLog(LL_WARNING, "Corrupt streaming-compressed RDB input. Unrecoverable error, aborting now.");
        rdbReportCorruptRDB("Corrupt compressed RDB stream");
        goto cleanup;
    }
    serverLog(LL_WARNING, "Short read or OOM loading DB. Unrecoverable error, aborting now.");
    rdbReportReadError("Unexpected EOF reading RDB file");
    /* fall through */

cleanup:
    /* Single exit: free the inline-command fake client (if one was created) and
     * return the result code set by the path that jumped here. */
    if (rdb_loading_ctx->update_client) {
        freeClient(rdb_loading_ctx->update_client);
        rdb_loading_ctx->update_client = NULL;
    }
    return ret;
}

/* Like rdbLoadRio() but takes a filename instead of a rio stream. The
 * filename is open for reading and a rio stream object created in order
 * to do the actual loading. Moreover the ETA displayed in the INFO
 * output is initialized and finalized.
 *
 * If you pass an 'rsi' structure initialized with RDB_SAVE_INFO_INIT, the
 * loading code will fill the information fields in the structure. */
int rdbLoad(char *filename, rdbSaveInfo *rsi, int rdbflags) {
    FILE *fp;
    rio rdb;
    int retval = RDB_FAILED;
    struct stat sb;
    int rdb_fd;

    fp = fopen(filename, "r");
    if (fp == NULL) {
        if (errno == ENOENT) return RDB_NOT_EXIST;

        serverLog(LL_WARNING, "Fatal error: can't open the RDB file %s for reading: %s", filename, strerror(errno));
        return RDB_FAILED;
    }

    if (fstat(fileno(fp), &sb) == -1) sb.st_size = 0;

    startLoadingFile(sb.st_size, filename, rdbflags);
    rioInitWithFile(&rdb, fp);
    rioSetFileBuffer(&rdb, RIO_FILE_BUFFER_SIZE);

    retval = rdbLoadRio(&rdb, rdbflags, rsi, filename);

    rioReleaseFileBuffer(&rdb);
    fclose(fp);
    stopLoading(retval == RDB_OK);
    /* Reclaim the cache backed by rdb */
    if (retval == RDB_OK && !(rdbflags & RDBFLAGS_KEEP_CACHE)) {
        /* TODO: maybe we could combine the fopen and open into one in the future */
        rdb_fd = open(filename, O_RDONLY);
        if (rdb_fd >= 0) bioCreateCloseJob(rdb_fd, 0, 1);
    }

    return retval;
}

/* A background saving child (BGSAVE) terminated its work. Handle this.
 * This function covers the case of actual BGSAVEs. */
static void backgroundSaveDoneHandlerDisk(int exitcode, int bysignal, time_t save_end) {
    if (!bysignal) {
        if (exitcode == 0) {
            serverLog(LL_NOTICE, "Background saving terminated with success");
        } else {
            serverLog(LL_WARNING, "Background saving error");
        }
        rdbRecordEndMetrics(RDB_BGSAVE_TYPE_FORK, (exitcode == 0) ? C_OK : C_ERR, save_end);
    } else {
        mstime_t latency;

        serverLog(LL_WARNING, "Background saving terminated by signal %d", bysignal);
        latencyStartMonitor(latency);
        rdbRemoveTempFile(server.child_pid, 0);
        latencyEndMonitor(latency);
        latencyAddSampleIfNeeded("rdb-unlink-temp-file", latency);
        latencyTraceIfNeeded(rdb, rdb_unlink_temp_file, latency);
        /* SIGUSR1 is whitelisted, so we have a way to kill a child without
         * triggering an error condition. */
        if (bysignal != SIGUSR1) rdbRecordEndMetrics(RDB_BGSAVE_TYPE_FORK, C_ERR, save_end);
    }
}

/* A background saving child (BGSAVE) terminated its work. Handle this.
 * This function covers the case of RDB -> Replicas socket transfers for
 * diskless replication. */
static void backgroundSaveDoneHandlerSocket(int exitcode, int bysignal) {
    if (!bysignal && exitcode == 0) {
        serverLog(LL_NOTICE, "Background RDB transfer terminated with success");
    } else if (!bysignal && exitcode != 0) {
        serverLog(LL_WARNING, "Background RDB transfer error");
    } else {
        serverLog(LL_WARNING, "Background RDB transfer terminated by signal %d", bysignal);
    }
    if (server.rdb_child_exit_pipe != -1) close(server.rdb_child_exit_pipe);
    if (server.rdb_pipe_read > 0) {
        aeDeleteFileEvent(server.el, server.rdb_pipe_read, AE_READABLE);
        close(server.rdb_pipe_read);
    }
    server.rdb_child_exit_pipe = -1;
    server.rdb_pipe_read = -1;
    zfree(server.rdb_pipe_conns);
    server.rdb_pipe_conns = NULL;
    server.rdb_pipe_numconns = 0;
    server.rdb_pipe_numconns_writing = 0;
    zfree(server.rdb_pipe_buff);
    server.rdb_pipe_buff = NULL;
    server.rdb_pipe_bufflen = 0;
}

/* When a background RDB saving/transfer terminates, call the right handler. */
void backgroundSaveDoneHandler(int exitcode, int bysignal) {
    int type = server.rdb_write_target;
    time_t save_end = time(NULL);

    switch (server.rdb_write_target) {
    case RDB_WRITE_TARGET_DISK: backgroundSaveDoneHandlerDisk(exitcode, bysignal, save_end); break;
    case RDB_WRITE_TARGET_SOCKET: backgroundSaveDoneHandlerSocket(exitcode, bysignal); break;
    default: serverPanic("Unknown RDB child type."); break;
    }

    rdbClearSaveState(save_end);
    server.rdb_child_sync_algo = ALGO_NONE;

    /* Possibly there are replicas waiting for a BGSAVE in order to be served
     * (the first stage of SYNC is a bulk transfer of dump.rdb) */
    updateReplicasWaitingBgsave((!bysignal && exitcode == 0) ? C_OK : C_ERR, type);
}

/* Kill the RDB saving child using SIGUSR1 (so that the parent will know
 * the child did not exit for an error, but because we wanted), and performs
 * the cleanup needed. */
void killRDBChild(void) {
    /* No rdb child? return. */
    if (server.child_type != CHILD_TYPE_RDB) return;
    serverLog(LL_NOTICE, "Killing running RDB child: %ld", (long)server.child_pid);

    kill(server.child_pid, SIGUSR1);
    /* Because we are not using here waitpid (like we have in killAppendOnlyChild
     * and TerminateModuleForkChild), all the cleanup operations is done by
     * checkChildrenDone, that later will find that the process killed.
     * This includes:
     * - resetChildState
     * - rdbRemoveTempFile */
}

/* Spawn an RDB child that writes the RDB to the sockets of the replicas
 * that are currently in REPLICA_STATE_WAIT_BGSAVE_START state. */
int rdbSaveToReplicasSockets(int req, int rdbver, compressionAlgo compr, rdbSaveInfo *rsi) {
    listNode *ln;
    listIter li;
    pid_t childpid;
    int pipefds[2], rdb_pipe_write = -1, safe_to_exit_pipe = -1;
    int dual_channel = (req & REPLICA_REQ_RDB_CHANNEL);

    if (hasActiveChildProcess()) return C_ERR;
    serverAssert(server.rdb_pipe_read == -1 && server.rdb_child_exit_pipe == -1);

    /* Even if the previous fork child exited, don't start a new one until we
     * drained the pipe. */
    if (server.rdb_pipe_conns) return C_ERR;

    if (!dual_channel) {
        /* Before to fork, create a pipe that is used to transfer the rdb bytes to
         * the parent, we can't let it write directly to the sockets, since in case
         * of TLS we must let the parent handle a continuous TLS state when the
         * child terminates and parent takes over. */
        if (anetPipe(pipefds, O_NONBLOCK, 0) == -1) return C_ERR;
        server.rdb_pipe_read = pipefds[0]; /* read end */
        rdb_pipe_write = pipefds[1];       /* write end */

        /* create another pipe that is used by the parent to signal to the child
         * that it can exit. */
        if (anetPipe(pipefds, 0, 0) == -1) {
            close(rdb_pipe_write);
            close(server.rdb_pipe_read);
            return C_ERR;
        }
        safe_to_exit_pipe = pipefds[0];          /* read end */
        server.rdb_child_exit_pipe = pipefds[1]; /* write end */
    }
    /*
     * For replicas with repl_state == REPLICA_STATE_WAIT_BGSAVE_END and replica_req == req:
     * Check replica capabilities, if every replica supports skipping RDB checksum, primary should also skip checksum.
     * Otherwise, use checksum for this RDB transfer.
     */
    int skip_rdb_checksum = 1;
    /* Collect the connections of the replicas we want to transfer
     * the RDB to, which are in WAIT_BGSAVE_START state. */
    int connsnum = 0;
    connection **conns = zmalloc(sizeof(connection *) * listLength(server.replicas));
    server.rdb_pipe_conns = NULL;
    if (!dual_channel) {
        server.rdb_pipe_conns = conns;
        server.rdb_pipe_numconns = 0;
        server.rdb_pipe_numconns_writing = 0;
    }
    /* Filter replica connections pending full sync. The caller has already set them
     * up for full resync (moving them to WAIT_BGSAVE_END); here we only wire each
     * connection for transfer. */
    listRewind(server.replicas, &li);
    while ((ln = listNext(&li))) {
        client *replica = ln->value;
        if (replica->repl_data->repl_state == REPLICA_STATE_WAIT_BGSAVE_END) {
            /* Check replica has the exact requirements */
            replCohortKey cohort_key = {req, rdbver, compr};
            if (!isReplicaInCohort(replica, &cohort_key)) continue;

            conns[connsnum++] = replica->conn;
            if (dual_channel) {
                connSendTimeout(replica->conn, server.repl_timeout * 1000);
                /* This replica uses diskless dual channel sync, hence we need
                 * to inform it with the save end offset.*/
                sendCurrentOffsetToReplica(replica, rsi->repl_stream_db);
                /* Make sure repl traffic is appended to the replication backlog */
                addRdbReplicaToPsyncWait(replica);
                /* Put the socket in blocking mode to simplify RDB transfer. */
                connBlock(replica->conn);
            } else {
                server.rdb_pipe_numconns++;
            }
        }

        // do not skip RDB checksum on the primary if connection doesn't have integrity check or if the replica doesn't support it
        if (!connIsIntegrityChecked(replica->conn) || !(replica->repl_data->replica_capa & REPLICA_CAPA_SKIP_RDB_CHECKSUM))
            skip_rdb_checksum = 0;
    }

    /* Create the child process. */
    if ((childpid = serverFork(CHILD_TYPE_RDB)) == 0) {
        /* Child */
        int retval, dummy;
        rio rdb;
        if (dual_channel) {
            rioInitWithConnset(&rdb, conns, connsnum);
        } else {
            rioInitWithFd(&rdb, rdb_pipe_write);
        }

        /* Close the reading part, so that if the parent crashes, the child will
         * get a write error and exit. */
        if (!dual_channel) close(server.rdb_pipe_read);
        if (strstr(server.exec_argv[0], "redis-server") != NULL) {
            serverSetProcTitle("redis-rdb-to-slaves");
        } else {
            serverSetProcTitle("valkey-rdb-to-replicas");
        }
        serverSetCpuAffinity(server.bgsave_cpulist);

        if (skip_rdb_checksum) rdb.flags |= RIO_FLAG_SKIP_RDB_CHECKSUM;

        retval = rdbSaveRioWithEOFMark(req, rdbver, &rdb, NULL, rsi, compr);
        if (retval == C_OK && rioFlush(&rdb) == 0) retval = C_ERR;

        if (retval == C_OK) {
            sendChildCowInfo(CHILD_INFO_TYPE_RDB_COW_SIZE, "RDB");
        }
        if (dual_channel) {
            /* Bytes actually written across all replica sockets: correct whether
             * or not compressed, and reported on both success and failure so a
             * mid-transfer failure still counts what went out. */
            sendChildInfoGeneric(CHILD_INFO_TYPE_REPL_OUTPUT_BYTES, 0, rdb.io.connset.net_output_bytes, -1, "RDB");
            rioFreeConnset(&rdb);
        } else {
            rioFreeFd(&rdb);
            /* wake up the reader, tell it we're done. */
            close(rdb_pipe_write);
            close(server.rdb_child_exit_pipe); /* close write end so that we can detect the close on the parent. */
        }
        zfree(conns);
        /* hold exit until the parent tells us it's safe. we're not expecting
         * to read anything, just get the error when the pipe is closed. */
        if (!dual_channel) dummy = read(safe_to_exit_pipe, pipefds, 1);
        UNUSED(dummy);
        exitFromChild((retval == C_OK) ? 0 : 1);
    } else {
        /* Parent */
        if (childpid == -1) {
            serverLog(LL_WARNING, "Can't save in background: fork: %s", strerror(errno));

            /* Undo the state change. The caller will perform cleanup on
             * all the replicas in BGSAVE_START state, but an early call to
             * replicationSetupReplicaForFullResync() turned it into BGSAVE_END */
            listRewind(server.replicas, &li);
            while ((ln = listNext(&li))) {
                client *replica = ln->value;
                if (replica->repl_data->repl_state == REPLICA_STATE_WAIT_BGSAVE_END) {
                    replica->repl_data->repl_state = REPLICA_STATE_WAIT_BGSAVE_START;
                }
            }
            if (!dual_channel) {
                close(rdb_pipe_write);
                close(server.rdb_pipe_read);
                close(server.rdb_child_exit_pipe);
            }
            zfree(conns);
            if (dual_channel) {
                closeChildInfoPipe();
            } else {
                server.rdb_pipe_conns = NULL;
                server.rdb_pipe_numconns = 0;
                server.rdb_pipe_numconns_writing = 0;
            }
        } else {
            serverLog(LL_NOTICE, "Background RDB transfer started by pid %ld to %s%s", (long)childpid,
                      dual_channel ? "direct socket to replica" : "pipe through parent process",
                      skip_rdb_checksum ? " while skipping RDB checksum for this transfer" : "");

            server.rdb_save_time_start = time(NULL);
            server.rdb_write_target = RDB_WRITE_TARGET_SOCKET;
            server.cur_bgsave_type = RDB_BGSAVE_TYPE_FORK;
            if (dual_channel) {
                /* For dual channel sync, the main process no longer requires these RDB connections. */
                zfree(conns);
            } else {
                close(rdb_pipe_write); /* close write in parent so that it can detect the close on the child. */
                if (aeCreateFileEvent(server.el, server.rdb_pipe_read, AE_READABLE, rdbPipeReadHandler, NULL) ==
                    AE_ERR) {
                    serverPanic("Unrecoverable error creating server.rdb_pipe_read file event.");
                }
            }
        }
        if (!dual_channel) close(safe_to_exit_pipe);
        return (childpid == -1) ? C_ERR : C_OK;
    }
    return C_OK; /* Unreached. */
}

void saveCommand(client *c) {
    if (isSaveInProgress()) {
        addReplyError(c, "Background save already in progress");
        return;
    }

    server.stat_rdb_saves++;

    rdbSaveInfo rsi, *rsiptr;
    rsiptr = rdbPopulateSaveInfo(&rsi);
    if (rdbSave(REPLICA_REQ_NONE, server.rdb_filename, rsiptr, RDBFLAGS_NONE) == C_OK) {
        addReply(c, shared.ok);
    } else {
        addReplyErrorObject(c, shared.err);
    }
}

/* BGSAVE [SCHEDULE] | BGSAVE CANCEL */
void bgsaveCommand(client *c) {
    int schedule = 0;

    /* BGSAVE can be invoked with the following options:
     * - CANCEL: terminates an in-progress or scheduled BGSAVE
     * - SCHEDULE: schedules a BGSAVE when an AOF rewrite is in progress.
     *             Instead of returning an error, the BGSAVE is scheduled to run
     *             when the AOF rewrite completes. */
    for (int i = 1; i < c->argc; i++) {
        char *arg = objectGetVal(c->argv[i]);
        if (!strcasecmp(arg, "schedule")) {
            schedule = 1;
        } else if (!strcasecmp(arg, "cancel")) {
            if (c->argc != 2) {
                addReplyError(c, "Cancel cannot be combined with other options");
                return;
            }
            /* Terminates an in progress BGSAVE */
            if (isForkBgsaveInProgress()) {
                /* There is an ongoing fork-based bgsave */
                serverLog(LL_NOTICE, "Background saving (fork) will be aborted due to user request");
                killRDBChild();
                addReplyStatus(c, "Background saving cancelled");
            } else if (isForklessSaveInProgress()) {
                /* There is an ongoing forkless save */
                serverLog(LL_NOTICE, "Background saving (forkless) will be aborted due to user request");
                forklessSaveCancel();
                addReplyStatus(c, "Background saving cancelled");
            } else if (server.rdb_bgsave_scheduled) {
                serverLog(LL_NOTICE, "Scheduled background saving will be cancelled due to user request");
                server.rdb_bgsave_scheduled = 0;
                addReplyStatus(c, "Scheduled background saving cancelled");
            } else {
                addReplyError(c, "Background saving is currently not in progress or scheduled");
            }
            return;
        } else {
            addReplyErrorObject(c, shared.syntaxerr);
            return;
        }
    }

    rdbSaveInfo rsi, *rsiptr;
    rsiptr = rdbPopulateSaveInfo(&rsi);

    if (isSaveInProgress()) {
        addReplyError(c, "Background save already in progress");
    } else if (hasActiveChildProcess() || server.in_exec) {
        if (schedule || server.in_exec) {
            /* The save method is chosen when the scheduled save starts. */
            server.rdb_bgsave_scheduled = 1;
            if (schedule) {
                serverLog(LL_NOTICE, "Background saving scheduled due to user request");
            } else {
                serverLog(LL_NOTICE, "Background saving scheduled to run after transaction execution");
            }
            addReplyStatus(c, "Background saving scheduled");
        } else {
            addReplyError(c, "Another child process is active (AOF?): can't BGSAVE right now. "
                             "Use BGSAVE SCHEDULE in order to schedule a BGSAVE whenever "
                             "possible.");
        }
    } else if (resolveBgsaveType() == RDB_BGSAVE_TYPE_FORKLESS) {
        if (forklessSaveToDisk(server.rdb_filename) == C_OK) {
            addReplyStatus(c, "Background saving started");
        } else {
            addReplyErrorObject(c, shared.err);
        }
    } else if (rdbSaveBackground(REPLICA_REQ_NONE, server.rdb_filename, rsiptr, RDBFLAGS_NONE) == C_OK) {
        addReplyStatus(c, "Background saving started");
    } else {
        addReplyErrorObject(c, shared.err);
    }
}

/* Populate the rdbSaveInfo structure used to persist the replication
 * information inside the RDB file. Currently the structure explicitly
 * contains just the currently selected DB from the primary stream, however
 * if the rdbSave*() family functions receive a NULL rsi structure also
 * the Replication ID/offset is not saved. The function populates 'rsi'
 * that is normally stack-allocated in the caller, returns the populated
 * pointer if the instance has a valid primary client; otherwise, NULL
 * is returned, and the RDB saving will not persist any replication related
 * information. */
rdbSaveInfo *rdbPopulateSaveInfo(rdbSaveInfo *rsi) {
    rdbSaveInfo rsi_init = RDB_SAVE_INFO_INIT;
    *rsi = rsi_init;

    /* If the instance is a primary, we can populate the replication info
     * only when repl_backlog is not NULL. If the repl_backlog is NULL,
     * it means that the instance isn't in any replication chains. In this
     * scenario the replication info is useless, because when a replica
     * connects to us, the NULL repl_backlog will trigger a full
     * synchronization, at the same time we will use a new replid and clear
     * replid2. */
    if (!server.primary_host && server.repl_backlog) {
        /* Note that when server.replicas_eldb is -1, it means that this primary
         * didn't apply any write commands after a full synchronization.
         * So we can let repl_stream_db be 0, this allows a restarted replica
         * to reload replication ID/offset, it's safe because the next write
         * command must generate a SELECT statement. */
        rsi->repl_stream_db = server.replicas_eldb == -1 ? 0 : server.replicas_eldb;
        return rsi;
    }

    /* If the instance is a replica we need a connected primary
     * in order to fetch the currently selected DB. */
    if (server.primary) {
        rsi->repl_stream_db = server.primary->db->id;
        return rsi;
    }

    /* If we have a cached primary we can use it in order to populate the
     * replication selected DB info inside the RDB file: the replica can
     * increment the primary_repl_offset only from data arriving from the
     * primary, so if we are disconnected the offset in the cached primary
     * is valid. */
    if (server.cached_primary) {
        rsi->repl_stream_db = server.cached_primary->db->id;
        return rsi;
    }

    /* During dual-channel replication, the RDB may finish loading before the
     * main channel establishes PSYNC. The replica has already adopted the
     * provisional primary's replication ID and offset, and its stream DB is
     * stored in repl_provisional_primary. */
    if (server.repl_rdb_channel_state == REPL_DUAL_CHANNEL_RDB_LOADED) {
        int dbid = server.repl_provisional_primary.dbid;
        rsi->repl_stream_db = (dbid >= 0 && dbid < server.dbnum) ? dbid : 0;
        return rsi;
    }
    return NULL;
}


/* Write RESIZEDB and slot-info size hints for a single database.
 * If include_importing is set, importing slot sizes are included (for fork-based save during migration).
 * Returns bytes written on success, -1 on error. */
ssize_t rdbSaveDbSizeHints(rio *rdb, serverDb *db, int include_importing) {
    ssize_t res, written = 0;

    unsigned long long db_size = kvstoreSize(db->keys);
    unsigned long long expires_size = kvstoreSize(db->expires);
    if (include_importing) {
        db_size += kvstoreImportingSize(db->keys);
        expires_size += kvstoreImportingSize(db->expires);
    }

    if ((res = rdbSaveType(rdb, RDB_OPCODE_RESIZEDB)) < 0) {
        serverLog(LL_WARNING, "rdbSaveDbSizeHints: error writing OPCODE_RESIZEDB");
        return -1;
    }
    written += res;
    if ((res = rdbSaveLen(rdb, db_size)) < 0) {
        serverLog(LL_WARNING, "rdbSaveDbSizeHints: error writing db_size");
        return -1;
    }
    written += res;
    if ((res = rdbSaveLen(rdb, expires_size)) < 0) {
        serverLog(LL_WARNING, "rdbSaveDbSizeHints: error writing expires_size");
        return -1;
    }
    written += res;

    if (server.cluster_enabled) {
        int slot = kvstoreGetFirstNonEmptyHashtableIndex(db->keys);
        while (slot != -1) {
            sds slot_info = sdscatprintf(sdsempty(), "%i,%lu,%lu,%lu", slot,
                                         kvstoreHashtableSize(db->keys, slot),
                                         kvstoreHashtableSize(db->expires, slot),
                                         kvstoreHashtableSize(db->keys_with_volatile_items, slot));
            if ((res = rdbSaveAuxFieldStrStr(rdb, "slot-info", slot_info)) < 0) {
                serverLog(LL_WARNING, "rdbSaveDbSizeHints: error writing slot-info for slot %d", slot);
                sdsfree(slot_info);
                return -1;
            }
            written += res;
            sdsfree(slot_info);
            slot = kvstoreGetNextNonEmptyHashtableIndex(db->keys, slot);
        }
    }

    return written;
}

/* Write the RDB header: magic string, aux fields, module aux (before RDB), and functions.
 * Returns C_OK on success, C_ERR on error. */
int rdbWriteHeader(rio *rdb, int req, int rdbver, int rdbflags, rdbSaveInfo *rsi) {
    char magic[10];
    if ((server.rdb_checksum || (server.aof_integrity_check && (rdbflags & RDBFLAGS_AOF_PREAMBLE))) &&
        !(rdb->flags & RIO_FLAG_SKIP_RDB_CHECKSUM)) {
        rdb->update_cksum = rioGenericUpdateChecksum;
    }

    const char *magic_prefix = rdbUseValkeyMagic(rdbver) ? "VALKEY" : "REDIS0";
    serverAssert(rdbver >= 0 && rdbver <= RDB_VERSION);
    snprintf(magic, sizeof(magic), "%s%03d", magic_prefix, rdbver);
    if (rdbWriteRaw(rdb, magic, 9) == -1) return C_ERR;
    if (rdbSaveInfoAuxFields(rdb, rdbflags, rsi) == -1) return C_ERR;
    if (!(req & REPLICA_REQ_RDB_EXCLUDE_DATA) && rdbSaveModulesAux(rdb, VALKEYMODULE_AUX_BEFORE_RDB) == -1) return C_ERR;
    /* Save functions */
    if (!(req & REPLICA_REQ_RDB_EXCLUDE_FUNCTIONS) && rdbSaveFunctions(rdb) == -1) return C_ERR;
    return C_OK;
}

/* Write the RDB footer: module aux (after RDB), EOF opcode, and checksum.
 * Returns C_OK on success, C_ERR on error. */
int rdbWriteFooter(rio *rdb, int req) {
    if (rdbWriteModulesAuxAfter(rdb, req) == C_ERR) return C_ERR;
    return rdbWriteEofAndChecksum(rdb);
}

/* Write the module AFTER_RDB aux fields (skipped when data is excluded). Module
 * callbacks run here, so this is main-thread only.
 * Returns C_OK on success, C_ERR on error. */
int rdbWriteModulesAuxAfter(rio *rdb, int req) {
    if (!(req & REPLICA_REQ_RDB_EXCLUDE_DATA) && rdbSaveModulesAux(rdb, VALKEYMODULE_AUX_AFTER_RDB) == -1)
        return C_ERR;
    return C_OK;
}

/* Write the EOF opcode and the running RDB checksum that terminate an RDB.
 * Returns C_OK on success, C_ERR on error. */
int rdbWriteEofAndChecksum(rio *rdb) {
    if (rdbSaveType(rdb, RDB_OPCODE_EOF) == -1) return C_ERR;
    /* RDB checksum field. It will be zero if checksum computation is disabled, the
     * loading code skips the check in this case. */
    uint64_t cksum = rdb->cksum;
    memrev64ifbe(&cksum);
    if (rioWrite(rdb, &cksum, 8) == 0) return C_ERR;
    return C_OK;
}

/* Common state updates when a background save starts. */
void rdbRecordStartMetrics(int bgsave_type, int write_target) {
    if (write_target == RDB_WRITE_TARGET_DISK) {
        server.dirty_before_bgsave = server.dirty;
        server.lastbgsave_try = time(NULL);
    }
    server.rdb_save_time_start = time(NULL);
    server.rdb_write_target = write_target;
    server.cur_bgsave_type = bgsave_type;
}

/* Reset save timing and target state. Called after any background save or
 * transfer completes, regardless of whether it was a persistence event. */
void rdbClearSaveState(time_t save_end) {
    server.rdb_save_time_last = save_end - server.rdb_save_time_start;
    server.rdb_save_time_start = -1;
    server.rdb_write_target = RDB_WRITE_TARGET_NONE;
    server.cur_bgsave_type = RDB_BGSAVE_TYPE_NONE;
}

/* Record persistence metrics when a background save completes. */
void rdbRecordEndMetrics(int bgsave_type, int status, time_t save_end) {
    server.lastbgsave_status = status;
    server.lastbgsave_type = bgsave_type;
    if (status == C_OK) {
        server.dirty = server.dirty - server.dirty_before_bgsave;
        server.lastsave = save_end;
    }
}
