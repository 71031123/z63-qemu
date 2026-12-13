/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Nikon Z 6III -- IPU (Image Processing / Neural Processing Unit) at 0x15d80000
 * + NP2K dual-backend bridge for all EXPEED 7 AI subject detection models.
 *
 * Verified against Z6III C2.00 firmware (eg2010_0200i1.bi):
 *   FUN_40c0b928 (init, GIC SPI 274 / INTID 0x132)
 *   FUN_40c0b98c (ISR: RX 4x u32 from +0x00, pop via +0x08|=4, W1C +0x18)
 *   FUN_40c0bbb8 (DMA windows +0x88..+0x9c, reset release +0x84=0)
 *   FUN_40c0c128 (TX 4x u32 to +0x04, commit via +0x08|=2)
 *   LAB_40c98bd4 (IPUSVC: boot hello cmd=1 -> cfg cmd=5 -> DAT_a02fbdbbc=1)
 *   FUN_40c8786c / FUN_40fd6d14 / FUN_40fd6ea4 (res 700 Human, 10 boxes, max @ +0xc6)
 *   LAB_40c87b9c / FUN_40fd7190 / FUN_40fd74e8 (code 1010=0x3f2 Human Eye 720+710)
 *   FUN_40c88390 / FUN_40fd7794 / FUN_40fd7a3c (res 740 Animal / 744 Bird / NP2K 0x1f)
 *   FUN_40c88720 / FUN_40fd7f34 / FUN_40fd81d4 (res 750 Vehicle / 754 Airplane / NP2K 0x20)
 */
#ifndef HW_ARM_NIKON_Z63_IPU_H
#define HW_ARM_NIKON_Z63_IPU_H

#include "qemu/osdep.h"
#include "hw/irq.h"
#include "system/memory.h"
#include "system/address-spaces.h"
#include "qemu/timer.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include <dlfcn.h>

#define Z63_IPU_BASE        0x15d80000ULL
#define Z63_IPU_SIZE        0x1000
#define Z63_IPU_SPI         274
#define Z63_IPU_FIFO_DEPTH  32
#define Z63_IPU_IMG_W       384U
#define Z63_IPU_IMG_H       256U
#define Z63_IPU_IMG_BYTES   (Z63_IPU_IMG_W * Z63_IPU_IMG_H * 3U)
#define Z63_IPU_MODEL_SLOTS 5

/* Legacy S30 single-model ABI */
typedef int (*Z63E7InitFn)(const char *fw_path, const char *plan_path);
typedef int (*Z63E7RunChwFn)(const uint8_t *raw_chw_294912,
                             uint8_t *out_heads_0x6300_opt,
                             uint16_t *out_records_16x6,
                             uint32_t *out_count,
                             uint16_t *out_max_scores_6_opt);

/* S31 universal multi-species PCNN ABI */
typedef int (*Z63E7IpuInitFn)(const char *fw_path);
typedef int (*Z63E7IpuRunDetFn)(uint32_t res_id,
                                const uint8_t *raw_chw_294912,
                                uint8_t *out_heads_opt,
                                size_t out_heads_cap,
                                uint16_t *out_recs_16x6,
                                uint32_t *out_count,
                                uint16_t *out_max_scores_16_opt);
typedef int (*Z63E7IpuRunEyeFn)(const uint8_t *full_chw_294912,
                                int32_t crop_x, int32_t crop_y, int32_t crop_sz,
                                int32_t *out_eye1_xy_sc,
                                int32_t *out_eye2_xy_sc,
                                uint32_t *out_flag);

/* S33 ABI v2: capacity-bounded detector (fixes C-P1-2) + model_dir + GPU control */
typedef int (*Z63E7IpuAbiVerFn)(void);
typedef int (*Z63E7IpuRunDetV2Fn)(uint32_t res_id,
                                  const uint8_t *raw_chw_294912,
                                  uint8_t *out_heads_opt,
                                  size_t out_heads_cap,
                                  uint16_t *out_recs_opt,
                                  uint32_t out_recs_cap,
                                  uint32_t *out_count,
                                  uint16_t *out_max_scores_opt,
                                  uint32_t out_max_scores_cap);
typedef int (*Z63E7IpuSetModelDirFn)(const char *model_dir_or_null,
                                     const char *variant_opt);
typedef int (*Z63E7IpuSetGpuModeFn)(int mode);
typedef int (*Z63E7IpuRuntimeInfoFn)(char *json_buf, size_t cap);

typedef struct Z63IpuMsg {
    uint32_t w[4];
} Z63IpuMsg;

typedef struct Z63IpuModelCache {
    uint32_t res_id;
    bool valid;
    uint64_t hash;
    uint32_t count;
    uint16_t recs[16][6];
    uint16_t max_sc[16];
} Z63IpuModelCache;

typedef struct Z63Ipu {
    MemoryRegion mr;
    qemu_irq irq;
    QEMUTimer *reply_timer;

    /* Control / config registers */
    uint32_t fifo_ctrl;     /* +0x08 */
    uint32_t thresh;        /* +0x10 (0x1c04) */
    uint32_t irq_status;    /* +0x14 */
    uint32_t irq_mask;      /* +0x1c (0x23) */
    uint32_t timeout;       /* +0x20 (20000) */
    uint32_t reset_ctl;     /* +0x84 (1=reset, 0=run) */
    uint32_t win0_hi;       /* +0x88 */
    uint32_t win0_lo;       /* +0x8c */
    uint32_t win0_sz;       /* +0x90 */
    uint32_t win1_hi;       /* +0x94 */
    uint32_t win1_lo;       /* +0x98 */
    uint32_t win1_sz;       /* +0x9c */

    /* TX staging (ARM -> IPU) */
    uint32_t tx_buf[4];
    unsigned tx_idx;

    /* RX FIFO (IPU -> ARM) */
    Z63IpuMsg rx_q[Z63_IPU_FIFO_DEPTH];
    unsigned rx_head;
    unsigned rx_count;
    unsigned rx_word_idx;

    /* Pending asynchronous replies */
    Z63IpuMsg pending_q[Z63_IPU_FIFO_DEPTH];
    unsigned pending_head;
    unsigned pending_count;

    /* Real PCNN inference bridge (S31 multi-species + S30 legacy fallback) */
    char *ai_spec;
    void *dl_handle;
    Z63E7InitFn fn_init;
    Z63E7RunChwFn fn_run;
    Z63E7IpuInitFn fn_ipu_init;
    Z63E7IpuRunDetFn fn_ipu_det;
    Z63E7IpuRunEyeFn fn_ipu_eye;
    Z63E7IpuAbiVerFn fn_ipu_abi_ver;
    Z63E7IpuRunDetV2Fn fn_ipu_det_v2;
    Z63E7IpuSetModelDirFn fn_ipu_set_model_dir;
    Z63E7IpuSetGpuModeFn fn_ipu_set_gpu_mode;
    Z63E7IpuRuntimeInfoFn fn_ipu_runtime_info;
    int abi_version;
    char *gpu_mode;
    char *model_dir_spec;
    bool bridge_loaded;
    bool multi_species;
    uint8_t *img_scratch;

    /* Per-model content-hash cache (avoids thrashing in Auto/Dual-backend mode) */
    Z63IpuModelCache mcache[Z63_IPU_MODEL_SLOTS];
    int last_cache_slot;

    /* Stage-2 human eye cache */
    bool eye_cache_valid;
    uint64_t eye_cache_hash;
    int32_t eye_cache_cx, eye_cache_cy, eye_cache_sz;
    int32_t last_eye1[3];
    int32_t last_eye2[3];
    uint32_t last_eye_flag;

    /* Telemetry */
    bool booted;
    bool ready;
    uint64_t tx_cmds;
    uint64_t tx_acks;
    uint64_t infer_jobs;
    uint64_t infer_runs;
    uint64_t infer_cache_hits;
    uint64_t res700_jobs;
    uint64_t res1010_jobs;
    uint64_t res740_jobs;
    uint64_t res744_jobs;
    uint64_t res750_jobs;
    uint64_t res754_jobs;
    uint64_t np2k_anm_jobs;
    uint64_t np2k_veh_jobs;
    uint64_t sensor_fallback_fills;
    uint32_t last_res_id;
    uint32_t last_det_count;
    uint64_t last_img_hash;
    bool c200_guest_shortcuts;
} Z63Ipu;

