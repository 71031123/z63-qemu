/*
 * Nikon Z 6III -- a synthetic lens on the Z mount's data contacts.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The body MCU only powers the lens and reports whether one is on the
 * mount (docs/mcu-ex/lens.md, sections 1-8). The EXPEED talks to it itself,
 * and until something answers there the connect sequence stops at its first
 * exchange and starts over, power off and on, for as long as the camera
 * runs. This file is NOT a lens. It is a peer that implements the link
 * exactly as this image's lens transport expects it, logs every frame, and
 * answers with the replies listed below -- each one a declared, synthetic
 * input, not data read from any lens.
 *
 * The link, from the transport (task 0x4117a310, opened by 0x4117ad38;
 * docs/mcu-ex/lens.md section 10 and docs/mcu-ex/eg/eg-lens.md):
 *
 *   serial instance 3, 8 MHz (config 0xa02aff508: +24 = 8000000 Hz),
 *            16-bit words, full duplex: the body shifts a word out while
 *            the lens shifts one in.
 *   pin 41   GPIO port 3 bit 10, EXT_INT_10 (line record {bank 1, bit 1,
 *            INTID 65}), installed mode 0 with config word 0: the falling
 *            edge (nikon-z63-extint.h). ISR 0x4117b338. The lens's
 *            "ready", active low: the transport starts a transfer only
 *            while it reads 0 (sub_40C15BFC == 0, 0x4117a3b4), and each
 *            phase of a transfer moves on at its next falling edge.
 *   pin 58   GPIO port 4 bit 11, the body's request. The wake handshake
 *            0x4117b210(1) sets it in the bank sub_40C15C7C writes (bank 2,
 *            0x0d151210) and then waits up to 200 ticks for the pin-41
 *            interrupt; 0x4117b210(0) clears it again.
 *
 *   one transfer (0x4117a310; ISR 0x4117b338 cases 3/4 and 5/6/7)
 *     1  the body checks pin 41 is low, builds the 8-byte header
 *        (0x4117b950): 0x55, link sequence, class (1/2), command low,
 *        command high, u16 payload length in words, checksum
 *        (-(sum of bytes 0..6)), and sends it: 4 words, transfer type 3.
 *     2  the lens drops pin 41 again (falling edge, ISR state 3): the body
 *        starts the data phase, length/2 words, transfer type 4 (DMA):
 *        out goes 0x55, its payload, a checksum byte that makes the block
 *        sum to 0; in comes the lens's block of the same length, checked
 *        by sub_4117BFE8 for the same two rules (0x55 first, sum 0).
 *     3  the lens drops pin 41 once more (ISR state 4 -> 8): done.
 *   Commands whose record has +16 = 1 (0x27e, 0x37e, 0x67e, most of the
 *   0x70 group) take two data phases instead (ISR states 5 -> 6 -> 7):
 *   first the body's block (length from the header; what comes back goes
 *   to 0xa04ce3800 and is not checked), then the lens's (the record's RX
 *   length; the body sends a 0x55 filler block, 0xa04ce5780, and checks
 *   what comes back), a pin-41 edge before each and after the last.
 *
 * The header goes out in PIO (transfer type 3), every data phase by DMA
 * (type 4), which is how this peer tells them apart; a data phase's length
 * is the DMA transfer's own. Every data phase is answered with a complete
 * block (0x55, payload, checksum): in a two-phase command the first one is
 * ignored by the body and the second is the reply.
 *
 * So this peer: holds pin 41 high (not ready) while the lens is off, not
 * on the mount, or asleep; on the request's rising edge it raises pin 41
 * if needed and drops it Z63_LENS_WAKE_NS later (awake); for each transfer
 * it clocks the four header words, raises pin 41 and drops it
 * Z63_LENS_PREP_NS later; clocks the data words, answering with its reply
 * block; and pulses pin 41 again. The header words it answers with are 0
 * (nothing reads them). The byte order inside a word is taken from the
 * header's first word, whose first byte is 0x55.
 *
 * Power and presence come from the real MCU when there is one: the lens is
 * on the mount while the MCU's lens-detect input PG0 reads low
 * (lenshw_detect_read 0x08035600), and powered while either power path is
 * on (PB0 = path A, PA9 = path B: lenshw_set_a/_b 0x08035850/0x0803586C).
 * Without the real MCU the lens is always there and powered.
 *
 * With the replies below the EXPEED takes it for a Z lens: the connect
 * sequence runs 0x1F, 0x10, 0x11, 0x74, the 0x70 group (0x4070, 0x4170,
 * 0x2870), 0x78, 0x75, 0x17E, 0x16, 0x7E, 0x13, 0x15, 0x76, 0x67E, and
 * from then on the body polls 0x2670; live view leaves the no-lens state
 * (exposure mode P instead of A, the aperture shows F1), and the lens
 * status item 0x2C19 reads "10-1000mm f/1".
 *
 * DECLARED CHOICES, each a guess where the hardware is not known: the
 * timings (word time = 16 bits at 8 MHz; the wake, preparation and
 * completion delays), that the lens stays awake when the request drops,
 * and every reply byte (z63_lens_replies). Off by default (-machine
 * lens=on).
 */

#ifndef HW_ARM_NIKON_Z63_LENS_H
#define HW_ARM_NIKON_Z63_LENS_H

#include <math.h>

#define Z63_LENS_SIO        3       /* serial instance (0x4117ad38) */
#define Z63_LENS_RDY_LINE   10      /* pin 41 -> EXT_INT_10 */
#define Z63_LENS_RDY_WORD   0x00c   /* port 3's data word */
#define Z63_LENS_RDY_BIT    10
#define Z63_LENS_REQ_WORD   0x210   /* pin 58: port 4 in bank 2 */
#define Z63_LENS_REQ_BIT    11
#define Z63_LENS_WORD_NS    2000                /* 16 bits at 8 MHz */
#define Z63_LENS_WAKE_NS    (500 * SCALE_US)    /* a choice */
#define Z63_LENS_PREP_NS    (100 * SCALE_US)    /* a choice */
#define Z63_LENS_DONE_NS    (20 * SCALE_US)     /* a choice */
#define Z63_LENS_BLOCK_MAX  8192
#define Z63_LENS_LOG        200
/* S45-A2: lens model operates purely over SIO3 + GPIO pins (0 guest DRAM access). */

static inline bool z63_lens_s41_cal_enabled(void)
{
    const char *e = getenv("Z63_DISABLE_S41_CAL_FIX");
    return !(e && e[0] && e[0] != '0');
}

static inline bool z63_trace_lens_enabled(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char *e = getenv("Z63_TRACE_LENS");
        cached = (e && e[0] && e[0] != '0') ? 1 : 0;
    }
    return cached != 0;
}

