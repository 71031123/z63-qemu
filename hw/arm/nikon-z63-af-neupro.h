/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Nikon Z 6III -- AF Fullchain + NeuPro-S / Bird Eye / VIP Face Re-ID bridge.
 *
 * Dynamically loads libz63_e7_neupro_face.so (exact ABI v1 from Track 2
 * z63_e7_neupro_face.h) via dlopen with graceful fallback when absent, wiring:
 *   - NP2K (0x1fc02000) cmd 0x1d (model init) & 0x1f/0x20 (QDATA_ANI / QDATA_VEH)
 *   - XM6_CV (0x1d802000) cmd 0x19/0x1a/0x1b (CV init / primary / stage-2)
 *   - IPU res 744 -> BIRDNP.BIN 96x64 bird eye refiner & branch verifier
 *   - IPU res 700 -> FACENP_V2 / FACEMDL_A1A + LAND5MDL VIP face Re-ID & 5-pt eye
 *   - QOM /machine properties: af-model-config, af-vip-face, af-status
 */
#ifndef HW_ARM_NIKON_Z63_AF_NEUPRO_H
#define HW_ARM_NIKON_Z63_AF_NEUPRO_H

#include "qemu/osdep.h"
#include "system/memory.h"
#include "system/address-spaces.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include <dlfcn.h>
#include <math.h>

#define Z63_AF_VIP_MAX      8
#define Z63_AF_EMB_DIM      64
#define Z63_AF_NEUPRO_W     384U
#define Z63_AF_NEUPRO_H     256U

/* Exact ABI structs matching Track 2 z63_e7_neupro_face.h (E7_NP_ABI_VERSION=1) */
typedef struct {
    float x;
    float y;
    float w;
    float h;
    float score;
    int32_t cls_id;
    int32_t subpart;
} Z63E7DetBox;

typedef struct {
    float eye_x;
    float eye_y;
    float eye_vis;
    float bird_score;
    int32_t is_bird;
    float latency_ms;
} Z63E7BirdEyeOut;

typedef struct {
    float emb[64];
    int32_t emb_dim;
    int32_t has_landmarks;
    float pts[5][2];
    float quality;
    float latency_ms;
} Z63E7FaceOut;

typedef struct {
    float pts[5][2];
    float latency_ms;
} Z63E7Land5Out;

typedef struct Z63AfVipEntry {
    bool used;
    char name[64];
    char backend[32];
    uint32_t dim;
    float emb[Z63_AF_EMB_DIM];
    float landmarks[10];
    char source_path[256];
} Z63AfVipEntry;

typedef struct Z63AfNeuproState {
    void *dl_handle;
    bool so_loaded;
    int abi_ver;
    char so_path[256];
    char model_root[256];
    char mode[16];          /* "opt" or "stock" */
    char np_anm_tier[16];   /* "opt" or "stock" */
    char np_veh_tier[16];   /* "opt" or "stock" */
    char face_backend[32];  /* "facenp_v2", "facenp", or "facemdl_a1a" */
    bool bird_eye_enabled;
    bool face_vip_enabled;
    float vip_threshold;

    /* Resolved Track 2 libz63_e7_neupro_face.so symbols */
    int (*fn_abi_ver)(void);
    int (*fn_init)(const char *models_dir);
    void (*fn_free)(void);
    int (*fn_run_auto_det)(int mode_ani_or_veh, int use_opt,
                           const uint8_t *rgb_hwc, int w, int h,
                           Z63E7DetBox *out, int max_out);
    int (*fn_run_bird_eye)(const uint8_t *crop_rgb96x64, Z63E7BirdEyeOut *out);
    int (*fn_run_face_reid_eye)(int v2, const uint8_t *crop_rgb96x64, Z63E7FaceOut *out);
    int (*fn_arm64_land5)(const uint8_t *crop_rgb48x48, Z63E7Land5Out *out);
    int (*fn_arm64_facemdl)(const uint8_t *crop_rgb64x64, float *emb_out, int *dim_out);
    float (*fn_cosine_sim)(const float *a, const float *b, int dim);

    /* Firmware NP2K 0x1d init telemetry */
    uint64_t np2k_init_count;
    uint64_t np2k_veh_va;
    uint64_t np2k_veh_len;
    uint64_t np2k_anm_va;
    uint64_t np2k_anm_len;
    uint64_t np2k_work_va;
    uint64_t np2k_neupro_anm_jobs;
    uint64_t np2k_neupro_veh_jobs;

    /* Firmware XM6_CV 0x19/0x1a/0x1b telemetry */
    uint64_t xm6_cv_init_jobs;
    uint64_t xm6_cv_primary_jobs;
    uint64_t xm6_cv_stage2_jobs;
    uint64_t xm6_cv_last_frame_pa;
    uint32_t xm6_cv_last_w;
    uint32_t xm6_cv_last_h;

    /* Bird Eye cascade telemetry (BIRDNP.BIN) */
    uint64_t bird_eye_jobs;
    bool bird_eye_valid;
    bool bird_is_bird;
    float bird_eye_x;
    float bird_eye_y;
    float bird_eye_conf;
    float bird_score;
    uint16_t bird_last_box[4];

    /* VIP Face Re-ID & 5-pt landmark state */
    Z63AfVipEntry vips[Z63_AF_VIP_MAX];
    uint32_t vip_count;
    uint64_t face_jobs;
    bool last_face_valid;
    bool last_vip_matched;
    char last_vip_name[64];
    float last_vip_sim;
    float last_face_conf;
    float last_face_bbox[4];
    float last_land5[10];
    char last_status_msg[128];

    /* BQL / LiveView frame-rate protection: content-hash cache + min-interval throttle */
    uint32_t throttle_ms;
    uint64_t cache_hits;
    uint64_t throttle_skips;
    bool np2k_cache_valid[2];
    uint64_t np2k_cache_hash[2];
    int64_t np2k_last_infer_ms[2];
    uint32_t np2k_cache_count[2];
    uint16_t np2k_cache_recs[2][16][6];
    uint16_t np2k_cache_max_sc[2][16];
    bool bird_cache_valid;
    uint64_t bird_cache_hash;
    int64_t bird_last_infer_ms;
    bool face_cache_valid;
    uint64_t face_cache_hash;
    int64_t face_last_infer_ms;
} Z63AfNeuproState;

