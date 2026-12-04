/*
 * Nikon Z 6III -- finite playback admission draft, S2_D7.
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Admission/join derived from RdWing Z8 playback, d50b07dbaeebae45.
 * Functional nearest sampling only. No physical filter/timing claim.
 * Source surfaces are 32-byte (decoder) aligned. Firmware B4 output planes
 * arrive 2-byte aligned (real pair 0xa295a231e/0xa2964cb1e are 30 mod 32);
 * destinations use a 2-byte check and odd/out-of-RAM is still refused.
 * Rotation register decoding is UNKNOWN; no guessed selector is enabled.
 */
#ifndef HW_ARM_NIKON_Z63_PLAYBACK_H
#define HW_ARM_NIKON_Z63_PLAYBACK_H

#define Z63_PB_A1   1u          /* 0x15421100: input plane pair + geometry */
#define Z63_PB_B4   7u          /* 0x15422400: output plane pair + pitch */
#define Z63_PB_F   19u          /* 0x15423400: output extent and phases */
#define Z63_PB_E   14u          /* 0x15430100: the RSZ E histogram bank */

static bool z63_wave5_dec_owner_match(NikonZ9State *s, uint64_t y, uint64_t uv,
                                      unsigned w, unsigned h, unsigned stride,
                                      unsigned *out_inst, unsigned *out_idx,
                                      uint64_t *out_epoch, unsigned *out_depth);
static bool z63_wave5_dec_owner_valid(NikonZ9State *s, unsigned inst_id,
                                      unsigned idx, uint64_t epoch);

typedef struct Z63Playback {
    bool requested;
    bool active;
    bool output_valid;
    bool have_target;
    bool source_is_decoder;
    bool source_is_wave5;
    bool src_nv12;
    bool dst_nv12;
    unsigned src_bits;
    unsigned wave5_inst;
    unsigned wave5_idx;
    uint64_t wave5_epoch;
    bool joined;
    unsigned owner_core;
    uint64_t owner_epoch, producer_epoch;
    uint8_t *pixels;
    uint32_t input[0x100 / 4];
    uint32_t output[0x100 / 4];
    uint32_t geometry[0x100 / 4];
    unsigned core;
    unsigned outputs_armed;
    uint64_t requests;
    uint64_t jobs;
    uint64_t bytes;
    uint64_t refusals;
    uint64_t dumps;
    const char *last_refusal;
} Z63Playback;

static Z63Playback z63_pb;

/* A SOURCE surface this model may read: a decoder/PB1518 plane, inside the
 * image banks, 32-byte aligned, and no larger than the 64 MiB the Z 8
 * allows one surface. The producer side really is 32-byte aligned (measured
 * 0x8b1eba800 / 0x8b2068d00), so this check stays strict. */
static bool z63_pb_span(NikonZ9State *s, uint64_t p, uint64_t n)
{
    return n && n <= 64 * MiB && !(p & 31) && dma_ram_range(s, p, n);
}

/* A DESTINATION (B4) plane. The firmware's real output pair is
 * 0xa295a231e / 0xa2964cb1e -- both 30 mod 32, i.e. a 32-byte base with a
 * -2 bias -- and the accepted mainline binary moves them (r03-baseline
 * `resize job=1 ... dst=0xa295a231e moved=yes`). A 32-byte test is
 * therefore WRONG for a destination; NV16 only needs 2-byte (chroma pair)
 * alignment. A genuinely illegal destination (odd address, outside RAM, or
 * larger than 64 MiB) is still refused. */
static bool z63_pb_dst_span(NikonZ9State *s, uint64_t p, uint64_t n)
{
    return n && n <= 64 * MiB && !(p & 1) && dma_ram_range(s, p, n);
}

/* Every non-zero word of the four A1/B4/F/E banks plus the decoder's own
 * view, for the first few jobs only. A refusal has to name what it read. */
