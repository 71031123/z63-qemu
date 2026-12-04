# The HDMI transmitter at 0x15496000 – 0x15498FFF

(In the SoC's own physical-region table this address lies inside the
aperture it calls `ISP_APB`, 0x15000000 – 0x15800000 — see §1.6, which
explains why that is an aperture name and not a block name.)

Source: `analysis/Z6III_0200/extracted/components/eg2010_0200i1.bi`,
sha256 `736ceaacdd63dc233e51d68beb85378242788e2467773e762b038b2f41c47fda`.
All firmware addresses are VAs in that image's text segment
(0x40168000 – 0x4184640C); file offset = VA − 0x40160000. `.data` VAs
(0xA028xxxxx) map to file offset 0x5099000 + (VA − 0xA02808000).

Every statement is followed by the address that establishes it. Where
something is an inference it says so. Where it could not be determined it
says that instead of guessing.

This continues `docs/display-registers.md` §5, which enumerated the block's
399 registers and deliberately refused to model it because it could not name
it. The name is established below. The offset census in that document is
correct and is reproduced here with reachability added; its two structural
conclusions that turned out to be wrong are corrected in §8.

---

## 1. What the block is

**It is the HDMI transmitter — the source side: its DDC/E-DDC master, its
packet (InfoFrame) generator, its video/audio front end and a PHY page.**

The identification is protocol-level, not shape-level. Four independent
proofs:

### 1.1 The firmware drives the HDMI SCDC over this block's I2C master

`0x15497A80` is written by `0x402B7034` as

```
0x15497A80 = (cmd << 24) | ((len - 1) << 16) | addr16
```

from an 8-byte descriptor `{u32 cmd; u16 addr16; u16 len}`. `addr16` is
`slave | (offset << 8)`. The firmware's static request table at `.data`
**0xA0280FDF8**, 19 entries of `{u32 op; u8 slave; u8 offset; u16 len; void *buf}`
on a 0x10 stride, is consumed by `0x402C36CC` and reads:

| .data | op | slave | offset | len | HDMI 2.0/2.1 SCDC register |
|---|---|---|---|---|---|
| 0xA0280FDF8 | 0 rd | **0xA8** | 0x01 | 1 | Sink Version |
| 0xA0280FE08 | 1 wr | 0xA8 | 0x02 | 1 | Source Version |
| 0xA0280FE18 | 1 wr | 0xA8 | 0x20 | 1 | TMDS_Config |
| 0xA0280FE28 | 1 wr | 0xA8 | 0x20 | 1 | TMDS_Config |
| 0xA0280FE38 | 0 rd | 0xA8 | 0x21 | 1 | Scrambler_Status |
| 0xA0280FE48 | 1 wr | 0xA8 | 0x30 | 1 | Config_0 |
| 0xA0280FE58 | 0 rd | 0xA8 | 0x40 | 1 | Status_Flags_0 |
| 0xA0280FE68 | 1 wr | 0xA8 | 0x31 | 1 | Config_1 |
| 0xA0280FE78 | 0 rd | 0xA8 | 0x10 | 1 | Update_0 |
| 0xA0280FE88 | 0 rd | 0xA8 | 0x41 | 2 | Status_Flags_1/2 |
| 0xA0280FE98 | 0 rd | 0xA8 | 0x35 | 1 | — |
| 0xA0280FEA8/B8/C8/E8/F08/F18 | 1 wr | 0xA8 | 0x10 | 1 | Update_0 (flag clears) |
| 0xA0280FED8 | 0 rd | 0xA8 | 0x59 | 2 | — |
| 0xA0280FEF8 | 0 rd | 0xA8 | 0x50 | **9** | CED block 0x50–0x58 |

`0xA8` is the HDMI DDC slave address of the **SCDC**, and 0x01/0x02/0x10/
0x20/0x21/0x30/0x31/0x40/0x41/0x50..0x58 is the SCDC register map verbatim,
including the 9-byte character-error-detection block at 0x50. Nothing else
uses that address with those offsets. The driver *writes* Source Version
(0x02) and TMDS_Config (0x20) and *reads* Sink Version (0x01), so this is
the **source**, not a sink.

The wrappers confirm the semantics: `0x402C3CC8` reads SCDC 0x41 as two
bytes and splits them into four 4-bit nibbles (one per lane); `0x402C3D48`,
`0x402C3D7C`, `0x402C3DB0`, `0x402C3E04`, `0x402C3E5C`, `0x402C3EB0` each
write a single bit (8, 0x20, 0x10, 0x40, 2, 1) to SCDC Update_0.

### 1.2 The payload window is two EDID blocks, read with E-DDC segment addressing

`0x402C1940` reads EDID block *n*:

```
0x402c19a4  LSL W8, W20, #7     ; offset  = (n << 7) & 0xff   -> addr16[15:8]
0x402c19a8  LSR W9, W20, #1     ; segment = n >> 1            -> addr16[7:0]
0x402c19b8  STRH #0x80          ; length  = 128
0x402c39d4  MOV W8, #2          ; op = 2  -> command byte 0x48
```

Segment = block/2, offset = 0x00 or 0x80, 128 bytes: that is E-DDC
(VESA Enhanced DDC) segmented EDID addressing, and command 0x48 is the
dedicated segmented-read opcode — which is why op 2 exists separately from
the plain "slave + offset" read op 0. The read-back window at `0x15497C00`
is 256 bytes (`0x402B706C`), i.e. two EDID blocks, and its two size
thresholds are 5 and 0x81 — it copies 4 bytes, then up to 128, then up to
256.

