#!/bin/bash
# The runtime tests as 32-bit DOS programs, from Linux: fcc emits C, the DJGPP
# cross compiler builds each test and DOSBox runs them all in one session. The
# one 32-bit target the suite runs on. The compile-error tests are left out:
# they never reach the C compiler.
#
# Needs, installed: a DJGPP cross toolchain (https://github.com/andrewwutw/build-djgpp,
# found on PATH, or at DJGPP, default ~/djgpp) and dosbox. The DPMI host that
# DJGPP programs need under DOSBox, CWSDPMI.EXE, is downloaded on the first run
# into ${XDG_CACHE_HOME:-~/.cache}/fc-lang (which needs curl and unzip), or
# taken from CWSDPMI if that names a copy.
#
# Other environment: CC_OPT (default -O1), FCC, FCC_EXTRA_ARGS, FILTER and KEEP
# as for run_tests.sh, DOS_STALL (seconds one test may run before it counts as
# hung, default 60).
#
# tests/dos/expected_failures.txt names the tests that cannot pass here, under
# their reasons, and after ! the ones not to run. A listed test that passes is reported, so the list stays
# true. tests/dos/cases holds tests that only mean something here; they are
# built with -DNDEBUG. Run from the repository root.
set -e
source tests/limit.sh
GCC_NAME=i586-pc-msdosdjgpp-gcc
if [ -n "${DJGPP:-}" ]; then
    GCC="$DJGPP/bin/$GCC_NAME"
else
    GCC=$(command -v "$GCC_NAME" || echo "$HOME/djgpp/bin/$GCC_NAME")
fi
[ -x "$GCC" ] || { echo "test-dos: no DJGPP compiler at $GCC (set DJGPP)"; exit 1; }
command -v dosbox >/dev/null || { echo "test-dos: dosbox not found"; exit 1; }

# CWSDPMI release 7, from the DJGPP archive or a mirror of it. Its licence lets
# it be redistributed unmodified; it is fetched so the repository holds no
# binary. The checksum is what makes either source safe to use.
CWSDPMI_SHA256=2de899fecaa90632b8b9bdfc0305cb0375e59ae252c37e32d06c1ed3f98a8f44
CWSDPMI_URLS="https://www.delorie.com/pub/djgpp/current/v2misc/csdpmi7b.zip
https://www.mirrorservice.org/sites/ftp.delorie.com/pub/djgpp/current/v2misc/csdpmi7b.zip"
is_cwsdpmi() { [ -f "$1" ] && echo "$CWSDPMI_SHA256  $1" | sha256sum -c --status; }
fetch_cwsdpmi() {
    local dir="$1" url tmp
    for tool in curl unzip; do
        command -v $tool >/dev/null || { echo "test-dos: $tool not found, needed to fetch CWSDPMI.EXE"; return 1; }
    done
    mkdir -p "$dir"
    tmp=$(mktemp -d "$dir/fetch.XXXXXX")
    for url in $CWSDPMI_URLS; do
        echo "test-dos: fetching $url"
        # unzip -p writes the one member to stdout: no path in the archive is used.
        if curl -fsSL --max-time 60 -o "$tmp/csdpmi.zip" "$url" &&
           unzip -p "$tmp/csdpmi.zip" bin/CWSDPMI.EXE > "$tmp/CWSDPMI.EXE" &&
           is_cwsdpmi "$tmp/CWSDPMI.EXE"; then
            mv "$tmp/CWSDPMI.EXE" "$dir/CWSDPMI.EXE"
            break
        fi
    done
    rm -rf "$tmp"
    is_cwsdpmi "$dir/CWSDPMI.EXE" || { echo "test-dos: could not fetch CWSDPMI.EXE (set CWSDPMI to a copy)"; return 1; }
}
if [ -n "${CWSDPMI:-}" ]; then
    [ -f "$CWSDPMI" ] || { echo "test-dos: no file at CWSDPMI=$CWSDPMI"; exit 1; }
