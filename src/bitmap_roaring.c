/*
 * Copyright Valkey Contributors.
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

/* The bitmap data type, stored as a Roaring bitmap.
 *
 * A bitmap is a value of type OBJ_BITMAP (TYPE reports "bitmap"): a sequence
 * of bits, like a string used as a bitmap, but stored as a compressed Roaring
 * bitmap (https://roaringbitmap.org) instead of an array of bytes. Bit i, that
 * is bit 7 - (i % 8) of byte i / 8 for a string, is the value i of the Roaring
 * bitmap. We also keep the length of the bitmap in bytes: it can extend past
 * the last set bit, and the bit commands depend on it (BITCOUNT and BITPOS
 * ranges, BITOP result lengths), so they return the same results for a bitmap
 * and for the string holding the same bytes.
 *
 * Roaring bitmaps split the 32-bit values into chunks of 2^16, each stored in
 * a container: a sorted array of up to 4096 16-bit values, a bitset of 2^16
 * bits, or a list of runs. To build a Roaring bitmap from bytes, we write the
 * documented portable serialization format of CRoaring
 * (https://roaringbitmap.github.io/RoaringFormatSpec/): a bitset container
 * holds the same bits as 8 KB of the string, with the bits of each byte in
 * reverse order. To get bytes back, we read the bitmap as 64-bit words with
 * roaring_bitmap_word_range_to_bitset(). */

/* Before any system header, as in server.h. */
#include "fmacros.h"

/* roaring.h comes before server.h: on x86 it includes the intrinsic headers,
 * whose mm_malloc.h calls malloc() and free(), which server.h marks
 * deprecated. The vendored header also does not build cleanly with our
 * warning flags. */
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wundef"
#pragma GCC diagnostic ignored "-Wpedantic"
#endif
#if defined(__clang__)
#pragma clang diagnostic ignored "-Wstatic-in-inline"
#endif
#include "roaring.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
/* server.h defines its own. */
#undef STRINGIFY
#undef STRINGIFY_IMPLEMENTATION_

#include "server.h"
#include "bitmap_roaring.h"

typedef struct bitmapRoaring {
    roaring_bitmap_t *rb;
    size_t len; /* Length of the bitmap in bytes. */
} bitmapRoaring;

#define CHUNK_BYTES 8192 /* Bytes of the string covered by a container. */
#define ARRAY_MAX_CARD 4096
#define COOKIE_NO_RUN 12346
#define MAX_WORDS ((uint64_t)1 << 26) /* 64-bit words covering the 2^32 values. */
#define WINDOW_WORDS 512              /* Words read at once. */
#define MAX_WRITE_BYTES 9             /* Bytes written at once by BITFIELD. */

static inline bitmapRoaring *getBitmap(const robj *o) {
    serverAssert(o->type == OBJ_BITMAP && o->encoding == OBJ_ENCODING_ROARING);
    return objectGetVal(o);
}

/* ----------------------------- Memory ------------------------------------ */

static void *roaringMalloc(size_t size) {
    return zmalloc(size);
}

static void *roaringRealloc(void *ptr, size_t size) {
    return zrealloc(ptr, size);
}

static void *roaringCalloc(size_t count, size_t size) {
    if (size && count > SIZE_MAX / size) return NULL;
    return zcalloc(count * size);
}

static void roaringFree(void *ptr) {
    zfree(ptr);
}

static void *roaringAlignedMalloc(size_t alignment, size_t size) {
    serverAssert(alignment <= CACHE_LINE_SIZE);
    return zmalloc_cache_aligned(size);
}

/* Route the allocations of CRoaring through zmalloc so they count as used
 * memory. */
void bitmapRoaringInit(void) {
    roaring_memory_t hooks = {
        .malloc = roaringMalloc,
        .realloc = roaringRealloc,
        .calloc = roaringCalloc,
        .free = roaringFree,
        .aligned_malloc = roaringAlignedMalloc,
        .aligned_free = roaringFree,
    };
    roaring_init_memory_hook(hooks);
}

/* ----------------------------- Helpers ----------------------------------- */

static inline unsigned char reverseBits(unsigned char b) {
    b = (unsigned char)((b & 0xF0) >> 4 | (b & 0x0F) << 4);
    b = (unsigned char)((b & 0xCC) >> 2 | (b & 0x33) << 2);
    b = (unsigned char)((b & 0xAA) >> 1 | (b & 0x55) << 1);
    return b;
}

static inline void writeLE16(unsigned char *p, uint16_t v) {
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
}

static inline void writeLE32(unsigned char *p, uint32_t v) {
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16);
    p[3] = (unsigned char)(v >> 24);
}

