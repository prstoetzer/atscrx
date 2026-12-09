// SPDX-License-Identifier: GPL-3.0-or-later
// ATSC 3.0 link layer: baseband packet headers (A/322 5.2), ALP (A/330)
// reassembly, IPv4/UDP handling (with fragment reassembly), LLS tables
// (A/331 6: SLT, SystemTime, SignedMultiTable, ...), pcap output.
#pragma once

#include "common.h"

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace atscrx {
namespace a3 {

struct LinkStats {
    uint64_t bbp = 0, bbp_bad = 0, alp = 0, alp_err = 0, ip = 0, ts = 0, signaling = 0, bytes = 0;
    uint64_t resync = 0;        // a packet boundary disagreed with the baseband packet pointer
    uint64_t bbp_ext = 0;       // baseband packets with a header extension (padding, counter)
    uint64_t ext_bytes = 0;     // bytes in those extension fields
    uint64_t no_start = 0;      // baseband packets in which no ALP packet starts
    uint64_t by_type[8] = {};   // ALP packet_type: 0 IPv4, 2 compressed IP, 4 signalling, 6 ext, 7 TS
    uint64_t concat = 0, segments = 0, seg_lost = 0, hdr_ext = 0, sid = 0;
};

// Link Mapping Table entry (A/330 7.1.1): which PLP carries which multicast
struct LmtEntry {
    int plp = 0;
    uint32_t src = 0, dst = 0;
    int sport = 0, dport = 0;
    int sid = -1, context = -1;  // sub-stream id / ROHC context (-1 = none)
};

// Reassembles ALP packets from consecutive baseband packets of one PLP.
class AlpParser {
public:
    std::function<void(const uint8_t* ip, size_t len)> on_ip;
    std::function<void(const uint8_t* ts188)> on_ts;
    std::function<void(int type, const uint8_t* p, size_t len)> on_signaling;
    void push_bbp(const uint8_t* bbp, size_t len, bool ok);
    // drop any partially assembled packet (stream discontinuity)
    void reset() {
        fifo_.clear();
        sync_ = false;
        seg_.clear();
        seg_next_ = -1;
    }
    const LinkStats& stats() const { return st_; }
    const std::vector<LmtEntry>& lmt() const { return lmt_; }
    int lmt_version() const { return lmt_version_; }

private:
    void lose_sync();
    void parse();
    void emit(const uint8_t* p, size_t n);
    void signaling(const uint8_t* p, size_t n);
    std::vector<uint8_t> fifo_;
    bool sync_ = false;
    std::vector<uint8_t> seg_;  // segmentation reassembly
    int seg_next_ = -1, seg_type_ = 0;
    LinkStats st_;
    std::vector<LmtEntry> lmt_;
    int lmt_version_ = -1;
};

// Total length of the ALP packet starting at p (header + payload); false if
// the header is not complete within avail bytes. Exposed for the tests.
bool alp_packet_length(const uint8_t* p, size_t avail, size_t& total);

class PcapWriter {
public:
    explicit PcapWriter(const std::string& path);
    ~PcapWriter();
    bool ok() const { return fp_ != nullptr; }
    void write_ipv4(const uint8_t* p, size_t n, double t = 0);  // t: Unix time (0 = now)

private:
    FILE* fp_ = nullptr;
    std::mutex m_;
};

struct Service {
    int id = 0, major = 0, minor = 0, category = 0, protocol = 0;
    std::string name, sls_ip, global_id;
    int sls_port = 0;
    int sls_plp = -1;            // @slsPlpId (-1 = not given)
    int group = 0;               // LLS_group_id of the SLT that lists it
    bool is_protected = false;   // SLT @protected: content protection (DRM) in use
    bool hidden = false;
    bool broadband_required = false;  // @broadbandAccessRequired
    bool broadcast = true;            // has BroadcastSvcSignaling (else broadband only)
};

// What the LLS has carried so far (for diagnostics)
struct LlsTableStat {
    int id = 0;             // LLS_table_id (for SignedMultiTable payloads: the payload id)
    bool in_signed = false; // carried inside a SignedMultiTable
    int group = 0, version = -1;
    uint64_t count = 0;
    size_t bytes = 0;       // size of the last instance
    double last_t = 0;      // monotonic seconds
};
struct LlsInfo {
    uint64_t packets = 0, bad = 0, signed_tables = 0;
    int group_count = 0;                 // LLS groups in the PLP (group_count_minus1 + 1)
    std::vector<LlsTableStat> tables;
    std::map<int, std::string> slt_xml;  // LLS_group_id -> last SLT document
    std::string systime_xml;
    std::string last_error;
    int bsid = -1;
};
const char* lls_table_name(int id);

// IP layer: IPv4 fragment reassembly, LLS (224.0.23.60:4937) tables and the
// SLT, optional UDP re-send.
class IpHandler {
public:
    explicit IpHandler(const std::string& udp_out_host);
    ~IpHandler();
    void handle(const uint8_t* ip, size_t len, int plp);
    std::function<void(const std::string&)> on_report;
    std::function<void(const std::map<int, Service>&)> on_slt;                        // new SLT
    std::function<void(uint32_t dst, int port, const uint8_t* p, size_t n)> on_udp;  // non-LLS UDP
    std::map<int, Service> services() {
        std::lock_guard<std::mutex> lk(m_);
        return services_;
    }
    LlsInfo lls_info();
    uint64_t fragments() const { return frag_in_; }
    uint64_t reassembled() const { return frag_out_; }

private:
    void datagram(const uint8_t* ip, size_t len);
    void lls(const uint8_t* p, size_t n);
    void lls_table(int id, int group, int version, const uint8_t* p, size_t n, bool in_signed);
    void slt(int group, int version, const std::string& xml, bool in_signed);
    void note(int id, bool in_signed, int group, int version, size_t bytes);
    int fd_ = -1;
    std::string host_;
    std::mutex m_;  // guards services_ and the LLS state below
    std::map<int, Service> services_;
    struct SltGroup {
        int version = -1;
        std::map<int, Service> services;
    };
    std::map<int, SltGroup> groups_;
    LlsInfo info_;
    // IPv4 fragments: (src, dst, id, proto) -> pieces
    struct Frag {
        std::map<int, std::vector<uint8_t>> parts;  // offset (bytes) -> payload
        std::vector<uint8_t> header;                // first fragment's IP header
        int total = -1;                             // payload length once the last piece is in
        uint64_t born = 0;
    };
    std::map<std::tuple<uint32_t, uint32_t, int, int>, Frag> frags_;
    uint64_t frag_in_ = 0, frag_out_ = 0, pkt_n_ = 0;
};

}  // namespace a3
}  // namespace atscrx
