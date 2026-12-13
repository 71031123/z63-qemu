/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Nikon Z 6III -- Real Image / Frame Sequence Virtual Sensor Feed.
 *
 * Allows injecting real local images (PPM P6/P3, PNG 8-bit Gray/RGB/RGBA,
 * JPEG via libjpeg, or native NZ9RAW1 Bayer) or cycling multi-frame sequences
 * (comma/semicolon list or directory) into the virtual sensor pipeline at boot
 * (-machine sensor-image=...) or live at runtime (qom-set /machine sensor-image).
 *
 * RGB images are converted from sRGB to 12-bit linear RGGB Bayer (black=0,
 * white=4095, matching bars.raw) so LiveView (nikon_raw_pixels_yuv), AE
 * metering (statistics_means 12x30), JPEG preview/thumbnail, and 14-bit
 * lossless NEF (primary_d980_pack14 -> engine1540) all render the real scene.
 */
#ifndef HW_ARM_NIKON_Z63_SENSOR_FEED_H
#define HW_ARM_NIKON_Z63_SENSOR_FEED_H

#include <zlib.h>

#define Z63_SENSOR_FEED_MAX_FRAMES     64U
#define Z63_SENSOR_FEED_DEFAULT_STRIDE 6U

typedef struct Z63SensorFeed {
    char *spec;
    NikonRawPixels **frames;
    char **formats;
    unsigned count;
    unsigned current;
    unsigned stride;
    unsigned tick_mod;
    uint64_t swaps;
    uint64_t advances;
    bool focus_linked;
    double last_sharpness;
    uint64_t focus_swaps;
} Z63SensorFeed;

/* Compute real center-ROI high-frequency contrast (Tenengrad gradient energy)
 * directly on the 12-bit Bayer samples (G channel on even rows, odd cols). */
static double z63_sensor_feed_compute_sharpness(const NikonRawPixels *p)
{
    if (!p || !p->samples || p->width < 16 || p->height < 16) {
        return 0.0;
    }
    unsigned w = p->width;
    unsigned h = p->height;
    unsigned x0 = (w / 4) & ~1u;
    unsigned x1 = ((w * 3) / 4) & ~1u;
    unsigned y0 = (h / 4) & ~1u;
    unsigned y1 = ((h * 3) / 4) & ~1u;
    if (x1 <= x0 + 4 || y1 <= y0 + 4) {
        return 0.0;
    }
    /* Subsample stride so even large frames compute in <0.5 ms */
    unsigned sx = MAX(2u, ((x1 - x0) / 160u) & ~1u);
    unsigned sy = MAX(2u, ((y1 - y0) / 120u) & ~1u);
    double sum_sq = 0.0;
    uint64_t samples = 0;

    for (unsigned y = y0; y + 2 < y1; y += sy) {
        const uint16_t *row0 = p->samples + (size_t)y * w;
        const uint16_t *row2 = p->samples + (size_t)(y + 2) * w;
        for (unsigned x = x0 + 1; x + 2 < x1; x += sx) {
            int g00 = (int)row0[x];
            int g02 = (int)row0[x + 2];
            int g20 = (int)row2[x];
            double gx = (double)(g02 - g00);
            double gy = (double)(g20 - g00);
            sum_sq += gx * gx + gy * gy;
            samples++;
        }
    }
    if (samples == 0) {
        return 0.0;
    }
    double scale = (p->white > 0 && p->white != 4095u)
                   ? (4095.0 / (double)p->white) : 1.0;
    return sqrt(sum_sq / (double)samples) * scale;
}

static void z63_sensor_feed_free(Z63SensorFeed *f)
{
    if (!f) {
        return;
    }
    for (unsigned i = 0; i < f->count; i++) {
        nikon_raw_pixels_free(f->frames[i]);
        g_free(f->formats[i]);
    }
    g_free(f->frames);
    g_free(f->formats);
    g_free(f->spec);
    g_free(f);
}

static uint16_t z63_srgb8_to_lin12(uint8_t c)
{
    static bool init;
    static uint16_t lut[256];

    if (!init) {
        for (unsigned i = 0; i < 256; i++) {
            double s = (double)i / 255.0;
            double lin = (s <= 0.04045) ? (s / 12.92)
                                        : pow((s + 0.055) / 1.055, 2.4);
            lut[i] = (uint16_t)CLAMP(lrint(lin * 4095.0), 0, 4095);
        }
        init = true;
    }
    return lut[c];
}

