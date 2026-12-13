/*
 * DECLARED conditional LiveView AE metering & command-dial exposure controller
 * for Nikon Z6III (C2.00 firmware).
 *
 * Root cause (verified via decompilation + live GDB):
 *   1) Silicon 0x150d AE statistics DMA / AE DSP (0x4101e904 -> 0x41030e7c ->
 *      0x40d77c98 -> event 0x4180001 -> 0x4102b164 -> 0x40eac6a0) is not
 *      modeled at silicon ISP level (0x150c+0x20c=0xe0240048 masks bit 0x20 in
 *      LiveView), so the LiveView exposure publisher 0x40eac6a0 never refreshes
 *      the displayed exposure store items:
 *        - 0x4002008 (0xa03f1cfb0, {denom=192, Tv*192}) shutter speed
 *        - 0x2003    (0xa03f1cf94, {denom=192, Av*192}) aperture
 *        - 0x2009    (0xa03f1cfb8, {denom=192, Sv*192}) ISO
 *      As a result, cold-boot LiveView leaves 0xa035d7540=0 (blank bar), then
 *      locks at the dark fallback (30"/8" + ISO 2500/12800), and user edits to
 *      0x7000205 (shutter) / 0x7000208 (aperture) / 0x7000203 (ISO) or command
 *      dials (0xa03367e30 ROTSW0/1) never reflect on the LiveView OSD.
 *
 * When -machine ae-meter-model=on (default), this conditional model runs ONLY
 * when ALL real preconditions hold:
 *   1) ae-meter-model=on (turning it off cleanly disables the model for
 *      --inject-fail red->green verification);
 *   2) Firmware is actively in LiveView (0xa03d8221c == 2, not menu/playback);
 *   3) Real Bayer sensor mean luminance is read from z9lab's statistics_means
 *      (computed from the loaded NZ9RAW1 / sensor-image Bayer pixels).
 *
 * Scene EV is physically derived from the real Bayer luminance (18% linear
 * mid-gray = 737/4095 -> EV100 = 10.0), and M/S/A/P exposure + command dials
 * (ROTSW0/1 when no modifier key is held) + touch edits (0x7000205) + Auto/
 * Manual ISO (0x2080 / 0x7000203) are published into the firmware's central
 * exposure store and UI cache.
 */

#ifndef HW_ARM_NIKON_Z63_AE_H
#define HW_ARM_NIKON_Z63_AE_H

#include <math.h>

/* Firmware C2.00 central store DRAM addresses (resolved via FUN_41006608/66f0) */
#define Z63_AE_LV_STATE_ADDR     0xa03d8221cULL /* uint32: 2 = LiveView */
#define Z63_AE_OSD_SHOW_ADDR     0xa035d7540ULL
/* Central-store visibility items read by FUN_406d9cb4/406da468 via FUN_41006608
 * (table 0x440d9848/0x440beb48): 0x270a -> 0xa03f1d944, 0x270b -> 0xa03f1d948. */
#define Z63_AE_STORE_270A_ADDR   0xa03f1d944ULL /* uint32: 1 = show bottom exposure bar */
#define Z63_AE_STORE_270B_ADDR   0xa03f1d948ULL /* uint32: 1 = show alt exposure bar */
#define Z63_AE_UI_DIRTY_ADDR     0xa035d7370ULL /* uint32: 0x3e00 = tv+ap+iso dirty */ /* uint8: 1 = show exposure bar */
#define Z63_AE_SHUTTER_DISP_ADDR 0xa03f1cfb0ULL /* 0x4002008: {u32 192, i32 Tv*192} */
#define Z63_AE_ISO_DISP_ADDR     0xa03f1cfb8ULL /* 0x2009:    {u32 192, i32 Sv*192} */
#define Z63_AE_AP_DISP_ADDR      0xa03f1cf94ULL /* 0x2003:    {u32 192, i32 Av*192} */
#define Z63_AE_MODE_ADDR         0xa03f1d038ULL /* 0x2023: 0x1d=P,1e=S,1f=A,20=M,21=AUTO */
#define Z63_AE_AUTO_ISO_ADDR     0xa03f1d1b8ULL /* 0x2080: 1=Auto ISO, 0=Manual */
#define Z63_AE_SHUTTER_SET_ADDR  0xa03f05404ULL /* 0x7000205: i32 Tv*24 */
#define Z63_AE_AP_SET_ADDR       0xa03f05410ULL /* 0x7000208: i32 Av*24 */
#define Z63_AE_ISO_SET_ADDR      0xa03f053fcULL /* 0x7000203: i32 manual ISO */
#define Z63_AE_ISO_MAN_ADDR      0xa03f1cfccULL /* 0x200d:    {u32 192, i32 manual Sv*192} */
#define Z63_AE_UI_TV1_ADDR       0xa0292d928ULL /* UI render cache 0x4002008 {6, Tv*6} */
#define Z63_AE_UI_TV2_ADDR       0xa0292d930ULL /* UI render cache 0x4002008 alt {6, Tv*6} */
#define Z63_AE_UI_AP_ADDR        0xa0292d940ULL /* UI render cache 0x2003 {6, Av*6} */
#define Z63_AE_UI_ISO_ADDR       0xa0292d960ULL /* UI render cache 0x2009 {6, Sv*6} */
#define Z63_AE_UI_ISO_MAN_ADDR   0xa0292d968ULL /* UI render cache 0x200d {6, Sv*6} */
/* 4KB central-store page containing both 0x2009 (0xa03f1cfb8) and 0x200d
 * (0xa03f1cfcc) for synchronous zero-race Video dark-AE write clamping. */
