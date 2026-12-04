/*
 * Nikon Z 6III -- scanout for the main LCD controller at 0x15480000.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * nikon-z63-display.h models this block's registers: the whole 0x4000 window
 * per unit is storage, so every offset named below already reads back what
 * the firmware wrote. What was missing was a consumer -- nothing read the
 * configured framebuffer, so a correctly programmed controller would still
 * show nothing. This file is that consumer.
 *
 * Where the register meanings come from
 * ------------------------------------
 * ../n-research/z8-qemu reversed this controller from the Z 8 3.11 image and
 * wrote it up in docs/native-lcd-controller.md and
 * docs/native-lcd-minimum-tuple.md, with a reproducible extractor and
 * per-register function provenance. It is the same block: that work names
 * resource 0x1c7 with register base 0x15480000, auxiliary reset 0x15490800
 * and LUT RAM 0x15c80000, and resource 0x1c8 with 0x15484000 / 0x15490900 /
 * 0x15c84000 -- and the Z 6III image's own descriptor table says exactly the
 * same thing, independently: `.data` 0xa02808438 holds
 * {0x1c7, 0x15480000, 0x15490800, 0x15c80000} and 0xa02808470 holds
 * {0x1c8, 0x15484000, ...}. Two images, two reversing passes, one layout.
 *
 * The offsets this file reads, all relative to a unit base:
 *
 *   0x1200 & 3    output command/status; 3 is running (nikon-z63-display.h,
 *                 z63_disp_command)
 *   0x15cc        output mode bit; selects which timing pair is live
 *   0x132c/0x1328 mode 0 output width / height (1024 x 682 on the Z 8)
 *   0x13ac/0x13a8 mode 1 output width / height (1280 x 960)
 *   0x1530        output LUT enable; nonzero means a stage this does not model
 *   0x2200 & 7    pixel format
 *   0x2204        composite canvas extent: width low 16, height bits 16..29
 *   0x2208        global destination origin: x low 16, y bits 16..29
 *   0x2640        ROI enable, bits 0..9
 *   0x2400+4*s    ROI source extent: width low 16, height bits 16..29
 *   0x2440/0x2444 slot 0 primary DMA address, low and high
 *   0x2480/0x2484 + 8*(s-1)   slots 1..9 primary DMA address
 *   0x2580+4*s    primary byte stride, low 16 bits
 *   0x2600+4*s    ROI placement relative to the destination origin
 *   0x2500/0x2504 + 8*s   format 6: the slot's alpha-plane address
 *   0x25c0+4*s    format 6: the alpha plane's byte stride
 *   0x2864/0x2868/0x286c  format 6: the YUV -> RGB matrix, one row a word
 *
 * Format 6 is the one this body's GUI uses (and the Z 9's): a 4:2:2
 * surface, bytes Y0 Y1 U V for each pixel pair, with a separate one-byte
 * alpha plane. ../z9-qemu (engine1548_scanout_fetch, WonderLantern,
 * GPL-2.0-or-later) decodes it so and is the reference for what follows;
 * re-checked against this image's own frame: the GUI clears the colour
 * plane with 0x80800000 four-byte elements (Y 0, U and V 0x80 -- black)
 * and the alpha plane with zero, the alpha plane sits exactly 1024 * 682 *
 * 2 bytes after the colour plane, and the strides are 2048 and 1024. The
 * matrix rows are signed bytes in Q6 applied to (Y, U - 128, V - 128); the
 * firmware loads 0x005a0040, 0x00d2ea40, 0x00007140 -- R = Y + 1.406 V,
 * G = Y - 0.344 U - 0.719 V, B = Y + 1.766 U, BT.601 to within a code.
 * The alpha blends the plane over black: there is no video under it yet
 * (the direct input at +0x100 is idle), which is z9's behaviour with no
 * video source too. Plane addresses at 0xc00000000 and above are bus
 * addresses, 0x400000000 above DRAM, as z9 has them; that is what puts
 * these two at 0xa1e8fe400 / 0xa1ea53400.
 *
 * What it refuses to do
 * --------------------
 * Events: while the shown unit is running, every period sets bit 0 of
 * its pending word (+0x1214) and a fetched frame sets bit 16 and clears
 * the layer request at +0x2684 -- the firmware's 0x402b39c4 writes 1 there
 * to ask for the plane's new addresses and waits for it to go -- which is
 * ../z9-qemu's engine1548_scanout_tick / _fetch. The period is this file's
 * 30 Hz, not a panel timing.
 *
 * Frame boundaries. The GUI rotates its plane among several buffers: it
 * writes the next buffer's addresses into the slot registers and then asks
 * for the switch with the layer request (+0x2684; 0x402b39c4). The slot
 * registers (+0x2400..+0x26ff) are therefore latched only at a frame
 * boundary with a request pending -- and once at the first frame -- and a
 * frame is composed from the latched copy, never from registers the
 * firmware is halfway through rewriting. Reading them live showed buffers
 * the engine was still clearing and drawing: the window flickered. The
 * frame is composed under BQL and published to the console once complete;
 * the console's own refresh does not recompose; the timer below
 * is the only producer of frames.
 *
 * It does not invent a picture. A frame is produced only when the firmware
 * has programmed a configuration this code can read honestly: a nonzero
 * output size, at least one enabled ROI slot with a nonzero DMA address and
 * stride, and a format it understands. Anything else leaves
 * the console blank and is reported once, naming the register that stopped
 * it. A blank screen that says why is worth more than a plausible image
 * assembled from defaults.
 *
 * Scaling, the overlay LUT and matrix, alpha blending between slots, indexed
 * colour and the external serializer at 0x1548d000 are all unmodelled. Slots
 * are drawn in index order with no blending, which is correct only while one
 * slot is enabled; with several, the result is "what the planes contain", not
 * "what the panel would show", and the one-shot report says so.
 */

#ifndef HW_ARM_NIKON_Z63_SCANOUT_H
#define HW_ARM_NIKON_Z63_SCANOUT_H

#include <sys/mman.h>
#include "nikon-z63-scanout-fast.h"

#define Z63_DISP_R_OUTMODE   0x15cc
#define Z63_DISP_R_W0        0x132c
#define Z63_DISP_R_H0        0x1328
#define Z63_DISP_R_W1        0x13ac
#define Z63_DISP_R_H1        0x13a8
#define Z63_DISP_R_OUTLUT    0x1530
#define Z63_DISP_R_CONTROL   0x1200
#define Z63_DISP_R_CONTROL1  0x1280
#define Z63_DISP_R_LAYERREQ  0x2684
#define Z63_DISP_R_FORMAT    0x2200
#define Z63_DISP_R_CANVAS    0x2204
#define Z63_DISP_R_ORIGIN    0x2208
#define Z63_DISP_R_ROIEN     0x2640
#define Z63_DISP_R_ROIEXT    0x2400
#define Z63_DISP_R_ADDR0_LO  0x2440
#define Z63_DISP_R_ADDR0_HI  0x2444
#define Z63_DISP_R_ADDRN_LO  0x2480
#define Z63_DISP_R_STRIDE    0x2580
#define Z63_DISP_R_PLACE     0x2600
#define Z63_DISP_R_ALPHA_LO  0x2500
#define Z63_DISP_R_ASTRIDE   0x25c0
#define Z63_DISP_R_MATRIX    0x2864
#define Z63_DISP_SLOTS       10

