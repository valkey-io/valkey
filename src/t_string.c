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

#include "server.h"
#include <math.h> /* isnan(), isinf() */
#include "memory_prefetch.h"
#include <float.h>

/* Forward declarations */
int getGenericCommand(client *c);

/*-----------------------------------------------------------------------------
 * String Commands
 *----------------------------------------------------------------------------*/

static int checkStringLength(client *c, long long size, long long append) {
    if (mustObeyClient(c)) return C_OK;
    /* 'uint64_t' cast is there just to prevent undefined behavior on overflow */
    long long total = (uint64_t)size + append;
    /* Test configured max-bulk-len representing a limit of the biggest string object,
     * and also test for overflow. */
    if (total > server.proto_max_bulk_len || total < size || total < append) {
        addReplyError(c, "string exceeds maximum allowed size (proto-max-bulk-len)");
        return C_ERR;
    }
    return C_OK;
}

/* Forward declaration */
static int getExpireMillisecondsOrReply(client *c, robj *expire, int flags, int unit, mstime_t *milliseconds);

/* The setGenericCommand() function implements the SET operation with different
 * options and variants. This function is called in order to implement the
 * following commands: SET, SETEX, PSETEX, SETNX, GETSET.
 *
 * 'flags' changes the behavior of the command (NX, XX or GET, see below).
 *
 * 'expire' represents an expire to set in the form of an Object as passed
 * by the user. It is interpreted according to the specified 'unit'.
 *
 * 'ok_reply' and 'abort_reply' is what the function will reply to the client
 * if the operation is performed, or when it is not because of NX or
 * XX flags.
 *
 * If ok_reply is NULL "+OK" is used.
 * If abort_reply is NULL, "$-1" is used. */
void setGenericCommand(client *c,
                       int flags,
                       robj *key,
                       robj *val,
                       robj *expire,
                       int unit,
                       robj *ok_reply,
                       robj *abort_reply,
                       robj *comparison,
                       int comparison_idx) {
    mstime_t milliseconds = 0; /* initialized to avoid any harmness warning */
    int found = 0;
    int setkey_flags = 0;

    if (expire && getExpireMillisecondsOrReply(c, expire, flags, unit, &milliseconds) != C_OK) {
        return;
    }

    if (flags & ARGS_SET_GET) {
        initDeferredReplyBuffer(c);
        if (getGenericCommand(c) == C_ERR) goto cleanup;
    }

    robj *existing_value = lookupKeyWrite(c->db, key);
    found = existing_value != NULL;

    /* Handle the IFEQ or IFNE conditional check */
    if (flags & ARGS_SET_IFEQ && found) {
        if (!(flags & ARGS_SET_GET) && checkType(c, existing_value, OBJ_STRING)) {
            goto cleanup;
        }

        if (compareStringObjects(existing_value, comparison) != 0) {
            if (!(flags & ARGS_SET_GET)) {
                addReply(c, abort_reply ? abort_reply : shared.null[c->resp]);
            }
            goto cleanup;
        }
    } else if (flags & ARGS_SET_IFEQ && !found) {
        if (!(flags & ARGS_SET_GET)) {
            addReply(c, abort_reply ? abort_reply : shared.null[c->resp]);
        }
        goto cleanup;
    } else if (flags & ARGS_SET_IFNE && found) {
        if (!(flags & ARGS_SET_GET) && checkType(c, existing_value, OBJ_STRING)) {
            goto cleanup;
        }

        if (compareStringObjects(existing_value, comparison) == 0) {
            if (!(flags & ARGS_SET_GET)) {
                addReply(c, abort_reply ? abort_reply : shared.null[c->resp]);
            }
            goto cleanup;
        }
    }

    if ((flags & ARGS_SET_NX && found) || (flags & ARGS_SET_XX && !found)) {
        if (!(flags & ARGS_SET_GET)) {
            addReply(c, abort_reply ? abort_reply : shared.null[c->resp]);
        }
        goto cleanup;
    }

    /* If the `milliseconds` have expired, then we don't need to set it into the
     * database, and then wait for the active expire to delete it, it is wasteful.
     * If the key already exists, delete it. */
    if (expire && checkAlreadyExpired(milliseconds)) {
        if (found) deleteExpiredKeyFromOverwriteAndPropagate(c, key);
        if (!(flags & ARGS_SET_GET)) addReply(c, shared.ok);
        goto cleanup;
    }

    /* When expire is not NULL, we avoid deleting the TTL so it can be updated later instead of being deleted and then
     * created again. */
    setkey_flags |= ((flags & ARGS_KEEPTTL) || expire) ? SETKEY_KEEPTTL : 0;
    setkey_flags |= found ? SETKEY_ALREADY_EXIST : SETKEY_DOESNT_EXIST;

    if (c->flag.argv_borrowed) {
        /* If the client does not own the argv, we need to ensure that the value
         * object is not released when adding it to the database. */
        incrRefCount(val);
    }
    setKey(c, c->db, key, &val, setkey_flags);
    if (expire) val = setExpire(c, c->db, key, milliseconds);

    /* By setting the reallocated value back into argv, we can avoid duplicating
     * a large string value when adding it to the db.
     * When the client does not own the argv array (VM_CallArgv borrowed it),
     * we must go through rewriteClientCommandArgument to get a new owned copy
     * instead of assigning directly into the borrowed array. */
    if (c->flag.argv_borrowed) {
        rewriteClientCommandArgument(c, (flags & ARGS_ARGV3) ? 3 : 2, val);
    } else {
        c->argv[(flags & ARGS_ARGV3) ? 3 : 2] = val;
        incrRefCount(val);
    }

    server.dirty++;
    notifyKeyspaceEvent(NOTIFY_STRING, "set", key, c->db->id);

    if (expire) {
        /* Propagate as SET Key Value PXAT millisecond-timestamp if there is
         * EX/PX/EXAT flag. */
        if (!(flags & ARGS_PXAT)) {
            robj *milliseconds_obj = createStringObjectFromLongLong(milliseconds);
            if (c->cmd->proc == setCommand && c->argc == 5) {
                /* If the command is in the form of "SET key value EX/PX/EXAT ttl",
                 * then we don't need to rewrite the entire command vector. */
                serverAssert(flags & (ARGS_EX | ARGS_PX | ARGS_EXAT));
                rewriteClientCommandArgument(c, 3, shared.pxat);
                rewriteClientCommandArgument(c, 4, milliseconds_obj);
            } else {
                rewriteClientCommandVector(c, 5, shared.set, key, val, shared.pxat, milliseconds_obj);
            }
            decrRefCount(milliseconds_obj);
        }
        notifyKeyspaceEvent(NOTIFY_GENERIC, "expire", key, c->db->id);
    }

    if (!(flags & ARGS_SET_GET)) {
        addReply(c, ok_reply ? ok_reply : shared.ok);
    }

    /* Propagate without the GET argument (Isn't needed if we had expire since in that case we completely re-written the
     * command argv) */
    if ((flags & ARGS_SET_GET) && !expire) {
        int argc = 0;
        int j;
        robj **argv = zmalloc((c->argc - 1) * sizeof(robj *));
        for (j = 0; j < c->argc; j++) {
            char *a = objectGetVal(c->argv[j]);
            /* Skip GET which may be repeated multiple times. The IFEQ/IFNE
             * comparison value is free-form and may itself spell GET. */
            if (j >= 3 && j != comparison_idx && (a[0] == 'g' || a[0] == 'G') && (a[1] == 'e' || a[1] == 'E') &&
                (a[2] == 't' || a[2] == 'T') && a[3] == '\0')
                continue;
            argv[argc++] = c->argv[j];
            incrRefCount(c->argv[j]);
        }
        replaceClientCommandVector(c, argc, argv);
    }

cleanup:
    commitDeferredReplyBuffer(c, 1);
}