/* Convert tightly packed 8-bit sRGB (w x h x 3) into 12-bit RGGB NikonRawPixels. */
static NikonRawPixels *z63_sensor_rgb_to_raw(const uint8_t *rgb,
                                             unsigned w, unsigned h,
                                             Error **errp)
{
    unsigned bw = w & ~1u;
    unsigned bh = h & ~1u;

    if (bw < 60 || bh < 24 || bw > NIKON_RAW_MAX_DIMENSION ||
        bh > NIKON_RAW_MAX_DIMENSION ||
        (uint64_t)bw * bh > NIKON_RAW_MAX_SAMPLES) {
        error_setg(errp, "sensor-image: unsupported dimensions %ux%u "
                   "(need >=60x24 and <=%u)", w, h, NIKON_RAW_MAX_DIMENSION);
        return NULL;
    }

    size_t n = (size_t)bw * bh;
    g_autofree uint8_t *samples = g_malloc(n * 2);

    for (unsigned y = 0; y < bh; y++) {
        const uint8_t *row = rgb + (size_t)y * w * 3;
        uint8_t *dst = samples + (size_t)y * bw * 2;
        bool odd_y = (y & 1) != 0;

        for (unsigned x = 0; x < bw; x++) {
            const uint8_t *px = row + (size_t)x * 3;
            uint8_t c;
            if (!odd_y) {
                c = (x & 1) ? px[1] : px[0];   /* R, G */
            } else {
                c = (x & 1) ? px[2] : px[1];   /* G, B */
            }
            uint16_t v = z63_srgb8_to_lin12(c);
            stw_le_p(dst + (size_t)x * 2, v);
        }
    }

    NikonRawPixels *p = nikon_raw_pixels_new(samples, bw, bh, 0, 4095);
    if (!p) {
        error_setg(errp, "sensor-image: failed to allocate NikonRawPixels %ux%u",
                   bw, bh);
    }
    return p;
}

/* --- PPM (P6 binary / P3 ASCII) parser --- */
static bool z63_ppm_next_token(const uint8_t *data, size_t size, size_t *pos,
                               char *out, size_t out_sz)
{
    size_t i = *pos;

    while (i < size) {
        if (data[i] == '#') {
            while (i < size && data[i] != '\n') {
                i++;
            }
        } else if (g_ascii_isspace(data[i])) {
            i++;
        } else {
            break;
        }
    }
    if (i >= size) {
        return false;
    }
    size_t len = 0;
    while (i < size && !g_ascii_isspace(data[i]) && data[i] != '#') {
        if (len + 1 < out_sz) {
            out[len++] = (char)data[i];
        }
        i++;
    }
    out[len] = '\0';
    *pos = i;
    return len > 0;
}

