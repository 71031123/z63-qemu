/*
 * Nikon Z 6III -- the TDEC block at 0x15300000, and its second window at
 * 0x15b00000.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Device 0x1fa, TENC's sibling (nikon-z63-tenc.h). Its init, sub_40C30394,
 * builds the descriptor at 0xa02dc5a70 = {0x1fa, 0x15300000, 0x15b00000}
 * and installs the handler sub_40C30400 on INTID 0x10c -- TDEC in this
 * image's interrupt-name table (Z63_SPI_TDEC). Reached right after TENC
 * when the live view restarts in movie mode: reset route 0x15 is pulsed
 * (sub_40C30434) and sub_40C305D8 initialises the block (pc 0x40c305e4,
 * +0x404). The driver, 0x40c30394-0x40c30a44, is TENC's almost line for
 * line; what the pair does is not known, the names are the image's.
 *
 * The register set, from `eg2010_0200i1.bi` (md5
 * b024ec7148e24ec0493e27d4d0f20b0e) read through `z63_eg.elf` (md5
 * 0fedcc0523da1dac8127a8010ccf978b):
 *
 *   - 39 offsets from z63-tools/make_window.py (descriptor base at +8);
 *   - added by hand: +0x120..+0x15c, +0x220..+0x25c, +0x320..+0x35c, the
 *     loop-indexed address/high-nibble pairs of sub_40C307C0 (+ 32 * bank
 *     + 8 * i); +0x500..+0x524, the two five-word groups the helper
 *     sub_40C306C4 fills through a pointer (sub_40C3068C: +0x500,
 *     sub_40C30720: +0x514); +0x400 and +0x414, read by sub_40C309CC;
 *   - the second window, the descriptor's +0x10 base 0x15b00000: +0x38
 *     (start), and what sub_40C308E8 writes and sub_40C309CC reads back:
 *     +0x14 +0x1c +0x2c +0x3c +0x44 +0x48 +0x4c +0x58 +0x84 +0xa0..+0xac
 *     +0x100 +0x11c +0x120.
 *
 * The handler reads +0x1c, writes it back (W1C; mask +0x18) and calls the
 * client with "(status & 0x700) != 0", as TENC's does.
 *
 * What is a declared choice: storage throughout. The offsets the firmware
 * only reads answer their reset value, 0; nothing here raises the
 * interrupt or produces anything.
 *
 * An offset not in these sets still stops the machine with its PC.
 */

#ifndef HW_ARM_NIKON_Z63_TDEC_H
#define HW_ARM_NIKON_Z63_TDEC_H

#define Z63_TDEC_BASE    0x15300000ULL
#define Z63_TDEC_SIZE    0x1000
#define Z63_TDEC2_BASE   0x15b00000ULL
#define Z63_TDEC2_SIZE   0x1000

static const uint16_t z63_tdec_offsets[] = {
    0x0000, 0x0004, 0x0008, 0x000c, 0x0014, 0x0018, 0x001c, 0x0100,
    0x0104, 0x0108, 0x010c, 0x0110, 0x0114, 0x0118,
    0x0120, 0x0124, 0x0128, 0x012c, 0x0130, 0x0134, 0x0138, 0x013c,
    0x0140, 0x0144, 0x0148, 0x014c, 0x0150, 0x0154, 0x0158, 0x015c,
    0x0160, 0x0164, 0x0170, 0x0174, 0x0178, 0x017c,
    0x0220, 0x0224, 0x0228, 0x022c, 0x0230, 0x0234, 0x0238, 0x023c,
    0x0240, 0x0244, 0x0248, 0x024c, 0x0250, 0x0254, 0x0258, 0x025c,
    0x0270, 0x0274, 0x0278, 0x027c,
    0x0320, 0x0324, 0x0328, 0x032c, 0x0330, 0x0334, 0x0338, 0x033c,
    0x0340, 0x0344, 0x0348, 0x034c, 0x0350, 0x0354, 0x0358, 0x035c,
    0x0370, 0x0374, 0x0378, 0x037c, 0x0400, 0x0404, 0x0414,
    0x0500, 0x0504, 0x0508, 0x050c, 0x0510,
    0x0514, 0x0518, 0x051c, 0x0520, 0x0524, 0x0528, 0x052c,
    0x0530, 0x0534, 0x0544, 0x0548, 0x054c, 0x0550, 0x0554, 0x0558,
};

