/* Expansion of sequences into the loops that run them.
 *
 * pass2 makes a loop over a sequence a call that is handed the loop's body as a
 * closure ("Sequences" in pass2.c). Here such a call becomes the body of the
 * function it names, with the closure's body where the closure was called:
 *
 *   range(0, n, (i) -> body; true)      out: { let start = 0; let end = n
 *                                             loop ... if !{ let i = v; body; true }
 *                                                      then leave out with false ... }
 *
 * A block that a `return` left is an EXPR_LOOP with a label, run once and left
 * by EXPR_BREAKs with that label. A closure or a seq that a parameter or a `let` is
 * bound to is known, so a sequence over a sequence is expanded in turn, and so is
 * an ordinary function given a known sequence, such as seq.fold_left.
 *
 * Every copy gets names of its own. A copy is left out where it is not known to
 * be the same program: a recursive function, a body given to several yields
 * unless it is small. What a copy gets from alloca is given back when it is done,
 * as its function gave it back by returning: such a copy is a labelled block too. */

#include "expand.h"
#include "diag.h"
#include "facts.h"
#include "pass1.h"

#include <stdlib.h>
#include <string.h>

enum {
    SMALL_BODY = 24,        /* nodes a loop body may have and be copied to several yields */
    LARGE_FUNCTION = 400,   /* nodes past which a function is left a call */
    GROWTH = 4000,          /* nodes a function may gain */
    MAX_DEPTH = 16,
};

typedef struct { const char *name; Expr *value; } Known;
typedef struct { const char *from, *to; } Rename;

typedef struct {
    Arena *arena;
    InternTable *intern;
    MonoTable *mono;
    Known *known;                   /* names of the function being walked and what they are */
    int known_count, known_cap;
    const Expr *active[MAX_DEPTH];        /* the functions being expanded */
    int depth;
    int budget;                     /* nodes the function being walked may still gain */
    bool unguarded, checked;        /* the markers around the node being walked */
} Ex;

static int g_copies = 0;            /* numbers the names and labels of copies */

/* ---- Questions about trees ---- */

static void count_node(Expr *e, void *n) {
    diag_stack_check(e->loc);
    ++*(int *)n;
    expr_for_each_child(e, count_node, n);
}

static int tree_size(Expr *e) { int n = 0; count_node(e, &n); return n; }

/* What keeps a function's body from being copied. */
static bool uncopyable(Expr *e, void *fn) {
    switch (e->kind) {
    case EXPR_TYPE_VAR_REF: return true;
    case EXPR_LET:
        if (!e->let_expr.made_up && e->let_expr.let_init &&
            e->let_expr.let_init->kind == EXPR_FUNC) return true;   /* others name it */
        break;
    case EXPR_IDENT:
        if (e->ident.local_fn == fn ||
            (e->ident.resolved_sym && e->ident.resolved_sym->decl &&
             e->ident.resolved_sym->decl->kind == DECL_LET &&
             e->ident.resolved_sym->decl->let.init == fn)) return true;     /* recursive */
        break;
    case EXPR_FIELD:
        if (e->field.resolved_member && e->field.resolved_member->decl &&
            e->field.resolved_member->decl->kind == DECL_LET &&
            e->field.resolved_member->decl->let.init == fn) return true;
        break;
    default: break;
    }
    return expr_any_child(e, uncopyable, fn);
}

/* An early return by x?, which leaves the function and not a block. */
static bool propagates(Expr *e, void *unused) {
    if (e->kind == EXPR_FUNC) return false;
    if (e->kind == EXPR_UNARY_POSTFIX && e->unary_postfix.op == TOK_QUESTION) return true;
    return expr_any_child(e, propagates, unused);
}

typedef struct { const char *name; int count; } Uses;
static void count_uses(Expr *e, void *uses) {
    Uses *u = uses;
    if (e->kind == EXPR_IDENT && e->ident.is_local && e->ident.codegen_name &&
        strcmp(e->ident.codegen_name, u->name) == 0) u->count++;
    expr_for_each_child(e, count_uses, uses);
}
static int uses_of(Expr **stmts, int n, const char *name) {
    Uses u = { name, 0 };
    for (int i = 0; i < n; i++) count_uses(stmts[i], &u);
    return u.count;
}

