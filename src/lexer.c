#include "lexer.h"
#include "diag.h"
#include "types.h"   /* type_from_int_suffix/type_from_float_suffix: the valid suffixes */
#include "platform.h" /* platform_file_size */
#include <ctype.h>
#include <stdio.h>

void lexer_init(Lexer *l, const char *source, InternTable *intern,
                const Flag *flags, int flag_count) {
    l->source = source;
    l->current = source;
    l->start = source;
    l->line = 1;
    l->col = 1;
    l->start_col = 1;
    l->start_line = 1;
    l->intern = intern;
    l->interp_depth = 0;
    l->interp_scan_fmt = false;
    l->interp_fmt_start = NULL;
    l->interp_fmt_len = 0;
    l->interp_fmt_line = 0;
    l->interp_fmt_col = 0;
    memset(l->interp_brace, 0, sizeof(l->interp_brace));
    memset(l->interp_edge, 0, sizeof(l->interp_edge));
    l->flags = flags;
    l->flag_count = flag_count;
    l->prev_kind = TOK_EOF;
    l->prev_prev_kind = TOK_EOF;
    l->abort_slot_input = NULL;
    l->abort_slot_output = NULL;
}

/* Publish the arrays a phase reads and builds (see Lexer.abort_slot_input). */
static void publish_phase(Lexer *l, Token *input, Token *output) {
    if (l->abort_slot_input) *l->abort_slot_input = input;
    if (l->abort_slot_output) *l->abort_slot_output = output;
}

/* Append to the current phase's output array and republish it. */
static void append_output(Lexer *l, Token **arr, int *len, int *cap, Token t) {
    DA_APPEND(*arr, *len, *cap, t);
    if (l->abort_slot_output) *l->abort_slot_output = *arr;
}

static char peek(Lexer *l)      { return *l->current; }
static char peek_next(Lexer *l) { return l->current[0] ? l->current[1] : '\0'; }
static char peek_at(Lexer *l, int n) {
    for (int i = 0; i < n; i++) if (l->current[i] == '\0') return '\0';
    return l->current[n];
}
static bool at_end(Lexer *l)    { return *l->current == '\0'; }

static char advance(Lexer *l) {
    char c = *l->current++;
    if (c == '\n') { l->line++; l->col = 1; }
    else { l->col++; }
    return c;
}

static bool match(Lexer *l, char expected) {
    if (at_end(l) || *l->current != expected) return false;
    advance(l);
    return true;
}

static Token make_token(Lexer *l, TokenKind kind) {
    return (Token){
        .kind = kind,
        .start = l->start,
        .length = (int)(l->current - l->start),
        .line = l->start_line,
        .col = l->start_col,
    };
}

static Token error_token(Lexer *l, const char *msg) {
    return (Token){
        .kind = TOK_ERROR,
        .start = msg,
        .length = (int)strlen(msg),
        .line = l->start_line,
        .col = l->start_col,
    };
}

static void skip_line_comment(Lexer *l) {
    while (!at_end(l) && *l->current != '\n') advance(l);
}

static void skip_block_comment(Lexer *l) {
    int depth = 1;
    while (!at_end(l) && depth > 0) {
        if (*l->current == '/' && peek_next(l) == '*') {
            advance(l); advance(l); depth++;
        } else if (*l->current == '*' && peek_next(l) == '/') {
            advance(l); advance(l); depth--;
        } else {
            advance(l);
        }
    }
    if (depth > 0) {
        SrcLoc loc = { .line = l->line, .col = l->col };
        diag_fatal(loc, "unterminated block comment");
    }
}

/* Every keyword, and the token kind it lexes as. */
#define KW(s, kind) { s, (int)sizeof(s) - 1, kind }
static const struct { const char *kw; int klen; TokenKind kind; } KEYWORDS[] = {
    KW("let", TOK_LET),
    KW("mut", TOK_MUT),
    KW("struct", TOK_STRUCT),
    KW("union", TOK_UNION),
    KW("enum", TOK_ENUM),
    KW("module", TOK_MODULE),
    KW("namespace", TOK_NAMESPACE),
    KW("import", TOK_IMPORT),
    KW("from", TOK_FROM),
    KW("as", TOK_AS),
    KW("extern", TOK_EXTERN),
    KW("private", TOK_PRIVATE),
    KW("match", TOK_MATCH),
    KW("with", TOK_WITH),
    KW("when", TOK_WHEN),
    KW("if", TOK_IF),
    KW("then", TOK_THEN),
    KW("else", TOK_ELSE),
    KW("for", TOK_FOR),
    KW("in", TOK_IN),
    KW("loop", TOK_LOOP),
    KW("do", TOK_DO),
    KW("break", TOK_BREAK),
    KW("continue", TOK_CONTINUE),
    KW("return", TOK_RETURN),
    KW("defer", TOK_DEFER),
    KW("ignore", TOK_IGNORE),
    KW("some", TOK_SOME),
    KW("true", TOK_TRUE),
    KW("false", TOK_FALSE),
    KW("none", TOK_NONE),
    KW("ok", TOK_OK),
    KW("err", TOK_ERR),
    KW("error", TOK_ERROR_KW),
    KW("void", TOK_VOID),
    KW("guarded", TOK_GUARDED),
    KW("unguarded", TOK_UNGUARDED),
    KW("checked", TOK_CHECKED),
    KW("unchecked", TOK_UNCHECKED),
    KW("alloc", TOK_ALLOC),
    KW("alloca", TOK_ALLOCA),
    KW("alloc_copy", TOK_ALLOC_COPY),
    KW("free", TOK_FREE),
    KW("size_of", TOK_SIZE_OF),
    KW("align_of", TOK_ALIGN_OF),
    KW("bit_cast", TOK_BIT_CAST),
    KW("enum_of", TOK_ENUM_OF),
    KW("default", TOK_DEFAULT),
    KW("const", TOK_CONST),
    KW("assert", TOK_ASSERT),
    KW("static_assert", TOK_STATIC_ASSERT),
    KW("error_name", TOK_ERROR_NAME),
    KW("atomic_load_acquire", TOK_ATOMIC_LOAD),
    KW("atomic_store_release", TOK_ATOMIC_STORE),
    KW("atomic_fetch_add", TOK_ATOMIC_FETCH_ADD),
    KW("atomic_fetch_sub", TOK_ATOMIC_FETCH_SUB),
    KW("atomic_exchange", TOK_ATOMIC_EXCHANGE),
    KW("atomic_compare_exchange", TOK_ATOMIC_CAS),
    KW("volatile_load", TOK_VOLATILE_LOAD),
    KW("volatile_store", TOK_VOLATILE_STORE),
    KW("asm", TOK_ASM),
};
#undef KW
#define KEYWORD_COUNT ((int)(sizeof KEYWORDS / sizeof KEYWORDS[0]))

int lexer_keyword_count(void) { return KEYWORD_COUNT; }

const char *lexer_keyword(int i) { return KEYWORDS[i].kw; }

static TokenKind check_keyword(const char *start, int len) {
    for (int i = 0; i < KEYWORD_COUNT; i++) {
        if (KEYWORDS[i].klen == len && memcmp(start, KEYWORDS[i].kw, (size_t)len) == 0)
            return KEYWORDS[i].kind;
    }
    return TOK_IDENT;
}

static Token scan_identifier(Lexer *l) {
    while (isalnum((unsigned char)peek(l)) || peek(l) == '_') advance(l);
    int len = (int)(l->current - l->start);
    /* Reject identifiers containing __ (double underscore), which is reserved
     * for the compiler's mangling of namespace and module paths. The exception
     * is the extern C-name position (`extern NAME` /
     * `extern struct|union NAME`): C symbols in the implementation-reserved
     * namespace (e.g. __errno_location) are emitted verbatim, not mangled.
     * The parser requires an `as` alias there so the FC-visible name has no
     * `__`. */
    bool extern_c_name_pos =
        l->prev_kind == TOK_EXTERN ||
        ((l->prev_kind == TOK_STRUCT || l->prev_kind == TOK_UNION) &&
         l->prev_prev_kind == TOK_EXTERN);
    TokenKind kw = check_keyword(l->start, len);
    if (kw == TOK_IDENT && !extern_c_name_pos) {
        for (int i = 0; i + 1 < len; i++) {
            if (l->start[i] == '_' && l->start[i + 1] == '_') {
                SrcLoc loc = { .line = l->line, .col = l->start_col };
                diag_fatal(loc, "identifier '%.*s' contains '__' (double underscore), "
                    "which is reserved", len, l->start);
            }
        }
    }
    return make_token(l, kw);
}

