/*
 * nikon-z63-engine1524-sad.h -- P5.1: bit-exact vectorised 32x32 luma SAD
 * and safe early-termination for the engine1524 MVD block search.
 *
 * Origin: the scalar engine1524_luma_sad() / engine1524_mvd_process() body in
 * hw/arm/nikon-z63-z9lab.c (a generated file; see z63-tools/import_z9lab.py,
 * which concatenates ../zr-qemu/qemu/nikon-z9-lab.c).  This header only
 * re-implements the SAD arithmetic and the per-block search; every variant
 * must return exactly the same integer as the original scalar loop for the
 * same (x, y, dx, dy, width, height, stride) window, and the early-exit
 * search must yield the identical (best_dx, best_dy, best_sad) and the
 * identical output record bytes.
 *
 * Because the scalar sum of |a-b| over 8-bit samples is a small exact integer
 * (<= 32*32*255 = 261120), PSADBW-based vector sums are bit-identical to the
 * scalar loop with no rounding; the only semantics we must preserve are the
 * out-of-window rejection (UINT32_MAX) and the strict `<` tie-breaking in the
 * search (initial (0,0), then dy=-4..4, dx=-4..4, skip (0,0)).
 *
 * License: GPL-2.0-or-later (same as the QEMU-derived file it augments).
 */
#ifndef NIKON_Z63_ENGINE1524_SAD_H
#define NIKON_Z63_ENGINE1524_SAD_H

#include <stdint.h>
#include <stddef.h>

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#define Z63_SAD_X86 1
#else
#define Z63_SAD_X86 0
#endif

/* Portable little-endian 16-bit store, identical to QEMU stw_le_p(). */
static inline void z63_sad_store_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

/* Original out-of-window predicate, preserved verbatim in intent:
 * reject if a 32x32 block at (x+dx, y+dy) would leave [0,width) / [0,height). */
static inline int z63_sad_in_window(unsigned x, unsigned y, int dx, int dy,
                                    unsigned width, unsigned height)
{
    if ((int)x + dx < 0 || (int)y + dy < 0) {
        return 0;
    }
    if ((int)x + dx + 32 > (int)width || (int)y + dy + 32 > (int)height) {
        return 0;
    }
    return 1;
}

/* ---- scalar reference: byte-for-byte the original inner loop ---- */
static uint32_t z63_sad32_scalar(const uint8_t *current,
                                 const uint8_t *previous,
                                 size_t cur_base, size_t prev_base,
                                 unsigned stride)
{
    uint32_t sad = 0;
    for (unsigned py = 0; py < 32; py++) {
        size_t c = cur_base + (size_t)py * stride;
        size_t p = prev_base + (size_t)py * stride;
        for (unsigned px = 0; px < 32; px++) {
            int d = (int)current[c + px] - (int)previous[p + px];
            sad += (uint32_t)(d < 0 ? -d : d);
        }
    }
    return sad;
}

#if Z63_SAD_X86
/* ---- SSE2: two PSADBW per 32-byte row, accumulate 64-bit partial sums ---- */
__attribute__((target("sse2")))
static uint32_t z63_sad32_sse2(const uint8_t *current, const uint8_t *previous,
                               size_t cur_base, size_t prev_base, unsigned stride)
{
    __m128i acc = _mm_setzero_si128();
    for (unsigned py = 0; py < 32; py++) {
        const uint8_t *c = current + cur_base + (size_t)py * stride;
        const uint8_t *p = previous + prev_base + (size_t)py * stride;
        __m128i c0 = _mm_loadu_si128((const __m128i *)(const void *)c);
        __m128i p0 = _mm_loadu_si128((const __m128i *)(const void *)p);
        __m128i c1 = _mm_loadu_si128((const __m128i *)(const void *)(c + 16));
        __m128i p1 = _mm_loadu_si128((const __m128i *)(const void *)(p + 16));
        acc = _mm_add_epi64(acc, _mm_sad_epu8(c0, p0));
        acc = _mm_add_epi64(acc, _mm_sad_epu8(c1, p1));
    }
    acc = _mm_add_epi64(acc, _mm_srli_si128(acc, 8));
    return (uint32_t)(uint64_t)_mm_cvtsi128_si64(acc);
}

