// SPDX-License-Identifier: GPL-3.0-or-later
#include "common.h"

#include <mutex>

namespace atscrx {

int g_verbose = 1;
std::atomic<bool> g_stop{false};

static std::mutex g_log_mutex;
static std::atomic<LogHook> g_log_hook{nullptr};
std::atomic<int> g_log_capture{-1};

void set_log_hook(LogHook h) { g_log_hook = h; }

void log_msg(int level, const char* fmt, ...) {
    const LogHook hook = g_log_hook.load();
    const bool to_hook = hook && level <= g_log_capture.load();
    if (level > g_verbose && !to_hook) return;
    char small[512];
    std::string big;
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(small, sizeof small, fmt, ap);
    const char* text = small;
    if (n >= (int)sizeof small) {
        big.resize((size_t)n + 1);
        vsnprintf(&big[0], big.size(), fmt, ap2);
        big.resize((size_t)n);
        text = big.c_str();
    }
    va_end(ap2);
    va_end(ap);
    if (n < 0) return;
    size_t len = strlen(text);
    while (len > 0 && text[len - 1] == '\n') len--;
    std::lock_guard<std::mutex> lk(g_log_mutex);
    if (level <= g_verbose) {
        fwrite(text, 1, len, stderr);
        fputc('\n', stderr);
        fflush(stderr);
    }
    if (to_hook) {
        std::string line(text, len);
        hook(level, line.c_str());
    }
}

double now_seconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

SinCosTable::SinCosTable() {
    for (int i = 0; i < kSize; i++) tab_[i] = (float)std::sin(kTwoPi * (i + 0.5) / kSize);
}
const SinCosTable g_sincos;

static uint32_t g_crc_table[256];
static bool g_crc_init = [] {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i << 24;
        for (int k = 0; k < 8; k++) c = (c & 0x80000000u) ? (c << 1) ^ 0x04C11DB7u : (c << 1);
        g_crc_table[i] = c;
    }
    return true;
}();

uint32_t crc32_mpeg(const uint8_t* data, size_t len, uint32_t crc) {
    (void)g_crc_init;
    for (size_t i = 0; i < len; i++) crc = (crc << 8) ^ g_crc_table[((crc >> 24) ^ data[i]) & 0xFF];
    return crc;
}

}  // namespace atscrx
