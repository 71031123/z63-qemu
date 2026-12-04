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
        const uint8_t *p = c + (x & ~1u) * 2;
        int y = p[x & 1], u = p[2] - 128, v = p[3] - 128;
        uint32_t below = d[x], out = 0;
        for (unsigned r = 0; r < 3; r++) {
            unsigned sh = 16 - 8 * r;
            unsigned v0 = z63_fast_clip((m[r*3]*y + m[r*3+1]*u + m[r*3+2]*v + 32) >> 6);
            unsigned b = (below >> sh) & 255;
            out |= z63_fast_div255(v0*a[x] + b*(255-a[x]) + 127) << sh;
        }
        d[x] = out;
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
    for (; x + 4 <= n; x += 4) {
        const uint8_t *p = c + x * 2;
        __m128i yu = _mm_setr_epi16(p[0],p[2]-128,p[1],p[2]-128,p[4],p[6]-128,p[5],p[6]-128);
        __m128i vz = _mm_setr_epi16(p[3]-128,0,p[3]-128,0,p[7]-128,0,p[7]-128,0);
        uint32_t ab; memcpy(&ab, a+x, 4);
        __m128i av = _mm_unpacklo_epi16(_mm_unpacklo_epi8(_mm_cvtsi32_si128(ab),zero),zero);
        __m128i ap = _mm_or_si128(av,_mm_slli_epi32(_mm_sub_epi32(mask,av),16));
        __m128i below = _mm_loadu_si128((const __m128i *)(d+x));
        __m128i out = zero;
        for (unsigned r = 0; r < 3; r++) {
            unsigned sh = 16 - 8*r;
            uint32_t coeff = (uint16_t)m[3*r] | ((uint32_t)(uint16_t)m[3*r+1] << 16);
            __m128i v = _mm_add_epi32(_mm_madd_epi16(yu,_mm_set1_epi32(coeff)),
                                     _mm_madd_epi16(vz,_mm_set1_epi32((uint16_t)m[3*r+2])));
            v = _mm_srai_epi32(_mm_add_epi32(v,_mm_set1_epi32(32)),6);
            v = _mm_packs_epi32(v,zero); v = _mm_packus_epi16(v,zero);
            v = _mm_unpacklo_epi16(_mm_unpacklo_epi8(v,zero),zero);
            __m128i b = _mm_and_si128(_mm_srl_epi32(below,_mm_cvtsi32_si128(sh)),mask);
            __m128i t = _mm_add_epi32(_mm_madd_epi16(_mm_or_si128(v,_mm_slli_epi32(b,16)),ap),_mm_set1_epi32(127));
            t = _mm_srli_epi32(_mm_add_epi32(_mm_add_epi32(t,_mm_set1_epi32(1)),_mm_srli_epi32(t,8)),8);
            out = _mm_or_si128(out,_mm_sll_epi32(t,_mm_cvtsi32_si128(sh)));
        }
        _mm_storeu_si128((__m128i *)(d+x),out);
    }
    z63_yuva_scalar(c+x*2,a+x,d+x,n-x,m);
}
__attribute__((target("avx2")))
static void z63_yuva_avx2(const uint8_t *c, const uint8_t *a,
                          uint32_t *d, unsigned n, const int *m)
{
    unsigned x = 0;
    const __m256i mask = _mm256_set1_epi32(255), zero = _mm256_setzero_si256();
    for (; x + 8 <= n; x += 8) {
        const uint8_t *p = c+x*2;
        __m256i y = _mm256_setr_epi32(p[0],p[1],p[4],p[5],p[8],p[9],p[12],p[13]);
        __m256i u = _mm256_setr_epi32(p[2]-128,p[2]-128,p[6]-128,p[6]-128,p[10]-128,p[10]-128,p[14]-128,p[14]-128);
        __m256i v = _mm256_setr_epi32(p[3]-128,p[3]-128,p[7]-128,p[7]-128,p[11]-128,p[11]-128,p[15]-128,p[15]-128);
        __m256i av = _mm256_cvtepu8_epi32(_mm_loadl_epi64((const __m128i *)(a+x)));
        __m256i below = _mm256_loadu_si256((const __m256i *)(d+x)), out = zero;
        for (unsigned r = 0; r < 3; r++) {
            unsigned sh = 16 - 8*r;
            __m256i val = _mm256_add_epi32(_mm256_mullo_epi32(y,_mm256_set1_epi32(m[3*r])),
                _mm256_add_epi32(_mm256_mullo_epi32(u,_mm256_set1_epi32(m[3*r+1])),_mm256_mullo_epi32(v,_mm256_set1_epi32(m[3*r+2]))));
            val = _mm256_srai_epi32(_mm256_add_epi32(val,_mm256_set1_epi32(32)),6);
            val = _mm256_min_epi32(mask,_mm256_max_epi32(zero,val));
            __m256i b = _mm256_and_si256(_mm256_srl_epi32(below,_mm_cvtsi32_si128(sh)),mask);
            __m256i t = _mm256_add_epi32(_mm256_set1_epi32(127),_mm256_add_epi32(_mm256_mullo_epi32(val,av),_mm256_mullo_epi32(b,_mm256_sub_epi32(mask,av))));
            t = _mm256_srli_epi32(_mm256_add_epi32(_mm256_add_epi32(t,_mm256_set1_epi32(1)),_mm256_srli_epi32(t,8)),8);
            out = _mm256_or_si256(out,_mm256_sll_epi32(t,_mm_cvtsi32_si128(sh)));
        }
        _mm256_storeu_si256((__m256i *)(d+x),out);
    }
    z63_yuva_scalar(c+x*2,a+x,d+x,n-x,m);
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
    const __m256i c255 = _mm256_set1_epi32(255);

    for (; x + 8 <= n; x += 8) {
        __m128i y8 = _mm_loadl_epi64((const __m128i *)(y + x));
        __m256i yv = _mm256_cvtepu8_epi32(y8);
        unsigned uA = c[x], vA = c[x + 1], uB = c[x + 2], vB = c[x + 3];
        unsigned uC = c[x + 4], vC = c[x + 5], uD = c[x + 6], vD = c[x + 7];
        __m256i Rv = _mm256_setr_epi32(t->r[vA], t->r[vA], t->r[vB], t->r[vB],
                                       t->r[vC], t->r[vC], t->r[vD], t->r[vD]);
        __m256i Guv = _mm256_setr_epi32(t->g[uA][vA], t->g[uA][vA],
                                        t->g[uB][vB], t->g[uB][vB],
                                        t->g[uC][vC], t->g[uC][vC],
                                        t->g[uD][vD], t->g[uD][vD]);
        __m256i Bu = _mm256_setr_epi32(t->b[uA], t->b[uA], t->b[uB], t->b[uB],
                                       t->b[uC], t->b[uC], t->b[uD], t->b[uD]);
        __m256i r = _mm256_add_epi32(yv, Rv);
        __m256i g = _mm256_sub_epi32(yv, Guv);
        __m256i b = _mm256_add_epi32(yv, Bu);
        r = _mm256_min_epi32(_mm256_max_epi32(r, zero), c255);
        g = _mm256_min_epi32(_mm256_max_epi32(g, zero), c255);
        b = _mm256_min_epi32(_mm256_max_epi32(b, zero), c255);
        __m256i out = _mm256_or_si256(_mm256_slli_epi32(r, 16),
                       _mm256_or_si256(_mm256_slli_epi32(g, 8), b));
        _mm256_storeu_si256((__m256i *)(d + x), out);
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
