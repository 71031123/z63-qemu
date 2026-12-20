# Reproducing the S45 Baseline

This guide builds the Z6III emulator from source and runs the same three-tier
regression suite used to characterize `BL-20261211-S45`.

## 1. Requirements

- Linux x86_64 or WSL2 (Ubuntu 24.04 recommended), non-root user.
- ~2 GB disk for source + build (assets need additional space).
- Python 3.10+; `ffmpeg`/`ffprobe` on `PATH` or set `Z63_FFMPEG_DIR` (needed for
  `.MOV` verification and frame conversion). `PIL` (Pillow) is used by the media
  verifier.
- Your own legally obtained Nikon Z6III C2.00 and/or C2.01 firmware and a serial-NOR
  dump from a camera you own. **No firmware or camera-specific data is in this repo.**

## 2. Build

```bash
./configure --target-list=aarch64-softmmu --enable-plugins --disable-docs --disable-werror
make -j"$(nproc)"
bash z63-tools/plugins/build.sh
./build/qemu-system-aarch64 --version
```

- Expected frozen binary SHA-256 (for reference; source builds are not necessarily
  byte-identical): `8a8c751e640f31960f01da78e68dcf959d3387657ceb62ae4dc3d0bc439a10ca`.
- `--enable-plugins` is required for Tier 2 `libz63ftrace.so` / `libz63watch.so` and
  Tier 3 `debug_base`.
- The frozen binary was built with `--extra-cflags="-O3 -march=native"` on the build
  host; omit that flag for a portable binary.

## 3. Prepare `Z63_LAB` assets

The harness looks for assets under `Z63_LAB` (default: repository root):

```text
$Z63_LAB/
  stage-assets/
    bios.bi      # EG plaintext firmware (C2.00 or C2.01)
    loader.bin   # loader_0x40000000-0x40160000.bin
    mcu.bi       # ex2010_0200a0.bi
    bars.raw     # generated test pattern (640x480, 12-bit NZ9RAW1)
    snor.bin     # per-unit SNOR_USER body from your camera dump
    nand.img     # NAND image containing the Linux (li) payload
  assets/presets/          # optional fast-SNOR presets
    snor_es_jpeg.bin
    snor_es_nef14.bin
  run/                     # generated run directories
```

### 3.1 Firmware input names and reference hashes

| Input | File name | SHA-256 (reference) |
|---|---|---|
| C2.00 EG | `eg2010_0200i1.bi` | `736ceaacdd63dc233e51d68beb85378242788e2467773e762b038b2f41c47fda` |
| C2.01 EG | `eg2010_0201i0.bi` | `d78e4d0358f550d9f3a3a9da3a8beee314a3b90de8bcc13117e029f7821cf252` |
| MCU image | `ex2010_0200a0.bi` | `41149887a9d47f82d67694e7bfaa86bb40c9f3a48709ee988904e6558921ee56` |
| Loader | `loader_0x40000000-0x40160000.bin` | `9caa1e563b110b7ca3b348c2df7376dfccc38fe3afe9464dbcbf9df0cd0d99a2` |
| Test pattern | `bars.raw` | `50f30107b952e0f0f2469f3546d8e485a311e0069de4eabdd7ccd127b773370d` |
| NAND (reference) | `nand.img` | `b4154c1ba3ff095559ee20c281a5c33d09b2036776a015dec54c146ae7b1c985` |
| SNOR (reference, per-unit) | `snor.bin` | `6da90422f9e2b802d736132d58a4282d7aa1f28bed657ffba11903bd066538cf` |
| Optional ES JPEG preset | `snor_es_jpeg.bin` | `69f28e573986f6669ff0c9f87de61931696bce740517ec91913232767b2f2015` |
| Optional ES NEF preset | `snor_es_nef14.bin` | `d4cdf50f6ede87e58aa290ba11286f8bd6914a4ec92d39b5e2b947e76acac508` |

The SNOR hashes above describe the per-unit bodies used for the published
measurements. They are **not** downloadable from this repo and should not be
committed. With your own camera dump the hashes will differ; the regression still
exercises the same model.

### 3.2 Generate `bars.raw`

```bash
mkdir -p "$Z63_LAB/stage-assets"
python3 z63-tools/make_raw.py "$Z63_LAB/stage-assets/bars.raw" 640 480 12
```

### 3.3 Provision `snor.bin`

**Option A — your own full NOR dump (full capabilities):**

```bash
python3 z63-tools/snor_user_extract.py /path/to/your_full_nor_dump.bin \
    "$Z63_LAB/stage-assets/snor.bin"
```

**Option B — synthetic ENDM framing (minimal boot/contract experiments only):**

```bash
python3 z63-tools/snor_user_input.py "$Z63_LAB/stage-assets/bios.bi" \
    "$Z63_LAB/stage-assets/snor.bin"
```

