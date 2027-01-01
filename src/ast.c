#include "ast.h"

/* Test one child, returning from the enclosing function on a hit. */
#define CHILD(x) do {                                 \
        Expr *child_ = (x);                           \
        if (child_ && pred(child_, ctx)) return true; \
    } while (0)

#define CHILDREN(arr, n) do {                         \
        for (int i_ = 0; i_ < (n); i_++)              \
            CHILD((arr)[i_]);                         \
    } while (0)

int call_eval_arg(const Expr *e, int k) {
    return e->call.eval_order ? e->call.eval_order[k] : k;
}

bool expr_any_child(Expr *e, ExprPredFn pred, void *ctx) {
    diag_stack_check(e->loc);
    switch (e->kind) {
    case EXPR_INT_LIT:
    case EXPR_FLOAT_LIT:
    case EXPR_BOOL_LIT:
    case EXPR_CHAR_LIT:
    case EXPR_STRING_LIT:
    case EXPR_CSTRING_LIT:
    case EXPR_VOID_LIT:
    case EXPR_IDENT:
    case EXPR_CONTINUE:
    case EXPR_SIZE_OF:
    case EXPR_ALIGN_OF:
    case EXPR_DEFAULT:
    case EXPR_TYPE_VAR_REF:
    case EXPR_FN_INST:
    case EXPR_ERROR:
        break;
    case EXPR_BINARY:
        CHILD(e->binary.left);
        CHILD(e->binary.right);
        break;
    case EXPR_UNARY_PREFIX:
        CHILD(e->unary_prefix.operand);
        break;
    case EXPR_UNARY_POSTFIX:
        CHILD(e->unary_postfix.operand);
        break;
    case EXPR_CALL:
        CHILD(e->call.func);
        for (int k = 0; k < e->call.arg_count; k++)
            CHILD(e->call.args[call_eval_arg(e, k)]);
        break;
    case EXPR_FIELD:
    case EXPR_DEREF_FIELD:
        CHILD(e->field.object);
        break;
    case EXPR_INDEX:
        CHILD(e->index.object);
        CHILD(e->index.index);
        break;
    case EXPR_SLICE:
        CHILD(e->slice.object);
        CHILD(e->slice.lo);
        CHILD(e->slice.hi);
        break;
    case EXPR_CAST:
        CHILD(e->cast.operand);
        break;
    case EXPR_GUARD:
        CHILD(e->guard.body);
        break;
    case EXPR_IF:
        CHILD(e->if_expr.cond);
        CHILD(e->if_expr.then_body);
        CHILD(e->if_expr.else_body);
        break;
    case EXPR_MATCH:
        CHILD(e->match_expr.subject);
        for (int i = 0; i < e->match_expr.arm_count; i++) {
            MatchArm *arm = &e->match_expr.arms[i];
            CHILD(arm->guard);
            CHILDREN(arm->body, arm->body_count);
        }
        break;
    case EXPR_LOOP:
        CHILDREN(e->loop_expr.body, e->loop_expr.body_count);
        break;
    case EXPR_FOR:
        CHILD(e->for_expr.iter);
        CHILD(e->for_expr.range_end);
        CHILDREN(e->for_expr.body, e->for_expr.body_count);
        break;
    case EXPR_BREAK:
        CHILD(e->break_expr.value);
        break;
    case EXPR_RETURN:
        CHILD(e->return_expr.value);
        break;
    case EXPR_BLOCK:
        CHILDREN(e->block.stmts, e->block.count);
        break;
    case EXPR_FUNC:
        CHILDREN(e->func.body, e->func.body_count);
        break;
    case EXPR_STRUCT_LIT:
        for (int i = 0; i < e->struct_lit.field_count; i++)
            CHILD(e->struct_lit.fields[i].value);
        break;
    case EXPR_TUPLE_LIT:
        CHILDREN(e->tuple_lit.elems, e->tuple_lit.elem_count);
        break;
    case EXPR_ARRAY_LIT:
        CHILD(e->array_lit.size_expr);
        CHILDREN(e->array_lit.elems, e->array_lit.elem_count);
        break;
    case EXPR_SLICE_LIT:        /* in evaluation order, the written one */
        if (e->slice_lit.len_first) {
            CHILD(e->slice_lit.len_expr);
            CHILD(e->slice_lit.ptr_expr);
        } else {
            CHILD(e->slice_lit.ptr_expr);
            CHILD(e->slice_lit.len_expr);
        }
        break;
    case EXPR_ALLOC:
        CHILD(e->alloc_expr.allocator);
        CHILD(e->alloc_expr.size_expr);
        CHILD(e->alloc_expr.init_expr);
        break;
    case EXPR_FREE:
        CHILD(e->free_expr.operand);
        CHILD(e->free_expr.allocator);
        break;
    case EXPR_BIT_CAST:
        CHILD(e->bit_cast_expr.operand);
        break;
    case EXPR_HASH:
        CHILD(e->hash_expr.operand);
        break;
    case EXPR_ENUM_OF:
        CHILD(e->enum_of_expr.operand);
        break;
    case EXPR_INTERP_STRING:
        for (int i = 0; i < e->interp_string.segment_count; i++)
            CHILD(e->interp_string.segments[i].expr);
        break;
    case EXPR_ASSIGN:
        CHILD(e->assign.target);
        CHILD(e->assign.value);
        break;
    case EXPR_SOME:
        CHILD(e->some_expr.value);
        break;
    case EXPR_OK:
        CHILD(e->ok_expr.value);
        break;
    case EXPR_ERR:
        CHILD(e->err_expr.code);
        break;
    case EXPR_ERROR_NAME:
        CHILD(e->error_name_expr.code);
        break;
    case EXPR_LET:
        CHILD(e->let_expr.let_init);
        break;
    case EXPR_LET_DESTRUCT:
        CHILD(e->let_destruct.init);
        break;
    case EXPR_ASSERT:
        CHILD(e->assert_expr.condition);
        CHILD(e->assert_expr.message);
        break;
    case EXPR_STATIC_ASSERT:
        CHILD(e->static_assert_expr.condition);
        break;
    case EXPR_DEFER:
        CHILD(e->defer_expr.value);
        break;
    case EXPR_IGNORE:
        CHILD(e->ignore_expr.value);
        break;
    case EXPR_YIELD:
    case EXPR_YIELD_ALL:
        CHILD(e->yield_expr.value);
        CHILD(e->yield_expr.range_end);
        break;
    case EXPR_ATOMIC_LOAD:
        CHILD(e->atomic_load.ptr);
        break;
    case EXPR_ATOMIC_STORE:
        CHILD(e->atomic_store.ptr);
        CHILD(e->atomic_store.value);
        break;
    case EXPR_ATOMIC_RMW:
        CHILD(e->atomic_rmw.ptr);
        CHILD(e->atomic_rmw.value);
        if (e->atomic_rmw.desired) CHILD(e->atomic_rmw.desired);
        break;
    case EXPR_ASM:
        for (int i = 0; i < e->asm_expr.op_count; i++)
            if (e->asm_expr.ops[i].value) CHILD(e->asm_expr.ops[i].value);
        break;
    }
    return false;
}

