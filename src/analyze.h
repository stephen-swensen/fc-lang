#pragma once
#include "common.h"
#include "ast.h"
#include "pass1.h"
#include "monomorph.h"
#include "diag.h"
#include "lexer.h"   /* Flag */

/* Non-fatal front end (lexer -> parser -> pass1 -> pass2 -> mono discovery and
 * finalize) over an in-memory source string, for the in-process LSP server
 * (src/lsp.c).
 *
 * Unlike the CLI path in main.c, analyze():
 *   - captures diagnostics as structured records instead of printing to stderr,
 *   - never calls exit(): a fatal error (every lexical error, and an
 *     internal compiler error in pass1, pass2 or mono) is caught via longjmp and
 *     recorded, with `aborted` set,
 *   - runs pass2 even when parsing or pass1 reported errors,
 *   - runs mono discovery and finalize only when pass2 reported no errors (as
 *     the CLI does), for the errors they report, and never runs codegen
 *     (queries only need the typed AST and symbols),
 *   - keeps the typed AST, symbols and arena alive in the result for
 *     hover/definition/completion/codeLens queries.
 *
 * pass2 annotates the arena-allocated AST in place (Expr.type,
 * ident.resolved_sym, let_expr.let_type, param types, ...), so the "typed AST"
 * is the arena, program and symtab held by the result. */

typedef struct Diagnostic {
    SrcLoc loc;        /* resolved filename (interned/owned), 1-based line/col */
    char  *message;    /* arena-owned, no "file:line:col:" prefix */
} Diagnostic;

/* An extra already-in-memory source merged into the analysis (e.g. a stdlib
 * file so `import ... from std::...` resolves). text must be NUL-terminated.
 * With a lex cache, analyze() lexes a copy the cache owns, so the text need
 * only last through the call; without one, the result's AST points into it
 * and it must outlive the result. */
typedef struct AnalysisSource {
    const char *filename;   /* stable for the analysis */
    const char *text;       /* NUL-terminated */
    int         len;
} AnalysisSource;

/* ---- Lex cache (session-scoped, owned by the LSP server) ----
 *
 * Caches the lexer's token array per feed file, so unchanged feed sources (the
 * stdlib and sibling/lsp.rsp files) are not re-lexed on every keystroke;
 * analyze() re-parses from the cached tokens. The parser only reads tokens and
 * the lexer never interns, so a re-parse gives the same AST as a re-lex. The
 * primary edited buffer is always lexed fresh. Passing a NULL cache to
 * analyze() re-lexes everything.
 *
 * One slot per feed path: a content or flag change replaces the slot, so the
 * cache grows with the number of distinct feed files the session has seen, not
 * with edits. The owned `text` keeps the cached tokens' (and
 * the parsed AST's literal) `start` pointers valid across analyses. */
typedef struct LexCacheEntry {
    char       *path;        /* slot key: the feed source's filename (owned) */
    uint64_t    flags_sig;   /* identity of the conditional-compile flag set */
    uint64_t    hash;        /* FNV-1a 64 of the source bytes */
    int         len;         /* source length (with hash, validates content) */
    char       *text;        /* owned NUL-terminated copy; tokens point into it */
    Token      *tokens;      /* owned token array (not in any result's token_arrays) */
    int         token_count;
} LexCacheEntry;

typedef struct LexCache {
    LexCacheEntry *entries;  /* one slot per distinct feed path; linear scan */
    int count, cap;
} LexCache;

/* Free every cached entry (path/text/tokens) and the entry array. */
void lexcache_free(LexCache *c);

/* One unit of a script: the table it declared its names in, and where in the
 * script its item begins. */
typedef struct ScriptUnit {
    SymbolTable *table;
    int          line, col;
} ScriptUnit;

