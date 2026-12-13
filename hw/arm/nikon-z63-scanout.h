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
 *   0x1200 & 3    output command/status; 3 is running (nikon-z63-display.h,
 *                 z63_disp_command)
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
 *   0x2500/0x2504 + 8*s   format 6: the slot's alpha-plane address
 *   0x25c0+4*s    format 6: the alpha plane's byte stride
 *   0x2864/0x2868/0x286c  format 6: the YUV -> RGB matrix, one row a word
 *
 * Format 6 is the one this body's GUI uses (and the Z 9's): a 4:2:2
 * surface, bytes Y0 Y1 U V for each pixel pair, with a separate one-byte
 * alpha plane. ../z9-qemu (engine1548_scanout_fetch, WonderLantern,
 * GPL-2.0-or-later) decodes it so and is the reference for what follows;
 * re-checked against this image's own frame: the GUI clears the colour
 * plane with 0x80800000 four-byte elements (Y 0, U and V 0x80 -- black)
 * and the alpha plane with zero, the alpha plane sits exactly 1024 * 682 *
 * 2 bytes after the colour plane, and the strides are 2048 and 1024. The
 * matrix rows are signed bytes in Q6 applied to (Y, U - 128, V - 128); the
 * firmware loads 0x005a0040, 0x00d2ea40, 0x00007140 -- R = Y + 1.406 V,
 * G = Y - 0.344 U - 0.719 V, B = Y + 1.766 U, BT.601 to within a code.
 * The alpha blends the plane over black: there is no video under it yet
 * (the direct input at +0x100 is idle), which is z9's behaviour with no
 * video source too. Plane addresses at 0xc00000000 and above are bus
 * addresses, 0x400000000 above DRAM, as z9 has them; that is what puts
 * these two at 0xa1e8fe400 / 0xa1ea53400.
 *
 * What it refuses to do
 * --------------------
 * Events: while the shown unit is running, every period sets bit 0 of
 * its pending word (+0x1214) and a fetched frame sets bit 16 and clears
 * the layer request at +0x2684 -- the firmware's 0x402b39c4 writes 1 there
 * to ask for the plane's new addresses and waits for it to go -- which is
 * ../z9-qemu's engine1548_scanout_tick / _fetch. The period is this file's
 * 30 Hz, not a panel timing.
 *
 * Frame boundaries. The GUI rotates its plane among several buffers: it
 * writes the next buffer's addresses into the slot registers and then asks
 * for the switch with the layer request (+0x2684; 0x402b39c4). The slot
 * registers (+0x2400..+0x26ff) are therefore latched only at a frame
 * boundary with a request pending -- and once at the first frame -- and a
 * frame is composed from the latched copy, never from registers the
 * firmware is halfway through rewriting. Reading them live showed buffers
 * the engine was still clearing and drawing: the window flickered. The
 * frame is composed under BQL and published to the console once complete;
 * the console's own refresh does not recompose; the timer below
 * is the only producer of frames.
 *
 * It does not invent a picture. A frame is produced only when the firmware
 * has programmed a configuration this code can read honestly: a nonzero
 * output size, at least one enabled ROI slot with a nonzero DMA address and
 * stride, and a format it understands. Anything else leaves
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

#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include "nikon-z63-scanout-fast.h"

#define Z63_DISP_R_OUTMODE   0x15cc
#define Z63_DISP_R_W0        0x132c
#define Z63_DISP_R_H0        0x1328
#define Z63_DISP_R_W1        0x13ac
#define Z63_DISP_R_H1        0x13a8
#define Z63_DISP_R_OUTLUT    0x1530
#define Z63_DISP_R_CONTROL   0x1200
#define Z63_DISP_R_CONTROL1  0x1280
#define Z63_DISP_R_LAYERREQ  0x2684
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
#define Z63_DISP_R_ALPHA_LO  0x2500
#define Z63_DISP_R_ASTRIDE   0x25c0
#define Z63_DISP_R_MATRIX    0x2864
#define Z63_DISP_SLOTS       10

/*
 * Which unit: 0x15480000 is resource 0x1c7 and 0x15484000 is 0x1c8. The
 * Z 8 work calls 0x1c7 the main LCD; on this body the MCU-driven start
 * programs 0x1c8 (unit 1) with 1024 x 682 at +0x1328/+0x132c and leaves
 * unit 0 alone -- 1024 x 682 x 3 is this body's 2.1M-dot rear monitor. So
 * the scanout follows whichever unit has an output size, preferring one
 * with an enabled plane, and says when it switches.
 */
#define Z63_SCANOUT_UNITS    2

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

/*
 * -machine scanout-live=<file>: the last composed frame, kept in a file the
 * host maps, for a viewer outside QEMU (the z63ui repository). Host-side only,
 * like scanout-dump, but every frame rather than once a second, and without
 * a window or VNC in this build. The layout is fixed so another process can
 * read it:
 *
 *   0     magic "Z63LIVE1", written last at open
 *   8     u32 header bytes (4096), u32 pixel capacity in bytes
 *   16    u64 sequence: odd while a write is under way, bumped by two for
 *         each change of picture, size or note (a seqlock)
 *   24    u32 width, u32 height
 *   32    u64 frames composed so far (liveness; outside the seqlock)
 *   40    i64 host wall-clock ns of the last change
 *   48    note: why there is no frame, NUL-terminated; empty with a frame
 *   4096  width x height little-endian u32 0x00RRGGBB, rows packed
 *
 * A frame identical to the last one does not move the sequence, so a reader
 * only wakes for a new picture. Little-endian host only, which is every
 * host this board is run on.
 */
#define Z63_LIVE_HEADER      4096u
#define Z63_LIVE_CAPACITY    (2048u * 2048u * 4u)

typedef struct Z63LiveHeader {
    char magic[8];
    uint32_t header_bytes;
    uint32_t capacity;
    uint64_t seq;
    uint32_t width;
    uint32_t height;
    uint64_t frames;
    int64_t host_ns;
    char note[200];
} Z63LiveHeader;

QEMU_BUILD_BUG_ON(offsetof(Z63LiveHeader, seq) != 16);
QEMU_BUILD_BUG_ON(offsetof(Z63LiveHeader, note) != 48);
QEMU_BUILD_BUG_ON(sizeof(Z63LiveHeader) > Z63_LIVE_HEADER);

typedef struct Z63PlaneTracker {
    bool valid;
    hwaddr phys;
    size_t len;
    ram_addr_t mr_ram_addr;
    ram_addr_t ram_start;
    ram_addr_t in_start;
    unsigned n_in_pages;
    size_t head_len;
    size_t tail_len;
    uint8_t head_shadow[4096];
    uint8_t tail_shadow[4096];
    bool any_dirty;
    bool head_dirty;
    bool tail_dirty;
    uint64_t *dirty_bits;
    size_t dirty_cap_words;
} Z63PlaneTracker;

#define Z63_YUVA_RING_SLOTS 4u

typedef struct Z63YuvaSlot {
    bool valid;
    hwaddr cphys, aphys;
    size_t cneed, aneed;
    Z63PlaneTracker c_pt, a_pt;
    uint8_t *row_zero_a;
    size_t row_zero_cap;
    uint8_t *c_shadow;
    size_t c_shadow_cap;
    uint8_t *a_shadow;
    size_t a_shadow_cap;
    uint32_t *comp;
    size_t comp_cap;
    uint64_t vid_epoch;
    uint64_t *row_vid_epoch;
    uint64_t *row_epoch;
    size_t row_meta_cap;
    uint64_t last_used;
} Z63YuvaSlot;

typedef struct Z63Scanout {
    QemuConsole *con;
    QEMUTimer *timer;
    Z63Display *disp;
    unsigned width, height;
    char *refused;              /* the last reason a frame was refused */
    bool multi_slot_reported;
    bool lut_reported;
    bool indexed_reported;      /* lane 1 (0x05030027) named once */
    bool hw_rects_reported;     /* DISP +0x1800..+0x1b24 AF/AI rects named once */
    bool first_frame_reported;
    bool video_reported;        /* the direct input's first frame named */
    unsigned video_format;      /* ... and re-named when the source changes */
    char *video_refused;        /* why it is not drawn, named once */
    uint64_t frames_video;      /* frames composed over the direct input */
    unsigned unit;              /* the unit being shown */
    char *dump;                 /* -machine scanout-dump: a PPM, host-side */
    char *evf_dump;
    const Z63Stm32 *stm32;        /* host-only back-pointer for lever state */             /* dedicated EVF (unit 0 / mode 1) PPM path */
    char *evf_dump_tmp;
    uint64_t evf_frames;
    unsigned last_mode;
    bool last_mode_valid;
    bool last_video_active;
    bool force_dump;
    bool force_evf_dump;
    uint64_t lcd_frames;
    Z63LiveHeader *live;        /* -machine scanout-live: the mapped file */
    bool live_too_big_reported;
    uint64_t frames;
    uint64_t frames_fetched;    /* frames composed from guest planes */
    /* The slot registers as latched at the last frame boundary. */
    uint32_t layer[(0x2700 - 0x2400) / 4];
    bool latched;
    unsigned bank;             /* candidate bank captured with the layer */
    uint32_t *back;             /* the frame being composed */
    size_t back_size;
    Z63YuvaRow yuva_row;
    Z63YuvTable yuv;
    Z63VideoRow video_row;
    uint8_t *video_yrow, *video_crow;
    size_t video_ys, video_cs;
    uint32_t *video_srow;
    size_t video_sw;
    /* EVF/LCD mode-switch direct-input (+0x100) stall recovery (DECLARED). */
    bool evf_lv_recovery_enable;
    unsigned lv_stall_ticks;
    uint64_t lv_stall_raw_frames;
    uint64_t evf_lv_recoveries;
    uint64_t (*raw_frames_cb)(void *opaque);
    void *raw_frames_opaque;
    uint8_t *dump_rgb;
    size_t dump_rgb_size;
    char *dump_tmp;
    void (*uvc_frame_cb)(void *opaque, const uint32_t *argb,
                         unsigned w, unsigned h, uint64_t scanout_seq);
    void *uvc_frame_opaque;
    uint64_t (*video_uid_cb)(void *opaque, hwaddr yp, hwaddr cp,
                             size_t ylen, size_t clen);
    void *video_uid_opaque;
    void (*vga_clear_cb)(void *opaque, hwaddr phys, hwaddr len);
    void *vga_clear_opaque;
    /* Host-only lossless DIRTY_MEMORY_VGA dirty cache, live verifier & profiler
     * (never serialized in VMState; auto-invalidated on !last_mode_valid/reset). */
    bool fast_enable;
    bool verify_enable;
    uint32_t *verify_ref;
    size_t verify_ref_cap;
    struct {
        bool valid;
        bool vid_valid;
        bool ovl_valid;
        bool live_synced;
        bool dump_valid;
        bool dump_dirty;
        unsigned dump_w, dump_h;
        unsigned unit, mode, w, h;
        uint32_t *last_dst;
        bool vid_active;
        unsigned vid_fmt, vid_vw, vid_vh, vid_ys, vid_cs;
        uint64_t vid_uid;
        Z63PlaneTracker vid_y_pt;
        Z63PlaneTracker vid_c_pt;
        uint32_t *vid_comp;
        size_t vid_comp_cap;
        uint64_t vid_epoch;
        uint64_t *vid_row_epoch;
        size_t vid_row_cap;
        unsigned yuva_slot, yuva_sw, yuva_sh, yuva_stride, yuva_astride;
        int yuva_m[9];
        Z63YuvaSlot yuva_ring[Z63_YUVA_RING_SLOTS];
        int active_yuva_slot;
        uint64_t use_clock;
        uint64_t epoch_seq;
        uint64_t *dst_row_epoch;
        size_t dst_row_cap;
        uint32_t *tmp_row;
        size_t tmp_row_cap;
        bool idx_active;
        unsigned idx_enable;
        uint32_t idx_palette[256];
        uint32_t idx_extent[10];
        uint32_t idx_pos[10];
        uint32_t idx_stride[10];
        uint8_t *idx_shadow[10];
        size_t idx_shadow_cap[10];
        size_t idx_shadow_len[10];
        uint32_t rect_regs[(0x1b28 - 0x1800) / 4];
        unsigned prev_ovl_y0, prev_ovl_y1;
    } fc;
    struct {
        bool enabled;
        bool active;
        bool dumped;
        char *out_path;
        char *gate_path;
        uint64_t ticks;
        uint64_t total_ns;
        uint64_t max_ns;
        uint64_t video_ns;
        uint64_t yuva_ns;
        uint64_t indexed_ns;
        uint64_t rects_ns;
        uint64_t dump_ns;
        uint64_t live_ns;
        uint64_t full_skip_hits;
        uint64_t ovl_only_hits;
        uint64_t row_dirty_hits;
        uint64_t full_recomp_hits;
        uint64_t rows_total;
        uint64_t rows_skipped;
        uint64_t verify_frames_checked;
        uint64_t verify_mismatch_frames;
        uint64_t verify_racing_frames;
        uint64_t verify_window_checked;
        uint64_t verify_window_unverified;
        uint64_t verify_window_mismatch;
        uint64_t verify_window_racing;
        uint32_t samples_us[4096];
        uint32_t sample_n;
    } prof;
} Z63Scanout;

static Z63Scanout *g_z63_scanout_prof_inst;

static inline uint64_t z63_scanout_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void z63_scanout_prof_dump(Z63Scanout *s)
{
    if (!s || !s->prof.enabled || !s->prof.out_path || !s->prof.out_path[0]) {
        return;
    }
    char *tmp = g_strdup_printf("%s.%d.tmp", s->prof.out_path, (int)getpid());
    FILE *f = fopen(tmp, "w");
    if (!f) {
        g_free(tmp);
        return;
    }
    fprintf(f, "{\n");
    fprintf(f, "  \"fast_enable\": %s,\n", s->fast_enable ? "true" : "false");
    fprintf(f, "  \"ticks\": %" PRIu64 ",\n", s->prof.ticks);
    fprintf(f, "  \"total_us\": %.2f,\n", s->prof.total_ns / 1000.0);
    fprintf(f, "  \"avg_us\": %.2f,\n",
            s->prof.ticks ? (s->prof.total_ns / 1000.0) / s->prof.ticks : 0.0);
    fprintf(f, "  \"max_us\": %.2f,\n", s->prof.max_ns / 1000.0);
    fprintf(f, "  \"video_us\": %.2f,\n", s->prof.video_ns / 1000.0);
    fprintf(f, "  \"yuva_us\": %.2f,\n", s->prof.yuva_ns / 1000.0);
    fprintf(f, "  \"indexed_us\": %.2f,\n", s->prof.indexed_ns / 1000.0);
    fprintf(f, "  \"rects_us\": %.2f,\n", s->prof.rects_ns / 1000.0);
    fprintf(f, "  \"dump_us\": %.2f,\n", s->prof.dump_ns / 1000.0);
    fprintf(f, "  \"live_us\": %.2f,\n", s->prof.live_ns / 1000.0);
    fprintf(f, "  \"full_skip_hits\": %" PRIu64 ",\n", s->prof.full_skip_hits);
    fprintf(f, "  \"ovl_only_hits\": %" PRIu64 ",\n", s->prof.ovl_only_hits);
    fprintf(f, "  \"row_dirty_hits\": %" PRIu64 ",\n", s->prof.row_dirty_hits);
    fprintf(f, "  \"full_recomp_hits\": %" PRIu64 ",\n", s->prof.full_recomp_hits);
    fprintf(f, "  \"rows_total\": %" PRIu64 ",\n", s->prof.rows_total);
    fprintf(f, "  \"rows_skipped\": %" PRIu64 ",\n", s->prof.rows_skipped);
    fprintf(f, "  \"verify_frames_checked\": %" PRIu64 ",\n", s->prof.verify_frames_checked);
    fprintf(f, "  \"verify_mismatch_frames\": %" PRIu64 ",\n", s->prof.verify_mismatch_frames);
    fprintf(f, "  \"verify_racing_frames\": %" PRIu64 ",\n", s->prof.verify_racing_frames);
    fprintf(f, "  \"verify_window_checked\": %" PRIu64 ",\n", s->prof.verify_window_checked);
    fprintf(f, "  \"verify_window_unverified\": %" PRIu64 ",\n", s->prof.verify_window_unverified);
    fprintf(f, "  \"verify_window_mismatch\": %" PRIu64 ",\n", s->prof.verify_window_mismatch);
    fprintf(f, "  \"verify_window_racing\": %" PRIu64 ",\n", s->prof.verify_window_racing);
    fprintf(f, "  \"samples_us\": [");
    for (uint32_t i = 0; i < s->prof.sample_n; i++) {
        fprintf(f, "%s%u", i ? "," : "", s->prof.samples_us[i]);
    }
    fprintf(f, "]\n}\n");
    fclose(f);
    rename(tmp, s->prof.out_path);
    g_free(tmp);
    s->prof.dumped = true;
}

static void z63_scanout_prof_atexit(void)
{
    if (g_z63_scanout_prof_inst && g_z63_scanout_prof_inst->prof.enabled &&
        !g_z63_scanout_prof_inst->prof.dumped) {
        z63_scanout_prof_dump(g_z63_scanout_prof_inst);
    }
}

static inline bool z63_scanout_prof_active(Z63Scanout *s)
{
    if (!s->prof.enabled) {
        return false;
    }
    if (!s->prof.gate_path || !s->prof.gate_path[0]) {
        return true;
    }
    struct stat st;
    bool on = (stat(s->prof.gate_path, &st) == 0);
    if (!on && s->prof.active) {
        z63_scanout_prof_dump(s);
    }
    s->prof.active = on;
    return on;
}

static inline void z63_scanout_fc_invalidate(Z63Scanout *s, bool drop_live)
{
    s->fc.valid = false;
    s->fc.vid_valid = false;
    s->fc.ovl_valid = false;
    s->fc.vid_uid = 0;
    s->fc.vid_y_pt.valid = false;
    s->fc.vid_c_pt.valid = false;
    s->fc.active_yuva_slot = -1;
    for (unsigned i = 0; i < Z63_YUVA_RING_SLOTS; i++) {
        s->fc.yuva_ring[i].valid = false;
        s->fc.yuva_ring[i].c_pt.valid = false;
        s->fc.yuva_ring[i].a_pt.valid = false;
    }
    s->fc.prev_ovl_y0 = 1;
    s->fc.prev_ovl_y1 = 0;
    if (drop_live) {
        s->fc.live_synced = false;
        s->fc.dump_valid = false;
        s->fc.dump_dirty = true;
    }
}

static inline uint8_t *z63_scanout_fc_buf(uint8_t **ptr, size_t *cap, size_t need)
{
    if (need > *cap) {
        *ptr = g_realloc(*ptr, need);
        *cap = need;
    }
    return *ptr;
}

/* The live file's seqlock, as qemu/seqlock.h writes one. */
static void z63_live_begin(Z63LiveHeader *l)
{
    qatomic_set(&l->seq, l->seq + 1);
    smp_wmb();
}

static void z63_live_end(Z63LiveHeader *l)
{
    l->host_ns = g_get_real_time() * 1000;
    smp_wmb();
    qatomic_set(&l->seq, l->seq + 1);
}