/* Reverses the order of the bits in each byte of a word. */
static inline uint64_t reverseBitsInBytes(uint64_t w) {
    w = (w >> 1 & 0x5555555555555555ULL) | (w & 0x5555555555555555ULL) << 1;
    w = (w >> 2 & 0x3333333333333333ULL) | (w & 0x3333333333333333ULL) << 2;
    w = (w >> 4 & 0x0F0F0F0F0F0F0F0FULL) | (w & 0x0F0F0F0F0F0F0F0FULL) << 4;
    return w;
}

/* --------------------------- Run containers ------------------------------ */

/* CRoaring (since 5.6.0) converts a run container that grows past
 * RUN_CONTAINER_MAX_EFFICIENT_RUNS runs, the size of a bitset, on every write
 * and set operation, so containers stay near 8 KB, as for the string. A
 * serialized payload (BITIMPORT, RDB) can still hold a run container of up to
 * 32,768 runs (128 KB, 16 times the bitset): deserialization keeps it, so we
 * convert it. */
static void compactRunContainers(roaring_bitmap_t *rb) {
    roaring_array_t *ra = &rb->high_low_container;
    for (int32_t i = 0; i < ra->size; i++) {
        if (ra->typecodes[i] != RUN_CONTAINER_TYPE) continue;
        run_container_t *rc = CAST_run(ra->containers[i]);
        if (rc->n_runs <= RUN_CONTAINER_MAX_EFFICIENT_RUNS) continue;
        uint8_t typecode;
        ra->containers[i] = convert_run_to_efficient_container_and_free(rc, &typecode);
        ra->typecodes[i] = typecode;
    }
}

static robj *createObjectFromRoaring(roaring_bitmap_t *rb, size_t len) {
    bitmapRoaring *bm = zmalloc(sizeof(*bm));
    bm->rb = rb;
    bm->len = len;
    robj *o = createObject(OBJ_BITMAP, bm);
    objectSetEncoding(o, OBJ_ENCODING_ROARING);
    return o;
}

/* --------------------------- Conversions --------------------------------- */

/* Builds a Roaring bitmap holding the bits of the 'len' bytes at 'p'. */
static roaring_bitmap_t *roaringFromBytes(const unsigned char *p, size_t len) {
    serverAssert(len <= BITMAP_ROARING_MAX_BYTES);
    size_t nchunks = (len + CHUNK_BYTES - 1) / CHUNK_BYTES;
    uint32_t *cards = zmalloc(sizeof(uint32_t) * (nchunks ? nchunks : 1));
    size_t ncontainers = 0, payload = 0;
    for (size_t c = 0; c < nchunks; c++) {
        size_t bytes = len - c * CHUNK_BYTES < CHUNK_BYTES ? len - c * CHUNK_BYTES : CHUNK_BYTES;
        cards[c] = (uint32_t)serverPopcount((void *)(p + c * CHUNK_BYTES), (long)bytes);
        if (cards[c] == 0) continue;
        ncontainers++;
        payload += cards[c] <= ARRAY_MAX_CARD ? 2 * (size_t)cards[c] : CHUNK_BYTES;
    }
    if (ncontainers == 0) {
        zfree(cards);
        return roaring_bitmap_create();
    }

    /* Cookie, number of containers, then for each container its key and
     * cardinality minus one, then its offset, then the containers. */
    size_t header = 8 + 8 * ncontainers;
    size_t total = header + payload;
    unsigned char *buf = zmalloc(total);
    writeLE32(buf, COOKIE_NO_RUN);
    writeLE32(buf + 4, (uint32_t)ncontainers);
    unsigned char *keys = buf + 8, *offsets = buf + 8 + 4 * ncontainers, *out = buf + header;
    for (size_t c = 0; c < nchunks; c++) {
        uint32_t card = cards[c];
        if (card == 0) continue;
        writeLE16(keys, (uint16_t)c);
        writeLE16(keys + 2, (uint16_t)(card - 1));
        keys += 4;
        writeLE32(offsets, (uint32_t)(out - buf));
        offsets += 4;
        const unsigned char *chunk = p + c * CHUNK_BYTES;
        size_t bytes = len - c * CHUNK_BYTES < CHUNK_BYTES ? len - c * CHUNK_BYTES : CHUNK_BYTES;
        if (card <= ARRAY_MAX_CARD) {
            for (size_t b = 0; b < bytes; b++) {
                unsigned int v = reverseBits(chunk[b]);
                while (v) {
                    writeLE16(out, (uint16_t)(b * 8 + __builtin_ctz(v)));
                    out += 2;
                    v &= v - 1;
                }
            }
        } else {
            for (size_t b = 0; b < bytes; b++) out[b] = reverseBits(chunk[b]);
            memset(out + bytes, 0, CHUNK_BYTES - bytes);
            out += CHUNK_BYTES;
        }
    }
    serverAssert((size_t)(out - buf) == total);
    zfree(cards);

    roaring_bitmap_t *rb = roaring_bitmap_portable_deserialize_safe((const char *)buf, total);
    zfree(buf);
    serverAssert(rb != NULL);
    roaring_bitmap_run_optimize(rb);
    roaring_bitmap_shrink_to_fit(rb);
    return rb;
}

