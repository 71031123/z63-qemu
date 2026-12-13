/* Z63-MOV-WAVE5 draft: decoder queue/backpressure/ownership port. */
/* SPDX-License-Identifier: GPL-2.0-or-later
 * Authored functional Wave5-compatible HEVC/AVC device. The compatible 5210
 * identity is an explicit virtual profile, not measured Nikon silicon.
 * Original microcode execution is required by default and is not available.
 * Explicit diagnostic mode: actual input RAM -> x265 -> actual output RAM.
 * Opaque code DMA checks never prove vendor ISA execution. No files or RTOS
 * flags are injected. The host reference buffers belong to this backend.
 */
#include "qemu/thread.h"
#include "nikon-wave5-codec.h"
#include "nikon-wave5-decode.h"

#define WL_W5_BASE UINT64_C(0x16010000)
#define WL_W5_INSTANCES 4
#define WL_W5_REG(off) ((off) / 4)

typedef struct WlWave5Instance {
    bool created, configured, buffers, result, result_failed, sequence_result, ring;
    uint32_t result_err;
    unsigned width, height, depth, fps_n, fps_d;
    unsigned keyframe_period;
    unsigned custom_gop_size;
    uint8_t custom_gop_poc[8];
    unsigned hevc_level;
    bool hevc_high_tier;
    unsigned source_index, bytes, nal_type, output_bus;
    unsigned main_surface;
    unsigned codec_mode;
    unsigned crop[4]; /* left, top, right, bottom: coded-surface pixels */
    int recon_index;
    uint32_t submit_tick, complete_tick;
    uint64_t pictures, output;
    uint64_t ring_physical;
    unsigned ring_bus, ring_capacity, ring_written;
    uint64_t work_physical;
    unsigned work_bus, work_capacity;
    bool report_requested;
    uint32_t header_lengths[4]; /* AUD, VPS (HEVC only), SPS, PPS; no prefix */
    WlHevcCodec *codec;
    WlVideoDecode *decoder;
    uint32_t decode_rd;
} WlWave5Instance;

typedef struct WlWave5Job {
    struct WlWave5State *owner;
    WlWave5Instance *instance;
    unsigned pool_slot;
    uint8_t *raw;             /* borrowed from w->raw_pool[pool_slot] */
    uint64_t raw_off[3];
    uint64_t raw_len[3];
    uint64_t unpacked_len[3];
    uint32_t expected_crc[3];
    bool transported;
    unsigned num_planes;
    unsigned packing, justified, endian;
    bool interleaved, nv21;
    unsigned src_strides[3], rows[3], samples[3];
    unsigned strides[3], source_index, nal_type;
    unsigned main_surface;
    uint64_t output, pts;
    unsigned capacity, input_bytes, output_bus;
    uint32_t input_crc, output_crc;
    GByteArray *encoded;
    int64_t snapshot_us, encode_us;
    bool done, valid;
} WlWave5Job;

typedef struct WlWave5State {
    NikonZ9State *board;
    uint32_t regs[0x2000 / 4], pending, interrupt_mask;
    bool booted, sleeping, busy, lossless;
    uint32_t dec_busy_mask;
    unsigned last_command, instances, fio_address;
    uint32_t fio_data, fio_words[18];
    uint64_t writes, reads, commands, completions, rejections, resets;
    uint32_t external_reset_held;
    uint64_t external_resets;
    uint64_t boot_bytes, input_bytes, output_bytes;
    uint64_t boot_physical;
    uint32_t boot_crc, input_crc, output_crc;
    const char *boot_rejection, *source_rejection;
    WlWave5Instance instance[WL_W5_INSTANCES];
    WlWave5Job *job;
    WlWave5Job *worker_job;
    uint8_t *raw_pool[2];
    size_t raw_pool_cap[2];
    uint8_t *yuv_pool[2];
    size_t yuv_pool_cap[2];
    uint8_t *dec_tmp_buf;
    size_t dec_tmp_cap;
    /* Worker-private transient unpacked P010LE/NV12 frame cache (not in VMState;
     * validated via exact byte-for-byte memcmp on live guest-RAM job->raw,
     * freed in wave5_drain_and_cleanup after worker thread join). */
    uint8_t *enc_cache_raw;
    size_t enc_cache_raw_cap, enc_cache_raw_len;
    uint64_t enc_cache_raw_len0;
    uint8_t *enc_cache_yuv;
    size_t enc_cache_yuv_cap;
    uint32_t enc_cache_crc[2];
    unsigned enc_cache_src_strides[2];
    unsigned enc_cache_w, enc_cache_h, enc_cache_depth, enc_cache_packing;
    unsigned enc_cache_endian, enc_cache_justified;
    bool enc_cache_valid, enc_cache_transported, enc_cache_nv21, enc_cache_interleaved;
    uint64_t enc_cache_hits, enc_cache_misses;
    unsigned pool_idx;
    QemuMutex lock;
    QemuCond worker_cond;
    QemuThread worker_thread;
    bool worker_started, worker_stop;
    unsigned threads_requested, threads_effective;
    uint64_t encode_frames, encode_total_us, encode_last_us, snapshot_total_us;
    uint64_t decode_frames, decode_total_us, decode_last_us, decode_bh_completions;
    const char *last_encode_backend;
    const char *last_decode_backend;
    QEMUTimer *timer;
    QEMUBH *done_bh;
    qemu_irq irq;
} WlWave5State;

static const uint16_t wave5_fio_offsets[] = {
    0x88f0,0x88f4,0xfe10,0xfe14,0x8e10,0x8e14,0x9e10,0x9e14,
    0xfe0c,0xfec0,0xfee0,0xfea0,0xfea4,0xfea8,0xfeac,0xff00,
    0xfe64,0xfe6c
};

static bool wave5_bus_stopped(WlWave5State *w)
{
    return w->fio_words[0] || w->fio_words[2] || w->fio_words[4] || w->fio_words[6];
}

static bool wave5_fio(WlWave5State *w,uint32_t control)
{
    if (control&~0x1ffffU) { return false; }
    unsigned address=control&0xffff,index;
    for (index=0;index<G_N_ELEMENTS(wave5_fio_offsets);index++) {
        if (wave5_fio_offsets[index]==address) { break; }
    }
    if (index==G_N_ELEMENTS(wave5_fio_offsets)) { return false; }
    uint32_t value=w->regs[WL_W5_REG(0x24)];
    bool status=index==1 || index==3 || index==5 || index==7;
    if (control&0x10000) {
        /* Original INIT40e53eb8 posts both SRAM-side configuration words
         * before the core-start request. These retain configuration only;
         * they cannot release or complete any microcode work. */
        if ((w->busy && index>=8) || ((index==16 || index==17) && value&~15U)) { return false; }
        if (status || (index==0 && value!=0 && value!=0x100) ||
            (index==2 && value!=0 && value!=7 && value!=255) ||
            ((index==4 || index==6) && value!=0 && value!=7)) { return false; }
        w->fio_words[index]=value;
    } else if (status) {
        bool held=w->fio_words[index-1]!=0;
        /* Existing accepted DMA drains before the bus-stop status becomes
         * idle. An unretired result/IRQ is still separately reset-protected. */
        if (!held || w->busy) { value=0; }
        else if (index==3 && w->fio_words[2]==255) { value=0; }
        else { value=0x3f; } /* pinned Nikon VDI compares exactly 0x3f */
        w->regs[WL_W5_REG(0x24)]=value;
    } else { w->regs[WL_W5_REG(0x24)]=w->fio_words[index]; }
    w->fio_address=address;w->regs[WL_W5_REG(0x20)]=control|0x80000000;
    return true;
}

static bool wave5_address(NikonZ9State *s, uint64_t address, uint64_t bytes, uint64_t *physical)
{
    if (!bytes || bytes > 256 * MiB) { return false; }
    /* Original VDI supplies the AXI address high word through FIO FEC0.
     * Apply it consistently to code, source and bitstream reservations;
     * otherwise a native low address can refer to an unrelated lab bank. */
    if (s->wave5 && s->wave5->fio_words[9]) {
        uint64_t extended=((uint64_t)s->wave5->fio_words[9]<<32)|address;
        if (!dma_ram_range(s,extended,bytes)) { return false; }
        *physical=extended;return true;
    }
    if (address>=UINT64_C(0x40000000) && address<UINT64_C(0x60000000)) {
        /* Declared virtual 32-bit AXI aperture, independently checked
         * against actual work RAM. Physical EXPEED master16 is unmeasured. */
        uint64_t mapped=UINT64_C(0xa00000000)+address-UINT64_C(0x40000000);
        if (address+bytes>UINT64_C(0x60000000) || !dma_ram_range(s,mapped,bytes)) { return false; }
        *physical=mapped;return true;
    }
    /* The explicit lab bus aperture overlaps low physical firmware RAM.
     * Resolve encoded DMA addresses first, rather than silently reading or
     * writing another RAM region at the same numerical 32-bit address. */
    if (raw_pipeline_address(s,address,bytes,physical) && dma_ram_range(s,*physical,bytes)) { return true; }
    if (address>=UINT64_C(0xa00000000) && dma_ram_range(s,address,bytes)) { *physical=address;return true; }
    return false;
}

static bool wave5_code_address(WlWave5State *w,uint32_t address,uint64_t bytes,uint64_t *physical)
{
    uint32_t high=w->fio_words[9]; /* FEC0: original VDI program extension */
    if (high) {
        uint64_t extended=((uint64_t)high<<32)|address;
        if (!bytes || bytes>4*MiB || !dma_ram_range(w->board,extended,bytes)) { return false; }
        *physical=extended;return true;
    }
    return wave5_address(w->board,address,bytes,physical);
}

static void wave5_irq_update(WlWave5State *w)
{
    bool asserted=(w->pending&w->interrupt_mask)!=0;
    w->regs[WL_W5_REG(0x30)]=w->pending;
    w->regs[WL_W5_REG(0x44)]=w->pending != 0;
    w->regs[WL_W5_REG(0x4c)]=w->pending;
    /* Original ZR ISR reads the shared controller before the VPU reason.
     * Only completed, enabled VPU work owns aggregate bit0. */
    w->board->video_processing_global[3]=
        (w->board->video_processing_global[3]&~1U)|asserted;
    if (w->irq) { qemu_set_irq(w->irq,asserted); }
}

static inline uint32_t wave5_dec_bit(WlWave5State *w, WlWave5Instance *i)
{
    if (!w || !i || i < w->instance || i >= w->instance + WL_W5_INSTANCES) {
        return 0;
    }
    return 1U << (unsigned)(i - w->instance);
}

static void wave5_sync_busy(WlWave5State *w)
{
    bool active = (w->job != NULL) || (w->dec_busy_mask != 0);
    w->busy = active;
    if (w->board) {
        w->board->wave5_busy = active;
    }
    w->regs[WL_W5_REG(0x70)] = active ? 1 : 0;
}

static void wave5_complete(WlWave5State *w, unsigned reason)
{
    wave5_sync_busy(w);
    w->regs[WL_W5_REG(0x108)]=1;w->regs[WL_W5_REG(0x10c)]=0;
    unsigned instance=w->regs[WL_W5_REG(0x110)]&0xffff;
    if (instance<WL_W5_INSTANCES) {
        /* Native ISR retires per-instance bitmaps by read/modify/write.
         * Do not advertise an instance before its command has completed. */
        if (reason&((1U<<6)|(1U<<9))) { w->regs[WL_W5_REG(0x1fc)]|=1U<<instance; }
        if (reason&(1U<<8)) { w->regs[WL_W5_REG(0x1e8)]|=1U<<instance; }
        if (reason&(1U<<15)) { w->regs[WL_W5_REG(0x1e4)]|=1U<<instance; }
    }
    w->pending|=reason;w->completions++;wave5_irq_update(w);
}

static uint32_t wave5_virtual_tick(void)
{
    /* Recorded command latency on the lab virtual clock. These are not
     * vendor instruction counts or measured physical silicon timing. */
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)/256;
}

static bool wave5_report(WlWave5State *w,WlWave5Instance *i)
{
    if (!i->report_requested) { return true; }
    /* Original ZR40e3c810 reads RET1a8+100 into the four header lengths;
     * 402ff918 adds a four-byte prefix to each before copying AUD/VPS/SPS/PPS.
     * Zero-filled header reports formerly produced four-byte empty NALs.
     * Report actual output lengths in the guest-owned CREATE reservation.
     * Picture statistics remain unmodeled, not original ISP arithmetic. */
    uint8_t report[16]={0};
    for (unsigned n = 0; n < 4; n++) { stl_le_p(report + 4 * n, i->header_lengths[n]); }
    return i->work_capacity>=0x110 &&
        address_space_write(&address_space_memory,i->work_physical+0x100,
            MEMTXATTRS_UNSPECIFIED,report,sizeof(report))==MEMTX_OK;
}

static uint8_t *wave5_pool_ensure(uint8_t **buf, size_t *cap, size_t need)
{
    if (*cap < need) {
        size_t alloc = (need + 4095u) & ~(size_t)4095u;
        *buf = g_realloc(*buf, alloc);
        *cap = alloc;
    }
    return *buf;
}

static bool wave5_fastpath_enabled(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char *env = getenv("Z63_WAVE5_NO_FASTPATH");
        cached = (env && env[0] && strcmp(env, "0") != 0) ? 0 : 1;
    }
    return cached != 0;
}

static inline void wave5_copy_2plane_to_frame(AVFrame *f, const uint8_t *src_y,
                                              const uint8_t *src_uv,
                                              unsigned width, unsigned height,
                                              unsigned bpp)
{
    size_t row_bytes = (size_t)width * bpp;
    unsigned uv_rows = height / 2;
    if ((size_t)f->linesize[0] == row_bytes) {
        memcpy(f->data[0], src_y, row_bytes * height);
    } else {
        for (unsigned y = 0; y < height; y++) {
            memcpy(f->data[0] + (ptrdiff_t)y * f->linesize[0],
                   src_y + (size_t)y * row_bytes, row_bytes);
        }
    }
    if ((size_t)f->linesize[1] == row_bytes) {
        memcpy(f->data[1], src_uv, row_bytes * uv_rows);
    } else {
        for (unsigned y = 0; y < uv_rows; y++) {
            memcpy(f->data[1] + (ptrdiff_t)y * f->linesize[1],
                   src_uv + (size_t)y * row_bytes, row_bytes);
        }
    }
}

