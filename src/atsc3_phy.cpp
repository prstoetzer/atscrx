// SPDX-License-Identifier: GPL-3.0-or-later
#include "atsc3_phy.h"

#include "atsc3_tables_gen.h"

#include <algorithm>
#include <mutex>

namespace atscrx {
namespace a3 {

const char* mod_name(int mod) {
    static const char* n[] = {"QPSK", "16QAM", "64QAM", "256QAM", "1024QAM", "4096QAM"};
    return (mod >= 0 && mod < 6) ? n[mod] : "?";
}
const char* rate_name(int cod) {
    static const char* n[] = {"2/15", "3/15", "4/15", "5/15", "6/15", "7/15",
                              "8/15", "9/15", "10/15", "11/15", "12/15", "13/15"};
    return (cod >= 0 && cod < 12) ? n[cod] : "?";
}

int gi_samples(int gi) {
    static const int g[13] = {0, 192, 384, 512, 768, 1024, 1536, 2048, 2432, 3072, 3648, 4096, 4864};
    return (gi >= 1 && gi <= 12) ? g[gi] : 0;
}

int num_carriers(int fft_code, int cred) {
    if (fft_code < 0 || fft_code > 2 || cred < 0 || cred > 4) return 0;
    return tbl::ref_carriers_table[fft_code][cred];
}

PreambleStructure preamble_structure(int ps) {
    PreambleStructure p;
    if (ps < 0 || ps >= 160) return p;
    p.valid = true;
    p.l1b_mode = ps % 5 + 1;
    int k = ps / 5;
    if (ps < 35) {
        p.fft_code = 0;
        p.gi_code = k + 1;
        p.power_idx = k;
    } else if (ps < 90) {
        p.fft_code = 1;
        p.gi_code = (k - 7) + 1;
        p.power_idx = 7 + (k - 7);
    } else {
        p.fft_code = 2;
        static const int gi32[14] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 9, 10, 10, 11, 12};
        static const int idx32[14] = {18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31};
        p.gi_code = gi32[k - 18];
        p.power_idx = idx32[k - 18];
    }
    p.dx = tbl::preamble_dx_table[p.power_idx];
    return p;
}

FecParams fec_params(bool normal, int cod) {
    FecParams f;
    f.N = normal ? 64800 : 16200;
    f.K = (normal ? 4320 : 1080) * (cod + 2);
    struct A {
        int q1, q2, m1, m2;
    };
    if (normal) {
        static const A a[12] = {{5, 151, 1800, 54360}, {5, 139, 1800, 50040}, {5, 127, 1800, 45720},
                                {4, 116, 1440, 41760}, {0, 0, 0, 0},           {3, 93, 1080, 33480},
                                {0, 0, 0, 0},          {0, 0, 0, 0},           {0, 0, 0, 0},
                                {0, 0, 0, 0},          {0, 0, 0, 0},           {0, 0, 0, 0}};
        if (cod <= 3 || cod == 5) {
            f.type = 0;
            f.q1 = a[cod].q1;
            f.q2 = a[cod].q2;
            f.m1 = a[cod].m1;
            f.m2 = a[cod].m2;
        }
    } else {
        static const A a[4] = {{9, 30, 3240, 10800}, {3, 33, 1080, 11880}, {3, 30, 1080, 10800},
                               {2, 28, 720, 10080}};
        if (cod <= 3) {
            f.type = 0;
            f.q1 = a[cod].q1;
            f.q2 = a[cod].q2;
            f.m1 = a[cod].m1;
            f.m2 = a[cod].m2;
        }
    }
    f.q = (f.N - f.K) / 360;
    return f;
}

int payload_bits(int fec_type, int cod) {
    bool normal = fec_is_64k(fec_type);
    int K = fec_params(normal, cod).K;
    switch (fec_outer(fec_type)) {
        case 2: return K - (normal ? 192 : 168);
        case 1: return K - 32;
        default: return K;
    }
}

// ===========================================================================
// Carrier layouts (port of gr-atsc3 pilotgenerator init_pilots)
static void extra_sp(int fft, int pat, int cred, std::vector<int>& v) {
    v.clear();
    bool even = (cred & 1) == 0;
    if (fft == 0) {
        switch (pat) {
            case 0: v = {1731}; break;
            case 1: v = {1731, 2886, 5733}; break;
            case 2: v = {1732}; break;
            case 3: v = {1732, 2888, 5724}; break;
            case 4: v = {1734}; break;
            case 5: v = {1734, 2892, 5730}; break;
            case 6: v = {1736}; break;
            case 7: v = {1736, 2896, 5720}; break;
            case 8: v = {1740}; break;
            case 9: v = {1740, 2904, 5748}; break;
            case 10: v = {1744}; break;
            case 11:
                v = {1744};
                if (even) { v.push_back(2912); v.push_back(5744); }
                break;
            case 14:
                if (even) v = {1696};
                break;
            case 15:
                switch (cred) {
                    case 0: v = {1696, 2880, 5728}; break;
                    case 2: v = {1696}; break;
                    case 3: v = {1696, 2880}; break;
                    case 4: v = {1696, 2880, 5728}; break;
                    default: break;
                }
                break;
            default: break;
        }
    } else if (fft == 1) {
        static const int a[16][3] = {{3471, 0, 0}, {3471, 5778, 11469}, {3460, 0, 0}, {3460, 5768, 11452},
                                     {3462, 0, 0}, {3462, 5772, 11466}, {3464, 0, 0}, {3464, 5776, 11448},
                                     {3468, 0, 0}, {3468, 5784, 11460}, {3472, 0, 0}, {3472, 5792, 11440},
                                     {3480, 0, 0}, {3480, 5808, 11496}, {3488, 0, 0}, {3488, 5824, 11488}};
        v.push_back(a[pat][0]);
        if (pat & 1) {
            if (pat != 15 || even) {
                v.push_back(a[pat][1]);
                v.push_back(a[pat][2]);
            }
        }
    } else {
        switch (pat) {
            case 0: v = {6939}; break;
            case 4: v = {6942}; break;
            case 6: v = {6920}; break;
            case 8: v = {6924}; break;
            case 10: v = {6928}; break;
            case 12: v = {6936}; break;
            case 14: v = {6944}; break;
            default: break;
        }
    }
}

SymbolLayout make_layout(int fft_code, int cred, SymKind kind, int pdx, int pidx, int pat, int boost,
                         int l, int papr) {
    SymbolLayout L;
    L.fft = fft_size(fft_code);
    const int maxc = num_carriers(fft_code, 0);
    int c = (kind == SK_FIRST_PREAMBLE) ? num_carriers(fft_code, 4) : num_carriers(fft_code, cred);
    L.noc = c;
    L.type.assign(c, CT_DATA);
    const int shift = (maxc - c) / 2;
    const int16_t* cpt;
    int ncp;
    const int16_t *tr, *tralt;
    int ntr;
    if (fft_code == 0) {
        cpt = tbl::continual_pilot_table_8K; ncp = 48;
        tr = tbl::trpapr_table_8K; tralt = tbl::trpapr_alt_table_8K; ntr = 72;
    } else if (fft_code == 1) {
        cpt = tbl::continual_pilot_table_16K; ncp = 96;
        tr = tbl::trpapr_table_16K; tralt = tbl::trpapr_alt_table_16K; ntr = 144;
    } else {
        cpt = tbl::continual_pilot_table_32K; ncp = 192;
        tr = tbl::trpapr_table_32K; tralt = tbl::trpapr_alt_table_32K; ntr = 288;
    }
    // continual pilots (all symbol kinds)
    for (int i = 0; i < ncp; i++) {
        int v = cpt[i];
        if (v > shift && v - shift < c) L.type[v - shift] = CT_CP;
    }
    const int dx = sp_dx(pat), dy = sp_dy(pat);
    if (kind == SK_FIRST_PREAMBLE || kind == SK_PREAMBLE) {
        for (int i = 0; i < c; i += pdx) L.type[i] = CT_PREAMBLE;
        if (kind == SK_PREAMBLE && papr == 1) {
            const int16_t* t = (pdx == 3 || pdx == 4 || pdx == 8) ? tralt : tr;
            for (int i = 0; i < ntr; i++) {
                int v = t[i] - shift;
                if (v >= 0 && v < c) L.type[v] = CT_TR;
            }
        }
    } else {
        int trshift = 0;
        if (kind == SK_SBS) {
            for (int i = 0; i < c; i += dx) L.type[i] = CT_SP;
        } else {
            int ph = dx * (l % dy);
            for (int i = 0; i < c; i++)
                if (i % (dx * dy) == ph) L.type[i] = CT_SP;
            trshift = dx * (l % dy);
        }
        if (papr == 1) {
            const int16_t* t = (kind == SK_SBS && (dx == 3 || dx == 4 || dx == 8)) ? tralt : tr;
            for (int i = 0; i < ntr; i++) {
                int v = t[i] + trshift - shift;
                if (v >= 0 && v < c) L.type[v] = CT_TR;
            }
        }
        L.type[0] = CT_SP;
        L.type[c - 1] = CT_SP;
        std::vector<int> ex;
        extra_sp(fft_code, pat, cred, ex);
        for (int v : ex)
            if (v < c) L.type[v] = CT_SP;
    }
    // values
    const uint8_t* prbs = pilot_prbs();
    const float ap = (float)std::pow(10.0, tbl::preamble_power_table[pidx] / 20.0);
    const float asp = (float)std::pow(10.0, tbl::scattered_power_table[pat][boost] / 20.0);
    const float acp = (float)std::pow(10.0, 8.52 / 20.0);
    L.pilot.assign(c, 0.f);
    for (int i = 0; i < c; i++) {
        float a = 0;
        switch (L.type[i]) {
            case CT_PREAMBLE: a = ap; break;
            case CT_SP: a = asp; break;
            case CT_CP: a = acp; break;
            default: break;
        }
        if (a != 0) {
            L.pilot[i] = prbs[i] ? -a : a;
            L.pilots.push_back(i);
            if (L.type[i] == CT_CP) L.cps.push_back(i);
        } else if (L.type[i] == CT_DATA) {
            L.data.push_back(i);
        }
    }
    return L;
}

// ===========================================================================
// Frequency interleaver (port of gr-atsc3 freqinterleaver)
// base address sequence (before the symbol offset XOR), cached per (fft, odd)
static const std::vector<int>& fi_base(int fft_code, bool odd) {
    static std::mutex m;
    static std::vector<int> cache[3][2];
    std::lock_guard<std::mutex> lk(m);
    std::vector<int>& out = cache[fft_code][odd ? 1 : 0];
    if (!out.empty()) return out;
    static const int logic8k[4] = {0, 1, 4, 6}, logic16k[6] = {0, 1, 4, 5, 9, 11}, logic32k[4] = {0, 1, 2, 12};
    static const int bp8e[12] = {7, 1, 4, 2, 9, 6, 8, 10, 0, 3, 11, 5};
    static const int bp8o[12] = {11, 4, 9, 3, 1, 2, 5, 0, 6, 7, 10, 8};
    static const int bp16e[13] = {9, 7, 6, 10, 12, 5, 1, 11, 0, 2, 3, 4, 8};
    static const int bp16o[13] = {6, 8, 10, 12, 2, 0, 4, 1, 11, 3, 5, 9, 7};
    static const int bp32[14] = {7, 13, 3, 4, 9, 2, 12, 11, 1, 8, 10, 0, 5, 6};
    int deg, mask, states, xs;
    const int *lg, *bp;
    if (fft_code == 0) {
        deg = 12; mask = 0xfff; states = 8192; lg = logic8k; xs = 4; bp = odd ? bp8o : bp8e;
    } else if (fft_code == 1) {
        deg = 13; mask = 0x1fff; states = 16384; lg = logic16k; xs = 6; bp = odd ? bp16o : bp16e;
    } else {
        deg = 14; mask = 0x3fff; states = 32768; lg = logic32k; xs = 4; bp = bp32;
    }
    out.resize(states);
    int lfsr = 0;
    for (int j = 0; j < states; j++) {
        if (j == 0 || j == 1) lfsr = 0;
        else if (j == 2) lfsr = 1;
        else {
            int r = 0;
            for (int k = 0; k < xs; k++) r ^= (lfsr >> lg[k]) & 1;
            lfsr &= mask;
            lfsr >>= 1;
            lfsr |= r << (deg - 1);
        }
        int v = 0;
        for (int n = 0; n < deg; n++) v |= ((lfsr >> n) & 1) << bp[n];
        out[j] = v + (j % 2) * (states / 2);
    }
    return out;
}

void freq_interleaver(int fft_code, int ncells, int sym, std::vector<int>& H) {
    static const int logic8k2[6] = {0, 1, 4, 5, 9, 11}, logic16k2[4] = {0, 1, 2, 12}, logic32k2[2] = {0, 1};
    int deg, mask, xs2;
    const int* lg2;
    if (fft_code == 0) { deg = 12; mask = 0xfff; lg2 = logic8k2; xs2 = 6; }
    else if (fft_code == 1) { deg = 13; mask = 0x1fff; lg2 = logic16k2; xs2 = 4; }
    else { deg = 14; mask = 0x3fff; lg2 = logic32k2; xs2 = 2; }
    // symbol offset generator: updated on even symbols
    int lfsr2 = (mask << 1) | 1;
    for (int i = 2; i <= sym; i += 2) {
        int r = 0;
        for (int k = 0; k < xs2; k++) r ^= (lfsr2 >> lg2[k]) & 1;
        lfsr2 &= (mask << 1) | 1;
        lfsr2 >>= 1;
        lfsr2 |= r << deg;
    }
    const bool use_odd = (fft_code == 2) ? true : (sym & 1);
    const std::vector<int>& base = fi_base(fft_code, use_odd);
    std::vector<int> h;
    h.reserve(ncells);
    for (int v : base) {
        int a = v ^ lfsr2;
        if (a < ncells) h.push_back(a);
    }
    if (fft_code == 2 && (sym % 2) == 0) {
        H.assign(ncells, 0);
        for (int n = 0; n < (int)h.size(); n++) H[h[n]] = n;
    } else {
        H.swap(h);
    }
}

// ===========================================================================
// Constellations (port of gr-atsc3 modulator)
static void nuc_2d(const float* tab, int quarter, std::vector<cf32>& pts) {
    pts.resize(quarter * 4);
    for (int j = 0; j < quarter; j++) {
        cf32 x(tab[2 * j], tab[2 * j + 1]);
        pts[j] = x;
        pts[quarter + j] = -std::conj(x);
        pts[2 * quarter + j] = std::conj(x);
        pts[3 * quarter + j] = -x;
    }
}

void constellation(int mod, int cod, std::vector<cf32>& pts) {
    const float r2 = 1.0f / std::sqrt(2.0f);
    switch (mod) {
        case QPSK:
            pts = {cf32(r2, r2), cf32(-r2, r2), cf32(r2, -r2), cf32(-r2, -r2)};
            break;
        case QAM16: nuc_2d(&tbl::mod_table_16QAM[cod][0][0], 4, pts); break;
        case QAM64: nuc_2d(&tbl::mod_table_64QAM[cod][0][0], 16, pts); break;
        case QAM256: nuc_2d(&tbl::mod_table_256QAM[cod][0][0], 64, pts); break;
        case QAM1024:
        case QAM4096: {
            int m = mod_bits(mod), h = m / 2;
            const float* lev = mod == QAM1024 ? tbl::mod_table_1024QAM[cod] : tbl::mod_table_4096QAM[cod];
            const int16_t* map = mod == QAM1024 ? tbl::map_table_1024QAM : tbl::map_table_4096QAM;
            pts.resize(1 << m);
            for (int idx = 0; idx < (1 << m); idx++) {
                int odd = 0, even = 0;
                for (int n = 0; n < h; n++) {
                    odd |= ((idx >> (2 * n)) & 1) << n;
                    even |= ((idx >> (2 * n + 1)) & 1) << n;
                }
                float I = lev[map[odd & ((1 << h) - 1)]];
                float Q = lev[map[even & ((1 << h) - 1)]];
                if ((odd >> (h - 1)) & 1) I = -I;
                if ((even >> (h - 1)) & 1) Q = -Q;
                pts[idx] = cf32(I, Q);
            }
            break;
        }
        default: pts.clear();
    }
}

void l1_constellation(int mode, bool l1d, std::vector<cf32>& pts) {
    (void)l1d;
    switch (mode) {
        case 4: constellation(QAM16, 6, pts); break;
        case 5: constellation(QAM64, 7, pts); break;
        case 6: constellation(QAM256, 7, pts); break;
        case 7: constellation(QAM256, 11, pts); break;
        default: constellation(QPSK, 0, pts); break;
    }
}

// ===========================================================================
L1FecParams l1_fec_params(bool l1d, int mode, int ksig) {
    L1FecParams p;
    p.mode = mode;
    p.l1d = l1d;
    static const int bits[7] = {2, 2, 2, 4, 6, 8, 8};
    p.mod_bits = bits[std::max(1, std::min(7, mode)) - 1];
    int Anum = 0, Aden = 1, B = 0;
    if (!l1d) {
        static const int Bt[7] = {9360, 11460, 12360, 12292, 12350, 12432, 12766};
        p.nbch = 3240;
        p.cod = 1;
        p.groups = 36;
        p.table = 0;
        B = Bt[mode - 1];
    } else {
        struct R {
            int nbch, groups, An, Ad, B;
        };
        static const R r[7] = {{3240, 36, 7, 2, 0},    {3240, 36, 2, 1, 6036}, {6480, 27, 11, 16, 4653},
                               {6480, 27, 29, 32, 3200}, {6480, 27, 3, 4, 4284}, {6480, 27, 11, 16, 4900},
                               {6480, 27, 49, 256, 8246}};
        const R& e = r[mode - 1];
        p.nbch = e.nbch;
        p.cod = e.nbch == 3240 ? 1 : 4;
        p.groups = e.groups;
        p.table = mode;
        Anum = e.An;
        Aden = e.Ad;
        B = e.B;
    }
    p.ksig = ksig;
    p.nouter = ksig + 168;
    p.npad = (p.nbch - p.nouter) / 360;
    p.padbits = (p.nbch - p.nouter) - 360 * p.npad;
    if (!l1d) p.nrepeat = (mode == 1) ? 3672 : 0;
    else p.nrepeat = (mode == 1) ? 2 * ((61 * p.nouter) / 16) - 508 : 0;
    int npunctemp = (Anum * (p.nbch - p.nouter)) / Aden + B;
    int nfectemp = p.nouter + (16200 - p.nbch) - npunctemp;
    p.nfec = ((nfectemp + p.mod_bits - 1) / p.mod_bits) * p.mod_bits;
    p.npunc = npunctemp - (p.nfec - nfectemp);
    p.numbits = p.nfec + p.nrepeat;
    p.cells = p.numbits / p.mod_bits;
    return p;
}

// ===========================================================================
const uint8_t* l1_randomizer() {
    static std::vector<uint8_t> v = [] {
        std::vector<uint8_t> r(8192);
        int sr = 0x18f;
        for (auto& x : r) {
            x = (uint8_t)(((sr & 0x4) << 5) | ((sr & 0x8) << 3) | ((sr & 0x10) << 1) | ((sr & 0x20) >> 1) |
                          ((sr & 0x200) >> 6) | ((sr & 0x1000) >> 10) | ((sr & 0x2000) >> 12) |
                          ((sr & 0x8000) >> 15));
            int b = sr & 1;
            sr >>= 1;
            if (b) sr ^= 0xd31c;
        }
        return r;
    }();
    return v.data();
}

const uint8_t* bb_randomizer_bits() {
    static std::vector<uint8_t> v = [] {
        std::vector<uint8_t> r(64800);
        const uint8_t* by = l1_randomizer();
        (void)by;
        int sr = 0x18f;
        for (int i = 0; i < 64800;) {
            int packed = ((sr & 0x4) << 5) | ((sr & 0x8) << 3) | ((sr & 0x10) << 1) | ((sr & 0x20) >> 1) |
                         ((sr & 0x200) >> 6) | ((sr & 0x1000) >> 10) | ((sr & 0x2000) >> 12) |
                         ((sr & 0x8000) >> 15);
            for (int n = 7; n >= 0 && i < 64800; n--) r[i++] = (packed >> n) & 1;
            int b = sr & 1;
            sr >>= 1;
            if (b) sr ^= 0xd31c;
        }
        return r;
    }();
    return v.data();
}

const uint8_t* pilot_prbs() {
    static std::vector<uint8_t> v = [] {
        std::vector<uint8_t> r(kMaxCarriers32K);
        int sr = 0x1b;
        for (auto& x : r) {
            int b = ((sr) ^ (sr >> 1) ^ (sr >> 3) ^ (sr >> 4)) & 1;
            x = sr & 1;
            sr >>= 1;
            if (b) sr |= 0x1000;
        }
        return r;
    }();
    return v.data();
}

uint32_t crc32_a3_bits(const uint8_t* bits, int nbits) {
    uint32_t crc = 0xffffffffu;
    for (int n = 0; n < nbits; n++) {
        uint32_t b = (bits[n] & 1) ^ ((crc >> 31) & 1);
        crc <<= 1;
        if (b) crc ^= 0x00210801u;
    }
    return crc;
}

uint32_t crc32_a3_bytes(const uint8_t* p, size_t n) {
    static uint32_t tab[256];
    static std::once_flag once;
    std::call_once(once, [] {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t k = i << 24;
            for (int j = 0; j < 8; j++) k = (k & 0x80000000u) ? (k << 1) ^ 0x00210801u : (k << 1);
            tab[i] = k;
        }
    });
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < n; i++) crc = (crc << 8) ^ tab[((crc >> 24) ^ p[i]) & 0xff];
    return crc;
}