#define Z63_AE_CSTORE_PAGE_ADDR  0xa03f1c000ULL
#define Z63_AE_CSTORE_PAGE_SIZE  0x1000ULL
#define Z63_AE_CSTORE_2009_OFF   0xfb8ULL
#define Z63_AE_CSTORE_200D_OFF   0xfccULL
/* Rear LCD LiveView widget table (FUN_406e4f60 -> 0xa0296fad0, 0x41e * 0x68) */
#define Z63_AE_LV_WTBL_ADDR      0xa0296fad0ULL
#define Z63_AE_LV_WTBL_COUNT     0x41eU
#define Z63_AE_LV_WTBL_STRIDE    0x68ULL
#define Z63_AE_LV_WAKE_FLAG      0xa0405b578ULL /* uint32: toggle wakes periodic redraw */
#define Z63_AE_LV_FULL_REDRAW    0xa0405b57cULL /* uint8:  1 = full widget-table redraw */
#define Z63_AE_LV_BLINK_MASK     0xa0405b2d8ULL /* uint64: bit 9 triggers 0xa0405afa8 bit 4 */
#define Z63_AE_LV_BLINK_PHASE    0xa0405b4e0ULL /* uint8:  non-zero phase */
#define Z63_AE_LV_BLINK_CNT      0xa0405b4ecULL /* uint32: == 5 fires 0xa0405afa8 bit 4 */
#define Z63_AE_LV_Q_COUNT        0xa0405b580ULL /* uint32: dirty widget queue count */
#define Z63_AE_LV_Q_ARRAY        0xa0405b584ULL /* uint32[0x7f]: dirty widget indices */
#define Z63_AE_MAX_WIDGETS       16
#define Z63_AE_ROTSW_ADDR        0xa03367e30ULL /* {i32 main_total, i32 sub_total} */

#define Z63_AE_MODE_P            0x1d
#define Z63_AE_MODE_S            0x1e
#define Z63_AE_MODE_A            0x1f
#define Z63_AE_MODE_M            0x20
#define Z63_AE_MODE_AUTO         0x21

/* S41 real-camera calibration causal switch: set Z63_DISABLE_S41_CAL_FIX=1 to
 * revert all 4 S41 real-camera calibrations (temp ADC 535->400, AE 0x21 AUTO,
 * Z-mount kind=2 double-buffer, AF single-point green & 5-state GUI box). */
static inline bool z63_s41_cal_enabled(void)
{
    const char *e = getenv("Z63_DISABLE_S41_CAL_FIX");
    return !(e && e[0] && e[0] != '0');
}

static inline bool z63_ae_mode_supported(uint32_t mode)
{
    uint32_t max_mode = z63_s41_cal_enabled() ? Z63_AE_MODE_AUTO : Z63_AE_MODE_M;
    return mode >= Z63_AE_MODE_P && mode <= max_mode;
}

