# 计划：从 MCU 固件（ex2010）恢复镜头协议与肩屏逻辑

2026-10-18 起草。对象是固件包里的机身 MCU 镜像 `ex2010_0200a0.bi`
（"Z6_3 Firmware Ex"，版本 02.00.a0）。目标两块：

1. **镜头**：镜头接入/握手协议——触点检测、上电顺序、接口模式、MCU 与
   EXPEED 之间的镜头消息（provider 13），以及真正和镜头交换数据的那一层
   （它在哪颗芯片上，第一步就要定）。
2. **肩屏**：EXPEED 送来的状态怎么变成像素（渲染）、MCU 自己决定的显示
   行为、和用户操作的交互（照明、关机画面、模式等）。

产出是文档 + 机器可读的表 + IDA 里的命名/注释 + 一个离线复现的肩屏渲染器，
每个结论都标固件地址；推断出来、没法在机身上量的东西一律标"推断/声明"。

---

## 0. 已有基础（不重做）

**镜像与芯片。** STM32F469（Cortex-M4，2 MiB flash，320 KiB SRAM + 64 KiB
CCM）；0x08000000 是 64 KiB 引导程序，应用从 0x08020000 开始，向量表明文。
RTOS 是 µT-Kernel（字符串 `tkdev semaphore eventflag mailbox mutex
memorypool cyclichandler alarmhandler subsystem` 在 0x8054020）。

**IDA 库。** 新分析过的库在 `~/LiBr/nikon/idb/mcu-ev/`（idasql 8088，属于
events 那个会话；3419 个函数，除向量和 nullsub 外没有命名）。旧的
`~/LiBr/nikon/idb/z63_mcu_ex2010.elf`（原 8087）只有 21 个函数，作废。

**QEMU 里已经跑的。** `nikon-z63-stm32.h` 跑原版 MCU 镜像；
`nikon-z63-mcu.h` 是 EXPEED↔MCU 的 256 字节帧（family/route/长度/分片/
校验）；SPI1/SPI4 = EXPEED 链路，SPI2 = 肩屏，SPI3 = SbCtl。
肩屏的**传输和面板已完成**（92df981，`nikon-z63-toplcd.h`）：Sharp 存储型
LCD 128×128，SPI2 + DMA1 stream 4，M0 写行 / M2 全清，行地址表 0x8058A10，
SCS/DISP/PD11/PD1 引脚；显示任务 sub_8032870 → 渲染 sub_8030E0C（2048 字节帧）
→ 按行比对发送 sub_8032554。`-machine toplcd-live=` 能拿到面板画面。

**Z8 的参考（`../n-research/z8-qemu`）。** 同一代 EX 代码，地址很接近：
- 肩屏 = provider 8：subtype 1 是 20 字节配置，subtype 4 是 192 字节显示状态；
  Z8 的 EX 接收 0x0802f92c、worker 0x0802f8b0、渲染器 0x0803096c、字段渲染
  0x08032088、字形查找 0x08032310、字形 blit 0x080309dc、getter 表 0x2000ea48
  （`runtime/ex-boot-evidence/provider8-findings.md`，`crates/shoulder/`，
  Z8 面板 168×144）。Z8 那边是"在 QEMU 里调用原版渲染函数"，没有恢复语义。
- 镜头 = provider 13：EX 派发 0x08036304、worker 0x08036eb4、6×10 模式表
  0x08055e90、GPIO 0x08035e0c、冷启动 0x080367b0；事件 0x02060001/2；
  回复 raw81/raw82（`original-ex-provider13-input-findings.md` 及 .asm/.tsv）。
- Z8 的 EX 二进制本身不在这台机器上（只有 inventory.json 和摘出来的 .asm），
  所以只能按指令片段/表结构对照，地址都要在 Z6III 上重新核实。

**EXPEED 侧线索。** `eSyscController_Lens / _MlLens / _FLens`，命令
`MlLensConnect → LensConnectCheckComplete → MlLensConnectStartupComplete →
MlLensConnectComplete`、Disconnect/Shutdown 及 F 镜头（FTZ）对应命令，
`eDSID_Error_LensFContactEvDownError`，`LensControl`；状态库里镜头项
0x2C00 对焦距离、0x2C01 焦距×10、0x2C04 已接镜头、0x2C19 镜头名、0x2C1A
转接环名、0x2C29/0x2C2A 焦段（状态库研究的 settings-map.json）。

