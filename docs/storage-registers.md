# Z 6III storage band: 0x17800000 – 0x17900000

Recovered from the decrypted RTOS component
`eg2010_0200i1.bi` (sha256 `736ceaa…c47fda`, AArch64 LE, text
0x40168000–0x4184640C). Every claim below cites the firmware address that
produced it. Where a value or a behaviour could not be derived from the
driver, this file says so instead of filling the gap.

---

## 1. What the block is

It is a **pair of SD host controllers using the published SD Host
Controller Standard register layout**, one of them SD-4.x with the
**UHS-II** extension. The identification does not rest on the device tree
or on the base address; it rests on the register semantics.

Five independent confirmations, each from the code:

1. **The interrupt-source name table** at VA 0x41847c20–0x41847d00 (file
   offsets 0x16e7c20–0x16e7d00) names the blocks outright:

   ```
   0x41847c20  EXS_SDIO_ALL
   0x41847c40  EXS_SDIO_SD_CARD
   0x41847c60  EXS_SDIO_PME
   0x41847c80  EXS_UHS2_1_F_SDH30_ALL
   0x41847ca0  EXS_UHS2_1_F_SDH30_SD_CARD
   0x41847cc0  EXS_UHS2_1_F_SDH30_WAKEUP
   0x41847ce0  EXS_UHS2_1_F_SDH40_ALL
   0x41847d00  EXS_UHS2_1_F_SDH40_SD_CARD
   ```

   `F_SDH30` and `F_SDH40` are the Fujitsu/Socionext SD Host Controller 3.0
   and 4.0 IP names. `UHS2_1` is one UHS-II-capable slot carrying **both**
   an F_SDH30 and an F_SDH40 register set, which is why there are two
   SD-standard register files in the 0x17828000 window (§4, §5).

2. **A literal SDHCI command word.** 0x40291254 writes 0x0CDB0000 to
   0x1782000C. Split as the standard register pair {Transfer Mode[15:0],
   Command[31:16]} that is Command = 0x0CDB: index 12, flags 0xDB =
   ABORTCMD(0xC0) | INDEX_CHECK(0x10) | CRC_CHECK(0x08) |
   RESP_SHORT_BUSY(0x03) — i.e. `MAKE_CMD(STOP_TRANSMISSION, R1b)`.
   Transfer Mode = 0. Nothing but an SDHCI command register decodes that
   way.

3. **The DAT-line busy wait.** 0x4029122C ends with
   `(~present_state & 0x00F00000) == 0`, i.e. it waits for DAT[3:0] signal
   level all-high — the standard Present State `DATA_LVL_MASK` at bits
   20–23.

4. **SD R1 card-status masks applied to the response.** 0x4029122C tests
   response0 (0x17820010) against 0x073E0000; the UHS-II path tests the
   byte-swapped response (0x178282A4) against 0xC7380000 (0x4029EC34),
   0xC7180000 (0x4029F0D0) and 0x21180000 (0x402A1E90). All are subsets of
   the SD R1 error bits (OUT_OF_RANGE, ADDRESS_ERROR, WP_VIOLATION,
   CARD_IS_LOCKED, LOCK_UNLOCK_FAILED, CARD_ECC_FAILED, CC_ERROR, ERROR).

5. **The UHS-II bring-up sequence** in 0x4028ECD4 is the published one,
   register for register: capability bit "UHS-II Supported", Host Control 2
   `UHS2_INTERFACE_ENABLE` and `UHS_MODE_SELECT = 7`, VDD2 power at 1.8 V,
   then Present State bit 31 "UHS-II interface detection" and bit 30 "lane
   synchronization". See §6.

### What matches the standard and what does not

| | |
|---|---|
| Matches | Offsets 0x00–0x58 and 0xFC of both files; Host Control 2 bit assignments; Capabilities bits 16–17 / 18–22 / 26 and bit 35; the UHS-II block at +0x80–0xCF; Normal/Error Interrupt Status write-1-to-clear; ADMA Error Status 3-bit field at 0x54 with the descriptor address at 0x58 |
| Vendor extension | 0x100–0x2FF of the SDIO file and 0x300–0x3FF of the F_SDH40 file. Offsets 0x100 and 0x114 coincide with the published Socionext `F_SDH30_AHB_CONFIG` / `F_SDH30_IO_CONTROL2`; the rest (0x104, 0x108, 0x10C, 0x118, 0x1E0, 0x1E4, 0x200, 0x204, 0x210, 0x224, 0x230, 0x250) do not match anything I can cite and are documented only as observed writes |
| Does **not** match | The 0x17828000–0x178281FF page: its five used registers (0x60, 0x78, 0x7C, 0x94, 0xFC) are not at SD-standard offsets except 0xFC. See §4 |
| Absent | No legacy Argument/Command/Response traffic on the F_SDH40 file (it issues commands through the UHS-II command packet instead) and no DMA descriptor list is ever built — every transfer in this image is PIO through the Buffer Data Port |