#undef CHILD
#undef CHILDREN

typedef struct {
    ExprVisitFn fn;
    void *ctx;
} ForEach;

static bool visit_and_continue(Expr *child, void *for_each) {
    ForEach *f = for_each;
    f->fn(child, f->ctx);
    return false;
}

void expr_for_each_child(Expr *e, ExprVisitFn fn, void *ctx) {
    ForEach f = { fn, ctx };
    expr_any_child(e, visit_and_continue, &f);
}

Type *fn_front_type(Type *t, const Expr *fn) {
    return fn && fn->kind == EXPR_FUNC && fn->func.is_seq && fn->func.seq_type
         ? fn->func.seq_type : t;
}

void expr_for_each_written_child(Expr *e, ExprVisitFn fn, void *ctx) {
    if (e->kind == EXPR_FUNC)
        for (int i = 0; i < e->func.param_count; i++)
            if (e->func.params[i].default_value) fn(e->func.params[i].default_value, ctx);
    if (e->kind == EXPR_FN_INST && e->fn_inst.name) fn(e->fn_inst.name, ctx);
    if (e->kind == EXPR_CALL && e->call.default_count > 0) {
        fn(e->call.func, ctx);
        for (int k = 0; k < e->call.arg_count - e->call.default_count; k++)
            fn(e->call.args[call_eval_arg(e, k)], ctx);
        return;
    }
    expr_for_each_child(e, fn, ctx);
}

static void visit_pattern(Pattern *child, PatternVisitFn fn, void *ctx) {
    if (child) fn(child, ctx);
}

