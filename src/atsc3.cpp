// SPDX-License-Identifier: GPL-3.0-or-later
//
// ATSC 3.0 receiver.
//
//   IQ -> resample to the baseband rate (6.912 MS/s for 6 MHz)
//      -> bootstrap detection / decode (A/321)
//      -> preamble OFDM symbols -> L1-Basic, L1-Detail (A/322 9)
//      -> subframe OFDM symbols: channel estimation from scattered/continual
//         pilots, common phase + timing drift tracking, equalization,
//         frequency deinterleaving, SBS null cell removal
//      -> PLP cells -> time deinterleaving (CTI/HTI) -> FEC blocks
//      -> worker pool: demap, bit deinterleave, LDPC (SIMD over 8 blocks), BCH/CRC
//      -> baseband packets -> ALP -> IPv4/UDP (pcap, UDP re-send, LLS/SLT)
//                                  -> MPEG-2 TS (ALP packet type 7)
#include "atsc3.h"

#include "atsc3_alp.h"
#include "atsc3_bootstrap.h"
#include "atsc3_fec.h"
#include "atsc3_frame.h"
#include "atsc3_l1.h"
#include "atsc3_phy.h"
#include "atsc3_mmt.h"
#include "atsc3_route.h"
#include "dsp.h"

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <thread>

