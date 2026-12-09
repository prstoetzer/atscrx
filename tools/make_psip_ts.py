#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Make a multi-program ATSC 1.0 test transport stream with full PSIP.

ffmpeg encodes the programs (MPEG-2 video + AC-3 audio, CBR 19.39 Mb/s with
null-packet padding). The script then replaces null packets with PSIP: MGT,
TVCT (channel names, service location descriptors), STT, EIT-0..3 (a program
schedule around the current time, with ratings and caption descriptors) and
ETTs (program descriptions).

Usage: make_psip_ts.py out.ts --station NAME --major N [--seconds 20] [--tsid N]
"""
import argparse
import os
import subprocess
import sys
import tempfile
import time

GPS_EPOCH = 315964800
GPS_UTC = 18


def crc32_mpeg(data):
    crc = 0xFFFFFFFF
    for b in data:
        crc ^= b << 24
        for _ in range(8):
            crc = ((crc << 1) ^ 0x04C11DB7) & 0xFFFFFFFF if crc & 0x80000000 else (crc << 1) & 0xFFFFFFFF
    return crc


def section(table_id, ext, version, body):
    length = 5 + len(body) + 4
    hdr = bytes([table_id, 0xF0 | ((length >> 8) & 0x0F), length & 0xFF, (ext >> 8) & 0xFF, ext & 0xFF,
                 0xC1 | (version << 1), 0, 0])
    s = hdr + body
    return s + crc32_mpeg(s).to_bytes(4, "big")


def mss(text, lang="eng"):
    t = text.encode("latin-1", "replace")[:255]
    return bytes([1]) + lang.encode() + bytes([1, 0, 0, len(t)]) + t


def gps(unix):
    return int(unix) - GPS_EPOCH + GPS_UTC


def packets(pid, sec, cc):
    """Split a section into TS packets (pointer field 0)."""
    out = []
    data = bytes([0]) + sec
    first = True
    while data:
        chunk, data = data[:184], data[184:]
        hdr = bytes([0x47, (0x40 if first else 0) | (pid >> 8), pid & 0xFF, 0x10 | (cc[pid] & 15)])
        cc[pid] = (cc[pid] + 1) & 15
        out.append(hdr + chunk + b"\xff" * (184 - len(chunk)))
        first = False
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("out")
    ap.add_argument("--station", default="N8HM")
    ap.add_argument("--major", type=int, default=27)
    ap.add_argument("--tsid", type=lambda x: int(x, 0), default=0x0A1B)
    ap.add_argument("--seconds", type=float, default=20)
    ap.add_argument("--hd", default="1280x720")
    a = ap.parse_args()

    st = a.station
    progs = [
        # program, minor, short name, video source, video size, bitrate, audio langs, source_id
        dict(num=3, minor=1, name=f"{st}-HD", src="testsrc2", size=a.hd, br="9M", langs=["eng", "spa"], sid=1),
        dict(num=4, minor=2, name=f"{st}-WX", src="smptehdbars", size="720x480", br="3M", langs=["eng"], sid=2),
    ]
    tmp = tempfile.mkdtemp()
    av = os.path.join(tmp, "av.ts")
    cmd = ["ffmpeg", "-hide_banner", "-loglevel", "error", "-y"]
    for p in progs:
        cmd += ["-f", "lavfi", "-i", f"{p['src']}=size={p['size']}:rate=30000/1001:duration={a.seconds}"]
        for k, lang in enumerate(p["langs"]):
            freq = 440 * (1 + k) * (1 if p["num"] == 3 else 1.5)
            cmd += ["-f", "lavfi", "-i", f"sine=frequency={freq}:sample_rate=48000:duration={a.seconds}"]
    maps, idx, st_idx = [], 0, 0
    prog_args = []
    meta = []
    for p in progs:
        streams = []
        maps += ["-map", f"{idx}:v"]
        streams.append(st_idx)
        idx += 1
        st_idx += 1
        for lang in p["langs"]:
            maps += ["-map", f"{idx}:a"]
            meta += [f"-metadata:s:{st_idx}", f"language={lang}"]
            streams.append(st_idx)
            idx += 1
            st_idx += 1
        prog_args += ["-program", f"program_num={p['num']}:title={p['name']}:" + ":".join(f"st={s}" for s in streams)]
    cmd += maps + meta
    vi = 0
    for p in progs:
        cmd += [f"-c:v:{vi}", "mpeg2video", f"-b:v:{vi}", p["br"], f"-maxrate:v:{vi}", p["br"], f"-bufsize:v:{vi}",
                "2M", f"-g:v:{vi}", "15"]
        vi += 1
    cmd += ["-c:a", "ac3", "-b:a", "192k", "-pix_fmt", "yuv420p"]
    cmd += prog_args + ["-f", "mpegts", "-muxrate", "19392658", "-mpegts_start_pid", "0x31",
                        "-mpegts_transport_stream_id", str(a.tsid), "-pcr_period", "30", av]
    subprocess.run(cmd, check=True)
    ts = open(av, "rb").read()

    # ---- PSIP tables
    now = time.time()
    t0 = int(now // 1800 * 1800) - 1800
    shows = {
        1: [("Morning Edition of the Test Pattern", 3600, "TV-G", "A gentle rotating gradient with a running clock."),
            ("Signal Hour", 1800, "TV-PG", "Engineers discuss 8-VSB equalizers and field sync."),
            ("The Antenna Show", 3600, "TV-G", "How to aim a UHF yagi for the best SNR."),
            ("Nightly News", 1800, "TV-14", "Headlines from the test lab."),
            ("Movie: The Long Sweep", 5400, "TV-PG", "A classic film about a very patient spectrum analyzer."),
            ("Late Show", 3600, "TV-14", "Talk and music."),
            ("Overnight Bars", 7200, "TV-G", "Color bars and tone until morning.")],
        2: [("Weather Now", 1800, "TV-G", "Current conditions and radar."),
            ("Weather Now", 1800, "TV-G", "Current conditions and radar."),
            ("Weekend Forecast", 1800, "TV-G", "The seven day outlook."),
            ("Weather Now", 1800, "TV-G", "Current conditions and radar."),
            ("Severe Weather Special", 3600, "TV-PG", "Storm season preparedness."),
            ("Weather Now", 1800, "TV-G", "Current conditions and radar."),
            ("Weather Overnight", 7200, "TV-G", "Automated forecast loop.")],
    }
    eit_pids = [0x1D00, 0x1D01, 0x1D02, 0x1D03]
    ett_pids = [0x1E00, 0x1E01, 0x1E02, 0x1E03]
    eits = {k: [] for k in range(4)}  # EIT-k sections
    etts = {k: [] for k in range(4)}
    for p in progs:
        start = t0
        evs = {k: [] for k in range(4)}
        for i, (title, dur, rating, desc) in enumerate(shows[p["sid"]]):
            k = int((start - t0) // 10800)
            if k > 3:
                break
            evid = 100 + i
            adv = bytes([0xC1, 1, 1, 0, 0xF3]) + bytes([len(mss(rating))]) + mss(rating)
            ccd = bytes([0xE1]) + b"eng" + bytes([0x7E, 0x3F, 0xFF])
            descs = bytes([0x87, len(adv)]) + adv + bytes([0x86, len(ccd)]) + ccd
            t = mss(title)
            ev = ((0xC000 | evid).to_bytes(2, "big") + gps(start).to_bytes(4, "big") +
                  bytes([0xC0 | (1 << 4) | ((dur >> 16) & 0xF), (dur >> 8) & 0xFF, dur & 0xFF, len(t)]) + t +
                  (0xF000 | len(descs)).to_bytes(2, "big") + descs)
            evs[k].append(ev)
            etm = (p["sid"] << 16) | (evid << 2) | 2
            etts[k].append(section(0xCC, evid, 0, bytes([0]) + etm.to_bytes(4, "big") + mss(desc)))
            start += dur
        for k in range(4):
            body = bytes([0, len(evs[k])]) + b"".join(evs[k])
            eits[k].append(section(0xCB, p["sid"], 0, body))
    # channel ETTs
    chan_etts = [section(0xCC, 0x1000 + p["sid"], 0, bytes([0]) + (p["sid"] << 16).to_bytes(4, "big") +
                         mss(f"{p['name']}: test programming from {st}.")) for p in progs]
    # TVCT
    chans = b""
    for p in progs:
        name = p["name"][:7].ljust(7, "\0")
        sn = b"".join(ord(c).to_bytes(2, "big") for c in name)
        maj, mn = a.major, p["minor"]
        # service location: elementary PIDs come from the ffmpeg mux (video then audio, 0x31...)
        chans_body = sn + bytes([0xF0 | (maj >> 6), ((maj & 0x3F) << 2) | (mn >> 8), mn & 0xFF, 0x04])
        chans_body += (0).to_bytes(4, "big") + a.tsid.to_bytes(2, "big") + p["num"].to_bytes(2, "big")
        chans_body += bytes([0x4D, 0xC2]) + p["sid"].to_bytes(2, "big")
        long_name = mss(f"{st} {'Television' if p['minor'] == 1 else 'Weather'}")
        desc = bytes([0xA0, len(long_name)]) + long_name
        chans_body += (0xFC00 | len(desc)).to_bytes(2, "big") + desc
        chans += chans_body
    tvct = section(0xC8, a.tsid, 0, bytes([0, len(progs)]) + chans + (0xFC00).to_bytes(2, "big"))
    # MGT
    tables = [(0x0000, 0x1FFB, len(tvct))]
    for k in range(4):
        tables.append((0x0100 + k, eit_pids[k], sum(len(x) for x in eits[k])))
        tables.append((0x0200 + k, ett_pids[k], sum(len(x) for x in etts[k])))
    tables.append((0x0004, 0x1E80, sum(len(x) for x in chan_etts)))
    mbody = bytes([0]) + len(tables).to_bytes(2, "big")
    for ttype, pid, nb in tables:
        mbody += ttype.to_bytes(2, "big") + (0xE000 | pid).to_bytes(2, "big") + bytes([0xE0]) + nb.to_bytes(
            4, "big") + (0xF000).to_bytes(2, "big")
    mbody += (0xF000).to_bytes(2, "big")
    mgt = section(0xC7, 0, 0, mbody)

    # ---- insert into null packets on a schedule (per second of stream)
    pps = 19392658 / 8 / 188
    cc = {}
    for pid in [0x1FFB, 0x1E80] + eit_pids + ett_pids:
        cc[pid] = 0
    out = bytearray()
    queue = []
    n = len(ts) // 188
    next_base, next_eit, next_ett, next_eit_late = 0, 0, 0, 0
    replaced = 0
    for i in range(n):
        pkt = ts[i * 188:(i + 1) * 188]
        t = i / pps
        if t >= next_base:
            next_base += 0.1
            stt = section(0xCD, 0, 0, bytes([0]) + gps(now + t).to_bytes(4, "big") + bytes([GPS_UTC, 0xC0, 0]))
            queue += packets(0x1FFB, mgt, cc) + packets(0x1FFB, tvct, cc) + packets(0x1FFB, stt, cc)
        if t >= next_eit:
            next_eit += 0.5
            for sec in eits[0] + eits[1]:
                queue += packets(eit_pids[0] if sec in eits[0] else eit_pids[1], sec, cc)
        if t >= next_eit_late:
            next_eit_late += 3.0
            for k in (2, 3):
                for sec in eits[k]:
                    queue += packets(eit_pids[k], sec, cc)
        if t >= next_ett:
            next_ett += 1.0
            for k in range(4):
                for sec in etts[k]:
                    queue += packets(ett_pids[k], sec, cc)
            for sec in chan_etts:
                queue += packets(0x1E80, sec, cc)
        pid = ((pkt[1] & 0x1F) << 8) | pkt[2]
        if pid == 0x1FFF and queue:
            out += queue.pop(0)
            replaced += 1
        else:
            out += pkt
    open(a.out, "wb").write(out)
    print(f"{a.out}: {n} packets, {replaced} PSIP packets inserted, {len(queue)} left over; "
          f"programs {[p['num'] for p in progs]}, channels {[str(a.major) + '.' + str(p['minor']) for p in progs]}")


if __name__ == "__main__":
    main()