void pattern_for_each_child(Pattern *p, PatternVisitFn fn, void *ctx) {
    switch (p->kind) {
    case PAT_WILDCARD:
    case PAT_BINDING:
    case PAT_INT_LIT:
    case PAT_CHAR_LIT:
    case PAT_BOOL_LIT:
    case PAT_STRING_LIT:
    case PAT_NONE:
    case PAT_CONST_PATH:
    case PAT_ERROR:
        break;
    case PAT_SOME:
    case PAT_OK:
    case PAT_ERR:
        visit_pattern(p->some_pat.inner, fn, ctx);
        break;
    case PAT_VARIANT:
        visit_pattern(p->variant.payload, fn, ctx);
        break;
    case PAT_STRUCT:
        for (int i = 0; i < p->struc.field_count; i++)
            visit_pattern(p->struc.fields[i].pattern, fn, ctx);
        break;
    case PAT_TUPLE:
        for (int i = 0; i < p->tuple_pat.pattern_count; i++)
            visit_pattern(p->tuple_pat.patterns[i], fn, ctx);
        break;
    case PAT_OR:
        for (int i = 0; i < p->or_pat.alt_count; i++)
            visit_pattern(p->or_pat.alts[i], fn, ctx);
        break;
    }
}

static void find_binding(Pattern *p, void *found) {
    if (p->kind == PAT_BINDING) *(bool *)found = true;
    else pattern_for_each_child(p, find_binding, found);
}

bool pattern_binds(Pattern *p) {
    bool found = false;
    find_binding(p, &found);
    return found;
}

/* ---- Cloning ---- */

static Expr **clone_exprs(Arena *a, Expr **items, int n) {
    if (!items || n <= 0) return items;
    Expr **out = arena_alloc(a, sizeof(Expr *) * (size_t)n);
    for (int i = 0; i < n; i++) out[i] = expr_clone(a, items[i]);
    return out;
}

static Pattern *clone_pattern(Arena *a, const Pattern *p) {
    if (!p) return NULL;
    diag_stack_check(p->loc);
    Pattern *n = arena_dup(a, p, 1, sizeof *p);
    switch (p->kind) {
    case PAT_WILDCARD:
    case PAT_BINDING:
    case PAT_INT_LIT:
    case PAT_CHAR_LIT:
    case PAT_BOOL_LIT:
    case PAT_STRING_LIT:
    case PAT_NONE:
    case PAT_CONST_PATH:
    case PAT_ERROR:
        break;
    case PAT_SOME:
    case PAT_OK:
    case PAT_ERR:
        n->some_pat.inner = clone_pattern(a, p->some_pat.inner);
        break;
    case PAT_VARIANT:
        n->variant.payload = clone_pattern(a, p->variant.payload);
        break;
    case PAT_STRUCT:
        n->struc.fields = arena_dup(a, p->struc.fields, p->struc.field_count,
                                    sizeof *p->struc.fields);
        for (int i = 0; i < p->struc.field_count; i++)
            n->struc.fields[i].pattern = clone_pattern(a, p->struc.fields[i].pattern);
        break;
    case PAT_TUPLE:
        n->tuple_pat.patterns = arena_dup(a, p->tuple_pat.patterns, p->tuple_pat.pattern_count,
                                          sizeof *p->tuple_pat.patterns);
        for (int i = 0; i < p->tuple_pat.pattern_count; i++)
            n->tuple_pat.patterns[i] = clone_pattern(a, p->tuple_pat.patterns[i]);
        break;
    case PAT_OR:
        n->or_pat.alts = arena_dup(a, p->or_pat.alts, p->or_pat.alt_count,
                                   sizeof *p->or_pat.alts);
        for (int i = 0; i < p->or_pat.alt_count; i++)
            n->or_pat.alts[i] = clone_pattern(a, p->or_pat.alts[i]);
        break;
    }
    return n;
}

#define CLONE(field) (n->field = expr_clone(a, e->field))
#define CLONE_ALL(field, count) (n->field = clone_exprs(a, e->field, e->count))