/* A reply: the payload between the 0x55 and the checksum. Commands not
 * listed get zeros. */
typedef struct Z63LensReply {
    uint16_t code;
    uint8_t len;
    uint8_t bytes[96];
} Z63LensReply;

/*
 * The replies that take the connect sequence (engine 0x4107d730, step
 * table 0xa02b44de0; docs/mcu-ex/lens.md 10.5) through to a connected
 * Z lens. Each step's done function reads reply bytes as "fields" (field
 * table 0xa02b4d210, getter 0x4109710c; z63-tools/mcu-ex/lensfields.py
 * says which byte of which reply a field is). Everything else is 0, which
 * the body then shows as it would a lens reporting 0: f/1, no focal
 * length, no name.
 */
static const Z63LensReply z63_lens_replies[] = {
    /* 0x1F, the first exchange after the wake (step 4, done 0x41087ecc):
     * byte 0 bit 0 is field 36; 0 goes straight to step 11 (no second
     * 0x1F). */
    { 0x001f, 2, { 0x00, 0x00 } },
    /* 0x10, identification (step 11): byte 9 bit 7 is field 24 and makes
     * the lens kind 1 (0x41096d14 reads it from the raw block), the Z
     * lens, which step 12 (done 0x41088810) sends to step 31; byte 13
     * bit 0, field 92, must stay 0 (done 0x410885bc). */
    { 0x0010, 9, { 0, 0, 0, 0, 0, 0, 0, 0, 0x80 } },
    /* 0x15, a status poll (step 20, done 0x4108904c, the kind-2 path):
     * byte 1 bits 0..7 are fields 104 103 102 101 105 106 108 107, byte
     * 2 field 153; field 108 (bit 6) = 1 moves on to step 22. */
    { 0x0015, 3, { 0x40, 0x00, 0x00 } },
    /* 0x74 (step 31, done 0x4108a048): byte 4 is field 62 (0 = no error),
     * byte 2 bit 0 field 59 (must be 1, else the sequence starts over),
     * byte 1 bit 0 field 58 (0 goes on to step 33). */
    { 0x0074, 6, { 0x00, 0x01, 0x00, 0x00, 0x00, 0x00 } },
    /* 0x76 (step 48, done 0x4108bacc via 0x4108f194): byte 4 bit 5 is
     * field 333 (must be 0), bit 6 field 334 (must be 1). After it the
     * sequence completes and the body polls 0x2670 for the lens state. */
    { 0x0076, 10, { 0x00, 0x00, 0x00, 0x40, 0, 0, 0, 0, 0, 0 } },
    /* 0x2870, lens data (step 37; parser 0x4109c744 copies block bytes
     * 5..48 to the start of buffer 4). Buffer 4 +0x10 is the focal length
     * now (field 503), +0x14/+0x15 the shortest/longest (507/508), each a
     * code into the focal table 0xa02b3447c (focal x 10; 5 mm * 2^(code /
     * 24)): 80 = 50 mm, 24 = 10 mm, 183 = 1000 mm. The body names the
     * lens from these itself ("%g-%gmm " 0xa02b4ab3a, sub_4106A450): the
     * synthetic lens is a 10-1000mm zoom. Its widest aperture stays f/1:
     * the aperture bytes (buffer 4 +0x16/+0x17, string fields 39/40, and
     * +0x19, field 512) are read unsigned, Av x 12, and f/1 is their 0;
     * the f-number table (0x4185b8b0, f x 100 from Av -2) starts at f/0.5
     * but a byte cannot reach below index 12. */
    { 0x2870, 26, { [4 + 0x10] = 80, [4 + 0x14] = 24, [4 + 0x15] = 183 } },
};

#define Z63_LENS_USER_MAX   32      /* lens-replies= entries */

typedef struct Z63Lens {
    Z63LensReply user[Z63_LENS_USER_MAX];   /* lens-replies=, first */
    unsigned n_user;
    Z63Sio *sio;
    Z63ExtInt *extint;
    Z63Stm32 *mcu;                  /* NULL: always on the mount, powered */
    bool enabled;
    bool mount_present;             /* synthetic mount switch without an MCU */
    bool powered, awake, req;
    bool rdy;                       /* pin 41: true = high, not ready */
    bool optics_valid;              /* last synthetic 0x2870 status reply */
    uint32_t aperture_av12;         /* reported Av in 1/12-stop units */
    uint32_t focal_mm;              /* decoded from the 0x2870 focal code */
    /* S41: Z-mount protocol kind (1=legacy/FTZ default, 2=native Z 0x11b pingpong) */
    uint8_t lens_kind;
    uint32_t kind2_poll_seq;
    /* S29: deepened Z-mount lens protocol & virtual focus closed-loop state */
    bool profile_active;
    char profile_name[48];
    uint8_t focal_now_code;         /* 0x2870 buf4+0x10 (5*2^(c/24) mm) */
    uint8_t focal_min_code;         /* 0x2870 buf4+0x14 */
    uint8_t focal_max_code;         /* 0x2870 buf4+0x15 */
    uint32_t focal_min_mm;
    uint32_t focal_max_mm;
    uint8_t ap_wide_av12;           /* 0x2870 buf4+0x16 */
    uint8_t ap_tele_av12;           /* 0x2870 buf4+0x17 */
    uint8_t ap_now_av12;            /* 0x2870 buf4+0x19 */
    uint8_t proto_level;            /* 0x4070/0x4270[4] (0x04 -> ver 9) */
    bool af_enabled;                /* 0x2870 buf4+0x09 bit0 & 0x0076[5] */
    bool vr_capable;                /* 0x2870 buf4+0x09 bit5 */
    bool vr_active;                 /* 0xc570/0xc770[6] bit5/bit4 */
    uint8_t vr_mode;                /* 0=off, 1=normal, 2=sport */
    bool ring_capable;              /* 0x2870 buf4+0x29 bit6 */
    uint8_t ring_seq;               /* 0xc870[9] monotonic u8 */
    int8_t ring_delta;              /* 0xc870[8] signed detent delta */
    uint64_t ring_events;
    /* Focus motor & contrast-AF closed loop */
    int32_t focus_pos;              /* current motor position [0..focus_max] */
    int32_t focus_max;              /* default 1000 */
    int32_t focus_target;
    uint8_t focus_distance_code;    /* 0x2870 buf4+0x0d / 0x2b70[10] -> 0x2c00 */
    bool focus_moving;
    bool focus_locked;
    uint64_t fw_motor_cmds;
    uint64_t host_motor_cmds;
    uint64_t motor_steps_total;
    uint16_t last_motor_cmd;
    uint64_t vr_cmds;
    uint64_t ctrl_cmds;
    double (*on_focus_change)(void *opaque, int32_t pos, int32_t max,
                              uint32_t *frame_idx, uint32_t *frame_count);
    void *focus_opaque;
    void (*on_sio4_stream)(void *opaque, bool on);
    void (*on_focus_invalidate)(void *opaque);
    bool in_af_sweep;
    uint64_t focus_gen;
    double last_sharpness;
    double best_sharpness;
    int32_t best_focus_pos;
    uint32_t last_frame_idx;
    uint32_t last_frame_count;
    uint64_t af_sweeps;
    uint32_t sweep_curve_len;
    int32_t sweep_curve_pos[32];
    double sweep_curve_sharp[32];
    QEMUTimer *word_timer, *rdy_timer;
    enum { Z63_LENS_IDLE, Z63_LENS_HEADER, Z63_LENS_DATA } phase;
    bool swap;                      /* first byte of a word in bits 15..8 */
    uint8_t hdr[8];
    unsigned hdr_at;
    uint16_t code;
    unsigned len, at;               /* data block length, bytes moved */
    unsigned dphase;                /* data phases since the header */
    uint8_t out[Z63_LENS_BLOCK_MAX], in[Z63_LENS_BLOCK_MAX];
    uint64_t frames, bad, headers;
    unsigned named;
} Z63Lens;

