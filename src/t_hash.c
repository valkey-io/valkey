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

#include "expire.h"
#include "hashtable.h"
#include "listpack.h"
#include "rax.h"
#include "sds.h"
#include "util.h"
#include "vset.h"
#include "server.h"
#include "zmalloc.h"
#include <math.h>
#include <string.h>
#include "entry.h"

#define HASH_FIND_BATCH_SIZE 16
static_assert(HASH_FIND_BATCH_SIZE <= HASHTABLE_FIND_BATCH_MAX_SIZE,
              "Hash batch size exceeds hashtable batch lookup limit");

/* enumeration of all the possible return values of commands manipulating fields expiration. */
typedef enum {
    /* SDS aux flag. If set, it indicates that the entry has TTL metadata set. */
    EXPIRATION_MODIFICATION_NOT_EXIST = -2,       /* in case the provided object is NULL or the specific field was not found */
    EXPIRATION_MODIFICATION_SUCCESSFUL = 1,       /* if the expiration time was applied or modified */
    EXPIRATION_MODIFICATION_FAILED_CONDITION = 0, /* if the some predefined conditions (e.g hexpire conditional flags) has not been met */
    EXPIRATION_MODIFICATION_FAILED = -1,          /* if apply of the expiration modification failed (e.g hpersist on item without expiration) */
    EXPIRATION_MODIFICATION_EXPIRE_ASAP = 2,      /* if apply of the expiration modification was set to a time in the past (i.e field is immediately expired) */
} expiryModificationResult;

// A vsetGetExpiryFunc
static mstime_t entryGetExpiryVsetFunc(const void *e) {
    return entryGetExpiry((const entry *)e);
}

/*-----------------------------------------------------------------------------
 * Hash type Expiry API
 *----------------------------------------------------------------------------*/

static vset *hashTypeGetVolatileSet(robj *o) {
    serverAssert(objectGetEncoding(o) == OBJ_ENCODING_HASHTABLE);
    vset *set = (vset *)hashtableMetadata(objectGetVal(o));
    return vsetIsValid(set) ? set : NULL;
}

/* Maintain the aggregate volatile-count header of a listpack-encoded hash.
 *
 * The header is a single tagged entry leading the listpack whose integer payload
 * is the number of fields carrying an expiry. It exists only while that
 * count is > 0: created on the 0->1 transition, updated in place, and deleted
 * on the 1->0 transition, so hashes without field TTLs pay nothing. All semantics
 * live here; the listpack layer only provides the positional primitive.
 *
 * Must be called after the mutation it accounts for; it may reallocate the
 * listpack, so callers must not reuse element pointers taken before it. */
void hashTypeUpdateVolatileCount(robj *o, long delta) {
    if (delta == 0) return;
    serverAssert(objectGetEncoding(o) == OBJ_ENCODING_LISTPACK);
    unsigned char *zl = objectGetVal(o);
    unsigned char *head = lpStart(zl);
    int has_head = lpIsMetadata(head);
    long long count = (has_head ? lpGetMetadataValue(head) : 0) + delta;
    serverAssert(count >= 0);
    if (count == 0) {
        if (has_head) zl = lpRemoveMetadata(zl, head);
    } else {
        unsigned char intenc[LP_MAX_INT_ENCODING_LEN];
        uint64_t enclen;
        lpEncodeIntegerGetType(count, intenc, &enclen);
        /* head == lpStart(zl): replace the existing header in place, or insert
         * a new one before the first physical entry / EOF. */
        zl = lpInsertMetadata(zl, intenc, enclen, head, has_head ? LP_REPLACE : LP_BEFORE, NULL);
    }
    objectSetVal(o, zl);
}

/* Return the number of fields carrying an expiry, INCLUDING expired fields
 * that have not been reaped yet. O(1) for both encodings: the listpack keeps
 * an aggregate header and the vset tracks its size. Returns 0 when none. */
long long hashTypeVolatileCount(robj *o) {
    serverAssert(objectGetType(o) == OBJ_HASH);

    if (objectGetEncoding(o) == OBJ_ENCODING_LISTPACK) {
        unsigned char *p = lpStart(objectGetVal(o));
        unsigned char *header = lpIsMetadata(p) ? p : NULL;
        return header ? lpGetMetadataValue(header) : 0;
    } else if (objectGetEncoding(o) == OBJ_ENCODING_HASHTABLE) {
        vset *set = hashTypeGetVolatileSet(o);
        return set ? (long long)vsetSize(set) : 0;
    }
    serverPanic("Unknown hash encoding");
}

bool hashTypeHasVolatileFields(robj *o) {
    if (o == NULL) return false;
    serverAssert(objectGetType(o) == OBJ_HASH);

    if (objectGetEncoding(o) == OBJ_ENCODING_LISTPACK) {
        /* O(1): the aggregate header exists iff at least one field carries
         * an expiry. The one exception is the RDB_TYPE_HASH_2 loader, which
         * appends field expiries inside its loop and installs the header only
         * after it, so do not reach this from inside that loop. */
        return lpIsMetadata(lpStart(objectGetVal(o)));
    }

    if (objectGetEncoding(o) == OBJ_ENCODING_HASHTABLE) {
        vset *set = hashTypeGetVolatileSet(o);
        if (set && !vsetIsEmpty(set))
            return true;
    }
    return false;
}

/* Transient "ignore TTL" state for the listpack encoding. The hashtable
 * encoding hangs this state on the object itself (by swapping the hashtable
 * type, see below); a listpack has nowhere to put it, so we use a file-scope
 * flag consulted by hashTypeListpackFieldIsValid(). This is safe because
 * command execution is single threaded and every ignore-bracket is tight and
 * does not span commands. A bracket that can run with another already open
 * closes by restoring the state it found rather than clearing unconditionally
 * (see hashTypeConvertListpack). */
static bool listpack_ttl_ignored = false;


/* Make any access to the hash object elements ignore the specific elements expiration.
 * This is mainly in order to be able to access hash elements which are already expired.
 * When 'oldstate' is non-NULL it receives the ignore state in effect before this
 * call, so the caller can restore it; pass NULL when you don't need it. That state
 * lives in the file-scope flag for a listpack and in the hashtable type for a
 * hashtable; since the type doubles as a steady-state optimization for hashes with
 * no volatile fields, the reported value is meant for restoring, not for asking
 * whether a bracket was open. */
static inline void hashTypeIgnoreTTL(robj *o, bool ignore, bool *oldstate) {
    if (objectGetEncoding(o) == OBJ_ENCODING_LISTPACK) {
        if (oldstate) *oldstate = listpack_ttl_ignored;
        listpack_ttl_ignored = ignore;
        return;
    }
    /* Clearing is done regardless of encoding so that a bracket whose object
     * was converted listpack->hashtable in between cannot leak the flag.
     * Setting, however, must NOT touch the flag for hashtable objects:
     * hashTypeFreeVolatileSet() uses ignore=true as steady-state (not
     * bracketed) configuration for hashes without volatile fields. */
    if (!ignore) listpack_ttl_ignored = false;
    if (objectGetEncoding(o) == OBJ_ENCODING_HASHTABLE) {
        /* prevent placing access function if not needed */
        if (!ignore && hashTypeGetVolatileSet(o) == NULL) {
            ignore = true;
        }
        hashtableType *old = hashtableSetType(objectGetVal(o), ignore ? &hashHashtableType : &hashWithVolatileItemsHashtableType);
        if (oldstate) *oldstate = (old == &hashHashtableType);
    }
}

static vset *hashTypeGetOrcreateVolatileSet(robj *o) {
    serverAssert(objectGetEncoding(o) == OBJ_ENCODING_HASHTABLE);
    vset *set = (vset *)hashtableMetadata(objectGetVal(o));
    if (!vsetIsValid(set)) {
        vsetInit(set);
        /* serves mainly for optimization. Use type which supports access function only when needed. */
        hashTypeIgnoreTTL(o, false, NULL);
    }
    return set;
}

void hashTypeFreeVolatileSet(robj *o) {
    vset *set = (vset *)hashtableMetadata(objectGetVal(o));
    if (vsetIsValid(set)) vsetRelease(set);
    /* serves mainly for optimization. by changing the hashtable type we can avoid extra function call in hashtable access */
    hashTypeIgnoreTTL(o, true, NULL);
}

void hashTypeTrackEntry(robj *o, entry *entry) {
    vset *set;
    if (hashTypeHasVolatileFields(o)) {
        set = hashTypeGetVolatileSet(o);
    } else {
        set = hashTypeGetOrcreateVolatileSet(o);
    }
    bool added = vsetAddEntry(set, entryGetExpiryVsetFunc, entry);
    serverAssert(added);
}

static void hashTypeUntrackEntry(robj *o, entry *entry) {
    if (!entryHasExpiry(entry)) return;
    vset *set = hashTypeGetVolatileSet(o);
    debugServerAssert(set);
    serverAssert(vsetRemoveEntry(set, entryGetExpiryVsetFunc, entry));
    if (vsetIsEmpty(set)) {
        hashTypeFreeVolatileSet(o);
    }
}

static void hashTypeTrackUpdateEntry(robj *o, entry *old_entry, entry *new_entry, mstime_t old_expiry, mstime_t new_expiry) {
    int old_tracked = (old_entry && old_expiry != EXPIRY_NONE);
    int new_tracked = (new_entry && new_expiry != EXPIRY_NONE);
    /* If entry was not tracked before and not going to be tracked now, we can simply return */
    if (!old_tracked && !new_tracked)
        return;

    vset *set = hashTypeGetOrcreateVolatileSet(o);
    debugServerAssert(!old_tracked || !vsetIsEmpty(set));

    serverAssert(vsetUpdateEntry(set, entryGetExpiryVsetFunc, old_entry, new_entry, old_expiry, new_expiry) == 1);

    if (vsetIsEmpty(set)) {
        hashTypeFreeVolatileSet(o);
    }
}

// This is a hashtableType validateEntry callback
bool hashHashtableTypeValidate(hashtable *ht, void *entryptr) {
    UNUSED(ht);
    entry *entry = entryptr;
    expirationPolicy policy = getExpirationPolicyWithFlags(0);
    if (policy == POLICY_IGNORE_EXPIRE) return true;

    if (!entryIsExpired(entry)) return true;

    return false;
}

/* Listpack mirror of hashHashtableTypeValidate: whether a field whose stored
 * expiry is 'expiry' is visible in the current execution context. The
 * hashtable encoding applies this filter inside hashtableFind/Scan/Next via
 * the validateEntry callback; listpack read paths must apply it explicitly
 * so both encodings answer identically (notably under POLICY_IGNORE_EXPIRE:
 * loading, replication stream, slot migration, import mode). */
bool hashTypeListpackFieldIsValid(long long expiry) {
    if (expiry == EXPIRY_NONE) return true;
    /* Inside an ignore-TTL bracket (e.g. HSETEX force-deleting an already
     * expired field) every field is visible, mirroring the hashtable
     * encoding's type swap to the non-validating hashHashtableType. */
    if (listpack_ttl_ignored) return true;
    if (getExpirationPolicyWithFlags(0) == POLICY_IGNORE_EXPIRE) return true;
    return !timestampIsExpired(expiry);
}

/*-----------------------------------------------------------------------------
 * Hash type API
 *----------------------------------------------------------------------------*/

/* Check the length of a number of objects to see if we need to convert a
 * listpack to a real hash. Note that we only check string encoded objects
 * as their string length can be queried in constant time. */
void hashTypeTryConversion(robj *o, robj **argv, int start, int end) {
    int i;
    size_t sum = 0;

    if (o->encoding != OBJ_ENCODING_LISTPACK) return;

    /* We guess that most of the values in the input are unique, so
     * if there are enough arguments we create a pre-sized hash, which
     * might over allocate memory if there are duplicates. */
    size_t new_fields = (end - start + 1) / 2;
    if (new_fields > server.hash_max_listpack_entries) {
        hashTypeConvert(o, OBJ_ENCODING_HASHTABLE);
        hashtableExpand(objectGetVal(o), new_fields);
        return;
    }

    for (i = start; i <= end; i++) {
        if (!sdsEncodedObject(argv[i])) continue;
        size_t len = sdslen(objectGetVal(argv[i]));
        if (len > server.hash_max_listpack_value) {
            hashTypeConvert(o, OBJ_ENCODING_HASHTABLE);
            return;
        }
        sum += len;
    }
    if (!lpSafeToAdd(objectGetVal(o), sum)) hashTypeConvert(o, OBJ_ENCODING_HASHTABLE);
}

/* Get the value from a listpack encoded hash, identified by field.
 * Returns -1 when the field cannot be found (or is not visible in the
 * current execution context, see hashTypeListpackFieldIsValid).
 * If 'expiry' is not NULL it is set to the field's expiration time, or
 * EXPIRY_NONE when the field has none, saving callers a second scan. */
int hashTypeGetFromListpack(robj *o, sds field, unsigned char **vstr, unsigned int *vlen, long long *vll, mstime_t *expiry) {
    unsigned char *zl, *fptr;

    serverAssert(objectGetEncoding(o) == OBJ_ENCODING_LISTPACK);

    zl = objectGetVal(o);
    fptr = lpFirst(zl);
    if (fptr == NULL) return -1;
    fptr = lpFind(zl, fptr, (unsigned char *)field, sdslen(field), 1);
    if (fptr == NULL) return -1;

    /* Grab pointer to the value (fptr points to the field) */
    unsigned char *vptr = lpNext(zl, fptr);
    serverAssert(vptr != NULL);
    long long entry_expiry = hashTypeListpackGetExpiry(zl, vptr);
    if (!hashTypeListpackFieldIsValid(entry_expiry)) return -1;

    *vstr = lpGetValue(vptr, vlen, vll);
    if (expiry) *expiry = entry_expiry;
    return 0;
}

/* Expiry of the listpack field whose value entry is 'vptr': the integer
 * payload of the pair's trailing metadata entry, or EXPIRY_NONE when the
 * pair carries none. Purely a read of what is stored; callers decide how
 * to treat expired-but-unreaped fields (and against which clock). */
long long hashTypeListpackGetExpiry(unsigned char *zl, unsigned char *vptr) {
    unsigned char *metadata_ptr = lpGetMetadata(zl, vptr);
    return metadata_ptr ? lpGetMetadataValue(metadata_ptr) : EXPIRY_NONE;
}

/* Returns the expiration time associated with the specified field.
 * If the field is found C_OK is returned, otherwise C_ERR.
 * The matching item expiration time is assigned to `expiry` memory location, if specified.
 * In case the item has no assigned expiration time, -1 is returned. */
int hashTypeGetExpiry(robj *o, sds field, mstime_t *expiry) {
    if (objectGetEncoding(o) == OBJ_ENCODING_LISTPACK) {
        unsigned char *vstr;
        unsigned int vlen;
        long long vll;
        if (hashTypeGetFromListpack(o, field, &vstr, &vlen, &vll, expiry) < 0) return C_ERR;
        return C_OK;
    } else if (objectGetEncoding(o) == OBJ_ENCODING_HASHTABLE) {
        void *found_element = NULL;
        if (hashtableFind(objectGetVal(o), field, &found_element)) {
            if (expiry) *expiry = entryGetExpiry(found_element);
            return C_OK;
        }
    } else {
        serverPanic("Unknown hash encoding");
    }
    return C_ERR;
}

/* Higher level function of hashTypeGet*() that returns the hash value
 * associated with the specified field. If the field is found C_OK
 * is returned; otherwise, C_ERR. The returned object is returned by
 * reference in either *vstr and *vlen if it's returned in string form,
 * or stored in *vll if it's returned as a number.
 *
 * If *vll is populated *vstr is set to NULL, so the caller
 * can always check the function return by checking the return value
 * for C_OK and checking if vll (or vstr) is NULL.
 *
 * If *expiry is populated than the function will also provide the current field expiration time
 * or EXPIRY_NONE in case the field has no expiration time defined. */
int hashTypeGetValue(robj *o, sds field, unsigned char **vstr, unsigned int *vlen, long long *vll, mstime_t *expiry) {
    if (objectGetEncoding(o) == OBJ_ENCODING_LISTPACK) {
        *vstr = NULL;
        if (hashTypeGetFromListpack(o, field, vstr, vlen, vll, expiry) == 0) {
            return C_OK;
        }
    } else if (objectGetEncoding(o) == OBJ_ENCODING_HASHTABLE) {
        void *entry = NULL;
        hashtableFind(objectGetVal(o), field, &entry);
        if (entry) {
            size_t len = 0;
            char *value = entryGetValue(entry, &len);
            serverAssert(value != NULL);
            *vstr = (unsigned char *)value;
            *vlen = len;
            if (expiry) *expiry = entryGetExpiry(entry);
            return C_OK;
        }
    } else {
        serverPanic("Unknown hash encoding");
    }
    return C_ERR;
}


/* Like hashTypeGetValue() but returns an Object, which is useful for
 * interaction with the hash type outside t_hash.c.
 * The function returns NULL if the field is not found in the hash. Otherwise
 * a newly allocated string object with the value is returned. */
robj *hashTypeGetValueObject(robj *o, sds field) {
    unsigned char *vstr;
    unsigned int vlen;
    long long vll;

    if (hashTypeGetValue(o, field, &vstr, &vlen, &vll, NULL) == C_ERR) return NULL;
    if (vstr)
        return createStringObject((char *)vstr, vlen);
    else
        return createStringObjectFromLongLong(vll);
}

/* Higher level function using hashTypeGet*() to return the length of the
 * object associated with the requested field, or 0 if the field does not
 * exist. */
size_t hashTypeGetValueLength(robj *o, sds field) {
    size_t len = 0;
    unsigned char *vstr = NULL;
    unsigned int vlen = UINT_MAX;
    long long vll = LLONG_MAX;

    if (hashTypeGetValue(o, field, &vstr, &vlen, &vll, NULL) == C_OK) len = vstr ? vlen : sdigits10(vll);

    return len;
}

