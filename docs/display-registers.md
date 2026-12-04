# The display band, 0x15400000 – 0x15700000

Source: `analysis/Z6III_0200/extracted/components/eg2010_0200i1.bi`,
sha256 `736ceaacdd63dc233e51d68beb85378242788e2467773e762b038b2f41c47fda`.
All firmware addresses below are VAs in that image's text segment
(0x40168000 – 0x4184640C); file offset = VA − 0x40160000.

Every statement here is followed by the address that establishes it. Where
something is an inference, it says so. Where it was not determined, it says
that instead of guessing.

---

## 0. How the band was enumerated, and why the brief's census is misleading

The band's addresses were collected by decoding every `MOVZ`/`MOVK` chain in
the text segment whose high half lands in 0x1540–0x157F, resolving each pair
to a full constant. That yields **462 materialisation sites building 211
distinct constants in 325 functions**. The function count matches the brief
exactly; the site count is one third of the brief's 1341 because the brief
appears to count the `MOVZ` + `MOVK` + `LDR`/`STR` triple per site.

Four of the 211 constants are not addresses at all and must be discarded:
`0x1555554A` (0x40302b78), `0x15555555` (0x408c290c), `0x15555556`
(0x40812e8c) and `0x15752618` (0x4076222c) are division-by-constant
reciprocal multipliers, not MMIO.

**The brief's central assumption is wrong in a way that matters.** It says
the Z 8's display-controller base 0x15480000 is "nearly unreferenced" here
(21 sites) and its LUT base 0x15c80000 is unreferenced (0 sites), so the
Z 8 model should be treated as a semantic hint only. In fact *both bases are
live in this image*: they are not reached as immediates but through pointers
in `.data`, which no constant search can see. The initialised table at
`0xA02808438` (file offset 0x5099438) holds three instance descriptors of
0x38 bytes:

| object | +0x00 id | +0x08 window 0 | +0x10 window 1 | +0x18 window 2 | +0x30 index |
|---|---|---|---|---|---|
| 0xA02808438 | 0x1C7 (455) | **0x15480000** | 0x15490800 | **0x15C80000** | 1 |
| 0xA02808470 | 0x1C8 (456) | **0x15484000** | 0x15490900 | **0x15C84000** | 2 |
| 0xA028084A8 | 0x1C9 (457) | 0 | 0 | 0 | — |

So there are two populated display units at 0x15480000 and 0x15484000 (0x4000
apart, four 0x1000 sub-blocks each), a third descriptor with no windows of its
own, and a second window per unit at 0x15C80000/0x15C84000 — i.e. exactly the
Z 8's "display controller" and "LUT" bases. The Z 8 board's bases transfer;
only its *offsets* remain unverified here.

The pointers are consumed at 0x402b0600 (`0xA02808438`) and
0x402b0614 / 0x402b0628 (`0xA02808470`), and the window fields are
dereferenced throughout 0x402b0300 – 0x402b0d60 and 0x402b64bc.

**A second correction.** Three of the brief's "others" — 0x155C0000,
0x15600000, 0x15680000 — are not display blocks. They are the three banks of
the main DMA engine the board **already models** (`z63_dma_bases` in
`hw/arm/nikon-z63.c`, header comment line 22). Their base table is at rodata
0x4184B610 and their driver is 0x40c18798 – 0x40c18fac with six instance
objects at `.data` 0xA0280CD60 + n*0x30. This model does not touch them.

### What names the blocks

Rodata 0x41847000 holds the SoC's interrupt-source name table, 0x20 bytes per
entry, which is what identifies the silicon. Entries 67–88:

```
41847860 DISP_0        418478E0 HDMI_MASTER   41847980 IDMAC0_0 .. 41847A20 IDMAC2_1
41847880 DISP_1        41847900 HDMI_CEC      41847A40 RDMA_0 .. 41847A80 RDMA_2
418478A0 DISP_1B       41847920 MIPI_DSI_TX   41847AA0 YUV_COMP
418478C0 DISP_DWCH     41847940 RSZ           41847AC0 YUV_DECOMP
                       41847960 MPO           41847AE0 CODEC_DECOMP
```

The rest of the table (`PERI_XDMAC_n`, `IPCU_n`, `NOC_MAIN`, `NOC_DDR`,
`SDRAMC_n`, `EXS_UHS2_1_F_SDH30/40`, `EXS_NETSEC_A/B`, `W521C`) is Socionext
Milbeaut naming, so EXPEED 7 is a Milbeaut-family part and the display blocks
are the usual Milbeaut set: two or three DISP units, a DesignWare HDMI
("DWCH"), and a MIPI DSI transmitter. Three instance ids 455/456/457 against
three names DISP_0 / DISP_1 / DISP_1B is consistent with the third descriptor
having no windows of its own (DISP_1B being the second half of DISP_1), but
that pairing is an inference, not something the image states.

No display block has a register-name table and no function in the band
references a string, so no register names below come from the image. The
only name table in this area (0x41852604, `[+] RDMA REG Dump`) belongs to the
Chips&Media WAVE video codec, not to the display.

---

## 1. What the band contains

Six groups, by driver:

