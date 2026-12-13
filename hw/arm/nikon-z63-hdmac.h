/*
 * Nikon Z 6III -- the HDMAC: the DMA that feeds the serial buses.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * 0x0e100000..0x0e12ffff was mapped as plain storage, EMIO-E1, with a
 * note that what the three banks are was not established. ../z9-qemu
 * (WonderLantern, GPL-2.0-or-later; peripheral24_word, pdma_*,
 * serial_enable in qemu/nikon-z9-lab.c) identifies them on the Z 9 as three
 * Milbeaut HDMACs of eight channels -- a global word at +0x00 of each bank
 * (bit 31 enables the controller) and a channel every 0x20 from +0x100 --
 * which the serial driver pairs with a bus's FIFO for DMA-mode transfers.
 * It is the reference for this file; each piece was re-read here:
 *
 *   The serial channel table at 0xa02813708 (232 bytes a channel) names a
 *   TX and an RX HDMAC device for instances 3, 4 and 7 (+0x10 and +0x20):
 *   0x0e100100/120, 0x0e100140/160, 0x0e100180/1a0. BVRPRO (task 41, the
 *   body VR unit) transfers on instance 7 in DMA mode -- sub_4115AFFC ->
 *   sub_40CA60E4 -> two sub_40C168BC (arm the channels: word 0 bit 31, the
 *   word-1 interrupt enables) and sub_40C147F0 (+0x0c bit 10, enable) --
 *   and then waits on an event the channel interrupt sets.
 *   Read back from a running machine after one such transfer:
 *
 *     ch 4 (TX)  A 0x9200004b  B 0x25180000  +8 0x404  src 0x43d488c0
 *                dst 0x0e700700 (instance 7's TX FIFO)
 *     ch 5 (RX)  A 0x9100004b  B 0x26180000  +8 0x404  src 0x0e700704
 *                (its RX FIFO)  dst 0x4bd45940
 *
 *   which is z9's reading exactly: A = enable (31), request select
 *   (28..24), transfer count minus one (15..0); B = mode 2, width 16 bits,
 *   fixed destination (TX, 0x25000000) or fixed source (RX, 0x26000000),
 *   error and completion interrupt enables (20, 19), stop status (18..16).
 *   Buffers are bus addresses through NoC group 0 (nikon-z63-noc.h): reads
 *   on even windows from 0x40000000, writes on odd ones from 0x48000000,
 *   both onto DRAM 0xa00000000 here -- 0x43d488c0 is 0xa03d488c0, the
 *   request's TX buffer, and 0x4bd45940 is 0xa03d45940, its RX buffer.
 *
 * What moves the words is the serial model (nikon-z63-sio.h): when an
 * instance is enabled in DMA mode it looks here for the armed pair whose
 * fixed ends are its FIFOs, then refills its TX FIFO from memory and
 * drains its RX FIFO to memory as its peer clocks. This file keeps the
 * channels' count and status, and their interrupts: completion clears
 * enable, sets stop status 5 and raises the line while completion
 * interrupts are enabled (z9: "SS=5 is success; the ISR clears SS with
 * RMW"). A guest write can clear stop status but never set it.
 *
 * DECLARED CHOICES: only the shape above is linked (one transfer, 16-bit
 * units, fixed FIFO ends, no block or beat counts); anything else is
 * refused with its values, and the transfer then waits as it did before.
 * Every other offset in the three banks is still storage, as EMIO-E1 was.
 */

#ifndef HW_ARM_NIKON_Z63_HDMAC_H
#define HW_ARM_NIKON_Z63_HDMAC_H

#define Z63_HDMAC_BASE       0x0e100000ULL
#define Z63_HDMAC_SIZE       0x30000
#define Z63_HDMAC_CHANS      24
#define Z63_HDMAC_NOC_GROUP  0

#define Z63_HDMAC_A_EB       (1u << 31)
#define Z63_HDMAC_B_CI       (1u << 19)
#define Z63_HDMAC_B_SS       (7u << 16)

#include <math.h>

typedef enum {
    Z63_AUDIO_IN_SILENCE = 0,
    Z63_AUDIO_IN_SINE,
    Z63_AUDIO_IN_WAV,
} Z63AudioInMode;

typedef struct Z63Hdmac {
    MemoryRegion mr;
    uint32_t *words;                    /* the board's storage for the band */
    qemu_irq irq[Z63_HDMAC_CHANS];
    Z63Noc *noc;
    QEMUTimer *audio_timer;
    uint64_t audio_blocks;
    uint64_t audio_rx_bytes;
    uint64_t audio_tx_blocks;
    uint64_t audio_tx_bytes;
    bool audio_rec_active;
    uint64_t audio_rec_rx_blocks;
    uint64_t audio_rec_last_w5_pics;
    bool audio_trace;
    unsigned audio_trace_count;
    Z63AudioInMode audio_in_mode;
    char *audio_in_spec;
    double audio_sine_freq;
    uint64_t audio_sine_pos[8];
    uint64_t audio_arm_seq[Z63_HDMAC_CHANS];
    uint64_t audio_arm_counter;
    uint32_t audio_in_shift;            /* bit shift into 32-bit DMA word (default 8) */
    uint32_t *audio_sine_lut;           /* precomputed 1s (96000 words) stereo LE32 */
    size_t audio_sine_lut_words;
    int32_t *audio_wav_samples;         /* interleaved L/R 24-bit signed */
    size_t audio_wav_frames;
    size_t audio_wav_pos;
    char *audio_out_path;
    GByteArray *audio_tx_pcm;           /* packed 24-bit stereo LE LPCM */
    QEMUTimer *lens_sync_timer;         /* SIO4 circular RX lens telemetry (42B/ms) */
    uint32_t lens_sync_pkt_idx;         /* legacy/VMState compat cursor */
    uint32_t lens_sync_ch_pkt_idx[Z63_HDMAC_CHANS];
    uint32_t lens_sync_ch_cap_pkts[Z63_HDMAC_CHANS];
    uint32_t lens_sync_ch_cap_hw[Z63_HDMAC_CHANS];
    bool lens_sync_ch_armed[Z63_HDMAC_CHANS];
    bool lens_sio4_stream_on;
} Z63Hdmac;