/* Only ever read by the firmware -- the declared choice above. */
static const uint16_t z63_tdec_status_offsets[] = {
    0x0160, 0x0164, 0x0170, 0x0174, 0x0178, 0x017c, 0x0270, 0x0274,
    0x0278, 0x027c, 0x0370, 0x0374, 0x0378, 0x037c, 0x0400, 0x0414,
};

static const uint16_t z63_tdec2_offsets[] = {
    0x0014, 0x001c, 0x002c, 0x0038, 0x003c, 0x0044, 0x0048, 0x004c,
    0x0058, 0x0084, 0x00a0, 0x00a4, 0x00a8, 0x00ac, 0x0100, 0x011c,
    0x0120,
};



/*
 * Z63-MOV-TDEC command/W1C draft (separate from TENC).
 *
 * TDEC has its own device/secondary maps and its own completion state. The
 * +0x400/+0x414 primary words are status reads in this image, while the
 * secondary +0x3c/+0x4c/+0x58/+0x84 fields are decoder configuration; there
 * is no TENC-style +0x50 FIFO here. No decode result is synthesized.
 */
typedef struct Z63MovTdec Z63MovTdec;
typedef struct Z63MovTdecWindow {
    Z63MovTdec *dev;
    bool secondary;
    MemoryRegion mr;
} Z63MovTdecWindow;

struct Z63MovTdec {
    Z63MovTdecWindow primary, secondary;
    uint32_t words[Z63_TDEC_SIZE / 4];
    uint32_t secondary_words[Z63_TDEC2_SIZE / 4];
    uint32_t pending, interrupt_mask;
    bool gate, core_enabled, reset_asserted, start_armed, stream_armed;
    bool secondary_started, command_active, completion_owned;
    uint64_t writes, commands, completions, reset_pulses;
    bool synth_complete;        /* declared opt-in: complete a start at once */
    uint64_t synth_completions;
    bool (*complete)(Z63MovTdec *, uint32_t);
    qemu_irq irq;
};

static bool z63_mov_tdec_known(const uint16_t *set, size_t n, unsigned off)
{
    for (size_t i = 0; i < n; i++) {
        if (set[i] == off) {
            return true;
        }
    }
    return false;
}

static bool z63_mov_tdec_status(unsigned off)
{
    for (size_t i = 0; i < ARRAY_SIZE(z63_tdec_status_offsets); i++) {
        if (z63_tdec_status_offsets[i] == off) {
            return true;
        }
    }
    return false;
}

static uint32_t z63_mov_tdec_mask(unsigned off)
{
    if ((off >= 0x120 && off < 0x160) ||
        (off >= 0x220 && off < 0x260) ||
        (off >= 0x320 && off < 0x360)) {
        return (off & 4) ? 0xf : UINT32_MAX;
    }
    switch (off) {
    case 0x100: case 0x10c: case 0x110: case 0x114: case 0x118:
        return 0xff;
    case 0x104: case 0x108:
        return 1;
    case 0x500: case 0x508: case 0x50c: case 0x514: case 0x51c:
    case 0x520: case 0x534:
        return UINT32_MAX;
    case 0x504: case 0x518:
        return 0xfff;
    case 0x510: case 0x524:
        return 3;
    case 0x528:
        return 7;
    case 0x52c: case 0x530:
        return 0x7f;
    case 0x544: case 0x550:
        return 0xffff;
    case 0x548: case 0x54c:
        return 0x3fff;
    case 0x554:
        return 0xf;
    case 0x558:
        return 0x7ff;
    default:
        return 0;
    }
}

