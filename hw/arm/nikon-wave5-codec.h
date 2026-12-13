/* SPDX-License-Identifier: GPL-2.0-or-later
 * Authored functional HEVC/AVC backend. Uses installed public x265/x264 APIs
 * and optional runtime-probed (dlopen) NVIDIA NVENC/NVDEC via libavcodec;
 * no Nikon firmware, microcode or compression implementation is included.
 * Input planes are immutable actual DMA snapshots, never preview upshifts.
 */
#include <dlfcn.h>
#include <stdlib.h>
#include <x265.h>
#include <x264.h>
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>

typedef enum WlWave5GpuMode {
    WL_WAVE5_GPU_AUTO = 0,
    WL_WAVE5_GPU_ON   = 1,
    WL_WAVE5_GPU_OFF  = 2,
} WlWave5GpuMode;

static const char *wl_wave5_gpu_mode_name(unsigned mode)
{
    switch (mode) {
    case WL_WAVE5_GPU_ON:  return "on";
    case WL_WAVE5_GPU_OFF: return "off";
    default:               return "auto";
    }
}

static unsigned wl_wave5_resolve_gpu_mode(unsigned requested, bool explicit_set)
{
    if (explicit_set) {
        return requested <= WL_WAVE5_GPU_OFF ? requested : WL_WAVE5_GPU_AUTO;
    }
    const char *env = getenv("Z63_WAVE5_GPU");
    if (env && *env) {
        if (!strcmp(env, "on") || !strcmp(env, "1") || !strcmp(env, "true")) {
            return WL_WAVE5_GPU_ON;
        }
        if (!strcmp(env, "off") || !strcmp(env, "0") || !strcmp(env, "false")) {
            return WL_WAVE5_GPU_OFF;
        }
        if (!strcmp(env, "auto")) {
            return WL_WAVE5_GPU_AUTO;
        }
    }
    return requested <= WL_WAVE5_GPU_OFF ? requested : WL_WAVE5_GPU_AUTO;
}

static bool wl_wave5_gpu_forced_disabled(void)
{
    const char *env = getenv("Z63_WAVE5_FORCE_NO_GPU");
    return env && (!strcmp(env, "1") || !strcmp(env, "true") || !strcmp(env, "on"));
}

static void *wl_wave5_dlopen_lib(const char *env_var, const char *soname)
{
    const char *override = getenv(env_var);
    if (override && *override) {
        return dlopen(override, RTLD_LAZY | RTLD_GLOBAL);
    }
    void *h = dlopen(soname, RTLD_LAZY | RTLD_GLOBAL);
    if (!h) {
        char alt_path[256];
        snprintf(alt_path, sizeof(alt_path), "/usr/lib/wsl/lib/%s", soname);
        h = dlopen(alt_path, RTLD_LAZY | RTLD_GLOBAL);
    }
    if (!h) {
        char alt_path[256];
        snprintf(alt_path, sizeof(alt_path), "/usr/lib/x86_64-linux-gnu/%s", soname);
        h = dlopen(alt_path, RTLD_LAZY | RTLD_GLOBAL);
    }
    return h;
}

/* Pure dynamic dlopen probe for NVIDIA CUDA Driver API (zero compile-time CUDA deps). */
static bool wl_wave5_probe_cuda_dlopen(void)
{
    typedef int (*cu_init_fn)(unsigned int);
    typedef int (*cu_dev_count_fn)(int *);
    static int cached_state = -1;
    if (wl_wave5_gpu_forced_disabled()) {
        return false;
    }
    const char *override = getenv("Z63_WAVE5_CUDA_LIB");
    if ((!override || !*override) && cached_state >= 0) {
        return cached_state == 1;
    }
    void *h = wl_wave5_dlopen_lib("Z63_WAVE5_CUDA_LIB", "libcuda.so.1");
    if (!h) {
        if (!override || !*override) { cached_state = 0; }
        return false;
    }
    cu_init_fn fn_init = (cu_init_fn)dlsym(h, "cuInit");
    cu_dev_count_fn fn_cnt = (cu_dev_count_fn)dlsym(h, "cuDeviceGetCount");
    int count = 0;
    bool ok = fn_init && fn_cnt && fn_init(0) == 0 && fn_cnt(&count) == 0 && count > 0;
    if (!ok) {
        dlclose(h);
    }
    if (!override || !*override) {
        cached_state = ok ? 1 : 0;
    }
    return ok;
}

/* Pure dynamic dlopen probe for NVIDIA NVENC runtime (libnvidia-encode.so.1). */
static bool wl_wave5_probe_nvenc_dlopen(uint32_t *out_ver)
{
    typedef int (*nvenc_max_ver_fn)(uint32_t *);
    static int cached_state = -1;
    static uint32_t cached_ver = 0;
    if (!wl_wave5_probe_cuda_dlopen()) {
        return false;
    }
    const char *override = getenv("Z63_WAVE5_NVENC_LIB");
    if ((!override || !*override) && cached_state >= 0) {
        if (cached_state == 1 && out_ver) { *out_ver = cached_ver; }
        return cached_state == 1;
    }
    void *h = wl_wave5_dlopen_lib("Z63_WAVE5_NVENC_LIB", "libnvidia-encode.so.1");
    if (!h) {
        if (!override || !*override) { cached_state = 0; }
        return false;
    }
    nvenc_max_ver_fn fn_ver = (nvenc_max_ver_fn)dlsym(h, "NvEncodeAPIGetMaxSupportedVersion");
    void *fn_create = dlsym(h, "NvEncodeAPICreateInstance");
    uint32_t ver = 0;
    bool ok = fn_ver && fn_create && fn_ver(&ver) == 0 && (ver >> 4) >= 11;
    if (ok && out_ver) {
        *out_ver = ver;
    }
    if (!ok) {
        dlclose(h);
    }
    if (!override || !*override) {
        cached_state = ok ? 1 : 0;
        cached_ver = ok ? ver : 0;
    }
    return ok;
}

/* Pure dynamic dlopen probe for NVIDIA NVDEC runtime (libnvcuvid.so.1). */
static bool wl_wave5_probe_nvdec_dlopen(void)
{
    if (!wl_wave5_probe_cuda_dlopen()) {
        return false;
    }
    void *h = wl_wave5_dlopen_lib("Z63_WAVE5_NVDEC_LIB", "libnvcuvid.so.1");
    if (!h) {
        return false;
    }
    void *fn_create = dlsym(h, "cuvidCreateDecoder");
    void *fn_decode = dlsym(h, "cuvidDecodePicture");
    void *fn_caps   = dlsym(h, "cuvidGetDecoderCaps");
    bool ok = fn_create != NULL && fn_decode != NULL && fn_caps != NULL;
    if (!ok) {
        dlclose(h);
    }
    return ok;
}

typedef struct WlHevcCodec {
    const x265_api *api;
    x265_param *param;
    x265_encoder *encoder;
    x264_param_t *avc_param;
    x264_t *avc_encoder;
    AVCodecContext *nv_ctx;
    AVFrame *nv_frame;
    AVPacket *nv_pkt;
    bool use_nvenc;
    const char *backend_name;
    unsigned codec_mode; /* Explicit Wave5 convention: 1 HEVC, 3 AVC. */
    unsigned width, height, depth;
    unsigned crop[4];
    unsigned threads;
    unsigned keyframe_period;
    unsigned custom_gop_size;
    uint8_t custom_gop_poc[8];
    bool avc_pending_header_aud;
    bool avc_poc_rewrite;
    unsigned avc_log2_max_fn;
    unsigned avc_orig_poc_type;
    unsigned avc_orig_poc_bits;
    unsigned avc_new_poc_bits;
    uint64_t avc_gop_frame_idx;
    uint64_t frames;
} WlHevcCodec;

