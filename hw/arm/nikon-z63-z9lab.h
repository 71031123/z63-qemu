/*
 * Nikon Z 6III -- ../z9-qemu's capture models, in front of the board's own
 * register windows.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * hw/arm/nikon-z63-z9lab.c is ../z9-qemu's Z 9 board file (WonderLantern;
 * GPL-2.0-or-later; revision deb3a75), carried in by
 * z63-tools/import_z9lab.py with the edits that script lists, plus its
 * model headers: nikon-z9-pixels.h with the live-view edits the script
 * lists, the rest unchanged (nikon-raw-pixels.h, and the capture path's
 * nikon-z9-capture-nv16.h, -d980.h, -jpeg.h, -thumbnail-nv16.h, -pcie.h;
 * the JPEG encoder links libjpeg). The Z 9 reached its live view with those
 * models: the sensor-interface event block at 0x15080000 with a periodic
 * frame-boundary input, the ISP_APB configuration/submission blocks
 * (0x194, 0x19b/0x19c, 0x19d), engines 0x150c/0x150d/0x1524 (+MVD), 0x1543,
 * 0x151/0x152, the 0x154c stream stops, statistics, and a functional RAW ->
 * NV12/NV16 pipeline fed from a local Bayer file.
 *
 * How it is attached. With -machine z9-capture=on the board creates that
 * object with the switches below and offers it every access to a register
 * window or to unmapped space inside the capture ranges (z63_z9lab_range).
 * Where the Z 9 model answers, its answer is used; where it declines -- its
 * strict "unknown access" stop, which the import turns into a miss -- the
 * board's own window answers or stops exactly as before. Writes the model
 * takes are still stored by the window, so a later read it declines sees
 * them. The display (0x1548xxxx), graphics (0x1554xxxx) and every other
 * block with its own MemoryRegionOps never reach it.
 *
 * What that claims. The Z 9 model was written against the Z 9 image; this
 * image is the same EXPEED 7 generation, and the parts checked so far agree
 * (the capture interrupt names, the BUFFER_EXT image banks at 0x840000000,
 * the sensor-interface base). Everything else is an assumption to be
 * checked as the firmware reaches it, which is why the first access to
 * each 4 KiB page the model answers is named on stderr, with the PC. Off by
 * default.
 *
 * The switches are ../z9-qemu's tools/model-properties.json less the ones
 * for blocks this board models itself (the attachment refuses those; see
 * the end of nikon-z63-z9lab.c), plus z63-boundary-ms=33: the periodic
 * frame-boundary input ../z9-qemu's run loop delivered from outside (its
 * tools/z9_global1_boundary_input.py), done here by a timer. Two switches
 * the Z 9 profile leaves off are on here, because this image reaches what
 * they model: zr-primary-bank1-model, engine 0x150c's second status bank
 * on INTID 0x107, which the front-end start waits on (the start
 * acknowledgement in nikon-z63-z9lab.c's attachment section explains what
 * raises it); and event1508-aux-config-model, plain retention of the SDES
 * channel words +0/+4/+8/+0xc in both banks, which live-view start writes
 * read-modify-write (sub_40C2ADEC: bank 1 +0 = 0x10001) and which nothing
 * else on the board answers. And one input: event1508-aux-status-input
 * with eight zero words, which makes the SDES error-status words (+0x24,
 * +0x110, +0x118, +0x11c of both banks; W1C) readable as "no error" --
 * the link to the virtual sensor is healthy -- instead of not answering;
 * live-view start reads bank 1 +0x24 (sub_40C2B218). Also this board's
 * z63-150c-frame-end: engine 0x150c's primary path ending its frame at the
 * boundary on its own while the combined RAW pipeline is not engaged (see
 * the attachment section), and z63-150c-path2-end: +0x210 bit 31, the
 * frame end this board reads as engine bit 2's, which the live-view
 * module's lane 2 waits for (attachment section), and z63-sensor-vd: the
 * sensor's frame boundary (channel bit 0, global0 bit 7) carried on while capture group 0
 * is off, which the sensor-mode change in the middle of live view waits for
 * before it turns the group back on (attachment section). A third switch the Z 9
 * profile leaves off is on: engine150c-bit2-model, the model's own
 * "primary bit2 input at the lab clock boundary" (+0x204 bit 2, while
 * engine bit 1 is active). Its note says the real callback maps it to
 * 0x41d0001, and in this image it does: the front end's sub_410AB2F8
 * counts +0x204 bit 2 (0x410ab35c) and then sends 0x41d0001 to its type-0
 * consumers (0x410abe28), among them the live-view module's sub_40E69B78,
 * which sets flag 1 of 0xa03d22008 -- what lane 0 of each live-view frame
 * job waits for in its second stage (sub_40E75140, no timeout). Nothing
 * else raised bit 2, and the first frame job never finished.
 * And z63-1508-lane0-ack, with the z9 model's
 * event1508-global0-bit10-model for its W1C: the sensor interface's lane-0
 * request (+0x38 = 1) acknowledged on global0 bit 10, which the sensor
 * module's stop before a live-view restart waits 150 ticks for (camera
 * error 0x40 on timeout; see the attachment section). After those come
 * ../z9-qemu's capture models, its capture profile's list, and
 * z63-still-capture: a release takes the still through engine 0x150c, the
 * D980 writer, 0x153, 0x151, the 0x1543 NV16 outputs and the JPEG cores,
 * and the camera's own record path writes DCIM/xxxNZ6_3/DSC_nnnn.JPG to
 * the card (-machine cfexpress=on and an NVMe drive on dw-pcie). It does
 * so with the shutter type (custom setting d6) at "electronic shutter";
 * at "auto", "mechanical" and "electronic front-curtain" the image takes a
 * path this board does not complete yet (git log, "the still's capture
 * job ends"). -machine z9-capture-props= replaces the list
 * (items separated by ';'). The statistics and RAW models need an
 * NZ9RAW1 Bayer file: -machine z9-capture-raw=<path>; z63-tools/make_raw.py
 * writes a synthetic one. That picture is an input chosen for the run, not
 * anything the camera's sensor produces.
 */

