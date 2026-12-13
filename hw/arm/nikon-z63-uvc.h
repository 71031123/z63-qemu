/*
 * Nikon Z 6III -- USB-UVC 1.0 runtime video streaming bridge over USB/IP.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Activated only when `-machine usb-uvc=on` is passed (default: off, keeping
 * the DWC3 MTP/PTP/gphoto2 path 100% untouched).
 *
 * Design:
 *   - Uses genuine Z6III v2.00 USB-UVC 1.0 descriptors (VID=0x04B0, PID=0x0454,
 *     IAD 0xEF/0x02/0x01, IF0 VideoControl 0x0E/0x01 + EP 0x83 Interrupt IN,
 *     IF1 VideoStreaming 0x0E/0x02 + EP 0x81 Bulk IN mps=512, 1280x720@30fps
 *     MJPEG).
 *   - Implements full 26-byte UVC 1.0 VS_PROBE_CONTROL / VS_COMMIT_CONTROL
 *     negotiation (SET_CUR / GET_CUR / GET_MIN / GET_MAX / GET_RES / GET_LEN /
 *     GET_INFO / GET_DEF) with strict validation (invalid format/frame/length
 *     returns -EPIPE STALL; Bulk-IN before COMMIT returns -EPIPE STALL).
 *   - Encodes live frames from Z63Scanout (ARGB32) via libjpeg into Baseline
 *     1280x720 MJPEG (FFD8..FFD9) only while streaming, and packetizes them on
 *     EP 0x81 Bulk-IN with 2-byte UVC payload headers (EOH, toggling FID, EOF)
 *     in up to 128 KiB chunks.
 */

#ifndef HW_ARM_NIKON_Z63_UVC_H
#define HW_ARM_NIKON_Z63_UVC_H

#include <errno.h>
#include <setjmp.h>
#include <jpeglib.h>

#define Z63_UVC_WIDTH               1280u
#define Z63_UVC_HEIGHT              720u
#define Z63_UVC_FRAME_INTERVAL      333333u     /* 30 fps (100 ns units) */
#define Z63_UVC_MAX_FRAME_SIZE      0x00097E00u /* 622,080 B (Z6III 720p) */
#define Z63_UVC_MAX_PAYLOAD_SIZE    0x00020000u /* 131,072 B (128 KiB) */
#define Z63_UVC_CTRL_LEN            26u         /* UVC 1.0 probe/commit size */
#define Z63_UVC_JPEG_QUALITY        80
#define Z63_UVC_MAX_PENDING_URBS    64u         /* Aligned with Z63_USBIP_MAX_URBS */

/* UVC Class-Specific Request Codes */
#define Z63_UVC_SET_CUR             0x01
#define Z63_UVC_GET_CUR             0x81
#define Z63_UVC_GET_MIN             0x82
#define Z63_UVC_GET_MAX             0x83
#define Z63_UVC_GET_RES             0x84
#define Z63_UVC_GET_LEN             0x85
#define Z63_UVC_GET_INFO            0x86
#define Z63_UVC_GET_DEF             0x87

/* UVC VideoControl / VideoStreaming Control Selectors */
#define Z63_UVC_VC_REQUEST_ERROR_CODE_CONTROL   0x02
#define Z63_UVC_VS_PROBE_CONTROL                0x01
#define Z63_UVC_VS_COMMIT_CONTROL               0x02

/* USB/IP reply callbacks provided by Z63UsbHost */
typedef void (*Z63UvcSendRetSubmitFn)(void *opaque, uint32_t seqnum,
                                      int status, const uint8_t *data,
                                      uint32_t actual, bool is_in);
typedef void (*Z63UvcSendRetUnlinkFn)(void *opaque, uint32_t seqnum,
                                      int status);

typedef struct Z63UvcPendingUrb {
    QTAILQ_ENTRY(Z63UvcPendingUrb) link;
    uint32_t seqnum;
    uint32_t len;
} Z63UvcPendingUrb;

typedef struct Z63UvcJpegErr {
    struct jpeg_error_mgr pub;
    jmp_buf jmp;
} Z63UvcJpegErr;

