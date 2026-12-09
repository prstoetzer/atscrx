// SPDX-License-Identifier: GPL-3.0-or-later
#include "atsc3_route.h"

#include "xmlscan.h"

#include <sys/stat.h>
#include <zlib.h>

#include <algorithm>
#include <cerrno>

namespace atscrx {
namespace a3 {

namespace {

constexpr uint64_t kMaxObject = 64ull << 20;  // refuse objects larger than this
constexpr size_t kMaxPending = 256;           // incomplete objects kept per receiver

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

bool gunzip(const uint8_t* p, size_t n, std::vector<uint8_t>& out) {
    z_stream zs{};
    if (inflateInit2(&zs, 16 + MAX_WBITS) != Z_OK) return false;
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
    } while (r == Z_OK && out.size() < kMaxObject);
    inflateEnd(&zs);
    return r == Z_STREAM_END;
}

// file names from the network: keep them relative and inside the output dir
std::string sanitize(const std::string& in) {
    std::string s = in;
    size_t q = s.find_first_of("?#");
    if (q != std::string::npos) s = s.substr(0, q);
    size_t sch = s.find("://");
    if (sch != std::string::npos) {
        size_t sl = s.find('/', sch + 3);
        s = sl == std::string::npos ? "" : s.substr(sl + 1);
    }
    std::string out, comp;
    auto flush = [&]() {
        if (comp.empty() || comp == "." || comp == "..") {
            comp.clear();
            return;
        }
        if (!out.empty()) out += '/';
        out += comp;
        comp.clear();
    };
    for (char c : s) {
        if (c == '/' || c == '\\') flush();
        else if ((unsigned char)c < 32 || c == ':' || c == '*' || c == '"' || c == '<' || c == '>' || c == '|')
            comp += '_';
        else comp += c;
    }
    flush();
    return out;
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

// "$TOI$" / "$TOI%05d$" substitution
std::string expand_template(const std::string& t, uint32_t toi) {
    std::string out;
    size_t p = 0;
    while (true) {
        size_t a = t.find("$TOI", p);
        if (a == std::string::npos) {
            out += t.substr(p);
            break;
        }
        size_t b = t.find('$', a + 4);
        if (b == std::string::npos) {
            out += t.substr(p);
            break;
        }
        out += t.substr(p, a - p);
        std::string fmt = t.substr(a + 4, b - a - 4);
        char buf[64];
        if (fmt.empty() || fmt[0] != '%') snprintf(buf, sizeof buf, "%u", toi);
        else {
            int width = atoi(fmt.c_str() + 1 + (fmt.size() > 1 && fmt[1] == '0'));
            snprintf(buf, sizeof buf, "%0*u", std::min(width, 20), toi);
        }
        out += buf;
        p = b + 1;
    }
    return out;
}

std::string xml_unescape_min(const std::string& v) {
    if (v.find('&') == std::string::npos) return v;
    std::string o;
    for (size_t i = 0; i < v.size(); i++) {
        if (v.compare(i, 5, "&amp;") == 0) { o += '&'; i += 4; }
        else if (v.compare(i, 4, "&lt;") == 0) { o += '<'; i += 3; }
        else if (v.compare(i, 4, "&gt;") == 0) { o += '>'; i += 3; }
        else if (v.compare(i, 6, "&quot;") == 0) { o += '"'; i += 5; }
        else if (v.compare(i, 6, "&apos;") == 0) { o += '\''; i += 5; }
        else o += v[i];
    }
    return o;
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), ::tolower);
    return s;
}

// MIME header block -> lower-case name -> value (folded lines joined)
std::map<std::string, std::string> mime_headers(const std::string& h) {
    std::map<std::string, std::string> m;
    std::string last;
    size_t p = 0;
    while (p < h.size()) {
        size_t e = h.find('\n', p);
        if (e == std::string::npos) e = h.size();
        std::string line = h.substr(p, e - p);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        p = e + 1;
        if (line.empty()) continue;
        if ((line[0] == ' ' || line[0] == '\t') && !last.empty()) {
            m[last] += " " + line.substr(line.find_first_not_of(" \t"));
            continue;
        }
        size_t c = line.find(':');
        if (c == std::string::npos) continue;
        last = lower(line.substr(0, c));
        size_t v = line.find_first_not_of(" \t", c + 1);
        m[last] = v == std::string::npos ? "" : line.substr(v);
    }
    return m;
}

// parameter of a header value: boundary="x" / boundary=x
std::string mime_param(const std::string& value, const char* name) {
    const std::string lv = lower(value), key = std::string(name) + "=";
    size_t p = 0;
    while ((p = lv.find(key, p)) != std::string::npos) {
        if (p == 0 || lv[p - 1] == ';' || lv[p - 1] == ' ' || lv[p - 1] == '\t') break;
        p += key.size();
    }
    if (p == std::string::npos) return "";
    size_t v = p + key.size();
    if (v < value.size() && value[v] == '"') {
        size_t e = value.find('"', v + 1);
        return value.substr(v + 1, e == std::string::npos ? std::string::npos : e - v - 1);
    }
    size_t e = value.find_first_of("; \t\r\n", v);
    return value.substr(v, e == std::string::npos ? std::string::npos : e - v);
}

// split a header block from its body ("\r\n\r\n" or "\n\n"); false if there is none
bool split_entity(const std::string& s, size_t from, std::string& hdr, std::string& body) {
    size_t a = s.find("\r\n\r\n", from), b = s.find("\n\n", from);
    size_t e, sep;
    if (a != std::string::npos && (b == std::string::npos || a <= b)) {
        e = a;
        sep = 4;
    } else if (b != std::string::npos) {
        e = b;
        sep = 2;
    } else {
        return false;
    }
    hdr = s.substr(from, e - from);
    body = s.substr(e + sep);
    return true;
}

// the text looks like MIME/HTTP headers (a "Name: value" first line)
bool looks_like_headers(const std::string& s) {
    size_t e = s.find('\n');
    std::string first = s.substr(0, std::min(e, (size_t)200));
    if (first.compare(0, 5, "HTTP/") == 0) return true;
    size_t c = first.find(':');
    if (c == std::string::npos || c == 0) return false;
    for (size_t i = 0; i < c; i++)
        if (!(isalnum((unsigned char)first[i]) || first[i] == '-')) return false;
    return true;
}

}  // namespace

