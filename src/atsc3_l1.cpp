// SPDX-License-Identifier: GPL-3.0-or-later
#include "atsc3_l1.h"

#include "atsc3_fec.h"
#include "atsc3_ldpc.h"
#include "atsc3_tables_gen.h"

namespace atscrx {
namespace a3 {

namespace {
struct BitW {
    static constexpr bool kReading = false;
    std::vector<uint8_t> v;
    void f(int& x, int n) {
        for (int i = n - 1; i >= 0; i--) v.push_back((uint8_t)((x >> i) & 1));
    }
    void u32(uint32_t& x, int n) {
        for (int i = n - 1; i >= 0; i--) v.push_back((uint8_t)((x >> i) & 1));
    }
    void reserved(int n) {
        for (int i = 0; i < n; i++) v.push_back(1);
    }
};
struct BitRd {
    static constexpr bool kReading = true;
    const uint8_t* p;
    int n, pos = 0;
    bool over = false;
    BitRd(const uint8_t* b, int nb) : p(b), n(nb) {}
    void f(int& x, int nb) {
        x = 0;
        for (int i = 0; i < nb; i++) {
            if (pos >= n) { over = true; x <<= 1; continue; }
            x = (x << 1) | (p[pos++] & 1);
        }
    }
    void u32(uint32_t& x, int nb) {
        x = 0;
        for (int i = 0; i < nb; i++) {
            if (pos >= n) { over = true; x <<= 1; continue; }
            x = (x << 1) | (p[pos++] & 1);
        }
    }
    void reserved(int nb) { pos += nb; }
};

template <class IO>
void l1b_fields(IO& io, L1Basic& b) {
    io.f(b.version, 3);
    io.f(b.mimo_sp_enc, 1);
    io.f(b.lls_flag, 1);
    io.f(b.time_info_flag, 2);
    io.f(b.return_channel, 1);
    io.f(b.papr, 2);
    io.f(b.flm, 1);
    if (b.flm == 0) {
        io.f(b.frame_length, 10);
        io.f(b.excess_samples, 13);
    } else {
        io.f(b.time_offset, 16);
        io.f(b.additional_samples, 7);
    }
    io.f(b.num_subframes, 8);
    io.f(b.preamble_num_symbols, 3);
    io.f(b.preamble_cred, 3);
    io.f(b.l1d_content_tag, 2);
    io.f(b.l1d_size_bytes, 13);
    io.f(b.l1d_fec_type, 3);
    io.f(b.l1d_apm, 2);
    io.f(b.l1d_total_cells, 19);
    io.f(b.sf_mimo, 1);
    io.f(b.sf_miso, 2);
    io.f(b.sf_fft, 2);
    io.f(b.sf_cred, 3);
    io.f(b.sf_gi, 4);
    io.f(b.sf_nsyms, 11);
    io.f(b.sf_sp, 5);
    io.f(b.sf_spb, 3);
    io.f(b.sf_sbs_first, 1);
    io.f(b.sf_sbs_last, 1);
    io.reserved(48);
}

template <class IO>
void l1d_fields(IO& io, L1Detail& d, const L1Basic& b) {
    io.f(d.version, 4);
    io.f(d.num_rf, 3);
    if (IO::kReading) d.bonded_bsid.assign(d.num_rf, 0);
    for (int i = 0; i < d.num_rf; i++) {
        io.f(d.bonded_bsid[i], 16);
        io.reserved(3);
    }
    if (b.time_info_flag != 0) {
        io.u32(d.time_sec, 32);
        io.f(d.time_msec, 10);
        if (b.time_info_flag != 1) {
            io.f(d.time_usec, 10);
            if (b.time_info_flag != 2) io.f(d.time_nsec, 10);
        }
    }
    if (IO::kReading) d.subframes.assign(b.num_subframes + 1, SubframeInfo());
    for (int i = 0; i <= b.num_subframes; i++) {
        SubframeInfo& s = d.subframes[i];
        if (i > 0) {
            io.f(s.mimo, 1);
            io.f(s.miso, 2);
            io.f(s.fft, 2);
            io.f(s.cred, 3);
            io.f(s.gi, 4);
            io.f(s.nsyms, 11);
            io.f(s.sp, 5);
            io.f(s.spb, 3);
            io.f(s.sbs_first, 1);
            io.f(s.sbs_last, 1);
        } else if (IO::kReading) {
            s.mimo = b.sf_mimo;
            s.miso = b.sf_miso;
            s.fft = b.sf_fft;
            s.cred = b.sf_cred;
            s.gi = b.sf_gi;
            s.nsyms = b.sf_nsyms;
            s.sp = b.sf_sp;
            s.spb = b.sf_spb;
            s.sbs_first = b.sf_sbs_first;
            s.sbs_last = b.sf_sbs_last;
        }
        if (b.num_subframes > 0) io.f(s.subframe_multiplex, 1);
        io.f(s.freq_interleaver, 1);
        int sbsf = i == 0 ? b.sf_sbs_first : s.sbs_first;
        int sbsl = i == 0 ? b.sf_sbs_last : s.sbs_last;
        if (sbsf || sbsl) io.f(s.sbs_null_cells, 13);
        int nplp = (int)s.plps.size() - 1;
        io.f(nplp, 6);
        if (IO::kReading) s.plps.assign(nplp + 1, PlpInfo());
        int mimo = i == 0 ? b.sf_mimo : s.mimo;
        for (int j = 0; j <= nplp; j++) {
            PlpInfo& p = s.plps[j];
            io.f(p.id, 6);
            io.f(p.lls, 1);
            io.f(p.layer, 2);
            io.f(p.start, 24);
            io.f(p.size, 24);
            io.f(p.scrambler, 2);
            io.f(p.fec_type, 4);
            if (p.fec_type <= 5) {
                io.f(p.mod, 4);
                io.f(p.cod, 4);
            }
            io.f(p.ti_mode, 2);
            if (p.ti_mode == 0) io.f(p.fecframe_start, 15);
            else if (p.ti_mode == 1) io.f(p.cti_fecframe_start, 22);
            if (d.num_rf > 0) {
                io.f(p.num_bonded, 3);
                if (p.num_bonded > 0) {
                    io.reserved(2);
                    io.reserved(3 * p.num_bonded);
                }
            }
            if (mimo) {
                io.f(p.mimo_sc, 1);
                io.f(p.mimo_iq, 1);
                io.f(p.mimo_ph, 1);
            }
            if (p.layer == 0) {
                io.f(p.type, 1);
                if (p.type == 1) {
                    io.f(p.num_subslices, 14);
                    io.f(p.subslice_interval, 24);
                }
                if ((p.ti_mode == 1 || p.ti_mode == 2) && p.mod == 0) io.f(p.ti_ext, 1);
                if (p.ti_mode == 1) {
                    io.f(p.cti_depth, 3);
                    io.f(p.cti_start_row, 11);
                } else if (p.ti_mode == 2) {
                    io.f(p.hti_inter_subframe, 1);
                    io.f(p.hti_num_ti_blocks, 4);
                    io.f(p.hti_num_fec_blocks_max, 12);
                    int n = p.hti_inter_subframe ? p.hti_num_ti_blocks + 1 : 1;
                    if (IO::kReading) p.hti_num_fec_blocks.assign(n, 0);
                    for (int k = 0; k < n; k++) io.f(p.hti_num_fec_blocks[k], 12);
                    io.f(p.hti_cell_interleaver, 1);
                }
            } else {
                io.f(p.ldm_level, 5);
            }
        }
    }
    if (d.version >= 1) io.f(d.bsid, 16);
}

void append_crc(std::vector<uint8_t>& v) {
    uint32_t crc = crc32_a3_bits(v.data(), (int)v.size());
    for (int i = 31; i >= 0; i--) v.push_back((uint8_t)((crc >> i) & 1));
}
bool crc_ok(const uint8_t* bits, int nbits) {
    if (nbits < 32) return false;
    uint32_t crc = crc32_a3_bits(bits, nbits - 32);
    uint32_t rx = 0;
    for (int i = nbits - 32; i < nbits; i++) rx = (rx << 1) | (bits[i] & 1);
    return crc == rx;
}
}  // namespace

std::vector<uint8_t> l1b_build(const L1Basic& b0) {
    L1Basic b = b0;
    BitW w;
    l1b_fields(w, b);
    append_crc(w.v);
    return w.v;
}

bool l1b_parse(const uint8_t* bits, L1Basic& b) {
    if (!crc_ok(bits, 200)) return false;
    BitRd r(bits, 168);
    l1b_fields(r, b);
    return !r.over;
}

int l1d_min_bytes(const L1Detail& d0, const L1Basic& b) {
    L1Detail d = d0;
    BitW w;
    l1d_fields(w, d, b);
    return (int)((w.v.size() + 32 + 7) / 8);
}

std::vector<uint8_t> l1d_build(const L1Detail& d0, const L1Basic& b, int size_bytes) {
    L1Detail d = d0;
    BitW w;
    l1d_fields(w, d, b);
    int need = (int)((w.v.size() + 32 + 7) / 8);
    if (size_bytes < need) size_bytes = need;
    while ((int)w.v.size() < size_bytes * 8 - 32) w.v.push_back(1);  // reserved
    append_crc(w.v);
    return w.v;
}

bool l1d_parse(const uint8_t* bits, int nbits, const L1Basic& b, L1Detail& d) {
    if (!crc_ok(bits, nbits)) return false;
    BitRd r(bits, nbits - 32);
    l1d_fields(r, d, b);
    return !r.over;
}

// ===========================================================================
static void shortening_mask(const L1FecParams& P, std::vector<char>& shortened) {
    shortened.assign(P.nbch, 0);
    const int16_t* st = tbl::l1_shortening_table[P.table];
    for (int i = 0; i < P.npad; i++)
        for (int k = 0; k < 360; k++) shortened[st[i] * 360 + k] = 1;
    for (int k = 0; k < P.padbits; k++) shortened[st[P.npad] * 360 + k] = 1;
}

void l1_encode(const uint8_t* bits, int ksig, bool l1d, int mode, std::vector<cf32>& cells) {
    L1FecParams P = l1_fec_params(l1d, mode, ksig);
    const uint8_t* rnd = l1_randomizer();
    std::vector<uint8_t> outer(P.nouter);
    for (int i = 0; i < ksig; i++) outer[i] = (uint8_t)(bits[i] ^ ((rnd[i / 8] >> (7 - i % 8)) & 1));
    Bch bch(false);
    bch.encode(outer.data(), ksig, outer.data() + ksig);
    std::vector<char> sh;
    shortening_mask(P, sh);
    std::vector<uint8_t> info(P.nbch, 0);
    for (int i = 0, k = 0; i < P.nbch; i++)
        if (!sh[i]) info[i] = outer[k++];
    const LdpcCode& code = ldpc_code(false, P.cod);
    std::vector<uint8_t> cw(16200);
    ldpc_encode(code, info.data(), cw.data());
    const int np = 16200 - P.nbch;
    std::vector<uint8_t> pp(np);
    const int16_t* gt = tbl::l1_group_table[P.table];
    for (int j = 0; j < P.groups; j++)
        for (int k = 0; k < 360; k++) pp[j * 360 + k] = cw[gt[j] * 360 + k];
    const int kept = np - P.npunc;
    std::vector<uint8_t> seq(outer);
    seq.insert(seq.end(), pp.begin(), pp.begin() + P.nrepeat);
    seq.insert(seq.end(), pp.begin(), pp.begin() + kept);
    const int m = P.mod_bits, rows = P.numbits / m;
    std::vector<cf32> pts;
    l1_constellation(mode, l1d, pts);
    cells.resize(rows);
    const int mask = (1 << m) - 1;
    for (int j = 0; j < rows; j++) {
        int pack = 0;
        for (int k = 0; k < m; k++) pack = (pack << 1) | seq[k * rows + j];
        if (m > 2) {
            int c = j % m;
            int cell = pack << c;
            pack = (cell & mask) | (cell >> m);
        }
        cells[j] = pts[pack];
    }
}

bool l1_decode(const cf32* cells, const float* csi, int ncells, int ksig, bool l1d, int mode,
               std::vector<uint8_t>& bits) {
    L1FecParams P = l1_fec_params(l1d, mode, ksig);
    if (ncells < P.cells || P.cells <= 0 || P.npad < 0) return false;
    const int m = P.mod_bits, rows = P.numbits / m;
    std::vector<cf32> pts;
    l1_constellation(mode, l1d, pts);
    Demapper dm;
    dm.init_points(pts, m);
    std::vector<float> lc((size_t)rows * m);
    dm.demap(cells, csi, rows, lc.data());
    std::vector<float> seq(P.numbits);
    for (int j = 0; j < rows; j++) {
        const float* lr = &lc[(size_t)j * m];
        int c = (m > 2) ? j % m : 0;
        for (int i = 0; i < m; i++) seq[i * rows + j] = lr[(i - c + m) % m];
    }
    const int np = 16200 - P.nbch, kept = np - P.npunc;
    std::vector<float> pp(np, 0.f);
    for (int i = 0; i < kept; i++) pp[i] = seq[P.nouter + P.nrepeat + i];
    for (int i = 0; i < P.nrepeat && i < np; i++) pp[i] += seq[P.nouter + i];
    std::vector<char> sh;
    shortening_mask(P, sh);
    std::vector<float> cw(16200, 0.f);
    for (int i = 0, k = 0; i < P.nbch; i++) cw[i] = sh[i] ? 1000.f : seq[k++];
    const int16_t* gt = tbl::l1_group_table[P.table];
    for (int j = 0; j < P.groups; j++)
        for (int k = 0; k < 360; k++) cw[gt[j] * 360 + k] = pp[j * 360 + k];
    const LdpcCode& code = ldpc_code(false, P.cod);
    std::vector<float> nat(16200);
    for (int i = 0; i < 16200; i++) nat[code.qc_to_nat[i]] = cw[i];
    LdpcDecoder dec(code);
    std::vector<uint8_t> hard(16200);
    const float* lp[1] = {nat.data()};
    uint8_t* hp[1] = {hard.data()};
    bool ok[1];
    dec.decode(lp, 1, 50, hp, ok);
    std::vector<uint8_t> outer(P.nouter);
    for (int i = 0, k = 0; i < P.nbch && k < P.nouter; i++)
        if (!sh[i]) outer[k++] = hard[i];
    Bch bch(false);
    int r = bch.decode(outer.data(), P.nouter);
    const uint8_t* rnd = l1_randomizer();
    bits.resize(ksig);
    for (int i = 0; i < ksig; i++) bits[i] = (uint8_t)(outer[i] ^ ((rnd[i / 8] >> (7 - i % 8)) & 1));
    return ok[0] || r >= 0;
}

// ===========================================================================
std::string l1_describe(const L1Basic& b, const L1Detail* d) {
    static const char* fftn[] = {"8K", "16K", "32K", "?"};
    static const char* fect[] = {"BCH+16K", "BCH+64K", "CRC+16K", "CRC+64K", "16K", "64K"};
    static const char* tim[] = {"no TI", "CTI", "HTI", "?"};
    char buf[512];
    snprintf(buf, sizeof buf,
             "L1B v%d: %d subframe(s), %d preamble sym (cred %d), L1D %d bytes mode %d, papr %d, %s",
             b.version, b.num_subframes + 1, b.preamble_num_symbols + 1, b.preamble_cred, b.l1d_size_bytes,
             b.l1d_fec_type + 1, b.papr, b.flm ? "symbol-aligned" : "time-aligned");
    std::string s = buf;
    if (!d) return s;
    for (size_t i = 0; i < d->subframes.size(); i++) {
        const SubframeInfo& f = d->subframes[i];
        snprintf(buf, sizeof buf, "\n  subframe %zu: %s GI%d (%d) SP%d_%d boost %d, %d symbols, cred %d, FI %s, SBS %d/%d",
                 i, fftn[f.fft & 3], f.gi, gi_samples(f.gi), sp_dx(f.sp), sp_dy(f.sp), f.spb, f.nsyms + 1,
                 f.cred, f.freq_interleaver ? "on" : "off", f.sbs_first, f.sbs_last);
        s += buf;
        for (const PlpInfo& p : f.plps) {
            snprintf(buf, sizeof buf, "\n    PLP %d%s: %s %s %s, %s, cells %d+%d%s", p.id, p.lls ? " (LLS)" : "",
                     p.fec_type <= 5 ? fect[p.fec_type] : "?", mod_name(p.mod), rate_name(p.cod), tim[p.ti_mode & 3],
                     p.start, p.size, p.layer ? " (LDM enhanced layer)" : "");
            s += buf;
        }
    }
    return s;
}

}  // namespace a3
}  // namespace atscrx