typedef struct Z63Uvc {
    bool enabled;               /* -machine usb-uvc=on */
    bool cable_connected;       /* mirrors usb-cable */
    bool streaming;             /* true after valid VS_COMMIT SET_CUR */
    uint8_t config_val;         /* 0 or 1 */
    uint8_t fid;                /* UVC payload header Frame ID (0/1 toggle) */
    uint8_t last_error;         /* VC_REQUEST_ERROR_CODE_CONTROL */

    uint8_t probe[Z63_UVC_CTRL_LEN];
    uint8_t commit[Z63_UVC_CTRL_LEN];

    /* Latest encoded MJPEG frame (produced on scanout callback) */
    uint8_t *rgb_buf;           /* Z63_UVC_WIDTH * Z63_UVC_HEIGHT * 3 */
    uint8_t *jpeg_buf;
    size_t jpeg_len;
    uint64_t scanout_frames;
    uint64_t encoded_seq;

    /* Currently transmitting MJPEG frame (immutable until fully sent) */
    uint8_t *tx_buf;
    size_t tx_len;
    size_t tx_off;
    uint64_t last_sent_seq;

    /* Telemetry counters */
    uint64_t probe_count;
    uint64_t commit_count;
    uint64_t frames_encoded;
    uint64_t frames_sent;
    uint64_t chunks_sent;
    uint64_t stalls;
    uint64_t disconnects;

    /* Pending EP 0x81 Bulk-IN URBs waiting for next scanout frame */
    QTAILQ_HEAD(, Z63UvcPendingUrb) pending_bulk;
    uint32_t pending_bulk_count;

    /* Host USB/IP reply transport */
    void *host_opaque;
    Z63UvcSendRetSubmitFn send_ret_submit;
    Z63UvcSendRetUnlinkFn send_ret_unlink;
} Z63Uvc;

/* Genuine Nikon Z6III v2.00 USB 2.10 UVC Device Descriptor (EA 0x42b6b558) */
static const uint8_t z63_uvc_dev_desc[18] = {
    0x12, 0x01, 0x10, 0x02, /* bLength=18, DEVICE, bcdUSB=0x0210 */
    0xEF, 0x02, 0x01, 0x40, /* Misc/Common/IAD, bMaxPacketSize0=64 */
    0xB0, 0x04, 0x54, 0x04, /* VID=0x04B0 (Nikon), PID=0x0454 (Z6III) */
    0x00, 0x01,             /* bcdDevice=0x0100 */
    0x01, 0x02, 0x03, 0x01, /* iMfg=1, iProd=2, iSer=3, bNumConfig=1 */
};

/*
 * Z6III UVC 1.0 Configuration Descriptor (166 bytes = 0x00A6):
 *   Config (9) + IAD (8) +
 *   IF0 VC (9) + VC_HDR(13) + VC_IT(18) + VC_PU(11) + VC_OT(9) + EP83(7) + CS_EP(5) +
 *   IF1 VS (9) + VS_IN_HDR(14) + VS_FMT_MJPEG(11) + VS_FRM_MJPEG(30) + VS_COLOR(6) + EP81(7)
 */