static unsigned wl_wave5_resolve_threads(unsigned requested)
{
    if (requested == 1) {
        return 1;
    }
    if (requested > 1) {
        return requested > 32 ? 32 : requested;
    }
    unsigned host_cpus = g_get_num_processors();
    if (host_cpus < 1) {
        return 1;
    }
    return host_cpus > 8 ? 8 : host_cpus;
}

static void wl_hevc_close(WlHevcCodec *codec)
{
    if (!codec) { return; }
    if (codec->nv_pkt) { av_packet_free(&codec->nv_pkt); }
    if (codec->nv_frame) { av_frame_free(&codec->nv_frame); }
    if (codec->nv_ctx) { avcodec_free_context(&codec->nv_ctx); }
    if (codec->avc_encoder) { x264_encoder_close(codec->avc_encoder); }
    if (codec->avc_param) {
        x264_param_cleanup(codec->avc_param);
        g_free(codec->avc_param);
    }
    if (codec->encoder && codec->api) { codec->api->encoder_close(codec->encoder); }
    if (codec->param && codec->api) { codec->api->param_free(codec->param); }
    g_free(codec);
}

static WlHevcCodec *wl_nvenc_try_open(unsigned mode, unsigned width, unsigned height,
                                      unsigned depth, unsigned fps_n, unsigned fps_d,
                                      bool lossless, const unsigned crop[4],
                                      unsigned keyframe_period, unsigned eff_threads)
{
    if (mode == 3 && depth > 8) {
        return NULL;
    }
    unsigned c_left = crop ? crop[0] : 0;
    unsigned c_top = crop ? crop[1] : 0;
    unsigned c_right = crop ? crop[2] : 0;
    unsigned c_bottom = crop ? crop[3] : 0;
    if (c_left + c_right >= width || c_top + c_bottom >= height) {
        return NULL;
    }
    unsigned disp_w = width - c_left - c_right;
    unsigned disp_h = height - c_top - c_bottom;
    if (!disp_w || !disp_h || ((disp_w | disp_h) & 1)) {
        return NULL;
    }
    uint32_t nv_ver = 0;
    if (!wl_wave5_probe_nvenc_dlopen(&nv_ver)) {
        return NULL;
    }
    const char *enc_name = (mode == 1) ? "hevc_nvenc" : "h264_nvenc";
    const AVCodec *enc = avcodec_find_encoder_by_name(enc_name);
    if (!enc) {
        fprintf(stderr, "Z63_WAVE5_GPU: avcodec encoder %s not found\n", enc_name);
        return NULL;
    }
    WlHevcCodec *codec = g_new0(WlHevcCodec, 1);
    codec->nv_ctx = avcodec_alloc_context3(enc);
    codec->nv_frame = av_frame_alloc();
    codec->nv_pkt = av_packet_alloc();
    if (!codec->nv_ctx || !codec->nv_frame || !codec->nv_pkt) {
        wl_hevc_close(codec);
        return NULL;
    }
    AVCodecContext *c = codec->nv_ctx;
    c->width = (int)disp_w;
    c->height = (int)disp_h;
    c->time_base = (AVRational){ (int)fps_d, (int)fps_n };
    c->framerate = (AVRational){ (int)fps_n, (int)fps_d };
    c->pix_fmt = (depth == 10) ? AV_PIX_FMT_P010LE : AV_PIX_FMT_NV12;
    c->gop_size = keyframe_period ? (int)keyframe_period : 30;
    c->max_b_frames = 0;
    c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;

    av_opt_set(c->priv_data, "preset", "p1", 0);
    /* Z6III FUN_40cef158 builds MP4 avcC high-profile extension bytes strictly
     * for profile_idc==100 (High, 4:2:0 8-bit). Keep AVC on High profile even
     * if wave5-lossless=on (near-lossless qp=1) instead of high444p (244). */
    bool avc_compat = (mode == 3);
    av_opt_set(c->priv_data, "tune", (lossless && !avc_compat) ? "lossless" : "ull", 0);
    if (!lossless || avc_compat) {
        av_opt_set(c->priv_data, "profile",
                   (mode == 1) ? (depth == 10 ? "main10" : "main") : "high", 0);
    }
    av_opt_set(c->priv_data, "rc", "constqp", 0);
    av_opt_set(c->priv_data, "qp", lossless ? (avc_compat ? "1" : "0") : "18", 0);
    av_opt_set(c->priv_data, "aud", "1", 0);
    av_opt_set(c->priv_data, "delay", "0", 0);
    av_opt_set(c->priv_data, "zerolatency", "1", 0);
    if (mode == 1 && !lossless) {
        bool is_4k = (disp_w > 1920 || disp_h > 1080);
        bool needs_l6 = ((uint64_t)width * (uint64_t)height > 8912896ULL);
        bool high_fps = (fps_d > 0 && (uint64_t)fps_n > (uint64_t)fps_d * 35u);
        av_opt_set(c->priv_data, "level",
                   needs_l6 ? "6.0" : (is_4k ? (high_fps ? "5.2" : "5.1") : "4.1"), 0);
        av_opt_set(c->priv_data, "tier", (is_4k || needs_l6) ? "high" : "main", 0);
    }

    int open_rc = avcodec_open2(c, enc, NULL);
    if (open_rc < 0 || !c->extradata || c->extradata_size <= 0) {
        char errbuf[128] = "no extradata";
        if (open_rc < 0) {
            av_strerror(open_rc, errbuf, sizeof(errbuf));
        }
        fprintf(stderr, "Z63_WAVE5_GPU: avcodec_open2(%s %ux%u %u-bit lossless=%u) failed: %s\n",
                enc_name, disp_w, disp_h, depth, lossless ? 1u : 0u, errbuf);
        wl_hevc_close(codec);
        return NULL;
    }
    codec->nv_frame->format = c->pix_fmt;
    codec->nv_frame->width = c->width;
    codec->nv_frame->height = c->height;
    if (av_frame_get_buffer(codec->nv_frame, 32) < 0) {
        wl_hevc_close(codec);
        return NULL;
    }
    codec->use_nvenc = true;
    codec->backend_name = (mode == 1) ? "nvenc-hevc" : "nvenc-avc";
    codec->codec_mode = mode;
    codec->width = width;
    codec->height = height;
    codec->depth = depth;
    codec->crop[0] = c_left;
    codec->crop[1] = c_top;
    codec->crop[2] = c_right;
    codec->crop[3] = c_bottom;
    codec->threads = eff_threads;
    codec->keyframe_period = keyframe_period;
    fprintf(stderr, "Z63_WAVE5_GPU: encoder=%s %ux%u %u-bit lossless=%u nvenc_api=%u.%u (dlopen OK)\n",
            codec->backend_name, disp_w, disp_h, depth, lossless ? 1u : 0u,
            nv_ver >> 4, nv_ver & 0xfu);
    return codec;
}

