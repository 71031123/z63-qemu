#!/usr/bin/env python3
"""Bring ../z9-qemu's capture-side models into this tree, edited only where
the Z 6III board has to own something the Z 9 board owned.

    import_z9lab.py [<z9-qemu checkout>]       (default ../z9-qemu)

../z9-qemu (WonderLantern, GPL-2.0-or-later; its qemu/nikon-z9-lab.c,
nikon-z9-pixels.h and nikon-raw-pixels.h) reached the Z 9's live view with a
set of capture models: the sensor-interface event block at 0x15080000, the
ISP_APB configuration/submission blocks, engines 0x150c/0x150d/0x1524 (+MVD),
0x1543, 0x151/0x152, statistics and a RAW -> NV12/NV16 pipeline fed from a
local Bayer file. The Z 6III is the same EXPEED 7 generation; the board
takes those models as they are and puts them in front of its own register
windows (hw/arm/nikon-z63-z9lab.h), so that where the Z 9 model answers,
its answer is used, and where it declines the board's own window does.

The edits, each asserted to match exactly once (or the stated count):

  1. the type is a plain Object named "nikon-z63-z9lab", not a machine;
  2. the state gains ram_size and z63_dram (were MACHINE(s)->ram_size and
     ->ram, also in nikon-z9-pcie.h) and a compat flag;
  3. with the compat flag, unknown_access() records a miss and returns,
     instead of printing and stopping -- the board decides what a miss means;
  4. the two lines that set the Z 9's CPU patch fields (wl_event_peer/
     wl_event_block, from its arm-service-events.patch) are removed, and the
     runtime-clock-state report shows that patch's counters as zero: this
     tree has no such patch, and the service-core event model is refused;
  5. the machine class fields go, and nikon_z9_init stays only as unused
     reference (the attachment below replaces it);
  6. an attachment section is appended: object creation, switches, and the
     capture interrupts and timers on the board's GIC;
  7. the Z 6III's live-view edits, each behind a switch the attachment sets
     and documents (z63-lv-frame-done, z63-vd-statistics, z63-150c-path2-end,
     z63-sensor-vd): state for them, the frame clock that keeps running
     while capture group 0 alone is off, statistics and the RAW pipeline's
     frame on the frame clock's capture tick, +0x210 bit 31 admitted to
     engine 0x150c's W1C, FRECT_LV's frame count reset when its gate opens,
     the RSZ E unit's arming, by its enable or by the live-view histogram's
     start, and that histogram's geometry words -- and in nikon-z9-pixels.h
     the frame's other completions. With every switch off the models behave as ../z9-qemu's;
  8. the Z 6III's still-capture edits, behind z63-still-capture (documented
     in the attachment): engine 0x150c's bounded reset, idle stops and the
     restart of a unit whose direct-stop cause is unacknowledged admitted
     in the order this image issues them, +0x204 bit 6 admitted to the W1C,
     and in nikon-z9-d980.h the single still frame made at the front's
     request while the frame timing runs, the periodic path held off, and
     the upper unit's frame end with it. Off, the models behave as before.

Nothing else in the files is changed. Re-run after updating ../z9-qemu and
review the diff; a failed assertion means the source moved under an edit.
"""
import hashlib
import sys
from pathlib import Path

here = Path(__file__).resolve().parent
tree = here.parent
src = Path(sys.argv[1] if len(sys.argv) > 1 else tree.parent / "z9-qemu") / "qemu"
lab = (src / "nikon-z9-lab.c").read_text()
sha = hashlib.sha256(lab.encode()).hexdigest()


def edit(old, new, count=1):
    global lab
    n = lab.count(old)
    if n != count:
        sys.exit("expected %d match(es), found %d:\n%s" % (count, n, old))
    lab = lab.replace(old, new)


head = """/*
 * Nikon Z 6III -- ../z9-qemu's capture-side models, carried in.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * This file is qemu/nikon-z9-lab.c from ../z9-qemu (WonderLantern's Z 9
 * bring-up board; GPL-2.0-or-later), sha256 %s,
 * written by z63-tools/import_z9lab.py with the edits that script lists:
 * a plain object instead of a machine, a compat flag that turns its strict
 * stop into a reported miss, its CPU-patch lines removed, and an attachment
 * section at the end. How the Z 6III board uses it, and what has been
 * checked against this image, is in hw/arm/nikon-z63-z9lab.h. Do not edit
 * by hand: change the script, or ../z9-qemu, and re-run it.
 */
""" % sha

