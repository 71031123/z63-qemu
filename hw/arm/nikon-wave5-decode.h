/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 RdWing
 * Functional host HEVC/AVC decoder using installed public FFmpeg APIs
 * with optional runtime-probed (dlopen) NVIDIA NVDEC (CUDA hwaccel) and
 * off-BQL asynchronous worker thread + QEMUBH completion delivery (C-P1-3).
 * No vendor microcode or camera inputs are included. */
#include <libavcodec/avcodec.h>
#include <libavutil/pixdesc.h>
#include <libavutil/hwcontext.h>
#include "qemu/main-loop.h"

typedef struct WlVideoDecBuffer {
    uint64_t plane[3];
    unsigned stride;
    unsigned fmt10;
    bool set, interleaved, nv21;
} WlVideoDecBuffer;
/* Bounded programmable command queue; native CREATE requests four slots. */
#define WL_DEC_COMMAND_DEPTH 4
typedef struct WlVideoDecCommand {
    uint32_t rd, wr, options;
    unsigned instance;
    uint64_t submitted;
} WlVideoDecCommand;

typedef struct WlVideoDecJob {
    uint8_t *bitstream;      /* Stage 1 (BQL): read-only snapshot from guest ring */
    unsigned bytes;          /* 0 means drain/finish only */
    uint32_t rd_start;       /* ring rd before feed */
    bool stream_end;
    /* Stage 2 (worker off-BQL) outputs */
    unsigned consumed;
    AVFrame *frame;          /* ownership transferred to Stage 3 BH */
    int64_t decode_us;
    bool ok;
    bool done;
} WlVideoDecJob;

typedef struct WlVideoDecode {
    AVCodecContext *context;
    AVCodecParserContext *parser;
    AVFrame *scratch;
    AVFrame *hw_scratch;
    AVBufferRef *hw_device_ctx;
    bool use_nvdec;
    const char *backend_name;
    GQueue frames;
    unsigned width, height, depth, profile, fps_n, fps_d;
    uint64_t input_bytes, pictures;
    bool failed, stream_end, drained, picture_result, after_flush;
    WlVideoDecBuffer buffers[2][32];
    uint32_t write_bus, display_flags;
    uint64_t buffer_epoch[32];
    unsigned reference_for_linear[32];
    bool reference_bound[32];
    QEMUTimer *timer;
    QEMUBH *done_bh;
    void *owner, *instance;
    /* C-P1-3 async worker state */
    QemuMutex lock;
    QemuCond cond;
    QemuCond idle_cond;
    QemuThread worker_thread;
    bool worker_started;
    bool worker_stop;
    bool inflight;
    WlVideoDecJob *pending_job;
    WlVideoDecJob *done_job;
    uint64_t decode_total_us;
    uint64_t decode_last_us;
    uint64_t bh_completions;
    bool command_pending;
    WlVideoDecCommand commands[WL_DEC_COMMAND_DEPTH];
    unsigned command_count, command_capacity;
    uint32_t command_rd, command_wr, command_options;
    unsigned command_instance;
    unsigned output_index, output_type, output_bytes, output_crc;
    int output_poc;
    uint64_t outputs;
} WlVideoDecode;

static enum AVPixelFormat wl_video_dec_get_cuda_fmt(AVCodecContext *ctx,
                                                    const enum AVPixelFormat *fmts)
{
    for (const enum AVPixelFormat *p = fmts; *p != AV_PIX_FMT_NONE; p++) {
        if (*p == AV_PIX_FMT_CUDA) {
            return *p;
        }
    }
    /* Graceful fallback (e.g. H.264 10-bit not supported by NVDEC). */
    return fmts[0];
}

static void wl_video_dec_drain_worker(WlVideoDecode *d)
{
    if (!d) {
        return;
    }
    if (d->worker_started) {
        qemu_mutex_lock(&d->lock);
        while (d->pending_job != NULL || (d->inflight && d->done_job == NULL)) {
            /* Worker never acquires BQL, so waiting here cannot AB-BA deadlock. */
            qemu_cond_wait(&d->idle_cond, &d->lock);
        }
        WlVideoDecJob *abandoned = d->done_job;
        d->done_job = NULL;
        d->inflight = false;
        qemu_mutex_unlock(&d->lock);
        if (d->done_bh) {
            qemu_bh_cancel(d->done_bh);
        }
        if (abandoned) {
            g_free(abandoned->bitstream);
            if (abandoned->frame) {
                av_frame_free(&abandoned->frame);
            }
            g_free(abandoned);
        }
    } else if (d->done_bh) {
        qemu_bh_cancel(d->done_bh);
    }
}

static void wl_video_dec_shutdown_worker(WlVideoDecode *d)
{
    if (!d || !d->worker_started) {
        return;
    }
    wl_video_dec_drain_worker(d);
    qemu_mutex_lock(&d->lock);
    d->worker_stop = true;
    qemu_cond_signal(&d->cond);
    qemu_mutex_unlock(&d->lock);
    qemu_thread_join(&d->worker_thread);
    d->worker_started = false;
    d->worker_stop = false;
}

