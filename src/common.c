#include "common.h"
#include <assert.h>
#include <limits.h>
#include <stdio.h>

/* ---- Slice length representation (--len-repr) ---- */

int g_len_repr = FC_LEN_REPR_DEFAULT;

int64_t fc_len_max(void) {
    switch (g_len_repr) {
    case 16: return INT16_MAX;
    case 32: return INT32_MAX;
    default: return INT64_MAX;
    }
}

/* ---- String-literal decoding ---- */

int hex_digit_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int simple_escape_byte(char c) {
    switch (c) {
    case 'n':  return '\n';
    case 't':  return '\t';
    case 'r':  return '\r';
    case '0':  return '\0';
    case '\\': return '\\';
    case '"':  return '"';
    case '\'': return '\'';
    case '%':  return '%';
    default:   return -1;
    }
}

bool interp_conv_class(char conv, InterpConvClass *out) {
    static const struct { char c; InterpConvClass cls; } CONVERSIONS[] = {
        { 'd', CONV_INTEGER }, { 'i', CONV_INTEGER }, { 'u', CONV_INTEGER },
        { 'x', CONV_INTEGER }, { 'X', CONV_INTEGER }, { 'o', CONV_INTEGER },
        { 'f', CONV_FLOAT },   { 'e', CONV_FLOAT },   { 'E', CONV_FLOAT },
        { 'g', CONV_FLOAT },   { 'G', CONV_FLOAT },
        { 's', CONV_STRING },  { 'c', CONV_CHAR },    { 'p', CONV_POINTER },
        { 'T', CONV_TYPE_NAME },
    };
    for (size_t i = 0; i < sizeof CONVERSIONS / sizeof CONVERSIONS[0]; i++)
        if (CONVERSIONS[i].c == conv) {
            if (out) *out = CONVERSIONS[i].cls;
            return true;
        }
    return false;
}

/* A digit run as a field value, saturating one past INTERP_MAX_FIELD. */
static const char *scan_field(const char *s, int64_t *out) {
    const int64_t sat = (int64_t)INTERP_MAX_FIELD + 1;
    for (; *s >= '0' && *s <= '9'; s++) {
        if (*out < sat) *out = *out * 10 + (*s - '0');
        if (*out > sat) *out = sat;
    }
    return s;
}

/* A leading `0` is the zero flag, not a width digit: C puts the flags ahead of
 * the width, so `%08d` is flag `0` and width 8, and `%00d` is the flag written
 * twice. */
int interp_spec_scan(const char *text, InterpSpec *out) {
    memset(out, 0, sizeof *out);
    out->precision = -1;
    const char *s = text;
    for (;; s++) {
        bool *slot;
        switch (*s) {
        case '-': slot = &out->minus; break;
        case '+': slot = &out->plus;  break;
        case ' ': slot = &out->space; break;
        case '#': slot = &out->hash;  break;
        case '0': slot = &out->zero;  break;
        default:  slot = NULL;        break;
        }
        if (!slot) break;
        if (*slot && !out->repeated) out->repeated = *s;
        *slot = true;
    }
    s = scan_field(s, &out->width);
    out->prec_at = (int)(s - text);
    if (*s == '.') {
        out->precision = 0;
        s = scan_field(s + 1, &out->precision);
    }
    if (!interp_conv_class(*s, NULL)) return 0;
    out->conversion = *s;
    return (int)(s - text) + 1;
}

/* Decode string-literal source text into raw bytes. The lexer has already
 * rejected malformed escapes, so every input decodes. Writes to `out` when
 * non-NULL and always returns the byte count, so the same routine sizes a
 * buffer and fills it. */
int decode_str_lit(const char *s, int slen, unsigned char *out) {
    int n = 0;
    for (int i = 0; i < slen; i++) {
        unsigned char b;
        if (s[i] == '\\' && i + 1 < slen) {
            i++;
            if (s[i] == 'x' && i + 2 < slen) {
                b = (unsigned char)((hex_digit_val(s[i + 1]) << 4) |
                                    hex_digit_val(s[i + 2]));
                i += 2;
            } else {
                int v = simple_escape_byte(s[i]);
                b = (unsigned char)(v >= 0 ? v : s[i]);   /* the lexer admits no other */
            }
        } else {
            b = (unsigned char)s[i];
        }
        if (out) out[n] = b;
        n++;
    }
    return n;
}

unsigned char *str_lit_bytes(const char *s, int slen, int *n) {
    *n = decode_str_lit(s, slen, NULL);
    unsigned char *buf = xmalloc((size_t)*n + 1);
    decode_str_lit(s, slen, buf);
    buf[*n] = '\0';
    return buf;
}

