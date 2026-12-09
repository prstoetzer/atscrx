// SPDX-License-Identifier: GPL-3.0-or-later
//
// ATSC 1.0 8-VSB receiver.
//
//   complex IQ (centered on the 6 MHz channel)
//     -> pilot acquisition (FFT) + pilot PLL (carrier phase)
//     -> RRC matched filter evaluated at symbol instants (polyphase), with the
//        carrier removed at each instant and the in-phase part kept
//     -> segment-sync timing recovery (data-aided TED on the +5 -5 -5 +5 sync)
//     -> field-sync detection (PN511), AGC, pilot DC removal
//     -> LMS FFE + DFE equalizer (trained on field sync, decision-directed)
//     -> 12-way interleaved 8-state trellis (Viterbi) decoders
//     -> 52-way convolutional byte deinterleaver
//     -> RS(207,187) decoder -> derandomizer -> 188-byte MPEG-2 TS packets
//
// Trellis interleaving, field-sync layout, randomizer and FEC parameters
// follow ATSC A/53 Part 2 and match GNU Radio's gr-dtv transmitter.
#include "atsc1.h"

#include "dsp.h"
#include "queue.h"
#include "rs.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <mutex>

namespace atscrx {

namespace {

constexpr int kSegLen = 832;
constexpr int kDataSyms = 828;
constexpr int kDataSegs = 312;
constexpr int kRsLen = 207;
constexpr int kNcoders = 12;
constexpr double kAlpha = 0.1152;

const char* kPN511 =
    "000000010111111111001010101011100110011010001000100111100001110101111101001101010011"
    "101100111010010001011000111100100001010001111100111101010001010011000011000100000100"
    "001111110000010101000000110011111110111010101001011001100011011101111011010010100100"
    "111001110001011101000011010011111011000101011011110011011010111011011001011011011100"
    "100100101110001110010111101000110101100001001101111100010010101111000110010100001000"
    "110000011110111111010110101011001001100100011101110000101101000001101100000010010000"
    "0001110";
const char* kPN63 = "111001001011011101100110101011111100000100001100010100111101000";

// 8VSB mode identifier (24 symbols) in the field sync
const int kVsbMode[24] = {0, 0, 0, 0, 1, 0, 1, 0, 0, 1, 0, 1, 1, 1, 1, 1, 0, 1, 0, 1, 1, 0, 1, 0};

// GNU Radio / A/53 trellis encoder: 8 states (precoder + 4-state code)
const uint8_t kNextState[32] = {0, 1, 4, 5, 2, 3, 6, 7, 1, 0, 5, 4, 3, 2, 7, 6,
                                4, 5, 0, 1, 6, 7, 2, 3, 5, 4, 1, 0, 7, 6, 3, 2};
const uint8_t kOutSymbol[32] = {0, 2, 4, 6, 1, 3, 5, 7, 0, 2, 4, 6, 1, 3, 5, 7,
                                4, 6, 0, 2, 5, 7, 1, 3, 4, 6, 0, 2, 5, 7, 1, 3};

inline float slice8(float y) {
    float d = 2.0f * std::floor(y * 0.5f) + 1.0f;
    return std::max(-7.0f, std::min(7.0f, d));
}

// ---------------------------------------------------------------------------
// LMS equalizer: T-spaced FFE + DFE, real valued.
class Equalizer {
public:
    void init(int nf, int pre, int nb, float mu_t, float mu_dd, int dd_every) {
        nf_ = nf;
        pre_ = std::min(pre, nf - 1);
        nb_ = nb;
        dd_every_ = std::max(1, dd_every);
        // normalized step: divide by expected input power (21) times tap count
        float norm = 1.0f / (21.0f * (float)(nf + nb));
        mu_t_ = mu_t * norm;
        mu_dd_ = mu_dd * norm;
        reset();
    }
    void reset() {
        fr_.assign(nf_, 0.f);
        fr_[nf_ - 1 - pre_] = 1.0f;
        br_.assign(std::max(1, nb_), 0.f);
        hist_.assign(nf_, 0.f);
        dh_.assign(std::max(1, nb_), 0.f);
        mse_t_ = 10.f;
        mse_dd_ = 10.f;
        trained_fields_ = 0;
    }
    // train[j] = known symbol or NAN; mode[j]: 0 = 8-level slicer, 1 = binary (+/-5)
    void process(const float* cur, const float* next, const float* train, const uint8_t* mode,
                 bool is_training_segment, float* out) {
        const int H = nf_;
        xl_.resize(H + kSegLen + pre_ + 1);
        std::copy(hist_.begin(), hist_.end(), xl_.begin());
        std::copy(cur, cur + kSegLen, xl_.begin() + H);
        std::copy(next, next + pre_ + 1, xl_.begin() + H + kSegLen);
        const bool dd_ok = trained_fields_ >= 2 && mse_t_ < 2.0f;  // ~10 dB
        // gear shifting: large steps while converging, then fine
        float gear = trained_fields_ < 3 ? 8.0f : trained_fields_ < 8 ? 3.0f : 1.0f;
        double et = 0, ed = 0;
        int nt = 0, nd = 0;
        for (int j = 0; j < kSegLen; j++) {
            const float* xv = &xl_[j + pre_ + 1];
            float y = 0;
            for (int k = 0; k < nf_; k++) y += fr_[k] * xv[k];
            const float* dv = nullptr;
            if (nb_ > 0) {
                dv = &dh_[dh_.size() - nb_];
                float z = 0;
                for (int k = 0; k < nb_; k++) z += br_[k] * dv[k];
                y += z;
            }
            bool known = !std::isnan(train[j]);
            float dec = known ? train[j] : (mode[j] ? (y >= 0 ? 5.f : -5.f) : slice8(y));
            float e = dec - y;
            float mu = 0;
            if (known) {
                mu = mu_t_ * gear;
                et += e * e;
                nt++;
            } else {
                ed += e * e;
                nd++;
                if (dd_ok && (j % dd_every_) == 0) mu = mu_dd_ * dd_every_;
            }
            if (mu != 0) {
                float g = mu * e;
                for (int k = 0; k < nf_; k++) fr_[k] += g * xv[k];
                if (nb_ > 0)
                    for (int k = 0; k < nb_; k++) br_[k] += g * dv[k];
            }
            if (nb_ > 0) {
                dh_.push_back(dec);
                if (dh_.size() > 8192) dh_.erase(dh_.begin(), dh_.end() - nb_);
            }
            out[j] = y;
        }
        std::copy(cur + kSegLen - H, cur + kSegLen, hist_.begin());
        if (nt > 0) mse_t_ = 0.7f * mse_t_ + 0.3f * (float)(et / nt);
        if (nd > 0) mse_dd_ = 0.95f * mse_dd_ + 0.05f * (float)(ed / nd);
        if (is_training_segment) trained_fields_++;
        // guard against divergence
        float n2 = 0;
        for (float v : fr_) n2 += v * v;
        if (!(n2 < 1e4f)) {
            LOGV("equalizer diverged, resetting");
            reset();
        }
    }
    float mse_dd() const { return mse_dd_; }
    float mse_train() const { return mse_t_; }
    const std::vector<float>& ffe() const { return fr_; }
    std::vector<float> dfe() const { return std::vector<float>(br_.begin(), br_.begin() + nb_); }
    int ffe_main() const { return nf_ - 1 - pre_; }
    bool converged() const { return trained_fields_ >= 2 && mse_t_ < 2.0f; }

private:
    int nf_ = 64, pre_ = 20, nb_ = 64, dd_every_ = 1;
    float mu_t_ = 0, mu_dd_ = 0;
    std::vector<float> fr_, br_, hist_, xl_, dh_;
    float mse_t_ = 10, mse_dd_ = 10;
    int trained_fields_ = 0;
};

// ---------------------------------------------------------------------------
// 12 interleaved trellis decoders. Symbol->(encoder, byte, dibit) mapping is
// built by replaying the transmitter's interleaving schedule.
class TrellisDecoder {
public:
    TrellisDecoder() {
        build_map();
        for (int ns = 0; ns < 8; ns++) nin_[ns] = 0;
        for (int s = 0; s < 8; s++)
            for (int u = 0; u < 4; u++) {
                int idx = (s << 2) | u;
                int ns = kNextState[idx];
                in_[ns][nin_[ns]++] = Branch{(uint8_t)s, (uint8_t)u, (uint8_t)kOutSymbol[idx]};
            }
        surv_.assign((size_t)kNcoders * 2 * kDataSyms * 8, 0);
        reset();
    }
    void reset() {
        for (auto& e : pm_)
            for (auto& v : e) v = 0;
        for (int& s : step_) s = 0;
        parity_ = 0;
        have_prev_ = false;
        expect_seg_ = -1;
    }
    // Feeds one data segment (828 soft symbols) with its in-field index.
    // When a 12-segment group is complete, decodes the *previous* group and
    // returns true with 12*207 bytes and the in-field index of its first
    // segment.
    bool feed(const float* y, int seg, std::vector<uint8_t>& out, int& out_first) {
        if (seg % 12 == 0) {
            if (expect_seg_ != -1 && expect_seg_ != seg) {
                // discontinuity: restart
                reset();
            }
            expect_seg_ = seg;
        } else if (expect_seg_ != seg) {
            return false;  // not aligned to a group start yet
        }
        expect_seg_ = (seg + 1) % kDataSegs;
        const MapEntry* m = &map_[(seg % 12) * kDataSyms];
        for (int j = 0; j < kDataSyms; j++) acs(m[j].enc, y[j]);
        if (seg % 12 != 11) return false;
        bool ret = false;
        if (have_prev_) {
            out.assign(12 * kRsLen, 0);
            for (int e = 0; e < kNcoders; e++) traceback(e, out);
            out_first = prev_first_;
            ret = true;
        }
        have_prev_ = true;
        prev_first_ = seg - 11;
        parity_ ^= 1;
        for (int& s : step_) s = 0;
        return ret;
    }

private:
    struct MapEntry {
        uint8_t enc, shift;
        uint16_t byte;
    };
    struct Branch {
        uint8_t s, u, sym;
    };
    void build_map() {
        // Replays gr-dtv atsc_trellis_encoder encode_helper() bookkeeping.
        const int kInput = 12 * kRsLen;
        int encoder = kNcoders - 4;
        bool skip_bump = false;
        int out = 0, next_seg = 0;
        int where[kNcoders];
        for (int q = 0; q < kNcoders; q++) qcount_[q] = 0;
        for (int chunk = 0; chunk < kInput; chunk += kNcoders) {
            if (out >= next_seg) {
                encoder = (encoder + 4) % kNcoders;
                skip_bump = true;
            }
            for (int i = 0; i < kNcoders; i++) {
                where[encoder] = chunk + i;
                encoder = (encoder + 1) % kNcoders;
            }
            for (int shift = 6; shift >= 0; shift -= 2) {
                if (out >= next_seg) {
                    out += 4;  // segment sync
                    next_seg = out + kRsLen * 4;
                    if (!skip_bump) encoder = (encoder + 4) % kNcoders;
                    skip_bump = false;
                }
                for (int i = 0; i < kNcoders; i++) {
                    int segi = out / kSegLen, sym = out % kSegLen - 4;
                    assert(sym >= 0);
                    MapEntry me{(uint8_t)encoder, (uint8_t)shift, (uint16_t)where[encoder]};
                    map_[segi * kDataSyms + sym] = me;
                    int q = qcount_[encoder]++;
                    target_[encoder][q] = me;
                    out++;
                    encoder = (encoder + 1) % kNcoders;
                }
            }
        }
        for (int e = 0; e < kNcoders; e++) assert(qcount_[e] == kDataSyms);
    }
    inline void acs(int e, float y) {
        float bm[8];
        for (int s = 0; s < 8; s++) bm[s] = sqr(y - (float)(2 * s - 7));
        float* pm = pm_[e];
        float npm[8];
        uint8_t* sv = &surv_[(((size_t)e * 2 + parity_) * kDataSyms + step_[e]) * 8];
        for (int ns = 0; ns < 8; ns++) {
            const Branch* b = in_[ns];
            float m0 = pm[b[0].s] + bm[b[0].sym];
            float m1 = pm[b[1].s] + bm[b[1].sym];
            float m2 = pm[b[2].s] + bm[b[2].sym];
            float m3 = pm[b[3].s] + bm[b[3].sym];
            uint8_t i01 = m1 < m0 ? 1 : 0;
            float a = m1 < m0 ? m1 : m0;
            uint8_t i23 = m3 < m2 ? 3 : 2;
            float bb = m3 < m2 ? m3 : m2;
            sv[ns] = bb < a ? i23 : i01;
            npm[ns] = bb < a ? bb : a;
        }
        float best = npm[0];
        for (int ns = 1; ns < 8; ns++) best = std::min(best, npm[ns]);
        for (int ns = 0; ns < 8; ns++) pm[ns] = npm[ns] - best;
        step_[e]++;
    }
    void traceback(int e, std::vector<uint8_t>& out) {
        // best end state of current group
        int st = 0;
        for (int s = 1; s < 8; s++)
            if (pm_[e][s] < pm_[e][st]) st = s;
        // walk back through current group (no output), then previous group
        for (int pass = 0; pass < 2; pass++) {
            int par = pass == 0 ? parity_ : (parity_ ^ 1);
            const uint8_t* base = &surv_[(((size_t)e * 2 + par) * kDataSyms) * 8];
            for (int q = kDataSyms - 1; q >= 0; q--) {
                const Branch& br = in_[st][base[q * 8 + st]];
                if (pass == 1) {
                    const MapEntry& t = target_[e][q];
                    out[t.byte] |= (uint8_t)(br.u << t.shift);
                }
                st = br.s;
            }
        }
    }