static bool z63_hdmac_write_wav_24(const char *path, const uint8_t *pcm24,
                                   uint32_t data_bytes)
{
    FILE *fp;
    uint8_t hdr[44];

    if (!path || !*path) {
        return false;
    }
    memcpy(hdr + 0, "RIFF", 4);
    stl_le_p(hdr + 4, 36u + data_bytes);
    memcpy(hdr + 8, "WAVE", 4);
    memcpy(hdr + 12, "fmt ", 4);
    stl_le_p(hdr + 16, 16u);
    stw_le_p(hdr + 20, 1u);
    stw_le_p(hdr + 22, 2u);
    stl_le_p(hdr + 24, 48000u);
    stl_le_p(hdr + 28, 48000u * 6u);
    stw_le_p(hdr + 32, 6u);
    stw_le_p(hdr + 34, 24u);
    memcpy(hdr + 36, "data", 4);
    stl_le_p(hdr + 40, data_bytes);

    fp = fopen(path, "wb");
    if (!fp) {
        return false;
    }
    bool ok = fwrite(hdr, 1, sizeof(hdr), fp) == sizeof(hdr);
    if (ok && data_bytes > 0) {
        ok = fwrite(pcm24, 1, data_bytes, fp) == data_bytes;
    }
    fclose(fp);
    return ok;
}

static bool z63_hdmac_load_wav(Z63Hdmac *h, const char *path)
{
    g_autofree uint8_t *raw = NULL;
    gsize len = 0;
    GError *gerr = NULL;
    uint16_t audio_fmt = 0, channels = 0, bits = 0;
    uint32_t sample_rate = 0;
    const uint8_t *data_ptr = NULL;
    uint32_t data_len = 0;
    size_t pos = 12;

    if (!g_file_get_contents(path, (char **)&raw, &len, &gerr)) {
        error_report("Z63_AUDIO_IN: failed to read '%s': %s", path,
                     gerr ? gerr->message : "unknown");
        g_clear_error(&gerr);
        return false;
    }
    if (len < 44 || memcmp(raw, "RIFF", 4) != 0 ||
        memcmp(raw + 8, "WAVE", 4) != 0) {
        error_report("Z63_AUDIO_IN: '%s' is not a RIFF WAVE file", path);
        return false;
    }
    while (pos + 8 <= len) {
        uint32_t csz = ldl_le_p(raw + pos + 4);
        if (pos + 8 + csz > len) {
            break;
        }
        if (memcmp(raw + pos, "fmt ", 4) == 0 && csz >= 16) {
            audio_fmt = lduw_le_p(raw + pos + 8);
            channels = lduw_le_p(raw + pos + 10);
            sample_rate = ldl_le_p(raw + pos + 12);
            bits = lduw_le_p(raw + pos + 22);
        } else if (memcmp(raw + pos, "data", 4) == 0) {
            data_ptr = raw + pos + 8;
            data_len = csz;
        }
        pos += 8 + csz + (csz & 1u);
    }
    if (audio_fmt != 1 || (channels != 1 && channels != 2) ||
        (bits != 16 && bits != 24 && bits != 32) || !data_ptr || !data_len) {
        error_report("Z63_AUDIO_IN: unsupported WAV format fmt=%u ch=%u rate=%u bits=%u",
                     audio_fmt, channels, sample_rate, bits);
        return false;
    }
    uint32_t bps = bits / 8u;
    size_t src_frames = data_len / (bps * channels);
    if (src_frames == 0) {
        return false;
    }
    g_free(h->audio_wav_samples);
    h->audio_wav_samples = g_new(int32_t, src_frames * 2);
    h->audio_wav_frames = src_frames;
    h->audio_wav_pos = 0;

    for (size_t i = 0; i < src_frames; i++) {
        for (unsigned ch = 0; ch < 2; ch++) {
            unsigned sc = (channels == 1) ? 0 : ch;
            const uint8_t *p = data_ptr + (i * channels + sc) * bps;
            int32_t s24 = 0;
            if (bits == 16) {
                int16_t v = (int16_t)lduw_le_p(p);
                s24 = ((int32_t)v) << 8;
            } else if (bits == 24) {
                int32_t v = (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                                      ((uint32_t)p[2] << 16));
                if (v & 0x800000) {
                    v |= (int32_t)0xff000000u;
                }
                s24 = v;
            } else {
                int32_t v = (int32_t)ldl_le_p(p);
                s24 = v >> 8;
            }
            h->audio_wav_samples[i * 2 + ch] = s24;
        }
    }
    error_report("Z63_AUDIO_IN: loaded WAV '%s' (%zu frames, %u Hz, %u-bit, %u ch)",
                 path, src_frames, sample_rate, bits, channels);
    return true;
}