edit('#define TYPE_NIKON_Z9_LAB MACHINE_TYPE_NAME("nikon-z9-lab")',
     '#define TYPE_NIKON_Z9_LAB "nikon-z63-z9lab"')
edit("struct NikonZ9State {\n    MachineState parent;\n",
     "struct NikonZ9State {\n    Object parent;\n"
     "    uint64_t ram_size;      /* z63: was MACHINE(s)->ram_size */\n"
     "    MemoryRegion *z63_dram; /* z63: was MACHINE(s)->ram (PCIe DMA) */\n"
     "    bool compat;            /* z63: misses are reported, not stopped */\n"
     "    bool compat_miss;\n"
     "    uint64_t compat_misses;\n")
edit("MACHINE(s)->ram_size", "s->ram_size", 4)
edit("static void unknown_access(NikonZ9State *s, hwaddr addr, uint64_t value,\n"
     "                           unsigned size, bool write)\n{\n",
     "static void unknown_access(NikonZ9State *s, hwaddr addr, uint64_t value,\n"
     "                           unsigned size, bool write)\n{\n"
     "    if (s->compat) {\n"
     "        s->compat_miss = true;\n"
     "        s->compat_misses++;\n"
     "        return;\n"
     "    }\n")
edit("        ARM_CPU(cpu)->wl_event_peer = s->service_core_event_model;\n"
     "        ARM_CPU(cpu)->wl_event_block = s->service_core_event_model && i == 3;\n",
     "")
edit('            ARM_CPU(cpu)->env.wl_event_pending ? "true" : "false",\n'
     '            ARM_CPU(cpu)->env.wl_event_waiting ? "true" : "false",\n'
     '            ARM_CPU(cpu)->env.wl_event_sleeps, ARM_CPU(cpu)->env.wl_event_wakes);\n',
     '            "false", "false", (uint64_t)0, (uint64_t)0); /* z63: no event patch */\n')
edit("static void nikon_z9_init(MachineState *machine)\n",
     "static G_GNUC_UNUSED void nikon_z9_init(MachineState *machine)\n")
edit("    MachineClass *mc = MACHINE_CLASS(oc);\n"
     '    mc->desc = "Nikon Z9 C5.32 experimental bring-up (not complete camera)";\n',
     "")
edit("    mc->init = nikon_z9_init;\n"
     '    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a53");\n'
     '    mc->default_ram_id = "z9.work-ram";\n'
     "    mc->default_ram_size = 512 * MiB;\n"
     "    mc->max_cpus = 4;\n"
     "    mc->default_cpus = 4;\n"
     "    mc->no_cdrom = true;\n"
     "    mc->no_floppy = true;\n",
     "")
edit("    .parent = TYPE_MACHINE,\n", "    .parent = TYPE_OBJECT,\n")
edit("    .interfaces = aarch64_machine_interfaces,\n", "")

# 7. The Z 6III's live-view edits (the switches are documented in
# z9lab_attach.c.in).
edit("    uint64_t stream_frames, stream_acks, stream_cancelled;\n} Z9Engine1518;\n",
     "    uint64_t stream_frames, stream_acks, stream_cancelled;\n"
     "    uint32_t z63_frames;    /* z63-lv-frame-done: frames since the gate opened */\n"
     "} Z9Engine1518;\n")
edit("    bool raw_pipeline_refill_notified;\n",
     "    bool raw_pipeline_refill_notified;\n"
     "    bool raw_pipeline_output_done;     /* z63-lv-frame-done */\n"
     "    bool z63_e_armed;                  /* the RSZ E unit was enabled */\n"
     "    unsigned z63_raw_owed;             /* capture ticks without their frame */\n"
     "    bool z63_path2_end;                /* z63-150c-path2-end: +0x210 bit 31 */\n"
     "    bool z63_sensor_vd;                /* z63-sensor-vd */\n"
     "    bool z63_sensor_started;           /* capture timing has run */\n"
     "    uint64_t z63_sensor_frames;\n")