/*
 * Which unit: 0x15480000 is resource 0x1c7 and 0x15484000 is 0x1c8. The
 * Z 8 work calls 0x1c7 the main LCD; on this body the MCU-driven start
 * programs 0x1c8 (unit 1) with 1024 x 682 at +0x1328/+0x132c and leaves
 * unit 0 alone -- 1024 x 682 x 3 is this body's 2.1M-dot rear monitor. So
 * the scanout follows whichever unit has an output size, preferring one
 * with an enabled plane, and says when it switches.
 */
#define Z63_SCANOUT_UNITS    2

/*
 * The scanout runs off its own timer rather than off the host display's
 * refresh. A real controller scans out continuously once it is enabled, so
 * this is the more faithful arrangement, and it also means the model behaves
 * the same with -display none as with a window -- which matters because the
 * refusal messages below are the only way to see what the firmware has and
 * has not programmed yet.
 *
 * Nothing the guest can observe depends on the period: no interrupt is
 * raised and no register changes. It is a host-side refresh rate and
 * nothing more.
 */
#define Z63_SCANOUT_PERIOD_NS   (NANOSECONDS_PER_SECOND / 30)

/*
 * -machine scanout-live=<file>: the last composed frame, kept in a file the
 * host maps, for a viewer outside QEMU (the z63ui repository). Host-side only,
 * like scanout-dump, but every frame rather than once a second, and without
 * a window or VNC in this build. The layout is fixed so another process can
 * read it:
 *
 *   0     magic "Z63LIVE1", written last at open
 *   8     u32 header bytes (4096), u32 pixel capacity in bytes
 *   16    u64 sequence: odd while a write is under way, bumped by two for
 *         each change of picture, size or note (a seqlock)
 *   24    u32 width, u32 height
 *   32    u64 frames composed so far (liveness; outside the seqlock)
 *   40    i64 host wall-clock ns of the last change
 *   48    note: why there is no frame, NUL-terminated; empty with a frame
 *   4096  width x height little-endian u32 0x00RRGGBB, rows packed
 *
 * A frame identical to the last one does not move the sequence, so a reader
 * only wakes for a new picture. Little-endian host only, which is every
 * host this board is run on.
 */
#define Z63_LIVE_HEADER      4096u
#define Z63_LIVE_CAPACITY    (2048u * 2048u * 4u)

typedef struct Z63LiveHeader {
    char magic[8];
    uint32_t header_bytes;
    uint32_t capacity;
    uint64_t seq;
    uint32_t width;
    uint32_t height;
    uint64_t frames;
    int64_t host_ns;
    char note[200];
} Z63LiveHeader;

QEMU_BUILD_BUG_ON(offsetof(Z63LiveHeader, seq) != 16);
QEMU_BUILD_BUG_ON(offsetof(Z63LiveHeader, note) != 48);
QEMU_BUILD_BUG_ON(sizeof(Z63LiveHeader) > Z63_LIVE_HEADER);

typedef struct Z63Scanout {
    QemuConsole *con;
    QEMUTimer *timer;
    Z63Display *disp;
    unsigned width, height;
    char *refused;              /* the last reason a frame was refused */
    bool multi_slot_reported;
    bool lut_reported;
    bool indexed_reported;      /* lane 1 (0x05030027) named once */
    bool hw_rects_reported;     /* DISP +0x1800..+0x1b24 AF/AI rects named once */
    bool first_frame_reported;
    bool video_reported;        /* the direct input's first frame named */
    unsigned video_format;      /* ... and re-named when the source changes */
    char *video_refused;        /* why it is not drawn, named once */
    uint64_t frames_video;      /* frames composed over the direct input */
    unsigned unit;              /* the unit being shown */
    char *dump;                 /* -machine scanout-dump: a PPM, host-side */
    char *evf_dump;             /* dedicated EVF (unit 0) PPM path */
    char *evf_dump_tmp;
    uint64_t evf_frames;
    uint64_t lcd_frames;
    Z63LiveHeader *live;        /* -machine scanout-live: the mapped file */
    bool live_too_big_reported;
    uint64_t frames;
    uint64_t frames_fetched;    /* frames composed from guest planes */
    /* The slot registers as latched at the last frame boundary. */
    uint32_t layer[(0x2700 - 0x2400) / 4];
    bool latched;
    unsigned bank;             /* candidate bank captured with the layer */
    uint32_t *back;             /* the frame being composed */
    size_t back_size;
    Z63YuvaRow yuva_row;
    Z63YuvTable yuv;
    Z63VideoRow video_row;
    uint8_t *video_yrow, *video_crow;
    size_t video_ys, video_cs;
    uint8_t *dump_rgb;
    size_t dump_rgb_size;
    char *dump_tmp;
} Z63Scanout;

/* The live file's seqlock, as qemu/seqlock.h writes one. */
static void z63_live_begin(Z63LiveHeader *l)
{
    qatomic_set(&l->seq, l->seq + 1);
    smp_wmb();
}

static void z63_live_end(Z63LiveHeader *l)
{
    l->host_ns = g_get_real_time() * 1000;
    smp_wmb();
    qatomic_set(&l->seq, l->seq + 1);
}

/* A composed frame: published only if it differs from the last one. */
static void z63_scanout_live(Z63Scanout *s, const uint32_t *px,
                             unsigned w, unsigned h)
{
    Z63LiveHeader *l = s->live;
    uint32_t *dst;
    size_t bytes = (size_t)w * h * 4;

    if (!l) {
        return;
    }
    qatomic_set(&l->frames, s->frames_fetched);
    if (bytes > Z63_LIVE_CAPACITY) {
        if (!s->live_too_big_reported) {
            s->live_too_big_reported = true;
            error_report("Z63_SCANOUT: a %ux%u frame does not fit scanout-live's "
                         "%u bytes; the file keeps the last one that did",
                         w, h, Z63_LIVE_CAPACITY);
        }
        return;
    }
    dst = (uint32_t *)((uint8_t *)l + Z63_LIVE_HEADER);
    if (l->width == w && l->height == h && !l->note[0] &&
        !memcmp(dst, px, bytes)) {
        return;
    }
    z63_live_begin(l);
    l->width = w;
    l->height = h;
    l->note[0] = 0;
    memcpy(dst, px, bytes);
    z63_live_end(l);
}

/* Make and map a live file with room for `capacity` bytes of pixels. The
 * top LCD (nikon-z63-toplcd.h) publishes in the same format. */
static Z63LiveHeader *z63_live_open(const char *path, uint32_t capacity,
                                    const char *option)
{
    size_t size = Z63_LIVE_HEADER + capacity;
    Z63LiveHeader *l;
    int fd;

    fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || ftruncate(fd, size) < 0) {
        error_report("%s: cannot make '%s': %s", option, path,
                     strerror(errno));
        exit(1);
    }
    l = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (l == MAP_FAILED) {
        error_report("%s: cannot map '%s': %s", option, path,
                     strerror(errno));
        exit(1);
    }
    l->header_bytes = Z63_LIVE_HEADER;
    l->capacity = capacity;
    smp_wmb();
    memcpy(l->magic, "Z63LIVE1", 8);
    return l;
}

static void z63_scanout_refuse(Z63Scanout *s, const char *fmt, ...)
{
    va_list ap;
    char *msg;

    va_start(ap, fmt);
    msg = g_strdup_vprintf(fmt, ap);
    va_end(ap);

    /* Report each distinct reason once: the firmware programs this block in
     * stages and every stage would otherwise print on every frame. */
    if (!s->refused || strcmp(s->refused, msg)) {
        g_free(s->refused);
        s->refused = msg;
        error_report("Z63_SCANOUT: no frame -- %s", msg);
        if (s->live) {
            z63_live_begin(s->live);
            pstrcpy(s->live->note, sizeof(s->live->note), msg);
            z63_live_end(s->live);
        }
    } else {
        g_free(msg);
    }
}