static WlHevcCodec *wl_hevc_open(unsigned width, unsigned height, unsigned depth,
                                 unsigned fps_n, unsigned fps_d, bool lossless,
                                 const unsigned crop[4], unsigned keyframe_period,
                                 unsigned threads_req, unsigned gpu_mode)
{
    if (!width || !height || (width | height) & 1 || width > 8192 || height > 8192 ||
        (depth != 8 && depth != 10) || !fps_n || !fps_d) { return NULL; }
    unsigned c_left = crop ? crop[0] : 0;
    unsigned c_top = crop ? crop[1] : 0;
    unsigned c_right = crop ? crop[2] : 0;
    unsigned c_bottom = crop ? crop[3] : 0;
    if (((c_left | c_top | c_right | c_bottom) & 1) ||
        c_left + c_right >= width || c_top + c_bottom >= height) { return NULL; }
    unsigned disp_w = width - c_left - c_right;
    unsigned disp_h = height - c_top - c_bottom;
    unsigned eff_threads = wl_wave5_resolve_threads(threads_req);

    if (gpu_mode != WL_WAVE5_GPU_OFF) {
        WlHevcCodec *nv = wl_nvenc_try_open(1, width, height, depth, fps_n, fps_d,
                                            lossless, crop, keyframe_period, eff_threads);
        if (nv) {
            return nv;
        }
        if (gpu_mode == WL_WAVE5_GPU_ON) {
            fprintf(stderr, "Z63_WAVE5_GPU_ERR: wave5-gpu=on requested but NVENC HEVC init failed (fail-closed)\n");
            return NULL;
        }
        fprintf(stderr, "Z63_WAVE5_GPU: NVENC HEVC unavailable, falling back to x265-cpu\n");
    }

    const x265_api *api = x265_api_get(depth);
    if (!api || api->bit_depth != depth || api->sizeof_param != sizeof(x265_param) ||
        api->sizeof_picture != sizeof(x265_picture)) { return NULL; }
    WlHevcCodec *codec = g_new0(WlHevcCodec, 1);
    codec->api = api;
    codec->param = api->param_alloc();
    if (!codec->param || api->param_default_preset(codec->param, "ultrafast", "zerolatency") < 0) {
        wl_hevc_close(codec); return NULL;
    }
    x265_param *p = codec->param;
    p->sourceWidth = disp_w; p->sourceHeight = disp_h;
    p->internalCsp = X265_CSP_I420; p->internalBitDepth = depth;
    p->fpsNum = fps_n; p->fpsDenom = fps_d;
    /* Keep frameNumThreads=1 so every encode_picture call emits 1 access unit
     * with zero frame-pipeline latency; parallelize intra-frame via WPP + pools. */
    p->frameNumThreads = 1;
    p->bframes = 0; p->lookaheadDepth = 0;
    p->bRepeatHeaders = 0; p->bAnnexB = 1;
    /* Native movie packets retain the advertised AUD length on every
     * access unit. Omitting it lets the mux overwrite VCL bytes at +7. */
    p->bEnableAccessUnitDelimiters = 1;
    if (keyframe_period) {
        p->keyframeMax = keyframe_period; p->keyframeMin = 1;
        p->scenecutThreshold = 0; p->bOpenGOP = 0;
    }
    p->bEnableWavefront = eff_threads > 1 ? 1 : 0;
    p->bEnablePsnr = 0; p->bEnableSsim = 0;
    p->logLevel = X265_LOG_ERROR;
    p->bLossless = lossless;
    p->rc.rfConstant = 18;
    if (!p->bLossless && p->rc.rateControlMode != X265_RC_CQP) {
        bool is_4k = (disp_w > 1920 || disp_h > 1080);
        bool needs_l6 = ((uint64_t)width * (uint64_t)height > 8912896ULL);
        bool high_fps = (fps_d > 0 && (uint64_t)fps_n > (uint64_t)fps_d * 35u);
        p->levelIdc = needs_l6 ? 60 : (is_4k ? (high_fps ? 52 : 51) : 41);
        p->bHighTier = (p->levelIdc >= 50) ? 1 : 0;
    }
    char pools_arg[16];
    if (eff_threads > 1) {
        snprintf(pools_arg, sizeof(pools_arg), "%u", eff_threads);
    } else {
        snprintf(pools_arg, sizeof(pools_arg), "none");
    }
    if (api->param_parse(p, "pools", pools_arg) < 0 ||
        api->param_apply_profile(p, depth == 10 ? "main10" : "main") < 0) {
        wl_hevc_close(codec); return NULL;
    }
    codec->encoder = api->encoder_open(p);
    if (!codec->encoder) { wl_hevc_close(codec); return NULL; }
    codec->width = width; codec->height = height; codec->depth = depth;
    codec->crop[0] = c_left; codec->crop[1] = c_top;
    codec->crop[2] = c_right; codec->crop[3] = c_bottom;
    codec->codec_mode = 1; codec->threads = eff_threads;
    codec->keyframe_period = keyframe_period;
    codec->backend_name = "x265-cpu";
    fprintf(stderr, "Z63_WAVE5_GPU: encoder=%s %ux%u %u-bit threads=%u\n",
            codec->backend_name, disp_w, disp_h, depth, eff_threads);
    return codec;
}

static WlHevcCodec *wl_video_open(unsigned mode, unsigned width, unsigned height, unsigned depth,
                                  unsigned fps_n, unsigned fps_d, bool lossless,
                                  const unsigned crop[4], unsigned keyframe_period,
                                  unsigned threads_req, unsigned gpu_mode)
{
    if (mode == 1) {
        return wl_hevc_open(width, height, depth, fps_n, fps_d, lossless,
                            crop, keyframe_period, threads_req, gpu_mode);
    }
    if (mode != 3 || !width || !height || (width | height) & 1 ||
        width > 8192 || height > 8192 || (depth != 8 && depth != 10) || !fps_n || !fps_d) {
        return NULL;
    }
    unsigned eff_threads = wl_wave5_resolve_threads(threads_req);
    if (gpu_mode != WL_WAVE5_GPU_OFF) {
        WlHevcCodec *nv = wl_nvenc_try_open(3, width, height, depth, fps_n, fps_d,
                                            lossless, crop, keyframe_period, eff_threads);
        if (nv) {
            return nv;
        }
        if (gpu_mode == WL_WAVE5_GPU_ON) {
            fprintf(stderr, "Z63_WAVE5_GPU_ERR: wave5-gpu=on requested but NVENC AVC init failed (fail-closed)\n");
            return NULL;
        }
        fprintf(stderr, "Z63_WAVE5_GPU: NVENC AVC unavailable, falling back to x264-cpu\n");
    }

    WlHevcCodec *codec = g_new0(WlHevcCodec, 1);
    codec->avc_param = g_new0(x264_param_t, 1);
    x264_param_t *p = codec->avc_param;
    if (x264_param_default_preset(p, "ultrafast", "zerolatency") < 0) {
        wl_hevc_close(codec); return NULL;
    }
    p->i_width = width; p->i_height = height; p->i_bitdepth = depth;
    p->i_csp = X264_CSP_I420 | (depth > 8 ? X264_CSP_HIGH_DEPTH : 0);
    /* Keep the complete coded DMA surface. SPS cropping controls the
     * displayed rectangle, including each 4:2:0 chroma edge. */
    p->crop_rect.i_left = crop[0]; p->crop_rect.i_top = crop[1];
    p->crop_rect.i_right = crop[2]; p->crop_rect.i_bottom = crop[3];
    p->i_fps_num = fps_n; p->i_fps_den = fps_d;
    p->i_timebase_num = fps_d; p->i_timebase_den = fps_n;
    /* Z6III FUN_40d0d194 rewrites H.264 access units as [AUD 6B] + ONE single
     * VCL slice NALU (no multi-slice walk for AVC). Keep x264 single-slice and
     * 0-latency synchronous, and keep 8-bit AVC on High profile (profile_idc=100). */
    p->i_threads = 1; p->i_lookahead_threads = 1;
    p->b_sliced_threads = 0;
    p->i_bframe = 0; p->rc.i_lookahead = 0; p->b_vfr_input = 0;
    p->b_repeat_headers = 0; p->b_annexb = 1; p->b_aud = 1;
    p->i_log_level = X264_LOG_ERROR;
    if (keyframe_period) {
        p->i_keyint_max = keyframe_period; p->i_keyint_min = 1;
        p->i_scenecut_threshold = 0; p->b_open_gop = 0;
    }
    if (lossless) { p->rc.i_rc_method = X264_RC_CQP; p->rc.i_qp_constant = (depth == 8) ? 1 : 0; }
    else { p->rc.i_rc_method = X264_RC_CRF; p->rc.f_rf_constant = 18; }
    const char *avc_prof = (depth == 10) ? (lossless ? "high444" : "high10") : "high";
    if (x264_param_apply_profile(p, avc_prof) < 0) {
        wl_hevc_close(codec); return NULL;
    }
    codec->avc_encoder = x264_encoder_open(p);
    if (!codec->avc_encoder) { wl_hevc_close(codec); return NULL; }
    codec->width = width; codec->height = height; codec->depth = depth;
    codec->codec_mode = mode; codec->threads = eff_threads;
    codec->keyframe_period = keyframe_period;
    codec->backend_name = "x264-cpu";
    return codec;
}

