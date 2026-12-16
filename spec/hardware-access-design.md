# Direct hardware access: `volatile`, inline asm, packed and bit layouts

*Proposal, 2026-12-05; accepted as recommended and implemented 2026-12-06. The
rules are in `fc-spec.html` (§Packed structs, §Bit-layout structs, §Volatile
Access, §Inline Assembly), stated there on their own terms; this file keeps the
precedents and the reasoning. Where the implementation differs from the
proposal, see "As built" at the end.*

## The gap, and the shape of the answer

FC's machine model is already explicit: exact-width integers, defined
two's-complement wrap, `size_of`/`align_of`, `bit_cast`, pointer arithmetic,
`(u8*) 0xA0000usize` addresses whose writes the module-constant freeze leaves
alone, and acquire/release atomics. Three tools for touching hardware are
missing, and today each one forces a C header into the project:

| Need | Typical use | Today |
|---|---|---|
| **volatile access** | MMIO registers, memory an interrupt changes (DOS BIOS tick counter, keyboard buffer), polling flags set by signal handlers | a C helper, or a C-side `volatile` |
| **inline assembly** | port I/O (`in`/`out`), `cli`/`sti`, `int 10h`, `rdtsc`, `cpuid`, `wfi`, barriers | a C `static inline` wrapper per instruction |
| **packed and bit layouts** | file and wire headers (BMP, WAV, VESA info block), descriptor tables, register fields | a C header with `__attribute__((packed))` or bit fields, mirrored as an `extern struct` |

The proposal adds four things, each modelled on a pattern FC already has:

| Feature | Spelling | FC precedent it follows |
|---|---|---|
| volatile access | `volatile_load(p)`, `volatile_store(p, v)` | the atomics: builtins through a plain pointer, **no new type qualifier** |
| inline asm | `asm("inb %w1, %b0", out("a", u8), in("Nd", port))` | a builtin expression like `bit_cast(T, x)`, yielding a value (a tuple for several outputs) |
| byte-packed structs | `packed struct bmp_header =` | `extern struct`: an ordinary struct with a layout modifier |
| bit-layout structs | `struct pit_command of u8 =` with `mode: u8 at 1..4` | `enum E of u8`: the `of` clause names the representation |

No new type qualifier, no new kind of type, and three new keywords (`asm`,
`volatile_load`, `volatile_store`); `packed` and `at` are contextual like `of`.
Everything lowers to plain GCC-dialect C11, which is already FC's platform
contract. The native backend supports all four (§Native backend).

The proof is a DOS demo, `demos/flasma`, written entirely in FC with no C file.
It uses all four features. Its emitted C was prototyped by hand
before writing this (§Demo).

---

## 1. Volatile access

### Precedents

- **C**: `volatile` is a type qualifier on objects and pointees. Its
  well-known problems come from being a type: volatile locals, volatile struct
  copies of unclear width, `x++` on a volatile being a hidden read-modify-write
  (C++20 deprecated most of these), casting volatile away being UB, and
  decades of `volatile` misused as a threading primitive.
- **Zig**: `*volatile T` is a *pointer* qualifier only (no volatile
  variables), and coerces from `*T`. Cleaner than C, but still a type axis.
- **Rust**: no volatile type. `ptr::read_volatile(p)` and
  `ptr::write_volatile(p, v)` are access functions. Type-level wrappers
  (`VolatileCell`) live in libraries.
- **Linux kernel**: access functions (`readl`/`writel`,
  `READ_ONCE`/`WRITE_ONCE`), and the documented position that "volatile is a
  property of the access, not the object" ("volatile considered harmful").
- **FC itself**: the atomics already made this choice. "Both builtins operate
  through a pointer to a plain object — there is no atomic type." FC's `const`
  machinery (container versus element const, `type_ident_eq` typedef naming)
  shows what a second qualifier axis would cost.

**Recommendation: Rust's and the kernel's model, spelled like FC's atomics.**

### Rules

