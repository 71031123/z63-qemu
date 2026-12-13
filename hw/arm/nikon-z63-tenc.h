/*
 * Nikon Z 6III -- the TENC block at 0x152c0000, and its second window at
 * 0x15ac0000.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Device 0x1fb. Its init, sub_40C30B5C, builds the descriptor at
 * 0xa02dc5a98 = {0x1fb, 0x152c0000, 0x15ac0000} and installs the handler
 * sub_40C30BC8 on INTID 0x10b -- TENC in this image's interrupt-name table
 * (Z63_SPI_TENC). It is reached once the live view restarts in movie mode:
 * route 1 of the reset controller is pulsed (sub_40C30C24) and
 * sub_40C30D60 initialises the block, the first access the board could not
 * answer (pc 0x40c30d68). ../z9-qemu never reached it. What it encodes is
 * not known; the name is the image's.
 *
 * The register set, from `eg2010_0200i1.bi` (md5
 * b024ec7148e24ec0493e27d4d0f20b0e) read through `z63_eg.elf` (md5
 * 0fedcc0523da1dac8127a8010ccf978b), the driver 0x40c30b5c-0x40c312bc:
 *
 *   - 41 offsets from z63-tools/make_window.py (descriptor base at +8);
 *   - added by hand, because the driver computes them in loops that no
 *     constant-offset scan sees: +0x120..+0x15c (sub_40C30F48, +0x120 +
 *     32 * bank + 8 * i, address/high-nibble pairs), +0x220..+0x25c (+0x220
 *     + 32 * bank + 8 * i) and +0x320..+0x35c (the same + 0x100); and
 *     +0x500..+0x510, +0x514..+0x524, the two five-word groups the helper
 *     sub_40C30E50 fills through a pointer its callers compute
 *     (sub_40C30E18: base + 0x500, sub_40C30EAC: base + 0x514);
 *   - the second window, the descriptor's +0x10 base 0x15ac0000:
 *     +0x38 (sub_40C30DA8 / sub_40C30DD4, written 1 at start) and
 *     +0x14..+0xb4 (sub_40C31074; +0x50 is written once per word of a
 *     table, a FIFO-shaped port).
 *
 * The handler reads +0x1c, writes the value back (W1C, the mask is +0x18,
 * written 0x7ff at init and 0 at reset) and calls the client with
 * "(status & 0x700) != 0". Start is sub_40C30DA8: second window +0x38 = 1,
 * +0x404 = 1, +0x14 = 1, +0x404 = 0, +0x8 = 0 then 1.
 *
 * What is a declared choice: storage throughout. The offsets the firmware
 * only reads (below) answer their reset value, 0; nothing here raises the
 * interrupt or produces anything, so a client waiting on TENC's
 * completion will wait, and that is the next thing to find.
 *
 * An offset not in these sets still stops the machine with its PC.
 */

#ifndef HW_ARM_NIKON_Z63_TENC_H
#define HW_ARM_NIKON_Z63_TENC_H

#define Z63_TENC_BASE    0x152c0000ULL
#define Z63_TENC_SIZE    0x1000
#define Z63_TENC2_BASE   0x15ac0000ULL
#define Z63_TENC2_SIZE   0x1000

static const uint16_t z63_tenc_offsets[] = {
    0x0000, 0x0004, 0x0008, 0x000c, 0x0014, 0x0018, 0x001c, 0x0100,
    0x0104, 0x0108, 0x010c, 0x0110, 0x0114, 0x0118,
    0x0120, 0x0124, 0x0128, 0x012c, 0x0130, 0x0134, 0x0138, 0x013c,
    0x0140, 0x0144, 0x0148, 0x014c, 0x0150, 0x0154, 0x0158, 0x015c,
    0x0160, 0x0164, 0x0170, 0x0174, 0x0178, 0x017c, 0x0184,
    0x0220, 0x0224, 0x0228, 0x022c, 0x0230, 0x0234, 0x0238, 0x023c,
    0x0240, 0x0244, 0x0248, 0x024c, 0x0250, 0x0254, 0x0258, 0x025c,
    0x0270, 0x0274, 0x0278, 0x027c,
    0x0320, 0x0324, 0x0328, 0x032c, 0x0330, 0x0334, 0x0338, 0x033c,
    0x0340, 0x0344, 0x0348, 0x034c, 0x0350, 0x0354, 0x0358, 0x035c,
    0x0370, 0x0374, 0x0378, 0x037c, 0x0404,
    0x0500, 0x0504, 0x0508, 0x050c, 0x0510,
    0x0514, 0x0518, 0x051c, 0x0520, 0x0524, 0x0528, 0x052c,
    0x0530, 0x0534, 0x0538, 0x053c, 0x0540, 0x0544, 0x0548, 0x054c,
    0x0550,
};

