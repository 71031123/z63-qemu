/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Functional external Bayer writer for the observed D980 mode2 profile.
 * Packed12 little-endian pairs and CFA-cell resampling are explicit lab
 * assumptions. Native format2/stride values alone do not prove the physical
 * wire packing, optical margins or actual sensor precision. */
static bool primary_d980_description(NikonZ9State *s, const uint32_t *c,
    unsigned slot, unsigned *width, unsigned *height, unsigned *stride,
    uint64_t *encoded, uint64_t *physical)
{
    *width = c[1] >> 16;
    *height = c[2] >> 16;
    *stride = c[4];
    unsigned bank = c[7];
    unsigned bits = c[0] == 1 && s->primary_d980_packed14_model ? 14 : 12;
    if (!s->raw_pixels || (c[0] != 2 && !(c[0] == 1 && s->primary_d980_packed14_model)) || (c[1] & 0xffff) || (c[2] & 0xffff) ||
        !*width || !*height || ((*width | *height) & 1) ||
        *width > NIKON_RAW_MAX_DIMENSION || *height > NIKON_RAW_MAX_DIMENSION ||
        (uint64_t)*width * *height > NIKON_RAW_MAX_SAMPLES ||
        *stride != ((((*width * bits + 7) / 8) + 31) & ~31u) ||
        (uint64_t)*stride * *height > 128 * MiB ||
        c[3] || c[5] != 1 || c[6] != 1 || c[8] != 1 || c[9] || c[10] || c[11] ||
        bank > 1 || slot > 3) {
        return false;
    }
    unsigned word = 12 + bank * 8 + slot * 2;
    *encoded = c[word] | ((uint64_t)c[word + 1] << 32);
    if (*encoded & 31) { return false; }
    return raw_pipeline_address(s, *encoded, (uint64_t)*stride * *height, physical);
}

static bool primary_d980_ready(NikonZ9State *s)
{
    unsigned w, h, pitch;
    uint64_t encoded, physical;
    const uint32_t *c = s->primary_d980_latched;
    if (!primary_d980_description(s, c, 0, &w, &h, &pitch, &encoded, &physical)) {
        return false;
    }
    unsigned bank = c[7];
    for (unsigned slot = 1; slot < 4; slot++) {
        unsigned word = 12 + bank * 8 + slot * 2;
        if ((c[word] || c[word + 1]) &&
            !primary_d980_description(s, c, slot, &w, &h, &pitch, &encoded, &physical)) {
            return false;
        }
    }
    return true;
}

static uint8_t *primary_d980_pack12(const NikonRawPixels *p,
                                  unsigned width, unsigned height, unsigned stride)
{
    uint8_t *pixels = g_malloc0((size_t)stride * height);
    g_autofree uint32_t *sx_lut = g_malloc((size_t)(width / 2) * sizeof(uint32_t));
    for (unsigned x = 0; x < width; x += 2) {
        sx_lut[x / 2] = ((uint64_t)(x / 2) * (p->width / 2) / (width / 2)) * 2;
    }
    g_autofree uint16_t *scale_lut = g_malloc(65536 * sizeof(uint16_t));
    for (unsigned v = 0; v < 65536; v++) {
        scale_lut[v] = (uint16_t)MIN(4095u, ((uint64_t)v * 4095u + p->white / 2) / p->white);
    }
    for (unsigned y = 0; y < height; y++) {
        unsigned sy = ((uint64_t)(y / 2) * (p->height / 2) / (height / 2)) * 2 + (y & 1);
        const uint16_t *srow = p->samples + (size_t)sy * p->width;
        uint8_t *row = pixels + (size_t)y * stride;
        for (unsigned x = 0, pair = 0; x < width; x += 2, pair++) {
            unsigned sx = sx_lut[pair];
            uint16_t a = scale_lut[srow[sx]];
            uint16_t b = scale_lut[srow[sx + 1]];
            unsigned off = pair * 3;
            row[off] = a;
            row[off + 1] = (a >> 8) | ((b & 15) << 4);
            row[off + 2] = b >> 4;
        }
    }
    return pixels;
}

/* Little-endian contiguous14-bit groups are an explicit lab hypothesis.
 * The native mode1 and pitch alone do not establish physical wire packing. */
