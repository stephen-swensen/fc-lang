#!/usr/bin/env python3
"""Tests for `fcc --interactive`, the interactive session.

Two kinds of scenario:

- script(): a session whose stdin is not a terminal, so all of it is one
  input. The session's whole output (stdout and stderr together, in the order
  written) and its exit status must match exactly.
- Term: a session driven through a pseudo-terminal, as a person types into
  it: each input is sent when the prompt is up, and the lines the session
  shows must include the expected ones, in order.

Run by `make test-repl` (tests/repl/run_repl_tests.sh). Every scenario also
checks the session ended as expected; a timeout is a failure.
"""
import os, pty, re, resource, select, shutil, subprocess, sys, tempfile, textwrap, time

BIN = os.path.abspath(sys.argv[1])
TMP = tempfile.mkdtemp(prefix="fc_repl_")
passes = 0
failures = []


def check(name, cond, detail=""):
    global passes
    if cond:
        passes += 1
        print("  PASS  " + name)
    else:
        failures.append(name)
        print("  FAIL  " + name)
        if detail:
            print(textwrap.indent(detail, "        "))


def write(name, text):
    path = os.path.join(TMP, name)
    with open(path, "w") as f:
        f.write(textwrap.dedent(text))
    return path


def script(name, text, expect, status=0, args=(), dedent=True, env=None, cwd=None):
    """Enter `text` as one input (`dedent`ed as Python source is); the output
    must be `expect` exactly. `env` adds to the environment."""
    if dedent:
        text = textwrap.dedent(text)
    try:
        p = subprocess.run([BIN, "--interactive", *args], input=text.encode(),
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60,
                           env={**os.environ, **(env or {})}, cwd=cwd)
        out, code = p.stdout.decode(errors="replace"), p.returncode
    except subprocess.TimeoutExpired:
        out, code = "<timed out>", None
    want = textwrap.dedent(expect)
    check(name, out == want and code == status,
          "expected (exit %s):\n%s\ngot (exit %s):\n%s" % (status, want, code, out))


class Term:
    """A session in a pseudo-terminal."""

    PROMPT = b"\x1b[?2004h"     # the editor turns bracketed paste on at each prompt

    def __init__(self, args=()):
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            os.execv(BIN, [BIN, "--interactive", *args])
        self.out = b""
        self.prompts = 0
        self.patience = 30      # seconds to wait for a prompt
        self.status = None

    def _read(self, until, timeout=30):
        end = time.time() + timeout
        while not until() and time.time() < end:
            r, _, _ = select.select([self.fd], [], [], 0.1)
            if not r:
                continue
            try:
                data = os.read(self.fd, 65536)
            except OSError:
                return False
            if not data:
                return False
            self.out += data
        return until()

    def prompt(self):
        """Wait for the next prompt."""
        self.prompts += 1
        n = self.prompts
        return self._read(lambda: self.out.count(self.PROMPT) >= n, self.patience)

    def send(self, keys):
        """Wait for the prompt, then type `keys` (\\x03 is Ctrl+C, \\x04 Ctrl+D).
        Without one the session is over, and writing to it could block."""
        if self.prompt():
            os.write(self.fd, keys.encode())

    def paste(self, text):
        if self.prompt():
            os.write(self.fd, b"\x1b[200~" + text.encode() + b"\x1b[201~")

    def interrupt_after(self, seconds):
        """Press Ctrl+C while a statement runs."""
        time.sleep(seconds)
        os.write(self.fd, b"\x03")

    def finish(self):
        """Read to the end of the session; its exit status. A session still
        running after that is killed, with its holder (one process group),
        and has status None."""
        self._read(lambda: False, timeout=10)
        for _ in range(50):
            pid, st = os.waitpid(self.pid, os.WNOHANG)
            if pid:
                self.status = os.waitstatus_to_exitcode(st)
                break
            time.sleep(0.1)
        else:
            os.killpg(self.pid, 9)
            os.waitpid(self.pid, 0)
            self.status = None
        os.close(self.fd)
        return self.status

    def lines(self):
        """The lines as the terminal shows them: escapes dropped, and a line
        rewritten after a carriage return keeps its last version."""
        text = self.out.decode(errors="replace")
        text = re.sub(r"\x1b\[[0-9?;]*[A-Za-z~]", "", text)
        return [l.split("\r")[-1] if not l.endswith("\r") else l.rstrip("\r").split("\r")[-1]
                for l in text.split("\n")]

    def expect(self, name, wanted, status=0):
        """The session showed the `wanted` lines, in order, and ended with
        `status`."""
        shown = [l.rstrip() for l in self.lines()]
        pos, in_order = 0, True
        for w in wanted:
            try:
                pos = shown.index(w, pos) + 1
            except ValueError:
                in_order = False
                break
        check(name, in_order and self.status == status,
              "wanted, in order (exit %s):\n%s\nshown (exit %s):\n%s"
              % (status, "\n".join(wanted), self.status, "\n".join(shown)))


# ---------------------------------------------------------------------------
# Values, functions and statements
# ---------------------------------------------------------------------------

script("values, functions and statements", """\
    let x = 1 + 2
    let f = (n: i32) -> n * x
    f(5)
    it + 1
    let b = true
    let fl = 2.0
    let third = 1.0f32 / 3.0f32
    let big = 18446744073709551615u64
    let neg = -5i64
    let s = "a\\tb\\"c"
    let cs = c"hey"
    """, """\
    val x: i32 = 3
    val f: (i32) -> i32
    val it: i32 = 15
    val it: i32 = 16
    val b: bool = true
    val fl: f64 = 2.0
    val third: f32 = 0.33333334
    val big: u64 = 18446744073709551615
    val neg: i64 = -5
    val s: const str = "a\\tb\\"c"
    val cs: const cstr = c"hey"
    """)

