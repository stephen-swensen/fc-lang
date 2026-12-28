/* Hover documentation for FC's built-in intrinsics and globals, included by
 * lsp.c. The strings are user-facing markdown and keep their typography, so
 * this is the one file in src/ exempt from the ASCII-only check. */

/* Separates a type's hover section from its companion module's. Drawn with
 * U+2500 text rather than markdown `---` because VSCode colors a markdown <hr>
 * with the theme's editorHoverWidget.border, which is invisible in themes that
 * draw borderless hovers. */
#define HOVER_RULE "────────────────────────────────"

static const BuiltinDoc BUILTIN_DOCS[] = {
    { "alloc", "alloc(T, mem: allocator = heap) -> T*?",
      "Allocates a zero-initialized `T` from the allocator `mem`, by default the "
      "**heap**, and returns an option that is `none` when the allocation fails — so a "
      "successful pointer is checked, not assumed.\n\n"
      "Forms:\n"
      "- `alloc(T)` → `T*?` — one zeroed `T`\n"
      "- `alloc(T[] { len = n })` → `T[]?` — a slice of `n` zeroed elements\n"
      "- `alloc(T[n])` → `T*?` — a raw buffer of `n` elements\n"
      "- `alloc(literal)` — a struct, tuple, union, slice or string literal, or a "
      "capturing lambda, built in place in the new memory\n\n"
      "A value that already exists is copied with `alloc_copy`, and a number is "
      "`alloc(T)` and a store through the pointer. "
      "Unwrap with `!` once checked, and release with `free` (commonly `defer free(p)`), "
      "naming the same allocator: `free(p, mem)` after `alloc(T, mem)`. "
      "On the heap, it calls the C library's `calloc` or `malloc`." },

    { "alloc_copy", "alloc_copy(v: T, mem: allocator = heap) -> T*?",
      "Copies a value that **already exists** into memory from the allocator `mem`, by "
      "default the heap. Gives what `alloc` gives for a literal of its type, or `none` "
      "when the allocation fails:\n\n"
      "- a slice or string keeps its type (`T[]?`, `str?`), its elements copied\n"
      "- a closure keeps its type (`F?`), its context copied; it must be an immutable "
      "`let` bound directly to a capturing lambda\n"
      "- any other value is copied into a new object (`T*?`)\n\n"
      "The operand is any value but a literal (`alloc` builds those in place): a name, "
      "a field, a subslice (`alloc_copy(s[a..b])`), a call's result, `*p`. The copy is "
      "one level deep, and a slice's copy is writable even when the source is "
      "read-only. A pointer is an error (`alloc_copy(*p)` copies what it points at), "
      "and so is a value of type `'a` (`alloc('a)` and a store).\n\n"
      "Release with `free`, naming the same allocator: `free(p, mem)` after "
      "`alloc_copy(v, mem)`." },

    { "alloca", "alloca(T[n]) -> T*",
      "Allocates a buffer, slice or string on the **dynamic stack**, for a size known "
      "only at run time. "
      "Unlike `alloc` it cannot fail, returns the value directly (no option), and is "
      "reclaimed automatically when the enclosing function returns — never `free` it.\n\n"
      "Forms:\n"
      "- `alloca(T[n])` → `T*` — a raw buffer of `n` zeroed elements\n"
      "- `alloca(T[] { len = n })` → `T[]` — a slice of `n` zeroed elements; a literal that "
      "lists its elements works too\n"
      "- `alloca(\"%s{s}\")` → `str`, `alloca(c\"%s{s}\")` → `cstr` — an interpolated string\n\n"
      "A single value needs no `alloca`: a `let` already lives on the stack. "
      "The result has stack provenance: escape analysis forbids returning it or storing it "
      "in heap/static memory. **Beware loops** — each iteration grows the frame; promote a "
      "buffer that must persist or repeat to the heap with `alloc(...)`." },

    { "free", "free(p: T*, mem: allocator = heap) -> void",
      "Gives memory obtained from `alloc` or `alloc_copy` back to the allocator `mem`, by "
      "default the heap (where it calls the C library's `free`). For a slice it frees the backing "
      "`.ptr`, and for an allocated closure its context.\n\n"
      "`mem` must be the allocator the memory came from: `free(p, mem)` after "
      "`alloc(T, mem)`.\n\n"
      "Only allocated memory may be freed: escape analysis rejects freeing stack (`alloca`, "
      "`&local`), static (string-literal), or `const` memory. After freeing, the pointer is "
      "dangling — don't read it again. Pairs naturally with `defer free(p)`." },

    { "default", "default(T) -> T",
      "Produces the **zero value** of any type `T`, with no initializer to spell out:\n"
      "- numbers → `0` / `0.0`\n"
      "- booleans → `false`\n"
      "- pointers and options → null / `none`\n"
      "- structs, unions, slices, tuples → every field zeroed\n\n"
      "Useful for an explicit empty or initial value. `none(T)` is shorthand for `default(T?)`." },

    { "some", "some(x: T) -> T?",
      "Wraps a present value in an option, yielding a `T?` that holds `x`.\n\n"
      "For a pointer option (`T*?`, which uses null as its empty sentinel) a value known to be "
      "non-null is stored directly; an unprovable one is null-checked at runtime and aborts if "
      "null. Pair with `none(T)` for the empty case, and read the value back with `!` or `match`." },

    { "none", "none(T) -> T?",
      "The **empty** option of inner type `T` — a `T?` holding no value. Exactly equivalent to "
      "`default(T?)`.\n\n"
      "The type argument is required so the element type is known: write `none(i32)`, not a bare "
      "`none`. Build the present case with `some(x)`, and test for empty with a `none` match arm "
      "(or `.is_none`)." },

    { "ok", "ok(x: T) -> T!",
      "Wraps a success value in a result, yielding a `T!` that holds `x` with error code 0.\n\n"
      "A result is `ok(T) | err(i32)` — repr `{ err: i32, value: T }` where `err == 0` means ok "
      "(C's \"0 on success\"). Pair with `err(T, code)` for the failure case, and read the value "
      "back with `match` or `!` (which aborts with the code on `err`)." },

    { "err", "err(T, code: i32) -> T!",
      "The **failure** result of payload type `T`, carrying a non-zero `i32` error code.\n\n"
      "The type argument is required so the success type is known: write `err(i32, 2)`, not a "
      "bare `err`. Code 0 is the ok tag and therefore unrepresentable — a provably-zero code is "
      "a compile error, an unprovable one is checked at runtime and aborts if zero. Build the "
      "success case with `ok(x)`, match failure with an `err(e)` arm (literal codes like "
      "`err(2)` work too), or test with `.is_err`." },

    { "error_name", "error_name(e: i32) -> const str?",
      "The fully-qualified name of a declared error code — `some(\"file_io.not_found\")` for a "
      "constant declared in an `error` group, `none` for anything else (reserved-range platform "
      "passthrough codes like errno/Win32, and negative codes).\n\n"
      "Backed by a static name table emitted only when `error_name` is used (or unconditionally "
      "under `--backtraces`, where unwrap aborts also print the name) — a static cost, no runtime "
      "machinery. Format the numeric fallback yourself: codes below 65536 belong to the platform." },

    { "size_of", "size_of(T) -> i64",
      "The size of type `T` in bytes, as an `i64`. Works on any type — primitives, "
      "pointers, slices, structs, unions — and reflects the target's real layout and padding." },

    { "align_of", "align_of(T) -> i64",
      "The alignment requirement of type `T` in bytes, as an `i64`. The "
      "address of any `T` value is a multiple of this." },

    { "bit_cast", "bit_cast(T, x) -> T",
      "Reinterprets the raw bytes of `x` as type `T` — e.g. inspect an `f32`'s bits as a "
      "`u32` for hashing or serialization (`bit_cast(u32, x)`), or vice versa.\n\n"
      "`T` and `x`'s type must both be **equal-size fixed-width scalars** (a fixed-width "
      "integer, float, `char`, or bit-layout struct); a size mismatch is a compile error, and `isize`/`usize` "
      "(target-defined width) and `bool` are not accepted. Unlike the value cast `(T) x`, no "
      "conversion happens — the bits are unchanged. Every bit pattern is a valid result, so "
      "there is no runtime failure (no `checked`/`unguarded` variant). It costs at most a "
      "move, and has none of the strict-aliasing trouble of reinterpreting through a pointer "
      "cast in C." },

    { "enum_of", "enum_of(E, x) -> E?",
      "The membership-checked integer\u2192enum conversion \u2014 and the **only** one: a plain "
      "cast `(E) x` is a compile error. Accepts any integer type for `x` and yields `E?`: "
      "`some` of the matching variant when `x` equals a declared value, `none` otherwise.\n\n"
      "This is the boundary operation for C-shaped input (bytes from a data file, an int from "
      "an extern call): the check happens once at the edge, so every value of an enum type is "
      "a declared variant and matches over enums stay exhaustive without `_`." },

    { "assert", "assert(cond: bool[, msg: str]) -> void",
      "Checks `cond` at runtime; if it is false, prints the source file, line, and the failing "
      "condition text (plus the optional `msg`) to stderr and calls `abort()`.\n\n"
      "Forms:\n"
      "- `assert(cond)`\n"
      "- `assert(cond, \"message\")`\n\n"
      "For invariants that must hold — a violated assert ends the program. Always active; there "
      "is no disable switch." },

    { "static_assert", "static_assert(cond: bool, \"message\")",
      "Checks `cond` at **compile time**; if it is false the build fails with the message. "
      "Emits no code and evaluates nothing at runtime — the compile-time twin of `assert`.\n\n"
      "Over a const parameter (`'n`) it is checked once per instantiation, so it states "
      "what an instance requires: `static_assert('n % 32 == 0, \"width must be a multiple "
      "of 32\")`. It may stand in a function body (not inside a branch, loop, `defer` or "
      "lambda) or among a struct's or union's members. The condition uses constants, const "
      "parameters and operators only; no function calls." },

    { "atomic_load_acquire", "atomic_load_acquire(p: T*) -> T",
      "Atomically reads `*p` with **acquire** ordering: writes another thread released before "
      "storing to `*p` become visible afterward. `T` must be a lock-free integer, "
      "`bool`, enum, bit-layout struct or pointer.\n\n"
      "Pair with `atomic_store_release` to hand data between threads without a lock." },

    { "atomic_store_release", "atomic_store_release(p: T*, v: T) -> void",
      "Atomically writes `v` into `*p` with **release** ordering: writes this thread made before "
      "it are visible to any thread that later acquire-loads `*p`. `T` must be a lock-free integer, "
      "`bool`, enum, bit-layout struct or pointer.\n\n"
      "The reading side uses `atomic_load_acquire`." },

    { "atomic_fetch_add", "atomic_fetch_add(p: T*, v: T) -> T",
      "Atomically adds `v` to `*p` and returns the value `*p` held before: no other thread's "
      "update to `*p` is lost. Wraps on overflow. `T` is a lock-free integer; `v` widens to it. "
      "Both an acquire load and a release store." },

    { "atomic_fetch_sub", "atomic_fetch_sub(p: T*, v: T) -> T",
      "Atomically subtracts `v` from `*p` and returns the value `*p` held before. Wraps on "
      "overflow. `T` is a lock-free integer; `v` widens to it. Both an acquire load and a release "
      "store." },

    { "atomic_exchange", "atomic_exchange(p: T*, v: T) -> T",
      "Atomically stores `v` into `*p` and returns the value it replaced: snapshot-and-reset "
      "(`atomic_exchange(&count, 0u32)`), or a one-shot claim (`!atomic_exchange(&taken, true)`). "
      "`T` is a lock-free integer, `bool`, enum, bit-layout struct or pointer. Both an acquire load "
      "and a release store." },

    { "atomic_compare_exchange", "atomic_compare_exchange(p: T*, expected: T, desired: T) -> T",
      "Atomically stores `desired` into `*p` if `*p` equals `expected`, and returns the value it "
      "found: the exchange happened exactly when the result equals `expected`. `T` is a "
      "lock-free integer, `bool`, enum, bit-layout struct or pointer. On success both an acquire load and "
      "a release store; on failure an acquire load. It never "
      "fails spuriously (C's \"strong\" form).\n\n"
      "A retry loop feeds the returned value back in as the next `expected`." },

    { "volatile_load", "volatile_load(p: T*) -> T",
      "Reads `*p` exactly once, where the program says, as one access of `T`'s width: the "
      "compiler never removes, merges, splits or reorders it with other volatile accesses. "
      "For memory-mapped device registers and memory changed outside the program (a signal "
      "handler, a DMA engine). `T` is an integer, `bool` or a bit-layout struct. Provides no "
      "inter-thread ordering: use `atomic_load_acquire` for that.\n\n"
      "In emitted C, a read through a `volatile` pointer." },

    { "volatile_store", "volatile_store(p: T*, v: T) -> void",
      "Writes `v` into `*p` exactly once, where the program says, as one access of `T`'s "
      "width; never removed, merged or reordered with other volatile accesses. `T` is an "
      "integer, `bool` or a bit-layout struct; `v` widens to it. A `const` pointer is "
      "rejected. Provides no inter-thread ordering: use `atomic_store_release` for that.\n\n"
      "In emitted C, a write through a `volatile` pointer." },

    { "asm", "asm(\"template\", ..., out(c, T), inout(c, x), in(c, x), clobber(r))",
      "Inline assembly. The templates are the compiler's assembler text, verbatim (AT&T syntax "
      "on x86; `%0`.. name operands, `%%` is a literal `%`), one line per string. Operands "
      "follow in order: outputs (`out(constraint, type)`, `inout(constraint, value)`), then "
      "inputs (`in(constraint, value)`), then clobbered registers (`clobber(\"reg\")`). "
      "Constraints are GCC's, without `=`/`+`.\n\n"
      "The result is `void`, the one output's type, or a tuple of the outputs. Every `asm` is "
      "volatile and clobbers memory and the flags: it is never removed, and memory is "
      "consistent around it.\n\n"
      "```fc\nlet outb = (port: u16, v: u8) -> asm(\"outb %0, %1\", in(\"a\", v), in(\"Nd\", port))\n```" },

    { "heap", "heap: allocator",
      "The heap as an allocator: `alloc(T, heap)` is `alloc(T)`. It is the zero value of "
      "`allocator`, so a struct's `allocator` field left out of a literal is the heap. "
      "Pass it where a function takes an allocator." },

    { "hash", "hash(x) -> i64",
      "A hash of `x`, a value of any type. It agrees with `==`: values that are equal have the "
      "same hash. So a slice is hashed by its elements, a struct by its fields, and a pointer by "
      "the address it holds.\n\n"
      "`hash_dict` and `hash_set` use it for their keys. The hash of a value is the same on every "
      "run of a program (unless it holds an address), but may change with the compiler's "
      "version, so don't store it. Someone who picks the values can make them collide." },

    { "compare", "compare(a, b) -> i32",
      "Which of two values comes first, by `<`: -1 if `a < b`, 1 if `b < a`, else 0. So strings "
      "and slices go element by element, structs and tuples field by field, and `none` comes "
      "before `some`. A function has no order.\n\n"
      "`compare<i32>` is the comparison as a value, for example to sort by." },

    { "stdin", "stdin: any*",
      "The process's standard input stream as an opaque `any*` (a C `FILE*`). Pass it to extern C "
      "I/O functions that expect a `FILE*`; it cannot be dereferenced in FC." },

    { "stdout", "stdout: any*",
      "The process's standard output stream as an opaque `any*` (a C `FILE*`). Pass it to extern C "
      "I/O functions that expect a `FILE*`; it cannot be dereferenced in FC." },

    { "stderr", "stderr: any*",
      "The process's standard error stream as an opaque `any*` (a C `FILE*`). Pass it to extern C "
      "I/O functions that expect a `FILE*`; it cannot be dereferenced in FC." },
};
