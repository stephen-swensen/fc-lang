#pragma once
#include "ast.h"
#include "common.h"

/* Symbol collected by pass 1 */
typedef struct SymbolTable SymbolTable;

typedef struct Symbol {
    const char *name;
    const char *ns_prefix;  /* namespace prefix (mangled), NULL = global */
    DeclKind kind;
    Decl *decl;
    Type *type;             /* set by pass1 for types and externs, by pass2 for lets */
    SymbolTable *members;   /* non-NULL for DECL_MODULE */
    struct ImportTable *imports; /* non-NULL for modules with internal imports */
    struct Symbol *parent;  /* enclosing module's Symbol, for every member kind
                               (modules, lets, types); NULL for top-level. Set
                               at the end of pass1 (set_module_parents). */
    bool is_private;
    bool is_generic;
    const char **type_params;    /* ["'a", "'b"]: explicit vars first, then implicit */
    int type_param_count;
    int explicit_type_param_count;  /* how many of type_params are from <> decl */
    uint8_t *param_kinds;        /* GenParamKind per type_params entry; NULL = all GP_TYPE.
                                    Mutable: pass1's fixpoint and pass2's lazy body
                                    inference refine GP_UNKNOWN entries in place. */
} Symbol;

/* Give `dst`, another symbol for the same declaration, `src`'s generic
 * signature (the fields from is_generic through param_kinds above). The arrays
 * are shared, so kind inference refining one is seen through both. */
static inline void symbol_share_generic(Symbol *dst, const Symbol *src) {
    dst->is_generic = src->is_generic;
    dst->type_params = src->type_params;
    dst->type_param_count = src->type_param_count;
    dst->explicit_type_param_count = src->explicit_type_param_count;
    dst->param_kinds = src->param_kinds;
}

/* One name in a SymbolTable's index: the first and last symbol with it. */
typedef struct SymbolSlot {
    const char *name;
    int first, last;
} SymbolSlot;

struct SymbolTable {
    Symbol *symbols;
    int count;
    int capacity;
    /* A hash index over the names, kept once the table holds enough symbols
     * that a linear search costs more (a smaller table has none: slots NULL).
     * `slots` is open-addressed on the interned name pointer (slot_mask + 1
     * entries, a power of two), and next_same[i] is the next symbol after i
     * with i's name, or -1, so a lookup meets the symbols of a name in table
     * order, as a linear search does. A lookup still compares each symbol's
     * name, so clearing a name hides that symbol (check_decl_let does, for a
     * session binding's own initializer). */
    SymbolSlot *slots;
    int slot_mask;
    int slot_used;
    int *next_same;   /* `capacity` entries */
    /* The table this one continues, or NULL. An interactive session (fcc
     * --interactive) gives each statement its own top-level table, chained to
     * the tables of the statements before it: a lookup that misses here goes
     * on to `outer`, so a name resolves to its newest declaration. A table
     * stops growing when its statement is done, so the Symbol pointers the
     * statement's AST holds stay valid. Never set for a module's members. */
    struct SymbolTable *outer;
};

/* One name an import brings into scope: the name as written there (an `as`
 * alias, or the source name) and the symbol it resolved to. The symbol is held
 * directly, resolved once where the import is processed; every symbol exists
 * by then, so the pointer stays valid. */
typedef struct ImportRef {
    const char *local_name;        /* interned; name visible in importing scope */
    DeclKind kind;
    Symbol *sym;                   /* the imported symbol */
    SrcLoc loc;                    /* the import that brought it in */
} ImportRef;

typedef struct ImportTable {
    ImportRef *entries;
    int count;
    int capacity;
} ImportTable;

/* Per-file import scope */
typedef struct FileImportScope {
    const char *filename;          /* interned, or NULL for single-file mode */
    ImportTable imports;
} FileImportScope;

typedef struct FileImportScopes {
    FileImportScope *scopes;
    int count;
    int capacity;
} FileImportScopes;

