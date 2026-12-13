/*
 * Nikon Z 6III -- the vector DSPs' mailboxes (IPCU), and DSPs that say
 * they have booted.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Live view was refused frame by frame. The display module's frame entry,
 * sub_40E7FF80 (log 57, reason 2, ~30 a second), drops every frame while
 * sub_40E6ECC8 is false: (0xa03d26f30 | 0xa03d26f08) == 0 -- the live-view
 * mode's feature mask, 0x72000 here, from sub_40E974E4 -- or DSP 0 in
 * state 2. That state belongs to task DSPS0 (task table entry 181), whose
 * handler sub_40C8F780 moves it 0 -> 1 when it starts the DSP and 1 -> 2
 * on event bit 1, which DSP 0's message callback sub_40C8FC98 posts when,
 * in state 1, a message arrives whose first word is 0xffffffff. That is
 * the DSP's own firmware saying it has booted. Tasks DSPS1/DSPS2 and
 * callbacks 0x40c8fcb0/0x40c8fcc8 do the same for the other two.
 *
 * The DSPs are the three cores behind nikon-z63-dsp1c80.h's windows --
 * 0x1c800000, 0x1d800000, 0x1fc00000 -- which the interrupt name table
 * calls XM6_SEN, XM6_CV and NP2K. Each has an IPCU at +0x2000 (the
 * driver's base table 0xa02dc5990: 0x0c851000, the ARM's own, then
 * 0x1c802000, 0x1d802000, 0x1fc02000, 0x1b802000), with two interrupt
 * outputs: SPI 45/46 XM6_SEN_IPCU_0/1, 49/50 XM6_CV_IPCU_0/1, 41/42
 * NP2K_IPCU_0/1 (sub_40C2E2AC installs the stubs at 0x40c2e5d8..0x40c2e600
 * on INTIDs 0x4d/0x4e, 0x51/0x52, 0x49/0x4a). There is no DSP core in this
 * machine, so nothing ever answered and DSP 0 stayed in state 1.
 *
 * The IPCU, as this firmware drives it (0x40c2e6ac..0x40c2eaa4):
 *
 *   +0x080 + 4 o  output o's status: the address (low 12 bits) of the
 *                 mailbox it is for; the stub turns it into an index
 *   +0x100 + 0x80 k  mailbox k, k = 0..7:
 *     +0x00   source: a sender claims a free mailbox by writing its bit
 *             and reading it back (sub_40C2E6AC); 0 releases (sub_40C2E778)
 *     +0x04   mode (& 7)            +0x08   send = 1 (sub_40C2E91C)
 *     +0x10   destination mask      +0x14   receiver's acknowledge
 *     +0x20, +0x24, +0x30           masks the driver sets (no reader seen)
 *     +0x28   read by sub_40C2E878  +0x34   acknowledge clear
 *     +0x38   acknowledge status    +0x40   nine data words
 *   +0x900   which mailboxes are claimed (read by the claim loop)
 *
 * Output 1 is "a message for the ARM": the stub reads +0x084, sub_40C0A8B4
 * copies the nine words, writes the mailbox's +0x14 and calls the
 * channel's callback. Output 0 is "the receiver acknowledged your
 * message": +0x080, read +0x38, write it back to +0x34, release.
 *
 * What this model does, all of it DECLARED -- there is no DSP here:
 *
 *   - Each boot -- the driver's reset release sub_40C0A52C, +0x024 = 1
 *     then, with no boot image (address 0, as at every start here),
 *     +0x028 = 1 and later 0 (0x40c0a5fc) -- is followed after
 *     Z63_DSPIPC_BOOT_NS by the boot message: mailbox 7, word 0
 *     0xffffffff, the rest 0, on output 1. Mailbox 7 and the sender bit
 *     are choices; the ARM reads neither.
 *   - Every message the ARM sends is acknowledged at once on output 0,
 *     with the acknowledge status set to its destination mask.
 *   - And every job is finished at once, with nothing done. The ARM sends
 *     a job as four words -- command, two buffer addresses, and the job's
 *     word +24 (sub_40C90B24 -> sub_40C0A83C) -- and records the command
 *     in the slot the job came from (two per DSP, at +0x800 of the task
 *     object; sub_40C90630). A DSP-to-ARM message {command, result, slot}
 *     whose command matches that slot completes it (sub_40C8FC98 ->
 *     events 8 / 16 -> sub_40C90118). The reply here is {command, 0,
 *     word 3 when it is 0 or 1, else 0}: result 0, and no buffer is
 *     written -- whatever the ARM asks for, subject detection by the
 *     image's strings, it gets nothing. Which word carries the slot is an
 *     inference from the first job (word 3 = 0, slot 0). Without a reply
 *     the first job never finished, and the menu no longer opened.
 *
 * Levels: an output's interrupt is held until the ARM clears what it
 * reports (+0x14 for a message, +0x34 for an acknowledge).
 *
 * Run and stop. DSPs 1 and 2 are put to sleep as soon as they have booted,
 * and woken for each job: sub_40C8F780's event-2 path calls
 * sub_40C0A6E4(ctl, 3) for any DSP but 0 before it marks the DSP ready,
 * sub_40C90B24 calls sub_40C0A6E4(ctl, 2) when sub_40C0A64C reads 3, and
 * sub_40C90118 puts the DSP back to sleep when its queues are empty.
 * sub_40C0A6E4 on the core window:
 *
 *   +0x054 bits 3:2   state: (+0x54 >> 2) & 3 is sub_40C0A64C's answer
 *   +0x050 bit 0      the request, written as one word built from the
 *                     halfword reads of +0x050 and +0x052
 *
 *   if ((+0x54 & 0xc) == 0) wait until (+0x54 & 0xc) == 8;
 *   wake:  +0x50 |= 1, then wait until (+0x54 & 0xc) == 8;
 *   sleep: +0x50 &= ~1, then wait until (+0x54 & 0xc) == 0xc,
 *
 * every wait a bare spin with no timeout. So 8 is "running", 0xc
 * "stopped", and 0 a state the driver waits out -- read here as the DSP
 * not having started yet. The window returned its reset value 0 for
 * +0x54, and DSP 1's task (DSPS1) spun at 0x40c0a700 from its boot on,
 * holding CPU 2: DSP 1 never became ready, and the photometry stage that
 * submits to it (sub_40FDC5F0 -> loc_40FD43BC -> sub_40C8FF78) waited
 * forever with its module's lock held -- which in turn blocked the
 * AE's first live-view frames, so the frame pipeline stalled.
 *
 * Here, DECLARED, since no DSP core runs: the state reads 0 from a boot
 * request (+0x024 = 1) until the boot message, then 8; a write of +0x050
 * after that sets 8 or 0xc by its bit 0 at once. +0x050..+0x057 are served
 * by this model over the window, at the 2- and 4-byte widths the driver
 * uses (sub_40C0A6E4 reads +0x052 as a halfword).
 */

