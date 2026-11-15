#!/bin/sh
# Host tests of main/cyd/rdr_dsp.c with simulated radars. Run in WSL:
#   sh lab/run_rdr_tests.sh /mnt/c/esp/esp-sdr-c5/main/cyd [outdir]
set -e
SRC=${1:-../src/main/cyd}
OUT=${2:-/tmp/rdr}
HERE=$(dirname "$0")
mkdir -p "$OUT"
gcc -O2 -Wall -Wextra -I"$SRC" -o "$OUT/rdr_host" "$HERE/rdr_host.c" "$SRC/rdr_dsp.c" "$SRC/fpv_dsp.c" -lm
for args in "0 6 0" "8 6 1" "20 6 1" "50 6 1" "8 12 1" "8 6 2"; do
    echo "== jitter_us noise_sd wifi: $args"
    "$OUT/rdr_host" $args
done