edit("    bool statistics_model;\n    char *statistics_raw_path, *statistics_raw_sha256;\n",
     "    bool statistics_model;\n"
     "    bool z63_vd_statistics;     /* z63-vd-statistics */\n"
     "    bool statistics_owed;       /* a frame boundary came while pending */\n"
     "    char *statistics_raw_path, *statistics_raw_sha256;\n")
edit("""static void event_timing_update(NikonZ9State *s)
{
    bool active = s->event1508_timing_model && s->event1508_aux_model &&
        s->event1508_channel_model && s->event_timing_period_ns &&
        (s->event_control_1508[0] & 1) && (s->event_control_1508[3] & 1);
    if (!s->event_timing_timer || active == s->event_timing_active) {
        return;
    }
    s->event_timing_active = active;
""", """static bool z63_sensor_timing(NikonZ9State *s);

static void event_timing_update(NikonZ9State *s)
{
    bool active = s->event1508_timing_model && s->event1508_aux_model &&
        s->event1508_channel_model && s->event_timing_period_ns &&
        (s->event_control_1508[0] & 1) && (s->event_control_1508[3] & 1);
    /* z63-sensor-vd (z9lab_attach.c.in): the clock keeps running while
     * group 0 alone is off; event_timing_active stays the capture state. */
    bool run = active || z63_sensor_timing(s);
    if (!s->event_timing_timer) {
        return;
    }
    if (active) {
        s->z63_sensor_started = true;
    }
    if (active == s->event_timing_active) {
        if (run && !timer_pending(s->event_timing_timer)) {
            timer_mod(s->event_timing_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + s->event_timing_period_ns);
        } else if (!run) {
            timer_del(s->event_timing_timer);
        }
        return;
    }
    s->event_timing_active = active;
""")
edit("""    if (active) {
        timer_mod(s->event_timing_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + s->event_timing_period_ns);
    } else {
        timer_del(s->event_timing_timer);
    }
}

static void raw_source_boundary_tick(NikonZ9State *s);
""", """    if (run && !timer_pending(s->event_timing_timer)) {
        timer_mod(s->event_timing_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + s->event_timing_period_ns);
    } else if (!run) {
        timer_del(s->event_timing_timer);
    }
}

static bool statistics_active(NikonZ9State *s);
static void statistics_tick(void *opaque);
static void z63_sensor_frame(NikonZ9State *s);
static void raw_pipeline_tick(void *opaque);

static void raw_source_boundary_tick(NikonZ9State *s);
""")
edit("""    NikonZ9State *s = opaque;
    if (!s->event_timing_active) {
        return;
    }
    s->event_timing_ticks++;
    raw_source_boundary_tick(s);
""", """    NikonZ9State *s = opaque;
    if (!s->event_timing_active) {
        if (z63_sensor_timing(s)) {
            z63_sensor_frame(s);
            timer_mod(s->event_timing_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + s->event_timing_period_ns);
        }
        return;
    }
    s->event_timing_ticks++;
    /* z63-vd-statistics (z9lab_attach.c.in): one statistics delivery per
     * frame boundary, owed while the last one is unacknowledged. */
    if (s->z63_vd_statistics && statistics_active(s)) {
        if (s->statistics_pending) {
            s->statistics_owed = true;
        } else {
            statistics_tick(s);
        }
    }
    raw_source_boundary_tick(s);
""")
edit("""    if (s->engine150c_bit6_model) {
        engine150c_bit6_pulse(s);
    }
    s->event_aux0_inputs++;
""", """    if (s->engine150c_bit6_model) {
        engine150c_bit6_pulse(s);
    }
    /* z63-lv-frame-done (z9lab_attach.c.in): the RAW pipeline's frame on
     * this same capture tick, not on a clock of its own. */
    if (s->raw_pipeline_output_done && s->raw_pipeline_model) {
        if (s->z63_raw_owed < 2) {
            s->z63_raw_owed++;
        }
        raw_pipeline_tick(s);
    }
    s->event_aux0_inputs++;
""")
edit("""static void statistics_update(NikonZ9State *s)
{
    if (!s->statistics_timer) {
        return;
    }
""", """static void statistics_update(NikonZ9State *s)
{
    if (!s->statistics_timer) {
        return;
    }
    if (s->z63_vd_statistics) {
        timer_del(s->statistics_timer);
        if (s->statistics_owed && statistics_active(s) &&
            !s->statistics_pending) {
            s->statistics_owed = false;
            statistics_tick(s);
        }
        return;
    }
""")
edit("                             (s->config150d_model ? 0x10000000 : 0));\n",
     "                             (s->config150d_model ? 0x10000000 : 0) |\n"
     "                             (s->z63_path2_end ? 0x80000000u : 0));\n")