/* 4KB firmware AE metering brightness (Bv) table page (FUN_40d991e8 writes
 * 21 {u32 192, i32 Bv*192} slots read by capture AE FUN_40d99bc4 and LV AE
 * FUN_40d99cf0). Unmodeled 0x150d AE stats cause FUN_40d991e8 to spiral Bv
 * toward -14 EV so capture Tv drops past 1.0s and triggers Long Exposure NR
 * mechanical-shutter dark-frame fallback even in d6=ES mode (BUG-S39-03). */
#define Z63_AE_BV_PAGE_ADDR       0xa03664000ULL
#define Z63_AE_BV_PAGE_SIZE       0x1000ULL
#define Z63_AE_BV_SLOT_MIN        0x380ULL
#define Z63_AE_BV_SLOT_MAX        0x448ULL

/* 4KB EXPEED switch-service page containing the single-slot MCU dial delta
 * buffer written by FUN_40d2b648 (0xa03367dbc/dc0) and the cumulative ROTSW0/1
 * totals updated by task FUN_40d2ad60 (0xa03367e30/e34). Under MTTCG host load,
 * STM32's follow-up zero-delta family 2 kind 1 frame arrives on real-time
 * QEMU_CLOCK_VIRTUAL (~8ms) and overwrites 0xa03367dbc=0 before slow TCG A53
 * task FUN_40d2ad60 wakes up, silently dropping dial detents in release-mode +
 * dial combos (BUG-S39-05). */
#define Z63_AE_DIAL_PAGE_ADDR     0xa03367000ULL
#define Z63_AE_DIAL_PAGE_SIZE     0x1000ULL
#define Z63_AE_DIAL_IN_MAIN_OFF   0xdbcULL /* i32: FUN_40d2b648 main dial delta */
#define Z63_AE_DIAL_IN_SUB_OFF    0xdc0ULL /* i32: FUN_40d2b648 sub dial delta */
#define Z63_AE_DIAL_ROT_MAIN_OFF  0xe30ULL /* i32: FUN_40d2ad60 ROTSW0 total */
#define Z63_AE_DIAL_ROT_SUB_OFF   0xe34ULL /* i32: FUN_40d2ad60 ROTSW1 total */

/* LiveView UI combo-key lock & 0x400270a subscriber handshake state
 * (Photo LV entry sets bit 7=0x80 of _DAT_a02823f20; 0x400270a 0->1 subscriber
 * decomp_40c00000:253558 checks (0x400270a==1 && (DAT_a03389bc3 & 1)==0), sets
 * DAT_a03389bc3=1 and dispatches 0x2000006 -> FUN_40d428e8(1) ->
 * DAT_a03385cfc=1 + FUN_40d4245c(0x80, 0) clearing bit 7 and
 * DAT_a03385d1c/d1d/d1e). Raw DRAM publication of 0x400270a=1 bypassed the
 * subscriber and left bit 0x80 latched, suppressing release-mode+dial and
 * other hold combos from cold boot (BUG-S39-05). */
#define Z63_AE_UI_LOCK_FLAGS_ADDR 0xa02823f20ULL /* uint32: bit 7 (0x80) = LV AE pending */
#define Z63_AE_LV_270A_ACK_ADDR   0xa03389bc3ULL /* uint8:  1 = 0x400270a ready handled */
#define Z63_AE_LV_KEY_READY_ADDR  0xa03385cfcULL /* uint8:  1 = FUN_40d428e8(1) ready */
#define Z63_AE_LV_KEY_DEFER0_ADDR 0xa03385d1cULL /* uint8:  deferred key state 0 */
#define Z63_AE_LV_KEY_DEFER1_ADDR 0xa03385d1dULL /* uint8:  deferred key state 1 */
#define Z63_AE_LV_KEY_DEFER2_ADDR 0xa03385d1eULL /* uint8:  deferred key state 2 */

/* 21 whitelisted {u32 192, i32 Bv*192} offsets inside Z63_AE_BV_PAGE_ADDR
 * (excludes scalar 0x3f8/0x410 and uninitialized 0x448). */
static const uint16_t z63_ae_bv_slots[] = {
    0x380, 0x388, 0x390, 0x398, /* Photo still capture Bv (FUN_40d99bc4(0)) */
    0x3a0, 0x3a8, 0x3b0, 0x3b8, /* Video capture Bv       (FUN_40d99bc4(1)) */
    0x3c0, 0x3c8, 0x3d0, 0x3d8, /* Alt capture Bv         (FUN_40d99bc4(2)) */
    0x3f0, 0x400, 0x408, 0x418, 0x420, /* Active Bv mirrors */
    0x428, 0x430, 0x438, 0x440, /* LiveView Bv            (FUN_40d99cf0) */
};

