// SPDX-License-Identifier: GPL-3.0-or-later
// Tiny XML helpers for broadcast signalling (SLT, S-TSID, MPD): a tag scanner
// that ignores namespaces and an attribute lookup. Not a validating parser.
#pragma once

#include <cctype>
#include <string>

namespace atscrx {

// minimal XML tag scanner: calls f(local-name, attribute text, is_end_tag)
template <class F>
inline void scan_tags(const std::string& x, F f) {
    size_t p = 0;
    while ((p = x.find('<', p)) != std::string::npos) {
        size_t q = x.find('>', p);
        if (q == std::string::npos) break;
        if (x[p + 1] == '?' || x[p + 1] == '!') {
            p = q + 1;
            continue;
        }
        bool end = x[p + 1] == '/';
        size_t s = p + (end ? 2 : 1);
        size_t e = s;
        while (e < q && !isspace((unsigned char)x[e]) && x[e] != '/' && x[e] != '>') e++;
        std::string name = x.substr(s, e - s);
        size_t colon = name.find(':');
        if (colon != std::string::npos) name = name.substr(colon + 1);
        bool selfclose = q > p && x[q - 1] == '/';
        f(name, x.substr(e, q - e), end);
        if (selfclose && !end) f(name, std::string(), true);
        p = q + 1;
    }
}

inline std::string attr(const std::string& a, const char* name) {
    // matches name="..." or prefix:name="..."
    const std::string key = std::string(name) + "=";
    size_t p = 0;
    while ((p = a.find(key, p)) != std::string::npos) {
        bool boundary = p == 0 || isspace((unsigned char)a[p - 1]) || a[p - 1] == ':';
        size_t v = p + key.size();
        if (boundary && v < a.size() && (a[v] == '"' || a[v] == '\'')) {
            char qc = a[v];
            size_t e = a.find(qc, v + 1);
            if (e != std::string::npos) return a.substr(v + 1, e - v - 1);
        }
        p += key.size();
    }
    return "";
}


}  // namespace atscrx