static NikonRawPixels *z63_sensor_load_ppm(const uint8_t *data, size_t size,
                                           Error **errp)
{
    char tok[32];
    size_t pos = 0;
    bool binary;
    unsigned long w, h, maxv;

    if (!z63_ppm_next_token(data, size, &pos, tok, sizeof(tok)) ||
        (strcmp(tok, "P6") && strcmp(tok, "P3"))) {
        error_setg(errp, "sensor-image: invalid PPM magic");
        return NULL;
    }
    binary = (tok[1] == '6');
    if (!z63_ppm_next_token(data, size, &pos, tok, sizeof(tok)) ||
        qemu_strtoul(tok, NULL, 10, &w) ||
        !z63_ppm_next_token(data, size, &pos, tok, sizeof(tok)) ||
        qemu_strtoul(tok, NULL, 10, &h) ||
        !z63_ppm_next_token(data, size, &pos, tok, sizeof(tok)) ||
        qemu_strtoul(tok, NULL, 10, &maxv) ||
        !w || !h || !maxv || maxv > 255 ||
        w > NIKON_RAW_MAX_DIMENSION || h > NIKON_RAW_MAX_DIMENSION ||
        (uint64_t)w * h > NIKON_RAW_MAX_SAMPLES) {
        error_setg(errp, "sensor-image: invalid PPM header");
        return NULL;
    }

    size_t rgb_bytes = (size_t)w * h * 3;
    g_autofree uint8_t *rgb = g_malloc(rgb_bytes);

    if (binary) {
        if (pos >= size || !g_ascii_isspace(data[pos])) {
            error_setg(errp, "sensor-image: malformed P6 header separator");
            return NULL;
        }
        pos++;
        if (size - pos < rgb_bytes) {
            error_setg(errp, "sensor-image: truncated P6 payload");
            return NULL;
        }
        if (maxv == 255) {
            memcpy(rgb, data + pos, rgb_bytes);
        } else {
            for (size_t i = 0; i < rgb_bytes; i++) {
                rgb[i] = (uint8_t)(((unsigned)data[pos + i] * 255 + maxv / 2) / maxv);
            }
        }
    } else {
        for (size_t i = 0; i < rgb_bytes; i++) {
            unsigned long v;
            if (!z63_ppm_next_token(data, size, &pos, tok, sizeof(tok)) ||
                qemu_strtoul(tok, NULL, 10, &v) || v > maxv) {
                error_setg(errp, "sensor-image: truncated or invalid P3 sample");
                return NULL;
            }
            rgb[i] = (maxv == 255) ? (uint8_t)v
                                   : (uint8_t)((v * 255 + maxv / 2) / maxv);
        }
    }
    return z63_sensor_rgb_to_raw(rgb, (unsigned)w, (unsigned)h, errp);
}

/* --- JPEG parser via libjpeg (already linked into z9lab) --- */
typedef struct Z63JpegDecErr {
    struct jpeg_error_mgr pub;
    jmp_buf jump;
    char msg[JMSG_LENGTH_MAX];
} Z63JpegDecErr;

static void z63_jpeg_dec_error_exit(j_common_ptr cinfo)
{
    Z63JpegDecErr *e = (Z63JpegDecErr *)cinfo->err;
    (*cinfo->err->format_message)(cinfo, e->msg);
    longjmp(e->jump, 1);
}

static NikonRawPixels *z63_sensor_load_jpeg(const uint8_t *data, size_t size,
                                            Error **errp)
{
    struct jpeg_decompress_struct cinfo;
    Z63JpegDecErr jerr;
    uint8_t *volatile rgb = NULL;

    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = z63_jpeg_dec_error_exit;
    jerr.msg[0] = '\0';

    if (setjmp(jerr.jump)) {
        jpeg_destroy_decompress(&cinfo);
        g_free((void *)rgb);
        error_setg(errp, "sensor-image: JPEG decode error: %s", jerr.msg);
        return NULL;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, data, (unsigned long)size);
    jpeg_read_header(&cinfo, TRUE);
    cinfo.out_color_space = JCS_RGB;
    jpeg_start_decompress(&cinfo);

    unsigned w = cinfo.output_width;
    unsigned h = cinfo.output_height;
    if (!w || !h || cinfo.output_components != 3 ||
        w > NIKON_RAW_MAX_DIMENSION || h > NIKON_RAW_MAX_DIMENSION ||
        (uint64_t)w * h > NIKON_RAW_MAX_SAMPLES) {
        jpeg_destroy_decompress(&cinfo);
        error_setg(errp, "sensor-image: invalid JPEG dimensions %ux%u", w, h);
        return NULL;
    }

    rgb = g_malloc((size_t)w * h * 3);
    while (cinfo.output_scanline < h) {
        JSAMPROW row = rgb + (size_t)cinfo.output_scanline * w * 3;
        jpeg_read_scanlines(&cinfo, &row, 1);
    }
    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);

    NikonRawPixels *p = z63_sensor_rgb_to_raw(rgb, w, h, errp);
    g_free((void *)rgb);
    return p;
}

/* --- Minimal PNG parser (8-bit Gray/RGB/RGBA non-interlaced, zlib IDAT) --- */
static uint8_t z63_png_paeth(uint8_t a, uint8_t b, uint8_t c)
{
    int p = (int)a + (int)b - (int)c;
    int pa = abs(p - (int)a);
    int pb = abs(p - (int)b);
    int pc = abs(p - (int)c);
    if (pa <= pb && pa <= pc) {
        return a;
    }
    return (pb <= pc) ? b : c;
}

