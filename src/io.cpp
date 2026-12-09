// SPDX-License-Identifier: GPL-3.0-or-later
#include "io.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <thread>

#ifdef HAVE_LIBAIRSPY
#include <libairspy/airspy.h>
#endif

namespace atscrx {

bool parse_sample_format(const std::string& s, SampleFormat& f) {
    if (s == "cf32" || s == "fc32" || s == "cfile") f = SampleFormat::CF32;
    else if (s == "cs16" || s == "sc16" || s == "s16") f = SampleFormat::CS16;
    else if (s == "cs8" || s == "sc8" || s == "s8") f = SampleFormat::CS8;
    else if (s == "cu8" || s == "u8") f = SampleFormat::CU8;
    else return false;
    return true;
}

// ===========================================================================
FileSource::FileSource(const std::string& path, SampleFormat fmt, double rate, bool loop)
    : path_(path), fmt_(fmt), rate_(rate), loop_(loop) {}

FileSource::~FileSource() {
    if (fp_ && fp_ != stdin) fclose(fp_);
}

bool FileSource::start() {
    fp_ = (path_ == "-") ? stdin : fopen(path_.c_str(), "rb");
    if (!fp_) {
        LOGE("cannot open input file '%s'", path_.c_str());
        return false;
    }
    return true;
}

std::string FileSource::describe() const {
    static const char* names[] = {"cf32", "cs16", "cs8", "cu8"};
    char b[512];
    snprintf(b, sizeof b, "file %s (%s, %.6f MS/s)", path_.c_str(), names[(int)fmt_], rate_ / 1e6);
    return b;
}

size_t FileSource::read(cf32* out, size_t n) {
    if (!fp_ || g_stop) return 0;
    size_t bps = fmt_ == SampleFormat::CF32 ? 8 : fmt_ == SampleFormat::CS16 ? 4 : 2;
    raw_.resize(n * bps);
    size_t got = fread(raw_.data(), bps, n, fp_);
    if (got == 0 && loop_ && fp_ != stdin) {
        rewind(fp_);
        got = fread(raw_.data(), bps, n, fp_);
    }
    switch (fmt_) {
        case SampleFormat::CF32: memcpy(out, raw_.data(), got * 8); break;
        case SampleFormat::CS16: {
            const int16_t* s = (const int16_t*)raw_.data();
            for (size_t i = 0; i < got; i++) out[i] = cf32(s[2 * i] / 32768.f, s[2 * i + 1] / 32768.f);
            break;
        }
        case SampleFormat::CS8: {
            const int8_t* s = (const int8_t*)raw_.data();
            for (size_t i = 0; i < got; i++) out[i] = cf32(s[2 * i] / 128.f, s[2 * i + 1] / 128.f);
            break;
        }
        case SampleFormat::CU8: {
            const uint8_t* s = raw_.data();
            for (size_t i = 0; i < got; i++)
                out[i] = cf32((s[2 * i] - 127.5f) / 128.f, (s[2 * i + 1] - 127.5f) / 128.f);
            break;
        }
    }
    return got;
}

// ===========================================================================
#ifdef HAVE_LIBAIRSPY
class AirspySource : public IqSource {
public:
    explicit AirspySource(const AirspyConfig& c) : cfg_(c) {}
    ~AirspySource() override { stop(); close(); }

