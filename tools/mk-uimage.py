#!/usr/bin/env python3
"""极简 mkimage: 把 ARM zImage 打成 legacy uImage (type=kernel, comp=none)
用法: python3 mk-uimage.py <zImage> <out.uImage> [load_addr_hex]
"""
import sys, struct, zlib, time, os

zpath, opath = sys.argv[1], sys.argv[2]
load = int(sys.argv[3], 16) if len(sys.argv) > 3 else 0x82000000
data = open(zpath, 'rb').read()

IH_MAGIC, IH_OS_LINUX, IH_ARCH_ARM, IH_TYPE_KERNEL, IH_COMP_NONE = 0x27051956, 5, 2, 2, 0

def hdr(hcrc=0):
    return struct.pack('>IIIIIIIBBBB32s',
        IH_MAGIC, hcrc, int(time.time()), len(data),
        load, load, zlib.crc32(data) & 0xffffffff,
        IH_OS_LINUX, IH_ARCH_ARM, IH_TYPE_KERNEL, IH_COMP_NONE,
        b'S1 Linux (embedded initramfs)')

h = hdr(0)
hcrc = zlib.crc32(h) & 0xffffffff
h = hdr(hcrc)
open(opath, 'wb').write(h + data)
print(f"uImage: {opath}")
print(f"  size   = {len(data)} bytes  (+64 hdr = {len(data)+64})")
print(f"  load   = 0x{load:08x}  entry = 0x{load:08x}")
print(f"  hcrc   = 0x{hcrc:08x}   dcrc = 0x{zlib.crc32(data)&0xffffffff:08x}")
print(f"  under 8MB limit: {len(data)+64 < 8*1024*1024}")