RouteExtractor::RouteExtractor(const std::string& dir) : dir_(dir) {
    while (dir_.size() > 1 && dir_.back() == '/') dir_.pop_back();
    if (!dir_.empty() && !mkdirs(dir_)) LOGE("ROUTE: cannot create %s", dir_.c_str());
}

void RouteExtractor::set_services(const std::map<int, Service>& s) {
    services_ = s;
    for (auto& kv : s) {
        const Service& v = kv.second;
        if (v.protocol != 1 || v.sls_ip.empty()) continue;  // ROUTE only (MMT is protocol 2)
        FlowId id{parse_ip(v.sls_ip), v.sls_port, 0};
        Flow& f = flows_[id];
        f.service = v.id;
        f.sls = true;
    }
}

std::string RouteExtractor::service_dir(int service) const {
    auto it = services_.find(service);
    char b[96];
    if (it == services_.end()) snprintf(b, sizeof b, "service-%d", service);
    else {
        const Service& s = it->second;
        std::string nm = sanitize(s.name);
        std::replace(nm.begin(), nm.end(), '/', '_');
        std::replace(nm.begin(), nm.end(), ' ', '_');
        if (s.major > 0) snprintf(b, sizeof b, "%d.%d-%s", s.major, s.minor, nm.c_str());
        else snprintf(b, sizeof b, "service-%d-%s", s.id, nm.c_str());
    }
    return b;
}

RouteExtractor::Flow* RouteExtractor::flow(uint32_t ip, int port, uint32_t tsi) {
    auto it = flows_.find(FlowId{ip, port, tsi});
    return it == flows_.end() ? nullptr : &it->second;
}

void RouteExtractor::forget_objects() {
    done_.clear();
    objs_.clear();
}