static Z63AfNeuproState z63_af_neupro;

static void z63_af_neupro_init_defaults(Z63AfNeuproState *st)
{
    if (st->mode[0]) {
        return;
    }
    g_strlcpy(st->mode, "opt", sizeof(st->mode));
    g_strlcpy(st->np_anm_tier, "opt", sizeof(st->np_anm_tier));
    g_strlcpy(st->np_veh_tier, "opt", sizeof(st->np_veh_tier));
    g_strlcpy(st->face_backend, "facenp_v2", sizeof(st->face_backend));
    st->bird_eye_enabled = true;
    st->face_vip_enabled = true;
    st->vip_threshold = 0.85f;
    st->throttle_ms = 200u;
    g_strlcpy(st->last_status_msg, "standby", sizeof(st->last_status_msg));
}

static void z63_af_neupro_reset_infer_caches(Z63AfNeuproState *st)
{
    st->np2k_cache_valid[0] = false;
    st->np2k_cache_valid[1] = false;
    st->np2k_cache_hash[0] = 0;
    st->np2k_cache_hash[1] = 0;
    st->np2k_last_infer_ms[0] = 0;
    st->np2k_last_infer_ms[1] = 0;
    st->bird_cache_valid = false;
    st->bird_cache_hash = 0;
    st->bird_last_infer_ms = 0;
    st->face_cache_valid = false;
    st->face_cache_hash = 0;
    st->face_last_infer_ms = 0;
}

static void z63_af_neupro_invalidate_scene_state(Z63AfNeuproState *st)
{
    z63_af_neupro_reset_infer_caches(st);
    st->bird_eye_valid = false;
    st->last_face_valid = false;
}

static uint64_t z63_af_fast_chw_hash(const uint8_t *chw, size_t len, uint64_t salt)
{
    uint64_t h = 14695981039346656037ULL ^ salt;
    /* 16-byte stride FNV-1a over 384x256x3 CHW (~18.4K steps, <15us) */
    for (size_t i = 0; i + 8 <= len; i += 16) {
        uint64_t v = ldq_le_p(chw + i);
        h ^= v;
        h *= 1099511628211ULL;
    }
    return h;
}

static void z63_af_neupro_unload(Z63AfNeuproState *st)
{
    if (st->so_loaded && st->fn_free) {
        st->fn_free();
    }
    if (st->dl_handle) {
        dlclose(st->dl_handle);
        st->dl_handle = NULL;
    }
    st->so_loaded = false;
    st->abi_ver = 0;
    st->fn_abi_ver = NULL;
    st->fn_init = NULL;
    st->fn_free = NULL;
    st->fn_run_auto_det = NULL;
    st->fn_run_bird_eye = NULL;
    st->fn_run_face_reid_eye = NULL;
    st->fn_arm64_land5 = NULL;
    st->fn_arm64_facemdl = NULL;
    st->fn_cosine_sim = NULL;
    z63_af_neupro_invalidate_scene_state(st);
}

static bool z63_af_neupro_load_so(Z63AfNeuproState *st, const char *so_path,
                                  const char *model_root, Error **errp)
{
    (void)errp;
    z63_af_neupro_init_defaults(st);
    z63_af_neupro_unload(st);

    if (!so_path || !*so_path || !strcmp(so_path, "none") || !strcmp(so_path, "off")) {
        st->so_path[0] = '\0';
        g_strlcpy(st->last_status_msg, "unloaded", sizeof(st->last_status_msg));
        return true;
    }
    void *h = dlopen(so_path, RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        snprintf(st->last_status_msg, sizeof(st->last_status_msg),
                 "dlopen_fallback: %.96s", dlerror() ?: "unknown");
        error_report("Z63_AF_NEUPRO: graceful fallback (cannot load %s): %s",
                     so_path, st->last_status_msg);
        return true;
    }
    st->dl_handle = h;
    if (so_path != st->so_path) {
        g_strlcpy(st->so_path, so_path, sizeof(st->so_path));
    }
    if (model_root && *model_root && model_root != st->model_root) {
        g_strlcpy(st->model_root, model_root, sizeof(st->model_root));
    }

    st->fn_abi_ver = dlsym(h, "e7_np_abi_version");
    st->fn_init = dlsym(h, "e7_np_init");
    st->fn_free = dlsym(h, "e7_np_free");
    st->fn_run_auto_det = dlsym(h, "e7_np_run_auto_det");
    st->fn_run_bird_eye = dlsym(h, "e7_np_run_bird_eye");
    st->fn_run_face_reid_eye = dlsym(h, "e7_np_run_face_reid_eye");
    st->fn_arm64_land5 = dlsym(h, "e7_arm64_run_land5");
    st->fn_arm64_facemdl = dlsym(h, "e7_arm64_run_facemdl");
    st->fn_cosine_sim = dlsym(h, "e7_np_cosine_sim");

    st->abi_ver = st->fn_abi_ver ? st->fn_abi_ver() : 0;
    if (!st->fn_init || st->abi_ver != 1) {
        error_report("Z63_AF_NEUPRO: ABI mismatch (ver=%d, init=%p) for %s",
                     st->abi_ver, (void *)st->fn_init, st->so_path);
        z63_af_neupro_unload(st);
        g_strlcpy(st->last_status_msg, "abi_mismatch", sizeof(st->last_status_msg));
        return true;
    }
    int rc = st->fn_init(st->model_root[0] ? st->model_root : NULL);
    if (rc != 0) {
        error_report("Z63_AF_NEUPRO: e7_np_init('%s') failed rc=%d (graceful fallback)",
                     st->model_root, rc);
        z63_af_neupro_unload(st);
        snprintf(st->last_status_msg, sizeof(st->last_status_msg), "init_failed_%d", rc);
        return true;
    }
    st->so_loaded = true;
    g_strlcpy(st->last_status_msg, "loaded", sizeof(st->last_status_msg));
    error_report("Z63_AF_NEUPRO: loaded %s (abi=%d auto=%d bird=%d face=%d arm64=%d)",
                 st->so_path, st->abi_ver, !!st->fn_run_auto_det, !!st->fn_run_bird_eye,
                 !!st->fn_run_face_reid_eye, !!(st->fn_arm64_land5 && st->fn_arm64_facemdl));
    return true;
}