static _Noreturn void out_of_memory(void) {
    fprintf(stderr, "fcc: out of memory\n");
    exit(1);
}

void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) out_of_memory();
    return p;
}

void *xcalloc(size_t count, size_t size) {
    void *p = calloc(count ? count : 1, size ? size : 1);
    if (!p) out_of_memory();
    return p;
}

void *xrealloc(void *p, size_t n) {
    void *r = realloc(p, n ? n : 1);
    if (!r) out_of_memory();
    return r;
}

/* ---- Arena allocator ---- */

static ArenaPage *arena_new_page(size_t min_size) {
    size_t size = ARENA_PAGE_SIZE;
    if (min_size > size) size = min_size;
    ArenaPage *page = malloc(sizeof(ArenaPage) + size);
    if (!page) {
        out_of_memory();
    }
    page->next = NULL;
    page->used = 0;
    page->size = size;
    return page;
}

void arena_init(Arena *a) {
    a->first = arena_new_page(ARENA_PAGE_SIZE);
    a->current = a->first;
}

void *arena_alloc(Arena *a, size_t size) {
    /* Align to 8 bytes */
    size = (size + 7) & ~(size_t)7;

    if (a->current->used + size > a->current->size) {
        ArenaPage *page = arena_new_page(size);
        a->current->next = page;
        a->current = page;
    }

    void *ptr = a->current->data + a->current->used;
    a->current->used += size;
    memset(ptr, 0, size);
    return ptr;
}

char *arena_strdup(Arena *a, const char *s, int len) {
    /* A negative length is a caller bug (e.g. a source-span subtraction across
       unrelated buffers); the size_t cast would turn it into a huge
       allocation and an "out of memory" exit instead of a clear failure. */
    assert(len >= 0);
    char *dup = arena_alloc(a, (size_t)len + 1);
    memcpy(dup, s, (size_t)len);
    dup[len] = '\0';
    return dup;
}

void *arena_dup(Arena *a, const void *src, int count, size_t size) {
    if (count <= 0) return NULL;
    void *dup = arena_alloc(a, size * (size_t)count);
    memcpy(dup, src, size * (size_t)count);
    return dup;
}

void arena_free(Arena *a) {
    ArenaPage *page = a->first;
    while (page) {
        ArenaPage *next = page->next;
        free(page);
        page = next;
    }
    a->first = NULL;
    a->current = NULL;
}

/* ---- Exact-size string formatting ---- */

/* The formatted length. Measures on a copy of `ap`, because vsnprintf consumes
 * its va_list and the caller still needs `ap` for the real pass. */
static int format_len(const char *fmt, va_list ap) {
    va_list probe;
    va_copy(probe, ap);
    int n = vsnprintf(NULL, 0, fmt, probe);
    va_end(probe);
    /* vsnprintf only fails on an encoding error, which none of fcc's format
     * strings can produce; degrade to an empty string rather than a negative
     * allocation size. */
    return n < 0 ? 0 : n;
}

char *str_vsprintf(const char *fmt, va_list ap) {
    int n = format_len(fmt, ap);
    char *buf = malloc((size_t)n + 1);
    if (!buf) {
        out_of_memory();
    }
    vsnprintf(buf, (size_t)n + 1, fmt, ap);
    return buf;
}

char *str_sprintf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *buf = str_vsprintf(fmt, ap);
    va_end(ap);
    return buf;
}

char *arena_sprintf(Arena *a, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = format_len(fmt, ap);
    char *buf = arena_alloc(a, (size_t)n + 1);
    vsnprintf(buf, (size_t)n + 1, fmt, ap);
    va_end(ap);
    return buf;
}

char *str_appendf(char *acc, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = format_len(fmt, ap);
    size_t base = acc ? strlen(acc) : 0;
    char *buf = realloc(acc, base + (size_t)n + 1);
    if (!buf) {
        out_of_memory();
    }
    vsnprintf(buf + base, (size_t)n + 1, fmt, ap);
    va_end(ap);
    return buf;
}

/* ---- Strings and files ---- */

char *str_ndup(const char *s, size_t n) {
    char *copy = malloc(n + 1);
    if (!copy) out_of_memory();
    memcpy(copy, s, n);
    copy[n] = '\0';
    return copy;
}

char *str_dup(const char *s) {
    return str_ndup(s, strlen(s));
}

/* Reads until end of file, so a size the stream reports is only a hint for
 * the first buffer: a directory, which fopen opens on POSIX and whose
 * reported size is meaningless, fails at its first read instead of asking
 * for an impossible buffer; so does anything else that cannot be read. NULL
 * when the file cannot be opened or read, or holds INT_MAX bytes or more. */