script("a statement that yields no value binds nothing", """\
    5
    let mut c = 0
    c = c + 1
    it
    c
    """, """\
    val it: i32 = 5
    val c: i32 = 0
    val it: i32 = 5
    val it: i32 = 1
    """)

script("let _ runs its value and binds nothing, it included", """\
    import io from std::
    3
    let _ = 5
    let mut _ = 6
    let _ = io.write("ran\\n", stdout)
    let _ = (n: i32) -> n
    let _ = { 1, 2 }
    it
    """, """\
    val it: i32 = 3
    ran
    val it: i32 = 3
    """)

script("let _ makes no name _", "let _ = 5\n_\n", """\
    stdin:2:1: error: '_' binds nothing, so it cannot be read; give the value a name to use it
    """, status=1)

script("a parameter default is filled in by later inputs' calls", """\
    let add = (x: i32, by: i32 = 5) -> x + by
    add(1)
    add(1, 1)
    let run = (x: i32, f: (i32) -> i32 = (n: i32) -> add(n)) -> f(x)
    run(2)
    run(3)
    let first = (xs: 'a[], x: 'a = default('a)) -> if xs.len > 0 then xs[0] else x
    first(f64[] {})
    """, """\
    val add: (i32, i32) -> i32
    val it: i32 = 6
    val it: i32 = 2
    val run: (i32, (i32) -> i32) -> i32
    val it: i32 = 7
    val it: i32 = 8
    val first: ('a[], 'a) -> 'a
    val it: f64 = 0.0
    """)

script("a name declared again shadows; what used the old one keeps it", """\
    let x = 10
    let getx = () -> x
    let x = 20
    getx()
    x
    let x = x + 1
    let sq = (n: i32) -> n * n
    let use_sq = () -> sq(3)
    let sq = (n: i32) -> n + 1000
    use_sq()
    sq(3)
    """, """\
    val x: i32 = 10
    val getx: () -> i32
    val x: i32 = 20
    val it: i32 = 10
    val it: i32 = 20
    val x: i32 = 21
    val sq: (i32) -> i32
    val use_sq: () -> i32
    val sq: (i32) -> i32
    val it: i32 = 9
    val it: i32 = 1003
    """)

script("a function sees a let mut's assignments", """\
    let mut count = 0
    let bump = () -> count = count + 1
    bump()
    bump()
    count
    let fact = (n: i64) -> if n <= 1 then 1i64 else n * fact(n - 1)
    fact(20)
    """, """\
    val count: i32 = 0
    val bump: () -> void
    val it: i32 = 2
    val fact: (i64) -> i64
    val it: i64 = 2432902008176640000
    """)

script("statements: loops, match, blocks, imports", """\
    import io from std::
    for i in 0..3 do io.write("i=%d{i}\\n", stdout)
    match some(3) with
    | some(v) -> v * 2
    | none -> 0
    let total = (v: i32[]) ->
        let mut s = 0
        for x in v do s = s + x
        s
    total(i32[] { 1, 2, 3 })
    io.write("one\\n", stdout); io.write("two\\n", stdout)
    """, """\
    i=0
    i=1
    i=2
    val it: i32 = 6
    val total: (i32[]) -> i32
    val it: i32 = 6
    one
    val it: i64 = 4
    two
    val it: i64 = 4
    """)

script("a destructuring let binds each of its names", """\
    let { q, r } = { 17 / 5, 17 % 5 }
    q * 5 + r
    struct point =
        x: i32
        y: i32
    let { x = px } = point { x = 3, y = 4 }
    let { x = a, y = b } = point { x = 5, y = 6 }
    let { { m, n }, _, o } = { { 1, 2 }, 3, 4 }
    let { _, _ } = { 1, 2 }
    let { q, r } = { r, q }
    let mut { s, t } = { 1, 2 }
    s = 10
    s + t
    """, """\
    val q: i32 = 3
    val r: i32 = 2
    val it: i32 = 17
    struct point
    val px: i32 = 3
    val a: i32 = 5
    val b: i32 = 6
    val m: i32 = 1
    val n: i32 = 2
    val o: i32 = 4
    val q: i32 = 2
    val r: i32 = 3
    val s: i32 = 1
    val t: i32 = 2
    val it: i32 = 12
    """)

script("destructured names are typed as in a block", """\
    struct holder =
        xs: i32[]
        n: i32
    let buf = i32[] { 1, 2 }
    let r = (const holder[]) holder[] { holder { xs = buf, n = 7 } }
    let { xs = t, n = k } = r[0]
    let { f, g } = { (v: i32) -> v + 1, (v: i32) -> v * 2 }
    f(g(3))
    """, """\
    struct holder
    val buf: i32[] = { 1, 2 }
    val r: const holder[] = { holder { xs = { 1, 2 }, n = 7 } }
    val t: i32[] = { 1, 2 }
    val k: i32 = 7
    val f: (i32) -> i32
    val g: (i32) -> i32
    val it: i32 = 7
    """)

# ---------------------------------------------------------------------------
# Types
# ---------------------------------------------------------------------------

script("structs, unions, enums, tuples, options, results", """\
    struct point =
        x: i32
        y: i32
    let p = point { x = 1, y = 2 }
    union shape =
        | circle(i32)
        | rect(point)
        | empty
    let c = shape.circle(7)
    let r = shape.rect(p)
    let e = shape.empty
    enum color =
        | red
        | green = 5
    let g = color.green
    let t = { 1u8, -2i8, "three" }
    let o = some(p)
    let n = none(i32)
    let np = none(i32*)
    let okv = ok(5)
    let errv = err(i32, 7)
    """, """\
    struct point
    val p: point = point { x = 1, y = 2 }
    union shape
    val c: shape = shape.circle(7)
    val r: shape = shape.rect(point { x = 1, y = 2 })
    val e: shape = shape.empty
    enum color
    val g: color = color.green
    val t: {u8, i8, const str} = { 1, -2, "three" }
    val o: point? = some(point { x = 1, y = 2 })
    val n: i32? = none
    val np: i32*? = none
    val okv: i32! = ok(5)
    val errv: i32! = err(7)
    """)