namespace atscrx {

using namespace a3;

namespace {

// ---------------------------------------------------------------------------
struct LayoutCache {
    std::map<uint64_t, std::unique_ptr<SymbolLayout>> m;
    const SymbolLayout& get(const SymInfo& s, int papr) {
        int l = (s.kind == SK_DATA) ? s.l % sp_dy(s.sp) : 0;
        uint64_t key = (uint64_t)s.fft_code | ((uint64_t)s.cred << 2) | ((uint64_t)s.kind << 5) |
                       ((uint64_t)s.pdx << 8) | ((uint64_t)s.pidx << 14) | ((uint64_t)s.sp << 20) |
                       ((uint64_t)s.spb << 25) | ((uint64_t)l << 28) | ((uint64_t)papr << 31);
        auto it = m.find(key);
        if (it != m.end()) return *it->second;
        auto p = std::make_unique<SymbolLayout>(
            make_layout(s.fft_code, s.cred, s.kind, s.pdx, s.pidx, s.sp, s.spb, l, papr));
        auto& r = *p;
        m[key] = std::move(p);
        return r;
    }
};

// ---------------------------------------------------------------------------
// Frequency interpolator: Wiener filter over T pilots of a regular grid with
// spacing D, for a channel whose delay profile is uniform over [tau1, tau2]
// samples. w[x*T + t] weights grid pilot t for a carrier at offset x (in
// carriers) from the first pilot of the window.
struct FreqInterp {
    int D = 0, T = 0;
    std::vector<cf32> w;
};

static void design_freq_interp(int N, int D, double tau1, double tau2, double snr_lin, int T, FreqInterp& f) {
    // keep the delay window inside the grid's alias-free range N/D
    const double nyq = 0.95 * N / D;
    if (tau2 - tau1 > nyq) {
        double c = 0.5 * (tau1 + tau2);
        tau1 = c - nyq / 2;
        tau2 = c + nyq / 2;
    }
    const double tc = 0.5 * (tau1 + tau2), tw = tau2 - tau1;
    auto R = [&](double dk) -> std::complex<double> {  // E[H(k+dk) H(k)*]
        double x = dk * tw / N;
        double sc = std::fabs(x) < 1e-12 ? 1.0 : std::sin(M_PI * x) / (M_PI * x);
        double ph = -kTwoPi * dk * tc / N;
        return std::complex<double>(std::cos(ph), std::sin(ph)) * sc;
    };
    f.D = D;
    f.T = T;
    f.w.assign((size_t)T * D * T, cf32(0, 0));
    std::vector<std::complex<double>> A(T * T), b(T);
    for (int x = 0; x < T * D; x++) {
        for (int i = 0; i < T; i++) {
            for (int j = 0; j < T; j++) A[i * T + j] = R((double)(j - i) * D) + (i == j ? 1.0 / snr_lin : 0.0);
            b[i] = R((double)x - (double)i * D);
        }
        // Gaussian elimination with partial pivoting
        for (int c = 0; c < T; c++) {
            int pv = c;
            for (int r = c + 1; r < T; r++)
                if (std::abs(A[r * T + c]) > std::abs(A[pv * T + c])) pv = r;
            if (pv != c) {
                for (int k = 0; k < T; k++) std::swap(A[c * T + k], A[pv * T + k]);
                std::swap(b[c], b[pv]);
            }
            for (int r = c + 1; r < T; r++) {
                std::complex<double> m = A[r * T + c] / A[c * T + c];
                for (int k = c; k < T; k++) A[r * T + k] -= m * A[c * T + k];
                b[r] -= m * b[c];
            }
        }
        for (int c = T - 1; c >= 0; c--) {
            std::complex<double> acc = b[c];
            for (int k = c + 1; k < T; k++) acc -= A[c * T + k] * b[k];
            b[c] = acc / A[c * T + c];
        }
        for (int t = 0; t < T; t++) f.w[(size_t)x * T + t] = cf32((float)b[t].real(), (float)b[t].imag());
    }
}

// ---------------------------------------------------------------------------
// Channel estimator for one FFT size, indexed by absolute carrier (cred 0).
//  - LS estimates at the pilots
//  - common phase / timing slope from the continual pilots (symbol to symbol),
//    applied to the stored estimates
//  - time direction: stored estimates live for max_age symbols (one scattered
//    pilot period) and are exponentially smoothed with factor alpha
//  - frequency direction: Wiener interpolation on the regular pilot grid,
//    linear interpolation between valid estimates when the grid is incomplete
class ChanEst {
public:
    void reset(int fft_code) {
        fft_ = fft_code;
        maxc_ = num_carriers(fft_code, 0);
        H_.assign(maxc_, cf32(0, 0));
        age_.assign(maxc_, -1);
        prev_cp_.assign(maxc_, cf32(0, 0));
        prev_ok_.assign(maxc_, 0);
        have_prev_ = false;
    }
    int fft() const { return fft_; }
    void set_alpha(float a) { alpha_ = std::max(0.05f, std::min(1.0f, a)); }
    // grid: pilot spacing D of the regular grid (0 = none); tau1/tau2: delay window
    void process(const SymbolLayout& L, const cf32* Y, std::vector<cf32>& Hout, double& phi, double& tau,
                 double& snr, int grid, double tau1, double tau2, bool rescale) {
        const int noc = L.noc, shift = (maxc_ - noc) / 2, N = L.fft;
        const double kc = (maxc_ - 1) / 2.0;
        ls_.resize(L.pilots.size());
        for (size_t i = 0; i < L.pilots.size(); i++) {
            int n = L.pilots[i];
            ls_[i] = Y[n] / L.pilot[n];
        }
        phi = tau = 0;
        snr = -1;
        if (have_prev_) {
            cps_d_.clear();
            cps_k_.clear();
            for (size_t i = 0; i < L.pilots.size(); i++) {
                int n = L.pilots[i];
                if (L.type[n] != CT_CP) continue;
                int a = n + shift;
                if (!prev_ok_[a]) continue;
                cps_d_.push_back(ls_[i] * std::conj(prev_cp_[a]));
                cps_k_.push_back(a);
            }
            if (cps_d_.size() >= 4) {
                // phase of d_i = ls_i * conj(prev_i) ~ phi + slope * (k_i - kc).
                // Coarse slope from the summed phase increments (tolerates wrapping
                // across the band), then a weighted least-squares refinement.
                double num = 0, den = 0;
                for (size_t i = 0; i + 1 < cps_d_.size(); i++) {
                    int dk = cps_k_[i + 1] - cps_k_[i];
                    if (dk <= 0) continue;
                    num += std::arg(cps_d_[i + 1] * std::conj(cps_d_[i]));
                    den += dk;
                }
                double slope = den > 0 ? num / den : 0.0;
                cf32 acc(0, 0);
                for (size_t i = 0; i < cps_d_.size(); i++) {
                    double ph = -slope * (cps_k_[i] - kc);
                    acc += cps_d_[i] * cf32((float)std::cos(ph), (float)std::sin(ph));
                }
                double ph0 = std::arg(acc);
                double sw = 0, sx = 0, sy = 0, sxx = 0, sxy = 0, smag = 0, sref = 0;
                for (size_t i = 0; i < cps_d_.size(); i++) {
                    const double x = cps_k_[i] - kc;
                    const double ph = -(slope * x + ph0);
                    const cf32 e = cps_d_[i] * cf32((float)std::cos(ph), (float)std::sin(ph));
                    const double w = std::abs(e), r = std::arg(e);
                    sw += w;
                    sx += w * x;
                    sy += w * r;
                    sxx += w * x * x;
                    sxy += w * x * r;
                    smag += e.real();
                    sref += std::norm(prev_cp_[cps_k_[i]]);
                }
                const double det = sw * sxx - sx * sx;
                const double b = det > 0 ? (sw * sxy - sx * sy) / det : 0.0;
                const double a0 = sw > 0 ? (sy - b * sx) / sw : 0.0;
                slope += b;
                phi = ph0 + a0;
                tau = slope * N / kTwoPi;
                // amplitude ratio: transmitters normalise preamble and data symbols
                // separately, so stored estimates are rescaled when the class changes
                float gm = 1.0f;
                if (rescale && sref > 0 && smag > 0) gm = (float)(smag / sref);
                // rotate stored estimates to the current symbol (recursive rotation)
                const double d = slope;
                cf32 r((float)std::cos(phi - kc * d), (float)std::sin(phi - kc * d));
                r *= gm;
                const cf32 st((float)std::cos(d), (float)std::sin(d));
                for (int a = 0; a < maxc_; a++) {
                    if (age_[a] >= 0) H_[a] *= r;
                    r *= st;
                    if ((a & 1023) == 1023) r *= gm / std::abs(r);
                }
                // noise from the continual pilot prediction error
                double e2 = 0, s2 = 0;
                int cnt = 0;
                for (size_t i = 0; i < L.pilots.size(); i++) {
                    int n = L.pilots[i];
                    if (L.type[n] != CT_CP) continue;
                    int a = n + shift;
                    if (age_[a] < 0) continue;
                    e2 += std::norm(ls_[i] - H_[a]) * sqr(L.pilot[n]);
                    s2 += std::norm(H_[a]);
                    cnt++;
                }
                // var(ls - H) = sigma^2 * 2 / (2 - alpha) for an alpha-smoothed H
                if (cnt > 4 && e2 > 0) snr = (s2 / cnt) / (e2 / cnt * (2.0 - alpha_) / 2.0);
            }
        }
        for (int a = 0; a < maxc_; a++)
            if (age_[a] >= 0 && ++age_[a] > max_age_) age_[a] = -1;
        for (size_t i = 0; i < L.pilots.size(); i++) {
            int a = L.pilots[i] + shift;
            if (age_[a] >= 0) H_[a] += alpha_ * (ls_[i] - H_[a]);
            else H_[a] = ls_[i];
            age_[a] = 0;
        }
        Hout.assign(noc, cf32(0, 0));
        // Wiener interpolation on the regular grid when it is complete
        bool done = false;
        if (grid > 0 && (noc - 1) % grid == 0 && shift % grid == 0) {
            const int P = (noc - 1) / grid + 1;
            const FreqInterp& f = interp(N, grid, tau1, tau2);
            bool ok = P >= f.T;
            for (int p = 0; ok && p < P; p++) ok = age_[p * grid + shift] >= 0;
            if (ok) {
                const int T = f.T, half = T / 2 - 1;
                const cf32* g = &H_[shift];
                for (int n = 0; n < noc; n++) {
                    int s0 = std::max(0, std::min(P - T, n / grid - half));
                    const cf32* w = &f.w[(size_t)(n - s0 * grid) * T];
                    const cf32* gp = g + (size_t)s0 * grid;
                    float re = 0, im = 0;
                    for (int t = 0; t < T; t++) {
                        const cf32 a = w[t], b = gp[(size_t)t * grid];
                        re += a.real() * b.real() - a.imag() * b.imag();
                        im += a.real() * b.imag() + a.imag() * b.real();
                    }
                    Hout[n] = cf32(re, im);
                }
                done = true;
            }
        }
        if (!done) {
            pts_.clear();
            for (int n = 0; n < noc; n++)
                if (age_[n + shift] >= 0) pts_.push_back(n);
            if (!pts_.empty()) {
                size_t j = 0;
                for (int n = 0; n < noc; n++) {
                    while (j + 1 < pts_.size() && pts_[j + 1] <= n) j++;
                    int g0 = pts_[j];
                    if (n <= g0 || j + 1 >= pts_.size()) {
                        Hout[n] = H_[g0 + shift];
                    } else {
                        int g1 = pts_[j + 1];
                        float w = (float)(n - g0) / (float)(g1 - g0);
                        Hout[n] = H_[g0 + shift] * (1 - w) + H_[g1 + shift] * w;
                    }
                }
            }
        }
        std::fill(prev_ok_.begin(), prev_ok_.end(), 0);
        for (size_t i = 0; i < L.pilots.size(); i++) {
            int n = L.pilots[i];
            if (L.type[n] != CT_CP) continue;
            prev_cp_[n + shift] = ls_[i];
            prev_ok_[n + shift] = 1;
        }
        have_prev_ = true;
    }
    // Preamble symbols: estimate from this symbol's pilots only (fresh start).
    void reset_estimate() { std::fill(age_.begin(), age_.end(), -1); }
    void set_max_age(int a) { max_age_ = a; }

private:
    const FreqInterp& interp(int N, int D, double tau1, double tau2) {
        uint64_t key = (uint64_t)N << 40 | (uint64_t)D << 32 | (uint64_t)(uint16_t)(int16_t)std::lround(tau1) << 16 |
                       (uint64_t)(uint16_t)(int16_t)std::lround(tau2);
        auto it = fi_.find(key);
        if (it != fi_.end()) return it->second;
        FreqInterp& f = fi_[key];
        design_freq_interp(N, D, tau1, tau2, std::pow(10.0, 2.5), 12, f);
        return f;
    }
    int fft_ = -1, maxc_ = 0;
    std::vector<cf32> H_, prev_cp_, ls_, cps_d_;
    std::vector<int> age_;
    std::vector<uint8_t> prev_ok_;
    int max_age_ = 5;
    float alpha_ = 0.5f;
    std::vector<int> cps_k_, pts_;
    bool have_prev_ = false;
    std::map<uint64_t, FreqInterp> fi_;
};

// ---------------------------------------------------------------------------
struct FecJob {
    int plp = 0;
    PlpFec fec;
    uint64_t seq = 0;
    int64_t abs = -1;     // stream position of the first cell
    bool remod = false;   // LDM core: return the decided cells
    std::vector<cf32> cells;
    std::vector<float> csi;
};

class FecPool {
public:
    using Deliver = std::function<void(int plp, uint64_t seq, FecResult& r)>;
    FecPool(int nthreads, int max_iter, Deliver d) : max_iter_(max_iter), deliver_(std::move(d)) {
        for (int i = 0; i < nthreads; i++) th_.emplace_back([this] { run(); });
    }
    ~FecPool() {
        {
            // blocks not started yet are dropped; the ones being decoded finish
            std::lock_guard<std::mutex> lk(m_);
            q_.clear();
            stop_ = true;
        }
        full_.notify_all();
        cv_.notify_all();
        for (auto& t : th_) t.join();
    }
    void push(FecJob&& j) {
        std::unique_lock<std::mutex> lk(m_);
        full_.wait(lk, [&] { return q_.size() < 2048 || stop_; });
        q_.push_back(std::move(j));
        cv_.notify_one();
    }
    void drain() {
        std::unique_lock<std::mutex> lk(m_);
        idle_.wait(lk, [&] { return q_.empty() && busy_ == 0; });
    }
    size_t queued() {
        std::lock_guard<std::mutex> lk(m_);
        return q_.size();
    }

private:
    void run() {
        std::map<int, std::unique_ptr<PlpDecoder>> decs;
        std::vector<FecJob> batch;
        batch.reserve(kLanes);
        while (true) {
            batch.clear();
            {
                std::unique_lock<std::mutex> lk(m_);
                cv_.wait(lk, [&] { return stop_ || !q_.empty(); });
                if (stop_ && q_.empty()) return;
                batch.push_back(std::move(q_.front()));
                q_.pop_front();
                // copies, not a reference into batch (push_back may move it)
                const int plp = batch[0].plp, ft = batch[0].fec.fec_type, mod = batch[0].fec.mod,
                          cod = batch[0].fec.cod;
                while (!q_.empty() && (int)batch.size() < kLanes && q_.front().plp == plp &&
                       q_.front().fec.fec_type == ft && q_.front().fec.mod == mod && q_.front().fec.cod == cod) {
                    batch.push_back(std::move(q_.front()));
                    q_.pop_front();
                }
                busy_++;
                full_.notify_all();
            }
            const PlpFec& f = batch[0].fec;
            int key = f.fec_type * 1000 + f.mod * 100 + f.cod;
            auto& d = decs[key];
            if (!d) d = std::make_unique<PlpDecoder>(f);
            const cf32* cp[kLanes];
            const float* wp[kLanes];
            for (size_t i = 0; i < batch.size(); i++) {
                cp[i] = batch[i].cells.data();
                wp[i] = batch[i].csi.data();
            }
            FecResult res[kLanes];
            bool rm[kLanes] = {};
            for (size_t i = 0; i < batch.size(); i++) rm[i] = batch[i].remod;
            d->decode(cp, wp, (int)batch.size(), max_iter_, res, rm);
            for (size_t i = 0; i < batch.size(); i++) {
                res[i].abs = batch[i].abs;
                deliver_(batch[i].plp, batch[i].seq, res[i]);
            }
            {
                std::lock_guard<std::mutex> lk(m_);
                busy_--;
                if (q_.empty() && busy_ == 0) idle_.notify_all();
            }
        }
    }
    int max_iter_;
    Deliver deliver_;
    std::mutex m_;
    std::condition_variable cv_, full_, idle_;
    std::deque<FecJob> q_;
    std::vector<std::thread> th_;
    int busy_ = 0;
    bool stop_ = false;
};

struct PlpRx {
    int id = 0;
    PlpFec fec;
    int layer = 0;
    int ti_mode = -1, cti_depth = -1;
    // LDM (A/322 6.4): the enhanced layer rides on the core PLP's cells,
    // x = beta * (core + alpha * enhanced), time interleaved together.
    // Core side: the enhanced PLP id, its level, and the combined cells kept
    // until the core decisions for them are known (guarded by the out mutex).
    int ldm_enh = -1, ldm_code = -1;
    float ldm_alpha = 0, ldm_beta = 1;
    std::deque<cf32> ldm_y, ldm_est;
    std::deque<float> ldm_snr;
    std::deque<uint8_t> ldm_have;
    int64_t ldm_base = -1;  // stream position of ldm_y[0]
    // enhanced side: the core PLP id; statistics; a sample of cancelled cells
    int ldm_core = -1;
    uint64_t ldm_cancelled = 0, ldm_sliced = 0;
    std::vector<cf32> ldm_sample;
    double ldm_sample_t = 0;
    ConvInterleaver cti;
    FecAssembler fa;
    int64_t in_abs = 0;
    bool started = false;
    std::vector<cf32> fcells;
    std::vector<float> fcsi;
    // output side (guarded by out mutex)
    AlpParser alp;
    uint64_t seq_in = 0, seq_out = 0;
    std::map<uint64_t, FecResult> reorder;
    uint64_t blocks = 0, blocks_ok = 0, iters = 0, bch_fixed = 0;
    std::string desc;
    HtiTables hti;
    int hti_key = -1;
};

}  // namespace

// ===========================================================================
struct Atsc3Receiver::Impl {
    Atsc3Receiver* owner;
    Atsc3Options opt;
    double fs_in, fs = 6.912e6;
    double ratio_nom = 1;
    Resampler rs;
    std::vector<cf32> rsout;
    std::vector<cf32> buf;
    int64_t base = 0;
    BootstrapDetector det{6.912e6};
    int64_t scan_pos = 0;
    double expect = -1;          // predicted start of the next bootstrap
    double expect_frame_len = 0;
    enum { SEARCH, FRAME } state = SEARCH;