/* A composed frame: published only if it differs from the last one. */
static void z63_scanout_live(Z63Scanout *s, const uint32_t *px,
                             unsigned w, unsigned h)
{
    Z63LiveHeader *l = s->live;
    uint32_t *dst;
    size_t bytes = (size_t)w * h * 4;

    if (!l) {
        return;
    }
    qatomic_set(&l->frames, s->frames_fetched);
    if (bytes > Z63_LIVE_CAPACITY) {
        if (!s->live_too_big_reported) {
            s->live_too_big_reported = true;
            error_report("Z63_SCANOUT: a %ux%u frame does not fit scanout-live's "
                         "%u bytes; the file keeps the last one that did",
                         w, h, Z63_LIVE_CAPACITY);
        }
        return;
    }
    dst = (uint32_t *)((uint8_t *)l + Z63_LIVE_HEADER);
    if (l->width == w && l->height == h && !l->note[0] &&
        !memcmp(dst, px, bytes)) {
        return;
    }
    z63_live_begin(l);
    l->width = w;
    l->height = h;
    l->note[0] = 0;
    memcpy(dst, px, bytes);
    z63_live_end(l);
}

/* Row-bounded Z63LIVE1 publish: skips full 2.79 MB memcmp/memcpy when the
 * scanout dirty tracker already proved unchanged rows. */
static void z63_scanout_live_dirty(Z63Scanout *s, const uint32_t *px,
                                   unsigned w, unsigned h, bool unchanged,
                                   unsigned y0, unsigned y1)
{
    Z63LiveHeader *l = s->live;
    size_t bytes = (size_t)w * h * 4;

    if (!l) {
        return;
    }
    if (bytes > Z63_LIVE_CAPACITY) {
        s->fc.live_synced = false;
        z63_scanout_live(s, px, w, h);
        return;
    }
    if (s->fc.live_synced && l->width == w && l->height == h && !l->note[0]) {
        qatomic_set(&l->frames, s->frames_fetched);
        if (unchanged || y0 > y1 || y1 >= h) {
            return;
        }
        uint32_t *dst = (uint32_t *)((uint8_t *)l + Z63_LIVE_HEADER);
        size_t off_px = (size_t)y0 * w;
        size_t span_bytes = (size_t)(y1 - y0 + 1) * w * 4;
        if (!memcmp(dst + off_px, px + off_px, span_bytes)) {
            return;
        }
        z63_live_begin(l);
        memcpy(dst + off_px, px + off_px, span_bytes);
        z63_live_end(l);
        return;
    }
    z63_scanout_live(s, px, w, h);
    s->fc.live_synced = true;
}

/* Make and map a live file with room for `capacity` bytes of pixels. The
 * top LCD (nikon-z63-toplcd.h) publishes in the same format. */
static Z63LiveHeader *z63_live_open(const char *path, uint32_t capacity,
                                    const char *option)
{
    size_t size = Z63_LIVE_HEADER + capacity;
    Z63LiveHeader *l;
    int fd;

    fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) {
        error_report("%s: cannot open '%s': %s", option, path,
                     strerror(errno));
        exit(1);
    }
    if (flock(fd, LOCK_EX | LOCK_NB) < 0) {
        error_report("%s: '%s' is locked by another instance: %s",
                     option, path, strerror(errno));
        close(fd);
        exit(1);
    }
    if (ftruncate(fd, 0) < 0 || ftruncate(fd, size) < 0) {
        error_report("%s: cannot make '%s': %s", option, path,
                     strerror(errno));
        close(fd);
        exit(1);
    }
    l = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (l == MAP_FAILED) {
        error_report("%s: cannot map '%s': %s", option, path,
                     strerror(errno));
        close(fd);
        exit(1);
    }
    /* Keep fd open (O_CLOEXEC) for process lifetime so LOCK_EX stays held. */
    l->header_bytes = Z63_LIVE_HEADER;
    l->capacity = capacity;
    smp_wmb();
    memcpy(l->magic, "Z63LIVE1", 8);
    return l;
}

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
        z63_scanout_fc_invalidate(s, true);
        if (s->live) {
            z63_live_begin(s->live);
            pstrcpy(s->live->note, sizeof(s->live->note), msg);
            z63_live_end(s->live);
        }
    } else {
        g_free(msg);
    }
}

static inline uint32_t z63_disp_reg(Z63Scanout *s, unsigned off)
{
    if (off == Z63_DISP_R_ADDR0_LO || off == Z63_DISP_R_ADDR0_HI) {
        unsigned bank = s->latched ? s->bank :
                        (s->disp->unit_regs[s->unit][Z63_DISP_R_BANK / 4] >> 8) & 3;
        off += bank * 8;
    }
    if (s->latched && off >= 0x2400 && off < 0x2700) {
        return s->layer[(off - 0x2400) / 4];
    }
    return s->disp->unit_regs[s->unit][off / 4];
}

/* A frame boundary: take the slot registers if a switch was requested. */
static bool z63_scanout_latch(Z63Scanout *s)
{
    uint32_t *r = s->disp->unit_regs[s->unit];

    /* Until a slot is enabled there is no frame to keep, so follow the
     * registers; after that, only a request moves the latch. */
    unsigned bank = (r[Z63_DISP_R_BANK / 4] >> 8) & 3;

    if (s->latched && bank == s->bank && !r[0x2684 / 4] &&
        (s->layer[(Z63_DISP_R_ROIEN - 0x2400) / 4] & 0x3ff)) {
        return false;
    }
    memcpy(s->layer, &r[0x2400 / 4], sizeof(s->layer));
    s->bank = bank;
    s->latched = true;
    return true;
}

/* BUG-S39-07 hardware DISP VSYNC & Layer-1 (+0x2100) sync fix (default ON).
 * Set Z63_DISP_VSYNC_STRICT=0 only for red->green fault-injection testing. */
static inline bool z63_scanout_disp_sync_enabled(void)
{
    static int cached = -1;

    if (unlikely(cached < 0)) {
        const char *e = getenv("Z63_DISP_VSYNC_STRICT");
        cached = (e && e[0] == '0' && e[1] == '\0') ? 0 : 1;
    }
    return cached != 0;
}

/* The unit with an output size: actively running (OUTCMD==3) + enabled plane first. */
static void z63_scanout_pick(Z63Scanout *s)
{
    int running = -1, running_any = -1, best = -1, sized = -1;

    for (unsigned u = 0; u < Z63_SCANOUT_UNITS; u++) {
        uint32_t *r = s->disp->unit_regs[u];
        unsigned mode = r[Z63_DISP_R_OUTMODE / 4] & 1;
        uint32_t w = r[(mode ? Z63_DISP_R_W1 : Z63_DISP_R_W0) / 4];
        uint32_t h = r[(mode ? Z63_DISP_R_H1 : Z63_DISP_R_H0) / 4];
        bool is_run = (r[(mode ? Z63_DISP_R_CONTROL1 : Z63_DISP_R_CONTROL) / 4] & 3u) == 3u;
        bool has_roi = (r[Z63_DISP_R_ROIEN / 4] & 0x3ffu) != 0;

        if (!w || !h) {
            continue;
        }
        if (sized < 0) {
            sized = u;
        }
        if (best < 0 && has_roi) {
            best = u;
        }
        if (running_any < 0 && is_run) {
            running_any = u;
        }
        if (running < 0 && is_run && has_roi) {
            running = u;
        }
    }
    if (running >= 0) {
        best = running;
    } else if (running_any >= 0 && z63_scanout_disp_sync_enabled()) {
        best = running_any;
    } else if (best < 0) {
        best = sized;
    }
    if (best >= 0 && (unsigned)best != s->unit) {
        s->unit = best;
        s->latched = false;
        z63_scanout_fc_invalidate(s, true);
        error_report("Z63_SCANOUT: following display unit %u (resource "
                     "0x%x, 0x%x)", s->unit, 0x1c7 + s->unit,
                     0x15480000 + s->unit * 0x4000);
    }
}

/* Host-side only: the composed frame as a binary PPM, about once a second
 * while frames are being produced. Nothing the guest sees changes. */
static void z63_scanout_dump(Z63Scanout *s, const uint32_t *px,
                             unsigned w, unsigned h)
{
    size_t npix, need, i = 0;
    char hdr[48];
    int hdr_len;
    uint8_t *rgb;
    int fd;

    bool forced = s->force_dump;
    if (!s->dump || (!forced && (s->frames++ % 30))) {
        return;
    }
    if (forced) {
        s->force_dump = false;
        s->frames++;
    }
    if (!forced && s->fast_enable && s->fc.dump_valid && !s->fc.dump_dirty &&
        s->fc.dump_w == w && s->fc.dump_h == h && access(s->dump, F_OK) == 0) {
        return;
    }
    hdr_len = snprintf(hdr, sizeof(hdr), "P6\n%u %u\n255\n", w, h);
    if (hdr_len <= 0 || (size_t)hdr_len >= sizeof(hdr)) {
        return;
    }
    npix = (size_t)w * h;
    need = (size_t)hdr_len + npix * 3;
    if (need + 16 > s->dump_rgb_size) {
        s->dump_rgb = g_realloc(s->dump_rgb, need + 16);
        s->dump_rgb_size = need + 16;
    }
    if (!s->dump_tmp) {
        s->dump_tmp = g_strdup_printf("%s.%d.tmp", s->dump, (int)getpid());
    }
    memcpy(s->dump_rgb, hdr, (size_t)hdr_len);
    rgb = s->dump_rgb + hdr_len;
#if defined(__SSSE3__)
    {
        const __m128i shuf_rgb = _mm_setr_epi8(
            2, 1, 0, 6, 5, 4, 10, 9, 8, 14, 13, 12, -1, -1, -1, -1);
        /* Stop >= 4 px before end so 16-byte store stays strictly inside buffer. */
        size_t simd_end = npix >= 8 ? npix - 4 : 0;
        for (; i + 4 <= simd_end; i += 4) {
            __m128i v = _mm_loadu_si128((const __m128i *)(px + i));
            _mm_storeu_si128((__m128i *)(rgb + i * 3), _mm_shuffle_epi8(v, shuf_rgb));
        }
    }
#endif
    for (; i + 4 <= npix; i += 4) {
        uint32_t p0 = px[i], p1 = px[i + 1], p2 = px[i + 2], p3 = px[i + 3];
        uint8_t *d = rgb + i * 3;
        d[0] = p0 >> 16; d[1] = p0 >> 8; d[2] = p0;
        d[3] = p1 >> 16; d[4] = p1 >> 8; d[5] = p1;
        d[6] = p2 >> 16; d[7] = p2 >> 8; d[8] = p2;
        d[9] = p3 >> 16; d[10] = p3 >> 8; d[11] = p3;
    }
    for (; i < npix; i++) {
        uint32_t p0 = px[i];
        rgb[i * 3] = p0 >> 16;
        rgb[i * 3 + 1] = p0 >> 8;
        rgb[i * 3 + 2] = p0;
    }
    fd = open(s->dump_tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        return;
    }
    size_t off = 0;
    bool wr_ok = true;
    while (off < need) {
        ssize_t n = write(fd, s->dump_rgb + off, need - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            wr_ok = false;
            break;
        }
        off += (size_t)n;
    }
    if (close(fd) != 0) {
        wr_ok = false;
    }
    if (wr_ok && rename(s->dump_tmp, s->dump) == 0) {
        s->fc.dump_valid = true;
        s->fc.dump_dirty = false;
        s->fc.dump_w = w;
        s->fc.dump_h = h;
    }
}

/* The controller packs a width/height or x/y pair into one word: the first
 * in the low 16 bits, the second in bits 16..29. */
static inline void z63_disp_pair(uint32_t v, unsigned *a, unsigned *b)
{
    *a = v & 0xffff;
    *b = (v >> 16) & 0x3fff;
}

/* A plane address as the controller holds it, to a guest physical one;
 * see "Format 6" above. 0 when it does not land in DRAM. */
static hwaddr z63_scanout_phys(uint64_t bus, uint64_t len)
{
    if (bus >> 34 == 3) {
        bus -= 0x400000000ULL;
    }
    if (!len) {
        return 0;
    }
    if (bus >= Z63_DRAM_BASE &&
        bus < Z63_DRAM_BASE + Z63_DRAM_SIZE &&
        len <= Z63_DRAM_BASE + Z63_DRAM_SIZE - bus) {
        return bus;
    }
    /* EXPEED 7 contiguous BUFFER_EXT image DRAM (0x840000000..0x900000000)
     * used by 1542 B4 during Wave5 playback & full-res JPEG zoom (BUG-S39-09). */
    if (bus >= 0x840000000ULL && bus < 0x900000000ULL &&
        len <= 0x900000000ULL - bus) {
        return bus;
    }
    return 0;
}

/*
 * Lane 1: the indexed palette overlay (format 0x05030027, channel order
 * 0x03020100).
 *
 * Where this comes from
 * ---------------------
 * The Z 6III image writes these exact two words to unit 1 lane 1 at
 * +0x3200/+0x3210 (VAs 0x402b3ad4 / 0x402b3b1c, FUN_402b3a0c), and it does
 * so during a screen switch (run 20261122-DSH4_F16切屏闭环/obs1). The same
 * pair is what ../z8-qemu-main/qemu/nikon-z8-lab.c:4625-4666,
 * engine1548_overlay_indexed, composes for the Z 8: ten regions, one byte
 * per pixel indexing a 256-entry ARGB palette, palette bank from +0x38a0
 * bit 4, ARGB "over" with the alpha rounded by (fg*a + bg*(255-a) + 127)/255.
 *
 * The register block maps one-for-one onto the Z 8 field set: lane 1's ROI
 * extents are +0x3400+4*r, strides +0x3580+4*r, placements +0x3600+4*r,
 * enable +0x3640, slot 0 address +0x3440/+0x3444, slots 1..9 addresses
 * +0x3480+8*(r-1), and the palette is the unit's LUT RAM at window 2
 * +0x3000 (bank 1 +0x400). The Z 8 work calls these layer_fields[1][1],
 * addresses[1][6], pair_parameters[1][1] and ratio_fields[1][1][5].
 *
 * These helpers are the entire pixel path and are extracted verbatim by
 * scripts/S12_GFX1/test_indexed_overlay.py for the zero-error tests.
 */
/* S12_GFX1_BEGIN */
#define Z63_INDEXED_FORMAT   0x05030027u
#define Z63_INDEXED_ORDER    0x03020100u
#define Z63_INDEXED_REGIONS  10
#define Z63_INDEXED_REG_MAX  0x3fffu   /* the 14-bit extent/placement field */

static inline unsigned z63_scanout_indexed_bank(const uint32_t *r)
{
    return (r[0x38a0 / 4] >> 4) & 1;
}

static inline bool z63_scanout_indexed_active(const uint32_t *r)
{
    return (r[0x3100 / 4] & 3) == 3 &&
           r[0x3200 / 4] == Z63_INDEXED_FORMAT &&
           r[0x3210 / 4] == Z63_INDEXED_ORDER;
}

/* EXPEED 7 indexed LUT (order 0x03020100) stores ABGR (A=31:24, B=23:16,
 * G=15:8, R=7:0), e.g. 0xb30000ff = semi-transparent Nikon red AF frame.
 * Convert ABGR -> XRGB8888 (0xffRRGGBB) with exact "over" rounding (+127). */
static inline uint32_t z63_scanout_indexed_pixel(uint32_t color, uint32_t bg)
{
    unsigned a = color >> 24;
    if (a == 0) {
        return 0xff000000u | (bg & 0x00ffffffu);
    }
    unsigned fr = color & 255;
    unsigned fg = (color >> 8) & 255;
    unsigned fb = (color >> 16) & 255;
    if (a == 255) {
        return 0xff000000u | (fr << 16) | (fg << 8) | fb;
    }
    unsigned ia = 255 - a;
    unsigned br = (bg >> 16) & 255;
    unsigned bgc = (bg >> 8) & 255;
    unsigned bb = bg & 255;
    unsigned or_ = z63_fast_div255(fr * a + br * ia + 127);
    unsigned og = z63_fast_div255(fg * a + bgc * ia + 127);
    unsigned ob = z63_fast_div255(fb * a + bb * ia + 127);
    return 0xff000000u | (or_ << 16) | (og << 8) | ob;
}

static void z63_scanout_indexed_row(const uint8_t *indices,
                                    const uint32_t *palette,
                                    uint32_t *dst, unsigned count)
{
    unsigned x;

    for (x = 0; x < count; x++) {
        dst[x] = z63_scanout_indexed_pixel(palette[indices[x]], dst[x]);
    }
}

/* One region's geometry from lane 1's own field set. Rejects exactly what
 * z8 rejects: an empty region, a stride shorter than the row, either extent
 * over 8192, a placement outside the output, or a plane over 16 MiB. */
static bool z63_scanout_indexed_geometry(const uint32_t *r, unsigned region,
                                         unsigned width, unsigned height,
                                         unsigned *w, unsigned *h,
                                         unsigned *stride, unsigned *left,
                                         unsigned *top)
{
    uint32_t extent = r[(0x3400 + 4 * region) / 4];
    uint32_t position = r[(0x3600 + 4 * region) / 4];

    *w = extent & Z63_INDEXED_REG_MAX;
    *h = (extent >> 16) & Z63_INDEXED_REG_MAX;
    *stride = r[(0x3580 + 4 * region) / 4] & Z63_INDEXED_REG_MAX;
    *left = position & Z63_INDEXED_REG_MAX;
    *top = (position >> 16) & Z63_INDEXED_REG_MAX;

    return *w && *h && *stride >= *w && *stride <= 8192 && *h <= 8192 &&
           *left < width && *top < height &&
           (uint64_t)*stride * *h <= 16 * 1024 * 1024;
}

/* Compose one region over dst; rows and columns clip at the output edge. */
static unsigned z63_scanout_indexed_region(const uint32_t *r, unsigned region,
                                           const uint8_t *indices,
                                           const uint32_t *palette,
                                           uint32_t *dst, unsigned width,
                                           unsigned height)
{
    unsigned w, h, stride, left, top, rows, cols, y;

    if (!z63_scanout_indexed_geometry(r, region, width, height, &w, &h,
                                      &stride, &left, &top)) {
        return 0;
    }
    rows = h < height - top ? h : height - top;
    cols = w < width - left ? w : width - left;
    for (y = 0; y < rows; y++) {
        z63_scanout_indexed_row(indices + (size_t)y * stride, palette,
                                dst + (size_t)(top + y) * width + left, cols);
    }
    return 1;
}
/* S12_GFX1_END */

/* Compose every enabled lane-1 region of the shown unit. The palette is the
 * unit's LUT RAM exactly where the Z 8 model reads coefficients[1]
 * (window 2 +0x3000, bank 1 +0x400); nothing is invented when it is zero --
 * a zero entry is alpha 0 and leaves the pixel alone. Lane 1 is read live at
 * composition, as z8 reads it. Returns the number of regions composed. */