---

## 2. Band layout

| Window | Driven by | What it is |
|---|---|---|
| 0x17800000–0x17802FFF | 0x40c5cf9c–0x40c5e9a0 | **NAND flash controller** (Cadence HPNFC), SPI 105 `EXS_NF`; not the card path. See §8 and `nikon-z63-nand.h` |
| **0x17820000–0x17820FFF** | 0x4028d24c–0x4029acfc | **SDIO**: SD host controller, standard set at +0x000, vendor/PHY at +0x100–0x250 |
| **0x17828000–0x178281FF** | 0x4028ecd4, 0x4029b834, 0x402a2bf0, 0x402a2d14 | **UHS2_1 lower page**, most likely the F_SDH30 set of the UHS-II slot. Five registers used |
| **0x17828200–0x178283FF** | 0x4029b154–0x402a39a8 | **UHS2_1 / F_SDH40**: SD-4.x standard set at +0x000 with the UHS-II block at +0x080, vendor at +0x100 |
| 0x17840000–0x17842840 | 0x40c5ea9c–0x40c6023c | **Not storage.** Disjoint code region; see §8 |
| 0x17880000 (+0xc110) | 0x40c717ec–0x40c7187c | **Not storage.** USB 3 host; see §8 |

No code in this image references 0x17830000.

Within each file, "offset" below is relative to the window base in bold
above. **Every access in the whole band is a 32-bit `LDR W` / `STR W`.**
There is no byte or halfword access anywhere; 16-bit and 8-bit register
fields are reached by read-modify-write of the containing word (e.g.
0x4028EE1C–0x4028EE34 preserves bits 16–31 while setting bit 0 of Clock
Control). The model therefore only has to answer word accesses.

---

## 3. SDIO file — 0x17820000

Standard SD Host Controller register set. Direction is what the firmware
does, not what the standard permits.

