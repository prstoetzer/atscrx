#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Generate an ATSC 1.0 (8-VSB) complex-baseband test signal with GNU Radio's
gr-dtv transmitter (an implementation independent of atscrx).

Output: complex64 samples at the symbol rate (10.762237762 MS/s), centered on
the 6 MHz channel (pilot at -2.690559 MHz).

Usage: gen_atsc1_gr.py input.ts output.cf32
"""
import math
import sys

from gnuradio import blocks, dtv, filter, gr
from gnuradio.filter import firdes


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        sys.exit(1)
    ts, out = sys.argv[1], sys.argv[2]
    symbol_rate = 4.5e6 / 286 * 684
    pilot_freq = (6e6 - symbol_rate / 2) / 2

    tb = gr.top_block()
    src = blocks.file_source(gr.sizeof_char, ts, False)
    pad = dtv.atsc_pad()
    rnd = dtv.atsc_randomizer()
    rse = dtv.atsc_rs_encoder()
    itl = dtv.atsc_interleaver()
    tre = dtv.atsc_trellis_encoder()
    fsm = dtv.atsc_field_sync_mux()
    v2s = blocks.vector_to_stream(gr.sizeof_char, 1024)
    keep = blocks.keep_m_in_n(gr.sizeof_char, 832, 1024, 4)
    mod = dtv.dvbs2_modulator_bc(dtv.FECFRAME_NORMAL, dtv.C1_4, dtv.MOD_8VSB,
                                 dtv.INTERPOLATION_OFF)
    rot = blocks.rotator_cc(((-3000000.0 + pilot_freq) / symbol_rate) * (math.pi * 2))
    rrc = filter.fft_filter_ccc(1, firdes.root_raised_cosine(0.11, symbol_rate,
                                                              symbol_rate / 2, 0.1152, 200))
    snk = blocks.file_sink(gr.sizeof_gr_complex, out, False)
    snk.set_unbuffered(False)
    tb.connect(src, pad, rnd, rse, itl, tre, fsm, v2s, keep, mod, rot, rrc, snk)
    tb.run()


if __name__ == "__main__":
    main()
