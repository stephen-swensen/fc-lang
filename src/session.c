/* session.c: the front end of an interactive session (see session.h). */

#include "session.h"
#include "diag.h"
#include "pass2.h"
#include "types.h"
#include <string.h>

bool session_line_directive(InternTable *intern, const char **src, const char **file, int *line) {
    const char *p = *src;
    if (strncmp(p, "#line", 5) != 0 || (p[5] && p[5] != ' ' && p[5] != '\n')) return true;
    p += 5;
    while (*p == ' ') p++;
    long n = 0;
    while (*p >= '0' && *p <= '9' && n < 100000000) n = n * 10 + (*p++ - '0');
    while (*p == ' ') p++;
    char *path = NULL;
    if (n > 0 && *p == '"') {
        size_t len = 0, cap = 64;
        path = xmalloc(cap);
        for (p++; *p && *p != '"' && *p != '\n'; p++) {
            if (*p == '\\' && (p[1] == '"' || p[1] == '\\')) p++;
            if (len + 2 > cap) path = xrealloc(path, cap *= 2);
            path[len++] = *p;
        }
        path[len] = 0;
        if (*p == '"' && len > 0) p++;
        else { free(path); path = NULL; }
    }
    while (*p == ' ') p++;
    if (!path || (*p && *p != '\n')) {
        free(path);
        diag_error((SrcLoc){ .line = 1, .col = 1 }, "a #line directive is written "
                   "#line N \"file\": the input's lines are the file's, from line N");
        return false;
    }
    *file = intern_cstr(intern, path);
    *line = (int)n;
    *src = *p ? p + 1 : p;
    free(path);
    return true;
}

int session_common_indent(const char *s) {
    int least = -1;
    while (*s) {
        int n = 0;
        while (s[n] == ' ') n++;
        if (s[n] && s[n] != '\n' && s[n] != '\r' && (least < 0 || n < least)) least = n;
        const char *nl = strchr(s, '\n');
        if (!nl) break;
        s = nl + 1;
    }
    return least < 0 ? 0 : least;
}

const char *session_dedent(Arena *arena, const char *s, int k) {
    char *out = arena_alloc(arena, strlen(s) + 1), *w = out;
    while (*s) {
        for (int i = 0; i < k && *s == ' '; i++) s++;
        while (*s && *s != '\n') *w++ = *s++;
        if (*s) *w++ = *s++;
    }
    *w = 0;
    return out;
}

/* ---- Building the entered items ---- */

static void *new_node(SessionFront *f, size_t size) {
    void *p = arena_alloc(f->arena, size);
    memset(p, 0, size);
    return p;
}

static Expr *new_expr(SessionFront *f, ExprKind kind, SrcLoc loc) {
    Expr *e = new_node(f, sizeof *e);
    e->kind = kind;
    e->loc = loc;
    return e;
}

static Expr *new_ident(SessionFront *f, const char *name, SrcLoc loc) {
    Expr *e = new_expr(f, EXPR_IDENT, loc);
    e->ident.name = name;
    return e;
}

/* `{ let <pattern> = ...; value }` */
static Expr *new_destructure(SessionFront *f, Expr *let, Expr *value) {
    Expr *b = new_expr(f, EXPR_BLOCK, let->loc);
    b->block.stmts = new_node(f, 2 * sizeof(Expr *));
    b->block.stmts[0] = let;
    b->block.stmts[1] = value;
    b->block.count = 2;
    return b;
}

static Decl *new_session_let(SessionFront *f, const char *name, bool is_mut,
                             Expr *init, SrcLoc loc) {
    Decl *d = new_node(f, sizeof *d);
    d->kind = DECL_LET;
    d->loc = loc;
    d->let.name = name;
    d->let.is_mut = is_mut;
    d->let.init = init;
    return d;
}

static SessionItem session_let_item(SessionFront *f, Decl *d) {
    Decl **decls = new_node(f, sizeof(Decl *));
    decls[0] = d;
    return (SessionItem){ .decls = decls, .decl_count = 1 };
}

/* The names a destructuring pattern binds, in order. Only the patterns a
 * destructuring `let` takes have names in them; the others are errors, which
 * checking the `let` reports. */
