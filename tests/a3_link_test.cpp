// SPDX-License-Identifier: GPL-3.0-or-later
// Link layer and signalling tests: baseband packet pointers, ALP single /
// concatenated / segmented packets, resynchronisation, LMT, IPv4 fragments,
// LLS (plain and SignedMultiTable SLTs, LLS groups) and ROUTE SLS envelopes
// (nested multipart/signed, afdt:fileTemplate, entity mode).
#include "atsc3_alp.h"
#include "atsc3_route.h"

#include <zlib.h>

#include <cstdio>
#include <cstring>
#include <deque>
#include <random>
#include <string>
#include <vector>

using namespace atscrx;
using namespace atscrx::a3;

static int fails = 0;
#define CHECK(c, ...)                         \
    do {                                      \
        if (!(c)) {                           \
            fprintf(stderr, "FAIL: ");        \
            fprintf(stderr, __VA_ARGS__);     \
            fprintf(stderr, "\n");            \
            fails++;                          \
        }                                     \
    } while (0)

typedef std::vector<uint8_t> Bytes;

// ---------------------------------------------------------------------------
static Bytes udp_ip(uint32_t dst, int port, const Bytes& pl, uint16_t id = 0, uint32_t src = 0xC0A80001) {
    Bytes p(28 + pl.size());
    const size_t tot = p.size();
    uint8_t h[20] = {0x45, 0, (uint8_t)(tot >> 8), (uint8_t)tot, (uint8_t)(id >> 8), (uint8_t)id, 0x40, 0, 1, 17,
                     0, 0, (uint8_t)(src >> 24), (uint8_t)(src >> 16), (uint8_t)(src >> 8), (uint8_t)src,
                     (uint8_t)(dst >> 24), (uint8_t)(dst >> 16), (uint8_t)(dst >> 8), (uint8_t)dst};
    memcpy(p.data(), h, 20);
    const size_t ul = 8 + pl.size();
    uint8_t u[8] = {0x12, 0x34, (uint8_t)(port >> 8), (uint8_t)port, (uint8_t)(ul >> 8), (uint8_t)ul, 0, 0};
    memcpy(p.data() + 20, u, 8);
    if (!pl.empty()) memcpy(p.data() + 28, pl.data(), pl.size());
    return p;
}

static Bytes payload(size_t n, uint32_t seed) {
    Bytes b(n);
    std::mt19937 r(seed);
    for (auto& x : b) x = (uint8_t)r();
    return b;
}

static Bytes alp_single(const Bytes& ip, bool sid = false, bool ext = false, int pt = 0) {
    Bytes a;
    const size_t n = ip.size();
    if (n < 2048 && !sid && !ext) {
        a.push_back((uint8_t)((pt << 5) | (n >> 8)));
        a.push_back((uint8_t)n);
    } else {
        a.push_back((uint8_t)((pt << 5) | 0x08 | ((n >> 8) & 7)));
        a.push_back((uint8_t)n);
        a.push_back((uint8_t)(((n >> 11) << 3) | 0x04 | (sid ? 2 : 0) | (ext ? 1 : 0)));
        if (sid) a.push_back(0x5A);
        if (ext) {
            a.push_back(0xF0);  // user private extension
            a.push_back(2);     // 3 bytes
            a.push_back(1);
            a.push_back(2);
            a.push_back(3);
        }
    }
    a.insert(a.end(), ip.begin(), ip.end());
    return a;
}

static Bytes alp_concat(const std::vector<Bytes>& ips) {
    // A/330 5.1.2.3: length (11 LSB + 4 MSB), count = n - 2, SIF 0,
    // count + 1 component lengths, 4 stuffing bits when that is odd
    size_t tot = 0;
    for (auto& p : ips) tot += p.size();
    const int count = (int)ips.size() - 2;
    Bytes a;
    a.push_back((uint8_t)(0x10 | 0x08 | ((tot >> 8) & 7)));
    a.push_back((uint8_t)tot);
    a.push_back((uint8_t)(((tot >> 11) << 4) | (count << 1)));
    std::vector<int> bits;
    for (size_t i = 0; i + 1 < ips.size(); i++)
        for (int b = 11; b >= 0; b--) bits.push_back((int)((ips[i].size() >> b) & 1));
    while (bits.size() % 8) bits.push_back(0);
    for (size_t i = 0; i < bits.size(); i += 8) {
        uint8_t v = 0;
        for (int k = 0; k < 8; k++) v = (uint8_t)((v << 1) | bits[i + k]);
        a.push_back(v);
    }
    for (auto& p : ips) a.insert(a.end(), p.begin(), p.end());
    return a;
}