static float z63_af_cosine_sim(const Z63AfNeuproState *st,
                               const float *a, const float *b, uint32_t dim)
{
    if (st->fn_cosine_sim) {
        return st->fn_cosine_sim(a, b, (int)dim);
    }
    double dot = 0.0, na = 0.0, nb = 0.0;
    for (uint32_t i = 0; i < dim; i++) {
        dot += (double)a[i] * (double)b[i];
        na += (double)a[i] * (double)a[i];
        nb += (double)b[i] * (double)b[i];
    }
    if (na <= 1e-12 || nb <= 1e-12) {
        return 0.0f;
    }
    return (float)(dot / (sqrt(na) * sqrt(nb)));
}

/* Crop & resize CHW (3 x sw x sh) -> HWC (dw x dh x 3) */
static void z63_af_crop_chw_to_hwc(const uint8_t *chw, unsigned sw, unsigned sh,
                                   int32_t bx, int32_t by, int32_t bw, int32_t bh,
                                   uint8_t *dst_hwc, unsigned dw, unsigned dh)
{
    if (bw <= 0 || bh <= 0) {
        bx = 0; by = 0; bw = (int32_t)sw; bh = (int32_t)sh;
    }
    bx = CLAMP(bx, 0, (int32_t)sw - 1);
    by = CLAMP(by, 0, (int32_t)sh - 1);
    if (bx + bw > (int32_t)sw) { bw = (int32_t)sw - bx; }
    if (by + bh > (int32_t)sh) { bh = (int32_t)sh - by; }
    if (bw < 1) { bw = 1; }
    if (bh < 1) { bh = 1; }
    size_t plane = (size_t)sw * sh;
    for (unsigned y = 0; y < dh; y++) {
        unsigned sy = (unsigned)(by + (int32_t)((uint64_t)y * (unsigned)bh / dh));
        if (sy >= sh) { sy = sh - 1; }
        for (unsigned x = 0; x < dw; x++) {
            unsigned sx = (unsigned)(bx + (int32_t)((uint64_t)x * (unsigned)bw / dw));
            if (sx >= sw) { sx = sw - 1; }
            size_t si = (size_t)sy * sw + sx;
            uint8_t *d = dst_hwc + ((size_t)y * dw + x) * 3u;
            d[0] = chw[si];
            d[1] = chw[plane + si];
            d[2] = chw[2u * plane + si];
        }
    }
}

/* Resize HWC (sw x sh x 3) -> HWC (dw x dh x 3) */
static void z63_af_resize_hwc(const uint8_t *src, unsigned sw, unsigned sh,
                              uint8_t *dst, unsigned dw, unsigned dh)
{
    for (unsigned y = 0; y < dh; y++) {
        unsigned sy = (unsigned)((uint64_t)y * sh / dh);
        if (sy >= sh) { sy = sh - 1; }
        for (unsigned x = 0; x < dw; x++) {
            unsigned sx = (unsigned)((uint64_t)x * sw / dw);
            if (sx >= sw) { sx = sw - 1; }
            const uint8_t *s = src + ((size_t)sy * sw + sx) * 3u;
            uint8_t *d = dst + ((size_t)y * dw + x) * 3u;
            d[0] = s[0]; d[1] = s[1]; d[2] = s[2];
        }
    }
}

static bool z63_af_run_face_on_hwc96x64(Z63AfNeuproState *st,
                                        const uint8_t *rgb96x64,
                                        float out_emb[Z63_AF_EMB_DIM],
                                        uint32_t *out_dim,
                                        float out_land5[10],
                                        float *out_conf)
{
    if (!st->so_loaded || !rgb96x64) {
        return false;
    }
    if (!strcmp(st->face_backend, "facemdl_a1a") &&
        st->fn_arm64_land5 && st->fn_arm64_facemdl) {
        uint8_t rgb48[48 * 48 * 3];
        uint8_t rgb64[64 * 64 * 3];
        z63_af_resize_hwc(rgb96x64, 96, 64, rgb48, 48, 48);
        z63_af_resize_hwc(rgb96x64, 96, 64, rgb64, 64, 64);
        Z63E7Land5Out l5;
        memset(&l5, 0, sizeof(l5));
        int dim = 0;
        if (st->fn_arm64_land5(rgb48, &l5) != 0 ||
            st->fn_arm64_facemdl(rgb64, out_emb, &dim) != 0 ||
            dim <= 0 || dim > Z63_AF_EMB_DIM) {
            return false;
        }
        *out_dim = (uint32_t)dim;
        for (int i = 0; i < 5; i++) {
            out_land5[i * 2] = l5.pts[i][0];
            out_land5[i * 2 + 1] = l5.pts[i][1];
        }
        *out_conf = 1.0f;
        return true;
    }
    if (!st->fn_run_face_reid_eye) {
        return false;
    }
    int v2 = strcmp(st->face_backend, "facenp") ? 1 : 0;
    Z63E7FaceOut fo;
    memset(&fo, 0, sizeof(fo));
    if (st->fn_run_face_reid_eye(v2, rgb96x64, &fo) != 0 ||
        fo.emb_dim <= 0 || fo.emb_dim > Z63_AF_EMB_DIM) {
        return false;
    }
    *out_dim = (uint32_t)fo.emb_dim;
    memcpy(out_emb, fo.emb, (size_t)fo.emb_dim * sizeof(float));
    for (int i = 0; i < 5; i++) {
        out_land5[i * 2] = fo.pts[i][0];
        out_land5[i * 2 + 1] = fo.pts[i][1];
    }
    *out_conf = (fo.quality > 0.0f) ? fo.quality : 1.0f;
    return true;
}