static inline void wave5_unpack_p010_be_row(uint16_t * restrict drow,
                                            const uint8_t * restrict sp,
                                            unsigned nsamp)
{
    unsigned x = 0;
    for (; x + 12 <= nsamp; x += 12, sp += 16) {
        uint32_t w0 = ldl_be_p(sp);
        uint32_t w1 = ldl_be_p(sp + 4);
        uint32_t w2 = ldl_be_p(sp + 8);
        uint32_t w3 = ldl_be_p(sp + 12);
        drow[x]      = (uint16_t)((w0 >> 16) & 0xffc0u);
        drow[x + 1]  = (uint16_t)((w0 >>  6) & 0xffc0u);
        drow[x + 2]  = (uint16_t)((w0 <<  4) & 0xffc0u);
        drow[x + 3]  = (uint16_t)((w1 >> 16) & 0xffc0u);
        drow[x + 4]  = (uint16_t)((w1 >>  6) & 0xffc0u);
        drow[x + 5]  = (uint16_t)((w1 <<  4) & 0xffc0u);
        drow[x + 6]  = (uint16_t)((w2 >> 16) & 0xffc0u);
        drow[x + 7]  = (uint16_t)((w2 >>  6) & 0xffc0u);
        drow[x + 8]  = (uint16_t)((w2 <<  4) & 0xffc0u);
        drow[x + 9]  = (uint16_t)((w3 >> 16) & 0xffc0u);
        drow[x + 10] = (uint16_t)((w3 >>  6) & 0xffc0u);
        drow[x + 11] = (uint16_t)((w3 <<  4) & 0xffc0u);
    }
    for (; x + 3 <= nsamp; x += 3, sp += 4) {
        uint32_t word = ldl_be_p(sp);
        drow[x]     = (uint16_t)((word >> 16) & 0xffc0u);
        drow[x + 1] = (uint16_t)((word >>  6) & 0xffc0u);
        drow[x + 2] = (uint16_t)((word <<  4) & 0xffc0u);
    }
    if (x < nsamp) {
        uint32_t word = ldl_be_p(sp);
        for (unsigned k = 0; x < nsamp; x++, k++) {
            drow[x] = (uint16_t)(((word >> (22 - k * 10)) & 0x3ffu) << 6);
        }
    }
}

static bool wave5_worker_unpack_and_encode(WlWave5State *w, WlWave5Job *job)
{
    WlWave5Instance *i = job->instance;
    unsigned bpp = i->depth > 8 ? 2u : 1u;
    size_t total = (size_t)i->width * i->height * bpp * 3 / 2;
    size_t y_bytes = (size_t)i->width * i->height * bpp;
    uint8_t *yuv = NULL;

    bool use_nvenc_2plane = (i->codec && i->codec->use_nvenc &&
                             job->interleaved && !job->nv21);
    bool no_crop = (i->codec && !i->codec->crop[0] && !i->codec->crop[1] &&
                    !i->codec->crop[2] && !i->codec->crop[3]);
    bool fast_p010 = (use_nvenc_2plane && no_crop && i->depth == 10 &&
                      job->packing == 2 && job->endian == 12 && job->justified &&
                      job->num_planes == 2 && job->rows[0] == i->height &&
                      job->rows[1] == i->height / 2 && job->samples[0] == i->width &&
                      job->samples[1] == i->width);
    bool fast_nv12 = (use_nvenc_2plane && no_crop && i->depth == 8 &&
                      job->packing == 0 && job->num_planes == 2 &&
                      job->rows[0] == i->height && job->rows[1] == i->height / 2 &&
                      job->samples[0] == i->width && job->samples[1] == i->width);

    /* Exact byte-verified live-RAM frame cache for 2-plane NVENC paths:
     * validates every byte of job->raw (the real guest-RAM snapshot for this
     * frame) before reusing the previously unpacked P010LE/NV12 planes, and
     * still encodes every single frame through NVENC GPU. */
    size_t raw_total = (job->num_planes == 2 && job->raw_off[0] == 0 &&
                        job->raw_off[1] == job->raw_len[0])
        ? (size_t)(job->raw_len[0] + job->raw_len[1]) : 0;
    if ((fast_p010 || fast_nv12) && wave5_fastpath_enabled() && raw_total > 0 &&
        w->enc_cache_valid && w->enc_cache_raw && w->enc_cache_yuv &&
        w->enc_cache_raw_len == raw_total &&
        w->enc_cache_raw_len0 == job->raw_len[0] &&
        w->enc_cache_src_strides[0] == job->src_strides[0] &&
        w->enc_cache_src_strides[1] == job->src_strides[1] &&
        w->enc_cache_w == i->width && w->enc_cache_h == i->height &&
        w->enc_cache_depth == i->depth && w->enc_cache_packing == job->packing &&
        w->enc_cache_endian == job->endian && w->enc_cache_justified == job->justified &&
        w->enc_cache_transported == job->transported &&
        w->enc_cache_interleaved == job->interleaved && w->enc_cache_nv21 == job->nv21 &&
        (!job->transported ||
         (w->enc_cache_crc[0] == job->expected_crc[0] &&
          w->enc_cache_crc[1] == job->expected_crc[1])) &&
        memcmp(w->enc_cache_raw, job->raw, raw_total) == 0) {
        AVFrame *f = i->codec->nv_frame;
        if (f && av_frame_make_writable(f) >= 0) {
            wave5_copy_2plane_to_frame(f, w->enc_cache_yuv,
                                       w->enc_cache_yuv + y_bytes,
                                       i->width, i->height, bpp);
            if (job->transported) {
                job->input_crc = job->expected_crc[0] ^ (job->expected_crc[1] * 2654435761u);
            } else {
                job->input_crc = (uint32_t)crc32(0, job->raw, (uInt)raw_total);
            }
            w->enc_cache_hits++;
            return wl_nvenc_submit_and_collect(i->codec, job->pts, job->encoded, &job->nal_type);
        }
    }

    const uint8_t *plane_src[3] = { NULL, NULL, NULL };
    if (job->transported) {
        size_t dec_total = 0;
        for (unsigned p = 0; p < job->num_planes; p++) {
            dec_total += (size_t)job->unpacked_len[p];
        }
        uint8_t *dec_base = wave5_pool_ensure(&w->dec_tmp_buf, &w->dec_tmp_cap, dec_total);
        size_t dec_off = 0;
        for (unsigned p = 0; p < job->num_planes; p++) {
            uLongf out_sz = (uLongf)job->unpacked_len[p];
            uint8_t *dst = dec_base + dec_off;
            if (uncompress(dst, &out_sz, job->raw + job->raw_off[p],
                           (uLong)job->raw_len[p]) != Z_OK ||
                out_sz != job->unpacked_len[p] ||
                (uint32_t)crc32(0, dst, out_sz) != job->expected_crc[p]) {
                return false;
            }
            plane_src[p] = dst;
            dec_off += (size_t)job->unpacked_len[p];
        }
    } else {
        for (unsigned p = 0; p < job->num_planes; p++) {
            plane_src[p] = job->raw + job->raw_off[p];
        }
    }

    /* Fast path A: 10-bit 3-in-32bit big-endian (0x332) -> 4x-unrolled unpack into NVENC P010LE AVFrame. */
    if (use_nvenc_2plane && i->depth == 10 && job->packing == 2 &&
        job->endian == 12 && job->justified) {
        AVFrame *f = i->codec->nv_frame;
        if (no_crop && f && av_frame_make_writable(f) >= 0) {
            if (fast_p010 && wave5_fastpath_enabled() && raw_total > 0) {
                uint8_t *cyuv = wave5_pool_ensure(&w->enc_cache_yuv, &w->enc_cache_yuv_cap, total);
                uint8_t *craw = wave5_pool_ensure(&w->enc_cache_raw, &w->enc_cache_raw_cap, raw_total);
                for (unsigned p = 0; p < 2; p++) {
                    const uint8_t *src_p = plane_src[p];
                    unsigned sstride = job->src_strides[p];
                    unsigned nrows = job->rows[p];
                    unsigned nsamp = job->samples[p];
                    uint16_t *dst_base = (uint16_t *)(cyuv + (p ? y_bytes : 0));
                    for (unsigned y = 0; y < nrows; y++) {
                        wave5_unpack_p010_be_row(dst_base + (size_t)y * i->width,
                                                 src_p + (size_t)y * sstride, nsamp);
                    }
                }
                wave5_copy_2plane_to_frame(f, cyuv, cyuv + y_bytes, i->width, i->height, 2u);
                memcpy(craw, job->raw, raw_total);
                w->enc_cache_raw_len = raw_total;
                w->enc_cache_raw_len0 = job->raw_len[0];
                w->enc_cache_src_strides[0] = job->src_strides[0];
                w->enc_cache_src_strides[1] = job->src_strides[1];
                w->enc_cache_crc[0] = job->expected_crc[0];
                w->enc_cache_crc[1] = job->expected_crc[1];
                w->enc_cache_w = i->width;
                w->enc_cache_h = i->height;
                w->enc_cache_depth = i->depth;
                w->enc_cache_packing = job->packing;
                w->enc_cache_endian = job->endian;
                w->enc_cache_justified = job->justified;
                w->enc_cache_transported = job->transported;
                w->enc_cache_interleaved = job->interleaved;
                w->enc_cache_nv21 = job->nv21;
                w->enc_cache_valid = true;
                w->enc_cache_misses++;
            } else {
                for (unsigned p = 0; p < 2; p++) {
                    const uint8_t *src_p = plane_src[p];
                    unsigned sstride = job->src_strides[p];
                    unsigned nrows = job->rows[p];
                    unsigned nsamp = job->samples[p];
                    for (unsigned y = 0; y < nrows; y++) {
                        wave5_unpack_p010_be_row(
                            (uint16_t *)(f->data[p] + (ptrdiff_t)y * f->linesize[p]),
                            src_p + (size_t)y * sstride, nsamp);
                    }
                }
            }
            if (job->transported) {
                job->input_crc = job->expected_crc[0] ^ (job->expected_crc[1] * 2654435761u);
            } else {
                job->input_crc = (uint32_t)crc32(0, job->raw,
                                                 (uInt)(job->raw_len[0] + job->raw_len[1]));
            }
            return wl_nvenc_submit_and_collect(i->codec, job->pts, job->encoded, &job->nal_type);
        }
        yuv = wave5_pool_ensure(&w->yuv_pool[job->pool_slot], &w->yuv_pool_cap[job->pool_slot], total);
        uint16_t *dst_y = (uint16_t *)yuv;
        uint16_t *dst_uv = (uint16_t *)(yuv + y_bytes);
        for (unsigned p = 0; p < 2; p++) {
            const uint8_t *src_p = plane_src[p];
            unsigned sstride = job->src_strides[p];
            unsigned nrows = job->rows[p];
            unsigned nsamp = job->samples[p];
            uint16_t *dst_base = (p == 0) ? dst_y : dst_uv;
            for (unsigned y = 0; y < nrows; y++) {
                const uint8_t *sp = src_p + (size_t)y * sstride;
                uint16_t *drow = dst_base + (size_t)y * i->width;
                unsigned x = 0;
                for (; x + 3 <= nsamp; x += 3, sp += 4) {
                    uint32_t word = ldl_be_p(sp);
                    drow[x]     = (uint16_t)(((word >> 22) & 0x3ffu) << 6);
                    drow[x + 1] = (uint16_t)(((word >> 12) & 0x3ffu) << 6);
                    drow[x + 2] = (uint16_t)(((word >>  2) & 0x3ffu) << 6);
                }
                if (x < nsamp) {
                    uint32_t word = ldl_be_p(sp);
                    for (unsigned k = 0; x < nsamp; x++, k++) {
                        drow[x] = (uint16_t)(((word >> (22 - k * 10)) & 0x3ffu) << 6);
                    }
                }
            }
        }
        job->input_crc = job->transported
            ? (job->expected_crc[0] ^ (job->expected_crc[1] * 2654435761u))
            : (uint32_t)crc32(0, yuv, total);
        return wl_nvenc_picture_2plane(i->codec, yuv, yuv + y_bytes,
                                       i->width * 2u, i->width * 2u,
                                       job->pts, job->encoded, &job->nal_type);
    }

    /* Fast path B: 8-bit NV12 (0x302 endian=12 or linear) -> direct into NVENC NV12 AVFrame. */
    if (use_nvenc_2plane && i->depth == 8 && job->packing == 0) {
        AVFrame *f = i->codec->nv_frame;
        if (no_crop && f && av_frame_make_writable(f) >= 0) {
            uint8_t *cyuv = (fast_nv12 && wave5_fastpath_enabled() && raw_total > 0)
                ? wave5_pool_ensure(&w->enc_cache_yuv, &w->enc_cache_yuv_cap, total) : NULL;
            for (unsigned p = 0; p < 2; p++) {
                const uint8_t *src_p = plane_src[p];
                unsigned sstride = job->src_strides[p];
                unsigned nrows = job->rows[p];
                unsigned nsamp = job->samples[p];
                for (unsigned y = 0; y < nrows; y++) {
                    const uint8_t *srow = src_p + (size_t)y * sstride;
                    uint8_t *drow = cyuv
                        ? (cyuv + (p ? y_bytes : 0) + (size_t)y * i->width)
                        : (f->data[p] + (ptrdiff_t)y * f->linesize[p]);
                    if (job->endian == 12) {
                        unsigned x = 0;
                        for (; x + 4 <= nsamp; x += 4) {
                            uint32_t v;
                            memcpy(&v, srow + x, 4);
                            v = __builtin_bswap32(v);
                            memcpy(drow + x, &v, 4);
                        }
                        for (; x < nsamp; x++) {
                            drow[x] = srow[x ^ 3u];
                        }
                    } else {
                        memcpy(drow, srow, nsamp);
                    }
                }
            }
            if (cyuv) {
                uint8_t *craw = wave5_pool_ensure(&w->enc_cache_raw, &w->enc_cache_raw_cap, raw_total);
                wave5_copy_2plane_to_frame(f, cyuv, cyuv + y_bytes, i->width, i->height, 1u);
                memcpy(craw, job->raw, raw_total);
                w->enc_cache_raw_len = raw_total;
                w->enc_cache_raw_len0 = job->raw_len[0];
                w->enc_cache_src_strides[0] = job->src_strides[0];
                w->enc_cache_src_strides[1] = job->src_strides[1];
                w->enc_cache_crc[0] = job->expected_crc[0];
                w->enc_cache_crc[1] = job->expected_crc[1];
                w->enc_cache_w = i->width;
                w->enc_cache_h = i->height;
                w->enc_cache_depth = i->depth;
                w->enc_cache_packing = job->packing;
                w->enc_cache_endian = job->endian;
                w->enc_cache_justified = job->justified;
                w->enc_cache_transported = job->transported;
                w->enc_cache_interleaved = job->interleaved;
                w->enc_cache_nv21 = job->nv21;
                w->enc_cache_valid = true;
                w->enc_cache_misses++;
            }
            if (job->transported) {
                job->input_crc = job->expected_crc[0] ^ (job->expected_crc[1] * 2654435761u);
            } else {
                job->input_crc = (uint32_t)crc32(0, job->raw,
                                                 (uInt)(job->raw_len[0] + job->raw_len[1]));
            }
            return wl_nvenc_submit_and_collect(i->codec, job->pts, job->encoded, &job->nal_type);
        }
        yuv = wave5_pool_ensure(&w->yuv_pool[job->pool_slot], &w->yuv_pool_cap[job->pool_slot], total);
        uint8_t *dst_y = yuv;
        uint8_t *dst_uv = yuv + y_bytes;
        for (unsigned p = 0; p < 2; p++) {
            const uint8_t *src_p = plane_src[p];
            unsigned sstride = job->src_strides[p];
            unsigned nrows = job->rows[p];
            unsigned nsamp = job->samples[p];
            uint8_t *dst_base = (p == 0) ? dst_y : dst_uv;
            for (unsigned y = 0; y < nrows; y++) {
                const uint8_t *srow = src_p + (size_t)y * sstride;
                uint8_t *drow = dst_base + (size_t)y * i->width;
                if (job->endian == 12) {
                    unsigned x = 0;
                    for (; x + 4 <= nsamp; x += 4) {
                        uint32_t v;
                        memcpy(&v, srow + x, 4);
                        v = __builtin_bswap32(v);
                        memcpy(drow + x, &v, 4);
                    }
                    for (; x < nsamp; x++) {
                        drow[x] = srow[x ^ 3u];
                    }
                } else {
                    memcpy(drow, srow, nsamp);
                }
            }
        }
        job->input_crc = job->transported
            ? (job->expected_crc[0] ^ (job->expected_crc[1] * 2654435761u))
            : (uint32_t)crc32(0, yuv, total);
        return wl_nvenc_picture_2plane(i->codec, yuv, yuv + y_bytes,
                                       i->width, i->width,
                                       job->pts, job->encoded, &job->nal_type);
    }

    /* General path: unpack into 3-plane I420 (for x264/x265 CPU or non-NV12 layouts). */
    yuv = wave5_pool_ensure(&w->yuv_pool[job->pool_slot], &w->yuv_pool_cap[job->pool_slot], total);
    uint64_t offsets[3] = {
        0,
        (uint64_t)i->width * i->height * bpp,
        (uint64_t)i->width * i->height * bpp * 5 / 4
    };
    for (unsigned p = 0; p < job->num_planes; p++) {
        const uint8_t *src_p = plane_src[p];
        unsigned sstride = job->src_strides[p];
        unsigned nrows = job->rows[p];
        unsigned nsamp = job->samples[p];
        for (unsigned y = 0; y < nrows; y++) {
            const uint8_t *row = src_p + (size_t)y * sstride;
            if (!job->packing && (!job->interleaved || p == 0) && job->endian != 12) {
                memcpy(yuv + offsets[p] + (size_t)y * job->strides[p], row, nsamp);
                continue;
            }
            for (unsigned x = 0; x < nsamp; x++) {
                unsigned value;
                if (!job->packing) {
                    value = row[job->endian == 12 ? (x ^ 3u) : x];
                } else if (job->packing == 1) {
                    value = job->endian == 12 ? lduw_be_p(row + ((x * 2) ^ 2u)) : lduw_le_p(row + x * 2);
                    value = job->justified ? value >> 6 : value & 1023;
                } else {
                    uint32_t word = job->endian == 12 ? ldl_be_p(row + (x / 3) * 4) : ldl_le_p(row + (x / 3) * 4);
                    unsigned shift = job->justified ? 22 - (x % 3) * 10 : (x % 3) * 10;
                    value = (word >> shift) & 1023;
                }
                unsigned dest = p, index = x;
                if (job->interleaved && p == 1) {
                    dest = ((x & 1) ^ job->nv21) ? 2 : 1;
                    index = x / 2;
                }
                uint8_t *out = yuv + offsets[dest] + (size_t)y * job->strides[dest] + index * bpp;
                if (bpp == 2) { stw_le_p(out, value); } else { *out = value; }
            }
        }
    }
    job->input_crc = (uint32_t)crc32(0, yuv, total);
    uint8_t *planes[3] = { yuv, yuv + offsets[1], yuv + offsets[2] };
    return wl_hevc_picture(i->codec, planes, job->strides, job->pts, job->encoded, &job->nal_type);
}

