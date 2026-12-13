/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 RdWing */
/* Nikon 14-bit lossless output for the observed Z8 C3.11 F0 profile.
 * This encodes a guest-produced packed Bayer buffer. It does not implement
 * the physical codec, its timing, lossy modes, HE or HE*.
 * Format reference: LibRaw's nikon_load_raw in src/decoders/decoders_dcraw.cpp
 * (https://github.com/LibRaw/LibRaw). The canonical code lengths and category
 * ordering below describe the 14-bit lossless bitstream format.
 */
#ifndef NIKON_Z8_LOSSLESS_H
#define NIKON_Z8_LOSSLESS_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef struct NikonZ8DiffCode {
    uint32_t bits;
    uint32_t len;
} NikonZ8DiffCode;

/* Input rows contain four little-endian 14-bit samples per seven bytes.
 * Row padding is ignored. Output is a continuous MSB-first Huffman stream.
 * The four predictors must match the NEF's F0 linearization metadata.
 * A failure leaves *written=0; callers must not DMA partial output or raise
 * completion. Input/output buffers must not overlap.
 */
static bool nikon_z8_lossless14_encode(const uint8_t *input, size_t input_size,
    unsigned width, unsigned height, unsigned stride, const uint16_t seeds[4],
    uint8_t *output, size_t capacity, size_t *written)
{
    static const unsigned counts[16] = {0, 1, 4, 2, 2, 3, 1, 2};
    static const unsigned categories[15] =
        {7, 6, 8, 5, 9, 4, 10, 3, 11, 12, 2, 0, 1, 13, 14};
    static NikonZ8DiffCode diff_lut[32767]; /* difference in [-16383, +16383] */
    static bool lut_ready;
    int vertical[2][2];

    if (!written) {
        return false;
    }
    *written = 0;
    if (!input || !output || !seeds || !width || !height || (width & 3) ||
        width > 16384 || height > 16384 || stride < width * 7 / 4 ||
        height > input_size / stride) {
        return false;
    }
    for (unsigned i = 0; i < 4; i++) {
        if (seeds[i] > 16383) {
            return false;
        }
        vertical[i / 2][i % 2] = seeds[i];
    }
    if (!__atomic_load_n(&lut_ready, __ATOMIC_ACQUIRE)) {
        unsigned codes[15] = {0}, lengths[15] = {0};
        unsigned code = 0, index = 0;
        for (unsigned n = 1; n <= 16; n++) {
            for (unsigned j = 0; j < counts[n - 1]; j++) {
                unsigned category = categories[index++];
                codes[category] = code++;
                lengths[category] = n;
            }
            code <<= 1;
        }
        for (int diff = -16383; diff <= 16383; diff++) {
            unsigned mag = diff < 0 ? (unsigned)(-diff) : (unsigned)diff;
            unsigned bits = mag ? (32U - (unsigned)__builtin_clz(mag)) : 0U;
            uint32_t combined = codes[bits];
            if (bits) {
                unsigned payload = diff < 0 ?
                    ((unsigned)(diff - 1) & ((1U << bits) - 1U)) :
                    (unsigned)diff;
                combined = (combined << bits) | payload;
            }
            diff_lut[diff + 16383].bits = combined;
            diff_lut[diff + 16383].len = lengths[bits] + bits;
        }
        __atomic_store_n(&lut_ready, true, __ATOMIC_RELEASE);
    }

    uint64_t acc = 0;
    unsigned held = 0;
    size_t used = 0;
    const uint8_t *input_end = input + input_size;

    for (unsigned y = 0; y < height; y++) {
        const uint8_t *p = input + (size_t)y * stride;
        int *vrow = vertical[y & 1];
        int h0 = 0, h1 = 0;

        for (unsigned x = 0; x < width; x += 4, p += 7) {
            uint64_t packed;
            if ((size_t)(input_end - p) >= 8) {
                memcpy(&packed, p, 8);
            } else {
                packed = 0;
                for (unsigned i = 0; i < 7; i++) {
                    packed |= (uint64_t)p[i] << (8 * i);
                }
            }
            int s0 = (int)(packed & 16383U);
            int s1 = (int)((packed >> 14) & 16383U);
            int s2 = (int)((packed >> 28) & 16383U);
            int s3 = (int)((packed >> 42) & 16383U);

            int p0, p1;
            if (x == 0) {
                p0 = vrow[0];
                p1 = vrow[1];
                vrow[0] = s0;
                vrow[1] = s1;
            } else {
                p0 = h0;
                p1 = h1;
            }
            h0 = s2;
            h1 = s3;

            const NikonZ8DiffCode e0 = diff_lut[s0 - p0 + 16383];
            acc = (acc << e0.len) | e0.bits;
            held += e0.len;
            if (held >= 32) {
                if (used + 4 <= capacity) {
                    held -= 32;
                    uint32_t w = __builtin_bswap32((uint32_t)(acc >> held));
                    memcpy(output + used, &w, 4);
                    used += 4;
                } else {
                    while (held >= 8) {
                        if (used == capacity) { return false; }
                        held -= 8;
                        output[used++] = (uint8_t)(acc >> held);
                    }
                }
            }

            const NikonZ8DiffCode e1 = diff_lut[s1 - p1 + 16383];
            acc = (acc << e1.len) | e1.bits;
            held += e1.len;
            if (held >= 32) {
                if (used + 4 <= capacity) {
                    held -= 32;
                    uint32_t w = __builtin_bswap32((uint32_t)(acc >> held));
                    memcpy(output + used, &w, 4);
                    used += 4;
                } else {
                    while (held >= 8) {
                        if (used == capacity) { return false; }
                        held -= 8;
                        output[used++] = (uint8_t)(acc >> held);
                    }
                }
            }

            const NikonZ8DiffCode e2 = diff_lut[s2 - s0 + 16383];
            acc = (acc << e2.len) | e2.bits;
            held += e2.len;
            if (held >= 32) {
                if (used + 4 <= capacity) {
                    held -= 32;
                    uint32_t w = __builtin_bswap32((uint32_t)(acc >> held));
                    memcpy(output + used, &w, 4);
                    used += 4;
                } else {
                    while (held >= 8) {
                        if (used == capacity) { return false; }
                        held -= 8;
                        output[used++] = (uint8_t)(acc >> held);
                    }
                }
            }

            const NikonZ8DiffCode e3 = diff_lut[s3 - s1 + 16383];
            acc = (acc << e3.len) | e3.bits;
            held += e3.len;
            if (held >= 32) {
                if (used + 4 <= capacity) {
                    held -= 32;
                    uint32_t w = __builtin_bswap32((uint32_t)(acc >> held));
                    memcpy(output + used, &w, 4);
                    used += 4;
                } else {
                    while (held >= 8) {
                        if (used == capacity) { return false; }
                        held -= 8;
                        output[used++] = (uint8_t)(acc >> held);
                    }
                }
            }
        }
    }
    while (held >= 8) {
        if (used == capacity) {
            return false;
        }
        held -= 8;
        output[used++] = (uint8_t)(acc >> held);
    }
    if (held) {
        if (used == capacity) {
            return false;
        }
        uint64_t mask = (1ULL << held) - 1ULL;
        output[used++] = (uint8_t)((acc & mask) << (8 - held));
    }
    /* Bounded reader lookahead after the final sample, outside image data. */
    if (used + 4 > capacity) {
        return false;
    }
    output[used++] = 0;
    output[used++] = 0;
    output[used++] = 0;
    output[used++] = 0;
    /* LibRaw recognizes uncompressed Nikon data by its exact padded size.
     * Avoid that ambiguous size even when a compressed stream lands on it. */
    size_t packed_size = (size_t)((width * 7 / 4 + 15) & ~15U) * height;
    if (used == packed_size) {
        if (used == capacity) {
            return false;
        }
        output[used++] = 0;
    }
    *written = used;
    return true;
}
#endif