/* ---- Declared error codes (`error` groups) ----
 * pass1_collect assigns every declared error constant a deterministic code:
 * fully-qualified names are sorted and numbered sequentially from
 * FC_ERROR_CODE_BASE (so a declared code is provably non-zero and the table
 * is diffable across builds). [1, 65535] is reserved platform passthrough
 * (errno / Win32 / WSA); 0 is the ok tag. The registry is rebuilt on every
 * pass1_collect (the LSP re-runs it per edit), or in an interactive session
 * added to (error_codes_set_append), and read by codegen (the error_name
 * table / --backtraces aborts) and the CLI (the .errcodes map). */
#define FC_ERROR_CODE_BASE 65536

typedef struct ErrorCodeInfo {
    const char *qualified;  /* fully-qualified display name, e.g. "io.file_io.not_found" */
    SrcLoc loc;             /* declaration site of the member */
} ErrorCodeInfo;

int error_code_count(void);
ErrorCodeInfo error_code_info(int idx);  /* code = FC_ERROR_CODE_BASE + idx */

/* Interactive sessions number declared errors in the order they are entered:
 * with append set, pass1_collect numbers a collection's new errors after the
 * ones already registered instead of renumbering every error, since code
 * already compiled holds the earlier codes. error_codes_truncate(n) drops the
 * errors registered after the first n, undoing a statement that failed. */
void error_codes_set_append(bool append);
void error_codes_truncate(int count);

/* The root of the C names pass1 gives top-level declarations of the global
 * namespace: NULL for the default `fc` (`fc__name`, `fc__mod__name`). An
 * interactive session gives each statement its own root, so that a name
 * declared again in a later statement gets a C name of its own. */
void pass1_set_global_root(const char *root);

/* Lookups search `t`, then the tables it is chained to (SymbolTable.outer). */
void symtab_init(SymbolTable *t);
Symbol *symtab_lookup(SymbolTable *t, const char *name);
Symbol *symtab_lookup_kind(SymbolTable *t, const char *name, DeclKind kind);
Symbol *symtab_lookup_kind_ns(SymbolTable *t, const char *name, DeclKind kind,
                               const char *ns_prefix);
/* symtab_lookup_kind_ns for a symbol of any kind. */
Symbol *symtab_lookup_ns(SymbolTable *t, const char *name, const char *ns_prefix);
/* The struct, union or enum named `name`, ignoring namespaces. */
Symbol *symtab_lookup_type(SymbolTable *t, const char *name);
Symbol *symtab_lookup_module(SymbolTable *t, const char *name, const char *ns_prefix);
/* Add a symbol and return it. The pointer is valid until the next symtab_add
 * on the same table, which may move the array. */
Symbol *symtab_add(SymbolTable *t, const char *name, DeclKind kind, Decl *decl);
/* Drop every symbol after the first `count`. */
void symtab_truncate(SymbolTable *t, int count);

/* Whether `s` is the second registration of a struct, union or enum under its
 * mangled C name (`fc__x`, `fc__mod__x`), made so canonicalized type stubs
 * resolve directly (register_type_decl). The twin is no source name: it is
 * never imported, and the editor never offers it. */
bool symbol_is_mangled_type_twin(const Symbol *s);

/* Free everything a symbol table owns: its symbols and, recursively, each
 * module's members table and imports table (ImportRefs only reference other
 * tables, so every table is freed once). */
void symtab_free(SymbolTable *t);
void file_scopes_free(FileImportScopes *s);

/* The file-level imports of `filename` (its interned name), NULL when it has
 * none or either argument is NULL. */
ImportTable *file_imports_find(FileImportScopes *scopes, const char *filename);

/* Run pass 1: collect top-level declarations into symbol table.
 *
 * `require_main` gates the entry-point requirement: when true (the CLI), a
 * program with no global:: `let main` is an error. When false (the in-process
 * LSP, which analyzes library code like the stdlib that has no entry point),
 * the missing `main` is tolerated. */
void pass1_collect(Program *prog, SymbolTable *symtab, InternTable *intern,
                   FileImportScopes *file_scopes, bool require_main);
