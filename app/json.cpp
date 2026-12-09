// SPDX-License-Identifier: GPL-3.0-or-later
#include "json.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace tv {

static const Json kNull;

const Json& Json::operator[](const std::string& k) const {
    if (t_ != Object) return kNull;
    auto it = o_.find(k);
    return it == o_.end() ? kNull : it->second;
}

Json& Json::operator[](const std::string& k) {
    if (t_ != Object) *this = object();
    return o_[k];
}

const Json& Json::operator[](size_t i) const { return t_ == Array && i < a_.size() ? a_[i] : kNull; }

static void escape(std::string& o, const std::string& s) {
    o += '"';
    for (unsigned char c : s) {
        switch (c) {
            case '"': o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            default:
                if (c < 0x20) {
                    char b[8];
                    snprintf(b, sizeof b, "\\u%04x", c);
                    o += b;
                } else {
                    o += (char)c;
                }
        }
    }
    o += '"';
}

void Json::dump_to(std::string& o, int indent, int level) const {
    auto nl = [&](int lv) {
        if (indent < 0) return;
        o += '\n';
        o.append((size_t)(indent * lv), ' ');
    };
    switch (t_) {
        case Null: o += "null"; break;
        case Bool: o += b_ ? "true" : "false"; break;
        case Number: {
            char b[40];
            if (std::isfinite(n_) && n_ == std::floor(n_) && std::fabs(n_) < 9e15) snprintf(b, sizeof b, "%.0f", n_);
            else if (std::isfinite(n_)) snprintf(b, sizeof b, "%.9g", n_);
            else snprintf(b, sizeof b, "0");
            o += b;
            break;
        }
        case String: escape(o, s_); break;
        case Array:
            if (a_.empty()) {
                o += "[]";
                break;
            }
            o += '[';
            for (size_t i = 0; i < a_.size(); i++) {
                if (i) o += ',';
                nl(level + 1);
                a_[i].dump_to(o, indent, level + 1);
            }
            nl(level);
            o += ']';
            break;
        case Object: {
            if (o_.empty()) {
                o += "{}";
                break;
            }
            o += '{';
            bool first = true;
            for (auto& kv : o_) {
                if (!first) o += ',';
                first = false;
                nl(level + 1);
                escape(o, kv.first);
                o += indent < 0 ? ":" : ": ";
                kv.second.dump_to(o, indent, level + 1);
            }
            nl(level);
            o += '}';
            break;
        }
    }
}

std::string Json::dump(int indent) const {
    std::string o;
    dump_to(o, indent, 0);
    return o;
}

