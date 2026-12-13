# Nikon Z6III QEMU 模拟器（S45 冻结基线）

这是一个面向 **Nikon Z6III（EXPEED 7）** 的 QEMU 机型模型，用于在普通 PC 上模拟相机的 RTOS 运行环境，验证固件、刷写链路和部分外设行为。

本仓库是 `BL-20261211-S45` 基线的一次**源码快照**，私有保存，供复现和备份使用。

## 它是什么

- 虚拟机型：`-machine nikon-z63`
- 目标 CPU：ARM Cortex-A53，`-smp 4`
- 运行方式：纯 TCG 软件模拟，**不需要 KVM、不需要显卡直通**
- 典型用途：加载 Z6III 的 EG 明文固件，观察 RTOS 启动、串口日志和外设模型行为

## 仓库内容

| 路径 | 说明 |
|---|---|
| `hw/arm/nikon-z63*.c/.h` | Z6III 机型与主要外设模型 |
| `hw/arm/nikon-z9-*.h` | 图像 / 视频 / JPEG 相关模型 |
| `z63-tools/` | 辅助工具（卡镜像、NEF、日志插件源码等） |
| `run-z63.sh` | 最小启动脚本 |
| `configure` / `meson.build` | QEMU 构建系统 |

**不包含**：

- `build/`：编译产物（`qemu-system-aarch64` 约 141 MB），需自行编译
- 固件镜像：需自备 EG 明文固件
- 外部参考目录和调试用 `.so` 插件

## 环境要求

- Linux x86_64（推荐 Ubuntu 24.04；WSL2 也可）
- 源码 + 构建约需 2 GB 磁盘
- EG 明文固件：通常为 `eg2010_0200i1.bi`

### 运行依赖

```bash
sudo apt install -y \
  libglib2.0-0 libpixman-1-0 libfdt1 zlib1g \
  libjpeg-turbo8 libx264-164 libx265-199 \
  libavcodec60 libavutil58 \
  libusb-1.0-0 libnuma1
```

### 构建依赖

```bash
sudo apt install -y \
  build-essential ninja-build meson python3 python3-venv pkg-config \
  libglib2.0-dev libpixman-1-dev libfdt-dev zlib1g-dev \
  libjpeg-dev libx264-dev libx265-dev \
  libavcodec-dev libavutil-dev \
  libusb-1.0-0-dev libnuma-dev
```

> 不同发行版包名不同；缺库时按 `./configure` 的提示补装。

## 构建

```bash
git clone https://github.com/71031123/z63-qemu-s45.git
cd z63-qemu-s45

./configure --target-list=aarch64-softmmu
make -j"$(nproc)"
```

产物：

```
build/qemu-system-aarch64
```

## 运行

```bash
EG=/path/to/eg2010_0200i1.bi ./run-z63.sh
```

脚本默认：

- `QEMU=./build/qemu-system-aarch64`
- `-machine nikon-z63 -cpu cortex-a53 -smp 4`
- `-bios "$EG"`
- `-serial stdio -monitor none -display none`

所以默认是**无图形界面、串口输出到终端**。

### 常用参数

```bash
./run-z63.sh -d    # 打开 guest_errors / unmapped 日志，写入 /tmp/z63-qemu.log
./run-z63.sh -g    # 启动时暂停，等待 GDB 连接 :1234
```

其余参数会原样追加到 QEMU 命令行。

### 环境变量

| 变量 | 默认值 | 说明 |
|---|---|---|
| `EG` | 脚本内的作者旧路径 | EG 明文固件路径，**使用前必须设置** |
| `QEMU` | `./build/qemu-system-aarch64` | 模拟器二进制路径 |

## 已知限制

- **纯 TCG**：比真机慢，适合功能验证，不适合性能评估。
- **固件不在仓库**：需自备 EG 镜像；仓库不包含任何相机固件。
- **编译产物不在仓库**：首次使用必须编译，或从已有环境拷贝同版本二进制。
- **Windows 克隆注意**：仓库含 14 个符号链接，Windows 默认会变成普通文本文件；请在 Linux/WSL 中克隆和构建。
- **未建模硬件**：部分 AE/PDAF DSP 等模块按安全关闭处理，不代表真机完整行为。

## 基线信息

- 基线：`BL-20261211-S45`
- 源码 HEAD：`a4c8f87f740a670acd41562aeab61029f470648b`
- 内容：HEAD + 64 个工作树修改 + 29 个新增文件（含 20 个未跟踪头文件/测试）

## 许可

基于 QEMU，遵循 QEMU 上游许可（GPL-2.0），见 `COPYING` 与 `COPYING.LIB`。