    bool open() {
        int r = airspy_init();
        if (r != AIRSPY_SUCCESS) {
            LOGE("airspy_init failed: %s", airspy_error_name((airspy_error)r));
            return false;
        }
        inited_ = true;
        r = cfg_.serial ? airspy_open_sn(&dev_, cfg_.serial) : airspy_open(&dev_);
        if (r != AIRSPY_SUCCESS) {
            LOGE("cannot open Airspy: %s (is it plugged in? try `airspy_info`)",
                 airspy_error_name((airspy_error)r));
            dev_ = nullptr;
            return false;
        }
        char ver[128] = {0};
        airspy_version_string_read(dev_, ver, sizeof ver - 1);
        LOGI("Airspy: %s", ver);
        // Sample type must be set before the sample rate: libairspy converts a
        // rate that is not in the firmware list into an ADC rate in kHz, which
        // is how the Mini's unofficial 10 MS/s mode is reached.
        airspy_set_sample_type(dev_, AIRSPY_SAMPLE_FLOAT32_IQ);
        uint32_t count = 0;
        airspy_get_samplerates(dev_, &count, 0);
        std::vector<uint32_t> rates(count);
        if (count) airspy_get_samplerates(dev_, rates.data(), count);
        std::string list;
        for (auto v : rates) list += std::to_string(v / 1e6).substr(0, 5) + " ";
        LOGV("Airspy firmware sample rates: %s", list.c_str());
        uint32_t want = (uint32_t)std::llround(cfg_.sample_rate);
        r = airspy_set_samplerate(dev_, want);
        if (r != AIRSPY_SUCCESS) {
            LOGE("Airspy rejected %.1f MS/s; falling back to 6 MS/s", cfg_.sample_rate / 1e6);
            want = 6000000;
            r = airspy_set_samplerate(dev_, want);
            if (r != AIRSPY_SUCCESS) return false;
        }
        rate_ = want;
        bool listed = std::find(rates.begin(), rates.end(), want) != rates.end();
        if (!listed)
            LOGI("Airspy running at %.1f MS/s (not in firmware list; Mini 'unofficial' mode, "
                 "expect a couple of fixed spurs)", rate_ / 1e6);
        if (cfg_.packing) airspy_set_packing(dev_, 1);
        if (cfg_.bias_tee) airspy_set_rf_bias(dev_, 1);
        apply_gains();
        if (cfg_.freq_hz > 0) {
            r = airspy_set_freq(dev_, (uint32_t)std::llround(cfg_.freq_hz));
            if (r != AIRSPY_SUCCESS) {
                LOGE("airspy_set_freq failed");
                return false;
            }
        }
        return true;
    }

    void apply_gains() {
        if (cfg_.lna_gain >= 0 || cfg_.mixer_gain >= 0 || cfg_.vga_gain >= 0 || cfg_.lna_agc ||
            cfg_.mixer_agc) {
            airspy_set_lna_agc(dev_, cfg_.lna_agc ? 1 : 0);
            airspy_set_mixer_agc(dev_, cfg_.mixer_agc ? 1 : 0);
            if (cfg_.lna_gain >= 0 && !cfg_.lna_agc) airspy_set_lna_gain(dev_, (uint8_t)cfg_.lna_gain);
            if (cfg_.mixer_gain >= 0 && !cfg_.mixer_agc)
                airspy_set_mixer_gain(dev_, (uint8_t)cfg_.mixer_gain);
            airspy_set_vga_gain(dev_, (uint8_t)(cfg_.vga_gain >= 0 ? cfg_.vga_gain : 10));
            LOGI("Airspy manual gain: LNA %s, mixer %s, VGA %d",
                 cfg_.lna_agc ? "AGC" : std::to_string(cfg_.lna_gain).c_str(),
                 cfg_.mixer_agc ? "AGC" : std::to_string(cfg_.mixer_gain).c_str(),
                 cfg_.vga_gain >= 0 ? cfg_.vga_gain : 10);
        } else if (cfg_.sensitivity_gain >= 0) {
            airspy_set_sensitivity_gain(dev_, (uint8_t)cfg_.sensitivity_gain);
            LOGI("Airspy sensitivity gain %d", cfg_.sensitivity_gain);
        } else {
            int g = cfg_.linearity_gain >= 0 ? cfg_.linearity_gain : 16;
            airspy_set_linearity_gain(dev_, (uint8_t)g);
            LOGI("Airspy linearity gain %d", g);
        }
    }

    bool start() override {
        if (!dev_) return false;
        int r = airspy_start_rx(dev_, &AirspySource::cb, this);
        if (r != AIRSPY_SUCCESS) {
            LOGE("airspy_start_rx failed: %s", airspy_error_name((airspy_error)r));
            return false;
        }
        running_ = true;
        return true;
    }
    void stop() override {
        if (dev_ && running_) airspy_stop_rx(dev_);
        running_ = false;
        cv_.notify_all();
    }
    void close() {
        if (dev_) airspy_close(dev_);
        dev_ = nullptr;
        if (inited_) airspy_exit();
        inited_ = false;
    }