/* Writes into dst[0..count) the bytes start..start+count-1 of the string
 * held by 'rb'. Bytes past the 2^32 bits of a Roaring bitmap are zero. */
static void roaringToBytes(const roaring_bitmap_t *rb, size_t start, size_t count, unsigned char *dst) {
    uint64_t words[WINDOW_WORDS];
    size_t done = 0;
    while (done < count) {
        size_t byte = start + done, want = count - done;
        uint64_t first_word = byte / 8;
        if (first_word >= MAX_WORDS) {
            memset(dst + done, 0, want);
            return;
        }
        size_t skip = byte % 8; /* Bytes of the first word before 'byte'. */
        uint64_t n = (skip + want + 7) / 8;
        if (n > WINDOW_WORDS) n = WINDOW_WORDS;
        if (first_word + n > MAX_WORDS) n = MAX_WORDS - first_word;
        roaring_bitmap_word_range_to_bitset(rb, (uint32_t)first_word, (uint32_t)n, words);
        size_t take = n * 8 - skip < want ? n * 8 - skip : want;
        /* Byte b of the words holds the values 8 * b to 8 * b + 7, the first
         * one in its least significant bit. */
        for (uint64_t k = 0; k < n; k++)
            if (words[k]) words[k] = reverseBitsInBytes(words[k]);
#if BYTE_ORDER == LITTLE_ENDIAN
        if (take >= 64) {
            memcpy(dst + done, (unsigned char *)words + skip, take);
        } else
#endif
        {
            /* A loop is faster than memcpy() for the few bytes of BITFIELD. */
            for (size_t b = 0; b < take; b++)
                dst[done + b] = (unsigned char)(words[(skip + b) / 8] >> (8 * ((skip + b) % 8)));
        }
        done += take;
    }
}

/* ----------------------------- Objects ----------------------------------- */

/* Creates a bitmap of 'len' zero bytes. */
robj *createBitmapRoaringObject(size_t len) {
    serverAssert(len <= BITMAP_ROARING_MAX_BYTES);
    return createObjectFromRoaring(roaring_bitmap_create(), len);
}

/* Returns a bitmap holding the bytes of the string 'o' (any encoding), or NULL
 * if the string is too long for a bitmap. */
robj *bitmapRoaringObjectFromString(robj *o) {
    serverAssert(o->type == OBJ_STRING);
    if (stringObjectLen(o) > BITMAP_ROARING_MAX_BYTES) return NULL;
    robj *decoded = getDecodedObject(o);
    sds s = objectGetVal(decoded);
    robj *r = createObjectFromRoaring(roaringFromBytes((unsigned char *)s, sdslen(s)), sdslen(s));
    decrRefCount(decoded);
    return r;
}

/* Returns a string holding the bytes of the bitmap. */
robj *bitmapRoaringToStringObject(const robj *o) {
    return createObject(OBJ_STRING, bitmapRoaringToSds(o));
}

robj *bitmapRoaringDupObject(const robj *o) {
    const bitmapRoaring *bm = getBitmap(o);
    return createObjectFromRoaring(roaring_bitmap_copy(bm->rb), bm->len);
}

void bitmapRoaringFreeObject(robj *o) {
    bitmapRoaring *bm = getBitmap(o);
    roaring_bitmap_free(bm->rb);
    zfree(bm);
}

/* Returns the bytes of the bitmap. */
sds bitmapRoaringToSds(const robj *o) {
    const bitmapRoaring *bm = getBitmap(o);
    sds s = sdsnewlen(SDS_NOINIT, bm->len);
    roaringToBytes(bm->rb, 0, bm->len, (unsigned char *)s);
    return s;
}

size_t bitmapRoaringLen(const robj *o) {
    return getBitmap(o)->len;
}

/* Bytes allocated for a container: its struct and its values. CRoaring's
 * *_size_in_bytes helpers give the serialized size, which leaves out the
 * struct and the capacity of array and run containers past their
 * cardinality. */