static bool wl_header_nal(GByteArray *output, const uint8_t *data,
                          unsigned bytes, uint32_t *length)
{
    unsigned prefix = bytes >= 4 && !memcmp(data, "\0\0\0\1", 4) ? 4 :
                      bytes >= 3 && !memcmp(data, "\0\0\1", 3) ? 3 : 0;
    if (!prefix || bytes <= prefix) { return false; }
    /* The native header report counts NAL bytes without the start code.
     * Native consumers add exactly four bytes when walking the stream. */
    *length = bytes - prefix;
    g_byte_array_append(output, (const uint8_t *)"\0\0\0\1", 4);
    g_byte_array_append(output, data + prefix, *length);
    return true;
}

/* Locate next Annex B start code (00 00 01 or 00 00 00 01). */
static const uint8_t *wl_annexb_find(const uint8_t *p, const uint8_t *end, unsigned *sc_len)
{
    while (p + 3 <= end) {
        if (p[0] == 0 && p[1] == 0) {
            if (p[2] == 1) {
                *sc_len = 3;
                return p;
            }
            if (p + 4 <= end && p[2] == 0 && p[3] == 1) {
                *sc_len = 4;
                return p;
            }
        }
        p++;
    }
    return NULL;
}


/* Wave5 custom GOP setter (0 VMState impact; called right after wl_video_open). */
static void wl_hevc_set_custom_gop(WlHevcCodec *codec, unsigned gop_size,
                                   const uint8_t poc_offsets[8])
{
    if (!codec) { return; }
    memset(codec->custom_gop_poc, 0, sizeof(codec->custom_gop_poc));
    codec->custom_gop_size = (gop_size <= 8) ? gop_size : 0;
    if (poc_offsets && codec->custom_gop_size) {
        memcpy(codec->custom_gop_poc, poc_offsets, codec->custom_gop_size);
    }
}

/* Minimal bounds-checked H.264 RBSP bit reader/writer for SPS POC type 2->0
 * and slice pic_order_cnt_lsb injection matching Z6III MP4 muxer ctts order. */
typedef struct WlBitReader {
    const uint8_t *data;
    size_t bit_len;
    size_t pos;
    bool err;
} WlBitReader;

static uint32_t wl_br_u(WlBitReader *br, unsigned n)
{
    if (n > 32 || br->pos + n > br->bit_len) {
        br->err = true;
        return 0;
    }
    uint32_t v = 0;
    for (unsigned i = 0; i < n; i++) {
        uint8_t bit = (br->data[br->pos >> 3] >> (7 - (br->pos & 7))) & 1u;
        v = (v << 1) | bit;
        br->pos++;
    }
    return v;
}

static uint32_t wl_br_ue(WlBitReader *br)
{
    unsigned z = 0;
    while (!br->err && z < 31) {
        if (wl_br_u(br, 1)) { break; }
        z++;
    }
    if (z >= 31 || br->err) {
        br->err = true;
        return 0;
    }
    uint32_t rem = z ? wl_br_u(br, z) : 0;
    return ((1u << z) - 1u) + rem;
}

static int32_t wl_br_se(WlBitReader *br)
{
    uint32_t v = wl_br_ue(br);
    return (v & 1u) ? (int32_t)((v + 1u) >> 1) : -(int32_t)(v >> 1);
}

typedef struct WlBitWriter {
    GByteArray *buf;
    uint8_t cur;
    unsigned bits;
} WlBitWriter;

static void wl_bw_init(WlBitWriter *bw, GByteArray *buf)
{
    bw->buf = buf;
    bw->cur = 0;
    bw->bits = 0;
}

static void wl_bw_u(WlBitWriter *bw, uint32_t v, unsigned n)
{
    for (int i = (int)n - 1; i >= 0; i--) {
        bw->cur = (uint8_t)((bw->cur << 1) | ((v >> i) & 1u));
        if (++bw->bits == 8) {
            g_byte_array_append(bw->buf, &bw->cur, 1);
            bw->cur = 0;
            bw->bits = 0;
        }
    }
}

static void wl_bw_ue(WlBitWriter *bw, uint32_t v)
{
    uint32_t code = v + 1u;
    unsigned bits = 0;
    for (uint32_t t = code; t > 1u; t >>= 1) { bits++; }
    if (bits) { wl_bw_u(bw, 0, bits); }
    wl_bw_u(bw, code, bits + 1u);
}

static void wl_bw_se(WlBitWriter *bw, int32_t v)
{
    int64_t v64 = (int64_t)v;
    uint32_t u = (v64 > 0) ? (uint32_t)(2 * v64 - 1) : (uint32_t)(-2 * v64);
    wl_bw_ue(bw, u);
}

static void wl_bw_copy_bits(WlBitWriter *bw, WlBitReader *br, unsigned n)
{
    while (n > 0 && !br->err) {
        unsigned chunk = n > 24 ? 24 : n;
        uint32_t v = wl_br_u(br, chunk);
        wl_bw_u(bw, v, chunk);
        n -= chunk;
    }
}

static void wl_bw_flush(WlBitWriter *bw)
{
    if (bw->bits) {
        bw->cur <<= (8 - bw->bits);
        g_byte_array_append(bw->buf, &bw->cur, 1);
        bw->cur = 0;
        bw->bits = 0;
    }
}

static GByteArray *wl_h264_unescape(const uint8_t *src, unsigned len)
{
    GByteArray *out = g_byte_array_sized_new(len);
    unsigned i = 0;
    while (i < len) {
        if (i + 2 < len && src[i] == 0 && src[i + 1] == 0 && src[i + 2] == 3) {
            static const uint8_t z2[2] = {0, 0};
            g_byte_array_append(out, z2, 2);
            i += 3;
        } else {
            g_byte_array_append(out, &src[i], 1);
            i++;
        }
    }
    return out;
}

static void wl_h264_append_escaped_nal(GByteArray *out, uint8_t nal_hdr,
                                       const uint8_t *rbsp, unsigned rbsp_len)
{
    static const uint8_t sc[4] = {0, 0, 0, 1};
    g_byte_array_append(out, sc, 4);
    g_byte_array_append(out, &nal_hdr, 1);
    unsigned zeros = 0;
    for (unsigned i = 0; i < rbsp_len; i++) {
        uint8_t b = rbsp[i];
        if (zeros == 2 && b <= 3) {
            uint8_t epb = 3;
            g_byte_array_append(out, &epb, 1);
            zeros = 0;
        }
        g_byte_array_append(out, &b, 1);
        zeros = (b == 0) ? (zeros + 1) : 0;
    }
}

static void wl_h264_copy_hrd(WlBitWriter *bw, WlBitReader *br)
{
    uint32_t cpb_cnt = wl_br_ue(br);
    wl_bw_ue(bw, cpb_cnt);
    wl_bw_copy_bits(bw, br, 8);
    if (cpb_cnt > 31) { br->err = true; return; }
    for (uint32_t i = 0; i <= cpb_cnt && !br->err; i++) {
        wl_bw_ue(bw, wl_br_ue(br));
        wl_bw_ue(bw, wl_br_ue(br));
        wl_bw_u(bw, wl_br_u(br, 1), 1);
    }
    wl_bw_copy_bits(bw, br, 20);
}

