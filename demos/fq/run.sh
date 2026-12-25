#!/bin/bash
# Build fq and run it with the arguments given. The build goes to the system's
# temporary directory.
set -e
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
make -s -C "$ROOT"
FCC="$ROOT/$(make -s -C "$ROOT" print-bin)"
OUT="${TMPDIR:-${TEMP:-/tmp}}"

# The source list lives in lsp.rsp, so this script and `fcc --lsp` compile
# exactly the same unit.
"$FCC" "@$ROOT/demos/fq/lsp.rsp" -o "$OUT/fq.c"
cc -std=c11 -O2 -Wall -Werror -o "$OUT/fq-bin" "$OUT/fq.c" -lm

# Paths among the arguments are relative to where you are.
exec "$OUT/fq-bin" "$@"
