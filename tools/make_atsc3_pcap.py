#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Make an ATSC 3.0 broadcast as a pcap of IPv4 multicast packets.

ffmpeg encodes test media into DASH (fragmented MP4) segments, which are then
sent the way an ATSC 3.0 station sends them: the SLT on 224.0.23.60:4937
(LLS) and, per service, a ROUTE session carrying the service signalling
(USBD, S-TSID, MPD in a multipart envelope on TSI 0) and the media segments
(one LCT channel per component), paced in real time.

The TV app's virtual tuner plays rf<N>.pcap files like an RF channel, and
`atscrx --pcap` writes the same format from a real signal.

  make_atsc3_pcap.py rf35.pcap --major 35 --seconds 60

Services:
  <major>.1  HEVC 720p, English and Spanish AAC audio
  <major>.2  DRM protected (signalled in the SLT and the MPD)
  <major>.3  video with AC-4 audio only. With --ac4-from CAPTURE.ts the AC-4
             is real (taken from a transport-stream capture and packaged as
             DASH); otherwise it is AAC labelled as AC-4.
With --mmt, two services delivered with MMT (MPEG Media Transport) instead of
ROUTE, each MPU one DASH segment repackaged:
  <major>.4  HEVC, English and Spanish AAC, packaged the way ATEME encoders do:
             MMT hint track (MMTHSample before each sample), movie fragment
             metadata before the samples, MPT subsets with the MPU timestamps
             on each asset's packet_id, complete MPT and USBD on packet_id 0
  <major>.5  HEVC and audio (AC-4 with --ac4-from, else AAC) in another MMTP
             session; no hint track, movie fragment metadata after the samples,
             aggregated audio samples, the MPT in a PA message, a signed and
             gzipped USBD, signalling split over several packets