static void z63_pb_dump(NikonZ9State *s, const char *why)
{
    static const unsigned idx[4] = { Z63_PB_A1, Z63_PB_B4, Z63_PB_F, Z63_PB_E };

    if (z63_pb.dumps++ >= 3) {
        return;
    }
    fprintf(stderr, "Z63_PLAYBACK dump (%s):\n", why);
    for (unsigned i = 0; i < 4; i++) {
        const uint32_t *c = s->engine1542_config[idx[i]];

        fprintf(stderr, "  inst%u:", idx[i]);
        for (unsigned k = 0; k < 0x100 / 4; k++) {
            if (c[k]) {
                fprintf(stderr, " +%02x=%08x", k * 4, c[k]);
            }
        }
        fprintf(stderr, "\n");
    }
    for (unsigned b = 0; b < 2; b++) {
        const uint32_t *c = s->engine15e2_config[b];

        fprintf(stderr, "  jdec%u phase=%u fmt=%u w=%u h=%u yp=%u cp=%u "
                "y=0x%" PRIx64 " c=0x%" PRIx64 "\n", b,
                s->z63_jdec_phase[b], c[0] & 7, c[0x418 / 4], c[0x41c / 4],
                c[0x410 / 4], c[0x414 / 4],
                (uint64_t)c[0x430 / 4] << 4, (uint64_t)c[0x434 / 4] << 4);
    }
}

static bool z63_pb_refuse(NikonZ9State *s, const char *why)
{
    z63_pb.output_valid = false;
    z63_pb.last_refusal = why;
    z63_pb.refusals++;
    fprintf(stderr, "Z63_PLAYBACK refused: %s\n", why);
    z63_pb_dump(s, why);
    return false;
}

/* All four spans, including cross-plane source/destination aliases. */
static bool z63_pb_disjoint(const uint64_t *p, const uint64_t *n)
{
    for (unsigned k = 0; k < 4; k++) {
        for (unsigned j = 0; j < k; j++) {
            if (p[k] < p[j] + n[j] && p[j] < p[k] + n[k]) {
                return false;
            }
        }
    }
    return true;
}

static bool z63_pb_owner_valid(NikonZ9State *s)
{
    if (z63_pb.source_is_wave5) {
        return z63_wave5_dec_owner_valid(s, z63_pb.wave5_inst,
                                         z63_pb.wave5_idx, z63_pb.wave5_epoch);
    }
    unsigned c = z63_pb.owner_core;

    return c < 2 && s->z63_jdec_phase[c] == 2 && z63_pb_decode_valid[c] &&
           z63_pb.owner_epoch == z63_pb_decode_epoch[c] &&
           z63_pb.producer_epoch == z63_pb1518_generation;
}

/* An exact local decoder surface, or a fully covered 1518 receipt. */
static int z63_pb_owner(NikonZ9State *s, const uint32_t *a)
{
    uint64_t y = capture_nv16_address(a, 0x20);
    uint64_t uv = capture_nv16_address(a, 0x28);
    unsigned w = a[0x4c / 4], h = a[0x50 / 4], p = a[0x38 / 4];

    for (unsigned k = 0; k < 2; k++) {
        const uint32_t *c = s->engine15e2_config[k];
        if (s->z63_jdec_phase[k] == 2 && z63_pb_decode_valid[k] && (c[0] & 7) == 1 &&
            y == (uint64_t)c[0x430 / 4] << 4 &&
            uv == (uint64_t)c[0x434 / 4] << 4 &&
            w == c[0x418 / 4] && h == c[0x41c / 4] &&
            p == c[0x410 / 4] && p == c[0x414 / 4]) {
            return k;
        }
    }
    const Z63Pb1518Receipt *r = &z63_pb1518_receipt;
    if (r->valid && r->core < 2 && s->z63_jdec_phase[r->core] == 2 && z63_pb_decode_valid[r->core] &&
        r->epoch == z63_pb_decode_epoch[r->core] &&
        y == r->y && uv == r->uv && w == r->w && h == r->h && p == r->pitch) {
        return r->core;
    }
    return -1;
}

/* Zoom has exactly one edge: 0x10 output -> 0x50 crop. The producer
 * owns active pixels, never row padding. No RAM-only recursive route. */