### 1.3 The 0x20-stride slots are HDMI packet slots

Every slot writer has the same first word (`0x402B81D0`, `0x402B82F4`,
`0x402B841C`, `0x402B84DC`, `0x402B8578`, `0x402B8660`, `0x402B8740`,
`0x402B8820`, `0x402B8900`, `0x402B89E0`, `0x402B8AEC`, `0x402B8CBC`,
`0x402B8D1C`, `0x402B8D94`):

```
slot+0x00 = (hdr[0] << 16) | (hdr[1] << 8) | hdr[2]     (mask 0xFF000000 kept)
```

and these generated setters take their struct fields most-significant-first
(see `0x402B7548`, which writes `a2[0]`→bit 6 down to `a2[6]`→bit 0). So the
word is **HB0 at [7:0], HB1 at [15:8], HB2 at [23:16]** and the struct is
`{length, version, type, …}` — the three HDMI packet header bytes, with HB2
(= length) used by the driver to size the body copy.

The body is 28 bytes at `slot+0x04 .. slot+0x1F`, written little-endian
byte-by-byte by the packer `0x402B730C`: its main loop at `0x402B73FC`–
`0x402B743C` stores byte *k* of each word with `STRB W13,[X0+word*4+k]` for
k = 0..3, i.e. byte *i* of the stream lands at bits 8*i*+7:8*i*, and its
`a4 = 1/2/3` entry cases at `0x402B7354`, `0x402B7348` and `0x402B73A8`
agree. **3 header bytes + 28 body bytes is exactly the HDMI packet:
four subpackets of seven bytes.** `0x402B8D94` writes a full one — header to
`0x15497840`, then 28 bytes to `0x15497844..0x1549785F`.

`0x402B8660` is the clincher for the byte lane: it writes PB1/PB2/PB3 to
bits [15:8]/[23:16]/[31:24] of `slot+0x04`, copies `length-3` further bytes
from `slot+0x08`, and **never writes bits [7:0] of `slot+0x04`** — PB0, the
InfoFrame checksum, which the hardware computes.

### 1.4 The service objects are named for HDMI

`0x402C3EE4` creates the block's RTOS objects with the names
`DisSvH00`…`DisSvH10` (rodata 0x41876898…0x418768F2). The display
controller's own objects are `DisSvD00`/`DisSvD01` (0x41876886), and the
image also has `DisSvF00`, `DisSvO00`, `DisSvT00..13`, `DisSvV00`. "DisSv" +
one letter per display sub-service; this block owns the "H" set.

### 1.5 Confidence

**Conclusive for "HDMI transmitter".** §1.1 alone cannot be anything else.

### 1.6 What it is *not*, and what the address space says

- **Not the Synopsys DesignWare HDMI TX register map.** The SoC interrupt
  table (rodata 0x41847000, entry 70) has `DISP_DWCH`, and the DSI host next
  door *is* a DesignWare part, so DWC HDMI was the obvious guess. It is
  wrong for this map: DWC HDMI has four separate byte registers
  DESIGN_ID/REVISION_ID/PRODUCT_ID0/PRODUCT_ID1 at 0x0000–0x0003 and its
  frame composer at 0x1000+, while this block has **one packed id word** at
  +0x000 (`0x402B6D14` splits it into a byte [23:16] and a halfword [15:0])
  and fits entirely in three pages of 32-bit registers. Neither a 1-byte nor
  a 4-byte DWC stride lands its registers here. If `DISP_DWCH` names a
  DesignWare HDMI, it is not this address.
- **It is inside `ISP_APB`.** The SoC's own physical-region table at `.data`
  0xA02BD2380 (29 entries, 0x28 stride, name pointers into the blob at
  0xA02BD29A8) calls 0x15000000–0x15800000 `ISP_APB` — I re-decoded it
  independently and entry 10 is exactly that. That is an **aperture name,
  not a block name**: the same 8 MB window also holds the two DISP units at
  0x15480000/0x15484000, the DesignWare MIPI DSI host at 0x1548D000 and the
  three main DMA banks at 0x155C0000/0x15600000/0x15680000, none of which is
  an ISP. So the region table does not name this block and does not bear on
  §1.1–§1.4. The doc records it because it is a fact: **this transmitter is
  reached over the ISP APB bus.**
- Which SoC interrupt line it raises (`DISP_DWCH` = SPI 70, `HDMI_MASTER` =
  SPI 71, `HDMI_CEC` = SPI 72) **is not established** — see §5.3.
- No HDMI-naming string exists anywhere in the image: the only hits for
  `HDMI`/`DWC`/`SCDC`/`EDID`/`TMDS`/`HDCP` outside the interrupt table are
  UI text and `DSID_Setting_HdmiExternalRecordingControl` (0x4426A554).

---

## 2. Shape, and which registers this firmware can actually reach

One driver, **0x402B6D14 – 0x402BB100**, 204 functions, almost all generated
one-register accessors. **399 distinct 32-bit registers** (37 in 0x15496000,
343 in 0x15497000, 19 in 0x15498000) are named by an immediate; the
walking-pointer loops add 127 more words (the slot bodies and the DDC
payload window) for **526 words** in all.

