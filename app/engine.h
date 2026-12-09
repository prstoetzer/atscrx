// SPDX-License-Identifier: GPL-3.0-or-later
// TV engine: tuning, channel scan, PSIP/SLT channel discovery, the program
// guide, live streams for the player, recording and the recording schedule.
#pragma once

#include "a3feed.h"
#include "model.h"
#include "player.h"
#include "psip.h"
#include "tuner.h"

#include <atomic>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace tv {

struct ScanResult {
    int rf = 0, standard = 0, channels = 0;  // standard: 1, 3, or -1 no signal
    double snr = 0, level_dbfs = -120, freq_mhz = 0, seconds = 0;
    bool locked = false;
    std::string what;   // "ATSC 1.0", "no signal", "ATSC 3.0 bootstrap, no service list"...
    std::string names;  // the channels found
};

struct ScanState {
    bool active = false, done = false, cancelled = false;
    bool keep = false;       // keep channels on RF channels where nothing was found
    std::vector<int> rfs;    // RF channels to visit, in order
    size_t idx = 0;          // the one being scanned
    int first = 0, last = 0, rf = 0;
    double progress = 0, elapsed = 0;
    std::string status;
    std::vector<ScanResult> results;  // every RF channel visited
    std::vector<ScanResult> found;    // the ones with channels
    int total = 0, added = 0, removed = 0;
};

// One PID of the transport stream (ATSC 1.0, or TS carried in ATSC 3.0).
struct PidStat {
    int pid = 0;
    uint64_t packets = 0, cc_errors = 0, tei = 0;
    bool scrambled = false;
    double kbps = 0;
    std::string what;
};
// One UDP destination of the ATSC 3.0 IP traffic.
struct FlowStat {
    uint32_t ip = 0;
    int port = 0;
    uint64_t packets = 0, bytes = 0;
    double kbps = 0;
    std::string what;
};
// What the diagnostics window shows about the multiplex (see Engine::diag).
struct EngineDiag {
    int rf = 0, standard = 0;
    bool watching = false, inspecting = false;
    std::string channel;
    // transport stream
    std::vector<PidStat> pids;
    uint64_t ts_packets = 0;
    double ts_mbps = 0;
    int tsid = -1, eit_tables = 0;
    bool have_pat = false, have_vct = false;
    int64_t stt = 0;
    std::vector<VChannel> vchannels;
    std::map<int, ProgramInfo> programs;
    // ATSC 3.0 IP
    std::vector<FlowStat> flows;
    uint64_t ip_packets = 0;
    double ip_mbps = 0;
    std::vector<atscrx::a3::Service> services;
    atscrx::a3::LlsInfo lls;            // LLS tables seen (signed / plain), SLT documents
    uint64_t ip_fragments = 0, ip_reassembled = 0;
    bool have_feed = false;
    FeedDiag feed;
};

struct RecState {
    bool active = false;
    std::string path, title, channel;
    uint64_t bytes = 0;
    double started = 0;
    int schedule_id = 0;
};

class Engine {
public:
    Engine(Settings& s, ChannelList& cl, Guide& g, Schedule& sch);
    ~Engine();
    bool start(std::string* err);
    bool restart(std::string* err);  // after tuner settings changed
    void apply_gains();
    bool tuner_running() const { return tuner_.running(); }

    // watching
    // false (with a reason) if the channel cannot be tuned now (recording elsewhere)
    bool watch(const Channel& ch, std::string* why = nullptr);
    void stop_watching();
    bool watching() const;
    Channel current() const;
    // a new live stream for the player (once per watch)
    bool take_stream(std::shared_ptr<LiveStream>& video, std::vector<ExtAudio>& audio);
    std::string waiting_reason() const;  // why nothing plays yet ("" when it should)
    double tuned_for() const;            // seconds since the last tune