| # | span | driver VAs | what it is | state here |
|---|---|---|---|---|
| 1 | 0x1548C000 – 0x15492FFF | 0x402b0300–0x402b6600, 0x402b4688–0x402b6200 | DSI/display control complex, seven 4 KiB pages | **reversed** |
| 2 | 0x15480000 – 0x15487FFF (+ 0x15C80000 – 0x15C87FFF) | same driver, via `.data` pointers | the two DISP units' own register windows | **reversed structurally** (offsets partly) |
| 3 | 0x15496000 – 0x15498FFF | 0x402b6d14–0x402bb100 | large packet-oriented transmitter, 399 registers | **mapped, not reversed** |
| 4 | 0x15440000 – 0x1544033F | 0x40c25340–0x40c25c90 | 48 registers, write-mostly | **not reversed** |
| 5 | 0x154C0000 | 0x40c2f7d0–0x40c3006c | unknown | **not reversed** |
| 6 | 0x15648000/0x15649000(+0x800), 0x15660000/0x15661000(+0x800) | 0x40c71b80–0x40c7500c, base table 0x4185B620 | two instances × two halves | **not reversed** |

Plus the already-modelled main DMA at 0x155C0000 / 0x15600000 / 0x15680000
(see §0).

**Access width is uniformly 32 bits.** Every MMIO access in all 325 functions
is `LDR Wn` / `STR Wn`; verified by disassembling the widest reader
(0x402b4ec0 — 0x402b4ed4 onwards is `LDR W9` throughout, with the narrowing
`STRB`/`STRH` applied to the *destination struct*, not the register). The
byte-offset addresses the decompiler shows (`MEMORY[0x1548E00A]`,
`MEMORY[0x1548E202]`, `MEMORY[0x1549701F]`, `MEMORY[0x15497402]`, …) are
Hex-Rays rendering sub-fields of a single 32-bit load and are **not**
registers; 0x402b5108/0x402b511c is the clearest example. They are excluded
from every table below.

### The sub-block index map

0x402b64bc is a dispatcher that reads one register from one of 18 sub-blocks:
`idx` (0..0x11) selects a base through the byte jump table at rodata
0x4184B354 (`00 02 04 06 3f 08 0d 12 17 1c 21 26 2b 30 35 37 3a 3d`), then
`LDR W0, [X8, W2, UXTW]` at 0x402b65f4 reads `base + offset`. The resulting
map is the band's own statement of its layout:

```
idx  0..3   window0 + n*0x1000      (0x15480000 / 0x15484000 + n*0x1000)
idx  4      0x1548C000
idx  5      0x1548D000
idx  6      0x1548E000
idx  7      0x1548F000
idx  8      0x15491000
idx  9      0x15492000
idx 10..13  0x15490000 + n*0x100
idx 14..17  window2 + n*0x1000      (0x15C80000 / 0x15C84000 + n*0x1000)
```

Two consequences for a model. First, `idx 4..13` are *shared* between the two
instances, while `idx 0..3` and `idx 14..17` are per-instance — so the DSI
host at 0x1548D000 is a single instance serving both DISP units. Second, this
path reads an **arbitrary** offset in any sub-block (as does 0x402b4f38,
`return *(unsigned int *)(a1 + 0x1548D000)`), so no offset whitelist can be
complete for reads. An offset not in the tables below is still a real
register; it has simply never been named by an immediate.

---

## 2. Block 1a — MIPI DSI host at 0x1548D000

**Identification: a Synopsys DesignWare MIPI DSI Host, v1.3x register map.**
This is not a guess from the block's neighbourhood; it is eleven consecutive
exact field-width matches plus four independent behavioural matches.

The field widths written at 0x402b48fc:

| offset | width written | DWC register |
|---|---|---|
| 0x03C | [13:0] | VID_PKT_SIZE |
| 0x040 | [12:0] | VID_NUM_CHUNKS |
| 0x044 | [12:0] | VID_NULL_SIZE |
| 0x048 | [11:0] | VID_HSA_TIME |
| 0x04C | [11:0] | VID_HBP_TIME |
| 0x050 | [14:0] | VID_HLINE_TIME |
| 0x054 | [9:0] | VID_VSA_LINES |
| 0x058 | [9:0] | VID_VBP_LINES |
| 0x05C | [9:0] | VID_VFP_LINES |
| 0x060 | [13:0] | VID_VACTIVE_LINES |
| 0x098/0x09C | [9:0] + [25:16] | PHY_TMR_LPCLK_CFG / PHY_TMR_CFG |

and the behavioural matches: PHY_STATUS's exact bit assignment (§2.2),
PHY_ULPS_CTRL's 4-bit request/exit encoding (§2.2), PHY_IF_CFG's 2-bit
lane-count selector indexing those bits, and the `*_ACT` shadow readback
block at live+0x100 (§2.3). The name `MIPI_DSI_TX` in the interrupt table
(rodata 0x41847920) agrees.

I use the DWC names below as a reading aid. **The bit positions and widths
are measured; the names are the identification's conclusion.**

### 2.1 Register map

W/R is what the *firmware* does. A register marked `W` is also read by the
CPU when the firmware uses `|=` or `&= ~`, since that is a load-modify-store;
those are flagged "RMW".