static size_t containerAllocSize(const container_t *c, uint8_t typecode) {
    size_t size = zmalloc_size((void *)c);
    switch (typecode) {
    case BITSET_CONTAINER_TYPE: {
        const bitset_container_t *bc = const_CAST_bitset(c);
        if (bc->words) size += zmalloc_size(bc->words);
        break;
    }
    case ARRAY_CONTAINER_TYPE: {
        const array_container_t *ac = const_CAST_array(c);
        if (ac->array) size += zmalloc_size(ac->array);
        break;
    }
    case RUN_CONTAINER_TYPE: {
        const run_container_t *rc = const_CAST_run(c);
        if (rc->runs) size += zmalloc_size(rc->runs);
        break;
    }
    case SHARED_CONTAINER_TYPE: {
        /* Only made by copy-on-write, which we never enable. */
        const shared_container_t *sc = const_CAST_shared(c);
        size += containerAllocSize(sc->container, sc->typecode);
        break;
    }
    default: serverPanic("Unknown Roaring container type %d", typecode);
    }
    return size;
}

/* Memory used by the bitmap. Every allocation is counted, so this is what
 * freeing the bitmap releases. A bitmap has at most 2^16 containers, so we
 * walk them all rather than sample. */
size_t bitmapRoaringAllocSize(const robj *o) {
    const bitmapRoaring *bm = getBitmap(o);
    const roaring_array_t *ra = &bm->rb->high_low_container;
    size_t size = zmalloc_size((void *)bm) + zmalloc_size(bm->rb);
    /* One block holds the container pointers, the keys and the typecodes. */
    if (ra->containers) size += zmalloc_size(ra->containers);
    for (int32_t i = 0; i < ra->size; i++) size += containerAllocSize(ra->containers[i], ra->typecodes[i]);
    return size;
}

/* Number of set bits. */
uint64_t bitmapRoaringCardinality(const robj *o) {
    return roaring_bitmap_get_cardinality(getBitmap(o)->rb);
}

/* Mixes the value of the bitmap into 'digest' (DEBUG DIGEST). The containers
 * of two bitmaps holding the same bits can differ, so we mix the bits of each
 * non-empty chunk of 2^16 values, read as a bitset, rather than the
 * containers. */
void bitmapRoaringDigest(unsigned char *digest, const robj *o) {
    const bitmapRoaring *bm = getBitmap(o);
    uint64_t len = bm->len;
    mixDigest(digest, &len, sizeof(len));
    const roaring_array_t *ra = &bm->rb->high_low_container;
    uint64_t words[CHUNK_BYTES / 8];
    for (int32_t i = 0; i < ra->size; i++) {
        uint32_t key = ra->keys[i];
        roaring_bitmap_word_range_to_bitset(bm->rb, key * (CHUNK_BYTES / 8), CHUNK_BYTES / 8, words);
        mixDigest(digest, &key, sizeof(key));
        mixDigest(digest, words, sizeof(words));
    }
}

/* Number of allocations to release, for lazy freeing. */
size_t bitmapRoaringFreeEffort(const robj *o) {
    /* Two allocations per container, plus the bitmap, the Roaring bitmap and
     * the array of containers. */
    return (size_t)getBitmap(o)->rb->high_low_container.size * 2 + 3;
}

/* ----------------------------- Fork child -------------------------------- */

/* Releases to the OS the pages of the bitmap, in a fork child that has saved
 * it and will not read it again, so that writes in the parent do not copy
 * them. 'size_hint' is the serialized size: as for the other types, we walk
 * the containers only when they average at least a page, as bitsets (8 KB)
 * do. */
void bitmapRoaringDismiss(robj *o, size_t size_hint) {
    const roaring_array_t *ra = &getBitmap(o)->rb->high_low_container;
    if (ra->size > 0 && size_hint / (size_t)ra->size >= server.page_size) {
        for (int32_t i = 0; i < ra->size; i++) {
            const container_t *c = ra->containers[i];
            switch (ra->typecodes[i]) {
            case BITSET_CONTAINER_TYPE: dismissMemory(const_CAST_bitset(c)->words, 0); break;
            case ARRAY_CONTAINER_TYPE: dismissMemory(const_CAST_array(c)->array, 0); break;
            case RUN_CONTAINER_TYPE: dismissMemory(const_CAST_run(c)->runs, 0); break;
            default: break; /* Shared containers may belong to other bitmaps. */
            }
        }
    }
    /* One block holds the container pointers, the keys and the typecodes. */
    dismissMemory(ra->containers, 0);
}