#ifndef HW_ARM_NIKON_Z63_DSPIPC_H
#define HW_ARM_NIKON_Z63_DSPIPC_H

#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>

#define Z63_IPCU_OFFSET         0x2000      /* inside each DSP window */
#define Z63_IPCU_SIZE           0x1000
#define Z63_IPCU_MBOXES         8
#define Z63_IPCU_MBOX(k)        (0x100 + 0x80 * (k))
#define Z63_IPCU_STATUS(o)      (0x080 + 4 * (o))
#define Z63_IPCU_CLAIMED        0x900

#define Z63_IPCU_SRC            0x00
#define Z63_IPCU_MODE           0x04
#define Z63_IPCU_SEND           0x08
#define Z63_IPCU_DEST           0x10
#define Z63_IPCU_RACK           0x14
#define Z63_IPCU_ACLR           0x34
#define Z63_IPCU_ASTAT          0x38
#define Z63_IPCU_DATA           0x40
#define Z63_IPCU_WORDS          9

#define Z63_DSPIPC_BOOT_NS      (1 * SCALE_MS)
#define Z63_DSPIPC_BOOT_MBOX    7
#define Z63_DSPIPC_DSP_BIT      0x2         /* the sender the DSP claims as */
#define Z63_DSPIPC_NAMED        8

#define Z63_DSP_RUN_OFFSET      0x050       /* +0x050..+0x057 of the core */
#define Z63_DSP_RUN_SIZE        8
#define Z63_DSP_STATE           0x4         /* +0x054, in that range */
#define Z63_DSP_STARTING        0x0
#define Z63_DSP_RUNNING         0x8
#define Z63_DSP_STOPPED         0xc

typedef struct Z63DspIpc {
    MemoryRegion mr;
    const char *name;
    hwaddr base;                    /* the IPCU's own base */
    Z63RegWindow *core;             /* the DSP's control window */
    qemu_irq irq[2];                /* 0: acknowledge, 1: message */
    uint32_t regs[Z63_IPCU_SIZE / 4];
    QEMUTimer *boot_timer;
    bool booted;                    /* this boot's message has gone */
    uint64_t boots, sent, acked, replied, runs;
    /* +0x050 (the run request) and +0x054 (the state) of the core. */
    MemoryRegion run_mr;
    uint32_t run, state;
    /* Replies waiting for the DSP-to-ARM mailbox, oldest first. */
    uint32_t reply[16][2];          /* command, slot */
    unsigned reply_head, reply_count;
} Z63DspIpc;

static Z63DspIpc z63_dspipc[3];

/* SPIs, output 0 and 1, in the order of z63_dsp1c80[]. */
static const uint8_t z63_dspipc_spi[3][2] = {
    { Z63_SPI_XM6_SEN_IPCU_0, Z63_SPI_XM6_SEN_IPCU_1 },  /* 0x1c800000 */
    { Z63_SPI_XM6_CV_IPCU_0,  Z63_SPI_XM6_CV_IPCU_1 },   /* 0x1d800000 */
    { Z63_SPI_NP2K_IPCU_0,    Z63_SPI_NP2K_IPCU_1 },     /* 0x1fc00000 */
};

static bool z63_dspipc_known(hwaddr off)
{
    hwaddr r;

    if (off == 0x000 || off == Z63_IPCU_STATUS(0) ||
        off == Z63_IPCU_STATUS(1) || off == Z63_IPCU_CLAIMED) {
        return true;
    }
    if (off < Z63_IPCU_MBOX(0) || off >= Z63_IPCU_MBOX(Z63_IPCU_MBOXES)) {
        return false;
    }
    r = (off - Z63_IPCU_MBOX(0)) % 0x80;
    switch (r) {
    case Z63_IPCU_SRC: case Z63_IPCU_MODE: case Z63_IPCU_SEND:
    case Z63_IPCU_DEST: case Z63_IPCU_RACK: case 0x20: case 0x24:
    case 0x28: case 0x30: case Z63_IPCU_ACLR: case Z63_IPCU_ASTAT:
        return true;
    default:
        return r >= Z63_IPCU_DATA && r < Z63_IPCU_DATA + 4 * Z63_IPCU_WORDS;
    }
}

static uint32_t *z63_dspipc_reg(Z63DspIpc *d, unsigned k, unsigned r)
{
    return &d->regs[(Z63_IPCU_MBOX(k) + r) / 4];
}

/* Output 0 reports the first mailbox with an acknowledge outstanding. */
static void z63_dspipc_ack_update(Z63DspIpc *d)
{
    uint32_t status = 0;

    for (unsigned k = 0; k < Z63_IPCU_MBOXES && !status; k++) {
        if (*z63_dspipc_reg(d, k, Z63_IPCU_ASTAT)) {
            status = Z63_IPCU_MBOX(k);
        }
    }
    d->regs[Z63_IPCU_STATUS(0) / 4] = status;
    qemu_set_irq(d->irq[0], status != 0);
}