static bool wl_h264_sps_to_poc0(WlHevcCodec *codec, const uint8_t *nal, unsigned nal_len,
                                GByteArray *out_annexb)
{
    codec->avc_poc_rewrite = false;
    unsigned sc = 0;
    if (nal_len >= 4 && !nal[0] && !nal[1] && !nal[2] && nal[3] == 1) { sc = 4; }
    else if (nal_len >= 3 && !nal[0] && !nal[1] && nal[2] == 1) { sc = 3; }
    if (nal_len <= sc + 4) { return false; }
    uint8_t nal_hdr = nal[sc];
    GByteArray *rbsp = wl_h264_unescape(nal + sc + 1, nal_len - sc - 1);
    WlBitReader br = { .data = rbsp->data, .bit_len = (size_t)rbsp->len * 8u, .pos = 0, .err = false };
    GByteArray *out_rbsp = g_byte_array_sized_new(rbsp->len + 16);
    WlBitWriter bw;
    wl_bw_init(&bw, out_rbsp);

    uint32_t profile_idc = wl_br_u(&br, 8);
    wl_bw_u(&bw, profile_idc, 8);
    wl_bw_copy_bits(&bw, &br, 16); /* constraint flags + level_idc */
    wl_bw_ue(&bw, wl_br_ue(&br));  /* seq_parameter_set_id */

    if (profile_idc == 100 || profile_idc == 110 || profile_idc == 122 ||
        profile_idc == 244 || profile_idc == 44  || profile_idc == 83  ||
        profile_idc == 86  || profile_idc == 118 || profile_idc == 128 ||
        profile_idc == 138 || profile_idc == 139 || profile_idc == 134 ||
        profile_idc == 135) {
        uint32_t cf = wl_br_ue(&br);
        wl_bw_ue(&bw, cf);
        if (cf == 3) { wl_bw_u(&bw, wl_br_u(&br, 1), 1); }
        wl_bw_ue(&bw, wl_br_ue(&br)); /* bit_depth_luma_minus8 */
        wl_bw_ue(&bw, wl_br_ue(&br)); /* bit_depth_chroma_minus8 */
        wl_bw_u(&bw, wl_br_u(&br, 1), 1); /* qpprime_y_zero_transform_bypass_flag */
        uint32_t sm = wl_br_u(&br, 1);
        wl_bw_u(&bw, sm, 1);
        if (sm) {
            unsigned nlists = (cf != 3) ? 8u : 12u;
            for (unsigned i = 0; i < nlists && !br.err; i++) {
                uint32_t present = wl_br_u(&br, 1);
                wl_bw_u(&bw, present, 1);
                if (present) {
                    unsigned sz = (i < 6) ? 16u : 64u;
                    int last_s = 8, next_s = 8;
                    for (unsigned j = 0; j < sz && !br.err; j++) {
                        if (next_s != 0) {
                            int32_t ds = wl_br_se(&br);
                            wl_bw_se(&bw, ds);
                            next_s = (last_s + ds + 256) & 255;
                        }
                        last_s = (next_s == 0) ? last_s : next_s;
                    }
                }
            }
        }
    }

    uint32_t l2fn_m4 = wl_br_ue(&br);
    if (l2fn_m4 > 12 || br.err) { goto fail; }
    wl_bw_ue(&bw, l2fn_m4);
    unsigned log2_max_fn = l2fn_m4 + 4u;

    uint32_t orig_poc_type = wl_br_ue(&br);
    unsigned orig_poc_bits = 0;
    unsigned need_poc_bits = (codec->keyframe_period > 0 && codec->keyframe_period <= 60) ? 8u : 10u;
    unsigned new_poc_bits = (need_poc_bits <= 8u) ? 8u : 16u;
    if (orig_poc_type == 0) {
        uint32_t old_l2poc_m4 = wl_br_ue(&br);
        if (old_l2poc_m4 > 12 || br.err) { goto fail; }
        orig_poc_bits = old_l2poc_m4 + 4u;
        new_poc_bits = orig_poc_bits;
        while (new_poc_bits < need_poc_bits && new_poc_bits + 8u <= 16u) {
            new_poc_bits += 8u;
        }
        if (new_poc_bits < need_poc_bits || ((new_poc_bits - orig_poc_bits) % 8u) != 0) {
            goto fail;
        }
    } else if (orig_poc_type != 2) {
        goto fail;
    }
    wl_bw_ue(&bw, 0);                 /* pic_order_cnt_type = 0 */
    wl_bw_ue(&bw, new_poc_bits - 4u); /* log2_max_pic_order_cnt_lsb_minus4 */

    uint32_t max_ref = wl_br_ue(&br);
    wl_bw_ue(&bw, max_ref < 4u ? 4u : max_ref);
    wl_bw_u(&bw, wl_br_u(&br, 1), 1); /* gaps_in_frame_num_allowed_flag */
    wl_bw_ue(&bw, wl_br_ue(&br));     /* pic_width_in_mbs_minus1 */
    wl_bw_ue(&bw, wl_br_ue(&br));     /* pic_height_in_map_units_minus1 */
    uint32_t fmo = wl_br_u(&br, 1);
    if (!fmo || br.err) { goto fail; } /* interlaced field slices unsupported */
    wl_bw_u(&bw, fmo, 1);
    wl_bw_u(&bw, wl_br_u(&br, 1), 1); /* direct_8x8_inference_flag */
    uint32_t crop_f = wl_br_u(&br, 1);
    wl_bw_u(&bw, crop_f, 1);
    if (crop_f) {
        for (int k = 0; k < 4; k++) { wl_bw_ue(&bw, wl_br_ue(&br)); }
    }

    uint32_t vui = wl_br_u(&br, 1);
    wl_bw_u(&bw, vui, 1);
    if (vui) {
        uint32_t ar = wl_br_u(&br, 1);
        wl_bw_u(&bw, ar, 1);
        if (ar) {
            uint32_t ari = wl_br_u(&br, 8);
            wl_bw_u(&bw, ari, 8);
            if (ari == 255) { wl_bw_copy_bits(&bw, &br, 32); }
        }
        uint32_t os = wl_br_u(&br, 1);
        wl_bw_u(&bw, os, 1);
        if (os) { wl_bw_u(&bw, wl_br_u(&br, 1), 1); }
        uint32_t vst = wl_br_u(&br, 1);
        wl_bw_u(&bw, vst, 1);
        if (vst) {
            wl_bw_copy_bits(&bw, &br, 4);
            uint32_t cd = wl_br_u(&br, 1);
            wl_bw_u(&bw, cd, 1);
            if (cd) { wl_bw_copy_bits(&bw, &br, 24); }
        }
        uint32_t cl = wl_br_u(&br, 1);
        wl_bw_u(&bw, cl, 1);
        if (cl) { wl_bw_ue(&bw, wl_br_ue(&br)); wl_bw_ue(&bw, wl_br_ue(&br)); }
        uint32_t ti = wl_br_u(&br, 1);
        wl_bw_u(&bw, ti, 1);
        if (ti) { wl_bw_copy_bits(&bw, &br, 65); }
        uint32_t nh = wl_br_u(&br, 1);
        wl_bw_u(&bw, nh, 1);
        if (nh) { wl_h264_copy_hrd(&bw, &br); }
        uint32_t vh = wl_br_u(&br, 1);
        wl_bw_u(&bw, vh, 1);
        if (vh) { wl_h264_copy_hrd(&bw, &br); }
        if (nh || vh) { wl_bw_u(&bw, wl_br_u(&br, 1), 1); }
        wl_bw_u(&bw, wl_br_u(&br, 1), 1); /* pic_struct_present_flag */
        uint32_t bsr = wl_br_u(&br, 1);
        wl_bw_u(&bw, 1, 1); /* force bitstream_restriction_flag = 1 */
        if (bsr) {
            wl_bw_u(&bw, wl_br_u(&br, 1), 1);
            wl_bw_ue(&bw, wl_br_ue(&br));
            wl_bw_ue(&bw, wl_br_ue(&br));
            wl_bw_ue(&bw, wl_br_ue(&br));
            wl_bw_ue(&bw, wl_br_ue(&br));
            (void)wl_br_ue(&br); /* old max_num_reorder_frames */
            (void)wl_br_ue(&br); /* old max_dec_frame_buffering */
        } else {
            wl_bw_u(&bw, 1, 1);
            wl_bw_ue(&bw, 0); wl_bw_ue(&bw, 0);
            wl_bw_ue(&bw, 11); wl_bw_ue(&bw, 11);
        }
        unsigned max_reorder = codec->custom_gop_size > 1 ? codec->custom_gop_size - 1u : 2u;
        unsigned max_dpb = max_reorder + 2u < 4u ? 4u : max_reorder + 2u;
        wl_bw_ue(&bw, max_reorder);
        wl_bw_ue(&bw, max_dpb);
    }
    if (br.err) { goto fail; }
    wl_bw_u(&bw, 1, 1); /* rbsp_stop_one_bit */
    wl_bw_flush(&bw);

    wl_h264_append_escaped_nal(out_annexb, nal_hdr, out_rbsp->data, out_rbsp->len);
    codec->avc_poc_rewrite = true;
    codec->avc_log2_max_fn = log2_max_fn;
    codec->avc_orig_poc_type = orig_poc_type;
    codec->avc_orig_poc_bits = orig_poc_bits;
    codec->avc_new_poc_bits = new_poc_bits;
    g_byte_array_unref(out_rbsp);
    g_byte_array_unref(rbsp);
    return true;

fail:
    g_byte_array_unref(out_rbsp);
    g_byte_array_unref(rbsp);
    return false;
}