| Off | Width | Dir | What the driver does | Firmware address |
|---|---|---|---|---|
| 0x00 | 32 | W, R | SDMA System Address / Argument 2. Written as part of transfer setup; also used as the base register for +0x40 reads, so some of its 5 materialisations are not accesses to 0x00 itself | 0x40290144, 0x40293F74, 0x402944E4, 0x402954B0 |
| 0x04 | 32 | RMW | {Block Size[15:0], Block Count[31:16]}. Block size masked with 0xFFF (0x40290868 region); SDMA buffer-boundary field read with `UBFX #12,#3` | 0x40290848, 0x40293F94, 0x40294250, 0x40298DE8 |
| 0x08 | 32 | W | Argument 1. 32 distinct write sites, one per SD command issued | 0x4028F700, 0x40290570, 0x40291378, 0x40294ac8 (+28 more) |
| 0x0C | 32 | RMW | {Transfer Mode[15:0], Command[31:16]}. Read at 0x40291090 to test bit 21 = Command bit 5 "data present"; written 0x0CDB0000 (CMD12 R1b) at 0x40291254 | 0x40291090, 0x40291254 |
| 0x10 0x14 0x18 0x1C | 32 | R | Response 0..3. 0x10 read 31 times; R1 status tested against 0x073E0000 | 0x402905FC, 0x40290AF0, 0x40291220 (+28); 0x1C at 0x40298E78 |
| 0x20 | 32 | R, W | Buffer Data Port. PIO only. Written word-at-a-time after Present State bit 10; read after bit 11 | 0x40299688 (write loop 0x402997F4–0x40299CC4), 0x40298B98 (read) |
| 0x24 | 32 | R | Present State. Bits tested: 0 (Command Inhibit), 1 (Data Inhibit), 10 (Space Available), 11 (Data Available), 16 (Card Present), 20–23 (DAT level) | 0x4028F104 (`TBZ #16`), 0x40290DCC (`TBNZ #0` on the word it loads), 0x40291308 (`TST #3`), 0x4028F7D8 (`TBNZ #11`), 0x402998A8 (`TBNZ #10` in the same block), 0x4029122C tail (`~x & 0xF00000`) |
| 0x28 | 32 | RMW | {Host Control, Power Control, Block Gap, Wakeup}. Byte-wise RMW with masks 0xFFFFFF00 (Host Control), 0xFF00FFFF (Block Gap) and 0xFE0000/0x10000 (Power Control bit 0 = SD Bus Power). Bit 8 read back at 0x4028FD28 | 0x4028FD28, 0x402903AC, 0x40293C00, 0x40294480 |
| 0x2C | 32 | RMW | {Clock Control[15:0], Timeout Control[23:16], Software Reset[31:24]}. Bit 0 = internal clock enable, bit 1 = internal clock **stable** (polled), bit 2 = SD clock enable. Bits 25,26 = CMD/DAT software reset, polled for zero | 0x4028D784 (set bit 0) then 0x4028D7AC (`TBNZ #1`, poll stable); 0x4028FADC (set bit 0, poll bit 0); 0x402912B4 (`TST #0x6000000`) |
| 0x30 | 32 | R, W1C | {Normal Interrupt Status, Error Interrupt Status}. Write-1-to-clear: `str #0x10` at 0x402996A0. Tested bits: 4, 5 (buffer ready), 16, 17 (command timeout/CRC), 25 (ADMA error, `ORR #0x2000000`), and the accumulated mask 0x000381BF | 0x4028E9A4 (address build; `TBNZ #5` / `TBNZ #4` follow), 0x4028FE64, 0x402996A0, 0x402995A8 |
| 0x34 | 32 | RMW | {Normal, Error} Interrupt Status Enable. Bit 8 (card interrupt) cleared at 0x4028D698 | 0x4028D698, 0x402904C4, 0x40290E3C |
| 0x38 | 32 | RMW | {Normal, Error} Interrupt Signal Enable. `|= 2` then `|= 0x52700000` when DMA mode is selected (0x40293DCC); `&= ~0x10` before a PIO buffer write | 0x4028EAE4, 0x40293DCC, 0x40299660 |
| 0x3C | 32 | RMW | {Auto CMD Error Status[15:0], Host Control 2[31:16]}. Bit 19 = 1.8 V signalling enable, read back at 0x402987C0; bits 20,21 = driver strength (cleared with 0xFFCF0000); bit 22 = Execute Tuning, **set then polled until it clears** | 0x4029427C, 0x40297B94, 0x402987C0, 0x402931BC |
| 0x40 0x44 | 32 | R | Capabilities. Bits read: 16–17 (`UBFX #16,#2` → max block length = 512 << n), 19 (ADMA2), 20 (ADMA1), 22 (SDMA), 26 (VDD 1.8 V capable) | 0x4028FFDC, 0x40290020, 0x40290868, 0x402954B0 (`TBZ #0x1A`) |
| 0x54 | 32 | R | ADMA Error Status, masked with 7 | 0x40299C34 |
| 0xFC | 32 | R | {Slot Interrupt Status[15:0], Host Controller Version[31:16]}. See the derivation in §7 | 0x4028FFF4, 0x40290038 |
| 0x108 0x10C | 32 | RMW | Vendor. Tuning-related: both are touched only from 0x402942E8–0x40294A1C, the same functions that drive the Execute Tuning bit | 0x4029435C, 0x40294A1C, 0x402942E8, 0x40294390 |
| 0x124 | 32 | RMW | Vendor. `|= 0x200` during init. Offset matches the published `F_SDH30_ESD_CONTROL` | 0x4028D7D8, 0x4028D92C, 0x402985A0 |
| 0x1E0 0x1E4 | 32 | W | Vendor/PHY. Written as a pair: 0x1E4 = 0x000F0101 then 0x1E0 = 0 | 0x4028D700 |
| 0x200 | 32 | W | Vendor gate. Written 0 before the 0x210/0x224/0x230/0x250 configuration and 1 after it (0x4028D638); also written 0 then 0x10000 by the UHS-II entry path (0x4028ED2C). Two distinct fields, meaning unknown | 0x4028D308, 0x4028D638, 0x4028ED2C |
| 0x204 | 32 | R/W | Vendor. Role not determined | 0x4028F8E4, 0x40298F3C |
| 0x210 | 32 | RMW | Vendor. `|= 2` | 0x40292790, 0x4028D608 |
| 0x224 | 32 | W | Vendor. Written the constant 0x01121310 | 0x4028D608 |
| 0x230 | 32 | W | Vendor. Written 1 | 0x4028D608 |
| 0x250 | 32 | W | Vendor. Written the constant 0x00003200 | 0x4028D608 |

`0x17820001` and `0x17820012` appear in a naive constant scan of the text
segment but are **not** real: they are misaligned, and they come from
partially-built register values in the scanner's linear pass. Discount
them.

---

## 4. UHS2_1 lower page — 0x17828000

Five registers, all used only by the UHS-II bring-up and teardown. Only
0xFC sits at an SD-standard offset, so **I cannot prove what this page is.**
Two readings are consistent with the evidence:

* It is the **F_SDH30 standard register set** of the UHS-II slot — supported
  by the interrupt-name table (§1.1), by 0xFC decoding exactly like the
  SDIO file's 0xFC, and by the fact that the SDIO instance also puts its
  vendor area immediately above its standard set. Offsets 0x60, 0x78, 0x7C
  and 0x94 would then be Socionext additions in the standard's reserved
  space.
