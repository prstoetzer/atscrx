// SPDX-License-Identifier: GPL-3.0-or-later
// ATSC 3.0 LDPC codes (A/322 6.1.3): Type A (rates 2-5/15 and 7/15 for 64K,
// 2-5/15 for 16K) and Type B. Parity-check matrix in natural parity order,
// a gr-atsc3-style encoder, and a layered normalized min-sum decoder that
// processes up to kLanes codewords at once (SIMD across codewords).
#pragma once

#include "atsc3_phy.h"

namespace atscrx {
namespace a3 {

struct LdpcCode {
    bool normal = true;
    int cod = 0;
    FecParams p;
    int N = 0, K = 0, M = 0;
    // H in CSR form over natural-order variables:
    //   Type B: [info K | parity M]; Type A: [info K | p1 M1 | p2 M2]
    std::vector<int> row_ptr, col;
    int max_row_deg = 0;
    // Transmitted ("QC") order -> natural variable index. QC order is the
    // encoder output order seen by the bit interleaver: [info | parity
    // interleaved in 360-bit groups].
    std::vector<int> qc_to_nat;
    // encoder LUTs (per parity bit: contributing info / QC-position indices)
    std::vector<std::vector<int>> lut, aux;
};

const LdpcCode& ldpc_code(bool normal, int cod);

// Encode K info bits (0/1 bytes) into an N-bit codeword in QC order.
void ldpc_encode(const LdpcCode& c, const uint8_t* info, uint8_t* cw);

constexpr int kLanes = 8;

class LdpcDecoder {
public:
    explicit LdpcDecoder(const LdpcCode& c);
    // llr[lane] points to N LLRs in natural order (positive = bit 0).
    // Hard decisions written to bits[lane] (N bytes). Returns the number of
    // iterations used; ok[lane] tells whether all parity checks are met.
    int decode(const float* const* llr, int nlanes, int max_iter, uint8_t* const* bits, bool* ok);
    const LdpcCode& code() const { return c_; }

private:
    bool syndrome_ok(int lane) const;
    const LdpcCode& c_;
    std::vector<float> L_, Q_, m1_, m2_, ix_;  // ix_: index of min1 (as float)
    std::vector<uint8_t> ts_, es_;
    std::vector<int> rp_, col_, newidx_;  // reordered H (see constructor)
};

}  // namespace a3
}  // namespace atscrx