static unsigned z63_scanout_indexed(Z63Scanout *s, unsigned unit,
                                    unsigned width, unsigned height,
                                    uint32_t *dst)
{
    const uint32_t *r = s->disp->unit_regs[unit];
    const uint8_t *ram;
    const uint32_t *palette;
    uint32_t palette_hash = 2166136261u;
    unsigned enable, bank, region, drawn = 0, i;

    if (!z63_scanout_indexed_active(r)) {
        return 0;
    }
    ram = memory_region_get_ram_ptr(&s->disp->win2);
    if (!ram) {
        return 0;
    }
    bank = z63_scanout_indexed_bank(r);
    palette = (const uint32_t *)(ram +
                                 (size_t)unit * Z63_DISP_UNIT_STRIDE +
                                 0x3000 + bank * 0x400);
    if (!s->indexed_reported) {
        for (i = 0; i < 256; i++) {
            palette_hash = (palette_hash ^ palette[i]) * 16777619u;
        }
    }
    enable = r[0x3640 / 4] & 0x3ff;
    /* Suppress ONLY stale 9-point Dynamic-Area AF S residue (96x96 indexed
     * slot) while preserving all legitimate Video AF boxes (Single-point,
     * Wide-S/L, W-C1/C2, Tracking; BUG-4):
     *  (1) In Photo mode: suppress 96x96 slot only when af_area==1 && af_obj4c==1
     *      (Auto-Area / non-dynamic AF).
     *  (2) In Video mode: suppress 96x96 slot when Video Auto-Area AF (af_obj4c==6)
     *      or leaked Photo 9-point state (af_area==9), OR if pixel inspection
     *      confirms a scattered 9-point dot ring rather than a solid AF box border. */
    bool video_lever = false;
    bool check_video_9pt_pixels = false;
    if (enable) {
        video_lever = s->stm32 &&
            z63_stm32_expander_is_active(s->stm32, 0x23, 10);
        uint16_t af_area = 0;
        uint32_t af_obj4c = 0;
        bool af_ok =
            address_space_read(&address_space_memory, 0xa03390d80ULL + 0xa0,
                               MEMTXATTRS_UNSPECIFIED, &af_area, 2) == MEMTX_OK &&
            address_space_read(&address_space_memory, 0xa03390d80ULL + 0x4c,
                               MEMTXATTRS_UNSPECIFIED, &af_obj4c, 4) == MEMTX_OK;
        bool photo_auto_residue = !video_lever && af_ok &&
            af_area == 1 && af_obj4c == 1;
        bool video_auto_residue = video_lever && af_ok &&
            (af_obj4c == 6 || af_area == 9);
        if (photo_auto_residue || video_auto_residue) {
            for (region = 0; region < Z63_INDEXED_REGIONS; region++) {
                if ((enable & (1u << region)) &&
                    r[(0x3400 + 4 * region) / 4] == 0x00600060u) {
                    enable &= ~(1u << region);
                }
            }
        } else if (video_lever) {
            check_video_9pt_pixels = true;
        }
    }
    for (region = 0; region < Z63_INDEXED_REGIONS; region++) {
        unsigned w, h, stride, left, top;
        uint64_t addr, count;
        hwaddr phys;
        uint8_t *indices;

        if (!(enable & (1u << region))) {
            continue;
        }
        if (!z63_scanout_indexed_geometry(r, region, width, height,
                                          &w, &h, &stride, &left, &top)) {
            continue;
        }
        if (!region) {
            addr = r[0x3440 / 4] | (uint64_t)r[0x3444 / 4] << 32;
        } else {
            unsigned at = 0x3480 / 4 + (region - 1) * 2;

            addr = r[at] | (uint64_t)r[at + 1] << 32;
        }
        count = (uint64_t)stride * h;
        phys = z63_scanout_phys(addr, count);
        if (!phys) {
            continue;
        }
        hwaddr map_len = count;
        void *mapped = address_space_map(&address_space_memory, phys, &map_len,
                                         false, MEMTXATTRS_UNSPECIFIED);
        const uint8_t *src_indices = NULL;
        indices = NULL;
        if (mapped && map_len >= count) {
            src_indices = (const uint8_t *)mapped;
        } else {
            if (mapped) {
                address_space_unmap(&address_space_memory, mapped, map_len, false, 0);
                mapped = NULL;
            }
            indices = g_malloc((size_t)count);
            if (address_space_read(&address_space_memory, phys,
                                   MEMTXATTRS_UNSPECIFIED, indices,
                                   (size_t)count) != MEMTX_OK) {
                g_free(indices);
                continue;
            }
            src_indices = indices;
        }
        bool skip_region = false;
        if (check_video_9pt_pixels && w == 96 && h == 96 && stride >= 96 &&
            (uint64_t)96 * stride <= count) {
            /* Distinguish a legitimate 96x96 continuous AF rectangle border from
             * a leaked 9-point Dynamic-Area AF dot ring: a real 96x96 AF box
             * has continuous visible (non-zero alpha) border pixels across
             * top/bottom inset bands (>=56 of 96 columns), whereas a 9-point
             * dot ring has sparse dots. */
            unsigned top_cols = 0, bot_cols = 0;
            for (unsigned x = 0; x < 96; x++) {
                bool t_hit = false, b_hit = false;
                for (unsigned dy = 0; dy < 8; dy++) {
                    uint8_t ti = src_indices[(size_t)dy * stride + x];
                    uint8_t bi = src_indices[(size_t)(95 - dy) * stride + x];
                    if (ti && (palette[ti] & 0xff000000u)) {
                        t_hit = true;
                    }
                    if (bi && (palette[bi] & 0xff000000u)) {
                        b_hit = true;
                    }
                }
                if (t_hit) {
                    top_cols++;
                }
                if (b_hit) {
                    bot_cols++;
                }
            }
            if (top_cols < 56 || bot_cols < 56) {
                skip_region = true;
            }
        }
        if (!skip_region) {
            drawn += z63_scanout_indexed_region(r, region, src_indices, palette,
                                                dst, width, height);
        }
        if (mapped) {
            address_space_unmap(&address_space_memory, mapped, map_len, false, 0);
        } else {
            g_free(indices);
        }
    }
    if (drawn && !s->indexed_reported) {
        s->indexed_reported = true;
        error_report("Z63_SCANOUT: indexed palette overlay -- unit %u lane 1, "
                     "format 0x%08x order 0x%08x, %u region(s), palette bank "
                     "%u (%08x%08x.. hash %08x)",
                     unit, r[0x3200 / 4], r[0x3210 / 4], drawn, bank,
                     palette[0], palette[1], palette_hash);
    }
    return drawn;
}

/* EXPEED 7 DISP hardware AF/AI rectangle overlay generator (+0x1800..+0x1b24).
 * Reversed from firmware FUN_402b2a40 / FUN_402b2b84 / FUN_402b2be4 /
 * FUN_402b2c70 / FUN_402b2bac (LCD unit 1 at 0x15484000, EVF unit 0 at
 * 0x15480000). Draws up to 32 variable-size rectangles (mask +0x1b10, top
 * priority index +0x1b14) and up to 64 fixed-size multi-point AF rectangles
 * (masks +0x1b24/+0x1b20) directly from the guest DISP register file. */
static void z63_scanout_draw_rect_border(uint32_t *dst, unsigned width,
                                         unsigned height, unsigned x0,
                                         unsigned y0, unsigned rw, unsigned rh,
                                         unsigned tx, unsigned ty,
                                         uint32_t argb)
{
    unsigned x1, y1, y, x;

    if (!rw || !rh || (!tx && !ty)) {
        return;
    }
    x1 = x0 + rw + tx;
    y1 = y0 + rh + ty;
    if (x0 >= width || y0 >= height) {
        return;
    }
    if (x1 > width) {
        x1 = width;
    }
    if (y1 > height) {
        y1 = height;
    }
    for (y = y0; y < y0 + ty && y < y1; y++) {
        for (x = x0; x < x1; x++) {
            dst[(size_t)y * width + x] = argb;
        }
    }
    for (y = y0 + rh; y < y1; y++) {
        for (x = x0; x < x1; x++) {
            dst[(size_t)y * width + x] = argb;
        }
    }
    for (y = y0; y < y1; y++) {
        for (x = x0; x < x0 + tx && x < x1; x++) {
            dst[(size_t)y * width + x] = argb;
        }
        for (x = x0 + rw; x < x1; x++) {
            dst[(size_t)y * width + x] = argb;
        }
    }
}

static inline uint32_t z63_scanout_disp_rgb24(uint32_t v)
{
    uint32_t cr = v & 0xffu;
    uint32_t cg = (v >> 8) & 0xffu;
    uint32_t cb = (v >> 16) & 0xffu;
    return 0xff000000u | (cr << 16) | (cg << 8) | cb;
}

static unsigned z63_scanout_hw_rects(Z63Scanout *s, unsigned unit,
                                     unsigned width, unsigned height,
                                     uint32_t *dst)
{
    const uint32_t *r = s->disp->unit_regs[unit];
    uint32_t var_en = r[0x1b10 / 4];
    uint32_t fix_lo = r[0x1b24 / 4];
    uint32_t fix_hi = r[0x1b20 / 4];
    unsigned prio = r[0x1b14 / 4] & 0x1fu;
    unsigned drawn = 0;

    if (!var_en && !fix_lo && !fix_hi) {
        return 0;
    }
    if (fix_lo || fix_hi) {
        uint32_t fdim = r[0x1b00 / 4];
        uint32_t fth = r[0x1b04 / 4];
        uint32_t fc = z63_scanout_disp_rgb24(r[0x1b08 / 4]);
        unsigned fw = fdim & 0xffffu;
        unsigned fh = (fdim >> 16) & 0x3fffu;
        unsigned ftx = fth & 0x3fu;
        unsigned fty = (fth >> 16) & 0x3fu;
        for (unsigned j = 0; j < 64; j++) {
            uint32_t mask = (j < 32) ? fix_lo : fix_hi;
            if (!(mask & (1u << (j & 31)))) {
                continue;
            }
            uint32_t fpos = r[(0x1a00 + j * 4) / 4];
            z63_scanout_draw_rect_border(dst, width, height,
                                         fpos & 0xffffu,
                                         (fpos >> 16) & 0x3fffu,
                                         fw, fh, ftx, fty, fc);
            drawn++;
        }
    }
    if (var_en) {
        for (unsigned pass = 0; pass < 2; pass++) {
            for (unsigned i = 0; i < 32; i++) {
                if (!(var_en & (1u << i))) {
                    continue;
                }
                if ((pass == 0 && i == prio) || (pass == 1 && i != prio)) {
                    continue;
                }
                uint32_t pos = r[(0x1800 + i * 4) / 4];
                uint32_t dim = r[(0x1880 + i * 4) / 4];
                uint32_t th = r[(0x1900 + i * 4) / 4];
                uint32_t argb = z63_scanout_disp_rgb24(r[(0x1980 + i * 4) / 4]);
                unsigned x0 = pos & 0xffffu;
                unsigned y0 = (pos >> 16) & 0x3fffu;
                unsigned rw = dim & 0xffffu;
                unsigned rh = (dim >> 16) & 0x3fffu;
                unsigned ty = th & 0x3fu;
                unsigned tx = (th >> 16) & 0x3fu;
                z63_scanout_draw_rect_border(dst, width, height,
                                             x0, y0, rw, rh, tx, ty, argb);
                drawn++;
            }
        }
    }
    if (drawn && !s->hw_rects_reported) {
        s->hw_rects_reported = true;
        error_report("Z63_SCANOUT: hardware AF/AI rectangle overlay -- unit %u, "
                     "%u rect(s) (var_en=0x%08x prio=%u fix_en=0x%08x%08x)",
                     unit, drawn, var_en, prio, fix_hi, fix_lo);
    }
    return drawn;
}

/* Format 6, one slot: 4:2:2 Y0 Y1 U V plus an A8 plane, through the
 * matrix, over what is already in dst -- the direct input's picture, or
 * black. Returns false (after saying why) if it cannot. */
static bool z63_scanout_yuva(Z63Scanout *s, unsigned slot, uint64_t base,
                             unsigned sw, unsigned sh, unsigned stride,
                             unsigned dx0, unsigned dy0, unsigned w,
                             unsigned h, uint32_t *dst)
{
    unsigned o = Z63_DISP_R_ALPHA_LO + 8 * slot;
    uint64_t abus = z63_disp_reg(s, o) |
                    ((uint64_t)(z63_disp_reg(s, o + 4) & 0xf) << 32);
    unsigned astride = z63_disp_reg(s, Z63_DISP_R_ASTRIDE + 4 * slot) & 0xffff;
    hwaddr color = z63_scanout_phys(base, (uint64_t)stride * sh);
    hwaddr alpha = z63_scanout_phys(abus, (uint64_t)astride * sh);
    g_autofree uint8_t *crow = NULL, *arow = NULL;
    int m[9];

    if (!color || !alpha || stride < sw * 2 || astride < sw || (sw & 1)) {
        z63_scanout_refuse(s, "slot %u, format 6: colour %#" PRIx64 " stride "
                           "%u, alpha %#" PRIx64 " stride %u, width %u -- not "
                           "a pair of planes in DRAM", slot, base, stride,
                           abus, astride, sw);
        return false;
    }
    for (unsigned r = 0; r < 3; r++) {
        uint32_t word = z63_disp_reg(s, Z63_DISP_R_MATRIX + 4 * r);

        for (unsigned c = 0; c < 3; c++) {
            m[r * 3 + c] = (int8_t)(word >> (c * 8));
        }
    }
    unsigned rows = MIN(sh, dy0 < h ? h - dy0 : 0);
    hwaddr cneed = (hwaddr)stride * rows, aneed = (hwaddr)astride * rows;
    hwaddr clen = cneed, alen = aneed;
    void *cmap = rows ? address_space_map(&address_space_memory, color, &clen,
                                          false, MEMTXATTRS_UNSPECIFIED) : NULL;
    void *amap = rows ? address_space_map(&address_space_memory, alpha, &alen,
                                          false, MEMTXATTRS_UNSPECIFIED) : NULL;
    if (rows && cmap && amap && clen >= cneed && alen >= aneed) {
        if (dx0 < w) {
            unsigned cw = MIN(sw, w - dx0);
            const uint8_t *cb = (const uint8_t *)cmap;
            const uint8_t *ab = (const uint8_t *)amap;
            for (unsigned y = 0; y < rows; y++) {
                s->yuva_row(cb + (size_t)y * stride, ab + (size_t)y * astride,
                            &dst[(size_t)(dy0 + y) * w + dx0], cw, m);
            }
        }
        address_space_unmap(&address_space_memory, amap, alen, false, 0);
        address_space_unmap(&address_space_memory, cmap, clen, false, 0);
        return true;
    }
    if (amap) { address_space_unmap(&address_space_memory, amap, alen, false, 0); }
    if (cmap) { address_space_unmap(&address_space_memory, cmap, clen, false, 0); }
    crow = g_malloc(stride);
    arow = g_malloc(astride);
    for (unsigned y = 0; y < rows; y++) {
        if (address_space_read(&address_space_memory,
                               color + (uint64_t)y * stride,
                               MEMTXATTRS_UNSPECIFIED, crow, stride) != MEMTX_OK ||
            address_space_read(&address_space_memory,
                               alpha + (uint64_t)y * astride,
                               MEMTXATTRS_UNSPECIFIED, arow, astride) != MEMTX_OK) {
            z63_scanout_refuse(s, "slot %u, bank %u: colour/alpha DMA failed",
                               slot, s->bank);
            return false;
        }
        if (dx0 < w) {
            s->yuva_row(crow, arow, &dst[(dy0+y)*w+dx0],
                        MIN(sw, w-dx0), m);
        }
    }
    return true;
}

/*
 * The direct input: the picture under the slots -- live view. The display
 * driver's direct-source record, sub_402B172C (this image; ../z9-qemu's
 * 402ab478 for the Z 9, same layout), writes +0x200 format (low 5 bits),
 * +0x204, +0x208 size (width low 16, height bits 16..29), +0x250/+0x254
 * the Y and C strides, +0x800/+0x804, +0x268/+0x270/+0x274; sub_402B14F8
 * and sub_402B1588 the Y (+0x210/+0x214) and C (+0x230/+0x234) addresses;
 * +0x100 bits 0 and 1 enable it. The live-view display path programs it
 * from the frame it posts (sub_40CD94B4 -> sub_40CD9A68 -> sub_402BCCB8):
 * format 4, 1024 x 682, strides 1024, Y and C in the RSZ output ring.
 *
 * Format 4 is read as NV12 -- a Y plane and an interleaved U, V plane at
 * half height -- converted with ../z9-qemu's BT.601 integers
 * (engine1548_scanout_fetch), placed at the top left and clipped, without
 * scaling. The slots are then blended over it.
 *
 * Format 0 is the still (playback) source, and it is 4:2:2: one byte of Y
 * a pixel and one byte of interleaved U, V a pixel, chroma at FULL height.
 * Measured on this board entering playback (run obs1, traced with
 * Z63_DISP_TRACE=1): the display driver's direct-source record is
 * repointed at the resized photograph -- Y +0x210 = 0xe295a2200, C +0x230
 * = 0xe2964ca00, exactly the RSZ job's own destination planes
 * (0xa295a231e / 0xa2964cb1e) with the low 9 bits cleared -- and the
 * format word +0x200 becomes 0x200 (format 0) while the size (+0x208 =
 * 1024x682) and both strides (+0x250/+0x254 = 1024) stay as live view left
 * them. The bytes in that surface are what the RSZ engine wrote from A1
 * format 0x71000010, i.e. 4:2:2 with 682 chroma rows; the left inset is
 * 286 bytes = (1024 - 452) / 2, so the 452-wide still is centred. Reading
 * those bytes as anything else yields noise, which is how the reading was
 * checked. No other format-0 source has been seen, so format 0 is taken to
 * mean this one source and nothing else. Other formats are still named
 * once and not drawn.
 */
static bool z63_v02_video_center_enabled(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char *env = getenv("Z63_DISABLE_V02_FIX");
        cached = (env && env[0] && env[0] != '0') ? 0 : 1;
    }
    return cached != 0;
}

