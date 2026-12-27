# TODO

Open items for the FC compiler and specification. Finished work, including the full
history behind the follow-ups below, is in `spec/hist/archived-todos.md`.

---

## Slice length representation: follow-ups

`--len-repr` itself is done (spec §Length representation). Full record in the archive's
slice length representation entry.

**As-if narrowing of range-form `for` counters.** `for i in 0..s.len` binds a
user-visible `i64` and emits an `int64_t` counter, the main remaining 64-bit cost in
idiomatic loops on 16-bit targets (element-form counters already run at `fc_len_t`).
Semantics are deterministic, so the emitter may narrow the counter whenever all uses
provably fit (endpoints bounded by a stored len or by narrow constants) — pure as-if,
no spec change (§Length representation already grants the latitude). Do it only after
real gcc-ia16/djgpp measurements show it matters, and check first what the C optimizer
already recovers (see the guard-elision note below).

**An `unguarded` treatment for the `size_t` narrowing check.** Where the emitted C
narrows an `i64` length or size to `size_t` (`malloc`, `memcpy` and the like), it goes
through `fc_to_size`, which aborts if the value does not fit; today no marker or C flag
removes it (spec §Length representation). We might want `unguarded` to drop it on a hot
path, leaving a plain C cast. Open points: it would be a new guard in the set §Unguarded
blocks lists as exactly four, and the §Length representation text would change with it;
a truncated allocation size under-allocates, so the failure is memory corruption; some
uses sit in generated helpers (`fc_alloc_n`, slice equality) that a lexical marker does
not reach; and the redundant-marker rule has to say which constructs count as governed.
The upper test already folds away on 64-bit hosts, so first measure what it costs on a
32-bit or smaller target after the C optimizer.

**The freestanding profile for GCC-toolchain targets.** The dependency half of small-target
support: what the emitted C assumes about its runtime (stdio-printing guards, malloc,
snprintf, …) and how each assumption becomes a hook or a compile-error gate. Planned in
**`spec/freestanding.md`** — eight items (`fc_trap` keystone → allocator hook →
float/atomics/backtraces gates → freestanding interpolation formatter → stdlib layering
→ `--profile <name>` bundles that imply a `--len-repr`, gcc `-O2`-style; `--len-repr`
stays the single primitive knob). Per-target needs and ordering live there.

## Portability gaps

**`spec/portability-gaps.md`** - settled: C integer types that FC's do not match
behind a pointer are bound as `any*`, with `#if` for the size of `long`. What
would reopen the question of C's integer types in FC is there.

From the DOS runs, on the tooling side: `stdlib/sys_time_sleep` hangs
DOSBox in some full sessions and never alone, so `tests/dos/expected_failures.txt`
does not run it; the cause is not known. Tests that assume 64-bit sizes or
8-byte alignment are expected failures there rather than written for both.

## Not doing: as-if elision of provably-dead bounds guards

