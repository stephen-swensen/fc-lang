# Portability gaps

Places where the emitted C does not build, or does not behave, on a target FC
means to support. Found by `make test-dos` (DJGPP gcc 12.2, DOSBox 0.74) on
2026-12-16. The tests each gap fails are listed under it in
`tests/dos/expected_failures.txt`; a fix takes them off that list.

## Integer types C spells differently

Open; needs a design decision. Results below are from 2026-12-19, with gcc 13.3,
clang 18.1 and DJGPP gcc 12.2.

### The problem

`i32` and `i64` are emitted as `int32_t` and `int64_t`, and the platform
chooses which C type each of those names. C keeps `int`, `long` and `long long`
distinct even when two have the same size. A value converts between them, so
direct arguments and results are fine. Behind a pointer they do not convert:

| Target | `int32_t` | `int64_t` | Does not match |
|---|---|---|---|
| x86-64 Linux | `int` | `long` | `long long` |
| macOS arm64 | `int` | `long long` | `long` |
| Windows x64 (MinGW) | `int` | `long long` | `long` (32 bits) against `i32` |
| DJGPP | `long` | `long long` | `int` |

newlib targets are reported to make `int32_t` a `long` too; not checked. Where
`int` is 16 bits (AVR, MSP430), `i32` is the wrong size for it as well.

It shows in three places:

1. **Callbacks.** An FC function passed where the header's callback says
   `long long` (x86-64) or `int` (DJGPP, so `qsort`). A warning under gcc 12 and
   13, an error under clang 18 with no flags, and an error by default from
   gcc 14. 9 tests in `tests/dos/expected_failures.txt`.
2. **Pointer arguments.** An `i64*` passed to `long long *`, or under DJGPP an
   `i32*` to `int *`. A warning under all three compilers.
3. **Fields of extern structs.** `&s.y`, where the header declares `y` a
   `long long` and FC an `i64`, passed to an ordinary FC function taking `i64*`.
   The same warning, with no C function involved.

```fc
module c from "b.h" =                    // long long ap(long long (*f)(long long), long long x);
    extern ap: ((i64) -> i64, i64) -> i64

let dbl = (x: i64) -> x * 2i64
let r = c.ap(dbl, 4i64)                  // in a function: clang 18 rejects the emitted C
```

```c
static int64_t fc_ctramp_fc__dbl(int64_t _p0);   /* long (long) */
ap(fc_ctramp_fc__dbl, INT64_C(4));               /* wants long long (*)(long long) */
```

The native backend accepts all three: it never compares an extern declaration
with the header, so it accepts a callback with the wrong parameters as well.

The same difference makes `printf("%d", x)` with an `i32` warn under DJGPP
(3 tests). That one is the calling program's format string.

### What a program can do today

Declare the parameter `any*` and pass a variable holding the address:

```fc
extern ap: (any*, i64) -> i64
...
let p = &dbl
c.ap(p, 4i64)
```

It compiles cleanly everywhere tested, but nothing checks the function's type
any more. Passing `&dbl` directly does not work: the emitted argument is still
the typed function pointer. For data pointers `any*` is enough by itself.

### Options

**A. Cast at the boundary.** Emit callbacks and integer pointers through
`(void *)`. Small, no new language, clean on gcc, clang, DJGPP and MinGW. It
removes the only check of an extern declaration against its header: a callback
with the wrong number of parameters then compiles silently. C also leaves
calling a function through another type undefined, and clang's
`-fsanitize=function` reports it.

**B. Emit `i32` as `int` where `int` has 32 bits.** Fixes `qsort` under DJGPP
and moves the mismatch to headers there that say `int32_t`. It cannot help `i64`
on x86-64, where `long` and `long long` are both 64 bits and headers use both.

**C. C's integer types in FC**: `c_int`, `c_uint`, `c_long`, `c_ulong`,
`c_longlong`, `c_ulonglong`. The extern says what the header says, and the C
compiler still checks it. A trampoline spelled in the header's types was tried
by editing the emitted C: no warnings under gcc, clang or DJGPP at
`-O2 -Wall -Werror`, and nothing from the sanitizer. `isize` and `usize` are the
model: types of target-defined width that convert only by cast. The cost is six
type names and casts where these values meet `i32` and `i64`.

**D. C's names in extern declarations only**, each standing for an FC type
(`c_int` for `i32`). The trampoline takes the C spelling and converts by value,
so FC code never sees a new type. It settles callbacks but not pointers: an
`i32*` passed as `int *` still needs a cast, and an access through it breaks C's
aliasing rules where the two types differ.

**E. Leave it**, and document the workaround.

Choosing the trampoline's type from the header with `_Generic` was ruled out: it
needs the extern's whole C type, and FC declarations use `any*` for opaque
pointers such as `FILE*`.

### Precedents

From general knowledge; check before relying on the details.

- **Zig** has distinct primitives (`c_int`, `c_long`, `c_longlong`, ...) with the
  target's widths. Closest to C.
- **Rust** has aliases (`core::ffi::c_int` is `i32` on most targets). Aliases
  serve it because it emits no C and so meets no prototype, but code can build
  on one platform and fail on another.
- **Nim** emits C, as FC does. Its `cint` and `clonglong` carry the C spelling
  into the output. The nearest match for the mechanism.
- **Go** (cgo) has distinct `C.int` and `C.long`, always converted explicitly.

### Suggested direction

C. It covers all three cases, keeps the header check, and follows a rule FC
already has for target-defined widths. D is the fallback if six more types prove
too much.

It is not urgent. A search of the one-line extern declarations in `stdlib`,
`demos` and the sibling projects found one callback, `pthread_create`'s, which
has no integers in it, and no integer pointers. The first program to bind a
`long long` callback, or a DOS or embedded program calling `qsort`, raises the
priority.

To settle first:

1. Do the C types convert only by cast, as `isize` does, or widen where C
   guarantees it (`i16` to `c_int`, `i32` to `c_longlong`)?
2. Are they ordinary types, usable in FC structs and generics, or only in
   externs and locals? Pointers need at least locals (`let mut n = default(c_int)`).
3. Do literals take a suffix, or is it `(c_int) 5`?
4. Does `i32` stay legal for a header's `int`? By value it is harmless and every
   existing binding does it, so probably yes.
5. Does a variadic `%d` then want `c_int`?
6. Should `c_char`, `c_short` and `c_size_t` exist? `char`, `i16` and `usize`
   seem to cover them.

Done when the 9 callback tests are off the DOS list (rewritten to use `c_int`),
and new tests cover a `long long` callback, pointer and struct field under clang
and the native backend.
