/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Functional RGGB cell demosaic and resampling, shared by lab ISP models.
 * Based on the project's Z7 pixel path, with explicit input dimensions/range.
 * No guest-memory, camera-specific register, interrupt or display access. */
#include <math.h>

/* Bounded 16-bit containers cover both Z9 and ZR full still frames.
 * These bounds describe host input storage, not a sensor wire format. */
#define NIKON_RAW_MAX_DIMENSION 16384U
#define NIKON_RAW_MAX_SAMPLES (UINT64_C(64) * MiB)

typedef struct NikonRawPixels {
    unsigned width, height, white;
    uint64_t uid;
    uint16_t *samples;
    uint8_t *tone;
    uint16_t *tone10;
} NikonRawPixels;

static NikonRawPixels *nikon_raw_pixels_new(const uint8_t *samples,
    unsigned width, unsigned height, unsigned black, unsigned white)
{
    if (!width || !height || ((width | height) & 1) || width > NIKON_RAW_MAX_DIMENSION ||
        height > NIKON_RAW_MAX_DIMENSION ||
        (uint64_t)width * height > NIKON_RAW_MAX_SAMPLES || black >= white || white > 65535) {
        return NULL;
    }
    static uint64_t nikon_raw_pixels_next_uid = 1;
    NikonRawPixels *p = g_new0(NikonRawPixels, 1);
    p->width = width; p->height = height; p->white = white;
    p->uid = nikon_raw_pixels_next_uid++;
    p->samples = g_new(uint16_t, (size_t)width * height);
    p->tone = g_malloc(65536);
    p->tone10 = g_new(uint16_t, 65536);
    for (unsigned i = 0; i < 65536; i++) {
        double v = CLAMP(((double)i - black) / (white - black), 0, 1);
        v = v <= 0.0031308 ? 12.92 * v : 1.055 * pow(v, 1.0 / 2.4) - 0.055;
        p->tone[i] = CLAMP(lrint(v * 255), 0, 255);
        p->tone10[i] = CLAMP(lrint(v * 1023), 0, 1023);
    }
    for (size_t i = 0; i < (size_t)width * height; i++) {
        p->samples[i] = lduw_le_p(samples + i * 2);
    }
    return p;
}

static inline void nikon_raw_pixels_rgb_crop(const NikonRawPixels *p, unsigned x,
                                     unsigned y, unsigned w, unsigned h,
                                     unsigned cx, unsigned cy,
                                     unsigned cw, unsigned ch, uint8_t rgb[3])
{
    unsigned sx = cx + MIN(cw / 2 - 1, (uint64_t)x * (cw / 2) / w) * 2;
    unsigned sy = cy + MIN(ch / 2 - 1, (uint64_t)y * (ch / 2) / h) * 2;
    const uint16_t *q = p->samples + (size_t)sy * p->width + sx;
    rgb[0] = p->tone[q[0]];
    rgb[1] = p->tone[((unsigned)q[1] + q[p->width] + 1) / 2];
    rgb[2] = p->tone[q[p->width + 1]];
}

static void nikon_raw_pixels_rgb(const NikonRawPixels *p, unsigned x, unsigned y,
                                unsigned w, unsigned h, uint8_t rgb[3])
{
    nikon_raw_pixels_rgb_crop(p, x, y, w, h, 0, 0, p->width, p->height, rgb);
}

/* Full-range BT.601 functional output from an even-aligned Bayer crop window.
 * uv_half=true is NV12; false is NV16. Padding is initialized, source immutable. */
