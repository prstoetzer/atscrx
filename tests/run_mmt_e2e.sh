#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# MMT end to end: make_atsc3_pcap.py --mmt (the same DASH segments sent once over
# ROUTE and again, repackaged as MPUs, over MMT) -> atscrx --ip-input -> every
# rebuilt MMT sample compared with the DASH original, timestamps up to a
# constant; then the same with 0.5 % of the MMT packets dropped.
# Needs python3 and ffmpeg/ffprobe (with libx265). Run from the build directory:
#   ../tests/run_mmt_e2e.sh
set -u
B=${B:-.}
T=$(cd "$(dirname "$0")/../tools" && pwd)
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
fail=0
command -v ffprobe > /dev/null || { echo "needs ffprobe"; exit 1; }

python3 -I "$T/make_atsc3_pcap.py" "$W/rf.pcap" --major 36 --seconds 12 --mmt > /dev/null || { echo "make_atsc3_pcap.py failed"; exit 1; }
"$B/atscrx" --ip-input "$W/rf.pcap" --route-dir "$W/out" -q 2> /dev/null
R="$W/out/36.1-N8HM-1"
n=$(ls "$R"/v-*.m4s 2> /dev/null | wc -l)
cat "$R/v-init.mp4" $(for i in $(seq 1 "$n"); do echo "$R/v-$i.m4s"; done) > "$W/route_v.mp4"
cat "$R/a-eng-init.mp4" $(for i in $(seq 1 "$n"); do echo "$R/a-eng-$i.m4s"; done) > "$W/route_a.mp4"
cat "$R/a-spa-init.mp4" $(for i in $(seq 1 "$n"); do echo "$R/a-spa-$i.m4s"; done) > "$W/route_s.mp4"

hashes() { ffprobe -v error -show_data_hash MD5 -show_entries packet=data_hash -of csv=p=0 "$1" | grep -o 'MD5:[0-9a-f]*'; }
times() { ffprobe -v error -show_entries packet=pts,dts -of csv=p=0 "$1" | tr ',' ' '; }

# same samples, same timing up to one offset
same() {  # name reference rebuilt
  local c
  printf "%-34s " "$1"
  if [ ! -s "$3" ]; then echo "FAIL (no output)"; fail=1; return; fi
  c=$(hashes "$3" | wc -l | tr -d ' ')
  if ! cmp -s <(hashes "$2") <(hashes "$3"); then echo "FAIL (samples differ)"; fail=1; return; fi
  if ! paste -d' ' <(times "$2") <(times "$3") |
      awk 'NR==1 {op=$3-$1; od=$4-$2} $3-$1!=op || $4-$2!=od {bad++} END {exit bad>0}'; then
    echo "FAIL (timestamps differ)"; fail=1; return
  fi
  echo "ok ($c samples)"
}
M4="$W/out/36.4-N8HM-MMT/mmt"
M5="$W/out/36.5-N8HM-MMT2/mmt"
same "36.4 video (hint track)" "$W/route_v.mp4" "$M4/256-video.mp4"
same "36.4 English audio" "$W/route_a.mp4" "$M4/257-audio.mp4"
same "36.4 Spanish audio" "$W/route_s.mp4" "$M4/258-audio.mp4"
same "36.5 video (late moof)" "$W/route_v.mp4" "$M5/512-video.mp4"
same "36.5 audio (second session)" "$W/route_a.mp4" "$M5/513-audio.mp4"

# A/V: the offset between video and audio is the DASH one
off() { ffprobe -v error -show_entries packet=pts_time -of csv=p=0 "$1" | head -1 | tr -d ,; }
printf "%-34s " "A/V offset kept"
d1=$(echo "$(off "$W/route_a.mp4") - $(off "$W/route_v.mp4")" | bc -l)
d2=$(echo "$(off "$M4/257-audio.mp4") - $(off "$M4/256-video.mp4")" | bc -l)
if [ "$(echo "($d1 - $d2) < 0.0005 && ($d2 - $d1) < 0.0005" | bc -l)" = 1 ]; then echo "ok ($d2 s)"; else echo "FAIL ($d1 vs $d2)"; fail=1; fi

# losses: decodable, decode times keep going up
python3 -I - "$W/rf.pcap" "$W/lossy.pcap" << 'EOF'
import random, struct, sys
d = open(sys.argv[1], 'rb').read()
out, i, rng = bytearray(d[:24]), 24, random.Random(7)
while i + 16 <= len(d):
    n = struct.unpack('<I', d[i + 8:i + 12])[0]
    rec = d[i:i + 16 + n]
    i += 16 + n
    dst = rec[16 + 16:16 + 20]
    if dst[:2] == bytes([239, 255]) and dst[3] in (4, 5, 6) and rng.random() < 0.005:
        continue
    out += rec
open(sys.argv[2], 'wb').write(out)
EOF
"$B/atscrx" --ip-input "$W/lossy.pcap" --route-dir "$W/lossy" -q 2> /dev/null
for f in "$W"/lossy/36.4-N8HM-MMT/mmt/256-video.mp4 "$W"/lossy/36.5-N8HM-MMT2/mmt/513-audio.mp4; do
  printf "%-34s " "lossy $(basename "$f")"
  frames=$(ffprobe -v error -count_frames -show_entries stream=nb_read_frames -of csv=p=0 "$f" 2> /dev/null)
  if [ -z "$frames" ] || [ "$frames" -lt 100 ]; then echo "FAIL ($frames frames)"; fail=1; continue; fi
  if ! times "$f" | awk 'NR>1 && $2<=p {bad++} {p=$2} END {exit bad>0}'; then echo "FAIL (decode times go back)"; fail=1; continue; fi
  echo "ok ($frames frames)"
done

[ $fail = 0 ] && echo "all MMT end-to-end tests passed" || echo "SOME TESTS FAILED"
exit $fail