static inline uint8_t z63_lens_effective_kind(const Z63Lens *l)
{
    if (!z63_lens_s41_cal_enabled()) {
        return 1;
    }
    return (l->lens_kind == 2) ? 2 : 1;
}

static bool z63_lens_set_kind(Z63Lens *l, uint32_t kind, Error **errp)
{
    if (kind != 1 && kind != 2) {
        error_setg(errp, "lens-kind must be 1 or 2 (got %u)", kind);
        return false;
    }
    l->lens_kind = (uint8_t)kind;
    return true;
}

static uint8_t z63_lens_mm_to_code(uint32_t mm)
{
    if (mm < 10) {
        mm = 10;
    }
    if (mm > 1000) {
        mm = 1000;
    }
    int c = (int)lrint(24.0 * log2((double)mm / 5.0));
    return (uint8_t)CLAMP(c, 24, 183);
}

static uint32_t z63_lens_code_to_mm(uint8_t code)
{
    if (code < 24 || code > 183) {
        return 0;
    }
    return (uint32_t)(5.0 * exp2(code / 24.0) + 0.5);
}

static void z63_lens_apply_focus(Z63Lens *l, int32_t new_pos, bool from_fw)
{
    if (l->focus_max < 1) {
        l->focus_max = 1000;
    }
    int32_t clamped = CLAMP(new_pos, 0, l->focus_max);
    int32_t delta = clamped - l->focus_pos;
    l->focus_pos = clamped;
    l->focus_target = clamped;
    l->focus_distance_code = (uint8_t)CLAMP(
        (int)lrint((double)l->focus_pos * 255.0 / (double)l->focus_max), 0, 255);
    if (delta != 0) {
        l->motor_steps_total += (uint64_t)(delta < 0 ? -delta : delta);
        l->focus_locked = false;
        if (!l->in_af_sweep) {
            l->focus_gen++;
            if (l->on_focus_invalidate) {
                l->on_focus_invalidate(l->focus_opaque);
            }
        }
    }
    if (from_fw) {
        l->fw_motor_cmds++;
    } else {
        l->host_motor_cmds++;
    }
    if (l->on_focus_change) {
        l->last_sharpness = l->on_focus_change(l->focus_opaque,
                                               l->focus_pos, l->focus_max,
                                               &l->last_frame_idx,
                                               &l->last_frame_count);
    }
}

static void z63_lens_handle_tx(Z63Lens *l)
{
    if (l->dphase != 1 || l->len < 4 || l->out[0] != 0x55) {
        return;
    }
    if (l->code == 0x0016) {
        if (l->on_sio4_stream) {
            l->on_sio4_stream(l->focus_opaque, l->out[1] != 0);
        }
        return;
    }
    if (l->len < 6) {
        return;
    }
    switch (l->code) {
    case 0xb070:
    case 0xb170:
    case 0xb270:
    case 0xb370:
    case 0xb470:
    case 0xb570: {
        uint16_t flags = l->out[4] | ((uint16_t)l->out[5] << 8);
        int32_t mag = 0;
        if (l->code == 0xb270 && l->len >= 10) {
            mag = (int32_t)(l->out[6] | ((uint32_t)l->out[7] << 8) |
                            ((uint32_t)l->out[8] << 16));
        } else if (l->len >= 8) {
            mag = (int32_t)(l->out[6] | ((uint16_t)l->out[7] << 8));
        }
        int32_t step = (mag > 0) ? MIN(mag, l->focus_max / 4) : (l->focus_max / 16);
        int32_t dir = (flags & 0x0001) ? -1 : 1;
        l->last_motor_cmd = l->code;
        l->focus_moving = true;
        z63_lens_apply_focus(l, l->focus_pos + dir * step, true);
        l->focus_moving = false;
        if (z63_trace_lens_enabled()) {
            error_report("Z63_LENS: AF motor cmd 0x%04x flags=0x%04x step=%d -> pos=%d/%d sharp=%.2f",
                         l->code, flags, dir * step, l->focus_pos, l->focus_max, l->last_sharpness);
        }
        break;
    }
    case 0xb670:
    case 0xe370:
        l->last_motor_cmd = l->code;
        l->focus_moving = false;
        l->fw_motor_cmds++;
        break;
    case 0xd170:
    case 0xd270:
    case 0xd370:
    case 0xd470:
    case 0xd870:
        l->vr_cmds++;
        if (l->vr_capable) {
            uint8_t arg = l->len > 4 ? l->out[4] : 0;
            l->vr_active = (arg != 0);
            l->vr_mode = arg == 2 ? 2 : (arg ? 1 : 0);
        }
        break;
    case 0xd570:
    case 0xe770:
    case 0xea70:
        l->ctrl_cmds++;
        break;
    default:
        break;
    }
}