edit("""        e->config[off / 4] = value;
        if (s->capture_nv16_model && i == 0) {
""", """        if (value && !e->config[off / 4]) {
            e->z63_frames = 0;          /* z63-lv-frame-done */
        }
        e->config[off / 4] = value;
        if (s->capture_nv16_model && i == 0) {
""")
edit("""    s->engine1542_config[i][off / 4] = value;
    if (s->engine1542_ram_input_model && i == 2) {
""", """    s->engine1542_config[i][off / 4] = value;
    if (i == 14 && off == 0x50 && (value & 1)) {
        s->z63_e_armed = true;          /* z63-lv-frame-done */
    }
    if (s->engine1542_ram_input_model && i == 2) {
""")
# The RSZ E unit as the live-view histogram (z63-lv-frame-done): its
# geometry setter and its start, which ../z9-qemu's E has no route for.
edit("""static bool engine1542_read(NikonZ9State *s, hwaddr addr, unsigned size,
                            uint64_t *value)
{
    unsigned off;
    int i = engine1542_instance(s, addr, size, &off);
    if (i < 0) {
        return false;
    }
""", """/* Z 6III (z63-lv-frame-done, z9lab_attach.c.in): the words the live
 * view's histogram writes to the RSZ E unit (instance 14, 0x15430100) --
 * sub_40C2767C's geometry (from sub_40C26618, base + 0x10100) and the
 * start 0x40c27670 (sub_40C2614C) -- with the bits each store can set. */
static uint32_t z63_e_histogram_mask(unsigned off)
{
    switch (off) {
    case 0x00: return 1;            /* start */
    case 0x04: return 0xf3;         /* 2 + 4 bits */
    case 0x08: return 0xf;          /* four enables */
    case 0x0c: return 0x7f7f;       /* two 7-bit fields */
    case 0x10: return 0xfff;        /* byte | byte << 4 | 3 bits << 8 */
    case 0x20: case 0x24: case 0x28: case 0x2c:
        return 0x07ff07ff;          /* 11-bit pairs */
    case 0x30: return 0x7ff;
    case 0x40: return 0x1fff1fff;   /* 13-bit pair */
    case 0x44: return 0x1fff;
    default: return 0;
    }
}

static bool engine1542_read(NikonZ9State *s, hwaddr addr, unsigned size,
                            uint64_t *value)
{
    unsigned off;
    int i = engine1542_instance(s, addr, size, &off);
    if (i < 0) {
        return false;
    }
    if (s->raw_pipeline_output_done && i == 14 && z63_e_histogram_mask(off)) {
        *value = s->engine1542_config[i][off / 4];
        return true;
    }
""")
edit("""    uint32_t mask = engine1542_mask(i, off);
    if (!mask) {
        return false;
    }
    /* 40c2719c programs lowbits2;""", """    if (s->raw_pipeline_output_done && i == 14 && z63_e_histogram_mask(off)) {
        /* z63-lv-frame-done: a start arms E's next frame end, as its
         * enable does; storage otherwise. */
        if (value & ~(uint64_t)z63_e_histogram_mask(off)) {
            unknown_access(s, addr, value, size, true);
            return true;
        }
        s->engine1542_config[i][off / 4] = value;
        if (off == 0 && value == 1) {
            s->z63_e_armed = true;
        }
        return true;
    }
    uint32_t mask = engine1542_mask(i, off);
    if (!mask) {
        return false;
    }
    /* 40c2719c programs lowbits2;""")

