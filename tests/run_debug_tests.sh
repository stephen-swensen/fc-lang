#!/bin/bash
# What gdb makes of a program `fcc --native -g` builds: breakpoints and
# stepping in FC source, parameters and locals in their scopes, values shown
# by the pretty-printers the program carries (src/gdb_printers.py), and the
# frame of a failure. Each case in tests/debug/<name>/ is a main.fc, the gdb
# commands to run on it (commands.gdb), and what gdb prints (expected), with
# what varies from run to run or from one C library to another left out:
# addresses, frame numbers, process and thread ids, and the C library's
# frames. Needs gdb with Python; without it the cases are skipped.
#
# Environment: FCC (default the one `make` builds), GDB (default gdb),
# FILTER (a regex over the case names), UPDATE=1 (write each case's expected
# from what gdb prints, to review as a diff). Run it from the repository
# root; `make test-debug` runs it.
set -u
source tests/limit.sh

FCC="${FCC:-$(make -s print-bin)}"
GDB="${GDB:-gdb}"
FCC="$(cd "$(dirname "$FCC")" && pwd)/$(basename "$FCC")"
STDLIB="$(pwd)/stdlib"
CASES=tests/debug

if ! "$GDB" -batch -ex 'python print(1)' </dev/null 2>/dev/null | grep -qx 1; then
    echo "  SKIP  the debugger tests: no gdb with Python (GDB=$GDB)"
    exit 0
fi

W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
passed=0
failed=0

# gdb's output with what varies from run to run left out.
normalize() {
    sed -E \
        -e '/^\[Thread debugging using libthread_db enabled\]$/d' \
        -e '/^Using host libthread_db library/d' \
        -e '/^\[New Thread /d' \
        -e '/^\[Thread .* exited\]$/d' \
        -e '/^\[Inferior 1 \(process [0-9]+\) /s/process [0-9]+/process N/' \
        -e '/^Breakpoint [0-9]+ at /d' \
        -e '/^warning: [0-9]+\t/d' \
        -e '/^[0-9]+\t\.\.?\//d' \
        -e '/No such file or directory\.?$/d' \
        -e '/ at \.\.?\/| from \//d' \
        -e 's/^#[0-9]+ +/#N  /' \
        -e 's/0x[0-9a-f]+/0x…/g'
}

for dir in "$CASES"/*/; do
    name=$(basename "$dir")
    if [ -n "${FILTER:-}" ] && ! [[ "$name" =~ $FILTER ]]; then continue; fi
    log="$W/$name.log"
    cp "$dir/main.fc" "$W/main.fc"
    if ! (cd "$W" && limited "$FCC" --native -g main.fc "$STDLIB"/*.fc -o "$W/$name") 2>"$log"; then
        echo "  FAIL  $name (fcc -g did not build it)"
        sed 's/^/    /' "$log"
        failed=$((failed + 1))
        continue
    fi
    (cd "$W" && limited "$GDB" -q -batch -nx -iex "add-auto-load-safe-path $W" \
        -iex 'set pagination off' -iex 'set print address off' \
        -x "$OLDPWD/$dir/commands.gdb" "./$name" </dev/null 2>&1) | normalize >"$W/$name.out"
    if [ -n "${UPDATE:-}" ]; then
        cp "$W/$name.out" "$dir/expected"
        echo "  WROTE $name"
        continue
    fi
    if diff "$dir/expected" "$W/$name.out" >"$log"; then
        echo "  PASS  $name"
        passed=$((passed + 1))
    else
        echo "  FAIL  $name (gdb printed something else)"
        sed 's/^/    /' "$log"
        failed=$((failed + 1))
    fi
done

echo ""
echo "$passed passed, $failed failed (debugger)"
[ "$failed" -eq 0 ]
