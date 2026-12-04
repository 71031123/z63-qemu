/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Z63 HDMI TX plus opt-in synthetic sink (device_model=synthetic).
 * Register/command evidence: docs/hdmi-registers.md in the base tree.
 * S2_D12: EDID/DDC and basic SCDC control only; no video, PHY lock, HDCP,
 * FRL training or audio reception. No successful DDC implies a picture.
 * DECLARED timing: synchronous DDC, zero HPD debounce/delay. No clock lock
 * or scrambler lock is fabricated. Defaults preserve disconnected HPD=0.
 * DECLARED experimental wiring: SPI71 and STAT0 bit0 for HPD changes,
 * enabled ONLY by hdmi-experimental-irq=on. Neither is measured; firmware
 * may read HPD from another driver. This is a draft, not a board fix.
 */
#ifndef HW_ARM_NIKON_Z63_HDMI_H
#define HW_ARM_NIKON_Z63_HDMI_H

#include "qemu/osdep.h"
#include "qom/object.h"
#include "hw/irq.h"
#include "system/memory.h"

/* Defined by the board, below the device models. Forward-declared so this
 * header can be included before NikonZ63State is defined.
 *
 * hw/arm/nikon-z63-display.h declares the same two helpers behind the same
 * guard macro, so the include order does not matter; give the storage
 * header the same guard and GCC's -Wredundant-decls stays quiet there too
 * (clang does not implement that warning). */
#ifndef Z63_STOP_HELPERS_DECLARED
#define Z63_STOP_HELPERS_DECLARED
static void z63_stop_read(const char *block, hwaddr addr, unsigned size);
static void z63_stop_write(const char *block, hwaddr addr, unsigned size,
                           uint64_t value);
#endif

/* ------------------------------------------------------------------ */
/* Layout                                                              */
/* ------------------------------------------------------------------ */

/* Three contiguous 4 KiB pages behind one driver, 0x402B6D14..0x402BB100.
 * 399 registers are named by an immediate; the walking-pointer loops reach
 * 127 more words (the packet-slot bodies and the DDC payload window), for
 * 526 in all. 279 of the 399 belong to accessors that have no caller
 * anywhere in the image -- see docs/hdmi-registers.md section 7. */
#define Z63_HDMI_BASE           0x15496000ULL
#define Z63_HDMI_PAGES          3
#define Z63_HDMI_SIZE           (Z63_HDMI_PAGES * 0x1000)

#define Z63_HDMI_PAGE_CFG       0   /* 0x15496000: 37 regs, not identified */
#define Z63_HDMI_PAGE_TX        1   /* 0x15497000: the transmitter proper   */
#define Z63_HDMI_PAGE_PHY       2   /* 0x15498000: PHY-shaped, all dead code*/

/* ------------------------------------------------------------------ */
/* Page 1 registers this file treats specially                         */
/* ------------------------------------------------------------------ */

/* Read-only packed id: 0x402B6D14 reads one word and splits it into a byte
 * [23:16] and a halfword [15:0] into a struct. Never compared. */
#define Z63_HDMI_ID             0x000

/* 0x402B763C (mask 0xFFFF3CFF), 0x402B8D1C (mask 0xFFFFBFFF) and
 * 0x402BA5C0 (|= 0x2000) all preserve bits [4:0], and three getters read
 * them: 0x402B6F78 (bit 3), 0x402B6F98 (bit 4), 0x402BA5E0 (bits 2,1,0).
 * So [4:0] are hardware status inside an otherwise RW register. Bit 3 is
 * the cable-present input the HDMI service debounces at 0x402C13E4. */
#define Z63_HDMI_STAT_CTRL      0x008
#define Z63_HDMI_STAT_RO_MASK   0x0000001fu
#define Z63_HDMI_STAT_HPD       (1u << 3)

/* Bits [15:8] are write-1-to-clear status. Proven, not inferred:
 * 0x402D0434 calls 0x402B8174, which writes 1s into exactly those eight
 * bits, and then loops up to 501 times at 1 ms reading them back through
 * 0x402BA458 until all eight are 0. The shift tables it uses are rodata
 * 0x4184B460 = {15,14,13,12} and 0x4184B470 = {11,10,9,8}. */
#define Z63_HDMI_IRQ_B          0x010
#define Z63_HDMI_IRQ_B_W1C      0x0000ff00u

/* The pair the ISR path uses. 0x402BA2D8 reads both, scatters ~26 bits into
 * a 104-byte struct and then writes back the values it read -- the
 * read-and-write-back-to-clear idiom, so a written 1 clears. 0x15497098 and
 * 0x1549709C are their enable masks (0x402B6D78 writes bit collections at
 * exactly the positions 0x402BA2D8 reads). */
#define Z63_HDMI_IRQ_A_STAT0    0x090
#define Z63_HDMI_IRQ_A_STAT1    0x094
#define Z63_HDMI_IRQ_A_EN0      0x098
#define Z63_HDMI_IRQ_A_EN1      0x09c