#ifndef HW_ARM_NIKON_Z63_Z9LAB_H
#define HW_ARM_NIKON_Z63_Z9LAB_H

Object *z63_z9lab_new(Object *owner, DeviceState *gic, uint64_t ram_size,
                      MemoryRegion *dram, MemoryRegion *buffer_ext,
                      const char *props, Error **errp);
bool z63_z9lab_read(Object *obj, hwaddr addr, unsigned size,
                    uint64_t *value);
bool z63_z9lab_write(Object *obj, hwaddr addr, uint64_t value,
                     unsigned size);
uint64_t z63_z9lab_misses(Object *obj);
bool z63_z9lab_set_sensor_image(Object *obj, const char *spec, Error **errp);
char *z63_z9lab_get_sensor_image(Object *obj);
char *z63_z9lab_get_sensor_status(Object *obj);
bool z63_z9lab_set_focus_link(Object *obj, bool enabled);
bool z63_z9lab_get_focus_link(Object *obj);
double z63_z9lab_update_focus(Object *obj, int32_t focus_pos, int32_t focus_max,
                              uint32_t *out_idx, uint32_t *out_count);
int z63_z9lab_video_main_dma_snapshot(Object *obj, uint64_t src, uint64_t span, uint8_t **out);
bool z63_z9lab_sample_rgb_chw(Object *obj, uint8_t *out_chw, unsigned w, unsigned h);
bool z63_z9lab_load_image_rgb_hwc(const char *path, uint8_t *out_hwc, unsigned dst_w, unsigned dst_h);
bool z63_z9lab_wave5_enc_progress(Object *obj, uint64_t *pictures, unsigned *fps_n, unsigned *fps_d);

