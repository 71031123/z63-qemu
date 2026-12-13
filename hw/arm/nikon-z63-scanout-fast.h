/* Host-only exact scanout kernels. SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef NIKON_Z63_SCANOUT_FAST_H
#define NIKON_Z63_SCANOUT_FAST_H
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
static inline int z63_fast_clip(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }
static inline unsigned z63_fast_div255(unsigned t)
{
    /* t = a*v + (255-a)*b + 127 <= 65152; exact below 65535. */
    return (t + 1 + (t >> 8)) >> 8;
}
static void z63_yuva_scalar(const uint8_t *c, const uint8_t *a,
                            uint32_t *d, unsigned n, const int *m)
{
    for (unsigned x = 0; x < n; x++) {
        unsigned ax = a[x];
        if (ax == 0) {
            d[x] &= 0x00ffffffu;
            continue;
        }
        const uint8_t *p = c + (x & ~1u) * 2;
        int y = p[x & 1], u = p[2] - 128, v = p[3] - 128;
        unsigned v0 = z63_fast_clip((m[0]*y + m[1]*u + m[2]*v + 32) >> 6);
        unsigned v1 = z63_fast_clip((m[3]*y + m[4]*u + m[5]*v + 32) >> 6);
        unsigned v2 = z63_fast_clip((m[6]*y + m[7]*u + m[8]*v + 32) >> 6);
        if (ax == 255) {
            d[x] = (v0 << 16) | (v1 << 8) | v2;
            continue;
        }
        uint32_t below = d[x];
        unsigned ia = 255 - ax;
        unsigned or_ = z63_fast_div255(v0 * ax + ((below >> 16) & 255u) * ia + 127);
        unsigned og  = z63_fast_div255(v1 * ax + ((below >> 8) & 255u) * ia + 127);
        unsigned ob  = z63_fast_div255(v2 * ax + (below & 255u) * ia + 127);
        d[x] = (or_ << 16) | (og << 8) | ob;
    }
}
#if (defined(__i386__) || defined(__x86_64__)) && defined(__GNUC__)
#include <immintrin.h>
__attribute__((target("sse2")))
static void z63_yuva_sse2(const uint8_t *c, const uint8_t *a,
                          uint32_t *d, unsigned n, const int *m)
{
    unsigned x = 0;
    const __m128i zero = _mm_setzero_si128(), mask = _mm_set1_epi32(255);
    const __m128i c32 = _mm_set1_epi32(32), c127 = _mm_set1_epi32(127), c1 = _mm_set1_epi32(1);
    const __m128i c_rgb_mask = _mm_set1_epi32(0x00ffffff);
    const __m128i k_yu0 = _mm_set1_epi32((uint16_t)m[0] | ((uint32_t)(uint16_t)m[1] << 16));
    const __m128i k_yu1 = _mm_set1_epi32((uint16_t)m[3] | ((uint32_t)(uint16_t)m[4] << 16));
    const __m128i k_yu2 = _mm_set1_epi32((uint16_t)m[6] | ((uint32_t)(uint16_t)m[7] << 16));
    const __m128i k_v0  = _mm_set1_epi32((uint16_t)m[2]);
    const __m128i k_v1  = _mm_set1_epi32((uint16_t)m[5]);
    const __m128i k_v2  = _mm_set1_epi32((uint16_t)m[8]);
    for (; x + 4 <= n; x += 4) {
        uint32_t ab;
        memcpy(&ab, a + x, 4);
        if (ab == 0) {
            __m128i below = _mm_loadu_si128((const __m128i *)(d + x));
            if (_mm_movemask_epi8(_mm_cmpeq_epi32(_mm_andnot_si128(c_rgb_mask, below), zero)) != 0xffff) {
                _mm_storeu_si128((__m128i *)(d + x), _mm_and_si128(below, c_rgb_mask));
            }
            continue;
        }
        const uint8_t *p = c + x * 2;
        __m128i yu = _mm_setr_epi16(p[0],p[2]-128,p[1],p[2]-128,p[4],p[6]-128,p[5],p[6]-128);
        __m128i vz = _mm_setr_epi16(p[3]-128,0,p[3]-128,0,p[7]-128,0,p[7]-128,0);
        __m128i vr = _mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(_mm_madd_epi16(yu, k_yu0), _mm_madd_epi16(vz, k_v0)), c32), 6);
        __m128i vg = _mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(_mm_madd_epi16(yu, k_yu1), _mm_madd_epi16(vz, k_v1)), c32), 6);
        __m128i vb = _mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(_mm_madd_epi16(yu, k_yu2), _mm_madd_epi16(vz, k_v2)), c32), 6);
        vr = _mm_unpacklo_epi16(_mm_unpacklo_epi8(_mm_packus_epi16(_mm_packs_epi32(vr, zero), zero), zero), zero);
        vg = _mm_unpacklo_epi16(_mm_unpacklo_epi8(_mm_packus_epi16(_mm_packs_epi32(vg, zero), zero), zero), zero);
        vb = _mm_unpacklo_epi16(_mm_unpacklo_epi8(_mm_packus_epi16(_mm_packs_epi32(vb, zero), zero), zero), zero);
        if (ab == 0xffffffffu) {
            __m128i out = _mm_or_si128(_mm_slli_epi32(vr, 16), _mm_or_si128(_mm_slli_epi32(vg, 8), vb));
            _mm_storeu_si128((__m128i *)(d + x), out);
            continue;
        }
        __m128i av = _mm_unpacklo_epi16(_mm_unpacklo_epi8(_mm_cvtsi32_si128(ab), zero), zero);
        __m128i ap = _mm_or_si128(av, _mm_slli_epi32(_mm_sub_epi32(mask, av), 16));
        __m128i below = _mm_loadu_si128((const __m128i *)(d + x));
        __m128i br = _mm_and_si128(_mm_srli_epi32(below, 16), mask);
        __m128i bg = _mm_and_si128(_mm_srli_epi32(below, 8), mask);
        __m128i bb = _mm_and_si128(below, mask);
        __m128i tr = _mm_add_epi32(_mm_madd_epi16(_mm_or_si128(vr, _mm_slli_epi32(br, 16)), ap), c127);
        __m128i tg = _mm_add_epi32(_mm_madd_epi16(_mm_or_si128(vg, _mm_slli_epi32(bg, 16)), ap), c127);
        __m128i tb = _mm_add_epi32(_mm_madd_epi16(_mm_or_si128(vb, _mm_slli_epi32(bb, 16)), ap), c127);
        tr = _mm_srli_epi32(_mm_add_epi32(_mm_add_epi32(tr, c1), _mm_srli_epi32(tr, 8)), 8);
        tg = _mm_srli_epi32(_mm_add_epi32(_mm_add_epi32(tg, c1), _mm_srli_epi32(tg, 8)), 8);
        tb = _mm_srli_epi32(_mm_add_epi32(_mm_add_epi32(tb, c1), _mm_srli_epi32(tb, 8)), 8);
        __m128i out = _mm_or_si128(_mm_slli_epi32(tr, 16), _mm_or_si128(_mm_slli_epi32(tg, 8), tb));
        _mm_storeu_si128((__m128i *)(d + x), out);
    }
    if (x < n) {
        z63_yuva_scalar(c + x * 2, a + x, d + x, n - x, m);
    }
}
__attribute__((target("avx2")))
static void z63_yuva_avx2(const uint8_t *c, const uint8_t *a,
                          uint32_t *d, unsigned n, const int *m)
{
    unsigned x = 0;
    const __m256i zero = _mm256_setzero_si256();
    const __m128i zero128 = _mm_setzero_si128();
    const __m256i mask = _mm256_set1_epi32(255);
    const __m256i c_rgb_mask = _mm256_set1_epi32(0x00ffffff);
    const __m256i c_hi_mask = _mm256_set1_epi32((int)0xff000000u);
    const __m256i c127 = _mm256_set1_epi32(127);
    const __m256i c1 = _mm256_set1_epi32(1);
    const __m256i u_bias = _mm256_set1_epi32((uint32_t)(uint16_t)(-128) << 16);
    const __m256i v_bias_one = _mm256_set1_epi32((1u << 16) | (uint16_t)(-128));
    /* In each 128-bit lane of c256 = [Y0, Y1, U0, V0, Y2, Y3, U1, V1] (16-bit):
     * shuf_yu -> [Y0, U0, Y1, U0, Y2, U1, Y3, U1]
     * shuf_v  -> [V0,  0, V0,  0, V1,  0, V1,  0] */
    const __m256i shuf_yu = _mm256_setr_epi8(
        0,1, 4,5, 2,3, 4,5, 8,9, 12,13, 10,11, 12,13,
        0,1, 4,5, 2,3, 4,5, 8,9, 12,13, 10,11, 12,13);
    const __m256i shuf_v = _mm256_setr_epi8(
        6,7, -1,-1, 6,7, -1,-1, 14,15, -1,-1, 14,15, -1,-1,
        6,7, -1,-1, 6,7, -1,-1, 14,15, -1,-1, 14,15, -1,-1);
    const __m256i k_yu0 = _mm256_set1_epi32((uint16_t)m[0] | ((uint32_t)(uint16_t)m[1] << 16));
    const __m256i k_yu1 = _mm256_set1_epi32((uint16_t)m[3] | ((uint32_t)(uint16_t)m[4] << 16));
    const __m256i k_yu2 = _mm256_set1_epi32((uint16_t)m[6] | ((uint32_t)(uint16_t)m[7] << 16));
    const __m256i k_v0  = _mm256_set1_epi32((uint16_t)m[2] | (32u << 16));
    const __m256i k_v1  = _mm256_set1_epi32((uint16_t)m[5] | (32u << 16));
    const __m256i k_v2  = _mm256_set1_epi32((uint16_t)m[8] | (32u << 16));

    while (x + 8 <= n) {
        /* 32-pixel transparent-span fast skip (common across LiveView HUD);
         * matches scalar/SSE2 32-bit contract (clears high byte only if non-zero). */
        if (x + 32 <= n) {
            __m256i a32 = _mm256_loadu_si256((const __m256i *)(a + x));
            if (_mm256_testz_si256(a32, a32)) {
                __m256i b0 = _mm256_loadu_si256((const __m256i *)(d + x));
                __m256i b1 = _mm256_loadu_si256((const __m256i *)(d + x + 8));
                __m256i b2 = _mm256_loadu_si256((const __m256i *)(d + x + 16));
                __m256i b3 = _mm256_loadu_si256((const __m256i *)(d + x + 24));
                __m256i hi = _mm256_or_si256(_mm256_or_si256(b0, b1),
                                             _mm256_or_si256(b2, b3));
                if (!_mm256_testz_si256(hi, c_hi_mask)) {
                    _mm256_storeu_si256((__m256i *)(d + x), _mm256_and_si256(b0, c_rgb_mask));
                    _mm256_storeu_si256((__m256i *)(d + x + 8), _mm256_and_si256(b1, c_rgb_mask));
                    _mm256_storeu_si256((__m256i *)(d + x + 16), _mm256_and_si256(b2, c_rgb_mask));
                    _mm256_storeu_si256((__m256i *)(d + x + 24), _mm256_and_si256(b3, c_rgb_mask));
                }
                x += 32;
                continue;
            }
        }
        uint64_t a8;
        memcpy(&a8, a + x, 8);
        if (a8 == 0) {
            __m256i b0 = _mm256_loadu_si256((const __m256i *)(d + x));
            if (!_mm256_testz_si256(b0, c_hi_mask)) {
                _mm256_storeu_si256((__m256i *)(d + x), _mm256_and_si256(b0, c_rgb_mask));
            }
            x += 8;
            continue;
        }
        __m128i c128 = _mm_loadu_si128((const __m128i *)(c + x * 2));
        __m256i c256 = _mm256_set_m128i(_mm_unpackhi_epi8(c128, zero128),
                                        _mm_unpacklo_epi8(c128, zero128));
        __m256i yu = _mm256_add_epi16(_mm256_shuffle_epi8(c256, shuf_yu), u_bias);
        __m256i vz = _mm256_add_epi16(_mm256_shuffle_epi8(c256, shuf_v), v_bias_one);

        __m256i vr = _mm256_srai_epi32(_mm256_add_epi32(_mm256_madd_epi16(yu, k_yu0), _mm256_madd_epi16(vz, k_v0)), 6);
        __m256i vg = _mm256_srai_epi32(_mm256_add_epi32(_mm256_madd_epi16(yu, k_yu1), _mm256_madd_epi16(vz, k_v1)), 6);
        __m256i vb = _mm256_srai_epi32(_mm256_add_epi32(_mm256_madd_epi16(yu, k_yu2), _mm256_madd_epi16(vz, k_v2)), 6);
        vr = _mm256_min_epi32(_mm256_max_epi32(vr, zero), mask);
        vg = _mm256_min_epi32(_mm256_max_epi32(vg, zero), mask);
        vb = _mm256_min_epi32(_mm256_max_epi32(vb, zero), mask);

        if (a8 == UINT64_MAX) {
            /* Fully opaque 8-pixel span (MENU / solid HUD): zero read-modify-write. */
            __m256i out = _mm256_or_si256(_mm256_slli_epi32(vr, 16),
                           _mm256_or_si256(_mm256_slli_epi32(vg, 8), vb));
            _mm256_storeu_si256((__m256i *)(d + x), out);
            x += 8;
            continue;
        }
        __m256i av = _mm256_cvtepu8_epi32(_mm_cvtsi64_si128((int64_t)a8));
        __m256i ap = _mm256_or_si256(av, _mm256_slli_epi32(_mm256_sub_epi32(mask, av), 16));
        __m256i below = _mm256_loadu_si256((const __m256i *)(d + x));
        __m256i br = _mm256_and_si256(_mm256_srli_epi32(below, 16), mask);
        __m256i bg = _mm256_and_si256(_mm256_srli_epi32(below, 8), mask);
        __m256i bb = _mm256_and_si256(below, mask);
        __m256i tr = _mm256_add_epi32(_mm256_madd_epi16(_mm256_or_si256(vr, _mm256_slli_epi32(br, 16)), ap), c127);
        __m256i tg = _mm256_add_epi32(_mm256_madd_epi16(_mm256_or_si256(vg, _mm256_slli_epi32(bg, 16)), ap), c127);
        __m256i tb = _mm256_add_epi32(_mm256_madd_epi16(_mm256_or_si256(vb, _mm256_slli_epi32(bb, 16)), ap), c127);
        tr = _mm256_srli_epi32(_mm256_add_epi32(_mm256_add_epi32(tr, c1), _mm256_srli_epi32(tr, 8)), 8);
        tg = _mm256_srli_epi32(_mm256_add_epi32(_mm256_add_epi32(tg, c1), _mm256_srli_epi32(tg, 8)), 8);
        tb = _mm256_srli_epi32(_mm256_add_epi32(_mm256_add_epi32(tb, c1), _mm256_srli_epi32(tb, 8)), 8);
        __m256i out = _mm256_or_si256(_mm256_slli_epi32(tr, 16),
                       _mm256_or_si256(_mm256_slli_epi32(tg, 8), tb));
        _mm256_storeu_si256((__m256i *)(d + x), out);
        x += 8;
    }
    if (x < n) {
        z63_yuva_scalar(c + x * 2, a + x, d + x, n - x, m);
    }
}
#endif