static Z63Ipu *z63_ipu_singleton;

static int z63_ipu_model_slot(uint32_t res_id)
{
    switch (res_id) {
    case 700u: return 0;
    case 740u: return 1;
    case 744u: return 2;
    case 750u: return 3;
    case 754u: return 4;
    default:   return -1;
    }
}

static uint64_t z63_ipu_fnv1a64(const uint8_t *data, size_t len)
{
    /* Fast 4-way 64-bit word hash for internal IPU model cache key.
     * 32 bytes/iter with independent lanes breaks serial multiply latency. */
    const uint64_t prime = 1099511628211ULL;
    uint64_t h0 = 14695981039346656037ULL ^ (uint64_t)len;
    uint64_t h1 = 0x9e3779b97f4a7c15ULL;
    uint64_t h2 = 0xc2b2ae3d27d4eb4fULL;
    uint64_t h3 = 0x165667b19e3779f9ULL;
    size_t i = 0;
    for (; i + 32 <= len; i += 32) {
        uint64_t w0, w1, w2, w3;
        memcpy(&w0, data + i, 8);
        memcpy(&w1, data + i + 8, 8);
        memcpy(&w2, data + i + 16, 8);
        memcpy(&w3, data + i + 24, 8);
        h0 = (h0 ^ w0) * prime;
        h1 = (h1 ^ w1) * prime;
        h2 = (h2 ^ w2) * prime;
        h3 = (h3 ^ w3) * prime;
    }
    uint64_t hi = h2 ^ (h3 * 0x94d049bb133111ebULL);
    uint64_t h = (h0 ^ (h1 * 0xbf58476d1ce4e5b9ULL)) ^
                 ((hi >> 17) | (hi << 47));
    for (; i + 8 <= len; i += 8) {
        uint64_t w;
        memcpy(&w, data + i, 8);
        h = (h ^ w) * prime;
    }
    for (; i < len; i++) {
        h = (h ^ (uint64_t)data[i]) * prime;
    }
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return h;
}

static void z63_ipu_reset_caches(Z63Ipu *ipu)
{
    static const uint32_t slot_ids[Z63_IPU_MODEL_SLOTS] = { 700u, 740u, 744u, 750u, 754u };
    for (int i = 0; i < Z63_IPU_MODEL_SLOTS; i++) {
        memset(&ipu->mcache[i], 0, sizeof(ipu->mcache[i]));
        ipu->mcache[i].res_id = slot_ids[i];
    }
    ipu->last_cache_slot = -1;
    ipu->eye_cache_valid = false;
    memset(ipu->last_eye1, 0, sizeof(ipu->last_eye1));
    memset(ipu->last_eye2, 0, sizeof(ipu->last_eye2));
    ipu->last_eye_flag = 0;
}

static bool z63_ipu_parse_gpu_mode(const char *s, int *out_mode)
{
    if (!s || !*s || strcmp(s, "auto") == 0) {
        *out_mode = 1;
        return true;
    }
    if (strcmp(s, "off") == 0) {
        *out_mode = 0;
        return true;
    }
    if (strcmp(s, "on") == 0) {
        *out_mode = 2;
        return true;
    }
    return false;
}

static bool z63_ipu_apply_gpu_mode(Z63Ipu *ipu, const char *mode_str, Error **errp)
{
    int mode = 1;
    if (!z63_ipu_parse_gpu_mode(mode_str, &mode)) {
        error_setg(errp, "Z63_IPU: ipu-gpu must be auto, on, or off (got '%s')",
                   mode_str ? mode_str : "");
        return false;
    }
    char *copy = g_strdup((mode_str && *mode_str) ? mode_str : "auto");
    g_free(ipu->gpu_mode);
    ipu->gpu_mode = copy;
    z63_ipu_reset_caches(ipu);
    if (ipu->bridge_loaded && ipu->fn_ipu_set_gpu_mode) {
        int rc = ipu->fn_ipu_set_gpu_mode(mode);
        if (rc != 0) {
            error_setg(errp, "Z63_IPU: e7_ipu_set_gpu_mode(%s) failed rc=%d",
                       ipu->gpu_mode, rc);
            return false;
        }
    }
    return true;
}

static bool z63_ipu_apply_model_dir(Z63Ipu *ipu, const char *spec, Error **errp)
{
    char *copy = g_strdup(spec ? spec : "");
    g_free(ipu->model_dir_spec);
    ipu->model_dir_spec = copy;
    spec = ipu->model_dir_spec;
    z63_ipu_reset_caches(ipu);

    if (!ipu->bridge_loaded || !ipu->fn_ipu_set_model_dir) {
        return true;
    }
    if (!spec || !*spec || strcmp(spec, "stock") == 0) {
        int rc = ipu->fn_ipu_set_model_dir(NULL, "stock");
        if (rc != 0) {
            error_setg(errp, "Z63_IPU: e7_ipu_set_model_dir(stock) failed rc=%d", rc);
            return false;
        }
        return true;
    }

    g_autofree char *dir_copy = g_strdup(spec);
    const char *variant = NULL;
    char *colon = strrchr(dir_copy, ':');
    if (colon && (strcmp(colon + 1, "v2") == 0 ||
                  strcmp(colon + 1, "v3") == 0 ||
                  strcmp(colon + 1, "stock") == 0)) {
        *colon = '\0';
        variant = colon + 1;
    }
    int rc = ipu->fn_ipu_set_model_dir(dir_copy, variant);
    if (rc != 0) {
        error_setg(errp, "Z63_IPU: e7_ipu_set_model_dir(%s, %s) failed rc=%d",
                   dir_copy, variant ? variant : "default", rc);
        return false;
    }
    return true;
}

static void z63_ipu_clear_bridge_syms(Z63Ipu *ipu)
{
    if (ipu->dl_handle) {
        dlclose(ipu->dl_handle);
        ipu->dl_handle = NULL;
    }
    ipu->bridge_loaded = false;
    ipu->multi_species = false;
    ipu->abi_version = 0;
    ipu->fn_init = NULL;
    ipu->fn_run = NULL;
    ipu->fn_ipu_init = NULL;
    ipu->fn_ipu_det = NULL;
    ipu->fn_ipu_eye = NULL;
    ipu->fn_ipu_abi_ver = NULL;
    ipu->fn_ipu_det_v2 = NULL;
    ipu->fn_ipu_set_model_dir = NULL;
    ipu->fn_ipu_set_gpu_mode = NULL;
    ipu->fn_ipu_runtime_info = NULL;
}