/* Put a message from the DSP in its mailbox and raise output 1. */
static void z63_dspipc_post(Z63DspIpc *d, const uint32_t *w, unsigned n)
{
    unsigned k = Z63_DSPIPC_BOOT_MBOX;

    *z63_dspipc_reg(d, k, Z63_IPCU_SRC) = Z63_DSPIPC_DSP_BIT;
    *z63_dspipc_reg(d, k, Z63_IPCU_DEST) = 1;
    for (unsigned i = 0; i < Z63_IPCU_WORDS; i++) {
        *z63_dspipc_reg(d, k, Z63_IPCU_DATA + 4 * i) = i < n ? w[i] : 0;
    }
    d->regs[Z63_IPCU_STATUS(1) / 4] = Z63_IPCU_MBOX(k);
    qemu_set_irq(d->irq[1], 1);
}

static bool z63_dspipc_busy(Z63DspIpc *d)
{
    return d->regs[Z63_IPCU_STATUS(1) / 4] != 0;
}

/* The next queued reply, once the mailbox is free. */
static void z63_dspipc_next(Z63DspIpc *d)
{
    uint32_t w[3];

    if (z63_dspipc_busy(d) || !d->reply_count) {
        return;
    }
    w[0] = d->reply[d->reply_head][0];
    w[1] = 0;
    w[2] = d->reply[d->reply_head][1];
    d->reply_head = (d->reply_head + 1) % ARRAY_SIZE(d->reply);
    d->reply_count--;
    if (d->replied++ < Z63_DSPIPC_NAMED) {
        error_report("Z63_DSPIPC: %s: job %#x (slot %u) finished, result 0, "
                     "nothing written (DECLARED)", d->name, w[0], w[2]);
    }
    z63_dspipc_post(d, w, 3);
}

static void z63_dspipc_boot(void *opaque)
{
    Z63DspIpc *d = opaque;
    static const uint32_t ready = 0xffffffff;

    if (z63_dspipc_busy(d)) {
        timer_mod(d->boot_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  Z63_DSPIPC_BOOT_NS);
        return;
    }
    d->booted = true;
    d->state = Z63_DSP_RUNNING;
    d->reply_count = 0;
    if (d->boots++ < Z63_DSPIPC_NAMED) {
        error_report("Z63_DSPIPC: %s released from reset; its boot message "
                     "(word 0xffffffff, mailbox %u) is DECLARED -- no DSP "
                     "core runs here (nikon-z63-dspipc.h)", d->name,
                     Z63_DSPIPC_BOOT_MBOX);
    }
    z63_dspipc_post(d, &ready, 1);
}

/* The DSP's control window: +0x024 = 1 starts a boot sequence and +0x028
 * written 0 ends it (sub_40C0A52C, then sub_40C0A5F4 at 0x40c0a5fc). */
static void z63_dspipc_core_write(void *opaque, hwaddr off, uint32_t value)
{
    Z63DspIpc *d = opaque;

    if (off == 0x024 && value == 1) {
        d->booted = false;
        d->state = Z63_DSP_STARTING;
        timer_del(d->boot_timer);
    } else if (off == 0x028 && value == 0 && !d->booted &&
               d->core->words[0x024 / 4] == 1) {
        timer_mod(d->boot_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  Z63_DSPIPC_BOOT_NS);
    }
}

static uint64_t z63_dspipc_read(void *opaque, hwaddr off, unsigned size)
{
    Z63DspIpc *d = opaque;

    if (size != 4 || (off & 3) || !z63_dspipc_known(off)) {
        z63_stop_read(d->name, d->base + off, size);
        return 0;
    }
    if (off == Z63_IPCU_CLAIMED) {
        uint32_t v = 0;

        for (unsigned k = 0; k < Z63_IPCU_MBOXES; k++) {
            v |= (*z63_dspipc_reg(d, k, Z63_IPCU_SRC) != 0) << k;
        }
        return v;
    }
    return d->regs[off / 4];
}

static void z63_dspipc_write(void *opaque, hwaddr off, uint64_t value,
                             unsigned size)
{
    Z63DspIpc *d = opaque;
    unsigned k, r;

    if (size != 4 || (off & 3) || !z63_dspipc_known(off) ||
        off == Z63_IPCU_CLAIMED || off == Z63_IPCU_STATUS(0) ||
        off == Z63_IPCU_STATUS(1)) {
        z63_stop_write(d->name, d->base + off, size, value);
        return;
    }
    d->regs[off / 4] = value;
    if (off < Z63_IPCU_MBOX(0)) {
        return;
    }
    k = (off - Z63_IPCU_MBOX(0)) / 0x80;
    r = (off - Z63_IPCU_MBOX(0)) % 0x80;
    switch (r) {
    case Z63_IPCU_SEND:
        if (value & 1) {
            /* The ARM sent; the DSP takes it and acknowledges. */
            uint32_t dest = *z63_dspipc_reg(d, k, Z63_IPCU_DEST);
            uint32_t *w = z63_dspipc_reg(d, k, Z63_IPCU_DATA);

            *z63_dspipc_reg(d, k, Z63_IPCU_ASTAT) = dest ? dest : 1;
            if (d->sent++ < Z63_DSPIPC_NAMED) {
                error_report("Z63_DSPIPC: %s: ARM message on mailbox %u "
                             "(to 0x%x): %08x %08x %08x %08x -- acknowledged "
                             "(DECLARED)", d->name, k, dest,
                             w[0], w[1], w[2], w[3]);
            }
            if (d == &z63_dspipc[2]) {
                if (w[0] == 0x1du) {
                    z63_af_neupro_on_np2k_init(w[1]);
                } else if (w[0] == 0x1fu || w[0] == 0x20u) {
                    z63_ipu_handle_np2k_job(w[0], w[1], w[2]);
                }
            } else if (d == &z63_dspipc[1] &&
                       (w[0] == 0x19u || w[0] == 0x1au || w[0] == 0x1bu)) {
                z63_af_neupro_on_xm6_cv_job(w[0], w[1], w[2]);
            }
            if (d->reply_count < ARRAY_SIZE(d->reply)) {
                unsigned t = (d->reply_head + d->reply_count) %
                             ARRAY_SIZE(d->reply);

                d->reply[t][0] = w[0];
                d->reply[t][1] = w[3] <= 1 ? w[3] : 0;
                d->reply_count++;
            }
            z63_dspipc_ack_update(d);
            z63_dspipc_next(d);
        }
        break;
    case Z63_IPCU_ACLR:
        *z63_dspipc_reg(d, k, Z63_IPCU_ASTAT) &= ~(uint32_t)value;
        d->acked++;
        z63_dspipc_ack_update(d);
        break;
    case Z63_IPCU_RACK:
        /* The ARM has read a message of the DSP's: the DSP releases it. */
        if (*z63_dspipc_reg(d, k, Z63_IPCU_SRC) == Z63_DSPIPC_DSP_BIT &&
            d->regs[Z63_IPCU_STATUS(1) / 4] == Z63_IPCU_MBOX(k)) {
            memset(z63_dspipc_reg(d, k, 0), 0, 0x80);
            d->regs[Z63_IPCU_STATUS(1) / 4] = 0;
            qemu_set_irq(d->irq[1], 0);
            z63_dspipc_next(d);
        }
        break;
    default:
        break;
    }
}

