# What writing fq turned up

Every place FC got in the way while writing fq, as of 2026-12-24, worst first
within each group. The snippets are complete enough to try. Items marked
**Fixed** have been since; they are described as fq met them.

## Compiler bugs

### 1. An unrelated `if` or `match` can set a recursive function's return type

**Fixed.**

```fc
let f = (n: i32) ->
    let pick = if n > 3 then 1i64 else 2i64
    if n == 0 then true else f(n - 1)
// error: if branches have different types: bool vs i64
```

While a recursive function's return type is unknown, the checker takes it from
the first branch it sees with a type, in *any* `if` or `match`, not only one
whose value the function returns. So `pick` decides that `f` returns `i64`.
An `if` passed as an argument does it too. The error points at correct code.
Three functions in fq met this. The cause is that `maybe_anchor_recursive` in
`src/pass2.c` is called without regard to tail position.

### 2. After one real error, matching types are reported as different

**Fixed.**

```fc
import array_list from std::data
let put = (out: array_list<u8>*, s: const str) ->
    for b in s do array_list.add(out, b)
let w = (out: array_list<u8>*) -> put(out, 1)      // the real error
let v = (out: array_list<u8>*) -> put(out, "a")
// error: argument 1: expected std::data.array_list<u8>*, got std::data.array_list<u8>*
```

Correct programs are unaffected, but one mistake in `json.fc` printed 17
errors, 16 of them like this.

### 3. A slice view made in a loop counts as stack memory

**Fixed**, and for an address, such as `p = &node.next`, too.

```fc
let f = (mem: allocator) ->
    let mut buf = alloc(u8[] { len = 600 }, mem)!
    for i in 0..3 do
        buf = u8[] { ptr = buf.ptr, len = 7 }
    buf
// error: cannot return stack-allocated str from function
```

The pointer is to heap memory, and the same assignment outside the loop is
accepted. This turned up in fixing item 7.

## The standard library

### 4. `slice` functions refuse most structs

**Fixed.** `const` now covers only the reference it is written on, so an
element read out of a `const 'a[]` is an ordinary value.

```fc
struct person =
    name: str
    age: i32
let ages = slice.map(people, (p: person) -> p.age)
// error: cannot copy person out of read-only storage: its member 'name' is a writable reference
```

The functions take `const 'a[]`, and a struct with any writable reference in
it cannot be read out of one. That is any struct with a `str`, a slice or a
pointer field. The same call works for a `str[]`, and for an
`array_list<person>`.

### 5. `array_list` and `hash_dict` refuse a read-only container

**Fixed.** The functions that only read take a `const` container, and the cast
in `object.find` is gone.

```fc
let find = (d: const hash_dict<i32, i32>*) -> hash_dict.try_get(d, 1)
// error: expected hash_dict<'a, 'b>*, got const hash_dict<i32, i32>*
```

Nor did `array_list.len` take one. Items 4 and 5 closed in from both sides:
writable data did not go through `slice`, and read-only data did not go
through the containers.

Two conversions that lose nothing were refused as well:
`str!` to `const str!`, though `str?` to `const str?` was accepted, and a
callback that takes a `const str` where one taking a `str` is expected.

### 6. `slice.sort` is quadratic on sorted input, then overflows the stack

**Fixed.** It is a stable merge sort now, still in place, and fq uses it.

The pivot is the last element. Sorting 80,000 `i32`s already in order took
1.35 s, and 160,000 crashed. It is also not stable, which `sort_by` needs. fq
had its own merge sort.

### 7. `io.read_all` goes wrong on anything that is not a plain file

**Fixed.** `io.read` is as it was, and fq still reads standard input itself,
since `read_all` takes a path.

- On a directory it aborts the program, trying to allocate the "size".
- On `/proc/self/status` it gives `ok` and an empty string.
- On a pipe it fails, so it cannot read standard input.

`io.read` returns 0 both at the end and on an error. fq calls `read_char`
afterwards to tell which it was.

### 8. Missing, and written again here

- Appending a slice to an `array_list`. It is most of what a string builder
  is. **Fixed**: `array_list.add_all`, which fq uses.
- A hash for strings, to key a `hash_dict` by the most usual key. **Fixed**
  for every type: `hash(x)` is built in, and `hash_dict.make<const str, i64>()`
  uses it and `==`.
