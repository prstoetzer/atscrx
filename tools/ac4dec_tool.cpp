// ac4dec: decode AC-4 audio from an MPEG-TS capture, an MP4 / DASH file or a
// raw .ac4 stream to WAV, and report what the stream holds. A test tool for
// the AC-4 decoder (third_party/ac4).
//
//   ac4dec in.ts|in.mp4|in.ac4 out.wav [--pid N] [--max-frames N] [-v]
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "../src/isobmff.h"
#include "../third_party/ac4/ac4.h"

namespace {

std::vector<uint8_t> read_file(const char* path) {
    std::vector<uint8_t> d;
    FILE* f = fopen(path, "rb");
    if (!f) return d;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n > 0) {
        d.resize((size_t)n);
        if (fread(d.data(), 1, d.size(), f) != d.size()) d.clear();
    }
    fclose(f);
    return d;
}

// Split a buffer of AC-4 sync frames (0xAC40 / 0xAC41) into frames.
void split_sync(const std::vector<uint8_t>& b, std::vector<std::vector<uint8_t>>& out) {
    size_t i = 0;
    while (i + 4 <= b.size()) {
        uint16_t sw = (uint16_t)(b[i] << 8 | b[i + 1]);
        if (sw != 0xAC40 && sw != 0xAC41) {
            i++;
            continue;
        }
        size_t hdr = 4, len = (size_t)(b[i + 2] << 8 | b[i + 3]);
        if (len == 0xFFFF) {
            if (i + 7 > b.size()) break;
            len = (size_t)b[i + 4] << 16 | (size_t)b[i + 5] << 8 | b[i + 6];
            hdr = 7;
        }
        size_t total = hdr + len + (sw == 0xAC41 ? 2 : 0);
        if (i + total > b.size()) break;
        out.emplace_back(b.begin() + (long)i, b.begin() + (long)(i + total));
        i += total;
    }
}

// AC-4 frames from a transport stream: the PES payloads of one PID.
std::vector<std::vector<uint8_t>> frames_from_ts(const std::vector<uint8_t>& d, int want_pid, int* used_pid) {
    std::map<int, std::vector<uint8_t>> cur;
    std::map<int, std::vector<std::vector<uint8_t>>> pes;
    for (size_t off = 0; off + 188 <= d.size(); off += 188) {
        const uint8_t* p = &d[off];
        if (p[0] != 0x47) continue;
        const int pid = (p[1] & 0x1f) << 8 | p[2];
        const bool pusi = p[1] & 0x40;
        const int afc = (p[3] >> 4) & 3;
        size_t q = 4;
        if (afc == 2 || afc == 0) continue;
        if (afc == 3) q += 1 + p[4];
        if (q >= 188) continue;
        if (pusi) {
            if (cur.count(pid) && !cur[pid].empty()) pes[pid].push_back(cur[pid]);
            cur[pid].clear();
            if (p[q] == 0 && p[q + 1] == 0 && p[q + 2] == 1) {
                const size_t hl = 9 + p[q + 8];
                if (q + hl <= 188) cur[pid].insert(cur[pid].end(), p + q + hl, p + 188);
            }
        } else if (cur.count(pid)) {
            cur[pid].insert(cur[pid].end(), p + q, p + 188);
        }
    }
    for (auto& kv : cur)
        if (!kv.second.empty()) pes[kv.first].push_back(kv.second);
    std::vector<std::vector<uint8_t>> frames;
    for (auto& kv : pes) {
        if (want_pid >= 0 && kv.first != want_pid) continue;
        if (want_pid < 0) {
            // the first PID whose payloads start with the AC-4 sync word
            bool ac4 = false;
            for (auto& b : kv.second)
                if (b.size() > 2 && b[0] == 0xAC && (b[1] == 0x40 || b[1] == 0x41)) ac4 = true;
            if (!ac4) continue;
        }
        std::vector<uint8_t> all;
        for (auto& b : kv.second) all.insert(all.end(), b.begin(), b.end());
        split_sync(all, frames);
        *used_pid = kv.first;
        break;
    }
    return frames;
}