static void z63_af_neupro_match_embedding(Z63AfNeuproState *st,
                                          const float *emb, uint32_t dim,
                                          const float *land5, const float *bbox4,
                                          float conf)
{
    st->face_jobs++;
    st->last_face_valid = (dim > 0 && conf > 0.0f);
    st->last_face_conf = conf;
    if (bbox4) {
        memcpy(st->last_face_bbox, bbox4, sizeof(st->last_face_bbox));
    }
    if (land5) {
        memcpy(st->last_land5, land5, sizeof(st->last_land5));
    }
    st->last_vip_matched = false;
    st->last_vip_sim = -1.0f;
    st->last_vip_name[0] = '\0';

    if (!st->last_face_valid || st->vip_count == 0) {
        return;
    }
    float best_sim = -2.0f;
    int best_idx = -1;
    for (uint32_t i = 0; i < Z63_AF_VIP_MAX; i++) {
        if (!st->vips[i].used || st->vips[i].dim != dim ||
            strcmp(st->vips[i].backend, st->face_backend) != 0) {
            continue;
        }
        float sim = z63_af_cosine_sim(st, emb, st->vips[i].emb, dim);
        if (sim > best_sim) {
            best_sim = sim;
            best_idx = (int)i;
        }
    }
    if (best_idx >= 0) {
        st->last_vip_sim = best_sim;
        if (best_sim >= st->vip_threshold) {
            st->last_vip_matched = true;
            g_strlcpy(st->last_vip_name, st->vips[best_idx].name, sizeof(st->last_vip_name));
        }
    }
}

static bool z63_af_pa_in_ram(uint64_t pa, uint64_t len)
{
    if (pa >= 0xc40000001ULL && pa < 0xf00000000ULL) {
        pa -= 0x400000000ULL;
    }
    if (len == 0 || pa > UINT64_MAX - len) {
        return false;
    }
    uint64_t end = pa + len;
    return (pa >= 0xa00000000ULL && end <= 0xa40000000ULL) ||
           (pa >= 0x800000000ULL && end <= 0x880000000ULL);
}

static uint64_t z63_af_dsp_addr32_to_64(uint32_t dsp_addr, uint32_t slot_lo, uint32_t slot_hi)
{
    for (uint32_t slot = slot_lo; slot <= slot_hi; slot++) {
        uint8_t ent[0x10];
        uint64_t ea = 0xa0281445cULL + (uint64_t)slot * 0x18ULL;
        if (address_space_read(&address_space_memory, ea,
                               MEMTXATTRS_UNSPECIFIED, ent, sizeof(ent)) != MEMTX_OK) {
            continue;
        }
        uint32_t base32 = ldl_le_p(ent + 0x00);
        uint64_t base64 = ldq_le_p(ent + 0x04);
        if (base64 >= 0xc40000001ULL && base64 < 0xf00000000ULL) {
            base64 -= 0x400000000ULL;
        }
        uint16_t sz_mb = lduw_le_p(ent + 0x0c);
        uint64_t span = (uint64_t)sz_mb << 20;
        if (sz_mb > 0 && dsp_addr >= base32 &&
            (uint64_t)(dsp_addr - base32) < span &&
            z63_af_pa_in_ram(base64, 0x10)) {
            return base64 + (uint64_t)(dsp_addr - base32);
        }
    }
    return 0;
}

/* Hook called from nikon-z63-dspipc.h on NP2K cmd 0x1d (init descriptor) */
static void z63_af_neupro_on_np2k_init(uint32_t desc_addr32)
{
    Z63AfNeuproState *st = &z63_af_neupro;
    z63_af_neupro_init_defaults(st);
    st->np2k_init_count++;
    uint64_t pa = z63_af_dsp_addr32_to_64(desc_addr32, 0x48u, 0x4du);
    if (z63_af_pa_in_ram(pa, 0x48u)) {
        uint64_t words[9] = {0};
        if (address_space_read(&address_space_memory, pa,
                               MEMTXATTRS_UNSPECIFIED, words, sizeof(words)) == MEMTX_OK) {
            st->np2k_veh_va = words[1];
            st->np2k_veh_len = words[2];
            st->np2k_anm_va = words[3];
            st->np2k_anm_len = words[4];
            st->np2k_work_va = words[7];
        }
    }
}

/* Hook called from nikon-z63-dspipc.h on XM6_CV (0x1d802000) cmd 0x19/0x1a/0x1b */
static void z63_af_neupro_on_xm6_cv_job(uint32_t cmd, uint32_t w1, uint32_t w2)
{
    Z63AfNeuproState *st = &z63_af_neupro;
    z63_af_neupro_init_defaults(st);
    (void)w2;
    if (cmd == 0x19u) {
        st->xm6_cv_init_jobs++;
    } else if (cmd == 0x1au) {
        st->xm6_cv_primary_jobs++;
        uint64_t pa = z63_af_dsp_addr32_to_64(w1, 0x38u, 0x3fu);
        if (z63_af_pa_in_ram(pa, 0x20u)) {
            uint32_t desc[8] = {0};
            if (address_space_read(&address_space_memory, pa,
                                   MEMTXATTRS_UNSPECIFIED, desc, sizeof(desc)) == MEMTX_OK) {
                st->xm6_cv_last_frame_pa = ((uint64_t)desc[1] << 32) | desc[0];
                st->xm6_cv_last_w = desc[2];
                st->xm6_cv_last_h = desc[3];
            }
        }
    } else if (cmd == 0x1bu) {
        st->xm6_cv_stage2_jobs++;
    }
}