/* Only ever read by the firmware -- the declared choice above. */
static const uint16_t z63_tenc_status_offsets[] = {
    0x0160, 0x0164, 0x0170, 0x0174, 0x0178, 0x017c, 0x0270, 0x0274,
    0x0278, 0x027c, 0x0370, 0x0374, 0x0378, 0x037c,
};

static const uint16_t z63_tenc2_offsets[] = {
    0x0014, 0x001c, 0x002c, 0x0038, 0x003c, 0x0044, 0x0048, 0x004c,
    0x0050, 0x00a0, 0x00a4, 0x00a8, 0x00ac, 0x00b0, 0x00b4,
};



/*
 * Z63-MOV-TENC command/W1C draft (static port only).
 *
 * The firmware writes this block in two phases: reset/hold, then the
 * secondary +0x38 start gate, primary +0x14 arm, and primary +0x08 pulse.
 * This model admits those commands and keeps the register-specific masks,
 * but it does not encode bytes or manufacture a completion. A future movie
 * producer must call z63_mov_tenc_complete() when it owns a real result.
 *
 * Completion ownership follows the z8-wave5 rule: a completed reason remains
 * pending until the guest writes the same bits to +0x1c (W1C). IRQ is the
 * level (pending & +0x18 & 0x700), so configuration writes never raise it.
 */
typedef struct Z63MovTenc Z63MovTenc;
typedef struct Z63MovTencWindow {
    Z63MovTenc *dev;
    bool secondary;
    MemoryRegion mr;
} Z63MovTencWindow;

struct Z63MovTenc {
    Z63MovTencWindow primary, secondary;
    uint32_t words[Z63_TENC_SIZE / 4];
    uint32_t secondary_words[Z63_TENC2_SIZE / 4];
    uint32_t pending, interrupt_mask;
    uint32_t fifo[64];
    unsigned fifo_count;
    bool gate, core_enabled, reset_asserted, start_armed, stream_armed;
    bool secondary_started, command_active, completion_owned;
    uint64_t writes, commands, completions, reset_pulses;
    bool synth_complete;        /* declared opt-in: complete a start at once */
    uint64_t synth_completions;
    bool (*complete)(Z63MovTenc *, uint32_t);
    qemu_irq irq;
};

static bool z63_mov_tenc_known(const uint16_t *set, size_t n, unsigned off)
{
    for (size_t i = 0; i < n; i++) {
        if (set[i] == off) {
            return true;
        }
    }
    return false;
}

static bool z63_mov_tenc_status(unsigned off)
{
    for (size_t i = 0; i < ARRAY_SIZE(z63_tenc_status_offsets); i++) {
        if (z63_tenc_status_offsets[i] == off) {
            return true;
        }
    }
    return false;
}

static uint32_t z63_mov_tenc_mask(unsigned off)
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
    case 0x184:
        return 0xf;
    case 0x500: case 0x508: case 0x50c: case 0x514: case 0x51c:
    case 0x520: case 0x550:
        return UINT32_MAX;
    case 0x504: case 0x518:
        return 0xfff;
    case 0x510: case 0x524: case 0x52c: case 0x534:
        return 3;
    case 0x528:
        return 0x1ff;
    case 0x530: case 0x540:
        return 7;
    case 0x538: case 0x53c: case 0x548: case 0x54c:
        return 0x3fff;
    case 0x544:
        return 0xffff;
    default:
        return 0;
    }
}

static uint32_t z63_mov_tenc_secondary_mask(unsigned off)
{
    switch (off) {
    case 0x14: case 0x1c: case 0x3c: case 0xb4:
        return 0xffff;
    case 0x2c:
        return 0xff;
    case 0x38: case 0x4c:
        return 1;
    case 0x44:
        return UINT32_MAX;
    case 0x48:
        return 0x1f;
    case 0xa0:
        return 0x7fff;
    case 0xa4: case 0xa8: case 0xac: case 0xb0:
        return 0x1ffff;
    default:
        return 0;
    }
}

