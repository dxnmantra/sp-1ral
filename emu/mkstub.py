#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Write the 2-word vector stub for 0x0: initial SP + reset vector copied from the image's
vector table (the image is linked at 0x20000, so its first 8 bytes are those two words).
Stands in for the TE bootloader's jump; usage: mkstub.py <zephyr.bin> <stub.bin>
"""
import struct
import sys

if len(sys.argv) != 3:
    sys.exit("usage: mkstub.py <zephyr.bin> <stub.bin>")
head = open(sys.argv[1], "rb").read(8)
if len(head) < 8:
    sys.exit(f"mkstub: {sys.argv[1]}: {len(head)} bytes, need >= 8")
sp, reset = struct.unpack("<II", head)
if not 0x20000000 <= sp <= 0x20040000:
    sys.exit(f"mkstub: initial SP 0x{sp:08x} not in RAM (is this zephyr.bin?)")
if not (0x20000 <= reset < 0x30000 and reset & 1):
    sys.exit(f"mkstub: reset vector 0x{reset:08x} not a Thumb address in 0x20000-0x2FFFF")
open(sys.argv[2], "wb").write(struct.pack("<II", sp, reset))
print(f"stub: sp=0x{sp:08x} reset=0x{reset:08x}")
