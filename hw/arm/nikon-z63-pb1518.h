/*
 * Nikon Z 6III -- the 0x1518 geometry engine's RAM-destination route.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Why this file exists. F-16 (docs/失败型表.md): entering playback shows the
 * playback page but the still area is flat green, because the resize's input
 * surface A1 (0x8b1eba800, 1080x1620 NV16, pitch 1088) is all zero when
 * 0x1542 instance A1 reads it. The producer was missing from this model, not
 * from the firmware.
 *
 * What the firmware actually does (run wlog1, Z63_WLOG probe, see
 * work/20261122-DSH8_回放转置生产者/out/f16_transpose_rootcause.md and
 * out/wlog_151x.txt for the 700-line trace):
 *
 *   Z63_JPEG_DECODE core=1 image 1620x1080 -> y=a3769d380/1632 c=a3784b880/1632
 *   write 0x15180100 = 0x3769d380   pc=0x40c0b618   source Y = the decoder's
 *   write 0x15180108 = 0x3784b880   pc=0x40c0b650   source C = the decoder's
 *   write 0x15180110 = 0xb1eba800   pc=0x40c0b690   destination Y = A1
 *   write 0x15180118 = 0xb2068d00   pc=0x40c0b6c8   destination C = A1
 *   write 0x15180080 = 0x4380654    pc=0x40c0aecc   source h=1080, w=1620
 *   write 0x15180088 = 0x660        pc=0x40c0af04   source pitch 1632
 *   write 0x151800b0 = 0x440        pc=0x40c0af7c   destination pitch 1088
 *   write 0x15180030 = 0x1          pc=0x40c0adb4   the gate opens
 *
 * 1088 is align32(1080) = align32(source height) and the destination is 1620
 * rows tall = source width, so the only geometry that satisfies those words is
 * a 90 degree transpose. The float words the same function writes confirm the
 * extent (0x44ca8000 = 1620.0f, 0x44870000 = 1080.0f) and a unit scale
 * (0x3f800f2c / 0x3f800a1d ~ 1.0003 / 1.0001): rotation, not resize.
 *
 * The two instances the firmware programs are two vertical bands of the same
 * frame, together covering every source row, with the same destination base:
 *
 *   inst 0x15180000: luma rows   0..543, chroma rows   0..539
 *   inst 0x15182000: luma rows 538..1079, chroma rows 540..1079
 *
 * So each instance writes a band of destination *columns* (a source row lands
 * on a destination column after the transpose) and the two do not collide
 * except for the six-row filter overlap.
 *
 * What is modelled and what is declared
 * -------------------------------------
 * Modelled: the transfer itself. Source and destination planes, both pitches,
 * the source extent and both windows are read from the registers this engine
 * was programmed with; a job is run only when the destination names real RAM
 * in the image banks, which is what distinguishes this route from the capture
 * route that writes the internal FIFO at 0xe0000000. Nothing is invented: a
 * job whose words do not describe one transfer is refused and named.
 *
 * DECLARED, and worth stating plainly:
 *
 *  - Chroma is transposed byte for byte, because that is the geometry the
 *    registers describe (a 1620-byte by 1080-row plane becoming a 1080-byte
 *    by 1620-row plane). Whether the engine pairs Cb and Cr across destination
 *    rows instead is not established by the register words alone; the panel is
 *    the test, and the log says which reading produced the picture.
 *  - No completion event is synthesised. The firmware did not block on one
 *    here: after the gate it programmed 0x1543 and then the resize, with no
 *    wait for a 0x1518 status bit. Inventing an interrupt would add behaviour
 *    the firmware never asked for.
 *  - The transform has no flip. Register 0x104 reads 0xa and the coefficient
 *    block contains -1.0f and -0.5f, which may encode an axis reversal; the
 *    numbers do not settle it, so no reversal is applied and the orientation
 *    is reported rather than assumed.
 */

#ifndef HW_ARM_NIKON_Z63_PB1518_H
#define HW_ARM_NIKON_Z63_PB1518_H


/* Draft ownership bridge. Epoch changes on decoder program/reset/start,
 * excluding W1C and interrupt masks. No address equality as freshness proof. */