script("bit-layout structs show their fields, not bytes", """\
    struct pit of u8 =
        bcd: bool at 0
        mode: u8 at 1..4
        access: u8 at 4..6
    let mut q = pit { mode = 3u8, access = 2u8 }
    q.mode = 7u8
    q
    bit_cast(u8, q)
    some(q)
    struct sgn of u16 =
        a: i8 at 0..3
        b: i16 at 3..16
    sgn { a = -3i8, b = -1000i16 }
    """, """\
    struct pit
    val q: pit = pit { bcd = false, mode = 3, access = 2 }
    val it: pit = pit { bcd = false, mode = 7, access = 2 }
    val it: u8 = 46
    val it: pit? = some(pit { bcd = false, mode = 7, access = 2 })
    struct sgn
    val it: sgn = sgn { a = -3, b = -1000 }
    """)

script("packed structs, in a module too", """\
    packed struct hdr =
        tag: u8
        size: u32
    size_of(hdr)
    let h = hdr { tag = 1u8, size = 0x01020304u32 }
    module wire =
        packed struct pair =
            a: u8
            b: u16
    size_of(wire.pair)
    hdr[] { h, hdr { tag = 2u8, size = 7u32 } }
    """, """\
    struct hdr
    val it: i64 = 5
    val h: hdr = hdr { tag = 1, size = 16909060 }
    module wire
    val it: i64 = 3
    val it: hdr[] = { hdr { tag = 1, size = 16909060 }, hdr { tag = 2, size = 7 } }
    """)

script("volatile access and inline asm", """\
    let mut x = 5u32
    volatile_store(&x, 7u32)
    volatile_load(&x)
    let r = asm("mov %1, %0", "add $1, %0", out("r", u32), in("r", 41u32))
    let twice = (v: u32) -> asm("lea (%1,%1), %0", out("r", u32), in("r", v))
    twice(21u32)
    let { a, b } = asm("mov %2, %0", "mov %3, %1", out("r", u8), out("r", u16), in("r", 1u8), in("r", 2u16))
    """, """\
    val x: u32 = 5
    val it: u32 = 7
    val r: u32 = 42
    val twice: (u32) -> u32
    val it: u32 = 42
    val a: u8 = 1
    val b: u16 = 2
    """)

script("a const slice literal is static read-only data", """\
    let ys = const i32[] { 1, 2 }
    let f = (b: bool) -> if b then const i32[] { 7, 8 } else ys
    f(true)
    f(true).ptr == f(true).ptr
    let mut m = const i32[] { }
    for i in 0..2 do m = const i32[] { 9, i32.bits }
    m
    """, """\
    val ys: const i32[] = { 1, 2 }
    val f: (bool) -> const i32[]
    val it: const i32[] = { 7, 8 }
    val it: bool = true
    val m: const i32[] = {}
    val it: const i32[] = { 9, 32 }
    """)

script("a const slice literal cannot be written", "let ys = const i32[] { 1, 2 }\nys[0] = 3\n", """\
    stdin:2:7: error: cannot assign through const pointer/slice
    """, status=1)

script("slices and strings", """\
    let xs = i32[] { 4, 5, 6 }
    xs[0] = 9
    xs
    let words = (const str)[] { "a", "bc" }
    struct item =
        name: const str
        tags: (const str)[]
    item { name = "x", tags = words }
    let zeros = i32[] { len = 30 }
    let heap = alloc(i32[] { len = 2 })!
    heap[1] = 7
    heap
    """, """\
    val xs: i32[] = { 4, 5, 6 }
    val it: i32[] = { 9, 5, 6 }
    val words: (const str)[] = { "a", "bc" }
    struct item
    val it: item = item { name = "x", tags = { "a", "bc" } }
    val zeros: i32[] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, ... (30 in all) }
    val heap: i32[] = { 0, 0 }
    val it: i32[] = { 0, 7 }
    """)

script("what a statement builds on its stack lives on", """\
    let n = 42
    let msg = "n is %d{n}"
    let xs = i32[] { 1, 2, 3 }
    let first = () -> xs[0]
    msg
    first()
    """, """\
    val n: i32 = 42
    val msg: str = "n is 42"
    val xs: i32[] = { 1, 2, 3 }
    val first: () -> i32
    val it: str = "n is 42"
    val it: i32 = 1
    """)

script("a type declared again: old values keep the old layout", """\
    struct pt =
        x: i32
        y: i32
    let a = pt { x = 1, y = 2 }
    struct pt =
        name: const str
    let b = pt { name = "new" }
    a
    a.y
    b
    """, """\
    struct pt
    val a: pt = pt { x = 1, y = 2 }
    struct pt
    val b: pt = pt { name = "new" }
    val it: pt = pt { x = 1, y = 2 }
    val it: i32 = 2
    val it: pt = pt { name = "new" }
    """)

script("generics: an instance made by one input is used by later ones", """\
    let id = (v: 'a) -> v
    let f1 = () -> id(41)
    let f2 = () -> id(1) + f1()
    f2()
    struct box =
        v: 'a
    let bx = box { v = 5 }
    let get = (b: box<'a>) -> b.v
    get(bx)
    get(box { v = "s" })
    """, """\
    val id: ('a) -> 'a
    val f1: () -> i32
    val f2: () -> i32
    val it: i32 = 42
    struct box
    val bx: box<i32> = box<i32> { v = 5 }
    val get: (box<'a>) -> 'a
    val it: i32 = 5
    val it: const str = "s"
    """)

script("modules: members in any order, using session values", """\
    let base = 100
    module m =
        let even = (n: i32) -> if n == 0 then true else odd(n - 1)
        let odd = (n: i32) -> if n == 0 then false else even(n - 1)
        let plus = (n: i32) -> n + base
    m.even(10)
    m.plus(1)
    """, """\
    val base: i32 = 100
    module m
    val it: bool = true
    val it: i32 = 101
    """)