static NikonRawPixels *z63_sensor_load_png(const uint8_t *data, size_t size,
                                           Error **errp)
{
    static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a };
    if (size < 33 || memcmp(data, sig, 8) != 0) {
        error_setg(errp, "sensor-image: invalid PNG signature");
        return NULL;
    }

    unsigned w = 0, h = 0;
    uint8_t bit_depth = 0, color_type = 0, interlace = 0;
    bool have_ihdr = false;
    GByteArray *idat = g_byte_array_new();
    size_t pos = 8;

    while (pos + 12 <= size) {
        uint32_t clen = ldl_be_p(data + pos);
        const uint8_t *ctype = data + pos + 4;
        pos += 8;
        if (clen > size - pos - 4) {
            g_byte_array_free(idat, TRUE);
            error_setg(errp, "sensor-image: truncated PNG chunk");
            return NULL;
        }
        if (memcmp(ctype, "IHDR", 4) == 0 && clen == 13) {
            w = ldl_be_p(data + pos);
            h = ldl_be_p(data + pos + 4);
            bit_depth = data[pos + 8];
            color_type = data[pos + 9];
            interlace = data[pos + 12];
            have_ihdr = true;
        } else if (memcmp(ctype, "IDAT", 4) == 0) {
            g_byte_array_append(idat, data + pos, clen);
        } else if (memcmp(ctype, "IEND", 4) == 0) {
            break;
        }
        pos += clen + 4;
    }

    if (!have_ihdr || !w || !h || bit_depth != 8 || interlace != 0 ||
        (color_type != 0 && color_type != 2 && color_type != 6) ||
        w > NIKON_RAW_MAX_DIMENSION || h > NIKON_RAW_MAX_DIMENSION ||
        (uint64_t)w * h > NIKON_RAW_MAX_SAMPLES || idat->len == 0) {
        g_byte_array_free(idat, TRUE);
        error_setg(errp, "sensor-image: unsupported PNG (need 8-bit non-interlaced Gray/RGB/RGBA)");
        return NULL;
    }

    unsigned bpp = (color_type == 0) ? 1 : (color_type == 2) ? 3 : 4;
    size_t stride = (size_t)w * bpp;
    size_t raw_len = (size_t)h * (stride + 1);
    g_autofree uint8_t *raw = g_malloc(raw_len);
    uLongf dest_len = (uLongf)raw_len;

    int zrc = uncompress(raw, &dest_len, idat->data, (uLong)idat->len);
    g_byte_array_free(idat, TRUE);
    if (zrc != Z_OK || dest_len != raw_len) {
        error_setg(errp, "sensor-image: PNG zlib decompress failed (rc=%d)", zrc);
        return NULL;
    }

    g_autofree uint8_t *prev = g_malloc0(stride);
    g_autofree uint8_t *cur = g_malloc(stride);
    g_autofree uint8_t *rgb = g_malloc((size_t)w * h * 3);

    for (unsigned y = 0; y < h; y++) {
        const uint8_t *src = raw + (size_t)y * (stride + 1);
        uint8_t filt = src[0];
        src++;
        for (size_t i = 0; i < stride; i++) {
            uint8_t a = (i >= bpp) ? cur[i - bpp] : 0;
            uint8_t b = prev[i];
            uint8_t c = (i >= bpp) ? prev[i - bpp] : 0;
            switch (filt) {
            case 0: cur[i] = src[i]; break;
            case 1: cur[i] = (uint8_t)(src[i] + a); break;
            case 2: cur[i] = (uint8_t)(src[i] + b); break;
            case 3: cur[i] = (uint8_t)(src[i] + (((unsigned)a + b) >> 1)); break;
            case 4: cur[i] = (uint8_t)(src[i] + z63_png_paeth(a, b, c)); break;
            default:
                error_setg(errp, "sensor-image: invalid PNG filter %u", filt);
                return NULL;
            }
        }
        uint8_t *dst = rgb + (size_t)y * w * 3;
        if (bpp == 3) {
            memcpy(dst, cur, (size_t)w * 3);
        } else if (bpp == 4) {
            for (unsigned x = 0; x < w; x++) {
                dst[x * 3 + 0] = cur[x * 4 + 0];
                dst[x * 3 + 1] = cur[x * 4 + 1];
                dst[x * 3 + 2] = cur[x * 4 + 2];
            }
        } else {
            for (unsigned x = 0; x < w; x++) {
                dst[x * 3 + 0] = cur[x];
                dst[x * 3 + 1] = cur[x];
                dst[x * 3 + 2] = cur[x];
            }
        }
        memcpy(prev, cur, stride);
    }

    return z63_sensor_rgb_to_raw(rgb, w, h, errp);
}