/*
 * Extract the `expire` argument of a given GET/SET command as an absolute timestamp in milliseconds.
 *
 * "client" is the client that sent the `expire` argument.
 * "expire" is the `expire` argument to be extracted.
 * "flags" represents the behavior of the command (e.g. PX or EX).
 * "unit" is the original unit of the given `expire` argument (e.g. UNIT_SECONDS).
 * "milliseconds" is output argument.
 *
 * If return C_OK, "milliseconds" output argument will be set to the resulting absolute timestamp.
 * If return C_ERR, an error reply has been added to the given client.
 */
static int getExpireMillisecondsOrReply(client *c, robj *expire, int flags, int unit, mstime_t *milliseconds) {
    int ret = getLongLongFromObjectOrReply(c, expire, milliseconds, NULL);
    if (ret != C_OK) {
        return ret;
    }

    if (*milliseconds <= 0 || (unit == UNIT_SECONDS && *milliseconds > LLONG_MAX / 1000)) {
        /* Negative value provided or multiplication is gonna overflow. */
        addReplyErrorExpireTime(c);
        return C_ERR;
    }

    if (unit == UNIT_SECONDS) *milliseconds *= 1000;

    if ((flags & ARGS_PX) || (flags & ARGS_EX)) {
        /* Relative expire: check for overflow *before* adding the base time.
         * Signed overflow is undefined behavior in C, so we can't rely on the
         * wrapped result coming out negative. */
        mstime_t basetime = commandTimeSnapshot();
        if (*milliseconds > LLONG_MAX - basetime) {
            addReplyErrorExpireTime(c);
            return C_ERR;
        }
        *milliseconds += basetime;
    }

    return C_OK;
}

/* SET key value [NX | XX | IFEQ comparison-value] [GET]
 *     [EX seconds | PX milliseconds |
 *      EXAT seconds-timestamp | PXAT milliseconds-timestamp | KEEPTTL] */
void setCommand(client *c) {
    robj *expire = NULL;
    robj *comparison = NULL;
    int comparison_idx;
    int unit = UNIT_SECONDS;
    int flags = ARGS_NO_FLAGS;

    if (parseExtendedCommandArgumentsOrReply(c, COMMAND_SET, 3, c->argc, &flags, &unit, NULL, &expire, &comparison_idx, &comparison, NULL, NULL, NULL) != C_OK) {
        return;
    }

    if (!c->flag.argv_borrowed) {
        c->argv[2] = tryObjectEncoding(c->argv[2]);
    }
    setGenericCommand(c, flags, c->argv[1], c->argv[2], expire, unit, NULL, NULL, comparison, comparison_idx);
}

void setnxCommand(client *c) {
    if (!c->flag.argv_borrowed) c->argv[2] = tryObjectEncoding(c->argv[2]);
    setGenericCommand(c, ARGS_SET_NX, c->argv[1], c->argv[2], NULL, 0, shared.cone, shared.czero, NULL, -1);
}

void setexCommand(client *c) {
    if (!c->flag.argv_borrowed) c->argv[3] = tryObjectEncoding(c->argv[3]);
    setGenericCommand(c, ARGS_EX | ARGS_ARGV3, c->argv[1], c->argv[3], c->argv[2], UNIT_SECONDS, NULL, NULL, NULL, -1);
}

void psetexCommand(client *c) {
    if (!c->flag.argv_borrowed) c->argv[3] = tryObjectEncoding(c->argv[3]);
    setGenericCommand(c, ARGS_PX | ARGS_ARGV3, c->argv[1], c->argv[3], c->argv[2], UNIT_MILLISECONDS, NULL, NULL, NULL, -1);
}

/* Function handling DELEX key <IFEQ | IFNE> value */
void delexCommand(client *c) {
    int flags = ARGS_NO_FLAGS;
    robj *compare_val = NULL;
    robj *incrby_val = NULL;

    if (parseExtendedCommandArgumentsOrReply(
            c, COMMAND_DELEX, 2, c->argc,
            &flags, NULL, NULL, NULL, NULL, &compare_val, &incrby_val, NULL, NULL) != C_OK) {
        return;
    }

    delexGenericCommand(c, flags, compare_val);
}

/* DELIFEQ key value */
void delifeqCommand(client *c) {
    delexGenericCommand(c, ARGS_SET_IFEQ, c->argv[2]);
}

/* Implements DELEX and its conditional variants. */
void delexGenericCommand(client *c, int flag, robj *compare_value) {
    robj *o;
    if ((o = lookupKeyWriteOrReply(c, c->argv[1], shared.czero)) == NULL || checkType(c, o, OBJ_STRING)) return;

    if (flag & ARGS_SET_IFEQ) {
        if (compareStringObjects(o, compare_value) != 0) {
            addReply(c, shared.czero);
            return;
        }
    } else if (flag & ARGS_SET_IFNE) {
        if (compareStringObjects(o, compare_value) == 0) {
            addReply(c, shared.czero);
            return;
        }
    }
    serverAssert(dbSyncDelete(c->db, c->argv[1]));

    /* Propagate as DEL command */
    rewriteClientCommandVector(c, 2, shared.del, c->argv[1]);
    signalModifiedKey(c, c->db, c->argv[1]);
    notifyKeyspaceEvent(NOTIFY_GENERIC, "del", c->argv[1], c->db->id);
    server.dirty++;
    addReply(c, shared.cone);
}

int getGenericCommand(client *c) {
    robj *o;

    if ((o = lookupKeyReadOrReply(c, c->argv[1], shared.null[c->resp])) == NULL)
        return C_OK;

    if (checkType(c, o, OBJ_STRING)) {
        return C_ERR;
    }

    addReplyBulk(c, o);
    return C_OK;
}

void getCommand(client *c) {
    getGenericCommand(c);
}