static void *wave5_worker_loop(void *opaque)
{
    WlWave5State *w=opaque;
    qemu_mutex_lock(&w->lock);
    for (;;) {
        while (!w->worker_job && !w->worker_stop) {
            qemu_cond_wait(&w->worker_cond, &w->lock);
        }
        if (w->worker_stop && !w->worker_job) { break; }
        WlWave5Job *job=w->worker_job;
        w->worker_job=NULL;
        qemu_mutex_unlock(&w->lock);

        int64_t t0=g_get_monotonic_time();
        bool valid=wave5_worker_unpack_and_encode(w, job);
        uint32_t out_crc=(valid && job->encoded->len) ? (uint32_t)crc32(0, job->encoded->data, job->encoded->len) : 0;
        int64_t dt=g_get_monotonic_time()-t0;

        qemu_mutex_lock(&w->lock);
        job->output_crc=out_crc;
        job->encode_us=dt>0 ? dt : 1;
        job->valid=valid;job->done=true;
        QEMUBH *bh=w->done_bh;
        qemu_mutex_unlock(&w->lock);
        if (bh) {
            qemu_bh_schedule(bh);
        }
        qemu_mutex_lock(&w->lock);
    }
    qemu_mutex_unlock(&w->lock);
    return NULL;
}

static void wave5_ensure_worker(WlWave5State *w)
{
    if (!w->worker_started) {
        w->worker_stop=false;
        w->worker_started=true;
        qemu_thread_create(&w->worker_thread,"wl-hevc-pool",wave5_worker_loop,w,QEMU_THREAD_JOINABLE);
    }
}

static void wave5_shutdown_worker(WlWave5State *w)
{
    if (!w || !w->worker_started) {
        return;
    }
    qemu_mutex_lock(&w->lock);
    w->worker_stop=true;
    qemu_cond_signal(&w->worker_cond);
    qemu_mutex_unlock(&w->lock);
    qemu_thread_join(&w->worker_thread);
    w->worker_started=false;
    w->worker_stop=false;
}

static void wave5_finish_job(WlWave5State *w)
{
    WlWave5Job *job=w->job;
    if (!job) { return; }
    qemu_mutex_lock(&w->lock);
    bool done = job->done;
    qemu_mutex_unlock(&w->lock);
    if (!done) { return; }

    int64_t bh_t0=g_get_monotonic_time();
    WlWave5Instance *i=job->instance;
    bool success=job->valid && job->encoded->len && job->encoded->len<=job->capacity &&
        dma_ram_range(w->board,job->output,job->capacity) &&
        address_space_write(&address_space_memory,job->output,MEMTXATTRS_UNSPECIFIED,
                            job->encoded->data,job->encoded->len)==MEMTX_OK;
    if (success && !wave5_report(w,i)) { success=false; }
    if (success) {
        i->bytes=job->encoded->len;i->output=job->output;i->nal_type=job->nal_type;
        i->source_index=job->source_index;i->output_bus=job->output_bus;i->result=true;i->result_failed=false;i->result_err=0;i->pictures++;
        i->main_surface=job->main_surface;
        i->recon_index=(i->pictures-1)%2;i->complete_tick=wave5_virtual_tick();
        if (i->ring && i->ring_capacity) { i->ring_written=(unsigned)((i->output_bus-i->ring_bus+i->bytes)%i->ring_capacity); }
        w->input_bytes+=job->input_bytes;w->output_bytes+=i->bytes;w->input_crc=job->input_crc;
        w->output_crc=job->output_crc;
        w->encode_frames++;
        w->encode_total_us+=(uint64_t)job->encode_us;
        w->encode_last_us=(uint64_t)job->encode_us;
        w->snapshot_total_us+=(uint64_t)job->snapshot_us;
        int64_t bh_dt=g_get_monotonic_time()-bh_t0;
        int64_t total_bql_us=job->snapshot_us + (bh_dt>0 ? bh_dt : 0);
        fprintf(stderr,"Z63_WAVE5_PERF frame=%" PRIu64 " backend=%s threads=%u snap_us=%" PRIu64 " enc_us=%" PRIu64 " bytes=%u bql_us=%" PRIu64 "\n",
            w->encode_frames,(i->codec && i->codec->backend_name) ? i->codec->backend_name : "unknown",
            w->threads_effective,(uint64_t)job->snapshot_us,(uint64_t)job->encode_us,i->bytes,(uint64_t)total_bql_us);
        w->job=NULL;
        w->regs[WL_W5_REG(0x1e0)]=1;
        wave5_complete(w,1U<<8);
    } else {
        /* An actual encoder error or overflow is a failed command, never a
         * zero-byte successful picture. Publish an explicit failure result
         * and completion IRQ so firmware GET_RESULT converges instead of
         * hanging permanently. */
        i->bytes=0;i->output=job->output;i->output_bus=job->output_bus;
        i->source_index=job->source_index;i->nal_type=0;i->recon_index=-1;
        i->complete_tick=wave5_virtual_tick();i->main_surface=0;
        i->result=true;i->result_failed=true;i->result_err=0x100;
        video_main_release(w->board,job->main_surface);
        w->job=NULL;
        w->rejections++;
        w->regs[WL_W5_REG(0x1e0)]=1;
        wave5_complete(w,1U<<8);
    }
    g_byte_array_unref(job->encoded);g_free(job);
}

static void wave5_done_bh(void *opaque)
{
    wave5_finish_job((WlWave5State *)opaque);
}

static void wave5_tick(void *opaque)
{
    WlWave5State *w=opaque;
    if (!w->job) { return; }
    wave5_finish_job(w);
}

static bool wave5_snapshot(WlWave5State *w,WlWave5Instance *i,WlWave5Job *job)
{
    int64_t snap_t0=g_get_monotonic_time();
    w->source_rejection="unsupported source format";
    uint32_t format=w->regs[WL_W5_REG(0x158)];
    unsigned packing=(format>>3)&3,justified=(format>>5)&1,layout=format&7;
    unsigned endian=(format>>6)&15;
    if (format&~0x3ffU || packing==3 || layout>3 || (endian!=0 && endian!=15 && endian!=12) ||
        (i->depth==10 && packing==0) || (i->depth==8 && packing!=0)) { return false; }
    unsigned sy=w->regs[WL_W5_REG(0x154)]>>16,sc=w->regs[WL_W5_REG(0x154)]&0xffff;
    unsigned bpp=i->depth>8 ? 2 : 1;
    bool interleaved=layout&2,nv21=layout&1;
    unsigned num_planes=interleaved ? 2u : 3u;
    uint64_t addresses[3]={0},sizes[3]={0};
    unsigned rows[3]={i->height,i->height/2,i->height/2};
    unsigned samples[3]={i->width,interleaved ? i->width : i->width/2,i->width/2};
    unsigned strides[3]={sy,sc,sc};
    unsigned main_token=0;
    w->source_rejection="registered source pair is unavailable or changed";
    int main_mapping=video_main_resolve(w->board,w->regs[WL_W5_REG(0x148)],
        w->regs[WL_W5_REG(0x14c)],i->width,i->height,
        i->width-i->crop[0]-i->crop[2],i->height-i->crop[1]-i->crop[3],
        sy,sc,format,addresses,&main_token);
    if (main_mapping<0) { return false; }
    /* The registered hardware reader changes byte lanes; the actual stored
     * packet retains the producer's format. Direct RAM uses command endian. */
    if (main_mapping) {
        endian=(w->board->video_main->surface[main_token-1].source_format>>6)&15;
    }
    w->source_rejection="source stride, DMA span or output/work overlap";
    for (unsigned p=0;p<num_planes;p++) {
        unsigned minrow=packing==2 ? (samples[p]+2)/3*4 : samples[p]*bpp;
        sizes[p]=(uint64_t)strides[p]*rows[p];
        uint64_t physical_size=main_mapping?video_main_physical_bytes(w->board,main_token,p):sizes[p];
        if (strides[p]<minrow || strides[p]>32768 || (endian==12 && (strides[p]&3)) ||
            (!main_mapping && !wave5_address(w->board,w->regs[WL_W5_REG(0x148+p*4)],sizes[p],&addresses[p])) ||
            !dma_ram_range(w->board,addresses[p],physical_size) ||
            graphics_spans_overlap(addresses[p],physical_size,i->work_physical,i->work_capacity) ||
            graphics_spans_overlap(addresses[p],physical_size,job->output,job->capacity)) { return false; }
        for (unsigned q=0;q<p;q++) {
            uint64_t other_size=main_mapping?video_main_physical_bytes(w->board,main_token,q):sizes[q];
            if (graphics_spans_overlap(addresses[p],physical_size,addresses[q],other_size)) {
                w->source_rejection="source planes overlap";return false;
            }
        }
    }
    uint64_t total=(uint64_t)i->width*i->height*bpp*3/2;
    if (total>128*MiB) { w->source_rejection="source exceeds copy bound";return false; }

    /* Populate job metadata; defer heavy decompression, unpack & crc32 to worker thread. */
    job->input_bytes=total;
    job->strides[0]=i->width*bpp;job->strides[1]=job->strides[2]=i->width/2*bpp;
    job->num_planes=num_planes;
    job->packing=packing;job->justified=justified;job->endian=endian;
    job->interleaved=interleaved;job->nv21=nv21;
    for (unsigned p=0;p<3;p++) {
        job->src_strides[p]=strides[p];
        job->rows[p]=rows[p];
        job->samples[p]=samples[p];
    }

    unsigned slot=w->pool_idx & 1u;
    w->pool_idx ^= 1u;
    job->pool_slot=slot;

    bool is_transported=(main_mapping && w->board->video_main->surface[main_token-1].transported);
    job->transported=is_transported;
    if (is_transported) {
        const WlMainSurface *f=&w->board->video_main->surface[main_token-1];
        uint64_t raw_total=0;
        w->source_rejection="compact source header, generation or payload integrity";
        for (unsigned p=0;p<num_planes;p++) {
            uint8_t h[WL_MAIN_HEADER];
            if (address_space_read(&address_space_memory,f->physical[p],MEMTXATTRS_UNSPECIFIED,h,sizeof(h))!=MEMTX_OK ||
                memcmp(h,"WLUV0001",8) || ldl_le_p(h+8)!=1 || ldl_le_p(h+12)!=p ||
                ldl_le_p(h+16)!=f->width || ldl_le_p(h+20)!=f->height || ldl_le_p(h+24)!=f->storage_height ||
                ldl_le_p(h+28)!=f->stride || ldl_le_p(h+32)!=f->source_format ||
                (uint64_t)ldl_le_p(h+36)+WL_MAIN_HEADER!=f->stored[p] ||
                ldq_le_p(h+40)!=f->bytes[p] || ldq_le_p(h+48)!=f->epoch ||
                (uint32_t)ldl_le_p(h+60)!=crc32(0,h,60)) { return false; }
            uint64_t plen=f->stored[p]-WL_MAIN_HEADER;
            job->raw_off[p]=raw_total;
            job->raw_len[p]=plen;
            job->unpacked_len[p]=f->bytes[p];
            job->expected_crc[p]=(uint32_t)ldl_le_p(h+56);
            raw_total+=plen;
        }
        if (raw_total>128*MiB) { w->source_rejection="source exceeds copy bound";return false; }
        job->raw=wave5_pool_ensure(&w->raw_pool[slot],&w->raw_pool_cap[slot],(size_t)raw_total);
        w->source_rejection="source RAM read failed";
        for (unsigned p=0;p<num_planes;p++) {
            if (address_space_read(&address_space_memory,f->physical[p]+WL_MAIN_HEADER,
                    MEMTXATTRS_UNSPECIFIED,job->raw+job->raw_off[p],job->raw_len[p])!=MEMTX_OK) {
                return false;
            }
        }
    } else {
        uint64_t raw_total=0;
        for (unsigned p=0;p<num_planes;p++) {
            job->raw_off[p]=raw_total;
            job->raw_len[p]=sizes[p];
            raw_total+=sizes[p];
        }
        if (raw_total>128*MiB) { w->source_rejection="source exceeds copy bound";return false; }
        job->raw=wave5_pool_ensure(&w->raw_pool[slot],&w->raw_pool_cap[slot],(size_t)raw_total);
        w->source_rejection="source RAM read failed";
        for (unsigned p=0;p<num_planes;p++) {
            if (address_space_read(&address_space_memory,addresses[p],
                    MEMTXATTRS_UNSPECIFIED,job->raw+job->raw_off[p],sizes[p])!=MEMTX_OK) {
                return false;
            }
        }
    }

    video_main_acquire(w->board,main_token);job->main_surface=main_token;
    int64_t snap_dt=g_get_monotonic_time()-snap_t0;
    job->snapshot_us=snap_dt>0 ? snap_dt : 1;
    w->source_rejection=NULL;
    return true;
}

