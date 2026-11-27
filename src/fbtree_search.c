/* Feature B-Tree: SIMD search over the feature rows of an inner node.
 *
 * An inner node keeps 4 feature bytes per child (the bytes of each anchor at
 * the node's common prefix length, biased by FEATURE_BIAS, stored as 4 rows of
 * `stride` bytes). fbtFeatureSearch compares a target's 4 bytes against all
 * children at once and returns the range of children whose features equal the
 * target, between the last smaller and the first larger child; the caller
 * then compares full anchors only inside that range. Bodies exist for AVX2 and
 * SSE2 (x86), NEON (aarch64) and a scalar fallback; the stride is a compile
 * time constant inside each body (16, 32 or 64) so the loops are unrolled. The
 * *_test_wrapper functions let the unit tests run every body on any host. */

#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#include "serverassert.h"
#include "config.h"
#include "fbtree_internal.h"

#if HAVE_X86_SIMD
#include <immintrin.h>
#elif HAVE_ARM_NEON
#include <arm_neon.h>
#endif

/* Scalar implementation - always available for testing */
static void featureSearchSIMD_scalar(const char *features, int stride,
                                     int num_keys,
                                     const unsigned char target[FEATURE_SIZE],
                                     int *out_left,
                                     int *out_right) {
    int left = 0, right = num_keys;

    for (int i = 0; i < num_keys; i++) {
        int cmp = 0;
        for (int row = 0; row < FEATURE_SIZE && cmp == 0; row++) {
            signed char target_biased = (signed char)(target[row] ^ FEATURE_BIAS);
            cmp = target_biased - (signed char)features[row * stride + i];
        }
        if (cmp <= 0) {
            left = i;
            break;
        }
        left = i + 1;
    }

    right = left;
    for (int i = left; i < num_keys; i++) {
        int cmp = 0;
        for (int row = 0; row < FEATURE_SIZE && cmp == 0; row++) {
            signed char target_biased = (signed char)(target[row] ^ FEATURE_BIAS);
            cmp = target_biased - (signed char)features[row * stride + i];
        }
        if (cmp < 0) break;
        right = i + 1;
    }

    *out_left = left;
    *out_right = right;
}

/* SIMD feature search: finds range [out_left, out_right) of keys matching target.
 * Features are stored pre-biased (XOR'd with 0x80), so we only bias the target.
 * Bitmasks track candidates (ge_mask: target >= key, le_mask: target <= key). */
#define FS_INLINE static inline __attribute__((always_inline))
#define FS_ARGS const char *features, int num_keys, const unsigned char target[FEATURE_SIZE], int *out_left, int *out_right
#define FS_CALL features, num_keys, target, out_left, out_right

#if HAVE_X86_SIMD

/* The stride is a compile-time constant in every caller (the node class is
 * dispatched once in featureSearchSIMD), so the chunk loops unroll fully. */
ATTRIBUTE_TARGET_AVX2
FS_INLINE void featureSearchSIMD_avx2(const char *features, int stride,
                                   int num_keys,
                                   const unsigned char target[FEATURE_SIZE],
                                   int *out_left,
                                   int *out_right) {
    uint64_t valid_mask = (num_keys >= 64) ? ~0ULL : (1ULL << num_keys) - 1;
    uint64_t ge_mask = valid_mask;
    uint64_t le_mask = valid_mask;

    for (int row = 0; row < FEATURE_SIZE && (ge_mask || le_mask); row++) {
        /* Bias target to match pre-biased features */
        __m256i target_biased = _mm256_set1_epi8((char)(target[row] ^ FEATURE_BIAS));
        uint64_t gt_this = 0, lt_this = 0;

        /* Process one feature row (stride is 32 or 64) in 32-byte chunks.
         * Never reads past the row: stride is the row size of this node's class. */
        for (int chunk = 0; chunk < stride / 32; chunk++) {
            __m256i feat = _mm256_loadu_si256((const __m256i *)&features[row * stride + chunk * 32]);
            __m256i gt = _mm256_cmpgt_epi8(target_biased, feat);
            __m256i lt = _mm256_cmpgt_epi8(feat, target_biased);
            gt_this |= (uint64_t)(uint32_t)_mm256_movemask_epi8(gt) << (chunk * 32);
            lt_this |= (uint64_t)(uint32_t)_mm256_movemask_epi8(lt) << (chunk * 32);
        }

        /* Narrow candidate set: eliminate keys where comparison is decided */
        uint64_t undecided = ge_mask & le_mask;
        ge_mask &= ~(lt_this & undecided);
        le_mask &= ~(gt_this & undecided);
    }

    *out_left = le_mask ? __builtin_ctzll(le_mask) : num_keys;
    *out_right = (le_mask & ~ge_mask) ? __builtin_ctzll(le_mask & ~ge_mask) : num_keys;
}