static const MemoryRegionOps z63_dspipc_ops = {
    .read = z63_dspipc_read,
    .write = z63_dspipc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static uint64_t z63_dsp_run_read(void *opaque, hwaddr off, unsigned size)
{
    Z63DspIpc *d = opaque;
    hwaddr addr = d->core->base + Z63_DSP_RUN_OFFSET + off;

    if (size == 4 && off == 0) {
        return d->run;
    }
    if (size == 2 && (off == 0 || off == 2)) {
        return extract32(d->run, 8 * off, 16);
    }
    if (size == 4 && off == Z63_DSP_STATE) {
        return d->state;
    }
    z63_stop_read(d->core->name, addr, size);
    return 0;
}

static void z63_dsp_run_write(void *opaque, hwaddr off, uint64_t value,
                              unsigned size)
{
    Z63DspIpc *d = opaque;

    if (size != 4 || off != 0) {
        z63_stop_write(d->core->name, d->core->base + Z63_DSP_RUN_OFFSET + off,
                       size, value);
        return;
    }
    d->run = value;
    if (d->booted) {
        d->state = (value & 1) ? Z63_DSP_RUNNING : Z63_DSP_STOPPED;
    }
    if (d->runs++ < Z63_DSPIPC_NAMED) {
        error_report("Z63_DSPIPC: %s +0x050 = 0x%x: %s at once (DECLARED, "
                     "nikon-z63-dspipc.h)", d->core->name, (uint32_t)value,
                     !d->booted ? "not booted, state unchanged" :
                     (value & 1) ? "running" : "stopped");
    }
}

static const MemoryRegionOps z63_dsp_run_ops = {
    .read = z63_dsp_run_read,
    .write = z63_dsp_run_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 2, .max_access_size = 4 },
};

/* Over each DSP window's +0x2000 page, which the window otherwise serves
 * as one storage word (+0x2000, kept here as offset 0). */
static void z63_dspipc_init(Object *owner, MemoryRegion *sysmem,
                            DeviceState *gic, Z63RegWindow *cores)
{
    for (unsigned i = 0; i < ARRAY_SIZE(z63_dspipc); i++) {
        Z63DspIpc *d = &z63_dspipc[i];

        d->core = &cores[i];
        d->base = cores[i].base + Z63_IPCU_OFFSET;
        d->name = g_strdup_printf("IPCU-0x%" HWADDR_PRIX, d->base);
        d->irq[0] = qdev_get_gpio_in(gic, Z63_GIC_SPI(z63_dspipc_spi[i][0]));
        d->irq[1] = qdev_get_gpio_in(gic, Z63_GIC_SPI(z63_dspipc_spi[i][1]));
        d->boot_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, z63_dspipc_boot, d);
        cores[i].write_hook = z63_dspipc_core_write;
        cores[i].write_hook_opaque = d;
        memory_region_init_io(&d->mr, owner, &z63_dspipc_ops, d, d->name,
                              Z63_IPCU_SIZE);
        memory_region_add_subregion_overlap(sysmem, d->base, &d->mr, 1);
        memory_region_init_io(&d->run_mr, owner, &z63_dsp_run_ops, d,
                              "dsp-run", Z63_DSP_RUN_SIZE);
        memory_region_add_subregion_overlap(sysmem,
                                            cores[i].base + Z63_DSP_RUN_OFFSET,
                                            &d->run_mr, 1);
    }
}


/* ------------------------------------------------------------------ */
/* TL4 Audio DSP (0x1b800000, IPCU 0x1b802000, SPI 54/55, NoC Grp 10) */
/* ------------------------------------------------------------------ */

#define Z63_TL4_BOOT_MAGIC_PA   0xa00080000ULL
#define Z63_TL4_BOOT_MAGIC      0x53535353u
#define Z63_TL4_MAX_AUDIO_BYTES (1024u * 1024u)

typedef struct Z63Tl4Ipc {
    MemoryRegion mr;
    const char *name;
    hwaddr base;
    Z63RegWindow *core;
    Z63Noc *noc;
    qemu_irq irq[2];                /* 0: ACK (SPI 54), 1: MSG (SPI 55) */
    uint32_t regs[Z63_IPCU_SIZE / 4];
    QEMUTimer *boot_timer;
    uint32_t audio_mode;            /* 1:32->24, 2:24->32, 3:32->16, 4:24->16 */
    uint32_t audio_src_bus;
    uint32_t audio_dst_bus;
    uint64_t boots, packs, pack_bytes;
    uint32_t reply[16][4];
    uint8_t reply_len[16];
    unsigned reply_head, reply_count;
    /* Host-only transient AAC-LC encoder state (not part of VMState wire format) */
    uint32_t aac_work_bus;
    uint32_t aac_in_bus;
    uint32_t aac_out_bus;
    uint32_t aac_adts_bus;
    uint32_t aac_format;            /* 1: raw AAC-LC (MP4), 2: ADTS */
    uint32_t aac_bitrate;           /* bps, e.g. 256000 (0x3e800) */
    uint32_t aac_pcm_mode;          /* 1: 16-bit LE stereo (0x1000), 2: 32-bit LE stereo (0x2000) */
    AVCodecContext *aac_ctx;
    AVFrame *aac_frame;
    AVPacket *aac_pkt;
    int64_t aac_pts;
    uint64_t aac_frames;
    uint64_t aac_bytes;
} Z63Tl4Ipc;

