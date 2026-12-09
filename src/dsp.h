// SPDX-License-Identifier: GPL-3.0-or-later
// Core DSP building blocks: FFT, filter design, polyphase interpolation.
#pragma once

#include "common.h"

#include <memory>

namespace atscrx {

// ---------------------------------------------------------------------------
// Complex FFT (power-of-two sizes). Uses Accelerate/vDSP on Apple platforms.
class FFT {
public:
    FFT(int n, bool inverse);
    ~FFT();
    FFT(const FFT&) = delete;
    FFT& operator=(const FFT&) = delete;
    int size() const { return n_; }
    // in and out may alias. Unnormalized (inverse does not divide by n).
    void execute(const cf32* in, cf32* out);

private:
    int n_;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ---------------------------------------------------------------------------
// Filter design helpers
double bessel_i0(double x);
double kaiser(double x, double half_width, double beta);   // x in [-hw, hw]
// Root-raised-cosine impulse value at time t (in units of the symbol period).
double rrc_value(double t, double alpha);

// Windowed-sinc low-pass FIR (real taps), cutoff as a fraction of the sample
// rate (0..0.5), unity DC gain.
std::vector<float> design_lowpass(int ntaps, double cutoff, double kaiser_beta = 7.0);

// ---------------------------------------------------------------------------
// Polyphase interpolator. Evaluates a band-limited continuous-time kernel
// h(tau) (tau in input-sample units) at arbitrary fractional positions:
//     y(n + mu) = sum_i x[n - N/2 + 1 + i] * h(mu + N/2 - 1 - i)
class PolyInterp {
public:
    PolyInterp() = default;
    // kernel(tau) returns the (unnormalized) kernel value; it is windowed with
    // a Kaiser window of half-width N/2 and each phase is normalized to unit DC
    // gain.
    template <class F>
    void design(int ntaps, int nphases, F kernel, double kaiser_beta = 6.0) {
        ntaps_ = ntaps;
        nphases_ = nphases;
        taps_.assign((size_t)(nphases + 1) * ntaps, 0.f);
        for (int p = 0; p <= nphases; p++) {
            double mu = (double)p / nphases;
            double sum = 0;
            std::vector<double> t(ntaps);
            for (int i = 0; i < ntaps; i++) {
                double tau = mu + ntaps / 2 - 1 - i;
                t[i] = kernel(tau) * kaiser(tau, ntaps / 2.0, kaiser_beta);
                sum += t[i];
            }
            for (int i = 0; i < ntaps; i++) taps_[(size_t)p * ntaps + i] = (float)(t[i] / sum);
        }
    }
    void design_sinc(int ntaps, int nphases, double cutoff /*fraction of fs*/, double beta = 6.0);

    int ntaps() const { return ntaps_; }
    int nphases() const { return nphases_; }
    // Index of the first input sample used for an output at integer position n.
    int history() const { return ntaps_ / 2 - 1; }

    // x must point at sample (n - N/2 + 1); mu in [0,1)
    inline cf32 interp(const cf32* x, float mu) const {
        int p = (int)(mu * nphases_ + 0.5f);
        const float* h = &taps_[(size_t)p * ntaps_];
        float re0 = 0, im0 = 0, re1 = 0, im1 = 0;
        int i = 0;
        for (; i + 1 < ntaps_; i += 2) {
            re0 += h[i] * x[i].real();
            im0 += h[i] * x[i].imag();
            re1 += h[i + 1] * x[i + 1].real();
            im1 += h[i + 1] * x[i + 1].imag();
        }
        for (; i < ntaps_; i++) {
            re0 += h[i] * x[i].real();
            im0 += h[i] * x[i].imag();
        }
        return cf32(re0 + re1, im0 + im1);
    }

private:
    int ntaps_ = 0;
    int nphases_ = 0;
    std::vector<float> taps_;
};

// ---------------------------------------------------------------------------
// Streaming arbitrary-ratio complex resampler built on PolyInterp. The ratio
// (input samples per output sample) can be adjusted on the fly; time offsets
// can be injected for timing loops.
class Resampler {
public:
    Resampler() = default;
    // in_rate/out_rate; passband: one-sided bandwidth (Hz) to preserve
    void init(double in_rate, double out_rate, double passband_hz);
    void set_ratio(double r) { step_ = r; }
    double ratio() const { return step_; }
    void nudge(double input_samples) { t_ += input_samples; }
    // Push input, produce output; returns number of outputs appended.
    size_t process(const cf32* in, size_t n, std::vector<cf32>& out);
    void reset();
    // Input-sample position (absolute, since reset) of the next output sample.
    double next_output_position() const { return base_ + t_ + pi_.history(); }

private:
    PolyInterp pi_;
    std::vector<cf32> buf_;
    double t_ = 0;      // position of next output relative to buf_[hist]
    double step_ = 1;
    double base_ = 0;   // absolute input index of buf_[hist]
};

// Simple helper: real FIR filter on complex data (direct form, for small jobs)
void fir_filter(const std::vector<float>& taps, const cf32* in, size_t n, cf32* out,
                std::vector<cf32>& state);

}  // namespace atscrx
