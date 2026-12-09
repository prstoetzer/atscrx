// SPDX-License-Identifier: GPL-3.0-or-later
//
// atsc3gen - ATSC 3.0 test-signal generator (single subframe; one PLP, or two
// PLPs side by side, or an LDM core/enhanced pair).
//
// Mirrors the gr-atsc3 transmitter (Ron Economos): ALP encapsulation, baseband
// packets, scrambling, BCH/CRC, LDPC, bit interleaving, NUC mapping, time
// interleaving (none/CTI/HTI), L1-Basic/L1-Detail generation and FEC,
// frequency interleaving, pilots, IFFT + guard interval, bootstrap.
// Output: complex float32 samples at 6.912 MS/s.
#include "atsc3_alp.h"
#include "atsc3_bootstrap.h"
#include "atsc3_fec.h"
#include "atsc3_frame.h"
#include "atsc3_l1.h"
#include "atsc3_phy.h"
#include "dsp.h"

#include <getopt.h>
#include <zlib.h>

#include <deque>
#include <memory>
#include <random>

using namespace atscrx;
using namespace atscrx::a3;

struct Cfg {
    int fft = 1, gi = 5, sp = 6, spb = 0, cred = 0, npre = 1, nsyms = 60, sbs_first = 0, l1bmode = 1, l1dmode = 1;
    int fi = 1, mod = 3, cod = 7, fec = 1, ti = 0, cti_depth = 0, hti_blocks = 1, hti_fec = 0, frames = 10;
    int minor = 0, sbs_nulls = 120, papr = 0;
    // optional second PLP (IP: LLS + test UDP stream), no time interleaving
    int p1_mod = -1, p1_cod = 0, p1_fec = 0, p1_cells = 0;
    // optional LDM enhanced layer (PLP 1, IP) on PLP 0's cells
    int ldm_code = -1, ldm_mod = 0, ldm_cod = 0, ldm_fec = 1;
    // optional second subframe with one PLP (id 2, IP, no time interleaving)
    int sf1_fft = -1, sf1_gi = 5, sf1_sp = 3, sf1_nsyms = 40, sf1_mod = 3, sf1_cod = 10, sf1_fec = 1;
    std::string ts, out = "atsc3.cf32";
    bool ip = false;
    // signalling / link layer as real broadcasts send it (IP mode)
    int lls = 0;            // 0 plain SLT, 1 SignedMultiTable only (A/331:2023), 2 both
    bool concat = false;    // ALP concatenation of small packets
    bool sls_signed = false;  // SLS envelope inside multipart/signed, afdt:fileTemplate
    int ip_frag = 0;        // fragment IP packets above this size (0 = off)
    bool bbp_pad = false;   // baseband packets with a padding extension now and then
};