/* ---- Copies ---- */

typedef struct {
    Ex *x;
    Rename *names;
    int name_count, name_cap;
    const char **vars;              /* the type variables and what they stand for here */
    Type **types;
    int var_count;
    Capture *own;                   /* what the function copied captured: known by name here */
    int own_count;
    int nested;                     /* functions between here and the function copied */
    int leave;                      /* the label its returns leave */
    bool left;                      /* something returns */
} Copy;

static const char *renamed(Copy *c, const char *name) {
    for (int i = c->name_count - 1; name && i >= 0; i--)
        if (strcmp(c->names[i].from, name) == 0) return c->names[i].to;
    return name;
}

static const char *fresh(Copy *c, const char *name) {
    if (!name) return NULL;
    const char *had = renamed(c, name);
    if (had != name) return had;    /* the alternatives of an or-pattern share names */
    Rename r = { name, arena_sprintf(c->x->arena, "%s_x%d", name, g_copies++) };
    DA_APPEND(c->names, c->name_count, c->name_cap, r);
    return r.to;
}

static Type *here(Copy *c, Type *t) {
    if (!t || !c->var_count || !type_contains_type_var(t)) return t;
    Ex *x = c->x;
    t = type_deep_copy(x->arena, type_substitute(x->arena, t, c->vars, c->types, c->var_count));
    mono_resolve_type_names(x->mono, x->arena, x->intern, t);
    return t;
}

static void here_all(Copy *c, Type **ts, int n) {
    for (int i = 0; i < n; i++) ts[i] = here(c, ts[i]);
}

static void settle_pattern(Pattern *p, void *copy) {
    Copy *c = copy;
    if (!p) return;
    switch (p->kind) {
    case PAT_BINDING:
        p->binding.codegen_name = fresh(c, p->binding.codegen_name);
        p->binding.type = here(c, p->binding.type);
        break;
    case PAT_INT_LIT: p->int_lit.lit_type = here(c, p->int_lit.lit_type); break;
    case PAT_OK: p->some_pat.ok_type = here(c, p->some_pat.ok_type); break;
    case PAT_TUPLE:
        if (!p->tuple_pat.resolved_types) break;
        p->tuple_pat.resolved_types = arena_dup(c->x->arena, p->tuple_pat.resolved_types,
                                                p->tuple_pat.pattern_count, sizeof(Type *));
        here_all(c, p->tuple_pat.resolved_types, p->tuple_pat.pattern_count);
        break;
    default: break;
    }
    pattern_for_each_child(p, settle_pattern, c);
}

static const Capture *own_ref(const Copy *c, const char *name) {
    for (int i = 0; i < c->own_count; i++)
        if (c->own[i].by_ref && c->own[i].take_address && strcmp(c->own[i].codegen_name, name) == 0)
            return &c->own[i];
    return NULL;
}

/* Make the copy `e` (expr_clone) one of its own: names, labels, types, and
 * returns that leave it. */