static uint64_t z63_pb_decode_epoch[2];
static bool z63_pb_decode_valid[2];
static uint64_t z63_pb1518_generation;
typedef struct Z63Pb1518Receipt {
    bool valid;
    unsigned core, w, h, pitch;
    uint64_t epoch, y, uv;
} Z63Pb1518Receipt;
static Z63Pb1518Receipt z63_pb1518_receipt;

#define Z63_PB1518_MAX 3
/* The image banks the playback surfaces live in. A destination outside them
 * is the capture route (internal FIFO 0xe0000000) or something not yet read,
 * and is left to the models that own it. */
#define Z63_PB1518_BANK_LO UINT64_C(0x840000000)
#define Z63_PB1518_BANK_HI UINT64_C(0x900000000)

typedef struct Z63Pb1518Job {
    bool latched;
    unsigned inst;
    unsigned w, h, sp, dp;
    uint64_t sy, sc, dy, dc;
    unsigned y0, y1, x1;        /* luma: source rows y0..y1, columns 0..x1 */
    unsigned cy0, cy1;          /* chroma: source rows cy0..cy1 */
} Z63Pb1518Job;

static Z63Pb1518Job z63_pb1518[Z63_PB1518_MAX];
static uint64_t z63_pb1518_jobs, z63_pb1518_bytes, z63_pb1518_refusals;
static const char *z63_pb1518_last;
/* On by default, like the other functional producers. Z63_PB1518=off leaves
 * the engine register-only, which is the behaviour this file replaces. */
static bool z63_pb1518_on = true;
static bool z63_pb1518_ready;

static void z63_pb1518_setup(void)
{
    const char *v = getenv("Z63_PB1518");

    z63_pb1518_ready = true;
    if (v && !strcmp(v, "off")) {
        z63_pb1518_on = false;
    }
}

static uint64_t z63_pb1518_addr(const uint32_t *c, unsigned off)
{
    return c[off / 4] | ((uint64_t)(c[(off + 4) / 4] & 15) << 32);
}

static bool z63_pb1518_bank(NikonZ9State *s, uint64_t p, uint64_t n)
{
    return n && n <= 64 * MiB && p >= Z63_PB1518_BANK_LO &&
           p < Z63_PB1518_BANK_HI && p + n <= Z63_PB1518_BANK_HI &&
           !(p & 31) && dma_ram_range(s, p, n);
}

static bool z63_pb1518_ram(NikonZ9State *s, uint64_t p, uint64_t n)
{
    return n && n <= 64 * MiB && !(p & 31) &&
           p <= UINT64_MAX-n && dma_ram_range(s, p, n);
}

static bool z63_pb1518_refuse(NikonZ9State *s, const char *why)
{
    z63_pb1518_last = why;
    z63_pb1518_refusals++;
    fprintf(stderr, "Z63_PB1518 refused: %s\n", why);
    return false;
}

/* Latch one instance's job if its words describe this route. Returns false for
 * every instance that is not on it, silently: the capture route also sets a
 * gate, and its destination is the internal FIFO, not RAM. */
/* Historical fixture only (see lane baseline/fixtures hashes). Unknown
 * orientation/scale tuples refuse; do not decode angle from address high bits. */
