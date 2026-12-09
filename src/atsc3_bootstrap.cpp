// SPDX-License-Identifier: GPL-3.0-or-later
#include "atsc3_bootstrap.h"

#include "dsp.h"

#include <algorithm>

namespace atscrx {
namespace a3 {

static const int kSeeds[8] = {0x19d, 0x0ed, 0x1e8, 0x0e8, 0x0fb, 0x021, 0x054, 0x0ec};
static const int kZcLen = 1499, kLeftNulls = 275, kBSize = 504, kCSize = 520;

static void make_pn(int seed, std::vector<uint8_t>& pn) {
    pn.resize(kZcLen * 4);
    int sr = seed;
    for (auto& v : pn) {
        int b = ((sr) ^ (sr >> 1) ^ (sr >> 14) ^ (sr >> 15) ^ (sr >> 16)) & 1;
        v = sr & 1;
        sr >>= 1;
        if (b) sr |= 0x8000;
    }
}
static void make_zc(std::vector<cf32>& zc) {
    zc.resize(kZcLen);
    for (int n = 0; n < kZcLen; n++) {
        double a = kPi * 137.0 * (double)(-n * (n + 1)) / 1499.0;
        zc[n] = cf32((float)std::cos(a), (float)std::sin(a));
    }
}
// frequency-domain symbol k (index i <-> subcarrier i-1024)
static void sym_freq(const std::vector<cf32>& zc, const std::vector<uint8_t>& pn, int k, cf32* f) {
    std::fill(f, f + kBsFft, cf32(0, 0));
    int pni = k * (kZcLen / 2);
    int z = 0;
    for (int i = 0; i < kZcLen / 2; i++, z++, pni++) f[z + kLeftNulls] = pn[pni] ? -zc[z] : zc[z];
    f[z + kLeftNulls] = cf32(0, 0);
    z++;
    int rev = pni - 1;
    for (int i = 0; i < kZcLen / 2; i++, z++) f[z + kLeftNulls] = pn[rev--] ? -zc[z] : zc[z];
}
static int reversebits(int b) {
    b = (b & 0xF0) >> 4 | (b & 0x0F) << 4;
    b = (b & 0xCC) >> 2 | (b & 0x33) << 2;
    b = (b & 0xAA) >> 1 | (b & 0x55) << 1;
    return b & 0xff;
}
static int gray_shift(int sb) {
    int m[11], sum = 0;
    for (int i = 0; i < 11; i++) {
        if (i < 2) m[i] = 0;
        else if (i == 2) m[i] = 1;
        else {
            int s = 0;
            for (int k = 0; k <= 10 - i; k++) s += (sb >> k) & 1;
            m[i] = s % 2;
        }
    }
    for (int n = 0, w = 1; n < 11; n++, w <<= 1) sum += m[n] * w;
    return sum;
}
static int shift_to_byte(int rel) {
    int q = (int)std::lround((rel - 4) / 8.0);
    q &= 0xff;
    int m[11] = {0};
    for (int j = 0; j < 8; j++) m[3 + j] = (q >> j) & 1;
    int sb = m[10];
    for (int k = 1; k < 8; k++) sb |= (m[10 - k] ^ m[11 - k]) << k;
    return reversebits(sb);
}

void bootstrap_signal_bytes(int ea, int mttn, int bw, int bsr, int ps, uint8_t sig[3]) {
    sig[0] = (uint8_t)(((ea & 1) << 7) | ((mttn & 0x1f) << 2) | (bw & 3));
    sig[1] = (uint8_t)(((ea >> 1) & 1) << 7 | (bsr & 0x7f));
    sig[2] = (uint8_t)ps;
}

void bootstrap_generate(int ver, const uint8_t sig[3], std::vector<cf32>& out) {
    std::vector<cf32> zc;
    std::vector<uint8_t> pn;
    make_zc(zc);
    make_pn(kSeeds[ver & 7], pn);
    FFT ifft(kBsFft, true);
    out.assign(4 * kBsSym, cf32(0, 0));
    std::vector<cf32> f(kBsFft), t(kBsFft), base(kBsFft), sh(kBsFft);
    int abs_shift = 0;
    cf32* o = out.data();
    const float norm = 1.0f / std::sqrt(1498.0f);
    for (int k = 0; k < 4; k++) {
        sym_freq(zc, pn, k, f.data());
        for (int i = 0; i < kBsFft / 2; i++) {
            t[kBsFft / 2 + i] = f[i];
            t[i] = f[kBsFft / 2 + i];
        }
        ifft.execute(t.data(), base.data());
        if (k != 0) {
            int rel = gray_shift(reversebits(sig[k - 1]));
            abs_shift = ((abs_shift - rel) % kBsFft + kBsFft) % kBsFft;
            for (int i = 0; i < kBsFft; i++) sh[(i + abs_shift) % kBsFft] = base[i];
        } else {
            sh = base;
        }
        float sc = (k == 3) ? -norm : norm;
        for (auto& v : sh) v *= sc;
        cf32 B[kBSize];
        for (int n = 0; n < kBSize; n++) {
            if (k == 0) {
                double a = kTwoPi * (n + kCSize) / 2048.0;
                B[n] = sh[n + kBsFft - kBSize] * cf32((float)std::cos(a), (float)std::sin(a));
            } else {
                double a = -kTwoPi * (n - kCSize) / 2048.0;
                B[n] = sh[n + kBsFft - kCSize] * cf32((float)std::cos(a), (float)std::sin(a));
            }
        }
        if (k == 0) {
            for (int n = 0; n < kCSize; n++) *o++ = sh[n + kBsFft - kCSize];
            for (int n = 0; n < kBsFft; n++) *o++ = sh[n];
            for (int n = 0; n < kBSize; n++) *o++ = B[n];
        } else {
            for (int n = 0; n < kBSize; n++) *o++ = B[n];
            for (int n = 0; n < kCSize; n++) *o++ = sh[n + kBsFft - kCSize];
            for (int n = 0; n < kBsFft; n++) *o++ = sh[n];
        }
    }
}

static PolyInterp& bs_interp() {
    static PolyInterp pi = [] {
        PolyInterp p;
        p.design_sinc(48, 256, 0.5, 8.0);
        return p;
    }();
    return pi;
}

void bootstrap_generate_rate(int ver, const uint8_t sig[3], double rate, std::vector<cf32>& out) {
    std::vector<cf32> b;
    bootstrap_generate(ver, sig, b);
    const double r = rate / kBsRate;
    const int n = (int)std::lround(b.size() * r);
    PolyInterp& pi = bs_interp();
    const int pad = pi.ntaps();
    std::vector<cf32> x(b.size() + 2 * pad, cf32(0, 0));
    std::copy(b.begin(), b.end(), x.begin() + pad);
    out.resize(n);
    // upsampling: interpolate at input times j / r; kernel cutoff at input Nyquist
    for (int j = 0; j < n; j++) {
        double t = j / r + pad;
        int i0 = (int)t;
        out[j] = pi.interp(&x[i0 - pi.history()], (float)(t - i0));
    }
}

// ===========================================================================
BootstrapDetector::BootstrapDetector(double rate) : rate_(rate) {
    r_ = rate / kBsRate;
    L_ = (int)std::lround(kBsFft * r_);
    W_ = (int)std::lround(kCSize * r_);
    sym_ = (int)std::lround(kBsSym * r_);
    len_ = (int)std::lround(4 * kBsSym * r_);
    make_zc(zc_);
    uint8_t sig[3] = {0, 0, 0};
    for (int v = 0; v < 8; v++) {
        make_pn(kSeeds[v], pn_[v]);
        std::vector<cf32> w;
        bootstrap_generate_rate(v, sig, rate, w);
        ref_[v].assign(w.begin(), w.begin() + sym_);
    }
}

void BootstrapDetector::reset_scan() {
    last_ = -1;
    best_m_ = 0;
    best_n_ = -1;
    hold_until_ = -1;
}

void BootstrapDetector::scan(const cf32* buf, int64_t base, int64_t from, int64_t to,
                             std::vector<int64_t>& cands) {
    // metric M(n) = 2|sum x[n+i] x*[n+i+L]| / sum(|x[n+i]|^2 + |x[n+i+L]|^2), i < W
    const int64_t span = to - from;
    if (span <= 0) return;
    const int need = L_ + W_;
    const int B = (int)std::lround(kBSize * r_);
    auto metric_at = [&](int64_t n, cf32* pout) -> double {
        const cf32* x = buf + (n - base);
        double pr = 0, pi = 0, e = 0;
        for (int i = 0; i < W_; i++) {
            cf32 a = x[i], b = x[i + L_];
            pr += a.real() * b.real() + a.imag() * b.imag();
            pi += a.imag() * b.real() - a.real() * b.imag();
            e += std::norm(a) + std::norm(b);
        }
        if (pout) *pout = cf32((float)pr, (float)pi);
        return e > 0 ? 2.0 * std::sqrt(pr * pr + pi * pi) / e : 0.0;
    };
    // sliding computation
    const cf32* x = buf + (from - base);
    double pr = 0, pi = 0, e = 0;
    for (int i = 0; i < W_; i++) {
        cf32 a = x[i], b = x[i + L_];
        pr += a.real() * b.real() + a.imag() * b.imag();
        pi += a.imag() * b.real() - a.real() * b.imag();
        e += std::norm(a) + std::norm(b);
    }
    const double thr = 0.40;
    for (int64_t k = 0; k < span; k++) {
        const int64_t n = from + k;
        if ((k & 4095) == 0 && k) {  // refresh to limit rounding drift
            pr = pi = e = 0;
            const cf32* y = buf + (n - base);
            for (int i = 0; i < W_; i++) {
                cf32 a = y[i], b = y[i + L_];
                pr += a.real() * b.real() + a.imag() * b.imag();
                pi += a.imag() * b.real() - a.real() * b.imag();
                e += std::norm(a) + std::norm(b);
            }
        }
        double m = e > 0 ? 2.0 * std::sqrt(pr * pr + pi * pi) / e : 0.0;
        if (n >= hold_until_) {
            if (m > thr) {
                if (m > best_m_) {
                    best_m_ = m;
                    best_n_ = n;
                }
            } else if (best_n_ >= 0 && n > best_n_ + W_ / 2) {
                // plateau ended: verify the other three bootstrap symbols
                int hits = 0;
                for (int s = 1; s <= 3; s++) {
                    int64_t p = best_n_ + s * sym_ + B;
                    if (p - base + need < 0) continue;
                    if (metric_at(p, nullptr) > thr * 0.8) hits++;
                }
                if (hits >= 2) {
                    cands.push_back(best_n_);
                    hold_until_ = best_n_ + len_;
                }
                best_m_ = 0;
                best_n_ = -1;
            }
        }
        // slide window by one
        const cf32* y = buf + (n - base);
        cf32 a0 = y[0], b0 = y[L_], a1 = y[W_], b1 = y[W_ + L_];
        pr += (a1.real() * b1.real() + a1.imag() * b1.imag()) - (a0.real() * b0.real() + a0.imag() * b0.imag());
        pi += (a1.imag() * b1.real() - a1.real() * b1.imag()) - (a0.imag() * b0.real() - a0.real() * b0.imag());
        e += std::norm(a1) + std::norm(b1) - std::norm(a0) - std::norm(b0);
    }
    (void)need;
}

bool BootstrapDetector::decode(const cf32* buf, int64_t base, int64_t nbuf, int64_t cand, BootstrapInfo& info,
                               const double* cfo_hint) {
    const int B = (int)std::lround(kBSize * r_);
    const int64_t end = base + nbuf;
    // fine timing searches +-24 samples around the candidate
    if (cand - 24 - 16 < base || cand + len_ + 128 > end) return false;
    // CFO from the four C/A correlations
    cf32 P(0, 0);
    for (int s = 0; s < 4; s++) {
        int64_t n = cand + (s ? s * sym_ + B : 0);
        const cf32* x = buf + (n - base);
        for (int i = 0; i < W_; i++) P += x[i] * std::conj(x[i + L_]);
    }
    // fractional part of the carrier offset (unambiguous within +-1/2 subcarrier)
    double cfo = -std::arg(P) * rate_ / (kTwoPi * L_);
    // integer part, in bootstrap subcarriers (3 kHz): from the hint when tracking,
    // otherwise searched by correlating against frequency-shifted references
    const double dfi = rate_ / (kBsFft * r_);
    int kmin = -kIntCfoSearch, kmax = kIntCfoSearch;
    if (cfo_hint) kmin = kmax = (int)std::lround((*cfo_hint - cfo) / dfi);
    // fine timing: cross-correlate with each minor version's sync symbol
    const int span = 24;
    std::vector<cf32> y(sym_ + 2 * span + 8), yk(y.size());
    const int64_t y0 = cand - span;
    auto derotate = [&]() {
        for (size_t i = 0; i < y.size(); i++) {
            double ph = -kTwoPi * cfo * (double)(y0 + (int64_t)i) / rate_;
            y[i] = buf[y0 + (int64_t)i - base] * cf32((float)std::cos(ph), (float)std::sin(ph));
        }
    };
    derotate();
    double best = 0;
    int bl = 0, bv = 0, bk = 0;
    std::vector<double> mag(2 * span + 1);
    for (int ki = kmin; ki <= kmax; ki++) {
        const double w = -kTwoPi * ki * dfi / rate_;
        for (size_t i = 0; i < y.size(); i++) yk[i] = y[i] * cf32((float)std::cos(w * i), (float)std::sin(w * i));
        for (int v = 0; v < 8; v++) {
            for (int l = 0; l <= 2 * span; l += (v == 0 ? 1 : 2)) {
                cf32 c(0, 0);
                for (int k = 0; k < sym_; k += 2) c += yk[l + k] * std::conj(ref_[v][k]);
                double a = std::abs(c);
                if (a > best) {
                    best = a;
                    bl = l;
                    bv = v;
                    bk = ki;
                }
            }
        }
    }
    if (bk != 0) {
        cfo += bk * dfi;
        derotate();
    }
    // precise peak for the chosen version
    for (int l = std::max(0, bl - 3); l <= std::min(2 * span, bl + 3); l++) {
        cf32 c(0, 0);
        for (int k = 0; k < sym_; k++) c += y[l + k] * std::conj(ref_[bv][k]);
        mag[l] = std::abs(c);
    }
    int pk = bl;
    for (int l = std::max(0, bl - 3); l <= std::min(2 * span, bl + 3); l++)
        if (mag[l] > mag[pk]) pk = l;
    double frac = 0;
    if (pk > 0 && pk < 2 * span) {
        double a = mag[pk - 1], b = mag[pk], c = mag[pk + 1];
        double d = a - 2 * b + c;
        if (d < 0) frac = 0.5 * (a - c) / d;
    }
    double eref = 0, ey = 0;
    for (int k = 0; k < sym_; k++) {
        eref += std::norm(ref_[bv][k]);
        ey += std::norm(y[pk + k]);
    }
    double quality = mag[pk] / std::sqrt(std::max(1e-30, eref * ey));
    if (quality < 0.25) return false;
    double t0 = (double)(y0 + pk) + frac;

    // resample the 4 symbols to 6.144 MS/s and read the cyclic shifts
    PolyInterp& pi = bs_interp();
    std::vector<cf32> z(4 * kBsSym);
    for (int j = 0; j < 4 * kBsSym; j++) {
        double t = t0 + j * r_;
        int64_t i0 = (int64_t)std::floor(t);
        double ph = -kTwoPi * cfo * t / rate_;
        int64_t first = i0 - pi.history();
        if (first < base || first + pi.ntaps() > end) return false;
        z[j] = pi.interp(buf + (first - base), (float)(t - i0)) * cf32((float)std::cos(ph), (float)std::sin(ph));
    }
    FFT fft(kBsFft, false), ifft(kBsFft, true);
    std::vector<cf32> f(kBsFft), Y(kBsFft), Z(kBsFft), zt(kBsFft);
    int d[4];
    cf32 cpk[4];
    for (int k = 0; k < 4; k++) {
        int a = k == 0 ? kCSize : k * kBsSym + 1024;
        fft.execute(&z[a], Y.data());
        sym_freq(zc_, pn_[bv], k, f.data());
        for (int i = 0; i < kBsFft; i++) Z[(i + 1024) % kBsFft] = std::conj(f[i]);
        for (int i = 0; i < kBsFft; i++) Z[i] *= Y[i];
        ifft.execute(Z.data(), zt.data());
        int bi = 0;
        float bm = -1;
        for (int i = 0; i < kBsFft; i++)
            if (std::norm(zt[i]) > bm) {
                bm = std::norm(zt[i]);
                bi = i;
            }
        d[k] = bi;
        cpk[k] = zt[bi];
    }
    int d0 = d[0] > kBsFft / 2 ? d[0] - kBsFft : d[0];
    int absv[4] = {0, 0, 0, 0};
    for (int k = 1; k < 4; k++) absv[k] = ((d[k] - d[0]) % kBsFft + kBsFft) % kBsFft;
    // the last symbol is phase-inverted
    bool inv3 = (cpk[3] * std::conj(cpk[0])).real() < 0;
    bool inv1 = (cpk[1] * std::conj(cpk[0])).real() < 0;
    bool inv2 = (cpk[2] * std::conj(cpk[0])).real() < 0;
    if (!inv3 || inv1 || inv2) {
        LOGD("ATSC3: bootstrap polarity check failed (%d %d %d)", inv1, inv2, inv3);
        return false;
    }
    uint8_t sig[3];
    for (int k = 1; k < 4; k++) {
        int rel = ((absv[k - 1] - absv[k]) % kBsFft + kBsFft) % kBsFft;
        sig[k - 1] = (uint8_t)shift_to_byte(rel);
    }
    info.minor_version = bv;
    info.ea_wake_up = ((sig[0] >> 7) & 1) | (((sig[1] >> 7) & 1) << 1);
    info.min_time_to_next = (sig[0] >> 2) & 0x1f;
    info.system_bandwidth = sig[0] & 3;
    info.bsr = sig[1] & 0x7f;
    info.preamble_structure = sig[2];
    info.t0 = t0 + d0 * r_;
    info.cfo_hz = cfo;
    info.quality = quality;
    return true;
}

}  // namespace a3
}  // namespace atscrx