static void z63_mov_tenc_irq_update(Z63MovTenc *d)
{
    /* Firmware ISR 0x40c30bc8: bit[10:8] (0x700) are hardware error bits
     * (is_err=1 -> FUN_40cc0550 returns 3); normal/abort completions live in
     * bit[4:0] (0x001 start, 0x002 stream done, 0x004 single-frame done,
     * 0x008 abort done, 0x010 stream end). Assert IRQ on any masked bit in
     * 0x7ff. */
    bool asserted = (d->pending & d->interrupt_mask & 0x7ffu) != 0;
    if (d->irq) {
        qemu_set_irq(d->irq, asserted);
    }
}

/* Public draft hook for the future encoder owner; no caller is installed here. */
static bool z63_mov_tenc_complete(Z63MovTenc *d, uint32_t reason)
{
    reason &= 0x7ffu;
    if (!d->command_active || d->completion_owned || !reason) {
        return false;
    }
    d->pending |= reason;
    d->command_active = false;
    d->completion_owned = true;
    d->completions++;
    z63_mov_tenc_irq_update(d);
    return true;
}

static uint64_t z63_mov_tenc_read(void *opaque, hwaddr addr, unsigned size)
{
    Z63MovTencWindow *w = opaque;
    Z63MovTenc *d = w->dev;
    uint64_t value;
    hwaddr base = w->secondary ? Z63_TENC2_BASE : Z63_TENC_BASE;
    const uint16_t *set = w->secondary ? z63_tenc2_offsets : z63_tenc_offsets;
    size_t n = w->secondary ? ARRAY_SIZE(z63_tenc2_offsets) : ARRAY_SIZE(z63_tenc_offsets);
    uint32_t *words = w->secondary ? d->secondary_words : d->words;
    unsigned off = addr;

    if (z63_front_read(base + addr, size, &value)) {
        return value;
    }
    if (size != 4 || (addr & 3) || addr >= 0x1000 ||
        !z63_mov_tenc_known(set, n, off)) {
        z63_stop_read(w->secondary ? "TENC-2" : "TENC", base + addr, size);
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

static void z63_mov_tenc_write(void *opaque, hwaddr addr, uint64_t value,
                               unsigned size)
{
    Z63MovTencWindow *w = opaque;
    Z63MovTenc *d = w->dev;
    hwaddr base = w->secondary ? Z63_TENC2_BASE : Z63_TENC_BASE;
    const uint16_t *set = w->secondary ? z63_tenc2_offsets : z63_tenc_offsets;
    size_t n = w->secondary ? ARRAY_SIZE(z63_tenc2_offsets) : ARRAY_SIZE(z63_tenc_offsets);
    uint32_t *words = w->secondary ? d->secondary_words : d->words;
    unsigned off = addr;
    bool taken = z63_front_write(base + addr, value, size);

    if (taken) {
        return;
    }
    if (size != 4 || (addr & 3) || addr >= 0x1000 ||
        !z63_mov_tenc_known(set, n, off)) {
        z63_stop_write(w->secondary ? "TENC-2" : "TENC", base + addr,
                       size, value);
        return;
    }
    if (w->secondary) {
        if (off == 0x38) {
            if (value > 1 || (value && (d->command_active || d->pending))) {
                z63_stop_write("TENC-2", base + addr, size, value);
                return;
            }
            d->secondary_started = value != 0;
            words[off / 4] = value;
            d->writes++;
            return;
        }
        if (off == 0x50) {
            if (d->fifo_count == ARRAY_SIZE(d->fifo)) {
                z63_stop_write("TENC-2", base + addr, size, value);
                return;
            }
            d->fifo[d->fifo_count++] = value;
            words[off / 4] = value;
            d->writes++;
            return;
        }
        uint32_t mask = z63_mov_tenc_secondary_mask(off);
        if (!mask || (value & ~(uint64_t)mask)) {
            z63_stop_write("TENC-2", base + addr, size, value);
            return;
        }
        words[off / 4] = value;
        d->writes++;
        return;
    }

    if (off == 0x1c) {
        if (value & ~0x7ffu) {
            z63_stop_write("TENC", base + addr, size, value);
            return;
        }
        d->pending &= ~(uint32_t)value; /* firmware handler's W1C */
        if (!d->pending) {
            d->completion_owned = false;
        }
        d->writes++;
        z63_mov_tenc_irq_update(d);
        return;
    }
    if (off == 0x18) {
        if (value & ~0x7ffu) {
            z63_stop_write("TENC", base + addr, size, value);
            return;
        }
        d->interrupt_mask = value;
        words[off / 4] = value;
        d->writes++;
        z63_mov_tenc_irq_update(d);
        return;
    }
    if (z63_mov_tenc_status(off)) {
        z63_stop_write("TENC", base + addr, size, value);
        return;
    }
    if (off == 0x404) {
        if (value > 1 || (d->command_active && value != d->gate)) {
            z63_stop_write("TENC", base + addr, size, value);
            return;
        }
        d->gate = value != 0;
        words[off / 4] = value;
        d->writes++;
        return;
    }
    if (off == 0x0 || off == 0x4 || off == 0x8 || off == 0xc || off == 0x14) {
        if (value > 1) {
            z63_stop_write("TENC", base + addr, size, value);
            return;
        }
        if (off == 0x0 && value) {
            if (d->command_active || d->pending) {
                z63_stop_write("TENC", base + addr, size, value);
                return;
            }
            d->reset_asserted = true;
            d->core_enabled = false;
            d->start_armed = false;
            d->stream_armed = false;
            d->secondary_started = false;
            d->fifo_count = 0;
            d->interrupt_mask = 0;
            d->pending = 0;
            d->completion_owned = false;
            d->reset_pulses++;
            z63_mov_tenc_irq_update(d);
        } else if (off == 0x0 && !value) {
            d->reset_asserted = false;
        } else if (off == 0x4) {
            d->core_enabled = value != 0;
        } else if (off == 0xc) {
            d->stream_armed = value != 0;
            if (value && d->synth_complete &&
                !d->reset_asserted && d->gate && !d->completion_owned) {
                /* FUN_40c30e04: abort under +0x404=1 expects IRQ bit 3 (0x008). */
                d->command_active = false;
                d->completion_owned = true;
                d->pending |= 0x008u;
                d->completions++;
                d->synth_completions++;
                z63_mov_tenc_irq_update(d);
            }
        } else if (off == 0x14) {
            d->start_armed = value != 0;
        } else if (off == 0x8 && value) {
            if (d->gate || d->reset_asserted || !d->secondary_started ||
                !d->start_armed || d->command_active || d->pending) {
                z63_stop_write("TENC", base + addr, size, value);
                return;
            }
            d->command_active = true;
            d->commands++;
            if (d->synth_complete) {
                /* TENC2+0x4c == 0: single-frame NEF HE (0x004); == 1: streaming N-RAW (0x002). */
                uint32_t done_bit = (d->secondary_words[0x4c / 4] & 1u) ? 0x002u : 0x004u;
                if (z63_mov_tenc_complete(d, done_bit)) {
                    d->synth_completions++;
                }
            }
        }
        words[off / 4] = value;
        d->writes++;
        return;
    }
    uint32_t mask = z63_mov_tenc_mask(off);
    if (!mask || (value & ~(uint64_t)mask)) {
        z63_stop_write("TENC", base + addr, size, value);
        return;
    }
    words[off / 4] = value;
    d->writes++;
}

static const MemoryRegionOps z63_mov_tenc_ops = {
    .read = z63_mov_tenc_read,
    .write = z63_mov_tenc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void z63_mov_tenc_init(Object *owner, MemoryRegion *sysmem,
                              Z63MovTenc *d, qemu_irq irq)
{
    memset(d, 0, sizeof(*d));
    d->irq = irq;
    d->complete = z63_mov_tenc_complete;
    d->primary.dev = d;
    d->secondary.dev = d;
    d->secondary.secondary = true;
    memory_region_init_io(&d->primary.mr, owner, &z63_mov_tenc_ops,
                          &d->primary, "z63-mov-tenc", Z63_TENC_SIZE);
    memory_region_add_subregion(sysmem, Z63_TENC_BASE, &d->primary.mr);
    memory_region_init_io(&d->secondary.mr, owner, &z63_mov_tenc_ops,
                          &d->secondary, "z63-mov-tenc-2", Z63_TENC2_SIZE);
    memory_region_add_subregion(sysmem, Z63_TENC2_BASE, &d->secondary.mr);
}

#endif /* HW_ARM_NIKON_Z63_TENC_H */