static bool is_bin_digit(char c) { return c == '0' || c == '1'; }
static bool is_oct_digit(char c) { return c >= '0' && c <= '7'; }
static bool is_dec_digit(char c) { return isdigit((unsigned char)c); }
static bool is_hex_digit(char c) { return isxdigit((unsigned char)c); }

/* Consume a run of digits in which a '_' may separate two digits: it needs a
 * digit on each side, so none may lead the run. The caller has consumed at
 * least one character. Returns whether any digit was consumed. */
static bool scan_digits(Lexer *l, bool (*is_digit)(char)) {
    bool any = false;
    while (is_digit(peek(l)) ||
           (peek(l) == '_' && is_digit(l->current[-1]) && is_digit(peek_next(l)))) {
        if (peek(l) != '_') any = true;
        advance(l);
    }
    return any;
}

/* Consume the radix prefix's letter, then the one '_' that may separate the
 * prefix from the first digit (`0x_ff`). The '_' is taken only when a digit of
 * the base follows it, so `0x_`, `0x__ff` and `0x_.8p1` still lack a digit. */
static void scan_radix_prefix(Lexer *l, bool (*is_digit)(char)) {
    advance(l); /* consume x, b or o */
    if (peek(l) == '_' && is_digit(peek_next(l))) advance(l);
}

/* An exponent: `marker` in either case, an optional sign, then decimal digits.
 * Consumed only when a digit follows immediately, so `1e3 - 2` stays a
 * subtraction. Returns whether one was consumed. */
static bool scan_exponent(Lexer *l, char marker) {
    if (tolower((unsigned char)peek(l)) != marker) return false;
    char c1 = peek_next(l);
    if (!isdigit((unsigned char)c1) &&
        !((c1 == '+' || c1 == '-') && isdigit((unsigned char)peek_at(l, 2))))
        return false;
    advance(l); /* consume the marker */
    if (peek(l) == '+' || peek(l) == '-') advance(l);
    scan_digits(l, is_dec_digit);
    return true;
}

/* A literal's type suffix, if any, and its token. A suffix is the run of
 * letters and digits after the number that starts with `lead` (`i`/`u` for an
 * integer, `f` for a float); it must be one `suffix_type` names. One `_` may
 * separate the last digit from the suffix (`1_000_i64`); a `_` that no suffix
 * follows is left for scan_number to reject. */
static Token finish_suffixed(Lexer *l, const char *lead, TokenKind kind,
                             Type *(*suffix_type)(const char *, int)) {
    int at = peek(l) == '_' ? 1 : 0;
    char c0 = peek_at(l, at);
    if (c0 && strchr(lead, c0) && isalnum((unsigned char)peek_at(l, at + 1))) {
        if (at) advance(l); /* consume the separator */
        const char *suffix = l->current;
        while (isalnum((unsigned char)peek(l))) advance(l);
        if (!suffix_type(suffix, (int)(l->current - suffix)))
            return error_token(l, "invalid suffix on numeric literal");
    }
    return make_token(l, kind);
}

/* An integer literal's type suffix (i8 ... usize), if any, and its token. */
static Token finish_int(Lexer *l) {
    return finish_suffixed(l, "iu", TOK_INT_LIT, type_from_int_suffix);
}

/* A float literal's f32/f64 suffix, if any, and its token. */
static Token finish_float(Lexer *l) {
    return finish_suffixed(l, "f", TOK_FLOAT_LIT, type_from_float_suffix);
}

static Token scan_number_body(Lexer *l) {
    if (l->current[-1] == '0') {
        char base = (char)tolower((unsigned char)peek(l));
        if (base == 'x') {
            scan_radix_prefix(l, is_hex_digit);
            bool has_digit = scan_digits(l, is_hex_digit);
            /* Hex float: optional .hexdigits + required [pP][+-]?digits exponent.
             * The 'p' exponent is mandatory in C99 hex floats because 'e' is a hex digit. */
            bool has_dot = false;
            if (peek(l) == '.' && isxdigit((unsigned char)peek_next(l))) {
                advance(l); /* consume . */
                bool frac = scan_digits(l, is_hex_digit);
                has_digit = has_digit || frac;
                has_dot = true;
            }
            bool has_exp = scan_exponent(l, 'p');
            if (has_dot && !has_exp) {
                SrcLoc loc = { .line = l->line, .col = l->start_col };
                diag_fatal(loc, "hex float literal requires a binary exponent ('p' or 'P' followed by decimal digits)");
            }
            if (has_dot || has_exp) {
                if (!has_digit) {
                    SrcLoc loc = { .line = l->line, .col = l->start_col };
                    diag_fatal(loc, "hex float literal requires at least one mantissa digit");
                }
                return finish_float(l);
            }
            if (!has_digit)
                return error_token(l, "a '0x' prefix must be followed by a hex digit");
            return finish_int(l);
        }
        if (base == 'b') {
            scan_radix_prefix(l, is_bin_digit);
            if (!scan_digits(l, is_bin_digit))
                return error_token(l, "a '0b' prefix must be followed by a binary digit");
            return finish_int(l);
        }
        if (base == 'o') {
            scan_radix_prefix(l, is_oct_digit);
            if (!scan_digits(l, is_oct_digit))
                return error_token(l, "a '0o' prefix must be followed by an octal digit");
            return finish_int(l);
        }
    }
    scan_digits(l, is_dec_digit);
    bool is_float = false;
    if (peek(l) == '.' && isdigit((unsigned char)peek_next(l))) {
        advance(l); /* consume . */
        scan_digits(l, is_dec_digit);
        is_float = true;
    }
    /* An e/E that does not start an exponent is not an identifier starting
     * where the number ended: `1e` can only be a mistyped exponent. */
    if (peek(l) == 'e' || peek(l) == 'E') {
        if (!scan_exponent(l, 'e'))
            return error_token(l, "float exponent requires at least one digit");
        is_float = true;
    }
    return is_float ? finish_float(l) : finish_int(l);
}

/* A numeric literal owns its suffix: scan_number_body consumes every valid one
 * (i8...usize, f32/f64, and the hex-float forms), so an identifier character
 * still adjacent to the literal is a malformed suffix: `1e9i32`, `42foo`,
 * `0x1fz`, a trailing `1_`. Reporting it here keeps the diagnostic on the
 * literal. Otherwise the token stream splits into a number and an identifier,
 * and the mistake surfaces later as a juxtaposed statement or an undefined
 * name. FC gives `1x` no meaning, so no valid program is rejected. */
static Token scan_number(Lexer *l) {
    Token t = scan_number_body(l);
    if (t.kind != TOK_ERROR && (isalnum((unsigned char)peek(l)) || peek(l) == '_'))
        return error_token(l, "invalid suffix on numeric literal");
    return t;
}

/* Check if position p (pointing past '%') is a format spec followed by '{'
 * (interp_spec_scan reads the spec). Returns the spec's length (not including
 * the '%' or the '{'), or 0 when there is none. */
static int check_interp_spec(const char *p) {
    InterpSpec spec;
    int n = interp_spec_scan(p, &spec);
    return n > 0 && p[n] == '{' ? n : 0;
}

/* A `%` that reads as a segment whose spec FC does not have: flags, a width
 * or a precision, then a run of letters that is not one conversion, then `{`,
 * as in `%ld{n}`, `%zu{n}` or `%b{n}` (spec: "Escape rules"). Reported, not
 * read as literal text, since such text is a segment written wrong far more
 * often than it is meant to print; `\%` writes it literally. `p` points past
 * the '%'. Returns true when it reported one. */