static bool z63_scanout_video(Z63Scanout *s, unsigned w, unsigned h,
                              uint32_t *dst)
{
    uint32_t fmt = z63_disp_reg(s, 0x200) & 31;
    uint32_t size = z63_disp_reg(s, 0x208);
    unsigned vw = size & 0xffff, vh = (size >> 16) & 0x3fff;
    unsigned ys = z63_disp_reg(s, 0x250) & 0xffff;
    unsigned cs = z63_disp_reg(s, 0x254) & 0xffff;
    uint64_t ybus = z63_disp_reg(s, 0x210) |
                    ((uint64_t)(z63_disp_reg(s, 0x214) & 0xf) << 32);
    uint64_t cbus = z63_disp_reg(s, 0x230) |
                    ((uint64_t)(z63_disp_reg(s, 0x234) & 0xf) << 32);
    hwaddr yp, cp;
    uint8_t *yrow, *crow;
    g_autofree char *why = NULL;
    /* Format 0 keeps chroma at full height (4:2:2); format 4 halves it
     * (4:2:0). Everything else about the pair is the same. */
    unsigned crow_h = fmt == 0 ? vh : (vh + 1) / 2;

    if ((z63_disp_reg(s, 0x100) & 3) != 3) {
        return false;                           /* not enabled: black */
    }
    yp = z63_scanout_phys(ybus, (uint64_t)ys * vh);
    cp = z63_scanout_phys(cbus, (uint64_t)cs * crow_h);
    if (fmt != 0 && fmt != 4) {
        why = g_strdup_printf("format %u (+0x200), neither 4 (live view) "
                              "nor 0 (the 4:2:2 still source)", fmt);
    } else if (!vw || !vh || (vw & 1) || ys < vw || cs < vw || !yp || !cp) {
        why = g_strdup_printf("%ux%u, strides %u/%u, Y %#" PRIx64 " C %#"
                              PRIx64 " -- not a pair of planes in DRAM",
                              vw, vh, ys, cs, ybus, cbus);
    }
    if (why) {
        if (!s->video_refused || strcmp(s->video_refused, why)) {
            error_report("Z63_SCANOUT: direct input enabled but not drawn: "
                         "%s", why);
            g_free(s->video_refused);
            s->video_refused = g_steal_pointer(&why);
        }
        return false;
    }
    if (s->video_ys < ys) {
        s->video_yrow = g_realloc(s->video_yrow, ys);
        s->video_ys = ys;
    }
    if (s->video_cs < cs) {
        s->video_crow = g_realloc(s->video_crow, cs);
        s->video_cs = cs;
    }
    yrow = s->video_yrow;
    crow = s->video_crow;
    unsigned mode = z63_disp_reg(s, Z63_DISP_R_OUTMODE) & 1u;
    if (mode == 1 && fmt == 4 && vw < w && vh < h) {
        /* EVF canvas (1600x1200) displaying a smaller NV12 source (e.g. 1024x682
         * retained after Video->Photo->EVF): scale-fit horizontally to the EVF
         * viewport width preserving aspect ratio so LiveView fills the EVF. */
        unsigned dh = (unsigned)MIN((uint64_t)h, ((uint64_t)vh * w + vw / 2) / vw);
        if (s->video_sw < vw) {
            s->video_srow = g_realloc(s->video_srow, (size_t)vw * sizeof(uint32_t));
            s->video_sw = vw;
        }
        unsigned last_sy = UINT_MAX;
        for (unsigned dy = 0; dy < dh; dy++) {
            unsigned sy = (unsigned)(((uint64_t)dy * vh) / dh);
            if (sy >= vh) {
                sy = vh - 1;
            }
            if (sy != last_sy) {
                cpu_physical_memory_read(yp + (uint64_t)sy * ys, yrow, ys);
                cpu_physical_memory_read(cp + (uint64_t)(sy / 2) * cs, crow, cs);
                s->video_row(&s->yuv, yrow, crow, s->video_srow, vw);
                last_sy = sy;
            }
            uint32_t *out = &dst[(size_t)dy * w];
            for (unsigned dx = 0; dx < w; dx++) {
                unsigned sx = (unsigned)(((uint64_t)dx * vw) / w);
                out[dx] = s->video_srow[sx < vw ? sx : vw - 1];
            }
        }
    } else {
        unsigned rows = MIN(vh, h);
        unsigned crows = fmt == 0 ? rows : (rows + 1) / 2;
        hwaddr yneed = (hwaddr)ys * rows, cneed = (hwaddr)cs * crows;
        hwaddr ylen = yneed, clen = cneed;
        void *ymap = rows ? address_space_map(&address_space_memory, yp, &ylen,
                                              false, MEMTXATTRS_UNSPECIFIED) : NULL;
        void *cmap = crows ? address_space_map(&address_space_memory, cp, &clen,
                                               false, MEMTXATTRS_UNSPECIFIED) : NULL;
        unsigned cw = vw < w ? vw : w;
        unsigned vy0 = (mode == 0 && fmt == 4 && rows < h &&
                        z63_v02_video_center_enabled()) ? (h - rows) / 2 : 0;
        if (rows && ymap && cmap && ylen >= yneed && clen >= cneed) {
            const uint8_t *yb = (const uint8_t *)ymap;
            const uint8_t *cb = (const uint8_t *)cmap;
            for (unsigned y = 0; y < rows; y++) {
                unsigned cy = fmt == 0 ? y : (y >> 1);
                s->video_row(&s->yuv, yb + (size_t)y * ys, cb + (size_t)cy * cs,
                             &dst[(size_t)(vy0 + y) * w], cw);
            }
        } else {
            for (unsigned y = 0; y < rows; y++) {
                cpu_physical_memory_read(yp + (uint64_t)y * ys, yrow, ys);
                if (fmt == 0 || !(y & 1)) {
                    cpu_physical_memory_read(cp + (uint64_t)(fmt == 0 ? y : y / 2) *
                                             cs, crow, cs);
                }
                s->video_row(&s->yuv, yrow, crow, &dst[(size_t)(vy0 + y) * w], cw);
            }
        }
        if (cmap) { address_space_unmap(&address_space_memory, cmap, clen, false, 0); }
        if (ymap) { address_space_unmap(&address_space_memory, ymap, ylen, false, 0); }
    }
    if (!s->video_reported || s->video_format != fmt) {
        s->video_reported = true;
        s->video_format = fmt;
        error_report("Z63_SCANOUT: direct input under the slots -- %ux%u %s, "
                     "Y %#" PRIx64 " C %#" PRIx64 ", strides %u/%u",
                     vw, vh, fmt == 0 ? "YUV 4:2:2 (the still source)"
                                     : "NV12 (live view)",
                     ybus, cbus, ys, cs);
    }
    s->frames_video++;
    return true;
}

/* Direct writes must not disturb the previous surface on an all-refused
 * frame. Mirror the existing per-slot acceptance checks without side effects.
 * Registers/latched planes remain stable under the scanout timer's BQL. */
static bool z63_scanout_drawable(Z63Scanout *s, unsigned fmt, unsigned enable)
{
    for (unsigned slot = 0; slot < Z63_DISP_SLOTS; slot++) {
        unsigned sw, sh, stride;
        uint64_t base;
        if (!(enable & (1u << slot))) {
            continue;
        }
        z63_disp_pair(z63_disp_reg(s, Z63_DISP_R_ROIEXT+4*slot), &sw, &sh);
        stride = z63_disp_reg(s, Z63_DISP_R_STRIDE+4*slot) & 0xffff;
        unsigned o = slot ? Z63_DISP_R_ADDRN_LO+8*(slot-1) : Z63_DISP_R_ADDR0_LO;
        base = z63_disp_reg(s,o) | ((uint64_t)z63_disp_reg(s,o+4) << 32);
        if (!sw || !sh || !stride || !base) {
            continue;
        }
        if (fmt == 6) {
            o = Z63_DISP_R_ALPHA_LO+8*slot;
            uint64_t abus = z63_disp_reg(s,o) |
                            ((uint64_t)(z63_disp_reg(s,o+4)&0xf) << 32);
            unsigned astride = z63_disp_reg(s,Z63_DISP_R_ASTRIDE+4*slot)&0xffff;
            if (!z63_scanout_phys(base,(uint64_t)stride*sh) ||
                !z63_scanout_phys(abus,(uint64_t)astride*sh) ||
                stride < sw*2 || astride < sw || (sw&1)) {
                continue;
            }
        }
        return true;
    }
    return false;
}

/* Compute dirty row bounds of enabled hardware AF/AI rectangles (+0x1800..+0x1b24). */
static void z63_scanout_hw_rects_bounds(const uint32_t *r, unsigned width,
                                        unsigned height,
                                        unsigned *out_y0, unsigned *out_y1)
{
    uint32_t var_en = r[0x1b10 / 4];
    uint32_t fix_lo = r[0x1b24 / 4];
    uint32_t fix_hi = r[0x1b20 / 4];

    if (fix_lo || fix_hi) {
        uint32_t fdim = r[0x1b00 / 4];
        uint32_t fth = r[0x1b04 / 4];
        unsigned fw = fdim & 0xffffu;
        unsigned fh = (fdim >> 16) & 0x3fffu;
        unsigned ftx = fth & 0x3fu;
        unsigned fty = (fth >> 16) & 0x3fu;
        if (fw && fh && (ftx || fty)) {
            for (unsigned j = 0; j < 64; j++) {
                uint32_t mask = (j < 32) ? fix_lo : fix_hi;
                if (!(mask & (1u << (j & 31)))) {
                    continue;
                }
                uint32_t fpos = r[(0x1a00 + j * 4) / 4];
                unsigned x0 = fpos & 0xffffu;
                unsigned y0 = (fpos >> 16) & 0x3fffu;
                if (x0 < width && y0 < height) {
                    unsigned y1 = MIN(height, y0 + fh + fty);
                    if (y1 > y0) {
                        *out_y0 = MIN(*out_y0, y0);
                        *out_y1 = MAX(*out_y1, y1 - 1);
                    }
                }
            }
        }
    }
    if (var_en) {
        for (unsigned i = 0; i < 32; i++) {
            if (!(var_en & (1u << i))) {
                continue;
            }
            uint32_t pos = r[(0x1800 + i * 4) / 4];
            uint32_t dim = r[(0x1880 + i * 4) / 4];
            uint32_t th = r[(0x1900 + i * 4) / 4];
            unsigned x0 = pos & 0xffffu;
            unsigned y0 = (pos >> 16) & 0x3fffu;
            unsigned rw = dim & 0xffffu;
            unsigned rh = (dim >> 16) & 0x3fffu;
            unsigned ty = th & 0x3fu;
            unsigned tx = (th >> 16) & 0x3fu;
            if (rw && rh && (tx || ty) && x0 < width && y0 < height) {
                unsigned y1 = MIN(height, y0 + rh + ty);
                if (y1 > y0) {
                    *out_y0 = MIN(*out_y0, y0);
                    *out_y1 = MAX(*out_y1, y1 - 1);
                }
            }
        }
    }
}

static inline bool z63_scanout_row_all_zero(const uint8_t *p, unsigned n)
{
    unsigned i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t v;
        memcpy(&v, p + i, 8);
        if (v) {
            return false;
        }
    }
    for (; i < n; i++) {
        if (p[i]) {
            return false;
        }
    }
    return true;
}

/* Fast check whether an alpha row is 100% opaque (every byte == 0xff). */
static inline bool z63_scanout_row_all_opaque(const uint8_t *p, unsigned n)
{
    unsigned x = 0;
#if defined(__AVX2__)
    const __m256i ff = _mm256_set1_epi8((char)0xff);
    for (; x + 32 <= n; x += 32) {
        __m256i v = _mm256_loadu_si256((const __m256i *)(p + x));
        if (_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, ff)) != -1) {
            return false;
        }
    }
#endif
    for (; x + 8 <= n; x += 8) {
        uint64_t v;
        memcpy(&v, p + x, 8);
        if (v != UINT64_MAX) {
            return false;
        }
    }
    for (; x < n; x++) {
        if (p[x] != 0xffu) {
            return false;
        }
    }
    return true;
}

/* Two-tier exact shadow-plane dirty composition + row-level dirty skip for the
 * standard single-slot Format-6 YUVA OSD (+ optional direct NV12/422 video +
 * Lane-1 indexed + HW AF/AI rects). Returns true if the frame was handled
 * (bit-identical to the reference full path); false falls back cleanly. */
/* Resolve guest physical range to RAM address when DIRTY_MEMORY_VGA is active. */
static inline bool z63_scanout_vga_resolve(hwaddr phys, hwaddr len,
                                           ram_addr_t *out_mr_ram,
                                           ram_addr_t *out_ram)
{
    if (!len) {
        return false;
    }
    hwaddr xlat = 0, plen = len;
    RCU_READ_LOCK_GUARD();
    MemoryRegion *mr = address_space_translate(&address_space_memory, phys,
                                               &xlat, &plen, false,
                                               MEMTXATTRS_UNSPECIFIED);
    if (!mr || !memory_region_is_ram(mr) || plen < len) {
        return false;
    }
    if (!(memory_region_get_dirty_log_mask(mr) & (1u << DIRTY_MEMORY_VGA))) {
        return false;
    }
    ram_addr_t raddr = memory_region_get_ram_addr(mr);
    if (raddr == RAM_ADDR_INVALID) {
        return false;
    }
    if (out_mr_ram) {
        *out_mr_ram = raddr;
    }
    *out_ram = raddr + xlat;
    return true;
}

static inline bool z63_scanout_spans_overlap(hwaddr a0, hwaddr alen,
                                             hwaddr b0, hwaddr blen)
{
    return alen && blen && a0 < b0 + blen && b0 < a0 + alen;
}

/* Cross-subsystem invalidation hook: called by RSZ raw_pipeline_tick
 * BEFORE clearing global DIRTY_MEMORY_VGA bits on [phys, phys+len). */
static void z63_scanout_invalidate_phys_range(Z63Scanout *s,
                                              hwaddr phys, hwaddr len)
{
    if (!s || !len) {
        return;
    }
    if (s->fc.vid_y_pt.valid &&
        z63_scanout_spans_overlap(s->fc.vid_y_pt.phys, s->fc.vid_y_pt.len,
                                  phys, len)) {
        s->fc.vid_y_pt.valid = false;
        s->fc.vid_valid = false;
        s->fc.vid_uid = 0;
    }
    if (s->fc.vid_c_pt.valid &&
        z63_scanout_spans_overlap(s->fc.vid_c_pt.phys, s->fc.vid_c_pt.len,
                                  phys, len)) {
        s->fc.vid_c_pt.valid = false;
        s->fc.vid_valid = false;
        s->fc.vid_uid = 0;
    }
    for (unsigned i = 0; i < Z63_YUVA_RING_SLOTS; i++) {
        Z63YuvaSlot *ys = &s->fc.yuva_ring[i];
        if (!ys->valid) {
            continue;
        }
        if (z63_scanout_spans_overlap(ys->cphys, ys->cneed, phys, len) ||
            z63_scanout_spans_overlap(ys->aphys, ys->aneed, phys, len)) {
            ys->valid = false;
            ys->c_pt.valid = false;
            ys->a_pt.valid = false;
            if ((int)i == s->fc.active_yuva_slot) {
                s->fc.active_yuva_slot = -1;
                s->fc.valid = false;
            }
        }
    }
}

/* Arm tracker on a plane BEFORE reading its pixels (race-free clear-before-read).
 * Clears strictly interior whole 4KB pages only; partial head/tail boundary
 * slices (<= 4095 B each) are shadowed in L1 so adjacent planes sharing a
 * 4KB boundary page (e.g. YUVA color/alpha at 0xa1ea53400) never alias. */
static bool z63_plane_arm(Z63Scanout *s, Z63PlaneTracker *pt, hwaddr phys,
                          size_t len, const uint8_t *host_ptr)
{
    ram_addr_t mr_ram_addr = 0, ram_start = 0;
    if (!z63_scanout_vga_resolve(phys, len, &mr_ram_addr, &ram_start)) {
        pt->valid = false;
        return false;
    }
    const size_t psize = TARGET_PAGE_SIZE;
    const unsigned pbits = TARGET_PAGE_BITS;
    const ram_addr_t pmask = ~((ram_addr_t)psize - 1);
    ram_addr_t ram_end = ram_start + len;
    ram_addr_t in_start = (ram_start + psize - 1) & pmask;
    ram_addr_t in_end = ram_end & pmask;
    size_t head_len = (in_start > ram_start) ?
                      (size_t)MIN(ram_end - ram_start, in_start - ram_start) : 0;
    size_t tail_len = (in_end >= in_start && ram_end > in_end) ?
                      (size_t)(ram_end - in_end) : 0;
    if (head_len > sizeof(pt->head_shadow) || tail_len > sizeof(pt->tail_shadow)) {
        pt->valid = false;
        return false;
    }
    unsigned n_in_pages = (in_end > in_start) ?
                          (unsigned)((in_end - in_start) >> pbits) : 0;

    if (n_in_pages) {
        size_t words = ((size_t)n_in_pages + 63u) / 64u;
        if (words > pt->dirty_cap_words) {
            pt->dirty_bits = g_renew(uint64_t, pt->dirty_bits, words);
            pt->dirty_cap_words = words;
        }
        if (s && s->vga_clear_cb) {
            s->vga_clear_cb(s->vga_clear_opaque, phys, len);
        }
        physical_memory_test_and_clear_dirty(
            in_start, (ram_addr_t)n_in_pages << TARGET_PAGE_BITS,
            DIRTY_MEMORY_VGA);
    }
    if (head_len) {
        memcpy(pt->head_shadow, host_ptr, head_len);
    }
    if (tail_len) {
        memcpy(pt->tail_shadow, host_ptr + len - tail_len, tail_len);
    }
    pt->valid = true;
    pt->phys = phys;
    pt->len = len;
    pt->mr_ram_addr = mr_ram_addr;
    pt->ram_start = ram_start;
    pt->in_start = in_start;
    pt->n_in_pages = n_in_pages;
    pt->head_len = head_len;
    pt->tail_len = tail_len;
    pt->any_dirty = false;
    pt->head_dirty = false;
    pt->tail_dirty = false;
    return true;
}

/* Fast single-RCU-section check whether ANY page in [in_start, +n_pages) is dirty. */
static inline bool z63_vga_any_dirty_pages(ram_addr_t in_start, unsigned n_pages,
                                           unsigned pbits)
{
    if (!n_pages) {
        return false;
    }
    unsigned long page = in_start >> pbits;
    unsigned long end = page + n_pages;
    bool dirty = false;
    WITH_RCU_READ_LOCK_GUARD() {
        DirtyMemoryBlocks *blocks =
            qatomic_rcu_read(&ram_list.dirty_memory[DIRTY_MEMORY_VGA]);
        unsigned long idx = page / DIRTY_MEMORY_BLOCK_SIZE;
        unsigned long offset = page % DIRTY_MEMORY_BLOCK_SIZE;
        unsigned long base = page - offset;
        while (page < end) {
            unsigned long next = MIN(end, base + DIRTY_MEMORY_BLOCK_SIZE);
            unsigned long num = next - base;
            if (find_next_bit(blocks->blocks[idx], num, offset) < num) {
                dirty = true;
                break;
            }
            page = next;
            idx++;
            offset = 0;
            base += DIRTY_MEMORY_BLOCK_SIZE;
        }
    }
    return dirty;
}

/* Probe interior pages via single-RCU find_next_bit(), then selectively clear
 * ONLY dirty runs BEFORE caller reads guest pixels. Clean ticks cost ~15 ns,
 * 0 clears, and 0 TLB flushes. */