```fc
let v = volatile_load(p)       // one read of *p, of exactly its width
volatile_store(p, v)           // one write
```

- `p` is a `T*` (or `const T*` for a load). Storing through a `const`
  pointer is a compile error, as for atomics.
- The pointee is an integer (`i8`–`u64`, `isize`, `usize`), `bool`, or a
  bit-layout struct (§4). Others are compile errors, with the atomics'
  wording. Floats, pointers and ordinary structs are left out to start with,
  as the atomics left them out. Registers are integers.
- `v` widens to the pointee under the lossless-widening rules.
- **Semantics** are C's volatile access. Each access happens exactly once,
  and volatile accesses happen in program order relative to each other. None
  is merged, split into smaller accesses, elided, invented or reordered past
  another volatile access. This does **not** make the access atomic, and it
  does not order it against plain accesses or other threads. Use the atomics
  for that. A 64-bit volatile access on a 16-bit target is still several bus
  cycles.
- A framebuffer usually does **not** need volatile. Stores to memory the
  compiler can't see through are already kept. Volatile is for memory whose
  *value* changes outside the program (a register, a BIOS counter) or where
  the *access itself* has an effect (a FIFO read). The spec should say so, so
  that people don't write 64000 volatile byte stores per frame.

### Why it matters: one line of C at `-O2`

This is the BIOS tick wait that every DOS program writes, as plain and as
volatile loads (host gcc 13, `-O2`, measured):

```c
uint32_t wait_plain(const uint32_t *t)    { uint32_t s = *t; while (*t == s) {} return *t; }
```
```asm
wait_plain:
        jmp  .L2          ; .L2: jmp .L2 — the load was hoisted; this never returns
```
The volatile version keeps `movl (%rdi), %eax` inside the loop.

### Emission

```fc
let ticks = (const u32*) (bda + 0x46Cusize)
let t0 = volatile_load(ticks)
```
```c
const uint32_t t0 = (*(volatile const uint32_t *)(ticks));
volatile_store(p, v)  →  (*(volatile uint32_t *)(p) = (v))
```
The pointee's C type is written out (`emit_type`), as the atomics' static
assert already does. Register blocks follow from FC's existing `.` dereference
and address-of:

```fc
struct uart_regs =
    data: u32
    status: uart_status          // a bit-layout struct of u32, §4
    control: u32

let uart0 = (uart_regs*) 0x4000C000usize     // module constant; the freeze stops at the held address

let put = (c: u8) ->
    loop
        if volatile_load(&uart0.status).tx_full then continue else break
    volatile_store(&uart0.data, c)
```

---

## 2. Inline assembly

### Precedents

- **GCC extended asm** (C, also clang): `__asm__ volatile("outb %0, %1" : :
  "a"(v), "Nd"(port) : "memory")`. Operands are bound by constraint letters,
  and the template is opaque text. FC already requires a GCC-compatible C
  compiler, so it can pass this through.
- **Rust** `asm!`: `asm!("out dx, al", in("dx") port, in("al") v)`. It uses
  direction keywords (`in`, `out`, `inout`) instead of `=`/`+` prefixes, and
  joins several template strings with newlines. It is volatile and clobbers
  memory by default; `pure`, `nomem` and `readonly` are opt-outs.
- **Zig**: GCC's model with named operands, and `asm volatile (...) -> T`
  yields one output as the expression's value.
- **Go, Hare, Odin**: no inline asm. They use separate `.s` files or
  intrinsics. FC can already do that through `extern`, but each instruction
  then needs its own wrapper.
- **Nim**: passes `asm """..."""` through to the C compiler.

FC's backend is GCC-dialect C, so the operand model should be GCC's: anything
else would be a translation layer that leaks. From Rust it takes direction
keywords, joined template lines, and safe defaults. From Zig it takes outputs
as values, which here are returned as a tuple.

### Form

```fc
asm(template_line, …, operand, …)
```