static bool report_malformed_interp_spec(Lexer *l, const char *p) {
    const char *s = p;
    while (*s == '-' || *s == '+' || *s == ' ' || *s == '#' || *s == '0') s++;
    while (isdigit((unsigned char)*s)) s++;
    if (*s == '.') {
        s++;
        while (isdigit((unsigned char)*s)) s++;
    }
    const char *letters = s;
    while (isalpha((unsigned char)*s)) s++;
    if (s == letters || *s != '{') return false;
    int head = (int)(letters - p), spec = (int)(s - p);
    SrcLoc loc = { .line = l->line, .col = l->col };
    /* A C length modifier ahead of a conversion FC has: FC takes the width
     * from the operand's type, so the spec without it is the one meant. */
    static const char *const LENGTH_MODIFIERS[] = { "hh", "ll", "h", "l", "j", "z", "t", "L" };
    for (size_t i = 0; i < sizeof LENGTH_MODIFIERS / sizeof LENGTH_MODIFIERS[0]; i++) {
        int m = (int)strlen(LENGTH_MODIFIERS[i]);
        if (s - letters == m + 1 && strncmp(letters, LENGTH_MODIFIERS[i], (size_t)m) == 0 &&
            interp_conv_class(letters[m], NULL)) {
            diag_error(loc, "format specifier '%%%.*s' has the C length modifier '%s', which "
                "FC does not use: the conversion takes the operand's width, so write "
                "'%%%.*s%c'", spec, p, LENGTH_MODIFIERS[i], head, p, letters[m]);
            return true;
        }
    }
    diag_error(loc, "unknown format specifier '%%%.*s': the conversions are d i u x X o "
        "f e E g G s c p T; write \\%% for a literal '%%'", spec, p);
    return true;
}

/* Consume one escape sequence, the current character being the one after its
 * backslash. Returns NULL, or the message for an invalid escape. The set is
 * the one decode_str_lit (common.c) decodes: the single-character escapes of
 * simple_escape_byte, and \xNN with exactly two hex digits, which the byte
 * counts built on the decoder assume. */
static const char *scan_escape(Lexer *l) {
    char esc = peek(l);
    if (simple_escape_byte(esc) >= 0) {
        advance(l);
        return NULL;
    }
    if (esc == 'x') {
        advance(l);
        for (int i = 0; i < 2; i++) {
            if (!isxdigit((unsigned char)peek(l)))
                return "\\x escape requires exactly two hex digits";
            advance(l);
        }
        return NULL;
    }
    return "unrecognized escape sequence";
}

/* ---- Multi-line strings ----
 *
 *     let usage = """
 *         usage: fq [options]
 *           -r   raw output
 *         """
 *
 * The text is the lines between the quotes. The closing ones stand first on
 * their line, and their column is the text's left edge, where every line
 * starts. The parts of such a string carry their text in Token.lit, with the
 * indentation gone and the line ends written as `\n`. */

/* An error at a place in the text, not at the literal's start. */
static Token error_at(Lexer *l, int line, int col, const char *msg) {
    l->start_line = line;
    l->start_col = col;
    return error_token(l, msg);
}

/* Whether this is code in a segment of a multi-line string, at any depth. */
static bool in_block_segment(Lexer *l) {
    for (int i = 0; i < l->interp_depth; i++)
        if (l->interp_edge[i]) return true;
    return false;
}

static bool is_block_quote(const char *p) {
    return p[0] == '"' && p[1] == '"' && p[2] == '"';
}

/* The end of the line p is on: its '\n', the '\r' before that, or the NUL. */
static const char *line_end(const char *p) {
    while (*p && *p != '\n' && !(p[0] == '\r' && p[1] == '\n')) p++;
    return p;
}

static const char *next_line(const char *end) {
    if (*end == '\r') end++;
    return *end == '\n' ? end + 1 : end;
}

/* With the lexer just past an opening `"""`: find the closing one, check the
 * layout of the lines between, and move to the first of them. Returns the
 * column of the left edge, or 0 with the error in *err. A line left of the one
 * the literal opens on cannot be its text, so a missing `"""` is found there
 * and not at the end of the file. */
static int open_block_string(Lexer *l, Token *err) {
    int open_line = l->start_line;
    const char *p = l->current;
    const char *end = line_end(p);
    for (; p < end; p++) {
        if (*p == ' ') continue;
        *err = error_token(l, "the text of a multi-line string starts on the line after its "
                              "opening '\"\"\"'; a string on one line takes '\"'");
        return 0;
    }
    const char *home = l->start;
    while (home > l->source && home[-1] != '\n') home--;
    int home_indent = 0;
    while (home[home_indent] == ' ') home_indent++;

    static const char UNTERMINATED[] = "unterminated multi-line string: its closing '\"\"\"' "
        "goes first on a line of its own, not left of the line that opens it";
    const char *first = next_line(end);
    int edge = 0;
    for (p = first; !edge; p = next_line(end)) {
        end = line_end(p);
        int indent = 0;
        while (p[indent] == ' ') indent++;
        bool blank = p + indent == end;
        if (!blank && indent < home_indent && p[indent] == '\t') break;     /* reported below */
        if (!*p || (!blank && indent < home_indent)) {
            *err = error_token(l, UNTERMINATED);
            return 0;
        }
        if (is_block_quote(p + indent)) edge = indent + 1;
    }
    int line = open_line + 1;
    for (p = first;; p = next_line(end), line++) {
        end = line_end(p);
        int indent = 0;
        while (p[indent] == ' ') indent++;
        if (edge && is_block_quote(p + indent)) break;
        if (p + indent == end) continue;
        if (edge ? indent >= edge - 1 : p[indent] != '\t') continue;
        *err = error_at(l, line, indent + 1, p[indent] == '\t'
            ? "tabs are not allowed; use spaces for indentation"
            : "text left of the closing '\"\"\"', whose column is the left edge of a "
              "multi-line string");
        return 0;
    }
    while (l->current < first) advance(l);
    return edge;
}

/* At the start of a line of multi-line text: step over the indentation. */
static void skip_to_edge(Lexer *l, int edge) {
    while (l->col < edge && peek(l) == ' ') advance(l);
}

/* Literal text under construction. */
typedef struct { char *buf; int len, cap; } LitText;

static void lit_add(LitText *t, const char *s, int n) {
    for (int i = 0; i < n; i++) DA_APPEND(t->buf, t->len, t->cap, s[i]);
}

/* Give `t` the text built for it, when it is part of a multi-line string. */
static Token take_text(Lexer *l, Token t, LitText *text, int edge) {
    if (edge) {
        t.lit = intern(l->intern, text->len ? text->buf : "", text->len);
        t.lit_len = text->len;
    }
    free(text->buf);
    return t;
}

/* Scan string literal text (after opening " or after closing } of interp expr).
 * If interpolation %spec{ is found, emits tok_kind and sets up FMT_SPEC state.
 * If the closing quote is found, emits STRING_LIT/CSTRING_LIT (plain) or
 * INTERP_END. tok_kind is TOK_INTERP_START (TOK_CINTERP_START for a cstring)
 * for the first segment, TOK_INTERP_MID for later ones. `edge` is 0, or the
 * left edge of a multi-line string (open_block_string). */
