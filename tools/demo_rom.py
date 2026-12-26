# Copyright (c) 2026 Camiel Vanderhoeven
# SPDX-License-Identifier: GPL-3.0-or-later
# Module purpose: Create the original minimal 68000 serial test ROM.
# Structure: put() emits 68000 instruction and vector words using pack(); the
# resulting minimal serial echo ROM supports independent smoke testing.
"""Generate an original, data-free 68000 SPU serial echo program."""
from pathlib import Path
from struct import pack
import sys

STATUS = 0xffb801
DATA = 0xffb803
def put(n, a):
    return pack(">HHI", 0x13fc, n, a)

banner = b"CONVEX C1 XP | SPU SERIAL DEMO\r\n\r\n"
banner += b"Original 68000 echo program. No archival disks are attached.\r\nType to test the emulated 8251 serial interface.\r\n\r\n"
code = put(0x4e, STATUS) + put(5, STATUS)
code += b"".join(put(c, DATA) for c in banner)
code += pack(">HHI", 0x0839, 1, STATUS)  # BTST #1,(status).L
code += bytes.fromhex("67f6")            # BEQ loop
code += pack(">HI", 0x1039, DATA)   # MOVE.B (DATA).L,D0
code += pack(">HI", 0x13c0, DATA)   # MOVE.B D0,(DATA).L
code += bytes.fromhex("0c00000d66e4") # CMPI.B #13,D0; BNE.S poll
code += put(10, DATA)               # LF after CR
code += bytes.fromhex("60da")       # BRA.S poll
Path(sys.argv[1]).write_bytes(pack(">II", 0x20000, 0x100).ljust(0x100,b'\0') + code)