- **Template**: one or more leading string literals, joined with `"\n\t"`
  (one instruction per string, as in Rust). They must be plain literals:
  interpolation, `#flag` and `#embed` are compile errors. The template is
  **GCC's template text**. `%0`, `%b0`, `%w1` and `%%eax` mean what GCC's
  documentation says: a `%` is literal in any FC string unless it begins a
  `%spec{` segment, and a template can't interpolate. FC's backslash escapes
  (`\n`, `\t`, `\xNN`, `\%`) still apply.
- **Operands**, in this order (so GCC's positional numbering is exactly the
  written order):
  - `out(c, T)`: a fresh output of type `T`, and its value is the result.
  - `inout(c, e)`: starts as `e` and yields its final value. GCC's `+`.
  - `in(c, e)`: an input.
  - `clobber(r)`: a register the instruction destroys.

  `c` is a GCC constraint **without** its direction prefix: FC adds `=` or
  `+` from the operand kind, so a constraint starting with `=` or `+` is an
  error. Early-clobber stays the user's (`out("&r", u32)`).
- **Value**: none of `out`/`inout` gives `void`, one gives its type, and
  several give a tuple in written order. FC needs no output lvalues, so no
  address-of and no escape analysis is involved.
- **Operand types**: integers, floats, `char`, pointers, `any*` and
  bit-layout structs in both directions, plus `bool` and enums as inputs
  only. An output can't be `bool` or an enum for the reason `bit_cast`
  excludes them: an instruction can't be trusted to produce one of their few
  valid bit patterns. Slices, options and structs are rejected (bind their
  parts first).
- **Always `volatile` and always clobbering `"memory"` and `"cc"`.** An FC
  asm is never deleted, merged or moved across memory accesses. This is
  Rust's safe default, without the opt-outs yet (add `pure`/`nomem` only if a
  measured program needs them; see *Don't duplicate the C optimizer*). Writing
  `clobber("memory")` or `clobber("cc")` is an error, like a redundant
  `unguarded`: "a marker that would change nothing is a compile error".
- **Evaluation order**: inputs are evaluated left to right (FC's rule, which
  C asm operands don't promise). An input that is a compile-time constant is
  passed as a literal, because immediate constraints (`i`, `n`, the `N` in
  `Nd`) require it even at `-O0`.
- **Not in v1**: `asm goto`, file-scope asm, named operands (`%[x]`), and
  interrupt-handler prologues. FC functions can already be handed to a
  toolchain's ISR wrapper (djgpp's `_go32_dpmi_allocate_iret_wrapper`). An
  `interrupt` function attribute would be a separate design.

### Examples and emitted C

```fc
let outb = (port: u16, v: u8) -> asm("outb %b0, %w1", in("a", v), in("Nd", port))
let inb  = (port: u16) -> asm("inb %w1, %b0", out("a", u8), in("Nd", port))
// BIOS, via the DPMI host. int 10h may change AX, so AX is inout, not in:
// telling GCC a destroyed register is a pure input is the classic asm bug.
let set_video_mode = (mode: u16) -> let _ = asm("int $0x10", inout("a", mode))
let { lo, hi } = asm("rdtsc", out("a", u32), out("d", u32))
let { a, b, c, d } = asm("cpuid", out("a", u32), out("b", u32), out("c", u32), out("d", u32),
                         in("a", leaf), in("c", 0u32))
let sum = asm("addl %1, %0", inout("r", x), in("r", y))
```
```c
/* inb */
({ uint16_t _a0 = (port); uint8_t _o0;
   __asm__ __volatile__("inb %w1, %b0" : "=a"(_o0) : "Nd"(_a0) : "memory", "cc"); _o0; })
/* rdtsc: a tuple */
({ uint32_t _o0, _o1; __asm__ __volatile__("rdtsc" : "=a"(_o0), "=d"(_o1) : : "memory", "cc");
   (fc_tuple_u32_u32){ _o0, _o1 }; })
```

Templates are target-specific, so portable programs select them with `#if arch
== "x86_64"` or `--flag dos`, as they already select extern bindings.

