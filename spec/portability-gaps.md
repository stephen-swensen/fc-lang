# Portability gaps

Places where the emitted C does not build, or does not behave, on a target FC
means to support. Found by `make test-dos` (DJGPP gcc 12.2, DOSBox 0.74) on
2026-12-16. The tests each gap fails are listed under it in
`tests/dos/expected_failures.txt`; a fix takes them off that list.

## Integer types C spells differently

FC's `i32` and `i64` are emitted as `int32_t` and `int64_t`. Which C type each
of those names is the platform's choice, and C keeps two integer types of one
size distinct behind a pointer. So where a C header says `int`, `long` or
`long long`, an FC function passed as a callback, or an `i32*` or `i64*`
argument, may not match it. A value passed directly converts and is not
affected.

**DJGPP: `int32_t` is `long`.** 9 tests. newlib targets are reported to define
it the same way; not checked here.

```fc
module c from "stdlib.h" =
    extern qsort: (any*, usize, usize, (const any*, const any*) -> i32) -> void
```

Passing an FC comparison function to it gives `-Wincompatible-pointer-types`: a
warning under gcc 12, an error under the suite's `-Werror` (and by default from
gcc 14).

**x86-64 Linux: `int64_t` is `long`**, so a header that says `long long` does
not match an `i64`:

```c
long long apply_ll(long long (*f)(long long), long long x);
void fill(long long *p);
```

Declared with `(i64) -> i64` and `i64*`, the callback is a warning under
gcc 13 and an error under clang 18 with no flags; the pointer is a warning under
both. No test covers it.

FC has no type that means C's `int` or `long long`, so there is no spelling the
program can use instead. The fix is a design question, what an extern's `i32`
promises about the C type, not only a codegen change: a cast at the boundary
would silence the mismatch, and with it the C compiler's check of the extern
declaration against the header.

The same difference makes `printf("%d", x)` with an `i32` warn under DJGPP (3
tests). That one is the calling program's format string.