static std::vector<Bytes> alp_segments(const Bytes& ip, size_t seg) {
    std::vector<Bytes> v;
    size_t off = 0;
    int sn = 0;
    while (off < ip.size()) {
        const size_t n = std::min(seg, ip.size() - off);
        const bool last = off + n == ip.size();
        Bytes a;
        a.push_back((uint8_t)(0x10 | ((n >> 8) & 7)));  // type 0, PC 1, S/C 0
        a.push_back((uint8_t)n);
        a.push_back((uint8_t)((sn << 3) | (last ? 4 : 0)));
        a.insert(a.end(), ip.begin() + (long)off, ip.begin() + (long)(off + n));
        v.push_back(a);
        off += n;
        sn++;
    }
    return v;
}

// slice an ALP stream into baseband packets (mode 1 headers, optional padding)
struct BbpMaker {
    size_t size;
    Bytes stream;
    std::deque<size_t> starts;
    size_t consumed = 0;
    void add(const Bytes& alp) {
        starts.push_back(stream.size());
        stream.insert(stream.end(), alp.begin(), alp.end());
    }
    bool next(Bytes& b, int pad = 0) {
        if (consumed >= stream.size()) return false;
        const size_t hdr = pad ? 4 + (size_t)pad : 2, pl = size - hdr;
        int pointer = 8191;
        while (!starts.empty() && starts.front() < consumed) starts.pop_front();
        if (!starts.empty() && starts.front() < consumed + pl) pointer = (int)(starts.front() - consumed);
        b.assign(size, 0);
        b[0] = (uint8_t)(0x80 | (pointer & 0x7f));
        b[1] = (uint8_t)(((pointer >> 7) << 2) | (pad ? 2 : 0));
        if (pad) {
            b[2] = (uint8_t)(0xE0 | (pad & 0x1f));
            b[3] = (uint8_t)(pad >> 5);
        }
        for (size_t i = 0; i < pl; i++) b[hdr + i] = consumed + i < stream.size() ? stream[consumed + i] : 0;
        consumed += pl;
        return true;
    }
};

// ---------------------------------------------------------------------------
static void test_alp_kinds() {
    std::vector<Bytes> sent, got;
    AlpParser ap;
    ap.on_ip = [&](const uint8_t* p, size_t n) { got.emplace_back(p, p + n); };
    BbpMaker mk{3756};
    uint32_t seed = 1;
    auto mkip = [&](size_t n) {
        Bytes ip = udp_ip(0xEFFF0101, 5000, payload(n, seed++));
        sent.push_back(ip);
        return ip;
    };
    mk.add(alp_single(mkip(100)));  // something to sync on
    for (int round = 0; round < 40; round++) {
        mk.add(alp_single(mkip(200 + round)));
        // concatenations of 2 (odd number of lengths: stuffing) and 3 packets
        {
            Bytes a = mkip(50), b = mkip(60);
            mk.add(alp_concat({a, b}));
        }
        {
            Bytes a = mkip(40), b = mkip(41), c = mkip(42);
            mk.add(alp_concat({a, b, c}));
        }
        {
            std::vector<Bytes> many;
            for (int k = 0; k < 9; k++) many.push_back(mkip(30 + k));
            mk.add(alp_concat(many));
        }
        mk.add(alp_single(mkip(1500), true, false));
        mk.add(alp_single(mkip(900), false, true));
        mk.add(alp_single(mkip(3000)));  // header mode 1 (length > 2047)
        for (auto& s : alp_segments(mkip(5000), 1400)) mk.add(s);
    }
    mk.add(alp_single(mkip(10)));
    Bytes b;
    int k = 0;
    while (mk.next(b, (k++ % 5 == 3) ? 40 : 0)) ap.push_bbp(b.data(), b.size(), true);
    // the last packet may still be waiting for the next baseband packet
    size_t match = 0;
    for (size_t i = 0; i < got.size() && i < sent.size(); i++)
        if (got[i] == sent[i]) match++;
    const LinkStats& st = ap.stats();
    CHECK(match + 1 >= sent.size() && got.size() + 1 >= sent.size(),
          "ALP kinds: %zu/%zu packets intact (%zu delivered), resync %llu, concat %llu, seg %llu", match, sent.size(),
          got.size(), (unsigned long long)st.resync, (unsigned long long)st.concat, (unsigned long long)st.segments);
    CHECK(st.resync == 0, "ALP kinds: %llu resyncs on a clean stream", (unsigned long long)st.resync);
    CHECK(st.concat == 120 && st.sid >= 40 && st.hdr_ext >= 40, "ALP kinds: counters concat %llu sid %llu ext %llu",
          (unsigned long long)st.concat, (unsigned long long)st.sid, (unsigned long long)st.hdr_ext);
}

