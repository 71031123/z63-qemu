# Plan: a Z 6III that boots and is usable

Goal: the RTOS and Linux both running on `nikon-z63`, with a display, working
menus, the ISP, and the rest of the camera actually doing something.

The original plan (phases 0-6 below) has been worked through: the camera
boots, draws its menus, takes key presses, runs live view and writes a
photograph to a CFexpress card. What follows is where it stands, measured,
what is known not to work, and the order proposed for what is next. The
history of how it got here is kept short at the end; the commit messages
carry the detail.

## Where it stands (2026-10-13, `mcu-link`)

* **Boot.** The RTOS runs on three A53 cores and starts CPU3 itself
  (`Z63: released CPU3 at pc=0x40160000`); Linux 4.14 boots there to the
  BusyBox shell and starts LaMainApp. The body MCU runs its own firmware
  (`-machine mcu-image=`), with the frame link to the EXPEED, its I2C
  expanders (the buttons), the camera clock (`mcu-rtc=`), the battery's
  ready line and the top LCD (`toplcd-live=`).
* **Display and menus.** The 2D graphics engine renders the GUI's image,
  path, glyph and clear programs (`nikon-z63-gfx.h`, from `../z9-qemu`'s
  renderer, re-checked here); the scanout composes the frame
  (`scanout-dump=`, `scanout-live=`), which z63ui shows. All seven menu
  tabs walk top to bottom without a stop.
* **Input.** Keys through the MCU (`mcu-keys=`, or `qom-set mcu-keys` at
  run time); the shutter button's contacts reach the EXPEED as EXT_INT_4/5.
  The rear touch panel (`nikon-z63-touch.h`: I2C bank 0 slave 0x55,
  EXT_INT_14) takes fingers from `qom-set /machine touch x:y` / `up` in its
  1024x682 screen space; a tap on the live view's i icon opens the i menu.
* **Live view.** The sensor streams from a Bayer file (`z9-capture-raw=`)
  through `../z9-qemu`'s capture models (`-machine z9-capture=on`, default
  props in `nikon-z63-z9lab.h`), the vector DSPs and the display's direct
  input; frame by frame, with DISP cycling through its screens, the
  histogram among them (its bins read 0).
* **Stills.** With custom setting d6 = electronic shutter, a release writes
  DCIM/xxxNZ6_3/DSC_nnnn.JPG (6048x4032, Exif "NIKON Z6_3") to the card and
  live view resumes, release after release.