static uint32_t z63_mov_tdec_secondary_mask(unsigned off)
{
    switch (off) {
    case 0x2c:
        return 0xff;
    case 0x38: case 0x4c:
        return 1;
    case 0x3c: case 0x84:
        return UINT32_MAX;
    case 0xa0:
        return 0x7fff;
    case 0xa4: case 0xa8: case 0xac:
        return 0xffff;
    case 0x14: case 0x1c:
        return 0xffff;
    default:
        return 0;
    }
}

static void z63_mov_tdec_irq_update(Z63MovTdec *d)
{
    bool asserted = (d->pending & d->interrupt_mask & 0x700) != 0;
    if (d->irq) {
        qemu_set_irq(d->irq, asserted);
    }
}

/* Future decoder owner hook; status is never raised by a config write. */
static bool z63_mov_tdec_complete(Z63MovTdec *d, uint32_t reason)
{
    reason &= 0x7ff;
    if (!d->command_active || d->completion_owned || !(reason & 0x700)) {
        return false;
    }
    d->pending |= reason;
    d->command_active = false;
    d->completion_owned = true;
    d->completions++;
    z63_mov_tdec_irq_update(d);
    return true;
}

static uint64_t z63_mov_tdec_read(void *opaque, hwaddr addr, unsigned size)
{
    Z63MovTdecWindow *w = opaque;
    Z63MovTdec *d = w->dev;
    uint64_t value;
    hwaddr base = w->secondary ? Z63_TDEC2_BASE : Z63_TDEC_BASE;
    const uint16_t *set = w->secondary ? z63_tdec2_offsets : z63_tdec_offsets;
    size_t n = w->secondary ? ARRAY_SIZE(z63_tdec2_offsets) : ARRAY_SIZE(z63_tdec_offsets);
    uint32_t *words = w->secondary ? d->secondary_words : d->words;
    unsigned off = addr;

    if (z63_front_read(base + addr, size, &value)) {
        return value;
    }
    if (size != 4 || (addr & 3) || addr >= 0x1000 ||
        !z63_mov_tdec_known(set, n, off)) {
        z63_stop_read(w->secondary ? "TDEC-2" : "TDEC", base + addr, size);
        return 0;
    }
    if (!w->secondary && off == 0x1c) {
        return d->pending;
    }
    if (!w->secondary && off == 0x18) {
        return d->interrupt_mask;
    }
    return words[off / 4];
}