static Token scan_string_body(Lexer *l, TokenKind tok_kind, int edge) {
    const char *text_start = l->current;  /* start of literal text content */
    LitText text = {0};                   /* built only for a multi-line string */
    bool line_start = edge && tok_kind != TOK_INTERP_MID;
    int close = edge ? 3 : 1;

    /* A `"` string never spans a line: an unescaped newline ends the scan
     * and is reported as an unterminated string, so a missing closing quote is
     * caught on its own line instead of swallowing the rest of the file (and
     * never reaches codegen, which would emit a C literal spanning two lines).
     * Use \n for a newline byte. */
    for (;;) {
        if (line_start) {
            skip_to_edge(l, edge);
            line_start = false;
            if (is_block_quote(l->current)) break;
        }
        if (at_end(l)) break;       /* not reached in a multi-line string */
        char c = peek(l);
        if (!edge && (c == '"' || c == '\n')) break;
        if (edge && line_end(l->current) == l->current) {
            lit_add(&text, "\\n", 2);
            while (advance(l) != '\n') {}
            line_start = true;
            continue;
        }
        if (edge && c == '"') {
            if (is_block_quote(l->current)) {
                free(text.buf);
                return error_at(l, l->line, l->col, "the '\"\"\"' that closes a multi-line "
                    "string goes first on a line of its own; write \\\"\"\" for the text");
            }
            lit_add(&text, "\\\"", 2);
            advance(l);
            continue;
        }
        if (c == '\\') {
            const char *from = l->current;
            advance(l); /* skip backslash */
            if (at_end(l)) break;
            if (edge && line_end(l->current) == l->current) {
                while (advance(l) != '\n') {}       /* `\` leaves the line's end out */
                line_start = true;
                continue;
            }
            const char *err = scan_escape(l);
            if (err) {
                free(text.buf);
                const char *rest = l->current;
                while (*rest == ' ') rest++;
                if (edge && peek(l) == ' ' && line_end(rest) == rest)
                    return error_at(l, l->line, l->col, "spaces after the '\\' that ends this "
                        "line; it joins the next line only as the last character");
                return edge ? error_at(l, l->line, l->col - 1, err) : error_token(l, err);
            }
            if (edge) lit_add(&text, from, (int)(l->current - from));
            continue;
        }
        if (c == '%') {
            /* A `%` starts an interpolation only as %spec{; any other `%` is
             * literal text (and `\%`, consumed above, never starts one),
             * except one that reads as a segment with a spec FC lacks, which
             * is reported and then scanned on as text. */
            int spec_len = check_interp_spec(l->current + 1);
            if (spec_len == 0) report_malformed_interp_spec(l, l->current + 1);
            if (spec_len > 0) {
                /* Found interpolation: emit the text before it */
                Token t = {0};
                t.kind = tok_kind;
                t.start = text_start;
                t.length = (int)(l->current - text_start);
                t.line = l->start_line;
                t.col = l->start_col;
                if (edge && tok_kind != TOK_INTERP_MID) {
                    /* The literal's text begins lines below its quotes; the
                     * token begins past the first of them, as other strings'. */
                    t.start = l->start + (tok_kind == TOK_CINTERP_START ? 2 : 1);
                    t.length = (int)(l->current - t.start);
                }

                /* Advance past % */
                advance(l);

                /* Store format spec location for next scan_token call */
                l->interp_fmt_start = l->current;
                l->interp_fmt_len = spec_len;
                l->interp_fmt_line = l->line;
                l->interp_fmt_col = l->col;

                /* Advance past spec and opening { */
                for (int i = 0; i < spec_len; i++) advance(l);
                advance(l); /* consume { */

                /* Enter interpolation mode */
                if (l->interp_depth >= MAX_INTERP_DEPTH) {
                    free(text.buf);
                    return error_token(l, "string interpolation nested too deeply");
                }
                l->interp_depth++;
                l->interp_brace[l->interp_depth - 1] = 1;
                l->interp_edge[l->interp_depth - 1] = edge;
                l->interp_scan_fmt = true;

                return take_text(l, t, &text, edge);
            }
        }
        if (edge) lit_add(&text, l->current, 1);
        advance(l);
    }

    /* Reached the closing quote (or end of input / end of line) */
    if (at_end(l) || peek(l) == '\n') {
        free(text.buf);
        return error_token(l, "unterminated string");
    }

    if (tok_kind == TOK_INTERP_MID) {
        /* End of an interpolated string (after at least one interp segment) */
        Token t = {0};
        t.kind = TOK_INTERP_END;
        t.start = text_start;
        t.length = (int)(l->current - text_start);
        t.line = l->start_line;
        t.col = l->start_col;
        for (int i = 0; i < close; i++) advance(l);
        return take_text(l, t, &text, edge);
    }

    /* Plain string or cstring that found no interpolation */
    for (int i = 0; i < close; i++) advance(l);
    Token t = make_token(l, tok_kind == TOK_CINTERP_START ? TOK_CSTRING_LIT : TOK_STRING_LIT);
    return take_text(l, t, &text, edge);
}

/* A string literal from its opening quote on; kind is TOK_INTERP_START or
 * TOK_CINTERP_START. */
static Token scan_string(Lexer *l, TokenKind kind) {
    int edge = 0;
    if (is_block_quote(l->current)) {
        if (in_block_segment(l))
            return error_token(l, "a segment of a multi-line string stays on one line");
        for (int i = 0; i < 3; i++) advance(l);
        Token err;
        edge = open_block_string(l, &err);
        if (!edge) return err;
    } else {
        advance(l); /* opening " */
    }
    return scan_string_body(l, kind, edge);
}

static Token scan_char_lit(Lexer *l) {
    advance(l); /* opening ' */
    if (peek(l) == '\\') {
        advance(l); /* skip backslash */
        const char *err = scan_escape(l);
        if (err) return error_token(l, err);
    } else {
        /* Same one-line rule as strings: a raw newline ends the literal rather
         * than being taken as its byte (use '\n'). */
        if (at_end(l) || peek(l) == '\n') return error_token(l, "unterminated char literal");
        advance(l);
    }
    if (peek(l) != '\'') return error_token(l, "unterminated char literal");
    advance(l);
    return make_token(l, TOK_CHAR_LIT);
}