* **Storage.** NAND (the "ANAND" store, `nand=`), the settings journal in
  SNOR_USER (written; not saved to the file), a CFexpress card on PCIe
  (`cfexpress=on`, QEMU's nvme; the camera formats it), an empty SD slot.
* **USB.** `-machine usbip=<socket or host:port>` puts a host on the
  camera's USB-C port (`nikon-z63-usbhost.h`) in front of a device-mode
  DWC3 (`nikon-z63-dwc3.h`), with the cable in (`usb-cable=`). The camera
  enumerates as 04b0:0454 (Still Image class) and answers PTP over USB/IP:
  `z63-tools/ptp.py <socket> info | ls | get | get-latest | capture`
  (Linux's `usbip attach` + gphoto2 against `usbip=tcp:...:3240` should
  work too; not tried). On the camera's screen the first session brings
  up "upload priority mode"; a remote release (InitiateCaptureRecInMedia,
  electronic shutter set) writes the picture to the card and the host
  downloads it.
* **Standby.** 30 s after live view starts with no key pressed, the
  camera's suspend-to-RAM runs to its end -- cores off, DRAM in
  self-refresh, the power-hold line dropped -- and `-machine power-off=`
  decides what follows (default: a clean guest shutdown).
* **Playback.** The JPEG cores decode (`z63-jpeg-decode`): PLAY decodes the
  newest picture's 1620x1080 preview. It stops at the next step, the
  resizer (below).
* **Regression.** `z63-tools/smoke.sh` passes, but checks less than it
  should: see "Next", item 1.

## Known not to work

Ranked by how much of the camera each one blocks.

1. **Playback stops at the resizer.** After the decode, the resizer scales
   the picture from RAM: A1 (0x15421100) `+4 = 0x5001` at pc 0x40c27448,
   with the coefficient banks 0x15427000/0x15428000 and output instance
   0x15432000. `../z9-qemu` models RAM input only for the thumbnail route
   (A2 -> F4 -> B4, `nikon-z9-thumbnail-nv16.h`).
2. **Shutter types other than electronic stall.** At auto, mechanical and
   EFCS the still waits for image outputs that never come (items 0x274F/
   0x2750 = 0x2A01/0x2038, live-view readout type 2).
3. **A d6 change after an early half-press is late.** Half-press, then set
   d6 to electronic: a release within ~10 s of leaving the menu still takes
   the old shutter's path and stops on the JPEG core (0x15e20400). After
   ~70 s idle it works. Fourteen settings items differ between the two
   states (0x1526, 0x20a2, 0x20d6, 0x20e6, 0x242f, 0x24ab/ac, 0x270a/b,
   0x4001, 0x4800/3, 0x5701, 0x58b); what decides is not known.
4. **No wake from standby, and no standby after a key.** An untouched boot
   goes to standby at ~68 s and, with the default, the machine shuts down.
   After any key press the camera never goes to standby at all, which the
   body would after 30 s -- unexplained. The wake is understood (below) but
   not modelled.
5. **Settings do not persist across boots.** SNOR_USER writes are not
   saved (an opt-in `snor-user-save=` was proposed), so d6 must be set
   every boot.
6. **Only the first remote release works.** It is taken from upload
   priority mode (live-view state 0xA03D8221C = 4); after it the camera
   is back in live view (state 2), and the next InitiateCaptureRecInMedia
   answers 0x200F after 20 s: the release (sub_40F903B8, case 2) waits 10 s
   each for flags 0x40000000 then 0x100000 on group 0xA03D81618 and gets
   neither (the capture service returns 32, the PTP handler maps it). No
   static setter of 0x40000000 was found. Releases from the shutter button
   keep working.
7. **Smaller ones, each seen once:** live-view zoom ends in camera error
   0x40 with the scanout stopped; AF-ON with no lens leaves the camera
   unresponsive; Setup > clean image sensor NACKs on I2C bank 2 address
   0x34; voice-memo options and the colour-balance picture use GFX draws
   the model skips (YUV targets, sampler mode); movie recording, the VPU
   (0x16010000) and ProRes (0x16000000) have not been reached.

Deliberately not modelled: the ARM IPCU at 0x0C851000 (a storage stand-in
would make sends "succeed" and then hang -- never reached), the NOR
calibration commands of sub_455CB8CC (never reached).

## Next, in the order proposed

1. **Make smoke check Linux again.** `z63-tools/frontier` still records
   0x15540000, which no longer stops anything, and its note says Linux is
   broken in the full machine -- it is not any more (BusyBox, LaMainApp).
   Clear the line so smoke's Linux check runs, with `power-off=continue`
   so the 68 s standby does not end the run. Cheap, and it guards the
   whole machine instead of half of it.
2. **Playback's resize.** Model the RAM-input route the playback job
   programs (item 1 above): A1's input plane and geometry, the scaler
   instance and the 0x1543 output, and the completions its job waits for.
   PLAY should then show the picture.
3. **Wake from standby.** Static analysis found it a warm reboot, not a jump
   back: the MCU's power manager polls the power-hold line (MCU PG12 <-
   EXPEED port 3 bit 11, inferred) after the power-off frame, cuts every
   EXPEED rail but DRAM's (PE11), and on an enabled wake line restores
   them, raises the resume flag (PD10 -> port 3 bit 6) and releases the
   EXPEED's reset (PC4). The EXPEED's start-up takes port 3 bit 6 high as a
   resume (the DRAM init's mode 3; sub_40D6F7F0 at 0x40d6f844 with byte
   0xa1bff7880). Needed: the two wires, an EXPEED-only reset that keeps
   DRAM and the MCU, the CPU3 hand-off re-armed. Together with finding why
   a key press disables standby, this is the "keep it awake" the z63ui
   user asked for.
4. **The other shutter types** (item 2), then **the late d6** (item 3):
   both are in the capture planning, and the electronic-shutter path that
   works is the reference.
5. **Persist settings** behind an opt-in property (item 5).
6. The histogram's bins (computed from the RAW pipeline's frame), and the
   smaller items as the UI sweep reaches them.