/* 0x402BA2D8 puts (STAT1 >> 6) & 1 at struct+96 and (STAT1 >> 5) & 1 at
 * struct+100, and 0x402C34D4 sets the DDC completion event flag when either
 * is 1. So bits 6 and 5 are the DDC "finished" pair. WHICH ONE IS "done"
 * AND WHICH IS "error" IS NOT ESTABLISHED; this model sets bit 6. */
#define Z63_HDMI_IRQ_A1_DDC_DONE  (1u << 6)

/* Read-only status read by accessors that have no caller in this build.
 * 0x400..0x410: 0x402B7598 pulls a 14-bit and a 13-bit field out of 0x400,
 * a 9-bit and a 16-bit out of 0x404, a 14-bit and a 13-bit out of 0x408,
 * an 11-bit and a byte out of 0x40C and three bits out of 0x410. Two 14/13
 * pairs look like live H/V position; nothing in the image confirms that.
 * 0x4A0/0x4A4: 0x402BAB5C assembles one 56-bit value. Not identified. */
#define Z63_HDMI_VSTAT0         0x400
#define Z63_HDMI_VSTAT4         0x410
#define Z63_HDMI_RO_A0          0x4a0
#define Z63_HDMI_RO_A4          0x4a4

/* Interrupt enable (every bit has a matching set and clear accessor:
 * 0x402B7A74.. and 0x402B7CD4.. for 0x600 bits 17-21 and 24-31,
 * 0x402B7B54.. and 0x402B7DB4.. for 0x610 bits [3:0]) and interrupt status
 * (set-only accessors 0x402B7F34.. for 0x604 bits [7:0] and 0x402B8074..
 * for 0x610 bits [11:8], read back by 0x402BA458).
 *
 * DECLARED, with the reasoning in docs/hdmi-registers.md section 4.2: the
 * status bits are modelled as "a written 1 does not stick". Whether they
 * are write-1-to-clear status or self-clearing one-shot packet-send
 * requests COULD NOT BE DECIDED -- two of them are set right after a packet
 * slot is filled (0x402CFE00 -> 0x402CFE08, 0x402CFE98 -> 0x402CFEA0) --
 * but both readings require exactly this behaviour, so one rule covers
 * them. If they are send requests, clearing immediately means the model
 * reports the packet sent at once, which is the only choice that cannot
 * stall. */
#define Z63_HDMI_IRQ_C_EN       0x600
#define Z63_HDMI_IRQ_C_STAT     0x604
#define Z63_HDMI_IRQ_C_STAT_W1C 0x000000ffu
#define Z63_HDMI_IRQ_C_EXT      0x610
#define Z63_HDMI_IRQ_C_EXT_W1C  0x00000f00u

/* ------------------------------------------------------------------ */
/* The DDC / E-DDC master                                              */
/*                                                                     */
/* 0x402B7034 writes                                                   */
/*     CMD = (cmd << 24) | ((len - 1) << 16) | addr16                  */
/* from an {u32 cmd; u16 addr16; u16 len} descriptor, preceded by a     */
/* discarded LDR WZR -- a pure write. addr16 is slave | (offset << 8)   */
/* for commands 0x40/0x44 and segment | (offset << 8) for 0x48.         */
/* ------------------------------------------------------------------ */

#define Z63_HDMI_DDC_CMD        0xa80
#define Z63_HDMI_DDC_STAT       0xa84
#define Z63_HDMI_DDC_ERRCLR     0xa88   /* 0x402B7490 writes 0xF9 to [7:0] */
#define Z63_HDMI_DDC_CFG        0xa9c   /* 0x402B6FE4; constant {0,1} at
                                         * rodata 0x4184D320, so always
                                         * bit 2 = 0, bits [1:0] = 1 */
#define Z63_HDMI_DDC_DATA       0xc00   /* 256 bytes, 0xc00..0xcfc */
#define Z63_HDMI_DDC_DATA_LEN   0x100

/* The go bit. 0x402B7010 is LDR W8,[CMD]; LSR #24; CMP #0; CSET -- "idle
 * iff bits [31:24] are zero" -- so the command byte self-clears. */
#define Z63_HDMI_DDC_CMD_SHIFT  24

/* The five command values the firmware issues, from the switch at
 * 0x402C3740..0x402C3798 that builds the descriptor. */
#define Z63_HDMI_DDC_CMD_READ   0x40  /* 0x402C3744: slave + offset read   */
#define Z63_HDMI_DDC_CMD_WRITE  0x44  /* 0x402C3770: slave + offset write  */
#define Z63_HDMI_DDC_CMD_SEGRD  0x48  /* 0x402C377C: E-DDC segmented read  */
#define Z63_HDMI_DDC_CMD_RECOV1 0x49  /* 0x402C378C: issued after result
                                       * 0x40 (0x402C3800)                 */
