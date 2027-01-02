#!/bin/bash
# Run the compiler test suite: compile each test to C with fcc, compile the C
# with $CC -std=c11 -Wall -Werror, run it, and check the result against the
# test's markers (see CONTRIBUTING.md for the test layout).
#
# Environment: CC (C compiler, default cc), CC_OPT (its optimization flags,
# e.g. -O2), FCC_EXTRA_ARGS (extra fcc options for every test), FILTER (awk
# pattern over category/test_name), JOBS (parallel jobs, default nproc),
# KEEP=1 (keep the work directory with every test's C file and output), FCC
# (the compiler to test, default the one `make` builds), FC_TEST_MEM_CAP_KB
# (the memory cap on fcc in KB, default 3 GB; 0 lifts it), TEST_TIMEOUT (the
# seconds each compile and each test may run, see tests/limit.sh), WINE=1 (test the
# Windows build from Linux: fcc targets Windows, CC defaults to the mingw-w64
# cross compiler, and each test runs under Wine). Run it from the repository
# root.
#
# `run_tests.sh --list` prints the selected tests instead of running them, one
# per line: name|fcc arguments|error file|expected_exit file|stderr_contains
# file. tools/emit-corpus.sh uses it.
set -e
# Bash 4 for globstar (**) in list_tests. macOS ships bash 3.2; Homebrew's
# bash is newer.
if [ "${BASH_VERSINFO[0]}" -lt 4 ]; then
    echo "run_tests.sh needs bash 4 or later (this is $BASH_VERSION; on macOS: brew install bash)" >&2
    exit 1
fi
# No core dumps from the tests that abort. Where Linux pipes cores to a program
# (systemd-coredump), a limit of 0 does not stop them and 1 byte does, which
# ulimit, counting in KB, cannot set.
prlimit --core=1 --pid $$ 2>/dev/null || ulimit -c 0
# The stack limit fcc and the tests run with is the usual Linux default
# whatever the machine's is (CI runners allow more), so a test of a depth limit,
# such as expressions/native_nested_too_deep, means the same everywhere.
ulimit -s 8192 2>/dev/null || true

source tests/limit.sh

LIST_ONLY=""
[ "${1:-}" = "--list" ] && LIST_ONLY=1

# Without CC: the binary's path doesn't depend on it, and the Makefile runs
# $(CC) to name the build compiler, which an empty CC (make test-wine) turns
# into a shell option.
FCC="${FCC:-$(unset CC; make -s print-bin)}"
# WINE=1: the host's fcc emits C for Windows (the flags it would detect on a
# MinGW host, given ahead of a test's own flags, which override them), the
# cross compiler builds .exe files, and Wine runs them, from a prefix of its
# own so the user's ~/.wine is left alone. The cross compiler defaults to the
# POSIX thread model, as MSYS2's gcc uses: winpthreads supplies clock_gettime.
RUNNER=""
EXE=""
FCC_TARGET_ARGS=""
if [ -n "${WINE:-}" ]; then
    CC="${CC:-x86_64-w64-mingw32-gcc-posix}"
    FCC_TARGET_ARGS="--no-auto-detect --flag os=windows --flag arch=x86_64 --flag env=gnu"
    RUNNER="wine"
    EXE=".exe"
    export WINEPREFIX="${WINEPREFIX:-${XDG_CACHE_HOME:-$HOME/.cache}/fc-lang-wine}"
    export WINEDEBUG="${WINEDEBUG:--all}"
fi
CC="${CC:-cc}"
TESTDIR="tests/cases"
TMPDIR=$(mktemp -d)
if [ -n "${KEEP:-}" ] && [ -z "$LIST_ONLY" ]; then
    echo "Keeping work directory: $TMPDIR"
else
    trap "rm -rf $TMPDIR" EXIT
fi

# On Windows (MSYS2/MinGW), net.fc uses Winsock and needs -lws2_32. Adding it
# unconditionally is harmless on tests that don't pull in winsock symbols.
EXTRA_LIBS=""
IS_WINDOWS=""
case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*) EXTRA_LIBS="-lws2_32"; IS_WINDOWS=1 ;;
esac
[ -n "${WINE:-}" ] && { EXTRA_LIBS="-lws2_32"; IS_WINDOWS=1; }