* It is a **UHS-II PHY / link-sequencer page** and 0xFC is its own revision
  register, which the firmware happens to gate on in the same idiom.

The firmware does not distinguish them. What it does with each register is
unambiguous:

| Off | Width | Dir | What the driver does | Firmware address |
|---|---|---|---|---|
| 0x60 | 32 | R | Polled for **bit 1 == 0** before continuing, 250 ms budget. Appears twice: at the end of UHS-II teardown, and after the SD clock is stopped | 0x4028EFA8 / 0x4028EFAC (`TBZ W8,#1`), 0x402A2CC4 / 0x402A2CC8 |
| 0x78 | 32 | W | Written 1 immediately before internal-clock enable (0x4028EE18) and 0 during teardown (0x4028EFD4). A single enable bit | 0x4028EDF4 (base), 0x4028EE18, 0x4028EFD4 |
| 0x7C | 32 | R | Polled for **bit 0 == 1** as the last step of teardown, after both clocks are off, 250 ms budget | 0x4028F040 / 0x4028F044 (`TBNZ W8,#0`) |
| 0x94 | 32 | W, RMW | Link/PHY configuration plus a strobe in bit 0. 0x4028ECD4 writes 0, then 0x4050, then sets bit 0 (→0x4051). 0x402A2D14 writes 0x4441 or 0x4041 depending on vendor register 0x104 of the F_SDH40 file, then clears bit 0 | 0x4028EF64–0x4028EF74, 0x402A2D30 |
| 0xFC | 32 | R | {Slot Interrupt Status[15:0], Host Controller Version[31:16]}, compared `>= 0x10000` as the gate for ADMA2. See §7 | 0x4029B8BC (build), 0x4029B8CC (load), 0x4029B8D0 (compare) |

---

## 5. UHS2_1 / F_SDH40 file — 0x17828200

SD-4.x standard register set with the UHS-II block at +0x80. This is where
all UHS-II traffic goes. Note the absence of 0x08 / 0x0C / 0x10: in UHS-II
mode commands and responses go through the packet registers at +0x88 and
+0xA0, not the legacy Argument/Command/Response registers.

### Legacy half

| Off | Abs | Width | Dir | What the driver does | Firmware address |
|---|---|---|---|---|---|
| 0x20 | 0x17828220 | 32 | R, W | Buffer Data Port. Write loop in 0x402A3324 (after Present State bit 10), read loop in 0x402A3670 (after bit 11). The read path byte-swaps single-word results (`bswap32` at 0x4029F3E0), so the port delivers UHS-II packet payload in big-endian order | 0x402A3480–0x402A3614 (write), 0x402A37E4+ (read), 0x4029F3E0 |
| 0x24 | 0x17828224 | 32 | R | Present State. Bits tested: 0 (Command Inhibit), 1 (Data Inhibit), 10 (Space Available), 11 (Data Available), **29** (polled until set before the SD clock is stopped), **30 (lane synchronization)**, **31 (UHS-II interface detection)** | 0x4028EF4C (`TBNZ #0x1F`), 0x4028F0B8 (`TBNZ #0x1E`), 0x402A2C38 (`TBNZ #0x1D`), 0x4029F374 (`TBNZ #0xB`), 0x402A1E90 (`& 1`, `& 0x400`) |
| 0x28 | 0x17828228 | 32 | RMW | {Host Control, Power Control, Block Gap, Wakeup}. 0x4028EECC sets Power Control = 0x0F (VDD1 on, 3.3 V); 0x4028EEF8 then ORs 0xB000, i.e. Power Control bits 4–7 = 0xB = **VDD2 on at 1.8 V** — the UHS-II supply. 0x402A2838 does a byte-wise RMW of Host Control 1 with mask 0xE7. 0x4029B5FC's wait loop runs *while* `(reg & 0x1100) != 0`, i.e. while either supply is on | 0x4028EECC, 0x4028EEF8, 0x402A2838, 0x4029B760, 0x4029C5C4 |
| 0x2C | 0x1782822C | 32 | RMW | Clock Control. bit 0 enable, **bit 1 stable (polled)**, bit 2 SD clock enable | 0x4028EE34 (set 0), 0x4028EE68 (`TBNZ #1`), 0x4028EF40 (set 2), 0x4028EFF4/0x4028F00C (clear 2 then 0) |
| 0x30 | 0x17828230 | 32 | R, W1C | {Normal, Error} Interrupt Status. Write-1-to-clear with the exact bit being waited on: `= 0x10` at 0x402A32E0, `= 0x20` at 0x402A3680. Read and accumulated in the wait loop at 0x4029B76C | 0x4029B76C, 0x402A32E0, 0x402A3680, 0x402A3A74 |
| 0x34 | 0x17828234 | 32 | RMW | {Normal, Error} Interrupt Status Enable. 42 sites. 0x402A0C50 ORs the wanted normal-interrupt bit into the low half; each wait helper clears it again on exit | 0x402A0CAC, 0x4029B35C, 0x402A20C4 |
| 0x38 | 0x17828238 | 32 | RMW | {Normal, Error} Interrupt Signal Enable. Same pattern, applied only when interrupt (not polled) mode is selected | 0x4029D4BC, 0x402A0CAC, 0x402A3A34 |
| 0x3C | 0x1782823C | 32 | RMW | {Auto CMD Error Status, Host Control 2}. bit 24 = Host Control 2 bit 8 = **UHS-II Interface Enable** (set 0x4028EE10, cleared 0x4028F08C). 0x4028EF18 writes `UHS_MODE_SELECT = 7` (bits 16–18) together with bit 28 = Host Control 2 bit 12 = **Version 4 mode** | 0x4028EE10, 0x4028EF18, 0x4028F08C |
| 0x40 | 0x17828240 | 32 | R | Capabilities[31:0]. bits 16–17 max block length (`UBFX` at 0x4029F304), bit 19 ADMA2 (`TBZ #0x13` at 0x4029B8B8), bit 22 SDMA (`TBZ #0x16` at 0x4029B894). Also read into `wzr` at 0x4029F1C4 purely as a posted-write flush | 0x4029B8B0, 0x4029F1AC, 0x402A1150 |
| 0x44 | 0x17828244 | 32 | R | Capabilities[63:32]. **Only bit 3 is ever tested**, at 0x4028EE9C/0x4028EEA0: this is "UHS-II Supported", and 0x4028ECD4 returns failure if it is clear | 0x4028EE98 |
| 0x54 | 0x17828254 | 32 | R | ADMA Error Status, masked with 7, read only after an ADMA error is reported | 0x402A3B54 |
| 0x58 | 0x17828258 | 32 | W, R | ADMA System Address. Written during setup, read back in the error decoder | 0x4029B93C, 0x4029DA1C, 0x402A3AF8 |