static bool z63_plane_probe_clear_bits(Z63Scanout *s, Z63PlaneTracker *pt,
                                       const uint8_t *host_ptr,
                                       ram_addr_t *out_cl_start,
                                       ram_addr_t *out_cl_end)
{
    *out_cl_start = 0;
    *out_cl_end = 0;
    bool head_dirty = pt->head_len &&
                      memcmp(pt->head_shadow, host_ptr, pt->head_len) != 0;
    bool tail_dirty = pt->tail_len &&
                      memcmp(pt->tail_shadow, host_ptr + pt->len - pt->tail_len,
                             pt->tail_len) != 0;
    bool in_dirty = false;
    unsigned n = pt->n_in_pages;
    const unsigned pbits = TARGET_PAGE_BITS;
    if (n && z63_vga_any_dirty_pages(pt->in_start, n, pbits)) {
        if (s && s->vga_clear_cb) {
            s->vga_clear_cb(s->vga_clear_opaque, pt->phys, pt->len);
        }
        size_t words = ((size_t)n + 63u) / 64u;
        memset(pt->dirty_bits, 0, words * sizeof(uint64_t));
        unsigned long first_page = pt->in_start >> pbits;
        unsigned long page = first_page;
        unsigned long end = first_page + n;
        unsigned first_dirty = n, last_dirty = 0;
        WITH_RCU_READ_LOCK_GUARD() {
            DirtyMemoryBlocks *blocks =
                qatomic_rcu_read(&ram_list.dirty_memory[DIRTY_MEMORY_VGA]);
            unsigned long idx = page / DIRTY_MEMORY_BLOCK_SIZE;
            unsigned long offset = page % DIRTY_MEMORY_BLOCK_SIZE;
            unsigned long base = page - offset;
            while (page < end) {
                unsigned long next = MIN(end, base + DIRTY_MEMORY_BLOCK_SIZE);
                unsigned long num = next - base;
                unsigned long pos = offset;
                while (pos < num) {
                    unsigned long found = find_next_bit(blocks->blocks[idx], num, pos);
                    if (found >= num) {
                        break;
                    }
                    clear_bit_atomic(found, blocks->blocks[idx]);
                    unsigned rel = (unsigned)((base + found) - first_page);
                    pt->dirty_bits[rel >> 6] |= (1ULL << (rel & 63u));
                    if (rel < first_dirty) { first_dirty = rel; }
                    if (rel > last_dirty) { last_dirty = rel; }
                    in_dirty = true;
                    pos = found + 1;
                }
                page = next;
                idx++;
                offset = 0;
                base += DIRTY_MEMORY_BLOCK_SIZE;
            }
        }
        if (in_dirty) {
            *out_cl_start = pt->in_start + ((ram_addr_t)first_dirty << pbits);
            *out_cl_end = pt->in_start + ((ram_addr_t)(last_dirty + 1) << pbits);
        }
    }
    if (head_dirty) {
        memcpy(pt->head_shadow, host_ptr, pt->head_len);
    }
    if (tail_dirty) {
        memcpy(pt->tail_shadow, host_ptr + pt->len - pt->tail_len, pt->tail_len);
    }
    pt->head_dirty = head_dirty;
    pt->tail_dirty = tail_dirty;
    pt->any_dirty = head_dirty || tail_dirty || in_dirty;
    return pt->any_dirty;
}

static bool z63_plane_probe_and_clear(Z63Scanout *s, Z63PlaneTracker *pt,
                                      const uint8_t *host_ptr)
{
    ram_addr_t cl0 = 0, cl1 = 0;
    bool dirty = z63_plane_probe_clear_bits(s, pt, host_ptr, &cl0, &cl1);
    if (cl1 > cl0) {
        physical_memory_dirty_bits_cleared(cl0, cl1 - cl0);
    }
    return dirty;
}

/* Probe two planes (e.g. contiguous YUVA color+alpha) and coalesce their
 * TLB_NOTDIRTY flush into a single cross-vCPU lock acquisition when adjacent. */
static void z63_plane_probe_pair_and_clear(Z63Scanout *s,
                                           Z63PlaneTracker *pt1, const uint8_t *h1,
                                           Z63PlaneTracker *pt2, const uint8_t *h2,
                                           bool *d1_out, bool *d2_out)
{
    ram_addr_t a0 = 0, a1 = 0, b0 = 0, b1 = 0;
    *d1_out = z63_plane_probe_clear_bits(s, pt1, h1, &a0, &a1);
    *d2_out = z63_plane_probe_clear_bits(s, pt2, h2, &b0, &b1);
    if (a1 > a0 && b1 > b0) {
        ram_addr_t lo = MIN(a0, b0);
        ram_addr_t hi = MAX(a1, b1);
        ram_addr_t gap = (b0 > a1) ? (b0 - a1) : ((a0 > b1) ? (a0 - b1) : 0);
        ram_addr_t p1s = pt1->ram_start, p1e = pt1->ram_start + pt1->len;
        ram_addr_t p2s = pt2->ram_start, p2e = pt2->ram_start + pt2->len;
        ram_addr_t plane_gap = (p2s > p1e) ? (p2s - p1e)
                             : ((p1s > p2e) ? (p1s - p2e) : 0);
        bool same_mr = (pt1->mr_ram_addr == pt2->mr_ram_addr);
        if (same_mr && (gap <= 16384 || plane_gap <= 65536)) {
            physical_memory_dirty_bits_cleared(lo, hi - lo);
        } else {
            physical_memory_dirty_bits_cleared(a0, a1 - a0);
            physical_memory_dirty_bits_cleared(b0, b1 - b0);
        }
    } else if (a1 > a0) {
        physical_memory_dirty_bits_cleared(a0, a1 - a0);
    } else if (b1 > b0) {
        physical_memory_dirty_bits_cleared(b0, b1 - b0);
    }
}

static inline bool z63_plane_row_dirty(const Z63PlaneTracker *pt,
                                       size_t byte_off, size_t row_bytes)
{
    if (!pt->valid || !pt->any_dirty || !row_bytes) {
        return false;
    }
    size_t row_end = byte_off + row_bytes;
    if (pt->head_dirty && byte_off < pt->head_len) {
        return true;
    }
    size_t tail_start = pt->len - pt->tail_len;
    if (pt->tail_dirty && row_end > tail_start) {
        return true;
    }
    if (pt->n_in_pages) {
        size_t a = MAX(byte_off, pt->head_len);
        size_t b = MIN(row_end, tail_start);
        if (a < b) {
            const unsigned pbits = TARGET_PAGE_BITS;
            unsigned p0 = (unsigned)((a - pt->head_len) >> pbits);
            unsigned p1 = (unsigned)((b - 1 - pt->head_len) >> pbits);
            for (unsigned i = p0; i <= p1; i++) {
                if (pt->dirty_bits[i >> 6] & (1ULL << (i & 63u))) {
                    return true;
                }
            }
        }
    }
    return false;
}

/* Read-only check whether a tracked plane was modified concurrently (for Z63_SCANOUT_VERIFY). */
static bool z63_plane_still_clean(const Z63PlaneTracker *pt, const uint8_t *host_ptr)
{
    if (!pt->valid) {
        return false;
    }
    if (pt->head_len && memcmp(pt->head_shadow, host_ptr, pt->head_len) != 0) {
        return false;
    }
    if (pt->tail_len &&
        memcmp(pt->tail_shadow, host_ptr + pt->len - pt->tail_len, pt->tail_len) != 0) {
        return false;
    }
    return !z63_vga_any_dirty_pages(pt->in_start, pt->n_in_pages, TARGET_PAGE_BITS);
}