/* Functional real-data decoder adapter. Opaque compressed reference reservations
 * live in libavcodec; only explicitly registered linear outputs receive pixels. */
static bool wave5_decode_feed(WlWave5State *w,WlWave5Instance *i)
{
    WlVideoDecode *d=i->decoder;uint32_t rd=i->decode_rd,wr=d->write_bus;
    uint64_t end=(uint64_t)i->ring_bus+i->ring_capacity;
    if(rd<i->ring_bus || rd>=end || wr<i->ring_bus || wr>end) { return false; }
    if(rd==wr || !g_queue_is_empty(&d->frames)) { return true; }
    unsigned available=wr>=rd?wr-rd:end-rd+wr-i->ring_bus;
    unsigned bytes=MIN(available,4*MiB),first=MIN(bytes,(unsigned)(end-rd));
    uint8_t *data=g_malloc(bytes);
    bool ok=address_space_read(&address_space_memory,i->ring_physical+rd-i->ring_bus,MEMTXATTRS_UNSPECIFIED,data,first)==MEMTX_OK;
    if(ok && first<bytes) { ok=address_space_read(&address_space_memory,i->ring_physical,MEMTXATTRS_UNSPECIFIED,data+first,bytes-first)==MEMTX_OK; }
    unsigned consumed=0;
    if(ok) { ok=wl_video_dec_feed(d,data,bytes,&consumed); }
    g_free(data);if(!ok) { return false; }
    i->decode_rd=i->ring_bus+(rd-i->ring_bus+consumed)%i->ring_capacity;
    w->input_bytes+=consumed;
    return true;
}
static bool wave5_decode_buffers(WlWave5State *w,WlWave5Instance *i)
{
    uint32_t *r=w->regs,info=r[WL_W5_REG(0x118)],range=r[WL_W5_REG(0x120)];
    unsigned start=(range>>8)&0xff,last=range&0xff,stride=info&0xffff;
    unsigned linear=(info>>28)&1;
    unsigned fmt10=(info>>20)&7;
    if(!i->configured || start>last || last>=32 || last-start>=8 ||
        (i->depth==8 && ((info>>20)&3)) || (info&(1U<<19)) || stride<i->width || stride>32768 || (stride&1)) { return false; }
    WlVideoDecBuffer staged[8]={0};
    for(unsigned n=0;n<=last-start;n++) {
        WlVideoDecBuffer *b=&staged[n];b->stride=stride;b->fmt10=fmt10;
        b->interleaved=(info>>16)&1;b->nv21=(info>>17)&1;
        unsigned offsets[3]={0x134+n*16,0x138+n*16,0x13c+n*16};
        uint64_t sizes[3]={(uint64_t)stride*i->height,(uint64_t)(b->interleaved?stride:stride/2)*(i->height/2),(uint64_t)(stride/2)*(i->height/2)};
        unsigned count=linear?(b->interleaved?2:3):2;
        for(unsigned p=0;p<count;p++) {
            uint64_t bytes=linear?sizes[p]:32;
            if(!wave5_address(w->board,r[WL_W5_REG(offsets[p])],bytes,&b->plane[p]) ||
                graphics_spans_overlap(b->plane[p],bytes,i->work_physical,i->work_capacity) ||
                graphics_spans_overlap(b->plane[p],bytes,i->ring_physical,i->ring_capacity)) { return false; }
            if(linear) { for(unsigned q=0;q<p;q++) { if(graphics_spans_overlap(b->plane[p],bytes,b->plane[q],sizes[q])) { return false; } } }
        }
        b->set=true;
    }
    for(unsigned n=0;n<=last-start;n++) { i->decoder->buffers[linear][start+n]=staged[n]; }
    i->buffers=true;
    fprintf(stderr,"Z63_MOV_WAVE5_DEC_FB linear=%u start=%u last=%u stride=%u info=%08x\n",linear,start,last,stride,info);
    return true;
}
/* Linear display storage and the opaque compressed reservation remain
 * paired until the guest releases that displayed picture. */
static bool wave5_decode_slots(WlVideoDecode *d,unsigned *linear,unsigned *reference)
{
    unsigned idx=0;uint32_t held=0;bool has_references=false;
    while(idx<32 && (!d->buffers[1][idx].set || (d->display_flags&(1U<<idx)))) { idx++; }
    if(idx==32) { return false; }
    for(unsigned n=0;n<32;n++) {
        has_references|=d->buffers[0][n].set;
        if(d->reference_bound[n] && (d->display_flags&(1U<<n))) { held|=1U<<d->reference_for_linear[n]; }
    }
    unsigned ref=0;
    if(has_references) {
        while(ref<32 && (!d->buffers[0][ref].set || (held&(1U<<ref)))) { ref++; }
        if(ref==32) { return false; }
    }
    *linear=idx;*reference=has_references?ref:UINT_MAX;return true;
}
static bool wave5_decode_commit_frame(WlWave5State *w, WlWave5Instance *i, AVFrame *f)
{
    WlVideoDecode *d = i->decoder;
    if (!f) {
        if (!d->drained) { return false; }
        d->output_index = UINT_MAX; d->output_poc = -1;
        d->output_bytes = 0; d->output_type = 0;
        d->picture_result = true;
        return true;
    }
    unsigned idx, reference;
    if (!wave5_decode_slots(d, &idx, &reference)) {
        av_frame_free(&f);
        return false;
    }
    WlVideoDecBuffer *b = &d->buffers[1][idx];
    unsigned fw = (unsigned)f->width;
    unsigned fh = (unsigned)f->height;
    if (fw < 2 || fh < 2 || ((fw | fh) & 1) || fw > i->width || fh > i->height) {
        fprintf(stderr, "Z63_WAVE5_DEC: midstream resolution %ux%u incompatible with buffer %ux%u\n",
                fw, fh, i->width, i->height);
        av_frame_free(&f);
        return false;
    }
    if (fw != d->width || fh != d->height) {
        d->width = fw;
        d->height = fh;
    }
    uint32_t crc = crc32(0, 0, 0);
    unsigned total = 0;
    bool is_p010 = (f->format == AV_PIX_FMT_P010LE);
    bool is_nv12 = (f->format == AV_PIX_FMT_NV12);
    bool is10 = (f->format == AV_PIX_FMT_YUV420P10LE || is_p010);
    bool pack32 = is10 && ((b->fmt10 & 4) != 0);
    bool pack16 = is10 && !pack32 && (b->stride >= fw * 2);
    bool msb10 = (b->fmt10 & 2) != 0;
    for (unsigned p = 0; p < (b->interleaved ? 2 : 3); p++) {
        unsigned rows = p ? fh / 2 : fh;
        unsigned width = p ? fw / 2 : fw;
        unsigned nsamp = (b->interleaved && p) ? width * 2 : width;
        unsigned bytes = pack32 ? ((nsamp + 2) / 3) * 4 : (pack16 ? nsamp * 2 : nsamp);
        unsigned stride = (p && !b->interleaved) ? b->stride / 2 : b->stride;
        if (bytes > stride) { bytes = stride; }
        uint8_t *row = g_malloc0(bytes);
        for (unsigned y = 0; y < rows; y++) {
            if (!is10) {
                if (is_nv12) {
                    if (p == 0) {
                        memcpy(row, f->data[0] + (ptrdiff_t)y * f->linesize[0], width);
                    } else if (b->interleaved) {
                        const uint8_t *src_uv = f->data[1] + (ptrdiff_t)y * f->linesize[1];
                        if (!b->nv21) {
                            memcpy(row, src_uv, width * 2);
                        } else {
                            for (unsigned x = 0; x < width; x++) {
                                row[2 * x]     = src_uv[2 * x + 1];
                                row[2 * x + 1] = src_uv[2 * x];
                            }
                        }
                    } else {
                        const uint8_t *src_uv = f->data[1] + (ptrdiff_t)y * f->linesize[1];
                        unsigned ch = p - 1;
                        for (unsigned x = 0; x < width; x++) {
                            row[x] = src_uv[2 * x + ch];
                        }
                    }
                } else if (b->interleaved && p) {
                    for (unsigned x = 0; x < width; x++) {
                        row[2 * x + (b->nv21 ? 1 : 0)] = f->data[1][(ptrdiff_t)y * f->linesize[1] + x];
                        row[2 * x + (b->nv21 ? 0 : 1)] = f->data[2][(ptrdiff_t)y * f->linesize[2] + x];
                    }
                } else {
                    memcpy(row, f->data[p] + (ptrdiff_t)y * f->linesize[p], width);
                }
            } else {
                const uint16_t *s0 = (const uint16_t *)(f->data[is_p010 ? (p ? 1 : 0) : p] +
                                     (ptrdiff_t)y * f->linesize[is_p010 ? (p ? 1 : 0) : p]);
                const uint16_t *su = (const uint16_t *)(f->data[1] + (ptrdiff_t)y * f->linesize[1]);
                const uint16_t *sv = is_p010 ? NULL :
                                     (const uint16_t *)(f->data[2] + (ptrdiff_t)y * f->linesize[2]);
                if (pack32) {
                    memset(row, 0, bytes);
                    for (unsigned k = 0; k < nsamp; k++) {
                        uint32_t v;
                        if (is_p010) {
                            if (p == 0) {
                                v = (s0[k] >> 6) & 0x3ffu;
                            } else if (b->interleaved) {
                                unsigned cx = k >> 1;
                                unsigned ch = ((k & 1) ^ (b->nv21 ? 1u : 0u));
                                v = (su[cx * 2 + ch] >> 6) & 0x3ffu;
                            } else {
                                v = (su[k * 2 + (p - 1)] >> 6) & 0x3ffu;
                            }
                        } else if (b->interleaved && p) {
                            unsigned cx = k >> 1;
                            v = (((k & 1) ^ (b->nv21 ? 1u : 0u)) ? sv[cx] : su[cx]) & 0x3ffu;
                        } else {
                            v = s0[k] & 0x3ffu;
                        }
                        unsigned grp = k / 3, lane = k % 3;
                        if (grp * 4 + 4 <= bytes) {
                            uint32_t w32 = ldl_be_p(row + grp * 4);
                            unsigned shift = msb10 ? (22u - lane * 10u) : (lane * 10u);
                            w32 |= (v << shift);
                            stl_be_p(row + grp * 4, w32);
                        }
                    }
                } else if (pack16) {
                    if (is_p010 && msb10 && (p == 0 || (b->interleaved && !b->nv21)) && nsamp * 2 <= bytes) {
                        memcpy(row, s0, nsamp * 2);
                    } else {
                        for (unsigned k = 0; k < nsamp && k * 2 + 2 <= bytes; k++) {
                            uint16_t v;
                            if (is_p010) {
                                if (p == 0) {
                                    v = (s0[k] >> 6) & 0x3ffu;
                                } else if (b->interleaved) {
                                    unsigned cx = k >> 1;
                                    unsigned ch = ((k & 1) ^ (b->nv21 ? 1u : 0u));
                                    v = (su[cx * 2 + ch] >> 6) & 0x3ffu;
                                } else {
                                    v = (su[k * 2 + (p - 1)] >> 6) & 0x3ffu;
                                }
                            } else if (b->interleaved && p) {
                                unsigned cx = k >> 1;
                                v = (((k & 1) ^ (b->nv21 ? 1u : 0u)) ? sv[cx] : su[cx]) & 0x3ffu;
                            } else {
                                v = s0[k] & 0x3ffu;
                            }
                            stw_le_p(row + k * 2, msb10 ? (uint16_t)(v << 6) : v);
                        }
                    }
                } else {
                    for (unsigned k = 0; k < nsamp && k < bytes; k++) {
                        uint16_t v;
                        if (is_p010) {
                            if (p == 0) {
                                v = (s0[k] >> 6) & 0x3ffu;
                            } else if (b->interleaved) {
                                unsigned cx = k >> 1;
                                unsigned ch = ((k & 1) ^ (b->nv21 ? 1u : 0u));
                                v = (su[cx * 2 + ch] >> 6) & 0x3ffu;
                            } else {
                                v = (su[k * 2 + (p - 1)] >> 6) & 0x3ffu;
                            }
                        } else if (b->interleaved && p) {
                            unsigned cx = k >> 1;
                            v = (((k & 1) ^ (b->nv21 ? 1u : 0u)) ? sv[cx] : su[cx]) & 0x3ffu;
                        } else {
                            v = s0[k] & 0x3ffu;
                        }
                        row[k] = (uint8_t)(v >> 2);
                    }
                }
            }
            if (address_space_write(&address_space_memory, b->plane[p] + (uint64_t)y * stride,
                                    MEMTXATTRS_UNSPECIFIED, row, bytes) != MEMTX_OK) {
                g_free(row);
                av_frame_free(&f);
                return false;
            }
            crc = crc32(crc, row, bytes);
            total += bytes;
        }
        g_free(row);
    }
    d->reference_bound[idx] = reference != UINT_MAX;
    d->reference_for_linear[idx] = reference;
    d->output_index = idx;
    d->output_poc = f->pts == AV_NOPTS_VALUE ? -1 : f->pts;
    unsigned type = f->pict_type == AV_PICTURE_TYPE_I ? 1 : f->pict_type == AV_PICTURE_TYPE_P ? 2 : 4;
    unsigned nal = (f->flags & AV_FRAME_FLAG_KEY) ? (i->codec_mode == 0 ? 20 : 5) : 1;
    d->output_type = type | (nal << 4);
    d->output_bytes = total;
    d->output_crc = crc;
    d->display_flags |= 1U << idx;
    d->outputs++;
    d->buffer_epoch[idx] = d->outputs;
    d->picture_result = true;
    i->pictures++;
    i->bytes = total;
    w->output_bytes += total;
    w->output_crc = crc;
    av_frame_free(&f);
    fprintf(stderr, "Z63_MOV_WAVE5_DEC_PICTURE idx=%u poc=%d bytes=%u crc=%08x\n",
            idx, d->output_poc, total, crc);
    return true;
}