static bool z63_ipu_load_bridge(Z63Ipu *ipu, const char *spec, Error **errp)
{
    char *copy = g_strdup(spec ? spec : "");
    g_free(ipu->ai_spec);
    ipu->ai_spec = copy;
    spec = ipu->ai_spec;
    z63_ipu_reset_caches(ipu);

    if (!spec || !*spec) {
        z63_ipu_clear_bridge_syms(ipu);
        return true;
    }

    /* Spec formats:
     *   S31/S33 multi-species: "<libz63_e7_ipu.so>|<eg2010_0200i1.bi>"
     *   S30 legacy:            "<libz63_e7_bird.so>|<eg2010_0200i1.bi>|<plan.bin>"
     */
    g_auto(GStrv) parts = g_strsplit(spec, "|", 3);
    if (!parts || !parts[0] || !parts[1]) {
        error_setg(errp, "ipu-ai-spec must be so_path|fw_path[|plan_path]");
        return false;
    }

    z63_ipu_clear_bridge_syms(ipu);

    void *h = dlopen(parts[0], RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        error_setg(errp, "Z63_IPU: dlopen(%s) failed: %s", parts[0], dlerror());
        return false;
    }

    Z63E7IpuInitFn f_m_init = (Z63E7IpuInitFn)dlsym(h, "e7_ipu_init");
    Z63E7IpuRunDetFn f_m_det = (Z63E7IpuRunDetFn)dlsym(h, "e7_ipu_run_detector");
    Z63E7IpuRunEyeFn f_m_eye = (Z63E7IpuRunEyeFn)dlsym(h, "e7_ipu_run_eye_crop");
    Z63E7IpuAbiVerFn f_m_ver = (Z63E7IpuAbiVerFn)dlsym(h, "e7_ipu_abi_version");
    Z63E7IpuRunDetV2Fn f_m_det_v2 = (Z63E7IpuRunDetV2Fn)dlsym(h, "e7_ipu_run_detector_v2");
    Z63E7IpuSetModelDirFn f_m_mdir = (Z63E7IpuSetModelDirFn)dlsym(h, "e7_ipu_set_model_dir");
    Z63E7IpuSetGpuModeFn f_m_gpu = (Z63E7IpuSetGpuModeFn)dlsym(h, "e7_ipu_set_gpu_mode");
    Z63E7IpuRuntimeInfoFn f_m_info = (Z63E7IpuRuntimeInfoFn)dlsym(h, "e7_ipu_get_runtime_info");

    if (f_m_init && (f_m_det_v2 || f_m_det)) {
        if (f_m_init(parts[1]) != 0) {
            dlclose(h);
            error_setg(errp, "Z63_IPU: e7_ipu_init(%s) failed", parts[1]);
            return false;
        }
        ipu->dl_handle = h;
        ipu->fn_ipu_init = f_m_init;
        ipu->fn_ipu_det = f_m_det;
        ipu->fn_ipu_eye = f_m_eye;
        ipu->fn_ipu_abi_ver = f_m_ver;
        ipu->fn_ipu_det_v2 = f_m_det_v2;
        ipu->fn_ipu_set_model_dir = f_m_mdir;
        ipu->fn_ipu_set_gpu_mode = f_m_gpu;
        ipu->fn_ipu_runtime_info = f_m_info;
        ipu->abi_version = f_m_ver ? f_m_ver() : 1;
        ipu->bridge_loaded = true;
        ipu->multi_species = true;
        if (!ipu->img_scratch) {
            ipu->img_scratch = g_malloc(Z63_IPU_IMG_BYTES);
        }
        if (ipu->model_dir_spec && *ipu->model_dir_spec) {
            if (!z63_ipu_apply_model_dir(ipu, ipu->model_dir_spec, errp)) {
                z63_ipu_clear_bridge_syms(ipu);
                return false;
            }
        }
        if (ipu->gpu_mode && *ipu->gpu_mode) {
            if (!z63_ipu_apply_gpu_mode(ipu, ipu->gpu_mode, errp)) {
                z63_ipu_clear_bridge_syms(ipu);
                return false;
            }
        }
        error_report("Z63_IPU: loaded universal multi-species PCNN bridge (%s, abi_v=%d, gpu=%s)",
                     parts[0], ipu->abi_version, ipu->gpu_mode ? ipu->gpu_mode : "auto");
        return true;
    }

    /* Fallback: S30 single-model e7_bird ABI */
    if (!parts[2]) {
        dlclose(h);
        error_setg(errp, "Z63_IPU: legacy e7_bird .so requires so_path|fw_path|plan_path");
        return false;
    }
    Z63E7InitFn f_init = (Z63E7InitFn)dlsym(h, "e7_bird_init");
    Z63E7RunChwFn f_run = (Z63E7RunChwFn)dlsym(h, "e7_bird_run_chw");
    if (!f_init || !f_run) {
        dlclose(h);
        error_setg(errp, "Z63_IPU: missing e7_ipu_init or e7_bird_init in %s", parts[0]);
        return false;
    }
    if (f_init(parts[1], parts[2]) != 0) {
        dlclose(h);
        error_setg(errp, "Z63_IPU: e7_bird_init(%s, %s) failed", parts[1], parts[2]);
        return false;
    }
    ipu->dl_handle = h;
    ipu->fn_init = f_init;
    ipu->fn_run = f_run;
    ipu->bridge_loaded = true;
    ipu->multi_species = false;
    if (!ipu->img_scratch) {
        ipu->img_scratch = g_malloc(Z63_IPU_IMG_BYTES);
    }
    error_report("Z63_IPU: loaded legacy bit-exact e7-bird-network bridge (%s)", parts[0]);
    return true;
}