/*
 * GETEX <key> [PERSIST][EX seconds][PX milliseconds][EXAT seconds-timestamp][PXAT milliseconds-timestamp]
 *
 * The getexCommand() function implements extended options and variants of the GET command. Unlike GET
 * command this command is not read-only.
 *
 * The default behavior when no options are specified is same as GET and does not alter any TTL.
 *
 * Only one of the below options can be used at a given time.
 *
 * 1. PERSIST removes any TTL associated with the key.
 * 2. EX Set expiry TTL in seconds.
 * 3. PX Set expiry TTL in milliseconds.
 * 4. EXAT Same like EX instead of specifying the number of seconds representing the TTL
 *      (time to live), it takes an absolute Unix timestamp
 * 5. PXAT Same like PX instead of specifying the number of milliseconds representing the TTL
 *      (time to live), it takes an absolute Unix timestamp
 *
 * Command would either return the bulk string, error or nil.
 */
void getexCommand(client *c) {
    robj *expire = NULL;
    int unit = UNIT_SECONDS;
    int flags = ARGS_NO_FLAGS;

    if (parseExtendedCommandArgumentsOrReply(c, COMMAND_GET, 2, c->argc, &flags, &unit, NULL, &expire, NULL, NULL, NULL, NULL, NULL) != C_OK) {
        return;
    }

    /* Validate the expiration time value first */
    mstime_t milliseconds = 0;
    if (expire && getExpireMillisecondsOrReply(c, expire, flags, unit, &milliseconds) != C_OK) {
        return;
    }

    robj *o;

    if ((o = lookupKeyReadOrReply(c, c->argv[1], shared.null[c->resp])) == NULL)
        return;

    if (checkType(c, o, OBJ_STRING)) {
        return;
    }

    initDeferredReplyBuffer(c);
    /* We need to do this before we expire the key or delete it */
    addReplyBulk(c, o);

    /* This command is never propagated as is. It is either propagated as PEXPIRE[AT],DEL,UNLINK or PERSIST.
     * This why it doesn't need special handling in feedAppendOnlyFile to convert relative expire time to absolute one. */
    if (((flags & ARGS_PXAT) || (flags & ARGS_EXAT)) && checkAlreadyExpired(milliseconds)) {
        /* When PXAT/EXAT absolute timestamp is specified, there can be a chance that timestamp
         * has already elapsed so delete the key in that case. */
        deleteExpiredKeyFromOverwriteAndPropagate(c, c->argv[1]);
    } else if (expire) {
        o = setExpire(c, c->db, c->argv[1], milliseconds);
        /* Propagate as PXEXPIREAT millisecond-timestamp if there is
         * EX/PX/EXAT/PXAT flag and the key has not expired. */
        robj *milliseconds_obj = createStringObjectFromLongLong(milliseconds);
        rewriteClientCommandVector(c, 3, shared.pexpireat, c->argv[1], milliseconds_obj);
        decrRefCount(milliseconds_obj);
        signalModifiedKey(c, c->db, c->argv[1]);
        notifyKeyspaceEvent(NOTIFY_GENERIC, "expire", c->argv[1], c->db->id);
        server.dirty++;
    } else if (flags & ARGS_PERSIST) {
        if (removeExpire(c->db, c->argv[1])) {
            signalModifiedKey(c, c->db, c->argv[1]);
            rewriteClientCommandVector(c, 2, shared.persist, c->argv[1]);
            notifyKeyspaceEvent(NOTIFY_GENERIC, "persist", c->argv[1], c->db->id);
            server.dirty++;
        }
    }
    commitDeferredReplyBuffer(c, 1);
}

void getdelCommand(client *c) {
    initDeferredReplyBuffer(c);

    /* GET: look up the key. If it does not exist, the null reply has already
     * been added, so there is nothing to delete and we can skip the DEL. */
    robj *o = lookupKeyReadOrReply(c, c->argv[1], shared.null[c->resp]);
    if (o == NULL) {
        commitDeferredReplyBuffer(c, 1);
        return;
    }
    if (checkType(c, o, OBJ_STRING)) return;
    addReplyBulk(c, o);

    /* DEL: delete the key we just read. */
    if (dbSyncDelete(c->db, c->argv[1])) {
        /* Propagate as DEL command */
        rewriteClientCommandVector(c, 2, shared.del, c->argv[1]);
        signalModifiedKey(c, c->db, c->argv[1]);
        notifyKeyspaceEvent(NOTIFY_GENERIC, "del", c->argv[1], c->db->id);
        server.dirty++;
    }

    commitDeferredReplyBuffer(c, 1);
}

void getsetCommand(client *c) {
    initDeferredReplyBuffer(c);
    if (getGenericCommand(c) == C_ERR) return;
    robj *val = c->argv[2];
    if (c->flag.argv_borrowed) {
        /* If the client does not own the argv, we need to ensure that the value
         * object is not released when adding it to the database. */
        incrRefCount(val);
        setKey(c, c->db, c->argv[1], &val, 0);
        rewriteClientCommandArgument(c, 2, val);
    } else {
        val = tryObjectEncoding(val);
        setKey(c, c->db, c->argv[1], &val, 0);
        incrRefCount(val);
        c->argv[2] = val;
    }
    notifyKeyspaceEvent(NOTIFY_STRING, "set", c->argv[1], c->db->id);
    server.dirty++;

    commitDeferredReplyBuffer(c, 1);
    /* Propagate as SET command */
    rewriteClientCommandArgument(c, 0, shared.set);
}

void setrangeCommand(client *c) {
    robj *o;
    long offset;
    sds value = objectGetVal(c->argv[3]);

    if (getLongFromObjectOrReply(c, c->argv[2], &offset, NULL) != C_OK)
        return;

    if (offset < 0) {
        addReplyError(c, "offset is out of range");
        return;
    }

    o = lookupKeyWrite(c->db, c->argv[1]);
    if (o == NULL) {
        /* Return 0 when setting nothing on a non-existing string */
        if (sdslen(value) == 0) {
            addReply(c, shared.czero);
            return;
        }

        /* Return when the resulting string exceeds allowed size */
        if (checkStringLength(c, offset, sdslen(value)) != C_OK)
            return;

        o = createObject(OBJ_STRING, sdsnewlen(NULL, offset + sdslen(value)));
        dbAdd(c->db, c->argv[1], &o);
    } else {
        size_t olen;

        /* Key exists, check type */
        if (checkType(c, o, OBJ_STRING))
            return;

        /* Return existing string length when setting nothing */
        olen = stringObjectLen(o);
        if (sdslen(value) == 0) {
            addReplyLongLong(c, olen);
            return;
        }

        /* Return when the resulting string exceeds allowed size */
        if (checkStringLength(c, offset, sdslen(value)) != C_OK)
            return;

        /* Create a copy when the object is shared or encoded. */
        o = dbUnshareStringValue(c->db, c->argv[1], o);
    }

    objectSetVal(o, sdsgrowzero(objectGetVal(o), offset + sdslen(value)));
    memcpy((char *)objectGetVal(o) + offset, value, sdslen(value));
    signalModifiedKey(c, c->db, c->argv[1]);
    notifyKeyspaceEvent(NOTIFY_STRING, "setrange", c->argv[1], c->db->id);
    server.dirty++;
    addReplyLongLong(c, sdslen(objectGetVal(o)));
}

