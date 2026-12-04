/* Item records of the feature B-tree (records embedded in the leaves).
 *
 * An item handle points at the first byte of the KEY data of a record. The
 * key is [8 B sortable score][member] for zsets (keys of 8 bytes or more) or
 * any bytes (shorter keys, tests). The key data is preceded by a header that
 * is compatible with the sds flags byte, so the zset hashtable callbacks can
 * tell stored items from plain lookup keys by the type bits of handle[-1]:
 *
 *   short:  [flags][key]            flags = (keylen - 8) << 3 | 5,  8 <= keylen <= 39
 *   long:   [L][flags][key]         flags = 7, L = keylen (0..254, not 0xFF)
 *   escape: [0xFF][flags][8 B]      flags = 7; the 8 B sds pointer to the key
 *                                   sits at the handle (fbtEscOff). A sanitizer
 *                                   build keeps it at the first 8-aligned
 *                                   address at or after the handle, so that
 *                                   the leak scan sees it: the record is then
 *                                   [0xFF][flags][15 B], 17 B
 *
 * sds type values 5, 6 and 7 are unused by sds.h (a plain sds has type 0..4),
 * so a stored item is never mistaken for a lookup key.
 *
 * Items live inside leaf nodes (interior pointers). Detached items (popped
 * items, fbtreeItemCreateDetached) use the same record in a zmalloc block, so
 * every reader decodes both kinds the same way.
 *
 * No handle is an sds. Never call sdslen() on a handle.
 *
 * The zset hashtable stores the handle as its entry. */

#ifndef FBTREE_ITEM_H
#define FBTREE_ITEM_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "sds.h"

#define FBTREE_ITEM_ESC 0xFF
#define FBTREE_ITEM_TYPE_SHORT 5
#define FBTREE_ITEM_TYPE_LONG 7
#define FBTREE_ITEM_SHORT_MIN_KEY 8
#define FBTREE_ITEM_SHORT_MAX_KEY (FBTREE_ITEM_SHORT_MIN_KEY + 31)
#ifndef FBTREE_EMBED_MAX_KEY
/* Largest key (8 B score + member) stored inline. 135 = members up to 127 B;
 * longer members escape to an sds outside the leaf. */
#define FBTREE_EMBED_MAX_KEY 135
#endif
static_assert(FBTREE_EMBED_MAX_KEY >= FBTREE_ITEM_SHORT_MAX_KEY && FBTREE_EMBED_MAX_KEY < FBTREE_ITEM_ESC,
              "embed limit must fit the length byte");

/* Largest record: 2 B header, 8 B score, member. */
#define FBTREE_ITEM_MAX_RECORD (2 + FBTREE_EMBED_MAX_KEY)
/* An escape record: 2 B header, then the 8 B sds pointer at the handle. The
 * pointer is not 8-aligned, so a sanitizer build, whose leak scan only sees
 * aligned pointers, keeps it at the first 8-aligned address instead (15 B,
 * offset 0..7 from the handle): then the record is 17 B. The leak scanner
 * (LeakSanitizer) has the same limit, so the aligned layout is also used when
 * it runs alone. gcc has no predefined macro for -fsanitize=leak: build with
 * -DFBTREE_ESC_ALIGNED=1 (make SANITIZER=leak does this). */
#if defined(__SANITIZE_ADDRESS__)
#ifndef FBTREE_ESC_ALIGNED
#define FBTREE_ESC_ALIGNED 1
#endif
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(leak_sanitizer)
#ifndef FBTREE_ESC_ALIGNED
#define FBTREE_ESC_ALIGNED 1
#endif
#endif
#endif
#ifdef FBTREE_ESC_ALIGNED
#define FBTREE_ITEM_ESC_RECORD (2 + 7 + 8)
#else
#define FBTREE_ITEM_ESC_RECORD (2 + 8)
#endif

#define FBTREE_SCORE_BYTES 8

/* Header bytes before the key, for a key length. */
static inline size_t fbtreeItemHdrForKey(size_t keylen) {
    return (keylen >= FBTREE_ITEM_SHORT_MIN_KEY && keylen <= FBTREE_ITEM_SHORT_MAX_KEY) ? 1 : 2;
}

static inline int fbtreeItemIsShort(const char *item) {
    return ((unsigned char)item[-1] & 7) == FBTREE_ITEM_TYPE_SHORT;
}
static inline int fbtreeItemIsEscape(const char *item) {
    return !fbtreeItemIsShort(item) && (unsigned char)item[-2] == FBTREE_ITEM_ESC;
}
/* Offset of the sds pointer from an escape handle. */
static inline size_t fbtEscOff(const char *item) {
#ifdef FBTREE_ESC_ALIGNED
    return (size_t)(-(uintptr_t)item) & 7;
#else
    (void)item;
    return 0;
#endif
}
static inline sds fbtreeItemEscapeSds(const char *item) {
    sds s;
    memcpy(&s, item + fbtEscOff(item), sizeof(s));
    return s;
}
static inline void fbtreeItemSetEscapeSds(char *item, sds s) {
    memcpy(item + fbtEscOff(item), &s, sizeof(s));
}
/* Copy a record of `sz` bytes whose handle is `src` (header `hdr` bytes before
 * it) to the record start `dst_rec`, which may overlap the source. An escape
 * record gets its pointer re-placed at the offset of the new handle (0, or the
 * aligned offset in a sanitizer build). */