    SignalInfo signal() const { return tuner_.signal(); }
    // diagnostics
    void set_diag(bool on) { tuner_.set_diag(on); }
    TunerDiag tuner_diag() const { return tuner_.diag(); }
    EngineDiag diag() const;
    double mux_mbps() const;  // transport stream or IP rate of the tuned multiplex
    const TunerConfig& tuner_cfg() const { return tuner_.config(); }
    // tune an RF channel with nothing to play (to look at it); watch() ends it
    bool inspect_rf(int rf, std::string* why = nullptr);
    bool inspecting() const;
    std::vector<VChannel> mux_channels() const { return psip_.channels(); }
    std::map<int, ProgramInfo> mux_programs() const { return psip_.programs(); }
    bool a3_audio_undecodable() const;  // only AC-4 audio, which FFmpeg cannot decode
    std::string a3_audio_codec() const;

    // scan
    void start_scan(int first, int last);
    // scan these RF channels; keep: leave channels on RF channels where nothing is found
    void start_scan(const std::vector<int>& rfs, bool keep);
    void cancel_scan();
    ScanState scan_state() const;

    // recording
    bool start_recording(const std::string& title, int schedule_id, std::string* err);
    void stop_recording();
    RecState recording() const;

    // call regularly from the UI thread (~10 Hz)
    void tick();
    // messages for the UI (toasts)
    std::vector<std::string> take_messages();

private:
    void on_ts(int gen, const uint8_t* pkt);
    void on_ip(int gen, const uint8_t* ip, size_t n);
    void tune_to(const Channel& ch);
    void update_channels_from_mux();
    void scan_step();
    void schedule_step();
    void post(const std::string& m);
    std::vector<Channel> channels_from_mux(int rf) const;

    Settings& set_;
    ChannelList& cl_;
    Guide& guide_;
    Schedule& sched_;
    Tuner tuner_;
    PsipDb psip_;

    mutable std::mutex m_;  // guards everything below that the tuner threads touch
    int gen_ = -1;          // tune generation the data must belong to
    int tuned_rf_ = 0, tuned_std_ = 0;
    double tune_time_ = 0;
    bool have_ch_ = false;
    Channel ch_;
    ProgramFilter filter_;
    std::shared_ptr<LiveStream> live_;
    bool live_started_ = false, live_handed_ = false;
    std::unique_ptr<A3Feed> a3_;
    std::map<int, atscrx::a3::Service> a3_services_;
    uint64_t a3_services_ver_ = 0;
    std::unique_ptr<atscrx::a3::IpHandler> iph_;
    // recording
    ProgramFilter rec_filter_;
    bool rec_started_ = false;
    FILE* rec_fp_ = nullptr;
    FILE* rec_fp2_ = nullptr;  // ATSC 3.0 audio, as broadcast
    FILE* rec_fp3_ = nullptr;  // ATSC 3.0 AC-4 audio, decoded (FLAC in Matroska)
    std::string rec_path3_;
    RecState rec_;
    // diagnostics counters (m_)
    struct PidCount {
        uint64_t packets = 0, cc_errors = 0, tei = 0, last_packets = 0;
        int last_cc = -1;
        bool scrambled = false;
        double kbps = 0;
    };
    std::vector<PidCount> pidc_;
    struct FlowCount {
        uint64_t packets = 0, bytes = 0, last_bytes = 0;
        double kbps = 0;
    };
    std::map<uint64_t, FlowCount> flowc_;  // (ip << 16) | port
    std::map<uint64_t, int> frag_port_;    // (dst ip << 16) | IP id -> UDP port of a fragmented datagram
    uint64_t ts_packets_ = 0, ip_packets_ = 0, ip_bytes_ = 0, last_ts_ = 0, last_ip_bytes_ = 0;
    double ts_mbps_ = 0, ip_mbps_ = 0, rates_t_ = 0;
    bool inspect_ = false;
    void reset_counters();
    void update_rates();
    // scan
    ScanState scan_;
    std::vector<std::string> scan_before_;  // channel keys before the scan
    double scan_start_t_ = 0;
    void scan_finish(const char* status);
    double scan_t0_ = 0;
    std::vector<Channel> scan_found_;
    std::string resume_key_;
    // housekeeping
    uint64_t psip_seen_ver_ = 0, a3_seen_ver_ = 0;
    double last_guide_save_ = 0, last_guide_merge_ = 0;
    std::vector<std::string> msgs_;
};

}  // namespace tv
