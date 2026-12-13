/*
 * Nikon Z 6III -- 5-Axis IBIS / Body VR unit (BVRPRO, task 41) on SIO
 * instance 7 (HDMAC channels 4/5, 76-word 16-bit DMA frames).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Firmware evidence (nikon-z63-hdmac.h / live boot trace):
 *   - BVRPRO transfers 76-word 16-bit frames over SIO instance 7
 *     (0x0e700700 TX / 0x0e700704 RX) paired with HDMAC channels 4/5.
 *   - Observed host command header: word 0 = 0x0d0 (cmd), word 1 = 0x010 (sub).
 *   - Models 5-axis stabilization state (pitch/yaw/roll/X/Y), VR mode
 *     (off / normal / sport), sensor lock, and real SIO 7 clocking with
 *     deterministic status response header + QOM telemetry.
 */

#ifndef HW_ARM_NIKON_Z63_IBIS_H
#define HW_ARM_NIKON_Z63_IBIS_H

#define Z63_IBIS_SIO_INST   7
#define Z63_IBIS_FRAME_WORDS 76

typedef enum {
    Z63_IBIS_MODE_OFF = 0,
    Z63_IBIS_MODE_NORMAL = 1,
    Z63_IBIS_MODE_SPORT = 2,
} Z63IbisMode;

typedef struct Z63Ibis {
    Z63Sio *sio;
    QEMUTimer *timer;
    bool attached;
    bool power_on;
    bool locked;
    Z63IbisMode mode;
    int32_t pitch_um;
    int32_t yaw_um;
    int32_t roll_mdeg;
    int32_t shift_x_um;
    int32_t shift_y_um;
    unsigned word_idx;
    uint16_t last_cmd;
    uint16_t last_sub;
    uint64_t frames;
    uint64_t words;
} Z63Ibis;

static void z63_ibis_reset(Z63Ibis *b)
{
    if (!b) {
        return;
    }
    if (b->timer) {
        timer_del(b->timer);
    }
    b->power_on = b->attached;
    b->locked = false;
    b->mode = Z63_IBIS_MODE_NORMAL;
    b->pitch_um = b->yaw_um = b->roll_mdeg = 0;
    b->shift_x_um = b->shift_y_um = 0;
    b->word_idx = 0;
    b->last_cmd = 0;
    b->last_sub = 0;
    b->frames = 0;
    b->words = 0;
}

static uint16_t z63_ibis_word(void *opaque, unsigned inst, uint16_t out)
{
    Z63Ibis *b = opaque;
    unsigned idx = b->word_idx;
    uint16_t resp = 0;

    if (idx == 0) {
        b->last_cmd = out;
        /* Status word 0: bit 0 = ready, bit 1 = active, bit 2 = locked, bits 5:4 = mode */
        resp = (b->power_on ? 0x0001u : 0x0000u) |
               ((b->mode != Z63_IBIS_MODE_OFF && !b->locked) ? 0x0002u : 0x0000u) |
               (b->locked ? 0x0004u : 0x0000u) |
               (((uint16_t)b->mode & 3u) << 4);
    } else if (idx == 1) {
        b->last_sub = out;
        resp = 0x0010u; /* BVRPRO ACK */
    } else if (idx == 2) {
        resp = (uint16_t)(int16_t)b->shift_x_um;
    } else if (idx == 3) {
        resp = (uint16_t)(int16_t)b->shift_y_um;
    } else if (idx == 4) {
        resp = (uint16_t)(int16_t)b->roll_mdeg;
    } else if (idx == 5) {
        resp = (uint16_t)(int16_t)b->pitch_um;
    } else if (idx == 6) {
        resp = (uint16_t)(int16_t)b->yaw_um;
    }

    b->words++;
    b->word_idx++;
    if (b->word_idx >= Z63_IBIS_FRAME_WORDS) {
        b->word_idx = 0;
        b->frames++;
    }
    return resp;
}

static void z63_ibis_clock(void *opaque)
{
    Z63Ibis *b = opaque;
    z63_sio_clock(b->sio, Z63_IBIS_SIO_INST, Z63_SIO_FIFO, z63_ibis_word, b);
    if (b->sio->pio[Z63_IBIS_SIO_INST].active &&
        b->sio->pio[Z63_IBIS_SIO_INST].tx_queued &&
        !timer_pending(b->timer)) {
        timer_mod(b->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  Z63_SIO_SINK_NS);
    }
}

static void z63_ibis_kick(void *opaque, unsigned inst)
{
    Z63Ibis *b = opaque;
    unsigned words = b->sio->pio[inst].tx_queued;

    if (!timer_pending(b->timer)) {
        timer_mod(b->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  (int64_t)(words ? words : 1) * Z63_SIO_SINK_NS);
    }
}

static void z63_ibis_init(Z63Ibis *b, Z63Sio *sio, bool attach)
{
    memset(b, 0, sizeof(*b));
    b->sio = sio;
    if (!attach) {
        return;
    }
    b->attached = true;
    b->power_on = true;
    b->mode = Z63_IBIS_MODE_NORMAL;
    b->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, z63_ibis_clock, b);
    /* Override any default write-only sink on SIO 7 cleanly. */
    if (sio->sink_timer[Z63_IBIS_SIO_INST]) {
        timer_del(sio->sink_timer[Z63_IBIS_SIO_INST]);
        timer_free(sio->sink_timer[Z63_IBIS_SIO_INST]);
        sio->sink_timer[Z63_IBIS_SIO_INST] = NULL;
    }
    sio->kick[Z63_IBIS_SIO_INST] = z63_ibis_kick;
    sio->kick_opaque[Z63_IBIS_SIO_INST] = b;
    error_report("Z63_IBIS: 5-axis BVRPRO attached on serial instance %u "
                 "(HDMAC ch 4/5, 76-word frames, -machine ibis=on)",
                 Z63_IBIS_SIO_INST);
}

#endif /* HW_ARM_NIKON_Z63_IBIS_H */