/* ---- AVX2: one PSADBW per 32-byte row ---- */
__attribute__((target("avx2")))
static uint32_t z63_sad32_avx2(const uint8_t *current, const uint8_t *previous,
                               size_t cur_base, size_t prev_base, unsigned stride)
{
    __m256i acc = _mm256_setzero_si256();
    for (unsigned py = 0; py < 32; py++) {
        const uint8_t *c = current + cur_base + (size_t)py * stride;
        const uint8_t *p = previous + prev_base + (size_t)py * stride;
        __m256i c0 = _mm256_loadu_si256((const __m256i *)(const void *)c);
        __m256i p0 = _mm256_loadu_si256((const __m256i *)(const void *)p);
        acc = _mm256_add_epi64(acc, _mm256_sad_epu8(c0, p0));
    }
    {
        __m128i lo = _mm256_castsi256_si128(acc);
        __m128i hi = _mm256_extracti128_si256(acc, 1);
        __m128i s = _mm_add_epi64(lo, hi);
        s = _mm_add_epi64(s, _mm_srli_si128(s, 8));
        return (uint32_t)(uint64_t)_mm_cvtsi128_si64(s);
    }
}
#endif /* Z63_SAD_X86 */

enum { Z63_SAD_IMPL_SCALAR = 0, Z63_SAD_IMPL_SSE2 = 1, Z63_SAD_IMPL_AVX2 = 2 };

static inline int z63_sad_impl(void)
{
#if Z63_SAD_X86
    static int cached = -1;
    if (cached < 0) {
        __builtin_cpu_init();
        cached = __builtin_cpu_supports("avx2") ? Z63_SAD_IMPL_AVX2
                                                : Z63_SAD_IMPL_SSE2;
    }
    return cached;
#else
    return Z63_SAD_IMPL_SCALAR;
#endif
}

/* Drop-in replacement for the original scalar engine1524_luma_sad(). */
static uint32_t engine1524_luma_sad(const uint8_t *current,
                                    const uint8_t *previous,
                                    unsigned x, unsigned y,
                                    int dx, int dy, unsigned width,
                                    unsigned height, unsigned stride)
{
    size_t cur_base, prev_base;

    if (!z63_sad_in_window(x, y, dx, dy, width, height)) {
        return UINT32_MAX;
    }
    cur_base = (size_t)y * stride + x;
    prev_base = (size_t)((int)y + dy) * stride + (size_t)((int)x + dx);
    switch (z63_sad_impl()) {
#if Z63_SAD_X86
    case Z63_SAD_IMPL_AVX2:
        return z63_sad32_avx2(current, previous, cur_base, prev_base, stride);
    case Z63_SAD_IMPL_SSE2:
        return z63_sad32_sse2(current, previous, cur_base, prev_base, stride);
#endif
    default:
        return z63_sad32_scalar(current, previous, cur_base, prev_base, stride);
    }
}

/* ---- one 32-byte row SAD, per implementation (used by the limit path) ---- */
static inline uint32_t z63_rowsad_scalar(const uint8_t *c, const uint8_t *p)
{
    uint32_t s = 0;
    for (unsigned px = 0; px < 32; px++) {
        int d = (int)c[px] - (int)p[px];
        s += (uint32_t)(d < 0 ? -d : d);
    }
    return s;
}

#if Z63_SAD_X86
__attribute__((target("sse2")))
static inline uint32_t z63_rowsad_sse2(const uint8_t *c, const uint8_t *p)
{
    __m128i c0 = _mm_loadu_si128((const __m128i *)(const void *)c);
    __m128i p0 = _mm_loadu_si128((const __m128i *)(const void *)p);
    __m128i c1 = _mm_loadu_si128((const __m128i *)(const void *)(c + 16));
    __m128i p1 = _mm_loadu_si128((const __m128i *)(const void *)(p + 16));
    __m128i a = _mm_add_epi64(_mm_sad_epu8(c0, p0), _mm_sad_epu8(c1, p1));
    a = _mm_add_epi64(a, _mm_srli_si128(a, 8));
    return (uint32_t)(uint64_t)_mm_cvtsi128_si64(a);
}

__attribute__((target("avx2")))
static inline uint32_t z63_rowsad_avx2(const uint8_t *c, const uint8_t *p)
{
    __m256i c0 = _mm256_loadu_si256((const __m256i *)(const void *)c);
    __m256i p0 = _mm256_loadu_si256((const __m256i *)(const void *)p);
    __m256i a = _mm256_sad_epu8(c0, p0);
    __m128i lo = _mm256_castsi256_si128(a);
    __m128i hi = _mm256_extracti128_si256(a, 1);
    __m128i s = _mm_add_epi64(lo, hi);
    s = _mm_add_epi64(s, _mm_srli_si128(s, 8));
    return (uint32_t)(uint64_t)_mm_cvtsi128_si64(s);
}
#endif /* Z63_SAD_X86 */