    // frame
    BootstrapInfo bi;
    PreambleStructure ps;
    L1Basic l1b;
    L1Detail l1d;
    FrameLayout fl;
    int sym_idx = 0;
    double sym_start = 0;
    double cfo = 0;
    double nco_ph = 0, nco_pos = 0;
    int last_cls = -1;
    int papr = 0;
    std::vector<cf32> pre_cells, sf_cells;
    std::vector<float> pre_csi, sf_csi;
    LayoutCache lc;
    std::map<int, ChanEst> chan;
    std::map<int, std::unique_ptr<FFT>> ffts;
    std::vector<cf32> fbuf, ybuf, hbuf, cells, tmpc;
    std::vector<float> csi, tmpw;
    std::vector<int> fiH;
    double snr_acc = 0;
    int snr_n = 0;
    double snr_db = 0;

    // PLPs
    std::map<int, PlpRx> plps;
    std::mutex out_m;
    std::map<int, double> nvar;      // noise variance in |H|^2 units, per FFT size (LDM weights)
    std::vector<FecJob> ldm_jobs;    // enhanced-layer blocks ready to decode (out_m)
    std::set<int> ldm_warned;
    std::unique_ptr<FecPool> pool;
    std::unique_ptr<PcapWriter> pcap;
    std::unique_ptr<IpHandler> iph;
    std::unique_ptr<RouteExtractor> route;
    std::unique_ptr<MmtReceiver> mmt;

    // diagnostics (snapshots taken while diag_on)
    std::atomic<bool> diag_on{false};
    mutable std::mutex diag_m;
    Atsc3Diag dsnap;  // guarded by diag_m
    std::map<int, std::pair<std::vector<cf32>, double>> dcons;  // PLP -> sampled cells, MER (diag_m)
    std::map<int, std::unique_ptr<FFT>> iffts;
    double diag_chan_t = 0, diag_frame_t = 0, last_frame_t = 0, frame_rate = 0;

    // stats
    uint64_t frames = 0, l1_fail = 0, bs_found = 0;
    double sro_ppm = 0;
    int sro_updates = 0;
    std::string last_desc;

    Impl(Atsc3Receiver* o, double fs_in_, const Atsc3Options& op) : owner(o), opt(op), fs_in(fs_in_) {
        rs.init(fs_in, fs, 2.95e6);
        ratio_nom = fs_in / fs;
        // a little zero history so that a bootstrap right at the start of the
        // input can still be decoded
        buf.assign(64, cf32(0, 0));
        base = -64;
        int nt = opt.threads > 0 ? opt.threads : (int)std::max(1u, std::thread::hardware_concurrency() - 1);
        pool = std::make_unique<FecPool>(nt, opt.ldpc_max_iter,
                                         [this](int plp, uint64_t seq, FecResult& r) { deliver(plp, seq, r); });
        if (!opt.pcap_path.empty()) pcap = std::make_unique<PcapWriter>(opt.pcap_path);
        iph = std::make_unique<IpHandler>(opt.udp_out);
        iph->on_report = [](const std::string& r) {
            fprintf(stderr, "ATSC 3.0 services (SLT):\n%s", r.c_str());
            fflush(stderr);
        };
        if (!opt.route_dir.empty()) {
            route = std::make_unique<RouteExtractor>(opt.route_dir);
            mmt = std::make_unique<MmtReceiver>(opt.route_dir);
            iph->on_slt = [this](const std::map<int, Service>& s) {
                route->set_services(s);
                mmt->set_services(s);
            };
            iph->on_udp = [this](uint32_t ip, int port, const uint8_t* p, size_t n) {
                route->udp(ip, port, p, n);
                mmt->udp(ip, port, p, n);
            };
        }
        LOGV("ATSC3: %d LDPC worker threads", nt);
    }
    // The FEC workers deliver into iph, pcap, route and plps: stop them
    // before any of those go (members are destroyed in reverse order).
    ~Impl() { pool.reset(); }

    // ------------------------------------------------------------------
    void process(const cf32* in, size_t n) {
        rsout.clear();
        rs.process(in, n, rsout);
        buf.insert(buf.end(), rsout.begin(), rsout.end());
        run();
        // trim
        int64_t keep = state == SEARCH ? std::min<int64_t>(scan_pos, expect > 0 ? (int64_t)expect - 4096 : scan_pos)
                                       : (int64_t)bi.t0 - 64;
        keep = std::min<int64_t>(keep, base + (int64_t)buf.size()) - 8192;
        if (keep > base) {
            buf.erase(buf.begin(), buf.begin() + (keep - base));
            base = keep;
        }
    }