/* ----------------------------- Defrag ------------------------------------ */

/* Number of containers of the bitmap, for active defrag to decide whether to
 * defrag it right away or later, in steps. */
size_t bitmapRoaringContainerCount(const robj *o) {
    return (size_t)getBitmap(o)->rb->high_low_container.size;
}

/* Moves the allocations of the bitmap itself (but not of its containers)
 * with 'defragfn', which returns the new pointer, or NULL if the allocation
 * was not moved. */
void bitmapRoaringDefragHeader(robj *o, void *(*defragfn)(void *)) {
    bitmapRoaring *bm = getBitmap(o), *newbm;
    if ((newbm = defragfn(bm))) {
        bm = newbm;
        objectSetVal(o, bm);
    }
    roaring_bitmap_t *newrb;
    if ((newrb = defragfn(bm->rb))) bm->rb = newrb;
    roaring_array_t *ra = &bm->rb->high_low_container;
    container_t **newcontainers;
    if (ra->containers && (newcontainers = defragfn(ra->containers))) {
        /* The keys and the typecodes follow the pointers in the same block. */
        ra->containers = newcontainers;
        ra->keys = (uint16_t *)(ra->containers + ra->allocation_size);
        ra->typecodes = (uint8_t *)(ra->keys + ra->allocation_size);
    }
}

static void defragContainer(roaring_array_t *ra, int32_t i, void *(*defragfn)(void *)) {
    container_t *c = ra->containers[i], *newc;
    uint8_t typecode = ra->typecodes[i];
    /* Shared containers are only made by copy-on-write, which we never enable,
     * and other bitmaps may point to them. */
    if (typecode == SHARED_CONTAINER_TYPE) return;
    if ((newc = defragfn(c))) {
        c = newc;
        ra->containers[i] = c;
    }
    switch (typecode) {
    case BITSET_CONTAINER_TYPE: {
        bitset_container_t *bc = CAST_bitset(c);
        uint64_t *newwords;
        if (bc->words && (newwords = defragfn(bc->words))) {
            /* CRoaring allocates the words aligned to a cache line. jemalloc
             * puts blocks of this size (8 KB) on a page, but the allocator of
             * DEBUG_FORCE_DEFRAG builds without jemalloc (libc malloc) does
             * not align them: copy them to an aligned block. */
            if ((uintptr_t)newwords & (CACHE_LINE_SIZE - 1)) {
                uint64_t *aligned = zmalloc_cache_aligned(BITSET_CONTAINER_SIZE_IN_WORDS * sizeof(uint64_t));
                memcpy(aligned, newwords, BITSET_CONTAINER_SIZE_IN_WORDS * sizeof(uint64_t));
                zfree(newwords);
                newwords = aligned;
            }
            bc->words = newwords;
        }
        break;
    }
    case ARRAY_CONTAINER_TYPE: {
        array_container_t *ac = CAST_array(c);
        uint16_t *newarray;
        if (ac->array && (newarray = defragfn(ac->array))) ac->array = newarray;
        break;
    }
    case RUN_CONTAINER_TYPE: {
        run_container_t *rc = CAST_run(c);
        rle16_t *newruns;
        if (rc->runs && (newruns = defragfn(rc->runs))) rc->runs = newruns;
        break;
    }
    default: serverPanic("Unknown Roaring container type %d", typecode);
    }
}

/* Moves the allocations of up to 'count' containers, starting with the
 * container at index 'cursor', with 'defragfn'. Returns the cursor to pass to
 * the next call, or 0 once every container has been visited. Containers can
 * come and go between calls: a cursor past the end just ends the scan. */
unsigned long bitmapRoaringDefragContainers(robj *o, unsigned long cursor, size_t count, void *(*defragfn)(void *)) {
    roaring_array_t *ra = &getBitmap(o)->rb->high_low_container;
    unsigned long end = cursor + count;
    if (end > (unsigned long)ra->size) end = (unsigned long)ra->size;
    for (unsigned long i = cursor; i < end; i++) {
        defragContainer(ra, (int32_t)i, defragfn);
        server.stat_active_defrag_scanned++;
    }
    return end < (unsigned long)ra->size ? end : 0;
}

/* ---------------------------- Bit access --------------------------------- */

/* Makes the bitmap at least 'len' bytes long, padding with zero bytes. */
void bitmapRoaringGrow(robj *o, size_t len) {
    bitmapRoaring *bm = getBitmap(o);
    serverAssert(len <= BITMAP_ROARING_MAX_BYTES);
    if (len > bm->len) bm->len = len;
}