# Optimized-C run detection. The -O2 test targets (test-*-O2) set CC_OPT=-O2;
# the default runs leave it empty (the transpiled C is built unoptimized). This
# drives the skip_o2 / only_o2 markers below.
IS_O2=""
case "${CC_OPT:-}" in *-O2*) IS_O2=1 ;; esac
# The native backend eliminates tail calls as the C compilers do at -O2.
[ -n "${NATIVE:-}" ] && IS_O2=1

# UCRT's abort() exits with status 3 (it calls _exit(3) after raising SIGABRT),
# whereas POSIX reports 128+SIGABRT=134. Existing .expected_exit files hardcode
# the POSIX value; treat 3 as equivalent on Windows rather than duplicating
# every exit file per platform.
exit_matches() {
    local expected="$1"
    local actual="$2"
    if [ "$expected" = "$actual" ]; then return 0; fi
    if [ -n "$IS_WINDOWS" ] && [ "$expected" = "134" ] && [ "$actual" = "3" ]; then return 0; fi
    return 1
}

# Milliseconds since the epoch, for the elapsed time. BSD date (macOS) has
# no %N; bash 5's EPOCHREALTIME is seconds with a fractional part.
now_ms() {
    if [ -n "${EPOCHREALTIME:-}" ]; then
        local us=${EPOCHREALTIME/[.,]/}
        echo $((us / 1000))
    else
        echo $(($(date +%s) * 1000))
    fi
}
start_time=$(now_ms)
JOBS="${JOBS:-$(nproc 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}"