static inline uint32_t z63_disp_reg(Z63Scanout *s, unsigned off)
{
    if (off == Z63_DISP_R_ADDR0_LO || off == Z63_DISP_R_ADDR0_HI) {
        unsigned bank = s->latched ? s->bank :
                        (s->disp->unit_regs[s->unit][Z63_DISP_R_BANK / 4] >> 8) & 3;
        off += bank * 8;
    }
    if (s->latched && off >= 0x2400 && off < 0x2700) {
        return s->layer[(off - 0x2400) / 4];
    }
    return s->disp->unit_regs[s->unit][off / 4];
}

/* A frame boundary: take the slot registers if a switch was requested. */
static bool z63_scanout_latch(Z63Scanout *s)
{
    uint32_t *r = s->disp->unit_regs[s->unit];

    /* Until a slot is enabled there is no frame to keep, so follow the
     * registers; after that, only a request moves the latch. */
    unsigned bank = (r[Z63_DISP_R_BANK / 4] >> 8) & 3;

    if (s->latched && bank == s->bank && !r[0x2684 / 4] &&
        (s->layer[(Z63_DISP_R_ROIEN - 0x2400) / 4] & 0x3ff)) {
        return false;
    }
    memcpy(s->layer, &r[0x2400 / 4], sizeof(s->layer));
    s->bank = bank;
    s->latched = true;
    return true;
}

/* The unit with an output size: actively running (OUTCMD==3) + enabled plane first. */
static void z63_scanout_pick(Z63Scanout *s)
{
    int running = -1, best = -1, sized = -1;

    for (unsigned u = 0; u < Z63_SCANOUT_UNITS; u++) {
        uint32_t *r = s->disp->unit_regs[u];
        unsigned mode = r[Z63_DISP_R_OUTMODE / 4] & 1;
        uint32_t w = r[(mode ? Z63_DISP_R_W1 : Z63_DISP_R_W0) / 4];
        uint32_t h = r[(mode ? Z63_DISP_R_H1 : Z63_DISP_R_H0) / 4];
        bool is_run = (r[(mode ? Z63_DISP_R_CONTROL1 : Z63_DISP_R_CONTROL) / 4] & 3u) == 3u;
        bool has_roi = (r[Z63_DISP_R_ROIEN / 4] & 0x3ffu) != 0;

        if (!w || !h) {
            continue;
        }
        if (sized < 0) {
            sized = u;
        }
        if (best < 0 && has_roi) {
            best = u;
        }
        if (running < 0 && is_run && has_roi) {
            running = u;
        }
    }
    if (running >= 0) {
        best = running;
    } else if (best < 0) {
        best = sized;
    }
    if (best >= 0 && (unsigned)best != s->unit) {
        s->unit = best;
        s->latched = false;
        error_report("Z63_SCANOUT: following display unit %u (resource "
                     "0x%x, 0x%x)", s->unit, 0x1c7 + s->unit,
                     0x15480000 + s->unit * 0x4000);
    }
}

/* Host-side only: the composed frame as a binary PPM, about once a second
 * while frames are being produced. Nothing the guest sees changes. */
static void z63_scanout_dump(Z63Scanout *s, const uint32_t *px,
                             unsigned w, unsigned h)
{
    size_t npix, need, i = 0;
    uint8_t *rgb;
    FILE *f;

    if (!s->dump || (s->frames++ % 30)) {
        return;
    }
    npix = (size_t)w * h;
    need = npix * 3;
    if (need > s->dump_rgb_size) {
        s->dump_rgb = g_realloc(s->dump_rgb, need);
        s->dump_rgb_size = need;
    }
    if (!s->dump_tmp) {
        s->dump_tmp = g_strdup_printf("%s.tmp", s->dump);
    }
    rgb = s->dump_rgb;
    for (; i + 4 <= npix; i += 4) {
        uint32_t p0 = px[i], p1 = px[i + 1], p2 = px[i + 2], p3 = px[i + 3];
        uint8_t *d = rgb + i * 3;
        d[0] = p0 >> 16; d[1] = p0 >> 8; d[2] = p0;
        d[3] = p1 >> 16; d[4] = p1 >> 8; d[5] = p1;
        d[6] = p2 >> 16; d[7] = p2 >> 8; d[8] = p2;
        d[9] = p3 >> 16; d[10] = p3 >> 8; d[11] = p3;
    }
    for (; i < npix; i++) {
        uint32_t p0 = px[i];
        rgb[i * 3] = p0 >> 16;
        rgb[i * 3 + 1] = p0 >> 8;
        rgb[i * 3 + 2] = p0;
    }
    f = fopen(s->dump_tmp, "wb");
    if (!f) {
        return;
    }
    fprintf(f, "P6\n%u %u\n255\n", w, h);
    fwrite(rgb, 3, npix, f);
    fclose(f);
    rename(s->dump_tmp, s->dump);
}

/* The controller packs a width/height or x/y pair into one word: the first
 * in the low 16 bits, the second in bits 16..29. */
static inline void z63_disp_pair(uint32_t v, unsigned *a, unsigned *b)
{
    *a = v & 0xffff;
    *b = (v >> 16) & 0x3fff;
}

/* A plane address as the controller holds it, to a guest physical one;
 * see "Format 6" above. 0 when it does not land in DRAM. */
static hwaddr z63_scanout_phys(uint64_t bus, uint64_t len)
{
    if (bus >> 34 == 3) {
        bus -= 0x400000000ULL;
    }
    if (!len) {
        return 0;
    }
    if (bus >= Z63_DRAM_BASE &&
        bus < Z63_DRAM_BASE + Z63_DRAM_SIZE &&
        len <= Z63_DRAM_BASE + Z63_DRAM_SIZE - bus) {
        return bus;
    }
    /* EXPEED 7 image DRAM banks (0x840000000..0x8fff47400) used by 1542 B4
     * during in-camera Wave5 video playback (bus 0xc_xxxx_xxxx -> 0x8_xxxx_xxxx). */
    if ((bus >= 0x840000000ULL && bus < 0x8adf8da00ULL &&
         len <= 0x8adf8da00ULL - bus) ||
        (bus >= 0x8adf8dc00ULL && bus < 0x8fff47400ULL &&
         len <= 0x8fff47400ULL - bus)) {
        return bus;
    }
    return 0;
}

/*
 * Lane 1: the indexed palette overlay (format 0x05030027, channel order
 * 0x03020100).
 *
 * Where this comes from
 * ---------------------
 * The Z 6III image writes these exact two words to unit 1 lane 1 at
 * +0x3200/+0x3210 (VAs 0x402b3ad4 / 0x402b3b1c, FUN_402b3a0c), and it does
 * so during a screen switch (observed during display mode switch). The same
 * pair is what ../z8-qemu-main/qemu/nikon-z8-lab.c:4625-4666,
 * engine1548_overlay_indexed, composes for the Z 8: ten regions, one byte
 * per pixel indexing a 256-entry ARGB palette, palette bank from +0x38a0
 * bit 4, ARGB "over" with the alpha rounded by (fg*a + bg*(255-a) + 127)/255.
 *
 * The register block maps one-for-one onto the Z 8 field set: lane 1's ROI
 * extents are +0x3400+4*r, strides +0x3580+4*r, placements +0x3600+4*r,
 * enable +0x3640, slot 0 address +0x3440/+0x3444, slots 1..9 addresses
 * +0x3480+8*(r-1), and the palette is the unit's LUT RAM at window 2
 * +0x3000 (bank 1 +0x400). The Z 8 work calls these layer_fields[1][1],
 * addresses[1][6], pair_parameters[1][1] and ratio_fields[1][1][5].
 *
 * These helpers are the entire pixel path and are extracted verbatim by
 * scripts/S12_GFX1/test_indexed_overlay.py for the zero-error tests.
 */