    MapEntry map_[12 * kDataSyms];
    MapEntry target_[kNcoders][kDataSyms];
    int qcount_[kNcoders];
    Branch in_[8][4];
    int nin_[8];
    float pm_[kNcoders][8];
    int step_[kNcoders];
    std::vector<uint8_t> surv_;
    int parity_ = 0;
    bool have_prev_ = false;
    int prev_first_ = 0;
    int expect_seg_ = -1;
};

// ---------------------------------------------------------------------------
class Deinterleaver {
public:
    Deinterleaver() : align_(156, 0) {
        fifo_.resize(52);
        for (int i = 0; i < 52; i++) fifo_[i].assign((51 - i) * 4, 0);
        reset();
    }
    void reset() {
        for (auto& f : fifo_) std::fill(f.begin(), f.end(), 0);
        pos_.assign(52, 0);
        std::fill(align_.begin(), align_.end(), 0);
        apos_ = 0;
        comm_ = 0;
    }
    void sync() { comm_ = 0; }
    void process(const uint8_t* in, uint8_t* out) {
        for (int j = 0; j < kRsLen; j++) {
            uint8_t v = in[j];
            auto& f = fifo_[comm_];
            if (!f.empty()) {
                uint8_t r = f[pos_[comm_]];
                f[pos_[comm_]] = v;
                if (++pos_[comm_] >= (int)f.size()) pos_[comm_] = 0;
                v = r;
            }
            if (++comm_ >= 52) comm_ = 0;
            uint8_t a = align_[apos_];
            align_[apos_] = v;
            if (++apos_ >= (int)align_.size()) apos_ = 0;
            out[j] = a;
        }
    }

private:
    std::vector<std::vector<uint8_t>> fifo_;
    std::vector<int> pos_;
    std::vector<uint8_t> align_;
    int apos_ = 0, comm_ = 0;
};

class Derandomizer {
public:
    void reset() { st_ = 0x018f; }
    void process(const uint8_t* in, uint8_t* out187) {
        for (int i = 0; i < 187; i++) {
            out187[i] = in[i] ^ output();
            if (st_ & 1) st_ = ((st_ ^ 0xa638) >> 1) | 0x8000;
            else st_ >>= 1;
        }
    }

private:
    uint8_t output() const {
        uint8_t o = 0;
        if (st_ & 0x8000) o |= 0x01;
        if (st_ & 0x2000) o |= 0x02;
        if (st_ & 0x1000) o |= 0x04;
        if (st_ & 0x0200) o |= 0x08;
        if (st_ & 0x0020) o |= 0x10;
        if (st_ & 0x0010) o |= 0x20;
        if (st_ & 0x0008) o |= 0x40;
        if (st_ & 0x0004) o |= 0x80;
        return o;
    }
    uint32_t st_ = 0x018f;
};

}  // namespace

// ===========================================================================
double atsc1_pilot_score(const cf32* x, size_t n, double fs, double* offset_hz) {
    int N = 1;
    while ((size_t)(N * 2) <= n && N < 65536) N *= 2;
    if (N < 4096) return 0;
    FFT fft(N, false);
    std::vector<cf32> buf(N);
    for (int i = 0; i < N; i++) {
        double w = 0.35875 - 0.48829 * std::cos(kTwoPi * i / N) + 0.14128 * std::cos(2 * kTwoPi * i / N) -
                   0.01168 * std::cos(3 * kTwoPi * i / N);
        buf[i] = x[i] * (float)w;
    }
    fft.execute(buf.data(), buf.data());
    std::vector<float> p(N);
    for (int i = 0; i < N; i++) p[i] = std::norm(buf[i]);
    double nominal = -kAtsc1SymbolRate / 4.0;
    double binhz = fs / N;
    int search = (int)(150e3 / binhz);
    int c = (int)std::lround(nominal / binhz);
    int best = c;
    float bv = -1;
    for (int k = c - search; k <= c + search; k++) {
        int idx = ((k % N) + N) % N;
        if (p[idx] > bv) {
            bv = p[idx];
            best = k;
        }
    }
    // noise floor: median of bins in the channel
    std::vector<float> chan;
    for (int k = (int)(-2.5e6 / binhz); k <= (int)(2.5e6 / binhz); k += 7)
        chan.push_back(p[((k % N) + N) % N]);
    std::nth_element(chan.begin(), chan.begin() + chan.size() / 2, chan.end());
    float med = chan[chan.size() / 2];
    if (offset_hz) *offset_hz = best * binhz - nominal;
    return db10(bv / std::max(med, 1e-20f));
}

// ===========================================================================
// Pipeline: stage 1 (caller thread) pilot PLL, matched filter, timing, segment
// sync -> stage 2 (thread) AGC, field sync, equalizer -> stage 3 (thread)
// trellis decoding, deinterleaving, RS, derandomizing, packet callback.
struct RawSeg {
    std::array<float, kSegLen> x;
    float sync_amp = 0;
    bool reset = false;
};
struct EqSeg {
    std::array<float, kDataSyms> y;
    int seg = 0;
    bool reset = false;
};

struct Atsc1Receiver::Impl {
    double fs;
    Atsc1Options opt;
    PacketCallback cb;