Access is uniformly 32-bit: every MMIO instruction in the driver is
`LDR Wn` / `STR Wn`. The byte addresses Hex-Rays prints — `MEMORY[0x1549701F]`,
`MEMORY[0x15497095]`, `MEMORY[0x15497812]`, `MEMORY[0x15497A85]`,
`MEMORY[0x15497402]` — are sub-fields of one word; `0x402B7458` is the clear
case (`LDR W8,[X8]; UBFX W0,W8,#8,#8`). They are not registers.

**114 of the 204 accessors have no caller anywhere in the image** (no code
xref, and no data xref either — nothing in text, rodata or .data holds a
pointer into the driver, checked by byte search). So **279 of the 399
registers are unreachable in this firmware build** and only **120 are
reachable**. The reachable set is listed in §6 and is what the model is
tuned for; the rest are whitelisted too (reads of them would otherwise be
invented), but the doc flags them so a stop on one is recognised as either a
new firmware path or a wrong reachability call.

### Page roles

| page | what it holds |
|---|---|
| 0x15496000 | 37 registers, write-mostly. Small bitfield groups plus a byte-swapped 32-bit word at +0x08C and two 10/9-word blocks at +0x2B0 and +0x2D8. **Not identified** beyond "configuration". |
| 0x15497000 | the transmitter proper: id, control, interrupt status/enable, video and audio timing, 18 packet slots, the DDC master, the 256-byte DDC payload window. |
| 0x15498000 | 19 registers: 16 single bits + a 5×4-bit lane group + 21 six-bit coefficients at +0x028..+0x058 and three read-only status words. **Shape of a PHY page** (lane count, drive/equaliser coefficients, lock status) — an inference, and entirely unreachable in this build. |

---

## 3. The DDC / E-DDC master — fully reversed

This is the one register file with a real state machine and the one the
model implements properly.

### 3.1 Registers

| off (abs) | dir | what the driver does | firmware address |
|---|---|---|---|
| `0x15497A80` | W, R[31:24] | `(cmd<<24) | ((len-1)<<16) | addr16`. `addr16` = `slave | offset<<8` for cmd 0x40/0x44; = `segment | offset<<8` for cmd 0x48. `len` 1..256. The store is preceded by `LDR WZR,[X8]` — a discarded read, i.e. a pure write. | write `0x402B7034`; read `0x402B7010` |
| `0x15497A84` | R | `[7:0]` transfer state — the client treats **1 as busy**; `[15:8]` result code, 0 = OK, 0x20 and 0x40 are the two failures the client handles. | `0x402B7474` (`AND W0,W8,#0xFF`), `0x402B7458` (`UBFX W0,W8,#8,#8`) |
| `0x15497A88` | RMW[7:0] | the literal **0xF9** is written to bits [7:0], and only as part of recovery from result 0x20. Meaning **not determined**; the bit pattern 0b11111001 is consistent with clearing six error flags but nothing establishes that. | `0x402B7490` |
| `0x15497A9C` | RMW[2],[1:0] | `(cfg0&1)<<2 | (cfg1&3)`. The config is the constant pair at rodata **0x4184D320** = `{0, 1}`, so the firmware always writes **bit 2 = 0, bits [1:0] = 1**; for op 2 (segmented EDID read) the first word is zeroed first, which changes nothing. Meaning not determined. | `0x402B6FE4`, caller `0x402C37B0`, constant load `0x402C3714` |
| `0x154970D0` | RMW[31:28],[27:24] | two 4-bit fields, written immediately before every EDID block read from two bytes in `.data` (0xA02F9151C, 0xA02F91520 — both in BSS, no initialiser in the image, so the values are **not recoverable**). Shape of a DDC clock divider; an inference. | `0x402B6FB8`, caller `0x402C1998` |
| `0x15497C00` – `0x15497CFC` | RW | 256-byte payload window, 64 words. Filled for a write by the walking-pointer loop at `0x402B72D4` (`v8 = 0x15497C00; *(_DWORD*)v8 = …; v8 += 4`), read back for a read at `0x402B706C`. | `0x402B7284`, `0x402B706C` |

### 3.2 The command byte

| cmd | op | what | established by |
|---|---|---|---|
| 0x40 | 0 | read `len` bytes from `slave`, register `offset` | `0x402C3744` |
| 0x44 | 1 | write `len` bytes (payload already in the window) | `0x402C3770`, fill at `0x402C3768` |
| 0x48 | 2 | **E-DDC segmented read**: `[7:0]` is the segment pointer, `[15:8]` the offset; the slave is implicit | `0x402C377C`, caller `0x402C19BC` |
| 0x49 | 3 | recovery issued after result **0x40** | `0x402C378C`, `0x402C3800` |
| 0x4A | 4 | recovery issued after result **0x20**, preceded by the 0xF9 write to 0x15497A88 | `0x402C3794`, `0x402C3818` |

Bit 6 of the command byte is set in all five, i.e. it is the go/enable bit;
bit 2 distinguishes write from read; bit 3 with bits 1:0 selects the
segmented read and the two recoveries. Reading that as a bit layout is an
inference — only the five literal values are measured.

### 3.3 The state machine the model must answer

Transcribed from `0x402C3870` (the start-and-wait routine) and
`0x402C36CC`/`0x402C392C`:

```
0x402c389c  w = DDC_STAT[7:0]                   ; 0x15497A84 & 0xff
0x402c38a0  if (w == 1) {                       ; BUSY
0x402c38ac      for (i = 0; i <= 0xC8; i++) {   ; at most 201 iterations
0x402c38c0          delay(1 ms)
0x402c38c8          if (DDC_STAT[7:0] != 1) break
0x402c3914      }  if still busy: return false
            }
0x402c38ec  clr_flg(DisSvD01 flag, ~1)
0x402c38f8  DDC_CMD = (cmd<<24)|((len-1)<<16)|addr16   ; start
0x402c390c  twai_flg(flag, 1, TWF_ANDW, &ptn, 1000)    ; W3 = 0x3E8 = 1000 ms
            return (twai_flg == E_OK)
```