static bool z63_scanout_fast_try(Z63Scanout *s, unsigned mode,
                                 unsigned w, unsigned h, unsigned fmt,
                                 unsigned enable, uint32_t *dst, bool prof_on,
                                 unsigned *out_drawn, bool *out_bank_fetched,
                                 bool *out_unchanged,
                                 unsigned *out_upd_y0, unsigned *out_upd_y1)
{
    if (!s->fast_enable || fmt != 6 || !enable || (enable & (enable - 1)) != 0) {
        return false;
    }
    unsigned slot = (unsigned)ctz32(enable);
    unsigned ox, oy, sw, sh, px, py;
    z63_disp_pair(z63_disp_reg(s, Z63_DISP_R_ORIGIN), &ox, &oy);
    z63_disp_pair(z63_disp_reg(s, Z63_DISP_R_ROIEXT + 4 * slot), &sw, &sh);
    z63_disp_pair(z63_disp_reg(s, Z63_DISP_R_PLACE + 4 * slot), &px, &py);
    if (ox != 0 || oy != 0 || px != 0 || py != 0 || sw != w || sh != h ||
        (sw & 1u) != 0 || !w || !h) {
        return false;
    }
    unsigned stride = z63_disp_reg(s, Z63_DISP_R_STRIDE + 4 * slot) & 0xffffu;
    unsigned astride = z63_disp_reg(s, Z63_DISP_R_ASTRIDE + 4 * slot) & 0xffffu;
    uint64_t base = (slot == 0)
        ? (z63_disp_reg(s, Z63_DISP_R_ADDR0_LO) |
           ((uint64_t)z63_disp_reg(s, Z63_DISP_R_ADDR0_HI) << 32))
        : (z63_disp_reg(s, Z63_DISP_R_ADDRN_LO + 8 * (slot - 1)) |
           ((uint64_t)z63_disp_reg(s, Z63_DISP_R_ADDRN_LO + 8 * (slot - 1) + 4) << 32));
    uint64_t abus = z63_disp_reg(s, Z63_DISP_R_ALPHA_LO + 8 * slot) |
                    ((uint64_t)z63_disp_reg(s, Z63_DISP_R_ALPHA_LO + 8 * slot + 4) << 32);
    if (stride < sw * 2 || astride < sw || !base || !abus) {
        return false;
    }
    hwaddr yuva_cphys = z63_scanout_phys(base, (uint64_t)stride * h);
    hwaddr yuva_aphys = z63_scanout_phys(abus, (uint64_t)astride * h);
    if (!yuva_cphys || !yuva_aphys ||
        z63_scanout_spans_overlap(yuva_cphys, (hwaddr)stride * h,
                                  yuva_aphys, (hwaddr)astride * h)) {
        return false;
    }
    int m[9];
    for (unsigned r = 0; r < 3; r++) {
        uint32_t roww = z63_disp_reg(s, Z63_DISP_R_MATRIX + 4 * r);
        m[r * 3 + 0] = (int8_t)(roww & 0xff);
        m[r * 3 + 1] = (int8_t)((roww >> 8) & 0xff);
        m[r * 3 + 2] = (int8_t)((roww >> 16) & 0xff);
    }

    /* Check optional direct video plane under the YUVA slot. */
    bool vid_active = false;
    unsigned vfmt = 0, vw = 0, vh = 0, ys = 0, cs = 0;
    unsigned vrows = 0, vcrows = 0, vcw = 0;
    uint64_t ybus = 0, cbus = 0;
    hwaddr yp = 0, cp = 0;
    if ((z63_disp_reg(s, 0x100) & 3) == 3) {
        vfmt = z63_disp_reg(s, 0x200) & 31u;
        uint32_t vsz = z63_disp_reg(s, 0x208);
        vw = vsz & 0xffffu;
        vh = (vsz >> 16) & 0x3fffu;
        ys = z63_disp_reg(s, 0x250) & 0xffffu;
        cs = z63_disp_reg(s, 0x254) & 0xffffu;
        ybus = z63_disp_reg(s, 0x210) |
               ((uint64_t)(z63_disp_reg(s, 0x214) & 0xf) << 32);
        cbus = z63_disp_reg(s, 0x230) |
               ((uint64_t)(z63_disp_reg(s, 0x234) & 0xf) << 32);
        unsigned crow_h = vfmt == 0 ? vh : (vh + 1) / 2;
        yp = z63_scanout_phys(ybus, (uint64_t)ys * vh);
        cp = z63_scanout_phys(cbus, (uint64_t)cs * crow_h);
        if ((vfmt != 0 && vfmt != 4) || !vw || !vh || (vw & 1) ||
            ys < vw || cs < vw || !yp || !cp) {
            return false; /* Let standard path emit video refusal diagnostic */
        }
        if (mode == 1 && vfmt == 4 && vw < w && vh < h) {
            return false; /* EVF software upscale handled by reference path */
        }
        vid_active = true;
        vrows = MIN(vh, h);
        vcrows = vfmt == 0 ? vrows : (vrows + 1) / 2;
        vcw = MIN(vw, w);
        hwaddr yspan = (hwaddr)ys * vrows, cspan = (hwaddr)cs * vcrows;
        if (z63_scanout_spans_overlap(yp, yspan, cp, cspan) ||
            z63_scanout_spans_overlap(yp, yspan, yuva_cphys, (hwaddr)stride * h) ||
            z63_scanout_spans_overlap(yp, yspan, yuva_aphys, (hwaddr)astride * h) ||
            z63_scanout_spans_overlap(cp, cspan, yuva_cphys, (hwaddr)stride * h) ||
            z63_scanout_spans_overlap(cp, cspan, yuva_aphys, (hwaddr)astride * h)) {
            return false;
        }
    }

    /* Map YUVA and (if active) video planes zero-copy (does not read pixels). */
    hwaddr yuva_cneed = (hwaddr)stride * h, yuva_aneed = (hwaddr)astride * h;
    hwaddr yuva_clen = yuva_cneed, yuva_alen = yuva_aneed;
    void *ycmap = address_space_map(&address_space_memory, yuva_cphys,
                                    &yuva_clen, false, MEMTXATTRS_UNSPECIFIED);
    void *yamap = address_space_map(&address_space_memory, yuva_aphys,
                                    &yuva_alen, false, MEMTXATTRS_UNSPECIFIED);
    if (!ycmap || !yamap || yuva_clen < yuva_cneed || yuva_alen < yuva_aneed) {
        if (yamap) { address_space_unmap(&address_space_memory, yamap, yuva_alen, false, 0); }
        if (ycmap) { address_space_unmap(&address_space_memory, ycmap, yuva_clen, false, 0); }
        return false;
    }
    hwaddr vyneed = 0, vcneed = 0, vylen = 0, vclen = 0;
    void *vymap = NULL, *vcmap = NULL;
    if (vid_active) {
        vyneed = (hwaddr)ys * vrows;
        vcneed = (hwaddr)cs * vcrows;
        vylen = vyneed;
        vclen = vcneed;
        vymap = vrows ? address_space_map(&address_space_memory, yp, &vylen,
                                          false, MEMTXATTRS_UNSPECIFIED) : NULL;
        vcmap = vcrows ? address_space_map(&address_space_memory, cp, &vclen,
                                           false, MEMTXATTRS_UNSPECIFIED) : NULL;
        if (!vymap || !vcmap || vylen < vyneed || vclen < vcneed) {
            if (vcmap) { address_space_unmap(&address_space_memory, vcmap, vclen, false, 0); }
            if (vymap) { address_space_unmap(&address_space_memory, vymap, vylen, false, 0); }
            address_space_unmap(&address_space_memory, yamap, yuva_alen, false, 0);
            address_space_unmap(&address_space_memory, ycmap, yuva_clen, false, 0);
            return false;
        }
    }

    const uint8_t *yb = (const uint8_t *)vymap;
    const uint8_t *cb = (const uint8_t *)vcmap;
    const uint8_t *ycb = (const uint8_t *)ycmap;
    const uint8_t *yab = (const uint8_t *)yamap;

    /* Preserve exact video_reported & frames_video / last_video_active semantics. */
    if (vid_active) {
        if (!s->video_reported || s->video_format != vfmt) {
            s->video_reported = true;
            s->video_format = vfmt;
            error_report("Z63_SCANOUT: direct input under the slots -- %ux%u %s, "
                         "Y %#" PRIx64 " C %#" PRIx64 ", strides %u/%u",
                         vw, vh, vfmt == 0 ? "YUV 4:2:2 (the still source)"
                                           : "NV12 (live view)",
                         ybus, cbus, ys, cs);
        }
        s->frames_video++;
        if (!s->last_video_active) {
            if (mode == 1) {
                s->force_evf_dump = true;
            } else {
                s->force_dump = true;
            }
        }
    }
    s->last_video_active = vid_active;

    size_t base_bytes = (size_t)w * h * 4;
    bool geom_match = s->fc.valid &&
                      s->fc.unit == s->unit && s->fc.mode == mode &&
                      s->fc.w == w && s->fc.h == h &&
                      s->fc.last_dst == dst &&
                      s->fc.yuva_slot == slot &&
                      s->fc.yuva_sw == sw && s->fc.yuva_sh == sh &&
                      s->fc.yuva_stride == stride && s->fc.yuva_astride == astride &&
                      memcmp(s->fc.yuva_m, m, sizeof(m)) == 0;
    if (!geom_match) {
        z63_scanout_fc_invalidate(s, false);
        if ((size_t)w * 4 > s->fc.tmp_row_cap) {
            s->fc.tmp_row = g_realloc(s->fc.tmp_row, (size_t)w * 4);
            memset(s->fc.tmp_row, 0, (size_t)w * 4);
            s->fc.tmp_row_cap = (size_t)w * 4;
        }
        if (base_bytes > s->fc.vid_comp_cap) {
            s->fc.vid_comp = g_realloc(s->fc.vid_comp, base_bytes);
            s->fc.vid_comp_cap = base_bytes;
        }
        if (h > s->fc.vid_row_cap) {
            s->fc.vid_row_epoch = g_renew(uint64_t, s->fc.vid_row_epoch, h);
            s->fc.vid_row_cap = h;
        }
        if (h > s->fc.dst_row_cap) {
            s->fc.dst_row_epoch = g_renew(uint64_t, s->fc.dst_row_epoch, h);
            s->fc.dst_row_cap = h;
        }
        memset(s->fc.dst_row_epoch, 0, (size_t)h * sizeof(uint64_t));
        s->fc.unit = s->unit;
        s->fc.mode = mode;
        s->fc.w = w;
        s->fc.h = h;
        s->fc.last_dst = dst;
        s->fc.yuva_slot = slot;
        s->fc.yuva_sw = sw;
        s->fc.yuva_sh = sh;
        s->fc.yuva_stride = stride;
        s->fc.yuva_astride = astride;
        memcpy(s->fc.yuva_m, m, sizeof(m));
    }

    /* Step 1A: Maintain cached decoded video background (vid_comp). */
    uint64_t t_v0 = prof_on ? z63_scanout_now_ns() : 0;
    uint64_t cur_vid_uid = (vid_active && s->video_uid_cb) ?
        s->video_uid_cb(s->video_uid_opaque, yp, cp, vyneed, vcneed) : 0;
    bool vid_meta_match = s->fc.vid_valid &&
                          s->fc.vid_active == vid_active &&
                          (!vid_active || (s->fc.vid_fmt == vfmt &&
                                           s->fc.vid_vw == vw && s->fc.vid_vh == vh &&
                                           s->fc.vid_ys == ys && s->fc.vid_cs == cs));
    bool vid_full_update = !vid_meta_match;
    if (vid_meta_match && vid_active) {
        if (cur_vid_uid != 0 && s->fc.vid_uid != 0 && cur_vid_uid == s->fc.vid_uid) {
            /* Rotating identical RSZ LiveView ring buffer: 0 DRAM reads, 0 video decode. */
        } else if (cur_vid_uid == 0 && s->fc.vid_uid == 0 &&
                   s->fc.vid_y_pt.valid && s->fc.vid_c_pt.valid &&
                   s->fc.vid_y_pt.phys == yp && s->fc.vid_y_pt.len == vyneed &&
                   s->fc.vid_c_pt.phys == cp && s->fc.vid_c_pt.len == vcneed) {
            bool yd = z63_plane_probe_and_clear(s, &s->fc.vid_y_pt, yb);
            bool cd = z63_plane_probe_and_clear(s, &s->fc.vid_c_pt, cb);
            if (yd || cd) {
                uint64_t ve = ++s->fc.epoch_seq;
                bool any_vrow = false;
                unsigned vy0 = (mode == 0 && vfmt == 4 && vrows < h &&
                                z63_v02_video_center_enabled()) ? (h - vrows) / 2 : 0;
                for (unsigned y = 0; y < vrows; y++) {
                    unsigned cy = (vfmt == 0) ? y : (y >> 1);
                    if (z63_plane_row_dirty(&s->fc.vid_y_pt, (size_t)y * ys, vcw) ||
                        z63_plane_row_dirty(&s->fc.vid_c_pt, (size_t)cy * cs, vcw)) {
                        uint32_t *vr = s->fc.vid_comp + (size_t)(vy0 + y) * w;
                        s->video_row(&s->yuv, yb + (size_t)y * ys,
                                     cb + (size_t)cy * cs, vr, vcw);
                        if (vcw < w) {
                            memset(vr + vcw, 0, (size_t)(w - vcw) * 4);
                        }
                        s->fc.vid_row_epoch[vy0 + y] = ve;
                        any_vrow = true;
                    }
                }
                if (any_vrow) {
                    s->fc.vid_epoch = ve;
                }
            }
        } else {
            vid_full_update = true;
        }
    }
    if (vid_full_update) {
        s->fc.vid_uid = cur_vid_uid;
        if (vid_active && cur_vid_uid == 0) {
            z63_plane_arm(s, &s->fc.vid_y_pt, yp, vyneed, yb);
            z63_plane_arm(s, &s->fc.vid_c_pt, cp, vcneed, cb);
        } else {
            s->fc.vid_y_pt.valid = false;
            s->fc.vid_c_pt.valid = false;
        }
        if (vid_active) {
            if (vrows < h || vcw < w) {
                memset(s->fc.vid_comp, 0, base_bytes);
            }
            unsigned vy0 = (mode == 0 && vfmt == 4 && vrows < h &&
                            z63_v02_video_center_enabled()) ? (h - vrows) / 2 : 0;
            for (unsigned y = 0; y < vrows; y++) {
                unsigned cy = (vfmt == 0) ? y : (y >> 1);
                s->video_row(&s->yuv, yb + (size_t)y * ys,
                             cb + (size_t)cy * cs,
                             s->fc.vid_comp + (size_t)(vy0 + y) * w, vcw);
            }
        } else {
            /* !vid_active uses L1 memset(0) per dirty row; no 2.79 MB DRAM write. */
        }
        uint64_t ve = ++s->fc.epoch_seq;
        s->fc.vid_epoch = ve;
        for (unsigned y = 0; y < h; y++) {
            s->fc.vid_row_epoch[y] = ve;
        }
        s->fc.vid_valid = true;
        s->fc.vid_active = vid_active;
        s->fc.vid_fmt = vfmt;
        s->fc.vid_vw = vw;
        s->fc.vid_vh = vh;
        s->fc.vid_ys = ys;
        s->fc.vid_cs = cs;
    }
    uint64_t t_y0 = prof_on ? z63_scanout_now_ns() : 0;
    if (prof_on) { s->prof.video_ns += t_y0 - t_v0; }

    /* Step 1B: 4-slot YUVA double-buffer ring with zero-collision row_epoch
     * and zero duplicate base_comp copy (cur_base_comp aliases active slot). */
    int hit_idx = -1;
    for (unsigned i = 0; i < Z63_YUVA_RING_SLOTS; i++) {
        Z63YuvaSlot *yslot = &s->fc.yuva_ring[i];
        if (yslot->valid && yslot->cphys == yuva_cphys && yslot->aphys == yuva_aphys &&
            yslot->cneed == yuva_cneed && yslot->aneed == yuva_aneed &&
            yslot->c_pt.valid && yslot->a_pt.valid) {
            hit_idx = (int)i;
            break;
        }
    }

    const uint32_t *prev_base =
        (s->fc.valid && s->fc.active_yuva_slot >= 0 &&
         (unsigned)s->fc.active_yuva_slot < Z63_YUVA_RING_SLOTS &&
         s->fc.yuva_ring[s->fc.active_yuva_slot].valid)
        ? s->fc.yuva_ring[s->fc.active_yuva_slot].comp : NULL;
    const uint32_t *cur_base_comp = NULL;

    bool base_dirty = false;
    unsigned dirty_y0 = h, dirty_y1 = 0;

    if (hit_idx >= 0) {
        Z63YuvaSlot *yslot = &s->fc.yuva_ring[hit_idx];
        yslot->last_used = ++s->fc.use_clock;
        bool ycd = false, yad = false;
        z63_plane_probe_pair_and_clear(s, &yslot->c_pt, ycb, &yslot->a_pt, yab, &ycd, &yad);
        bool v_same = (yslot->vid_epoch == s->fc.vid_epoch);
        bool same_active = (s->fc.active_yuva_slot == hit_idx);
        cur_base_comp = yslot->comp;

        if (v_same && !ycd && !yad && same_active) {
            if (prof_on) {
                s->prof.rows_total += h;
                s->prof.rows_skipped += h;
            }
        } else {
            unsigned skipped = 0;
            bool need_probe_rows = !v_same || ycd || yad;
            uint32_t *work = s->fc.tmp_row;
            size_t row_bytes = (size_t)w * 4;
            const size_t crow_bytes = (size_t)w * 2;
            for (unsigned y = 0; y < h; y++) {
                bool recompute = false;
                if (need_probe_rows) {
                    if (!v_same && yslot->row_vid_epoch[y] != s->fc.vid_row_epoch[y]) {
                        recompute = true;
                    }
                    const uint8_t *ar = yab + (size_t)y * astride;
                    const uint8_t *cr = ycb + (size_t)y * stride;
                    uint8_t *as_row = yslot->a_shadow + (size_t)y * w;
                    uint8_t *cs_row = yslot->c_shadow + (size_t)y * crow_bytes;
                    bool yuva_chg = false;
                    if (yad && z63_plane_row_dirty(&yslot->a_pt, (size_t)y * astride, w)) {
                        if (memcmp(ar, as_row, w) != 0) {
                            memcpy(as_row, ar, w);
                            bool zrow = z63_scanout_row_all_zero(ar, w);
                            if (!zrow || !yslot->row_zero_a[y]) {
                                yuva_chg = true;
                            }
                            yslot->row_zero_a[y] = zrow ? 1 : 0;
                        }
                    }
                    if (!yslot->row_zero_a[y]) {
                        if (yuva_chg) {
                            memcpy(cs_row, cr, crow_bytes);
                        } else if (ycd &&
                                   z63_plane_row_dirty(&yslot->c_pt,
                                                       (size_t)y * stride, crow_bytes) &&
                                   memcmp(cr, cs_row, crow_bytes) != 0) {
                            memcpy(cs_row, cr, crow_bytes);
                            yuva_chg = true;
                        }
                    }
                    if (yuva_chg) {
                        recompute = true;
                    }
                }
                if (recompute) {
                    uint32_t *srow = yslot->comp + (size_t)y * w;
                    uint32_t *out_r = same_active ? work : srow;
                    const uint8_t *ar = yab + (size_t)y * astride;
                    if (vid_active) {
                        memcpy(out_r, s->fc.vid_comp + (size_t)y * w, row_bytes);
                    } else if (yslot->row_zero_a[y] || !z63_scanout_row_all_opaque(ar, w)) {
                        memset(out_r, 0, row_bytes);
                    }
                    if (!yslot->row_zero_a[y]) {
                        s->yuva_row(ycb + (size_t)y * stride, ar, out_r, w, m);
                    }
                    yslot->row_vid_epoch[y] = s->fc.vid_row_epoch[y];
                    if (same_active) {
                        if (s->fc.dst_row_epoch[y] != 0 &&
                            memcmp(work, srow, row_bytes) == 0) {
                            yslot->row_epoch[y] = s->fc.dst_row_epoch[y];
                        } else {
                            uint64_t ne = ++s->fc.epoch_seq;
                            yslot->row_epoch[y] = ne;
                            memcpy(srow, work, row_bytes);
                            memcpy(dst + (size_t)y * w, work, row_bytes);
                            s->fc.dst_row_epoch[y] = ne;
                            if (y < dirty_y0) { dirty_y0 = y; }
                            if (y > dirty_y1) { dirty_y1 = y; }
                            base_dirty = true;
                        }
                    } else {
                        if (prev_base && s->fc.dst_row_epoch[y] != 0 &&
                            memcmp(srow, prev_base + (size_t)y * w, row_bytes) == 0) {
                            yslot->row_epoch[y] = s->fc.dst_row_epoch[y];
                        } else {
                            uint64_t ne = ++s->fc.epoch_seq;
                            yslot->row_epoch[y] = ne;
                            memcpy(dst + (size_t)y * w, srow, row_bytes);
                            s->fc.dst_row_epoch[y] = ne;
                            if (y < dirty_y0) { dirty_y0 = y; }
                            if (y > dirty_y1) { dirty_y1 = y; }
                            base_dirty = true;
                        }
                    }
                } else if (yslot->row_epoch[y] != s->fc.dst_row_epoch[y]) {
                    /* Buffer flip where raw YUVA matched slot shadow; sync epoch if equal to dst. */
                    const uint32_t *srow = yslot->comp + (size_t)y * w;
                    if (prev_base && s->fc.dst_row_epoch[y] != 0 &&
                        memcmp(srow, prev_base + (size_t)y * w, row_bytes) == 0) {
                        yslot->row_epoch[y] = s->fc.dst_row_epoch[y];
                        skipped++;
                    } else {
                        memcpy(dst + (size_t)y * w, srow, row_bytes);
                        s->fc.dst_row_epoch[y] = yslot->row_epoch[y];
                        if (y < dirty_y0) { dirty_y0 = y; }
                        if (y > dirty_y1) { dirty_y1 = y; }
                        base_dirty = true;
                    }
                } else {
                    skipped++;
                }
            }
            yslot->vid_epoch = s->fc.vid_epoch;
            s->fc.active_yuva_slot = hit_idx;
            if (prof_on) {
                s->prof.rows_total += h;
                s->prof.rows_skipped += skipped;
                if (base_dirty) {
                    s->prof.row_dirty_hits++;
                }
            }
        }
    } else {
        /* First sight of this YUVA buffer address: pick free or LRU non-active slot. */
        unsigned pick = 0;
        uint64_t oldest = UINT64_MAX;
        for (unsigned i = 0; i < Z63_YUVA_RING_SLOTS; i++) {
            if ((int)i == s->fc.active_yuva_slot) {
                continue;
            }
            if (!s->fc.yuva_ring[i].valid) {
                pick = i;
                break;
            }
            if (s->fc.yuva_ring[i].last_used < oldest) {
                oldest = s->fc.yuva_ring[i].last_used;
                pick = i;
            }
        }
        /* Invalidate any other slot overlapping this new address range. */
        for (unsigned i = 0; i < Z63_YUVA_RING_SLOTS; i++) {
            if (i == pick || !s->fc.yuva_ring[i].valid) {
                continue;
            }
            Z63YuvaSlot *o = &s->fc.yuva_ring[i];
            if (z63_scanout_spans_overlap(o->cphys, o->cneed, yuva_cphys, yuva_cneed) ||
                z63_scanout_spans_overlap(o->cphys, o->cneed, yuva_aphys, yuva_aneed) ||
                z63_scanout_spans_overlap(o->aphys, o->aneed, yuva_cphys, yuva_cneed) ||
                z63_scanout_spans_overlap(o->aphys, o->aneed, yuva_aphys, yuva_aneed)) {
                o->valid = false;
                o->c_pt.valid = false;
                o->a_pt.valid = false;
                if ((int)i == s->fc.active_yuva_slot) {
                    prev_base = NULL;
                    memset(s->fc.dst_row_epoch, 0, (size_t)h * sizeof(uint64_t));
                }
            }
        }
        Z63YuvaSlot *yslot = &s->fc.yuva_ring[pick];
        if (base_bytes > yslot->comp_cap) {
            yslot->comp = g_realloc(yslot->comp, base_bytes);
            yslot->comp_cap = base_bytes;
        }
        z63_scanout_fc_buf(&yslot->row_zero_a, &yslot->row_zero_cap, h);
        z63_scanout_fc_buf(&yslot->c_shadow, &yslot->c_shadow_cap, (size_t)h * w * 2);
        z63_scanout_fc_buf(&yslot->a_shadow, &yslot->a_shadow_cap, (size_t)h * w);
        if (h > yslot->row_meta_cap) {
            yslot->row_vid_epoch = g_renew(uint64_t, yslot->row_vid_epoch, h);
            yslot->row_epoch = g_renew(uint64_t, yslot->row_epoch, h);
            yslot->row_meta_cap = h;
        }
        /* Arm trackers BEFORE reading guest pixels (race-free). */
        bool c_ok = z63_plane_arm(s, &yslot->c_pt, yuva_cphys, yuva_cneed, ycb);
        bool a_ok = z63_plane_arm(s, &yslot->a_pt, yuva_aphys, yuva_aneed, yab);
        cur_base_comp = yslot->comp;

        if (vid_active) {
            memcpy(yslot->comp, s->fc.vid_comp, base_bytes);
        } else {
            memset(yslot->comp, 0, base_bytes);
        }
        size_t row_bytes = (size_t)w * 4;
        size_t crow_bytes = (size_t)w * 2;
        for (unsigned y = 0; y < h; y++) {
            const uint8_t *ar = yab + (size_t)y * astride;
            const uint8_t *cr = ycb + (size_t)y * stride;
            memcpy(yslot->a_shadow + (size_t)y * w, ar, w);
            memcpy(yslot->c_shadow + (size_t)y * crow_bytes, cr, crow_bytes);
            bool zrow = z63_scanout_row_all_zero(ar, w);
            yslot->row_zero_a[y] = zrow ? 1 : 0;
            uint32_t *srow = yslot->comp + (size_t)y * w;
            if (!zrow) {
                s->yuva_row(cr, ar, srow, w, m);
            }
            yslot->row_vid_epoch[y] = s->fc.vid_row_epoch[y];
            if (prev_base && s->fc.dst_row_epoch[y] != 0 &&
                memcmp(srow, prev_base + (size_t)y * w, row_bytes) == 0) {
                yslot->row_epoch[y] = s->fc.dst_row_epoch[y];
            } else {
                uint64_t ne = ++s->fc.epoch_seq;
                yslot->row_epoch[y] = ne;
                memcpy(dst + (size_t)y * w, srow, row_bytes);
                s->fc.dst_row_epoch[y] = ne;
                if (y < dirty_y0) { dirty_y0 = y; }
                if (y > dirty_y1) { dirty_y1 = y; }
                base_dirty = true;
            }
        }
        yslot->cphys = yuva_cphys;
        yslot->aphys = yuva_aphys;
        yslot->cneed = yuva_cneed;
        yslot->aneed = yuva_aneed;
        yslot->vid_epoch = s->fc.vid_epoch;
        yslot->last_used = ++s->fc.use_clock;
        yslot->valid = c_ok && a_ok;
        s->fc.valid = true;
        s->fc.active_yuva_slot = yslot->valid ? (int)pick : -1;
        if (prof_on) {
            s->prof.full_recomp_hits++;
            s->prof.rows_total += h;
        }
    }
    if (prof_on) {
        s->prof.yuva_ns += z63_scanout_now_ns() - t_y0;
    }

    /* Unmap video & YUVA source planes immediately after base phase. */
    if (vcmap) { address_space_unmap(&address_space_memory, vcmap, vclen, false, 0); }
    if (vymap) { address_space_unmap(&address_space_memory, vymap, vylen, false, 0); }
    address_space_unmap(&address_space_memory, yamap, yuva_alen, false, 0);
    address_space_unmap(&address_space_memory, ycmap, yuva_clen, false, 0);

    /* Step 2: Check Overlay Layer (Lane 1 indexed + HW AF/AI rects) for exact match. */
    uint64_t t_ovl0 = prof_on ? z63_scanout_now_ns() : 0;
    const uint32_t *ur = s->disp->unit_regs[s->unit];
    bool cur_idx_active = z63_scanout_indexed_active(ur);
    const uint32_t *cur_pal = NULL;
    unsigned cur_idx_enable = 0;
    unsigned eff_idx_mask = 0;
    unsigned idx_w[Z63_INDEXED_REGIONS] = { 0 };
    unsigned idx_h[Z63_INDEXED_REGIONS] = { 0 };
    unsigned idx_st[Z63_INDEXED_REGIONS] = { 0 };
    unsigned idx_left[Z63_INDEXED_REGIONS] = { 0 };
    unsigned idx_top[Z63_INDEXED_REGIONS] = { 0 };
    void *idx_mapped[Z63_INDEXED_REGIONS] = { NULL };
    hwaddr idx_map_len[Z63_INDEXED_REGIONS] = { 0 };
    uint8_t *idx_alloc[Z63_INDEXED_REGIONS] = { NULL };
    const uint8_t *idx_src[Z63_INDEXED_REGIONS] = { NULL };
    size_t idx_cnt[Z63_INDEXED_REGIONS] = { 0 };

    if (cur_idx_active) {
        const uint8_t *lut_ram = memory_region_get_ram_ptr(&s->disp->win2);
        if (lut_ram) {
            unsigned bank = z63_scanout_indexed_bank(ur);
            cur_pal = (const uint32_t *)(lut_ram +
                                         (size_t)s->unit * Z63_DISP_UNIT_STRIDE +
                                         0x3000 + bank * 0x400);
            cur_idx_enable = ur[0x3640 / 4] & 0x3ffu;
            bool video_lever = false;
            bool check_video_9pt_pixels = false;
            if (cur_idx_enable) {
                video_lever = s->stm32 &&
                    z63_stm32_expander_is_active(s->stm32, 0x23, 10);
                uint16_t af_area = 0;
                uint32_t af_obj4c = 0;
                bool af_ok =
                    address_space_read(&address_space_memory, 0xa03390d80ULL + 0xa0,
                                       MEMTXATTRS_UNSPECIFIED, &af_area, 2) == MEMTX_OK &&
                    address_space_read(&address_space_memory, 0xa03390d80ULL + 0x4c,
                                       MEMTXATTRS_UNSPECIFIED, &af_obj4c, 4) == MEMTX_OK;
                bool photo_auto_residue = !video_lever && af_ok &&
                    af_area == 1 && af_obj4c == 1;
                bool video_auto_residue = video_lever && af_ok &&
                    (af_obj4c == 6 || af_area == 9);
                if (photo_auto_residue || video_auto_residue) {
                    for (unsigned reg = 0; reg < Z63_INDEXED_REGIONS; reg++) {
                        if ((cur_idx_enable & (1u << reg)) &&
                            ur[(0x3400 + 4 * reg) / 4] == 0x00600060u) {
                            cur_idx_enable &= ~(1u << reg);
                        }
                    }
                } else if (video_lever) {
                    check_video_9pt_pixels = true;
                }
            }
            for (unsigned reg = 0; reg < Z63_INDEXED_REGIONS; reg++) {
                if (!(cur_idx_enable & (1u << reg))) {
                    continue;
                }
                if (!z63_scanout_indexed_geometry(ur, reg, w, h,
                                                  &idx_w[reg], &idx_h[reg],
                                                  &idx_st[reg], &idx_left[reg],
                                                  &idx_top[reg])) {
                    continue;
                }
                uint64_t addr = !reg
                    ? (ur[0x3440 / 4] | ((uint64_t)ur[0x3444 / 4] << 32))
                    : (ur[0x3480 / 4 + (reg - 1) * 2] |
                       ((uint64_t)ur[0x3480 / 4 + (reg - 1) * 2 + 1] << 32));
                uint64_t count = (uint64_t)idx_st[reg] * idx_h[reg];
                hwaddr phys = z63_scanout_phys(addr, count);
                if (!phys) {
                    continue;
                }
                hwaddr ml = count;
                void *mp = address_space_map(&address_space_memory, phys, &ml,
                                             false, MEMTXATTRS_UNSPECIFIED);
                if (mp && ml >= count) {
                    idx_mapped[reg] = mp;
                    idx_map_len[reg] = ml;
                    idx_src[reg] = (const uint8_t *)mp;
                } else {
                    if (mp) {
                        address_space_unmap(&address_space_memory, mp, ml, false, 0);
                    }
                    uint8_t *buf = g_malloc((size_t)count);
                    if (address_space_read(&address_space_memory, phys,
                                           MEMTXATTRS_UNSPECIFIED, buf,
                                           (size_t)count) != MEMTX_OK) {
                        g_free(buf);
                        continue;
                    }
                    idx_alloc[reg] = buf;
                    idx_src[reg] = buf;
                }
                bool skip_reg = false;
                if (check_video_9pt_pixels && idx_w[reg] == 96 && idx_h[reg] == 96 &&
                    idx_st[reg] >= 96 && (uint64_t)96 * idx_st[reg] <= count) {
                    unsigned top_cols = 0, bot_cols = 0;
                    for (unsigned x = 0; x < 96; x++) {
                        bool t_hit = false, b_hit = false;
                        for (unsigned dy = 0; dy < 8; dy++) {
                            uint8_t ti = idx_src[reg][(size_t)dy * idx_st[reg] + x];
                            uint8_t bi = idx_src[reg][(size_t)(95 - dy) * idx_st[reg] + x];
                            if (ti && (cur_pal[ti] & 0xff000000u)) { t_hit = true; }
                            if (bi && (cur_pal[bi] & 0xff000000u)) { b_hit = true; }
                        }
                        if (t_hit) { top_cols++; }
                        if (b_hit) { bot_cols++; }
                    }
                    if (top_cols < 56 || bot_cols < 56) {
                        skip_reg = true;
                    }
                }
                if (skip_reg) {
                    if (idx_mapped[reg]) {
                        address_space_unmap(&address_space_memory, idx_mapped[reg],
                                            idx_map_len[reg], false, 0);
                        idx_mapped[reg] = NULL;
                    } else {
                        g_free(idx_alloc[reg]);
                        idx_alloc[reg] = NULL;
                    }
                    idx_src[reg] = NULL;
                    continue;
                }
                idx_cnt[reg] = (size_t)count;
                eff_idx_mask |= (1u << reg);
            }
        } else {
            cur_idx_active = false;
        }
    }

    bool rects_same = s->fc.ovl_valid &&
                      !memcmp(ur + 0x1800 / 4, s->fc.rect_regs, sizeof(s->fc.rect_regs));
    bool idx_same = s->fc.ovl_valid &&
                    cur_idx_active == s->fc.idx_active &&
                    eff_idx_mask == s->fc.idx_enable;
    if (idx_same && cur_idx_active && eff_idx_mask) {
        if (memcmp(cur_pal, s->fc.idx_palette, sizeof(s->fc.idx_palette)) != 0) {
            idx_same = false;
        } else {
            for (unsigned reg = 0; reg < Z63_INDEXED_REGIONS; reg++) {
                if (!(eff_idx_mask & (1u << reg))) {
                    continue;
                }
                if (ur[(0x3400 + 4 * reg) / 4] != s->fc.idx_extent[reg] ||
                    ur[(0x3600 + 4 * reg) / 4] != s->fc.idx_pos[reg] ||
                    ur[(0x3580 + 4 * reg) / 4] != s->fc.idx_stride[reg] ||
                    idx_cnt[reg] != s->fc.idx_shadow_len[reg] ||
                    memcmp(idx_src[reg], s->fc.idx_shadow[reg], idx_cnt[reg]) != 0) {
                    idx_same = false;
                    break;
                }
            }
        }
    }
    bool ovl_same = rects_same && idx_same;

    if (!base_dirty && ovl_same) {
        /* TIER 1: Whole-frame 100% exact cache hit (~87.5% of ticks)! */
        for (unsigned reg = 0; reg < Z63_INDEXED_REGIONS; reg++) {
            if (idx_mapped[reg]) {
                address_space_unmap(&address_space_memory, idx_mapped[reg],
                                    idx_map_len[reg], false, 0);
            } else if (idx_alloc[reg]) {
                g_free(idx_alloc[reg]);
            }
        }
        if (prof_on) {
            s->prof.indexed_ns += z63_scanout_now_ns() - t_ovl0;
            s->prof.full_skip_hits++;
        }
        *out_drawn = 1;
        *out_bank_fetched = (slot == 0);
        *out_unchanged = true;
        *out_upd_y0 = 1;
        *out_upd_y1 = 0;
        return true;
    }

    /* TIER 2 (overlay-only AF/AI box move) or TIER 3 (base row-dirty):
     * First restore previous overlay dirty scanlines from base_comp -> dst! */
    unsigned upd_y0 = dirty_y0, upd_y1 = dirty_y1;
    if (s->fc.ovl_valid && s->fc.prev_ovl_y0 <= s->fc.prev_ovl_y1 &&
        s->fc.prev_ovl_y1 < h) {
        unsigned ry0 = s->fc.prev_ovl_y0, ry1 = s->fc.prev_ovl_y1;
        memcpy(dst + (size_t)ry0 * w, cur_base_comp + (size_t)ry0 * w,
               (size_t)(ry1 - ry0 + 1) * w * 4);
        if (ry0 < upd_y0) { upd_y0 = ry0; }
        if (ry1 > upd_y1) { upd_y1 = ry1; }
    }

    unsigned new_ovl_y0 = h, new_ovl_y1 = 0;
    unsigned idx_drawn = 0;
    if (cur_idx_active && eff_idx_mask) {
        for (unsigned reg = 0; reg < Z63_INDEXED_REGIONS; reg++) {
            if (!(eff_idx_mask & (1u << reg))) {
                continue;
            }
            unsigned rows = MIN(idx_h[reg], h - idx_top[reg]);
            unsigned cols = MIN(idx_w[reg], w - idx_left[reg]);
            for (unsigned y = 0; y < rows; y++) {
                z63_scanout_indexed_row(idx_src[reg] + (size_t)y * idx_st[reg],
                                        cur_pal,
                                        dst + (size_t)(idx_top[reg] + y) * w + idx_left[reg],
                                        cols);
            }
            if (rows) {
                unsigned oy0 = idx_top[reg], oy1 = idx_top[reg] + rows - 1;
                if (oy0 < new_ovl_y0) { new_ovl_y0 = oy0; }
                if (oy1 > new_ovl_y1) { new_ovl_y1 = oy1; }
            }
            idx_drawn++;
            /* Update shadow for this region */
            uint8_t *sh_buf = z63_scanout_fc_buf(&s->fc.idx_shadow[reg],
                                                 &s->fc.idx_shadow_cap[reg],
                                                 idx_cnt[reg]);
            memcpy(sh_buf, idx_src[reg], idx_cnt[reg]);
            s->fc.idx_shadow_len[reg] = idx_cnt[reg];
            s->fc.idx_extent[reg] = ur[(0x3400 + 4 * reg) / 4];
            s->fc.idx_pos[reg] = ur[(0x3600 + 4 * reg) / 4];
            s->fc.idx_stride[reg] = ur[(0x3580 + 4 * reg) / 4];
        }
        memcpy(s->fc.idx_palette, cur_pal, sizeof(s->fc.idx_palette));
        if (idx_drawn && !s->indexed_reported) {
            uint32_t ph = 2166136261u;
            for (unsigned i = 0; i < 256; i++) {
                ph = (ph ^ cur_pal[i]) * 16777619u;
            }
            s->indexed_reported = true;
            error_report("Z63_SCANOUT: indexed palette overlay -- unit %u lane 1, "
                         "format 0x%08x order 0x%08x, %u region(s), palette bank "
                         "%u (%08x%08x.. hash %08x)",
                         s->unit, ur[0x3200 / 4], ur[0x3210 / 4], idx_drawn,
                         z63_scanout_indexed_bank(ur), cur_pal[0], cur_pal[1], ph);
        }
    }
    for (unsigned reg = 0; reg < Z63_INDEXED_REGIONS; reg++) {
        if (idx_mapped[reg]) {
            address_space_unmap(&address_space_memory, idx_mapped[reg],
                                idx_map_len[reg], false, 0);
        } else if (idx_alloc[reg]) {
            g_free(idx_alloc[reg]);
        }
    }
    uint64_t t_ovl1 = prof_on ? z63_scanout_now_ns() : 0;
    if (prof_on) { s->prof.indexed_ns += t_ovl1 - t_ovl0; }

    z63_scanout_hw_rects(s, s->unit, w, h, dst);
    z63_scanout_hw_rects_bounds(ur, w, h, &new_ovl_y0, &new_ovl_y1);
    if (prof_on) {
        s->prof.rects_ns += z63_scanout_now_ns() - t_ovl1;
        if (!base_dirty) {
            s->prof.ovl_only_hits++;
        }
    }

    s->fc.idx_active = cur_idx_active;
    s->fc.idx_enable = eff_idx_mask;
    memcpy(s->fc.rect_regs, ur + 0x1800 / 4, sizeof(s->fc.rect_regs));
    s->fc.prev_ovl_y0 = new_ovl_y0;
    s->fc.prev_ovl_y1 = new_ovl_y1;
    s->fc.ovl_valid = true;

    if (new_ovl_y0 <= new_ovl_y1) {
        if (new_ovl_y0 < upd_y0) { upd_y0 = new_ovl_y0; }
        if (new_ovl_y1 > upd_y1) { upd_y1 = new_ovl_y1; }
    }
    *out_drawn = 1;
    *out_bank_fetched = (slot == 0);
    *out_unchanged = (upd_y0 > upd_y1);
    *out_upd_y0 = upd_y0;
    *out_upd_y1 = upd_y1;
    return true;
}