void getrangeCommand(client *c) {
    robj *o;
    long long start, end;
    char *str, llbuf[32];
    size_t strlen;

    if (getLongLongFromObjectOrReply(c, c->argv[2], &start, NULL) != C_OK)
        return;
    if (getLongLongFromObjectOrReply(c, c->argv[3], &end, NULL) != C_OK)
        return;
    if ((o = lookupKeyReadOrReply(c, c->argv[1], shared.emptybulk)) == NULL ||
        checkType(c, o, OBJ_STRING)) return;

    if (objectGetEncoding(o) == OBJ_ENCODING_INT) {
        str = llbuf;
        strlen = ll2string(llbuf, sizeof(llbuf), (long)objectGetVal(o));
    } else {
        str = objectGetVal(o);
        strlen = sdslen(str);
    }

    /* Convert negative indexes */
    if (start < 0 && end < 0 && start > end) {
        addReply(c, shared.emptybulk);
        return;
    }
    if (start < 0) start = strlen + start;
    if (end < 0) end = strlen + end;
    if (start < 0) start = 0;
    if (end < 0) end = 0;
    if ((unsigned long long)end >= strlen) end = strlen - 1;

    /* Precondition: end >= 0 && end < strlen, so the only condition where
     * nothing can be returned is: start > end. */
    if (start > end || strlen == 0) {
        addReply(c, shared.emptybulk);
    } else {
        addReplyBulkCBuffer(c, (char *)str + start, end - start + 1);
    }
}

void mgetCommand(client *c) {
    int j;

    addReplyArrayLen(c, c->argc - 1);

    /* Prime the software pipeline: prefetch upto initial batch size */
    int prefetch_offset = server.prefetch_batch_max_size;
    prefetchKeyBucketRange(c->db, c->argv, 1, c->argc, 1, prefetch_offset);

    for (j = 1; j < c->argc; j++) {
        /* Sliding window prefetch asynchronously for the remaining keys */
        int pidx = j + prefetch_offset;
        if (prefetch_offset > 0 && pidx < c->argc) {
            prefetchStringKey(c->db, c->argv[pidx]);
        }

        robj *o = lookupKeyRead(c->db, c->argv[j]);
        if (o == NULL) {
            addReplyNull(c);
        } else {
            if (o->type != OBJ_STRING) {
                addReplyNull(c);
            } else {
                addReplyBulk(c, o);
            }
        }
    }
}

void msetGenericCommand(client *c, int nx) {
    int j;

    if ((c->argc % 2) == 0) {
        addReplyErrorArity(c);
        return;
    }
    /* Prime the software pipeline: prefetch upto initial batch size */
    int prefetch_offset = server.prefetch_batch_max_size * 2;
    prefetchKeyBucketRange(c->db, c->argv, 1, c->argc, 2, server.prefetch_batch_max_size);

    /* Handle the NX flag. The MSETNX semantic is to return zero and don't
     * set anything if at least one key already exists. */
    if (nx) {
        for (j = 1; j < c->argc; j += 2) {
            /* Sliding window prefetch asynchronously for the remaining keys */
            int pidx = j + prefetch_offset;
            if (prefetch_offset > 0 && pidx < c->argc) {
                prefetchStringKey(c->db, c->argv[pidx]);
            }
            if (lookupKeyWrite(c->db, c->argv[j]) != NULL) {
                addReply(c, shared.czero);
                return;
            }
        }
    }

    int setkey_flags = nx ? SETKEY_DOESNT_EXIST : 0;
    for (j = 1; j < c->argc; j += 2) {
        /* Avoid duplicate sliding window prefetching if we already did it during the nx check. */
        if (!nx) {
            /* Sliding window prefetch asynchronously for the remaining keys */
            int pidx = j + prefetch_offset;
            if (prefetch_offset > 0 && pidx < c->argc) {
                prefetchStringKey(c->db, c->argv[pidx]);
            }
        }
        robj *val = c->argv[j + 1];
        if (c->flag.argv_borrowed) {
            /* If the client does not own the argv, we need to ensure that the value
             * object is not released when adding it to the database. */
            incrRefCount(val);
            setKey(c, c->db, c->argv[j], &val, setkey_flags);
            rewriteClientCommandArgument(c, j + 1, val);
        } else {
            val = tryObjectEncoding(val);
            setKey(c, c->db, c->argv[j], &val, setkey_flags);
            incrRefCount(val);
            c->argv[j + 1] = val;
        }
        notifyKeyspaceEvent(NOTIFY_STRING, "set", c->argv[j], c->db->id);
        /* In MSETNX, It could be that we're overriding the same key, we can't be sure it doesn't exist. */
        if (nx)
            setkey_flags = SETKEY_ADD_OR_UPDATE;
    }
    server.dirty += (c->argc - 1) / 2;
    addReply(c, nx ? shared.cone : shared.ok);
}

/* MSET key value [key value ...] */
void msetCommand(client *c) {
    msetGenericCommand(c, 0);
}

/* MSETNX key value [key value ...] */
void msetnxCommand(client *c) {
    msetGenericCommand(c, 1);
}

/* MSETEX numkeys key value [key value ...] [NX | XX]
 *     [EX seconds | PX milliseconds |
 *      EXAT seconds-timestamp | PXAT milliseconds-timestamp | KEEPTTL] */
