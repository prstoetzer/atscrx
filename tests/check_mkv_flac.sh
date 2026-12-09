#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Checks the Matroska and FLAC writers (used for decoded AC-4 audio) against
# FFmpeg: mkv_flac_test writes a PCM and a FLAC Matroska file plus the samples
# they should contain; FFmpeg must decode both to exactly those samples.
#
#   tests/check_mkv_flac.sh [BUILD_DIR [input.wav]]   (default: build, synthetic audio)
set -eu
B="${1:-build}"
IN="${2:-}"
T="$(mktemp -d)"
trap 'rm -rf "$T"' EXIT
"$B/mkv_flac_test" "$T" ${IN:+"$IN"}
for f in pcm flac; do
  ffmpeg -v error -i "$T/$f.mka" -f s16le -acodec pcm_s16le "$T/$f.s16"
  if cmp -s "$T/$f.s16" "$T/expected.s16"; then
    echo "$f.mka: FFmpeg decodes it bit-exact"
  else
    echo "$f.mka: MISMATCH" >&2
    exit 1
  fi
done
