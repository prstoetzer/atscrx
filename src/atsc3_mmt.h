// SPDX-License-Identifier: GPL-3.0-or-later
// ATSC 3.0 MMT service reception (MPEG Media Transport, ISO/IEC 23008-1, as
// profiled by A/331 7.2 and 8.1.2).
//
// The MMTP sessions of the services whose SLT entry has slsProtocol 2 are
// reassembled: each MPU (MPU metadata, movie fragment metadata and one MFU
// per media sample) of an asset becomes one fragment of a plain fragmented
// MP4 stream, so assets play like DASH representations:
//
//   initialization   ftyp + moov: the media track of the MPU metadata
//                    (hint track, MMT boxes and edit list removed)
//   fragment         moof + mdat for one MPU, decode times rebuilt from the
//                    MPU_timestamp_descriptor of the MPT (shared timeline, so
//                    the assets of a service stay in sync)
//
// Signalling: PA and MPT messages (assets, packet ids, MPU presentation
// times), mmt_atsc3_message (USBD, MPD, HELD, audio/video/caption
// properties, ...), signed_mmt_message (A/360 signature not verified).
//
// With an output directory the assets and signalling are also written as
// files: <dir>/<service>/mmt/<packet id>-<kind>.mp4 (initialization and all
// fragments, playable as they grow), <dir>/<service>/mmt/sls/<content>.
#pragma once

#include "atsc3_alp.h"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace atscrx {
namespace a3 {

// An MMT asset (one packet_id in an MMTP session) and how its reception goes.
struct MmtAsset {
    int service = 0;
    uint32_t ip = 0;   // MMTP session: destination address and port
    int port = 0;
    int packet_id = 0;
    std::string asset_id;  // from the MPT (UUID or hex form when not printable)
    std::string type;      // MPT asset_type: hev1, hvc1, mp4a, ac-4, stpp, ...
    std::string kind;      // video, audio, captions or "" (handler of the MPU metadata, else the type)
    std::string codec;     // sample entry of the MPU metadata
    std::string lang;      // ATSC audio/caption properties
    std::string name;      // USBD ComponentInfo@componentName
    int role = -1;         // USBD ComponentInfo@componentRole
    bool prot = false;     // encrypted sample entry (encv/enca)
    bool in_mpt = false, have_init = false;
    uint32_t timescale = 0;
    // reception
    uint64_t packets = 0, bytes = 0, lost = 0;
    uint64_t mpus = 0, complete = 0, partial = 0, dropped = 0;
    uint64_t missing_bytes = 0;  // of the media samples handed on (zero-filled)
    uint64_t timestamps = 0;     // MPU presentation times received
    uint32_t last_mpu = 0;
    double mpu_seconds = 0;      // duration of the last MPU
    double position = 0;         // output timeline: end of the last fragment (s)
    int timing = 0;              // last fragment timed by: 1 MPU timestamp, 2 continuity, 3 estimate
    int hint = -1;               // bytes of MMT hint sample before the media data (-1 unknown)
};

struct MmtStats {
    uint64_t packets = 0, bytes = 0, bad = 0, unsupported = 0, repair = 0;
    uint64_t sig_packets = 0, messages = 0, pa = 0, mpt = 0, atsc3 = 0, signed_msgs = 0, other = 0;
    uint64_t sig_errors = 0, fragments = 0, inits = 0;
    int mpt_version = -1;
    std::string package_id;
    size_t sessions = 0;
    std::string last_error;
};

// One mmt_atsc3_message content (latest instance of each type).
struct MmtContent {
    int service = 0, type = 0, version = 0;
    std::string uri;
    std::vector<uint8_t> data;  // decompressed
    uint64_t count = 0;
};

class MmtReceiver {
public:
    // dir: output directory; empty = no files (use the callbacks)
    explicit MmtReceiver(const std::string& dir);
    ~MmtReceiver();
    MmtReceiver(const MmtReceiver&) = delete;
    MmtReceiver& operator=(const MmtReceiver&) = delete;

    // fragmented-MP4 output of an asset: its initialization segment first
    // (again if it changes), then one moof+mdat per MPU
    std::function<void(const MmtAsset& a, const uint8_t* p, size_t n, bool is_init)> on_media;
    // a new or changed mmt_atsc3_message content (USBD, MPD, ...), decompressed
    std::function<void(const MmtContent& c)> on_content;
    // the asset table of a service changed (MPT, USBD, audio/caption properties)
    std::function<void(int service)> on_assets;

    // services from the SLT: the MMT ones (slsProtocol 2) are received
    void set_services(const std::map<int, Service>& s);
    // every decoded UDP datagram
    void udp(uint32_t dst_ip, int dst_port, const uint8_t* p, size_t n);
    // the source started over (a recording replayed in a loop): partial
    // MPUs are dropped; the output timeline continues
    void forget();
    // end of input: hand on the MPUs still being assembled (with what is missing zero-filled)
    void flush();

    MmtStats stats() const;
    std::vector<MmtAsset> assets(int service = -1) const;
    std::vector<MmtContent> contents(int service = -1) const;

    static const char* content_type_name(int type);
    static const char* role_name(const std::string& kind, int role);

private:
    struct Impl;
    std::unique_ptr<Impl> d_;
};

}  // namespace a3
}  // namespace atscrx