static void test_alp_resync() {
    // corrupt one ALP header in the stream: the parser must recover at the
    // next baseband packet that has a packet start, not lose the PLP
    std::vector<Bytes> sent, got;
    AlpParser ap;
    ap.on_ip = [&](const uint8_t* p, size_t n) { got.emplace_back(p, p + n); };
    BbpMaker mk{3756};
    std::vector<size_t> where;
    for (int i = 0; i < 400; i++) {
        Bytes ip = udp_ip(0xEFFF0101, 5000, payload(300 + (i * 37) % 900, (uint32_t)i));
        sent.push_back(ip);
        where.push_back(mk.stream.size());
        mk.add(alp_single(ip));
    }
    // packet 50: claim a longer length (as a misread header would)
    mk.stream[where[50] + 1] ^= 0x40;
    Bytes b;
    while (mk.next(b)) ap.push_bbp(b.data(), b.size(), true);
    size_t late_ok = 0;
    for (auto& g : got)
        for (size_t i = 60; i < sent.size(); i++)
            if (g == sent[i]) {
                late_ok++;
                break;
            }
    CHECK(ap.stats().resync >= 1, "resync: not detected");
    CHECK(late_ok + 2 >= sent.size() - 60, "resync: only %zu of %zu later packets recovered", late_ok,
          sent.size() - 60);
}