static void pattern_names(Pattern *p, Pattern ***out, int *n, int *cap) {
    switch (p->kind) {
    case PAT_BINDING:
        DA_APPEND(*out, *n, *cap, p);
        break;
    case PAT_TUPLE:
        for (int i = 0; i < p->tuple_pat.pattern_count; i++)
            pattern_names(p->tuple_pat.patterns[i], out, n, cap);
        break;
    case PAT_STRUCT:
        for (int i = 0; i < p->struc.field_count; i++)
            pattern_names(p->struc.fields[i].pattern, out, n, cap);
        break;
    default:
        break;
    }
}

/* `let {q, r} = v` is entered as a hidden binding of `{ let {q, r} = v; {q, r} }`,
 * its names as a tuple, then as `let q` and `let r`, each taking its name out of
 * that tuple. So the pattern is checked once, as written, and each name is
 * shown as it is bound. With one name no tuple is needed
 * (`let q = { let {q, _} = v; q }`), and one that binds none is a statement. So
 * is `let _ = v`, which binds nothing either: it is entered as `{ let _ = v }`. */
SessionItem *session_entered_items(SessionFront *f, SessionItem *item, int *n) {
    *n = 1;
    if (item->decl_count == 1 && decl_binds_nothing(item->decls[0])) {
        Decl *d = item->decls[0];
        Expr *let = new_expr(f, EXPR_LET, d->loc);
        let->let_expr.let_name = d->let.name;
        let->let_expr.let_is_mut = d->let.is_mut;
        let->let_expr.let_init = d->let.init;
        Expr *b = new_expr(f, EXPR_BLOCK, d->loc);
        b->block.stmts = new_node(f, sizeof(Expr *));
        b->block.stmts[0] = let;
        b->block.count = 1;
        SessionItem *out = new_node(f, sizeof *out);
        out->stmt = b;
        return out;
    }
    Expr *e = item->stmt;
    if (!e || e->kind != EXPR_LET_DESTRUCT) return item;
    Pattern **names = NULL;
    int count = 0, cap = 0;
    pattern_names(e->let_destruct.pattern, &names, &count, &cap);
    SessionItem *out = new_node(f, (size_t)(count + 1) * sizeof *out);
    bool mut = e->let_destruct.is_mut;
    if (count == 0) {
        out[0].stmt = e;
    } else if (count == 1) {
        const char *name = names[0]->binding.name;
        out[0] = session_let_item(f, new_session_let(
            f, name, mut, new_destructure(f, e, new_ident(f, name, names[0]->loc)),
            e->loc));
    } else {
        const char *hidden = intern_cstr(f->intern, SESSION_DESTRUCTURED);
        Expr *tuple = new_expr(f, EXPR_TUPLE_LIT, e->loc);
        tuple->tuple_lit.elems = new_node(f, (size_t)count * sizeof(Expr *));
        tuple->tuple_lit.elem_count = count;
        for (int i = 0; i < count; i++)
            tuple->tuple_lit.elems[i] = new_ident(f, names[i]->binding.name, names[i]->loc);
        out[0] = session_let_item(f, new_session_let(f, hidden, false,
                                                     new_destructure(f, e, tuple), e->loc));
        for (int i = 0; i < count; i++) {
            const char *name = names[i]->binding.name;
            SrcLoc loc = names[i]->loc;
            Pattern *take = new_node(f, sizeof *take);
            take->kind = PAT_TUPLE;
            take->loc = loc;
            take->tuple_pat.patterns = new_node(f, (size_t)count * sizeof(Pattern *));
            take->tuple_pat.pattern_count = count;
            for (int j = 0; j < count; j++) {
                Pattern *p = new_node(f, sizeof *p);
                p->loc = loc;
                p->kind = i == j ? PAT_BINDING : PAT_WILDCARD;
                if (i == j) p->binding.name = name;
                take->tuple_pat.patterns[j] = p;
            }
            Expr *let = new_expr(f, EXPR_LET_DESTRUCT, loc);
            let->let_destruct.pattern = take;
            let->let_destruct.init = new_ident(f, hidden, loc);
            out[i + 1] = session_let_item(f, new_session_let(
                f, name, mut, new_destructure(f, let, new_ident(f, name, loc)), loc));
        }
        *n = count + 1;
    }
    free(names);
    return out;
}

/* ---- Checking a unit ---- */

/* A `return` at the prompt ends the session with its exit code, so it must
 * have one, an i32, as main's does. Lambda bodies have their own. */