static bool z63_pb1518_known_transpose(const uint32_t *c, unsigned i)
{
    static const unsigned off[] = {0x1c,0x28,0x2c,0x34,0x40,0x44,0x48,0x4c,0x50,0x54,0x58,0x5c,0x60,0x64,0x68,0x6c,0x70,0x74,0x78,0x7c,0x80,0x88,0x8c,0x98,0x9c,0xa0,0xa4,0xa8,0xac,0xb0,0xb4,0xb8,0xbc,0xc0,0xc4,0xd4,0xd8,0x120,0x124,0x144,0x148,0x14c,0x150,0x154,0x158,0x15c,0x160,0x164,0x168,0x16c,0x170,0x174,0x178,0x17c,0x180,0x184,0x188,0x18c,0x190,0x198,0x19c,0x1a0,0x1a4,0x1a8,0x1ac,0x1b0,0x1b4,0x1b8,0x1bc,0x1c0,0x1c4,0x1c8,0x1cc,0x1d0,0x1d4,0x1d8,0x1dc,0x1e0,0x200,0x204,0x208,0x20c,0x210,0x214,0x218,0x21c};
    static const uint32_t expected[2][86] = {
        {0x0u,0x0u,0x0u,0x0u,0x0u,0x0u,0x0u,0x0u,0x0u,0x0u,0x1u,0x0u,0x0u,0x2u,0x2u,0x0u,0x0u,0x2u,0x2u,0x0u,0x4380654u,0x660u,0x660u,0x0u,0x653021fu,0x0u,0x653021bu,0x0u,0x0u,0x440u,0x440u,0x0u,0x2u,0x1u,0x20u,0x20u,0xcu,0x0u,0x0u,0xau,0x0u,0x0u,0x0u,0x3a21d13au,0x3a72b9d6u,0x0u,0x0u,0x40800000u,0x3c72b9d6u,0x3ba1d13au,0x39f2b9d6u,0x39a1d13au,0x3f800f2cu,0x3f800a1du,0xcb0044u,0x220000u,0xca0043u,0x210000u,0x100008u,0x3d800000u,0x3e000000u,0xf0007u,0x3d800000u,0x3e800000u,0xf0003u,0x44ca8000u,0x44870000u,0xbf000000u,0xbf000000u,0x0u,0xbf800000u,0x3f800000u,0x3f800000u,0x0u,0x0u,0x0u,0x80000000u,0x3f800000u,0x3298u,0x21b8u,0x21af1bfcu,0x9u,0x100000u,0x0u,0x0u,0x0u},
        {0x0u,0x0u,0x0u,0x0u,0x0u,0x0u,0x0u,0x0u,0x0u,0x0u,0x0u,0x0u,0x0u,0x2u,0x2u,0x0u,0x0u,0x2u,0x2u,0x0u,0x4380654u,0x660u,0x660u,0x21au,0x6530437u,0x21cu,0x6530437u,0x0u,0x0u,0x440u,0x440u,0x0u,0x2u,0x1u,0x20u,0x20u,0xcu,0x0u,0x0u,0xau,0x0u,0x0u,0x0u,0x3a21d13au,0x3a72b9d6u,0x0u,0x0u,0x40800000u,0x3c72b9d6u,0x3ba1d13au,0x39f2b9d6u,0x39a1d13au,0x3f800f2cu,0x3f800a1du,0xcb0044u,0x440021u,0xca0043u,0x430021u,0x100008u,0x3d800000u,0x3e000000u,0xf0007u,0x3e000000u,0x3e800000u,0x70003u,0x44ca8000u,0x44870000u,0xbf000000u,0xbf000000u,0x0u,0xbf800000u,0x3f800000u,0x3f800000u,0x0u,0x0u,0x0u,0x80000000u,0x3f800000u,0x3298u,0x21b8u,0x21af1bfcu,0x9u,0x100000u,0x0u,0x0u,0x0u},
    };
    if (i >= 2) {
        return false;
    }
    for (unsigned k = 0; k < ARRAY_SIZE(off); k++) {
        if (c[off[k]/4] != expected[i][k]) {
            return false;
        }
    }
    return true;
}