ATTRIBUTE_TARGET_SSE2
FS_INLINE void featureSearchSIMD_sse2(const char *features, int stride,
                                   int num_keys,
                                   const unsigned char target[FEATURE_SIZE],
                                   int *out_left,
                                   int *out_right) {
    uint64_t valid_mask = (num_keys >= 64) ? ~0ULL : (1ULL << num_keys) - 1;
    uint64_t ge_mask = valid_mask;
    uint64_t le_mask = valid_mask;

    for (int row = 0; row < FEATURE_SIZE && (ge_mask || le_mask); row++) {
        /* Bias target to match pre-biased features */
        __m128i target_biased = _mm_set1_epi8((char)(target[row] ^ FEATURE_BIAS));
        uint64_t gt_this = 0, lt_this = 0;

        /* Process one feature row (stride is a multiple of 16) in 16-byte chunks */
        for (int chunk = 0; chunk < stride / 16; chunk++) {
            __m128i feat = _mm_loadu_si128((const __m128i *)&features[row * stride + chunk * 16]);
            __m128i gt = _mm_cmpgt_epi8(target_biased, feat);
            __m128i lt = _mm_cmplt_epi8(target_biased, feat);
            gt_this |= (uint64_t)(uint16_t)_mm_movemask_epi8(gt) << (chunk * 16);
            lt_this |= (uint64_t)(uint16_t)_mm_movemask_epi8(lt) << (chunk * 16);
        }

        uint64_t undecided = ge_mask & le_mask;
        ge_mask &= ~(lt_this & undecided);
        le_mask &= ~(gt_this & undecided);
    }

    *out_left = le_mask ? __builtin_ctzll(le_mask) : num_keys;
    *out_right = (le_mask & ~ge_mask) ? __builtin_ctzll(le_mask & ~ge_mask) : num_keys;
}

ATTRIBUTE_TARGET_AVX2
static void featureSearchSIMD_avx2_s64(FS_ARGS) { featureSearchSIMD_avx2(features, 64, num_keys, target, out_left, out_right); }
ATTRIBUTE_TARGET_AVX2
static void featureSearchSIMD_avx2_s32(FS_ARGS) { featureSearchSIMD_avx2(features, 32, num_keys, target, out_left, out_right); }
ATTRIBUTE_TARGET_SSE2
static void featureSearchSIMD_sse2_s64(FS_ARGS) { featureSearchSIMD_sse2(features, 64, num_keys, target, out_left, out_right); }
ATTRIBUTE_TARGET_SSE2
static void featureSearchSIMD_sse2_s32(FS_ARGS) { featureSearchSIMD_sse2(features, 32, num_keys, target, out_left, out_right); }
ATTRIBUTE_TARGET_SSE2
static void featureSearchSIMD_sse2_s16(FS_ARGS) { featureSearchSIMD_sse2(features, 16, num_keys, target, out_left, out_right); }

/* stride is the feature row size of the node class: 16, 32 or 64. */
void fbtFeatureSearch(const char *features, int stride,
                              int num_keys,
                              const unsigned char target[FEATURE_SIZE],
                              int *out_left,
                              int *out_right) {
    if (stride == 64) {
        if (__builtin_cpu_supports("avx2"))
            featureSearchSIMD_avx2_s64(FS_CALL);
        else
            featureSearchSIMD_sse2_s64(FS_CALL);
    } else if (stride == 32) {
        if (__builtin_cpu_supports("avx2"))
            featureSearchSIMD_avx2_s32(FS_CALL);
        else
            featureSearchSIMD_sse2_s32(FS_CALL);
    } else {
        featureSearchSIMD_sse2_s16(FS_CALL);
    }
}