"""
import argparse
import datetime
import gzip
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile

LLS_ADDR, LLS_PORT = "224.0.23.60", 4937
SRC_ADDR = "10.0.0.1"
CHUNK = 1400


def ip4(s):
    return bytes(int(x) for x in s.split("."))


def udp_packet(dst, port, payload, src=SRC_ADDR):
    """IPv4 + UDP (no UDP checksum, as broadcast gear commonly sends)."""
    ulen = 8 + len(payload)
    udp = struct.pack(">HHHH", 49152, port, ulen, 0) + payload
    tot = 20 + len(udp)
    hdr = bytearray(struct.pack(">BBHHHBBH4s4s", 0x45, 0, tot, 0, 0x4000, 16, 17, 0, ip4(src), ip4(dst)))
    s = sum(struct.unpack(">10H", bytes(hdr)))
    while s >> 16:
        s = (s & 0xFFFF) + (s >> 16)
    struct.pack_into(">H", hdr, 10, ~s & 0xFFFF)
    return bytes(hdr) + udp


def lct_packets(dst, port, tsi, toi, data, codepoint):
    """ALC/LCT packets as profiled by A/331 ROUTE: TSI and TOI 32 bit, EXT_TOL (24 bit),
    32-bit start offset as the FEC payload ID; B (close object) on the last one."""
    out = []
    n = len(data)
    assert n < (1 << 24)
    off = 0
    while True:
        piece = data[off:off + CHUNK]
        last = off + len(piece) >= n
        hdr = struct.pack(">BBBBIII", 0x12, 0xA0 | (1 if last else 0), 5, codepoint, 0, tsi, toi)
        hdr += bytes([194]) + n.to_bytes(3, "big") + struct.pack(">I", off)
        out.append(udp_packet(dst, port, hdr + piece))
        off += len(piece)
        if last:
            return out


def lls_signed(services, version):
    """A/331:2023 6.7: the SLT (and SystemTime) inside a SignedMultiTable, the
    only copy sent; the CMS signature here is a stand-in."""
    slt = gzip.compress(slt_xml(services).encode(), mtime=0)
    st = gzip.compress(b'<SystemTime xmlns="tag:atsc.org,2016:XMLSchemas/ATSC3/Delivery/SYSTIME/1.0/" '
                       b'currentUtcOffset="37" utcLocalOffset="-PT5H" dsStatus="false"/>', mtime=0)
    body = bytes([0xFE, 0, 0, version & 0xFF, 2])
    for tid, t in ((1, slt), (3, st)):
        body += bytes([tid, version & 0xFF]) + struct.pack(">H", len(t)) + t
    sig = bytes((i * 13 + 7) & 0xFF for i in range(1200))
    body += struct.pack(">H", len(sig)) + sig
    return udp_packet(LLS_ADDR, LLS_PORT, body)


def slt_xml(services):
    x = ['<?xml version="1.0" encoding="UTF-8"?>',
         '<SLT xmlns="tag:atsc.org,2016:XMLSchemas/ATSC3/Delivery/SLT/1.0/" bsid="8086">']
    for s in services:
        prot = ' protected="true"' if s["protected"] else ""
        x.append(f'  <Service serviceId="{s["id"]}" globalServiceID="urn:atsc:serviceid:n8hm_{s["id"]}" '
                 f'sltSvcSeqNum="0" majorChannelNo="{s["major"]}" minorChannelNo="{s["minor"]}" '
                 f'serviceCategory="1" shortServiceName="{s["name"]}"{prot}>')
        x.append(f'    <BroadcastSvcSignaling slsProtocol="{s.get("proto", 1)}" slsMajorProtocolVersion="1" '
                 f'slsMinorProtocolVersion="0" slsDestinationIpAddress="{s["ip"]}" '
                 f'slsDestinationUdpPort="{s["port"]}" slsSourceIpAddress="{SRC_ADDR}"/>')
        x.append('  </Service>')
    x.append('</SLT>')
    return "\n".join(x)


def lls_slt(services, version):
    body = gzip.compress(slt_xml(services).encode(), mtime=0)
    return udp_packet(LLS_ADDR, LLS_PORT, bytes([1, 0, 0, version & 0xFF]) + body)


def mpd_for(svc, comps, ast, seg_dur_s, timescale, seg_ticks):
    """A live-profile, number-based MPD like the ones ATSC 3.0 stations send."""
    x = ['<?xml version="1.0" encoding="UTF-8"?>',
         '<MPD xmlns="urn:mpeg:dash:schema:mpd:2011" xmlns:cenc="urn:mpeg:cenc:2013" type="dynamic" '
         'profiles="urn:mpeg:dash:profile:isoff-live:2011" '
         f'availabilityStartTime="{ast}" minimumUpdatePeriod="PT10S" timeShiftBufferDepth="PT20S" '
         f'maxSegmentDuration="PT{seg_dur_s:.3f}S" minBufferTime="PT2S" suggestedPresentationDelay="PT2S">',
         '  <Period id="P0" start="PT0S">']
    for c in comps:
        lang = f' lang="{c["lang"]}"' if c.get("lang") else ""
        x.append(f'    <AdaptationSet id="{c["tsi"]}" contentType="{c["kind"]}" mimeType="{c["kind"]}/mp4" '
                 f'segmentAlignment="true" startWithSAP="1"{lang}>')
        if svc["protected"]:
            x.append('      <ContentProtection schemeIdUri="urn:mpeg:dash:mp4protection:2011" value="cenc" '
                     'cenc:default_KID="00000000-0000-0000-0000-000000000000"/>')
            x.append('      <ContentProtection schemeIdUri="urn:uuid:edef8ba9-79d6-4ace-a3c8-27dcd51d21ed"/>')
        if c["kind"] == "audio":
            x.append('      <Role schemeIdUri="urn:mpeg:dash:role:2011" value="main"/>')
        x.append(f'      <SegmentTemplate timescale="{timescale}" duration="{seg_ticks}" startNumber="1" '
                 f'initialization="{c["init"]}" media="{c["media"]}"/>')
        extra = (f' width="{c["w"]}" height="{c["h"]}" frameRate="30000/1001" sar="1:1"' if c["kind"] == "video"
                 else ' audioSamplingRate="48000"')
        x.append(f'      <Representation id="{c["rep"]}" codecs="{c["codecs"]}" bandwidth="{c["bw"]}"{extra}/>')
        x.append('    </AdaptationSet>')
    x += ['  </Period>', '</MPD>']
    return "\n".join(x)


def stsid_for(svc, comps, afdt=False):
    x = ['<?xml version="1.0" encoding="UTF-8"?>',
         '<S-TSID xmlns="tag:atsc.org,2016:XMLSchemas/ATSC3/Delivery/S-TSID/1.0/">',
         f'  <RS dIpAddr="{svc["ip"]}" dport="{svc["port"]}" sIpAddr="{SRC_ADDR}">']
    for c in comps:
        tmpl = c["media"].replace("$Number$", "$TOI$")
        x += [f'    <LS tsi="{c["tsi"]}" bw="{c["bw"]}">',
              '      <SrcFlow rt="true">',
              '        <EFDT>',
              (f'          <FDT-Instance xmlns="urn:ietf:params:xml:ns:fdt" '
               f'xmlns:afdt="tag:atsc.org,2016:XMLSchemas/ATSC3/Delivery/ATSC-FDT/1.0/" Expires="4000000000" '
               f'afdt:efdtVersion="1" afdt:maxTransportSize="4000000" afdt:fileTemplate="{tmpl}">' if afdt else
               f'          <FDT-Instance xmlns="urn:ietf:params:xml:ns:fdt" Expires="4000000000" '
               f'FileTemplate="{tmpl}">'),
              f'            <File Content-Location="{c["init"]}" TOI="4294967295"/>',
              '          </FDT-Instance>',
              '        </EFDT>',
              f'        <ContentInfo><MediaInfo repId="{c["rep"]}" contentType="{c["kind"]}"/></ContentInfo>',
              '        <Payload codePoint="8" formatId="1" frag="0" order="true"/>',
              '      </SrcFlow>',
              '    </LS>']
    x += ['  </RS>', '</S-TSID>']
    return "\n".join(x)


def usbd_for(svc):
    return ('<?xml version="1.0" encoding="UTF-8"?>\n'
            '<BundleDescriptionROUTE xmlns="tag:atsc.org,2016:XMLSchemas/ATSC3/Delivery/ROUTEUSD/1.0/">\n'
            f'  <UserServiceDescription serviceId="{svc["id"]}">\n'
            f'    <Name lang="eng">{svc["name"]}</Name>\n'
            '    <DeliveryMethod><BroadcastAppService><BasePattern>v-</BasePattern></BroadcastAppService>'
            '</DeliveryMethod>\n'
            '  </UserServiceDescription>\n</BundleDescriptionROUTE>')


def sls_envelope(svc, mpd, stsid, usbd, signed=False):
    b = f"N8HM-boundary-{svc['id']}"
    parts = [("application/mbms-envelope+xml", "envelope.xml",
              '<?xml version="1.0" encoding="UTF-8"?>\n<metadataEnvelope xmlns="urn:3gpp:metadata:2005:MBMS:envelope">'
              '<item metadataURI="usbd.xml" version="1" contentType="application/route-usd+xml"/>'
              '<item metadataURI="stsid.xml" version="1" contentType="application/route-s-tsid+xml"/>'
              '<item metadataURI="manifest.mpd" version="1" contentType="application/dash+xml"/>'
              '</metadataEnvelope>'),
             ("application/route-usd+xml", "usbd.xml", usbd),
             ("application/route-s-tsid+xml", "stsid.xml", stsid),
             ("application/dash+xml", "MPD.xml" if signed else "manifest.mpd", mpd)]
    head = f'Content-Type: multipart/related; type="application/mbms-envelope+xml"; boundary="{b}"\r\n'
    s = ""
    for ct, loc, body in parts:
        s += f"--{b}\r\nContent-Type: {ct}\r\nContent-Location: {loc}\r\n\r\n{body}\r\n"
    s += f"--{b}--\r\n"
    if not signed:
        return (head + "\r\n" + s).encode()
    # A/360: the envelope inside multipart/signed with a CMS signature part
    o = f"N8HM-sig-{svc['id']}"
    return (f'Content-Type: multipart/signed; protocol="application/pkcs7-signature"; micalg=sha-256; '
            f'boundary="{o}"\r\n\r\n--{o}\r\n{head}\r\n{s}\r\n--{o}\r\n'
            f'Content-Type: application/pkcs7-signature\r\nContent-Transfer-Encoding: base64\r\n\r\n'
            f'MIIGSAYJKoZIhvcNAQcCoIIGOTCCBjUCAQExDTALBglghkgBZQMEAgEwCwYJKoZIhvcNAQcB\r\n--{o}--\r\n').encode()


# ---- real AC-4: frames from a TS capture, packaged as fragmented MP4

def ac4_frames_from_ts(path):
    """raw_ac4_frame payloads (sync header and CRC removed) of the first PID
    whose PES payloads carry AC-4 sync frames"""
    d = open(path, "rb").read()
    pes, cur = {}, {}
    for off in range(0, len(d) - 187, 188):
        pk = d[off:off + 188]
        if pk[0] != 0x47:
            continue
        pid = (pk[1] & 0x1F) << 8 | pk[2]
        afc = (pk[3] >> 4) & 3
        if afc in (0, 2):
            continue
        q = 4 + (1 + pk[4] if afc == 3 else 0)
        if q >= 188:
            continue
        if pk[1] & 0x40:
            if cur.get(pid):
                pes.setdefault(pid, []).append(bytes(cur[pid]))
            cur[pid] = bytearray()
            if pk[q:q + 3] == b"\0\0\1":
                cur[pid] += pk[q + 9 + pk[q + 8]:]
        elif pid in cur:
            cur[pid] += pk[q:]
    for pid, v in cur.items():
        if v:
            pes.setdefault(pid, []).append(bytes(v))
    for pid in sorted(pes):
        payloads = pes[pid]
        if not any(len(b) > 2 and b[0] == 0xAC and b[1] in (0x40, 0x41) for b in payloads):
            continue
        buf = b"".join(payloads)
        frames, i = [], 0
        while i + 4 <= len(buf):
            sw = buf[i] << 8 | buf[i + 1]
            if sw not in (0xAC40, 0xAC41):
                i += 1
                continue
            hdr, ln = 4, buf[i + 2] << 8 | buf[i + 3]
            if ln == 0xFFFF:
                hdr, ln = 7, int.from_bytes(buf[i + 4:i + 7], "big")
            total = hdr + ln + (2 if sw == 0xAC41 else 0)
            if i + total > len(buf):
                break
            frames.append(buf[i + hdr:i + hdr + ln])
            i += total
        return frames
    return []


def ac4_frame_rate(frame):
    """frame rate index from the TOC (TS 103 190-2: bitstream_version,
    sequence_counter, b_wait_frames, fs_index, frame_rate_index)"""
    bits = int.from_bytes(frame[:4], "big")
    pos = [32]

    def get(n):
        pos[0] -= n
        return (bits >> pos[0]) & ((1 << n) - 1)
    if get(2) == 3:
        get(2)  # variable_bits(2), short streams never need more
    get(10)
    if get(1):
        if get(3):
            get(2)
    get(1)
    return get(4)


# frame durations in 1/240000 s for frame_rate_index 0..13
AC4_TICKS = [10010, 10000, 9600, 8008, 8000, 5005, 5000, 4800, 4004, 4000, 2400, 2002, 2000, 10240]


def box(kind, *parts):
    body = b"".join(parts)
    return struct.pack(">I", 8 + len(body)) + kind + body


def fullbox(kind, version, flags, *parts):
    return box(kind, struct.pack(">I", version << 24 | flags), *parts)


def ac4_init_segment(channels=2):
    timescale = 240000
    entry = box(b"ac-4", b"\0" * 6, struct.pack(">H", 1), b"\0" * 8,
                struct.pack(">HHHHI", channels, 16, 0, 0, 48000 << 16))
    stbl = box(b"stbl", fullbox(b"stsd", 0, 0, struct.pack(">I", 1), entry),
               fullbox(b"stts", 0, 0, struct.pack(">I", 0)), fullbox(b"stsc", 0, 0, struct.pack(">I", 0)),
               fullbox(b"stsz", 0, 0, struct.pack(">II", 0, 0)), fullbox(b"stco", 0, 0, struct.pack(">I", 0)))
    dinf = box(b"dinf", fullbox(b"dref", 0, 0, struct.pack(">I", 1), fullbox(b"url ", 0, 1)))
    minf = box(b"minf", fullbox(b"smhd", 0, 0, struct.pack(">HH", 0, 0)), dinf, stbl)
    mdia = box(b"mdia", fullbox(b"mdhd", 0, 0, struct.pack(">IIIIHH", 0, 0, timescale, 0, 0x55C4, 0)),
               fullbox(b"hdlr", 0, 0, struct.pack(">I", 0), b"soun", b"\0" * 12, b"Sound\0"), minf)
    tkhd = fullbox(b"tkhd", 0, 7, struct.pack(">IIIII", 0, 0, 1, 0, 0), b"\0" * 8,
                   struct.pack(">hhhH", 0, 0, 0x0100, 0), struct.pack(">9I", 0x10000, 0, 0, 0, 0x10000, 0, 0, 0,
                                                                    0x40000000), struct.pack(">II", 0, 0))
    mvhd = fullbox(b"mvhd", 0, 0, struct.pack(">IIII", 0, 0, timescale, 0), struct.pack(">IH", 0x10000, 0x0100),
                   b"\0" * 10, struct.pack(">9I", 0x10000, 0, 0, 0, 0x10000, 0, 0, 0, 0x40000000), b"\0" * 24,
                   struct.pack(">I", 2))
    mvex = box(b"mvex", fullbox(b"trex", 0, 0, struct.pack(">IIIII", 1, 1, 0, 0, 0)))
    ftyp = box(b"ftyp", b"iso6", struct.pack(">I", 0), b"iso6dash")
    return ftyp + box(b"moov", mvhd, box(b"trak", tkhd, mdia), mvex)


def ac4_media_segment(seq, base_ticks, frames, ticks):
    def moof(data_offset):
        tb = struct.pack(">I", len(frames)) + struct.pack(">i", data_offset)
        for fr in frames:
            tb += struct.pack(">II", ticks, len(fr))
        traf = box(b"traf", fullbox(b"tfhd", 0, 0x020000, struct.pack(">I", 1)),
                   fullbox(b"tfdt", 1, 0, struct.pack(">Q", base_ticks)),
                   fullbox(b"trun", 0, 0x000301, tb))
        return box(b"moof", fullbox(b"mfhd", 0, 0, struct.pack(">I", seq)), traf)
    m = moof(0)
    m = moof(len(m) + 8)  # data offset: from the moof start to the mdat payload
    return box(b"styp", b"msdh", struct.pack(">I", 0), b"msdhmsix") + m + box(b"mdat", *frames)


# ---- MMT (ISO/IEC 23008-1 as profiled by A/331 7.2 and 8.1.2)

NTP_UNIX = 2208988800  # seconds from 1900 (NTP) to 1970


def boxes(d):
    """(type, start, size, header size) of the boxes in d"""
    out, i = [], 0
    while i + 8 <= len(d):
        sz, t = struct.unpack(">I4s", d[i:i + 8])
        h = 8
        if sz == 1:
            sz, h = struct.unpack(">Q", d[i + 8:i + 16])[0], 16
        elif sz == 0:
            sz = len(d) - i
        if sz < h or i + sz > len(d):
            break
        out.append((t, i, sz, h))
        i += sz
    return out


def child(d, t):
    """(whole box, body, start) of the first box of type t in d"""
    for bt, i, sz, h in boxes(d):
        if bt == t:
            return d[i:i + sz], d[i + h:i + sz], i
    return None, None, -1


def track_info(init):
    _, moov, _ = child(init, b"moov")
    _, trak, _ = child(moov, b"trak")
    _, tkhd, _ = child(trak, b"tkhd")
    tid = struct.unpack(">I", tkhd[12:16] if tkhd[0] == 0 else tkhd[20:24])[0]
    _, mdia, _ = child(trak, b"mdia")
    _, mdhd, _ = child(mdia, b"mdhd")
    ts = struct.unpack(">I", mdhd[12:16] if mdhd[0] == 0 else mdhd[20:24])[0]
    elst_mt = 0
    _, edts, _ = child(trak, b"edts")
    if edts:
        _, elst, _ = child(edts, b"elst")
        if elst and struct.unpack(">I", elst[4:8])[0] >= 1:
            elst_mt = struct.unpack(">q", elst[16:24])[0] if elst[0] == 1 else struct.unpack(">i", elst[12:16])[0]
    trex = (0, 0, 0)
    _, mvex, _ = child(moov, b"mvex")
    if mvex:
        _, tx, _ = child(mvex, b"trex")
        if tx:
            trex = struct.unpack(">III", tx[12:24])
    return dict(id=tid, ts=ts, elst=elst_mt, trex=trex)


def segment_samples(seg, info):
    """the samples of a one-track fragmented-MP4 segment: tfhd fields, trun
    version/flags, [(size, duration, flags, cto, data)], tfdt"""
    moof, moof_body, moof_at = child(seg, b"moof")
    _, traf, _ = child(moof_body, b"traf")
    _, tfhd, _ = child(traf, b"tfhd")
    fl = struct.unpack(">I", tfhd[0:4])[0] & 0xFFFFFF
    o, sdi = 8, None
    dd, ds, df = info["trex"]
    if fl & 1:
        o += 8
    if fl & 2:
        sdi = struct.unpack(">I", tfhd[o:o + 4])[0]
        o += 4
    if fl & 8:
        dd = struct.unpack(">I", tfhd[o:o + 4])[0]
        o += 4
    if fl & 0x10:
        ds = struct.unpack(">I", tfhd[o:o + 4])[0]
        o += 4
    if fl & 0x20:
        df = struct.unpack(">I", tfhd[o:o + 4])[0]
        o += 4
    _, tfdt, _ = child(traf, b"tfdt")
    base = struct.unpack(">Q", tfdt[4:12])[0] if tfdt[0] == 1 else struct.unpack(">I", tfdt[4:8])[0]
    _, trun, _ = child(traf, b"trun")
    ver, rf = trun[0], struct.unpack(">I", trun[0:4])[0] & 0xFFFFFF
    n = struct.unpack(">I", trun[4:8])[0]
    o, data_off, first = 8, 0, None
    if rf & 1:
        data_off = struct.unpack(">i", trun[o:o + 4])[0]
        o += 4
    if rf & 4:
        first = struct.unpack(">I", trun[o:o + 4])[0]
        o += 4
    samples, pos = [], moof_at + data_off
    for i in range(n):
        dur, size, flags, cto = dd, ds, (first if i == 0 and first is not None else df), 0
        if rf & 0x100:
            dur = struct.unpack(">I", trun[o:o + 4])[0]
            o += 4
        if rf & 0x200:
            size = struct.unpack(">I", trun[o:o + 4])[0]
            o += 4
        if rf & 0x400:
            flags = struct.unpack(">I", trun[o:o + 4])[0]
            o += 4
        if rf & 0x800:
            cto = struct.unpack(">i" if ver else ">I", trun[o:o + 4])[0]
            o += 4
        samples.append((size, dur, flags, cto, seg[pos:pos + size]))
        pos += size
    return dict(tfhd_flags=fl, sdi=sdi, dd=dd, ds=ds, df=df, ver=ver, rf=rf, first=first, base=base,
                samples=samples)


def mpu_metadata(init, info, asset_id, seq, hint):
    """MPU metadata: ftyp + mmpu + moov (the media track; with the MMT hint
    track when hint)"""
    ftyp = box(b"ftyp", b"mpuf", struct.pack(">I", 0), b"mpufisom")
    mmpu = fullbox(b"mmpu", 0, 0, bytes([0x80]), struct.pack(">III", seq, 0, len(asset_id)), asset_id)
    _, moov, _ = child(init, b"moov")
    parts = []
    for t, i, sz, h in boxes(moov):
        if t in (b"mvhd", b"trak"):
            parts.append(moov[i:i + sz])
    hid = info["id"] + 1
    trex_media = fullbox(b"trex", 0, 0, struct.pack(">IIIII", info["id"], 1, *info["trex"]))
    mvex = [trex_media]
    if hint:
        tkhd = fullbox(b"tkhd", 0, 3, struct.pack(">IIIII", 0, 0, hid, 0, 0), b"\0" * 8,
                       struct.pack(">hhhH", 0, 0, 0, 0),
                       struct.pack(">9I", 0x10000, 0, 0, 0, 0x10000, 0, 0, 0, 0x40000000), struct.pack(">II", 0, 0))
        entry = box(b"mmth", b"\0" * 6, struct.pack(">H", 1), struct.pack(">HHBH", 1, 1, 0xC0, 0))
        stbl = box(b"stbl", fullbox(b"stsd", 0, 0, struct.pack(">I", 1), entry),
                   fullbox(b"stts", 0, 0, struct.pack(">I", 0)), fullbox(b"stsc", 0, 0, struct.pack(">I", 0)),
                   fullbox(b"stsz", 0, 0, struct.pack(">II", 0, 0)), fullbox(b"stco", 0, 0, struct.pack(">I", 0)))
        dinf = box(b"dinf", fullbox(b"dref", 0, 0, struct.pack(">I", 1), fullbox(b"url ", 0, 1)))
        minf = box(b"minf", fullbox(b"hmhd", 0, 0, struct.pack(">HHIII", 1500, 1400, 0, 0, 0)), dinf, stbl)
        mdia = box(b"mdia", fullbox(b"mdhd", 0, 0, struct.pack(">IIIIHH", 0, 0, info["ts"], 0, 0x55C4, 0)),
                   fullbox(b"hdlr", 0, 0, struct.pack(">I", 0), b"hint", b"\0" * 12, b"MMT hint\0"), minf)
        parts.append(box(b"trak", tkhd, box(b"tref", box(b"hint", struct.pack(">I", info["id"]))), mdia))
        mvex += [fullbox(b"trep", 0, 0, struct.pack(">I", info["id"])),
                 fullbox(b"trex", 0, 0, struct.pack(">IIIII", hid, 1, 0, 0, 0))]
    return ftyp + mmpu + box(b"moov", *parts, box(b"mvex", *mvex))


def mpu_fragment_metadata(info, seg, hint):
    """movie fragment metadata: moof (decode time 0, as MPUs start at 0; a
    hint traf when hint) and the mdat header"""
    tid = info["id"]
    smp = seg["samples"]
    total = sum(x[0] for x in smp)

    def moof(data_off):
        fl = (seg["tfhd_flags"] & ~1) | 0x20000
        tf = struct.pack(">I", tid)
        if fl & 2:
            tf += struct.pack(">I", seg["sdi"])
        if fl & 8:
            tf += struct.pack(">I", seg["dd"])
        if fl & 0x10:
            tf += struct.pack(">I", seg["ds"])
        if fl & 0x20:
            tf += struct.pack(">I", seg["df"])
        rf = seg["rf"] | 1
        tr = struct.pack(">Ii", len(smp), data_off)
        if rf & 4:
            tr += struct.pack(">I", smp[0][2])
        for size, dur, flags, cto, _ in smp:
            if rf & 0x100:
                tr += struct.pack(">I", dur)
            if rf & 0x200:
                tr += struct.pack(">I", size)
            if rf & 0x400:
                tr += struct.pack(">I", flags)
            if rf & 0x800:
                tr += struct.pack(">i" if seg["ver"] else ">I", cto)
        trafs = [box(b"traf", fullbox(b"tfhd", 0, fl, tf), fullbox(b"tfdt", 1, 0, struct.pack(">Q", 0)),
                     fullbox(b"trun", seg["ver"], rf, tr))]
        if hint:
            trafs.append(box(b"traf", fullbox(b"tfhd", 0, 0x20018, struct.pack(">III", tid + 1, smp[0][1], 0)),
                             fullbox(b"trun", 0, 1, struct.pack(">Ii", len(smp), data_off + total))))
        return box(b"moof", fullbox(b"mfhd", 0, 0, struct.pack(">I", 1)), *trafs)
    m = moof(0)
    m = moof(len(m) + 8)
    return m + struct.pack(">I4s", 8 + total, b"mdat")


def mpu_presentation_time(info, seg):
    """seconds on the media timeline of the MPU's first sample in presentation order"""
    dts, best = 0, None
    for size, dur, flags, cto, _ in seg["samples"]:
        ct = dts + cto
        best = ct if best is None else min(best, ct)
        dts += dur
    return (seg["base"] + best - info["elst"]) / info["ts"]


