#!/bin/bash
# Build flasma, run `flasma /shot` headless in DOSBox, and compare the
# SHOT.BMP it saves, read back from VRAM and the VGA DAC, with the reference
# hash in shot.sha256. Prints the frame timings flasma measured with the PIT.
#
# Needs what run.sh needs. The rendering uses floating point only to build
# its tables, so the image is the same on every x87, DOSBox's included.
set -e
cd "$(dirname "$0")"
./build.sh
if [ -n "$CWSDPMI" ]; then cp "$CWSDPMI" out/CWSDPMI.EXE; fi
[ -f out/CWSDPMI.EXE ] || { echo "CWSDPMI.EXE not found: set CWSDPMI=... (see run.sh)"; exit 1; }
cd out
rm -f SHOT.BMP OUT.TXT
SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy timeout 120 \
    dosbox -c 'mount c .' -c c: -c 'flasma /shot > OUT.TXT' -c exit > dosbox.log 2>&1
cat OUT.TXT
[ -f SHOT.BMP ] || { echo "FAIL: no SHOT.BMP"; exit 1; }
want=$(cut -d' ' -f1 ../shot.sha256)
got=$(sha256sum SHOT.BMP | cut -d' ' -f1)
if [ "$got" = "$want" ]; then
    echo "PASS: SHOT.BMP matches the reference"
else
    echo "FAIL: SHOT.BMP is $got, the reference is $want"
    exit 1
fi