int bitmapRoaringGetBit(const robj *o, uint64_t offset) {
    const bitmapRoaring *bm = getBitmap(o);
    if (offset > UINT32_MAX) return 0;
    return roaring_bitmap_contains(bm->rb, (uint32_t)offset);
}

/* Sets or clears a bit within the bitmap. Returns its previous value. */
int bitmapRoaringSetBit(robj *o, uint64_t offset, int on) {
    bitmapRoaring *bm = getBitmap(o);
    serverAssert(offset >> 3 < bm->len);
    int old = on ? !roaring_bitmap_add_checked(bm->rb, (uint32_t)offset)
                 : roaring_bitmap_remove_checked(bm->rb, (uint32_t)offset);
    return old;
}

/* Number of set bits from offset 'first' to 'last', inclusive. */
uint64_t bitmapRoaringCount(const robj *o, uint64_t first, uint64_t last) {
    const bitmapRoaring *bm = getBitmap(o);
    if (first > last || first > UINT32_MAX) return 0;
    if (first == 0 && bm->len && last >= (uint64_t)bm->len * 8 - 1) return roaring_bitmap_get_cardinality(bm->rb);
    if (last > UINT32_MAX) last = UINT32_MAX;
    return roaring_bitmap_range_cardinality(bm->rb, first, last + 1);
}

/* Offset of the first bit set to 'bit' from 'first' to 'last' (inclusive), or
 * -1 if there is none. */
long long bitmapRoaringFirst(const robj *o, int bit, uint64_t first, uint64_t last) {
    const bitmapRoaring *bm = getBitmap(o);
    if (first > last) return -1;
    if (bit) {
        if (first > UINT32_MAX) return -1;
        roaring_uint32_iterator_t it;
        roaring_iterator_init(bm->rb, &it);
        if (!roaring_uint32_iterator_move_equalorlarger(&it, (uint32_t)first)) return -1;
        return it.current_value <= last ? (long long)it.current_value : -1;
    }
    if (first > UINT32_MAX || !roaring_bitmap_contains(bm->rb, (uint32_t)first)) return (long long)first;
    /* Most runs of set bits are short: we read the words that follow
     * 'first', then for a long run we grow a window known to be set, and
     * finally bisect. */
    uint64_t end = (last > UINT32_MAX ? UINT32_MAX : last) + 1; /* Search up to 'end' (excluded). */
    uint64_t next = first;                                      /* The bits before 'next' are set. */
    uint64_t words[16];
    for (uint64_t n = 1; n <= 16 && next < end; n *= 16) {
        uint64_t w = next / 64;
        if (w + n > MAX_WORDS) n = MAX_WORDS - w;
        roaring_bitmap_word_range_to_bitset(bm->rb, (uint32_t)w, (uint32_t)n, words);
        words[0] |= ((uint64_t)1 << (next % 64)) - 1; /* The bits before 'next'. */
        for (uint64_t k = 0; k < n; k++) {
            if (~words[k]) {
                uint64_t pos = (w + k) * 64 + (uint64_t)__builtin_ctzll(~words[k]);
                return pos <= last ? (long long)pos : -1;
            }
        }
        next = (w + n) * 64;
    }
    uint64_t step = 1024;
    while (next < end) {
        uint64_t stop = next + step < end ? next + step : end;
        if (!roaring_bitmap_contains_range(bm->rb, next, stop)) {
            /* A clear bit is in [next, stop). */
            while (stop - next > 1) {
                uint64_t mid = next + (stop - next) / 2;
                if (roaring_bitmap_contains_range(bm->rb, next, mid))
                    next = mid;
                else
                    stop = mid;
            }
            return (long long)next;
        }
        next = stop;
        step *= 2;
    }
    return next <= last ? (long long)next : -1;
}

/* Reads 'count' bytes of the bitmap from byte 'start'. Bytes past the end of
 * the bitmap read as zero. */
void bitmapRoaringReadBytes(const robj *o, size_t start, size_t count, unsigned char *dst) {
    roaringToBytes(getBitmap(o)->rb, start, count, dst);
}

/* Overwrites the 'count' bytes, at most MAX_WRITE_BYTES, of the bitmap from
 * byte 'start', which must be within the bitmap. We clear their bits and add
 * the new ones. */
