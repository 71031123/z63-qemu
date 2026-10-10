# Known functions and data, Z 6III C 2.00 eg module

Everything identified so far, with how it is known. Addresses are VAs in the
image, which is executed in place from NOR at 0x40160000.

Provenance matters more than the name, so each entry carries it:

* **verified** — read instruction by instruction here, or confirmed on a body.
* **reversed** — established by a reversing pass with cited evidence; see the
  linked document.
* **derived** — matched from the Z 8 build, where the function carries a
  human label. Correct about 95% of the time; see the caveat at the end.

## Boot and the per-core entry

| address | what | how |
| --- | --- | --- |
| 0x40160000 | image load base and reset entry; `XIP_BASE` | verified |
| 0x40160D88 | bootstrap DMA transfer routine | verified |
| 0x40161464 | return site of that call — BSS and `.data` are in place here | verified |
| 0x401691E8 | `main_entry`, common per-core entry, `MRS X1, MPIDR_EL1` | verified, SOLID descriptor |
| 0x4016923C | entry + 0x54: stacks, frame registers and `CPACR_EL1` done, MMU on. Used as the paused checkpoint and as the return sentinel for native calls | verified |
| 0x4016AB88 | CPU0 path, `B.EQ` target | verified |
| 0x401773F4 | CPU1/CPU2 path, `B` target | verified |
| 0x4016ABC0 | after CPU0's `DC CVAC`/`DSB`/`SEV`: the secondary boot flag is published | verified |
| 0x4016AD2C | diagnostic-phase writer, called `(0, NULL)` first | verified |
| 0x41639150, 0x40173B00, 0x4016B0A8 | CPU0's next three calls | verified |
| 0x40190BD4 | the idle task's `WFI`; a core reported at 0x40190BD8 is halted here | verified |
| 0x401771D8 | three-core barrier spin, `LDR` + `WFE` + `TBNZ` | verified |

## Kernel (TOPPERS/FMP 1.4.0 under SOLID-OS)

| address | what | how |
| --- | --- | --- |
| 0x401854AC | **blocking** service call: E_CTX context check, E_ID range check against the count at 0xA02BD2318, 40-byte control blocks at 0xA04D27D90. Shape of `loc_mtx` / `wai_sem` | verified |
| 0x40189440 | its paired release, called right after | verified |
| 0x40189DA0 | kernel spinlock acquire, `LDAXR` + `CMP` + `MSR DAIF` + `WFE` | verified |
| 0x40176C0C | `get_cpu_id()` leaf: `MRS MPIDR_EL1`, `AND #0xf`, `RET` | verified |
| 0x40179E84 | `CNTVCT_EL0` read leaf | verified |
| 0x4017077C | `tlb_flush_range(va, size)`, per-page `TLBI VAE1IS` + `DSB`/`ISB` | verified |
| 0x40170800 | same family | verified |
| 0x401707C8 | `TLBI VMALLE1IS` + `DSB` + `ISB` | verified |
| 0x4016FBB8 | writes `TTBR0_EL1`, `TTBR1_EL1`, `TCR_EL1`, `MAIR_EL1` | verified |
| 0x401744C0, 0x40174CCC, 0x401752F4 | page-table manipulation | verified |
| 0x4017FFC4 | `flag_set` | verified on a body |
| 0x40D33D64 | task creator | verified on a body |
| 0x40C002A8 | worker init: builds the event flag at worker+0x38, stores callback at +0x48, mask at +0x50, tail-calls the task creator | verified on a body |
| 0x40C00338 | worker start | verified on a body |
| 0x40D33410 | registry lookup; byte dispatch table at 0x42B742D1, arms at 0x40D33458 + byte*4; type 0 reads `[0xA0336AC28 + id*0x10 + 8]` | verified on a body |

## The current blocker

The chain that ends the application's progress, in execution order:

| address | what | how |
| --- | --- | --- |
| 0x402B0300 | **display subsystem init**: configures both DISP units from the `.data` descriptors at 0xA02808440 / 0xA02808478, writes 0x1548F000 / 0x15491000 / 0x15492000, registers five handlers, then calls the sequencer | verified |
| 0x40C001EC | resource lookup, called with ids 342, 478, 484 | verified |
| 0x40C00704 | interrupt-handler registration, called with ids 99, 100, 101, 102, 105 | verified |
| 0x40C2F4E8 | 32-byte shim: builds a 2-word argument and tail-calls below | verified |
| 0x40C2F300 | **clock/power sequencer**, reads and writes `0xD158018`. Its first statement is the lock acquire that blocks | verified |
| 0x40D32F64 | `{ r = kernel_call(obj->id); release(); return r == 0; }`, called with 0xA02DC59F8 | verified |
| 0x40D330C0, 0x40D33084 | the matching release pair, on 0xA02DC5A10 | verified |

Data: 0xA02DC59F8 holds the object id waited on; 0xA02DC5A10 the second
object; 0xA02DC5A30 a stored callback; 0xA02DC5A38 a sequencer state flag.

## Filesystem and the card

| address | what | how |
| --- | --- | --- |
| 0x402E3674 | `open(path, flags, mode)` | verified on a body |
| 0x402E3774 | `read(fd, buf, len, *done)` | verified on a body |
| 0x402E384C | `seek(fd, off, whence, *pos)` | verified on a body |
| 0x402E36D4 | `close(fd)` | verified on a body |
| 0x40D32244 | cache invalidate before a DMA read | verified on a body |
| 0x40D321BC | cache clean after it | verified on a body |

## SD host controllers — [storage-registers.md](storage-registers.md)

Driver 0x4028D24C..0x4029ACFC (SDIO at 0x17820000) and 0x4029B154..0x402A39A8
(SDH40 at 0x17828200). All reversed.

| address | what |
| --- | --- |
| 0x4028D608 | SDIO init |
| 0x4028ECD4 | UHS-II bring-up |
| 0x4028EE34 / 0x4028EE68 | internal clock enable, then poll Clock Stable, 10 ms |
| 0x4028D784 / 0x4028D7AC | the same pair on the other controller |
| 0x4028EE9C | Capabilities[63:32] read, aborts bring-up unless bit 3 |
| 0x4028EF40 / 0x4028EF4C | SD clock enable, then Present State bit 31 = UHS-II card |
| 0x4028F0B8 | lane sync, Present State bit 30, 250 ms |
| 0x4028EFAC / 0x4028F044 | lower-page sequencer, 0x60 bit 1 then 0x7C bit 0 |
| 0x4029427C | Execute Tuning |
| 0x402A0E3C | UHS-II software reset |
| 0x4029B5FC | per-command interrupt-status wait |
| 0x402A3324 / 0x402A3670 | PIO write / read through the Buffer Data Port |
| 0x40291254 | writes `MAKE_CMD(STOP_TRANSMISSION, …)` = 0x0CDB0000 |
| 0x4029122C | waits on the DAT[3:0] signal-level field |
| 0x4028FF18 | version gate: requires 0xFF == 1 and 0xFE == 1 |
| 0x4028FFDC | the Capabilities read that stops without `storage-caps-stub` |

## Display complex — [display-registers.md](display-registers.md)

| address | what |
| --- | --- |
| 0x402B0600 / 0x402B0614 / 0x402B0628 | consume the unit descriptors at 0xA02808438 |
| 0x402B64BC | 18-way sub-block dispatcher; byte jump table at rodata 0x4184B354 |
| 0x402B48FC | writes the DesignWare MIPI DSI video-mode set, eleven registers |
| 0x402B4B90 | writes 0x098 / 0x09C |
| 0x402B4EC0 | reads the `*_ACT` shadow block at live+0x100 |
| 0x402B4CCC / 0x402B4D38 | HS clock enable / disable gates on PHY_STATUS |
| 0x402B4DEC / 0x402B4DF0 | `ULPS_CTRL = 5`, then wait for the status bits to clear |
| 0x402B4E94 / 0x402B4E98 | `ULPS_CTRL = 15`, then wait for them to set |
| 0x402B4944 / 0x402B4A3C | shadow commit; error 4 if bit 8 has not self-cleared |
| 0x402B503C | predicate on 0x1548E004 [1:0] == 3 |
| rodata 0x4184B3A0 | the PHY_STATUS value table, one per lane count |
| rodata 0x4185B620 | sub-block base table |
| rodata 0x4184B610 | main DMA bank bases; driver 0x40C18798 |