static const char z63_z9lab_default_props[] =
    "bootstrap-fixtures=on;"
    "image-bank-model=on;"
    "engine150c-control-model=on;"
    "event1508-front-model=on;"
    "event1508-aux-model=on;"
    "event1508-aux1-model=on;"
    "event1508-aux-config-model=on;"
    "event1508-aux-status-input=0:0:0:0:0:0:0:0;"
    "event1508-channel-model=on;"
    "event1508-timing-model=on;"
    "event1508-timing-period-ns=33333333;"
    "event1508-global1-model=on;"
    "event1508-global0-model=on;"
    "event1508-global0-paired-boundary=on;"
    "config1524-model=on;"
    "primary-metadata14c-input=1;"
    "primary19d-config-model=on;"
    "primary19bc-config-model=on;"
    "primary194-config-model=on;"
    "primary194-submit-model=on;"
    "primary19bc-submit-model=on;"
    "primary19d-submit-model=on;"
    "config1524-control100-input=0;"
    "engine1524-control-model=on;"
    "engine1524-mvd-model=on;"
    "event1508-group-model=on;"
    "config150d-model=on;"
    "secondary150d-submit-model=on;"
    "primary-parameter-control-model=on;"
    "task1500-control-model=on;"
    "engine1543-control-model=on;"
    "engine151-control-model=on;"
    "engine152-control-model=on;"
    "primary19bc-zero-results-input=on;"
    "pipeline-aux-zero-input=on;"
    "raw-pipeline-model=on;"
    "raw-pipeline-1514-completion-model=on;"
    "engine150d-control-model=on;"
    "engine150c-stop-model=on;"
    "zr-primary-bank1-model=on;"
    "statistics-model=on;"
    "primary-empty-end-model=on;"
    "engine150c-bit2-model=on;"
    "stream154c-stop-model=on;"
    "event1508-stop-model=on;"
    "engine150d-readback-input=0:0:0:0:0;"
    "multi-io-counter-model=on;"
    "event1508-global0-bit10-model=on;"
    "event1508-global0-bit26-model=on;"
    "z63-boundary-ms=33;"
    "z63-150c-frame-end=on;"
    "z63-150c-path2-end=on;"
    "z63-sensor-vd=on;"
    "z63-1508-lane0-ack=on;"
    /* The still: ../z9-qemu's capture models (its capture profile's list)
     * and z63-still-capture (attachment section). */
    "event1508-secondary-timing-model=on;"
    "primary-d980-config-model=on;"
    "primary-d980-stream-model=on;"
    "engine152c-config-model=on;"
    "engine152c-request-model=on;"
    "engine151-raw-output-model=on;"
    "engine1544-config-model=on;"
    "engine1544-neutral-copy-model=on;"
    "engine1540-descriptors-model=on;"
    "engine1540-parameters-model=on;"
    "engine1540-control-model=on;"
    "engine1540-frame-pass-model=on;"
    "engine1540-lossless14-model=on;"
    "engine1540-alternate-bank-model=on;"
    "primary-stopped-source-reset-model=on;"
    "primary-reset-parameter-retention-model=on;"
    "primary20-empty-reset-model=on;"
    "primary-d980-packed14-model=on;"
    "primary-d980-single-frame-model=on;"
    "primary-d980-source-notify-model=on;"
    "raw-source-boundary-model=on;"
    "primary-d980-prepared-start-model=on;"
    "primary-d980-channel-boundary-model=on;"
    "primary-capture-direct-stop-model=on;"
    "engine1543-capture-control-model=on;"
    "engine15e2-config-model=on;"
    "engine153-config-model=on;"
    "engine153-inplace-identity-model=on;"
    "engine153-alternate-bank-model=on;"
    "engine153-deferred-input-model=on;"
    "engine151-capture-pixels-model=on;"
    "engine151-average-result-model=on;"
    "engine15e2-jpeg-model=on;"
    "engine15e2-deferred-input-model=on;"
    "engine15e2-limit-disabled-model=on;"
    "engine15e2-result474-model=on;"
    "engine15e2-preflight-model=on;"
    "capture-nv16-pipeline-model=on;"
    "engine1542-ram-input-control-model=on;"
    "capture-thumbnail-nv16-model=on;"
    "capture-stream-rearm-model=on;"
    "engine1543-stop-ack-model=on;"
    "primary-d980-frame-completion-model=on;"
    "z63-still-capture=on;"
    /* Playback: the JPEG cores' decode mode (attachment section). */
    "z63-jpeg-decode=on;"
    /* Video liveview & recording: enable hot photo<->video lever switching
     * and Wave5 H.265 recording without crashing at 0x15432004 (START). */
    "backend-program-epoch-model=on;"
    "engine151-active-program-model=on;"
    "engine151-video-stream-model=on;"
    "engine152c-stream-copy-model=on;"
    "engine152c-stream-receiver-model=on;"
    "engine1543-video-control-model=on;"
    "engine1543-retained-start-model=on;"
    "event1508-programmed-clock-model=on;"
    "raw-pipeline-151c-completion-model=on;"
    "task1500-global-pulse-model=on;"
    "video-backend-drain-model=on;"
    "video-forced-stop-model=on;"
    "video-initial-reset-model=on;"
    "video-main-output-model=on;"
    "video-nr-reset-model=on;"
    "video-peripheral-control-model=on;"
    "video-preview-ram-model=on;"
    "video-primary-boundaries-model=on;"
    "video-primary-input-boundary-model=on;"
    "video-processing-config-model=on;"
    "video-raw-packet-ring-model=on;"
    "video-raw-queued-input-model=on;"
    "video-raw-receiver-banks-model=on;"
    "video-raw-transport-model=on;"
    "video-receiver-before-supplier-model=on;"
    "video-secondary-isp-model=on;"
    "video-secondary-parallel-model=on;"
    "video-secondary-sensor-model=on;"
    "video-secondary-source-end-model=on;"
    "video-source-end-model=on;"
    "video-source-ram-model=on;"
    "video-yuv-output-events-model=on;"
    "wave5-host-codec-diagnostic=on;"
    "wave5-host-decoder-diagnostic=on;"
    "wave5-lossless=off;"
    "wave5-irq=120;"
    "wave5-vpu-model=on;"
    "yuvcmp-channels-model=on;"
    "yuvcmp-config-model=on";