then

```
0x402c37c4  r = DDC_STAT[15:8]
            r == 0x40 -> 0x402C392C(1, desc): re-issue with cmd 0x49
            r == 0x20 -> 0x402C392C(0, desc): write 0xF9 to 0x15497A88,
                                               re-issue with cmd 0x4A
            r == 0    -> success; if op is 0 or 2, read the payload window
            else      -> fail
```

So the three things a model has to get right are:

1. **The command byte must read back 0 once the transfer is over.**
   `0x402B7010` is `LDR W8,[0x15497A80]; LSR W8,W8,#0x18; CMP W8,#0; CSET` —
   "idle iff bits [31:24] are zero". (That getter has no caller in this
   build, so the requirement is established by the register's documented
   meaning rather than by a live call; the model honours it anyway because
   it costs nothing.)
2. **`0x15497A84[7:0]` must not be 1 when a transfer is started**, or the
   client burns 201 ms and returns failure without ever writing the command.
3. **Something must set the completion event flag within 1000 ms**, or every
   transfer fails. §5.3 says what that something is and why the model does
   not provide it.

### 3.4 Replay against the model

The three firmware routines above — `0x402C36CC`, `0x402C3870`,
`0x402C392C` — plus the payload stage/fetch (`0x402B7284`, `0x402B706C`) and
the four register accessors (`0x402B7010`, `0x402B7034`, `0x402B7458`,
`0x402B7474`) were transcribed instruction by instruction and run against
the model's actual read/write handlers, with the real descriptors from
`.data` (SCDC write of Source Version, SCDC read of Sink Version, EDID block
0 via op 2) and with the firmware's own branch structure. Results:

- *idle pre-check*: after reset `0x15497A84` reads 0, so `0x402C38A0` sees
  `!= 1` and the 201-iteration loop runs **0 times**; it also runs 0 times on
  every subsequent transfer, because the model finishes inside the store and
  leaves state `[7:0] = 0`. ✔
- *go bit*: `0x15497A80[31:24]` reads **0** after the transfer, so
  `0x402B7010` reports idle. ✔
- *as shipped (no interrupt, §5.3)*: `0x402C390C`'s `twai_flg` times out
  after 1000 ms, `0x402C37BC` branches to `0x402C37F8`, and `0x402C36CC`
  returns 0 — **without** reading the result code or the payload. So the
  result code below only matters once the interrupt is wired. ✔
- *with the interrupt hypothetically wired*: result 0x40 sends the client to
  `0x402C3800`, which issues command 0x49, gets 0x40 again, restores the
  original command, gets 0x40 again, and `0x402C392C` returns false, so
  `0x402C36CC` returns 0. "No device", in finite time, with the caller's
  buffer untouched. ✔
- *result 0 instead*: `0x402C392C` would return true and `0x402C36CC` would
  copy 256 bytes out of the payload window and call them an EDID. That is
  why the model does not answer 0.
- *write path*: the staged payload is still in the window after a failed
  write, as it must be — nothing consumed it. ✔
- *0x402D0434*: writing 1s into `0x15497010[15:8]` through `0x402B8174` and
  then reading them back makes the 501-iteration loop run **once**. ✔
- *refusals*: a read of the hole at 0x15497818, a read of 0x15496000 (not in
  the census) and a write to the read-only id at 0x15497000 each stop with
  the address and the PC rather than returning or storing anything. ✔

The replay found two real errors in an earlier draft of the model: the
command word was being stored verbatim, leaving `0x15497A80[31:24]`
non-zero, which contradicts `0x402B7010`; and the payload window still held
the *previous* transfer's bytes after a failed read, so a failed EDID read
would have handed the firmware the body of the last SCDC write. Both are
fixed. The harness is not part of the tree.

---

## 4. Interrupt status and enable — reversed

### 4.1 The two pairs

| register | role | established by |
|---|---|---|
| `0x15497600` + `0x15497610[3:0]` | **enable / mask**, read-modify-write | every bit has a matching set (`|=`) and clear (`&= ~`) accessor: bits 17,18,19,20,21,24–31 at `0x402B7A74`…`0x402B7EB4`, and `0x15497610` bits 3,2,1,0 at `0x402B7B54`/`0x402B7B74`/`0x402B7B94`/`0x402B7BB4` vs `0x402B7DB4`/`0x402B7DD4`/`0x402B7DF4`/`0x402B7E14` |
| `0x15497604[7:0]` + `0x15497610[11:8]` | **status, write-1 does not stick** | set-only accessors `0x402B7F34` (`|=0x80`), `0x402B7F74` (0x40), `0x402B7F94` (0x20), `0x402B7FD4` (0x10), `0x402B7FF4` (8), `0x402B8034` (4), `0x402B8054` (2), `0x402B80F4` (1); `0x402B8074`/`0x402B8094`/`0x402B80B4`/`0x402B80D4` for 0x800/0x400/0x200/0x100; read back by `0x402BA458` |
| `0x15497010[15:8]` | **status, write-1 clears — proven** | see §4.2 |
| `0x15497090` / `0x15497094` | **status, read-and-write-back to clear** | `0x402BA2D8` reads both, scatters ~26 bits into a 104-byte struct, then writes the values it read straight back |
| `0x15497098` / `0x1549709C` | **enable / mask for 0x15497090/94** | `0x402B6D78` writes bit collections at exactly the bit positions `0x402BA2D8` reads: 0x15497098 mask 0xFF80F780 (bits 22:16, 11, 6:0), 0x1549709C mask 0xFF00FF1F (bits 23:16, 7:5) |
| `0x15497614` | plain RW, ten single-bit setters, bits 16–25 | `0x402BA95C`…`0x402BAB0C` |