---

## 3. Byte-packed structs

### Precedents

- **C**: `__attribute__((packed))` or `#pragma pack`. A pointer to a packed
  member is unaligned, which is UB on strict targets; gcc warns with
  `-Waddress-of-packed-member`.
- **Rust**: `#[repr(C, packed)]`. Taking a reference to a packed field is an
  error (E0793), so you copy the field out (`{ s.f }`) or take a raw unaligned
  pointer.
- **Zig**: `extern struct` has the C layout. `packed struct` is bit-exact and
  backed by an integer, so it is really §4. Odin has `#packed`.
- **FC today**: an `extern struct` mirrors a packed C header type, and every
  struct feature works, but `&h.field` fails in the C compiler under
  `-Werror` (spec §Packed extern structs). The TODO asks to move that check
  into FC.

### Rules

```fc
packed struct bmp_file_header =
    magic: u16
    file_size: u32      // offset 2: unaligned
    reserved: u32
    pixel_offset: u32

static_assert(size_of(bmp_file_header) == 14, "BMP file header is 14 bytes")
```

- `packed` is contextual: it is a keyword only before `struct` (the spec
  itself has `let packed = …`). It modifies an ordinary FC struct, so
  construction, field access, `default`, `==`, destructuring, generics and
  by-value passing all work unchanged. Fields are in declared order with no
  padding, `align_of` is 1, and `size_of` is the sum of the field sizes.
- **`&s.field` is a compile error unless the field's alignment is 1**
  (`u8`, `i8`, `bool`, `char`, a packed struct, a bit-layout struct of `u8`).
  The error suggests copying the field to a local. The same rule covers a
  **fixed-array field**, whose slice view carries a `.ptr`: `u8[N]` is
  allowed, `u16[N]` is rejected, because every element access would go
  through a misaligned `u16*`. FC checks this itself; it is no longer left to
  `-Werror`.
- `&s` for the whole struct is fine (alignment 1). Overlaying one on a byte
  buffer, `(bmp_file_header*) buf.ptr`, is now alignment-correct.
- Byte order is the target's own. This should be stated plainly: a packed
  struct overlaid on a file format is the program's endianness assumption,
  just as in C. The portable alternative remains explicit shifts (spec
  §bit_cast). BMP is little-endian, as x86 and ARM are; m68k is not.
- Emits `struct __attribute__((packed)) fc_…`. The native backend lays the
  struct out itself and uses unaligned loads and stores, which x86-64
  allows.

---

## 4. Bit-layout structs

### Precedents

- **C bit fields**: allocation order, straddling, padding and the signedness
  of plain `int` fields are all **implementation-defined**. That is the
  opposite of FC's "defined by default", and it is why the current
  extern-struct route is only ever "what this compiler did".
- **Zig** `packed struct(u32)`: fields are packed LSB-first in declaration
  order into a backing integer, with arbitrary-width ints (`u3`). Defined
  layout; reserved bits need dummy fields.
- **Odin** `bit_field u32 { mode: u8 | 3, … }`: declaration order and
  widths, with a backing integer.
- **C3** `bitstruct reg : uint { uint mode : 1..3; bool en : 0; }`:
  **explicit bit positions**, so it reads like the datasheet, and gaps are
  just reserved bits.
- **Rust**: none in the language (the `bitfield` and `modular-bitfield`
  crates).

**Recommendation: C3's explicit positions, with Zig's and Odin's backing
integer, spelled with FC's `of` clause from enums.** Explicit positions win for
hardware: a datasheet gives positions, registers have reserved gaps, and the
declaration can be checked against the datasheet line by line. FC has no `u3`,
so the position also gives the width.

### Rules

```fc
struct pit_command of u8 =        // the PIT's mode/command register, port 43h
    bcd: bool at 0
    mode: u8 at 1..4               // bits 1, 2, 3 (half-open, like every FC range)
    access: u8 at 4..6
    channel: u8 at 6..8

struct vga_input_status of u8 =    // port 3DAh
    display_disabled: bool at 0
    vretrace: bool at 3            // bits 1, 2, 4..7 are reserved: uncovered, no field
```