7. **Wi-Fi** (scouted 2026-10-13, nothing built): the radio is a Cypress
   CYW43455 (FullMAC) on the SDIO host at 0x17830000 (SPI 97-99, the empty
   slot of `nikon-z63-wlsd.h`), driven by **Linux** -- brcmfmac with
   firmware cyfmac43455-sdio 7.45.268 from the initramfs, wpa_supplicant /
   hostapd run by LaIfCtrl, the PTP/IP listener (TCP 15740) in
   LaNetCameraCtrl. The RTOS only orders it over the IPCU (0x0C851000,
   deliberately unmodelled), which is the first gate. Then: an SDIO card
   model (QEMU has none, and `hw/sd/sdhci.c` never raises CARDINT), the
   chip's backplane and SDPCM/BCDC command responder (the firmware is
   accepted, never run), and its data channel bridged to `-netdev user`
   with `hostfwd=tcp::15740`. Roughly 4-5k lines; a first test without the
   IPCU is modprobe sdhci-nikon + wpa_supplicant + udhcpc by hand from the
   BusyBox console.

## How the work is done

The method has not changed and is written up in `register-windows.md`: a
stop names a PC, the PC names a function, the function says how its driver
gets the device base, and the block is modelled from the driver, not from
the accesses that happened to be seen. The instruments, all one command:

* `z63-tools/where_blocked.py`, `tasks.py` (every RTOS task by name and
  state), `gdb_probe.py`, and the TCG plugins `z63log` (camera errors,
  function calls and callers), `z63watch`, `z63ftrace`;
* the idasql databases of the EXPEED image, the loader and the MCU
  firmware, and `make_window.py` / `handle_offsets.py` /
  `window_pointers.py` for register sets;
* sweeps: a static one of every fixed device address the image
  materialises against the board's windows, and a scripted UI walk that
  attributes each stop to the key that caused it (`shots.sh` steps).

`../z9-qemu`'s capture models come in through `z63-tools/import_z9lab.py`,
which writes `hw/arm/nikon-z63-z9lab.c` and reproduces it exactly: change
the script (each Z 6III edit sits behind a `z63-*` switch documented in
`z63-tools/z9lab_attach.c.in`), never the generated file.

Run on exapfs (M4, bare metal): the development VM's guest clock runs ~6x
slower, and firmware timeouts behave differently on the two.

## How it got here

* **Phase 0-1, integration and interrupts.** HDMI and USB wired; the board
  learned to raise interrupts only when the firmware arms them; the IRQ
  name table (rodata 0x41847000, SPI *n* at +0x20n) names every line.
* **Phase 2, the crank.** The loader band and the image placed in DRAM
  where the firmware's page tables expect it (undefined instructions
  102,715 per 30 s -> 0); the NAND controller (EXS1780); the per-unit
  SNOR_USER body (without it a 2^32 loop desynchronises the module
  lifecycle); dozens of blocks modelled from their drivers, the history in
  `z63-tools/frontier`. Exit reached: 189 named tasks, the GUI among them.
* **Phase 3, pixels.** The scanout composes frames; the NoC bus windows,
  XDMAC's bus translation and the DSP memories made the GUI's buffers real;
  the graphics engine's draw programs were ported and re-verified one at a
  time.
* **Phase 4, input.** The body MCU's own firmware, run as a second machine
  (an STM32 model), linked to the EXPEED by its SPI frames and handshake
  wires; buttons through its I2C expanders; MENU opens.
* **Phase 5, CFexpress.** QEMU's DesignWare host with the unrolled iATU,
  the CFG0 region, the link wrappers, and `-device nvme`.
* **Phase 6, ISP and capture.** `../z9-qemu`'s capture models (revision
  deb3a75) in front of the board's windows; the DSPs' bus windows widened
  to all of DRAM (the live-view stall); the shutter mechanism answered by
  the MCU; the still through engine 0x150c, its frame end and the JPEG
  cores (`z63-still-capture`).
* **This round.** Standby to its end (`power-off=`); a static sweep closed
  the register gaps it found (sensor interface banks, devices 0x184 and
  0x1cc-0x1ce, EXS1784); the histogram; JPEG decode.

## Rules that do not bend

The board's existing discipline is the reason any of this is trustworthy, and
it stays:

* An access the model does not understand **stops the machine with its PC**.
  It never returns an invented value. A stop is a lead; a silent zero is a bug
  discovered hours later.
* Anything asserted that hardware could refuse is labelled a declared choice
  at the point it is asserted, naming what is unmeasured.
* Every modelled behaviour cites the firmware address that demanded it.
* `smoke.sh` green before and after every integration.
