# gdb pretty-printers for FC values, as `fcc --native -g` describes them.
#
# fcc embeds this script in the program it builds (.debug_gdb_scripts), so gdb
# loads it with the program once the program's directory is trusted:
#     gdb -iex 'add-auto-load-safe-path /path/to/dir' ./prog
# (or `add-auto-load-safe-path` in ~/.gdbinit). It shows values as the
# interactive session does: str as text, slices as their elements, and
# options, results, unions and enums as FC writes them.
#
# The types are recognized by the names fcc gives them in DWARF, which are
# FC's own spellings (`str`, `i32[]`, `point?`, `i32!`), each behind a typedef
# of the same name. A tagged union is { tag, payload }, recognized by its tag,
# an anonymous enumeration (an FC enum always has a name).

import gdb

SHOW_BYTES = 400        # as the interactive session shows a str
SHOW_ELEMS = 1000       # a slice's elements given a debugger


def _name(t):
    """A type's FC name: its typedef's, through any qualifiers."""
    t = t.unqualified()
    while t.code == gdb.TYPE_CODE_TYPEDEF:
        if t.name:
            return t.name
        t = t.target().unqualified()
    return t.name or t.tag or ''


def _escape(data):
    out = []
    for c in data:
        if c == 0x22 or c == 0x5c:
            out.append('\\' + chr(c))
        elif c == 0x0a:
            out.append('\\n')
        elif c == 0x09:
            out.append('\\t')
        elif c == 0x0d:
            out.append('\\r')
        elif c < 32 or c == 127:
            out.append('\\x%02x' % c)
        else:
            out.append(chr(c))
    return bytes(''.join(out), 'latin-1').decode('utf-8', 'replace')


def _show(v):
    try:
        return v.format_string()
    except gdb.error as e:
        return '<%s>' % e


class StrPrinter:
    def __init__(self, v):
        self.v = v

    def to_string(self):
        n = int(self.v['len'])
        p = int(self.v['ptr'])
        if n <= 0:
            return '""'
        try:
            data = gdb.selected_inferior().read_memory(p, min(n, SHOW_BYTES)).tobytes()
        except gdb.MemoryError:
            return '<str at 0x%x, len %d: unreadable>' % (p, n)
        return '"' + _escape(data) + ('"...' if n > SHOW_BYTES else '"')


class SlicePrinter:
    def __init__(self, v):
        self.v = v
        self.n = max(int(v['len']), 0)

    def to_string(self):
        if self.n > SHOW_ELEMS:
            return 'len %d' % self.n
        return None

    def children(self):
        p = self.v['ptr']
        for i in range(min(self.n, SHOW_ELEMS)):
            yield '[%d]' % i, (p + i).dereference()

    def display_hint(self):
        return 'array'


class OptionPrinter:
    def __init__(self, v):
        self.v = v

    def to_string(self):
        if not bool(self.v['is_some']):
            return 'none'
        if any(f.name == 'value' for f in self.v.type.strip_typedefs().fields()):
            return 'some(%s)' % _show(self.v['value'])
        return 'some(void())'


class NullOptionPrinter:
    """An option over a pointer: none is null."""
    def __init__(self, v):
        self.v = v

    def to_string(self):
        p = int(self.v.cast(self.v.type.strip_typedefs()))
        return 'some(0x%x)' % p if p else 'none'


class ResultPrinter:
    def __init__(self, v):
        self.v = v

    def to_string(self):
        err = int(self.v['err'])
        if err != 0:
            return 'err(%d)' % err
        if any(f.name == 'value' for f in self.v.type.strip_typedefs().fields()):
            return 'ok(%s)' % _show(self.v['value'])
        return 'ok(void())'


def _enumerator(t, x):
    for f in t.strip_typedefs().fields():
        if f.enumval == x:
            return f.name
    return None


class UnionPrinter:
    def __init__(self, v):
        self.v = v

    def to_string(self):
        t = self.v.type.strip_typedefs()
        tag = int(self.v['tag'])
        variant = _enumerator(self.v['tag'].type, tag)
        if variant is None:
            return '%s(tag %d)' % (_name(self.v.type), tag)
        head = '%s.%s' % (_name(self.v.type), variant)
        if any(f.name == 'payload' for f in t.fields()):
            payload = self.v['payload']
            if any(f.name == variant for f in payload.type.strip_typedefs().fields()):
                return '%s(%s)' % (head, _show(payload[variant]))
        return head


class EnumPrinter:
    def __init__(self, v):
        self.v = v

    def to_string(self):
        x = int(self.v)
        name = _enumerator(self.v.type, x)
        if name is None:
            return '%s(%d)' % (_name(self.v.type), x)
        return '%s.%s' % (_name(self.v.type), name)


class FunPrinter:
    def __init__(self, v):
        self.v = v

    def to_string(self):
        addr = int(self.v['fn'])
        if addr == 0:
            return '<fun>'
        try:
            block = gdb.block_for_pc(addr)
            if block is not None and block.function is not None:
                return '<fun %s>' % block.function.print_name
        except RuntimeError:
            pass
        return '<fun 0x%x>' % addr


class BytePrinter:
    """An i8 or u8, which C would show as a character."""
    def __init__(self, v):
        self.v = v

    def to_string(self):
        return str(int(self.v))


class ByteArrayPrinter:
    """A u8[N] or i8[N], which C would show as a string."""
    def __init__(self, v):
        self.v = v

    def children(self):
        lo, hi = self.v.type.strip_typedefs().range()
        for i in range(lo, hi + 1):
            yield '[%d]' % i, self.v[i]

    def display_hint(self):
        return 'array'


def _is_byte(t):
    return (t.strip_typedefs().code == gdb.TYPE_CODE_INT and t.sizeof == 1
            and _name(t) in ('i8', 'u8'))


def _fields(t):
    try:
        return t.fields()
    except TypeError:
        return []


def lookup(v):
    name = _name(v.type)
    t = v.type.strip_typedefs()
    if t.code == gdb.TYPE_CODE_PTR and name.endswith('?'):
        return NullOptionPrinter(v)
    if _is_byte(v.type):
        return BytePrinter(v)
    if t.code == gdb.TYPE_CODE_ARRAY and _is_byte(t.target()):
        return ByteArrayPrinter(v)
    if t.code == gdb.TYPE_CODE_ENUM:
        return EnumPrinter(v) if name else None     # a union's tag has none
    if t.code != gdb.TYPE_CODE_STRUCT:
        return None
    fields = _fields(t)
    names = [f.name for f in fields]
    if (fields and names[0] == 'tag' and fields[0].type.code == gdb.TYPE_CODE_ENUM
            and not _name(fields[0].type)):
        return UnionPrinter(v)
    if names == ['ptr', 'len']:
        if name == 'str':
            return StrPrinter(v)
        if name.endswith('[]'):
            return SlicePrinter(v)
    if name.endswith('?') and 'is_some' in names:
        return OptionPrinter(v)
    if name.endswith('!') and names[:1] == ['err']:
        return ResultPrinter(v)
    if names == ['fn', 'ctx'] and '->' in name:
        return FunPrinter(v)
    return None


_objfile = gdb.current_objfile()
if _objfile is not None:
    _objfile.pretty_printers.append(lookup)
else:
    gdb.pretty_printers.append(lookup)