| off | dir | measured behaviour | firmware address |
|---|---|---|---|
| 0x000 | R | read whole word, split into byte [23:16] and halfword [15:0] into a status struct; **never compared against anything** | 0x402b4ec0 (0x402b4ed4) |
| 0x004 | RMW | bit 0 cleared before PHY reconfiguration, restored after (`v2 = old \| 1`) — PWR_UP/shutdownz | 0x402b475c |
| 0x008 | RW | [7:0] and [15:8] from a config struct (mask 0xFFFF0000 preserved) | 0x402b475c |
| 0x00C | RW | [1:0] | 0x402b482c |
| 0x010 | RW | [3:0] and bit 8 (mask 0xFFFFFEF0) | 0x402b482c |
| 0x014 | RW | bits [4:0], one per struct byte | 0x402b482c |
| 0x018 | RW | [7:0] and [23:16] (mask 0xFF00FF00) | 0x402b482c |
| 0x02C | RW | bit 0 | 0x402b4a78 |
| 0x034 | RW | bit 0 | 0x402b4a78, 0x402b4ab8 |
| 0x038 | RW | writable bits [1:0], 8, 9, 10, 11, 12, 13, 15, 16, 20, 24 (mask 0xFEEE40FC) | 0x402b48fc |
| 0x03C | RW | [13:0] | 0x402b48fc |
| 0x040 | RW | [12:0] | 0x402b48fc |
| 0x044 | RW | [12:0] | 0x402b48fc |
| 0x048 | RW | [11:0] | 0x402b48fc |
| 0x04C | RW | [11:0] | 0x402b48fc |
| 0x050 | RW | [14:0] | 0x402b48fc |
| 0x054 | RW | [9:0] | 0x402b48fc |
| 0x058 | RW | [9:0] | 0x402b48fc |
| 0x05C | RW | [9:0] | 0x402b48fc |
| 0x060 | RW | [13:0] | 0x402b48fc |
| 0x068 | RW | writable bits 8, 9, 10, 14, 16, 17, 19 (mask 0xFFF4B8FF) | 0x402b4ab8 |
| 0x06C | RW | [5:0], [7:6], [15:8], [23:16] — packet type / virtual channel / word count | 0x402b4ab8 |
| 0x070 | W | one 32-bit word assembled from four payload bytes; **never read** | 0x402b4b54 |
| 0x074 | R | read once into a status struct byte; **never compared** | 0x402b4ec0 (0x402b4edc) |
| 0x090 | RW | writable bits [5:0] and 16 (mask 0xFFFEFFC0) | 0x402b482c |
| 0x094 | RMW | `\|= 1` to enable, `&= ~1` to disable; both gated on PHY_STATUS (§2.2) | 0x402b4c8c, 0x402b4cf8 |
| 0x098 | RW | [9:0] and [25:16] (mask 0xFC00FC00) | 0x402b4b90 |
| 0x09C | RW | [9:0] and [25:16] (mask 0xFC00FC00) | 0x402b4b90 |
| 0x0A0 | RMW | `&= ~1` before PHY config, `\|= 1` after. Bits 1–3 are never written by this image | 0x402b475c, 0x402b47e4, 0x402b4808 |
| 0x0A4 | RW/R | [1:0] written; read back five times as the lane-count index into the PHY_STATUS mask tables | 0x402b475c + 0x402b4c8c/4cf8/4d64/4e0c |
| 0x0A8 | RW | written **only** 0, 5 and 15; read back and required to be 0 (together with 0x0AC) before an ULPS entry | 0x402b4d64 (0x402b4d74), 0x402b4e0c |
| 0x0AC | RW | [3:0] written; also read as part of the ULPS-entry gate | 0x402b4b90, 0x402b4d7c |
| 0x0B0 | R | read-only status; four call sites, two of them spin loops — see §2.2 | 0x402b4c8c, 0x402b4cf8, 0x402b4d64, 0x402b4e0c |
| 0x0C0 | R | read in an interrupt path and handed to a callback as message 0x41030007 | 0x402b063c |
| 0x0C8 | W | written once from a config struct word (an interrupt mask); never read | 0x402b475c |
| 0x100 | RW | bits 0, 8, 16 writable; bit 8 is a request that must self-clear — see §2.3 | 0x402b48fc |
| 0x140 | R | read-only shadow readback | 0x402b4ec0 (0x402b4ee4) |
| 0x144 | R | " | 0x402b4ec0 |
| 0x148 | R | " | 0x402b4ec0 |
| 0x14C | R | " | 0x402b4ec0 |
| 0x150 | R | " | 0x402b4ec0 |
| 0x154 | R | " | 0x402b4ec0 |
| 0x158 | R | " | 0x402b4ec0 |
| 0x15C | R | " | 0x402b4ec0 |
| 0x160 | R | " | 0x402b4ec0 |
| 0x190 | R | read-only shadow readback, full 32 bits | 0x402b4ec0 (0x402b4f2c) |
| 0x400 | RW | four fields: [5:0], [13:8], [23:16], [29:24] (mask 0xC000C0C0) | 0x402b4b90 |
| 0x404 | RW | four 6-bit fields: [5:0], [13:8], [21:16], [29:24] | 0x402b4b90 |
| 0x408 | RW | [5:0] | 0x402b4b90 |

0x400–0x408 are outside the DWC map. They are written in the same function as
PHY_TMR_LPCLK_CFG/PHY_TMR_CFG, from the same timing struct, as nine 6-bit
fields. **What they configure is not established** — a vendor D-PHY timing
wrapper is the obvious guess and I am not asserting it.

Offsets the firmware never names, including the whole DWC INT_ST0/INT_MSK0
group at 0x0BC/0x0C4 and the 0x108–0x138 shadow readbacks, do exist in the
hardware but are not reachable from any immediate in this image.

### 2.2 PHY_STATUS (0x0B0) — the band's main state machine

This is the one place a model *must* answer correctly, because two call sites
spin on it with interrupts on and no timeout.

Four mask tables in rodata drive it, all indexed by `PHY_IF_CFG & 3`:

```
0x4184B3A0 (u16[4])  3C 00  BC 01  BC 07  BC 1F   -> 0x003C 0x01BC 0x07BC 0x1FBC
0x4184B3E0 (u16[4])  80 0A  00 0A  00 08  00 00   -> 0x0A80 0x0A00 0x0800 0x0000
0x4184B3E8 (u16[4])  80 1F  00 1E  00 18  00 00   -> 0x1F80 0x1E00 0x1800 0x0000
0x4184B3F0 (u16[4])  00 15  00 14  00 10  00 00   -> 0x1500 0x1400 0x1000 0x0000
```

