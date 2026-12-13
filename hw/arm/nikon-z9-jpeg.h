/* SPDX-License-Identifier: GPL-2.0-or-later */
/* WonderLantern functional JPEG backend, independent of camera firmware.
 * Input: bounded full-range NV16 RAM and explicit natural-order quantizers.
 * Output: actual baseline JPEG bytes; this helper emits no device status.
 * Uses the separately installed open-source libjpeg-turbo C API. */
#ifndef WONDERLANTERN_NV16_JPEG_H
#define WONDERLANTERN_NV16_JPEG_H

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#include <jpeglib.h>

typedef struct WonderLanternJPEGError {
    struct jpeg_error_mgr api;
    jmp_buf jump;
} WonderLanternJPEGError;

typedef struct WonderLanternJPEGContext {
    struct jpeg_compress_struct codec;
    WonderLanternJPEGError error;
    unsigned char *output;
    unsigned long output_bytes;
    unsigned char *row;
    unsigned char *cb_buf;
    unsigned char *cr_buf;
} WonderLanternJPEGContext;

static void wonderlantern_jpeg_error(j_common_ptr codec)
{
    WonderLanternJPEGError *error = (WonderLanternJPEGError *)codec->err;
    longjmp(error->jump, 1);
}

static int wonderlantern_nv16_jpeg_encode_pass(const uint8_t *y,
                                               const uint8_t *uv,
                                               unsigned encoded_width,
                                               unsigned encoded_height,
                                               unsigned stride,
                                               const uint8_t quantizers[2][64],
                                               size_t capacity,
                                               unsigned scale_shift,
                                               boolean optimize_coding,
                                               unsigned char **output,
                                               size_t *output_bytes,
                                               int *over_capacity)
{
    *output = NULL;
    *output_bytes = 0;
    if (over_capacity) {
        *over_capacity = 0;
    }

    WonderLanternJPEGContext *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) {
        return 0;
    }
    ctx->codec.err = jpeg_std_error(&ctx->error.api);
    ctx->error.api.error_exit = wonderlantern_jpeg_error;
    if (setjmp(ctx->error.jump)) {
        jpeg_destroy_compress(&ctx->codec);
        free(ctx->row);
        free(ctx->cb_buf);
        free(ctx->cr_buf);
        free(ctx->output);
        free(ctx);
        return 0;
    }
    jpeg_create_compress(&ctx->codec);
    jpeg_mem_dest(&ctx->codec, &ctx->output, &ctx->output_bytes);
    ctx->codec.image_width = encoded_width;
    ctx->codec.image_height = encoded_height;
    ctx->codec.input_components = 3;
    ctx->codec.in_color_space = JCS_YCbCr;
    jpeg_set_defaults(&ctx->codec);
    ctx->codec.comp_info[0].h_samp_factor = 2;
    ctx->codec.comp_info[0].v_samp_factor = 1;
    for (unsigned component = 1; component < 3; component++) {
        ctx->codec.comp_info[component].h_samp_factor = 1;
        ctx->codec.comp_info[component].v_samp_factor = 1;
    }
    for (unsigned table = 0; table < 2; table++) {
        unsigned int values[64];
        for (unsigned at = 0; at < 64; at++) {
            values[at] = quantizers[table][at];
        }
        jpeg_add_quant_table(&ctx->codec, table, values, 100, TRUE);
    }
    ctx->codec.optimize_coding = optimize_coding;
    ctx->codec.dct_method = JDCT_ISLOW;

    /* Fast planar NV16 -> 4:2:2 raw DCT path: avoids RGB/YCbCr 3-byte
     * interleaving and skips libjpeg's internal 4:4:4->4:2:2 downsampler. */
    if (scale_shift == 0 && (encoded_width & 15U) == 0 &&
        (encoded_height & 7U) == 0 && stride >= encoded_width) {
        unsigned half_w = encoded_width >> 1;
        ctx->codec.raw_data_in = TRUE;
        ctx->cb_buf = malloc((size_t)half_w * DCTSIZE);
        ctx->cr_buf = malloc((size_t)half_w * DCTSIZE);
        if (!ctx->cb_buf || !ctx->cr_buf) {
            jpeg_destroy_compress(&ctx->codec);
            free(ctx->cb_buf);
            free(ctx->cr_buf);
            free(ctx->output);
            free(ctx);
            return 0;
        }
        jpeg_start_compress(&ctx->codec, TRUE);
        JSAMPROW y_ptrs[DCTSIZE], cb_ptrs[DCTSIZE], cr_ptrs[DCTSIZE];
        JSAMPARRAY planes[3] = { y_ptrs, cb_ptrs, cr_ptrs };
        for (unsigned row = 0; row < encoded_height; row += DCTSIZE) {
            for (unsigned r = 0; r < DCTSIZE; r++) {
                unsigned sr = (row + r < encoded_height) ? (row + r) : (encoded_height - 1);
                size_t base = (size_t)sr * stride;
                y_ptrs[r] = (JSAMPROW)(uintptr_t)(y + base);
                const uint8_t *uvr = uv + base;
                uint8_t *cbr = ctx->cb_buf + (size_t)r * half_w;
                uint8_t *crr = ctx->cr_buf + (size_t)r * half_w;
                for (unsigned k = 0; k < half_w; k++) {
                    cbr[k] = uvr[k * 2];
                    crr[k] = uvr[k * 2 + 1];
                }
                cb_ptrs[r] = cbr;
                cr_ptrs[r] = crr;
            }
            jpeg_write_raw_data(&ctx->codec, planes, DCTSIZE);
        }
        jpeg_finish_compress(&ctx->codec);
        jpeg_destroy_compress(&ctx->codec);
        free(ctx->cb_buf);
        free(ctx->cr_buf);
        ctx->cb_buf = NULL;
        ctx->cr_buf = NULL;
    } else {
        ctx->row = malloc((size_t)encoded_width * 3);
        if (!ctx->row) {
            jpeg_destroy_compress(&ctx->codec);
            free(ctx->output);
            free(ctx);
            return 0;
        }
        jpeg_start_compress(&ctx->codec, TRUE);
        while (ctx->codec.next_scanline < ctx->codec.image_height) {
            size_t base = ((size_t)ctx->codec.next_scanline << scale_shift) * stride;
            const uint8_t *yr = y + base;
            const uint8_t *uvr = uv + base;
            unsigned char *dst = ctx->row;
            if (scale_shift == 0) {
                unsigned pairs = encoded_width >> 1;
                for (unsigned k = 0; k < pairs; k++) {
                    uint8_t u = uvr[k * 2];
                    uint8_t v = uvr[k * 2 + 1];
                    dst[0] = yr[k * 2];
                    dst[1] = u;
                    dst[2] = v;
                    dst[3] = yr[k * 2 + 1];
                    dst[4] = u;
                    dst[5] = v;
                    dst += 6;
                }
                if (encoded_width & 1U) {
                    unsigned x = encoded_width - 1;
                    dst[0] = yr[x];
                    dst[1] = uvr[x & ~1U];
                    dst[2] = uvr[(x & ~1U) + 1];
                }
            } else {
                for (unsigned x = 0; x < encoded_width; x++) {
                    unsigned source_x = x << scale_shift;
                    dst[x * 3] = yr[source_x];
                    dst[x * 3 + 1] = uvr[source_x & ~1u];
                    dst[x * 3 + 2] = uvr[(source_x & ~1u) + 1];
                }
            }
            JSAMPROW row = ctx->row;
            jpeg_write_scanlines(&ctx->codec, &row, 1);
        }
        jpeg_finish_compress(&ctx->codec);
        jpeg_destroy_compress(&ctx->codec);
        free(ctx->row);
        ctx->row = NULL;
    }

    if (ctx->output_bytes > capacity) {
        if (over_capacity) {
            *over_capacity = 1;
        }
        free(ctx->output);
        free(ctx);
        return 0;
    }
    *output = ctx->output;
    *output_bytes = ctx->output_bytes;
    free(ctx);
    return 1;
}