/* Test if the specified field exists in the given hash. Returns 1 if the field
 * exists, and 0 when it doesn't. */
int hashTypeExists(robj *o, sds field) {
    unsigned char *vstr = NULL;
    unsigned int vlen = UINT_MAX;
    long long vll = LLONG_MAX;

    return hashTypeGetValue(o, field, &vstr, &vlen, &vll, NULL) == C_OK;
}

/* Test if the value of the specified field is a string reference (stringRef).
 * Returns false if the field doesn't exist, is already expired or its value is
 * not a string reference. Listpack encoded hashes can't hold string references. */
bool hashTypeHasStringRef(robj *o, sds field) {
    if (objectGetEncoding(o) == OBJ_ENCODING_LISTPACK) return false;
    void *entry = NULL;
    if (!hashtableFind(objectGetVal(o), field, &entry)) return false;
    return entryHasStringRef(entry);
}

/* Update a hash field value with a string reference value.
 * Returns C_ERR if the hash field value not found. Otherwise, returns C_OK. */
int hashTypeUpdateAsStringRef(robj *o, sds field, const char *buf, size_t len) {
    unsigned char *vstr = NULL;
    unsigned int vlen = UINT_MAX;
    long long vll = LLONG_MAX;

    if (hashTypeGetValue(o, field, &vstr, &vlen, &vll, NULL) != C_OK) return C_ERR;
    // require HASHTABLE encoding due to aux bits and pointer storage.
    if (objectGetEncoding(o) == OBJ_ENCODING_LISTPACK) hashTypeConvert(o, OBJ_ENCODING_HASHTABLE);

    hashtable *ht = objectGetVal(o);
    void **entry_ref = hashtableFindRef(ht, field);
    entry *entry = *entry_ref;
    mstime_t expiry = entryGetExpiry(entry);
    void *new_entry = entryUpdateAsStringRef(entry, buf, len, expiry);
    bool replaced = hashtableReplaceReallocatedEntry(ht, entry, new_entry);
    serverAssert(replaced);
    hashTypeTrackUpdateEntry(o, entry, new_entry, expiry, expiry);
    return C_OK;
}

/* Add a new field, overwrite the old with the new value if it already exists.
 * Return 0 on insert and 1 on update.
 *
 * By default, the field and value SDS strings are copied if needed, so the
 * caller retains ownership of the strings passed. However this behavior
 * can be effected by passing appropriate flags (possibly bitwise OR-ed):
 *
 * HASH_SET_TAKE_FIELD -- The SDS field ownership passes to the function.
 * HASH_SET_TAKE_VALUE -- The SDS value ownership passes to the function.
 *
 * When the flags are used the caller does not need to release the passed
 * SDS string(s). It's up to the function to use the string to create a new
 * entry or to free the SDS string before returning to the caller.
 *
 * HASH_SET_COPY corresponds to no flags passed, and means the default
 * semantics of copying the values if needed.
 */
int hashTypeSet(robj *o, sds field, sds value, mstime_t expiry, int flags, bool *expired_overwritten) {
    int update = 0;
    bool is_expired = false;
    /* Check if the field is too long for listpack, and convert before adding the item.
     * This is needed for HINCRBY* case since in other commands this is handled early by
     * hashTypeTryConversion, so this check will be a NOP. */
    if (objectGetEncoding(o) == OBJ_ENCODING_LISTPACK) {
        if (sdslen(field) > server.hash_max_listpack_value || sdslen(value) > server.hash_max_listpack_value)
            hashTypeConvert(o, OBJ_ENCODING_HASHTABLE);
    }

    if (objectGetEncoding(o) == OBJ_ENCODING_LISTPACK) {
        unsigned char *zl, *fptr, *vptr;
        bool has_expiry = false;
        int volatile_delta = 0;

        zl = objectGetVal(o);
        fptr = lpFirst(zl);
        if (fptr != NULL) {
            fptr = lpFind(zl, fptr, (unsigned char *)field, sdslen(field), 1);
        }

        /* If the field exists we update its metadata expiry */
        if (fptr != NULL) {
            /* Grab pointer to the value (fptr points to the field) */
            vptr = lpNext(zl, fptr);
            serverAssert(vptr != NULL);
            /* Get pointer to the metadata field */
            unsigned char *metadata_ptr = lpGetMetadata(zl, vptr);
            has_expiry = (metadata_ptr != NULL);
            /* if we have a metadata expiry attached */
            if (has_expiry) {
                long long entry_expiry = lpGetMetadataValue(metadata_ptr);
                is_expired = checkAlreadyExpired(entry_expiry);
                if (!is_expired && flags & HASH_SET_KEEP_EXPIRY) {
                    /* If HASH_SET_KEEP_EXPIRY is true keep the original expiry */
                    expiry = entry_expiry;
                }
            }

            /* Replace value. lpReplace keeps vptr valid, so the trailing
             * metadata stays reachable without re-finding the field. */
            zl = lpReplace(zl, &vptr, (unsigned char *)value, sdslen(value));
            metadata_ptr = lpGetMetadata(zl, vptr); /* relocated by the replace */
            serverAssert(has_expiry == (metadata_ptr != NULL));

            /* Metadata transition table (had expiry -> has expiry):
             *   had & has:   refresh in place (LP_REPLACE re-encodes widths)
             *   !had & has:  attach after the value
             *   had & !has:  drop
             *   !had & !has: nothing to do */
            if (expiry != EXPIRY_NONE) {
                unsigned char intenc[LP_MAX_INT_ENCODING_LEN];
                uint64_t enclen;
                lpEncodeIntegerGetType(expiry, intenc, &enclen);
                if (has_expiry) {
                    zl = lpInsertMetadata(zl, intenc, enclen, metadata_ptr, LP_REPLACE, NULL);
                } else {
                    zl = lpInsertMetadata(zl, intenc, enclen, vptr, LP_AFTER, NULL);
                }
            } else if (has_expiry) {
                zl = lpRemoveMetadata(zl, metadata_ptr);
            }
            volatile_delta = (expiry != EXPIRY_NONE ? 1 : 0) - (has_expiry ? 1 : 0);
            update = is_expired ? 0 : 1;
        } else {
            /* Push new field/value pair onto the tail of the listpack */
            zl = lpAppend(zl, (unsigned char *)field, sdslen(field));
            zl = lpAppend(zl, (unsigned char *)value, sdslen(value));
            if (expiry != EXPIRY_NONE) {
                unsigned char intenc[LP_MAX_INT_ENCODING_LEN];
                uint64_t enclen;
                lpEncodeIntegerGetType(expiry, intenc, &enclen);
                unsigned char *eofptr = zl + lpGetTotalBytes(zl) - 1;
                zl = lpInsertMetadata(zl, intenc, enclen, eofptr, LP_BEFORE, NULL);
                volatile_delta = 1;
            }
        }

        objectSetVal(o, zl);
        hashTypeUpdateVolatileCount(o, volatile_delta);

        /* Check if the listpack needs to be converted to a hash table */
        if (hashTypeLength(o) > server.hash_max_listpack_entries) hashTypeConvert(o, OBJ_ENCODING_HASHTABLE);
    } else if (objectGetEncoding(o) == OBJ_ENCODING_HASHTABLE) {
        hashtable *ht = objectGetVal(o);

        sds v;
        if (flags & HASH_SET_TAKE_VALUE) {
            v = value;
            value = NULL;
        } else {
            v = sdsdup(value);
        }

        /* We have to ignore the TTL when setting an element. this is mainly in order to be able to update an existing expired
         * entry and not have it remain in the hashtable with the same field/value. */
        hashTypeIgnoreTTL(o, true, NULL);
        hashtablePosition position;
        void *existing;
        if (hashtableFindPositionForInsert(ht, field, &position, &existing)) {
            /* does not exist yet */
            entry *entry = entryCreate(field, v, expiry);
            hashtableInsertAtPosition(ht, entry, &position);
            /* In case an expiry is set on the new entry, we need to track it */
            if (expiry != EXPIRY_NONE) {
                hashTypeTrackEntry(o, entry);
            }
        } else {
            /* exists: replace value */
            mstime_t entry_expiry = entryGetExpiry(existing);
            /* It is possible that the entry is already expired. In this case we can override it, but we need to make sure to expire it first
             * and treat it like it did not exist. */
            is_expired = entry_expiry != EXPIRY_NONE && checkAlreadyExpired(entry_expiry);
            if (!is_expired && flags & HASH_SET_KEEP_EXPIRY) {
                /* In case the HASH_SET_KEEP_EXPIRY will force keeping the existing entry expiry. */
                expiry = entry_expiry;
            }
            void *new_entry = entryUpdate(existing, v, expiry);
            if (new_entry != existing) {
                /* It has been reallocated. */
                bool replaced = hashtableReplaceReallocatedEntry(ht, existing, new_entry);
                serverAssert(replaced);
            }

            hashTypeTrackUpdateEntry(o, existing, new_entry, entry_expiry, expiry);

            /* since we are exposed to expired entries, we must NOT reflect them as being "updated" */
            update = is_expired ? 0 : 1;
        }
        hashTypeIgnoreTTL(o, false, NULL);
    } else {
        serverPanic("Unknown hash encoding");
    }

    /* Free SDS strings we did not referenced elsewhere if the flags
     * want this function to be responsible. */
    if (flags & HASH_SET_TAKE_FIELD && field) sdsfree(field);
    if (flags & HASH_SET_TAKE_VALUE && value) sdsfree(value);
    /* Update that we lazy expired the old entry */
    if (expired_overwritten) *expired_overwritten = is_expired;
    return update;
}

/* Set expiration on the specific HASH object 'o' item indicated by 'field'.
 * returns -2 in case the provided object is NULL or the specific field was not found.
 * returns 0 if the specified flag conditions has not been met.
 * returns 1 if the expiration time was applied.
 * returns 2 when 'expire' indicate a past Unix time. In this case, if the item exists in the HASH, it will also be expired. */
static expiryModificationResult hashTypeSetExpire(robj *o, sds field, mstime_t expiry, int flag) {
    /* If no object we will return -2 */
    if (o == NULL) return EXPIRATION_MODIFICATION_NOT_EXIST;

    /* 1. Locate the field and read its current expiry (per encoding). A
     *    missing or lazily-expired field is reported as NOT_EXIST: both the
     *    listpack lookup (via hashTypeListpackFieldIsValid) and the hashtable
     *    lookup (via the validateEntry callback inside hashtableFindRef)
     *    apply the same visibility rules. */
    mstime_t current_expire = EXPIRY_NONE;
    void **entry_ref = NULL;         /* hashtable only */
    unsigned char *value_ptr = NULL; /* listpack only */
    if (objectGetEncoding(o) == OBJ_ENCODING_LISTPACK) {
        unsigned char *zl = objectGetVal(o);
        unsigned char *fptr = lpFirst(zl);
        if (fptr != NULL) fptr = lpFind(zl, fptr, (unsigned char *)field, sdslen(field), 1);
        if (fptr == NULL) return EXPIRATION_MODIFICATION_NOT_EXIST;
        value_ptr = lpNext(zl, fptr);
        serverAssert(value_ptr != NULL);
        current_expire = hashTypeListpackGetExpiry(zl, value_ptr);
        if (!hashTypeListpackFieldIsValid(current_expire)) return EXPIRATION_MODIFICATION_NOT_EXIST;
    } else {
        serverAssert(objectGetEncoding(o) == OBJ_ENCODING_HASHTABLE);
        entry_ref = hashtableFindRef(objectGetVal(o), field);
        if (entry_ref == NULL) return EXPIRATION_MODIFICATION_NOT_EXIST;
        current_expire = entryGetExpiry(*entry_ref);
    }

    /* 2. Shared condition checks. EXPIRY_NONE is treated as +inf: GT can
     *    never beat it, LT always does. */
    if ((flag & EXPIRE_NX) && current_expire != EXPIRY_NONE) return EXPIRATION_MODIFICATION_FAILED_CONDITION;
    if ((flag & EXPIRE_XX) && current_expire == EXPIRY_NONE) return EXPIRATION_MODIFICATION_FAILED_CONDITION;
    if ((flag & EXPIRE_GT) && (current_expire == EXPIRY_NONE || expiry <= current_expire))
        return EXPIRATION_MODIFICATION_FAILED_CONDITION;
    if ((flag & EXPIRE_LT) && current_expire != EXPIRY_NONE && expiry >= current_expire)
        return EXPIRATION_MODIFICATION_FAILED_CONDITION;

    /* If the ttl is set in the past, just delete the entry (we know it exists) */
    if (checkAlreadyExpired(expiry)) {
        serverAssert(hashTypeDelete(o, field));
        return EXPIRATION_MODIFICATION_EXPIRE_ASAP;
    }

    /* 3. Apply (per encoding). Nothing mutated the object since step 1 on
     *    this path, so the handles located there are still valid. */
    if (objectGetEncoding(o) == OBJ_ENCODING_LISTPACK) {
        unsigned char *zl = objectGetVal(o);
        unsigned char *metadata_ptr = lpGetMetadata(zl, value_ptr);
        unsigned char intenc[LP_MAX_INT_ENCODING_LEN];
        uint64_t enclen;
        lpEncodeIntegerGetType(expiry, intenc, &enclen);
        if (metadata_ptr) { /* refresh in place (LP_REPLACE re-encodes widths) */
            zl = lpInsertMetadata(zl, intenc, enclen, metadata_ptr, LP_REPLACE, NULL);
        } else { /* attach after the value */
            zl = lpInsertMetadata(zl, intenc, enclen, value_ptr, LP_AFTER, NULL);
        }
        objectSetVal(o, zl);
        if (!metadata_ptr) hashTypeUpdateVolatileCount(o, 1);
    } else {
        entry *current_entry = *entry_ref;
        *entry_ref = entrySetExpiry(current_entry, expiry);
        hashTypeTrackUpdateEntry(o, current_entry, *entry_ref, current_expire, expiry);
    }
    return EXPIRATION_MODIFICATION_SUCCESSFUL;
}


static expiryModificationResult hashTypePersist(robj *o, sds field) {
    /* NULL object returns -2 */
    if (o == NULL || objectGetType(o) != OBJ_HASH) return EXPIRATION_MODIFICATION_NOT_EXIST;

    if (objectGetEncoding(o) == OBJ_ENCODING_LISTPACK) {
        /* Unlike hashTypeSetExpire there are no flag conditions to evaluate,
         * so locate/inspect/clear happens in a single pass over the listpack
         * (routing through hashTypeGetFromListpack would add a second walk). */
        unsigned char *zl = objectGetVal(o);
        unsigned char *fptr = lpFirst(zl);
        if (fptr != NULL) fptr = lpFind(zl, fptr, (unsigned char *)field, sdslen(field), 1);
        if (fptr == NULL) return EXPIRATION_MODIFICATION_NOT_EXIST;

        unsigned char *vptr = lpNext(zl, fptr);
        serverAssert(vptr != NULL);
        /* Check if the field has an expiration set, if not we fail */
        unsigned char *metadata_ptr = lpGetMetadata(zl, vptr);
        if (metadata_ptr == NULL) return EXPIRATION_MODIFICATION_FAILED;

        /* A lazily-expired field is logically gone: report it as missing
         * instead of resurrecting it, and leave the reaping (and its HDEL
         * propagation) to the active-expiry cycle. The shared visibility
         * predicate keeps the boundary and the expiration policy in sync
         * with the hashtable encoding. */
        long long entry_expiry = lpGetMetadataValue(metadata_ptr);
        if (!hashTypeListpackFieldIsValid(entry_expiry)) return EXPIRATION_MODIFICATION_NOT_EXIST;

        /* Remove the metadata entry; its presence implies the value exists. */
        zl = lpRemoveMetadata(zl, metadata_ptr);
        objectSetVal(o, zl);
        hashTypeUpdateVolatileCount(o, -1);
        return EXPIRATION_MODIFICATION_SUCCESSFUL;
    }

    hashtable *ht = objectGetVal(o);
    void **entry_ref = NULL;
    if ((entry_ref = hashtableFindRef(ht, field))) {
        entry *current_entry = *entry_ref;
        mstime_t current_expire = entryGetExpiry(current_entry);
        if (current_expire != EXPIRY_NONE) {
            hashTypeUntrackEntry(o, current_entry);
            *entry_ref = entrySetExpiry(current_entry, EXPIRY_NONE);
            return EXPIRATION_MODIFICATION_SUCCESSFUL;
        }
        return EXPIRATION_MODIFICATION_FAILED; // If the found element has no expiration set, return -1
    }
    return EXPIRATION_MODIFICATION_NOT_EXIST; // Did not find any element return -2
}

/* Delete an element from a hash.
 * Return true on deleted and false on not found. */
bool hashTypeDelete(robj *o, sds field) {
    bool deleted = false;
    serverAssert(o && objectGetType(o) == OBJ_HASH);
    if (objectGetEncoding(o) == OBJ_ENCODING_LISTPACK) {
        unsigned char *zl, *fptr;

        zl = objectGetVal(o);
        fptr = lpFirst(zl);
        if (fptr != NULL) {
            fptr = lpFind(zl, fptr, (unsigned char *)field, sdslen(field), 1);
            if (fptr != NULL) {
                unsigned char *value_ptr = lpNext(zl, fptr);
                serverAssert(value_ptr != NULL);

                long long entry_expiry = hashTypeListpackGetExpiry(zl, value_ptr);
                bool was_volatile = lpGetMetadata(zl, value_ptr) != NULL;
                if (!hashTypeListpackFieldIsValid(entry_expiry)) return false;

                /* Delete field and value; metadata entries trailing the pair
                 * are deleted along with it. */
                zl = lpDeleteRangeWithEntry(zl, &fptr, 2);

                objectSetVal(o, zl);
                if (was_volatile) hashTypeUpdateVolatileCount(o, -1);
                deleted = true;
            }
        }
    } else if (objectGetEncoding(o) == OBJ_ENCODING_HASHTABLE) {
        hashtable *ht = objectGetVal(o);
        void *entry = NULL;
        deleted = hashtablePop(ht, field, &entry);
        if (deleted) {
            hashTypeUntrackEntry(o, entry);
            entryFree(entry);
        }
    } else {
        serverPanic("Unknown hash encoding");
    }
    return deleted;
}

