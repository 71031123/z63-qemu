# Nikon Z6III QEMU Emulator — S45 Baseline (`BL-20261211-S45`)

This repository contains a QEMU 10.2.4 fork that models a **Nikon Z6III (EXPEED 7)**
machine (`-machine nikon-z63`) for firmware research and regression testing. It is a
software TCG model (no KVM, no GPU passthrough). The **same source baseline** supports
both **C2.00** and **C2.01** Z6III firmware images; see
[docs/CAPABILITY_BOUNDARIES.md](docs/CAPABILITY_BOUNDARIES.md) for the full evidence
and hard limits.

> **Scope:** simulator-side results only. A simulator pass is not a real-camera pass.
> This repository contains **no Nikon firmware, no full NOR/SNOR camera dumps, no
> card images, no test media, and no prebuilt binaries**. You must supply your own
> legally obtained firmware and camera data.

## Verified capabilities (frozen S45 binary, 2026-12-20)

The measurements below were made with the frozen S45 binary
(SHA-256 `8a8c751e640f31960f01da78e68dcf959d3387657ceb62ae4dc3d0bc439a10ca`)
on both C2.00 and C2.01 firmware assets. Exact commands and prerequisites are in
[docs/REPRODUCE.md](docs/REPRODUCE.md).

| Area | What works (simulator verified) |
|---|---|
| Boot / LiveView | Cold boot to a non-black LiveView frame: C2.00 10/10, average **3.25 s**; C2.01 10/10, average **2.743 s** (idle serial runs; 4-way parallel runs took 7.874 / 10.289 s). |
| UI / controls | Menu navigation (LV → menu → scroll → LV), half-press focus/metering LiveView update, MCU key/SPI IPC, SMP health (RTOS, M4, Linux CPU3). |
| USB / PTP | DWC3 device + USB/IP PTP, `VID:PID=04b0:0454`, `OpenSession`, `GetDeviceInfo` 645 bytes. |
| Still capture | JPEG 774,825 B (6048×4032); single 14-bit lossless NEF 19,023,703 B; 3-shot 14-bit NEF burst (all 19,023,703 B); independent `media_verifier` passes. |
| Storage | SD-only write: 2 JPEG files; dual CF+SD: two storage IDs, slot-2 backup (`0xD148`), one JPEG on each card. |
| Movie LiveView / recording | Movie LiveView (152C/1530 ACK handshake). 16:9 4K recording via PTP `0x9435(1)/0x920A/0x920B`: **C2.00** `GJC_7245.MOV` 2,098,300 B / 291 frames, **C2.01** `GJC_7245.MOV` 2,080,513 B / 288 frames; HEVC Main 10, 3840×2160, 60 fps, decoded non-black. C2.01 readiness uses the `152C/1530 ACK` counters (the C2.00 PA word `0xa03d817b0 == 2` reads 0 on C2.01); the standalone probe `tools/regression/movie_c201_probe.py` prints those counters. |
| Debug | GDB stub reply `$T05thread:01;#07`; TCG plugins `libz63ftrace.so` and `libz63watch.so` load and trace. |
| Stability | 600 s / 40-cycle menu/playback/half-press stress loop: no deadlock, non-black frames, rc=0 on both versions. |
| Regression harness | Tier 1 repo contracts; Tier 2 4/4 (SDHCI hotplug, GDB stub, ftrace, watch); `--inject-fail` red→green (3/4 FAIL, rc=1); dual-version 11-case matrix 26/26 after serial reruns of two load-jitter cases. |


The C2.01 movie figure was first recorded with the standalone probe `tools/regression/movie_c201_probe.py` (ACK-based readiness); the same ACK criterion is now part of `tools/regression/tier3_guest_acceptance.py`, so `--cases movie` works on both firmware versions.

### Known limits and non-goals

- **Silicon `0x150d` AE statistics DSP / PDAF DSP are not modeled.** A conditional
  `ae-meter-model` is an approximation, not silicon behavior
  (`hw/arm/nikon-z63-ae.h:6,104`, `hw/arm/nikon-z63.c:7516-7524`).
- **Wave5 busy-window contract:** while busy, only writes to `0x34/0x3c/0x48/0x20/0x24`
  are accepted; other offsets are rejected
  (`hw/arm/nikon-z9-wave5.h:1911-1927,222-230`). As a result the downstream
  `state_pb_h265_og` playback gate has **no discriminative power in QEMU** (F-36 open).
- **`pwr-wake` full wake to LiveView is not modeled.** Only the standby/wake power
  domain pieces exist (`hw/arm/nikon-z63.c:712-753,1001,2911,4214-4358,10857`).
- **Movie audio is silent in the current `movie` test** because the test does not
  inject an audio input. `media_verifier` therefore reports `media_pass=0/1` and the
  `movie` check returns `ok=False` even though the video track is valid HEVC Main 10.
  Do not read that as “video encoding failed”; inject audio or treat the video-track
  verification separately.
- **3:2 Open Gate (3840×2560) recording is not reproduced by the stock assets here.**
  Historical S42 evidence used C2.00 + an external SAPP Open Gate plugin (931,836 B,
  45 frames, level 6.0). No SAPP plugin is included in this repository; stock assets
  record standard 16:9 3840×2160.
- **Real-camera H.265 25p/24p is unverified**; real-camera SAPP plugin results are a
  separate work line and are not claimed here.