static const uint8_t z63_uvc_cfg_desc[166] = {
    /* Configuration Descriptor (9 B) */
    0x09, 0x02, 0xA6, 0x00, /* wTotalLength = 166 */
    0x02, 0x01, 0x00, 0xC0, /* bNumInterfaces=2, bConfigVal=1, SelfPowered */
    0x00,

    /* Interface Association Descriptor (8 B) */
    0x08, 0x0B, 0x00, 0x02, /* bFirstInterface=0, bInterfaceCount=2 */
    0x0E, 0x03, 0x00, 0x00, /* CC_VIDEO, SC_VIDEO_INTERFACE_COLLECTION */

    /* IF0: VideoControl Interface (9 B, EA 0x42b6b56a) */
    0x09, 0x04, 0x00, 0x00, 0x01, 0x0E, 0x01, 0x00, 0x00,

    /* VC_HEADER (13 B, EA 0x42b6b573, wTotalLength=51=0x0033) */
    0x0D, 0x24, 0x01, 0x00, 0x01, 0x33, 0x00,
    0x80, 0x8D, 0x5B, 0x00, /* dwClockFrequency = 6,000,000 Hz */
    0x01, 0x01,             /* bInCollection=1, baInterfaceNr[0]=1 */

    /* VC_INPUT_TERMINAL (18 B, EA 0x42b6b580, ID=1, ITT_CAMERA=0x0201) */
    0x12, 0x24, 0x02, 0x01, 0x01, 0x02, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00,

    /* VC_PROCESSING_UNIT (11 B, EA 0x42b6b592, ID=2, SourceID=1) */
    0x0B, 0x24, 0x05, 0x02, 0x01, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00,

    /* VC_OUTPUT_TERMINAL (9 B, EA 0x42b6b59d, ID=3, TT_STREAMING=0x0101) */
    0x09, 0x24, 0x03, 0x03, 0x01, 0x01, 0x00, 0x02, 0x00,

    /* EP 0x83 Interrupt IN (7 B, EA 0x42b6b5a6) + CS_ENDPOINT (5 B) */
    0x07, 0x05, 0x83, 0x03, 0x08, 0x00, 0x09,
    0x05, 0x25, 0x03, 0x08, 0x00,

    /* IF1: VideoStreaming Interface (9 B, EA 0x42b6b5b2) */
    0x09, 0x04, 0x01, 0x00, 0x01, 0x0E, 0x02, 0x00, 0x00,

    /* VS_INPUT_HEADER (14 B, wTotalLength=14+11+30+6=61=0x003D) */
    0x0E, 0x24, 0x01, 0x01, 0x3D, 0x00,
    0x81, 0x00, 0x03, 0x00, 0x00, 0x00, 0x01, 0x00,

    /* VS_FORMAT_MJPEG (11 B, FormatIndex=1, NumFrames=1) */
    0x0B, 0x24, 0x06, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00,

    /* VS_FRAME_MJPEG (30 B, FrameIndex=1, 1280x720 @ 30fps) */
    0x1E, 0x24, 0x07, 0x01, 0x00,
    0x00, 0x05,             /* wWidth = 1280 */
    0xD0, 0x02,             /* wHeight = 720 */
    0x00, 0x40, 0x19, 0x01, /* dwMinBitRate = 18,432,000 */
    0x00, 0x20, 0xE6, 0x08, /* dwMaxBitRate = 149,299,200 */
    0x00, 0x7E, 0x09, 0x00, /* dwMaxVideoFrameBufferSize = 622,080 */
    0x15, 0x16, 0x05, 0x00, /* dwDefaultFrameInterval = 333,333 */
    0x01,                   /* bFrameIntervalType = 1 (discrete) */
    0x15, 0x16, 0x05, 0x00, /* dwFrameInterval[0] = 333,333 */

    /* VS_COLORFORMAT (6 B, EA 0x42b6b5bb, BT.709) */
    0x06, 0x24, 0x0D, 0x01, 0x01, 0x04,

    /* EP 0x81 Bulk IN (7 B, EA 0x42b6b61a, mps=512) */
    0x07, 0x05, 0x81, 0x02, 0x00, 0x02, 0x00,
};

static void z63_uvc_fill_default_ctrl(uint8_t buf[Z63_UVC_CTRL_LEN])
{
    memset(buf, 0, Z63_UVC_CTRL_LEN);
    stw_le_p(buf + 0, 0x0001);                    /* bmHint */
    buf[2] = 1;                                   /* bFormatIndex */
    buf[3] = 1;                                   /* bFrameIndex */
    stl_le_p(buf + 4, Z63_UVC_FRAME_INTERVAL);    /* dwFrameInterval */
    stl_le_p(buf + 18, Z63_UVC_MAX_FRAME_SIZE);   /* dwMaxVideoFrameSize */
    stl_le_p(buf + 22, Z63_UVC_MAX_PAYLOAD_SIZE); /* dwMaxPayloadTransferSize */
}

static void z63_uvc_init(Z63Uvc *u, bool enabled, bool cable_connected)
{
    memset(u, 0, sizeof(*u));
    u->enabled = enabled;
    u->cable_connected = cable_connected;
    QTAILQ_INIT(&u->pending_bulk);
    z63_uvc_fill_default_ctrl(u->probe);
    z63_uvc_fill_default_ctrl(u->commit);
}

static bool z63_uvc_ready(const Z63Uvc *u)
{
    return u && u->enabled && u->cable_connected && u->scanout_frames > 0;
}

