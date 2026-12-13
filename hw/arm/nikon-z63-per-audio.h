/*
 * Nikon Z 6III peripheral-audio input seam (DRAFT).
 *
 * Functional boundary only: the caller declares the RAM aperture.  There is
 * no fallback to a default NoC or image window.  A complete stereo LE32
 * block is converted to packed 24-bit little-endian LPCM after bounds and
 * readback checks pass.
 */
#ifndef HW_ARM_NIKON_Z63_PER_AUDIO_H
#define HW_ARM_NIKON_Z63_PER_AUDIO_H

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "system/address-spaces.h"
#include "system/memory.h"

/* DECLARED, device_model=synthetic; disabled until explicitly configured. */
#define Z63_PER_AUDIO_BUDGET (16u * 1024u * 1024u)

#define Z63_PER_AUDIO_RATE_HZ       48000u
#define Z63_PER_AUDIO_BITS          24u
#define Z63_PER_AUDIO_CHANNELS      2u
#define Z63_PER_AUDIO_INPUT_BYTES   8u
#define Z63_PER_AUDIO_FRAME_BYTES   6u

typedef struct Z63PerAudio {
    bool configured;
    bool enabled;
    bool realized;
    hwaddr aperture_base;
    uint64_t aperture_size;
    GByteArray *lpcm;
    uint64_t blocks;
    uint64_t frames;
    uint64_t bytes_read;
    uint64_t rejected;
} Z63PerAudio;

static bool z63_per_audio_configure(Z63PerAudio *a, hwaddr base,
                                    uint64_t size, bool enable)
{
    if (!a || a->realized || !size || base + size < base) {
        return false;
    }
    a->configured = true;
    a->aperture_base = base;
    a->aperture_size = size;
    a->enabled = enable;
    if (!a->lpcm) {
        a->lpcm = g_byte_array_new();
    }
    return true;
}

static void z63_per_audio_realize(Z63PerAudio *a)
{
    if (a && a->configured) {
        a->realized = true;
    }
}

static void z63_per_audio_reset(Z63PerAudio *a)
{
    if (!a) {
        return;
    }
    if (a->lpcm) {
        g_byte_array_set_size(a->lpcm, 0);
    }
    a->blocks = a->frames = a->bytes_read = a->rejected = 0;
}

/*
 * local is relative to the declared aperture.  The input words are signed
 * LE32 containers whose significant sample bits occupy bits 0..23.
 * This packing is DECLARED, not inferred from Z8 S32 host output.
 * Caller owns descriptor/phase validation and may ACK only after true.
 */
static bool z63_per_audio_consume_le32(Z63PerAudio *a, uint64_t local,
                                       uint32_t frames)
{
    uint64_t input_bytes;
    g_autofree uint8_t *in = NULL;

    if (!a || !a->realized || !a->enabled || !a->lpcm || !frames) {
        if (a) {
            a->rejected++;
        }
        return false;
    }
    input_bytes = (uint64_t)frames * Z63_PER_AUDIO_INPUT_BYTES;
    if ((local & 3) || local > a->aperture_size ||
        input_bytes > a->aperture_size - local ||
        frames > (Z63_PER_AUDIO_BUDGET - a->lpcm->len) / Z63_PER_AUDIO_FRAME_BYTES) {
        a->rejected++;
        return false;
    }
    /* Aperture is permission, not proof of RAM: never read MMIO/ROM. */
    MemoryRegionSection sec = memory_region_find(get_system_memory(),
                                                a->aperture_base + local,
                                                input_bytes);
    bool backed = sec.mr && memory_region_is_ram(sec.mr) &&
                  int128_get64(sec.size) == input_bytes;
    if (sec.mr) {
        memory_region_unref(sec.mr);
    }
    if (!backed) {
        a->rejected++;
        return false;
    }
    in = g_try_malloc(input_bytes);
    if (!in || address_space_read(&address_space_memory,
                                  a->aperture_base + local,
                                  MEMTXATTRS_UNSPECIFIED, in,
                                  input_bytes) != MEMTX_OK) {
        a->rejected++;
        return false;
    }
    for (uint32_t n = 0; n < frames; n++) {
        uint32_t left = ldl_le_p(in + n * 8u);
        uint32_t right = ldl_le_p(in + n * 8u + 4u);
        uint8_t packed[Z63_PER_AUDIO_FRAME_BYTES] = {
            left & 0xffu, (left >> 8) & 0xffu, (left >> 16) & 0xffu,
            right & 0xffu, (right >> 8) & 0xffu, (right >> 16) & 0xffu,
        };
        g_byte_array_append(a->lpcm, packed, sizeof(packed));
    }
    a->blocks++;
    a->frames += frames;
    a->bytes_read += input_bytes;
    return true;
}

static bool z63_per_audio_export_wav(Z63PerAudio *a, const char *path)
{
    FILE *fp;
    uint32_t data_bytes, riff_size;
    uint8_t hdr[44];

    if (!a || !a->lpcm || !path || !*path) {
        return false;
    }
    data_bytes = a->lpcm->len;
    riff_size = 36u + data_bytes;
    memcpy(hdr + 0, "RIFF", 4);
    stl_le_p(hdr + 4, riff_size);
    memcpy(hdr + 8, "WAVE", 4);
    memcpy(hdr + 12, "fmt ", 4);
    stl_le_p(hdr + 16, 16u);
    stw_le_p(hdr + 20, 1u); /* PCM */
    stw_le_p(hdr + 22, Z63_PER_AUDIO_CHANNELS);
    stl_le_p(hdr + 24, Z63_PER_AUDIO_RATE_HZ);
    stl_le_p(hdr + 28, Z63_PER_AUDIO_RATE_HZ * Z63_PER_AUDIO_FRAME_BYTES);
    stw_le_p(hdr + 32, Z63_PER_AUDIO_FRAME_BYTES);
    stw_le_p(hdr + 34, Z63_PER_AUDIO_BITS);
    memcpy(hdr + 36, "data", 4);
    stl_le_p(hdr + 40, data_bytes);

    fp = fopen(path, "wb");
    if (!fp) {
        return false;
    }
    bool ok = fwrite(hdr, 1, sizeof(hdr), fp) == sizeof(hdr);
    if (ok && data_bytes > 0) {
        ok = fwrite(a->lpcm->data, 1, data_bytes, fp) == data_bytes;
    }
    fclose(fp);
    return ok;
}

static void z63_per_audio_destroy(Z63PerAudio *a)
{
    if (a) {
        g_clear_pointer(&a->lpcm, g_byte_array_unref);
    }
}

#endif /* HW_ARM_NIKON_Z63_PER_AUDIO_H */