script("a generic instance only a field type names", """\
    struct box =
        v: 'a
    union shape =
        | boxed(box<box<i64>>)
        | empty
    let s = shape.empty
    match s with
    | boxed(_) -> 1
    | empty -> 2
    """, """\
    struct box
    union shape
    val s: shape = shape.empty
    val it: i32 = 2
    """)

script("modules: types that refer to themselves and to each other", """\
    module tree =
        struct node =
            kids: forest
            v: i32
        struct forest =
            items: node[]
    let leaf = tree.node { kids = tree.forest { }, v = 5 }
    tree.node { kids = tree.forest { items = tree.node[] { leaf } }, v = 1 }
    module list =
        struct node =
            next: node*?
            v: i32
    let mut b = list.node { next = none(list.node*), v = 2 }
    let second = (n: list.node) -> n.next!.v
    second(list.node { next = some(&b), v = 1 })
    """, """\
    module tree
    val leaf: tree.node = tree.node { kids = tree.forest { items = {} }, v = 5 }
    val it: tree.node = tree.node { kids = tree.forest { items = { tree.node { kids = tree.forest { items = {} }, v = 5 } } }, v = 1 }
    module list
    val b: list.node = list.node { next = none, v = 2 }
    val second: (list.node) -> i32
    val it: i32 = 2
    """)

script("error groups are numbered as they are entered", """\
    error file_err =
        | not_found
        | denied
    error net_err =
        | refused
    error_name(net_err.refused)
    error_name(file_err.denied)
    net_err.refused - file_err.not_found
    """, """\
    error file_err
    error net_err
    val it: const str? = some("net_err.refused")
    val it: const str? = some("file_err.denied")
    val it: error = 1
    """)

script("C externs", """\
    module c_stdlib from "stdlib.h" =
        extern abs: (i32) -> i32
        extern EXIT_FAILURE: i32
    c_stdlib.abs(-5) + c_stdlib.EXIT_FAILURE
    module c_math from "math.h" =
        extern sqrt: (f64) -> f64
    c_math.sqrt(2.0)
    """, """\
    module c_stdlib
    val it: i32 = 6
    module c_math
    val it: f64 = 1.4142135623730951
    """)

script("a value that points at no memory is shown as unreadable", """\
    let s = u8[] { ptr = (u8*) 16usize, len = 3 }
    1
    """, """\
    val s: str = <unreadable: it points at memory the program does not have>
    val it: i32 = 1
    """)

# ---------------------------------------------------------------------------
# Errors and the end of the session
# ---------------------------------------------------------------------------

script("an input that does not compile runs none of its statements", """\
    let a = 1
    let b = undefined_thing + 1
    """, """\
    stdin:2:9: error: undefined name 'undefined_thing'
    """, status=1)

script("a statement that aborts ends a script with the abort's status", """\
    let xs = i32[] { 1, 2 }
    xs[5]
    let b = 2
    """, """\
    val xs: i32[] = { 1, 2 }
    stdin:2: slice index out of range: index=5 len=2
    """, status=134)

script("return ends the session with its exit code", """\
    let a = 1
    return a + 6
    let b = 2
    """, """\
    val a: i32 = 1
    """, status=7)

script("return inside a statement ends the session", """\
    if true then return 4
    5
    """, "", status=4)

script("return inside a function returns from the function", """\
    let g = (n: i32) -> if n > 3 then return 1 else n
    g(5)
    """, """\
    val g: (i32) -> i32
    val it: i32 = 1
    """)

script("the program's exit ends the session", """\
    import sys from std::
    sys.exit(3)
    """, "", status=3)

script("a return without an exit code", "return\n", """\
    stdin:1:1: error: a return at the prompt ends the session and needs its exit code: return 0
    """, status=1)

script("a return whose exit code is not an i32", "return 3u8\n", """\
    stdin:1:8: error: a return at the prompt ends the session with an i32 exit code, not u8
    """, status=1)

script("defer is not allowed at the prompt", "defer 1\n", """\
    stdin:1:1: error: defer is not allowed at the prompt: the session has no end for it to run at
    """, status=1)

script("a namespace is not declared at the prompt", "namespace acme\n", """\
    stdin:1:1: error: a namespace declaration is not allowed at the prompt; load a file that declares one
    """, status=1)

script("a let with in is a statement", """\
    let x = 1 in x + 1
    let mut y = 2 in y = y + 1; y
    let f = (n: i32) -> n * 2 in f(21)
    """, """\
    val it: i32 = 2
    val it: i32 = 3
    val it: i32 = 42
    """)

script("a let with in binds its name in the body only", "let x = 1 in x\nx\n", """\
    stdin:2:1: error: undefined name 'x'
    """, status=1)

script("a pattern that does not fit is reported once, not at each use", """\
    let f = (ts: {i32, i32}[], t: {i32, i32}) ->
        let mut s = 0
        for { c, d, e } in ts do s = c + e
        match t with
        | { a, b, c } -> a + c + s
    """, """\
    stdin:3:5: error: tuple {i32, i32} has 2 elements but the pattern binds 3
    stdin:5:7: error: tuple {i32, i32} has 2 elements but the pattern matches 3
    """, status=1)

script("a destructuring let that does not fit is reported once", "let { x, y, z } = { 1, 2 }\n", """\
    stdin:1:1: error: tuple {i32, i32} has 2 elements but the pattern binds 3
    """, status=1)

script("a destructuring let with in binds its names in the body only", """\
    let { u, v } = { 1, 2 } in u + v
    u
    """, """\
    stdin:2:1: error: undefined name 'u'
    """, status=1)

script("a destructuring let that does not check binds nothing", "let { a, a } = { 1, 2 }\na\n", """\
    stdin:1:10: error: duplicate binding 'a' in this pattern; a name may be bound only once
    """, status=1)