### UHS-II block (+0x80)

| Off | Abs | Width | Dir | What the driver does | Firmware address |
|---|---|---|---|---|---|
| 0x80 | 0x17828280 | 32 | RMW | UHS-II Block Size. Always masked with 0x7000 first — i.e. the SDMA-boundary field is preserved and the 12-bit size field replaced. 0x4029F320 sets it to 4 for a single-word read and back to the configured block size afterwards | 0x4029F320, 0x402A02FC, 0x402A127C, 0x402A24F4 |
| 0x84 | 0x17828284 | 32 | W | UHS-II Block Count. 1 for a single-block transfer, `n+1` for multi-block | 0x4029F690, 0x402A1F70, 0x4029DCB0 |
| 0x88 … 0x98 | 0x17828288–0x17828298 | 5 × 32 | W | UHS-II Command Packet, 20 bytes. Dword 0 = {header[15:0], argument[31:16]}; the remaining dwords are byte-swapped payload (`bswap32` before each store). Written as a block of five with no read-back | 0x402A1F70–0x402A1FB0 (one full sequence), 0x4029E354, 0x4029EE94, 0x4029F6F8 |
| 0x9C | 0x1782829C | 32 | W | {UHS-II Transfer Mode[15:0], UHS-II Command[31:16]}, written as one word by 0x402A0CDC. Transfer Mode 0x4092 = WAIT_EBSY \| RESP_ERR_CHECK \| **DATA_TRNS_WRT** \| BLOCK_COUNT_EN (write transfer); 0x4082 is the same without DATA_TRNS_WRT (read transfer). `\|= 1` adds DMA enable, `\|= 0x8000` adds 2L-HD for CMD18/25. Command 0x0820 / 0x0C20 = DATA_PRESENT plus packet length 8 or 12 **bytes**, which matches exactly how many of the five packet dwords the caller filled | 0x402A0D8C; callers 0x402A1E90 (0x0C20/0x4092), 0x4029F0D0 (0x0820/0x4082), 0x4029EC34 (0x0820/0x4092), 0x4029F404 (0x0C20/0x4092) |
| 0xA0 … 0xB0 | 0x178282A0–0x178282B0 | 32 | R | UHS-II Response, 20 bytes. Dword 0 is tested for bit 23 as a hard error (abort) — it is in the response header/argument word, and its exact name is **not determined**. Dword 1 (0x178282A4) is byte-swapped and treated as the SD R1 card status | 0x4029F22C / 0x4029F244 (pair), 0x402A1FDC/0x402A1FF4, 0x402A2544 (0xB0) |
| 0xC0 | 0x178282C0 | 32 | RMW | UHS-II Software Reset. **Bit 1 is self-clearing**: 0x402A0E3C sets up a wait that spins for up to 250 ms while bit 1 reads 1. 0x4029B764 reads it inside the interrupt wait loop and skips status collection while the reset is in progress | 0x4029B764, 0x402A0E3C, 0x402A2588 |
| 0xC4 | 0x178282C4 | 32 | R, W1C | UHS-II Error Interrupt Status. 0x402A3AF8 writes back the bits it has handled (write-1-to-clear) and, **if bit 15 is set, reads the ADMA Error Status at 0x54 and the ADMA address at 0x58** — so bit 15 is the ADMA error. Bits 16 and 17 are timeout-class errors (always added to the error mask) | 0x402A1920, 0x402A3B18 |
| 0xC8 | 0x178282C8 | 32 | RMW | UHS-II Error Interrupt Status Enable. Armed by 0x402A0C50; cleared with `&= 0xFFFD7E60` (i.e. bits 0,1,2,3,4,7,8,15,17) or `&= 0xFFFCFF40` (bits 0–5,7,16,17) | 0x402A0C50 region, 0x4029F2A4 |
| 0xCC | 0x178282CC | 32 | RMW | UHS-II Error Interrupt Signal Enable. Same bit sets; armed with `\|= 0x0002819B` (mask built at 0x4029ECE4 + 0x4029ED08) | 0x4029ECE4, 0x402A0CAC, 0x402A3AF8 |
| 0x100 | 0x17828300 | 32 | R/W | Vendor. Offset matches the published `F_SDH30_AHB_CONFIG`. Role not determined | 0x4029CB90 |
| 0x104 | 0x17828304 | 32 | R | Vendor **strap**: bit 6 selects 0x4441 vs 0x4041 for lower-page register 0x94 (0x402A2D14). The firmware never writes it | 0x4029CC8C, 0x402A2FBC, 0x402A3030 |
| 0x114 | 0x17828314 | 32 | R/W | Vendor. Offset matches the published `F_SDH30_IO_CONTROL2`. Role not determined | 0x4029C9EC |
| 0x118 | 0x17828318 | 32 | R/W | Vendor. Role not determined | 0x4029CAB0 |