static uint8_t *primary_d980_pack14(const NikonRawPixels *p,
                                  unsigned width, unsigned height, unsigned stride)
{
    uint8_t *pixels = g_malloc0((size_t)stride * height);
    g_autofree uint32_t *sx_lut = g_malloc((size_t)width * sizeof(uint32_t));
    for (unsigned x = 0; x < width; x++) {
        sx_lut[x] = ((uint64_t)(x / 2) * (p->width / 2) / (width / 2)) * 2 + (x & 1);
    }
    g_autofree uint16_t *scale_lut = g_malloc(65536 * sizeof(uint16_t));
    for (unsigned v = 0; v < 65536; v++) {
        scale_lut[v] = (uint16_t)MIN(16383u, ((uint64_t)v * 16383u + p->white / 2) / p->white);
    }
    for (unsigned y = 0; y < height; y++) {
        unsigned sy = ((uint64_t)(y / 2) * (p->height / 2) / (height / 2)) * 2 + (y & 1);
        const uint16_t *srow = p->samples + (size_t)sy * p->width;
        uint8_t *row = pixels + (size_t)y * stride;
        unsigned x = 0;
        for (; x + 4 <= width; x += 4) {
            uint64_t v0 = scale_lut[srow[sx_lut[x]]];
            uint64_t v1 = scale_lut[srow[sx_lut[x + 1]]];
            uint64_t v2 = scale_lut[srow[sx_lut[x + 2]]];
            uint64_t v3 = scale_lut[srow[sx_lut[x + 3]]];
            uint64_t packed = v0 | (v1 << 14) | (v2 << 28) | (v3 << 42);
            uint8_t *dst = row + (x / 4) * 7;
            dst[0] = packed;
            dst[1] = packed >> 8;
            dst[2] = packed >> 16;
            dst[3] = packed >> 24;
            dst[4] = packed >> 32;
            dst[5] = packed >> 40;
            dst[6] = packed >> 48;
        }
        if (x < width) {
            unsigned count = width - x;
            uint64_t packed = 0;
            for (unsigned j = 0; j < count; j++) {
                packed |= (uint64_t)scale_lut[srow[sx_lut[x + j]]] << (j * 14);
            }
            for (unsigned byte = 0; byte < (count * 14 + 7) / 8; byte++) {
                row[x * 14 / 8 + byte] = packed >> (byte * 8);
            }
        }
    }
    return pixels;
}

static void primary_d980_complete_inputs(NikonZ9State *s, bool continuous_dma)
{
    if (s->primary_d980_frame_completion_model) {
        s->primary_d980_frame_completions++;
        s->primary_d980_frame_completed_epoch = s->primary_d980_input_epoch;
        s->engine150c_bit6_inputs++;
        s->engine150c_bit6_pending |= 0x40;
        engine150c_stop_irq_update(s);
    }
    (void)continuous_dma;
}

