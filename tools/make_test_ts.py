#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Make an ATSC-style 19.39 Mb/s test transport stream with ffmpeg (MPEG-2 video
+ AC-3 audio) and inject an ATSC PSIP terrestrial virtual channel table
(TVCT) so receivers can show a channel name.

Usage: make_test_ts.py out.ts [seconds] [short_name] [major.minor]
"""
import os
import subprocess
import sys
import tempfile


def crc32_mpeg(data):
    crc = 0xFFFFFFFF
    for b in data:
        crc ^= b << 24
        for _ in range(8):
            crc = ((crc << 1) ^ 0x04C11DB7) & 0xFFFFFFFF if crc & 0x80000000 else (crc << 1) & 0xFFFFFFFF
    return crc


def tvct_section(name, major, minor, program, tsid=1):
    nm = name[:7].ljust(7)
    ch = b"".join(ord(c).to_bytes(2, "big") for c in nm)
    v = (0xF << 20) | (major << 10) | minor
    ch += v.to_bytes(3, "big")
    ch += bytes([0x04])                       # modulation: 8VSB
    ch += (0).to_bytes(4, "big")              # carrier frequency (deprecated)
    ch += tsid.to_bytes(2, "big")
    ch += program.to_bytes(2, "big")
    ch += bytes([0x0D, 0xC2])          # ETM none, reserved, service_type 2 (ATSC DTV)
    ch += (1).to_bytes(2, "big")              # source_id
    ch += bytes([0xFC, 0x00])                 # descriptors_length 0
    body = tsid.to_bytes(2, "big") + bytes([0xC1, 0x00, 0x00, 0x00, 0x01]) + ch
    body += bytes([0xFC, 0x00])               # additional_descriptors_length
    sec_len = len(body) + 4
    sec = bytes([0xC8, 0xF0 | (sec_len >> 8), sec_len & 0xFF]) + body
    return sec + crc32_mpeg(sec).to_bytes(4, "big")


def packetize(pid, sec, cc):
    payload = bytes([0]) + sec
    payload = payload + b"\xff" * (184 - len(payload))
    return bytes([0x47, 0x40 | (pid >> 8), pid & 0xFF, 0x10 | (cc & 0xF)]) + payload


def main():
    out = sys.argv[1]
    secs = float(sys.argv[2]) if len(sys.argv) > 2 else 8
    name = sys.argv[3] if len(sys.argv) > 3 else "N8HM-TV"
    mm = sys.argv[4] if len(sys.argv) > 4 else "27.1"
    major, minor = (int(v) for v in mm.split("."))
    with tempfile.TemporaryDirectory() as td:
        raw = os.path.join(td, "raw.ts")
        cmd = ["ffmpeg", "-loglevel", "error", "-y",
               "-f", "lavfi", "-i", f"testsrc2=size=1280x720:rate=30000/1001:duration={secs}",
               "-f", "lavfi", "-i", f"sine=frequency=1000:sample_rate=48000:duration={secs}",
               "-c:v", "mpeg2video", "-b:v", "12M", "-maxrate", "14M", "-bufsize", "4M", "-g", "15",
               "-c:a", "ac3", "-b:a", "192k",
               "-f", "mpegts", "-muxrate", "19392658", "-mpegts_service_id", "3",
               "-mpegts_pmt_start_pid", "0x30", "-mpegts_start_pid", "0x31", raw]
        subprocess.run(cmd, check=True)
        data = open(raw, "rb").read()
    pkts = [data[i:i + 188] for i in range(0, len(data) - 187, 188)]
    sec = tvct_section(name, major, minor, 3)
    cc = 0
    injected = 0
    for i, p in enumerate(pkts):
        pid = ((p[1] & 0x1F) << 8) | p[2]
        if pid == 0x1FFF and i % 1200 == 0:
            pkts[i] = packetize(0x1FFB, sec, cc)
            cc += 1
            injected += 1
        elif pid == 0x1FFF and injected == 0:
            pkts[i] = packetize(0x1FFB, sec, cc)
            cc += 1
            injected += 1
    with open(out, "wb") as f:
        f.write(b"".join(pkts))
    print(f"{out}: {len(pkts)} packets, {injected} TVCT insertions")


if __name__ == "__main__":
    main()