static unsigned z63_lens_build_dynamic_reply(Z63Lens *l, uint16_t code,
                                             uint8_t *buf, unsigned max_len)
{
    if (!l->profile_active) {
        return 0;
    }
    memset(buf, 0, max_len);
    switch (code) {
    case 0x0074:
        if (max_len < 6) {
            return 0;
        }
        buf[1] = 0x01;                             /* fid 59=1 */
        buf[3] = l->af_enabled ? 0x01 : 0x00;      /* fid 62 (0x3e): AF capability -> 0x4002c0f */
        return 6;
    case 0x0076:
        if (max_len < 10) {
            return 0;
        }
        buf[3] = 0x40;                             /* fid 334=1, fid 333=0 */
        buf[5] = l->af_enabled ? 0x06 : 0x00;      /* fid 0x152|0x151 AF switch */
        return 10;
    case 0x4070:
        if (max_len < 12) {
            return 0;
        }
        buf[4] = l->proto_level;                   /* fid 0x158 -> ver */
        return 12;
    case 0x4170:
        if (max_len < 6) {
            return 0;
        }
        buf[4] = 0x08;                             /* strlen("02.00.i1") */
        buf[5] = 0x6e;                             /* "n" */
        return 6;
    case 0x4270:
        if (max_len < 20) {
            return 0;
        }
        buf[4] = l->proto_level;
        return 20;
    case 0x2870:
        if (max_len < 48) {
            return 0;
        }
        buf[4 + 0x09] = (l->af_enabled ? 0x01 : 0x00) |
                        (l->vr_capable ? 0x20 : 0x00);
        buf[4 + 0x0d] = l->focus_distance_code;
        buf[4 + 0x10] = l->focal_now_code;
        buf[4 + 0x14] = l->focal_min_code;
        buf[4 + 0x15] = l->focal_max_code;
        buf[4 + 0x16] = l->ap_wide_av12;
        buf[4 + 0x17] = l->ap_tele_av12;
        buf[4 + 0x19] = l->ap_now_av12;
        buf[4 + 0x29] = (l->ring_capable ? 0x40 : 0x00) |
                        (l->vr_capable ? 0x02 : 0x00);
        return 48;
    case 0x2670:
        /* S35: 0x2670 is the periodic lens status poll; non-zero synthetic bytes
         * in buf[4..9] were misparsed as lens busy/error (setting release-inhibit
         * bit 0x5d and 0xa03d815b8|=0x4000). Return clean zero status. */
        return 0;
    case 0x2970:
    case 0x2d70:
        if (max_len < 32) {
            return 0;
        }
        buf[4] = (uint8_t)(l->focus_pos & 0xff);
        buf[5] = (uint8_t)((l->focus_pos >> 8) & 0xff);
        buf[6] = l->focal_now_code;
        buf[12] = (uint8_t)(l->focus_pos & 0xff);
        buf[13] = (uint8_t)((l->focus_pos >> 8) & 0xff);
        return 32;
    case 0x2b70:
        if (max_len < 18) {
            return 0;
        }
        buf[10] = l->focus_distance_code;          /* buf4+0x0d -> 0x2c00 */
        return 18;
    case 0xc570:
    case 0xc770:
        if (max_len < 12) {
            return 0;
        }
        if (l->vr_capable && l->vr_active) {
            buf[6] = (l->vr_mode == 2) ? 0x10 : 0x20;
        }
        return 12;
    case 0xc870:
        if (max_len < 12) {
            return 0;
        }
        buf[4] = l->ring_delta ? 0x0c : 0x00;
        buf[8] = (uint8_t)l->ring_delta;
        buf[9] = l->ring_seq;
        return 12;
    default:
        return 0;
    }
}

static bool z63_lens_present(Z63Lens *l)
{
    return l->mcu ? !(z63_stm32_gpio_idr(&l->mcu->gpio[6]) & 1) :
                    l->mount_present;  /* PG0, or the synthetic mount switch */
}

static bool z63_lens_power_on(Z63Lens *l)
{
    return !l->mcu || (l->mcu->gpio[1].odr & 1) ||       /* PB0 */
           (l->mcu->gpio[0].odr & (1u << 9));            /* PA9 */
}

static void z63_lens_set_rdy(Z63Lens *l, bool high)
{
    if (l->rdy != high) {
        l->rdy = high;
        z63_extint_set(l->extint, Z63_LENS_RDY_LINE, high);
    }
}

/* Raise pin 41 now and drop it `ns` later: the edge the body waits for. */
static void z63_lens_pulse(Z63Lens *l, int64_t ns)
{
    z63_lens_set_rdy(l, true);
    timer_mod(l->rdy_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ns);
}

static void z63_lens_rdy_tick(void *opaque)
{
    Z63Lens *l = opaque;

    if (l->powered && z63_lens_present(l)) {
        l->awake = true;
        z63_lens_set_rdy(l, false);
    }
}

static void z63_lens_invalidate_focus(Z63Lens *l)
{
    l->focus_locked = false;
    l->focus_gen++;
    if (l->on_focus_invalidate) {
        l->on_focus_invalidate(l->focus_opaque);
    }
}

static void z63_lens_set_aperture_av24(Z63Lens *l, int32_t av24)
{
    if (!l->enabled || !z63_lens_present(l)) {
        return;
    }
    int32_t av12 = (av24 >= 0) ? ((av24 + 1) / 2) : 0;
    if (l->ap_wide_av12 > 0 && av12 < (int32_t)l->ap_wide_av12) {
        av12 = (int32_t)l->ap_wide_av12;
    }
    if (av12 > 120) {
        av12 = 120;
    }
    l->ap_now_av12 = (uint8_t)av12;
    l->aperture_av12 = (uint32_t)av12;
}

static void z63_lens_reset(Z63Lens *l)
{
    l->awake = false;
    l->phase = Z63_LENS_IDLE;
    l->swap = false;
    l->hdr_at = 0;
    l->code = 0;
    l->len = 0;
    l->at = 0;
    l->dphase = 0;
    l->optics_valid = false;
    /* LENS-03: stop SIO4 telemetry stream & clear focus lock on lens power-off/removal */
    if (l->on_sio4_stream) {
        l->on_sio4_stream(l->focus_opaque, false);
    }
    z63_lens_invalidate_focus(l);
    if (l->word_timer) {
        timer_del(l->word_timer);
    }
    if (l->rdy_timer) {
        timer_del(l->rdy_timer);
    }
    if (l->extint) {
        z63_lens_set_rdy(l, true);
    }
}

/* The MCU switched a power path (or the board asks again). */
static void z63_lens_power(Z63Lens *l)
{
    bool on = l->enabled && z63_lens_power_on(l) && z63_lens_present(l);

    if (on != l->powered) {
        l->powered = on;
        if (l->named < 16) {
            l->named++;
            error_report("Z63_LENS: power %s", on ? "on" : "off");
        }
        if (!on) {
            z63_lens_reset(l);
        } else if (l->req && !l->awake && l->rdy_timer &&
                   !timer_pending(l->rdy_timer)) {
            z63_lens_pulse(l, Z63_LENS_WAKE_NS);
        }
    }
}

static void z63_lens_machine_reset(Z63Lens *l)
{
    if (!l->enabled) {
        return;
    }
    l->req = false;
    l->powered = false;
    z63_lens_reset(l);
    z63_lens_power(l);
}