    void run() {
        while (!g_stop) {
            const int64_t end = base + (int64_t)buf.size();
            if (state == SEARCH) {
                if (expect > 0) {
                    int64_t e = (int64_t)std::llround(expect);
                    if (e - 128 < base) {
                        expect = -1;
                        continue;
                    }
                    if (e + det.length() + 512 > end) return;
                    BootstrapInfo b;
                    if (det.decode(buf.data(), base, (int64_t)buf.size(), e, b, &cfo) && accept(b)) {
                        double err = b.t0 - expect;
                        if (expect_frame_len > 0 && std::fabs(err) < 50) {
                            // frame-to-frame timing error -> sample clock offset. The
                            // first corrections are applied in full (fast pull-in), later
                            // ones with gain 1/2.
                            double ppm = err / expect_frame_len;
                            sro_ppm += (sro_updates++ < 2 ? 1.0 : 0.5) * ppm * 1e6;
                            sro_ppm = std::max(-200.0, std::min(200.0, sro_ppm));
                            rs.set_ratio(ratio_nom * (1 + sro_ppm * 1e-6));
                        }
                        start_frame(b);
                        continue;
                    }
                    LOGV("ATSC3: bootstrap not found at the expected position, searching");
                    scan_pos = std::max<int64_t>(scan_pos, e - 4096);
                    expect = -1;
                    continue;
                }
                if (scan_pos < base) scan_pos = base;
                int64_t to = end - (det.length() + 4096);
                if (to <= scan_pos) return;
                std::vector<int64_t> cands;
                det.scan(buf.data(), base, scan_pos, to, cands);
                scan_pos = to;
                bool started = false;
                for (int64_t c : cands) {
                    BootstrapInfo b;
                    if (det.decode(buf.data(), base, (int64_t)buf.size(), c, b) && accept(b)) {
                        start_frame(b);
                        started = true;
                        break;
                    }
                }
                if (!started) return;
            } else {
                if (!step_frame()) return;
            }
        }
    }

    bool accept(const BootstrapInfo& b) {
        PreambleStructure p = preamble_structure(b.preamble_structure);
        if (!p.valid) return false;
        if (b.system_bandwidth != 0 || b.bsr != 2) {
            static bool warned = false;
            if (!warned) LOGI("ATSC3: bootstrap signals bandwidth %d / bsr %d (only 6 MHz, bsr 2 supported)",
                              b.system_bandwidth, b.bsr);
            warned = true;
            return false;
        }
        return true;
    }

    void start_frame(const BootstrapInfo& b) {
        bi = b;
        bs_found++;
        ps = preamble_structure(b.preamble_structure);
        make_frame_layout(ps, nullptr, nullptr, fl);
        sym_idx = 0;
        sym_start = b.t0 + det.length();
        cfo = b.cfo_hz;
        nco_pos = b.t0;
        pre_cells.clear();
        pre_csi.clear();
        sf_cells.clear();
        sf_csi.clear();
        papr = 0;
        chan.clear();
        state = FRAME;
        LOGD("ATSC3: bootstrap at %.1f, cfo %+.0f Hz, ps %d (q %.2f)", b.t0, b.cfo_hz, b.preamble_structure,
             b.quality);
    }

    void abort_frame(const char* why) {
        LOGV("ATSC3: frame dropped: %s", why);
        l1_fail++;
        state = SEARCH;
        expect = -1;
        scan_pos = (int64_t)bi.t0 + 1024;
    }

    // ------------------------------------------------------------------
    FFT& fft(int n) {
        auto& f = ffts[n];
        if (!f) f = std::make_unique<FFT>(n, false);
        return *f;
    }

    void demod(const SymInfo& s, double start) {
        const int N = fft_size(s.fft_code);
        const int Geff = s.len - N;
        const int bo = std::max(0, std::min(Geff / 4, 256));
        const int64_t w = (int64_t)std::llround(start + Geff - bo);
        fbuf.resize(N);
        const cf32* x = buf.data() + (w - base);
        // phase-continuous NCO: advance by the current CFO estimate since the last
        // symbol, so that CFO updates do not cause common-phase jumps
        nco_ph = std::remainder(nco_ph - kTwoPi * cfo * ((double)w - nco_pos) / fs, kTwoPi);
        nco_pos = (double)w;
        cf32 rot((float)std::cos(nco_ph), (float)std::sin(nco_ph));
        const double dph = -kTwoPi * cfo / fs;
        const cf32 step((float)std::cos(dph), (float)std::sin(dph));
        if (g_verbose >= 5) {
            double e = 0;
            for (int i = 0; i < N; i++) e += std::norm(x[i]);
            LOGD("ATSC3: sym %d window w=%lld (t0+%.2f) base %lld energy %.6g x0 %+.5f%+.5fj nco %.4f", sym_idx,
                 (long long)w, (double)w - bi.t0, (long long)base, e, x[0].real(), x[0].imag(), nco_ph);
        }
        for (int i = 0; i < N; i++) {
            fbuf[i] = x[i] * rot;
            rot *= step;
            if ((i & 1023) == 1023) rot /= std::abs(rot);
        }
        fft(N).execute(fbuf.data(), fbuf.data());
        const SymbolLayout& L = lc.get(s, papr);
        const int noc = L.noc;
        ybuf.resize(noc);
        const double kc = (noc - 1) / 2.0;
        for (int n = 0; n < noc; n++) {
            double a = kTwoPi * (n - kc) * bo / N;
            ybuf[n] = fbuf[carrier_to_bin(n, noc, N)] * cf32((float)std::cos(a), (float)std::sin(a));
        }
        ChanEst& ce = chan[s.fft_code];
        if (ce.fft() != s.fft_code) ce.reset(s.fft_code);
        const bool pre = s.kind == SK_FIRST_PREAMBLE || s.kind == SK_PREAMBLE;
        if (pre) ce.reset_estimate();
        ce.set_max_age(s.kind == SK_DATA ? sp_dy(s.sp) : 1);
        ce.set_alpha(pre ? 1.0f : opt.ce_alpha);
        // regular pilot grid and the delay window the FFT window placement allows
        const int grid = pre ? s.pdx : sp_dx(s.sp);
        const double tau1 = -bo - 16, tau2 = Geff - bo + 16;
        // normalisation class: first preamble symbol / other preamble symbols / data+SBS
        const int ncls = s.kind == SK_FIRST_PREAMBLE ? 0 : s.kind == SK_PREAMBLE ? 1 : 2;
        const bool rescale = ncls != last_cls;
        last_cls = ncls;
        double phi, tau, snr;
        ce.process(L, ybuf.data(), hbuf, phi, tau, snr, opt.ce_wiener ? grid : 0, tau1, tau2, rescale);
        if (diag_on && s.kind == SK_DATA && now_seconds() - diag_chan_t > 0.5) {
            diag_chan_t = now_seconds();
            diag_channel(N, noc, Geff, bo);
        }
        if (g_verbose >= 4)
            LOGD("ATSC3: sym %d kind %d: phi %+.4f tau %+.3f snr %.1f dB cfo %+.2f", sym_idx, (int)s.kind, phi, tau,
                 snr > 0 ? db10(snr) : -99.0, cfo);
        if (snr > 0) {
            snr_acc += snr;
            snr_n++;
        }
        if (s.kind == SK_DATA || s.kind == SK_SBS) {
            // residual carrier offset from the common phase rotation
            double T = s.len / fs;
            cfo += 0.25 * (phi / (kTwoPi * T));
        }
        const size_t nd = L.data.size();
        cells.resize(nd);
        csi.resize(nd);
        for (size_t i = 0; i < nd; i++) {
            int n = L.data[i];
            float h2 = std::norm(hbuf[n]);
            if (h2 > 1e-20f) {
                cells[i] = ybuf[n] * std::conj(hbuf[n]) / h2;
                csi[i] = h2;
            } else {
                cells[i] = cf32(0, 0);
                csi[i] = 0;
            }
        }
        if ((s.kind == SK_DATA || s.kind == SK_SBS) && snr > 0 && nd > 0) {
            // noise variance (|H|^2 units) for the LDM core weights: SNR is
            // mean |H|^2 over the noise at the continual pilots
            double acc = 0;
            for (size_t i = 0; i < nd; i++) acc += csi[i];
            const double n0 = acc / (double)nd / snr;
            double& v = nvar[s.fft_code];
            v = v > 0 ? 0.95 * v + 0.05 * n0 : n0;
        }
        if (s.fi) {
            freq_interleaver(s.fft_code, (int)nd, s.fi_idx, fiH);
            if (fiH.size() == nd) {
                tmpc.resize(nd);
                tmpw.resize(nd);
                for (size_t k = 0; k < nd; k++) {
                    tmpc[fiH[k]] = cells[k];
                    tmpw[fiH[k]] = csi[k];
                }
                cells.swap(tmpc);
                csi.swap(tmpw);
            }
        }
    }