The union of every bit any of them touches is 0x1FBC = bits
2,3,4,5,7,8,9,10,11,12, which group as five pairs {2,3} {4,5} {7,8} {9,10}
{11,12}, and the index selects how many pairs are in play (2, 3, 4, 5). That
is the DWC PHY_STATUS layout exactly: stopstate/ulpsactivenot for the clock
lane and up to four data lanes, with PHY_IF_CFG[1:0] as the lane count. The
even bit of each pair is the stopstate bit, the odd bit the ulpsactivenot bit.

The four sites, with the exact condition each waits for:

**a) Enable the HS clock — 0x402b4c8c**
```
if (~(tbl_3E8[n] | PHY_STATUS) & 0x1FBC) return 2;   // PHY_IF_CFG 0x402b4cb0
                                                     // PHY_STATUS 0x402b4cc0
                                                     // test       0x402b4ccc
LPCLK_CTRL |= 1;                                     // 0x402b4cd4 / 0x402b4cdc
```
`~(tbl_3E8[n] | status) & 0x1FBC == 0` means status must contain every bit of
`0x1FBC & ~tbl_3E8[n]`, which equals `tbl_3A0[n]`: 0x003C, 0x01BC, 0x07BC,
0x1FBC for n = 0..3. So **before the HS clock may be enabled, the clock lane
and all data lanes in use must read both stopstate and ulpsactivenot = 1.**
If not, the call returns 2 (busy) — it does not loop.

**b) Disable the HS clock — 0x402b4cf8**
```
if (~(tbl_3E0[n] | PHY_STATUS) & 0xA90) return 2;    // PHY_IF_CFG 0x402b4d1c
                                                     // PHY_STATUS 0x402b4d2c
                                                     // test       0x402b4d38
LPCLK_CTRL &= ~1;                                    // 0x402b4d40 / 0x402b4d48
```
Required bits = `0xA90 & ~tbl_3E0[n]` = 0x0010, 0x0090, 0x0290, 0x0A90 —
bits 4, 7, 9, 11, i.e. **the data lanes' stopstate bits only** (not the clock
lane's, and not any ulpsactivenot). Returns 2 if unmet; no loop.

**c) Enter ULPS — 0x402b4d64 (spins)**
```
if ((PHY_ULPS_CTRL | PHY_TX_TRIGGERS) != 0) return 2; // 0x0A8 at 0x402b4d74
                                                      // 0x0AC at 0x402b4d7c
                                                      // test   0x402b4d84
if (~(tbl_3E8[n] | PHY_STATUS) & 0x1FBC) return 2;    // 0x0B0 at 0x402b4db0
                                                      // test   0x402b4dbc
v1 = tbl_3A0[n];
PHY_ULPS_CTRL = 5;                                    // 0x402b4dec
while (PHY_STATUS & v1) ;                             // 0x402b4df0 / 0x402b4df4
                                                      // branch 0x402b4df8
```
**After `PHY_ULPS_CTRL = 5` (request ULPS on the clock lane and the data
lanes), the model must clear every bit of `tbl_3A0[n]` in PHY_STATUS** —
0x003C for one lane, up to 0x1FBC for four. Until it does, the CPU spins.

**d) Exit ULPS — 0x402b4e0c (spins)**
```
(void)PHY_ULPS_CTRL;                                 // discarded read, 0x402b4e30
if (tbl_3A0[n] & PHY_STATUS) return 2;               // 0x0B0 at 0x402b4e38
                                                     // test   0x402b4e48
v2 = tbl_3F0[n];
PHY_ULPS_CTRL = 15;                                  // 0x402b4e94
while (~(v2 | PHY_STATUS) & 0x1528) ;                // 0x402b4e98 / 0x402b4ea0
                                                     // branch 0x402b4ea4
sub_40D33F20(1);
PHY_ULPS_CTRL = 0;                                   // 0x402b4eb4
```
The gate requires `tbl_3A0[n] & status == 0` — the inverse of (c), so this is
only callable while actually in ULPS. Required bits to leave the loop =
`0x1528 & ~tbl_3F0[n]` = **0x0028, 0x0128, 0x0528, 0x1528 for n = 0..3** —
bits 3, 5, 8, 10, 12, the *ulpsactivenot* bits of the clock lane and the data
lanes in use. The stopstate bits are not waited on here.

A PHY_STATUS that satisfies all four sites is:

```
status = (PHY_RSTZ & 1) && !in_ulps ? tbl_3A0[PHY_IF_CFG & 3] : 0
in_ulps = PHY_ULPS_CTRL == 5
```
because `0xA90 & ~tbl_3E0[n]` and `0x1528 & ~tbl_3F0[n]` are both subsets of
`tbl_3A0[n]`. Bits 0 (phylock), 1 (direction) and 6 are in none of the four
masks, so **nothing in this image observes them** and no value for them is
asserted. Only the values 0, 5 and 15 are ever written to PHY_ULPS_CTRL, so
treating anything else as "not in ULPS" is an extrapolation, flagged as such
in the model.

### 2.3 VID_SHADOW_CTRL (0x100) and the `*_ACT` readbacks

0x402b48fc takes a flag `a3`. With `a3 & 1` clear it writes the eleven VID_*
registers and sets bits 0/8/16 of 0x100 from a struct. With `a3 & 1` set it
takes a different path:

```
if (MEMORY[0x1548D100] & 0x100) { result = 4; goto write_back; }  // read  0x402b493c
                                                                  // TBNZ  0x402b4944
                                                                  // ret 4 0x402b4a3c
v14 = MEMORY[0x1548D100] | 1;                                     // enable
...
v14 |= 0x100;                                                     // request
MEMORY[0x1548D100] = v14;                                         // 0x402b4a6c
```

So **bit 8 is a one-shot request that the hardware clears**: if the firmware
ever reads it still set, it gives up with error 4. A model must clear bit 8
on the write, otherwise every commit after the first fails.

The ten read-only registers the firmware reads back are 0x140, 0x144, 0x148,
0x14C, 0x150, 0x154, 0x158, 0x15C, 0x160 (as halfwords into the status
struct) and 0x190 (full word) — all from 0x402b4ec0. They sit exactly
`live + 0x100` from the nine registers 0x040–0x060 and from 0x090, and their
field widths match. The model latches live → ACT when bit 8 is written.

**This pairing is an inference.** Nothing in the image ever compares an ACT
value against what it wrote, so the firmware does not prove the mapping.
Returning 0 for all ten would be equally consistent with the image; the
mirror is implemented because it is more useful and cannot be observed to be
wrong by this firmware.

### 2.4 What the DSI block does *not* tell us

No panel geometry or pixel format is stated here as fact. The eleven VID_*
registers are written entirely from a caller-supplied struct at 0x402b48fc —
the image contains no initialised instance of that struct in the band's
rodata, so **no resolution, no timing and no colour coding can be recovered
from this block.** 0x1548D010 (DPI_COLOR_CODING, [3:0]) is likewise written
only from a struct field. Anyone wanting the real panel timing has to find
the caller that fills that struct; it was not traced.

---

## 3. Block 1b — the rest of the complex, 0x1548C000 – 0x15492FFF

Seven contiguous 4 KiB pages. The DSI host is page 1. The other six are small
and were fully enumerated.

### 0x1548C000 — one register

| off | dir | behaviour | firmware address |
|---|---|---|---|
| 0x000 | W | three 2-bit fields at [1:0], [5:4], [9:8], from three arguments | 0x402b4688 |

Written only, never read. What it selects is not established.

### 0x1548E000

| off | dir | behaviour | firmware address |
|---|---|---|---|
| 0x000 | RW | bit 0 and bit 8 | 0x402b4f58 (W), 0x402b4f98 (R, masked 0x101) |
| 0x004 | RW | written the literal 1; a separate getter returns true **only if bits [1:0] both read 1** | 0x402b5060 (W), 0x402b503c (R) |
| 0x008 | RW | [7:0] and [31:16] | 0x402b4f58 (W), 0x402b4f98 (R) |
| 0x100 | RW | bit 0: a clock/enable gate — see below | 0x402b0528, 0x402b0c70, 0x402b4fd0 |
| 0x104 | RW | bit 0 | 0x402b5080 (W), 0x402b50a0 (R) |
| 0x200 | RW | five 2-bit fields at [1:0], [5:4], [17:16], [21:20], [25:24] | 0x402b50bc (W), 0x402b5108 (R) |
| 0x300 | W | bit 0; write is gated on 0x100 bit 0 | 0x402b4fd0 |

0x402b4fd0 is the clearest evidence that +0x100 bit 0 is a gate:

```
if (MEMORY[0x1548E100] & 1) { MEMORY[0x1548E300] = a2 & 1; }
else { v2 = MEMORY[0x1548E100] & ~1; MEMORY[0x1548E100] |= 1;
       MEMORY[0x1548E300] = a2 & 1; delay(); MEMORY[0x1548E100] = v2; }
```

0x004 is the only other latching register found in the complex: the firmware
writes 1 and a getter requires [1:0] == 3, so it expects the hardware to set
bit 1. **No polling loop on it exists** — 0x402b503c has no direct caller
(it is reached through a dispatch table), so whether anything loops is
unknown. The model latches bit 1 as a declared choice; see the comment there.

### 0x1548F000

| off | dir | behaviour | firmware address |
|---|---|---|---|
| 0x000 | W | written the literal 0 or 1 — the same gate shape as 0x1548E100 | 0x402b0300, 0x402b0528, 0x402b0c70 |
| 0x100 | RW | five 2-bit fields, identical layout to 0x1548E200 | 0x402b5148 (W), 0x402b5194 (R) |
| 0x200 | RW | full 32 bits, no mask | 0x402b51d4 (W), 0x402b5214 (R) |
| 0x204 | RW | bits 0, 4, 8 | 0x402b51d4 (W), 0x402b5214 (R) |

### 0x15490000 — four 0x100 sub-blocks, plus two more per instance

Sub-blocks at 0x15490000, 0x15490100, 0x15490200, 0x15490300 (index 10..13 of
the dispatcher), plus 0x15490800 and 0x15490900 reached through each
instance's window-1 pointer. The accessors come in pairs that pick one of two
sub-blocks from a boolean argument (e.g. 0x402b60c0: `v4 = 0x15490280; if
(a2) v4 = 0x15490380`), so they are two *pairs* with different register sets:

- **pair A** (0x15490000 / 0x15490100): +0x00, +0x04, +0x08, +0x0C, +0x10,
  +0x14, +0x18, +0x50, +0x54, +0x58, +0x5C, +0x60, +0x64, +0x68, +0x6C,
  +0x70, +0x74, +0x78 — from 0x402b5970, 0x402b599c, 0x402b59c4, 0x402b5a8c,
  0x402b5b34, 0x402b5c2c.