void msetexCommand(client *c) {
    long numkeys = 0;
    int unit = UNIT_SECONDS;
    int expire_idx = -1;
    robj *expire = NULL;
    long long milliseconds = 0;
    int flags = ARGS_NO_FLAGS;
    int setkey_flags = 0;

    /* Parse the numkeys. */
    if (getRangeLongFromObjectOrReply(c, c->argv[1], 1, INT_MAX, &numkeys,
                                      "invalid numkeys value or out of range") != C_OK) {
        return;
    }

    /* Parse the optional arguments that follow, our starting index is (2 + numkeys * 2),
     * that is skipping command name, numkeys token and all the key value pairs. */
    long long args_start_idx = 2 + (long long)numkeys * 2;
    if (args_start_idx > c->argc) {
        addReplyErrorObject(c, shared.syntaxerr);
        return;
    }
    if (parseExtendedCommandArgumentsOrReply(c, COMMAND_MSET, (int)args_start_idx, c->argc,
                                             &flags, &unit, &expire_idx, &expire, NULL, NULL, NULL, NULL, NULL) != C_OK) {
        return;
    }

    /* Parse the expiration time and validate the expiration time value first.
     *
     * If the `milliseconds` have expired, we can actually avoid setting the keys in the
     * database, just like we do when handling the SET command. Like we could rewrite it
     * to DEL xxx xxx, but it will make the code more complicated and it seems excessive.
     * Currently we will add it to the database and wait for either active expire or lazy
     * expire to delete it. */
    if (expire && getExpireMillisecondsOrReply(c, expire, flags, unit, &milliseconds) != C_OK) {
        return;
    }

    /* Prime the software pipeline: prefetch upto initial batch size */
    int prefetch_offset = server.prefetch_batch_max_size * 2;
    prefetchKeyBucketRange(c->db, c->argv, 2, args_start_idx, 2, server.prefetch_batch_max_size);

    /* Check NX/XX key-level conditions before setting the keys.
     * All key-value pairs are located within the range [2, args_start_idx). */
    if (flags & (ARGS_SET_NX | ARGS_SET_XX)) {
        for (int j = 2; j < args_start_idx; j += 2) {
            /* Sliding window prefetch asynchronously for the remaining keys */
            int pidx = j + prefetch_offset;
            if (prefetch_offset > 0 && pidx < args_start_idx) {
                prefetchStringKey(c->db, c->argv[pidx]);
            }
            robj *o = lookupKeyWrite(c->db, c->argv[j]);
            if (((flags & ARGS_SET_NX) && o != NULL) ||
                ((flags & ARGS_SET_XX) && o == NULL)) {
                addReply(c, shared.czero);
                return;
            }
        }
    }

    /* Setting KEEPTTL flag.
     *
     * When expire is not NULL, we avoid deleting the TTL so it can be updated
     * later instead of being deleted and then created again. */
    setkey_flags |= (flags & ARGS_KEEPTTL || expire) ? SETKEY_KEEPTTL : 0;
    /* MSET all the keys. */
    for (int j = 2; j < 2 + numkeys * 2; j += 2) {
        /* Avoid duplicate sliding window prefetching if already done in NX/XX existence checks */
        if (!(flags & (ARGS_SET_NX | ARGS_SET_XX))) {
            /* Sliding window prefetch asynchronously for the remaining keys */
            int pidx = j + prefetch_offset;
            if (prefetch_offset > 0 && pidx < 2 + numkeys * 2) {
                prefetchStringKey(c->db, c->argv[pidx]);
            }
        }
        robj *key = c->argv[j];
        robj *val = c->argv[j + 1];
        if (c->flag.argv_borrowed) {
            /* If the client does not own the argv, we need to ensure that the value
             * object is not released when adding it to the database. */
            incrRefCount(val);
            setKey(c, c->db, key, &val, setkey_flags);
            if (expire) val = setExpire(c, c->db, key, milliseconds);
            rewriteClientCommandArgument(c, j + 1, val);
        } else {
            val = tryObjectEncoding(val);
            setKey(c, c->db, key, &val, setkey_flags);
            if (expire) val = setExpire(c, c->db, key, milliseconds);
            incrRefCount(val);
            c->argv[j + 1] = val;
        }
        server.dirty++;
        notifyKeyspaceEvent(NOTIFY_STRING, "set", key, c->db->id);
        if (expire) notifyKeyspaceEvent(NOTIFY_GENERIC, "expire", key, c->db->id);
    }

    /* Propagate as MSETEX numkeys key value PXAT millisecond-timestamp if there is
     * EX/PX/EXAT flag. EX/PX/EXAT may be repeated and only the last one applies,
     * so drop the earlier ones, which are a syntax error next to PXAT. */
    if (expire && !(flags & ARGS_PXAT)) {
        serverAssert(expire_idx != -1);
        robj **argv = zmalloc(sizeof(robj *) * c->argc);
        int argc = 0;
        for (int j = 0; j < c->argc; j++) {
            /* Only options are matched, keys and values may be named EX and the
             * values may be integer encoded by now. */
            char *opt = j >= args_start_idx ? objectGetVal(c->argv[j]) : NULL;
            if (opt && (!strcasecmp(opt, "EX") || !strcasecmp(opt, "PX") || !strcasecmp(opt, "EXAT"))) {
                if (j == expire_idx) {
                    argv[argc++] = shared.pxat;
                    argv[argc++] = createStringObjectFromLongLong(milliseconds);
                }
                j++; /* Skip the original expire argument. */
            } else {
                argv[argc++] = c->argv[j];
                incrRefCount(c->argv[j]);
            }
        }
        replaceClientCommandVector(c, argc, argv);
    }

    addReply(c, shared.cone);
}

void incrDecrCommand(client *c, long long incr) {
    long long value, oldvalue;
    robj *o, *new;

    o = lookupKeyWrite(c->db, c->argv[1]);
    if (checkType(c, o, OBJ_STRING)) return;
    if (getLongLongFromObjectOrReply(c, o, &value, NULL) != C_OK) return;

    oldvalue = value;
    if ((incr < 0 && oldvalue < 0 && incr < (LLONG_MIN - oldvalue)) ||
        (incr > 0 && oldvalue > 0 && incr > (LLONG_MAX - oldvalue))) {
        addReplyError(c, "increment or decrement would overflow");
        return;
    }
    value += incr;

    if (o && o->refcount == 1 && objectGetEncoding(o) == OBJ_ENCODING_INT &&
        value >= LONG_MIN && value <= LONG_MAX) {
        new = o;
        objectSetVal(o, (void *)((long)value));
    } else {
        new = createStringObjectFromLongLongForValue(value);
        if (o) {
            dbReplaceValue(c->db, c->argv[1], &new);
        } else {
            dbAdd(c->db, c->argv[1], &new);
        }
    }
    signalModifiedKey(c, c->db, c->argv[1]);
    notifyKeyspaceEvent(NOTIFY_STRING, "incrby", c->argv[1], c->db->id);
    server.dirty++;
    addReplyLongLong(c, value);
}

void incrCommand(client *c) {
    incrDecrCommand(c, 1);
}

void decrCommand(client *c) {
    incrDecrCommand(c, -1);
}

void incrbyCommand(client *c) {
    long long incr;

    if (getLongLongFromObjectOrReply(c, c->argv[2], &incr, NULL) != C_OK) return;
    incrDecrCommand(c, incr);
}

void decrbyCommand(client *c) {
    long long incr;

    if (getLongLongFromObjectOrReply(c, c->argv[2], &incr, NULL) != C_OK) return;
    /* Overflow check: negating LLONG_MIN will cause an overflow */
    if (incr == LLONG_MIN) {
        addReplyError(c, "decrement would overflow");
        return;
    }
    incrDecrCommand(c, -incr);
}

void incrbyfloatCommand(client *c) {
    long double incr, value;
    robj *o, *new;

    o = lookupKeyWrite(c->db, c->argv[1]);
    if (checkType(c, o, OBJ_STRING)) return;
    if (getLongDoubleFromObjectOrReply(c, o, &value, NULL) != C_OK ||
        getLongDoubleFromObjectOrReply(c, c->argv[2], &incr, NULL) != C_OK)
        return;

    value += incr;
    if (isnan(value) || isinf(value)) {
        addReplyError(c, "increment would produce NaN or Infinity");
        return;
    }
    new = createStringObjectFromLongDouble(value, 1);
    if (o)
        dbReplaceValue(c->db, c->argv[1], &new);
    else
        dbAdd(c->db, c->argv[1], &new);
    signalModifiedKey(c, c->db, c->argv[1]);
    notifyKeyspaceEvent(NOTIFY_STRING, "incrbyfloat", c->argv[1], c->db->id);
    server.dirty++;
    addReplyBulk(c, new);

    /* Always replicate INCRBYFLOAT as a SET command with the final value
     * in order to make sure that differences in float precision or formatting
     * will not create differences in replicas or after an AOF restart. */
    rewriteClientCommandArgument(c, 0, shared.set);
    rewriteClientCommandArgument(c, 2, new);
    rewriteClientCommandArgument(c, 3, shared.keepttl);
}