static bool primary_d980_receive(NikonZ9State *s, bool single_input)
{
    if (video_raw_descriptor(s)) {
        if (single_input) { return false; }
        if (!z63_video_geom_guard_check(s)) { return false; }
        if (s->video_secondary_parallel_model) {
            /* Both configured consumers see this source-clock input. Neither
             * admission retires or overwrites the other's pending output. */
            bool packet=video_raw_receive(s);
            bool sensor=video_secondary_sensor_receive(s);
            return packet || sensor;
        }
        return video_secondary_sensor_receive(s) || video_raw_receive(s);
    }
    if (!s->primary_d980_stream_model || (!single_input && !s->event_timing_active) ||
        s->primary_reset_stage || !(s->engine150c_active & 0x4000) ||
        (s->engine_150c_init[0x18 / 4] & 0x4000) || s->primary_d980_pending) {
        return false;
    }
    unsigned w, h, pitch, slot = s->primary_d980_slot;
    uint64_t encoded, physical;
    /* The native descriptor has four slots; only nonzero submitted slots
     * participate. Slot cycling is a functional model, not chip timing. */
    unsigned bank = s->primary_d980_latched[7];
    if (!s->primary_d980_latched[12 + bank * 8 + slot * 2] &&
        !s->primary_d980_latched[13 + bank * 8 + slot * 2]) {
        slot = 0;
    }
    if (!primary_d980_description(s, s->primary_d980_latched, slot,
                                 &w, &h, &pitch, &encoded, &physical)) {
        s->primary_d980_rejects++;
        unknown_access(s, 0x150d9800, s->primary_d980_latched[0], 4, true);
        return false;
    }
    if (!s->primary_d980_cache || w != s->primary_d980_cache_width ||
        h != s->primary_d980_cache_height || pitch != s->primary_d980_cache_stride || s->primary_d980_latched[0] != s->primary_d980_cache_format) {
        g_free(s->primary_d980_cache);
        s->primary_d980_cache = s->primary_d980_latched[0] == 1 ?
            primary_d980_pack14(s->raw_pixels, w, h, pitch) :
            primary_d980_pack12(s->raw_pixels, w, h, pitch);
        s->primary_d980_cache_width = w;
        s->primary_d980_cache_height = h;
        s->primary_d980_cache_stride = pitch;
        s->primary_d980_cache_format = s->primary_d980_latched[0];
    }
    size_t bytes = (size_t)pitch * h;
    if (address_space_write(&address_space_memory, physical, MEMTXATTRS_UNSPECIFIED,
                            s->primary_d980_cache, bytes) != MEMTX_OK) {
        s->primary_d980_rejects++;
        unknown_access(s, 0x150d9920, encoded, 4, true);
        return false;
    }
    s->primary_d980_frames++;
    s->primary_d980_bytes += bytes;
    s->primary_d980_last_encoded = encoded;
    s->primary_d980_last_physical = physical;
    z63_d980_hist_record(s, physical, s->primary_d980_frames);
    s->primary_d980_slot = (slot + 1) & 3;
    engine153_deferred_try(s);
    /* Z9 original40caf3ec and ZR40eb8e18 map logical4000 to
     * primary group1 bit26. Publish only after every output byte exists. */
    s->primary_d980_pending = 0x4000000;
    engine150c_stop_irq_update(s);
    return true;
}

static void primary_d980_tick(NikonZ9State *s)
{
    if (!primary_d980_finite_input_owned(s)) { if (primary_d980_receive(s, false)) { primary_d980_complete_inputs(s, true); } }
}

/* Admission diagnostics describe real device ownership, never a completion.
 * Native630 loses the third finite request before RAW production; retain the
 * small control transition sequence so reset and front ordering can be
 * compared without dumping image buffers or stopping the original CPU. */
static void primary_d980_input_trace(NikonZ9State *s, const char *action,
                                     uint32_t previous, uint32_t value)
{
    if (!s->primary_d980_single_model) { return; }
    fprintf(stderr, "Z9_D980_INPUT action=%s ns=%" PRId64 " pc=%" PRIx64
        " previous=%x value=%x prepared=%u armed=%u epoch=%" PRIu64
        " completed=%" PRIu64 " frames=%" PRIu64 " primary=%x reset=%u"
        " clock=%u live=%u control=%x front=%x\n", action,
        qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL),
        current_cpu ? ARM_CPU(current_cpu)->env.pc : 0, previous, value,
        s->primary_d980_prepared, s->primary_d980_single_armed,
        s->primary_d980_input_epoch, s->primary_d980_single_epoch,
        s->primary_d980_frames, s->engine150c_active, s->primary_reset_stage,
        s->event_timing_active, s->primary_d980_live_single_model,
        s->event_control_1508[3], s->event_mode_1508[0]);
}

static void primary_d980_single_cancel(NikonZ9State *s)
{
    if (s->primary_d980_prepared || s->primary_d980_single_armed) {
        primary_d980_input_trace(s, "cancel", 0, 0);
    }
    s->primary_capture_deferred = false;
    s->primary_d980_prepare_cancelled += s->primary_d980_prepared;
    s->primary_d980_prepared = false;
    s->z63_still_source200_seen = false;
    s->primary_d980_single_cancelled += s->primary_d980_single_armed;
    s->primary_d980_single_armed = false;
    s->primary_d980_single_source200_latched = false;
    s->primary_d980_single_settle = 0;
    if (s->primary_d980_single_timer) { timer_del(s->primary_d980_single_timer); }
}