void bitmapRoaringWriteBytes(robj *o, size_t start, size_t count, const unsigned char *src) {
    bitmapRoaring *bm = getBitmap(o);
    serverAssert(start + count <= bm->len && count <= MAX_WRITE_BYTES);
    if (count == 0) return;
    uint32_t values[MAX_WRITE_BYTES * 8];
    size_t n = 0;
    uint64_t first = (uint64_t)start * 8;
    roaring_bitmap_remove_range(bm->rb, first, first + (uint64_t)count * 8);
    for (size_t i = 0; i < count; i++) {
        unsigned int v = reverseBits(src[i]);
        while (v) {
            values[n++] = (uint32_t)(first + i * 8 + __builtin_ctz(v));
            v &= v - 1;
        }
    }
    roaring_bitmap_add_many(bm->rb, n, values);
}

/* ------------------------ Portable serialization -------------------------- */

static sds serializeRoaring(const roaring_bitmap_t *rb) {
    size_t size = roaring_bitmap_portable_size_in_bytes(rb);
    sds payload = sdsnewlen(SDS_NOINIT, size);
    size_t written = roaring_bitmap_portable_serialize(rb, payload);
    serverAssert(written == size);
    return payload;
}

/* Returns the Roaring bitmap in 'payload', in the portable serialization
 * format, or NULL if the payload is not exactly one valid bitmap. The payload
 * may come from a client or a corrupted file: the safe deserialization does
 * not read past its end, and validation checks the containers it builds. */
static roaring_bitmap_t *deserializeRoaring(const char *payload, size_t size) {
    if (size == 0 || roaring_bitmap_portable_deserialize_size(payload, size) != size) return NULL;
    roaring_bitmap_t *rb = roaring_bitmap_portable_deserialize_safe(payload, size);
    if (rb == NULL) return NULL;
    if (!roaring_bitmap_internal_validate(rb, NULL)) {
        roaring_bitmap_free(rb);
        return NULL;
    }
    compactRunContainers(rb);
    roaring_bitmap_shrink_to_fit(rb);
    return rb;
}

/* Returns the bitmap in the portable serialization format, for RDB files. */
sds bitmapRoaringSerialize(const robj *o) {
    return serializeRoaring(getBitmap(o)->rb);
}

/* Returns the bitmap of 'len' bytes whose bits are in 'payload', as written by
 * bitmapRoaringSerialize(), or NULL if the payload is invalid or has bits past
 * the length. */
robj *bitmapRoaringDeserialize(const char *payload, size_t size, size_t len) {
    if (len > BITMAP_ROARING_MAX_BYTES) return NULL;
    roaring_bitmap_t *rb = deserializeRoaring(payload, size);
    if (rb == NULL) return NULL;
    if (!roaring_bitmap_is_empty(rb) && roaring_bitmap_maximum(rb) >= (uint64_t)len * 8) {
        roaring_bitmap_free(rb);
        return NULL;
    }
    return createObjectFromRoaring(rb, len);
}

/* Returns the bits of 'o', a bitmap or a string (any encoding), in the
 * portable serialization format of Roaring bitmaps, which other Roaring
 * libraries read. The length in bytes is not part of it. Returns NULL if a
 * string has bits past 2^32 - 1, which the format cannot hold. */
sds bitmapRoaringExport(robj *o) {
    if (o->type == OBJ_BITMAP) return serializeRoaring(getBitmap(o)->rb);
    serverAssert(o->type == OBJ_STRING);
    if (stringObjectLen(o) > BITMAP_ROARING_MAX_BYTES) return NULL;
    robj *decoded = getDecodedObject(o);
    sds s = objectGetVal(decoded);
    roaring_bitmap_t *rb = roaringFromBytes((unsigned char *)s, sdslen(s));
    decrRefCount(decoded);
    sds payload = serializeRoaring(rb);
    roaring_bitmap_free(rb);
    return payload;
}

/* Returns a bitmap holding the bits of 'payload', a Roaring bitmap in the
 * portable serialization format, or NULL if the payload is not exactly one
 * valid bitmap. The bitmap is just long enough to hold the largest value, so
 * an empty Roaring bitmap gives a bitmap of zero bytes. The containers are
 * kept as the payload has them, as for RESTORE, except that a run container
 * larger than a bitset is converted: AOF rewrite and slot migration, which
 * send BITIMPORT, then rebuild the same containers. */
robj *bitmapRoaringImport(const char *payload, size_t size) {
    roaring_bitmap_t *rb = deserializeRoaring(payload, size);
    if (rb == NULL) return NULL;
    size_t len = roaring_bitmap_is_empty(rb) ? 0 : (size_t)(roaring_bitmap_maximum(rb) / 8) + 1;
    return createObjectFromRoaring(rb, len);
}

/* ------------------------------- BITOP ----------------------------------- */

static roaring_bitmap_t *orOrXor(int op, const roaring_bitmap_t *a, const roaring_bitmap_t *b) {
    return op == BITOP_OR ? roaring_bitmap_or(a, b) : roaring_bitmap_xor(a, b);
}