static void z63_uvc_fail_pending(Z63Uvc *u, int status, bool notify)
{
    Z63UvcPendingUrb *urb;

    while ((urb = QTAILQ_FIRST(&u->pending_bulk)) != NULL) {
        QTAILQ_REMOVE(&u->pending_bulk, urb, link);
        if (u->pending_bulk_count > 0) {
            u->pending_bulk_count--;
        }
        if (notify && u->send_ret_submit) {
            u->send_ret_submit(u->host_opaque, urb->seqnum, status,
                               NULL, 0, true);
        }
        g_free(urb);
    }
    u->pending_bulk_count = 0;
}

static void z63_uvc_reset_stream(Z63Uvc *u)
{
    u->streaming = false;
    u->tx_len = 0;
    u->tx_off = 0;
    g_free(u->tx_buf);
    u->tx_buf = NULL;
    z63_uvc_fail_pending(u, -EPIPE, true);
}

static void z63_uvc_reset(Z63Uvc *u)
{
    if (!u) {
        return;
    }
    z63_uvc_fail_pending(u, -ESHUTDOWN, true);
    z63_uvc_reset_stream(u);
    u->config_val = 0;
    u->fid = 0;
    u->last_error = 0;
    z63_uvc_fill_default_ctrl(u->probe);
    z63_uvc_fill_default_ctrl(u->commit);
    g_free(u->jpeg_buf);
    u->jpeg_buf = NULL;
    u->jpeg_len = 0;
    u->scanout_frames = 0;
    u->encoded_seq = 0;
    u->last_sent_seq = 0;
}

static void z63_uvc_set_cable(Z63Uvc *u, bool connected)
{
    if (!u) {
        return;
    }
    bool prev = u->cable_connected;
    u->cable_connected = connected;
    if (prev && !connected) {
        u->disconnects++;
        z63_uvc_fail_pending(u, -ESHUTDOWN, true);
        z63_uvc_reset_stream(u);
    }
}

static void z63_uvc_usbip_close(Z63Uvc *u)
{
    if (!u) {
        return;
    }
    z63_uvc_fail_pending(u, -ESHUTDOWN, false);
    z63_uvc_reset_stream(u);
}

static void z63_uvc_jpeg_error_exit(j_common_ptr cinfo)
{
    Z63UvcJpegErr *err = (Z63UvcJpegErr *)cinfo->err;
    longjmp(err->jmp, 1);
}

/* Encode ARGB32 liveview frame into 1280x720 Baseline JPEG via libjpeg. */
static bool z63_uvc_encode_jpeg(Z63Uvc *u, const uint32_t *argb,
                                unsigned src_w, unsigned src_h)
{
    if (!argb || src_w == 0 || src_h == 0) {
        return false;
    }
    if (!u->rgb_buf) {
        u->rgb_buf = g_malloc((size_t)Z63_UVC_WIDTH * Z63_UVC_HEIGHT * 3);
    }

    /* Fast nearest-neighbor scaling from scanout ARGB32 to 1280x720 RGB24 */
    for (unsigned y = 0; y < Z63_UVC_HEIGHT; y++) {
        unsigned sy = (unsigned)(((uint64_t)y * src_h) / Z63_UVC_HEIGHT);
        const uint32_t *src_row = argb + (size_t)sy * src_w;
        uint8_t *dst_row = u->rgb_buf + (size_t)y * Z63_UVC_WIDTH * 3;
        for (unsigned x = 0; x < Z63_UVC_WIDTH; x++) {
            unsigned sx = (unsigned)(((uint64_t)x * src_w) / Z63_UVC_WIDTH);
            uint32_t px = src_row[sx];
            dst_row[x * 3 + 0] = (uint8_t)(px >> 16);
            dst_row[x * 3 + 1] = (uint8_t)(px >> 8);
            dst_row[x * 3 + 2] = (uint8_t)(px);
        }
    }

    struct jpeg_compress_struct cinfo;
    Z63UvcJpegErr jerr;
    unsigned char *out_mem = NULL;
    unsigned long out_size = 0;

    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = z63_uvc_jpeg_error_exit;
    if (setjmp(jerr.jmp)) {
        jpeg_destroy_compress(&cinfo);
        free(out_mem);
        return false;
    }

    jpeg_create_compress(&cinfo);
    jpeg_mem_dest(&cinfo, &out_mem, &out_size);
    cinfo.image_width = Z63_UVC_WIDTH;
    cinfo.image_height = Z63_UVC_HEIGHT;
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;
    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, Z63_UVC_JPEG_QUALITY, TRUE);
    jpeg_start_compress(&cinfo, TRUE);

    while (cinfo.next_scanline < cinfo.image_height) {
        JSAMPROW row = u->rgb_buf +
                       (size_t)cinfo.next_scanline * Z63_UVC_WIDTH * 3;
        jpeg_write_scanlines(&cinfo, &row, 1);
    }
    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);

    if (!out_mem || out_size < 4 || out_size > Z63_UVC_MAX_FRAME_SIZE) {
        free(out_mem);
        return false;
    }

    g_free(u->jpeg_buf);
    u->jpeg_buf = g_malloc(out_size);
    memcpy(u->jpeg_buf, out_mem, out_size);
    u->jpeg_len = (size_t)out_size;
    free(out_mem);

    u->encoded_seq++;
    u->frames_encoded++;
    return true;
}