static void test_lmt_and_ts() {
    AlpParser ap;
    int ts = 0, nul = 0;
    ap.on_ts = [&](const uint8_t* p) {
        ts++;
        if (p[1] == 0x1f && p[2] == 0xff) nul++;
    };
    BbpMaker mk{2000};
    // LMT: 2 PLPs; PLP 0 has 2 multicasts (one with SID), PLP 1 has 1
    Bytes t;
    auto put = [&](uint64_t v, int nbits, std::vector<int>& bits) {
        for (int b = nbits - 1; b >= 0; b--) bits.push_back((int)((v >> b) & 1));
    };
    std::vector<int> bits;
    put(1, 6, bits);
    put(3, 2, bits);
    put(0, 6, bits);
    put(3, 2, bits);
    put(2, 8, bits);
    put(0x0A000001, 32, bits);
    put(0xE000173C, 32, bits);
    put(1000, 16, bits);
    put(4937, 16, bits);
    put(0, 1, bits);
    put(0, 1, bits);
    put(63, 6, bits);
    put(0x0A000001, 32, bits);
    put(0xEFFF0501, 32, bits);
    put(1001, 16, bits);
    put(5001, 16, bits);
    put(1, 1, bits);
    put(0, 1, bits);
    put(63, 6, bits);
    put(7, 8, bits);
    put(1, 6, bits);
    put(3, 2, bits);
    put(1, 8, bits);
    put(0x0A000002, 32, bits);
    put(0xEFFF0601, 32, bits);
    put(2000, 16, bits);
    put(6001, 16, bits);
    put(0, 1, bits);
    put(0, 1, bits);
    put(63, 6, bits);
    for (size_t i = 0; i < bits.size(); i += 8) {
        uint8_t v = 0;
        for (int k = 0; k < 8; k++) v = (uint8_t)((v << 1) | bits[i + k]);
        t.push_back(v);
    }
    Bytes sig = {0x01, 0xFF, 0xFF, 0x00, 0x0F};  // LMT, ext, version 0, binary, no compression
    sig.insert(sig.end(), t.begin(), t.end());
    mk.add(alp_single(sig, false, false, 4));
    // TS: DNP 0 with HDM 0 means 128 deleted null packets
    Bytes a = {0xE3, 0x00};  // type 7, NUMTS 1, AHF 1; HDM 0, DNP 0
    Bytes pkt(187, 0x11);
    pkt[0] = 0x01;
    pkt[1] = 0x00;
    pkt[2] = 0x10;
    a.insert(a.end(), pkt.begin(), pkt.end());
    mk.add(a);
    mk.add(alp_single(udp_ip(1, 1, payload(100, 9))));
    Bytes b;
    while (mk.next(b)) ap.push_bbp(b.data(), b.size(), true);
    const auto& l = ap.lmt();
    CHECK(l.size() == 3 && l[0].plp == 0 && l[0].dst == 0xE000173C && l[0].dport == 4937 && l[1].sid == 7 &&
              l[2].plp == 1 && l[2].dport == 6001,
          "LMT parse (%zu entries)", l.size());
    CHECK(ts == 129 && nul == 128, "TS DNP: %d packets, %d null", ts, nul);
}

// ---------------------------------------------------------------------------
static Bytes gz(const std::string& s) {
    Bytes out(s.size() + 256);
    z_stream zs{};
    deflateInit2(&zs, 6, Z_DEFLATED, 16 + MAX_WBITS, 8, Z_DEFAULT_STRATEGY);
    zs.next_in = (Bytef*)s.data();
    zs.avail_in = (uInt)s.size();
    zs.next_out = out.data();
    zs.avail_out = (uInt)out.size();
    deflate(&zs, Z_FINISH);
    out.resize(zs.total_out);
    deflateEnd(&zs);
    return out;
}

static std::string slt_xml(int bsid, int sid, int major, int minor, const char* name, bool pretty) {
    char b[1024];
    if (pretty)
        snprintf(b, sizeof b,
                 "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\r\n<slt:SLT xmlns:slt=\"tag:atsc.org,2016:XMLSchemas/ATSC3/"
                 "Delivery/SLT/1.0/\"\r\n    bsid=\"%d\">\r\n  <slt:Service\r\n      serviceId=\"%d\"\r\n      "
                 "majorChannelNo=\"%d\"\r\n      minorChannelNo='%d'\r\n      serviceCategory=\"1\"\r\n      "
                 "shortServiceName=\"%s\"\r\n      protected=\"true\">\r\n    <slt:BroadcastSvcSignaling "
                 "slsProtocol=\"1\"\r\n        slsDestinationIpAddress=\"239.255.%d.%d\" slsDestinationUdpPort=\"8000\"/>\r\n"
                 "  </slt:Service>\r\n</slt:SLT>\r\n",
                 bsid, sid, major, minor, name, major, minor);
    else
        snprintf(b, sizeof b,
                 "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<SLT bsid=\"%d\" xmlns=\"tag:atsc.org,2016:XMLSchemas/ATSC3/"
                 "Delivery/SLT/1.0/\">\n    <Service globalServiceID=\"urn:x:%d\" majorChannelNo=\"%d\" "
                 "minorChannelNo=\"%d\" serviceCategory=\"1\" serviceId=\"%d\" shortServiceName=\"%s\" "
                 "sltSvcSeqNum=\"0\">\n        <BroadcastSvcSignaling slsDestinationIpAddress=\"239.255.%d.%d\" "
                 "slsDestinationUdpPort=\"8000\" slsMajorProtocolVersion=\"1\" slsMinorProtocolVersion=\"0\" "
                 "slsProtocol=\"1\" slsSourceIpAddress=\"10.0.0.1\"/>\n    </Service>\n</SLT>\n",
                 bsid, sid, major, minor, sid, name, major, minor);
    return b;
}

