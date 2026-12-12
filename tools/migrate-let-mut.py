#!/usr/bin/env python3
"""Turn a `let` into `let mut` wherever the compiler says its value is changed.

A `let` is read-only through its own storage: its fields and its
inline-array and tuple elements. Code written when a `let` froze only
reassignment fills or patches such values in place, and needs `let mut` for
them. This script compiles the program, reads the diagnostics, and for each
one that names a `let` declared in a source file it was given, rewrites that
declaration's `let` to `let mut`. It repeats until no fix applies.

Handled (each traced back to the `let` that declares the root variable):

    cannot change 'x': it is declared with 'let', ...       (x.f = v, x.a[i] = v)
    argument N: expected T, got const T                     (f(&x), f(x.inline))
    field 'f' / variant 'v': expected T, got const T        (s { f = &x })
    slice literal element type mismatch: ... got const T    (T*[] { &x })
    cannot assign through const pointer/slice               (*(&x.f) = v)

Not handled, reported for a person to decide: a parameter, a for-loop
variable or a pattern binding being changed (each is a copy; the fix may be
to write the original, or to shadow it with `let mut x = x`), and anything
whose root is not a plain `let` in the given files.

usage: tools/migrate-let-mut.py [--fcc PATH] [--] FCC_ARGS...
       FCC_ARGS is the whole fcc command line after `fcc` (sources, @lists,
       -o, flags); a -o is added if absent. Only the .fc files it names,
       directly or through an @list, are rewritten, and never one in a
       directory named `stdlib`.
"""
import os
import re
import subprocess
import sys
import tempfile

DIAG = re.compile(r"^(?P<file>[^:\n]+\.fc):(?P<line>\d+):(?P<col>\d+): error: (?P<msg>.*)$", re.M)
NAME = re.compile(r"cannot change '([A-Za-z_][A-Za-z0-9_]*)': it is declared with 'let'")
ARG_CONST = re.compile(r"^(argument \d+|field '[^']*'|variant '[^']*'|slice literal element "
                       r"type mismatch|assignment type mismatch): expected .*, got const ")
THROUGH_CONST = "cannot assign through const pointer/slice"
IDENT = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")


def named_sources(args, base="."):
    """The .fc files an fcc command line names, @lists expanded (an entry in
    a list is relative to the list's own directory; `#` starts a comment)."""
    out = set()
    for a in args:
        if a.startswith("@"):
            path = os.path.join(base, a[1:])
            entries = []
            for line in open(path):
                line = line.strip()
                if line and not line.startswith("#"):
                    entries.append(line)
            out |= named_sources(entries, os.path.dirname(path))
        elif a.endswith(".fc"):
            p = os.path.realpath(os.path.join(base, a))
            if "stdlib" not in p.split(os.sep):
                out.add(p)
    return out


def run_fcc(fcc, args):
    with tempfile.TemporaryDirectory() as tmp:
        if "-o" not in args:
            args = args + ["-o", os.path.join(tmp, "out.c")]
        r = subprocess.run([fcc] + args, capture_output=True, text=True)
    return r.stdout + r.stderr


def root_ident_at(lines, line, col):
    """The identifier the expression at (line, col) is rooted in. The column
    may point into a path (the compiler places a field access at its dot),
    so back up over `name.name` to the path's first name."""
    s = lines[line - 1]
    i = col - 1
    while i > 0 and (s[i - 1].isalnum() or s[i - 1] in "_."):
        i -= 1
    m = IDENT.match(s[i:].lstrip("(&*"))
    return m.group(0) if m else None


def find_let(lines, line, name):
    """The nearest `let name` declared above `line` in a block that encloses
    it (offside rule: scanning up, a line indented less than every line seen
    so far opens an enclosing block). Returns a 0-based line index, or None
    when the name is a parameter, a loop variable or already `let mut`."""
    pat = re.compile(r"^(\s*)let\s+(mut\s+)?" + re.escape(name) + r"\b")
    param = re.compile(r"[(,]\s*" + re.escape(name) + r"\s*:")
    loopvar = re.compile(r"\bfor\s+(\w+\s*,\s*)?" + re.escape(name) + r"\b")
    limit = len(lines[line - 1]) - len(lines[line - 1].lstrip(" "))
    for i in range(line - 1, -1, -1):
        s = lines[i]
        if not s.strip() or s.lstrip().startswith("//"):
            continue
        ind = len(s) - len(s.lstrip(" "))
        if ind > limit:
            continue
        m = pat.match(s)
        if m:
            return None if m.group(2) else i
        if param.search(s) or loopvar.search(s):
            return None
        limit = ind
    return None


def main():
    argv = sys.argv[1:]
    fcc = "fcc"
    if argv[:1] == ["--fcc"]:
        fcc, argv = argv[1], argv[2:]
    if argv[:1] == ["--"]:
        argv = argv[1:]
    sources = named_sources(argv)
    changed, unhandled = set(), {}
    for _ in range(50):
        out = run_fcc(fcc, argv)
        fixes = {}
        unhandled = {}
        for d in DIAG.finditer(out):
            path = os.path.realpath(d.group("file"))
            line, col, msg = int(d.group("line")), int(d.group("col")), d.group("msg")
            if path not in sources:
                continue
            m = NAME.match(msg)
            name = m.group(1) if m else None
            if name is None and (ARG_CONST.match(msg) or msg.startswith(THROUGH_CONST)):
                lines = open(path).read().split("\n")
                name = root_ident_at(lines, line, col)
            if name is None:
                if "cannot change" in msg or "const" in msg:
                    unhandled[(path, line)] = msg
                continue
            lines = open(path).read().split("\n")
            idx = find_let(lines, line, name)
            if idx is None:
                unhandled[(path, line)] = msg
                continue
            fixes.setdefault(path, set()).add(idx)
        if not fixes:
            break
        for path, idxs in fixes.items():
            lines = open(path).read().split("\n")
            for i in idxs:
                lines[i] = re.sub(r"\blet\s+(?!mut\b)", "let mut ", lines[i], count=1)
            open(path, "w").write("\n".join(lines))
            changed.add(path)
    for path in sorted(changed):
        print("changed", os.path.relpath(path))
    for (path, line), msg in sorted(unhandled.items()):
        print("left for a person: %s:%d: %s" % (os.path.relpath(path), line, msg))
    return 0


if __name__ == "__main__":
    sys.exit(main())