static Token scan_token(Lexer *l) {
    /* If we need to emit a format specifier from interpolation */
    if (l->interp_scan_fmt) {
        l->interp_scan_fmt = false;
        return (Token){
            .kind = TOK_FMT_SPEC,
            .start = l->interp_fmt_start,
            .length = l->interp_fmt_len,
            .line = l->interp_fmt_line,
            .col = l->interp_fmt_col,
        };
    }

    l->start = l->current;
    l->start_col = l->col;
    l->start_line = l->line;

    if (at_end(l)) return make_token(l, TOK_EOF);

    /* If inside interpolation expression, track brace depth */
    if (l->interp_depth > 0) {
        int idx = l->interp_depth - 1;
        if (peek(l) == '{') {
            l->interp_brace[idx]++;
        } else if (peek(l) == '}') {
            l->interp_brace[idx]--;
            if (l->interp_brace[idx] == 0) {
                /* Closing brace of interpolation expression.
                 * Resume scanning the string continuation. */
                advance(l); /* consume } */
                l->interp_depth--;
                return scan_string_body(l, TOK_INTERP_MID, l->interp_edge[idx]);
            }
        }
    }

    char c = advance(l);

    if (isalpha((unsigned char)c) || c == '_') {
        if (c == 'c' && peek(l) == '"') return scan_string(l, TOK_CINTERP_START);
        return scan_identifier(l);
    }

    if (isdigit((unsigned char)c)) return scan_number(l);

    if (c == '\'') {
        if (peek(l) == '\\') {
            l->current = l->start; l->col = l->start_col;
            return scan_char_lit(l);
        }
        if (isalpha((unsigned char)peek(l))) {
            const char *saved = l->current; int saved_col = l->col;
            advance(l);
            if (peek(l) == '\'') {
                l->current = l->start; l->col = l->start_col;
                return scan_char_lit(l);
            }
            l->current = saved; l->col = saved_col;
            while (isalnum((unsigned char)peek(l)) || peek(l) == '_') advance(l);
            /* Reject '__' in type variable names too, as for identifiers (the
             * leading apostrophe never matches). */
            int tvlen = (int)(l->current - l->start);
            for (int i = 0; i + 1 < tvlen; i++) {
                if (l->start[i] == '_' && l->start[i + 1] == '_') {
                    SrcLoc loc = { .line = l->line, .col = l->start_col };
                    diag_fatal(loc, "type variable '%.*s' contains '__' (double underscore), "
                        "which is reserved", tvlen, l->start);
                }
            }
            return make_token(l, TOK_TYPE_VAR);
        }
        l->current = l->start; l->col = l->start_col;
        return scan_char_lit(l);
    }

    if (c == '"') {
        l->current = l->start; l->col = l->start_col;
        return scan_string(l, TOK_INTERP_START);
    }

    if (c == '\n') {
        /* A multi-line string's layout is judged a line at a time. */
        if (in_block_segment(l))
            return error_token(l, "a segment of a multi-line string stays on one line");
        return make_token(l, TOK_NEWLINE);
    }

    switch (c) {
    case '+': return make_token(l, TOK_PLUS);
    case '*': return make_token(l, TOK_STAR);
    case '/': return make_token(l, TOK_SLASH);
    case '%': return make_token(l, TOK_PERCENT);
    case '^': return make_token(l, TOK_CARET);
    case '~': return make_token(l, TOK_TILDE);
    case '?': return make_token(l, TOK_QUESTION);
    case ';': return make_token(l, TOK_SEMICOLON);
    case '(': return make_token(l, TOK_LPAREN);
    case ')': return make_token(l, TOK_RPAREN);
    case '[': return make_token(l, TOK_LBRACKET);
    case ']': return make_token(l, TOK_RBRACKET);
    case '{': return make_token(l, TOK_LBRACE);
    case '}': return make_token(l, TOK_RBRACE);
    case ',': return make_token(l, TOK_COMMA);
    case '-': return match(l, '>') ? make_token(l, TOK_ARROW) : make_token(l, TOK_MINUS);
    case '=': return match(l, '=') ? make_token(l, TOK_EQEQ) : make_token(l, TOK_EQ);
    case '!': return match(l, '=') ? make_token(l, TOK_BANGEQ) : make_token(l, TOK_BANG);
    case '<':
        if (match(l, '=')) return make_token(l, TOK_LTEQ);
        if (match(l, '<')) return make_token(l, TOK_LTLT);
        return make_token(l, TOK_LT);
    case '>':
        if (match(l, '=')) return make_token(l, TOK_GTEQ);
        if (match(l, '>')) return make_token(l, TOK_GTGT);
        return make_token(l, TOK_GT);
    case '&': return match(l, '&') ? make_token(l, TOK_AMPAMP) : make_token(l, TOK_AMP);
    case '|': return match(l, '|') ? make_token(l, TOK_PIPEPIPE) : make_token(l, TOK_PIPE);
    case '.':
        if (match(l, '.')) return match(l, '.') ? make_token(l, TOK_ELLIPSIS) : make_token(l, TOK_DOTDOT);
        return make_token(l, TOK_DOT);
    case ':': return match(l, ':') ? make_token(l, TOK_COLONCOLON) : make_token(l, TOK_COLON);
    case '#': {
        while (*l->current == ' ') advance(l);
        const char *dir = l->current;
        /* Read only alpha chars for the directive keyword */
        while (isalpha((unsigned char)peek(l))) advance(l);
        int dlen = (int)(l->current - dir);
        if (dlen == 3 && memcmp(dir, "end", 3) == 0) return make_token(l, TOK_HASH_END);
        if (dlen == 4 && memcmp(dir, "else", 4) == 0) {
            /* Check for "else if": skip spaces, then look for "if" */
            const char *saved = l->current;
            int saved_col = l->col;
            while (*l->current == ' ') advance(l);
            if (l->current[0] == 'i' && l->current[1] == 'f' &&
                !isalpha((unsigned char)l->current[2]) && l->current[2] != '_') {
                advance(l); advance(l);
                return make_token(l, TOK_HASH_ELSE_IF);
            }
            /* Plain #else: restore position */
            l->current = saved;
            l->col = saved_col;
            return make_token(l, TOK_HASH_ELSE);
        }
        if (dlen == 2 && memcmp(dir, "if", 2) == 0) return make_token(l, TOK_HASH_IF);
        if (dlen == 5 && memcmp(dir, "embed", 5) == 0) return make_token(l, TOK_HASH_EMBED);
        if (dlen == 4 && memcmp(dir, "flag", 4) == 0) return make_token(l, TOK_HASH_FLAG);
        return error_token(l, "unknown preprocessor directive");
    }
    }

    return error_token(l, "unexpected character");
}

/* ---- Raw tokenization (phase 1) ---- */

static Token *raw_tokenize(Lexer *l, int *out_count) {
    Token *tokens = NULL;
    int len = 0, cap = 0;
    publish_phase(l, NULL, NULL);

    /* A first line beginning `#!` is a shebang, read by the system that runs
     * the file as a script, and skipped as a comment. */
    if (l->current[0] == '#' && l->current[1] == '!') skip_line_comment(l);

    for (;;) {
        /* Skip spaces and comments but not newlines */
        for (;;) {
            if (peek(l) == ' ' || peek(l) == '\r') { advance(l); continue; }
            if (peek(l) == '\t') {
                SrcLoc loc = { .line = l->line, .col = l->col };
                diag_fatal(loc, "tabs are not allowed; use spaces for indentation");
            }
            if (peek(l) == '/' && peek_next(l) == '/') { skip_line_comment(l); continue; }
            if (peek(l) == '/' && peek_next(l) == '*') {
                advance(l); advance(l);
                skip_block_comment(l);
                continue;
            }
            break;
        }

        Token t = scan_token(l);
        if (t.kind == TOK_ERROR) {
            SrcLoc loc = { .line = t.line, .col = t.col };
            diag_fatal(loc, "%.*s", t.length, t.start);
        }

        append_output(l, &tokens, &len, &cap, t);
        l->prev_prev_kind = l->prev_kind;
        l->prev_kind = t.kind;
        if (t.kind == TOK_EOF) break;
    }

    *out_count = len;
    return tokens;
}

/* ---- Conditional compilation filter (phase 1.5) ---- */

#define MAX_COND_DEPTH 32

/* Look up a flag by name. Returns NULL if not set. */
static const Flag *flag_lookup(const Flag *flags, int flag_count,
                                const char *name, int name_len) {
    for (int i = 0; i < flag_count; i++) {
        if (flags[i].name_len == name_len &&
            memcmp(flags[i].name, name, (size_t)name_len) == 0) {
            return &flags[i];
        }
    }
    return NULL;
}

/* Recursive-descent evaluator for #if expressions.
 *
 *   cond   = or_expr
 *   or_expr  = and_expr ('||' and_expr)*
 *   and_expr = unary    ('&&' unary)*
 *   unary    = '!' unary | primary
 *   primary  = '(' cond ')'
 *            | IDENT                     (presence check)
 *            | IDENT '==' STRING_LIT     (value equality)
 *            | IDENT '!=' STRING_LIT     (value inequality)
 */
typedef struct {
    Token *tokens;
    int count;
    int pos;
    const Flag *flags;
    int flag_count;
    SrcLoc directive_loc;  /* for error reporting */
} CondEval;

static bool eval_or(CondEval *e);

static SrcLoc tok_loc(Token t) {
    return (SrcLoc){ .line = t.line, .col = t.col };
}

/* True at the end of a directive's expression: past the last token, or at the
 * NEWLINE that ends the directive line. */
static bool at_expr_end(CondEval *e) {
    return e->pos >= e->count || e->tokens[e->pos].kind == TOK_NEWLINE;
}

static bool eval_primary(CondEval *e) {
    if (at_expr_end(e)) {
        diag_fatal(e->directive_loc, "unexpected end of #if expression");
    }
    Token t = e->tokens[e->pos];
    if (t.kind == TOK_LPAREN) {
        e->pos++;
        bool v = eval_or(e);
        if (at_expr_end(e) || e->tokens[e->pos].kind != TOK_RPAREN) {
            diag_fatal(tok_loc(t), "expected ')' in #if expression");
        }
        e->pos++;
        return v;
    }
    if (t.kind == TOK_IDENT) {
        e->pos++;
        const Flag *f = flag_lookup(e->flags, e->flag_count, t.start, t.length);
        if (!at_expr_end(e) && (e->tokens[e->pos].kind == TOK_EQEQ ||
                                e->tokens[e->pos].kind == TOK_BANGEQ)) {
            TokenKind op = e->tokens[e->pos].kind;
            e->pos++;
            if (at_expr_end(e) || e->tokens[e->pos].kind != TOK_STRING_LIT) {
                diag_fatal(tok_loc(t),
                    "expected string literal after '==' or '!=' in #if expression");
            }
            Token str_tok = e->tokens[e->pos];
            e->pos++;
            /* String literal token includes surrounding quotes; content is inside. */
            int content_len = str_tok.length - 2;
            const char *content = str_tok.start + 1;
            bool eq = false;
            if (f && f->value) {
                int value_len = (int)strlen(f->value);
                eq = (value_len == content_len &&
                      memcmp(f->value, content, (size_t)content_len) == 0);
            }
            return (op == TOK_EQEQ) ? eq : !eq;
        }
        /* Bare identifier: presence check */
        return f != NULL;
    }
    diag_fatal(tok_loc(t), "expected identifier, '!', or '(' in #if expression");
    return false;
}