// ===========================================================================
// BCH
static const int kPolyN[12][17] = {
    {1, 0, 1, 1, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}, {1, 1, 0, 0, 1, 1, 1, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1},
    {1, 0, 1, 1, 1, 1, 0, 1, 1, 1, 1, 1, 0, 0, 0, 0, 1}, {1, 0, 1, 0, 1, 0, 1, 0, 0, 1, 0, 1, 1, 0, 1, 0, 1},
    {1, 1, 1, 1, 0, 1, 0, 0, 1, 1, 1, 1, 1, 0, 0, 0, 1}, {1, 0, 1, 0, 1, 1, 0, 1, 1, 1, 1, 0, 1, 1, 1, 1, 1},
    {1, 0, 1, 0, 0, 1, 1, 0, 1, 1, 1, 1, 0, 1, 0, 1, 1}, {1, 1, 1, 0, 0, 1, 1, 0, 1, 1, 0, 0, 1, 1, 1, 0, 1},
    {1, 0, 0, 0, 0, 1, 0, 1, 0, 1, 1, 1, 0, 0, 0, 0, 1}, {1, 1, 1, 0, 0, 1, 0, 1, 1, 0, 1, 0, 1, 1, 1, 0, 1},
    {1, 0, 1, 1, 0, 1, 0, 0, 0, 1, 0, 1, 1, 1, 0, 0, 1}, {1, 1, 0, 0, 0, 1, 1, 1, 0, 1, 0, 1, 1, 0, 0, 0, 1}};