#define Z63_HDMI_DDC_CMD_RECOV2 0x4a  /* 0x402C3794: issued after result
                                       * 0x20, with 0xF9 first (0x402C3818)*/

/* STATUS: [7:0] is the transfer state and the client's only test on it is
 * "== 1 means busy" (0x402C38A0, 0x402C38CC). [15:8] is the result code and
 * the client recognises 0 (0x402C37D8), 0x20 (0x402C37D0) and 0x40
 * (0x402C37C8). */
#define Z63_HDMI_DDC_STATE_BUSY 0x01

/* DECLARED 0x40: recognized failure, physical NACK/error mapping unmeasured. */
#define Z63_HDMI_DDC_RESULT_NO_SINK 0x40

/* ------------------------------------------------------------------ */
/* Page 2 read-only registers                                          */
/*                                                                     */
/* 0x15498014 (0x402BADF0), 0x15498020 (0x402BAF28) and 0x15498024        */
/* (0x402BAF5C) are read and never written. All three readers, and every   */
/* other accessor on this page, have no caller in the image, so nothing in  */
/* this firmware can observe the answer. */
#define Z63_HDMI_PHY_RO_14      0x014
#define Z63_HDMI_PHY_RO_20      0x020
#define Z63_HDMI_PHY_RO_24      0x024

/* ------------------------------------------------------------------ */
/* State                                                               */
/* ------------------------------------------------------------------ */

typedef struct Z63Hdmi {
    MemoryRegion mr;

    /* One flat file for the three pages, indexed by (addr / 4). The DDC
     * payload window lives in it at page 1 + 0xc00. */
    uint32_t regs[Z63_HDMI_SIZE / 4];

    bool hpd;
    bool connected;           /* QOM configuration, preserved over reset */
    bool edid_extension;      /* false = 128 bytes, true = 256 */
    bool initialized;
    qemu_irq irq;            /* NULL unless explicit experimental opt-in */
    uint8_t edid[256];
    unsigned edid_len;
    uint8_t scdc[256];
    bool trace;               /* Z63_HDMI_TRACE=1 logs HPD/DDC/SCDC events */
    uint64_t mmio_reads, mmio_writes;
    uint64_t hpd_reads, hpd_edges;
    uint64_t ddc_cmds, ddc_ok, ddc_fail;
    uint64_t edid_reads, scdc_reads, scdc_writes;
    uint64_t irq_asserts;
} Z63Hdmi;

/* ------------------------------------------------------------------ */
/* Offset whitelist                                                    */
/*                                                                     */
/* Generated from the census in docs/hdmi-registers.md section 2 and     */
/* complete for this firmware: the driver builds every address with a     */
/* MOVZ/MOVK pair and never computes a runtime offset into these pages,   */
/* unlike the display complex next door, where 0x402B64BC does. An offset */
/* absent here is one no instruction in the image names, so a stop on it  */
/* is a real lead.                                                        */
/*                                                                     */
/* The slot ranges below cover whole 32-byte packet slots, not just the   */
/* words named by an immediate: the bodies are filled by walking-pointer  */
/* loops (0x402B8628 in 0x402B8578, 0x402B8E0C in 0x402B8D94, and friends) that an         */
/* immediate search cannot see.                                           */
/* ------------------------------------------------------------------ */

#define Z63_HDMI_R(o, lo, hi)   ((o) >= (lo) && (o) <= (hi))

static bool z63_hdmi_cfg_known(hwaddr off)      /* 0x15496000, 37 words */
{
    return off == 0x070 || Z63_HDMI_R(off, 0x08c, 0x094) || off == 0x0b0 ||
           off == 0x140 || off == 0x150 || off == 0x220 || off == 0x244 ||
           off == 0x250 || Z63_HDMI_R(off, 0x264, 0x268) ||
           Z63_HDMI_R(off, 0x27c, 0x280) || Z63_HDMI_R(off, 0x294, 0x298) ||
           Z63_HDMI_R(off, 0x2ac, 0x2fc);
}