static bool z63_hdmac_set_audio_in(Z63Hdmac *h, const char *spec)
{
    g_free(h->audio_in_spec);
    h->audio_in_spec = g_strdup(spec ? spec : "");
    g_clear_pointer(&h->audio_sine_lut, g_free);
    h->audio_sine_lut_words = 0;
    g_clear_pointer(&h->audio_wav_samples, g_free);
    h->audio_wav_frames = 0;
    memset(h->audio_sine_pos, 0, sizeof(h->audio_sine_pos));
    h->audio_wav_pos = 0;
    h->audio_in_shift = 8;

    if (!spec || !*spec || !strcmp(spec, "off") || !strcmp(spec, "silence")) {
        h->audio_in_mode = Z63_AUDIO_IN_SILENCE;
        return true;
    }
    if (g_str_has_prefix(spec, "sine:")) {
        g_auto(GStrv) parts = g_strsplit(spec + 5, ":", 0);
        double freq = parts[0] ? g_ascii_strtod(parts[0], NULL) : 1000.0;
        if (freq <= 0.0 || freq > 20000.0) {
            return false;
        }
        if (parts[1] && g_str_has_prefix(parts[1], "shift")) {
            h->audio_in_shift = (uint32_t)g_ascii_strtoull(parts[1] + 5, NULL, 0);
            if (h->audio_in_shift > 8) {
                h->audio_in_shift = 8;
            }
        }
        h->audio_sine_freq = freq;
        g_free(h->audio_sine_lut);
        h->audio_sine_lut_words = 48000u * 2u;
        h->audio_sine_lut = g_new(uint32_t, h->audio_sine_lut_words);
        for (size_t f = 0; f < 48000u; f++) {
            double ph = 2.0 * M_PI * freq * ((double)f / 48000.0);
            int32_t s24 = (int32_t)(sin(ph) * (double)0x400000);
            uint32_t w = ((uint32_t)s24) << h->audio_in_shift;
            h->audio_sine_lut[f * 2u] = cpu_to_le32(w);
            h->audio_sine_lut[f * 2u + 1u] = cpu_to_le32(w);
        }
        h->audio_in_mode = Z63_AUDIO_IN_SINE;
        error_report("Z63_AUDIO_IN: sine generator %.1f Hz (shift=%u, LUT=48000 frames)",
                     freq, h->audio_in_shift);
        return true;
    }
    if (z63_hdmac_load_wav(h, spec)) {
        h->audio_in_mode = Z63_AUDIO_IN_WAV;
        return true;
    }
    h->audio_in_mode = Z63_AUDIO_IN_SILENCE;
    return false;
}

static void z63_hdmac_set_audio_out(Z63Hdmac *h, const char *path)
{
    g_free(h->audio_out_path);
    h->audio_out_path = g_strdup(path ? path : "");
    if (!h->audio_tx_pcm) {
        h->audio_tx_pcm = g_byte_array_new();
    }
    if (path && *path && h->audio_tx_pcm->len > 0) {
        z63_hdmac_write_wav_24(path, h->audio_tx_pcm->data,
                               h->audio_tx_pcm->len);
    }
}

/* EXPEED7 I2S Audio RX FIFOs (0x0e200100..0x0e2005ff):
 *   +0x38: 24/32-bit stereo PCM (384,000 B/s @ 48 kHz; e.g. H.265 MOV LPCM)
 *   +0x00: 16-bit packed stereo PCM (192,000 B/s @ 48 kHz; e.g. H.264 MP4 AAC) */
static inline bool z63_hdmac_is_audio_rx16(uint32_t src_addr)
{
    return src_addr >= 0x0e200100u && src_addr < 0x0e200600u &&
           (src_addr & 0xffu) == 0x00u;
}

static inline bool z63_hdmac_is_audio_rx(uint32_t src_addr)
{
    return src_addr >= 0x0e200100u && src_addr < 0x0e200600u &&
           ((src_addr & 0xffu) == 0x38u || (src_addr & 0xffu) == 0x00u);
}

