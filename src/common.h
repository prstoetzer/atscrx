// atscrx - ATSC 1.0 / 3.0 receiver for the Airspy Mini
// Copyright (C) 2026  Paul Stoetzer N8HM and contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using cf32 = std::complex<float>;

namespace atscrx {

constexpr double kPi = 3.14159265358979323846;
constexpr double kTwoPi = 2.0 * kPi;

// ---- logging -------------------------------------------------------------
// 0 = errors/warnings, 1 = info (default), 2 = verbose, 3 = debug
extern int g_verbose;
void log_msg(int level, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
#define LOGE(...) ::atscrx::log_msg(0, __VA_ARGS__)
#define LOGI(...) ::atscrx::log_msg(1, __VA_ARGS__)
#define LOGV(...) ::atscrx::log_msg(2, __VA_ARGS__)
#define LOGD(...) ::atscrx::log_msg(3, __VA_ARGS__)
// A second destination for log lines (the app's log window): lines up to
// level g_log_capture go to the hook, formatted and without the final
// newline, whatever g_verbose is. The hook is called with the log lock held.
using LogHook = void (*)(int level, const char* text);
void set_log_hook(LogHook h);
extern std::atomic<int> g_log_capture;

double now_seconds();

// Set by SIGINT/SIGTERM handler
extern std::atomic<bool> g_stop;

// ---- small helpers -------------------------------------------------------
inline float sqr(float x) { return x * x; }
inline double db10(double x) { return 10.0 * std::log10(x > 1e-30 ? x : 1e-30); }

// Fast sine/cosine for 32-bit fixed-point phase (2^32 == one full cycle).
class SinCosTable {
public:
    static constexpr int kBits = 14;
    static constexpr int kSize = 1 << kBits;
    SinCosTable();
    inline void sincos(uint32_t phase, float& s, float& c) const {
        uint32_t i = phase >> (32 - kBits);
        s = tab_[i];
        c = tab_[(i + kSize / 4) & (kSize - 1)];
    }
    inline cf32 expj(uint32_t phase) const {
        float s, c;
        sincos(phase, s, c);
        return cf32(c, s);
    }

private:
    float tab_[kSize];
};
extern const SinCosTable g_sincos;

inline uint32_t rad_to_phase(double rad) {
    double cyc = rad / kTwoPi;
    cyc -= std::floor(cyc);
    return (uint32_t)(int64_t)(cyc * 4294967296.0);
}
inline int32_t rad_to_dphase(double rad) {
    // signed phase increment; |rad| must be < pi
    return (int32_t)(int64_t)std::llround(rad / kTwoPi * 4294967296.0);
}
inline double phase_to_rad(int32_t p) { return (double)p * (kTwoPi / 4294967296.0); }

// Bit helpers for MSB-first bit streams
inline uint32_t get_bits(const uint8_t* bits, int& pos, int n) {
    uint32_t v = 0;
    for (int i = 0; i < n; i++) v = (v << 1) | (bits[pos++] & 1);
    return v;
}
inline uint64_t get_bits64(const uint8_t* bits, int& pos, int n) {
    uint64_t v = 0;
    for (int i = 0; i < n; i++) v = (v << 1) | (bits[pos++] & 1);
    return v;
}

// Byte-oriented MSB-first bit reader
class BitReader {
public:
    BitReader(const uint8_t* p, size_t nbytes) : p_(p), n_(nbytes * 8) {}
    uint32_t read(int nbits) {
        uint32_t v = 0;
        for (int i = 0; i < nbits; i++) {
            if (pos_ >= n_) { overrun_ = true; v <<= 1; continue; }
            v = (v << 1) | ((p_[pos_ >> 3] >> (7 - (pos_ & 7))) & 1);
            pos_++;
        }
        return v;
    }
    void skip(int nbits) { pos_ += nbits; if (pos_ > n_) overrun_ = true; }
    size_t pos() const { return pos_; }
    size_t left() const { return pos_ < n_ ? n_ - pos_ : 0; }
    bool overrun() const { return overrun_; }

private:
    const uint8_t* p_;
    size_t n_;
    size_t pos_ = 0;
    bool overrun_ = false;
};

// CRC-32/MPEG-2 (poly 0x04C11DB7, init 0xFFFFFFFF, no reflection, no xorout)
uint32_t crc32_mpeg(const uint8_t* data, size_t len, uint32_t crc = 0xFFFFFFFFu);

}  // namespace atscrx