script("what a destructuring let holds cannot be named", "destructured__value\n", """\
    stdin:1:1: error: identifier 'destructured__value' contains '__' (double underscore), which is reserved
    """, status=1)

# ---------------------------------------------------------------------------
# Files
# ---------------------------------------------------------------------------

PROG = write("prog.fc", """\
    import io from std::

    let mut counter = 100
    let table = i32[] { len = 3 }

    module geo =
        struct vec =
            x: f64
            y: f64
        let len2 = (v: vec) -> v.x * v.x + v.y * v.y

    let main = (args: str[]) ->
        io.write("main ran\\n", stdout)
        counter = counter + 1
        0
    """)
SETUP = write("setup.fcx", """\
    let v = geo.vec { x = 3.0, y = 4.0 }
    geo.len2(v)
    """)

script("a loaded file's constants are in place, and its main does not run", """\
    counter
    table
    main(str[] {})
    counter
    """, """\
    val it: i32 = 100
    val it: i32[] = { 0, 0, 0 }
    main ran
    val it: i32 = 0
    val it: i32 = 101
    """, args=(PROG,))

script(".fcx inputs are entered before stdin", "v.x\n", """\
    val v: geo.vec = geo.vec { x = 3.0, y = 4.0 }
    val it: f64 = 25.0
    val it: f64 = 3.0
    """, args=(PROG, SETUP))

# A script's `#!` line is a comment, so the system can run the script, and the
# lines after it keep their numbers.
RUN = write("run.fcx", """\
    #!%s --interactive
    let k = 5
    k * 2
    nope
    """ % BIN)
os.chmod(RUN, 0o755)
p = subprocess.run([RUN], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                   stderr=subprocess.STDOUT, timeout=60)
check("an .fcx with a #! line runs as a program", p.returncode == 1 and
      p.stdout.decode() == "%s:4:1: error: undefined name 'nope'\n" % RUN, p.stdout.decode())
script("the #! line of an .fcx input is a comment", "", """\
    val k: i32 = 5
    val it: i32 = 10
    """, args=(write("bang.fcx", "#!/usr/bin/env -S fcc --interactive\nlet k = 5\nk * 2\n"),))

BLANKS = write("blanks.fc", """\
    let _ = 5
    let _ = () -> 3
    module m =
        let _ = 1
        let _ = 2
        let x = 7
    """)
script("a loaded file's `let _` declares nothing, however many there are",
       "m.x\n", """\
    val it: i32 = 7
    """, args=(BLANKS,))

BAD = write("bad.fc", "let main = (args: str[]) -> nope\n")
script("a loaded file that does not compile ends the session", "1\n", """\
    %s:1:29: error: undefined name 'nope'
    """ % BAD, status=1, args=(BAD,))

# ---------------------------------------------------------------------------
# Inputs sent from a file (#line), and indented inputs
# ---------------------------------------------------------------------------

SENT = write("sent.fc", """\
    import io from std::

    let twice = (n: i32) -> helper(n) * 2

    let main = (args: str[]) ->
        let x = 20
        let y = x + 1
        y

    let helper = (n: i32) -> n + 1
    """)

script("an indented input is read at the left margin",
       "    let x = 20\n    let y = x + 1\n\n    y\n", """\
    val x: i32 = 20
    val y: i32 = 21
    val it: i32 = 21
    """, dedent=False)

script("an indented input's errors are in the columns it was typed in",
       "    let x = 20\n    x + nope\n", """\
    stdin:2:9: error: undefined name 'nope'
    """, status=1, dedent=False)

script("an input sent from a file has the file's lines", """\
    #line 6 "%s"
        let x = 20
        let y = x + 1
        y + nope
    """ % SENT, """\
    %s:8:9: error: undefined name 'nope'
    """ % SENT, status=1)

script("a statement sent from a file that aborts names the file's line", """\
    #line 7 "%s"
    let z = i32[] { 1 }
    z[3]
    """ % SENT, """\
    val z: i32[] = { 1 }
    %s:8: slice index out of range: index=3 len=1
    """ % SENT, status=134)

script("a name the file declares is not defined in this session yet", """\
    #line 3 "%s"
    let twice = (n: i32) -> helper(n) * 2
    """ % SENT, """\
    %s:3:25: error: 'helper' is not defined in this session yet (%s declares it at line 10)
    """ % (SENT, SENT), status=1)

script("a #line that is not of its form", "#line x\n1\n", """\
    stdin:1:1: error: a #line directive is written #line N "file": the input's lines are the file's, from line N
    """, status=1)

# ---------------------------------------------------------------------------
# At a terminal
# ---------------------------------------------------------------------------

t = Term()
t.send("let mut c = 1\n")
t.send("let xs = i32[] { 1, 2 }\n")
t.send("c = 5; xs[9]; c = 7\n")
t.send("c\n")
t.send("\x04")
t.finish()
t.expect("a statement that aborts is undone; the session goes on", [
    "val c: i32 = 1",
    "val xs: i32[] = { 1, 2 }",
    "stdin:1: slice index out of range: index=9 len=2",
    "(1 later statement of this input did not run.)",
    "val it: i32 = 5",
])

t = Term()
t.send("let xs = i32[] { 1 }\n")
t.send("let a = 0\n")
t.send("let { a, b } = { xs[0], xs[5] }; a\n")
t.send("a\n")
t.send("\x04")
t.finish()
t.expect("a destructuring let that aborts binds none of its names", [
    "val xs: i32[] = { 1 }",
    "val a: i32 = 0",
    "stdin:1: slice index out of range: index=5 len=1",
    "(1 later statement of this input did not run.)",
    "val it: i32 = 0",
])

t = Term()
t.send("let mut x = 5\n")
t.send("let { p, n } = { &x, 1 }\n")
t.send("p[0] = 9; x\n")
t.send("\x04")
t.finish()
t.expect("a destructured pointer points where it was taken from", [
    "val x: i32 = 5",
    "val n: i32 = 1",
    "val it: i32 = 9",
])