static char *z63_ipu_state_json(const Z63Ipu *ipu)
{
    int slot = ipu->last_cache_slot;
    uint32_t boxes_res_id = 0;
    if (slot >= 0 && slot < Z63_IPU_MODEL_SLOTS && ipu->mcache[slot].valid) {
        boxes_res_id = ipu->mcache[slot].res_id;
    }
    GString *gs = g_string_new("{");
    g_string_append_printf(gs,
        "\"booted\":%s,\"ready\":%s,\"bridge_loaded\":%s,\"multi_species\":%s,"
        "\"tx_cmds\":%" PRIu64 ",\"tx_acks\":%" PRIu64 ","
        "\"infer_jobs\":%" PRIu64 ",\"infer_runs\":%" PRIu64 ","
        "\"infer_cache_hits\":%" PRIu64 ","
        "\"res700_jobs\":%" PRIu64 ",\"res1010_jobs\":%" PRIu64 ","
        "\"res740_jobs\":%" PRIu64 ",\"res744_jobs\":%" PRIu64 ","
        "\"res750_jobs\":%" PRIu64 ",\"res754_jobs\":%" PRIu64 ","
        "\"np2k_anm_jobs\":%" PRIu64 ",\"np2k_veh_jobs\":%" PRIu64 ","
        "\"sensor_fallback_fills\":%" PRIu64 ","
        "\"last_res_id\":%u,\"boxes_res_id\":%u,\"last_det_count\":%u,"
        "\"last_img_hash\":\"%016" PRIx64 "\","
        "\"last_eye\":[%d,%d,%d,%d,%d,%d,%u],"
        "\"model_counts\":{\"700\":%u,\"740\":%u,\"744\":%u,\"750\":%u,\"754\":%u},"
        "\"boxes\":[",
        ipu->booted ? "true" : "false",
        ipu->ready ? "true" : "false",
        ipu->bridge_loaded ? "true" : "false",
        ipu->multi_species ? "true" : "false",
        ipu->tx_cmds, ipu->tx_acks,
        ipu->infer_jobs, ipu->infer_runs, ipu->infer_cache_hits,
        ipu->res700_jobs, ipu->res1010_jobs,
        ipu->res740_jobs, ipu->res744_jobs,
        ipu->res750_jobs, ipu->res754_jobs,
        ipu->np2k_anm_jobs, ipu->np2k_veh_jobs,
        ipu->sensor_fallback_fills,
        ipu->last_res_id, boxes_res_id, ipu->last_det_count, ipu->last_img_hash,
        ipu->last_eye1[0], ipu->last_eye1[1], ipu->last_eye1[2],
        ipu->last_eye2[0], ipu->last_eye2[1], ipu->last_eye2[2],
        ipu->last_eye_flag,
        ipu->mcache[0].valid ? ipu->mcache[0].count : 0u,
        ipu->mcache[1].valid ? ipu->mcache[1].count : 0u,
        ipu->mcache[2].valid ? ipu->mcache[2].count : 0u,
        ipu->mcache[3].valid ? ipu->mcache[3].count : 0u,
        ipu->mcache[4].valid ? ipu->mcache[4].count : 0u);

    if (slot >= 0 && slot < Z63_IPU_MODEL_SLOTS && ipu->mcache[slot].valid) {
        const Z63IpuModelCache *mc = &ipu->mcache[slot];
        uint32_t n = MIN(mc->count, 16u);
        for (uint32_t i = 0; i < n; i++) {
            g_string_append_printf(gs, "%s[%u,%u,%u,%u,%u,%u]",
                i ? "," : "",
                mc->recs[i][0], mc->recs[i][1],
                mc->recs[i][2], mc->recs[i][3],
                mc->recs[i][4], mc->recs[i][5]);
        }
    }
    g_string_append_printf(gs, "],\"abi_version\":%d,\"gpu_mode\":\"%s\",\"model_dir\":\"%s\"",
        ipu->abi_version,
        ipu->gpu_mode ? ipu->gpu_mode : "auto",
        ipu->model_dir_spec ? ipu->model_dir_spec : "");
    if (ipu->bridge_loaded && ipu->fn_ipu_runtime_info) {
        char info_buf[4096];
        if (ipu->fn_ipu_runtime_info(info_buf, sizeof(info_buf)) == 0) {
            g_string_append_printf(gs, ",\"engine_info\":%s", info_buf);
        }
    }
    g_string_append(gs, "}");
    return g_string_free(gs, FALSE);
}

static void z63_ipu_update_irq(Z63Ipu *ipu)
{
    bool level = (ipu->irq_status & ipu->irq_mask) != 0;
    qemu_set_irq(ipu->irq, level ? 1 : 0);
}

static void z63_ipu_push_rx(Z63Ipu *ipu, const Z63IpuMsg *msg)
{
    if (ipu->rx_count >= Z63_IPU_FIFO_DEPTH) {
        error_report("Z63_IPU: RX FIFO full, dropping cmd=0x%x", msg->w[0]);
        return;
    }
    unsigned tail = (ipu->rx_head + ipu->rx_count) % Z63_IPU_FIFO_DEPTH;
    ipu->rx_q[tail] = *msg;
    ipu->rx_count++;
    ipu->irq_status |= 0x01;
    z63_ipu_update_irq(ipu);
}

static void z63_ipu_schedule_reply(Z63Ipu *ipu, const Z63IpuMsg *msg, int64_t delay_ns)
{
    if (ipu->pending_count >= Z63_IPU_FIFO_DEPTH) {
        error_report("Z63_IPU: pending reply queue full");
        return;
    }
    unsigned tail = (ipu->pending_head + ipu->pending_count) % Z63_IPU_FIFO_DEPTH;
    ipu->pending_q[tail] = *msg;
    ipu->pending_count++;
    if (!timer_pending(ipu->reply_timer)) {
        timer_mod(ipu->reply_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + delay_ns);
    }
}

static void z63_ipu_reset(Z63Ipu *ipu)
{
    ipu->reset_ctl = 1;
    ipu->rx_head = ipu->rx_count = ipu->rx_word_idx = 0;
    ipu->pending_head = ipu->pending_count = 0;
    ipu->tx_idx = 0;
    ipu->booted = false;
    ipu->ready = false;
    ipu->irq_status = 0;
    z63_ipu_reset_caches(ipu);
    if (ipu->reply_timer) {
        timer_del(ipu->reply_timer);
    }
    z63_ipu_update_irq(ipu);
}

static void z63_ipu_reply_cb(void *opaque)
{
    Z63Ipu *ipu = opaque;
    while (ipu->pending_count > 0 && ipu->rx_count < Z63_IPU_FIFO_DEPTH) {
        Z63IpuMsg msg = ipu->pending_q[ipu->pending_head];
        ipu->pending_head = (ipu->pending_head + 1) % Z63_IPU_FIFO_DEPTH;
        ipu->pending_count--;
        z63_ipu_push_rx(ipu, &msg);
    }
    if (ipu->pending_count > 0) {
        timer_mod(ipu->reply_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000000LL);
    }
}

/* Sample live virtual sensor RGB CHW (384x256x3) with fallback to guest DRAM */
static bool z63_ipu_sample_chw(Z63Ipu *ipu, uint64_t img_addr, uint8_t *chw)
{
    if (z63_z9lab &&
        z63_z9lab_sample_rgb_chw(z63_z9lab, chw, Z63_IPU_IMG_W, Z63_IPU_IMG_H)) {
        ipu->sensor_fallback_fills++;
        if (img_addr >= 0xa00000000ULL &&
            img_addr + Z63_IPU_IMG_BYTES <= 0xb00000000ULL) {
            address_space_write(&address_space_memory, img_addr,
                                MEMTXATTRS_UNSPECIFIED, chw, Z63_IPU_IMG_BYTES);
        }
        return true;
    }
    if (img_addr >= 0xa00000000ULL &&
        img_addr + Z63_IPU_IMG_BYTES <= 0xb00000000ULL) {
        if (address_space_read(&address_space_memory, img_addr,
                               MEMTXATTRS_UNSPECIFIED, chw,
                               Z63_IPU_IMG_BYTES) == MEMTX_OK) {
            return true;
        }
        memset(chw, 0, Z63_IPU_IMG_BYTES);
        return false;
    }
    return false;
}