static bool z63_hdmi_tx_known(hwaddr off)       /* 0x15497000, 470 words */
{
    return
        /* id, control, interrupt group A and B */
        Z63_HDMI_R(off, 0x000, 0x010) || off == 0x018 || off == 0x020 ||
        Z63_HDMI_R(off, 0x050, 0x05c) || Z63_HDMI_R(off, 0x090, 0x09c) ||
        off == 0x0d0 ||
        /* unreachable bulk tables (0x402B92DC, 0x402B935C, 0x402B970C,
         * 0x402B93EC, 0x402B97BC) */
        Z63_HDMI_R(off, 0x120, 0x130) || Z63_HDMI_R(off, 0x140, 0x148) ||
        Z63_HDMI_R(off, 0x150, 0x1d8) || Z63_HDMI_R(off, 0x220, 0x2fc) ||
        Z63_HDMI_R(off, 0x320, 0x3fc) ||
        /* video status (read-only) and the video/audio front end */
        Z63_HDMI_R(off, 0x400, 0x410) || Z63_HDMI_R(off, 0x420, 0x42c) ||
        Z63_HDMI_R(off, 0x43c, 0x454) || off == 0x460 ||
        Z63_HDMI_R(off, 0x4a0, 0x4b4) ||
        /* interrupt group C */
        Z63_HDMI_R(off, 0x600, 0x604) || Z63_HDMI_R(off, 0x610, 0x614) ||
        /* packet slots 0x620/640/660/680/6a0 */
        Z63_HDMI_R(off, 0x620, 0x6bf) ||
        /* packet slots 0x720/740/760/780/7a0/7c0 */
        Z63_HDMI_R(off, 0x720, 0x7df) ||
        Z63_HDMI_R(off, 0x810, 0x814) || off == 0x81c ||
        /* packet slots 0x820/840/860/880/8a0 */
        Z63_HDMI_R(off, 0x820, 0x8bf) ||
        /* packet slots 0x8e0 and 0x920 */
        Z63_HDMI_R(off, 0x8e0, 0x8ff) || Z63_HDMI_R(off, 0x920, 0x93f) ||
        off == 0x948 ||
        /* DDC master */
        Z63_HDMI_R(off, 0xa80, 0xa88) || off == 0xa9c ||
        /* 0x402B97BC's third table, the 0x402B9C80/0x402B9D0C block and
         * 0x402BA184's three words */
        Z63_HDMI_R(off, 0xb20, 0xbfc) ||
        /* DDC payload window */
        Z63_HDMI_R(off, 0xc00, 0xcfc);
}

static bool z63_hdmi_phy_known(hwaddr off)      /* 0x15498000, 19 words */
{
    return Z63_HDMI_R(off, 0x000, 0x014) || Z63_HDMI_R(off, 0x020, 0x04c) ||
           off == 0x058;
}

/* Registers the firmware only ever reads. A write to one of these means a
 * firmware path this pass never saw, or a wrong model; both are worth a
 * stop. 0x15497A84 is read-only too but is computed, not stored, so it is
 * handled in the write path by name. */
static bool z63_hdmi_tx_read_only(hwaddr off)
{
    return off == Z63_HDMI_ID ||
           Z63_HDMI_R(off, Z63_HDMI_VSTAT0, Z63_HDMI_VSTAT4) ||
           Z63_HDMI_R(off, Z63_HDMI_RO_A0, Z63_HDMI_RO_A4) ||
           off == Z63_HDMI_DDC_STAT;
}

static bool z63_hdmi_phy_read_only(hwaddr off)
{
    return off == Z63_HDMI_PHY_RO_14 || off == Z63_HDMI_PHY_RO_20 ||
           off == Z63_HDMI_PHY_RO_24;
}

/* ------------------------------------------------------------------ */
/* The DDC engine                                                      */
/* ------------------------------------------------------------------ */

/* DECLARED HPD event assignment. Do not treat it as a measured TX bit. */
#define Z63_HDMI_IRQ_A0_HPD (1u << 0)

static void z63_hdmi_update_irq(Z63Hdmi *h)
{
    uint32_t *tx = &h->regs[0x1000 / 4];
    bool pending = (tx[Z63_HDMI_IRQ_A_STAT0 / 4] &
                    tx[Z63_HDMI_IRQ_A_EN0 / 4]) ||
                   (tx[Z63_HDMI_IRQ_A_STAT1 / 4] &
                    tx[Z63_HDMI_IRQ_A_EN1 / 4]);

    /* Level remains asserted until W1C or masking, never a blind pulse. */
    if (pending) {
        h->irq_asserts++;
    }
    if (h->irq) {
        qemu_set_irq(h->irq, pending);
    }
}

static void z63_hdmi_edid_checksum(uint8_t *block)
{
    uint8_t sum = 0;
    unsigned i;

    for (i = 0; i < 127; i++) {
        sum += block[i];
    }
    block[127] = -sum;
}

