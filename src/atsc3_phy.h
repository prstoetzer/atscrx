// SPDX-License-Identifier: GPL-3.0-or-later
// ATSC 3.0 physical layer definitions shared by the receiver and the test
// transmitter: FFT/GI/pilot parameters, carrier layouts, frequency interleaver,
// constellations, FEC parameters, scramblers, CRC-32 and BCH.
//
// Algorithms follow ATSC A/321 and A/322; table values and several details are
// taken from gr-atsc3 (Ron Economos, GPLv3), which is verified against the
// ATSC 3.0 validation and verification suite.
#pragma once

#include "common.h"

#include <array>

namespace atscrx {
namespace a3 {

constexpr int kMaxCarriers32K = 27649;

enum Mod { QPSK = 0, QAM16, QAM64, QAM256, QAM1024, QAM4096 };
inline int mod_bits(int mod) { return 2 + 2 * mod; }
const char* mod_name(int mod);
const char* rate_name(int cod);  // "2/15".."13/15"

inline int fft_size(int fft_code) { return 8192 << fft_code; }  // 0=8K 1=16K 2=32K
int gi_samples(int gi_code);                                   // 1..12
inline int sp_dx(int pat) {
    static const int dx[16] = {3, 3, 4, 4, 6, 6, 8, 8, 12, 12, 16, 16, 24, 24, 32, 32};
    return dx[pat & 15];
}
inline int sp_dy(int pat) { return (pat & 1) ? 4 : 2; }
int num_carriers(int fft_code, int cred);
inline double baseband_rate(int bsr) { return 0.384e6 * (16 + bsr); }

// --- preamble structure (bootstrap symbol 3) ---
struct PreambleStructure {
    bool valid = false;
    int fft_code = 0, gi_code = 1, dx = 3, l1b_mode = 1, power_idx = 0;
};
PreambleStructure preamble_structure(int ps);

// --- FEC ---
struct FecParams {
    int N = 0;        // LDPC code length (64800 / 16200)
    int K = 0;        // LDPC information length (= BCH codeword length)
    int type = 1;     // 0 = Type A, 1 = Type B
    int q = 0, q1 = 0, q2 = 0, m1 = 0, m2 = 0;
};
FecParams fec_params(bool normal, int cod);
// L1D_plp_fec_type: 0 BCH+16K 1 BCH+64K 2 CRC+16K 3 CRC+64K 4 16K 5 64K
inline bool fec_is_64k(int fec_type) { return (fec_type & 1) != 0; }
inline int fec_outer(int fec_type) { return fec_type <= 1 ? 2 : fec_type <= 3 ? 1 : 0; }  // 2 BCH 1 CRC 0 none
int payload_bits(int fec_type, int cod);  // Kpayload = BBP size in bits

// --- carrier layouts ---
enum CarrierType : uint8_t { CT_DATA = 0, CT_PREAMBLE = 1, CT_SP = 2, CT_CP = 3, CT_TR = 4 };
enum SymKind { SK_FIRST_PREAMBLE = 0, SK_PREAMBLE = 1, SK_SBS = 2, SK_DATA = 3 };

struct SymbolLayout {
    int fft = 8192;
    int noc = 0;                    // active carriers
    std::vector<uint8_t> type;      // per carrier
    std::vector<float> pilot;       // per carrier: pilot value (BPSK * boost), 0 for data
    std::vector<int> data;          // carrier indices of data cells, in order
    std::vector<int> pilots;        // carrier indices of all pilots (incl. CP)
    std::vector<int> cps;           // continual pilot carrier indices
};
// sym_index: symbol number counted from the first non-preamble symbol of the
// subframe (used for the scattered pilot phase). papr: 1 = tone reservation.
SymbolLayout make_layout(int fft_code, int cred, SymKind kind, int preamble_dx, int preamble_power_idx,
                         int sp_pattern, int sp_boost, int sym_index, int papr);
// Bin index (0..fft-1) of active carrier n
inline int carrier_to_bin(int n, int noc, int fft) {
    int k = n - (noc - 1) / 2;
    return k < 0 ? k + fft : k;
}

// --- frequency interleaver: tx out[n] = in[H[n]] ---
void freq_interleaver(int fft_code, int ncells, int sym_index, std::vector<int>& H);

// --- constellations ---
// points[i] for cell index i (MSB = first bit of the cell)
void constellation(int mod, int cod, std::vector<cf32>& points);
void l1_constellation(int l1_mode, bool l1d, std::vector<cf32>& points);

// --- L1 FEC parameters (A/322 6.5) ---
struct L1FecParams {
    int mode = 1;
    bool l1d = false;
    int nbch = 3240;        // LDPC K (3/15: 3240, 6/15: 6480)
    int cod = 1;            // 1 = 3/15, 4 = 6/15
    int groups = 36;        // parity groups
    int table = 0;          // shortening / permutation table row
    int mod_bits = 2;
    // derived for a given Ksig:
    int ksig = 0, nouter = 0, npad = 0, padbits = 0, nrepeat = 0, npunc = 0, nfec = 0, numbits = 0, cells = 0;
};
L1FecParams l1_fec_params(bool l1d, int mode, int ksig);

// --- scramblers / sequences ---
const uint8_t* l1_randomizer();      // byte sequence for L1 scrambling (>= 6312 bytes)
const uint8_t* bb_randomizer_bits(); // bit sequence (64800 bits) for BBP scrambling
const uint8_t* pilot_prbs();         // per-carrier reference bits

// --- CRC-32 (poly 0x00210801, init all ones, MSB first) ---
uint32_t crc32_a3_bits(const uint8_t* bits, int nbits);
uint32_t crc32_a3_bytes(const uint8_t* p, size_t n);

// --- BCH (t = 12) for 64K (GF(2^16), 192 parity) and 16K (GF(2^14), 168) ---
class Bch {
public:
    explicit Bch(bool normal);
    int parity_bits() const { return npar_; }
    // bits: codeword (k info + parity) as 0/1 bytes; returns corrected count or -1
    int decode(uint8_t* bits, int nbits) const;
    void encode(const uint8_t* info, int k, uint8_t* parity) const;

private:
    int m_, npar_, t_ = 12;
    std::vector<uint8_t> gen_;          // generator coefficients, degree npar_ .. 0
    std::vector<uint64_t> table_[8];    // byte-wise remainder tables (npar_ bits in 3 words)
    std::vector<uint16_t> exp_, log_;
    int nw_;
    void remainder(const uint8_t* bits, int nbits, uint64_t* rem) const;
};

}  // namespace a3
}  // namespace atscrx