static uint8_t *nikon_raw_pixels_yuv_crop(const NikonRawPixels *p, unsigned w,
                                        unsigned h, unsigned stride,
                                        bool uv_half, unsigned cx, unsigned cy,
                                        unsigned cw, unsigned ch)
{
    if (!p || !w || !h || ((w | h | stride) & 1) || w > 4096 || h > 4096 ||
        stride < w || stride > 8192 || (uint64_t)stride * h > 16 * MiB) {
        return NULL;
    }
    if ((cx | cy | cw | ch) & 1 || cw < 2 || ch < 2 ||
        cx >= p->width || cy >= p->height ||
        cw > p->width - cx || ch > p->height - cy) {
        cx = 0; cy = 0; cw = p->width; ch = p->height;
    }
    assert(bql_locked());
    size_t ybytes = (size_t)stride * h;
    size_t uvbytes = ybytes / (uv_half ? 2 : 1);
    size_t total_bytes = ybytes + uvbytes;
    typedef struct {
        uint64_t uid;
        unsigned w, h, stride, cx, cy, cw, ch;
        bool uv_half;
        size_t bytes;
        uint8_t *data;
    } NikonRawYuvCacheSlot;
    static NikonRawYuvCacheSlot yuv_cache[4];
    static unsigned yuv_cache_next;
    for (unsigned ci = 0; ci < 4; ci++) {
        NikonRawYuvCacheSlot *sl = &yuv_cache[ci];
        if (sl->data && sl->uid == p->uid && sl->w == w && sl->h == h &&
            sl->stride == stride && sl->uv_half == uv_half &&
            sl->cx == cx && sl->cy == cy && sl->cw == cw && sl->ch == ch &&
            sl->bytes == total_bytes) {
            return g_memdup2(sl->data, total_bytes);
        }
    }
    uint8_t *data = g_malloc(total_bytes);
    uint8_t *uv = data + ybytes;
    if (stride > w) {
        memset(data, 0, ybytes);
        memset(uv, 128, uvbytes);
    }
    unsigned sx_lut[4096], sy_lut[4096];
    unsigned half_cw = cw / 2, half_ch = ch / 2;
    unsigned max_cx = half_cw - 1, max_cy = half_ch - 1;
    for (unsigned x = 0; x < w; x++) {
        sx_lut[x] = cx + MIN(max_cx, (uint64_t)x * half_cw / w) * 2;
    }
    for (unsigned y = 0; y < h; y++) {
        sy_lut[y] = cy + MIN(max_cy, (uint64_t)y * half_ch / h) * 2;
    }
    const uint16_t *samples = p->samples;
    const uint8_t *tone = p->tone;
    unsigned pw = p->width;
    unsigned dymax = uv_half ? 2 : 1;
    unsigned count = 2 * dymax;
    unsigned half_count = count / 2;
    for (unsigned y = 0; y < h; y += dymax) {
        uint8_t *uv_row = uv + (size_t)(y / dymax) * stride;
        const uint16_t *row0_a = samples + (size_t)sy_lut[y] * pw;
        const uint16_t *row0_b = row0_a + pw;
        uint8_t *y_out0 = data + (size_t)y * stride;
        const uint16_t *row1_a = uv_half ? (samples + (size_t)sy_lut[y + 1] * pw) : NULL;
        const uint16_t *row1_b = uv_half ? (row1_a + pw) : NULL;
        uint8_t *y_out1 = uv_half ? (y_out0 + stride) : NULL;
        for (unsigned x = 0; x < w; x += 2) {
            unsigned sx0 = sx_lut[x], sx1 = sx_lut[x + 1];
            unsigned r0 = tone[row0_a[sx0]];
            unsigned g0 = tone[((unsigned)row0_a[sx0 + 1] + row0_b[sx0] + 1) >> 1];
            unsigned b0 = tone[row0_b[sx0 + 1]];
            y_out0[x] = (77 * r0 + 150 * g0 + 29 * b0 + 128) >> 8;
            unsigned r1 = tone[row0_a[sx1]];
            unsigned g1 = tone[((unsigned)row0_a[sx1 + 1] + row0_b[sx1] + 1) >> 1];
            unsigned b1 = tone[row0_b[sx1 + 1]];
            y_out0[x + 1] = (77 * r1 + 150 * g1 + 29 * b1 + 128) >> 8;
            unsigned sr = r0 + r1, sg = g0 + g1, sb = b0 + b1;
            if (uv_half) {
                unsigned r2 = tone[row1_a[sx0]];
                unsigned g2 = tone[((unsigned)row1_a[sx0 + 1] + row1_b[sx0] + 1) >> 1];
                unsigned b2 = tone[row1_b[sx0 + 1]];
                y_out1[x] = (77 * r2 + 150 * g2 + 29 * b2 + 128) >> 8;
                unsigned r3 = tone[row1_a[sx1]];
                unsigned g3 = tone[((unsigned)row1_a[sx1 + 1] + row1_b[sx1] + 1) >> 1];
                unsigned b3 = tone[row1_b[sx1 + 1]];
                y_out1[x + 1] = (77 * r3 + 150 * g3 + 29 * b3 + 128) >> 8;
                sr += r2 + r3; sg += g2 + g3; sb += b2 + b3;
            }
            int red = (sr + half_count) / count;
            int green = (sg + half_count) / count;
            int blue = (sb + half_count) / count;
            uv_row[x] =
                CLAMP(((-43 * red - 85 * green + 128 * blue + 128) >> 8) + 128, 0, 255);
            uv_row[x + 1] =
                CLAMP(((128 * red - 107 * green - 21 * blue + 128) >> 8) + 128, 0, 255);
        }
    }
    NikonRawYuvCacheSlot *sl = &yuv_cache[yuv_cache_next++ & 3];
    g_free(sl->data);
    sl->data = g_memdup2(data, total_bytes);
    sl->uid = p->uid;
    sl->w = w; sl->h = h; sl->stride = stride; sl->uv_half = uv_half;
    sl->cx = cx; sl->cy = cy; sl->cw = cw; sl->ch = ch;
    sl->bytes = total_bytes;
    return data;
}

