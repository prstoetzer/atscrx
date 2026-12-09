#include "mkvwriter.h"

#include <cmath>
#include <cstring>

namespace atscrx {

namespace {

// timestamps in units of 100 us: block offsets (int16) then span +-3.2 s
constexpr uint64_t kTimestampScale = 100000;  // ns

void put_id(std::vector<uint8_t>& o, uint32_t id) {
    if (id > 0xFFFFFF) o.push_back((uint8_t)(id >> 24));
    if (id > 0xFFFF) o.push_back((uint8_t)(id >> 16));
    if (id > 0xFF) o.push_back((uint8_t)(id >> 8));
    o.push_back((uint8_t)id);
}

void put_size(std::vector<uint8_t>& o, uint64_t n) {  // always 8 bytes: simple and valid
    o.push_back(0x01);
    for (int i = 6; i >= 0; i--) o.push_back((uint8_t)(n >> (8 * i)));
}

void element(std::vector<uint8_t>& o, uint32_t id, const std::vector<uint8_t>& body) {
    put_id(o, id);
    put_size(o, body.size());
    o.insert(o.end(), body.begin(), body.end());
}

void uint_el(std::vector<uint8_t>& o, uint32_t id, uint64_t v) {
    std::vector<uint8_t> b;
    int n = 1;
    while (n < 8 && (v >> (8 * n))) n++;
    for (int i = n - 1; i >= 0; i--) b.push_back((uint8_t)(v >> (8 * i)));
    element(o, id, b);
}

void float_el(std::vector<uint8_t>& o, uint32_t id, double v) {
    uint64_t bits;
    memcpy(&bits, &v, 8);
    std::vector<uint8_t> b;
    for (int i = 7; i >= 0; i--) b.push_back((uint8_t)(bits >> (8 * i)));
    element(o, id, b);
}

void str_el(std::vector<uint8_t>& o, uint32_t id, const std::string& s) {
    element(o, id, std::vector<uint8_t>(s.begin(), s.end()));
}

}  // namespace

MkvAudioWriter::MkvAudioWriter(Codec codec, int channels, double sample_rate, const std::string& lang,
                               std::vector<uint8_t> codec_private)
    : codec_(codec), ch_(channels), rate_(sample_rate), lang_(lang.empty() ? "und" : lang),
      priv_(std::move(codec_private)) {}

std::vector<uint8_t> MkvAudioWriter::header() const {
    std::vector<uint8_t> o, ebml, info, tracks, entry, audio;
    uint_el(ebml, 0x4286, 1);           // EBMLVersion
    uint_el(ebml, 0x42F7, 1);           // EBMLReadVersion
    uint_el(ebml, 0x42F2, 4);           // EBMLMaxIDLength
    uint_el(ebml, 0x42F3, 8);           // EBMLMaxSizeLength
    str_el(ebml, 0x4282, "matroska");   // DocType
    uint_el(ebml, 0x4287, 4);           // DocTypeVersion
    uint_el(ebml, 0x4285, 2);           // DocTypeReadVersion
    element(o, 0x1A45DFA3, ebml);
    // Segment of unknown size (live)
    put_id(o, 0x18538067);
    o.push_back(0x01);
    for (int i = 0; i < 7; i++) o.push_back(0xFF);
    uint_el(info, 0x2AD7B1, kTimestampScale);
    str_el(info, 0x4D80, "atsctv");     // MuxingApp
    str_el(info, 0x5741, "atsctv");     // WritingApp
    element(o, 0x1549A966, info);
    uint_el(entry, 0xD7, 1);            // TrackNumber
    uint_el(entry, 0x73C5, 1);          // TrackUID
    uint_el(entry, 0x83, 2);            // TrackType: audio
    uint_el(entry, 0x9C, 0);            // FlagLacing
    str_el(entry, 0x22B59C, lang_);     // Language
    str_el(entry, 0x86, codec_ == FLAC ? "A_FLAC" : "A_PCM/INT/LIT");
    if (!priv_.empty()) element(entry, 0x63A2, priv_);
    float_el(audio, 0xB5, rate_);       // SamplingFrequency
    uint_el(audio, 0x9F, (uint64_t)ch_);
    uint_el(audio, 0x6264, 16);         // BitDepth
    element(entry, 0xE1, audio);
    element(tracks, 0xAE, entry);
    element(o, 0x1654AE6B, tracks);
    return o;
}

std::vector<uint8_t> MkvAudioWriter::cluster(const std::vector<Block>& blocks) const {
    std::vector<uint8_t> o, body;
    if (blocks.empty()) return o;
    const double tick = kTimestampScale * 1e-9;
    const int64_t t0 = (int64_t)std::llround(blocks[0].time / tick);
    uint_el(body, 0xE7, (uint64_t)(t0 < 0 ? 0 : t0));  // Timestamp
    for (auto& b : blocks) {
        int64_t rel = (int64_t)std::llround(b.time / tick) - (t0 < 0 ? 0 : t0);
        if (rel < -32768) rel = -32768;
        if (rel > 32767) rel = 32767;
        std::vector<uint8_t> sb;
        sb.push_back(0x81);                       // track 1
        sb.push_back((uint8_t)((rel >> 8) & 0xFF));
        sb.push_back((uint8_t)(rel & 0xFF));
        sb.push_back(0x80);                       // keyframe, no lacing
        sb.insert(sb.end(), b.data.begin(), b.data.end());
        element(body, 0xA3, sb);                  // SimpleBlock
    }
    element(o, 0x1F43B675, body);
    return o;
}

std::vector<uint8_t> MkvAudioWriter::pcm_s16(const float* const* planes, int channels, int n) {
    std::vector<uint8_t> o((size_t)n * channels * 2);
    size_t k = 0;
    for (int i = 0; i < n; i++)
        for (int c = 0; c < channels; c++) {
            float v = planes[c][i] * 32768.0f;
            int32_t s = (int32_t)std::lrint(v);
            if (s > 32767) s = 32767;
            if (s < -32768) s = -32768;
            o[k++] = (uint8_t)(s & 0xFF);
            o[k++] = (uint8_t)((s >> 8) & 0xFF);
        }
    return o;
}

}  // namespace atscrx
