#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Compare a received transport stream with the transmitted one.

Every 188-byte packet of the received file is looked up in the set of input
packets (the test transmitters loop their input, so order is not checked).
Packets with the transport error indicator set are counted separately. Null
packets (PID 0x1FFF) are not compared: ATSC 3.0 deletes them at the
transmitter and the receiver re-creates them.

Usage: tscompare.py input.ts received.ts
"""
import sys

P = 188
a = open(sys.argv[1], "rb").read()
b = open(sys.argv[2], "rb").read()
S = set(a[i:i + P] for i in range(0, len(a) - P + 1, P))
n = len(b) // P
ok = tei = bad = 0
for i in range(n):
    p = b[i * P:(i + 1) * P]
    if p[1] & 0x80:
        tei += 1
    elif p in S or (p[0] == 0x47 and ((p[1] & 0x1F) << 8 | p[2]) == 0x1FFF):
        ok += 1
    else:
        bad += 1
print(f"{ok}/{n} packets match input, {tei} flagged TEI, {bad} unflagged errors")
sys.exit(0 if n > 0 and bad == 0 and tei == 0 else 1)
