// SPDX-License-Identifier: GPL-3.0-or-later
#include "atsc3_alp.h"

#include "xmlscan.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <zlib.h>

#include <sys/time.h>

#include <tuple>

namespace atscrx {
namespace a3 {

namespace {
constexpr size_t kMaxAlp = 65535 + 3 + 1 + 2 + 256;  // largest possible ALP packet
constexpr size_t kMaxFifo = 1u << 20;                // a PLP without packet starts for this long: resync
}  // namespace

// ===========================================================================
// ALP packet length from its header (A/330 5.1, 5.4)
bool alp_packet_length(const uint8_t* p, size_t avail, size_t& total) {
    if (avail < 1) return false;
    const int pt = p[0] >> 5;
    if (pt == 7) {  // MPEG-2 TS: NUMTS, AHF, [HDM, DNP]
        int numts = (p[0] >> 1) & 0xf;
        if (numts == 0) numts = 16;
        const int ahf = p[0] & 1;
        const size_t hdr = 1 + ahf;
        if (avail < hdr) return false;
        const int hdm = ahf ? (p[1] >> 7) : 0;
        total = hdr + (hdm ? 187 + (size_t)(numts - 1) * 184 : (size_t)numts * 187);
        return true;
    }
    if (avail < 2) return false;
    const int pc = (p[0] >> 4) & 1, hs = (p[0] >> 3) & 1;
    size_t len = ((size_t)(p[0] & 7) << 8) | p[1];
    size_t hdr = 2;
    auto optional = [&](int sif, int hef) -> bool {
        hdr += (size_t)sif;
        if (hef) {
            // header_extension(): extension_type (8), extension_length_minus1 (8), bytes
            if (avail < hdr + 2) return false;
            hdr += 2 + (size_t)p[hdr + 1] + 1;
        }
        return true;
    };
    if (pc == 0) {
        if (hs) {  // single packet, additional header: length_MSB (5), reserved, SIF, HEF
            if (avail < 3) return false;
            len |= (size_t)(p[2] >> 3) << 11;
            hdr = 3;
            if (!optional((p[2] >> 1) & 1, p[2] & 1)) return false;
        }
    } else if (hs == 0) {  // segment: seg_SN (5), LSI, SIF, HEF
        if (avail < 3) return false;
        hdr = 3;
        if (!optional((p[2] >> 1) & 1, p[2] & 1)) return false;
    } else {  // concatenation: length_MSB (4), count (3), SIF, then count+1 12-bit lengths
        if (avail < 3) return false;
        len |= (size_t)(p[2] >> 4) << 11;
        const int nlen = ((p[2] >> 1) & 7) + 1;
        hdr = 3 + (size_t)(nlen * 12 + 7) / 8 + (p[2] & 1);
    }
    total = hdr + len;
    return true;
}

// ===========================================================================
// Baseband packet: header (A/322 5.2.2) + ALP payload
void AlpParser::lose_sync() {
    sync_ = false;
    fifo_.clear();
    seg_.clear();
    seg_next_ = -1;
}

void AlpParser::push_bbp(const uint8_t* b, size_t len, bool ok) {
    st_.bbp++;
    if (!ok || len < 2) {
        st_.bbp_bad++;
        lose_sync();
        return;
    }
    size_t h;
    int pointer;
    if ((b[0] >> 7) == 0) {  // MODE 0: 7-bit pointer, no optional field
        pointer = b[0] & 0x7f;
        h = 1;
    } else {  // MODE 1: 13-bit pointer, OFI
        pointer = (b[0] & 0x7f) | ((b[1] >> 2) << 7);
        const int ofi = b[1] & 3;
        h = 2;
        size_t el = 0;
        if (ofi == 1) {  // short extension: EXT_TYPE (3), EXT_LEN (5)
            if (len < 3) h = len + 1;
            else {
                el = b[2] & 0x1f;
                h = 3 + el;
            }
        } else if (ofi >= 2) {  // long / mixed extension: EXT_TYPE|NUM_EXT (3), EXT_LEN (5 + 8)
            if (len < 4) h = len + 1;
            else {
                el = (size_t)(b[2] & 0x1f) | ((size_t)b[3] << 5);
                h = 4 + el;
            }
        }
        if (ofi) {
            st_.bbp_ext++;
            st_.ext_bytes += el;
        }
    }
    if (h > len) {
        st_.bbp_bad++;
        lose_sync();
        return;
    }
    const uint8_t* pl = b + h;
    const size_t n = len - h;
    const bool has_start = pointer != 8191 && (size_t)pointer < n;
    if (!has_start) st_.no_start++;
    if (!sync_) {
        if (!has_start) return;
        fifo_.assign(pl + pointer, pl + n);
        sync_ = true;
        parse();
        return;
    }
    const size_t start = fifo_.size();
    fifo_.insert(fifo_.end(), pl, pl + n);
    if (has_start) {
        // The packet in progress must end exactly where the pointer says the
        // first new packet starts. If it does not, a header was misread (or
        // a packet was lost): drop the bytes before the pointer and go on
        // from there, rather than parsing garbage until lengths look absurd.
        const size_t want = start + (size_t)pointer;
        size_t pos = 0;
        bool good = true;
        while (pos < want) {
            size_t total = 0;
            if (!alp_packet_length(&fifo_[pos], fifo_.size() - pos, total) || total < 2 || total > kMaxAlp) {
                good = false;
                break;
            }
            pos += total;
        }
        if (!good || pos != want) {
            st_.resync++;
            seg_.clear();
            seg_next_ = -1;
            fifo_.erase(fifo_.begin(), fifo_.begin() + (long)want);
        }
    } else if (fifo_.size() > kMaxFifo) {
        st_.alp_err++;
        lose_sync();
        return;
    }
    parse();
}

void AlpParser::parse() {
    size_t pos = 0;
    while (pos < fifo_.size()) {
        size_t total = 0;
        if (!alp_packet_length(&fifo_[pos], fifo_.size() - pos, total)) break;
        if (total > kMaxAlp) {  // cannot be: lost sync
            st_.alp_err++;
            lose_sync();
            return;
        }
        if (pos + total > fifo_.size()) break;
        emit(&fifo_[pos], total);
        pos += total;
    }
    if (pos) fifo_.erase(fifo_.begin(), fifo_.begin() + (long)pos);
}

void AlpParser::emit(const uint8_t* p, size_t n) {
    st_.alp++;
    st_.bytes += n;
    const int pt = p[0] >> 5;
    st_.by_type[pt]++;
    if (pt == 7) {
        int numts = (p[0] >> 1) & 0xf;
        if (numts == 0) numts = 16;
        const int ahf = p[0] & 1;
        int hdm = 0, dnp = 0;
        size_t off = 1;
        if (ahf) {
            hdm = p[1] >> 7;
            dnp = p[1] & 0x7f;
            if (!hdm && dnp == 0) dnp = 128;  // A/330 5.4.1: with HDM = 0, DNP 0 means 128
            off = 2;
        }
        uint8_t pkt[188];
        if (dnp && on_ts) {
            uint8_t nul[188];
            memset(nul, 0xff, sizeof nul);
            nul[0] = 0x47;
            nul[1] = 0x1f;
            nul[2] = 0xff;
            nul[3] = 0x10;
            for (int i = 0; i < dnp; i++) on_ts(nul);
        }
        st_.ts += (uint64_t)dnp;
        uint8_t hdr3[3] = {0, 0, 0};
        for (int i = 0; i < numts; i++) {
            pkt[0] = 0x47;
            if (hdm && i > 0) {
                // header deleted: reuse the first packet's header, continuity counter + i
                pkt[1] = hdr3[0];
                pkt[2] = hdr3[1];
                pkt[3] = (uint8_t)((hdr3[2] & 0xf0) | ((hdr3[2] + i) & 0x0f));
                memcpy(pkt + 4, p + off, 184);
                off += 184;
            } else {
                memcpy(pkt + 1, p + off, 187);
                if (i == 0) memcpy(hdr3, p + off, 3);
                off += 187;
            }
            if (on_ts) on_ts(pkt);
            st_.ts++;
        }
        return;
    }
    const int pc = (p[0] >> 4) & 1, hs = (p[0] >> 3) & 1;
    size_t len = ((size_t)(p[0] & 7) << 8) | p[1];
    size_t hdr = 2;
    auto optional = [&](int sif, int hef) {
        if (sif) st_.sid++;
        hdr += (size_t)sif;
        if (hef) {
            st_.hdr_ext++;
            hdr += 2 + (size_t)p[hdr + 1] + 1;
        }
    };
    if (pc == 0) {
        if (hs) {
            len |= (size_t)(p[2] >> 3) << 11;
            hdr = 3;
            optional((p[2] >> 1) & 1, p[2] & 1);
        }
    } else if (hs == 0) {
        st_.segments++;
        const int sn = p[2] >> 3, lsi = (p[2] >> 2) & 1;
        hdr = 3;
        optional((p[2] >> 1) & 1, p[2] & 1);
        if (hdr + len > n) return;
        if (sn == 0) {
            if (seg_next_ > 0) st_.seg_lost++;
            seg_.clear();
            seg_next_ = 0;
            seg_type_ = pt;
        }
        if (sn != seg_next_ || pt != seg_type_) {
            if (seg_next_ >= 0) st_.seg_lost++;
            seg_.clear();
            seg_next_ = -1;
            return;
        }
        seg_.insert(seg_.end(), p + hdr, p + hdr + len);
        seg_next_++;
        if (!lsi) return;
        std::vector<uint8_t> whole;
        whole.swap(seg_);
        seg_next_ = -1;
        if (pt == 0) {
            if (on_ip) on_ip(whole.data(), whole.size());
            st_.ip++;
        }
        return;
    } else {
        // concatenation: count+1 component lengths (the last packet takes the rest)
        st_.concat++;
        len |= (size_t)(p[2] >> 4) << 11;
        const int count = ((p[2] >> 1) & 7) + 2;
        const int sif = p[2] & 1;
        const size_t lbytes = (size_t)((count - 1) * 12 + 7) / 8;
        BitReader br(p + 3, lbytes);
        std::vector<size_t> cl((size_t)count);
        size_t sum = 0;
        for (int i = 0; i < count - 1; i++) {
            cl[(size_t)i] = br.read(12);
            sum += cl[(size_t)i];
        }
        if (sum > len) {
            st_.alp_err++;
            return;
        }
        cl[(size_t)count - 1] = len - sum;
        if (sif) st_.sid++;
        size_t off = 3 + lbytes + (size_t)sif;
        for (int i = 0; i < count; i++) {
            if (off + cl[(size_t)i] > n) break;
            if (pt == 0 && cl[(size_t)i] > 0) {
                if (on_ip) on_ip(p + off, cl[(size_t)i]);
                st_.ip++;
            }
            off += cl[(size_t)i];
        }
        return;
    }
    if (hdr + len > n) return;
    if (pt == 0) {
        if (on_ip) on_ip(p + hdr, len);
        st_.ip++;
    } else if (pt == 4) {
        // link layer signalling: signaling_type (8), type_extension (16),
        // version (8), format (2), encoding (2), reserved (4), table
        st_.signaling++;
        if (len >= 5) signaling(p + hdr, len);
    }
}

void AlpParser::signaling(const uint8_t* s, size_t n) {
    const int type = s[0], version = s[3], format = s[4] >> 6, encoding = (s[4] >> 4) & 3;
    if (on_signaling) on_signaling(type, s + 5, n - 5);
    if (type != 1 || format != 0 || encoding != 0 || version == lmt_version_) return;
    // Link Mapping Table (A/330 7.1.1)
    BitReader br(s + 5, n - 5);
    std::vector<LmtEntry> v;
    const size_t nbits = (n - 5) * 8;
    if (nbits < 8) return;
    const int nplp = (int)br.read(6) + 1;
    br.read(2);
    for (int i = 0; i < nplp; i++) {
        if (br.pos() + 16 > nbits) return;
        const int plp = (int)br.read(6);
        br.read(2);
        const int nm = (int)br.read(8);
        for (int j = 0; j < nm; j++) {
            if (br.pos() + 104 > nbits) return;
            LmtEntry e;
            e.plp = plp;
            e.src = (uint32_t)br.read(32);
            e.dst = (uint32_t)br.read(32);
            e.sport = (int)br.read(16);
            e.dport = (int)br.read(16);
            const int sidf = (int)br.read(1), cf = (int)br.read(1);
            br.read(6);
            if (sidf) e.sid = (int)br.read(8);
            if (cf) e.context = (int)br.read(8);
            v.push_back(e);
        }
    }
    lmt_.swap(v);
    lmt_version_ = version;
}

// ===========================================================================
PcapWriter::PcapWriter(const std::string& path) {
    fp_ = fopen(path.c_str(), "wb");
    if (!fp_) {
        LOGE("cannot open pcap '%s'", path.c_str());
        return;
    }
    uint32_t gh[6] = {0xa1b2c3d4u, 0x00040002u, 0, 0, 65535, 228};  // LINKTYPE_IPV4
    // version is stored as two 16-bit fields: major 2, minor 4
    uint16_t v[2] = {2, 4};
    fwrite(&gh[0], 4, 1, fp_);
    fwrite(v, 2, 2, fp_);
    fwrite(&gh[2], 4, 4, fp_);
}
PcapWriter::~PcapWriter() {
    if (fp_) fclose(fp_);
}
void PcapWriter::write_ipv4(const uint8_t* p, size_t n, double t) {
    if (!fp_) return;
    std::lock_guard<std::mutex> lk(m_);
    timeval tv;
    gettimeofday(&tv, nullptr);
    if (t > 0) {
        tv.tv_sec = (time_t)t;
        tv.tv_usec = (suseconds_t)((t - (double)tv.tv_sec) * 1e6);
    }
    uint32_t rh[4] = {(uint32_t)tv.tv_sec, (uint32_t)tv.tv_usec, (uint32_t)n, (uint32_t)n};
    fwrite(rh, 4, 4, fp_);
    fwrite(p, 1, n, fp_);
}

// ===========================================================================
IpHandler::IpHandler(const std::string& host) : host_(host) {
    if (!host.empty()) {
        fd_ = socket(AF_INET, SOCK_DGRAM, 0);
        int ttl = 1;
        setsockopt(fd_, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
    }
}
IpHandler::~IpHandler() {
    if (fd_ >= 0) close(fd_);
}

void IpHandler::handle(const uint8_t* ip, size_t len, int plp) {
    pkt_n_++;
    if (len < 20 || (ip[0] >> 4) != 4) return;
    const size_t ihl = (size_t)(ip[0] & 15) * 4;
    const size_t tot = ((size_t)ip[2] << 8) | ip[3];
    if (tot > len || ihl < 20 || ihl > tot) return;
    const int mf = (ip[6] >> 5) & 1;
    const size_t foff = (((size_t)(ip[6] & 0x1f) << 8) | ip[7]) * 8;
    if (!mf && foff == 0) {
        datagram(ip, tot);
        return;
    }
    // IPv4 fragment (RFC 791): collect the pieces, then process the datagram
    frag_in_++;
    const uint32_t src = ((uint32_t)ip[12] << 24) | ((uint32_t)ip[13] << 16) | ((uint32_t)ip[14] << 8) | ip[15];
    const uint32_t dst = ((uint32_t)ip[16] << 24) | ((uint32_t)ip[17] << 16) | ((uint32_t)ip[18] << 8) | ip[19];
    const auto key = std::make_tuple(src, dst, (ip[4] << 8 | ip[5]) | (plp << 16), (int)ip[9]);
    Frag& f = frags_[key];
    if (f.born == 0) f.born = pkt_n_;
    if (foff == 0) f.header.assign(ip, ip + ihl);
    if (foff + (tot - ihl) > 65535) {
        frags_.erase(key);
        return;
    }
    f.parts[(int)foff].assign(ip + ihl, ip + tot);
    if (!mf) f.total = (int)(foff + (tot - ihl));
    if (f.total >= 0 && !f.header.empty()) {
        // complete when the pieces cover [0, total) without gaps
        size_t have = 0;
        bool gap = false;
        for (auto& kv : f.parts) {
            if ((size_t)kv.first > have) {
                gap = true;
                break;
            }
            have = std::max(have, (size_t)kv.first + kv.second.size());
        }
        if (!gap && have >= (size_t)f.total) {
            std::vector<uint8_t> d(f.header);
            d.resize(f.header.size() + (size_t)f.total);
            for (auto& kv : f.parts) {
                size_t m = std::min(kv.second.size(), (size_t)f.total - (size_t)kv.first);
                if (m) memcpy(d.data() + f.header.size() + kv.first, kv.second.data(), m);
            }
            const size_t nt = d.size();
            d[2] = (uint8_t)(nt >> 8);
            d[3] = (uint8_t)nt;
            d[6] &= 0x40;  // keep DF, clear MF and the offset
            d[7] = 0;
            frags_.erase(key);
            frag_out_++;
            datagram(d.data(), d.size());
            return;
        }
    }
    // forget datagrams whose pieces stopped coming
    if (frags_.size() > 32) {
        auto old = frags_.begin();
        for (auto it = frags_.begin(); it != frags_.end(); ++it)
            if (it->second.born < old->second.born) old = it;
        frags_.erase(old);
    }
}

void IpHandler::datagram(const uint8_t* ip, size_t tot) {
    const size_t ihl = (size_t)(ip[0] & 15) * 4;
    if (ip[9] != 17 || tot < ihl + 8) return;  // UDP only
    const uint8_t* u = ip + ihl;
    const uint32_t dst = ((uint32_t)ip[16] << 24) | ((uint32_t)ip[17] << 16) | ((uint32_t)ip[18] << 8) | ip[19];
    const int dport = (u[2] << 8) | u[3];
    size_t ulen = ((size_t)u[4] << 8) | u[5];
    if (ulen < 8 || ihl + ulen > tot) ulen = tot - ihl;
    const uint8_t* payload = u + 8;
    const size_t plen = ulen - 8;
    if (dst == 0xE000173Cu && dport == 4937) lls(payload, plen);
    else if (on_udp) on_udp(dst, dport, payload, plen);
    if (fd_ >= 0) {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons((uint16_t)dport);
        if (host_ == "mcast") a.sin_addr.s_addr = htonl(dst);
        else inet_pton(AF_INET, host_.c_str(), &a.sin_addr);
        sendto(fd_, payload, plen, 0, (sockaddr*)&a, sizeof a);
    }
}

// ===========================================================================
// LLS (A/331 6)
const char* lls_table_name(int id) {
    switch (id) {
        case 0x01: return "SLT";
        case 0x02: return "RRT";
        case 0x03: return "SystemTime";
        case 0x04: return "AEAT";
        case 0x05: return "OnscreenMessageNotification";
        case 0x06: return "CertificationData";
        case 0xFE: return "SignedMultiTable";
        case 0xFF: return "UserDefined";
        default: return "reserved";
    }
}

namespace {
// The tables are gzip-compressed XML (some encoders use zlib or send plain XML)
bool lls_text(const uint8_t* p, size_t n, std::string& out) {
    out.clear();
    size_t s = 0;
    if (n >= 3 && p[0] == 0xEF && p[1] == 0xBB && p[2] == 0xBF) s = 3;  // UTF-8 BOM
    while (s < n && (p[s] == ' ' || p[s] == '\r' || p[s] == '\n' || p[s] == '\t')) s++;
    if (s < n && p[s] == '<') {
        out.assign((const char*)p + s, n - s);
        return true;
    }
    for (int wbits : {16 + MAX_WBITS, MAX_WBITS, -MAX_WBITS}) {
        z_stream zs{};
        if (inflateInit2(&zs, wbits) != Z_OK) return false;
        zs.next_in = (Bytef*)p;
        zs.avail_in = (uInt)n;
        char buf[16384];
        int r;
        out.clear();
        do {
            zs.next_out = (Bytef*)buf;
            zs.avail_out = sizeof buf;
            r = inflate(&zs, Z_NO_FLUSH);
            out.append(buf, sizeof buf - zs.avail_out);
        } while (r == Z_OK && out.size() < (4u << 20));
        inflateEnd(&zs);
        if (r == Z_STREAM_END) return true;
    }
    out.clear();
    return false;
}

std::string xml_unescape(const std::string& s) {
    if (s.find('&') == std::string::npos) return s;
    std::string o;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] != '&') {
            o += s[i];
            continue;
        }
        size_t e = s.find(';', i);
        if (e == std::string::npos || e - i > 10) {
            o += s[i];
            continue;
        }
        const std::string ent = s.substr(i + 1, e - i - 1);
        unsigned long cp = 0;
        if (ent == "amp") o += '&';
        else if (ent == "lt") o += '<';
        else if (ent == "gt") o += '>';
        else if (ent == "quot") o += '"';
        else if (ent == "apos") o += '\'';
        else if (!ent.empty() && ent[0] == '#') {
            cp = ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X') ? strtoul(ent.c_str() + 2, nullptr, 16)
                                                                   : strtoul(ent.c_str() + 1, nullptr, 10);
            if (cp < 0x80) o += (char)cp;
            else if (cp < 0x800) {
                o += (char)(0xC0 | (cp >> 6));
                o += (char)(0x80 | (cp & 0x3F));
            } else {
                o += (char)(0xE0 | ((cp >> 12) & 0x0F));
                o += (char)(0x80 | ((cp >> 6) & 0x3F));
                o += (char)(0x80 | (cp & 0x3F));
            }
        } else {
            o += s.substr(i, e - i + 1);
        }
        i = e;
    }
    return o;
}

bool xml_true(const std::string& v) { return v == "true" || v == "1"; }
}  // namespace