static void nikon_raw_pixels_apply_pic_ctrl(uint8_t *yuv, unsigned w,
                                            unsigned h, unsigned stride,
                                            bool uv_half, uint32_t pic_ctrl)
{
    if (!yuv || pic_ctrl <= 1u) {
        return; /* 0=Auto, 1=SD (Standard): neutral identity */
    }
    /* Q8 fixed-point contrast (256=1.0), saturation (256=1.0), and Y/Cb/Cr bias */
    int c_q8 = 256, s_q8 = 256, y_off = 0, u_off = 0, v_off = 0;
    bool mono = false;
    switch (pic_ctrl) {
    case 2: /* NL Neutral */
        c_q8 = 220; s_q8 = 196; break;
    case 3: /* VI Vivid */
        c_q8 = 302; s_q8 = 368; break;
    case 4: /* MC Monochrome */
        c_q8 = 286; mono = true; break;
    case 5: /* PT Portrait */
        c_q8 = 240; s_q8 = 246; u_off = -5; v_off = 8; break;
    case 6: /* LS Landscape */
        c_q8 = 288; s_q8 = 330; u_off = 5; v_off = -3; break;
    case 7: /* FL Flat */
        c_q8 = 188; s_q8 = 176; y_off = 10; break;
    default:
        /* Creative (11..30) and Custom Picture Controls (C-1..C-9, e.g. C-7) */
        if (pic_ctrl >= 100u) {
            unsigned slot = pic_ctrl % 10u;
            /* Distinct warm/cinematic/cool grading per custom slot */
            static const int cc[10] = {256, 272, 236, 296, 280, 248, 290, 308, 264, 244};
            static const int cs[10] = {256, 310, 210, 340, 120, 280, 320, 348, 220, 290};
            static const int cu[10] = {  0,  -8,   8, -10,   0,  10,  -6, -12,  12,  -4};
            static const int cv[10] = {  0,  10,  -6,  12,   6,  -8,   8,  14, -10,   6};
            c_q8 = cc[slot]; s_q8 = cs[slot]; u_off = cu[slot]; v_off = cv[slot];
        } else {
            /* Creative Picture Controls 11..30 */
            unsigned idx = pic_ctrl & 7u;
            c_q8 = 224 + (int)idx * 14;
            s_q8 = 192 + (int)((idx * 3u) & 7u) * 24;
            u_off = ((int)idx - 3) * 4;
            v_off = (3 - (int)idx) * 4;
        }
        break;
    }
    size_t ybytes = (size_t)stride * h;
    uint8_t *uv = yuv + ybytes;
    unsigned uv_h = uv_half ? (h / 2) : h;
    if (c_q8 != 256 || y_off != 0) {
        uint8_t ylut[256];
        for (int i = 0; i < 256; i++) {
            int v = (((i - 128) * c_q8) >> 8) + 128 + y_off;
            ylut[i] = (uint8_t)CLAMP(v, 0, 255);
        }
        for (unsigned y = 0; y < h; y++) {
            uint8_t *row = yuv + (size_t)y * stride;
            for (unsigned x = 0; x < w; x++) {
                row[x] = ylut[row[x]];
            }
        }
    }
    if (mono) {
        for (unsigned y = 0; y < uv_h; y++) {
            memset(uv + (size_t)y * stride, 128, w);
        }
    } else if (s_q8 != 256 || u_off != 0 || v_off != 0) {
        uint8_t ulut[256], vlut[256];
        for (int i = 0; i < 256; i++) {
            ulut[i] = (uint8_t)CLAMP((((i - 128) * s_q8) >> 8) + 128 + u_off, 0, 255);
            vlut[i] = (uint8_t)CLAMP((((i - 128) * s_q8) >> 8) + 128 + v_off, 0, 255);
        }
        for (unsigned y = 0; y < uv_h; y++) {
            uint8_t *row = uv + (size_t)y * stride;
            for (unsigned x = 0; x + 1 < w; x += 2) {
                row[x] = ulut[row[x]];
                row[x + 1] = vlut[row[x + 1]];
            }
        }
    }
}

