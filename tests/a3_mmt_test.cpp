// SPDX-License-Identifier: GPL-3.0-or-later
// MMT receiver tests: MMTP streams built here (MPUs with and without hint
// samples, fragmented and aggregated MFUs, early and late movie fragment
// metadata, PA/MPT/ATSC 3.0/signed signalling, losses, timestamp jumps) go
// through MmtReceiver; the rebuilt fragmented MP4 is parsed back and
// compared with what went in. Then mutated copies of the packets are thrown
// at it (run it under ASan/UBSan).
//
//   a3mmttest [--fuzz N] [file.pcap ...]   (pcaps: MMT services of a real
//                         capture are also reassembled and fuzzed; N rounds)
#include "atsc3_alp.h"
#include "atsc3_mmt.h"
#include "common.h"

#include <zlib.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <cstring>
#include <map>
#include <random>
#include <string>
#include <vector>

using namespace atscrx;
using namespace atscrx::a3;
using Bytes = std::vector<uint8_t>;

static int g_fail = 0;
#define CHECK(c, ...)                                  \
    do {                                               \
        if (!(c)) {                                    \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
            fprintf(stderr, __VA_ARGS__);              \
            fprintf(stderr, "\n");                     \
            g_fail++;                                  \
        }                                              \
    } while (0)

// ---- byte building ----

static void p8(Bytes& b, uint32_t v) { b.push_back((uint8_t)v); }
static void p16(Bytes& b, uint32_t v) {
    p8(b, v >> 8);
    p8(b, v);
}
static void p32(Bytes& b, uint32_t v) {
    p16(b, v >> 16);
    p16(b, v);
}
static void p64(Bytes& b, uint64_t v) {
    p32(b, (uint32_t)(v >> 32));
    p32(b, (uint32_t)v);
}
static void pcc(Bytes& b, const char* t) { b.insert(b.end(), t, t + 4); }
static void pb(Bytes& b, const Bytes& x) { b.insert(b.end(), x.begin(), x.end()); }
static uint32_t g32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint64_t g64(const uint8_t* p) { return (uint64_t)g32(p) << 32 | g32(p + 4); }

static Bytes box(const char* t, const Bytes& body) {
    Bytes b;
    p32(b, (uint32_t)(8 + body.size()));
    pcc(b, t);
    pb(b, body);
    return b;
}
static Bytes fullbox(const char* t, int v, uint32_t flags, const Bytes& body) {
    Bytes x;
    p32(x, (uint32_t)v << 24 | flags);
    pb(x, body);
    return box(t, x);
}
static Bytes cat(std::initializer_list<Bytes> l) {
    Bytes b;
    for (auto& x : l) pb(b, x);
    return b;
}

static Bytes trak(uint32_t id, uint32_t ts, const char* handler, const char* codec, bool edts) {
    Bytes tk;
    p32(tk, 0), p32(tk, 0), p32(tk, id), p32(tk, 0), p32(tk, 0);
    tk.resize(tk.size() + 8 + 8 + 36 + 8, 0);
    Bytes md;
    p32(md, 0), p32(md, 0), p32(md, ts), p32(md, 0), p16(md, 0x55c4), p16(md, 0);
    Bytes hd;
    p32(hd, 0);
    pcc(hd, handler);
    hd.resize(hd.size() + 12, 0);
    hd.push_back(0);
    Bytes entry(8, 0);  // reserved, data_reference_index
    entry[7] = 1;
    entry.resize(78, 0);
    Bytes sd;
    p32(sd, 1);
    pb(sd, box(codec, entry));
    Bytes stbl = box("stbl", cat({fullbox("stsd", 0, 0, sd), fullbox("stts", 0, 0, Bytes(4, 0)),
                                  fullbox("stsc", 0, 0, Bytes(4, 0)), fullbox("stsz", 0, 0, Bytes(8, 0)),
                                  fullbox("stco", 0, 0, Bytes(4, 0))}));
    Bytes mdia = box("mdia", cat({fullbox("mdhd", 0, 0, md), fullbox("hdlr", 0, 0, hd), box("minf", stbl)}));
    Bytes el;
    p32(el, 1), p32(el, 0), p32(el, 3000), p32(el, 0x10000);  // one edit, media time 3000
    return box("trak", cat({fullbox("tkhd", 0, 3, tk), edts ? box("edts", fullbox("elst", 0, 0, el)) : Bytes(), mdia}));
}

// MPU metadata: ftyp + mmpu + moov (media track 1, hint track 2)
static Bytes mpu_metadata(uint32_t ts, const char* handler, const char* codec, bool hint, uint32_t seq) {
    Bytes ft;
    pcc(ft, "mpuf"), p32(ft, 0), pcc(ft, "isom");
    Bytes mm;
    p8(mm, 0x80), p32(mm, seq), p32(mm, 0), p32(mm, 1), p8(mm, 'x');
    Bytes mv(96, 0);
    mv[11] = 0;
    Bytes tx1, tx2;
    p32(tx1, 1), p32(tx1, 1), p32(tx1, 3000), p32(tx1, 0), p32(tx1, 0);
    p32(tx2, 2), p32(tx2, 1), p32(tx2, 0), p32(tx2, 0), p32(tx2, 0);
    Bytes moov = cat({fullbox("mvhd", 0, 0, mv), trak(1, ts, handler, codec, true),
                      hint ? trak(2, ts, "hint", "mmth", false) : Bytes(),
                      box("mvex", cat({fullbox("trex", 0, 0, tx1), hint ? fullbox("trex", 0, 0, tx2) : Bytes()}))});
    return cat({box("ftyp", ft), fullbox("mmpu", 0, 0, mm), box("moov", moov)});
}

struct Smp {
    Bytes data;
    uint32_t dur;
    int32_t cto;
};