/* Return the number of elements in a hash. */
unsigned long hashTypeLength(const robj *o) {
    switch (objectGetEncoding(o)) {
    case OBJ_ENCODING_LISTPACK:
        return lpLength(objectGetVal(o)) / 2;
    case OBJ_ENCODING_HASHTABLE:
        return hashtableSize((const hashtable *)objectGetVal(o));
    default:
        serverPanic("Unknown hash encoding");
        return ULONG_MAX;
    }
}

void hashTypeInitIterator(robj *subject, hashTypeIterator *hi) {
    hi->subject = subject;
    hi->encoding = subject->encoding;
    hi->iterator_type = HASH_ITER_ALL;
    hi->include_expired = false;

    if (hi->encoding == OBJ_ENCODING_LISTPACK) {
        hi->fptr = NULL;
        hi->vptr = NULL;
    } else if (hi->encoding == OBJ_ENCODING_HASHTABLE) {
        hashtableInitIterator(&hi->iter, objectGetVal(subject), 0);
    } else {
        serverPanic("Unknown hash encoding");
    }
}

void hashTypeInitVolatileIterator(robj *subject, hashTypeIterator *hi, bool include_expired) {
    hi->subject = subject;
    hi->encoding = subject->encoding;
    hi->iterator_type = HASH_ITER_VOLATILE;
    hi->include_expired = include_expired;

    if (hi->encoding == OBJ_ENCODING_LISTPACK) {
        hi->fptr = NULL;
        hi->vptr = NULL;
    } else if (hi->encoding == OBJ_ENCODING_HASHTABLE) {
        vsetInitIterator(hashTypeGetVolatileSet(subject), &hi->viter);
    } else {
        serverPanic("Unknown hash encoding");
    }
}

void hashTypeInitPersistentIterator(robj *subject, hashTypeIterator *hi) {
    hi->subject = subject;
    hi->encoding = subject->encoding;
    hi->iterator_type = HASH_ITER_PERSISTENT;
    hi->include_expired = false;

    if (hi->encoding == OBJ_ENCODING_LISTPACK) {
        hi->fptr = NULL;
        hi->vptr = NULL;
    } else if (hi->encoding == OBJ_ENCODING_HASHTABLE) {
        hashtableInitIterator(&hi->iter, objectGetVal(subject), 0);
    } else {
        serverPanic("Unknown hash encoding");
    }
}

void hashTypeResetIterator(hashTypeIterator *hi) {
    if (hi->encoding == OBJ_ENCODING_HASHTABLE) {
        if (hi->iterator_type == HASH_ITER_ALL || hi->iterator_type == HASH_ITER_PERSISTENT) {
            hashtableCleanupIterator(&hi->iter);
        } else {
            vsetResetIterator(&hi->viter);
        }
    }
}

/* Move to the next entry in the hash. Return C_OK when the next entry
 * could be found and C_ERR when the iterator reaches the end. */
int hashTypeNext(hashTypeIterator *hi) {
    if (hi->encoding == OBJ_ENCODING_LISTPACK) {
        while (1) {
            unsigned char *zl;
            unsigned char *fptr, *vptr;

            zl = objectGetVal(hi->subject);
            fptr = hi->fptr;
            vptr = hi->vptr;

            if (fptr == NULL) {
                /* Initialize cursor */
                serverAssert(vptr == NULL);
                fptr = lpFirst(zl);
            } else {
                /* Advance cursor (lpNext transparently skips metadata) */
                serverAssert(vptr != NULL);
                fptr = lpNext(zl, vptr);
            }
            if (fptr == NULL) return C_ERR;

            /* Grab pointer to the value (fptr points to the field) */
            vptr = lpNext(zl, fptr);
            serverAssert(vptr != NULL);

            unsigned char *metadata_ptr = lpGetMetadata(zl, vptr);
            /* Advance the cursor now, before any skip decision, so the next
             * iteration resumes from this pair (the loop re-reads hi->vptr
             * at the top to advance). */
            hi->fptr = fptr;
            hi->vptr = vptr;

            if (hi->iterator_type == HASH_ITER_VOLATILE) {
                /* VOLATILE skips pairs with no metadata */
                if (metadata_ptr == NULL) continue;
            } else if (hi->iterator_type == HASH_ITER_PERSISTENT) {
                /* PERSISTENT skips pairs with metadata */
                if (metadata_ptr != NULL) continue;
            }

            /* Skip fields not visible in the current context (matches the
             * hashtable iterator, which filters expired entries via
             * validateEntry semantics). */
            if (!hi->include_expired && metadata_ptr != NULL) {
                int64_t expiry = lpGetMetadataValue(metadata_ptr);
                if (!hashTypeListpackFieldIsValid(expiry)) continue;
            }
            break;
        }
    } else if (hi->encoding == OBJ_ENCODING_HASHTABLE) {
        if (hi->iterator_type == HASH_ITER_ALL || hi->iterator_type == HASH_ITER_PERSISTENT) {
            /* on a persistent iterator skip entries with expiry */
            if (hi->iterator_type == HASH_ITER_PERSISTENT) {
                do {
                    if (!hashtableNext(&hi->iter, &hi->next)) return C_ERR;
                } while (entryHasExpiry(hi->next));
            } else {
                if (!hashtableNext(&hi->iter, &hi->next)) return C_ERR;
            }
        } else {
            do {
                /* vsetNext can return ghost entries if not reaped. Use the
                 * validateEntry callback (not raw entryIsExpired) so the skip
                 * honors the expiration policy, like hashtableNext does. */
                if (!vsetNext(&hi->viter, &hi->next)) return C_ERR;
            } while (!hi->include_expired && !hashHashtableTypeValidate(NULL, hi->next));
        }
    } else {
        serverPanic("Unknown hash encoding");
    }
    return C_OK;
}

/* Get the field or value at iterator cursor, for an iterator on a hash value
 * encoded as a listpack. Prototype is similar to `hashTypeGetFromListpack`. */
void hashTypeCurrentFromListpack(hashTypeIterator *hi,
                                 int what,
                                 unsigned char **vstr,
                                 unsigned int *vlen,
                                 long long *vll) {
    serverAssert(hi->encoding == OBJ_ENCODING_LISTPACK);

    if (what & OBJ_HASH_FIELD) {
        *vstr = lpGetValue(hi->fptr, vlen, vll);
    } else {
        *vstr = lpGetValue(hi->vptr, vlen, vll);
    }
}

/* Get the field or value at iterator cursor, for an iterator on a hash value
 * encoded as a hash table. Prototype is similar to
 * `hashTypeGetFromHashTable`. */
char *hashTypeCurrentFromHashTable(hashTypeIterator *hi, int what, size_t *len) {
    serverAssert(hi->encoding == OBJ_ENCODING_HASHTABLE);

    if (what & OBJ_HASH_FIELD) {
        sds key = entryGetField(hi->next);
        *len = sdslen(key);
        return key;
    }
    return entryGetValue(hi->next, len);
}

/* Return the field or value at the current iterator position as a new
 * SDS string. */
sds hashTypeCurrentObjectNewSds(hashTypeIterator *hi, int what) {
    unsigned char *vstr = NULL;
    if (hi->encoding == OBJ_ENCODING_LISTPACK) {
        long long vll;
        unsigned int vlen;
        hashTypeCurrentFromListpack(hi, what, &vstr, &vlen, &vll);
        if (vstr) return sdsnewlen(vstr, vlen);
        return sdsfromlonglong(vll);
    }
    if (hi->encoding == OBJ_ENCODING_HASHTABLE) {
        size_t vlen;
        vstr = (unsigned char *)hashTypeCurrentFromHashTable(hi, what, &vlen);
        return sdsnewlen(vstr, vlen);
    }
    serverPanic("Unknown hash encoding");
}

robj *hashTypeLookupWriteOrCreate(client *c, robj *key) {
    robj *o = lookupKeyWrite(c->db, key);
    if (checkType(c, o, OBJ_HASH)) return NULL;

    if (o == NULL) {
        o = createHashObject();
        dbAdd(c->db, key, &o);
    }
    return o;
}

long long hashTypeCurrentExpiry(robj *o, hashTypeIterator *hi) {
    if (objectGetEncoding(o) == OBJ_ENCODING_LISTPACK) {
        return hashTypeListpackGetExpiry(objectGetVal(o), hi->vptr);
    } else if (objectGetEncoding(o) == OBJ_ENCODING_HASHTABLE) {
        return entryGetExpiry(hi->next);
    }

    serverPanic("Unknown encoding type");
}

void hashTypeConvertListpack(robj *o, int enc) {
    serverAssert(objectGetEncoding(o) == OBJ_ENCODING_LISTPACK);

    if (enc == OBJ_ENCODING_LISTPACK) {
        /* Nothing to do... */

    } else if (enc == OBJ_ENCODING_HASHTABLE) {
        hashTypeIterator hi;
        /* Whether any entry we actually carried over has an expiry. Derived
         * from the entries themselves rather than from the aggregate header,
         * which a half-built listpack does not have yet: the RDB loader
         * installs it only after its listpack loop. */
        bool has_volatile = false;

        hashtable *ht = hashtableCreate(&hashHashtableType);

        /* Presize the hashtable to avoid rehashing */
        hashtableExpand(ht, hashTypeLength(o));

        /* Iterate with TTLs ignored so logically-expired fields survive the
         * conversion and are reaped normally. */
        bool prev_state = false;
        hashTypeIgnoreTTL(o, true, &prev_state);
        hashTypeInitIterator(o, &hi);
        while (hashTypeNext(&hi) != C_ERR) {
            sds field = hashTypeCurrentObjectNewSds(&hi, OBJ_HASH_FIELD);
            sds value = hashTypeCurrentObjectNewSds(&hi, OBJ_HASH_VALUE);
            /* Get expiry for this field from the metadata value */
            long long expiry = hashTypeCurrentExpiry(o, &hi);
            if (expiry != EXPIRY_NONE) has_volatile = true;
            entry *entry = entryCreate(field, value, expiry);
            sdsfree(field);
            if (!hashtableAdd(ht, entry)) {
                entryFree(entry);
                hashTypeResetIterator(&hi); /* Needed for gcc ASAN */
                if (!server.hide_user_data_from_log) {
                    serverLogHexDump(LL_WARNING, "listpack with dup elements dump", objectGetVal(o),
                                     lpBytes(objectGetVal(o)));
                }
                serverPanic("Listpack corruption detected");
            }
        }
        hashTypeResetIterator(&hi);
        zfree(objectGetVal(o));
        objectSetEncoding(o, OBJ_ENCODING_HASHTABLE);
        objectSetVal(o, ht);

        /* Register entries carrying an expiry in the volatile set. This must
         * happen after the object points at the new hashtable (the set lives
         * in the hashtable metadata). Without it the fields would neither be
         * actively reaped nor lazily hidden after conversion, and the
         * db-level volatile-keys tracking would go stale, leaving a dangling
         * object pointer for the active-expire cron. Skip validation: the
         * first tracked entry creates the volatile set and switches the
         * hashtable to the TTL-validating type, which would otherwise make
         * the iterator skip every later already-expired entry, leaving it
         * untracked. */
        if (has_volatile) {
            hashtableIterator iter;
            hashtableInitIterator(&iter, ht, HASHTABLE_ITER_SKIP_VALIDATION);
            void *next;
            while (hashtableNext(&iter, &next)) {
                if (entryGetExpiry(next) != EXPIRY_NONE) hashTypeTrackEntry(o, next);
            }
            hashtableCleanupIterator(&iter);
        }

        /* Restore the scope we were called in. By now the object is hashtable
         * encoded, so this sets the hashtable type rather than the listpack
         * flag, which is what an enclosing ignore bracket needs. */
        hashTypeIgnoreTTL(o, prev_state, NULL);
    } else {
        serverPanic("Unknown hash encoding");
    }
}

void hashTypeConvert(robj *o, int enc) {
    if (objectGetEncoding(o) == OBJ_ENCODING_LISTPACK) {
        hashTypeConvertListpack(o, enc);
    } else if (objectGetEncoding(o) == OBJ_ENCODING_HASHTABLE) {
        serverPanic("Not implemented");
    } else {
        serverPanic("Unknown hash encoding");
    }
}

/* This is a helper function for the COPY command.
 * Duplicate a hash object, with the guarantee that the returned object
 * has the same encoding as the original one.
 *
 * The resulting object always has refcount set to 1 */
robj *hashTypeDup(robj *o) {
    robj *hobj;
    hashTypeIterator hi;

    serverAssert(objectGetType(o) == OBJ_HASH);

    if (objectGetEncoding(o) == OBJ_ENCODING_LISTPACK) {
        unsigned char *zl = objectGetVal(o);
        size_t sz = lpBytes(zl);
        unsigned char *new_zl = zmalloc(sz);
        memcpy(new_zl, zl, sz);
        hobj = createObject(OBJ_HASH, new_zl);
        hobj->encoding = OBJ_ENCODING_LISTPACK;
    } else if (objectGetEncoding(o) == OBJ_ENCODING_HASHTABLE) {
        hashtable *ht = hashtableCreate(&hashHashtableType);
        hashtableExpand(ht, hashtableSize((const hashtable *)objectGetVal(o)));
        hobj = createObject(OBJ_HASH, ht);
        hobj->encoding = OBJ_ENCODING_HASHTABLE;

        /* Copy logically-expired fields too, like the listpack branch does. A
         * replica applying the same COPY ignores field expiry and keeps them,
         * so dropping them here means their deletion is never propagated. The
         * reaper deletes them from the copy and propagates it. */
        bool prev_state = false;
        hashTypeIgnoreTTL(o, true, &prev_state);
        hashTypeInitIterator(o, &hi);
        while (hashTypeNext(&hi) != C_ERR) {
            /* Extract a field-value pair from an original hash object.*/
            size_t len;
            sds field = entryGetField(hi.next);
            char *value_str = entryGetValue(hi.next, &len);
            mstime_t expiry = entryGetExpiry(hi.next);
            /* Add a field-value pair to a new hash object. */
            sds value = sdsnewlen(value_str, len);
            entry *entry = entryCreate(field, value, expiry);
            hashtableAdd(ht, entry);
            if (expiry != EXPIRY_NONE)
                hashTypeTrackEntry(hobj, entry);
        }
        hashTypeResetIterator(&hi);
        hashTypeIgnoreTTL(o, prev_state, NULL);
    } else {
        serverPanic("Unknown hash encoding");
    }
    return hobj;
}

/* Create a new sds string from the listpack entry. */
sds hashSdsFromListpackEntry(listpackEntry *e) {
    return e->sval ? sdsnewlen(e->sval, e->slen) : sdsfromlonglong(e->lval);
}

/* Reply with bulk string from the listpack entry. */
void hashReplyFromListpackEntry(client *c, listpackEntry *e) {
    if (e->sval)
        addReplyBulkCBuffer(c, e->sval, e->slen);
    else
        addReplyBulkLongLong(c, e->lval);
}

/* Forward declaration; hashTypeCurrentToEntry is defined with the hash
 * iterator helpers further below. */
static inline void hashTypeCurrentToEntry(hashTypeIterator *hi, int withvalues, listpackEntry *f, listpackEntry *v);

/* Return random element from a non empty hash.
 * 'field' and 'val' will be set to hold the element.
 * The memory in them is not to be freed or modified by the caller.
 * 'val' can be NULL in which case it's not extracted.
 * Return C_ERR in case no random element was found (when all existing elements are expired).
 * Return C_OK otherwise. */
static int hashTypeRandomElement(robj *hashobj, unsigned long hashsize, listpackEntry *field, listpackEntry *val) {
    if (hashsize == 0) return C_ERR;

    bool has_volatile = hashTypeHasVolatileFields(hashobj);

    if (hashobj->encoding == OBJ_ENCODING_HASHTABLE) {
        /* Fast path: O(1)-expected fair-random probe, rejecting expired
         * ("ghost") entries. Also serves the non-volatile case, where the
         * first probe is always live. */
        void *e = NULL;
        int maxtries = 100;
        hashTypeIgnoreTTL(hashobj, true, NULL);
        while (maxtries--) {
            hashtableFairRandomEntry(objectGetVal(hashobj), &e);
            if (!entryIsExpired(e)) break; /* found a live entry */
            e = NULL;
        }
        hashTypeIgnoreTTL(hashobj, false, NULL);
        if (e != NULL) {
            sds sds_field = entryGetField(e);
            field->sval = (unsigned char *)sds_field;
            field->slen = sdslen(sds_field);
            if (val) val->sval = (unsigned char *)entryGetValue(e, (size_t *)&val->slen);
            return C_OK;
        }
        /* Probe defeated by dense ghosts: fall through to the reservoir. */
    } else if (hashobj->encoding == OBJ_ENCODING_LISTPACK) {
        if (!has_volatile) {
            /* No volatile fields: every pair is live, fetch directly. */
            lpRandomPair(objectGetVal(hashobj), hashsize, field, val);
            return C_OK;
        }
        /* Volatile listpack: fall through to the reservoir. */
    } else {
        serverPanic("Unknown hash encoding");
    }

    /* Only a hash with volatile fields can reach here; every non-volatile
     * hash is served by the fast paths above. */
    serverAssert(has_volatile);

    /* Reservoir (k=1): we failed to locate a random non-expired element, so
     * pick one uniformly in a single read-only pass over the live fields. */
    hashTypeIterator hi;
    unsigned long seen = 0;
    int found = 0;
    listpackEntry cf, cv;
    hashTypeInitIterator(hashobj, &hi);
    while (hashTypeNext(&hi) != C_ERR) {
        if (rand() % ++seen == 0) {
            hashTypeCurrentToEntry(&hi, val != NULL, &cf, val ? &cv : NULL);
            found = 1;
        }
    }
    hashTypeResetIterator(&hi);
    if (!found) return C_ERR; /* all fields expired */
    *field = cf;
    if (val) *val = cv;
    return C_OK;
}

