// SPDX-License-Identifier: GPL-3.0-or-later
#include "atsc3_mmt.h"

#include "common.h"
#include "xmlscan.h"

#include <sys/stat.h>
#include <zlib.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <tuple>

namespace atscrx {
namespace a3 {

namespace {

constexpr size_t kMaxDu = 16 << 20;        // one media sample (MFU)
constexpr size_t kMaxMeta = 4 << 20;       // MPU metadata / movie fragment metadata
constexpr size_t kMaxMpuBytes = 96 << 20;  // media data of one MPU
constexpr size_t kMaxSig = 1 << 20;        // one signalling message
constexpr size_t kMaxContent = 4 << 20;    // decompressed mmt_atsc3_message content
constexpr uint32_t kMaxSamples = 8192;     // samples of one MPU
constexpr size_t kMaxOpen = 4;             // MPUs being assembled per asset
constexpr size_t kMaxPts = 64;             // MPU presentation times kept per asset
constexpr size_t kMaxFlows = 512;
constexpr uint64_t kNtpSec = 1ull << 32;   // one second in 64-bit NTP time

uint16_t be16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }
uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
uint64_t be64(const uint8_t* p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }
void put32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back((uint8_t)(x >> 24));
    v.push_back((uint8_t)(x >> 16));
    v.push_back((uint8_t)(x >> 8));
    v.push_back((uint8_t)x);
}
void put64(std::vector<uint8_t>& v, uint64_t x) {
    put32(v, (uint32_t)(x >> 32));
    put32(v, (uint32_t)x);
}
void put4cc(std::vector<uint8_t>& v, const char* t) { v.insert(v.end(), t, t + 4); }
void set32(std::vector<uint8_t>& v, size_t at, uint32_t x) {
    v[at] = (uint8_t)(x >> 24);
    v[at + 1] = (uint8_t)(x >> 16);
    v[at + 2] = (uint8_t)(x >> 8);
    v[at + 3] = (uint8_t)x;
}

// bounded big-endian reader: reads past the end give 0 and clear ok
struct Rd {
    const uint8_t* p;
    size_t n, i = 0;
    bool ok = true;
    Rd(const uint8_t* p_, size_t n_) : p(p_), n(n_) {}
    bool need(size_t k) {
        if (ok && n - i < k) ok = false;
        return ok;
    }
    uint8_t u8() { return need(1) ? p[i++] : 0; }
    uint16_t u16() {
        if (!need(2)) return 0;
        i += 2;
        return be16(p + i - 2);
    }
    uint32_t u24() {
        if (!need(3)) return 0;
        i += 3;
        return (uint32_t)p[i - 3] << 16 | (uint32_t)p[i - 2] << 8 | p[i - 1];
    }
    uint32_t u32() {
        if (!need(4)) return 0;
        i += 4;
        return be32(p + i - 4);
    }
    uint64_t u64() {
        if (!need(8)) return 0;
        i += 8;
        return be64(p + i - 8);
    }
    std::string str(size_t k) {
        if (!need(k)) return "";
        i += k;
        return std::string((const char*)p + i - k, k);
    }
    void skip(size_t k) {
        if (need(k)) i += k;
    }
    size_t left() const { return ok ? n - i : 0; }
};

// ---- ISO BMFF boxes ----

struct Bx {
    char type[5] = {0};
    const uint8_t* p = nullptr;  // box start
    size_t size = 0, hdr = 0;
    const uint8_t* body() const { return p + hdr; }
    size_t body_size() const { return size - hdr; }
    bool is(const char* t) const { return !memcmp(type, t, 4); }
};

std::vector<Bx> boxes(const uint8_t* p, size_t n) {
    std::vector<Bx> v;
    size_t i = 0;
    while (n - i >= 8) {
        uint64_t sz = be32(p + i);
        size_t h = 8;
        if (sz == 1) {
            if (n - i < 16) break;
            sz = be64(p + i + 8);
            h = 16;
        } else if (sz == 0) {
            sz = n - i;
        }
        if (sz < h || sz > n - i) break;
        Bx b;
        memcpy(b.type, p + i + 4, 4);
        b.p = p + i;
        b.size = (size_t)sz;
        b.hdr = h;
        v.push_back(b);
        i += (size_t)sz;
    }
    return v;
}
std::vector<Bx> children(const Bx& b) { return boxes(b.body(), b.body_size()); }
const Bx* find(const std::vector<Bx>& v, const char* t) {
    for (auto& b : v)
        if (b.is(t)) return &b;
    return nullptr;
}
void append(std::vector<uint8_t>& out, const Bx& b) { out.insert(out.end(), b.p, b.p + b.size); }
size_t box_begin(std::vector<uint8_t>& out, const char* t) {
    size_t at = out.size();
    put32(out, 0);
    put4cc(out, t);
    return at;
}
void box_end(std::vector<uint8_t>& out, size_t at) { set32(out, at, (uint32_t)(out.size() - at)); }

std::string fourcc(const uint8_t* p) {
    std::string s;
    for (int i = 0; i < 4; i++) {
        if (p[i] < 0x20 || p[i] > 0x7e) {
            char b[12];
            snprintf(b, sizeof b, "%08x", be32(p));
            return b;
        }
        s += (char)p[i];
    }
    return s;
}

// ---- received byte ranges ----

struct Range {
    uint32_t b, e;
};
// adds [b, e) to a sorted list of disjoint ranges; returns how many bytes are new
uint32_t add_range(std::vector<Range>& v, uint32_t b, uint32_t e) {
    if (b >= e) return 0;
    if (v.empty() || b > v.back().e) {
        v.push_back({b, e});
        return e - b;
    }
    if (b == v.back().e) {
        v.back().e = e;
        return e - b;
    }
    uint32_t dup = 0;
    Range nr{b, e};
    std::vector<Range> out;
    out.reserve(v.size() + 1);
    bool placed = false;
    for (const Range& r : v) {
        if (r.e < b) {
            out.push_back(r);
        } else if (r.b > e) {
            if (!placed) out.push_back(nr);
            placed = true;
            out.push_back(r);
        } else {
            uint32_t ob = std::max(r.b, b), oe = std::min(r.e, e);
            if (oe > ob) dup += oe - ob;
            nr.b = std::min(nr.b, r.b);
            nr.e = std::max(nr.e, r.e);
        }
    }
    if (!placed) out.push_back(nr);
    v.swap(out);
    return (e - b) - dup;
}
uint32_t covered(const std::vector<Range>& v, uint32_t b, uint32_t e) {
    uint32_t c = 0;
    for (const Range& r : v) {
        uint32_t ob = std::max(r.b, b), oe = std::min(r.e, e);
        if (oe > ob) c += oe - ob;
    }
    return c;
}

// ---- misc ----

bool gunzip(const uint8_t* p, size_t n, std::vector<uint8_t>& out) {
    z_stream zs{};
    if (inflateInit2(&zs, 32 + MAX_WBITS) != Z_OK) return false;  // gzip or zlib
    zs.next_in = (Bytef*)p;
    zs.avail_in = (uInt)n;
    out.clear();
    uint8_t tmp[16384];
    int r;
    do {
        zs.next_out = tmp;
        zs.avail_out = sizeof tmp;
        r = inflate(&zs, Z_NO_FLUSH);
        out.insert(out.end(), tmp, tmp + (sizeof tmp - zs.avail_out));
    } while (r == Z_OK && out.size() < kMaxContent);
    inflateEnd(&zs);
    return r == Z_STREAM_END;
}

std::string ip_str(uint32_t ip) {
    char b[32];
    snprintf(b, sizeof b, "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
    return b;
}
uint32_t parse_ip(const std::string& s) {
    unsigned a, b, c, d;
    if (sscanf(s.c_str(), "%u.%u.%u.%u", &a, &b, &c, &d) != 4) return 0;
    return (a << 24) | (b << 16) | (c << 8) | d;
}

bool mkdirs(const std::string& path) {
    std::string cur;
    for (size_t i = 0; i < path.size(); i++) {
        cur += path[i];
        if (path[i] == '/' || i + 1 == path.size()) {
            if (cur == "/") continue;
            if (mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST) return false;
        }
    }
    return true;
}

std::string lower(std::string s) {
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

// a name from the network made safe as one path component
std::string safe_name(const std::string& in) {
    std::string s;
    for (char c : in) {
        if (isalnum((unsigned char)c) || c == '.' || c == '-' || c == '_') s += c;
        else s += '_';
    }
    while (!s.empty() && s[0] == '.') s.erase(0, 1);
    if (s.size() > 80) s.resize(80);
    return s;
}

std::string hex_id(const std::string& raw, bool uuid) {
    static const char* hx = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < raw.size(); i++) {
        if (uuid && (i == 4 || i == 6 || i == 8 || i == 10)) s += '-';
        s += hx[(unsigned char)raw[i] >> 4];
        s += hx[(unsigned char)raw[i] & 15];
    }
    return s;
}

// MPT asset ids: text as is; binary ones of 16 bytes as a UUID (how the
// USBD writes componentId), other binary ones in hex
std::string asset_id_text(const std::string& raw) {
    bool printable = !raw.empty(), alnum = false;
    for (unsigned char c : raw) {
        if (c < 0x20 || c > 0x7e) printable = false;
        if (isalnum(c)) alnum = true;
    }
    if (printable && alnum) return raw;
    return hex_id(raw, raw.size() == 16);
}

// the forms another table may use for the same asset id (lower case)
std::vector<std::string> asset_id_forms(const std::string& raw) {
    std::vector<std::string> v{lower(asset_id_text(raw)), lower(raw), hex_id(raw, false)};
    if (raw.size() == 16) v.push_back(hex_id(raw, true));
    return v;
}

std::string kind_of_handler(const std::string& h) {
    if (h == "vide") return "video";
    if (h == "soun") return "audio";
    if (h == "subt" || h == "text" || h == "sbtl" || h == "clcp") return "captions";
    return "";
}
std::string kind_of_type(const std::string& t) {
    static const char* video[] = {"hev1", "hvc1", "hev2", "hvc2", "lhv1", "lhe1", "avc1", "avc3", "vvc1", "vvi1", "av01"};
    static const char* audio[] = {"mp4a", "ac-4", "mhm1", "mhm2", "ec-3", "ac-3", "Opus", "fLaC"};
    static const char* capt[] = {"stpp", "wvtt", "tx3g", "c608"};
    for (auto v : video)
        if (t == v) return "video";
    for (auto a : audio)
        if (t == a) return "audio";
    for (auto c : capt)
        if (t == c) return "captions";
    return "";
}

// 64-bit NTP time difference to ticks of a timescale
int64_t ntp_ticks(int64_t d, uint32_t ts) {
    if (d < 0) return -ntp_ticks(-d, ts);
    const uint64_t u = (uint64_t)d;
    return (int64_t)((u >> 32) * ts + (((u & 0xffffffffull) * ts) >> 32));
}
uint64_t ntp_of_seconds(double s) { return s <= 0 ? 0 : (uint64_t)(s * (double)kNtpSec); }

// ---- MPU pieces ----

struct Du {  // one MFU: a media sample with its hint sample in front
    std::vector<uint8_t> data;
    std::vector<Range> have;
    uint32_t got = 0;
    int64_t total = -1;  // DU length, once its last fragment arrived
    int hint = -1;       // hint sample length (from the first fragment)
    // fragment placement: the DU headers' offsets count from the first
    // fragment's (ATEME: 0, the fragment's place in the DU); packagers that
    // repeat one offset in every fragment get theirs placed one after another
    int64_t first_off = -1;
    uint32_t seq_end = 0;
    int last_fc = -1;
    bool complete() const { return total >= 0 && got >= (uint64_t)total; }
};

struct Obj {  // MPU metadata or movie fragment metadata, maybe in fragments
    std::vector<uint8_t> data;
    bool done = false, active = false;
    int fc = 0;
    // true when the object became complete
    bool add(int fi, int fc_, const uint8_t* p, size_t n) {
        if (done || n > kMaxMeta) return false;
        if (fi == 0) {
            data.assign(p, p + n);
            done = true;
            active = false;
            return true;
        }
        if (fi == 1) {
            data.assign(p, p + n);
            active = true;
            fc = fc_;
            return false;
        }
        if (!active || fc_ != fc - 1 || data.size() + n > kMaxMeta) {
            active = false;
            data.clear();
            return false;
        }
        data.insert(data.end(), p, p + n);
        fc = fc_;
        if (fi == 3) {
            active = false;
            done = true;
            return true;
        }
        return false;
    }
};

struct Track {  // the media track of the MPU metadata
    bool valid = false;
    uint32_t id = 0, hint_id = 0, timescale = 0;
    std::string handler, codec;
    bool prot = false;
    uint32_t trex_dur = 0, trex_size = 0, trex_flags = 0;
};

struct MovieFrag {             // one movie fragment of an MPU
    std::vector<uint8_t> meta;  // its metadata: moof + mdat header
    int nsamples = -1;          // -1 not parsed yet, 0 unusable
    bool done = false;          // handed on (or given up)
};

struct Mpu {
    uint32_t seq = 0;
    Obj meta, fm;                         // MPU metadata; movie fragment metadata being assembled
    std::map<uint32_t, MovieFrag> frags;  // by mfhd sequence_number (one per MPU, as a rule)
    // MFUs by the movie_fragment_sequence_number of their DU header, then sample number
    std::map<uint32_t, std::map<uint32_t, Du>> dus;
    std::map<uint32_t, uint32_t> ndone;  // complete DUs, same key
    uint32_t send_ts = 0;                // MMTP timestamp of its first packet
    size_t bytes = 0;
    bool emitted = false;  // a movie fragment of it has been handed on
};

// the movie fragment metadata of an MPU, for the media track
struct Frag {
    struct S {
        uint32_t size = 0, dur = 0, flags = 0;
        int64_t cto = 0;
    };
    struct Run {
        uint32_t first = 0, count = 0, flags = 0;
        uint8_t version = 0;
    };
    std::vector<S> s;
    std::vector<Run> runs;
    Bx moof, traf;
    uint32_t tfhd_flags = 0, track = 0, sdi = 0, def_dur = 0, def_size = 0, def_flags = 0;
};

bool parse_frag(const Track& t, const std::vector<uint8_t>& md, Frag& F) {
    const auto top = boxes(md.data(), md.size());
    const Bx* moof = find(top, "moof");
    if (!moof) return false;
    F.moof = *moof;
    const auto mc = children(*moof);
    for (const Bx& traf : mc) {
        if (!traf.is("traf")) continue;
        const auto tc = children(traf);
        const Bx* tfhd = find(tc, "tfhd");
        if (!tfhd || tfhd->body_size() < 8) continue;
        Rd h(tfhd->body(), tfhd->body_size());
        const uint32_t fl = h.u32() & 0xffffff;
        const uint32_t id = h.u32();
        if (id != t.id) continue;
        F.traf = traf;
        F.tfhd_flags = fl;
        F.track = id;
        if (fl & 0x1) h.skip(8);
        if (fl & 0x2) F.sdi = h.u32();
        F.def_dur = (fl & 0x8) ? h.u32() : t.trex_dur;
        F.def_size = (fl & 0x10) ? h.u32() : t.trex_size;
        F.def_flags = (fl & 0x20) ? h.u32() : t.trex_flags;
        if (!h.ok) return false;
        for (const Bx& tr : tc) {
            if (!tr.is("trun")) continue;
            Rd r(tr.body(), tr.body_size());
            const uint8_t ver = r.u8();
            const uint32_t rf = r.u24();
            const uint32_t count = r.u32();
            if (rf & 0x1) r.skip(4);
            const uint32_t first_flags = (rf & 0x4) ? r.u32() : 0;
            if (!r.ok || count > kMaxSamples || F.s.size() + count > kMaxSamples) return false;
            Frag::Run run;
            run.first = (uint32_t)F.s.size();
            run.count = count;
            run.flags = rf;
            run.version = ver;
            for (uint32_t i = 0; i < count; i++) {
                Frag::S x;
                x.dur = (rf & 0x100) ? r.u32() : F.def_dur;
                x.size = (rf & 0x200) ? r.u32() : F.def_size;
                x.flags = (rf & 0x400) ? r.u32() : (i == 0 && (rf & 0x4)) ? first_flags : F.def_flags;
                if (rf & 0x800) {
                    const uint32_t c = r.u32();
                    x.cto = ver ? (int64_t)(int32_t)c : (int64_t)c;
                }
                F.s.push_back(x);
            }
            if (!r.ok) return false;
            F.runs.push_back(run);
        }
        return !F.s.empty();
    }
    return false;
}

// a moof+mdat fragment for the media track: the MPU's movie fragment with
// the hint track's traf removed, a new sequence number and decode time
std::vector<uint8_t> build_fragment(const Frag& F, uint32_t seq, uint64_t tfdt, const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> out;
    out.reserve(payload.size() + 1024 + F.s.size() * 16);
    const size_t moof = box_begin(out, "moof");
    put32(out, 16);
    put4cc(out, "mfhd");
    put32(out, 0);
    put32(out, seq);
    for (const Bx& b : children(F.moof))
        if (!b.is("mfhd") && !b.is("traf")) append(out, b);  // pssh, ...
    const size_t traf = box_begin(out, "traf");
    {
        const uint32_t fl = (F.tfhd_flags & ~0x1u) | 0x20000u;  // default-base-is-moof, no base offset
        const size_t at = box_begin(out, "tfhd");
        put32(out, fl);
        put32(out, F.track);
        if (fl & 0x2) put32(out, F.sdi);
        if (fl & 0x8) put32(out, F.def_dur);
        if (fl & 0x10) put32(out, F.def_size);
        if (fl & 0x20) put32(out, F.def_flags);
        box_end(out, at);
    }
    {
        const size_t at = box_begin(out, "tfdt");
        put32(out, 0x01000000);
        put64(out, tfdt);
        box_end(out, at);
    }
    std::vector<size_t> offset_at;
    for (const Frag::Run& r : F.runs) {
        const uint32_t fl = r.flags | 0x1;
        const size_t at = box_begin(out, "trun");
        put32(out, (uint32_t)r.version << 24 | fl);
        put32(out, r.count);
        offset_at.push_back(out.size());
        put32(out, 0);
        if (fl & 0x4) put32(out, F.s[r.first].flags);
        for (uint32_t i = 0; i < r.count; i++) {
            const Frag::S& x = F.s[r.first + i];
            if (fl & 0x100) put32(out, x.dur);
            if (fl & 0x200) put32(out, x.size);
            if (fl & 0x400) put32(out, x.flags);
            if (fl & 0x800) put32(out, (uint32_t)x.cto);
        }
        box_end(out, at);
    }
    for (const Bx& b : children(F.traf))
        if (!b.is("tfhd") && !b.is("tfdt") && !b.is("trun")) append(out, b);  // sdtp, sbgp, sgpd, subs, ...
    box_end(out, traf);
    box_end(out, moof);
    // data offsets: the samples follow each other in the mdat, run by run
    uint64_t off = out.size() + 8;
    for (size_t k = 0; k < F.runs.size(); k++) {
        set32(out, offset_at[k], (uint32_t)off);
        for (uint32_t i = 0; i < F.runs[k].count; i++) off += F.s[F.runs[k].first + i].size;
    }
    put32(out, (uint32_t)(8 + payload.size()));
    put4cc(out, "mdat");
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

// The MPU metadata (ftyp + mmpu + moov with the media and hint tracks) to an
// initialization segment with only the media track.
bool build_init(const std::vector<uint8_t>& md, Track& t, std::vector<uint8_t>& moov_src, std::vector<uint8_t>& init) {
    const auto top = boxes(md.data(), md.size());
    const Bx* moov = find(top, "moov");
    if (!moov) return false;
    const auto mc = children(*moov);
    const Bx* media = nullptr;
    Track nt;
    for (const Bx& trak : mc) {
        if (!trak.is("trak")) continue;
        const auto tc = children(trak);
        uint32_t id = 0;
        if (const Bx* tkhd = find(tc, "tkhd"))
            if (tkhd->body_size() >= 24) id = be32(tkhd->body() + (tkhd->body()[0] == 1 ? 20 : 12));
        const Bx* mdia = find(tc, "mdia");
        if (!mdia) continue;
        const auto dc = children(*mdia);
        std::string handler;
        if (const Bx* hdlr = find(dc, "hdlr"))
            if (hdlr->body_size() >= 12) handler = fourcc(hdlr->body() + 8);
        if (handler == "hint") {
            nt.hint_id = id;
            continue;
        }
        if (media) continue;
        media = &trak;
        nt.id = id;
        nt.handler = handler;
        if (const Bx* mdhd = find(dc, "mdhd"))
            if (mdhd->body_size() >= 24) nt.timescale = be32(mdhd->body() + (mdhd->body()[0] == 1 ? 20 : 12));
        if (const Bx* minf = find(dc, "minf")) {
            const auto ic = children(*minf);
            if (const Bx* stbl = find(ic, "stbl")) {
                const auto sc = children(*stbl);
                if (const Bx* stsd = find(sc, "stsd"))
                    if (stsd->body_size() >= 16) {
                        nt.codec = fourcc(stsd->body() + 12);
                        if (nt.codec == "encv" || nt.codec == "enca" || nt.codec == "enct" || nt.codec == "encs") {
                            nt.prot = true;
                            // the original format, for the display
                            const auto se = boxes(stsd->body() + 8, stsd->body_size() - 8);
                            if (!se.empty()) {
                                const size_t skip = nt.codec == "encv" ? 78 : nt.codec == "enca" ? 28 : 8;
                                if (se[0].body_size() > skip) {
                                    const auto ec = boxes(se[0].body() + skip, se[0].body_size() - skip);
                                    if (const Bx* sinf = find(ec, "sinf")) {
                                        const auto fc = children(*sinf);
                                        if (const Bx* frma = find(fc, "frma"))
                                            if (frma->body_size() >= 4) nt.codec = fourcc(frma->body());
                                    }
                                }
                            }
                        }
                    }
            }
        }
    }
    if (!media || !nt.id || !nt.timescale) return false;
    bool have_trex = false;
    if (const Bx* mvex = find(mc, "mvex"))
        for (const Bx& b : children(*mvex))
            if (b.is("trex") && b.body_size() >= 24 && be32(b.body() + 4) == nt.id) {
                nt.trex_dur = be32(b.body() + 12);
                nt.trex_size = be32(b.body() + 16);
                nt.trex_flags = be32(b.body() + 20);
                have_trex = true;
            }
    nt.valid = true;

    std::vector<uint8_t> out;
    const size_t ftyp = box_begin(out, "ftyp");
    put4cc(out, "isom");
    put32(out, 0x200);
    put4cc(out, "isom");
    put4cc(out, "iso6");
    put4cc(out, "mp41");
    box_end(out, ftyp);
    const size_t mo = box_begin(out, "moov");
    for (const Bx& b : mc) {
        if (b.is("mvhd") || b.is("pssh")) {
            append(out, b);
        } else if (b.p == media->p) {
            // without the edit list (A/331 8.1.2.1.2: none; the decode times
            // are rebuilt from the MPU presentation times) and track references
            const size_t tk = box_begin(out, "trak");
            for (const Bx& c : children(b))
                if (!c.is("edts") && !c.is("tref")) append(out, c);
            box_end(out, tk);
        }
    }
    const size_t mv = box_begin(out, "mvex");
    if (const Bx* mvex = find(mc, "mvex"))
        for (const Bx& b : children(*mvex)) {
            if (b.is("mehd")) append(out, b);
            if (b.is("trex") && b.body_size() >= 24 && be32(b.body() + 4) == nt.id) append(out, b);
        }
    if (!have_trex) {
        put32(out, 32);
        put4cc(out, "trex");
        put32(out, 0);
        put32(out, nt.id);
        put32(out, 1);
        put32(out, 0);
        put32(out, 0);
        put32(out, 0);
    }
    box_end(out, mv);
    box_end(out, mo);
    moov_src.assign(moov->p, moov->p + moov->size);
    init.swap(out);
    t = nt;
    return true;
}

}  // namespace

// ---------------------------------------------------------------------------

struct MmtReceiver::Impl {
    struct Flow {  // one packet_id of one MMTP session
        int service = -1;
        uint32_t ip = 0;
        int port = 0, pid = 0;
        bool have_psn = false;
        uint32_t last_psn = 0;
        // signalling message reassembly
        std::vector<uint8_t> sig;
        bool sig_active = false, sig_agg = false, sig_long = false;
        int sig_fc = 0;
        // MPUs being assembled
        std::map<uint32_t, Mpu> open;
        Track track;
        std::vector<uint8_t> moov_src, init;
        bool init_sent = false, started = false, need_rap = true;
        bool have_closed = false;  // MPUs up to closed_seq are done: their packets come too late
        uint32_t closed_seq = 0;
        bool zero_based = false;  // MFU sample numbers count from 0
        // output timeline (ticks of the track timescale)
        int epoch = 0;
        int64_t next_t = 0, dts_end = 0;
        uint32_t frag_seq = 0;
        std::map<uint32_t, uint64_t> pts;  // MPU sequence number -> presentation time (NTP)
        std::string asset_raw;             // MPT asset id
        MmtAsset info;
        // files (CLI)
        FILE* fp = nullptr;
        int file_no = 0;
    };
    struct Svc {
        std::vector<uint64_t> ref;  // NTP time of output time 0, per timeline epoch
        std::map<std::pair<int, std::string>, MmtContent> contents;  // (type, URI)
        std::map<std::string, std::string> lang;                     // asset id -> language
        struct Comp {
            int type = -1, role = -1;
            std::string name;
        };
        std::map<std::string, Comp> comps;  // USBD ComponentInfo by componentId (lower case)
        bool changed = false;
    };
    using FlowKey = std::tuple<uint32_t, int, int>;

    MmtReceiver* self;
    std::string dir;
    std::map<int, Service> services;
    std::map<std::pair<uint32_t, int>, int> sessions;  // (ip, port) -> service
    std::map<FlowKey, Flow> flows;
    std::map<int, Svc> svcs;
    MmtStats st;

    Impl(MmtReceiver* s, const std::string& d) : self(s), dir(d) {}
    ~Impl() {
        for (auto& kv : flows)
            if (kv.second.fp) fclose(kv.second.fp);
    }

    void error(const char* what) {
        st.bad++;
        st.last_error = what;
        LOGV("MMT: %s", what);
    }

    Flow* flow(uint32_t ip, int port, int pid, int service) {
        FlowKey k{ip, port, pid};
        auto it = flows.find(k);
        if (it != flows.end()) return &it->second;
        if (flows.size() >= kMaxFlows) return nullptr;
        Flow& f = flows[k];
        f.service = service;
        f.ip = ip;
        f.port = port;
        f.pid = pid;
        f.info.service = service;
        f.info.ip = ip;
        f.info.port = port;
        f.info.packet_id = pid;
        return &f;
    }

    std::string service_dir(int service) const {
        auto it = services.find(service);
        char b[128];
        if (it == services.end()) {
            snprintf(b, sizeof b, "service-%d", service);
        } else {
            const Service& s = it->second;
            const std::string nm = safe_name(s.name);
            if (s.major > 0) snprintf(b, sizeof b, "%d.%d-%s", s.major, s.minor, nm.c_str());
            else snprintf(b, sizeof b, "service-%d-%s", s.id, nm.c_str());
        }
        return b;
    }

    // ---- packets ----

    void udp(uint32_t dst, int port, const uint8_t* p, size_t n) {
        auto se = sessions.find({dst, port});
        if (se == sessions.end()) return;
        st.packets++;
        st.bytes += n;
        if (n < 12) {
            error("MMTP packet too short");
            return;
        }
        const int v = p[0] >> 6;
        if (v != 1) {  // A/331 8.1.2.1.3: version '01'
            st.unsupported++;
            st.last_error = "MMTP version 0 packet";
            return;
        }
        const bool c = (p[0] >> 5) & 1, x = (p[0] >> 2) & 1, compressed = (p[1] >> 5) & 1;
        const int fec = (p[0] >> 3) & 3;
        const int type = p[1] & 0xf;
        const int pid = be16(p + 2);
        const uint32_t ts = be32(p + 4), psn = be32(p + 8);
        size_t o = 12 + (c ? 4 : 0) + 2;  // packet counter, QoS fields
        if (x) {
            if (n < o + 4) {
                error("MMTP header extension truncated");
                return;
            }
            o += 4 + be16(p + o + 2);
        }
        size_t end = n;
        if (fec == 1) end = n >= 4 ? n - 4 : 0;  // source FEC payload ID at the end
        if (o > end) {
            error("MMTP header longer than the packet");
            return;
        }
        if (fec >= 2) {  // AL-FEC repair packets: not used
            st.repair++;
            return;
        }
        if (compressed) {
            st.unsupported++;
            st.last_error = "MMTP header compression";
            return;
        }
        Flow* f = flow(dst, port, pid, se->second);
        if (!f) return;
        f->info.packets++;
        f->info.bytes += n;
        if (f->have_psn) {
            const uint32_t gap = psn - f->last_psn - 1;
            if (gap && gap < 100000) f->info.lost += gap;
        }
        f->have_psn = true;
        f->last_psn = psn;
        if (type == 0) {
            mpu_packet(*f, p + o, end - o, ts);
        } else if (type == 2) {
            st.sig_packets++;
            signalling(*f, p + o, end - o);
        } else {
            st.unsupported++;
        }
        notify_assets();
    }

    Mpu* mpu_for(Flow& f, uint32_t seq, uint32_t ts) {
        if (f.have_closed) {
            const int32_t d = (int32_t)(seq - f.closed_seq);
            if (d <= 0 && d > -64) return nullptr;  // late packet of an MPU already done
            if (d <= -64 || d > 100000) restart(f);  // the sequence started over
        }
        if (!f.open.empty()) {
            const int32_t d = (int32_t)(seq - f.open.rbegin()->first);
            const int32_t d0 = (int32_t)(seq - f.open.begin()->first);
            if (d > 100000 || d0 < -64) restart(f);
        }
        auto it = f.open.find(seq);
        if (it == f.open.end()) {
            it = f.open.emplace(seq, Mpu()).first;
            it->second.seq = seq;
            it->second.send_ts = ts;
            f.info.last_mpu = seq;
        }
        return &it->second;
    }

    void restart(Flow& f) {
        f.info.dropped += f.open.size();
        f.open.clear();
        f.have_closed = false;
        f.need_rap = true;
    }

    void mpu_packet(Flow& f, const uint8_t* p, size_t n, uint32_t ts) {
        if (n < 8) {
            error("MPU payload header truncated");
            return;
        }
        const size_t len = be16(p);
        const int ft = p[2] >> 4, timed = (p[2] >> 3) & 1, fi = (p[2] >> 1) & 3, agg = p[2] & 1;
        const int fc = p[3];
        const uint32_t seq = be32(p + 4);
        const size_t end = len >= 6 && len + 2 <= n ? len + 2 : n;
        Mpu* m = mpu_for(f, seq, ts);
        if (!m) return;
        const uint8_t* q = p + 8;
        size_t left = end - 8;
        bool keep = true;
        if (ft == 0 || ft == 1) {
            if (agg) {
                if (left < 2) {
                    error("MPU metadata truncated");
                    return;
                }
                const size_t dl = be16(q);
                q += 2;
                left -= 2;
                if (dl < left) left = dl;
            }
            if (ft == 0) {
                if (m->meta.add(fi, fc, q, left)) meta_done(f, *m);
            } else if (m->fm.add(fi, fc, q, left)) {
                movie_fragment(*m);
            }
        } else if (ft == 2) {
            if (!timed) {  // non-timed media (files in an MPU): not for playback
                st.unsupported++;
                return;
            }
            if (agg) {
                while (keep && left >= 2) {
                    const size_t dl = be16(q);
                    q += 2;
                    left -= 2;
                    if (dl > left) {
                        error("aggregated MFU longer than the packet");
                        break;
                    }
                    keep = mfu(f, *m, 0, 0, q, dl);
                    q += dl;
                    left -= dl;
                }
            } else {
                keep = mfu(f, *m, fi, fc, q, left);
            }
        } else {
            st.unsupported++;
            return;
        }
        if (!keep) {
            error("MPU too large");
            f.info.dropped++;
            f.open.erase(seq);
        }
        pump(f);
    }

    // complete movie fragment metadata: filed under its mfhd sequence number
    void movie_fragment(Mpu& m) {
        std::vector<uint8_t> d;
        d.swap(m.fm.data);
        m.fm = Obj();
        uint32_t seq = m.frags.empty() ? 1 : m.frags.rbegin()->first + 1;
        const auto top = boxes(d.data(), d.size());
        if (const Bx* moof = find(top, "moof")) {
            const auto mc = children(*moof);
            if (const Bx* mfhd = find(mc, "mfhd"))
                if (mfhd->body_size() >= 8) seq = be32(mfhd->body() + 4);
        }
        if (m.frags.count(seq)) return;  // sent again
        m.frags[seq].meta.swap(d);
    }

    // false: the MPU grew beyond the limit
    bool mfu(Flow& f, Mpu& m, int fi, int fc, const uint8_t* q, size_t n) {
        if (n < 14) {
            error("MFU header truncated");
            return true;
        }
        const uint32_t mfsn = be32(q), sn = be32(q + 4);
        uint32_t off = be32(q + 8);
        q += 14;
        n -= 14;
        if (sn == 0) f.zero_based = true;
        if (sn > kMaxSamples || n > kMaxDu) {
            error("MFU sample number or size out of range");
            return true;
        }
        auto g = m.dus.find(mfsn);
        if (g == m.dus.end()) {
            if (m.dus.size() >= 64) return true;
            g = m.dus.emplace(mfsn, std::map<uint32_t, Du>()).first;
        }
        auto it = g->second.find(sn);
        if (it == g->second.end()) {
            if (g->second.size() >= kMaxSamples) return true;
            it = g->second.emplace(sn, Du()).first;
        }
        Du& d = it->second;
        const bool was = d.complete();
        if (fi == 0 || fi == 1) {
            d.first_off = off;
            off = 0;
        } else if (d.first_off >= 0) {
            if (off > (uint64_t)d.first_off) {
                off -= (uint32_t)d.first_off;
            } else if (d.last_fc >= 0 && fc == d.last_fc - 1) {
                off = d.seq_end;  // the same offset in every fragment: they follow each other
            } else {
                return true;  // cannot place it
            }
        }
        d.last_fc = fc;
        if (off > kMaxDu || n > kMaxDu - off) return true;
        if (off == 0 && (fi == 0 || fi == 1) && d.hint < 0) {
            // MMTHSample (ISO/IEC 23008-1 hint track): 23 bytes and a 'muli' box
            int h = 0;
            if (n >= 31 && !memcmp(q + 27, "muli", 4)) {
                const uint32_t ms = be32(q + 23);
                if (ms >= 8 && ms <= 64 && 23 + ms <= n) h = 23 + (int)ms;
            }
            d.hint = h;
            f.info.hint = h;
        }
        const size_t need = (size_t)off + n;
        if (d.data.size() < need) {
            if (m.bytes + (need - d.data.size()) > kMaxMpuBytes) return false;
            m.bytes += need - d.data.size();
            d.data.resize(need);
        }
        if (n) memcpy(d.data.data() + off, q, n);
        d.got += add_range(d.have, off, (uint32_t)need);
        d.seq_end = std::max(d.seq_end, (uint32_t)need);
        if (fi == 0 || fi == 3) d.total = (int64_t)need;
        if (!was && d.complete()) m.ndone[mfsn]++;
        return true;
    }

    void meta_done(Flow& f, Mpu& m) {
        Track t;
        std::vector<uint8_t> src, init;
        if (!build_init(m.meta.data, t, src, init)) {
            error("MPU metadata without a usable media track");
            return;
        }
        if (src == f.moov_src) return;
        const bool rescale = f.track.valid && f.track.timescale != t.timescale && f.track.timescale;
        if (rescale) {
            f.next_t = f.next_t * (int64_t)t.timescale / f.track.timescale;
            f.dts_end = f.dts_end * (int64_t)t.timescale / f.track.timescale;
        }
        f.moov_src.swap(src);
        f.init.swap(init);
        f.track = t;
        f.init_sent = false;
        f.info.have_init = true;
        f.info.codec = t.codec;
        f.info.prot = t.prot;
        f.info.timescale = t.timescale;
        const std::string k = kind_of_handler(t.handler);
        if (!k.empty()) f.info.kind = k;
        svcs[f.service].changed = true;
        LOGV("MMT: service %d packet_id %d: %s %s, timescale %u", f.service, f.pid,
             f.info.kind.empty() ? t.handler.c_str() : f.info.kind.c_str(), t.codec.c_str(), t.timescale);
    }

    // the MFUs of movie fragment `seq`: those whose DU header says so; with
    // a single movie fragment and a single group of MFUs, those whatever
    // their numbering says
    std::map<uint32_t, Du>* samples_of(Mpu& m, uint32_t seq, uint32_t* key = nullptr) {
        auto it = m.dus.find(seq);
        if (it == m.dus.end() && m.frags.size() == 1 && m.dus.size() == 1) it = m.dus.begin();
        if (it == m.dus.end()) return nullptr;
        if (key) *key = it->first;
        return &it->second;
    }
    // MFUs no movie fragment metadata claims (yet)
    bool orphans(Mpu& m) {
        for (auto& g : m.dus)
            if (!m.frags.count(g.first) && !(m.frags.size() == 1 && m.dus.size() == 1)) return true;
        return false;
    }

    bool frag_complete(Flow& f, Mpu& m, uint32_t seq, MovieFrag& mf) {
        if (!f.track.valid) return false;
        if (mf.nsamples < 0) {
            Frag F;
            mf.nsamples = parse_frag(f.track, mf.meta, F) ? (int)F.s.size() : 0;
        }
        uint32_t key = 0;
        std::map<uint32_t, Du>* g = samples_of(m, seq, &key);
        if (mf.nsamples <= 0 || !g || m.ndone[key] < (uint32_t)mf.nsamples) return false;
        const uint32_t base = f.zero_based ? 0 : 1;
        for (int i = 0; i < mf.nsamples; i++) {
            auto d = g->find(base + (uint32_t)i);
            if (d == g->end() || !d->second.complete()) return false;
        }
        return true;
    }

    void close(Flow& f, std::map<uint32_t, Mpu>::iterator it) {
        Mpu& m = it->second;
        f.info.mpus++;
        if (!m.emitted && m.frags.empty()) f.info.dropped++;  // samples without metadata: nothing to build from
        f.have_closed = true;
        f.closed_seq = m.seq;
        f.open.erase(it);
    }

    // hand on the movie fragments that are complete (in order), or overtaken
    // by later MPUs; an MPU is done once the next one has begun
    void pump(Flow& f) {
        while (!f.open.empty()) {
            auto it = f.open.begin();
            Mpu& m = it->second;
            const uint32_t newest = f.open.rbegin()->first;
            const bool overtaken = (int32_t)(newest - m.seq) >= 2 || f.open.size() > kMaxOpen;
            bool waiting = false;
            for (auto& kv : m.frags) {
                MovieFrag& mf = kv.second;
                if (mf.done) continue;
                // the first fragment waits for its presentation time (the MPT
                // usually comes before the MPU); later ones can follow on
                if ((frag_complete(f, m, kv.first, mf) && (f.started || f.pts.count(m.seq))) || overtaken) {
                    finish(f, m, kv.first, mf);
                    mf.done = true;
                    continue;
                }
                waiting = true;
                break;
            }
            if (overtaken || (!waiting && newest != m.seq && !orphans(m))) {
                close(f, it);
                continue;
            }
            break;
        }
    }

    // end of input: hand on what can be
    void flush() {
        for (auto& kv : flows) {
            Flow& f = kv.second;
            while (!f.open.empty()) {
                auto it = f.open.begin();
                for (auto& mf : it->second.frags)
                    if (!mf.second.done) {
                        finish(f, it->second, mf.first, mf.second);
                        mf.second.done = true;
                    }
                close(f, it);
            }
        }
    }

    double service_end(int service) const {
        double e = -1;
        for (auto& kv : flows) {
            const Flow& g = kv.second;
            if (g.service == service && g.started && g.track.timescale)
                e = std::max(e, (double)g.next_t / g.track.timescale);
        }
        return e;
    }

    void finish(Flow& f, Mpu& m, uint32_t seq, MovieFrag& mf) {
        Frag F;
        if (f.init.empty() || !f.track.valid || !parse_frag(f.track, mf.meta, F)) {
            f.info.dropped++;  // nothing to build it from (lost metadata)
            return;
        }
        static const std::map<uint32_t, Du> none;
        std::map<uint32_t, Du>* gp = samples_of(m, seq);
        const std::map<uint32_t, Du>& g = gp ? *gp : none;
        // the first movie fragment of an MPU starts with a random access point
        const bool mpu_start = !m.emitted && seq == m.frags.begin()->first;
        const uint32_t base = f.zero_based ? 0 : 1;
        auto first = g.find(base);
        if (f.need_rap && (!mpu_start || first == g.end() || !first->second.complete())) {
            // start at an MPU whose first sample is all there
            f.info.dropped++;
            return;
        }
        if (mpu_start && f.track.handler == "vide" && (first == g.end() || !first->second.got)) {
            // video without the random access point the MPU starts with: the
            // rest would decode to garbage
            f.info.dropped++;
            return;
        }
        // samples missing at the end (the MPU was cut short): leave them out
        size_t keep = F.s.size();
        while (keep > 1) {
            auto d = g.find(base + (uint32_t)keep - 1);
            if (d != g.end() && d->second.got) break;
            keep--;
        }
        if (keep < F.s.size()) {
            F.s.resize(keep);
            while (!F.runs.empty() && F.runs.back().first >= keep) F.runs.pop_back();
            if (!F.runs.empty()) F.runs.back().count = (uint32_t)keep - F.runs.back().first;
        }
        uint64_t total = 0;
        for (auto& s : F.s) total += s.size;
        if (total > kMaxMpuBytes) {
            f.info.dropped++;
            error("movie fragment metadata with an implausible size");
            return;
        }
        std::vector<uint8_t> payload((size_t)total);
        uint64_t at = 0, missing = 0;
        for (size_t i = 0; i < F.s.size(); i++) {
            const uint32_t size = F.s[i].size;
            auto d = g.find(base + (uint32_t)i);
            if (d == g.end()) {
                missing += size;
            } else {
                const Du& u = d->second;
                int h = u.hint;
                if (h < 0) {  // first fragment lost: the hint sample length from the DU size, or as usual
                    if (u.total >= (int64_t)size) h = (int)(u.total - size);
                    else h = f.info.hint >= 0 ? f.info.hint : 0;
                }
                const size_t avail = u.data.size() > (size_t)h ? u.data.size() - (size_t)h : 0;
                const size_t c = std::min<size_t>(avail, size);
                if (c) memcpy(payload.data() + at, u.data.data() + h, c);
                missing += size - std::min<uint32_t>(size, covered(u.have, (uint32_t)h, (uint32_t)h + size));
            }
            at += size;
        }
        if (missing) {
            f.info.partial++;
            f.info.missing_bytes += missing;
        } else {
            f.info.complete++;
        }

        // timing: the MPU presentation time is that of its first sample in
        // presentation order (A/331 8.1.2.3); later movie fragments of the
        // MPU follow on
        const uint32_t ts = f.track.timescale;
        int64_t dur = 0, min_ct = INT64_MAX, dts = 0;
        for (auto& s : F.s) {
            min_ct = std::min(min_ct, dts + s.cto);
            dts += s.dur;
        }
        dur = dts;
        Svc& sv = svcs[f.service];
        // decode times continue from the previous fragment unless the MPU
        // timestamp puts this one elsewhere (lost MPUs, a jump)
        int64_t tfdt = f.dts_end;
        int how = 2;
        auto pit = mpu_start ? f.pts.find(m.seq) : f.pts.end();
        if (pit != f.pts.end()) {
            const uint64_t pt = pit->second;
            how = 1;
            if (sv.ref.empty()) {
                const double e = service_end(f.service);
                sv.ref.push_back(pt - (e >= 0 ? ntp_of_seconds(e) : 10 * kNtpSec));
            }
            if (f.epoch >= (int)sv.ref.size()) f.epoch = (int)sv.ref.size() - 1;
            int64_t t0 = ntp_ticks((int64_t)(pt - sv.ref[f.epoch]), ts);
            if (!f.started) {
                tfdt = t0 - min_ct;
            } else {
                const int64_t diff = t0 - (f.dts_end + min_ct), tol = ts / 10;
                LOGD("MMT: packet_id %d MPU %u: %d samples, %.3f s, %+.1f ms from continuous", f.pid, m.seq,
                     (int)F.s.size(), (double)dur / ts, 1e3 * (double)diff / ts);
                if (diff < -2 * (int64_t)ts || diff > 30 * (int64_t)ts) {
                    // the timestamps jumped (the source looped, the encoder
                    // restarted): a new timeline epoch for the whole service
                    if (f.epoch + 1 < (int)sv.ref.size()) {
                        f.epoch++;
                    } else {
                        const double e = service_end(f.service);
                        sv.ref.push_back(pt - ntp_of_seconds(e + 1.0));
                        f.epoch = (int)sv.ref.size() - 1;
                    }
                    t0 = ntp_ticks((int64_t)(pt - sv.ref[f.epoch]), ts);
                    tfdt = std::max(t0 - min_ct, f.dts_end);
                    LOGV("MMT: service %d packet_id %d: timestamps jumped, timeline epoch %d", f.service, f.pid,
                         f.epoch);
                } else if (diff >= tol) {
                    tfdt = t0 - min_ct;  // a gap (lost MPUs): keep it
                }  // else continuous (or overlapping: keep the decode order)
            }
        } else if (!f.started) {
            // no presentation time for this asset yet: line it up with the
            // other assets of the service
            how = 3;
            const double e = service_end(f.service);
            tfdt = (int64_t)((e >= 0 ? e : 10.0) * ts) - min_ct;
        }
        if (f.started && tfdt < f.dts_end) tfdt = f.dts_end;
        if (tfdt < 0) tfdt = 0;
        f.next_t = tfdt + min_ct + dur;
        f.dts_end = tfdt + dur;

        const std::vector<uint8_t> frag = build_fragment(F, ++f.frag_seq, (uint64_t)tfdt, payload);
        if (!f.init_sent) {
            f.init_sent = true;
            st.inits++;
            output(f, f.init.data(), f.init.size(), true);
        }
        output(f, frag.data(), frag.size(), false);
        st.fragments++;
        m.emitted = true;
        f.started = true;
        f.need_rap = false;
        f.info.mpu_seconds = (double)dur / ts;
        f.info.position = (double)f.next_t / ts;
        f.info.timing = how;
    }

    void output(Flow& f, const uint8_t* p, size_t n, bool init) {
        if (self->on_media) self->on_media(f.info, p, n, init);
        if (dir.empty()) return;
        if (init) {
            if (f.fp) fclose(f.fp);
            f.fp = nullptr;
            const std::string d = dir + "/" + service_dir(f.service) + "/mmt";
            char name[96];
            const std::string kind = f.info.kind.empty() ? safe_name(f.track.handler) : f.info.kind;
            if (f.file_no++ == 0) snprintf(name, sizeof name, "/%d-%s.mp4", f.pid, kind.c_str());
            else snprintf(name, sizeof name, "/%d-%s-%d.mp4", f.pid, kind.c_str(), f.file_no);
            if (!mkdirs(d) || !(f.fp = fopen((d + name).c_str(), "wb"))) {
                LOGE("MMT: cannot write %s%s", d.c_str(), name);
                return;
            }
            LOGI("MMT: service %s: %s %s (packet_id %d) -> %s%s", service_dir(f.service).c_str(),
                 kind.c_str(), f.track.codec.c_str(), f.pid, d.c_str(), name);
        }
        if (f.fp) {
            fwrite(p, 1, n, f.fp);
            fflush(f.fp);
        }
    }

    // ---- signalling (ISO/IEC 23008-1 clause 10, A/331 7.2.3) ----

    void signalling(Flow& f, const uint8_t* p, size_t n) {
        if (n < 2) {
            error("signalling payload truncated");
            return;
        }
        const int fi = p[0] >> 6;
        const bool lng = (p[0] >> 1) & 1, agg = p[0] & 1;
        const int fc = p[1];
        p += 2;
        n -= 2;
        if (fi == 0) {
            f.sig_active = false;
            messages(f, p, n, agg, lng);
            return;
        }
        if (fi == 1) {
            f.sig.assign(p, p + std::min(n, kMaxSig));
            f.sig_active = true;
            f.sig_agg = agg;
            f.sig_long = lng;
            f.sig_fc = fc;
            return;
        }
        if (!f.sig_active || fc != f.sig_fc - 1 || f.sig.size() + n > kMaxSig) {
            if (f.sig_active) st.sig_errors++;
            f.sig_active = false;
            return;
        }
        f.sig.insert(f.sig.end(), p, p + n);
        f.sig_fc = fc;
        if (fi == 3) {
            f.sig_active = false;
            std::vector<uint8_t> m;
            m.swap(f.sig);
            messages(f, m.data(), m.size(), f.sig_agg, f.sig_long);
        }
    }

    void messages(Flow& f, const uint8_t* p, size_t n, bool agg, bool lng) {
        if (!agg) {
            message(f, p, n, 0);
            return;
        }
        Rd r(p, n);
        while (r.left() > 0) {
            const size_t len = lng ? r.u32() : r.u16();
            if (!r.ok || len > r.left()) {
                st.sig_errors++;
                return;
            }
            message(f, p + r.i, len, 0);
            r.skip(len);
        }
    }

    void message(Flow& f, const uint8_t* p, size_t n, int depth) {
        if (n < 5) {
            st.sig_errors++;
            return;
        }
        const int id = be16(p);
        const int version = p[2];
        // 32-bit length: PA, MPI and the ATSC 3.0 messages
        const bool lng = id == 0x0000 || (id >= 0x0001 && id <= 0x0010) || id >= 0x8000;
        const size_t h = lng ? 7 : 5;
        if (n < h) {
            st.sig_errors++;
            return;
        }
        size_t len = lng ? be32(p + 3) : be16(p + 3);
        const bool parsed = id == 0x0000 || (id >= 0x0011 && id <= 0x0020) || id == 0x8100 || id == 0x8101;
        if (len > n - h) {
            if (parsed) st.sig_errors++;  // (some messages, like ATEME's HRBM, do not follow the layout)
            len = n - h;
        }
        const uint8_t* b = p + h;
        st.messages++;
        if (id == 0x0000) {
            st.pa++;
            pa_message(f, b, len);
        } else if (id >= 0x0011 && id <= 0x0020) {
            st.mpt++;
            mp_table(f, b, len);
        } else if (id == 0x8100) {
            st.atsc3++;
            atsc3_message(f, b, len, version);
        } else if (id == 0x8101 && depth == 0) {
            // signed_mmt_message (A/331 7.2.4): the signed message, then the
            // signature (A/360; not verified here)
            st.signed_msgs++;
            message(f, b, len, depth + 1);
        } else {
            st.other++;
        }
    }

    void pa_message(Flow& f, const uint8_t* p, size_t n) {
        Rd r(p, n);
        const int nt = r.u8();
        r.skip(4 * (size_t)nt);  // table headers: the tables carry their own
        while (r.ok && r.left() >= 4) {
            const uint8_t* t = p + r.i;
            const size_t tl = 4 + (size_t)be16(t + 2);
            if (tl > r.left()) break;
            if (t[0] >= 0x11 && t[0] <= 0x20) mp_table(f, t, tl);
            r.skip(tl);
        }
    }

    void mp_table(Flow& f, const uint8_t* p, size_t n) {
        Rd r(p, n);
        const int tid = r.u8(), ver = r.u8();
        const size_t tl = r.u16();
        if (!r.ok) {
            st.sig_errors++;
            return;
        }
        if (tl + 4 < n) r.n = tl + 4;
        r.u8();  // reserved, MP_table_mode
        Svc& sv = svcs[f.service];
        if (tid == 0x20 || tid == 0x11) {
            const std::string pkg = r.str(r.u8());
            if (r.ok && pkg != st.package_id) st.package_id = pkg;
            r.skip(r.u16());  // MP_table_descriptors
            if (tid == 0x20) st.mpt_version = ver;
        }
        const int na = r.u8();
        for (int a = 0; a < na && r.ok; a++) {
            const int idt = r.u8();
            std::string raw;
            if (idt == 0x00) {
                r.u32();  // asset_id_scheme
                const uint32_t l = r.u32();
                if (l > r.left()) {
                    r.ok = false;
                    break;
                }
                raw = r.str(l);
            } else if (idt == 0x01) {  // URLs
                const int nu = r.u16();
                for (int u = 0; u < nu && r.ok; u++) {
                    std::string url = r.str(r.u16());
                    if (u == 0) raw = url;
                }
            } else {  // regex, DASH representation id, private
                raw = r.str(r.u16());
            }
            uint8_t at[4] = {0};
            for (auto& c : at) c = r.u8();
            const uint8_t fl = r.u8();
            if (fl & 1) {  // asset_clock_relation
                r.u8();
                if (r.u8() & 1) r.u32();  // asset_timescale
            }
            const int nl = r.u8();
            struct Loc {
                uint32_t ip;
                int port, pid;
            };
            std::vector<Loc> locs;
            for (int l = 0; l < nl && r.ok; l++) {
                const int lt = r.u8();
                if (lt == 0x00) {
                    locs.push_back({f.ip, f.port, r.u16()});
                } else if (lt == 0x01) {
                    r.u32();
                    const uint32_t ip = r.u32();
                    const int port = r.u16(), pid = r.u16();
                    locs.push_back({ip, port, pid});
                } else if (lt == 0x02) {
                    r.skip(36);  // IPv6
                } else if (lt == 0x03) {
                    r.skip(6);  // MPEG-2 TS
                } else if (lt == 0x04) {
                    r.skip(36);
                } else if (lt == 0x05) {
                    r.skip(r.u8());  // URL
                } else {
                    r.ok = false;  // unknown location type: its length is unknown
                }
            }
            const size_t dl = r.u16();
            if (!r.ok || dl > r.left()) {
                r.ok = false;
                break;
            }
            const uint8_t* desc = p + r.i;
            r.skip(dl);
            for (const Loc& L : locs) {
                if (!sessions.count({L.ip, L.port})) {
                    sessions[{L.ip, L.port}] = f.service;
                    st.sessions = sessions.size();
                }
                Flow* af = flow(L.ip, L.port, L.pid, f.service);
                if (!af) continue;
                const std::string type = fourcc(at);
                if (af->asset_raw != raw || af->info.type != type || !af->info.in_mpt) {
                    af->asset_raw = raw;
                    af->info.asset_id = asset_id_text(raw);
                    af->info.type = type;
                    af->info.in_mpt = true;
                    if (af->info.kind.empty()) af->info.kind = kind_of_type(type);
                    sv.changed = true;
                }
                mpu_timestamps(*af, desc, dl);
            }
        }
        if (!r.ok) st.sig_errors++;
    }

    void mpu_timestamps(Flow& f, const uint8_t* p, size_t n) {
        bool added = false;
        size_t i = 0;
        while (n - i >= 3) {
            const int tag = be16(p + i);
            const size_t len = p[i + 2];
            if (len > n - i - 3) break;
            if (tag == 0x0001) {  // MPU_timestamp_descriptor
                for (size_t k = 0; k + 12 <= len; k += 12) {
                    const uint32_t seq = be32(p + i + 3 + k);
                    const uint64_t t = be64(p + i + 3 + k + 4);
                    auto it = f.pts.find(seq);
                    if (it == f.pts.end() || it->second != t) {
                        f.pts[seq] = t;
                        f.info.timestamps++;
                        added = true;
                    }
                }
            }
            i += 3 + len;
        }
        while (f.pts.size() > kMaxPts) f.pts.erase(f.pts.begin());
        if (added) pump(f);
    }

    void atsc3_message(Flow& f, const uint8_t* p, size_t n, int version) {
        Rd r(p, n);
        r.u16();  // service_id
        const int type = r.u16();
        const int cver = r.u8(), comp = r.u8();
        const std::string uri = r.str(r.u8());
        const size_t cl = r.u32();
        if (!r.ok || cl > r.left()) {
            st.sig_errors++;
            return;
        }
        (void)version;
        std::vector<uint8_t> data(p + r.i, p + r.i + cl);
        if (comp == 0x02 || (data.size() > 2 && data[0] == 0x1f && data[1] == 0x8b)) {
            std::vector<uint8_t> z;
            if (!gunzip(data.data(), data.size(), z)) {
                error("mmt_atsc3_message content does not decompress");
                return;
            }
            data.swap(z);
        }
        Svc& sv = svcs[f.service];
        MmtContent& c = sv.contents[{type, uri}];
        c.count++;
        if (c.count > 1 && c.data == data && c.version == cver) return;
        c.service = f.service;
        c.type = type;
        c.version = cver;
        c.uri = uri;
        c.data = data;
        const std::string text(data.begin(), data.end());
        if (type == 0x0001) usbd(sv, text);
        else if (type == 0x0009) aspd(sv, data);
        else if (type == 0x0008) cad(sv, data);
        if (self->on_content) self->on_content(c);
        if (!dir.empty()) write_content(c);
    }

    void write_content(const MmtContent& c) {
        static const char* names[] = {"",          "usbd.xml",      "mpd.mpd",     "held.xml",  "aei.xml",
                                      "vspd.bin",  "staggercast.bin", "event.bin", "cad.bin",   "aspd.bin",
                                      "dwd.xml",   "rsat.xml",      "spd.bin"};
        std::string name;
        if (!c.uri.empty()) name = safe_name(c.uri.substr(c.uri.rfind('/') == std::string::npos ? 0 : c.uri.rfind('/') + 1));
        if (name.empty()) {
            if (c.type > 0 && c.type < (int)(sizeof names / sizeof names[0])) name = names[c.type];
            else {
                char b[32];
                snprintf(b, sizeof b, "content-%04x.bin", c.type);
                name = b;
            }
        }
        const std::string d = dir + "/" + service_dir(c.service) + "/mmt/sls";
        if (!mkdirs(d)) return;
        FILE* fp = fopen((d + "/" + name).c_str(), "wb");
        if (!fp) return;
        fwrite(c.data.data(), 1, c.data.size(), fp);
        fclose(fp);
    }

    // BundleDescriptionMMT: ComponentInfo (A/331 Table 7.4)
    void usbd(Svc& sv, const std::string& xml) {
        scan_tags(xml, [&](const std::string& name, const std::string& a, bool end) {
            if (end || name != "ComponentInfo") return;
            const std::string id = lower(attr(a, "componentId"));
            if (id.empty()) return;
            Svc::Comp c;
            const std::string t = attr(a, "componentType"), ro = attr(a, "componentRole");
            if (!t.empty()) c.type = atoi(t.c_str());
            if (!ro.empty()) c.role = atoi(ro.c_str());
            c.name = attr(a, "componentName");
            sv.comps[id] = c;
        });
        sv.changed = true;
    }

    // audio_stream_properties_descriptor (A/331 Table 7.22): the language of
    // each asset's first presentation
    void aspd(Svc& sv, const std::vector<uint8_t>& d) {
        Rd r(d.data(), d.size());
        if (d.size() >= 4 && be16(d.data()) == 0x0009) r.skip(4);
        const int na = r.u8();
        for (int a = 0; a < na && r.ok; a++) {
            const uint32_t il = r.u32();
            if (il > r.left()) return;
            const std::string id = lower(asset_id_text(r.str(il)));
            r.u32();  // codec_code
            const int np = r.u8();
            const uint8_t af = r.u8();
            const bool multi = af & 0x80, emerg = af & 0x40;
            std::string lang;
            for (int pr = 0; pr < np && r.ok; pr++) {
                r.u8();  // presentation_id
                const uint8_t fl = r.u8();
                if (fl & 0x40) {  // profile_channel_config_present
                    r.skip((fl & 0x20) ? 3 : 1);
                    r.skip((fl & 0x10) ? 3 : 1);
                }
                if (fl & 0x08) r.u8();  // audio_rendering_indication
                int nlang = 0;
                if (fl & 0x04) {
                    nlang = r.u8() + 1;
                    for (int l = 0; l < nlang && r.ok; l++) {
                        const std::string s = r.str(r.u8());
                        if (pr == 0 && l == 0) lang = s;
                    }
                }
                if (fl & 0x02) r.skip((size_t)nlang + 1);  // accessibility per language, role
                if (fl & 0x01) r.skip(r.u8());             // label
                if (multi) r.skip(r.u8());                 // presentation_aux_stream_info
            }
            if (multi) {
                const uint8_t m = r.u8();
                r.u8();
                if (m & 0x80) r.skip(r.u8() & 0x7f);
            }
            if (emerg) {
                const uint8_t e = r.u8();
                if (e & 0x80) r.skip(6);
                if (e & 0x40) r.skip(6);
            }
            if (r.ok && !lang.empty()) sv.lang[id] = lang;
        }
        sv.changed = true;
    }

    // caption_asset_descriptor (A/331 Table 7.31)
    void cad(Svc& sv, const std::vector<uint8_t>& d) {
        Rd r(d.data(), d.size());
        if (d.size() >= 4 && be16(d.data()) == 0x0008) r.skip(4);
        const int na = r.u8();
        for (int a = 0; a < na && r.ok; a++) {
            const uint32_t il = r.u32();
            if (il > r.left()) return;
            const std::string id = lower(asset_id_text(r.str(il)));
            const std::string lang = r.str(r.u8());
            r.skip(2);  // role, aspect ratio, easy reader, profile, 3D
            if (r.ok && !lang.empty()) sv.lang[id] = lang;
        }
        sv.changed = true;
    }

    // USBD, ASPD and CAD details onto the assets; tells the owner
    void notify_assets() {
        for (auto& kv : svcs) {
            Svc& sv = kv.second;
            if (!sv.changed) continue;
            sv.changed = false;
            for (auto& fk : flows) {
                Flow& f = fk.second;
                if (f.service != kv.first || f.asset_raw.empty()) continue;
                const auto forms = asset_id_forms(f.asset_raw);
                for (const std::string& id : forms) {
                    auto l = sv.lang.find(id);
                    if (l != sv.lang.end()) f.info.lang = l->second;
                }
                auto c = sv.comps.end();
                for (const std::string& id : forms)
                    if (c == sv.comps.end()) c = sv.comps.find(id);
                if (c != sv.comps.end()) {
                    f.info.role = c->second.role;
                    f.info.name = c->second.name;
                    if (f.info.kind.empty())
                        f.info.kind = c->second.type == 0 ? "audio" : c->second.type == 1 ? "video"
                                                       : c->second.type == 2 ? "captions" : "";
                }
            }
            if (!dir.empty()) write_assets(kv.first);
            if (self->on_assets) self->on_assets(kv.first);
        }
    }

    void write_assets(int service) {
        const std::string d = dir + "/" + service_dir(service) + "/mmt";
        if (!mkdirs(d)) return;
        FILE* fp = fopen((d + "/assets.txt").c_str(), "w");
        if (!fp) return;
        fprintf(fp, "# packet_id  session  kind  type  codec  language  asset_id\n");
        for (auto& kv : flows) {
            const Flow& f = kv.second;
            if (f.service != service || (!f.info.in_mpt && !f.info.have_init)) continue;
            fprintf(fp, "%d  %s:%d  %s  %s  %s  %s  %s\n", f.pid, ip_str(f.ip).c_str(), f.port,
                    f.info.kind.empty() ? "-" : f.info.kind.c_str(), f.info.type.empty() ? "-" : f.info.type.c_str(),
                    f.info.codec.empty() ? "-" : f.info.codec.c_str(), f.info.lang.empty() ? "-" : f.info.lang.c_str(),
                    f.info.asset_id.empty() ? "-" : f.info.asset_id.c_str());
        }
        fclose(fp);
    }
};

// ---------------------------------------------------------------------------

MmtReceiver::MmtReceiver(const std::string& dir) : d_(new Impl(this, dir)) {
    if (!dir.empty() && !mkdirs(dir)) LOGE("MMT: cannot create %s", dir.c_str());
}
MmtReceiver::~MmtReceiver() = default;

void MmtReceiver::set_services(const std::map<int, Service>& s) {
    d_->services = s;
    for (auto& kv : s) {
        const Service& v = kv.second;
        if (v.protocol != 2 || v.sls_ip.empty()) continue;
        const uint32_t ip = parse_ip(v.sls_ip);
        if (!ip) continue;
        d_->sessions[{ip, v.sls_port}] = v.id;
    }
    d_->st.sessions = d_->sessions.size();
}

void MmtReceiver::udp(uint32_t dst_ip, int dst_port, const uint8_t* p, size_t n) { d_->udp(dst_ip, dst_port, p, n); }

void MmtReceiver::flush() { d_->flush(); }

void MmtReceiver::forget() {
    for (auto& kv : d_->flows) {
        Impl::Flow& f = kv.second;
        f.open.clear();
        f.sig_active = false;
        f.have_psn = false;
        f.have_closed = false;
        f.need_rap = true;
        f.pts.clear();
    }
    for (auto& kv : d_->svcs) kv.second.contents.clear();
}

MmtStats MmtReceiver::stats() const {
    MmtStats s = d_->st;
    s.sessions = d_->sessions.size();
    return s;
}

std::vector<MmtAsset> MmtReceiver::assets(int service) const {
    std::vector<MmtAsset> v;
    for (auto& kv : d_->flows) {
        const Impl::Flow& f = kv.second;
        if (service >= 0 && f.service != service) continue;
        if (!f.info.in_mpt && !f.info.have_init) continue;  // signalling-only packet ids
        v.push_back(f.info);
    }
    return v;
}

std::vector<MmtContent> MmtReceiver::contents(int service) const {
    std::vector<MmtContent> v;
    for (auto& kv : d_->svcs) {
        if (service >= 0 && kv.first != service) continue;
        for (auto& c : kv.second.contents) v.push_back(c.second);
    }
    return v;
}

const char* MmtReceiver::content_type_name(int t) {
    switch (t) {
        case 0x0001: return "USBD";
        case 0x0002: return "MPD";
        case 0x0003: return "HELD";
        case 0x0004: return "AEI";
        case 0x0005: return "Video stream properties";
        case 0x0006: return "Staggercast";
        case 0x0007: return "Inband event";
        case 0x0008: return "Caption asset properties";
        case 0x0009: return "Audio stream properties";
        case 0x000A: return "DWD";
        case 0x000B: return "RSAT";
        case 0x000C: return "Security properties";
        default: return "unknown";
    }
}

const char* MmtReceiver::role_name(const std::string& kind, int r) {
    if (r == 255) return "unknown";
    if (kind == "audio") {
        static const char* n[] = {"main", "music and effects", "dialog", "commentary", "visually impaired",
                                  "hearing impaired", "voice-over"};
        if (r >= 0 && r < 7) return n[r];
    } else if (kind == "video") {
        static const char* n[] = {"primary", "alternative camera", "other alternative", "sign language",
                                  "follow subject", "3D left", "3D right", "3D depth", "video array part",
                                  "follow-subject metadata"};
        if (r >= 0 && r < 10) return n[r];
    } else if (kind == "captions") {
        static const char* n[] = {"main", "alternate", "commentary"};
        if (r >= 0 && r < 3) return n[r];
    }
    return "";
}

}  // namespace a3
}  // namespace atscrx
