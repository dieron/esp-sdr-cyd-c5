#!/bin/sh
# SURVEY tool: sv_core.c under the sanitizers; with a directory, also writes a
# session there for sv_ingest_check.py. From WSL: sh run_sv_tests.sh [dir]
cd "$(dirname "$0")" || exit 1
SRC=${SV_SRC:-../src/main/cyd}
O=$(mktemp -d)
gcc -std=gnu2x -g -O1 -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=all \
    -I"$SRC" sv_host.c "$SRC/sv_core.c" -o "$O/sv_host" && "$O/sv_host" "$@"