/* Send one Bulk-IN chunk (2B UVC header + MJPEG slice) for queued URBs. */
static void z63_uvc_pump_bulk(Z63Uvc *u)
{
    while (!QTAILQ_EMPTY(&u->pending_bulk)) {
        if (!u->cable_connected) {
            z63_uvc_fail_pending(u, -ESHUTDOWN, true);
            return;
        }
        if (!u->streaming) {
            z63_uvc_fail_pending(u, -EPIPE, true);
            return;
        }
        /* Load next complete encoded frame if idle */
        if (u->tx_off >= u->tx_len) {
            if (!u->jpeg_buf || u->jpeg_len == 0 ||
                u->encoded_seq <= u->last_sent_seq) {
                /* Wait for next real scanout frame */
                return;
            }
            g_free(u->tx_buf);
            u->tx_buf = g_malloc(u->jpeg_len);
            memcpy(u->tx_buf, u->jpeg_buf, u->jpeg_len);
            u->tx_len = u->jpeg_len;
            u->tx_off = 0;
            u->last_sent_seq = u->encoded_seq;
        }

        Z63UvcPendingUrb *urb = QTAILQ_FIRST(&u->pending_bulk);
        QTAILQ_REMOVE(&u->pending_bulk, urb, link);
        if (u->pending_bulk_count > 0) {
            u->pending_bulk_count--;
        }

        uint32_t max_pkt = MIN(urb->len, Z63_UVC_MAX_PAYLOAD_SIZE);
        if (max_pkt < 2) {
            u->stalls++;
            if (u->send_ret_submit) {
                u->send_ret_submit(u->host_opaque, urb->seqnum, -EINVAL,
                                   NULL, 0, true);
            }
            g_free(urb);
            continue;
        }

        size_t remain = u->tx_len - u->tx_off;
        size_t payload = MIN(remain, (size_t)(max_pkt - 2));
        bool is_last = (u->tx_off + payload >= u->tx_len);

        uint8_t *pkt = g_malloc(2 + payload);
        pkt[0] = 0x02; /* bHeaderLength = 2 */
        pkt[1] = 0x80 | (is_last ? 0x02 : 0x00) | (u->fid & 0x01);
        memcpy(pkt + 2, u->tx_buf + u->tx_off, payload);
        u->tx_off += payload;
        u->chunks_sent++;

        if (is_last) {
            u->fid ^= 1;
            u->frames_sent++;
        }

        if (u->send_ret_submit) {
            u->send_ret_submit(u->host_opaque, urb->seqnum, 0,
                               pkt, (uint32_t)(2 + payload), true);
        }
        g_free(pkt);
        g_free(urb);
    }
}

/* Called from Z63Scanout at the end of z63_scanout_frame(). */
static void z63_uvc_on_scanout_frame(void *opaque, const uint32_t *argb,
                                     unsigned w, unsigned h,
                                     uint64_t scanout_seq)
{
    Z63Uvc *u = opaque;

    if (!u || !u->enabled) {
        return;
    }
    u->scanout_frames = scanout_seq;
    if (!u->streaming || !u->cable_connected) {
        return;
    }
    if (z63_uvc_encode_jpeg(u, argb, w, h)) {
        z63_uvc_pump_bulk(u);
    }
}