RouteExtractor::Stats RouteExtractor::stats() const {
    Stats s;
    s.packets = pkt_;
    s.objects = n_objects_;
    s.sls_objects = n_sls_;
    s.repeats = n_repeats_;
    s.dropped = n_dropped_;
    s.signed_sls = n_signed_;
    s.entity_objects = n_entity_;
    s.flows = flows_.size();
    s.pending = objs_.size();
    return s;
}

void RouteExtractor::udp(uint32_t dst, int port, const uint8_t* p, size_t n) {
    pkt_++;
    if (n < 16) return;
    // LCT header (RFC 5651) as profiled by A/331 ROUTE
    const int V = p[0] >> 4, C = (p[0] >> 2) & 3;
    const int S = p[1] >> 7, O = (p[1] >> 5) & 3, H = (p[1] >> 4) & 1, B = p[1] & 1;
    const size_t hlen = (size_t)p[2] * 4;
    if (V != 1 || hlen < 8 || hlen + 4 > n) return;
    size_t pos = 4 + 4 * (size_t)(C + 1);
    const size_t tl = 4 * S + 2 * H, ol = 4 * O + 2 * H;
    if (pos + tl + ol > hlen) return;
    uint64_t tsi = 0, toi = 0;
    for (size_t i = 0; i < tl; i++) tsi = (tsi << 8) | p[pos + i];
    pos += tl;
    for (size_t i = 0; i < ol; i++) toi = (toi << 8) | p[pos + i];
    pos += ol;
    Flow* f = flow(dst, port, (uint32_t)tsi);
    if (!f) return;
    uint64_t tol = 0;
    while (pos + 4 <= hlen) {
        const int het = p[pos];
        size_t len = het >= 128 ? 4 : (size_t)p[pos + 1] * 4;
        if (len == 0 || pos + len > hlen) break;
        if (het == 194) tol = ((uint64_t)p[pos + 1] << 16) | ((uint64_t)p[pos + 2] << 8) | p[pos + 3];  // EXT_TOL 24
        else if ((het == 67 || het == 64) && len >= 8) {  // EXT_TOL 48 / EXT_FTI transfer length
            tol = 0;
            for (int i = 2; i < 8; i++) tol = (tol << 8) | p[pos + i];
        }
        pos += len;
    }
    // FEC payload ID (compact no-code): 32-bit start offset
    const uint64_t off = ((uint64_t)p[hlen] << 24) | ((uint64_t)p[hlen + 1] << 16) | ((uint64_t)p[hlen + 2] << 8) |
                         p[hlen + 3];
    const uint8_t* d = p + hlen + 4;
    const size_t dn = n - hlen - 4;
    ObjId id{FlowId{dst, port, (uint32_t)tsi}, (uint32_t)toi};
    auto dn_it = done_.find(id);
    if (dn_it != done_.end()) {
        // carousel repetition of an object already written; forget it after a while
        if (pkt_ - dn_it->second < 200000) {
            n_repeats_++;
            return;
        }
        done_.erase(dn_it);
    }
    if (tol > kMaxObject || off + dn > kMaxObject) return;
    Obj& o = objs_[id];
    if (o.born == 0) {
        o.born = pkt_;
        o.cp = p[3];
    }
    if (tol && !o.tol) {
        o.tol = tol;
        if (o.buf.size() < tol) o.buf.resize(tol);
    }
    if (o.buf.size() < off + dn) o.buf.resize(off + dn);
    memcpy(o.buf.data() + off, d, dn);
    // merge [off, off+dn) into the received ranges
    uint64_t b0 = off, b1 = off + dn;
    std::vector<std::pair<uint64_t, uint64_t>> nh;
    nh.reserve(o.have.size() + 1);
    bool placed = false;
    for (auto& r : o.have) {
        if (r.second < b0) nh.push_back(r);
        else if (r.first > b1) {
            if (!placed) {
                nh.push_back({b0, b1});
                placed = true;
            }
            nh.push_back(r);
        } else {
            b0 = std::min(b0, r.first);
            b1 = std::max(b1, r.second);
        }
    }
    if (!placed) nh.push_back({b0, b1});
    o.have.swap(nh);
    o.got = 0;
    for (auto& r : o.have) o.got += r.second - r.first;
    if (B) o.closed = true;
    const uint64_t want = o.tol ? o.tol : (o.closed ? o.buf.size() : 0);
    if (want && o.got >= want && o.have.size() == 1 && o.have[0].first == 0) {
        o.buf.resize(want);
        n_objects_++;
        if (f->sls) n_sls_++;
        complete(dst, port, (uint32_t)tsi, (uint32_t)toi, *f, o);
        objs_.erase(id);
        done_[id] = pkt_;
        if (done_.size() > 4096) done_.erase(done_.begin());
    }
    // drop the oldest incomplete objects (lost packets)
    while (objs_.size() > kMaxPending) {
        auto oldest = objs_.begin();
        for (auto it = objs_.begin(); it != objs_.end(); ++it)
            if (it->second.born < oldest->second.born) oldest = it;
        LOGV("ROUTE: dropping incomplete object tsi %u toi %u (%llu of %llu bytes)", oldest->first.f.tsi,
             oldest->first.toi, (unsigned long long)oldest->second.got, (unsigned long long)oldest->second.tol);
        objs_.erase(oldest);
        n_dropped_++;
    }
}