#elif HAVE_ARM_NEON

/* Pack the 0x00/0xFF lanes of `n` (1, 2 or 4) NEON vectors into one bitmask,
 * one bit per lane (lane i of vector k is bit 16*k+i). Three rounds of
 * pairwise adds sum the per-lane bit values 1,2,4..128 of each 8-lane group
 * into one byte; no horizontal reductions. `n` is a constant after inlining. */
static inline __attribute__((always_inline)) uint64_t neonMask(const uint8x16_t *v, int n) {
    static const uint8x16_t bits = {1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128};
    uint8x16_t s;
    if (n == 4) {
        uint8x16_t s0 = vpaddq_u8(vandq_u8(v[0], bits), vandq_u8(v[1], bits));
        uint8x16_t s1 = vpaddq_u8(vandq_u8(v[2], bits), vandq_u8(v[3], bits));
        s = vpaddq_u8(s0, s1);
    } else if (n == 2) {
        s = vpaddq_u8(vandq_u8(v[0], bits), vandq_u8(v[1], bits));
        s = vpaddq_u8(s, s);
    } else {
        uint8x16_t t = vandq_u8(v[0], bits);
        s = vpaddq_u8(t, t);
        s = vpaddq_u8(s, s);
    }
    s = vpaddq_u8(s, s);
    return vgetq_lane_u64(vreinterpretq_u64_u8(s), 0);
}

static inline __attribute__((always_inline)) void featureSearchNeon(const char *features, const int stride,
                              int num_keys,
                              const unsigned char target[FEATURE_SIZE],
                              int *out_left,
                              int *out_right) {
    /* Index vector for validity mask generation */
    static const uint8x16_t neon_indices = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};

    /* ge[chunk] tracks positions where target >= feature (not yet proven less)
     * le[chunk] tracks positions where target <= feature (not yet proven greater)
     * Initialize both with validity mask (0xFF = valid, 0x00 = invalid) */
    uint8x16_t ge[4], le[4];
    const int nchunks = stride / 16; /* constant after inlining: the loops below unroll and ge/le stay in registers */
    int full_chunks = num_keys / 16;
    for (int chunk = nchunks; chunk < 4; chunk++)
        ge[chunk] = le[chunk] = vdupq_n_u8(0x00);
    for (int chunk = 0; chunk < nchunks && chunk < full_chunks; chunk++)
        ge[chunk] = le[chunk] = vdupq_n_u8(0xFF);
    for (int chunk = full_chunks; chunk < nchunks; chunk++) {
        int remaining = num_keys - chunk * 16;
        if (remaining <= 0)
            ge[chunk] = le[chunk] = vdupq_n_u8(0x00);
        else
            ge[chunk] = le[chunk] = vcltq_u8(neon_indices, vdupq_n_u8((uint8_t)remaining));
    }

    for (int row = 0; row < FEATURE_SIZE; row++) {
        int8x16_t target_biased = vdupq_n_s8((int8_t)(target[row] ^ FEATURE_BIAS));

        for (int chunk = 0; chunk < nchunks; chunk++) {
            int8x16_t feat = vld1q_s8((const int8_t *)&features[row * stride + chunk * 16]);
            uint8x16_t gt = vcgtq_s8(target_biased, feat); /* target > feature */
            uint8x16_t lt = vcltq_s8(target_biased, feat); /* target < feature */

            /* undecided = positions where both ge and le are still set */
            uint8x16_t undecided = vandq_u8(ge[chunk], le[chunk]);

            /* ge &= ~(lt & undecided): if target < feature and was undecided, target is not >= */
            ge[chunk] = vbicq_u8(ge[chunk], vandq_u8(lt, undecided));

            /* le &= ~(gt & undecided): if target > feature and was undecided, target is not <= */
            le[chunk] = vbicq_u8(le[chunk], vandq_u8(gt, undecided));
        }
    }

    /* Extract final bitmasks: le = target <= feature possible, lt_only = le and not ge */
    uint8x16_t lo[4];
    for (int chunk = 0; chunk < nchunks; chunk++)
        lo[chunk] = vbicq_u8(le[chunk], ge[chunk]);
    uint64_t le_mask = neonMask(le, nchunks);
    uint64_t lo_mask = neonMask(lo, nchunks);

    *out_left = le_mask ? __builtin_ctzll(le_mask) : num_keys;
    *out_right = lo_mask ? __builtin_ctzll(lo_mask) : num_keys;
}