/* Helper to construct UTF-16LE USB String Descriptor */
static uint32_t z63_uvc_make_string_desc(uint8_t idx, uint8_t *out,
                                         uint32_t max_len)
{
    if (idx == 0) {
        const uint8_t lang[4] = { 0x04, 0x03, 0x09, 0x04 };
        uint32_t n = MIN(max_len, (uint32_t)sizeof(lang));
        memcpy(out, lang, n);
        return n;
    }
    const char *str = NULL;
    switch (idx) {
    case 1: str = "NIKON"; break;
    case 2: str = "NIKON DSC Z6_3"; break;
    case 3: str = "000000000001"; break;
    default: return 0;
    }
    size_t slen = strlen(str);
    uint32_t total = (uint32_t)(2 + slen * 2);
    uint8_t tmp[64];
    tmp[0] = (uint8_t)total;
    tmp[1] = 0x03;
    for (size_t i = 0; i < slen; i++) {
        tmp[2 + i * 2] = (uint8_t)str[i];
        tmp[2 + i * 2 + 1] = 0x00;
    }
    uint32_t n = MIN(max_len, total);
    memcpy(out, tmp, n);
    return n;
}

static void z63_uvc_handle_control(Z63Uvc *u, uint32_t seqnum,
                                   const uint8_t setup[8],
                                   const uint8_t *out_data, uint32_t out_len)
{
    uint8_t bmReqType = setup[0];
    uint8_t bRequest = setup[1];
    uint16_t wValue = lduw_le_p(setup + 2);
    uint16_t wIndex = lduw_le_p(setup + 4);
    uint16_t wLength = lduw_le_p(setup + 6);
    bool is_in = (bmReqType & 0x80) != 0;
    uint8_t req_type = (bmReqType >> 5) & 0x03; /* 0=Std, 1=Class */

    uint8_t reply[256];
    uint32_t reply_len = 0;
    int status = 0;

    if (!u->cable_connected) {
        status = -ESHUTDOWN;
        goto done;
    }

    if (req_type == 0) {
        /* Standard USB requests */
        if (bRequest == 0x06 && is_in) {
            /* GET_DESCRIPTOR */
            uint8_t dtype = wValue >> 8;
            uint8_t didx = wValue & 0xFF;
            if (dtype == 0x01 && didx == 0) {
                reply_len = MIN((uint32_t)wLength,
                                (uint32_t)sizeof(z63_uvc_dev_desc));
                memcpy(reply, z63_uvc_dev_desc, reply_len);
            } else if (dtype == 0x02 && didx == 0) {
                reply_len = MIN((uint32_t)wLength,
                                (uint32_t)sizeof(z63_uvc_cfg_desc));
                memcpy(reply, z63_uvc_cfg_desc, reply_len);
            } else if (dtype == 0x03) {
                reply_len = z63_uvc_make_string_desc(
                    didx, reply, MIN((uint32_t)wLength, (uint32_t)sizeof(reply)));
                if (reply_len == 0) {
                    status = -EPIPE;
                }
            } else {
                status = -EPIPE;
            }
        } else if (bRequest == 0x09 && !is_in) {
            /* SET_CONFIGURATION */
            uint8_t cfg = wValue & 0xFF;
            if (cfg == 0 || cfg == 1) {
                u->config_val = cfg;
                if (cfg == 0) {
                    z63_uvc_reset_stream(u);
                }
            } else {
                status = -EPIPE;
            }
        } else if (bRequest == 0x08 && is_in && wLength >= 1) {
            /* GET_CONFIGURATION */
            reply[0] = u->config_val;
            reply_len = 1;
        } else if (bRequest == 0x0B && !is_in) {
            /* SET_INTERFACE (Bulk VS only uses alt=0) */
            if (wValue != 0) {
                status = -EPIPE;
            }
        } else if (bRequest == 0x0A && is_in && wLength >= 1) {
            /* GET_INTERFACE */
            reply[0] = 0;
            reply_len = 1;
        } else if (bRequest == 0x00 && is_in && wLength >= 2) {
            /* GET_STATUS */
            reply[0] = (bmReqType & 0x1F) == 0 ? 0x01 : 0x00; /* Self-powered */
            reply[1] = 0x00;
            reply_len = 2;
        } else if (bRequest == 0x01 && !is_in) {
            /* CLEAR_FEATURE (e.g. ENDPOINT_HALT) */
            status = 0;
        } else {
            status = -EPIPE;
        }
    } else if (req_type == 1) {
        /* UVC Class-Specific Interface Requests */
        uint8_t iface = wIndex & 0xFF;
        uint8_t cs = wValue >> 8;

        if (iface == 0) {
            /* IF0: VideoControl */
            if (cs == Z63_UVC_VC_REQUEST_ERROR_CODE_CONTROL &&
                bRequest == Z63_UVC_GET_CUR && is_in && wLength >= 1) {
                reply[0] = u->last_error;
                reply_len = 1;
            } else {
                u->last_error = 0x06; /* Invalid Control */
                status = -EPIPE;
            }
        } else if (iface == 1 &&
                   (cs == Z63_UVC_VS_PROBE_CONTROL ||
                    cs == Z63_UVC_VS_COMMIT_CONTROL)) {
            /* IF1: VideoStreaming PROBE / COMMIT */
            if (bRequest == Z63_UVC_SET_CUR && !is_in) {
                if (!out_data || out_len != Z63_UVC_CTRL_LEN ||
                    wLength != Z63_UVC_CTRL_LEN) {
                    u->last_error = 0x04; /* Out of Range */
                    status = -EPIPE;
                } else {
                    uint8_t fmt_idx = out_data[2];
                    uint8_t frm_idx = out_data[3];
                    if (fmt_idx != 1 || frm_idx != 1) {
                        u->last_error = 0x04; /* Out of Range */
                        status = -EPIPE;
                    } else {
                        uint8_t negotiated[Z63_UVC_CTRL_LEN];
                        z63_uvc_fill_default_ctrl(negotiated);
                        /* Preserve caller bmHint */
                        negotiated[0] = out_data[0];
                        negotiated[1] = out_data[1];
                        if (cs == Z63_UVC_VS_PROBE_CONTROL) {
                            memcpy(u->probe, negotiated, Z63_UVC_CTRL_LEN);
                            u->probe_count++;
                        } else {
                            memcpy(u->commit, negotiated, Z63_UVC_CTRL_LEN);
                            u->commit_count++;
                            u->streaming = true;
                            u->tx_len = 0;
                            u->tx_off = 0;
                        }
                        u->last_error = 0;
                    }
                }
            } else if (is_in && (bRequest == Z63_UVC_GET_CUR ||
                                 bRequest == Z63_UVC_GET_MIN ||
                                 bRequest == Z63_UVC_GET_MAX ||
                                 bRequest == Z63_UVC_GET_DEF)) {
                if (wLength < Z63_UVC_CTRL_LEN) {
                    u->last_error = 0x04;
                    status = -EPIPE;
                } else {
                    if (bRequest == Z63_UVC_GET_CUR) {
                        memcpy(reply,
                               cs == Z63_UVC_VS_PROBE_CONTROL ? u->probe
                                                              : u->commit,
                               Z63_UVC_CTRL_LEN);
                    } else {
                        z63_uvc_fill_default_ctrl(reply);
                    }
                    reply_len = Z63_UVC_CTRL_LEN;
                    u->last_error = 0;
                }
            } else if (is_in && bRequest == Z63_UVC_GET_RES &&
                       wLength >= Z63_UVC_CTRL_LEN) {
                memset(reply, 0, Z63_UVC_CTRL_LEN);
                reply_len = Z63_UVC_CTRL_LEN;
                u->last_error = 0;
            } else if (is_in && bRequest == Z63_UVC_GET_LEN && wLength >= 2) {
                stw_le_p(reply, Z63_UVC_CTRL_LEN);
                reply_len = 2;
                u->last_error = 0;
            } else if (is_in && bRequest == Z63_UVC_GET_INFO && wLength >= 1) {
                reply[0] = 0x03; /* Supports GET + SET */
                reply_len = 1;
                u->last_error = 0;
            } else {
                u->last_error = 0x07; /* Invalid Request */
                status = -EPIPE;
            }
        } else {
            u->last_error = 0x06;
            status = -EPIPE;
        }
    } else {
        status = -EPIPE;
    }

done:
    if (status == -EPIPE) {
        u->stalls++;
    }
    if (u->send_ret_submit) {
        uint32_t actual = status ? 0 : (is_in ? reply_len : out_len);
        u->send_ret_submit(u->host_opaque, seqnum, status,
                           is_in ? reply : NULL, actual, is_in);
    }
}