#define Z63_Z9LAB_LO 0x15000000ULL
#define Z63_Z9LAB_HI 0x16100000ULL
/* The multi-IO timer block, ../z9-qemu's multi-io-counter-model: channel
 * interrupt registers at 0x0e000100 + n * 0x100, the global enables at
 * 0x0e001000.. and channel configuration at 0x0e001100 + n * 0x100. The
 * sensor power-up sequence (sub_4115EDF4) times each of its steps on
 * channel 5 and waits for its interrupt without a timeout. */
#define Z63_Z9LAB_MIO_LO 0x0e000000ULL
#define Z63_Z9LAB_MIO_HI 0x0e002000ULL
/* The PCIe ports' link wrappers (../z9-qemu's pcie_wrapper_word, link
 * input +0xb4 and legacy-interrupt status +0xe8), with -machine
 * cfexpress=on only. */
#define Z63_Z9LAB_PCIEW_LO 0x17b00000ULL
#define Z63_Z9LAB_PCIEW_HI 0x17c00000ULL
/* The video reset and peripheral-select block (../zr-qemu's
 * video-initial-reset, video-nr-reset and video-peripheral-control models:
 * the seven-bit hold/release bundle at 0x0d154348/0x0d154248, video reset
 * 15 and the NR mask at 0x0d154240/0x0d154340, and the peripheral
 * selection at 0x0d154150 with its acknowledgement at 0x0d154030). This
 * board has a reset window of its own over the same page; the model is
 * asked first and declines everything but the offsets above, so the
 * window still answers the rest. Without this, a movie recording stops
 * the machine at the second step of its start sequence. */
#define Z63_Z9LAB_VRES_LO 0x0d154000ULL
#define Z63_Z9LAB_VRES_HI 0x0d155000ULL
#define Z63_Z9LAB_PAGES  (((Z63_Z9LAB_HI - Z63_Z9LAB_LO) >> 12) + \
                          ((Z63_Z9LAB_MIO_HI - Z63_Z9LAB_MIO_LO) >> 12) + \
                          ((Z63_Z9LAB_VRES_HI - Z63_Z9LAB_VRES_LO) >> 12) + \
                          ((Z63_Z9LAB_PCIEW_HI - Z63_Z9LAB_PCIEW_LO) >> 12))

static Object *z63_z9lab;   /* NULL unless -machine z9-capture=on */
static bool z63_z9lab_pcie; /* -machine cfexpress=on: the PCIe port-2 models */
static unsigned long *z63_z9lab_named;

/* The capture ranges, less the display unit/complex (0x15480000..
 * 0x154bffff) and graphics (0x15540000..0x1555ffff), which are this
 * board's. */
static bool z63_z9lab_range(hwaddr addr)
{
    if (addr >= Z63_Z9LAB_MIO_LO && addr < Z63_Z9LAB_MIO_HI) {
        return true;
    }
    if (z63_z9lab_pcie && addr >= Z63_Z9LAB_PCIEW_LO &&
        addr < Z63_Z9LAB_PCIEW_HI) {
        return true;                /* the PCIe link wrappers */
    }
    if (addr >= Z63_Z9LAB_VRES_LO && addr < Z63_Z9LAB_VRES_HI) {
        return true;                /* video reset / peripheral select */
    }
    return addr >= Z63_Z9LAB_LO && addr < Z63_Z9LAB_HI &&
           !(addr >= 0x15480000 && addr < 0x154c0000) &&
           !(addr >= 0x15540000 && addr < 0x15560000);
}

