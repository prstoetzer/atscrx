// SPDX-License-Identifier: GPL-3.0-or-later
// ATSC 3.0 service playback: the media of one service turned into live
// fragmented-MP4 byte streams for the player, one for video and one per
// audio component (played as external audio tracks: language versions,
// descriptive audio). ROUTE services: the DASH segments the MPD names; MMT
// services: the MPUs of the MPT's assets, rebuilt as fragments.
#pragma once

#include "ac4audio.h"
#include "atsc3_alp.h"
#include "atsc3_mmt.h"
#include "atsc3_route.h"
#include "player.h"

#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace tv {

// What the diagnostics window shows about the service being played.
struct FeedCompDiag {
    std::string kind, codecs, lang, rep_id, media;
    bool prot = false, started = false, playable = false;
    uint64_t segments = 0, bytes_out = 0, dropped = 0;
    size_t buffered = 0;
    double age = 0;  // seconds since the first media segment
    // AC-4 decoded here
    bool ac4 = false, ac4_failed = false, ac4_unsupported = false;
    int ac4_channels = 0, ac4_errors = 0;
    uint64_t ac4_mask = 0, ac4_frames = 0;
    double ac4_rate = 0;
    std::string ac4_error;
};
struct FeedContentDiag {  // an MMT signalling content (USBD, ...)
    int type = 0, version = 0;
    std::string uri;
    size_t bytes = 0;
    uint64_t count = 0;
};
struct FeedDiag {
    int service = 0;
    bool have_sls = false, have_mpd = false;
    uint64_t objects = 0;
    size_t mpd_bytes = 0;
    atscrx::a3::RouteExtractor::Stats route;
    std::vector<FeedCompDiag> comps;
    // MMT services
    bool mmt = false;
    atscrx::a3::MmtStats mmt_stats;
    std::vector<atscrx::a3::MmtAsset> mmt_assets;
    std::vector<FeedContentDiag> mmt_contents;
};

class A3Feed {
public:
    A3Feed(int service_id, const std::string& audio_lang);
    void set_services(const std::map<int, atscrx::a3::Service>& s);
    void udp(uint32_t dst, int port, const uint8_t* p, size_t n);
    // the source looped (virtual tuner); called like udp()
    void source_restarted();

    static constexpr int kMaxComp = 5;  // video + up to four audio adaptation sets

    bool ready() const;  // video (and audio, if any) can be handed to the player
    std::shared_ptr<LiveStream> video() const { return comp_[0].out; }
    // audio streams that have started, preferred (language, decodable codec) first
    std::vector<ExtAudio> audios() const;
    std::string status() const;
    bool encrypted() const;
    std::string audio_codec() const;  // of the preferred audio
    bool audio_undecodable() const;   // no audio track can be decoded (AC-4 without a decoder, object audio)
    std::vector<uint8_t> init_segment(int comp) const;
    FeedDiag diag() const;  // call like udp() (route_ is the tuner thread's)
    // recording tap: component 0 = video, 1 = preferred audio (fragmented MP4 bytes, as broadcast)
    std::function<void(int comp, const uint8_t* p, size_t n)> tap;
    // the preferred audio is AC-4 that this build decodes: recordings also get
    // it decoded (FLAC in Matroska) through set_audio_recorder()
    bool preferred_audio_transcoded() const;
    void set_audio_recorder(std::function<void(const uint8_t*, size_t)> rec);

private:
    struct Comp {
        bool active = false;
        std::string kind, codecs, lang, rep_id;
        std::string init_name, media_prefix, media_suffix;
        bool prot = false;
        std::vector<uint8_t> init;
        bool started = false;
        std::deque<std::vector<uint8_t>> pending;
        std::shared_ptr<LiveStream> out;
        uint64_t segments = 0;
        double first_seg_time = 0;
        std::unique_ptr<Ac4Audio> ac4;  // AC-4 decoded for the player
        bool is_ac4() const;
        bool playable() const;
    };
    void on_object(int service, const std::string& name, const uint8_t* p, size_t n);
    void on_mmt_media(const atscrx::a3::MmtAsset& a, const uint8_t* p, size_t n, bool is_init);
    int mmt_slot(const atscrx::a3::MmtAsset& a);
    void parse_mpd(const std::string& xml);
    void feed(int c, const uint8_t* p, size_t n, bool is_init);
    int match(const std::string& name, bool* is_init) const;

    int service_;
    std::string lang_;
    atscrx::a3::RouteExtractor route_;
    atscrx::a3::MmtReceiver mmt_;
    std::map<int, int> mmt_comp_;  // MMT packet_id -> component
    bool have_mmt_ = false;        // MMT signalling (MPT, USBD) received
    mutable std::mutex m_;
    Comp comp_[kMaxComp];
    bool have_mpd_ = false, have_sls_ = false;
    // the selected service as the SLT describes it
    bool have_svc_ = false, svc_broadcast_ = true, svc_bb_ = false, svc_prot_ = false;
    int svc_protocol_ = 1;
    std::string mpd_;
    uint64_t objects_ = 0;
    std::deque<std::pair<std::string, std::vector<uint8_t>>> early_;  // media before the MPD
    std::function<void(const uint8_t*, size_t)> audio_rec_;
};

}  // namespace tv