### 本次侦察得到的模块地图

对象名字符串紧挨各模块的初始化函数，按它切出的范围（边界是近似值）：

| 模块 | 范围 | 函数 | 代码 | 说明 |
|---|---|---|---|---|
| 引导程序 | 0x08000000–0x0801ffff | 125 | — | 0x0800408c 那个 114 KB "函数"是误分析 |
| 内核胶水/向量 | 0x08020000– | 75 | 3.9 KB | |
| CDSC | 0x08021000– | 61 | 2.3 KB | |
| 10Pin | 0x08021a80– | 54 | 5.7 KB | 十针端子 |
| Bat* | 0x08023000– | 655 | 47 KB | 电池 |
| **DspTop** | 0x0802fa00–0x08032810 | 275 | 11 KB | **肩屏** |
| **DspDa** | 0x08032810–0x08032b30 | 20 | 0.7 KB | **肩屏显示任务**（含 sub_8032870） |
| Gps | 0x08032b30– | 39 | 2 KB | |
| ExI2c / IoExp | 0x08033400–0x08034e00 | 82 | 6.2 KB | 外部 I2C、IO 扩展（按键） |
| **LnMng** | 0x08034e00–0x08036770 | 133 | 5.5 KB | **镜头管理** |
| **LnPrt** | 0x08036770–0x08036bc4 | 35 | 0.9 KB | **镜头（两个 alarm：LnPrtAlC/AlR）** |
| **McuCm** | 0x08036bc4–0x08038c14 | 161 | 7.5 KB | **EXPEED 链路（provider 表）** |
| McuMg | 0x08038c14– | 138 | 4.3 KB | |
| MechHot / McMng | 0x08039f44–0x0803bc04 | 138 | 6.5 KB | 机械（快门） |
| PowSv / PowMg | 0x0803bc04–0x0803f868 | 283 | 14 KB | 电源 |
| RtcMg | 0x0803f868– | 66 | 2.8 KB | 时钟 |
| SbCtl / SbMng | 0x080404c0–0x08042f38 | 144 | 9.8 KB | |
| Swich / SwMng | 0x08042f38–0x08044f20 | 90 | 7.2 KB | 开关/拨盘 |
| WatchDog / Rem* | 0x08044f20–0x08046800 | 101 | 5.7 KB | |
| 驱动/HAL/内核 | 0x08046800–0x08054000 | 643 | 52 KB | STM32 HAL + µT-Kernel |
| 数据 | 0x08054000–0x0807ffff | — | ~176 KB | 字库、图标、表 |

**镜头侧第一眼。** LnMng 任务处理函数 sub_8035B80 由 19 个事件位驱动；
sub_8035620 按逻辑引脚 id 16/9/92/96/63/100 取 GPIO、按资源 id 13 取一个
定时器（周期 499）；LnMng/LnPrt 没有调用 SPI/UART 的 HAL。所以 MCU 这边
像是"触点电源/检测/模式切换 + 计时"，**和镜头交换数据的那一层多半在
EXPEED 的 SIO 上**（Z8 的 "Lens Platform transport" 就在 SIO）——这是 L0
要确认的事，不是结论。

框架函数（待命名）：sub_8021500 = 注册模块（对象、处理函数、事件掩码、参数），
sub_80489BA = 写对象名，sub_8020A06 = 建 alarm，sub_8021552 = 发事件，
sub_8046ED4 / sub_8021198 / sub_8046F14 = 逻辑引脚/资源 id → 句柄。

---

## 1. 准备（P0）

1. **自己的 IDA 库。** 把 `mcu-ev` 复制到 `~/LiBr/nikon/idb/mcu-re/`，起
   idasql 在 8089。不往 events 会话的 8088 写。
2. **种子命名。** 把 qemu-z63 注释里引用过的所有 MCU 地址（stm32.h、
   toplcd.h、mcukeys.h、mcu.h、nikon-z63.c）收成 `names.json` 先打进去。