static inline double z63_ae_scene_ev100_from_mean(double mean)
{
    double ev100 = (mean < 1.0) ? -2.0 : (10.0 + log2(mean / 737.0));
    if (ev100 < -4.0) {
        ev100 = -4.0;
    }
    if (ev100 > 18.0) {
        ev100 = 18.0;
    }
    return ev100;
}

static inline int32_t z63_ae_bv192_from_ev100(double scene_ev100)
{
    /* APEX: Ev100 = Bv + Sv(ISO 100 = 5.0) => Bv = Ev100 - 5.0 */
    return (int32_t)llround((scene_ev100 - 5.0) * 192.0);
}

static inline int32_t z63_ae_clamp_dial_i64(int64_t val)
{
    if (val > 64) {
        return 64;
    }
    if (val < -64) {
        return -64;
    }
    return (int32_t)val;
}

static inline void z63_ae_sync_bv_page(MemoryRegion *dram, hwaddr dram_off,
                                       uint8_t *page, int32_t bv192,
                                       hwaddr addr, unsigned size)
{
    uint32_t bv_u32 = (uint32_t)bv192;
    for (size_t i = 0; i < ARRAY_SIZE(z63_ae_bv_slots); i++) {
        hwaddr off = z63_ae_bv_slots[i];
        if (size != 0 && (addr >= off + 8 || addr + size <= off)) {
            continue;
        }
        if (ldl_le_p(page + off) == 192u &&
            ldl_le_p(page + off + 4) != bv_u32) {
            stl_le_p(page + off + 4, bv_u32);
            if (dram) {
                memory_region_set_dirty(dram, dram_off + off + 4, 4);
            }
        }
    }
}

/* Complete the firmware 0x400270a (0 -> 1) subscriber handshake when raw DRAM
 * publication set 0x400270a=1 without notifying decomp_40c00000:253558
 * (BUG-S39-05). Mirrors FUN_40d428e8(1) + FUN_40d4245c(0x80, 0) once per
 * Photo LiveView entry while 0x400270a==1 and bit 0x80 is still latched. */
static inline void z63_ae_sync_lv_270a_unlock(void)
{
    uint32_t s270a = 0, f20 = 0;
    uint8_t bc3 = 0;
    cpu_physical_memory_read(Z63_AE_STORE_270A_ADDR, &s270a, 4);
    if (le32_to_cpu(s270a) != 1u) {
        return;
    }
    cpu_physical_memory_read(Z63_AE_LV_270A_ACK_ADDR, &bc3, 1);
    if ((bc3 & 1u) != 0) {
        return;
    }
    cpu_physical_memory_read(Z63_AE_UI_LOCK_FLAGS_ADDR, &f20, 4);
    uint32_t f20_host = le32_to_cpu(f20);
    if ((f20_host & 0x80u) == 0) {
        return;
    }
    f20 = cpu_to_le32(f20_host & ~0x80u);
    uint8_t zero = 0, one = 1;
    cpu_physical_memory_write(Z63_AE_UI_LOCK_FLAGS_ADDR, &f20, 4);
    cpu_physical_memory_write(Z63_AE_LV_KEY_DEFER0_ADDR, &zero, 1);
    cpu_physical_memory_write(Z63_AE_LV_KEY_DEFER1_ADDR, &zero, 1);
    cpu_physical_memory_write(Z63_AE_LV_KEY_DEFER2_ADDR, &zero, 1);
    cpu_physical_memory_write(Z63_AE_LV_KEY_READY_ADDR, &one, 1);
    cpu_physical_memory_write(Z63_AE_LV_270A_ACK_ADDR, &one, 1);
}