    // status shared across threads
    std::atomic<bool> s_pilot{false}, s_seg{false}, s_field{false};
    std::atomic<double> s_pilot_off{0}, s_clk{0}, s_snr{0};
    std::atomic<uint64_t> s_pkts{0}, s_corr{0}, s_fail{0};
    // diagnostics (stage 2 fills the snapshot while diag_on)
    std::atomic<bool> diag_on{false};
    std::atomic<double> s_pilot_db{-99};
    std::atomic<uint64_t> s_segs{0}, s_fields{0}, s_seg_loss{0}, s_field_loss{0}, s_fixed{0};
    mutable std::mutex diag_m;
    Atsc1Diag diag_snap;
    std::vector<float> sym_ring;
    size_t sym_pos = 0;
    int diag_seg_ctr = 0, diag_field_ctr = 0;

    // ================= stage 1 =================
    bool pilot_found = false;
    bool warned_nopilot = false;
    std::vector<cf32> search_buf;
    uint32_t theta = 0;
    double omega = 0, omega0 = 0;
    cf32 pacc{0, 0};
    int pcnt = 0, D = 64;
    double Kp = 0, Ki = 0;
    double pilot_pwr_avg = 0, sig_pwr_avg = 0;
    uint64_t searched = 0;

    PolyInterp mf;
    int hist = 0, ntaps = 0;
    std::vector<cf32> xbuf;
    std::vector<uint32_t> pbuf;
    double t = 0, dt = 1, dt_nom = 1;
    enum { ACQ, TRACK } sstate = ACQ;
    std::vector<float> acc[2];
    float last[2][4] = {{0}};
    uint64_t symcount = 0;
    int acq_segs = 0;
    int pos = 0;
    bool partial = false;
    float seg[kSegLen];
    float mid[3];
    double sync_amp = 0;
    int bad_sync = 0;

