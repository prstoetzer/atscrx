// SPDX-License-Identifier: GPL-3.0-or-later
// ATSC 3.0 BICM: soft demapping, bit (de)interleaving, and the PLP FEC chain
// (BBP scrambling, BCH/CRC outer code, LDPC inner code).
#pragma once

#include "atsc3_ldpc.h"
#include "atsc3_phy.h"

#include <memory>

namespace atscrx {
namespace a3 {

// Max-log soft demapper. LLRs are produced in cell bit order (first bit of the
// cell = MSB of the constellation index); positive means "0".
class Demapper {
public:
    void init(int mod, int cod);                       // data constellations
    void init_points(const std::vector<cf32>& pts, int m);
    int bits() const { return m_; }
    void demap(const cf32* x, const float* w, int n, float* llr) const;
    const std::vector<cf32>& points() const { return pts_; }

private:
    void demap_sym2d(const cf32* x, const float* w, int n, float* llr) const;
    void setup_sym2d();
    int m_ = 2;
    bool nuq_ = false;
    std::vector<cf32> pts_;
    // quadrant-symmetric 2D constellations (QPSK, 16/64/256-QAM NUCs):
    // first-quadrant base points and, per non-quadrant bit, the base points
    // labelled 0 / 1
    bool sym2d_ = false;
    std::vector<float> bu_, bv_;
    std::vector<std::vector<int>> set0_, set1_;
    // NUQ: per-axis levels
    std::vector<float> lvl_i_, lvl_q_;  // indexed by axis value
    std::vector<int> pos_i_, pos_q_;    // axis bit n -> cell bit position
};

// Bit interleaver (A/322 6.2.x), data path. tx: QC-ordered codeword -> cell bit
// sequence. map(): cell bit position -> natural LDPC variable index.
void bil_interleave(bool normal, int cod, int mod, const uint8_t* cw_qc, uint8_t* cellbits);
const std::vector<int>& bil_map(bool normal, int cod, int mod);

// One PLP FEC configuration
struct PlpFec {
    int fec_type = 0, mod = 0, cod = 0;
    bool normal() const { return fec_is_64k(fec_type); }
    int N() const { return normal() ? 64800 : 16200; }
    int cells() const { return N() / mod_bits(mod); }
    int kpayload() const { return payload_bits(fec_type, cod); }
};

// TX: BBP bytes (kpayload/8) -> constellation cells
void plp_encode(const PlpFec& f, const uint8_t* bbp, std::vector<cf32>& cells);

// RX: decode a batch of FEC blocks (up to kLanes) of the same configuration.
struct FecResult {
    std::vector<uint8_t> bbp;  // kpayload/8 bytes (descrambled)
    bool ok = false;           // LDPC converged and outer code passed
    int iterations = 0;
    int bch_fixed = 0;
    int64_t abs = -1;          // stream position of the block's first cell (set by the caller)
    std::vector<cf32> remod;   // LDM core: the decided codeword mapped back onto the constellation
};
class PlpDecoder {
public:
    explicit PlpDecoder(const PlpFec& f);
    // cells/csi: nblk blocks of f.cells() each. remod[b]: also return block b's
    // decided codeword as constellation points (LDM core-layer cancellation)
    void decode(const cf32* const* cells, const float* const* csi, int nblk, int max_iter, FecResult* out,
                const bool* remod = nullptr);
    const PlpFec& fec() const { return f_; }

private:
    PlpFec f_;
    Demapper dm_;
    std::unique_ptr<LdpcDecoder> ldpc_;
    std::unique_ptr<Bch> bch_;
    std::vector<float> llr_cells_, llr_nat_[kLanes];
    std::vector<uint8_t> hard_[kLanes];
};

}  // namespace a3
}  // namespace atscrx