void IpHandler::note(int id, bool in_signed, int group, int version, size_t bytes) {
    // m_ held
    for (auto& t : info_.tables)
        if (t.id == id && t.in_signed == in_signed && t.group == group) {
            t.count++;
            t.version = version;
            t.bytes = bytes;
            t.last_t = now_seconds();
            return;
        }
    if (info_.tables.size() >= 64) return;  // garbage would otherwise grow the list
    LlsTableStat t;
    t.id = id;
    t.in_signed = in_signed;
    t.group = group;
    t.version = version;
    t.count = 1;
    t.bytes = bytes;
    t.last_t = now_seconds();
    info_.tables.push_back(t);
    const bool known = (id >= 0x01 && id <= 0x06) || id == 0xFE || id == 0xFF;
    if (known)
        LOGI("LLS: first %s%s (table id 0x%02x, group %d, version %d, %zu bytes)", lls_table_name(id),
             in_signed ? " inside a SignedMultiTable" : "", id, group, version, bytes);
    else
        LOGV("LLS: table id 0x%02x (reserved), group %d, %zu bytes", id, group, bytes);
}

LlsInfo IpHandler::lls_info() {
    std::lock_guard<std::mutex> lk(m_);
    return info_;
}

void IpHandler::lls(const uint8_t* p, size_t n) {
    {
        std::lock_guard<std::mutex> lk(m_);
        info_.packets++;
        if (n < 4) {
            info_.bad++;
            info_.last_error = "LLS packet shorter than its header";
            return;
        }
        info_.group_count = std::max(info_.group_count, (int)p[2] + 1);
    }
    // LLS_table_id (8), LLS_group_id (8), group_count_minus1 (8), LLS_table_version (8)
    const int table_id = p[0], group = p[1], version = p[3];
    if (table_id != 0xFE) {
        lls_table(table_id, group, version, p + 4, n - 4, false);
        return;
    }
    // SignedMultiTable (A/331 6.7): LLS_payload_count, then per payload id,
    // version, length (16), payload; then signature_length (16), signature
    // (CMS, A/360). The signature is not verified here.
    {
        std::lock_guard<std::mutex> lk(m_);
        info_.signed_tables++;
        note(0xFE, false, group, version, n);
    }
    const uint8_t* q = p + 4;
    size_t left = n - 4;
    if (left < 1) return;
    const int count = q[0];
    q++;
    left--;
    for (int i = 0; i < count; i++) {
        if (left < 4) break;
        const int pid = q[0], pver = q[1];
        const size_t plen = ((size_t)q[2] << 8) | q[3];
        q += 4;
        left -= 4;
        if (plen > left) {
            std::lock_guard<std::mutex> lk(m_);
            info_.bad++;
            info_.last_error = "SignedMultiTable payload runs past the packet";
            break;
        }
        if (pid != 0x00 && pid != 0xFE) lls_table(pid, group, pver, q, plen, true);
        q += plen;
        left -= plen;
    }
}