## HDMI transmitter — [hdmi-registers.md](hdmi-registers.md)

Driver 0x402B6D14..0x402BB100 at 0x15496000 / 0x15497000 / 0x15498000.

| address | what |
| --- | --- |
| 0x402B7034 | composes the DDC command word `(cmd<<24) \| ((len-1)<<16) \| addr16` |
| 0x402C36CC | consumes the 19-entry SCDC request table at `.data` 0xA0280FDF8, slave 0xA8 |
| 0x402C1940 | E-DDC EDID block read, segment `n>>1`, 128 bytes |
| 0x402B706C | reads back the 256-byte payload window |
| 0x402B7284 | fills it |
| 0x402B8660 | writes a packet body, PB1..PB3, never PB0 |
| 0x402C3EE4 | creates the RTOS objects `DisSvH00`..`DisSvH10` |
| 0x402B7010 | the command byte self-clears here |
| 0x402C3870 | busy spin ≤201 ms, then a 1000 ms flag wait |
| 0x402D0434 | write-1-to-clear loop on 0x15497010[15:8] |
| 0x402B6BE8 | status dispatcher — **no pointer to it exists in the image**; installed from a table built at run time |
| 0x402C13E4 | HPD branch, dead because 0xA0280FDF0 is 1 and nothing writes it |
| 0x40C15BFC | where cable presence actually comes from |

## USB, DWC3 in device mode — [usb-registers.md](usb-registers.md)

| address | what |
| --- | --- |
| rodata 0x4185B3D8 | 160-entry uint16 offset table; printed out it is the published DWC3 map |
| 0x40C71848 / 0x40C7187C | the only two register accessors, both index that table |
| 0x40C71168 / 0x40C7118C | `DCTL` CSFTRST set, then poll ≤1000 |
| 0x40C70498 / 0x40C704B0 | `DEPCMD` write, then poll CMDACT |
| 0x40C705EC / 0x40C70608 | `DGCMD` the same |
| 0x40C6C454 / 0x40C6C514 | event-buffer walk, exits when `GEVNTCOUNT` reads 0 |
| 0x40C70378 | saves `GUSB2PHYCFG`, clears SusPHY + EnblSlpM, issues the command, restores |
| 0x40C716E4 | arms the Type-C assist, then spins unbounded on a flag only its ISR sets |
| 0x40C717B4 | that ISR — not installed by any constant in the image |
| 0x40C6C7F8 | message pump, 5596 bytes |
| 0x40C6E728 | control-transfer engine, 6504 bytes |
| 0x40C6E658 | builds the Control-Setup TRB |

## PCI Express root complex — Synopsys DesignWare

| address | what |
| --- | --- |
| 0x40287ED0 | root-port bring-up; reaches all four ports through jump tables |
| 0x402892F8 | builds the unrolled iATU window, `ADD X29, X9, #0x300,LSL#12` |
| 0x40289CE4 | AER Uncorrectable Status write-1-to-clear, Completion Timeout |
| 0x40289B30 | gates every access on link-up; returns error 2 when down |
| 0x40289BA0 / 0x40289DCC | byte and halfword config accessors |
| 0x40289CA8 | the load itself, `LDRB W8,[X8,X22]` |

## The custom firmware loader's bindings

Addresses `../z63-custom-firmware-loader` uses, all confirmed on a body.
Already listed above where they overlap. In addition: the NOR slack it links
into is 0x40195400..0x40200000; the Battery info action pointers it repoints
are at 0x43E58E00 / 0x43E58E20 / 0x43E58E80 / 0x43E58EC0 with stock value
0x403C2C5C; controller 0x300's entry callback is at 0x452EAE60 with stock
0x405C69B4; the stock `ret` those rows share is 0x403C2C58; the RTOS's Linux
loader is 0x40C9CE30, calling mask ROM service 0x082013E0 at 0x40C9CE60.

## Tables worth knowing

