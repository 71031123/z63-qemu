/*
 * Nikon Z 6III bounded QuickTime/MOV mux seam (DRAFT).
 *
 * The output layout is ftyp + mdat(video, audio) + moov.  The video sample
 * entry is apch, matching the ProRes sample-description context in the
 * NLoader-apps/prores donor.  Audio is lpcm, 48 kHz, two channels, packed
 * 24-bit little endian.  This module does not encode video or audio.
 */
#ifndef HW_ARM_NIKON_Z63_MOVMUX_H
#define HW_ARM_NIKON_Z63_MOVMUX_H

#include "qemu/osdep.h"
#include "hw/arm/nikon-z63-per-audio.h"

#define Z63_MOVMUX_BUDGET (64u * 1024u * 1024u)
#define Z63_MOVMUX_MAX_SAMPLES 65536u

#define Z63_MOVMUX_TIMESCALE          90000u
#define Z63_MOVMUX_DEFAULT_WIDTH      3840u
#define Z63_MOVMUX_DEFAULT_HEIGHT     2160u
#define Z63_MOVMUX_DEFAULT_FRAME_DUR  3003u

typedef struct Z63MovMux {
    GByteArray *video;
    GByteArray *audio;
    GArray *video_sizes;
    uint32_t width;
    uint32_t height;
    uint32_t frame_duration;
    uint64_t audio_frames;
} Z63MovMux;

static void z63_movmux_u16(GByteArray *b, uint16_t v)
{
    uint8_t p[2] = { v >> 8, v };
    g_byte_array_append(b, p, sizeof(p));
}

static void z63_movmux_u32(GByteArray *b, uint32_t v)
{
    uint8_t p[4] = { v >> 24, v >> 16, v >> 8, v };
    g_byte_array_append(b, p, sizeof(p));
}

static void z63_movmux_u64(GByteArray *b, uint64_t v)
{
    z63_movmux_u32(b, v >> 32);
    z63_movmux_u32(b, v);
}

static void z63_movmux_zeros(GByteArray *b, size_t n)
{
    gsize old = b->len;
    g_byte_array_set_size(b, old + n);
    memset(b->data + old, 0, n);
}

static void z63_movmux_fourcc(GByteArray *b, const char type[4])
{
    g_byte_array_append(b, (const uint8_t *)type, 4);
}

static gsize z63_movmux_box_begin(GByteArray *b, const char type[4])
{
    gsize at = b->len;
    z63_movmux_u32(b, 0);
    z63_movmux_fourcc(b, type);
    return at;
}

static bool z63_movmux_box_end(GByteArray *b, gsize at)
{
    uint64_t size = b->len - at;
    if (size > UINT32_MAX) {
        return false;
    }
    stl_be_p(b->data + at, (uint32_t)size);
    return true;
}

static void z63_movmux_fullbox(GByteArray *b, uint32_t flags)
{
    z63_movmux_u32(b, flags & 0xffffffu);
}

static void z63_movmux_dinf(GByteArray *b)
{
    gsize dinf = z63_movmux_box_begin(b, "dinf");
    gsize dref = z63_movmux_box_begin(b, "dref");
    z63_movmux_fullbox(b, 0);
    z63_movmux_u32(b, 1);
    z63_movmux_u32(b, 12);
    z63_movmux_fourcc(b, "url ");
    z63_movmux_fullbox(b, 1);
    z63_movmux_box_end(b, dref);
    z63_movmux_box_end(b, dinf);
}

static void z63_movmux_stts(GByteArray *b, uint32_t count,
                            uint32_t duration)
{
    gsize at = z63_movmux_box_begin(b, "stts");
    z63_movmux_fullbox(b, 0);
    z63_movmux_u32(b, count ? 1 : 0);
    if (count) {
        z63_movmux_u32(b, count);
        z63_movmux_u32(b, duration);
    }
    z63_movmux_box_end(b, at);
}

static void z63_movmux_stsc(GByteArray *b, uint32_t samples)
{
    gsize at = z63_movmux_box_begin(b, "stsc");
    z63_movmux_fullbox(b, 0);
    z63_movmux_u32(b, samples ? 1 : 0);
    if (samples) {
        z63_movmux_u32(b, 1);
        z63_movmux_u32(b, samples);
        z63_movmux_u32(b, 1);
    }
    z63_movmux_box_end(b, at);
}