static void wave5_decode_schedule(WlVideoDecode *d)
{
    unsigned linear, reference;
    if (d->command_count && !d->picture_result && !d->inflight && !timer_pending(d->timer) &&
        wave5_decode_slots(d, &linear, &reference)) {
        timer_mod(d->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000000);
    }
}

/* Stage 2 (Worker thread, NO BQL): decode bitstream snapshot off main loop. */
static void *wave5_dec_worker_loop(void *opaque)
{
    WlVideoDecode *d = opaque;
    qemu_mutex_lock(&d->lock);
    for (;;) {
        while (!d->pending_job && !d->worker_stop) {
            qemu_cond_wait(&d->cond, &d->lock);
        }
        if (d->worker_stop && !d->pending_job) {
            break;
        }
        WlVideoDecJob *job = d->pending_job;
        d->pending_job = NULL;
        qemu_mutex_unlock(&d->lock);

        int64_t t0 = g_get_monotonic_time();
        bool ok = true;
        unsigned consumed = 0;
        if (job->bytes > 0 && g_queue_is_empty(&d->frames)) {
            ok = wl_video_dec_feed(d, job->bitstream, job->bytes, &consumed);
        }
        if (ok && g_queue_is_empty(&d->frames)) {
            if (job->stream_end) {
                ok = wl_video_dec_end(d);
            } else {
                ok = wl_video_dec_finish_packet(d);
            }
        }
        AVFrame *out_frame = NULL;
        if (ok && !g_queue_is_empty(&d->frames)) {
            out_frame = g_queue_pop_head(&d->frames);
        } else if (ok && !d->drained) {
            ok = false;
        }
        int64_t dt = g_get_monotonic_time() - t0;

        qemu_mutex_lock(&d->lock);
        job->consumed = consumed;
        job->frame = out_frame;
        job->decode_us = dt > 0 ? dt : 1;
        job->ok = ok;
        job->done = true;
        d->done_job = job;
        qemu_cond_broadcast(&d->idle_cond);
        if (d->done_bh) {
            qemu_bh_schedule(d->done_bh);
        }
    }
    qemu_mutex_unlock(&d->lock);
    return NULL;
}

static void wave5_dec_ensure_worker(WlVideoDecode *d)
{
    if (!d->worker_started) {
        d->worker_stop = false;
        d->worker_started = true;
        qemu_thread_create(&d->worker_thread, "wl-dec-worker",
                           wave5_dec_worker_loop, d, QEMU_THREAD_JOINABLE);
    }
}

/* Stage 3 (BQL): commit decoded frame to guest linear FB and raise IRQ. */
static void wave5_dec_done_bh(void *opaque)
{
    WlVideoDecode *d = opaque;
    WlWave5State *w = d->owner;
    WlWave5Instance *i = d->instance;

    qemu_mutex_lock(&d->lock);
    WlVideoDecJob *job = d->done_job;
    d->done_job = NULL;
    qemu_mutex_unlock(&d->lock);
    if (!job) {
        return;
    }

    g_free(job->bitstream);
    job->bitstream = NULL;
    if (job->consumed > 0) {
        i->decode_rd = i->ring_bus + (job->rd_start - i->ring_bus + job->consumed) % i->ring_capacity;
        w->input_bytes += job->consumed;
    }
    d->decode_total_us += (uint64_t)job->decode_us;
    d->decode_last_us = (uint64_t)job->decode_us;
    d->bh_completions++;
    w->decode_frames++;
    w->decode_total_us += (uint64_t)job->decode_us;
    w->decode_last_us = (uint64_t)job->decode_us;
    w->decode_bh_completions++;
    fprintf(stderr, "Z63_WAVE5_DEC_PERF frame=%" PRIu64 " backend=%s dec_us=%" PRIu64 " consumed=%u\n",
            w->decode_frames, d->backend_name ? d->backend_name : "unknown",
            (uint64_t)job->decode_us, job->consumed);

    bool ok = job->ok && wave5_decode_commit_frame(w, i, job->frame);
    if (!job->ok && job->frame) {
        av_frame_free(&job->frame);
    }
    g_free(job);

    qemu_mutex_lock(&d->lock);
    d->inflight = false;
    qemu_cond_broadcast(&d->idle_cond);
    qemu_mutex_unlock(&d->lock);

    w->dec_busy_mask &= ~wave5_dec_bit(w, i);
    if (!ok) {
        w->regs[WL_W5_REG(0x108)] = 0;
        w->regs[WL_W5_REG(0x10c)] = 0x100;
        wave5_sync_busy(w);
        w->rejections++;
        return;
    }
    i->complete_tick = wave5_virtual_tick();
    uint32_t selected = w->regs[WL_W5_REG(0x110)];
    w->regs[WL_W5_REG(0x110)] = d->command_instance;
    w->regs[WL_W5_REG(0x1e0)] = (d->command_count << 16) | 1;
    wave5_complete(w, 1U << 8);
    w->regs[WL_W5_REG(0x110)] = selected;
}