    bool step_frame() {
        const int64_t end = base + (int64_t)buf.size();
        if (sym_idx >= (int)fl.syms.size()) {
            frame_done();
            return true;
        }
        // a copy: the layout (fl) is rebuilt while this symbol is processed
        const SymInfo s = fl.syms[sym_idx];
        if ((int64_t)(sym_start + s.len) + 300 > end) return false;
        demod(s, sym_start);
        if (s.sf < 0) {
            pre_cells.insert(pre_cells.end(), cells.begin(), cells.end());
            pre_csi.insert(pre_csi.end(), csi.begin(), csi.end());
            if (sym_idx == 0) {
                int nb = l1_fec_params(false, ps.l1b_mode, 200).cells;
                std::vector<uint8_t> bits;
                if (!l1_decode(pre_cells.data(), pre_csi.data(), (int)pre_cells.size(), 200, false, ps.l1b_mode,
                               bits) ||
                    !l1b_parse(bits.data(), l1b)) {
                    abort_frame("L1-Basic CRC");
                    return true;
                }
                (void)nb;
                if (l1b.mimo_sp_enc && l1b.sf_mimo) LOGV("ATSC3: MIMO not supported");
                papr = (l1b.papr == 1 || l1b.papr == 3) ? 1 : 0;
                make_frame_layout(ps, &l1b, nullptr, fl);
            }
            if (sym_idx == fl.npre - 1) {
                // L1-Detail cells follow L1-Basic, spread over the preamble symbols
                const int P = fl.npre, nd = fl.l1d_cells, off = fl.l1b_cells;
                if (off + nd > (int)pre_cells.size() || nd <= 0) {
                    abort_frame("L1-Detail size");
                    return true;
                }
                std::vector<cf32> c(nd);
                std::vector<float> w(nd);
                const int rows = nd / P;
                for (int p = 0; p < nd; p++) {
                    int idx = p < rows * P ? (p % rows) * P + p / rows : p;
                    c[idx] = pre_cells[off + p];
                    w[idx] = pre_csi[off + p];
                }
                std::vector<uint8_t> bits;
                int ksig = l1b.l1d_size_bytes * 8;
                if (!l1_decode(c.data(), w.data(), nd, ksig, true, l1b.l1d_fec_type + 1, bits) ||
                    !l1d_parse(bits.data(), ksig, l1b, l1d)) {
                    abort_frame("L1-Detail CRC");
                    return true;
                }
                if (!make_frame_layout(ps, &l1b, &l1d, fl)) {
                    abort_frame("unsupported L1-Detail parameters");
                    return true;
                }
                std::string d = l1_describe(l1b, &l1d);
                if (d != last_desc) {
                    LOGI("ATSC3: %s", d.c_str());
                    last_desc = d;
                }
                configure_plps();
                sf_cells.assign(pre_cells.begin() + off + nd, pre_cells.end());
                sf_csi.assign(pre_csi.begin() + off + nd, pre_csi.end());
            }
        } else {
            int left = s.nulls / 2, right = s.nulls - left;
            sf_cells.insert(sf_cells.end(), cells.begin() + left, cells.end() - right);
            sf_csi.insert(sf_csi.end(), csi.begin() + left, csi.end() - right);
            bool last = sym_idx + 1 >= (int)fl.syms.size() || fl.syms[sym_idx + 1].sf != s.sf;
            if (last) {
                extract_plps(s.sf);
                sf_cells.clear();
                sf_csi.clear();
            }
        }
        sym_start += s.len;
        sym_idx++;
        return true;
    }

    static double ldm_level_db(int code) { return code <= 10 ? code * 0.5 : 5.0 + (code - 10); }

    bool plp_wanted(int id) const {
        return opt.plp_filter.empty() ||
               std::find(opt.plp_filter.begin(), opt.plp_filter.end(), id) != opt.plp_filter.end();
    }

    // the LDM enhanced PLP riding on core PLP p (same subframe, same cells)
    const PlpInfo* ldm_enhanced_of(const SubframeInfo& sf, const PlpInfo& p) const {
        for (const PlpInfo& q : sf.plps)
            if (q.layer == 1 && q.fec_type <= 5 && q.start == p.start && q.size == p.size) return &q;
        return nullptr;
    }

    void configure_plps() {
        std::set<int> reset_cores;
        // core and ordinary PLPs first, then LDM enhanced layers (they need their core)
        for (int pass = 0; pass < 2; pass++)
            for (const SubframeInfo& sf : l1d.subframes)
                for (const PlpInfo& p : sf.plps) {
                    if (p.fec_type > 5 || (p.layer == 0) != (pass == 0)) continue;
                    const PlpInfo* core = nullptr;
                    const PlpInfo* enh = nullptr;
                    if (p.layer == 0) {
                        enh = ldm_enhanced_of(sf, p);
                        if (enh && !plp_wanted(enh->id)) enh = nullptr;
                        if (!plp_wanted(p.id) && !enh) continue;
                    } else {
                        if (p.layer == 1)
                            for (const PlpInfo& q : sf.plps)
                                if (q.layer == 0 && q.start == p.start && q.size == p.size) core = &q;
                        if (!core || plps.find(core->id) == plps.end() || p.layer != 1) {
                            if (ldm_warned.insert(p.id).second)
                                LOGI("ATSC3: PLP %d: LDM layer %d that does not share a core PLP's cells: not decoded",
                                     p.id, p.layer);
                            continue;
                        }
                        if (!plp_wanted(p.id)) continue;
                    }
                    const int ti_mode = core ? core->ti_mode : p.ti_mode;
                    const int cti_depth = core ? core->cti_depth : p.cti_depth;
                    const int ldm_enh = enh ? enh->id : -1, ldm_code = enh ? enh->ldm_level : -1;
                    const int ldm_core = core ? core->id : -1;
                    PlpRx* rp0;
                    {
                        std::lock_guard<std::mutex> lk(out_m);
                        rp0 = &plps[p.id];  // map insertion must not race with deliver()
                    }
                    PlpRx& r = *rp0;
                    bool changed = !r.started || r.fec.fec_type != p.fec_type || r.fec.mod != p.mod ||
                                   r.fec.cod != p.cod || r.ti_mode != ti_mode ||
                                   (ti_mode == 1 && r.cti_depth != cti_depth) || r.layer != p.layer ||
                                   r.ldm_enh != ldm_enh || r.ldm_code != ldm_code || r.ldm_core != ldm_core ||
                                   (core && reset_cores.count(core->id));
                    if (!changed) continue;
                    if (p.layer == 0) reset_cores.insert(p.id);
                    // let outstanding blocks of the old configuration finish; the workers
                    // call deliver(), which takes out_m, so this must happen unlocked
                    if (r.started) pool->drain();
                    std::lock_guard<std::mutex> lk(out_m);
                    r.reorder.clear();
                    r.seq_out = r.seq_in;
                    r.alp.reset();
                    r.id = p.id;
                    r.layer = p.layer;
                    r.fec.fec_type = p.fec_type;
                    r.fec.mod = p.mod;
                    r.fec.cod = p.cod;
                    r.ti_mode = ti_mode;
                    r.cti_depth = cti_depth;
                    r.fa.init(r.fec.cells());
                    r.in_abs = 0;
                    r.started = true;
                    r.hti_key = -1;
                    r.ldm_enh = ldm_enh;
                    r.ldm_code = ldm_code;
                    r.ldm_core = ldm_core;
                    r.ldm_y.clear();
                    r.ldm_est.clear();
                    r.ldm_snr.clear();
                    r.ldm_have.clear();
                    r.ldm_base = -1;
                    if (enh) {
                        r.ldm_alpha = (float)std::pow(10.0, -ldm_level_db(ldm_code) / 20.0);
                        r.ldm_beta = 1.0f / std::sqrt(1.0f + r.ldm_alpha * r.ldm_alpha);
                        LOGI("ATSC3: PLP %d is the LDM core of PLP %d (enhanced %.1f dB below)", p.id, enh->id,
                             ldm_level_db(ldm_code));
                    }
                    if (ti_mode == 1) {
                        int D = cti_depth_rows(cti_depth);
                        if (p.layer == 0) r.cti.init(D, true);
                        r.fa.set_valid_from((int64_t)(D - 1) * D);
                    }
                    PlpRx* rp = &r;
                    r.alp.on_ip = [this, rp](const uint8_t* ip, size_t len) {
                        if (pcap) pcap->write_ipv4(ip, len, signal_time());
                        if (opt.own_ip) iph->handle(ip, len, rp->id);
                        if (owner->on_ip_packet) owner->on_ip_packet(ip, len);
                    };
                    r.alp.on_ts = [this](const uint8_t* ts) {
                        if (owner->on_ts_packet) owner->on_ts_packet(ts);
                    };
                }
    }

    int plp_fft(int id) const {
        for (const SubframeInfo& sf : l1d.subframes)
            for (const PlpInfo& p : sf.plps)
                if (p.id == id) return sf.fft;
        return 0;
    }

    // LDM: nearest core constellation point
    static cf32 slice(const std::vector<cf32>& pts, cf32 v) {
        float bd = 1e30f;
        cf32 bp(0, 0);
        for (const cf32& q : pts) {
            const float d = std::norm(v - q);
            if (d < bd) {
                bd = d;
                bp = q;
            }
        }
        return bp;
    }