/*-----------------------------------------------------------------------------
 * Hash type commands
 *----------------------------------------------------------------------------*/

void hincrbyCommand(client *c) {
    long long value, incr, oldvalue;
    robj *o;
    sds new;
    unsigned char *vstr;
    unsigned int vlen;
    mstime_t expiry = EXPIRY_NONE;

    if (getLongLongFromObjectOrReply(c, c->argv[3], &incr, NULL) != C_OK) return;
    if ((o = hashTypeLookupWriteOrCreate(c, c->argv[1])) == NULL) return;
    if (hashTypeGetValue(o, objectGetVal(c->argv[2]), &vstr, &vlen, &value, &expiry) == C_OK) {
        if (vstr) {
            if (string2ll((char *)vstr, vlen, &value) == 0) {
                addReplyError(c, "hash value is not an integer");
                return;
            }
        } /* Else hashTypeGetValue() already stored it into &value */
    } else {
        value = 0;
    }

    oldvalue = value;
    if ((incr < 0 && oldvalue < 0 && incr < (LLONG_MIN - oldvalue)) ||
        (incr > 0 && oldvalue > 0 && incr > (LLONG_MAX - oldvalue))) {
        addReplyError(c, "increment or decrement would overflow");
        return;
    }
    value += incr;
    new = sdsfromlonglong(value);
    bool has_volatile_fields = hashTypeHasVolatileFields(o);
    bool expired_overwritten = false;
    hashTypeSet(o, objectGetVal(c->argv[2]), new, expiry, HASH_SET_TAKE_VALUE, &expired_overwritten);
    if (has_volatile_fields != hashTypeHasVolatileFields(o)) {
        dbUpdateObjectWithVolatileItemsTracking(c->db, o);
    }
    signalModifiedKey(c, c->db, c->argv[1]);
    /* In case we overitten an expired field, we need to act as if it was just expired */
    if (expired_overwritten) {
        server.stat_expiredfields++;
        notifyKeyspaceEvent(NOTIFY_HASH, "hexpired", c->argv[1], c->db->id);
    }
    notifyKeyspaceEvent(NOTIFY_HASH, "hincrby", c->argv[1], c->db->id);
    server.dirty++;
    addReplyLongLong(c, value);

    /* Always replicate HINCRBY as an HSET or HSETEX command with the final value
     * when hash has volatile item, since we do not know what will the field state be when the command reach the replica.
     * HSET is used to override the resulting value and HSETEX is used in order to maintain the expiration time on the target. */
    if (has_volatile_fields) {
        robj *newobj = createStringObjectFromLongLong(value);
        if (expiry == EXPIRY_NONE) {
            rewriteClientCommandArgument(c, 0, shared.hset);
            rewriteClientCommandArgument(c, 3, newobj);
            decrRefCount(newobj);
        } else {
            int new_argc = 8; /* HSETEX(1) + key(2) + PXAT(3) + unix-time-milliseconds(4) + FIELDS(5) + numfields(6) + field(7) + value(8) */
            robj **new_argv = zmalloc(sizeof(robj *) * (8));
            robj *milliseconds_obj = createStringObjectFromLongLong(expiry);
            new_argv[0] = shared.hsetex;
            new_argv[1] = c->argv[1];
            incrRefCount(c->argv[1]);
            new_argv[2] = shared.pxat;
            new_argv[3] = milliseconds_obj;
            new_argv[4] = shared.fields;
            new_argv[5] = shared.integers[1];
            new_argv[6] = c->argv[2];
            incrRefCount(c->argv[2]);
            new_argv[7] = newobj;
            replaceClientCommandVector(c, new_argc, new_argv);
        }
    }
}

void hincrbyfloatCommand(client *c) {
    long double value, incr;
    long long ll;
    robj *o;
    sds new;
    unsigned char *vstr;
    unsigned int vlen;
    mstime_t expiry = EXPIRY_NONE;

    if (getLongDoubleFromObjectOrReply(c, c->argv[3], &incr, NULL) != C_OK) return;
    if (isinf(incr)) {
        addReplyError(c, "value is NaN or Infinity");
        return;
    }
    if ((o = hashTypeLookupWriteOrCreate(c, c->argv[1])) == NULL) return;

    if (hashTypeGetValue(o, objectGetVal(c->argv[2]), &vstr, &vlen, &ll, &expiry) == C_OK) {
        if (vstr) {
            if (string2ld((char *)vstr, vlen, &value) == 0) {
                addReplyError(c, "hash value is not a float");
                return;
            }
        } else {
            value = (long double)ll;
        }
    } else {
        value = 0;
    }

    value += incr;
    if (isinf(value)) {
        addReplyError(c, "increment would produce NaN or Infinity");
        return;
    }

    char buf[MAX_LONG_DOUBLE_CHARS];
    int len = ld2string(buf, sizeof(buf), value, LD_STR_HUMAN);
    new = sdsnewlen(buf, len);
    bool has_volatile_fields = hashTypeHasVolatileFields(o);
    bool expired_overwritten = false;
    hashTypeSet(o, objectGetVal(c->argv[2]), new, expiry, HASH_SET_TAKE_VALUE, &expired_overwritten);
    if (has_volatile_fields != hashTypeHasVolatileFields(o)) {
        dbUpdateObjectWithVolatileItemsTracking(c->db, o);
    }
    signalModifiedKey(c, c->db, c->argv[1]);
    /* In case we overitten an expired field, we need to act as if it was just expired */
    if (expired_overwritten) {
        server.stat_expiredfields++;
        notifyKeyspaceEvent(NOTIFY_HASH, "hexpired", c->argv[1], c->db->id);
    }
    notifyKeyspaceEvent(NOTIFY_HASH, "hincrbyfloat", c->argv[1], c->db->id);
    server.dirty++;
    addReplyBulkCBuffer(c, buf, len);

    /* Always replicate HINCRBYFLOAT as an HSET or HSETEX command with the final value
     * in order to make sure that differences in float precision or formatting
     * will not create differences in replicas or after an AOF restart.
     * HSETEX is used in order to maintain the expiration time on the target. */
    robj *newobj;
    newobj = createRawStringObject(buf, len);
    if (expiry == EXPIRY_NONE) {
        rewriteClientCommandArgument(c, 0, shared.hset);
        rewriteClientCommandArgument(c, 3, newobj);
        decrRefCount(newobj);
    } else {
        int new_argc = 8; /* HSETEX(1) + key(2) + PXAT(3) + unix-time-milliseconds(4) + FIELDS(5) + numfields(6) + field(7) + value(8) */
        robj **new_argv = zmalloc(sizeof(robj *) * (8));
        robj *milliseconds_obj = createStringObjectFromLongLong(expiry);
        new_argv[0] = shared.hsetex;
        new_argv[1] = c->argv[1];
        incrRefCount(c->argv[1]);
        new_argv[2] = shared.pxat;
        new_argv[3] = milliseconds_obj;
        new_argv[4] = shared.fields;
        new_argv[5] = shared.integers[1];
        new_argv[6] = c->argv[2];
        incrRefCount(c->argv[2]);
        new_argv[7] = newobj;
        replaceClientCommandVector(c, new_argc, new_argv);
    }
}

static void addHashFieldToPreparedReply(writePreparedClient *wpc, robj *o, sds field) {
    if (o == NULL) {
        addWritePreparedReplyNull(wpc);
        return;
    }

    unsigned char *vstr = NULL;
    unsigned int vlen = UINT_MAX;
    long long vll = LLONG_MAX;

    if (hashTypeGetValue(o, field, &vstr, &vlen, &vll, NULL) == C_OK) {
        if (vstr) {
            addWritePreparedReplyBulkCBuffer(wpc, vstr, vlen);
        } else {
            addWritePreparedReplyBulkLongLong(wpc, vll);
        }
    } else {
        addWritePreparedReplyNull(wpc);
    }
}

static void addHashFieldToReply(client *c, robj *o, sds field) {
    writePreparedClient *wpc = prepareClientForFutureWrites(c);
    if (!wpc) return;
    addHashFieldToPreparedReply(wpc, o, field);
}

static void addHashEntryToReply(writePreparedClient *wpc, const entry *hash_entry) {
    if (hash_entry == NULL) {
        addWritePreparedReplyNull(wpc);
        return;
    }

    size_t len = 0;
    char *value = entryGetValue(hash_entry, &len);
    serverAssert(value != NULL);
    addWritePreparedReplyBulkCBuffer(wpc, value, len);
}

static void hmgetReplyWithHashtable(writePreparedClient *wpc, hashtable *ht, robj **fields, size_t count) {
    const void *keys[HASH_FIND_BATCH_SIZE];
    void *found_entries[HASH_FIND_BATCH_SIZE];
    while (count) {
        size_t batch = count > HASH_FIND_BATCH_SIZE ? HASH_FIND_BATCH_SIZE : count;

        for (size_t i = 0; i < batch; i++) {
            keys[i] = objectGetVal(fields[i]);
        }

        uint32_t result = hashtableFindBatch(ht, (int)batch, keys, found_entries);

        for (size_t i = 0; i < batch; i++) {
            addHashEntryToReply(wpc, (result >> i) & 1 ? found_entries[i] : NULL);
        }

        fields += batch;
        count -= batch;
    }
}

void hgetCommand(client *c) {
    robj *o;

    if ((o = lookupKeyReadOrReply(c, c->argv[1], shared.null[c->resp])) == NULL || checkType(c, o, OBJ_HASH)) return;
    addHashFieldToReply(c, o, objectGetVal(c->argv[2]));
}

static void hmgetReplyWithListpack(writePreparedClient *wpc, unsigned char *zl, robj **fields, size_t count) {
    sds keys[LP_FIND_BATCH_MAX_SIZE];
    unsigned char *found[LP_FIND_BATCH_MAX_SIZE];
    while (count) {
        size_t batch = count > LP_FIND_BATCH_MAX_SIZE ? LP_FIND_BATCH_MAX_SIZE : count;

        for (size_t i = 0; i < batch; i++) keys[i] = objectGetVal(fields[i]);
        lpFindBatch(zl, keys, (int)batch, 1, found);

        for (size_t i = 0; i < batch; i++) {
            unsigned char *vptr = found[i] ? lpNext(zl, found[i]) : NULL;
            if (vptr == NULL || !hashTypeListpackFieldIsValid(hashTypeListpackGetExpiry(zl, vptr))) {
                addWritePreparedReplyNull(wpc);
                continue;
            }
            unsigned int vlen;
            long long vll;
            unsigned char *vstr = lpGetValue(vptr, &vlen, &vll);
            if (vstr) {
                addWritePreparedReplyBulkCBuffer(wpc, vstr, vlen);
            } else {
                addWritePreparedReplyBulkLongLong(wpc, vll);
            }
        }

        fields += batch;
        count -= batch;
    }
}

void hmgetCommand(client *c) {
    robj *o;
    size_t count = c->argc - 2;

    /* Don't abort when the key cannot be found. Non-existing keys are empty
     * hashes, where HMGET should respond with a series of null bulks. */
    o = lookupKeyRead(c->db, c->argv[1]);

    if (checkType(c, o, OBJ_HASH)) return;

    writePreparedClient *wpc = prepareClientForFutureWrites(c);
    if (!wpc) return;
    addWritePreparedReplyArrayLen(wpc, count);

    if (o == NULL) {
        for (size_t i = 0; i < count; i++) {
            addWritePreparedReplyNull(wpc);
        }
        return;
    }

    /* Prefer hashtable batch lookup to improve performance. */
    if (o->encoding == OBJ_ENCODING_HASHTABLE && count > 1) {
        hmgetReplyWithHashtable(wpc, objectGetVal(o), c->argv + 2, count);
        return;
    }
    /* Likewise, look up many fields in a single pass over a listpack. */
    if (o->encoding == OBJ_ENCODING_LISTPACK && count >= LP_FIND_BATCH_MIN_SIZE) {
        hmgetReplyWithListpack(wpc, objectGetVal(o), c->argv + 2, count);
        return;
    }

    for (size_t i = 0; i < count; i++) {
        addHashFieldToPreparedReply(wpc, o, objectGetVal(c->argv[i + 2]));
    }
}

/* Loading and the replication stream ignore field expiry, so the propagated command must omit the expired fields.
 * The command cannot tell expired fields from missing fields, so it skips both. Allocate the new argv and copy the
 * fields before the first skipped one into it, at 'dst'. */
static robj **createChangedFieldsArgv(client *c, size_t size, int dst, int fields_index, int first_skipped, int *argc) {
    robj **new_argv = zcalloc(sizeof(robj *) * size);
    for (int i = fields_index; i < first_skipped; i++) {
        new_argv[dst++] = c->argv[i];
        incrRefCount(c->argv[i]);
    }
    *argc = dst;
    return new_argv;
}

void hdelCommand(client *c) {
    robj *o;
    int j, deleted = 0;
    bool keyremoved = false;
    robj **new_argv = NULL;
    int new_argc = 0, skipped = 0;

    if ((o = lookupKeyWriteOrReply(c, c->argv[1], shared.czero)) == NULL || checkType(c, o, OBJ_HASH)) return;

    bool hash_volatile_items = hashTypeHasVolatileFields(o);
    if (o->encoding == OBJ_ENCODING_HASHTABLE) hashtablePauseAutoShrink(objectGetVal(o));
    for (j = 2; j < c->argc; j++) {
        if (hashTypeDelete(o, objectGetVal(c->argv[j]))) {
            if (skipped) {
                if (!new_argv) new_argv = createChangedFieldsArgv(c, c->argc, 2, 2, skipped, &new_argc);
                new_argv[new_argc++] = c->argv[j];
                incrRefCount(c->argv[j]);
            }
            deleted++;
            if (hashTypeLength(o) == 0) {
                if (hash_volatile_items) dbUntrackKeyWithVolatileItems(c->db, o);
                dbDelete(c->db, c->argv[1]); /* Please note that this will also remove the tracking from the kvstore */
                keyremoved = true;
                break;
            }
        } else if (hash_volatile_items && !skipped) {
            skipped = j;
        }
    }
    if (!keyremoved && o->encoding == OBJ_ENCODING_HASHTABLE) hashtableResumeAutoShrink(objectGetVal(o));
    if (deleted) {
        if (!keyremoved && hash_volatile_items != hashTypeHasVolatileFields(o)) {
            dbUpdateObjectWithVolatileItemsTracking(c->db, o);
        }
        if (skipped) {
            if (!new_argv) new_argv = createChangedFieldsArgv(c, c->argc, 2, 2, skipped, &new_argc);
            new_argv[0] = shared.hdel;
            new_argv[1] = c->argv[1];
            incrRefCount(c->argv[1]);
            replaceClientCommandVector(c, new_argc, new_argv);
        }
        signalModifiedKey(c, c->db, c->argv[1]);
        notifyKeyspaceEvent(NOTIFY_HASH, "hdel", c->argv[1], c->db->id);
        if (keyremoved) notifyKeyspaceEvent(NOTIFY_GENERIC, "del", c->argv[1], c->db->id);
        server.dirty += deleted;
    }
    addReplyLongLong(c, deleted);
}

void hgetdelCommand(client *c) {
    /* argv: [0]=HGETDEL, [1]=key, [2]=FIELDS, [3]=numfields, [4...]=fields */
    int fields_index = 4;
    int i, deleted = 0;
    long long num_fields = 0;
    bool keyremoved = false;

    if (strcasecmp(objectGetVal(c->argv[fields_index - 2]), "fields")) {
        addReplyErrorObject(c, shared.syntaxerr);
        return;
    }

    if (getLongLongFromObjectOrReply(c, c->argv[fields_index - 1], &num_fields, NULL) != C_OK) return;

    /* Check that the parsed fields number matches the real provided number of fields */
    if (!num_fields || num_fields != (c->argc - fields_index)) {
        addReplyError(c, "numfields should be greater than 0 and match the provided number of fields");
        return;
    }

    /* Don't abort when the key cannot be found. Non-existing keys are empty
     * hashes, where HGETDEL should respond with a series of null bulks. */
    robj *o = lookupKeyWrite(c->db, c->argv[1]);
    if (checkType(c, o, OBJ_HASH)) return;

    bool hash_volatile_items = hashTypeHasVolatileFields(o);
    robj **new_argv = NULL;
    int new_argc = 0, skipped = 0;
    if (o && o->encoding == OBJ_ENCODING_HASHTABLE) hashtablePauseAutoShrink(objectGetVal(o));

    initDeferredReplyBuffer(c);

    /* Reply with array of values and delete at the same time */
    addReplyArrayLen(c, num_fields);
    for (i = fields_index; i < c->argc; i++) {
        addHashFieldToReply(c, o, objectGetVal(c->argv[i]));

        /* If hash doesn't exist, continue as already replied with NULL */
        if (o == NULL) continue;
        if (hashTypeDelete(o, objectGetVal(c->argv[i]))) {
            if (skipped) {
                if (!new_argv) new_argv = createChangedFieldsArgv(c, 2 + num_fields, 2, fields_index, skipped, &new_argc);
                new_argv[new_argc++] = c->argv[i];
                incrRefCount(c->argv[i]);
            }
            deleted++;
            if (hashTypeLength(o) == 0) {
                if (hash_volatile_items) dbUntrackKeyWithVolatileItems(c->db, o);
                dbDelete(c->db, c->argv[1]);
                keyremoved = true;
                o = NULL;
            }
        } else if (hash_volatile_items && !skipped) {
            skipped = i;
        }
    }
    if (!keyremoved && o && o->encoding == OBJ_ENCODING_HASHTABLE) hashtableResumeAutoShrink(objectGetVal(o));

    if (deleted) {
        if (!keyremoved && hash_volatile_items != hashTypeHasVolatileFields(o)) {
            dbUpdateObjectWithVolatileItemsTracking(c->db, o);
        }
        if (skipped) {
            if (!new_argv) new_argv = createChangedFieldsArgv(c, 2 + num_fields, 2, fields_index, skipped, &new_argc);
            new_argv[0] = shared.hdel;
            new_argv[1] = c->argv[1];
            incrRefCount(c->argv[1]);
            replaceClientCommandVector(c, new_argc, new_argv);
        }
        signalModifiedKey(c, c->db, c->argv[1]);
        notifyKeyspaceEvent(NOTIFY_HASH, "hdel", c->argv[1], c->db->id);
        if (keyremoved) notifyKeyspaceEvent(NOTIFY_GENERIC, "del", c->argv[1], c->db->id);
        server.dirty += deleted;
    }

    commitDeferredReplyBuffer(c, 1);
}

