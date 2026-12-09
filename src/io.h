// SPDX-License-Identifier: GPL-3.0-or-later
// Sample sources (Airspy, IQ files) and byte sinks (file/stdout/UDP).
#pragma once

#include "common.h"

#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>

namespace atscrx {

// ---------------------------------------------------------------------------
class IqSource {
public:
    virtual ~IqSource() = default;
    virtual bool start() = 0;
    virtual void stop() {}
    // Blocking read of up to n samples. Returns 0 at end of stream.
    virtual size_t read(cf32* out, size_t n) = 0;
    virtual double sample_rate() const = 0;
    virtual double center_freq() const { return 0; }
    virtual std::string describe() const = 0;
    virtual uint64_t dropped() const { return 0; }
    // retune (Airspy); queued samples from the old frequency are discarded
    virtual bool set_frequency(double hz) {
        (void)hz;
        return false;
    }
    virtual void flush() {}
};

enum class SampleFormat { CF32, CS16, CS8, CU8 };
bool parse_sample_format(const std::string& s, SampleFormat& f);

class FileSource : public IqSource {
public:
    FileSource(const std::string& path, SampleFormat fmt, double rate, bool loop = false);
    ~FileSource() override;
    bool start() override;
    size_t read(cf32* out, size_t n) override;
    double sample_rate() const override { return rate_; }
    std::string describe() const override;

private:
    std::string path_;
    SampleFormat fmt_;
    double rate_;
    bool loop_;
    FILE* fp_ = nullptr;
    std::vector<uint8_t> raw_;
};

struct AirspyConfig {
    uint64_t serial = 0;           // 0 = first device
    double sample_rate = 10e6;     // 10e6 (unofficial on the Mini), 6e6, 3e6
    double freq_hz = 0;
    int linearity_gain = -1;       // 0..21 preset, -1 = unused
    int sensitivity_gain = -1;     // 0..21 preset
    int lna_gain = -1, mixer_gain = -1, vga_gain = -1;  // manual (0..14/15)
    bool lna_agc = false, mixer_agc = false;
    bool bias_tee = false;
    bool packing = true;           // 12-bit packing over USB
};

// Creates an Airspy source; returns nullptr (with an error logged) if the
// build has no libairspy or the device cannot be opened.
std::unique_ptr<IqSource> make_airspy_source(const AirspyConfig& cfg);
bool airspy_available();
// "libairspy 1.0.10, 1 device connected", or why there is no Airspy support
std::string airspy_describe();
// change the gain settings of a running Airspy source (no-op for other sources)
void airspy_apply_gains(IqSource* src, const AirspyConfig& cfg);

// ---------------------------------------------------------------------------
class ByteSink {
public:
    virtual ~ByteSink() = default;
    virtual void write(const uint8_t* p, size_t n) = 0;
    virtual void flush() {}
};

// "-" = stdout, "udp://host:port" = UDP datagrams (7 TS packets each), else file
std::unique_ptr<ByteSink> make_byte_sink(const std::string& spec);

// Raw IQ recorder (interleaved int16)
class IqRecorder {
public:
    explicit IqRecorder(const std::string& path);
    ~IqRecorder();
    void write(const cf32* p, size_t n);
    bool ok() const { return fp_ != nullptr; }

private:
    FILE* fp_ = nullptr;
    std::vector<int16_t> tmp_;
};

}  // namespace atscrx
