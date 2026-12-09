#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check the ROUTE objects extracted from an `atsc3gen --ip` signal
(atscrx --route-dir DIR). Usage: check_route.py DIR"""
import os
import re
import sys


def content(toi):
    n = 1500 if toi == 0xFFFFFFFF else 5000 + (toi * 7919) % 35000
    return bytes(((toi * 31 + i * 7 + (i >> 8)) & 0xFF) for i in range(n))


d = sys.argv[1]
ok = bad = 0
sls = []
for s in sorted(os.listdir(d)):
    sd = os.path.join(d, s)
    for f in sorted(os.listdir(sd)):
        p = os.path.join(sd, f)
        if os.path.isdir(p):
            sls += [f + "/" + x for x in sorted(os.listdir(p))]
            continue
        m = re.match(r"video-(\d+)\.m4s$", f)
        toi = 0xFFFFFFFF if f == "video-init.mp4" else (int(m.group(1)) if m else None)
        if toi is None:
            sls.append(f)
            continue
        if open(p, "rb").read() == content(toi):
            ok += 1
        else:
            bad += 1
            print("MISMATCH", p)
print(f"{ok} media objects verified, {bad} mismatches; signalling: {', '.join(sls)}")
need = {"sls/stsid.xml", "sls/usbd.xml", "manifest.mpd"}
sys.exit(0 if ok > 0 and bad == 0 and need <= set(sls) else 1)
