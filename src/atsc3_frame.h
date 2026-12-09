// SPDX-License-Identifier: GPL-3.0-or-later
// ATSC 3.0 frame structure (symbol list, cell counts), time interleavers
// (convolutional and hybrid, A/322 7.1) and FEC-block reassembly.
#pragma once

#include "atsc3_l1.h"
#include "atsc3_phy.h"

namespace atscrx {
namespace a3 {

struct SymInfo {
    int sf = -1;            // subframe, -1 = preamble
    SymKind kind = SK_DATA;
    int fft_code = 0, gi = 1, len = 0, cred = 0, sp = 0, spb = 0, pdx = 3, pidx = 0;
    int l = 0;              // scattered pilot phase index within the subframe
    int fi_idx = 0;         // frequency interleaver symbol index
    bool fi = true;
    int cells = 0;          // data cells (incl. SBS null cells)
    int nulls = 0;          // SBS null cells
};

struct FrameLayout {
    std::vector<SymInfo> syms;
    int npre = 0;
    int l1b_cells = 0, l1d_cells = 0;
    int pre_cells = 0;                 // data cells of all preamble symbols
    std::vector<int> sf_first;         // first symbol index of each subframe
    std::vector<int> sf_cells;         // data cell stream length of each subframe
    int64_t samples = 0;               // samples after the bootstrap
    bool complete = false;             // false: only preamble (+ subframe 0) known
};

// Preamble symbols from the preamble structure and L1-Basic (or just the
// first preamble symbol when b == nullptr). Subframes need L1-Detail.
bool make_frame_layout(const PreambleStructure& ps, const L1Basic* b, const L1Detail* d, FrameLayout& f);

// --- convolutional time (de)interleaver -------------------------------------
class ConvInterleaver {
public:
    // tx: row r delays by r passes; rx: by (depth-1-r) passes
    void init(int depth, bool rx);
    int depth() const { return d_; }
    int commutator() const { return comm_; }
    void set_commutator(int c) { comm_ = c % d_; }
    void process(const cf32* in, const float* w, int n, cf32* out, float* wout);

private:
    int d_ = 0;
    bool rx_ = true;
    std::vector<std::vector<cf32>> rows_;
    std::vector<std::vector<float>> wrows_;
    std::vector<int> pos_;
    int comm_ = 0;
};
int cti_depth_rows(int code);  // 0..5 -> 512,724,887,1024,1254,1448

// --- hybrid time interleaver (intra-subframe, no CDL) -----------------------
struct HtiTables {
    int fec_cells = 0, nfec_max = 0;
    std::vector<int> nfec;                              // per TI block
    std::vector<std::vector<std::vector<int>>> Lr;      // [ti block][fec block][cell]
    std::vector<std::vector<int>> tbi;                  // [ti block] twisted block addresses
};
void hti_tables(int ti_blocks, int fec_blocks, int fec_blocks_max, int fec_cells, HtiTables& t);
void hti_interleave(const HtiTables& t, bool cell_il, const cf32* in, cf32* out);
void hti_deinterleave(const HtiTables& t, bool cell_il, const cf32* in, const float* w, cf32* out, float* wout);

// --- FEC block reassembly from an indexed cell stream ------------------------
class FecAssembler {
public:
    void init(int fec_cells) {
        fc_ = fec_cells;
        reset();
    }
    void reset() {
        buf_.clear();
        w_.clear();
        base_ = 0;
        next_ = -1;
        valid_from_ = 0;
    }
    int fec_cells() const { return fc_; }
    // append cells whose absolute stream index starts at abs
    void push(int64_t abs, const cf32* c, const float* w, int n);
    // absolute index of a FEC block start (from signalling)
    void align(int64_t abs_start);
    void set_valid_from(int64_t abs) { valid_from_ = abs; }
    // next complete FEC block; abs (optional) receives its first cell's position
    bool pop(std::vector<cf32>& c, std::vector<float>& w, int64_t* abs = nullptr);
    int64_t end() const { return base_ + (int64_t)buf_.size(); }

private:
    int fc_ = 0;
    std::vector<cf32> buf_;
    std::vector<float> w_;
    int64_t base_ = 0, next_ = -1, valid_from_ = 0;
};

}  // namespace a3
}  // namespace atscrx
