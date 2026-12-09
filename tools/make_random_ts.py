#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Write a transport stream of unique random packets (PID 0x100, plus some
null packets) for bit-exact receiver tests. Usage: make_random_ts.py out.ts [packets]"""
import os
import sys

n = int(sys.argv[2]) if len(sys.argv) > 2 else 20000
with open(sys.argv[1], "wb") as f:
    cc = 0
    for i in range(n):
        if i % 10 == 9:  # ~10 % null packets (exercises ALP null packet deletion)
            f.write(bytes([0x47, 0x1F, 0xFF, 0x10]) + bytes(184))
            continue
        f.write(bytes([0x47, 0x01, 0x00, 0x10 | cc]) + i.to_bytes(4, "big") + os.urandom(180))
        cc = (cc + 1) & 15