/* S12_GFX1_BEGIN */
#define Z63_INDEXED_FORMAT   0x05030027u
#define Z63_INDEXED_ORDER    0x03020100u
#define Z63_INDEXED_REGIONS  10
#define Z63_INDEXED_REG_MAX  0x3fffu   /* the 14-bit extent/placement field */

static inline unsigned z63_scanout_indexed_bank(const uint32_t *r)
{
    return (r[0x38a0 / 4] >> 4) & 1;
}

static inline bool z63_scanout_indexed_active(const uint32_t *r)
{
    return (r[0x3100 / 4] & 3) == 3 &&
           r[0x3200 / 4] == Z63_INDEXED_FORMAT &&
           r[0x3210 / 4] == Z63_INDEXED_ORDER;
}

/* z8's ARGB "over": alpha is honoured per channel, the output alpha is
 * forced opaque, and the rounding term is exactly 127. */
static inline uint32_t z63_scanout_indexed_pixel(uint32_t color, uint32_t bg)
{
    unsigned a = color >> 24;
    uint32_t pixel = 0xff000000;
    unsigned shift;

    for (shift = 0; shift <= 16; shift += 8) {
        unsigned fg = (color >> shift) & 255;
        unsigned ob = (bg >> shift) & 255;

        pixel |= ((fg * a + ob * (255 - a) + 127) / 255) << shift;
    }
    return pixel;
}

static void z63_scanout_indexed_row(const uint8_t *indices,
                                    const uint32_t *palette,
                                    uint32_t *dst, unsigned count)
{
    unsigned x;

    for (x = 0; x < count; x++) {
        dst[x] = z63_scanout_indexed_pixel(palette[indices[x]], dst[x]);
    }
}

/* One region's geometry from lane 1's own field set. Rejects exactly what
 * z8 rejects: an empty region, a stride shorter than the row, either extent
 * over 8192, a placement outside the output, or a plane over 16 MiB. */
static bool z63_scanout_indexed_geometry(const uint32_t *r, unsigned region,
                                         unsigned width, unsigned height,
                                         unsigned *w, unsigned *h,
                                         unsigned *stride, unsigned *left,
                                         unsigned *top)
{
    uint32_t extent = r[(0x3400 + 4 * region) / 4];
    uint32_t position = r[(0x3600 + 4 * region) / 4];

    *w = extent & Z63_INDEXED_REG_MAX;
    *h = (extent >> 16) & Z63_INDEXED_REG_MAX;
    *stride = r[(0x3580 + 4 * region) / 4] & Z63_INDEXED_REG_MAX;
    *left = position & Z63_INDEXED_REG_MAX;
    *top = (position >> 16) & Z63_INDEXED_REG_MAX;

    return *w && *h && *stride >= *w && *stride <= 8192 && *h <= 8192 &&
           *left < width && *top < height &&
           (uint64_t)*stride * *h <= 16 * 1024 * 1024;
}

/* Compose one region over dst; rows and columns clip at the output edge. */
static unsigned z63_scanout_indexed_region(const uint32_t *r, unsigned region,
                                           const uint8_t *indices,
                                           const uint32_t *palette,
                                           uint32_t *dst, unsigned width,
                                           unsigned height)
{
    unsigned w, h, stride, left, top, rows, cols, y;

    if (!z63_scanout_indexed_geometry(r, region, width, height, &w, &h,
                                      &stride, &left, &top)) {
        return 0;
    }
    rows = h < height - top ? h : height - top;
    cols = w < width - left ? w : width - left;
    for (y = 0; y < rows; y++) {
        z63_scanout_indexed_row(indices + (size_t)y * stride, palette,
                                dst + (size_t)(top + y) * width + left, cols);
    }
    return 1;
}
/* S12_GFX1_END */

/* Compose every enabled lane-1 region of the shown unit. The palette is the
 * unit's LUT RAM exactly where the Z 8 model reads coefficients[1]
 * (window 2 +0x3000, bank 1 +0x400); nothing is invented when it is zero --
 * a zero entry is alpha 0 and leaves the pixel alone. Lane 1 is read live at
 * composition, as z8 reads it. Returns the number of regions composed. */
static unsigned z63_scanout_indexed(Z63Scanout *s, unsigned unit,
                                    unsigned width, unsigned height,
                                    uint32_t *dst)
{
    const uint32_t *r = s->disp->unit_regs[unit];
    const uint8_t *ram;
    const uint32_t *palette;
    uint32_t palette_hash = 2166136261u;
    unsigned enable, bank, region, drawn = 0, i;

    if (!z63_scanout_indexed_active(r)) {
        return 0;
    }
    ram = memory_region_get_ram_ptr(&s->disp->win2);
    if (!ram) {
        return 0;
    }
    bank = z63_scanout_indexed_bank(r);
    palette = (const uint32_t *)(ram +
                                 (size_t)unit * Z63_DISP_UNIT_STRIDE +
                                 0x3000 + bank * 0x400);
    for (i = 0; i < 256; i++) {
        palette_hash = (palette_hash ^ palette[i]) * 16777619u;
    }
    enable = r[0x3640 / 4] & 0x3ff;
    for (region = 0; region < Z63_INDEXED_REGIONS; region++) {
        unsigned w, h, stride, left, top;
        uint64_t addr, count;
        hwaddr phys;
        uint8_t *indices;

        if (!(enable & (1u << region))) {
            continue;
        }
        if (!z63_scanout_indexed_geometry(r, region, width, height,
                                          &w, &h, &stride, &left, &top)) {
            continue;
        }
        if (!region) {
            addr = r[0x3440 / 4] | (uint64_t)r[0x3444 / 4] << 32;
        } else {
            unsigned at = 0x3480 / 4 + (region - 1) * 2;

            addr = r[at] | (uint64_t)r[at + 1] << 32;
        }
        count = (uint64_t)stride * h;
        phys = z63_scanout_phys(addr, count);
        if (!phys) {
            continue;
        }
        indices = g_malloc((size_t)count);
        if (address_space_read(&address_space_memory, phys,
                               MEMTXATTRS_UNSPECIFIED, indices,
                               (size_t)count) != MEMTX_OK) {
            g_free(indices);
            continue;
        }
        drawn += z63_scanout_indexed_region(r, region, indices, palette, dst,
                                            width, height);
        g_free(indices);
    }
    if (drawn && !s->indexed_reported) {
        s->indexed_reported = true;
        error_report("Z63_SCANOUT: indexed palette overlay -- unit %u lane 1, "
                     "format 0x%08x order 0x%08x, %u region(s), palette bank "
                     "%u (%08x%08x.. hash %08x)",
                     unit, r[0x3200 / 4], r[0x3210 / 4], drawn, bank,
                     palette[0], palette[1], palette_hash);
    }
    return drawn;
}