void RouteExtractor::complete(uint32_t ip, int port, uint32_t tsi, uint32_t toi, Flow& f, Obj& o) {
    if (f.sls) {
        sls_object(f.service, ip, port, std::move(o.buf));
        return;
    }
    std::string name;
    auto it = f.files.find(toi);
    if (it != f.files.end()) name = it->second;
    else if (!f.tmpl.empty()) name = expand_template(f.tmpl, toi);
    // Entity Mode (A/331 A.3.3.3, codepoints 2 and 9 or a Payload with
    // formatId 2): the object is an HTTP entity, headers first
    int fmt = o.cp == 2 || o.cp == 9 ? 2 : o.cp >= 1 && o.cp <= 8 ? 1 : 0;
    auto fit = f.formats.find(o.cp);
    if (fit != f.formats.end()) fmt = fit->second;
    const uint8_t* body = o.buf.data();
    size_t blen = o.buf.size();
    if (fmt == 2) {
        const std::string head((const char*)o.buf.data(), std::min<size_t>(o.buf.size(), 8192));
        std::string hdr, rest;
        if (looks_like_headers(head) && split_entity(head, 0, hdr, rest)) {
            auto h = mime_headers(hdr);
            const size_t hl = head.size() - rest.size();
            body += hl;
            blen -= hl;
            if (!h["content-location"].empty()) name = h["content-location"];
            n_entity_++;
        }
    }
    name = sanitize(name);
    if (name.empty()) name = "tsi-" + std::to_string(tsi) + "/toi-" + std::to_string(toi) + ".bin";
    write_file(f.service, name, body, blen);
}

void RouteExtractor::write_file(int service, const std::string& name, const uint8_t* p, size_t n) {
    written_++;
    bytes_ += n;
    if (on_object) on_object(service, name, p, n);
    if (dir_.empty()) return;
    const std::string path = dir_ + "/" + service_dir(service) + "/" + name;
    size_t sl = path.rfind('/');
    if (sl != std::string::npos && !mkdirs(path.substr(0, sl))) {
        LOGE("ROUTE: cannot create directory for %s", path.c_str());
        return;
    }
    FILE* fp = fopen(path.c_str(), "wb");
    if (!fp) {
        LOGE("ROUTE: cannot write %s", path.c_str());
        return;
    }
    fwrite(p, 1, n, fp);
    fclose(fp);
    LOGV("ROUTE: %s (%zu bytes)", path.c_str(), n);
}