static bool eval_unary(CondEval *e) {
    diag_stack_check(e->directive_loc);
    if (!at_expr_end(e) && e->tokens[e->pos].kind == TOK_BANG) {
        e->pos++;
        return !eval_unary(e);
    }
    return eval_primary(e);
}

static bool eval_and(CondEval *e) {
    bool left = eval_unary(e);
    while (!at_expr_end(e) && e->tokens[e->pos].kind == TOK_AMPAMP) {
        e->pos++;
        bool right = eval_unary(e);
        left = left && right;
    }
    return left;
}

static bool eval_or(CondEval *e) {
    bool left = eval_and(e);
    while (!at_expr_end(e) && e->tokens[e->pos].kind == TOK_PIPEPIPE) {
        e->pos++;
        bool right = eval_and(e);
        left = left || right;
    }
    return left;
}

/* Evaluate the expression starting at *i+1 (i points to the #if/#else if directive).
 * On return, *i points to the last token consumed by the expression (caller advances). */
static bool eval_cond_expr(Token *tokens, int count, int *i,
                            const Flag *flags, int flag_count,
                            SrcLoc directive_loc) {
    CondEval e = {
        .tokens = tokens,
        .count = count,
        .pos = *i + 1,
        .flags = flags,
        .flag_count = flag_count,
        .directive_loc = directive_loc,
    };
    if (at_expr_end(&e)) {
        diag_fatal(directive_loc, "#if requires an expression");
    }
    bool result = eval_or(&e);
    if (!at_expr_end(&e)) {
        diag_fatal(tok_loc(e.tokens[e.pos]),
            "unexpected token in #if expression");
    }
    *i = e.pos - 1;
    return result;
}

/* Filter out tokens in inactive #if/#else if/#else/#end branches.
 * Directive tokens are always stripped from output. */
static Token *filter_conditionals(Lexer *l, Token *tokens, int count,
                                   const Flag *flags, int flag_count,
                                   int *out_count) {
    Token *out = NULL;
    int olen = 0, ocap = 0;

    /* State stack: active[depth] = whether current branch is being included.
     * done[depth] = whether any branch at this level has been taken. */
    bool active[MAX_COND_DEPTH];
    bool done[MAX_COND_DEPTH];
    int depth = 0;
    active[0] = true;
    done[0] = true;

    for (int i = 0; i < count; i++) {
        Token t = tokens[i];

        if (t.kind == TOK_HASH_IF) {
            /* Validate column 1 */
            if (t.col != 1) {
                diag_fatal(tok_loc(t), "#if must appear at column 1");
            }
            bool parent_active = active[depth];
            depth++;
            if (depth >= MAX_COND_DEPTH) {
                diag_fatal(tok_loc(t), "too many nested #if directives");
            }
            bool cond = eval_cond_expr(tokens, count, &i, flags, flag_count, tok_loc(t));
            active[depth] = parent_active && cond;
            done[depth] = cond;
            /* Skip trailing newline after directive */
            if (i + 1 < count && tokens[i + 1].kind == TOK_NEWLINE) i++;
            continue;
        }

        if (t.kind == TOK_HASH_ELSE_IF) {
            if (t.col != 1) {
                diag_fatal(tok_loc(t), "#else if must appear at column 1");
            }
            if (depth == 0) {
                diag_fatal(tok_loc(t), "#else if without matching #if");
            }
            bool parent_active = (depth >= 2) ? active[depth - 1] : true;
            bool cond = eval_cond_expr(tokens, count, &i, flags, flag_count, tok_loc(t));
            active[depth] = parent_active && !done[depth] && cond;
            if (cond) done[depth] = true;
            if (i + 1 < count && tokens[i + 1].kind == TOK_NEWLINE) i++;
            continue;
        }

        if (t.kind == TOK_HASH_ELSE) {
            if (t.col != 1) {
                SrcLoc loc = { .line = t.line, .col = t.col };
                diag_fatal(loc, "#else must appear at column 1");
            }
            if (depth == 0) {
                SrcLoc loc = { .line = t.line, .col = t.col };
                diag_fatal(loc, "#else without matching #if");
            }
            bool parent_active = (depth >= 2) ? active[depth - 1] : true;
            active[depth] = parent_active && !done[depth];
            done[depth] = true;
            /* Skip trailing newline after directive */
            if (i + 1 < count && tokens[i + 1].kind == TOK_NEWLINE) i++;
            continue;
        }

        if (t.kind == TOK_HASH_END) {
            if (t.col != 1) {
                SrcLoc loc = { .line = t.line, .col = t.col };
                diag_fatal(loc, "#end must appear at column 1");
            }
            if (depth == 0) {
                SrcLoc loc = { .line = t.line, .col = t.col };
                diag_fatal(loc, "#end without matching #if");
            }
            depth--;
            /* Skip trailing newline after directive */
            if (i + 1 < count && tokens[i + 1].kind == TOK_NEWLINE) i++;
            continue;
        }

        /* Copy token if in an active branch */
        if (active[depth]) {
            append_output(l, &out, &olen, &ocap, t);
        }
    }

    if (depth != 0) {
        /* An #if is still open at the end of the input. */
        SrcLoc loc = { .line = tokens[count - 1].line, .col = 1 };
        diag_fatal(loc, "unclosed #if (missing #end)");
    }

    *out_count = olen;
    return out;
}

/* ---- #flag and #embed (phase 1.75) ---- */

/* The largest file `#embed` reads. Its bytes become literal text of up to
 * four characters a byte, which must fit a token's int length. */
#define EMBED_MAX_BYTES (256 << 20)

/* Bytes as the body of an FC string literal: printable ASCII as itself, with
 * `\`, `"` and `%` escaped (`\%`, so no `%...{` reads as an interpolation),
 * every other byte as \xNN. Interned, so the text lives as long as the AST
 * that points into it. */
static const char *literal_text(Lexer *l, const unsigned char *b, int n, int *out_len) {
    char *buf = xmalloc((size_t)n * 4 + 1);
    int k = 0;
    for (int i = 0; i < n; i++) {
        unsigned char c = b[i];
        if (c == '\\' || c == '"') { buf[k++] = '\\'; buf[k++] = (char)c; }
        else if (c == '%') { buf[k++] = '\\'; buf[k++] = '%'; }
        else if (c >= 0x20 && c < 0x7f) buf[k++] = (char)c;
        else {
            static const char hex[] = "0123456789abcdef";
            buf[k++] = '\\'; buf[k++] = 'x';
            buf[k++] = hex[c >> 4]; buf[k++] = hex[c & 15];
        }
    }
    const char *text = intern(l->intern, buf, k);
    free(buf);
    *out_len = k;
    return text;
}

/* A string literal token standing for the source text from `first` through
 * `last` (the `#flag`/`#embed` form), with body `text`. */
static Token literal_token(Token first, Token last, const char *text, int text_len) {
    return (Token){
        .kind = TOK_STRING_LIT,
        .start = first.start,
        .length = (int)(last.start + last.length - first.start),
        .line = first.line,
        .col = first.col,
        .lit = text,
        .lit_len = text_len,
    };
}

/* The value of `#flag name`: the flag's value as literal text. An unset or
 * bare flag is an error, and the literal is empty so checking goes on. */
static Token resolve_flag(Lexer *l, Token hash, Token name) {
    const Flag *f = flag_lookup(l->flags, l->flag_count, name.start, name.length);
    if (!f)
        diag_error(tok_loc(hash), "flag '%.*s' is not set; pass --flag %.*s=<value>",
                   name.length, name.start, name.length, name.start);
    else if (!f->value)
        diag_error(tok_loc(hash), "flag '%.*s' is set without a value; pass --flag %.*s=<value>",
                   name.length, name.start, name.length, name.start);
    int len = 0;
    const char *text = (f && f->value)
        ? literal_text(l, (const unsigned char *)f->value, (int)strlen(f->value), &len)
        : intern(l->intern, "", 0);
    return literal_token(hash, name, text, len);
}