static Z63Tl4Ipc z63_tl4_ipc;

static uint32_t *z63_tl4_reg(Z63Tl4Ipc *t, unsigned k, unsigned r)
{
    return &t->regs[(Z63_IPCU_MBOX(k) + r) / 4];
}

static void z63_tl4_ack_update(Z63Tl4Ipc *t)
{
    uint32_t status = 0;

    for (unsigned k = 0; k < Z63_IPCU_MBOXES && !status; k++) {
        if (*z63_tl4_reg(t, k, Z63_IPCU_ASTAT)) {
            status = Z63_IPCU_MBOX(k);
        }
    }
    t->regs[Z63_IPCU_STATUS(0) / 4] = status;
    qemu_set_irq(t->irq[0], status != 0);
}

static void z63_tl4_post(Z63Tl4Ipc *t, const uint32_t *w, unsigned n)
{
    unsigned k = Z63_DSPIPC_BOOT_MBOX;

    *z63_tl4_reg(t, k, Z63_IPCU_SRC) = Z63_DSPIPC_DSP_BIT;
    *z63_tl4_reg(t, k, Z63_IPCU_DEST) = 2;
    for (unsigned i = 0; i < Z63_IPCU_WORDS; i++) {
        *z63_tl4_reg(t, k, Z63_IPCU_DATA + 4 * i) = i < n ? w[i] : 0;
    }
    t->regs[Z63_IPCU_STATUS(1) / 4] = Z63_IPCU_MBOX(k);
    qemu_set_irq(t->irq[1], 1);
}

static bool z63_tl4_busy(Z63Tl4Ipc *t)
{
    return t->regs[Z63_IPCU_STATUS(1) / 4] != 0;
}

static void z63_tl4_next(Z63Tl4Ipc *t)
{
    uint32_t w[4];
    unsigned n;

    if (z63_tl4_busy(t) || !t->reply_count) {
        return;
    }
    memcpy(w, t->reply[t->reply_head], sizeof(w));
    n = t->reply_len[t->reply_head];
    t->reply_head = (t->reply_head + 1) % ARRAY_SIZE(t->reply);
    t->reply_count--;
    z63_tl4_post(t, w, n);
}

static void z63_tl4_enqueue(Z63Tl4Ipc *t, const uint32_t *w, unsigned n)
{
    if (t->reply_count < ARRAY_SIZE(t->reply)) {
        unsigned slot = (t->reply_head + t->reply_count) % ARRAY_SIZE(t->reply);
        memset(t->reply[slot], 0, sizeof(t->reply[slot]));
        for (unsigned i = 0; i < n && i < 4; i++) {
            t->reply[slot][i] = w[i];
        }
        t->reply_len[slot] = n > 4 ? 4 : n;
        t->reply_count++;
    }
}

static bool z63_tl4_audio_pack(Z63Tl4Ipc *t, uint32_t in_bytes,
                               uint32_t out_bytes)
{
    hwaddr src_pa = 0, dst_pa = 0;
    g_autofree uint8_t *in_buf = NULL;
    g_autofree uint8_t *out_buf = NULL;

    if (!t->noc || !in_bytes || !out_bytes ||
        in_bytes > Z63_TL4_MAX_AUDIO_BYTES ||
        out_bytes > Z63_TL4_MAX_AUDIO_BYTES) {
        return false;
    }
    if (!z63_noc_translate(t->noc, 10, false, t->audio_src_bus,
                           in_bytes, &src_pa) ||
        !z63_noc_translate(t->noc, 10, true, t->audio_dst_bus,
                           out_bytes, &dst_pa)) {
        error_report("Z63_TL4: NoC grp10 translate failed src=0x%08x(%u) "
                     "dst=0x%08x(%u)", t->audio_src_bus, in_bytes,
                     t->audio_dst_bus, out_bytes);
        return false;
    }

    in_buf = g_malloc(in_bytes);
    out_buf = g_malloc0(out_bytes);
    if (address_space_read(&address_space_memory, src_pa,
                           MEMTXATTRS_UNSPECIFIED, in_buf, in_bytes) !=
        MEMTX_OK) {
        return false;
    }

    switch (t->audio_mode) {
    case 1: { /* 32-bit LE (upper 24 bits, shift=8) -> 24-bit LE */
        uint32_t samples = MIN(in_bytes / 4u, out_bytes / 3u);
        for (uint32_t i = 0; i < samples; i++) {
            out_buf[i * 3u + 0] = in_buf[i * 4u + 1];
            out_buf[i * 3u + 1] = in_buf[i * 4u + 2];
            out_buf[i * 3u + 2] = in_buf[i * 4u + 3];
        }
        break;
    }
    case 2: { /* 24-bit LE -> 32-bit LE (shift=8) */
        uint32_t samples = MIN(in_bytes / 3u, out_bytes / 4u);
        for (uint32_t i = 0; i < samples; i++) {
            out_buf[i * 4u + 0] = 0;
            out_buf[i * 4u + 1] = in_buf[i * 3u + 0];
            out_buf[i * 4u + 2] = in_buf[i * 3u + 1];
            out_buf[i * 4u + 3] = in_buf[i * 3u + 2];
        }
        break;
    }
    case 3: { /* 32-bit LE -> 16-bit LE (top 16 bits) */
        uint32_t samples = MIN(in_bytes / 4u, out_bytes / 2u);
        for (uint32_t i = 0; i < samples; i++) {
            out_buf[i * 2u + 0] = in_buf[i * 4u + 2];
            out_buf[i * 2u + 1] = in_buf[i * 4u + 3];
        }
        break;
    }
    case 4: { /* 24-bit LE -> 16-bit LE (top 16 bits) */
        uint32_t samples = MIN(in_bytes / 3u, out_bytes / 2u);
        for (uint32_t i = 0; i < samples; i++) {
            out_buf[i * 2u + 0] = in_buf[i * 3u + 1];
            out_buf[i * 2u + 1] = in_buf[i * 3u + 2];
        }
        break;
    }
    default:
        return false;
    }

    if (address_space_write(&address_space_memory, dst_pa,
                            MEMTXATTRS_UNSPECIFIED, out_buf, out_bytes) !=
        MEMTX_OK) {
        return false;
    }
    t->packs++;
    t->pack_bytes += out_bytes;
    if (t->packs == 1) {
        error_report("Z63_TL4: audio pack #1 mode=%u in=%u -> out=%u "
                     "(src=0x%08x->0x%" HWADDR_PRIx " dst=0x%08x->0x%" HWADDR_PRIx ")",
                     t->audio_mode, in_bytes, out_bytes,
                     t->audio_src_bus, src_pa, t->audio_dst_bus, dst_pa);
    }
    return true;
}