- **Declaration**: `struct name of R =`, where `R` is `u8`–`u64` or
  `i8`–`i64` (not `isize`/`usize`, for the same layout-contract reason as
  enums). Each field is `name: T at k` (one bit) or `name: T at lo..hi`
  (half-open). `T` is an integer type wide enough for the range, or `bool`
  for a single bit. Signed fields sign-extend on read. Overlapping ranges,
  ranges outside `R`, and a `T` too narrow for its range are compile errors.
  `of` and `at` are contextual.
- **Representation**: exactly `R`, and bit 0 is the least significant bit of
  the *value*, whatever the byte order. `size_of` and `align_of` are `R`'s.
  In C it is `typedef R fc_…`, so it passes to and from C as the integer,
  with no ABI question.
- **Operations**, struct-like:
  - Literals: `pit_command { channel = 0u8, access = 3u8, mode = 2u8 }`, with
    omitted fields and uncovered bits set to zero.
  - Field reads `c.mode` and field writes `c.mode = 3u8` (the usual let/mut
    root rule, and writes through a `pit_command*`). A write is a
    read-modify-write of the whole integer, so other fields and reserved bits
    keep their values.
  - `==`, `default`, struct patterns and destructuring
    (`| { vretrace = true } -> …`), and use as a generic type argument.
- **Conversions**: `bit_cast(u8, c)` and `bit_cast(pit_command, raw)`. This
  fits `bit_cast`'s own rule, because every bit pattern of `R` is a valid
  value. That is also why enum fields aren't in v1: they would make some
  patterns invalid. They can follow later through `enum_of`.
- **A value that doesn't fit its field**: a literal that doesn't fit is a
  compile error. A runtime value that doesn't fit **aborts**
  (`file.fc:N: 9 does not fit the 3-bit field mode`). This is spec §Fixed-Size
  Inline Arrays' rule: "an operation that spells its bound at the use site
  clips to it; an operation that doesn't never silently loses data". The
  width is declared far from the assignment, so a silent truncation would be a
  hidden loss. Truncating on purpose is spelled `c.mode = v & 7u8`, which the
  C optimizer then proves in range. The check is a guard: `unguarded` drops
  it, and the value is still masked, so a neighbouring field is never
  corrupted.
- **Not addressable**: `&c.mode` is a compile error, as for C bit fields.
- **Pairs with volatile**: a bit-layout struct is a valid
  `volatile_load`/`volatile_store` pointee and asm operand, which is what makes
  register code read well:

```fc
let in_retrace = () -> bit_cast(vga_input_status, inb(0x3DAu16)).vretrace
```

**Emission** (`c.mode = v` on a `u8` backing):
```c
c = (uint8_t)((c & ~(uint8_t)0x0E) | (uint8_t)(((v) & 0x07u) << 1));   /* after the fits-guard on v */
/* read c.mode */  (uint8_t)(((c) >> 1) & 0x07u)
```

---

## Native backend

The native backend (`--native`) must mean exactly what the C build means.

- **volatile**: x86gen never caches memory in registers, so a volatile access
  is its ordinary load or store, the same treatment the atomics' load gets
  today.
- **packed**: x86gen's layout computes the offsets without padding and uses
  unaligned moves.
- **bit layouts**: shift-and-mask sequences, as for any integer.
- **asm**: x86gen has no assembler for GCC templates, and shouldn't grow one.
  It **outlines each asm site into the C shim** it already compiles through
  `cc` for local-header externs, a cached object merged into the output.
  Each site becomes `void fc_asm_N(T0 *o0, …, U0 a0, …) { __asm__
  __volatile__(template : "=a"(*o0) … : … : "memory", "cc"); }`, with
  constant inputs written into the shim as literals. This preserves meaning
  because GCC's own asm contract lets an asm depend only on its operands, and
  the outlined call is itself a memory barrier. The cost is one indirect call
  per asm site, which is the native backend's normal price. Only host
  (x86-64) templates make sense there, the same as the C build run on the
  host.