static Bytes lls_plain(int table, int group, int version, const Bytes& body) {
    Bytes b = {(uint8_t)table, (uint8_t)group, 0, (uint8_t)version};
    b.insert(b.end(), body.begin(), body.end());
    return b;
}

static Bytes lls_signed(int group, int version, const std::vector<std::pair<int, Bytes>>& tables) {
    Bytes b = {0xFE, (uint8_t)group, 0, (uint8_t)version, (uint8_t)tables.size()};
    for (auto& t : tables) {
        b.push_back((uint8_t)t.first);
        b.push_back((uint8_t)version);
        b.push_back((uint8_t)(t.second.size() >> 8));
        b.push_back((uint8_t)t.second.size());
        b.insert(b.end(), t.second.begin(), t.second.end());
    }
    Bytes sig = payload(300, 77);  // stands in for the CMS SignedData
    b.push_back((uint8_t)(sig.size() >> 8));
    b.push_back((uint8_t)sig.size());
    b.insert(b.end(), sig.begin(), sig.end());
    return b;
}

static void test_lls() {
    {
        // signed only (A/331: the SignedMultiTable is required, the plain table optional)
        IpHandler h("");
        std::map<int, Service> seen;
        h.on_slt = [&](const std::map<int, Service>& s) { seen = s; };
        Bytes st = gz("<SystemTime currentUtcOffset=\"37\" utcLocalOffset=\"-PT5H\"/>");
        Bytes p = udp_ip(0xE000173C, 4937,
                         lls_signed(1, 3, {{0x01, gz(slt_xml(9100, 5001, 58, 1, "WIAV", false))}, {0x03, st}}));
        h.handle(p.data(), p.size(), 0);
        CHECK(seen.size() == 1 && seen.count(5001) && seen[5001].major == 58 && seen[5001].name == "WIAV" &&
                  seen[5001].sls_ip == "239.255.58.1" && seen[5001].sls_port == 8000 && seen[5001].protocol == 1,
              "signed SLT: %zu services", seen.size());
        LlsInfo li = h.lls_info();
        bool signed_slt = false;
        for (auto& t : li.tables)
            if (t.id == 1 && t.in_signed) signed_slt = true;
        CHECK(signed_slt && li.signed_tables == 1 && li.bsid == 9100 && !li.systime_xml.empty(),
              "signed SLT: LLS info");
    }
    {
        // two LLS groups (channel sharing), pretty-printed XML with a prefix,
        // single quotes and entities; an IP-fragmented SLT
        IpHandler h("");
        std::map<int, Service> seen;
        h.on_slt = [&](const std::map<int, Service>& s) { seen = s; };
        Bytes a = udp_ip(0xE000173C, 4937, lls_plain(1, 1, 7, gz(slt_xml(540, 1, 32, 1, "WHUT", false))));
        h.handle(a.data(), a.size(), 0);
        std::string x = slt_xml(540, 5, 9, 1, "W&amp;USA", true);
        x += std::string(3000, ' ');  // force fragmentation
        Bytes big = udp_ip(0xE000173C, 4937, lls_plain(1, 2, 1, Bytes(x.begin(), x.end())), 0x1234);
        // fragments: payload split at 1480 bytes (multiple of 8)
        const size_t ihl = 20, data = big.size() - ihl, cut = 1480;
        std::vector<Bytes> fr;
        for (size_t off = 0; off < data; off += cut) {
            const size_t n = std::min(cut, data - off);
            Bytes f(big.begin(), big.begin() + 20);
            f.insert(f.end(), big.begin() + (long)(ihl + off), big.begin() + (long)(ihl + off + n));
            const size_t tot = f.size();
            f[2] = (uint8_t)(tot >> 8);
            f[3] = (uint8_t)tot;
            const bool more = off + n < data;
            const size_t fo = off / 8;
            f[6] = (uint8_t)((more ? 0x20 : 0) | (fo >> 8));
            f[7] = (uint8_t)fo;
            fr.push_back(f);
        }
        // out of order
        for (size_t i = fr.size(); i-- > 0;) h.handle(fr[i].data(), fr[i].size(), 0);
        CHECK(seen.size() == 2 && seen.count(1) && seen.count(5) && seen[5].name == "W&USA" && seen[5].minor == 1 &&
                  seen[5].is_protected && seen[1].group == 1 && seen[5].group == 2,
              "LLS groups / fragments / pretty XML: %zu services (fragments %llu, reassembled %llu)", seen.size(),
              (unsigned long long)h.fragments(), (unsigned long long)h.reassembled());
        // a new version of group 1 must not drop group 2
        Bytes c = udp_ip(0xE000173C, 4937, lls_plain(1, 1, 8, gz(slt_xml(540, 2, 7, 1, "WJLA", false))));
        h.handle(c.data(), c.size(), 0);
        CHECK(seen.size() == 2 && seen.count(2) && seen.count(5) && !seen.count(1), "LLS group update: %zu",
              seen.size());
    }
}