/* --- NZ9RAW1 parser --- */
static NikonRawPixels *z63_sensor_load_nz9raw(const uint8_t *data, size_t size,
                                              Error **errp)
{
    if (size < 32 || memcmp(data, "NZ9RAW1\0", 8) != 0) {
        error_setg(errp, "sensor-image: invalid NZ9RAW1 header");
        return NULL;
    }
    unsigned w = ldl_le_p(data + 8), h = ldl_le_p(data + 12), bits = ldl_le_p(data + 16);
    unsigned cfa = ldl_le_p(data + 20), black = ldl_le_p(data + 24), white = ldl_le_p(data + 28);
    if (w < 60 || h < 24 || w > NIKON_RAW_MAX_DIMENSION ||
        h > NIKON_RAW_MAX_DIMENSION || ((w | h) & 1) ||
        !bits || bits > 16 || cfa || black >= white || white >= (1U << bits) ||
        (uint64_t)w * h > NIKON_RAW_MAX_SAMPLES ||
        size != 32 + (uint64_t)w * h * 2) {
        error_setg(errp, "sensor-image: invalid NZ9RAW1 geometry or size");
        return NULL;
    }
    NikonRawPixels *p = nikon_raw_pixels_new(data + 32, w, h, black, white);
    if (!p) {
        error_setg(errp, "sensor-image: failed to construct NZ9RAW1 NikonRawPixels");
    }
    return p;
}

static NikonRawPixels *z63_sensor_load_one_file(const char *path,
                                                char **fmt_out,
                                                Error **errp)
{
    g_autofree gchar *buf = NULL;
    gsize size = 0;
    GError *gerr = NULL;

    if (!g_file_get_contents(path, &buf, &size, &gerr)) {
        error_setg(errp, "sensor-image: cannot read '%s': %s",
                   path, gerr ? gerr->message : "io error");
        g_clear_error(&gerr);
        return NULL;
    }
    const uint8_t *u = (const uint8_t *)buf;
    NikonRawPixels *p = NULL;
    const char *fmt = "unknown";

    if (size >= 32 && memcmp(u, "NZ9RAW1\0", 8) == 0) {
        fmt = "nz9raw1";
        p = z63_sensor_load_nz9raw(u, size, errp);
    } else if (size >= 8 && memcmp(u, "\x89PNG\r\n\x1a\n", 8) == 0) {
        fmt = "png";
        p = z63_sensor_load_png(u, size, errp);
    } else if (size >= 3 && u[0] == 0xff && u[1] == 0xd8) {
        fmt = "jpeg";
        p = z63_sensor_load_jpeg(u, size, errp);
    } else if (size >= 2 && u[0] == 'P' && (u[1] == '6' || u[1] == '3')) {
        fmt = (u[1] == '6') ? "ppm-p6" : "ppm-p3";
        p = z63_sensor_load_ppm(u, size, errp);
    } else {
        error_setg(errp, "sensor-image: unrecognized format for '%s' "
                   "(supported: PPM P6/P3, PNG, JPEG, NZ9RAW1)", path);
        return NULL;
    }
    if (p && fmt_out) {
        *fmt_out = g_strdup(fmt);
    }
    return p;
}