/* Real NeuPro-S override for NP2K 0x1f (QDATA_ANI) / 0x20 (QDATA_VEH) */
static bool z63_af_neupro_try_np2k_infer(uint32_t cmd, const uint8_t *chw,
                                         uint16_t out_recs[16][6],
                                         uint32_t *out_count,
                                         uint16_t out_max_sc[16])
{
    Z63AfNeuproState *st = &z63_af_neupro;
    if (!st->so_loaded || !st->fn_run_auto_det || !chw) {
        return false;
    }
    int mode_av = (cmd == 0x20u) ? 1 : 0;
    const char *tier = (mode_av == 0) ? st->np_anm_tier : st->np_veh_tier;
    int use_opt = (!strcmp(tier, "stock") || !strcmp(st->mode, "stock")) ? 0 : 1;

    uint64_t salt = ((uint64_t)mode_av << 1) | (uint64_t)use_opt;
    uint64_t fhash = z63_af_fast_chw_hash(chw, Z63_AF_NEUPRO_W * Z63_AF_NEUPRO_H * 3u, salt);
    int64_t now_ms = g_get_monotonic_time() / 1000;
    if (st->np2k_cache_valid[mode_av] && st->np2k_cache_hash[mode_av] == fhash) {
        memcpy(out_recs, st->np2k_cache_recs[mode_av], sizeof(st->np2k_cache_recs[mode_av]));
        memcpy(out_max_sc, st->np2k_cache_max_sc[mode_av], sizeof(st->np2k_cache_max_sc[mode_av]));
        *out_count = st->np2k_cache_count[mode_av];
        st->cache_hits++;
        return true;
    }
    if (st->throttle_ms > 0 && st->np2k_cache_valid[mode_av] &&
        (now_ms - st->np2k_last_infer_ms[mode_av]) < (int64_t)st->throttle_ms) {
        memcpy(out_recs, st->np2k_cache_recs[mode_av], sizeof(st->np2k_cache_recs[mode_av]));
        memcpy(out_max_sc, st->np2k_cache_max_sc[mode_av], sizeof(st->np2k_cache_max_sc[mode_av]));
        *out_count = st->np2k_cache_count[mode_av];
        st->throttle_skips++;
        return true;
    }

    g_autofree uint8_t *hwc = g_malloc(Z63_AF_NEUPRO_W * Z63_AF_NEUPRO_H * 3u);
    z63_af_crop_chw_to_hwc(chw, Z63_AF_NEUPRO_W, Z63_AF_NEUPRO_H,
                           0, 0, Z63_AF_NEUPRO_W, Z63_AF_NEUPRO_H,
                           hwc, Z63_AF_NEUPRO_W, Z63_AF_NEUPRO_H);

    Z63E7DetBox boxes[16];
    memset(boxes, 0, sizeof(boxes));
    int n = st->fn_run_auto_det(mode_av, use_opt, hwc,
                                (int)Z63_AF_NEUPRO_W, (int)Z63_AF_NEUPRO_H,
                                boxes, 16);
    if (n < 0) {
        return false;
    }
    if (n > 16) {
        n = 16;
    }
    memset(out_max_sc, 0, 16 * sizeof(uint16_t));
    for (int i = 0; i < n; i++) {
        uint16_t x = (uint16_t)CLAMP((int)(boxes[i].x * 1000.0f), 0, 1000);
        uint16_t y = (uint16_t)CLAMP((int)(boxes[i].y * 1000.0f), 0, 1000);
        uint16_t w = (uint16_t)CLAMP((int)(boxes[i].w * 1000.0f), 1, 1000);
        uint16_t h = (uint16_t)CLAMP((int)(boxes[i].h * 1000.0f), 1, 1000);
        uint16_t sc = (uint16_t)CLAMP((int)(boxes[i].score * 1000.0f), 0, 1000);
        uint16_t cls = (uint16_t)CLAMP(boxes[i].cls_id, 0, 15);
        out_recs[i][0] = x;
        out_recs[i][1] = y;
        out_recs[i][2] = w;
        out_recs[i][3] = h;
        out_recs[i][4] = sc;
        out_recs[i][5] = cls;
        if (cls < 16u && sc > out_max_sc[cls]) {
            out_max_sc[cls] = sc;
        }
    }
    *out_count = (uint32_t)n;
    memcpy(st->np2k_cache_recs[mode_av], out_recs, sizeof(st->np2k_cache_recs[mode_av]));
    memcpy(st->np2k_cache_max_sc[mode_av], out_max_sc, sizeof(st->np2k_cache_max_sc[mode_av]));
    st->np2k_cache_count[mode_av] = (uint32_t)n;
    st->np2k_cache_hash[mode_av] = fhash;
    st->np2k_cache_valid[mode_av] = true;
    st->np2k_last_infer_ms[mode_av] = now_ms;
    if (cmd == 0x1fu) {
        st->np2k_neupro_anm_jobs++;
    } else if (cmd == 0x20u) {
        st->np2k_neupro_veh_jobs++;
    }
    return true;
}