typedef struct Z63AeState {
    bool enabled;                /* -machine ae-meter-model= (DECLARED) */
    bool initialized;            /* first LiveView exposure seeded */
    int32_t last_rot_main;       /* last observed ROTSW0 total */
    int32_t last_rot_sub;        /* last observed ROTSW1 total */
    int32_t pending_dial_main;   /* unconsumed FUN_40d2b648 main-dial delta */
    int32_t pending_dial_sub;    /* unconsumed FUN_40d2b648 sub-dial delta */
    bool rot_synced;
    int32_t tv24;                /* current shutter Tv * 24 (1/3 stop = 8) */
    int32_t av24;                /* current aperture Av * 24 (1/3 stop = 8) */
    int32_t sv192;               /* current ISO Sv * 192 (ISO100 = 960) */
    int32_t last_touch_tv24;     /* last observed 0x7000205 for touch sync */
    int32_t last_iso_set;        /* last observed 0x7000203 */
    uint32_t last_mode;
    uint32_t updates;
    bool wtbl_scanned;
    unsigned n_tv_w, n_ap_w, n_iso_w, n_vid_iso_w;
    uint32_t tv_w_idx[Z63_AE_MAX_WIDGETS];
    hwaddr tv_w_entry[Z63_AE_MAX_WIDGETS];
    hwaddr tv_w_val[Z63_AE_MAX_WIDGETS];
    uint32_t ap_w_idx[Z63_AE_MAX_WIDGETS];
    hwaddr ap_w_entry[Z63_AE_MAX_WIDGETS];
    hwaddr ap_w_val[Z63_AE_MAX_WIDGETS];
    uint32_t iso_w_idx[Z63_AE_MAX_WIDGETS];
    hwaddr iso_w_entry[Z63_AE_MAX_WIDGETS];
    hwaddr iso_w_val[Z63_AE_MAX_WIDGETS];
    uint32_t vid_iso_w_idx[Z63_AE_MAX_WIDGETS];
    hwaddr vid_iso_w_entry[Z63_AE_MAX_WIDGETS];
    hwaddr vid_iso_w_val[Z63_AE_MAX_WIDGETS];
    bool prev_in_video;
    bool vid_iso_redraw_pending;
    int64_t last_vid_kick_ms;
    int32_t last_pub_tv192, last_pub_av192, last_pub_sv192;
    bool pub_valid;
    bool iso_was_held;
    uint8_t iso_grace_ticks;
    uint8_t kick_budget;
    uint8_t osd_init_guard;
    bool cold_boot_done;
    bool widgets_pending;
    int32_t iso_pre_man_sv192;
    int32_t user_base_sv192;
    int64_t next_full_tick_ms;
    int64_t clamp_boost_until_ms;
    QEMUTimer *timer;
} Z63AeState;

static void z63_ae_reset(Z63AeState *ae)
{
    bool enabled = ae->enabled;
    QEMUTimer *timer = ae->timer;
    memset(ae, 0, sizeof(*ae));
    ae->enabled = enabled;
    ae->timer = timer;
    if (ae->timer) {
        if (ae->enabled) {
            timer_mod(ae->timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 500);
        } else {
            timer_del(ae->timer);
        }
    }
}

static int32_t z63_ae_quant8(double val24, int32_t lo, int32_t hi)
{
    int32_t q = (int32_t)llround(val24 / 8.0) * 8;
    if (q < lo) {
        q = lo;
    }
    if (q > hi) {
        q = hi;
    }
    return q;
}

/* Convert firmware 0x7000203 (ISO setting) to Sv * 192 (ISO 100 = 5 * 192 = 960).
 * In Nikon Z6III store, 0x7000203 = 0 is ISO 100 (or 1/3-stop steps above ISO 100
 * when positive, e.g. step * 64 in 192-scale; if > 64 treat as Sv*24). */
static int32_t z63_ae_iso_set_to_sv192(int32_t iso_set)
{
    int32_t sv192;
    if (iso_set < 0) {
        /* Lo 0.3..1.0 below ISO 100 */
        sv192 = 960 + iso_set * 64;
    } else if (iso_set <= 40) {
        /* 1/3-stop index above ISO 100: 0=100, 3=200, 6=400, 9=800, ... */
        sv192 = 960 + iso_set * 64;
    } else {
        /* Direct Sv*24 encoding fallback */
        sv192 = iso_set * 8;
    }
    if (sv192 < 768) {
        sv192 = 768;   /* ISO 50 */
    }
    if (sv192 > 2688) {
        sv192 = 2688;  /* ISO 51200 */
    }
    return sv192;
}

/* Read the MCU photo/video lever directly from I2C expander 0x23 bit 10
 * (active-low: bit cleared == video lever). Keeps AE logic independent of
 * nikon-z63-mcukeys.h edits. */