# run_one_test writes the test's result to $TMPDIR/results/<slug>: a first line
# starting PASS or FAIL, then any detail lines for a failure.
run_one_test() {
    local test_display="$1"
    local fc_args="$2"
    local error_file="$3"
    local expected_exit_file="$4"
    local stderr_contains_file="$5"

    local slug="${test_display//\//_}"
    local c_file="$TMPDIR/${slug}.c"
    local bin_file="$TMPDIR/${slug}${EXE}"
    local out="$TMPDIR/results/$slug"

    if [ -z "$fc_args" ]; then
        echo "FAIL  $test_display (the test directory has no .fc file)" > "$out"
        return
    fi

    # Compile C -> binary with the test's own directory on the include path, so
    # a test can carry local .h files.
    local src_dir
    src_dir="$(dirname "$(echo $fc_args | awk '{print $1}')")"
    local fcc_cmd="$FCC${FCC_TARGET_ARGS:+ $FCC_TARGET_ARGS} $fc_args${FCC_EXTRA_ARGS:+ $FCC_EXTRA_ARGS} -o $c_file"
    local cc_cmd="$CC${CC_TARGET:+ $CC_TARGET} -std=c11 -Wall -Werror${CC_OPT:+ $CC_OPT} -I $src_dir -o $bin_file $c_file -lm${EXTRA_LIBS:+ $EXTRA_LIBS}"
    # NATIVE=1: the native backend writes the executable itself (no C
    # compilation, no assembler, no linker). NATIVE=cc: it writes an object
    # file, which cc links, the check on fcc's linker.
    if [ "${NATIVE:-}" = cc ]; then
        c_file="$TMPDIR/${slug}.o"
        fcc_cmd="$FCC --native -c $fc_args${FCC_EXTRA_ARGS:+ $FCC_EXTRA_ARGS} -o $c_file"
        cc_cmd="$CC -o $bin_file $c_file -lm${EXTRA_LIBS:+ $EXTRA_LIBS}"
    elif [ -n "${NATIVE:-}" ]; then
        fcc_cmd="$FCC --native $fc_args${FCC_EXTRA_ARGS:+ $FCC_EXTRA_ARGS} -o $bin_file"
        cc_cmd=true
    fi

    # How to repeat the failing steps by hand, from the repository root. The
    # work directory is gone after the run, so the commands write to /tmp.
    rerun() {
        local t="/tmp/fc_$slug"
        echo "    rerun: ${fcc_cmd//$TMPDIR\/${slug}/$t}"
        if [ "$1" != fcc ] && [ "$cc_cmd" = true ]; then echo "           $t"
        elif [ "$1" != fcc ]; then echo "           ${cc_cmd//$TMPDIR\/${slug}/$t} && ${RUNNER:+$RUNNER }$t$EXE"
        fi
    }

    # Cap each compile's virtual memory so a runaway fcc/cc (e.g. an exponential
    # monomorphization) dies as a single failed test instead of exhausting RAM
    # and letting the OOM killer take down the whole session/VM. Normal compiles
    # use a few MB, so the default 3 GiB is generous. Override via
    # FC_TEST_MEM_CAP_KB (0 disables; needed for an fcc built with
    # -fsanitize=address, whose shadow memory reservation exceeds the cap). Not
    # applied on Windows (ulimit -v is a no-op under MSYS2/UCRT).
    if [ -z "$IS_WINDOWS" ] && [ "${FC_TEST_MEM_CAP_KB:-3145728}" != 0 ]; then
        ulimit -v "${FC_TEST_MEM_CAP_KB:-3145728}" 2>/dev/null || true
    fi

    # A step that hung fails the test, whatever it was expected to do.
    hung() {
        timed_out "$1" || return 1
        {
            echo "FAIL  $test_display ($2 was stopped after $TEST_TIMEOUT seconds)"
            rerun "$3"
        } > "$out"
    }

    # Compile FC -> C.
    local status=0
    limited $fcc_cmd 2>"$TMPDIR/${slug}.stderr" || status=$?
    hung $status fcc fcc && return
    if [ "$status" != 0 ]; then
        if [ -f "$error_file" ]; then
            # Every line of the error file must appear.
            local got line missing=""
            got=$(<"$TMPDIR/${slug}.stderr")
            while IFS= read -r line || [ -n "$line" ]; do
                [[ "$got" == *"$line"* ]] || missing="${missing}    expected: ${line}"$'\n'
            done < "$error_file"
            if [ -z "$missing" ]; then
                echo "PASS  $test_display (expected error)" > "$out"
            else
                {
                    echo "FAIL  $test_display (wrong error)"
                    printf '%s' "$missing"
                    sed 's/^/    got: /' "$TMPDIR/${slug}.stderr"
                    rerun fcc
                } > "$out"
            fi
            return
        fi
        {
            echo "FAIL  $test_display (fc compilation failed)"
            sed 's/^/    /' "$TMPDIR/${slug}.stderr"
            rerun fcc
        } > "$out"
        return
    fi

    if [ -f "$error_file" ]; then
        {
            echo "FAIL  $test_display (expected error but compilation succeeded)"
            echo "    expected: $(cat "$error_file")"
            rerun fcc
        } > "$out"
        return
    fi

    limited $cc_cmd 2>"$TMPDIR/${slug}.cc_stderr" || status=$?
    hung $status "the C compiler" cc && return
    if [ "$status" != 0 ]; then
        {
            echo "FAIL  $test_display (C compilation failed)"
            sed 's/^/    /' "$TMPDIR/${slug}.cc_stderr"
            rerun cc
        } > "$out"
        return
    fi

    # Run the binary and check its exit code (0 unless expected_exit says
    # otherwise). The outer 2>/dev/null drops bash's "Aborted (core dumped)"
    # notice for the many tests that exit through abort().
    local stderr_file="$TMPDIR/${slug}.run_stderr"
    local actual_exit expected_exit=0
    set +e
    { limited $RUNNER "$bin_file" > /dev/null 2>"$stderr_file"; actual_exit=$?; } 2>/dev/null
    set -e
    hung $actual_exit "the test" cc && return
    [ -f "$expected_exit_file" ] && expected_exit=$(tr -d '[:space:]' < "$expected_exit_file")
    if ! exit_matches "$expected_exit" "$actual_exit"; then
        {
            echo "FAIL  $test_display (exit code: expected $expected_exit, got $actual_exit)"
            sed 's/^/    /' "$stderr_file"
            rerun cc
        } > "$out"
        return
    fi

    # Each non-empty, non-comment line of expected_stderr_contains must appear
    # (as a fixed string) somewhere in stderr. The --backtraces tests use this,
    # since their exact frame layout varies but key tokens are stable.
    if [ -f "$stderr_contains_file" ]; then
        local missing=""
        while IFS= read -r line; do
            [ -n "$line" ] || continue
            case "$line" in \#*) continue ;; esac
            if ! grep -qF -- "$line" "$stderr_file"; then
                missing="${missing}    missing: ${line}\n"
            fi
        done < "$stderr_contains_file"
        if [ -n "$missing" ]; then
            {
                echo "FAIL  $test_display (stderr missing expected substrings)"
                printf "$missing"
                echo "    ---- actual stderr ----"
                sed 's/^/    /' "$stderr_file"
                rerun cc
            } > "$out"
            return
        fi
    fi

    echo "PASS  $test_display" > "$out"
}