static void primary_d980_single_tick(void *opaque)
{
    NikonZ9State *s = opaque;
    if (!s->primary_d980_single_armed) { return; }
    const bool fast_pacing = !z63_wave5_fastpath_disabled();
    const uint32_t max_attempts = fast_pacing ? 213u : 64u;
    const uint32_t cap_attempts = fast_pacing ? 133u : 40u;
    const uint32_t floor_attempts = fast_pacing ? 16u : 8u;
    const int64_t tick_ns = fast_pacing ? 10000000LL : 33333333LL;
    if (s->primary_reset_stage || !(s->engine150c_active & 0x4000) ||
        (s->event_timing_active && !s->primary_d980_live_single_model) ||
        ++s->primary_d980_single_attempts > max_attempts) {
        primary_d980_single_cancel(s);
        return;
    }
    /* Original460: periodic source stopped, primary4000 enabled, front
     * preparation2->3, then source bitmap200. One external frame and 33ms
     * input pacing are hypotheses, not physical exposure/readout timing.
     * A later mode0 may release preparation; only actual stop/reset cancels
     * this separate input. Never fabricate a front/status result. */
    /* Electronic shutter still sets 0x1508 group3 bit9+bit0 (0x201, e.g. 0x7249);
     * mechanical/AUTO shutter still sets bit5+bit4+bit0 (0x31, e.g. 0x7039) while
     * normal LiveView holds 0x7009 (neither 0x200 nor 0x30). */
    bool source_ready = (s->event_control_1508[3] & 0x201) == 0x201 ||
        (s->z63_still && (s->event_control_1508[3] & 1) &&
         (s->primary_d980_single_source200_latched ||
          (s->event_control_1508[3] & 0x30) == 0x30));
    /* Pace Z6III still-capture DMA until firmware drains its LiveView frame
     * queue (_DAT_a03d7cc78 -> 0) so FUN_40f5d414 naturally transitions
     * 0xe -> 0xf -> 8 and clears inhibit 0x44. Check _DAT_a03d7cc78 directly
     * after a short 8-tick (~266ms) floor, keeping 40 ticks (~1.33s) as upper
     * bound fallback to avoid unnecessary 1.3s+ post-shot blackout. */
    bool z63_pacing_ready = !s->z63_still ||
        s->primary_d980_single_attempts >= cap_attempts;
    if (s->z63_still && !z63_pacing_ready &&
        s->primary_d980_single_attempts >= floor_attempts) {
        uint32_t lv_q = 1, cap_st = 0;
        if (address_space_read(&address_space_memory, 0xa03d7cc78ULL,
                               MEMTXATTRS_UNSPECIFIED, &lv_q,
                               sizeof(lv_q)) == MEMTX_OK &&
            lv_q == 0 &&
            address_space_read(&address_space_memory, 0xa03d7c4acULL,
                               MEMTXATTRS_UNSPECIFIED, &cap_st,
                               sizeof(cap_st)) == MEMTX_OK &&
            cap_st == 14u) {
            /* Wait until FUN_40f5d414 exits LV-stop state 0xd (13) into
             * capture wait 0xe (14) so bit6 is never delivered early. */
            if (!fast_pacing || ++s->primary_d980_single_settle >= 3u) {
                z63_pacing_ready = true;
            }
        } else {
            s->primary_d980_single_settle = 0;
        }
    }
    if (z63_v03_mech_fix_enabled() && s->z63_still && source_ready &&
        (s->event_control_1508[3] & 0x30u) == 0x30u) {
        if (s->z63_v03_ms_stage == 1 && s->event1508_channel_model) {
            uint32_t front_bit = s->event_control_1508[3] & s->event_mask_1508 & 0x10u;
            s->z63_v03_ms_stage = 2;
            if (front_bit) {
                s->event_pending_1508 |= front_bit;
                s->event_channel_inputs++;
                event_channel_update_irq(s);
            }
            multi_cap_expire_idx(s, 0);
        }
    }
    if (source_ready && z63_pacing_ready &&
        primary_d980_receive(s, true)) {
        s->primary_d980_single_armed = false;
        s->primary_d980_single_source200_latched = false;
        s->primary_d980_single_settle = 0;
        s->primary_d980_single_epoch = s->primary_d980_input_epoch;
        s->primary_d980_single_frames++;
        if (s->z63_still) {
            /* z63-still-capture: the upper unit's frame ends with the
             * still's data, +0x204 bit 6, and its +0x14 bit 0 says it
             * was a capture's frame (z9lab_attach.c.in). */
            s->engine150c_bit6_pending |= 0x40;
            s->engine_150c_primary[0x14 / 4] |= 1;
            s->z63_still_ends++;
            engine150c_stop_irq_update(s);
        } else {
            primary_d980_complete_inputs(s, false);
        }
        primary_d980_input_trace(s, "dma", 0, 0);
        if (s->primary_d980_source_notify_model) {
            /* Notify the existing source wait only after the complete DMA.
             * Both original callbacks map group1 bit29 to wait400000;
             * no OS wait state or ISR acknowledgement is written here. */
            uint64_t boundaries = s->raw_source_boundaries;
            raw_source_boundary_receive(s, true);
            s->primary_d980_source_notifications += s->raw_source_boundaries != boundaries;
        }
        if (s->primary_d980_channel_boundary_model) {
            /* The complete input frame precedes this existing channel clock
             * boundary. Shared channel pending/ACK semantics remain intact;
             * primary stop/reset does not acknowledge a channel on its behalf. */
            s->primary_d980_channel_boundaries++;
            s->primary_d980_channel_coalesced += !!(s->event_pending_1508 & 1);
            s->event_pending_1508 |= 1;
            s->event_channel_inputs++;
            event_channel_update_irq(s);
        }
        if (z63_v03_mech_fix_enabled() && s->z63_still &&
            s->z63_v03_ms_stage != 0 && s->event1508_channel_model) {
            uint32_t want = (s->z63_v03_ms_stage == 1) ? 0x30u : 0x20u;
            if ((s->event_control_1508[3] & want) == want) {
                uint32_t ms_bits = s->event_control_1508[3] & s->event_mask_1508 & want;
                s->z63_v03_ms_stage = 0;
                s->z63_v03_post_curtain = true;
                if (ms_bits) {
                    s->event_pending_1508 |= ms_bits;
                    s->event_channel_inputs++;
                    event_channel_update_irq(s);
                }
                multi_cap_expire_idx(s, 1);
                multi_cap_expire_idx(s, 2);
            }
        }
        /* The finite input can finish with the preview clock stopped.
         * Complete every actual pixel/source/channel write first, then
         * latch only bit6's finite-frame notification. The original mask,
         * ISR/W1C and deferred drain still own its delivery/retirement.
         * Diagnostic bit2 remains an independent cycle-clock input. */
        if (s->primary_reset_queued_start_model) { engine150c_bit6_pulse(s); }
        return;
    }
    timer_mod(s->primary_d980_single_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + tick_ns);
}