void hlenCommand(client *c) {
    robj *o;

    if ((o = lookupKeyReadOrReply(c, c->argv[1], shared.czero)) == NULL || checkType(c, o, OBJ_HASH)) return;

    addReplyLongLong(c, hashTypeLength(o));
}

void hstrlenCommand(client *c) {
    robj *o;

    if ((o = lookupKeyReadOrReply(c, c->argv[1], shared.czero)) == NULL || checkType(c, o, OBJ_HASH)) return;
    addReplyLongLong(c, hashTypeGetValueLength(o, objectGetVal(c->argv[2])));
}

static void addHashIteratorCursorToReply(writePreparedClient *wpc, hashTypeIterator *hi, int what) {
    if (hi->encoding == OBJ_ENCODING_LISTPACK) {
        unsigned char *vstr = NULL;
        unsigned int vlen = UINT_MAX;
        long long vll = LLONG_MAX;

        hashTypeCurrentFromListpack(hi, what, &vstr, &vlen, &vll);
        if (vstr)
            addWritePreparedReplyBulkCBuffer(wpc, vstr, vlen);
        else
            addWritePreparedReplyBulkLongLong(wpc, vll);
    } else if (hi->encoding == OBJ_ENCODING_HASHTABLE) {
        size_t len;
        char *value = hashTypeCurrentFromHashTable(hi, what, &len);
        addWritePreparedReplyBulkCBuffer(wpc, value, len);
    } else {
        serverPanic("Unknown hash encoding");
    }
}

void hsetnxCommand(client *c) {
    robj *o;
    if ((o = hashTypeLookupWriteOrCreate(c, c->argv[1])) == NULL) return;
    if (hashTypeExists(o, objectGetVal(c->argv[2]))) {
        addReply(c, shared.czero);
    } else {
        hashTypeTryConversion(o, c->argv, 2, 3);
        bool has_volatile_fields = hashTypeHasVolatileFields(o), expired_overwritten = false;
        hashTypeSet(o, objectGetVal(c->argv[2]), objectGetVal(c->argv[3]), EXPIRY_NONE, HASH_SET_COPY, &expired_overwritten);
        if (has_volatile_fields != hashTypeHasVolatileFields(o)) {
            dbUpdateObjectWithVolatileItemsTracking(c->db, o);
        }
        signalModifiedKey(c, c->db, c->argv[1]);
        /* In case we overitten an expired field, we need to act as if it was just expired */
        if (expired_overwritten) {
            server.stat_expiredfields++;
            notifyKeyspaceEvent(NOTIFY_HASH, "hexpired", c->argv[1], c->db->id);
        }
        notifyKeyspaceEvent(NOTIFY_HASH, "hset", c->argv[1], c->db->id);
        server.dirty++;
        /* we always have to propagate the effect of the command when we have volatile items,
         * since on the replica side it might find that the fields was expired */
        if (has_volatile_fields) {
            rewriteClientCommandArgument(c, 0, shared.hset);
        }
        addReply(c, shared.cone);
    }
}

/* Adds the field-value pairs in 'argv' to an empty listpack encoded hash, without
 * searching the listpack for each field. Returns the number of fields added, or 0
 * if a field is repeated or it isn't worth it for this number of fields, in which
 * case the caller has to set them one by one. */
static int hashTypeFillEmptyListpack(robj *o, robj **argv, int num_fields) {
    sds keys[LP_FIND_BATCH_MAX_SIZE];
    if (num_fields < LP_FIND_BATCH_MIN_SIZE || num_fields > LP_FIND_BATCH_MAX_SIZE) return 0;

    for (int i = 0; i < num_fields; i++) keys[i] = objectGetVal(argv[i * 2]);
    if (lpBatchHasRepeated(keys, num_fields)) return 0;

    unsigned char *zl = objectGetVal(o);
    for (int i = 0; i < num_fields * 2; i++) {
        sds s = objectGetVal(argv[i]);
        zl = lpAppend(zl, (unsigned char *)s, sdslen(s));
    }
    objectSetVal(o, zl);
    return num_fields;
}

void hsetCommand(client *c) {
    int i, created = 0;
    robj *o;

    if ((c->argc % 2) == 1) {
        addReplyErrorArity(c);
        return;
    }

    if ((o = hashTypeLookupWriteOrCreate(c, c->argv[1])) == NULL) return;
    hashTypeTryConversion(o, c->argv, 2, c->argc - 1);
    bool has_volatile_fields = hashTypeHasVolatileFields(o);
    int expired_overwritten = 0;
    int num_fields = (c->argc - 2) / 2;
    if (o->encoding == OBJ_ENCODING_LISTPACK && hashTypeLength(o) == 0) {
        created = hashTypeFillEmptyListpack(o, c->argv + 2, num_fields);
    }
    for (i = created ? c->argc : 2; i < c->argc; i += 2) {
        bool expired = false;
        created += !hashTypeSet(o, objectGetVal(c->argv[i]), objectGetVal(c->argv[i + 1]), EXPIRY_NONE, HASH_SET_COPY, &expired);
        /* NOTE - We do not need to track all expired items which are overitten in order to propagate them, since the replica will surely just override them
         * we just need to remember that we had such items to report the keyspace notification and update the stats */
        if (expired) expired_overwritten++;
    }
    if (has_volatile_fields != hashTypeHasVolatileFields(o)) {
        dbUpdateObjectWithVolatileItemsTracking(c->db, o);
    }
    signalModifiedKey(c, c->db, c->argv[1]);
    /* In case we overitten an expired field, we need to act as if it was just expired */
    if (expired_overwritten) {
        server.stat_expiredfields += expired_overwritten;
        notifyKeyspaceEvent(NOTIFY_HASH, "hexpired", c->argv[1], c->db->id);
    }
    notifyKeyspaceEvent(NOTIFY_HASH, "hset", c->argv[1], c->db->id);
    server.dirty += (c->argc - 2) / 2;

    /* HMSET (deprecated) and HSET return value is different. */
    char *cmdname = objectGetVal(c->argv[0]);
    if (cmdname[1] == 's' || cmdname[1] == 'S') {
        /* HSET */
        addReplyLongLong(c, created);
    } else {
        /* HMSET */
        addReply(c, shared.ok);
    }
}

/* High-Level Algorithm of HSETEX Command:
 *
 * - Parse arguments and options:
 *   Parses optional flags such as NX, XX, FNX, FXX, KEEPTTL, and expiration time options.
 *   Ensures the number of specified fields matches the actual provided key-value pairs.
 *
 * - Check object existence conditions:
 *   Depending on NX/XX flags, verifies whether the hash key must or must not exist.
 *   Exits early with a zero reply if conditions aren't met.
 *
 * - Create the hash object if needed:
 *   If the key does not exist and creation is permitted, allocates a new hash.
 *
 * - Handle expiration logic:
 *   Computes the expiry time (relative or absolute).
 *   If the expiration is in the past, the command proceeds to delete the relevant fields.
 *
 * - Enforce per-field conditions:
 *   If FNX (field must not exist) or FXX (field must exist) flags are set,
 *   ensures all fields satisfy these conditions before proceeding.
 *
 * - Apply changes:
 *   Either deletes expired fields or sets fields with optional expiration.
 *
 * - Clean up and notify:
 *   Deletes the key if the hash becomes empty.
 *   Emits keyspace notifications for changes (see below).
 *   Modifies the command vector for AOF propagation if necessary.
 *
 *
 * Return Value:
 * - Returns integer 1 if all fields were successfully updated or deleted.
 * - Returns integer 0 if no fields were updated due to condition failures.
 *
 *
 * Keyspace Notifications (if enabled):
 * - "hset"      — Emitted when fields are added or updated.
 * - "hexpire"   — Emitted when expiration is set on fields.
 * - "hexpired"  — Emitted when fields are immediately expired and deleted.
 * - "del"       — Emitted if the entire key is removed (empty hash).
 *
 *
 * Client Reply:
 * - Integer reply: 1 if all changes succeeded, 0 if no changes occurred. */
void hsetexCommand(client *c) {
    robj *o;
    robj *expire = NULL;
    int expire_idx = -1;
    robj *comparison = NULL;
    int unit = UNIT_SECONDS;
    int flags = ARGS_NO_FLAGS;
    int fields_index = 2; /* Skip the command name and the key. */
    long long num_fields = 0;
    mstime_t when = EXPIRY_NONE;
    int i = 0;
    int set_flags = HASH_SET_COPY, set_expired = 0;
    int changes = 0;
    robj **new_argv = NULL;
    int new_argc = 0;
    int need_rewrite_argv = 0;
    robj **keepttl_fields = NULL;
    int expired_overwritten = 0;

    for (; fields_index < c->argc - 1; fields_index++) {
        if (!strcasecmp(objectGetVal(c->argv[fields_index]), "fields")) {
            /* checking optional flags */
            if (parseExtendedCommandArgumentsOrReply(c, COMMAND_HSET, 2, fields_index++, &flags, &unit, &expire_idx, &expire, NULL, &comparison, NULL, NULL, NULL) != C_OK) return;
            if (getLongLongFromObjectOrReply(c, c->argv[fields_index++], &num_fields, NULL) != C_OK) return;
            break;
        }
    }
    /* Check that the parsed fields number matches the real provided number of fields */
    if (num_fields <= 0 || num_fields > LLONG_MAX / 2 || (num_fields * 2) != (c->argc - fields_index)) {
        addReplyError(c, "numfields should be greater than 0 and match the provided number of fields");
        return;
    }

    o = lookupKeyWrite(c->db, c->argv[1]);
    if (checkType(c, o, OBJ_HASH))
        return;

    if (flags & (ARGS_SET_NX | ARGS_SET_XX | ARGS_SET_FNX | ARGS_SET_FXX | ARGS_EX | ARGS_PX | ARGS_EXAT)) {
        need_rewrite_argv = 1;
    }

    /* Check NX/XX key-level conditions before creating a new object */
    if (((flags & ARGS_SET_NX) && o != NULL) ||
        ((flags & ARGS_SET_XX) && o == NULL)) {
        addReply(c, shared.czero);
        return;
    }

    /* Handle parsing and calculating the expiration time. */
    if (flags & ARGS_KEEPTTL)
        set_flags |= HASH_SET_KEEP_EXPIRY;
    else if (expire) {
        mstime_t basetime = (flags & (ARGS_EXAT | ARGS_PXAT)) ? 0 : commandTimeSnapshot();

        if (convertExpireArgumentToUnixTime(c, expire, basetime, unit, &when) == C_ERR)
            return;

        if (checkAlreadyExpired(when)) {
            need_rewrite_argv = 1;
            set_expired = 1;
        }
    }

    /* Check FNX/FXX field-level conditions */
    if (flags & (ARGS_SET_FNX | ARGS_SET_FXX)) {
        if (o) {
            /* Key exists: check fields normally */
            for (i = fields_index; i < c->argc; i += 2) {
                if (((flags & ARGS_SET_FNX) && hashTypeExists(o, objectGetVal(c->argv[i]))) ||
                    ((flags & ARGS_SET_FXX) && !hashTypeExists(o, objectGetVal(c->argv[i])))) {
                    addReply(c, shared.czero);
                    return;
                }
            }
        } else {
            /* Key does not exist */
            if (flags & ARGS_SET_FXX) {
                /* Any FXX fails because no fields exist */
                addReply(c, shared.czero);
                return;
            }
            /* FNX automatically passes if key doesn't exist, nothing to check */
        }
    }

    if (o == NULL) {
        o = createHashObject();
        dbAdd(c->db, c->argv[1], &o);
    }
    /* Fields that are set with a past expiration time are only deleted. */
    if (!set_expired) hashTypeTryConversion(o, c->argv, fields_index, c->argc - 1);

    bool has_volatile_fields = hashTypeHasVolatileFields(o);

    /* Prepare a new argv when rewriting the command. If set_expired is true,
     * all expired fields will be deleted. Otherwise, if rewriting is needed due to NX/XX/FNX/FXX flags,
     * copy the key and optional arguments, skipping the NX/XX/FNX/FXX flags. */
    if (set_expired) {
        new_argv = zmalloc(sizeof(robj *) * (num_fields + 2));
        new_argv[new_argc++] = shared.hdel;
        new_argv[new_argc++] = c->argv[1];
        incrRefCount(c->argv[1]);
    } else if (need_rewrite_argv) {
        /* We use new_argv for rewrite */
        new_argv = zmalloc(sizeof(robj *) * c->argc);
        /* Keep the key even when it is named like a flag. */
        new_argv[new_argc++] = shared.hsetex;
        new_argv[new_argc++] = c->argv[1];
        incrRefCount(c->argv[1]);
        // Copy optional args (skip NX/XX/FNX/FXX)
        for (int i = 2; i < fields_index; i++) {
            if (strcasecmp(objectGetVal(c->argv[i]), "NX") &&
                strcasecmp(objectGetVal(c->argv[i]), "XX") &&
                strcasecmp(objectGetVal(c->argv[i]), "FNX") &&
                strcasecmp(objectGetVal(c->argv[i]), "FXX")) {
                /* Propagate as HSETEX Key Value PXAT millisecond-timestamp if there is
                 * EX/PX/EXAT flag. EX/PX/EXAT may be repeated and only the last one
                 * applies, so drop the earlier ones, which are a syntax error next to
                 * PXAT. The loop starts after the key. */
                if (expire && !(flags & ARGS_PXAT) &&
                    (!strcasecmp(objectGetVal(c->argv[i]), "EX") ||
                     !strcasecmp(objectGetVal(c->argv[i]), "PX") ||
                     !strcasecmp(objectGetVal(c->argv[i]), "EXAT"))) {
                    if (i == expire_idx) {
                        robj *milliseconds_obj = createStringObjectFromLongLong(when);
                        new_argv[new_argc++] = shared.pxat;
                        new_argv[new_argc++] = milliseconds_obj;
                    }
                    i++; // skip the original expire argument
                } else {
                    new_argv[new_argc++] = c->argv[i];
                    incrRefCount(c->argv[i]);
                }
            }
        }
    }

    for (i = fields_index; i < c->argc; i += 2) {
        if (set_expired) {
            hashTypeIgnoreTTL(o, true, NULL);
            if (hashTypeDelete(o, objectGetVal(c->argv[i]))) {
                new_argv[new_argc++] = c->argv[i];
                incrRefCount(c->argv[i]);
                changes++;
            }
            /* we treat this case exactly as active expiration. */
            server.stat_expiredfields++;
            hashTypeIgnoreTTL(o, false, NULL);
        } else {
            bool expired;
            hashTypeSet(o, objectGetVal(c->argv[i]), objectGetVal(c->argv[i + 1]), when, set_flags, &expired);
            changes++;

            if (expired) {
                /* When KEEPTTL is used, we need to track all fields to propagate hdel per each of them
                 * Replicas will not ignore expired fields on the replication stream. This is why we have to explicitly delete them,
                 * so the replica will take the new field expiration time. */
                if ((flags & ARGS_KEEPTTL)) {
                    if (keepttl_fields == NULL) {
                        keepttl_fields = zmalloc(sizeof(robj *) * num_fields);
                    }
                    keepttl_fields[expired_overwritten] = c->argv[i];
                    incrRefCount(c->argv[i]);
                }
                expired_overwritten++;
            }

            if (need_rewrite_argv) {
                new_argv[new_argc++] = c->argv[i];
                incrRefCount(c->argv[i]);
                new_argv[new_argc++] = c->argv[i + 1];
                incrRefCount(c->argv[i + 1]);
            }
        }
    }

    if (changes) {
        if (has_volatile_fields != hashTypeHasVolatileFields(o)) {
            dbUpdateObjectWithVolatileItemsTracking(c->db, o);
        }

        /* In case we overwritten fields which were expired we need to act as if we actively expired them */
        if (expired_overwritten > 0) {
            server.stat_expiredfields += expired_overwritten;
            notifyKeyspaceEvent(NOTIFY_HASH, "hexpired", c->argv[1], c->db->id);
            /* Propagate deletions for expired/non-existent fields in batches.
             * When KEEPTTL is used the replica has noway telling if, at the time the primary was executing the command,
             * the fields were expired or not. When the replica executes the command it will ALWAYS overwrite the field, so
             * we need to propagate hdel explicitly to prevent the replica from keeping the TTL on it's side. */
            if (keepttl_fields != NULL) {
                /* Propagate individual fields deletions */
                int idx = 0;
                while (idx < expired_overwritten) {
                    idx += propagateFieldsDeletion(c->db, o, expired_overwritten - idx,
                                                   &keepttl_fields[idx], c->slot);
                }
                zfree(keepttl_fields);
                keepttl_fields = NULL;
            }
        }

        if (need_rewrite_argv) {
            replaceClientCommandVector(c, new_argc, new_argv);
        }

        signalModifiedKey(c, c->db, c->argv[1]);
        server.dirty += changes;
    } else {
        /* If no changes were done we still need to free the new argv array and the refcount of the first argument. */
        if (set_expired)
            decrRefCount(c->argv[1]);
        if (new_argv) zfree(new_argv);
    }

    /* Handle keyspace notifications and object delete if needed.
     * since setting fields in hash object should always work in case all validations pass,
     * it is safe to assume that in case we reach this point events should be issues */
    notifyKeyspaceEvent(NOTIFY_HASH, "hset", c->argv[1], c->db->id);
    if (expire) {
        notifyKeyspaceEvent(NOTIFY_HASH, "hexpire", c->argv[1], c->db->id);
    }
    if (set_expired) {
        /* We would like to reduce the number of hexpired events in case there are potential many expired fields. */
        notifyKeyspaceEvent(NOTIFY_HASH, "hexpired", c->argv[1], c->db->id);
    }
    /* Delete the object in case it was left empty or created with all expired items. */
    if (hashTypeLength(o) == 0) {
        dbDelete(c->db, c->argv[1]);
        notifyKeyspaceEvent(NOTIFY_GENERIC, "del", c->argv[1], c->db->id);
    }
    /* make sure that if we ever allocated this it was freed */
    serverAssert(keepttl_fields == NULL);
    /* In case we reached here we know that we operated on ALL the fields,
     * even in case we end up in the same original state, we still need to reflect as the operation was done on all the fields. */
    addReply(c, shared.cone);
}