/* The body changed pin 58's bank-2 bit. */
static void z63_lens_request(Z63Lens *l, bool req)
{
    if (!l->enabled) {
        return;
    }
    z63_lens_power(l);
    if (req == l->req) {
        if (req && l->powered && !l->awake && l->rdy_timer &&
            !timer_pending(l->rdy_timer)) {
            z63_lens_pulse(l, Z63_LENS_WAKE_NS);
        }
        return;
    }
    l->req = req;
    if (l->named < 16) {
        l->named++;
        error_report("Z63_LENS: request %s (lens %s)", req ? "on" : "off",
                     l->powered ? "powered" : "unpowered");
    }
    if (req && l->powered && l->rdy_timer && !timer_pending(l->rdy_timer)) {
        z63_lens_pulse(l, Z63_LENS_WAKE_NS);
    }
}

static void z63_lens_log(Z63Lens *l, const char *what)
{
    GString *g;
    unsigned n = l->len < 48 ? l->len : 48;

    if (!z63_trace_lens_enabled()) {
        return;
    }
    if (l->frames > Z63_LENS_LOG && l->frames % 100) {
        return;
    }
    g = g_string_new(NULL);
    g_string_append_printf(g, "Z63_LENS: #%" PRIu64 " cmd 0x%04x seq %u "
                           "class %u len %u%s out", l->frames, l->code,
                           l->hdr[1], l->hdr[2], l->len, what);
    for (unsigned i = 0; i < n; i++) {
        g_string_append_printf(g, " %02x", l->out[i]);
    }
    g_string_append(g, n < l->len ? " .. in" : " in");
    for (unsigned i = 0; i < n; i++) {
        g_string_append_printf(g, " %02x", l->in[i]);
    }
    error_report("%s", g->str);
    g_string_free(g, true);
}

/* The header is in: work out the data phase and prepare the reply. */
static void z63_lens_header(Z63Lens *l)
{
    uint8_t sum = 0;
    for (unsigned i = 0; i < 8; i++) {
        sum += l->hdr[i];
    }
    l->code = l->hdr[3] | (l->hdr[4] << 8);
    l->len = 2 * (l->hdr[5] | (l->hdr[6] << 8)) + 2;
    if (l->hdr[0] != 0x55 || sum || l->len > Z63_LENS_BLOCK_MAX) {
        unsigned pos = 8;

        l->bad++;
        /* Resync on sync byte 0x55 inside hdr[2..7] (even boundary first,
         * matching 16-bit SIO frames, then odd) so a truncated retry does not
         * phase-lock every subsequent 8-byte header out of alignment. */
        for (unsigned i = 2; i < 8; i += 2) {
            if (l->hdr[i] == 0x55) {
                pos = i;
                break;
            }
        }
        if (pos == 8) {
            for (unsigned i = 1; i < 8; i += 2) {
                if (l->hdr[i] == 0x55) {
                    pos = i;
                    break;
                }
            }
        }
        if (l->bad <= 16 || z63_trace_lens_enabled()) {
            error_report("Z63_LENS: bad header %02x %02x %02x %02x %02x %02x "
                         "%02x %02x -- resync pos=%u", l->hdr[0], l->hdr[1],
                         l->hdr[2], l->hdr[3], l->hdr[4], l->hdr[5], l->hdr[6],
                         l->hdr[7], pos);
        }
        if (pos < 8) {
            memmove(l->hdr, l->hdr + pos, 8 - pos);
            l->hdr_at = 8 - pos;
        } else {
            l->hdr_at = 0;
        }
        return;
    }
    l->phase = Z63_LENS_IDLE;
    l->hdr_at = 0;
    l->dphase = 0;
    l->headers++;
    if (z63_trace_lens_enabled() && l->headers <= Z63_LENS_LOG && l->len > 64) {
        error_report("Z63_LENS: header cmd 0x%04x seq %u class %u, %u bytes "
                     "to come", l->code, l->hdr[1], l->hdr[2], l->len);
    }
    z63_lens_pulse(l, Z63_LENS_PREP_NS);
}

/* A data phase starts: `len` bytes each way. The lens's block is the
 * reply for the command the header named. */
static void z63_lens_data(Z63Lens *l, unsigned len)
{
    const Z63LensReply *r = NULL;
    uint8_t sum = 0;

    Z63LensReply dyn;
    Z63LensReply k2_override;
    for (size_t i = 0; i < ARRAY_SIZE(z63_lens_replies); i++) {
        if (z63_lens_replies[i].code == l->code) {
            r = &z63_lens_replies[i];
        }
    }
    if (z63_lens_effective_kind(l) == 2) {
        if (l->code == 0x0010) {
            /* Real native Z-mount kind=2: byte 9 bit 7 = 0 (FUN_41096d14 -> _DAT_a04851d84 = 2)
             * driving dynamic optical double-buffer 0xA04851B46 / 0xA04851C61 (stride 0x11B). */
            memset(&k2_override, 0, sizeof(k2_override));
            k2_override.code = 0x0010;
            k2_override.len = 9;
            k2_override.bytes[8] = 0x00;
            r = &k2_override;
        }
    }
    if (l->profile_active) {
        unsigned dlen = z63_lens_build_dynamic_reply(l, l->code, dyn.bytes,
                                                     sizeof(dyn.bytes));
        if (dlen > 0) {
            dyn.code = l->code;
            dyn.len = dlen;
            r = &dyn;
        }
    }
    for (unsigned i = 0; i < l->n_user; i++) {
        if (l->user[i].code == l->code) {
            r = &l->user[i];
        }
    }
    if (l->code == 0x2870) {
        l->optics_valid = r && r->len > 4 + 0x10;
        l->focal_mm = 0;
        l->aperture_av12 = 0;
        if (l->optics_valid) {
            uint8_t code = r->bytes[4 + 0x10];

            /* 0x2870's table is 5 mm * 2^(code/24); the known range is
             * 10..1000 mm (codes 24..183). This is the selected synthetic
             * reply, not a measurement from physical optics. */
            if (code >= 24 && code <= 183) {
                l->focal_mm = (uint32_t)(5.0 * exp2(code / 24.0) + 0.5);
            }
            l->aperture_av12 = r->len > 4 + 0x19 ? r->bytes[4 + 0x19] : 0;
        }
    }
    l->len = MIN(MAX(len, 2u), (unsigned)Z63_LENS_BLOCK_MAX);
    memset(l->in, 0, l->len);
    memset(l->out, 0, l->len);
    l->in[0] = 0x55;
    if (r) {
        memcpy(l->in + 1, r->bytes, MIN(r->len, l->len - 2));
    }
    if (z63_lens_effective_kind(l) == 2 && l->code == 0x0020 && l->len >= 0xaa + 1) {
        /* S41: Real native Z-mount kind=2 0x0020 status/optics packet (258B):
         * parser FUN_4109add8 writes buf 0xc/0xd inside 0xA04851B46/0xA04851C61
         * (stride 0x11B). raw[0xa9] -> buf 0xd[0]: bit 6 (fid 193)=1, bit 5 (fid 191)=0
         * passes FUN_4108ec7c (step 23) so the lens stays powered and streams optics. */
        l->kind2_poll_seq++;
        l->in[1] = l->focal_now_code ? l->focal_now_code : 80;
        l->in[2] = l->ap_now_av12;
        l->in[9] = l->focus_distance_code;
        l->in[10] = (uint8_t)(l->kind2_poll_seq & 0xff);
        l->in[0xa9] = 0x40;
    }
    for (unsigned i = 0; i < l->len - 1; i++) {
        sum += l->in[i];
    }
    l->in[l->len - 1] = -sum;
    l->at = 0;
    l->dphase++;
    l->phase = Z63_LENS_DATA;
}