/* OR or XOR of 'n' bitmaps. We do not use roaring_bitmap_or_many(): it turns
 * sparse containers into bitsets until the end, which is slow with many
 * containers. When the result likely keeps sparse (array) containers, we
 * combine pairs into new bitmaps, like a tree, which keeps the arrays small.
 * Otherwise, we combine the inputs one after the other in place. */
static roaring_bitmap_t *unionOrXor(int op, const roaring_bitmap_t **inputs, unsigned long n) {
    if (n == 1) return roaring_bitmap_copy(inputs[0]);
    uint64_t total = 0;
    int32_t containers = 1;
    for (unsigned long j = 0; j < n; j++) {
        total += roaring_bitmap_get_cardinality(inputs[j]);
        if (inputs[j]->high_low_container.size > containers) containers = inputs[j]->high_low_container.size;
    }
    if (n == 2 || total / (uint64_t)containers > ARRAY_MAX_CARD) {
        roaring_bitmap_t *res = orOrXor(op, inputs[0], inputs[1]);
        for (unsigned long j = 2; j < n; j++) {
            if (op == BITOP_OR)
                roaring_bitmap_or_inplace(res, inputs[j]);
            else
                roaring_bitmap_xor_inplace(res, inputs[j]);
        }
        return res;
    }
    roaring_bitmap_t **level = zmalloc(sizeof(*level) * ((n + 1) / 2));
    unsigned long count = 0;
    for (unsigned long j = 0; j < n; j += 2)
        level[count++] = j + 1 < n ? orOrXor(op, inputs[j], inputs[j + 1]) : roaring_bitmap_copy(inputs[j]);
    while (count > 1) {
        unsigned long next = 0;
        for (unsigned long j = 0; j < count; j += 2) {
            if (j + 1 < count) {
                roaring_bitmap_t *t = orOrXor(op, level[j], level[j + 1]);
                roaring_bitmap_free(level[j]);
                roaring_bitmap_free(level[j + 1]);
                level[next++] = t;
            } else {
                level[next++] = level[j];
            }
        }
        count = next;
    }
    roaring_bitmap_t *res = level[0];
    zfree(level);
    return res;
}

robj *bitmapRoaringBitop(int op, robj **objects, unsigned long numkeys, size_t maxlen) {
    serverAssert(maxlen <= BITMAP_ROARING_MAX_BYTES);
    const roaring_bitmap_t **inputs = zmalloc(sizeof(*inputs) * numkeys);
    roaring_bitmap_t **owned = zcalloc(sizeof(*owned) * numkeys);
    size_t *lens = zmalloc(sizeof(*lens) * numkeys);
    int any_empty = 0;
    for (unsigned long j = 0; j < numkeys; j++) {
        robj *o = objects[j];
        if (o == NULL) {
            owned[j] = roaring_bitmap_create();
            inputs[j] = owned[j];
            lens[j] = 0;
        } else if (o->type == OBJ_BITMAP) {
            inputs[j] = getBitmap(o)->rb;
            lens[j] = getBitmap(o)->len;
        } else {
            robj *decoded = getDecodedObject(o);
            sds s = objectGetVal(decoded);
            owned[j] = roaringFromBytes((unsigned char *)s, sdslen(s));
            inputs[j] = owned[j];
            lens[j] = sdslen(s);
            decrRefCount(decoded);
        }
        if (roaring_bitmap_is_empty(inputs[j])) any_empty = 1;
    }

    roaring_bitmap_t *res;
    switch (op) {
    case BITOP_AND:
        if (any_empty) {
            res = roaring_bitmap_create();
        } else if (numkeys == 1) {
            res = roaring_bitmap_copy(inputs[0]);
        } else {
            res = roaring_bitmap_and(inputs[0], inputs[1]);
            for (unsigned long j = 2; j < numkeys && !roaring_bitmap_is_empty(res); j++)
                roaring_bitmap_and_inplace(res, inputs[j]);
        }
        break;
    case BITOP_OR:
    case BITOP_XOR: res = unionOrXor(op, inputs, numkeys); break;
    case BITOP_NOT: res = roaring_bitmap_flip(inputs[0], 0, (uint64_t)lens[0] * 8); break;
    default: serverPanic("Unknown BITOP operation");
    }

    for (unsigned long j = 0; j < numkeys; j++)
        if (owned[j]) roaring_bitmap_free(owned[j]);
    zfree(owned);
    zfree(inputs);
    zfree(lens);
    return createObjectFromRoaring(res, maxlen);
}