Tried and reverted: a pass2 value-range analysis that omitted bounds guards it could
prove never fire. On wolf-fc (the Wolfenstein 3D port,
https://github.com/stephen-swensen/wolf-fc, FC's largest program), gcc and clang value-range propagation already removed about
98% of the same guards (four enum-indexed table accesses were left for pass2), and the
gcc -O3 build got slower. A wrongly elided guard is a silent out-of-bounds, so ~800 lines
of interval analysis for four guards is a poor trade. Reopen only against a measurement
on a C compiler without range propagation (Watcom/Borland class). Full record in the
archive's entry on as-if elision of provably-dead bounds guards.

## Guarded-access emission shape

A codegen-only change found by the guard-elision experiment, with no analysis and no
soundness exposure. The guarded index access copies the whole slice header into a
temporary — `T _s = obj; int64_t _i = idx; if (…) fc_oob(…); _s.ptr + _i` — even when
`obj` and `idx` are pure (a local, a parameter, a field path, a literal). Clang does not
see through that copy in wolf-fc's per-column raycaster loop (`bd_*[k]`): the direct form
was worth 0.198 → 0.148 ms per frame at -O3. Try: when both operands are pure
(`expr_has_side_effects` false), check against `obj.len` and index `obj.ptr[idx]` (or the
fixed-array field / literal backing array directly) with no header copy, keeping the
guard. Keep it only if it wins or holds on *both* gcc and clang: the direct
fixed-array-field form measured 2–5% slower on gcc -O2/-O3 in the OPL2 emulator
(`c->op_stage[i]`-style accesses; mechanism not pinned), so measure that path
specifically (`wolf-fc --test audiobench:30`, interleaved old/new runs, equal N — the
song gets denser with N). Byte-identical C is not the oracle here; wolf-fc's golden suite
(`make check` there) plus the perf numbers are.

## Const generics: follow-ups

Const generics and `static_assert` are done (spec §Const Parameters). Full record in the
archive's const generics entry.

- **Struct literals for const-param structs.** `wide { limbs = ... }` cannot infer `'n`
  from a slice-typed field value, so construction goes through `default(wide<N>)` plus
  mutation, or `<'n>` companion constructors (the std::wideint pattern). That covers
  every const-param struct: `default(T)` is total, and `'n` already infers from a *typed*
  field value (a `w: wide<'n>` field unifies against the value's type). Only the shape
  where `'n` appears solely in size slots lacks a literal spelling. Explicit type args on
  struct literals (`wide<128> { … }`) are rejected (`spec/hist/bugs-2026-07-21.md` §7.3).
  Both ways to add a literal later — inferring `'n` from array-literal field values, or
  admitting explicit args — are additive: each occupies today-error space ("could not
  infer type variable 'n" / the §7.3 rejection), and the parser already claims
  `name<…> { }` in order to reject it (`struct_lit_typearg_scan`), so re-admitting the
  explicit form flips a claimed parse rather than adding grammar ambiguity.
- **LSP hover for const params.** Hover shows `wide<256>` via `type_name`, but `'n`
  hovers as `i32`; there are no dedicated const-param hover docs.

## std::wideint: follow-ups

std::wideint is done as the const-generic `uwide<'n>`/`iwide<'n>` (spec §std::wideint).
Full record in the archive's std::wideint entry.

- **Cross-width conversions**: widening (`uwide<128>`→`uwide<256>`), truncating, and
  signed↔unsigned reinterpretation at the same width. Today the only cross-width paths
  are `mul_wide` or a heap round-trip through `to_hex`/`parse_hex`. With const generics
  each can be written once: a generic widen from `uwide<'m>` to `uwide<'n>` needs `'n`
  inferred from the call context or named explicitly (`uwide<256>.widen_from(a)`).
- **Division core**: `limbs_divmod` (`stdlib/wideint.fc`) is binary long division,
  O(bits) iterations — correct and simple. A Knuth-D core could replace it without
  touching any caller if wide division ever becomes hot.

## std::sys clocks: follow-ups

The clocks are `time_ms`/`time_ns` (wall) and `monotonic_ms`/`monotonic_ns`, each an
`i64` (spec §std::sys). These replace the seconds + nanoseconds type once planned:
`time_ms` covers the range that `time_ns` lacks outside 1677–2262, a C `timespec` is an
`extern struct` the program declares itself, and file timestamps can be an `i64` of
nanoseconds as well.

- **Precise wall clock on Windows**: `GetSystemTimeAsFileTime` updates only every
  1–15.6 ms, so `time_ns` there is no finer than `time_ms`. `GetSystemTimePreciseAsFileTime`
  (Windows 8+) is under a microsecond, but MinGW declares it only for
  `_WIN32_WINNT >= 0x0602`.

## Enums: follow-ups

Enums are done (spec §Enums). Full record in the archive's enum declarations entry.

- **Reflection-lite**: `enum_name(e)` (a static name table, paid for only when used —
  the `error_name` design) and variant iteration; wanted for logging and CLI/config
  parsing.
- **`extern enum` verification**: an FC-side redeclaration of a C enum with emitted
  `_Static_assert`s against the C header's values. Until then, C-owned sets stay
  extern-constant modules.

Bit flags stay integers by design (a flag combination is outside any closed set).
Bit-precise register fields are bit-layout structs (spec §Bit-layout structs), not enums.

---

## Concurrency — follow-ups

The atomics (loads, stores and the four read-modify-writes, on integer, `bool`, enum,
bit-layout and pointer cells) and `std::thread` (spawn/join, parallel, mutex, condition variable) are
in the spec. Left out, each to be added when a program needs it:

- **Bitwise RMWs** (`fetch_and`/`fetch_or`/`fetch_xor`) — a pending-events bit mask that
  producers set and a consumer drains is the common case; a compare-exchange loop does it
  today, at the cost of retries under contention.
- **Weak compare-exchange** — may fail spuriously, which saves an inner loop on LL/SC targets
  (ARM, RISC-V) inside a retry loop. Its result could no longer be judged by comparing with
  `expected`, so it would need a different return shape; measure first.
- **Memory reclamation for lock-free structures** — popping one heap node from a shared list
  needs hazard pointers or epochs, which in turn want sequentially consistent fences. FC
  programs use index pools with tagged heads, or take whole lists by exchange, instead.
- **Thread results through `join`** — `spawn` takes `('a) -> void`, and results come back
  through a pointer in the argument, or through the variables a `parallel` body captures.
  Returning a value through `join` needs the handle to carry the result type; one for
  a `void` thread is then an instance like any other.
- **Timed waits, thread-local storage** — neither has had a use yet.

## To consider: interfaces, satisfied implicitly

Not decided, and not designed. An interface would name a set of functions, and a struct would
satisfy it by having them, with nothing declared on the struct, as in Go. The check would be
made where a value is passed to something that names the interface.

`allocator` is an interface written by hand, and shows what the feature would replace: a
struct of functions, a context as `any*`, a cast back at the top of each function, a constant
table, and an `as_allocator(x)` function on each of `arena`, `pool` and
`tracking` to pair the two. The call could take `&a` and build the pair itself.

This would reverse a decision. The spec says FC has none and why a closed union serves instead
(§Unions instead of subtypes), and `spec/generics-constraint-model.md` argues that generics
need none. Both reasons hold for closed sets and for constraints; allocators are an open set
chosen at run time, which neither covers. One case may not be enough: look for a second one
in real programs before building it.

To settle:
- What counts as having a function. FC has no methods; the natural reading is a function of
  the type's companion module whose first parameter is a pointer to the type.
- Whether the conversion at a call is explicit enough. It makes a two-word value and points it
  at the argument, which must outlive it, so escape analysis has to follow it.
- Whether an interface is a type for values, with a call through a table, or also a constraint
  on a type variable, resolved at instantiation with no table. They are separate features.
- Optional functions, which `resize` in `allocator_ops` is.
- `private` functions: an allocator's `request` and `release` are private to its module today.
- The zero value. `allocator`'s is the heap, which a general interface would not have.
- Errors: a mismatch is found at the call and should name the missing function and the
  signature it needs.

## Not doing: `void` as an ordinary type

`void` stays the absence of a value, not a type with one value as in ML, Rust and Swift
(`()`) and Zig (`void`). That type would remove the rules `void` has of its own (a bare `ok`,
no `let` of a void call, no void field or parameter), and generic code that unwraps a value
and passes it on would work for `void`. Today `ok(f())`, `| ok(v) -> ok(v)` and
`let v = f()?` followed by `ok(v)` are errors in an instance where the value is void. Against
it:

- C has no type of size 0, so a void field, parameter or element would either be left out,
  with rules for `&x`, `size_of` and slices of it, or take a byte nobody asked for.
- `('a) -> 'b` with a void `'a` would take one argument, and differ from `() -> 'b`.
- `let x = f()` where `f` returns nothing is usually a mistake, and would be accepted.
- Little asks for it: a result can be returned whole, and `defer` runs code after a call
  whose value is passed on.

Accepting `ok(_)` on a `void!` outside generic code is not planned either. It is an error for
the reason `ignore x` on a void `x` is: a mark that does nothing is an error where the
compiler can see that it does nothing, and a generic body cannot.

Nor is `()` as a shorter `void()`. In F#, ML and Rust it is the one value of the unit type, so
it would suggest that `let x = ()` and `ok(())` work. It stays a syntax error, which keeps the
spelling free for that value if this is ever reopened.

Reopen this for a library function that has to unwrap and rewrap an `'a` and is wanted with
`void`. Thread results through `join` (§Concurrency) may be one, if the thread stores
`ok(f(arg))`; a function that returns `'a!` itself needs no rewrapping, so try that first.

## Not doing: more escape analysis

The analysis stays within one function, with no lifetimes to write and nothing followed
across a call. These leave a dangling pointer and are accepted:

- A local's address stored through a parameter, or any pointer of unknown provenance:
  `h.p = &c` where `h` is a `holder*` parameter. Rejecting it would be a small change to
  `check_assign`, and a trial (2026-12-27) rejected nothing in the tests, the stdlib, the
  demos, wolf-fc, doom-fc or euler-fc. It would forbid linking a stack node into a caller's
  list and unlinking it before returning.
- A call that returns its argument, or part of it: `text.trim("  item %d{n}  ")` returned.
- A call that keeps its argument: `array_list.add(xs, "n=%d{i}")` in a loop, where every
  element ends up as the last string, since the loop reuses one buffer. Keeping the string
  takes `alloc("n=%d{i}")!`.
- A store through a pointer to a local (`let q = &h`, then `q.p = &x`), then returning `h`.

Reopen this if such a bug costs real time in a program. The first is the cheapest to close.
The two about calls could be closed without annotations, by inferring for each function
which arguments its result may point into and which it stores.

## To consider: operators as functions

Not decided. `(==)` as a value, as in F#, with its type written as a generic function's is:
`(==)<i32>`, or some better spelling. `hash<i32>` and `compare<i32>` are values already.

## Diagnostics: known cascades and gaps

Pre-existing, found while working on other things (2026-09-30). Each is one mistake that
gets more than one error, or an error that reads worse than it should. None miscompiles.

- **A failed `?` check cascades into callers.** In
  `let g = (n: i32) -> let m = next(n)? in m`, `?` needs `g` to return a result, and that
  error is right, but `g`'s return type stays `i32`, so a caller's
  `match g(3) with | ok(v) -> v | err(c) -> 0` adds three more: "ok pattern on non-result
  type i32", "err pattern on non-result type i32" and "non-exhaustive match". The gap is
  that `check_propagations` (`pass2.c`) reports without poisoning the return type. (A
  rejected `ok`/`err` pattern already binds its inner names as poison, so `v` raises no
  "undefined name".)
- **`(pt!) p` gets a generic syntax error.** Since parentheses holding a name under `!` or
  `?` are always an expression (§Casting), `(pt!) p`, meant as a cast to a result type,
  reports "expected a newline or ';' between statements, got identifier" at `p`. A message
  that says no cast targets a result or option type would name the actual mistake.

---

## Deeply nested expressions: clang's bracket limit

fcc reports an expression nested too deeply for its own stack (at the default 8 MB, about
ten thousand levels, and a thousand with `--native`), where a long chain such as
`a + b + c + ...` nests one level per operator. clang rejects the C backend's output for
chains of about 130 terms (found 2026-11-29). Each binary operator is emitted in its own
parentheses, so a left-nested chain past about 128 operators exceeds clang's default
bracket depth ("bracket nesting level exceeded maximum of 256"; `-fbracket-depth=N` raises
it). gcc has no such limit. This is the lowest of the limits and the one generated code
reaches first. The fix is in the emitted shape: fewer levels per operator (signed
arithmetic goes through casts to unsigned, so each operator now adds several), or a long
chain split into temporaries.

---

## Direct hardware access — follow-ups

`volatile_load`/`volatile_store`, `asm`, `packed struct` and bit-layout structs
(`struct t of R` with `at` positions) are in the spec. Left out of the first version, each
to be added when a program needs it:

- **asm opt-outs** — every `asm` is volatile and clobbers memory and flags. Rust's `pure`,
  `nomem` and `readonly` would let the optimizer move or drop one; measure a program that
  pays for the barrier first.
- **asm forms** — `asm goto`, file-scope asm, named operands (`%[x]`), and an `interrupt`
  function attribute (ISR prologues). Today a toolchain's ISR wrapper takes an FC function
  (djgpp's `_go32_dpmi_allocate_iret_wrapper`).
- **Enum fields in bit-layout structs** — left out because an enum field would make some bit
  patterns invalid, which breaks `bit_cast`'s totality; reachable later through `enum_of`
  on read.
- **Volatile pointees** — floats, pointers and ordinary structs are rejected, as for the
  atomics. A volatile struct copy has no defined access width, so it should stay out; a
  pointer pointee (a DMA descriptor's next field) may be worth adding.
- **Normative struct layout** — ordinary structs still inherit C's field order and padding;
  whether the spec should state them normatively is open.
---

## `fcc` command line: `--emit` for the output kind

A proposal, deferred 2026-10-29 with the command line left as it is. `-o` always names what
the invocation writes, but `--native` both picks the backend and moves the build's end
point: `fcc x.fc -o out` writes C source, `fcc --native x.fc -o out` a linked executable,
and `--native -c` an object file. `-c` (cc's "don't link", POSIX `c99`/`c17`) arrived with
fcc's own linker (71688ec3), when `--native` stopped writing only a `.o`; it is rejected
without `--native`.

Precedents: gcc/clang stop a pipeline early (`-E`/`-S`/`-c`), which doesn't fit, since
fcc's C and native outputs are two routes, not stages of one; rustc keeps the code
generator (`-Zcodegen-backend`) apart from the output kind (`--emit`), as Zig does
(`-fno-llvm` vs `build-exe`/`build-obj`, `-ofmt=c`); Odin has `-build-mode:exe|obj`; V
infers C output from the `-o` extension (too implicit).

The proposal keeps `--native` as the backend choice, since a future fcc might run `cc` on
its C to make an executable and `--emit exe` must not hide which generator runs, and
adds `--emit c|obj|exe` for the output kind, which `-o` then always names:

| | `--emit c` | `--emit obj` | `--emit exe` |
|---|---|---|---|
| C backend | **default**, `x.c` | error for now: fcc doesn't run a C compiler | error for now |
| `--native` | error: the native backend writes no C | `x.o` | **default**, `x` |

- Each backend's default is the furthest artifact fcc makes without an outside tool, so
  every command line accepted today keeps its meaning, and the two cells that would drive
  `cc` can be filled later without changing any of them.
- `-c` stays as the short form of `--emit obj`, like `-h`/`--help` and `-V`/`--version`;
  `-c` with a different `--emit` is an error.
- `-l`, `-L` and `.o`/`.a`/`.so` inputs belong to `--emit exe` whatever the backend;
  `-I` stays native-only until `cc` is driven, when it would be passed on as well.
- The spec's §Outputs table (today's three outputs, plus the invocations that write
  nothing) would become the grid above, and §Options would gain `--emit`.

Touches `src/args.c`, `src/main.c` (usage), `tests/run_tests.sh`,
`tests/run_link_tests.sh`, `Makefile`, `CONTRIBUTING.md` and `docs/ARCHITECTURE.md`;
wolf-fc's command lines and docs stay as they are.

---

## `fcc` command line: a dependency file for make

Proposed 2026-12-04 with `#embed`, which made the gap wider; not built. A build tool
that rebuilds from timestamps can't see what a compile reads: the `.fc` inputs a
response file lists (through globs and nested `@`s, which make can't expand), the
response files themselves, and every file an `#embed` names. wolf-fc's Makefile keeps
its source list by hand beside `lsp.rsp` for this reason, and the demos' `run.sh`
rebuild every time.

The usual answer is the compiler writing a make-syntax depfile, which Ninja also
reads: gcc/clang `-MD -MF out.d`, rustc `--emit=dep-info` (whose list includes
`include_bytes!` files). For fcc, something like `--deps out.d`, writing
`out.c: a.rsp a.fc b.fc music/title.mid`, with the target being `-o`'s value. A changed
`--flag` is not a file and stays the build's business (wolf-fc's `FCC_FLAGS_STAMP`
pattern). Small: the inputs are known after `args_expand`, the embedded paths in the
lexer.

---

## Debugging (`fcc --native -g`): follow-ups

Built 2026-12-07 (spec §Native backend, *Debugging*; design in `docs/ARCHITECTURE.md` →
"Native backend"). Open items, none blocking:

- **Watch expressions are C's.** gdb evaluates `xs[2]` on a slice as C would on a
  struct (an error); it takes `xs.ptr[2]`. gdb's Python can add convenience functions
  (`$at(xs, 2)`) but not FC syntax; an FC expression evaluator would be the debugger's
  own work, as Rust's and Zig's are in lldb/gdb.
- **Other debuggers and hosts.** The DWARF is plain (v3, C language), so lldb reads the
  types and scopes, but the pretty-printers are gdb's Python. macOS and Windows have no
  native backend; there, debugging means the C build (`cc -g`), which steps the emitted
  C. `#line` directives in the emitted C would make it step FC lines instead: discussed,
  not built.
- **VS Code with no folder open.** The build is a task (`fc: build <program>`, the
  gdb session's `preLaunchTask`, which VS Code reruns on restart), and a task needs a
  workspace folder; with none, the extension builds before starting gdb, and the
  restart button reruns the last build.
- **Optimized `-g`.** `-g` keeps locals in memory; describing register-allocated locals
  (location lists over the ranges where a register holds them) would let `-g` cost
  nothing.

---

## Interactive session (`fcc --interactive`): follow-ups

Built 2026-11-03 (spec §Interactive sessions; design in `docs/ARCHITECTURE.md` →
"Interactive session"). Open items, none blocking:

- **VS Code: send a file.** Shift+Enter sends a selection, or the item at the cursor
  (`editors/vscode/extension.js`). A "send file" command (`#load "x.fc"`, entering a
  file under the file rules) would let a selection use what the file declares further
  down, which a selection on its own cannot, since a session is strictly in order.
- **`defer` at the prompt.** Rejected for now. The recommended meaning, should it be
  wanted: run at the end of the session, in reverse order, as `main`'s defers run when
  it returns (Ctrl+D and `return` run them; an exit or a kill skips them). Allowing it
  later breaks nothing.
- **Scripts that end.** An `.fcx` run as a program (its `#!` line) from a terminal lands
  at the prompt when it finishes. fsi and python run a file argument and exit, with a flag to stay
  (`fsi --use:`, `python -i`); a flag here would give the same.
- **`err(...)` shown by name.** A session shows a declared error code as a number; the
  descriptor could carry the error-code names, as `error_name` does.
- **History across sessions.** Kept in memory only; a history file is the usual next
  step.
- **Library inputs.** Only shared libraries load into a session (`-l`, `.so`); a `.o` or
  `.a` would need the in-memory linker to take archive members. The same would give a
  session `atexit` and `at_quick_exit`, which glibc keeps in `libc_nonshared.a`, not in
  `libc.so.6`.
- **Cost per statement.** About 1 ms (a fork per statement, and the C environment
  rebuilt from every declaration for each unit); 3000 statements take 4 s. Fine at a
  prompt; a cache of the C environment across units is the obvious saving if long
  scripts matter.

---

## Editor / LSP server (`fcc --lsp`)

The server's architecture is described in `docs/ARCHITECTURE.md` → "Language server";
this section is the open-item backlog. None of these block release.

- **Completion ignores source order inside a function.** `complete_scope` (`src/lsp.c`)
  offers the enclosing module's members and imports, the enclosing function's locals, file
  imports and top-level names. Inside a function body, `harvest_expr` collects every local
  regardless of source order, so a `let` declared textually *after* the cursor is still
  offered. A line filter on the harvest closes it. Low value (a name you're about to type
  showing up a few lines early is mild).
- **Harvested names hide an import's completion kind.** The same harvest also collects
  every name the function body *references*, and `complete_scope` adds those as
  Variables before the imports are offered; the name set keeps the first entry, so an
  imported function the body already calls completes as a Variable rather than a
  Function. Offering harvested names only for true locals (or adding them after imports)
  fixes it. The module-body case already reports the right kind
  (`tests/lsp/lsp_test.py`, "a module-body import completes as the kind of what it
  imports").
- **Variant-constructor go-to-definition granularity** — lands on the union declaration,
  not the specific variant. Deliberate today, but `UnionVariant.loc` is recorded (hover
  already reads it for the variant's doc comment via `variant_decl_loc`), so refining it
  is a small change plus a wire-test update.
- **Stdlib AST re-parse per keystroke** — unchanged feed sources (stdlib + `lsp.rsp`
  files) are lex-cached across analyses and edit bursts coalesce into one analysis, but
  `analyze()` still re-*parses* the cached tokens into a fresh AST each time. Caching the
  parsed AST (token→AST) is the remaining, lower-value win now that lexing — the dominant
  cost — is cached.
- **Which files a script's session loads.** An `.fcx` is analyzed after the program of
  the nearest `lsp.rsp`, else the `.fc` files beside it (`analyze_unit`), which is a
  guess at the `fcc --interactive` command line that runs it. A comment at the head of
  the script naming its files (or an `lsp.rsp` entry for scripts) would make it exact.
- **A script whose first line is `#line`.** A session takes `#line N "file"` off the
  head of any input, an `.fcx` file's too; `analyze_script` does not, so such a script
  stops at a lexical error in the editor.
- **`install-vscode` is Linux-only** — it packages the extension as a `.vsix` and installs
  it through the editor's CLI (unpacking into `~/.vscode/extensions` when there is none),
  tested on Linux only. `make install` itself is the generic GNU layout; packaging for
  Windows and macOS is unwritten.