static void z63_hdmi_build_edid(Z63Hdmi *h)
{
    /* DECLARED virtual display, EDID 1.4, RGB digital, 1920x1080p60.
     * DTD uses CTA 148.5MHz, 2200x1125, positive sync. These are sink
     * capabilities, not measured Nikon transmitter timings. */
    static const uint8_t dtd[18] = {
        0x02, 0x3a, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40,
        0x58, 0x2c, 0x45, 0x00, 0xfd, 0x1e, 0x11, 0x00, 0x00, 0x1e,
    };
    static const uint8_t header[8] = {0, 255, 255, 255, 255, 255, 255, 0};
    static const uint8_t cta[] = {
        0x02, 0x03, 0x1a, 0x00,
        0x41, 0x90,                   /* video block: native VIC16 */
        0x67, 0x03, 0x0c, 0x00, 0x10, 0x00, 0x00, 0x1e,
        0x67, 0xd8, 0x5d, 0xc4, 0x01, 0x1e, 0x80, 0x00,
        /* HDMI VSDB: PA 1.0.0.0, 150MHz; HF VSDB: SCDC present,
         * no RR, no low-rate scrambling, no FRL or deep colour. */
        0, 0, 0, 0,
    };
    uint8_t *e = h->edid;
    unsigned i;

    memset(e, 0, sizeof(h->edid));
    memcpy(e, header, sizeof(header));
    e[8] = 0x4a; e[9] = 0x29;     /* manufacturer RQI (virtual) */
    e[10] = 0x63; e[11] = 0x0d;
    e[16] = 1; e[17] = 36;        /* DECLARED week 1 / 2026 */
    e[18] = 1; e[19] = 4;
    e[20] = 0x82;                 /* undefined depth, HDMI-a */
    e[21] = 51; e[22] = 29; e[23] = 120; e[24] = 0x06;
    /* sRGB chromaticities, 10-bit values packed per EDID 1.4. */
    e[25] = 0xee; e[26] = 0x91;
    e[27] = 0xa3; e[28] = 0x54; e[29] = 0x4c; e[30] = 0x99;
    e[31] = 0x26; e[32] = 0x0f; e[33] = 0x50; e[34] = 0x54;
    for (i = 38; i < 54; i += 2) {
        e[i] = e[i + 1] = 1;     /* unused standard timings */
    }
    memcpy(e + 54, dtd, sizeof(dtd));
    e[75] = 0xfc; memcpy(e + 77, "Z63 SYNTH\n   ", 13);
    e[93] = 0xfd; e[95] = 50; e[96] = 75;
    e[97] = 30; e[98] = 85; e[99] = 17;
    e[100] = 0; e[101] = 0x0a;
    memset(e + 102, 0x20, 6);
    e[111] = 0x10;               /* unused descriptor */
    e[126] = h->edid_extension ? 1 : 0;
    h->edid_len = h->edid_extension ? 256 : 128;
    z63_hdmi_edid_checksum(e);
    if (h->edid_extension) {
        memcpy(e + 128, cta, sizeof(cta));
        z63_hdmi_edid_checksum(e + 128);
    }
}

static void z63_hdmi_sink_reset(Z63Hdmi *h)
{
    memset(h->scdc, 0, sizeof(h->scdc));
    h->scdc[0x01] = 1;          /* supported SCDC version */
    /* Status, lock and CED validity bits stay clear: no TMDS receiver. */
}

static void z63_hdmi_set_connected(Z63Hdmi *h, bool connected)
{
    uint32_t *tx = &h->regs[0x1000 / 4];

    h->connected = connected;
    if (!h->initialized || h->hpd == connected) {
        return;
    }
    h->hpd = connected;
    h->hpd_edges++;
    z63_hdmi_sink_reset(h);    /* unplug/replug starts a new sink session */
    tx[Z63_HDMI_IRQ_A_STAT0 / 4] |= Z63_HDMI_IRQ_A0_HPD;
    if (h->trace) {
        error_report("Z63_HDMI: HPD %s (edges=%" PRIu64 " edid_len=%u)",
                     connected ? "PLUG" : "UNPLUG", h->hpd_edges, h->edid_len);
    }
    z63_hdmi_update_irq(h);
}

static bool z63_hdmi_scdc_readable(unsigned off)
{
    return off == 0x01 || off == 0x02 || off == 0x10 || off == 0x11 ||
           off == 0x20 || off == 0x21 || off == 0x30 || off == 0x31 ||
           (off >= 0x40 && off <= 0x42) ||
           (off >= 0x50 && off <= 0x5a);
}

static bool z63_hdmi_scdc_writable(unsigned off, uint8_t v)
{
    switch (off) {
    case 0x02: return v <= 1;           /* source version */
    case 0x10: return !(v & ~0x03);     /* W1C status/CED update only */
    case 0x20: return !(v & ~0x03);     /* TMDS config, no lock implied */
    case 0x30: return v == 0;           /* read requests not supported */
    case 0x31: return v == 0;           /* no FRL advertised */
    default: return false;
    }
}

/* Real bytes over the existing TX DDC master, not a fake I2C success.
 * Addresses in the TX descriptor are 8-bit wire addresses (A0/A8), not
 * QEMU I2C bus 7-bit addresses (50/54). SEGRD low byte is a segment.
 * DECLARED: immediate completion, fail 0x40 for NACK/bounds/unsupported,
 * bit6 completion for either result; measured done/error split unknown.
 */