- **Concurrency caveat:** under 4-way parallel load, c200 `dual_card_rw` and c201
  `movie_liveview` failed once each and passed on idle serial rerun; cold-boot times
  also increased under load. Run menu/UI cases serially and retry single load-jitter
  failures rather than treating them as functional regressions.
- **Capture regression needs ES-preset SNOR bodies.** `snor_es_jpeg.bin` and
  `snor_es_nef14.bin` are derived from per-unit camera SNOR data and are not
  distributed here. The automated still-capture/playback/SD/burst/dual-card cases run
  through the ES-preset PTP path; the legacy menu-driven fallback is tied to C2.00
  golden frames and is not a reliable C2.01 substitute. Boot, menu, USB/PTP, movie
  LiveView and `movie` recording do not require these presets.
- **Builds are not bit-reproducible:** source builds do not necessarily reproduce the
  frozen binary SHA. The expected SHA is recorded for verification if you already have
  a copy of the frozen binary.

## What is in the repository

| Path | Description |
|---|---|
| `hw/arm/nikon-z63*.c/.h`, `hw/arm/nikon-z9-*.h` | Z6III machine and peripheral/video/storage models |
| `z63-tools/` | Card/SNOR/NEF/PTP/debug helper scripts and plugin sources |
| `tools/regression/` | Portable three-tier regression harness, dual-version runner, `ptp_remote.py` |
| `tools/mkfat32_card.py`, `tools/cfread.py` | FAT32 card image builder and read-only card parser |
| `baseline/S45_MANIFEST.json` | Baseline metadata, source-file SHA-256 lock and reference asset hashes |
| `docs/REPRODUCE.md` | Build, asset preparation and regression commands |
| `docs/CAPABILITY_BOUNDARIES.md` | Detailed capability/limit matrix and evidence anchors |
| `run-z63.sh` | Minimal serial-console launch script |

**Not included:** `build/`, prebuilt `qemu-system-aarch64`, firmware (`eg*.bi`,
`li*.bi`, `ex*.bi`), full NOR dumps / per-unit `snor*.bin`, `snor_es_*.bin` presets,
`nand.img`, card images (`*.raw`), captured `.MOV`/`.JPG`/`.NEF`, compiled plugin `.so`
files, and `__pycache__`.

## Build (Linux or WSL2)

```bash
# Build dependencies (Debian/Ubuntu; adjust names for other distros)
sudo apt install -y \
  build-essential ninja-build meson python3 python3-venv pkg-config \
  libglib2.0-dev libpixman-1-dev libfdt-dev zlib1g-dev \
  libjpeg-dev libx264-dev libx265-dev \
  libavcodec-dev libavutil-dev \
  libusb-1.0-0-dev libnuma-dev

./configure --target-list=aarch64-softmmu --enable-plugins --disable-docs --disable-werror
make -j"$(nproc)"
bash z63-tools/plugins/build.sh
```

- `--enable-plugins` is required for `libz63ftrace.so` / `libz63watch.so` and the
  `debug_base` regression.
- The frozen binary was built with `--extra-cflags="-O3 -march=native"`; adding that
  flag matches its performance profile but makes the binary host-CPU specific.
- Runtime libraries (for the built binary): `libglib2.0-0`, `libpixman-1-0`,
  `libfdt1`, `zlib1g`, `libjpeg-turbo8`, `libx264-164`, `libx265-199`,
  `libavcodec60`, `libavutil58`, `libusb-1.0-0`, `libnuma1` (package names vary by
  distribution).

## Quick start

```bash
# 1. Supply firmware (your own copy)
export EG=/path/to/eg2010_0200i1.bi        # C2.00
# export EG=/path/to/eg2010_0201i0.bi      # C2.01

# 2. Minimal serial-console boot
./run-z63.sh

# 3. Prepare full regression assets (see docs/REPRODUCE.md for details)
mkdir -p stage-assets
# copy your bios.bi (EG), loader.bin, mcu.bi; generate bars.raw and nand.img;
# provide snor.bin from your own camera dump
python3 z63-tools/make_raw.py stage-assets/bars.raw 640 480 12

# 4. Run host, MMIO and guest regression contracts
python3 tools/regression/run_regression.py --tier 1 --qemu-bin build/qemu-system-aarch64
python3 tools/regression/run_regression.py --tier 2 --qemu-bin build/qemu-system-aarch64
python3 tools/regression/run_regression.py --tier 2 --qemu-bin build/qemu-system-aarch64 --inject-fail
python3 tools/regression/run_regression.py --tier 3 --qemu-bin build/qemu-system-aarch64 --smoke --parallel 4 --resume /tmp/z63_reg.json
```

Set `Z63_LAB` if `stage-assets/` and `assets/presets/` live outside the
repository root. The still-capture/media regression cases require the ES-preset SNOR
bodies under `assets/presets/`; see [docs/REPRODUCE.md](docs/REPRODUCE.md) for
asset preparation, dual-version, C2.01 movie, full 10-minute stability and
resume-ledger usage, plus exact expected asset hashes.

## License and credits

- QEMU and its Z6III machine additions are distributed under **GPL-2.0** (see
  `COPYING`, `COPYING.LIB`, `LICENSE`); upstream QEMU authors retain attribution.
- The Z6III baseline builds on `WonderLantern/z63-qemu` and QEMU 10.2.4.
- `tools/regression/ptp_remote.py` is under **GPL-2.0-or-later** (SPDX header retained).
- Other regression scripts added here are under **GPL-2.0-or-later**.
- Firmware and camera-specific data are **not** licensed or redistributed by this
  repository; obtain them from your own legally owned hardware/firmware.