---

## 6. State machines — what the model has to answer

Each entry is: the write that starts it, the register and bit that is
polled, the value waited for, and the timeout the firmware allows.

### 6.1 Internal clock stable (both files)

```
write  Clock Control bit 0 = 1          0x4028EE34 (UHS2)   0x4028D784 (SDIO)
poll   Clock Control bit 1 == 1         0x4028EE68          0x4028D7AC
budget 10 ms  (sub_402A3D84 arg = 0xA)
```
A second variant at 0x4028FADC sets bit 0 and then polls **bit 0** itself
for 1 with a 1500 ms budget. Both exist in the image.

### 6.2 Command Inhibit before every command

```
write  Clock Control bit 2 = 1 (SD clock enable)
poll   Present State bit 0 == 0
retry  up to 9 attempts, then give up
```
Present in every UHS-II command function: 0x402A1E90, 0x4029EC34,
0x4029F0D0, 0x4029F404, and 30 more.

### 6.3 UHS-II link bring-up (0x4028ECD4) — the whole sequence

```
 0x4028ED2C  SDIO vendor 0x200  = 0 ; delay ; = 0x10000 ; delay
 0x4028EE10  F_SDH40 0x3C      |= bit 24         UHS-II Interface Enable
 0x4028EE18  lower page 0x78    = 1
 0x4028EE34  F_SDH40 0x2C      |= bit 0          internal clock enable
 0x4028EE68  poll 0x2C bit 1 == 1               internal clock stable, 10 ms
 0x4028EE9C  read F_SDH40 0x44, require bit 3    UHS-II Supported
             -> if clear, return failure and do nothing else
 0x4028EECC  F_SDH40 0x28 Power Control = 0x0F   VDD1 on, 3.3 V
 0x4028EEF8  F_SDH40 0x28     |= 0xB000          VDD2 on, 1.8 V
 0x4028EF18  F_SDH40 0x3C: UHS_MODE_SELECT = 7, Version 4 mode on
 0x4028EF40  F_SDH40 0x2C     |= bit 2           SD clock enable
 0x4028EF4C  read F_SDH40 0x24 bit 31            UHS-II interface detection
   bit 31 set:
 0x4028F0B8    poll 0x24 bit 30 == 1             lane synchronization, 250 ms
               then record "UHS-II active" and return success
   bit 31 clear:
 0x4028EF64    lower page 0x94 = 0, = 0x4050, |= 1
 0x4028EFA8    poll lower page 0x60 bit 1 == 0   250 ms
 0x4028EFD4    lower page 0x78 = 0
 0x4028EFF4    F_SDH40 0x2C &= ~bit 2 ; &= ~bit 0
 0x4028F040    poll lower page 0x7C bit 0 == 1   250 ms
 0x4028F08C    F_SDH40 0x3C &= ~bit 24
               return failure (caller falls back to the SDIO path)
```