- **pair B** (0x15490200 / 0x15490300): +0x00, +0x04, +0x08, +0x0C, +0x10,
  +0x14, +0x18, +0x1C, +0x20, +0x24, an 8-byte-stride array at +0x40/+0x44,
  a second at +0x60, and +0x80, +0x84, +0x88 — from 0x402b5ce0 … 0x402b6160
  and 0x402b6048 (`8*a4 + 0x15490240`, `8*a4 + 0x15490244`, `8*a4 + 0x…0260`).
- **0x15490800 / 0x15490900**: only +0x000 observed (0x402b0528/0x402b0c70,
  via `**(_DWORD **)(a1 + 16)`).

Offset +0x000 of every sub-block in this page is the same kind of register as
+0x100 of the display units' windows: 0x402b0814 writes 1 or 17, 0x402b0928
writes 2, 0x402b0a24 writes 0. Two of the display-unit copies are instead
cleared with `&= 0xFFFFFFFC`, so it is a read-modify-write register with at
least bits [1:0] and bit 4 meaningful. **What it powers is not established.**

0x15490220 and 0x15490320 are read at 0x402b65fc as
`MEMORY[0x15490220] | (MEMORY[0x15490320] << 16)` — a 32-bit value assembled
from the low halves of two sub-blocks' +0x20, handed to a callback. Never
written. Their reset value is not known.

### 0x15491000 and 0x15492000 — two identical instances

| off | dir | behaviour | firmware address (0x15491000 / 0x15492000) |
|---|---|---|---|
| 0x000 | W | 0 or 1, the gate shape again | 0x402b0528/0x402b0c70 |
| 0x100 | RW | [1:0], [11:8], [19:16], bit 24 | 0x402b5250 / 0x402b55e0 (W), 0x402b5298 / 0x402b5628 (R) |
| 0x104 | RW | bit 0 | 0x402b52d4 / 0x402b5664 (W), 0x402b52f4 / 0x402b5684 (R) |
| 0x200 | RW | bits 0, 8, 16 | 0x402b5310 / 0x402b56a0 (W), 0x402b5340 / 0x402b56d0 (R) |
| 0x300 | RW | [2:0] | 0x402b5398 / 0x402b5728 (W), 0x402b53dc / 0x402b576c (R) |
| 0x304 | RW | [1:0] | same |
| 0x308 | RW | bits 0 and 4 | same, plus 0x402b5420 / 0x402b57b0 |
| 0x400 – 0x49F | W | a 10 × 16-byte table of 7-bit values, four per word (mask 0x80808080 preserved) | 0x402b5454 / 0x402b57e4 |

The table loop at 0x402b5454 runs ten iterations writing four words each —
offsets +0x400 + 16·k + {0, 4, 8, 0xC} for k = 0..9, i.e. 150 seven-bit
coefficients. A gamma or colour table is the obvious reading; the image does
not say, and no initialised source table for it was found.

---

## 4. Block 2 — the two display units, 0x15480000 / 0x15484000

Reached only through the `.data` descriptors of §0, so almost no offset
appears as an immediate. Four 0x1000 sub-blocks per unit, so each unit's
window is 0x4000 and the two are contiguous: 0x15480000 – 0x15487FFF.

The offsets that *are* established, all relative to the unit base:

| off | dir | behaviour | firmware address |
|---|---|---|---|
| 0x0000 | W | 0 or 1 (gate) | 0x402b0528 (`**(_DWORD **)(a1 + 8) = 0`), 0x402b0c70 |
| 0x0100 | RW | 1 / 17 / 2 / 0, `\| (flag << 8)` — the +0x000 shape of §3 | 0x402b0814, 0x402b0928, 0x402b0a24 |
| 0x1000 | W | 0 or 1 (gate) | 0x402b0528, 0x402b0c70, 0x402b0300 |
| 0x1100 | RW | [6:0] plus bit 9 (unit 0) or bit 8 (unit 1); mask 0xFFFFC080 | 0x402b0300: unit 0 at 0x402b03b4/0x402b03c8 (bit 9), unit 1 at 0x402b03d0/0x402b03e4 (bit 8) |
| 0x1104 | RW | same shape, unit 1 only | 0x402b0300 (0x402b03e8) |
| 0x1200 | RW | 1 / 17 / `&= ~3`, `\| (flag << 8)` | 0x402b0814, 0x402b0a24 |
| 0x1280 | RW | same | 0x402b0814, 0x402b0a24 |
| 0x2000 | W | 0 or 1 (gate) | 0x402b0528, 0x402b0c70, 0x402b0300 |
| 0x2100 | W | 1 / 2 / 0 | 0x402b0814, 0x402b0928, 0x402b0a24 |
| 0x3000 | W | 0 or 1 (gate) | 0x402b0528, 0x402b0c70, 0x402b0300 |
| 0x3100 | W | 1 / 2 / 0 | 0x402b0814, 0x402b0928, 0x402b0a24 |

0x402b0528 / 0x402b0c70 take a 16-bit sub-block selector and the bit → target
mapping is itself evidence of the layout:

```
bit 0    -> window0 + 0x0000          bit 5    -> 0x1548E100
bit 1    -> window0 + 0x2000          bit 6    -> 0x1548F000
bit 2    -> window0 + 0x3000          bit 7    -> 0x15491000
bits 3|4 -> window0 + 0x1000          bit 8    -> 0x15492000
                                      bit 13   -> window1 + 0x0000
```
and 0x402b0814's selector maps bit 0 → window0+0x100, bits 3/4 →
window0+0x1200/+0x1280, bit 1 → +0x2100, bit 2 → +0x3100, bits 9..12 →
0x15490000/0100/0200/0300.