static const int kPolyS[12][15] = {
    {1, 1, 0, 1, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 1}, {1, 0, 0, 0, 0, 0, 1, 0, 1, 0, 0, 1, 0, 0, 1},
    {1, 1, 1, 0, 0, 0, 1, 0, 0, 1, 1, 0, 0, 0, 1}, {1, 0, 0, 0, 1, 0, 0, 1, 1, 0, 1, 0, 1, 0, 1},
    {1, 0, 1, 0, 1, 0, 1, 0, 1, 1, 0, 1, 0, 1, 1}, {1, 0, 0, 1, 0, 0, 0, 1, 1, 1, 0, 0, 0, 1, 1},
    {1, 0, 1, 0, 0, 1, 1, 1, 0, 0, 1, 1, 0, 1, 1}, {1, 0, 0, 0, 0, 1, 0, 0, 1, 1, 1, 1, 0, 0, 1},
    {1, 1, 1, 1, 0, 0, 0, 0, 0, 1, 1, 0, 0, 0, 1}, {1, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 1, 1, 0, 1},
    {1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 1, 1, 0, 1}, {1, 1, 1, 1, 0, 1, 1, 1, 1, 0, 1, 0, 0, 1, 1}};

Bch::Bch(bool normal) {
    m_ = normal ? 16 : 14;
    const int deg = m_;
    std::vector<uint8_t> g(1, 1);  // lowest degree first
    for (int p = 0; p < 12; p++) {
        std::vector<uint8_t> f(deg + 1);
        for (int i = 0; i <= deg; i++) f[i] = (uint8_t)(normal ? kPolyN[p][i] : kPolyS[p][i]);
        std::vector<uint8_t> r(g.size() + deg, 0);
        for (size_t i = 0; i < g.size(); i++)
            if (g[i])
                for (int j = 0; j <= deg; j++) r[i + j] ^= f[j];
        g.swap(r);
    }
    npar_ = (int)g.size() - 1;  // 192 or 168
    gen_ = g;
    nw_ = (npar_ + 63) / 64;
    // byte-wise remainder tables: register holds npar_ bits, MSB = degree npar_-1
    for (auto& t : table_) t.assign(256 * nw_, 0);
    for (int v = 0; v < 256; v++) {
        std::vector<uint8_t> reg(npar_, 0);  // reg[i] = coefficient of x^i
        for (int b = 7; b >= 0; b--) {
            int fb = ((v >> b) & 1) ^ reg[npar_ - 1];
            for (int i = npar_ - 1; i > 0; i--) reg[i] = reg[i - 1];
            reg[0] = 0;
            if (fb)
                for (int i = 0; i < npar_; i++) reg[i] ^= gen_[i];
        }
        for (int i = 0; i < npar_; i++)
            if (reg[i]) table_[0][v * nw_ + i / 64] |= 1ull << (i % 64);
    }
    // GF tables
    int prim = 0;
    for (int i = 0; i <= m_; i++)
        if (normal ? kPolyN[0][i] : kPolyS[0][i]) prim |= 1 << i;
    int n = (1 << m_) - 1;
    exp_.assign(2 * n + 2, 0);
    log_.assign(n + 1, 0);
    int x = 1;
    for (int i = 0; i < n; i++) {
        exp_[i] = (uint16_t)x;
        log_[x] = (uint16_t)i;
        x <<= 1;
        if (x & (1 << m_)) x ^= prim;
    }
    for (int i = n; i < 2 * n + 2; i++) exp_[i] = exp_[i - n];
}