/* Host-only live bit-exact verifier (Z63_SCANOUT_VERIFY=1; 0 overhead when off).
 * Runs the untouched scalar reference composition directly against guest RAM
 * on the exact same tick and asserts 100% 32-bit pixel equality with dst. */
static void z63_scanout_verify_frame(Z63Scanout *s, unsigned w, unsigned h,
                                     unsigned enable, const uint32_t *dst,
                                     bool prof_on)
{
    size_t bytes = (size_t)w * h * 4;
    if (bytes > s->verify_ref_cap) {
        s->verify_ref = g_realloc(s->verify_ref, bytes);
        s->verify_ref_cap = bytes;
    }
    uint32_t *ref = s->verify_ref;
    Z63VideoRow saved_vrow = s->video_row;
    Z63YuvaRow saved_yrow = s->yuva_row;
    uint64_t saved_fvid = s->frames_video;
    bool saved_lvact = s->last_video_active;
    bool saved_fdump = s->force_dump;
    bool saved_fevf = s->force_evf_dump;

    s->video_row = z63_video_row_scalar;
    s->yuva_row = z63_yuva_scalar;
    memset(ref, 0, bytes);
    (void)z63_scanout_video(s, w, h, ref);
    unsigned slot = (unsigned)ctz32(enable);
    unsigned ox, oy, sw, sh, px, py;
    z63_disp_pair(z63_disp_reg(s, Z63_DISP_R_ORIGIN), &ox, &oy);
    z63_disp_pair(z63_disp_reg(s, Z63_DISP_R_ROIEXT + 4 * slot), &sw, &sh);
    z63_disp_pair(z63_disp_reg(s, Z63_DISP_R_PLACE + 4 * slot), &px, &py);
    unsigned stride = z63_disp_reg(s, Z63_DISP_R_STRIDE + 4 * slot) & 0xffffu;
    uint64_t base = (slot == 0)
        ? (z63_disp_reg(s, Z63_DISP_R_ADDR0_LO) |
           ((uint64_t)z63_disp_reg(s, Z63_DISP_R_ADDR0_HI) << 32))
        : (z63_disp_reg(s, Z63_DISP_R_ADDRN_LO + 8 * (slot - 1)) |
           ((uint64_t)z63_disp_reg(s, Z63_DISP_R_ADDRN_LO + 8 * (slot - 1) + 4) << 32));
    (void)z63_scanout_yuva(s, slot, base, sw, sh, stride, ox + px, oy + py, w, h, ref);
    z63_scanout_indexed(s, s->unit, w, h, ref);
    z63_scanout_hw_rects(s, s->unit, w, h, ref);

    s->video_row = saved_vrow;
    s->yuva_row = saved_yrow;
    s->frames_video = saved_fvid;
    s->last_video_active = saved_lvact;
    s->force_dump = saved_fdump;
    s->force_evf_dump = saved_fevf;

    s->prof.verify_frames_checked++;
    if (prof_on) {
        s->prof.verify_window_checked++;
    }
    if (memcmp(dst, ref, bytes) != 0) {
        /* Distinguish genuine cache bug vs concurrent MTTCG vCPU store mid-tick. */
        bool raced = false;
        if (s->fc.active_yuva_slot >= 0 &&
            (unsigned)s->fc.active_yuva_slot < Z63_YUVA_RING_SLOTS) {
            const Z63YuvaSlot *ys = &s->fc.yuva_ring[s->fc.active_yuva_slot];
            if (ys->c_pt.valid) {
                hwaddr ml = ys->c_pt.len;
                void *mp = address_space_map(&address_space_memory, ys->c_pt.phys,
                                             &ml, false, MEMTXATTRS_UNSPECIFIED);
                if (mp && ml >= ys->c_pt.len &&
                    !z63_plane_still_clean(&ys->c_pt, (const uint8_t *)mp)) {
                    raced = true;
                }
                if (mp) { address_space_unmap(&address_space_memory, mp, ml, false, 0); }
            }
            if (!raced && ys->a_pt.valid) {
                hwaddr ml = ys->a_pt.len;
                void *mp = address_space_map(&address_space_memory, ys->a_pt.phys,
                                             &ml, false, MEMTXATTRS_UNSPECIFIED);
                if (mp && ml >= ys->a_pt.len &&
                    !z63_plane_still_clean(&ys->a_pt, (const uint8_t *)mp)) {
                    raced = true;
                }
                if (mp) { address_space_unmap(&address_space_memory, mp, ml, false, 0); }
            }
        }
        if (raced) {
            s->prof.verify_racing_frames++;
            if (prof_on) {
                s->prof.verify_window_racing++;
            }
        } else {
            s->prof.verify_mismatch_frames++;
            if (prof_on) {
                s->prof.verify_window_mismatch++;
            }
            if (s->prof.verify_mismatch_frames <= 3) {
                for (size_t k = 0; k < (size_t)w * h; k++) {
                    if (dst[k] != ref[k]) {
                        error_report("Z63_SCANOUT_VERIFY MISMATCH frame=%" PRIu64
                                     " at (%u,%u): got=0x%08x ref=0x%08x",
                                     s->frames_fetched, (unsigned)(k % w),
                                     (unsigned)(k / w), dst[k], ref[k]);
                        break;
                    }
                }
            }
        }
    }
}