static bool z63_pb_zoom_join(NikonZ9State *s, const uint32_t *a)
{
    const uint32_t *b = z63_pb.output, *f = z63_pb.geometry;
    uint64_t y = capture_nv16_address(a, 0x20);
    uint64_t uv = capture_nv16_address(a, 0x28);
    uint64_t py = capture_nv16_address(b, 0x20);
    uint64_t pc = capture_nv16_address(b, 0x28);
    unsigned p = a[0x38 / 4], w = a[0x4c / 4], h = a[0x50 / 4];
    uint64_t offset, row, x;

    if (!z63_pb.output_valid || z63_pb.joined || !z63_pb_owner_valid(s) ||
        (a[1] & ~3u) != 0x5000 || (z63_pb.input[1] & ~3u) != 0x1000 ||
        p != b[0x38 / 4] || !p || y < py || uv < pc || y-py != uv-pc) {
        return false;
    }
    offset = y - py;
    row = offset / p;
    x = offset % p;
    return !(x & 1) && x < f[0x2c / 4] && row < f[0x30 / 4] &&
           w <= f[0x2c / 4]-x && h <= f[0x30 / 4]-row;
}

static bool z63_pb_prepare(NikonZ9State *s, const uint32_t *a,
                           const uint32_t *b, const uint32_t *f)
{
    unsigned w = a[0x4c / 4], h = a[0x50 / 4], ip = a[0x38 / 4];
    unsigned ow = f[0x2c / 4], oh = f[0x30 / 4], op = b[0x38 / 4];
    unsigned selector = a[1] & ~3u;
    uint64_t p[4] = {capture_nv16_address(a, 0x20), capture_nv16_address(a, 0x28),
                    capture_nv16_address(b, 0x20), capture_nv16_address(b, 0x28)};
    uint64_t n[4];
    int owner;
    bool joined;
    uint8_t *pixels;
    size_t ni;

    if (z63_pb.requested || z63_pb.active ||
        (s->engine1542_pending[1] & 0x10011) ||
        (s->engine1542_pending[7] & 0x1000) ||
        (s->engine1542_pending[14] & 0x11) ||
        (s->engine1542_pending[11] & 0x20)) {
        return z63_pb_refuse(s, "pending owner or active request");
    }
    bool w5_fmt = (a[3] == 0x31000200 || a[3] == 0x31000000) &&
                  (b[3] == 0x11000000 || b[3] == 0x41400010 || b[3] == 0x41000010);
    bool nv16_fmt = (a[3] == 0x71000010 && b[3] == 0x41400010);
    if ((selector != 0x1000 && selector != 0x5000) ||
        (a[1] != selector && a[1] != (selector | 2)) ||
        a[2] != (selector << 16) || (!nv16_fmt && !w5_fmt) ||
        a[4] != 1 || a[0x40 / 4] != 0x22 ||
        b[4] != 1 || b[0x40 / 4] != 0x22) {
        return z63_pb_refuse(s, "unmatched stopped NV16 selector/format group");
    }
    unsigned src_bits = (w5_fmt && a[3] == 0x31000200) ? 10u : 8u;
    unsigned min_ip = (src_bits == 10u) ? ((w + 2u) / 3u * 4u) : w;
    if (!w || !h || !ow || !oh || ((w | h | ow | oh) & 1) ||
        w > 16384 || h > 8192 || ow > 16384 || oh > 8192 ||
        ip < min_ip || ip > 32768 || op < ow || op > 32768 ||
        a[0x3c / 4] != ip || b[0x3c / 4] != op) {
        return z63_pb_refuse(s, "extent/pitch/evenness mismatch");
    }
    bool dst_nv12 = (f[0] == 0);
    if ((!dst_nv12 && f[0] != 2) || (dst_nv12 && !w5_fmt) ||
        f[1] != 1 || f[0x24 / 4] || f[0x28 / 4] ||
        !f[0x18 / 4] || f[0x18 / 4] > w ||
        !f[0x1c / 4] || f[0x1c / 4] > h ||
        !f[0x10 / 4] || !f[0x14 / 4] || f[0x20 / 4] > 7 ||
        capture_nv16_coordinate(f, ow-1, false) >= f[0x18 / 4] ||
        capture_nv16_coordinate(f, oh-1, true) >= f[0x1c / 4]) {
        return z63_pb_refuse(s, "F grid outside input rectangle");
    }
    bool is_wave5 = false;
    unsigned w5_inst = 0, w5_idx = 0, w5_depth = 8;
    uint64_t w5_epoch = 0;
    owner = -1;
    joined = false;
    if (w5_fmt) {
        is_wave5 = z63_wave5_dec_owner_match(s, p[0], p[1], w, h, ip,
                                             &w5_inst, &w5_idx, &w5_epoch, &w5_depth);
        if (!is_wave5) {
            return z63_pb_refuse(s, "no active Wave5 linear display owner");
        }
    } else {
        owner = z63_pb_owner(s, a);
        joined = z63_pb_zoom_join(s, a);
        if (joined) {
            owner = z63_pb.owner_core;
        }
        if (owner < 0) {
            return z63_pb_refuse(s, "no current decoder/1518 owner or single zoom join");
        }
    }
    unsigned src_ch_h = is_wave5 ? (h / 2) : h;
    unsigned dst_ch_h = dst_nv12 ? (oh / 2) : oh;
    n[0] = is_wave5 ? ((uint64_t)ip * h) : ((uint64_t)ip * (h-1) + w);
    n[1] = is_wave5 ? ((uint64_t)ip * src_ch_h) : ((uint64_t)ip * (h-1) + w);
    n[2] = (uint64_t)op * (oh-1) + ow;
    n[3] = (uint64_t)op * (dst_ch_h-1) + ow;
    for (unsigned k = 0; k < 4; k++) {
        bool source32 = (k < 2) && !joined;
        bool ok = source32 ? z63_pb_span(s, p[k], n[k])
                           : z63_pb_dst_span(s, p[k], n[k]);
        if (!ok || p[k] > UINT64_MAX-n[k]) {
            return z63_pb_refuse(s, "unaligned/oversized/non-RAM plane");
        }
    }
    if (!z63_pb_disjoint(p, n)) {
        return z63_pb_refuse(s, "overlapping plane spans");
    }
    ni = (size_t)ip * h;
    size_t nc = (size_t)ip * src_ch_h;
    pixels = g_malloc0(ni + nc);
    if (is_wave5) {
        if (address_space_read(&address_space_memory, p[0],
                               MEMTXATTRS_UNSPECIFIED, pixels, ni) != MEMTX_OK ||
            address_space_read(&address_space_memory, p[1],
                               MEMTXATTRS_UNSPECIFIED, pixels + ni, nc) != MEMTX_OK) {
            g_free(pixels);
            z63_pb.output_valid = false;
            return z63_pb_refuse(s, "source DMA failed");
        }
    } else {
        for (unsigned r = 0; r < h; r++) {
            if (address_space_read(&address_space_memory, p[0]+(uint64_t)r*ip,
                                   MEMTXATTRS_UNSPECIFIED, pixels+(size_t)r*ip, w) != MEMTX_OK ||
                address_space_read(&address_space_memory, p[1]+(uint64_t)r*ip,
                                   MEMTXATTRS_UNSPECIFIED, pixels+ni+(size_t)r*ip, w) != MEMTX_OK) {
                g_free(pixels);
                z63_pb.output_valid = false;
                return z63_pb_refuse(s, "source DMA failed");
            }
        }
    }
    g_free(z63_pb.pixels);
    z63_pb.pixels = pixels;
    z63_pb.output_valid = false;
    z63_pb.source_is_wave5 = is_wave5;
    z63_pb.src_nv12 = is_wave5;
    z63_pb.dst_nv12 = dst_nv12;
    z63_pb.src_bits = src_bits;
    z63_pb.wave5_inst = w5_inst;
    z63_pb.wave5_idx = w5_idx;
    z63_pb.wave5_epoch = w5_epoch;
    z63_pb.joined = joined;
    z63_pb.owner_core = is_wave5 ? 0 : (unsigned)owner;
    z63_pb.owner_epoch = is_wave5 ? w5_epoch : z63_pb_decode_epoch[owner];
    z63_pb.producer_epoch = z63_pb1518_generation;
    z63_pb.have_target = true;
    memcpy(z63_pb.input, a, sizeof(z63_pb.input));
    memcpy(z63_pb.output, b, sizeof(z63_pb.output));
    memcpy(z63_pb.geometry, f, sizeof(z63_pb.geometry));
    z63_pb.requested = z63_pb.active = true;
    z63_pb.requests++;
    return true;
}