/* EXPEED 7 DISP hardware AF/AI rectangle overlay generator (+0x1800..+0x1b24).
 * Reversed from firmware FUN_402b2a40 / FUN_402b2b84 / FUN_402b2be4 /
 * FUN_402b2c70 / FUN_402b2bac (LCD unit 1 at 0x15484000, EVF unit 0 at
 * 0x15480000). Draws up to 32 variable-size rectangles (mask +0x1b10, top
 * priority index +0x1b14) and up to 64 fixed-size multi-point AF rectangles
 * (masks +0x1b24/+0x1b20) directly from the guest DISP register file. */
static void z63_scanout_draw_rect_border(uint32_t *dst, unsigned width,
                                         unsigned height, unsigned x0,
                                         unsigned y0, unsigned rw, unsigned rh,
                                         unsigned tx, unsigned ty,
                                         uint32_t argb)
{
    unsigned x1, y1, y, x;

    if (!rw || !rh || (!tx && !ty)) {
        return;
    }
    x1 = x0 + rw + tx;
    y1 = y0 + rh + ty;
    if (x0 >= width || y0 >= height) {
        return;
    }
    if (x1 > width) {
        x1 = width;
    }
    if (y1 > height) {
        y1 = height;
    }
    for (y = y0; y < y0 + ty && y < y1; y++) {
        for (x = x0; x < x1; x++) {
            dst[(size_t)y * width + x] = argb;
        }
    }
    for (y = y0 + rh; y < y1; y++) {
        for (x = x0; x < x1; x++) {
            dst[(size_t)y * width + x] = argb;
        }
    }
    for (y = y0; y < y1; y++) {
        for (x = x0; x < x0 + tx && x < x1; x++) {
            dst[(size_t)y * width + x] = argb;
        }
        for (x = x0 + rw; x < x1; x++) {
            dst[(size_t)y * width + x] = argb;
        }
    }
}

static inline uint32_t z63_scanout_disp_rgb24(uint32_t v)
{
    uint32_t cr = v & 0xffu;
    uint32_t cg = (v >> 8) & 0xffu;
    uint32_t cb = (v >> 16) & 0xffu;
    return 0xff000000u | (cr << 16) | (cg << 8) | cb;
}

static unsigned z63_scanout_hw_rects(Z63Scanout *s, unsigned unit,
                                     unsigned width, unsigned height,
                                     uint32_t *dst)
{
    const uint32_t *r = s->disp->unit_regs[unit];
    uint32_t var_en = r[0x1b10 / 4];
    uint32_t fix_lo = r[0x1b24 / 4];
    uint32_t fix_hi = r[0x1b20 / 4];
    unsigned prio = r[0x1b14 / 4] & 0x1fu;
    unsigned drawn = 0;

    if (!var_en && !fix_lo && !fix_hi) {
        return 0;
    }
    if (fix_lo || fix_hi) {
        uint32_t fdim = r[0x1b00 / 4];
        uint32_t fth = r[0x1b04 / 4];
        uint32_t fc = z63_scanout_disp_rgb24(r[0x1b08 / 4]);
        unsigned fw = fdim & 0xffffu;
        unsigned fh = (fdim >> 16) & 0x3fffu;
        unsigned ftx = fth & 0x3fu;
        unsigned fty = (fth >> 16) & 0x3fu;
        for (unsigned j = 0; j < 64; j++) {
            uint32_t mask = (j < 32) ? fix_lo : fix_hi;
            if (!(mask & (1u << (j & 31)))) {
                continue;
            }
            uint32_t fpos = r[(0x1a00 + j * 4) / 4];
            z63_scanout_draw_rect_border(dst, width, height,
                                         fpos & 0xffffu,
                                         (fpos >> 16) & 0x3fffu,
                                         fw, fh, ftx, fty, fc);
            drawn++;
        }
    }
    if (var_en) {
        for (unsigned pass = 0; pass < 2; pass++) {
            for (unsigned i = 0; i < 32; i++) {
                if (!(var_en & (1u << i))) {
                    continue;
                }
                if ((pass == 0 && i == prio) || (pass == 1 && i != prio)) {
                    continue;
                }
                uint32_t pos = r[(0x1800 + i * 4) / 4];
                uint32_t dim = r[(0x1880 + i * 4) / 4];
                uint32_t th = r[(0x1900 + i * 4) / 4];
                uint32_t argb = z63_scanout_disp_rgb24(r[(0x1980 + i * 4) / 4]);
                unsigned x0 = pos & 0xffffu;
                unsigned y0 = (pos >> 16) & 0x3fffu;
                unsigned rw = dim & 0xffffu;
                unsigned rh = (dim >> 16) & 0x3fffu;
                unsigned ty = th & 0x3fu;
                unsigned tx = (th >> 16) & 0x3fu;
                z63_scanout_draw_rect_border(dst, width, height,
                                             x0, y0, rw, rh, tx, ty, argb);
                drawn++;
            }
        }
    }
    if (drawn && !s->hw_rects_reported) {
        s->hw_rects_reported = true;
        error_report("Z63_SCANOUT: hardware AF/AI rectangle overlay -- unit %u, "
                     "%u rect(s) (var_en=0x%08x prio=%u fix_en=0x%08x%08x)",
                     unit, drawn, var_en, prio, fix_hi, fix_lo);
    }
    return drawn;
}

/* Format 6, one slot: 4:2:2 Y0 Y1 U V plus an A8 plane, through the
 * matrix, over what is already in dst -- the direct input's picture, or
 * black. Returns false (after saying why) if it cannot. */
static bool z63_scanout_yuva(Z63Scanout *s, unsigned slot, uint64_t base,
                             unsigned sw, unsigned sh, unsigned stride,
                             unsigned dx0, unsigned dy0, unsigned w,
                             unsigned h, uint32_t *dst)
{
    unsigned o = Z63_DISP_R_ALPHA_LO + 8 * slot;
    uint64_t abus = z63_disp_reg(s, o) |
                    ((uint64_t)(z63_disp_reg(s, o + 4) & 0xf) << 32);
    unsigned astride = z63_disp_reg(s, Z63_DISP_R_ASTRIDE + 4 * slot) & 0xffff;
    hwaddr color = z63_scanout_phys(base, (uint64_t)stride * sh);
    hwaddr alpha = z63_scanout_phys(abus, (uint64_t)astride * sh);
    g_autofree uint8_t *crow = NULL, *arow = NULL;
    int m[9];

    if (!color || !alpha || stride < sw * 2 || astride < sw || (sw & 1)) {
        z63_scanout_refuse(s, "slot %u, format 6: colour %#" PRIx64 " stride "
                           "%u, alpha %#" PRIx64 " stride %u, width %u -- not "
                           "a pair of planes in DRAM", slot, base, stride,
                           abus, astride, sw);
        return false;
    }
    for (unsigned r = 0; r < 3; r++) {
        uint32_t word = z63_disp_reg(s, Z63_DISP_R_MATRIX + 4 * r);

        for (unsigned c = 0; c < 3; c++) {
            m[r * 3 + c] = (int8_t)(word >> (c * 8));
        }
    }
    crow = g_malloc(stride);
    arow = g_malloc(astride);
    for (unsigned y = 0; y < sh && dy0 + y < h; y++) {
        if (address_space_read(&address_space_memory,
                               color + (uint64_t)y * stride,
                               MEMTXATTRS_UNSPECIFIED, crow, stride) != MEMTX_OK ||
            address_space_read(&address_space_memory,
                               alpha + (uint64_t)y * astride,
                               MEMTXATTRS_UNSPECIFIED, arow, astride) != MEMTX_OK) {
            z63_scanout_refuse(s, "slot %u, bank %u: colour/alpha DMA failed",
                               slot, s->bank);
            return false;
        }
        if (dx0 < w) {
            s->yuva_row(crow, arow, &dst[(dy0+y)*w+dx0],
                        MIN(sw, w-dx0), m);
        }
    }
    return true;
}

