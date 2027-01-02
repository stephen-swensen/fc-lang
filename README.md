# FC

FC is a systems and embedded programming language that transpiles to C11. Its syntax and feature set are drawn from the ML family — lexical scoping, option types, tuples, tagged unions, pattern matching, structural equality, type inference, generics, and first-class functions — but deliberately pared to fit C's low-level execution model: manual memory management, unrestricted side effects, zero runtime, and no garbage collector or borrow checker. C is the grounding constraint, not a foundation to escape. Where that model carries footguns, FC smooths the sharpest ones — bounds-checked access, defined integer arithmetic, deterministic left-to-right evaluation, fat-pointer strings — keeping ML's ergonomics while staying close to the machine. The development loop is quick too. On Linux x86-64, `fcc --native` skips the C compile: it writes x86-64 machine code and links the executable itself, and consults `cc` only for what the headers of `extern` declarations define. Those answers are cached, and with the cache filled [wolf-fc](https://github.com/stephen-swensen/wolf-fc) builds in about 0.15 s, against about 2.5 s through a C compiler at `-O0`. Release builds and other targets still go through C. The language server, `fcc --lsp`, comes with a VS Code extension and is fairly robust on Linux. It runs the compiler's own front end, so the editor reports the same errors as the command line.

https://fc-lang.dev

## Development Transparency

FC was developed with heavy AI assistance — primarily **Anthropic's Claude Opus 4.5+** driven through **[Claude Code](https://claude.com/claude-code)**. The human author (Stephen Swensen) designed the language, authored the specification, set architectural direction, reviewed every change, drove design decisions, and took responsibility for correctness, style, and the licensing posture. The AI generated the bulk of the C compiler implementation, standard library, test suite, and specification prose under that direction.

This is disclosed up front because FC is also intended as a demonstration of what a well-directed human/AI collaboration can produce on a non-trivial language-design and compiler-construction task, and because readers evaluating the compiler — or considering FC as a reference for their own language work — deserve to know how it was built.

## Key Features

- **C11 target** — generates self-contained C11 plus a few GNU extensions (statement expressions, `__attribute__`, `__builtin_*`) for GCC and Clang; the runtime dependency is a handful of libc functions (allocation, `mem*`, `strlen`, `snprintf`, and `fprintf`/`abort` for runtime failures)
- **Indentation-based syntax** — offside rule, spaces only
- **Type inference** — directional (bottom-up, inside-out), no global unification
- **Monomorphized generics** — zero runtime cost, including const parameters (`wide<256>`) that parameterize layout
- **Manual memory management** — follows C's philosophy; escape analysis rejects stack memory kept past its function or loop iteration, through calls too, but it does not see into `extern` functions, recursive calls, or calls of a function value that could be any function, and use after free, double frees and data races are the programmer's to avoid, as in C
- **No null** — option types (`T?`) replace nullable values, and result types (`T!`) carry errors that can't be silently discarded
- **Expressions everywhere** — `if`, `match`, and `loop` produce values; `match` is exhaustive
- **Defined behavior by default** — bounds checks, wrapping signed overflow, masked shifts, left-to-right evaluation, with `unguarded`/`checked` to opt out or in per region
- **Real C interop** — `extern` functions, structs, unions, and constants bound to actual headers, plus variadics and opaque handles
- **Fast development loop** — `fcc --native` compiles straight to x86-64 machine code and links the executable itself, in a fraction of a second (Linux x86-64), with `fcc --interactive` sessions built on it, and with `-g` source-level debugging in gdb and VS Code
- **Batteries and tooling** — ten stdlib modules, an in-process language server (`fcc --lsp`) with a VSCode extension that is fairly robust on Linux and debugs programs on it, and opt-in FC-level backtraces

See [FEATURES.md](FEATURES.md) for the complete inventory.

## Status

FC is at version 1.0.0-rc.13. The compiler implements the features in the language specification and has robust test coverage, passing with gcc and clang on Linux, gcc on Windows (MSYS2/UCRT64) and clang on macOS. Breaking changes are still possible during the release-candidate phase as the surface settles.

Beyond the test suite, a few real programs exercise the language and stdlib in practice. The largest is **[wolf-fc](https://github.com/stephen-swensen/wolf-fc)**, a ~20,000-line port of id Software's *Wolfenstein 3D* written in FC. It uses a game loop, SDL bindings via `extern`, manual `alloc`/`free` with `defer`, modules and namespaces, structs and unions, slices, options, string interpolation, closures, and six of the ten stdlib modules (`io`, `sys`, `math`, `random`, `text`, `memory`). It runs on Linux and Windows.

Smaller programs in [`demos/`](demos/) round out the surface:

- **`fasteroids`** (~1300 lines) — vector-style Asteroids clone, SDL2.
- **`face-invaders`** (~1500 lines) — Space Invaders clone, SDL2.
- **`fuzzel-fobble`** (~4300 lines) — Puzzle Bobble clone, on **SDL2 or
  raylib** from one set of sources: `--flag backend=sdl2|raylib` picks which
  of two 300-line backend files defines the `gfx` module, and the other 3700
  lines — rules, art, sound — are shared byte for byte.
  [Its README](demos/fuzzel-fobble/README.md) covers the layering and tallies
  what each library costs and buys.
- **`fibbles`** (~670 lines) — Snake/Nibbles clone, SDL2 graphics + audio.
- **`fing`** (~160 lines) — `ping` clone, uses `std::net` (raw ICMP).
- **`furl`** (~240 lines) — `curl`-style HTTP client, uses `std::net` (TCP).
- **`fario`** (~4200 lines) — NES-style platformer with original levels,
  sprites and music, raylib.
- **`foregon-frail`** (~2300 lines) and **`foregon-deluxe`** (~3600 lines) —
  two Oregon Trail remakes, raylib: one on the 1978 teletype rules, one in the
  style of the early-90s versions.
- **`flasma`** (~280 lines) — VGA plasma for DOS with no C file: port I/O and
  `int 10h` through `asm`, the VGA and timer registers as bit-layout structs,
  BIOS memory through `volatile_load`, and a BMP screenshot through
  `packed struct`.
- **`fanout`** (~150 lines) and **`fpost`** (~180 lines) — threads sharing
  memory through atomics: a parallel Mandelbrot renderer that claims work
  with `atomic_fetch_add`, and a lock-free multi-producer mailbox built on
  `atomic_compare_exchange` and `atomic_exchange`.
- **`fq`** (~2100 lines) — `jq`-style JSON query tool: a parser and evaluator
  for the filter language, on `std::data`, `std::text` and an arena from
  `std::memory`. [What it turned up](demos/fq/FRICTION.md) about FC is listed
  beside it.
- **`fello`** (5 lines) — hello world, kept as a measuring stick.

`fing` and `furl` cover `std::net`, and `fanout` and `fpost` cover
`std::thread`, neither of which wolf-fc uses.

`fello` is there to answer "what does an FC binary cost before you've written
any program?" — [`demos/fello/stats.txt`](demos/fello/stats.txt) measures its
`-O2` build on disk and in memory against hello world as a C programmer would
actually write it (`printf`), against the same libc call FC makes (`fwrite`),
and against an empty `main`. Stripped, `fello` and both C versions are the same
size, 136 bytes more than the empty `main`, and their PSS and private dirty
agree to within one 4 KB page. What FC adds to the `printf` version is 176 bytes
of `.text`, the wrapper that turns `argv` into the `str[]` that `main` takes,
and 29 bytes of `.rodata`. There is no FC runtime to link.

**[euler-fc](https://github.com/stephen-swensen/euler-fc)** picks up the stdlib module no demo reaches, `std::wideint` — Project Euler problems solved in FC, using its const-generic `uwide<'n>` big integers. It is also the one FC codebase written **100% by hand, with no AI assistance**. Given that the specification and compiler were developed with heavy AI involvement, solving real problems in the language unaided is the deliberate counterweight — and the honest read on whether FC is actually pleasant for a human to write.

## Building

Requires GCC or Clang (the compiler is C11; the tests compile its output with both).

```sh
make              # build the fcc compiler (release, -O2)
make dev          # clean rebuild at -O0 for clearer diagnostics during development
make clean        # remove build artifacts
```

This produces the `fcc` binary at `./build/<os>/fcc` (where `<os>` is `linux`, `windows`, or `macos`; `fcc.exe` on Windows). `make print-bin` echoes the path for scripts.

`make` defaults to `-O2`; override with `OPT=` (e.g. `make OPT=-O0` or `make OPT="-O0 -fsanitize=address,undefined"`). `make clean` is required when switching `OPT` values since Make doesn't track CFLAGS changes. Builds use every core; pass `-j` to choose the number of jobs (`make -j1` for one at a time).

## Installing

`fcc` follows the GNU coding-standards install conventions:

```sh
sudo make install                       # installs to /usr/local by default
make install PREFIX=$HOME/.local        # user-local install (no sudo)
make uninstall                          # remove
make install-vscode                     # the VS Code extension (Linux only, no sudo)
```

The default install layout (with `PREFIX=/usr/local`):

```
/usr/local/bin/fcc                      # the compiler
/usr/local/share/fcc/stdlib/*.fc        # the standard library
```

`PREFIX`, `DESTDIR`, `bindir`, and `datadir` are all overridable per the GNU conventions, so distro/package builds (`PREFIX=/usr DESTDIR=/build/staging make install`) work out of the box.

The language server (`fcc --lsp`) looks for the standard library under `$datadir/fcc/stdlib`, a path compiled into `fcc` (the `FCC_STDLIB_DIR` environment variable overrides it). `make install` with a different `PREFIX` or `datadir` from the build rebuilds the two objects that embed it, so the installed binary always points at the installed stdlib.

> **Caveat:** until `fcc` grows automatic stdlib path resolution, you currently need to pass stdlib files explicitly on the command line (e.g. `fcc your-program.fc /usr/local/share/fcc/stdlib/*.fc -o your-program.c`). Without `-o`, the output is named after the first input.

## Usage

After `make install`, `fcc` is on `$PATH`:

```sh
fcc input.fc                # compile to input.c
fcc input.fc -o output.c    # compile to a specific output file
fcc --version               # or -V — print version and build info
fcc --help                  # or -h — list every option
```

The compiler transpiles `.fc` source to a `.c` file. To build and run a program that uses the standard library:

```sh
fcc hello.fc /usr/local/share/fcc/stdlib/*.fc -o hello.c
cc -std=c11 -o hello hello.c -lm
./hello
```

`-lm` is for `std::math`. A program that imports nothing from `std::` needs neither the stdlib files nor `-lm`.

From the source tree before installing, run the just-built binary with `$(make -s print-bin) input.fc`, or use `./run.sh` to compile and execute in one shot (see Quick Run below).

### Version output

`fcc --version` (and the short form `fcc -V`) prints three lines: a SemVer-prefixed identifier with the commit hash and commit date, the auto-detected target triple, and the build environment.

```
fcc 1.0.0-rc.13 (abcdef012345 26.05.03)
Target: linux x86_64 gnu
Built: 2026-05-03 with -O2 (cc 13.3.0)
```

The `1.0.0-rc.13` prefix is hand-maintained in the `VERSION` file at the repo root. Everything in the parentheses is derived at build time from `git`: a 12-character commit hash, the commit date in UTC `yy.mm.dd` form, and a `-dirty` suffix when the working tree has uncommitted changes (the resulting binary is intentionally not commit-stable in that case). Outside a git checkout (tarball builds) the parenthetical falls back to `(nogit unknown)`.

## Quick Run

`run.sh` compiles an FC file, links it with the standard library, runs the binary, and prints the exit code:

```sh
./run.sh hello.fc                       # compile + run
./run.sh --flag debug hello.fc          # compile with a flag enabled
./run.sh main.fc lib.fc                 # compile multiple files together
```

## Debugging

On Linux x86-64, `fcc --native -g` builds a program for a debugger. gdb then shows FC source lines, FC names for functions and variables, each variable in its scope, and values as FC writes them (`"text"`, `{1, 2, 3}`, `some(5)`, `shape.circle(1.5)`):

```sh
fcc --native -g main.fc stdlib/*.fc -o app
gdb -iex 'add-auto-load-safe-path .' ./app
```

The `add-auto-load-safe-path` lets gdb load the pretty-printers the program carries (or put it in `~/.gdbinit`). In VS Code, F5 in an FC file builds its program (the one the language server analyzes the file in) this way and debugs it with gdb, through the C/C++ extension: see [editors/vscode/README.md](editors/vscode/README.md).

## Testing

```sh
make check                          # quick: source checks, the suite with gcc and --native, the debugger, language server and session tests
make check-full                     # what CI runs: adds clang and 16-bit slice lengths
make test-gcc                       # the suite with gcc only (also test-clang)
make test-gcc FILTER=closures       # only tests whose category/name matches a pattern
```

The test scripts need bash 4 or later; on macOS, which ships bash 3.2, `brew install bash`. Tests live in `tests/cases/`, one subdirectory per category. [CONTRIBUTING.md](CONTRIBUTING.md) describes the test layout, every test marker, and the other test targets (`-O2`, 16-bit slice lengths, the language server).

## Repository Layout

- **`src/`** — The compiler, written in C11. Pipeline: lexer → parser → pass1 (declaration collection) → pass2 (type checking) → monomorphization → codegen (C11 emission). [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) explains how it fits together.
- **`stdlib/`** — Standard library modules (`std::io`, `std::sys`, etc.), written in FC.
- **`spec/`** — The language specification (`fc-spec.html`, best viewed in a browser), `examples.fc` (a runnable tour of the language), open work in `TODO.md`, and design records. `spec/hist/` holds historical notes.
- **`tests/`** — The compiler test suite (`tests/cases/`), and the tests for the language server (`lsp/`), interactive session (`repl/`), debug information (`debug/`), native linker (`link/`), DOS target (`dos/`) and VS Code extension (`vscode/`).
- **`tools/`** — Scripts for working on the compiler: consistency checks, a watchdog for long test runs, source migrations.
- **`docs/`** — [`ARCHITECTURE.md`](docs/ARCHITECTURE.md), the compiler's internals.
- **`editors/`** — The VSCode extension and a Vim syntax file.
- **`demos/`** — Example programs and games written in FC.
- **[`FEATURES.md`](FEATURES.md)** — Complete inventory of language and tooling features.
- **[`CONTRIBUTING.md`](CONTRIBUTING.md)** — How to build, test and change the compiler.

## License

BSD 2-Clause. See [LICENSE](LICENSE).