    // ================= stage 2 =================
    double dc = 1.25;
    bool field_locked = false;
    int seg_in_field = -1;
    int fs_miss = 0;
    int field_parity = 0;
    Equalizer eq;
    std::vector<float> pend;
    bool pend_valid = false;
    int pend_seg = -2;
    int pend_parity = 0;
    std::vector<float> train_fs[2], train_data;
    std::vector<uint8_t> mode_fs, mode_data;
    std::vector<float> eqout;

    // ================= stage 3 =================
    TrellisDecoder trellis;
    std::vector<uint8_t> group_bytes;
    Deinterleaver deint;
    int deint_count = 0;
    int deint_expect = -1;
    ReedSolomon rs{0x11d, 0, 20};
    Derandomizer derand;
    bool derand_synced = false;

    // threads (declared last: started last, stopped first)
    std::unique_ptr<Stage<EqSeg>> st3;
    std::unique_ptr<Stage<RawSeg>> st2;

    Impl(double fs_, const Atsc1Options& o, PacketCallback c) : fs(fs_), opt(o), cb(std::move(c)) {
        omega0 = -kTwoPi * (kAtsc1SymbolRate / 4.0) / fs;
        D = std::max(16, (int)std::lround(fs / 156250.0));
        double fu = fs / D, zeta = 0.707;
        double th = (opt.pll_bw_hz / fu) / (zeta + 1.0 / (4 * zeta));
        double den = 1 + 2 * zeta * th + th * th;
        Kp = 4 * zeta * th / den;
        Ki = 4 * th * th / den;
        // RRC matched filter as the interpolation kernel. The VSB complex
        // baseband shaping is an RRC low-pass with "symbol rate" Rs/2.
        double Th = 2.0 * fs / kAtsc1SymbolRate;
        int span = 14;
        ntaps = (int)std::ceil(2 * span * Th);
        ntaps += ntaps & 1;
        mf.design(ntaps, 512, [Th](double tau) { return rrc_value(tau / Th, kAlpha); }, 4.0);
        hist = mf.history();
        dt_nom = fs / kAtsc1SymbolRate;
        dt = dt_nom;
        acc[0].assign(kSegLen, 0.f);
        acc[1].assign(kSegLen, 0.f);
        eq.init(opt.ffe_taps, opt.ffe_pre, opt.dfe_taps, opt.mu_train, opt.mu_dd, opt.dd_update_every);
        build_training();
        pend.assign(kSegLen, 0.f);
        eqout.assign(kSegLen, 0.f);
        st3 = std::make_unique<Stage<EqSeg>>(64, [this](EqSeg& e) { stage3(e); });
        st2 = std::make_unique<Stage<RawSeg>>(64, [this](RawSeg& r) { stage2(r); });
        LOGV("ATSC1: fs=%.3f MS/s, matched filter %d taps, PLL D=%d Kp=%.4g Ki=%.4g", fs / 1e6, ntaps,
             D, Kp, Ki);
    }
    ~Impl() { finish(); }
    void finish() {
        if (st2) st2->finish();
        if (st3) st3->finish();
    }