/* The bytes of the file `#embed "path"` names as literal text. A relative
 * path resolves against the directory of the file being lexed. A file that
 * cannot be read is an error, and the literal is empty so checking goes on. */
static Token resolve_embed(Lexer *l, Token hash, Token path) {
    const char *body = path.lit ? path.lit : path.start + 1;
    int body_len = path.lit ? path.lit_len : path.length - 2;
    int n = decode_str_lit(body, body_len, NULL);
    char *rel = xmalloc((size_t)n + 1);
    decode_str_lit(body, body_len, (unsigned char *)rel);
    rel[n] = '\0';

    int len = 0;
    const char *text = intern(l->intern, "", 0);
    if ((int)strlen(rel) != n || n == 0) {
        diag_error(tok_loc(path), "#embed path must be a non-empty file name with no NUL bytes");
        free(rel);
        return literal_token(hash, path, text, len);
    }
    char *dir = (l->filename && !path_is_abs(rel)) ? path_dir(l->filename) : NULL;
    char *full = dir && strcmp(dir, ".") != 0 ? path_join(dir, rel) : str_dup(rel);
    free(dir);
    int64_t fsize = platform_file_size(full);
    int size = 0;
    char *bytes = NULL;
    if (fsize > EMBED_MAX_BYTES)
        diag_error(tok_loc(path), "#embed file '%s' is %lld bytes; the limit is %d",
                   full, (long long)fsize, EMBED_MAX_BYTES);
    else if (fsize < 0 || !(bytes = read_file(full, &size)))
        diag_error(tok_loc(path), "#embed cannot read '%s'", full);
    else
        text = literal_text(l, (const unsigned char *)bytes, size, &len);
    free(bytes);
    free(full);
    free(rel);
    return literal_token(hash, path, text, len);
}

/* Replace each `#flag name` and `#embed "path"` with the string literal it
 * stands for, in place. Runs after the conditional filter, so a form in an
 * inactive branch is never resolved. An `#embed` path may itself be a
 * `#flag`. The operand must be on the same line. */
static int resolve_hash_forms(Lexer *l, Token *t, int count) {
    int out = 0;
    for (int i = 0; i < count; i++) {
        Token h = t[i];
        if (h.kind != TOK_HASH_FLAG && h.kind != TOK_HASH_EMBED) {
            t[out++] = h;
            continue;
        }
        bool same_line = i + 1 < count && t[i + 1].line == h.line &&
                         t[i + 1].kind != TOK_NEWLINE && t[i + 1].kind != TOK_EOF;
        if (h.kind == TOK_HASH_FLAG) {
            if (!same_line || t[i + 1].kind != TOK_IDENT) {
                diag_error(tok_loc(h), "#flag must be followed by a flag name");
                t[out++] = literal_token(h, h, intern(l->intern, "", 0), 0);
                continue;
            }
            t[out++] = resolve_flag(l, h, t[i + 1]);
            i++;
            continue;
        }
        /* #embed: its path is a string literal or a #flag. */
        if (same_line && t[i + 1].kind == TOK_HASH_FLAG && i + 2 < count &&
            t[i + 2].kind == TOK_IDENT && t[i + 2].line == h.line) {
            Token flag = resolve_flag(l, t[i + 1], t[i + 2]);
            Token lit = flag.lit_len > 0 ? resolve_embed(l, h, flag) : flag;
            t[out++] = literal_token(h, t[i + 2], lit.lit, lit.lit_len);
            i += 2;
            continue;
        }
        if (!same_line || t[i + 1].kind != TOK_STRING_LIT) {
            diag_error(tok_loc(h), "#embed must be followed by a string literal path");
            t[out++] = literal_token(h, h, intern(l->intern, "", 0), 0);
            continue;
        }
        t[out++] = resolve_embed(l, h, t[i + 1]);
        i++;
    }
    return out;
}

/* Check if a token kind is valid inside a type argument list <...> */
static bool is_type_arg_token(TokenKind k) {
    switch (k) {
    case TOK_IDENT: case TOK_TYPE_VAR: case TOK_VOID: case TOK_ERROR_KW:
    case TOK_LT: case TOK_GT:
    case TOK_COMMA:
    case TOK_DOT:                       /* module-qualified type: m.point */
    case TOK_QUESTION: case TOK_STAR: case TOK_BANG:
    case TOK_LBRACKET: case TOK_RBRACKET:
    case TOK_LPAREN: case TOK_RPAREN:
    case TOK_LBRACE: case TOK_RBRACE:   /* tuple type {T1, T2} as a generic arg */
    case TOK_ARROW:
    case TOK_EXTERN:                    /* C function pointer: extern (i32) -> i32 */
    case TOK_CONST:
    case TOK_INT_LIT: case TOK_MINUS:   /* const generic argument: wide<256>, wide<-1> */
    case TOK_SIZE_OF: case TOK_ALIGN_OF:  /* rejected in pass2 with the reason */
    case TOK_PLUS: case TOK_SLASH: case TOK_PERCENT:  /* bare const arithmetic: wide<'n * 2> */
        return true;
    default:
        return false;
    }
}

int type_args_scan(const Token *tokens, int count, int start, bool across_lines) {
    int scan = start;
    int depth = 1;
    int paren = 0;
    while (scan < count && depth > 0) {
        TokenKind k = tokens[scan].kind;
        if (across_lines && k == TOK_NEWLINE) { scan++; continue; }
        /* Inside parentheses any token is admitted (a parenthesized const
         * expression takes any expression, including shifts and comparisons)
         * and angle tokens don't count toward the <...> depth. */
        if (k == TOK_LPAREN) { paren++; scan++; continue; }
        if (k == TOK_RPAREN) { if (--paren < 0) return -1; scan++; continue; }
        if (paren > 0) {
            if (k == TOK_NEWLINE || k == TOK_EOF) return -1;
            scan++;
            continue;
        }
        if (k == TOK_LT) { depth++; scan++; continue; }
        if (k == TOK_GT) { depth--; scan++; continue; }
        if (k == TOK_GTGT) {
            /* '>>' closes two levels (split in type-argument context) */
            depth -= 2;
            if (depth < 0) return -1; /* unbalanced: read as comparison/shift */
            scan++;
            continue;
        }
        if (!is_type_arg_token(k)) return -1;
        scan++;
    }
    if (paren != 0 || depth != 0 || scan >= count) return -1;
    return scan;
}

bool ends_bare_instance(TokenKind k) {
    switch (k) {
    case TOK_NEWLINE: case TOK_DEDENT: case TOK_EOF:
    case TOK_RPAREN: case TOK_RBRACKET: case TOK_RBRACE:
    case TOK_COMMA: case TOK_SEMICOLON: case TOK_EQ:
    case TOK_THEN: case TOK_ELSE: case TOK_DO: case TOK_WITH: case TOK_WHEN:
    case TOK_INTERP_MID: case TOK_INTERP_END:
    case TOK_EQEQ: case TOK_BANGEQ: case TOK_AMPAMP: case TOK_PIPEPIPE: case TOK_PIPE:
        return true;
    default:
        return false;
    }
}

/* ---- Layout pass (phase 2): insert INDENT/DEDENT/NEWLINE ---- */

#define MAX_INDENT 128

static Token make_layout_token(TokenKind kind, int line, int col) {
    return (Token){ .kind = kind, .start = "", .length = 0, .line = line, .col = col };
}

static bool is_always_block_former(TokenKind k) {
    return k == TOK_ARROW || k == TOK_WITH || k == TOK_THEN ||
           k == TOK_ELSE || k == TOK_LOOP || k == TOK_DO ||
           k == TOK_GUARDED || k == TOK_UNGUARDED ||
           k == TOK_CHECKED || k == TOK_UNCHECKED;
}

/* A `(`, `[` or `{` left open. */
typedef struct {
    int base;               /* the blocks open where it stands */
    bool saw_decl_keyword;  /* the enclosing line's state, resumed at its close */
    bool in_for_header;
} Bracket;

/* The layout pass's state. Inside brackets a line break means nothing, until a
 * line ends with a token that opens a block: layout then applies in that block
 * as it does anywhere, and stops applying where the block ends. */