// movie fragment metadata: moof (media traf, hint traf) + mdat header
static Bytes frag_metadata(const std::vector<Smp>& s, bool hint, uint32_t mfseq = 1) {
    uint32_t total = 0;
    for (auto& x : s) total += (uint32_t)x.data.size();
    auto moof = [&](uint32_t off) {
        Bytes th, td, tr;
        p32(th, 1);
        p64(td, 0);
        p32(tr, (uint32_t)s.size());
        p32(tr, off);
        for (auto& x : s) p32(tr, x.dur), p32(tr, (uint32_t)x.data.size()), p32(tr, (uint32_t)x.cto);
        Bytes traf = box("traf", cat({fullbox("tfhd", 0, 0x20000, th), fullbox("tfdt", 1, 0, td),
                                      fullbox("trun", 1, 0x0b01, tr)}));
        Bytes htraf;
        if (hint) {
            Bytes hh, ht;
            p32(hh, 2), p32(hh, 3000), p32(hh, 0);
            p32(ht, (uint32_t)s.size()), p32(ht, off + total);
            htraf = box("traf", cat({fullbox("tfhd", 0, 0x20018, hh), fullbox("trun", 0, 1, ht)}));
        }
        Bytes mf;
        p32(mf, mfseq);
        return box("moof", cat({fullbox("mfhd", 0, 0, mf), traf, htraf}));
    };
    Bytes m = moof(0);
    m = moof((uint32_t)m.size() + 8);
    p32(m, 8 + total);
    pcc(m, "mdat");
    return m;
}

static Bytes sample_bytes(int asset, uint32_t mpu, int i, size_t n) {
    Bytes b(n);
    uint32_t x = (uint32_t)asset * 7919u + mpu * 104729u + (uint32_t)i * 1299709u + 1;
    for (size_t j = 0; j < n; j++) {
        x = x * 1103515245u + 12345u;
        b[j] = (uint8_t)(x >> 16);
    }
    return b;
}

// ---- MMTP ----

struct Pkt {
    uint32_t ip;
    int port;
    Bytes b;
};

struct Sender {
    uint32_t ip;
    int port;
    std::map<int, uint32_t> psn;
    uint32_t counter = 0;
    std::vector<Pkt>* out;
    void send(int type, int pid, const Bytes& payload, bool skip = false) {
        Bytes b;
        p8(b, 0x60), p8(b, type), p16(b, pid), p32(b, 0x12345678), p32(b, psn[pid]++), p32(b, counter++), p16(b, 0xa400);
        pb(b, payload);
        if (!skip) out->push_back({ip, port, b});
    }
};

static Bytes mpu_payload(int ft, int fi, int agg, int fc, uint32_t seq, const Bytes& data) {
    Bytes body;
    p8(body, ft << 4 | 1 << 3 | fi << 1 | agg), p8(body, fc), p32(body, seq);
    pb(body, data);
    Bytes b;
    p16(b, (uint32_t)body.size());
    pb(b, body);
    return b;
}

static Bytes du_header(int sn, uint32_t off, uint32_t mfsn = 1) {
    Bytes b;
    p32(b, mfsn), p32(b, sn), p32(b, off), p8(b, 1), p8(b, 0);
    return b;
}

// the DU (hint sample + media) of sample i
static Bytes du_of(const std::vector<Smp>& s, int i, bool hint) {
    if (!hint) return s[i].data;
    uint32_t off = 8;
    for (int k = 0; k < i; k++) off += (uint32_t)s[k].data.size();
    Bytes b;
    p32(b, i), p8(b, 1), p32(b, 1), p32(b, i + 1), p8(b, 1), p8(b, 0), p32(b, off), p32(b, (uint32_t)s[i].data.size());
    p32(b, 11), pcc(b, "muli"), p8(b, 0), p16(b, 0);
    pb(b, s[i].data);
    return b;
}

// one MPU: metadata, MFUs fragmented at `chunk` bytes; options for tests
struct MpuOpts {
    bool hint = true, late_moof = false, aggregate = false, shuffle = false, dup = false;
    int movie_frags = 1;     // movie fragments in the MPU
    int mfsn_override = -1;  // DU headers give this movie fragment number instead
    bool const_offset = false;  // every fragment's DU header has the sample's mdat offset
    int lose_sample = -1, lose_frag = -1;  // drop this fragment (-2: all of them) of this sample
    bool lose_meta = false, lose_moof = false;
    size_t chunk = 500;
};

static void send_movie_fragment(std::vector<Bytes>& pl, uint32_t seq, uint32_t mfseq, const std::vector<Smp>& smp,
                                const MpuOpts& o, int first_index);

static void send_mpu(Sender& s, int pid, uint32_t seq, const std::vector<Smp>& smp, const char* handler,
                     const char* codec, uint32_t ts, const MpuOpts& o) {
    std::vector<Bytes> pl;
    Bytes meta = mpu_metadata(ts, handler, codec, o.hint, seq);
    if (!o.lose_meta) pl.push_back(mpu_payload(0, 0, 0, 0, seq, meta));
    const size_t per = (smp.size() + o.movie_frags - 1) / o.movie_frags;
    for (int g = 0; g < o.movie_frags; g++) {
        std::vector<Smp> part(smp.begin() + std::min(smp.size(), g * per),
                              smp.begin() + std::min(smp.size(), (g + 1) * per));
        send_movie_fragment(pl, seq, (uint32_t)g + 1, part, o, g == 0 ? 0 : 1);
    }
    for (auto& p : pl) s.send(0, pid, p);
}