## Tests

Each feature gets its own category (`volatile`, `asm`, `packed`,
`bit_layout`) and goes through both backends:

- **Happy paths**: every pointee and operand type, and every operand kind and
  output count (`void`, value, tuple). Packed struct `size_of`/offsets and
  struct literals; bit-layout read, write, round-trip `bit_cast`,
  sign-extension, reserved-bit preservation and patterns.
- **Errors**, each also reached indirectly (generic instantiation, imported
  module, nested module):
  - wrong pointees, and storing through a `const` pointer
  - `=`/`+` written in a constraint, operands out of order, a non-literal
    template, an interpolated template, `clobber("memory")`
  - `bool`/enum asm outputs
  - `&` on an unaligned packed field, and a `u16[N]` field in a packed struct
  - overlapping or out-of-range bit fields, an oversize literal, `&` on a bit
    field
- **Runtime guard**: a bit-field store of an out-of-range value aborts with
  the message, and `unguarded` masks instead.
- **Volatile at `-O2`** (`only_o2`): a `SIGALRM` handler sets a module
  `let mut` flag with `volatile_store`, and `main` polls it with
  `volatile_load`. An `ITIMER_VIRTUAL` watchdog kills the process after a
  few CPU-seconds, so a regression fails the test instead of hanging the
  suite. The plain-load version provably hangs (the `jmp .L2` above).
- **Asm on the host** (`#if arch == "x86_64"`): `rdtsc` is monotonic,
  `cpuid` leaf 0 gives a 12-byte vendor string, `inout` add, a register
  clobber that is honoured across a call, and an input evaluation-order test
  with side effects.
- **c_hygiene**: the emitted C stays `-Wall -Werror` clean under gcc and
  clang at both int widths, and a packed struct inside an ordinary one.
- **LSP**: hover and completion for the new builtins (`builtin_docs.inc`),
  and walker coverage (`lsp.c` cases).
- **Siblings**: the three new keywords are swept in wolf-fc, doom-fc,
  tutorials-fc and euler-fc before landing. Editors (`fc.vim`, the VS Code
  grammar) get the keywords.

## Demo: `demos/flasma`

The "f"-named demos are all raylib games. This one is a **DOS VGA plasma**,
the retro niche's own artifact, written entirely in FC with no `.c` or `.h`
file. It is built with `fcc --len-repr 32`, then djgpp `gcc -std=gnu11 -O2`,
and run in DOSBox with CWSDPMI (the wolf-fc kit's toolchain).

| Part | Feature |
|---|---|
| Mode 13h on, text mode back on exit: `int $0x10` | asm |
| Palette cycling, 768 DAC writes per frame to ports 3C8h/3C9h | asm (`outb`) |
| Vsync lock, polling port 3DAh: `bit_cast(vga_input_status, inb(…)).vretrace` | asm + bit layout |
| Frame timing, latching PIT channel 0 through port 43h with a `pit_command` | bit layout + asm |
| Timing and the quit key: the BIOS tick counter (46Ch) and keyboard buffer head/tail (41Ah/41Ch) | volatile |
| `F12` / `/shot` writes `SHOT.BMP`: VRAM and DAC read back, `bmp_file_header` + `bmp_info_header` | packed + volatile |

**Self-verifying**: `FLASMA /SHOT` renders a fixed number of frames, writes
`SHOT.BMP` from the *hardware's* state (VRAM and the DAC read back through
ports), restores text mode, prints frame timings, and exits. `check.sh` runs
it headless (`SDL_VIDEODRIVER=dummy dosbox …`) and compares the BMP against a
stored reference. This proves the asm, volatile and layout paths end to end on
period hardware semantics, not only on the host.

