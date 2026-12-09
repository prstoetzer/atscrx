// SPDX-License-Identifier: GPL-3.0-or-later
#include "psip.h"

#include "common.h"

#include <algorithm>
#include <cstring>

namespace tv {

using atscrx::crc32_mpeg;

namespace {

void put_utf8(std::string& o, uint32_t c) {
    if (c == 0) return;
    if (c < 0x80) o += (char)c;
    else if (c < 0x800) {
        o += (char)(0xC0 | (c >> 6));
        o += (char)(0x80 | (c & 0x3F));
    } else {
        o += (char)(0xE0 | (c >> 12));
        o += (char)(0x80 | ((c >> 6) & 0x3F));
        o += (char)(0x80 | (c & 0x3F));
    }
}

std::string trim(std::string s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\0')) s.pop_back();
    size_t a = 0;
    while (a < s.size() && s[a] == ' ') a++;
    return s.substr(a);
}

uint64_t seckey(int table, int ext, int secno, int pid) {
    return ((uint64_t)table << 48) | ((uint64_t)(ext & 0xffff) << 32) | ((uint64_t)(secno & 0xff) << 24) |
           (uint64_t)(pid & 0x1fff);
}

const char* genre_name(int c) {
    switch (c) {
        case 0x20: return "Education";
        case 0x21: return "Entertainment";
        case 0x22: return "Movie";
        case 0x23: return "News";
        case 0x24: return "Religious";
        case 0x25: return "Sports";
        default: return nullptr;
    }
}

}  // namespace

std::string mss_text(const uint8_t* p, size_t n, bool* compressed) {
    if (compressed) *compressed = false;
    if (n < 1) return "";
    const int nstr = p[0];
    size_t pos = 1;
    std::string best, first;
    for (int i = 0; i < nstr && pos + 4 <= n; i++) {
        std::string lang((const char*)p + pos, 3);
        int nseg = p[pos + 3];
        pos += 4;
        std::string text;
        for (int k = 0; k < nseg && pos + 3 <= n; k++) {
            int comp = p[pos], mode = p[pos + 1], nb = p[pos + 2];
            pos += 3;
            if (pos + nb > n) return first;
            if (comp != 0) {
                // Huffman (A/65 Annex C) is not supported
                if (compressed) *compressed = true;
            } else if (mode == 0x3F) {  // UTF-16
                for (int j = 0; j + 1 < nb; j += 2) put_utf8(text, ((uint32_t)p[pos + j] << 8) | p[pos + j + 1]);
            } else if (mode <= 0x33) {  // high byte = mode
                for (int j = 0; j < nb; j++) put_utf8(text, ((uint32_t)mode << 8) | p[pos + j]);
            }
            pos += nb;
        }
        if (i == 0) first = text;
        if (lang == "eng" && best.empty()) best = text;
    }
    return trim(best.empty() ? first : best);
}

// ===========================================================================
PsipDb::PsipDb() : sa_([this](uint16_t pid, const uint8_t* s, size_t n) { on_section(pid, s, n); }) {
    sa_.watch(0x0000);
    sa_.watch(0x1FFB);
}

void PsipDb::reset() {
    std::lock_guard<std::mutex> lk(m_);
    sa_ = atscrx::SectionAssembler([this](uint16_t pid, const uint8_t* s, size_t n) { on_section(pid, s, n); });
    sa_.watch(0x0000);
    sa_.watch(0x1FFB);
    pat_.clear();
    pmt_.clear();
    vct_.clear();
    events_.clear();
    ett_.clear();
    eit_pids_.clear();
    ett_pids_.clear();
    seen_eit_pids_.clear();
    sec_version_.clear();
    stt_unix_ = 0;
    tsid_ = -1;
    have_vct_ = have_pat_ = false;
    version_++;
}

void PsipDb::push(const uint8_t* pkt) {
    std::lock_guard<std::mutex> lk(m_);
    sa_.push(pkt);
}

void PsipDb::on_section(uint16_t pid, const uint8_t* s, size_t n) {
    if (n < 8) return;
    const int table = s[0];
    if ((s[1] & 0x80) && crc32_mpeg(s, n) != 0) return;  // long form sections carry a CRC
    if (pid == 0x0000 && table == 0x00) parse_pat(s, n);
    else if (table == 0x02) parse_pmt(s, n);
    else if (pid == 0x1FFB) {
        if (table == 0xC7) parse_mgt(s, n);
        else if (table == 0xC8 || table == 0xC9) parse_vct(s, n);
        else if (table == 0xCD) parse_stt(s, n);
    } else if (table == 0xCB) parse_eit(pid, s, n);
    else if (table == 0xCC) parse_ett(s, n);
}

void PsipDb::parse_pat(const uint8_t* s, size_t n) {
    const int ver = (s[5] >> 1) & 31;
    const uint64_t k = seckey(0, 0, s[6], 0);
    auto it = sec_version_.find(k);
    if (it != sec_version_.end() && it->second == ver) return;
    sec_version_[k] = ver;
    tsid_ = (s[3] << 8) | s[4];
    const size_t end = n - 4;
    for (size_t p = 8; p + 4 <= end; p += 4) {
        int prog = (s[p] << 8) | s[p + 1];
        int pid = ((s[p + 2] & 0x1f) << 8) | s[p + 3];
        if (prog == 0) continue;  // network PID
        pat_[prog] = pid;
        sa_.watch((uint16_t)pid);
    }
    have_pat_ = true;
    version_++;
}

void PsipDb::parse_pmt(const uint8_t* s, size_t n) {
    const int prog = (s[3] << 8) | s[4];
    const int ver = (s[5] >> 1) & 31;
    const uint64_t k = seckey(2, prog, 0, 0);
    auto it = sec_version_.find(k);
    if (it != sec_version_.end() && it->second == ver) return;
    sec_version_[k] = ver;
    ProgramInfo pi;
    pi.number = prog;
    pi.pcr_pid = ((s[8] & 0x1f) << 8) | s[9];
    auto pat_it = pat_.find(prog);
    pi.pmt_pid = pat_it == pat_.end() ? 0 : pat_it->second;
    size_t pil = ((size_t)(s[10] & 0x0f) << 8) | s[11];
    size_t p = 12;
    // program-level descriptors: CA descriptor means scrambled
    for (size_t d = p; d + 2 <= p + pil && d + 2 <= n - 4; d += 2 + s[d + 1])
        if (s[d] == 0x09) pi.encrypted = true;
    p += pil;
    const size_t end = n - 4;
    while (p + 5 <= end) {
        EsInfo e;
        e.type = s[p];
        e.pid = ((s[p + 1] & 0x1f) << 8) | s[p + 2];
        size_t esl = ((size_t)(s[p + 3] & 0x0f) << 8) | s[p + 4];
        for (size_t d = p + 5; d + 2 <= p + 5 + esl && d + 2 + s[d + 1] <= end; d += 2 + s[d + 1]) {
            if (s[d] == 0x0A && s[d + 1] >= 3) e.lang.assign((const char*)s + d + 2, 3);
            if (s[d] == 0x09) pi.encrypted = true;
        }
        pi.es.push_back(e);
        p += 5 + esl;
    }
    pmt_[prog] = pi;
    version_++;
}

void PsipDb::parse_mgt(const uint8_t* s, size_t n) {
    const int ver = (s[5] >> 1) & 31;
    const uint64_t k = seckey(0xC7, 0, 0, 0);
    auto it = sec_version_.find(k);
    if (it != sec_version_.end() && it->second == ver) return;
    sec_version_[k] = ver;
    if (n < 11) return;
    int tables = (s[9] << 8) | s[10];
    size_t p = 11;
    for (int i = 0; i < tables && p + 11 <= n - 4; i++) {
        int type = (s[p] << 8) | s[p + 1];
        int pid = ((s[p + 2] & 0x1f) << 8) | s[p + 3];
        size_t dl = ((size_t)(s[p + 9] & 0x0f) << 8) | s[p + 10];
        if (type >= 0x0100 && type <= 0x017F) {
            eit_pids_.insert(pid);
            sa_.watch((uint16_t)pid);
        } else if ((type >= 0x0200 && type <= 0x027F) || type == 0x0004) {
            ett_pids_.insert(pid);
            sa_.watch((uint16_t)pid);
        }
        p += 11 + dl;
    }
    version_++;
}

void PsipDb::parse_vct(const uint8_t* s, size_t n) {
    const int ver = (s[5] >> 1) & 31;
    const int tsid = (s[3] << 8) | s[4];
    const uint64_t k = seckey(s[0], tsid, s[6], 0);
    auto it = sec_version_.find(k);
    if (it != sec_version_.end() && it->second == ver) return;
    sec_version_[k] = ver;
    if (n < 10) return;
    const int nch = s[9];
    size_t p = 10;
    const size_t end = n - 4;
    for (int i = 0; i < nch && p + 32 <= end; i++) {
        VChannel c;
        std::string name;
        for (int j = 0; j < 7; j++) put_utf8(name, ((uint32_t)s[p + 2 * j] << 8) | s[p + 2 * j + 1]);
        c.name = trim(name);
        c.major = ((s[p + 14] & 0x0f) << 6) | (s[p + 15] >> 2);
        c.minor = ((s[p + 15] & 0x03) << 8) | s[p + 16];
        c.tsid = (s[p + 22] << 8) | s[p + 23];
        c.program = (s[p + 24] << 8) | s[p + 25];
        c.access_controlled = s[p + 26] & 0x20;
        c.hidden = s[p + 26] & 0x10;
        c.hide_guide = s[p + 26] & 0x02;
        c.service_type = s[p + 27] & 0x3f;
        c.source_id = (s[p + 28] << 8) | s[p + 29];
        size_t dl = ((size_t)(s[p + 30] & 0x03) << 8) | s[p + 31];
        for (size_t d = p + 32; d + 2 <= p + 32 + dl && d + 2 + s[d + 1] <= end; d += 2 + s[d + 1]) {
            const uint8_t* q = s + d + 2;
            const size_t ql = s[d + 1];
            if (s[d] == 0xA0) c.long_name = mss_text(q, ql);  // extended channel name
            if (s[d] == 0xA1 && ql >= 3) {                     // service location
                int ne = q[2];
                for (int e = 0; e < ne && 3 + 6 * (size_t)e + 6 <= ql; e++) {
                    const uint8_t* x = q + 3 + 6 * e;
                    int pid = ((x[1] & 0x1f) << 8) | x[2];
                    std::string lang((const char*)x + 3, 3);
                    if (lang[0] > ' ') c.pid_lang[pid] = lang;
                }
            }
        }
        vct_[c.major * 1000 + c.minor] = c;
        p += 32 + dl;
    }
    have_vct_ = true;
    version_++;
}

void PsipDb::parse_eit(uint16_t pid, const uint8_t* s, size_t n) {
    const int source = (s[3] << 8) | s[4];
    const int ver = (s[5] >> 1) & 31;
    const uint64_t k = seckey(0xCB, source, s[6], pid);
    auto it = sec_version_.find(k);
    if (it != sec_version_.end() && it->second == ver) return;
    sec_version_[k] = ver;
    seen_eit_pids_.insert(pid);
    if (n < 10) return;
    const int nev = s[9];
    size_t p = 10;
    const size_t end = n - 4;
    auto& evs = events_[source];
    for (int i = 0; i < nev && p + 10 <= end; i++) {
        Event e;
        e.source_id = source;
        e.event_id = ((s[p] & 0x3f) << 8) | s[p + 1];
        uint32_t st = ((uint32_t)s[p + 2] << 24) | ((uint32_t)s[p + 3] << 16) | ((uint32_t)s[p + 4] << 8) | s[p + 5];
        e.start = gps_to_unix(st);
        e.duration = ((s[p + 6] & 0x0f) << 16) | (s[p + 7] << 8) | s[p + 8];
        size_t tl = s[p + 9];
        if (p + 10 + tl + 2 > end) break;
        bool comp = false;
        e.title = mss_text(s + p + 10, tl, &comp);
        if (e.title.empty() && comp) e.title = "(compressed title)";
        size_t q = p + 10 + tl;
        size_t dl = ((size_t)(s[q] & 0x0f) << 8) | s[q + 1];
        for (size_t d = q + 2; d + 2 <= q + 2 + dl && d + 2 + s[d + 1] <= end; d += 2 + s[d + 1]) {
            const uint8_t* x = s + d + 2;
            const size_t xl = s[d + 1];
            if (s[d] == 0x86) e.cc = true;
            if (s[d] == 0x87 && xl >= 1) {  // content advisory: use the rating text
                size_t r = 1;
                int regions = x[0] & 0x3f;
                for (int g = 0; g < regions && r + 2 <= xl; g++) {
                    int dims = x[r + 1];
                    r += 2 + 2 * (size_t)dims;
                    if (r >= xl) break;
                    size_t rl = x[r];
                    if (r + 1 + rl <= xl && e.rating.empty()) e.rating = mss_text(x + r + 1, rl);
                    r += 1 + rl;
                }
            }
            if (s[d] == 0xAB && xl >= 1) {
                int cnt = x[0] & 0x1f;
                for (int g = 0; g < cnt && 1 + (size_t)g < xl; g++)
                    if (const char* gn = genre_name(x[1 + g])) {
                        e.genre = gn;
                        break;
                    }
            }
        }
        auto ett = ett_.find(((uint32_t)source << 16) | ((uint32_t)e.event_id << 2) | 2u);
        if (ett != ett_.end()) e.desc = ett->second;
        // replace an overlapping older entry for the same slot
        auto old = evs.find(e.start);
        if (old != evs.end() && e.desc.empty()) e.desc = old->second.desc;
        evs[e.start] = e;
        p = q + 2 + dl;
    }
    // drop events that ended more than three hours ago
    if (stt_unix_ > 0) {
        const int64_t cutoff = stt_unix_ - 3 * 3600;
        for (auto e = evs.begin(); e != evs.end();) {
            if (e->second.end() < cutoff) e = evs.erase(e);
            else ++e;
        }
    }
    version_++;
}

void PsipDb::parse_ett(const uint8_t* s, size_t n) {
    if (n < 17) return;
    const uint32_t etm = ((uint32_t)s[9] << 24) | ((uint32_t)s[10] << 16) | ((uint32_t)s[11] << 8) | s[12];
    const int ver = (s[5] >> 1) & 31;
    const uint64_t k = ((uint64_t)0xCC << 48) | etm;
    auto it = sec_version_.find(k);
    if (it != sec_version_.end() && it->second == ver) return;
    sec_version_[k] = ver;
    std::string txt = mss_text(s + 13, n - 4 - 13);
    ett_[etm] = txt;
    // attach to a known event
    const int source = (int)(etm >> 16), evid = (int)((etm >> 2) & 0x3fff);
    if ((etm & 3) == 2) {
        auto se = events_.find(source);
        if (se != events_.end())
            for (auto& kv : se->second)
                if (kv.second.event_id == evid) kv.second.desc = txt;
    }
    version_++;
}

void PsipDb::parse_stt(const uint8_t* s, size_t n) {
    if (n < 17) return;
    uint32_t gps = ((uint32_t)s[9] << 24) | ((uint32_t)s[10] << 16) | ((uint32_t)s[11] << 8) | s[12];
    gps_utc_offset_ = s[13];
    stt_unix_ = (int64_t)gps + 315964800 - gps_utc_offset_;
    stt_wall_ = atscrx::now_seconds();
}

std::vector<VChannel> PsipDb::channels() const {
    std::lock_guard<std::mutex> lk(m_);
    std::vector<VChannel> v;
    for (auto& kv : vct_) v.push_back(kv.second);
    return v;
}

std::map<int, ProgramInfo> PsipDb::programs() const {
    std::lock_guard<std::mutex> lk(m_);
    return pmt_;
}

std::vector<Event> PsipDb::events(int source_id) const {
    std::lock_guard<std::mutex> lk(m_);
    std::vector<Event> v;
    auto it = events_.find(source_id);
    if (it != events_.end())
        for (auto& kv : it->second) v.push_back(kv.second);
    return v;
}

std::map<int, std::vector<Event>> PsipDb::all_events() const {
    std::lock_guard<std::mutex> lk(m_);
    std::map<int, std::vector<Event>> r;
    for (auto& se : events_)
        for (auto& kv : se.second) r[se.first].push_back(kv.second);
    return r;
}

std::string PsipDb::channel_desc(int source_id) const {
    std::lock_guard<std::mutex> lk(m_);
    auto it = ett_.find((uint32_t)source_id << 16);
    return it == ett_.end() ? "" : it->second;
}

int64_t PsipDb::broadcast_time() const {
    std::lock_guard<std::mutex> lk(m_);
    if (!stt_unix_) return 0;
    return stt_unix_ + (int64_t)(atscrx::now_seconds() - stt_wall_);
}

int PsipDb::tsid() const {
    std::lock_guard<std::mutex> lk(m_);
    return tsid_;
}
bool PsipDb::have_vct() const {
    std::lock_guard<std::mutex> lk(m_);
    return have_vct_;
}
bool PsipDb::have_pat() const {
    std::lock_guard<std::mutex> lk(m_);
    return have_pat_;
}
int PsipDb::eit_tables_seen() const {
    std::lock_guard<std::mutex> lk(m_);
    return (int)seen_eit_pids_.size();
}
uint64_t PsipDb::version() const {
    std::lock_guard<std::mutex> lk(m_);
    return version_;
}

// ===========================================================================
void ProgramFilter::set_program(int program) {
    program_ = program;
    pmt_pid_ = -1;
    pids_.clear();
    pat_.clear();
    sa_own_ = std::make_unique<atscrx::SectionAssembler>(
        [this](uint16_t pid, const uint8_t* s, size_t n) { on_section(pid, s, n); });
    sa_ = sa_own_.get();
    sa_->watch(0);
}

void ProgramFilter::on_section(uint16_t pid, const uint8_t* s, size_t n) {
    if (n < 12 || crc32_mpeg(s, n) != 0) return;
    if (pid == 0 && s[0] == 0x00) {
        for (size_t p = 8; p + 4 <= n - 4; p += 4) {
            int prog = (s[p] << 8) | s[p + 1];
            int ppid = ((s[p + 2] & 0x1f) << 8) | s[p + 3];
            if (prog == program_ && ppid != pmt_pid_) {
                pmt_pid_ = ppid;
                sa_->watch((uint16_t)ppid);
            }
        }
    } else if ((int)pid == pmt_pid_ && s[0] == 0x02 && ((s[3] << 8) | s[4]) == program_) {
        std::set<int> np;
        np.insert(((s[8] & 0x1f) << 8) | s[9]);  // PCR
        size_t pil = ((size_t)(s[10] & 0x0f) << 8) | s[11];
        size_t p = 12 + pil;
        while (p + 5 <= n - 4) {
            np.insert(((s[p + 1] & 0x1f) << 8) | s[p + 2]);
            p += 5 + (((size_t)(s[p + 3] & 0x0f) << 8) | s[p + 4]);
        }
        pids_ = np;
    }
}

bool ProgramFilter::push(const uint8_t* pkt, uint8_t* out) {
    if (program_ < 0 || !sa_) return false;
    const int pid = ((pkt[1] & 0x1f) << 8) | pkt[2];
    if (pid == 0 || pid == pmt_pid_) sa_->push(pkt);
    if (pid == 0) {
        if (pmt_pid_ <= 0) return false;
        // synthesised single-program PAT
        memset(out, 0xff, 188);
        out[0] = 0x47;
        out[1] = 0x40;
        out[2] = 0x00;
        out[3] = 0x10 | (pat_cc_++ & 0x0f);
        uint8_t* s = out + 5;
        out[4] = 0;
        s[0] = 0x00;
        s[1] = 0xB0;
        s[2] = 13;
        s[3] = 0x00;
        s[4] = 0x01;
        s[5] = 0xC1;
        s[6] = 0;
        s[7] = 0;
        s[8] = (uint8_t)(program_ >> 8);
        s[9] = (uint8_t)program_;
        s[10] = (uint8_t)(0xE0 | (pmt_pid_ >> 8));
        s[11] = (uint8_t)pmt_pid_;
        uint32_t crc = crc32_mpeg(s, 12);
        s[12] = (uint8_t)(crc >> 24);
        s[13] = (uint8_t)(crc >> 16);
        s[14] = (uint8_t)(crc >> 8);
        s[15] = (uint8_t)crc;
        return true;
    }
    if (pid == pmt_pid_ || pids_.count(pid)) {
        memcpy(out, pkt, 188);
        return true;
    }
    return false;
}

}  // namespace tv
