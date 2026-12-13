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

**The freestanding profile for GCC-toolchain targets.** The dependency half of small-target
support: what the emitted C assumes about its runtime (stdio-printing guards, malloc,
snprintf, …) and how each assumption becomes a hook or a compile-error gate. Planned in
**`spec/freestanding.md`** — eight items (`fc_trap` keystone → allocator hook →
float/atomics/backtraces gates → freestanding interpolation formatter → stdlib layering
→ `--profile <name>` bundles that imply a `--len-repr`, gcc `-O2`-style; `--len-repr`
stays the single primitive knob). Per-target needs and ordering live there.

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

## `alloc`: one keyword over types and values

`alloc` takes a type (`alloc(T)`: zeroed storage) or a value (`alloc(e)`: a heap copy),
and "decided by the value's type" (spec §Heap Allocation) is seven cases: a slice or string
copies its elements, a closure copies its context, an integer, a pointer (or an option of
one), a value of a type variable's type and a void expression are each an error, and
anything else is boxed as `T*?`. So `alloc(1.5)` boxes and `alloc(1)` is an error. Each
error is a good one, but the overload is also why `alloc`'s operand is one of the two
positions where a name that is both a type and a value is an error (spec §Types and values
with one name).

Status: a proposal (below), with open items to settle before building.

**What real code uses.** A scratch build of pass2 that logged the form of every `alloc`
operand it checked (2026-12-13, at 9bbebc85), run over the stdlib, the demos, wolf-fc and
doom-fc, found 404 heap `alloc` sites:

| Form                                   | stdlib | demos | wolf-fc | doom-fc | total |
|----------------------------------------|-------:|------:|--------:|--------:|------:|
| `alloc(T[] { len = n })`, runtime `n`  |     29 |    35 |      62 |      77 |   203 |
| `alloc(T[] { len = 4 })`, literal len  |      3 |    35 |      15 |      18 |    71 |
| `alloc("...%s{x}...")`                 |      0 |     7 |      15 |      28 |    50 |
| `alloc(T { fields })`                  |     11 |     4 |      16 |       0 |    31 |
| `alloc(T, n)`                          |      0 |    15 |       0 |      10 |    25 |
| `alloc(T[] { a, b })`                  |      0 |     7 |       0 |       4 |    11 |
| `alloc(T)`                             |      1 |     7 |       1 |       2 |    11 |
| `alloc("literal")`                     |      0 |     0 |       2 |       0 |     2 |
| a copy of an existing value            |      0 |     0 |       0 |       0 |     0 |

None copies an existing value (a variable, a field, a call's result, `*p` or a let-bound
closure): the box-any-value rule of fc7b9f11 has no users outside the tests. Code that needs
a heap copy of a string it holds writes `alloc("%s{s}")` (about 15 sites), not `alloc(s)`.
`alloca` takes no type operand (`alloca(T)` is an error) and is not part of the problem.

**Where the cases come from.** Two overloads:

- A type or a value in the operand. This makes the operand a dual position (a name that
  is both is an error) and gives the parser its tentative type parse with backtracking.
- Box or copy what the value refers to, chosen by its type. This gives the type-variable
  error (a generic value could be either) and the pointer error (if copying a slice copies
  what it refers to, copying a pointer might too).

The integer error is a separate guard against reading `alloc(256)` as `malloc(256)`, and
the void error is an ordinary type error.

**Precedents.** No language folds copying a slice's elements and boxing a value into one
operation: Zig has `dupe` beside `create` and a store, Rust `to_vec`/`to_owned` beside
`Box::new`, Odin `clone` beside `new_clone`, Go `slices.Clone` beside `new`, C `strdup`
beside `malloc` and a store. "A type or a literal" is C++'s `new T` / `new T{...}` and Go's
`&T{...}`. Go's `new` is the one precedent for the type-or-value overload (it has taken an
expression since Go 1.26); Go has one namespace, so a name is whatever its innermost
declaration is.

**Proposal: a type or a literal.** `alloc` makes heap storage and builds in it what its
operand writes. The operand is a type (`alloc(T)` zeroed, `alloc(T, n)` a raw buffer) or a
literal: a struct literal or union constructor (`T*?`), a slice literal (`T[]?`, whose
`len` may be a runtime value when it lists no elements), a string or cstr literal, an
interpolation or a `(cstr)` conversion (`str?`, `cstr?`), or a capturing lambda (`F?`). A
bare name in the operand is a type, as in `size_of` and `default`. Copying an existing
value is not an `alloc`: a slice or string is copied with `slice.copy` / `text.copy`, and
anything else is `alloc(T)` and a store.