    void build_training() {
        for (int p = 0; p < 2; p++) {
            auto& tr = train_fs[p];
            tr.assign(kSegLen, NAN);
            int i = 0;
            tr[i++] = 5;
            tr[i++] = -5;
            tr[i++] = -5;
            tr[i++] = 5;
            for (int j = 0; j < 511; j++) tr[i++] = kPN511[j] == '1' ? 5.f : -5.f;
            for (int r = 0; r < 3; r++)
                for (int j = 0; j < 63; j++) {
                    int b = kPN63[j] == '1';
                    if (r == 1) b ^= p;
                    tr[i++] = b ? 5.f : -5.f;
                }
            for (int j = 0; j < 24; j++) tr[i++] = kVsbMode[j] ? 5.f : -5.f;
        }
        mode_fs.assign(kSegLen, 0);
        for (int i = 728; i < 820; i++) mode_fs[i] = 1;  // reserved: binary symbols
        train_data.assign(kSegLen, NAN);
        train_data[0] = 5;
        train_data[1] = -5;
        train_data[2] = -5;
        train_data[3] = 5;
        mode_data.assign(kSegLen, 0);
    }

    // ------------------------------------------------------------------
    void process(const cf32* in, size_t n) {
        if (!pilot_found) {
            search_buf.insert(search_buf.end(), in, in + n);
            if (search_buf.size() < 65536 * 2) return;
            double off = 0;
            double score = atsc1_pilot_score(search_buf.data(), search_buf.size(), fs, &off);
            searched += search_buf.size();
            if (score < 18.0 || std::fabs(off) > opt.pilot_search_hz) {
                LOGV("ATSC1: no pilot yet (score %.1f dB)", score);
                if (searched > fs * 2 && !warned_nopilot) {
                    LOGI("ATSC1: no 8-VSB pilot found (best %.1f dB above floor). Wrong channel, "
                         "weak signal, or an ATSC 3.0 station?", score);
                    warned_nopilot = true;
                }
                search_buf.clear();
                return;
            }
            pilot_found = true;
            omega = omega0 + kTwoPi * off / fs;
            LOGI("ATSC1: pilot found, offset %+.0f Hz, %.1f dB above noise floor", off, score);
            std::vector<cf32> tmp;
            tmp.swap(search_buf);
            track(tmp.data(), tmp.size());
            return;
        }
        track(in, n);
    }