class MmtpSession:
    """MMTP packets (version 1, packet counter, QoS fields) of one session.
    packet() gives a placeholder; the header is made when the packet goes out
    (build), so that sequence numbers and counters follow the sending order."""

    def __init__(self, dst, port, ntp0):
        self.dst, self.port, self.ntp0 = dst, port, ntp0
        self.counter, self.psn = 0, {}

    def packet(self, pid, ptype, payload, t, rap=False):
        return (self, pid, ptype, payload, rap)

    def build(self, pid, ptype, payload, rap, t):
        psn = self.psn.get(pid, 0)
        self.psn[pid] = psn + 1
        ntp = self.ntp0 + t
        ts = (int(ntp) & 0xFFFF) << 16 | int((ntp % 1.0) * 65536)
        hdr = struct.pack(">BBHIII", 0x60 | (0x02 if rap else 0), ptype & 0xF, pid, ts, psn & 0xFFFFFFFF,
                          self.counter & 0xFFFFFFFF) + b"\xa4\x00"
        self.counter += 1
        return udp_packet(self.dst, self.port, hdr + payload)


def mpu_payload(ft, fi, agg, fc, seq, data, timed=1):
    body = struct.pack(">BBI", ft << 4 | timed << 3 | fi << 1 | agg, fc, seq) + data
    return struct.pack(">H", len(body)) + body


