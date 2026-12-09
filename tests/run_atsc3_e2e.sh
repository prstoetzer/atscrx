#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# End-to-end ATSC 3.0 tests: atsc3gen -> channel simulator -> atscrx -> compare.
# Needs python3 with numpy. Run from the build directory:  ../tests/run_atsc3_e2e.sh
set -u
B=${B:-.}
T=$(cd "$(dirname "$0")/../tools" && pwd)
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
python3 "$T/make_random_ts.py" "$W/in.ts" 30000
fail=0
run() {  # name snr generator-args...
  local name=$1 snr=$2; shift 2
  "$B/atsc3gen" --ts "$W/in.ts" --out "$W/tx.cf32" "$@" 2> /dev/null || { echo "$name: atsc3gen failed"; fail=1; return; }
  python3 "$T/chansim.py" "$W/tx.cf32" "$W/rx.cs16" --in-rate 6912000 --out-rate 10e6 --snr "$snr" \
      --occupied 5.83e6 --cfo -2210 --ppm 1.5 --echo=1.8:-9:70 > /dev/null
  "$B/atscrx" -i "$W/rx.cs16" --rate 10e6 -s atsc3 -o "$W/rx.ts" --status 0 -q 2> /dev/null
  printf "%-22s %4s dB: " "$name" "$snr"
  python3 "$T/tscompare.py" "$W/in.ts" "$W/rx.ts" || fail=1
}
run 16K-256QAM-9/15       24 --fft 1 --gi 5 --sp 6 --mod 3 --cod 7 --fec 1 --nsyms 40 --frames 6
run 8K-16QAM-7/15         12 --fft 0 --gi 3 --sp 5 --mod 1 --cod 5 --fec 1 --nsyms 60 --frames 8
run 32K-1024QAM-11/15     30 --fft 2 --gi 5 --sp 12 --mod 4 --cod 9 --fec 1 --nsyms 16 --l1b 2 --l1d 3 --frames 5
run 16K-QPSK-4/15-SBS      6 --fft 1 --gi 1 --sp 15 --mod 0 --cod 2 --fec 0 --nsyms 30 --sbs-first 1 --frames 6
run CTI-64QAM-8/15        18 --fft 1 --gi 4 --sp 6 --mod 2 --cod 6 --fec 2 --nsyms 30 --ti 1 --cti-depth 0 --frames 8
run HTI-256QAM-10/15      26 --fft 1 --gi 5 --sp 4 --mod 3 --cod 8 --fec 1 --nsyms 40 --ti 2 --hti-blocks 2 --frames 5
run PAPR-4096QAM-13/15    40 --fft 1 --gi 5 --sp 6 --mod 5 --cod 11 --fec 1 --nsyms 30 --papr 1 --npre 2 --l1d 5 --frames 5
run 2PLP-TS+IP            25 --fft 1 --gi 5 --sp 6 --mod 3 --cod 8 --fec 1 --nsyms 40 --plp1 1,4,0,60000 --frames 5
# Two PLPs checked at once: PLP 0 carries the TS, the other one LLS + ROUTE.
# LDM (like WIAV-CD): core PLP 0 QPSK 6/15, enhanced PLP 1 64QAM 6/15 4 dB below
tsip() {  # name snr generator-args...
  local name=$1 snr=$2; shift 2
  rm -rf "$W/route"
  "$B/atsc3gen" --ts "$W/in.ts" --out "$W/tx.cf32" "$@" 2> /dev/null || { echo "$name: atsc3gen failed"; fail=1; return; }
  python3 "$T/chansim.py" "$W/tx.cf32" "$W/rx.cs16" --in-rate 6912000 --out-rate 10e6 --snr "$snr" \
      --occupied 5.83e6 --cfo 1300 --ppm -2 --echo=2.5:-10:40 > /dev/null
  "$B/atscrx" -i "$W/rx.cs16" --rate 10e6 -s atsc3 -o "$W/rx.ts" --route-dir "$W/route" --status 0 -q 2> /dev/null
  printf "%-22s %4s dB: " "$name" "$snr"
  python3 "$T/tscompare.py" "$W/in.ts" "$W/rx.ts" || fail=1
  printf "%-22s %4s dB: " "  IP PLP" "$snr"
  python3 "$T/check_route.py" "$W/route" || fail=1
}
tsip LDM-CTI-4dB           22 --fft 0 --gi 6 --sp 2 --boost 1 --mod 0 --cod 4 --fec 1 --nsyms 60 --npre 2 \
    --ti 1 --cti-depth 0 --ldm 8,2,4,1 --frames 14