    void track(const cf32* in, size_t n) {
        size_t base = xbuf.size();
        xbuf.resize(base + n);
        pbuf.resize(base + n);
        int32_t dph = rad_to_dphase(omega);
        for (size_t i = 0; i < n; i++) {
            cf32 x = in[i];
            float s, c;
            g_sincos.sincos(theta, s, c);
            pacc += cf32(x.real() * c + x.imag() * s, x.imag() * c - x.real() * s);
            xbuf[base + i] = x;
            pbuf[base + i] = theta;
            theta += (uint32_t)dph;
            if (++pcnt == D) {
                float e = std::atan2(pacc.imag(), pacc.real());
                double pm = std::norm(pacc) / ((double)D * D);
                pilot_pwr_avg += 0.01 * (pm - pilot_pwr_avg);
                pacc = cf32(0, 0);
                pcnt = 0;
                theta += (uint32_t)rad_to_dphase(Kp * e);
                omega += Ki * e / D;
                double lim = kTwoPi * 200e3 / fs;
                omega = std::max(omega0 - lim, std::min(omega0 + lim, omega));
                dph = rad_to_dphase(omega);
            }
        }
        double p = 0;
        for (size_t i = 0; i < n; i += 16) p += std::norm(in[i]);
        sig_pwr_avg += 0.05 * (p / ((n + 15) / 16) - sig_pwr_avg);
        s_pilot_off = (omega - omega0) * fs / kTwoPi;
        s_pilot = pilot_pwr_avg > 0.02 * sig_pwr_avg;
        s_pilot_db = sig_pwr_avg > 0 ? db10(pilot_pwr_avg / sig_pwr_avg) : -99.0;

        if (t < hist) t = hist;
        const double tmax = (double)xbuf.size() - (ntaps - hist) - 2;
        while (t + dt < tmax) {
            if (sstate == ACQ) {
                float a = sample_at(t);
                float b = sample_at(t + 0.5 * dt);
                acq_symbol(a, b);
                t += dt;
            } else {
                float a = sample_at(t);
                if (pos < 3) mid[pos] = sample_at(t + 0.5 * dt);
                t += dt;
                track_symbol(a);
            }
        }
        int drop = (int)std::floor(t) - hist - 4;
        if (drop > 0) {
            xbuf.erase(xbuf.begin(), xbuf.begin() + drop);
            pbuf.erase(pbuf.begin(), pbuf.begin() + drop);
            t -= drop;
        }
    }

    inline float sample_at(double tt) {
        int n0 = (int)tt;
        float mu = (float)(tt - n0);
        cf32 y = mf.interp(&xbuf[n0 - hist], mu);
        int32_t dp = (int32_t)(pbuf[n0 + 1] - pbuf[n0]);
        uint32_t ph = pbuf[n0] + (uint32_t)(int32_t)(mu * (float)dp);
        float s, c;
        g_sincos.sincos(ph, s, c);
        return y.real() * c + y.imag() * s;
    }

    // Segment sync acquisition: accumulate the sync correlation at every
    // position (mod 832) for two half-symbol timing phases.
    void acq_symbol(float a, float b) {
        float v[2] = {a, b};
        int p = (int)((symcount + kSegLen - 3) % kSegLen);
        for (int ph = 0; ph < 2; ph++) {
            float* l = last[ph];
            l[0] = l[1];
            l[1] = l[2];
            l[2] = l[3];
            l[3] = v[ph];
            float c = l[0] - l[1] - l[2] + l[3];
            acc[ph][p] = 0.92f * acc[ph][p] + c;
        }
        symcount++;
        if (symcount % kSegLen != 0) return;
        if (++acq_segs < 40) return;
        int bp = 0, bph = 0;
        float bv = -1e30f;
        double mean = 0;
        for (int ph = 0; ph < 2; ph++)
            for (int i = 0; i < kSegLen; i++) {
                mean += std::fabs(acc[ph][i]);
                if (acc[ph][i] > bv) {
                    bv = acc[ph][i];
                    bp = i;
                    bph = ph;
                }
            }
        mean /= 2 * kSegLen;
        if (bv > 6.0 * mean) {
            if (bph == 1) t += 0.5 * dt;
            pos = (int)((symcount + kSegLen - bp) % kSegLen);
            sstate = TRACK;
            sync_amp = bv * (1 - 0.92) / 4.0;
            bad_sync = 0;
            s_seg = true;
            partial = pos != 0;
            LOGV("ATSC1: segment sync acquired (peak/mean %.1f)", bv / mean);
        } else if (acq_segs > 400) {
            acq_segs = 0;
        }
    }