static void z63_mov_tdec_write(void *opaque, hwaddr addr, uint64_t value,
                               unsigned size)
{
    Z63MovTdecWindow *w = opaque;
    Z63MovTdec *d = w->dev;
    hwaddr base = w->secondary ? Z63_TDEC2_BASE : Z63_TDEC_BASE;
    const uint16_t *set = w->secondary ? z63_tdec2_offsets : z63_tdec_offsets;
    size_t n = w->secondary ? ARRAY_SIZE(z63_tdec2_offsets) : ARRAY_SIZE(z63_tdec_offsets);
    uint32_t *words = w->secondary ? d->secondary_words : d->words;
    unsigned off = addr;
    bool taken = z63_front_write(base + addr, value, size);

    if (taken) {
        return;
    }
    if (size != 4 || (addr & 3) || addr >= 0x1000 ||
        !z63_mov_tdec_known(set, n, off)) {
        z63_stop_write(w->secondary ? "TDEC-2" : "TDEC", base + addr,
                       size, value);
        return;
    }
    if (w->secondary) {
        if (off == 0x38) {
            if (value > 1 || (value && (d->command_active || d->pending))) {
                z63_stop_write("TDEC-2", base + addr, size, value);
                return;
            }
            d->secondary_started = value != 0;
            words[off / 4] = value;
            d->writes++;
            return;
        }
        uint32_t mask = z63_mov_tdec_secondary_mask(off);
        if (!mask || (value & ~(uint64_t)mask)) {
            z63_stop_write("TDEC-2", base + addr, size, value);
            return;
        }
        words[off / 4] = value;
        d->writes++;
        return;
    }

    if (off == 0x1c) {
        if (value & ~0x7ffu) {
            z63_stop_write("TDEC", base + addr, size, value);
            return;
        }
        d->pending &= ~(uint32_t)value;
        if (!d->pending) {
            d->completion_owned = false;
        }
        d->writes++;
        z63_mov_tdec_irq_update(d);
        return;
    }
    if (off == 0x18) {
        if (value & ~0x7ffu) {
            z63_stop_write("TDEC", base + addr, size, value);
            return;
        }
        d->interrupt_mask = value;
        words[off / 4] = value;
        d->writes++;
        z63_mov_tdec_irq_update(d);
        return;
    }
    if (z63_mov_tdec_status(off)) {
        z63_stop_write("TDEC", base + addr, size, value);
        return;
    }
    if (off == 0x404) {
        if (value > 1 || (d->command_active && value != d->gate)) {
            z63_stop_write("TDEC", base + addr, size, value);
            return;
        }
        d->gate = value != 0;
        words[off / 4] = value;
        d->writes++;
        return;
    }
    if (off == 0x0 || off == 0x4 || off == 0x8 || off == 0xc || off == 0x14) {
        if (value > 1) {
            z63_stop_write("TDEC", base + addr, size, value);
            return;
        }
        if (off == 0x0 && value) {
            if (d->command_active || d->pending) {
                z63_stop_write("TDEC", base + addr, size, value);
                return;
            }
            d->reset_asserted = true;
            d->core_enabled = false;
            d->start_armed = false;
            d->stream_armed = false;
            d->secondary_started = false;
            d->interrupt_mask = 0;
            d->pending = 0;
            d->completion_owned = false;
            d->reset_pulses++;
            z63_mov_tdec_irq_update(d);
        } else if (off == 0x0 && !value) {
            d->reset_asserted = false;
        } else if (off == 0x4) {
            d->core_enabled = value != 0;
        } else if (off == 0xc) {
            d->stream_armed = value != 0;
        } else if (off == 0x14) {
            d->start_armed = value != 0;
        } else if (off == 0x8 && value) {
            if (d->gate || d->reset_asserted || !d->secondary_started ||
                !d->start_armed || d->command_active || d->pending) {
                z63_stop_write("TDEC", base + addr, size, value);
                return;
            }
            d->command_active = true;
            d->commands++;
            if (d->synth_complete &&
                z63_mov_tdec_complete(d, 0x100)) {
                d->synth_completions++;
            }
        }
        words[off / 4] = value;
        d->writes++;
        return;
    }
    uint32_t mask = z63_mov_tdec_mask(off);
    if (!mask || (value & ~(uint64_t)mask)) {
        z63_stop_write("TDEC", base + addr, size, value);
        return;
    }
    words[off / 4] = value;
    d->writes++;
}

static const MemoryRegionOps z63_mov_tdec_ops = {
    .read = z63_mov_tdec_read,
    .write = z63_mov_tdec_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void z63_mov_tdec_init(Object *owner, MemoryRegion *sysmem,
                              Z63MovTdec *d, qemu_irq irq)
{
    memset(d, 0, sizeof(*d));
    d->irq = irq;
    d->complete = z63_mov_tdec_complete;
    d->primary.dev = d;
    d->secondary.dev = d;
    d->secondary.secondary = true;
    memory_region_init_io(&d->primary.mr, owner, &z63_mov_tdec_ops,
                          &d->primary, "z63-mov-tdec", Z63_TDEC_SIZE);
    memory_region_add_subregion(sysmem, Z63_TDEC_BASE, &d->primary.mr);
    memory_region_init_io(&d->secondary.mr, owner, &z63_mov_tdec_ops,
                          &d->secondary, "z63-mov-tdec-2", Z63_TDEC2_SIZE);
    memory_region_add_subregion(sysmem, Z63_TDEC2_BASE, &d->secondary.mr);
}

#endif /* HW_ARM_NIKON_Z63_TDEC_H */