Everything else in these windows is reached as `base + runtime offset`
(0x402b64bc, 0x402b4f38), so the model is a plain register file over each
0x4000 window, in the idiom the board already uses for the EMIO and VPIPE
banks. **No register in these windows is claimed to mean anything beyond the
table above.**

Window 2 (0x15C80000 / 0x15C84000) is the same shape — four 0x1000
sub-blocks, dispatcher indices 14..17 — but **no offset in it is established
at all**: nothing writes it through a constant and the only reader is the
generic dispatcher. It is outside the 0x15400000–0x15700000 band this work
covers; the header defines it and the wiring note leaves the decision to map
it to the integrator.

---

## 5. Block 3 — 0x15496000 / 0x15497000 / 0x15498000: mapped, not reversed

This is the band's hot cluster (the brief's 0x15497000). One driver,
0x402b6d14 – 0x402bb100, roughly 180 small generated accessor functions.
**I did not reverse it and the model refuses it.** Here is everything that
was established, so the next pass is cheap.

### Size and shape

399 distinct 32-bit registers: 37 in 0x15496000, 343 in 0x15497000, 19 in
0x15498000. Full offset census (`w` = written, `r` = read, by the firmware;
`wr` means read-modify-write or a matching getter):

```
0x15496000  070wr 08cw 090wr 094wr 0b0wr 140wr 150wr 220wr 244wr 250wr
            264wr 268wr 27cwr 280wr 294wr 298wr 2acwr
            2b0w..2d4w (step 4)  2d8w..2f8w (step 4)  2fcwr

0x15497000  000r 004wr 008wr 00cwr 010wr 018wr 020wr
            050wr 054wr 058wr 05cwr  090wr 094wr 098wr 09cwr  0d0wr
            120wr 124w 128w 12cw 130w  140w 144wr 148w
            150wr..1d8wr (step 4, 35 registers)
            220w..2fcw  (step 4, 56 registers)
            320w..3fcw  (step 4, 56 registers)
            400r 404r 408r 40cr 410r
            420wr 424w 428wr 42cwr 43cwr 440wr 444wr 448wr 44cwr 450wr
            454wr 460wr  4a0r 4a4r 4a8wr 4acwr 4b0w 4b4w
            600wr 604wr 610w 614wr
            620wr 624wr 628w 62cw 630wr   640wr 644wr 648w..658w 65cwr
            660wr 664wr 668wr  680wr 684wr 688wr 68cwr  6a0wr 6a4wr
            720wr 724wr 740wr 744wr 760wr 764wr 780wr 784wr
            7a0wr 7a4wr 7a8wr 7c0wr 7c4wr 7c8wr
            810wr 814w 81cwr 820wr 828wr 830wr 834wr
            840wr 860wr 880wr 8a0wr 8e0wr 920wr 92cwr 948wr
            a80wr a84r a88wr a9cwr
            b20w..bb4w (step 4)  bb8wr..bf0wr (step 4)  bf4w bf8w bfcw
            c00r c04r   c80r..cfcr (step 4, 32 registers)

0x15498000  000wr 004wr 008wr 00cwr 010wr 014r 020r 024r
            028wr 02cwr 030wr 034wr 038wr 03cwr 040wr 044wr 048wr 04cwr 058wr
```

### What is structurally certain

- **No polling loop exists anywhere on these three pages.** All 325 band
  functions were checked; the only spin loops in the band are the two
  PHY_STATUS loops of §2.2, and the remaining `do {} while` constructs are
  bounded table fills (0x402b7284 fills 0x15497c00 with a 256-byte buffer;
  0x402b8d94 fills 0x15497844 with 28 bytes; 0x402b5454/0x402b57e4 fill the
  +0x400 tables). Since every address on these pages is materialised as an
  immediate — they are never reached through a pointer — that census is
  complete.
- **46 registers are never written through a constant**, but 34 of those are
  the payload window: 0x15497C00/C04 and 0x15497C80–CFC are read back word by
  word at 0x402b706c *and* written by the walking-pointer loop at 0x402b7284
  (`v8 = 0x15497C00; ... *(_DWORD *)v8 = v10; v8 += 4;`, up to 256 bytes), so
  they are read/write. That leaves **12 genuinely read-only registers**:
  0x15497000, 0x15497400, 0x15497404, 0x15497408, 0x1549740C, 0x15497410,
  0x154974A0, 0x154974A4, 0x15497A84, 0x15498014, 0x15498020, 0x15498024.
  (0x15497A84 is read at 0x402b7478 with no writer found; 0x15497A80 next to
  it is written at 0x402b7034, so a pointer-reached writer for 0x15497A84 is
  possible and was not ruled out.)
- 0x15497000 is read as one word and split into a byte [23:16] and a halfword
  [15:0] (0x402b6d14) — the shape of a packed design/revision/product id —
  and is never compared against anything.
- 0x15497400–0x15497410 are read together at 0x402b7598 into a struct:
  14-bit and 13-bit fields at 0x400, a 9-bit and a 16-bit field at 0x404, a
  14-bit and a 13-bit at 0x408, an 11-bit at 0x40C, and three single bits at
  0x410. Two independent 14/13-bit counters look like live H/V position, but
  **nothing in the firmware confirms that** and no display timing is asserted
  anywhere in this document.
