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

bool is_wildcard_name(const char *name) {
    return name && name[0] == '_' && name[1] == '\0';
}

bool decl_binds_nothing(const Decl *d) {
    return d && d->kind == DECL_LET && is_wildcard_name(d->let.name);
}