static void z63_movmux_stsz_video(GByteArray *b, const GArray *sizes)
{
    gsize at = z63_movmux_box_begin(b, "stsz");
    z63_movmux_fullbox(b, 0);
    z63_movmux_u32(b, 0);
    z63_movmux_u32(b, sizes->len);
    for (guint n = 0; n < sizes->len; n++) {
        z63_movmux_u32(b, g_array_index(sizes, uint32_t, n));
    }
    z63_movmux_box_end(b, at);
}

static void z63_movmux_stsz_audio(GByteArray *b, uint32_t frames)
{
    gsize at = z63_movmux_box_begin(b, "stsz");
    z63_movmux_fullbox(b, 0);
    z63_movmux_u32(b, Z63_PER_AUDIO_FRAME_BYTES);
    z63_movmux_u32(b, frames);
    z63_movmux_box_end(b, at);
}

static void z63_movmux_stco(GByteArray *b, uint32_t offset, bool present)
{
    gsize at = z63_movmux_box_begin(b, "stco");
    z63_movmux_fullbox(b, 0);
    z63_movmux_u32(b, present ? 1 : 0);
    if (present) {
        z63_movmux_u32(b, offset);
    }
    z63_movmux_box_end(b, at);
}

static void z63_movmux_video_sample_entry(GByteArray *b, uint32_t width,
                                          uint32_t height)
{
    gsize at = z63_movmux_box_begin(b, "apch");
    uint8_t compressor[32] = { 0 };

    z63_movmux_zeros(b, 6);
    z63_movmux_u16(b, 1);
    z63_movmux_u16(b, 0);
    z63_movmux_u16(b, 0);
    z63_movmux_u32(b, 0);
    z63_movmux_zeros(b, 8);
    z63_movmux_u16(b, width);
    z63_movmux_u16(b, height);
    z63_movmux_u32(b, 0x00480000);
    z63_movmux_u32(b, 0x00480000);
    z63_movmux_u32(b, 0);
    z63_movmux_u16(b, 1);
    compressor[0] = 12;
    memcpy(compressor + 1, "Apple ProRes", 12);
    g_byte_array_append(b, compressor, sizeof(compressor));
    z63_movmux_u16(b, 0x0018);
    z63_movmux_u16(b, 0xffff);
    z63_movmux_box_end(b, at);
}

static void z63_movmux_audio_sample_entry(GByteArray *b)
{
    gsize at = z63_movmux_box_begin(b, "lpcm");

    z63_movmux_zeros(b, 6);
    z63_movmux_u16(b, 1);
    /* QuickTime SoundDescription version 2; signed packed LE24. */
    z63_movmux_u16(b, 2);
    z63_movmux_u16(b, 0);
    z63_movmux_u32(b, 0);
    z63_movmux_u16(b, 3);
    z63_movmux_u16(b, 16);
    z63_movmux_u16(b, 0xfffe);
    z63_movmux_u16(b, 0);
    z63_movmux_u32(b, 0x00010000);
    z63_movmux_u32(b, 72);
    double rate = Z63_PER_AUDIO_RATE_HZ;
    uint64_t rate_bits;
    memcpy(&rate_bits, &rate, sizeof(rate_bits));
    z63_movmux_u64(b, rate_bits);
    z63_movmux_u32(b, Z63_PER_AUDIO_CHANNELS);
    z63_movmux_u32(b, 0x7f000000);
    z63_movmux_u32(b, Z63_PER_AUDIO_BITS);
    z63_movmux_u32(b, 0x0c); /* signed integer | packed; little endian */
    z63_movmux_u32(b, Z63_PER_AUDIO_FRAME_BYTES);
    z63_movmux_u32(b, 1);
    z63_movmux_box_end(b, at);
}