void increxCommand(client *c) {
    robj *expire = NULL;
    robj *incr_obj = NULL;   /* value token for BYINT/BYFLOAT, if present */
    robj *lbound_obj = NULL; /* value token for LBOUND, if present */
    robj *ubound_obj = NULL; /* value token for UBOUND, if present */
    int unit = UNIT_SECONDS;
    int flags = ARGS_NO_FLAGS;
    long long incr_ll = 1;
    long double incr_ld = 1.0L;
    int use_float = 0;

    if (parseExtendedCommandArgumentsOrReply(c, COMMAND_INCREX, 2, c->argc, &flags, &unit, NULL, &expire, NULL, NULL, &incr_obj, &lbound_obj, &ubound_obj) != C_OK) {
        return;
    }

    if (flags & ARGS_BYINT) {
        if (getLongLongFromObjectOrReply(c, incr_obj, &incr_ll, "Increment is not an integer or out of range") != C_OK) {
            return;
        }
    } else if (flags & ARGS_BYFLOAT) {
        if (getLongDoubleFromObjectOrReply(c, incr_obj, &incr_ld, "Increment is not a valid float") != C_OK) {
            return;
        }
        if (isinf(incr_ld)) {
            addReplyError(c, "BYFLOAT increment cannot be Infinity");
            return;
        }
        use_float = 1;
    }

    long long lbound_ll = LLONG_MIN, ubound_ll = LLONG_MAX;
    long double lbound_ld = -LDBL_MAX, ubound_ld = LDBL_MAX;

    if (use_float) {
        if (flags & ARGS_LBOUND) {
            if (getLongDoubleFromObjectOrReply(c, lbound_obj, &lbound_ld, "LBOUND is not a valid float") != C_OK) {
                return;
            }
        }
        if (flags & ARGS_UBOUND) {
            if (getLongDoubleFromObjectOrReply(c, ubound_obj, &ubound_ld, "UBOUND is not a valid float") != C_OK) {
                return;
            }
        }
        if (lbound_ld > ubound_ld) {
            addReplyError(c, "LBOUND can't be greater than UBOUND");
            return;
        }
    } else {
        if (flags & ARGS_LBOUND) {
            if (getLongLongFromObjectOrReply(c, lbound_obj, &lbound_ll, "LBOUND is not an integer or out of range") != C_OK) {
                return;
            }
        }
        if (flags & ARGS_UBOUND) {
            if (getLongLongFromObjectOrReply(c, ubound_obj, &ubound_ll, "UBOUND is not an integer or out of range") != C_OK) {
                return;
            }
        }
        if (lbound_ll > ubound_ll) {
            addReplyError(c, "LBOUND can't be greater than UBOUND");
            return;
        }
    }

    if ((flags & ARGS_ENX) && !(flags & (ARGS_EX | ARGS_PX | ARGS_EXAT | ARGS_PXAT))) {
        addReplyError(c, "ENX flag requires an expiration");
        return;
    }

    long long milliseconds = 0;
    if (expire &&
        getExpireMillisecondsOrReply(c, expire, flags, unit, &milliseconds) != C_OK) {
        return;
    }

    long long value_ll = 0, oldvalue_ll = 0, applied_ll = 0;
    long double value_ld = 0, oldvalue_ld = 0, applied_ld = 0;
    robj *o, *new;

    o = lookupKeyWrite(c->db, c->argv[1]);

    if (o) {
        if (checkType(c, o, OBJ_STRING)) return;
        if (use_float) {
            if (getLongDoubleFromObjectOrReply(c, o, &oldvalue_ld, NULL) != C_OK) return;
            if (isinf(oldvalue_ld)) {
                addReplyError(c, "value cannot be Infinity");
                return;
            }
        } else {
            if (getLongLongFromObjectOrReply(c, o, &oldvalue_ll, NULL) != C_OK) return;
        }
    }

    if ((flags & ARGS_SET_NX) && o != NULL) {
        if (use_float) {
            addReplyArrayLen(c, 2);
            addReplyHumanLongDouble(c, oldvalue_ld);
            addReplyHumanLongDouble(c, 0);
        } else {
            addReplyArrayLen(c, 2);
            addReplyLongLong(c, oldvalue_ll);
            addReplyLongLong(c, 0);
        }
        return;
    }
    if ((flags & ARGS_SET_XX) && o == NULL) {
        /* A non-existent key is treated as zero by the INCR family, and a
         * declined operation reports the current value with a zero delta. */
        addReplyArrayLen(c, 2);
        if (use_float) {
            addReplyHumanLongDouble(c, 0);
            addReplyHumanLongDouble(c, 0);
        } else {
            addReplyLongLong(c, 0);
            addReplyLongLong(c, 0);
        }
        return;
    }

    if (use_float) {
        long double computed_ld = oldvalue_ld + incr_ld;

        int out_of_bounds = 0;
        int upper_violation = 0;
        if (isinf(computed_ld)) {
            out_of_bounds = 1;
            upper_violation = (computed_ld > 0);
        } else if ((flags & ARGS_UBOUND) && computed_ld > ubound_ld) {
            out_of_bounds = 1;
            upper_violation = 1;
        } else if ((flags & ARGS_LBOUND) && computed_ld < lbound_ld) {
            out_of_bounds = 1;
            upper_violation = 0;
        }

        if (out_of_bounds) {
            if (flags & ARGS_SATURATE) {
                value_ld = upper_violation ? ubound_ld : lbound_ld;
                applied_ld = value_ld - oldvalue_ld;
                if (isinf(value_ld) || isinf(applied_ld)) {
                    addReplyError(c, "applied increment would be Infinity");
                    return;
                }
            } else {
                addReplyArrayLen(c, 2);
                addReplyHumanLongDouble(c, oldvalue_ld);
                addReplyHumanLongDouble(c, 0);
                return;
            }
        } else {
            value_ld = computed_ld;
            applied_ld = value_ld - oldvalue_ld;
        }
    } else {
        int out_of_bounds = 0;
        int upper_violation = 0;
        long long computed_ll = 0;

        if (incr_ll > 0 && oldvalue_ll > 0 && incr_ll > (LLONG_MAX - oldvalue_ll)) {
            out_of_bounds = 1;
            upper_violation = 1;
        } else if (incr_ll < 0 && oldvalue_ll < 0 && incr_ll < (LLONG_MIN - oldvalue_ll)) {
            out_of_bounds = 1;
            upper_violation = 0;
        } else {
            computed_ll = oldvalue_ll + incr_ll;
            if ((flags & ARGS_UBOUND) && computed_ll > ubound_ll) {
                out_of_bounds = 1;
                upper_violation = 1;
            } else if ((flags & ARGS_LBOUND) && computed_ll < lbound_ll) {
                out_of_bounds = 1;
                upper_violation = 0;
            }
        }

        if (out_of_bounds) {
            if (flags & ARGS_SATURATE) {
                value_ll = upper_violation ? ubound_ll : lbound_ll;
                if ((oldvalue_ll < 0 && value_ll > LLONG_MAX + oldvalue_ll) ||
                    (oldvalue_ll > 0 && value_ll < LLONG_MIN + oldvalue_ll)) {
                    addReplyError(c, "applied increment would overflow");
                    return;
                }
                applied_ll = value_ll - oldvalue_ll;
            } else {
                addReplyArrayLen(c, 2);
                addReplyLongLong(c, oldvalue_ll);
                addReplyLongLong(c, 0);
                return;
            }
        } else {
            value_ll = computed_ll;
            applied_ll = value_ll - oldvalue_ll;
        }
    }

    /* Check if expiration should be applied considering ENX */
    int apply_expire = (expire != NULL);
    if (apply_expire && (flags & ARGS_ENX)) {
        if (o != NULL && getExpire(c->db, c->argv[1]) != -1) {
            apply_expire = 0;
        }
    }

    /* If the `milliseconds` have expired, then we don't need to set it into the
     * database, and then wait for the active expire to delete it, it is wasteful.
     * If the key already exists, delete it. */
    if (apply_expire && checkAlreadyExpired(milliseconds)) {
        if (o) deleteExpiredKeyFromOverwriteAndPropagate(c, c->argv[1]);
        addReplyArrayLen(c, 2);
        if (use_float) {
            addReplyHumanLongDouble(c, value_ld);
            addReplyHumanLongDouble(c, applied_ld);
        } else {
            addReplyLongLong(c, value_ll);
            addReplyLongLong(c, applied_ll);
        }
        return;
    }

    if (!use_float && o && o->refcount == 1 && objectGetEncoding(o) == OBJ_ENCODING_INT &&
        value_ll >= LONG_MIN && value_ll <= LONG_MAX) {
        new = o;
        objectSetVal(o, (void *)((long)value_ll));
    } else {
        new = use_float ? createStringObjectFromLongDouble(value_ld, 1)
                        : createStringObjectFromLongLongForValue(value_ll);
        if (o) {
            dbReplaceValue(c->db, c->argv[1], &new);
        } else {
            dbAdd(c->db, c->argv[1], &new);
        }
    }

    signalModifiedKey(c, c->db, c->argv[1]);
    notifyKeyspaceEvent(NOTIFY_STRING, use_float ? "incrbyfloat" : "incrby", c->argv[1], c->db->id);
    server.dirty++;

    if (apply_expire) {
        new = setExpire(c, c->db, c->argv[1], milliseconds);
        robj *milliseconds_obj = createStringObjectFromLongLong(milliseconds);
        rewriteClientCommandVector(c, 5, shared.set, c->argv[1], new, shared.pxat, milliseconds_obj);
        decrRefCount(milliseconds_obj);
        notifyKeyspaceEvent(NOTIFY_GENERIC, "expire", c->argv[1], c->db->id);
    } else if (flags & ARGS_PERSIST) {
        if (removeExpire(c->db, c->argv[1])) {
            notifyKeyspaceEvent(NOTIFY_GENERIC, "persist", c->argv[1], c->db->id);
        }
        rewriteClientCommandVector(c, 3, shared.set, c->argv[1], new);
    } else {
        rewriteClientCommandVector(c, 4, shared.set, c->argv[1], new, shared.keepttl);
    }

    addReplyArrayLen(c, 2);
    if (use_float) {
        addReplyHumanLongDouble(c, value_ld);
        addReplyHumanLongDouble(c, applied_ld);
    } else {
        addReplyLongLong(c, value_ll);
        addReplyLongLong(c, applied_ll);
    }
}