void IpHandler::lls_table(int id, int group, int version, const uint8_t* p, size_t n, bool in_signed) {
    {
        std::lock_guard<std::mutex> lk(m_);
        note(id, in_signed, group, version, n);
    }
    if (id == 0x01) {
        {
            std::lock_guard<std::mutex> lk(m_);
            auto it = groups_.find(group);
            if (it != groups_.end() && it->second.version == version) return;  // seen
        }
        std::string xml;
        if (!lls_text(p, n, xml)) {
            std::lock_guard<std::mutex> lk(m_);
            info_.bad++;
            info_.last_error = "SLT does not decompress (not gzip/zlib/XML)";
            return;
        }
        slt(group, version, xml, in_signed);
    } else if (id == 0x03) {
        std::string xml;
        if (lls_text(p, n, xml)) {
            std::lock_guard<std::mutex> lk(m_);
            info_.systime_xml = xml;
        }
    }
}

void IpHandler::slt(int group, int version, const std::string& xml, bool in_signed) {
    std::map<int, Service> sv;
    Service cur;
    bool in_service = false, seen_slt = false;
    int bsid = -1;
    scan_tags(xml, [&](const std::string& name, const std::string& a, bool end) {
        if (name == "SLT") {
            if (!end) {
                seen_slt = true;
                std::string b = attr(a, "bsid");
                if (!b.empty()) bsid = atoi(b.c_str());
            }
        } else if (name == "Service") {
            if (!end) {
                cur = Service();
                in_service = true;
                cur.group = group;
                cur.id = atoi(attr(a, "serviceId").c_str());
                cur.major = atoi(attr(a, "majorChannelNo").c_str());
                cur.minor = atoi(attr(a, "minorChannelNo").c_str());
                cur.category = atoi(attr(a, "serviceCategory").c_str());
                cur.name = xml_unescape(attr(a, "shortServiceName"));
                cur.global_id = xml_unescape(attr(a, "globalServiceID"));
                cur.is_protected = xml_true(attr(a, "protected"));
                cur.hidden = xml_true(attr(a, "hidden"));
                cur.broadband_required = xml_true(attr(a, "broadbandAccessRequired"));
                cur.broadcast = false;
            } else if (in_service) {
                in_service = false;
                sv[cur.id] = cur;
            }
        } else if (name == "BroadcastSvcSignaling" && !end && in_service) {
            cur.broadcast = true;
            cur.protocol = atoi(attr(a, "slsProtocol").c_str());
            cur.sls_ip = attr(a, "slsDestinationIpAddress");
            cur.sls_port = atoi(attr(a, "slsDestinationUdpPort").c_str());
            std::string plp = attr(a, "slsPlpId");
            if (!plp.empty()) cur.sls_plp = atoi(plp.c_str());
        }
    });
    if (!seen_slt) {
        std::lock_guard<std::mutex> lk(m_);
        info_.bad++;
        info_.last_error = "LLS table 0x01 is not an SLT document";
        return;
    }
    std::map<int, Service> all;
    {
        std::lock_guard<std::mutex> lk(m_);
        SltGroup& g = groups_[group];
        g.version = version;
        g.services = sv;
        info_.slt_xml[group] = xml;
        if (bsid >= 0) info_.bsid = bsid;
        // the multiplex's services: every LLS group (channel sharing puts each
        // broadcaster's SLT in its own group)
        for (auto& gk : groups_)
            for (auto& s : gk.second.services) all[s.first] = s.second;
        services_ = all;
    }
    static const char* cat[] = {"?", "linear TV", "audio", "app", "ESG", "EAS", "?", "?"};
    char buf[320];
    snprintf(buf, sizeof buf, "  SLT group %d version %d%s, bsid %d, %zu service(s)\n", group, version,
             in_signed ? " (signed)" : "", bsid, sv.size());
    std::string rep = buf;
    for (auto& kv : sv) {
        const Service& s = kv.second;
        snprintf(buf, sizeof buf, "  %d.%d %-10s service %d (%s) SLS %s %s:%d%s%s%s\n", s.major, s.minor,
                 s.name.c_str(), s.id, cat[s.category & 7],
                 !s.broadcast ? "broadband" : s.protocol == 1 ? "ROUTE" : s.protocol == 2 ? "MMTP" : "?",
                 s.sls_ip.c_str(), s.sls_port, s.is_protected ? " protected" : "", s.hidden ? " hidden" : "",
                 s.broadband_required ? " broadband-required" : "");
        rep += buf;
    }
    if (on_report) on_report(rep);
    if (on_slt) on_slt(all);
}

}  // namespace a3
}  // namespace atscrx