static void z63_uvc_usbip_submit(Z63Uvc *u, const uint8_t *hdr,
                                 uint8_t *data, uint32_t len)
{
    uint32_t seqnum = ldl_be_p(hdr + 4);
    uint32_t dir = ldl_be_p(hdr + 12);
    uint32_t ep = ldl_be_p(hdr + 16) & 0x0F;

    if (ep == 0) {
        z63_uvc_handle_control(u, seqnum, hdr + 40, data, len);
        g_free(data);
        return;
    }

    g_free(data);

    if (!u->cable_connected) {
        if (u->send_ret_submit) {
            u->send_ret_submit(u->host_opaque, seqnum, -ESHUTDOWN,
                               NULL, 0, dir == 1);
        }
        return;
    }

    /* EP 0x81: UVC Bulk IN VideoStreaming */
    if (ep == 1 && dir == 1) {
        if (!u->streaming) {
            u->stalls++;
            if (u->send_ret_submit) {
                u->send_ret_submit(u->host_opaque, seqnum, -EPIPE,
                                   NULL, 0, true);
            }
            return;
        }
        if (u->pending_bulk_count >= Z63_UVC_MAX_PENDING_URBS) {
            u->stalls++;
            if (u->send_ret_submit) {
                u->send_ret_submit(u->host_opaque, seqnum, -ENOSPC,
                                   NULL, 0, true);
            }
            return;
        }
        Z63UvcPendingUrb *urb = g_new0(Z63UvcPendingUrb, 1);
        urb->seqnum = seqnum;
        urb->len = len;
        QTAILQ_INSERT_TAIL(&u->pending_bulk, urb, link);
        u->pending_bulk_count++;
        z63_uvc_pump_bulk(u);
        return;
    }

    /* Unsupported endpoint */
    u->stalls++;
    if (u->send_ret_submit) {
        u->send_ret_submit(u->host_opaque, seqnum, -EPIPE,
                           NULL, 0, dir == 1);
    }
}