static void send_movie_fragment(std::vector<Bytes>& pl, uint32_t seq, uint32_t mfseq, const std::vector<Smp>& smp,
                                const MpuOpts& o, int) {
    Bytes fm = frag_metadata(smp, o.hint, mfseq);
    const uint32_t mfsn = o.mfsn_override >= 0 ? (uint32_t)o.mfsn_override : mfseq;
    // the movie fragment metadata in two fragments
    std::vector<Bytes> fmp{mpu_payload(1, 1, 0, 1, seq, Bytes(fm.begin(), fm.begin() + fm.size() / 2)),
                           mpu_payload(1, 3, 0, 0, seq, Bytes(fm.begin() + fm.size() / 2, fm.end()))};
    if (!o.late_moof && !o.lose_moof) pl.insert(pl.end(), fmp.begin(), fmp.end());
    std::vector<Bytes> mfus;
    Bytes agg;
    for (int i = 0; i < (int)smp.size(); i++) {
        Bytes du = du_of(smp, i, o.hint);
        if (o.aggregate && du.size() + 20 < o.chunk) {
            Bytes unit = du_header(i + 1, 0, mfsn);
            pb(unit, du);
            if (!agg.empty() && agg.size() + unit.size() + 2 > o.chunk) {
                mfus.push_back(mpu_payload(2, 0, 1, 0, seq, agg));
                agg.clear();
            }
            p16(agg, (uint32_t)unit.size());
            pb(agg, unit);
            continue;
        }
        const size_t n = (du.size() + o.chunk - 1) / o.chunk;
        uint32_t mdat_pos = 0;
        for (int k = 0; k < i; k++) mdat_pos += (uint32_t)smp[k].data.size();
        for (size_t k = 0; k < n; k++) {
            const size_t a = k * o.chunk, e = std::min(du.size(), a + o.chunk);
            const int fi = n == 1 ? 0 : k == 0 ? 1 : k + 1 == n ? 3 : 2;
            Bytes d = du_header(i + 1, o.const_offset ? mdat_pos : (uint32_t)a, mfsn);
            d.insert(d.end(), du.begin() + a, du.begin() + e);
            if (i == o.lose_sample && ((int)k == o.lose_frag || o.lose_frag == -2)) continue;
            mfus.push_back(mpu_payload(2, fi, 0, (int)(n - 1 - k), seq, d));
        }
    }
    if (!agg.empty()) mfus.push_back(mpu_payload(2, 0, 1, 0, seq, agg));
    if (o.shuffle) {
        std::mt19937 r(seq);
        std::shuffle(mfus.begin(), mfus.end(), r);
    }
    if (o.dup && mfus.size() > 2) mfus.insert(mfus.begin() + 2, mfus[1]);
    pl.insert(pl.end(), mfus.begin(), mfus.end());
    if (o.late_moof && !o.lose_moof) pl.insert(pl.end(), fmp.begin(), fmp.end());
}

// ---- signalling ----

struct AssetDesc {
    std::string id, type;
    int pid;
    uint32_t ip = 0;  // another session (location type 0x01)
    int port = 0;
    std::vector<std::pair<uint32_t, uint64_t>> pts;
};

static Bytes mp_table(int tid, int ver, const std::vector<AssetDesc>& as, const std::string& pkg) {
    Bytes b;
    p8(b, 0xfd);
    if (tid == 0x20 || tid == 0x11) {
        p8(b, (uint32_t)pkg.size());
        b.insert(b.end(), pkg.begin(), pkg.end());
        p16(b, 0);
    }
    p8(b, (uint32_t)as.size());
    for (auto& a : as) {
        p8(b, 0), p32(b, 0), p32(b, (uint32_t)a.id.size());
        b.insert(b.end(), a.id.begin(), a.id.end());
        pcc(b, a.type.c_str());
        p8(b, 0xfc);
        p8(b, 1);
        if (a.ip) p8(b, 1), p32(b, 0x0a000001), p32(b, a.ip), p16(b, a.port), p16(b, a.pid);
        else p8(b, 0), p16(b, a.pid);
        Bytes d;
        if (!a.pts.empty()) {
            p16(d, 0x0001), p8(d, (uint32_t)(12 * a.pts.size()));
            for (auto& t : a.pts) p32(d, t.first), p64(d, t.second);
        }
        p16(b, (uint32_t)d.size());
        pb(b, d);
    }
    Bytes t;
    p8(t, tid), p8(t, ver), p16(t, (uint32_t)b.size());
    pb(t, b);
    return t;
}
static Bytes mpt_message(const Bytes& table) {
    Bytes m;
    p16(m, table[0]), p8(m, table[1]), p16(m, (uint32_t)table.size());
    pb(m, table);
    return m;
}
static Bytes pa_message(const Bytes& table) {
    Bytes body;
    p8(body, 1), p8(body, table[0]), p8(body, table[1]), p16(body, (uint32_t)table.size() - 4);
    pb(body, table);
    Bytes m;
    p16(m, 0), p8(m, 1), p32(m, (uint32_t)body.size());
    pb(m, body);
    return m;
}
static Bytes gz(const std::string& s) {
    z_stream zs{};
    deflateInit2(&zs, 6, Z_DEFLATED, 16 + MAX_WBITS, 8, Z_DEFAULT_STRATEGY);
    Bytes out(s.size() + 64);
    zs.next_in = (Bytef*)s.data();
    zs.avail_in = (uInt)s.size();
    zs.next_out = out.data();
    zs.avail_out = (uInt)out.size();
    deflate(&zs, Z_FINISH);
    out.resize(zs.total_out);
    deflateEnd(&zs);
    return out;
}
static Bytes atsc3_message(int svc, int type, const Bytes& content, bool gzipped) {
    Bytes body;
    p16(body, svc), p16(body, type), p8(body, 1), p8(body, gzipped ? 2 : 1), p8(body, 0);
    p32(body, (uint32_t)content.size());
    pb(body, content);
    Bytes m;
    p16(m, 0x8100), p8(m, 1), p32(m, (uint32_t)body.size());
    pb(m, body);
    return m;
}
static Bytes signed_message(const Bytes& inner) {
    Bytes body = inner;
    p16(body, 64);
    body.resize(body.size() + 64, 0x5a);
    Bytes m;
    p16(m, 0x8101), p8(m, 1), p32(m, (uint32_t)body.size());
    pb(m, body);
    return m;
}
// a signalling message, in fragments of `chunk` bytes
static void send_sig(Sender& s, int pid, const Bytes& msg, size_t chunk = 4000) {
    const size_t n = (msg.size() + chunk - 1) / chunk;
    for (size_t k = 0; k < n; k++) {
        const int fi = n == 1 ? 0 : k == 0 ? 1 : k + 1 == n ? 3 : 2;
        Bytes b;
        p8(b, fi << 6), p8(b, (uint32_t)(n - 1 - k));
        b.insert(b.end(), msg.begin() + k * chunk, msg.begin() + std::min(msg.size(), (k + 1) * chunk));
        s.send(2, pid, b);
    }
}
static void send_sig_aggregated(Sender& s, int pid, const std::vector<Bytes>& msgs) {
    Bytes b;
    p8(b, 0x01), p8(b, 0);  // A=1, H=0
    for (auto& m : msgs) {
        p16(b, (uint32_t)m.size());
        pb(b, m);
    }
    s.send(2, pid, b);
}

