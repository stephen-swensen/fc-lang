# === Configuration (overridable) ===

CC      ?= cc
PREFIX  ?= /usr/local
DESTDIR ?=
exec_prefix = $(PREFIX)
bindir      = $(exec_prefix)/bin
datadir     = $(PREFIX)/share

# Default to release optimization. For dev iteration with clearer diagnostics,
# use `make dev` (-O0 -g) or override OPT (e.g. `make OPT=-O0`). `make clean`
# is required when switching OPT values since Make doesn't track CFLAGS
# changes.
OPT ?= -O2

# Platform detection. Detect Windows two ways: $(OS) is "Windows_NT" in most
# shells, but some MSYS2/MINGW/UCRT setups don't propagate it to make — fall
# back to looking for "_NT" anywhere in `uname -s` (which on every MSYS2-
# flavour shell returns something like MSYS_NT / MINGW64_NT / UCRT64_NT and
# never matches Linux/Darwin/*BSD). Either match flips on the .exe suffix.
UNAME_S    := $(shell uname -s 2>/dev/null)
IS_WINDOWS := $(if $(filter Windows_NT,$(OS)),1,)$(if $(findstring _NT,$(UNAME_S)),1,)

ifneq ($(IS_WINDOWS),)
    EXE := .exe
else
    EXE :=
endif

# Per-OS build subdirectory. Lets a single source tree shared across two
# operating systems (e.g. WSL Linux + MSYS2 on the same Windows box,
# accessing the WSL filesystem via //wsl.localhost/...) hold both binaries
# without one stomping the other's mtimes — without this, `make` on the
# second OS sees an "up-to-date" binary built for the first OS and refuses
# to rebuild, then the wrong-arch ./fcc dies with "Exec format error".
ifneq ($(IS_WINDOWS),)
    BUILD_OS := windows
else ifeq ($(UNAME_S),Darwin)
    BUILD_OS := macos
else ifeq ($(UNAME_S),Linux)
    BUILD_OS := linux
else
    BUILD_OS := $(UNAME_S)
endif
BUILD_DIR := build/$(BUILD_OS)

# === Version components ===
# Hand-maintained SemVer prefix. Bump on intentional releases.
FCC_VERSION_BASE := $(shell cat VERSION 2>/dev/null || echo "0.0.0-unknown")

# Git metadata in UTC. Each falls back independently so a partial git env
# (shallow clone, missing tags) still produces a sensible version. The
# dirty check first verifies we're in a checkout, otherwise tarball builds
# would falsely flag dirty when `git diff` errors out.
FCC_GIT_HASH  := $(shell git rev-parse --short=12 HEAD 2>/dev/null || echo nogit)
FCC_GIT_DATE  := $(shell TZ=UTC git log -1 --format=%cd --date=format:%y.%m.%d 2>/dev/null || echo unknown)
FCC_GIT_DIRTY := $(shell (git rev-parse --is-inside-work-tree >/dev/null 2>&1 && ! git diff --quiet HEAD 2>/dev/null) && echo "-dirty")

# Build environment.
FCC_BUILD_DATE := $(shell date -u +%Y-%m-%d)
FCC_BUILD_CC   := $(CC) $(shell $(CC) -dumpfullversion 2>/dev/null || $(CC) -dumpversion 2>/dev/null || echo unknown)

# -I$(BUILD_DIR) so generated fcc_version.h is on the include path.
CFLAGS = -std=c11 -Wall -Wextra -Wpedantic -g $(OPT) -I$(BUILD_DIR)