/* Shared cached Stage-1 inference for res 700 / 740 / 744 / 750 / 754 */
static Z63IpuModelCache *z63_ipu_eval_detector(Z63Ipu *ipu, uint32_t res_id,
                                               const uint8_t *chw)
{
    int slot = z63_ipu_model_slot(res_id);
    if (slot < 0) {
        return NULL;
    }
    uint64_t h = z63_ipu_fnv1a64(chw, Z63_IPU_IMG_BYTES);
    ipu->last_img_hash = h;
    Z63IpuModelCache *mc = &ipu->mcache[slot];

    if (!mc->valid || mc->hash != h) {
        uint32_t cnt = 0;
        uint16_t recs[16][6];
        uint16_t max_sc[16];
        memset(recs, 0, sizeof(recs));
        memset(max_sc, 0, sizeof(max_sc));
        int st = -1;
        if (ipu->multi_species && ipu->fn_ipu_det_v2) {
            st = ipu->fn_ipu_det_v2(res_id, chw, NULL, 0,
                                    &recs[0][0], 16u, &cnt, max_sc, 16u);
        } else if (ipu->multi_species && ipu->fn_ipu_det) {
            /* Legacy v1 .so defense-in-depth: widen heap staging buffer */
            g_autofree uint16_t *wide_recs = g_new0(uint16_t, 64u * 6u);
            st = ipu->fn_ipu_det(res_id, chw, NULL, 0, wide_recs, &cnt, max_sc);
            if (st == 0) {
                uint32_t copy_n = MIN(cnt, 16u);
                memcpy(recs, wide_recs, copy_n * 6u * sizeof(uint16_t));
            }
        } else if (ipu->fn_run && (res_id == 744u || res_id == 740u)) {
            g_autofree uint16_t *wide_recs = g_new0(uint16_t, 64u * 6u);
            st = ipu->fn_run(chw, NULL, wide_recs, &cnt, max_sc);
            if (st == 0) {
                uint32_t copy_n = MIN(cnt, 16u);
                memcpy(recs, wide_recs, copy_n * 6u * sizeof(uint16_t));
            }
        }
        ipu->infer_runs++;
        if (st == 0) {
            mc->res_id = res_id;
            mc->valid = true;
            mc->hash = h;
            mc->count = MIN(cnt, 16u);
            memcpy(mc->recs, recs, sizeof(recs));
            memcpy(mc->max_sc, max_sc, sizeof(max_sc));
            error_report("Z63_IPU: real infer #%" PRIu64
                         " res=%u hash=%016" PRIx64 " outputs=%u"
                         " top=(%u,%u,%u,%u sc=%u cls=%u)",
                         ipu->infer_runs, res_id, h, mc->count,
                         cnt ? recs[0][0] : 0, cnt ? recs[0][1] : 0,
                         cnt ? recs[0][2] : 0, cnt ? recs[0][3] : 0,
                         cnt ? recs[0][4] : 0, cnt ? recs[0][5] : 0);
        } else {
            mc->valid = false;
            mc->count = 0;
            error_report("Z63_IPU: infer res=%u failed st=%d", res_id, st);
        }
    } else {
        ipu->infer_cache_hits++;
    }

    ipu->last_cache_slot = slot;
    ipu->last_res_id = res_id;
    ipu->last_det_count = mc->valid ? mc->count : 0u;
    return mc;
}

static void z63_ipu_pack_stage1_payload(uint32_t res_id, bool legacy_remap_740,
                                        const Z63IpuModelCache *mc,
                                        uint8_t out_payload[0xe8],
                                        uint32_t *out_count)
{
    memset(out_payload, 0, 0xe8);
    uint32_t max_boxes = (res_id == 700u) ? 10u : 16u;
    uint32_t count = (mc && mc->valid) ? MIN(mc->count, max_boxes) : 0u;

    static const uint16_t legacy_res740_cls_map[6] = { 6, 7, 8, 9, 6, 7 };
    for (uint32_t i = 0; i < count; i++) {
        uint16_t rec[6];
        memcpy(rec, mc->recs[i], sizeof(rec));
        if (legacy_remap_740 && res_id == 740u) {
            rec[5] = rec[5] < 6 ? legacy_res740_cls_map[rec[5]] : 6;
        }
        memcpy(out_payload + i * 12u, rec, 12u);
    }

    if (mc && mc->valid) {
        if (res_id == 700u || res_id == 754u) {
            memcpy(out_payload + 0xc6, mc->max_sc, 3 * sizeof(uint16_t));
        } else if (res_id == 744u) {
            memcpy(out_payload + 0xcc, mc->max_sc, 6 * sizeof(uint16_t));
        } else if (res_id == 750u) {
            memcpy(out_payload + 0xd0, mc->max_sc, 8 * sizeof(uint16_t));
        } else if (res_id == 740u) {
            if (legacy_remap_740) {
                uint16_t sc10[10];
                memset(sc10, 0, sizeof(sc10));
                for (uint32_t c = 0; c < 6; c++) {
                    uint16_t dst = legacy_res740_cls_map[c];
                    if (mc->max_sc[c] > sc10[dst]) sc10[dst] = mc->max_sc[c];
                }
                memcpy(out_payload + 0xd4, sc10, sizeof(sc10));
            } else {
                memcpy(out_payload + 0xd4, mc->max_sc, 10 * sizeof(uint16_t));
            }
        }
    }
    *out_count = count;
}

static void z63_ipu_run_stage1_job(Z63Ipu *ipu, uint32_t res_id,
                                   uint64_t param_addr, uint64_t img_addr,
                                   uint32_t img_w, uint32_t img_h,
                                   uint64_t out_buf, uint32_t out_sz)
{
    if (!ipu->bridge_loaded || !ipu->img_scratch ||
        img_w != Z63_IPU_IMG_W || img_h != Z63_IPU_IMG_H ||
        out_buf < 0xa00000000ULL || out_buf >= 0xb00000000ULL || out_sz < 0xd0) {
        uint32_t zero_cnt = 0;
        address_space_write(&address_space_memory, param_addr + 0x40,
                            MEMTXATTRS_UNSPECIFIED, &zero_cnt, sizeof(zero_cnt));
        return;
    }

    uint8_t *chw = ipu->img_scratch;
    if (!z63_ipu_sample_chw(ipu, img_addr, chw)) {
        uint32_t zero_cnt = 0;
        address_space_write(&address_space_memory, param_addr + 0x40,
                            MEMTXATTRS_UNSPECIFIED, &zero_cnt, sizeof(zero_cnt));
        return;
    }

    Z63IpuModelCache *mc = z63_ipu_eval_detector(ipu, res_id, chw);
    bool remap_740_bird = !ipu->multi_species;
    /* In Auto-Area / All-Subject AF-C, firmware submits res=740 (10-class
     * animal+bird). When res=740 returns 0 detections, cascade to the real
     * firmware bird detector res=744 (pcnnp_744_bird.bin) and remap its
     * bird body/head/eye boxes (cls 0..5 -> 6..9) into res=740 payload. */
    if (res_id == 740u && ipu->multi_species && (!mc || mc->count == 0) &&
        !getenv("Z63_DISABLE_V04_FIX")) {
        Z63IpuModelCache *mc744 = z63_ipu_eval_detector(ipu, 744u, chw);
        if (mc744 && mc744->valid && mc744->count > 0) {
            mc = mc744;
            remap_740_bird = true;
            z63_af_neupro_on_bird_det(chw, mc744->recs[0]);
        }
    } else if (res_id == 744u && mc && mc->count > 0) {
        z63_af_neupro_on_bird_det(chw, mc->recs[0]);
    } else if (res_id == 700u && mc && mc->count > 0) {
        z63_af_neupro_on_face_det(chw, mc->recs[0]);
    }
    uint8_t out_payload[0xe8];
    uint32_t count = 0;
    z63_ipu_pack_stage1_payload(res_id, remap_740_bird, mc, out_payload, &count);

    uint32_t write_sz = MIN((uint32_t)sizeof(out_payload), out_sz);
    address_space_write(&address_space_memory, out_buf,
                        MEMTXATTRS_UNSPECIFIED, out_payload, write_sz);
    address_space_write(&address_space_memory, param_addr + 0x40,
                        MEMTXATTRS_UNSPECIFIED, &count, sizeof(count));
}