namespace {
struct Parser {
    const char* p;
    const char* end;
    std::string err;
    void ws() {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
    }
    bool fail(const char* m) {
        if (err.empty()) err = m;
        return false;
    }
    static void utf8(std::string& o, uint32_t c) {
        if (c < 0x80) o += (char)c;
        else if (c < 0x800) {
            o += (char)(0xC0 | (c >> 6));
            o += (char)(0x80 | (c & 0x3F));
        } else if (c < 0x10000) {
            o += (char)(0xE0 | (c >> 12));
            o += (char)(0x80 | ((c >> 6) & 0x3F));
            o += (char)(0x80 | (c & 0x3F));
        } else {
            o += (char)(0xF0 | (c >> 18));
            o += (char)(0x80 | ((c >> 12) & 0x3F));
            o += (char)(0x80 | ((c >> 6) & 0x3F));
            o += (char)(0x80 | (c & 0x3F));
        }
    }
    bool string(std::string& o) {
        if (p >= end || *p != '"') return fail("expected string");
        p++;
        while (p < end && *p != '"') {
            if (*p == '\\') {
                p++;
                if (p >= end) return fail("bad escape");
                char c = *p++;
                switch (c) {
                    case 'n': o += '\n'; break;
                    case 't': o += '\t'; break;
                    case 'r': o += '\r'; break;
                    case 'b': o += '\b'; break;
                    case 'f': o += '\f'; break;
                    case 'u': {
                        if (end - p < 4) return fail("bad \\u");
                        uint32_t cp = (uint32_t)strtoul(std::string(p, 4).c_str(), nullptr, 16);
                        p += 4;
                        if (cp >= 0xD800 && cp < 0xDC00 && end - p >= 6 && p[0] == '\\' && p[1] == 'u') {
                            uint32_t lo = (uint32_t)strtoul(std::string(p + 2, 4).c_str(), nullptr, 16);
                            if (lo >= 0xDC00 && lo < 0xE000) {
                                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                                p += 6;
                            }
                        }
                        utf8(o, cp);
                        break;
                    }
                    default: o += c;
                }
            } else {
                o += *p++;
            }
        }
        if (p >= end) return fail("unterminated string");
        p++;
        return true;
    }
    bool value(Json& v, int depth) {
        if (depth > 64) return fail("too deep");
        ws();
        if (p >= end) return fail("unexpected end");
        char c = *p;
        if (c == '{') {
            p++;
            v = Json::object();
            ws();
            if (p < end && *p == '}') {
                p++;
                return true;
            }
            while (true) {
                ws();
                std::string k;
                if (!string(k)) return false;
                ws();
                if (p >= end || *p != ':') return fail("expected :");
                p++;
                Json x;
                if (!value(x, depth + 1)) return false;
                v[k] = x;
                ws();
                if (p < end && *p == ',') {
                    p++;
                    continue;
                }
                if (p < end && *p == '}') {
                    p++;
                    return true;
                }
                return fail("expected , or }");
            }
        }
        if (c == '[') {
            p++;
            v = Json::array();
            ws();
            if (p < end && *p == ']') {
                p++;
                return true;
            }
            while (true) {
                Json x;
                if (!value(x, depth + 1)) return false;
                v.push(x);
                ws();
                if (p < end && *p == ',') {
                    p++;
                    continue;
                }
                if (p < end && *p == ']') {
                    p++;
                    return true;
                }
                return fail("expected , or ]");
            }
        }
        if (c == '"') {
            std::string s;
            if (!string(s)) return false;
            v = Json(s);
            return true;
        }
        if (end - p >= 4 && !strncmp(p, "true", 4)) {
            p += 4;
            v = Json(true);
            return true;
        }
        if (end - p >= 5 && !strncmp(p, "false", 5)) {
            p += 5;
            v = Json(false);
            return true;
        }
        if (end - p >= 4 && !strncmp(p, "null", 4)) {
            p += 4;
            v = Json();
            return true;
        }
        char* e = nullptr;
        std::string num(p, (size_t)std::min<ptrdiff_t>(end - p, 64));
        double d = strtod(num.c_str(), &e);
        if (e == num.c_str()) return fail("bad value");
        p += e - num.c_str();
        v = Json(d);
        return true;
    }
};
}  // namespace

bool Json::parse(const std::string& text, Json& out, std::string* err) {
    Parser ps{text.data(), text.data() + text.size(), {}};
    Json v;
    bool ok = ps.value(v, 0);
    if (ok) {
        ps.ws();
        if (ps.p != ps.end) ok = ps.fail("trailing data");
    }
    if (ok) out = v;
    if (err) *err = ps.err;
    return ok;
}

bool load_json_file(const std::string& path, Json& out) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    std::string s;
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, n);
    fclose(f);
    std::string err;
    if (!Json::parse(s, out, &err)) {
        fprintf(stderr, "%s: %s\n", path.c_str(), err.c_str());
        return false;
    }
    return true;
}

bool save_json_file(const std::string& path, const Json& j) {
    std::string tmp = path + ".tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) return false;
    std::string s = j.dump(1);
    s += '\n';
    bool ok = fwrite(s.data(), 1, s.size(), f) == s.size();
    ok = (fclose(f) == 0) && ok;
    if (!ok) {
        remove(tmp.c_str());
        return false;
    }
    return rename(tmp.c_str(), path.c_str()) == 0;
}

}  // namespace tv
