#!/bin/bash
# Build and run fpost. Linux only: the threads come from pthread.h, declared
# with pthread_t as a u64, which is glibc's definition.
set -e
cd "$(dirname "$0")/../.."
make -s
FCC="$(make -s print-bin)"

# The source list lives in lsp.rsp, so this script and `fcc --lsp` compile
# exactly the same unit.
"$FCC" @demos/fpost/lsp.rsp -o /tmp/fpost.c
cc -std=c11 -Wall -Werror -O2 -o /tmp/fpost-bin /tmp/fpost.c -lm
/tmp/fpost-bin "$@"