static uint16_t z63_lens_word(void *opaque, unsigned inst, uint16_t word)
{
    Z63Lens *l = opaque;
    Z63SioPio *p = &l->sio->pio[inst];
    uint8_t lo, hi;
    uint16_t back = 0;

    if (!l->awake) {
        return 0;                   /* nobody listening */
    }
    if (!p->dma) {                  /* a header word */
        if (l->phase != Z63_LENS_HEADER) {
            l->phase = Z63_LENS_HEADER;
            l->hdr_at = 0;
            l->swap = (word & 0xff) != 0x55 && (word >> 8) == 0x55;
        }
        lo = l->swap ? word >> 8 : word;
        hi = l->swap ? word : word >> 8;
        uint8_t bytes[2] = { lo, hi };
        for (unsigned b = 0; b < 2; b++) {
            if (l->phase != Z63_LENS_HEADER) {
                break;
            }
            if (l->hdr_at >= sizeof(l->hdr)) {
                l->hdr_at = 0;
            }
            l->hdr[l->hdr_at++] = bytes[b];
            if (l->hdr_at == sizeof(l->hdr)) {
                z63_lens_header(l);
            }
        }
        return 0;
    }
    if (l->phase != Z63_LENS_DATA) {
        z63_lens_data(l, 2 * p->units);
    }
    lo = l->swap ? word >> 8 : word;
    hi = l->swap ? word : word >> 8;
    if (l->at + 1 < l->len) {
        l->out[l->at] = lo;
        l->out[l->at + 1] = hi;
        back = l->swap ? (l->in[l->at] << 8) | l->in[l->at + 1]
                       : l->in[l->at] | (l->in[l->at + 1] << 8);
        l->at += 2;
    }
    if (l->at + 1 >= l->len) {
        uint8_t sum = 0;

        for (unsigned i = 0; i < l->len; i++) {
            sum += l->out[i];
        }
        l->frames++;
        if (l->out[0] == 0x55 && sum == 0) {
            z63_lens_handle_tx(l);
        }
        z63_lens_log(l, l->out[0] != 0x55 || sum ? " (bad block)" :
                        l->dphase > 1 ? " (phase 2)" : "");
        l->phase = Z63_LENS_IDLE;
        z63_lens_pulse(l, Z63_LENS_DONE_NS);
    }
    return back;
}

/* Words move in one burst per timer expiry: the whole of what is queued,
 * and in DMA mode the whole transfer (z63_sio_clock refills the FIFO from
 * memory as it goes). Clocking a FIFO's worth per expiry made a 7426-byte
 * data phase take ~90 ms of virtual time -- QEMU's timers fire ~1.5 ms
 * late -- past the 50-tick watchdog that transfer type 1 arms (the type
 * table at 0x4117a688), so the body cancelled it and asked again. */
static void z63_lens_word_tick(void *opaque)
{
    Z63Lens *l = opaque;

    for (unsigned i = 0; i < Z63_LENS_BLOCK_MAX &&
         z63_sio_clock(l->sio, Z63_LENS_SIO, Z63_SIO_FIFO, z63_lens_word, l);
         i++) {
    }
}

static void z63_lens_kick(void *opaque, unsigned inst)
{
    Z63Lens *l = opaque;

    if (!timer_pending(l->word_timer)) {
        timer_mod(l->word_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  (int64_t)l->sio->pio[inst].tx_queued * Z63_LENS_WORD_NS);
    }
}

/* "0x15:40+0x1f:0000": replace the built-in reply of each command named
 * with these payload bytes (hex, the bytes after the 0x55). "+" separates
 * entries because "," belongs to -machine. */
static bool z63_lens_set_replies(Z63Lens *l, const char *spec, Error **errp)
{
    g_auto(GStrv) items = g_strsplit(spec ? spec : "", "+", -1);
    Z63LensReply tmp[Z63_LENS_USER_MAX];
    unsigned n_tmp = 0;

    memset(tmp, 0, sizeof(tmp));
    for (char **it = items; *it; it++) {
        Z63LensReply *r;
        const char *hex;
        unsigned long code;

        if (!**it) {
            continue;
        }
        if (n_tmp == Z63_LENS_USER_MAX ||
            qemu_strtoul(*it, &hex, 0, &code) || *hex != ':' ||
            code > 0xffff) {
            error_setg(errp, "lens-replies: '%s' is not <code>:<hex bytes>",
                       *it);
            return false;
        }
        r = &tmp[n_tmp++];
        r->code = code;
        hex++;
        while (*hex) {
            if (!hex[1] || r->len >= sizeof(r->bytes)) {
                error_setg(errp, "lens-replies: '%s': odd or oversized hex",
                           *it);
                return false;
            }
            char b[3] = { hex[0], hex[1], 0 };

            if (!g_ascii_isxdigit(b[0]) || !g_ascii_isxdigit(b[1])) {
                error_setg(errp, "lens-replies: '%s': bad hex", *it);
                return false;
            }
            r->bytes[r->len++] = strtoul(b, NULL, 16);
            hex += 2;
        }
    }
    memcpy(l->user, tmp, sizeof(tmp));
    l->n_user = n_tmp;
    return true;
}

/* Pin 41's level, overlaid on port 3's data word. */
static uint16_t z63_lens_rdy_word(Z63Lens *l, uint16_t value)
{
    if (!l->enabled) {
        return value;
    }
    return (value & ~(1u << Z63_LENS_RDY_BIT)) |
           ((unsigned)l->rdy << Z63_LENS_RDY_BIT);
}