def mpu_object_payloads(ft, seq, data, room):
    """MPU metadata / movie fragment metadata, in fragments when large"""
    pieces = [data[i:i + room] for i in range(0, len(data), room)] or [b""]
    out = []
    for k, pc in enumerate(pieces):
        fi = 0 if len(pieces) == 1 else 1 if k == 0 else 3 if k == len(pieces) - 1 else 2
        out.append(mpu_payload(ft, fi, 0, len(pieces) - 1 - k, seq, pc))
    return out


def mfu_payloads(seq, seg, hint, room, aggregate=False):
    """one MFU per sample, split over packets (fragments carry the DU header
    with their offset), or several whole MFUs per packet when aggregate"""
    out, off, agg = [], 8, []
    for i, (size, dur, flags, cto, data) in enumerate(seg["samples"]):
        du = data
        if hint:  # MMTHSample: sequence, trackrefindex, fragment, sample, priority, dependency, offset, length
            du = struct.pack(">IbIIBBII", i, 1, 1, i + 1, 1, 0, off, size) + struct.pack(">I4sBH", 11, b"muli", 0,
                                                                                         0) + data
        off += size
        if aggregate and len(du) + 16 < room:
            unit = struct.pack(">IIIBB", 1, i + 1, 0, 1, 0) + du
            if agg and sum(len(u) + 2 for u in agg) + len(unit) + 2 > room:
                out.append(mpu_payload(2, 0, 1, 0, seq, b"".join(struct.pack(">H", len(u)) + u for u in agg)))
                agg = []
            agg.append(unit)
            continue
        pieces = [du[k:k + room - 14] for k in range(0, len(du), room - 14)] or [b""]
        pos = 0
        for k, pc in enumerate(pieces):
            fi = 0 if len(pieces) == 1 else 1 if k == 0 else 3 if k == len(pieces) - 1 else 2
            out.append(mpu_payload(2, fi, 0, len(pieces) - 1 - k, seq,
                                   struct.pack(">IIIBB", 1, i + 1, pos, 1, 0) + pc))
            pos += len(pc)
    if agg:
        out.append(mpu_payload(2, 0, 1, 0, seq, b"".join(struct.pack(">H", len(u)) + u for u in agg)))
    return out