    // LDM: cancel the core layer from the combined cells [ldm_base, upto) and
    // queue the enhanced PLP's complete FEC blocks (out_m held)
    void ldm_flush(PlpRx& c, PlpRx& e, int64_t upto) {
        if (c.ldm_base < 0) return;
        const int64_t m = std::min<int64_t>(upto - c.ldm_base, (int64_t)c.ldm_y.size());
        if (m <= 0) return;
        std::vector<cf32> ec((size_t)m), pts;
        std::vector<float> ew((size_t)m);
        constellation(c.fec.mod, c.fec.cod, pts);
        const float ab = c.ldm_alpha * c.ldm_beta, inv = 1.0f / ab, ab2 = ab * ab;
        uint64_t sliced = 0;
        for (int64_t k = 0; k < m; k++) {
            const cf32 y = c.ldm_y[(size_t)k];
            cf32 est;
            if (c.ldm_have[(size_t)k]) est = c.ldm_est[(size_t)k];
            else {
                est = c.ldm_beta * slice(pts, y / c.ldm_beta);
                sliced++;
            }
            ec[(size_t)k] = (y - est) * inv;
            ew[(size_t)k] = ab2 * c.ldm_snr[(size_t)k];
        }
        e.ldm_sliced += sliced;
        e.ldm_cancelled += (uint64_t)m - sliced;
        if (diag_on && now_seconds() - e.ldm_sample_t > 0.5 && m >= 64) {
            e.ldm_sample_t = now_seconds();
            const size_t want = std::min<size_t>((size_t)m, 1500);
            e.ldm_sample.resize(want);
            for (size_t i = 0; i < want; i++) e.ldm_sample[i] = ec[i * (size_t)m / want];
        }
        e.fa.push(c.ldm_base, ec.data(), ew.data(), (int)m);
        c.ldm_y.erase(c.ldm_y.begin(), c.ldm_y.begin() + m);
        c.ldm_est.erase(c.ldm_est.begin(), c.ldm_est.begin() + m);
        c.ldm_snr.erase(c.ldm_snr.begin(), c.ldm_snr.begin() + m);
        c.ldm_have.erase(c.ldm_have.begin(), c.ldm_have.begin() + m);
        c.ldm_base += m;
        FecJob j;
        int64_t a = -1;
        while (e.fa.pop(j.cells, j.csi, &a)) {
            j.plp = e.id;
            j.fec = e.fec;
            j.seq = e.seq_in++;
            j.abs = a;
            ldm_jobs.push_back(std::move(j));
            j = FecJob();
        }
    }

    // LDM core block decided: its cells replace the sliced estimates (out_m held)
    void ldm_core_block(PlpRx& c, const FecResult& res) {
        auto it = plps.find(c.ldm_enh);
        if (it == plps.end() || c.ldm_base < 0 || res.abs < 0 || res.remod.empty()) return;
        PlpRx& e = it->second;
        const int64_t S = res.abs, L = (int64_t)res.remod.size();
        for (int64_t i = 0; i < L; i++) {
            const int64_t k = S + i - c.ldm_base;
            if (k < 0) continue;
            if (k >= (int64_t)c.ldm_y.size()) break;
            c.ldm_est[(size_t)k] = res.remod[(size_t)i] * c.ldm_beta;
            c.ldm_have[(size_t)k] = 1;
        }
        ldm_flush(c, e, S + L);
    }

    // LDM core: weights for the core with the enhanced layer as interference,
    // and keep the combined cells for the enhanced layer
    void ldm_feed(PlpRx& r, const PlpInfo& p, const cf32* y, const float* w, int n, int64_t abs0,
                  int64_t enh_align) {
        const double n0 = nvar.count(plp_fft(p.id)) ? nvar[plp_fft(p.id)] : 0.0;
        const float a2 = r.ldm_alpha * r.ldm_alpha, b2 = r.ldm_beta * r.ldm_beta, ib = 1.0f / r.ldm_beta;
        std::vector<cf32> cc((size_t)n);
        std::vector<float> cw((size_t)n), sn((size_t)n);
        for (int i = 0; i < n; i++) {
            // per-cell SNR |H|^2 / N0 (no estimate yet: treat as interference limited)
            const float snr = n0 > 0 ? (float)(w[i] / n0) : w[i] > 0 ? 1e4f : 0.0f;
            sn[(size_t)i] = snr;
            cc[(size_t)i] = y[i] * ib;
            cw[(size_t)i] = b2 * snr / (1.0f + a2 * b2 * snr);
        }
        r.fa.push(abs0, cc.data(), cw.data(), n);
        std::lock_guard<std::mutex> lk(out_m);
        auto it = plps.find(r.ldm_enh);
        if (it == plps.end()) return;
        PlpRx& e = it->second;
        if (r.ldm_base < 0 || r.ldm_base + (int64_t)r.ldm_y.size() != abs0) {
            // discontinuity: what is buffered will not get core decisions any more
            if (r.ldm_base >= 0) ldm_flush(r, e, r.ldm_base + (int64_t)r.ldm_y.size());
            r.ldm_y.clear();
            r.ldm_est.clear();
            r.ldm_snr.clear();
            r.ldm_have.clear();
            r.ldm_base = abs0;
        }
        r.ldm_y.insert(r.ldm_y.end(), y, y + n);
        r.ldm_snr.insert(r.ldm_snr.end(), sn.begin(), sn.end());
        r.ldm_est.insert(r.ldm_est.end(), (size_t)n, cf32(0, 0));
        r.ldm_have.insert(r.ldm_have.end(), (size_t)n, (uint8_t)0);
        e.fa.align(enh_align);
        // core blocks stopped coming: do not hold cells for ever
        if (r.ldm_y.size() > (8u << 20)) ldm_flush(r, e, r.ldm_base + (int64_t)r.ldm_y.size() - (4 << 20));
    }

    void extract_plps(int sfi) {
        if (sfi < 0 || sfi >= (int)l1d.subframes.size()) return;
        const SubframeInfo& sf = l1d.subframes[sfi];
        const int64_t total = (int64_t)sf_cells.size();
        for (const PlpInfo& p : sf.plps) {
            auto it = plps.find(p.id);
            if (it == plps.end() || p.layer != 0) continue;
            PlpRx& r = it->second;
            auto take = [&](int64_t st, int64_t n) {
                if (st < 0 || st + n > total || n <= 0) return;
                r.fcells.insert(r.fcells.end(), sf_cells.begin() + st, sf_cells.begin() + st + n);
                r.fcsi.insert(r.fcsi.end(), sf_csi.begin() + st, sf_csi.begin() + st + n);
            };
            if (p.type == 0 || p.num_subslices <= 1) {
                take(p.start, p.size);
            } else {
                int64_t ss = p.size / p.num_subslices;
                for (int m = 0; m < p.num_subslices; m++) take(p.start + (int64_t)m * p.subslice_interval, ss);
            }
        }
    }

    const PlpInfo* find_plp(int id) {
        for (const SubframeInfo& sf : l1d.subframes)
            for (const PlpInfo& p : sf.plps)
                if (p.id == id) return &p;
        return nullptr;
    }

    // channel response and delay profile from the estimate of this symbol
    void diag_channel(int N, int noc, int Geff, int bo) {
        noc = std::min(noc, (int)hbuf.size());
        if (noc <= 0) return;
        const int nb = std::min(noc, 1024);
        std::vector<float> mag((size_t)nb);
        for (int b = 0; b < nb; b++) {
            const int a = (int)((int64_t)b * noc / nb), z = (int)((int64_t)(b + 1) * noc / nb);
            double acc = 0;
            for (int n = a; n < z; n++) acc += std::norm(hbuf[n]);
            mag[(size_t)b] = (float)db10(acc / std::max(1, z - a));
        }
        auto& f = iffts[N];
        if (!f) f = std::make_unique<FFT>(N, true);
        // Hann window across the band: sidelobes of the band-limited impulse
        // response fall to about -31 dB instead of -13 dB, so weak echoes show
        std::vector<cf32> t((size_t)N, cf32(0, 0));
        for (int n = 0; n < noc; n++) {
            const float w = 0.5f - 0.5f * std::cos(6.2831853f * ((float)n + 0.5f) / (float)noc);
            t[(size_t)carrier_to_bin(n, noc, N)] = hbuf[n] * w;
        }
        f->execute(t.data(), t.data());
        const int lo = -bo - 32, hi = std::min(N / 2, Geff - bo + 64);
        auto at = [&](int k) { return std::norm(t[(size_t)(((k % N) + N) % N)]); };
        float pk = 1e-30f;
        for (int k = lo; k <= hi; k++) pk = std::max(pk, at(k));
        std::vector<float> dp;
        for (int k = lo; k <= hi; k++) dp.push_back((float)db10(at(k) / pk));
        std::lock_guard<std::mutex> lk(diag_m);
        dsnap.chan_db = std::move(mag);
        dsnap.chan_carriers = noc;
        dsnap.carrier_spacing_hz = fs / N;
        dsnap.delay_db = std::move(dp);
        dsnap.delay_t0_us = lo / fs * 1e6;
        dsnap.delay_dt_us = 1e6 / fs;
        dsnap.guard_us = Geff / fs * 1e6;
    }

