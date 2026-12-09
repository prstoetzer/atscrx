// SPDX-License-Identifier: GPL-3.0-or-later
// ATSC 3.0 bootstrap (A/321): generation, detection and signalling decode.
#pragma once

#include "common.h"

namespace atscrx {
namespace a3 {

constexpr int kBsFft = 2048;
constexpr int kBsSym = 3072;            // samples per bootstrap symbol at 6.144 MS/s
constexpr double kBsRate = 6.144e6;

struct BootstrapInfo {
    int minor_version = 0;
    int ea_wake_up = 0;
    int min_time_to_next = 0;   // code (A/321 table 6.x)
    int system_bandwidth = 0;   // 0 = 6 MHz, 1 = 7 MHz, 2 = 8 MHz
    int bsr = 2;                // baseband sample rate coefficient
    int preamble_structure = 0;
    double t0 = 0;              // start (absolute sample index at the baseband rate)
    double cfo_hz = 0;
    double quality = 0;         // normalized correlation of the sync symbol
};

// Signalling bytes for symbols 1..3 (minor version 0 layout)
void bootstrap_signal_bytes(int ea, int mttn, int bw, int bsr, int ps, uint8_t sig[3]);
// 4 symbols at 6.144 MS/s (12288 samples), scaled like gr-atsc3
void bootstrap_generate(int minor_version, const uint8_t sig[3], std::vector<cf32>& out);
// Same waveform resampled to `rate` (13824 samples at 6.912 MS/s)
void bootstrap_generate_rate(int minor_version, const uint8_t sig[3], double rate, std::vector<cf32>& out);

// Streaming detector working on the baseband-rate sample stream.
class BootstrapDetector {
public:
    explicit BootstrapDetector(double rate);
    // Scan buf[from..to) (buf index = absolute - base); returns candidate start
    // positions (absolute) whose C/A autocorrelation structure matches.
    void scan(const cf32* buf, int64_t base, int64_t from, int64_t to, std::vector<int64_t>& cands);
    // Refine and decode a candidate. Needs ~ (bootstrap + 64) samples after it.
    // cfo_hint: expected carrier offset (Hz) when tracking; resolves the 3 kHz
    // ambiguity without a search. Without it, +-kIntCfoSearch subcarriers are tried.
    bool decode(const cf32* buf, int64_t base, int64_t nbuf, int64_t cand, BootstrapInfo& info,
                const double* cfo_hint = nullptr);
    static constexpr int kIntCfoSearch = 3;
    int length() const { return len_; }  // bootstrap length at this rate
    void reset_scan();

private:
    double rate_, r_;   // r_ = rate / 6.144 MHz
    int L_, W_, sym_, len_;
    std::vector<cf32> ref_[8];  // sync symbol reference per minor version (rate domain)
    std::vector<cf32> zc_;      // ZC sequence
    std::vector<uint8_t> pn_[8];
    // scan state
    int64_t last_ = -1;
    double best_m_ = 0;
    int64_t best_n_ = -1;
    int64_t hold_until_ = -1;
};

}  // namespace a3
}  // namespace atscrx