| address | what |
| --- | --- |
| rodata 0x41847000 | **interrupt-source names**, 0x20 per entry, 256 named SPIs up to index 278. SPI *n* is at `0x41847000 + 0x20n`; that arithmetic reproduces the board's `UART_0_RX` = 173 |
| `.data` 0xA02BD2380 | **physical region table**, 29 entries, stride 0x28, `{start, size, attr, name*, start}`. The name field is a `.data` VA: `flat = data_va - 0x9BD60F000`, blob at flat 0x455C39A8 |
| `.data` 0xA02808438 | display unit descriptors, id 0x1C7 → (0x15480000, 0x15490800, 0x15C80000) |
| `.data` 0xA0280FDF8 | 19-entry HDMI SCDC request table, slave 0xA8 |
| 0xA04D27D90 | kernel object control blocks, 40 bytes each; count at 0xA02BD2318 |
| image 0x8000 | the SOLID descriptor: segment map and entry point |
| image 0x3000 | the initial translation table, 64 one-gigabyte blocks |

## Device drivers reached by the Phase 2 crank

Every one of these was found the same way: the machine stopped on an access
it did not understand and named the PC, and the PC named the function. All
read from `z63_eg.elf`, the database that matches the shipped image -- see
"Which IDA database" in `register-windows.md` before trusting any address
here against a different one.

| address | what | how |
| --- | --- | --- |
| 0x40C2C9A4 | sensor-interface mask apply: reads `[base+0x44]` at 0x40C2C9C4, ORs in one 32-bit mask per entry of the fifteen-entry table at 0x4184B764, writes back at 0x40C2C9E8 | verified, this is what pinned the base to 0x15080000 |
| 0x40C2CB5C | sensor-interface per-record register write: searches the record table at 0x4184B7E0 by id, fourteen iterations, takes the register pointer at record+0x08 and stores through ptr+0x00..+0x28 | verified |
| 0x40C2BD0C | four-way register selector, `+0x10c/+0x16c/+0x1cc/+0x22c` chosen by a CSEL chain. The case that forced the offset harvester onto the CFG | verified |
| 0x40C2BAEC, 0x40C2B998 | sensor-interface accessors; the stops at +0x48 and +0x000 came from this family | verified |
| 0x40C1FD50 | ISP_APB set-or-clear-bits accessor on `[base+0x18]`, `ORR`/`BIC`/`CSEL`/`STR`. Base from `[X0,#8]` | verified |
| 0x40C1B704, 0x40C1B848, 0x40C1B89C, 0x40C1B8A0 | the four driver entry points shared by ISP_APB devices 0x192-0x1a4, named by the descriptor table at flat 0x451FE588 | reversed |
| 0x40C1464C | serial-bus transfer setup: builds 0x0E700000, takes the instance number from `[X0,#8]`, shifts by 8, clears bit 0 of `+0x3c` and polls it | verified |
| 0x40C14420 | walks a twelve-entry DRAM table and powers each present chip select | reversed, pre-existing |
| 0x40C15DFC | AUX accessor; loads its base out of the runtime array at 0xA02DC41A8 and read-modify-writes +0x14 and +0x18 | verified |
| 0x40C75C50 | brings up the block behind the single runtime pointer at 0xA02E7B0C0, writing 1 to +0x00 and +0x04 | verified |
| 0x40C27E78 | brings up devices 0x185 and 0x186 by id, taking each base from its descriptor slot (0xA0280D7F8, 0xA0280D818) and clearing +0x14 on both | verified |

## More tables worth knowing

| address | what |
| --- | --- |
| `.data` flat 0x451FE400-0x451FE900 | **device id → MMIO base table** (runtime 0xA0280D400). Groups of driver entry points followed by `{id, base}` entries. Ids 0x182-0x1A4 cover ISP_APB and the two devices above; the display descriptor at 0xA02808438 is the same shape. The fastest route from a stop to a model |
| rodata 0x4184B764 | fifteen 32-bit masks, OR'd into sensor-interface `+0x44` by 0x40C2C9A4 |
| rodata 0x4184B7E0 | fifteen 0x30-byte records: id at +0x00 and five absolute register addresses at +0x08..+0x28, all inside 0x15083000-0x150833EC. Searched by 0x40C2CB5C |
| 0xA02DC41A8 | runtime pointer array holding the bases the AUX-family driver manages |
| 0xA02E7B0C0 | single runtime pointer holding the base of the 0x15200000 block |

A correction to an earlier entry: the fifteen-entry table used by 0x40C2C9A4
is at **0x4184B764** and holds 32-bit words, not at 0x4184B700 and not
64-bit. The earlier reading came from the wrong IDA database.

