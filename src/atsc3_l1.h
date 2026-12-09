// SPDX-License-Identifier: GPL-3.0-or-later
// ATSC 3.0 L1 signalling (A/322 section 9): L1-Basic and L1-Detail fields,
// and the L1 FEC chain (scrambling, BCH, shortened/punctured 16K LDPC, bit
// interleaving, mapping) in both directions.
#pragma once

#include "atsc3_phy.h"

#include <string>

namespace atscrx {
namespace a3 {

struct L1Basic {
    int version = 0, mimo_sp_enc = 0, lls_flag = 0, time_info_flag = 0, return_channel = 0, papr = 0;
    int flm = 1;  // frame length mode: 0 time aligned, 1 symbol aligned
    int frame_length = 0, excess_samples = 0, time_offset = 0, additional_samples = 0;
    int num_subframes = 0;          // minus one
    int preamble_num_symbols = 0;   // minus one
    int preamble_cred = 0;
    int l1d_content_tag = 0, l1d_size_bytes = 0, l1d_fec_type = 0, l1d_apm = 0, l1d_total_cells = 0;
    int sf_mimo = 0, sf_miso = 0, sf_fft = 0, sf_cred = 0, sf_gi = 1, sf_nsyms = 0, sf_sp = 0, sf_spb = 0;
    int sf_sbs_first = 0, sf_sbs_last = 0;
};

struct PlpInfo {
    int id = 0, lls = 0, layer = 0, start = 0, size = 0, scrambler = 0, fec_type = 0, mod = 0, cod = 0;
    int ti_mode = 0, fecframe_start = 0, cti_fecframe_start = 0;
    int num_bonded = 0;
    int mimo_sc = 0, mimo_iq = 0, mimo_ph = 0;
    int type = 0, num_subslices = 0, subslice_interval = 0;
    int ti_ext = 0, cti_depth = 0, cti_start_row = 0;
    int hti_inter_subframe = 0, hti_num_ti_blocks = 0, hti_num_fec_blocks_max = 0;
    std::vector<int> hti_num_fec_blocks;
    int hti_cell_interleaver = 0;
    int ldm_level = 0;
};

struct SubframeInfo {
    int mimo = 0, miso = 0, fft = 0, cred = 0, gi = 1, nsyms = 0, sp = 0, spb = 0, sbs_first = 0, sbs_last = 0;
    int subframe_multiplex = 0, freq_interleaver = 1, sbs_null_cells = 0;
    std::vector<PlpInfo> plps;
};

struct L1Detail {
    int version = 1, num_rf = 0;
    std::vector<int> bonded_bsid;
    uint32_t time_sec = 0;
    int time_msec = 0, time_usec = 0, time_nsec = 0;
    std::vector<SubframeInfo> subframes;
    int bsid = 0;
};

// Serialize (TX) / parse (RX). Bits are 0/1 bytes; the 32-bit CRC is included.
std::vector<uint8_t> l1b_build(const L1Basic& b);
bool l1b_parse(const uint8_t* bits, L1Basic& b);  // 200 bits, checks CRC
// size_bytes: total L1-Detail size including CRC (0 = minimal)
std::vector<uint8_t> l1d_build(const L1Detail& d, const L1Basic& b, int size_bytes = 0);
int l1d_min_bytes(const L1Detail& d, const L1Basic& b);
bool l1d_parse(const uint8_t* bits, int nbits, const L1Basic& b, L1Detail& d);

// L1 FEC. l1d selects the L1-Detail tables. mode is 1-based.
void l1_encode(const uint8_t* bits, int ksig, bool l1d, int mode, std::vector<cf32>& cells);
// Returns true if the LDPC/BCH decoding succeeded; bits receives ksig bits
// (descrambled, CRC not yet checked).
bool l1_decode(const cf32* cells, const float* csi, int ncells, int ksig, bool l1d, int mode,
               std::vector<uint8_t>& bits);

std::string l1_describe(const L1Basic& b, const L1Detail* d);

}  // namespace a3
}  // namespace atscrx