/* Stage-2 Human Eye composite job (code = 1010 = 0x3f2, chains res 720 + res 710) */
static void z63_ipu_run_eye1010_job(Z63Ipu *ipu, uint64_t param_addr)
{
    if (!ipu->bridge_loaded || !ipu->multi_species || !ipu->fn_ipu_eye ||
        !ipu->img_scratch ||
        param_addr < 0xa00000000ULL || param_addr >= 0xb00000000ULL) {
        return;
    }

    uint64_t ptrs[3] = { 0, 0, 0 };
    address_space_read(&address_space_memory, param_addr,
                       MEMTXATTRS_UNSPECIFIED, ptrs, sizeof(ptrs));
    uint64_t post_ctx   = ptrs[0];
    uint64_t res720_sub = ptrs[1];
    uint64_t res710_sub = ptrs[2];
    if (post_ctx < 0xa00000000ULL || post_ctx >= 0xb00000000ULL ||
        res720_sub < 0xa00000000ULL || res720_sub >= 0xb00000000ULL ||
        res710_sub < 0xa00000000ULL || res710_sub >= 0xb00000000ULL) {
        return;
    }

    uint64_t res720_out = 0, res710_out = 0, crop_hdr = 0;
    address_space_read(&address_space_memory, res720_sub + 0x60,
                       MEMTXATTRS_UNSPECIFIED, &crop_hdr, sizeof(crop_hdr));
    address_space_read(&address_space_memory, res720_sub + 0x68,
                       MEMTXATTRS_UNSPECIFIED, &res720_out, sizeof(res720_out));
    address_space_read(&address_space_memory, res710_sub + 0x88,
                       MEMTXATTRS_UNSPECIFIED, &res710_out, sizeof(res710_out));

    int32_t crop_x = 0, crop_y = 0, crop_sz = 0;
    if (crop_hdr >= 0xa00000000ULL && crop_hdr < 0xb00000000ULL) {
        uint64_t desc0 = 0;
        address_space_read(&address_space_memory, crop_hdr + 0x08,
                           MEMTXATTRS_UNSPECIFIED, &desc0, sizeof(desc0));
        if (desc0 >= 0xa00000000ULL && desc0 < 0xb00000000ULL) {
            int32_t d[3] = { 0, 0, 0 };
            address_space_read(&address_space_memory, desc0 + 0x2c,
                               MEMTXATTRS_UNSPECIFIED, d, sizeof(d));
            crop_x  = d[0] >> 8;
            crop_y  = d[1] >> 8;
            crop_sz = d[2] >> 8;
        }
    }
    if (crop_sz < 8) {
        int32_t fbox[4] = { 0, 0, 0, 0 };
        address_space_read(&address_space_memory, post_ctx + 0x28,
                           MEMTXATTRS_UNSPECIFIED, fbox, sizeof(fbox));
        int64_t fsz = MAX((int64_t)fbox[2], (int64_t)fbox[3]);
        if (fsz < 0) {
            fsz = 0;
        }
        int64_t csz = (fsz * (int64_t)0x133) >> 8;
        int64_t max_sz = MIN((int64_t)Z63_IPU_IMG_W, (int64_t)Z63_IPU_IMG_H);
        if (csz < 8) {
            csz = 8;
        } else if (csz > max_sz) {
            csz = max_sz;
        }
        int64_t cx = (int64_t)fbox[0] - csz / 2;
        int64_t cy = (int64_t)fbox[1] - csz / 2;
        crop_sz = (int32_t)csz;
        crop_x = (int32_t)CLAMP(cx, (int64_t)0, (int64_t)Z63_IPU_IMG_W - csz);
        crop_y = (int32_t)CLAMP(cy, (int64_t)0, (int64_t)Z63_IPU_IMG_H - csz);
    } else {
        int32_t max_sz = (int32_t)MIN(Z63_IPU_IMG_W, Z63_IPU_IMG_H);
        crop_sz = CLAMP(crop_sz, 8, max_sz);
        crop_x = CLAMP(crop_x, 0, (int32_t)Z63_IPU_IMG_W - crop_sz);
        crop_y = CLAMP(crop_y, 0, (int32_t)Z63_IPU_IMG_H - crop_sz);
    }

    uint64_t img_addr = 0;
    address_space_read(&address_space_memory, post_ctx + 0x08,
                       MEMTXATTRS_UNSPECIFIED, &img_addr, sizeof(img_addr));
    uint8_t *chw = ipu->img_scratch;
    if (!z63_ipu_sample_chw(ipu, img_addr, chw)) {
        return;
    }
    uint64_t h = z63_ipu_fnv1a64(chw, Z63_IPU_IMG_BYTES);

    if (!ipu->eye_cache_valid || ipu->eye_cache_hash != h ||
        ipu->eye_cache_cx != crop_x || ipu->eye_cache_cy != crop_y ||
        ipu->eye_cache_sz != crop_sz) {
        int32_t e1[3] = { 0, 0, 0 }, e2[3] = { 0, 0, 0 };
        uint32_t flag = 0;
        if (ipu->fn_ipu_eye(chw, crop_x, crop_y, crop_sz, e1, e2, &flag) == 0) {
            ipu->eye_cache_valid = true;
            ipu->eye_cache_hash = h;
            ipu->eye_cache_cx = crop_x;
            ipu->eye_cache_cy = crop_y;
            ipu->eye_cache_sz = crop_sz;
            memcpy(ipu->last_eye1, e1, sizeof(e1));
            memcpy(ipu->last_eye2, e2, sizeof(e2));
            ipu->last_eye_flag = flag;
            error_report("Z63_IPU: stage2 eye1010 crop=(%d,%d,%d) e1=(%d,%d,sc=%d) e2=(%d,%d,sc=%d) flag=%u",
                         crop_x, crop_y, crop_sz,
                         e1[0], e1[1], e1[2], e2[0], e2[1], e2[2], flag);
        } else {
            ipu->eye_cache_valid = false;
            ipu->eye_cache_hash = 0;
            ipu->eye_cache_cx = 0;
            ipu->eye_cache_cy = 0;
            ipu->eye_cache_sz = 0;
            memset(ipu->last_eye1, 0, sizeof(ipu->last_eye1));
            memset(ipu->last_eye2, 0, sizeof(ipu->last_eye2));
            ipu->last_eye_flag = 0;
        }
    }

    if (res720_out >= 0xa00000000ULL && res720_out < 0xb00000000ULL) {
        uint16_t pose6[3] = { 0, 0, 0 };
        address_space_write(&address_space_memory, res720_out,
                            MEMTXATTRS_UNSPECIFIED, pose6, sizeof(pose6));
    }
    if (res710_out >= 0xa00000000ULL && res710_out < 0xb00000000ULL) {
        uint32_t out7[7] = {
            (uint32_t)ipu->last_eye1[0], (uint32_t)ipu->last_eye1[1], (uint32_t)ipu->last_eye1[2],
            (uint32_t)ipu->last_eye2[0], (uint32_t)ipu->last_eye2[1], (uint32_t)ipu->last_eye2[2],
            ipu->last_eye_flag
        };
        address_space_write(&address_space_memory, res710_out,
                            MEMTXATTRS_UNSPECIFIED, out7, sizeof(out7));
    }
}

/* Normalize uncached BUFFER_EXT alias (0xc40000000+ -> 0x840000000+, matching FUN_411883f0)
 * and check against both Z6III DRAM (0xa00000000..0xb00000000) and BUFFER_EXT (0x800000000..0x900000000). */
static inline uint64_t z63_ipu_norm_pa(uint64_t pa)
{
    if (pa >= 0xc40000001ULL && pa < 0xf00000000ULL) {
        pa -= 0x400000000ULL;
    }
    return pa;
}

static inline bool z63_ipu_pa_valid(uint64_t pa)
{
    pa = z63_ipu_norm_pa(pa);
    return (pa >= 0x800000000ULL && pa < 0x900000000ULL) ||
           (pa >= 0xa00000000ULL && pa < 0xb00000000ULL);
}

static inline bool z63_ipu_pa_range_valid(uint64_t pa, uint64_t len)
{
    pa = z63_ipu_norm_pa(pa);
    if (len == 0 || pa > UINT64_MAX - len) {
        return false;
    }
    uint64_t end = pa + len;
    return (pa >= 0x800000000ULL && end <= 0x900000000ULL) ||
           (pa >= 0xa00000000ULL && end <= 0xb00000000ULL);
}