static uint32_t wl_h264_next_poc_lsb(WlHevcCodec *codec, unsigned ntype)
{
    if (ntype == NAL_SLICE_IDR) {
        codec->avc_gop_frame_idx = 0;
    } else {
        codec->avc_gop_frame_idx++;
    }
    unsigned p = codec->custom_gop_size;
    if (p < 2 || p > 8 || codec->avc_new_poc_bits < 4 || codec->avc_new_poc_bits > 16) {
        return 0;
    }
    static const uint8_t def3[3] = {3, 1, 2};
    static const uint8_t def4[4] = {4, 2, 1, 3};
    bool custom_valid = true;
    uint16_t seen = 0;
    for (unsigned k = 0; k < p; k++) {
        uint8_t v = codec->custom_gop_poc[k];
        if (v == 0 || v > p || (seen & (1u << v))) {
            custom_valid = false;
            break;
        }
        seen |= (uint16_t)(1u << v);
    }
    uint64_t g = codec->avc_gop_frame_idx / p;
    unsigned r = (unsigned)(codec->avc_gop_frame_idx % p);
    uint8_t cur_off, base_off;
    if (custom_valid) {
        cur_off = codec->custom_gop_poc[r];
        base_off = codec->custom_gop_poc[0];
    } else if (p == 3) {
        cur_off = def3[r];
        base_off = def3[0];
    } else if (p == 4) {
        cur_off = def4[r];
        base_off = def4[0];
    } else {
        /* Safe sequential 1..p fallback when p in {2,5,6,7,8} has no valid table */
        cur_off = (uint8_t)(r + 1u);
        base_off = 1u;
    }
    int64_t rel = (int64_t)(g * p) + (int64_t)cur_off - (int64_t)base_off;
    int64_t poc = rel * 2;
    uint32_t mask = (1u << codec->avc_new_poc_bits) - 1u;
    return (uint32_t)poc & mask;
}

static bool wl_h264_slice_set_poc(WlHevcCodec *codec, const uint8_t *nal, unsigned nal_len,
                                  unsigned ntype, GByteArray *output)
{
    unsigned sc = 0;
    if (nal_len >= 4 && !nal[0] && !nal[1] && !nal[2] && nal[3] == 1) { sc = 4; }
    else if (nal_len >= 3 && !nal[0] && !nal[1] && nal[2] == 1) { sc = 3; }
    if (nal_len <= sc + 2) { return false; }
    uint8_t nal_hdr = nal[sc];
    GByteArray *rbsp = wl_h264_unescape(nal + sc + 1, nal_len - sc - 1);
    WlBitReader br = { .data = rbsp->data, .bit_len = (size_t)rbsp->len * 8u, .pos = 0, .err = false };
    GByteArray *out_rbsp = g_byte_array_sized_new(rbsp->len + 4);
    WlBitWriter bw;
    wl_bw_init(&bw, out_rbsp);

    wl_bw_ue(&bw, wl_br_ue(&br)); /* first_mb_in_slice */
    wl_bw_ue(&bw, wl_br_ue(&br)); /* slice_type */
    wl_bw_ue(&bw, wl_br_ue(&br)); /* pic_parameter_set_id */
    wl_bw_copy_bits(&bw, &br, codec->avc_log2_max_fn); /* frame_num */
    if (ntype == NAL_SLICE_IDR) {
        wl_bw_ue(&bw, wl_br_ue(&br)); /* idr_pic_id */
    }
    if (codec->avc_orig_poc_type == 0) {
        (void)wl_br_u(&br, codec->avc_orig_poc_bits);
    }
    uint32_t poc_lsb = wl_h264_next_poc_lsb(codec, ntype);
    wl_bw_u(&bw, poc_lsb, codec->avc_new_poc_bits);
    if (br.err) {
        g_byte_array_unref(out_rbsp);
        g_byte_array_unref(rbsp);
        return false;
    }
    /* Finish partial byte; since inserted bit count is a multiple of 8,
     * br.pos and bw.bits become byte-aligned together -> fast memcpy tail! */
    unsigned rem_bits = (8u - (unsigned)(br.pos & 7u)) & 7u;
    if (rem_bits) {
        wl_bw_copy_bits(&bw, &br, rem_bits);
    }
    size_t byte_pos = br.pos >> 3;
    if (byte_pos < rbsp->len && bw.bits == 0) {
        g_byte_array_append(out_rbsp, rbsp->data + byte_pos, (guint)(rbsp->len - byte_pos));
    } else {
        while (br.pos < br.bit_len) { wl_bw_u(&bw, wl_br_u(&br, 1), 1); }
        wl_bw_flush(&bw);
    }
    wl_h264_append_escaped_nal(output, nal_hdr, out_rbsp->data, out_rbsp->len);
    g_byte_array_unref(out_rbsp);
    g_byte_array_unref(rbsp);
    return true;
}