/* High-Level Algorithm of HGETEX Command:
 *
 * - Parses the command for optional arguments, including expiration options,
 *   persistence flags, and the list of hash fields to retrieve.
 *
 * - Verifies that the number of fields specified matches the actual arguments,
 *   and ensures the key exists and is a valid hash type.
 *
 * - Computes the expiration behavior:
 *   - If `PERSIST` is provided, removes the expiration from the fields.
 *   - If an expiration time is specified, calculates it relative or absolute.
 *     - If already expired, deletes the fields immediately.
 *     - Otherwise, schedules new expiration timestamps.
 *
 * - Retrieves and replies with the values for each requested field.
 *
 * - For each field:
 *   - If expiration is due: deletes the field.
 *   - If an expiry is scheduled: updates the field's expiration timestamp.
 *   - If persisting: clears the field's expiration.
 *
 * - If any changes were made (deletes, expires, or persists):
 *   - Rewrites the command vector (for AOF and replication) using HDEL, HPEXPIREAT, or HPERSIST.
 *   - Issues keyspace notifications accordingly.
 *   - If the hash becomes empty as a result, deletes the key and notifies.
 *
 *
 * Return Value:
 * - Always replies with an array of values for the requested fields (including NULLs for missing fields).
 *
 *
 * Keyspace Notifications (if enabled):
 * - "hexpire"   — When expiration is added to hash fields.
 * - "hexpired"  — When fields are immediately expired and deleted.
 * - "hpersist"  — When expiration is removed from fields.
 * - "del"       — If the hash becomes empty and is removed entirely. */
void hgetexCommand(client *c) {
    robj *o;
    robj *expire = NULL;
    robj *comparison = NULL;
    int unit = UNIT_SECONDS;
    int flags = ARGS_NO_FLAGS;
    int fields_index = 2; /* Skip the command name and the key. */
    long long num_fields = -1;
    mstime_t when = EXPIRY_NONE;
    int i = 0;
    int set_expiry = 0, set_expired = 0, persist = 0;
    int changes = 0;
    robj **new_argv = NULL;
    robj *milliseconds_obj = NULL, *numitems_obj = NULL;
    int new_argc = 0;
    int milliseconds_index = -1, numitems_index = -1;

    for (; fields_index < c->argc - 1; fields_index++) {
        if (!strcasecmp(objectGetVal(c->argv[fields_index]), "fields")) {
            /* checking optional flags */
            if (parseExtendedCommandArgumentsOrReply(c, COMMAND_HGET, 2, fields_index++, &flags, &unit, NULL, &expire, NULL, &comparison, NULL, NULL, NULL) != C_OK) return;
            if (getLongLongFromObjectOrReply(c, c->argv[fields_index++], &num_fields, NULL) != C_OK) return;
            break;
        }
    }

    /* Check that the parsed fields number matches the real provided number of fields */
    if (!num_fields || num_fields != (c->argc - fields_index)) {
        addReplyError(c, "numfields should be greater than 0 and match the provided number of fields");
        return;
    }

    o = lookupKeyRead(c->db, c->argv[1]);

    if (checkType(c, o, OBJ_HASH)) return;

    /* Check if the hash object has volatile fields, used for active-expiry tracking */
    bool has_volatile_fields = hashTypeHasVolatileFields(o);

    /* Handle parsing and calculating the expiration time. */
    if (flags & ARGS_PERSIST) {
        persist = 1;
    } else if (expire) {
        mstime_t basetime = (flags & (ARGS_EXAT | ARGS_PXAT)) ? 0 : commandTimeSnapshot();

        if (convertExpireArgumentToUnixTime(c, expire, basetime, unit, &when) == C_ERR)
            return;

        if (checkAlreadyExpired(when)) {
            set_expired = 1;
            when = 0;
        } else {
            set_expiry = 1;
        }
    }

    initDeferredReplyBuffer(c);

    addReplyArrayLen(c, num_fields);
    /* This command is never propagated as is. It is either propagated as HDEL, HPEXPIREAT or PERSIST.
     * This why it doesn't need special handling in feedAppendOnlyFile to convert relative expire time to absolute one. */
    if (set_expiry || set_expired || persist) {
        /* allocate a new client argv for replicating the command. */
        new_argv = zmalloc(sizeof(robj *) * (num_fields + 5));
        if (set_expired)
            new_argv[new_argc++] = shared.hdel;
        else if (persist)
            new_argv[new_argc++] = shared.hpersist;
        else
            new_argv[new_argc++] = shared.hpexpireat;

        new_argv[new_argc++] = c->argv[1];
        incrRefCount(c->argv[1]);

        if (set_expiry) {
            new_argv[new_argc++] = NULL; // placeholder for the expiration time
            milliseconds_index = new_argc - 1;
        }

        if (set_expiry || persist) {
            new_argv[new_argc++] = shared.fields;
            new_argv[new_argc++] = NULL; // placeholder for the number of objects
            numitems_index = new_argc - 1;
        }
    }
    for (i = fields_index; i < c->argc; i++) {
        bool changed = false;
        addHashFieldToReply(c, o, objectGetVal(c->argv[i]));
        if (o && set_expired) {
            changed = hashTypeDelete(o, objectGetVal(c->argv[i]));
            /* we treat this case exactly as active expiration. */
            if (changed) server.stat_expiredfields++;
        } else if (set_expiry) {
            changed = hashTypeSetExpire(o, objectGetVal(c->argv[i]), when, 0) == EXPIRATION_MODIFICATION_SUCCESSFUL;
        } else if (persist) {
            changed = hashTypePersist(o, objectGetVal(c->argv[i])) == EXPIRATION_MODIFICATION_SUCCESSFUL;
        }
        if (changed) {
            changes++;
            new_argv[new_argc++] = c->argv[i];
            incrRefCount(c->argv[i]);
        }
    }

    /* rewrite the command vector and persist in case there are changes.
     * Also notify keyspace notifications and signal the key was changed. */
    if (changes) {
        if (milliseconds_index > 0) {
            milliseconds_obj = createStringObjectFromLongLong(when);
            new_argv[milliseconds_index] = milliseconds_obj;
            incrRefCount(milliseconds_obj);
        }
        if (numitems_index > 0) {
            numitems_obj = createStringObjectFromLongLong(changes);
            new_argv[numitems_index] = numitems_obj;
            incrRefCount(numitems_obj);
        }
        replaceClientCommandVector(c, new_argc, new_argv);
        if (set_expired)
            notifyKeyspaceEvent(NOTIFY_HASH, "hexpired", c->argv[1], c->db->id);
        else
            notifyKeyspaceEvent(NOTIFY_HASH, set_expiry ? "hexpire" : "hpersist", c->argv[1], c->db->id);
        if (milliseconds_obj) decrRefCount(milliseconds_obj);
        if (numitems_obj) decrRefCount(numitems_obj);

        server.dirty += changes;
        signalModifiedKey(c, c->db, c->argv[1]);

        if (has_volatile_fields != hashTypeHasVolatileFields(o)) {
            dbUpdateObjectWithVolatileItemsTracking(c->db, o);
        }

        /* Delete the object in case it was left empty */
        if (hashTypeLength(o) == 0) {
            dbDelete(c->db, c->argv[1]);
            notifyKeyspaceEvent(NOTIFY_GENERIC, "del", c->argv[1], c->db->id);
        }
    } else {
        /* If no changes were done we still need to free the new argv array and the refcount of the first argument. */
        if (set_expiry || set_expired || persist) {
            decrRefCount(c->argv[1]);
        }
        if (new_argv) zfree(new_argv);
    }

    commitDeferredReplyBuffer(c, 1);
}

/* Number of hash entries prefetched at a time by the HGETALL fast path. */
#define HGETALL_PREFETCH_BATCH 16

/* Iterate a hashtable-encoded hash with no volatile fields, emitting fields
 * and/or values as requested by 'flags'. Returns the number of bulk strings
 * emitted.
 *
 * Walking the hash chases pointers into scattered heap allocations
 * (bucket -> entry -> field/value sds). Emitting each reply as we reach the
 * entry serializes those cache misses; collecting a batch of entries and
 * prefetching them first lets the misses overlap. */
static long hashTypeReplyNonVolatileHashtable(writePreparedClient *wpc, robj *o, int flags) {
    hashtableIterator iter;
    void *batch[HGETALL_PREFETCH_BATCH];
    long count = 0;

    hashtableInitIterator(&iter, objectGetVal(o), 0);
    while (1) {
        /* Phase 1: collect a batch of entry pointers and prefetch the entry
         * structs themselves. We deliberately do not dereference them here,
         * so the prefetches have time to land. */
        int batch_count = 0;
        while (batch_count < HGETALL_PREFETCH_BATCH) {
            void *next;
            if (!hashtableNext(&iter, &next)) break;
            batch[batch_count++] = next;
            valkey_prefetch(next);
        }
        if (batch_count == 0) break;

        /* Phase 2: the entries are warm now, so prefetch the separately
         * allocated value buffers. The field needs no prefetch - it is the
         * entry pointer itself, already prefetched in phase 1. */
        if (flags & OBJ_HASH_VALUE) {
            for (int i = 0; i < batch_count; i++) {
                /* Only the value pointer is prefetched here; its length is
                 * read in phase 3, so pass NULL for the out-param. */
                valkey_prefetch(entryGetValue(batch[i], NULL));
            }
        }

        /* Phase 3: emit the replies against cache-warm data. */
        for (int i = 0; i < batch_count; i++) {
            if (flags & OBJ_HASH_FIELD) {
                sds field = entryGetField(batch[i]);
                addWritePreparedReplyBulkCBuffer(wpc, field, sdslen(field));
                count++;
            }
            if (flags & OBJ_HASH_VALUE) {
                size_t vlen;
                char *val = entryGetValue(batch[i], &vlen);
                addWritePreparedReplyBulkCBuffer(wpc, val, vlen);
                count++;
            }
        }
    }
    hashtableCleanupIterator(&iter);
    return count;
}

void genericHgetallCommand(client *c, int flags) {
    robj *o;
    hashTypeIterator hi;
    long count = 0;

    robj *emptyResp = (flags & OBJ_HASH_FIELD && flags & OBJ_HASH_VALUE) ? shared.emptymap[c->resp] : shared.emptyarray;
    if ((o = lookupKeyReadOrReply(c, c->argv[1], emptyResp)) == NULL || checkType(c, o, OBJ_HASH)) return;

    writePreparedClient *wpc = prepareClientForFutureWrites(c);
    if (!wpc) return;

    /* Without volatile fields, hashTypeLength() is exact. Emit the header now so
     * subsequent replies can use the static buffer; a deferred header would place
     * a placeholder on the reply list and force them into reply blocks. */
    unsigned long length = 0;
    void *replylen = NULL;
    bool exact_len = !hashTypeHasVolatileFields(o);
    if (exact_len) {
        length = hashTypeLength(o);
        /* We return a map if the user requested fields and values, like in
         * the HGETALL case. Otherwise, to use a flat array makes more sense. */
        if (flags & OBJ_HASH_FIELD && flags & OBJ_HASH_VALUE) {
            addWritePreparedReplyMapLen(wpc, length);
        } else {
            addWritePreparedReplyArrayLen(wpc, length);
        }
        if (objectGetEncoding(o) == OBJ_ENCODING_HASHTABLE) {
            /* Batched iteration with prefetching; see the helper above. */
            count = hashTypeReplyNonVolatileHashtable(wpc, o, flags);
            /* The header was written up front, so the element count must
             * match it exactly or we have emitted a malformed reply. */
            serverAssert((unsigned long)count ==
                         ((flags & OBJ_HASH_FIELD && flags & OBJ_HASH_VALUE) ? length * 2 : length));
            return;
        }
        /* Listpack entries live in one contiguous allocation, so plain
         * iteration below is already cache-friendly. */
    } else {
        /* The hash has volatile fields, so its length may shrink
         * mid-iteration as fields expire and isn't known until we've walked
         * it: the aggregate header has to be deferred. */
        replylen = addReplyDeferredLen(c);
    }

    hashTypeInitIterator(o, &hi);
    while (hashTypeNext(&hi) != C_ERR) {
        if (flags & OBJ_HASH_FIELD) {
            addHashIteratorCursorToReply(wpc, &hi, OBJ_HASH_FIELD);
            count++;
        }
        if (flags & OBJ_HASH_VALUE) {
            addHashIteratorCursorToReply(wpc, &hi, OBJ_HASH_VALUE);
            count++;
        }
    }

    hashTypeResetIterator(&hi);
    /* Make sure we returned the right number of elements. */
    if (exact_len) {
        serverAssert((unsigned long)count ==
                     ((flags & OBJ_HASH_FIELD && flags & OBJ_HASH_VALUE) ? length * 2 : length));
    } else if (flags & OBJ_HASH_FIELD && flags & OBJ_HASH_VALUE) {
        setDeferredMapLen(c, replylen, count / 2);
    } else {
        setDeferredArrayLen(c, replylen, count);
    }
}

void hkeysCommand(client *c) {
    genericHgetallCommand(c, OBJ_HASH_FIELD);
}

void hvalsCommand(client *c) {
    genericHgetallCommand(c, OBJ_HASH_VALUE);
}

void hgetallCommand(client *c) {
    genericHgetallCommand(c, OBJ_HASH_FIELD | OBJ_HASH_VALUE);
}

void hexistsCommand(client *c) {
    robj *o;
    if ((o = lookupKeyReadOrReply(c, c->argv[1], shared.czero)) == NULL || checkType(c, o, OBJ_HASH)) return;
    addReply(c, hashTypeExists(o, objectGetVal(c->argv[2])) ? shared.cone : shared.czero);
}

void hscanCommand(client *c) {
    robj *o;
    unsigned long long cursor;

    if (parseScanCursorOrReply(c, objectGetVal(c->argv[2]), &cursor) == C_ERR) return;
    if ((o = lookupKeyReadOrReply(c, c->argv[1], shared.emptyscan)) == NULL || checkType(c, o, OBJ_HASH)) return;
    scanGenericCommand(c, o, cursor);
}

static void hrandfieldReplyWithListpack(writePreparedClient *wpc, unsigned int count, listpackEntry *fields, listpackEntry *vals) {
    client *c = (client *)wpc;
    for (unsigned long i = 0; i < count; i++) {
        if (vals && c->resp > 2) addWritePreparedReplyArrayLen(wpc, 2);
        if (fields[i].sval)
            addWritePreparedReplyBulkCBuffer(wpc, fields[i].sval, fields[i].slen);
        else
            addWritePreparedReplyBulkLongLong(wpc, fields[i].lval);
        if (vals) {
            if (vals[i].sval)
                addWritePreparedReplyBulkCBuffer(wpc, vals[i].sval, vals[i].slen);
            else
                addWritePreparedReplyBulkLongLong(wpc, vals[i].lval);
        }
    }
}


/* High-Level Algorithm of hexpireGenericCommand (used by HEXPIRE, HPEXPIRE, HEXPIREAT, HPEXPIREAT):
 *
 * - Parses optional flags and the number of hash fields to apply expiration to.
 *
 * - Converts the given expiration time (relative or absolute) into a Unix timestamp.
 *
 * - Determines if the given timestamp is already expired:
 *   - If so, immediately deletes the specified hash fields.
 *   - If not, updates their expiration metadata.
 *
 * - Responds with an array of integers:
 *   - 1 if the expiration was set.
 *   - 0 if it was unchanged (due to provided condition check failing).
 *   - -2 if the field does not exist or the hash is empty.
 *   - 2 if the field was immediately expired and deleted due to provided expiration is 0 or in the past.
 *
 * - If fields were deleted due to expiration:
 *   - Rewrites the command as HDEL for replication/AOF.
 *   - Emits a "hexpired" keyspace event.
 *
 * - If expiration was newly set:
 *   - May rewrite the command as HPEXPIREAT if needed.
 *   - Emits a "hexpire" keyspace event.
 *
 * - If the hash becomes empty after deletions:
 *   - Deletes the hash key.
 *   - Emits a "del" event for the key.
 *
 * Return Value:
 * - An array of integers corresponding to the result for each field.
 *
 * Keyspace Notifications (if enabled):
 * - "hexpired" — when fields are immediately expired and deleted.
 * - "hexpire"  — when fields receive new expiration timestamps.
 * - "del"      — when the hash key becomes empty and is removed. */