static bool z63_ae_is_video_lever(const Z63Stm32 *m)
{
    for (unsigned i = 0; i < ARRAY_SIZE(m->i2c_dev); i++) {
        const struct Z63Stm32I2cDev *d = &m->i2c_dev[i];
        if (d->expander && d->addr == 0x23) {
            return !(d->inputs & (1u << 10));
        }
    }
    return false;
}

static void z63_ae_write_pair(hwaddr addr, int32_t num192)
{
    uint32_t pair[2] = { 192u, (uint32_t)num192 };
    cpu_physical_memory_write(addr, pair, sizeof(pair));
}

static void z63_ae_write_pair6(hwaddr addr, int32_t num192)
{
    uint32_t pair[2] = { 6u, (uint32_t)((num192 * 6) / 192) };
    cpu_physical_memory_write(addr, pair, sizeof(pair));
}

static void z63_ae_scan_lv_widgets(Z63AeState *ae)
{
    if (ae->wtbl_scanned) {
        return;
    }
    ae->n_tv_w = ae->n_ap_w = ae->n_iso_w = ae->n_vid_iso_w = 0;
    for (unsigned i = 0; i < Z63_AE_LV_WTBL_COUNT; i++) {
        hwaddr ent = Z63_AE_LV_WTBL_ADDR + (hwaddr)i * Z63_AE_LV_WTBL_STRIDE;
        uint32_t hdr[4] = { 0 };
        cpu_physical_memory_read(ent, hdr, sizeof(hdr));
        uint32_t item = hdr[0];
        if (item != 0x4002008u && item != 0x2015u &&
            item != 0x2003u && item != 0x2004u &&
            item != 0x2009u && item != 0x200du) {
            continue;
        }
        if (hdr[3] != 2u) {
            continue;
        }
        uint64_t desc_ptr = 0, val_ptr = 0;
        cpu_physical_memory_read(ent + 0x18, &desc_ptr, 8);
        if (desc_ptr < 0xa00000000ULL || desc_ptr >= 0xb00000000ULL) {
            continue;
        }
        cpu_physical_memory_read(desc_ptr + 8, &val_ptr, 8);
        if (val_ptr < 0xa00000000ULL || val_ptr >= 0xb00000000ULL) {
            continue;
        }
        if ((item == 0x4002008u || item == 0x2015u) && ae->n_tv_w < Z63_AE_MAX_WIDGETS) {
            ae->tv_w_idx[ae->n_tv_w] = i;
            ae->tv_w_entry[ae->n_tv_w] = ent;
            ae->tv_w_val[ae->n_tv_w++] = val_ptr;
        } else if ((item == 0x2003u || item == 0x2004u) && ae->n_ap_w < Z63_AE_MAX_WIDGETS) {
            ae->ap_w_idx[ae->n_ap_w] = i;
            ae->ap_w_entry[ae->n_ap_w] = ent;
            ae->ap_w_val[ae->n_ap_w++] = val_ptr;
        } else if (item == 0x2009u && ae->n_iso_w < Z63_AE_MAX_WIDGETS) {
            ae->iso_w_idx[ae->n_iso_w] = i;
            ae->iso_w_entry[ae->n_iso_w] = ent;
            ae->iso_w_val[ae->n_iso_w++] = val_ptr;
        } else if (item == 0x200du && ae->n_vid_iso_w < Z63_AE_MAX_WIDGETS) {
            ae->vid_iso_w_idx[ae->n_vid_iso_w] = i;
            ae->vid_iso_w_entry[ae->n_vid_iso_w] = ent;
            ae->vid_iso_w_val[ae->n_vid_iso_w++] = val_ptr;
        }
    }
    if (ae->n_tv_w > 0 && ae->n_ap_w > 0 && ae->n_iso_w > 0) {
        ae->wtbl_scanned = true;
    }
}