`snor_user_input.py` writes only the firmware-required `ENDM` markers. It is **not**
calibration/parameter data and is not expected to reproduce the complete
capture/playback/media workflow; use a per-unit dump for the full suite. Helper
scripts `z63-tools/snor_user_sensor_version.py`, `snor_user_capture_index.py`,
`snor_user_sensor_tables.py`, and `snor_user_clear_error.py` document declared edits
for specific input bodies.

### 3.4 Provision `nand.img` (Linux payload in NAND)

`nand_provision.py` boots the emulator once with a blank (non-existent) NAND file and
lets the firmware write the `li` component into its own NAND store:

```bash
python3 z63-tools/nand_provision.py \
    --qemu build/qemu-system-aarch64 \
    --eg "$Z63_LAB/stage-assets/bios.bi" \
    --loader "$Z63_LAB/stage-assets/loader.bin" \
    --snor-user "$Z63_LAB/stage-assets/snor.bin" \
    --li /path/to/li2010_0200i1.bi \
    --nand "$Z63_LAB/stage-assets/nand.img"
```

Use `li2010_0201i0.bi` for the C2.01 run. The `--nand` target must not already exist.
The reference output hash is in the table above; the contents depend on your firmware
and SNOR body.

### 3.5 ES-preset SNOR bodies (required for the still-capture suite)

The fast still-capture/playback/SD/single/burst/dual-card cases need a pre-configured
electronic-shutter SNOR body under `$Z63_LAB/assets/presets/`:

```text
assets/presets/
  snor_es_jpeg.bin    # electronic shutter JPEG preset
  snor_es_nef14.bin   # electronic shutter 14-bit NEF preset
```

These are derived from per-unit camera data and are **not** distributed here. They
must come from your own camera dump / preset preparation; reference hashes for the
bodies used in the published runs are in the table above. Without them, the harness
falls back to the legacy menu-driven plan, which is tied to C2.00 golden frame hashes
and is not a reliable C2.01 substitute; those cases may fail or time out. Boot, menu,
USB/PTP, movie LiveView, and `movie` recording can still be exercised with a base
`snor.bin`.

## 4. Minimal launch

```bash
export EG="$Z63_LAB/stage-assets/bios.bi"
./run-z63.sh            # serial console
./run-z63.sh -d         # guest_errors/unimp log to /tmp/z63-qemu.log
./run-z63.sh -g         # wait for GDB on :1234
```

`run-z63.sh` uses `-bios "$EG"` and does not attach card/NAND/MCU images; use the full
machine command generated by the regression harness for media/storage cases.

## 5. Three-tier regression

### Tier 1 — repo contracts (0 QEMU)

Default mode is `repo`: source manifest lock, baseline metadata, binary executable
check, required assets/plugins, tracked-tree hygiene, harness syntax, seqlock contract,
and privacy scan.

```bash
python3 tools/regression/run_regression.py --tier 1 \
    --qemu-bin build/qemu-system-aarch64 --lab-dir . --q-dir . --tier1-mode repo \
    --out /tmp/z63_tier1.json
```

If `stage-assets/` is outside the repo, set `Z63_LAB=/path/to/lab` (and pass
`--lab-dir` if desired). In repo mode the binary SHA is recorded but **not** required
to equal the frozen SHA, because source builds differ; pass `--tier1-mode lab`
with the internal frozen baseline registry only if you are reproducing the original
lab five-way lock.

### Tier 2 — MMIO/device contracts (no firmware)

```bash
python3 tools/regression/run_regression.py --tier 2 \
    --qemu-bin build/qemu-system-aarch64 --q-dir . --out /tmp/z63_tier2.json

# Red -> green check: expected 3/4 FAIL, exit code 1
python3 tools/regression/run_regression.py --tier 2 \
    --qemu-bin build/qemu-system-aarch64 --q-dir . --inject-fail \
    --out /tmp/z63_tier2_inject.json
```

### Tier 3 — guest acceptance (requires assets)

```bash
python3 tools/regression/run_regression.py --tier 3 \
    --qemu-bin build/qemu-system-aarch64 --lab-dir . --q-dir . \
    --smoke --parallel 4 --resume /tmp/z63_reg.json --out /tmp/z63_report.json
```

Useful selectors:

```bash
--cases cold_boot,menu_nav,mcu_smp_sensor,usb_ptp,jpeg_playback_lv,single_nef14,debug_base,movie_liveview,movie,sd_write,dual_card_rw,burst_nef14
--cases cold_boot,stability_10min --full --parallel 1   # 10 cold boots + 600 s stress
--cases movie                                            # PTP 0x9435(1)/0x920A/0x920B
```

Notes:

- `--parallel` is clamped to 1..5 and guarded by the 5-slot
  `QemuSlotLock` (`/dev/shm/z63_qemu_slots`). Never `pkill`/`killall qemu-system`;
  the harness terminates only its own child processes.