/* Cascade BIRDNP.BIN 96x64 bird-eye refinement on IPU res 744 bird detections */
static void z63_af_neupro_on_bird_det(const uint8_t *chw, const uint16_t box[6])
{
    Z63AfNeuproState *st = &z63_af_neupro;
    if (!st->bird_eye_enabled || !st->so_loaded || !st->fn_run_bird_eye || !chw || !box) {
        return;
    }
    uint64_t b_salt = ((uint64_t)box[0] << 48) | ((uint64_t)box[1] << 32) |
                      ((uint64_t)box[2] << 16) | (uint64_t)box[3];
    uint64_t bhash = z63_af_fast_chw_hash(chw, Z63_AF_NEUPRO_W * Z63_AF_NEUPRO_H * 3u, b_salt);
    int64_t now_ms = g_get_monotonic_time() / 1000;
    if (st->bird_cache_valid && st->bird_cache_hash == bhash) {
        st->cache_hits++;
        return;
    }
    if (st->throttle_ms > 0 && st->bird_cache_valid &&
        (now_ms - st->bird_last_infer_ms) < (int64_t)st->throttle_ms) {
        st->throttle_skips++;
        return;
    }
    st->bird_eye_jobs++;
    memcpy(st->bird_last_box, box, 4 * sizeof(uint16_t));
    int32_t bx = (int32_t)box[0] * (int32_t)Z63_AF_NEUPRO_W / 1000;
    int32_t by = (int32_t)box[1] * (int32_t)Z63_AF_NEUPRO_H / 1000;
    int32_t bw = (int32_t)box[2] * (int32_t)Z63_AF_NEUPRO_W / 1000;
    int32_t bh = (int32_t)box[3] * (int32_t)Z63_AF_NEUPRO_H / 1000;
    uint8_t crop96x64[96 * 64 * 3];
    z63_af_crop_chw_to_hwc(chw, Z63_AF_NEUPRO_W, Z63_AF_NEUPRO_H,
                           bx, by, bw, bh, crop96x64, 96, 64);
    Z63E7BirdEyeOut bo;
    memset(&bo, 0, sizeof(bo));
    if (st->fn_run_bird_eye(crop96x64, &bo) == 0) {
        st->bird_eye_valid = true;
        st->bird_is_bird = (bo.is_bird != 0);
        st->bird_eye_x = bo.eye_x;
        st->bird_eye_y = bo.eye_y;
        st->bird_eye_conf = bo.eye_vis;
        st->bird_score = bo.bird_score;
        st->bird_cache_valid = true;
        st->bird_cache_hash = bhash;
        st->bird_last_infer_ms = now_ms;
    } else {
        st->bird_eye_valid = false;
        st->bird_is_bird = false;
        st->bird_eye_conf = 0.0f;
        st->bird_score = 0.0f;
    }
}

/* Cascade VIP Face Re-ID + 5-point landmarks on IPU res 700 human detections */
static void z63_af_neupro_on_face_det(const uint8_t *chw, const uint16_t box[6])
{
    Z63AfNeuproState *st = &z63_af_neupro;
    if (!st->face_vip_enabled || !st->so_loaded || !chw || !box) {
        return;
    }
    int32_t bx = (int32_t)box[0] * (int32_t)Z63_AF_NEUPRO_W / 1000;
    int32_t by = (int32_t)box[1] * (int32_t)Z63_AF_NEUPRO_H / 1000;
    int32_t bw = (int32_t)box[2] * (int32_t)Z63_AF_NEUPRO_W / 1000;
    int32_t bh = (int32_t)box[3] * (int32_t)Z63_AF_NEUPRO_H / 1000;
    if (bw < 4 || bh < 4) {
        return;
    }
    uint64_t f_salt = (((uint64_t)box[0] << 48) | ((uint64_t)box[1] << 32) |
                       ((uint64_t)box[2] << 16) | (uint64_t)box[3]) ^
                      ((uint64_t)st->vip_count << 8);
    uint64_t fhash = z63_af_fast_chw_hash(chw, Z63_AF_NEUPRO_W * Z63_AF_NEUPRO_H * 3u, f_salt);
    int64_t now_ms = g_get_monotonic_time() / 1000;
    if (st->face_cache_valid && st->face_cache_hash == fhash) {
        st->cache_hits++;
        return;
    }
    if (st->throttle_ms > 0 && st->face_cache_valid &&
        (now_ms - st->face_last_infer_ms) < (int64_t)st->throttle_ms) {
        st->throttle_skips++;
        return;
    }
    uint8_t crop96x64[96 * 64 * 3];
    z63_af_crop_chw_to_hwc(chw, Z63_AF_NEUPRO_W, Z63_AF_NEUPRO_H,
                           bx, by, bw, bh, crop96x64, 96, 64);
    float emb[Z63_AF_EMB_DIM] = {0};
    float land5[10] = {0};
    float bbox4[4] = {
        (float)box[0] / 1000.0f,
        (float)box[1] / 1000.0f,
        (float)box[2] / 1000.0f,
        (float)box[3] / 1000.0f,
    };
    uint32_t dim = 0;
    float conf = 0.0f;
    if (z63_af_run_face_on_hwc96x64(st, crop96x64, emb, &dim, land5, &conf)) {
        z63_af_neupro_match_embedding(st, emb, dim, land5, bbox4, conf);
        st->face_cache_valid = true;
        st->face_cache_hash = fhash;
        st->face_last_infer_ms = now_ms;
    }
}

static bool z63_af_extract_field(const char *spec, const char *key,
                                 char *out, size_t out_sz)
{
    if (!spec || !key || !out || out_sz < 2) {
        return false;
    }
    g_autofree char *jpat = g_strdup_printf("\"%s\"", key);
    const char *p = strstr(spec, jpat);
    if (p) {
        p += strlen(jpat);
        while (*p == ' ' || *p == '\t' || *p == ':') { p++; }
        if (*p == '"') {
            p++;
            size_t n = 0;
            while (*p && *p != '"' && n + 1 < out_sz) {
                if (*p == '\\' && p[1]) { p++; }
                out[n++] = *p++;
            }
            out[n] = '\0';
            return true;
        } else {
            size_t n = 0;
            while (*p && *p != ',' && *p != '}' && *p != ' ' && n + 1 < out_sz) {
                out[n++] = *p++;
            }
            out[n] = '\0';
            return n > 0;
        }
    }
    g_autofree char *kpat = g_strdup_printf("%s=", key);
    p = strstr(spec, kpat);
    if (p && (p == spec || p[-1] == ',' || p[-1] == ';' || p[-1] == ' ')) {
        p += strlen(kpat);
        size_t n = 0;
        while (*p && *p != ',' && *p != ';' && n + 1 < out_sz) {
            out[n++] = *p++;
        }
        out[n] = '\0';
        return n > 0;
    }
    return false;
}