static void settle(Expr *e, void *copy) {
    Copy *c = copy;
    diag_stack_check(e->loc);
    Arena *a = c->x->arena;
    e->type = here(c, e->type);
    switch (e->kind) {
    case EXPR_INT_LIT:   e->int_lit.lit_type = here(c, e->int_lit.lit_type); break;
    case EXPR_FLOAT_LIT: e->float_lit.lit_type = here(c, e->float_lit.lit_type); break;
    case EXPR_IDENT:
        if (e->ident.is_local) e->ident.codegen_name = renamed(c, e->ident.codegen_name);
        return;
    case EXPR_UNARY_PREFIX: {
        /* *ref, where ref is what the closure held of a variable that is
         * in the function the copy goes to. */
        Expr *ref = e->unary_prefix.operand;
        if (c->nested || e->unary_prefix.op != TOK_STAR || ref->kind != EXPR_IDENT ||
            !ref->ident.is_by_ref_capture || !own_ref(c, ref->ident.codegen_name)) break;
        Type *t = e->type;
        *e = *ref;
        e->type = t;
        e->ident.is_by_ref_capture = e->ident.is_capture = false;
        e->ident.is_mut = true;
        return;
    }
    case EXPR_UNARY_POSTFIX:
        e->unary_postfix.prop_fn_ret = here(c, e->unary_postfix.prop_fn_ret);
        break;
    case EXPR_CALL: here_all(c, e->call.type_args, e->call.type_arg_count); break;
    case EXPR_FIELD:
    case EXPR_DEREF_FIELD:
        here_all(c, e->field.type_args, e->field.type_arg_count);
        e->field.fixed_array_type = here(c, e->field.fixed_array_type);
        break;
    case EXPR_CAST: e->cast.target = here(c, e->cast.target); break;
    case EXPR_BIT_CAST: e->bit_cast_expr.target = here(c, e->bit_cast_expr.target); break;
    case EXPR_ENUM_OF: e->enum_of_expr.target = here(c, e->enum_of_expr.target); break;
    case EXPR_SIZE_OF: e->size_of_expr.target = here(c, e->size_of_expr.target); break;
    case EXPR_ALIGN_OF: e->align_of_expr.target = here(c, e->align_of_expr.target); break;
    case EXPR_DEFAULT: e->default_expr.target = here(c, e->default_expr.target); break;
    case EXPR_ERR: e->err_expr.target = here(c, e->err_expr.target); break;
    case EXPR_ALLOC: e->alloc_expr.alloc_type = here(c, e->alloc_expr.alloc_type); break;
    case EXPR_ARRAY_LIT: e->array_lit.elem_type = here(c, e->array_lit.elem_type); break;
    case EXPR_SLICE_LIT: e->slice_lit.elem_type = here(c, e->slice_lit.elem_type); break;
    case EXPR_FN_INST:
        e->fn_inst.type_args = arena_dup(a, e->fn_inst.type_args, e->fn_inst.type_arg_count,
                                         sizeof(Type *));
        here_all(c, e->fn_inst.type_args, e->fn_inst.type_arg_count);
        break;
    case EXPR_LET:
        settle(e->let_expr.let_init, c);
        e->let_expr.codegen_name = fresh(c, e->let_expr.codegen_name);
        e->let_expr.let_type = here(c, e->let_expr.let_type);
        return;
    case EXPR_LET_DESTRUCT:
        settle_pattern(e->let_destruct.pattern, c);
        e->let_destruct.init_type = here(c, e->let_destruct.init_type);
        e->let_destruct.tmp_name = fresh(c, e->let_destruct.tmp_name);
        break;
    case EXPR_FOR:
        e->for_expr.var_codegen_name = fresh(c, e->for_expr.var_codegen_name);
        e->for_expr.index_codegen_name = fresh(c, e->for_expr.index_codegen_name);
        e->for_expr.elem_tmp = fresh(c, e->for_expr.elem_tmp);
        settle_pattern(e->for_expr.var_pattern, c);
        break;
    case EXPR_MATCH:
        for (int i = 0; i < e->match_expr.arm_count; i++) {
            settle_pattern(e->match_expr.arms[i].pattern, c);
            for (int k = 0; k < e->match_expr.arms[i].try_count; k++)
                settle_pattern(e->match_expr.arms[i].tries[k], c);
        }
        break;
    case EXPR_LOOP:
        if (e->loop_expr.label) {
            const char *was = arena_sprintf(a, " %d", e->loop_expr.label);
            Rename r = { was, NULL };
            e->loop_expr.label = ++g_copies;
            r.to = arena_sprintf(a, "%d", e->loop_expr.label);
            DA_APPEND(c->names, c->name_count, c->name_cap, r);
        }
        break;
    case EXPR_BREAK:
        if (e->break_expr.label)
            e->break_expr.label = atoi(renamed(c, arena_sprintf(a, " %d", e->break_expr.label)));
        break;
    case EXPR_RETURN:
        if (c->nested) break;
        e->kind = EXPR_BREAK;       /* return_expr.value is where break_expr.value is */
        Expr *v = e->return_expr.value;
        memset(&e->break_expr, 0, sizeof e->break_expr);
        e->break_expr.value = v;
        e->break_expr.label = c->leave;
        c->left = true;
        break;
    case EXPR_FUNC:
        for (int i = 0; i < e->func.param_count; i++) {
            e->func.params[i].codegen_name = fresh(c, e->func.params[i].codegen_name);
            e->func.params[i].type = here(c, e->func.params[i].type);
        }
        e->func.captures = arena_dup(a, e->func.captures, e->func.capture_count, sizeof(Capture));
        for (int i = 0; i < e->func.capture_count; i++) {
            Capture *cap = &e->func.captures[i];
            if (!c->nested && cap->by_ref && own_ref(c, cap->codegen_name)) cap->take_address = true;
            cap->codegen_name = renamed(c, cap->codegen_name);
            cap->type = here(c, cap->type);
        }
        e->func.lifted_name = arena_sprintf(a, "_fn_x%d", g_copies++);
        c->nested++;
        expr_for_each_child(e, settle, c);
        c->nested--;
        return;
    default: break;
    }
    expr_for_each_child(e, settle, c);
}