Expr *expr_clone(Arena *a, const Expr *e) {
    if (!e) return NULL;
    diag_stack_check(e->loc);
    Expr *n = arena_dup(a, e, 1, sizeof *e);
    switch (e->kind) {
    case EXPR_INT_LIT:
    case EXPR_FLOAT_LIT:
    case EXPR_BOOL_LIT:
    case EXPR_CHAR_LIT:
    case EXPR_STRING_LIT:
    case EXPR_CSTRING_LIT:
    case EXPR_VOID_LIT:
    case EXPR_IDENT:
    case EXPR_CONTINUE:
    case EXPR_SIZE_OF:
    case EXPR_ALIGN_OF:
    case EXPR_DEFAULT:
    case EXPR_TYPE_VAR_REF:
    case EXPR_FN_INST:
    case EXPR_ERROR:
        break;
    case EXPR_BINARY:
        CLONE(binary.left);
        CLONE(binary.right);
        break;
    case EXPR_UNARY_PREFIX:  CLONE(unary_prefix.operand); break;
    case EXPR_UNARY_POSTFIX: CLONE(unary_postfix.operand); break;
    case EXPR_CALL:
        CLONE(call.func);
        CLONE_ALL(call.args, call.arg_count);
        n->call.type_args = arena_dup(a, e->call.type_args, e->call.type_arg_count,
                                      sizeof(Type *));
        break;
    case EXPR_FIELD:
    case EXPR_DEREF_FIELD:
        CLONE(field.object);
        n->field.type_args = arena_dup(a, e->field.type_args, e->field.type_arg_count,
                                       sizeof(Type *));
        break;
    case EXPR_INDEX:
        CLONE(index.object);
        CLONE(index.index);
        break;
    case EXPR_SLICE:
        CLONE(slice.object);
        CLONE(slice.lo);
        CLONE(slice.hi);
        break;
    case EXPR_CAST:  CLONE(cast.operand); break;
    case EXPR_GUARD: CLONE(guard.body); break;
    case EXPR_IF:
        CLONE(if_expr.cond);
        CLONE(if_expr.then_body);
        CLONE(if_expr.else_body);
        break;
    case EXPR_MATCH:
        CLONE(match_expr.subject);
        n->match_expr.arms = arena_dup(a, e->match_expr.arms, e->match_expr.arm_count,
                                       sizeof(MatchArm));
        for (int i = 0; i < e->match_expr.arm_count; i++) {
            MatchArm *arm = &n->match_expr.arms[i];
            arm->pattern = clone_pattern(a, arm->pattern);
            arm->guard = expr_clone(a, arm->guard);
            if (arm->tries) {
                arm->tries = arena_dup(a, arm->tries, arm->try_count, sizeof *arm->tries);
                for (int k = 0; k < arm->try_count; k++)
                    arm->tries[k] = clone_pattern(a, arm->tries[k]);
            }
            arm->body = clone_exprs(a, arm->body, arm->body_count);
        }
        break;
    case EXPR_LOOP: CLONE_ALL(loop_expr.body, loop_expr.body_count); break;
    case EXPR_FOR:
        n->for_expr.var_pattern = clone_pattern(a, e->for_expr.var_pattern);
        CLONE(for_expr.iter);
        CLONE(for_expr.range_end);
        CLONE_ALL(for_expr.body, for_expr.body_count);
        break;
    case EXPR_BREAK:  CLONE(break_expr.value); break;
    case EXPR_RETURN: CLONE(return_expr.value); break;
    case EXPR_BLOCK:  CLONE_ALL(block.stmts, block.count); break;
    case EXPR_FUNC:
        n->func.params = arena_dup(a, e->func.params, e->func.param_count, sizeof(Param));
        for (int i = 0; i < e->func.param_count; i++)
            n->func.params[i].default_value = expr_clone(a, e->func.params[i].default_value);
        CLONE_ALL(func.body, func.body_count);
        break;
    case EXPR_STRUCT_LIT:
        n->struct_lit.fields = arena_dup(a, e->struct_lit.fields, e->struct_lit.field_count,
                                         sizeof(FieldInit));
        for (int i = 0; i < e->struct_lit.field_count; i++)
            CLONE(struct_lit.fields[i].value);
        break;
    case EXPR_TUPLE_LIT: CLONE_ALL(tuple_lit.elems, tuple_lit.elem_count); break;
    case EXPR_ARRAY_LIT:
        CLONE(array_lit.size_expr);
        CLONE_ALL(array_lit.elems, array_lit.elem_count);
        break;
    case EXPR_SLICE_LIT:
        CLONE(slice_lit.ptr_expr);
        CLONE(slice_lit.len_expr);
        break;
    case EXPR_ALLOC:
        CLONE(alloc_expr.allocator);
        CLONE(alloc_expr.size_expr);
        CLONE(alloc_expr.init_expr);
        break;
    case EXPR_FREE:
        CLONE(free_expr.operand);
        CLONE(free_expr.allocator);
        break;
    case EXPR_BIT_CAST: CLONE(bit_cast_expr.operand); break;
    case EXPR_HASH:     CLONE(hash_expr.operand); break;
    case EXPR_ENUM_OF:  CLONE(enum_of_expr.operand); break;
    case EXPR_INTERP_STRING:
        n->interp_string.segments = arena_dup(a, e->interp_string.segments,
                                              e->interp_string.segment_count,
                                              sizeof(InterpSegment));
        for (int i = 0; i < e->interp_string.segment_count; i++)
            CLONE(interp_string.segments[i].expr);
        break;
    case EXPR_ASSIGN:
        CLONE(assign.target);
        CLONE(assign.value);
        break;
    case EXPR_SOME:       CLONE(some_expr.value); break;
    case EXPR_OK:         CLONE(ok_expr.value); break;
    case EXPR_ERR:        CLONE(err_expr.code); break;
    case EXPR_ERROR_NAME: CLONE(error_name_expr.code); break;
    case EXPR_LET:        CLONE(let_expr.let_init); break;
    case EXPR_LET_DESTRUCT:
        n->let_destruct.pattern = clone_pattern(a, e->let_destruct.pattern);
        CLONE(let_destruct.init);
        break;
    case EXPR_ASSERT:
        CLONE(assert_expr.condition);
        CLONE(assert_expr.message);
        break;
    case EXPR_STATIC_ASSERT: CLONE(static_assert_expr.condition); break;
    case EXPR_DEFER:         CLONE(defer_expr.value); break;
    case EXPR_IGNORE:        CLONE(ignore_expr.value); break;
    case EXPR_YIELD:
    case EXPR_YIELD_ALL:
        CLONE(yield_expr.value);
        CLONE(yield_expr.range_end);
        break;
    case EXPR_ATOMIC_LOAD:   CLONE(atomic_load.ptr); break;
    case EXPR_ATOMIC_STORE:
        CLONE(atomic_store.ptr);
        CLONE(atomic_store.value);
        break;
    case EXPR_ATOMIC_RMW:
        CLONE(atomic_rmw.ptr);
        CLONE(atomic_rmw.value);
        CLONE(atomic_rmw.desired);
        break;
    case EXPR_ASM:
        n->asm_expr.ops = arena_dup(a, e->asm_expr.ops, e->asm_expr.op_count,
                                    sizeof(AsmOperand));
        for (int i = 0; i < e->asm_expr.op_count; i++)
            CLONE(asm_expr.ops[i].value);
        break;
    }
    return n;
}

