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
    bool stop_ack_armed;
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

/* Runtime-only cache of 1-hop 0x1000 zoom-producer outputs for the current
 * live jdec/1518 epoch (not in VMState; 0 wire-format change). Firmware reuses
 * a cached zoom-producer surface across double-buffered zoom-join renders,
 * panning, and zoom-out transitions while jdec1 remains valid (BUG-S39-09). */
#define Z63_PB_PROD_SLOTS 4u
typedef struct Z63PbProdEntry {
    bool valid;
    unsigned owner_core;
    uint64_t owner_epoch;
    uint64_t producer_epoch;
    uint64_t py, pc;
    uint64_t y_span, c_span;
    unsigned pitch, ow, oh;
} Z63PbProdEntry;
static Z63PbProdEntry z63_pb_prod[Z63_PB_PROD_SLOTS];
static unsigned z63_pb_prod_next;
static bool z63_pb_source_is_subrect;

static void z63_pb_prod_invalidate_overlap(uint64_t dst, uint64_t len)
{
    if (!len) {
        return;
    }
    for (unsigned i = 0; i < Z63_PB_PROD_SLOTS; i++) {
        Z63PbProdEntry *e = &z63_pb_prod[i];
        if (!e->valid) {
            continue;
        }
        bool hit_y = e->y_span &&
            (dst < e->py ? (e->py - dst < len) : (dst - e->py < e->y_span));
        bool hit_c = e->c_span &&
            (dst < e->pc ? (e->pc - dst < len) : (dst - e->pc < e->c_span));
        if (hit_y || hit_c) {
            e->valid = false;
        }
    }
}

static void z63_pb_prod_record(unsigned owner_core, uint64_t owner_epoch,
                               uint64_t producer_epoch, uint64_t py, uint64_t pc,
                               unsigned pitch, unsigned ow, unsigned oh)
{
    if (!pitch || !ow || !oh || pitch < ow) {
        return;
    }
    uint64_t span = (uint64_t)pitch * (oh - 1) + ow;
    z63_pb_prod_invalidate_overlap(py, span);
    z63_pb_prod_invalidate_overlap(pc, span);
    unsigned slot = z63_pb_prod_next++ % Z63_PB_PROD_SLOTS;
    for (unsigned i = 0; i < Z63_PB_PROD_SLOTS; i++) {
        if (!z63_pb_prod[i].valid) {
            slot = i;
            break;
        }
    }
    z63_pb_prod[slot] = (Z63PbProdEntry){
        .valid = true,
        .owner_core = owner_core,
        .owner_epoch = owner_epoch,
        .producer_epoch = producer_epoch,
        .py = py,
        .pc = pc,
        .y_span = span,
        .c_span = span,
        .pitch = pitch,
        .ow = ow,
        .oh = oh,
    };
}