/* ---- What names are ---- */

static bool is_seq_lit(const Expr *e) {
    return e->kind == EXPR_STRUCT_LIT && e->struct_lit.field_count == 1 &&
           strcmp(e->struct_lit.fields[0].name, "run") == 0 &&
           e->struct_lit.fields[0].value->kind == EXPR_FUNC;
}

/* The sequence function that `e` names, where it is used as a value, with its symbol in
 * `*sym` and the types of its instance in `*types`, both NULL if it has none. Else NULL. */
static Expr *named_seq_fn(const Expr *e, Symbol **sym, Type ***types) {
    const Expr *t = fn_static_target(e);
    *sym = !t ? NULL : t->kind == EXPR_FN_INST ? t->fn_inst.sym
         : t->kind == EXPR_IDENT ? t->ident.resolved_sym
         : t->kind == EXPR_FIELD ? t->field.resolved_member : NULL;
    *types = t && t->kind == EXPR_FN_INST ? t->fn_inst.type_args : NULL;
    if (!t || t->kind == EXPR_FUNC) return t && t->func.is_seq ? (Expr *)t : NULL;
    const Decl *d = *sym ? (*sym)->decl : NULL;
    return d && d->kind == DECL_LET && d->let.init && d->let.init->kind == EXPR_FUNC &&
           d->let.init->func.is_seq ? d->let.init : NULL;
}

/* The function or seq literal that `e` is certain to be, or the name of a sequence
 * function (named_seq_fn), or NULL. */
static Expr *known_value(Ex *x, Expr *e) {
    Symbol *sym;
    Type **types;
    if (e->kind == EXPR_FUNC || is_seq_lit(e) || named_seq_fn(e, &sym, &types)) return e;
    if (e->kind == EXPR_IDENT && e->ident.is_local && !e->ident.is_by_ref_capture) {
        for (int i = x->known_count - 1; e->ident.codegen_name && i >= 0; i--)
            if (strcmp(x->known[i].name, e->ident.codegen_name) == 0) return x->known[i].value;
    } else if (e->kind == EXPR_FIELD && strcmp(e->field.name, "run") == 0) {
        Expr *s = known_value(x, e->field.object);
        if (s && is_seq_lit(s)) return s->struct_lit.fields[0].value;
    }
    return NULL;
}

static void note_known(Ex *x, const char *name, Expr *init) {
    Expr *v = known_value(x, init);
    if (!v) return;
    Known k = { name, v };
    DA_APPEND(x->known, x->known_count, x->known_cap, k);
}

/* The sequence function a call seq_run made names, or NULL. */
static Expr *seq_function(Expr *call, Symbol **sym) {
    Expr *f = call->call.func;
    *sym = call->call.resolved_callee ? call->call.resolved_callee
         : f->kind == EXPR_IDENT ? f->ident.resolved_sym
         : f->kind == EXPR_FIELD ? f->field.resolved_member : NULL;
    Decl *d = *sym ? (*sym)->decl : NULL;
    return d && d->kind == DECL_LET && d->let.init && d->let.init->kind == EXPR_FUNC
         ? d->let.init : NULL;
}

/* ---- Expansion ---- */

static void walk(Expr *e, void *ex);