tsip LDM-noTI-5dB          24 --fft 1 --gi 5 --sp 6 --mod 0 --cod 5 --fec 1 --nsyms 40 --ldm 10,3,6,1 --frames 8
# as US stations send it: SLT only inside a SignedMultiTable, concatenated ALP
# packets, IP fragments, padded baseband packets, signed SLS, afdt:fileTemplate
tsip LDM-signed-ALP        22 --fft 0 --gi 6 --sp 2 --boost 1 --mod 0 --cod 4 --fec 1 --nsyms 60 --npre 2 \
    --ti 1 --cti-depth 0 --ldm 8,2,4,1 --lls 1 --alp-concat --sls-signed --ip-frag 600 --bbp-pad --frames 14
# like the Washington lighthouse (BSID 540): an 8K subframe (HTI, 2 TI blocks)
# and a 16K subframe, frequency interleaving and SBS in both
tsip 2SF-8K-HTI+16K       30 --fft 0 --gi 6 --sp 2 --boost 1 --nsyms 35 --mod 2 --cod 10 --fec 0 --ti 2 \
    --hti-blocks 2 --sbs-first 1 --sbs-nulls 127 --sf1 1,6,3,75,3,10,1 --frames 10
# IP mode: LLS/SLT, UDP and a ROUTE session
rm -rf "$W/route"
"$B/atsc3gen" --ip --out "$W/tx.cf32" --fft 1 --gi 5 --sp 6 --mod 3 --cod 7 --fec 1 --nsyms 30 --frames 8 2> /dev/null
python3 "$T/chansim.py" "$W/tx.cf32" "$W/rx.cs16" --in-rate 6912000 --out-rate 10e6 --snr 25 --occupied 5.83e6 \
    --cfo 500 > /dev/null
"$B/atscrx" -i "$W/rx.cs16" --rate 10e6 -s atsc3 --route-dir "$W/route" --status 0 -q 2> /dev/null
printf "%-22s %4s dB: " "ROUTE" 25
python3 "$T/check_route.py" "$W/route" || fail=1
for sig in "--lls 2 --alp-concat" "--lls 1 --sls-signed --ip-frag 600 --bbp-pad"; do
  rm -rf "$W/route"
  "$B/atsc3gen" --ip --out "$W/tx.cf32" --fft 1 --gi 5 --sp 6 --mod 3 --cod 7 --fec 1 --nsyms 30 --frames 8 $sig 2> /dev/null
  python3 "$T/chansim.py" "$W/tx.cf32" "$W/rx.cs16" --in-rate 6912000 --out-rate 10e6 --snr 25 --occupied 5.83e6 \
      --cfo 500 > /dev/null
  "$B/atscrx" -i "$W/rx.cs16" --rate 10e6 -s atsc3 --route-dir "$W/route" --status 0 -q 2> /dev/null
  printf "%-22s %4s dB: " "ROUTE ${sig:2:9}" 25
  python3 "$T/check_route.py" "$W/route" || fail=1
done
# like WDCN-LD: 8K, reduced carriers 4 (preamble and data), no time interleaving
# with FEC blocks running across frames, wide SBS null band
rm -rf "$W/route"
"$B/atsc3gen" --ip --out "$W/tx.cf32" --fft 0 --gi 5 --sp 5 --boost 1 --cred 4 --npre 2 --nsyms 35 --sbs-first 1 \
    --sbs-nulls 809 --fi 0 --mod 2 --cod 5 --fec 1 --frames 40 --alp-concat --bbp-pad 2> /dev/null
python3 "$T/chansim.py" "$W/tx.cf32" "$W/rx.cs16" --in-rate 6912000 --out-rate 10e6 --snr 18 --occupied 5.83e6 \
    --cfo -300 --ppm 2 --echo=1.8:-12:70 > /dev/null
"$B/atscrx" -i "$W/rx.cs16" --rate 10e6 -s atsc3 --route-dir "$W/route" --status 0 -q 2> /dev/null
printf "%-22s %4s dB: " "8K-cred4-noTI" 18
python3 "$T/check_route.py" "$W/route" || fail=1
[ $fail = 0 ] && echo "all end-to-end tests passed" || echo "SOME TESTS FAILED"
exit $fail