/* Stage 1 (BQL): snapshot bitstream bytes from guest ring and wake worker. */
static void wave5_decode_tick(void *opaque)
{
    WlVideoDecode *d = opaque;
    WlWave5State *w = d->owner;
    WlWave5Instance *i = d->instance;
    if (!d->command_count || d->picture_result || d->inflight) { return; }
    unsigned linear, reference;
    if (!wave5_decode_slots(d, &linear, &reference)) {
        /* Command is accepted but owns no writable destination yet. The
         * display-flag query can release a reservation without a fake frame. */
        w->dec_busy_mask &= ~wave5_dec_bit(w, i); wave5_sync_busy(w);
        w->regs[WL_W5_REG(0x108)] = 1; w->regs[WL_W5_REG(0x10c)] = 0;
        w->regs[WL_W5_REG(0x1e0)] = d->command_count << 16;
        fprintf(stderr, "Z63_MOV_WAVE5_DEC_WAIT display/reference reservation held\n");
        return;
    }
    WlVideoDecCommand c = d->commands[0];
    d->command_rd = c.rd; d->command_wr = c.wr; d->command_options = c.options;
    d->command_instance = c.instance; i->submit_tick = c.submitted;
    memmove(d->commands, d->commands + 1, (--d->command_count) * sizeof(*d->commands));
    d->command_pending = d->command_count != 0;

    if (!i->configured || !i->buffers || d->picture_result || i->sequence_result) {
        goto fail_cmd;
    }
    if (d->after_flush) {
        uint32_t rd_new = d->command_rd;
        if (rd_new < i->ring_bus || (uint64_t)rd_new >= (uint64_t)i->ring_bus + i->ring_capacity) {
            goto fail_cmd;
        }
        i->decode_rd = rd_new;
        d->after_flush = false;
    }
    d->write_bus = d->command_wr;
    d->stream_end |= (d->command_options & 2) != 0;

    WlVideoDecJob *job = g_new0(WlVideoDecJob, 1);
    job->rd_start = i->decode_rd;
    job->stream_end = d->stream_end;

    uint32_t rd = i->decode_rd, wr = d->write_bus;
    uint64_t end = (uint64_t)i->ring_bus + i->ring_capacity;
    if (rd < i->ring_bus || rd >= end || wr < i->ring_bus || wr > end) {
        g_free(job);
        goto fail_cmd;
    }
    if (rd != wr && g_queue_is_empty(&d->frames)) {
        unsigned available = wr >= rd ? wr - rd : (unsigned)(end - rd + wr - i->ring_bus);
        unsigned bytes = MIN(available, 4 * MiB);
        unsigned first = MIN(bytes, (unsigned)(end - rd));
        uint8_t *data = g_malloc(bytes);
        bool rd_ok = address_space_read(&address_space_memory, i->ring_physical + rd - i->ring_bus,
                                        MEMTXATTRS_UNSPECIFIED, data, first) == MEMTX_OK;
        if (rd_ok && first < bytes) {
            rd_ok = address_space_read(&address_space_memory, i->ring_physical,
                                       MEMTXATTRS_UNSPECIFIED, data + first, bytes - first) == MEMTX_OK;
        }
        if (!rd_ok) {
            g_free(data);
            g_free(job);
            goto fail_cmd;
        }
        job->bitstream = data;
        job->bytes = bytes;
    }

    w->dec_busy_mask |= wave5_dec_bit(w, i);
    wave5_sync_busy(w);
    wave5_dec_ensure_worker(d);
    qemu_mutex_lock(&d->lock);
    d->inflight = true;
    d->pending_job = job;
    qemu_cond_signal(&d->cond);
    qemu_mutex_unlock(&d->lock);
    return;

fail_cmd:
    w->dec_busy_mask &= ~wave5_dec_bit(w, i);
    w->regs[WL_W5_REG(0x108)] = 0; w->regs[WL_W5_REG(0x10c)] = 0x100;
    wave5_sync_busy(w); w->rejections++;
}
static bool wave5_decode_command(WlWave5State *w,WlWave5Instance *i,
                                         unsigned command,unsigned info,bool core_start)
{
    uint32_t *r=w->regs;unsigned mode=info>>16;
    if(!w->booted || core_start || (mode!=0 && mode!=2)) { return false; }
    if(command==8) {
        uint64_t work,stream;unsigned wb=r[WL_W5_REG(0x118)],sb=r[WL_W5_REG(0x120)];
        if(r[WL_W5_REG(0x13c)]>=WL_DEC_COMMAND_DEPTH || i->created || wb<0x110 || wb>4*MiB || !sb || sb>256*MiB ||
            !wave5_address(w->board,r[WL_W5_REG(0x114)],wb,&work) ||
            !wave5_address(w->board,r[WL_W5_REG(0x11c)],sb,&stream) ||
            graphics_spans_overlap(work,wb,stream,sb)) { return false; }
        unsigned gpu_mode=wl_wave5_resolve_gpu_mode(w->board->wave5_gpu_mode,w->board->wave5_gpu_explicit);
        i->decoder=wl_video_dec_open(mode,gpu_mode,w->board->wave5_threads_requested);if(!i->decoder) { return false; }
        w->last_decode_backend=i->decoder->backend_name;
        i->decoder->owner=w;i->decoder->instance=i;
        i->decoder->command_capacity=r[WL_W5_REG(0x13c)]+1;
        i->decoder->timer=timer_new_ns(QEMU_CLOCK_VIRTUAL,wave5_decode_tick,i->decoder);
        i->decoder->done_bh=qemu_bh_new(wave5_dec_done_bh,i->decoder);
        i->work_physical=work;i->work_bus=r[WL_W5_REG(0x114)];i->work_capacity=wb;
        i->ring=true;i->ring_bus=r[WL_W5_REG(0x11c)];i->ring_capacity=sb;i->ring_physical=stream;
        i->decode_rd=i->ring_bus;i->decoder->write_bus=i->ring_bus;i->codec_mode=mode;i->created=true;w->instances++;
        fprintf(stderr,"Z63_MOV_WAVE5_DEC_CREATE mode=%u ring=%08x bytes=%u option=%08x\n",mode,i->ring_bus,sb,r[WL_W5_REG(0x124)]);
        wave5_complete(w,1U<<3);
    } else if(!i->created || !i->decoder) { return false; }
    else if(command==0x8000) {
        uint32_t wr=r[WL_W5_REG(0x11c)];
        if(wr<i->ring_bus || (uint64_t)wr>(uint64_t)i->ring_bus+i->ring_capacity) { return false; }
        i->decoder->write_bus=wr;i->decoder->stream_end|=(r[WL_W5_REG(0x120)]&2)!=0;
        wave5_complete(w,0);
    } else if(command==0x40) {
        uint32_t rd=r[WL_W5_REG(0x118)],wr=r[WL_W5_REG(0x11c)];
        if(i->configured || rd!=i->decode_rd) { return false; }
        i->decoder->write_bus=wr;
        bool ok=wave5_decode_feed(w,i);WlVideoDecode *d=i->decoder;
        if(ok && (!d->width || !d->height || !d->depth)) { ok=wl_video_dec_finish_packet(d); }
        fprintf(stderr,"Z63_MOV_WAVE5_DEC_SEQUENCE ok=%d rd=%08x wr=%08x width=%u height=%u depth=%u frames=%u\n",ok,i->decode_rd,wr,d->width,d->height,d->depth,g_queue_get_length(&d->frames));
        if(!ok || !d->width || !d->height || (d->depth!=8 && d->depth!=10) || d->width>8192 || d->height>8192) { return false; }
        i->width=d->width;i->height=d->height;i->depth=d->depth;i->fps_n=d->fps_n;i->fps_d=d->fps_d;
        i->configured=true;i->sequence_result=true;r[WL_W5_REG(0x1e0)]=1;
        wave5_complete(w,1U<<6);
    } else if(command==0x80) {
        if(!wave5_decode_buffers(w,i)) { return false; }
        wave5_complete(w,0);
    } else if(command==0x100) {
        WlVideoDecode *d=i->decoder;
        if(d->command_count==d->command_capacity) {
            wave5_complete(w,0);r[WL_W5_REG(0x108)]=0;r[WL_W5_REG(0x10c)]=1;
            r[WL_W5_REG(0x1e0)]=(d->command_count<<16)|(d->picture_result?1:0);w->commands++;w->last_command=command;return true;
        }
        if(!i->configured || !i->buffers || i->sequence_result) { return false; }
        uint32_t rd=r[WL_W5_REG(0x118)],wr=r[WL_W5_REG(0x11c)];
        if(wr<i->ring_bus || (uint64_t)wr>(uint64_t)i->ring_bus+i->ring_capacity ||
            (d->after_flush && (rd<i->ring_bus || (uint64_t)rd>=(uint64_t)i->ring_bus+i->ring_capacity))) { return false; }
        d->commands[d->command_count++]=(WlVideoDecCommand){
            .rd=rd,.wr=wr,.options=r[WL_W5_REG(0x120)],
            .instance=info&0xffff,.submitted=wave5_virtual_tick()};
        d->command_pending=true;
        wave5_complete(w,0);
        r[WL_W5_REG(0x1e0)]=(d->command_count<<16)|(d->picture_result?1:0);
        wave5_decode_schedule(d);
    } else if(command==0x10) {
        if(w->pending) { return false; }
        WlVideoDecode *d=i->decoder;
        timer_del(d->timer);wl_video_dec_drain_worker(d);d->command_pending=false;d->command_count=0;
        while(!g_queue_is_empty(&d->frames)) { AVFrame *f=g_queue_pop_head(&d->frames);av_frame_free(&f); }
        uint8_t *unused=NULL;int bytes=0;
        av_parser_parse2(d->parser,d->context,&unused,&bytes,NULL,0,AV_NOPTS_VALUE,AV_NOPTS_VALUE,d->input_bytes);
        avcodec_flush_buffers(d->context);
        d->stream_end=false;d->drained=false;d->failed=false;d->picture_result=false;d->after_flush=true;
        i->sequence_result=false;r[WL_W5_REG(0x1e0)]=0;
        r[WL_W5_REG(0x1e8)]&=~(1U<<(info&0xffff));r[WL_W5_REG(0x1fc)]&=~(1U<<(info&0xffff));
        wave5_complete(w,0);
        fprintf(stderr,"Z63_MOV_WAVE5_DEC_FLUSH queued frames cancelled; display leases retained\n");
    } else if(command==0x20) {
        if(w->pending || i->sequence_result || i->decoder->picture_result || i->decoder->command_pending || i->decoder->inflight) { return false; }
        wl_video_dec_close(i->decoder);memset(i,0,sizeof(*i));w->instances--;wave5_complete(w,0);
    } else if(command==0x4000) {
        unsigned query=r[WL_W5_REG(0x104)];WlVideoDecode *d=i->decoder;
        if(query==5) { r[WL_W5_REG(0x11c)]=i->decode_rd; }
        else if(query==3) {
            uint32_t released=r[WL_W5_REG(0x11c)];
            d->display_flags=(d->display_flags|r[WL_W5_REG(0x118)])&~released;
            for(unsigned n=0;n<32;n++) { if(released&(1U<<n)) { d->buffer_epoch[n]=0;d->reference_bound[n]=false; } }
            r[WL_W5_REG(0x17c)]=d->display_flags;
            wave5_decode_schedule(d);
        } else if(query==2 && (i->sequence_result || d->picture_result)) {
            /* Command arguments and return fields alias the same words.
             * Absent auxiliary metadata must not expose old DMA addresses. */
            memset(&r[WL_W5_REG(0x118)],0,0x1e0-0x118);
            r[WL_W5_REG(0x11c)]=i->decode_rd;r[WL_W5_REG(0x120)]=d->profile<<24;
            r[WL_W5_REG(0x124)]=(i->depth<<4)|i->depth;r[WL_W5_REG(0x128)]=1;
            r[WL_W5_REG(0x130)]=i->fps_n;r[WL_W5_REG(0x134)]=i->fps_d;
            r[WL_W5_REG(0x138)]=3;r[WL_W5_REG(0x13c)]=d->context->has_b_frames;
            r[WL_W5_REG(0x140)]=0;r[WL_W5_REG(0x144)]=0;r[WL_W5_REG(0x148)]=0;
            r[WL_W5_REG(0x14c)]=(i->width<<16)|i->height;
            r[WL_W5_REG(0x150)]=r[WL_W5_REG(0x154)]=0;
            r[WL_W5_REG(0x17c)]=d->display_flags;r[WL_W5_REG(0x1d4)]=r[WL_W5_REG(0x1d8)]=0;
            r[WL_W5_REG(0x1dc)]=1;r[WL_W5_REG(0x1e0)]=d->command_count<<16;
            r[WL_W5_REG(0x1b0)]=r[WL_W5_REG(0x1b4)]=0;
            if(d->picture_result) {
                r[WL_W5_REG(0x160)]=d->output_type;r[WL_W5_REG(0x164)]=d->output_poc;
                r[WL_W5_REG(0x170)]=d->output_index==UINT_MAX?(uint32_t)-2:d->output_index;
                r[WL_W5_REG(0x174)]=d->output_index;
                r[WL_W5_REG(0x1b8)]=i->submit_tick;
                r[WL_W5_REG(0x1bc)]=r[WL_W5_REG(0x1c0)]=i->submit_tick;
                r[WL_W5_REG(0x1c4)]=r[WL_W5_REG(0x1c8)]=i->submit_tick;
                r[WL_W5_REG(0x1cc)]=i->submit_tick;r[WL_W5_REG(0x1d0)]=i->complete_tick;
                d->picture_result=false;
            }
            i->sequence_result=false;
            wave5_decode_schedule(d);
        } else if(query==2) {
            /* The original driver drains results until hardware says none
             * are queued. This is an empty queue, never a fabricated frame. */
            wave5_complete(w,0);r[WL_W5_REG(0x108)]=0;r[WL_W5_REG(0x10c)]=0x800;
            r[WL_W5_REG(0x1e0)]=d->command_count<<16;w->commands++;w->last_command=command;
            fprintf(stderr,"Z63_MOV_WAVE5_DEC_NOT_READY no queued result\n");return true;
        } else { return false; }
        wave5_complete(w,0);
    } else { return false; }
    w->commands++;w->last_command=command;return true;
}
static bool wave5_command(WlWave5State *w,unsigned command,bool core_start)
{
    uint32_t *r=w->regs;
    unsigned info=r[WL_W5_REG(0x110)],idx=info&0xffff;
    if (w->external_reset_held) { return false; }
    if (w->busy || (w->sleeping && command!=2)) { return false; }
    if (wave5_bus_stopped(w) && command!=4) { return false; }
    bool global=command==1 || command==2 || command==4 ||
                (command==0x4000 && r[WL_W5_REG(0x104)]==0);
    if (!global && idx>=WL_W5_INSTANCES) { return false; }
    if (global) { idx=0; }
    WlWave5Instance *i=&w->instance[idx];
    if (!global && command!=8 && i->created && (info>>16)!=i->codec_mode) { return false; }
    if (!global && (i->decoder || ((info>>16)==0 || (info>>16)==2)) &&
            w->board->wave5_host_decoder_diagnostic && command!=1) {
        return wave5_decode_command(w,i,command,info,core_start);
    }
    if (command==1) {
        uint64_t code,temp;unsigned bytes=r[WL_W5_REG(0x114)],tmp=r[WL_W5_REG(0x120)];
        w->boot_rejection=NULL;
        if (!core_start || w->booted || !bytes || bytes>4*MiB || (bytes&4095)) {
            w->boot_rejection="invalid core request or code size";return false;
        }
        if (!wave5_code_address(w,r[WL_W5_REG(0x110)],bytes,&code)) {
            w->boot_rejection="unmapped original code address";return false;
        }
        if (!wave5_code_address(w,r[WL_W5_REG(0x11c)],tmp,&temp)) {
            w->boot_rejection="unmapped original temporary address";return false;
        }
        if (graphics_spans_overlap(code,bytes,temp,tmp)) {
            w->boot_rejection="code and temporary spans overlap";return false;
        }
        g_autofree uint8_t *program=g_malloc(bytes);
        if (address_space_read(&address_space_memory,code,MEMTXATTRS_UNSPECIFIED,program,bytes)!=MEMTX_OK) { return false; }
        bool nonzero=false;
        for (unsigned n=0;n<bytes;n++) { nonzero|=program[n]!=0; }
        if (!nonzero) { w->boot_rejection="supplied code is all zero";return false; }
        w->boot_crc=crc32(0,program,bytes);w->boot_bytes=bytes;w->boot_physical=code;
        if (!w->board->wave5_host_codec_diagnostic) {
            /* The original driver has supplied code, but there is no vendor
             * core decoder yet. Preserve its DMA evidence and refuse INIT;
             * never substitute a host service PC or fabricate boot success. */
            w->boot_rejection="original VPU instruction core unavailable";return false;
        }
        w->booted=true;
        r[WL_W5_REG(4)]=4; /* functional service entry; not executed microcode PC */
        wave5_complete(w,0);
    } else if (!w->booted) { return false; }
    else if (command==2) {
        w->sleeping=false;wave5_complete(w,0);
    }
    else if (command==8) {
        unsigned mode = info >> 16;
        if (i->created || (mode != 1 && mode != 3)) { return false; }
        bool ring=(r[WL_W5_REG(0x124)]&(1U<<9))!=0;
        uint64_t physical=0,work=0;
        unsigned ring_bus=r[WL_W5_REG(0x11c)],capacity=r[WL_W5_REG(0x120)];
        unsigned work_bus=r[WL_W5_REG(0x114)],work_capacity=r[WL_W5_REG(0x118)];
        if (work_capacity<0x110 || work_capacity>4*MiB ||
            !wave5_address(w->board,work_bus,work_capacity,&work) ||
            graphics_spans_overlap(work,work_capacity,w->boot_physical,w->boot_bytes)) { return false; }
        /* Original ZR40e57cb8 supplies ring start/size during CREATE.
         * Later SET_PARAM/SET_FB overwrite the command register window. */
        if (ring && (!capacity || capacity>256*MiB ||
            !wave5_address(w->board,ring_bus,capacity,&physical) ||
            graphics_spans_overlap(physical,capacity,work,work_capacity))) { return false; }
        i->work_physical=work;i->work_bus=work_bus;i->work_capacity=work_capacity;
        i->ring=ring;i->ring_bus=ring_bus;i->ring_capacity=capacity;i->ring_physical=physical;
        i->codec_mode=mode;i->created=true;w->instances++;wave5_complete(w,1U<<3);
    } else if (command==0x200) {
        if (!i->created || i->result || i->codec) { return false; }
        if (r[WL_W5_REG(0x104)]==1) {
            /* Capture custom GOP size & pocOffset[] (W5_CMD_ENC_SEQ_CUSTOM_GOP_PIC_PARAM_k)
             * so AVC POC order matches Z6III MP4 muxer ctts (FUN_40d0d194). */
            unsigned gop_sz = r[WL_W5_REG(0x11c)] & 0xff;
            if (gop_sz > 8) { return false; }
            uint8_t poc_tmp[8] = {0};
            for (unsigned k = 0; k < gop_sz; k++) {
                uint32_t pic_p = r[WL_W5_REG(0x120 + 4 * k)];
                poc_tmp[k] = (uint8_t)((pic_p >> 2) & 0x0fu);
            }
            if (gop_sz >= 2) {
                bool any_nz = false;
                bool tbl_valid = true;
                uint16_t seen = 0;
                for (unsigned k = 0; k < gop_sz; k++) {
                    uint8_t v = poc_tmp[k];
                    if (v != 0) { any_nz = true; }
                    if (v == 0 || v > gop_sz || (seen & (1u << v))) {
                        tbl_valid = false;
                    } else {
                        seen |= (uint16_t)(1u << v);
                    }
                }
                if (any_nz && !tbl_valid) { return false; }
            }
            i->custom_gop_size = gop_sz;
            memcpy(i->custom_gop_poc, poc_tmp, sizeof(poc_tmp));
            wave5_complete(w,1U<<9);
        } else if (r[WL_W5_REG(0x104)]==0) {
            unsigned size=r[WL_W5_REG(0x11c)],depth=(r[WL_W5_REG(0x124)]>>14)&15;
            unsigned width=size&0xffff,height=size>>16;
            unsigned n=r[WL_W5_REG(0x178)],d=r[WL_W5_REG(0x174)];
            unsigned crop[4]={r[WL_W5_REG(0x138)]&0xffff,r[WL_W5_REG(0x134)]&0xffff,
                r[WL_W5_REG(0x138)]>>16,r[WL_W5_REG(0x134)]>>16};
            if (!n || !d) { n=r[WL_W5_REG(0x150)];d=1; }
            else if (i->codec_mode==3) {
                if (d>500000) { return false; }
                d*=2; /* AVC VUI: time_scale/(2*num_units_in_tick). */
            }
            if (!width || !height || (width|height)&1 || (depth!=8 && depth!=10) ||
                !n || !d || n>1000000 || d>1000000 || r[WL_W5_REG(0x170)] ||
                ((crop[0]|crop[1]|crop[2]|crop[3])&1) || crop[0]+crop[2]>=width ||
                crop[1]+crop[3]>=height) { return false; }
            memcpy(i->crop,crop,sizeof(crop));
            /* Public Wave5 INTRA_PARAM field layout. Native MOV indexing
             * follows the configured intra period; a host default250 GOP
             * cannot substitute for a requested15-frame GOP. */
            unsigned intra=r[WL_W5_REG(0x130)];
            i->keyframe_period=i->codec_mode==3 ? ((intra>>17)&0x7ff) : intra>>16;
            if (i->codec_mode==3 && !i->keyframe_period) {
                i->keyframe_period=(intra>>6)&0x7ff;
            }
            i->width=width;i->height=height;i->depth=depth;i->fps_n=n;i->fps_d=d;i->configured=true;
            i->sequence_result=true;r[WL_W5_REG(0x1e0)]=1;
            wave5_complete(w,1U<<9);
        } else { return false; }
    } else if (command==0x80) {
        if (!i->configured || i->result) { return false; }
        /* Retained framebuffer descriptors are management reservations;
         * codec references live in x265, no fictitious FBC bytes are made. */
        i->buffers=true;wave5_complete(w,0);
    } else if (command==0x100) {
        if (!i->configured || !i->buffers || i->result || w->pending) { return false; }
        uint64_t output;unsigned output_bus=r[WL_W5_REG(0x118)];
        unsigned capacity=r[WL_W5_REG(0x11c)];
        unsigned option_pre=r[WL_W5_REG(0x164)],source_pre=r[WL_W5_REG(0x144)];
        bool headers_pre=!(option_pre&3);
        if (i->ring) {
            /* Reserve only free ring space bounded by the consumer RD_PTR
             * (0x114); reject exhaustion instead of overwriting unread bytes. */
            unsigned min_tail=(headers_pre || source_pre==UINT32_MAX)
                ? MIN(i->ring_capacity/2, 4096U)
                : MIN(i->ring_capacity/2, 2U*MiB);
            if (!min_tail) { min_tail=1; }
            unsigned rd_bus = r[WL_W5_REG(0x114)];
            unsigned rd = 0;
            if (rd_bus >= i->ring_bus &&
                (uint64_t)rd_bus <= (uint64_t)i->ring_bus + i->ring_capacity) {
                rd = rd_bus - i->ring_bus;
                if (rd == i->ring_capacity) { rd = 0; }
            } else if (i->ring_written != 0 && !headers_pre) {
                /* Initial header encode (FUN_40c59abc) and empty-ring/QUERY(7)
                 * leave 0x114 outside the ring window (stale CREATE/SET_PARAM/
                 * SET_FB or 0); allow rd=0 only when no unread ring bytes exist
                 * or headers are requested, while rejecting any out-of-range
                 * RD_PTR (including 0) on an active non-empty ring. */
                return false;
            }
            /* Reserve 1 byte so WR never catches up to RD on a non-empty ring;
             * WR == RD therefore unambiguously denotes an empty ring. */
            unsigned wr=(i->ring_written<i->ring_capacity) ? i->ring_written : 0;
            if (wr>=rd) {
                unsigned tail=i->ring_capacity-wr;
                if (rd==0) { tail=tail>0 ? tail-1 : 0; }
                if (tail>=min_tail) {
                    capacity=tail;
                } else if (rd>min_tail) {
                    wr=0;
                    capacity=rd-1;
                } else {
                    return false;
                }
            } else {
                unsigned avail=rd-wr-1;
                if (avail<min_tail) { return false; }
                capacity=avail;
            }
            output_bus=i->ring_bus+wr;
        }
        if (!capacity || capacity>(i->ring ? 256 : 64)*MiB ||
            !wave5_address(w->board,output_bus,capacity,&output) ||
            graphics_spans_overlap(output,capacity,i->work_physical,i->work_capacity)) { return false; }
        if (!i->codec) {
            w->threads_requested=w->board->wave5_threads_requested;
            unsigned gpu_mode=wl_wave5_resolve_gpu_mode(w->board->wave5_gpu_mode,w->board->wave5_gpu_explicit);
            i->codec=wl_video_open(i->codec_mode,i->width,i->height,i->depth,i->fps_n,i->fps_d,w->lossless,i->crop,i->keyframe_period,w->threads_requested,gpu_mode);
            if (!i->codec) { return false; }
            if (i->codec_mode == 3 && i->custom_gop_size >= 2) {
                wl_hevc_set_custom_gop(i->codec, i->custom_gop_size, i->custom_gop_poc);
            }
            w->threads_effective=i->codec->threads;
            w->last_encode_backend=i->codec->backend_name;
        }
        unsigned option=r[WL_W5_REG(0x164)],source=r[WL_W5_REG(0x144)];
        /* Bit0 implicit headers, bit1 VCL; bit4 is PPS, not a picture.
         * Native header-only40e59dac requests VPS/SPS/PPS/AUD with0x3c. */
        bool headers=!(option&3);
        i->submit_tick=wave5_virtual_tick();
        i->report_requested=(r[WL_W5_REG(0x128)]&4)!=0;
        memset(i->header_lengths, 0, sizeof(i->header_lengths));
        if (headers || source==UINT32_MAX) {
            GByteArray *payload=g_byte_array_new();
            bool ok=true;
            if (headers) { ok=wl_hevc_headers(i->codec,payload,option,i->header_lengths); }
            else {
                static const uint8_t hevc_eos[]={0,0,0,1,0x48,1,0x80};
                static const uint8_t avc_eos[]={0,0,0,1,0x0a,0x80};
                if (i->codec_mode==3) { g_byte_array_append(payload,avc_eos,sizeof(avc_eos)); }
                else { g_byte_array_append(payload,hevc_eos,sizeof(hevc_eos)); }
            }
            if (!ok || !payload->len || payload->len>capacity || !wave5_report(w,i) ||
                address_space_write(&address_space_memory,output,MEMTXATTRS_UNSPECIFIED,payload->data,payload->len)!=MEMTX_OK) {
                g_byte_array_unref(payload);return false;
            }
            i->output=output;i->output_bus=output_bus;i->bytes=payload->len;i->source_index=UINT32_MAX;
            i->nal_type=i->codec_mode==3 ? (headers ? 7 : 10) : (headers ? 32 : 36);i->result=true;i->result_failed=false;i->result_err=0;
            i->recon_index=headers ? -3 : -1;i->complete_tick=wave5_virtual_tick();
            if (i->ring && i->ring_capacity) { i->ring_written=(unsigned)((i->output_bus-i->ring_bus+i->bytes)%i->ring_capacity); }
            w->output_bytes+=payload->len;w->output_crc=crc32(0,payload->data,payload->len);
            g_byte_array_unref(payload);r[WL_W5_REG(0x1e0)]=1;wave5_complete(w,1U<<8);
        } else {
            WlWave5Job *job=g_new0(WlWave5Job,1);job->owner=w;job->instance=i;
            job->source_index=source;job->pts=i->pictures;job->output=output;job->output_bus=output_bus;job->capacity=capacity;
            job->encoded=g_byte_array_new();
            if (!wave5_snapshot(w,i,job)) {
                g_byte_array_unref(job->encoded);g_free(job);return false;
            }
            w->job=job;w->busy=true;w->board->wave5_busy=true;r[WL_W5_REG(0x70)]=1;
            wave5_ensure_worker(w);
            qemu_mutex_lock(&w->lock);
            w->worker_job=job;
            qemu_cond_signal(&w->worker_cond);
            qemu_mutex_unlock(&w->lock);
        }
    } else if (command==0x4000) {
        unsigned query=r[WL_W5_REG(0x104)];
        if (query==0) {
            r[WL_W5_REG(0x118)]=0x10000;r[WL_W5_REG(0x11c)]=0x574c3556;
            r[WL_W5_REG(0x120)]=0x5210;r[WL_W5_REG(0x124)]=0;
            r[WL_W5_REG(0x128)]=3|(w->board->wave5_host_decoder_diagnostic?12:0); /* Public Wave5 convention: HEVC/AVC encoders. */
            r[WL_W5_REG(0x12c)]=(1U<<3)|(1U<<11); /* Functional 10-bit HEVC/AVC. */
            r[WL_W5_REG(0x130)]=0;r[WL_W5_REG(0x134)]=0;r[WL_W5_REG(0x140)]=0;
        } else if (query==2) {
            if (!i->created || (!i->sequence_result && !i->result)) { return false; }
            /* Command acceptance (108) is independent of operation success
             * (1dc). Native ZR40e5890c reads sequence requirements before
             * allocating reference/task reservations. Never return stale
             * SET_PARAM addresses as byte counts or a fake picture result. */
            r[WL_W5_REG(0x1dc)]=1;
            r[WL_W5_REG(0x1d4)]=0;r[WL_W5_REG(0x1d8)]=0;
            r[WL_W5_REG(0x1e0)]=0;
            if (i->sequence_result && !i->result) {
                r[WL_W5_REG(0x11c)]=2;r[WL_W5_REG(0x120)]=2;
                r[WL_W5_REG(0x16c)]=0;
                /* Explicit virtual management reservations. The host codec
                 * owns references; these are not measured VPU/FBC sizes. */
                r[WL_W5_REG(0x1b0)]=4096;r[WL_W5_REG(0x1b4)]=4096;
                i->sequence_result=false;
                wave5_complete(w,0);
                w->commands++;w->last_command=command;return true;
            }
            r[WL_W5_REG(0x114)]=i->output_bus;
            r[WL_W5_REG(0x118)]=i->output_bus+i->bytes;
            r[WL_W5_REG(0x11c)]=2;r[WL_W5_REG(0x120)]=2;
            /* Key pictures can recur after the first frame. Report the
             * actual encoded access unit, not the lifetime frame count. */
            r[WL_W5_REG(0x124)]=i->codec_mode==3 ?
                (i->nal_type==5 ? 0 : 1) :
                (i->nal_type>=16 && i->nal_type<=23 ? 0 : 1);
            r[WL_W5_REG(0x128)]=i->pictures ? i->pictures-1 : 0;
            /* Native40e59c1c explicitly recognizes HEADER_ONLY=-3. A
             * header has no reconstructed picture or consumed source. */
            r[WL_W5_REG(0x12c)]=(uint32_t)i->recon_index;
            r[WL_W5_REG(0x14c)]=i->result ? i->bytes : 0;
            r[WL_W5_REG(0x154)]=i->result ? i->source_index : UINT32_MAX;
            r[WL_W5_REG(0x158)]=i->pictures;
            r[WL_W5_REG(0x130)]=1;r[WL_W5_REG(0x134)]=0;
            r[WL_W5_REG(0x138)]=0;r[WL_W5_REG(0x13c)]=0;
            r[WL_W5_REG(0x144)]=0;r[WL_W5_REG(0x148)]=0;
            r[WL_W5_REG(0x150)]=i->pictures ? i->pictures-1 : 0;
            r[WL_W5_REG(0x16c)]=0;r[WL_W5_REG(0x170)]=0;
            r[WL_W5_REG(0x164)]=0;r[WL_W5_REG(0x168)]=0;
            r[WL_W5_REG(0x18c)]=i->source_index<32 ? 1U<<i->source_index : 0;
            r[WL_W5_REG(0x19c)]=0;
            r[WL_W5_REG(0x1a8)]=i->report_requested ? i->work_bus : 0;
            r[WL_W5_REG(0x1b8)]=i->submit_tick;
            r[WL_W5_REG(0x1bc)]=r[WL_W5_REG(0x1c0)]=i->submit_tick;
            r[WL_W5_REG(0x1c4)]=r[WL_W5_REG(0x1c8)]=i->submit_tick;
            r[WL_W5_REG(0x1cc)]=i->submit_tick;r[WL_W5_REG(0x1d0)]=i->complete_tick;
            if (i->result_failed) {
                r[WL_W5_REG(0x1dc)]=0;
                r[WL_W5_REG(0x1d4)]=i->result_err;
                r[WL_W5_REG(0x14c)]=0;
                r[WL_W5_REG(0x12c)]=(uint32_t)-1;
            }
            r[WL_W5_REG(0x15c)]=i->nal_type;r[WL_W5_REG(0x1e0)]=0;
            if (i->main_surface) { video_main_release(w->board,i->main_surface);i->main_surface=0; }
            i->result=false;i->result_failed=false;i->result_err=0;
        } else if (query==6) {
            unsigned ring_off=(i->ring_capacity && i->ring_written<i->ring_capacity) ? i->ring_written : 0;
            r[WL_W5_REG(0x114)]=i->ring ? i->ring_bus+ring_off : i->output_bus+i->bytes;
        }
        else if (query==7) { r[WL_W5_REG(0x114)]=0; }
        else { return false; }
        wave5_complete(w,0);
    } else if (command==0x20 || command==0x10) {
        if (!i->created || i->result || w->pending ||
            (w->job && w->job->instance == i)) { return false; }
        wl_hevc_close(i->codec);i->codec=NULL;
        if (command==0x20) { memset(i,0,sizeof(*i));w->instances--; if (!w->instances && !w->busy) { wave5_shutdown_worker(w); } }
        wave5_complete(w,0);
    } else if (command==4) {
        if (w->pending) { return false; }
        w->sleeping=true;wave5_complete(w,0);
    } else { return false; }
    w->commands++;w->last_command=command;return true;
}

