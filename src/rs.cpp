// SPDX-License-Identifier: GPL-3.0-or-later
#include "rs.h"

#include <cstring>

namespace atscrx {

ReedSolomon::ReedSolomon(int gfpoly, int fcr, int nroots) : fcr_(fcr), nroots_(nroots) {
    int x = 1;
    for (int i = 0; i < 255; i++) {
        exp_[i] = (uint8_t)x;
        log_[x] = i;
        x <<= 1;
        if (x & 0x100) x ^= gfpoly;
    }
    for (int i = 255; i < 512; i++) exp_[i] = exp_[i - 255];
    log_[0] = 0;  // never used for zero (guarded)
    synd_mul_.assign(nroots, std::array<uint8_t, 256>{});
    for (int i = 0; i < nroots; i++)
        for (int v = 0; v < 256; v++) synd_mul_[i][v] = mul((uint8_t)v, exp_[(fcr + i) % 255]);
    // generator g(x) = prod_{i=0}^{nroots-1} (x - alpha^(fcr+i)); stored highest degree first
    gen_.assign(1, 1);
    for (int i = 0; i < nroots; i++) {
        uint8_t root = exp_[(fcr + i) % 255];
        std::vector<uint8_t> ng(gen_.size() + 1, 0);
        for (size_t j = 0; j < gen_.size(); j++) {
            ng[j] ^= gen_[j];                 // * x
            ng[j + 1] ^= mul(gen_[j], root);  // * root
        }
        gen_.swap(ng);
    }
}

void ReedSolomon::encode(const uint8_t* data, int k, uint8_t* parity) const {
    std::vector<uint8_t> rem(nroots_, 0);
    for (int i = 0; i < k; i++) {
        uint8_t fb = data[i] ^ rem[0];
        memmove(&rem[0], &rem[1], nroots_ - 1);
        rem[nroots_ - 1] = 0;
        if (fb)
            for (int j = 0; j < nroots_; j++) rem[j] ^= mul(fb, gen_[j + 1]);
    }
    memcpy(parity, rem.data(), nroots_);
}

int ReedSolomon::decode(uint8_t* r, int len) const {
    const int nr = nroots_;
    uint8_t s[64] = {0};
    for (int j = 0; j < len; j++) {
        const uint8_t v = r[j];
        for (int i = 0; i < nr; i++) s[i] = synd_mul_[i][s[i]] ^ v;
    }
    bool all_zero = true;
    for (int i = 0; i < nr; i++)
        if (s[i]) all_zero = false;
    if (all_zero) return 0;

    // Berlekamp-Massey
    uint8_t lambda[65] = {0}, b[65] = {0}, t[65];
    lambda[0] = 1;
    b[0] = 1;
    int L = 0, m = 1;
    uint8_t bb = 1;
    for (int k = 0; k < nr; k++) {
        uint8_t d = s[k];
        for (int i = 1; i <= L; i++) d ^= mul(lambda[i], s[k - i]);
        if (d == 0) {
            m++;
        } else if (2 * L <= k) {
            memcpy(t, lambda, sizeof t);
            uint8_t coef = div(d, bb);
            for (int i = 0; i + m <= nr; i++) lambda[i + m] ^= mul(coef, b[i]);
            L = k + 1 - L;
            memcpy(b, t, sizeof b);
            bb = d;
            m = 1;
        } else {
            uint8_t coef = div(d, bb);
            for (int i = 0; i + m <= nr; i++) lambda[i + m] ^= mul(coef, b[i]);
            m++;
        }
    }
    int deg = 0;
    for (int i = 0; i <= nr; i++)
        if (lambda[i]) deg = i;
    if (deg != L || 2 * L > nr) return -1;

    // Chien search over the actual codeword positions
    int pos[64], nerr = 0;
    for (int j = 0; j < len && nerr <= L; j++) {
        int p = len - 1 - j;                // polynomial degree of byte j
        int xinv = (255 - (p % 255)) % 255; // log alpha^-p
        uint8_t v = lambda[0];
        for (int i = 1; i <= L; i++)
            if (lambda[i]) v ^= exp_[(log_[lambda[i]] + i * xinv) % 255];
        if (v == 0) pos[nerr++] = j;
    }
    if (nerr != L) return -1;

    // Forney: omega(x) = s(x) lambda(x) mod x^nr
    uint8_t omega[64];
    for (int i = 0; i < nr; i++) {
        uint8_t acc = 0;
        for (int k = 0; k <= i && k <= L; k++) acc ^= mul(lambda[k], s[i - k]);
        omega[i] = acc;
    }
    for (int e = 0; e < nerr; e++) {
        int p = len - 1 - pos[e];
        int xinv = (255 - (p % 255)) % 255;
        uint8_t num = 0;
        for (int i = 0; i < nr; i++)
            if (omega[i]) num ^= exp_[(log_[omega[i]] + i * xinv) % 255];
        uint8_t den = 0;
        for (int i = 1; i <= L; i += 2)
            if (lambda[i]) den ^= exp_[(log_[lambda[i]] + (i - 1) * xinv) % 255];
        if (den == 0) return -1;
        uint8_t val = div(num, den);
        // multiply by X^(1-fcr)
        int ex = ((1 - fcr_) % 255 + 255) % 255;
        if (val && ex) val = exp_[(log_[val] + (ex * (p % 255)) % 255) % 255];
        r[pos[e]] ^= val;
    }
    return nerr;
}

}  // namespace atscrx