## The display path, and the task tables

| address | what | how |
| --- | --- | --- |
| 0x402DF860 | `TFTDIR` task body: 100 ms poll of the monitor position with a two-sample debounce, publishing through the subscriber slot at 0xa02fadc50 | verified |
| 0x402DFA04 | monitor-position sensor: three GPIO pins (bank 22, bits 4/5/6) mapped to position codes 0 and 3..8 | verified |
| 0x402DFB6C | forces a monitor position, calls the subscriber with message 0x42070200 and sets the poll-inhibit flag at 0xa02fadc41 | verified |
| 0x407484D4 | the only application-band function that holds 0xa02fadc50; the candidate subscriber | reversed, unconfirmed |
| 0x4074B484 | display component vtable slot 0: `if (a1 == 4) sub_40746464()` -- the gate the whole display subscription hangs on | verified |
| 0x4075234C | registers the display task handler: `sub_40C00204(obj 0xa048868b0, handler 0x40752504, pattern 0xef)` | verified |
| 0x40C00204 | task/handler registration: object, handler, wait pattern | reversed |
| 0x407400C4 | an app task event handler that does run, reached from `sub_40C0025C`'s `BLR [obj+0x48]` | verified |
| 0x40C15BFC | generic GPIO pin read: 0 unless the descriptor's +0x0c is set, else `(*bank_base >> desc[+0x08]) & 1`, bank base from the array at 0xa02dc41b8 | verified |
| 0x40C1643C | fills every HDMAC channel descriptor: base = `qword_4184B578[unit+3] + 0x100 + ch*0x20`, then installs the handler for the INTID at +0x10 | verified |
| 0x40C164E8 | HDMAC init: sets 0x10000000 and 0x80000000 in each unit's +0x00 at 0x0e100000/0x0e110000/0x0e120000, then enables all 24 INTIDs | verified |
| 0x40C16AB4 | the HDMAC channel ISR body, shared by all 24 thunks; acks by clearing bits 16-20 of the channel's +0x04 | verified |
| 0x40C0025C | the generic event-driven task loop: wait on the flag at object+0x38 for the pattern at +0x50, then call the handler at +0x48 | verified |

| address | what |
| --- | --- |
| rodata 0x45387110 | the display component's four-method vtable; slot 0 is 0x4074B484. A thunk vtable sits at 0x453870F0 |
| rodata 0x45387130 | (index, frame rate) pairs: 0->60, 1->48, 2->30, 3->24, **4->15**, 5->12, 7->6. Mode 4 is what the display gate waits for |
| rodata 0x44080C98 | the platform module phase tables, `base + (phase << 8)`, 32 pointers per group, groups 0x308 apart; 11 groups, 48 distinct handlers, walked by `sub_40D6FB64` |
| va 0x454F4161 | **static task table**, 344 entries, stride 28, big-endian fields; priority at +0x08, eight-byte name at +0x14 |
| `.data` 0xA0280BA88, 0xA0280BAB0, 0xA0280BAD8 | the three monitor-position pin descriptors: ids 0x12a-0x12c, bank 22, bits 4/5/6 |
| `.data` 0xA0280C438 | **HDMAC channel array**, 24 entries, stride 0x48: id at +0x00, register base at +0x08, INTID at +0x10, handler at +0x18 |
| 0xA02DC41B8 | runtime GPIO bank-base pointer array, indexed by a pin descriptor's +0x04 |
| 0xA04CF8078 | the TCB array, stride 0x80; +0x08 is the object a task is blocked on, +0x10 its `p_tinib`, whose +0x08 exinf carries the name |

## Derived from the Z 8 build

`../n-research/analysis/Z6III_0200/reports/z8_to_z63_function_map.json` holds
246 more, matched from the Z 8 image where each address carries a label from
z8-qemu's harness — things like "original Card HAL complete phase-3
constructor". Measured precision is 94.8% against held-out string references,
and 233 of the 246 also pass a local-delta consistency check. Treat an entry
as a lead, not a fact, until something confirms it: a wrong one fails loudly
because the harness asserts each call's return value. Method and numbers are
in `../n-research/scripts/z63-port/README.md`.