static void z63_hdmac_fill_audio_rx(Z63Hdmac *h, unsigned ch, uint8_t *buf,
                                    uint64_t bytes, bool pcm16)
{
    if (h->audio_in_mode == Z63_AUDIO_IN_SILENCE) {
        memset(buf, 0, bytes);
        return;
    }
    if (pcm16) {
        uint64_t samples = bytes / 2u;
        if (h->audio_in_mode == Z63_AUDIO_IN_SINE && h->audio_sine_lut &&
            h->audio_sine_lut_words > 0) {
            size_t pos = h->audio_sine_pos[ch] % h->audio_sine_lut_words;
            uint32_t rshift = h->audio_in_shift + 8u;
            if (rshift >= 31u) {
                rshift = 31u;
            }
            for (uint64_t i = 0; i < samples; i++) {
                int32_t w = (int32_t)le32_to_cpu(h->audio_sine_lut[pos]);
                int16_t s16 = (int16_t)(w >> rshift);
                stw_le_p(buf + i * 2u, (uint16_t)s16);
                pos++;
                if (pos >= h->audio_sine_lut_words) {
                    pos = 0;
                }
            }
            h->audio_sine_pos[ch] += samples;
            return;
        }
        if (h->audio_in_mode == Z63_AUDIO_IN_WAV &&
            h->audio_wav_samples && h->audio_wav_frames > 0) {
            size_t total = h->audio_wav_frames * 2;
            for (uint64_t i = 0; i < samples; i++) {
                int32_t s24 = h->audio_wav_samples[h->audio_wav_pos];
                h->audio_wav_pos = (h->audio_wav_pos + 1) % total;
                int16_t s16 = (int16_t)(s24 >> 8);
                stw_le_p(buf + i * 2u, (uint16_t)s16);
            }
            return;
        }
        memset(buf, 0, bytes);
        return;
    }
    uint64_t words = bytes / 4u;
    if (h->audio_in_mode == Z63_AUDIO_IN_SINE && h->audio_sine_lut &&
        h->audio_sine_lut_words > 0) {
        size_t pos = h->audio_sine_pos[ch] % h->audio_sine_lut_words;
        size_t rem = words;
        uint8_t *dst = buf;
        while (rem > 0) {
            size_t chunk = h->audio_sine_lut_words - pos;
            if (chunk > rem) {
                chunk = rem;
            }
            memcpy(dst, &h->audio_sine_lut[pos], chunk * 4u);
            dst += chunk * 4u;
            pos = (pos + chunk) % h->audio_sine_lut_words;
            rem -= chunk;
        }
        h->audio_sine_pos[ch] += words;
        return;
    }
    if (h->audio_in_mode == Z63_AUDIO_IN_WAV &&
        h->audio_wav_samples && h->audio_wav_frames > 0) {
        size_t total = h->audio_wav_frames * 2;
        uint32_t shift = h->audio_in_shift;
        for (uint64_t w = 0; w < words; w++) {
            int32_t s24 = h->audio_wav_samples[h->audio_wav_pos];
            h->audio_wav_pos = (h->audio_wav_pos + 1) % total;
            uint32_t word = ((uint32_t)s24) << shift;
            stl_le_p(buf + w * 4u, word);
        }
        return;
    }
    memset(buf, 0, bytes);
}

static void z63_hdmac_reset(Z63Hdmac *h)
{
    if (!h) {
        return;
    }
    if (h->audio_timer) {
        timer_del(h->audio_timer);
    }
    if (h->lens_sync_timer) {
        timer_del(h->lens_sync_timer);
    }
    h->lens_sio4_stream_on = false;
    h->lens_sync_pkt_idx = 0;
    memset(h->lens_sync_ch_pkt_idx, 0, sizeof(h->lens_sync_ch_pkt_idx));
    memset(h->lens_sync_ch_cap_pkts, 0, sizeof(h->lens_sync_ch_cap_pkts));
    memset(h->lens_sync_ch_cap_hw, 0, sizeof(h->lens_sync_ch_cap_hw));
    memset(h->lens_sync_ch_armed, 0, sizeof(h->lens_sync_ch_armed));
    h->audio_blocks = 0;
    h->audio_rx_bytes = 0;
    h->audio_tx_blocks = 0;
    h->audio_tx_bytes = 0;
    h->audio_rec_active = false;
    h->audio_rec_rx_blocks = 0;
    memset(h->audio_sine_pos, 0, sizeof(h->audio_sine_pos));
    memset(h->audio_arm_seq, 0, sizeof(h->audio_arm_seq));
    h->audio_arm_counter = 0;
    h->audio_wav_pos = 0;
    if (h->audio_tx_pcm) {
        g_byte_array_set_size(h->audio_tx_pcm, 0);
    }
}

static uint32_t *z63_hdmac_ch(Z63Hdmac *h, unsigned c)
{
    return &h->words[((c / 8) * 0x10000 + 0x100 + (c % 8) * 0x20) / 4];
}

static bool z63_hdmac_reg(hwaddr addr, unsigned *c, unsigned *word)
{
    unsigned off = addr & 0xffff;

    if (addr >= Z63_HDMAC_SIZE || off < 0x100 || off >= 0x200) {
        return false;
    }
    *c = (addr >> 16) * 8 + (off - 0x100) / 0x20;
    *word = (off & 0x1f) / 4;
    return true;
}

static void z63_hdmac_irq(Z63Hdmac *h, unsigned c)
{
    uint32_t b = z63_hdmac_ch(h, c)[1];

    qemu_set_irq(h->irq[c], (b & Z63_HDMAC_B_CI) &&
                            ((b & Z63_HDMAC_B_SS) >> 16) == 5);
}

/* `remaining` units are left: the count field shows remaining - 1, and at
 * zero the channel finishes. */
static void z63_hdmac_progress(Z63Hdmac *h, unsigned c, unsigned remaining)
{
    uint32_t *r = z63_hdmac_ch(h, c);

    r[0] = (r[0] & ~0xffffu) | ((remaining - 1) & 0xffff);
    if (!remaining) {
        r[0] &= ~Z63_HDMAC_A_EB;
        r[1] = (r[1] & ~Z63_HDMAC_B_SS) | (5u << 16);
    }
    z63_hdmac_irq(h, c);
}

