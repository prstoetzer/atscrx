// SPDX-License-Identifier: GPL-3.0-or-later
#include "atsc3_frame.h"

namespace atscrx {
namespace a3 {

bool make_frame_layout(const PreambleStructure& ps, const L1Basic* b, const L1Detail* d, FrameLayout& f) {
    f = FrameLayout();
    if (!ps.valid) return false;
    const int papr = b ? ((b->papr == 1 || b->papr == 3) ? 1 : 0) : 0;
    const int npre = b ? b->preamble_num_symbols + 1 : 1;
    f.npre = npre;
    const int gp = gi_samples(ps.gi_code), np = fft_size(ps.fft_code);
    for (int i = 0; i < npre; i++) {
        SymInfo s;
        s.sf = -1;
        s.kind = i == 0 ? SK_FIRST_PREAMBLE : SK_PREAMBLE;
        s.fft_code = ps.fft_code;
        s.gi = ps.gi_code;
        s.len = np + gp;
        s.cred = i == 0 ? 4 : (b ? b->preamble_cred : 0);
        s.pdx = ps.dx;
        s.pidx = ps.power_idx;
        s.fi_idx = i;
        s.fi = true;
        SymbolLayout L = make_layout(s.fft_code, s.cred, s.kind, s.pdx, s.pidx, 0, 0, 0, papr);
        s.cells = (int)L.data.size();
        f.pre_cells += s.cells;
        f.samples += s.len;
        f.syms.push_back(s);
    }
    if (!b) return true;
    f.l1b_cells = l1_fec_params(false, ps.l1b_mode, 200).cells;
    f.l1d_cells = b->l1d_total_cells;
    if (!d) return true;
    const int nsf = b->num_subframes + 1;
    if ((int)d->subframes.size() != nsf) return false;
    for (int i = 0; i < nsf; i++) {
        const SubframeInfo& sf = d->subframes[i];
        if (sf.fft > 2 || sf.gi < 1 || sf.gi > 12 || sf.sp > 15 || sf.spb > 4 || sf.cred > 4) return false;
        f.sf_first.push_back((int)f.syms.size());
        const int n = sf.nsyms + 1;
        const int N = fft_size(sf.fft), G = gi_samples(sf.gi);
        int cells = i == 0 ? std::max(0, f.pre_cells - f.l1b_cells - f.l1d_cells) : 0;
        for (int k = 0; k < n; k++) {
            SymInfo s;
            s.sf = i;
            bool sbs = (k == 0 && sf.sbs_first) || (k == n - 1 && sf.sbs_last);
            s.kind = sbs ? SK_SBS : SK_DATA;
            s.fft_code = sf.fft;
            s.gi = sf.gi;
            s.len = N + G + (b->flm == 0 ? b->excess_samples : 0);
            s.cred = sf.cred;
            s.sp = sf.sp;
            s.spb = sf.spb;
            s.l = k;
            s.fi_idx = i == 0 ? npre + k : k;
            s.fi = sf.freq_interleaver != 0;
            SymbolLayout L = make_layout(s.fft_code, s.cred, s.kind, 3, 0, s.sp, s.spb, s.l, papr);
            s.cells = (int)L.data.size();
            s.nulls = sbs ? sf.sbs_null_cells : 0;
            if (s.nulls > s.cells) return false;
            cells += s.cells - s.nulls;
            f.samples += s.len;
            f.syms.push_back(s);
        }
        f.sf_cells.push_back(cells);
    }
    if (b->flm == 1) f.samples += b->additional_samples;
    f.complete = true;
    return true;
}

// ===========================================================================
int cti_depth_rows(int code) {
    static const int d[6] = {512, 724, 887, 1024, 1254, 1448};
    return d[std::max(0, std::min(5, code))];
}

void ConvInterleaver::init(int depth, bool rx) {
    d_ = depth;
    rx_ = rx;
    rows_.assign(depth, {});
    wrows_.assign(depth, {});
    pos_.assign(depth, 0);
    for (int r = 0; r < depth; r++) {
        int len = rx ? depth - 1 - r : r;
        rows_[r].assign(len, cf32(0, 0));
        wrows_[r].assign(len, 0.f);
    }
    comm_ = 0;
}

void ConvInterleaver::process(const cf32* in, const float* w, int n, cf32* out, float* wout) {
    for (int i = 0; i < n; i++) {
        auto& row = rows_[comm_];
        if (row.empty()) {
            out[i] = in[i];
            if (wout) wout[i] = w ? w[i] : 0.f;
        } else {
            int& p = pos_[comm_];
            out[i] = row[p];
            row[p] = in[i];
            if (wout) wout[i] = wrows_[comm_][p];
            wrows_[comm_][p] = w ? w[i] : 0.f;
            if (++p >= (int)row.size()) p = 0;
        }
        if (++comm_ >= d_) comm_ = 0;
    }
}

// ===========================================================================
void hti_tables(int ti_blocks, int fec_blocks, int fec_blocks_max, int fec_cells, HtiTables& t) {
    t = HtiTables();
    t.fec_cells = fec_cells;
    t.nfec.resize(ti_blocks);
    for (int x = 0; x < ti_blocks; x++)
        t.nfec[x] = (x < ti_blocks - (fec_blocks % ti_blocks)) ? fec_blocks / ti_blocks : fec_blocks / ti_blocks + 1;
    t.nfec_max = fec_blocks_max / ti_blocks + (fec_blocks_max % ti_blocks != 0);
    int Nd = 0;
    for (int v = fec_cells; v; v >>= 1) Nd++;
    static const int lg11[2] = {0, 3}, lg12[2] = {0, 2}, lg13[4] = {0, 1, 4, 6}, lg14[6] = {0, 1, 4, 5, 9, 11},
                     lg15[4] = {0, 1, 2, 12};
    int deg, mask, states, xs;
    const int* lg;
    switch (Nd) {
        case 12: deg = 11; mask = 0x7ff; states = 4096; lg = lg12; xs = 2; break;
        case 13: deg = 12; mask = 0xfff; states = 8192; lg = lg13; xs = 4; break;
        case 14: deg = 13; mask = 0x1fff; states = 16384; lg = lg14; xs = 6; break;
        case 15: deg = 14; mask = 0x3fff; states = 32768; lg = lg15; xs = 4; break;
        default: deg = 10; mask = 0x3ff; states = 2048; lg = lg11; xs = 2; break;
    }
    t.Lr.resize(ti_blocks);
    for (int x = 0; x < ti_blocks; x++) {
        // P_r: bit-reversed counter
        std::vector<int> P(t.nfec[x]);
        int k = 0;
        for (int r = 0; r < t.nfec[x]; r++) {
            long long Pr = fec_cells;
            while (Pr >= fec_cells) {
                Pr = 0;
                for (int j = 0; j < Nd; j++) Pr |= (long long)(k & (1 << j)) << ((Nd + 16) - 1 - j * 2);
                Pr >>= 16;
                k++;
            }
            P[r] = (int)Pr;
        }
        t.Lr[x].resize(t.nfec[x]);
        for (int i = 0; i < t.nfec[x]; i++) {
            std::vector<int>& h = t.Lr[x][i];
            h.reserve(fec_cells);
            int lfsr = 0;
            for (int j = 0; j < states; j++) {
                if (j == 0 || j == 1) lfsr = 0;
                else if (j == 2) lfsr = 1;
                else {
                    int r = 0;
                    for (int q = 0; q < xs; q++) r ^= (lfsr >> lg[q]) & 1;
                    lfsr &= mask;
                    lfsr >>= 1;
                    lfsr |= r << (deg - 1);
                }
                int v = lfsr | ((j % 2) << deg);
                if (v < fec_cells) h.push_back((v + P[i]) % fec_cells);
            }
            lfsr &= mask;  // keep sequence local per FEC block (as in gr-atsc3)
        }
    }
    t.tbi.resize(ti_blocks);
    for (int x = 0; x < ti_blocks; x++) {
        std::vector<int>& h = t.tbi[x];
        for (int n = 0; n < fec_cells * t.nfec_max; n++) {
            int Ri = n % fec_cells;
            int Ti = Ri % t.nfec_max;
            int Ci = (Ti + n / fec_cells) % t.nfec_max;
            int a = fec_cells * Ci + Ri;
            if (a >= (t.nfec_max - t.nfec[x]) * fec_cells) h.push_back(a);
        }
    }
}

void hti_interleave(const HtiTables& t, bool ci, const cf32* in, cf32* out) {
    const int fc = t.fec_cells;
    int total = 0;
    for (int v : t.nfec) total += v;
    std::vector<cf32> tmp((size_t)total * fc);
    size_t o = 0;
    const cf32* p = in;
    for (size_t x = 0; x < t.nfec.size(); x++)
        for (int j = 0; j < t.nfec[x]; j++) {
            for (int n = 0; n < fc; n++) tmp[o++] = ci ? p[t.Lr[x][j][n]] : p[n];
            p += fc;
        }
    const cf32* q = tmp.data();
    cf32* d = out;
    for (size_t x = 0; x < t.nfec.size(); x++) {
        int voff = (t.nfec_max - t.nfec[x]) * fc;
        const std::vector<int>& h = t.tbi[x];
        for (int n = 0; n < fc * t.nfec[x]; n++) *d++ = q[h[n] - voff];
        q += (size_t)fc * t.nfec[x];
    }
}

void hti_deinterleave(const HtiTables& t, bool ci, const cf32* in, const float* w, cf32* out, float* wout) {
    const int fc = t.fec_cells;
    int total = 0;
    for (int v : t.nfec) total += v;
    std::vector<cf32> tmp((size_t)total * fc);
    std::vector<float> tw((size_t)total * fc);
    const cf32* s = in;
    const float* sw = w;
    size_t base = 0;
    for (size_t x = 0; x < t.nfec.size(); x++) {
        int voff = (t.nfec_max - t.nfec[x]) * fc;
        const std::vector<int>& h = t.tbi[x];
        for (int n = 0; n < fc * t.nfec[x]; n++) {
            tmp[base + h[n] - voff] = *s++;
            tw[base + h[n] - voff] = *sw++;
        }
        base += (size_t)fc * t.nfec[x];
    }
    size_t o = 0;
    for (size_t x = 0; x < t.nfec.size(); x++)
        for (int j = 0; j < t.nfec[x]; j++) {
            if (ci) {
                for (int n = 0; n < fc; n++) {
                    out[o + t.Lr[x][j][n]] = tmp[o + n];
                    wout[o + t.Lr[x][j][n]] = tw[o + n];
                }
            } else {
                for (int n = 0; n < fc; n++) {
                    out[o + n] = tmp[o + n];
                    wout[o + n] = tw[o + n];
                }
            }
            o += fc;
        }
}

// ===========================================================================
void FecAssembler::push(int64_t abs, const cf32* c, const float* w, int n) {
    if (abs != end()) {
        // discontinuity: restart the stream here
        buf_.clear();
        w_.clear();
        base_ = abs;
        if (next_ >= 0 && next_ < abs) {
            int64_t k = (abs - next_ + fc_ - 1) / fc_;
            next_ += k * fc_;
        }
    }
    buf_.insert(buf_.end(), c, c + n);
    w_.insert(w_.end(), w, w + n);
}

void FecAssembler::align(int64_t a) {
    if (next_ >= 0) {
        int64_t d = ((a - next_) % fc_ + fc_) % fc_;
        if (d == 0) return;  // consistent
        LOGV("ATSC3: FEC block alignment changed (%lld)", (long long)d);
    }
    next_ = a;
    while (next_ - fc_ >= base_) next_ -= fc_;
}

bool FecAssembler::pop(std::vector<cf32>& c, std::vector<float>& w, int64_t* abs) {
    if (next_ < 0) return false;
    while (true) {
        if (next_ < base_) {
            next_ += fc_;
            continue;
        }
        if (next_ + fc_ > end()) {
            // drop consumed prefix
            int64_t drop = next_ - base_;
            if (drop > 0) {
                buf_.erase(buf_.begin(), buf_.begin() + drop);
                w_.erase(w_.begin(), w_.begin() + drop);
                base_ = next_;
            }
            return false;
        }
        size_t off = (size_t)(next_ - base_);
        bool valid = next_ >= valid_from_;
        if (valid) {
            c.assign(buf_.begin() + off, buf_.begin() + off + fc_);
            w.assign(w_.begin() + off, w_.begin() + off + fc_);
            if (abs) *abs = next_;
        }
        next_ += fc_;
        if (valid) return true;
    }
}

}  // namespace a3
}  // namespace atscrx