3. **认库函数。** STM32 HAL（HAL_GPIO_Init、HAL_SPI_*、HAL_TIM_*、HAL_DMA_*，
   按外设基址和结构体偏移认；已知 HAL_SPI_Transmit_DMA = sub_804D580，
   sub_80522C8 = TIM_Base_SetConfig 一类）、µT-Kernel 服务调用（tk_cre_tsk /
   tk_set_flg / tk_wai_flg / tk_cre_cyc / tk_cre_alm …，按 SVC 号认）、libc。
4. **两张底表。**
   - 逻辑引脚表：id → 端口/位/方向/EXTI（解 sub_8046ED4 系列的 ROM/RAM 表），
     输出 `pins.tsv`。镜头和肩屏的引脚都从这里来。
   - 资源表：id → 定时器/SPI/DMA 句柄。
5. **MCU 侧的链路（McuCm）。** provider 表（Z8 在 0x2000d3a4，每行
   {发送回调, 接收回调}）、分片收集、序列化/发送包装；列出全部 provider
   及其收发函数，输出 `providers.tsv`。这是镜头（13）和肩屏（8）的共同入口。
6. **动态验证手段。** QEMU 跑原版 MCU（M4 是 gdb 的第 2 个 inferior）；
   z63watch 盯 MCU RAM；链路帧日志；再做一个"在运行中的 M4 上调用原函数"
   的小工具（参照 z8-qemu `crates/shoulder/src/renderer.rs` 的 Thumb call，
   用现有 rspbrk.py 的 RSP 代码改），用来喂构造的输入、读输出。

**关口：** 全部 provider、全部逻辑引脚有表；HAL/内核函数有名字。

---

## 2. 肩屏（T1–T6）——先做，自成一体、反馈快

| 步 | 内容 | 产出 / 关口 |
|---|---|---|
| T1 输入契约 | MCU 侧 provider 8 接收函数和 worker：subtype 1（20 字节配置）、subtype 4（192 字节状态）及其余 subtype；MCU 回给 EXPEED 的 provider 8 事件。EXPEED 侧 provider 8 编码器（Z8 的 getter 0x4101a41c 在 Z6III 上的对应）。 | 两种报文的逐字节布局 |
| T2 状态语义 | 192 字节里每个字节：被哪个字段 getter 读、取值范围、含义（快门、光圈、ISO、曝光补偿、剩余张数、电池、卡、白平衡、测光、对焦、释放模式、闪光……）。从 EXPEED 生产端反查每个字节来自状态库哪一项（0xGGII）。 | `toplcd-state.tsv`：偏移 → 状态项 → 含义 → 渲染字段 |
| T3 渲染器 | sub_8030E0C 的结构：布局表（字段 → x/y/宽/字体/对齐）、字形查找与 blit、数字/字母/段码字库、图标位图（数据区 0x08054000 起）。把全部字形/图标导出成图集。 | 字形图集 PNG + 布局表 |
| T4 显示逻辑 | 20 字节配置的每一位（显示模式、反色/信息关等）；MCU 自己画的画面：关机画面（存储型 LCD 断电保持）、低电量、无卡、待机、时钟；刷新调度（差分、每包 16 行、队列满就不画——已在 toplcd.h 记过一次）。 | 状态机图 |
| T5 交互 | 用户操作对肩屏的影响：电源开关的照明档 → SwMng → 背光 LED（哪个引脚/定时器 PWM、几秒熄灭）；相机关机时 MCU 是否本地响应按键刷新肩屏；MCU 回报给 EXPEED 的事件。 | 交互表：输入 → 模块 → 引脚/报文 → 画面变化 |
| T6 复现与核对 | 用恢复出的表写离线渲染器 `z63-tools/toplcd_render.py`（192 字节 + 配置 → 128×128）。与 (a) QEMU `toplcd-live` 同状态的画面、(b) Thumb call 原版 sub_8030E0C 对随机/边界状态的输出，**逐像素一致**。 | 渲染器 + 测试 |

T6 的逐像素一致是肩屏这块"恢复完"的判据。

---

## 3. 镜头（L0–L6）