/* A buffer bus address to DRAM, through group 0. */
static bool z63_hdmac_bus(Z63Hdmac *h, uint32_t bus, uint64_t len, bool write,
                          hwaddr *pa)
{
    return z63_noc_translate(h->noc, Z63_HDMAC_NOC_GROUP, write, bus, len, pa) &&
           *pa >= Z63_DRAM_BASE && *pa + len <= Z63_DRAM_BASE + Z63_DRAM_SIZE;
}

/*
 * The armed TX/RX pair for a serial FIFO at bus address `fifo`: TX writes
 * the fixed address fifo, RX reads the fixed address fifo + 4. On success
 * fills the channels, the unit count and both DRAM addresses; otherwise
 * returns why not.
 */
static const char *z63_hdmac_pair(Z63Hdmac *h, uint32_t fifo, unsigned *tx,
                                  unsigned *rx, unsigned *units,
                                  hwaddr *src, hwaddr *dst)
{
    int t = -1, r = -1;
    uint32_t *a, *b;

    for (unsigned c = 0; c < Z63_HDMAC_CHANS; c++) {
        uint32_t *w = z63_hdmac_ch(h, c);

        if (!(w[0] & Z63_HDMAC_A_EB)) {
            continue;
        }
        if (w[6] == fifo) {
            if (t >= 0) {
                return "two armed channels write the TX FIFO";
            }
            t = c;
        }
        if (w[4] == fifo + 4) {
            if (r >= 0) {
                return "two armed channels read the RX FIFO";
            }
            r = c;
        }
    }
    if (t < 0 || r < 0) {
        return "no armed TX/RX channel pair on the FIFOs";
    }
    a = z63_hdmac_ch(h, t);
    b = z63_hdmac_ch(h, r);
    if ((a[0] & 0x40ff0000) || (b[0] & 0x40ff0000) ||
        (a[1] & ~0x001f0000u) != 0x25000000 ||
        (b[1] & ~0x001f0000u) != 0x26000000 ||
        (a[2] & ~0x404u) || (b[2] & ~0x404u) || a[3] || b[3] ||
        (a[0] & 0xffff) != (b[0] & 0xffff) ||
        !(h->words[(t / 8) * 0x10000 / 4] & 0x80000000u) ||
        !(h->words[(r / 8) * 0x10000 / 4] & 0x80000000u)) {
        return "a channel pair outside the one shape modelled";
    }
    *units = (a[0] & 0xffff) + 1;
    if (!z63_hdmac_bus(h, a[4], *units * 2, false, src) ||
        !z63_hdmac_bus(h, b[6], *units * 2, true, dst)) {
        static char why[96];

        snprintf(why, sizeof(why), "a buffer NoC group 0 does not put in "
                 "DRAM (source bus 0x%08x, destination bus 0x%08x)", a[4],
                 b[6]);
        return why;
    }
    *tx = t;
    *rx = r;
    return NULL;
}

static uint64_t z63_hdmac_read(void *opaque, hwaddr addr, unsigned size)
{
    Z63Hdmac *h = opaque;

    if (size != 4 || (addr & 3)) {
        z63_stop_read("HDMAC", Z63_HDMAC_BASE + addr, size);
        return 0;
    }
    return h->words[addr / 4];
}

