// SPDX-License-Identifier: GPL-3.0-or-later
// ATSC 1.0 (A/53, 8-VSB) receiver: complex baseband in, MPEG-2 TS packets out.
#pragma once

#include "common.h"

#include <functional>
#include <memory>

namespace atscrx {

struct Atsc1Options {
    double pilot_search_hz = 150e3;  // +/- search window around the nominal pilot
    double pll_bw_hz = 400.0;        // carrier (pilot) PLL loop bandwidth
    int ffe_taps = 64;               // feed-forward equalizer taps (T-spaced)
    int ffe_pre = 20;                // of which pre-cursor taps
    int dfe_taps = 128;              // decision-feedback taps (0 disables the DFE)
    float mu_train = 0.1f;           // normalized LMS step during training symbols
    float mu_dd = 0.06f;             // normalized LMS step in decision-directed mode
    int dd_update_every = 1;         // adapt every Nth data symbol (CPU saver)
};

struct Atsc1Status {
    bool pilot_locked = false, seg_locked = false, field_locked = false;
    double pilot_offset_hz = 0;      // pilot frequency error vs. nominal
    double symbol_rate_ppm = 0;      // receiver clock error vs. transmitter symbol clock
    double snr_db = 0;               // equalizer output SNR
    uint64_t packets = 0, corrected = 0, uncorrectable = 0;
};

// What the diagnostics window shows (filled only while set_diag(true)).
struct Atsc1Diag {
    bool valid = false;
    // equalizer: FFE taps (ffe[ffe_main] is the cursor; tap k looks at the
    // input k - ffe_main symbols from the current one) and DFE taps (dfe[k]
    // weighs the decision dfe.size() - k symbols ago)
    std::vector<float> ffe, dfe;
    int ffe_main = 0;
    std::vector<float> symbols;   // recent equalizer outputs (data symbols; levels -7..+7)
    float mse_train = 0, mse_dd = 0;
    float dc = 0;                 // pilot DC after normalisation (nominally 1.25)
    double pilot_db = -99;        // pilot power relative to the whole signal
    uint64_t segments = 0, fields = 0, seg_losses = 0, field_losses = 0;
    uint64_t rs_packets_fixed = 0;  // packets that needed (and got) corrections
};

class Atsc1Receiver {
public:
    // tei = transport_error_indicator was set because RS decoding failed
    using PacketCallback = std::function<void(const uint8_t* pkt188, bool tei)>;
    Atsc1Receiver(double sample_rate, const Atsc1Options& opt, PacketCallback cb);
    ~Atsc1Receiver();
    void process(const cf32* in, size_t n);
    void finish();  // drain the pipeline (call at end of input)
    Atsc1Status status() const;
    void set_diag(bool on);
    Atsc1Diag diag() const;

private:
    struct Impl;
    std::unique_ptr<Impl> d_;
};

// Detects an ATSC 1.0 pilot in a block of samples (for auto-detection).
// Returns the pilot-to-noise-floor ratio in dB (and its offset in Hz).
double atsc1_pilot_score(const cf32* x, size_t n, double fs, double* offset_hz = nullptr);

constexpr double kAtsc1SymbolRate = 4.5e6 / 286.0 * 684.0;  // 10.762237762 MBd

}  // namespace atscrx
