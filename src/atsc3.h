// SPDX-License-Identifier: GPL-3.0-or-later
// ATSC 3.0 (A/321 bootstrap, A/322 physical layer, A/330 ALP) receiver.
#pragma once

#include "atsc3_alp.h"
#include "atsc3_l1.h"
#include "common.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace atscrx {

struct Atsc3Options {
    std::string pcap_path;        // write decoded IP packets here
    std::string udp_out;          // re-send UDP payloads to this host
    std::vector<int> plp_filter;  // empty = all PLPs
    std::string route_dir;        // write ROUTE objects (SLS, DASH segments) here
    int ldpc_max_iter = 30;
    int threads = 0;              // LDPC worker threads (0 = auto)
    float ce_alpha = 0.3f;        // channel estimate time smoothing (1 = none)
    bool ce_wiener = true;        // Wiener frequency interpolation (else linear)
    bool own_ip = true;           // parse LLS / ROUTE here (false: the caller does, via on_ip_packet)
};

struct Atsc3PlpStatus {
    int id = 0, mod = 0, cod = 0;
    uint64_t blocks = 0, blocks_ok = 0, ip = 0, ts = 0;
};

struct Atsc3Status {
    bool bootstrap_found = false;  // at least one frame start seen
    uint64_t frames = 0, l1_fail = 0;
    double snr_db = 0, cfo_hz = 0, clock_ppm = 0;
    std::vector<Atsc3PlpStatus> plps;
};

// What the diagnostics window shows (filled only while set_diag(true)).
struct Atsc3PlpDiag {
    int id = 0, layer = 0, mod = 0, cod = 0, fec_type = 0, ti_mode = 0, size = 0, lls = 0;
    uint64_t blocks = 0, blocks_ok = 0, ip = 0, ts = 0, iters = 0, bch_fixed = 0;
    double mer_db = 0;        // equalised cells against the nearest constellation point
    std::vector<cf32> cells;  // a sample of equalised cells (the constellation)
    std::vector<cf32> ideal;  // the constellation's points
    a3::LinkStats link;       // baseband packet / ALP counters
    std::vector<a3::LmtEntry> lmt;
    int lmt_version = -1;
    // LDM: enhanced layer decoded after cancelling the core PLP ldm_core
    int ldm_core = -1, ldm_enh = -1;
    double ldm_db = 0;                        // injection level (enhanced below core)
    uint64_t ldm_cancelled = 0, ldm_sliced = 0;  // cells cancelled with decoded / sliced core decisions
    bool unsupported = false;                 // signalled but not decoded (reason in note)
    std::string note;
};
struct Atsc3Diag {
    bool valid = false;
    // bootstrap (A/321)
    int bs_minor = 0, bs_ea_wake = 0, bs_bw = 0, bs_bsr = 0, bs_ps = 0, bs_mttn = 0;
    double bs_quality = 0, baseband_rate = 0;
    // preamble structure signalled by the bootstrap
    int pre_fft = 0, pre_gi = 0, pre_dx = 0, pre_l1b_mode = 0;
    a3::L1Basic l1b;
    a3::L1Detail l1d;
    std::string l1_text;
    std::vector<Atsc3PlpDiag> plps;
    double frame_rate = 0;    // frames per second
    // channel estimate of a recent data symbol: |H|^2 in dB across the occupied
    // carriers (averaged into at most 1024 bins) and the delay profile
    // (|h(t)|^2 relative to the strongest path, from delay_t0_us in steps of delay_dt_us)
    std::vector<float> chan_db;
    int chan_carriers = 0;
    double carrier_spacing_hz = 0;
    std::vector<float> delay_db;
    double delay_t0_us = 0, delay_dt_us = 0, guard_us = 0;
};

class Atsc3Receiver {
public:
    Atsc3Receiver(double sample_rate, const Atsc3Options& opt);
    ~Atsc3Receiver();
    void process(const cf32* in, size_t n);
    void finish();
    std::string status_line() const;
    Atsc3Status status() const;
    void set_diag(bool on);
    Atsc3Diag diag() const;
    // MPEG-2 TS packets carried in ALP (packet_type 7)
    std::function<void(const uint8_t* pkt188)> on_ts_packet;
    // every decoded IPv4 datagram (called from the FEC worker threads, serialised)
    std::function<void(const uint8_t* ip, size_t len)> on_ip_packet;

private:
    struct Impl;
    std::unique_ptr<Impl> d_;
};

}  // namespace atscrx