# 8. The Z 6III's still capture (z63-still-capture, documented in
# z9lab_attach.c.in): engine 0x150c's bounded reset, its stops and its
# restart admitted in the order this image issues them.
edit("    bool z63_sensor_vd;                /* z63-sensor-vd */\n",
     "    bool z63_sensor_vd;                /* z63-sensor-vd */\n"
     "    bool z63_still;                    /* z63-still-capture */\n"
     "    uint64_t z63_still_ends;           /* still frames ended with their data */\n")
edit("""    raw_quiescent |= s->primary_stopped_source_reset_model &&
                     !s->event_timing_active;
""", """    raw_quiescent |= s->primary_stopped_source_reset_model &&
                     !s->event_timing_active;
    raw_quiescent |= s->z63_still;      /* z63-still-capture */
""")
edit("""        s->primary_reset_parameter_retained = s->primary_reset_parameter_retention_model ?
            (s->engine150c_configured & 6) : 0;
""", """        /* z63-still-capture: every submitted unit keeps its parameters
         * across the reset; this image may submit the still's units before
         * its bounded reset and commit them after it. */
        s->primary_reset_parameter_retained = s->primary_reset_parameter_retention_model ?
            (s->engine150c_configured & (s->z63_still ? ~0u : 6)) : 0;
""")
edit("""    unsigned j = i - 10, mode = value & 3;
    if (value & ~0x103u ||
        (mode == 1 && (!engine1543_ready(s, j) || s->engine1543_active[j])) ||
        (mode == 3 && s->engine1543_active[j])) {
        unknown_access(s, addr, value, 4, true);
        return true;
    }
""", """    unsigned j = i - 10, mode = value & 3;
    /* z63-still-capture: the still's instance ends each capture held (2)
     * and is never stopped (0); held, it has stopped at its frame boundary,
     * and the next still's mode 3 re-arms it. */
    bool z63_rearm = s->z63_still && mode == 3 && s->engine1543_held[j];
    if (value & ~0x103u ||
        (mode == 1 && (!engine1543_ready(s, j) || s->engine1543_active[j])) ||
        (mode == 3 && s->engine1543_active[j] && !z63_rearm)) {
        unknown_access(s, addr, value, 4, true);
        return true;
    }
    if (z63_rearm) {
        s->engine1543_active[j] = s->engine1543_held[j] = false;
    }
""")
# The JPEG model runs one job at a time on core 0 (0x15e20000); this image
# starts its next still's main encode on core 1 (0x15e21000, JPEG_1). The job
# state stays single -- overlapping jobs are still refused -- and belongs to
# the core whose start claimed it.
edit("    qemu_irq engine15e2_jpeg_irq;\n",
     "    qemu_irq engine15e2_jpeg_irq;\n"
     "    qemu_irq engine15e2_jpeg_irq1;          /* z63-still-capture: JPEG_1 */\n"
     "    unsigned engine15e2_jpeg_bank;          /* the core that owns the job */\n")
edit("s->engine15e2_config[0]", "s->engine15e2_config[s->engine15e2_jpeg_bank]", 18)
edit("""static void engine15e2_jpeg_irq_update(NikonZ9State *s)
{
    if (s->engine15e2_jpeg_irq) {
        qemu_set_irq(s->engine15e2_jpeg_irq,
            !!(s->engine15e2_jpeg_pending & s->engine15e2_config[s->engine15e2_jpeg_bank][0x484 / 4]));
    }
}
""", """static void engine15e2_jpeg_irq_update(NikonZ9State *s)
{
    /* z63-still-capture: the job's core raises its own line. */
    qemu_irq line = s->engine15e2_jpeg_bank ? s->engine15e2_jpeg_irq1 :
                                              s->engine15e2_jpeg_irq;
    if (line) {
        qemu_set_irq(line,
            !!(s->engine15e2_jpeg_pending & s->engine15e2_config[s->engine15e2_jpeg_bank][0x484 / 4]));
    }
}
""")
edit("    if (off == 0x474 && s->engine15e2_result474_model && b == 0) {\n",
     "    if (off == 0x474 && s->engine15e2_result474_model && b == s->engine15e2_jpeg_bank) {\n")
