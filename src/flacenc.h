// A small lossless FLAC frame encoder (fixed predictors, Rice-coded
// residuals): enough to store decoded broadcast audio compactly in
// recordings. Frames can be stored in Matroska (A_FLAC) or a .flac file.
#pragma once

#include <cstdint>
#include <vector>

namespace atscrx {

class FlacEncoder {
public:
    FlacEncoder(int channels, int sample_rate, int bits = 16);

    // "fLaC" + STREAMINFO (for Matroska CodecPrivate or a .flac header).
    // Sample counts and MD5 are left unknown, as a live writer must.
    std::vector<uint8_t> header() const;

    // Encodes one block (planar, int32 samples within the bit depth),
    // 16..65535 samples. first_sample: index of its first sample in the stream.
    std::vector<uint8_t> encode(const int32_t* const* planes, int nb_samples, uint64_t first_sample);

    int channels() const { return ch_; }
    int sample_rate() const { return rate_; }

private:
    int ch_, rate_, bits_;
    uint32_t min_block_ = 0xFFFF, max_block_ = 0;
};

}  // namespace atscrx
