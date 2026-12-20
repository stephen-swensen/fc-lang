#pragma once
#include "ast.h"
#include "common.h"

/* Parse one file's tokens into a Program allocated in `arena`. Syntax errors
 * are reported and parsing carries on, so the Program may hold error nodes
 * whenever diag_error_count() > 0. `generic_names` is the whole program's set
 * from parser_collect_generic_names: an expression-position `name<` is read as
 * a generic instantiation only when `name` is in it. */
Program *parse_file(Token *tokens, int count, const char *filename,
                    const char **generic_names, int generic_name_count,
                    Arena *arena, InternTable *intern);


/* Pre-parse pass: scan a file's token stream for declarations that can be
 * generic and append their interned names to `names`. That is a `struct` or
 * `union` whose body mentions a type variable, a `let` whose lambda header
 * (explicit `<...>` prefix or parameter list) mentions one, and every
 * `import ... as` alias (the target's genericness is not visible at token
 * level). Run it over every file before parsing any, and pass the result to
 * parse_file. It reads the same evidence pass1 uses to decide genericness, and
 * pass1 checks that it found every generic declaration
 * (check_generic_names_seen); an extra name only means a `<` after it is tried
 * as a type-argument list before falling back to a comparison. */
void parser_collect_generic_names(Token *tokens, int count, InternTable *intern,
                                  const char ***names, int *n, int *cap);

/* Parse every file of one program (its token streams, one per file) and merge
 * them into a single Program: the generic-name pre-pass over all of them, then
 * parse_file for each. The built-in declarations (builtin.h) join them when a
 * file uses their names. The caller checks diag_error_count(). */
Program *parse_files(Token **tokens, const int *counts, const char **filenames, int n,
                       Arena *arena, InternTable *intern);

/* One item of an input entered at the prompt of an interactive session (fcc
 * --interactive): a declaration (an `import` line may make several), or a
 * statement such as a function body holds. A `let` binding a name is a
 * declaration. */
typedef struct {
    Decl **decls;
    int decl_count;
    Expr *stmt;         /* when decl_count is 0 */
} SessionItem;

/* Parse an input entered at the prompt: its items in order, separated by
 * newlines or `;` as a block's statements are. Syntax errors are reported as
 * parse_file reports them. `generic_names` is as for parse_file, collected
 * over every input of the session. */
SessionItem *parse_session_input(Token *tokens, int count, const char *filename,
                                 const char **generic_names, int generic_name_count,
                                 Arena *arena, InternTable *intern, int *item_count);