static bool z63_lens_set_profile(Z63Lens *l, const char *spec, Error **errp)
{
    if (!spec || !*spec || !strcmp(spec, "default")) {
        l->profile_active = false;
        g_strlcpy(l->profile_name, "default", sizeof(l->profile_name));
        l->focal_now_code = 80;
        l->focal_min_code = 24;
        l->focal_max_code = 183;
        l->focal_mm = 50;
        l->focal_min_mm = 10;
        l->focal_max_mm = 1000;
        l->ap_wide_av12 = 0;
        l->ap_tele_av12 = 0;
        l->ap_now_av12 = 0;
        l->aperture_av12 = 0;
        l->af_enabled = false;
        l->vr_capable = false;
        l->vr_active = false;
        l->vr_mode = 0;
        l->ring_capable = false;
        l->proto_level = 0;
        return true;
    }

    uint32_t f_now = 50, f_min = 50, f_max = 50;
    uint32_t ap_w = 20, ap_t = 20, ap_n = 20;
    bool af = true, vr = false, ring = true;
    uint8_t proto = 4;

    if (!strcmp(spec, "z50f18")) {
        f_now = 50; f_min = 50; f_max = 50; ap_w = 20; ap_t = 20; ap_n = 20;
        af = true; vr = false; ring = true;
    } else if (!strcmp(spec, "z24-70f28")) {
        f_now = 50; f_min = 24; f_max = 70; ap_w = 36; ap_t = 36; ap_n = 36;
        af = true; vr = false; ring = true;
    } else if (!strcmp(spec, "z70-200f28vr")) {
        f_now = 100; f_min = 70; f_max = 200; ap_w = 36; ap_t = 36; ap_n = 36;
        af = true; vr = true; ring = true;
    } else if (!strcmp(spec, "z400f45vr")) {
        f_now = 400; f_min = 400; f_max = 400; ap_w = 52; ap_t = 52; ap_n = 52;
        af = true; vr = true; ring = true;
    } else if (strchr(spec, '=')) {
        g_auto(GStrv) parts = g_strsplit_set(spec, ";:", -1);
        for (char **it = parts; *it; it++) {
            if (!**it) {
                continue;
            }
            g_auto(GStrv) kv = g_strsplit(*it, "=", 2);
            if (!kv[0] || !kv[1]) {
                error_setg(errp, "lens-profile: bad token '%s'", *it);
                return false;
            }
            unsigned long v = 0;
            if (qemu_strtoul(kv[1], NULL, 0, &v)) {
                error_setg(errp, "lens-profile: bad number '%s'", *it);
                return false;
            }
            if (!strcmp(kv[0], "focal")) {
                f_now = (uint32_t)v;
            } else if (!strcmp(kv[0], "min")) {
                f_min = (uint32_t)v;
            } else if (!strcmp(kv[0], "max")) {
                f_max = (uint32_t)v;
            } else if (!strcmp(kv[0], "ap")) {
                ap_w = ap_t = ap_n = (uint32_t)MIN(v, 144UL);
            } else if (!strcmp(kv[0], "af")) {
                af = (v != 0);
            } else if (!strcmp(kv[0], "vr")) {
                vr = (v != 0);
            } else if (!strcmp(kv[0], "ring")) {
                ring = (v != 0);
            } else if (!strcmp(kv[0], "proto")) {
                proto = (uint8_t)MIN(v, 10UL);
            } else {
                error_setg(errp, "lens-profile: unknown key '%s'", kv[0]);
                return false;
            }
        }
        if (f_min > f_max) {
            uint32_t t = f_min; f_min = f_max; f_max = t;
        }
        f_now = CLAMP(f_now, f_min, f_max);
    } else {
        error_setg(errp, "lens-profile: unknown preset '%s' "
                   "(use default|z50f18|z24-70f28|z70-200f28vr|z400f45vr or key=val;...)",
                   spec);
        return false;
    }

    l->profile_active = true;
    g_strlcpy(l->profile_name, spec, sizeof(l->profile_name));
    l->focal_now_code = z63_lens_mm_to_code(f_now);
    l->focal_min_code = z63_lens_mm_to_code(f_min);
    l->focal_max_code = z63_lens_mm_to_code(f_max);
    l->focal_mm = z63_lens_code_to_mm(l->focal_now_code);
    l->focal_min_mm = z63_lens_code_to_mm(l->focal_min_code);
    l->focal_max_mm = z63_lens_code_to_mm(l->focal_max_code);
    l->ap_wide_av12 = (uint8_t)ap_w;
    l->ap_tele_av12 = (uint8_t)ap_t;
    l->ap_now_av12 = (uint8_t)ap_n;
    l->aperture_av12 = l->ap_now_av12;
    l->optics_valid = true;
    l->af_enabled = af;
    l->vr_capable = vr;
    l->vr_active = vr;
    l->vr_mode = vr ? 1 : 0;
    l->ring_capable = ring;
    l->proto_level = proto;
    error_report("Z63_LENS: profile='%s' focal=%u(%u-%u)mm ap_av12=%u af=%d vr=%d ring=%d",
                 l->profile_name, l->focal_mm, l->focal_min_mm, l->focal_max_mm,
                 l->ap_now_av12, (int)l->af_enabled, (int)l->vr_capable,
                 (int)l->ring_capable);
    return true;
}

static void z63_lens_turn_ring(Z63Lens *l, int32_t delta)
{
    if (delta == 0) {
        return;
    }
    int8_t d8 = (int8_t)CLAMP(delta, -127, 127);
    l->ring_seq++;
    l->ring_delta = d8;
    l->ring_events++;
    l->focus_locked = false;
    int32_t step = (int32_t)d8 * MAX(1, l->focus_max / 40);
    z63_lens_apply_focus(l, l->focus_pos + step, false);
    if (z63_trace_lens_enabled()) {
        error_report("Z63_LENS: ring seq=%u delta=%d -> focus_pos=%d/%d frame=%u/%u sharp=%.2f",
                     l->ring_seq, (int)l->ring_delta, l->focus_pos, l->focus_max,
                     l->last_frame_idx, l->last_frame_count, l->last_sharpness);
    }
}

static bool z63_lens_set_vr(Z63Lens *l, const char *mode, Error **errp)
{
    if (!mode || !strcmp(mode, "off") || !strcmp(mode, "0")) {
        l->vr_active = false;
        l->vr_mode = 0;
    } else if (!strcmp(mode, "normal") || !strcmp(mode, "on") || !strcmp(mode, "1")) {
        l->vr_capable = true;
        l->vr_active = true;
        l->vr_mode = 1;
    } else if (!strcmp(mode, "sport") || !strcmp(mode, "2")) {
        l->vr_capable = true;
        l->vr_active = true;
        l->vr_mode = 2;
    } else {
        error_setg(errp, "lens-vr: expected off|normal|sport, got '%s'", mode);
        return false;
    }
    l->vr_cmds++;
    return true;
}