static Expr *node(Ex *x, ExprKind kind, SrcLoc loc, Type *type) {
    Expr *e = arena_alloc(x->arena, sizeof *e);
    e->kind = kind;
    e->loc = loc;
    e->type = type;
    e->checked = true;
    return e;
}

static bool only_names(const Expr *e) {
    return e->kind == EXPR_FUNC || is_seq_lit(e) || e->kind == EXPR_IDENT ||
           fn_static_target(e) || e->kind == EXPR_INT_LIT || e->kind == EXPR_BOOL_LIT;
}

/* Whether `e` is a sequence made by a call: a block of the call's arguments,
 * bound, and the seq literal that holds them. */
static bool is_made_seq(const Expr *e) {
    return e->kind == EXPR_BLOCK && e->block.count > 0 &&
           is_seq_lit(e->block.stmts[e->block.count - 1]);
}

/* Move what a made sequence binds to `stmts`, so that the literal is known to
 * code after it, and yield the literal. */
static Expr *lift_lets(Ex *x, Expr *arg, Expr ***stmts, int *n, int *cap) {
    if (!is_made_seq(arg)) return arg;
    for (int i = 0; i < arg->block.count - 1; i++) {
        Expr *let = arg->block.stmts[i];
        if (let->kind == EXPR_LET && !let->let_expr.let_is_mut) {
            let->let_expr.let_init = lift_lets(x, let->let_expr.let_init, stmts, n, cap);
            note_known(x, let->let_expr.codegen_name, let->let_expr.let_init);
        }
        DA_APPEND(*stmts, *n, *cap, let);
    }
    return arg->block.stmts[arg->block.count - 1];
}

/* Make the call `e` of `fn`, for `types` if it is generic, a block with a copy of fn's
 * body. */
static void expand_call(Ex *x, Expr *e, Expr *fn, Symbol *sym, Type **types) {
    Arena *a = x->arena;
    SrcLoc loc = e->loc;
    Copy c = { .x = x, .own = fn->func.captures, .own_count = fn->func.capture_count,
               .leave = ++g_copies };
    if (sym && sym->is_generic) {
        c.vars = sym->type_params;
        c.types = types;
        c.var_count = sym->type_param_count;
    }
    int argc = e->call.arg_count, n = 0, cap = 0;
    Expr **stmts = NULL;
    int known = x->known_count;
    for (int k = 0; k < argc; k++) {
        int i = call_eval_arg(e, k);
        Expr *arg = e->call.args[i];
        arg = lift_lets(x, arg, &stmts, &n, &cap);
        Param *p = &fn->func.params[i];
        Expr *let = node(x, EXPR_LET, loc, type_void());
        let->let_expr.let_name = p->name;
        let->let_expr.codegen_name = fresh(&c, p->codegen_name);
        let->let_expr.let_init = arg;
        let->let_expr.let_type = arg->type;
        let->let_expr.made_up = true;
        note_known(x, let->let_expr.codegen_name, arg);
        DA_APPEND(stmts, n, cap, let);
    }

    Expr *body = node(x, EXPR_BLOCK, loc, e->type);
    body->block.stmts = arena_dup(a, fn->func.body, fn->func.body_count, sizeof(Expr *));
    body->block.count = fn->func.body_count;
    body = expr_clone(a, body);
    expr_for_each_child(body, settle, &c);
    if (c.left || facts_loop_allocas(body->block.stmts, body->block.count)) {
        Expr **last = &body->block.stmts[body->block.count - 1];
        if ((*last)->type && !type_is_never((*last)->type) && (*last)->type->kind != TYPE_VOID) {
            Expr *out = node(x, EXPR_BREAK, loc, type_never());
            out->break_expr.value = *last;
            out->break_expr.label = c.leave;
            *last = out;
        }
        Expr *once = node(x, EXPR_LOOP, loc, e->type);
        once->loop_expr.label = c.leave;
        once->loop_expr.body = body->block.stmts;
        once->loop_expr.body_count = body->block.count;
        body = once;
    }
    free(c.names);
    /* The markers around the call do not reach the function's body. */
    for (int axis = 0; axis < 2; axis++) {
        if (!(axis ? x->checked : x->unguarded)) continue;
        Expr *g = node(x, EXPR_GUARD, loc, e->type);
        g->guard.body = body;
        g->guard.is_overflow_axis = axis;
        g->guard.enable = !axis;
        g->guard.inherited = true;
        body = g;
    }
    DA_APPEND(stmts, n, cap, body);

    x->active[x->depth++] = fn;
    for (int i = 0; i < n; i++) walk(stmts[i], x);
    x->depth--;
    x->known_count = known;

    /* What was only there to be called is gone. */
    for (int i = n - 2; i >= 0; i--) {
        Expr *let = stmts[i];
        if (let->kind != EXPR_LET || !only_names(let->let_expr.let_init) ||
            uses_of(stmts + i + 1, n - i - 1, let->let_expr.codegen_name)) continue;
        memmove(stmts + i, stmts + i + 1, sizeof(Expr *) * (size_t)(n - i - 1));
        n--;
    }
    Type *t = e->type;
    memset(&e->block, 0, sizeof e->block);
    e->kind = EXPR_BLOCK;
    e->type = t;
    e->block.stmts = arena_dup(a, stmts, n, sizeof(Expr *));
    e->block.count = n;
    free(stmts);
}

