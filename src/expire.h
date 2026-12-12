#ifndef EXPIRE_H
#define EXPIRE_H

/* Include feature-test macros early for unit tests that include expire.h
 * before server.h. */
#include "dict.h"
#include "fmacros.h"

#include <stdbool.h>
#include "util.h"

/* Special Expiry values */
#define EXPIRY_NONE -1

/* The nearer and the farther of two item expiries. EXPIRY_NONE counts as never. */
static inline mstime_t expiryMin(mstime_t a, mstime_t b) {
    if (a == EXPIRY_NONE) return b;
    if (b == EXPIRY_NONE) return a;
    return a < b ? a : b;
}

static inline mstime_t expiryMax(mstime_t a, mstime_t b) {
    if (a == EXPIRY_NONE || b == EXPIRY_NONE) return EXPIRY_NONE;
    return a > b ? a : b;
}

/* Flags for expireIfNeeded */
#define EXPIRE_FORCE_DELETE_EXPIRED 1
#define EXPIRE_AVOID_DELETE_EXPIRED 2

#define ACTIVE_EXPIRE_CYCLE_SLOW 0
#define ACTIVE_EXPIRE_CYCLE_FAST 1

/* Command flags for items expiration update conditions */
#define EXPIRE_NX (1 << 0)
#define EXPIRE_XX (1 << 1)
#define EXPIRE_GT (1 << 2)
#define EXPIRE_LT (1 << 3)

/* Return values of the commands that modify item expiration. */
typedef enum {
    EXPIRATION_MODIFICATION_NOT_EXIST = -2,       /* the provided object is NULL or the item was not found */
    EXPIRATION_MODIFICATION_SUCCESSFUL = 1,       /* the expiration time was applied or modified */
    EXPIRATION_MODIFICATION_FAILED_CONDITION = 0, /* a conditional flag (NX / XX / GT / LT) was not met */
    EXPIRATION_MODIFICATION_FAILED = -1,          /* the modification failed (e.g. HPERSIST on an item without expiration) */
    EXPIRATION_MODIFICATION_EXPIRE_ASAP = 2,      /* the time was in the past, so the item expired immediately */
} expiryModificationResult;

/* Return values for expireIfNeeded */
typedef enum {
    KEY_VALID = 0, /* Could be volatile and not yet expired, non-volatile, or even nonexistent key. */
    KEY_EXPIRED,   /* Logically expired but not yet deleted. */
    KEY_DELETED    /* The key was deleted now. */
} keyStatus;

/* Return value for getExpirationPolicy */
typedef enum {
    POLICY_IGNORE_EXPIRE, /* Ignore expiration time of items and treat them as valid. */
    POLICY_KEEP_EXPIRED,  /* Ignore items which are expired but do not actively delete them. */
    POLICY_DELETE_EXPIRED /* Delete expired keys on access. */
} expirationPolicy;

/* Types of active expiry jobs. Used to track and orchestrate
 * separate expiry mechanisms within the same database.
 *
 * KEYS:   Expiry of top-level keys via db->expires.
 * ITEMS:  Expiry of volatile items (hash fields, set members) via db->keys_with_volatile_items.
 *
 * ACTIVE_EXPIRY_TYPE_COUNT: Number of expiry types, used for sizing arrays and iteration. */
enum activeExpiryType {
    KEYS,
    ITEMS,
    ACTIVE_EXPIRY_TYPE_COUNT
};

/* Forward declarations */
typedef struct client client;
typedef struct serverObject robj;
typedef struct serverDb serverDb;

/* return the relevant expiration policy based on the current server state and the provided flags.
 * FLAGS can indicate either:
 * EXPIRE_AVOID_DELETE_EXPIRED - which indicate the command is explicitly executed with the NO_EXPIRE flag.
 * EXPIRE_FORCE_DELETE_EXPIRED - which indicate to delete expired keys even in case of a replica (for the writable replicas case) */
expirationPolicy getExpirationPolicyWithFlags(int flags);
int parseExtendedExpireArgumentsOrReply(client *c, int *flags, int max_args);
int convertExpireArgumentToUnixTime(client *c, robj *arg, mstime_t basetime, int unit, mstime_t *unixtime);

/* Per-item TTL primitives of a listpack-encoded object. */
bool listpackObjectIgnoreTTL(bool ignore);
void listpackObjectUpdateVolatileCount(robj *o, long delta);
bool listpackObjectItemIsValid(long long expiry);

robj **createChangedItemsArgv(client *c, size_t size, int dst, int items_index, int first_skipped, int *argc);

/* Handling of expired keys and hash fields */
ustime_t activeExpireCycle(int type);
void expireReplicaKeys(void);
void rememberReplicaKeyWithExpire(serverDb *db, robj *key);
void flushReplicaKeysWithExpireList(int async);
size_t getReplicaKeyWithExpireCount(void);
bool timestampIsExpired(mstime_t when);
void freeReplicaKeysWithExpireAsync(dict *replica_keys_with_expire);

#endif
