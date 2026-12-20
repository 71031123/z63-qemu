# S45 Capability Boundaries and Evidence

Baseline: `BL-20261211-S45` (source baseline `a4c8f87f740a670acd41562aeab61029f470648b`,
frozen binary SHA-256 `8a8c751e640f31960f01da78e68dcf959d3387657ceb62ae4dc3d0bc439a10ca`).
Measurements in this file are simulator results from 2026-12-20 on C2.00 and C2.01
firmware assets; they are not real-camera results.

## 1. Simulator-verified capabilities

### 1.1 Boot, display and controls

| Capability | Observed result | Notes |
|---|---|---|
| Cold boot to non-black LiveView | C2.00 10/10, mean 3.25 s; C2.01 10/10, mean 2.743 s | Idle serial runs; 4-way parallel runs were 7.874 / 10.289 s |
| Menu navigation | LV → menu → scroll → LV hashes captured; `top_bytes=69632`; rc=0 | Both firmware versions |
| MCU SPI IPC | `spi_up=True` | Both versions |
| SMP health | `rtos_pc=True`, `m4_cpu=True`, `linux_cpu3=True` | Both versions |
| Half-press AF/AE LiveView | `lv_after_half_non_black=True` | Conditional model, not silicon `0x150d` |
| Movie LiveView | `152C_ACK=16`, `1530_ACK=16`, frames grow, `unmapped=0`, non-black | Both versions |

### 1.2 USB, PTP and still/media

| Capability | Observed result | Notes |
|---|---|---|
| USB PTP | `VID:PID=04b0:0454`, OpenSession, `GetDeviceInfo` 645 B | Both versions |
| JPEG playback + LV | `usb_capture_1_294e1c4d.JPG` 774,825 B; `media_pass=1/1` | Both versions |
| Single 14-bit NEF | 19,023,703 B; `z9_1540_hits=17`; `media_pass=1/1` | Both versions |
| 3-shot 14-bit NEF burst | `true_14bit=3`, `media_pass=3/3`, `fake_43MB=0`, all sizes 19,023,703 B | Both versions |
| SD write | 2 JPEG files (`DSC_7245/7246.JPG`, 774,825 B each); `media_pass=2/2`; no unmapped | Both versions |
| Dual CF+SD | Storage IDs `0x10001`/`0x20001`, slot-2 backup (`0xD148=1`), `0x9207=0x2001`, one JPEG per card, `media_pass=1/1` | Both versions |
| 16:9 4K movie recording | C2.00 `GJC_7245.MOV` 2,098,300 B / 291 frames; C2.01 2,080,513 B / 288 frames; HEVC Main 10, 3840×2160, 60 fps, non-black | PTP `0x9435(1)/0x920A/0x920B`; audio stream silent because test does not inject audio. C2.01 readiness uses the `152C/1530` ACK counters; the standalone probe `tools/regression/movie_c201_probe.py` records the same flow |

### 1.3 Debug and stability

| Capability | Observed result |
|---|---|
| GDB stub | Reply `$T05thread:01;#07` |
| TCG plugins | `libz63ftrace.so` with `ftrace_bytes=27`; `libz63watch.so` prelaunch rc=0 |
| 10-minute stability | 600 s / 40 cycles per version; no deadlock; non-black; QEMU rc=0 |

### 1.4 Regression contracts

- Tier 1 (repo mode): source manifest lock, baseline metadata, binary executable check,
  required assets/plugins, tracked-tree hygiene, harness syntax, seqlock contract,
  privacy scan.
- Tier 2: 4/4 (SDHCI hotplug, GDB stub attach, ftrace plugin, watch plugin).
- Red→green: Tier 2 `--inject-fail` → 3/4 FAIL, exit code 1 (deliberately corrupted
  expectation is rejected).