char *read_file(const char *path, int *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    long hint = fseek(f, 0, SEEK_END) == 0 ? ftell(f) : -1;
    if (fseek(f, 0, SEEK_SET) != 0) hint = -1;
    /* Room for the hinted bytes, the read that finds end of file, and the
     * terminating NUL, so a file whose hint is right is read in one buffer. */
    size_t cap = hint >= 0 && hint < INT_MAX - 1 ? (size_t)hint + 2 : 4096;
    char *buf = xmalloc(cap);
    size_t n = 0;
    bool too_big = false;
    for (;;) {
        if (n + 1 == cap) {
            if (cap > (size_t)INT_MAX / 2) { too_big = true; break; }
            cap *= 2;
            buf = xrealloc(buf, cap);
        }
        size_t got = fread(buf + n, 1, cap - 1 - n, f);
        if (got == 0) break;
        n += got;
    }
    bool failed = too_big || ferror(f);
    fclose(f);
    if (failed) { free(buf); return NULL; }
    buf[n] = '\0';
    if (len) *len = (int)n;
    return buf;
}

/* ---- Paths ---- */

bool path_is_abs(const char *p) {
    if (p[0] == '/') return true;
#if defined(_WIN32)
    if (p[0] == '\\') return true;
    if (((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z')) && p[1] == ':')
        return true;
#endif
    return false;
}

char *path_dir(const char *path) {
    const char *slash = strrchr(path, '/');
    if (!slash) return str_dup(".");
    if (slash == path) return str_dup("/");
    return str_ndup(path, (size_t)(slash - path));
}

char *path_join(const char *dir, const char *rel) {
    size_t dn = strlen(dir), rn = strlen(rel);
    char *p = xmalloc(dn + 1 + rn + 1);
    memcpy(p, dir, dn);
    p[dn] = '/';
    memcpy(p + dn + 1, rel, rn);
    p[dn + 1 + rn] = '\0';
    return p;
}

/* ---- String interning ---- */

static uint32_t fnv1a(const char *s, int len) {
    uint32_t h = 2166136261u;
    for (int i = 0; i < len; i++) {
        h ^= (uint8_t)s[i];
        h *= 16777619u;
    }
    return h;
}

void intern_init(InternTable *t, Arena *a) {
    t->capacity = 256;
    t->count = 0;
    t->arena = a;
    t->entries = calloc((size_t)t->capacity, sizeof(InternEntry));
}

static void intern_grow(InternTable *t) {
    int new_cap = t->capacity * 2;
    InternEntry *new_entries = calloc((size_t)new_cap, sizeof(InternEntry));

    for (int i = 0; i < t->capacity; i++) {
        if (t->entries[i].str) {
            uint32_t idx = t->entries[i].hash & (uint32_t)(new_cap - 1);
            while (new_entries[idx].str) {
                idx = (idx + 1) & (uint32_t)(new_cap - 1);
            }
            new_entries[idx] = t->entries[i];
        }
    }

    free(t->entries);
    t->entries = new_entries;
    t->capacity = new_cap;
}

const char *intern(InternTable *t, const char *s, int len) {
    if (t->count * 2 >= t->capacity) {
        intern_grow(t);
    }

    uint32_t h = fnv1a(s, len);
    uint32_t idx = h & (uint32_t)(t->capacity - 1);

    for (;;) {
        InternEntry *e = &t->entries[idx];
        if (!e->str) {
            /* Empty slot: insert */
            char *interned = arena_strdup(t->arena, s, len);
            e->str = interned;
            e->length = len;
            e->hash = h;
            t->count++;
            return interned;
        }
        if (e->hash == h && e->length == len && memcmp(e->str, s, (size_t)len) == 0) {
            return e->str;
        }
        idx = (idx + 1) & (uint32_t)(t->capacity - 1);
    }
}

const char *intern_cstr(InternTable *t, const char *s) {
    return intern(t, s, (int)strlen(s));
}

const char *intern_sprintf(InternTable *t, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = format_len(fmt, ap);
    char *buf = malloc((size_t)n + 1);
    if (!buf) {
        out_of_memory();
    }
    vsnprintf(buf, (size_t)n + 1, fmt, ap);
    va_end(ap);
    const char *result = intern(t, buf, n);
    free(buf);
    return result;
}

char *ns_display_dup(const char *ns) {
    /* Each "__" (2 bytes) becomes "::" (2 bytes), so the length is unchanged. */
    char *buf = str_dup(ns);
    char *w = buf;
    for (const char *r = ns; *r; ) {
        if (r[0] == '_' && r[1] == '_') { *w++ = ':'; *w++ = ':'; r += 2; }
        else *w++ = *r++;
    }
    *w = '\0';
    return buf;
}

const char *ns_display(InternTable *t, const char *ns) {
    if (!ns || !strstr(ns, "__")) return ns;
    char *buf = ns_display_dup(ns);
    const char *out = intern_cstr(t, buf);
    free(buf);
    return out;
}

/* ---- C identifier hygiene ---- */

/* C reserved spellings that must be escaped before reaching C. Covers the C11
 * keywords, the `_Capital` keyword family, and the C23 keywords, plus the
 * <stdbool.h> and <assert.h> macros (an extern's header may bring the latter)
 * (bool/true/false/static_assert). `bool` is a legal FC field or binding name;
 * the other three are FC keywords, listed so the escape stays correct if that
 * changes. Spellings containing `__` are omitted because the lexer rejects
 * `__` in FC identifiers. */
static const char *const C_RESERVED[] = {
    "_Alignas", "_Alignof", "_Atomic", "_Bool", "_Complex", "_Generic",
    "_Imaginary", "_Noreturn", "_Static_assert", "_Thread_local",
    "alignas", "alignof", "asm", "auto", "bool", "break", "case", "char",
    "const", "constexpr", "continue", "default", "do", "double", "else",
    "enum", "extern", "false", "float", "for", "goto", "if", "inline", "int",
    "long", "nullptr", "register", "restrict", "return", "short", "signed",
    "sizeof", "static", "static_assert", "struct", "switch", "thread_local",
    "true", "typedef", "typeof", "typeof_unqual", "union", "unsigned", "void",
    "volatile", "while",
};

static bool is_c_reserved(const char *name) {
    if (!name) return false;
    for (size_t i = 0; i < sizeof(C_RESERVED) / sizeof(C_RESERVED[0]); i++) {
        if (strcmp(name, C_RESERVED[i]) == 0) return true;
    }
    return false;
}

const char *c_safe_ident(InternTable *t, const char *name) {
    if (!is_c_reserved(name)) return name;
    return intern_sprintf(t, "fc__%s", name);
}

/* c_safe_ident's escape also starts with `fc__`, but it is applied only to
 * member names (per-type namespaces), which never enter the symbol tables this
 * predicate gates. */
bool is_mangled_root_name(const char *name) {
    return name && strncmp(name, "fc__", 4) == 0;
}

/* Split non-overlapping from the left, the way the mangler joins components:
 * a component may start with `_`, so scanning for the last "__" would take
 * `fc__a___x` (component `_x`) apart one character off. */
const char *mangled_source_name(const char *cname) {
    const char *tail = cname;
    for (const char *p = cname; p[0] && p[1]; ) {
        if (p[0] == '_' && p[1] == '_') { tail = p + 2; p += 2; }
        else p++;
    }
    return tail;
}

/* ---- String-keyed hash map ---- */

uint64_t hash_bytes(const char *s, size_t n) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i++) { h ^= (unsigned char)s[i]; h *= 1099511628211ULL; }
    return h;
}

static HEnt *hmap_slot(HMap *m, const char *k, size_t n) {
    uint64_t h = hash_bytes(k, n);
    size_t i = (size_t)h & (m->cap - 1);
    for (;;) {
        HEnt *e = &m->e[i];
        if (!e->used) return e;
        if (e->klen == n && memcmp(e->key, k, n) == 0) return e;
        i = (i + 1) & (m->cap - 1);
    }
}

HEnt *hmap_get(HMap *m, const char *k, size_t n) {
    if (!m->cap) return NULL;
    HEnt *e = hmap_slot(m, k, n);
    return e->used ? e : NULL;
}

HEnt *hmap_put(HMap *m, const char *k, size_t n) {
    if (m->n * 2 + 2 > m->cap) {
        HMap nm = { xcalloc(m->cap ? m->cap * 2 : 64, sizeof(HEnt)), m->cap ? m->cap * 2 : 64, 0 };
        for (size_t i = 0; i < m->cap; i++)
            if (m->e[i].used) { *hmap_slot(&nm, m->e[i].key, m->e[i].klen) = m->e[i]; nm.n++; }
        free(m->e);
        *m = nm;
    }
    HEnt *e = hmap_slot(m, k, n);
    if (!e->used) { e->used = true; e->key = k; e->klen = n; m->n++; }
    return e;
}

void hmap_clear(HMap *m) {
    if (m->cap) memset(m->e, 0, m->cap * sizeof(HEnt));
    m->n = 0;
}

void hmap_free(HMap *m) { free(m->e); m->e = NULL; m->cap = m->n = 0; }
