// SPDX-License-Identifier: GPL-3.0-or-later
// The tuner thread: Airspy (or a directory of recordings standing in for RF
// channels), standard detection and the ATSC 1.0 / 3.0 demodulators.
#pragma once

#include "atsc1.h"
#include "atsc3.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace atscrx {
class IqSource;
class Atsc1Receiver;
class Atsc3Receiver;
}  // namespace atscrx

namespace tv {

struct TunerConfig {
    double sample_rate = 10e6;
    int gain_mode = 0, gain = 16, lna = 10, mixer = 10, vga = 10;
    bool bias_tee = false;
    uint64_t serial = 0;
    // Virtual tuner: files named rf<N>.ts (MPEG-2 TS, replayed at 19.39 Mb/s),
    // rf<N>.cs16 / .cf32 (IQ at 10 MS/s, or rf<N>_6M.cs16 for 6 MS/s, demodulated)
    // or rf<N>.pcap (ATSC 3.0 IP replay). Missing files are dead channels.
    std::string virtual_dir;
};

struct SignalInfo {
    int rf = 0;
    double freq_hz = 0;
    int standard = 0;     // 0 detecting, 1 ATSC 1.0, 3 ATSC 3.0, -1 no signal
    bool locked = false;  // data flowing
    double snr_db = 0, cfo_hz = 0, ppm = 0, level_dbfs = -120;
    uint64_t packets = 0, errors = 0;
    double since_tune = 0;
    std::string detail, source;
    bool virtual_src = false;
};

// Everything the diagnostics window shows about the RF side (see Tuner::diag).
struct TunerDiag {
    SignalInfo sig;
    double sample_rate = 0, center_hz = 0;
    std::string gains;               // the gain settings in words
    std::vector<float> spectrum_db;  // averaged input power spectrum, dBFS per bin, lowest frequency first
    uint64_t spec_seq = 0;           // counts spectrum updates (about 10 a second)
    double peak = 0;                 // largest |I| or |Q| (full scale 1.0)
    double clip_pct = 0;             // share of samples within 2 % of full scale
    double dc_i = 0, dc_q = 0;       // mean of I and Q
    double rms_dbfs = -120;
    int demod = 0;                   // 1 or 3: a1 or a3 holds a snapshot
    atscrx::Atsc1Diag a1;
    atscrx::Atsc3Diag a3;
    atscrx::Atsc1Status st1;
    atscrx::Atsc3Status st3;
};

class Tuner {
public:
    Tuner();
    ~Tuner();
    // gen identifies the tune request the data belongs to
    std::function<void(int gen, const uint8_t* pkt188)> on_ts;
    std::function<void(int gen, const uint8_t* ip, size_t n)> on_ip;
    // a virtual-tuner recording reached its end and starts over
    std::function<void(int gen)> on_restart;

    bool start(const TunerConfig& c, std::string* err);
    void stop();
    bool running() const { return th_.joinable(); }
    // standard_hint: 0 = detect, 1 or 3
    int tune(int rf, int standard_hint);
    void set_gains(const TunerConfig& c);
    SignalInfo signal() const;
    // diagnostics: collect the spectrum and demodulator internals while on
    void set_diag(bool on) { diag_on_ = on; }
    bool diag_enabled() const { return diag_on_; }
    TunerDiag diag() const;
    int generation() const { return gen_.load(); }
    const TunerConfig& config() const { return cfg_; }

private:
    void run();
    void run_virtual_ts(int gen, const std::string& path);
    void run_virtual_pcap(int gen, const std::string& path);
    bool pending() const;

    TunerConfig cfg_;
    std::unique_ptr<atscrx::IqSource> src_;
    std::thread th_;
    std::atomic<bool> run_{false};
    std::atomic<int> gen_{0};
    mutable std::mutex m_;
    std::condition_variable cv_;
    int want_rf_ = 0, want_hint_ = 0, want_gen_ = 0;
    bool want_ = false;
    SignalInfo sig_;
    std::atomic<bool> diag_on_{false};
    TunerDiag diag_;  // guarded by m_ (sig is filled in diag())
};

}  // namespace tv
