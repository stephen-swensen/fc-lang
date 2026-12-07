#!/bin/bash
# Build and run fanout. Auto-detects host OS.
set -e
cd "$(dirname "$0")/../.."
make -s
FCC="$(make -s print-bin)"

# The source list lives in lsp.rsp, so this script and `fcc --lsp` compile
# exactly the same unit.
RSP="@demos/fanout/lsp.rsp"

case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*)
        OUTDIR="${TEMP:-/tmp}"
        "$FCC" "$RSP" -o "$OUTDIR/fanout.c"
        gcc -std=c11 -Wall -Werror -O2 -o "$OUTDIR/fanout.exe" "$OUTDIR/fanout.c"
        "$OUTDIR/fanout.exe" "$@"
        ;;
    *)
        "$FCC" "$RSP" -o /tmp/fanout.c
        cc -std=c11 -Wall -Werror -O2 -o /tmp/fanout-bin /tmp/fanout.c -lm
        /tmp/fanout-bin "$@"
        ;;
esac