static void featureSearchNeon64(FS_ARGS) { featureSearchNeon(features, 64, num_keys, target, out_left, out_right); }
static void featureSearchNeon32(FS_ARGS) { featureSearchNeon(features, 32, num_keys, target, out_left, out_right); }
static void featureSearchNeon16(FS_ARGS) { featureSearchNeon(features, 16, num_keys, target, out_left, out_right); }

/* stride is the feature row size of the node class: 16, 32 or 64. */
void fbtFeatureSearch(const char *features, int stride,
                              int num_keys,
                              const unsigned char target[FEATURE_SIZE],
                              int *out_left,
                              int *out_right) {
    if (stride == 64)
        featureSearchNeon64(FS_CALL);
    else if (stride == 32)
        featureSearchNeon32(FS_CALL);
    else
        featureSearchNeon16(FS_CALL);
}

#else

void fbtFeatureSearch(const char *features, int stride,
                              int num_keys,
                              const unsigned char target[FEATURE_SIZE],
                              int *out_left,
                              int *out_right) {
    featureSearchSIMD_scalar(features, stride, num_keys, target, out_left, out_right);
}
#endif /* HAVE_X86_SIMD */

/* Test wrappers to expose static functions for unit testing */
void featureSearchSIMD_test_wrapper(char features[FEATURE_SIZE][FEATURE_ROW_SIZE],
                                    int num_keys,
                                    const unsigned char target[FEATURE_SIZE],
                                    int *out_left,
                                    int *out_right) {
    fbtFeatureSearch(&features[0][0], FEATURE_ROW_SIZE, num_keys, target, out_left, out_right);
}

#if HAVE_X86_SIMD
void featureSearchSIMD_avx2_test_wrapper(char features[FEATURE_SIZE][FEATURE_ROW_SIZE],
                                         int num_keys,
                                         const unsigned char target[FEATURE_SIZE],
                                         int *out_left,
                                         int *out_right) {
    featureSearchSIMD_avx2_s64(&features[0][0], num_keys, target, out_left, out_right);
}

void featureSearchSIMD_sse2_test_wrapper(char features[FEATURE_SIZE][FEATURE_ROW_SIZE],
                                         int num_keys,
                                         const unsigned char target[FEATURE_SIZE],
                                         int *out_left,
                                         int *out_right) {
    featureSearchSIMD_sse2_s64(&features[0][0], num_keys, target, out_left, out_right);
}
#endif

/* Same as the wrappers above but for a node class: rows of `stride` bytes (16, 32 or 64).
 * Runs the dispatching search (use_scalar == 0) or the scalar reference (use_scalar != 0). */
void featureSearchSIMD_stride_test_wrapper(const char *features, int stride, int use_scalar,
                                           int num_keys,
                                           const unsigned char target[FEATURE_SIZE],
                                           int *out_left,
                                           int *out_right) {
    if (use_scalar)
        featureSearchSIMD_scalar(features, stride, num_keys, target, out_left, out_right);
    else
        fbtFeatureSearch(features, stride, num_keys, target, out_left, out_right);
}

void featureSearchSIMD_scalar_test_wrapper(char features[FEATURE_SIZE][FEATURE_ROW_SIZE],
                                           int num_keys,
                                           const unsigned char target[FEATURE_SIZE],
                                           int *out_left,
                                           int *out_right) {
    featureSearchSIMD_scalar(&features[0][0], FEATURE_ROW_SIZE, num_keys, target, out_left, out_right);
}

