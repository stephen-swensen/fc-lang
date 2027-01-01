/* backend.c: what the two backends share (see backend.h). */

#include "backend.h"
#include "builtin.h"
#include "diag.h"
#include "facts.h"
#include <stdarg.h>
#include <string.h>

MonoTable *g_mono;
Arena *g_arena;
InternTable *g_intern;
SymbolTable *g_symtab;
SubstCtx *g_subst;
DeferScope *g_defer_scope;

static const char *g_instance_name;     /* the C name of the instance being emitted, or NULL */
static const char *g_error_prefix;

/* ---- The program being emitted ---- */

void backend_begin(MonoTable *mono, Arena *arena, InternTable *intern, SymbolTable *symtab,
                   const char *error_prefix) {
    g_mono = mono;
    g_arena = arena;
    g_intern = intern;
    g_symtab = symtab;
    g_error_prefix = error_prefix;
}

void internal_error(SrcLoc loc, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *msg = str_vsprintf(fmt, ap);
    va_end(ap);
    diag_error(loc, "%s: %s", g_error_prefix, msg);
    free(msg);
}

/* ---- The generic instance being emitted ---- */

void enter_instance(MonoInstance *inst, SubstCtx *subst) {
    *subst = (SubstCtx){ inst->type_param_names, inst->type_args, inst->type_param_count };
    g_subst = subst;
    g_instance_name = inst->mangled_name;
}

void leave_instance(void) {
    g_subst = NULL;
    g_instance_name = NULL;
}

Type *instance_type(Type *t) {
    if (!g_subst || !t || !type_contains_type_var(t)) return t;
    t = type_substitute(g_arena, t, g_subst->var_names, g_subst->concrete, g_subst->count);
    if (!type_contains_type_var(t))
        mono_resolve_type_names(g_mono, g_arena, g_intern, t);
    return t;
}

const char *stub_instance_name(Type *t) {
    return mangle_generic_name(g_intern, instance_base_name(t),
                               t->stub.type_args, t->stub.type_arg_count);
}

Type *resolve_struct_stub(Type *t) {
    if (!t || t->kind != TYPE_STUB) return t;
    /* A concrete generic instance (e.g. box<i32>) used as a by-value field
     * resolves to its monomorphized instance, not the generic template (the
     * template is never emitted as a complete type). */
    if (t->stub.type_arg_count > 0 && !type_contains_type_var(t)) {
        MonoInstance *mi = mono_find(g_mono, stub_instance_name(t));
        if (mi && mi->concrete_type) return mi->concrete_type;
    }
    Symbol *sym = symtab_lookup(g_symtab, t->stub.name);
    if (sym && sym->type) {
        if ((sym->type->kind == TYPE_STRUCT && sym->type->struc.field_count > 0) ||
            (sym->type->kind == TYPE_UNION && sym->type->unio.variant_count > 0) ||
            sym->type->kind == TYPE_ENUM)
            return sym->type;
    }
    MonoInstance *mi = mono_find(g_mono, t->stub.name);
    return mi && mi->concrete_type ? mi->concrete_type : t;
}

const char *generic_instance_c_name(Type *t) {
    if (t->kind != TYPE_STRUCT && t->kind != TYPE_UNION) return NULL;
    const char *stored = t->kind == TYPE_STRUCT ? t->struc.name : t->unio.name;
    int tac;
    Type **targs = type_args_of(t, &tac);
    if (tac <= 0 || !targs) return stored;
    for (int i = 0; i < tac; i++)
        if (!targs[i] || type_contains_type_var(targs[i])) return stored;
    char *m = mangle_type_name(t);
    const char *r = intern_cstr(g_intern, m);
    free(m);
    return r;
}

Type *conc(Type *t) {
    if (!t) return t;
    t = subst_resolve(t);
    if (g_subst && type_contains_type_var(t)) t = instance_type(t);
    if (t->kind == TYPE_STUB) t = resolve_struct_stub(t);
    if ((t->kind == TYPE_STRUCT && !t->struc.is_tuple && !t->struc.c_name &&
         t->struc.type_arg_count > 0) ||
        (t->kind == TYPE_UNION && t->unio.type_arg_count > 0)) {
        const char *nm = generic_instance_c_name(t);
        MonoInstance *mi = nm ? mono_find(g_mono, nm) : NULL;
        if (mi && mi->concrete_type) return mi->concrete_type;
    }
    return t;
}

Expr *widen_for_instance(Expr **slot, Type *target) {
    if (!g_subst || !target) return NULL;
    Expr *operand = *slot;
    Type *from = subst_resolve(operand->type);
    target = subst_resolve(target);
    if (!from || type_eq(from, target) || !type_is_numeric(from) || !type_is_numeric(target))
        return NULL;
    Expr *cast = arena_alloc(g_arena, sizeof(Expr));
    cast->kind = EXPR_CAST;
    cast->loc = operand->loc;
    cast->type = target;
    cast->prov = operand->prov;
    cast->cast.target = target;
    cast->cast.operand = operand;
    *slot = cast;
    return operand;
}