static void z63_hdmi_ddc_start(Z63Hdmi *h, uint32_t word)
{
    uint32_t *tx = &h->regs[0x1000 / 4];
    uint8_t payload[256] = {0};
    unsigned cmd = word >> 24, off = (word >> 8) & 255;
    unsigned len = ((word >> 16) & 255) + 1, slave = word & 255;
    unsigned i, index;
    bool ok = false, read = cmd == Z63_HDMI_DDC_CMD_READ ||
                            cmd == Z63_HDMI_DDC_CMD_SEGRD;

    /* Explicit LE packing: do not depend on host byte order. */
    for (i = 0; i < len; i++) {
        payload[i] = tx[(Z63_HDMI_DDC_DATA + (i & ~3u)) / 4] >>
                     ((i & 3) * 8);
    }
    switch (cmd) {
    case Z63_HDMI_DDC_CMD_READ:
    case Z63_HDMI_DDC_CMD_SEGRD:
        memset(payload, 0, sizeof(payload));
        if (!h->hpd) {
            break;
        }
        if (cmd == Z63_HDMI_DDC_CMD_SEGRD || slave == 0xa0) {
            index = cmd == Z63_HDMI_DDC_CMD_SEGRD ? slave * 256 + off : off;
            if (index + len <= h->edid_len) {
                memcpy(payload, h->edid + index, len);
                ok = true;
            }
        } else if (slave == 0xa8 && h->edid_extension && off + len <= 256) {
            ok = true;
            for (i = 0; i < len; i++) {
                if (!z63_hdmi_scdc_readable(off + i)) {
                    ok = false;
                    break;
                }
                payload[i] = h->scdc[off + i];
            }
        }
        break;
    case Z63_HDMI_DDC_CMD_WRITE:
        if (h->hpd && h->edid_extension && slave == 0xa8 &&
            off + len <= 256) {
            /* Validate whole transfer first: rejected writes are atomic. */
            ok = true;
            for (i = 0; i < len; i++) {
                if (!z63_hdmi_scdc_writable(off + i, payload[i])) {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                for (i = 0; i < len; i++) {
                    if (off + i == 0x10) {
                        h->scdc[0x10] &= ~payload[i];
                    } else {
                        h->scdc[off + i] = payload[i];
                    }
                }
            }
        }
        break;
    case Z63_HDMI_DDC_CMD_RECOV1:
    case Z63_HDMI_DDC_CMD_RECOV2:
        /* DECLARED: controller bus recovery has no slave side effects. */
        ok = h->hpd;
        break;
    default:
        z63_stop_write("HDMI-DDC-CMD", Z63_HDMI_BASE + 0x1000 +
                       Z63_HDMI_DDC_CMD, 4, word);
        return;
    }
    if (read) {
        if (!ok) {
            memset(payload, 0, sizeof(payload));
        }
        for (i = 0; i < 256; i += 4) {
            tx[(Z63_HDMI_DDC_DATA + i) / 4] =
                (uint32_t)payload[i] | ((uint32_t)payload[i + 1] << 8) |
                ((uint32_t)payload[i + 2] << 16) |
                ((uint32_t)payload[i + 3] << 24);
        }
    }
    h->ddc_cmds++;
    if (ok) {
        h->ddc_ok++;
        if (cmd == Z63_HDMI_DDC_CMD_SEGRD ||
            (cmd == Z63_HDMI_DDC_CMD_READ && slave == 0xa0)) {
            h->edid_reads++;
        } else if (cmd == Z63_HDMI_DDC_CMD_READ && slave == 0xa8) {
            h->scdc_reads++;
        } else if (cmd == Z63_HDMI_DDC_CMD_WRITE && slave == 0xa8) {
            h->scdc_writes++;
        }
    } else {
        h->ddc_fail++;
    }
    if (h->trace) {
        error_report("Z63_HDMI: DDC cmd=0x%02x slave=0x%02x off=0x%02x len=%u -> %s",
                     cmd, slave, off, len, ok ? "OK" : "NO_SINK/ERR");
    }
    tx[Z63_HDMI_DDC_CMD / 4] = word & 0x00ffffff;
    tx[Z63_HDMI_DDC_STAT / 4] = ok ? 0 : Z63_HDMI_DDC_RESULT_NO_SINK << 8;
    tx[Z63_HDMI_IRQ_A_STAT1 / 4] |= Z63_HDMI_IRQ_A1_DDC_DONE;
    z63_hdmi_update_irq(h);
}

/* ------------------------------------------------------------------ */
/* Page 1                                                              */
/* ------------------------------------------------------------------ */

static uint64_t z63_hdmi_tx_read(Z63Hdmi *h, hwaddr off, unsigned size)
{
    uint32_t *tx = &h->regs[(Z63_HDMI_PAGE_TX * 0x1000) / 4];

    if (!z63_hdmi_tx_known(off)) {
        z63_stop_read("HDMI-TX",
                      Z63_HDMI_BASE + Z63_HDMI_PAGE_TX * 0x1000 + off, size);
        return 0;
    }

    switch (off) {
    case Z63_HDMI_STAT_CTRL:
        /* Bits [4:0] are hardware status and are not stored; bit 3 is
         * cable presence. The rest reads back what the driver wrote. */
        h->hpd_reads++;
        return (tx[off / 4] & ~(uint32_t)Z63_HDMI_STAT_RO_MASK) |
               (h->hpd ? Z63_HDMI_STAT_HPD : 0);

    /* Six read-only registers whose contents are UNMEASURED. Each is read
     * by exactly one accessor and every one of those accessors has no
     * caller in the image, so nothing in this firmware can observe the
     * answer; 0 is a labelled stand-in, like the board's soc-revision, not
     * a measured value. Reader for each is in docs/hdmi-registers.md 5.5:
     * 0x000 -> 0x402B6D14 (packed id), 0x400..0x410 -> 0x402B7598,
     * 0x4A0/0x4A4 -> 0x402BAB5C (one 56-bit value). */
    case Z63_HDMI_ID:
    case Z63_HDMI_VSTAT0:
    case Z63_HDMI_VSTAT0 + 4:
    case Z63_HDMI_VSTAT0 + 8:
    case Z63_HDMI_VSTAT0 + 12:
    case Z63_HDMI_VSTAT4:
    case Z63_HDMI_RO_A0:
    case Z63_HDMI_RO_A4:
        return 0;

    default:
        /* Everything else reads back the last write. For the ~380
         * registers the driver touches with a read-modify-write that is
         * the only answer consistent with the instruction stream. A word
         * never written reads 0, which is NOT a measured reset value --
         * no reset value in this block was measured. */
        return tx[off / 4];
    }
}

static void z63_hdmi_tx_write(Z63Hdmi *h, hwaddr off, uint64_t value,
                              unsigned size)
{
    uint32_t *tx = &h->regs[(Z63_HDMI_PAGE_TX * 0x1000) / 4];
    hwaddr abs = Z63_HDMI_BASE + Z63_HDMI_PAGE_TX * 0x1000 + off;
    uint32_t v = (uint32_t)value;
    uint32_t w1c;

    if (!z63_hdmi_tx_known(off)) {
        z63_stop_write("HDMI-TX", abs, size, value);
        return;
    }
    if (z63_hdmi_tx_read_only(off)) {
        z63_stop_write("HDMI-TX-RO", abs, size, value);
        return;
    }

    switch (off) {
    case Z63_HDMI_DDC_CMD:
        if (v >> Z63_HDMI_DDC_CMD_SHIFT) {
            z63_hdmi_ddc_start(h, v);
        } else {
            /* The firmware never writes a zero command byte; store it so a
             * readback is still truthful rather than stopping on a write
             * that asks the hardware to do nothing. */
            tx[off / 4] = v;
        }
        return;

    case Z63_HDMI_STAT_CTRL:
        /* Drop the hardware status bits. Every writer preserves them
         * (0x402B763C writes with mask 0xFFFF3CFF, 0x402B8D1C with
         * 0xFFFFBFFF, 0x402BA5C0 does |= 0x2000), so a read-modify-write would otherwise
         * store back whatever the read returned. */
        tx[off / 4] = v & ~(uint32_t)Z63_HDMI_STAT_RO_MASK;
        return;

    case Z63_HDMI_IRQ_A_EN0:
    case Z63_HDMI_IRQ_A_EN1:
        tx[off / 4] = v;
        z63_hdmi_update_irq(h);
        return;

    case Z63_HDMI_IRQ_B:
        w1c = Z63_HDMI_IRQ_B_W1C;
        break;
    case Z63_HDMI_IRQ_C_STAT:
        w1c = Z63_HDMI_IRQ_C_STAT_W1C;
        break;
    case Z63_HDMI_IRQ_C_EXT:
        w1c = Z63_HDMI_IRQ_C_EXT_W1C;
        break;
    case Z63_HDMI_IRQ_A_STAT0:
    case Z63_HDMI_IRQ_A_STAT1:
        w1c = 0xffffffffu;
        break;

    default:
        tx[off / 4] = v;
        return;
    }

    /* Write-1-to-clear over w1c, plain store elsewhere in the word. The
     * driver always arrives here through a read-modify-write, so the
     * non-w1c bits of `v` are the ones it just read back. */
    tx[off / 4] = (v & ~w1c) | (tx[off / 4] & w1c & ~v);
    z63_hdmi_update_irq(h);
}

/* ------------------------------------------------------------------ */
/* Pages 0 and 2                                                       */
/* ------------------------------------------------------------------ */

static uint64_t z63_hdmi_page_read(Z63Hdmi *h, unsigned page, hwaddr off,
                                   unsigned size)
{
    const char *name = page == Z63_HDMI_PAGE_CFG ? "HDMI-CFG" : "HDMI-PHY";
    bool known = page == Z63_HDMI_PAGE_CFG ? z63_hdmi_cfg_known(off)
                                           : z63_hdmi_phy_known(off);

    if (!known) {
        z63_stop_read(name, Z63_HDMI_BASE + page * 0x1000 + off, size);
        return 0;
    }
    if (page == Z63_HDMI_PAGE_PHY && z63_hdmi_phy_read_only(off)) {
        /* UNMEASURED, labelled stand-in, exactly as in z63_hdmi_tx_read():
         * read by 0x402BADF0 / 0x402BAF28 / 0x402BAF5C, none of which has a
         * caller anywhere in the image. */
        return 0;
    }
    return h->regs[(page * 0x1000 + off) / 4];
}

static void z63_hdmi_page_write(Z63Hdmi *h, unsigned page, hwaddr off,
                                uint64_t value, unsigned size)
{
    const char *name = page == Z63_HDMI_PAGE_CFG ? "HDMI-CFG" : "HDMI-PHY";
    hwaddr abs = Z63_HDMI_BASE + page * 0x1000 + off;
    bool known = page == Z63_HDMI_PAGE_CFG ? z63_hdmi_cfg_known(off)
                                           : z63_hdmi_phy_known(off);

    if (!known) {
        z63_stop_write(name, abs, size, value);
        return;
    }
    if (page == Z63_HDMI_PAGE_PHY && z63_hdmi_phy_read_only(off)) {
        z63_stop_write("HDMI-PHY-RO", abs, size, value);
        return;
    }
    h->regs[(page * 0x1000 + off) / 4] = (uint32_t)value;
}

/* ------------------------------------------------------------------ */
/* MemoryRegionOps                                                     */
/* ------------------------------------------------------------------ */

static uint64_t z63_hdmi_read(void *opaque, hwaddr addr, unsigned size)
{
    Z63Hdmi *h = opaque;
    unsigned page;
    hwaddr off;

    if (size != 4 || (addr & 3) || addr >= Z63_HDMI_SIZE) {
        z63_stop_read("HDMI", Z63_HDMI_BASE + addr, size);
        return 0;
    }
    h->mmio_reads++;
    page = addr >> 12;
    off = addr & 0xfff;

    if (page == Z63_HDMI_PAGE_TX) {
        return z63_hdmi_tx_read(h, off, size);
    }
    return z63_hdmi_page_read(h, page, off, size);
}

static void z63_hdmi_write(void *opaque, hwaddr addr, uint64_t value,
                           unsigned size)
{
    Z63Hdmi *h = opaque;
    unsigned page;
    hwaddr off;

    if (size != 4 || (addr & 3) || addr >= Z63_HDMI_SIZE) {
        z63_stop_write("HDMI", Z63_HDMI_BASE + addr, size, value);
        return;
    }
    h->mmio_writes++;
    page = addr >> 12;
    off = addr & 0xfff;

    if (page == Z63_HDMI_PAGE_TX) {
        z63_hdmi_tx_write(h, off, value, size);
        return;
    }
    z63_hdmi_page_write(h, page, off, value, size);
}

static const MemoryRegionOps z63_hdmi_ops = {
    .read = z63_hdmi_read,
    .write = z63_hdmi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    /* Every MMIO instruction in the driver is LDR Wn / STR Wn; the byte
     * addresses Hex-Rays prints (MEMORY[0x15497A85], MEMORY[0x1549701F],
     * MEMORY[0x15497095], MEMORY[0x15497812], MEMORY[0x15497402]) are
     * sub-fields of a single 32-bit load -- 0x402B7458 is the clear case,
     * LDR W8,[X8]; UBFX W0,W8,#8,#8. So a narrower access is a surprise,
     * and surprises should stop. */
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/* ------------------------------------------------------------------ */
/* Reset and wiring                                                    */
/* ------------------------------------------------------------------ */

/* Reset preserves configuration and rebuilds read-only sink capability.
 * DECLARED: no reset-induced HPD edge, synchronous ready, IRQ deasserted. */
static void z63_hdmi_reset(Z63Hdmi *h)
{
    memset(h->regs, 0, sizeof(h->regs));
    h->mmio_reads = h->mmio_writes = 0;
    h->hpd_reads = h->hpd_edges = 0;
    h->ddc_cmds = h->ddc_ok = h->ddc_fail = 0;
    h->edid_reads = h->scdc_reads = h->scdc_writes = 0;
    h->irq_asserts = 0;
    z63_hdmi_build_edid(h);
    z63_hdmi_sink_reset(h);
    h->hpd = h->connected;
    z63_hdmi_update_irq(h);
}

static void z63_hdmi_init(Object *owner, MemoryRegion *sysmem, Z63Hdmi *h)
{
    h->trace = getenv("Z63_HDMI_TRACE") != NULL;
    z63_hdmi_reset(h);
    h->initialized = true;

    /* One region over all three pages, so that an address in a page's
     * unenumerated space still reaches this model and stops with the block
     * name rather than landing in the board's unassigned pool. */
    memory_region_init_io(&h->mr, owner, &z63_hdmi_ops, h,
                          "z63-hdmi", Z63_HDMI_SIZE);
    memory_region_add_subregion(sysmem, Z63_HDMI_BASE, &h->mr);
}

#endif /* HW_ARM_NIKON_Z63_HDMI_H */