static bool z63_af_neupro_set_config(Z63AfNeuproState *st, const char *spec, Error **errp)
{
    z63_af_neupro_init_defaults(st);
    if (!spec || !*spec) {
        return true;
    }
    char val[256];
    if (z63_af_extract_field(spec, "mode", val, sizeof(val))) {
        g_strlcpy(st->mode, val, sizeof(st->mode));
    }
    if (z63_af_extract_field(spec, "np_anm", val, sizeof(val))) {
        g_strlcpy(st->np_anm_tier, val, sizeof(st->np_anm_tier));
    }
    if (z63_af_extract_field(spec, "np_veh", val, sizeof(val))) {
        g_strlcpy(st->np_veh_tier, val, sizeof(st->np_veh_tier));
    }
    if (z63_af_extract_field(spec, "face_model", val, sizeof(val))) {
        if (strcmp(st->face_backend, val) != 0) {
            g_strlcpy(st->face_backend, val, sizeof(st->face_backend));
            st->last_vip_matched = false;
            st->last_vip_sim = -1.0f;
            st->last_vip_name[0] = '\0';
        }
    }
    if (z63_af_extract_field(spec, "bird_eye", val, sizeof(val))) {
        st->bird_eye_enabled = (!strcmp(val, "1") || !strcmp(val, "true") || !strcmp(val, "on"));
    }
    if (z63_af_extract_field(spec, "face_vip", val, sizeof(val))) {
        st->face_vip_enabled = (!strcmp(val, "1") || !strcmp(val, "true") || !strcmp(val, "on"));
    }
    if (z63_af_extract_field(spec, "vip_threshold", val, sizeof(val))) {
        float t = strtof(val, NULL);
        if (t > 0.0f && t <= 1.0f) {
            st->vip_threshold = t;
        }
    }
    if (z63_af_extract_field(spec, "throttle_ms", val, sizeof(val))) {
        long ms = strtol(val, NULL, 10);
        if (ms >= 0 && ms <= 5000) {
            st->throttle_ms = (uint32_t)ms;
        }
    }
    z63_af_neupro_reset_infer_caches(st);
    char mroot[256] = {0};
    if (z63_af_extract_field(spec, "model_dir", mroot, sizeof(mroot))) {
        g_strlcpy(st->model_root, mroot, sizeof(st->model_root));
    }
    if (z63_af_extract_field(spec, "neupro_so", val, sizeof(val))) {
        return z63_af_neupro_load_so(st, val, st->model_root, errp);
    }
    return true;
}

static char *z63_af_neupro_get_config_json(const Z63AfNeuproState *st)
{
    g_autofree char *so_esc = g_strescape(st->so_path, NULL);
    g_autofree char *mr_esc = g_strescape(st->model_root, NULL);
    g_autofree char *msg_esc = g_strescape(st->last_status_msg, NULL);
    return g_strdup_printf(
        "{\"so_loaded\":%s,\"abi_version\":%d,\"neupro_so\":\"%s\",\"model_dir\":\"%s\","
        "\"mode\":\"%s\",\"np_anm\":\"%s\",\"np_veh\":\"%s\","
        "\"face_model\":\"%s\",\"bird_eye\":%s,\"face_vip\":%s,"
        "\"vip_threshold\":%.3f,\"throttle_ms\":%u,"
        "\"cache_hits\":%" PRIu64 ",\"throttle_skips\":%" PRIu64 ",\"status\":\"%s\"}",
        st->so_loaded ? "true" : "false", st->abi_ver, so_esc, mr_esc,
        st->mode[0] ? st->mode : "opt",
        st->np_anm_tier[0] ? st->np_anm_tier : "opt",
        st->np_veh_tier[0] ? st->np_veh_tier : "opt",
        st->face_backend[0] ? st->face_backend : "facenp_v2",
        st->bird_eye_enabled ? "true" : "false",
        st->face_vip_enabled ? "true" : "false",
        (double)st->vip_threshold, st->throttle_ms,
        st->cache_hits, st->throttle_skips, msg_esc);
}

