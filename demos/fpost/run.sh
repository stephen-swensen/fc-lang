#!/bin/bash
# Build and run fpost. Auto-detects host OS.
set -e
cd "$(dirname "$0")/../.."
make -s
FCC="$(make -s print-bin)"

# The source list lives in lsp.rsp, so this script and `fcc --lsp` compile
# exactly the same unit.
RSP="@demos/fpost/lsp.rsp"

case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*)
        OUTDIR="${TEMP:-/tmp}"
        "$FCC" "$RSP" -o "$OUTDIR/fpost.c"
        gcc -std=c11 -Wall -Werror -O2 -o "$OUTDIR/fpost.exe" "$OUTDIR/fpost.c"
        "$OUTDIR/fpost.exe" "$@"
        ;;
    *)
        "$FCC" "$RSP" -o /tmp/fpost.c
        cc -std=c11 -Wall -Werror -O2 -o /tmp/fpost-bin /tmp/fpost.c -lm
        /tmp/fpost-bin "$@"
        ;;
esac