/* Translate 32-bit NP2K DSP bus address -> 64-bit ARM DRAM physical address
 * using firmware table at 0xa0281445c + slot*0x18 (FUN_40cb81bc, slots 0x48..0x4d). */
static uint64_t z63_ipu_np2k_addr32_to_64(const Z63Ipu *ipu, uint32_t dsp_addr)
{
    if (!ipu || !ipu->c200_guest_shortcuts) {
        return 0;
    }
    for (uint32_t slot = 0x48u; slot <= 0x4du; slot++) {
        uint8_t ent[0x10];
        uint64_t ea = 0xa0281445cULL + (uint64_t)slot * 0x18ULL;
        address_space_read(&address_space_memory, ea,
                           MEMTXATTRS_UNSPECIFIED, ent, sizeof(ent));
        uint32_t base32 = ldl_le_p(ent + 0x00);
        uint64_t base64 = z63_ipu_norm_pa(ldq_le_p(ent + 0x04));
        uint16_t sz_mb  = lduw_le_p(ent + 0x0c);
        uint64_t span   = (uint64_t)sz_mb << 20;
        if (sz_mb > 0 && dsp_addr >= base32 &&
            (uint64_t)(dsp_addr - base32) < span &&
            z63_ipu_pa_valid(base64)) {
            return base64 + (uint64_t)(dsp_addr - base32);
        }
    }
    return 0;
}

/* NP2K DSP2 IPCU hook for Animal (cmd 0x1f -> res 740) & Vehicle (cmd 0x20 -> res 750) */
static void z63_ipu_handle_np2k_job(uint32_t cmd, uint32_t w1_in, uint32_t w2_out)
{
    Z63Ipu *ipu = z63_ipu_singleton;
    if (!ipu || !ipu->bridge_loaded || !ipu->multi_species || !ipu->img_scratch) {
        return;
    }
    uint32_t res_id = 0;
    if (cmd == 0x1fu) {
        res_id = 740u;
        ipu->np2k_anm_jobs++;
        ipu->res740_jobs++;
    } else if (cmd == 0x20u) {
        res_id = 750u;
        ipu->np2k_veh_jobs++;
        ipu->res750_jobs++;
    } else {
        return;
    }
    ipu->infer_jobs++;

    uint64_t out_hdr = z63_ipu_norm_pa(z63_ipu_np2k_addr32_to_64(ipu, w2_out));
    if (!z63_ipu_pa_range_valid(out_hdr, 0x10) && ipu->c200_guest_shortcuts) {
        uint64_t ptr_ea = (cmd == 0x1fu) ? 0xa03d8c638ULL : 0xa03d8c800ULL;
        address_space_read(&address_space_memory, ptr_ea,
                           MEMTXATTRS_UNSPECIFIED, &out_hdr, sizeof(out_hdr));
        out_hdr = z63_ipu_norm_pa(out_hdr);
    }
    if (!z63_ipu_pa_range_valid(out_hdr, 0x10)) {
        if (ipu->np2k_anm_jobs + ipu->np2k_veh_jobs <= 6) {
            error_report("Z63_IPU: np2k cmd=0x%x w1=0x%x w2=0x%x BAD out_hdr=0x%" PRIx64,
                         cmd, w1_in, w2_out, out_hdr);
        }
        return;
    }
    uint64_t out_buf = 0;
    address_space_read(&address_space_memory, out_hdr + 0x08,
                       MEMTXATTRS_UNSPECIFIED, &out_buf, sizeof(out_buf));
    if (out_buf > 0 && out_buf < 0x100000000ULL) {
        out_buf = z63_ipu_np2k_addr32_to_64(ipu, (uint32_t)out_buf);
    }
    out_buf = z63_ipu_norm_pa(out_buf);
    if (!z63_ipu_pa_range_valid(out_buf, 0xe8)) {
        if (ipu->np2k_anm_jobs + ipu->np2k_veh_jobs <= 6) {
            error_report("Z63_IPU: np2k cmd=0x%x w1=0x%x w2=0x%x out_hdr=0x%" PRIx64
                         " BAD out_buf=0x%" PRIx64, cmd, w1_in, w2_out, out_hdr, out_buf);
        }
        return;
    }

    uint64_t in_hdr = z63_ipu_norm_pa(z63_ipu_np2k_addr32_to_64(ipu, w1_in));
    uint64_t img_addr = 0;
    if (z63_ipu_pa_range_valid(in_hdr, sizeof(img_addr))) {
        address_space_read(&address_space_memory, in_hdr,
                           MEMTXATTRS_UNSPECIFIED, &img_addr, sizeof(img_addr));
        if (img_addr > 0 && img_addr < 0x100000000ULL) {
            img_addr = z63_ipu_np2k_addr32_to_64(ipu, (uint32_t)img_addr);
        }
        img_addr = z63_ipu_norm_pa(img_addr);
    }

    uint8_t *chw = ipu->img_scratch;
    if (!z63_ipu_sample_chw(ipu, img_addr, chw)) {
        uint16_t zero16 = 0;
        address_space_write(&address_space_memory, out_hdr,
                            MEMTXATTRS_UNSPECIFIED, &zero16, sizeof(zero16));
        return;
    }

    Z63IpuModelCache np_local;
    Z63IpuModelCache *mc = NULL;
    memset(&np_local, 0, sizeof(np_local));
    if (z63_af_neupro_try_np2k_infer(cmd, chw, np_local.recs,
                                     &np_local.count, np_local.max_sc)) {
        np_local.res_id = res_id;
        np_local.valid = true;
        mc = &np_local;
    } else {
        mc = z63_ipu_eval_detector(ipu, res_id, chw);
    }
    uint8_t out_payload[0xe8];
    uint32_t count = 0;
    z63_ipu_pack_stage1_payload(res_id, false, mc, out_payload, &count);

    if (address_space_write(&address_space_memory, out_buf,
                            MEMTXATTRS_UNSPECIFIED, out_payload,
                            sizeof(out_payload)) != MEMTX_OK) {
        return;
    }
    uint16_t cnt16 = (uint16_t)count;
    address_space_write(&address_space_memory, out_hdr,
                        MEMTXATTRS_UNSPECIFIED, &cnt16, sizeof(cnt16));
    if (ipu->np2k_anm_jobs + ipu->np2k_veh_jobs <= 6) {
        error_report("Z63_IPU: np2k cmd=0x%x w1=0x%x w2=0x%x out_hdr=0x%" PRIx64
                     " out_buf=0x%" PRIx64 " res=%u cnt=%u top=(%u,%u,%u,%u sc=%u cls=%u)",
                     cmd, w1_in, w2_out, out_hdr, out_buf, res_id, count,
                     count ? mc->recs[0][0] : 0, count ? mc->recs[0][1] : 0,
                     count ? mc->recs[0][2] : 0, count ? mc->recs[0][3] : 0,
                     count ? mc->recs[0][4] : 0, count ? mc->recs[0][5] : 0);
    }
}

