// SPDX-License-Identifier: GPL-3.0-or-later
// MPEG-2 PSI and ATSC PSIP (A/65) for one multiplex: PAT, PMT, MGT, TVCT/CVCT,
// EIT, ETT and STT. Feed every TS packet of the tuned RF channel; read
// snapshots from the UI thread.
#pragma once

#include "ts.h"

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace tv {

struct EsInfo {
    int pid = 0, type = 0;
    std::string lang;
};

struct ProgramInfo {
    int number = 0, pmt_pid = 0, pcr_pid = 0;
    std::vector<EsInfo> es;
    bool encrypted = false;
};

struct VChannel {
    int major = 0, minor = 0, program = 0, source_id = 0, service_type = 0, tsid = 0;
    bool hidden = false, hide_guide = false, access_controlled = false;
    std::string name, long_name;
    std::map<int, std::string> pid_lang;  // from the service location descriptor
};

struct Event {
    int source_id = 0, event_id = 0;
    int64_t start = 0;  // Unix time (UTC)
    int duration = 0;   // seconds
    std::string title, desc, rating, genre;
    bool cc = false;
    int64_t end() const { return start + duration; }
};

class PsipDb {
public:
    PsipDb();
    void reset();
    void push(const uint8_t* pkt);  // every packet of the multiplex

    std::vector<VChannel> channels() const;
    std::map<int, ProgramInfo> programs() const;
    std::vector<Event> events(int source_id) const;
    std::map<int, std::vector<Event>> all_events() const;
    std::string channel_desc(int source_id) const;
    int64_t broadcast_time() const;  // STT time now (0 if unknown)
    int tsid() const;
    bool have_vct() const;
    bool have_pat() const;
    int eit_tables_seen() const;  // number of EIT-k tables (PIDs) received
    uint64_t version() const;     // changes whenever anything changes

private:
    void on_section(uint16_t pid, const uint8_t* s, size_t n);
    void parse_pat(const uint8_t* s, size_t n);
    void parse_pmt(const uint8_t* s, size_t n);
    void parse_mgt(const uint8_t* s, size_t n);
    void parse_vct(const uint8_t* s, size_t n);
    void parse_eit(uint16_t pid, const uint8_t* s, size_t n);
    void parse_ett(const uint8_t* s, size_t n);
    void parse_stt(const uint8_t* s, size_t n);
    int64_t gps_to_unix(uint32_t gps) const { return (int64_t)gps + 315964800 - gps_utc_offset_; }

    mutable std::mutex m_;
    atscrx::SectionAssembler sa_;
    std::map<int, int> pat_;  // program -> PMT PID
    std::map<int, ProgramInfo> pmt_;
    std::map<int, VChannel> vct_;  // key: major * 1000 + minor
    std::map<int, std::map<int64_t, Event>> events_;  // source -> start -> event
    std::map<uint32_t, std::string> ett_;             // ETM id -> text
    std::set<int> eit_pids_, ett_pids_, seen_eit_pids_;
    std::map<uint64_t, int> sec_version_;  // dedup of repeated sections
    int gps_utc_offset_ = 18;
    int64_t stt_unix_ = 0;   // broadcast time at stt_wall_
    double stt_wall_ = 0;
    int tsid_ = -1;
    bool have_vct_ = false, have_pat_ = false;
    uint64_t version_ = 0;
};

// Decode an ATSC multiple string structure (A/65 6.10); prefers English.
std::string mss_text(const uint8_t* p, size_t n, bool* compressed = nullptr);

// Single-program transport stream for the player / recorder: synthesised PAT,
// the program's PMT and its elementary streams.
class ProgramFilter {
public:
    void set_program(int program);
    int program() const { return program_; }
    bool ready() const { return pmt_pid_ > 0 && !pids_.empty(); }
    // returns true if the packet belongs to the output (written to out)
    bool push(const uint8_t* pkt, uint8_t* out);

private:
    void on_section(uint16_t pid, const uint8_t* s, size_t n);
    int program_ = -1, pmt_pid_ = -1;
    std::set<int> pids_;
    std::map<int, int> pat_;
    atscrx::SectionAssembler* sa_ = nullptr;
    std::unique_ptr<atscrx::SectionAssembler> sa_own_;
    uint8_t pat_cc_ = 0;
};

}  // namespace tv