/* Z8 source-14 finite E request: functional Y bins from accepted A1
 * input, never from scanout or row padding. Not physical ISP routing/timing.
 * Owner is the active synchronous playback transfer; pending E blocks reuse.
 * Only the luma request is established, so RGB/other sources stay pending. */
static void z63_pb_histogram(NikonZ9State *s)
{
    const uint32_t *e = s->engine1542_config[Z63_PB_E];
    const uint32_t *a = z63_pb.input;
    unsigned w = a[0x4c / 4], h = a[0x50 / 4], pitch = a[0x38 / 4];

    if (!z63_pb.active || !z63_pb.pixels || !s->z63_e_armed ||
        !(e[0] & 1) || ((e[1] >> 4) & 15) != 14 || !(e[2] & 1) ||
        !(e[0x50 / 4] & 1) || (s->engine1542_pending[Z63_PB_E] & 0x11)) {
        return;
    }
    memset(s->raw_histogram, 0, sizeof(s->raw_histogram));
    for (unsigned y = 0; y < h; y++) {
        for (unsigned x = 0; x < w; x++) {
            uint8_t lv = z63_pb.source_is_wave5
                ? video_preview_sample(z63_pb.pixels, pitch, x, y, z63_pb.src_bits)
                : z63_pb.pixels[(size_t)y * pitch + x];
            uint32_t *bin = &s->raw_histogram[0][lv];

            if (*bin < 0xffffff) {
                (*bin)++;
            }
        }
    }
    s->raw_histogram_source = 14;
    s->raw_histogram_luma = true;
    s->raw_histogram_samples = (uint64_t)w * h;
    s->raw_histogram_frames++;
    s->z63_e_armed = false;
    /* All bins are committed before the original cause0 is made visible.
     * No client-end bit4 or fabricated data event is published. */
    s->engine1542_pending[Z63_PB_E] |= 1;
}