static bool z63_ae_enqueue_widget(uint32_t idx, hwaddr entry, hwaddr val_ptr,
                                  int32_t num192, bool force, bool *pushed)
{
    uint32_t cur[2] = { 0, 0 };
    cpu_physical_memory_read(val_ptr, cur, sizeof(cur));
    if (!force && cur[0] == 192u && (int32_t)cur[1] == num192) {
        return true;
    }
    uint32_t q = 0;
    cpu_physical_memory_read(Z63_AE_LV_Q_COUNT, &q, 4);
    bool already = false;
    uint32_t check_n = (q < 0x70u) ? q : 0x70u;
    for (uint32_t k = 0; k < check_n; k++) {
        uint32_t existing = 0;
        cpu_physical_memory_read(Z63_AE_LV_Q_ARRAY + (hwaddr)k * 4, &existing, 4);
        if (existing == idx) {
            already = true;
            break;
        }
    }
    if (!already && q >= 0x70u) {
        return false; /* queue full: leave val_ptr untouched so next tick retries */
    }
    z63_ae_write_pair(val_ptr, num192);
    uint8_t one = 1;
    cpu_physical_memory_write(entry + 0x29, &one, 1);
    if (!already) {
        cpu_physical_memory_write(Z63_AE_LV_Q_ARRAY + (hwaddr)q * 4, &idx, 4);
        q++;
        cpu_physical_memory_write(Z63_AE_LV_Q_COUNT, &q, 4);
        *pushed = true;
    }
    return true;
}

static bool z63_ae_update_lv_widgets(Z63AeState *ae, int32_t tv192,
                                     int32_t av192, int32_t sv192, bool force,
                                     bool in_video)
{
    z63_ae_scan_lv_widgets(ae);
    if (!ae->wtbl_scanned) {
        return false;
    }
    bool pushed = false;
    bool all_ok = true;
    for (unsigned i = 0; i < ae->n_tv_w; i++) {
        if (!z63_ae_enqueue_widget(ae->tv_w_idx[i], ae->tv_w_entry[i],
                                   ae->tv_w_val[i], tv192, force, &pushed)) {
            all_ok = false;
        }
    }
    for (unsigned i = 0; i < ae->n_ap_w; i++) {
        if (!z63_ae_enqueue_widget(ae->ap_w_idx[i], ae->ap_w_entry[i],
                                   ae->ap_w_val[i], av192, force, &pushed)) {
            all_ok = false;
        }
    }
    for (unsigned i = 0; i < ae->n_iso_w; i++) {
        if (!z63_ae_enqueue_widget(ae->iso_w_idx[i], ae->iso_w_entry[i],
                                   ae->iso_w_val[i], sv192, force, &pushed)) {
            all_ok = false;
        }
    }
    if (in_video) {
        for (unsigned i = 0; i < ae->n_vid_iso_w; i++) {
            if (!z63_ae_enqueue_widget(ae->vid_iso_w_idx[i],
                                       ae->vid_iso_w_entry[i],
                                       ae->vid_iso_w_val[i],
                                       sv192, force, &pushed)) {
                all_ok = false;
            }
        }
    }
    if (force) {
        uint8_t full = 1;
        cpu_physical_memory_write(Z63_AE_LV_FULL_REDRAW, &full, 1);
        pushed = true;
    }
    uint32_t q_pending = 0;
    cpu_physical_memory_read(Z63_AE_LV_Q_COUNT, &q_pending, 4);
    if (pushed || q_pending > 0 || !ae->pub_valid ||
        tv192 != ae->last_pub_tv192 || av192 != ae->last_pub_av192 ||
        sv192 != ae->last_pub_sv192) {
        uint32_t wake = 0;
        cpu_physical_memory_read(Z63_AE_LV_WAKE_FLAG, &wake, 4);
        wake ^= 1u;
        cpu_physical_memory_write(Z63_AE_LV_WAKE_FLAG, &wake, 4);
        /* Keep the native 500ms blink-timer hook (decomp_40200000:831144) armed
         * until the firmware drains dirty queue 0xa0405b584 to 0. */
        uint64_t bmask = 0;
        cpu_physical_memory_read(Z63_AE_LV_BLINK_MASK, &bmask, 8);
        bmask |= (1ULL << 9) | (1ULL << 63); /* keep timer alive when bit 9 clears */
        cpu_physical_memory_write(Z63_AE_LV_BLINK_MASK, &bmask, 8);
        uint8_t bphase = 1;
        uint32_t bcnt = 5;
        cpu_physical_memory_write(Z63_AE_LV_BLINK_PHASE, &bphase, 1);
        cpu_physical_memory_write(Z63_AE_LV_BLINK_CNT, &bcnt, 4);
        if (all_ok) {
            ae->last_pub_tv192 = tv192;
            ae->last_pub_av192 = av192;
            ae->last_pub_sv192 = sv192;
            ae->pub_valid = true;
        }
    }
    return all_ok;
}

/* Re-arm the native 500ms blink-timer drainer if dirty widgets are still queued
 * (prevents phase=0 incrementing BLINK_CNT past 5 and stalling qcnt > 0). */