// remainder of (bits(x) * x^npar) mod g(x); bits[0] is the highest degree
void Bch::remainder(const uint8_t* bits, int nbits, uint64_t* rem) const {
    for (int w = 0; w < nw_; w++) rem[w] = 0;
    int i = 0;
    auto top8 = [&]() -> int {
        // bits npar-1 .. npar-8 of the register
        int v = 0;
        for (int k = 0; k < 8; k++) {
            int b = npar_ - 1 - k;
            v = (v << 1) | (int)((rem[b / 64] >> (b % 64)) & 1);
        }
        return v;
    };
    auto shl8 = [&]() {
        for (int w = nw_ - 1; w > 0; w--) rem[w] = (rem[w] << 8) | (rem[w - 1] >> 56);
        rem[0] <<= 8;
        int extra = nw_ * 64 - npar_;
        if (extra) rem[nw_ - 1] &= (~0ull) >> extra;
    };
    for (; i + 8 <= nbits; i += 8) {
        int byte = 0;
        for (int k = 0; k < 8; k++) byte = (byte << 1) | (bits[i + k] & 1);
        int idx = top8() ^ byte;
        shl8();
        const uint64_t* t = &table_[0][idx * nw_];
        for (int w = 0; w < nw_; w++) rem[w] ^= t[w];
    }
    for (; i < nbits; i++) {
        int fb = (bits[i] & 1) ^ (int)((rem[(npar_ - 1) / 64] >> ((npar_ - 1) % 64)) & 1);
        for (int w = nw_ - 1; w > 0; w--) rem[w] = (rem[w] << 1) | (rem[w - 1] >> 63);
        rem[0] <<= 1;
        int extra = nw_ * 64 - npar_;
        if (extra) rem[nw_ - 1] &= (~0ull) >> extra;
        if (fb)
            for (int k = 0; k < npar_; k++)
                if (gen_[k]) rem[k / 64] ^= 1ull << (k % 64);
    }
}