### 4.2 The one proof, and the 501-ms loop the previous pass missed

`docs/display-registers.md` §5 says "no polling loop exists anywhere on
these three pages", having checked the 325 band functions. That is true of
the *driver*; it is **not true of the block**. The loops are one layer up,
in the HDMI service, spinning on driver getters:

```
sub_402D0434(a1):
  v12..v19 = { 1, a1!=3, a1!=3, 1, a1!=3, 1, a1!=3, 1 }
  sub_402B8174(&v12)        ; 0x15497010 = (0x15497010 & 0xFFFF00FF) | bits 15..8
  i = 0
  do {
      sub_402BA458(v11)     ; v11[0..7] = 0x15497010 bits 15,14,13,12,11,10,9,8
      delay(1 ms)
      if (i > 0x1F4) break  ; 501 iterations
      i++
  } while ((v11[0] | … | v11[7]) != 0)
```

It writes 1s into `0x15497010[15:8]` and then waits for those same bits to
read **0**. That settles the question `display-registers.md` left open:
**these are write-1-to-clear status bits, not enables.** The shift tables are
rodata 0x4184B460 = `{15,14,13,12}` and 0x4184B470 = `{11,10,9,8}`.

For `0x15497604[7:0]` and `0x15497610[11:8]` the same accessor shape is
present but no write-then-wait proof is: they are either W1C status or
self-clearing one-shot requests (two of them, `0x402B7F94` and `0x402B8054`,
are called right after a packet slot is filled — `0x402CFE00`→`0x402CFE08`
and `0x402CFE98`→`0x402CFEA0` — which reads like "send this packet"). **Both
readings produce the same observable behaviour — a 1 written to such a bit
must read back 0** — so one implementation covers both, and the model uses
it. Which of the two it physically is was not determined.

### 4.3 The other loop

`0x402C3870`, the DDC busy pre-check, at most 201 iterations of 1 ms (§3.3).

Those two are the only loops in the whole block's call graph: every getter
in the driver was listed, every caller of every getter was disassembled, and
every backward branch in those callers was checked against the call site.
Both loops are bounded, so **nothing in this block can hang the guest.**

---

## 5. What the model answers, and what it refuses

### 5.1 Plain register file

The 526 whitelisted words read back what was written. For the ~380
registers the driver touches with a read-modify-write that is not an
invented response — it is the only answer consistent with the instruction
stream. Unwritten words read 0, which is **not** a measured reset value;
no reset value anywhere in this block was measured.

### 5.2 Modelled behaviour (all traceable)

| what | behaviour | why |
|---|---|---|
| `0x15497A80` write with `[31:24] != 0` | run the transfer, then store the word with `[31:24] = 0` | `0x402B7010` |
| `0x15497A84` | `(state) | (result << 8)`; state is always 0 because transfers complete inside the store | `0x402B7474`, `0x402B7458`, `0x402C38A0`, `0x402C37C8` |
| DDC result | **0x40** — *declared stand-in.* 0x40 and 0x20 are the only two failure codes the client recognises (`0x402C37C8`, `0x402C37D0`); **which physical condition each one means is not established.** 0x40 is used because there is no HDMI sink in this machine and a sink-less DDC transfer must fail. As shipped the client never gets this far — it gives up at the 1000 ms event timeout first (§5.3) — so the value only matters once the interrupt is wired; it is set correctly now so that wiring the interrupt is a one-line change and not a second investigation. Change `Z63_HDMI_DDC_RESULT_NO_SINK` to 0 to make transfers "succeed". | §3.4 |
| failed read: payload window | zeroed — *declared choice.* Leaving the previous transfer's bytes there would hand the firmware a fake EDID; zeroing says "nothing came back". | §3.4 |
| `0x15497094` bit 6 | set on DDC completion | `0x402BA2D8` puts `(0x15497094 >> 6) & 1` at struct+96 and `(>> 5) & 1` at struct+100, and `0x402C34D4` sets the DDC completion event flag when either is 1. **Which of bits 6 and 5 is "done" and which is "error" is not established**; the model sets 6. |
| `0x15497010[15:8]`, `0x15497604[7:0]`, `0x15497610[11:8]`, `0x15497090`, `0x15497094` | a written 1 does not stick | §4.2 |
| `0x15497008[4:0]` | read-only status, reads 0; writes to those bits are dropped (every writer preserves them: `0x402B763C` writes with mask 0xFFFF3CFF, `0x402B8D1C` with 0xFFFFBFFF, `0x402BA5C0` does `|= 0x2000`) | bit 3 is the cable-present input the HDMI service debounces at `0x402C13E4`; 0 = no sink. See §5.4. |

### 5.3 Refused: the interrupt