- 0x15497600 has both set (`|= bit`, 0x402b7a74 ff.) and clear
  (`&= ~bit`, 0x402b7cd4 ff.) accessors per bit, for bits 17, 18/19, 20, 21,
  24–31, with 0x15497610 bits [3:0] as its extension. 0x15497604 has only
  set accessors, for bits 0–7 (0x402b7f34 ff.), with 0x15497610 bits [11:8] as *its*
  extension, and 0x402ba458 reads 0x15497010, 0x15497604 and 0x15497610 and
  scatters single bits into a struct. That is the shape of an
  enable/status pair — **but whether the set-only registers are
  write-1-to-clear status or plain enables could not be decided**: 0x15498004
  has the same set-only API (`|= 1/2/4` at 0x402badb0/0x402bae38/0x402bae78)
  *and* getters that read those exact bits back (0x402badd0/0x402bae58/
  0x402bae98), which only makes sense if it is a plain RW enable, while a
  W1C status would make the paired getter useless. Both readings fit.
- The 0x20-stride groups at 0x15497620/640/660/680/6A0, 0x15497720/740/760/
  780/7A0/7C0 and 0x15497820/840/860/880/8A0/8E0/920 are descriptor arrays;
  0x402b8cbc and 0x402b8d1c pack three bytes plus 4-bit fields into them.
  With the 256-byte window at 0x15497C00 (filled at 0x402b7284, read back at
  0x402b706c) and the 28-byte window at 0x15497844 (filled at 0x402b8d94),
  that is the shape of packet slots and a payload buffer.
- 0x15496000 holds a byte-swapped 32-bit write at +0x08C
  (`_byteswap_ulong`, 0x402b74b4) and a ten-entry block of 40 bytes written
  from a struct at +0x2B0..+0x2D4 (0x402b9e44), plus a generic
  `*(_DWORD *)(a2 + 0x15496000) = a3` accessor at 0x402babbc — so this page
  too takes a runtime offset and no whitelist is complete for it.

### Identity: probable, not proven

The interrupt table's neighbours (`DISP_DWCH`, `HDMI_MASTER`, `HDMI_CEC`),
the packet-slot/payload structure, the read-only packed id word and the
56-bit value assembled from 0x154974A0/A4 at 0x402bab5c all point at an HDMI
transmitter. **It is not proven.** No string, symbol or table in the image
names this block, and I did not reverse enough of its semantics to claim it.
Nothing here should be used as if the identification were settled.

### Why the model refuses it rather than storing writes

A plain register file would not hang anything (there is no poll loop), but
twelve of these registers are read-only and the firmware's expectation for
every one of them is unestablished — a read returning 0 would be an invented device
response, which is exactly what this project does not do. So the three pages
stop with the offset and the PC. If the integrator decides a scratch register
file is the more useful trade for a particular bring-up run, the change is
one function body in the header and it should be labelled when made.

---

## 6. Not reversed at all

| span | driver | what is known |
|---|---|---|
| 0x15440000 – 0x1544033F | 0x40c25340 – 0x40c25c90 | 48 registers at 0x000, 0x004, 0x020, 0x02C (read-only), 0x040–0x0A0, 0x124–0x134, 0x300–0x33C. Write-mostly; 0x02C read three times, 0x060 read once. Two 0x300-apart halves suggests two channels. |
| 0x154C0000 | 0x40c2f7d0 – 0x40c3006c | 13 sites on the base alone; offsets all runtime. Nothing established. |
| 0x15648000/0x15649000/0x15649800 and 0x15660000/0x15661000/0x15661800 | 0x40c71b80 – 0x40c7500c | Base table at rodata 0x4185B620 (0x15648000, 0x15648000, 0x15660000, 0x15660000, 0x15660000) with +0x70 variants at 0x4185B648. Two instances, each with a +0x000 and a +0x800 half; offsets 0x010, 0x020, 0x028, 0x050, 0x064 on the 0x…8000 bases and 0x000, 0x004, 0x008, 0x00C, 0x020 on the 0x…9000/0x…1000 bases. |
| 0x15400000, 0x15420000, 0x15540000 | 0x40c247fc, 0x40c25c90, 0x4026b484 | one site each; not enough to call them blocks. 0x15540000 is the Z 8's GPU base and the single site is a bare base with no offset. |
| 0x15C80000 / 0x15C84000 | via `.data` pointers | window 2 of each display unit; four 0x1000 sub-blocks; no offset established. Outside the assigned band. |

None of these are mapped by the model. They will hit the board's
`z63_unmapped` trap, which already reports the address and the PC.

---

## 7. Summary of what a model has to answer

Exactly three behaviours in this band are load-bearing:

1. **PHY_STATUS (0x1548D0B0)** must return
   `(PHY_RSTZ & 1) && PHY_ULPS_CTRL != 5 ? {0x003C,0x01BC,0x07BC,0x1FBC}[PHY_IF_CFG & 3] : 0`.
   Two call sites spin on it forever otherwise (0x402b4df8, 0x402b4ea4).
2. **VID_SHADOW_CTRL (0x1548D100) bit 8** must self-clear on write, or every
   shadow commit after the first returns error 4 (0x402b4944).
3. **0x1548E004 bit 1** must read 1 after bit 0 is written, or the predicate
   at 0x402b503c is false forever. Whether anything loops on it is unknown.

Everything else in the modelled region is a plain register that reads back
what was written.

All three were checked by replay: the four PHY_STATUS call sites and the
shadow commit were transcribed from the disassembly, run against the model's
logic with the rodata tables above read verbatim, for all four lane counts.
Both spin loops exit on their first status read, both HS-clock gates pass,
the HS clock can be re-enabled after an ULPS round trip, and three
back-to-back shadow commits all succeed (which is what bit 8's self-clear
buys). The replay harness is not part of the tree.