void Bch::encode(const uint8_t* info, int k, uint8_t* parity) const {
    uint64_t rem[4];
    remainder(info, k, rem);
    for (int i = 0; i < npar_; i++) {
        int b = npar_ - 1 - i;
        parity[i] = (uint8_t)((rem[b / 64] >> (b % 64)) & 1);
    }
}

int Bch::decode(uint8_t* bits, int nbits) const {
    uint64_t rem[4];
    remainder(bits, nbits, rem);
    bool zero = true;
    for (int w = 0; w < nw_; w++)
        if (rem[w]) zero = false;
    if (zero) return 0;
    const int n = (1 << m_) - 1;
    auto mul = [&](int a, int b) -> int { return (a && b) ? exp_[log_[a] + log_[b]] : 0; };
    // S_j = R'(a^j) * a^(-j*npar), R' = r(x) x^npar mod g
    int S[25];
    for (int j = 1; j <= 2 * t_; j++) {
        int acc = 0;
        for (int i = 0; i < npar_; i++)
            if ((rem[i / 64] >> (i % 64)) & 1) acc ^= exp_[(int)(((long long)j * i) % n)];
        if (acc) acc = exp_[(log_[acc] + n - (int)(((long long)j * npar_) % n)) % n];
        S[j] = acc;
    }
    // Berlekamp-Massey
    int C[26] = {1}, Bp[26] = {1}, T[26];
    int L = 0, m = 1, b = 1;
    for (int k = 0; k < 2 * t_; k++) {
        int d = S[k + 1];
        for (int i = 1; i <= L; i++) d ^= mul(C[i], S[k + 1 - i]);
        if (d == 0) {
            m++;
        } else {
            int coef = exp_[(log_[d] + n - log_[b]) % n];
            memcpy(T, C, sizeof T);
            for (int i = 0; i + m < 26; i++) C[i + m] ^= mul(coef, Bp[i]);
            if (2 * L <= k) {
                L = k + 1 - L;
                memcpy(Bp, T, sizeof Bp);
                b = d;
                m = 1;
            } else {
                m++;
            }
        }
    }
    if (L > t_) return -1;
    // Chien search over the shortened positions
    int found = 0;
    for (int pos = 0; pos < nbits && found < L; pos++) {
        int d = nbits - 1 - pos;
        int xinv = (n - (d % n)) % n;
        int v = C[0];
        for (int i = 1; i <= L; i++)
            if (C[i]) v ^= exp_[(log_[C[i]] + (int)(((long long)i * xinv) % n)) % n];
        if (v == 0) {
            bits[pos] ^= 1;
            found++;
        }
    }
    if (found != L) return -1;
    return found;
}

}  // namespace a3
}  // namespace atscrx