static bool z63_af_neupro_vip_cmd(Z63AfNeuproState *st, const char *spec,
                                  Object *z9lab_obj, Error **errp)
{
    z63_af_neupro_init_defaults(st);
    char action[32] = {0};
    char name[64] = "VIP-1";
    char img_path[256] = {0};
    if (!z63_af_extract_field(spec, "action", action, sizeof(action))) {
        error_setg(errp, "af-vip-face: missing action (enroll|enroll_current|match|match_current|bird_eye|clear)");
        return false;
    }
    z63_af_extract_field(spec, "name", name, sizeof(name));
    z63_af_extract_field(spec, "image", img_path, sizeof(img_path));

    if (!strcmp(action, "clear")) {
        memset(st->vips, 0, sizeof(st->vips));
        st->vip_count = 0;
        st->last_vip_matched = false;
        st->last_vip_sim = -1.0f;
        st->last_vip_name[0] = '\0';
        z63_af_neupro_invalidate_scene_state(st);
        g_strlcpy(st->last_status_msg, "vips_cleared", sizeof(st->last_status_msg));
        return true;
    }

    if (!st->so_loaded) {
        error_setg(errp, "af-vip-face: libz63_e7_neupro_face.so not loaded (graceful fallback active)");
        return false;
    }

    uint8_t crop96x64[96 * 64 * 3];
    if (img_path[0]) {
        if (!z63_z9lab_load_image_rgb_hwc(img_path, crop96x64, 96, 64)) {
            error_setg(errp, "af-vip-face: failed to load image '%s'", img_path);
            return false;
        }
    } else if (z9lab_obj) {
        g_autofree uint8_t *chw = g_malloc(Z63_AF_NEUPRO_W * Z63_AF_NEUPRO_H * 3u);
        if (!z63_z9lab_sample_rgb_chw(z9lab_obj, chw, Z63_AF_NEUPRO_W, Z63_AF_NEUPRO_H)) {
            error_setg(errp, "af-vip-face: failed to sample current sensor frame");
            return false;
        }
        z63_af_crop_chw_to_hwc(chw, Z63_AF_NEUPRO_W, Z63_AF_NEUPRO_H,
                               0, 0, Z63_AF_NEUPRO_W, Z63_AF_NEUPRO_H,
                               crop96x64, 96, 64);
    } else {
        error_setg(errp, "af-vip-face: no image path and no sensor feed");
        return false;
    }

    /* Direct BIRDNP.BIN bird-eye & branch-rejection check */
    if (!strcmp(action, "bird_eye")) {
        if (!st->fn_run_bird_eye) {
            error_setg(errp, "af-vip-face: .so missing e7_np_run_bird_eye");
            return false;
        }
        Z63E7BirdEyeOut bo;
        memset(&bo, 0, sizeof(bo));
        if (st->fn_run_bird_eye(crop96x64, &bo) != 0) {
            error_setg(errp, "af-vip-face: e7_np_run_bird_eye failed");
            return false;
        }
        st->bird_eye_jobs++;
        st->bird_eye_valid = true;
        st->bird_is_bird = (bo.is_bird != 0);
        st->bird_eye_x = bo.eye_x;
        st->bird_eye_y = bo.eye_y;
        st->bird_eye_conf = bo.eye_vis;
        st->bird_score = bo.bird_score;
        z63_af_neupro_reset_infer_caches(st);
        snprintf(st->last_status_msg, sizeof(st->last_status_msg),
                 "bird_eye:is_bird=%d(score=%.3f,vis=%.3f)",
                 (int)st->bird_is_bird, (double)bo.bird_score, (double)bo.eye_vis);
        return true;
    }

    float emb[Z63_AF_EMB_DIM] = {0};
    float land5[10] = {0};
    float bbox4[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    uint32_t dim = 0;
    float conf = 0.0f;
    if (!z63_af_run_face_on_hwc96x64(st, crop96x64, emb, &dim, land5, &conf)) {
        error_setg(errp, "af-vip-face: face inference failed");
        return false;
    }

    if (!strcmp(action, "enroll") || !strcmp(action, "enroll_current")) {
        int slot = -1;
        for (int i = 0; i < Z63_AF_VIP_MAX; i++) {
            if (st->vips[i].used && !strcmp(st->vips[i].name, name) &&
                !strcmp(st->vips[i].backend, st->face_backend)) {
                slot = i;
                break;
            }
            if (!st->vips[i].used && slot < 0) {
                slot = i;
            }
        }
        if (slot < 0) {
            slot = 0;
        }
        if (!st->vips[slot].used) {
            st->vip_count++;
        }
        st->vips[slot].used = true;
        g_strlcpy(st->vips[slot].name, name, sizeof(st->vips[slot].name));
        g_strlcpy(st->vips[slot].backend, st->face_backend, sizeof(st->vips[slot].backend));
        st->vips[slot].dim = dim;
        memcpy(st->vips[slot].emb, emb, dim * sizeof(float));
        memcpy(st->vips[slot].landmarks, land5, sizeof(land5));
        g_strlcpy(st->vips[slot].source_path, img_path, sizeof(st->vips[slot].source_path));
        st->last_face_valid = true;
        st->last_face_conf = conf;
        memcpy(st->last_face_bbox, bbox4, sizeof(bbox4));
        memcpy(st->last_land5, land5, sizeof(land5));
        z63_af_neupro_reset_infer_caches(st);
        snprintf(st->last_status_msg, sizeof(st->last_status_msg),
                 "enrolled:%s(dim=%u)", name, dim);
        return true;
    }

    if (!strcmp(action, "match") || !strcmp(action, "match_current")) {
        z63_af_neupro_match_embedding(st, emb, dim, land5, bbox4, conf);
        z63_af_neupro_reset_infer_caches(st);
        snprintf(st->last_status_msg, sizeof(st->last_status_msg),
                 "match:%s(sim=%.3f)", st->last_vip_matched ? st->last_vip_name : "none",
                 (double)st->last_vip_sim);
        return true;
    }

    error_setg(errp, "af-vip-face: unknown action '%s'", action);
    return false;
}

static char *z63_af_neupro_vip_json(const Z63AfNeuproState *st)
{
    GString *g = g_string_new("{");
    g_string_append_printf(g, "\"vip_count\":%u,\"threshold\":%.3f,\"vips\":[",
                           st->vip_count, (double)st->vip_threshold);
    bool first = true;
    for (uint32_t i = 0; i < Z63_AF_VIP_MAX; i++) {
        if (!st->vips[i].used) {
            continue;
        }
        g_autofree char *nm = g_strescape(st->vips[i].name, NULL);
        g_autofree char *bk = g_strescape(st->vips[i].backend, NULL);
        g_string_append_printf(g, "%s{\"name\":\"%s\",\"backend\":\"%s\",\"dim\":%u}",
                               first ? "" : ",", nm, bk, st->vips[i].dim);
        first = false;
    }
    g_autofree char *match_nm = g_strescape(st->last_vip_name, NULL);
    g_autofree char *msg_esc = g_strescape(st->last_status_msg, NULL);
    g_string_append_printf(
        g, "],\"last_match\":{\"valid\":%s,\"matched\":%s,\"name\":\"%s\","
        "\"cosine_sim\":%.4f,\"face_conf\":%.4f,"
        "\"bbox\":[%.2f,%.2f,%.2f,%.2f],"
        "\"landmarks_5pt\":[[%.4f,%.4f],[%.4f,%.4f],[%.4f,%.4f],[%.4f,%.4f],[%.4f,%.4f]]},"
        "\"status\":\"%s\"}",
        st->last_face_valid ? "true" : "false",
        st->last_vip_matched ? "true" : "false",
        match_nm,
        (double)st->last_vip_sim,
        (double)st->last_face_conf,
        (double)st->last_face_bbox[0], (double)st->last_face_bbox[1],
        (double)st->last_face_bbox[2], (double)st->last_face_bbox[3],
        (double)st->last_land5[0], (double)st->last_land5[1],
        (double)st->last_land5[2], (double)st->last_land5[3],
        (double)st->last_land5[4], (double)st->last_land5[5],
        (double)st->last_land5[6], (double)st->last_land5[7],
        (double)st->last_land5[8], (double)st->last_land5[9],
        msg_esc);
    return g_string_free(g, FALSE);
}

#endif /* HW_ARM_NIKON_Z63_AF_NEUPRO_H */