// ---- parsing the output back ----

struct OutFrag {
    uint32_t seq = 0, track = 0;
    uint64_t tfdt = 0;
    std::vector<Bytes> samples;
    std::vector<uint32_t> durs;
    std::vector<int64_t> ctos;
    bool ok = false;
};

static bool find_box(const uint8_t* p, size_t n, const char* t, const uint8_t** body, size_t* bn, size_t* at = nullptr) {
    size_t i = 0;
    while (n - i >= 8) {
        uint32_t sz = g32(p + i);
        if (sz < 8 || sz > n - i) return false;
        if (!memcmp(p + i + 4, t, 4)) {
            *body = p + i + 8;
            *bn = sz - 8;
            if (at) *at = i;
            return true;
        }
        i += sz;
    }
    return false;
}

static OutFrag parse_fragment(const Bytes& f) {
    OutFrag o;
    const uint8_t *moof, *x;
    size_t mn, xn, mat;
    if (!find_box(f.data(), f.size(), "moof", &moof, &mn, &mat)) return o;
    if (find_box(moof, mn, "mfhd", &x, &xn) && xn >= 8) o.seq = g32(x + 4);
    const uint8_t* traf;
    size_t tn;
    if (!find_box(moof, mn, "traf", &traf, &tn)) return o;
    // exactly one traf (the hint traf is gone)
    const uint8_t* rest = traf + tn;
    size_t rn = (size_t)(moof + mn - rest);
    const uint8_t* t2;
    size_t t2n;
    if (find_box(rest, rn, "traf", &t2, &t2n)) return o;
    if (find_box(traf, tn, "tfhd", &x, &xn) && xn >= 8) {
        o.track = g32(x + 4);
        if (!(g32(x) & 0x20000) || (g32(x) & 1)) return o;
    }
    if (!find_box(traf, tn, "tfdt", &x, &xn) || x[0] != 1) return o;
    o.tfdt = g64(x + 4);
    if (!find_box(traf, tn, "trun", &x, &xn)) return o;
    const uint32_t fl = g32(x) & 0xffffff, cnt = g32(x + 4);
    if (!(fl & 1) || (fl & 0xb00) != 0xb00) return o;
    const int32_t off = (int32_t)g32(x + 8);
    size_t q = 12 + ((fl & 4) ? 4 : 0);
    size_t pos = mat + (size_t)off;
    for (uint32_t i = 0; i < cnt; i++) {
        const uint32_t d = g32(x + q), sz = g32(x + q + 4);
        const int64_t c = (x[0] ? (int64_t)(int32_t)g32(x + q + 8) : (int64_t)g32(x + q + 8));
        q += 12;
        if (pos + sz > f.size()) return o;
        o.samples.emplace_back(f.begin() + pos, f.begin() + pos + sz);
        o.durs.push_back(d);
        o.ctos.push_back(c);
        pos += sz;
    }
    // the mdat holds exactly the samples
    const uint8_t* md;
    size_t mdn;
    if (!find_box(f.data(), f.size(), "mdat", &md, &mdn)) return o;
    o.ok = pos == f.size() && (size_t)(md - f.data()) == mat + mn + 16;
    return o;
}

struct Out {
    std::map<int, Bytes> init;
    std::map<int, std::vector<OutFrag>> frags;
    std::map<int, MmtAsset> last;
    std::vector<MmtContent> contents;
};

static void attach(MmtReceiver& r, Out& o) {
    r.on_media = [&o](const MmtAsset& a, const uint8_t* p, size_t n, bool init) {
        o.last[a.packet_id] = a;
        if (init) o.init[a.packet_id].assign(p, p + n);
        else o.frags[a.packet_id].push_back(parse_fragment(Bytes(p, p + n)));
    };
    r.on_content = [&o](const MmtContent& c) { o.contents.push_back(c); };
}