t = Term()
t.send("let run = (x: i32, f: (i32) -> i32 = (n: i32) -> n * 2, k: i32 = 1) -> f(x) + k\n")
t.send("run(3)\n")
t.send("let use = (x: 'a) -> run((i32) size_of('a))\n")
t.send("use(1u8) + use(1i64)\n")
t.send("\x04")
t.finish()
t.expect("a default given at one prompt serves calls at the next ones", [
    "val it: i32 = 7",
    "val it: i32 = 20",
])

t = Term()
t.send("let mut i = 0\n")
t.send("loop i = i + 1\n")
t.interrupt_after(1.0)
t.send("i\n")
t.send("\x04")
t.finish()
t.expect("Ctrl+C interrupts a statement, which is undone", [
    "val i: i32 = 0",
    "Interrupted.",
    "val it: i32 = 0",
])

t = Term()
t.send("let f = (n: i32) ->\n")
t.send("    n * 2\n")
t.send("\n")
t.send("f(4)\n")
t.send("struct p =\n")
t.send("    x: i32\n")
t.send("\x03")
t.send("p\n")
t.send("\x04")
t.finish()
t.expect("a line that opens a block reads to a blank line; Ctrl+C discards it", [
    "val f: (i32) -> i32",
    "val it: i32 = 8",
    "stdin:1:1: error: undefined name 'p'",
])

t = Term()
t.send("packed struct hdr =\n")
t.send("    tag: u8\n")
t.send("    size: u32\n")
t.send("\n")
t.send("size_of(hdr)\n")
t.send("\x04")
t.finish()
t.expect("a packed struct typed at the prompt reads to a blank line", [
    "struct hdr",
    "val it: i64 = 5",
])

t = Term()
t.paste("let a = 1\n\nlet b = a + 1\n")
t.send("b\n")
t.send("\x04")
t.finish()
t.expect("a paste is one input, blank lines and all", [
    "val a: i32 = 1",
    "val b: i32 = 2",
    "val it: i32 = 2",
])

t = Term()
t.send('let s = """\n')
t.send("    a\n")
t.send("\n")
t.send("    b (\\\n")
t.send("    c;\n")
t.send('    """\n')
t.send("\n")
t.send("s.len\n")
t.send("\x04")
t.finish()
t.expect("a multi-line string is read to its closing quotes, blank lines and all", [
    'val s: const str = "a\\n\\nb (c;\\n"',
    "val it: i64 = 9",
])

t = Term()
t.send("let a = 1 \\\n")
t.send("let b = a + 1\n")
t.send("let c = 5 \\\n")
t.send("nope\n")
t.send("c\n")
t.send("\x04")
t.finish()
t.expect("a line ending with \\ goes on to the next, in the same input", [
    "val a: i32 = 1",
    "val b: i32 = 2",
    "stdin:2:1: error: undefined name 'nope'",
    "stdin:1:1: error: undefined name 'c'",
])

t = Term()
t.send("let a = 1;\n")
t.send("let b = a + 1\n")
t.send("let c = 5;\n")
t.send("nope\n")
t.send("c\n")
t.send("\x04")
t.finish()
t.expect("a line ending with ; goes on to the next, in the same input", [
    "val a: i32 = 1",
    "val b: i32 = 2",
    "stdin:2:1: error: undefined name 'nope'",
    "stdin:1:1: error: undefined name 'c'",
])

t = Term()
t.send("let a = 1\x1b\r")
t.send("let b = a + 1\r")
t.send("let c = 5\x1b\r")
t.send("\x1b\r")
t.send("nope\r")
t.send("c\r")
t.send("\x04")
t.finish()
t.expect("Alt+Enter goes on to the next line, a blank one too", [
    "val a: i32 = 1",
    "val b: i32 = 2",
    "stdin:3:1: error: undefined name 'nope'",
    "stdin:1:1: error: undefined name 'c'",
])

# An input too deeply nested for the native backend is an error like any
# other, not a crash that takes the session's bindings with it. The column
# the error names depends on the stack the session has, so it is not checked;
# the chain is past the limit at the 8 MB stack run_repl_tests.sh sets.
# A line wider than the terminal (80 columns, of which the prompt takes 2 and
# the cursor's own 1) scrolls sideways, by characters, to keep the cursor in view.
LONG = 'let s = "' + "abcdefghi\u00e9" * 15 + '"'
t = Term()
t.paste(LONG)
os.write(t.fd, b"\x01\r")   # Ctrl+A, to the line's start
t.send("s.len\n")
t.send("\x04")
t.finish()
check("a line wider than the terminal scrolls to keep the cursor in view",
      ("\r> " + LONG[-76:] + "\x1b[K\r\x1b[78C").encode() in t.out and
      ("\r> " + LONG[:77] + "\x1b[K\r\x1b[2C").encode() in t.out and
      "val it: i64 = 165" in [l.rstrip() for l in t.lines()], repr(t.out))

t = Term()
t.send("let keep = 42\n")
t.paste("let big = " + " + ".join("keep" for _ in range(3000)))
os.write(t.fd, b"\r")       # Enter on the pasted line: no new prompt before it
t.send("keep + 1\n")
t.send("\x04")
t.finish()
shown = [l.rstrip() for l in t.lines()]
deep = [i for i, l in enumerate(shown)
        if re.fullmatch(r"stdin:1:\d+: error: native backend: expression nested too deeply "
                        r"to compile; split it into smaller parts, for example with let bindings", l)]
check("an input nested too deeply is an error, and the session goes on",
      "val keep: i32 = 42" in shown and len(deep) == 1 and t.status == 0 and
      "val it: i32 = 43" in shown[deep[0]:],
      "exit %s, lines:\n%s" % (t.status, "\n".join(l[:160] for l in shown)))

