#!/bin/bash
# Build and run fanout. Linux only: the threads come from pthread.h, declared
# with pthread_t as a u64, which is glibc's definition.
set -e
cd "$(dirname "$0")/../.."
make -s
FCC="$(make -s print-bin)"

# The source list lives in lsp.rsp, so this script and `fcc --lsp` compile
# exactly the same unit.
"$FCC" @demos/fanout/lsp.rsp -o /tmp/fanout.c
cc -std=c11 -Wall -Werror -O2 -o /tmp/fanout-bin /tmp/fanout.c -lm
/tmp/fanout-bin "$@"