void hexpireGenericCommand(client *c, mstime_t basetime, int unit) {
    robj *key = c->argv[1], *param = c->argv[2];
    mstime_t when; /* unix time in milliseconds when the key will expire. */
    int flag = 0;
    int fields_index = 3;
    long long num_fields = 0;
    int i, expired = 0, updated = 0;
    robj **new_argv = NULL;
    int new_argc = 0, skipped = 0;

    for (; fields_index < c->argc - 1; fields_index++) {
        if (!strcasecmp(objectGetVal(c->argv[fields_index]), "fields")) {
            /* checking optional flags */
            if (parseExtendedExpireArgumentsOrReply(c, &flag, fields_index++) != C_OK) return;
            if (getLongLongFromObjectOrReply(c, c->argv[fields_index++], &num_fields, NULL) != C_OK) return;
            break;
        }
    }

    /* Check that the parsed fields number matches the real provided number of fields */
    if (!num_fields || num_fields != (c->argc - fields_index)) {
        addReplyError(c, "numfields should be greater than 0 and match the provided number of fields");
        return;
    }

    if (convertExpireArgumentToUnixTime(c, param, basetime, unit, &when) == C_ERR)
        return;

    robj *obj = lookupKeyWrite(c->db, key);

    /* Non HASH type return simple error */
    if (checkType(c, obj, OBJ_HASH)) {
        return;
    }

    bool has_volatile_fields = hashTypeHasVolatileFields(obj);

    initDeferredReplyBuffer(c);

    /* From this point we would return array reply */
    addReplyArrayLen(c, num_fields);

    for (i = 0; i < num_fields; i++) {
        expiryModificationResult result = hashTypeSetExpire(obj, objectGetVal(c->argv[fields_index + i]), when, flag);
        if (result == EXPIRATION_MODIFICATION_SUCCESSFUL) {
            if (skipped) {
                if (!new_argv)
                    new_argv = createChangedFieldsArgv(c, c->argc, fields_index, fields_index, skipped, &new_argc);
                new_argv[new_argc++] = c->argv[fields_index + i];
                incrRefCount(c->argv[fields_index + i]);
            }
            updated++;
        } else if (result == EXPIRATION_MODIFICATION_EXPIRE_ASAP) {
            /* In case we are expiring all the elements prepare a new argv since we are going to delete all the expired fields. */
            if (new_argv == NULL) {
                new_argv = zmalloc(sizeof(robj *) * (num_fields + 2));
                new_argv[new_argc++] = shared.hdel;
                new_argv[new_argc++] = c->argv[1];
                incrRefCount(c->argv[1]);
            }
            /* In case we deleted the field, add it to the new hdel command vector. */
            new_argv[new_argc++] = c->argv[fields_index + i];
            incrRefCount(c->argv[fields_index + i]);
            /* we treat this case exactly as active expiration. */
            server.stat_expiredfields++;
            expired++;
        } else if (has_volatile_fields && result == EXPIRATION_MODIFICATION_NOT_EXIST && !skipped) {
            skipped = fields_index + i;
        }
        addReplyLongLong(c, result);
    }

    if (expired || updated) {
        if (has_volatile_fields != hashTypeHasVolatileFields(obj)) {
            dbUpdateObjectWithVolatileItemsTracking(c->db, obj);
        }
        if (expired) {
            replaceClientCommandVector(c, new_argc, new_argv);
            /* We would like to reduce the number of hexpired events in case there are potential many expired fields. */
            notifyKeyspaceEvent(NOTIFY_HASH, "hexpired", c->argv[1], c->db->id);
        } else if (updated) {
            if (skipped) {
                if (!new_argv)
                    new_argv = createChangedFieldsArgv(c, c->argc, fields_index, fields_index, skipped, &new_argc);
                for (i = 0; i < fields_index - 1; i++) {
                    new_argv[i] = c->argv[i];
                    incrRefCount(c->argv[i]);
                }
                new_argv[fields_index - 1] = createStringObjectFromLongLong(new_argc - fields_index);
                replaceClientCommandVector(c, new_argc, new_argv);
            }
            /* Propagate as HPEXPIREAT millisecond-timestamp
             * Only rewrite the command arg if not already HPEXPIREAT */
            if (c->cmd->proc != hpexpireatCommand) {
                rewriteClientCommandArgument(c, 0, shared.hpexpireat);
            }

            /* Avoid creating a string object when it's the same as argv[2] parameter  */
            if (basetime != 0 || unit == UNIT_SECONDS) {
                robj *when_obj = createStringObjectFromLongLong(when);
                rewriteClientCommandArgument(c, 2, when_obj);
                decrRefCount(when_obj);
            }
            notifyKeyspaceEvent(NOTIFY_HASH, "hexpire", c->argv[1], c->db->id);
        }
        server.dirty += (expired + updated); // in case there was a change increment the dirty
        signalModifiedKey(c, c->db, c->argv[1]);
        /* Delete the object in case it was left empty */
        if (hashTypeLength(obj) == 0) {
            dbDelete(c->db, c->argv[1]);
            notifyKeyspaceEvent(NOTIFY_GENERIC, "del", c->argv[1], c->db->id);
        }
    }

    commitDeferredReplyBuffer(c, 1);
}

void hexpireCommand(client *c) {
    hexpireGenericCommand(c, commandTimeSnapshot(), UNIT_SECONDS);
}

void hexpireatCommand(client *c) {
    hexpireGenericCommand(c, 0, UNIT_SECONDS);
}

void hpexpireCommand(client *c) {
    hexpireGenericCommand(c, commandTimeSnapshot(), UNIT_MILLISECONDS);
}

void hpexpireatCommand(client *c) {
    hexpireGenericCommand(c, 0, UNIT_MILLISECONDS);
}

/* High-Level Algorithm of HPERSIST Command:
 *
 * - Expects a key and a list of hash fields whose expiration metadata should be removed.
 * - Validates that the number of provided fields matches the declared count.
 *
 * - For each specified field attempts to remove any existing expiration.
 * - Replies to the client with an array of integers, each representing the result of persistence for one field:
 *   - 1 if the expiration for the field was removed.
 *   - -1 if the field exists, but has no expiration time set.
 *   - -2 if the field does not exist or the hash is empty.
 *
 * - If any expirations were removed:
 *   - Marks the key as modified (for replication/AOF consistency).
 *   - Emits a "hpersist" keyspace notification.
 *
 * Keyspace Notifications (if enabled):
 * - "hpersist" — emitted once if any field had its expiration removed. */
void hpersistCommand(client *c) {
    int fields_index = 4, result = 0, changes = 0;
    long long num_fields = 0;

    if (strcasecmp(objectGetVal(c->argv[fields_index - 2]), "fields")) {
        addReplyErrorObject(c, shared.syntaxerr);
        return;
    }

    if (getLongLongFromObjectOrReply(c, c->argv[fields_index - 1], &num_fields, NULL) != C_OK) return;

    /* Check that the parsed fields number matches the real provided number of fields */
    if (!num_fields || num_fields != (c->argc - fields_index)) {
        addReplyError(c, "numfields should be greater than 0 and match the provided number of fields");
        return;
    }

    robj *hash = lookupKeyWrite(c->db, c->argv[1]);
    if (checkType(c, hash, OBJ_HASH))
        return;

    initDeferredReplyBuffer(c);

    /* From this point we would return array reply */
    addReplyArrayLen(c, num_fields);

    bool has_volatile_fields = hashTypeHasVolatileFields(hash);
    robj **new_argv = NULL;
    int new_argc = 0, skipped = 0;
    int first_field = fields_index;

    for (int i = 0; i < num_fields; i++, fields_index++) {
        result = hashTypePersist(hash, objectGetVal(c->argv[fields_index]));
        if (result == EXPIRATION_MODIFICATION_SUCCESSFUL) {
            if (skipped) {
                if (!new_argv)
                    new_argv = createChangedFieldsArgv(c, c->argc, first_field, first_field, skipped, &new_argc);
                new_argv[new_argc++] = c->argv[fields_index];
                incrRefCount(c->argv[fields_index]);
            }
            server.dirty++;
            changes++;
        } else if (has_volatile_fields && result == EXPIRATION_MODIFICATION_NOT_EXIST && !skipped) {
            skipped = fields_index;
        }
        addReplyLongLong(c, result);
    }
    if (changes) {
        if (has_volatile_fields != hashTypeHasVolatileFields(hash)) {
            dbUpdateObjectWithVolatileItemsTracking(c->db, hash);
        }
        if (skipped) {
            if (!new_argv) new_argv = createChangedFieldsArgv(c, c->argc, first_field, first_field, skipped, &new_argc);
            for (int i = 0; i < first_field - 1; i++) {
                new_argv[i] = c->argv[i];
                incrRefCount(c->argv[i]);
            }
            new_argv[first_field - 1] = createStringObjectFromLongLong(new_argc - first_field);
            replaceClientCommandVector(c, new_argc, new_argv);
        }
        notifyKeyspaceEvent(NOTIFY_HASH, "hpersist", c->argv[1], c->db->id);
        signalModifiedKey(c, c->db, c->argv[1]);
    }

    commitDeferredReplyBuffer(c, 1);
}

static void addHashExpiryToReply(client *c, mstime_t expiry, mstime_t basetime, int unit) {
    if (expiry == EXPIRY_NONE) {
        addReplyLongLong(c, -1);
    } else {
        mstime_t ttl = expiry - basetime;
        if (ttl < 0) ttl = 0;
        addReplyLongLong(c, unit == UNIT_MILLISECONDS ? ttl : ((ttl + 500) / 1000));
    }
}

static void httlReplyWithHashtable(client *c, hashtable *ht, robj **fields, size_t count, mstime_t basetime, int unit) {
    const void *keys[HASH_FIND_BATCH_SIZE];
    void *found_entries[HASH_FIND_BATCH_SIZE];
    while (count) {
        size_t batch = count > HASH_FIND_BATCH_SIZE ? HASH_FIND_BATCH_SIZE : count;

        for (size_t i = 0; i < batch; i++) {
            keys[i] = objectGetVal(fields[i]);
        }

        uint32_t found = hashtableFindBatch(ht, (int)batch, keys, found_entries);

        for (size_t i = 0; i < batch; i++) {
            if ((found >> i) & 1) {
                addHashExpiryToReply(c, entryGetExpiry(found_entries[i]), basetime, unit);
            } else {
                addReplyLongLong(c, -2);
            }
        }

        fields += batch;
        count -= batch;
    }
}

static void httlReplyWithListpack(client *c, unsigned char *zl, robj **fields, size_t count, mstime_t basetime, int unit) {
    sds keys[LP_FIND_BATCH_MAX_SIZE];
    unsigned char *found[LP_FIND_BATCH_MAX_SIZE];
    while (count) {
        size_t batch = count > LP_FIND_BATCH_MAX_SIZE ? LP_FIND_BATCH_MAX_SIZE : count;

        for (size_t i = 0; i < batch; i++) keys[i] = objectGetVal(fields[i]);
        lpFindBatch(zl, keys, (int)batch, 1, found);

        for (size_t i = 0; i < batch; i++) {
            mstime_t expiry = found[i] ? hashTypeListpackGetExpiry(zl, lpNext(zl, found[i])) : EXPIRY_NONE;
            if (found[i] && hashTypeListpackFieldIsValid(expiry)) {
                addHashExpiryToReply(c, expiry, basetime, unit);
            } else {
                addReplyLongLong(c, -2);
            }
        }

        fields += batch;
        count -= batch;
    }
}

/* High-Level Algorithm of HTTL / HPTTL / HEXPIRETIME / HPEXPIRETIME Commands:
 *
 * - These commands return the remaining time to live (TTL) or absolute expiry time
 *   of one or more fields in a hash.
 *
 * - HTTL / HPTTL:
 *   - Return relative TTL of each field (in seconds or milliseconds).
 *   - TTL is computed as the difference between current time and expiry time.
 *
 * - HEXPIRETIME / HPEXPIRETIME:
 *   - Return the absolute Unix time at which each field will expire
 *     (in seconds or milliseconds, depending on the variant).
 *
 * For each field requested:
 *   - If the field or hash does not exist: reply with -2.
 *   - If the field exists but has no expiration: reply with -1.
 *   - If the field has an expiration:
 *     - HTTL / HPTTL: reply with remaining TTL (clamped at 0 if negative).
 *     - HEXPIRETIME / HPEXPIRETIME: reply with the absolute expiry time.
 *
 * Return Value:
 * - An array of integers, one per field:
 *   - -2 = hash or field does not exist.
 *   - -1 = field exists but has no expiration.
 *   - >=0 = TTL or expiry time, depending on the command variant.
 *
 * Keyspace Notifications:
 * - None emitted; this command is read-only. */
void httlGenericCommand(client *c, mstime_t basetime, int unit) {
    int fields_index = 4;
    long long num_fields = 0, result = -2;

    if (strcasecmp(objectGetVal(c->argv[fields_index - 2]), "fields")) {
        addReplyErrorObject(c, shared.syntaxerr);
        return;
    }

    if (getLongLongFromObjectOrReply(c, c->argv[fields_index - 1], &num_fields, NULL) != C_OK) return;

    /* Check that the parsed fields number matches the real provided number of fields */
    if (!num_fields || num_fields != (c->argc - fields_index)) {
        addReplyErrorObject(c, shared.syntaxerr);
        return;
    }

    robj *hash = lookupKeyRead(c->db, c->argv[1]);

    if (checkType(c, hash, OBJ_HASH)) return;

    /* From this point we would return array reply */
    addReplyArrayLen(c, num_fields);

    if (hash && hash->encoding == OBJ_ENCODING_HASHTABLE && num_fields > 1) {
        httlReplyWithHashtable(c, objectGetVal(hash), c->argv + fields_index, num_fields, basetime, unit);
        return;
    }
    if (hash && hash->encoding == OBJ_ENCODING_LISTPACK && num_fields >= LP_FIND_BATCH_MIN_SIZE) {
        httlReplyWithListpack(c, objectGetVal(hash), c->argv + fields_index, num_fields, basetime, unit);
        return;
    }

    for (int i = 0; i < num_fields; i++) {
        if (!hash || hashTypeGetExpiry(hash, objectGetVal(c->argv[fields_index + i]), &result) == C_ERR) {
            addReplyLongLong(c, -2);
        } else {
            addHashExpiryToReply(c, result, basetime, unit);
        }
    }
}

void httlCommand(client *c) {
    httlGenericCommand(c, commandTimeSnapshot(), UNIT_SECONDS);
}

void hpttlCommand(client *c) {
    httlGenericCommand(c, commandTimeSnapshot(), UNIT_MILLISECONDS);
}

void hexpiretimeCommand(client *c) {
    httlGenericCommand(c, 0, UNIT_SECONDS);
}

void hpexpiretimeCommand(client *c) {
    httlGenericCommand(c, 0, UNIT_MILLISECONDS);
}

/* How many times bigger should be the hash compared to the requested size
 * for us to not use the "remove elements" strategy? Read later in the
 * implementation for more info. */
#define HRANDFIELD_SUB_STRATEGY_MUL 3

/* If client is trying to ask for a very large number of random elements,
 * queuing may consume an unlimited amount of memory, so we want to limit
 * the number of randoms per time. */
#define HRANDFIELD_RANDOM_SAMPLE_LIMIT 1000

/* Store the field (and optionally value) at the iterator cursor into
 * listpackEntry structs, for either encoding. The entries alias the hash
 * object's memory and stay valid as long as it isn't mutated. */
static inline void hashTypeCurrentToEntry(hashTypeIterator *hi, int withvalues, listpackEntry *f, listpackEntry *v) {
    if (hi->encoding == OBJ_ENCODING_LISTPACK) {
        f->sval = lpGetValue(hi->fptr, &f->slen, &f->lval);
        if (withvalues) v->sval = lpGetValue(hi->vptr, &v->slen, &v->lval);
    } else {
        size_t len;
        f->sval = (unsigned char *)hashTypeCurrentFromHashTable(hi, OBJ_HASH_FIELD, &len);
        f->slen = len;
        f->lval = 0;
        if (withvalues) {
            v->sval = (unsigned char *)hashTypeCurrentFromHashTable(hi, OBJ_HASH_VALUE, &len);
            v->slen = len;
            v->lval = 0;
        }
    }
}

/* Collect every live (non-expired) field into the caller-provided arrays,
 * which must have room for hashTypeLength(o) entries. Returns the number of
 * live fields collected. */
static unsigned long hashTypeCollectLive(robj *o, int withvalues, listpackEntry *fields, listpackEntry *values) {
    hashTypeIterator hi;
    unsigned long n = 0;
    hashTypeInitIterator(o, &hi);
    while (hashTypeNext(&hi) != C_ERR) {
        hashTypeCurrentToEntry(&hi, withvalues, &fields[n], withvalues ? &values[n] : NULL);
        n++;
    }
    hashTypeResetIterator(&hi);
    return n;
}

