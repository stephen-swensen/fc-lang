# FC Features

A complete inventory of the language and its tooling. For the rationale behind any of it — and for code examples — see the language specification in [`spec/fc-spec.html`](spec/fc-spec.html), best viewed in a browser. [`spec/examples.fc`](spec/examples.fc) is a runnable quick reference covering the core syntax in one file.

## Syntax & lexical structure

- **Offside rule** — indentation defines blocks; spaces only, tabs are an error. Inside brackets lines wrap freely, and a block can still open there, such as the body of a lambda argument; `;` sequences expressions inline
- **Comments** — `//` line, `/* */` block (nestable)
- **String interpolation** — `"sum=%d{x + y}"` with `%d`/`%x`/`%f`/`%s` over arbitrary expressions; stack-allocated by default, `alloc("...")!` builds one on the heap and `alloc_copy(s)!` copies one there. Only `%spec{` begins a segment, and text of its shape whose spec FC lacks (`%ld{n}`, `%b{n}`) is an error; every other `%` is literal text, and `\%` writes a `%` that would begin one
- **Naming** — lowercase `snake_case` throughout; no sigils on ordinary names

## Types

- **Fixed-width primitives** — `i8`–`i64`, `u8`–`u64`, `f32`/`f64`, `bool`, `char` (a `u8` with character-literal syntax), plus pointer-width `isize`/`usize`
- **Structs** — named fields, struct literals, structural equality
- **Hashing** — `hash(x)` for a value of any type, generated per type as `==` is and always agreeing with it
- **Ordering** — `<`, `<=`, `>`, `>=` and `compare(a, b)` on values of any type without a function in it: strings by their bytes, structs by field, `none` before `some`
- **Tagged unions** — one payload per variant, exhaustively matched
- **Enums** — closed sets over an integer representation; `enum_of` is the only checked way in
- **Tuples** — anonymous products with indexing, destructuring, and pattern matching
- **Options** — `T?` replaces null; `some`/`none`, `.is_some`, checked unwrap `x!`
- **Results** — `T!` for fallible operations, `ok`/`err`, propagation with `x?`, `void!` for the payload-less case, and named `error` groups with stable codes. Results cannot be silently discarded
- **Slices & strings** — `T[]` fat pointers with `.len`/`.ptr`; `str` = `u8[]`, `cstr` = `u8*` for C interop
- **Multi-line strings** — `"""` on its own around the lines; the closing quotes' column is the left edge, and escapes and interpolation work as in any string
- **Fixed-size inline arrays** — `T[N]` for struct layout and C interop
- **Pointers** — `T*`, `const T*`, address-of, pointer arithmetic, `any*` (opaque `void*`)
- **Function types** — `(i32) -> i32`; functions and closures are first-class values, and one stored in a variable, field or element has an address like any value
- **C function pointers** — `extern (i32) -> i32` is C's `int32_t (*)(int32_t)`, usable wherever a type is; a function known at compile time converts to it, and FC calls one directly, whoever supplied it
- **Type-associated modules** — a module may share a type's name and act as its namespace of operations, declared beside the type or imported, at any level; a name in both halves (a member named like a variant) is an error where the pair forms
- **Types and values with one name** — a value may be named after its type (`(sector: sector*)`); a type position (a name in `alloc`'s operand among them) reads the type, a value position the value, and the one position that takes either (the object of `.`) reports a clash instead of guessing
- **Static type properties** — `i32.min`, `u8.bits`, `f64.epsilon`/`nan`/`inf`, `size_of`, `align_of`, `bit_cast`, `default`

## Bindings & inference

- **Directional inference** — bottom-up and inside-out, never global unification. Bindings never carry type annotations; function parameters always do
- **`let` / `let mut`** — `let` makes the variable's own bytes read-only (fields, tuple and inline-array elements) and `let mut` writable; the keyword stops at a pointer or slice the variable holds; the same rule for locals, parameters, loop and pattern variables, top-level and module bindings; shadowing is allowed; `let … in` is the expression form
- **Read-only slice literals** — `const i32[] { 1, 2 }` is static read-only data wherever it is written, inside functions too: built by the compiler, free to be returned, the same memory each time
- **Struct destructuring** in both bindings and patterns
- **Implicit widening only where lossless** — `i32` → `i64` and `i32` → `f64` yes; `i32` → `f32`, which can round, and anything to or from `isize`/`usize` need a cast. An argument for a parameter of type `'a` widens too where another parameter fixes `'a`: `array_list.add(l, 5)` on an `i64` list. A generic struct literal's fields do the same
- **Globals are computed by the compiler** — every global (a `let` or `let mut` outside a function, at the top level or in a module) is initialized by a constant expression, naming constants and taking addresses in globals (`&name`, `&cfg.xs[2]`) in any order (cycles rejected), so nothing runs before `main`. A `let` there is a constant whose own bytes land in `.rodata`; a table lands there with a `const` literal (`const i32[] { 1, 2 }`); `let mut` is the writable global. Constants naming a table share one backing

## Control flow

- **`if`, `match`, and `loop` are expressions** — `loop` yields a value via `break value`
- **`for`** in three forms — `for i in 0..n`, `for x in xs`, `for x at i in xs` (`i` is the element's index), where `xs` is a slice or a sequence
- **Sequences** — a function that says `yield` is run by the `for` loop that reads it, an element at a time, and `yield_all` hands over a whole slice, range or other sequence (recursively too); `break`, `return` and `?` leave the loop and run the sequence's `defer`s; `seq<'a>` is the type, for generic operations; sequence functions are values, of type `(A) -> seq<B>`, named or lambdas; no heap allocation
- **Exhaustive pattern matching** — wildcards, nested patterns, or-patterns (whose alternatives may bind), `when` guards, struct destructuring
- **Dead statements are errors** — a statement that only computes a value (`x == 5` for `x = 5`, `flush` for `flush()`) and a statement after a `return`, `break` or `continue`; a call's value may be dropped, and `ignore e` drops any other
- **`defer`** — block-scoped, LIFO, correctly unwound by `return`/`break`/`continue`
- **Early return** — `return`, `break`, and `continue` are void-typed expressions usable in expression position

## Functions & closures

- **Return types are always inferred** — `->` introduces the body, never a return type; a recursive function's comes from any result that does not depend on the call, wherever it stands, and functions that call each other are typed together
- **Tail calls to itself take no stack** — a function's call of itself as its last act reuses the frame, on every backend and at every optimization level, unless an argument points into the frame or a `defer` is pending
- **No overloading** — a name resolves to exactly one function
- **Default arguments** — a trailing parameter of a `let` function may have a constant default (`mem: allocator = heap`), copied in by calls that leave it out; one may be a function, by name or a lambda, that uses the function's type variables, and is checked only for calls that use it; it belongs to the declaration, so a function value takes every argument
- **Named arguments** — a call may name a parameter that has a default, after the arguments passed by position and in any order (`make<i32>(mem = mem)`); arguments still run in written order
- **Closures see the variables around them** — a `let` is read-only inside as outside (copied into the context), a `let mut` is shared by reference; `alloc` builds a capturing closure on the heap, and `alloc_copy` copies one there, so it can outlive its creator

## Generics

- **Monomorphized at compile time** — zero runtime cost, no boxing, no dictionaries
- **Type variables** (`'a`) on functions, structs, and unions, with implicit or explicit type arguments
- **`void` as a type argument** — `fail<void>(p, "...")`, `timed(() -> draw())`: allowed wherever the instance needs no value of it (a return type, `'a!`), so one generic covers `void!` and every other result
- **Generic functions as values** — `slice.sort(xs, descending<i32>)`: a generic function's name with its type arguments is a function value
- **Const parameters** (`'n`) — compile-time integer arguments that parameterize layout, e.g. `wide<256>`
- **`static_assert(cond, "msg")`** — per-instantiation predicates in type and function bodies
- **No traits or interfaces** — constraints are built-in (numeric, ordering, bitwise) and checked at instantiation; user-defined constraints are just passed functions

## Memory & runtime safety

- **Manual memory** — two heap operators, picked by how the operand is written: `alloc` builds a type (zeroed) or a literal in place, and `alloc_copy` copies a value that already exists, giving what `alloc` gives for a literal of its type (a slice or string copies its elements, a struct is reached through `T*?`); each returns an option, `free` releases; no GC, no borrow checker, no hidden allocation
- **Allocators** — `alloc`, `alloc_copy` and `free` take an optional last operand, an `allocator`, saying where the memory comes from (`alloc(T, mem)`, `free(p, mem)`); `heap` is the default one by name and the type's zero value, any pair of functions can make another, with an optional third for resizing in place (`allocator.resize`), and freeing to the wrong one is a compile error where the source is in view
- **Explicit stack allocation** — `alloca` and bounded forms like `c"%.Ns{s}"` make stack cost visible at the call site; a loop gives an iteration's `alloca` back when the iteration ends
- **Escape analysis** — returning a stack pointer, freeing non-heap memory, storing a stack pointer into the heap, or keeping a loop body's stack storage (a closure context, slice literal, interpolated string, address of a body variable), or an element a sequence made in its own frame, past its iteration, as a loop's `break` value included, are compile errors, also through a call or a function passed to one (a function may lend a local to its caller's memory by writing `&x` there): what a function returns or stores of its arguments is inferred, with nothing to write
- **Defined behavior by default** — bounds-checked slice access, divide-by-zero checks, float→int saturation, wrapping signed overflow, masked shift amounts, deterministic left-to-right evaluation
- **Two orthogonal opt-out axes** — `unguarded`/`guarded` toggles precondition checks; `checked`/`unchecked` toggles overflow detection. A marker that would change nothing is a compile error
- **`assert`** and single-line abort diagnostics on any runtime failure
- **Atomics** — `atomic_load_acquire` / `atomic_store_release` and the read-modify-writes `atomic_fetch_add`, `atomic_fetch_sub`, `atomic_exchange` and `atomic_compare_exchange`, through plain pointers to integer, bool, enum, bit-layout and pointer cells, for sharing memory between threads and with interrupt handlers
- **Volatile access** — `volatile_load` / `volatile_store` through plain pointers, for device registers and memory changed outside the program
- **Inline assembly** — `asm("inb %1, %0", out("a", u8), in("Nd", port))`: GCC templates and constraints, outputs as the value (a tuple for several), always volatile
- **Packed structs** — `packed struct` for file and wire layouts, with unaligned field addresses rejected by the compiler
- **Bit-layout structs** — `struct t of u8 =` with `mode: u8 at 1..4`: named bit ranges of one integer, checked stores, `bit_cast` to and from the integer

## Program structure

- **Modules and namespaces** — arbitrary nesting, `private` members (and no private type in a public signature), explicit imports that must appear first, and a well-defined name-resolution order; any file may declare types, modules and values at its top level, and a namespace's top-level `private` names are shared by its files but cannot be imported from outside
- **Whole-program compilation** — all sources compile together into one self-contained C translation unit; declaration order never matters
- **Conditional compilation** — `#if` / `#else if` / `#else` / `#end` over `--flag` names and auto-detected `os`/`arch`/`env`, resolved at the token level
- **Flag values** — `#flag name` is a string literal holding a `--flag name=value`, for versions and install paths passed by the build
- **Embedded files** — `#embed "path"` is a string literal (`const u8[]`) holding a file's bytes, relative to the source file; emitted as a plain C11 string literal, so no C23 `#embed` is needed

## C interop

- **`extern` functions, structs, unions, and constants** bound to real headers via `from <header.h>`, with C function pointers typed as such in parameters, results and fields
- **Automatic boundary casts**, variadic externs, C enum mapping, feature-test macro defines, and `extern … as` for reserved C spellings
- **Error protocols** — map a C function's failure convention onto `T!` at the declaration site
- **`any*`** for opaque handles, plus `str` ⇄ `cstr` conversions with explicit ownership

## Standard library

Ten modules, written in FC ([`stdlib/`](stdlib/)). Functions that return allocated memory take an allocator as their last argument, the heap unless given (`text.join(parts, ",", mem)`):

- **`std::io`** — files, directories, stdin/stdout/stderr, read/write/seek
- **`std::sys`** — environment, exit, time, sleep, pid, temp/home directories
- **`std::thread`** — `spawn`/`join`/`detach`, and `parallel` to run a closure on several threads and wait for them, with options (stack size, thread name), a zero-initialized `mutex` (with `try_lock`) and `cond`, `cpu_count`, `yield_now`; POSIX threads on Linux and macOS, Win32 on Windows
- **`std::math`** — the usual `<math.h>` surface plus `min`/`max`/`is_nan`/`is_finite`
- **`std::text`** — strict whole-string parsing to `T!`, search, trim, case, split/join
- **`std::data`** — `array_list`, `linked_list`, `hash_dict`, `hash_set` (generic, reference-semantics handles, each made with a capacity and an allocator that all its memory comes from, each with a `copy`, which like `map` and `filter` builds on the heap or in an allocator the call names, with keys of any type, by the built-in `hash` and `==` or a `hash_ops` of the caller's own, and with lookups and removals in two forms: `try_pop` returns an option, `pop` aborts) a `slice` module of `map`/`filter`/`fold`-style operations and a lazy `seq` module of the same over sequences, with `items` for the elements of a container and `range` for numbers by any step, up or down; `sort` is stable, and ascending unless given a comparison, and `sort_desc` reverses it
- **`std::net`** — TCP, UDP, and raw ICMP sockets; address construction and DNS resolution. A send on a closed connection returns an error, never `SIGPIPE`
- **`std::random`** — LCG and PCG generators
- **`std::memory`** — allocators: `arena` (grows by blocks or works in a caller's buffer, `arena.over(buf)`; freed or reset all at once), `pool` (slots of one size, each freed and reused) and `tracking` (counts live allocations and bytes, for leak checks and sizing buffers)
- **`std::wideint`** — const-generic `uwide<'n>` / `iwide<'n>` fixed-width big integers of any multiple of 32 bits from 64 up

## Tooling

- **`fcc`** — the compiler: multiple inputs, `-o`, `--flag name[=value]`, `--no-auto-detect`, `--version`/`-V`
- **`fcc --native`** — a second backend for the edit-build-run loop. It writes x86-64 machine code straight into an ELF object and links the executable with fcc's own linker, so no C compiler, assembler or linker runs over the FC code. `cc` is consulted, through a cache, only for what extern declarations' headers define. wolf-fc builds in about 0.15 s, against about 2.5 s through C at `-O0`. The program means exactly what its C build means, down to every runtime check, abort message, `--backtraces` trace and `--len-repr` width. Only its speed differs: the code is unoptimized and runs between `-O0` and `-O1` speed, with tail calls made jumps. `-c` writes an object for `cc` to link, and `-I`/`-l`/`-L` work as in cc. Linux x86-64.
- **Source-level debugging** — `fcc --native -g` describes a program's variables, scopes and types in DWARF, named as FC spells them, and the program carries gdb pretty-printers that show values as FC writes them (`"text"`, `some(5)`, `shape.circle(1.5)`). Locals stay in memory for the debugger, at some cost in speed. In VSCode, F5 in an FC file builds the program the language server analyzes it in (its `lsp.rsp`'s, or its directory's) this way and debugs it with gdb through the C/C++ extension; the debug toolbar's restart rebuilds it, and `main` can be given arguments. Linux x86-64
- **`fcc --interactive`** — a session at a prompt, built on the native backend. Declarations and statements are compiled and run as they are entered, and the VSCode extension sends a selection with Shift+Enter
- **Response files** — `fcc @project.rsp` with recursive includes, comments, globs, and file-relative path resolution, so a project file is relocatable
- **Diagnostics with exactly one severity: error** — no warnings, no `-W…` family. Errors accumulate (a poison type suppresses cascading noise) so one run reports as many as it can
- **`--backtraces`** — opt-in FC-level stack traces on abort, with no linker flags and zero cost when off
- **`--len-repr 16|32|64`** — the stored width of slice lengths, so 16- and 32-bit targets keep slices small and bounds checks cheap. `.len` is an `i64` in the language at every width; a narrower width caps a slice at 32767 or 2^31−1 elements
- **`.errcodes`** — a name/code map for `error` declarations emitted alongside every build
- **`fcc --lsp`** — an in-process language server, fairly robust on Linux. It runs the compiler's own passes (through monomorphization) on every edit, so the editor reports what the command line reports. It provides project-wide live diagnostics, including stdlib errors that the user's code causes, plus hover with doc comments and, for a table or other aggregate, whether its data is read-only, go-to-definition, scope-aware completion, and inferred-type inlay hints or CodeLens. A project pins its own compilation unit with an `lsp.rsp` file. The known gaps are listed in [`spec/TODO.md`](spec/TODO.md)
- **Editor support** — a VSCode extension in [`editors/vscode/`](editors/vscode/) (`make install-vscode`, Linux only for now) and a Vim syntax file at [`editors/vim/fc.vim`](editors/vim/fc.vim)
- **`run.sh`** — compile, link with the stdlib, run, and report the exit code in one shot
- **Test suite** — `make check`, the quick tier, runs every case through gcc under `-Wall -Werror` and through the native backend, plus the language server, interactive-session and debugger tests; `make check-full` adds clang and 16-bit slice lengths. The emitted C is warning-clean by contract. `make test-wine` runs the suite as Windows programs from Linux, `make test-dos` the runtime tests as 32-bit DOS programs under DOSBox, and CI runs on Linux and macOS (Apple Silicon), under clang at both `-O0` and `-O2`, and on Windows (MSYS2 UCRT64)

## Platform contract

- **Requires a GCC-compatible C11 compiler** (GCC, Clang with the GNU driver, MinGW-w64, or a GCC-derived cross-compiler). MSVC is not supported
- **Runtime dependency is a handful of libc functions** — `malloc`, `calloc`, `free`, `abort`, `memcmp`, `memcpy`, `memset`, `strlen`, `snprintf`, and `fprintf` to stderr for runtime-failure messages (plus `realloc` where heap memory is resized, and `strcmp`, `strncmp`, `strcspn`, `qsort`, `backtrace()` and `backtrace_symbols()` under `--backtraces`) — which covers desktop, mobile, and libc-bearing embedded targets (Cortex-M, RISC-V, ESP32, AVR)
- **Linux, macOS and Windows** — `fcc` builds and its suite passes on all three, Windows through MinGW-w64. Each stdlib module that wraps the operating system has one signature over POSIX and Win32 implementations
- **Emitted C is int-width-agnostic**, so 16-bit-`int` targets are in scope
- **`--native` is a host-only development backend** — it runs only where fcc itself runs on Linux x86-64, and always produces a Linux x86-64 glibc program. It does not cross-compile; every other target goes through C