static void z63_hdmac_write(void *opaque, hwaddr addr, uint64_t value,
                            unsigned size)
{
    Z63Hdmac *h = opaque;
    unsigned c, word;

    if (size != 4 || (addr & 3)) {
        z63_stop_write("HDMAC", Z63_HDMAC_BASE + addr, size, value);
        return;
    }
    if (z63_hdmac_reg(addr, &c, &word) && word == 1) {
        /* Stop status is the device's: a write can only clear it. */
        value = (value & ~Z63_HDMAC_B_SS) |
                (h->words[addr / 4] & value & Z63_HDMAC_B_SS);
    }
    h->words[addr / 4] = value;
    if (z63_hdmac_reg(addr, &c, &word) && word <= 1) {
        z63_hdmac_irq(h, c);
        if (word == 0 && (value & Z63_HDMAC_A_EB)) {
            uint32_t *r = z63_hdmac_ch(h, c);
            bool is_rx = z63_hdmac_is_audio_rx(r[4]);
            bool is_tx = (r[6] >= 0x0e200100u && r[6] < 0x0e200600u &&
                          ((r[6] & 0xffu) == 0x3cu || (r[6] & 0xffu) == 0x04u ||
                           (r[6] & 0xffu) == 0x34u || (r[6] & 0xffu) == 0x30u));
            if (h->audio_trace &&
                ((r[4] >= 0x0e200000u && r[4] < 0x0e200600u) ||
                 (r[6] >= 0x0e200000u && r[6] < 0x0e200600u)) &&
                h->audio_trace_count < 32) {
                h->audio_trace_count++;
                error_report("Z63_HDMAC_AUDIO: arm ch=%u r0=0x%08x r1=0x%08x "
                             "src=0x%08x dst=0x%08x rx=%d tx=%d",
                             c, r[0], r[1], r[4], r[6], is_rx, is_tx);
            }
            if (is_rx || is_tx) {
                h->audio_arm_seq[c] = ++h->audio_arm_counter;
            }
            if ((is_rx || is_tx) && h->audio_timer &&
                !timer_pending(h->audio_timer)) {
                uint64_t b = (uint64_t)((r[0] & 0xffffu) + 1u) * 4u;
                bool rx16 = z63_hdmac_is_audio_rx16(r[4]);
                uint64_t bps = rx16 ? 192000u : 384000u;
                uint64_t min_blk = rx16 ? 19200u : 38400u;
                int64_t delay_ms = (b >= min_blk) ? (int64_t)(b * 1000u / bps) : 50;
                if (delay_ms < 10) { delay_ms = 10; }
                if (delay_ms > 500) { delay_ms = 500; }
                timer_mod(h->audio_timer,
                          qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + delay_ms);
            }
            if (r[4] == 0x0e700404u && (r[1] & 0x00800000u)) {
                /* LENS-02 & LENS-06: validate guest-programmed SIO4 DMA length
                 * (21 halfwords = 42B per packet, max 1000 pkts / 42000B) and
                 * track independent per-channel capacity & cursor. */
                uint32_t hw = (r[0] & 0xffffu) + 1u;
                h->lens_sync_ch_armed[c] = true;
                h->lens_sync_ch_pkt_idx[c] = 0;
                if (hw >= 21u && (hw % 21u) == 0u && hw <= 21000u) {
                    h->lens_sync_ch_cap_hw[c] = hw;
                    h->lens_sync_ch_cap_pkts[c] = hw / 21u;
                    if (h->lens_sio4_stream_on && h->lens_sync_timer) {
                        timer_mod(h->lens_sync_timer,
                                  qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 1);
                    }
                } else {
                    h->lens_sync_ch_cap_hw[c] = 0;
                    h->lens_sync_ch_cap_pkts[c] = 0;
                }
            }
        } else if (word == 0 && !(value & Z63_HDMAC_A_EB)) {
            h->lens_sync_ch_armed[c] = false;
            h->lens_sync_ch_cap_hw[c] = 0;
            h->lens_sync_ch_cap_pkts[c] = 0;
            h->lens_sync_ch_pkt_idx[c] = 0;
        }
    }
}

