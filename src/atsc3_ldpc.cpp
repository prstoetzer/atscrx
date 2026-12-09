// SPDX-License-Identifier: GPL-3.0-or-later
#include "atsc3_ldpc.h"
#include "simd8.h"

#include "atsc3_tables_gen.h"

#include <map>
#include <memory>
#include <mutex>

namespace atscrx {
namespace a3 {

static void build(LdpcCode& c) {
    const FecParams& p = c.p;
    const int N = p.N, K = p.K, M = N - K;
    c.N = N;
    c.K = K;
    c.M = M;
    const uint16_t* tab = tbl::ldpc_tab_ptr[c.normal ? 0 : 1][c.cod];
    const int rows = tbl::ldpc_tab_dims[c.normal ? 0 : 1][c.cod][0];
    const int cols = tbl::ldpc_tab_dims[c.normal ? 0 : 1][c.cod][1];
    std::vector<std::vector<int>> chk(M);
    c.lut.assign(M, {});
    c.aux.assign(M, {});
    c.qc_to_nat.resize(N);
    for (int i = 0; i < K; i++) c.qc_to_nat[i] = i;
    if (p.type == 1) {
        const int q = p.q;
        for (int r = 0; r < K / 360; r++) {
            const uint16_t* row = tab + r * cols;
            for (int n = 0; n < 360; n++) {
                int im = r * 360 + n;
                for (int k = 1; k <= row[0]; k++) {
                    int pb = (row[k] + n * q) % M;
                    chk[pb].push_back(im);
                    c.lut[pb].push_back(im);
                }
            }
        }
        for (int i = 0; i < M; i++) {
            chk[i].push_back(K + i);
            if (i > 0) chk[i].push_back(K + i - 1);
        }
        for (int t = 0; t < q; t++)
            for (int s = 0; s < 360; s++) c.qc_to_nat[K + 360 * t + s] = K + q * s + t;
    } else {
        const int q1 = p.q1, q2 = p.q2, m1 = p.m1, m2 = p.m2;
        auto map_addr = [&](int x, int n) {
            return x < m1 ? (x + n * q1) % m1 : m1 + (x - m1 + n * q2) % m2;
        };
        const int info_rows = K / 360;
        for (int r = 0; r < rows; r++) {
            const uint16_t* row = tab + r * cols;
            for (int n = 0; n < 360; n++) {
                int im = r * 360 + n;
                for (int k = 1; k <= row[0]; k++) {
                    int pb = map_addr(row[k], n);
                    if (r < info_rows) {
                        chk[pb].push_back(im);
                        c.lut[pb].push_back(im);
                    } else {
                        // first-part parity bit at QC position im feeds the second part
                        int j = im - K;  // QC index within p1
                        int nat = K + q1 * (j % 360) + j / 360;
                        if (pb >= m1) {
                            chk[pb].push_back(nat);
                            c.aux[pb].push_back(im);
                        }
                    }
                }
            }
        }
        for (int i = 0; i < m1; i++) {
            chk[i].push_back(K + i);
            if (i > 0) chk[i].push_back(K + i - 1);
        }
        for (int i = 0; i < m2; i++) chk[m1 + i].push_back(K + m1 + i);
        for (int t = 0; t < q1; t++)
            for (int s = 0; s < 360; s++) c.qc_to_nat[K + 360 * t + s] = K + q1 * s + t;
        for (int t = 0; t < q2; t++)
            for (int s = 0; s < 360; s++) c.qc_to_nat[K + m1 + 360 * t + s] = K + m1 + q2 * s + t;
    }
    c.row_ptr.resize(M + 1);
    c.row_ptr[0] = 0;
    size_t ne = 0;
    for (int i = 0; i < M; i++) ne += chk[i].size();
    c.col.reserve(ne);
    for (int i = 0; i < M; i++) {
        c.col.insert(c.col.end(), chk[i].begin(), chk[i].end());
        c.row_ptr[i + 1] = (int)c.col.size();
        c.max_row_deg = std::max(c.max_row_deg, (int)chk[i].size());
    }
}

const LdpcCode& ldpc_code(bool normal, int cod) {
    static std::mutex m;
    static std::map<int, std::unique_ptr<LdpcCode>> cache;
    std::lock_guard<std::mutex> lk(m);
    int key = (normal ? 100 : 0) + cod;
    auto it = cache.find(key);
    if (it != cache.end()) return *it->second;
    auto c = std::make_unique<LdpcCode>();
    c->normal = normal;
    c->cod = cod;
    c->p = fec_params(normal, cod);
    build(*c);
    auto& ref = *c;
    cache[key] = std::move(c);
    return ref;
}

void ldpc_encode(const LdpcCode& c, const uint8_t* info, uint8_t* out) {
    const FecParams& p = c.p;
    const int K = c.K, M = c.M;
    std::vector<uint8_t> buf(M);
    memcpy(out, info, K);
    for (int i = 0; i < M; i++) {
        uint8_t b = 0;
        for (int v : c.lut[i]) b ^= info[v];
        buf[i] = b;
    }
    if (p.type == 1) {
        for (int j = 1; j < M; j++) buf[j] ^= buf[j - 1];
        for (int t = 0; t < p.q; t++)
            for (int s = 0; s < 360; s++) out[K + 360 * t + s] = buf[p.q * s + t];
    } else {
        for (int j = 1; j < p.m1; j++) buf[j] ^= buf[j - 1];
        for (int t = 0; t < p.q1; t++)
            for (int s = 0; s < 360; s++) out[K + 360 * t + s] = buf[p.q1 * s + t];
        for (int i = 0; i < M; i++) {
            uint8_t b = 0;
            for (int v : c.aux[i]) b ^= out[v];
            buf[i] ^= b;
        }
        for (int t = 0; t < p.q2; t++)
            for (int s = 0; s < 360; s++) out[K + p.m1 + 360 * t + s] = buf[p.m1 + p.q2 * s + t];
    }
}

// ===========================================================================
// Layered normalised min-sum, SIMD across kLanes (= 8) codewords.
// Check-to-variable messages are kept in compressed form: per check node
// min1/min2 (already scaled), the index of min1 and the product of signs; per
// edge one byte with the sign of its variable-to-check message for each lane.
// This cuts memory traffic several times compared with a full message array.
static_assert(kLanes == 8, "sign bytes assume 8 lanes");

namespace {
using namespace simd;

struct SignLut {
    v8i m[256];  // sign-bit masks for a byte of 8 lane bits
    SignLut() {
        for (int b = 0; b < 256; b++)
            for (int w = 0; w < 8; w++) m[b][w] = ((b >> w) & 1) ? (int32_t)0x80000000u : 0;
    }
};
const SignLut& sign_lut() {
    static const SignLut t;
    return t;
}
}  // namespace

LdpcDecoder::LdpcDecoder(const LdpcCode& c) : c_(c) {
    // Processing order: the check nodes of each quasi-cyclic block row in turn
    // (checks a, a+q, a+2q, ... touch consecutive bits of each 360-bit group),
    // and variables renumbered in first-touch order. Any order is a valid
    // serial schedule; this one keeps the posterior LLR accesses local.
    const FecParams& p = c.p;
    std::vector<int> order;
    order.reserve(c.M);
    auto add_part = [&](int base, int m, int q) {
        if (q <= 0 || m != 360 * q) {
            for (int j = 0; j < m; j++) order.push_back(base + j);
            return;
        }
        for (int a = 0; a < q; a++)
            for (int b = 0; b < 360; b++) order.push_back(base + a + b * q);
    };
    if (p.type == 1) add_part(0, c.M, p.q);
    else {
        add_part(0, p.m1, p.q1);
        add_part(p.m1, p.m2, p.q2);
    }
    newidx_.assign(c.N, -1);
    int next = 0;
    rp_.assign(c.M + 1, 0);
    col_.clear();
    col_.reserve(c.col.size());
    for (int i = 0; i < c.M; i++) {
        const int ch = order[i];
        for (int e = c.row_ptr[ch]; e < c.row_ptr[ch + 1]; e++) {
            int v = c.col[e];
            if (newidx_[v] < 0) newidx_[v] = next++;
            col_.push_back(newidx_[v]);
        }
        rp_[i + 1] = (int)col_.size();
    }
    for (int v = 0; v < c.N; v++)
        if (newidx_[v] < 0) newidx_[v] = next++;  // (unconnected; not expected)
    L_.resize((size_t)c.N * kLanes);
    m1_.resize((size_t)c.M * kLanes);
    m2_.resize((size_t)c.M * kLanes);
    ix_.resize((size_t)c.M * kLanes);
    ts_.resize(c.M);
    es_.resize(c.col.size());
    Q_.resize((size_t)c.max_row_deg * kLanes);
}

bool LdpcDecoder::syndrome_ok(int lane) const {
    constexpr int W = kLanes;
    const int* rp = rp_.data();
    const int* col = col_.data();
    const float* L = L_.data();
    for (int ch = 0; ch < c_.M; ch++) {
        int par = 0;
        for (int e = rp[ch]; e < rp[ch + 1]; e++) par ^= L[(size_t)col[e] * W + lane] < 0 ? 1 : 0;
        if (par) return false;
    }
    return true;
}

int LdpcDecoder::decode(const float* const* llr, int nlanes, int max_iter, uint8_t* const* bits, bool* ok) {
    constexpr int W = kLanes;
    const int N = c_.N, M = c_.M;
    const int* rp = rp_.data();
    const int* col = col_.data();
    const int* nx = newidx_.data();
    float* L = L_.data();
    float* Q = Q_.data();
    float* m1 = m1_.data();
    float* m2 = m2_.data();
    float* ix = ix_.data();
    uint8_t* ts = ts_.data();
    uint8_t* es = es_.data();
    const v8i* S = sign_lut().m;
    for (int v = 0; v < N; v++) {
        float* d = L + (size_t)nx[v] * W;
        for (int w = 0; w < W; w++) d[w] = w < nlanes ? llr[w][v] : 0.f;
    }
    std::fill(m1_.begin(), m1_.end(), 0.f);
    std::fill(m2_.begin(), m2_.end(), 0.f);
    std::fill(ix_.begin(), ix_.end(), 0.f);
    std::fill(ts_.begin(), ts_.end(), 0);
    std::fill(es_.begin(), es_.end(), 0);
    const v8f alpha = splat(0.75f), big = splat(1e30f);
    const v8i sbit = v8i{0, 0, 0, 0, 0, 0, 0, 0} + (int32_t)0x80000000u, mbit = ~sbit;
    bool done[W];
    for (int w = 0; w < W; w++) done[w] = false;
    int it;
    for (it = 1; it <= max_iter; it++) {
        v8i unsat = v8i{0, 0, 0, 0, 0, 0, 0, 0};
        for (int ch = 0; ch < M; ch++) {
            const int e0 = rp[ch], deg = rp[ch + 1] - e0;
            float* pm1 = m1 + (size_t)ch * W;
            float* pm2 = m2 + (size_t)ch * W;
            float* pix = ix + (size_t)ch * W;
            const v8f M1 = ld(pm1), M2 = ld(pm2), OI = ld(pix);
            const v8i St = S[ts[ch]];
            v8f n1 = big, n2 = big, ki = splat(0.f);
            v8i sg = v8i{0, 0, 0, 0, 0, 0, 0, 0};
            for (int k = 0; k < deg; k++) {
                const v8f kf = splat((float)k);
                const v8f mag = sel(OI == kf, M2, M1);
                const v8f r = as_f(as_i(mag) ^ St ^ S[es[e0 + k]]);
                const v8f q = ld(L + (size_t)col[e0 + k] * W) - r;
                st(Q + (size_t)k * W, q);
                const v8f a = as_f(as_i(q) & mbit);
                const v8i lt1 = a < n1;
                n2 = sel(lt1, n1, vmin(a, n2));
                n1 = sel(lt1, a, n1);
                ki = sel(lt1, kf, ki);
                sg ^= as_i(q) & sbit;
            }
            const v8f N1 = n1 * alpha, N2 = n2 * alpha;
            st(pm1, N1);
            st(pm2, N2);
            st(pix, ki);
            ts[ch] = (uint8_t)movemask8(sg);
            v8i par = v8i{0, 0, 0, 0, 0, 0, 0, 0};
            for (int k = 0; k < deg; k++) {
                const v8f kf = splat((float)k);
                const v8f q = ld(Q + (size_t)k * W);
                const v8i qs = as_i(q) & sbit;
                const v8f mag = sel(ki == kf, N2, N1);
                const v8f lv = q + as_f(as_i(mag) ^ sg ^ qs);
                st(L + (size_t)col[e0 + k] * W, lv);
                es[e0 + k] = (uint8_t)movemask8(qs);
                par ^= as_i(lv);
            }
            unsat |= par;
        }
        int unsat_mask = movemask8(unsat);
        // the parities seen during the sweep are a cheap convergence hint; confirm
        // with an exact syndrome check only when every lane looked satisfied
        bool hint = (unsat_mask & ((1 << nlanes) - 1)) == 0;
        if (hint) {
            bool all = true;
            for (int w = 0; w < nlanes; w++) {
                done[w] = syndrome_ok(w);
                if (!done[w]) all = false;
            }
            if (all) break;
        }
    }
    if (it > max_iter) {
        for (int w = 0; w < nlanes; w++) done[w] = syndrome_ok(w);
    }
    for (int w = 0; w < nlanes; w++) {
        for (int v = 0; v < N; v++) bits[w][v] = L[(size_t)nx[v] * W + w] < 0 ? 1 : 0;
        ok[w] = done[w];
    }
    return std::min(it, max_iter);
}

}  // namespace a3
}  // namespace atscrx