### 6.4 Execute Tuning (SDIO file)

```
write  0x3C bit 22 = 1                  ORR #0xC00000
poll   0x3C bit 22 == 0                 TBZ #0x16

address built at 0x4029427C and at 0x40297B94; both tests follow in-line
```
The controller is expected to clear the bit itself when tuning finishes.

### 6.5 Interrupt wait (0x4029B5FC) — the UHS-II completion engine

Every UHS-II command goes through this loop:

```
loop while  F_SDH40 0x28 & 0x1100 != 0            (either supply still on)
    if      F_SDH40 0xC0 & 2 == 0                 (no reset in progress)
        accumulate  F_SDH40 0x30                  normal interrupt status
        accumulate  F_SDH40 0xC4                  UHS-II error status
        if error accumulator & (0x0003_0000 | 0xBF or 0x813F)  -> fail
        if normal accumulator & wanted             -> success
    timeout -> fail
```
The `wanted` masks, and what each caller is waiting for:

| wanted | meaning | helper | callers |
|---|---|---|---|
| 0x01 | Command Complete | 0x402A0D98 | every command function |
| 0x02 | Transfer Complete | 0x402A1578, 0x402A189C | read/write completion |
| 0x10 | Buffer Write Ready | 0x402A21F0, 0x402A1D50 | PIO write, then 0x402A3324 |
| 0x20 | Buffer Read Ready | 0x402A13CC | PIO read, then 0x402A3670 |

Timeout budget is chosen by mask: 1000 ms if `wanted & 0x0A` in DMA mode,
2000 ms if `wanted & 0x32`, 10000 ms in one configured case, else 250 ms.

After each wait the helper clears its own bit in 0x34 and 0x38 and masks
the error enables in 0xC8/0xCC — so a model that never raises an interrupt
makes the firmware time out and unwind cleanly, which is a real firmware
path rather than a hang.

### 6.6 PIO data movement

```
write path 0x402A3324:  0x38 &= ~0x10 ; 0x30 = 0x10 ;
                        require 0x24 bit 10 ; then store words to 0x20
read path  0x402A3670:  0x38 &= ~0x20 ; 0x30 = 0x20 ;
                        require 0x24 bit 11 ; then load words from 0x20
```
Word count is `blocks * 128` dwords, i.e. a fixed 512-byte block. Both
paths handle a misaligned host buffer by shifting across word boundaries;
that is host-side only and says nothing about the device.
The SDIO file does the same at 0x40299688 / 0x40298B98.

---

## 7. Host Controller Version is *constrained*, not free

0x4028FF18 gates DMA selection on the version word:

```
ADMA2 path:  Capabilities bit 19 set  AND  (0x178200FC >> 24) == 1
ADMA1 path:  Capabilities bit 20 set  AND  (0x178200FC & 0xFF0000) == 0x10000
```

Byte 0xFF is the Vendor Version and byte 0xFE is the Specification Version.
So the firmware requires **Specification Version == 1 (SD Host Controller
2.00) and Vendor Version == 1** before it will use either ADMA mode. The
only value of the word that satisfies both tests is `0xZZZZ0101` in the
upper half, i.e. 0x01010000 with no slot interrupts pending. That is a
*derived* value, not a measured one — but it is the only one the firmware
accepts.

The UHS-II side's test is weaker: 0x4029B8C8 only requires
`0x178280FC >= 0x10000`, so any non-zero version satisfies it.

---

## 8. The rest of the band is not storage

The three other windows in 0x17800000–0x17900000 are driven by a code
region that shares nothing with the SD HAL (0x4028c000–0x402a4000). The
split is clean — not one function touches both:

* **0x17800000–0x17802FFF**, driven by 0x40c5cf9c–0x40c5e9a0. Example:
  0x40c5e230 writes 0x17800114 = 0x80000000, 0x17800130 = 0xFF,
  0x17800154 = 0xFF, 0x17800440 = 0x0001005F and routes two bits of
  0x17800814 into 0x1780043C. **Identified later: a Cadence NAND flash
  controller** (the block Linux's `cadence-nand-controller.c` drives) --
  CMD_REG0..3 at +0x000, CMD_STATUS at +0x014 with COMP/FAIL at bits 15/14,
  CTRL_STATUS INIT_COMP at +0x118 bit 9, COMMON_SET at +0x1008, PHY at
  +0x2000 -- on SPI 105, which the image's name table calls `EXS_NF`. It
  holds the firmware's own "ANAND" store, driven by task STSQNAND. It is
  storage after all, just not the card path. `hw/arm/nikon-z63-nand.h` has
  the evidence and the model.
* **0x17840000–0x17842840**, driven by 0x40c5ea9c–0x40c6023c. Example:
  0x40c5ea9c decodes 0x17840600 bits 6,7,15,16,17 into a small state code
  and writes 0x20000 back to clear one. The brief lists 0x17840058 and
  0x17840094 as part of the storage block; they are not — they belong here.
* **0x17880000**, driven by 0x40c717ec–0x40c7187c. 0x40C71848 is a
  table-indexed register writer (`*(0x17880000 + table[i]) = value`, up to
  0xA0 entries). The one absolute offset materialised in the image is
  **0x1788C110**, which is the DesignWare USB 3 `GCTL` offset — so this is
  almost certainly a USB 3 host, consistent with the
  `EXS_USB3_TYPE_C_CONTROLLER` entry two rows below the SD entries in the
  same interrupt-name table. Out of scope here.

These are deliberately **left unmapped** by the companion model. The
board's existing unmapped trap already stops with a PC, which is a better
starting point for them than a storage model pretending to own them.

---

## 9. What I could not determine

* **Whether the 0x17828000 page is the F_SDH30 standard register set or a
  separate PHY page** (§4). The evidence is split and the firmware never
  touches an offset that would settle it.
* **The meaning of lower-page bits** 0x60 bit 1, 0x7C bit 0, 0x78's enable,
  and the 0x94 configuration fields (0x4050 / 0x4440 / 0x4040 plus the bit-0
  strobe). I know the order they are driven in and the value each poll waits
  for; I do not know what they control.
* **The Capabilities values of either controller.** Only five bits of
  0x40 and one bit of 0x44 are ever read, and the firmware's behaviour tells
  me what it *wants*, not what the silicon *reports*. Nothing in the image
  contains a capabilities dump.
* **UHS-II Response dword 0 bit 23.** Treated as a hard error by every
  command function, but I cannot name it.
* **Present State bit 29** (`TBNZ #0x1D` at 0x402A2C38, polled until set
  before the SD clock is stopped). In the published standard that position
  is "In Dormant State", which would fit a controlled entry into dormancy,
  but the firmware's use of it was not traced far enough to confirm the name.
* **The UHS-II command-packet header and argument encodings.** The constants
  are 0x2A800010, 0x18800010, 0x19A00010, 0x56000010 in dword 0 with a
  common low half 0x0010. Driver-side protocol, not device-side behaviour,
  so the model does not need them — but they are not decoded here.
* **Vendor registers** 0x104, 0x108, 0x10C, 0x118, 0x1E0, 0x1E4, 0x200,
  0x204, 0x210, 0x224, 0x230, 0x250 of the SDIO file and 0x100, 0x114,
  0x118 of the F_SDH40 file: observed values and write order only.
* **Interrupt numbers.** The interrupt-name table gives eight names for this
  band but the image's binding of name to SPI was not traced, so the model
  wires no IRQ.
* **Whether a card is present at power-on**, obviously, is not a property of
  the firmware. The model declares an empty slot; see the header.

---

## 10. Where this contradicts the brief

1. **`sdhci@0x17830000` is not in this component.** There is no flattened
   device tree anywhere in `eg2010_0200i1.bi` (no `d00dfeed` magic, no
   `sdhci` or `mmc@` string), and no code in the image references
   0x17830000 at all. That node must come from the Linux-side tree. The
   RTOS drives 0x17820000 and 0x17828000/0x17828200.
2. **"1928 code sites" is about 3× too high.** The real count is **631
   address materialisations across 124 distinct addresses**. The inflation
   is an artefact: these addresses are built with the four-instruction
   64-bit form

   ```
   MOV  X21, #0x8224
   MOVK X21, #0x1782, LSL#16     <- value is already 0x17828224 here
   MOVK X21, #0, LSL#32          <- and here
   MOVK X21, #0, LSL#48          <- and here
   ```

   so a scan that samples the register after every MOVK counts each
   materialisation three times. 631 × 3 ≈ 1893, which is where 1928 comes
   from. The *ranking* is unaffected — this is still by far the
   most-referenced unmodelled block.
3. **The "0x17828000 file" offsets in the brief are really two files.**
   0x220–0x2CC are offsets 0x20–0xCC of an SD-standard register set based
   at **0x17828200**, which is what makes them interpretable at all. Read
   as raw offsets from 0x17828000 they decode as nothing.
4. **0x17840000 is not part of this block** (§8).
5. The brief lists `0x17820000 +0x124` and `+0x200`; both are real, but
   `+0x200` is also touched by the *UHS-II* entry path (0x4028ED2C), which
   is the only place the two controllers' register files are driven from one
   function.
