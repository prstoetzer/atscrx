// SPDX-License-Identifier: GPL-3.0-or-later
// Minimal PNG writer (RGBA, zlib) for screenshots.
#pragma once

#include <zlib.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace tv {

inline bool write_png(const std::string& path, int w, int h, const uint8_t* rgba, bool flip_y) {
    std::vector<uint8_t> raw;
    raw.reserve((size_t)h * (w * 4 + 1));
    for (int y = 0; y < h; y++) {
        const int sy = flip_y ? h - 1 - y : y;
        raw.push_back(0);  // filter: none
        raw.insert(raw.end(), rgba + (size_t)sy * w * 4, rgba + (size_t)(sy + 1) * w * 4);
    }
    uLongf zn = compressBound((uLong)raw.size());
    std::vector<uint8_t> z(zn);
    if (compress2(z.data(), &zn, raw.data(), (uLong)raw.size(), 6) != Z_OK) return false;
    z.resize(zn);
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return false;
    auto be32 = [](uint8_t* p, uint32_t v) {
        p[0] = (uint8_t)(v >> 24);
        p[1] = (uint8_t)(v >> 16);
        p[2] = (uint8_t)(v >> 8);
        p[3] = (uint8_t)v;
    };
    auto chunk = [&](const char* type, const uint8_t* d, size_t n) {
        uint8_t hdr[8];
        be32(hdr, (uint32_t)n);
        memcpy(hdr + 4, type, 4);
        fwrite(hdr, 1, 8, f);
        if (n) fwrite(d, 1, n, f);
        uLong crc = crc32(0, hdr + 4, 4);
        if (n) crc = crc32(crc, d, (uInt)n);
        uint8_t c[4];
        be32(c, (uint32_t)crc);
        fwrite(c, 1, 4, f);
    };
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
    fwrite(sig, 1, 8, f);
    uint8_t ihdr[13];
    be32(ihdr, (uint32_t)w);
    be32(ihdr + 4, (uint32_t)h);
    ihdr[8] = 8;   // bit depth
    ihdr[9] = 6;   // RGBA
    ihdr[10] = 0;
    ihdr[11] = 0;
    ihdr[12] = 0;
    chunk("IHDR", ihdr, 13);
    chunk("IDAT", z.data(), z.size());
    chunk("IEND", nullptr, 0);
    fclose(f);
    return true;
}

}  // namespace tv
