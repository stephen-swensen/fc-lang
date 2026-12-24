# Portability gaps

Places where the emitted C does not build, or does not behave, on a target FC
means to support. Found by `make test-dos` (DJGPP gcc 12.2, DOSBox 0.74) on
2026-12-16. The tests each gap fails are listed under it in
`tests/dos/expected_failures.txt`; a fix takes them off that list.

## Integer types C spells differently

Settled: FC adds no types for C's integers. A binding uses `any*` where C's type
is spelled otherwise than FC's, and `#if` for the size of `long`. What would
reopen it is under "Declined" below.

### Which types match

`i32` and `i64` are emitted as `int32_t` and `int64_t`, and the platform
chooses which C type each of those names. C keeps `int`, `long` and `long long`
distinct even when two have the same size.

**By value there is no gap.** C converts arguments, results and fields, so `i32`
serves for an `int` everywhere. A value too big for the header's type is cut
down silently, so the size still has to be right.

**Behind a pointer, or in a callback's signature, nothing converts**, and the
types have to be the same one:

| Target | `int` | `long` | `long long` |
|---|---|---|---|
| x86-64 Linux | `i32` | `i64` | `any*` (64 bits) |
| macOS arm64 | `i32` | `any*` (64 bits) | `i64` |
| Windows x64 (MinGW) | `i32` | `any*` (32 bits) | `i64` |
| DJGPP | `any*` (32 bits) | `i32` | `i64` |

There are three C types and two FC sizes to cover them, so each target has one
left over. DJGPP and MinGW were checked with their compilers. newlib targets are
reported to make `int32_t` a `long` too; not checked. Where `int` is 16 bits
(AVR, MSP430) it is `i16` that has its size.

A mismatch is not silent in C: gcc 12 and 13 warn, gcc 14 makes it an error, and
clang 18 makes a callback an error and a data pointer a warning. The native
backend accepts it, since it never compares a declaration with the header.

### The rule for a binding

1. **`any*` gets past the spelling**, when the size is right. A callback goes
   through its C function pointer type, which still checks the function against
   what the cast says:

   ```fc
   extern qsort: (any*, usize, usize, any*) -> void
   ...
   libc.qsort(xs.ptr, n, size, (any*) (extern (const any*, const any*) -> i32) cmp)
   ```

   A data pointer converts to `any*` by itself. A field of an extern struct is
   declared the same way.
2. **`#if` picks the size.** Only `long` changes size between these targets: 32
   bits on Windows and DJGPP, 64 on Linux and macOS. For a `long*` that is right
   on all of them, declare the parameter `any*` once and choose the type of the
   variable it points to with `#if`. The wrong size through `any*` is silent:
   Windows fills half of an `i64`.
3. A binding for targets where the table names an FC type can use that type, with
   `#if` between them (`i32*` for DJGPP's `long*`, `i64*` for Linux's), and keeps
   the C compiler's check.

What `any*` gives up:

- The C compiler does not check that argument against the header.
- C's aliasing rules treat `long` and `long long` as different types, so sharing
  memory between them is undefined where the optimizer sees both sides (a
  function defined in a header, link-time optimization). A library compiled on
  its own is safe in practice.

`printf("%d", x)` with an `i32` warns under DJGPP for the same reason (3 tests).
That one is the calling program's format string.

### Byte pointers

These do not have the gap. FC's `u8*` stands for both `char*` and
`unsigned char*`, and the emitted C passes it through `void*`, in parameters,
fields and callback signatures, so either compiles; what is lost is the check of
that pointer against the header. C lets character types alias anything. The
exception is the address of a `char*` field, `&s.p`, which is a `char**` that no
`u8**` fits. The same cast is not used for integers, because it would hide a
pointer of the wrong size.

### Declined

- **C's integer types in FC** (`c_int`, `c_long`, `c_longlong` and the unsigned
  ones, distinct as Zig's are). They would add checking and convenience, not
  anything a program cannot express, for six type names and a cast wherever one
  meets `i32` or `i64`. A search of the one-line extern declarations in `stdlib`,
  `demos` and the sibling projects found no integer pointers, and one callback,
  `pthread_create`'s, which has no integers in it. If a real binding makes `any*`
  or `#if` painful, start with `c_long` alone: it is the one whose size changes,
  and so the one a program can get wrong silently.
- **C's names in extern declarations only**, each standing for an FC type. It
  settles callbacks but not pointers.
- **Casting every integer pointer and callback at the boundary.** It removes the
  C compiler's check from the declarations that match as well.
- **Emitting `i32` as `int`.** It moves DJGPP's mismatch to headers that say
  `int32_t`, and does nothing for `long long` on Linux.
