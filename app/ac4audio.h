// SPDX-License-Identifier: GPL-3.0-or-later
// AC-4 audio for ATSC 3.0 playback: DASH segments (fragmented MP4) in,
// decoded audio out as a live Matroska stream mpv can play (16-bit PCM,
// keeping the segment timestamps so it stays in sync with the video), and
// optionally as FLAC in Matroska for recordings.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "isobmff.h"
#include "player.h"

struct Ac4Dec;

namespace atscrx {
class MkvAudioWriter;
class FlacEncoder;
}  // namespace atscrx

namespace tv {

// Whether this build can decode AC-4.
bool ac4_supported();

class Ac4Audio {
public:
    Ac4Audio(std::shared_ptr<LiveStream> out, const std::string& lang);
    ~Ac4Audio();
    Ac4Audio(const Ac4Audio&) = delete;
    Ac4Audio& operator=(const Ac4Audio&) = delete;

    void init_segment(const uint8_t* p, size_t n);
    void media_segment(const uint8_t* p, size_t n);

    // Recording: decoded audio as FLAC in Matroska, from the next frame on.
    // An empty function stops it.
    void set_recorder(std::function<void(const uint8_t*, size_t)> rec);

    bool unsupported() const;  // the stream uses something the decoder cannot do (object audio)
    bool failed() const;       // a second of frames and nothing decoded (damaged, or not AC-4)
    bool has_output() const;   // the stream for the player has started (decoded audio exists)
    std::string error() const;
    int channels() const;
    uint64_t frames() const;
    uint64_t channel_mask() const { return mask_; }
    double sample_rate() const { return rate_; }
    int errors() const { return errors_; }

private:
    void decoded(const float* const* planes, int ch, uint64_t mask, int nb, double rate, double t);
    void flush_clusters();

    std::shared_ptr<LiveStream> out_;
    std::string lang_;
    Ac4Dec* dec_ = nullptr;
    atscrx::Mp4Track track_;
    bool have_track_ = false;

    // the live stream keeps the first frame's layout; later frames are mapped onto it
    std::unique_ptr<atscrx::MkvAudioWriter> live_;
    int ch_ = 0;
    uint64_t mask_ = 0;
    double rate_ = 0;
    struct PendingBlock {
        double time;
        std::vector<uint8_t> data;
    };
    std::vector<PendingBlock> live_blocks_;

    mutable std::mutex rec_m_;
    std::function<void(const uint8_t*, size_t)> rec_;
    std::unique_ptr<atscrx::FlacEncoder> flac_;
    std::unique_ptr<atscrx::MkvAudioWriter> rec_mkv_;
    uint64_t rec_samples_ = 0;
    std::vector<PendingBlock> rec_blocks_;

    std::vector<std::vector<float>> map_;  // layout mapping scratch
    uint64_t frames_ = 0;
    int errors_ = 0, unsupported_ = 0;
    int last_nb_ = 0;                // samples per frame, for silence in place of lost frames
    std::vector<float> silence_;
    // before the stream starts: frames that decoded alike in a row (a stray
    // frame that happens to parse must not set the stream's format)
    struct Held {
        std::vector<std::vector<float>> pl;
        int ch, nb;
        uint64_t mask;
        double rate, t;
    };
    std::vector<Held> held_;
    std::string err_;
    bool logged_err_ = false, logged_giveup_ = false, logged_ok_ = false;
};

}  // namespace tv