- Menu/UI cases should be run serially; concurrency can cause input drops and timing
  jitter (observed once each for c200 `dual_card_rw` and c201 `movie_liveview`).
- `--resume <file>` binds the ledger to the QEMU binary, harness and asset hashes, so
  changing any of them invalidates stale PASS entries.
- `--fast-snor` uses the optional ES presets. If they are absent, the still-capture
  cases fall back to the legacy menu-driven plans (C2.00 golden-frame based); do not
  treat fallback failures as a firmware/media regression without checking that the
  presets exist.
- `movie` records a valid `.MOV` video track on both C2.00/C2.01, but its
  `media_verifier` gate currently reports `media_pass=0/1` because the test does not
  inject audio (the audio stream is completely silent). Inspect the report's
  `media_verification` object for video-track evidence; do not interpret the overall
  `movie` check failure as “recording did not happen”.

### Standalone C2.01 movie probe

`tools/regression/movie_c201_probe.py` runs the same PTP `0x9435(1)/0x920A/0x920B`
recording flow as the `movie` case but prints the `152C`/`1530` ACK counters and the
C2.00 PA word (`0xa03d817b0`) it observed, and writes a JSON report. It is useful
when investigating C2.01 movie-LiveView readiness:

```bash
python3 tools/regression/movie_c201_probe.py \
    --qemu-bin build/qemu-system-aarch64 \
    --lab-dir . --q-dir . \
    --assets-dir /path/to/c201_assets \
    --out /tmp/movie_c201_probe.json
```

The asset directory needs the same `bios.bi`, `loader.bin`, `mcu.bi`, `bars.raw`,
`nand.img` and `snor.bin` layout as `stage-assets/`. Like `movie`, the probe does
not inject audio, so `media_verifier` reports the audio stream as silent
(`media_pass=0/1`) while the video track is valid.

### Dual-version comparison (C2.00 vs C2.01)

Each asset directory needs `bios.bi`, `loader.bin`, `mcu.bi`, `bars.raw`, `nand.img`,
and `snor.bin` (optional presets are read from `$Z63_LAB/assets/presets/`):

```bash
python3 tools/regression/run_dual_version.py \
    --qemu-bin build/qemu-system-aarch64 \
    --assets-c200 /path/to/c200_assets \
    --assets-c201 /path/to/c201_assets \
    --out-dir /tmp/z63_dual \
    --tier all --smoke \
    --cases cold_boot,menu_nav,mcu_smp_sensor,usb_ptp,jpeg_playback_lv,single_nef14,debug_base,movie_liveview,sd_write,dual_card_rw,burst_nef14 \
    --fast-snor --parallel 4
```

The two runs execute sequentially and `dual_summary.json` is PASS only if both
versions pass (or both hit the expected red→green failure with `--inject-fail`).
C2.01 movie readiness uses the `152C/1530 ACK` log criterion; C2.00 uses the PA word
`0xa03d817b0 == 2` (the harness accepts either once the corresponding handshake is
complete).

### Full acceptance

```bash
python3 tools/regression/run_regression.py --tier all --full \
    --qemu-bin build/qemu-system-aarch64 --lab-dir . --q-dir . \
    --fast-snor --parallel 4 --resume /tmp/z63_full.json --out /tmp/z63_full_report.json
```

`--full` runs 10 cold boots and the 600 s / 40-cycle stability loop in addition to
the full case set. Expect roughly 20–25 minutes depending on host load.

## 6. Environment variables

| Variable | Meaning |
|---|---|
| `Z63_LAB` | Root containing `stage-assets/`, optional `assets/presets/`, `run/` (default: repo root) |
| `Z63_QDIR` / `--q-dir` | Emulator source tree (default: repo root; used for `z63-tools/` and plugin `.so`) |
| `Z63_QEMU` / `--qemu-bin` | Emulator binary path |
| `Z63_REG_ASSETS_DIR` | Override asset directory for a single firmware-version run |
| `Z63_REG_FW_TAG` | Label used by `reg_one.py` banners (`c200` / `c201`) |
| `Z63_REG_RUN_ROOT` | Override run output root (default: `$Z63_LAB/run`) |
| `Z63_FFMPEG_DIR` | Directory containing `ffmpeg`/`ffprobe` when not on `PATH` |
| `Z63_SLOTS_DIR` | Override QEMU slot-lock directory (default `/dev/shm/z63_qemu_slots`) |

## 7. Privacy and redistribution

- Never commit firmware (`*.bi`), full NOR/SNOR dumps, presets, card images
  (`*.raw`), captured media, compiled `.so` or `run/` outputs; `.gitignore` excludes
  these paths.
- The regression suite performs a privacy scan of tracked files and commit identities
  in Tier 1 repo mode.
- Simulator verification is not a substitute for real-camera testing.