// ---------------------------------------------------------------------------
static Bytes lct(uint32_t tsi, uint32_t toi, int cp, uint32_t off, const uint8_t* d, size_t n, size_t tol,
                 bool close) {
    // V=1, C=0, PSI=0, S=1, O=1, H=0, A=0, B=close; HDR_LEN: 4 + 4 + 4 (TSI, TOI) + EXT_TOL (4)
    Bytes p = {0x10, (uint8_t)(0x80 | 0x20 | (close ? 1 : 0)), 4, (uint8_t)cp, 0, 0, 0, 0};
    for (int i = 3; i >= 0; i--) p.push_back((uint8_t)(tsi >> (8 * i)));
    for (int i = 3; i >= 0; i--) p.push_back((uint8_t)(toi >> (8 * i)));
    // EXT_TOL (24 bit, HET 194)
    p.push_back(194);
    p.push_back((uint8_t)(tol >> 16));
    p.push_back((uint8_t)(tol >> 8));
    p.push_back((uint8_t)tol);
    p[2] = (uint8_t)(p.size() / 4);
    for (int i = 3; i >= 0; i--) p.push_back((uint8_t)(off >> (8 * i)));
    p.insert(p.end(), d, d + n);
    return p;
}

static void send_object(RouteExtractor& r, uint32_t ip, int port, uint32_t tsi, uint32_t toi, int cp,
                        const std::string& obj) {
    const size_t chunk = 1200;
    for (size_t off = 0; off < obj.size(); off += chunk) {
        const size_t n = std::min(chunk, obj.size() - off);
        Bytes p = lct(tsi, toi, cp, (uint32_t)off, (const uint8_t*)obj.data() + off, n, obj.size(),
                      off + n == obj.size());
        r.udp(ip, port, p.data(), p.size());
    }
}