static inline void fbtreeItemCopyRecord(char *dst_rec, const char *src, size_t hdr, size_t sz) {
    int esc = hdr == 2 && (unsigned char)src[-2] == FBTREE_ITEM_ESC;
    sds s = esc ? fbtreeItemEscapeSds(src) : NULL;
    memmove(dst_rec, src - hdr, sz);
    if (esc) fbtreeItemSetEscapeSds(dst_rec + 2, s);
}
/* True for a stored record handle, false for a plain lookup sds. */
static inline int fbtreeItemIsStored(const char *p) {
    unsigned char t = (unsigned char)p[-1] & 7;
    return t == FBTREE_ITEM_TYPE_SHORT || t == FBTREE_ITEM_TYPE_LONG;
}

static inline uint64_t fbtLoadBE8(const char *p) {
    uint64_t v;
    memcpy(&v, p, 8);
    return __builtin_bswap64(v);
}
static inline void fbtStoreBE8(char *p, uint64_t v) {
    v = __builtin_bswap64(v);
    memcpy(p, &v, 8);
}

/* ---- record access ---- */

/* Key length of an embedded (non-escape) record, from its header. */
static inline size_t fbtItemKeyLen(const char *item) {
    unsigned char f = (unsigned char)item[-1];
    if ((f & 7) == FBTREE_ITEM_TYPE_SHORT) return FBTREE_ITEM_SHORT_MIN_KEY + (f >> 3);
    return (unsigned char)item[-2];
}

/* Key bytes ([8 B sortable][member]) and length of an item. */
static inline const char *fbtreeItemKey(const char *item, size_t *len) {
    unsigned char f = (unsigned char)item[-1];
    if (__builtin_expect((f & 7) == FBTREE_ITEM_TYPE_SHORT, 1)) {
        *len = FBTREE_ITEM_SHORT_MIN_KEY + (f >> 3);
        return item;
    }
    unsigned char l = (unsigned char)item[-2];
    if (l != FBTREE_ITEM_ESC) {
        *len = l;
        return item;
    }
    sds s = fbtreeItemEscapeSds(item);
    *len = sdslen(s);
    return s;
}

/* Start of the member bytes and their length. For the zset only (keylen >= 8). */
static inline const char *fbtreeItemMember(const char *item, size_t *len) {
    const char *k = fbtreeItemKey(item, len);
    *len -= FBTREE_SCORE_BYTES;
    return k + FBTREE_SCORE_BYTES;
}
/* Sortable score (host order) of a zset record (keylen >= 8). */
static inline uint64_t fbtreeItemSortable(const char *item) {
    if (!fbtreeItemIsShort(item) && (unsigned char)item[-2] == FBTREE_ITEM_ESC) return fbtLoadBE8(fbtreeItemEscapeSds(item));
    return fbtLoadBE8(item);
}

static inline double fbtSortableToDouble(uint64_t x) {
    uint64_t bits = (x >> 63) ? (x ^ (1ULL << 63)) : ~x;
    double d;
    memcpy(&d, &bits, sizeof(d));
    return d;
}
/* Score of a zset record as a double. */
static inline double fbtreeItemScore(const char *item) {
    return fbtSortableToDouble(fbtreeItemSortable(item));
}

/* Start of the record (header included) and its size in bytes. */
static inline size_t fbtreeItemHdr(const char *item) {
    return fbtreeItemIsShort(item) ? 1 : 2;
}
static inline const char *fbtreeItemRecordStart(const char *item) {
    return item - fbtreeItemHdr(item);
}
static inline size_t fbtreeItemRecordSize(const char *item) {
    size_t hdr = fbtreeItemHdr(item);
    if (hdr == 1) return 1 + FBTREE_ITEM_SHORT_MIN_KEY + ((unsigned char)item[-1] >> 3);
    unsigned char l = (unsigned char)item[-2];
    if (l == FBTREE_ITEM_ESC) return FBTREE_ITEM_ESC_RECORD;
    return 2 + (size_t)l;
}

/* Write a record for `key` into rec (FBTREE_ITEM_MAX_RECORD bytes) and return
 * its size. When keylen > FBTREE_EMBED_MAX_KEY, `esc` must be the sds that
 * holds the key (the record takes ownership). The handle is
 * rec + fbtreeItemHdrForKey(keylen) (rec + 2 for an escape). */
static inline size_t fbtreeItemEncodeRec(char *rec, const char *key, size_t keylen, sds esc) {
    if (keylen > FBTREE_EMBED_MAX_KEY) {
        rec[0] = (char)FBTREE_ITEM_ESC;
        rec[1] = (char)FBTREE_ITEM_TYPE_LONG;
        memset(rec + 2, 0, FBTREE_ITEM_ESC_RECORD - 2);
        fbtreeItemSetEscapeSds(rec + 2, esc);
        return FBTREE_ITEM_ESC_RECORD;
    }
    size_t hdr = fbtreeItemHdrForKey(keylen);
    if (hdr == 1) {
        rec[0] = (char)(((keylen - FBTREE_ITEM_SHORT_MIN_KEY) << 3) | FBTREE_ITEM_TYPE_SHORT);
    } else {
        rec[0] = (char)keylen;
        rec[1] = (char)FBTREE_ITEM_TYPE_LONG;
    }
    memcpy(rec + hdr, key, keylen);
    return hdr + keylen;
}

#endif /* FBTREE_ITEM_H */
