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
 *
 * What it refuses to do
 * --------------------
 * It does not invent a picture. A frame is produced only when the firmware
 * has programmed a configuration this code can read honestly: a nonzero
 * output size, at least one enabled ROI slot with a nonzero DMA address and
 * stride, a format it understands, and 0x1530 clear. Anything else leaves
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

#define Z63_DISP_R_OUTMODE   0x15cc
#define Z63_DISP_R_W0        0x132c
#define Z63_DISP_R_H0        0x1328
#define Z63_DISP_R_W1        0x13ac
#define Z63_DISP_R_H1        0x13a8
#define Z63_DISP_R_OUTLUT    0x1530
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
#define Z63_DISP_SLOTS       10

/* 0x15480000 is resource 0x1c7, the main LCD. */
#define Z63_SCANOUT_UNIT     0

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

typedef struct Z63Scanout {
    QemuConsole *con;
    QEMUTimer *timer;
    Z63Display *disp;
    unsigned width, height;
    char *refused;              /* the last reason a frame was refused */
    bool multi_slot_reported;
    bool first_frame_reported;
} Z63Scanout;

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
    } else {
        g_free(msg);
    }
}

static inline uint32_t z63_disp_reg(Z63Scanout *s, unsigned off)
{
    return s->disp->unit_regs[Z63_SCANOUT_UNIT][off / 4];
}

/* The controller packs a width/height or x/y pair into one word: the first
 * in the low 16 bits, the second in bits 16..29. */
static inline void z63_disp_pair(uint32_t v, unsigned *a, unsigned *b)
{
    *a = v & 0xffff;
    *b = (v >> 16) & 0x3fff;
}

static void z63_scanout_update(void *opaque)
{
    Z63Scanout *s = opaque;
    DisplaySurface *surf;
    unsigned mode, w, h, fmt, enable, slot, drawn = 0;
    unsigned ox, oy;
    uint32_t *dst;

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
    if (z63_disp_reg(s, Z63_DISP_R_OUTLUT)) {
        z63_scanout_refuse(s, "output LUT enable at +%#x is %#x; this model "
                           "does not run that stage", Z63_DISP_R_OUTLUT,
                           z63_disp_reg(s, Z63_DISP_R_OUTLUT));
        return;
    }
    enable = z63_disp_reg(s, Z63_DISP_R_ROIEN) & 0x3ff;
    if (!enable) {
        z63_scanout_refuse(s, "no ROI slot is enabled (+%#x is 0)",
                           Z63_DISP_R_ROIEN);
        return;
    }
    fmt = z63_disp_reg(s, Z63_DISP_R_FORMAT) & 7;
    if (fmt != 0 && fmt != 2) {
        z63_scanout_refuse(s, "pixel format %u (+%#x) is not one of the two "
                           "the Z 8 work established", fmt,
                           Z63_DISP_R_FORMAT);
        return;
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
    dst = (uint32_t *)surface_data(surf);
    memset(dst, 0, (size_t)w * h * 4);

    z63_disp_pair(z63_disp_reg(s, Z63_DISP_R_ORIGIN), &ox, &oy);

    for (slot = 0; slot < Z63_DISP_SLOTS; slot++) {
        unsigned sw, sh, px, py, stride, y;
        uint64_t base;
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
            continue;
        }

        row = g_malloc(stride);
        for (y = 0; y < sh; y++) {
            unsigned dy = oy + py + y, x;

            if (dy >= h) {
                break;
            }
            cpu_physical_memory_read(base + (uint64_t)y * stride, row, stride);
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
    }

    if (drawn > 1 && !s->multi_slot_reported) {
        s->multi_slot_reported = true;
        error_report("Z63_SCANOUT: %u ROI slots are enabled at once. They are "
                     "drawn in index order with no blending and no scaling, "
                     "so this shows what the planes contain, not what the "
                     "panel would show.", drawn);
    }
    if (drawn) {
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
        dpy_gfx_update_full(s->con);
    }
}

static void z63_scanout_tick(void *opaque)
{
    Z63Scanout *s = opaque;

    z63_scanout_update(s);
    timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                        Z63_SCANOUT_PERIOD_NS);
}

static const GraphicHwOps z63_scanout_ops = {
    .gfx_update = z63_scanout_update,
};

static void z63_scanout_init(Z63Display *disp, Z63Scanout *s)
{
    s->disp = disp;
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