edit("""    if (!s->engine15e2_jpeg_model || b != 0 ||
        (off != 0x20 && off != 0x2c && off != 0x470 && off != 0x480)) { return false; }
""", """    if (!s->engine15e2_jpeg_model || b != s->engine15e2_jpeg_bank ||
        (off != 0x20 && off != 0x2c && off != 0x470 && off != 0x480)) { return false; }
""")
edit("""    if (!s->engine15e2_jpeg_model || b != 0) { return false; }
""", """    if (s->z63_still && b <= 1 && b != s->engine15e2_jpeg_bank && off == 4 && value == 1 &&
        !s->engine15e2_jpeg_requested && !s->engine15e2_jpeg_pending && !s->engine15e2_jpeg_core) {
        s->engine15e2_jpeg_bank = b;    /* z63-still-capture: this core takes the job */
    }
    if (!s->engine15e2_jpeg_model || b != s->engine15e2_jpeg_bank) { return false; }
""")
edit("""    if (s->engine15e2_jpeg_model && b == 0 &&
        (off == 0x484 || off == 0x490 || off == 0x494)) {
""", """    if (s->engine15e2_jpeg_model && (b == 0 || (s->z63_still && b == 1)) &&
        (off == 0x484 || off == 0x490 || off == 0x494)) {
""")
edit("""    if (s->engine15e2_jpeg_model && b == 0 &&
        (s->engine15e2_jpeg_requested || s->engine15e2_jpeg_pending) && off != 0x484) {
""", """    if (s->engine15e2_jpeg_model && b == s->engine15e2_jpeg_bank &&
        (s->engine15e2_jpeg_requested || s->engine15e2_jpeg_pending) && off != 0x484) {
""")
edit("    if (s->engine15e2_jpeg_model && b == 0 && off == 0x484) { engine15e2_jpeg_irq_update(s); }\n",
     "    if (s->engine15e2_jpeg_model && b == s->engine15e2_jpeg_bank && off == 0x484) { engine15e2_jpeg_irq_update(s); }\n")
edit("""            bool idle_ok = s->primary_reset_idle_stop_model && s->primary_reset_count &&
                !s->primary_reset_stage && !s->event_timing_active &&
                !(inactive & ~s->primary_reset_previous_units);
            if (size != 4 || (value & ~command_engines) ||
                (capture_command && !capture_drained) ||
                (inactive && !idle_ok) ||
                (value & (s->engine150c_direct_stop_done &
                    ~(capture_drained ? s->primary_idle_direct_done : 0)))) {
""", """            bool idle_ok = s->z63_still ||    /* z63-still-capture */
                (s->primary_reset_idle_stop_model && s->primary_reset_count &&
                !s->primary_reset_stage && !s->event_timing_active &&
                !(inactive & ~s->primary_reset_previous_units));
            if (size != 4 || (value & ~command_engines) ||
                (capture_command && !capture_drained && !s->z63_still) ||
                (inactive && !idle_ok) ||
                (!s->z63_still && (value & (s->engine150c_direct_stop_done &
                    ~(capture_drained ? s->primary_idle_direct_done : 0))))) {
""")
edit("""        bool idle_ok = s->primary_reset_idle_stop_model && s->primary_reset_count &&
            !s->primary_reset_stage && !s->event_timing_active &&
            !(inactive & ~s->primary_reset_previous_units);
        if (size != 4 || !value || (value & ~allowed_engines) ||
""", """        bool idle_ok = s->z63_still ||        /* z63-still-capture */
            (s->primary_reset_idle_stop_model && s->primary_reset_count &&
            !s->primary_reset_stage && !s->event_timing_active &&
            !(inactive & ~s->primary_reset_previous_units));
        if (size != 4 || !value || (value & ~allowed_engines) ||
""")
edit("""                                                (s->engine150c_bit6_model ? 0x40 : 0)) :
""", """                                                ((s->engine150c_bit6_model || s->z63_still) ? 0x40 : 0)) :
""")
edit("""    if (size != 4 || !value || (value & ~allowed) ||
        s->primary_reset_stage ||
        (primary_empty_end_causes(value) & s->primary_empty_end_pending) ||
        (addr == 0x150c0008 && (value & s->engine150c_active)) ||
        (s->engine150c_stop_model &&
         (value & (s->engine150c_stop_requested | s->engine150c_stop_done |
                   (s->engine150c_direct_stop_done & ~s->primary_idle_direct_done))))) {
        unknown_access(s, addr, value, size, true);
        return true;
    }
""", """    /* z63-still-capture: a unit whose direct stop is unacknowledged may
     * be committed and enabled again; its old cause owns no new latch. */
    uint32_t z63_redone = s->z63_still ? (value & s->engine150c_direct_stop_done) : 0;
    if (size != 4 || !value || (value & ~allowed) ||
        s->primary_reset_stage ||
        (primary_empty_end_causes(value) & s->primary_empty_end_pending) ||
        (addr == 0x150c0008 && (value & s->engine150c_active)) ||
        (s->engine150c_stop_model &&
         (value & (s->engine150c_stop_requested | s->engine150c_stop_done |
                   (s->engine150c_direct_stop_done & ~s->primary_idle_direct_done &
                    ~z63_redone))))) {
        unknown_access(s, addr, value, size, true);
        return true;
    }
    s->primary_idle_direct_done |= z63_redone;
""")
edit("""        s->primary_reset_previous_units &= ~value;
        s->engine150c_active |= value;
        if (s->primary_d980_single_model && (value & 0x4000)) {
""", """        s->primary_reset_previous_units &= ~value;
        s->engine150c_active |= value;
        if (s->z63_still && (value & 0x4000)) {
            /* z63-still-capture: each still re-arms the writer's done
             * status; this image never acknowledges group1 bit 26. */
            s->primary_d980_pending = 0;
            engine150c_stop_irq_update(s);
        }
        if (s->primary_d980_single_model && (value & 0x4000)) {
""")