def mp_table(table_id, version, assets, package=None):
    """MP_table: assets with their location (same session, or another one)
    and MPU_timestamp_descriptors"""
    b = bytes([0xFC | 0x01])  # reserved, MP_table_mode 1 (subset)
    if table_id in (0x20, 0x11):
        b += bytes([len(package)]) + package + struct.pack(">H", 0)
    b += bytes([len(assets)])
    for a in assets:
        aid = a["asset_id"]
        b += bytes([0]) + struct.pack(">II", 0, len(aid)) + aid + a["type"] + bytes([0xFC])
        if a.get("session"):
            b += bytes([1, 0x01]) + ip4(SRC_ADDR) + ip4(a["session"][0]) + struct.pack(">HH", a["session"][1], a["pid"])
        else:
            b += bytes([1, 0x00]) + struct.pack(">H", a["pid"])
        desc = b""
        if a.get("pts"):
            e = b"".join(struct.pack(">IQ", s, int(t * (1 << 32))) for s, t in a["pts"])
            desc = struct.pack(">HB", 0x0001, len(e)) + e
        b += struct.pack(">H", len(desc)) + desc
    return bytes([table_id, version]) + struct.pack(">H", len(b)) + b


def mpt_message(table):
    return struct.pack(">HBH", table[0], table[1], len(table)) + table