static bool z63_pb_run(NikonZ9State *s)
{
    const uint32_t *a = z63_pb.input, *b = z63_pb.output, *f = z63_pb.geometry;
    unsigned ip = a[0x38 / 4], ih = a[0x50 / 4], op = b[0x38 / 4];
    unsigned ow = f[0x2c / 4], oh = f[0x30 / 4];
    uint64_t y = capture_nv16_address(b, 0x20), uv = capture_nv16_address(b, 0x28);
    size_t ni = (size_t)ip * ih, no = (size_t)ow * oh;
    uint8_t *out;
    bool ok = true;

    if (!z63_pb.requested || z63_pb.outputs_armed != 2 || !z63_pb.pixels) {
        return false;
    }
    z63_pb.output_valid = false;
    if (!z63_pb_owner_valid(s)) {
        ok = false;
        goto done;
    }
    unsigned dst_sub = z63_pb.dst_nv12 ? 2u : 1u;
    unsigned dst_ch_h = oh / dst_sub;
    size_t noc = (size_t)ow * dst_ch_h;
    out = g_malloc(no + noc);
    if (z63_pb.source_is_wave5) {
        unsigned bits = z63_pb.src_bits;
        for (unsigned r = 0; r < oh; r++) {
            unsigned sy = capture_nv16_coordinate(f, r, true);
            for (unsigned x = 0; x < ow; x++) {
                unsigned sx = capture_nv16_coordinate(f, x, false);
                out[(size_t)r*ow+x] = video_preview_sample(z63_pb.pixels, ip, sx, sy, bits);
            }
        }
        for (unsigned r = 0; r < dst_ch_h; r++) {
            unsigned sy = capture_nv16_coordinate(f, r * dst_sub, true) / 2;
            for (unsigned x = 0; x < ow; x += 2) {
                unsigned sx = capture_nv16_coordinate(f, x, false) & ~1u;
                out[no+(size_t)r*ow+x] = video_preview_sample(z63_pb.pixels + ni, ip, sx, sy, bits);
                out[no+(size_t)r*ow+x+1] = video_preview_sample(z63_pb.pixels + ni, ip, sx + 1, sy, bits);
            }
        }
    } else {
        for (unsigned r = 0; r < oh; r++) {
            unsigned sy = capture_nv16_coordinate(f, r, true);
            for (unsigned x = 0; x < ow; x++) {
                unsigned sx = capture_nv16_coordinate(f, x, false);
                out[(size_t)r*ow+x] = z63_pb.pixels[(size_t)sy*ip+sx];
            }
            for (unsigned x = 0; x < ow; x += 2) {
                unsigned sx = capture_nv16_coordinate(f, x, false) & ~1u;
                out[no+(size_t)r*ow+x] = z63_pb.pixels[ni+(size_t)sy*ip+sx];
                out[no+(size_t)r*ow+x+1] = z63_pb.pixels[ni+(size_t)sy*ip+sx+1];
            }
        }
    }
    for (unsigned r = 0; ok && r < oh; r++) {
        ok = address_space_write(&address_space_memory, y+(uint64_t)r*op,
                MEMTXATTRS_UNSPECIFIED, out+(size_t)r*ow, ow) == MEMTX_OK;
    }
    for (unsigned r = 0; ok && r < dst_ch_h; r++) {
        ok = address_space_write(&address_space_memory, uv+(uint64_t)r*op,
                MEMTXATTRS_UNSPECIFIED, out+no+(size_t)r*ow, ow) == MEMTX_OK;
    }
    g_free(out);
done:
    if (ok) {
        z63_pb_histogram(s);
    }
    g_free(z63_pb.pixels);
    z63_pb.pixels = NULL;
    z63_pb.requested = z63_pb.active = false;
    if (!ok) {
        return z63_pb_refuse(s, "owner epoch changed or destination DMA failed");
    }
    z63_pb.jobs++;
    z63_pb.bytes += no + noc;
    z63_pb.output_valid = !z63_pb.source_is_wave5;
    s->engine1542_pending[Z63_PB_A1] |= z63_pb.source_is_wave5 ? 0x11 : 0x10011;
    s->engine1542_pending[Z63_PB_B4] |= 0x1000;
    raw_pipeline_irq_update(s);
    fprintf(stderr, "Z63_PLAYBACK job=%" PRIu64 " route=%s bytes=%zu epoch=%" PRIu64 "\n",
            z63_pb.jobs, z63_pb.source_is_wave5 ? "wave5-video" :
            (z63_pb.joined ? "zoom-join" :
             ((a[1] & ~3u) == 0x1000 ? "zoom-producer" : "overview")),
            no + noc, z63_pb.owner_epoch);
    return true;
}