```fc
let w = alloc(world)!                    // a type: zeroed storage, world*
let p = alloc(point { x = 1, y = 2 })!   // struct literal, built in place: point*
let buf = alloc(u8[] { len = n })!       // slice literal: u8[]
let path = alloc("%s{dir}/config")!      // interpolation: str
let f = alloc((x: i32) -> x + k)!        // lambda: a heap closure

let q = alloc(p0)     // error: alloc takes a type or a literal;
                      //   for a copy write alloc(point)! and then *q = p0
let s2 = alloc(s)     // error: copy a slice or string with slice.copy(s) / text.copy(s)
let b = alloc(256)    // error under the same rule; the message suggests alloc(u8, 256)
```

- Deletes: the integer, pointer, type-variable and void rules, which become one "not a
  type or a literal" error whose message keeps their hints; the `alloc(1.5)` boxes but
  `alloc(1)` is an error asymmetry (both are errors); the `alloc` bullet in §Types and
  values with one name (`.` stays the only dual position); most of the parser's
  type-or-expression guessing.
- Keeps: the result type still varies (`T*?`, `T[]?`, `str?`, `cstr?`, `F?`), now by the
  literal written at the site rather than by the operand's inferred type. The emitted C
  for every kept form is unchanged.
- Cost: none of the 404 real sites changes. In the tests, about 50 sites use the dropped
  forms (22 boxed values, 21 slice copies, 6 let-bound closures), plus the integer,
  pointer, type-variable, void and ambiguous-name error tests, mostly from fc7b9f11. In
  the spec: §Heap Allocation, the `alloc` rows of the operator table, the `alloc` bullet
  and example in §Types and values with one name, and the examples that use `alloc(s)!`,
  `alloc(arr)!`, `alloc(row)!` or `alloc(f)!` (§String Interpolation, §let and let mut,
  §Stack frames and lifetime, §Heap closures, §Escape analysis).
- Drawbacks: it reverses half of fc7b9f11, so `let v = point { ... }` followed by
  `alloc(v)` becomes an error (never a silent change of meaning). And `alloc(pt)` with a
  local `pt` beside a type `pt` reads the type without a word, as `size_of(pt)` does
  today; fc7b9f11's ambiguity error guarded exactly that.

**Weighed and not proposed.**

- Values only, with zeroed storage written `alloc(default(T))`: deletes only the dual
  position and keeps the six by-type cases. `default(i32)`, `default(T*)` and
  `default('a)` hit the integer, pointer and type-variable errors, leaving `alloc(T, 1)`
  as their only zeroed form. Without a special case the emitted C is a `malloc` and a
  store of `(T){0}` instead of `calloc`. Changes 11 real sites.