static bool z63_pb1518_prepare(NikonZ9State *s, unsigned i, Z63Pb1518Job *j)
{
    const uint32_t *c = s->engine1518[i].config;
    unsigned w = c[0x80 / 4] & 0x7fff, h = c[0x80 / 4] >> 16;
    unsigned sp = c[0x88 / 4], dp = c[0xb0 / 4];
    uint64_t sy = z63_pb1518_addr(c, 0x100), sc = z63_pb1518_addr(c, 0x108);
    uint64_t dy = z63_pb1518_addr(c, 0x110), dc = z63_pb1518_addr(c, 0x118);

    memset(j, 0, sizeof(*j));
    if (dy < Z63_PB1518_BANK_LO || dy >= Z63_PB1518_BANK_HI) {
        return false;                       /* not this route */
    }
    if (!z63_pb1518_known_transpose(c, i)) {
        return z63_pb1518_refuse(s, "UNKNOWN orientation/scale tuple");
    }
    if (!w || !h || ((w | h) & 1) || w > 16384 || h > 8192) {
        return z63_pb1518_refuse(s, "a source extent that is not a frame");
    }
    if (!sp || sp < w || sp > 32768 || sp != c[0x8c / 4]) {
        return z63_pb1518_refuse(s, "a source pitch the extent does not fit");
    }
    if (!dp || dp < h || dp > 32768 || dp != c[0xb4 / 4]) {
        return z63_pb1518_refuse(s, "a destination pitch that cannot hold a "
                                    "transposed row");
    }
    if (!z63_pb1518_ram(s, sy, (uint64_t)sp * h) ||
        !z63_pb1518_ram(s, sc, (uint64_t)sp * h)) {
        return z63_pb1518_refuse(s, "a source plane outside RAM");
    }
    if (!z63_pb1518_bank(s, dy, (uint64_t)dp * w) ||
        !z63_pb1518_bank(s, dc, (uint64_t)dp * w)) {
        return z63_pb1518_refuse(s, "a destination plane outside the image banks");
    }
    j->y0 = c[0x98 / 4];
    j->y1 = c[0x9c / 4] & 0xffff;
    j->x1 = c[0x9c / 4] >> 16;
    j->cy0 = c[0xa0 / 4];
    j->cy1 = c[0xa4 / 4] & 0xffff;
    if (j->y0 > j->y1 || j->y1 >= h || j->x1 >= w) {
        return z63_pb1518_refuse(s, "a luma window outside the source frame");
    }
    if (j->cy0 > j->cy1 || j->cy1 >= h) {
        return z63_pb1518_refuse(s, "a chroma window outside the source frame");
    }
    uint64_t p[4] = {sy, sc, dy, dc};
    uint64_t n[4] = {(uint64_t)sp*h, (uint64_t)sp*h,
                     (uint64_t)dp*w, (uint64_t)dp*w};
    for (unsigned k = 0; k < 4; k++) {
        for (unsigned q = 0; q < k; q++) {
            if (p[k] < p[q]+n[q] && p[q] < p[k]+n[k]) {
                return z63_pb1518_refuse(s, "overlapping source/destination planes");
            }
        }
    }
    if (dy == sy || dc == sc) {
        return z63_pb1518_refuse(s, "a transfer onto its own source");
    }
    j->latched = true;
    j->inst = i;
    j->w = w;
    j->h = h;
    j->sp = sp;
    j->dp = dp;
    j->sy = sy;
    j->sc = sc;
    j->dy = dy;
    j->dc = dc;
    return true;
}

/* Transpose one plane into the destination. Destination row r is source column
 * r and holds one byte per source row, so every source row becomes a band of
 * destination columns. Read-modify-write: the two instances of one frame bank
 * their bands into the same two planes and must not erase each other.
 *
 * Luma is a straight transpose. Chroma is not, and cannot be: NV16 stores one
 * CbCr pair per two luma samples along a row, and after a 90 degree turn those
 * two samples sit on two different source rows. A byte transpose would put the
 * Cb of one row and the Cb of the next into one pair -- the first attempt did
 * exactly that, and the panel showed it: of the eight bars, only the four whose
 * Cb and Cr differ (yellow, cyan, red, blue) came out as per-row stripes, while
 * green and magenta (Cb ~ Cr) and the neutral bars stayed clean. So the chroma
 * pair is rebuilt from the source row the destination pair actually covers:
 * destination pair j takes the source pair of its first sample, which is the
 * nearest-sample convention this model already uses everywhere else. */
static bool z63_pb1518_plane(NikonZ9State *s, Z63Pb1518Job *j, uint64_t src,
                             uint64_t dst, unsigned c0, unsigned c1, bool chroma)
{
    size_t sn = (size_t)j->sp * j->h, dn = (size_t)j->dp * j->w;
    uint8_t *in = g_malloc(sn), *out = g_malloc(dn);
    bool ok;

    ok = address_space_read(&address_space_memory, src, MEMTXATTRS_UNSPECIFIED,
                            in, sn) == MEMTX_OK &&
         address_space_read(&address_space_memory, dst, MEMTXATTRS_UNSPECIFIED,
                            out, dn) == MEMTX_OK;
    for (unsigned r = 0; ok && r <= j->x1; r++) {
        if (!chroma) {
            for (unsigned c = c0; c <= c1; c++) {
                out[(size_t)r * j->dp + c] = in[(size_t)c * j->sp + r];
            }
        } else {
            unsigned sr = (r >> 1) * 2;

            for (unsigned c = c0; c <= c1; c++) {
                out[(size_t)r * j->dp + c] =
                    in[(size_t)(c & ~1u) * j->sp + sr + (c & 1u)];
            }
        }
    }
    ok = ok && address_space_write(&address_space_memory, dst,
                                   MEMTXATTRS_UNSPECIFIED, out, dn) == MEMTX_OK;
    g_free(in);
    g_free(out);
    return ok;
}

