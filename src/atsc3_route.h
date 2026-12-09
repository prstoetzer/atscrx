// SPDX-License-Identifier: GPL-3.0-or-later
// ATSC 3.0 ROUTE (A/331) object extraction: reassembles ALC/LCT delivery
// objects of the services announced in the SLT and writes them as files.
//
//   <dir>/<service>/<Content-Location>       SLS fragments (USBD, S-TSID, MPD, ...)
//   <dir>/<service>/<name from S-TSID EFDT>  media/NRT objects (init + segments)
//
// File names come from the S-TSID (EFDT File entries and FileTemplate with
// $TOI$); objects without a known name are written as tsi-<T>/toi-<O>.bin.
#pragma once

#include "atsc3_alp.h"
#include "common.h"

#include <functional>
#include <map>
#include <string>
#include <vector>

namespace atscrx {
namespace a3 {

class RouteExtractor {
public:
    // dir: output directory; empty = do not write files (use on_object)
    explicit RouteExtractor(const std::string& dir);
    // every completed object: SLS fragments are named "sls/<Content-Location>"
    // (the MPD without the prefix), media objects by their S-TSID name
    std::function<void(int service, const std::string& name, const uint8_t* p, size_t n)> on_object;
    // services from the SLT (gives the SLS endpoints)
    void set_services(const std::map<int, Service>& s);
    // every decoded UDP datagram
    void udp(uint32_t dst_ip, int dst_port, const uint8_t* p, size_t n);
    // The source started over (a recording replayed in a loop): objects
    // will repeat with the same TOIs, so stop treating them as duplicates.
    void forget_objects();
    uint64_t objects_written() const { return written_; }
    uint64_t bytes_written() const { return bytes_; }
    struct Stats {
        uint64_t packets = 0, objects = 0, sls_objects = 0, repeats = 0, dropped = 0;
        uint64_t signed_sls = 0, entity_objects = 0;
        size_t flows = 0, pending = 0;
    };
    Stats stats() const;

private:
    struct Flow {
        int service = -1;
        bool sls = false;
        std::string tmpl;                       // EFDT @fileTemplate
        std::map<uint32_t, std::string> files;  // TOI -> Content-Location
        std::map<int, int> formats;             // LCT codepoint -> formatId (S-TSID Payload)
    };
    struct Obj {
        std::vector<uint8_t> buf;
        std::vector<std::pair<uint64_t, uint64_t>> have;  // received [begin, end) ranges
        uint64_t tol = 0;                                  // transfer length (0 = unknown)
        uint64_t got = 0;
        bool closed = false;
        uint64_t born = 0;
        int cp = -1;  // LCT codepoint of the first packet
    };
    Flow* flow(uint32_t ip, int port, uint32_t tsi);
    void complete(uint32_t ip, int port, uint32_t tsi, uint32_t toi, Flow& f, Obj& o);
    void sls_object(int service, uint32_t ip, int port, std::vector<uint8_t> data);
    void sls_entity(int service, uint32_t ip, int port, const std::string& ctype, const std::string& loc,
                    std::string body, int depth);
    void parse_stsid(int service, uint32_t sls_ip, int sls_port, const std::string& xml);
    void write_file(int service, const std::string& name, const uint8_t* p, size_t n);
    std::string service_dir(int service) const;

    std::string dir_;
    std::map<int, Service> services_;
    // flows keyed by (destination ip, port, TSI)
    struct FlowId {
        uint32_t ip;
        int port;
        uint32_t tsi;
        bool operator<(const FlowId& o) const {
            if (ip != o.ip) return ip < o.ip;
            if (port != o.port) return port < o.port;
            return tsi < o.tsi;
        }
    };
    std::map<FlowId, Flow> flows_;
    struct ObjId {
        FlowId f;
        uint32_t toi;
        bool operator<(const ObjId& o) const {
            if (f < o.f) return true;
            if (o.f < f) return false;
            return toi < o.toi;
        }
    };
    std::map<ObjId, Obj> objs_;
    std::map<ObjId, uint64_t> done_;  // recently completed (carousel duplicates)
    std::map<int, std::string> stsid_seen_;
    uint64_t pkt_ = 0, written_ = 0, bytes_ = 0;
    uint64_t n_objects_ = 0, n_sls_ = 0, n_repeats_ = 0, n_dropped_ = 0, n_signed_ = 0, n_entity_ = 0;
};

}  // namespace a3
}  // namespace atscrx