static void z63_sensor_recompute_stats(NikonZ9State *s, const NikonRawPixels *p)
{
    unsigned w = p->width, h = p->height;
    for (unsigned y = 0; y < 12; y++) {
        unsigned y0 = 2 * ((h / 2) * y / 12);
        unsigned y1 = 2 * ((h / 2) * (y + 1) / 12);
        for (unsigned x = 0; x < 30; x++) {
            unsigned x0 = 2 * ((w / 2) * x / 30);
            unsigned x1 = 2 * ((w / 2) * (x + 1) / 30);
            uint64_t sum = 0;
            uint64_t count = (uint64_t)(x1 - x0) * (y1 - y0);
            for (unsigned yy = y0; yy < y1; yy++) {
                for (unsigned xx = x0; xx < x1; xx++) {
                    sum += p->samples[(size_t)yy * w + xx];
                }
            }
            s->statistics_means[y][x] = count ? (sum + count / 2) / count : 0;
        }
    }
    s->statistics_source_samples = (uint64_t)w * h;
}

static void video_main_invalidate_cache(NikonZ9State *s)
{
    if (!s || !s->video_main) {
        return;
    }
    g_clear_pointer(&s->video_main->cache, g_free);
    s->video_main->cache_source = NULL;
    s->video_main->cache_crc = 0;
    for (unsigned p = 0; p < 2; p++) {
        g_clear_pointer(&s->video_main->packed_packet[p], g_free);
        s->video_main->packet_bytes[p] = 0;
    }
}

static void z63_sensor_invalidate_caches(NikonZ9State *s)
{
    for (unsigned ch = 0; ch < 3; ch++) {
        g_free(s->raw_pipeline_cache[ch]);
        s->raw_pipeline_cache[ch] = NULL;
    }
    s->raw_histogram_cache_valid = false;
    g_free(s->primary_d980_cache);
    s->primary_d980_cache = NULL;
    s->primary_d980_cache_width = 0;
    s->primary_d980_cache_height = 0;
    s->primary_d980_cache_stride = 0;
    s->primary_d980_cache_format = 0;
    g_free(s->video_raw_compressed);
    s->video_raw_compressed = NULL;
    s->video_raw_compressed_bytes = 0;
    g_clear_pointer(&s->engine1524_previous_luma, g_free);
    s->engine1524_previous_luma_size = 0;
    if (s->video_secondary_sensor_pixels) {
        if (!s->video_secondary_sensor_ready) {
            if (s->video_main &&
                s->video_main->cache_source == s->video_secondary_sensor_pixels) {
                video_main_invalidate_cache(s);
            }
            nikon_raw_pixels_free(s->video_secondary_sensor_pixels);
            s->video_secondary_sensor_pixels = NULL;
            g_clear_pointer(&s->video_secondary_sensor_sha256, g_free);
            s->video_secondary_sensor_dirty = false;
        } else {
            s->video_secondary_sensor_dirty = true;
        }
    }
    /* Keep video_raw_decoded_packet + video_main cache bound to live video_raw_pixels
     * while already-queued DRAM ring packets drain (video_raw_decode verifies full
     * payload memcmp and invalidates video_main the instant the new scene arrives).
     * Always invalidate video_main if it referenced the just-replaced raw_pixels. */
    if (s->video_main &&
        s->video_main->cache_source != s->video_raw_pixels &&
        s->video_main->cache_source != s->video_secondary_sensor_pixels) {
        video_main_invalidate_cache(s);
    }
}