static void z63_movmux_video_stbl(GByteArray *b, const Z63MovMux *m,
                                  uint32_t data_offset)
{
    gsize stbl = z63_movmux_box_begin(b, "stbl");
    gsize stsd = z63_movmux_box_begin(b, "stsd");
    z63_movmux_fullbox(b, 0);
    z63_movmux_u32(b, 1);
    z63_movmux_video_sample_entry(b, m->width, m->height);
    z63_movmux_box_end(b, stsd);
    z63_movmux_stts(b, m->video_sizes->len, m->frame_duration);
    z63_movmux_stsc(b, m->video_sizes->len);
    z63_movmux_stsz_video(b, m->video_sizes);
    z63_movmux_stco(b, data_offset, m->video_sizes->len != 0);
    z63_movmux_box_end(b, stbl);
}

static void z63_movmux_audio_stbl(GByteArray *b, const Z63MovMux *m,
                                  uint32_t data_offset)
{
    gsize stbl = z63_movmux_box_begin(b, "stbl");
    gsize stsd = z63_movmux_box_begin(b, "stsd");
    z63_movmux_fullbox(b, 0);
    z63_movmux_u32(b, 1);
    z63_movmux_audio_sample_entry(b);
    z63_movmux_box_end(b, stsd);
    z63_movmux_stts(b, m->audio_frames, 1);
    z63_movmux_stsc(b, m->audio_frames);
    z63_movmux_stsz_audio(b, m->audio_frames);
    z63_movmux_stco(b, data_offset, m->audio_frames != 0);
    z63_movmux_box_end(b, stbl);
}

static void z63_movmux_tkhd(GByteArray *b, uint32_t track_id,
                            uint32_t duration, uint32_t width,
                            uint32_t height, bool audio)
{
    gsize tkhd = z63_movmux_box_begin(b, "tkhd");
    z63_movmux_fullbox(b, 7);
    z63_movmux_u32(b, 0);
    z63_movmux_u32(b, 0);
    z63_movmux_u32(b, track_id);
    z63_movmux_u32(b, 0);
    z63_movmux_u32(b, duration);
    z63_movmux_u64(b, 0);
    z63_movmux_u16(b, 0);
    z63_movmux_u16(b, 0);
    z63_movmux_u16(b, audio ? 0x0100 : 0);
    z63_movmux_u16(b, 0);
    z63_movmux_u32(b, 0x00010000);
    z63_movmux_u32(b, 0);
    z63_movmux_u32(b, 0);
    z63_movmux_u32(b, 0);
    z63_movmux_u32(b, 0x00010000);
    z63_movmux_u32(b, 0);
    z63_movmux_u32(b, 0);
    z63_movmux_u32(b, 0);
    z63_movmux_u32(b, 0x40000000);
    z63_movmux_u32(b, width << 16);
    z63_movmux_u32(b, height << 16);
    z63_movmux_box_end(b, tkhd);
}

static void z63_movmux_video_trak(GByteArray *b, const Z63MovMux *m,
                                  uint32_t data_offset)
{
    uint64_t duration = (uint64_t)m->video_sizes->len * m->frame_duration;
    gsize trak = z63_movmux_box_begin(b, "trak");
    z63_movmux_tkhd(b, 1, MIN(duration, UINT32_MAX), m->width, m->height,
                    false);
    gsize mdia = z63_movmux_box_begin(b, "mdia");
    gsize mdhd = z63_movmux_box_begin(b, "mdhd");
    z63_movmux_fullbox(b, 0);
    z63_movmux_u32(b, 0);
    z63_movmux_u32(b, 0);
    z63_movmux_u32(b, Z63_MOVMUX_TIMESCALE);
    z63_movmux_u32(b, MIN(duration, UINT32_MAX));
    z63_movmux_u16(b, 0x55c4);
    z63_movmux_u16(b, 0);
    z63_movmux_box_end(b, mdhd);
    gsize hdlr = z63_movmux_box_begin(b, "hdlr");
    z63_movmux_fullbox(b, 0);
    z63_movmux_u32(b, 0);
    z63_movmux_fourcc(b, "vide");
    z63_movmux_zeros(b, 12);
    g_byte_array_append(b, (const uint8_t *)"Z63 video", 10);
    z63_movmux_box_end(b, hdlr);
    gsize minf = z63_movmux_box_begin(b, "minf");
    gsize vmhd = z63_movmux_box_begin(b, "vmhd");
    z63_movmux_fullbox(b, 1);
    z63_movmux_zeros(b, 8);
    z63_movmux_box_end(b, vmhd);
    z63_movmux_dinf(b);
    z63_movmux_video_stbl(b, m, data_offset);
    z63_movmux_box_end(b, minf);
    z63_movmux_box_end(b, mdia);
    z63_movmux_box_end(b, trak);
}

