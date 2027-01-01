#pragma once
#include "ast.h"
#include "monomorph.h"
#include "pass1.h"

/* What the two backends share. codegen.c (C) and x86gen.c (x86-64 code) walk
 * the same checked, monomorphized AST and must give it the same meaning, so
 * every rule that does not depend on the form of the output is here once: the
 * generic instance being emitted and the types as it sees them, the C names of
 * what the program refers to, the pending defers, and the parts of a program
 * there are to emit. (Facts about expressions that pass2 needs too are in
 * facts.h.)
 *
 * The state is global, as the backends' own is: one program is emitted at a
 * time, and backend_begin starts it. */

/* ---- The program being emitted ---- */

extern MonoTable *g_mono;
extern Arena *g_arena;
extern InternTable *g_intern;
extern SymbolTable *g_symtab;

/* Start emitting a program. `error_prefix` begins the message of every
 * internal_error. */
void backend_begin(MonoTable *mono, Arena *arena, InternTable *intern, SymbolTable *symtab,
                   const char *error_prefix);

/* Report a compiler bug found during emission: a form the earlier passes
 * should have rejected or prepared. It goes through diag_error, so the build
 * fails (the driver checks the error count after emission) instead of
 * succeeding with broken output. */
void internal_error(SrcLoc loc, const char *fmt, ...);

/* ---- The generic instance being emitted ---- */

/* What the instance binds the template's type variables to. */
typedef struct {
    const char **var_names;
    Type **concrete;
    int count;
} SubstCtx;
extern SubstCtx *g_subst;       /* NULL outside an instance */

/* Emit in the context of generic instance `inst`: its type arguments substitute
 * for the template's type variables, and its lambdas take its name as a
 * suffix (lambda_c_name). `subst` is caller storage that must live until
 * leave_instance. */
void enter_instance(MonoInstance *inst, SubstCtx *subst);
void leave_instance(void);

/* The concrete type the instance being emitted binds type variable `name` to;
 * NULL outside an instance, or for a variable it does not bind. */
static inline Type *subst_lookup(const char *name) {
    if (!g_subst) return NULL;
    for (int i = 0; i < g_subst->count; i++)
        if (g_subst->var_names[i] == name) return g_subst->concrete[i];
    return NULL;
}

/* `t` with a bare type variable replaced by its binding in the instance being
 * emitted. */
static inline Type *subst_resolve(Type *t) {
    Type *bound = (t && t->kind == TYPE_TYPE_VAR) ? subst_lookup(t->type_var.name) : NULL;
    return bound ? bound : t;
}

/* `t` as the instance being emitted sees it: every type variable replaced by
 * its binding, and the instances it then names given their C names. */
Type *instance_type(Type *t);

/* Resolve a TYPE_STUB (a name-only reference) to the full definition. */
Type *resolve_struct_stub(Type *t);

/* The concrete type of `t` where it is used: type variables bound, stubs
 * resolved, and a generic struct or union instance replaced by its private
 * concrete type from the mono table (whose fields are concrete). */
Type *conc(Type *t);

/* The instance name of a concrete generic stub (`box<i32>` spelled as a
 * TYPE_STUB with type arguments), whether or not monomorphization has already
 * renamed it in place (see Type.stub.base_name). */
const char *stub_instance_name(Type *t);

/* The C name of a fully-concrete generic struct/union instance.
 *
 * A type node can reach emission still carrying its template's base name
 * (nodes produced by substitution bypass pass2's at-creation renames), so the
 * name is spelled by mangle_type_name purely from the node's structure:
 * canonical base from the defining symbol, recursion over the type arguments.
 * Non-generic types (no type arguments) and template residue (an argument
 * still containing a type variable) keep their stored name. */
const char *generic_instance_c_name(Type *t);

/* pass2 widens a narrower numeric operand into a wider slot by wrapping it
 * in a cast, but it checks a generic body once, with type variables, so an
 * instance reaches the emitter without the casts its concrete types call
 * for. This supplies one for the instance being emitted, so that it compiles
 * as the same code written with those types would: when the operand
 * in `*slot` resolves to a different numeric type than `target`, the slot is
 * pointed at a cast to `target`. Returns the operand it replaced, which the
 * caller puts back after emitting (every instance shares the AST), or NULL
 * when nothing changed. */
Expr *widen_for_instance(Expr **slot, Type *target);

/* Concrete element count of a fixed array at emit time: the folded size, or
 * the symbolic size_ref evaluated in the instance being emitted (a generic
 * body's template types keep 'n symbolic). */
int64_t fixarr_size(Type *t);