- Ordering two strings. **Fixed** for every type: `<` works on them, and
  `compare(a, b)` is built in.
- The shortest digits that read back as the same `f64`. `%g` does not do it,
  though the spec's table said "shortest representation" (now corrected). The
  layout is JSON's concern, so it stays here, in `json.write_number`.

## The language

### 9. Every cycle of calls needs its own anchor

**Fixed.** The types of functions that call each other are found together, in
any order, and fq's parser needs no check for their sake.

```fc
let expr = (n: i32) ->
    let f = postfix(n)
    f + 1
let postfix = (n: i32) ->
    let f = term(n)
    if n > 3 then f + brackets(n) else f
let term = (n: i32) ->
    if n == 0 then return 1
    let v = expr(n - 1)
    v
let brackets = (n: i32) ->
    if n == 9 then return 2
    let v = expr(n - 1)
    v
// error: cannot bind 'v': it depends on a recursive call made before a base case
```

A person can read off every type here. The compiler started the group at one
function with a base case, `term`, and `expr → postfix → brackets → expr`
does not go through it. Each function in a recursive-descent parser starts by
calling the next, so real ones have many such cycles. Three of fq's parsing
functions needed the check they started with to state their return type. It was
hard to find out which ones needed it: the errors, 16 at once, landed on the
uses and not on the functions that lacked an anchor.

### 10. A lambda with a block body cannot be an argument

**Fixed.** Layout was off inside parentheses, so the body had to be a single
expression. Anything longer got a name first and was then passed, which put
the code in the reverse of the order it runs. A line that ends with `->`
inside brackets now opens a block there, as it does anywhere else. The four
places in `eval.fc` that worked around it now read in the order they run.

### 11. An error carries only a number

**Fixed**, in fq. Nearly every failure in fq has something to say: a
position, a name, the two values that could not be added. The message goes in
the struct that is passed everywhere, which is how the spec says detail
travels. That part is right for fq. The struct is passed for its allocator
anyway, and the message lives as long as the arena its owner chose.

What grated was making each error. fq had 56 of these, with the function
twice for a second type:

```fc
| _ -> err(json, fail(m, "Repeat string result too long"))
```

`fail` returned the code. Returning the whole result takes a type argument:

```fc
let fail = <'a>(m: machine*, message: const str) ->
    m.message = message
    err('a, eval_error.failed)

| _ -> fail<json>(m, "Repeat string result too long")
```

It is also the only place that makes that error, so there is none without a
message. `fail<void>` was refused, because `void` could not be a type argument
though `void!` is a type like any other. It can be now, where the instance
needs no value of it.

### 12. Smaller

- `match` on an `if` whose branches have different types got a second error,
  that every path through it diverges. **Fixed.**
- Alternatives in a pattern could not bind, so `{ null, x } | { x, null } -> x`
  was two arms. **Fixed.**
- A whole-number literal does not take the other side's type:
  `if at < 0 then 0 else at` is an error for an `i64`, and `c - 'a' + 10`
  is an `i32`. **As intended:** branches match exactly and a type never flows
  into a literal from beside it, so the literal says its type, `0i64`. fq
  needed that in one branch.
- There was no string literal over several lines, so the usage text was an
  array. **Fixed.**

## Errors that misled (fixed)

`map(xs, (x) -> x + 1)` was answered with pointer field access, and
`union u = | a | b` with "must declare at least one variant". They now say
that the parameter needs a type, and that each variant goes on its own line.

## What went well

- Once `eval.fc` compiled, 700 lines of closures and results, it was nearly
  right: the test cases found one mistake, in what `.[].a?` means. 30,000
  random documents compared with Python's `json`, under the sanitizers, found
  none.
- Closures that capture freely, passed down and never stored, are a good fit
  for an evaluator, and cost no allocation.
- `?` on `void!` made errors and early exits the same small mechanism.
- Exhaustive `match` caught every place to change when `index` gained a field.
- Allocators as a last argument: one arena per input, and nothing to free.
- The compiler refused a stack-allocated empty array on its way out of a
  function.
- `fcc --native`, gcc and clang agreed on every test.
- It is quick: a 21 MB file of 200,000 documents is read and written in 0.20 s
  and 23 MB of memory, where Python takes 0.67 s.