# nikon-z9-pixels.h, with its own z63 edits (7).
pixels = (src / "nikon-z9-pixels.h").read_text()


def pedit(old, new):
    global pixels
    n = pixels.count(old)
    if n != 1:
        sys.exit("nikon-z9-pixels.h: expected 1 match, found %d:\n%s" % (n, old))
    pixels = pixels.replace(old, new)


pedit("""    if (!s->raw_pipeline_model) { return; }
    timer_mod(s->raw_pipeline_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 33333333);
""", """    if (!s->raw_pipeline_model) { return; }
    /* Z 6III (z63-lv-frame-done): a frame is owed per capture tick and made
     * as soon as the last one is acknowledged, retried every 2 ms. */
    if (s->raw_pipeline_output_done) {
        if (!s->z63_raw_owed) {
            return;
        }
        timer_mod(s->raw_pipeline_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 2000000);
    } else {
        timer_mod(s->raw_pipeline_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 33333333);
    }
""")
pedit("""    s->raw_pipeline_frames++;
    s->raw_pipeline_bytes += total;
""", """    /* Z 6III (z63-lv-frame-done, z9lab_attach.c.in): the frame's other
     * completions. Each output's writer, B0..B2 bit 12; FRECT_LV, while
     * its gate is open, bit 27 and on every fourth frame from the third
     * bit 29; the RSZ E unit, once enabled, bit 0. MIPU_LV's bit 3 is
     * ../z9-qemu's raw-pipeline-1514-completion-model, above. */
    if (s->raw_pipeline_output_done) {
        Z9Engine1518 *fr = &s->engine1518[2];

        for (unsigned ch = 0; ch < 3; ch++) {
            s->engine1542_pending[3 + ch] |= 0x1000;
        }
        if (fr->config[0x30 / 4]) {
            fr->pending |= 1u << 27;
            if (++fr->z63_frames % 4 == 3) {
                fr->pending |= 1u << 29;
            }
            engine1518_update_irq(fr);
        }
        if (s->z63_e_armed && (s->engine1542_config[14][0x50 / 4] & 1)) {
            s->z63_e_armed = false;
            s->engine1542_pending[14] |= 1;
        }
    }
    s->raw_pipeline_frames++;
    if (s->z63_raw_owed && --s->z63_raw_owed == 0) {
        timer_del(s->raw_pipeline_timer);
    }
    s->raw_pipeline_bytes += total;
""")