int64_t fixarr_size(Type *t) {
    if (!t || t->kind != TYPE_FIXED_ARRAY) return 0;
    if (!t->fixed_array.size_ref) return t->fixed_array.size;
    Type *r = subst_resolve(t->fixed_array.size_ref);
    if (r && r->kind == TYPE_CONST_INT) return r->const_int.value;
    if (g_subst && r) {
        int64_t v;
        if (const_type_eval(r, g_subst->var_names, g_subst->concrete, g_subst->count, &v))
            return v;
        /* pass2 validated every instance's sizes (check_inst_sizes). */
        SrcLoc loc = {0};
        const char *msg = const_eval_take_error(&loc);
        internal_error(loc, "fixed array size did not evaluate in an instance (%s)",
                       msg ? msg : "not a constant");
    }
    return t->fixed_array.size;
}

int64_t literal_len(const Expr *e) {
    int64_t n;
    if (slice_literal_len(e, g_subst ? g_subst->var_names : NULL,
                          g_subst ? g_subst->concrete : NULL, g_subst ? g_subst->count : 0, &n))
        return n;
    internal_error(e->loc, "a slice literal's length did not evaluate");
    return 0;
}

/* ---- Types ---- */

bool is_null_sentinel(Type *opt) {
    opt = subst_resolve(opt);
    return opt && opt->kind == TYPE_OPTION &&
           option_inner_is_null_sentinel(subst_resolve(opt->option.inner));
}

bool needs_eq_func(Type *t) {
    t = conc(t);
    return !is_null_sentinel(t) && type_needs_eq_func(t);
}

bool needs_cmp_func(Type *t) {
    t = conc(t);
    return !is_null_sentinel(t) && type_needs_cmp_func(t);
}

bool op_calls_eq(int op, Type *t) {
    return (op == TOK_EQEQ || op == TOK_BANGEQ) && needs_eq_func(t);
}

bool op_calls_cmp(int op, Type *t) {
    switch (op) {
    case TOK_LT: case TOK_GT: case TOK_LTEQ: case TOK_GTEQ: case TOK_COMPARE:
        return needs_cmp_func(t);
    default:
        return false;
    }
}

Type *union_variant_payload(Type *u, const char *variant) {
    const UnionVariant *v = type_union_variant(conc(u), variant);
    Type *payload = v ? v->payload : NULL;
    if (payload && g_subst)
        payload = type_substitute(g_arena, payload, g_subst->var_names,
                                  g_subst->concrete, g_subst->count);
    return payload;
}

bool pattern_has_predicate(const Pattern *pat) {
    switch (pat->kind) {
    case PAT_WILDCARD:
    case PAT_BINDING:
        return false;
    case PAT_STRUCT:
        for (int i = 0; i < pat->struc.field_count; i++)
            if (pattern_has_predicate(pat->struc.fields[i].pattern)) return true;
        return false;
    case PAT_TUPLE:
        for (int i = 0; i < pat->tuple_pat.pattern_count; i++)
            if (pattern_has_predicate(pat->tuple_pat.patterns[i])) return true;
        return false;
    case PAT_OR:
        for (int i = 0; i < pat->or_pat.alt_count; i++)
            if (pattern_has_predicate(pat->or_pat.alts[i])) return true;
        return false;
    default:
        return true;
    }
}

/* ---- C names of functions ---- */

const char *lambda_c_name(const Expr *lam) {
    if (!g_instance_name) return lam->func.lifted_name;
    return arena_sprintf(g_arena, "%s__%s", lam->func.lifted_name, g_instance_name);
}

/* Monomorphization registered every instance before emission began, so this is
 * a lookup. */
const char *instance_fn_name(const Symbol *sym, Type **type_args, int count, SrcLoc loc) {
    const char *name = mono_fn_name(g_arena, g_intern, sym, type_args, count,
                                    g_subst ? g_subst->var_names : NULL,
                                    g_subst ? g_subst->concrete : NULL,
                                    g_subst ? g_subst->count : 0);
    if (!mono_find(g_mono, name))
        internal_error(loc, "generic instance '%s' was not discovered", name);
    return name;
}

const char *fn_inst_c_name(const Expr *e) {
    return e->fn_inst.mangled_name ? e->fn_inst.mangled_name
         : instance_fn_name(e->fn_inst.sym, e->fn_inst.type_args, e->fn_inst.type_arg_count, e->loc);
}

const Decl *extern_decl_of(const Symbol *s) {
    return s && s->decl && s->decl->kind == DECL_EXTERN ? s->decl : NULL;
}