**Already de-risked.** The emitted C was hand-written in advance
(`int $0x10` through extended asm under CWSDPMI, `outb`/`inb` DAC write and
readback, 3DAh polling, a volatile BIOS-tick wait, a packed 14+40-byte BMP
header). It compiled under djgpp gcc 12.2 at `-O2 -Wall -Werror`, ran headless
in DOSBox, and produced a correct 320×200 8-bit `SHOT.BMP` (the XOR pattern
with the programmed palette).

## Phasing

Each phase lands with its tests, spec section and both backends, and leaves
`make check-full` green:

1. **volatile**: the smallest; it follows the atomics' code path almost line
   for line (lexer, parser, pass2 pointee check, codegen, x86gen, lsp, docs).
2. **asm**: parser and pass2 operand checks, codegen statement expression,
   and the x86gen shim outlining.
3. **packed struct**: the parser modifier, layout in types and x86gen, the
   address-of and fixed-array rule.
4. **bit-layout structs**: the largest (fields, literals, assignment guard,
   patterns, `bit_cast`, both backends).
5. **flasma** demo and `check.sh`; the spec's TODO item closes, and §Packed
   extern structs and §Bit fields gain a pointer to the native forms (the
   extern route stays, for mirroring C headers).

## Decisions for the user

1. **Volatile as access builtins, not a type qualifier**: recommended above.
2. **Asm templates are GCC's text verbatim** (FC's `\%` is the only
   percent escape, and a bare `%` is literal), so `%%eax` is written as in C.
3. **Asm is always volatile with `memory`+`cc` clobbers, with no opt-outs in
   v1.**
4. **Bit fields by explicit position** (`at lo..hi`, half-open) rather than
   by declaration order and width.
5. **An out-of-range bit-field store aborts** (a guard) rather than
   truncating silently.
6. **The demo targets DOS only** (DOSBox), with the host tests as the
   portable proof, versus also building a host-side variant.

## As built (2026-12-06)

All six decisions were accepted as recommended. Differences from the text
above:

- **Fixed arrays in packed structs**: the alignment-1 element rule also covers
  a fixed array inside an unpacked struct that a packed struct holds by value
  (`packed struct r = v: vec3` with `vec3 = xyz: f32[3]` is rejected), since
  its slice view would be just as misaligned.
- **Codegen inside packed structs**: an ordered store (a value with side
  effects) into a field of an unpacked struct that lies in a packed one
  addresses the field as bytes and copies the value in with `memcpy`, so the
  emitted C never forms a misaligned struct pointer.
- **asm inputs** are cast to their FC type in the emitted C (a literal, `true`,
  an enum constant and a promoted `u8 + u8` are `int` in C, which would pick
  `%eax` for `%al`), except under a memory-only constraint, which needs the
  lvalue.
- **Native asm shim**: each site's operands pass through one stack block
  (`fc_asm_N(unsigned char *block)`) rather than one pointer per operand.
- **Immediate-only constraints** (`i`, `n`, `I` through `P`, with modifiers)
  are checked by FC: such an input must be a compile-time constant and such
  an output is an error, reported at the operand instead of as the C
  compiler's "impossible constraint in 'asm'". The constants include enum
  variants, C constants, `size_of`, `align_of` and const type parameters, and
  the native shim writes each as a literal (it took only bare literals at
  first, so `in("i", mode.gfx)` worked in the C build but not natively).
- **Volatile test**: `tests/cases/volatile/signal_flag` runs in every tier, not
  only `-O2`: an `ITIMER_VIRTUAL` signal's FC handler sets the flag and an
  `alarm(10)` watchdog turns a hoisted load into a failure (verified: the
  plain-load version is killed after 10 s under gcc `-O2`).
- **Test categories**: `volatile`, `inline_asm`, `packed`, `bit_layout`.
- **System V ABI**: the native backend passes a packed struct with a misaligned
  field in memory, as gcc and clang do (checked against both).
- **Demo**: `demos/flasma/check.sh` compares the screenshot's SHA-256 with
  `shot.sha256` rather than storing a reference BMP.