static void z63_movmux_audio_trak(GByteArray *b, const Z63MovMux *m,
                                  uint32_t data_offset)
{
    uint64_t duration = m->audio_frames * Z63_MOVMUX_TIMESCALE /
                        Z63_PER_AUDIO_RATE_HZ;
    gsize trak = z63_movmux_box_begin(b, "trak");
    z63_movmux_tkhd(b, 2, MIN(duration, UINT32_MAX), 0, 0, true);
    gsize mdia = z63_movmux_box_begin(b, "mdia");
    gsize mdhd = z63_movmux_box_begin(b, "mdhd");
    z63_movmux_fullbox(b, 0);
    z63_movmux_u32(b, 0);
    z63_movmux_u32(b, 0);
    z63_movmux_u32(b, Z63_PER_AUDIO_RATE_HZ);
    z63_movmux_u32(b, MIN(m->audio_frames, UINT32_MAX));
    z63_movmux_u16(b, 0x55c4);
    z63_movmux_u16(b, 0);
    z63_movmux_box_end(b, mdhd);
    gsize hdlr = z63_movmux_box_begin(b, "hdlr");
    z63_movmux_fullbox(b, 0);
    z63_movmux_u32(b, 0);
    z63_movmux_fourcc(b, "soun");
    z63_movmux_zeros(b, 12);
    g_byte_array_append(b, (const uint8_t *)"Z63 LPCM", 9);
    z63_movmux_box_end(b, hdlr);
    gsize minf = z63_movmux_box_begin(b, "minf");
    gsize smhd = z63_movmux_box_begin(b, "smhd");
    z63_movmux_fullbox(b, 0);
    z63_movmux_zeros(b, 4);
    z63_movmux_box_end(b, smhd);
    z63_movmux_dinf(b);
    z63_movmux_audio_stbl(b, m, data_offset);
    z63_movmux_box_end(b, minf);
    z63_movmux_box_end(b, mdia);
    z63_movmux_box_end(b, trak);
}

static void z63_movmux_moov(GByteArray *b, const Z63MovMux *m,
                            uint32_t video_offset, uint32_t audio_offset)
{
    uint64_t video_duration = (uint64_t)m->video_sizes->len *
                              m->frame_duration;
    uint64_t audio_duration = m->audio_frames * Z63_MOVMUX_TIMESCALE /
                              Z63_PER_AUDIO_RATE_HZ;
    uint64_t duration = MAX(video_duration, audio_duration);
    gsize moov = z63_movmux_box_begin(b, "moov");
    gsize mvhd = z63_movmux_box_begin(b, "mvhd");
    z63_movmux_fullbox(b, 0);
    z63_movmux_u32(b, 0);
    z63_movmux_u32(b, 0);
    z63_movmux_u32(b, Z63_MOVMUX_TIMESCALE);
    z63_movmux_u32(b, MIN(duration, UINT32_MAX));
    z63_movmux_u32(b, 0x00010000);
    z63_movmux_u16(b, 0x0100);
    z63_movmux_zeros(b, 10);
    z63_movmux_u32(b, 0x00010000);
    z63_movmux_u32(b, 0);
    z63_movmux_u32(b, 0);
    z63_movmux_u32(b, 0);
    z63_movmux_u32(b, 0x00010000);
    z63_movmux_u32(b, 0);
    z63_movmux_u32(b, 0);
    z63_movmux_u32(b, 0);
    z63_movmux_u32(b, 0x40000000);
    z63_movmux_zeros(b, 24);
    z63_movmux_u32(b, 3);
    z63_movmux_box_end(b, mvhd);
    z63_movmux_video_trak(b, m, video_offset);
    z63_movmux_audio_trak(b, m, audio_offset);
    z63_movmux_box_end(b, moov);
}