/* The native movie power sequence asserts all seven bank8 bits16..22
 * after destroying its codec, and releases them before the next INIT.
 * Previously these writes only changed the bootstrap latch: CUR_PC stayed
 * nonzero and the original VDI returned CALLED_BEFORE on a fresh session.
 * Model the observed complete reset bundle, not an invented mapping of an
 * individual bit to a physical subcore. Active DMA/results remain protected.
 */
/* Drain and release all active Wave5 timers, worker threads, inflight jobs,
 * and codec/decoder instances. Safe to call on BQL from reset or VMState
 * pre_load (wl_video_dec_close drains wl-dec-worker and cancels done_bh). */
static void wave5_drain_and_cleanup(WlWave5State *w)
{
    if (!w) {
        return;
    }
    if (w->timer) {
        timer_del(w->timer);
    }
    wave5_shutdown_worker(w);
    if (w->done_bh) {
        qemu_bh_cancel(w->done_bh);
    }
    if (w->job) {
        if (w->job->encoded) {
            g_byte_array_unref(w->job->encoded);
        }
        g_free(w->job);
        w->job = NULL;
    }
    for (unsigned sidx = 0; sidx < 2; sidx++) {
        g_clear_pointer(&w->raw_pool[sidx], g_free);
        w->raw_pool_cap[sidx] = 0;
        g_clear_pointer(&w->yuv_pool[sidx], g_free);
        w->yuv_pool_cap[sidx] = 0;
    }
    g_clear_pointer(&w->dec_tmp_buf, g_free);
    w->dec_tmp_cap = 0;
    g_clear_pointer(&w->enc_cache_raw, g_free);
    w->enc_cache_raw_cap = 0;
    w->enc_cache_raw_len = 0;
    w->enc_cache_raw_len0 = 0;
    w->enc_cache_src_strides[0] = 0;
    w->enc_cache_src_strides[1] = 0;
    g_clear_pointer(&w->enc_cache_yuv, g_free);
    w->enc_cache_yuv_cap = 0;
    w->enc_cache_valid = false;
    w->dec_busy_mask = 0;
    wave5_sync_busy(w);
    for (unsigned i = 0; i < WL_W5_INSTANCES; i++) {
        if (w->instance[i].codec) {
            wl_hevc_close(w->instance[i].codec);
        }
        if (w->instance[i].decoder) {
            wl_video_dec_close(w->instance[i].decoder);
        }
        memset(&w->instance[i], 0, sizeof(w->instance[i]));
    }
    w->dec_busy_mask = 0;
    wave5_sync_busy(w);
    w->instances = 0;
}

static bool wave5_external_reset(NikonZ9State *s,hwaddr address,uint32_t value)
{
    const uint32_t bundle=0x007f0000;
    WlWave5State *w=s->wave5;
    if (!s->wave5_model || !(value&bundle)) { return true; }
    bool release=address==0x0d154248;
    if (!release && (w->busy || w->job || w->pending || w->instances)) {
        w->rejections++;return false;
    }
    uint32_t held=release ? w->external_reset_held&~value :
                           w->external_reset_held|(value&bundle);
    if (held==bundle && w->external_reset_held!=bundle) {
        wave5_drain_and_cleanup(w);
        memset(w->regs,0,sizeof(w->regs));
        memset(w->fio_words,0,sizeof(w->fio_words));
        w->fio_address=0;w->fio_data=0;
        w->booted=false;w->sleeping=false;w->interrupt_mask=0;
        w->boot_physical=0;w->boot_bytes=0;w->boot_crc=0;
        w->external_resets++;wave5_irq_update(w);
    }
    w->external_reset_held=held;
    return true;
}