SRCS     := $(wildcard src/*.c)
HDRS     := $(wildcard src/*.h src/*.inc)
OBJS     := $(patsubst src/%.c,$(BUILD_DIR)/%.o,$(SRCS))
BIN_NAME := fcc$(EXE)
BIN      := $(BUILD_DIR)/$(BIN_NAME)

GEN_VERSION_H := $(BUILD_DIR)/fcc_version.h


# === Build ===

# Compile in parallel by default, one job per core; a -j given to make, or in
# the environment's MAKEFLAGS, wins. Only for a lone goal that builds: `make
# clean all` needs its goals in order, and the test targets run their own jobs.
ifeq ($(MAKELEVEL)$(word 2,$(MAKECMDGOALS)),0)
ifneq ($(filter all dev asan install install-vscode,$(or $(MAKECMDGOALS),all)),)
ifeq ($(filter -j% --jobs%,$(MAKEFLAGS) $(shell echo "$$MAKEFLAGS")),)
    MAKEFLAGS += -j$(shell nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 1)
endif
endif
endif

# $(took), as a recipe's last line, prints how long the recipe ran; make -s
# leaves it out. Make expands a whole recipe before running its first line, so
# the date in here is the recipe's start. $(call took,TIME) counts from TIME
# instead. BSD date has no %N, which leaves whole seconds.
now  = $(shell date +%s.%N)
took = $(if $(findstring s,$(filter-out -%,$(firstword $(MAKEFLAGS)))),,@date +%s.%N | \
         awk '{ printf "$@: %.1f s\n", $$1 - "$(or $(1),$(now))" }')
MAKE_START := $(now)

all: $(BIN)

# Echo the binary path, build/<os>/fcc[.exe]. run.sh, demos/*/run.sh and
# tests/run_tests.sh use this instead of repeating the OS detection above.
print-bin:
	@echo $(BIN)

# Timed from make's start, which takes in the compiles.
$(BIN): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^
	$(call took,$(MAKE_START))

$(BUILD_DIR)/%.o: src/%.c $(HDRS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c -o $@ $<

# Generated header: the version, and FCC_DATADIR, the install data dir `fcc
# --lsp` finds the installed stdlib under (FCC_STDLIB_DIR overrides it; a
# repo-relative ./stdlib is the final fallback). It depends on FORCE so it is
# re-evaluated on every `make`, but cmp-and-replace only moves it into place
# when its contents change, so `make install PREFIX=...` after a plain `make`
# rebuilds the two objects that read it.
.PHONY: FORCE
FORCE:

$(GEN_VERSION_H): FORCE | $(BUILD_DIR)
	@{ \
	    printf '#define FCC_VERSION_BASE "%s"\n' "$(FCC_VERSION_BASE)"; \
	    printf '#define FCC_GIT_HASH "%s"\n'     "$(FCC_GIT_HASH)"; \
	    printf '#define FCC_GIT_DATE "%s"\n'     "$(FCC_GIT_DATE)"; \
	    printf '#define FCC_GIT_DIRTY "%s"\n'    "$(FCC_GIT_DIRTY)"; \
	    printf '#define FCC_BUILD_DATE "%s"\n'   "$(FCC_BUILD_DATE)"; \
	    printf '#define FCC_BUILD_CC "%s"\n'     "$(FCC_BUILD_CC)"; \
	    printf '#define FCC_BUILD_OPT "%s"\n'    "$(OPT)"; \
	    printf '#define FCC_DATADIR "%s"\n'      "$(datadir)"; \
	} > $@.tmp
	@if cmp -s $@.tmp $@ 2>/dev/null; then rm $@.tmp; else mv $@.tmp $@; fi

$(BUILD_DIR)/version.o $(BUILD_DIR)/lsp.o $(BUILD_DIR)/repl.o: $(GEN_VERSION_H)

# Generated header: src/gdb_printers.py as bytes, which the native backend
# puts in a program it builds with -g for gdb to load.
GEN_GDB_H := $(BUILD_DIR)/gdb_printers.h

$(GEN_GDB_H): src/gdb_printers.py | $(BUILD_DIR)
	@{ \
	    echo 'static const char GDB_PRINTERS[] = {'; \
	    od -An -v -tu1 src/gdb_printers.py | sed -e 's/[0-9][0-9]*/&,/g'; \
	    echo '0 };'; \
	} > $@.tmp
	@mv $@.tmp $@

$(BUILD_DIR)/x86gen.o: $(GEN_GDB_H)

# Generated header: src/allocator.fc as bytes, the declarations of the language
# that are written in FC (src/builtin.h).
GEN_ALLOCATOR_H := $(BUILD_DIR)/allocator_fc.h

$(GEN_ALLOCATOR_H): src/allocator.fc | $(BUILD_DIR)
	@od -An -v -tu1 src/allocator.fc | sed -e 's/[0-9][0-9]*/&,/g' > $@.tmp
	@mv $@.tmp $@

$(BUILD_DIR)/builtin.o: $(GEN_ALLOCATOR_H)

$(BUILD_DIR):
	@mkdir -p $@

# Dev build: clean rebuild at -O0. Clean is required because Make doesn't track
# CFLAGS changes, so a stale -O2 .o file would otherwise be reused.
dev:
	@$(MAKE) clean
	@$(MAKE) OPT=-O0

# Removes every OS subdirectory under build/.
clean:
	rm -rf build
	$(took)


# === Install / Uninstall (GNU coding standards) ===

# The installed stdlib is cleared first, so that a module since removed or renamed
# does not stay beside the new ones.
install: $(BIN)
	install -d $(DESTDIR)$(bindir)
	install -m 755 $(BIN) $(DESTDIR)$(bindir)/$(BIN_NAME)
	install -d $(DESTDIR)$(datadir)/fcc/stdlib
	rm -f $(DESTDIR)$(datadir)/fcc/stdlib/*.fc
	install -m 644 stdlib/*.fc $(DESTDIR)$(datadir)/fcc/stdlib/
	$(took)

uninstall:
	rm -f $(DESTDIR)$(bindir)/$(BIN_NAME)
	rm -rf $(DESTDIR)$(datadir)/fcc
	$(took)


# === VSCode extension (Linux) ===
# The extension is dependency-free (it drives `fcc --lsp` with VSCode's built-in
# Node child_process — no npm, no vscode-languageclient). install.sh packages a
# .vsix by hand (no vsce) and installs it via the editor CLI (`code
# --install-extension`), since modern VSCode ignores folders merely copied into
# the extensions dir. Run WITHOUT sudo — it installs into your own $HOME.
# Orthogonal to `make install` (which puts fcc on PATH). Override the editor with
# FC_CODE_CLI=codium (etc.). Reload the VSCode window afterwards.
VSCODE_SRC := editors/vscode

install-vscode: $(BIN)
	@bash $(VSCODE_SRC)/install.sh install
	$(took)

uninstall-vscode:
	@bash $(VSCODE_SRC)/install.sh uninstall
	$(took)


# === Tests ===
# Every suite runs tests/run_tests.sh. CC picks the compiler for the generated
# C, CC_OPT its optimization flags, FCC_EXTRA_ARGS adds fcc options, and FILTER
# is an awk regular expression over category/test_name.
# FILTER reaches the runner through the environment, taken unexpanded, so
# neither make (a regex's `$`) nor the shell (`|`, parentheses) reads it.
override FILTER := $(value FILTER)
export FILTER
RUN_TESTS = bash tests/run_tests.sh

# `check` is the GNU canonical test target, the quick one to run while working:
# the source checks, the suite under gcc and through the native backend, the
# debugger tests, and the language-server and interactive-session tests, run
# side by side (each one's output kept whole). `check-full` adds the suite
# under clang and all three with --len-repr 16; CI runs it on every push.
# test-all-O2, test-native-cc, test-asan and test-dos are run separately (see
# CONTRIBUTING.md).
CHECK_QUICK := check-ascii check-warnings check-keywords check-examples test-gcc test-native \
               test-debug test-lsp test-repl

check:
	@$(MAKE) --no-print-directory -j$(words $(CHECK_QUICK)) -Otarget $(CHECK_QUICK)
	$(took)

check-full: check-ascii check-warnings check-keywords check-examples test-all test-all-len16 \
            test-native test-native-len16 test-debug test-lsp test-repl
	$(call took,$(MAKE_START))

# The compiler builds warning-free under gcc and clang. This recompiles every
# source with -Werror (syntax only, no objects), so warnings in files an
# incremental build skipped are caught too.
check-warnings: $(GEN_VERSION_H)
	@for cc in gcc clang; do \
	  command -v $$cc >/dev/null || { echo "check-warnings: $$cc not found"; exit 1; }; \
	  $$cc $(CFLAGS) -Werror -fsyntax-only $(SRCS) || exit 1; \
	done
	$(took)

# Compiler sources are plain ASCII. The one exception is src/builtin_docs.inc,
# user-facing hover markdown that keeps its typography.
check-ascii:
	@if LC_ALL=C grep -nH "$$(printf '[\200-\377]')" src/*.c src/*.h; then \
	  echo "error: non-ASCII bytes in src/ (see lines above)"; exit 1; fi
	$(took)

# Every hand-kept keyword list (token names, the spec, the editor grammars)
# agrees with the lexer's table.
check-keywords:
	@python3 tools/check-keywords.py
	$(took)

# The language tour compiles and runs, asserting as it goes.
check-examples: $(BIN)
	@tmp=$$(mktemp -d) && trap 'rm -rf "$$tmp"' EXIT && \
	  $(BIN) spec/examples.fc -o "$$tmp/examples.c" && \
	  $(CC) -std=c11 -Wall -Werror -o "$$tmp/examples" "$$tmp/examples.c" -lm && \
	  "$$tmp/examples" > /dev/null && echo "spec/examples.fc: ok"
	$(took)

test-gcc: $(BIN)
	@echo "=== Testing with gcc ==="
	@CC=gcc $(RUN_TESTS)

# The native backend's instruction encoder against GNU as: every form
# src/x86asm.c offers, encoded both ways (tests/x86asm_test.c).
X86ASM_TEST := $(BUILD_DIR)/x86asm_test
$(X86ASM_TEST): tests/x86asm_test.c $(BUILD_DIR)/x86asm.o $(BUILD_DIR)/elfobj.o $(BUILD_DIR)/common.o
	$(CC) $(CFLAGS) -Isrc -o $@ $^

test-x86asm: $(X86ASM_TEST)
	@$(X86ASM_TEST)
	$(took)

# The native x86-64 backend (--native), which links the executable itself.
# Then its linker on C objects, archives and the inputs it
# refuses (tests/run_link_tests.sh), and its encoder (test-x86asm).
# test-native-cc links the backend's objects with cc instead, the check on
# fcc's linker.
test-native: $(BIN) $(X86ASM_TEST)
	@echo "=== Testing the native backend ==="
	@NATIVE=1 CC=gcc $(RUN_TESTS); s=$$?; CC=gcc bash tests/run_link_tests.sh && $(X86ASM_TEST) && exit $$s
	$(took)

test-native-cc: $(BIN)
	@echo "=== Testing the native backend, linked by cc ==="
	@NATIVE=cc CC=gcc $(RUN_TESTS)

# What gdb makes of programs the native backend builds with -g: breakpoints,
# stepping, variables in their scopes and the pretty-printers
# (tests/run_debug_tests.sh). Skipped where there is no gdb with Python.
test-debug: $(BIN)
	@echo "=== Testing debug information (gdb) ==="
	@bash tests/run_debug_tests.sh
	$(took)

# The suite as Windows programs, from Linux: fcc emits C for Windows, the
# mingw-w64 cross compiler builds each test and the language tour (against
# UCRT, as MSYS2's UCRT64 does) and Wine runs it. Needs gcc-mingw-w64-x86-64 and wine. CI runs the
# suite on a Windows runner as well.
test-wine: $(BIN)
	@echo "=== Testing the Windows build under Wine ==="
	@WINE=1 CC= $(RUN_TESTS)

# The runtime tests as 32-bit DOS programs: DJGPP builds them and DOSBox runs
# them (tests/run_dos_tests.sh, which says what it needs). Not part of
# check-full or CI.
test-dos: $(BIN)
	@echo "=== Testing 32-bit DOS programs (DJGPP, DOSBox) ==="
	@bash tests/run_dos_tests.sh
	$(took)

test-clang: $(BIN)
	@echo "=== Testing with clang ==="
	@CC=clang $(RUN_TESTS)

test-gcc-O2: $(BIN)
	@echo "=== Testing with gcc (-O2) ==="
	@CC=gcc CC_OPT=-O2 $(RUN_TESTS)

test-clang-O2: $(BIN)
	@echo "=== Testing with clang (-O2) ==="
	@CC=clang CC_OPT=-O2 $(RUN_TESTS)

# The whole suite with 16-bit stored slice lengths. --len-repr changes only
# the representation, so the retro configuration is testable on the host.
test-gcc-len16: $(BIN)
	@echo "=== Testing with gcc (--len-repr 16) ==="
	@CC=gcc FCC_EXTRA_ARGS="--len-repr 16" $(RUN_TESTS)

test-clang-len16: $(BIN)
	@echo "=== Testing with clang (--len-repr 16) ==="
	@CC=clang FCC_EXTRA_ARGS="--len-repr 16" $(RUN_TESTS)

test-native-len16: $(BIN)
	@echo "=== Testing the native backend (--len-repr 16) ==="
	@NATIVE=1 CC=gcc FCC_EXTRA_ARGS="--len-repr 16" $(RUN_TESTS)

# Run the suite under gcc and clang at the same time and print each log whole.
# $(1) is CC_OPT for the generated C (empty for the default, unoptimized), $(2)
# extra fcc options for every test.
define test_both
	@bash -c '\
	  ms() { if [ -n "$${EPOCHREALTIME:-}" ]; then t=$${EPOCHREALTIME/[.,]/}; echo $$((t / 1000)); \
	         else echo $$(($$(date +%s) * 1000)); fi; }; \
	  start=$$(ms); \
	  tmpdir=$$(mktemp -d); \
	  trap "rm -rf $$tmpdir" EXIT; \
	  for cc in gcc clang; do \
	    (CC=$$cc CC_OPT="$(1)" FCC_EXTRA_ARGS="$(2)" $(RUN_TESTS) > "$$tmpdir/$$cc.out" 2>&1; \
	      echo $$? > "$$tmpdir/$$cc.rc") & \
	  done; \
	  wait; \
	  rc=0; \
	  for cc in gcc clang; do \
	    echo "=== Testing with $$cc$(if $(1), ($(1)))$(if $(2), ($(2))) ==="; \
	    cat "$$tmpdir/$$cc.out"; echo ""; \
	    [ "$$(cat "$$tmpdir/$$cc.rc")" = 0 ] || rc=1; \
	  done; \
	  elapsed_ms=$$(( $$(ms) - start )); \
	  printf "Total time: %d.%03ds\n" $$((elapsed_ms / 1000)) $$((elapsed_ms % 1000)); \
	  exit $$rc'
endef

test-all: $(BIN)
	$(call test_both,)

test-all-O2: $(BIN)
	$(call test_both,-O2)

test-all-len16: $(BIN)
	$(call test_both,,--len-repr 16)

# Language-server wire tests.
test-lsp: $(BIN)
	@echo "=== Testing LSP server ==="
	@bash tests/lsp/run_lsp_tests.sh
	$(took)

# The interactive session (fcc --interactive), at a script and at a terminal.
test-repl: $(BIN)
	@echo "=== Testing the interactive session ==="
	@bash tests/repl/run_repl_tests.sh
	$(took)

# The VS Code extension against a real server, with the VS Code API mocked
# (needs node). It uses this tree's stdlib, not an installed one.
test-vscode: $(BIN)
	@echo "=== Testing VS Code extension ==="
	@FCC_STDLIB_DIR="$$(pwd)/stdlib" NODE_PATH=tests/vscode/mock node tests/vscode/smoke.js "$$(pwd)/$(BIN)"
	$(took)

# fcc built with AddressSanitizer and UBSan in its own build directory, and the
# compiler, language-server and interactive-session suites run against it. Slower than test-all; run
# it after changing memory handling. The test runner's memory cap is off
# because the sanitizer reserves more address space than the cap allows, and
# leak checking is off for the one-shot compiler, which leaves its arenas to
# process exit.
ASAN_DIR := $(BUILD_DIR)-asan
ASAN_BIN := $(ASAN_DIR)/$(BIN_NAME)

asan:
	@$(MAKE) --no-print-directory BUILD_DIR=$(ASAN_DIR) \
	    OPT="-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined"

test-asan: asan
	@echo "=== Testing with gcc (fcc under ASan/UBSan) ==="
	@CC=gcc FCC=$(ASAN_BIN) FC_TEST_MEM_CAP_KB=0 \
	    ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=halt_on_error=1 $(RUN_TESTS)
	@echo "=== Testing LSP server (ASan/UBSan) ==="
	@FCC=$(ASAN_BIN) UBSAN_OPTIONS=halt_on_error=1 bash tests/lsp/run_lsp_tests.sh
	@echo "=== Testing the interactive session (ASan/UBSan) ==="
	@FCC=$(ASAN_BIN) ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=halt_on_error=1 \
	    bash tests/repl/run_repl_tests.sh
	$(took)


# === Help ===

help:
	@echo "Build:"
	@echo "  make              Build $(BIN) (release, OPT=-O2; one job per core, or -jN)"
	@echo "  make dev          Clean rebuild at -O0 for clearer diagnostics"
	@echo "  make OPT=-O3      Build at a specific opt level (also: -O0, -O1, etc.)"
	@echo "  make print-bin    Echo the per-OS binary path (for run.sh / scripts)"
	@echo "  make clean        Remove build/ (every OS subdirectory)"
	@echo ""
	@echo "Install (PREFIX=$(PREFIX) by default):"
	@echo "  make install         Install $(BIN_NAME) to \$$bindir and stdlib to \$$datadir/fcc/stdlib"
	@echo "  make uninstall       Remove installed binary and stdlib"
	@echo "  make install-vscode  Install the VSCode extension (Linux, no deps; run without sudo)"
	@echo "  make uninstall-vscode Remove the installed VSCode extension"
	@echo "  Override PREFIX, DESTDIR, bindir, or datadir to customize install paths."
	@echo ""
	@echo "Test:"
	@echo "  make check        The quick tier: the check-* targets, test-gcc, test-native,"
	@echo "                    test-debug, test-lsp and test-repl, side by side"
	@echo "  make check-full   The check-* targets, test-all, test-all-len16, test-native,"
	@echo "                    test-native-len16, test-debug, test-lsp and test-repl"
	@echo "                    (CI runs this, test-all-O2 and test-vscode)"
	@echo "  make check-ascii  Fail on non-ASCII bytes in src/*.c and src/*.h"
	@echo "  make check-warnings  Compile src/ with -Werror under gcc and clang"
	@echo "  make check-keywords  Check every keyword list against the lexer's table"
	@echo "  make check-examples  Compile and run spec/examples.fc"
	@echo "  make test-all     Run tests with both gcc and clang"
	@echo "  make test-gcc     Run tests with gcc only"
	@echo "  make test-clang   Run tests with clang only"
	@echo "  make test-{gcc,clang,all}-O2     Same, but compile generated C at -O2"
	@echo "  make test-{gcc,clang,all}-len16  Same, but with --len-repr 16 (16-bit slice lens)"
	@echo "  make test-native  Run tests through the native backend and its linker (Linux x86-64)"
	@echo "  make test-native-cc  Same, with cc linking the native objects"
	@echo "  make test-debug   Run the native -g programs under gdb (needs gdb with Python)"
	@echo "  make test-native-len16  The native suite with --len-repr 16"
	@echo "  make test-dos     Run the runtime tests as 32-bit DOS programs (needs DJGPP, dosbox)"
	@echo "  make test-wine    Run tests as Windows programs under Wine (needs mingw-w64, wine)"
	@echo "  make test-x86asm  Check the native backend's instruction encoder against GNU as"
	@echo "  make test-lsp     Run the LSP server wire tests (needs python3)"
	@echo "  make test-repl    Run the interactive session's tests (needs python3)"
	@echo "  make test-vscode  Run the VSCode extension smoke test (needs node)"
	@echo "  make asan         Build fcc with ASan/UBSan into $(BUILD_DIR)-asan"
	@echo "  make test-asan    Run the gcc suite, LSP and session tests against that build"
	@echo "  ... FILTER=regex               Run only tests whose category/name matches"


.PHONY: all dev clean install uninstall install-vscode uninstall-vscode \
        check check-full check-ascii check-warnings check-keywords check-examples \
        test-lsp test-repl test-vscode asan test-asan test-all-len16 \
        test-gcc test-clang test-gcc-O2 test-clang-O2 test-native test-native-cc test-debug test-x86asm test-wine test-dos \
        test-gcc-len16 test-clang-len16 test-native-len16 \
        test-all test-all-O2 help print-bin
