// SPDX-License-Identifier: GPL-3.0-or-later
#include "dsp.h"

#include <algorithm>
#include <stdexcept>

#if defined(__APPLE__) && defined(HAVE_ACCELERATE)
#include <Accelerate/Accelerate.h>
#define ATSCRX_USE_VDSP 1
#endif

namespace atscrx {

// ===========================================================================
// FFT
#ifdef ATSCRX_USE_VDSP
struct FFT::Impl {
    vDSP_DFT_Setup setup = nullptr;
    std::vector<float> ir, ii, orr, oi;
};

FFT::FFT(int n, bool inverse) : n_(n), impl_(new Impl) {
    impl_->setup = vDSP_DFT_zop_CreateSetup(nullptr, (vDSP_Length)n,
                                            inverse ? vDSP_DFT_INVERSE : vDSP_DFT_FORWARD);
    if (!impl_->setup) throw std::runtime_error("vDSP DFT setup failed");
    impl_->ir.resize(n);
    impl_->ii.resize(n);
    impl_->orr.resize(n);
    impl_->oi.resize(n);
}
FFT::~FFT() {
    if (impl_ && impl_->setup) vDSP_DFT_DestroySetup(impl_->setup);
}
void FFT::execute(const cf32* in, cf32* out) {
    Impl& m = *impl_;
    DSPSplitComplex sc{m.ir.data(), m.ii.data()};
    vDSP_ctoz((const DSPComplex*)in, 2, &sc, 1, (vDSP_Length)n_);
    vDSP_DFT_Execute(m.setup, m.ir.data(), m.ii.data(), m.orr.data(), m.oi.data());
    DSPSplitComplex so{m.orr.data(), m.oi.data()};
    vDSP_ztoc(&so, 1, (DSPComplex*)out, 2, (vDSP_Length)n_);
}
#else
// Portable iterative radix-2 FFT with precomputed twiddles.
struct FFT::Impl {
    std::vector<cf32> tw;      // n/2 twiddles
    std::vector<int> rev;      // bit reversal permutation
    std::vector<cf32> work;
};

FFT::FFT(int n, bool inverse) : n_(n), impl_(new Impl) {
    if (n < 2 || (n & (n - 1))) throw std::runtime_error("FFT size must be a power of two");
    int bits = 0;
    while ((1 << bits) < n) bits++;
    impl_->rev.resize(n);
    for (int i = 0; i < n; i++) {
        int r = 0;
        for (int b = 0; b < bits; b++)
            if (i & (1 << b)) r |= 1 << (bits - 1 - b);
        impl_->rev[i] = r;
    }
    impl_->tw.resize(n / 2);
    double sgn = inverse ? 1.0 : -1.0;
    for (int k = 0; k < n / 2; k++) {
        double a = sgn * kTwoPi * k / n;
        impl_->tw[k] = cf32((float)std::cos(a), (float)std::sin(a));
    }
    impl_->work.resize(n);
}
FFT::~FFT() = default;

void FFT::execute(const cf32* in, cf32* out) {
    Impl& m = *impl_;
    const int n = n_;
    cf32* w = m.work.data();
    for (int i = 0; i < n; i++) w[m.rev[i]] = in[i];
    // first stage (len 2) without multiplies
    for (int i = 0; i < n; i += 2) {
        cf32 a = w[i], b = w[i + 1];
        w[i] = a + b;
        w[i + 1] = a - b;
    }
    for (int len = 4; len <= n; len <<= 1) {
        int half = len >> 1;
        int step = n / len;
        for (int i = 0; i < n; i += len) {
            cf32* p = w + i;
            cf32* q = w + i + half;
            for (int k = 0; k < half; k++) {
                const cf32 t = m.tw[k * step];
                float br = q[k].real() * t.real() - q[k].imag() * t.imag();
                float bi = q[k].real() * t.imag() + q[k].imag() * t.real();
                float ar = p[k].real(), ai = p[k].imag();
                p[k] = cf32(ar + br, ai + bi);
                q[k] = cf32(ar - br, ai - bi);
            }
        }
    }
    if (out != w) std::copy(w, w + n, out);
}
#endif

// ===========================================================================
// Filter design
double bessel_i0(double x) {
    double sum = 1.0, term = 1.0, y = x * x / 4.0;
    for (int k = 1; k < 60; k++) {
        term *= y / ((double)k * k);
        sum += term;
        if (term < 1e-12 * sum) break;
    }
    return sum;
}

double kaiser(double x, double hw, double beta) {
    double r = x / hw;
    if (r <= -1.0 || r >= 1.0) return 0.0;
    return bessel_i0(beta * std::sqrt(1.0 - r * r)) / bessel_i0(beta);
}

double rrc_value(double t, double a) {
    const double eps = 1e-9;
    if (std::fabs(t) < eps) return 1.0 - a + 4.0 * a / kPi;
    if (a > 0 && std::fabs(std::fabs(t) - 1.0 / (4.0 * a)) < 1e-7) {
        return a / std::sqrt(2.0) *
               ((1 + 2 / kPi) * std::sin(kPi / (4 * a)) + (1 - 2 / kPi) * std::cos(kPi / (4 * a)));
    }
    double num = std::sin(kPi * t * (1 - a)) + 4 * a * t * std::cos(kPi * t * (1 + a));
    double den = kPi * t * (1 - (4 * a * t) * (4 * a * t));
    return num / den;
}

std::vector<float> design_lowpass(int ntaps, double cutoff, double beta) {
    std::vector<double> h(ntaps);
    double c = (ntaps - 1) / 2.0, sum = 0;
    for (int i = 0; i < ntaps; i++) {
        double t = i - c;
        double s = (std::fabs(t) < 1e-12) ? 2 * cutoff : std::sin(kTwoPi * cutoff * t) / (kPi * t);
        h[i] = s * kaiser(t, c + 1, beta);
        sum += h[i];
    }
    std::vector<float> out(ntaps);
    for (int i = 0; i < ntaps; i++) out[i] = (float)(h[i] / sum);
    return out;
}

void PolyInterp::design_sinc(int ntaps, int nphases, double cutoff, double beta) {
    design(ntaps, nphases,
           [cutoff](double tau) {
               double x = 2.0 * cutoff * tau;
               return std::fabs(x) < 1e-12 ? 1.0 : std::sin(kPi * x) / (kPi * x);
           },
           beta);
}

// ===========================================================================
// Resampler
void Resampler::init(double in_rate, double out_rate, double passband_hz) {
    step_ = in_rate / out_rate;
    // Transition band available between the passband edge and the first image
    // (input rate) or output Nyquist, whichever is tighter.
    double nyq = std::min(in_rate, out_rate) / 2.0;
    double trans = std::max(0.08 * in_rate, 2.0 * (nyq - passband_hz));
    double cutoff = std::min(0.5, (passband_hz + trans / 2) / in_rate);
    int ntaps = (int)std::ceil(4.0 * in_rate / trans);
    ntaps = std::max(8, std::min(96, ntaps + (ntaps & 1)));
    pi_.design_sinc(ntaps, 512, cutoff, 7.0);
    reset();
}

void Resampler::reset() {
    buf_.assign(pi_.ntaps(), cf32(0, 0));
    t_ = 0;
    base_ = -(double)pi_.ntaps();
}

size_t Resampler::process(const cf32* in, size_t n, std::vector<cf32>& out) {
    const int N = pi_.ntaps();
    buf_.insert(buf_.end(), in, in + n);
    size_t produced = 0;
    // output at position p (relative to buf_[hist]) needs buf_[floor(p) .. floor(p)+N-1]
    // relative to buf_[0] => require floor(p) + N <= buf_.size()
    const double limit = (double)buf_.size() - N;
    while (t_ < limit) {
        double fl = std::floor(t_);
        int ni = (int)fl;
        float mu = (float)(t_ - fl);
        out.push_back(pi_.interp(&buf_[ni], mu));
        produced++;
        t_ += step_;
    }
    // drop consumed samples, keep enough history
    int drop = std::max(0, (int)std::floor(t_));
    drop = std::min<int>(drop, (int)buf_.size() - N);
    if (drop > 0) {
        buf_.erase(buf_.begin(), buf_.begin() + drop);
        t_ -= drop;
        base_ += drop;
    }
    return produced;
}

void fir_filter(const std::vector<float>& taps, const cf32* in, size_t n, cf32* out,
                std::vector<cf32>& state) {
    const size_t L = taps.size();
    if (state.size() != L - 1) state.assign(L - 1, cf32(0, 0));
    std::vector<cf32> buf(state);
    buf.insert(buf.end(), in, in + n);
    for (size_t i = 0; i < n; i++) {
        float re = 0, im = 0;
        const cf32* x = &buf[i];
        for (size_t k = 0; k < L; k++) {
            re += taps[L - 1 - k] * x[k].real();
            im += taps[L - 1 - k] * x[k].imag();
        }
        out[i] = cf32(re, im);
    }
    state.assign(buf.end() - (L - 1), buf.end());
}

}  // namespace atscrx
