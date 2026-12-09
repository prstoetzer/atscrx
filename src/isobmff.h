// ISO base media file format (MP4) reading: just enough to pull audio
// samples and their timing out of DASH segments (fragmented MP4) and plain
// MP4 files.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace atscrx {

struct Mp4Sample {
    size_t offset = 0;  // into the buffer the sample came from
    uint32_t size = 0;
    int64_t dts = 0;    // in the track timescale
    uint32_t duration = 0;
};

struct Mp4Track {
    uint32_t id = 0;
    uint32_t timescale = 0;
    std::string handler;     // "soun", "vide", ...
    std::string codec;       // sample entry type: "ac-4", "mp4a", ...
    int channels = 0, sample_rate = 0;
    std::vector<uint8_t> config;  // decoder configuration box payload (dac4, esds, ...)
    // trex defaults, for fragments
    uint32_t default_duration = 0, default_size = 0;
};

// Parses an initialization segment or a whole MP4 header (moov). Returns the tracks.
std::vector<Mp4Track> mp4_parse_moov(const uint8_t* p, size_t n);

// Samples of one track in a buffer holding moof+mdat pairs (a DASH media
// segment) or a complete non-fragmented MP4 (moov sample tables + mdat).
// Offsets refer to `p`. tracks: from mp4_parse_moov (the init segment).
std::vector<Mp4Sample> mp4_samples(const uint8_t* p, size_t n, const Mp4Track& track);

// A box header at p[0..]: size (whole box) and type; 0 if not a valid box.
size_t mp4_box(const uint8_t* p, size_t n, std::string* type, size_t* header_size = nullptr);

}  // namespace atscrx