def pa_message(version, tables):
    hdr = bytes([len(tables)]) + b"".join(t[0:2] + t[2:4] for t in tables)
    body = hdr + b"".join(tables)
    return struct.pack(">HBI", 0x0000, version, len(body)) + body


def atsc3_message(service_id, ctype, cversion, content, gz=False, uri=b""):
    if gz:
        content = gzip.compress(content, mtime=0)
    body = struct.pack(">HHBB", service_id, ctype, cversion, 2 if gz else 1) + bytes([len(uri)]) + uri
    body += struct.pack(">I", len(content)) + content
    return struct.pack(">HBI", 0x8100, cversion, len(body)) + body


def signed_message(inner, version):
    sig = bytes((i * 29 + 3) & 0xFF for i in range(256))  # stands in for the A/360 CMS signature
    body = inner + struct.pack(">H", len(sig)) + sig
    return struct.pack(">HBI", 0x8101, version, len(body)) + body


def signalling_payloads(msg, room):
    """one signalling message per MMTP payload, in fragments when it does not fit"""
    pieces = [msg[i:i + room] for i in range(0, len(msg), room)]
    out = []
    for k, pc in enumerate(pieces):
        fi = 0 if len(pieces) == 1 else 1 if k == 0 else 3 if k == len(pieces) - 1 else 2
        out.append(bytes([fi << 6, len(pieces) - 1 - k]) + pc)
    return out


def usbd_mmt(svc, assets, package):
    x = ['<?xml version="1.0" encoding="UTF-8"?>',
         '<BundleDescriptionMMT xmlns="tag:atsc.org,2016:XMLSchemas/ATSC3/Delivery/MMTUSD/1.0/">',
         f'<UserServiceDescription serviceId="{svc["id"]}">',
         f'<Name lang="eng">{svc["name"]}</Name>',
         f'<MPUComponent mmtPackageId="{package.decode()}"/>']
    for a in assets:
        ct = 1 if a["kind"] == "video" else 0
        x.append(f'<ComponentInfo componentType="{ct}" componentRole="0" componentProtectedFlag="false" '
                 f'componentId="{a["asset_id"].decode()}" componentName="{a["name"]}"/>')
    x += ['</UserServiceDescription>', '</BundleDescriptionMMT>']
    return "\n".join(x).encode()


def aspd(assets):
    """audio_stream_properties_descriptor (A/331 Table 7.22): one presentation
    per asset with its language"""
    auds = [a for a in assets if a["kind"] == "audio"]
    b = bytes([len(auds)])
    for a in auds:
        lang = a["lang"].encode()
        b += struct.pack(">I", len(a["asset_id"])) + a["asset_id"] + a["type"] + bytes([1, 0x3F])
        b += bytes([0, 0x44, 0x02, 0x02, 0, len(lang)]) + lang  # id; profile+language present; profile, channels
    return struct.pack(">HH", 0x0009, len(b)) + b