/* The size of fn's body, or -1 if it cannot be copied. */
static int copy_size(Expr *fn) {
    int size = 0;
    for (int i = 0; i < fn->func.body_count; i++) {
        if (uncopyable(fn->func.body[i], fn)) return -1;
        size += tree_size(fn->func.body[i]);
    }
    return size;
}

/* Whether the call `e` gives its function a sequence that is known. */
static bool given_known_seq(Ex *x, const Expr *e) {
    for (int i = 0; i < e->call.arg_count; i++) {
        Expr *arg = e->call.args[i], *v = known_value(x, arg);
        if (is_made_seq(arg) || (v && is_seq_lit(v))) return true;
    }
    return false;
}

/* Expand the call `e` if it runs a known function that may be copied: a sequence
 * function whose consumer is known, a known sequence, a function given one, or,
 * in what was expanded, any closure. */
static bool try_expand(Ex *x, Expr *e) {
    if (e->call.is_extern_call || x->depth >= MAX_DEPTH) return false;
    Symbol *sym = NULL;
    Type **types = e->call.type_args;
    Expr *fn = e->call.is_indirect ? known_value(x, e->call.func) : seq_function(e, &sym);
    if (fn && e->call.is_indirect && fn->kind != EXPR_FUNC) fn = named_seq_fn(fn, &sym, &types);
    if (!fn || fn->kind != EXPR_FUNC || fn->func.param_count != e->call.arg_count) return false;
    if (sym && sym->is_generic &&
        (!types || (types == e->call.type_args && e->call.type_arg_count != sym->type_param_count)))
        return false;
    /* One that cannot call itself may be met again all the same, in a function it was
     * given: flat_map(upto(9), (n) -> yield_all upto(n)). */
    bool may_recur = !sym || sym->decl->let.rec_group;
    for (int i = 0; i < x->depth && may_recur; i++)
        if (x->active[i] == fn) return false;
    bool runs_seq = e->call.func->kind == EXPR_FIELD;    /* s.run, of a known s */
    if (!fn->func.is_seq &&
        !(e->call.is_indirect ? x->depth > 0 || runs_seq : given_known_seq(x, e))) return false;
    int size = copy_size(fn);
    if (size < 0 || size > LARGE_FUNCTION || size > x->budget) return false;
    if (fn->func.is_seq) {
        int last = e->call.arg_count - 1;
        Expr *body = known_value(x, e->call.args[last]);
        if (!body || body->kind != EXPR_FUNC) return false;
        int body_size = copy_size(body);
        if (body_size < 0 ||
            (body_size > SMALL_BODY && uses_of(fn->func.body, fn->func.body_count,
                                               fn->func.params[last].codegen_name) > 1))
            return false;
    } else if (!fn->func.for_body) {
        for (int i = 0; i < fn->func.body_count; i++)
            if (propagates(fn->func.body[i], NULL)) return false;
    }
    x->budget -= size;
    expand_call(x, e, fn, sym, types);
    return true;
}