static void wl_video_dec_close(WlVideoDecode *d)
{
    if (!d) { return; }
    if (d->timer) { timer_del(d->timer); timer_free(d->timer); d->timer = NULL; }
    wl_video_dec_shutdown_worker(d);
    if (d->done_bh) { qemu_bh_delete(d->done_bh); d->done_bh = NULL; }
    qemu_cond_destroy(&d->idle_cond);
    qemu_cond_destroy(&d->cond);
    qemu_mutex_destroy(&d->lock);
    while (!g_queue_is_empty(&d->frames)) {
        AVFrame *f = g_queue_pop_head(&d->frames);
        av_frame_free(&f);
    }
    av_frame_free(&d->hw_scratch);
    av_frame_free(&d->scratch);
    avcodec_free_context(&d->context);
    if (d->hw_device_ctx) { av_buffer_unref(&d->hw_device_ctx); }
    if (d->parser) { av_parser_close(d->parser); }
    g_free(d);
}

static WlVideoDecode *wl_video_dec_open(unsigned mode, unsigned gpu_mode, unsigned threads_req)
{
    enum AVCodecID id = mode == 0 ? AV_CODEC_ID_HEVC : mode == 2 ? AV_CODEC_ID_H264 : AV_CODEC_ID_NONE;
    const AVCodec *codec = avcodec_find_decoder(id);
    if (!codec) { return NULL; }
    WlVideoDecode *d = g_new0(WlVideoDecode, 1);
    g_queue_init(&d->frames);
    qemu_mutex_init(&d->lock);
    qemu_cond_init(&d->cond);
    qemu_cond_init(&d->idle_cond);
    d->context = avcodec_alloc_context3(codec);
    d->parser = av_parser_init(id);
    d->scratch = av_frame_alloc();
    d->hw_scratch = av_frame_alloc();
    if (!d->context || !d->parser || !d->scratch || !d->hw_scratch) {
        wl_video_dec_close(d);
        return NULL;
    }

    if (gpu_mode != WL_WAVE5_GPU_OFF) {
        bool nv_ok = false;
        if (wl_wave5_probe_nvdec_dlopen()) {
            if (av_hwdevice_ctx_create(&d->hw_device_ctx, AV_HWDEVICE_TYPE_CUDA,
                                       NULL, NULL, 0) == 0 && d->hw_device_ctx) {
                d->context->hw_device_ctx = av_buffer_ref(d->hw_device_ctx);
                d->context->get_format = wl_video_dec_get_cuda_fmt;
                d->use_nvdec = true;
                d->backend_name = "nvdec-cuda";
                nv_ok = true;
            }
        }
        if (!nv_ok) {
            if (gpu_mode == WL_WAVE5_GPU_ON) {
                fprintf(stderr, "Z63_WAVE5_GPU_ERR: wave5-gpu=on requested but NVDEC init failed (fail-closed)\n");
                wl_video_dec_close(d);
                return NULL;
            }
            fprintf(stderr, "Z63_WAVE5_GPU: NVDEC unavailable, falling back to libavcodec-cpu\n");
        }
    }

    if (!d->use_nvdec) {
        unsigned eff = wl_wave5_resolve_threads(threads_req);
        d->context->thread_count = eff > 4 ? 4 : (int)eff;
        d->backend_name = "libavcodec-cpu";
    } else {
        d->context->thread_count = 1;
    }
    d->context->err_recognition = AV_EF_EXPLODE;
    if (avcodec_open2(d->context, codec, NULL) < 0) {
        wl_video_dec_close(d);
        return NULL;
    }
    fprintf(stderr, "Z63_WAVE5_GPU: decoder=%s mode=%u threads=%d\n",
            d->backend_name, mode, d->context->thread_count);
    return d;
}

static bool wl_video_dec_receive(WlVideoDecode *d)
{
    for (;;) {
        AVFrame *target = d->use_nvdec ? d->hw_scratch : d->scratch;
        int rc = avcodec_receive_frame(d->context, target);
        if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) { return true; }
        if (rc < 0) { return false; }

        AVFrame *sw = target;
        if (target->format == AV_PIX_FMT_CUDA) {
            av_frame_unref(d->scratch);
            if (av_hwframe_transfer_data(d->scratch, target, 0) < 0 ||
                av_frame_copy_props(d->scratch, target) < 0) {
                av_frame_unref(target);
                av_frame_unref(d->scratch);
                return false;
            }
            av_frame_unref(target);
            sw = d->scratch;
        }

        bool fmt_ok = (sw->format == AV_PIX_FMT_YUV420P ||
                       sw->format == AV_PIX_FMT_YUV420P10LE ||
                       sw->format == AV_PIX_FMT_NV12 ||
                       sw->format == AV_PIX_FMT_P010LE);
        if (g_queue_get_length(&d->frames) >= 16 || !fmt_ok ||
            sw->width < 2 || sw->height < 2 || sw->width > 8192 || sw->height > 8192 ||
            ((sw->width | sw->height) & 1) || sw->decode_error_flags ||
            (uint64_t)sw->width * sw->height > 32 * MiB) {
            av_frame_unref(sw);
            return false;
        }
        AVFrame *copy = av_frame_clone(sw);
        av_frame_unref(sw);
        if (!copy) { return false; }
        g_queue_push_tail(&d->frames, copy);
        d->pictures++;
    }
}