    void track_symbol(float a) {
        seg[pos] = a;
        if (pos == 3) {
            float corr = (seg[0] - seg[1] - seg[2] + seg[3]) * 0.25f;
            if (sync_amp > 0) {
                // data-aided Gardner TED on the sync transitions; 2nd-order
                // loop updated once per segment
                double e = (mid[0] - mid[2]);
                double u = -e / (5.1 * sync_amp);  // estimated lateness, symbols
                u = std::max(-0.5, std::min(0.5, u));
                t -= 0.08 * u * dt;
                dt -= (0.0016 / kSegLen) * u * dt;
                double lim = dt_nom * 50e-6;
                dt = std::max(dt_nom - lim, std::min(dt_nom + lim, dt));
            }
            sync_amp += 0.02 * (corr - sync_amp);
        }
        if (++pos < kSegLen) return;
        pos = 0;
        s_clk = (dt / dt_nom - 1.0) * 1e6;
        if (partial) {
            partial = false;
            return;
        }
        double e2 = 0;
        for (int i = 0; i < kSegLen; i++) e2 += seg[i] * seg[i];
        double rms = std::sqrt(e2 / kSegLen);
        if (sync_amp < 0.5 * rms) {
            if (++bad_sync > 60) {
                lose_seg_lock();
                return;
            }
        } else {
            bad_sync = 0;
        }
        if (sync_amp <= 0) return;
        RawSeg r;
        std::copy(seg, seg + kSegLen, r.x.begin());
        r.sync_amp = (float)sync_amp;
        st2->push(std::move(r));
    }

    void lose_seg_lock() {
        LOGV("ATSC1: segment sync lost");
        s_seg_loss++;
        sstate = ACQ;
        acq_segs = 0;
        std::fill(acc[0].begin(), acc[0].end(), 0.f);
        std::fill(acc[1].begin(), acc[1].end(), 0.f);
        s_seg = false;
        RawSeg r;
        r.reset = true;
        st2->push(std::move(r));
    }

    // ================= stage 2 =================
    void lose_field_lock() {
        if (field_locked) {
            LOGV("ATSC1: field sync lost");
            s_field_loss++;
        }
        field_locked = false;
        s_field = false;
        seg_in_field = -1;
        pend_valid = false;
        EqSeg e;
        e.reset = true;
        st3->push(std::move(e));
    }

    void stage2(RawSeg& r) {
        if (r.reset) {
            lose_field_lock();
            return;
        }
        float g = 5.0f / r.sync_amp;
        float x[kSegLen];
        double mean = 0;
        for (int i = 0; i < kSegLen; i++) {
            x[i] = r.x[i] * g;
            if (i >= 4) mean += x[i];
        }
        mean /= (kSegLen - 4);
        for (int i = 0; i < kSegLen; i++) x[i] -= (float)dc;

        double c511 = 0;
        for (int j = 0; j < 511; j++) c511 += (kPN511[j] == '1' ? x[4 + j] : -x[4 + j]);
        bool is_fs = c511 / (5.0 * 511) > 0.5;
        if (!is_fs) dc += 0.003 * (mean - dc);  // pilot DC; data is zero-mean
        int parity = 0;
        if (is_fs) {
            double c63 = 0;
            for (int j = 0; j < 63; j++)
                c63 += (kPN63[j] == '1' ? x[4 + 511 + 63 + j] : -x[4 + 511 + 63 + j]);
            parity = c63 < 0 ? 1 : 0;
        }
        int this_seg;
        if (is_fs) {
            if (field_locked && seg_in_field != 311) LOGV("ATSC1: field sync realigned");
            if (!field_locked) LOGV("ATSC1: field sync acquired");
            field_locked = true;
            s_field = true;
            s_fields++;
            fs_miss = 0;
            if (diag_on && ++diag_field_ctr >= 4) {  // ~10 times a second
                diag_field_ctr = 0;
                take_diag();
            }
            seg_in_field = -1;
            field_parity = parity;
            this_seg = -1;
        } else if (field_locked) {
            if (seg_in_field == 311) {
                if (++fs_miss > 3) {
                    lose_field_lock();
                    return;
                }
                seg_in_field = -1;
                field_parity ^= 1;
                parity = field_parity;
                this_seg = -1;
            } else {
                this_seg = ++seg_in_field;
            }
        } else {
            return;
        }
        if (pend_valid) {
            if (pend_seg == -1)
                eq.process(pend.data(), x, train_fs[pend_parity].data(), mode_fs.data(), true,
                           eqout.data());
            else
                eq.process(pend.data(), x, train_data.data(), mode_data.data(), false, eqout.data());
            s_snr = db10(21.0 / std::max(1e-6f, eq.mse_dd()));
            s_segs++;
            if (diag_on && pend_seg >= 0 && ++diag_seg_ctr >= 16) {
                // one data segment in 16 into the symbol ring (8 segments)
                diag_seg_ctr = 0;
                const size_t ring = 8 * (kSegLen - 4);
                if (sym_ring.size() != ring) sym_ring.assign(ring, 0.f), sym_pos = 0;
                std::copy(eqout.begin() + 4, eqout.end(), sym_ring.begin() + sym_pos);
                sym_pos = (sym_pos + (kSegLen - 4)) % ring;
            }
            if (pend_seg >= 0 && eq.converged()) {
                EqSeg e;
                std::copy(eqout.begin() + 4, eqout.end(), e.y.begin());
                e.seg = pend_seg;
                st3->push(std::move(e));
            }
        }
        std::copy(x, x + kSegLen, pend.begin());
        pend_valid = true;
        pend_seg = this_seg;
        pend_parity = parity;
    }