static void z63_tl4_aac_close(Z63Tl4Ipc *t)
{
    if (t->aac_pkt) {
        av_packet_free(&t->aac_pkt);
    }
    if (t->aac_frame) {
        av_frame_free(&t->aac_frame);
    }
    if (t->aac_ctx) {
        avcodec_free_context(&t->aac_ctx);
    }
    t->aac_pts = 0;
}

static bool z63_tl4_aac_open(Z63Tl4Ipc *t, const uint32_t *w)
{
    z63_tl4_aac_close(t);

    t->aac_work_bus = w[2];
    t->aac_in_bus = w[3];
    t->aac_out_bus = w[4];
    t->aac_adts_bus = w[5];
    t->aac_format = w[6];
    t->aac_bitrate = (w[7] >= 64000u && w[7] <= 512000u) ? w[7] : 256000u;
    t->aac_pcm_mode = (w[8] == 2u) ? 2u : 1u;

    if ((t->aac_format != 1u && t->aac_format != 2u) ||
        !t->aac_in_bus || !t->aac_out_bus ||
        (t->aac_format == 2u && !t->aac_adts_bus)) {
        error_report("Z63_TL4: invalid AAC-LC open params fmt=%u in=0x%08x out=0x%08x adts=0x%08x",
                     t->aac_format, t->aac_in_bus, t->aac_out_bus, t->aac_adts_bus);
        return false;
    }

    const AVCodec *enc = avcodec_find_encoder(AV_CODEC_ID_AAC);
    if (!enc) {
        error_report("Z63_TL4: AV_CODEC_ID_AAC encoder unavailable");
        return false;
    }
    t->aac_ctx = avcodec_alloc_context3(enc);
    t->aac_frame = av_frame_alloc();
    t->aac_pkt = av_packet_alloc();
    if (!t->aac_ctx || !t->aac_frame || !t->aac_pkt) {
        z63_tl4_aac_close(t);
        return false;
    }

    t->aac_ctx->sample_rate = 48000;
    t->aac_ctx->bit_rate = (int64_t)t->aac_bitrate;
    t->aac_ctx->sample_fmt = AV_SAMPLE_FMT_FLTP;
    t->aac_ctx->profile = FF_PROFILE_AAC_LOW;
    av_channel_layout_default(&t->aac_ctx->ch_layout, 2);
    t->aac_ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;

    if (avcodec_open2(t->aac_ctx, enc, NULL) < 0 || t->aac_ctx->frame_size != 1024) {
        error_report("Z63_TL4: failed to open AAC-LC encoder (bitrate=%u)",
                     t->aac_bitrate);
        z63_tl4_aac_close(t);
        return false;
    }

    t->aac_frame->nb_samples = 1024;
    t->aac_frame->format = AV_SAMPLE_FMT_FLTP;
    if (av_channel_layout_copy(&t->aac_frame->ch_layout,
                               &t->aac_ctx->ch_layout) < 0 ||
        av_frame_get_buffer(t->aac_frame, 0) < 0) {
        z63_tl4_aac_close(t);
        return false;
    }

    /* Prime the native AAC encoder's 1-frame lookahead (initial_padding=1024)
     * so every subsequent firmware w[0]=1,w[1]=3 call produces 1 packet
     * synchronously (matching Z6III AACCSEV1's 1-frame priming discard). */
    if (av_frame_make_writable(t->aac_frame) < 0) {
        error_report("Z63_TL4: AAC-LC priming av_frame_make_writable failed");
        z63_tl4_aac_close(t);
        return false;
    }
    memset(t->aac_frame->data[0], 0, 1024 * sizeof(float));
    memset(t->aac_frame->data[1], 0, 1024 * sizeof(float));
    t->aac_frame->pts = 0;
    if (avcodec_send_frame(t->aac_ctx, t->aac_frame) < 0) {
        error_report("Z63_TL4: AAC-LC priming avcodec_send_frame failed");
        z63_tl4_aac_close(t);
        return false;
    }
    int prime_rc = avcodec_receive_packet(t->aac_ctx, t->aac_pkt);
    if (prime_rc == 0) {
        av_packet_unref(t->aac_pkt);
    } else if (prime_rc != AVERROR(EAGAIN)) {
        error_report("Z63_TL4: AAC-LC priming avcodec_receive_packet failed (%d)", prime_rc);
        z63_tl4_aac_close(t);
        return false;
    }
    t->aac_pts = 1024;

    error_report("Z63_TL4: AAC-LC encoder open fmt=%u bitrate=%u pcm_mode=%u "
                 "in=0x%08x out=0x%08x adts=0x%08x",
                 t->aac_format, t->aac_bitrate, t->aac_pcm_mode,
                 t->aac_in_bus, t->aac_out_bus, t->aac_adts_bus);
    return true;
}