static void z63_ipu_handle_tx(Z63Ipu *ipu, const Z63IpuMsg *req)
{
    uint32_t cmd = req->w[0];
    uint64_t param_addr = ((uint64_t)(req->w[2] & 0x1f) << 32) | req->w[1];
    uint32_t param_len = req->w[3];

    if (cmd & 0x2000) {
        ipu->tx_acks++;
        return;
    }

    ipu->tx_cmds++;
    uint32_t code = cmd & 0x1fff;

    if (code == 5) {
        ipu->ready = true;
        error_report("Z63_IPU: cfg cmd=5 addr=0x%" PRIx64 " len=0x%x -> replying ready",
                     param_addr, param_len);
        z63_ipu_schedule_reply(ipu, req, 500000LL);
        return;
    }

    if (code >= 0x81) {
        ipu->infer_jobs++;

        if (code == 1010u || code == 1000u) {
            ipu->res1010_jobs++;
            z63_ipu_run_eye1010_job(ipu, param_addr);
            z63_ipu_schedule_reply(ipu, req, 500000LL);
            return;
        }

        uint32_t hdr[0x2c];
        memset(hdr, 0, sizeof(hdr));
        if (param_addr >= 0xa00000000ULL && param_addr < 0xb00000000ULL) {
            address_space_read(&address_space_memory, param_addr,
                               MEMTXATTRS_UNSPECIFIED, hdr, sizeof(hdr));
            uint64_t img_addr = ((uint64_t)hdr[3] << 32) | hdr[2];
            uint32_t img_w = hdr[4];
            uint32_t img_h = hdr[5];
            uint64_t out_buf = ((uint64_t)hdr[0x1f] << 32) | hdr[0x1e];
            uint32_t out_sz = hdr[0x20];

            if (code == 700u || code == 740u || code == 744u ||
                code == 750u || code == 754u) {
                switch (code) {
                case 700u: ipu->res700_jobs++; break;
                case 740u: ipu->res740_jobs++; break;
                case 744u: ipu->res744_jobs++; break;
                case 750u: ipu->res750_jobs++; break;
                case 754u: ipu->res754_jobs++; break;
                default: break;
                }
                z63_ipu_run_stage1_job(ipu, code, param_addr, img_addr,
                                       img_w, img_h, out_buf, out_sz);
            } else {
                uint32_t zero_cnt = 0;
                address_space_write(&address_space_memory, param_addr + 0x40,
                                    MEMTXATTRS_UNSPECIFIED, &zero_cnt, sizeof(zero_cnt));
            }
        }
        z63_ipu_schedule_reply(ipu, req, 500000LL);
        return;
    }

    z63_ipu_schedule_reply(ipu, req, 500000LL);
}

static uint64_t z63_ipu_read(void *opaque, hwaddr off, unsigned size)
{
    Z63Ipu *ipu = opaque;
    if (size != 4 || (off & 3)) {
        return 0;
    }
    switch (off) {
    case 0x00: {
        if (ipu->rx_count == 0) {
            return 0;
        }
        uint32_t val = ipu->rx_q[ipu->rx_head].w[ipu->rx_word_idx & 3];
        if (ipu->rx_word_idx < 3) {
            ipu->rx_word_idx++;
        }
        return val;
    }
    case 0x04: return 0;
    case 0x08: return ipu->fifo_ctrl;
    case 0x0c: {
        uint32_t rx_words = ipu->rx_count * 4;
        return rx_words > 0xfc ? 0xfc : rx_words;
    }
    case 0x10: return ipu->thresh;
    case 0x14: return ipu->irq_status;
    case 0x18: return 0;
    case 0x1c: return ipu->irq_mask;
    case 0x20: return ipu->timeout;
    case 0x80: return 0;
    case 0x84: return ipu->reset_ctl;
    case 0x88: return ipu->win0_hi;
    case 0x8c: return ipu->win0_lo;
    case 0x90: return ipu->win0_sz;
    case 0x94: return ipu->win1_hi;
    case 0x98: return ipu->win1_lo;
    case 0x9c: return ipu->win1_sz;
    default: return 0;
    }
}

static void z63_ipu_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    Z63Ipu *ipu = opaque;
    uint32_t v = (uint32_t)val;
    if (size != 4 || (off & 3)) {
        return;
    }
    switch (off) {
    case 0x04:
        ipu->tx_buf[ipu->tx_idx & 3] = v;
        if (ipu->tx_idx < 4) {
            ipu->tx_idx++;
        }
        break;
    case 0x08:
        if (v & 2) {
            Z63IpuMsg req;
            memcpy(req.w, ipu->tx_buf, sizeof(req.w));
            ipu->tx_idx = 0;
            z63_ipu_handle_tx(ipu, &req);
        }
        if (v & 4) {
            if (ipu->rx_count > 0) {
                ipu->rx_head = (ipu->rx_head + 1) % Z63_IPU_FIFO_DEPTH;
                ipu->rx_count--;
            }
            ipu->rx_word_idx = 0;
        }
        ipu->fifo_ctrl = v & ~6u;
        break;
    case 0x10: ipu->thresh = v; break;
    case 0x18:
        ipu->irq_status &= ~v;
        if (ipu->rx_count > 0) {
            ipu->irq_status |= 0x01;
        }
        z63_ipu_update_irq(ipu);
        break;
    case 0x1c:
        ipu->irq_mask = v;
        if (ipu->rx_count > 0) {
            ipu->irq_status |= 0x01;
        }
        z63_ipu_update_irq(ipu);
        break;
    case 0x20: ipu->timeout = v; break;
    case 0x84: {
        uint32_t prev = ipu->reset_ctl;
        ipu->reset_ctl = v;
        if (v & 1) {
            ipu->rx_head = ipu->rx_count = ipu->rx_word_idx = 0;
            ipu->pending_head = ipu->pending_count = 0;
            ipu->tx_idx = 0;
            ipu->booted = false;
            ipu->ready = false;
            ipu->irq_status = 0;
            z63_ipu_reset_caches(ipu);
            if (ipu->reply_timer) {
                timer_del(ipu->reply_timer);
            }
            z63_ipu_update_irq(ipu);
        } else if ((prev & 1) && !(v & 1)) {
            ipu->booted = true;
            Z63IpuMsg hello = { .w = { 0x00000001u, 0, 0, 0 } };
            error_report("Z63_IPU: reset released (win0=0x%x_%08x sz=0x%x, win1=0x%x_%08x sz=0x%x) -> scheduling boot hello",
                         ipu->win0_hi, ipu->win0_lo, ipu->win0_sz,
                         ipu->win1_hi, ipu->win1_lo, ipu->win1_sz);
            z63_ipu_schedule_reply(ipu, &hello, 5000000LL);
        }
        break;
    }
    case 0x88: ipu->win0_hi = v; break;
    case 0x8c: ipu->win0_lo = v; break;
    case 0x90: ipu->win0_sz = v; break;
    case 0x94: ipu->win1_hi = v; break;
    case 0x98: ipu->win1_lo = v; break;
    case 0x9c: ipu->win1_sz = v; break;
    default: break;
    }
}

static const MemoryRegionOps z63_ipu_ops = {
    .read = z63_ipu_read,
    .write = z63_ipu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void z63_ipu_init(Z63Ipu *ipu, Object *owner, MemoryRegion *sysmem,
                         DeviceState *gic)
{
    memset(ipu, 0, sizeof(*ipu));
    z63_ipu_reset_caches(ipu);
    ipu->irq = qdev_get_gpio_in(gic, Z63_GIC_SPI(Z63_IPU_SPI));
    ipu->reply_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, z63_ipu_reply_cb, ipu);
    memory_region_init_io(&ipu->mr, owner, &z63_ipu_ops, ipu,
                          "IPU-0x15D8", Z63_IPU_SIZE);
    memory_region_add_subregion_overlap(sysmem, Z63_IPU_BASE, &ipu->mr, 2);
    z63_ipu_singleton = ipu;
}

#endif /* HW_ARM_NIKON_Z63_IPU_H */
