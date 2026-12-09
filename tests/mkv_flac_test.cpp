// Writes multichannel audio as Matroska (16-bit PCM and FLAC) plus the
// expected samples as raw s16le, for checking the writers against an
// independent decoder (tests/check_mkv_flac.sh runs FFmpeg on them). The
// audio is synthetic, or the contents of a float WAV file (e.g. decoded AC-4).
//
//   mkv_flac_test OUTDIR [input.wav]
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "../src/flacenc.h"
#include "../src/mkvwriter.h"

using namespace atscrx;

// float32 WAV (format 3 or extensible) -> interleaved samples
static bool read_float_wav(const char* path, int& ch, double& rate, std::vector<float>& x) {
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    std::vector<uint8_t> d;
    uint8_t buf[65536];
    size_t r;
    while ((r = fread(buf, 1, sizeof buf, f)) > 0) d.insert(d.end(), buf, buf + r);
    fclose(f);
    auto u32 = [&](size_t o) { return (uint32_t)d[o] | d[o + 1] << 8 | d[o + 2] << 16 | (uint32_t)d[o + 3] << 24; };
    auto u16 = [&](size_t o) { return (unsigned)(d[o] | d[o + 1] << 8); };
    if (d.size() < 12 || memcmp(d.data(), "RIFF", 4) || memcmp(d.data() + 8, "WAVE", 4)) return false;
    size_t p = 12;
    bool fmt_ok = false;
    while (p + 8 <= d.size()) {
        const uint32_t sz = u32(p + 4);
        if (!memcmp(d.data() + p, "fmt ", 4)) {
            unsigned tag = u16(p + 8);
            if (tag == 0xFFFE) tag = u16(p + 8 + 24);
            ch = (int)u16(p + 10);
            rate = u32(p + 12);
            fmt_ok = tag == 3 && u16(p + 22) == 32;
        } else if (!memcmp(d.data() + p, "data", 4) && fmt_ok) {
            const size_t n = std::min<size_t>(sz, d.size() - p - 8) / 4;
            x.resize(n);
            memcpy(x.data(), d.data() + p + 8, n * 4);
            return true;
        }
        p += 8 + sz + (sz & 1);
    }
    return false;
}

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    const std::string dir = argv[1];
    int ch = 6, frames = 300;
    const int n = 1536;
    double rate = 48000.0 * 24000.0 / 25025.0;  // AC-4 at 29.97 fps
    std::vector<float> input;
    if (argc > 2) {
        if (!read_float_wav(argv[2], ch, rate, input) || ch < 1 || ch > 8) {
            fprintf(stderr, "%s: need a float32 WAV with 1-8 channels\n", argv[2]);
            return 1;
        }
        frames = (int)(input.size() / (size_t)ch / n);
    }
    const int irate = (int)std::lround(rate);
    std::mt19937 rng(7);
    std::normal_distribution<double> noise(0, 0.05);

    MkvAudioWriter pcm(MkvAudioWriter::PCM_S16LE, ch, rate, "eng");
    FlacEncoder fe(ch, irate, 16);
    MkvAudioWriter flac(MkvAudioWriter::FLAC, ch, rate, "spa", fe.header());
    FILE* fp = fopen((dir + "/pcm.mka").c_str(), "wb");
    FILE* ff = fopen((dir + "/flac.mka").c_str(), "wb");
    FILE* fr = fopen((dir + "/expected.s16").c_str(), "wb");
    if (!fp || !ff || !fr) return 1;
    auto h = pcm.header();
    fwrite(h.data(), 1, h.size(), fp);
    h = flac.header();
    fwrite(h.data(), 1, h.size(), ff);

    std::vector<std::vector<float>> pl((size_t)ch, std::vector<float>(n));
    std::vector<std::vector<int32_t>> ip((size_t)ch, std::vector<int32_t>(n));
    std::vector<MkvAudioWriter::Block> bp, bf;
    uint64_t pos = 0;
    const double t0 = 1000.0;
    for (int f = 0; f < frames; f++) {
        for (int i = 0; i < n && !input.empty(); i++)
            for (int c = 0; c < ch; c++) pl[(size_t)c][(size_t)i] = input[((size_t)f * n + (size_t)i) * (size_t)ch + (size_t)c];
        for (int i = 0; i < n && input.empty(); i++) {
            const double t = (double)(pos + i) / rate;
            pl[0][i] = (float)(0.5 * std::sin(2 * M_PI * 440 * t));
            pl[1][i] = (float)(0.3 * std::sin(2 * M_PI * 1000 * t) + noise(rng));
            pl[2][i] = (float)noise(rng);
            pl[3][i] = 0.0f;                                        // silent LFE: CONSTANT subframes
            pl[4][i] = (float)(1.2 * std::sin(2 * M_PI * 60 * t));  // clips
            pl[5][i] = (float)((f / 10) % 2 ? 0.9 * std::sin(2 * M_PI * 7000 * t) : 0.0);
        }
        std::vector<const float*> planes((size_t)ch);
        for (int c = 0; c < ch; c++) planes[(size_t)c] = pl[(size_t)c].data();
        auto s16 = MkvAudioWriter::pcm_s16(planes.data(), ch, n);
        fwrite(s16.data(), 1, s16.size(), fr);
        for (int i = 0; i < n; i++)
            for (int c = 0; c < ch; c++) {
                const size_t k = ((size_t)i * ch + c) * 2;
                ip[(size_t)c][(size_t)i] = (int16_t)(s16[k] | s16[k + 1] << 8);
            }
        std::vector<const int32_t*> ipl((size_t)ch);
        for (int c = 0; c < ch; c++) ipl[(size_t)c] = ip[(size_t)c].data();
        const double time = t0 + (double)pos / rate;
        bp.push_back({time, s16});
        bf.push_back({time, fe.encode(ipl.data(), n, pos)});
        pos += n;
        if (bp.size() == 60) {  // two-second clusters, like DASH segments
            auto c = pcm.cluster(bp);
            fwrite(c.data(), 1, c.size(), fp);
            c = flac.cluster(bf);
            fwrite(c.data(), 1, c.size(), ff);
            bp.clear();
            bf.clear();
        }
    }
    fclose(fp);
    fclose(ff);
    fclose(fr);
    printf("%d frames of %d samples, %d channels at %.3f Hz, first block at %.3f s\n", frames, n, ch, rate, t0);
    return 0;
}