# nikon-z9-d980.h, with the still capture's edits (8).
d980 = (src / "nikon-z9-d980.h").read_text()


def dedit(old, new):
    global d980
    n = d980.count(old)
    if n != 1:
        sys.exit("nikon-z9-d980.h: expected 1 match, found %d:\n%s" % (n, old))
    d980 = d980.replace(old, new)


dedit("""static void primary_d980_tick(NikonZ9State *s)
{
    primary_d980_receive(s, false);
}
""", """static void primary_d980_tick(NikonZ9State *s)
{
    if (s->z63_still) {
        return;     /* z63-still-capture: the still's frame comes at readout */
    }
    primary_d980_receive(s, false);
}
""")
dedit("""    if (s->primary_reset_stage || !(s->engine150c_active & 0x4000) ||
        s->event_timing_active || ++s->primary_d980_single_attempts > 64) {
""", """    if (s->primary_reset_stage || !(s->engine150c_active & 0x4000) ||
        (s->event_timing_active && !s->z63_still) ||
        ++s->primary_d980_single_attempts > 64) {
""")
dedit("""        s->primary_d980_single_frames++;
""", """        s->primary_d980_single_frames++;
        if (s->z63_still) {
            /* z63-still-capture: the upper unit's frame ends with the
             * still's data, +0x204 bit 6, and its +0x14 bit 0 says it
             * was a capture's frame (z9lab_attach.c.in). */
            s->engine150c_bit6_pending |= 0x40;
            s->engine_150c_primary[0x14 / 4] |= 1;
            s->z63_still_ends++;
            engine150c_stop_irq_update(s);
        }
""")
dedit("""    if (!s->primary_d980_single_model || channel || previous != 2 || value != 3 ||
        s->primary_reset_stage || s->event_timing_active) {
""", """    if (!s->primary_d980_single_model || channel || previous != 2 || value != 3 ||
        s->primary_reset_stage || (s->event_timing_active && !s->z63_still)) {
""")

# nikon-z9-capture-nv16.h: the JPEG source check reads the core that owns
# the job (8).
nv16 = (src / "nikon-z9-capture-nv16.h").read_text()
old = "    const uint32_t *c = s->engine15e2_config[0];\n"
if nv16.count(old) != 1:
    sys.exit("nikon-z9-capture-nv16.h: expected 1 match, found %d" % nv16.count(old))
nv16 = nv16.replace(old, "    const uint32_t *c = s->engine15e2_config[s->engine15e2_jpeg_bank];\n")
(tree / "hw/arm/nikon-z9-capture-nv16.h").write_text(nv16)

attach = (here / "z9lab_attach.c.in").read_text()
(tree / "hw/arm/nikon-z63-z9lab.c").write_text(head + lab + attach)
(tree / "hw/arm/nikon-z9-pixels.h").write_text(pixels)
(tree / "hw/arm/nikon-z9-d980.h").write_text(d980)
# 2, in nikon-z9-pcie.h: the board's DRAM, not the machine's.
pcie = (src / "nikon-z9-pcie.h").read_text()
for old, new, n in (("MACHINE(s)->ram_size", "s->ram_size", 2),
                    ("MACHINE(s)->ram,", "s->z63_dram,", 1)):
    if pcie.count(old) != n:
        sys.exit("nikon-z9-pcie.h: expected %d of %r, found %d" %
                 (n, old, pcie.count(old)))
    pcie = pcie.replace(old, new)
(tree / "hw/arm/nikon-z9-pcie.h").write_text(pcie)
for header in sorted(src.glob("nikon-*.h")):
    if header.name not in ("nikon-z9-pixels.h", "nikon-z9-pcie.h",
                           "nikon-z9-d980.h", "nikon-z9-capture-nv16.h"):
        (tree / "hw/arm" / header.name).write_bytes(header.read_bytes())
print("wrote hw/arm/nikon-z63-z9lab.c (source sha256 %s) and the model "
      "headers" % sha)