# So is one too deep for the type checker, which runs before the backend.
t = Term()
t.send("let keep = 42\n")
t.paste("let big = " + " + ".join("keep" for _ in range(60000)))
os.write(t.fd, b"\r")
t.send("keep + 1\n")
t.send("\x04")
t.finish()
shown = [l.rstrip() for l in t.lines()]
deep = [i for i, l in enumerate(shown)
        if re.fullmatch(r"stdin:1:\d+: error: nested too deeply to compile; split it into "
                        r"smaller parts, for example with let bindings", l)]
check("an input nested too deeply for the front end is an error, and the session goes on",
      len(deep) == 1 and t.status == 0 and "val it: i32 = 43" in shown[deep[0]:],
      "exit %s, lines:\n%s" % (t.status, "\n".join(l[:160] for l in shown)))

t = Term()
t.send("module m =\n")
t.send("    let f = () -> 1\n")
t.send("\\\n")
t.send("    let g = () -> f() + 1\n")
t.send("\n")
t.send("m.g()\n")
t.send('let s = "x\\\\"\n')
t.send("1 + 1 // not continued \\\n")
t.send("\x04")
t.finish()
t.expect("in a block a line of \\ alone is a blank line; a \\ in a literal or comment is not one", [
    "module m",
    "val it: i32 = 2",
    'val s: const str = "x\\\\"',
    "val it: i32 = 2",
])

t = Term()
t.send('let s = "unterminated\n')
t.send("1 + 1\n")
t.send("\x04")
t.finish()
t.expect("an input the lexer rejects does not end the session", [
    "val it: i32 = 2",
])

t = Term((PROG, SETUP))
t.send("v.y\n")
t.send("return 9\n")
t.finish()
t.expect("an .fcx input is shown as typed; return ends the session", [
    "> let v = geo.vec { x = 3.0, y = 4.0 }",
    ". geo.len2(v)",
    "val v: geo.vec = geo.vec { x = 3.0, y = 4.0 }",
    "val it: f64 = 25.0",
    "val it: f64 = 4.0",
], status=9)

t = Term()
t.send("\x04")
t.finish()
t.expect("Ctrl+D on an empty line ends the session", [], status=0)

# As an editor sends a selection: a paste with Enter (\r) at each line's end.
t = Term()
t.paste('#line 3 "%s"\r    let twice = (n: i32) -> n * 2\r    twice(4)\r' % SENT)
t.send("\x04")
t.finish()
t.expect("a selection an editor sends is one input", [
    "val twice: (i32) -> i32",
    "val it: i32 = 8",
])

# Sent while the session loads a file: read at the first prompt, and shown
# there, not echoed by the terminal before it.
BIG = write("big.fc", "\n".join("let f%d = (n: i32) -> if n > %d then n * %d else n - %d"
                                % (i, i, i, i) for i in range(20000)) + "\n")
t = Term((BIG,))
time.sleep(0.3)
os.write(t.fd, b"\x1b[200~let early = 42\rearly + 1\r\x1b[201~")
t.send("\x04")
t.send("\x04")
t.finish()
t.expect("what is sent while the session starts is run at the first prompt", [
    "val early: i32 = 42",
    "val it: i32 = 43",
])
check("what is sent while the session starts is shown once",
      t.out.count(b"early + 1") == 1, t.out.decode(errors="replace"))

# ---- Libraries: found as the linker finds them ----

LIBS = os.path.join(TMP, "libs")
os.mkdir(LIBS)


def lib_text(name, text):
    with open(os.path.join(LIBS, name), "w") as f:
        f.write(text)


def in_libs(*cmd):
    subprocess.run(cmd, cwd=LIBS, check=True)


CC = os.environ.get("CC", "cc")
lib_text("value.h", "int lib_value(void);\nint other_value(void);\n")
lib_text("value.c", "int lib_value(void) { return 42; }\n")
lib_text("other.c", "int other_value(void) { return 7; }\n")
in_libs(CC, "-fPIC", "-c", "value.c", "-o", "value.o")
in_libs("ar", "rcs", "libstatic.a", "value.o")
in_libs(CC, "-shared", "-fPIC", "-o", "libplain.so", "value.c")
in_libs(CC, "-shared", "-fPIC", "-o", "libvalue.so.1", "value.c")
in_libs(CC, "-shared", "-fPIC", "-o", "libother.so.1", "other.c")
# A library that needs another one, which is then gone.
in_libs(CC, "-shared", "-fPIC", "-o", "libgone.so", "other.c")
in_libs(CC, "-shared", "-fPIC", "-o", "libneedy.so", "value.c", "-L.", "-Wl,--no-as-needed",
        "-lgone")
os.remove(os.path.join(LIBS, "libgone.so"))
# The shape of libncurses.so: a file found by the search, in a script.
lib_text("libvalue.so", "INPUT(libvalue.so.1)\n")
# The shape of libc.so and libm.so: what they name is absolute, with an archive
# beside the library and an AS_NEEDED list.
lib_text("libglibc.so", """/* GNU ld script */
OUTPUT_FORMAT(elf64-x86-64)
GROUP ( %s/libvalue.so.1 %s/libstatic.a AS_NEEDED ( %s/libother.so.1 ) )
""" % (LIBS, LIBS, LIBS))
lib_text("libchain.so", "INPUT(-lvalue)\n")
lib_text("libonlystatic.so", "INPUT(libstatic.a)\n")
# The shape of glibc's libpthread.a: the magic, and nothing else.
lib_text("libempty.a", "!<arch>\n")

USE_VALUE = """\
    module c from "value.h" =
        extern lib_value: () -> i32
    c.lib_value()
    """
VALUE_USED = """\
    module c
    val it: i32 = 42
    """
INC = "-I" + LIBS
DIR = "-L" + LIBS

script("-l finds a shared library in a -L directory", USE_VALUE, VALUE_USED,
       args=(INC, DIR, "-lplain"))