static bool wave5_access(NikonZ9State *s,hwaddr address,uint64_t *value,unsigned size,bool write)
{
    if (!s->wave5_model || address<WL_W5_BASE || address>=WL_W5_BASE+0x2000) { return false; }
    WlWave5State *w=s->wave5;unsigned off=address-WL_W5_BASE;
    if (size!=4 || (off&3) || (off>=0x200 && off!=0x1040 && off!=0x1044)) { goto rejected; }
    unsigned word=off/4;
    if (!write) {
        *value=off==0x1044 ? 0x5210 : off==0x1040 ? 0x574c3556 : w->regs[word];w->reads++;
        return true;
    }
    if (off==0x1044 || off==0x1040 || off==4 || off==8) { goto rejected; }
    if (w->busy && off!=0x34 && off!=0x3c && off!=0x48 && off!=0x20 && off!=0x24) { goto rejected; }
    uint32_t v=*value;
    if (off==0x34) { w->pending&=~v;wave5_irq_update(w); }
    else if (off==0x3c) { if (v!=1) { goto rejected; }wave5_irq_update(w); }
    else if (off==0x48) { w->interrupt_mask=v;w->regs[word]=v;wave5_irq_update(w); }
    else if (off==0x50) {
        if (w->pending || (v&~0x3fffffffU)) { goto rejected; }
        for (unsigned i=0;i<WL_W5_INSTANCES;i++) {
            if (w->instance[i].result) { goto rejected; }
        }
        if (v) {
            wave5_drain_and_cleanup(w);
            memset(w->regs,0,sizeof(w->regs));w->booted=false;w->sleeping=false;w->resets++;
        }
        w->regs[word]=v;w->regs[WL_W5_REG(0x54)]=0;
    } else if (off==0x100) { w->regs[word]=v; }
    else if (off==0x6c || off==0x38) {
        if (v!=1 || !w->regs[WL_W5_REG(0x70)] ||
            !wave5_command(w,w->regs[WL_W5_REG(0x100)],off==0x6c)) {
            if (v==1 && w->regs[WL_W5_REG(0x70)] && !w->busy) {
                w->regs[WL_W5_REG(0x70)]=0;
                w->regs[WL_W5_REG(0x108)]=0;
            }
            goto rejected;
        }
    } else if (off==0x20) {
        if (!wave5_fio(w,v)) { goto rejected; }
    } else if (off==0x70) { if (v>1) { goto rejected; }w->regs[word]=v; }
    else if (off==0 || off==0x58 || off==0x5c || off==0x60 || off==0x64 || off==0x68 || off==0x24 || (off>=0x104 && off<0x200)) { w->regs[word]=v; }
    else { goto rejected; }
    w->writes++;return true;
rejected:
    w->rejections++;
    fprintf(stderr,"Z63_MOV_WAVE5_REJECT off=%x write=%u value=%" PRIx64 " busy=%u boot=%u; no completion\n",off,write,*value,w->busy,w->booted);
    return false;
}

static bool get_wave5_model(Object *obj,Error **errp) { return NIKON_Z9_LAB(obj)->wave5_model; }
static char *get_wave5_irq(Object *obj,Error **errp) { return g_strdup_printf("%u",NIKON_Z9_LAB(obj)->wave5_irq_number); }
static void set_wave5_irq(Object *obj,const char *text,Error **errp)
{
    NikonZ9State *s=NIKON_Z9_LAB(obj);const char *end;unsigned long number;
    if (qemu_strtoul(text,&end,0,&number) || *end || (number && (number<32 || number>=512)) || s->wave5_busy ||
        (s->wave5_realized && number!=s->wave5_irq_number)) {
        error_setg(errp,"Wave5 SPI must be an explicit virtual GIC binding or zero for polling");return;
    }
    s->wave5_irq_number=number;
}
static void set_wave5_model(Object *obj,bool value,Error **errp)
{
    NikonZ9State *s=NIKON_Z9_LAB(obj);
    if (s->wave5 && (s->wave5_busy || s->wave5->pending || s->wave5->instances)) { error_setg(errp,"Wave5 owns a command, instance or completion");return; }
    if (value && !s->wave5) {
        s->wave5=g_new0(WlWave5State,1);s->wave5->board=s;s->wave5->lossless=s->wave5_lossless_requested;
        s->wave5->threads_requested=s->wave5_threads_requested;
        s->wave5->threads_effective=wl_wave5_resolve_threads(s->wave5_threads_requested);
        qemu_mutex_init(&s->wave5->lock);qemu_cond_init(&s->wave5->worker_cond);
        s->wave5->timer=timer_new_ns(QEMU_CLOCK_VIRTUAL,wave5_tick,s->wave5);
        s->wave5->done_bh=qemu_bh_new(wave5_done_bh,s->wave5);
    }
    s->wave5_model=value;
}
static bool get_wave5_lossless(Object *obj,Error **errp) { return NIKON_Z9_LAB(obj)->wave5_lossless_requested; }
static bool get_wave5_diagnostic(Object *obj,Error **errp) { return NIKON_Z9_LAB(obj)->wave5_host_codec_diagnostic; }
static void set_wave5_diagnostic(Object *obj,bool value,Error **errp)
{
    NikonZ9State *s=NIKON_Z9_LAB(obj);
    if (s->wave5_realized) { error_setg(errp,"Choose diagnostic host codec before realization");return; }
    s->wave5_host_codec_diagnostic=value;
}
static void set_wave5_lossless(Object *obj,bool value,Error **errp)
{
    NikonZ9State *s=NIKON_Z9_LAB(obj);
    if ((s->wave5 && s->wave5->instances) || s->wave5_busy) { error_setg(errp,"Choose lossless before any instance");return; }
    s->wave5_lossless_requested=value;
    if (s->wave5) { s->wave5->lossless=value; }
}
static char *get_wave5_state(Object *obj,Error **errp)
{
    NikonZ9State *s=NIKON_Z9_LAB(obj);WlWave5State *w=s->wave5;
    if (!w) { return g_strdup("{\"enabled\":false}"); }
    GString *j=g_string_new(NULL);
    g_string_append_printf(j,"{\"external_reset_held\":%u,\"external_resets\":%" PRIu64 ",",
        w->external_reset_held,w->external_resets);
    g_string_append_printf(j,"\"enabled\":%s,\"virtual_product\":%u,\"booted\":%s,\"busy\":%s,\"pending\":%u,"
        "\"writes\":%" PRIu64 ",\"reads\":%" PRIu64 ",\"commands\":%" PRIu64 ",\"completions\":%" PRIu64 ","
        "\"rejects\":%" PRIu64 ",\"boot_bytes\":%" PRIu64 ",\"boot_crc\":%u,\"input_bytes\":%" PRIu64 ","
        "\"output_bytes\":%" PRIu64 ",\"input_crc\":%u,\"output_crc\":%u,"
        "\"irq_number\":%u,\"interrupt_mask\":%u,\"irq_asserted\":%s,\"last_command\":%u,\"instances\":[",
        s->wave5_model ? "true" : "false",0x5210,w->booted ? "true" : "false",w->busy ? "true" : "false",w->pending,
        w->writes,w->reads,w->commands,w->completions,w->rejections,w->boot_bytes,w->boot_crc,w->input_bytes,w->output_bytes,w->input_crc,w->output_crc,
        s->wave5_irq_number,w->interrupt_mask,(w->pending&w->interrupt_mask) ? "true" : "false",w->last_command);
    for (unsigned n=0;n<WL_W5_INSTANCES;n++) {
        WlWave5Instance *i=&w->instance[n];
        g_string_append_printf(j,"%s{\"created\":%s,\"configured\":%s,\"width\":%u,\"height\":%u,\"depth\":%u,\"pictures\":%" PRIu64 ",\"result\":%s,\"bytes\":%u,"
            "\"ring\":%s,\"ring_bus\":%u,\"ring_capacity\":%u,\"ring_written\":%u,"
            "\"codec_mode\":%u,\"display_width\":%u,\"display_height\":%u,\"crop\":[%u,%u,%u,%u],\"fps_n\":%u,\"fps_d\":%u,\"keyframe_period\":%u,\"hevc_level\":%u,\"hevc_high_tier\":%s}",
            n ? "," : "",i->created ? "true" : "false",i->configured ? "true" : "false",i->width,i->height,i->depth,i->pictures,i->result ? "true" : "false",i->bytes,
            i->ring ? "true" : "false",i->ring_bus,i->ring_capacity,i->ring_written,
            i->codec_mode,i->width-i->crop[0]-i->crop[2],i->height-i->crop[1]-i->crop[3],
            i->crop[0],i->crop[1],i->crop[2],i->crop[3],i->fps_n,i->fps_d,i->keyframe_period,i->hevc_level,i->hevc_high_tier ? "true" : "false");
    }
    g_string_append(j,"],\"fio_configuration\":{");
    for (unsigned n=0;n<G_N_ELEMENTS(wave5_fio_offsets);n++) {
        g_string_append_printf(j,"%s\"0x%x\":%u",n ? "," : "",wave5_fio_offsets[n],w->fio_words[n]);
    }
    g_string_append(j,"},\"command_registers\":{");
    for (unsigned n=0x100;n<0x200;n+=4) {
        g_string_append_printf(j,"%s\"0x%x\":%u",n==0x100 ? "" : ",",n,w->regs[n/4]);
    }
    double avg_ms=w->encode_frames ? ((double)w->encode_total_us / (double)w->encode_frames / 1000.0) : 0.0;
    double dec_avg_ms=w->decode_frames ? ((double)w->decode_total_us / (double)w->decode_frames / 1000.0) : 0.0;
    unsigned eff_gpu=wl_wave5_resolve_gpu_mode(s->wave5_gpu_mode,s->wave5_gpu_explicit);
    g_string_append_printf(j,"},\"threads_requested\":%u,\"threads_effective\":%u,\"persistent_worker\":true,"
        "\"gpu_mode\":\"%s\",\"encode_backend\":\"%s\",\"decode_backend\":\"%s\","
        "\"decode_async\":true,\"decode_frames\":%" PRIu64 ",\"decode_total_us\":%" PRIu64 ","
        "\"decode_last_us\":%" PRIu64 ",\"decode_avg_ms\":%.3f,\"decode_bh_completions\":%" PRIu64 ","
        "\"encode_frames\":%" PRIu64 ",\"encode_total_us\":%" PRIu64 ",\"encode_last_us\":%" PRIu64 ","
        "\"encode_avg_ms\":%.3f,\"snapshot_total_us\":%" PRIu64 ","
        "\"source_rejection\":\"%s\",\"boot_rejection\":\"%s\",\"original_execution_required\":%s,\"diagnostic_host_codec\":%s,\"boot_physical\":%" PRIu64 ","
        "\"physical_identity_verified\":false,\"vendor_microcode_executed\":false,"
        "\"scope\":\"virtual VDI control; original code DMA evidence; explicitly optional diagnostic host codec\"}",
        s->wave5_threads_requested,w->threads_effective ? w->threads_effective : wl_wave5_resolve_threads(s->wave5_threads_requested),
        wl_wave5_gpu_mode_name(eff_gpu),
        w->last_encode_backend ? w->last_encode_backend : "none",
        w->last_decode_backend ? w->last_decode_backend : "none",
        w->decode_frames,w->decode_total_us,w->decode_last_us,dec_avg_ms,w->decode_bh_completions,
        w->encode_frames,w->encode_total_us,w->encode_last_us,avg_ms,w->snapshot_total_us,
        w->source_rejection ? w->source_rejection : "",w->boot_rejection ? w->boot_rejection : "",s->wave5_host_codec_diagnostic ? "false" : "true",
        s->wave5_host_codec_diagnostic ? "true" : "false",w->boot_physical);
    return g_string_free(j,false);
}

static bool get_wave5_decode(Object *obj,Error **errp) { return NIKON_Z9_LAB(obj)->wave5_host_decoder_diagnostic; }
static void set_wave5_decode(Object *obj,bool value,Error **errp) { NikonZ9State *s=NIKON_Z9_LAB(obj);if(s->wave5_realized) { error_setg(errp,"immutable decoder profile");return; }s->wave5_host_decoder_diagnostic=value; }

static char *get_wave5_threads(Object *obj, Error **errp)
{
    return g_strdup_printf("%u", NIKON_Z9_LAB(obj)->wave5_threads_requested);
}
static void set_wave5_threads(Object *obj, const char *text, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    const char *end;
    unsigned long n;
    if ((s->wave5 && s->wave5->instances) || s->wave5_busy) {
        error_setg(errp, "Choose wave5-threads before any instance");
        return;
    }
    if (qemu_strtoul(text, &end, 0, &n) || *end || n > 32) {
        error_setg(errp, "wave5-threads must be 0 (auto) or 1..32");
        return;
    }
    s->wave5_threads_requested = (unsigned)n;
    if (s->wave5) {
        s->wave5->threads_requested = (unsigned)n;
        s->wave5->threads_effective = wl_wave5_resolve_threads((unsigned)n);
    }
}

static char *get_wave5_gpu(Object *obj, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    unsigned eff = wl_wave5_resolve_gpu_mode(s->wave5_gpu_mode, s->wave5_gpu_explicit);
    return g_strdup(wl_wave5_gpu_mode_name(eff));
}

static void set_wave5_gpu(Object *obj, const char *text, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    if ((s->wave5 && s->wave5->instances) || s->wave5_busy) {
        error_setg(errp, "Choose wave5-gpu before any instance");
        return;
    }
    if (!strcmp(text, "auto")) {
        s->wave5_gpu_mode = WL_WAVE5_GPU_AUTO;
    } else if (!strcmp(text, "on") || !strcmp(text, "1") || !strcmp(text, "true")) {
        s->wave5_gpu_mode = WL_WAVE5_GPU_ON;
    } else if (!strcmp(text, "off") || !strcmp(text, "0") || !strcmp(text, "false")) {
        s->wave5_gpu_mode = WL_WAVE5_GPU_OFF;
    } else {
        error_setg(errp, "wave5-gpu must be auto, on, or off");
        return;
    }
    s->wave5_gpu_explicit = true;
}

static bool wave5_has_active_dec_worker(WlWave5State *w)
{
    if (!w) { return false; }
    for (unsigned n = 0; n < WL_W5_INSTANCES; n++) {
        WlVideoDecode *d = w->instance[n].decoder;
        if (d && d->inflight) {
            return true;
        }
    }
    return false;
}

static bool wave5_is_booted(const NikonZ9State *s)
{
    return s && s->wave5 && s->wave5->booted;
}

static bool z63_wave5_dec_owner_match(NikonZ9State *s, uint64_t y, uint64_t uv,
                                      unsigned w, unsigned h, unsigned stride,
                                      unsigned *out_inst, unsigned *out_idx,
                                      uint64_t *out_epoch, unsigned *out_depth)
{
    if (!s || !s->wave5 || !s->wave5->booted) {
        return false;
    }
    for (unsigned n = 0; n < WL_W5_INSTANCES; n++) {
        WlWave5Instance *inst = &s->wave5->instance[n];
        WlVideoDecode *d = inst->decoder;
        if (!inst->created || !d || inst->width != w || inst->height != h) {
            continue;
        }
        for (unsigned idx = 0; idx < 32; idx++) {
            const WlVideoDecBuffer *b = &d->buffers[1][idx];
            if (!b->set || !(d->display_flags & (1U << idx))) {
                continue;
            }
            if (b->plane[0] == y && b->plane[1] == uv && b->stride == stride) {
                if (out_inst) { *out_inst = n; }
                if (out_idx) { *out_idx = idx; }
                if (out_epoch) { *out_epoch = d->buffer_epoch[idx]; }
                if (out_depth) { *out_depth = inst->depth; }
                return true;
            }
        }
    }
    return false;
}

static bool z63_wave5_dec_owner_valid(NikonZ9State *s, unsigned inst_id,
                                      unsigned idx, uint64_t epoch)
{
    if (!s || !s->wave5 || !s->wave5->booted ||
        inst_id >= WL_W5_INSTANCES || idx >= 32) {
        return false;
    }
    WlWave5Instance *inst = &s->wave5->instance[inst_id];
    WlVideoDecode *d = inst->decoder;
    return inst->created && d && d->buffers[1][idx].set &&
           (d->display_flags & (1U << idx)) &&
           d->buffer_epoch[idx] == epoch;
}