/* The A1 command word. Called from engine1542_write for instance 1 at +4
 * before that function's strictness rule, and only answers for the four
 * command values this route uses; anything else falls through unchanged. */
static bool z63_pb_control(NikonZ9State *s, hwaddr addr, uint64_t value,
                           unsigned size)
{
    uint32_t *a = s->engine1542_config[Z63_PB_A1];

    if (size != 4 || (addr & 3)) {
        return false;
    }
    if (value != 0x1001 && value != 0x1000 && value != 0x5001 && value != 0x5000) {
        return false;
    }
    if ((a[1] & ~3u) != (value & ~3u) || a[2] != ((a[1] & ~3u) << 16)) {
        return z63_pb_refuse(s, "an A1 command word that does not match its "
                                "own selector words");
    }
    if (value & 1) {
        if (!z63_pb_prepare(s, a, s->engine1542_config[Z63_PB_B4],
                            s->engine1542_config[Z63_PB_F])) {
            return false;
        }
        a[1] = value;
        z63_pb.outputs_armed = 2;
        return z63_pb_run(s);
    }
    {
        bool active = z63_pb.active;

        z63_pb.output_valid = false;
        z63_pb.requested = false;
        z63_pb.active = false;
        g_free(z63_pb.pixels);
        z63_pb.pixels = NULL;
        a[1] = value;
        /* A cancelled request creates no output cause; the quiescent input
         * publishes its finite end the way the Z 8 clears flag 0x10. */
        if (active) {
            s->engine1542_pending[Z63_PB_A1] |= 0x10000;
            raw_pipeline_irq_update(s);
        }
    }
    return true;
}

#endif /* HW_ARM_NIKON_Z63_PLAYBACK_H */
