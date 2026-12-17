# Portability gaps

Places where the emitted C does not build, or does not behave, on a target FC
means to support. Found by `make test-dos` (DJGPP gcc 12.2, DOSBox 0.74) on
2026-12-16. The tests each gap fails are listed under it in
`tests/dos/expected_failures.txt`; a fix takes them off that list.

## Module constants are rejected by gcc 12

A global whose initializer nests one compound literal in another does not
compile: `error: initializer element is not constant`, with or without
`-Werror`. 13 tests.

```fc
struct box =
    x: i32[]

module m =
    let h = box { x = i32[] { 1, 2, 3 } }
```

emits

```c
static int32_t _fc_const_backing_0[] = {1, 2, 3};
fc__box const fc__m__h = (fc__box){ .x = (fc_slice_int32_t){ .ptr = _fc_const_backing_0, .len = 3 } };
```

gcc 13.3 and clang accept this; DJGPP's gcc 12.2 does not. C11 does not count
a compound literal as a constant expression, so accepting it is a compiler's
extension. gcc 12.2 accepts the line when either cast is gone, outer or inner,
so a static initializer can likely be written as a plain braced list at every
depth.

Not checked: whether a native Linux gcc 12 (Debian 12, for one) rejects it too.
Nothing in the DOS port suggests the behaviour is DJGPP's own.

## FC functions passed to C callbacks, where int32_t is long

DJGPP's `int32_t` is `long int`. It has the size of `int` but is a different
type, so an FC function returning `i32` does not match a C callback returning
`int`. 9 tests.

```fc
module c from "stdlib.h" =
    extern qsort: (any*, usize, usize, (const any*, const any*) -> i32) -> void
```

Passing an FC comparison function to it gives `-Wincompatible-pointer-types`: a
warning under gcc 12, an error under the suite's `-Werror` (and by default from
gcc 14). The same program builds cleanly where `int32_t` is `int`. FC has no
type that means C's `int`, so there is no spelling the program can use instead;
a fix is a design question (what an extern's `i32` promises about the C type),
not only a codegen change. newlib targets are reported to define `int32_t` the
same way; not checked here.

The same difference makes `printf("%d", x)` with an `i32` warn there (3 tests).
That one is the calling program's format string.
