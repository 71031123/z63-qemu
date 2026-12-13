/*
 * Nikon Z 6III -- Hardware IPCU (Inter-Processor Communication Unit)
 * at 0x000c851000 (size 0x1000, 16 GIC SPIs 7..22).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Register semantics verified against li2010_0200i1.bi kernel image part0
 * (nikon_ipcu_irq @ 0x292934, nikon_ipcu_ioctl @ 0x292a3c,
 *  nikon_ipcu_write @ 0x292ad8, nikon_ipcu_probe @ 0x292df4):
 *
 *   +0x080 + ch*4     DST_STATUS[0..15] (16-bit): pending mailbox offset
 *                     (0x100 + m*0x80) for channel ch, or 0 if none.
 *   +0x100 + m*0x80   Mailbox m (m = 0..7):
 *     +0x00           MB_SRC  (8-bit) : write (1<<m) to claim when free.
 *     +0x04           MB_MODE (8/32b) : mode control (0x04 = auto-clear).
 *     +0x08           MB_SEND (8-bit) : write bit 0 = 1 to trigger dest IRQs.
 *     +0x10           MB_DST  (8/16b) : destination channel bitmask (ch 0..15).
 *     +0x14           MB_ACK  (16-bit): write (1<<ch) to ACK/clear channel ch;
 *                                       releases mailbox when pending==0.
 *     +0x40..+0x63    MB_DATA[0..8]   : 9 x 32-bit (36 B) payload words.
 *   +0x900            MB_STATUS (8-bit): 8-bit occupied bitmap (bit m = src!=0).
 */

#ifndef HW_ARM_NIKON_Z63_IPCU_H
#define HW_ARM_NIKON_Z63_IPCU_H

#include "hw/irq.h"
#include "system/memory.h"

#define Z63_IPCU_BASE       0x000C851000ULL
#define Z63_IPCU_SIZE       0x1000
#define Z63_IPCU_MBOXES     8
#define Z63_IPCU_CHANNELS   16
#define Z63_IPCU_WORDS      9
#define Z63_IPCU_SPI_BASE   7   /* SPIs 7..14 TX(0..7), 15..22 RX(8..15) */

typedef struct Z63IpcuMailbox {
    uint8_t src;
    uint32_t mode;
    uint16_t dst;
    uint16_t pending;           /* bit ch set while IRQ pending for ch */
    uint32_t data[Z63_IPCU_WORDS];
} Z63IpcuMailbox;

typedef struct Z63Ipcu {
    MemoryRegion region;
    qemu_irq irq[Z63_IPCU_CHANNELS];
    Z63IpcuMailbox mb[Z63_IPCU_MBOXES];
    uint64_t tx_count;
    uint64_t ack_count;
} Z63Ipcu;

static void z63_ipcu_update_irqs(Z63Ipcu *s)
{
    for (unsigned ch = 0; ch < Z63_IPCU_CHANNELS; ch++) {
        bool level = false;
        for (unsigned m = 0; m < Z63_IPCU_MBOXES; m++) {
            if (s->mb[m].pending & (1U << ch)) {
                level = true;
                break;
            }
        }
        if (s->irq[ch]) {
            qemu_set_irq(s->irq[ch], level ? 1 : 0);
        }
    }
}

static uint16_t z63_ipcu_dst_status(const Z63Ipcu *s, unsigned ch)
{
    if (ch >= Z63_IPCU_CHANNELS) {
        return 0;
    }
    for (unsigned m = 0; m < Z63_IPCU_MBOXES; m++) {
        if (s->mb[m].pending & (1U << ch)) {
            return (uint16_t)(0x100U + m * 0x80U);
        }
    }
    return 0;
}

static uint8_t z63_ipcu_mb_status(const Z63Ipcu *s)
{
    uint8_t mask = 0;
    for (unsigned m = 0; m < Z63_IPCU_MBOXES; m++) {
        if (s->mb[m].src != 0) {
            mask |= (uint8_t)(1U << m);
        }
    }
    return mask;
}

static void z63_ipcu_reset(Z63Ipcu *s)
{
    memset(s->mb, 0, sizeof(s->mb));
    s->tx_count = 0;
    s->ack_count = 0;
    z63_ipcu_update_irqs(s);
}