static bool wl_hevc_headers(WlHevcCodec *codec, GByteArray *output,
                            unsigned options, uint32_t lengths[4])
{
    if (!codec || !(options & 0x3c)) { return false; }
    const uint8_t *data[4] = {0};
    unsigned bytes[4] = {0};
    /* Requested AUD is first, followed by VPS/SPS/PPS. The AUD describes
     * the first intra picture. These are public Annex B syntax bytes;
     * parameter sets themselves come from the selected host codec. */
    static const uint8_t hevc_aud[] = {0, 0, 0, 1, 0x46, 1, 0x10};
    static const uint8_t avc_aud[] = {0, 0, 0, 1, 9, 0x10};
    data[0] = codec->codec_mode == 3 ? avc_aud : hevc_aud;
    bytes[0] = codec->codec_mode == 3 ? sizeof(avc_aud) : sizeof(hevc_aud);
    memset(lengths, 0, 4 * sizeof(*lengths));
    if (codec->use_nvenc) {
        const uint8_t *buf = codec->nv_ctx->extradata;
        const uint8_t *end = buf + codec->nv_ctx->extradata_size;
        unsigned sc_len = 0;
        const uint8_t *cur = wl_annexb_find(buf, end, &sc_len);
        while (cur && cur + sc_len < end) {
            unsigned next_sc = 0;
            const uint8_t *next = wl_annexb_find(cur + sc_len, end, &next_sc);
            const uint8_t *nal_end = next ? next : end;
            uint8_t hdr = cur[sc_len];
            unsigned slot = 4;
            if (codec->codec_mode == 3) {
                unsigned ntype = hdr & 0x1fu;
                slot = (ntype == 7) ? 2 : (ntype == 8) ? 3 : 4;
            } else {
                unsigned ntype = (hdr >> 1) & 0x3fu;
                if (ntype >= 32 && ntype <= 34) {
                    slot = ntype - 31;
                }
            }
            if (slot < 4) {
                data[slot] = cur;
                bytes[slot] = (unsigned)(nal_end - cur);
            }
            cur = next;
            sc_len = next_sc;
        }
    } else if (codec->codec_mode == 3) {
        x264_nal_t *nals = NULL; int count = 0;
        if (x264_encoder_headers(codec->avc_encoder, &nals, &count) < 0 || count <= 0) { return false; }
        for (int i = 0; i < count; i++) {
            unsigned slot = nals[i].i_type == 7 ? 2 : nals[i].i_type == 8 ? 3 : 4;
            if (slot < 4) { data[slot] = nals[i].p_payload; bytes[slot] = nals[i].i_payload; }
        }
    } else {
        x265_nal *nals = NULL; uint32_t count = 0;
        if (codec->api->encoder_headers(codec->encoder, &nals, &count) < 0 || !count) { return false; }
        for (unsigned i = 0; i < count; i++) {
            unsigned type = nals[i].type;
            if (type >= 32 && type <= 34) {
                data[type - 31] = nals[i].payload; bytes[type - 31] = nals[i].sizeBytes;
            }
        }
    }
    const unsigned masks[] = {0x20, 4, 8, 0x10};
    GByteArray *patched_sps = NULL;
    if (codec->codec_mode == 3 && (options & 8)) {
        codec->avc_poc_rewrite = false;
        if (codec->custom_gop_size >= 2) {
            if (!data[2]) {
                error_report("Z63_WAVE5: missing AVC SPS for custom_gop=%u POC rewrite",
                             codec->custom_gop_size);
                return false;
            }
            patched_sps = g_byte_array_new();
            if (!wl_h264_sps_to_poc0(codec, data[2], bytes[2], patched_sps)) {
                error_report("Z63_WAVE5: wl_h264_sps_to_poc0 failed (custom_gop=%u, sps_len=%u)",
                             codec->custom_gop_size, bytes[2]);
                g_byte_array_unref(patched_sps);
                return false;
            }
            data[2] = patched_sps->data;
            bytes[2] = patched_sps->len;
        }
    }
    bool hdr_ok = true;
    for (unsigned slot = 0; slot < 4; slot++) {
        if (!(options & masks[slot]) || (slot == 1 && codec->codec_mode == 3)) { continue; }
        if (!data[slot] || !wl_header_nal(output, data[slot], bytes[slot], &lengths[slot])) {
            hdr_ok = false;
            break;
        }
    }
    if (patched_sps) { g_byte_array_unref(patched_sps); }
    if (!hdr_ok || !output->len) { return false; }
    if (codec->codec_mode == 3 && (options & 0x20)) {
        /* Z6III FUN_40d0d194 prepends ENC_HEADER AUD onto the immediately
         * following AVC IDR access unit; omit duplicate AUD on that frame. */
        codec->avc_pending_header_aud = true;
    }
    return true;
}

static bool wl_nvenc_submit_and_collect(WlHevcCodec *codec, uint64_t pts,
                                        GByteArray *output, unsigned *nal_type)
{
    AVFrame *f = codec->nv_frame;
    f->pts = (int64_t)pts;
    if (avcodec_send_frame(codec->nv_ctx, f) < 0) {
        return false;
    }
    if (avcodec_receive_packet(codec->nv_ctx, codec->nv_pkt) < 0 || codec->nv_pkt->size <= 0) {
        return false;
    }

    const uint8_t *buf = codec->nv_pkt->data;
    const uint8_t *end = buf + codec->nv_pkt->size;
    unsigned sc_len = 0;
    const uint8_t *cur = wl_annexb_find(buf, end, &sc_len);
    bool valid = (cur != NULL);
    bool have_nal = false;
    bool avc_omit_aud = (codec->codec_mode == 3) && codec->avc_pending_header_aud;
    if (avc_omit_aud) { codec->avc_pending_header_aud = false; }
    bool avc_have_aud = avc_omit_aud;
    bool avc_have_vcl = false;
    while (valid && cur && cur + sc_len < end) {
        unsigned next_sc = 0;
        const uint8_t *next = wl_annexb_find(cur + sc_len, end, &next_sc);
        const uint8_t *nal_end = next ? next : end;
        uint8_t hdr = cur[sc_len];
        unsigned ntype = (codec->codec_mode == 3) ? (hdr & 0x1fu) : ((hdr >> 1) & 0x3fu);
        if (codec->codec_mode == 3) {
            /* Z6III FUN_40d0d194 rewrites AVC frames strictly as [6B AUD] + [single VCL slice]
             * (or just [single VCL slice] when ENC_HEADER already emitted the AUD for IDR). */
            if (ntype != NAL_AUD && ntype != NAL_SLICE && ntype != NAL_SLICE_IDR) {
                cur = next;
                sc_len = next_sc;
                continue;
            }
            if (ntype == NAL_AUD) {
                if (avc_have_aud) {
                    cur = next;
                    sc_len = next_sc;
                    continue;
                }
                avc_have_aud = true;
            } else {
                if (avc_have_vcl) {
                    error_report("Z63_WAVE5: unexpected multi-slice AVC AU (nvenc)");
                    valid = false;
                    break;
                }
                avc_have_vcl = true;
                if (!avc_have_aud) {
                    static const uint8_t idr_aud[] = {0, 0, 0, 1, 9, 0x10};
                    static const uint8_t non_aud[] = {0, 0, 0, 1, 9, 0x30};
                    const uint8_t *aud = (ntype == NAL_SLICE_IDR) ? idr_aud : non_aud;
                    g_byte_array_append(output, aud, 6);
                    avc_have_aud = true;
                }
            }
        }
        if (codec->codec_mode == 3 && codec->avc_poc_rewrite &&
            (ntype == NAL_SLICE || ntype == NAL_SLICE_IDR)) {
            if (!wl_h264_slice_set_poc(codec, cur, (unsigned)(nal_end - cur), ntype, output)) {
                valid = false;
                break;
            }
        } else {
            uint32_t length = 0;
            if (!wl_header_nal(output, cur, (unsigned)(nal_end - cur), &length)) {
                valid = false;
                break;
            }
        }
        if (!have_nal) {
            *nal_type = ntype;
            have_nal = true;
        }
        if (codec->codec_mode == 3) {
            if (ntype == NAL_SLICE || ntype == NAL_SLICE_IDR) { *nal_type = ntype; }
        } else {
            if (ntype < 32) { *nal_type = ntype; }
        }
        cur = next;
        sc_len = next_sc;
    }
    av_packet_unref(codec->nv_pkt);
    if (codec->codec_mode == 3 && !avc_have_vcl) { valid = false; }
    if (valid && have_nal) {
        codec->frames++;
        return true;
    }
    return false;
}

/* Fast direct 2-plane NVENC path: NV12 (8-bit) or P010LE (10-bit MSB << 6). */
static bool wl_nvenc_picture_2plane(WlHevcCodec *codec, const uint8_t *y_plane,
                                    const uint8_t *uv_plane, unsigned y_stride,
                                    unsigned uv_stride, uint64_t pts,
                                    GByteArray *output, unsigned *nal_type)
{
    AVFrame *f = codec->nv_frame;
    if (av_frame_make_writable(f) < 0) {
        return false;
    }
    unsigned bpp = (codec->depth == 10) ? 2u : 1u;
    unsigned disp_w = (unsigned)f->width;
    unsigned disp_h = (unsigned)f->height;
    unsigned c_left = codec->crop[0];
    unsigned c_top = codec->crop[1];
    size_t row_bytes = (size_t)disp_w * bpp;
    for (unsigned y = 0; y < disp_h; y++) {
        memcpy(f->data[0] + (ptrdiff_t)y * f->linesize[0],
               y_plane + (size_t)(y + c_top) * y_stride + (size_t)c_left * bpp,
               row_bytes);
    }
    unsigned ch = disp_h / 2;
    unsigned c_top_uv = c_top / 2;
    size_t uv_x_off = (size_t)(c_left & ~1u) * bpp;
    for (unsigned y = 0; y < ch; y++) {
        memcpy(f->data[1] + (ptrdiff_t)y * f->linesize[1],
               uv_plane + (size_t)(y + c_top_uv) * uv_stride + uv_x_off,
               row_bytes);
    }
    return wl_nvenc_submit_and_collect(codec, pts, output, nal_type);
}