typedef struct AnalysisResult {
    Arena            arena;        /* owns AST, types, interned names, diag messages */
    InternTable      intern;
    Program         *program;      /* merged program; NULL if aborted before parse */
    SymbolTable      symtab;
    MonoTable        mono;
    FileImportScopes file_scopes;

    Diagnostic      *diags;        /* malloc'd dynamic array */
    int              diag_count, diag_cap;

    bool             aborted;      /* a fatal error (lexical or internal) longjmp'd
                                    * out of the analysis */
    bool             typed;        /* pass2 ran: the well-formed parts of the AST carry
                                    * their inferred types. pass2 runs past recoverable
                                    * parse/pass1 errors, so this is true for ordinary
                                    * mid-typing states (a broken line leaves
                                    * EXPR_ERROR/poison nodes the queries skip). It is
                                    * false only after an abort (see `aborted`),
                                    * where the AST has no type info; the server then
                                    * falls back to the last good analysis for
                                    * type-aware queries. */

    char            *source;       /* owned copy of the primary document text */
    int              source_len;
    const char      *filename;     /* arena-owned copy of the primary filename */

    /* malloc'd token arrays (one per merged source) freed in analysis_free */
    Token          **token_arrays;
    int              token_array_count, token_array_cap;

    /* Lexer abort-cleanup slots (see lexer.h): hold a tokenization's in-progress
     * arrays so an abort during lexing can free them. NULL on a clean run. */
    Token           *lex_input;
    Token           *lex_output;

    /* A script's analysis (analyze_script): the session's units in the order
     * they are entered, and the newest unit's table, which is chained through
     * the earlier units' to `symtab`, the loaded files'. For a file, no units,
     * and `top` is &symtab. Lookups through `top` find a name's newest
     * declaration; a query at a position wants the units entered before it
     * (analysis_scope_at). */
    ScriptUnit      *units;        /* malloc'd; each table malloc'd */
    int              unit_count, unit_cap;
    SymbolTable     *top;
} AnalysisResult;

/* Analyze `source` (NUL-terminated copy made internally) under `filename`,
 * merging `extra` sources (may be NULL/0). `flags`/`flag_count` are the
 * conditional-compilation flags (caller-owned, borrowed for the call): host
 * auto-detect and/or lsp.rsp `--flag`s. `len_repr` is the slice length width
 * (16, 32 or 64) the analysis runs under, as `--len-repr` sets it for the CLI;
 * the previous setting is restored on return. `cache` (may be NULL) is a
 * session-scoped lex cache for the feed sources; NULL re-lexes every source.
 * Always returns a result (never NULL); check `diags`/`aborted`. */
AnalysisResult *analyze(const char *source, int source_len, const char *filename,
                        const AnalysisSource *extra, int extra_count,
                        const Flag *flags, int flag_count, int len_repr,
                        LexCache *cache);

/* Analyze `source` as an FC script (an .fcx file), as `fcc --interactive`
 * enters it: `extra` are the files the session loads first, checked together
 * as one program under the file rules; then the script is one input, its items
 * entered and checked one by one, each against the loaded files and the items
 * before it (session.h). Unlike the session, which stops at an input's first
 * error, every item is checked, so the diagnostics cover the whole script;
 * an item that has an error still declares its names, for the items after it.
 * The loaded files' own diagnostics are not reported, since they belong to
 * those files' analyses: when they have errors, one diagnostic at the start of
 * the script says so, since the session would not start. `program` holds the
 * loaded files' declarations, then the script's as it was written (a statement
 * as an unnamed `let`), for the queries. The rest is as for analyze(). */
AnalysisResult *analyze_script(const char *source, int source_len, const char *filename,
                               const AnalysisSource *extra, int extra_count,
                               const Flag *flags, int flag_count, int len_repr,
                               LexCache *cache);

/* The table whose chain holds the top-level names in scope at (line, col) of
 * the primary document: for a script, the newest unit whose item begins before
 * that position, or the loaded files' table before the first; for a file,
 * r->top. */
SymbolTable *analysis_scope_at(AnalysisResult *r, int line, int col);

void analysis_free(AnalysisResult *r);