export -f run_one_test exit_matches
# WINE=1 setup: check the tools and create the Wine prefix once, before the
# tests run in parallel. FC on Windows requires the UCRT C runtime (as MSYS2's
# UCRT64 environment provides); a cross compiler that defaults to the older
# msvcrt, as Debian's and Ubuntu's mingw-w64 do, is switched to UCRT with a
# specs file that links -lucrt in its place and defines _UCRT. Wine finds the
# cross compiler's winpthreads DLL through WINEPATH.
CC_TARGET=""
if [ -n "${WINE:-}" ] && [ -z "$LIST_ONLY" ]; then
    command -v "$CC" >/dev/null || { echo "WINE=1: $CC not found (apt install gcc-mingw-w64-x86-64)"; exit 1; }
    command -v wine >/dev/null || { echo "WINE=1: wine not found (apt install wine64)"; exit 1; }
    wineboot -i >/dev/null 2>&1 || true
    # Kept beside the prefix rather than in the work directory, so a failed
    # test's rerun commands still work after the run.
    if "$CC" -dumpspecs | grep -q -- -lmsvcrt; then
        mkdir -p "$WINEPREFIX"
        "$CC" -dumpspecs | sed -e 's/-lmsvcrt/-lucrt/g' \
            -e '/^\*cpp:$/{n;s/^/-D_UCRT -D__MSVCRT_VERSION__=0xE00 /}' > "$WINEPREFIX/ucrt.specs"
        CC_TARGET="-specs=$WINEPREFIX/ucrt.specs"
    fi
    dll=$("$CC" -print-file-name=libwinpthread-1.dll)
    [ -f "$dll" ] && export WINEPATH="$(winepath -w "$(dirname "$dll")")${WINEPATH:+;$WINEPATH}"
fi

export FCC CC CC_OPT CC_TARGET FCC_TARGET_ARGS FCC_EXTRA_ARGS TMPDIR EXTRA_LIBS IS_WINDOWS NATIVE RUNNER EXE