static void z63_hdmac_audio_tick(void *opaque)
{
    Z63Hdmac *h = opaque;
    bool any_armed = false;

    /* Build FIFO-ordered list of currently armed audio channels (oldest arm_seq first)
     * so ping-pong double-buffered DMA channels always receive continuous phase order. */
    unsigned order[Z63_HDMAC_CHANS];
    unsigned n_order = 0;
    for (unsigned c = 0; c < Z63_HDMAC_CHANS; c++) {
        uint32_t *r = z63_hdmac_ch(h, c);
        if (!(r[0] & Z63_HDMAC_A_EB)) {
            continue;
        }
        bool rx = z63_hdmac_is_audio_rx(r[4]);
        bool tx = (r[6] >= 0x0e200100u && r[6] < 0x0e200600u &&
                   ((r[6] & 0xffu) == 0x3cu || (r[6] & 0xffu) == 0x04u ||
                    (r[6] & 0xffu) == 0x34u || (r[6] & 0xffu) == 0x30u));
        if ((!rx && !tx) || !(h->words[(c / 8) * 0x10000 / 4] & 0x80000000u)) {
            continue;
        }
        order[n_order++] = c;
    }
    for (unsigned a = 0; a < n_order; a++) {
        for (unsigned b = a + 1; b < n_order; b++) {
            if (h->audio_arm_seq[order[b]] < h->audio_arm_seq[order[a]]) {
                unsigned tmp = order[a];
                order[a] = order[b];
                order[b] = tmp;
            }
        }
    }
    bool fifo_rx_serviced[8] = { false };
    bool serviced_rx = false;
    bool throttled_rx = false;

    uint64_t w5_pics = 0;
    unsigned w5_fps_n = 0, w5_fps_d = 0;
    bool enc_on = z63_z9lab_wave5_enc_progress(z63_z9lab, &w5_pics,
                                               &w5_fps_n, &w5_fps_d);
    if (enc_on && (!h->audio_rec_active || w5_pics < h->audio_rec_last_w5_pics)) {
        h->audio_rec_active = true;
        h->audio_rec_rx_blocks = 0;
        h->audio_rec_last_w5_pics = w5_pics;
    } else if (!enc_on && h->audio_rec_active) {
        h->audio_rec_active = false;
        h->audio_rec_rx_blocks = 0;
        h->audio_rec_last_w5_pics = 0;
    } else if (enc_on) {
        h->audio_rec_last_w5_pics = w5_pics;
    }

    for (unsigned oi = 0; oi < n_order; oi++) {
        unsigned c = order[oi];
        uint32_t *r = z63_hdmac_ch(h, c);
        hwaddr pa;
        uint64_t bytes;
        bool is_rx, is_tx;

        if (!(r[0] & Z63_HDMAC_A_EB)) {
            continue;
        }
        is_rx = z63_hdmac_is_audio_rx(r[4]);
        is_tx = (r[6] >= 0x0e200100u && r[6] < 0x0e200600u &&
                 ((r[6] & 0xffu) == 0x3cu || (r[6] & 0xffu) == 0x04u ||
                  (r[6] & 0xffu) == 0x34u || (r[6] & 0xffu) == 0x30u));
        if (!is_rx && !is_tx) {
            continue;
        }
        any_armed = true;
        bytes = (uint64_t)((r[0] & 0xffffu) + 1u) * 4u;
        if (is_rx && bytes <= 256 * 1024 &&
            z63_hdmac_bus(h, r[6], bytes, true, &pa)) {
            unsigned fifo_idx = (r[4] >> 8) & 7u;
            if (fifo_rx_serviced[fifo_idx]) {
                continue;
            }
            bool rx16 = z63_hdmac_is_audio_rx16(r[4]);
            uint64_t min_blk = rx16 ? 19200u : 38400u;
            double bps = rx16 ? 192000.0 : 384000.0;
            if (enc_on && bytes >= min_blk) {
                double fps = (w5_fps_n > 0 && w5_fps_d > 0)
                             ? ((double)w5_fps_n / (double)w5_fps_d) : 59.94;
                double block_s = (double)bytes / bps;
                double video_s = (double)w5_pics / fps;
                uint64_t target_blocks = (uint64_t)(video_s / block_s) + 3u;
                if (h->audio_rec_rx_blocks >= target_blocks) {
                    /* Preserve strict FIFO ordering on this fifo_idx so a later-armed
                     * ping-pong channel cannot leapfrog a throttled earlier one. */
                    fifo_rx_serviced[fifo_idx] = true;
                    throttled_rx = true;
                    continue;
                }
                h->audio_rec_rx_blocks++;
            }
            fifo_rx_serviced[fifo_idx] = true;
            serviced_rx = true;
            g_autofree uint8_t *buf = g_malloc(bytes);
            z63_hdmac_fill_audio_rx(h, fifo_idx, buf, bytes, rx16);
            cpu_physical_memory_write(pa, buf, bytes);
            if (h->audio_trace && h->audio_blocks < 4) {
                error_report("Z63_HDMAC_AUDIO: rx ch=%u pa=0x%" HWADDR_PRIx
                             " bytes=%" PRIu64 " w0=0x%08x w1=0x%08x",
                             c, pa, bytes, ldl_le_p(buf),
                             bytes >= 8 ? ldl_le_p(buf + 4) : 0);
            }
            h->audio_blocks++;
            h->audio_rx_bytes += bytes;
            z63_hdmac_progress(h, c, 0);
        } else if (is_tx && bytes <= 256 * 1024 &&
                   z63_hdmac_bus(h, r[4], bytes, false, &pa)) {
            g_autofree uint8_t *buf = g_malloc(bytes);
            cpu_physical_memory_read(pa, buf, bytes);
            h->audio_tx_blocks++;
            h->audio_tx_bytes += bytes;
            if (!h->audio_tx_pcm) {
                h->audio_tx_pcm = g_byte_array_new();
            }
            if (h->audio_tx_pcm->len < 16u * 1024u * 1024u) {
                size_t rem_bytes = (16u * 1024u * 1024u) - h->audio_tx_pcm->len;
                uint64_t words = MIN(bytes / 4u, (uint64_t)(rem_bytes / 3u));
                for (uint64_t w = 0; w < words; w++) {
                    uint32_t v = ldl_le_p(buf + w * 4u);
                    uint8_t s3[3] = {
                        (uint8_t)(v & 0xffu),
                        (uint8_t)((v >> 8) & 0xffu),
                        (uint8_t)((v >> 16) & 0xffu),
                    };
                    g_byte_array_append(h->audio_tx_pcm, s3, 3);
                }
                if (h->audio_out_path && *h->audio_out_path) {
                    z63_hdmac_write_wav_24(h->audio_out_path,
                                           h->audio_tx_pcm->data,
                                           h->audio_tx_pcm->len);
                }
            }
            z63_hdmac_progress(h, c, 0);
        }
    }
    if (any_armed) {
        /* Only re-arm timer if a channel STILL has EB=1 (e.g. deferred by A/V PLL
         * lock or another active channel). If all serviced channels cleared EB,
         * leave timer unarmed so guest ISR re-arm sets exact block-duration cadence. */
        bool still_armed = false;
        int64_t next_ms = 500;
        for (unsigned c = 0; c < Z63_HDMAC_CHANS; c++) {
            uint32_t *r = z63_hdmac_ch(h, c);
            if (!(r[0] & Z63_HDMAC_A_EB)) { continue; }
            bool rx = z63_hdmac_is_audio_rx(r[4]);
            bool tx = (r[6] >= 0x0e200100u && r[6] < 0x0e200600u &&
                       ((r[6] & 0xffu) == 0x3cu || (r[6] & 0xffu) == 0x04u ||
                        (r[6] & 0xffu) == 0x34u || (r[6] & 0xffu) == 0x30u));
            if (rx || tx) {
                still_armed = true;
                uint64_t b = (uint64_t)((r[0] & 0xffffu) + 1u) * 4u;
                bool rx16 = z63_hdmac_is_audio_rx16(r[4]);
                uint64_t bps = rx16 ? 192000u : 384000u;
                uint64_t min_blk = rx16 ? 19200u : 38400u;
                int64_t ms = (b >= min_blk) ? (int64_t)(b * 1000u / bps) : 50;
                if (ms < next_ms) { next_ms = ms; }
            }
        }
        if (still_armed) {
            if (h->audio_rec_active && throttled_rx && !serviced_rx) {
                next_ms = 20;
            }
            if (next_ms < 10) { next_ms = 10; }
            if (next_ms > 500) { next_ms = 500; }
            timer_mod(h->audio_timer,
                      qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + next_ms);
        }
    }
}