static void wl_video_dec_update_meta(WlVideoDecode *d)
{
    d->width = d->context->width ? d->context->width : d->parser->width;
    d->height = d->context->height ? d->context->height : d->parser->height;
    int format = d->context->pix_fmt == AV_PIX_FMT_CUDA
                 ? d->context->sw_pix_fmt
                 : (d->context->pix_fmt >= 0 ? d->context->pix_fmt : d->parser->format);
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(format);
    d->depth = desc ? desc->comp[0].depth : 0;
    d->profile = d->context->profile < 0 ? 0 : d->context->profile;
    if (d->context->framerate.num > 0 && d->context->framerate.den > 0) {
        d->fps_n = d->context->framerate.num;
        d->fps_d = d->context->framerate.den;
    }
}

static bool wl_video_dec_send_pkt(WlVideoDecode *d, const uint8_t *data, int size)
{
    AVPacket *packet = av_packet_alloc();
    if (!packet || av_new_packet(packet, size) < 0) {
        av_packet_free(&packet);
        return false;
    }
    memcpy(packet->data, data, size);
    packet->pts = d->parser->output_picture_number;
    int rc = avcodec_send_packet(d->context, packet);
    if (rc == AVERROR(EAGAIN)) {
        if (!wl_video_dec_receive(d)) {
            av_packet_free(&packet);
            return false;
        }
        rc = avcodec_send_packet(d->context, packet);
    }
    av_packet_free(&packet);
    return rc >= 0 && wl_video_dec_receive(d);
}

static bool wl_video_dec_feed(WlVideoDecode *d, const uint8_t *input,
                              unsigned bytes, unsigned *consumed)
{
    *consumed = 0;
    if (!d || d->failed || !bytes || bytes > 4 * MiB) { return false; }
    uint8_t *padded = g_malloc0((size_t)bytes + AV_INPUT_BUFFER_PADDING_SIZE);
    memcpy(padded, input, bytes);
    unsigned loops = 0, stalled = 0;
    bool ok = true;
    while (*consumed < bytes && g_queue_is_empty(&d->frames) && loops++ < 4096) {
        uint8_t *packet_data = NULL;
        int packet_size = 0;
        int used = av_parser_parse2(d->parser, d->context, &packet_data, &packet_size,
                                    padded + *consumed, bytes - *consumed,
                                    AV_NOPTS_VALUE, AV_NOPTS_VALUE,
                                    d->input_bytes + *consumed);
        if (used < 0) { ok = false; break; }
        /* A parser-only flush can leave an empty access-unit boundary.
         * Retry that boundary once without submitting a decoder packet. */
        if (!used && !packet_size) { if (stalled++) { ok = false; break; } continue; }
        stalled = 0;
        *consumed += used;
        if (packet_size) {
            if (!wl_video_dec_send_pkt(d, packet_data, packet_size)) {
                ok = false;
                break;
            }
        }
    }
    g_free(padded);
    d->input_bytes += *consumed;
    wl_video_dec_update_meta(d);
    d->failed = !ok;
    return ok;
}

/* INIT_SEQ may contain exactly one access unit, with no next AUD yet.
 * Flush only the parser packet; keep the decoder open for later input.
 * Success still requires an actual strictly decoded frame/metadata. */
static bool wl_video_dec_finish_packet(WlVideoDecode *d)
{
    if (!d || d->failed) { return false; }
    uint8_t *data = NULL;
    int bytes = 0;
    int used = av_parser_parse2(d->parser, d->context, &data, &bytes, NULL, 0,
                                AV_NOPTS_VALUE, AV_NOPTS_VALUE, d->input_bytes);
    if (used < 0 || bytes <= 0) { return false; }
    if (!wl_video_dec_send_pkt(d, data, bytes)) {
        d->failed = true;
        return false;
    }
    wl_video_dec_update_meta(d);
    return d->width && d->height && d->depth;
}

static bool wl_video_dec_end(WlVideoDecode *d)
{
    if (!d) { return false; }
    if (d->drained) { return true; }
    uint8_t *data = NULL;
    int bytes = 0;
    int used = av_parser_parse2(d->parser, d->context, &data, &bytes, NULL, 0,
                                AV_NOPTS_VALUE, AV_NOPTS_VALUE, d->input_bytes);
    if (used < 0) { return false; }
    if (bytes > 0) {
        if (!wl_video_dec_send_pkt(d, data, bytes)) { return false; }
    }
    if (avcodec_send_packet(d->context, NULL) < 0 || !wl_video_dec_receive(d)) { return false; }
    d->drained = true;
    return true;
}