/*
 * The direct input: the picture under the slots -- live view. The display
 * driver's direct-source record, sub_402B172C (this image; ../z9-qemu's
 * 402ab478 for the Z 9, same layout), writes +0x200 format (low 5 bits),
 * +0x204, +0x208 size (width low 16, height bits 16..29), +0x250/+0x254
 * the Y and C strides, +0x800/+0x804, +0x268/+0x270/+0x274; sub_402B14F8
 * and sub_402B1588 the Y (+0x210/+0x214) and C (+0x230/+0x234) addresses;
 * +0x100 bits 0 and 1 enable it. The live-view display path programs it
 * from the frame it posts (sub_40CD94B4 -> sub_40CD9A68 -> sub_402BCCB8):
 * format 4, 1024 x 682, strides 1024, Y and C in the RSZ output ring.
 *
 * Format 4 is read as NV12 -- a Y plane and an interleaved U, V plane at
 * half height -- converted with ../z9-qemu's BT.601 integers
 * (engine1548_scanout_fetch), placed at the top left and clipped, without
 * scaling. The slots are then blended over it.
 *
 * Format 0 is the still (playback) source, and it is 4:2:2: one byte of Y
 * a pixel and one byte of interleaved U, V a pixel, chroma at FULL height.
 * Measured on this board entering playback (run obs1, traced with
 * Z63_DISP_TRACE=1): the display driver's direct-source record is
 * repointed at the resized photograph -- Y +0x210 = 0xe295a2200, C +0x230
 * = 0xe2964ca00, exactly the RSZ job's own destination planes
 * (0xa295a231e / 0xa2964cb1e) with the low 9 bits cleared -- and the
 * format word +0x200 becomes 0x200 (format 0) while the size (+0x208 =
 * 1024x682) and both strides (+0x250/+0x254 = 1024) stay as live view left
 * them. The bytes in that surface are what the RSZ engine wrote from A1
 * format 0x71000010, i.e. 4:2:2 with 682 chroma rows; the left inset is
 * 286 bytes = (1024 - 452) / 2, so the 452-wide still is centred. Reading
 * those bytes as anything else yields noise, which is how the reading was
 * checked. No other format-0 source has been seen, so format 0 is taken to
 * mean this one source and nothing else. Other formats are still named
 * once and not drawn.
 */
static bool z63_scanout_video(Z63Scanout *s, unsigned w, unsigned h,
                              uint32_t *dst)
{
    uint32_t fmt = z63_disp_reg(s, 0x200) & 31;
    uint32_t size = z63_disp_reg(s, 0x208);
    unsigned vw = size & 0xffff, vh = (size >> 16) & 0x3fff;
    unsigned ys = z63_disp_reg(s, 0x250) & 0xffff;
    unsigned cs = z63_disp_reg(s, 0x254) & 0xffff;
    uint64_t ybus = z63_disp_reg(s, 0x210) |
                    ((uint64_t)(z63_disp_reg(s, 0x214) & 0xf) << 32);
    uint64_t cbus = z63_disp_reg(s, 0x230) |
                    ((uint64_t)(z63_disp_reg(s, 0x234) & 0xf) << 32);
    hwaddr yp, cp;
    uint8_t *yrow, *crow;
    g_autofree char *why = NULL;
    /* Format 0 keeps chroma at full height (4:2:2); format 4 halves it
     * (4:2:0). Everything else about the pair is the same. */
    unsigned crow_h = fmt == 0 ? vh : (vh + 1) / 2;

    if ((z63_disp_reg(s, 0x100) & 3) != 3) {
        return false;                           /* not enabled: black */
    }
    yp = z63_scanout_phys(ybus, (uint64_t)ys * vh);
    cp = z63_scanout_phys(cbus, (uint64_t)cs * crow_h);
    if (fmt != 0 && fmt != 4) {
        why = g_strdup_printf("format %u (+0x200), neither 4 (live view) "
                              "nor 0 (the 4:2:2 still source)", fmt);
    } else if (!vw || !vh || (vw & 1) || ys < vw || cs < vw || !yp || !cp) {
        why = g_strdup_printf("%ux%u, strides %u/%u, Y %#" PRIx64 " C %#"
                              PRIx64 " -- not a pair of planes in DRAM",
                              vw, vh, ys, cs, ybus, cbus);
    }
    if (why) {
        if (!s->video_refused || strcmp(s->video_refused, why)) {
            error_report("Z63_SCANOUT: direct input enabled but not drawn: "
                         "%s", why);
            g_free(s->video_refused);
            s->video_refused = g_steal_pointer(&why);
        }
        return false;
    }
    if (s->video_ys < ys) {
        s->video_yrow = g_realloc(s->video_yrow, ys);
        s->video_ys = ys;
    }
    if (s->video_cs < cs) {
        s->video_crow = g_realloc(s->video_crow, cs);
        s->video_cs = cs;
    }
    yrow = s->video_yrow;
    crow = s->video_crow;
    for (unsigned y = 0; y < vh && y < h; y++) {
        cpu_physical_memory_read(yp + (uint64_t)y * ys, yrow, ys);
        if (fmt == 0 || !(y & 1)) {
            cpu_physical_memory_read(cp + (uint64_t)(fmt == 0 ? y : y / 2) *
                                     cs, crow, cs);
        }
        s->video_row(&s->yuv, yrow, crow, &dst[y * w],
                     vw < w ? vw : w);
    }
    if (!s->video_reported || s->video_format != fmt) {
        s->video_reported = true;
        s->video_format = fmt;
        error_report("Z63_SCANOUT: direct input under the slots -- %ux%u %s, "
                     "Y %#" PRIx64 " C %#" PRIx64 ", strides %u/%u",
                     vw, vh, fmt == 0 ? "YUV 4:2:2 (the still source)"
                                     : "NV12 (live view)",
                     ybus, cbus, ys, cs);
    }
    s->frames_video++;
    return true;
}

/* Direct writes must not disturb the previous surface on an all-refused
 * frame. Mirror the existing per-slot acceptance checks without side effects.
 * Registers/latched planes remain stable under the scanout timer's BQL. */
static bool z63_scanout_drawable(Z63Scanout *s, unsigned fmt, unsigned enable)
{
    for (unsigned slot = 0; slot < Z63_DISP_SLOTS; slot++) {
        unsigned sw, sh, stride;
        uint64_t base;
        if (!(enable & (1u << slot))) {
            continue;
        }
        z63_disp_pair(z63_disp_reg(s, Z63_DISP_R_ROIEXT+4*slot), &sw, &sh);
        stride = z63_disp_reg(s, Z63_DISP_R_STRIDE+4*slot) & 0xffff;
        unsigned o = slot ? Z63_DISP_R_ADDRN_LO+8*(slot-1) : Z63_DISP_R_ADDR0_LO;
        base = z63_disp_reg(s,o) | ((uint64_t)z63_disp_reg(s,o+4) << 32);
        if (!sw || !sh || !stride || !base) {
            continue;
        }
        if (fmt == 6) {
            o = Z63_DISP_R_ALPHA_LO+8*slot;
            uint64_t abus = z63_disp_reg(s,o) |
                            ((uint64_t)(z63_disp_reg(s,o+4)&0xf) << 32);
            unsigned astride = z63_disp_reg(s,Z63_DISP_R_ASTRIDE+4*slot)&0xffff;
            if (!z63_scanout_phys(base,(uint64_t)stride*sh) ||
                !z63_scanout_phys(abus,(uint64_t)astride*sh) ||
                stride < sw*2 || astride < sw || (sw&1)) {
                continue;
            }
        }
        return true;
    }
    return false;
}

