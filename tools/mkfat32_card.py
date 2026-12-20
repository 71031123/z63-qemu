#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""做一张「MBR + 干净 FAT32 分区」的卡镜像（无任何文件）。

为什么：`selftest/mbr_fat32.raw` 是判读器的测试卡，自带 5 个假 JPG，
用它跑拍摄会让 verify.ok≥5 与本轮拍摄混淆。这里生成一张空 FAT32。

用法: mkfat32_card.py [--force] <out.raw> [总字节数]
"""
import argparse
import struct
import sys

SECT = 512
PART_LBA = 2048
SPC = 8                      # 4 KiB 簇
RESERVED = 32
NFATS = 2


def build_parser():
    ap = argparse.ArgumentParser(
        prog='mkfat32_card.py',
        description='生成一张干净的 MBR + FAT32 空卡镜像（无任何文件）。',
    )
    ap.add_argument('out', help='输出镜像路径 (例如 out.raw)')
    ap.add_argument('--force', action='store_true', help='允许覆盖已有输出镜像')
    ap.add_argument(
        'total',
        nargs='?',
        type=int,
        default=8 * 1024 * 1024 * 1024,
        help='镜像总字节数（默认 8 GiB）',
    )
    return ap


def main(argv=None):
    ap = build_parser()
    try:
        args = ap.parse_args(argv)
    except SystemExit as e:
        return 0 if e.code in (None, 0) else (e.code if isinstance(e.code, int) else 2)
    out = args.out
    total = args.total
    if total <= PART_LBA * SECT:
        print('total 必须大于 %d 字节' % (PART_LBA * SECT), file=sys.stderr)
        return 2
    if total % SECT:
        print('total 必须是 %d 字节的整数倍' % SECT, file=sys.stderr)
        return 2
    if total // SECT > 2**32:
        print('total 超出 MBR 的 32 位 LBA 范围', file=sys.stderr)
        return 2
    part_sectors = total // SECT - PART_LBA

    spf = 1
    while True:
        clusters = (part_sectors - RESERVED - NFATS * spf) // SPC
        need = ((clusters + 2) * 4 + SECT - 1) // SECT
        if need <= spf:
            break
        spf = need
    clusters = (part_sectors - RESERVED - NFATS * spf) // SPC
    # FAT32 至少有 65525 个数据簇；簇号 0x0FFFFFF0 起为保留值。
    if not 65525 <= clusters <= 0x0FFFFFEE:
        print('容量无法生成合法 FAT32 数据簇数: %d' % clusters, file=sys.stderr)
        return 2
    print('part_sectors=%d spf=%d clusters=%d (%.2f GiB usable)'
          % (part_sectors, spf, clusters, clusters * SPC * SECT / 2**30))

    bs = bytearray(SECT)
    bs[0:3] = b'\xEB\x58\x90'
    bs[3:11] = b'MSWIN4.1'
    struct.pack_into('<H', bs, 11, SECT)
    bs[13] = SPC
    struct.pack_into('<H', bs, 14, RESERVED)
    bs[16] = NFATS
    struct.pack_into('<H', bs, 17, 0)          # root entries (FAT32: 0)
    struct.pack_into('<H', bs, 19, 0)          # total sectors 16
    bs[21] = 0xF8
    struct.pack_into('<H', bs, 22, 0)          # FAT size 16
    struct.pack_into('<H', bs, 24, 32)         # sectors per track
    struct.pack_into('<H', bs, 26, 64)         # heads
    struct.pack_into('<I', bs, 28, PART_LBA)   # hidden sectors
    struct.pack_into('<I', bs, 32, part_sectors)
    struct.pack_into('<I', bs, 36, spf)
    struct.pack_into('<H', bs, 40, 0)          # flags
    struct.pack_into('<H', bs, 42, 0)          # version
    struct.pack_into('<I', bs, 44, 2)          # root cluster
    struct.pack_into('<H', bs, 48, 1)          # FSInfo sector
    struct.pack_into('<H', bs, 50, 6)          # backup boot sector
    bs[64] = 0x80
    bs[66] = 0x29
    struct.pack_into('<I', bs, 67, 0x5A364332)
    bs[71:82] = b'Z63CLEAN   '
    bs[82:90] = b'FAT32   '
    bs[510] = 0x55
    bs[511] = 0xAA

    fsinfo = bytearray(SECT)
    struct.pack_into('<I', fsinfo, 0, 0x41615252)
    struct.pack_into('<I', fsinfo, 484, 0x61417272)
    struct.pack_into('<I', fsinfo, 488, clusters - 1)   # free clusters
    struct.pack_into('<I', fsinfo, 492, 3)              # next free
    struct.pack_into('<I', fsinfo, 508, 0xAA550000)

    fat = bytearray(spf * SECT)
    struct.pack_into('<I', fat, 0, 0x0FFFFFF8)
    struct.pack_into('<I', fat, 4, 0x0FFFFFFF)
    struct.pack_into('<I', fat, 8, 0x0FFFFFFF)   # 根目录簇 2 = 链尾

    # 排他创建同时防止检查路径之后、打开之前发生的覆盖竞态。
    try:
        image = open(out, 'wb' if args.force else 'xb')
    except FileExistsError:
        print('输出已存在；如需覆盖请使用 --force: %s' % out, file=sys.stderr)
        return 2
    with image as f:
        f.truncate(total)
        mbr = bytearray(SECT)
        ent = bytearray(16)
        ent[4] = 0x0C                    # FAT32 LBA
        struct.pack_into('<I', ent, 8, PART_LBA)
        struct.pack_into('<I', ent, 12, part_sectors)
        mbr[0x1BE:0x1BE + 16] = ent
        mbr[510] = 0x55
        mbr[511] = 0xAA
        f.seek(0)
        f.write(mbr)

        base = PART_LBA * SECT
        f.seek(base)
        f.write(bs)
        f.seek(base + SECT)
        f.write(fsinfo)
        f.seek(base + 6 * SECT)
        f.write(bs)
        f.seek(base + 7 * SECT)
        f.write(fsinfo)
        for i in range(NFATS):
            f.seek(base + (RESERVED + i * spf) * SECT)
            f.write(fat)
        # 根目录簇（簇 2）本来就是 0；稀疏文件不需要写
        f.flush()
    print('wrote %s (%d bytes), MBR type 0x0C at LBA %d' % (out, total, PART_LBA))
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
