#!/usr/bin/env python3
"""Generate hw/arm/nikon-z63-spi.h from the image's own interrupt name table.

The table is at rodata 0x41847000, 0x20 bytes per entry, SPI n at +0x20n.
Two unrelated sources agree on the numbering, which is why it can be trusted:
deriving UART_0_RX from it reproduces the board's own Z63_UART_IRQ_SPI 173,
and the firmware's handler install sub_40C00704 takes a GIC INTID whose
descriptor lookup sub_40C00660 computes `base + 16 * (intid - 32)` -- so
INTID = SPI + 32, and the display init's INTIDs 99/100/101/102/105 are
exactly SPIs 67/68/69/70/73, i.e. DISP_0, DISP_1, DISP_1B, DISP_DWCH and
MIPI_DSI_TX.

    z63-tools/spi_names.py <eg2010_0200i1.bi> > hw/arm/nikon-z63-spi.h
"""
import pathlib, re, sys

IMAGE_BASE = 0x40160000
TABLE = 0x41847000
STRIDE = 0x20
NAME = re.compile(rb'^[A-Z][A-Za-z0-9_\-]{2,30}$')
HEADER = '''/* ------------------------------------------------------------------ */
/* Interrupt numbers, from the image's own name table.                 */
/*                                                                    */
/* rodata 0x41847000, 0x20 bytes per entry, SPI n at +0x20n. Generated */
/* by z63-tools/spi_names.py; do not edit by hand.                     */
/*                                                                    */
/* The firmware's own registration proves the numbering: its handler   */
/* install sub_40C00704 takes a GIC INTID, and the descriptor lookup   */
/* sub_40C00660 computes `base + 16 * (intid - 32)`, so INTID = SPI +  */
/* 32 exactly as the GIC specifies. The display init registers INTIDs  */
/* 99, 100, 101, 102 and 105, which are SPIs 67, 68, 69, 70 and 73 --  */
/* DISP_0, DISP_1, DISP_1B, DISP_DWCH and MIPI_DSI_TX. That agreement  */
/* between two unrelated sources is why this table can be trusted.     */
/*                                                                    */
/* A name here is the SoC's, not a claim that the block is modelled.   */
/* ------------------------------------------------------------------ */

#ifndef HW_ARM_NIKON_Z63_SPI_H
#define HW_ARM_NIKON_Z63_SPI_H

/* sub_40C00704 and the GIC both speak INTIDs; this file lists SPIs. */
#define Z63_INTID(spi)  ((spi) + 32)
'''


def main():
    eg = pathlib.Path(sys.argv[1]).read_bytes()
    base = TABLE - IMAGE_BASE
    names, gap = {}, 0
    for i in range(4096):
        off = base + i * STRIDE
        if off + STRIDE > len(eg):
            break
        text = eg[off:off + STRIDE].split(b'\0')[0]
        if text and NAME.match(text):
            names[i] = text.decode()
            gap = 0
        else:
            gap += 1
            if gap > 40 and names:
                break
    print(HEADER)
    for spi, name in sorted(names.items()):
        print("#define Z63_SPI_%-34s %3d" % (name, spi))
    print("\n/* %d named SPIs, highest index %d. */" % (len(names), max(names)))
    print("\n#endif /* HW_ARM_NIKON_Z63_SPI_H */")


if __name__ == '__main__':
    main()