static void z63_scanout_update(void *opaque)
{
    Z63Scanout *s = opaque;
    DisplaySurface *surf;
    unsigned mode, w, h, fmt, enable, slot, drawn = 0;
    unsigned ox, oy;
    bool bank_fetched = false;
    uint32_t *dst;

    z63_scanout_pick(s);
    mode = z63_disp_reg(s, Z63_DISP_R_OUTMODE) & 1;
    if (!s->last_mode_valid || s->last_mode != mode) {
        z63_scanout_fc_invalidate(s, true);
        s->last_mode = mode;
        s->last_mode_valid = true;
        s->latched = false;
        z63_scanout_latch(s);
        s->video_reported = false;
        g_clear_pointer(&s->video_refused, g_free);
        s->lv_stall_ticks = 0;
        s->lv_stall_raw_frames = 0;
        if (mode == 1) {
            s->force_evf_dump = true;
        } else {
            s->force_dump = true;
        }
    }
    w = z63_disp_reg(s, mode ? Z63_DISP_R_W1 : Z63_DISP_R_W0);
    h = z63_disp_reg(s, mode ? Z63_DISP_R_H1 : Z63_DISP_R_H0);

    if (!w || !h || w > 4096 || h > 4096) {
        z63_scanout_refuse(s, "output size is %ux%u (mode %u, from +%#x/+%#x)",
                           w, h, mode,
                           mode ? Z63_DISP_R_W1 : Z63_DISP_R_W0,
                           mode ? Z63_DISP_R_H1 : Z63_DISP_R_H0);
        return;
    }
    {
        unsigned ctrl_reg = mode ? Z63_DISP_R_CONTROL1 : Z63_DISP_R_CONTROL;
        if ((z63_disp_reg(s, ctrl_reg) & 3) != 3) {
            z63_scanout_refuse(s, "the output is not running (+%#x is %#x)",
                               ctrl_reg, z63_disp_reg(s, ctrl_reg));
            return;
        }
    }
    bool sync_fix = z63_scanout_disp_sync_enabled();
    bool video_run = (z63_disp_reg(s, 0x100) & 3u) == 3u;
    bool osd_stopped = sync_fix && ((z63_disp_reg(s, 0x2100) & 3u) == 2u);
    enable = z63_disp_reg(s, Z63_DISP_R_ROIEN) & 0x3ff;
    if (!enable) {
        if (sync_fix) {
            s->lv_stall_ticks = 0u;
            s->lv_stall_raw_frames = 0u;
        }
        z63_scanout_refuse(s, "no ROI slot is enabled (+%#x is 0)",
                           Z63_DISP_R_ROIEN);
        return;
    }
    if (osd_stopped && !video_run) {
        /* Firmware explicitly stopped Layer 0 (+0x100=2) and Layer 1 YUVA OSD
         * (+0x2100=2) via FUN_402dd974/FUN_402b0928 during EVF<->LCD or mode
         * transition. Do not publish ghost black-underlay OSD frames or advance
         * evf_frames/lcd_frames while panel switchover is in flight; hardware
         * VSYNC (+0x1214/+0x1294 bit 16) continues ticking in z63_scanout_tick(). */
        s->lv_stall_ticks = 0u;
        s->lv_stall_raw_frames = 0u;
        z63_scanout_refuse(s, "display layers are stopped (+0x100 is %#x, +0x2100 is %#x)",
                           z63_disp_reg(s, 0x100), z63_disp_reg(s, 0x2100));
        return;
    }
    fmt = z63_disp_reg(s, Z63_DISP_R_FORMAT) & 7;
    if (fmt != 0 && fmt != 2 && fmt != 6) {
        z63_scanout_refuse(s, "pixel format %u (+%#x) is not one of the "
                           "three established (0, 2, 6)", fmt,
                           Z63_DISP_R_FORMAT);
        return;
    }
    /*
     * The output LUT stage (+0x1530 bits 0 and 8; the three RGB tables and
     * two common tables in LUT RAM, nikon-z63-display.h) is not applied.
     * DECLARED CHOICE: this used to refuse the frame. ../z9-qemu's scanout
     * does not apply it either; ../n-research/z8-qemu has an opt-in model
     * of it that its own notes call a hypothesis. A frame without it shows
     * what the planes hold, before the panel's gamma; say so once.
     */
    if (z63_disp_reg(s, Z63_DISP_R_OUTLUT) && !s->lut_reported) {
        s->lut_reported = true;
        error_report("Z63_SCANOUT: output LUT enable at +%#x is %#x; that "
                     "stage is not applied: no validated LUT table/model "
                     "(see nikon-z63-scanout.h)",
                     Z63_DISP_R_OUTLUT, z63_disp_reg(s, Z63_DISP_R_OUTLUT));
    }

    surf = qemu_console_surface(s->con);
    if (!surf || s->width != w || s->height != h ||
        (unsigned)surface_width(surf) != w ||
        (unsigned)surface_height(surf) != h) {
        qemu_console_resize(s->con, w, h);
        s->width = w;
        s->height = h;
        surf = qemu_console_surface(s->con);
    }
    if (!surf || surface_format(surf) != PIXMAN_x8r8g8b8 ||
        (unsigned)surface_width(surf) != w ||
        (unsigned)surface_height(surf) != h) {
        return;
    }
    if (s->back_size != (size_t)w * h) {
        s->back_size = (size_t)w * h;
        s->back = g_renew(uint32_t, s->back, s->back_size);
    }
    /* Compose under BQL; publish once below. Retain the packed fallback
     * for unusual surfaces, keeping dump/live input tightly packed. */
    dst = surface_stride(surf) == w*4 &&
          z63_scanout_drawable(s, fmt, enable) ?
          (uint32_t *)surface_data(surf) : s->back;
    /* Lossless: the video layer overwrites every output pixel when it fully
     * covers the frame, so skip the full-frame clear in that case; keep it
     * (or clear after a refused full-cover video) when it does not. */
    /* DECLARED EVF/LCD direct-input stall recovery:
     * After PLAY/Video->Photo transitions, switching LCD<->EVF stops DISP +0x100
     * (=2) and occasionally never re-asserts +0x100=1 even though the output is
     * running (+0x1200/+0x1280==3), NV12 direct-input planes are valid in DRAM,
     * and ISP raw_pipeline continues pumping new LiveView frames. Track continuous
     * +0x100==2 ticks with valid NV12 planes and verify raw_pipeline_frames grows
     * by >3 frames DURING the 45-tick (~1.5s) stall window before restoring
     * +0x100 2->3. Never triggers in MENU/PLAYBACK (raw_pipeline is idle and
     * playback uses format 0). */
    if (s->evf_lv_recovery_enable && s->frames_video > 0) {
        uint32_t d100 = z63_disp_reg(s, 0x100);
        uint32_t vfmt_r = z63_disp_reg(s, 0x200) & 31u;
        uint32_t vsz_r = z63_disp_reg(s, 0x208);
        unsigned vw_r = vsz_r & 0xffffu, vh_r = (vsz_r >> 16) & 0x3fffu;
        unsigned ys_r = z63_disp_reg(s, 0x250) & 0xffffu;
        unsigned cs_r = z63_disp_reg(s, 0x254) & 0xffffu;
        uint64_t ybus_r = z63_disp_reg(s, 0x210) |
            ((uint64_t)(z63_disp_reg(s, 0x214) & 0xfu) << 32);
        uint64_t cbus_r = z63_disp_reg(s, 0x230) |
            ((uint64_t)(z63_disp_reg(s, 0x234) & 0xfu) << 32);
        bool osd_run_r = !sync_fix || ((z63_disp_reg(s, 0x2100) & 3u) == 3u);
        bool geom_ok_r = !sync_fix || mode == 1u || (vw_r <= w && vh_r <= h);
        bool nv12_valid = (vfmt_r == 4u && vw_r && vh_r && !(vw_r & 1u) &&
                           ys_r >= vw_r && cs_r >= vw_r && geom_ok_r &&
                           z63_scanout_phys(ybus_r, (uint64_t)ys_r * vh_r) &&
                           z63_scanout_phys(cbus_r, (uint64_t)cs_r * ((vh_r + 1u) / 2u)));
        if ((d100 & 3u) == 2u && osd_run_r && nv12_valid) {
            uint64_t cur_raw = s->raw_frames_cb
                ? s->raw_frames_cb(s->raw_frames_opaque) : 0;
            if (s->lv_stall_ticks == 0u) {
                s->lv_stall_raw_frames = cur_raw;
            }
            s->lv_stall_ticks++;
            if (s->lv_stall_ticks >= 45u) {
                if (cur_raw > s->lv_stall_raw_frames + 3u) {
                    s->disp->unit_regs[s->unit][0x100 / 4] = (d100 & ~3u) | 3u;
                    s->lv_stall_ticks = 0u;
                    s->lv_stall_raw_frames = 0u;
                    s->evf_lv_recoveries++;
                    if (mode == 1) {
                        s->force_evf_dump = true;
                    } else {
                        s->force_dump = true;
                    }
                    error_report("Z63_SCANOUT: EVF/LCD direct-input stall "
                                 "recovery (unit %u mode %u +0x100 2->3, %ux%u NV12, "
                                 "raw_frames=%" PRIu64 ")",
                                 s->unit, mode, vw_r, vh_r, cur_raw);
                } else {
                    /* Window elapsed without active raw_pipeline growth: re-baseline. */
                    s->lv_stall_ticks = 1u;
                    s->lv_stall_raw_frames = cur_raw;
                }
            }
        } else {
            s->lv_stall_ticks = 0u;
            s->lv_stall_raw_frames = 0u;
        }
    } else {
        s->lv_stall_ticks = 0u;
        s->lv_stall_raw_frames = 0u;
    }
    bool prof_on = z63_scanout_prof_active(s);
    bool fast_handled = false;
    bool fast_unchanged = false;
    unsigned fast_upd_y0 = 0, fast_upd_y1 = h > 0 ? h - 1 : 0;

    if (!osd_stopped &&
        z63_scanout_fast_try(s, mode, w, h, fmt, enable, dst, prof_on,
                             &drawn, &bank_fetched, &fast_unchanged,
                             &fast_upd_y0, &fast_upd_y1)) {
        fast_handled = true;
        if (unlikely(s->verify_enable)) {
            z63_scanout_verify_frame(s, w, h, enable, dst, prof_on);
        }
        goto compose_done;
    }
    z63_scanout_fc_invalidate(s, true);
    if (unlikely(s->verify_enable && prof_on)) {
        s->prof.verify_window_unverified++;
    }

    {
        uint64_t t_v0 = prof_on ? z63_scanout_now_ns() : 0;
        uint32_t vfmt0 = z63_disp_reg(s, 0x200) & 31;
        uint32_t vsz = z63_disp_reg(s, 0x208);
        unsigned vw0 = vsz & 0xffff, vh0 = (vsz >> 16) & 0x3fff;
        bool vfull = ((z63_disp_reg(s, 0x100) & 3) == 3) &&
                     (vfmt0 == 0 || vfmt0 == 4) && vw0 >= w && vh0 >= h;

        if (!vfull) {
            memset(dst, 0, (size_t)w * h * 4);
        }
        bool video_ok = z63_scanout_video(s, w, h, dst);
        if (!video_ok && vfull) {
            memset(dst, 0, (size_t)w * h * 4);
        }
        if (prof_on) {
            s->prof.video_ns += z63_scanout_now_ns() - t_v0;
        }
        if (video_ok && !s->last_video_active) {
            if (mode == 1) {
                s->force_evf_dump = true;
            } else {
                s->force_dump = true;
            }
        }
        s->last_video_active = video_ok;
        if (osd_stopped) {
            if (video_ok) {
                drawn = 1;
                bank_fetched = true;
            }
            goto layer1_done;
        }
    }

    z63_disp_pair(z63_disp_reg(s, Z63_DISP_R_ORIGIN), &ox, &oy);

    for (slot = 0; slot < Z63_DISP_SLOTS; slot++) {
        unsigned sw, sh, px, py, stride, y;
        uint64_t base;
        hwaddr phys;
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
            return;
        }

        if (fmt == 6) {
            uint64_t t_y0 = prof_on ? z63_scanout_now_ns() : 0;
            bool y_ok = z63_scanout_yuva(s, slot, base, sw, sh, stride, ox + px,
                                         oy + py, w, h, dst);
            if (prof_on) {
                s->prof.yuva_ns += z63_scanout_now_ns() - t_y0;
            }
            if (y_ok) {
                drawn++;
                bank_fetched |= slot == 0 && ox + px < w && oy + py < h;
            } else {
                return;
            }
            continue;
        }
        phys = z63_scanout_phys(base, (uint64_t)stride * sh);
        if (stride < sw * (fmt == 0 ? 4 : 2) || !phys) {
            z63_scanout_refuse(s, "slot %u, bank %u: invalid DMA span/pitch",
                               slot, s->bank);
            return;
        }
        row = g_malloc(stride);
        for (y = 0; y < sh; y++) {
            unsigned dy = oy + py + y, x;

            if (dy >= h) {
                break;
            }
            if (address_space_read(&address_space_memory,
                                   phys + (uint64_t)y * stride,
                                   MEMTXATTRS_UNSPECIFIED, row, stride) != MEMTX_OK) {
                z63_scanout_refuse(s, "slot %u, bank %u: DMA failed",
                                   slot, s->bank);
                return;
            }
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
        bank_fetched |= slot == 0 && ox + px < w && oy + py < h;
    }

    /* Lane 1 of the shown unit: the indexed palette overlay. Composed over
     * the slots, before the frame becomes visible. */
layer1_done:
    {
        uint64_t t_i0 = prof_on ? z63_scanout_now_ns() : 0;
        z63_scanout_indexed(s, s->unit, w, h, dst);
        uint64_t t_i1 = prof_on ? z63_scanout_now_ns() : 0;
        if (prof_on) { s->prof.indexed_ns += t_i1 - t_i0; }
        z63_scanout_hw_rects(s, s->unit, w, h, dst);
        if (prof_on) {
            s->prof.rects_ns += z63_scanout_now_ns() - t_i1;
            s->prof.full_recomp_hits++;
            s->prof.rows_total += h;
        }
    }

compose_done:
    if (drawn > 1 && !s->multi_slot_reported) {
        s->multi_slot_reported = true;
        error_report("Z63_SCANOUT: %u ROI slots are enabled at once. They are "
                     "drawn in index order with no blending and no scaling, "
                     "so this shows what the planes contain, not what the "
                     "panel would show.", drawn);
    }
    /* A bank request cannot be acknowledged by a different ROI. */
    if (drawn && !bank_fetched) {
        z63_scanout_refuse(s, "bank %u: primary ROI was not fetched", s->bank);
        return;
    }
    if (drawn) {
        if (!osd_stopped) {
            uint32_t *bank = &s->disp->unit_regs[s->unit][Z63_DISP_R_BANK / 4];

            *bank = (*bank & Z63_DISP_BANK_REQ) | (s->bank << 16);
        }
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
        s->frames_fetched++;
        bool visible = qemu_console_is_visible(s->con);
        if (dst == s->back && visible && !(fast_handled && fast_unchanged)) {
            int stride = surface_stride(surf);
            uint8_t *sdata = surface_data(surf);
            if (stride == (int)(w * 4)) {
                memcpy(sdata, dst, (size_t)w * h * 4);
            } else if (stride > 0 && (unsigned)stride >= w * 4) {
                for (unsigned row = 0; row < h; row++) {
                    memcpy(sdata + (size_t)row * (size_t)stride,
                           dst + (size_t)row * w, (size_t)w * 4);
                }
            }
        }
        if (s->unit == 0 || mode == 1) {
            s->evf_frames++;
            if (s->evf_dump && (s->force_evf_dump || ((s->evf_frames % 5) == 1))) {
                s->force_evf_dump = false;
                size_t npix = (size_t)w * h;
                size_t need = npix * 3;
                if (need > s->dump_rgb_size) {
                    s->dump_rgb = g_realloc(s->dump_rgb, need);
                    s->dump_rgb_size = need;
                }
                if (!s->evf_dump_tmp) {
                    s->evf_dump_tmp = g_strdup_printf("%s.%d.tmp", s->evf_dump, (int)getpid());
                }
                for (size_t k = 0; k < npix; k++) {
                    uint32_t p0 = dst[k];
                    s->dump_rgb[k * 3] = p0 >> 16;
                    s->dump_rgb[k * 3 + 1] = p0 >> 8;
                    s->dump_rgb[k * 3 + 2] = p0;
                }
                FILE *ef = fopen(s->evf_dump_tmp, "wb");
                if (ef) {
                    fprintf(ef, "P6\n%u %u\n255\n", w, h);
                    fwrite(s->dump_rgb, 1, need, ef);
                    fclose(ef);
                    rename(s->evf_dump_tmp, s->evf_dump);
                }
            }
        } else {
            s->lcd_frames++;
        }
        {
            uint64_t t_d0 = prof_on ? z63_scanout_now_ns() : 0;
            if (!fast_handled || !fast_unchanged) {
                s->fc.dump_dirty = true;
            }
            if (!(s->evf_dump && (s->unit == 0 || mode == 1))) {
                z63_scanout_dump(s, dst, w, h);
            }
            uint64_t t_d1 = prof_on ? z63_scanout_now_ns() : 0;
            if (prof_on) { s->prof.dump_ns += t_d1 - t_d0; }
            if (fast_handled) {
                z63_scanout_live_dirty(s, dst, w, h, fast_unchanged,
                                       fast_upd_y0, fast_upd_y1);
            } else {
                z63_scanout_live(s, dst, w, h);
            }
            if (prof_on) { s->prof.live_ns += z63_scanout_now_ns() - t_d1; }
        }
        if (s->uvc_frame_cb) {
            s->uvc_frame_cb(s->uvc_frame_opaque, dst, w, h, s->frames_fetched);
        }
        if (visible && !(fast_handled && fast_unchanged)) {
            dpy_gfx_update_full(s->con);
        }
    }
}

static void z63_scanout_tick(void *opaque)
{
    Z63Scanout *s = opaque;
    bool prof_on = z63_scanout_prof_active(s);
    uint64_t t_tick0 = prof_on ? z63_scanout_now_ns() : 0;
    Z63DispWin *u = &s->disp->unit[s->unit];
    uint64_t before = s->frames_fetched;
    bool latched;

    z63_scanout_pick(s);
    u = &s->disp->unit[s->unit];
    latched = z63_scanout_latch(s);
    z63_scanout_update(s);
    {
        unsigned mode = z63_disp_reg(s, Z63_DISP_R_OUTMODE) & 1u;
        bool run0 = (z63_disp_reg(s, Z63_DISP_R_CONTROL) & 3u) == 3u;
        bool run1 = (z63_disp_reg(s, Z63_DISP_R_CONTROL1) & 3u) == 3u;
        /* Hardware output timing generators (LCD +0x1200, EVF +0x1280) emit
         * VSYNC (PEND bit 16 = 0x10000, mapped by FUN_402c1108 -> FUN_402c0eac
         * -> FUN_402dd52c -> FUN_402dae24) whenever running, even while ROI
         * slots (+0x2640) or layers (+0x100/+0x2100/+0x3100) are temporarily
         * blanked during Photo<->Video or EVF<->LCD transitions. */
        bool sync_fix = z63_scanout_disp_sync_enabled();
        if (run0) {
            u->words[Z63_DISP_R_PEND0 / 4] |= 1u;
            if (sync_fix || (mode == 0 && s->frames_fetched != before)) {
                u->words[Z63_DISP_R_PEND0 / 4] |= 0x10000u;
                if (mode == 0 && latched) {
                    u->words[Z63_DISP_R_LAYERREQ / 4] = 0;
                }
            }
        }
        if (run1) {
            u->words[Z63_DISP_R_PEND1 / 4] |= 1u;
            if (sync_fix || (mode == 1 && s->frames_fetched != before)) {
                u->words[Z63_DISP_R_PEND1 / 4] |= 0x10000u;
                if (mode == 1 && latched) {
                    u->words[Z63_DISP_R_LAYERREQ / 4] = 0;
                }
            }
        }
        if (run0 || run1) {
            z63_disp_irq_update(u);
        }
    }
    timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                        Z63_SCANOUT_PERIOD_NS);
    if (prof_on) {
        uint64_t dt = z63_scanout_now_ns() - t_tick0;
        s->prof.ticks++;
        s->prof.total_ns += dt;
        if (dt > s->prof.max_ns) { s->prof.max_ns = dt; }
        if (s->prof.sample_n < ARRAY_SIZE(s->prof.samples_us)) {
            s->prof.samples_us[s->prof.sample_n++] = (uint32_t)((dt + 500) / 1000);
        }
    }
}

static void z63_scanout_reset(Z63Scanout *s)
{
    memset(s->layer, 0, sizeof(s->layer));
    s->latched = false;
    s->bank = 0;
    s->unit = 0;
    s->last_mode = 0;
    s->last_mode_valid = false;
    s->last_video_active = false;
    s->force_dump = false;
    s->force_evf_dump = false;
    s->lv_stall_ticks = 0;
    s->lv_stall_raw_frames = 0;
    s->evf_lv_recoveries = 0;
    g_free(s->refused);
    s->refused = NULL;
    g_free(s->video_refused);
    s->video_refused = NULL;
    z63_scanout_fc_invalidate(s, true);
}

/* The console's refresh: the timer has already put the last frame in the
 * surface, so there is nothing to compose here. */
static void z63_scanout_refresh(void *opaque)
{
}

static const GraphicHwOps z63_scanout_ops = {
    .gfx_update = z63_scanout_refresh,
};

static void z63_scanout_init(Z63Display *disp, Z63Scanout *s,
                             const char *dump, const char *live)
{
    s->disp = disp;
    s->evf_lv_recovery_enable = true;
    {
        const char *fe = getenv("Z63_SCANOUT_FAST");
        s->fast_enable = !(fe && fe[0] == '0' && fe[1] == '\0');
        const char *ve = getenv("Z63_SCANOUT_VERIFY");
        s->verify_enable = (ve && ve[0] == '1' && ve[1] == '\0');
        const char *po = getenv("Z63_SCANOUT_PROFILE");
        if (po && *po) {
            s->prof.enabled = true;
            s->prof.out_path = g_strdup(po);
            const char *pg = getenv("Z63_SCANOUT_PROFILE_GATE");
            if (pg && *pg) {
                s->prof.gate_path = g_strdup(pg);
            }
            g_z63_scanout_prof_inst = s;
            atexit(z63_scanout_prof_atexit);
        }
    }
    s->yuva_row = z63_yuva_dispatch();
    z63_yuv_table_init(&s->yuv);
    s->video_row = z63_video_row_dispatch();
    s->dump = g_strdup(dump);
    if (live && *live) {
        s->live = z63_live_open(live, Z63_LIVE_CAPACITY, "scanout-live");
    }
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
