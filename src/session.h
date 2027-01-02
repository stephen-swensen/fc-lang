#pragma once
#include "ast.h"
#include "common.h"
#include "monomorph.h"
#include "parser.h"
#include "pass1.h"

/* The front end of an interactive session (the spec's "Interactive sessions"): how an
 * input's items are entered as units and each unit is checked against the
 * units before it. The session (repl.c) runs it before compiling a unit, and
 * the language server (analyze_script) runs it to check an .fcx script as the
 * session would enter it. Nothing here generates code or runs anything.
 *
 * The caller owns every table the front end works in, and sets the global
 * state the session's checking relies on around its use: the error-code
 * numbering appends (error_codes_set_append(true)), and pass1's global root is
 * left as the last unit set it (pass1_set_global_root(NULL) restores it). */
typedef struct {
    Arena *arena;
    InternTable *intern;
    MonoTable *mono;
    FileImportScopes *scopes;
    int scope;                  /* the inputs' import scope in `scopes`, -1 before one */
    SymbolTable *top;           /* the newest unit's table (the loaded files' before one) */
    const char **gnames;        /* the generic declaration names so far */
    int gn_n;
    int next_unit;              /* numbers the units' C roots, fc__<n> */
} SessionFront;

/* One unit, as session_check_unit checked it. */
typedef struct {
    Decl **decls;               /* its declarations: an item's own, or `let it = <stmt>` */
    int n;
    Program *prog;              /* the little program holding them */
    SymbolTable *table;         /* its top-level table, chained to the one before */
    int id;                     /* its number: the C root fc__<id> */
    int mono_first;             /* the instances it registered start here */
} SessionUnit;

/* The hidden session binding that holds what a destructuring `let` takes
 * apart (session_entered_items). No name in a program may have a `__`, so none
 * can refer to it. */
#define SESSION_DESTRUCTURED "destructured__value"

/* An input may begin with a line `#line N "file"`, as an editor sends a
 * selection: its lines are then the file's, from line N on. Takes the line
 * off *src and sets *file (interned) and *line. False after reporting a
 * `#line` that is not of that form. */
bool session_line_directive(InternTable *intern, const char **src, const char **file, int *line);

/* The indentation every line of an input has, its blank lines aside: an input
 * copied from inside a function is read as if it were at the left margin. */
int session_common_indent(const char *s);

/* `s` with the first `k` columns of each line dropped (a blank line may have
 * fewer), in `arena`: tokens point into it. */
const char *session_dedent(Arena *arena, const char *s, int k);

/* The items an item of the input is entered as (*n of them): itself, unless it
 * is a destructuring `let`, which binds each of its names as a session binding,
 * or `let _ = v`, which is the statement `{ let _ = v }`. */
SessionItem *session_entered_items(SessionFront *f, SessionItem *item, int *n);

/* Check one entered item as a unit of its own: its declarations get C names
 * under a new root, its table is chained onto f->top (which it becomes), and
 * pass1 and pass2 check it; then, while no error has been reported at all,
 * monomorphization discovers and finalizes its instances. `filename` names the
 * inputs' shared import scope. False when it reported an error; the unit is
 * still filled in and chained, from where an item the prompt does not take
 * (a namespace, a defer) leaves it with no table. A statement that yields no
 * value binds nothing: its table is emptied. */
bool session_check_unit(SessionFront *f, SessionItem *item, const char *filename,
                        SessionUnit *u);