void write_wav(FILE* f, int channels, int rate, uint32_t frames) {
    const uint32_t data = frames * (uint32_t)channels * 4;
    auto u32 = [&](uint32_t v) { fwrite(&v, 4, 1, f); };
    auto u16 = [&](uint16_t v) { fwrite(&v, 2, 1, f); };
    fwrite("RIFF", 1, 4, f);
    u32(36 + data);
    fwrite("WAVEfmt ", 1, 8, f);
    u32(16);
    u16(3);  // IEEE float
    u16((uint16_t)channels);
    u32((uint32_t)rate);
    u32((uint32_t)rate * (uint32_t)channels * 4);
    u16((uint16_t)(channels * 4));
    u16(32);
    fwrite("data", 1, 4, f);
    u32(data);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s in.ts|in.mp4|in.ac4 out.wav [--pid N] [--max-frames N] [-v]\n", argv[0]);
        return 2;
    }
    int pid = -1, verbose = 0;
    long max_frames = -1;
    for (int i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "--pid") && i + 1 < argc) pid = (int)strtol(argv[++i], nullptr, 0);
        else if (!strcmp(argv[i], "--max-frames") && i + 1 < argc) max_frames = atol(argv[++i]);
        else if (!strcmp(argv[i], "-v")) verbose++;
    }
    ac4dec_set_log_level(verbose ? 1 + verbose : 1);
    std::vector<uint8_t> d = read_file(argv[1]);
    if (d.empty()) {
        fprintf(stderr, "cannot read %s\n", argv[1]);
        return 1;
    }
    std::vector<std::vector<uint8_t>> frames;
    std::string kind;
    if (d.size() >= 376 && d[0] == 0x47 && d[188] == 0x47) {
        int used = -1;
        frames = frames_from_ts(d, pid, &used);
        kind = "MPEG-TS PID " + std::to_string(used);
    } else if (d.size() > 8 && (!memcmp(&d[4], "ftyp", 4) || !memcmp(&d[4], "moov", 4) || !memcmp(&d[4], "styp", 4))) {
        auto tracks = atscrx::mp4_parse_moov(d.data(), d.size());
        for (auto& t : tracks)
            if (t.codec == "ac-4") {
                for (auto& s : atscrx::mp4_samples(d.data(), d.size(), t))
                    frames.emplace_back(d.begin() + (long)s.offset, d.begin() + (long)(s.offset + s.size));
                kind = "MP4 track " + std::to_string(t.id) + " (" + std::to_string(t.channels) + " ch, " +
                       std::to_string(t.sample_rate) + " Hz, dac4 " + std::to_string(t.config.size()) + " bytes)";
                break;
            }
    } else {
        split_sync(d, frames);
        kind = "raw AC-4";
    }
    printf("%s: %s, %zu frames\n", argv[1], kind.c_str(), frames.size());
    if (frames.empty()) return 1;

    Ac4Dec* dec = ac4dec_open();
    if (!dec) {
        fprintf(stderr, "decoder init failed\n");
        return 1;
    }
    FILE* out = fopen(argv[2], "wb");
    if (!out) return 1;
    int ch = 0, rate = 0;
    double exact = 0;
    uint64_t mask = 0;
    uint32_t total = 0;
    long ok = 0, waiting = 0, errors = 0, keys = 0, bad_values = 0;
    std::vector<double> sumsq(16, 0.0), peak(16, 0.0);
    std::vector<float> inter;
    std::map<std::string, int> errs;
    auto t0 = std::chrono::steady_clock::now();
    long n = 0;
    for (auto& f : frames) {
        if (max_frames >= 0 && n >= max_frames) break;
        n++;
        Ac4Frame fr;
        int r = ac4dec_decode(dec, f.data(), (int)f.size(), &fr);
        if (r < 0) {
            errors++;
            errs[ac4dec_last_error(dec)]++;
            continue;
        }
        if (r == 0) {
            waiting++;
            continue;
        }
        if (!ch) {
            ch = fr.channels;
            rate = fr.sample_rate;
            exact = fr.exact_rate;
            mask = fr.channel_mask;
            write_wav(out, ch, rate, 0);
        }
        if (fr.channels != ch) {
            errs["channel count changed"]++;
            continue;
        }
        ok++;
        keys += fr.key;
        inter.resize((size_t)fr.nb_samples * ch);
        for (int s = 0; s < fr.nb_samples; s++)
            for (int c = 0; c < ch; c++) {
                float v = fr.planes[c][s];
                if (!std::isfinite(v)) {
                    bad_values++;
                    v = 0;
                }
                inter[(size_t)s * ch + c] = v;
                sumsq[c] += (double)v * v;
                peak[c] = std::max(peak[c], (double)std::fabs(v));
            }
        fwrite(inter.data(), sizeof(float), inter.size(), out);
        total += (uint32_t)fr.nb_samples;
    }
    double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    if (ch) {
        fseek(out, 0, SEEK_SET);
        write_wav(out, ch, rate, total);
    }
    fclose(out);
    ac4dec_close(dec);
    printf("decoded %ld frames (%ld I-frames), %ld before the first I-frame, %ld errors\n", ok, keys, waiting, errors);
    for (auto& kv : errs) printf("  error: %s x%d\n", kv.first.c_str(), kv.second);
    if (ch) {
        printf("%d channels (mask 0x%llx), %d Hz (exactly %.3f), %u samples = %.2f s of audio\n", ch,
               (unsigned long long)mask, rate, exact, total, total / exact);
        for (int c = 0; c < ch; c++)
            printf("  ch %d: rms %.4f (%.1f dBFS) peak %.4f\n", c, std::sqrt(sumsq[c] / std::max(1u, total)),
                   20 * std::log10(std::sqrt(sumsq[c] / std::max(1u, total)) + 1e-12), peak[c]);
        printf("decode speed: %.0fx real time; non-finite samples: %ld\n", total / exact / std::max(1e-9, secs),
               bad_values);
    }
    return errors > ok ? 1 : 0;
}