script("-l finds a library that is a linker script", USE_VALUE, VALUE_USED,
       args=(INC, DIR, "-lvalue"))
script("a linker script can name a library with -l", USE_VALUE, VALUE_USED,
       args=(INC, DIR, "-lchain"))
script("-l looks in LIBRARY_PATH", USE_VALUE, VALUE_USED,
       args=(INC, "-lvalue"), env={"LIBRARY_PATH": LIBS})
script("-l:FILE names the file", USE_VALUE, VALUE_USED,
       args=(INC, DIR, "-l:libvalue.so.1"))
script("a library named by its path", USE_VALUE, VALUE_USED,
       args=(INC, os.path.join(LIBS, "libplain.so")))
script("a linker script named by its path", USE_VALUE, VALUE_USED,
       args=(INC, DIR, os.path.join(LIBS, "libvalue.so")))
script("what a linker script names is searched for, not looked for beside it", "1\n",
       "fcc: error: %s/libvalue.so: cannot find 'libvalue.so.1'\n" % LIBS,
       status=1, args=(os.path.join(LIBS, "libvalue.so"),))
script("a library named without a directory is the file, not a search",
       USE_VALUE, VALUE_USED, args=(INC, "libvalue.so.1"), cwd=LIBS)
script("a script's archive is left out, and its AS_NEEDED libraries load", """\
    module c from "value.h" =
        extern lib_value: () -> i32
        extern other_value: () -> i32
    c.lib_value() + c.other_value()
    """, """\
    module c
    val it: i32 = 49
    """, args=(INC, DIR, "-lglibc"))
script("an empty archive has nothing to load", "1\n", "val it: i32 = 1\n",
       args=(DIR, "-lempty"))
script("glibc's own libraries load, whichever way each is installed", "1\n",
       "val it: i32 = 1\n", args=("-lm", "-lc", "-lpthread", "-ldl", "-lrt"))
script("what only a script's archive defines stays undefined", USE_VALUE, """\
    fcc: error: undefined symbol 'lib_value': no library loaded into the session defines it (link one with -l)
    """, status=1, args=(INC, DIR, "-lonlystatic"))

script("-l finding nothing ends the session", "1\n",
       "fcc: error: cannot find -lnosuchlib\n", status=1, args=("-lnosuchlib",))
script("-l finding a static library ends the session", "1\n",
       "fcc: error: %s/libstatic.a: an interactive session loads shared libraries only\n" % LIBS,
       status=1, args=(DIR, "-lstatic"))
script("an archive named by its path ends the session", "1\n",
       "fcc: error: %s/libstatic.a: an interactive session loads shared libraries only\n" % LIBS,
       status=1, args=(os.path.join(LIBS, "libstatic.a"),))
script("an object file ends the session", "1\n",
       "fcc: error: %s/value.o: an interactive session loads shared libraries only\n" % LIBS,
       status=1, args=(os.path.join(LIBS, "value.o"),))
script("a library that cannot be loaded ends the session", "1\n",
       "fcc: cannot load %s/libneedy.so: libgone.so: cannot open shared object file: "
       "No such file or directory\n" % LIBS,
       status=1, args=(DIR, "-lneedy"))

# The system may pipe cores to a program that takes seconds over each, which
# only a limit of 1 byte stops.
if resource.getrlimit(resource.RLIMIT_CORE)[1] != 0:
    script("a statement that aborts leaves no core to wait for", """\
        module c from "sys/resource.h" =
            extern struct rlimit =
                rlim_cur: u64
                rlim_max: u64
            extern RLIMIT_CORE: i32
            extern getrlimit: (i32, rlimit*) -> i32
        let mut r = default(c.rlimit)
        let _ = c.getrlimit(c.RLIMIT_CORE, &r)
        r.rlim_cur
        """, """\
        module c
        val r: c.rlimit = <c.rlimit>
        val it: u64 = 1
        """)

script("an allocator is there from the first entry, and works across entries", """\
    let mem = heap
    let p = alloc(i32[] { 1, 2 }, mem)!
    p
    free(p, mem)
    let f = (n: i32, m: allocator) -> alloc("n=%d{n}", m)!
    f(3, heap)
    mem == default(allocator)
    let heap = 4
    heap + 1
    """, """\
    val mem: allocator = allocator { ctx = 0x0, ops = none }
    val p: i32[] = { 1, 2 }
    val it: i32[] = { 1, 2 }
    val f: (i32, allocator) -> str
    val it: str = "n=3"
    val it: bool = true
    val heap: i32 = 4
    val it: i32 = 5
    """)

script("a constant may hold the address of one entered before it", """\
    module k =
        let y = 9
        let r = &y
    module j =
        let s = some(&k.y)
    *k.r
    j.s! == k.r
    """, """\
    module k
    module j
    val it: i32 = 9
    val it: bool = true
    """)

script("an address in an earlier entry's global is a constant", """\
    module k =
        let xs = i32[] { 4, 5, 6 }
        let mut n = 1
    module j =
        let px = &k.xs[2]
        let pn = &k.n
    *j.px
    *j.pn = 7
    k.n
    """, """\
    module k
    module j
    val it: i32 = 6
    val it: i32 = 7
    """)

script("a sequence made by one entry is read by later ones", """\
    let up = (n: i32) -> for i in 0..n do yield i * 10
    let s = up(4)
    let mut t = 0
    for x at i in s do t = t + x + (i32) i
    t
    for x in s do if x == 20 then break
    """, """\
    val up: (i32) -> seq<i32>
    val s: seq<i32> = seq<i32> { run = <fun> }
    val t: i32 = 0
    val it: i32 = 66
    """)

shutil.rmtree(TMP, ignore_errors=True)
print()
if failures:
    print("%d REPL test(s) failed:" % len(failures))
    for f in failures:
        print("  " + f)
    sys.exit(1)
print("all %d REPL tests passed" % passes)
