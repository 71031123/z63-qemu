/*
 * Nikon Z 6III -- Top Hotshoe i-TTL Speedlight State Machine (SbMng / SbCtl).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Models the Nikon 5-pin i-TTL hotshoe interface (X-sync, READY, CLK, DATA,
 * MONITOR) corresponding to STM32 MCU SbMng/SbCtl service and EXPEED flash
 * mode control (0x407ea708: NORMAL / RED_EYE / REAR / FP_HSS):
 *   - Attach/detach speedlight (default detached for zero-regression)
 *   - Capacitor ready state, TTL compensation (-3.0..+3.0 EV in 0.1 EV steps)
 *   - i-TTL monitor pre-flash metering & main flash X-sync firing (auto-linked
 *     to STM32 mechanical shutter actuation or QMP hotshoe-cmd).
 */

#ifndef HW_ARM_NIKON_Z63_HOTSHOE_H
#define HW_ARM_NIKON_Z63_HOTSHOE_H

typedef enum {
    Z63_FLASH_DETACHED = 0,
    Z63_FLASH_CHARGING,
    Z63_FLASH_READY,
    Z63_FLASH_PREFLASH,
    Z63_FLASH_FIRED,
} Z63HotshoeState;

typedef enum {
    Z63_SYNC_FRONT = 0,
    Z63_SYNC_REAR = 1,
    Z63_SYNC_FP_HSS = 2,
    Z63_SYNC_RED_EYE = 3,
} Z63FlashSyncMode;

typedef struct Z63Hotshoe {
    bool attached;
    bool ready_pin;
    bool xsync_pin;
    Z63HotshoeState state;
    Z63FlashSyncMode sync_mode;
    char model[32];
    int32_t ttl_comp_ev10;      /* -30..+30 (-3.0..+3.0 EV) */
    uint32_t guide_number;      /* e.g., 34 (SB-5000) */
    uint32_t last_power_permille;
    uint64_t preflashes;
    uint64_t main_flashes;
    uint64_t ttl_exchanges;
    int64_t last_sync_ns;
} Z63Hotshoe;

static void z63_hotshoe_reset(Z63Hotshoe *f)
{
    if (!f) {
        return;
    }
    bool att = f->attached;
    char saved_model[32];
    memcpy(saved_model, f->model, sizeof(saved_model));
    memset(f, 0, sizeof(*f));
    f->attached = att;
    f->guide_number = 34;
    if (saved_model[0]) {
        g_strlcpy(f->model, saved_model, sizeof(f->model));
    } else {
        g_strlcpy(f->model, "SB-5000", sizeof(f->model));
    }
    f->state = att ? Z63_FLASH_READY : Z63_FLASH_DETACHED;
    f->ready_pin = att;
}

static void z63_hotshoe_init(Z63Hotshoe *f)
{
    memset(f, 0, sizeof(*f));
    g_strlcpy(f->model, "SB-5000", sizeof(f->model));
    f->guide_number = 34;
    f->state = Z63_FLASH_DETACHED;
}

static bool z63_hotshoe_preflash(Z63Hotshoe *f)
{
    if (!f->attached || !f->ready_pin) {
        return false;
    }
    f->state = Z63_FLASH_PREFLASH;
    f->preflashes++;
    f->ttl_exchanges++;
    /* Compute deterministic i-TTL main-flash power from TTL comp */
    int32_t p = 500 + f->ttl_comp_ev10 * 15;
    if (p < 8) {
        p = 8;
    }
    if (p > 1000) {
        p = 1000;
    }
    f->last_power_permille = (uint32_t)p;
    return true;
}

static bool z63_hotshoe_fire(Z63Hotshoe *f)
{
    if (!f->attached || !f->ready_pin) {
        return false;
    }
    if (f->state != Z63_FLASH_PREFLASH) {
        z63_hotshoe_preflash(f);
    }
    f->xsync_pin = true;
    f->state = Z63_FLASH_FIRED;
    f->main_flashes++;
    f->last_sync_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    f->xsync_pin = false;
    /* Immediate ready in virtual test mode; caller can set charging if desired */
    f->state = Z63_FLASH_READY;
    return true;
}

#endif /* HW_ARM_NIKON_Z63_HOTSHOE_H */