    // signalling, and a sample of each PLP's cells with their MER
    void diag_frame() {
        std::map<int, std::pair<std::vector<cf32>, double>> cons;
        for (auto& kv : plps) {
            PlpRx& r = kv.second;
            if (r.fcells.empty()) continue;
            std::vector<cf32> P;
            constellation(r.fec.mod, r.fec.cod, P);
            if (P.empty()) continue;
            const size_t n = r.fcells.size(), want = std::min<size_t>(n, 1500);
            std::vector<cf32> smp(want);
            double es = 0, ee = 0;
            for (size_t i = 0; i < want; i++) {
                const cf32 v = r.fcells[i * n / want];
                smp[i] = v;
                float bd = 1e30f;
                cf32 bp(0, 0);
                for (const cf32& q : P) {
                    const float dd = std::norm(v - q);
                    if (dd < bd) {
                        bd = dd;
                        bp = q;
                    }
                }
                es += std::norm(bp);
                ee += bd;
            }
            cons[r.id] = {std::move(smp), ee > 0 ? db10(es / ee) : 99.0};
        }
        const PreambleStructure pst = preamble_structure(bi.preamble_structure);
        std::lock_guard<std::mutex> lk(diag_m);
        dsnap.valid = true;
        dsnap.bs_minor = bi.minor_version;
        dsnap.bs_ea_wake = bi.ea_wake_up;
        dsnap.bs_bw = bi.system_bandwidth;
        dsnap.bs_bsr = bi.bsr;
        dsnap.bs_ps = bi.preamble_structure;
        dsnap.bs_mttn = bi.min_time_to_next;
        dsnap.bs_quality = bi.quality;
        dsnap.baseband_rate = fs;
        dsnap.pre_fft = pst.fft_code;
        dsnap.pre_gi = pst.gi_code;
        dsnap.pre_dx = pst.dx;
        dsnap.pre_l1b_mode = pst.l1b_mode;
        dsnap.l1b = l1b;
        dsnap.l1d = l1d;
        dsnap.l1_text = l1_describe(l1b, &l1d);
        dsnap.frame_rate = frame_rate;
        for (auto& kv : cons) dcons[kv.first] = std::move(kv.second);
    }

    Atsc3Diag diag_struct() {
        Atsc3Diag d;
        std::map<int, std::pair<std::vector<cf32>, double>> cons;
        {
            std::lock_guard<std::mutex> lk(diag_m);
            d = dsnap;
            cons = dcons;
        }
        std::lock_guard<std::mutex> lk(out_m);
        for (auto& kv : plps) {
            const PlpRx& p = kv.second;
            Atsc3PlpDiag x;
            x.id = p.id;
            x.mod = p.fec.mod;
            x.cod = p.fec.cod;
            x.blocks = p.blocks;
            x.blocks_ok = p.blocks_ok;
            x.iters = p.iters;
            x.bch_fixed = p.bch_fixed;
            x.ip = p.alp.stats().ip;
            x.ts = p.alp.stats().ts;
            x.link = p.alp.stats();
            x.lmt = p.alp.lmt();
            x.lmt_version = p.alp.lmt_version();
            for (const SubframeInfo& sf : d.l1d.subframes)
                for (const PlpInfo& pi : sf.plps)
                    if (pi.id == p.id) {
                        x.layer = pi.layer;
                        x.fec_type = pi.fec_type;
                        x.ti_mode = pi.ti_mode;
                        x.size = pi.size;
                        x.lls = pi.lls;
                        if (pi.layer != 0) x.ldm_db = ldm_level_db(pi.ldm_level);
                    }
            x.ldm_core = p.ldm_core;
            x.ldm_enh = p.ldm_enh;
            if (p.ldm_enh >= 0) x.ldm_db = ldm_level_db(p.ldm_code);
            x.ldm_cancelled = p.ldm_cancelled;
            x.ldm_sliced = p.ldm_sliced;
            auto c = cons.find(p.id);
            if (c != cons.end()) {
                x.cells = c->second.first;
                x.mer_db = c->second.second;
            }
            constellation(x.mod, x.cod, x.ideal);
            if (x.cells.empty() && !p.ldm_sample.empty()) {
                // LDM enhanced layer: the cells after the core was cancelled
                x.cells = p.ldm_sample;
                double es = 0, ee = 0;
                for (const cf32& v : x.cells) {
                    float bd = 1e30f;
                    cf32 bp(0, 0);
                    for (const cf32& q : x.ideal) {
                        const float dd = std::norm(v - q);
                        if (dd < bd) {
                            bd = dd;
                            bp = q;
                        }
                    }
                    es += std::norm(bp);
                    ee += bd;
                }
                x.mer_db = ee > 0 ? db10(es / ee) : 99.0;
            }
            d.plps.push_back(std::move(x));
        }
        // signalled PLPs this receiver does not decode, with the reason
        for (const SubframeInfo& sf : d.l1d.subframes)
            for (const PlpInfo& pi : sf.plps) {
                if (plps.count(pi.id)) continue;
                Atsc3PlpDiag x;
                x.id = pi.id;
                x.layer = pi.layer;
                x.mod = pi.mod;
                x.cod = pi.cod;
                x.fec_type = pi.fec_type;
                x.ti_mode = pi.ti_mode;
                x.size = pi.size;
                x.lls = pi.lls;
                x.unsupported = true;
                if (pi.fec_type > 5) x.note = "reserved FEC type";
                else if (pi.layer > 1) x.note = "LDM layer > 1";
                else if (pi.layer == 1) x.note = "LDM enhanced layer not on a core PLP's cells";
                else if (!plp_wanted(pi.id)) x.note = "excluded by --plp";
                else x.note = "not configured";
                if (pi.layer != 0) x.ldm_db = ldm_level_db(pi.ldm_level);
                constellation(x.mod, x.cod, x.ideal);
                d.plps.push_back(std::move(x));
            }
        return d;
    }