static uint64_t z63_ipcu_read(void *opaque, hwaddr addr, unsigned size)
{
    Z63Ipcu *s = opaque;

    if (addr >= 0x080 && addr < 0x080 + Z63_IPCU_CHANNELS * 4) {
        unsigned ch = (addr - 0x080) / 4;
        unsigned sub = (addr - 0x080) % 4;
        uint32_t v = z63_ipcu_dst_status(s, ch);
        return (v >> (sub * 8)) & ((size >= 4) ? 0xffffffffULL
                                               : ((1ULL << (size * 8)) - 1));
    }

    if (addr >= 0x100 && addr < 0x100 + Z63_IPCU_MBOXES * 0x80) {
        unsigned m = (addr - 0x100) / 0x80;
        unsigned off = (addr - 0x100) % 0x80;
        Z63IpcuMailbox *mb = &s->mb[m];

        if (off == 0x00) {
            return mb->src;
        }
        if (off == 0x04) {
            return mb->mode;
        }
        if (off == 0x08) {
            return mb->pending ? 1 : 0;
        }
        if (off == 0x10) {
            return mb->dst;
        }
        if (off == 0x14) {
            return mb->pending;
        }
        if (off >= 0x40 && off < 0x40 + Z63_IPCU_WORDS * 4) {
            unsigned w = (off - 0x40) / 4;
            unsigned sub = (off - 0x40) % 4;
            return mb->data[w] >> (sub * 8);
        }
        return 0;
    }

    if (addr == 0x900) {
        return z63_ipcu_mb_status(s);
    }
    return 0;
}

static void z63_ipcu_write(void *opaque, hwaddr addr, uint64_t value,
                           unsigned size)
{
    Z63Ipcu *s = opaque;

    if (addr >= 0x100 && addr < 0x100 + Z63_IPCU_MBOXES * 0x80) {
        unsigned m = (addr - 0x100) / 0x80;
        unsigned off = (addr - 0x100) % 0x80;
        Z63IpcuMailbox *mb = &s->mb[m];

        if (off == 0x00) {
            /* Atomic claim: only succeed if currently free (or clearing). */
            uint8_t v = (uint8_t)(value & 0xffU);
            if (v == 0) {
                mb->src = 0;
            } else if (mb->src == 0) {
                mb->src = v;
            }
            return;
        }
        if (off == 0x04) {
            mb->mode = (uint32_t)value;
            return;
        }
        if (off == 0x10) {
            mb->dst = (uint16_t)(value & 0xffffU);
            return;
        }
        if (off == 0x08) {
            if (value & 1U) {
                if (mb->dst == 0) {
                    mb->src = 0;
                    return;
                }
                mb->pending |= mb->dst;
                s->tx_count++;
                z63_ipcu_update_irqs(s);
            }
            return;
        }
        if (off == 0x14) {
            uint16_t ack = (uint16_t)(value & 0xffffU);
            mb->pending &= (uint16_t)~ack;
            s->ack_count++;
            if (mb->pending == 0) {
                /* Auto-clear / release mailbox once all destinations ACK. */
                mb->dst = 0;
                mb->src = 0;
            }
            z63_ipcu_update_irqs(s);
            return;
        }
        if (off >= 0x40 && off < 0x40 + Z63_IPCU_WORDS * 4) {
            unsigned w = (off - 0x40) / 4;
            if (size == 4 && ((off - 0x40) & 3) == 0) {
                mb->data[w] = (uint32_t)value;
            } else {
                unsigned sub = (off - 0x40) % 4;
                uint32_t mask = (size >= 4) ? 0xffffffffU
                                            : ((1U << (size * 8)) - 1U);
                mb->data[w] = (mb->data[w] & ~(mask << (sub * 8))) |
                              (((uint32_t)value & mask) << (sub * 8));
            }
            return;
        }
    }
}

static const MemoryRegionOps z63_ipcu_ops = {
    .read = z63_ipcu_read,
    .write = z63_ipcu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void z63_ipcu_init(Object *owner, MemoryRegion *sysmem,
                          DeviceState *gic, Z63Ipcu *s)
{
    memset(s, 0, sizeof(*s));
    for (unsigned ch = 0; ch < Z63_IPCU_CHANNELS; ch++) {
        s->irq[ch] = qdev_get_gpio_in(gic, Z63_GIC_SPI(Z63_IPCU_SPI_BASE + ch));
    }
    memory_region_init_io(&s->region, owner, &z63_ipcu_ops, s,
                          "z63-ipcu", Z63_IPCU_SIZE);
    memory_region_add_subregion(sysmem, Z63_IPCU_BASE, &s->region);
}

#endif /* HW_ARM_NIKON_Z63_IPCU_H */