- Dual-version matrix: 26/26 BOTH PASS after serial rerun of two load-jitter cases
  (the first 4-way parallel run had c200 `dual_card_rw` and c201 `movie_liveview`
  fail; both passed when rerun alone; cold-boot time also increased under load).

## 2. Hard model limits (source-verifiable)

| Limit | What it means | Source anchors |
|---|---|---|
| Silicon `0x150d` AE statistics DSP / PDAF DSP not modeled | AE/PDAF behavior is approximate; on C2.01 the C2.00-only fast paths are SHA-gated off; startup reports “silicon 0x150d AE DSP & PDAF DSP not yet modeled” | `hw/arm/nikon-z63-ae.h:6,104`; `hw/arm/nikon-z63.c:7516-7524` |
| Wave5 busy-window write rejection | While `w->busy`, writes other than `0x34/0x3c/0x48/0x20/0x24` are rejected; `busy = (w->job != NULL) || (w->dec_busy_mask != 0)` | `hw/arm/nikon-z9-wave5.h:1911-1927`, `:222-230` |
| `state_pb_h265_og` no discriminative power | Consequence of the Wave5 busy contract: the main-line B playback gate cannot distinguish pass/fail in QEMU (F-36 remains open) | Same Wave5 anchors; see failure ledger F-36 |
| `pwr-wake` full wake to LiveView not modeled | Power-domain standby/wake attributes exist, but complete wake to LiveView is not modeled or covered by the suite | `hw/arm/nikon-z63.c:712-753,1001,2911,4214-4358,10857` |
| Audio not injected in `movie` test | `media_verifier` sees a completely silent audio stream and therefore marks the overall media check failed (`media_pass=0/1`), although the video track is valid | `media_verifier.py` video stream checks; `movie` test flow |

## 3. Not reproduced / unverified here

- **3:2 Open Gate (3840×2560) recording:** only historical S42 evidence with C2.00 +
  an external SAPP Open Gate plugin (931,836 B, HEVC Main 10 level 6.0, 45 frames).
  No SAPP plugin is included in this repository; stock assets record standard 16:9
  3840×2160.
- **H.265 24p/25p real-camera recording:** known black-screen/hang issue, not verified.
- **Real-camera SAPP plugin behaviors:** separate work line; simulator pass is not a
  real-camera pass.
- **3:2 / Open Gate through stock simulator assets:** not claimed.

## 4. Real-camera evidence (separate work line, not re-run here)

The following were verified on physical Z6III hardware in the SAPP card-loader work
line (C2.01 baseline `v0.2.2-c201`); they are listed to avoid confusing simulator and
real-camera boundaries:

- H.265 10-bit 4K 3:2 (3840×2560 30p) standby/recording/in-camera playback (playback
  was operator-reported, no probe log).
- N-RAW Open Gate without stretching (probe log available).
- Probe six-file grouping (86 targets covered; probe logs available).
- C2.00 S44 archived plugin features (historical).

## 5. Tool and test notes

- The harness includes `tools/regression/ptp_remote.py` (GPL-2.0-or-later), so `movie`
  no longer fails at import time.
- C2.01 does not mirror the C2.00 PA word `0xa03d817b0 == 2`; the harness therefore
  also accepts the `152C`/`1530` ACK handshake (`Z9_152C_CONFIG ... value=5` and
  `Z9_1530_CONFIG ... value=4` counts ≥5) for movie LiveView readiness.
- The 5-slot `QemuSlotLock` caps global QEMU concurrency at 5; only child PIDs are
  terminated.
- ES-preset SNOR bodies (`snor_es_jpeg.bin` / `snor_es_nef14.bin`) are derived from
  per-unit camera data and are not in the repository; the automated still-capture
  suite requires them. The legacy menu-driven fallback is C2.00-golden-frame based
  and is not a reliable C2.01 substitute.
- Simulator-verified item counts and exact measurements are reproduced in the
  `README.md` table; for source-level claims, cite the anchors above from the target
  tree.