void appendCommand(client *c) {
    size_t totlen;
    robj *o, *append;

    o = lookupKeyWrite(c->db, c->argv[1]);
    if (o == NULL) {
        /* Create the key */
        robj *val = c->argv[2];
        if (c->flag.argv_borrowed) {
            /* If the client does not own the argv, we need to ensure that the value
             * object is not released when adding it to the database. */
            incrRefCount(val);
            dbAdd(c->db, c->argv[1], &val);
            rewriteClientCommandArgument(c, 2, val);
            totlen = stringObjectLen(val);
        } else {
            val = tryObjectEncoding(val);
            dbAdd(c->db, c->argv[1], &val);
            incrRefCount(val);
            c->argv[2] = val;
            totlen = stringObjectLen(val);
        }
    } else {
        /* Key exists, check type */
        if (checkType(c, o, OBJ_STRING))
            return;

        /* "append" is an argument, so always an sds */
        append = c->argv[2];
        if (checkStringLength(c, stringObjectLen(o), sdslen(objectGetVal(append))) != C_OK)
            return;

        /* Append the value */
        o = dbUnshareStringValue(c->db, c->argv[1], o);
        objectSetVal(o, sdscatlen(objectGetVal(o), objectGetVal(append), sdslen(objectGetVal(append))));
        totlen = sdslen(objectGetVal(o));
    }
    signalModifiedKey(c, c->db, c->argv[1]);
    notifyKeyspaceEvent(NOTIFY_STRING, "append", c->argv[1], c->db->id);
    server.dirty++;
    addReplyLongLong(c, totlen);
}

void strlenCommand(client *c) {
    robj *o;
    if ((o = lookupKeyReadOrReply(c, c->argv[1], shared.czero)) == NULL ||
        checkType(c, o, OBJ_STRING)) return;
    addReplyLongLong(c, stringObjectLen(o));
}

