// Audio-only Matroska writing for live streams: an unknown-length segment
// with one audio track (16-bit PCM or FLAC) and timestamped blocks. mpv and
// FFmpeg read it while it is being written.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace atscrx {

class MkvAudioWriter {
public:
    enum Codec { PCM_S16LE, FLAC };

    // codec_private: for FLAC, the "fLaC" + STREAMINFO header.
    MkvAudioWriter(Codec codec, int channels, double sample_rate, const std::string& lang,
                   std::vector<uint8_t> codec_private = {});

    // EBML header, segment start, info and track: the first bytes of the stream.
    std::vector<uint8_t> header() const;

    // A cluster holding the blocks; times in seconds (stream timestamps).
    // Blocks must be within ~3 s of the first one.
    struct Block {
        double time;
        std::vector<uint8_t> data;
    };
    std::vector<uint8_t> cluster(const std::vector<Block>& blocks) const;

    // 16-bit little-endian PCM from planar float (clipped).
    static std::vector<uint8_t> pcm_s16(const float* const* planes, int channels, int nb_samples);

private:
    Codec codec_;
    int ch_;
    double rate_;
    std::string lang_;
    std::vector<uint8_t> priv_;
};

}  // namespace atscrx