static int z63_sensor_cmp_str(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static bool z63_sensor_has_image_ext(const char *name)
{
    return g_str_has_suffix(name, ".ppm") || g_str_has_suffix(name, ".PPM") ||
           g_str_has_suffix(name, ".png") || g_str_has_suffix(name, ".PNG") ||
           g_str_has_suffix(name, ".jpg") || g_str_has_suffix(name, ".JPG") ||
           g_str_has_suffix(name, ".jpeg") || g_str_has_suffix(name, ".JPEG") ||
           g_str_has_suffix(name, ".raw") || g_str_has_suffix(name, ".RAW");
}

static bool z63_sensor_feed_apply(NikonZ9State *s, const char *spec,
                                  Error **errp)
{
    if (!spec || !*spec) {
        error_setg(errp, "sensor-image: empty specification");
        return false;
    }

    bool focus_prefix = g_str_has_prefix(spec, "focus:");
    g_autofree char *work = g_strdup(focus_prefix ? spec + 6 : spec);
    unsigned stride = Z63_SENSOR_FEED_DEFAULT_STRIDE;
    char *at = strrchr(work, '@');
    if (at && at[1]) {
        unsigned long parsed = 0;
        if (!qemu_strtoul(at + 1, NULL, 10, &parsed) && parsed >= 1 && parsed <= 1000) {
            stride = (unsigned)parsed;
            *at = '\0';
        }
    }

    GPtrArray *paths = g_ptr_array_new_with_free_func(g_free);
    if (g_file_test(work, G_FILE_TEST_IS_DIR)) {
        GDir *dir = g_dir_open(work, 0, NULL);
        if (!dir) {
            g_ptr_array_free(paths, TRUE);
            error_setg(errp, "sensor-image: cannot open directory '%s'", work);
            return false;
        }
        const char *entry;
        while ((entry = g_dir_read_name(dir)) != NULL) {
            if (z63_sensor_has_image_ext(entry)) {
                g_ptr_array_add(paths, g_build_filename(work, entry, NULL));
            }
        }
        g_dir_close(dir);
        g_ptr_array_sort(paths, z63_sensor_cmp_str);
    } else {
        g_auto(GStrv) parts = g_strsplit_set(work, ",;", -1);
        for (char **it = parts; *it; it++) {
            g_strstrip(*it);
            if (**it) {
                g_ptr_array_add(paths, g_strdup(*it));
            }
        }
    }

    if (paths->len == 0) {
        g_ptr_array_free(paths, TRUE);
        error_setg(errp, "sensor-image: no image files found for '%s'", spec);
        return false;
    }
    if (paths->len > Z63_SENSOR_FEED_MAX_FRAMES) {
        g_ptr_array_set_size(paths, Z63_SENSOR_FEED_MAX_FRAMES);
    }

    Z63SensorFeed *nf = g_new0(Z63SensorFeed, 1);
    nf->spec = g_strdup(spec);
    nf->frames = g_new0(NikonRawPixels *, paths->len);
    nf->formats = g_new0(char *, paths->len);
    nf->stride = stride;

    for (unsigned i = 0; i < paths->len; i++) {
        const char *p = g_ptr_array_index(paths, i);
        char *fmt = NULL;
        NikonRawPixels *px = z63_sensor_load_one_file(p, &fmt, errp);
        if (!px) {
            z63_sensor_feed_free(nf);
            g_ptr_array_free(paths, TRUE);
            return false;
        }
        nf->frames[nf->count] = px;
        nf->formats[nf->count] = fmt;
        nf->count++;
    }
    g_ptr_array_free(paths, TRUE);

    uint64_t prev_swaps = s->sensor_feed ? s->sensor_feed->swaps : 0;
    uint64_t prev_advances = s->sensor_feed ? s->sensor_feed->advances : 0;
    uint64_t prev_focus_swaps = s->sensor_feed ? s->sensor_feed->focus_swaps : 0;
    bool prev_focus_linked = s->sensor_feed ? s->sensor_feed->focus_linked : false;
    nf->swaps = prev_swaps + 1;
    nf->advances = prev_advances;
    nf->focus_swaps = prev_focus_swaps;
    nf->focus_linked = focus_prefix || prev_focus_linked;

    if (!s->raw_pixels_from_feed && s->raw_pixels) {
        nikon_raw_pixels_free(s->raw_pixels);
    }
    z63_sensor_feed_free(s->sensor_feed);
    s->sensor_feed = nf;
    s->raw_pixels = nf->frames[0];
    s->raw_pixels_from_feed = true;
    nf->last_sharpness = z63_sensor_feed_compute_sharpness(s->raw_pixels);
    s->af_contrast_metric = (uint32_t)CLAMP(lrint(nf->last_sharpness * 16.0), 0, 0x0fffffff);

    g_free(s->statistics_raw_path);
    s->statistics_raw_path = g_strdup(spec);
    z63_sensor_recompute_stats(s, s->raw_pixels);
    z63_sensor_invalidate_caches(s);

    error_report("Z63_SENSOR_FEED: loaded %u frame(s) from '%s' "
                 "(%ux%u fmt=%s stride=%u swaps=%" PRIu64 ")",
                 nf->count, nf->spec, s->raw_pixels->width,
                 s->raw_pixels->height, nf->formats[0], nf->stride, nf->swaps);
    return true;
}

static void z63_sensor_feed_tick(NikonZ9State *s)
{
    Z63SensorFeed *f = s->sensor_feed;
    if (!f || f->count <= 1 || f->focus_linked) {
        return;
    }
    if (++f->tick_mod < f->stride) {
        return;
    }
    f->tick_mod = 0;
    f->current = (f->current + 1) % f->count;
    f->advances++;
    s->raw_pixels = f->frames[f->current];
    z63_sensor_recompute_stats(s, s->raw_pixels);
    z63_sensor_invalidate_caches(s);
}

static double z63_sensor_feed_select_by_focus(NikonZ9State *s,
                                              int32_t focus_pos,
                                              int32_t focus_max,
                                              uint32_t *out_idx,
                                              uint32_t *out_count)
{
    Z63SensorFeed *f = s->sensor_feed;
    if (!f || f->count == 0) {
        if (out_idx) {
            *out_idx = 0;
        }
        if (out_count) {
            *out_count = s->raw_pixels ? 1U : 0U;
        }
        double sh = z63_sensor_feed_compute_sharpness(s->raw_pixels);
        s->af_contrast_metric = (uint32_t)CLAMP(lrint(sh * 16.0), 0, 0x0fffffff);
        return sh;
    }
    if (focus_max < 1) {
        focus_max = 1;
    }
    int32_t clamped = CLAMP(focus_pos, 0, focus_max);
    unsigned idx = (f->count > 1)
        ? (unsigned)CLAMP(lrint((double)clamped * (double)(f->count - 1) / (double)focus_max),
                          0, (long)(f->count - 1))
        : 0;
    if (idx != f->current || s->raw_pixels != f->frames[idx]) {
        f->current = idx;
        f->focus_swaps++;
        s->raw_pixels = f->frames[idx];
        z63_sensor_recompute_stats(s, s->raw_pixels);
        z63_sensor_invalidate_caches(s);
    }
    f->last_sharpness = z63_sensor_feed_compute_sharpness(s->raw_pixels);
    s->af_contrast_metric = (uint32_t)CLAMP(lrint(f->last_sharpness * 16.0), 0, 0x0fffffff);
    if (out_idx) {
        *out_idx = f->current;
    }
    if (out_count) {
        *out_count = f->count;
    }
    return f->last_sharpness;
}

static char *z63_sensor_feed_status_json(NikonZ9State *s)
{
    Z63SensorFeed *f = s->sensor_feed;
    unsigned w = s->raw_pixels ? s->raw_pixels->width : 0;
    unsigned h = s->raw_pixels ? s->raw_pixels->height : 0;
    if (!f) {
        g_autofree char *esc = g_strescape(s->statistics_raw_path ?: "", NULL);
        return g_strdup_printf(
            "{\"active\":false,\"spec\":\"%s\",\"frames\":%u,\"current\":0,"
            "\"width\":%u,\"height\":%u,\"format\":\"nz9raw1\","
            "\"stride\":0,\"swaps\":0,\"advances\":0,"
            "\"focus_linked\":false,\"sharpness\":%.2f,\"focus_swaps\":0}",
            esc, s->raw_pixels ? 1U : 0U, w, h,
            z63_sensor_feed_compute_sharpness(s->raw_pixels));
    }
    g_autofree char *esc = g_strescape(f->spec ?: "", NULL);
    return g_strdup_printf(
        "{\"active\":true,\"spec\":\"%s\",\"frames\":%u,\"current\":%u,"
        "\"width\":%u,\"height\":%u,\"format\":\"%s\","
        "\"stride\":%u,\"swaps\":%" PRIu64 ",\"advances\":%" PRIu64 ","
        "\"focus_linked\":%s,\"sharpness\":%.2f,\"focus_swaps\":%" PRIu64 "}",
        esc, f->count, f->current, w, h,
        f->formats[f->current] ?: "unknown",
        f->stride, f->swaps, f->advances,
        f->focus_linked ? "true" : "false",
        f->last_sharpness, f->focus_swaps);
}

#endif /* HW_ARM_NIKON_Z63_SENSOR_FEED_H */