#undef CLONE
#undef CLONE_ALL

Program *program_merge(Arena *a, Program **files, int count) {
    if (count == 1) return files[0];
    int total = 0;
    for (int i = 0; i < count; i++) total += files[i]->decl_count + 1;
    Program *prog = arena_alloc(a, sizeof(Program));
    prog->decls = arena_alloc(a, sizeof(Decl *) * (size_t)total);
    for (int i = 0; i < count; i++) {
        Program *f = files[i];
        if (f->decl_count == 0 || f->decls[0]->kind != DECL_NAMESPACE) {
            Decl *reset = arena_alloc(a, sizeof(Decl));
            reset->kind = DECL_NAMESPACE;
            prog->decls[prog->decl_count++] = reset;
        }
        for (int j = 0; j < f->decl_count; j++)
            prog->decls[prog->decl_count++] = f->decls[j];
    }
    return prog;
}

bool decl_is_function(const Decl *d) {
    return d && d->kind == DECL_LET && !d->let.is_mut && d->let.init &&
           d->let.init->kind == EXPR_FUNC;
}

bool decl_is_variable(const Decl *d) {
    return d && d->kind == DECL_LET && !decl_is_function(d);
}

bool decl_is_static(const Decl *d) {
    return d && d->kind == DECL_LET && !d->let.is_session;
}

bool decl_is_generic(const Decl *d) {
    switch (d->kind) {
    case DECL_STRUCT: return d->struc.is_generic;
    case DECL_UNION:  return d->unio.is_generic;
    case DECL_LET:    return d->let.is_generic;
    default:          return false;
    }
}

bool decl_is_entry_point(const Decl *d) {
    return d->kind == DECL_LET && !d->let.is_module_member &&
           strcmp(d->let.name, "main") == 0;
}

bool is_wildcard_name(const char *name) {
    return name && name[0] == '_' && name[1] == '\0';
}

bool decl_binds_nothing(const Decl *d) {
    return d && d->kind == DECL_LET && is_wildcard_name(d->let.name);
}