    // ================= stage 3 =================
    void stage3(EqSeg& e) {
        if (e.reset) {
            trellis.reset();
            deint.reset();
            deint_count = 0;
            deint_expect = -1;
            derand_synced = false;
            return;
        }
        int first = 0;
        if (!trellis.feed(e.y.data(), e.seg, group_bytes, first)) return;
        for (int k = 0; k < 12; k++) {
            int s = first + k;
            if (deint_expect != -1 && s != deint_expect) {
                deint.reset();
                deint_count = 0;
                derand_synced = false;
            }
            deint_expect = (s + 1) % kDataSegs;
            if (s == 0) deint.sync();
            uint8_t dout[kRsLen];
            deint.process(&group_bytes[k * kRsLen], dout);
            if (++deint_count <= 52) continue;  // pipeline filling
            int txs = (s - 52 + kDataSegs) % kDataSegs;
            if (txs == 0) {
                derand.reset();
                derand_synced = true;
            }
            if (!derand_synced) continue;
            int r = rs.decode(dout, kRsLen);  // shortened RS(255,235) -> (207,187)
            uint8_t pkt[188];
            pkt[0] = 0x47;
            derand.process(dout, pkt + 1);
            bool tei = r < 0;
            if (tei) {
                pkt[1] |= 0x80;
                s_fail++;
            } else {
                s_corr += r;
                if (r > 0) s_fixed++;
            }
            s_pkts++;
            if (cb) cb(pkt, tei);
        }
    }

    // stage 2 thread
    void take_diag() {
        std::lock_guard<std::mutex> lk(diag_m);
        Atsc1Diag& d = diag_snap;
        d.valid = true;
        d.ffe = eq.ffe();
        d.dfe = eq.dfe();
        d.ffe_main = eq.ffe_main();
        d.symbols.assign(sym_ring.begin() + (long)sym_pos, sym_ring.end());
        d.symbols.insert(d.symbols.end(), sym_ring.begin(), sym_ring.begin() + (long)sym_pos);
        d.mse_train = eq.mse_train();
        d.mse_dd = eq.mse_dd();
        d.dc = (float)dc;
    }

    Atsc1Diag diag() const {
        Atsc1Diag d;
        {
            std::lock_guard<std::mutex> lk(diag_m);
            d = diag_snap;
        }
        d.pilot_db = s_pilot_db;
        d.segments = s_segs;
        d.fields = s_fields;
        d.seg_losses = s_seg_loss;
        d.field_losses = s_field_loss;
        d.rs_packets_fixed = s_fixed;
        return d;
    }

    Atsc1Status status() const {
        Atsc1Status s;
        s.pilot_locked = s_pilot;
        s.seg_locked = s_seg;
        s.field_locked = s_field;
        s.pilot_offset_hz = s_pilot_off;
        s.symbol_rate_ppm = s_clk;
        s.snr_db = s_snr;
        s.packets = s_pkts;
        s.corrected = s_corr;
        s.uncorrectable = s_fail;
        return s;
    }
};

Atsc1Receiver::Atsc1Receiver(double fs, const Atsc1Options& opt, PacketCallback cb)
    : d_(new Impl(fs, opt, std::move(cb))) {}
Atsc1Receiver::~Atsc1Receiver() = default;
void Atsc1Receiver::process(const cf32* in, size_t n) { d_->process(in, n); }
void Atsc1Receiver::finish() { d_->finish(); }
Atsc1Status Atsc1Receiver::status() const { return d_->status(); }
void Atsc1Receiver::set_diag(bool on) { d_->diag_on = on; }
Atsc1Diag Atsc1Receiver::diag() const { return d_->diag(); }

}  // namespace atscrx