// SLS: a multipart/related metadata envelope (A/331 7.1), possibly gzipped,
// possibly signed (A/360: multipart/signed whose first part is the envelope)
void RouteExtractor::sls_object(int service, uint32_t ip, int port, std::vector<uint8_t> data) {
    if (data.size() >= 2 && data[0] == 0x1f && data[1] == 0x8b) {
        std::vector<uint8_t> z;
        if (gunzip(data.data(), data.size(), z)) data.swap(z);
    }
    std::string s(data.begin(), data.end());
    size_t lead = 0;
    while (lead < s.size() && (s[lead] == '\r' || s[lead] == '\n' || s[lead] == ' ' || s[lead] == '\t')) lead++;
    if (lead) s.erase(0, lead);
    std::string hdr, body;
    if (looks_like_headers(s) && split_entity(s, 0, hdr, body)) {
        auto h = mime_headers(hdr);
        std::string ct = h["content-type"];
        if (h["content-encoding"].find("gzip") != std::string::npos) {
            std::vector<uint8_t> z;
            if (gunzip((const uint8_t*)body.data(), body.size(), z)) body.assign(z.begin(), z.end());
        }
        sls_entity(service, ip, port, ct, h["content-location"], body, 0);
        return;
    }
    if (s.compare(0, 2, "--") == 0) {
        // a multipart body without its entity header: take the boundary from the first line
        size_t e = s.find_first_of("\r\n");
        std::string b = s.substr(2, e == std::string::npos ? std::string::npos : e - 2);
        sls_entity(service, ip, port, "multipart/related; boundary=\"" + b + "\"", "", s, 0);
        return;
    }
    // a single fragment without an envelope
    if (s.find("S-TSID") != std::string::npos) sls_entity(service, ip, port, "application/route-s-tsid+xml", "stsid.xml", s, 0);
    else sls_entity(service, ip, port, "application/xml", "fragment.xml", s, 0);
}

void RouteExtractor::sls_entity(int service, uint32_t ip, int port, const std::string& ctype_full,
                                const std::string& loc, std::string body, int depth) {
    const std::string ctype = lower(ctype_full);
    if (ctype.compare(0, 10, "multipart/") == 0) {
        const std::string boundary = mime_param(ctype_full, "boundary");
        if (boundary.empty() || depth > 4) return;
        if (ctype.compare(0, 16, "multipart/signed") == 0) n_signed_++;
        const std::string delim = "--" + boundary;
        // delimiter lines: at the start of a line, followed by CRLF, LF, "--" or white space
        auto find_delim = [&](size_t from) -> size_t {
            size_t p = from;
            while ((p = body.find(delim, p)) != std::string::npos) {
                const bool bol = p == 0 || body[p - 1] == '\n';
                const size_t a = p + delim.size();
                const bool eol = a >= body.size() || body[a] == '\r' || body[a] == '\n' || body[a] == '-' ||
                                 body[a] == ' ' || body[a] == '\t';
                if (bol && eol) return p;
                p += delim.size();
            }
            return std::string::npos;
        };
        size_t p = find_delim(0);
        while (p != std::string::npos) {
            size_t a = p + delim.size();
            if (body.compare(a, 2, "--") == 0) break;  // closing delimiter
            size_t ls = body.find('\n', a);
            if (ls == std::string::npos) break;
            const size_t next = find_delim(ls + 1);
            size_t be = next == std::string::npos ? body.size() : next;
            // the line break before a delimiter belongs to the delimiter
            if (be >= 2 && body.compare(be - 2, 2, "\r\n") == 0) be -= 2;
            else if (be >= 1 && body[be - 1] == '\n') be -= 1;
            const std::string part = body.substr(ls + 1, be > ls + 1 ? be - ls - 1 : 0);
            std::string ph, pb;
            if (!split_entity(part, 0, ph, pb)) {
                // no blank line: a part without headers (or headers only)
                if (looks_like_headers(part)) {
                    ph = part;
                    pb.clear();
                } else {
                    ph.clear();
                    pb = part;
                }
            }
            auto h = mime_headers(ph);
            if (h["content-encoding"].find("gzip") != std::string::npos) {
                std::vector<uint8_t> z;
                if (gunzip((const uint8_t*)pb.data(), pb.size(), z)) pb.assign(z.begin(), z.end());
            }
            sls_entity(service, ip, port, h["content-type"], h["content-location"], pb, depth + 1);
            p = next;
        }
        return;
    }
    if (ctype.find("pkcs7-signature") != std::string::npos || ctype.find("cms") != std::string::npos) return;
    std::string name = sanitize(loc);
    const bool stsid = ctype.find("s-tsid") != std::string::npos || body.find("S-TSID") != std::string::npos;
    if (name.empty()) {
        if (stsid) name = "stsid.xml";
        else if (ctype.find("dash+xml") != std::string::npos) name = "manifest.mpd";
        else if (ctype.find("usd") != std::string::npos || ctype.find("usbd") != std::string::npos) name = "usbd.xml";
        else return;
    }
    // the MPD goes next to the segments so that its relative URLs resolve;
    // it is recognised by its extension downstream (Content-Location is
    // often "mpd.xml" or similar)
    const bool ext = name.size() > 4 && name.compare(name.size() - 4, 4, ".mpd") == 0;
    const bool mpd = ctype.find("dash+xml") != std::string::npos || ext ||
                     (ctype.empty() && body.find("<MPD") != std::string::npos);
    if (mpd && !ext) name += ".mpd";
    write_file(service, (mpd ? "" : "sls/") + name, (const uint8_t*)body.data(), body.size());
    if (stsid) parse_stsid(service, ip, port, body);
}