static void check_prompt_return(Expr *e, void *ctx) {
    (void)ctx;
    if (e->kind == EXPR_FUNC) return;
    if (e->kind == EXPR_RETURN) {
        Expr *v = e->return_expr.value;
        if (!v)
            diag_error(e->loc, "a return at the prompt ends the session and needs its exit "
                       "code: return 0");
        else if (v->type && !type_is_error(v->type) && !type_eq(v->type, type_int32()))
            diag_error(v->loc, "a return at the prompt ends the session with an i32 exit "
                       "code, not %s", type_name(v->type));
    }
    expr_for_each_child(e, check_prompt_return, NULL);
}

/* The declarations a unit holds: an item's own, or for a statement a binding
 * of it (`it`). NULL after reporting an item the prompt does not take. */
static Decl **unit_decls(SessionFront *f, SessionItem *item, int *n) {
    if (!item->stmt) {
        for (int i = 0; i < item->decl_count; i++) {
            Decl *d = item->decls[i];
            if (d->kind == DECL_NAMESPACE) {
                diag_error(d->loc, "a namespace declaration is not allowed at the prompt; "
                           "load a file that declares one");
                return NULL;
            }
        }
        *n = item->decl_count;
        return item->decls;
    }
    Expr *e = item->stmt;
    if (e->kind == EXPR_DEFER) {
        diag_error(e->loc, "defer is not allowed at the prompt: the session has no end "
                   "for it to run at");
        return NULL;
    }
    Decl *d = new_session_let(f, intern_cstr(f->intern, "it"), false, e, e->loc);
    d->let.is_session_stmt = true;
    Decl **decls = new_node(f, sizeof(Decl *));
    decls[0] = d;
    *n = 1;
    return decls;
}

bool session_check_unit(SessionFront *f, SessionItem *item, const char *filename,
                        SessionUnit *u) {
    memset(u, 0, sizeof *u);
    int errors = diag_error_count();
    int n = 0;
    Decl **decls = unit_decls(f, item, &n);
    if (!decls) return false;

    u->id = f->next_unit++;
    const char *root = intern_sprintf(f->intern, "fc__%d", u->id);
    for (int i = 0; i < n; i++) {
        Decl *d = decls[i];
        if (d->kind != DECL_LET) continue;
        d->let.is_session = true;
        d->let.codegen_name = intern_sprintf(f->intern, "%s__%s", root, d->let.name);
    }
    Program *prog = arena_alloc(f->arena, sizeof(Program));
    memset(prog, 0, sizeof *prog);
    prog->decls = decls;
    prog->decl_count = n;
    prog->generic_names = f->gnames;
    prog->generic_name_count = f->gn_n;
    u->decls = decls;
    u->n = n;
    u->prog = prog;

    SymbolTable *t = xcalloc(1, sizeof *t);
    t->outer = f->top;
    f->top = t;
    u->table = t;
    /* The inputs share one import scope, whichever file they came from. */
    if (f->scope < 0) {
        FileImportScope scope = { .filename = filename };
        DA_APPEND(f->scopes->scopes, f->scopes->count, f->scopes->capacity, scope);
        f->scope = f->scopes->count - 1;
    }
    f->scopes->scopes[f->scope].filename = filename;

    u->mono_first = f->mono->count;
    pass1_set_global_root(root);
    pass1_collect(prog, t, f->intern, f->scopes, false);
    pass2_check(prog, t, f->intern, f->mono, f->scopes, f->arena);
    for (int i = 0; i < n; i++)
        if (decls[i]->kind == DECL_LET && decls[i]->let.init && !decl_is_function(decls[i]))
            check_prompt_return(decls[i]->let.init, NULL);
    /* Monomorphization runs on a program that type-checked, as it does for a
     * file, so not after any error, this unit's or one before it. */
    if (diag_error_count() == 0) {
        mono_discover_transitive_from(f->mono, u->mono_first, f->arena, f->intern, t);
        mono_finalize_types_from(f->mono, u->mono_first, f->arena, f->intern);
    }
    if (diag_error_count() > errors) return false;

    /* A statement that yields no value binds nothing. */
    if (item->stmt) {
        Type *st = decls[0]->let.resolved_type;
        if (st->kind == TYPE_VOID || st->kind == TYPE_NEVER) symtab_truncate(t, 0);
    }
    return true;
}