typedef struct {
    Lexer *l;
    Token *out;
    int olen, ocap;
    int indent_stack[MAX_INDENT];       /* the columns of the open blocks */
    bool is_match_block[MAX_INDENT];    /* true if this level is a same-level match block */
    int indent_depth;
    Bracket *brackets;
    int bracket_count, bracket_cap;
    bool saw_decl_keyword;  /* let/struct/union/enum/error/module on current line */
    bool in_for_header;     /* between `for` and its `in`, where a comma separates names */
    TokenKind last_kind;    /* last non-NEWLINE token emitted */
} Layout;

static void layout_emit(Layout *y, Token t) {
    append_output(y->l, &y->out, &y->olen, &y->ocap, t);
}

static void open_block(Layout *y, Token first, bool is_match) {
    if (++y->indent_depth >= MAX_INDENT) {
        free(y->brackets);
        diag_fatal_simple("indentation too deep");
    }
    y->indent_stack[y->indent_depth] = first.col;
    y->is_match_block[y->indent_depth] = is_match;
    layout_emit(y, make_layout_token(TOK_INDENT, first.line, first.col));
}

static void close_block(Layout *y, Token at) {
    y->indent_depth--;
    layout_emit(y, make_layout_token(TOK_DEDENT, at.line, at.col));
}

/* The blocks open outside the innermost open bracket, which nothing inside it
 * closes. */
static int layout_base(const Layout *y) {
    return y->bracket_count ? y->brackets[y->bracket_count - 1].base : 0;
}

/* Whether line breaks mean nothing here: in brackets, and in no block opened
 * inside the innermost. */
static bool layout_suspended(const Layout *y) {
    return y->bracket_count && y->indent_depth == layout_base(y);
}

/* Close the same-level match blocks that `next`, the first token of a line,
 * does not go on with as another arm. */
static void close_match_blocks(Layout *y, Token next, Token at) {
    while (y->indent_depth > layout_base(y) && y->is_match_block[y->indent_depth] &&
           next.col <= y->indent_stack[y->indent_depth]) {
        if (next.col == y->indent_stack[y->indent_depth] && next.kind == TOK_PIPE)
            break; /* still in match block: peer arm */
        close_block(y, at);
    }
}

/* A line break at `at`, before the line that starts with `next`. */
static void layout_line_break(Layout *y, Token at, Token next) {
    bool block_former = is_always_block_former(y->last_kind) ||
                        (y->last_kind == TOK_EQ && y->saw_decl_keyword);
    y->saw_decl_keyword = false;

    close_match_blocks(y, next, at);

    int col = y->indent_stack[y->indent_depth];
    if (block_former && next.col > col) {
        open_block(y, next, false);
    } else if (y->last_kind == TOK_WITH && next.col == col && next.kind == TOK_PIPE) {
        /* Match block at same indentation level (F#-style) */
        open_block(y, next, true);
    } else if (layout_suspended(y)) {
        /* Nothing: the expression in the brackets goes on. */
    } else if (next.col == col) {
        /* Peer separator, but not after INDENT or at the start */
        if (y->olen > 0 && y->out[y->olen - 1].kind != TOK_INDENT &&
            y->out[y->olen - 1].kind != TOK_NEWLINE)
            layout_emit(y, make_layout_token(TOK_NEWLINE, at.line, at.col));
    } else if (next.col < col) {
        /* Dedent: pop until we match */
        while (y->indent_depth > layout_base(y) && next.col < y->indent_stack[y->indent_depth])
            close_block(y, at);
        /* After dedent, close any match block we landed on */
        close_match_blocks(y, next, at);
        if (layout_suspended(y)) return;
        if (next.col != y->indent_stack[y->indent_depth]) {
            SrcLoc loc = { .line = next.line, .col = next.col };
            free(y->brackets);
            diag_fatal(loc, "inconsistent indentation (col %d does not match any block)", next.col);
        }
        /* Emit newline after dedents for peer separation */
        if (y->olen > 0 && y->out[y->olen - 1].kind != TOK_NEWLINE)
            layout_emit(y, make_layout_token(TOK_NEWLINE, at.line, at.col));
    }
    /* Otherwise next is further right but not after a block-former: a
     * continuation line, whose tokens continue the current expression. */
}

/* Close the blocks opened inside the innermost open bracket: at its end, or at a
 * comma, which goes on with what the bracket lists. */
static void close_bracket_blocks(Layout *y, Token at) {
    while (y->indent_depth > layout_base(y)) close_block(y, at);
}

Token *lexer_tokenize(Lexer *l, int *out_count) {
    int raw_count;
    Token *raw = raw_tokenize(l, &raw_count);

    /* Filter conditional compilation directives */
    int filtered_count;
    publish_phase(l, raw, NULL);
    Token *filtered = filter_conditionals(l, raw, raw_count,
        l->flags, l->flag_count, &filtered_count);
    publish_phase(l, filtered, NULL);
    free(raw);
    raw = filtered;
    raw_count = resolve_hash_forms(l, filtered, filtered_count);

    Layout y = { .l = l, .last_kind = TOK_EOF };
    y.indent_stack[0] = 1;  /* base column */
    int type_args_end = 0;  /* past the `name<...>` read last, whose commas are its own */

    for (int i = 0; i < raw_count; i++) {
        Token t = raw[i];

        if (t.kind == TOK_NEWLINE) {
            /* Find next non-newline token */
            int j = i + 1;
            while (j < raw_count && raw[j].kind == TOK_NEWLINE) j++;
            i = j - 1;      /* skip the newlines read here */
            if (j < raw_count && raw[j].kind != TOK_EOF) layout_line_break(&y, t, raw[j]);
            continue;
        }

        /* Skip raw EOF; we emit our own after the DEDENTs */
        if (t.kind == TOK_EOF) continue;

        switch (t.kind) {
        case TOK_LPAREN: case TOK_LBRACKET: case TOK_LBRACE: {
            Bracket b = { y.indent_depth, y.saw_decl_keyword, y.in_for_header };
            DA_APPEND(y.brackets, y.bracket_count, y.bracket_cap, b);
            y.saw_decl_keyword = y.in_for_header = false;
            break;
        }
        case TOK_RPAREN: case TOK_RBRACKET: case TOK_RBRACE:
            if (y.bracket_count > 0) {
                close_bracket_blocks(&y, t);
                Bracket b = y.brackets[--y.bracket_count];
                y.saw_decl_keyword = b.saw_decl_keyword;
                y.in_for_header = b.in_for_header;
            }
            break;
        case TOK_COMMA:
            if (y.bracket_count > 0 && !y.in_for_header && i >= type_args_end)
                close_bracket_blocks(&y, t);
            break;
        case TOK_LT:
            /* The parser tells `f<a, b>(c)` from two comparisons by whether `f` is
             * generic, which is not known here: the spacing is. */
            if (i >= type_args_end && i > 0 && raw[i - 1].kind == TOK_IDENT &&
                raw[i - 1].start + raw[i - 1].length == t.start) {
                int end = type_args_scan(raw, raw_count, i + 1, true);
                if (end >= 0 && (raw[end].kind == TOK_LPAREN || raw[end].kind == TOK_DOT ||
                                 ends_bare_instance(raw[end].kind)))
                    type_args_end = end;
            }
            break;
        case TOK_FOR: y.in_for_header = true; break;
        case TOK_IN:  y.in_for_header = false; break;
        case TOK_LET: case TOK_STRUCT: case TOK_UNION: case TOK_ENUM: case TOK_ERROR_KW:
        case TOK_MODULE:
            y.saw_decl_keyword = true;
            break;
        default:
            break;
        }

        layout_emit(&y, t);
        y.last_kind = t.kind;
    }

    /* Emit remaining DEDENTs and our EOF, located at the raw stream's EOF (the
       raw array always ends with one) so end-of-file diagnostics point at the
       end of the source instead of the meaningless 0:0. */
    Token raw_eof = raw[raw_count - 1];
    while (y.indent_depth > 0) close_block(&y, raw_eof);
    layout_emit(&y, make_layout_token(TOK_EOF, raw_eof.line, raw_eof.col));

    publish_phase(l, NULL, y.out);
    free(raw);
    free(y.brackets);
    *out_count = y.olen;
    return y.out;
}