static void z63_movmux_init(Z63MovMux *m)
{
    memset(m, 0, sizeof(*m));
    m->video = g_byte_array_new();
    m->audio = g_byte_array_new();
    m->video_sizes = g_array_new(false, false, sizeof(uint32_t));
    m->width = Z63_MOVMUX_DEFAULT_WIDTH;
    m->height = Z63_MOVMUX_DEFAULT_HEIGHT;
    m->frame_duration = Z63_MOVMUX_DEFAULT_FRAME_DUR;
}

static bool z63_movmux_set_video_format(Z63MovMux *m, uint32_t width,
                                        uint32_t height, uint32_t duration)
{
    if (!m || !width || !height || !duration || width > 0xffff ||
        height > 0xffff || m->video_sizes->len) {
        return false;
    }
    m->width = width;
    m->height = height;
    m->frame_duration = duration;
    return true;
}

static bool z63_movmux_add_video(Z63MovMux *m, const void *data, size_t bytes)
{
    uint32_t size = bytes;
    if (!m || !data || !bytes || bytes > UINT32_MAX ||
        bytes > Z63_MOVMUX_BUDGET ||
        m->video->len > Z63_MOVMUX_BUDGET - bytes ||
        m->video_sizes->len >= Z63_MOVMUX_MAX_SAMPLES ||
        ((uint64_t)m->video_sizes->len + 1) * m->frame_duration > UINT32_MAX) {
        return false;
    }
    g_byte_array_append(m->video, data, bytes);
    g_array_append_val(m->video_sizes, size);
    return true;
}

static bool z63_movmux_add_audio(Z63MovMux *m, const void *data, size_t bytes)
{
    if (!m || !data || !bytes || bytes % Z63_PER_AUDIO_FRAME_BYTES ||
        bytes > Z63_PER_AUDIO_BUDGET ||
        m->audio->len > Z63_PER_AUDIO_BUDGET - bytes) {
        return false;
    }
    g_byte_array_append(m->audio, data, bytes);
    m->audio_frames += bytes / Z63_PER_AUDIO_FRAME_BYTES;
    return true;
}

static bool z63_movmux_finalize(Z63MovMux *m, GByteArray *out)
{
    gsize mdat;
    uint64_t mdat_size;
    uint64_t video_offset;
    uint64_t audio_offset;

    if (!m || !out || !m->video_sizes->len || !m->audio_frames ||
        m->video->len > UINT32_MAX || m->audio->len > UINT32_MAX) {
        return false;
    }
    if (out == m->video || out == m->audio ||
        (uint64_t)m->video->len + m->audio->len +
        4ULL * m->video_sizes->len + 4096 > G_MAXUINT ||
        (uint64_t)m->video_sizes->len * m->frame_duration > UINT32_MAX) {
        return false;
    }
    g_byte_array_set_size(out, 0);
    z63_movmux_u32(out, 20);
    z63_movmux_fourcc(out, "ftyp");
    z63_movmux_fourcc(out, "qt  ");
    z63_movmux_u32(out, 0);
    z63_movmux_fourcc(out, "qt  ");
    mdat = z63_movmux_box_begin(out, "mdat");
    video_offset = out->len;
    g_byte_array_append(out, m->video->data, m->video->len);
    audio_offset = out->len;
    g_byte_array_append(out, m->audio->data, m->audio->len);
    mdat_size = out->len - mdat;
    if (mdat_size > UINT32_MAX || video_offset > UINT32_MAX ||
        audio_offset > UINT32_MAX || !z63_movmux_box_end(out, mdat)) {
        return false;
    }
    z63_movmux_moov(out, m, video_offset, audio_offset);
    return true;
}

static void z63_movmux_destroy(Z63MovMux *m)
{
    if (!m) {
        return;
    }
    g_clear_pointer(&m->video, g_byte_array_unref);
    g_clear_pointer(&m->audio, g_byte_array_unref);
    g_clear_pointer(&m->video_sizes, g_array_unref);
}

#endif /* HW_ARM_NIKON_Z63_MOVMUX_H */