`0x402B6BE8` is the status-dispatch routine: it calls `0x402BA2D8`
(read-and-clear `0x15497090`/`0x15497094`) and hands the resulting 104-byte
struct to `MEMORY[0xA028084B0](103, …)`, and that callback chain reaches
`0x402C34D4`, which sets the DDC completion flag. **`0x402B6BE8` has no code
xref and no pointer to it exists anywhere in the image** (byte-searched as
4- and 8-byte LE in text, rodata and .data), so it is installed through a
table built at run time that I could not locate, and **the SoC interrupt
line this block raises is not established.** The candidates from rodata
0x41847000 are SPI 70 `DISP_DWCH`, 71 `HDMI_MASTER`, 72 `HDMI_CEC`; the
board already uses this table's index as its SPI number (SPI 173 UART_0_RX,
176 UART_0_TX, `Z63_GIC_SPI` in `hw/arm/nikon-z63.c`), so wiring is a
one-liner once the number is known.

Consequence, stated plainly: **the model raises no interrupt, so every DDC
transfer costs the guest the firmware's full 1000 ms `twai_flg` timeout and
then reports failure.** It cannot hang. The header has the single place to
add the IRQ if the number is ever established.

### 5.4 Not a problem in practice

The HPD branch that reads `0x15497008` bit 3 is **dead on this product**.
`0x402C13E4` reads cable presence from `0x15497008` bit 3 only when
`MEMORY[0xA0280FDF0] != 1`; that word is 1 in `.data` (file offset
0x50A0DF0) and **nothing in the image writes it** (searched every
instruction that materialises it). So the live path takes
`sub_40C15BFC(MEMORY[0xA02F91370])` — another driver, presumably a GPIO —
and this block's HPD bit is never consulted. Therefore **no register in this
block is a hardware input that gates the firmware's progress**, which is why
a plain register file plus the DDC engine is enough.

### 5.5 Read-only registers the model answers with 0, labelled

All of these are read only by accessors with no caller in this build, so
nothing can observe the answer; 0 is a labelled stand-in, not a measurement.

| register | what the firmware does with it | reader |
|---|---|---|
| `0x15497000` | one word split into byte [23:16] and halfword [15:0] into a struct — a packed id/revision. Never compared. | `0x402B6D14` (no caller) |
| `0x15497400`–`0x15497410` | 14-bit + 13-bit at 0x400, 9-bit + 16-bit at 0x404, 14-bit + 13-bit at 0x408, 11-bit + byte [23:16] at 0x40C, three single bits at 0x410, into a struct. Two 14/13-bit pairs look like live H/V position but **nothing confirms that**. | `0x402B7598` (no caller) |
| `0x154974A0` / `0x154974A4` | assembled into one 56-bit value (`A0 | (A4 & 0xFFFFFF) << 32`). 56 bits = one HDMI subpacket, but that is a guess; **not determined.** | `0x402BAB5C` (no caller) |
| `0x15498014` | bits 25, 24, bytes [23:16] and [15:8], nibbles [7:4] and [3:0] into a struct | `0x402BADF0` (no caller) |
| `0x15498020` | bits 0, 1, 2 | `0x402BAF28` (no caller) |
| `0x15498024` | bits 11, 12, 13, 15 | `0x402BAF5C` (no caller) |

### 5.6 Refused outright

Any offset in 0x15496000–0x15498FFF that is not in the whitelist, and any
access that is not an aligned 32-bit one, stops the VM with the offending
address and PC. That includes the large holes: 0x15496000: 0x000–0x06C, 0x074–0x088, 0x098–0x0AC, 0x0B4–0x13C,
0x144–0x14C, 0x154–0x21C, 0x224–0x240, 0x248–0x24C, 0x254–0x260,
0x26C–0x278, 0x284–0x290, 0x29C–0x2A8, 0x300–0xFFC.
0x15497000: 0x014, 0x01C, 0x024–0x04C, 0x060–0x08C, 0x0A0–0x0CC,
0x0D4–0x11C, 0x134–0x13C, 0x14C, 0x1DC–0x21C, 0x300–0x31C, 0x414–0x41C,
0x430–0x438, 0x458–0x45C, 0x464–0x49C, 0x4B8–0x5FC, 0x608–0x60C,
0x618–0x61C, 0x6C0–0x71C, 0x7E0–0x80C, 0x818, 0x8C0–0x8DC, 0x900–0x91C,
0x940–0x944, 0x94C–0xA7C, 0xA8C–0xA98, 0xAA0–0xB1C, 0xD00–0xFFC.
0x15498000: 0x018–0x01C, 0x050–0x054, 0x05C–0xFFC.
The driver names addresses only through `MOVZ`/`MOVK` immediates — no code
in it computes a runtime offset into these pages (unlike the display
complex, where `0x402B64BC` does) — so the whitelist is complete for this
firmware and a stop is a genuine lead.

---

## 6. The reachable register map

120 registers, every one with the accessor that establishes it. "Reachable"
means the accessor has at least one caller in the image.

### 6.1 Page 0x15496000 (8 reachable of 37)

| off | dir | fields | accessor |
|---|---|---|---|
| 0x070 | RMW | [1:0] | `0x402BA8AC` |
| 0x08C | W | whole word, **byte-swapped** (`_byteswap_ulong`) | `0x402B74B4` |
| 0x0B0 | RMW | [3:0] | `0x402B7528` |
| 0x140 | RMW | bits 6..0 (MSB-first from a 7-element struct), and bits 17, 12, 11, 10, 9 | `0x402B7548`, `0x402BA81C` |
| 0x150 | RMW | four 5-bit fields at [4:0], [12:8], [20:16], [28:24] | `0x402B74F0` |
| 0x220 | RMW | bits 9, 8 | `0x402B9D98`, `0x402B9DC4` |
| 0x244 | RMW | bits 7, 6, 5, 4 | `0x402BA268` |
| 0x2FC | RMW | four 2-bit fields [7:6],[5:4],[3:2],[1:0]; bits 10, 9, 8 | `0x402B9FF8`, `0x402BA8CC`, `0x402BA8FC`, `0x402BA92C` |