static bool z63_lens_run_af_sweep(Z63Lens *l, Error **errp)
{
    if (!l->enabled || !z63_lens_present(l)) {
        error_setg(errp, "lens-af-search: no lens mounted");
        return false;
    }
    if (!l->on_focus_change) {
        error_setg(errp, "lens-af-search: sensor focus callback not wired");
        return false;
    }
    if (l->focus_max < 1) {
        l->focus_max = 1000;
    }

    uint32_t fidx = 0, fcnt = 0;
    l->on_focus_change(l->focus_opaque, l->focus_pos, l->focus_max, &fidx, &fcnt);
    unsigned steps = (fcnt >= 2) ? fcnt : 9U;

    l->in_af_sweep = true;
    l->focus_moving = true;
    l->focus_locked = false;
    l->sweep_curve_len = 0;
    double best_s = -1.0;
    int32_t best_p = l->focus_pos;
    double min_s = 1e18;

    for (unsigned i = 0; i < steps; i++) {
        int32_t pos = (steps > 1)
            ? (int32_t)lrint((double)i * (double)l->focus_max / (double)(steps - 1))
            : 0;
        z63_lens_apply_focus(l, pos, false);
        if (l->sweep_curve_len < 32u) {
            l->sweep_curve_pos[l->sweep_curve_len] = pos;
            l->sweep_curve_sharp[l->sweep_curve_len] = l->last_sharpness;
            l->sweep_curve_len++;
        }
        if (l->last_sharpness > best_s) {
            best_s = l->last_sharpness;
            best_p = pos;
        }
        if (l->last_sharpness < min_s) {
            min_s = l->last_sharpness;
        }
    }

    z63_lens_apply_focus(l, best_p, false);
    l->focus_moving = false;
    l->in_af_sweep = false;
    l->best_sharpness = best_s;
    l->best_focus_pos = best_p;
    l->af_sweeps++;
    l->focus_locked = (best_s > 0.0 && (min_s <= 0.0 || best_s > min_s * 1.05));
    error_report("Z63_LENS: AF_SWEEP #%" PRIu64 " steps=%u best_pos=%d/%d "
                 "frame=%u/%u sharp_min=%.2f sharp_peak=%.2f locked=%s",
                 l->af_sweeps, steps, best_p, l->focus_max,
                 l->last_frame_idx, l->last_frame_count,
                 min_s, best_s, l->focus_locked ? "true" : "false");
    return true;
}

static char *z63_lens_state_json(Z63Lens *l)
{
    g_autofree char *prof = g_strescape(l->profile_name[0] ? l->profile_name : "default", NULL);
    const char *vr_str = l->vr_mode == 2 ? "sport" : (l->vr_active ? "normal" : "off");
    return g_strdup_printf(
        "{\"enabled\":%s,\"mounted\":%s,\"powered\":%s,\"profile\":\"%s\","
        "\"lens_kind\":%u,\"effective_lens_kind\":%u,"
        "\"kind2_dyn_base\":\"hw-only\",\"kind2_dyn_stride\":283,"
        "\"focal_mm\":%u,\"focal_min_mm\":%u,\"focal_max_mm\":%u,"
        "\"aperture_av12\":%u,\"af_enabled\":%s,\"vr_capable\":%s,"
        "\"vr_mode\":\"%s\",\"ring_capable\":%s,\"ring_seq\":%u,"
        "\"ring_delta\":%d,\"ring_events\":%" PRIu64 ","
        "\"focus_pos\":%d,\"focus_max\":%d,\"focus_distance_code\":%u,"
        "\"focus_moving\":%s,\"focus_locked\":%s,"
        "\"fw_motor_cmds\":%" PRIu64 ",\"host_motor_cmds\":%" PRIu64 ","
        "\"motor_steps_total\":%" PRIu64 ",\"last_motor_cmd\":%u,"
        "\"vr_cmds\":%" PRIu64 ",\"ctrl_cmds\":%" PRIu64 ","
        "\"af_sweeps\":%" PRIu64 ",\"sharpness\":%.2f,\"best_sharpness\":%.2f,"
        "\"best_focus_pos\":%d,\"frame_idx\":%u,\"frame_count\":%u,"
        "\"frames\":%" PRIu64 "}",
        l->enabled ? "true" : "false",
        z63_lens_present(l) ? "true" : "false",
        l->powered ? "true" : "false",
        prof,
        (unsigned)(l->lens_kind ? l->lens_kind : 1),
        (unsigned)z63_lens_effective_kind(l),
        l->focal_mm, l->focal_min_mm, l->focal_max_mm,
        l->aperture_av12,
        l->af_enabled ? "true" : "false",
        l->vr_capable ? "true" : "false",
        vr_str,
        l->ring_capable ? "true" : "false",
        l->ring_seq, (int)l->ring_delta, l->ring_events,
        l->focus_pos, l->focus_max, l->focus_distance_code,
        l->focus_moving ? "true" : "false",
        l->focus_locked ? "true" : "false",
        l->fw_motor_cmds, l->host_motor_cmds, l->motor_steps_total,
        l->last_motor_cmd, l->vr_cmds, l->ctrl_cmds,
        l->af_sweeps, l->last_sharpness, l->best_sharpness,
        l->best_focus_pos, l->last_frame_idx, l->last_frame_count,
        l->frames);
}

static void z63_lens_init(Z63Lens *l, Z63Sio *sio, Z63ExtInt *extint,
                          Z63Stm32 *mcu, bool mount_present)
{
    l->sio = sio;
    l->extint = extint;
    l->mcu = mcu;
    l->mount_present = mount_present;
    l->enabled = true;
    if (l->lens_kind != 1 && l->lens_kind != 2) {
        l->lens_kind = 1;
    }
    if (l->focus_max <= 0) {
        l->focus_max = 1000;
    }
    if (!l->profile_name[0]) {
        g_strlcpy(l->profile_name, "default", sizeof(l->profile_name));
        l->focal_now_code = 80;
        l->focal_min_code = 24;
        l->focal_max_code = 183;
        l->focal_min_mm = 10;
        l->focal_max_mm = 1000;
    }
    l->word_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, z63_lens_word_tick, l);
    l->rdy_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, z63_lens_rdy_tick, l);
    sio->kick[Z63_LENS_SIO] = z63_lens_kick;
    sio->kick_opaque[Z63_LENS_SIO] = l;
    l->rdy = false;
    z63_lens_set_rdy(l, true);
    z63_lens_power(l);
    error_report("Z63_LENS: a synthetic lens on serial instance %u, ready on "
                 "EXT_INT_%u, request on GPIO port 4 bit %u -- declared "
                 "replies, see nikon-z63-lens.h (-machine lens=on)",
                 Z63_LENS_SIO, Z63_LENS_RDY_LINE, Z63_LENS_REQ_BIT);
}

#endif /* HW_ARM_NIKON_Z63_LENS_H */