typedef void (*Z63YuvaRow)(const uint8_t *, const uint8_t *, uint32_t *, unsigned, const int *);
static Z63YuvaRow z63_yuva_dispatch(void)
{
    const char *force = getenv("Z63_SCANOUT_IMPL");
#if (defined(__i386__) || defined(__x86_64__)) && defined(__GNUC__)
    if ((!force || !strcmp(force,"avx2")) && __builtin_cpu_supports("avx2")) {
        return z63_yuva_avx2;
    }
    if ((!force || !strcmp(force,"sse2")) && __builtin_cpu_supports("sse2")) {
        return z63_yuva_sse2;
    }
#endif
    return z63_yuva_scalar;
}
/* Combined green table preserves the single signed shift/rounding. */
typedef struct Z63YuvTable { int16_t r[256], b[256], g[256][256]; } Z63YuvTable;
static void z63_yuv_table_init(Z63YuvTable *t)
{
    for (int u=0; u<256; u++) {
        t->r[u] = (359*(u-128)+128) >> 8;
        t->b[u] = (454*(u-128)+128) >> 8;
        for (int v=0; v<256; v++) {
            t->g[u][v] = (88*(u-128)+183*(v-128)+128) >> 8;
        }
    }
}
static inline uint32_t z63_yuv_lookup(const Z63YuvTable *t, int y, unsigned u, unsigned v)
{
    return (uint32_t)z63_fast_clip(y+t->r[v]) << 16 |
           (uint32_t)z63_fast_clip(y-t->g[u][v]) << 8 |
           z63_fast_clip(y+t->b[u]);
}
/* Row-wise Y (plane) + interleaved UV (2:1 horizontal chroma) to packed
 * x8r8g8b8, bit-identical to z63_yuv_lookup() at every pixel. */