static bool wl_nvenc_picture(WlHevcCodec *codec, uint8_t *planes[3], const unsigned strides[3],
                             uint64_t pts, GByteArray *output, unsigned *nal_type)
{
    AVFrame *f = codec->nv_frame;
    if (av_frame_make_writable(f) < 0) {
        return false;
    }
    unsigned disp_w = (unsigned)f->width;
    unsigned disp_h = (unsigned)f->height;
    unsigned c_left = codec->crop[0];
    unsigned c_top = codec->crop[1];
    unsigned cw = disp_w / 2, ch = disp_h / 2;
    unsigned c_left_uv = c_left / 2, c_top_uv = c_top / 2;
    if (codec->depth == 10) {
        /* Convert 3-plane YUV420P10LE (LSB 0..1023) -> 2-plane P010LE (MSB << 6). */
        for (unsigned y = 0; y < disp_h; y++) {
            const uint16_t *sy = (const uint16_t *)(planes[0] + (size_t)(y + c_top) * strides[0]) + c_left;
            uint16_t *dy = (uint16_t *)(f->data[0] + (ptrdiff_t)y * f->linesize[0]);
            for (unsigned x = 0; x < disp_w; x++) {
                dy[x] = (uint16_t)(sy[x] << 6);
            }
        }
        for (unsigned y = 0; y < ch; y++) {
            const uint16_t *su = (const uint16_t *)(planes[1] + (size_t)(y + c_top_uv) * strides[1]) + c_left_uv;
            const uint16_t *sv = (const uint16_t *)(planes[2] + (size_t)(y + c_top_uv) * strides[2]) + c_left_uv;
            uint16_t *duv = (uint16_t *)(f->data[1] + (ptrdiff_t)y * f->linesize[1]);
            for (unsigned x = 0; x < cw; x++) {
                duv[x * 2]     = (uint16_t)(su[x] << 6);
                duv[x * 2 + 1] = (uint16_t)(sv[x] << 6);
            }
        }
    } else {
        /* Convert 3-plane YUV420P -> 2-plane NV12. */
        for (unsigned y = 0; y < disp_h; y++) {
            memcpy(f->data[0] + (ptrdiff_t)y * f->linesize[0],
                   planes[0] + (size_t)(y + c_top) * strides[0] + c_left, disp_w);
        }
        for (unsigned y = 0; y < ch; y++) {
            const uint8_t *su = planes[1] + (size_t)(y + c_top_uv) * strides[1] + c_left_uv;
            const uint8_t *sv = planes[2] + (size_t)(y + c_top_uv) * strides[2] + c_left_uv;
            uint8_t *duv = f->data[1] + (ptrdiff_t)y * f->linesize[1];
            for (unsigned x = 0; x < cw; x++) {
                duv[x * 2]     = su[x];
                duv[x * 2 + 1] = sv[x];
            }
        }
    }
    return wl_nvenc_submit_and_collect(codec, pts, output, nal_type);
}

static bool wl_hevc_picture(WlHevcCodec *codec, uint8_t *planes[3], const unsigned strides[3],
                            uint64_t pts, GByteArray *output, unsigned *nal_type)
{
    if (!codec || !planes[0] || !planes[1] || !planes[2]) { return false; }
    if (codec->use_nvenc) {
        return wl_nvenc_picture(codec, planes, strides, pts, output, nal_type);
    }
    if (codec->codec_mode == 3) {
        x264_picture_t input, result;
        x264_picture_init(&input); x264_picture_init(&result);
        input.img.i_csp = X264_CSP_I420 | (codec->depth > 8 ? X264_CSP_HIGH_DEPTH : 0);
        input.img.i_plane = 3; input.i_pts = pts;
        for (unsigned i = 0; i < 3; i++) {
            input.img.plane[i] = planes[i]; input.img.i_stride[i] = strides[i];
        }
        x264_nal_t *nals = NULL; int count = 0;
        if (x264_encoder_encode(codec->avc_encoder, &nals, &count, &input, &result) <= 0 || count <= 0) {
            return false;
        }
        bool avc_omit_aud = codec->avc_pending_header_aud;
        if (avc_omit_aud) { codec->avc_pending_header_aud = false; }
        bool avc_have_aud = avc_omit_aud;
        bool have_nal = false;
        bool avc_have_vcl = false;
        for (int i = 0; i < count; i++) {
            int t = nals[i].i_type;
            if (t != NAL_AUD && t != NAL_SLICE && t != NAL_SLICE_IDR) {
                continue;
            }
            if (t == NAL_AUD) {
                if (avc_have_aud) { continue; }
                avc_have_aud = true;
            } else {
                if (avc_have_vcl) {
                    error_report("Z63_WAVE5: unexpected multi-slice AVC AU (x264)");
                    return false;
                }
                avc_have_vcl = true;
                if (!avc_have_aud) {
                    static const uint8_t idr_aud[] = {0, 0, 0, 1, 9, 0x10};
                    static const uint8_t non_aud[] = {0, 0, 0, 1, 9, 0x30};
                    g_byte_array_append(output, t == NAL_SLICE_IDR ? idr_aud : non_aud, 6);
                    avc_have_aud = true;
                }
            }
            if (codec->avc_poc_rewrite && (t == NAL_SLICE || t == NAL_SLICE_IDR)) {
                if (!wl_h264_slice_set_poc(codec, nals[i].p_payload,
                                           (unsigned)nals[i].i_payload, (unsigned)t, output)) {
                    return false;
                }
            } else {
                uint32_t length;
                if (!wl_header_nal(output, nals[i].p_payload, nals[i].i_payload, &length)) {
                    return false;
                }
            }
            if (!have_nal || t == NAL_SLICE || t == NAL_SLICE_IDR) {
                *nal_type = t;
                have_nal = true;
            }
        }
        if (!have_nal || !avc_have_vcl) { return false; }
        codec->frames++; return true;
    }
    x265_picture *input = codec->api->picture_alloc();
    x265_picture *result = codec->api->picture_alloc();
    if (!input || !result) {
        if (input) { codec->api->picture_free(input); }
        if (result) { codec->api->picture_free(result); }
        return false;
    }
    codec->api->picture_init(codec->param, input);
    codec->api->picture_init(codec->param, result);
    input->bitDepth = codec->depth; input->pts = pts;
    unsigned bpp = codec->depth > 8 ? 2u : 1u;
    input->planes[0] = planes[0] + (size_t)codec->crop[1] * strides[0] + (size_t)codec->crop[0] * bpp;
    input->planes[1] = planes[1] + (size_t)(codec->crop[1] / 2u) * strides[1] + (size_t)(codec->crop[0] / 2u) * bpp;
    input->planes[2] = planes[2] + (size_t)(codec->crop[1] / 2u) * strides[2] + (size_t)(codec->crop[0] / 2u) * bpp;
    for (unsigned i = 0; i < 3; i++) { input->stride[i] = strides[i]; }
    x265_nal *nals = NULL; uint32_t count = 0;
    int produced = codec->api->encoder_encode(codec->encoder, &nals, &count, input, result);
    bool valid = produced == 1 && count != 0;
    if (valid) {
        *nal_type = nals[0].type;
        for (unsigned i = 0; i < count; i++) {
            uint32_t length;
            if (!wl_header_nal(output, nals[i].payload, nals[i].sizeBytes, &length)) {
                valid = false; break;
            }
            if (nals[i].type < 32) { *nal_type = nals[i].type; }
        }
        if (valid) { codec->frames++; }
    }
    codec->api->picture_free(input); codec->api->picture_free(result);
    return valid;
}