| 步 | 内容 | 产出 / 关口 |
|---|---|---|
| **L0 触点归属** | 先定每根镜头触点接到哪颗芯片。MCU：LnMng/LnPrt 用到的所有逻辑引脚、EXTI（0x80356f0 / 0x80357a0 两个 EXTI 处理）、定时器 13 的用途（周期 499 是计时还是给镜头的时钟/PWM）。EXPEED：LensService / Lens platform 用的 SIO 通道和 GPIO。 | 触点表：检测、镜头电源（VBAT/VDD）使能、电平转换/切换、时钟/数据/握手线、FTZ。**决策点**：数据层在 EXPEED 的话，L4 转到 eg 上做 |
| L1 LnMng 状态机 | sub_8035B80 的 19 个事件位各由谁发（EXTI、provider 13 接收、定时器、电源模块）；0x20013DE0 一带状态字节、0x2000E7F8..FA 配置字节；接入 → 去抖 → 上电顺序 → 接口模式 → 就绪 → 上报；拔出/关机；Z 镜头与 F 镜头（FTZ）两条路径；出错路径。 | 状态机图 + 时序（含每段延时） |
| L2 LnPrt | sub_8036930 与两个 alarm（C/R：超时？重试？）；"Prt" 到底指什么（保护/端口），按代码定。 | 小节 |
| L3 provider 13 | MCU↔EXPEED 的镜头报文全集：kind 1..4 请求与 0x81..0x84 回复、异步事件 0x0206000x；6×10 模式表在 Z6III 上的对应，每个模式驱动哪些引脚。EXPEED 侧 family 13 编解码表，以及 `eSyscController_Lens` 的命令流（Connect → CheckComplete → StartupComplete → Complete，Disconnect/Shutdown，F 镜头分支）。 | `lens-provider13.tsv` + 双边时序图 |
| L4 镜头数据层 | 和镜头本身的握手：帧格式、时钟/握手线用法、初始识别（镜头 ID、名称 0x2C19、转接环 0x2C1A）、周期状态（焦距 0x2C01、对焦距离 0x2C00）、对焦驱动、光圈、VR、超时与重试。在 L0 定下的那颗芯片上做。 | `lens.md` 协议章节；命令码表 |
| L5 对到状态库 | 固件里的镜头记录 → 状态库 0x2Cxx 项，和 settings-map.json 交叉核对。 | 映射表 |
| L6 验证 | QEMU 里拨镜头检测输入，看 LnMng 状态迁移和 provider 13 报文是否与 L1/L3 的推演一致。没有镜头端模型，所以动态只能走到"检测到触点 → 上电 → 等镜头应答"；之后的部分是纯静态结论，标"未经机身验证"。 | 运行记录 |

---

## 4. 顺序与关口

1. P0 准备（库、种子命名、HAL/内核、引脚表、provider 表）。
2. 肩屏 T1 → T2 → T3 → T6（先拿到逐像素一致），再 T4、T5。
3. 镜头 L0（定数据层归属）→ L1 → L2 → L3 → L4 → L5 → L6。
4. 每步结束：文档更新、`names.json` 打回 IDA、`git status` 里只出现本计划的文件。

规模参考：MCU 侧肩屏约 300 个函数 + 数据区，镜头约 170 个，链路 160 个，都不大；
**最大的不确定是 L4**——如果数据层在 EXPEED 上，工作量取决于 eg 里
LensService/SIO 那部分有多大，L0 之后再估。

## 5. 默认做法（要改请说）

- **EXPEED 侧只做到协议需要的程度**：镜头的命令流和数据层、肩屏状态字节的来源；
  不做镜头 AF/VR 算法本身。
- **只做逆向 + 文档 + 离线复现**，不新增 QEMU 设备模型（镜头端模型、背光
  模型等）。L6 需要的镜头检测输入如果板子上没有，只加一个最小的输入开关。
- 文档放 `docs/mcu-ex/`（`README.md` 地图、`link.md`、`toplcd.md`、`lens.md`），
  表和脚本放 `z63-tools/mcu-ex/`；不提交，除非你说提交。

## 6. 风险

- 没有机身和逻辑分析仪：触点的物理含义、时序的真实值只能从代码推，
  一律标"推断"。L4 若在 EXPEED 上，没有镜头端也无法动态验证报文。
- Z8 的地址是 Z8 的；Z8 EX 二进制不在本机，只能按摘出的指令片段/表结构对照。
- 8088 的库归 events 会话，不在上面写东西（P0 第 1 步就是为此）。