typedef void (*Z63VideoRow)(const Z63YuvTable *t, const uint8_t *y,
                            const uint8_t *c, uint32_t *d, unsigned n);
static void z63_video_row_scalar(const Z63YuvTable *t, const uint8_t *y,
                                 const uint8_t *c, uint32_t *d, unsigned n)
{
    for (unsigned x = 0; x < n; x++) {
        d[x] = z63_yuv_lookup(t, y[x], c[x & ~1u], c[(x & ~1u) + 1]);
    }
}
#if (defined(__i386__) || defined(__x86_64__)) && defined(__GNUC__)
__attribute__((target("avx2")))
static void z63_video_row_avx2(const Z63YuvTable *t, const uint8_t *y,
                               const uint8_t *c, uint32_t *d, unsigned n)
{
    unsigned x = 0;
    const __m256i zero = _mm256_setzero_si256();
    const __m256i c128_16 = _mm256_set1_epi16(128);
    const __m256i c128_32 = _mm256_set1_epi32(128);
    const __m256i k_r = _mm256_set1_epi32(359 << 16);
    const __m256i k_b = _mm256_set1_epi32(454);
    const __m256i k_g = _mm256_set1_epi32((183 << 16) | 88);

    /* 16 pixels per iteration, pure AVX2 registers (zero 128 KiB LUT misses),
     * mathematically bit-identical to z63_yuv_lookup() for all 256^3 inputs. */
    for (; x + 16 <= n; x += 16) {
        __m128i y16 = _mm_loadu_si128((const __m128i *)(y + x));
        __m128i c16 = _mm_loadu_si128((const __m128i *)(c + x));
        __m256i yv  = _mm256_cvtepu8_epi16(y16);
        __m256i uv  = _mm256_sub_epi16(_mm256_cvtepu8_epi16(c16), c128_16);

        __m256i r8 = _mm256_srai_epi32(_mm256_add_epi32(_mm256_madd_epi16(uv, k_r), c128_32), 8);
        __m256i g8 = _mm256_srai_epi32(_mm256_add_epi32(_mm256_madd_epi16(uv, k_g), c128_32), 8);
        __m256i b8 = _mm256_srai_epi32(_mm256_add_epi32(_mm256_madd_epi16(uv, k_b), c128_32), 8);

        __m256i r16 = _mm256_packs_epi32(_mm256_unpacklo_epi32(r8, r8), _mm256_unpackhi_epi32(r8, r8));
        __m256i g16 = _mm256_packs_epi32(_mm256_unpacklo_epi32(g8, g8), _mm256_unpackhi_epi32(g8, g8));
        __m256i b16 = _mm256_packs_epi32(_mm256_unpacklo_epi32(b8, b8), _mm256_unpackhi_epi32(b8, b8));

        __m256i R8 = _mm256_packus_epi16(_mm256_add_epi16(yv, r16), zero);
        __m256i G8 = _mm256_packus_epi16(_mm256_sub_epi16(yv, g16), zero);
        __m256i B8 = _mm256_packus_epi16(_mm256_add_epi16(yv, b16), zero);

        __m256i bg = _mm256_unpacklo_epi8(B8, G8);
        __m256i rz = _mm256_unpacklo_epi8(R8, zero);
        __m256i px_lo = _mm256_unpacklo_epi16(bg, rz);
        __m256i px_hi = _mm256_unpackhi_epi16(bg, rz);
        __m256i out0 = _mm256_permute2x128_si256(px_lo, px_hi, 0x20);
        __m256i out1 = _mm256_permute2x128_si256(px_lo, px_hi, 0x31);
        _mm256_storeu_si256((__m256i *)(d + x), out0);
        _mm256_storeu_si256((__m256i *)(d + x + 8), out1);
    }
    for (; x < n; x++) {
        d[x] = z63_yuv_lookup(t, y[x], c[x & ~1u], c[(x & ~1u) + 1]);
    }
}
#endif
static Z63VideoRow z63_video_row_dispatch(void)
{
    const char *force = getenv("Z63_VIDEO_IMPL");

    if (force && !strcmp(force, "scalar")) {
        return z63_video_row_scalar;
    }
#if (defined(__i386__) || defined(__x86_64__)) && defined(__GNUC__)
    if ((!force || !strcmp(force, "avx2")) && __builtin_cpu_supports("avx2")) {
        return z63_video_row_avx2;
    }
#endif
    return z63_video_row_scalar;
}
#endif