else
    cache="${XDG_CACHE_HOME:-$HOME/.cache}/fc-lang"
    CWSDPMI="$cache/CWSDPMI.EXE"
    is_cwsdpmi "$CWSDPMI" || fetch_cwsdpmi "$cache" || exit 1
fi
export FCC="${FCC:-$(make -s print-bin)}" GCC CC_OPT="${CC_OPT:--O1}"

export WORK=$(mktemp -d)
if [ -n "${KEEP:-}" ]; then echo "Keeping work directory: $WORK"; else trap 'rm -rf "$WORK"' EXIT; fi
mkdir "$WORK/c" "$WORK/log" "$WORK/dos" "$WORK/dos/tmp"

# id|name|fcc args|expected_exit file|stderr_contains file|C compiler flags
{
    bash tests/run_tests.sh --list | while IFS='|' read -r name args err ex se _; do
        [ -f "$err" ] || echo "$name|$args|$ex|$se|"
    done
    for fc in tests/dos/cases/*.fc; do
        base="${fc%.fc}" name="dos/$(basename "${fc%.fc}")"
        if [ -z "${FILTER:-}" ] || echo "$name" | awk -v re="$FILTER" '$0 ~ re { f = 1 } END { exit !f }'; then
            echo "$name|$fc|$base.expected_exit|$base.expected_stderr_contains|-DNDEBUG"
        fi
    done
} | awk -F'|' 'NR == FNR { if (sub(/^!/, "")) skip[$0] = 1; next }
               !($1 in skip) { printf "T%05d|%s\n", ++n, $0 }' \
        tests/dos/expected_failures.txt - > "$WORK/tests"
[ -s "$WORK/tests" ] || { echo "test-dos: no tests selected"; exit 1; }

build_one() {
    local id name args ex se cflags
    IFS='|' read -r id name args ex se cflags <<< "$1"
    local first="${args%% *}"
    if limited $FCC $args $FCC_EXTRA_ARGS -o "$WORK/c/$id.c" > "$WORK/log/$id" 2>&1 &&
       limited $GCC -std=gnu11 -Wall -Werror $CC_OPT $cflags -I "$(dirname "$first")" \
            -include tests/dos/shim.h -o "$WORK/dos/$id.exe" "$WORK/c/$id.c" -lm >> "$WORK/log/$id" 2>&1
    then echo "$id"; fi
}
export -f build_one
echo "Building $(wc -l < "$WORK/tests") tests for DOS..."
tr '\n' '\0' < "$WORK/tests" |
    xargs -0 -n1 -P"${JOBS:-$(nproc)}" bash -c 'build_one "$1"' _ | sort > "$WORK/dos/list.txt"

"$GCC" -O2 -Wall -Werror tests/dos/runner.c -o "$WORK/dos/runner.exe"
cp "$CWSDPMI" "$WORK/dos/CWSDPMI.EXE"
printf '[cpu]\ncore=dynamic\ncputype=pentium_slow\ncycles=max\n[dosbox]\nmemsize=64\n' > "$WORK/dosbox.conf"
echo "Running $(wc -l < "$WORK/dos/list.txt") tests in DOSBox..."
# The results of the session so far, whatever case DOS wrote the name in.
results() { find "$WORK/dos" -maxdepth 1 -iname results.txt -exec cat {} + | tr -d '\r'; }
# A session that stops making progress is killed, and the tests from the one it
# stopped at run in a new one. That test is tried twice: DOSBox has been seen to
# hang once in a test that passes.
: > "$WORK/results"
declare -A hung
while [ -s "$WORK/dos/list.txt" ]; do
    find "$WORK/dos" -maxdepth 1 -iname results.txt -delete
    SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy \
        dosbox -conf "$WORK/dosbox.conf" -c "mount c $WORK/dos" -c c: \
        -c 'set TMPDIR=C:/TMP' -c 'set HOME=C:/' -c runner -c exit > "$WORK/dosbox.log" 2>&1 &
    pid=$!
    seen="" still=0
    while kill -0 "$pid" 2>/dev/null; do
        sleep 1
        now=$(results | wc -c)
        if [ "$now" = "$seen" ]; then still=$((still + 1)); else seen=$now still=0; fi
        [ "$still" -lt "${DOS_STALL:-60}" ] || { kill -9 "$pid"; break; }
    done
    wait "$pid" 2>/dev/null || true
    { results; echo; } >> "$WORK/results"    # a killed session may stop mid-line
    # The last test started, if it never finished.
    stuck=$(results | awk '$2 == "start" { s = $1; next } $1 == s && /^[^ ]+ -?[0-9]+$/ { s = "" } END { print s }')
    [ -n "$stuck" ] || break
    if [ -z "${hung[$stuck]:-}" ]; then
        hung[$stuck]=1 from=$stuck
        echo "  note: DOSBox hung at $(grep "^$stuck|" "$WORK/tests" | cut -d'|' -f2), trying it again"
    else
        from=$(awk -v s="$stuck" 'f { print; exit } $1 == s { f = 1 }' "$WORK/dos/list.txt")
    fi
    [ -n "$from" ] || break
    awk -v s="$from" '$1 == s { f = 1 } f' "$WORK/dos/list.txt" > "$WORK/rest"
    mv "$WORK/rest" "$WORK/dos/list.txt"
done

# DOS wrote the output files' names in whatever case it liked.
for f in "$WORK"/dos/*; do
    l="$WORK/dos/$(basename "$f" | tr A-Z a-z)"
    [ "$f" = "$l" ] || [ ! -f "$f" ] || mv "$f" "$l"
done

declare -A xfail status
while read -r name; do
    case "$name" in ''|\#*|!*) ;; *) xfail[$name]=1 ;; esac
done < tests/dos/expected_failures.txt
while read -r id rc; do status[${id,,}]=$rc; done < <(awk 'NF == 2' "$WORK/results")

passed=0 failed=0 expected=0
while IFS='|' read -r id name args ex se cflags; do
    low=${id,,} why=""
    rc=${status[$low]:-}
    want=0
    [ -f "$ex" ] && want=$(tr -d '[:space:]' < "$ex")
    err="$WORK/dos/$low.err"
    if [ ! -f "$WORK/dos/$id.exe" ] && [ ! -f "$WORK/dos/$low.exe" ]; then
        why="build failed: $(grep -m1 -o 'error: .*' "$WORK/log/$id" || head -1 "$WORK/log/$id")"
    elif [ -z "$rc" ]; then
        why="did not run (an earlier test stopped the session)"
    elif [ "$rc" = start ]; then
        why="hung, or took the session down"
    elif [ "$want" = 134 ]; then
        # DJGPP's abort exits 255, as a crash does; only abort names SIGABRT.
        { [ "$rc" = 255 ] && grep -q SIGABRT "$err"; } || why="expected an abort, got exit $rc"
    elif [ "$rc" != "$want" ]; then
        why="exit code: expected $want, got $rc"
    fi
    if [ -z "$why" ] && [ -f "$se" ]; then
        while IFS= read -r line; do
            case "$line" in ''|\#*) continue ;; esac
            tr -d '\r' < "$err" | grep -qF -- "$line" || { why="stderr is missing: $line"; break; }
        done < "$se"
    fi
    if [ -n "$why" ] && [ -n "${xfail[$name]:-}" ]; then
        expected=$((expected + 1))
    elif [ -n "$why" ]; then
        failed=$((failed + 1))
        echo "  FAIL  $name ($why)"
        [ -f "$err" ] && head -3 "$err" | tr -d '\r' | sed 's/^/          /'
    elif [ -n "${xfail[$name]:-}" ]; then
        failed=$((failed + 1))
        echo "  FAIL  $name (passes; remove it from tests/dos/expected_failures.txt)"
    else
        passed=$((passed + 1))
    fi
done < "$WORK/tests"
echo "$passed passed, $failed failed, $expected expected failures"
[ "$failed" = 0 ]