// ---------------------------------------------------------------------------
// ALP / baseband packet source
class BbpSource {
public:
    BbpSource(const Cfg& c, int payload_bytes, bool ip)
        : pb_(payload_bytes), ip_(ip), lls_(c.lls), concat_(c.concat), sls_signed_(c.sls_signed), frag_(c.ip_frag),
          pad_(c.bbp_pad) {
        if (!ip_) {
            fp_ = fopen(c.ts.c_str(), "rb");
            if (!fp_) {
                fprintf(stderr, "cannot open %s\n", c.ts.c_str());
                exit(1);
            }
        }
    }
    // next baseband packet (header + payload) of pb_ bytes
    void next(std::vector<uint8_t>& bbp) {
        while ((int)fifo_.size() < pb_ * 2) add_alp();
        bbp.assign(pb_, 0);
        // every 7th packet (with --bbp-pad) carries a long padding extension
        // (EXT_TYPE 111) before its payload, as schedulers fill spare capacity
        const int padn = pad_ && (nbbp_++ % 7 == 3) ? 37 + (int)(nbbp_ % 300) : -1;
        // pointer: first packet start within the payload (after the header)
        const int hdr = padn >= 0 ? 4 + padn : 2, pl = pb_ - hdr;
        int pointer = 8191;
        while (!starts_.empty() && starts_.front() < consumed_) starts_.pop_front();
        if (!starts_.empty() && starts_.front() < consumed_ + pl) pointer = (int)(starts_.front() - consumed_);
        bbp[0] = (uint8_t)(0x80 | (pointer & 0x7f));
        bbp[1] = (uint8_t)(((pointer >> 7) << 2) | (padn >= 0 ? 2 : 0));  // OFI 0 or 2 (long extension)
        if (padn >= 0) {
            bbp[2] = (uint8_t)(0xE0 | (padn & 0x1f));
            bbp[3] = (uint8_t)(padn >> 5);
        }
        for (int i = 0; i < pl; i++) {
            bbp[hdr + i] = fifo_.front();
            fifo_.pop_front();
        }
        consumed_ += pl;
    }

private:
    void push_alp(const std::vector<uint8_t>& p) {
        starts_.push_back(produced_);
        fifo_.insert(fifo_.end(), p.begin(), p.end());
        produced_ += p.size();
    }
    void add_alp() {
        if (ip_) {
            const uint64_t k = count_++;
            if (k % 200 == 0) {
                std::vector<std::vector<uint8_t>> lls;
                if (lls_ != 1) lls.push_back(lls_packet(false));
                if (lls_ != 0) lls.push_back(lls_packet(true));
                for (auto& l : lls) {
                    if (concat_) push_alp(alp_concat({l, udp_packet(0xEFFF0A01, 5003, small_payload(k))}));
                    else push_alp(alp_ipv4(l));
                }
            }
            // a ROUTE session: SLS (USBD, S-TSID, MPD) on TSI 0 and a media flow
            if (k % 400 == 1) {
                lct_object(0xEFFF0A02, 5001, 0, 0x10001, 0, sls_envelope(sls_signed_));
                lct_object(0xEFFF0A03, 5002, 10, 0xFFFFFFFFu, 8, route_content(0xFFFFFFFFu));
            }
            if (route_q_.empty()) {
                uint32_t toi = next_toi_++;
                lct_object(0xEFFF0A03, 5002, 10, toi, 8, route_content(toi));
            }
            std::vector<uint8_t> rp = route_q_.front();
            route_q_.pop_front();
            if (frag_ > 0 && (int)rp.size() > frag_) {
                for (auto& f : fragments(rp, frag_)) push_alp(alp_ipv4(f));
            } else if (concat_ && (k % 3) == 1) {
                // two or three IP packets in one ALP packet
                std::vector<std::vector<uint8_t>> g = {rp, udp_packet(0xEFFF0A01, 5000, test_payload())};
                if (k % 2) g.push_back(udp_packet(0xEFFF0A01, 5003, small_payload(k)));
                push_alp(alp_concat(g));
                return;
            } else {
                push_alp(alp_ipv4(rp));
            }
            push_alp(alp_ipv4(udp_packet(0xEFFF0A01, 5000, test_payload())));
            return;
        }
        // TS with null packet deletion
        uint8_t pkt[188];
        int dnp = 0;
        while (true) {
            if (fread(pkt, 1, 188, fp_) != 188) {
                rewind(fp_);
                continue;
            }
            int pid = ((pkt[1] & 0x1f) << 8) | pkt[2];
            if (pid == 0x1fff && dnp < 127) {
                dnp++;
                continue;
            }
            break;
        }
        std::vector<uint8_t> a;
        if (dnp) {
            a.push_back(0xe3);
            a.push_back((uint8_t)dnp);
        } else {
            a.push_back(0xe2);
        }
        a.insert(a.end(), pkt + 1, pkt + 188);
        push_alp(a);
    }
    static std::vector<uint8_t> alp_ipv4(const std::vector<uint8_t>& ip) {
        std::vector<uint8_t> a;
        size_t n = ip.size();
        if (n < 2048) {
            a.push_back((uint8_t)(n >> 8));  // type 0, PC 0, HM 0
            a.push_back((uint8_t)n);
        } else {
            a.push_back((uint8_t)(0x08 | ((n >> 8) & 7)));  // HM 1
            a.push_back((uint8_t)n);
            a.push_back((uint8_t)((n >> 11) << 3));
        }
        a.insert(a.end(), ip.begin(), ip.end());
        return a;
    }
    // A/330 5.1.2.3: count = packets - 2, count + 1 component lengths of 12 bits
    static std::vector<uint8_t> alp_concat(const std::vector<std::vector<uint8_t>>& ips) {
        size_t tot = 0;
        for (auto& p : ips) tot += p.size();
        std::vector<uint8_t> a;
        a.push_back((uint8_t)(0x18 | ((tot >> 8) & 7)));  // type 0, PC 1, S/C 1
        a.push_back((uint8_t)tot);
        a.push_back((uint8_t)(((tot >> 11) << 4) | ((ips.size() - 2) << 1)));
        std::vector<int> bits;
        for (size_t i = 0; i + 1 < ips.size(); i++)
            for (int b = 11; b >= 0; b--) bits.push_back((int)((ips[i].size() >> b) & 1));
        while (bits.size() % 8) bits.push_back(0);
        for (size_t i = 0; i < bits.size(); i += 8) {
            uint8_t v = 0;
            for (int j = 0; j < 8; j++) v = (uint8_t)((v << 1) | bits[i + j]);
            a.push_back(v);
        }
        for (auto& p : ips) a.insert(a.end(), p.begin(), p.end());
        return a;
    }
    // RFC 791 fragments (payload pieces in multiples of 8 bytes)
    std::vector<std::vector<uint8_t>> fragments(const std::vector<uint8_t>& ip, int mtu) {
        std::vector<std::vector<uint8_t>> v;
        const size_t piece = (size_t)std::max(8, (mtu - 20) / 8 * 8), data = ip.size() - 20;
        const uint16_t id = ++ip_id_;
        for (size_t off = 0; off < data; off += piece) {
            const size_t n = std::min(piece, data - off);
            std::vector<uint8_t> f(ip.begin(), ip.begin() + 20);
            f.insert(f.end(), ip.begin() + 20 + (long)off, ip.begin() + 20 + (long)(off + n));
            f[2] = (uint8_t)(f.size() >> 8);
            f[3] = (uint8_t)f.size();
            f[4] = (uint8_t)(id >> 8);
            f[5] = (uint8_t)id;
            const size_t fo = off / 8;
            f[6] = (uint8_t)((off + n < data ? 0x20 : 0) | (fo >> 8));
            f[7] = (uint8_t)fo;
            f[10] = f[11] = 0;
            uint32_t sum = 0;
            for (int i = 0; i < 20; i += 2) sum += (f[i] << 8) | f[i + 1];
            while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
            f[10] = (uint8_t)(~sum >> 8);
            f[11] = (uint8_t)~sum;
            v.push_back(f);
        }
        return v;
    }
    static std::vector<uint8_t> small_payload(uint64_t k) {
        std::vector<uint8_t> p(40 + k % 50);
        for (size_t i = 0; i < p.size(); i++) p[i] = (uint8_t)(k + i);
        return p;
    }
    static std::vector<uint8_t> udp_packet(uint32_t dst, int port, const std::vector<uint8_t>& pl) {
        std::vector<uint8_t> p(28 + pl.size());
        size_t tot = p.size();
        uint8_t h[20] = {0x45, 0, (uint8_t)(tot >> 8), (uint8_t)tot, 0, 0, 0x40, 0, 1, 17, 0, 0,
                         192, 168, 0, 1, (uint8_t)(dst >> 24), (uint8_t)(dst >> 16), (uint8_t)(dst >> 8), (uint8_t)dst};
        uint32_t s = 0;
        for (int i = 0; i < 20; i += 2) s += (h[i] << 8) | h[i + 1];
        while (s >> 16) s = (s & 0xffff) + (s >> 16);
        h[10] = (uint8_t)(~s >> 8);
        h[11] = (uint8_t)~s;
        memcpy(p.data(), h, 20);
        size_t ul = 8 + pl.size();
        uint8_t u[8] = {0x13, 0x88, (uint8_t)(port >> 8), (uint8_t)port, (uint8_t)(ul >> 8), (uint8_t)ul, 0, 0};
        memcpy(p.data() + 20, u, 8);
        memcpy(p.data() + 28, pl.data(), pl.size());
        return p;
    }
    static std::vector<uint8_t> gzip(const std::string& x) {
        std::vector<uint8_t> gz(x.size() + 256);
        z_stream zs{};
        deflateInit2(&zs, 9, Z_DEFLATED, 16 + MAX_WBITS, 8, Z_DEFAULT_STRATEGY);
        zs.next_in = (Bytef*)x.data();
        zs.avail_in = (uInt)x.size();
        zs.next_out = gz.data();
        zs.avail_out = (uInt)gz.size();
        deflate(&zs, Z_FINISH);
        gz.resize(gz.size() - zs.avail_out);
        deflateEnd(&zs);
        return gz;
    }
    // LLS: the SLT, plain (table id 1) or with the SystemTime inside a
    // SignedMultiTable (0xFE) with a stand-in CMS signature
    std::vector<uint8_t> lls_packet(bool sign) {
        if (sign) {
            std::vector<uint8_t> slt = lls_slt_gz(),
                                 st = gzip("<SystemTime xmlns=\"tag:atsc.org,2016:XMLSchemas/ATSC3/Delivery/SYSTIME/1.0/\" "
                                           "currentUtcOffset=\"37\" utcLocalOffset=\"-PT5H\" dsStatus=\"false\"/>");
            std::vector<uint8_t> pl = {0xFE, 0, 0, 3, 2};
            for (auto* t : {&slt, &st}) {
                pl.push_back(t == &slt ? 0x01 : 0x03);
                pl.push_back(3);
                pl.push_back((uint8_t)(t->size() >> 8));
                pl.push_back((uint8_t)t->size());
                pl.insert(pl.end(), t->begin(), t->end());
            }
            const int sl = 1200;  // RSA-3072 CMS SignedData is about this size
            pl.push_back((uint8_t)(sl >> 8));
            pl.push_back((uint8_t)sl);
            for (int i = 0; i < sl; i++) pl.push_back((uint8_t)(i * 13 + 7));
            return udp_packet(0xE000173C, 4937, pl);
        }
        std::vector<uint8_t> gz = lls_slt_gz();
        std::vector<uint8_t> pl = {1, 0, 0, 3};  // SLT, group 0, count-1 0, version 3
        pl.insert(pl.end(), gz.begin(), gz.end());
        return udp_packet(0xE000173C, 4937, pl);
    }
    static std::vector<uint8_t> lls_slt_gz() {
        const char* xml =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<SLT bsid=\"8086\">\n"
            "  <Service globalServiceID=\"urn:atsc:serviceid:n8hm_1\" majorChannelNo=\"27\" minorChannelNo=\"1\" "
            "serviceCategory=\"1\" serviceId=\"1\" shortServiceName=\"N8HM-3\" sltSvcSeqNum=\"0\">\n"
            "    <BroadcastSvcSignaling slsProtocol=\"1\" slsMajorProtocolVersion=\"1\" "
            "slsDestinationIpAddress=\"239.255.10.2\" slsDestinationUdpPort=\"5001\" slsSourceIpAddress=\"192.168.0.1\"/>\n"
            "  </Service>\n</SLT>\n";
        return gzip(xml);
    }
public:
    // deterministic ROUTE object contents (the test checks the extracted files)
    static std::vector<uint8_t> route_content(uint32_t toi) {
        size_t n = toi == 0xFFFFFFFFu ? 1500 : 5000 + (toi * 7919u) % 35000;
        std::vector<uint8_t> v(n);
        for (size_t i = 0; i < n; i++) v[i] = (uint8_t)(toi * 31u + i * 7u + (i >> 8));
        return v;
    }

private:
    // ALC/LCT packets (A/331 ROUTE profile): S=1 O=1, EXT_TOL (24 bit), 32-bit start offset
    void lct_object(uint32_t dst, int port, uint32_t tsi, uint32_t toi, int cp, const std::vector<uint8_t>& d) {
        const size_t chunk = 1400;
        for (size_t off = 0; off < d.size(); off += chunk) {
            size_t n = std::min(chunk, d.size() - off);
            bool last = off + n >= d.size();
            std::vector<uint8_t> p = {0x12, (uint8_t)(0xA0 | (last ? 1 : 0)), 5, (uint8_t)cp, 0, 0, 0, 0,
                                      (uint8_t)(tsi >> 24), (uint8_t)(tsi >> 16), (uint8_t)(tsi >> 8), (uint8_t)tsi,
                                      (uint8_t)(toi >> 24), (uint8_t)(toi >> 16), (uint8_t)(toi >> 8), (uint8_t)toi,
                                      194, (uint8_t)(d.size() >> 16), (uint8_t)(d.size() >> 8), (uint8_t)d.size(),
                                      (uint8_t)(off >> 24), (uint8_t)(off >> 16), (uint8_t)(off >> 8), (uint8_t)off};
            p.insert(p.end(), d.begin() + off, d.begin() + off + n);
            route_q_.push_back(udp_packet(dst, port, p));
        }
    }
    static std::vector<uint8_t> sls_envelope(bool sign) {
        const char* b = "--boundary_N8HM";
        std::string s;
        auto part = [&](const char* type, const char* loc, const std::string& body) {
            s += std::string("--") + b + "\r\nContent-Type: " + type + "\r\nContent-Location: " + loc + "\r\n\r\n" + body +
                 "\r\n";
        };
        part("application/mbms-envelope+xml", "envelope.xml",
             "<?xml version=\"1.0\"?><metadataEnvelope><item metadataURI=\"usbd.xml\"/><item metadataURI=\"stsid.xml\"/>"
             "<item metadataURI=\"manifest.mpd\"/></metadataEnvelope>");
        part("application/route-usd+xml", "usbd.xml",
             "<?xml version=\"1.0\"?><BundleDescriptionROUTE><UserServiceDescription serviceId=\"1\">"
             "<DeliveryMethod><BroadcastAppService><BasePattern>video-</BasePattern></BroadcastAppService>"
             "</DeliveryMethod></UserServiceDescription></BundleDescriptionROUTE>");
        part("application/route-s-tsid+xml", "stsid.xml",
             "<?xml version=\"1.0\"?>\n<S-TSID xmlns=\"tag:atsc.org,2016:XMLSchemas/ATSC3/Delivery/S-TSID/1.0/\">\n"
             "  <RS dIpAddr=\"239.255.10.3\" dport=\"5002\" sIpAddr=\"192.168.0.1\">\n"
             "    <LS tsi=\"10\">\n      <SrcFlow rt=\"true\">\n        <EFDT>\n"
             + std::string(sign ? "          <FDT-Instance xmlns=\"urn:ietf:params:xml:ns:fdt\" "
                                  "xmlns:afdt=\"tag:atsc.org,2016:XMLSchemas/ATSC3/Delivery/ATSC-FDT/1.0/\" "
                                  "Expires=\"4000000000\" afdt:efdtVersion=\"1\" afdt:maxTransportSize=\"100000\" "
                                  "afdt:fileTemplate=\"video-$TOI$.m4s\">\n"
                                : "          <FDT-Instance xmlns=\"urn:ietf:params:xml:ns:fdt\" Expires=\"4000000000\" "
                                  "FileTemplate=\"video-$TOI$.m4s\">\n") +
             "            <fdt:File Content-Location=\"video-init.mp4\" TOI=\"4294967295\"/>\n"
             "          </FDT-Instance>\n        </EFDT>\n"
             "        <Payload codePoint=\"8\" formatId=\"1\" frag=\"0\" order=\"true\"/>\n"
             "      </SrcFlow>\n    </LS>\n  </RS>\n</S-TSID>\n");
        part("application/dash+xml", "manifest.mpd",
             "<?xml version=\"1.0\"?><MPD xmlns=\"urn:mpeg:dash:schema:mpd:2011\" type=\"dynamic\"><Period>"
             "<AdaptationSet><SegmentTemplate initialization=\"video-init.mp4\" media=\"video-$Number$.m4s\"/>"
             "<Representation id=\"Video1\" bandwidth=\"1000000\"/></AdaptationSet></Period></MPD>");
        s += std::string("--") + b + "--\r\n";
        std::string h = std::string("Content-Type: multipart/related; type=\"application/mbms-envelope+xml\";\r\n"
                                    " boundary=\"") + b + "\"\r\n";
        if (!sign) s = h + "\r\n" + s;
        else {
            // A/360 signed SLS: multipart/signed around the envelope
            const char* o = "sig_N8HM";
            s = std::string("Content-Type: multipart/signed; protocol=\"application/pkcs7-signature\"; micalg=sha-256; "
                            "boundary=\"") + o + "\"\r\n\r\n--" + o + "\r\n" + h + "\r\n" + s + "\r\n--" + o +
                "\r\nContent-Type: application/pkcs7-signature\r\nContent-Transfer-Encoding: base64\r\n\r\n"
                "MIIGSAYJKoZIhvcNAQcCoIIGOTCCBjUCAQExDTALBglghkgBZQMEAgEwCwYJKoZIhvcNAQcB\r\n--" + o + "--\r\n";
        }
        return std::vector<uint8_t>(s.begin(), s.end());
    }
    std::vector<uint8_t> test_payload() {
        std::vector<uint8_t> p(1316);
        uint32_t s = seq_++;
        p[0] = (uint8_t)(s >> 24);
        p[1] = (uint8_t)(s >> 16);
        p[2] = (uint8_t)(s >> 8);
        p[3] = (uint8_t)s;
        for (size_t i = 4; i < p.size(); i++) p[i] = (uint8_t)(s * 7 + i);
        return p;
    }
    int pb_;
    bool ip_;
    FILE* fp_ = nullptr;
    std::deque<uint8_t> fifo_;
    std::deque<uint64_t> starts_;
    uint64_t produced_ = 0, consumed_ = 0;
    uint32_t seq_ = 0;
    uint64_t count_ = 0;
    std::deque<std::vector<uint8_t>> route_q_;
    uint32_t next_toi_ = 1;
    int lls_ = 0;
    bool concat_ = false, sls_signed_ = false;
    int frag_ = 0;
    bool pad_ = false;
    uint64_t nbbp_ = 0;
    uint16_t ip_id_ = 0;
};