static void z63_scanout_update(void *opaque)
{
    Z63Scanout *s = opaque;
    DisplaySurface *surf;
    unsigned mode, w, h, fmt, enable, slot, drawn = 0;
    unsigned ox, oy;
    bool bank_fetched = false;
    uint32_t *dst;

    z63_scanout_pick(s);
    mode = z63_disp_reg(s, Z63_DISP_R_OUTMODE) & 1;
    w = z63_disp_reg(s, mode ? Z63_DISP_R_W1 : Z63_DISP_R_W0);
    h = z63_disp_reg(s, mode ? Z63_DISP_R_H1 : Z63_DISP_R_H0);

    if (!w || !h || w > 4096 || h > 4096) {
        z63_scanout_refuse(s, "output size is %ux%u (mode %u, from +%#x/+%#x)",
                           w, h, mode,
                           mode ? Z63_DISP_R_W1 : Z63_DISP_R_W0,
                           mode ? Z63_DISP_R_H1 : Z63_DISP_R_H0);
        return;
    }
    {
        unsigned ctrl_reg = mode ? Z63_DISP_R_CONTROL1 : Z63_DISP_R_CONTROL;
        if ((z63_disp_reg(s, ctrl_reg) & 3) != 3) {
            z63_scanout_refuse(s, "the output is not running (+%#x is %#x)",
                               ctrl_reg, z63_disp_reg(s, ctrl_reg));
            return;
        }
    }
    enable = z63_disp_reg(s, Z63_DISP_R_ROIEN) & 0x3ff;
    if (!enable) {
        z63_scanout_refuse(s, "no ROI slot is enabled (+%#x is 0)",
                           Z63_DISP_R_ROIEN);
        return;
    }
    fmt = z63_disp_reg(s, Z63_DISP_R_FORMAT) & 7;
    if (fmt != 0 && fmt != 2 && fmt != 6) {
        z63_scanout_refuse(s, "pixel format %u (+%#x) is not one of the "
                           "three established (0, 2, 6)", fmt,
                           Z63_DISP_R_FORMAT);
        return;
    }
    /*
     * The output LUT stage (+0x1530 bits 0 and 8; the three RGB tables and
     * two common tables in LUT RAM, nikon-z63-display.h) is not applied.
     * DECLARED CHOICE: this used to refuse the frame. ../z9-qemu's scanout
     * does not apply it either; ../n-research/z8-qemu has an opt-in model
     * of it that its own notes call a hypothesis. A frame without it shows
     * what the planes hold, before the panel's gamma; say so once.
     */
    if (z63_disp_reg(s, Z63_DISP_R_OUTLUT) && !s->lut_reported) {
        s->lut_reported = true;
        error_report("Z63_SCANOUT: output LUT enable at +%#x is %#x; that "
                     "stage is not applied: no validated LUT table/model "
                     "(see nikon-z63-scanout.h)",
                     Z63_DISP_R_OUTLUT, z63_disp_reg(s, Z63_DISP_R_OUTLUT));
    }

    if (s->width != w || s->height != h) {
        qemu_console_resize(s->con, w, h);
        s->width = w;
        s->height = h;
    }
    surf = qemu_console_surface(s->con);
    if (!surf || surface_format(surf) != PIXMAN_x8r8g8b8) {
        return;
    }
    if (s->back_size != (size_t)w * h) {
        s->back_size = (size_t)w * h;
        s->back = g_renew(uint32_t, s->back, s->back_size);
    }
    /* Compose under BQL; publish once below. Retain the packed fallback
     * for unusual surfaces, keeping dump/live input tightly packed. */
    dst = surface_stride(surf) == w*4 &&
          z63_scanout_drawable(s, fmt, enable) ?
          (uint32_t *)surface_data(surf) : s->back;
    /* Lossless: the video layer overwrites every output pixel when it fully
     * covers the frame, so skip the full-frame clear in that case; keep it
     * (or clear after a refused full-cover video) when it does not. */
    {
        uint32_t vfmt0 = z63_disp_reg(s, 0x200) & 31;
        uint32_t vsz = z63_disp_reg(s, 0x208);
        unsigned vw0 = vsz & 0xffff, vh0 = (vsz >> 16) & 0x3fff;
        bool vfull = ((z63_disp_reg(s, 0x100) & 3) == 3) &&
                     (vfmt0 == 0 || vfmt0 == 4) && vw0 >= w && vh0 >= h;

        if (!vfull) {
            memset(dst, 0, (size_t)w * h * 4);
        }
        if (!z63_scanout_video(s, w, h, dst) && vfull) {
            memset(dst, 0, (size_t)w * h * 4);
        }
    }

    z63_disp_pair(z63_disp_reg(s, Z63_DISP_R_ORIGIN), &ox, &oy);

    for (slot = 0; slot < Z63_DISP_SLOTS; slot++) {
        unsigned sw, sh, px, py, stride, y;
        uint64_t base;
        hwaddr phys;
        g_autofree uint8_t *row = NULL;

        if (!(enable & (1u << slot))) {
            continue;
        }
        z63_disp_pair(z63_disp_reg(s, Z63_DISP_R_ROIEXT + 4 * slot), &sw, &sh);
        z63_disp_pair(z63_disp_reg(s, Z63_DISP_R_PLACE + 4 * slot), &px, &py);
        stride = z63_disp_reg(s, Z63_DISP_R_STRIDE + 4 * slot) & 0xffff;
        if (slot == 0) {
            base = z63_disp_reg(s, Z63_DISP_R_ADDR0_LO) |
                   ((uint64_t)z63_disp_reg(s, Z63_DISP_R_ADDR0_HI) << 32);
        } else {
            unsigned o = Z63_DISP_R_ADDRN_LO + 8 * (slot - 1);

            base = z63_disp_reg(s, o) | ((uint64_t)z63_disp_reg(s, o + 4) << 32);
        }
        if (!sw || !sh || !stride || !base) {
            z63_scanout_refuse(s, "slot %u is enabled but incomplete: "
                               "%ux%u, stride %u, address %#" PRIx64,
                               slot, sw, sh, stride, base);
            return;
        }

        if (fmt == 6) {
            if (z63_scanout_yuva(s, slot, base, sw, sh, stride, ox + px,
                                 oy + py, w, h, dst)) {
                drawn++;
                bank_fetched |= slot == 0 && ox + px < w && oy + py < h;
            } else {
                return;
            }
            continue;
        }
        phys = z63_scanout_phys(base, (uint64_t)stride * sh);
        if (stride < sw * (fmt == 0 ? 4 : 2) || !phys) {
            z63_scanout_refuse(s, "slot %u, bank %u: invalid DMA span/pitch",
                               slot, s->bank);
            return;
        }
        row = g_malloc(stride);
        for (y = 0; y < sh; y++) {
            unsigned dy = oy + py + y, x;

            if (dy >= h) {
                break;
            }
            if (address_space_read(&address_space_memory,
                                   phys + (uint64_t)y * stride,
                                   MEMTXATTRS_UNSPECIFIED, row, stride) != MEMTX_OK) {
                z63_scanout_refuse(s, "slot %u, bank %u: DMA failed",
                                   slot, s->bank);
                return;
            }
            for (x = 0; x < sw; x++) {
                unsigned dx = ox + px + x;
                uint32_t p;

                if (dx >= w) {
                    break;
                }
                if (fmt == 0) {
                    /* bytes R, G, B, A -- the selectors at +0x2210 are
                     * 03020100 for this format in the Z 8 work. */
                    if ((x + 1) * 4 > stride) {
                        break;
                    }
                    p = ((uint32_t)row[x * 4 + 0] << 16) |
                        ((uint32_t)row[x * 4 + 1] << 8) |
                        row[x * 4 + 2];
                } else {
                    /* little-endian u16 0xABGR, four bits per channel */
                    uint16_t v;

                    if ((x + 1) * 2 > stride) {
                        break;
                    }
                    v = row[x * 2] | ((uint16_t)row[x * 2 + 1] << 8);
                    p = (((uint32_t)(v & 0xf) * 0x11) << 16) |
                        (((uint32_t)((v >> 4) & 0xf) * 0x11) << 8) |
                        ((uint32_t)((v >> 8) & 0xf) * 0x11);
                }
                dst[dy * w + dx] = p;
            }
        }
        drawn++;
        bank_fetched |= slot == 0 && ox + px < w && oy + py < h;
    }

    /* Lane 1 of the shown unit: the indexed palette overlay. Composed over
     * the slots, before the frame becomes visible. */
    z63_scanout_indexed(s, s->unit, w, h, dst);
    z63_scanout_hw_rects(s, s->unit, w, h, dst);

    if (drawn > 1 && !s->multi_slot_reported) {
        s->multi_slot_reported = true;
        error_report("Z63_SCANOUT: %u ROI slots are enabled at once. They are "
                     "drawn in index order with no blending and no scaling, "
                     "so this shows what the planes contain, not what the "
                     "panel would show.", drawn);
    }
    /* A bank request cannot be acknowledged by a different ROI. */
    if (drawn && !bank_fetched) {
        z63_scanout_refuse(s, "bank %u: primary ROI was not fetched", s->bank);
        return;
    }
    if (drawn) {
        uint32_t *bank = &s->disp->unit_regs[s->unit][Z63_DISP_R_BANK / 4];

        *bank = (*bank & Z63_DISP_BANK_REQ) | (s->bank << 16);
        if (!s->first_frame_reported) {
            s->first_frame_reported = true;
            error_report("Z63_SCANOUT: first frame -- %ux%u mode %u format %u,"
                         " %u slot(s), slot 0 at %#" PRIx64 " stride %u",
                         w, h, mode, fmt, drawn,
                         z63_disp_reg(s, Z63_DISP_R_ADDR0_LO) |
                         ((uint64_t)z63_disp_reg(s, Z63_DISP_R_ADDR0_HI) << 32),
                         z63_disp_reg(s, Z63_DISP_R_STRIDE) & 0xffff);
        }
        g_free(s->refused);
        s->refused = NULL;
        s->frames_fetched++;
        bool visible = qemu_console_is_visible(s->con);
        if (dst == s->back && visible) {
            memcpy(surface_data(surf), dst, (size_t)w*h*4);
        }
        if (s->unit == 0 || mode == 1) {
            s->evf_frames++;
            if (s->evf_dump && ((s->evf_frames % 5) == 1)) {
                size_t npix = (size_t)w * h;
                size_t need = npix * 3;
                if (need > s->dump_rgb_size) {
                    s->dump_rgb = g_realloc(s->dump_rgb, need);
                    s->dump_rgb_size = need;
                }
                if (!s->evf_dump_tmp) {
                    s->evf_dump_tmp = g_strdup_printf("%s.tmp", s->evf_dump);
                }
                for (size_t k = 0; k < npix; k++) {
                    uint32_t p0 = dst[k];
                    s->dump_rgb[k * 3] = p0 >> 16;
                    s->dump_rgb[k * 3 + 1] = p0 >> 8;
                    s->dump_rgb[k * 3 + 2] = p0;
                }
                FILE *ef = fopen(s->evf_dump_tmp, "wb");
                if (ef) {
                    fprintf(ef, "P6\n%u %u\n255\n", w, h);
                    fwrite(s->dump_rgb, 1, need, ef);
                    fclose(ef);
                    rename(s->evf_dump_tmp, s->evf_dump);
                }
            }
        } else {
            s->lcd_frames++;
        }
        z63_scanout_dump(s, dst, w, h);
        z63_scanout_live(s, dst, w, h);
        if (visible) {
            dpy_gfx_update_full(s->con);
        }
    }
}