def mmt_service(svc, assets, nseg, seg_dur, ntp0, at, style):
    """the packets of an MMT service: per asset one MPU per DASH segment"""
    sess = MmtpSession(svc["ip"], svc["port"], ntp0)
    others = {}
    for a in assets:
        if a.get("session") and a["session"] not in others:
            others[a["session"]] = MmtpSession(a["session"][0], a["session"][1], ntp0)
    package = f"{svc['name']}-PKG".encode()
    room = 1400 - 18 - 8
    sig_room = 520 if style == 2 else 1300
    ver = [0]

    def sig(t, msg, pid=0, session=None):
        s = session or sess
        at(t, [s.packet(pid, 2, p, t) for p in signalling_payloads(msg, sig_room)])

    total = nseg * seg_dur + 1.0
    usbd = usbd_mmt(svc, assets, package)
    t = 0.0
    while t < total:
        n = min(nseg, int(t / seg_dur) + 1)
        if style == 1:
            sig(t, mpt_message(mp_table(0x20, 1, assets, package)))
            sig(t, atsc3_message(svc["id"], 0x0001, 1, usbd))
        else:
            for a in assets:
                a["pts"] = [(n + k, a["mpu_pts"][n + k - 1]) for k in (0, 1) if n + k <= nseg]
            sig(t, pa_message(1, [mp_table(0x20, (n & 0xFF), assets, package)]))
            sig(t, signed_message(atsc3_message(svc["id"], 0x0001, 1, usbd, gz=True), 1))
        sig(t, atsc3_message(svc["id"], 0x0009, 1, aspd(assets)))
        t += 0.5
    for a in assets:
        s = others.get(a.get("session"), sess)
        for n in range(1, nseg + 1):
            seg = a["segments"][n - 1]
            t0 = (n - 1) * seg_dur + 0.2
            if style == 1:  # the MPU's timestamp just before it, and again halfway through
                sub = mp_table(0x11 + a["index"], n & 0xFF, [dict(a, pts=[(n, a["mpu_pts"][n - 1])])], package)
                sig(t0 - 0.02, mpt_message(sub), a["pid"], s)
                sig(t0 + seg_dur / 2, mpt_message(sub), a["pid"], s)
            meta = mpu_object_payloads(0, n, mpu_metadata(a["init"], a["info"], a["asset_id"], n, style == 1), room)
            frag = mpu_object_payloads(1, n, mpu_fragment_metadata(a["info"], seg, style == 1), room)
            mfus = mfu_payloads(n, seg, style == 1, room, aggregate=style == 2 and a["kind"] == "audio")
            seq = meta + frag + mfus if style == 1 else meta + mfus + frag  # style 2: metadata after the samples
            span = seg_dur * 0.9
            at(t0, [s.packet(a["pid"], 0, p, t0 + span * i / len(seq), rap=i == 0) for i, p in enumerate(seq)],
               spread=span)