static bool z63_ae_kick_pending_queue(void)
{
    uint32_t q_pending = 0;
    cpu_physical_memory_read(Z63_AE_LV_Q_COUNT, &q_pending, 4);
    if (q_pending == 0) {
        return false;
    }
    uint32_t wake = 0;
    cpu_physical_memory_read(Z63_AE_LV_WAKE_FLAG, &wake, 4);
    wake ^= 1u;
    cpu_physical_memory_write(Z63_AE_LV_WAKE_FLAG, &wake, 4);
    uint64_t bmask = 0;
    cpu_physical_memory_read(Z63_AE_LV_BLINK_MASK, &bmask, 8);
    bmask |= (1ULL << 9) | (1ULL << 63);
    cpu_physical_memory_write(Z63_AE_LV_BLINK_MASK, &bmask, 8);
    uint8_t bphase = 1;
    uint32_t bcnt = 5;
    cpu_physical_memory_write(Z63_AE_LV_BLINK_PHASE, &bphase, 1);
    cpu_physical_memory_write(Z63_AE_LV_BLINK_CNT, &bcnt, 4);
    return true;
}

/* Clamp the Video LiveView 0x200d ISO widget (idx=15, val_ptr=0xa0405aa70) and
 * 0x2009 ISO widgets in place so firmware dark-frame AE (FUN_40eabfe8) never
 * flickers the Video bottom bar between ISO 100 and ISO 20000. Only triggers a
 * rate-limited widget redraw when the dirty queue is empty (q_pending == 0) so
 * Video i-menu open/exit is never flooded with queued LV redraws. */
static void z63_ae_clamp_video_iso_widgets(Z63AeState *ae, int32_t clamp_sv,
                                           int64_t now_ms, bool store_clobbered)
{
    if (!ae->wtbl_scanned) {
        z63_ae_scan_lv_widgets(ae);
        if (!ae->wtbl_scanned) {
            return;
        }
    }
    bool clobbered = store_clobbered;
    for (unsigned i = 0; i < ae->n_vid_iso_w; i++) {
        uint32_t cur[2] = { 0, 0 };
        cpu_physical_memory_read(ae->vid_iso_w_val[i], cur, sizeof(cur));
        if (cur[0] == 192u && (int32_t)cur[1] != clamp_sv) {
            z63_ae_write_pair(ae->vid_iso_w_val[i], clamp_sv);
            clobbered = true;
        }
    }
    for (unsigned i = 0; i < ae->n_iso_w; i++) {
        uint32_t cur[2] = { 0, 0 };
        cpu_physical_memory_read(ae->iso_w_val[i], cur, sizeof(cur));
        if (cur[0] == 192u && (int32_t)cur[1] != clamp_sv) {
            z63_ae_write_pair(ae->iso_w_val[i], clamp_sv);
            clobbered = true;
        }
    }
    if (clobbered) {
        ae->vid_iso_redraw_pending = true;
    }
    if (!ae->vid_iso_redraw_pending) {
        return;
    }
    /* Rate-limit UI kick and never enqueue while dirty queue is non-empty
     * (e.g. while Video i-menu is open and not draining LV widget queue).
     * Keep vid_iso_redraw_pending latched until enqueue+wake actually runs. */
    uint32_t q_pending = 0;
    cpu_physical_memory_read(Z63_AE_LV_Q_COUNT, &q_pending, 4);
    if (q_pending == 0 && (now_ms - ae->last_vid_kick_ms) >= 30) {
        bool pushed = false;
        for (unsigned i = 0; i < ae->n_vid_iso_w; i++) {
            z63_ae_enqueue_widget(ae->vid_iso_w_idx[i],
                                  ae->vid_iso_w_entry[i],
                                  ae->vid_iso_w_val[i],
                                  clamp_sv, true, &pushed);
        }
        if (pushed) {
            uint32_t wake = 0;
            cpu_physical_memory_read(Z63_AE_LV_WAKE_FLAG, &wake, 4);
            wake ^= 1u;
            cpu_physical_memory_write(Z63_AE_LV_WAKE_FLAG, &wake, 4);
            ae->last_vid_kick_ms = now_ms;
            ae->vid_iso_redraw_pending = false;
        }
    }
}

#endif /* HW_ARM_NIKON_Z63_AE_H */