static void z63_uvc_usbip_unlink(Z63Uvc *u, const uint8_t *hdr)
{
    uint32_t seq = ldl_be_p(hdr + 4);
    uint32_t victim = ldl_be_p(hdr + 20);
    int status = 0;
    Z63UvcPendingUrb *urb, *next;

    QTAILQ_FOREACH_SAFE(urb, &u->pending_bulk, link, next) {
        if (urb->seqnum == victim) {
            QTAILQ_REMOVE(&u->pending_bulk, urb, link);
            if (u->pending_bulk_count > 0) {
                u->pending_bulk_count--;
            }
            g_free(urb);
            status = -ECONNRESET;
            break;
        }
    }
    if (u->send_ret_unlink) {
        u->send_ret_unlink(u->host_opaque, seq, status);
    }
}

static char *z63_uvc_format_state(const Z63Uvc *u)
{
    if (!u) {
        return g_strdup("none");
    }
    return g_strdup_printf(
        "enabled=%d cable=%d ready=%d streaming=%d config=%u "
        "scanout_frames=%" PRIu64 " frames_encoded=%" PRIu64
        " frames_sent=%" PRIu64 " chunks_sent=%" PRIu64
        " probe_count=%" PRIu64 " commit_count=%" PRIu64
        " stalls=%" PRIu64 " disconnects=%" PRIu64 " last_error=%u",
        u->enabled, u->cable_connected, z63_uvc_ready(u), u->streaming,
        u->config_val, u->scanout_frames, u->frames_encoded, u->frames_sent,
        u->chunks_sent, u->probe_count, u->commit_count, u->stalls,
        u->disconnects, u->last_error);
}

#endif /* HW_ARM_NIKON_Z63_UVC_H */