### 6.2 Page 0x15497000 — control and status

| off | dir | fields | accessor |
|---|---|---|---|
| 0x000 | R | packed id, [23:16] + [15:0] | `0x402B6D14` (unreachable) |
| 0x004 | RMW | bit 8, bit 14, bit 15, and eight more single bits | `0x402B6D38`, `0x402B6F58`, `0x402BA86C`, `0x402B91BC`… |
| 0x008 | RMW + R | writable: [15:14], [9:8], bit 13. **Read-only [4:0]**: bit 3 is cable-present (§5.4), bit 4 and bits [2:0] read by unreachable getters | `0x402B763C`, `0x402B8D1C`, `0x402BA5C0`; reads `0x402B6F78`, `0x402B6F98`, `0x402BA5E0` |
| 0x00C | RMW | bit 26, [17:16], [19:18] | `0x402B763C` |
| 0x010 | RMW + W1C | **[15:8] write-1-to-clear status** (§4.2); bits 25, 17 plain RMW; bits 14,13,12,11,10,8 individually cleared | `0x402B8174`, `0x402B7A40`, `0x402B7F54`… |
| 0x018 | RMW | bit 0; bits 25, 24 | `0x402B9FD8`, `0x402BA614` |
| 0x020 | RMW | bit 0; bits 6,5,4; bits 3,2,1; bit 22 | `0x402B6D58`, `0x402BA664`, `0x402B9140`, `0x402BA2A0` |
| 0x090 / 0x094 | status, cleared by write-back | see §4.1; **bit 6 of 0x094 is DDC completion** (§5.2) | `0x402BA2D8`, `0x402B6E8C` |
| 0x098 / 0x09C | RMW | enable masks for 0x090/0x094 | `0x402B6D78` |
| 0x0D0 | RMW | [31:28], [27:24] — written before every EDID read | `0x402B6FB8` |

### 6.3 Page 0x15497000 — video/audio front end

| off | dir | fields | accessor |
|---|---|---|---|
| 0x420 | RMW | [31:16], bit 15, [13:11], bit 7, then `− 0x20000` | `0x402B763C` |
| 0x424 | W | `(u16)(f+1) | (u16)g << 16`, then `− 0x10000` | `0x402B763C` |
| 0x428 | RMW | [15:0] = value − 1 | `0x402B763C` |
| 0x42C | RMW | bits 31, 30, 28, 26, 25, 24 | `0x402B763C` |
| 0x43C | RMW | bits [31:30]; and [29:28],[27:24],[23:16],[15:8],[7:0] | `0x402B7794`, `0x402B9178` |
| 0x440 | RMW | [31:24] = value − 1 | `0x402B7794` |
| 0x444 | RMW | [31:24], [19:8], [7:0], all "− 1" | `0x402B7794` |
| 0x448 | RMW | [31:24] = value − 1, [19:0] | `0x402B7794` |
| 0x44C | RMW | [10:0] | `0x402B7794` |
| 0x450 | RMW | [18:16], [14:8] | `0x402B763C` |
| 0x454 | RMW | [7:0] | `0x402B763C`, `0x402BA88C` |
| 0x460 | RMW | [25:24], [23:20], [19:16], bits 4,3,2 | `0x402B763C` |
| 0x4A0 / 0x4A4 | R | one 56-bit value (§5.5) | `0x402BAB5C` (unreachable) |
| 0x4A8 | RMW | bits 28, 19..14, 13, 12, 11, 9, and single-bit set/clear for bits 7, 6, 2, 1, 0 | `0x402B7828`, `0x402B7A20`, `0x402B7C74`, `0x402B7C94`, `0x402B7ED4`, `0x402B7EF4`, `0x402BA76C`, `0x402BA78C` |
| 0x4AC | RMW | bits 31, 30, 29, [27:25], 24, [18:16], [12:8], 5, 0 | `0x402B7828` |
| 0x4B0 / 0x4B4 | W | dense bitfield pair | `0x402B7928` |
| 0x810 | RMW | [9:8], bit 7, [6:0]; bit 0 set/cleared alone | `0x402B8C38`, `0x402B7CB4`, `0x402B7F14` |
| 0x814 | W | [31:16], [15:12], [11:8], [7:0] | `0x402B8C38` |
| 0x81C | RMW | [31:24] | `0x402B8C14` |
| 0x828 | RMW | [23:16], [15:8], [3:0] | `0x402B7828`, `0x402B8CBC` |
| 0x830 / 0x834 | RMW | packet-slot second words | `0x402B8D1C` |
| 0x948 | RMW | [15:8], [7:0] | `0x402B8C38` |
| 0xBB8 – 0xBF0 | RW | 15 words written as a block and read back verbatim — a 60-byte table whose content comes entirely from the caller. **Not identified.** | write `0x402B9C80`, read `0x402B9D0C` |

### 6.4 Packet slots

32 bytes each: `+0x00` header (HB0 [7:0], HB1 [15:8], HB2/length [23:16]),
`+0x04..+0x1F` body, little-endian bytes, PB0 (= `+0x04[7:0]`) left to the
hardware where the writer skips it.

