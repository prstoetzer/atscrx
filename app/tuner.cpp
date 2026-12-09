// SPDX-License-Identifier: GPL-3.0-or-later
#include "tuner.h"

#include "atsc1.h"
#include "atsc3.h"
#include "dsp.h"
#include "io.h"
#include "model.h"

#include <sys/stat.h>

#include <chrono>
#include <cmath>
#include <cstring>
#include <vector>

namespace tv {

using namespace atscrx;

namespace {

bool file_exists(const std::string& p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

double now_s() { return atscrx::now_seconds(); }

}  // namespace

Tuner::Tuner() {}
Tuner::~Tuner() { stop(); }

bool Tuner::start(const TunerConfig& c, std::string* err) {
    stop();
    cfg_ = c;
    if (cfg_.virtual_dir.empty()) {
        AirspyConfig a;
        a.serial = c.serial;
        a.sample_rate = c.sample_rate;
        a.freq_hz = rf_center_hz(14);
        if (c.gain_mode == 0) a.linearity_gain = c.gain;
        else if (c.gain_mode == 1) a.sensitivity_gain = c.gain;
        else {
            a.lna_gain = c.lna;
            a.mixer_gain = c.mixer;
            a.vga_gain = c.vga;
        }
        a.bias_tee = c.bias_tee;
        src_ = make_airspy_source(a);
        if (!src_) {
            if (err)
                *err = airspy_available() ? "Cannot open the Airspy. Is it plugged in? (check with airspy_info)"
                                          : "This build has no Airspy support (install libairspy and rebuild).";
            return false;
        }
        if (!src_->start()) {
            if (err) *err = "Airspy failed to start streaming.";
            src_.reset();
            return false;
        }
    }
    run_ = true;
    th_ = std::thread([this] { run(); });
    return true;
}

void Tuner::stop() {
    if (th_.joinable()) {
        run_ = false;
        cv_.notify_all();
        if (src_) src_->stop();
        th_.join();
    }
    src_.reset();
}

int Tuner::tune(int rf, int hint) {
    std::lock_guard<std::mutex> lk(m_);
    want_rf_ = rf;
    want_hint_ = hint;
    want_gen_ = ++gen_;
    want_ = true;
    cv_.notify_all();
    return want_gen_;
}

bool Tuner::pending() const {
    std::lock_guard<std::mutex> lk(m_);
    return want_;
}

void Tuner::set_gains(const TunerConfig& c) {
    cfg_.gain_mode = c.gain_mode;
    cfg_.gain = c.gain;
    cfg_.lna = c.lna;
    cfg_.mixer = c.mixer;
    cfg_.vga = c.vga;
    cfg_.bias_tee = c.bias_tee;
    if (!src_) return;
    AirspyConfig a;
    if (c.gain_mode == 0) a.linearity_gain = c.gain;
    else if (c.gain_mode == 1) a.sensitivity_gain = c.gain;
    else {
        a.lna_gain = c.lna;
        a.mixer_gain = c.mixer;
        a.vga_gain = c.vga;
    }
    a.bias_tee = c.bias_tee;
    airspy_apply_gains(src_.get(), a);
}

SignalInfo Tuner::signal() const {
    std::lock_guard<std::mutex> lk(m_);
    return sig_;
}

TunerDiag Tuner::diag() const {
    std::lock_guard<std::mutex> lk(m_);
    TunerDiag d = diag_;
    d.sig = sig_;
    if (d.sample_rate == 0) d.sample_rate = cfg_.virtual_dir.empty() ? cfg_.sample_rate : 0;
    if (d.center_hz == 0) d.center_hz = sig_.freq_hz;
    char b[160];
    if (!cfg_.virtual_dir.empty()) snprintf(b, sizeof b, "virtual tuner (%s)", cfg_.virtual_dir.c_str());
    else if (cfg_.gain_mode == 0) snprintf(b, sizeof b, "linearity preset %d%s", cfg_.gain, cfg_.bias_tee ? ", bias tee on" : "");
    else if (cfg_.gain_mode == 1) snprintf(b, sizeof b, "sensitivity preset %d%s", cfg_.gain, cfg_.bias_tee ? ", bias tee on" : "");
    else snprintf(b, sizeof b, "manual: LNA %d, mixer %d, VGA %d%s", cfg_.lna, cfg_.mixer, cfg_.vga, cfg_.bias_tee ? ", bias tee on" : "");
    d.gains = b;
    return d;
}

// ---------------------------------------------------------------------------
void Tuner::run() {
    const size_t kBlock = 1 << 16;
    std::vector<cf32> buf(kBlock), det;
    std::unique_ptr<Atsc1Receiver> a1;
    std::unique_ptr<Atsc3Receiver> a3;
    std::unique_ptr<IqSource> vsrc;  // virtual IQ file
    int gen = 0, rf = 0, hint = 0;
    int mode = -2;  // -2 idle, -1 dead (virtual: no file), 0 detect, 1, 3
    double t_tune = 0, last_stat = 0;
    double fs = cfg_.sample_rate;
    double pace_t0 = 0;
    uint64_t pace_n = 0;
    double level_acc = 0;
    int level_n = 0;
    // diagnostics: input spectrum and sample statistics
    const int kSpec = 2048;
    FFT spec_fft(kSpec, false);
    std::vector<float> spec_win((size_t)kSpec), spec_avg;
    std::vector<cf32> spec_buf((size_t)kSpec);
    double spec_t = 0, spec_copy_t = 0, win_pow = 0;
    for (int i = 0; i < kSpec; i++) {
        spec_win[(size_t)i] = (float)(0.5 - 0.5 * std::cos(kTwoPi * (i + 0.5) / kSpec));
        win_pow += (double)spec_win[(size_t)i] * spec_win[(size_t)i];
    }
    double st_peak = 0, st_dci = 0, st_dcq = 0;
    uint64_t st_n = 0, st_clip = 0;
    bool diag_was_on = false;

    while (run_) {
        // ---- retune
        bool have_req = false;
        {
            std::unique_lock<std::mutex> lk(m_);
            if (mode == -2 && !want_) cv_.wait_for(lk, std::chrono::milliseconds(200));
            if (want_) {
                have_req = true;
                rf = want_rf_;
                hint = want_hint_;
                gen = want_gen_;
                want_ = false;
            }
        }
        if (!run_) break;
        if (have_req) {
            a1.reset();
            a3.reset();
            vsrc.reset();
            det.clear();
            t_tune = now_s();
            last_stat = 0;
            level_acc = 0;
            level_n = 0;
            spec_avg.clear();
            {
                std::lock_guard<std::mutex> lk(m_);
                sig_ = SignalInfo();
                diag_ = TunerDiag();
                sig_.rf = rf;
                sig_.freq_hz = rf_center_hz(rf);
                sig_.virtual_src = !cfg_.virtual_dir.empty();
            }
            if (cfg_.virtual_dir.empty()) {
                src_->set_frequency(rf_center_hz(rf));
                fs = src_->sample_rate();
                mode = hint == 1 ? 1 : hint == 3 ? 3 : 0;
                std::lock_guard<std::mutex> lk(m_);
                sig_.source = src_->describe();
            } else {
                const std::string base = cfg_.virtual_dir + "/rf" + std::to_string(rf);
                mode = -1;
                if (file_exists(base + ".ts")) {
                    run_virtual_ts(gen, base + ".ts");
                    continue;
                }
                if (file_exists(base + ".pcap")) {
                    run_virtual_pcap(gen, base + ".pcap");
                    continue;
                }
                struct Cand {
                    const char* suffix;
                    SampleFormat fmt;
                    double rate;
                } cands[] = {{".cs16", SampleFormat::CS16, 10e6}, {".cf32", SampleFormat::CF32, 10e6},
                             {"_6M.cs16", SampleFormat::CS16, 6e6}, {"_6M.cf32", SampleFormat::CF32, 6e6}};
                for (auto& c : cands) {
                    if (!file_exists(base + c.suffix)) continue;
                    vsrc = std::make_unique<FileSource>(base + c.suffix, c.fmt, c.rate, true);
                    if (!vsrc->start()) {
                        vsrc.reset();
                        continue;
                    }
                    fs = c.rate;
                    mode = hint == 1 ? 1 : hint == 3 ? 3 : 0;
                    pace_t0 = now_s();
                    pace_n = 0;
                    std::lock_guard<std::mutex> lk(m_);
                    sig_.source = "file " + base + c.suffix;
                    break;
                }
                if (mode == -1) {
                    std::lock_guard<std::mutex> lk(m_);
                    sig_.source = "virtual (no file for RF " + std::to_string(rf) + ")";
                }
            }
        }
        if (mode == -2) continue;
        if (mode == -1) {
            // dead virtual channel: just report "no signal" after a short while
            std::unique_lock<std::mutex> lk(m_);
            sig_.since_tune = now_s() - t_tune;
            if (sig_.since_tune > 1.0) sig_.standard = -1;
            cv_.wait_for(lk, std::chrono::milliseconds(100));
            continue;
        }

        // ---- samples
        size_t n = 0;
        if (vsrc) {
            // pace file playback in real time
            double ahead = (double)pace_n / fs - (now_s() - pace_t0);
            if (ahead > 0.02) {
                std::unique_lock<std::mutex> lk(m_);
                cv_.wait_for(lk, std::chrono::microseconds((int64_t)(ahead * 1e6)));
                continue;
            }
            if (ahead < -1.0) {  // demodulator slower than real time: do not try to catch up
                pace_t0 = now_s() - (double)pace_n / fs;
            }
            n = vsrc->read(buf.data(), kBlock);
            pace_n += n;
        } else {
            n = src_->read(buf.data(), kBlock);
        }
        if (n == 0) continue;
        double p = 0;
        for (size_t i = 0; i < n; i += 16) p += std::norm(buf[i]);
        level_acc += p / ((n + 15) / 16);
        level_n++;
        const bool diag = diag_on_;
        if (diag != diag_was_on) {
            diag_was_on = diag;
            if (a1) a1->set_diag(diag);
            if (a3) a3->set_diag(diag);
            spec_avg.clear();
        }
        if (diag) {
            // sample statistics on every fourth sample
            for (size_t i = 0; i < n; i += 4) {
                const float ai = std::fabs(buf[i].real()), aq = std::fabs(buf[i].imag());
                const float m = std::max(ai, aq);
                if (m > st_peak) st_peak = m;
                if (m > 0.98f) st_clip++;
                st_dci += buf[i].real();
                st_dcq += buf[i].imag();
                st_n++;
            }
            // averaged power spectrum, ~20 times a second
            const double tn = now_s();
            if (tn - spec_t > 0.05 && n >= (size_t)kSpec) {
                spec_t = tn;
                for (int i = 0; i < kSpec; i++) spec_buf[(size_t)i] = buf[(size_t)i] * spec_win[(size_t)i];
                spec_fft.execute(spec_buf.data(), spec_buf.data());
                if (spec_avg.size() != (size_t)kSpec) spec_avg.assign((size_t)kSpec, 0.f);
                const float a = spec_avg[0] == 0.f ? 1.f : 0.25f;
                for (int i = 0; i < kSpec; i++) {
                    const int k = (i + kSpec / 2) % kSpec;  // DC to the middle
                    const float pw = std::norm(spec_buf[(size_t)k]) / (float)(win_pow * kSpec);
                    spec_avg[(size_t)i] += a * (pw - spec_avg[(size_t)i]);
                }
                if (tn - spec_copy_t > 0.095) {
                    spec_copy_t = tn;
                    std::lock_guard<std::mutex> lk(m_);
                    diag_.spectrum_db.resize(spec_avg.size());
                    for (size_t i = 0; i < spec_avg.size(); i++)
                        diag_.spectrum_db[i] = (float)(10 * std::log10(std::max(1e-14f, spec_avg[i])));
                    diag_.spec_seq++;
                }
            }
        }

        if (mode == 0) {
            // standard detection on the first ~0.12 s
            det.insert(det.end(), buf.begin(), buf.begin() + n);
            if ((double)det.size() < fs * 0.12) continue;
            double off = 0;
            double score = atsc1_pilot_score(det.data(), det.size(), fs, &off);
            mode = score >= 18.0 && std::fabs(off) < 150e3 ? 1 : 3;
        }
        if (mode == 1 && !a1) {
            Atsc1Options o;
            const int g = gen;
            a1 = std::make_unique<Atsc1Receiver>(fs, o, [this, g](const uint8_t* pkt, bool tei) {
                if (!tei && on_ts) on_ts(g, pkt);
                if (tei) {
                    std::lock_guard<std::mutex> lk(m_);
                    sig_.errors++;
                }
            });
            a1->set_diag(diag_on_);
            if (!det.empty()) a1->process(det.data(), det.size());
            det.clear();
            det.shrink_to_fit();
            continue;
        }
        if (mode == 3 && !a3) {
            Atsc3Options o;
            o.own_ip = false;  // the engine parses the IP packets (LLS, ROUTE)
            a3 = std::make_unique<Atsc3Receiver>(fs, o);
            a3->set_diag(diag_on_);
            const int g = gen;
            a3->on_ts_packet = [this, g](const uint8_t* pkt) {
                if (on_ts) on_ts(g, pkt);
            };
            a3->on_ip_packet = [this, g](const uint8_t* ip, size_t len) {
                if (on_ip) on_ip(g, ip, len);
            };
            if (!det.empty()) a3->process(det.data(), det.size());
            det.clear();
            det.shrink_to_fit();
            continue;
        }
        if (a1) a1->process(buf.data(), n);
        else if (a3) a3->process(buf.data(), n);

        // ---- status
        double t = now_s();
        if (t - last_stat > 0.25) {
            last_stat = t;
            std::lock_guard<std::mutex> lk(m_);
            sig_.since_tune = t - t_tune;
            if (level_n) sig_.level_dbfs = 10 * std::log10(std::max(1e-12, level_acc / level_n));
            if (diag_on_) {
                TunerDiag& d = diag_;
                d.sample_rate = fs;
                d.center_hz = sig_.freq_hz;
                d.rms_dbfs = sig_.level_dbfs;
                if (st_n) {
                    d.peak = st_peak;
                    d.clip_pct = 100.0 * (double)st_clip / (double)st_n;
                    d.dc_i = st_dci / (double)st_n;
                    d.dc_q = st_dcq / (double)st_n;
                }
                st_peak = st_dci = st_dcq = 0;
                st_n = st_clip = 0;
                d.demod = a1 ? 1 : a3 ? 3 : 0;
                if (a1) d.a1 = a1->diag();
                if (a3) d.a3 = a3->diag();
            }
            level_acc = 0;
            level_n = 0;
            if (a1) {
                Atsc1Status s = a1->status();
                if (diag_on_) diag_.st1 = s;
                sig_.standard = 1;
                sig_.locked = s.field_locked && s.packets > 0;
                sig_.snr_db = s.snr_db;
                sig_.cfo_hz = s.pilot_offset_hz;
                sig_.ppm = s.symbol_rate_ppm;
                sig_.packets = s.packets;
                sig_.errors = s.uncorrectable;
                char b[160];
                snprintf(b, sizeof b, "8-VSB %s%s%s, %llu packets, %llu corrected",
                         s.pilot_locked ? "pilot" : "no pilot", s.seg_locked ? " + segment sync" : "",
                         s.field_locked ? " + field sync" : "", (unsigned long long)s.packets,
                         (unsigned long long)s.corrected);
                sig_.detail = b;
                if (!s.pilot_locked && sig_.since_tune > 2.0) sig_.standard = hint == 1 ? 1 : -1;
            } else if (a3) {
                Atsc3Status s = a3->status();
                if (diag_on_) diag_.st3 = s;
                sig_.standard = s.bootstrap_found ? 3 : (sig_.since_tune > 2.5 && hint != 3 ? -1 : 0);
                if (hint == 3 && !s.bootstrap_found) sig_.standard = 3;
                sig_.snr_db = s.snr_db;
                sig_.cfo_hz = s.cfo_hz;
                sig_.ppm = s.clock_ppm;
                uint64_t blk = 0, ok = 0;
                std::string pl;
                for (auto& x : s.plps) {
                    blk += x.blocks;
                    ok += x.blocks_ok;
                    char b[64];
                    snprintf(b, sizeof b, "%sPLP%d %llu/%llu", pl.empty() ? "" : ", ", x.id,
                             (unsigned long long)x.blocks_ok, (unsigned long long)x.blocks);
                    pl += b;
                }
                sig_.packets = ok;
                sig_.errors = blk - ok;
                sig_.locked = s.frames > 0 && ok > 0;
                char b[200];
                snprintf(b, sizeof b, "OFDM: %llu frames (%llu L1 errors)%s%s", (unsigned long long)s.frames,
                         (unsigned long long)s.l1_fail, pl.empty() ? "" : "; FEC ", pl.c_str());
                sig_.detail = b;
            }
        }
    }
    a1.reset();
    a3.reset();
}

// Replay a transport stream as if it came from the ATSC 1.0 demodulator.
void Tuner::run_virtual_ts(int gen, const std::string& path) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return;
    const double pps = 19392658.0 / 8 / 188;  // packets per second
    std::vector<uint8_t> b(188 * 64);
    const double t0 = now_s();
    uint64_t sent = 0;
    {
        std::lock_guard<std::mutex> lk(m_);
        sig_.source = "virtual TS " + path;
        sig_.standard = 1;
        sig_.snr_db = 30;
        sig_.detail = "virtual: transport stream replay";
    }
    while (run_ && !pending()) {
        double ahead = (double)sent / pps - (now_s() - t0);
        if (ahead > 0.01) {
            std::unique_lock<std::mutex> lk(m_);
            cv_.wait_for(lk, std::chrono::microseconds((int64_t)(ahead * 1e6)));
            continue;
        }
        size_t got = fread(b.data(), 188, 64, f);
        if (got == 0) {
            rewind(f);
            continue;
        }
        for (size_t i = 0; i < got; i++)
            if (b[i * 188] == 0x47 && on_ts) on_ts(gen, &b[i * 188]);
        sent += got;
        std::lock_guard<std::mutex> lk(m_);
        sig_.packets += got;
        sig_.locked = true;
        sig_.since_tune = now_s() - t0;
    }
    fclose(f);
}

// Replay a pcap of ATSC 3.0 IP traffic with its timing: as written by
// atscrx --pcap (raw IPv4), or captured elsewhere (Ethernet, Linux cooked).
void Tuner::run_virtual_pcap(int gen, const std::string& path) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return;
    uint8_t gh[24];
    if (fread(gh, 1, 24, f) != 24) {
        fclose(f);
        return;
    }
    uint32_t magic;
    memcpy(&magic, gh, 4);
    const bool swapped = magic == 0xd4c3b2a1u || magic == 0x4d3cb2a1u;
    const bool nanos = magic == 0xa1b23c4du || magic == 0x4d3cb2a1u;
    auto u32 = [&](const uint8_t* p) {
        uint32_t v;
        memcpy(&v, p, 4);
        return swapped ? __builtin_bswap32(v) : v;
    };
    const uint32_t linktype = u32(gh + 20) & 0xffff;
    if (magic != 0xa1b2c3d4u && magic != 0xa1b23c4du && !swapped) {
        std::lock_guard<std::mutex> lk(m_);
        sig_.detail = "not a pcap file (pcapng is not supported): " + path;
        sig_.standard = -1;
        fclose(f);
        return;
    }
    {
        std::lock_guard<std::mutex> lk(m_);
        sig_.source = "virtual pcap " + path;
        sig_.standard = 3;
        sig_.snr_db = 30;
        sig_.detail = "virtual: ATSC 3.0 IP replay";
    }
    // where the IPv4 packet starts in a record, or -1 to skip it
    auto ip_offset = [&](const uint8_t* p, size_t n) -> long {
        switch (linktype) {
            case 101:  // RAW
            case 228:  // IPV4
                return n >= 20 && (p[0] >> 4) == 4 ? 0 : -1;
            case 0: {  // BSD loopback: 4-byte address family
                return n >= 24 && (p[4] >> 4) == 4 ? 4 : -1;
            }
            case 1: {  // Ethernet, with optional VLAN tags
                size_t o = 12;
                while (o + 2 <= n && (((p[o] << 8) | p[o + 1]) == 0x8100 || ((p[o] << 8) | p[o + 1]) == 0x88a8)) o += 4;
                return o + 2 <= n && ((p[o] << 8) | p[o + 1]) == 0x0800 ? (long)(o + 2) : -1;
            }
            case 113:  // Linux cooked capture
                return n >= 36 && ((p[14] << 8) | p[15]) == 0x0800 ? 16 : -1;
            case 276:  // Linux cooked capture v2
                return n >= 40 && ((p[0] << 8) | p[1]) == 0x0800 ? 20 : -1;
            default: return -1;
        }
    };
    std::vector<uint8_t> pkt(262144);
    double t0 = now_s(), first = -1, loop_off = 0, last_ts = 0;
    uint64_t in_pass = 0;
    while (run_ && !pending()) {
        uint8_t rh[16];
        uint32_t incl = 0;
        if (fread(rh, 1, 16, f) != 16 || (incl = u32(rh + 8)) > pkt.size() || fread(pkt.data(), 1, incl, f) != incl) {
            // end of the file (or a damaged record): loop
            if (in_pass == 0) {
                std::lock_guard<std::mutex> lk(m_);
                sig_.detail = "no usable packets in " + path;
                break;
            }
            fseek(f, 24, SEEK_SET);
            if (on_restart) on_restart(gen);
            loop_off += last_ts - first + 0.05;
            first = -1;
            in_pass = 0;
            continue;
        }
        const double ts = u32(rh) + u32(rh + 4) * (nanos ? 1e-9 : 1e-6);
        const long off = ip_offset(pkt.data(), incl);
        if (off < 0) continue;
        in_pass++;
        if (first < 0) {
            first = ts;
            if (loop_off == 0) t0 = now_s();
        }
        last_ts = ts;
        double due = t0 + loop_off + (ts - first);
        while (run_ && !pending() && now_s() < due) {
            std::unique_lock<std::mutex> lk(m_);
            cv_.wait_for(lk, std::chrono::microseconds((int64_t)std::max(100.0, (due - now_s()) * 1e6)));
        }
        if (on_ip) on_ip(gen, pkt.data() + off, incl - (size_t)off);
        std::lock_guard<std::mutex> lk(m_);
        sig_.packets++;
        sig_.locked = true;
        sig_.since_tune = now_s() - t0;
    }
    fclose(f);
}

}  // namespace tv