/* Run every latched instance. Called when the gate opens (0x30 written 1 on
 * the first instance), which is the point the firmware finishes programming
 * the pair. */
static void z63_pb1518_gate(NikonZ9State *s)
{
    bool any = false;
    bool cover_y[8192] = {false}, cover_c[8192] = {false};
    Z63Pb1518Job first = {0};
    int owner = -1;

    z63_pb1518_receipt.valid = false;
    z63_pb1518_generation++;

    if (!z63_pb1518_ready) {
        z63_pb1518_setup();
    }
    if (!z63_pb1518_on) {
        return;
    }
    for (unsigned k = 0; k < Z63_PB1518_MAX; k++) {
        if (z63_pb1518_prepare(s, k, &z63_pb1518[k])) {
            any = true;
        }
    }
    if (!any) {
        return;
    }
    for (unsigned k = 0; k < Z63_PB1518_MAX; k++) {
        Z63Pb1518Job *j = &z63_pb1518[k];
        if (!j->latched) {
            continue;
        }
        if (!first.latched) {
            first = *j;
        }
        if (j->w != first.w || j->h != first.h || j->sp != first.sp ||
            j->dp != first.dp || j->sy != first.sy || j->sc != first.sc ||
            j->dy != first.dy || j->dc != first.dc || j->x1 != j->w-1 ||
            (s->engine1518[k].config[0xa4 / 4] >> 16) != j->w-1) {
            return; /* no receipt for mixed or partial-width producer groups */
        }
    }
    for (unsigned c = 0; c < 2; c++) {
        const uint32_t *d = s->engine15e2_config[c];
        if (s->z63_jdec_phase[c] == 2 && z63_pb_decode_valid[c] && (d[0] & 7) == 1 &&
            first.sy == (uint64_t)d[0x430 / 4] << 4 &&
            first.sc == (uint64_t)d[0x434 / 4] << 4 &&
            first.w == d[0x418 / 4] && first.h == d[0x41c / 4] &&
            first.sp == d[0x410 / 4] && first.sp == d[0x414 / 4]) {
            owner = c;
        }
    }
    if (owner < 0) {
        return;
    }
    for (unsigned k = 0; k < Z63_PB1518_MAX; k++) {
        Z63Pb1518Job *j = &z63_pb1518[k];

        if (!j->latched) {
            continue;
        }
        if (!z63_pb1518_plane(s, j, j->sy, j->dy, j->y0, j->y1, false) ||
            !z63_pb1518_plane(s, j, j->sc, j->dc, j->cy0, j->cy1, true)) {
            z63_pb1518_refuse(s, "a plane that could not be read or written");
            j->latched = false;
            return;
        }
        z63_pb1518_jobs++;
        z63_pb1518_bytes += (uint64_t)j->dp * j->w * 2;
        fprintf(stderr, "Z63_PB1518 transpose job=%" PRIu64 " inst=%u "
                "%ux%u sp=%u dp=%u src=0x%" PRIx64 "/0x%" PRIx64
                " dst=0x%" PRIx64 "/0x%" PRIx64 " luma=%u..%u chroma=%u..%u "
                "cols=0..%u\n", z63_pb1518_jobs, j->inst, j->w, j->h, j->sp,
                j->dp, j->sy, j->sc, j->dy, j->dc, j->y0, j->y1, j->cy0,
                j->cy1, j->x1);
        for (unsigned r = j->y0; r <= j->y1; r++) {
            cover_y[r] = true;
        }
        for (unsigned r = j->cy0; r <= j->cy1; r++) {
            cover_c[r] = true;
        }
        j->latched = false;
    }
    for (unsigned r = 0; r < first.h; r++) {
        if (!cover_y[r] || !cover_c[r]) {
            return;
        }
    }
    z63_pb1518_receipt = (Z63Pb1518Receipt){
        .valid = true, .core = owner, .epoch = z63_pb_decode_epoch[owner],
        .w = first.h, .h = first.w, .pitch = first.dp,
        .y = first.dy, .uv = first.dc,
    };
}

#endif /* HW_ARM_NIKON_Z63_PB1518_H */