/* Caller owns the returned malloc buffer; failure returns no partial bytes.
 * Both full input planes and the maximum output size must be explicit. */
static int wonderlantern_nv16_jpeg_scaled(const uint8_t *y, size_t y_bytes,
                                  const uint8_t *uv, size_t uv_bytes,
                                  unsigned width, unsigned height, unsigned stride,
                                  const uint8_t quantizers[2][64], size_t capacity,
                                  unsigned scale_shift,
                                  unsigned char **output, size_t *output_bytes)
{
    *output = NULL; *output_bytes = 0;
    if (!y || !uv || !quantizers || !width || !height || (width & 1) ||
        width > 16384 || height > 16384 || stride < width || stride > 32768 ||
        (size_t)stride * height > 64u * 1024u * 1024u ||
        y_bytes != (size_t)stride * height || uv_bytes != y_bytes ||
        !capacity || capacity > 128u * 1024u * 1024u || scale_shift > 2 ||
        !(width >> scale_shift) || !(height >> scale_shift)) { return 0; }
    unsigned encoded_width = width >> scale_shift;
    unsigned encoded_height = height >> scale_shift;
    for (unsigned table = 0; table < 2; table++) {
        for (unsigned at = 0; at < 64; at++) {
            if (!quantizers[table][at]) { return 0; }
        }
    }

    /* Keep optimize_coding=TRUE so output JPEG stays compact (smaller
     * CFexpress write payload) while raw_data_in skips RGB/YCbCr interleave
     * and 4:4:4->4:2:2 downsampling. */
    return wonderlantern_nv16_jpeg_encode_pass(y, uv, encoded_width,
                                               encoded_height, stride,
                                               quantizers, capacity,
                                               scale_shift, TRUE,
                                               output, output_bytes, NULL);
}

static int wonderlantern_nv16_jpeg(const uint8_t *y, size_t y_bytes,
                                  const uint8_t *uv, size_t uv_bytes,
                                  unsigned width, unsigned height, unsigned stride,
                                  const uint8_t quantizers[2][64], size_t capacity,
                                  unsigned char **output, size_t *output_bytes)
{
    return wonderlantern_nv16_jpeg_scaled(y, y_bytes, uv, uv_bytes, width, height,
        stride, quantizers, capacity, 0, output, output_bytes);
}

#endif