static std::map<int, Service> one_service(uint32_t ip, int port, int id = 7) {
    Service s;
    s.id = id;
    s.major = 9;
    s.minor = 1;
    s.protocol = 2;
    s.name = "T";
    char b[32];
    snprintf(b, sizeof b, "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
    s.sls_ip = b;
    s.sls_port = port;
    return {{id, s}};
}

static void feed(MmtReceiver& r, const std::vector<Pkt>& v) {
    for (auto& p : v) r.udp(p.ip, p.port, p.b.data(), p.b.size());
}

static std::vector<Smp> video_samples(int asset, uint32_t mpu, int n, uint32_t dur) {
    // I P B B P B B ...: decode order with composition offsets
    std::vector<Smp> v;
    for (int i = 0; i < n; i++) {
        const size_t sz = i == 0 ? 2500 : 300 + (size_t)((i * 37) % 700);
        const int32_t cto = i == 0 ? (int32_t)dur : (i % 3 == 1) ? (int32_t)(3 * dur) : 0;
        v.push_back({sample_bytes(asset, mpu, i, sz), dur, cto});
    }
    return v;
}
static std::vector<Smp> audio_samples(int asset, uint32_t mpu, int n, uint32_t dur) {
    std::vector<Smp> v;
    for (int i = 0; i < n; i++) v.push_back({sample_bytes(asset, mpu, i, 150 + (size_t)(i % 5) * 13), dur, 0});
    return v;
}

static const uint32_t kIp = 0xefff0901, kIp2 = 0xefff0902;
static const int kPort = 5000, kPort2 = 5001;
static const uint64_t kNtp0 = (uint64_t)3970000000u << 32;

static uint64_t ntp_s(double s) { return kNtp0 + (uint64_t)llround(s * 4294967296.0); }

// ---- tests ----

// a video asset, 6 MPUs; per-MPU options; returns what came out
static Out run_video(std::function<void(uint32_t, MpuOpts&)> opts, bool timestamps = true, int mpus = 6) {
    std::vector<Pkt> pk;
    Sender s{kIp, kPort, {}, 0, &pk};
    const uint32_t ts = 90000, dur = 3000;  // 30 fps
    for (uint32_t m = 1; m <= (uint32_t)mpus; m++) {
        AssetDesc a{"vid", "hvc1", 0x100, 0, 0, {}};
        if (timestamps) a.pts.push_back({m, ntp_s((m - 1) * 0.4)});
        send_sig(s, 0x100, mpt_message(mp_table(0x11, m, {a}, "PKG")));
        MpuOpts o;
        opts(m, o);
        send_mpu(s, 0x100, m, video_samples(1, m, 12, dur), "vide", "hvc1", ts, o);
    }
    MmtReceiver r("");
    Out out;
    attach(r, out);
    r.set_services(one_service(kIp, kPort));
    feed(r, pk);
    r.flush();
    out.last[0x100] = r.assets().empty() ? MmtAsset() : r.assets()[0];
    return out;
}

static void expect_mpu(const Out& o, size_t k, uint32_t mpu, const char* what, int lost_sample = -1) {
    auto it = o.frags.find(0x100);
    CHECK(it != o.frags.end() && it->second.size() > k, "%s: fragment %zu missing", what, k);
    if (it == o.frags.end() || it->second.size() <= k) return;
    const OutFrag& f = it->second[k];
    CHECK(f.ok, "%s: fragment %zu does not parse", what, k);
    auto want = video_samples(1, mpu, 12, 3000);
    CHECK(f.samples.size() == want.size(), "%s: %zu samples, want %zu", what, f.samples.size(), want.size());
    for (size_t i = 0; i < want.size() && i < f.samples.size(); i++) {
        if ((int)i == lost_sample) continue;
        CHECK(f.samples[i] == want[i].data, "%s: MPU %u sample %zu differs", what, mpu, i);
        CHECK(f.ctos[i] == want[i].cto && f.durs[i] == want[i].dur, "%s: sample %zu timing", what, i);
    }
    CHECK(f.track == 1, "%s: track %u", what, f.track);
}

static void test_basic() {
    for (int variant = 0; variant < 7; variant++) {
        const char* names[] = {"hint", "no hint", "late moof", "shuffled+dup", "aggregated", "big chunks",
                               "repeated offsets"};
        Out o = run_video([&](uint32_t, MpuOpts& m) {
            m.const_offset = variant == 6;
            m.hint = variant != 1 && variant != 4;
            m.late_moof = variant == 2;
            m.shuffle = m.dup = variant == 3;
            m.aggregate = variant == 4;
            if (variant == 4) m.chunk = 1400;
            if (variant == 5) m.chunk = 60000;
        });
        CHECK(o.init.count(0x100), "%s: no init", names[variant]);
        CHECK(o.frags[0x100].size() == 6, "%s: %zu fragments", names[variant], o.frags[0x100].size());
        for (size_t k = 0; k < o.frags[0x100].size(); k++) expect_mpu(o, k, (uint32_t)k + 1, names[variant]);
        // init: one track, no hint track, no edit list, no MMT boxes
        const Bytes& in = o.init[0x100];
        const uint8_t* moov;
        size_t mn;
        CHECK(find_box(in.data(), in.size(), "moov", &moov, &mn), "init without moov");
        std::string s(in.begin(), in.end());
        CHECK(s.find("hint") == std::string::npos && s.find("mmth") == std::string::npos &&
                  s.find("edts") == std::string::npos && s.find("mmpu") == std::string::npos &&
                  s.find("trep") == std::string::npos,
              "%s: init keeps MMT parts", names[variant]);
        CHECK(s.find("hvc1") != std::string::npos && s.find("trex") != std::string::npos, "init lost the track");
        // decode times: MPU k presented at 0.4 s * (k-1) + 10 s; the first sample
        // in presentation order is sample 0 (cto 3000 = 1 frame) -> tfdt = T - 3000
        for (size_t k = 0; k < o.frags[0x100].size(); k++) {
            const int64_t want = (int64_t)llround((10.0 + 0.4 * k) * 90000) - 3000;
            CHECK(std::llabs((long long)o.frags[0x100][k].tfdt - want) <= 1, "%s: MPU %zu tfdt %llu want %lld",
                  names[variant], k + 1, (unsigned long long)o.frags[0x100][k].tfdt, (long long)want);
            CHECK(o.frags[0x100][k].seq == k + 1, "%s: mfhd sequence %u", names[variant], o.frags[0x100][k].seq);
        }
        CHECK(o.last[0x100].complete == 6 && o.last[0x100].partial == 0, "%s: %llu complete %llu partial",
              names[variant], (unsigned long long)o.last[0x100].complete, (unsigned long long)o.last[0x100].partial);
    }
}

// MPUs of several movie fragments, and MFUs whose movie fragment number does
// not match the moof's
static void test_movie_fragments() {
    for (int variant = 0; variant < 3; variant++) {
        const char* names[] = {"3 movie fragments", "3 movie fragments, late moofs", "mismatched numbering"};
        Out o = run_video([&](uint32_t, MpuOpts& m) {
            m.movie_frags = variant < 2 ? 3 : 1;
            m.late_moof = variant == 1;
            if (variant == 2) m.mfsn_override = 7;
        });
        const size_t per_mpu = variant < 2 ? 3 : 1;
        CHECK(o.frags[0x100].size() == 6 * per_mpu, "%s: %zu fragments", names[variant], o.frags[0x100].size());
        if (o.frags[0x100].size() != 6 * per_mpu) continue;
        uint64_t next = 0;
        for (uint32_t m = 1; m <= 6; m++) {
            auto want = video_samples(1, m, 12, 3000);
            std::vector<Bytes> got;
            for (size_t k = 0; k < per_mpu; k++) {
                const OutFrag& f = o.frags[0x100][(m - 1) * per_mpu + k];
                CHECK(f.ok, "%s: MPU %u fragment %zu does not parse", names[variant], m, k);
                got.insert(got.end(), f.samples.begin(), f.samples.end());
                if (k == 0) {
                    const int64_t t = (int64_t)llround((10.0 + 0.4 * (m - 1)) * 90000) - 3000;
                    CHECK(std::llabs((long long)f.tfdt - t) <= 1, "%s: MPU %u tfdt %llu want %lld", names[variant], m,
                          (unsigned long long)f.tfdt, (long long)t);
                } else {
                    CHECK(f.tfdt == next, "%s: MPU %u fragment %zu tfdt %llu want %llu", names[variant], m, k,
                          (unsigned long long)f.tfdt, (unsigned long long)next);
                }
                uint64_t d = 0;
                for (auto x : f.durs) d += x;
                next = f.tfdt + d;
            }
            CHECK(got.size() == want.size(), "%s: MPU %u has %zu samples", names[variant], m, got.size());
            for (size_t i = 0; i < got.size() && i < want.size(); i++)
                CHECK(got[i] == want[i].data, "%s: MPU %u sample %zu differs", names[variant], m, i);
        }
    }
}

static void test_losses() {
    // a fragment of sample 5 of MPU 3 lost: MPU 3 goes out zero-filled once MPU 5 starts
    {
        Out o = run_video([](uint32_t m, MpuOpts& x) {
            if (m == 3) x.lose_sample = 5, x.lose_frag = 0;
        });
        CHECK(o.frags[0x100].size() == 6, "lost fragment: %zu fragments", o.frags[0x100].size());
        expect_mpu(o, 2, 3, "lost fragment", 5);
        if (o.frags[0x100].size() > 2 && o.frags[0x100][2].samples.size() > 5) {
            const Bytes& z = o.frags[0x100][2].samples[5];
            const size_t zeros = std::count(z.begin(), z.end(), 0);
            CHECK(zeros >= 400, "lost fragment: %zu zero bytes in the damaged sample", zeros);
        }
        CHECK(o.last[0x100].partial == 1 && o.last[0x100].missing_bytes >= 400, "lost fragment: partial %llu",
              (unsigned long long)o.last[0x100].partial);
    }
    // the first fragment (with the hint sample) of MPU 2's first sample lost:
    // the rest of the sample still lands in the right place
    {
        Out o = run_video([](uint32_t m, MpuOpts& x) {
            if (m == 2) x.lose_sample = 0, x.lose_frag = 0;
        });
        CHECK(o.frags[0x100].size() == 6, "lost RAP fragment: %zu fragments", o.frags[0x100].size());
        if (o.frags[0x100].size() == 6 && o.frags[0x100][1].samples.size() == 12) {
            const Bytes& s0 = o.frags[0x100][1].samples[0];
            const Bytes want = video_samples(1, 2, 12, 3000)[0].data;
            CHECK(std::equal(s0.begin() + 500, s0.end(), want.begin() + 500) && s0[0] == 0 && s0[400] == 0,
                  "lost RAP fragment: sample 0 misplaced");
        }
        CHECK(o.last[0x100].partial == 1, "lost RAP fragment: partial %llu", (unsigned long long)o.last[0x100].partial);
    }
    // the whole first sample (random access point) of MPU 2 lost: MPU 2 is left out
    {
        Out o = run_video([](uint32_t m, MpuOpts& x) {
            if (m == 2) x.lose_sample = 0, x.lose_frag = -2;
        });
        CHECK(o.frags[0x100].size() == 5, "lost RAP: %zu fragments", o.frags[0x100].size());
        CHECK(o.last[0x100].dropped == 1, "lost RAP: dropped %llu", (unsigned long long)o.last[0x100].dropped);
    }
    // movie fragment metadata of MPU 4 lost: dropped, the rest fine and in order
    {
        Out o = run_video([](uint32_t m, MpuOpts& x) { x.lose_moof = m == 4; });
        CHECK(o.frags[0x100].size() == 5, "lost moof: %zu fragments", o.frags[0x100].size());
        if (o.frags[0x100].size() == 5) {
            expect_mpu(o, 3, 5, "lost moof");
            CHECK(o.frags[0x100][3].seq == 4, "lost moof: sequence numbers continue");
            const int64_t want = (int64_t)llround((10.0 + 0.4 * 4) * 90000) - 3000;  // MPU 5's own time
            CHECK(std::llabs((long long)o.frags[0x100][3].tfdt - want) <= 1, "lost moof: gap kept");
        }
        CHECK(o.last[0x100].dropped == 1, "lost moof: dropped %llu", (unsigned long long)o.last[0x100].dropped);
    }
    // metadata (moov) of MPU 1 lost: MPU 1 waits for MPU 2's
    {
        Out o = run_video([](uint32_t m, MpuOpts& x) { x.lose_meta = m == 1; });
        CHECK(o.frags[0x100].size() == 6, "lost first moov: %zu fragments", o.frags[0x100].size());
        expect_mpu(o, 0, 1, "lost first moov");
    }
    // no MPU timestamps at all: continuous timeline from 10 s
    {
        Out o = run_video([](uint32_t, MpuOpts&) {}, false);
        CHECK(o.frags[0x100].size() == 6, "no timestamps: %zu fragments", o.frags[0x100].size());
        for (size_t k = 0; k < o.frags[0x100].size(); k++) {
            const int64_t want = (int64_t)(10 * 90000) + (int64_t)k * 36000 - 3000;
            CHECK(std::llabs((long long)o.frags[0x100][k].tfdt - want) <= 1, "no timestamps: tfdt %llu want %lld",
                  (unsigned long long)o.frags[0x100][k].tfdt, (long long)want);
        }
    }
}

// video and audio: shared timeline (A/V offset kept), PA + signed/gzipped USBD,
// audio in another session, aggregated signalling, fragmented signalling,
// then the source loops (timestamps jump back)
static void test_service() {
    std::vector<Pkt> pk;
    Sender s{kIp, kPort, {}, 0, &pk};
    Sender s2{kIp2, kPort2, {}, 0, &pk};
    const std::string usbd =
        "<?xml version=\"1.0\"?><BundleDescriptionMMT><UserServiceDescription serviceId=\"7\">"
        "<ComponentInfo componentType=\"1\" componentRole=\"0\" componentId=\"vid\" componentName=\"Main video\"/>"
        "<ComponentInfo componentType=\"0\" componentRole=\"4\" componentId=\"aud\" componentName=\"Described\"/>"
        "</UserServiceDescription></BundleDescriptionMMT>" +
        std::string(3000, ' ');  // long enough to need several packets
    Bytes aspd;
    {
        // one asset "aud": codec mp4a, one presentation with profile, channels and language "es"
        Bytes b;
        p8(b, 1), p32(b, 3), p8(b, 'a'), p8(b, 'u'), p8(b, 'd'), pcc(b, "mp4a"), p8(b, 1), p8(b, 0x3f);
        p8(b, 0), p8(b, 0x44), p8(b, 2), p8(b, 2), p8(b, 0), p8(b, 2), p8(b, 'e'), p8(b, 's');
        p16(aspd, 0x0009), p16(aspd, (uint32_t)b.size());
        pb(aspd, b);
    }
    const uint32_t vts = 90000, ats = 48000;
    std::vector<Pkt> loop1;
    for (int loop = 0; loop < 2; loop++) {
        if (loop == 1) pk.swap(loop1);
        for (uint32_t m = 1; m <= 5; m++) {
            AssetDesc v{"vid", "hvc1", 0x100, 0, 0, {{m, ntp_s((m - 1) * 0.4)}}};
            AssetDesc a{"aud", "mp4a", 0x200, kIp2, kPort2, {{m, ntp_s((m - 1) * 0.4 + 0.25)}}};
            send_sig(s, 0, pa_message(mp_table(0x20, m, {v, a}, "PKG")), 70);
            send_sig(s, 0, signed_message(atsc3_message(7, 0x0001, gz(usbd), true)), 300);
            send_sig_aggregated(s, 0, {atsc3_message(7, 0x0009, aspd, false), mpt_message(mp_table(0x20, m, {v, a}, "PKG"))});
            MpuOpts o;
            send_mpu(s, 0x100, m, video_samples(1, m, 12, 3000), "vide", "hvc1", vts, o);
            MpuOpts oa;
            oa.hint = false;
            oa.aggregate = true;
            oa.chunk = 1000;
            send_mpu(s2, 0x200, m, audio_samples(2, m, 20, 960), "soun", "mp4a", ats, oa);
        }
    }
    MmtReceiver r("");
    Out out;
    attach(r, out);
    r.set_services(one_service(kIp, kPort));
    feed(r, loop1);
    r.forget();  // the source looped (what the app's virtual tuner reports)
    feed(r, pk);
    r.flush();
    auto& vf = out.frags[0x100];
    auto& af = out.frags[0x200];
    CHECK(vf.size() == 10 && af.size() == 10, "service: %zu video and %zu audio fragments", vf.size(), af.size());
    if (vf.size() >= 5 && af.size() >= 5) {
        // presentation time of the first sample of each: audio 0.25 s after video
        const double tv = (double)(vf[0].tfdt + 3000) / vts, ta = (double)af[0].tfdt / ats;
        CHECK(std::fabs(ta - tv - 0.25) < 1e-4, "service: A/V offset %.6f s, want 0.25", ta - tv);
        for (size_t k = 0; k < 5; k++) {
            auto want = audio_samples(2, (uint32_t)k + 1, 20, 960);
            CHECK(af[k].ok && af[k].samples.size() == 20, "service: audio fragment %zu", k);
            for (size_t i = 0; i < want.size() && i < af[k].samples.size(); i++)
                CHECK(af[k].samples[i] == want[i].data, "service: audio MPU %zu sample %zu differs", k + 1, i);
        }
    }
    // after the loop: decode times keep going up, and A/V stay 0.25 s apart
    for (size_t k = 1; k < vf.size(); k++) CHECK(vf[k].tfdt > vf[k - 1].tfdt, "service: video tfdt goes back at %zu", k);
    for (size_t k = 1; k < af.size(); k++) CHECK(af[k].tfdt > af[k - 1].tfdt, "service: audio tfdt goes back at %zu", k);
    if (vf.size() == 10 && af.size() == 10) {
        const double tv = (double)(vf[5].tfdt + 3000) / vts, ta = (double)af[5].tfdt / ats;
        CHECK(std::fabs(ta - tv - 0.25) < 0.01, "service: A/V offset after the loop %.6f s", ta - tv);
    }
    // signalling applied to the assets
    std::map<int, MmtAsset> as;
    for (auto& a : r.assets()) as[a.packet_id] = a;
    CHECK(as[0x100].kind == "video" && as[0x100].type == "hvc1" && as[0x100].name == "Main video",
          "service: video asset '%s' '%s' '%s'", as[0x100].kind.c_str(), as[0x100].type.c_str(), as[0x100].name.c_str());
    CHECK(as[0x200].kind == "audio" && as[0x200].lang == "es" && as[0x200].role == 4 && as[0x200].ip == kIp2,
          "service: audio asset lang '%s' role %d", as[0x200].lang.c_str(), as[0x200].role);
    const MmtStats st = r.stats();
    CHECK(st.package_id == "PKG" && st.signed_msgs >= 10 && st.pa >= 10 && st.sig_errors == 0,
          "service: package '%s' signed %llu PA %llu errors %llu", st.package_id.c_str(),
          (unsigned long long)st.signed_msgs, (unsigned long long)st.pa, (unsigned long long)st.sig_errors);
    bool got_usbd = false;
    for (auto& c : out.contents)
        if (c.type == 1 && std::string(c.data.begin(), c.data.end()) == usbd) got_usbd = true;
    CHECK(got_usbd, "service: USBD not delivered decompressed");
    CHECK(out.init.count(0x100) && out.init.count(0x200), "service: inits");
}

// an encrypted sample entry marks the asset protected
static void test_protected() {
    std::vector<Pkt> pk;
    Sender s{kIp, kPort, {}, 0, &pk};
    for (uint32_t m = 1; m <= 3; m++) {
        AssetDesc a{"vid", "hvc1", 0x100, 0, 0, {{m, ntp_s((m - 1) * 0.4)}}};
        send_sig(s, 0x100, mpt_message(mp_table(0x11, m, {a}, "PKG")));
        send_mpu(s, 0x100, m, video_samples(1, m, 12, 3000), "vide", "encv", 90000, MpuOpts());
    }
    MmtReceiver r("");
    r.set_services(one_service(kIp, kPort));
    feed(r, pk);
    auto as = r.assets();
    CHECK(as.size() == 1 && as[0].prot && as[0].kind == "video", "protected: asset not marked");
}

// mutated packets: no crashes, no runaway memory (ASan/UBSan builds check the rest)
static void fuzz(const std::vector<Pkt>& base, const std::map<int, Service>& svc, int rounds, const char* what) {
    std::mt19937 rng(12345);
    size_t frags = 0;
    for (int round = 0; round < rounds; round++) {
        MmtReceiver r("");
        r.on_media = [&](const MmtAsset&, const uint8_t* p, size_t n, bool) {
            frags++;
            if (n) (void)p[n - 1];
        };
        r.set_services(svc);
        for (const Pkt& pk : base) {
            Bytes b = pk.b;
            const int kind = (int)(rng() % 10);
            if (kind == 0 && !b.empty()) {
                for (int k = 0; k < 4; k++) b[rng() % b.size()] ^= (uint8_t)(1u << (rng() % 8));
            } else if (kind == 1 && b.size() > 1) {
                b.resize(rng() % b.size());
            } else if (kind == 2 && b.size() > 30) {
                // lengths and counters: the bytes right after the MMTP header
                for (int k = 0; k < 3; k++) b[18 + rng() % 12] = (uint8_t)rng();
            } else if (kind == 3) {
                continue;  // lost
            }
            r.udp(pk.ip, pk.port, b.data(), b.size());
        }
        r.flush();
        (void)r.stats();
        (void)r.assets();
    }
    printf("  fuzz %s: %d rounds over %zu packets, %zu outputs\n", what, rounds, base.size(), frags);
}

static std::vector<Pkt> service_packets() {
    std::vector<Pkt> pk;
    Sender s{kIp, kPort, {}, 0, &pk};
    for (uint32_t m = 1; m <= 4; m++) {
        AssetDesc v{"vid", "hvc1", 0x100, 0, 0, {{m, ntp_s((m - 1) * 0.4)}}};
        AssetDesc a{"aud", "mp4a", 0x200, 0, 0, {{m, ntp_s((m - 1) * 0.4)}}};
        send_sig(s, 0, pa_message(mp_table(0x20, m, {v, a}, "PKG")), 50);
        send_sig(s, 0, signed_message(atsc3_message(7, 0x0001, gz("<UserServiceDescription/>"), true)), 30);
        MpuOpts o;
        o.late_moof = m % 2;
        send_mpu(s, 0x100, m, video_samples(1, m, 8, 3000), "vide", "hvc1", 90000, o);
        MpuOpts oa;
        oa.hint = m % 2;
        oa.aggregate = true;
        send_mpu(s, 0x200, m, audio_samples(2, m, 10, 960), "soun", "mp4a", 48000, oa);
    }
    return pk;
}

// a pcap: LLS + the MMT services' UDP packets
static bool read_pcap(const char* path, std::vector<Pkt>& out, std::map<int, Service>& svc) {
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    uint8_t gh[24];
    if (fread(gh, 1, 24, f) != 24) {
        fclose(f);
        return false;
    }
    uint32_t lt;
    memcpy(&lt, gh + 20, 4);
    IpHandler iph("");
    iph.on_slt = [&](const std::map<int, Service>& s) { svc = s; };
    iph.on_udp = [&](uint32_t ip, int port, const uint8_t* p, size_t n) { out.push_back({ip, port, Bytes(p, p + n)}); };
    std::vector<uint8_t> pkt(262144);
    uint8_t rh[16];
    while (fread(rh, 1, 16, f) == 16) {
        uint32_t incl;
        memcpy(&incl, rh + 8, 4);
        if (incl > pkt.size() || fread(pkt.data(), 1, incl, f) != incl) break;
        size_t off = (lt & 0xffff) == 1 ? 14 : 0;
        if (incl > off + 20) iph.handle(pkt.data() + off, incl - off, 0);
    }
    fclose(f);
    return true;
}

int main(int argc, char** argv) {
    g_verbose = 0;
    int rounds = 20;
    std::vector<const char*> pcaps;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--fuzz") && i + 1 < argc) rounds = atoi(argv[++i]);
        else pcaps.push_back(argv[i]);
    }
    printf("MMT receiver tests\n");
    test_basic();
    printf("  MPU variants done (%d failures so far)\n", g_fail);
    test_movie_fragments();
    printf("  movie fragments done (%d failures so far)\n", g_fail);
    test_losses();
    printf("  losses done (%d failures so far)\n", g_fail);
    test_service();
    test_protected();
    printf("  service done (%d failures so far)\n", g_fail);
    fuzz(service_packets(), one_service(kIp, kPort), 15 * rounds, "built stream");
    for (const char* path : pcaps) {
        std::vector<Pkt> pk;
        std::map<int, Service> svc;
        if (!read_pcap(path, pk, svc)) {
            printf("  %s: cannot read\n", path);
            g_fail++;
            continue;
        }
        // multicast packets only (the LLS and unicast are not this test's job)
        std::vector<Pkt> mm;
        for (auto& p : pk)
            for (auto& kv : svc)
                if (kv.second.protocol == 2 && (p.ip >> 24) == 239) {
                    mm.push_back(p);
                    break;
                }
        pk.swap(mm);
        MmtReceiver r("");
        size_t frags = 0, inits = 0;
        r.on_media = [&](const MmtAsset&, const uint8_t*, size_t, bool init) { (init ? inits : frags)++; };
        r.set_services(svc);
        feed(r, pk);
        r.flush();
        printf("  %s: %zu UDP packets, %zu MMT assets, %zu inits, %zu fragments\n", path, pk.size(),
               r.assets().size(), inits, frags);
        CHECK(frags > 0, "%s: nothing rebuilt", path);
        fuzz(pk, svc, rounds, path);
    }
    printf(g_fail ? "MMT tests: %d FAILED\n" : "MMT tests: all passed\n", g_fail);
    return g_fail ? 1 : 0;
}