static bool z63_tl4_aac_encode(Z63Tl4Ipc *t, uint32_t *out_len)
{
    hwaddr src_pa = 0, dst_pa = 0;
    uint32_t in_bytes = (t->aac_pcm_mode == 2u) ? 0x2000u : 0x1000u;
    uint8_t pcm_buf[0x2000];

    *out_len = 0;
    if (!t->noc || !t->aac_ctx || !t->aac_frame || !t->aac_pkt) {
        return false;
    }
    /* AACCSEV1 (FUN_402bb524 @ 0x402bb524) copies PCM to inbuf + 0x804. */
    if (t->aac_in_bus > UINT32_MAX - 0x804u) {
        return false;
    }
    if (!z63_noc_translate(t->noc, 10, false, t->aac_in_bus + 0x804u,
                           in_bytes, &src_pa) ||
        !z63_noc_translate(t->noc, 10, true, t->aac_out_bus,
                           0x1000u, &dst_pa)) {
        error_report("Z63_TL4: AAC NoC grp10 translate failed in=0x%08x out=0x%08x",
                     t->aac_in_bus + 0x804u, t->aac_out_bus);
        return false;
    }
    if (address_space_read(&address_space_memory, src_pa,
                           MEMTXATTRS_UNSPECIFIED, pcm_buf, in_bytes) !=
        MEMTX_OK) {
        return false;
    }
    if (av_frame_make_writable(t->aac_frame) < 0) {
        return false;
    }

    float *left = (float *)t->aac_frame->data[0];
    float *right = (float *)t->aac_frame->data[1];
    if (t->aac_pcm_mode == 2u) {
        for (unsigned i = 0; i < 1024; i++) {
            int32_t l = (int32_t)ldl_le_p(pcm_buf + i * 8u);
            int32_t r = (int32_t)ldl_le_p(pcm_buf + i * 8u + 4u);
            left[i] = (float)l * (1.0f / 2147483648.0f);
            right[i] = (float)r * (1.0f / 2147483648.0f);
        }
    } else {
        for (unsigned i = 0; i < 1024; i++) {
            int16_t l = (int16_t)lduw_le_p(pcm_buf + i * 4u);
            int16_t r = (int16_t)lduw_le_p(pcm_buf + i * 4u + 2u);
            left[i] = (float)l * (1.0f / 32768.0f);
            right[i] = (float)r * (1.0f / 32768.0f);
        }
    }

    t->aac_frame->pts = t->aac_pts;
    t->aac_pts += 1024;
    if (avcodec_send_frame(t->aac_ctx, t->aac_frame) < 0) {
        return false;
    }
    int rc = avcodec_receive_packet(t->aac_ctx, t->aac_pkt);
    if (rc < 0 || t->aac_pkt->size <= 0 || t->aac_pkt->size > 0x1000) {
        error_report("Z63_TL4: AAC-LC receive_packet failed (rc=%d, size=%d)",
                     rc, t->aac_pkt->size);
        av_packet_unref(t->aac_pkt);
        return false;
    }

    uint32_t sz = (uint32_t)t->aac_pkt->size;
    bool wr_ok = (address_space_write(&address_space_memory, dst_pa,
                                      MEMTXATTRS_UNSPECIFIED,
                                      t->aac_pkt->data, sz) == MEMTX_OK);
    av_packet_unref(t->aac_pkt);
    if (!wr_ok) {
        return false;
    }

    if (t->aac_format == 2u) {
        hwaddr adts_pa = 0;
        if (!t->aac_adts_bus ||
            !z63_noc_translate(t->noc, 10, true, t->aac_adts_bus, 7u, &adts_pa)) {
            error_report("Z63_TL4: AAC ADTS NoC grp10 translate failed adts=0x%08x",
                         t->aac_adts_bus);
            return false;
        }
        uint32_t flen = sz + 7u;
        uint8_t adts[7] = {
            0xff, 0xf1,
            (uint8_t)((1u << 6) | (3u << 2) | ((2u >> 2) & 1u)),
            (uint8_t)(((2u & 3u) << 6) | ((flen >> 11) & 3u)),
            (uint8_t)((flen >> 3) & 0xffu),
            (uint8_t)(((flen & 7u) << 5) | 0x1fu),
            0xfc,
        };
        if (address_space_write(&address_space_memory, adts_pa,
                                MEMTXATTRS_UNSPECIFIED, adts, sizeof(adts)) != MEMTX_OK) {
            error_report("Z63_TL4: AAC ADTS write failed pa=0x%" HWADDR_PRIx, adts_pa);
            return false;
        }
    }

    *out_len = sz;
    t->aac_frames++;
    t->aac_bytes += sz;
    if (t->aac_frames == 1) {
        error_report("Z63_TL4: AAC-LC encode #1 in=%u -> out=%u "
                     "(src=0x%08x->0x%" HWADDR_PRIx " dst=0x%08x->0x%" HWADDR_PRIx ")",
                     in_bytes, sz, t->aac_in_bus + 0x804u, src_pa,
                     t->aac_out_bus, dst_pa);
    }
    return true;
}

static void z63_tl4_boot_cb(void *opaque)
{
    Z63Tl4Ipc *t = opaque;
    static const uint32_t ready = 3;

    if (z63_tl4_busy(t)) {
        timer_mod(t->boot_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  Z63_DSPIPC_BOOT_NS);
        return;
    }
    address_space_stl_le(&address_space_memory, Z63_TL4_BOOT_MAGIC_PA,
                         Z63_TL4_BOOT_MAGIC, MEMTXATTRS_UNSPECIFIED, NULL);
    t->boots++;
    if (t->boots <= Z63_DSPIPC_NAMED) {
        error_report("Z63_TL4: boot/start ready (magic 0x%08x @ 0x%"
                     HWADDR_PRIx ", IPCU msg 3)", Z63_TL4_BOOT_MAGIC,
                     (hwaddr)Z63_TL4_BOOT_MAGIC_PA);
    }
    z63_tl4_post(t, &ready, 1);
}