void RouteExtractor::parse_stsid(int service, uint32_t sls_ip, int sls_port, const std::string& xml) {
    if (stsid_seen_[service] == xml) return;
    stsid_seen_[service] = xml;
    uint32_t rs_ip = sls_ip;
    int rs_port = sls_port;
    int64_t ls_tsi = -1;
    Flow* cur = nullptr;
    int nflows = 0;
    scan_tags(xml, [&](const std::string& name, const std::string& a, bool end) {
        if (name == "RS") {
            if (end) return;
            std::string ip = attr(a, "dIpAddr"), port = attr(a, "dport");
            rs_ip = ip.empty() ? sls_ip : parse_ip(ip);
            rs_port = port.empty() ? sls_port : atoi(port.c_str());
        } else if (name == "LS") {
            if (end) {
                ls_tsi = -1;
                cur = nullptr;
                return;
            }
            std::string t = attr(a, "tsi");
            if (t.empty()) return;
            ls_tsi = strtoll(t.c_str(), nullptr, 10);
            Flow& f = flows_[FlowId{rs_ip, rs_port, (uint32_t)ls_tsi}];
            f.service = service;
            f.sls = false;
            cur = &f;
            nflows++;
        } else if (name == "FDT-Instance" && !end && cur) {
            // A/331: afdt:fileTemplate (older drafts and some tools: FileTemplate)
            std::string t = attr(a, "fileTemplate");
            if (t.empty()) t = attr(a, "FileTemplate");
            if (!t.empty()) cur->tmpl = xml_unescape_min(t);
        } else if (name == "Payload" && !end && cur) {
            std::string cp = attr(a, "codePoint"), fid = attr(a, "formatId");
            if (!cp.empty()) cur->formats[atoi(cp.c_str())] = fid.empty() ? 1 : atoi(fid.c_str());
        } else if (name == "File" && !end && cur) {
            std::string loc = attr(a, "Content-Location"), toi = attr(a, "TOI");
            if (!loc.empty() && !toi.empty())
                cur->files[(uint32_t)strtoull(toi.c_str(), nullptr, 10)] = xml_unescape_min(loc);
        }
    });
    LOGI("ROUTE: service %s: S-TSID with %d LCT channel(s)", service_dir(service).c_str(), nflows);
    for (auto& kv : flows_)
        if (kv.second.service == service && !kv.second.sls)
            LOGV("ROUTE:   %s:%d tsi %u template '%s', %zu file(s)", ip_str(kv.first.ip).c_str(), kv.first.port,
                 kv.first.tsi, kv.second.tmpl.c_str(), kv.second.files.size());
}

}  // namespace a3
}  // namespace atscrx
