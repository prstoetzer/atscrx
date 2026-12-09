// SPDX-License-Identifier: GPL-3.0-or-later
// Reed-Solomon codec over GF(2^8) (Berlekamp-Massey / Chien / Forney).
#pragma once

#include <array>
#include <cstdint>
#include <vector>

namespace atscrx {

class ReedSolomon {
public:
    // gfpoly: field generator polynomial, fcr: first consecutive root (log),
    // nroots: number of parity symbols. Primitive element is alpha (prim = 1).
    ReedSolomon(int gfpoly = 0x11d, int fcr = 0, int nroots = 20);
    // Decodes a (possibly shortened) codeword in place; data first, parity
    // last. Returns number of corrected symbols, or -1 if uncorrectable.
    int decode(uint8_t* cw, int len) const;
    // Systematic encode (for tests): parity has nroots bytes.
    void encode(const uint8_t* data, int k, uint8_t* parity) const;
    int nroots() const { return nroots_; }

private:
    inline uint8_t mul(uint8_t a, uint8_t b) const {
        return (a && b) ? exp_[log_[a] + log_[b]] : 0;
    }
    inline uint8_t div(uint8_t a, uint8_t b) const {
        return a ? exp_[log_[a] + 255 - log_[b]] : 0;
    }
    int fcr_, nroots_;
    uint8_t exp_[512];
    int log_[256];
    std::vector<uint8_t> gen_;  // generator polynomial, gen_[0] = x^nroots coeff
    std::vector<std::array<uint8_t, 256>> synd_mul_;  // x * alpha^(fcr+i)
};

}  // namespace atscrx
