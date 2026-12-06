#!/bin/bash
# Build and run flasma in DOSBox. Esc quits; S or F12 saves SHOT.BMP into
# demos/flasma/out/.
#
# Needs DJGPP (see build.sh), dosbox, and CWSDPMI.EXE, the DPMI host a DJGPP
# program runs under: set CWSDPMI=/path/to/CWSDPMI.EXE, or put it in
# demos/flasma/out/. It is free to redistribute and ships with DJGPP's
# distribution archives as csdpmi7b.zip (bin/CWSDPMI.EXE).
set -e
cd "$(dirname "$0")"
./build.sh
if [ -n "$CWSDPMI" ]; then cp "$CWSDPMI" out/CWSDPMI.EXE; fi
[ -f out/CWSDPMI.EXE ] || { echo "CWSDPMI.EXE not found: set CWSDPMI=... (see run.sh)"; exit 1; }
cd out
dosbox -c 'mount c .' -c c: -c flasma -c exit