/* The length of a slice literal in the instance being emitted. */
int64_t literal_len(const Expr *e);

/* ---- Types ---- */

/* Whether `t` is void, in the instance being emitted. */
static inline bool type_is_void(Type *t) {
    return t && subst_resolve(t)->kind == TYPE_VOID;
}

/* Whether an expression of type `t` leaves no value: void, or never
 * (return, break, continue). */
static inline bool type_valueless(Type *t) {
    return !t || type_is_void(t) || t->kind == TYPE_NEVER;
}

/* Whether an option type is a bare pointer with NULL for none
 * (option_inner_is_null_sentinel), in the instance being emitted. */
bool is_null_sentinel(Type *opt);

/* type_needs_eq_func and type_needs_cmp_func in the instance being emitted,
 * where a generic option's inner type decides whether it is a null-sentinel
 * pointer, compared as one, or a value with an equality function. A stub, as a
 * field's type names a struct (`item[]`), is judged by the type it names. */
bool needs_eq_func(Type *t);
bool needs_cmp_func(Type *t);

/* Whether binary operator `op` on operands of type `t` calls the type's
 * equality function, or its order function. */
bool op_calls_eq(int op, Type *t);
bool op_calls_cmp(int op, Type *t);

/* The payload type of variant `variant` of union type `u`, or NULL when the
 * variant carries none (or `u` is not a union). The type an expression
 * carries may name a payload by stub; the concrete type it is read from holds
 * it resolved. */
Type *union_variant_payload(Type *u, const char *variant);

/* Whether matching this pattern tests anything: false for wildcard and binding
 * patterns and for struct, tuple and or-patterns made only of those. An arm
 * whose pattern does not needs no branch. */
bool pattern_has_predicate(const Pattern *pat);

/* ---- C names of functions ---- */

/* A lifted lambda: pass2's lifted_name, and in a generic instance the
 * instance's name too. Lambdas inside generic bodies are emitted once per
 * instantiation (a capture, parameter or return may be typed by the enclosing
 * type variable). */
const char *lambda_c_name(const Expr *lam);

/* The instance an EXPR_FN_INST names, and the instance of generic function
 * `sym` that `type_args` make in the instance being emitted. */
const char *fn_inst_c_name(const Expr *e);
const char *instance_fn_name(const Symbol *sym, Type **type_args, int count, SrcLoc loc);

/* The C function behind a static function value (fn_static_target): a
 * lambda's or FC function's C name, whose signature ends in the context
 * argument, or an extern's C symbol, which has none (*is_extern). */
const char *static_fn_c_name(const Expr *e, bool *is_extern);

/* The extern a global name or module member declares, else NULL. */
const Decl *extern_decl_of(const Symbol *s);

/* The wrapper that makes an extern an FC function value: it takes the context
 * argument every FC function value's code takes and calls the extern exactly
 * as a direct call does (boundary casts, error protocol). Returns that call,
 * to emit as the wrapper's body, and the wrapper's parameters. */
#define EXTERN_WRAP_PREFIX "fc_cwrap_"      /* and the extern's C name */
const char *extern_wrapper_c_name(const Decl *ext);
Expr *extern_wrapper_call(const Symbol *sym, Param **params);

/* ---- Pending defers ----
 * The defers of the function being emitted, by scope: each backend emits a
 * scope's in reverse order where control leaves it. */

typedef struct DeferScope DeferScope;
struct DeferScope {
    Expr **defers;
    int count, cap;
    bool is_loop;           /* a loop body's scope */
    int label;              /* of a block run once (EXPR_LOOP with a label) */
    DeferScope *parent;
};
extern DeferScope *g_defer_scope;       /* the innermost */

void defer_scope_push(bool is_loop);
void defer_scope_pop(void);
void defer_scope_add(Expr *e);

/* Whether `ds` is the outermost scope a break or continue leaves: the labeled
 * block's, or with no label (0) the innermost loop body's. */
bool defer_scope_ends_at(const DeferScope *ds, int label);

/* Whether any scope has a defer to run. */
bool has_pending_defers(void);

/* ---- What there is to emit ---- */

/* `decls` with every module's members in its place, appended to `out`. */
void flatten_decls(Decl **decls, int count, Decl ***out, int *out_count, int *out_cap);

typedef struct { Expr **items; int count, cap; } ExprList;

/* Append every lifted lambda in `e` to `list` (an ExprList), each once: a
 * module constant copied into another shares its lambdas. */
void collect_lambdas(Expr *e, void *list);

/* A generic function instance as messages and backtraces show it:
 * `name<T1, T2>`. */
const char *instance_display_name(const MonoInstance *inst);