void hrandfieldWithCountCommand(client *c, long l, int withvalues) {
    unsigned long count, size;
    int uniq = 1;
    robj *hash;

    if ((hash = lookupKeyReadOrReply(c, c->argv[1], shared.emptyarray)) == NULL || checkType(c, hash, OBJ_HASH)) return;
    size = hashTypeLength(hash);
    bool has_volatile = hashTypeHasVolatileFields(hash);

    if (l >= 0) {
        count = (unsigned long)l;
    } else {
        count = -l;
        uniq = 0;
    }

    /* If count is zero, serve it ASAP to avoid special cases later. */
    if (count == 0) {
        addReply(c, shared.emptyarray);
        return;
    }

    writePreparedClient *wpc = prepareClientForFutureWrites(c);
    if (!wpc) return;

    void *replylen = addReplyDeferredLen(c);
    unsigned long reply_size = 0;

    /* Hashes with volatile fields take one generic, ghost-aware path over
     * hashTypeIterator (both encodings): expired-unreaped fields are skipped
     * and the expiration policy is honored. Hashes without field TTLs (the
     * common case) fall through to the original CASE 1-4 samplers, which are
     * only valid when every field is live. */
    if (has_volatile) {
        if (count == 1) {
            /* Single random field (HRANDFIELD key 1 and HRANDFIELD key -1):
             * delegate to hashTypeRandomElement so all single-pick forms
             * (including the no-count `HRANDFIELD key`) share identical
             * behavior and its O(1)-expected fast path. Read-only. */
            listpackEntry field, value;
            if (hashTypeRandomElement(hash, size, &field, withvalues ? &value : NULL) == C_OK) {
                hrandfieldReplyWithListpack(wpc, 1, &field, withvalues ? &value : NULL);
                reply_size = 1;
            }
            goto set_deferred_response;
        }
        if (!uniq) {
            /* With replacement: collect the live fields once, then draw. */
            listpackEntry *fields = zmalloc(sizeof(listpackEntry) * size);
            listpackEntry *values = withvalues ? zmalloc(sizeof(listpackEntry) * size) : NULL;
            unsigned long live = hashTypeCollectLive(hash, withvalues, fields, values);
            while (live > 0 && count--) {
                unsigned long idx = rand() % live;
                hrandfieldReplyWithListpack(wpc, 1, &fields[idx], values ? &values[idx] : NULL);
                if (c->flag.close_asap) break;
                reply_size++;
            }
            zfree(fields);
            if (values) zfree(values);
        } else if (count >= size) {
            /* CASE 2 (volatile): the request is at least the physical size,
             * hence at least every live field -- return them all in a single
             * pass, no sampling or buffering. hashTypeNext skips expired
             * fields, so only live fields are emitted. */
            hashTypeIterator hi;
            hashTypeInitIterator(hash, &hi);
            while (hashTypeNext(&hi) != C_ERR) {
                if (withvalues && c->resp > 2) addWritePreparedReplyArrayLen(wpc, 2);
                addHashIteratorCursorToReply(wpc, &hi, OBJ_HASH_FIELD);
                if (withvalues) addHashIteratorCursorToReply(wpc, &hi, OBJ_HASH_VALUE);
                reply_size++;
                if (c->flag.close_asap) break;
            }
            hashTypeResetIterator(&hi);
        } else {
            /* Distinct sample (count < size): reservoir sampling (Algorithm R)
             * in one pass. */
            listpackEntry *rf = zmalloc(sizeof(listpackEntry) * count);
            listpackEntry *rv = withvalues ? zmalloc(sizeof(listpackEntry) * count) : NULL;
            unsigned long seen = 0, filled = 0;
            hashTypeIterator hi;
            hashTypeInitIterator(hash, &hi);
            while (hashTypeNext(&hi) != C_ERR) {
                seen++;
                if (filled < count) {
                    hashTypeCurrentToEntry(&hi, withvalues, &rf[filled], withvalues ? &rv[filled] : NULL);
                    filled++;
                } else {
                    unsigned long j = rand() % seen;
                    if (j < count) hashTypeCurrentToEntry(&hi, withvalues, &rf[j], withvalues ? &rv[j] : NULL);
                }
            }
            hashTypeResetIterator(&hi);
            reply_size = filled;
            hrandfieldReplyWithListpack(wpc, filled, rf, rv);
            zfree(rf);
            if (rv) zfree(rv);
        }
        goto set_deferred_response;
    }

    /* Past this point every field is live: any hash with volatile fields was
     * handled (and returned) by the generic path above. */
    serverAssert(!has_volatile);

    /* CASE 1: The count was negative, so the extraction method is just:
     * "return N random elements" sampling the whole set every time.
     * This case is trivial and can be served without auxiliary data
     * structures. This case is the only one that also needs to return the
     * elements in random order. */
    if (!uniq || count == 1) {
        if (hash->encoding == OBJ_ENCODING_HASHTABLE) {
            while (count--) {
                listpackEntry field, value;

                /* In case we were unable to locate random element, it is probably because there is no such element
                 * since all elements are expired. */
                if (hashTypeRandomElement(hash, size, &field, &value) != C_OK)
                    break;

                if (withvalues && c->resp > 2) addWritePreparedReplyArrayLen(wpc, 2);
                addWritePreparedReplyBulkCBuffer(wpc, field.sval, field.slen);
                if (withvalues) addWritePreparedReplyBulkCBuffer(wpc, value.sval, value.slen);
                if (c->flag.close_asap) break;
                reply_size++;
            }
        } else if (hash->encoding == OBJ_ENCODING_LISTPACK) {
            listpackEntry *fields, *vals = NULL;
            unsigned long limit, sample_count;

            limit = count > HRANDFIELD_RANDOM_SAMPLE_LIMIT ? HRANDFIELD_RANDOM_SAMPLE_LIMIT : count;
            fields = zmalloc(sizeof(listpackEntry) * limit);
            if (withvalues) vals = zmalloc(sizeof(listpackEntry) * limit);
            while (count) {
                sample_count = count > limit ? limit : count;
                count -= sample_count;
                reply_size += sample_count;
                lpRandomPairs(objectGetVal(hash), sample_count, fields, vals);
                hrandfieldReplyWithListpack(wpc, sample_count, fields, vals);
                if (c->flag.close_asap) break;
            }
            zfree(fields);
            zfree(vals);
        }
        goto set_deferred_response;
    }

    /* CASE 2:
     * The number of requested elements is greater than the number of
     * elements inside the hash: simply return the whole hash. */
    if (count >= size) {
        hashTypeIterator hi;
        hashTypeInitIterator(hash, &hi);
        while (hashTypeNext(&hi) != C_ERR) {
            if (withvalues && c->resp > 2) addWritePreparedReplyArrayLen(wpc, 2);
            addHashIteratorCursorToReply(wpc, &hi, OBJ_HASH_FIELD);
            if (withvalues) addHashIteratorCursorToReply(wpc, &hi, OBJ_HASH_VALUE);
            reply_size++;
        }
        hashTypeResetIterator(&hi);

        goto set_deferred_response;
    }


    /* CASE 2.5 listpack only. Sampling unique elements, in non-random order.
     * Listpack encoded hashes are meant to be relatively small, so
     * HRANDFIELD_SUB_STRATEGY_MUL isn't necessary and we rather not make
     * copies of the entries. Instead, we emit them directly to the output
     * buffer.
     *
     * And it is inefficient to repeatedly pick one random element from a
     * listpack in CASE 4. So we use this instead. */
    if (hash->encoding == OBJ_ENCODING_LISTPACK) {
        reply_size = count < size ? count : size;
        listpackEntry *fields, *vals = NULL;
        fields = zmalloc(sizeof(listpackEntry) * count);
        if (withvalues) vals = zmalloc(sizeof(listpackEntry) * count);
        serverAssert(lpRandomPairsUnique(objectGetVal(hash), count, fields, vals) == count);
        hrandfieldReplyWithListpack(wpc, count, fields, vals);
        zfree(fields);
        zfree(vals);
        goto set_deferred_response;
    }

    /* CASE 3:
     * The number of elements inside the hash is not greater than
     * HRANDFIELD_SUB_STRATEGY_MUL times the number of requested elements.
     * In this case we create a hash from scratch with all the elements, and
     * subtract random elements to reach the requested number of elements.
     *
     * This is done because if the number of requested elements is just
     * a bit less than the number of elements in the hash, the natural approach
     * used into CASE 4 is highly inefficient. */
    if (count * HRANDFIELD_SUB_STRATEGY_MUL > size) {
        /* Hashtable encoding (generic implementation) */
        hashtable *ht = hashtableCreate(&sdsReplyHashtableType);
        hashtableExpand(ht, size);
        hashtableIterator iter;
        hashtableInitIterator(&iter, objectGetVal(hash), 0);
        void *entry;

        /* Add all the elements into the temporary hashtable. */
        while (hashtableNext(&iter, &entry)) {
            int res = hashtableAdd(ht, entry);
            serverAssert(res);
            reply_size++;
        }
        serverAssert(hashtableSize(ht) == reply_size);
        hashtableCleanupIterator(&iter);

        /* Remove random elements to reach the right count. */
        while (reply_size > count) {
            void *element;
            hashtableFairRandomEntry(ht, &element);
            hashtableDelete(ht, element);
            reply_size--;
        }

        /* Reply with what's in the temporary hashtable and release memory */
        hashtableInitIterator(&iter, ht, 0);
        void *next;
        while (hashtableNext(&iter, &next)) {
            sds field = entryGetField(next);
            size_t value_len;
            char *value = entryGetValue(next, &value_len);
            if (withvalues && c->resp > 2) addWritePreparedReplyArrayLen(wpc, 2);
            addWritePreparedReplyBulkCBuffer(wpc, field, sdslen(field));
            if (withvalues) addWritePreparedReplyBulkCBuffer(wpc, value, value_len);
        }

        hashtableCleanupIterator(&iter);
        hashtableRelease(ht);
    }

    /* CASE 4: We have a big hash compared to the requested number of elements.
     * In this case we can simply get random elements from the hash and add
     * to the temporary hash, trying to eventually get enough unique elements
     * to reach the specified count. */
    else {
        /* Hashtable encoding (generic implementation) */
        unsigned long added = 0;
        unsigned long maxtries = (count > ULONG_MAX / 10) ? ULONG_MAX : count * 10;
        listpackEntry field, value;
        hashtable *ht = hashtableCreate(&setHashtableType);
        hashtableExpand(ht, count);
        while (added < count && maxtries--) {
            /* In case we were unable to locate random element, it is probably because there is no such element
             * since all elements are expired. */
            if (hashTypeRandomElement(hash, size, &field, withvalues ? &value : NULL) != C_OK)
                break;

            /* Try to add the object to the hashtable. If expired, stop adding (there are probably non left).
             * If it already exists free it; otherwise, increment the number of objects we have
             * in the result hashtable. */
            sds sfield = hashSdsFromListpackEntry(&field);
            if (!hashtableAdd(ht, sfield)) {
                sdsfree(sfield);
                continue;
            }
            added++;

            /* We can reply right away, so that we don't need to store the value in the dict. */
            if (withvalues && c->resp > 2) addWritePreparedReplyArrayLen(wpc, 2);
            hashReplyFromListpackEntry(c, &field);
            if (withvalues) hashReplyFromListpackEntry(c, &value);
        }

        /* Release memory */
        hashtableRelease(ht);
        reply_size = added;
    }

set_deferred_response:
    /* Set the reply count, RESP3 responds with nested array, RESP2 with flat one. */
    if (withvalues && c->resp == 2)
        setDeferredArrayLen(c, replylen, reply_size * 2);
    else
        setDeferredArrayLen(c, replylen, reply_size);
}

/* HRANDFIELD key [<count> [WITHVALUES]] */
void hrandfieldCommand(client *c) {
    long l;
    int withvalues = 0;
    robj *hash;
    listpackEntry ele;

    if (c->argc >= 3) {
        if (getRangeLongFromObjectOrReply(c, c->argv[2], -LONG_MAX, LONG_MAX, &l, NULL) != C_OK) return;
        if (c->argc > 4 || (c->argc == 4 && strcasecmp(objectGetVal(c->argv[3]), "withvalues"))) {
            addReplyErrorObject(c, shared.syntaxerr);
            return;
        } else if (c->argc == 4) {
            withvalues = 1;
            if (l < -LONG_MAX / 2 || l > LONG_MAX / 2) {
                addReplyError(c, "value is out of range");
                return;
            }
        }
        hrandfieldWithCountCommand(c, l, withvalues);

        return;
    }

    /* Handle variant without <count> argument. Reply with simple bulk string */
    if ((hash = lookupKeyReadOrReply(c, c->argv[1], shared.null[c->resp])) == NULL || checkType(c, hash, OBJ_HASH)) {
        return;
    }
    if (hashTypeRandomElement(hash, hashTypeLength(hash), &ele, NULL) == C_OK)
        hashReplyFromListpackEntry(c, &ele);
    else
        addReplyNull(c);
}

/* Context structure for tracking expiry operations on hash fields. */
typedef struct {
    robj *key;              /* the hash object */
    unsigned long n_fields; /* number of entries processed */
    robj **fields;          /* array of expired entries to replicate later */
} expiryContext;

/* Callback for popping expired entries from the volatile set.
 * Deletes the entry from the hash table and tracks it in the expiry context.
 *
 * This function does not incr the dirty counter. Caller needs to increment
 * it themselves if necessary.
 *
 * Returns 1 if deleted, 0 if nothing to do. */
static int hashTypeExpireEntry(void *entry, void *c) {
    expiryContext *ctx = c;
    robj *o = ctx->key;
    serverAssert(objectGetEncoding(o) == OBJ_ENCODING_HASHTABLE && hashtableSize(objectGetVal(o)) > 0);
    hashtable *ht = objectGetVal(o);
    void *entry_ptr = NULL;
    bool deleted = hashtablePop(ht, entry, &entry_ptr);
    if (deleted) {
        if (ctx->fields)
            ctx->fields[ctx->n_fields++] = createStringObjectFromSds(entryGetField(entry));
        server.stat_expiredfields++;
        entryFree(entry);
        return 1;
    }
    return 0;
}

/* Extract expired entries from a hash object's volatile set.
 * Returns number of expired entries, populates `out_entries`. */
size_t hashTypeDeleteExpiredFields(robj *o, mstime_t now, unsigned long max_fields, robj **out_entries) {
    if (objectGetEncoding(o) == OBJ_ENCODING_LISTPACK) {
        unsigned char *zl = objectGetVal(o);
        unsigned char *p = lpFirst(zl);
        size_t expired_count = 0;
        unsigned char field_intbuf[LP_INTBUF_SIZE];

        while (p && expired_count < max_fields) {
            unsigned char *fptr = p;
            int64_t flen;
            unsigned char *field = lpGet(fptr, &flen, field_intbuf);
            unsigned char *vptr = lpNext(zl, fptr);
            if (!vptr) break;

            mstime_t expiry = hashTypeListpackGetExpiry(zl, vptr);
            if (expiry != EXPIRY_NONE && expiry <= now) {
                if (out_entries) {
                    out_entries[expired_count] = createStringObject((char *)field, flen);
                }
                /* Delete the field/value pair (trailing metadata goes with
                 * it). fptr is updated to the entry following the deleted
                 * range (NULL at EOF), so we resume the scan from there
                 * instead of restarting, keeping the reap linear. */
                zl = lpDeleteRangeWithEntry(zl, &fptr, 2);
                objectSetVal(o, zl);
                server.stat_expiredfields++;
                expired_count++;
                p = fptr;
                continue;
            }

            p = lpNext(zl, vptr);
        }

        /* Bulk-update the aggregate header once: doing it per deletion would
         * reallocate the listpack under the scan cursor. */
        hashTypeUpdateVolatileCount(o, -(long)expired_count);

        return expired_count;
    }

    serverAssert(objectGetEncoding(o) == OBJ_ENCODING_HASHTABLE);
    vset *vset = hashTypeGetVolatileSet(o);
    if (!vset) {
        return 0;
    }

    serverAssert(!vsetIsEmpty(vset));
    /* skip TTL checks temporarily (to allow hashtable pops) */
    hashTypeIgnoreTTL(o, true, NULL);
    expiryContext ctx = {.key = o, .fields = out_entries, .n_fields = 0};
    size_t expired = vsetRemoveExpired(vset, entryGetExpiryVsetFunc, hashTypeExpireEntry, now, max_fields, &ctx);
    serverAssert(ctx.n_fields <= max_fields);
    if (vsetIsEmpty(vset)) {
        hashTypeFreeVolatileSet(o);
    } else {
        hashTypeIgnoreTTL(o, false, NULL);
    }
    return expired;
}

/* Hashtable scan callback for hash datatype */
static void defragHashTypeEntry(void *privdata, void *element_ref) {
    entry **entry_ref = (entry **)element_ref;
    entry *old_entry = *entry_ref;

    entry *new_entry = entryDefrag(old_entry, activeDefragAlloc, activeDefragSds);
    if (new_entry) {
        mstime_t expiry = entryGetExpiry(new_entry);
        /* In case the entry is tracked we need to update it in the volatile set */
        if (expiry != EXPIRY_NONE) {
            // We don't need to pass the db because db-level tracking isn't going to change for this update.
            hashTypeTrackUpdateEntry(privdata, old_entry, new_entry, expiry, expiry);
        }
        *entry_ref = new_entry;
    }
}

size_t hashTypeScanDefrag(robj *ob, size_t cursor, void *(*defragAllocfn)(void *)) {
    if (ob->encoding == OBJ_ENCODING_LISTPACK) {
        unsigned char *newzl;
        if ((newzl = activeDefragAlloc(objectGetVal(ob)))) objectSetVal(ob, newzl);
        return 0;
    }
    serverAssert(ob->encoding == OBJ_ENCODING_HASHTABLE);
    static struct volatileSetCursor {
        size_t cursor;
        bool is_vsetDefrag;
    } volaSetIter;
    static struct volatileSetCursor *vset_cursor = NULL;

    /* The deferred defrag cursor is shared by all types. If the key was
     * replaced by this hash mid-scan, the cursor is another scanner's number,
     * not our address, so start over. */
    vset_cursor = (cursor == (size_t)&volaSetIter) ? &volaSetIter : NULL;

    if (!vset_cursor) {
        /* New object scan */
        hashtable *ht = objectGetVal(ob);
        /* defrag the hashtable struct and tables */
        hashtable *new_hashtable = hashtableDefragTables(ht, defragAllocfn);
        if (new_hashtable) objectSetVal(ob, new_hashtable);
        vset_cursor = &volaSetIter;
        vset_cursor->cursor = 0;
        vset_cursor->is_vsetDefrag = false;
    }

    if (!vset_cursor->is_vsetDefrag) {
        hashtable *ht = objectGetVal(ob);
        vset_cursor->cursor = hashtableScanDefrag(ht, vset_cursor->cursor, defragHashTypeEntry, ob,
                                                  defragAllocfn,
                                                  HASHTABLE_SCAN_EMIT_REF | HASHTABLE_SCAN_PREFETCH);
        if (vset_cursor->cursor == 0) {
            if (hashTypeHasVolatileFields(ob)) {
                /* We're done scanning the hash table, continue to defrag the volatile set only if there's one. */
                vset_cursor->is_vsetDefrag = true;
            } else {
                /* We're done with this object. */
                return 0;
            }
        }
    } else {
        /* We're already defraging volatile set. */
        vset *vset = hashTypeGetVolatileSet(ob);
        vset_cursor->cursor = vsetScanDefrag(vset, vset_cursor->cursor, activeDefragAlloc);
        if (vset_cursor->cursor == 0) {
            /* We're done with this hash object. */
            return 0;
        }
    }
    return (long)vset_cursor;
}