static void z63_pb_reset(void)
{
    g_free(z63_pb.pixels);
    memset(&z63_pb, 0, sizeof(z63_pb));
    memset(z63_pb_prod, 0, sizeof(z63_pb_prod));
    z63_pb_prod_next = 0;
    z63_pb_source_is_subrect = false;
    memset(z63_pb_decode_valid, 0, sizeof(z63_pb_decode_valid));
    memset(z63_pb_decode_epoch, 0, sizeof(z63_pb_decode_epoch));
    z63_pb1518_generation = 0;
    memset(&z63_pb1518_receipt, 0, sizeof(z63_pb1518_receipt));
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
        if (!n[k]) {
            continue;
        }
        for (unsigned j = 0; j < k; j++) {
            if (!n[j]) {
                continue;
            }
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

static bool z63_pb_rect_within(NikonZ9State *s, uint64_t dy, uint64_t dc,
                               unsigned dw, unsigned dh, unsigned dp,
                               uint64_t y, uint64_t uv,
                               unsigned w, unsigned h, unsigned p,
                               bool *is_subrect)
{
    if (!dw || !dh || !dp || dp < dw || !w || !h || p != dp ||
        y < dy || uv < dc || (y - dy) != (uv - dc)) {
        return false;
    }
    if (y == dy && w == dw && h == dh) {
        *is_subrect = false;
        return true;
    }
    /* High-magnification playback zoom (>=100% and panning) crops an active
     * sub-rectangle directly from the owned 32-byte-aligned decoder surface
     * with even horizontal offset x (chroma-pair aligned, BUG-S39-09). */
    uint64_t offset = y - dy;
    uint64_t row = offset / dp;
    uint64_t x = offset % dp;
    uint64_t base_span = (uint64_t)dp * (dh - 1) + dw;
    if ((x & 1) || x >= dw || row >= dh || w > dw - x || h > dh - row ||
        dy > UINT64_MAX - base_span || dc > UINT64_MAX - base_span ||
        !z63_pb_span(s, dy, base_span) || !z63_pb_span(s, dc, base_span)) {
        return false;
    }
    *is_subrect = true;
    return true;
}

/* An exact local decoder surface (or strictly contained active sub-rectangle
 * crop for >=100% playback zoom), or a fully covered 1518 receipt. */
static int z63_pb_owner(NikonZ9State *s, const uint32_t *a, bool *is_subrect)
{
    uint64_t y = capture_nv16_address(a, 0x20);
    uint64_t uv = capture_nv16_address(a, 0x28);
    unsigned w = a[0x4c / 4], h = a[0x50 / 4], p = a[0x38 / 4];

    *is_subrect = false;
    for (unsigned k = 0; k < 2; k++) {
        const uint32_t *c = s->engine15e2_config[k];
        if (s->z63_jdec_phase[k] == 2 && z63_pb_decode_valid[k] && (c[0] & 7) == 1 &&
            c[0x410 / 4] == c[0x414 / 4] &&
            z63_pb_rect_within(s, (uint64_t)c[0x430 / 4] << 4,
                               (uint64_t)c[0x434 / 4] << 4,
                               c[0x418 / 4], c[0x41c / 4], c[0x410 / 4],
                               y, uv, w, h, p, is_subrect)) {
            return k;
        }
    }
    const Z63Pb1518Receipt *r = &z63_pb1518_receipt;
    if (r->valid && r->core < 2 && s->z63_jdec_phase[r->core] == 2 && z63_pb_decode_valid[r->core] &&
        r->epoch == z63_pb_decode_epoch[r->core] &&
        z63_pb_rect_within(s, r->y, r->uv, r->w, r->h, r->pitch,
                           y, uv, w, h, p, is_subrect)) {
        return r->core;
    }
    return -1;
}

/* Zoom has at most one hop: 0x10 producer output -> 0x50 crop. The producer
 * owns active pixels, never row padding. No RAM-only recursive route. */
static bool z63_pb_zoom_join(NikonZ9State *s, const uint32_t *a, int *out_owner)
{
    const uint32_t *b = z63_pb.output, *f = z63_pb.geometry;
    uint64_t y = capture_nv16_address(a, 0x20);
    uint64_t uv = capture_nv16_address(a, 0x28);
    uint64_t py = capture_nv16_address(b, 0x20);
    uint64_t pc = capture_nv16_address(b, 0x28);
    unsigned p = a[0x38 / 4], w = a[0x4c / 4], h = a[0x50 / 4];
    uint64_t offset, row, x;

    if ((a[1] & ~3u) != 0x5000 || !p || !w || !h) {
        return false;
    }
    if (z63_pb.output_valid && !z63_pb.joined && z63_pb_owner_valid(s) &&
        (z63_pb.input[1] & ~3u) == 0x1000 &&
        p == b[0x38 / 4] && y >= py && uv >= pc && y - py == uv - pc) {
        offset = y - py;
        row = offset / p;
        x = offset % p;
        if (!(x & 1) && x < f[0x2c / 4] && row < f[0x30 / 4] &&
            w <= f[0x2c / 4] - x && h <= f[0x30 / 4] - row) {
            *out_owner = (int)z63_pb.owner_core;
            return true;
        }
    }
    for (unsigned i = 0; i < Z63_PB_PROD_SLOTS; i++) {
        const Z63PbProdEntry *e = &z63_pb_prod[i];
        if (!e->valid || e->owner_core >= 2 ||
            s->z63_jdec_phase[e->owner_core] != 2 ||
            !z63_pb_decode_valid[e->owner_core] ||
            e->owner_epoch != z63_pb_decode_epoch[e->owner_core] ||
            e->producer_epoch != z63_pb1518_generation) {
            continue;
        }
        if (p != e->pitch || y < e->py || uv < e->pc || y - e->py != uv - e->pc) {
            continue;
        }
        offset = y - e->py;
        row = offset / p;
        x = offset % p;
        if (!(x & 1) && x < e->ow && row < e->oh &&
            w <= e->ow - x && h <= e->oh - row) {
            *out_owner = (int)e->owner_core;
            return true;
        }
    }
    return false;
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
    bool subrect = false;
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
    /* FUN_40c27a50 writes (param_2[10] & 3) << 16 into B4 +0x0c: bit 17
     * (0x00020000 -> 0x41420010, FUN_408147ec) suppresses chroma output DMA
     * for single-plane Y-only downscale (e.g. 6048x4032 -> 384x256 playback
     * zoom face-detect/PiP buffer at 0xa007e0000, BUG-S39-09). */
    bool dst_y_only = (a[3] == 0x71000010 && b[3] == 0x41420010);
    bool nv16_fmt = (a[3] == 0x71000010 && (b[3] == 0x41400010 || dst_y_only));
    if ((selector != 0x1000 && selector != 0x5000) ||
        (a[1] != selector && a[1] != (selector | 2)) ||
        a[2] != (selector << 16) || (!nv16_fmt && !w5_fmt) ||
        a[4] != 1 || a[0x40 / 4] != 0x22 ||
        b[4] != 1 || b[0x40 / 4] != 0x22) {
        return z63_pb_refuse(s, "unmatched stopped NV16 selector/format group");
    }
    unsigned src_bits = (w5_fmt && a[3] == 0x31000200) ? 10u : 8u;
    unsigned min_ip = (src_bits == 10u) ? ((w + 2u) / 3u * 4u)
                                        : (w5_fmt ? ROUND_UP(w, 4u) : w);
    if (!w || !h || !ow || !oh || ((w | h | ow | oh) & 1) ||
        w > 16384 || h > 8192 || ow > 16384 || oh > 8192 ||
        ip < min_ip || ip > 32768 || (w5_fmt && (ip & 3u)) ||
        op < ow || op > 32768 ||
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
        if (w5_depth != src_bits) {
            return z63_pb_refuse(s, "Wave5 bit depth mismatch");
        }
    } else {
        owner = z63_pb_owner(s, a, &subrect);
        if (owner < 0) {
            int join_owner = -1;
            joined = z63_pb_zoom_join(s, a, &join_owner);
            if (joined) {
                owner = join_owner;
                subrect = false;
            }
        }
        if (owner < 0) {
            return z63_pb_refuse(s, "no current decoder/1518 owner or single zoom join");
        }
    }
    unsigned src_ch_h = is_wave5 ? (h / 2) : h;
    unsigned dst_ch_h = dst_y_only ? 0u : (dst_nv12 ? (oh / 2) : oh);
    n[0] = is_wave5 ? ((uint64_t)ip * h) : ((uint64_t)ip * (h-1) + w);
    n[1] = is_wave5 ? ((uint64_t)ip * src_ch_h) : ((uint64_t)ip * (h-1) + w);
    n[2] = (uint64_t)op * (oh-1) + ow;
    n[3] = dst_y_only ? 0u : ((uint64_t)op * (dst_ch_h-1) + ow);
    for (unsigned k = 0; k < 4; k++) {
        if (k == 3 && dst_y_only) {
            continue;
        }
        bool source32 = (k < 2) && !joined && !subrect;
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
    size_t nc = dst_y_only ? 0u : ((size_t)ip * src_ch_h);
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
                (!dst_y_only &&
                 address_space_read(&address_space_memory, p[1]+(uint64_t)r*ip,
                                    MEMTXATTRS_UNSPECIFIED, pixels+ni+(size_t)r*ip, w) != MEMTX_OK)) {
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
    z63_pb_source_is_subrect = subrect;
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
    s->engine1542_config[Z63_PB_E][0] &= ~1u;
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
    bool dst_y_only = !z63_pb.source_is_wave5 && (b[3] == 0x41420010);
    unsigned dst_sub = z63_pb.dst_nv12 ? 2u : 1u;
    unsigned dst_ch_h = dst_y_only ? 0u : (oh / dst_sub);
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
            if (!dst_y_only) {
                for (unsigned x = 0; x < ow; x += 2) {
                    unsigned sx = capture_nv16_coordinate(f, x, false) & ~1u;
                    out[no+(size_t)r*ow+x] = z63_pb.pixels[ni+(size_t)sy*ip+sx];
                    out[no+(size_t)r*ow+x+1] = z63_pb.pixels[ni+(size_t)sy*ip+sx+1];
                }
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
    z63_pb.stop_ack_armed = true;
    bool direct_crop = !z63_pb.source_is_wave5 && !dst_y_only &&
                       !z63_pb.joined && z63_pb_source_is_subrect;
    z63_pb.output_valid = !z63_pb.source_is_wave5 && !dst_y_only;
    if (!z63_pb.source_is_wave5 && !dst_y_only && !z63_pb.joined &&
        (a[1] & ~3u) == 0x1000) {
        z63_pb_prod_record(z63_pb.owner_core, z63_pb.owner_epoch,
                           z63_pb.producer_epoch, y, uv, op, ow, oh);
    } else if (oh && ow && op >= ow) {
        uint64_t dy_span = (uint64_t)op * (oh - 1) + ow;
        z63_pb_prod_invalidate_overlap(y, dy_span);
        if (!dst_y_only && dst_ch_h) {
            z63_pb_prod_invalidate_overlap(uv, (uint64_t)op * (dst_ch_h - 1) + ow);
        }
    }
    s->engine1542_pending[Z63_PB_A1] |= z63_pb.source_is_wave5 ? 0x11 : 0x10011;
    s->engine1542_pending[Z63_PB_B4] |= 0x1000;
    raw_pipeline_irq_update(s);
    fprintf(stderr, "Z63_PLAYBACK job=%" PRIu64 " route=%s bytes=%zu epoch=%" PRIu64 "\n",
            z63_pb.jobs, z63_pb.source_is_wave5 ? "wave5-video" :
            (dst_y_only ? "zoom-y-only" :
             (z63_pb.joined ? "zoom-join" :
              (direct_crop ? "zoom-direct-crop" :
               ((a[1] & ~3u) == 0x1000 ? "zoom-producer" : "overview")))),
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
        bool need_stop_ack = z63_pb.active || z63_pb.stop_ack_armed;

        z63_pb.output_valid = false;
        z63_pb.requested = false;
        z63_pb.active = false;
        z63_pb.stop_ack_armed = false;
        s->z63_e_armed = false;
        if (((s->engine1542_config[Z63_PB_E][1] >> 4) & 15) == 14) {
            s->engine1542_config[Z63_PB_E][0] &= ~1u;
        }
        g_free(z63_pb.pixels);
        z63_pb.pixels = NULL;
        a[1] = value;
        /* A cancelled or completed start publishes its finite stop-ack once
         * on running/armed -> stopped transition; repeated stops are no-ops. */
        if (need_stop_ack) {
            s->engine1542_pending[Z63_PB_A1] |= 0x10000;
            raw_pipeline_irq_update(s);
        }
    }
    return true;
}

#endif /* HW_ARM_NIKON_Z63_PLAYBACK_H */