static void test_route() {
    RouteExtractor r("");
    std::map<std::string, std::string> files;
    r.on_object = [&](int svc, const std::string& name, const uint8_t* p, size_t n) {
        (void)svc;
        files[name] = std::string((const char*)p, n);
    };
    Service s;
    s.id = 1;
    s.major = 32;
    s.minor = 1;
    s.name = "WHUT";
    s.protocol = 1;
    s.sls_ip = "239.255.32.1";
    s.sls_port = 8321;
    r.set_services({{1, s}});
    const uint32_t sip = 0xEFFF2001;
    const std::string stsid =
        "<?xml version=\"1.0\"?>\n<S-TSID xmlns=\"tag:atsc.org,2016:XMLSchemas/ATSC3/Delivery/S-TSID/1.0/\" "
        "xmlns:afdt=\"tag:atsc.org,2016:XMLSchemas/ATSC3/Delivery/ATSC-FDT/1.0/\" "
        "xmlns:fdt=\"urn:ietf:params:xml:ns:fdt\">\n  <RS dIpAddr=\"239.255.32.1\" dport=\"8321\" "
        "sIpAddr=\"172.18.129.20\">\n    <LS tsi=\"100\">\n      <SrcFlow rt=\"true\">\n        <EFDT>\n"
        "          <FDT-Instance Expires=\"4294967295\" afdt:efdtVersion=\"1\" afdt:maxTransportSize=\"1000000\" "
        "afdt:fileTemplate=\"video-$TOI$.mp4v\">\n            <fdt:File Content-Location=\"video-init.mp4v\" "
        "TOI=\"4294967295\"/>\n          </FDT-Instance>\n        </EFDT>\n        <Payload codePoint=\"128\" "
        "formatId=\"1\" frag=\"0\" order=\"true\"/>\n      </SrcFlow>\n    </LS>\n    <LS tsi=\"200\">\n"
        "      <SrcFlow rt=\"true\">\n        <Payload codePoint=\"9\" formatId=\"2\"/>\n      </SrcFlow>\n"
        "    </LS>\n  </RS>\n</S-TSID>\n";
    const std::string mpd = "<?xml version=\"1.0\"?><MPD xmlns=\"urn:mpeg:dash:schema:mpd:2011\"></MPD>";
    std::string inner = "--inner_b\r\nContent-Type: application/mbms-envelope+xml\r\nContent-Location: envelope.xml\r\n\r\n"
                        "<metadataEnvelope/>\r\n--inner_b\r\nContent-Type: application/route-s-tsid+xml\r\n"
                        "Content-Location: stsid.xml\r\n\r\n" +
                        stsid +
                        "\r\n--inner_b\r\nContent-Type: application/dash+xml\r\nContent-Location: mpd.xml\r\n\r\n" + mpd +
                        "\r\n--inner_b--\r\n";
    std::string obj = "Content-Type: multipart/signed; protocol=\"application/pkcs7-signature\"; micalg=sha-256; "
                      "boundary=\"outer\"\r\n\r\n--outer\r\nContent-Type: multipart/related; "
                      "type=\"application/mbms-envelope+xml\";\r\n boundary=\"inner_b\"\r\n\r\n" +
                      inner + "\r\n--outer\r\nContent-Type: application/pkcs7-signature\r\n\r\nMIIBASE64==\r\n--outer--\r\n";
    send_object(r, sip, 8321, 0, 0x10001, 3, obj);
    CHECK(files.count("sls/stsid.xml") && files.count("mpd.xml.mpd") && r.stats().signed_sls == 1,
          "signed SLS envelope: %zu files (signed %llu)", files.size(), (unsigned long long)r.stats().signed_sls);
    // media: init by EFDT File entry, segments by afdt:fileTemplate
    send_object(r, sip, 8321, 100, 4294967295u, 128, std::string(500, 'I'));
    send_object(r, sip, 8321, 100, 77, 128, std::string(3000, 'S'));
    CHECK(files.count("video-init.mp4v") && files.count("video-77.mp4v") && files["video-77.mp4v"].size() == 3000,
          "fileTemplate naming (%zu files)", files.size());
    // entity mode: the HTTP headers name the object
    send_object(r, sip, 8321, 200, 5, 9,
                "Content-Location: audio-5.m4s\r\nContent-Type: audio/mp4\r\nContent-Length: 4\r\n\r\nAUDI");
    CHECK(files.count("audio-5.m4s") && files["audio-5.m4s"] == "AUDI", "entity mode object");
}