static void z63_hdmac_lens_sync_tick(void *opaque)
{
    Z63Hdmac *h = opaque;
    bool active = false;

    if (!h->lens_sio4_stream_on) {
        return;
    }
    for (unsigned c = 0; c < Z63_HDMAC_CHANS; c++) {
        uint32_t *r = z63_hdmac_ch(h, c);
        hwaddr pa;

        if (!(r[0] & Z63_HDMAC_A_EB)) {
            continue;
        }
        if (r[4] != 0x0e700404u || !(r[1] & 0x00800000u)) {
            continue;
        }
        if (!(h->words[(c / 8) * 0x10000 / 4] & 0x80000000u)) {
            continue;
        }
        /* Legacy VMState fallback: if restored already-armed without arm write */
        if (!h->lens_sync_ch_armed[c]) {
            uint32_t hw = (r[0] & 0xffffu) + 1u;
            h->lens_sync_ch_armed[c] = true;
            if (hw >= 21u && (hw % 21u) == 0u && hw <= 21000u) {
                h->lens_sync_ch_cap_hw[c] = hw;
                h->lens_sync_ch_cap_pkts[c] = hw / 21u;
                h->lens_sync_ch_pkt_idx[c] = h->lens_sync_pkt_idx % h->lens_sync_ch_cap_pkts[c];
            } else {
                h->lens_sync_ch_cap_hw[c] = 0;
                h->lens_sync_ch_cap_pkts[c] = 0;
            }
        }
        uint32_t cap_pkts = h->lens_sync_ch_cap_pkts[c];
        uint32_t cap_hw = h->lens_sync_ch_cap_hw[c];
        if (cap_pkts == 0u || cap_hw == 0u) {
            continue;
        }
        uint32_t ring_bytes = cap_pkts * 42u;
        active = true;
        if (z63_hdmac_bus(h, r[6], ring_bytes, true, &pa)) {
            uint8_t pkt[42];
            memset(pkt, 0, sizeof(pkt));
            pkt[0] = 0x55;
            unsigned batch = (cap_pkts < 5u) ? cap_pkts : 5u;
            for (unsigned k = 0; k < batch; k++) {
                uint32_t idx = h->lens_sync_ch_pkt_idx[c] % cap_pkts;
                cpu_physical_memory_write(pa + (hwaddr)idx * 42u, pkt, sizeof(pkt));
                h->lens_sync_ch_pkt_idx[c] = (idx + 1u) % cap_pkts;
            }
            h->lens_sync_pkt_idx = h->lens_sync_ch_pkt_idx[c];
            uint32_t rem = cap_hw - (h->lens_sync_ch_pkt_idx[c] * 21u);
            if (rem == 0u || rem > cap_hw) {
                rem = cap_hw;
            }
            r[0] = (r[0] & ~0xffffu) | ((rem - 1u) & 0xffffu);
        }
    }
    if (active) {
        timer_mod(h->lens_sync_timer,
                  qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 5);
    }
}

static void z63_hdmac_set_lens_sio4_stream(Z63Hdmac *h, bool on)
{
    h->lens_sio4_stream_on = on;
    if (!on) {
        if (h->lens_sync_timer) {
            timer_del(h->lens_sync_timer);
        }
        return;
    }
    /* Synchronously advance the first 42-byte lens telemetry packet so any
     * immediate FUN_41073328(5) check sees FUN_4117c628() >= 1, then keep
     * ticking every 5 ms virtual time. */
    z63_hdmac_lens_sync_tick(h);
}

static const MemoryRegionOps z63_hdmac_ops = {
    .read = z63_hdmac_read,
    .write = z63_hdmac_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
};

static void z63_hdmac_init(Object *owner, MemoryRegion *sysmem,
                           DeviceState *gic, Z63Hdmac *h, uint32_t *words,
                           Z63Noc *noc)
{
    h->words = words;
    h->noc = noc;
    for (unsigned c = 0; c < Z63_HDMAC_CHANS; c++) {
        h->irq[c] = qdev_get_gpio_in(gic, Z63_GIC_SPI(Z63_SPI_HDMAC0_0 + c));
    }
    h->audio_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, z63_hdmac_audio_tick, h);
    h->lens_sync_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, z63_hdmac_lens_sync_tick, h);
    h->audio_trace = getenv("Z63_AUDIO_DMA_TRACE") != NULL;
    memory_region_init_io(&h->mr, owner, &z63_hdmac_ops, h, "HDMAC",
                          Z63_HDMAC_SIZE);
    memory_region_add_subregion(sysmem, Z63_HDMAC_BASE, &h->mr);
}

#endif /* HW_ARM_NIKON_Z63_HDMAC_H */