static void z63_scanout_tick(void *opaque)
{
    Z63Scanout *s = opaque;
    Z63DispWin *u = &s->disp->unit[s->unit];
    uint64_t before = s->frames_fetched;
    bool latched;

    z63_scanout_pick(s);
    u = &s->disp->unit[s->unit];
    latched = z63_scanout_latch(s);
    z63_scanout_update(s);
    {
        unsigned mode = z63_disp_reg(s, Z63_DISP_R_OUTMODE) & 1u;
        unsigned ctrl_reg = mode ? Z63_DISP_R_CONTROL1 : Z63_DISP_R_CONTROL;
        unsigned pend_reg = mode ? Z63_DISP_R_PEND1 : Z63_DISP_R_PEND0;
        if ((z63_disp_reg(s, ctrl_reg) & 3) == 3) {
            u->words[pend_reg / 4] |= 1;
            if (s->frames_fetched != before) {
                u->words[pend_reg / 4] |= 0x10000;
                if (latched) {
                    u->words[Z63_DISP_R_LAYERREQ / 4] = 0;
                }
            }
            z63_disp_irq_update(u);
        }
    }
    timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                        Z63_SCANOUT_PERIOD_NS);
}

/* The console's refresh: the timer has already put the last frame in the
 * surface, so there is nothing to compose here. */
static void z63_scanout_refresh(void *opaque)
{
}

static const GraphicHwOps z63_scanout_ops = {
    .gfx_update = z63_scanout_refresh,
};

static void z63_scanout_init(Z63Display *disp, Z63Scanout *s,
                             const char *dump, const char *live)
{
    s->disp = disp;
    s->yuva_row = z63_yuva_dispatch();
    z63_yuv_table_init(&s->yuv);
    s->video_row = z63_video_row_dispatch();
    s->dump = g_strdup(dump);
    if (live && *live) {
        s->live = z63_live_open(live, Z63_LIVE_CAPACITY, "scanout-live");
    }
    /* No DeviceState: this board builds its blocks as plain memory regions
     * rather than as qdev devices, and the console does not need one. */
    s->con = graphic_console_init(NULL, 0, &z63_scanout_ops, s);
    /* Until the firmware programs a size, the console is the Z 8's mode-0
     * geometry so there is a window to look at; the first update replaces it
     * with whatever the registers actually say. */
    qemu_console_resize(s->con, 1024, 682);
    s->width = 1024;
    s->height = 682;

    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, z63_scanout_tick, s);
    timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                        Z63_SCANOUT_PERIOD_NS);
}

#endif /* HW_ARM_NIKON_Z63_SCANOUT_H */
