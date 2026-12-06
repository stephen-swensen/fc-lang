#!/bin/bash
# Build FLASMA.EXE: fcc emits C with 32-bit slice lengths (DJGPP's native
# width), and the DJGPP cross compiler builds it for 32-bit protected-mode
# DOS.
#
# Needs: a DJGPP cross toolchain (https://github.com/andrewwutw/build-djgpp),
# at DJGPP=~/djgpp by default. The output goes to demos/flasma/out/.
set -e
cd "$(dirname "$0")/../.."
DJGPP="${DJGPP:-$HOME/djgpp}"
GCC="$DJGPP/bin/i586-pc-msdosdjgpp-gcc"
[ -x "$GCC" ] || { echo "DJGPP gcc not found at $GCC (set DJGPP=...)"; exit 1; }
make -s
FCC="$(make -s print-bin)"
OUT=demos/flasma/out
mkdir -p "$OUT"
"$FCC" --len-repr 32 demos/flasma/flasma.fc -o "$OUT/flasma.c"
"$GCC" -std=gnu11 -O2 -Wall -Werror "$OUT/flasma.c" -o "$OUT/FLASMA.EXE" -lm
echo "built $OUT/FLASMA.EXE"
