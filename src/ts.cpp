// SPDX-License-Identifier: GPL-3.0-or-later
#include "ts.h"

namespace atscrx {

void SectionAssembler::push(const uint8_t* p) {
    if (p[0] != 0x47 || (p[1] & 0x80)) return;  // no sync or transport error
    uint16_t pid = (uint16_t)(((p[1] & 0x1f) << 8) | p[2]);
    auto it = bufs_.find(pid);
    if (it == bufs_.end()) return;
    Buf& b = it->second;
    bool pusi = p[1] & 0x40;
    int afc = (p[3] >> 4) & 3;
    int cc = p[3] & 0xf;
    if (!(afc & 1)) return;
    if (b.cc >= 0 && ((b.cc + 1) & 0xf) != cc) b.active = false;  // discontinuity
    b.cc = cc;
    int off = 4;
    if (afc & 2) off += 1 + p[4];
    if (off >= 188) return;
    if (pusi) {
        int ptr = p[off];
        off++;
        if (b.active && ptr > 0 && off + ptr <= 188) {
            b.data.insert(b.data.end(), p + off, p + off + ptr);
            consume(pid, b);
        }
        off += ptr;
        b.data.clear();
        b.active = true;
    }
    if (!b.active || off >= 188) return;
    b.data.insert(b.data.end(), p + off, p + 188);
    consume(pid, b);
}

void SectionAssembler::consume(uint16_t pid, Buf& b) {
    // extract every complete section in the buffer
    size_t pos = 0;
    while (b.data.size() - pos >= 3) {
        if (b.data[pos] == 0xff) {  // stuffing
            pos = b.data.size();
            b.active = false;
            break;
        }
        size_t slen = (((size_t)b.data[pos + 1] & 0x0f) << 8) | b.data[pos + 2];
        if (b.data.size() - pos < 3 + slen) break;
        if (cb_) cb_(pid, &b.data[pos], 3 + slen);
        pos += 3 + slen;
    }
    if (pos) b.data.erase(b.data.begin(), b.data.begin() + (long)pos);
}

// ===========================================================================
const char* stream_type_name(int t) {
    switch (t) {
        case 0x01: return "MPEG-1 video";
        case 0x02: return "MPEG-2 video";
        case 0x03: case 0x04: return "MPEG audio";
        case 0x0f: return "AAC";
        case 0x1b: return "H.264";
        case 0x24: return "HEVC";
        case 0x81: return "AC-3";
        case 0x87: return "E-AC-3";
        case 0x86: return "SCTE-35";
        case 0x05: case 0x0b: case 0x0d: return "data";
        default: return "other";
    }
}

TsAnalyzer::TsAnalyzer()
    : sa_([this](uint16_t pid, const uint8_t* s, size_t len) { on_section(pid, s, len); }) {
    sa_.watch(0x0000);
    sa_.watch(0x1ffb);
    for (int& c : cc_) c = -1;
}

void TsAnalyzer::push(const uint8_t* p) {
    pkts_++;
    if (!(p[1] & 0x80)) {
        uint16_t pid = (uint16_t)(((p[1] & 0x1f) << 8) | p[2]);
        int afc = (p[3] >> 4) & 3;
        if (pid != 0x1fff && (afc & 1)) {
            int cc = p[3] & 0xf;
            if (cc_[pid] >= 0 && cc != ((cc_[pid] + 1) & 0xf) && cc != cc_[pid]) cc_err_++;
            cc_[pid] = cc;
        }
    }
    sa_.push(p);
}

static std::string utf16_to_utf8(const uint8_t* p, int nchars) {
    std::string s;
    for (int i = 0; i < nchars; i++) {
        unsigned c = (p[2 * i] << 8) | p[2 * i + 1];
        if (c == 0) break;
        if (c < 0x80) s += (char)c;
        else if (c < 0x800) {
            s += (char)(0xc0 | (c >> 6));
            s += (char)(0x80 | (c & 0x3f));
        } else {
            s += (char)(0xe0 | (c >> 12));
            s += (char)(0x80 | ((c >> 6) & 0x3f));
            s += (char)(0x80 | (c & 0x3f));
        }
    }
    while (!s.empty() && s.back() == ' ') s.pop_back();
    return s;
}

void TsAnalyzer::on_section(uint16_t pid, const uint8_t* s, size_t len) {
    if (len < 12) return;
    if (crc32_mpeg(s, len) != 0) return;  // CRC over section incl. CRC == 0
    int tid = s[0];
    if (pid == 0 && tid == 0x00) {
        bool changed = false;
        for (size_t i = 8; i + 4 <= len - 4; i += 4) {
            int prog = (s[i] << 8) | s[i + 1];
            int ppid = ((s[i + 2] & 0x1f) << 8) | s[i + 3];
            if (prog == 0) continue;
            if (pmt_pids_[prog] != ppid) changed = true;
            pmt_pids_[prog] = ppid;
            sa_.watch((uint16_t)ppid);
        }
        if (changed) report();
        return;
    }
    if (tid == 0x02) {  // PMT
        int prog = (s[3] << 8) | s[4];
        int pil = ((s[10] & 0x0f) << 8) | s[11];
        size_t i = 12 + pil;
        std::vector<std::pair<int, int>> v;
        while (i + 5 <= len - 4) {
            int st = s[i];
            int epid = ((s[i + 1] & 0x1f) << 8) | s[i + 2];
            int eil = ((s[i + 3] & 0x0f) << 8) | s[i + 4];
            v.push_back({st, epid});
            i += 5 + eil;
        }
        if (streams_[prog] != v) {
            streams_[prog] = v;
            report();
        }
        return;
    }
    if (pid == 0x1ffb && (tid == 0xc8 || tid == 0xc9)) {  // TVCT / CVCT
        int n = s[9];
        size_t i = 10;
        bool changed = false;
        for (int c = 0; c < n && i + 32 <= len - 4; c++) {
            VirtualChannel vc;
            vc.name = utf16_to_utf8(&s[i], 7);
            vc.major = ((s[i + 14] & 0x0f) << 6) | (s[i + 15] >> 2);
            vc.minor = ((s[i + 15] & 0x03) << 8) | s[i + 16];
            vc.program = (s[i + 24] << 8) | s[i + 25];
            vc.access_controlled = s[i + 26] & 0x20;
            vc.hidden = s[i + 26] & 0x10;
            vc.service_type = s[i + 27] & 0x3f;
            int dl = ((s[i + 30] & 0x03) << 8) | s[i + 31];
            auto& old = vct_[vc.program];
            if (old.name != vc.name || old.major != vc.major || old.minor != vc.minor) changed = true;
            old = vc;
            i += 32 + dl;
        }
        if (changed) report();
    }
}

void TsAnalyzer::report() {
    std::string r;
    char b[256];
    for (auto& kv : pmt_pids_) {
        int prog = kv.first;
        auto it = vct_.find(prog);
        if (it != vct_.end())
            snprintf(b, sizeof b, "  %d.%d %-8s program %d", it->second.major, it->second.minor,
                     it->second.name.c_str(), prog);
        else
            snprintf(b, sizeof b, "  program %d", prog);
        r += b;
        auto st = streams_.find(prog);
        if (st != streams_.end()) {
            r += " [";
            bool first = true;
            for (auto& e : st->second) {
                snprintf(b, sizeof b, "%s%s pid 0x%x", first ? "" : ", ", stream_type_name(e.first),
                         e.second);
                r += b;
                first = false;
            }
            r += "]";
        }
        r += "\n";
    }
    if (r.empty() || r == last_report_) return;
    last_report_ = r;
    if (on_report) on_report(r);
}

}  // namespace atscrx