def encode(tmp, seconds, size, vcodec):
    """DASH: one video and two audio representations, 2-second segments."""
    w, h = size.split("x")
    out = os.path.join(tmp, "dash")
    os.makedirs(out)
    if vcodec == "hevc":
        v = ["-c:v", "libx265", "-preset", "ultrafast", "-tag:v", "hvc1",
             "-x265-params", "keyint=60:min-keyint=60:scenecut=0:repeat-headers=1:log-level=error"]
    else:
        v = ["-c:v", "libx264", "-preset", "veryfast", "-g", "60", "-keyint_min", "60", "-sc_threshold", "0"]
    cmd = ["ffmpeg", "-hide_banner", "-loglevel", "error", "-y",
           "-f", "lavfi", "-i", f"testsrc2=size={w}x{h}:rate=30000/1001:duration={seconds}",
           "-f", "lavfi", "-i", f"sine=frequency=440:sample_rate=48000:duration={seconds}",
           "-f", "lavfi", "-i", f"sine=frequency=660:sample_rate=48000:duration={seconds}",
           "-map", "0:v", "-map", "1:a", "-map", "2:a"] + v + [
           "-b:v", "3M", "-maxrate", "3.5M", "-bufsize", "3M", "-pix_fmt", "yuv420p",
           "-c:a", "aac", "-b:a", "128k", "-ac", "2",
           "-metadata:s:a:0", "language=eng", "-metadata:s:a:1", "language=spa",
           "-f", "dash", "-seg_duration", "2", "-use_template", "1", "-use_timeline", "0",
           "-init_seg_name", "init-$RepresentationID$.mp4", "-media_seg_name", "seg-$RepresentationID$-$Number$.m4s",
           "-adaptation_sets", "id=0,streams=0 id=1,streams=1 id=2,streams=2",
           os.path.join(out, "src.mpd")]
    subprocess.run(cmd, check=True)
    mpd = open(os.path.join(out, "src.mpd")).read()
    codecs = re.findall(r'<Representation id="(\d+)"[^>]*codecs="([^"]+)"', mpd)
    tmpl = re.search(r'<SegmentTemplate[^>]*timescale="(\d+)"[^>]*duration="(\d+)"', mpd)
    if not tmpl:
        sys.exit("unexpected DASH output from ffmpeg")
    return out, dict(codecs), int(tmpl.group(1)), int(tmpl.group(2))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("out")
    ap.add_argument("--major", type=int, default=35)
    ap.add_argument("--station", default="N8HM")
    ap.add_argument("--seconds", type=int, default=60)
    ap.add_argument("--size", default="1280x720")
    ap.add_argument("--vcodec", choices=["hevc", "h264"], default="hevc")
    ap.add_argument("--ac4-from", metavar="CAPTURE.ts",
                    help="take real AC-4 audio for the third service from a transport-stream capture")
    ap.add_argument("--signed", action="store_true",
                    help="signalling as A3SA-era stations send it: SLT only in a SignedMultiTable, signed SLS "
                         "envelopes, afdt:fileTemplate")
    ap.add_argument("--mmt", action="store_true", help="add two services delivered with MMT (see above)")
    a = ap.parse_args()
    if not shutil.which("ffmpeg"):
        sys.exit("needs ffmpeg")

    tmp = tempfile.mkdtemp(prefix="a3pcap-")
    try:
        dash, codecs, timescale, seg_ticks = encode(tmp, a.seconds, a.size, a.vcodec)
        seg_dur = seg_ticks / timescale
        nseg = len([f for f in os.listdir(dash) if f.startswith("seg-0-")])
        w, h = a.size.split("x")
        rd = lambda name: open(os.path.join(dash, name), "rb").read()

        services = [
            dict(id=1, minor=1, name=f"{a.station}-1", protected=False, ip=f"239.255.{a.major}.1", port=5000),
            dict(id=2, minor=2, name=f"{a.station}-DRM", protected=True, ip=f"239.255.{a.major}.2", port=5000),
            dict(id=3, minor=3, name=f"{a.station}-AC4", protected=False, ip=f"239.255.{a.major}.3", port=5000),
        ]
        if a.mmt:
            services.append(dict(id=4, minor=4, name=f"{a.station}-MMT", protected=False, proto=2,
                                 ip=f"239.255.{a.major}.4", port=5000))
            services.append(dict(id=5, minor=5, name=f"{a.station}-MMT2", protected=False, proto=2,
                                 ip=f"239.255.{a.major}.5", port=5000))
        for s in services:
            s["major"] = a.major
        video = dict(kind="video", tsi=1, rep="v0", src="0", codecs=codecs.get("0", "hvc1.1.6.L93.B0"), bw=3000000,
                     init="v-init.mp4", media="v-$Number$.m4s", w=w, h=h)
        aud_en = dict(kind="audio", tsi=2, rep="a0", src="1", codecs="mp4a.40.2", bw=128000, lang="eng",
                      init="a-eng-init.mp4", media="a-eng-$Number$.m4s")
        aud_es = dict(kind="audio", tsi=3, rep="a1", src="2", codecs="mp4a.40.2", bw=128000, lang="spa",
                      init="a-spa-init.mp4", media="a-spa-$Number$.m4s")
        aud_ac4 = dict(aud_en, codecs="ac-4.02.01.00", ac4=True)
        comps = {1: [video, aud_en, aud_es], 2: [video, aud_en], 3: [video, aud_ac4]}

        ac4_init, ac4_segments = None, None
        if a.ac4_from:
            frames = ac4_frames_from_ts(a.ac4_from)
            if not frames:
                sys.exit("no AC-4 found in " + a.ac4_from)
            ticks = AC4_TICKS[min(ac4_frame_rate(frames[0]), 13)]
            per_seg = max(1, round(seg_dur * 240000 / ticks))
            ac4_init = ac4_init_segment()
            ac4_segments = []
            k = 0
            for n in range(nseg):
                chunk = [frames[(k + i) % len(frames)] for i in range(per_seg)]
                ac4_segments.append(ac4_media_segment(n + 1, k * ticks, chunk, ticks))
                k += per_seg
            print("AC-4 from %s: %d frames, %.4f s each, %d per segment" %
                  (a.ac4_from, len(frames), ticks / 240000, per_seg))
        ast = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
        events = []  # (time, order, packet)
        order = [0]

        def at(t, pkts, spread=0.0):
            for i, p in enumerate(pkts):
                order[0] += 1
                events.append((t + spread * i / max(1, len(pkts)), order[0], p))

        total = nseg * seg_dur + 1.0
        t = 0.0
        while t < total:
            at(t, [lls_signed(services, 1) if a.signed else lls_slt(services, 1)])
            t += 1.0
        for s in services:
            if s.get("proto", 1) != 1:
                continue  # MMT: listed in the SLT only
            cl = comps[s["id"]]
            env = sls_envelope(s, mpd_for(s, cl, ast, seg_dur, timescale, seg_ticks), stsid_for(s, cl, a.signed),
                               usbd_for(s), a.signed)
            sls = lct_packets(s["ip"], s["port"], 0, 0x10001, env, 0)
            t = 0.05
            while t < total:
                at(t, sls)
                t += 1.0
            if s["protected"]:
                continue  # signalled only: the receiver must not try to play it
            for c in cl:
                real_ac4 = c.get("ac4") and ac4_segments
                if real_ac4:
                    init = ac4_init
                else:
                    init = rd(f"init-{c['src']}.mp4")
                    if c.get("ac4"):
                        init = init.replace(b"mp4a", b"ac-4").replace(b"esds", b"dac4")
                ipk = lct_packets(s["ip"], s["port"], c["tsi"], 0xFFFFFFFF, init, 8)
                t = 0.1
                while t < total:
                    at(t, ipk)
                    t += 2.0
                for n in range(1, nseg + 1):
                    data = ac4_segments[n - 1] if real_ac4 else rd(f"seg-{c['src']}-{n}.m4s")
                    # a segment goes out while the next one is being produced
                    at(n * seg_dur - seg_dur + 0.2, lct_packets(s["ip"], s["port"], c["tsi"], n, data, 8),
                       spread=seg_dur * 0.9)
        if a.mmt:
            ntp0 = datetime.datetime.now(datetime.timezone.utc).timestamp() + NTP_UNIX
            v_init = rd("init-0.mp4")

            def asset(kind, src, pid, aid, name, lang="", init=None, segs=None, session=None, index=0):
                init = init or rd(f"init-{src}.mp4")
                info = track_info(init)
                segments = [segment_samples(x, info) for x in
                            (segs or [rd(f"seg-{src}-{n}.m4s") for n in range(1, nseg + 1)])]
                return dict(kind=kind, pid=pid, asset_id=aid.encode(), name=name, lang=lang, init=init, info=info,
                            segments=segments, session=session, index=index,
                            type=(b"hvc1" if kind == "video" else b"ac-4" if init.find(b"ac-4") > 0 else b"mp4a"),
                            mpu_pts=[ntp0 + mpu_presentation_time(info, sg) for sg in segments])
            st = a.station
            mmt4 = [asset("video", "0", 0x100, f"{st}-4-video", "Video"),
                    asset("audio", "1", 0x101, f"{st}-4-audio-eng", "English", "en", index=1),
                    asset("audio", "2", 0x102, f"{st}-4-audio-spa", "Spanish", "es", index=2)]
            other = (f"239.255.{a.major}.6", 5001)
            if ac4_segments:
                aud5 = asset("audio", None, 0x201, f"{st}-5-audio-ac4", "English", "en", init=ac4_init,
                             segs=ac4_segments, session=other)
            else:
                aud5 = asset("audio", "1", 0x201, f"{st}-5-audio", "English", "en", session=other)
            mmt5 = [asset("video", "0", 0x200, f"{st}-5-video", "Video"), aud5]
            mmt_service(services[3], mmt4, nseg, seg_dur, ntp0, at, 1)
            mmt_service(services[4], mmt5, nseg, seg_dur, ntp0, at, 2)
        events.sort()
        with open(a.out, "wb") as f:
            f.write(struct.pack("<IHHiIII", 0xA1B2C3D4, 2, 4, 0, 0, 65535, 228))  # LINKTYPE_IPV4
            t0 = 1_700_000_000
            for t, _, p in events:
                if isinstance(p, tuple):  # an MMTP packet: its header now
                    p = p[0].build(*p[1:], t)
                sec = int(t)
                f.write(struct.pack("<IIII", t0 + sec, int((t - sec) * 1e6), len(p), len(p)))
                f.write(p)
        chans = ", ".join("%d.%d %s" % (s["major"], s["minor"], s["name"]) for s in services)
        print("%s: %d packets, %d segments of %.3f s, channels %s" % (a.out, len(events), nseg, seg_dur, chans))
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main()
