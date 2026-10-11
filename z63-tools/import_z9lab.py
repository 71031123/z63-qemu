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
  2. the state gains ram_size (was MACHINE(s)->ram_size) and a compat flag;
  3. with the compat flag, unknown_access() records a miss and returns,
     instead of printing and stopping -- the board decides what a miss means;
  4. the two lines that set the Z 9's CPU patch fields (wl_event_peer/
     wl_event_block, from its arm-service-events.patch) are removed, and the
     runtime-clock-state report shows that patch's counters as zero: this
     tree has no such patch, and the service-core event model is refused;
  5. the machine class fields go, and nikon_z9_init stays only as unused
     reference (the attachment below replaces it);
  6. an attachment section is appended: object creation, switches, and the
     capture interrupts and timers on the board's GIC.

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

attach = (here / "z9lab_attach.c.in").read_text()
(tree / "hw/arm/nikon-z63-z9lab.c").write_text(head + lab + attach)
for name in ("nikon-z9-pixels.h", "nikon-raw-pixels.h"):
    (tree / "hw/arm" / name).write_bytes((src / name).read_bytes())
print("wrote hw/arm/nikon-z63-z9lab.c (source sha256 %s) and the two pixel "
      "headers" % sha)