/* LCS key1 key2 [LEN] [IDX] [MINMATCHLEN <len>] [WITHMATCHLEN] */
void lcsCommand(client *c) {
    uint32_t i, j;
    long long minmatchlen = 0;
    sds a = NULL, b = NULL;
    int getlen = 0, getidx = 0, withmatchlen = 0;
    robj *obja = NULL, *objb = NULL;

    obja = lookupKeyRead(c->db, c->argv[1]);
    objb = lookupKeyRead(c->db, c->argv[2]);
    if ((obja && obja->type != OBJ_STRING) ||
        (objb && objb->type != OBJ_STRING)) {
        addReplyError(c,
                      "The specified keys must contain string values");
        /* Don't cleanup the objects, we need to do that
         * only after calling getDecodedObject(). */
        obja = NULL;
        objb = NULL;
        goto cleanup;
    }
    obja = obja ? getDecodedObject(obja) : createStringObject("", 0);
    objb = objb ? getDecodedObject(objb) : createStringObject("", 0);
    a = objectGetVal(obja);
    b = objectGetVal(objb);

    for (j = 3; j < (uint32_t)c->argc; j++) {
        char *opt = objectGetVal(c->argv[j]);
        int moreargs = (c->argc - 1) - j;

        if (!strcasecmp(opt, "IDX")) {
            getidx = 1;
        } else if (!strcasecmp(opt, "LEN")) {
            getlen = 1;
        } else if (!strcasecmp(opt, "WITHMATCHLEN")) {
            withmatchlen = 1;
        } else if (!strcasecmp(opt, "MINMATCHLEN") && moreargs) {
            if (getLongLongFromObjectOrReply(c, c->argv[j + 1], &minmatchlen, NULL) != C_OK) goto cleanup;
            if (minmatchlen < 0) minmatchlen = 0;
            j++;
        } else {
            addReplyErrorObject(c, shared.syntaxerr);
            goto cleanup;
        }
    }

    /* Complain if the user passed ambiguous parameters. */
    if (getlen && getidx) {
        addReplyError(c,
                      "If you want both the length and indexes, please just use IDX.");
        goto cleanup;
    }

    /* Detect string truncation or later overflows. */
    if (sdslen(a) >= UINT32_MAX - 1 || sdslen(b) >= UINT32_MAX - 1) {
        addReplyError(c, "String too long for LCS");
        goto cleanup;
    }

    /* Compute the LCS using the vanilla dynamic programming technique of
     * building a table of LCS(x,y) substrings. */
    uint32_t alen = sdslen(a);
    uint32_t blen = sdslen(b);

/* Set up an uint32_t array to store at LCS[i,j] the length of the
 * LCS A0..i-1, B0..j-1. Note that we have a linear array here, so
 * we index it as LCS[j+(blen+1)*i] */
#define LCS(A, B) lcs[(B) + ((A) * (blen + 1))]

    /* Try to allocate the LCS table, and abort on overflow or insufficient memory. */
    unsigned long long lcssize = (unsigned long long)(alen + 1) * (blen + 1); /* Can't overflow due to the size limits above. */
    unsigned long long lcsalloc = lcssize * sizeof(uint32_t);
    uint32_t *lcs = NULL;
    if (lcsalloc < SIZE_MAX && lcsalloc / lcssize == sizeof(uint32_t)) {
        if (lcsalloc > (size_t)server.proto_max_bulk_len) {
            addReplyError(c, "Insufficient memory, transient memory for LCS exceeds proto-max-bulk-len");
            goto cleanup;
        }
        lcs = ztrymalloc(lcsalloc);
    }
    if (!lcs) {
        addReplyError(c, "Insufficient memory, failed allocating transient memory for LCS");
        goto cleanup;
    }

    /* Start building the LCS table. */
    for (uint32_t i = 0; i <= alen; i++) {
        for (uint32_t j = 0; j <= blen; j++) {
            if (i == 0 || j == 0) {
                /* If one substring has length of zero, the
                 * LCS length is zero. */
                LCS(i, j) = 0;
            } else if (a[i - 1] == b[j - 1]) {
                /* The len LCS (and the LCS itself) of two
                 * sequences with the same final character, is the
                 * LCS of the two sequences without the last char
                 * plus that last char. */
                LCS(i, j) = LCS(i - 1, j - 1) + 1;
            } else {
                /* If the last character is different, take the longest
                 * between the LCS of the first string and the second
                 * minus the last char, and the reverse. */
                uint32_t lcs1 = LCS(i - 1, j);
                uint32_t lcs2 = LCS(i, j - 1);
                LCS(i, j) = lcs1 > lcs2 ? lcs1 : lcs2;
            }
        }
    }

    /* Store the actual LCS string in "result" if needed. We create
     * it backward, but the length is already known, we store it into idx. */
    uint32_t idx = LCS(alen, blen);
    sds result = NULL;            /* Resulting LCS string. */
    void *arraylenptr = NULL;     /* Deferred length of the array for IDX. */
    uint32_t arange_start = alen, /* alen signals that values are not set. */
        arange_end = 0,
             brange_start = 0,
             brange_end = 0;

    /* Do we need to compute the actual LCS string? Allocate it in that case. */
    int computelcs = getidx || !getlen;
    if (computelcs) result = sdsnewlen(SDS_NOINIT, idx);

    /* Start with a deferred array if we have to emit the ranges. */
    uint32_t arraylen = 0; /* Number of ranges emitted in the array. */
    if (getidx) {
        addReplyMapLen(c, 2);
        addReplyBulkCString(c, "matches");
        arraylenptr = addReplyDeferredLen(c);
    }

    i = alen, j = blen;
    while (computelcs && i > 0 && j > 0) {
        int emit_range = 0;
        if (a[i - 1] == b[j - 1]) {
            /* If there is a match, store the character and reduce
             * the indexes to look for a new match. */
            result[idx - 1] = a[i - 1];

            /* Track the current range. */
            if (arange_start == alen) {
                arange_start = i - 1;
                arange_end = i - 1;
                brange_start = j - 1;
                brange_end = j - 1;
            } else {
                /* Let's see if we can extend the range backward since
                 * it is contiguous. */
                if (arange_start == i && brange_start == j) {
                    arange_start--;
                    brange_start--;
                } else {
                    emit_range = 1;
                }
            }
            /* Emit the range if we matched with the first byte of
             * one of the two strings. We'll exit the loop ASAP. */
            if (arange_start == 0 || brange_start == 0) emit_range = 1;
            idx--;
            i--;
            j--;
        } else {
            /* Otherwise, reduce i and j depending on the largest
             * LCS between, to understand what direction we need to go. */
            uint32_t lcs1 = LCS(i - 1, j);
            uint32_t lcs2 = LCS(i, j - 1);
            if (lcs1 > lcs2)
                i--;
            else
                j--;
            if (arange_start != alen) emit_range = 1;
        }

        /* Emit the current range if needed. */
        uint32_t match_len = arange_end - arange_start + 1;
        if (emit_range) {
            if (minmatchlen == 0 || match_len >= minmatchlen) {
                if (arraylenptr) {
                    addReplyArrayLen(c, 2 + withmatchlen);
                    addReplyArrayLen(c, 2);
                    addReplyLongLong(c, arange_start);
                    addReplyLongLong(c, arange_end);
                    addReplyArrayLen(c, 2);
                    addReplyLongLong(c, brange_start);
                    addReplyLongLong(c, brange_end);
                    if (withmatchlen) addReplyLongLong(c, match_len);
                    arraylen++;
                }
            }
            arange_start = alen; /* Restart at the next match. */
        }
    }

    /* Signal modified key, increment dirty, ... */

    /* Reply depending on the given options. */
    if (arraylenptr) {
        addReplyBulkCString(c, "len");
        addReplyLongLong(c, LCS(alen, blen));
        setDeferredArrayLen(c, arraylenptr, arraylen);
    } else if (getlen) {
        addReplyLongLong(c, LCS(alen, blen));
    } else {
        addReplyBulkSds(c, result);
        result = NULL;
    }

    /* Cleanup. */
    sdsfree(result);
    zfree(lcs);

cleanup:
    if (obja) decrRefCount(obja);
    if (objb) decrRefCount(objb);
    return;
}