static inline uint32_t z63_rowsad_dispatch(const uint8_t *c, const uint8_t *p)
{
#if Z63_SAD_X86
    int impl = z63_sad_impl();
    if (impl == Z63_SAD_IMPL_AVX2) {
        return z63_rowsad_avx2(c, p);
    }
    if (impl == Z63_SAD_IMPL_SSE2) {
        return z63_rowsad_sse2(c, p);
    }
#endif
    return z63_rowsad_scalar(c, p);
}

/* True 32x32 SAD if it stays strictly below limit; otherwise an abort value
 * >= limit.  Callers only ever test `sad < best_sad`, so an abort value can
 * never be selected and the returned best (dx,dy,sad) is bit-identical to the
 * full computation.  When the true SAD is < limit no partial sum can reach
 * limit (partial sums are monotone non-decreasing), so it is never aborted. */
static uint32_t engine1524_luma_sad_limit(const uint8_t *current,
                                          const uint8_t *previous,
                                          unsigned x, unsigned y,
                                          int dx, int dy, unsigned width,
                                          unsigned height, unsigned stride,
                                          uint32_t limit)
{
    size_t cur_base, prev_base;
    uint32_t sad = 0;

    if (!z63_sad_in_window(x, y, dx, dy, width, height)) {
        return UINT32_MAX;
    }
    cur_base = (size_t)y * stride + x;
    prev_base = (size_t)((int)y + dy) * stride + (size_t)((int)x + dx);
    for (unsigned py = 0; py < 32; py++) {
        const uint8_t *c = current + cur_base + (size_t)py * stride;
        const uint8_t *p = previous + prev_base + (size_t)py * stride;
        sad += z63_rowsad_dispatch(c, p);
        if (sad >= limit) {
            return sad;
        }
    }
    return sad;
}

typedef struct {
    uint32_t best_sad;
    int dx;
    int dy;
} Z63SadCell;

/* Exact reproduction of engine1524_mvd_process()'s per-block search. */
static Z63SadCell z63_sad_search_cell(const uint8_t *current,
                                      const uint8_t *previous,
                                      unsigned x, unsigned y,
                                      unsigned width, unsigned height,
                                      unsigned stride)
{
    Z63SadCell r;

    r.best_sad = engine1524_luma_sad(current, previous, x, y, 0, 0,
                                     width, height, stride);
    r.dx = 0;
    r.dy = 0;
    if (r.best_sad == 0) {
        return r;
    }
    for (int dy = -4; dy <= 4; dy++) {
        for (int dx = -4; dx <= 4; dx++) {
            uint32_t sad;
            if (!dx && !dy) {
                continue;
            }
            sad = engine1524_luma_sad_limit(current, previous, x, y, dx, dy,
                                            width, height, stride, r.best_sad);
            if (sad < r.best_sad) {
                r.best_sad = sad;
                r.dx = dx;
                r.dy = dy;
                if (r.best_sad == 0) {
                    return r;
                }
            }
        }
    }
    return r;
}

/* Reproduces the per-block body of engine1524_mvd_process().  records[] must
 * already hold the pre-read destination bytes; only the four 16-bit fields the
 * original wrote (offsets 0, 2, 6, 8 of each 16-byte cell) are overwritten. */
static void engine1524_mvd_grid_compute(const uint8_t *current,
                                        const uint8_t *previous,
                                        unsigned width, unsigned height,
                                        unsigned stride,
                                        unsigned columns, unsigned rows,
                                        uint8_t *records,
                                        unsigned *out_vectors,
                                        uint64_t *out_abs_error)
{
    unsigned vectors = 0;
    uint64_t absolute_error = 0;

    for (unsigned gy = 0; gy < rows; gy++) {
        for (unsigned gx = 0; gx < columns; gx++) {
            unsigned x = gx * 32, y = gy * 32;
            unsigned cell = gy * columns + gx;
            Z63SadCell r = z63_sad_search_cell(current, previous, x, y,
                                               width, height, stride);
            unsigned average_error = r.best_sad / 1024;
            uint16_t support_score;

            if (average_error > 255) {
                average_error = 255;
            }
            support_score = (uint16_t)(1025u + (1024u - average_error));
            z63_sad_store_le16(records + cell * 16, (uint16_t)(int16_t)r.dx);
            z63_sad_store_le16(records + cell * 16 + 2, (uint16_t)(int16_t)r.dy);
            z63_sad_store_le16(records + cell * 16 + 6, support_score);
            z63_sad_store_le16(records + cell * 16 + 8, (uint16_t)average_error);
            vectors += !!(r.dx || r.dy);
            absolute_error += average_error;
        }
    }
    *out_vectors = vectors;
    *out_abs_error = absolute_error;
}

#endif /* NIKON_Z63_ENGINE1524_SAD_H */
