# Nikon Z6III QEMU Emulator (`BL-20261205-S31-FULL`)

[![Baseline](https://img.shields.io/badge/Baseline-BL--20261205--S31--FULL-blue)](https://github.com/71031123/z63-qemu/releases/tag/BL-20261205-S31-FULL)
[![License: GPL v2](https://img.shields.io/badge/License-GPLv2-green.svg)](./COPYING)

**尼康 Z6III 全硬件 QEMU 仿真器（S31 冻结基线）** — Clean, directly compilable QEMU source tree for the Nikon Z6III hardware emulator, built on top of upstream QEMU and the `WonderLantern/z63-qemu` (`a4c8f87`) baseline.

> **Disclaimer / 免责声明**: This repository contains **source code only** (GPLv2). No proprietary Nikon firmware binaries, flash dumps, or copyrighted camera assets are included. / 本仓库**仅包含开源代码**（遵循 GPLv2），不含任何尼康原厂固件镜像、转储或版权资产。

---

## Key Capabilities / 核心能力 (`BL-20261205-S31-FULL`)

- **Imaging & Capture / 成像与连拍**
  - Dual-card 14-bit lossless `.NEF` burst capture (CFexpress NVMe + SDHCI ADMA2) / 双卡 14-bit 无损 `.NEF` 连拍
  - 4K `3840x2160` 10-bit H.265 `.MOV` recording with synchronized LPCM audio + in-camera playback / 4K 10-bit 有声 `.MOV` 录影与机内回放
  - EVF ↔ LCD live display switching, dynamic Z-mount lens, AF, VR, IBIS, mechanical shutter & hotshoe models / EVF↔LCD 切屏与动态镜头/对焦/防抖/快门/热靴建模
- **AI Subject & Eye Tracking / 全物种 AI 与追眼**
  - Multi-species subject & eye-tracking pipeline with real-time viewfinder bounding-box rendering and live sensor feed injection / 5 物种 + Auto 二阶段追眼与原厂取景器画框
- **Linux Coprocessor (`li2010`) Networking / 实机联网**
  - Hardware IPCU + virtual wired LAN (DHCP) running stock `LaNetCameraCtrl` (PTP/IP `:15740`) and stock `LaLiveView` (RTSP `:554`) / 原厂有线网卡、PTP/IP 与 RTSP 实时流
- **Performance & Tooling / 性能与工具**
  - `VMState` hot-snapshot support (`savevm` / `loadvm` `<0.25s` resume to LiveView) / 内存热快照（`<0.25s` 瞬进取景）
  - Multithreaded Wave5 host H.265 encoding (`2.9x–3.6x` speedup) + M4 idle `WFI` CPU reduction / Wave5 多线程编码加速与 M4 降核

---

## Build Instructions / 编译方法 (Ubuntu 24.04 / Linux x86_64)

```bash
./configure \
  --target-list=aarch64-softmmu \
  --enable-tcg \
  --extra-cflags="-O3 -march=native -g1"

ninja -C build qemu-system-aarch64
```

Optional TCG diagnostic plugins (`z63-tools/plugins/`):

```bash
bash z63-tools/plugins/build.sh
```

---

## Branch Layout / 分支说明

- **`nikon-z63-s31`** *(default)*: Full compilable QEMU source tree (`base a4c8f87` + `BL-20261205-S31-FULL` delta).
- **`main`**: Upstream `WonderLantern/z63-qemu` patch-series reference branch.
---

## Acknowledgements / 致谢

- **[WonderLantern/z63-qemu](https://github.com/WonderLantern/z63-qemu)** — Pioneering Nikon Z6III QEMU hardware emulation and patch series (`a4c8f87`), upon which this S31 baseline is directly built. / 感谢原作者开创性的尼康 Z6III QEMU 补丁序列与基础硬件建模，本仓库 S31 基线直接在其基础上扩展。
- **[QEMU](https://gitlab.com/qemu-project/qemu)** — Upstream open-source full-system emulator (GPLv2). / 感谢上游 QEMU 开源项目提供全系统仿真底座。
- **Nikon EXPEED 7 Research Community** — Community reverse-engineering and open-source camera emulation efforts (including Z8/ZR emulation and NLoader ecosystems). / 感谢尼康 EXPEED 7 开源逆向与仿真研究社区的宝贵参考。