// random and mutated input must not crash anything (run under ASan/UBSan)
static void test_robustness() {
    std::mt19937 rng(42);
    auto rnd = [&](size_t n) {
        Bytes b(n);
        for (auto& x : b) x = (uint8_t)rng();
        return b;
    };
    {
        AlpParser ap;
        size_t got = 0;
        ap.on_ip = [&](const uint8_t*, size_t) { got++; };
        ap.on_ts = [&](const uint8_t*) {};
        for (int i = 0; i < 20000; i++) {
            Bytes b = rnd(1 + rng() % 9000);
            ap.push_bbp(b.data(), b.size(), (rng() % 8) != 0);
        }
        // a valid stream with random corruption of single bytes
        BbpMaker mk{1200};
        for (int i = 0; i < 3000; i++) {
            Bytes ip = udp_ip(0xEFFF0101, 5000, payload(20 + rng() % 3000, (uint32_t)i));
            if (i % 5 == 0) mk.add(alp_concat({ip, udp_ip(1, 2, payload(30, 1))}));
            else if (i % 7 == 0)
                for (auto& sg : alp_segments(ip, 500)) mk.add(sg);
            else mk.add(alp_single(ip, i % 3 == 0, i % 4 == 0));
        }
        Bytes b;
        while (mk.next(b, (int)(rng() % 3) * 20)) {
            if (rng() % 10 == 0) b[rng() % b.size()] ^= (uint8_t)(1 << (rng() % 8));
            ap.push_bbp(b.data(), b.size(), true);
        }
        CHECK(got > 1000, "robustness: only %zu packets from a mostly clean stream", got);
    }
    {
        IpHandler h("");
        for (int i = 0; i < 20000; i++) {
            Bytes pl = rnd(rng() % 2000);
            if (!pl.empty() && rng() % 2) pl[0] = (uint8_t)(rng() % 2 ? 0xFE : 0x01);
            Bytes ip = udp_ip(0xE000173C, 4937, pl, (uint16_t)rng());
            if (rng() % 4 == 0) {  // random fragment fields
                ip[6] = (uint8_t)(rng() & 0x3f);
                ip[7] = (uint8_t)rng();
            }
            if (rng() % 8 == 0) ip.resize(rng() % ip.size());
            h.handle(ip.data(), ip.size(), 0);
        }
        CHECK(h.lls_info().tables.size() <= 64, "robustness: LLS statistics grew to %zu entries",
              h.lls_info().tables.size());
        // mutated signed tables
        Bytes good = lls_signed(1, 3, {{0x01, gz(slt_xml(1, 1, 2, 3, "X", true))}});
        for (int i = 0; i < 5000; i++) {
            Bytes m = good;
            for (int k = 0; k < 3; k++) m[rng() % m.size()] = (uint8_t)rng();
            Bytes ip = udp_ip(0xE000173C, 4937, m);
            h.handle(ip.data(), ip.size(), 0);
        }
    }
    {
        RouteExtractor r("");
        Service s;
        s.id = 1;
        s.protocol = 1;
        s.sls_ip = "239.255.1.1";
        s.sls_port = 5000;
        r.set_services({{1, s}});
        for (int i = 0; i < 20000; i++) {
            Bytes p = rnd(rng() % 1500);
            if (p.size() > 4) {
                p[0] = 0x10;
                p[2] = (uint8_t)(rng() % 8);
            }
            r.udp(0xEFFF0101, 5000, p.data(), p.size());
        }
        const std::string env = "Content-Type: multipart/signed; boundary=\"o\"\r\n\r\n--o\r\nContent-Type: "
                                "multipart/related; boundary=\"i\"\r\n\r\n--i\r\nContent-Type: application/"
                                "route-s-tsid+xml\r\n\r\n<S-TSID><RS><LS tsi=\"5\"><SrcFlow><EFDT><FDT-Instance "
                                "afdt:fileTemplate=\"a$TOI%09d$.m4s\"/></EFDT><Payload codePoint=\"128\" formatId=\"2\"/>"
                                "</SrcFlow></LS></RS></S-TSID>\r\n--i--\r\n--o--\r\n";
        for (int i = 0; i < 3000; i++) {
            std::string m = env;
            for (int k = 0; k < 4; k++) m[rng() % m.size()] = (char)rng();
            if (rng() % 3 == 0) m.resize(rng() % m.size());
            send_object(r, 0xEFFF0101, 5000, 0, (uint32_t)(0x20000 + i), 3, m);
        }
    }
}

int main() {
    const int v = g_verbose;
    g_verbose = 0;  // random input: no log lines
    test_robustness();
    g_verbose = v;
    test_alp_kinds();
    test_alp_resync();
    test_lmt_and_ts();
    test_lls();
    test_route();
    if (fails) {
        fprintf(stderr, "%d check(s) failed\n", fails);
        return 1;
    }
    printf("link layer / signalling tests passed\n");
    return 0;
}