// ---------------------------------------------------------------------------
static int find_ps(int fft, int gi, int l1bmode) {
    for (int ps = 0; ps < 160; ps++) {
        PreambleStructure p = preamble_structure(ps);
        if (p.fft_code == fft && p.gi_code == gi && p.l1b_mode == l1bmode) return ps;
    }
    return -1;
}

int main(int argc, char** argv) {
    Cfg c;
    static const option lo[] = {
        {"fft", 1, 0, 'f'}, {"gi", 1, 0, 'g'}, {"sp", 1, 0, 's'}, {"boost", 1, 0, 'b'}, {"cred", 1, 0, 'r'},
        {"npre", 1, 0, 'p'}, {"nsyms", 1, 0, 'n'}, {"sbs-first", 1, 0, 'S'}, {"l1b", 1, 0, 'B'},
        {"l1d", 1, 0, 'D'}, {"fi", 1, 0, 'F'}, {"mod", 1, 0, 'm'}, {"cod", 1, 0, 'c'}, {"fec", 1, 0, 'e'},
        {"ti", 1, 0, 't'}, {"cti-depth", 1, 0, 'd'}, {"hti-blocks", 1, 0, 'H'}, {"hti-fec", 1, 0, 'E'},
        {"frames", 1, 0, 'N'}, {"ts", 1, 0, 'T'}, {"ip", 0, 0, 'I'}, {"out", 1, 0, 'o'},
        {"minor", 1, 0, 'v'}, {"sbs-nulls", 1, 0, 'u'}, {"papr", 1, 0, 'P'}, {"plp1", 1, 0, '1'},
        {"ldm", 1, 0, 'L'}, {"sf1", 1, 0, 'K'}, {"lls", 1, 0, 'Y'}, {"alp-concat", 0, 0, 'C'}, {"sls-signed", 0, 0, 'G'},
        {"ip-frag", 1, 0, 'Q'}, {"bbp-pad", 0, 0, 'A'}, {0, 0, 0, 0}};
    int o;
    while ((o = getopt_long(argc, argv, "", lo, nullptr)) != -1) {
        switch (o) {
            case 'f': c.fft = atoi(optarg); break;
            case 'g': c.gi = atoi(optarg); break;
            case 's': c.sp = atoi(optarg); break;
            case 'b': c.spb = atoi(optarg); break;
            case 'r': c.cred = atoi(optarg); break;
            case 'p': c.npre = atoi(optarg); break;
            case 'n': c.nsyms = atoi(optarg); break;
            case 'S': c.sbs_first = atoi(optarg); break;
            case 'B': c.l1bmode = atoi(optarg); break;
            case 'D': c.l1dmode = atoi(optarg); break;
            case 'F': c.fi = atoi(optarg); break;
            case 'm': c.mod = atoi(optarg); break;
            case 'c': c.cod = atoi(optarg); break;
            case 'e': c.fec = atoi(optarg); break;
            case 't': c.ti = atoi(optarg); break;
            case 'd': c.cti_depth = atoi(optarg); break;
            case 'H': c.hti_blocks = atoi(optarg); break;
            case 'E': c.hti_fec = atoi(optarg); break;
            case 'N': c.frames = atoi(optarg); break;
            case 'T': c.ts = optarg; break;
            case 'I': c.ip = true; break;
            case 'o': c.out = optarg; break;
            case 'v': c.minor = atoi(optarg); break;
            case 'u': c.sbs_nulls = atoi(optarg); break;
            case 'P': c.papr = atoi(optarg); break;
            case '1':
                if (sscanf(optarg, "%d,%d,%d,%d", &c.p1_mod, &c.p1_cod, &c.p1_fec, &c.p1_cells) != 4) {
                    fprintf(stderr, "--plp1 MOD,COD,FEC,CELLS\n");
                    return 1;
                }
                break;
            case 'K':
                if (sscanf(optarg, "%d,%d,%d,%d,%d,%d,%d", &c.sf1_fft, &c.sf1_gi, &c.sf1_sp, &c.sf1_nsyms, &c.sf1_mod,
                           &c.sf1_cod, &c.sf1_fec) != 7) {
                    fprintf(stderr, "--sf1 FFT,GI,SP,NSYMS,MOD,COD,FEC\n");
                    return 1;
                }
                break;
            case 'Y': c.lls = atoi(optarg); break;
            case 'C': c.concat = true; break;
            case 'G': c.sls_signed = true; break;
            case 'Q': c.ip_frag = atoi(optarg); break;
            case 'A': c.bbp_pad = true; break;
            case 'L':
                if (sscanf(optarg, "%d,%d,%d,%d", &c.ldm_code, &c.ldm_mod, &c.ldm_cod, &c.ldm_fec) != 4) {
                    fprintf(stderr, "--ldm LEVEL,MOD,COD,FEC\n");
                    return 1;
                }
                break;
            default:
                fprintf(stderr,
                        "usage: atsc3gen [--fft 0|1|2] [--gi 1-12] [--sp 0-15] [--boost 0-4] [--cred 0-4]\n"
                        "  [--npre N] [--nsyms N] [--sbs-first 0|1] [--l1b 1-5] [--l1d 1-7] [--fi 0|1]\n"
                        "  [--mod 0-5] [--cod 0-11] [--fec 0-5] [--ti 0|1|2] [--cti-depth 0-5]\n"
                        "  [--hti-blocks N] [--hti-fec N] [--frames N] (--ts file.ts | --ip) [--out f.cf32]\n"
                        "  [--plp1 MOD,COD,FEC,CELLS]   second PLP carrying LLS + UDP\n"
                        "  [--ldm LEVEL,MOD,COD,FEC]    LDM enhanced layer (PLP 1, IP) over PLP 0\n"
                        "  [--sf1 FFT,GI,SP,NSYMS,MOD,COD,FEC]  second subframe, PLP 2 (IP)\n"
                        "  IP signalling: [--lls 0|1|2] (plain / signed only / both) [--alp-concat]\n"
                        "    [--sls-signed] [--ip-frag BYTES] [--bbp-pad]\n");
                return 1;
        }
    }
    if (c.ts.empty() && !c.ip) {
        fprintf(stderr, "need --ts FILE or --ip\n");
        return 1;
    }
    const bool two = c.p1_mod >= 0;
    const bool ldm = c.ldm_code >= 0;
    if (two && c.ti == 1) {
        fprintf(stderr, "CTI is only allowed with a single PLP\n");
        return 1;
    }
    if (ldm && (two || c.ti == 2)) {
        fprintf(stderr, "--ldm: not with --plp1 or HTI\n");
        return 1;
    }
    const double fs = 6.912e6;
    int psv = find_ps(c.fft, c.gi, c.l1bmode);
    if (psv < 0) {
        fprintf(stderr, "no preamble structure for fft %d gi %d l1b %d\n", c.fft, c.gi, c.l1bmode);
        return 1;
    }
    PreambleStructure ps = preamble_structure(psv);
    PlpFec fec;
    fec.fec_type = c.fec;
    fec.mod = c.mod;
    fec.cod = c.cod;
    const int fc = fec.cells();

    // --- L1 skeleton
    L1Basic b;
    b.flm = 1;
    b.papr = c.papr;
    const bool sf2 = c.sf1_fft >= 0;
    b.num_subframes = sf2 ? 1 : 0;
    b.preamble_num_symbols = c.npre - 1;
    b.preamble_cred = c.cred;
    b.l1d_fec_type = c.l1dmode - 1;
    b.sf_fft = c.fft;
    b.sf_cred = c.cred;
    b.sf_gi = c.gi;
    b.sf_nsyms = c.nsyms - 1;
    b.sf_sp = c.sp;
    b.sf_spb = c.spb;
    b.sf_sbs_first = c.sbs_first;
    b.sf_sbs_last = 1;
    L1Detail d;
    d.version = 1;
    d.bsid = 0x8086;
    d.subframes.resize(1);
    SubframeInfo& sf = d.subframes[0];
    // subframe 0 parameters travel in L1-Basic; mirror them for the layout code
    sf.fft = b.sf_fft;
    sf.cred = b.sf_cred;
    sf.gi = b.sf_gi;
    sf.nsyms = b.sf_nsyms;
    sf.sp = b.sf_sp;
    sf.spb = b.sf_spb;
    sf.sbs_first = b.sf_sbs_first;
    sf.sbs_last = b.sf_sbs_last;
    sf.freq_interleaver = c.fi;
    sf.sbs_null_cells = c.sbs_nulls;
    sf.plps.resize(two || ldm ? 2 : 1);
    PlpFec fec1, fecE;
    if (ldm) {
        PlpInfo& q = sf.plps[1];
        q.id = 1;
        q.lls = 1;
        q.layer = 1;
        q.fec_type = fecE.fec_type = c.ldm_fec;
        q.mod = fecE.mod = c.ldm_mod;
        q.cod = fecE.cod = c.ldm_cod;
        q.ti_mode = c.ti;
        q.ldm_level = c.ldm_code;
    }
    if (two) {
        PlpInfo& q = sf.plps[1];
        q.id = 1;
        q.lls = 1;
        q.fec_type = fec1.fec_type = c.p1_fec;
        q.mod = fec1.mod = c.p1_mod;
        q.cod = fec1.cod = c.p1_cod;
        q.ti_mode = 0;
    }
    PlpInfo& pl = sf.plps[0];
    pl.id = 0;
    pl.lls = (c.ip && !two) ? 1 : 0;
    pl.fec_type = c.fec;
    pl.mod = c.mod;
    pl.cod = c.cod;
    pl.ti_mode = c.ti;
    if (c.ti == 1) {
        pl.cti_depth = c.cti_depth;
        if (c.mod == 0) pl.ti_ext = 0;
    } else if (c.ti == 2) {
        pl.hti_num_ti_blocks = c.hti_blocks - 1;
        pl.hti_cell_interleaver = 1;
        pl.hti_num_fec_blocks.assign(1, 0);
    }
    PlpFec fec2;
    if (sf2) {
        d.subframes.resize(2);
        SubframeInfo& s1 = d.subframes[1];
        s1.fft = c.sf1_fft;
        s1.gi = c.sf1_gi;
        s1.sp = c.sf1_sp;
        s1.spb = 1;
        s1.nsyms = c.sf1_nsyms - 1;
        s1.sbs_first = 1;
        s1.sbs_last = 1;
        s1.freq_interleaver = c.fi;
        s1.sbs_null_cells = c.sbs_nulls;
        s1.plps.resize(1);
        PlpInfo& q = s1.plps[0];
        q.id = 2;
        q.lls = 1;
        q.fec_type = fec2.fec_type = c.sf1_fec;
        q.mod = fec2.mod = c.sf1_mod;
        q.cod = fec2.cod = c.sf1_cod;
        q.ti_mode = 0;
        // the TS PLP of subframe 0 does not carry the LLS then
        d.subframes[0].plps[0].lls = 0;
    }
    // L1-Detail size (fixed per configuration) and cell counts
    int l1d_bytes = l1d_min_bytes(d, b) + 2;
    b.l1d_size_bytes = l1d_bytes;
    b.l1d_total_cells = l1_fec_params(true, c.l1dmode, l1d_bytes * 8).cells;
    FrameLayout fl;
    // enough preamble symbols for L1-Basic + L1-Detail
    while (true) {
        if (!make_frame_layout(ps, &b, &d, fl)) {
            fprintf(stderr, "invalid frame layout\n");
            return 1;
        }
        if (fl.l1b_cells + fl.l1d_cells <= fl.pre_cells) break;
        if (++b.preamble_num_symbols > 3) {
            fprintf(stderr, "L1 signalling does not fit in 4 preamble symbols\n");
            return 1;
        }
    }
    c.npre = b.preamble_num_symbols + 1;
    const int total = fl.sf_cells[0];
    const int total1 = sf2 ? fl.sf_cells[1] : 0;
    if (sf2) {
        d.subframes[1].plps[0].start = 0;
        d.subframes[1].plps[0].size = total1;
        fprintf(stderr, "  subframe 1: FFT %d, %d symbols, PLP 2 %d cells (%.2f FEC blocks of %d)\n",
                fft_size(c.sf1_fft), c.sf1_nsyms, total1, (double)total1 / fec2.cells(), fec2.cells());
    }
    if (two && (c.p1_cells <= 0 || c.p1_cells >= total)) {
        fprintf(stderr, "--plp1 cells must be in 1..%d\n", total - 1);
        return 1;
    }
    const int p1_size = two ? c.p1_cells : 0;
    int plp_size = total - p1_size;
    int hti_fec = 0;
    if (c.ti == 2) {
        hti_fec = c.hti_fec > 0 ? c.hti_fec : (total - p1_size) / fc;
        plp_size = hti_fec * fc;
        pl.hti_num_fec_blocks_max = hti_fec - 1;
        pl.hti_num_fec_blocks[0] = hti_fec - 1;
    }
    pl.start = 0;
    pl.size = plp_size;
    const double ldm_db = c.ldm_code <= 10 ? c.ldm_code * 0.5 : 5.0 + (c.ldm_code - 10);
    const float ldm_a = (float)std::pow(10.0, -ldm_db / 20.0), ldm_b = 1.0f / std::sqrt(1.0f + ldm_a * ldm_a);
    if (ldm) {
        sf.plps[1].start = 0;
        sf.plps[1].size = plp_size;
        fprintf(stderr, "  LDM: PLP 1 %.1f dB below PLP 0, %.2f FEC blocks of %d per frame\n", ldm_db,
                (double)plp_size / fecE.cells(), fecE.cells());
    }
    if (two) {
        sf.plps[1].start = plp_size;
        sf.plps[1].size = p1_size;
        fprintf(stderr, "  PLP 1: %d cells (%.2f FEC blocks of %d), %.2f Mb/s\n", p1_size,
                (double)p1_size / fec1.cells(), fec1.cells(),
                p1_size / (double)fec1.cells() * fec1.kpayload() / ((13824 + fl.samples) / fs) / 1e6);
    }
    fprintf(stderr, "atsc3gen: ps %d (FFT %d GI %d Dx %d L1B mode %d), %d symbols, %d data cells/frame, PLP %d cells "
                    "(%.2f FEC blocks of %d)\n",
            psv, fft_size(c.fft), gi_samples(c.gi), ps.dx, c.l1bmode, (int)fl.syms.size(), total, plp_size,
            (double)plp_size / fc, fc);
    fprintf(stderr, "  frame %.1f ms, PLP payload %.2f Mb/s\n", (13824 + fl.samples) / fs * 1e3,
            plp_size / (double)fc * fec.kpayload() / ((13824 + fl.samples) / fs) / 1e6);

    BbpSource src(c, fec.kpayload() / 8, c.ip);
    std::unique_ptr<BbpSource> src1;
    if (two) src1 = std::make_unique<BbpSource>(c, fec1.kpayload() / 8, true);
    if (ldm) src1 = std::make_unique<BbpSource>(c, fecE.kpayload() / 8, true);
    std::unique_ptr<BbpSource> src2;
    if (sf2) src2 = std::make_unique<BbpSource>(c, fec2.kpayload() / 8, true);
    std::deque<cf32> plp2_fifo;
    int64_t cells2_done = 0;
    std::deque<cf32> plp_fifo, plp1_fifo;
    int64_t cells_done = 0, cells1_done = 0;
    ConvInterleaver cti;
    if (c.ti == 1) cti.init(cti_depth_rows(c.cti_depth), false);
    HtiTables hti;
    if (c.ti == 2) hti_tables(c.hti_blocks, hti_fec, hti_fec, fc, hti);

    FILE* out = fopen(c.out.c_str(), "wb");
    if (!out) {
        fprintf(stderr, "cannot write %s\n", c.out.c_str());
        return 1;
    }
    std::mt19937 rng(1234);
    std::vector<cf32> pts;
    constellation(0, 0, pts);
    std::vector<uint8_t> bbp;
    std::vector<cf32> blk;
    uint8_t sig[3];
    bootstrap_signal_bytes(0, 3, 0, 2, psv, sig);
    std::vector<cf32> bs;
    bootstrap_generate_rate(c.minor, sig, fs, bs);
    double bs_pow = 0;
    for (auto& v : bs) bs_pow += std::norm(v);
    bs_pow /= bs.size();

    double sym_gain[3] = {0, 0, 0};
    for (int f = 0; f < c.frames; f++) {
        // ---- PLP cells for this frame
        while ((int)plp_fifo.size() < plp_size) {
            src.next(bbp);
            plp_encode(fec, bbp.data(), blk);
            plp_fifo.insert(plp_fifo.end(), blk.begin(), blk.end());
        }
        std::vector<cf32> plpc(plp_fifo.begin(), plp_fifo.begin() + plp_size);
        plp_fifo.erase(plp_fifo.begin(), plp_fifo.begin() + plp_size);
        int block_start = (cells_done % fc) ? (int)(fc - cells_done % fc) : 0;
        int block_start_e = 0;
        if (ldm) {
            // LDM combining before time interleaving: x = beta * (core + alpha * enhanced)
            const int fce = fecE.cells();
            while ((int)plp1_fifo.size() < plp_size) {
                src1->next(bbp);
                plp_encode(fecE, bbp.data(), blk);
                plp1_fifo.insert(plp1_fifo.end(), blk.begin(), blk.end());
            }
            for (int i = 0; i < plp_size; i++) plpc[i] = ldm_b * (plpc[i] + ldm_a * plp1_fifo[i]);
            plp1_fifo.erase(plp1_fifo.begin(), plp1_fifo.begin() + plp_size);
            block_start_e = (cells1_done % fce) ? (int)(fce - cells1_done % fce) : 0;
            cells1_done += plp_size;
        }
        std::vector<cf32> tic(plp_size);
        if (c.ti == 0) {
            tic = plpc;
            pl.fecframe_start = block_start;
            if (ldm) sf.plps[1].fecframe_start = block_start_e;
        } else if (c.ti == 1) {
            const int D = cti.depth();
            int comm = cti.commutator();
            cti.process(plpc.data(), nullptr, plp_size, tic.data(), nullptr);
            pl.cti_start_row = comm;
            pl.cti_fecframe_start = block_start + D * ((comm + block_start) % D);
            if (ldm) sf.plps[1].cti_fecframe_start = block_start_e + D * ((comm + block_start_e) % D);
        } else {
            hti_interleave(hti, true, plpc.data(), tic.data());
        }
        cells_done += plp_size;
        std::vector<cf32> p1c;
        if (two) {
            while ((int)plp1_fifo.size() < p1_size) {
                src1->next(bbp);
                plp_encode(fec1, bbp.data(), blk);
                plp1_fifo.insert(plp1_fifo.end(), blk.begin(), blk.end());
            }
            p1c.assign(plp1_fifo.begin(), plp1_fifo.begin() + p1_size);
            plp1_fifo.erase(plp1_fifo.begin(), plp1_fifo.begin() + p1_size);
            const int fc1 = fec1.cells();
            sf.plps[1].fecframe_start = (cells1_done % fc1) ? (int)(fc1 - cells1_done % fc1) : 0;
            cells1_done += p1_size;
        }
        if (sf2) {
            const int fc2 = fec2.cells();
            while ((int)plp2_fifo.size() < total1) {
                src2->next(bbp);
                plp_encode(fec2, bbp.data(), blk);
                plp2_fifo.insert(plp2_fifo.end(), blk.begin(), blk.end());
            }
            d.subframes[1].plps[0].fecframe_start = (cells2_done % fc2) ? (int)(fc2 - cells2_done % fc2) : 0;
            cells2_done += total1;
        }
        // ---- L1
        auto l1bb = l1b_build(b);
        auto l1db = l1d_build(d, b, l1d_bytes);
        std::vector<cf32> l1bc, l1dc;
        l1_encode(l1bb.data(), 200, false, c.l1bmode, l1bc);
        l1_encode(l1db.data(), (int)l1db.size(), true, c.l1dmode, l1dc);
        // ---- frame cell stream
        std::vector<cf32> fcells(l1bc);
        const int P = fl.npre, nd = (int)l1dc.size(), rows = nd / P;
        for (int i = 0; i < P; i++)
            for (int j = 0; j < rows; j++) fcells.push_back(l1dc[j * P + i]);
        for (int i = rows * P; i < nd; i++) fcells.push_back(l1dc[i]);
        fcells.insert(fcells.end(), tic.begin(), tic.end());
        fcells.insert(fcells.end(), p1c.begin(), p1c.end());
        if (sf2) {
            // fill subframe 0, then subframe 1's PLP (no time interleaving)
            const size_t end0 = (size_t)(fl.l1b_cells + fl.l1d_cells + total);
            while (fcells.size() < end0) fcells.push_back(pts[rng() & 3]);
            fcells.insert(fcells.end(), plp2_fifo.begin(), plp2_fifo.begin() + total1);
            plp2_fifo.erase(plp2_fifo.begin(), plp2_fifo.begin() + total1);
        }
        // dummy cells for unused capacity
        int need = fl.pre_cells;
        for (size_t k = fl.npre; k < fl.syms.size(); k++) need += fl.syms[k].cells - fl.syms[k].nulls;
        while ((int)fcells.size() < need) fcells.push_back(pts[rng() & 3]);
        // ---- symbols
        std::vector<cf32> frame(bs);
        size_t cpos = 0;
        std::vector<int> H;
        for (size_t k = 0; k < fl.syms.size(); k++) {
            const SymInfo& s = fl.syms[k];
            const int papr = (c.papr == 1 || c.papr == 3) ? 1 : 0;
            int l = s.kind == SK_DATA ? s.l % sp_dy(s.sp) : 0;
            SymbolLayout L = make_layout(s.fft_code, s.cred, s.kind, s.pdx, s.pidx, s.sp, s.spb, l, papr);
            const int nc = (int)L.data.size();
            std::vector<cf32> sc(nc, cf32(0, 0));
            int left = s.nulls / 2, right = s.nulls - left;
            for (int i = left; i < nc - right; i++) sc[i] = fcells[cpos++];
            if (s.fi) {
                freq_interleaver(s.fft_code, nc, s.fi_idx, H);
                std::vector<cf32> t(nc);
                for (int n = 0; n < nc; n++) t[n] = sc[H[n]];
                sc.swap(t);
            }
            const int N = fft_size(s.fft_code);
            std::vector<cf32> X(N, cf32(0, 0));
            for (int i = 0; i < nc; i++) X[carrier_to_bin(L.data[i], L.noc, N)] = sc[i];
            for (int n : L.pilots) X[carrier_to_bin(n, L.noc, N)] = cf32(L.pilot[n], 0);
            FFT ifft(N, true);
            std::vector<cf32> x(N);
            ifft.execute(X.data(), x.data());
            // like gr-atsc3: one normalisation each for the first preamble symbol,
            // the other preamble symbols and the data/SBS symbols (unit IFFT power)
            double p = 0;
            for (auto& v : x) p += std::norm(v);
            p /= N;
            const int cls = s.kind == SK_FIRST_PREAMBLE ? 0 : s.kind == SK_PREAMBLE ? 1 : 2;
            double& ref = sym_gain[cls];
            if (ref == 0) ref = std::sqrt(bs_pow / p);
            float g = (float)ref;
            const int G = s.len - N;
            for (int i = N - G; i < N; i++) frame.push_back(x[i] * g);
            for (int i = 0; i < N; i++) frame.push_back(x[i] * g);
        }
        if (cpos != fcells.size()) fprintf(stderr, "warning: cell count mismatch %zu vs %zu\n", cpos, fcells.size());
        float sc = 0.25f / (float)std::sqrt(bs_pow);
        for (auto& v : frame) v *= sc;
        fwrite(frame.data(), sizeof(cf32), frame.size(), out);
    }
    fclose(out);
    fprintf(stderr, "wrote %d frames to %s\n", c.frames, c.out.c_str());
    return 0;
}