/* `let s = f(a)`, where f is a sequence function, binds s to a block. Move what
 * the block binds out to the statements around, for the loops over s there. */
static void lift_list(Ex *x, Expr ***list, int *count) {
    bool any = false;
    for (int i = 0; i < *count && !any; i++) {
        const Expr *e = (*list)[i];
        any = e->kind == EXPR_LET && !e->let_expr.let_is_mut && is_made_seq(e->let_expr.let_init);
    }
    if (!any) return;
    Expr **stmts = NULL;
    int n = 0, cap = 0;
    for (int i = 0; i < *count; i++) {
        Expr *e = (*list)[i];
        if (e->kind == EXPR_LET && !e->let_expr.let_is_mut)
            e->let_expr.let_init = lift_lets(x, e->let_expr.let_init, &stmts, &n, &cap);
        DA_APPEND(stmts, n, cap, e);
    }
    *list = arena_dup(x->arena, stmts, n, sizeof(Expr *));
    *count = n;
    free(stmts);
}

/* A closure may have captured what only a call that was expanded was given. */
static void drop_unused_captures(Expr *fn) {
    int kept = 0;
    for (int i = 0; i < fn->func.capture_count; i++) {
        Capture cap = fn->func.captures[i];
        if (uses_of(fn->func.body, fn->func.body_count, cap.codegen_name))
            fn->func.captures[kept++] = cap;
    }
    fn->func.capture_count = kept;
}

static void walk(Expr *e, void *ex) {
    Ex *x = ex;
    diag_stack_check(e->loc);
    switch (e->kind) {
    case EXPR_BLOCK: lift_list(x, &e->block.stmts, &e->block.count); break;
    case EXPR_LOOP:  lift_list(x, &e->loop_expr.body, &e->loop_expr.body_count); break;
    case EXPR_FOR:   lift_list(x, &e->for_expr.body, &e->for_expr.body_count); break;
    case EXPR_MATCH:
        for (int i = 0; i < e->match_expr.arm_count; i++)
            lift_list(x, &e->match_expr.arms[i].body, &e->match_expr.arms[i].body_count);
        break;
    case EXPR_CALL:
        if (try_expand(x, e)) return;
        break;
    case EXPR_GUARD: {
        bool *axis = e->guard.is_overflow_axis ? &x->checked : &x->unguarded, saved = *axis;
        *axis = e->guard.is_overflow_axis ? e->guard.enable : !e->guard.enable;
        walk(e->guard.body, x);
        *axis = saved;
        return;
    }
    case EXPR_FUNC: {
        /* A function's own names, markers and size. */
        Ex inner = { .arena = x->arena, .intern = x->intern, .mono = x->mono, .budget = GROWTH };
        lift_list(&inner, &e->func.body, &e->func.body_count);
        expr_for_each_child(e, walk, &inner);
        free(inner.known);
        drop_unused_captures(e);
        return;
    }
    case EXPR_LET:
        /* A sequence or a local sequence function, known to the loops of this function. */
        walk(e->let_expr.let_init, x);
        if (!e->let_expr.let_is_mut &&
            (is_seq_lit(e->let_expr.let_init) ||
             (e->let_expr.let_init->kind == EXPR_FUNC && e->let_expr.let_init->func.is_seq)))
            note_known(x, e->let_expr.codegen_name, e->let_expr.let_init);
        return;
    default: break;
    }
    expr_for_each_child(e, walk, x);
}

static void expand_decls(Decl **decls, int count, Ex *x) {
    for (int i = 0; i < count; i++) {
        Decl *d = decls[i];
        if (d->kind == DECL_MODULE) expand_decls(d->module.decls, d->module.decl_count, x);
        else if (d->kind == DECL_LET && d->let.init && d->let.init->kind == EXPR_FUNC &&
                 d->let.init->func.uses_seq) walk(d->let.init, x);
    }
}

void expand_sequences(Program *prog, MonoTable *mono, Arena *arena, InternTable *intern) {
    Ex x = { .arena = arena, .intern = intern, .mono = mono, .budget = GROWTH };
    expand_decls(prog->decls, prog->decl_count, &x);
    free(x.known);
}
