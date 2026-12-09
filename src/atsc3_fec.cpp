// SPDX-License-Identifier: GPL-3.0-or-later
#include "atsc3_fec.h"
#include "simd8.h"

#include "atsc3_tables_gen.h"

#include <map>
#include <mutex>

namespace atscrx {
namespace a3 {

// ===========================================================================
void Demapper::init_points(const std::vector<cf32>& pts, int m) {
    pts_ = pts;
    m_ = m;
    nuq_ = false;
    setup_sym2d();
}

// Detect the A/322 2D NUC labelling: index = (quadrant << (m-2)) | j with
// quadrant 0: z, 1: -conj(z), 2: conj(z), 3: -z, z in the first quadrant.
void Demapper::setup_sym2d() {
    sym2d_ = false;
    const int M = (int)pts_.size();
    if (M < 4 || M != (1 << m_) || M > 256) return;
    const int Q = M / 4;
    for (int j = 0; j < Q; j++) {
        const cf32 z = pts_[j];
        if (z.real() < 0 || z.imag() < 0) return;
        if (std::abs(pts_[Q + j] + std::conj(z)) > 1e-5f || std::abs(pts_[2 * Q + j] - std::conj(z)) > 1e-5f ||
            std::abs(pts_[3 * Q + j] + z) > 1e-5f)
            return;
    }
    bu_.resize(Q);
    bv_.resize(Q);
    for (int j = 0; j < Q; j++) {
        bu_[j] = pts_[j].real();
        bv_[j] = pts_[j].imag();
    }
    const int nb = m_ - 2;
    set0_.assign(nb, {});
    set1_.assign(nb, {});
    for (int b = 0; b < nb; b++) {
        const int k = m_ - 3 - b;  // cell bit 2+b <-> index bit m-1-(2+b)
        for (int j = 0; j < Q; j++) ((j >> k) & 1 ? set1_[b] : set0_[b]).push_back(j);
    }
    sym2d_ = true;
}

// Exact max-log demapping using the quadrant symmetry: distances to the Q
// first-quadrant base points from the folded sample (|I|, |Q|) give the
// non-quadrant bits directly; the sign bits use d(-u) = d(u) + 4|I|u.
void Demapper::demap_sym2d(const cf32* x, const float* w, int n, float* llr) const {
    using namespace simd;
    constexpr int L = 8;
    const int m = m_, Q = (int)bu_.size(), nb = m - 2;
    v8f D[64];
    const v8f big = splat(1e30f), four = splat(4.0f);
    for (int c0 = 0; c0 < n; c0 += L) {
        const int cnt = std::min(L, n - c0);
        alignas(32) float re[L], im[L];
        for (int l = 0; l < L; l++) {
            const cf32 v = l < cnt ? x[c0 + l] : cf32(0, 0);
            re[l] = v.real();
            im[l] = v.imag();
        }
        const v8f A = vabs(ld(re)), B = vabs(ld(im));
        const v8f A4 = A * four, B4 = B * four;
        v8f mn = big, mi = big, mq = big;
        for (int j = 0; j < Q; j++) {
            const v8f dx = A - splat(bu_[j]), dy = B - splat(bv_[j]);
            const v8f d = dx * dx + dy * dy;
            D[j] = d;
            mn = vmin(mn, d);
            mi = vmin(mi, d + A4 * splat(bu_[j]));
            mq = vmin(mq, d + B4 * splat(bv_[j]));
        }
        alignas(32) float out[L];
        for (int b = 0; b < nb; b++) {
            const std::vector<int>& s0 = set0_[b];
            const std::vector<int>& s1 = set1_[b];
            v8f m0 = big, m1 = big;
            for (size_t t = 0; t < s0.size(); t++) {
                m0 = vmin(m0, D[s0[t]]);
                m1 = vmin(m1, D[s1[t]]);
            }
            st(out, m1 - m0);
            for (int l = 0; l < cnt; l++) llr[(size_t)(c0 + l) * m + 2 + b] = w[c0 + l] * out[l];
        }
        alignas(32) float oi[L], oq[L];
        st(oi, mi - mn);
        st(oq, mq - mn);
        for (int l = 0; l < cnt; l++) {
            const float wi = w[c0 + l];
            float* o = llr + (size_t)(c0 + l) * m;
            o[1] = re[l] >= 0 ? wi * oi[l] : -wi * oi[l];  // I sign
            o[0] = im[l] >= 0 ? wi * oq[l] : -wi * oq[l];  // Q sign
        }
    }
}

void Demapper::init(int mod, int cod) {
    constellation(mod, cod, pts_);
    m_ = mod_bits(mod);
    nuq_ = mod >= QAM1024;
    if (!nuq_) setup_sym2d();
    if (nuq_) {
        int h = m_ / 2;
        const float* lev = mod == QAM1024 ? tbl::mod_table_1024QAM[cod] : tbl::mod_table_4096QAM[cod];
        const int16_t* map = mod == QAM1024 ? tbl::map_table_1024QAM : tbl::map_table_4096QAM;
        lvl_i_.resize(1 << h);
        for (int v = 0; v < (1 << h); v++) {
            float a = lev[map[v]];
            lvl_i_[v] = ((v >> (h - 1)) & 1) ? -a : a;
        }
        lvl_q_ = lvl_i_;
        pos_i_.resize(h);
        pos_q_.resize(h);
        for (int n = 0; n < h; n++) {
            pos_i_[n] = m_ - 1 - 2 * n;
            pos_q_[n] = m_ - 1 - (2 * n + 1);
        }
    }
}

void Demapper::demap(const cf32* x, const float* w, int n, float* llr) const {
    const int m = m_;
    if (nuq_) {
        const int h = m / 2, nv = 1 << h;
        float d[64];
        for (int c = 0; c < n; c++) {
            float* o = llr + (size_t)c * m;
            for (int axis = 0; axis < 2; axis++) {
                float y = axis == 0 ? x[c].real() : x[c].imag();
                const std::vector<float>& lv = axis == 0 ? lvl_i_ : lvl_q_;
                const std::vector<int>& pos = axis == 0 ? pos_i_ : pos_q_;
                for (int v = 0; v < nv; v++) d[v] = sqr(y - lv[v]);
                for (int b = 0; b < h; b++) {
                    float m0 = 1e30f, m1 = 1e30f;
                    for (int v = 0; v < nv; v++) {
                        if ((v >> b) & 1) m1 = std::min(m1, d[v]);
                        else m0 = std::min(m0, d[v]);
                    }
                    o[pos[b]] = w[c] * (m1 - m0);
                }
            }
        }
        return;
    }
    if (sym2d_) {
        demap_sym2d(x, w, n, llr);
        return;
    }
    const int M = (int)pts_.size();
    float d[256];
    for (int c = 0; c < n; c++) {
        const float xr = x[c].real(), xi = x[c].imag();
        for (int i = 0; i < M; i++) d[i] = sqr(xr - pts_[i].real()) + sqr(xi - pts_[i].imag());
        float* o = llr + (size_t)c * m;
        for (int b = 0; b < m; b++) {
            const int k = m - 1 - b;  // index bit for cell bit b
            float m0 = 1e30f, m1 = 1e30f;
            for (int i = 0; i < M; i++) {
                if ((i >> k) & 1) m1 = std::min(m1, d[i]);
                else m0 = std::min(m0, d[i]);
            }
            o[b] = w[c] * (m1 - m0);
        }
    }
}

// ===========================================================================
template <class T>
static void bil_apply(bool normal, int cod, int mod, const T* in, T* out) {
    const int N = normal ? 64800 : 16200, m = mod_bits(mod);
    const int16_t* gt = tbl::bil_group_ptr[normal ? 0 : 1][cod][mod];
    const int bt = tbl::bil_block_type[normal ? 0 : 1][cod][mod];
    int nr2 = 0, npart2 = 0;
    if (!normal) {
        static const int a[4] = {180, 90, 180, 225}, b[4] = {360, 360, 1080, 1800};
        nr2 = a[std::min(mod, 3)];
        npart2 = b[std::min(mod, 3)];
    } else if (mod == QAM256) {
        nr2 = 180;
        npart2 = 1440;
    }
    std::vector<T> tv(N);
    const int groups = N / 360;
    for (int j = 0; j < groups; j++)
        for (int k = 0; k < 360; k++) tv[j * 360 + k] = in[gt[j] * 360 + k];
    int idx = 0;
    if (bt == 0) {
        const int rows = N / m - nr2;
        for (int j = 0; j < rows; j++)
            for (int k = 0; k < m; k++) out[idx++] = tv[k * rows + j];
        if (nr2) {
            const int rows2 = N - nr2 * m;
            for (int j = 0; j < nr2; j++)
                for (int k = 0; k < m; k++) out[idx++] = tv[rows2 + k * nr2 + j];
        }
    } else {
        const int outer = N / (360 * m);
        for (int n = 0; n < outer; n++)
            for (int j = 0; j < 360; j++)
                for (int k = 0; k < m; k++) out[idx++] = tv[n * 360 * m + 360 * k + j];
        for (int i = N - npart2; i < N; i++) out[i] = tv[i];
    }
}

void bil_interleave(bool normal, int cod, int mod, const uint8_t* cw, uint8_t* cellbits) {
    bil_apply<uint8_t>(normal, cod, mod, cw, cellbits);
}

const std::vector<int>& bil_map(bool normal, int cod, int mod) {
    static std::mutex mtx;
    static std::map<int, std::vector<int>> cache;
    std::lock_guard<std::mutex> lk(mtx);
    int key = (normal ? 1000 : 0) + cod * 10 + mod;
    auto it = cache.find(key);
    if (it != cache.end()) return it->second;
    const int N = normal ? 64800 : 16200;
    std::vector<int> in(N), out(N);
    for (int i = 0; i < N; i++) in[i] = i;
    bil_apply<int>(normal, cod, mod, in.data(), out.data());
    const LdpcCode& c = ldpc_code(normal, cod);
    std::vector<int>& m = cache[key];
    m.resize(N);
    for (int t = 0; t < N; t++) m[t] = c.qc_to_nat[out[t]];
    return m;
}

// ===========================================================================
void plp_encode(const PlpFec& f, const uint8_t* bbp, std::vector<cf32>& cells) {
    const bool normal = f.normal();
    const int kp = f.kpayload();
    const LdpcCode& code = ldpc_code(normal, f.cod);
    std::vector<uint8_t> info(code.K, 0);
    const uint8_t* rnd = bb_randomizer_bits();
    for (int i = 0; i < kp; i++) info[i] = (uint8_t)(((bbp[i / 8] >> (7 - i % 8)) & 1) ^ rnd[i]);
    int outer = fec_outer(f.fec_type);
    if (outer == 2) {
        Bch b(normal);
        b.encode(info.data(), kp, info.data() + kp);
    } else if (outer == 1) {
        std::vector<uint8_t> bytes(kp / 8);
        for (int i = 0; i < kp; i++) bytes[i / 8] |= (uint8_t)(info[i] << (7 - i % 8));
        uint32_t crc = crc32_a3_bytes(bytes.data(), bytes.size());
        for (int i = 0; i < 32; i++) info[kp + i] = (crc >> (31 - i)) & 1;
    }
    std::vector<uint8_t> cw(code.N), cb(code.N);
    ldpc_encode(code, info.data(), cw.data());
    bil_interleave(normal, f.cod, f.mod, cw.data(), cb.data());
    std::vector<cf32> pts;
    constellation(f.mod, f.cod, pts);
    const int m = mod_bits(f.mod);
    cells.resize(code.N / m);
    for (size_t c = 0; c < cells.size(); c++) {
        int idx = 0;
        for (int k = 0; k < m; k++) idx = (idx << 1) | cb[c * m + k];
        cells[c] = pts[idx];
    }
}

PlpDecoder::PlpDecoder(const PlpFec& f) : f_(f) {
    dm_.init(f.mod, f.cod);
    ldpc_ = std::make_unique<LdpcDecoder>(ldpc_code(f.normal(), f.cod));
    if (fec_outer(f.fec_type) == 2) bch_ = std::make_unique<Bch>(f.normal());
    llr_cells_.resize(f.N());
    for (int l = 0; l < kLanes; l++) {
        llr_nat_[l].resize(f.N());
        hard_[l].resize(f.N());
    }
}

void PlpDecoder::decode(const cf32* const* cells, const float* const* csi, int nblk, int max_iter,
                        FecResult* out, const bool* remod) {
    const int N = f_.N();
    const std::vector<int>& map = bil_map(f_.normal(), f_.cod, f_.mod);
    for (int b = 0; b < nblk; b++) {
        dm_.demap(cells[b], csi[b], f_.cells(), llr_cells_.data());
        float* ln = llr_nat_[b].data();
        for (int t = 0; t < N; t++) ln[map[t]] = llr_cells_[t];
    }
    const float* lp[kLanes];
    uint8_t* hp[kLanes];
    bool ok[kLanes];
    for (int b = 0; b < kLanes; b++) {
        lp[b] = llr_nat_[b].data();
        hp[b] = hard_[b].data();
    }
    int it = ldpc_->decode(lp, nblk, max_iter, hp, ok);
    const int kp = f_.kpayload();
    const int K = ldpc_->code().K;
    const uint8_t* rnd = bb_randomizer_bits();
    for (int b = 0; b < nblk; b++) {
        FecResult& r = out[b];
        r.iterations = it;
        uint8_t* bits = hard_[b].data();
        bool good = ok[b];
        int outer = fec_outer(f_.fec_type);
        if (outer == 2) {
            int c = bch_->decode(bits, K);
            if (c < 0) good = false;
            else r.bch_fixed = c;
            if (c >= 0 && !ok[b]) good = true;  // BCH cleaned up residual errors
        } else if (outer == 1) {
            std::vector<uint8_t> bytes(kp / 8, 0);
            for (int i = 0; i < kp; i++) bytes[i / 8] |= (uint8_t)(bits[i] << (7 - i % 8));
            uint32_t crc = crc32_a3_bytes(bytes.data(), bytes.size());
            uint32_t rx = 0;
            for (int i = 0; i < 32; i++) rx = (rx << 1) | bits[kp + i];
            good = (crc == rx);
        }
        r.ok = good;
        r.bbp.assign(kp / 8, 0);
        for (int i = 0; i < kp; i++) r.bbp[i / 8] |= (uint8_t)((bits[i] ^ rnd[i]) << (7 - i % 8));
        if (remod && remod[b]) {
            // cell bit t carries natural codeword bit map[t] (BCH-corrected
            // information part, LDPC decisions for the parity)
            const int m = mod_bits(f_.mod), nc = f_.cells();
            const std::vector<cf32>& pts = dm_.points();
            r.remod.resize((size_t)nc);
            for (int c = 0; c < nc; c++) {
                int idx = 0;
                for (int k = 0; k < m; k++) idx = (idx << 1) | (bits[map[(size_t)c * m + k]] & 1);
                r.remod[(size_t)c] = pts[(size_t)idx];
            }
        } else {
            r.remod.clear();
        }
    }
}

}  // namespace a3
}  // namespace atscrx