| slot | reachable | writer | body written from |
|---|---|---|---|
| 0x620 | yes | `0x402B81D0` | fields only (no byte copy) |
| 0x640 | yes | `0x402B82F4` | fields only |
| 0x660 | yes | `0x402B841C` | fields only |
| 0x680 | no | `0x402B84DC` | fields only |
| 0x6A0 | yes | `0x402B8578` | `+0x04[31:24]` onward, `length − 2` bytes; `[18:16]` and `[10:8]` are named 3-bit fields |
| 0x720 | yes | `0x402B8900` | `+0x08` onward, `length − 3` bytes |
| 0x740 | yes | `0x402B8820` | ditto |
| 0x760 | yes | `0x402B8740` | ditto |
| 0x780 | no | `0x402B8660` | ditto |
| 0x7A0 | yes | `0x402B89E0` | `+0x08[23:16]` onward, `length − 5` bytes |
| 0x7C0 | no | `0x402B8AEC` | ditto |
| 0x820 | yes | `0x402B8CBC` | header + `+0x08` fields |
| 0x840 | no | `0x402B8D94` | **full 28-byte body**, `+0x04..+0x1F` |
| 0x860, 0x880 | no | `0x402B8E34` | |
| 0x8A0 | no | `0x402B8F5C` | |
| 0x8E0 | no | `0x402B9030` | |
| 0x920 | no | `0x402B90D0` | |

### 6.5 Interrupt block

`0x600`, `0x604`, `0x610`, `0x614` — see §4.1. All reachable.

### 6.6 DDC

`0xA80`, `0xA84`, `0xA88`, `0xA9C`, `0xC00`–`0xCFC` — see §3. All reachable.

---

## 7. The 279 unreachable registers

Whitelisted (so a read is not a stop) but driven by accessors with no caller
anywhere in the image. Listed so that a stop or a surprise here is read
correctly.

| range | accessor | note |
|---|---|---|
| 0x15496090, 0x094 | `0x402BA7AC`, `0x402BA7E4` | |
| 0x15496250–0x1549629C, 0x2AC | `0x402BA030` | eight 1-bit/2-bit groups |
| 0x154962B0–0x154962D4 | `0x402B9E44` | ten words from a struct |
| 0x154962D8–0x154962F8 | `0x402BA184` | nine words |
| 0x15497050–0x1549705C | `0x402B9EA8`, `0x402B9EF4`, `0x402B9F24`, `0x402B9F44`, `0x402B9F74`, `0x402B9F94`, `0x402B9FB8` | three `{bit31, [23:20], [19:0]}` triples |
| 0x15497120–0x15497130 | `0x402B92DC` | |
| 0x15497140–0x15497148 | `0x402B935C` | |
| 0x15497150–0x15497168 | `0x402B970C` | 7 words |
| 0x1549716C–0x154971D8 | `0x402B93EC` | 28 words |
| 0x15497220–0x154972FC, 0x15497320–0x154973FC, 0x15497B20–0x15497BB4 | `0x402B97BC` | one 1220-byte function writing 151 words — the largest single block, **not identified** |
| 0x15497400–0x15497410 | `0x402B7598` | §5.5 |
| 0x154974A0/A4 | `0x402BAB5C` | §5.5 |
| 0x15497BF4–0x15497BFC | `0x402BA184` | |
| the whole 0x15498000 page | `0x402BAC4C`, `0x402BAD20`, `0x402BAD80`, `0x402BADB0`…`0x402BAF94` | §2 "page roles" |

---

## 8. Corrections to `docs/display-registers.md` §5

1. **"No polling loop exists anywhere on these three pages" is wrong at the
   block level.** It is right about the driver; both loops are in the HDMI
   service that calls it — `0x402C3870` (201 ms, DDC busy) and `0x402D0434`
   (501 ms, waiting for `0x15497010[15:8]` to clear). Both are bounded.
2. **"Whether the set-only registers are write-1-to-clear status or plain
   enables could not be decided" is decided for `0x15497010[15:8]`:** W1C,
   proven by `0x402D0434` writing 1s and then waiting for 0 (§4.2). For
   `0x15497604` and `0x15497610[11:8]` it is still undecided, but the two
   readings are observationally identical.
3. The block is named (§1), and `0x15497A84` is not simply read-only — it is
   the DDC status register, and `0x15497A80[31:24]` self-clears.
4. The census of 399 registers is confirmed exactly, and extended with the
   127 words the walking-pointer loops reach.

Both headers map 0x15496000+0x3000. `nikon-z63-display.h` maps it as a
refuse-only region (`Z63_DISP_TXQ_BASE`); **that block must be removed when
this header is wired in** — see the wiring note at the end of
`hw/arm/nikon-z63-hdmi.h`.

---

## 9. Where this stopped

- The DDC/E-DDC master (§3) and the interrupt block (§4) are reversed and
  modelled.
- The packet-slot *structure* (§1.3, §6.4) is reversed; the *meaning* of each
  slot — which InfoFrame or packet type each one carries — is not, because
  the firmware supplies every header byte from a caller-side struct and this
  image contains no initialised instance of one.
- The video/audio front end (§6.3) is enumerated field by field but not
  interpreted. No display timing, pixel format, colorimetry or audio format
  is asserted anywhere in this document.
- The 0x15496000 page and the 0x15498000 page are enumerated and not
  identified.
- The interrupt line number is not established (§5.3), and that is the one
  missing piece that stops DDC from working end to end in the model.