static void primary_d980_single_arm(NikonZ9State *s)
{
    int64_t tick_ns = z63_wave5_fastpath_disabled() ? 33333333LL : 10000000LL;
    s->primary_d980_single_armed = true;
    s->z63_chp_arm_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    s->primary_d980_single_attempts = 0;
    s->primary_d980_single_settle = 0;
    s->primary_d980_single_requests++;
    primary_d980_input_trace(s, "arm", 0, 0);
    timer_mod(s->primary_d980_single_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + tick_ns);
}

static void primary_d980_single_mode(NikonZ9State *s, unsigned channel,
                                    uint32_t previous, uint32_t value)
{
    if (!channel && previous != value) {
        primary_d980_input_trace(s, "front", previous, value);
    }
    if (!s->primary_d980_single_model || channel || previous != 2 || value != 3 ||
        s->primary_reset_stage || (s->event_timing_active && !s->primary_d980_live_single_model)) {
        return;
    }
    if (!(s->engine150c_active & 0x4000)) {
        if (s->primary_d980_prepared_start_model && s->primary_reset_count &&
            !s->primary_d980_prepared && !s->primary_d980_single_armed) {
            s->primary_d980_prepared = true;
            s->primary_d980_prepare_requests++;
        }
        if (s->z63_still && s->primary_d980_prepared &&
            (((s->event_control_1508[3] & 0x201) == 0x201) ||
             ((s->event_control_1508[3] & 0x31) == 0x31)) &&
            !s->z63_still_window_consumed) {
            s->z63_still_source200_seen = true;
        }
        return;
    }
    if (!s->primary_d980_input_epoch ||
        s->primary_d980_single_epoch == s->primary_d980_input_epoch ||
        s->primary_d980_single_armed) {
        return;
    }
    primary_d980_single_arm(s);
}