    void frame_done() {
        frames++;
        {
            const double t = now_seconds();
            if (last_frame_t > 0) {
                const double r = 1.0 / std::max(1e-3, t - last_frame_t);
                frame_rate = frame_rate > 0 ? 0.8 * frame_rate + 0.2 * r : r;
            }
            last_frame_t = t;
            if (diag_on && t - diag_frame_t > 0.5) {
                diag_frame_t = t;
                diag_frame();
            }
        }
        LOGD("ATSC3: frame %llu done: t0 %.2f, cfo %+.1f Hz, SNR %.1f dB", (unsigned long long)frames, bi.t0, cfo,
             snr_n ? db10(snr_acc / snr_n) : -99.0);
        if (snr_n) snr_db = db10(snr_acc / snr_n);
        snr_acc = 0;
        snr_n = 0;
        for (auto& kv : plps) {
            PlpRx& r = kv.second;
            const PlpInfo* p = find_plp(r.id);
            if (!p || r.fcells.empty()) {
                r.fcells.clear();
                r.fcsi.clear();
                continue;
            }
            const int n = (int)r.fcells.size();
            const int fc = r.fec.cells();
            if (g_verbose >= 4 && r.ti_mode == 0) {
                // debug: MER of the equalised PLP cells against the nearest point
                std::vector<cf32> P;
                constellation(r.fec.mod, r.fec.cod, P);
                double es = 0, ee = 0;
                for (int i = 0; i < n; i++) {
                    const cf32 v = r.fcells[i];
                    float bd = 1e30f;
                    cf32 bp(0, 0);
                    for (const cf32& q : P) {
                        float d = std::norm(v - q);
                        if (d < bd) {
                            bd = d;
                            bp = q;
                        }
                    }
                    es += std::norm(bp);
                    ee += bd;
                }
                LOGD("ATSC3: PLP %d MER %.1f dB over %d cells", r.id, db10(es / std::max(1e-30, ee)), n);
            }
            // LDM: the enhanced PLP on these cells (its FEC blocks are cut from
            // the same deinterleaved stream once the core decisions are known)
            const PlpInfo* pe = r.ldm_enh >= 0 ? find_plp(r.ldm_enh) : nullptr;
            auto push = [&](const cf32* c, const float* w, int nn, int64_t enh_align) {
                if (pe) ldm_feed(r, *p, c, w, nn, r.in_abs, enh_align);
                else r.fa.push(r.in_abs, c, w, nn);
            };
            if (r.ti_mode == 0) {
                push(r.fcells.data(), r.fcsi.data(), n, pe ? r.in_abs + pe->fecframe_start : 0);
                r.fa.align(r.in_abs + p->fecframe_start);
                r.in_abs += n;
            } else if (r.ti_mode == 1) {
                const int D = r.cti.depth();
                if (r.cti.commutator() != p->cti_start_row % D) {
                    if (r.in_abs > 0) LOGV("ATSC3: PLP %d CTI commutator resync", r.id);
                    r.cti.init(D, true);
                    r.cti.set_commutator(p->cti_start_row);
                    r.fa.reset();
                    r.fa.set_valid_from(r.in_abs + (int64_t)(D - 1) * D);
                    if (pe) {
                        std::lock_guard<std::mutex> lk(out_m);
                        auto it = plps.find(r.ldm_enh);
                        if (it != plps.end()) {
                            it->second.fa.reset();
                            it->second.fa.set_valid_from(r.in_abs + (int64_t)(D - 1) * D);
                        }
                        r.ldm_y.clear();
                        r.ldm_est.clear();
                        r.ldm_snr.clear();
                        r.ldm_have.clear();
                        r.ldm_base = -1;
                    }
                }
                tmpc.resize(n);
                tmpw.resize(n);
                r.cti.process(r.fcells.data(), r.fcsi.data(), n, tmpc.data(), tmpw.data());
                // FEC blocks start where the signalled CTI output position came
                // in: invert the row delay, then add the end-to-end delay
                auto start_of = [&](int64_t F) {
                    const int64_t rr = (p->cti_start_row + F) % D;
                    return r.in_abs + (F - (int64_t)D * rr) + (int64_t)(D - 1) * D;
                };
                push(tmpc.data(), tmpw.data(), n, pe ? start_of(pe->cti_fecframe_start) : 0);
                r.fa.align(start_of(p->cti_fecframe_start));
                r.in_abs += n;
            } else if (r.ti_mode == 2) {
                int nti = p->hti_num_ti_blocks + 1;
                int nfec = (p->hti_num_fec_blocks.empty() ? 0 : p->hti_num_fec_blocks[0]) + 1;
                int nmax = p->hti_num_fec_blocks_max + 1;
                int key = nti * 1000000 + nfec * 1000 + nmax;
                if (r.hti_key != key) {
                    hti_tables(nti, nfec, nmax, fc, r.hti);
                    r.hti_key = key;
                }
                if (n >= nfec * fc) {
                    tmpc.resize((size_t)nfec * fc);
                    tmpw.resize((size_t)nfec * fc);
                    hti_deinterleave(r.hti, p->hti_cell_interleaver != 0, r.fcells.data(), r.fcsi.data(), tmpc.data(),
                                     tmpw.data());
                    push(tmpc.data(), tmpw.data(), nfec * fc, r.in_abs);
                    r.fa.align(r.in_abs);
                    r.in_abs += nfec * fc;
                }
            }
            r.fcells.clear();
            r.fcsi.clear();
            FecJob j;
            int64_t a = -1;
            while (r.fa.pop(j.cells, j.csi, &a)) {
                j.plp = r.id;
                j.fec = r.fec;
                j.seq = r.seq_in++;
                j.abs = a;
                j.remod = pe != nullptr;
                pool->push(std::move(j));
                j = FecJob();
            }
        }
        push_ldm_jobs();
        // next bootstrap
        double flen = det.length() + (double)fl.samples;
        if (l1b.flm == 0 && l1b.frame_length > 0) flen = l1b.frame_length * 5e-3 * fs;
        expect = bi.t0 + flen;
        expect_frame_len = flen;
        state = SEARCH;
        scan_pos = std::max<int64_t>(scan_pos, (int64_t)expect - 8192);
    }

    void deliver(int plp, uint64_t seq, FecResult& r) {
        std::lock_guard<std::mutex> lk(out_m);
        auto it = plps.find(plp);
        if (it == plps.end()) return;
        PlpRx& p = it->second;
        p.blocks++;
        if (r.ok) p.blocks_ok++;
        else if (g_verbose >= 3) LOGD("ATSC3: PLP %d FEC block %llu failed", plp, (unsigned long long)seq);
        p.iters += r.iterations;
        p.bch_fixed += (uint64_t)std::max(0, r.bch_fixed);
        p.reorder[seq] = std::move(r);
        while (true) {
            auto f = p.reorder.find(p.seq_out);
            if (f == p.reorder.end()) break;
            p.alp.push_bbp(f->second.bbp.data(), f->second.bbp.size(), f->second.ok);
            if (p.ldm_enh >= 0) ldm_core_block(p, f->second);
            p.reorder.erase(f);
            p.seq_out++;
        }
    }

    // enhanced-layer blocks queued by deliver(): they go to the pool from this
    // thread (a worker must not block on a full queue while holding out_m)
    void push_ldm_jobs() {
        std::vector<FecJob> jobs;
        {
            std::lock_guard<std::mutex> lk(out_m);
            jobs.swap(ldm_jobs);
        }
        for (auto& j : jobs) pool->push(std::move(j));
    }

    void finish() {
        // flush the resampler and give the last symbol its margin
        if (!g_stop) {
            std::vector<cf32> z((size_t)(fs_in * 1e-3), cf32(0, 0));
            process(z.data(), z.size());
        }
        pool->drain();
        // decoding the last core blocks releases enhanced-layer blocks
        for (int i = 0; i < 4; i++) {
            push_ldm_jobs();
            pool->drain();
        }
        if (mmt) mmt->flush();
    }

    // time of the signal being processed (for pcap time stamps): start of the
    // run plus the samples consumed, so that a file decodes with real timing
    double signal_time() const { return t_start + (double)(base + (int64_t)buf.size()) / fs; }
    double t_start = (double)time(nullptr);

    Atsc3Status status_struct() {
        Atsc3Status st;
        st.bootstrap_found = bs_found > 0;
        st.frames = frames;
        st.l1_fail = l1_fail;
        st.snr_db = snr_db;
        st.cfo_hz = cfo;
        st.clock_ppm = sro_ppm;
        std::lock_guard<std::mutex> lk(out_m);
        for (auto& kv : plps) {
            const PlpRx& p = kv.second;
            Atsc3PlpStatus ps;
            ps.id = p.id;
            ps.mod = p.fec.mod;
            ps.cod = p.fec.cod;
            ps.blocks = p.blocks;
            ps.blocks_ok = p.blocks_ok;
            ps.ip = p.alp.stats().ip;
            ps.ts = p.alp.stats().ts;
            st.plps.push_back(ps);
        }
        return st;
    }

    std::string status() {
        char b[256];
        std::string s;
        snprintf(b, sizeof b, "frames %llu (L1 fail %llu) | SNR %4.1f dB | CFO %+5.0f Hz | clk %+5.1f ppm",
                 (unsigned long long)frames, (unsigned long long)l1_fail, snr_db, cfo, sro_ppm);
        s = b;
        std::lock_guard<std::mutex> lk(out_m);
        for (auto& kv : plps) {
            const PlpRx& p = kv.second;
            const LinkStats& ls = p.alp.stats();
            snprintf(b, sizeof b, " | PLP%d %s %s: FEC %llu/%llu, %llu IP %llu TS", p.id, mod_name(p.fec.mod),
                     rate_name(p.fec.cod), (unsigned long long)p.blocks_ok, (unsigned long long)p.blocks,
                     (unsigned long long)ls.ip, (unsigned long long)ls.ts);
            s += b;
        }
        if (route) {
            snprintf(b, sizeof b, " | ROUTE %llu files", (unsigned long long)route->objects_written());
            s += b;
        }
        if (mmt) {
            const MmtStats ms = mmt->stats();
            if (ms.packets) {
                snprintf(b, sizeof b, " | MMT %llu MPUs", (unsigned long long)ms.fragments);
                s += b;
            }
        }
        if (!bs_found) s += " | searching for bootstrap";
        return s;
    }
};

Atsc3Receiver::Atsc3Receiver(double fs, const Atsc3Options& opt) : d_(new Impl(this, fs, opt)) {}
Atsc3Receiver::~Atsc3Receiver() = default;
void Atsc3Receiver::process(const cf32* in, size_t n) { d_->process(in, n); }
void Atsc3Receiver::finish() { d_->finish(); }
std::string Atsc3Receiver::status_line() const { return d_->status(); }
Atsc3Status Atsc3Receiver::status() const { return d_->status_struct(); }
void Atsc3Receiver::set_diag(bool on) { d_->diag_on = on; }
Atsc3Diag Atsc3Receiver::diag() const { return d_->diag_struct(); }

}  // namespace atscrx