    size_t read(cf32* out, size_t n) override {
        std::unique_lock<std::mutex> lk(m_);
        while (q_.empty() && running_ && !g_stop)
            cv_.wait_for(lk, std::chrono::milliseconds(200));
        if (q_.empty()) return 0;
        size_t got = 0;
        while (got < n && !q_.empty()) {
            auto& blk = q_.front();
            size_t take = std::min(n - got, blk.size() - front_off_);
            memcpy(out + got, blk.data() + front_off_, take * sizeof(cf32));
            got += take;
            front_off_ += take;
            if (front_off_ == blk.size()) {
                queued_ -= blk.size();
                q_.pop_front();
                front_off_ = 0;
            }
        }
        return got;
    }
    double sample_rate() const override { return rate_; }
    double center_freq() const override { return cfg_.freq_hz; }
    bool set_frequency(double hz) override {
        if (!dev_) return false;
        int r = airspy_set_freq(dev_, (uint32_t)std::llround(hz));
        flush();
        if (r != AIRSPY_SUCCESS) {
            LOGE("airspy_set_freq(%.0f) failed", hz);
            return false;
        }
        cfg_.freq_hz = hz;
        // the tuner PLL needs a moment; drop what arrives during the first ~20 ms
        std::lock_guard<std::mutex> lk(m_);
        discard_ = (size_t)(rate_ * 0.02);
        return true;
    }
    void flush() override {
        std::lock_guard<std::mutex> lk(m_);
        q_.clear();
        queued_ = 0;
        front_off_ = 0;
    }
    void set_gains(const AirspyConfig& c) {
        cfg_.linearity_gain = c.linearity_gain;
        cfg_.sensitivity_gain = c.sensitivity_gain;
        cfg_.lna_gain = c.lna_gain;
        cfg_.mixer_gain = c.mixer_gain;
        cfg_.vga_gain = c.vga_gain;
        cfg_.lna_agc = c.lna_agc;
        cfg_.mixer_agc = c.mixer_agc;
        if (dev_) {
            apply_gains();
            if (c.bias_tee != cfg_.bias_tee) airspy_set_rf_bias(dev_, c.bias_tee ? 1 : 0);
        }
        cfg_.bias_tee = c.bias_tee;
    }
    std::string describe() const override {
        char b[128];
        snprintf(b, sizeof b, "Airspy %.1f MS/s @ %.3f MHz", rate_ / 1e6, cfg_.freq_hz / 1e6);
        return b;
    }
    uint64_t dropped() const override { return dropped_; }

private:
    static int cb(airspy_transfer_t* t) {
        auto* self = (AirspySource*)t->ctx;
        const cf32* s = (const cf32*)t->samples;
        size_t n = (size_t)t->sample_count;
        std::lock_guard<std::mutex> lk(self->m_);
        if (t->dropped_samples) self->dropped_ += t->dropped_samples;
        if (self->discard_) {
            size_t d = std::min(self->discard_, n);
            self->discard_ -= d;
            s += d;
            n -= d;
            if (!n) return 0;
        }
        // bound the queue at ~1 s of samples (80 MB at 10 MS/s)
        if (self->queued_ + n > (size_t)(self->rate_ * 1.0)) {
            self->dropped_ += n;
        } else {
            self->q_.emplace_back(s, s + n);
            self->queued_ += n;
        }
        self->cv_.notify_one();
        return 0;
    }