# List every test, one per line: name|fcc args|error|exit|stderr_contains|skip.
# The last field names why this run skips the test, or is empty.
# It runs no command per test (only builtins), since with thousands of tests
# a few forks each cost seconds before the first test starts.
list_tests() {
    local category_dir category fc_file test_name test_subdir fc_args skip line words
    shopt -s globstar nullglob
    for category_dir in "$TESTDIR"/*/; do
        category=${category_dir%/}
        category=${category##*/}

        for fc_file in "$category_dir"*.fc; do
            [ -f "$fc_file" ] || continue
            test_name=${fc_file##*/}
            test_name=${test_name%.fc}
            echo "$category/$test_name|$fc_file|${category_dir}${test_name}.error|${category_dir}${test_name}.expected_exit||"
        done

        for test_subdir in "$category_dir"*/; do
            [ -d "$test_subdir" ] || continue
            test_name=${test_subdir%/}
            test_name=${test_name##*/}
            # Every .fc file in the directory, its subdirectories too.
            fc_args=""
            for fc_file in "$test_subdir"**/*.fc; do
                [ -f "$fc_file" ] && fc_args="$fc_args$fc_file "
            done
            # A directory with no .fc file is reported (run_one_test fails
            # it), not silently dropped.
            if [ -z "$fc_args" ]; then
                echo "$category/$test_name||||"
                continue
            fi

            # skip_windows: the --backtraces tests rely on execinfo backtrace(),
            # which is glibc/macOS only. skip_o2 opts a test out of the -O2 runs
            # (e.g. backtrace tests asserting frames that TCO elides at -O2);
            # only_o2 opts it out of the default unoptimized runs. only_native
            # runs it only through the native backend (NATIVE set), for what
            # only that backend does, such as its limits.
            skip=""
            if [ -n "$IS_WINDOWS" ] && [ -f "${test_subdir}skip_windows" ]; then
                skip="windows"
            elif { [ -n "$IS_O2" ] && [ -f "${test_subdir}skip_o2" ]; } || \
                 { [ -z "$IS_O2" ] && [ -f "${test_subdir}only_o2" ]; }; then
                skip="opt"
            elif [ -z "${NATIVE:-}" ] && [ -f "${test_subdir}only_native" ]; then
                skip="native only"
            fi

            if [ -f "${test_subdir}deps" ]; then
                while IFS= read -r line; do
                    [ -n "$line" ] && fc_args="$fc_args $line"
                done < "${test_subdir}deps"
            fi
            if [ -f "${test_subdir}flags" ]; then
                while IFS= read -r line; do
                    [ -n "$line" ] && fc_args="$fc_args --flag $line"
                done < "${test_subdir}flags"
            fi
            # Literal extra fcc args, one per line (`#` comments skipped), such
            # as --backtraces or a @response.rsp file.
            if [ -f "${test_subdir}fcc_args" ]; then
                while IFS= read -r line; do
                    [ -n "$line" ] || continue
                    case "$line" in \#*) continue ;; esac
                    fc_args="$fc_args $line"
                done < "${test_subdir}fcc_args"
            fi

            read -ra words <<< "$fc_args"
            fc_args="${words[*]}"
            echo "$category/$test_name|$fc_args|${test_subdir}error|${test_subdir}expected_exit|${test_subdir}expected_stderr_contains|$skip"
        done
    done
}

test_list="$TMPDIR/test_list"
# WINE=1 also runs the language tour, which `make check-examples` covers on
# the host.
{ list_tests; [ -n "${WINE:-}" ] && echo "spec/examples|spec/examples.fc||||"; true; } | awk -F'|' -v pat="${FILTER:-}" 'pat == "" || $1 ~ pat' > "$test_list"

if [ -n "$LIST_ONLY" ]; then
    awk -F'|' '$6 == "" && $2 != "" { print $1 "|" $2 "|" $3 "|" $4 "|" $5 }' "$test_list"
    exit 0
fi

mkdir -p "$TMPDIR/results"
# Each test line goes to its job as an argument, NUL-separated: BSD xargs
# (macOS) caps a -I replacement at 255 bytes.
awk -F'|' '$6 == ""' "$test_list" | tr '\n' '\0' | xargs -0 -n 1 -P "$JOBS" bash -c '
    [ -n "$1" ] || exit 0
    IFS="|" read -r name args err exit scont skip <<< "$1"
    run_one_test "$name" "$args" "$err" "$exit" "$scont"
' _

# Report in list order, each failure with its details under it, then repeat
# the failures at the end. The counts go to $TMPDIR/counts.
awk -F'|' -v dir="$TMPDIR/results" -v counts="$TMPDIR/counts" '
    $6 != "" { print "  SKIP  " $1 " (" $6 ")"; skipped++; next }
    {
        slug = $1; gsub("/", "_", slug)
        file = dir "/" slug
        n = 0
        while ((getline line < file) > 0) text[n++] = line
        close(file)
        if (n == 0) text[n++] = "FAIL  " $1 " (no result: the test runner itself failed)"
        text[0] = "  " text[0]
        for (i = 0; i < n; i++) print text[i]
        if (text[0] ~ /^  PASS/) passed++
        else {
            failed++
            for (i = 0; i < n; i++) report = report text[i] "\n"
        }
    }
    END {
        if (failed) printf "\nFailed tests:\n%s", report > "/dev/stderr"
        print passed + 0, failed + 0, skipped + 0 > counts
    }' "$test_list" 2> "$TMPDIR/fail_report"

read -r passed failed skipped < "$TMPDIR/counts"
elapsed_ms=$(( $(now_ms) - start_time ))

echo ""
summary="$passed passed, $failed failed"
[ "$skipped" -gt 0 ] && summary="$summary, $skipped skipped"
printf "%s in %d.%03ds (%s)\n" "$summary" $((elapsed_ms / 1000)) $((elapsed_ms % 1000)) "$CC"

if [ "$failed" -gt 0 ]; then
    cat "$TMPDIR/fail_report"
    # On GitHub Actions each failure is also an annotation, which the run's
    # page shows (and the API serves) without opening the log. A message
    # spells %, newline and carriage return as %25, %0A and %0D.
    if [ -n "${GITHUB_ACTIONS:-}" ]; then
        awk -v cc="$CC" '
            function emit() { if (msg != "") print "::error title=" cc " test failure::" msg; msg = "" }
            { line = $0; gsub(/%/, "%25", line); gsub(/\r/, "%0D", line) }
            /^  FAIL/ { emit(); msg = line; next }
            msg != "" { msg = msg "%0A" line }
            END { emit() }' "$TMPDIR/fail_report"
    fi
    exit 1
fi