static void z63_z9lab_name(hwaddr addr, bool write, uint64_t value)
{
    unsigned capture = (Z63_Z9LAB_HI - Z63_Z9LAB_LO) >> 12;
    unsigned mio = (Z63_Z9LAB_MIO_HI - Z63_Z9LAB_MIO_LO) >> 12;
    unsigned vres = (Z63_Z9LAB_VRES_HI - Z63_Z9LAB_VRES_LO) >> 12;
    unsigned page = addr >= Z63_Z9LAB_PCIEW_LO ?
                        capture + mio + vres +
                        ((addr - Z63_Z9LAB_PCIEW_LO) >> 12) :
                    addr >= Z63_Z9LAB_LO ? (addr - Z63_Z9LAB_LO) >> 12 :
                    addr >= Z63_Z9LAB_MIO_LO ?
                        capture + ((addr - Z63_Z9LAB_MIO_LO) >> 12) :
                    capture + mio + ((addr - Z63_Z9LAB_VRES_LO) >> 12);

    if (!test_and_set_bit(page, z63_z9lab_named)) {
        error_report("Z63_Z9LAB: page 0x%" HWADDR_PRIx " answered by "
                     "../z9-qemu's model (first: %s 0x%" HWADDR_PRIx
                     " = 0x%" PRIx64 ", pc=0x%" PRIx64 ")",
                     addr & ~(hwaddr)0xfff, write ? "write" : "read", addr,
                     value, current_cpu ? ARM_CPU(current_cpu)->env.pc : 0);
    }
}

static bool z63_front_read(hwaddr addr, unsigned size, uint64_t *value)
{
    if (!z63_z9lab || !z63_z9lab_range(addr) ||
        !z63_z9lab_read(z63_z9lab, addr, size, value)) {
        return false;
    }
    z63_z9lab_name(addr, false, *value);
    return true;
}

static bool z63_front_write(hwaddr addr, uint64_t value, unsigned size)
{
    if (!z63_z9lab || !z63_z9lab_range(addr) ||
        !z63_z9lab_write(z63_z9lab, addr, value, size)) {
        return false;
    }
    z63_z9lab_name(addr, true, value);
    return true;
}

/* -machine cfexpress=on: ../z9-qemu's PCIe port-2 adapter (nikon-z9-pcie.h;
 * the attachment section explains the port). */
static const char z63_z9lab_cfexpress_props[] =
    "pcie-dbi-model=on;"
    "pcie-link-diagnostic-mask=4;"
    "pcie-ram-dma-input=on;"
    "pcie-intx-model=on;";

static bool z63_z9lab_init(Object *owner, DeviceState *gic, uint64_t ram_size,
                           MemoryRegion *dram, MemoryRegion *buffer_ext,
                           bool cfexpress, const char *props,
                           const char *raw, Error **errp)
{
    g_autofree char *all = g_strdup_printf("%s;%sstatistics-raw=%s",
                                           props && *props ? props :
                                           z63_z9lab_default_props,
                                           cfexpress ?
                                           z63_z9lab_cfexpress_props : "",
                                           raw ? raw : "");

    if (!raw || !*raw) {
        error_setg(errp, "z9-capture=on needs z9-capture-raw=<NZ9RAW1 file> "
                   "(z63-tools/make_raw.py writes one)");
        return false;
    }
    z63_z9lab = z63_z9lab_new(owner, gic, ram_size, dram, buffer_ext, all,
                              errp);
    if (!z63_z9lab) {
        return false;
    }
    z63_z9lab_pcie = cfexpress;
    z63_z9lab_named = bitmap_new(Z63_Z9LAB_PAGES);
    return true;
}

double z63_z9lab_statistics_mean(Object *obj);
uint64_t z63_z9lab_raw_pipeline_frames(Object *obj);
uint64_t z63_z9lab_video_plane_uid(Object *obj, hwaddr yp, hwaddr cp,
                                   size_t ylen, size_t clen);
void z63_z9lab_set_vga_invalidate_cb(Object *obj,
                                     void (*cb)(void *, hwaddr, hwaddr),
                                     void *opaque);
void z63_z9lab_invalidate_raw_ring_range(Object *obj, hwaddr phys, hwaddr len);
bool z63_z9lab_engine1524_sad_info(Object *obj, uint64_t *jobs,
                                   uint32_t *vectors, uint32_t *cells,
                                   double *mean_dx, double *mean_dy,
                                   uint64_t *mean_err);
void z63_z9lab_reset(Object *obj);

#endif /* HW_ARM_NIKON_Z63_Z9LAB_H */