static uint8_t *nikon_raw_pixels_yuv(const NikonRawPixels *p, unsigned w,
                                   unsigned h, unsigned stride, bool uv_half)
{
    if (!p) { return NULL; }
    return nikon_raw_pixels_yuv_crop(p, w, h, stride, uv_half,
                                     0, 0, p->width, p->height);
}

/* Full-range functional BT.601 NV12 samples in host uint16_t containers.
 * Tone mapping and chroma reduction retain ten component bits throughout;
 * this is authored functional processing, not the original Nikon ISP. */
static uint16_t *nikon_raw_pixels_yuv10(const NikonRawPixels *p, unsigned w,
                                       unsigned h)
{
    if (!p || !p->tone10 || !w || !h || ((w | h) & 1) ||
        w > 4096 || h > 4096 || (uint64_t)w * h > 16 * MiB) {
        return NULL;
    }
    size_t ycount = (size_t)w * h;
    uint16_t *data = g_new0(uint16_t, ycount + ycount / 2);
    uint16_t *uv = data + ycount;
    for (unsigned y = 0; y < h; y += 2) {
        for (unsigned x = 0; x < w; x += 2) {
            unsigned sums[3] = {0};
            for (unsigned dy = 0; dy < 2; dy++) {
                for (unsigned dx = 0; dx < 2; dx++) {
                    unsigned sx = (uint64_t)(x + dx) * (p->width / 2) / w * 2;
                    unsigned sy = (uint64_t)(y + dy) * (p->height / 2) / h * 2;
                    const uint16_t *q = p->samples + (size_t)sy * p->width + sx;
                    unsigned rgb[3] = {p->tone10[q[0]],
                        p->tone10[((unsigned)q[1] + q[p->width] + 1) / 2],
                        p->tone10[q[p->width + 1]]};
                    data[(size_t)(y + dy) * w + x + dx] =
                        (77 * rgb[0] + 150 * rgb[1] + 29 * rgb[2] + 128) >> 8;
                    for (unsigned c = 0; c < 3; c++) { sums[c] += rgb[c]; }
                }
            }
            int red = (sums[0] + 2) / 4;
            int green = (sums[1] + 2) / 4;
            int blue = (sums[2] + 2) / 4;
            uv[(size_t)(y / 2) * w + x] =
                CLAMP(((-43 * red - 85 * green + 128 * blue + 128) >> 8) + 512, 0, 1023);
            uv[(size_t)(y / 2) * w + x + 1] =
                CLAMP(((128 * red - 107 * green - 21 * blue + 128) >> 8) + 512, 0, 1023);
        }
    }
    return data;
}

static void nikon_raw_pixels_free(NikonRawPixels *p)
{
    if (!p) { return; }
    g_free(p->samples); g_free(p->tone); g_free(p->tone10); g_free(p);
}