const char *static_fn_c_name(const Expr *e, bool *is_extern) {
    const Expr *t = fn_static_target(e);
    *is_extern = false;
    const Decl *ext = NULL;
    switch (t ? t->kind : EXPR_ERROR) {
    case EXPR_FUNC:
        return lambda_c_name(t);
    case EXPR_FN_INST:
        return fn_inst_c_name(t);
    case EXPR_IDENT:
        ext = extern_decl_of(t->ident.resolved_sym);
        if (!ext) return t->ident.codegen_name ? t->ident.codegen_name : t->ident.name;
        break;
    case EXPR_FIELD:
        ext = extern_decl_of(t->field.resolved_member);
        if (!ext) return t->field.codegen_name;
        break;
    default:
        internal_error(e->loc, "not a static function");
        return "";
    }
    *is_extern = true;
    return ext->ext.name;
}

const char *extern_wrapper_c_name(const Decl *ext) {
    return arena_sprintf(g_arena, EXTERN_WRAP_PREFIX "%s", ext->ext.name);
}

static Expr *new_ident(SrcLoc loc, Type *type, const char *c_name) {
    Expr *e = arena_alloc(g_arena, sizeof(Expr));
    e->kind = EXPR_IDENT;
    e->loc = loc;
    e->type = type;
    e->ident.name = e->ident.codegen_name = c_name;
    return e;
}

Expr *extern_wrapper_call(const Symbol *sym, Param **params) {
    const Decl *d = sym->decl;
    Type *ft = d->ext.type;
    int n = ft->func.param_count;
    *params = arena_alloc(g_arena, sizeof(Param) * (size_t)n);
    Expr **args = arena_alloc(g_arena, sizeof(Expr *) * (size_t)n);
    for (int i = 0; i < n; i++) {
        Param *p = &(*params)[i];
        p->name = p->codegen_name = arena_sprintf(g_arena, "_p%d", i);
        p->type = ft->func.param_types[i];
        args[i] = new_ident(d->loc, p->type, p->codegen_name);
        args[i]->ident.is_local = true;
    }
    Expr *callee = new_ident(d->loc, ft, d->ext.name);
    callee->ident.resolved_sym = (Symbol *)sym;
    Expr *call = arena_alloc(g_arena, sizeof(Expr));
    call->kind = EXPR_CALL;
    call->loc = d->loc;
    call->type = ft->func.return_type;
    call->call.func = callee;
    call->call.args = args;
    call->call.arg_count = n;
    call->call.is_extern_call = true;
    call->call.resolved_callee = (Symbol *)sym;
    return call;
}

/* ---- Pending defers ---- */

void defer_scope_push(bool is_loop) {
    DeferScope *ds = xcalloc(1, sizeof *ds);
    ds->is_loop = is_loop;
    ds->parent = g_defer_scope;
    g_defer_scope = ds;
}

void defer_scope_pop(void) {
    DeferScope *ds = g_defer_scope;
    g_defer_scope = ds->parent;
    free(ds->defers);
    free(ds);
}

void defer_scope_add(Expr *e) {
    DeferScope *ds = g_defer_scope;
    DA_APPEND(ds->defers, ds->count, ds->cap, e);
}

bool defer_scope_ends_at(const DeferScope *ds, int label) {
    return label ? ds->label == label : ds->is_loop;
}

bool has_pending_defers(void) {
    for (DeferScope *ds = g_defer_scope; ds; ds = ds->parent)
        if (ds->count > 0) return true;
    return false;
}

/* ---- What there is to emit ---- */

void flatten_decls(Decl **decls, int count, Decl ***out, int *out_count, int *out_cap) {
    for (int i = 0; i < count; i++) {
        Decl *d = decls[i];
        if (d->kind == DECL_MODULE)
            flatten_decls(d->module.decls, d->module.decl_count, out, out_count, out_cap);
        else
            DA_APPEND(*out, *out_count, *out_cap, d);
    }
}

void collect_lambdas(Expr *e, void *list) {
    if (!e) return;
    if (e->kind == EXPR_FUNC && e->func.lifted_name) {
        ExprList *l = list;
        for (int i = 0; i < l->count; i++)
            if (l->items[i] == e) return;
        DA_APPEND(l->items, l->count, l->cap, e);
    }
    expr_for_each_child(e, collect_lambdas, list);
}

const char *instance_display_name(const MonoInstance *inst) {
    const char *disp = arena_sprintf(g_arena, "%s<", inst->template_decl->let.name);
    for (int i = 0; i < inst->type_param_count; i++)
        disp = arena_sprintf(g_arena, "%s%s%s", disp, i ? ", " : "", type_name(inst->type_args[i]));
    return arena_sprintf(g_arena, "%s>", disp);
}