static void z63_tl4_core_write(void *opaque, hwaddr off, uint32_t value)
{
    Z63Tl4Ipc *t = opaque;

    if (off == 0x02c && (value & 0x10)) {
        z63_tl4_aac_close(t);
        address_space_stl_le(&address_space_memory, Z63_TL4_BOOT_MAGIC_PA,
                             Z63_TL4_BOOT_MAGIC, MEMTXATTRS_UNSPECIFIED, NULL);
        timer_mod(t->boot_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  Z63_DSPIPC_BOOT_NS);
    }
}

static uint64_t z63_tl4_ipc_read(void *opaque, hwaddr off, unsigned size)
{
    Z63Tl4Ipc *t = opaque;

    if (size != 4 || (off & 3) || !z63_dspipc_known(off)) {
        z63_stop_read(t->name, t->base + off, size);
        return 0;
    }
    if (off == Z63_IPCU_CLAIMED) {
        uint32_t v = 0;
        for (unsigned k = 0; k < Z63_IPCU_MBOXES; k++) {
            v |= (*z63_tl4_reg(t, k, Z63_IPCU_SRC) != 0) << k;
        }
        return v;
    }
    return t->regs[off / 4];
}

static void z63_tl4_ipc_write(void *opaque, hwaddr off, uint64_t value,
                              unsigned size)
{
    Z63Tl4Ipc *t = opaque;
    unsigned k, r;

    if (size != 4 || (off & 3) || !z63_dspipc_known(off) ||
        off == Z63_IPCU_CLAIMED || off == Z63_IPCU_STATUS(0) ||
        off == Z63_IPCU_STATUS(1)) {
        z63_stop_write(t->name, t->base + off, size, value);
        return;
    }
    t->regs[off / 4] = value;
    if (off < Z63_IPCU_MBOX(0)) {
        return;
    }
    k = (off - Z63_IPCU_MBOX(0)) / 0x80;
    r = (off - Z63_IPCU_MBOX(0)) % 0x80;
    switch (r) {
    case Z63_IPCU_SEND:
        if (value & 1) {
            uint32_t dest = *z63_tl4_reg(t, k, Z63_IPCU_DEST);
            uint32_t *w = z63_tl4_reg(t, k, Z63_IPCU_DATA);
            uint32_t rep[4] = { w[0], w[1], 0, 0 };
            unsigned rep_n = 3;

            *z63_tl4_reg(t, k, Z63_IPCU_ASTAT) = dest ? dest : 1;
            if (w[0] == 1 && w[1] == 1) {
                bool ok = z63_tl4_aac_open(t, w);
                rep[2] = ok ? 0 : 1;
                rep_n = 3;
            } else if (w[0] == 1 && w[1] == 2) {
                z63_tl4_aac_close(t);
                rep[2] = 0;
                rep_n = 3;
            } else if (w[0] == 1 && w[1] == 3) {
                uint32_t out_len = 0;
                bool ok = z63_tl4_aac_encode(t, &out_len);
                rep[2] = ok ? out_len : 0;
                rep[3] = ok ? 0 : 1;
                rep_n = 4;
            } else if (w[0] == 2 && w[1] == 1) {
                t->audio_mode = w[2];
                t->audio_src_bus = w[3];
                t->audio_dst_bus = w[4];
                rep[2] = 0;
                rep_n = 3;
            } else if (w[0] == 2 && w[1] == 2) {
                rep[2] = 0;
                rep_n = 3;
            } else if (w[0] == 2 && w[1] == 3) {
                bool ok = z63_tl4_audio_pack(t, w[2], w[3]);
                rep[2] = ok ? w[2] : 0;
                rep[3] = ok ? 0 : 1;
                rep_n = 4;
            } else {
                rep[2] = 0;
                rep[3] = 0;
                rep_n = 4;
            }
            z63_tl4_enqueue(t, rep, rep_n);
            z63_tl4_ack_update(t);
            z63_tl4_next(t);
        }
        break;
    case Z63_IPCU_ACLR:
        *z63_tl4_reg(t, k, Z63_IPCU_ASTAT) &= ~(uint32_t)value;
        z63_tl4_ack_update(t);
        break;
    case Z63_IPCU_RACK:
        if (*z63_tl4_reg(t, k, Z63_IPCU_SRC) == Z63_DSPIPC_DSP_BIT &&
            t->regs[Z63_IPCU_STATUS(1) / 4] == Z63_IPCU_MBOX(k)) {
            memset(z63_tl4_reg(t, k, 0), 0, 0x80);
            t->regs[Z63_IPCU_STATUS(1) / 4] = 0;
            qemu_set_irq(t->irq[1], 0);
            z63_tl4_next(t);
        }
        break;
    default:
        break;
    }
}

static const MemoryRegionOps z63_tl4_ipc_ops = {
    .read = z63_tl4_ipc_read,
    .write = z63_tl4_ipc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void z63_tl4_ipc_init(Object *owner, MemoryRegion *sysmem,
                             DeviceState *gic, Z63RegWindow *core,
                             Z63Noc *noc)
{
    Z63Tl4Ipc *t = &z63_tl4_ipc;

    t->core = core;
    t->noc = noc;
    t->base = core->base + Z63_IPCU_OFFSET;
    t->name = "IPCU-0x1B802000";
    t->irq[0] = qdev_get_gpio_in(gic, Z63_GIC_SPI(Z63_SPI_TL4_IPCU_0));
    t->irq[1] = qdev_get_gpio_in(gic, Z63_GIC_SPI(Z63_SPI_TL4_IPCU_1));
    t->boot_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, z63_tl4_boot_cb, t);
    core->write_hook = z63_tl4_core_write;
    core->write_hook_opaque = t;
    memory_region_init_io(&t->mr, owner, &z63_tl4_ipc_ops, t, t->name,
                          Z63_IPCU_SIZE);
    memory_region_add_subregion_overlap(sysmem, t->base, &t->mr, 1);
}

#endif /* HW_ARM_NIKON_Z63_DSPIPC_H */

