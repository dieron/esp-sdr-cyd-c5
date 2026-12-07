#!/bin/sh
# Host tests of main/cyd/fpv_dsp.c with the C simulator. Run in WSL:
#   sh lab/run_fpv_tests.sh /mnt/c/esp/esp-sdr-c5/main/cyd [outdir]
set -e
SRC=${1:-../src/main/cyd}
OUT=${2:-/tmp/fpv}
HERE=$(dirname "$0")
mkdir -p "$OUT"
gcc -O2 -Wall -Wextra -I"$SRC" -o "$OUT/fpv_host" "$HERE/fpv_host.c" "$SRC/fpv_dsp.c" -lm
run() { echo "== $*"; "$OUT/fpv_host" sim "$@" | grep -v '^snap '; }
#    std  snr pol ppm jitter snaps out
run pal  99   1   0    0  300 "$OUT/pal_clean.pgm"
run ntsc 99   1   0    0  300 "$OUT/ntsc_clean.pgm"
run pal  15   1  40    8  300 "$OUT/pal_15db.pgm"
run ntsc 15  -1 -40    8  300 "$OUT/ntsc_15db_inv.pgm"
run pal   8   1  30   20  300 "$OUT/pal_8db.pgm"
run pal   3   1  30   20  300 "$OUT/pal_3db.pgm"
run pal  -99  1   0    0  300 "$OUT/noise.pgm"
