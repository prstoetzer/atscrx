// SPDX-License-Identifier: GPL-3.0-or-later
// MPEG-2 TS helpers: PSI section reassembly, PAT/PMT and ATSC PSIP (VCT).
#pragma once

#include "common.h"

#include <functional>
#include <map>
#include <string>

namespace atscrx {

class SectionAssembler {
public:
    using Callback = std::function<void(uint16_t pid, const uint8_t* sec, size_t len)>;
    explicit SectionAssembler(Callback cb) : cb_(std::move(cb)) {}
    void push(const uint8_t* pkt);
    void watch(uint16_t pid) { bufs_[pid]; }
    bool watching(uint16_t pid) const { return bufs_.count(pid) != 0; }

private:
    struct Buf {
        std::vector<uint8_t> data;
        bool active = false;
        int cc = -1;
    };
    void consume(uint16_t pid, Buf& b);
    std::map<uint16_t, Buf> bufs_;
    Callback cb_;
};

struct VirtualChannel {
    int major = 0, minor = 0, program = 0, service_type = 0;
    bool hidden = false, access_controlled = false;
    std::string name;
};

class TsAnalyzer {
public:
    TsAnalyzer();
    void push(const uint8_t* pkt188);
    // Prints channel list once it is known (and again if it changes).
    std::function<void(const std::string&)> on_report;
    uint64_t packets() const { return pkts_; }
    uint64_t cc_errors() const { return cc_err_; }

private:
    void on_section(uint16_t pid, const uint8_t* s, size_t len);
    void report();
    SectionAssembler sa_;
    std::map<int, int> pmt_pids_;                      // program -> PMT PID
    std::map<int, std::vector<std::pair<int, int>>> streams_;  // program -> (type,pid)
    std::map<int, VirtualChannel> vct_;                // program -> channel
    std::string last_report_;
    uint64_t pkts_ = 0, cc_err_ = 0;
    int cc_[8192];
};

const char* stream_type_name(int t);

}  // namespace atscrx