- Two names (Odin's split, such as a `dup(e)` beside `alloc`): a `dup` that copies any
  value by type moves the same error rules to a new keyword with no real users; one that
  copies only slices and strings duplicates `slice.copy` and `text.copy`.

**Open before building.**

1. The let-bound closure form `alloc(f)`, kept for nested lambdas where the captured
   locals are out of scope. No real uses. Drop it (the proposal) or keep it as the one
   value operand.
2. `text.copy` and `slice.copy` abort when allocation fails (a `!` inside) while `alloc`
   returns an option. As the way to copy, should they return `?`?
3. The literal set. Before fc7b9f11 it was struct literals and union constructors;
   tuples, `some(...)`, enum values and floats would then be `alloc(T)` and a store.

**Related bug, not fixed.** A `%s` segment stops at the first NUL byte of a `str`: with
`s` holding `a`, NUL, `b`, `alloc("%s{s}")` has length 1 and `alloc(s)` length 3, under
both backends. The emitted C formats with `snprintf` and `%.*s`, and the spec says nothing
about it. It affects every `%s` of a `str`, including the roughly 15 `alloc("%s{s}")`
string copies in wolf-fc, doom-fc and the demos.

---

## Concurrency — follow-ups

The atomics (loads, stores and the four read-modify-writes, on integer, `bool`, enum,
bit-layout and pointer cells) and `std::thread` (spawn/join, mutex, condition variable) are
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
  through a pointer in the argument. Returning a value through `join` needs the handle to
  carry the result type, and a `void` instantiation to work.
- **Timed waits, thread-local storage** — neither has had a use yet.

## Discarded pure value as a no-op error — extend the self-assignment rule

A `loop` arm meant to exit with a value but written without `break` — `| 0 -> product` in
a hand-written `factorial` — silently discards the value. A loop's value comes only from
`break v` (the `EXPR_LOOP` case in `pass2.c`), so the loop types as `void` and the
function infers `-> void`. The compiler catches it only at the *use* site (`cannot bind
void expression to 'f'`). At the definition it is silent, because a breakless `loop` is
the intended spelling of an infinite loop (see the self-recursion check, `sr_flow` in
`pass2.c`) and a void-returning function is legal. A "did you forget `break`?" heuristic
is not wanted: that is warning-shaped, and FC has exactly one diagnostic severity
(`docs/ARCHITECTURE.md` → Invariants → Errors).

There is, however, a *sound* error consistent with FC's existing precedent: **self-assignment
`x = x` is an error because it is provably a no-op** (`pass2.c`, "self-assignment of 'x' has no
effect"). A **discarded, statically-effect-free value** is the same category — `| 0 -> product`
computes a value and throws it away. Today discards are legal C-style for any non-result type
(only `T!` results are guarded, by `check_result_ignore` in `pass2.c`); the proposal narrows
that to reject discards that are *provably pure*, so the mistake fails the build while
side-effecting discards (a byte count, a call) stay legal.

Not a one-liner — three things to settle before it's sound:

- **Purity predicate.** Sound only over statically-effect-free expressions: literals,
  identifiers, field access, casts, `&x`, wrapping arithmetic/comparison. Everything that can
  abort or mutate is *not* pure and must stay legal discarded — `x!` (unwrap abort), `arr[i]`
  (bounds abort), `checked …`/guards (overflow abort), assignment, and any call.
- **Per-arm, with discard propagation.** The whole `match` in the factorial is *not* pure — its
  `| _ ->` arm mutates `n` via `defer` — so a whole-expression purity check wouldn't fire. The
  check must propagate "this position is discarded" into match/if arm tails and flag the pure
  arm (`| 0 -> product`) individually. That plumbing is the bulk of the work.
- **Diagnostic + the intentional-no-op escape.** An arm that deliberately does nothing is
  written `void()` (the one no-op spelling — *not* bare `()`); the message should name it:
  "value computed but discarded; use `void()` for an intentional no-op arm, or
  `break`/return it." Mirror the self-assignment wording. Decide whether `ignore expr` (today
  the explicit ignore for results) also silences it.

Blast radius is a new error class over shared pass2 code — validate across the full suite +
stdlib + the sibling euler-fc before trusting the false-positive rate. Rare mistake, fiddly
win: backlog, not blocking. (The `never`/bottom-type alternative — typing a breakless loop
`never` à la Rust `!` / Zig `noreturn` — is a much larger type-system change and, absent
unreachable-code detection, would make this *more* silent, not less; not pursued.)

---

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

## Deeply nested expressions: two limits below the native backend's guard

The native backend stops with "expression nested too deeply to compile" before its
recursion overflows the stack (about a thousand levels at the default 8 MB; a long chain
such as `a + b + c + ...` nests one level per operator). Two other limits were found
alongside it (2026-11-29); neither miscompiles, but the first crashes.

- **The front end overflows its stack.** At the default 8 MB stack, `pass2`'s
  `check_expr` (or, for nested calls, the parser) crashes with a segfault and no message:
  a flat `+` chain at about 7,000 terms, nested calls or an `&&` chain at about 10,500,
  under both backends and in the language server and the interactive session, which it
  ends. The native backend's guard (`stack_exhausted` in `x86gen.c`) shows the shape of a
  fix: the stack used against `RLIMIT_STACK` less a margin, checked at the recursive entry
  points, an error once and then an immediate return.
- **clang rejects the C backend's output for chains of about 130 terms.** Each binary
  operator is emitted in its own parentheses, so a left-nested chain past about 128
  operators exceeds clang's default bracket depth ("bracket nesting level exceeded
  maximum of 256"; `-fbracket-depth=N` raises it). gcc has no such limit. This is the
  lowest of the three limits and the one generated code reaches first. The fix is in the
  emitted shape: fewer levels per operator (signed arithmetic goes through casts to
  unsigned, so each operator now adds several), or a long chain split into temporaries.

---

## Direct hardware access — follow-ups

`volatile_load`/`volatile_store`, `asm`, `packed struct` and bit-layout structs
(`struct t of R` with `at` positions) are in the spec. Left out of the first version, each
to be added when a program needs it:

- **asm opt-outs** — every `asm` is volatile and clobbers memory and flags. Rust's `pure`,
  `nomem` and `readonly` would let the optimizer move or drop one; measure a program that
  pays for the barrier first (see *Don't duplicate the C optimizer*).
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
- **`install-vscode` is Linux-only** — it installs into `~/.vscode/extensions` and
  registers the extension in VSCode's Linux layout. `make install` itself is the generic
  GNU layout; packaging for Windows and macOS is unwritten.