    AirspyConfig cfg_;
    airspy_device* dev_ = nullptr;
    bool inited_ = false;
    std::atomic<bool> running_{false};
    double rate_ = 0;
    std::mutex m_;
    std::condition_variable cv_;
    std::deque<std::vector<cf32>> q_;
    size_t front_off_ = 0;
    size_t queued_ = 0;
    size_t discard_ = 0;
    uint64_t dropped_ = 0;
};

std::unique_ptr<IqSource> make_airspy_source(const AirspyConfig& cfg) {
    auto s = std::make_unique<AirspySource>(cfg);
    if (!s->open()) return nullptr;
    return s;
}
bool airspy_available() { return true; }
std::string airspy_describe() {
    airspy_lib_version_t v{};
    airspy_lib_version(&v);
    int n = airspy_list_devices(nullptr, 0);
    if (n < 0) n = 0;
    char buf[96];
    snprintf(buf, sizeof buf, "libairspy %u.%u.%u, %d device%s connected", v.major_version, v.minor_version,
             v.revision, n, n == 1 ? "" : "s");
    return buf;
}
void airspy_apply_gains(IqSource* src, const AirspyConfig& cfg) {
    if (auto* a = dynamic_cast<AirspySource*>(src)) a->set_gains(cfg);
}
#else
std::unique_ptr<IqSource> make_airspy_source(const AirspyConfig&) {
    LOGE("this build has no libairspy support (install it with `brew install airspy` and rebuild)");
    return nullptr;
}
bool airspy_available() { return false; }
std::string airspy_describe() { return "built without libairspy"; }
void airspy_apply_gains(IqSource*, const AirspyConfig&) {}
#endif

// ===========================================================================
class FileSink : public ByteSink {
public:
    explicit FileSink(FILE* fp, bool owned) : fp_(fp), owned_(owned) {}
    ~FileSink() override {
        if (fp_) fflush(fp_);
        if (owned_ && fp_) fclose(fp_);
    }
    void write(const uint8_t* p, size_t n) override {
        if (fp_ && fwrite(p, 1, n, fp_) != n) {
            if (!warned_) LOGE("output write failed (pipe closed?)");
            warned_ = true;
        }
    }
    void flush() override { if (fp_) fflush(fp_); }

private:
    FILE* fp_;
    bool owned_;
    bool warned_ = false;
};

class UdpSink : public ByteSink {
public:
    UdpSink(int fd, sockaddr_storage addr, socklen_t len) : fd_(fd), addr_(addr), len_(len) {}
    ~UdpSink() override {
        flush();
        if (fd_ >= 0) ::close(fd_);
    }
    void write(const uint8_t* p, size_t n) override {
        while (n) {
            size_t take = std::min(n, kDgram - buf_.size());
            buf_.insert(buf_.end(), p, p + take);
            p += take;
            n -= take;
            if (buf_.size() == kDgram) flush();
        }
    }
    void flush() override {
        if (buf_.empty()) return;
        sendto(fd_, buf_.data(), buf_.size(), 0, (sockaddr*)&addr_, len_);
        buf_.clear();
    }

private:
    static constexpr size_t kDgram = 7 * 188;
    int fd_;
    sockaddr_storage addr_;
    socklen_t len_;
    std::vector<uint8_t> buf_;
};

std::unique_ptr<ByteSink> make_byte_sink(const std::string& spec) {
    if (spec == "-") return std::make_unique<FileSink>(stdout, false);
    if (spec.rfind("udp://", 0) == 0) {
        std::string hp = spec.substr(6);
        size_t c = hp.rfind(':');
        if (c == std::string::npos) {
            LOGE("UDP output needs udp://host:port");
            return nullptr;
        }
        std::string host = hp.substr(0, c), port = hp.substr(c + 1);
        if (host.empty() || host == "@") host = "127.0.0.1";
        addrinfo hints{}, *res = nullptr;
        hints.ai_socktype = SOCK_DGRAM;
        if (getaddrinfo(host.c_str(), port.c_str(), &hints, &res) != 0 || !res) {
            LOGE("cannot resolve %s", spec.c_str());
            return nullptr;
        }
        int fd = socket(res->ai_family, SOCK_DGRAM, 0);
        if (fd < 0) {
            freeaddrinfo(res);
            LOGE("socket() failed");
            return nullptr;
        }
        int ttl = 1;
        setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
        sockaddr_storage ss{};
        memcpy(&ss, res->ai_addr, res->ai_addrlen);
        socklen_t len = (socklen_t)res->ai_addrlen;
        freeaddrinfo(res);
        return std::make_unique<UdpSink>(fd, ss, len);
    }
    FILE* fp = fopen(spec.c_str(), "wb");
    if (!fp) {
        LOGE("cannot open output '%s'", spec.c_str());
        return nullptr;
    }
    return std::make_unique<FileSink>(fp, true);
}

// ===========================================================================
IqRecorder::IqRecorder(const std::string& path) {
    fp_ = fopen(path.c_str(), "wb");
    if (!fp_) LOGE("cannot open record file '%s'", path.c_str());
}
IqRecorder::~IqRecorder() {
    if (fp_) fclose(fp_);
}
void IqRecorder::write(const cf32* p, size_t n) {
    if (!fp_) return;
    tmp_.resize(2 * n);
    for (size_t i = 0; i < n; i++) {
        float re = std::max(-1.f, std::min(1.f, p[i].real()));
        float im = std::max(-1.f, std::min(1.f, p[i].imag()));
        tmp_[2 * i] = (int16_t)std::lrint(re * 32767.f);
        tmp_[2 * i + 1] = (int16_t)std::lrint(im * 32767.f);
    }
    fwrite(tmp_.data(), sizeof(int16_t), 2 * n, fp_);
}

}  // namespace atscrx
